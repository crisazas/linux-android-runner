package com.lar.runner.updater

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.OpenableColumns
import java.io.File
import java.io.FileNotFoundException

/**
 * Minimal, zero-dependency ContentProvider that serves downloaded APK updates
 * exclusively from `<cacheDir>/updates/` to Android's system PackageInstaller.
 */
class UpdateApkProvider : ContentProvider() {
    companion object {
        const val AUTHORITY = "com.lar.runner.apkprovider"

        fun uriForApk(fileName: String): Uri =
            Uri.parse("content://$AUTHORITY/updates/$fileName")
    }

    override fun onCreate(): Boolean = true

    private fun resolveSafeFile(uri: Uri): File? {
        val ctx = context ?: return null
        val segments = uri.pathSegments
        if (segments.size != 2 || segments[0] != "updates") return null
        val name = segments[1]
        if (!name.matches(Regex("[A-Za-z0-9._-]+\\.apk"))) return null
        val updatesDir = File(ctx.cacheDir, "updates").canonicalFile
        val target = File(updatesDir, name).canonicalFile
        if (!target.path.startsWith(updatesDir.path + File.separator)) return null
        return target
    }

    override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
        val file = resolveSafeFile(uri)
            ?: throw FileNotFoundException("Invalid update URI: $uri")
        if (!file.isFile) throw FileNotFoundException("APK not found: ${file.name}")
        return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY)
    }

    override fun getType(uri: Uri): String = "application/vnd.android.package-archive"

    override fun query(
        uri: Uri,
        projection: Array<out String>?,
        selection: String?,
        selectionArgs: Array<out String>?,
        sortOrder: String?
    ): Cursor? {
        val file = resolveSafeFile(uri) ?: return null
        val cols = projection ?: arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE)
        val cursor = MatrixCursor(cols, 1)
        val row = Array<Any?>(cols.size) { idx ->
            when (cols[idx]) {
                OpenableColumns.DISPLAY_NAME -> file.name
                OpenableColumns.SIZE -> file.length()
                else -> null
            }
        }
        cursor.addRow(row)
        return cursor
    }

    override fun insert(uri: Uri, values: ContentValues?): Uri? = null
    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
    override fun update(uri: Uri, values: ContentValues?, selection: String?, selectionArgs: Array<out String>?): Int = 0
}
