package com.homepanel.tab.link

import android.util.Log
import java.io.DataInputStream
import java.io.File
import java.io.RandomAccessFile
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketTimeoutException
import java.security.MessageDigest
import java.security.SecureRandom

// The app's own update, kept on LANcap. The event link tells what is there (after CAPS and when it changes):
//   OTA|H|tab|1|<first 32 hex of the SHA-256>, OTA|H|tab|2|<last 32>, OTA|S|tab|<build>|<size>|<name>   (0|0|-: nothing)
// The file comes over a video link of its own (same framing and keys as VideoLink), piece by piece:
//   panel -> LANcap  Otab|<build>|<offset>|<len>            up to WINDOW asked for at a time
//   LANcap -> panel  K<build>|<offset>|<bytes>, or Y<build>|<gone|range|busy|call|off>   (K alone: keepalive)
// LANcap keeps one video link per address and a call's link replaces this one, so a lobby call always wins: the download
// stops and goes on from the same byte when asked again. Nothing is installed here; the finished file has its size and
// SHA-256 checked, and Android itself refuses an APK that is not signed with the key of the installed app.
class AppUpdate(private val dir: File, val current: Long, private val onChange: () -> Unit) {
    enum class State { IDLE, DOWNLOADING, READY, FAILED }
    data class Offer(val version: Long, val size: Long, val sha256: String, val name: String)
    companion object {
        private const val TAG = "HomePanel"
        const val MAX_RECORD = 70_000
        const val MAX_SIZE = 64L * 1024 * 1024
        const val PIECE = 32768
        const val WINDOW = 4
        const val BUSY_MS = 300L
        const val DATA_MS = 15_000L       // no new bytes for this long: broken off
        private fun digits(s: String) = s.takeIf { it.length in 1..18 && it.all { c -> c in '0'..'9' } }?.toLong()
        /** OTA|S|tab fields and the two hash halves -> the offer; null: nothing there or malformed. */
        fun parseOffer(build: String, size: String, name: String, h1: String, h2: String): Offer? {
            val v = digits(build) ?: return null; val n = digits(size) ?: return null; val sha = h1 + h2
            if (v !in 1..Int.MAX_VALUE || n !in 1..MAX_SIZE) return null
            if (h1.length != 32 || h2.length != 32 || sha.any { it !in '0'..'9' && it !in 'a'..'f' }) return null
            return Offer(v, n, sha, name.filter { it >= ' ' }.take(24))
        }
        fun sha256(file: File): String {
            val md = MessageDigest.getInstance("SHA-256"); val buf = ByteArray(65536)
            file.inputStream().use { while (true) { val n = it.read(buf); if (n < 0) break; md.update(buf, 0, n) } }
            return LancapLink.toHex(md.digest())
        }
    }

    @Volatile var state = State.IDLE; private set
    @Volatile var offer: Offer? = null; private set
    @Volatile var told = false; private set       // LANcap said what it has (an older one never does)
    @Volatile var why = ""; private set            // why it failed: link, call, gone, busy, off, err, size, hash, space..
    @Volatile var percent = 0; private set
    @Volatile var heard = 0; private set          // how many times LANcap told what it has (debug)
    @Volatile var heardAt = 0L; private set
    private val genLock = Any()
    private var gen = 0
    private var socket: Socket? = null
    private val half = arrayOf("", "")
    private val random = SecureRandom()

    private inline fun mine(g: Int, block: () -> Unit): Boolean = synchronized(genLock) { if (g == gen) { block(); true } else false }
    fun busy() = state == State.DOWNLOADING
    fun newer() = (offer?.version ?: 0L) > current
    /** The checked file, ready to install. */
    fun file(): File? = offer?.let { apk(it) }?.takeIf { state == State.READY && it.exists() }
    private fun apk(o: Offer) = File(dir, "${o.version}-${o.sha256.take(16)}.apk")
    private fun part(o: Offer) = File(dir, "${o.version}-${o.sha256.take(16)}.part")

    /** A new LANcap session: what it has is told again (a download goes on if it is still the same file). */
    fun newSession() { told = false; half.fill("") }
    /** An OTA| line from the event link. */
    fun line(l: String) {
        val f = l.split('|', limit = 6)
        if (f.size < 5 || f[2] != "tab") return   // the P4's firmware is none of ours
        if (f[1] == "H") { val k = f[3].toIntOrNull() ?: return; if (k in 1..2) half[k - 1] = f[4]; return }
        if (f[1] != "S") return
        val o = parseOffer(f[3], f[4], f.getOrElse(5) { "" }, half[0], half[1])
        half.fill(""); told = true; ++heard; heardAt = nowMs()
        if (o != offer) {
            stop("gone")
            offer = o; percent = 0; why = ""
            state = if (o != null && o.version > current && apk(o).exists()) State.READY else State.IDLE
            tidy(o?.takeIf { it.version > current })
        }
        onChange()
    }

    /** Ends the download (a call came, the app went to the background); the bytes so far stay for the next time. */
    fun stop(reason: String) {
        synchronized(genLock) {
            if (!busy()) return
            gen++
            try { socket?.close() } catch (_: Exception) {}
            socket = null
            why = reason; state = State.FAILED
        }
        onChange()
    }
    /** The file turned out not to be installable (another app): fetched anew next time. */
    fun refuse(reason: String) { offer?.let { apk(it).delete() }; why = reason; state = State.FAILED; onChange() }

    fun download(host: String, port: Int, keyHex: String) {
        val o = offer ?: return
        if (busy() || !newer()) return
        val key = keyHex.trim().let { if (it.length == 64) LancapLink.fromHex(it) else null } ?: return
        val g = synchronized(genLock) { why = ""; state = State.DOWNLOADING; ++gen }
        Thread({ run(g, host, port, key, o) }, "appupdate").apply { isDaemon = true; start() }
        onChange()
    }

    private class Stop(val why: String) : Exception(why)
    private fun run(g: Int, host: String, port: Int, key: ByteArray, o: Offer) {
        val sock = Socket()
        var end = State.FAILED; var reason = "link"
        try {
            dir.mkdirs()
            if (!mine(g) { socket = sock }) return
            fetch(g, o, sock, host, port, key)
            end = State.READY; reason = ""
        } catch (e: Stop) { reason = e.why }
        catch (e: VideoLink.Companion.Refused) { reason = e.why }
        catch (e: Exception) { Log.w(TAG, "update: $e") }
        finally { try { sock.close() } catch (_: Exception) {} }
        if (mine(g) { socket = null; why = reason; state = end }) onChange()
    }

    private fun fetch(g: Int, o: Offer, sock: Socket, host: String, port: Int, key: ByteArray) {
        val part = part(o)
        if (part.length() > o.size) part.delete()
        // the rest of the file, its copy in Android's install session, and room to unpack
        if (dir.usableSpace < (o.size - part.length()) + 2 * o.size) throw Stop("space")
        if (part.length() < o.size) RandomAccessFile(part, "rw").use { f ->
            sock.connect(InetSocketAddress(host, port), 3000)
            sock.tcpNoDelay = true; sock.soTimeout = 5000
            val input = DataInputStream(sock.getInputStream().buffered(65536)); val out = sock.getOutputStream()
            val (kenc, kmac) = VideoLink.handshake(input, out, key, random)
            val rx = VideoLink.RecordCipher(kenc, kmac); val tx = VideoLink.RecordCipher(kenc, kmac)
            kenc.fill(0); kmac.fill(0)
            sock.soTimeout = DATA_MS.toInt()   // the keepalive comes every 10 s at the latest
            var at = f.length(); f.seek(at)
            mine(g) { percent = (at * 100 / o.size).toInt() }; onChange()
            var asked = at; var waiting = 0; var again = false   // again: LANcap was busy, what is in flight is let go by
            var rxSeq = 0L; var txSeq = 0L; var last = System.nanoTime(); var busy = false
            val body = ByteArray(MAX_RECORD); val head = "K${o.version}|"
            while (at < o.size) {
                if (again && waiting == 0) { Thread.sleep(BUSY_MS); again = false; asked = at }
                while (!again && waiting < WINDOW && asked < o.size) {
                    val n = minOf(PIECE.toLong(), o.size - asked)
                    out.write(tx.seal("Otab|${o.version}|$asked|$n".toByteArray(), ++txSeq)); asked += n; ++waiting
                }
                if (System.nanoTime() - last > DATA_MS * 1_000_000) throw Stop(if (busy) "busy" else if (at == 0L) "silent" else "link")
                val n = try { input.readInt() } catch (_: SocketTimeoutException) { throw Stop(if (at == 0L) "silent" else "link") }
                if (n !in 21..MAX_RECORD) throw Stop("link")
                input.readFully(body, 0, n)
                val r = rx.open(body, n, ++rxSeq) ?: throw Stop("link")
                when (r[0].toInt().toChar()) {
                    'K' -> if (r.size > 1) {
                        val h = String(r, 0, minOf(r.size, 48), Charsets.ISO_8859_1)
                        val bar = h.indexOf('|', head.length)
                        if (!h.startsWith(head) || bar < 0) throw Stop("err")
                        if (--waiting < 0) throw Stop("err")
                        if (again) continue
                        val len = r.size - bar - 1
                        if (digits(h.substring(head.length, bar)) != at || len.toLong() != minOf(PIECE.toLong(), o.size - at)) throw Stop("err")
                        if (!mine(g) { f.write(r, bar + 1, len) }) throw Stop("stop")   // stopped meanwhile: the file may be another run's now
                        at += len; last = System.nanoTime(); busy = false
                        val pc = (at * 100 / o.size).toInt()
                        if (pc != percent && mine(g) { percent = pc }) onChange()
                    }
                    'Y' -> {
                        val w = String(r, Charsets.ISO_8859_1).substringAfter('|', "err").take(12)
                        if (w != "busy") throw Stop(w)
                        --waiting; again = true; busy = true
                    }
                    'S' -> throw Stop("call")
                }
            }
            f.fd.sync()
        }
        if (sha256(part) != o.sha256) { part.delete(); throw Stop("hash") }
        if (!mine(g) {}) throw Stop("stop")
        if (!part.renameTo(apk(o))) throw Stop("err")
    }

    /** Files of versions no longer offered (or installed by now) go. */
    private fun tidy(keep: Offer?) {
        val names = keep?.let { setOf(apk(it).name, part(it).name) } ?: emptySet()
        dir.listFiles()?.forEach { if (it.name !in names) it.delete() }
    }
}
