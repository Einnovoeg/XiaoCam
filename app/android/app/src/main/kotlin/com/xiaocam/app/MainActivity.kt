package com.xiaocam.app

import android.Manifest
import android.content.ContentValues
import android.content.Context
import android.content.pm.PackageManager
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.Uri
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.MediaStore
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import java.io.File

/**
 * Flutter host. The Dart side does the camera traffic; this class does the four
 * things Dart cannot do on its own:
 *
 *   save         write a downloaded file into MediaStore
 *   recordClip   build an MP4 with sound (see ClipRecorder)
 *   scanWifi     list the Wi-Fi names the phone can see
 *   useWifiNetwork  send this app's traffic out over Wi-Fi, not a VPN
 */
class MainActivity : FlutterActivity() {

    /**
     * Android 17 blocks local network traffic for apps that target API 37.
     * The prompt must come from the app, because a Dart socket cannot show one.
     */
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (Build.VERSION.SDK_INT >= 36 &&
            checkSelfPermission(LOCAL_NETWORK_PERMISSION) != PackageManager.PERMISSION_GRANTED
        ) {
            requestPermissions(arrayOf(LOCAL_NETWORK_PERMISSION), LOCAL_NETWORK_REQUEST)
        }
        watchWifi()
    }

    /**
     * Keeps this app's sockets on the Wi-Fi network as the phone joins and
     * leaves networks. Without this the app holds a dead network handle after
     * the camera reboots, and every request fails with errno 101 (unreachable)
     * until the app is restarted.
     */
    private fun watchWifi() {
        val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        val request = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
            .build()
        try {
            cm.registerNetworkCallback(
                request,
                object : ConnectivityManager.NetworkCallback() {
                    override fun onAvailable(network: Network) {
                        cm.bindProcessToNetwork(network)
                    }

                    override fun onLost(network: Network) {
                        if (cm.boundNetworkForProcess == network) cm.bindProcessToNetwork(null)
                    }
                },
            )
        } catch (_: Exception) {
            // A missing callback is not fatal: the Dart side asks again on start.
        }
    }

    companion object {
        private const val LOCAL_NETWORK_PERMISSION = "android.permission.ACCESS_LOCAL_NETWORK"
        private const val LOCAL_NETWORK_REQUEST = 4321
        private const val STORAGE_REQUEST = 4322
    }

    override fun configureFlutterEngine(engine: FlutterEngine) {
        super.configureFlutterEngine(engine)
        MethodChannel(engine.dartExecutor.binaryMessenger, "xiaocam/native")
            .setMethodCallHandler { call, result ->
                if (call.method == "recordClip") {
                    val base = call.argument<String>("base") ?: ""
                    val user = call.argument<String>("user") ?: ""
                    val pass = call.argument<String>("pass") ?: ""
                    val seconds = call.argument<Int>("seconds") ?: 10
                    val name = call.argument<String>("name") ?: "xiaocam.mp4"
                    if (base.isEmpty()) {
                        result.error("record_failed", "Type the camera address first", null)
                        return@setMethodCallHandler
                    }
                    // Android 8 and 9 need the storage permission to write to Movies.
                    if (Build.VERSION.SDK_INT <= Build.VERSION_CODES.P &&
                        checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) !=
                        PackageManager.PERMISSION_GRANTED
                    ) {
                        requestPermissions(
                            arrayOf(Manifest.permission.WRITE_EXTERNAL_STORAGE),
                            STORAGE_REQUEST,
                        )
                        result.error("record_failed", "Allow storage, then tap Save video again.", null)
                        return@setMethodCallHandler
                    }
                    // Encoding takes seconds, so it runs off the UI thread.
                    Thread {
                        try {
                            val where = ClipRecorder(applicationContext)
                                .record(base, user, pass, seconds, name)
                            runOnUiThread { result.success(where) }
                        } catch (t: Throwable) {
                            runOnUiThread {
                                result.error(
                                    "record_failed",
                                    t.message ?: "Could not build the video",
                                    null,
                                )
                            }
                        }
                    }.start()
                    return@setMethodCallHandler
                }
                if (call.method == "scanWifi") {
                    try {
                        result.success(scanWifi())
                    } catch (e: Exception) {
                        result.error("wifi_scan_failed", e.message ?: "Scan failed", null)
                    }
                    return@setMethodCallHandler
                }
                if (call.method == "useWifiNetwork") {
                    try {
                        result.success(bindToWifi())
                    } catch (e: Exception) {
                        result.error("bind_failed", e.message ?: "No Wi-Fi", null)
                    }
                    return@setMethodCallHandler
                }
                if (call.method != "save") {
                    result.notImplemented()
                    return@setMethodCallHandler
                }
                try {
                    val bytes = call.argument<ByteArray>("bytes")
                        ?: throw IllegalArgumentException("No bytes")
                    val name = call.argument<String>("name")
                        ?: throw IllegalArgumentException("No file name")
                    val mime = call.argument<String>("mime") ?: "application/octet-stream"
                    result.success(save(bytes, name, mime))
                } catch (e: Exception) {
                    result.error("save_failed", e.message ?: "Could not save the file", null)
                }
            }
    }

    /**
     * Sends this app's sockets out over Wi-Fi instead of the mobile default.
     *
     * Without this, a VPN app (for example ProtonVPN with "all traffic") owns
     * the default route, and the camera on the local network is unreachable:
     * the phone answered ARP for 192.168.4.1 but every TCP connection timed out.
     *
     * Returns a short label so the Dart side can show what happened.
     */
    private fun bindToWifi(): String {
        val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        var wifi: Network? = null
        for (network in cm.allNetworks) {
            val caps = cm.getNetworkCapabilities(network) ?: continue
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                wifi = network
                break
            }
        }
        cm.bindProcessToNetwork(wifi)
        return if (wifi == null) "no wifi" else "wifi"
    }

    /**
     * Nearby Wi-Fi names, so the user picks their own network instead of typing
     * it. Android lists results only when the app holds the location permission
     * and Location is on; both cases return a clear message rather than a
     * silently empty list.
     */
    private fun scanWifi(): List<Map<String, Any>> {
        val manager = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
            ?: throw IllegalStateException("This phone has no Wi-Fi")
        @Suppress("DEPRECATION")
        manager.startScan()

        val best = LinkedHashMap<String, Map<String, Any>>()
        @Suppress("DEPRECATION")
        for (result in manager.scanResults) {
            val ssid = result.SSID ?: continue
            if (ssid.isEmpty() || ssid == "<unknown ssid>") continue
            val secure = result.capabilities.contains("WPA") ||
                result.capabilities.contains("WEP")
            val previous = best[ssid]
            if (previous == null || (previous["level"] as Int) < result.level) {
                best[ssid] = mapOf(
                    "ssid" to ssid,
                    "level" to result.level,
                    "secure" to secure,
                )
            }
        }
        return best.values.sortedByDescending { it["level"] as Int }
    }

    /** Returns where the file went, as a path string for the user. */
    private fun save(bytes: ByteArray, name: String, mime: String): String {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val values = ContentValues().apply {
                put(MediaStore.MediaColumns.DISPLAY_NAME, name)
                put(MediaStore.MediaColumns.MIME_TYPE, mime)
                put(MediaStore.MediaColumns.RELATIVE_PATH, relativePathFor(mime))
            }
            val collection = when {
                mime.startsWith("image/") -> MediaStore.Images.Media.EXTERNAL_CONTENT_URI
                mime.startsWith("audio/") -> MediaStore.Audio.Media.EXTERNAL_CONTENT_URI
                else -> MediaStore.Downloads.EXTERNAL_CONTENT_URI
            }
            val uri: Uri = contentResolver.insert(collection, values)
                ?: throw IllegalStateException("Could not create the file")
            contentResolver.openOutputStream(uri)?.use { it.write(bytes) }
                ?: throw IllegalStateException("Could not write the file")
            return "${relativePathFor(mime)}/$name"
        }

        val publicDir = File(
            Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS),
            "XiaoCam",
        )
        if (publicDir.exists() || publicDir.mkdirs()) {
            val file = File(publicDir, name)
            file.writeBytes(bytes)
            return file.path
        }

        val base = getExternalFilesDir(Environment.DIRECTORY_DOWNLOADS) ?: filesDir
        val fallback = File(base, "XiaoCam")
        if (!fallback.exists() && !fallback.mkdirs()) {
            throw IllegalStateException("No writable folder for ${fallback.path}")
        }
        val file = File(fallback, name)
        file.writeBytes(bytes)
        return file.path
    }

    private fun relativePathFor(mime: String): String = when {
        mime.startsWith("image/") -> Environment.DIRECTORY_PICTURES + "/XiaoCam"
        mime.startsWith("audio/") -> Environment.DIRECTORY_MUSIC + "/XiaoCam"
        else -> Environment.DIRECTORY_DOWNLOADS + "/XiaoCam"
    }
}
