package com.xiaocam.app.net

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import okhttp3.OkHttpClient
import okhttp3.Request
import java.io.BufferedInputStream
import java.io.IOException
import java.io.InputStream

/**
 * Reader for the camera's MJPEG stream (GET /stream).
 *
 * The stream is a plain sequence of JPEG images with no frame headers, so the
 * reader looks for the JPEG start marker (FF D8 FF) and the end marker
 * (FF D9). It decodes each frame and hands it to [onFrame]. Frames that fail to
 * decode are skipped: a dropped frame is better than a dead screen.
 */
class MjpegStream(
    private val client: OkHttpClient,
    private val request: Request,
) {
    private var job: Job? = null

    fun start(
        scope: CoroutineScope,
        onFrame: (Bitmap) -> Unit,
        onState: (String) -> Unit,
    ) {
        stop()
        job = scope.launch(Dispatchers.IO) {
            var response: okhttp3.Response? = null
            try {
                response = client.newCall(request).execute()
                if (!response.isSuccessful) {
                    onState("Stream failed: HTTP ${response.code}")
                    return@launch
                }
                val body = response.body ?: run {
                    onState("Stream returned no data")
                    return@launch
                }
                onState("")
                readFrames(body.byteStream(), onFrame)
                onState("Stream ended")
            } catch (e: IOException) {
                // A cancelled job lands here too; only report real failures.
                if (job?.isActive == true) onState("Stream stopped: ${e.message}")
            } finally {
                runCatching { response?.close() }
            }
        }
    }

    private fun readFrames(input: InputStream, onFrame: (Bitmap) -> Unit) {
        val stream = BufferedInputStream(input, 32 * 1024)
        val frame = java.io.ByteArrayOutputStream(160 * 1024)

        var inFrame = false
        var previous = -1
        var current = stream.read()

        while (current != -1) {
            if (!inFrame) {
                // Find SOI: FF D8 FF
                if (previous == 0xFF && current == 0xD8) {
                    inFrame = true
                    frame.reset()
                    frame.write(0xFF)
                    frame.write(0xD8)
                }
            } else {
                frame.write(current)
                // End of image: FF D9
                if (previous == 0xFF && current == 0xD9) {
                    inFrame = false
                    val bytes = frame.toByteArray()
                    val bitmap = BitmapFactory.decodeByteArray(bytes, 0, bytes.size)
                    if (bitmap != null) onFrame(bitmap)
                    frame.reset()
                }
            }
            previous = current
            current = stream.read()

            // A runaway buffer means the markers are out of step; start over.
            if (frame.size() > 4 * 1024 * 1024) {
                frame.reset()
                inFrame = false
            }
        }
    }

    fun stop() {
        job?.cancel()
        job = null
    }
}
