package com.xiaocam.app.net

import com.xiaocam.app.data.CameraConfig
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import org.json.JSONObject
import java.io.IOException
import java.util.concurrent.TimeUnit

/** Mirror of the firmware's GET /status payload. */
data class CameraStatus(
    val recording: Boolean,
    val motionEnabled: Boolean,
    val clipDir: String,
    val protected: Boolean,
    val frames: Long,
    val maxClips: Int,
    val motionThreshold: Long,
    val sdAvailable: Boolean,
    val apMode: Boolean,
    val rssi: Int,
    val ip: String,
    val battery: Int = 0,
    val batteryMv: Long = 0,
    val power: Boolean = false,   // true when a battery divider is fitted
)

/**
 * Every image control the firmware exposes, with the range it accepts.
 * Ranges mirror setSensorVar() in src/main.cpp -- keep the two in step.
 */
data class TuningSpec(
    val key: String,
    val label: String,
    val min: Int,
    val max: Int,
    val default: Int,
)

object Tuning {
    val sliders: List<TuningSpec> = listOf(
        TuningSpec("brightness", "Brightness", -2, 2, 0),
        TuningSpec("contrast", "Contrast", -2, 2, 0),
        TuningSpec("saturation", "Saturation", -2, 2, 0),
        TuningSpec("sharpness", "Sharpness", -3, 3, 0),
        TuningSpec("denoise", "Denoise", 0, 8, 0),
        TuningSpec("ae_level", "Exposure level", -2, 2, 0),
        TuningSpec("gainceiling", "Gain ceiling", 0, 6, 0),
        TuningSpec("agc_gain", "Manual gain", 0, 30, 0),
        TuningSpec("ae_value", "Manual exposure", 0, 1200, 204),
        TuningSpec("special_effect", "Special effect", 0, 6, 0),
        TuningSpec("wb_mode", "White balance mode", 0, 4, 0),
    )

    val toggles: List<TuningSpec> = listOf(
        TuningSpec("awb", "Auto white balance", 0, 1, 1),
        TuningSpec("awb_gain", "AWB gain", 0, 1, 1),
        TuningSpec("aec", "Auto exposure", 0, 1, 1),
        TuningSpec("aec2", "DSP auto exposure", 0, 1, 0),
        TuningSpec("agc", "Auto gain", 0, 1, 1),
        TuningSpec("bpc", "Black pixel correction", 0, 1, 0),
        TuningSpec("wpc", "White pixel correction", 0, 1, 1),
        TuningSpec("raw_gma", "Raw gamma", 0, 1, 1),
        TuningSpec("lenc", "Lens correction", 0, 1, 1),
        TuningSpec("dcw", "Downsize enable", 0, 1, 1),
        TuningSpec("hmirror", "Mirror horizontally", 0, 1, 0),
        TuningSpec("vflip", "Flip vertically", 0, 1, 0),
        TuningSpec("colorbar", "Colour bar", 0, 1, 0),
    )

    /** Option labels, index-aligned with the firmware's CAMERA_*_OPTIONS arrays. */
    val resolutionLabels = listOf(
        "UXGA 2048x1536", "SXGA 1600x1200", "HD 1280x720", "XGA 1024x720",
        "SVGA 800x600", "VGA 640x480", "HQVGA 400x300", "QVGA 320x240", "QQVGA 160x120",
    )
    val qualityLabels = listOf(
        "10 (best)", "11", "12", "15", "18", "25", "35", "50", "63 (smallest)",
    )
    val motionThresholdLabels = listOf(
        "5 (most sensitive)", "10", "15", "18", "20", "25", "30", "35", "40 (least sensitive)",
    )
    val frameIntervalValues = listOf(10, 20, 50, 100, 200, 500, 1000, 2000, 5000)
}

/** All current settings, as returned by GET /sensor. */
class SensorState(private val raw: JSONObject) {
    fun int(key: String, fallback: Int = 0): Int =
        if (raw.has(key)) raw.optInt(key, fallback) else fallback

    fun bool(key: String, fallback: Boolean = false): Boolean =
        if (raw.has(key)) raw.optInt(key, if (fallback) 1 else 0) != 0 else fallback
}

class CameraApi(private val config: CameraConfig) {

    private val client: OkHttpClient = OkHttpClient.Builder()
        .connectTimeout(8, TimeUnit.SECONDS)
        .readTimeout(15, TimeUnit.SECONDS)
        .build()

    /** Streaming needs no read timeout; it stays open indefinitely. */
    private val streamClient: OkHttpClient = client.newBuilder()
        .readTimeout(0, TimeUnit.MILLISECONDS)
        .retryOnConnectionFailure(true)
        .build()

    val streamClientForMjpeg: OkHttpClient get() = streamClient

    private fun url(path: String, query: String? = null): String {
        val base = config.baseUrl
        if (base.isEmpty()) throw IOException("No camera address configured")
        return if (query.isNullOrEmpty()) "$base$path" else "$base$path?$query"
    }

    private fun requestBuilder(url: String): Request.Builder {
        val b = Request.Builder().url(url)
        config.basicAuthHeader?.let { b.header("Authorization", it) }
        return b
    }

    private suspend fun getString(path: String, query: String? = null): String =
        withContext(Dispatchers.IO) {
            requestBuilder(url(path, query)).get().build().let { req ->
                client.newCall(req).execute().use { resp ->
                    if (!resp.isSuccessful) {
                        throw IOException("$path failed: HTTP ${resp.code}")
                    }
                    resp.body?.string() ?: throw IOException("$path returned no body")
                }
            }
        }

    suspend fun status(): CameraStatus = withContext(Dispatchers.IO) {
        val o = JSONObject(getString("/status"))
        CameraStatus(
            recording = o.optBoolean("recording"),
            motionEnabled = o.optBoolean("motionEnabled"),
            clipDir = o.optString("clipDir", ""),
            protected = o.optBoolean("protected"),
            frames = o.optLong("frames"),
            maxClips = o.optInt("maxClips"),
            motionThreshold = o.optLong("motionThreshold"),
            sdAvailable = o.optBoolean("sdAvailable"),
            apMode = o.optBoolean("apMode"),
            rssi = o.optInt("rssi"),
            ip = o.optString("ip", ""),
            battery = o.optInt("battery"),
            batteryMv = o.optLong("batteryMv"),
            power = o.optBoolean("power"),
        )
    }

    /**
     * Record sound only (GET /audio). The camera answers with a WAV file, so the
     * bytes can go straight to the phone with no SD card involved.
     */
    suspend fun audio(seconds: Int = 10): ByteArray = withContext(Dispatchers.IO) {
        val req = requestBuilder(url("/audio", "seconds=$seconds&save=0")).get().build()
        client.newCall(req).execute().use { resp ->
            if (!resp.isSuccessful) throw IOException("audio failed: HTTP ${resp.code}")
            resp.body?.bytes() ?: throw IOException("audio returned no body")
        }
    }

    /** Whole current clip as one TAR (GET /download?clip=current). */
    suspend fun downloadClip(): ByteArray = withContext(Dispatchers.IO) {
        val req = requestBuilder(url("/download", "clip=current")).get().build()
        client.newCall(req).execute().use { resp ->
            if (!resp.isSuccessful) throw IOException("clip failed: HTTP ${resp.code}")
            resp.body?.bytes() ?: throw IOException("clip returned no body")
        }
    }

    /** The firmware toggle has no "set" form, so read first and toggle only when needed. */
    suspend fun setRecording(on: Boolean) {
        val now = status().recording
        if (now != on) action("toggle")
    }

    suspend fun sensor(): SensorState = withContext(Dispatchers.IO) {
        SensorState(JSONObject(getString("/sensor")))
    }

    /** Single JPEG frame, straight from the camera. No SD card involved. */
    suspend fun capture(saveToSd: Boolean = false): ByteArray = withContext(Dispatchers.IO) {
        val req = requestBuilder(url("/capture", "save=${if (saveToSd) 1 else 0}")).get().build()
        client.newCall(req).execute().use { resp ->
            if (!resp.isSuccessful) throw IOException("capture failed: HTTP ${resp.code}")
            resp.body?.bytes() ?: throw IOException("capture returned no body")
        }
    }

    /** CameraWebServer-style single-value setter: /control?var=&val= */
    suspend fun setVar(name: String, value: Int) {
        withContext(Dispatchers.IO) {
            val q = "var=${java.net.URLEncoder.encode(name, "UTF-8")}" +
                "&val=${java.net.URLEncoder.encode(value.toString(), "UTF-8")}"
            val body = getString("/control", q)
            if (!body.trim().equals("OK", ignoreCase = true)) {
                throw IOException("control rejected $name=$value: $body")
            }
        }
    }

    suspend fun action(name: String) {
        withContext(Dispatchers.IO) { getString("/control", "action=$name") }
    }

    /** Recording / motion / frame-rate settings, applied and persisted together. */
    suspend fun saveSettings(params: Map<String, Int>) {
        withContext(Dispatchers.IO) {
            val q = params.entries.joinToString("&") { (k, v) ->
                "${java.net.URLEncoder.encode(k, "UTF-8")}=${java.net.URLEncoder.encode(v.toString(), "UTF-8")}"
            }
            val req = requestBuilder(url("/settings", q))
                .post(ByteArray(0).toRequestBody(null))
                .build()
            client.newCall(req).execute().use { resp ->
                if (!resp.isSuccessful) throw IOException("settings failed: HTTP ${resp.code}")
            }
        }
    }

    fun streamRequest(): Request = requestBuilder(url("/stream")).get().build()
}
