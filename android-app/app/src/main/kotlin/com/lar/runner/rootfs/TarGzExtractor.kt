package com.lar.runner.rootfs

import android.system.Os
import java.io.BufferedInputStream
import java.io.ByteArrayInputStream
import java.io.File
import java.io.FileOutputStream
import java.io.InputStream
import java.nio.charset.StandardCharsets
import java.util.zip.GZIPInputStream

/**
 * Pure-Kotlin TAR+GZIP extractor tailored for Android without root:
 * - Converts TAR hardlinks (type '1') into relative symlinks so extraction never
 *   fails under Android SELinux (which denies link(2) in app_data_file).
 * - Handles Alpine .apk concatenated multi-member gzip streams by extracting the
 *   final data stream.
 * - Restores POSIX executable bits via Os.chmod and ignores device nodes under dev/.
 */
object TarGzExtractor {
    private const val BLOCK_SIZE = 512

    fun extractTarGz(
        inputBytes: ByteArray,
        destDir: File,
        isAlpineApk: Boolean = false
    ) {
        val streamBytes = if (isAlpineApk) {
            extractLastGzipMember(inputBytes)
        } else {
            inputBytes
        }
        GZIPInputStream(BufferedInputStream(ByteArrayInputStream(streamBytes))).use { gzis ->
            extractTarStream(gzis, destDir)
        }
    }

    fun extractTarGzStream(input: InputStream, destDir: File) {
        GZIPInputStream(BufferedInputStream(input)).use { gzis ->
            extractTarStream(gzis, destDir)
        }
    }

    private fun extractLastGzipMember(raw: ByteArray): ByteArray {
        var lastOffset = 0
        var i = 0
        while (i + 2 < raw.size) {
            if (raw[i] == 0x1f.toByte() && raw[i + 1] == 0x8b.toByte() && raw[i + 2] == 0x08.toByte()) {
                lastOffset = i
                i += 3
            } else {
                i++
            }
        }
        return if (lastOffset == 0) raw else raw.copyOfRange(lastOffset, raw.size)
    }

    private fun extractTarStream(input: InputStream, destDir: File) {
        destDir.mkdirs()
        val header = ByteArray(BLOCK_SIZE)
        val copyBuf = ByteArray(16 * 1024)
        var nextLongName: String? = null
        var nextLongLink: String? = null
        var paxPath: String? = null
        var paxLinkPath: String? = null

        while (readFully(input, header, BLOCK_SIZE)) {
            if (isZeroBlock(header)) break

            var name = parseString(header, 0, 100)
            val mode = parseOctal(header, 100, 8).toInt()
            val size = parseOctal(header, 124, 12)
            val typeFlag = header[156].toInt().toChar()
            var linkName = parseString(header, 157, 100)
            val prefix = parseString(header, 345, 155)
            if (prefix.isNotEmpty()) {
                name = "$prefix/$name"
            }

            // GNU long name / link extensions
            if (typeFlag == 'L' || typeFlag == 'K') {
                val data = readExactBytes(input, size)
                skipPadding(input, size)
                val str = String(data, StandardCharsets.UTF_8).trimEnd('\u0000')
                if (typeFlag == 'L') nextLongName = str else nextLongLink = str
                continue
            }

            // PAX extended header ('x' per-entry, 'g' global)
            if (typeFlag == 'x' || typeFlag == 'g') {
                val data = readExactBytes(input, size)
                skipPadding(input, size)
                if (typeFlag == 'x') {
                    val pax = parsePaxHeaders(String(data, StandardCharsets.UTF_8))
                    pax["path"]?.let { paxPath = it }
                    pax["linkpath"]?.let { paxLinkPath = it }
                }
                continue
            }

            nextLongName?.let { name = it; nextLongName = null }
            nextLongLink?.let { linkName = it; nextLongLink = null }
            paxPath?.let { name = it; paxPath = null }
            paxLinkPath?.let { linkName = it; paxLinkPath = null }

            val normName = normalizeEntryPath(name)
            if (normName.isEmpty() || shouldSkip(normName)) {
                skipBytes(input, size)
                skipPadding(input, size)
                continue
            }

            val outFile = File(destDir, normName)
            when (typeFlag) {
                '5' -> {
                    outFile.mkdirs()
                    safeChmod(outFile, if (mode != 0) (mode and 0x1ff) or 0x1c0 else 0x1ed)
                }
                '0', '\u0000' -> {
                    outFile.parentFile?.mkdirs()
                    if (outFile.exists() || isSymlink(outFile)) {
                        outFile.delete()
                    }
                    FileOutputStream(outFile).use { fos ->
                        var rem = size
                        while (rem > 0) {
                            val toRead = minOf(rem, copyBuf.size.toLong()).toInt()
                            val n = input.read(copyBuf, 0, toRead)
                            if (n <= 0) break
                            fos.write(copyBuf, 0, n)
                            rem -= n
                        }
                    }
                    skipPadding(input, size)
                    val safeMode = (mode and 0x1ff) or 0x180
                    safeChmod(outFile, safeMode)
                }
                '2' -> {
                    // Symlink
                    outFile.parentFile?.mkdirs()
                    if (outFile.exists() || isSymlink(outFile)) {
                        outFile.delete()
                    }
                    try {
                        Os.symlink(linkName, outFile.absolutePath)
                    } catch (_: Throwable) {
                    }
                    skipBytes(input, size)
                    skipPadding(input, size)
                }
                '1' -> {
                    // Hardlink -> convert to relative symlink for Android SELinux compliance
                    outFile.parentFile?.mkdirs()
                    if (outFile.exists() || isSymlink(outFile)) {
                        outFile.delete()
                    }
                    val targetNorm = normalizeEntryPath(linkName)
                    val rel = computeRelativePath(normName, targetNorm)
                    try {
                        Os.symlink(rel, outFile.absolutePath)
                    } catch (_: Throwable) {
                    }
                    skipBytes(input, size)
                    skipPadding(input, size)
                }
                else -> {
                    // Skip device nodes, FIFOs, etc.
                    skipBytes(input, size)
                    skipPadding(input, size)
                }
            }
        }
    }

    private fun shouldSkip(norm: String): Boolean =
        norm == "dev" ||
            norm.startsWith("dev/") ||
            norm.startsWith(".PKGINFO") ||
            norm.startsWith(".SIGN.") ||
            norm.startsWith(".pre-") ||
            norm.startsWith(".post-")

    private fun normalizeEntryPath(raw: String): String {
        val parts = ArrayList<String>()
        for (seg in raw.split('/')) {
            when (seg) {
                "", "." -> {}
                ".." -> if (parts.isNotEmpty()) parts.removeAt(parts.size - 1)
                else -> parts.add(seg)
            }
        }
        return parts.joinToString("/")
    }

    private fun computeRelativePath(fromFile: String, toFile: String): String {
        val fromDirs = fromFile.split('/').dropLast(1).filter { it.isNotEmpty() }
        val toParts = toFile.split('/').filter { it.isNotEmpty() }
        var common = 0
        while (common < fromDirs.size && common < toParts.size && fromDirs[common] == toParts[common]) {
            common++
        }
        val up = List(fromDirs.size - common) { ".." }
        val down = toParts.drop(common)
        return (up + down).joinToString("/")
    }

    private fun parsePaxHeaders(text: String): Map<String, String> {
        val map = HashMap<String, String>()
        var idx = 0
        while (idx < text.length) {
            val sp = text.indexOf(' ', idx)
            if (sp < 0) break
            val len = text.substring(idx, sp).toIntOrNull() ?: break
            val end = (idx + len).coerceAtMost(text.length)
            val record = text.substring(sp + 1, end).trimEnd('\n')
            val eq = record.indexOf('=')
            if (eq > 0) {
                map[record.substring(0, eq)] = record.substring(eq + 1)
            }
            if (len <= 0) break
            idx += len
        }
        return map
    }

    private fun isSymlink(file: File): Boolean = try {
        val st = Os.lstat(file.absolutePath)
        (st.st_mode and 0xf000) == 0xa000
    } catch (_: Throwable) {
        false
    }

    private fun safeChmod(file: File, mode: Int) {
        try {
            Os.chmod(file.absolutePath, mode)
        } catch (_: Throwable) {
        }
    }

    private fun isZeroBlock(buf: ByteArray): Boolean {
        for (b in buf) if (b.toInt() != 0) return false
        return true
    }

    private fun parseString(buf: ByteArray, offset: Int, len: Int): String {
        var end = offset
        val max = offset + len
        while (end < max && buf[end].toInt() != 0) end++
        return String(buf, offset, end - offset, StandardCharsets.UTF_8)
    }

    private fun parseOctal(buf: ByteArray, offset: Int, len: Int): Long {
        var value = 0L
        var i = offset
        val end = offset + len
        while (i < end && (buf[i] == ' '.code.toByte() || buf[i].toInt() == 0)) i++
        while (i < end && buf[i] in '0'.code.toByte()..'7'.code.toByte()) {
            value = (value shl 3) + (buf[i] - '0'.code.toByte())
            i++
        }
        return value
    }

    private fun readFully(input: InputStream, buf: ByteArray, len: Int): Boolean {
        var read = 0
        while (read < len) {
            val n = input.read(buf, read, len - read)
            if (n < 0) return false
            read += n
        }
        return true
    }

    private fun readExactBytes(input: InputStream, size: Long): ByteArray {
        val out = ByteArray(size.toInt())
        readFully(input, out, out.size)
        return out
    }

    private fun skipBytes(input: InputStream, count: Long) {
        var rem = count
        val scratch = ByteArray(4096)
        while (rem > 0) {
            val n = input.read(scratch, 0, minOf(rem, scratch.size.toLong()).toInt())
            if (n <= 0) break
            rem -= n
        }
    }

    private fun skipPadding(input: InputStream, size: Long) {
        val mod = (size % BLOCK_SIZE).toInt()
        if (mod != 0) {
            skipBytes(input, (BLOCK_SIZE - mod).toLong())
        }
    }
}
