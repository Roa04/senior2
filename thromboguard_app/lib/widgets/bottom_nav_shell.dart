import 'dart:async';
import 'package:flutter/foundation.dart';
import 'package:flutter/material.dart';
import '../theme.dart';
import '../models/models.dart';
import '../screens/home_screen.dart';
import '../screens/history_screen.dart';
import '../screens/profile_screen.dart';
import '../screens/emergency_screen.dart';
import '../config.dart';
import '../services/advice_service.dart';
import '../services/server_test_source.dart';
import '../services/ble_reading_source.dart';
import '../services/emergency_service.dart';
import '../services/ptbxl_service.dart';
import '../services/reading_source.dart';
import '../services/user_data_service.dart';

class BottomNavShell extends StatefulWidget {
  final PatientProfile profile;

  /// Where readings come from. Defaults to the simulator; pass the BLE/cloud
  /// source here later without touching any screen.
  final ReadingSource? source;
  const BottomNavShell({super.key, required this.profile, this.source});

  @override
  State<BottomNavShell> createState() => _BottomNavShellState();
}

class _BottomNavShellState extends State<BottomNavShell> {
  int _index = 0;
  late PatientProfile _profile;
  final List<VitalReading> _log = [];
  VitalReading? _current;

  // Reading source (simulated for now; BLE + cloud model later).
  late final ReadingSource _service;
  StreamSubscription<VitalReading>? _sub;

  // Emergency: one countdown per episode, then a cool-down so a persistent
  // Critical state does not re-trigger it every few seconds.
  static const Duration _emergencyCooldown = Duration(minutes: 5);
  static const Duration _abnormalCooldown = Duration(minutes: 30);
  bool _emergencyActive = false;
  DateTime _lastAbnormalAlert = DateTime.fromMillisecondsSinceEpoch(0);
  DateTime _lastEmergency = DateTime.fromMillisecondsSinceEpoch(0);
  DateTime _lastNormalSave = DateTime.fromMillisecondsSinceEpoch(0);

  @override
  void initState() {
    super.initState();
    _profile = widget.profile;
    _service = widget.source ??
        (kUseSimulator
            ? (kSimulatorCallsServer
                ? ServerTestSource(profile: () => _profile)
                : PtbxlService())
            : BleReadingSource(profile: () => _profile));
    _loadHistory();
    WidgetsBinding.instance.addPostFrameCallback((_) => _askPermissions());
    _sub = _service.readings.listen(_onReading);
    _service.start();
  }

  @override
  void dispose() {
    _sub?.cancel();
    _service.dispose();
    super.dispose();
  }

  /// Explains why the permissions are needed, then asks for all of them at
  /// the first launch (asking during an emergency would be too late).
  Future<void> _askPermissions() async {
    if (kIsWeb || defaultTargetPlatform != TargetPlatform.android) return;
    if (await EmergencyService.hasPhonePermissions()) return;
    if (!mounted) return;
    await showDialog<void>(
      context: context,
      barrierDismissible: false,
      builder: (ctx) => AlertDialog(
        title: const Text('Emergency permissions'),
        content: const Text(
            'ThromboGuard needs permission to send SMS, place a call and read your location, '
            'so it can alert your emergency contacts automatically if a critical heart event is detected.'),
        actions: [TextButton(onPressed: () => Navigator.of(ctx).pop(), child: const Text('Continue'))],
      ),
    );
    await EmergencyService.requestAllPermissions();
  }

  /// Abnormal (medium): NO SMS. The user gets safety advice (AI via the server, or a fixed text offline),
  /// at most once per 30 min.
  Future<void> _maybeAlertAbnormal(VitalReading r) async {
    if (_emergencyActive || DateTime.now().difference(_lastAbnormalAlert) < _abnormalCooldown) return;
    _lastAbnormalAlert = DateTime.now();
    final advice = await AdviceService.get(reading: r, profile: _profile);
    UserDataService.saveEmergency({
      'outcome': advice.fromServer ? 'abnormal_advice_server' : 'abnormal_advice_offline',
      'heartRate': r.heartRate,
      'spo2': r.spo2,
      'ecgRisk': r.risk.name,
      'readingTimestamp': r.timestamp.millisecondsSinceEpoch,
    });
    if (!mounted || _emergencyActive) return;
    await showDialog<void>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('تنبيه: قراءة غير اعتيادية', textDirection: TextDirection.rtl),
        content: SingleChildScrollView(child: Text(advice.text, textDirection: TextDirection.rtl)),
        actions: [TextButton(onPressed: () => Navigator.of(ctx).pop(), child: const Text('حسناً'))],
      ),
    );
  }

  Future<void> _maybeStartEmergency(VitalReading r) async {
    if (_emergencyActive || DateTime.now().difference(_lastEmergency) < _emergencyCooldown) return;
    _emergencyActive = true;
    await Navigator.of(context).push(MaterialPageRoute(
      fullscreenDialog: true,
      builder: (_) => EmergencyScreen(profile: _profile, reading: r),
    ));
    _lastEmergency = DateTime.now();
    _emergencyActive = false;
  }

  Future<void> _loadHistory() async {
    try {
      final old = await UserDataService.loadRecentReadings();
      if (!mounted) return;
      setState(() {
        // Keep anything that arrived while loading at the top.
        _log.addAll(old);
        if (_log.length > 50) _log.removeRange(50, _log.length);
      });
    } catch (_) {
      // Offline / no history yet: start with an empty log.
    }
  }

  void _onReading(VitalReading r) {
    if (!mounted) return;
    setState(() {
      _current = r;
      _log.insert(0, r);
      if (_log.length > 50) _log.removeLast();
    });
    if (r.risk == RiskLevel.critical) _maybeStartEmergency(r);
    if (r.risk == RiskLevel.abnormal) _maybeAlertAbnormal(r);

    // Save every non-normal reading; normal ones at most once per 5 minutes
    // (the simulator fires every 4 s, which would flood Firestore).
    final now = DateTime.now();
    if (r.risk != RiskLevel.normal) {
      UserDataService.saveReading(r);
    } else if (now.difference(_lastNormalSave) > const Duration(minutes: 5)) {
      _lastNormalSave = now;
      UserDataService.saveReading(r);
    }
  }

  @override
  Widget build(BuildContext context) {
    final active = r() ;
    final pages = [
      _service is BleReadingSource
          ? _DeviceHome(source: _service as BleReadingSource, profile: _profile, current: _current)
          : HomeScreen(profile: _profile, current: _current),
      HistoryScreen(log: _log),
      ProfileScreen(profile: _profile),
    ];

    return Scaffold(
      backgroundColor: _current?.risk == RiskLevel.critical && _index == 0
          ? const Color(0xFFFEF2F2)
          : AppColors.bg,
      body: SafeArea(
        child: Column(children: [
          if (_service is BleReadingSource)
            _BleBanner(source: _service as BleReadingSource),
          Expanded(child: IndexedStack(index: _index, children: pages)),
        ]),
      ),
      bottomNavigationBar: Container(
        // keep the buttons above the phone's own navigation bar / gesture area
        padding: EdgeInsets.only(top: 10, bottom: 10 + MediaQuery.of(context).viewPadding.bottom),
        decoration: BoxDecoration(
          color: Colors.white,
          boxShadow: [BoxShadow(color: Colors.black.withValues(alpha: 0.04), blurRadius: 15, offset: const Offset(0, -4))],
        ),
        child: Row(
          mainAxisAlignment: MainAxisAlignment.spaceAround,
          children: [
            _NavItem(icon: Icons.home, label: 'Home', selected: _index == 0, onTap: () => setState(() => _index = 0), activeColor: active),
            _NavItem(icon: Icons.history, label: 'History', selected: _index == 1, onTap: () => setState(() => _index = 1), activeColor: active),
            _NavItem(icon: Icons.person, label: 'Profile', selected: _index == 2, onTap: () => setState(() => _index = 2), activeColor: active),
          ],
        ),
      ),
    );
  }

  Color r() {
    if (_current?.risk == RiskLevel.critical) return AppColors.red;
    return AppColors.blue;
  }
}

/// Device mode Home: normal screen when there is a fresh result; otherwise the live
/// values the device does measure, with "Not attached" where the ECG is missing.
class _DeviceHome extends StatelessWidget {
  final BleReadingSource source;
  final PatientProfile profile;
  final VitalReading? current;
  const _DeviceHome({required this.source, required this.profile, required this.current});

  @override
  Widget build(BuildContext context) {
    return ValueListenableBuilder<BleStatus>(
      valueListenable: source.status,
      builder: (context, st, _) => ValueListenableBuilder<LiveVitals>(
        valueListenable: source.live,
        builder: (context, lv, _) {
          Widget? shown;
          if (st != BleStatus.connected) {
            shown = DeviceLiveHome(
              hr: 0,
              spo2: 0,
              fingerOff: false,
              ecgNotAttached: false,
              offlineReason: st == BleStatus.bluetoothOff
                  ? 'Bluetooth is off. Turn it on to connect.'
                  : (st == BleStatus.disconnected
                      ? 'Looking for the device... make sure it is switched on and close to the phone.'
                      : 'Connecting to the device...'),
            );
          } else if (lv.ecg != EcgState.ok || current == null) {
            shown = DeviceLiveHome(
              hr: lv.hr,
              spo2: lv.spo2,
              fingerOff: lv.fingerOff,
              ecgNotAttached: lv.ecg == EcgState.notAttached,
            );
          }
          return HomeScreen(
            profile: profile,
            current: current,
            waiting: _WaitingPanel(source: source),
            overrideChild: shown,
          );
        },
      ),
    );
  }
}

/// Shown on the Home tab until the first reading arrives (device mode), so the
/// user sees WHY nothing is shown instead of an endless spinner.
class _WaitingPanel extends StatelessWidget {
  final BleReadingSource source;
  const _WaitingPanel({required this.source});

  @override
  Widget build(BuildContext context) {
    return ValueListenableBuilder<BleStatus>(
      valueListenable: source.status,
      builder: (context, s, _) => ValueListenableBuilder<String?>(
        valueListenable: source.cloudError,
        builder: (context, err, _) {
          IconData icon = Icons.bluetooth_searching;
          String text;
          bool busy = false;
          switch (s) {
            case BleStatus.bluetoothOff:
              icon = Icons.bluetooth_disabled;
              text = 'Bluetooth is off. Turn it on to connect the device.';
            case BleStatus.scanning:
            case BleStatus.connecting:
            case BleStatus.disconnected:
              text = 'Looking for the ThromboGuard device...\nMake sure it is switched on and close to the phone.';
              busy = true;
            case BleStatus.connected:
              if (err != null) {
                icon = err.startsWith('No ECG') ? Icons.monitor_heart_outlined : Icons.info_outline;
                text = err;
              } else {
                text = 'Connected. Waiting for the first result (about 10 seconds)...';
                busy = true;
              }
          }
          return Center(
            child: Padding(
              padding: const EdgeInsets.all(28),
              child: Column(mainAxisSize: MainAxisSize.min, children: [
                Icon(icon, size: 56, color: AppColors.mutedGrey),
                const SizedBox(height: 16),
                Text(text, textAlign: TextAlign.center, style: const TextStyle(fontSize: 15, height: 1.4)),
                if (busy) ...[const SizedBox(height: 18), const CircularProgressIndicator()],
              ]),
            ),
          );
        },
      ),
    );
  }
}

/// Device / server status strip (FR-02: "Device Disconnected").
class _BleBanner extends StatelessWidget {
  final BleReadingSource source;
  const _BleBanner({required this.source});

  @override
  Widget build(BuildContext context) {
    return ValueListenableBuilder<BleStatus>(
      valueListenable: source.status,
      builder: (context, s, _) => ValueListenableBuilder<String?>(
        valueListenable: source.cloudError,
        builder: (context, err, _) {
          String? text;
          Color color = Colors.orange;
          switch (s) {
            case BleStatus.bluetoothOff:
              text = 'Bluetooth is off. Turn it on to connect the device.';
              color = Colors.red;
            case BleStatus.scanning:
              text = 'Searching for the device...';
            case BleStatus.connecting:
              text = 'Connecting to the device...';
            case BleStatus.disconnected:
              text = 'Device Disconnected. Reconnecting...';
              color = Colors.red;
            case BleStatus.connected:
              if (err != null) text = err;
          }
          if (text == null) return const SizedBox.shrink();
          return Container(
            width: double.infinity,
            color: color,
            padding: const EdgeInsets.symmetric(vertical: 6, horizontal: 12),
            child: Text(text,
                textAlign: TextAlign.center,
                style: const TextStyle(color: Colors.white, fontSize: 12, fontWeight: FontWeight.w600)),
          );
        },
      ),
    );
  }
}

class _NavItem extends StatelessWidget {
  final IconData icon;
  final String label;
  final bool selected;
  final VoidCallback onTap;
  final Color activeColor;

  const _NavItem({
    required this.icon,
    required this.label,
    required this.selected,
    required this.onTap,
    required this.activeColor,
  });

  @override
  Widget build(BuildContext context) {
    final color = selected ? activeColor : AppColors.mutedGrey;
    return GestureDetector(
      onTap: onTap,
      child: Column(
        mainAxisSize: MainAxisSize.min,
        children: [
          Icon(icon, color: color, size: 22),
          const SizedBox(height: 4),
          Text(label, style: TextStyle(color: color, fontWeight: FontWeight.w600, fontSize: 11)),
        ],
      ),
    );
  }
}
