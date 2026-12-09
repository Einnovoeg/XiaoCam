package com.xiaocam.app

import android.content.ContentValues
import android.content.Context
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import java.io.File

/**
 * Flutter host. The only native work here is saving a file the Dart side has
 * already downloaded: Dart cannot insert into MediaStore on its own without a
 * package, and this keeps the Android behaviour in one small, testable place.
 */
class MainActivity : FlutterActivity() {

    override fun configureFlutterEngine(engine: FlutterEngine) {
        super.configureFlutterEngine(engine)
        MethodChannel(engine.dartExecutor.binaryMessenger, "xiaocam/save")
            .setMethodCallHandler { call, result ->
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
