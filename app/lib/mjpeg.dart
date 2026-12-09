import 'dart:async';
import 'dart:typed_data';

import 'package:http/http.dart' as http;

/// Reads the camera's MJPEG stream.
///
/// The stream is a sequence of JPEG images with no frame headers that matter,
/// so this looks for the start marker FF D8 and the end marker FF D9. Anything
/// between them (multipart boundaries included) is skipped on purpose.
class MjpegStream {
  final http.Client _client = http.Client();
  StreamSubscription<List<int>>? _sub;
  final BytesBuilder _buffer = BytesBuilder(copy: true);

  bool _inFrame = false;
  int _previous = -1;

  bool get isRunning => _sub != null;

  Future<void> start({
    required http.Request request,
    required void Function(Uint8List jpeg) onFrame,
    required void Function(String message) onError,
  }) async {
    await stop();
    try {
      final response = await _client.send(request);
      if (response.statusCode != 200) {
        onError('Stream failed: HTTP ${response.statusCode}');
        return;
      }
      _sub = response.stream.listen(
        (chunk) {
          for (final byte in chunk) {
            if (!_inFrame) {
              if (_previous == 0xFF && byte == 0xD8) {
                _inFrame = true;
                _buffer.clear();
                _buffer.add(<int>[0xFF, 0xD8]);
              }
            } else {
              _buffer.addByte(byte);
              if (_previous == 0xFF && byte == 0xD9) {
                _inFrame = false;
                onFrame(_buffer.takeBytes());
                _buffer.clear();
              }
            }
            _previous = byte;
          }
        },
        onError: (Object e) => onError('Stream stopped: $e'),
        onDone: () => onError('Stream ended'),
        cancelOnError: true,
      );
    } catch (e) {
      onError('Stream failed: $e');
    }
  }

  Future<void> stop() async {
    await _sub?.cancel();
    _sub = null;
    _buffer.clear();
    _inFrame = false;
    _previous = -1;
  }
}
