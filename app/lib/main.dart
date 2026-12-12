import 'dart:async';
import 'dart:ui' as ui;

import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';
import 'package:permission_handler/permission_handler.dart';
import 'package:shared_preferences/shared_preferences.dart';
import 'package:url_launcher/url_launcher.dart';

import 'api.dart';
import 'ble.dart';
import 'mjpeg.dart';

const Color amber = Color(0xFFF0A822);
const Color ink = Color(0xFFE6EDF3);
const Color dim = Color(0xFF9AA7B4);
const Color panel = Color(0xFF111823);
const Color danger = Color(0xFFE5534B);

/// The app version shown in About.
///
/// There is no package-info dependency, so this string is written by hand.
/// Keep it in step with `version:` in pubspec.yaml (currently 1.0.0+1, so
/// the user-facing number is 1.0.0).
const String kAppVersion = '1.0.0';

/// Where the coffee jar lives. Opened in the phone browser from About.
const String kBuyMeACoffeeUrl = 'https://buymeacoffee.com/einnovoeg';

/// The author's profile page. Opened in the phone browser from About.
const String kGitHubProfileUrl = 'https://github.com/Einnovoeg';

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
  static const MethodChannel _native = MethodChannel('xiaocam/native');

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
  String? _statusError;
  // Show/hide toggles for the two password fields. Each field can be read
  // back as plain text so the user can check a typo before sending.
  bool _showLoginPass = false;
  bool _showWifiPass = false;
  // True while _probeCandidates is trying the fallback addresses. Guards
  // against a second probe starting on the next polling tick.
  bool _probing = false;
  ui.Image? _frame;
  bool _streaming = false;
  bool _busy = false;
  String? _message;
  bool _messageIsError = false;

  final List<ScanResult> _devices = [];
  bool _scanning = false;
  String? _bleStatus;
  BluetoothDevice? _connected;

  List<Map<String, dynamic>> _wifiNetworks = [];
  bool _scanningWifi = false;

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
    await _useWifi();
    _startStatusPolling();
  }

  ///
  /// Sends the camera traffic out over Wi-Fi, not over a VPN or mobile data.
  /// A VPN app that takes all traffic also takes 192.168.x.x, and then the
  /// camera cannot be reached even when the phone is joined to its network.
  Future<void> _useWifi() async {
    try {
      final r = await _native.invokeMethod<String>('useWifiNetwork');
      debugPrint('[xiaocam] network bind: $r');
    } on PlatformException catch (e) {
      debugPrint('[xiaocam] network bind failed: ${e.message}');
    } on MissingPluginException {
      // An older build without the native side.
    }
  }

  Future<void> _saveSettings() async {
    final prefs = await SharedPreferences.getInstance();
    await prefs.setString('host', _host.text.trim());
    await prefs.setString('user', _user.text);
    await prefs.setString('pass', _pass.text);
  }

  CameraApi get _api => CameraApi(_host.text, _user.text, _pass.text);

  /// The one plain sentence shown when no address answers. The raw
  /// exception (port, errno, full URL) stays in the debug log only.
  static const String _plainNoAnswer =
      'The camera did not answer. Join the XiaoCam Wi-Fi '
      '(192.168.4.1), or tap Find camera again.';

  /// Candidate camera addresses, best first: the saved one, then the
  /// camera's own access-point address, then its name on a home network.
  /// Duplicates (after stripping scheme and trailing slash) are dropped, so
  /// a saved 192.168.4.1 is not tried twice.
  List<String> _candidateHosts() {
    String canon(String s) {
      var v = s.trim().toLowerCase();
      if (v.startsWith('http://')) v = v.substring(7);
      if (v.startsWith('https://')) v = v.substring(8);
      if (v.endsWith('/')) v = v.substring(0, v.length - 1);
      return v;
    }

    final seen = <String>{};
    final out = <String>[];
    for (final h in [_host.text.trim(), '192.168.4.1', 'xiaocam.local']) {
      if (h.isEmpty) continue;
      if (seen.add(canon(h))) out.add(h);
    }
    return out;
  }

  /// Tries each candidate address once, with a short wait per address.
  /// The first that answers /status wins: it becomes the saved address and
  /// its status is returned. Returns null when nothing answers; callers
  /// then drop the saved address (see _dropSavedHost) so the next try
  /// starts clean instead of retrying a dead address forever.
  Future<CameraStatus?> _probeCandidates() async {
    if (_probing) return null;
    _probing = true;
    try {
      for (final host in _candidateHosts()) {
        try {
          final api = CameraApi(host, _user.text, _pass.text);
          final s = await api.status(timeout: const Duration(seconds: 3));
          debugPrint('[xiaocam] probe answered at $host');
          if (mounted && canonHost(_host.text) != canonHost(host)) {
            setState(() => _host.text = host);
          }
          await _saveSettings();
          return s;
        } catch (e) {
          // Debug log only. The user sees the plain sentence, not this.
          debugPrint('[xiaocam] probe failed for $host: $e');
        }
      }
      return null;
    } finally {
      _probing = false;
    }
  }

  /// Same-host test used by _probeCandidates to avoid a needless rebuild.
  static String canonHost(String s) {
    var v = s.trim().toLowerCase();
    if (v.startsWith('http://')) v = v.substring(7);
    if (v.startsWith('https://')) v = v.substring(8);
    if (v.endsWith('/')) v = v.substring(0, v.length - 1);
    return v;
  }

  /// Forgets the saved camera address and falls back to the access-point
  /// address in the field. Called when a Bluetooth join fails and when no
  /// candidate answers, so a stale address (for example an old home-network
  /// address the camera no longer has) is never retried for ever.
  Future<void> _dropSavedHost() async {
    final prefs = await SharedPreferences.getInstance();
    await prefs.remove('host');
    if (mounted) setState(() => _host.text = '192.168.4.1');
  }

  /// Goes to the Setup tab and starts a fresh Bluetooth search. Used by the
  /// Find camera again buttons shown with a connection error.
  void _findCameraAgain() {
    _tabs.animateTo(1);
    _scan();
  }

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
        // Fast path: the saved/current address. This keeps the sideline
        // call every 3 seconds cheap when the camera is already found.
        final s = await _api.status(timeout: const Duration(seconds: 3));
        debugPrint('[xiaocam] status ok battery=${s.battery} recording=${s.recording}');
        if (mounted) {
          setState(() {
            _status = s;
            _statusError = null;
            if (_message == _plainNoAnswer) _message = null;
          });
        }
      } catch (e) {
        debugPrint('[xiaocam] status failed for ${_host.text.trim()}: $e');
        // The saved address may be stale (the camera moved), so probe the
        // fallbacks once. If nothing answers, show the plain sentence and
        // forget the saved address. Raw errors stay in the debug log.
        final s = await _probeCandidates();
        if (s != null) {
          if (mounted) {
            setState(() {
              _status = s;
              _statusError = null;
              if (_message == _plainNoAnswer) _message = null;
            });
          }
          return;
        }
        await _dropSavedHost();
        if (mounted) {
          setState(() {
            _statusError = _plainNoAnswer;
            _message ??= _plainNoAnswer;
            _messageIsError = true;
          });
        }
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
      final where = await _native.invokeMethod<String>(
        'save',
        {'bytes': bytes, 'name': name, 'mime': mime},
      );
      _say('Saved ${where ?? name}');
    } on PlatformException catch (e) {
      _say('Could not save: ${e.message}', isError: true);
    }
  }

  ///
  /// Asks the phone to build a real MP4: the camera's pictures become H.264,
  /// its sound becomes AAC, and both are joined and put in the gallery.
  /// The work happens in native code, because Dart cannot encode video.
  Future<void> _recordVideo() async {
    await _saveSettings();
    await _useWifi();
    _say('Recording 10 seconds of video…');
    final where = await _native.invokeMethod<String>('recordClip', {
      'base': _api.base,
      'user': _user.text,
      'pass': _pass.text,
      'seconds': 10,
      'name': 'xiaocam_$_stamp.mp4',
    });
    _say('Saved ${where ?? 'the video'}');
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
      // Debug log only. The user gets a short plain sentence, never the raw
      // library text (ports, errno numbers, full URLs).
      debugPrint('[xiaocam] action failed: $e');
      _say(_messageFor(e), isError: true);
    } finally {
      if (mounted) setState(() => _busy = false);
    }
  }

  /// Turns a library exception into one short plain sentence. Network and
  /// timeout failures (the camera simply did not answer) get the shared
  /// no-answer sentence; anything else is shown as-is but without the URL
  /// and port noise that dart:io bakes into SocketException text.
  static String _messageFor(Object e) {
    final t = e.toString().toLowerCase();
    if (t.contains('socketexception') ||
        t.contains('timeout') ||
        t.contains('connection') ||
        t.contains('failed host lookup') ||
        t.contains('no route to host')) {
      return _plainNoAnswer;
    }
    return '$e';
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
              // About lives in the header row, right after the title lines.
              Align(
                alignment: Alignment.centerRight,
                child: Tooltip(
                  message: 'About XiaoCam, licences and support',
                  child: IconButton(
                    // The bare info glyph, in the app amber so it matches the
                    // title. IconButton already shows the tooltip above.
                    icon: const Icon(Icons.info_outline, color: amber),
                    onPressed: () => _showAbout(context),
                  ),
                ),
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
                  child: Row(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: [
                      Expanded(
                        child: Text(
                          _message!,
                          style: TextStyle(
                            color: _messageIsError ? danger : amber,
                            fontSize: 13,
                          ),
                        ),
                      ),
                      if (_messageIsError)
                        Tooltip(
                          message: 'Search for the camera over Bluetooth again',
                          child: TextButton(
                            onPressed: _findCameraAgain,
                            child: const Text('Find camera again'),
                          ),
                        ),
                    ],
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
        if (_statusError != null && _message == null)
          Padding(
            padding: const EdgeInsets.only(top: 8),
            child: Text(
              _statusError!,
              style: const TextStyle(color: danger, fontSize: 12),
            ),
          ),
        if (_statusError != null) ...[
          const SizedBox(height: 8),
          Align(
            alignment: Alignment.centerLeft,
            child: Tooltip(
              message: 'Search for the camera over Bluetooth again',
              child: OutlinedButton.icon(
                onPressed: _findCameraAgain,
                icon: const Icon(Icons.bluetooth_searching, size: 18),
                label: const Text('Find camera again'),
              ),
            ),
          ),
        ],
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
                message: 'Record 10 seconds of video with sound into the gallery',
                child: OutlinedButton(
                  onPressed: _busy ? null : () => _run(_recordVideo),
                  child: const Text('Save video'),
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
          'Pictures go to Pictures/XiaoCam, sound to Music/XiaoCam, and a video with sound goes to Movies/XiaoCam.',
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
                  obscureText: !_showLoginPass,
                  decoration: InputDecoration(
                    labelText: 'Password',
                    border: const OutlineInputBorder(),
                    // Eye button: reads the password back as plain text so a
                    // typo can be caught before Save and test is tapped.
                    suffixIcon: Tooltip(
                      message: _showLoginPass ? 'Hide password' : 'Show password',
                      child: IconButton(
                        tooltip: _showLoginPass ? 'Hide password' : 'Show password',
                        icon: Icon(
                          _showLoginPass ? Icons.visibility_off : Icons.visibility,
                          size: 18,
                        ),
                        onPressed: () =>
                            setState(() => _showLoginPass = !_showLoginPass),
                      ),
                    ),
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
                // Probe all candidates, not just the typed address, so a
                // stale saved address cannot block the camera's own
                // access-point address from being found.
                final s = await _probeCandidates();
                if (s == null) {
                  await _dropSavedHost();
                  _say(_plainNoAnswer, isError: true);
                  setState(() => _statusError = _plainNoAnswer);
                  return;
                }
                setState(() {
                  _status = s;
                  _statusError = null;
                });
                _say('Camera answered.');
              }),
              child: const Text('Save and test'),
            ),
          ),
          if (_statusError != null) ...[
            const SizedBox(height: 8),
            Align(
              alignment: Alignment.centerLeft,
              child: Tooltip(
                message: 'Search for the camera over Bluetooth again',
                child: OutlinedButton.icon(
                  onPressed: _findCameraAgain,
                  icon: const Icon(Icons.bluetooth_searching, size: 18),
                  label: const Text('Find camera again'),
                ),
              ),
            ),
          ],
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
          Row(
            children: [
              Expanded(
                child: TextField(
                  controller: _wifiSsid,
                  decoration: const InputDecoration(
                    labelText: 'Wi-Fi name',
                    border: OutlineInputBorder(),
                  ),
                ),
              ),
              const SizedBox(width: 8),
              Tooltip(
                message: 'List the Wi-Fi networks this phone can see',
                child: OutlinedButton(
                  onPressed: _scanningWifi ? null : _scanWifiNetworks,
                  child: Text(_scanningWifi ? '…' : 'Scan'),
                ),
              ),
            ],
          ),
          for (final n in _wifiNetworks)
            Align(
              alignment: Alignment.centerLeft,
              child: TextButton.icon(
                onPressed: () => setState(() {
                  _wifiSsid.text = '${n['ssid']}';
                  _wifiNetworks = [];
                }),
                icon: Icon(
                  n['secure'] == true ? Icons.lock_outline : Icons.lock_open,
                  size: 16,
                ),
                label: Text('${n['ssid']}', style: const TextStyle(fontSize: 13)),
              ),
            ),
          const SizedBox(height: 8),
          TextField(
            controller: _wifiPass,
            obscureText: !_showWifiPass,
            decoration: InputDecoration(
              labelText: 'Wi-Fi password',
              border: const OutlineInputBorder(),
              // Eye button: reads the Wi-Fi password back as plain text so
              // the user can confirm it is correct before sending it to the
              // camera. This was the reported gap: no way to unmask it.
              suffixIcon: Tooltip(
                message: _showWifiPass ? 'Hide password' : 'Show password',
                child: IconButton(
                  tooltip: _showWifiPass ? 'Hide password' : 'Show password',
                  icon: Icon(
                    _showWifiPass ? Icons.visibility_off : Icons.visibility,
                    size: 18,
                  ),
                  onPressed: () =>
                      setState(() => _showWifiPass = !_showWifiPass),
                ),
              ),
            ),
          ),
          // Check row: the name and the password as they will be sent, so
          // the user reads both once before the send button is tappable.
          // The password here is always plain text on purpose.
          ValueListenableBuilder<TextEditingValue>(
            valueListenable: _wifiSsid,
            builder: (context, ssid, _) => ValueListenableBuilder<TextEditingValue>(
              valueListenable: _wifiPass,
              builder: (context, pass, _) {
                final name = ssid.text.trim();
                if (name.isEmpty) return const SizedBox.shrink();
                return Padding(
                  padding: const EdgeInsets.only(top: 6),
                  child: Text(
                    'Will send: $name${pass.text.isEmpty ? '' : ' / ${pass.text}'}',
                    style: const TextStyle(color: dim, fontSize: 12),
                  ),
                );
              },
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
      _ble.networkUpdates.listen((state) {
        if (!mounted) return;
        if (state.connected && state.ip.isNotEmpty) {
          setState(() {
            _host.text = state.ip;
            _bleStatus = 'Joined. Camera is at ${state.ip}';
          });
          _saveSettings();
          _startStatusPolling();
        } else if (state.error.isNotEmpty) {
          // Join failed. Forget the saved address so the app stops retrying
          // a stale home-network address; the camera stays reachable at its
          // own access point (the first fallback in _candidateHosts).
          _dropSavedHost();
          setState(() => _bleStatus = 'The camera says: ${state.error}');
        } else if (state.joining) {
          setState(() => _bleStatus = 'Camera is joining your Wi-Fi…');
        }
      });
    } catch (e) {
      debugPrint('[xiaocam] bluetooth connect failed: $e');
      setState(() => _bleStatus = 'Could not connect to the camera. Try Find cameras again.');
    }
  }

  /// Shows the Wi-Fi names this phone can see, so the user taps one instead of
  /// typing it. Android needs the location permission for this list.
  Future<void> _scanWifiNetworks() async {
    setState(() {
      _scanningWifi = true;
      _wifiNetworks = [];
    });
    try {
      if (!await Permission.locationWhenInUse.isGranted) {
        final status = await Permission.locationWhenInUse.request();
        if (!status.isGranted) {
          _say('Allow Location to list Wi-Fi networks.', isError: true);
          return;
        }
      }
      final list = await _native.invokeListMethod<Map<dynamic, dynamic>>('scanWifi');
      if (!mounted) return;
      setState(() {
        _wifiNetworks = (list ?? []).map((e) => e.cast<String, dynamic>()).toList();
      });
      if (_wifiNetworks.isEmpty) {
        _say('No networks listed. Turn Location on and tap Scan again.', isError: true);
      }
    } on PlatformException catch (e) {
      _say(e.message ?? 'The Wi-Fi scan failed.', isError: true);
    } finally {
      if (mounted) setState(() => _scanningWifi = false);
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
      await _useWifi();
    } catch (e) {
      debugPrint('[xiaocam] send wifi failed: $e');
      setState(() => _bleStatus = 'Send failed. Check the Wi-Fi name and password, then try again.');
    }
  }

  /// Opens the About dialog from the info button in the header.
  ///
  /// The dialog is a plain AlertDialog so it needs no navigation setup: it
  /// carries the app name, the short purpose line, the version, and the three
  /// actions. Each action is wrapped in its own Tooltip, like every other
  /// control in the app, so a long press (or a hover) always says what the
  /// button does before it is tapped.
  Future<void> _showAbout(BuildContext context) async {
    await showDialog<void>(
      context: context,
      builder: (dialogContext) => AlertDialog(
        // Same dark panel as the rest of the app, not the stock grey.
        backgroundColor: panel,
        // The dialog title uses the app amber; the body text keeps the two
        // dim/ink roles the theme already defines.
        title: const Text('XiaoCam', style: TextStyle(color: amber)),
        content: const Text(
          // One plain sentence about what the app is for. No network names,
          // no addresses: those belong to the user's own setup, not here.
          'Camera app for the Seeed XIAO ESP32-S3 Sense. '
          'It shows the live picture, saves pictures and sound to this phone, '
          'and sends Wi-Fi details to a new camera over Bluetooth.',
          style: TextStyle(color: dim, fontSize: 13),
        ),
        actions: [
          // Version is a label, not a button, but it still gets a tooltip so
          // the rule "every control explains itself" holds everywhere.
          Tooltip(
            message: 'Version of this app',
            child: const Padding(
              padding: EdgeInsets.only(right: 8),
              child: Text(
                'Version $kAppVersion',
                style: TextStyle(color: dim, fontSize: 12),
              ),
            ),
          ),
          // Coffee jar. Opens in the browser; failures are reported inside
          // the dialog (see _openExternalLink) rather than vanishing.
          Tooltip(
            message: 'Open the Buy Me a Coffee page in your browser',
            child: TextButton.icon(
              onPressed: () => _openExternalLink(dialogContext, kBuyMeACoffeeUrl),
              icon: const Icon(Icons.coffee, size: 18, color: amber),
              label: const Text('Buy me a coffee', style: TextStyle(color: amber)),
            ),
          ),
          // Author profile. Same treatment as the coffee link above.
          Tooltip(
            message: 'Open the author profile in your browser',
            child: TextButton.icon(
              onPressed: () => _openExternalLink(dialogContext, kGitHubProfileUrl),
              icon: const Icon(Icons.code, size: 18, color: amber),
              label: const Text('GitHub profile', style: TextStyle(color: amber)),
            ),
          ),
          // Flutter's built-in licence page: it lists every package and its
          // licence text, so nothing extra has to be kept up to date by hand.
          Tooltip(
            message: 'Show the licences of the software in this app',
            child: TextButton.icon(
              onPressed: () {
                Navigator.of(dialogContext).pop();
                showLicensePage(
                  context: context,
                  applicationName: 'XiaoCam',
                  applicationVersion: kAppVersion,
                  applicationLegalese:
                      'Camera app for the Seeed XIAO ESP32-S3 Sense.',
                );
              },
              icon: const Icon(Icons.article_outlined, size: 18, color: amber),
              label: const Text('Licences', style: TextStyle(color: amber)),
            ),
          ),
          // Plain close. The dialog also closes on a tap outside, but an
          // explicit button is clearer for new users.
          Tooltip(
            message: 'Close this About box',
            child: TextButton(
              onPressed: () => Navigator.of(dialogContext).pop(),
              child: const Text('Close', style: TextStyle(color: dim)),
            ),
          ),
        ],
      ),
    );
  }

  /// Opens [urlText] in the phone's browser, for the About links.
  ///
  /// Uses the external application mode so the link leaves the app instead of
  /// loading inside it (the app has no web view). Two failure paths are
  /// handled: launchUrl can throw (no browser, bad URL), and it can simply
  /// return false. Either way the user gets a message in the dialog instead
  /// of a silent nothing.
  Future<void> _openExternalLink(BuildContext context, String urlText) async {
    // Capture the messenger before the await: after it, the dialog context
    // may be gone, and using it would be both a lint error and a crash risk.
    final messenger = ScaffoldMessenger.of(context);
    final uri = Uri.tryParse(urlText);
    if (uri == null) {
      _showLinkError(messenger, 'That link looks wrong.');
      return;
    }
    try {
      final opened = await launchUrl(uri, mode: LaunchMode.externalApplication);
      if (!opened) {
        _showLinkError(messenger, 'No browser answered. Check the link and try again.');
      }
    } catch (_) {
      // launchUrl throws PlatformException when no app can handle the link.
      _showLinkError(messenger, 'No browser answered. Check the link and try again.');
    }
  }

  /// Shows a short error inside the About dialog.
  ///
  /// A SnackBar is used so the dialog stays open and the message appears over
  /// it; the app's own status line is at the bottom of the home page, behind
  /// the dialog, so it would not be seen. The messenger is passed in already
  /// captured, so this helper never touches a stale context itself.
  void _showLinkError(ScaffoldMessengerState messenger, String message) {
    messenger.showSnackBar(
      SnackBar(
        content: Text(message),
        backgroundColor: panel,
        behavior: SnackBarBehavior.floating,
      ),
    );
  }
}
