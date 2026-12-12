package com.homepanel.tab.link

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.os.SystemClock
import android.util.Log
import java.io.DataInputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.security.SecureRandom
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit

// Call recordings kept on LANcap, played over a video link of their own (LANcap/ebyte/WALLPAD_PROXY.md 7.5):
//   panel -> LANcap records  P<id>|<second> play from there (again while playing: move there), T<id> the first
//   picture only (list thumbnail), X stop.
//   LANcap -> panel records  R<id>|<length s>|<station>|<start s> (start: the intra picture it starts from), then
//   F<flags><time 4 B, 90 kHz from the recording's start><H.263>, A<G.723.1> the caller, B<G.723.1> the home side,
//   at the pace they were recorded; Z<end|stop|call|gone|busy|err|thumb> ends it. A reply without R is a Z alone.
//   LANcap answers requests in order; a lobby call cuts every playback (Zcall) and the call's records follow on the
//   same link, so this link closes then (the call has its own, VideoLink).
// Same framing and keys as VideoLink. One writer thread (the panel's record sequence), one reader thread.
class RecPlayer(private val onChange: () -> Unit, private val onThumb: (id: Long, picture: Bitmap?, why: String) -> Unit) {
    enum class State { CLOSED, CONNECTING, READY, FAILED }
    private class Req(val thumb: Boolean, val id: Long)
    companion object { const val MAX_RECORD = 140_000 }   // a CCTV picture is up to 128 kB (7.7); the call's link keeps VideoLink.MAX_RECORD

    @Volatile var state = State.CLOSED; private set
    @Volatile var why = ""; private set                  // why the link closed or failed
    @Volatile var playing = 0L; private set              // the recording streaming now, 0 = none
    @Volatile var asked = 0L; private set                // the recording last asked to play (R not here yet)
    @Volatile var lengthS = 0; private set
    @Volatile var frame: Bitmap? = null; private set     // its latest picture (kept after it stops)
    @Volatile var frameId = 0L; private set              // the recording that picture is of
    @Volatile var frames = 0L; private set
    @Volatile var ended = ""; private set                // why the last playback ended (Z reason)
    @Volatile var endedId = 0L; private set
    @Volatile var voiceFrames = 0L; private set
    @Volatile var records = 0L; private set
    @Volatile private var posMs = 0L                     // where it was at posAt (elapsedRealtime)
    @Volatile private var posAt = 0L
    @Volatile private var gen = 0
    private val genLock = Any()
    /** Runs block only while run g is the current one (open/close cannot come in between). */
    private inline fun mine(g: Int, block: () -> Unit): Boolean = synchronized(genLock) { if (g == gen) { block(); true } else false }
    @Volatile private var socket: Socket? = null
    // the complex's CCTV (7.7): C<ch> asks for a channel's pictures (again within 60 s), C0 stops; J<ch>|<JPEG>, Q<ch>|<why>
    @Volatile var cctvAsked = 0; private set             // the channel asked for (0: none)
    @Volatile var cctvCh = 0; private set                // the channel the last picture is of
    @Volatile var cctvFrame: Bitmap? = null; private set
    @Volatile var cctvFrameAt = 0L; private set          // when the last picture came (elapsedRealtime)
    @Volatile var cctvFrames = 0L; private set
    @Volatile var cctvEnded = ""; private set            // why the last viewing ended (Q reason, or "call"/"link")
    @Volatile var cctvBad = 0L; private set              // pictures that did not decode
    @Volatile private var queue = LinkedBlockingQueue<String>()   // each run its own: a dead run's writer takes nothing of the next
    private val random = SecureRandom()

    fun open(host: String, port: Int, keyHex: String) {
        close()
        val key = keyHex.trim().let { if (it.length == 64) LancapLink.fromHex(it) else null } ?: run { state = State.FAILED; why = "key"; return }
        val g = synchronized(genLock) { ++gen }
        val q = LinkedBlockingQueue<String>(); queue = q
        state = State.CONNECTING; why = ""; playing = 0L; asked = 0L
        Thread({ run(g, host, port, key, q) }, "recplay").apply { isDaemon = true; start() }
    }
    fun close() = synchronized(genLock) {
        gen++
        queue.clear()
        try { socket?.close() } catch (_: Exception) {}
        socket = null
        if (playing != 0L) { endedId = playing; ended = "stop" }
        playing = 0L; asked = 0L
        if (cctvAsked != 0) cctvEnded = "link"
        cctvAsked = 0; cctvGone()
        if (state == State.CONNECTING || state == State.READY) state = State.CLOSED
    }
    private fun cctvGone() { cctvCh = 0; cctvFrame = null }
    fun ready() = state == State.READY
    fun isOpen() = state == State.CONNECTING || state == State.READY
    /** Play recording id from second s (again while it plays: moves there). */
    fun play(id: Long, s: Int) { if (isOpen()) { asked = id; queue.add("P$id|${maxOf(0, s)}") } }
    /** Stops the playback (Zstop comes back). */
    fun stop() { if (playing != 0L || asked != 0L) queue.add("X") }
    /** The first picture of recording id (onThumb). Not while a recording plays (LANcap would say busy). */
    fun thumb(id: Long) { if (isOpen()) queue.add("T$id") }
    fun busy() = playing != 0L || asked != 0L || cctvAsked != 0
    /** Asks for CCTV channel ch's pictures (again within 60 s while watching); 0 stops. */
    fun cctv(ch: Int) {
        if (!isOpen() || ch !in 0..9) return
        if (ch == 0 && cctvAsked == 0) return
        if (ch != cctvAsked) cctvGone()   // another camera's picture is not this one's
        cctvAsked = ch
        cctvEnded = ""
        queue.add("C$ch")
    }
    /** Where the playback is (ms from the recording's start); after it stopped, where it stopped. */
    fun positionMs(): Long {
        val p = if (playing != 0L) posMs + (SystemClock.elapsedRealtime() - posAt) else posMs
        return p.coerceIn(0L, lengthS * 1000L)
    }

    private fun run(g: Int, host: String, port: Int, key: ByteArray, q: LinkedBlockingQueue<String>) {
        val sock = Socket()
        val sent = ConcurrentLinkedQueue<Req>()            // requests out, in order (the writer adds before writing)
        var decoder: VideoLink.PictureDecoder? = null
        var voiceA: VideoLink.VoicePlayer? = null
        var voiceB: VideoLink.VoicePlayer? = null
        var thumbFor = 0L; var thumbGot = false; var thumbBad = false
        var wantIntra = true
        var platformFailed = false
        fun fail(st: State, w: String) {
            if (mine(g) {
                if (playing != 0L) { posMs = positionMs(); endedId = playing; ended = "link" }   // where it broke off: play goes on from there
                why = w; state = st; playing = 0L; asked = 0L
            }) onChange()
        }
        fun stopVoices() { voiceA?.release(); voiceA = null; voiceB?.release(); voiceB = null }
        try {
            socket = sock
            if (g != gen) return
            sock.connect(InetSocketAddress(host, port), 3000)
            sock.tcpNoDelay = true; sock.soTimeout = VideoLink.STEP_MS
            val input = DataInputStream(sock.getInputStream().buffered(65536))
            val out = sock.getOutputStream()
            val (kenc, kmac) = try { VideoLink.handshake(input, out, key, random) } catch (e: VideoLink.Companion.Refused) { return fail(State.FAILED, e.why) }
            if (!mine(g) { state = State.READY }) return
            onChange()
            sock.soTimeout = VideoLink.SILENT_MS
            Thread({
                val cipher = VideoLink.RecordCipher(kenc, kmac)
                var seq = 1L
                try {
                    while (g == gen) {
                        val cmd = q.poll(1, TimeUnit.SECONDS) ?: continue
                        if (cmd[0] == 'P' || cmd[0] == 'T') sent.add(Req(cmd[0] == 'T', cmd.substring(1).substringBefore('|').toLongOrNull() ?: 0L))
                        out.write(cipher.seal(cmd.toByteArray(Charsets.US_ASCII), seq++)); out.flush()
                    }
                } catch (e: Exception) { try { sock.close() } catch (_: Exception) {} }
            }, "recplay-out").apply { isDaemon = true; start() }
            val cipher = VideoLink.RecordCipher(kenc, kmac)
            var body = ByteArray(4096)
            var seq = 1L
            while (g == gen) {
                val len = input.readInt()
                if (len < 4 + 1 + 16 || len > MAX_RECORD) return fail(State.FAILED, "length")
                if (body.size < len) body = ByteArray(len)
                input.readFully(body, 0, len)
                val pt = cipher.open(body, len, seq) ?: return fail(State.FAILED, "record")
                ++seq; ++records
                when (pt[0].toInt().toChar()) {
                    'R' -> {
                        val f = String(pt, 1, pt.size - 1, Charsets.US_ASCII).split('|')
                        val id = f.getOrNull(0)?.toLongOrNull() ?: 0L
                        val req = sent.poll()
                        if (req?.thumb == true) { thumbFor = id; thumbGot = false; thumbBad = false; continue }
                        if (g != gen) return
                        stopVoices()
                        lengthS = f.getOrNull(1)?.toIntOrNull() ?: 0
                        posMs = (f.getOrNull(3)?.toLongOrNull() ?: 0L) * 1000; posAt = SystemClock.elapsedRealtime()
                        playing = id; if (asked == id) asked = 0L
                        ended = ""; wantIntra = true
                        onChange()
                    }
                    'F' -> {
                        if (pt.size < 7) continue
                        val intra = pt[1].toInt() and 1 != 0
                        val ts = ((pt[2].toLong() and 0xFF) shl 24) or ((pt[3].toLong() and 0xFF) shl 16) or ((pt[4].toLong() and 0xFF) shl 8) or (pt[5].toLong() and 0xFF)
                        val pic = pt.copyOfRange(6, pt.size)
                        val size = VideoLink.h263Size(pic) ?: (352 to 288)
                        if (thumbFor != 0L) {   // one picture, its own decoder (the app's where there is one: no warm-up)
                            if (thumbGot || !intra) continue
                            val d = VideoLink.newDecoder(size, avoidPlatform = NativeCodecs.loaded) ?: continue
                            val b = try { d.decode(pic)?.copy(Bitmap.Config.ARGB_8888, false) } catch (e: Exception) { Log.w(VideoLink.TAG, "thumb: $e"); null } finally { try { d.release() } catch (_: Exception) {} }
                            if (b != null) { thumbGot = true; onThumb(thumbFor, b, "") } else thumbBad = true
                            continue
                        }
                        if (playing == 0L) continue
                        posMs = ts / 90; posAt = SystemClock.elapsedRealtime()
                        if (wantIntra && !intra) continue
                        wantIntra = false
                        if (decoder == null || decoder.size != size) {
                            decoder?.release()
                            decoder = VideoLink.newDecoder(size, VideoLink.forceAppDecoder || platformFailed) ?: continue
                        }
                        val bmp = try { decoder.decode(pic) } catch (e: Exception) {
                            Log.w(VideoLink.TAG, "rec: ${decoder.kind} failed: $e")   // the app's decoder from the next intra picture on
                            try { decoder.release() } catch (_: Exception) {}
                            decoder = null; platformFailed = true; wantIntra = true
                            null
                        } ?: continue
                        if (g == gen) { frame = bmp; frameId = playing; ++frames; onChange() }
                    }
                    'A', 'B' -> {
                        if (playing == 0L || !NativeCodecs.loaded || pt.size < 2) continue
                        val caller = pt[0].toInt().toChar() == 'A'
                        if (caller && voiceA == null) voiceA = try { VideoLink.VoicePlayer(media = true) } catch (e: Exception) { Log.w(VideoLink.TAG, "rec voice: $e"); null }
                        if (!caller && voiceB == null) voiceB = try { VideoLink.VoicePlayer(media = true) } catch (e: Exception) { Log.w(VideoLink.TAG, "rec voice: $e"); null }
                        (if (caller) voiceA else voiceB)?.let { voiceFrames += it.play(pt, 1, null) }
                    }
                    'Z' -> {
                        val w = String(pt, 1, pt.size - 1, Charsets.US_ASCII).filter { it.isLetter() }.take(12)
                        when {
                            thumbFor != 0L -> { if (!thumbGot) onThumb(thumbFor, null, if (thumbBad) "decode" else w); thumbFor = 0L }
                            g != gen -> return
                            playing != 0L -> {
                                posMs = positionMs(); endedId = playing; ended = w; playing = 0L
                                stopVoices(); onChange()
                            }
                            else -> {   // a request answered without R
                                val req = sent.poll()
                                if (req != null && req.thumb) onThumb(req.id, null, w)
                                else if (req != null) { endedId = req.id; ended = w; if (asked == req.id) asked = 0L; onChange() }
                            }
                        }
                        if (w == "call") { if (cctvAsked != 0) { cctvAsked = 0; cctvGone(); cctvEnded = "call" }; return fail(State.CLOSED, "call") }   // a lobby call: the link is the call's now
                    }
                    'J' -> {   // J<ch>|<JPEG>: one picture of channel ch, drawn as it comes (no time in it)
                        val bar = pt.indexOf('|'.code.toByte())
                        if (bar !in 2..3 || g != gen) continue
                        val ch = String(pt, 1, bar - 1, Charsets.US_ASCII).toIntOrNull() ?: continue
                        if (ch != cctvAsked) continue   // a picture of the channel left a moment ago
                        val b = try { BitmapFactory.decodeByteArray(pt, bar + 1, pt.size - bar - 1) } catch (e: Exception) { null }
                        if (b == null) { ++cctvBad; continue }
                        var shown = false
                        mine(g) { if (ch == cctvAsked) { cctvFrame = b; cctvCh = ch; cctvFrameAt = SystemClock.elapsedRealtime(); ++cctvFrames; shown = true } }
                        if (shown) onChange()
                    }
                    'Q' -> {   // Q<ch>|<stop|gone|off|call|timeout|busy>: the viewing ended
                        val f = String(pt, 1, pt.size - 1, Charsets.US_ASCII).split('|')
                        val ch = f.getOrNull(0)?.toIntOrNull() ?: continue
                        if (g != gen || ch != cctvAsked) continue   // the end of a channel left (C<new> or C0 sent since)
                        val w = f.getOrNull(1)?.filter { it.isLetter() }?.take(12) ?: ""
                        if (w == "stop") continue   // our own C0, answered after the channel was asked for again
                        cctvEnded = w; cctvAsked = 0; cctvGone(); onChange()
                    }
                    else -> {}   // K keepalive; S/E of a call do not come before Zcall
                }
            }
        } catch (e: Exception) {
            if (g == gen) fail(if (state == State.READY) State.CLOSED else State.FAILED, e.javaClass.simpleName)
        } finally {
            if (g == gen) gen++   // the writer thread ends too
            try { sock.close() } catch (_: Exception) {}
            try { decoder?.release() } catch (_: Exception) {}
            stopVoices()
        }
    }
}
