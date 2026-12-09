import 'dart:convert';
import 'dart:typed_data';

import 'package:http/http.dart' as http;

/// What the camera reports on GET /status.
class CameraStatus {
  final bool recording;
  final bool motionEnabled;
  final bool sdAvailable;
  final bool power;
  final int battery;
  final int batteryMv;
  final int rssi;
  final String ip;
  final String clipDir;

  const CameraStatus({
    required this.recording,
    required this.motionEnabled,
    required this.sdAvailable,
    required this.power,
    required this.battery,
    required this.batteryMv,
    required this.rssi,
    required this.ip,
    required this.clipDir,
  });

  factory CameraStatus.fromJson(Map<String, dynamic> j) => CameraStatus(
        recording: j['recording'] == true,
        motionEnabled: j['motionEnabled'] == true,
        sdAvailable: j['sdAvailable'] == true,
        power: j['power'] == true,
        battery: (j['battery'] as num?)?.toInt() ?? 0,
        batteryMv: (j['batteryMv'] as num?)?.toInt() ?? 0,
        rssi: (j['rssi'] as num?)?.toInt() ?? 0,
        ip: (j['ip'] ?? '') as String,
        clipDir: (j['clipDir'] ?? '') as String,
      );
}

/// Thin HTTP client for the firmware. Every call needs the login when the
/// camera has one set, so the header is built once from what the user typed.
class CameraApi {
  final String base;
  final Map<String, String> _headers;

  CameraApi(String host, String user, String pass)
      : base = normalize(host),
        _headers = buildHeaders(user, pass);

  static String normalize(String host) {
    var h = host.trim();
    if (h.endsWith('/')) h = h.substring(0, h.length - 1);
    if (h.isEmpty) return '';
    if (!h.startsWith('http://') && !h.startsWith('https://')) {
      h = 'http://$h';
    }
    return h;
  }

  static Map<String, String> buildHeaders(String user, String pass) {
    if (user.isEmpty && pass.isEmpty) return const {};
    final raw = utf8.encode('$user:$pass');
    return {'Authorization': 'Basic ${base64Encode(raw)}'};
  }

  Uri _uri(String path, [String? query]) {
    if (base.isEmpty) throw StateError('No camera address set');
    return Uri.parse(query == null ? '$base$path' : '$base$path?$query');
  }

  Future<CameraStatus> status() async {
    final r = await http
        .get(_uri('/status'), headers: _headers)
        .timeout(const Duration(seconds: 8));
    if (r.statusCode != 200) {
      throw Exception('HTTP ${r.statusCode}');
    }
    return CameraStatus.fromJson(jsonDecode(r.body) as Map<String, dynamic>);
  }

  /// One JPEG frame, straight from the camera.
  Future<Uint8List> capture() => _bytes('/capture', 'save=0');

  /// Ten seconds of sound as a WAV file.
  Future<Uint8List> audio([int seconds = 10]) =>
      _bytes('/audio', 'seconds=$seconds&save=0');

  /// The current clip as one TAR of JPEG frames.
  Future<Uint8List> clip() => _bytes('/download', 'clip=current');

  Future<Uint8List> _bytes(String path, String query) async {
    final r = await http
        .get(_uri(path, query), headers: _headers)
        .timeout(const Duration(seconds: 40));
    if (r.statusCode != 200) {
      throw Exception('HTTP ${r.statusCode}');
    }
    return r.bodyBytes;
  }

  /// The firmware toggles, so read the state first and toggle only if needed.
  Future<void> setRecording(bool on) async {
    final now = (await status()).recording;
    if (now == on) return;
    final r = await http
        .get(_uri('/control', 'action=toggle'), headers: _headers)
        .timeout(const Duration(seconds: 8));
    if (r.statusCode != 200) throw Exception('HTTP ${r.statusCode}');
  }

  /// Request for the MJPEG stream; the caller keeps it open indefinitely.
  http.Request streamRequest() {
    final req = http.Request('GET', _uri('/stream'));
    req.headers.addAll(_headers);
    return req;
  }
}
