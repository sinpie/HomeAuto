package com.homepanel.tab.link

import android.graphics.Bitmap
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.AudioTrack
import android.media.Image
import android.media.MediaRecorder
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.SystemClock
import android.util.Log
import java.io.DataInputStream
import java.io.File
import java.io.InputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.security.SecureRandom
import java.util.concurrent.atomic.AtomicBoolean
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec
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
//   Plaintext: S<station> ringing / F<flags><rtp ts 4 B><H.263 picture> (flags bit 0 = intra) / E<reason> / K keepalive
//   / A<G.723.1 frames> the caller's voice (only to the panel that answered the call: stage 2, "Intercom relay").
//   Panel -> LANcap (stage 2, only after A arrived, i.e. this panel has the call): records of the same framing with
//   keystream block b = HMAC(kenc, "U" seq b), tag = HMAC(kmac, "VUP|" seq ciphertext) cut to 16, seq 1, 2.. of its own;
//   plaintext A + one 24-byte G.723.1 frame every 30 ms (the tablet's microphone, when the app may record).
// Pictures are decoded with the platform's H.263 decoder ("video/3gpp") into bitmaps, or with the app's own
// (NativeCodecs) where the tablet has none; the first one of a call is kept as the visit's photo. Voice uses the
// app's G.723.1 codec both ways (Android has none).
class VideoLink(private val micAllowed: () -> Boolean = { false }, private val onFrame: () -> Unit) {
    companion object {
        /** The caller's voice level, 0..1 (settings: call volume). */
        @Volatile var talkGain = 1f
        const val PORT = 8893
        const val MAX_RECORD = 70000          // the reference viewer's limit for one record
        const val STEP_MS = 5000              // HELLO and OK must each arrive within this
        const val SILENT_MS = 30000           // keepalive every 10 s
        const val TAG = "HomePanel"
        const val VOICE_RATE = 8000

        /** Debug (VIDEOSOFT|1): use the app's H.263 decoder even where the tablet has one. */
        @Volatile var forceAppDecoder = false

        /** A link refused at its start: why (hello, refused, not LANcap). */
        class Refused(val why: String) : Exception(why)

        internal fun readLine(input: InputStream, cap: Int): String? {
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

        /** The start of a video link (calls and recordings alike): HELLO, AUTH, OK checked. Returns (kenc, kmac);
         *  throws Refused. */
        internal fun handshake(input: InputStream, out: java.io.OutputStream, key: ByteArray, random: SecureRandom): Pair<ByteArray, ByteArray> {
            val hello = readLine(input, 64) ?: throw Refused("hello")
            if (!hello.startsWith("HELLO|LANcap|") || hello.length != 13 + 16) throw Refused("hello")
            val nl = fromHex(hello.substring(13)) ?: throw Refused("hello")
            val np = ByteArray(8).also { random.nextBytes(it) }
            out.write("AUTH|${toHex(np)}|${toHex(hmac(key, "VP|".toByteArray() + nl + np), 16)}\n".toByteArray()); out.flush()
            val ok = readLine(input, 64) ?: throw Refused("refused")
            if (!ok.startsWith("OK|") || ok.length != 3 + 32) throw Refused("refused")
            val got = fromHex(ok.substring(3)) ?: throw Refused("refused")
            if (!sameBytes(hmac(key, "VL|".toByteArray() + np + nl), got, 16)) throw Refused("not LANcap")
            return hmac(key, "venc|".toByteArray() + nl + np) to hmac(key, "vmac|".toByteArray() + nl + np)
        }

        /** The platform's decoder unless avoided (VIDEOSOFT, or it gave no pictures); the app's where the platform has
         *  none. Null: neither. */
        const val MIC_RETRY_MS = 1000L
        internal fun newDecoder(size: Pair<Int, Int>, avoidPlatform: Boolean): PictureDecoder? {
            if (!avoidPlatform) try { return PlatformDecoder(size) } catch (e: Exception) { Log.w(TAG, "video: $e, using the app's decoder") }
            return if (NativeCodecs.loaded) AppDecoder(size) else null
        }

        /** Panel -> LANcap record for plaintext pt (see RecordCipher.seal). */
        fun sealUp(pt: ByteArray, seq: Long, kenc: ByteArray, kmac: ByteArray) = RecordCipher(kenc, kmac).seal(pt, seq)

        /** One record's body (seq + ciphertext + tag) -> plaintext, null: wrong seq, bad tag or malformed. */
        fun openRecord(body: ByteArray, seq: Long, kenc: ByteArray, kmac: ByteArray) = RecordCipher(kenc, kmac).open(body, body.size, seq)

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

        /** YUV 4:2:0 (any layout) -> ARGB pixels, BT.601 studio range. uOff/vOff: where the chroma planes start in u/v. */
        fun yuvToArgb(y: ByteArray, yStride: Int, u: ByteArray, v: ByteArray, cStride: Int, cPixel: Int, w: Int, h: Int, out: IntArray,
                      uOff: Int = 0, vOff: Int = 0) {
            for (j in 0 until h) {
                val yr = j * yStride; val cr = (j shr 1) * cStride
                for (i in 0 until w) {
                    val yy = ((y[yr + i].toInt() and 0xFF) - 16).coerceAtLeast(0) * 1192
                    val ci = cr + (i shr 1) * cPixel
                    val uu = (u[uOff + ci].toInt() and 0xFF) - 128; val vv = (v[vOff + ci].toInt() and 0xFF) - 128
                    val r = (yy + 1634 * vv) shr 10; val g = (yy - 833 * vv - 400 * uu) shr 10; val b = (yy + 2066 * uu) shr 10
                    out[j * w + i] = (0xFF shl 24) or (r.coerceIn(0, 255) shl 16) or (g.coerceIn(0, 255) shl 8) or b.coerceIn(0, 255)
                }
            }
        }
    }

    /** One link's record keys as HMAC-SHA256 instances made once (a record of a picture has ~150 keystream blocks):
     *  LANcap -> panel records open with keystream "V" and tag "VID|", panel -> LANcap records seal with "U" / "VUP|".
     *  Not thread-safe: one per thread. The library does it (record.c); without it (PC tests) javax.crypto, the same
     *  bytes (native = false asks for that one: the CIPHER debug line compares the two). */
    class RecordCipher(kenc: ByteArray, kmac: ByteArray, native: Boolean = true) {
        private val encState = IntArray(16); private val macState = IntArray(16)
        private val fast = native && NativeCodecs.loaded && NativeCodecs.recKey(kenc, encState) == 1 && NativeCodecs.recKey(kmac, macState) == 1
        private val enc = Mac.getInstance("HmacSHA256").apply { init(SecretKeySpec(kenc, "HmacSHA256")) }
        private val mac = Mac.getInstance("HmacSHA256").apply { init(SecretKeySpec(kmac, "HmacSHA256")) }
        private val block = ByteArray(32)
        private fun Mac.be4(v: Long) { update((v shr 24).toByte()); update((v shr 16).toByte()); update((v shr 8).toByte()); update(v.toByte()) }
        /** dst[dstOff ..] = src[srcOff until srcOff + n] xor keystream; block b = HMAC(kenc, prefix seq b). */
        private fun xorStream(prefix: Char, seq: Long, src: ByteArray, srcOff: Int, n: Int, dst: ByteArray, dstOff: Int) {
            if (fast) { check(NativeCodecs.recXor(encState, prefix.code, seq.toInt(), src, srcOff, dst, dstOff, n) == 1); return }
            var b = 0
            while (b * 32 < n) {
                enc.update(prefix.code.toByte()); enc.be4(seq); enc.be4(b.toLong()); enc.doFinal(block, 0)
                for (i in 0 until minOf(32, n - b * 32)) dst[dstOff + b * 32 + i] = (src[srcOff + b * 32 + i].toInt() xor block[i].toInt()).toByte()
                b++
            }
        }
        /** HMAC(kmac, label seq data[off until off + n]) into block. */
        private fun tag(label: String, seq: Long, data: ByteArray, off: Int, n: Int) {
            if (fast) {
                check(NativeCodecs.recTag(macState, label.fold(0) { a, c -> (a shl 8) or c.code }, seq.toInt(), data, off, n, block) == 1)
                return
            }
            for (c in label) mac.update(c.code.toByte())
            mac.be4(seq); mac.update(data, off, n); mac.doFinal(block, 0)
        }
        /** body[0 until len] = seq(4 B BE) ciphertext tag(16 B) -> plaintext, null: wrong seq, bad tag or malformed. */
        fun open(body: ByteArray, len: Int, seq: Long): ByteArray? {
            if (len < 4 + 1 + 16 || len > body.size) return null
            val s = ((body[0].toLong() and 0xFF) shl 24) or ((body[1].toLong() and 0xFF) shl 16) or
                ((body[2].toLong() and 0xFF) shl 8) or (body[3].toLong() and 0xFF)
            if (s != seq) return null
            val n = len - 4 - 16
            tag("VID|", seq, body, 4, n)
            var d = 0
            for (i in 0 until 16) d = d or (block[i].toInt() xor body[4 + n + i].toInt())   // constant time
            if (d != 0) return null
            return ByteArray(n).also { xorStream('V', seq, body, 4, n, it, 0) }
        }
        /** Plaintext -> length(4 B BE) seq(4 B BE) ciphertext tag(16 B). */
        fun seal(pt: ByteArray, seq: Long): ByteArray {
            val rec = ByteArray(8 + pt.size + 16)
            be(4L + pt.size + 16).copyInto(rec, 0); be(seq).copyInto(rec, 4)
            xorStream('U', seq, pt, 0, pt.size, rec, 8)
            tag("VUP|", seq, rec, 8, pt.size)
            block.copyInto(rec, 8 + pt.size, 0, 16)
            return rec
        }
    }

    enum class State { IDLE, CONNECTING, LIVE, ENDED, FAILED }

    @Volatile var state = State.IDLE; private set
    @Volatile var frame: Bitmap? = null; private set       // latest decoded picture (one of the decoder's 3 buffers)
    @Volatile var frames = 0L; private set
    @Volatile var capture: Bitmap? = null; private set     // the first picture of this call (the visit's photo, a copy)
    @Volatile var captureSerial = 0; private set
    @Volatile var station = ""; private set
    @Volatile var endReason = ""; private set
    @Volatile var records = 0L; private set
    @Volatile var rejected = 0L; private set
    @Volatile var decoderKind = "-"; private set          // "platform:<codec name>" or "app"
    @Volatile var noPicture = 0L; private set             // pictures in that gave no bitmap (refused, or the platform decoder late)
    @Volatile var voiceIn = 0L; private set               // caller voice frames played
    @Volatile var voiceOut = 0L; private set              // microphone frames sent
    @Volatile var mic = "-"; private set                  // -, on, no_permission, failed, ended:<why>
    @Volatile var clip: File? = null; private set          // the last clip written (CallRecorder)
    @Volatile var clipSerial = 0; private set
    @Volatile var clipState = "-"; private set            // -, on, ok, novoice (no sound track), nopicture, failed:<why>, ...
    @Volatile var clipEncoder = "-"; private set
    @Volatile private var recorder: CallRecorder? = null
    /** The link broke off (not ended by LANcap, not stopped here): worth another try while the call goes on. */
    @Volatile var broken = false; private set
    @Volatile private var gen = 0
    private val genLock = Any()
    /** Runs block only while run g is the current one (start/stop cannot come in between). */
    private inline fun mine(g: Int, block: () -> Unit): Boolean = synchronized(genLock) { if (g == gen) { block(); true } else false }
    @Volatile private var socket: Socket? = null
    private val random = SecureRandom()

    /** Connect to LANcap's video port; stops any earlier connection. keyHex: LANcap's PANEL_KEY (64 hex).
     *  clipTo: record the call's first CallRecorder.CLIP_MS there (null: no clip). */
    fun start(host: String, port: Int, keyHex: String, clipTo: File? = null) {
        stop()
        val key = keyHex.trim().let { if (it.length == 64) fromHex(it) else null } ?: run { state = State.FAILED; endReason = "key"; return }
        val g = synchronized(genLock) { ++gen }
        broken = false
        frame = null; frames = 0; capture = null; station = ""; endReason = ""
        decoderKind = "-"; noPicture = 0; voiceIn = 0; voiceOut = 0; mic = "-"
        state = State.CONNECTING
        var self: CallRecorder? = null   // an earlier call's clip, done late, does not change this call's clip state
        val rec = clipTo?.let { f -> CallRecorder(f) { made, why -> if (recorder === self || recorder == null) clipState = why; if (made != null) { clip = made; ++clipSerial }; onFrame() } }
        self = rec; recorder = rec; if (rec != null) clipState = "on"
        Thread({ run(g, host, port, key, rec) }, "video").apply { isDaemon = true; start() }
    }
    fun stop() {
        synchronized(genLock) { gen++; if (state == State.CONNECTING || state == State.LIVE) state = State.IDLE }
        try { socket?.close() } catch (_: Exception) {}
        socket = null
    }
    fun active() = state == State.CONNECTING || state == State.LIVE
    /** A clip of this call is still being recorded (the link should run on until it ends). */
    fun recording() = active() && recorder?.finished == false

    private fun run(g: Int, host: String, port: Int, key: ByteArray, rec: CallRecorder?) {
        val sock = Socket()
        var decoder: PictureDecoder? = null
        var voice: VoicePlayer? = null
        val mic1 = Mic()
        val linkUp = AtomicBoolean(true)                 // the talk thread runs while this is set
        var kenc = ByteArray(0); var kmac = ByteArray(0)
        fun end(st: State, why: String) { mine(g) { endReason = why; state = st } }
        try {
            socket = sock
            if (g != gen) return
            sock.connect(InetSocketAddress(host, port), 3000)
            sock.tcpNoDelay = true; sock.soTimeout = STEP_MS
            val input = DataInputStream(sock.getInputStream().buffered(65536))
            val out = sock.getOutputStream()
            val keys = try { handshake(input, out, key, random) } catch (e: Refused) { return end(State.FAILED, e.why) }
            kenc = keys.first; kmac = keys.second
            if (!mine(g) { state = State.LIVE }) return
            sock.soTimeout = SILENT_MS
            val cipher = RecordCipher(kenc, kmac)
            var body = ByteArray(4096)
            var seq = 1L
            var wantIntra = true
            var avoidPlatform = forceAppDecoder
            var noDecoder = false
            var decoderFails = 0
            var platformSilent = 0                   // pictures in a row the platform decoder gave nothing for
            while (g == gen) {
                val len = input.readInt()
                if (len < 4 + 1 + 16 || len > MAX_RECORD) { ++rejected; return end(State.FAILED, "length") }
                if (body.size < len) body = ByteArray(len)
                input.readFully(body, 0, len)
                val pt = cipher.open(body, len, seq) ?: run { ++rejected; return end(State.FAILED, "record") }
                ++seq; ++records
                when (pt[0].toInt().toChar()) {
                    'S' -> station = String(pt, 1, pt.size - 1, Charsets.US_ASCII).filter { it.isLetterOrDigit() }.take(12)
                    'E' -> return end(State.ENDED, String(pt, 1, pt.size - 1, Charsets.US_ASCII).filter { it in ' '..'~' }.take(40))
                    'F' -> {
                        if (pt.size < 7 || noDecoder) continue   // no decoder at all: the call (voice) goes on
                        val intra = pt[1].toInt() and 1 != 0
                        if (wantIntra && !intra) continue   // a decoder starts at an intra picture
                        wantIntra = false
                        val pic = pt.copyOfRange(6, pt.size)
                        val size = h263Size(pic)
                        if (decoder == null || (size != null && size != decoder.size)) {
                            decoder?.release(); decoder = null
                            decoder = newDecoder(size ?: (352 to 288), avoidPlatform)
                            if (decoder == null) { noDecoder = true; decoderKind = "none"; continue }
                            decoderKind = decoder.kind
                            platformSilent = 0
                        }
                        val bmp = try { decoder.decode(pic) } catch (e: Exception) {
                            // a decoder that fails (MediaCodec gives up after an error) does not take the call with it:
                            // the app's own decoder goes on from the next intra picture
                            Log.w(TAG, "video: ${decoder.kind} failed: $e")
                            try { decoder.release() } catch (_: Exception) {}
                            decoder = null; ++noPicture; wantIntra = true
                            if (avoidPlatform || !NativeCodecs.loaded) { if (++decoderFails >= 5) { noDecoder = true; decoderKind = "none" } }
                            avoidPlatform = true
                            continue
                        }
                        if (bmp == null) ++noPicture
                        if (decoder is PlatformDecoder) {
                            // a platform decoder that takes the pictures but gives none back (2 s): the app's instead
                            platformSilent = if (bmp == null) platformSilent + 1 else 0
                            if (platformSilent >= 30 && NativeCodecs.loaded) {
                                Log.w(TAG, "video: ${decoder.kind} gives no pictures, using the app's decoder")
                                decoder.release(); decoder = null; avoidPlatform = true; wantIntra = true
                                continue
                            }
                        }
                        if (bmp != null && g == gen) {
                            if (rec != null && !rec.finished) { rec.picture(bmp); clipEncoder = rec.encoderName }
                            frame = bmp; ++frames
                            if (capture == null) { capture = bmp.copy(Bitmap.Config.ARGB_8888, false); ++captureSerial }
                            onFrame()
                        }
                    }
                    'A' -> {
                        // the caller's voice: only the panel that has the call gets it, so this panel now talks too
                        if (!NativeCodecs.loaded || pt.size < 2) continue
                        if (voice == null) voice = try { VoicePlayer() } catch (e: Exception) { Log.w(TAG, "voice: $e"); null }
                        voice?.let { voiceIn += it.play(pt, 1, rec) }
                        // the microphone only when the user answered on this panel (and allowed it): asked again on the
                        // next voice record until then, so a voice before the answer does not open it
                        // (and after a microphone error, MIC_RETRY_MS later: one read error must not mute the whole call)
                        if (!mic1.running && SystemClock.elapsedRealtime() >= mic1.notBefore) {
                            if (!micAllowed()) mic = "not_allowed"
                            else { mic1.running = true; mic = ""; val ke = kenc.copyOf(); val km = kmac.copyOf()
                                Thread({ talk(g, linkUp, out, ke, km, rec, mic1) }, "talk").apply { isDaemon = true; start() } }
                        }
                    }
                    else -> {}   // K keepalive
                }
            }
        } catch (e: Exception) {
            mine(g) { broken = true; endReason = e.javaClass.simpleName; state = if (state == State.LIVE) State.ENDED else State.FAILED }
        } finally {
            linkUp.set(false)
            try { sock.close() } catch (_: Exception) {}
            try { decoder?.release() } catch (_: Exception) {}
            voice?.release()
            rec?.finish()   // the clip ends with the link (or ended at CLIP_MS)
            kenc.fill(0); kmac.fill(0)
            if (g == gen) onFrame()
        }
    }

    /** This link's microphone: one talk thread at a time; seq goes on over a restart (LANcap takes each number once). */
    private class Mic { @Volatile var running = false; @Volatile var notBefore = 0L; @Volatile var seq = 1L }

    /** Microphone -> G.723.1 -> panel -> LANcap records, while linkUp (this link's receive thread runs). Runs on its own
     *  thread with copies of the keys; writes only whole records (the receive thread never writes after AUTH). */
    private fun talk(g: Int, linkUp: AtomicBoolean, out: java.io.OutputStream, kenc: ByteArray, kmac: ByteArray, clipRec: CallRecorder?, state: Mic) {
        var rec: AudioRecord? = null
        var enc: G723Encoder? = null
        try {
            // 8 kHz where the tablet records at it; else 16 kHz, halved (pairs averaged)
            var rate = 0
            for (r in intArrayOf(VOICE_RATE, 2 * VOICE_RATE)) {
                val min = AudioRecord.getMinBufferSize(r, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT)
                if (min <= 0) continue
                val a = try {
                    @Suppress("MissingPermission")
                    AudioRecord(MediaRecorder.AudioSource.VOICE_COMMUNICATION, r, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT,
                        maxOf(min, r / VOICE_RATE * NativeCodecs.G723_SAMPLES * 2 * 8))
                } catch (e: Exception) { Log.w(TAG, "mic $r: $e"); null }
                if (a != null && a.state == AudioRecord.STATE_INITIALIZED) { rec = a; rate = r; break }
                a?.release()
            }
            val r = rec ?: run { mic = "failed"; return }
            enc = G723Encoder()
            val step = rate / VOICE_RATE
            val raw = ShortArray(NativeCodecs.G723_SAMPLES * step)
            val pcm = ShortArray(NativeCodecs.G723_SAMPLES)
            val pt = ByteArray(1 + NativeCodecs.G723_FRAME_BYTES).also { it[0] = 'A'.code.toByte() }
            val frame = ByteArray(NativeCodecs.G723_FRAME_BYTES)
            val cipher = RecordCipher(kenc, kmac)
            r.startRecording()
            mic = "on"
            while (g == gen && linkUp.get()) {
                var got = 0
                while (got < raw.size) {
                    val n = r.read(raw, got, raw.size - got)
                    if (n <= 0) throw java.io.IOException("mic read $n")
                    got += n
                }
                if (step == 1) raw.copyInto(pcm)
                else for (i in pcm.indices) pcm[i] = ((raw[2 * i] + raw[2 * i + 1]) / 2).toShort()
                clipRec?.voice(CallRecorder.MIC, pcm, pcm.size)
                enc.encode(pcm, frame)
                frame.copyInto(pt, 1)
                // hung up here: the link may run on (the clip's end), the microphone must not
                if (g != gen || !linkUp.get() || !micAllowed()) break
                out.write(cipher.seal(pt, state.seq++)); out.flush()
                ++voiceOut
            }
            if (g == gen) mic = "ended"
        } catch (e: Exception) {
            if (g == gen) mic = if (linkUp.get()) "ended:${e.javaClass.simpleName}" else "ended"
        } finally {
            try { rec?.stop() } catch (_: Exception) {}
            rec?.release()
            enc?.close()
            kenc.fill(0); kmac.fill(0)
            state.notBefore = SystemClock.elapsedRealtime() + MIC_RETRY_MS
            state.running = false
        }
    }

    /** The caller's voice: G.723.1 frames -> 8 kHz speaker output. Writes never block the receive thread: a full buffer
     *  (over 0.3 s behind) drops the frame. media: a recording played back (media volume, not the call's). */
    internal class VoicePlayer(media: Boolean = false) {
        private var shown = -1f
        private val dec = G723Decoder()
        private val track: AudioTrack
        init {
            val min = AudioTrack.getMinBufferSize(VOICE_RATE, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT)
            track = try {
                AudioTrack.Builder()
                    .setAudioAttributes(AudioAttributes.Builder().setUsage(if (media) AudioAttributes.USAGE_MEDIA else AudioAttributes.USAGE_VOICE_COMMUNICATION)
                        .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH).build())
                    .setAudioFormat(AudioFormat.Builder().setSampleRate(VOICE_RATE).setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                    .setTransferMode(AudioTrack.MODE_STREAM)
                    .setBufferSizeInBytes(maxOf(min, NativeCodecs.G723_SAMPLES * 2 * 10))
                    .build()
            } catch (e: Exception) { dec.close(); throw e }
            track.play()
        }
        private fun level() { val g = talkGain; if (g != shown) { shown = g; try { track.setVolume(g) } catch (_: Exception) {} } }
        /** Plays the frames in payload[off..] (and gives them to rec); returns how many. */
        fun play(payload: ByteArray, off: Int, rec: CallRecorder?): Int {
            var p = off; var n = 0
            level()
            while (p < payload.size) {
                val used = dec.decode(payload, p, payload.size - p)
                if (used <= 0) break
                track.write(dec.pcm, 0, dec.pcm.size, AudioTrack.WRITE_NON_BLOCKING)
                rec?.voice(CallRecorder.CALLER, dec.pcm, dec.pcm.size)
                p += used; n++
            }
            return n
        }
        fun release() { try { track.stop() } catch (_: Exception) {}; track.release(); dec.close() }
    }

    /** One picture in, a bitmap out. The bitmaps are reused: three in turn, so the one being filled is never the one on
     *  screen nor the one before it. */
    internal abstract class PictureDecoder(val size: Pair<Int, Int>) {
        abstract val kind: String
        abstract fun decode(pic: ByteArray): Bitmap?
        abstract fun release()
        protected var pixels = IntArray(0)
        private val bitmaps = arrayOfNulls<Bitmap>(3)
        private var nextBitmap = 0
        protected fun publish(w: Int, h: Int): Bitmap {
            var b = bitmaps[nextBitmap]
            if (b == null || b.width != w || b.height != h) { b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888); bitmaps[nextBitmap] = b }
            nextBitmap = (nextBitmap + 1) % bitmaps.size
            b!!.setPixels(pixels, 0, w, 0, 0, w, h)
            return b
        }
    }

    /** The app's own H.263 decoder (NativeCodecs): YUV -> ARGB in C. */
    internal class AppDecoder(size: Pair<Int, Int>) : PictureDecoder(size) {
        private val dec = AppH263()
        override val kind = "app"
        override fun decode(pic: ByteArray): Bitmap? {
            val rc = dec.decode(pic)
            if (rc != NativeCodecs.H263_OK && rc != NativeCodecs.H263_DAMAGED) return null
            val (w, h) = dec.size() ?: return null
            if (pixels.size != w * h) pixels = IntArray(w * h)
            return if (dec.argb(pixels)) publish(w, h) else null
        }
        override fun release() = dec.close()
    }

    /** The platform's H.263 decoder, fed one picture at a time, output copied to a bitmap (byte buffers reused). */
    internal class PlatformDecoder(size: Pair<Int, Int>) : PictureDecoder(size) {
        private val codec: MediaCodec
        private val info = MediaCodec.BufferInfo()
        private var pts = 0L
        private var outFormat: MediaFormat? = null
        private val planes = arrayOf(ByteArray(0), ByteArray(0), ByteArray(0))
        private fun bytes(k: Int, n: Int): ByteArray { if (planes[k].size < n) planes[k] = ByteArray(n); return planes[k] }
        override val kind: String get() = "platform:${codec.name}"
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
        override fun decode(pic: ByteArray): Bitmap? {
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
            fun plane(k: Int, rows: Int, x0: Int, y0: Int): ByteArray {
                val b = p[k].buffer; val rs = p[k].rowStride
                val start = y0 * rs + x0 * p[k].pixelStride
                val n = minOf(b.remaining() - start, rows * rs)
                val a = bytes(k, rows * rs)
                b.position(start); b.get(a, 0, maxOf(0, n))
                return a
            }
            val y = plane(0, h, crop.left, crop.top)
            val u = plane(1, (h + 1) / 2, crop.left / 2, crop.top / 2)
            val v = plane(2, (h + 1) / 2, crop.left / 2, crop.top / 2)
            if (pixels.size != w * h) pixels = IntArray(w * h)
            yuvToArgb(y, p[0].rowStride, u, v, p[1].rowStride, p[1].pixelStride, w, h, pixels)
            return publish(w, h)
        }
        // Without an Image: planar (19) or semi-planar (21) bytes as the output format describes them.
        private fun bufferToBitmap(o: Int): Bitmap? {
            val f = outFormat ?: codec.outputFormat
            val w = f.getInteger(MediaFormat.KEY_WIDTH); val h = f.getInteger(MediaFormat.KEY_HEIGHT)
            val stride = if (f.containsKey(MediaFormat.KEY_STRIDE)) f.getInteger(MediaFormat.KEY_STRIDE) else w
            val slice = if (f.containsKey(MediaFormat.KEY_SLICE_HEIGHT)) f.getInteger(MediaFormat.KEY_SLICE_HEIGHT) else h
            val cf = f.getInteger(MediaFormat.KEY_COLOR_FORMAT)
            val b = codec.getOutputBuffer(o) ?: return null
            val size = b.remaining()
            val all = bytes(0, size); b.get(all, 0, size)
            val ySize = stride * slice
            if (pixels.size != w * h) pixels = IntArray(w * h)
            when (cf) {
                MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Planar -> {
                    val cs = stride / 2; val cSize = cs * (slice / 2)
                    if (size < ySize + 2 * cSize) return null
                    yuvToArgb(all, stride, all, all, cs, 1, w, h, pixels, ySize, ySize + cSize)
                }
                MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar -> {
                    if (size < ySize + stride * (h / 2)) return null
                    yuvToArgb(all, stride, all, all, stride, 2, w, h, pixels, ySize, ySize + 1)
                }
                else -> return null
            }
            return publish(w, h)
        }
        override fun release() { try { codec.stop() } catch (_: Exception) {}; try { codec.release() } catch (_: Exception) {} }
    }
}
