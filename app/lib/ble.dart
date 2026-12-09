import 'dart:async';
import 'dart:convert';

import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:permission_handler/permission_handler.dart';

/// Bluetooth side of the camera setup.
///
/// The firmware advertises service 0xA0A0 with three extra characteristics:
///   0xA0A5  write      network name (SSID)
///   0xA0A6  read/notify JSON with the address once the camera has joined
///   0xA0A7  write      network password; this write starts the join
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
  BluetoothCharacteristic? _net;
  StreamSubscription<List<int>>? _netSub;

  final StreamController<String> _netUpdates = StreamController<String>.broadcast();

  BluetoothDevice? get device => _device;
  bool get isConnected => _device?.isConnected ?? false;
  String? lastNetworkJson;
  Stream<String> get networkUpdates => _netUpdates.stream;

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

  /// Scan for cameras that advertise the camera service.
  Future<void> scan({
    required void Function(ScanResult result) onResult,
    Duration timeout = const Duration(seconds: 8),
  }) async {
    await FlutterBluePlus.stopScan();
    final sub = FlutterBluePlus.onScanResults.listen((results) {
      for (final r in results) {
        // Filter on this side, not in the scan itself. The camera did not always
        // put its service UUID in the advertising packet, and a scan filtered on
        // that UUID then found nothing at all, even with the camera a metre away.
        final name = '${r.device.platformName} ${r.advertisementData.advName}'
            .toLowerCase();
        final hasService = r.advertisementData.serviceUuids.contains(serviceUuid);
        if (hasService || name.contains('xiaocam')) onResult(r);
      }
    });
    try {
      await FlutterBluePlus.startScan(timeout: timeout);
    } finally {
      // startScan returns when the timeout ends on some versions, immediately on
      // others, so wait out the window and then stop explicitly.
      await Future<void>.delayed(timeout);
      await FlutterBluePlus.stopScan();
      await sub.cancel();
    }
  }

  /// Connect and find the Wi-Fi characteristics.
  Future<void> connect(BluetoothDevice device) async {
    _device = device;
    await device.connect(timeout: const Duration(seconds: 12));

    final services = await device.discoverServices();
    BluetoothService? service;
    for (final s in services) {
      if (s.uuid == serviceUuid) service = s;
    }
    if (service == null) {
      throw Exception('This device is not a XiaoCam');
    }

    for (final c in service.characteristics) {
      if (c.uuid == ssidUuid) _ssid = c;
      if (c.uuid == passUuid) _pass = c;
      if (c.uuid == netUuid) _net = c;
    }
    if (_ssid == null || _pass == null) {
      throw Exception('The camera has no Wi-Fi setup service');
    }

    final net = _net;
    if (net != null) {
      await net.setNotifyValue(true);
      _netSub = net.onValueReceived.listen((value) {
        final text = utf8.decode(value);
        lastNetworkJson = text;
        _netUpdates.add(text);
      });
      try {
        await net.read();
        final value = net.lastValue;
        if (value.isNotEmpty) {
          lastNetworkJson = utf8.decode(value);
        }
      } catch (_) {
        // A failed first read is fine: notifications carry the same JSON.
      }
    }
  }

  /// Why the last join failed, as the camera reports it, or null.
  static String? errorFromJson(String? json) {
    if (json == null || !json.startsWith('{')) return null;
    try {
      final map = jsonDecode(json) as Map<String, dynamic>;
      final text = (map['error'] ?? '') as String;
      return text.isEmpty ? null : text;
    } catch (_) {
      return null;
    }
  }

  /// True while the camera is trying the details it was given.
  static bool joiningFromJson(String? json) {
    if (json == null || !json.startsWith('{')) return false;
    try {
      return (jsonDecode(json) as Map<String, dynamic>)['joining'] == true;
    } catch (_) {
      return false;
    }
  }

  /// The address the camera reports, or null while it is still joining.
  static String? ipFromJson(String? json) {
    if (json == null || !json.startsWith('{')) return null;
    try {
      final map = jsonDecode(json) as Map<String, dynamic>;
      if (map['connected'] == true) {
        final ip = (map['ip'] ?? '') as String;
        return ip.isEmpty ? null : ip;
      }
    } catch (_) {
      return null;
    }
    return null;
  }

  /// Send the network details. The password goes last, because that write is
  /// what makes the camera start joining.
  Future<void> sendWifi(String ssid, String password) async {
    final s = _ssid;
    final p = _pass;
    if (s == null || p == null) {
      throw Exception('Connect to the camera over Bluetooth first');
    }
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
    _net = null;
  }
}
