package com.xiaocam.app.data

import android.content.Context
import android.content.SharedPreferences

/**
 * Where the camera lives and which credentials to send.
 *
 * Host is stored as the user typed it ("192.168.4.1" or "192.168.1.47:8080").
 * Credentials are optional: the firmware currently ships with authentication
 * disabled, but the app sends a Basic header whenever a username is set so it
 * keeps working once authentication is switched on.
 */
data class CameraConfig(
    val host: String,
    val username: String,
    val password: String,
) {
    val baseUrl: String
        get() {
            val h = host.trim().removeSuffix("/")
            if (h.isEmpty()) return ""
            return if (h.startsWith("http://") || h.startsWith("https://")) h else "http://$h"
        }

    /** null when no credentials are configured, so no header is sent at all. */
    val basicAuthHeader: String?
        get() {
            if (username.isEmpty() && password.isEmpty()) return null
            val raw = "$username:$password".toByteArray(Charsets.UTF_8)
            return "Basic " + android.util.Base64.encodeToString(raw, android.util.Base64.NO_WRAP)
        }

    val isConfigured: Boolean get() = baseUrl.isNotEmpty()
}

class CameraPrefs(context: Context) {
    private val prefs: SharedPreferences =
        context.getSharedPreferences("xiaocam", Context.MODE_PRIVATE)

    fun load(): CameraConfig = CameraConfig(
        host = prefs.getString(KEY_HOST, DEFAULT_HOST) ?: DEFAULT_HOST,
        username = prefs.getString(KEY_USER, "") ?: "",
        password = prefs.getString(KEY_PASS, "") ?: "",
    )

    fun save(config: CameraConfig) {
        prefs.edit()
            .putString(KEY_HOST, config.host.trim())
            .putString(KEY_USER, config.username)
            .putString(KEY_PASS, config.password)
            .apply()
    }

    private companion object {
        const val KEY_HOST = "host"
        const val KEY_USER = "username"
        const val KEY_PASS = "password"
        // The firmware's own access point, which is what a first run sees.
        const val DEFAULT_HOST = "192.168.4.1"
    }
}
