package com.xiaocam.app.util

import android.content.ContentValues
import android.content.Context
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import java.io.File

/**
 * Save a downloaded file where the phone's gallery and file manager can see it.
 *
 * Android 10 and newer: MediaStore, which needs no storage permission.
 * Android 8 and 9: the public Downloads folder, which needs
 * WRITE_EXTERNAL_STORAGE. If that folder cannot be made (permission refused,
 * or a locked-down device), the app falls back to its own external folder,
 * which always works.
 */
object Saver {

    /** Returns where the file was written, or throws with a readable reason. */
    fun save(context: Context, bytes: ByteArray, name: String, mime: String): String {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            return saveWithMediaStore(context, bytes, name, mime)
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

        val base = context.getExternalFilesDir(Environment.DIRECTORY_DOWNLOADS) ?: context.filesDir
        val fallbackDir = File(base, "XiaoCam")
        if (!fallbackDir.exists() && !fallbackDir.mkdirs()) {
            throw IllegalStateException("No writable folder for ${fallbackDir.path}")
        }
        val file = File(fallbackDir, name)
        file.writeBytes(bytes)
        return file.path
    }

    private fun saveWithMediaStore(
        context: Context,
        bytes: ByteArray,
        name: String,
        mime: String,
    ): String {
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
        val uri: Uri = context.contentResolver.insert(collection, values)
            ?: throw IllegalStateException("Could not create the file")
        context.contentResolver.openOutputStream(uri)?.use { it.write(bytes) }
            ?: throw IllegalStateException("Could not write the file")
        return "XiaoCam/$name"
    }

    private fun relativePathFor(mime: String): String = when {
        mime.startsWith("image/") -> Environment.DIRECTORY_PICTURES + "/XiaoCam"
        mime.startsWith("audio/") -> Environment.DIRECTORY_MUSIC + "/XiaoCam"
        else -> Environment.DIRECTORY_DOWNLOADS + "/XiaoCam"
    }
}
