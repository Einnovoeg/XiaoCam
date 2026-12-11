import 'dart:async';
import 'dart:convert';

import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:permission_handler/permission_handler.dart';

/// What the camera published on the network characteristic (0xA0A6).
///
/// The firmware builds this JSON in one place. Both sides must keep these four
/// names the same. (The firmware constant itself is `kNetStateApJson` and the
/// property pointer `pNetChar` in src/main.cpp.)
class NetState {
  /// True when the camera has joined a network and [ip] is usable.
  final bool connected;

  /// True while the camera is trying the details it was given.
  final bool joining;

  /// The camera's address, empty when it is not on a network.
  final String ip;

  /// Why the last join failed, empty when there is no failure to report.
  final String error;

  const NetState({
    this.connected = false,
    this.joining = false,
    this.ip = '',
    this.error = '',
  });

  /// Reads the JSON. A malformed or partial value gives an empty state rather
  /// than an exception, because the value arrives as unsolicited notifications.
  factory NetState.parse(String? json) {
    if (json == null || !json.startsWith('{')) return const NetState();
    try {
      final map = jsonDecode(json) as Map<String, dynamic>;
      return NetState(
        connected: map['connected'] == true,
        joining: map['joining'] == true,
        ip: (map['ip'] ?? '') as String,
        error: (map['error'] ?? '') as String,
      );
    } catch (_) {
      return const NetState();
    }
  }
}

/// Bluetooth side of the camera setup.
///
/// The firmware advertises one service with seven characteristics. The app uses
/// the last three; the first four serve the web page and capture triggers:
///
///   0xA0A0  service
///   0xA0A1  notify   motion state
///   0xA0A2  notify   clip state
///   0xA0A3  write    capture trigger
///   0xA0A4  read     device name
///   0xA0A5  write    network name (SSID)
///   0xA0A6  read/notify JSON NetState
///   0xA0A7  write    network password; this write starts the join
///
/// The app writes the name, then the password, then watches 0xA0A6. As soon as
/// an address appears it stops using Bluetooth and talks over Wi-Fi.
class BleCamera {
  static final Guid serviceUuid = Guid('0000a0a0-0000-1000-8000-00805f9b34fb');
  static final Guid ssidUuid = Guid('0000a0a5-0000-1000-8000-00805f9b34fb');
  static final Guid netUuid = Guid('0000a0a6-0000-1000-8000-00805f9b34fb');
  static final Guid passUuid = Guid('0000a0a7-0000-1000-8000-00805f9b34fb');

  BluetoothDevice? _device;
  BluetoothCharacteristic? _ssid;
  BluetoothCharacteristic? _pass;
  StreamSubscription<List<int>>? _netSub;

  final StreamController<NetState> _netUpdates = StreamController<NetState>.broadcast();

  /// Every network state the camera sends, already parsed.
  Stream<NetState> get networkUpdates => _netUpdates.stream;

  /// Ask for the permissions the scan needs. Returns null on success, or a
  /// sentence that can be shown to the user.
  Future<String?> ensurePermissions() async {
    if (!await FlutterBluePlus.isSupported) {
      return 'This phone has no Bluetooth LE.';
    }
    if (FlutterBluePlus.adapterStateNow != BluetoothAdapterState.on) {
      try {
        await FlutterBluePlus.turnOn();
      } catch (_) {
        return 'Turn Bluetooth on first.';
      }
    }

    // Android 12 and newer take the two BLE permissions. Older versions, and
    // iOS, fall back to the location permission.
    final statuses = await [
      Permission.bluetoothScan,
      Permission.bluetoothConnect,
    ].request();
    var granted = statuses.values.every((s) => s.isGranted || s.isLimited);

    if (!granted) {
      final location = await Permission.locationWhenInUse.request();
      granted = location.isGranted;
    }
    return granted ? null : 'Bluetooth permission was refused.';
  }

  /// Scans for a camera and calls [onResult] once for each new candidate.
  Future<void> scan({
    required void Function(ScanResult result) onResult,
    Duration timeout = const Duration(seconds: 10),
  }) async {
    await FlutterBluePlus.stopScan();

    // Filter on this side, not inside the scan: the camera did not always put
    // its service UUID in the advertising packet, and a scan filtered on that
    // UUID then found nothing at all, even with the camera a metre away.
    final seen = <String>{};
    final sub = FlutterBluePlus.onScanResults.listen((results) {
      for (final r in results) {
        final name = '${r.device.platformName} ${r.advertisementData.advName}'.toLowerCase();
        final isCamera = r.advertisementData.serviceUuids.contains(serviceUuid) ||
            name.contains('xiaocam');
        if (isCamera && seen.add(r.device.remoteId.str)) onResult(r);
      }
    });

    try {
      await FlutterBluePlus.startScan(timeout: timeout);
      // startScan returns at once, so wait out the window ourselves before
      // stopping; otherwise the list stays empty on a fast phone.
      await Future<void>.delayed(timeout);
    } finally {
      await FlutterBluePlus.stopScan();
      await sub.cancel();
    }
  }

  /// Connects and finds the Wi-Fi characteristics.
  Future<void> connect(BluetoothDevice device) async {
    await disconnect();
    _device = device;
    await device.connect(timeout: const Duration(seconds: 12));

    // Android starts with a 23-byte packet, so a Wi-Fi password longer than
    // about 17 characters would need a long write. Ask for a bigger packet
    // first; the firmware asks for 185 too, and the phone decides the final
    // value. iOS sets this itself, so a failure here is harmless.
    try {
      await device.requestMtu(185);
    } catch (_) {
      // Keep going: short passwords still fit.
    }

    final services = await device.discoverServices();
    BluetoothService? service;
    for (final s in services) {
      if (s.uuid == serviceUuid) service = s;
    }
    if (service == null) {
      throw Exception('This device is not a XiaoCam');
    }

    BluetoothCharacteristic? net;
    for (final c in service.characteristics) {
      if (c.uuid == ssidUuid) _ssid = c;
      if (c.uuid == passUuid) _pass = c;
      if (c.uuid == netUuid) net = c;
    }
    if (_ssid == null || _pass == null) {
      throw Exception('The camera has no Wi-Fi setup service');
    }

    if (net != null) {
      await net.setNotifyValue(true);
      _netSub = net.onValueReceived.listen(
        (value) => _netUpdates.add(NetState.parse(utf8.decode(value))),
      );
      try {
        // The first read gives the state straight away; notifications carry it
        // from then on.
        await net.read();
        if (net.lastValue.isNotEmpty) {
          _netUpdates.add(NetState.parse(utf8.decode(net.lastValue)));
        }
      } catch (_) {
        // A failed first read is fine: notifications still arrive.
      }
    }
  }

  /// Sends the network details. The password goes last, because that write is
  /// what makes the camera start joining.
  Future<void> sendWifi(String ssid, String password) async {
    final s = _ssid;
    final p = _pass;
    if (s == null || p == null) {
      throw Exception('Connect to the camera over Bluetooth first');
    }
    // The firmware limits are 32 bytes for the name and 63 for the password.
    if (ssid.length > 32) throw Exception('The Wi-Fi name is longer than 32 characters');
    if (password.length > 63) throw Exception('The password is longer than 63 characters');
    await s.write(utf8.encode(ssid), withoutResponse: false);
    await p.write(utf8.encode(password), withoutResponse: false);
  }

  Future<void> disconnect() async {
    await _netSub?.cancel();
    _netSub = null;
    try {
      await _device?.disconnect();
    } catch (_) {
      // Already gone.
    }
    _device = null;
    _ssid = null;
    _pass = null;
  }
}
