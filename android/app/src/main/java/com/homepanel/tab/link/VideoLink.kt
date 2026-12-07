package com.homepanel.tab.link

import android.graphics.Bitmap
import android.media.Image
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.util.Log
import java.io.DataInputStream
import java.io.InputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.security.SecureRandom
import com.homepanel.tab.link.LancapLink.Companion.be
import com.homepanel.tab.link.LancapLink.Companion.fromHex
import com.homepanel.tab.link.LancapLink.Companion.hmac
import com.homepanel.tab.link.LancapLink.Companion.sameBytes
import com.homepanel.tab.link.LancapLink.Companion.toHex

// The caller's picture from LANcap while a lobby door call rings (receive only).
// Protocol (canonical: LANcap/ebyte/rootfs/overlay/usr/local/sbin/lancap-events, header "Video"), TCP VIDEO port 8893:
//   LANcap HELLO|LANcap|<nL>; panel AUTH|<nP>|<mac("VP|" nL nP)>; LANcap OK|<mac("VL|" nP nL)>, checked here.
//   kenc = HMAC(key, "venc|" nL nP), kmac = HMAC(key, "vmac|" nL nP). Then binary records:
//   length(4 B BE, of what follows) seq(4 B BE, 1, 2, 3..) ciphertext tag(16 B);
//   tag = HMAC(kmac, "VID|" seq ciphertext) cut to 16 bytes (checked first); keystream block b = HMAC(kenc, "V" seq b).
//   Plaintext: S<station> ringing / F<flags><rtp ts 4 B><H.263 picture> (flags bit 0 = intra) / E<reason> / K keepalive.
// Pictures are decoded with the platform's H.263 decoder ("video/3gpp") into bitmaps; the first one of a call is kept
// as the visit's photo. Nothing is ever sent after AUTH.
class VideoLink(private val onFrame: () -> Unit) {
    companion object {
        const val PORT = 8893
        const val MAX_RECORD = 70000          // the reference viewer's limit for one record
        const val STEP_MS = 5000              // HELLO and OK must each arrive within this
        const val SILENT_MS = 30000           // keepalive every 10 s
        const val TAG = "HomePanel"

        /** One record's body (seq + ciphertext + tag) -> plaintext, null: wrong seq, bad tag or malformed. */
        fun openRecord(body: ByteArray, seq: Long, kenc: ByteArray, kmac: ByteArray): ByteArray? {
            if (body.size < 4 + 1 + 16) return null
            val s = ((body[0].toLong() and 0xFF) shl 24) or ((body[1].toLong() and 0xFF) shl 16) or
                ((body[2].toLong() and 0xFF) shl 8) or (body[3].toLong() and 0xFF)
            if (s != seq) return null
            val ct = body.copyOfRange(4, body.size - 16)
            val tag = body.copyOfRange(body.size - 16, body.size)
            if (!sameBytes(hmac(kmac, "VID|".toByteArray() + be(seq) + ct), tag, 16)) return null
            val out = ByteArray(ct.size)
            var b = 0
            while (b * 32 < ct.size) {
                val ks = hmac(kenc, byteArrayOf('V'.code.toByte()) + be(seq) + be(b.toLong()))
                for (i in b * 32 until minOf(ct.size, b * 32 + 32)) out[i] = (ct[i].toInt() xor ks[i - b * 32].toInt()).toByte()
                b++
            }
            return out
        }

        /** Width and height from an H.263 picture header (RFC 2190 payload, start code first); null: not a picture
         *  start or a size given in an extended header (PLUSPTYPE). */
        fun h263Size(pic: ByteArray): Pair<Int, Int>? {
            if (pic.size < 5) return null
            // PSC: 0000 0000 0000 0000 1000 00 (22 bits), TR 8 bits, PTYPE: 1 0 split doc freeze format(3) ...
            if (pic[0].toInt() != 0 || pic[1].toInt() != 0 || (pic[2].toInt() and 0xFC) != 0x80) return null
            val bits = ((pic[3].toInt() and 0xFF) shl 8) or (pic[4].toInt() and 0xFF)   // bits 24..39
            if ((bits shr 9) and 1 != 1 || (bits shr 8) and 1 != 0) return null   // PTYPE bits 1 and 2 are fixed "1 0"
            val format = (bits shr 2) and 7   // bits 35..37
            return when (format) {
                1 -> 128 to 96; 2 -> 176 to 144; 3 -> 352 to 288; 4 -> 704 to 576; 5 -> 1408 to 1152
                else -> null
            }
        }

        /** YUV 4:2:0 (any layout) -> ARGB pixels, BT.601 studio range. */
        fun yuvToArgb(y: ByteArray, yStride: Int, u: ByteArray, v: ByteArray, cStride: Int, cPixel: Int, w: Int, h: Int, out: IntArray) {
            for (j in 0 until h) {
                val yr = j * yStride; val cr = (j shr 1) * cStride
                for (i in 0 until w) {
                    val yy = ((y[yr + i].toInt() and 0xFF) - 16).coerceAtLeast(0) * 1192
                    val ci = cr + (i shr 1) * cPixel
                    val uu = (u[ci].toInt() and 0xFF) - 128; val vv = (v[ci].toInt() and 0xFF) - 128
                    val r = (yy + 1634 * vv) shr 10; val g = (yy - 833 * vv - 400 * uu) shr 10; val b = (yy + 2066 * uu) shr 10
                    out[j * w + i] = (0xFF shl 24) or (r.coerceIn(0, 255) shl 16) or (g.coerceIn(0, 255) shl 8) or b.coerceIn(0, 255)
                }
            }
        }
    }

    enum class State { IDLE, CONNECTING, LIVE, ENDED, FAILED }

    @Volatile var state = State.IDLE; private set
    @Volatile var frame: Bitmap? = null; private set       // latest decoded picture
    @Volatile var frames = 0L; private set
    @Volatile var capture: Bitmap? = null; private set     // the first picture of this call (the visit's photo)
    @Volatile var captureSerial = 0; private set
    @Volatile var station = ""; private set
    @Volatile var endReason = ""; private set
    @Volatile var records = 0L; private set
    @Volatile var rejected = 0L; private set
    @Volatile private var gen = 0
    @Volatile private var socket: Socket? = null
    private val random = SecureRandom()

    /** Connect to LANcap's video port; stops any earlier connection. keyHex: LANcap's PANEL_KEY (64 hex). */
    fun start(host: String, port: Int, keyHex: String) {
        stop()
        val key = keyHex.trim().let { if (it.length == 64) fromHex(it) else null } ?: run { state = State.FAILED; endReason = "key"; return }
        val g = ++gen
        frame = null; frames = 0; capture = null; station = ""; endReason = ""
        state = State.CONNECTING
        Thread({ run(g, host, port, key) }, "video").apply { isDaemon = true; start() }
    }
    fun stop() {
        gen++
        try { socket?.close() } catch (_: Exception) {}
        socket = null
        if (state == State.CONNECTING || state == State.LIVE) state = State.IDLE
    }
    fun active() = state == State.CONNECTING || state == State.LIVE

    private fun readLine(input: InputStream, cap: Int): String? {
        val sb = StringBuilder()
        while (true) {
            val ch = input.read()
            if (ch < 0) return null
            if (ch == '\r'.code) continue
            if (ch == '\n'.code) return sb.toString()
            if (sb.length >= cap) return null
            sb.append(ch.toChar())
        }
    }

    private fun run(g: Int, host: String, port: Int, key: ByteArray) {
        val sock = Socket()
        var decoder: Decoder? = null
        var kenc = ByteArray(0); var kmac = ByteArray(0)
        fun end(st: State, why: String) { if (g == gen) { endReason = why; state = st } }
        try {
            socket = sock
            if (g != gen) return
            sock.connect(InetSocketAddress(host, port), 3000)
            sock.tcpNoDelay = true; sock.soTimeout = STEP_MS
            val input = DataInputStream(sock.getInputStream().buffered(65536))
            val out = sock.getOutputStream()
            val hello = readLine(input, 64) ?: return end(State.FAILED, "hello")
            if (!hello.startsWith("HELLO|LANcap|") || hello.length != 13 + 16) return end(State.FAILED, "hello")
            val nl = fromHex(hello.substring(13)) ?: return end(State.FAILED, "hello")
            val np = ByteArray(8).also { random.nextBytes(it) }
            out.write("AUTH|${toHex(np)}|${toHex(hmac(key, "VP|".toByteArray() + nl + np), 16)}\n".toByteArray()); out.flush()
            val ok = readLine(input, 64) ?: return end(State.FAILED, "refused")
            if (!ok.startsWith("OK|") || ok.length != 3 + 32) return end(State.FAILED, "refused")
            val got = fromHex(ok.substring(3)) ?: return end(State.FAILED, "refused")
            if (!sameBytes(hmac(key, "VL|".toByteArray() + np + nl), got, 16)) return end(State.FAILED, "not LANcap")
            kenc = hmac(key, "venc|".toByteArray() + nl + np); kmac = hmac(key, "vmac|".toByteArray() + nl + np)
            if (g != gen) return
            state = State.LIVE
            sock.soTimeout = SILENT_MS
            var seq = 1L
            var wantIntra = true
            while (g == gen) {
                val len = input.readInt()
                if (len < 4 + 1 + 16 || len > MAX_RECORD) { ++rejected; return end(State.FAILED, "length") }
                val body = ByteArray(len); input.readFully(body)
                val pt = openRecord(body, seq, kenc, kmac) ?: run { ++rejected; return end(State.FAILED, "record") }
                ++seq; ++records
                when (pt[0].toInt().toChar()) {
                    'S' -> station = String(pt, 1, pt.size - 1, Charsets.US_ASCII).filter { it.isLetterOrDigit() }.take(12)
                    'E' -> return end(State.ENDED, String(pt, 1, pt.size - 1, Charsets.US_ASCII).filter { it in ' '..'~' }.take(40))
                    'F' -> {
                        if (pt.size < 7) continue
                        val intra = pt[1].toInt() and 1 != 0
                        if (wantIntra && !intra) continue   // a decoder starts at an intra picture
                        wantIntra = false
                        val pic = pt.copyOfRange(6, pt.size)
                        val size = h263Size(pic)
                        if (decoder == null || (size != null && size != decoder.size)) {
                            decoder?.release()
                            decoder = Decoder(size ?: (352 to 288))
                        }
                        val bmp = decoder.decode(pic)
                        if (bmp != null && g == gen) {
                            frame = bmp; ++frames
                            if (capture == null) { capture = bmp; ++captureSerial }
                            onFrame()
                        }
                    }
                    else -> {}   // K keepalive
                }
            }
        } catch (e: Exception) {
            if (g == gen) end(if (state == State.LIVE) State.ENDED else State.FAILED, e.javaClass.simpleName)
        } finally {
            try { sock.close() } catch (_: Exception) {}
            decoder?.release()
            kenc.fill(0); kmac.fill(0)
            if (g == gen) onFrame()
        }
    }

    /** The platform's H.263 decoder, fed one picture at a time, output copied to a bitmap. */
    private class Decoder(val size: Pair<Int, Int>) {
        private val codec: MediaCodec
        private val info = MediaCodec.BufferInfo()
        private var pts = 0L
        private var pixels = IntArray(0)
        private var outFormat: MediaFormat? = null
        init {
            val fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_H263, size.first, size.second)
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
            val names = listOfNotNull(MediaCodecList(MediaCodecList.REGULAR_CODECS).findDecoderForFormat(fmt), "c2.android.h263.decoder").distinct()
            var made: MediaCodec? = null
            for (n in names) {
                try { made = MediaCodec.createByCodecName(n).also { it.configure(fmt, null, null, 0); it.start() }; break }
                catch (e: Exception) { Log.w(TAG, "video: decoder $n failed: $e"); try { made?.release() } catch (_: Exception) {}; made = null }
            }
            codec = made ?: throw IllegalStateException("no H.263 decoder")
        }
        fun decode(pic: ByteArray): Bitmap? {
            val i = codec.dequeueInputBuffer(20_000)
            if (i >= 0) {
                val buf = codec.getInputBuffer(i)!!
                buf.clear()
                if (pic.size <= buf.capacity()) { buf.put(pic); codec.queueInputBuffer(i, 0, pic.size, pts, 0) }
                else codec.queueInputBuffer(i, 0, 0, pts, 0)
                pts += 66_666
            }
            var last: Bitmap? = null
            while (true) {
                val o = codec.dequeueOutputBuffer(info, if (last == null) 15_000 else 0)
                when {
                    o == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> outFormat = codec.outputFormat
                    o >= 0 -> {
                        val bmp = try { codec.getOutputImage(o)?.use { toBitmap(it) } ?: bufferToBitmap(o) } catch (_: Exception) { null }
                        codec.releaseOutputBuffer(o, false)
                        if (bmp != null) last = bmp
                    }
                    else -> return last
                }
            }
        }
        private fun toBitmap(img: Image): Bitmap? {
            val crop = img.cropRect
            val w = crop.width(); val h = crop.height()
            if (w <= 0 || h <= 0) return null
            val p = img.planes
            fun plane(k: Int, rows: Int, x0: Int, y0: Int): Pair<ByteArray, Int> {
                val b = p[k].buffer; val rs = p[k].rowStride
                val start = y0 * rs + x0 * p[k].pixelStride
                val n = minOf(b.remaining() - start, rows * rs)
                val a = ByteArray(rows * rs)
                b.position(start); b.get(a, 0, maxOf(0, n))
                return a to rs
            }
            val (y, ys) = plane(0, h, crop.left, crop.top)
            val (u, cs) = plane(1, (h + 1) / 2, crop.left / 2, crop.top / 2)
            val (v, _) = plane(2, (h + 1) / 2, crop.left / 2, crop.top / 2)
            if (pixels.size != w * h) pixels = IntArray(w * h)
            yuvToArgb(y, ys, u, v, cs, p[1].pixelStride, w, h, pixels)
            return Bitmap.createBitmap(pixels, w, h, Bitmap.Config.ARGB_8888)
        }
        // Without an Image: planar (19) or semi-planar (21) bytes as the output format describes them.
        private fun bufferToBitmap(o: Int): Bitmap? {
            val f = outFormat ?: codec.outputFormat
            val w = f.getInteger(MediaFormat.KEY_WIDTH); val h = f.getInteger(MediaFormat.KEY_HEIGHT)
            val stride = if (f.containsKey(MediaFormat.KEY_STRIDE)) f.getInteger(MediaFormat.KEY_STRIDE) else w
            val slice = if (f.containsKey(MediaFormat.KEY_SLICE_HEIGHT)) f.getInteger(MediaFormat.KEY_SLICE_HEIGHT) else h
            val cf = f.getInteger(MediaFormat.KEY_COLOR_FORMAT)
            val b = codec.getOutputBuffer(o) ?: return null
            val all = ByteArray(b.remaining()); b.get(all)
            val ySize = stride * slice
            if (pixels.size != w * h) pixels = IntArray(w * h)
            when (cf) {
                MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Planar -> {
                    val cs = stride / 2; val cSize = cs * (slice / 2)
                    if (all.size < ySize + 2 * cSize) return null
                    yuvToArgb(all, stride, all.copyOfRange(ySize, ySize + cSize), all.copyOfRange(ySize + cSize, ySize + 2 * cSize), cs, 1, w, h, pixels)
                }
                MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar -> {
                    if (all.size < ySize + stride * (h / 2)) return null
                    val uv = all.copyOfRange(ySize, all.size)
                    yuvToArgb(all, stride, uv, uv.copyOfRange(1, uv.size), stride, 2, w, h, pixels)
                }
                else -> return null
            }
            return Bitmap.createBitmap(pixels, w, h, Bitmap.Config.ARGB_8888)
        }
        fun release() { try { codec.stop() } catch (_: Exception) {}; try { codec.release() } catch (_: Exception) {} }
    }
}
