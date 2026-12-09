package com.xiaocam.app

import android.content.ContentValues
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.media.MediaMuxer
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import java.io.ByteArrayOutputStream
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.nio.ByteBuffer
import java.util.Base64

/**
 * Turns the camera's own streams into one MP4 file with picture and sound.
 *
 * The camera sends JPEG pictures (MJPEG on /stream) and a WAV file of 16 kHz
 * mono sound (/audio). A phone cannot put those straight into an MP4, so this
 * class does four steps:
 *
 *   1. collect the JPEG pictures for the requested number of seconds,
 *   2. download the sound for the same time and encode it as AAC,
 *   3. encode the pictures as H.264,
 *   4. join both tracks into one MP4 and put it in the phone's gallery.
 *
 * Everything runs on a worker thread; the caller gets the gallery path back.
 */
class ClipRecorder(private val context: Context) {

    /** One encoded chunk, ready to hand to MediaMuxer. */
    private class Sample(val timeUs: Long, val data: ByteArray, val flags: Int)

    /** An encoded track: its MediaFormat plus every chunk in time order. */
    private class Track(val format: MediaFormat, val samples: List<Sample>)

    /**
     * Records [seconds] of video with sound. Returns a path the user can read,
     * for example "Movies/XiaoCam/xiaocam_20261209_061500.mp4".
     */
    fun record(base: String, user: String, pass: String, seconds: Int, name: String): String {
        val frames = collectFrames(base, user, pass, seconds)
        if (frames.size < 2) {
            throw IllegalStateException(
                "The camera sent too few pictures. Check that the live stream works.",
            )
        }

        val pcm = collectSound(base, user, pass, seconds)
        val video = encodeVideo(frames)
        val audio = if (pcm.size > 4000) encodeAudio(pcm) else null

        val file = File.createTempFile("xiaocam_", ".mp4", context.cacheDir)
        try {
            mux(file, video, audio)
            return saveToGallery(file, name)
        } finally {
            file.delete()
        }
    }

    // ------------------------------------------------------------------
    // 1. Pictures from the camera
    // ------------------------------------------------------------------

    /**
     * Reads the MJPEG stream and cuts it into single JPEG pictures. The stream
     * has no frame headers we can trust, so it looks for the JPEG start marker
     * FF D8 and the end marker FF D9 in the byte flow.
     */
    private fun collectFrames(
        base: String,
        user: String,
        pass: String,
        seconds: Int,
    ): List<Pair<Long, ByteArray>> {
        val frames = ArrayList<Pair<Long, ByteArray>>()
        val connection = open("$base/stream", user, pass, readTimeoutMs = 15000)
        try {
            val input = connection.inputStream
            val buffer = ByteArray(16 * 1024)
            val frame = ByteArrayOutputStream(64 * 1024)
            var previous = -1
            var inFrame = false
            val start = System.nanoTime()
            val limit = seconds * 1_000_000_000L

            while (System.nanoTime() - start < limit) {
                val read = input.read(buffer)
                if (read < 0) break
                for (i in 0 until read) {
                    val value = buffer[i].toInt() and 0xFF
                    if (!inFrame) {
                        if (previous == 0xFF && value == 0xD8) {
                            inFrame = true
                            frame.reset()
                            frame.write(0xFF)
                            frame.write(0xD8)
                        }
                    } else {
                        frame.write(value)
                        if (previous == 0xFF && value == 0xD9) {
                            inFrame = false
                            frames.add(
                                Pair((System.nanoTime() - start) / 1000L, frame.toByteArray()),
                            )
                        }
                    }
                    previous = value
                }
            }
        } finally {
            connection.disconnect()
        }
        return frames
    }

    // ------------------------------------------------------------------
    // 2. Sound from the camera
    // ------------------------------------------------------------------

    /** Downloads the WAV file and returns its PCM bytes without the 44-byte header. */
    private fun collectSound(base: String, user: String, pass: String, seconds: Int): ByteArray {
        val connection = open("$base/audio?seconds=$seconds&save=0", user, pass, readTimeoutMs = 20000)
        try {
            val input = connection.inputStream
            val raw = input.readBytes()
            if (raw.size <= 44) return ByteArray(0)
            // Guard against a reply that is not a WAV file at all.
            val header = String(raw, 0, 4, Charsets.US_ASCII)
            return if (header == "RIFF") raw.copyOfRange(44, raw.size) else ByteArray(0)
        } finally {
            connection.disconnect()
        }
    }

    // ------------------------------------------------------------------
    // 3. Encode
    // ------------------------------------------------------------------

    /** Converts every picture to YUV, feeds the H.264 encoder and keeps its output. */
    private fun encodeVideo(frames: List<Pair<Long, ByteArray>>): Track {
        // The first picture sets the size. Encoders need even numbers, so drop a
        // single line or column if the camera sends an odd size.
        val probeJpeg = frames.first().second
        val probe = BitmapFactory.decodeByteArray(probeJpeg, 0, probeJpeg.size)
            ?: throw IllegalStateException("No picture could be read")
        val width = probe.width and 0xFFFE
        val height = probe.height and 0xFFFE
        probe.recycle()
        if (width < 16 || height < 16) throw IllegalStateException("The picture is too small")

        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        val samples = ArrayList<Sample>()
        var format: MediaFormat? = null
        val info = MediaCodec.BufferInfo()
        var lastStamp = 0L

        try {
            codec.configure(
                videoFormat(width, height),
                null,
                null,
                MediaCodec.CONFIGURE_FLAG_ENCODE,
            )
            codec.start()

            for ((timeUs, jpeg) in frames) {
                val decoded = BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size) ?: continue
                val ready = if (decoded.width == width && decoded.height == height) {
                    decoded
                } else {
                    Bitmap.createScaledBitmap(decoded, width, height, true)
                }

                // Timestamps must always move forward, even if two pictures
                // arrive in the same millisecond.
                val stamp = maxOf(timeUs, lastStamp + 1000L)
                lastStamp = stamp

                val index = codec.dequeueInputBuffer(20000)
                if (index >= 0) {
                    val image = codec.getInputImage(index)
                    if (image != null) {
                        fillYuv(image, ready)
                        image.close()
                        // The size is the full YUV420 buffer, not zero: zero made
                        // the encoder write an empty frame, and the finished file
                        // then had a video track with no picture in it.
                        codec.queueInputBuffer(index, 0, width * height * 3 / 2, stamp, 0)
                    }
                }

                if (ready !== decoded) ready.recycle()
                decoded.recycle()
                drain(codec, info, samples) { format = it }
            }

            // End of stream.
            val index = codec.dequeueInputBuffer(20000)
            if (index >= 0) {
                codec.queueInputBuffer(index, 0, 0, lastStamp + 66000,
                    MediaCodec.BUFFER_FLAG_END_OF_STREAM)
            }
            if (format != null && format!!.containsKey("csd-0").not()) {
                throw IllegalStateException("The video encoder gave no setup data")
            }
            drain(codec, info, samples, endOfStream = true) { format = it }
        } finally {
            runCatching { codec.stop() }
            codec.release()
        }

        val out = format ?: throw IllegalStateException("The video encoder gave no format")
        return Track(out, samples)
    }

    private fun videoFormat(width: Int, height: Int): MediaFormat =
        MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
            setInteger(
                MediaFormat.KEY_COLOR_FORMAT,
                MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible,
            )
            setInteger(MediaFormat.KEY_BIT_RATE, 3_000_000)
            setInteger(MediaFormat.KEY_FRAME_RATE, 15)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
        }

    /**
     * Copies one picture into the encoder's own YUV buffer. The encoder picks
     * the exact layout (planar or semi-planar), so the strides are read from the
     * image instead of assumed.
     */
    private fun fillYuv(image: android.media.Image, bitmap: Bitmap) {
        val width = image.width
        val height = image.height
        val pixels = IntArray(width * height)
        bitmap.getPixels(pixels, 0, width, 0, 0, width, height)

        val yPlane = image.planes[0]
        val uPlane = image.planes[1]
        val vPlane = image.planes[2]

        var position = 0
        for (row in 0 until height) {
            var offset = row * yPlane.rowStride
            for (col in 0 until width) {
                val colour = pixels[position++]
                val r = (colour shr 16) and 0xFF
                val g = (colour shr 8) and 0xFF
                val b = colour and 0xFF
                val y = ((66 * r + 129 * g + 25 * b + 128) shr 8) + 16
                yPlane.buffer.put(offset, y.coerceIn(0, 255).toByte())
                offset += yPlane.pixelStride
            }
        }

        // Colour channels are half the size in both directions.
        for (row in 0 until height step 2) {
            var uOffset = (row / 2) * uPlane.rowStride
            var vOffset = (row / 2) * vPlane.rowStride
            for (col in 0 until width step 2) {
                val colour = pixels[row * width + col]
                val r = (colour shr 16) and 0xFF
                val g = (colour shr 8) and 0xFF
                val b = colour and 0xFF
                val u = ((-38 * r - 74 * g + 112 * b + 128) shr 8) + 128
                val v = ((112 * r - 94 * g - 18 * b + 128) shr 8) + 128
                uPlane.buffer.put(uOffset, u.coerceIn(0, 255).toByte())
                vPlane.buffer.put(vOffset, v.coerceIn(0, 255).toByte())
                uOffset += uPlane.pixelStride
                vOffset += vPlane.pixelStride
            }
        }
    }

    /** Encodes the camera's 16 kHz mono sound as AAC. */
    private fun encodeAudio(pcm: ByteArray): Track {
        val format = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, 16000, 1).apply {
            setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
            setInteger(MediaFormat.KEY_BIT_RATE, 64000)
            setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384)
        }
        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
        val samples = ArrayList<Sample>()
        val info = MediaCodec.BufferInfo()
        var outFormat: MediaFormat? = null

        try {
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            codec.start()

            val chunk = 4096
            var offset = 0
            var fedSamples = 0L
            while (offset < pcm.size) {
                val size = minOf(chunk, pcm.size - offset)
                val index = codec.dequeueInputBuffer(20000)
                if (index >= 0) {
                    val buffer = codec.getInputBuffer(index) ?: continue
                    buffer.clear()
                    buffer.put(pcm, offset, size)
                    val timeUs = fedSamples * 1_000_000L / 16000L
                    codec.queueInputBuffer(index, 0, size, timeUs, 0)
                    fedSamples += (size / 2).toLong()
                    offset += size
                }
                drain(codec, info, samples) { outFormat = it }
            }

            val index = codec.dequeueInputBuffer(20000)
            if (index >= 0) {
                codec.queueInputBuffer(index, 0, 0, fedSamples * 1_000_000L / 16000L,
                    MediaCodec.BUFFER_FLAG_END_OF_STREAM)
            }
            drain(codec, info, samples, endOfStream = true) { outFormat = it }
        } finally {
            runCatching { codec.stop() }
            codec.release()
        }

        val out = outFormat ?: throw IllegalStateException("The sound encoder gave no format")
        return Track(out, samples)
    }

    /**
     * Takes finished chunks from an encoder. [onFormat] is called once, as soon
     * as the encoder tells us the real output format.
     */
    private fun drain(
        codec: MediaCodec,
        info: MediaCodec.BufferInfo,
        into: MutableList<Sample>,
        endOfStream: Boolean = false,
        onFormat: (MediaFormat) -> Unit,
    ) {
        while (true) {
            val index = codec.dequeueOutputBuffer(info, if (endOfStream) 10000 else 0)
            if (index == MediaCodec.INFO_TRY_AGAIN_LATER) {
                // Nothing ready. Before the end marker that is normal; after it
                // we wait a little, then stop so a stuck codec cannot hang us.
                if (endOfStream) return else return
            }
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                onFormat(codec.outputFormat)
                continue
            }
            if (index < 0) continue

            val buffer = codec.getOutputBuffer(index)
            // Codec setup data arrives as a config chunk; the muxer already has
            // it from the format, so writing it would break the first frame.
            val isConfig = info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0
            if (buffer != null && info.size > 0 && !isConfig) {
                val data = ByteArray(info.size)
                buffer.position(info.offset)
                buffer.get(data)
                into.add(Sample(info.presentationTimeUs, data, info.flags))
            }
            codec.releaseOutputBuffer(index, false)
            if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) return
        }
    }

    // ------------------------------------------------------------------
    // 4. Join the tracks and save
    // ------------------------------------------------------------------

    private fun mux(file: File, video: Track, audio: Track?) {
        val muxer = MediaMuxer(file.path, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
        try {
            val videoTrack = muxer.addTrack(video.format)
            val audioTrack = if (audio != null) muxer.addTrack(audio.format) else -1
            muxer.start()

            // MediaMuxer wants samples in time order, whatever their track.
            val all = ArrayList<Pair<Int, Sample>>(video.samples.size + (audio?.samples?.size ?: 0))
            for (sample in video.samples) all.add(Pair(videoTrack, sample))
            if (audio != null) for (sample in audio.samples) all.add(Pair(audioTrack, sample))
            all.sortBy { it.second.timeUs }

            for ((track, sample) in all) {
                val buffer = ByteBuffer.allocateDirect(sample.data.size)
                buffer.put(sample.data)
                buffer.position(0)
                val info = MediaCodec.BufferInfo().apply {
                    set(0, sample.data.size, sample.timeUs, sample.flags)
                }
                muxer.writeSampleData(track, buffer, info)
            }
            muxer.stop()
        } finally {
            muxer.release()
        }
    }

    /** Puts the finished file where the phone's gallery looks for videos. */
    private fun saveToGallery(file: File, name: String): String {
        val resolver = context.contentResolver
        val folder = Environment.DIRECTORY_MOVIES + "/XiaoCam"

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val values = ContentValues().apply {
                put(MediaStore.Video.Media.DISPLAY_NAME, name)
                put(MediaStore.Video.Media.MIME_TYPE, "video/mp4")
                put(MediaStore.Video.Media.RELATIVE_PATH, folder)
                put(MediaStore.Video.Media.IS_PENDING, 1)
            }
            val uri = resolver.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, values)
                ?: throw IllegalStateException("Could not create the video in the gallery")
            resolver.openOutputStream(uri)?.use { out ->
                file.inputStream().use { it.copyTo(out) }
            } ?: throw IllegalStateException("Could not write the video")
            values.clear()
            values.put(MediaStore.Video.Media.IS_PENDING, 0)
            resolver.update(uri, values, null, null)
            return "$folder/$name"
        }

        // Android 8 and 9: write straight into the public Movies folder.
        val directory = File(
            Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_MOVIES),
            "XiaoCam",
        )
        if (!directory.exists() && !directory.mkdirs()) {
            throw IllegalStateException("No writable folder for videos")
        }
        val target = File(directory, name)
        file.inputStream().use { input -> target.outputStream().use { input.copyTo(it) } }
        return target.path
    }

    // ------------------------------------------------------------------
    // HTTP
    // ------------------------------------------------------------------

    private fun open(
        url: String,
        user: String,
        pass: String,
        readTimeoutMs: Int,
    ): HttpURLConnection = (URL(url).openConnection() as HttpURLConnection).apply {
        connectTimeout = 8000
        readTimeout = readTimeoutMs
        if (user.isNotEmpty() || pass.isNotEmpty()) {
            val raw = "$user:$pass".toByteArray(Charsets.UTF_8)
            val token = Base64.getEncoder().encodeToString(raw)
            setRequestProperty("Authorization", "Basic $token")
        }
    }
}
