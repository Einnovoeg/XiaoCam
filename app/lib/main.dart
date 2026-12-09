import 'dart:async';
import 'dart:ui' as ui;

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:shared_preferences/shared_preferences.dart';

import 'api.dart';
import 'ble.dart';
import 'mjpeg.dart';

const Color amber = Color(0xFFF0A822);
const Color ink = Color(0xFFE6EDF3);
const Color dim = Color(0xFF9AA7B4);
const Color panel = Color(0xFF111823);
const Color danger = Color(0xFFE5534B);

void main() {
  runApp(const XiaoCamApp());
}

class XiaoCamApp extends StatelessWidget {
  const XiaoCamApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'XiaoCam',
      debugShowCheckedModeBanner: false,
      theme: ThemeData(
        useMaterial3: true,
        brightness: Brightness.dark,
        colorScheme: const ColorScheme.dark(
          primary: amber,
          onPrimary: Colors.black,
          surface: panel,
          onSurface: ink,
        ),
        scaffoldBackgroundColor: const Color(0xFF0B0F14),
        tooltipTheme: const TooltipThemeData(textStyle: TextStyle(fontSize: 12)),
      ),
      home: const HomePage(),
    );
  }
}

class HomePage extends StatefulWidget {
  const HomePage({super.key});

  @override
  State<HomePage> createState() => _HomePageState();
}

class _HomePageState extends State<HomePage> with SingleTickerProviderStateMixin {
  static const MethodChannel _saveChannel = MethodChannel('xiaocam/save');

  late TabController _tabs;

  final BleCamera _ble = BleCamera();
  final MjpegStream _stream = MjpegStream();
  Timer? _statusTimer;

  final TextEditingController _host = TextEditingController();
  final TextEditingController _user = TextEditingController();
  final TextEditingController _pass = TextEditingController();
  final TextEditingController _wifiSsid = TextEditingController();
  final TextEditingController _wifiPass = TextEditingController();

  CameraStatus? _status;
  ui.Image? _frame;
  bool _streaming = false;
  bool _busy = false;
  String? _message;
  bool _messageIsError = false;

  final List<ScanResult> _devices = [];
  bool _scanning = false;
  String? _bleStatus;
  BluetoothDevice? _connected;

  @override
  void initState() {
    super.initState();
    _tabs = TabController(length: 2, vsync: this);
    _loadSettings();
  }

  @override
  void dispose() {
    _statusTimer?.cancel();
    _stream.stop();
    _ble.disconnect();
    _frame?.dispose();
    _tabs.dispose();
    _host.dispose();
    _user.dispose();
    _pass.dispose();
    _wifiSsid.dispose();
    _wifiPass.dispose();
    super.dispose();
  }

  Future<void> _loadSettings() async {
    final prefs = await SharedPreferences.getInstance();
    setState(() {
      _host.text = prefs.getString('host') ?? '192.168.4.1';
      _user.text = prefs.getString('user') ?? '';
      _pass.text = prefs.getString('pass') ?? '';
    });
    _startStatusPolling();
  }

  Future<void> _saveSettings() async {
    final prefs = await SharedPreferences.getInstance();
    await prefs.setString('host', _host.text.trim());
    await prefs.setString('user', _user.text);
    await prefs.setString('pass', _pass.text);
  }

  CameraApi get _api => CameraApi(_host.text, _user.text, _pass.text);

  void _say(String text, {bool isError = false}) {
    if (!mounted) return;
    setState(() {
      _message = text;
      _messageIsError = isError;
    });
  }

  void _startStatusPolling() {
    _statusTimer?.cancel();
    _statusTimer = Timer.periodic(const Duration(seconds: 3), (_) async {
      if (_host.text.trim().isEmpty) return;
      try {
        final s = await _api.status();
        if (mounted) setState(() => _status = s);
      } catch (_) {
        // Keep the last good reading; the stream and saves report their own errors.
      }
    });
  }

  String get _stamp {
    final n = DateTime.now();
    String two(int v) => v.toString().padLeft(2, '0');
    return '${n.year}${two(n.month)}${two(n.day)}_${two(n.hour)}${two(n.minute)}${two(n.second)}';
  }

  Future<void> _saveBytes(Uint8List bytes, String name, String mime) async {
    try {
      final where = await _saveChannel.invokeMethod<String>(
        'save',
        {'bytes': bytes, 'name': name, 'mime': mime},
      );
      _say('Saved ${where ?? name}');
    } on PlatformException catch (e) {
      _say('Could not save: ${e.message}', isError: true);
    }
  }

  Future<void> _toggleStream() async {
    if (_streaming) {
      await _stream.stop();
      if (mounted) setState(() => _streaming = false);
      return;
    }
    await _saveSettings();
    setState(() {
      _streaming = true;
      _message = null;
    });
    await _stream.start(
      request: _api.streamRequest(),
      onFrame: (jpeg) {
        ui.decodeImageFromList(jpeg, (image) {
          if (!mounted) {
            image.dispose();
            return;
          }
          setState(() {
            _frame?.dispose();
            _frame = image;
          });
        });
      },
      onError: (msg) {
        if (!mounted) return;
        setState(() {
          _streaming = false;
          _message = msg;
          _messageIsError = true;
        });
      },
    );
  }

  Future<void> _run(Future<void> Function() work) async {
    if (_busy) return;
    setState(() => _busy = true);
    try {
      await work();
    } catch (e) {
      _say('$e', isError: true);
    } finally {
      if (mounted) setState(() => _busy = false);
    }
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      body: SafeArea(
        child: Padding(
          padding: const EdgeInsets.fromLTRB(16, 12, 16, 12),
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            children: [
              const Text('XiaoCam', style: TextStyle(color: amber, fontSize: 22)),
              const Text(
                'Camera app for the XIAO ESP32-S3 Sense',
                style: TextStyle(color: dim, fontSize: 12),
              ),
              const SizedBox(height: 10),
              TabBar(
                controller: _tabs,
                labelColor: amber,
                unselectedLabelColor: dim,
                indicatorColor: amber,
                tabs: const [
                  Tab(text: 'Camera'),
                  Tab(text: 'Setup'),
                ],
              ),
              Expanded(
                child: TabBarView(
                  controller: _tabs,
                  children: [_cameraTab(), _setupTab()],
                ),
              ),
              if (_message != null)
                Padding(
                  padding: const EdgeInsets.only(top: 8),
                  child: Text(
                    _message!,
                    style: TextStyle(
                      color: _messageIsError ? danger : amber,
                      fontSize: 13,
                    ),
                  ),
                ),
            ],
          ),
        ),
      ),
    );
  }

  Widget _cameraTab() {
    final s = _status;
    return ListView(
      padding: const EdgeInsets.only(top: 12, bottom: 8),
      children: [
        Container(
          height: 250,
          decoration: BoxDecoration(
            color: Colors.black,
            borderRadius: BorderRadius.circular(12),
          ),
          alignment: Alignment.center,
          child: _frame == null
              ? Text(
                  _streaming ? 'Waiting for the first picture…' : 'Stream is off',
                  style: const TextStyle(color: dim, fontSize: 13),
                )
              : RawImage(image: _frame, fit: BoxFit.contain),
        ),
        const SizedBox(height: 10),
        Row(
          children: [
            _statCard('Battery', (s?.power ?? false) ? '${s!.battery}%' : '--'),
            _statCard('Recording', (s?.recording ?? false) ? 'Yes' : 'No'),
            _statCard('SD card', (s?.sdAvailable ?? false) ? 'Ready' : 'None'),
          ],
        ),
        const SizedBox(height: 14),
        Tooltip(
          message: 'Start or stop the live video',
          child: SizedBox(
            height: 48,
            child: FilledButton(
              style: FilledButton.styleFrom(
                backgroundColor: _streaming ? const Color(0xFF2A3646) : amber,
                foregroundColor: _streaming ? ink : Colors.black,
              ),
              onPressed: _toggleStream,
              child: Text(_streaming ? 'Stop stream' : 'Start stream'),
            ),
          ),
        ),
        const SizedBox(height: 8),
        Row(
          children: [
            Expanded(
              child: Tooltip(
                message: 'Save one picture to this phone',
                child: OutlinedButton(
                  onPressed: _busy
                      ? null
                      : () => _run(() async {
                            final bytes = await _api.capture();
                            await _saveBytes(bytes, 'xiaocam_$_stamp.jpg', 'image/jpeg');
                          }),
                  child: const Text('Save picture'),
                ),
              ),
            ),
            const SizedBox(width: 8),
            Expanded(
              child: Tooltip(
                message: 'Record 10 seconds of sound to this phone',
                child: OutlinedButton(
                  onPressed: _busy
                      ? null
                      : () => _run(() async {
                            _say('Recording 10 seconds of sound…');
                            final bytes = await _api.audio(10);
                            await _saveBytes(bytes, 'xiaocam_$_stamp.wav', 'audio/wav');
                          }),
                  child: const Text('Save sound'),
                ),
              ),
            ),
          ],
        ),
        const SizedBox(height: 8),
        Row(
          children: [
            Expanded(
              child: Tooltip(
                message: 'Download the current clip as a .tar of frames',
                child: OutlinedButton(
                  onPressed: _busy
                      ? null
                      : () => _run(() async {
                            _say('Downloading the current clip…');
                            final bytes = await _api.clip();
                            await _saveBytes(bytes, 'xiaocam_$_stamp.tar', 'application/x-tar');
                          }),
                  child: const Text('Download clip'),
                ),
              ),
            ),
            const SizedBox(width: 8),
            Expanded(
              child: Tooltip(
                message: 'Start or stop recording on the camera',
                child: OutlinedButton(
                  onPressed: _busy
                      ? null
                      : () => _run(() async {
                            final next = !(s?.recording ?? false);
                            await _api.setRecording(next);
                            setState(() => _status = null);
                            _say(next ? 'Recording on.' : 'Recording off.');
                          }),
                  child: Text((s?.recording ?? false) ? 'Stop recording' : 'Start recording'),
                ),
              ),
            ),
          ],
        ),
        const SizedBox(height: 12),
        const Text(
          'Pictures go to Pictures/XiaoCam, sound to Music/XiaoCam, and a clip downloads as a .tar of frames.',
          style: TextStyle(color: dim, fontSize: 11),
        ),
      ],
    );
  }

  Widget _statCard(String label, String value) {
    return Expanded(
      child: Container(
        margin: const EdgeInsets.only(right: 8),
        padding: const EdgeInsets.all(10),
        decoration: BoxDecoration(
          color: const Color(0xFF141C27),
          borderRadius: BorderRadius.circular(10),
        ),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            Text(value, style: const TextStyle(color: ink, fontSize: 16)),
            Text(label.toUpperCase(), style: const TextStyle(color: dim, fontSize: 10)),
          ],
        ),
      ),
    );
  }

  Widget _setupTab() {
    return ListView(
      padding: const EdgeInsets.only(top: 12, bottom: 8),
      children: [
        _section('Camera address', [
          TextField(
            controller: _host,
            decoration: const InputDecoration(
              labelText: 'Address',
              hintText: '192.168.4.1',
              border: OutlineInputBorder(),
            ),
          ),
          const SizedBox(height: 8),
          Row(
            children: [
              Expanded(
                child: TextField(
                  controller: _user,
                  decoration: const InputDecoration(
                    labelText: 'Login (optional)',
                    border: OutlineInputBorder(),
                  ),
                ),
              ),
              const SizedBox(width: 8),
              Expanded(
                child: TextField(
                  controller: _pass,
                  obscureText: true,
                  decoration: const InputDecoration(
                    labelText: 'Password',
                    border: OutlineInputBorder(),
                  ),
                ),
              ),
            ],
          ),
          const SizedBox(height: 10),
          Tooltip(
            message: 'Save the address and check that the camera answers',
            child: FilledButton(
              onPressed: () => _run(() async {
                await _saveSettings();
                _startStatusPolling();
                final s = await _api.status();
                setState(() => _status = s);
                _say('Camera answered at ${_host.text.trim()}.');
              }),
              child: const Text('Save and test'),
            ),
          ),
        ]),
        const SizedBox(height: 12),
        _section('Connect a new camera over Bluetooth', [
          const Text(
            'Bluetooth finds the camera and sends your Wi-Fi details. After that the app uses Wi-Fi only.',
            style: TextStyle(color: dim, fontSize: 12),
          ),
          const SizedBox(height: 10),
          Row(
            children: [
              Tooltip(
                message: 'Look for cameras nearby',
                child: FilledButton.icon(
                  onPressed: _scanning ? null : _scan,
                  icon: _scanning
                      ? const SizedBox(
                          width: 14,
                          height: 14,
                          child: CircularProgressIndicator(strokeWidth: 2),
                        )
                      : const Icon(Icons.bluetooth_searching, size: 18),
                  label: Text(_scanning ? 'Scanning' : 'Find cameras'),
                ),
              ),
            ],
          ),
          if (_bleStatus != null) ...[
            const SizedBox(height: 8),
            Text(_bleStatus!, style: const TextStyle(color: dim, fontSize: 12)),
          ],
          for (final r in _devices) ...[
            const SizedBox(height: 6),
            OutlinedButton(
              onPressed: () => _connect(r.device),
              child: Text(
                '${r.device.platformName.isEmpty ? "XiaoCam" : r.device.platformName}'
                '  ${r.device.remoteId.str}  (${r.rssi} dBm)',
                style: const TextStyle(fontSize: 12),
              ),
            ),
          ],
          const SizedBox(height: 10),
          TextField(
            controller: _wifiSsid,
            decoration: const InputDecoration(
              labelText: 'Wi-Fi name',
              border: OutlineInputBorder(),
            ),
          ),
          const SizedBox(height: 8),
          TextField(
            controller: _wifiPass,
            obscureText: true,
            decoration: const InputDecoration(
              labelText: 'Wi-Fi password',
              border: OutlineInputBorder(),
            ),
          ),
          const SizedBox(height: 10),
          Tooltip(
            message: 'Send these details to the camera over Bluetooth',
            child: FilledButton(
              onPressed: _connected == null ? null : _sendWifi,
              child: const Text('Send Wi-Fi to the camera'),
            ),
          ),
          const Text(
            'If the join fails, the camera keeps its own access point at 192.168.4.1.',
            style: TextStyle(color: dim, fontSize: 11),
          ),
        ]),
      ],
    );
  }

  Widget _section(String title, List<Widget> children) {
    return Container(
      width: double.infinity,
      padding: const EdgeInsets.all(14),
      decoration: BoxDecoration(
        color: panel,
        borderRadius: BorderRadius.circular(12),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Text(
            title.toUpperCase(),
            style: const TextStyle(color: dim, fontSize: 10, letterSpacing: 1),
          ),
          const SizedBox(height: 8),
          ...children,
        ],
      ),
    );
  }

  Future<void> _scan() async {
    setState(() {
      _scanning = true;
      _devices.clear();
      _bleStatus = 'Looking for cameras…';
    });
    final problem = await _ble.ensurePermissions();
    if (problem != null) {
      setState(() {
        _scanning = false;
        _bleStatus = problem;
      });
      return;
    }
    await _ble.scan(onResult: (r) {
      if (!mounted) return;
      if (_devices.any((d) => d.device.remoteId == r.device.remoteId)) return;
      setState(() => _devices.add(r));
    });
    if (!mounted) return;
    setState(() {
      _scanning = false;
      if (_devices.isEmpty) _bleStatus = 'No camera found. Is it powered on?';
    });
  }

  Future<void> _connect(BluetoothDevice device) async {
    setState(() => _bleStatus = 'Connecting to the camera…');
    try {
      await _ble.connect(device);
      setState(() {
        _connected = device;
        _bleStatus = 'Ready. Type your Wi-Fi name and password.';
      });
      _ble.networkUpdates.listen((json) {
        final ip = BleCamera.ipFromJson(json);
        if (ip != null && mounted) {
          setState(() {
            _host.text = ip;
            _bleStatus = 'Joined. Camera is at $ip';
          });
          _saveSettings();
          _startStatusPolling();
        }
      });
    } catch (e) {
      setState(() => _bleStatus = 'Could not connect: $e');
    }
  }

  Future<void> _sendWifi() async {
    if (_wifiSsid.text.trim().isEmpty) {
      _say('Type the Wi-Fi name first.', isError: true);
      return;
    }
    setState(() => _bleStatus = 'Sending the details…');
    try {
      await _ble.sendWifi(_wifiSsid.text.trim(), _wifiPass.text);
      setState(() => _bleStatus = 'Sent. The camera is joining…');
    } catch (e) {
      setState(() => _bleStatus = 'Send failed: $e');
    }
  }
}
