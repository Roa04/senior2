/*
  ThromboGuard chest device  (ESP32 DevKit + AD8232 + MAX30102 + MPU6050 + OLED)   -- v2
  Sends data to the phone app over BLE, exactly as in BLE_CONTRACT.md:
    - BLE name: ThromboGuard
    - Vitals notify (1/s) : 4 bytes [hr uint16 LE][spo2 uint8][flags]  flags bit0=fall, bit1=finger off
    - ECG notify          : 10 samples (int16 LE) per packet, 250 Hz

  What is new in v2:
    1) ECG is sampled in its own FreeRTOS task (exactly every 4 ms), so the OLED refresh and the
       I2C sensors can no longer make gaps in the ECG signal.
    2) MAX30102: saturation detection (IR near 262143 -> reading rejected),
       automatic LED brightness, and median smoothing of HR / SpO2 (last 5 readings).

  PROTOTYPE. SpO2/HR from the MAX30102 and the fall rule are NOT clinically validated.

  Wiring (ESP32 pin):
    AD8232  GND->GND  3.3v->3V3  OUTPUT->D34  LO+->D32  LO-->D33  SDN->3V3
    MAX30102 / MPU6050 / OLED (I2C, same wires): VIN/VCC->3V3  GND->GND  SDA->D21  SCL->D22

  Arduino IDE: board "ESP32 Dev Module", ESP32 core 2.0.17,
  libraries: "SparkFun MAX3010x Pulse and Proximity Sensor Library", "Adafruit SSD1306", "Adafruit GFX Library".
*/
#include <Arduino.h>
#include <Wire.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "MAX30105.h"
#include "spo2_algorithm.h"

// ---------- settings ----------
#define DEBUG_PLOT 0          // 1 = print the ECG to the Serial Plotter (115200) to check the AD8232 without the app

#define ECG_PIN   34
#define LO_PLUS   32
#define LO_MINUS  33
#define SDA_PIN   21
#define SCL_PIN   22

#define OLED_ADDR 0x3C        // if the screen stays black try 0x3D

#define SERVICE_UUID "7a1c0001-5b6e-4f5a-9c1d-0a0b0c0d0e0f"
#define VITALS_UUID  "7a1c0002-5b6e-4f5a-9c1d-0a0b0c0d0e0f"
#define ECG_UUID     "7a1c0003-5b6e-4f5a-9c1d-0a0b0c0d0e0f"

const uint32_t ECG_PERIOD_MS = 4;           // 250 Hz
const uint32_t FINGER_IR_MIN = 50000;       // below this IR value = no finger on the sensor
const float    FALL_IMPACT_G = 2.5f;        // impact threshold
const float    FALL_STILL_RANGE_G = 0.35f;  // "lying still" after the impact
const uint32_t FALL_HOLD_MS = 10000;        // keep the fall flag for 10 s

// MAX30102 signal quality
const uint32_t SAT_LEVEL = 250000;          // IR/red above this = sensor saturated (max is 262143)
const uint32_t IR_HIGH   = 230000;          // too bright: lower the LED current
const uint32_t IR_LOW    = 100000;          // weak (but finger present): raise the LED current
const int      LED_MIN   = 20;              // LED current limits (0..255)
const int      LED_MAX   = 120;
const int      LED_START = 60;

// ---------- OLED ----------
// 400 kHz during and after the transfer, so the I2C bus speed is not dropped for the other sensors
Adafruit_SSD1306 display(128, 64, &Wire, -1, 400000, 400000);
bool oledOk = false;

// ---------- BLE ----------
BLECharacteristic *vitalsChar, *ecgChar;
volatile bool connected = false;

class ServerCb : public BLEServerCallbacks {
  void onConnect(BLEServer*) { connected = true; }
  void onDisconnect(BLEServer*) { connected = false; BLEDevice::startAdvertising(); }
};

// ---------- MAX30102 ----------
MAX30105 ppg;
bool ppgOk = false;
const int BUF = 100;
uint32_t irBuf[BUF], redBuf[BUF];
int filled = 0, newSamples = 0;
uint32_t lastIr = 0;
uint32_t satMs = 0;                         // last time a saturated sample was seen (0 = never)
int ledBrightness = LED_START;
int32_t spo2 = 0, hr = 0; int8_t validSpo2 = 0, validHr = 0;
int outHr = 0, outSpo2 = 0;

// smoothing: median of the last SM raw readings (0 = invalid reading)
const int SM = 5;
int hrHist[SM] = {0}, spHist[SM] = {0};
int smIdx = 0;

// ---------- MPU6050 ----------
const uint8_t MPU = 0x68;
bool mpuOk = false;
uint32_t impactMs = 0, fallUntil = 0, nextAccel = 0;
float stillMin = 99, stillMax = 0;
uint32_t lastMoveMs = 0;                    // last time the body/sensor moved
const float MOVE_THRESHOLD_G = 0.25f;       // |acceleration - 1 g| above this = moving
const uint32_t MOVE_HOLD_MS = 1000;         // "moving" is shown for 1 s after the last movement
const uint32_t MEASURE_SECONDS = 10;        // finger must stay on the sensor and still for this long
uint32_t fingerSinceMs = 0;                 // 0 = timer not running

// measurement state (shared by the Serial output and the OLED)
enum MeasState { MS_FINGER_OFF, MS_MOVING, MS_MEASURING, MS_READY };
MeasState measState = MS_FINGER_OFF;
uint32_t measElapsed = 0;

// ---------- ECG (own task) ----------
// The ECG task writes samples into a ring buffer; loop() sends them over BLE in packets of 10.
const uint16_t ECG_RING = 512;
volatile int16_t ecgRing[ECG_RING];
volatile uint16_t ecgHead = 0, ecgTail = 0;
volatile bool leadsOff = false;

void ecgTask(void*) {
  TickType_t last = xTaskGetTickCount();
  for (;;) {
    vTaskDelayUntil(&last, pdMS_TO_TICKS(ECG_PERIOD_MS));
    bool off = digitalRead(LO_PLUS) || digitalRead(LO_MINUS);
    leadsOff = off;
    int v = off ? 2048 : analogRead(ECG_PIN);        // electrodes off -> flat line (the server rejects it)
#if DEBUG_PLOT
    Serial.println(off ? 0 : v);
#endif
    uint16_t next = (ecgHead + 1) % ECG_RING;
    if (next != ecgTail) { ecgRing[ecgHead] = (int16_t)v; ecgHead = next; }   // drop the sample if the ring is full
  }
}

// Sends the ECG samples collected so far (10 samples = 20 bytes per BLE packet).
void sendEcgPackets() {
  int sent = 0;
  for (;;) {
    uint16_t head = ecgHead, tail = ecgTail;
    if (!connected) { ecgTail = head; return; }               // nobody listening: discard
    uint16_t avail = (head + ECG_RING - tail) % ECG_RING;
    if (avail < 10 || sent >= 4) return;                      // max 4 packets per pass, the rest on the next pass
    int16_t pkt[10];
    for (int i = 0; i < 10; i++) { pkt[i] = ecgRing[tail]; tail = (tail + 1) % ECG_RING; }
    ecgTail = tail;
    ecgChar->setValue((uint8_t*)pkt, 20);
    ecgChar->notify();
    sent++;
  }
}

// ---------- helpers ----------
bool mpuWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(MPU); Wire.write(reg); Wire.write(val);
  return Wire.endTransmission() == 0;
}

float readAccelG() {
  Wire.beginTransmission(MPU); Wire.write(0x3B); Wire.endTransmission(false);
  Wire.requestFrom((int)MPU, 6);
  if (Wire.available() < 6) return 1.0f;
  int16_t ax = (Wire.read() << 8) | Wire.read();
  int16_t ay = (Wire.read() << 8) | Wire.read();
  int16_t az = (Wire.read() << 8) | Wire.read();
  float gx = ax / 4096.0f, gy = ay / 4096.0f, gz = az / 4096.0f;   // +-8 g range
  return sqrtf(gx * gx + gy * gy + gz * gz);
}

void updateFall() {
  if (!mpuOk) return;
  uint32_t now = millis();
  if (now < nextAccel) return;
  nextAccel = now + 20;                       // 50 Hz
  float g = readAccelG();
  if (fabsf(g - 1.0f) > MOVE_THRESHOLD_G) lastMoveMs = now;
  if (g > FALL_IMPACT_G && impactMs == 0) { impactMs = now; stillMin = 99; stillMax = 0; }
  if (impactMs) {
    uint32_t dt = now - impactMs;
    if (dt > 1000 && dt <= 2000) { if (g < stillMin) stillMin = g; if (g > stillMax) stillMax = g; }
    if (dt > 2000) {                          // evaluate: impact followed by ~1 s of stillness
      if (stillMax > 0 && (stillMax - stillMin) < FALL_STILL_RANGE_G) fallUntil = now + FALL_HOLD_MS;
      impactMs = 0;
    }
  }
}

// ---------- MAX30102 helpers ----------
bool saturatedNow() { return satMs != 0 && (millis() - satMs) < 1500; }

// median of the non-zero entries; returns 0 if fewer than minCount valid entries
int medianNonZero(const int *a, int minCount) {
  int t[SM], c = 0;
  for (int i = 0; i < SM; i++) if (a[i] > 0) t[c++] = a[i];
  if (c < minCount) return 0;
  for (int i = 1; i < c; i++) {               // insertion sort
    int k = t[i], j = i - 1;
    while (j >= 0 && t[j] > k) { t[j + 1] = t[j]; j--; }
    t[j + 1] = k;
  }
  return t[c / 2];
}

void clearSmoothing() {
  for (int i = 0; i < SM; i++) { hrHist[i] = 0; spHist[i] = 0; }
  smIdx = 0; outHr = 0; outSpo2 = 0;
}

void clearPpgWindow() {                       // start over (after a brightness change)
  filled = 0; newSamples = 0;
  clearSmoothing();
}

// Once per second: keep the IR level between "weak" and "saturated" by changing the LED current.
void adjustLed() {
  if (!ppgOk) return;
  int newB = ledBrightness;
  if (saturatedNow() || lastIr > IR_HIGH) newB = max(LED_MIN, ledBrightness - 10);
  else if (lastIr > FINGER_IR_MIN && lastIr < IR_LOW) newB = min(LED_MAX, ledBrightness + 10);
  if (newB != ledBrightness) {
    ledBrightness = newB;
    ppg.setPulseAmplitudeRed((uint8_t)newB);
    ppg.setPulseAmplitudeIR((uint8_t)newB);
    satMs = 0;
    clearPpgWindow();
  }
}

void updatePpg() {
  if (!ppgOk) return;
  ppg.check();
  while (ppg.available()) {
    uint32_t red = ppg.getFIFORed(), ir = ppg.getFIFOIR();
    ppg.nextSample();
    lastIr = ir;
    if (ir >= SAT_LEVEL || red >= SAT_LEVEL) satMs = millis();
    if (filled < BUF) { redBuf[filled] = red; irBuf[filled] = ir; filled++; }
    else {
      memmove(redBuf, redBuf + 1, (BUF - 1) * sizeof(uint32_t));
      memmove(irBuf, irBuf + 1, (BUF - 1) * sizeof(uint32_t));
      redBuf[BUF - 1] = red; irBuf[BUF - 1] = ir;
    }
    newSamples++;
    if (filled == BUF && newSamples >= 25) {   // about once per second (25 samples/s)
      newSamples = 0;
      maxim_heart_rate_and_oxygen_saturation(irBuf, BUF, redBuf, &spo2, &validSpo2, &hr, &validHr);
      int rawHr   = (validHr   && hr   >= 30 && hr   <= 220) ? (int)hr   : 0;
      int rawSpo2 = (validSpo2 && spo2 >= 70 && spo2 <= 100) ? (int)spo2 : 0;
      if (saturatedNow() || lastIr < FINGER_IR_MIN) { rawHr = 0; rawSpo2 = 0; }   // bad signal: do not trust it
      hrHist[smIdx] = rawHr; spHist[smIdx] = rawSpo2;
      smIdx = (smIdx + 1) % SM;
      outHr   = medianNonZero(hrHist, 3);      // needs at least 3 valid readings out of the last 5
      outSpo2 = medianNonZero(spHist, 3);
    }
  }
}

bool isMoving() { return mpuOk && lastMoveMs != 0 && (millis() - lastMoveMs) < MOVE_HOLD_MS; }

// Updates the measurement state (finger / still / countdown). Called once per second.
void updateMeasureState(bool fingerOff) {
  uint32_t now = millis();
  if (fingerOff) { fingerSinceMs = 0; measState = MS_FINGER_OFF; return; }
  if (isMoving()) { fingerSinceMs = now; measState = MS_MOVING; return; }   // movement: restart the timer
  if (fingerSinceMs == 0) fingerSinceMs = now;                              // finger just arrived: start the timer
  measElapsed = (now - fingerSinceMs) / 1000;
  measState = (measElapsed < MEASURE_SECONDS) ? MS_MEASURING : MS_READY;
}

// Prints what the user must do, once per second.
void printMeasureStatus(int h, int s) {
  switch (measState) {
    case MS_FINGER_OFF: Serial.println("[PLACE YOUR FINGER on the MAX30102 sensor and keep still]"); break;
    case MS_MOVING:     Serial.println("[MOVING - hold still. Timer restarted]"); break;
    case MS_MEASURING:  Serial.printf("[MEASURING... %lu / %lu s - keep still]\n", (unsigned long)measElapsed, (unsigned long)MEASURE_SECONDS); break;
    case MS_READY:      Serial.printf("[READY] HR=%d SpO2=%d\n", h, s); break;
  }
}

// ---------- OLED screen ----------
void drawOled(int h, int s, bool fall, bool sat) {
  if (!oledOk) return;
  bool ready = (measState == MS_READY);
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // top line: name + ECG leads (E+ ok / E- off) + BLE (B+ connected / B- not)
  display.setTextSize(1);
  display.setCursor(0, 0);   display.print("ThromboGuard");
  display.setCursor(80, 0);  display.print(leadsOff ? "E-" : "E+");
  display.setCursor(104, 0); display.print(connected ? "B+" : "B-");

  // HR and SpO2 (shown only when the measurement is ready, otherwise --)
  display.setTextSize(2);
  display.setCursor(0, 14);
  display.print("HR ");
  if (ready && h > 0) display.print(h); else display.print("--");
  display.setCursor(0, 34);
  display.print("SpO2 ");
  if (ready && s > 0) { display.print(s); display.print("%"); } else display.print("--");

  // bottom line: status
  display.setTextSize(1);
  display.setCursor(0, 56);
  if (fall) {
    display.print("!! FALL DETECTED !!");
  } else if (sat) {
    display.print("Too bright-press less");
  } else {
    switch (measState) {
      case MS_FINGER_OFF: display.print("Place finger"); break;
      case MS_MOVING:     display.print("Moving - hold still"); break;
      case MS_MEASURING:  display.printf("Measuring %lu/%lus", (unsigned long)measElapsed, (unsigned long)MEASURE_SECONDS); break;
      case MS_READY:      display.print("Ready"); break;
    }
  }
  display.display();
}

void sendVitals() {
  adjustLed();
  bool fingerOff = (!ppgOk) || (lastIr < FINGER_IR_MIN);
  bool sat = saturatedNow();
  bool fall = millis() < fallUntil;
  if (fingerOff) clearSmoothing();
  updateMeasureState(fingerOff);
  bool ready = (measState == MS_READY);       // finger on, still, 10 s passed
  int h = (fingerOff || sat || !ready) ? 0 : outHr, s = (fingerOff || sat || !ready) ? 0 : outSpo2;
  uint8_t pkt[4] = { (uint8_t)(h & 0xFF), (uint8_t)(h >> 8), (uint8_t)s,
                     (uint8_t)((fall ? 1 : 0) | (fingerOff ? 2 : 0)) };
  if (connected) { vitalsChar->setValue(pkt, 4); vitalsChar->notify(); }
#if !DEBUG_PLOT
  printMeasureStatus(h, s);
  Serial.printf("   HR=%d SpO2=%d IR=%lu led=%d sat=%d finger=%s moving=%d fall=%d leadsOff=%d ble=%d\n",
                h, s, (unsigned long)lastIr, ledBrightness, sat, fingerOff ? "OFF" : "on", isMoving(), fall, (int)leadsOff, (int)connected);
#endif
  drawOled(h, s, fall, sat);
}

void setup() {
  Serial.begin(115200);
  pinMode(LO_PLUS, INPUT); pinMode(LO_MINUS, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(ECG_PIN, ADC_11db);

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(400000);

  oledOk = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  if (oledOk) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 20);
    display.println("ThromboGuard");
    display.println("Starting...");
    display.display();
  } else {
    Serial.println("OLED NOT found (check SDA/SCL/power, address 0x3C or 0x3D)");
  }

  ppgOk = ppg.begin(Wire, I2C_SPEED_FAST);
  if (ppgOk) ppg.setup(ledBrightness, 4, 2, 100, 411, 4096);    // brightness, average 4, red+IR, 100 Hz -> 25 samples/s
  else Serial.println("MAX30102 NOT found (check SDA/SCL/power)");

  mpuOk = mpuWrite(0x6B, 0x00) && mpuWrite(0x1C, 0x10);   // wake up, +-8 g
  if (!mpuOk) Serial.println("MPU6050 NOT found (fall detection off)");

  BLEDevice::init("ThromboGuard");
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new ServerCb());
  BLEService *svc = server->createService(SERVICE_UUID);
  vitalsChar = svc->createCharacteristic(VITALS_UUID, BLECharacteristic::PROPERTY_NOTIFY);
  vitalsChar->addDescriptor(new BLE2902());
  ecgChar = svc->createCharacteristic(ECG_UUID, BLECharacteristic::PROPERTY_NOTIFY);
  ecgChar->addDescriptor(new BLE2902());
  svc->start();
  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();

  // ECG task: core 1, priority 2 (higher than loop(), which runs at priority 1)
  xTaskCreatePinnedToCore(ecgTask, "ecg", 4096, NULL, 2, NULL, 1);

  Serial.println("ThromboGuard v2 ready. Advertising as 'ThromboGuard'.");
}

void loop() {
  static uint32_t nextVitals = 0;
  updatePpg();
  updateFall();
  sendEcgPackets();
  if (millis() >= nextVitals) { nextVitals = millis() + 1000; sendVitals(); }
}