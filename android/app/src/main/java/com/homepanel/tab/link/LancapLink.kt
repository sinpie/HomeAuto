package com.homepanel.tab.link

import java.io.InputStream
import java.io.OutputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketTimeoutException
import java.security.SecureRandom
import java.util.concurrent.ArrayBlockingQueue
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

// LANcap event link (port of the lancap part of HomePanel/wallpad_link.cpp).
// Protocol (canonical: LANcap/ebyte/rootfs/overlay/usr/local/sbin/lancap-events, top comment):
//   LANcap broadcasts "LANCAP|1|<tcp port>" on UDP <beacon port>; the panel connects to the sender.
//   LANcap: HELLO|LANcap|<nL>; panel: AUTH|<nP>|<mac("P|" nL nP)>; LANcap: OK|<mac("L|" nP nL)>, checked here.
//   Then every line is E|<seq>|<ciphertext hex>|<tag hex>: seq 1,2,3.., tag = HMAC(kmac, "L2P|" seq ciphertext)
//   checked before anything else, plaintext = ciphertext XOR HMAC(kenc, seq block) blocks.
//   kenc/kmac = HMAC(key, "enc|"/"mac|" nL nP). MACs are HMAC-SHA256 cut to 16 bytes; nonces 8 random bytes; hex
//   lowercase. After AUTH the panel sends only commands: C|<seq>|<ciphertext hex>|<tag hex>, seq per connection,
//   tag = HMAC(kmac, "P2L|" seq ciphertext), keystream block = HMAC(kenc, "P" seq block). Commands: CALL|D / CALL|U.
//   A command is sent only on a live, authenticated link and dropped at once if the link breaks: never later.

data class LancapStatus(val enabled: Boolean = false, val connected: Boolean = false, val peer: String = "",
                        val lines: Long = 0, val rejected: Long = 0, val lastAt: Long = 0)

class LancapLink(private val net: NetworkInfo) {
    companion object {
        const val LINE = 64           // plaintext event line, <= 63 bytes
        const val FRAME = 192         // framed line, <= 191 bytes (a 63-byte line frames to 172)
        const val STEP_MS = 5000L     // HELLO and OK must each arrive within this
        const val SILENT_MS = 30000L  // LANcap pings every 10 s: drop after 30 s without a frame
        const val RETRY_MS = 5000L    // after a failed or dropped connection
        const val SETUP_RETRY_MS = 2000L   // over the Wi-Fi setup network (the user is waiting)
        const val READ_MS = 1000      // read wait of the handshake
        const val IDLE_READ_MS = 10000   // and after it: LANcap pings every 10 s (commands go out from the writer thread)
        const val QUICK_AFTER_MS = 10000L // a session shorter than this is not redialled at once twice in a row
        const val EVENT_WAIT_MS = 5000L   // the UI is that far behind (stopped): the line is dropped and counted
        private val BEACON = Regex("""LANCAP\|1\|(\d{1,5})""")

        fun lancapEvent(s: String) = s == "PING" || s == "ELEVERR" || s == "OFFICEERR" ||
            s.startsWith("ELEV|") || s.startsWith("ELEVLAST|") || s.startsWith("CCTV|") || s.startsWith("RING|") || s.startsWith("OFFICE|") || s.startsWith("WALLPAD|") || s.startsWith("WIFI|") ||
            s.startsWith("DOOR|") || s.startsWith("CAR|") ||   // lobby door calls and car arrivals (receive only)
            s.startsWith("SET|") ||   // shared settings relayed by LANcap from another panel
            s.startsWith("RES|ANSWER|") || s.startsWith("RES|OPEN|") ||   // replies to this panel's intercom relay commands
            s.startsWith("CAPS|") || s.startsWith("STAT|") ||   // LANcap's features (after PING) and its own state
            s.startsWith("CALLER|") || s.startsWith("HIST|") ||   // a call's caller address; the stored history (HIST|<since>)
            s.startsWith("ELOG|") || s.startsWith("EDAY|") || s.startsWith("ENERGY|") ||   // energy page (readings, day starts, months)
            s.startsWith("NOTICE|") ||   // complex notices (list, title and body pieces, NEW)
            s.startsWith("REC|") ||   // call recordings kept on LANcap (state, list, finished, deleted)
            s.startsWith("OTA|") ||   // app and firmware files kept on LANcap (AppUpdate)
            s.startsWith("RS|")   // the RS485 bus read by LANcap (state, packet pairs, command results)

        // Intercom relay commands (LANcap stage 2, LANcap/ebyte/INTERCOM_RELAY.md section 9). Approved by the user
        // 2026-12-08: answer a lobby call ringing on this panel, open that lobby door, hang up. Sent only from here.
        fun answerCommand(station: String): String? =
            station.takeIf { it.isNotEmpty() && it.length <= 12 && it.all(Char::isLetterOrDigit) }?.let { "ANSWER|$it" }
        const val OPEN_COMMAND = "OPEN"
        // Complex server notices, read only (approved 2026-12-10: GETs when the pad asks; no delete or other change).
        const val NOTICE_LIST_COMMAND = "NOTICE|LIST"
        fun noticeGetCommand(kind: String, id: String): String? =
            if ((kind == "all" || kind == "own") && id.length in 1..12 && id.all { it in '0'..'9' }) "NOTICE|GET|$kind|$id" else null
        const val HANGUP_COMMAND = "HANGUP"
        // The wallpad RS485 bus through LANcap (LANcap/ebyte/WALLPAD_PROXY.md 7.4): subscribe to its packets, and
        // one device command (body without the checksum; LANcap checks it against the approved list again, finds the
        // bus slot and retries). Called only by WallpadLink, with the packets its builders made.
        fun rsSubCommand(on: Boolean) = "RS|SUB|${if (on) 1 else 0}"
        fun rsCommand(id: Int, body: IntArray): String? =
            if (id in 1..99_999_999 && body.size in 3..9 && body.all { it in 0..255 })
                "RS|C|$id|${toHex(ByteArray(body.size) { body[it].toByte() })}" else null

        // Wi-Fi profile for LANcap (LANcap/ebyte/WIFI_SETUP.md section 2.1): a line holds at most 63 bytes, so the
        // profile goes in pieces: WIFI|BEGIN, WIFI|SSID|<hex> .., WIFI|PSK|<hex> .., WIFI|APPLY|<ssid bytes>|<psk bytes>.
        // ssid 1..32 bytes (UTF-8); psk 8..63 printable ASCII or 64 hex (an open network is refused). Not Bus traffic.
        const val WIFI_PIECE = 48     // hex characters per SSID/PSK line
        fun wifiProfileError(ssid: String, psk: String): String? {
            val sb = ssid.toByteArray(Charsets.UTF_8).size
            return when {
                sb == 0 -> "Wi-Fi 이름을 넣어 주세요"
                sb > 32 -> "Wi-Fi 이름이 너무 깁니다 (32바이트까지)"
                psk.isEmpty() -> "비밀번호를 넣어 주세요 (열린 망은 쓸 수 없습니다)"
                psk.length == 64 && psk.all { Character.digit(it, 16) >= 0 } -> null
                psk.any { it.code < 0x20 || it.code > 0x7e } -> "비밀번호에 쓸 수 없는 글자가 있습니다"
                psk.length < 8 || psk.length > 63 -> "비밀번호는 8~63자입니다"
                else -> null
            }
        }
        fun wifiCommands(ssid: String, psk: String): List<String>? {
            if (wifiProfileError(ssid, psk) != null) return null
            val s = ssid.toByteArray(Charsets.UTF_8); val k = psk.toByteArray(Charsets.US_ASCII)
            return listOf("WIFI|BEGIN") + toHex(s).chunked(WIFI_PIECE).map { "WIFI|SSID|$it" } +
                toHex(k).chunked(WIFI_PIECE).map { "WIFI|PSK|$it" } + "WIFI|APPLY|${s.size}|${k.size}"
        }

        fun hmac(key: ByteArray, data: ByteArray): ByteArray =
            Mac.getInstance("HmacSHA256").run { init(SecretKeySpec(key, "HmacSHA256")); doFinal(data) }
        private const val HEX = "0123456789abcdef"
        fun toHex(b: ByteArray, n: Int = b.size): String {
            val c = CharArray(2 * n)
            for (i in 0 until n) { val v = b[i].toInt() and 0xFF; c[2 * i] = HEX[v shr 4]; c[2 * i + 1] = HEX[v and 15] }
            return String(c)
        }
        fun fromHex(s: String): ByteArray? {
            if (s.length % 2 != 0) return null
            val out = ByteArray(s.length / 2)
            for (i in out.indices) {
                val hi = Character.digit(s[2 * i], 16); val lo = Character.digit(s[2 * i + 1], 16)
                if (hi < 0 || lo < 0) return null
                out[i] = ((hi shl 4) or lo).toByte()
            }
            return out
        }
        fun sameBytes(a: ByteArray, b: ByteArray, n: Int): Boolean {   // constant time
            var d = 0
            for (i in 0 until n) d = d or (a[i].toInt() xor b[i].toInt())
            return d == 0
        }
        fun be(v: Long) = byteArrayOf((v shr 24).toByte(), (v shr 16).toByte(), (v shr 8).toByte(), v.toByte())

        /** E|<seq>|<ct>|<tag> -> plaintext, null: wrong seq, bad tag, malformed, not UTF-8 or with control characters. */
        fun openFrame(line: String, seq: Long, kenc: ByteArray, kmac: ByteArray): String? = openFrame(line, seq, keyed(kenc), keyed(kmac))
        /** A MAC ready for one key: made once a session and used for every line (doFinal leaves it ready again). */
        fun keyed(key: ByteArray): Mac = Mac.getInstance("HmacSHA256").apply { init(SecretKeySpec(key, "HmacSHA256")) }
        private val L2P = "L2P|".toByteArray(); private val P2L = "P2L|".toByteArray()
        fun openFrame(line: String, seq: Long, kenc: Mac, kmac: Mac): String? {
            if (!line.startsWith("E|")) return null
            val bar1 = line.indexOf('|', 2)
            if (bar1 <= 2) return null
            val s = line.substring(2, bar1).toLongOrNull() ?: return null
            if (!line.substring(2, bar1).all { it.isDigit() } || s != seq) return null
            val bar2 = line.indexOf('|', bar1 + 1)
            if (bar2 < 0 || line.length - bar2 - 1 != 32) return null
            val ctHex = line.substring(bar1 + 1, bar2)
            val n = ctHex.length / 2
            if (ctHex.length % 2 != 0 || n == 0 || n >= LINE) return null
            val ct = fromHex(ctHex) ?: return null
            val tag = fromHex(line.substring(bar2 + 1)) ?: return null
            kmac.update(L2P); kmac.update(be(seq)); val mac = kmac.doFinal(ct)
            if (!sameBytes(mac, tag, 16)) return null   // checked before decrypting
            val out = ByteArray(n)
            var b = 0
            while (b * 32 < n) {
                kenc.update(be(seq)); val ks = kenc.doFinal(be(b.toLong()))
                for (i in b * 32 until minOf(n, b * 32 + 32)) out[i] = (ct[i].toInt() xor ks[i - b * 32].toInt()).toByte()
                b++
            }
            // Printable ASCII, or valid UTF-8 (notice titles and bodies, 2026-12-10); never control characters.
            if (out.any { val v = it.toInt() and 0xFF; v < 0x20 || v == 0x7f }) return null
            return try {
                Charsets.UTF_8.newDecoder().onMalformedInput(java.nio.charset.CodingErrorAction.REPORT)
                    .onUnmappableCharacter(java.nio.charset.CodingErrorAction.REPORT).decode(java.nio.ByteBuffer.wrap(out)).toString().takeIf { t -> t.none { it in '\u0080'..'\u009f' || it == '\u2028' || it == '\u2029' } }
            } catch (_: java.nio.charset.CharacterCodingException) { null }
        }
        /** One pad -> LANcap command frame (without the newline). */
        fun commandFrame(text: String, seq: Long, kenc: ByteArray, kmac: ByteArray): String = commandFrame(text, seq, keyed(kenc), keyed(kmac))
        fun commandFrame(text: String, seq: Long, kenc: Mac, kmac: Mac): String {
            val t = text.toByteArray()
            val ct = ByteArray(t.size)
            var b = 0
            while (b * 32 < t.size) {
                kenc.update('P'.code.toByte()); kenc.update(be(seq)); val ks = kenc.doFinal(be(b.toLong()))
                for (i in b * 32 until minOf(t.size, b * 32 + 32)) ct[i] = (t[i].toInt() xor ks[i - b * 32].toInt()).toByte()
                b++
            }
            kmac.update(P2L); kmac.update(be(seq)); val mac = kmac.doFinal(ct)
            return "C|$seq|${toHex(ct)}|${toHex(mac, 16)}"
        }
    }

    private val lock = Object()
    private var status = LancapStatus()
    private var key: ByteArray? = null
    private var beaconPort = 8892
    @Volatile private var redialFlag = false
    @Volatile private var configGen = 0
    // LANcap -> UI. The UI takes up to 32 lines a tick (250 ms); when it falls behind the reader waits (the lines stay
    // in TCP) instead of dropping one: a lost DOOR|end or RES would leave a call on screen.
    private val events = ArrayBlockingQueue<String>(64)
    private class Cmd(val session: Long, val text: String)   // a command belongs to the session it was asked in
    private val commands = ArrayBlockingQueue<Cmd>(12)  // UI -> link, small and flushed on every connect
    private var thread: Thread? = null
    private val random = SecureRandom()

    /** keyHex: 64 hex characters (same value as LANcap's PANEL_KEY), else the link is off. */
    fun begin(beaconPort: Int, keyHex: String) {
        val k = keyHex.trim().let { if (it.length == 64) fromHex(it) else null }
        synchronized(lock) {
            key = k; this.beaconPort = beaconPort; configGen++
            status = status.copy(enabled = k != null && beaconPort in 1..65535)
        }
        if (thread == null) {
            thread = Thread({ task() }, "lancap").apply { isDaemon = true; start() }
            Thread({ writer() }, "lancap-tx").apply { isDaemon = true; start() }
        }
    }
    fun status(): LancapStatus = synchronized(lock) { status }
    fun pop(): String? = events.poll()
    fun redial() { redialFlag = true }
    /** Lines of the live session were dropped (the UI stood still for long): what LANcap told us since is incomplete. */
    @Volatile var linesLost = false; private set
    /** Ends the live session; the link is made again at once and LANcap tells its state from the start. */
    fun resync() { try { live?.socket?.close() } catch (_: Exception) {} }
    /** Authenticated sessions so far: a change means the link was made again (lines sent meanwhile were missed). */
    @Volatile var sessions = 0L; private set
    /** Debug (LANCAPHOST): connect to this host:port instead of waiting for a beacon; null = beacons. Lost on restart. */
    @Volatile var testPeer: Pair<String, Int>? = null
        set(v) { field = v; redialFlag = true }
    /** A way to LANcap other than the default network: its Wi-Fi setup network (lancap-wifi-setup), which the
     *  tablet joins for the app alone. Sockets come from that network; no beacon is needed (fixed address). */
    interface Route { val host: String; val port: Int; fun socket(): Socket }
    @Volatile var route: Route? = null
        set(v) { field = v; redialFlag = true }
    /** Queue lines that must go out together (in order); false when not connected or there is no room for all. */
    fun sendAll(lines: List<String>): Boolean {
        if (lines.isEmpty() || lines.any { it.isEmpty() || it.length >= LINE }) return false
        if (!synchronized(lock) { status.connected }) return false
        if (commands.remainingCapacity() < lines.size) return false   // one producer (the UI thread): room stays
        val n = sessions; lines.forEach { commands.offer(Cmd(n, it)) }
        return true
    }
    /** Queue one command for the live link; false when not connected or the queue is full. */
    fun send(text: String): Boolean {
        if (text.isEmpty() || text.length >= LINE) return false
        if (!synchronized(lock) { status.connected }) return false
        return commands.offer(Cmd(sessions, text))
    }

    private fun set(connected: Boolean, peer: String) = synchronized(lock) { status = status.copy(connected = connected, peer = peer) }
    private fun count(accepted: Boolean) = synchronized(lock) {
        status = if (accepted) status.copy(lines = status.lines + 1, lastAt = nowMs()) else status.copy(rejected = status.rejected + 1)
    }

    private class Session(val socket: Socket, val input: InputStream, val output: OutputStream, var txSeq: Long = 0,
                          var kenc: ByteArray = ByteArray(0), var kmac: ByteArray = ByteArray(0), var authed: Boolean = false) {
        // one pair for the reader thread and one for the writer (a Mac is not for two threads at once)
        var rxEnc: Mac? = null; var rxMac: Mac? = null; var txEnc: Mac? = null; var txMac: Mac? = null
    }

    // The live, authenticated session (null between sessions). Commands are written by their own thread the moment they
    // are queued, so the reader can wait long (it used to wake every 50 ms to look for commands: CPU and battery).
    @Volatile private var live: Session? = null
    private fun writer() {
        while (true) {
            val cmd = try { commands.take() } catch (_: InterruptedException) { return }
            val s = live ?: continue   // no link: dropped, never sent later
            if (cmd.session != sessions) continue   // asked before the link was made again: not this session's
            try {
                synchronized(s) {
                    if (!s.authed) return@synchronized
                    val frame = commandFrame(cmd.text, ++s.txSeq, s.txEnc!!, s.txMac!!) + "\n"
                    s.output.write(frame.toByteArray()); s.output.flush()
                }
            } catch (_: Exception) { try { s.socket.close() } catch (_: Exception) {} }   // the reader sees it and redials
        }
    }
    // One line (without \r\n) within timeoutMs. null: timeout, closed, or longer than cap-1.
    private fun readLine(s: Session, cap: Int, timeoutMs: Long): String? {
        val sb = StringBuilder(FRAME)
        val start = nowMs()
        while (true) {
            val ch = try { s.input.read() } catch (_: SocketTimeoutException) { -2 }
            if (ch == -1) return null
            if (nowMs() - start >= timeoutMs) return null   // each byte: a peer dripping bytes must not hold a handshake step
            if (ch == -2) continue
            if (ch == '\r'.code) continue
            if (ch == '\n'.code) return sb.toString()
            if (sb.length >= cap - 1) return null
            sb.append(ch.toChar())
        }
    }
    private fun handshake(s: Session, key: ByteArray): Boolean {
        val hello = readLine(s, FRAME, STEP_MS) ?: return false
        if (!hello.startsWith("HELLO|LANcap|") || hello.length != 13 + 16) return false
        val nl = fromHex(hello.substring(13)) ?: return false
        val np = ByteArray(8).also { random.nextBytes(it) }
        val mac = hmac(key, "P|".toByteArray() + nl + np)
        s.output.write("AUTH|${toHex(np)}|${toHex(mac, 16)}\n".toByteArray()); s.output.flush()
        val ok = readLine(s, FRAME, STEP_MS) ?: return false
        if (!ok.startsWith("OK|") || ok.length != 3 + 32) return false
        val got = fromHex(ok.substring(3)) ?: return false
        val expect = hmac(key, "L|".toByteArray() + np + nl)
        if (!sameBytes(expect, got, 16)) return false   // not the LANcap that holds our key
        s.kenc = hmac(key, "enc|".toByteArray() + nl + np)
        s.kmac = hmac(key, "mac|".toByteArray() + nl + np)
        s.rxEnc = keyed(s.kenc); s.rxMac = keyed(s.kmac); s.txEnc = keyed(s.kenc); s.txMac = keyed(s.kmac)
        return true
    }

    private fun task() {
        var udp: DatagramSocket? = null
        var udpPort = 0
        var lastTry = 0L; var tried = false
        var lastGood: InetAddress? = null
        var again: Pair<InetAddress, Int>? = null   // the LANcap of a session that just dropped: try it once at once
        var wasQuick = false
        val packet = DatagramPacket(ByteArray(64), 64)
        while (true) {
            try {
                val k = synchronized(lock) { key }
                val rt = route
                if (k == null || (rt == null && (!net.up() || net.localIp() == null))) {
                    udp?.close(); udp = null
                    Thread.sleep(500); continue
                }
                val gap = if (rt != null) SETUP_RETRY_MS else RETRY_MS
                if (rt == null && (udp == null || udpPort != beaconPort)) {
                    udp?.close()
                    udp = try {
                        DatagramSocket(null).apply { reuseAddress = true; broadcast = true; soTimeout = 500; bind(InetSocketAddress(beaconPort)) }
                    } catch (_: Exception) { null }
                    udpPort = beaconPort
                    if (udp == null) { Thread.sleep(1000); continue }
                }
                val tp = testPeer
                val from: InetAddress; val port: Int
                val quick = again; again = null; wasQuick = quick != null
                if (quick != null) {
                    // A dropped link (a Wi-Fi blip) comes back at once, without waiting for a beacon or RETRY_MS:
                    // LANcap keeps a call for only 5 s for the panel that has it.
                    from = quick.first; port = quick.second
                } else if (rt != null) {
                    if (tried && nowMs() - lastTry < gap) { Thread.sleep(200); continue }
                    from = try { InetAddress.getByName(rt.host) } catch (_: Exception) { Thread.sleep(1000); continue }
                    port = rt.port
                } else if (tp != null) {
                    if (tried && nowMs() - lastTry < gap) { Thread.sleep(200); continue }
                    from = try { InetAddress.getByName(tp.first) } catch (_: Exception) { Thread.sleep(1000); continue }
                    port = tp.second
                } else {
                    packet.length = 64
                    try { udp!!.receive(packet) } catch (_: SocketTimeoutException) { continue }
                    val beacon = String(packet.data, 0, packet.length, Charsets.US_ASCII).trimEnd('\r', '\n')
                    from = packet.address
                    val m = BEACON.matchEntire(beacon) ?: continue
                    port = m.groupValues[1].toInt()
                    if (port !in 1..65535) continue
                }
                // slow down after a failure or drop; the LANcap this panel last talked to is tried at once (other senders'
                // beacons cannot keep it out)
                if (quick == null && tried && nowMs() - lastTry < gap && from != lastGood) continue
                tried = true; lastTry = nowMs()
                val sock = try { rt?.socket() ?: Socket() } catch (_: Exception) { Thread.sleep(1000); continue }
                try { sock.connect(InetSocketAddress(from, port), 3000) } catch (_: Exception) { sock.close(); continue }
                sock.tcpNoDelay = true; sock.soTimeout = READ_MS
                // buffered: lines are read a byte at a time (a timeout leaves the buffer as it was)
                val s = Session(sock, sock.getInputStream().buffered(1024), sock.getOutputStream())
                val gen = configGen
                var since = 0L
                fun dropped() { if (nowMs() - since >= QUICK_AFTER_MS || !wasQuick) again = from to port }   // else beacons and RETRY_MS pace it
                try {
                    if (!handshake(s, k)) { count(false); continue }
                    // Empty the command queue before "connected" is published: nothing queued earlier may go out
                    // in this session, and a send() accepted from now on is not wiped.
                    redialFlag = false
                    commands.clear()
                    events.clear(); linesLost = false   // an earlier session's lines (CAPS of this one must have room)
                    udp?.close(); udp = null            // else beacons pile up in it, and after the session old ones are read first
                    sock.soTimeout = IDLE_READ_MS
                    since = nowMs()
                    s.authed = true
                    sessions++   // before the writer can see the session: what was asked earlier is not this one's
                    live = s
                    set(true, from.hostAddress ?: "")
                    lastGood = from
                    var seq = 1L
                    while ((rt != null || net.up()) && !redialFlag && gen == configGen) {   // redial is noticed at the next line (PING every 10 s)
                        val line = readLine(s, FRAME, SILENT_MS) ?: break
                        val text = openFrame(line, seq, s.rxEnc!!, s.rxMac!!)
                        if (text == null) { count(false); break }   // gap, replay, forgery
                        ++seq
                        if (!lancapEvent(text)) { count(false); continue }
                        // once a line is lost the session is made again anyway (resync): no more waiting 5 s for each one
                        val taken = if (linesLost) events.offer(text) else events.offer(text, EVENT_WAIT_MS, java.util.concurrent.TimeUnit.MILLISECONDS)
                        if (!taken) linesLost = true
                        count(taken)
                    }
                    if ((rt != null || net.up()) && !redialFlag && gen == configGen) dropped()   // not redialled
                } catch (_: Exception) {
                    if (s.authed && !redialFlag && gen == configGen) dropped()
                } finally {
                    set(false, "")      // first: send() refuses from here on
                    live = null
                    synchronized(s) { s.authed = false }   // a write under way finishes first; none after this
                    commands.clear()    // a command that never got out is dropped, not sent later
                    try { sock.close() } catch (_: Exception) {}
                    s.kenc.fill(0); s.kmac.fill(0)
                    lastTry = nowMs()
                }
            } catch (e: InterruptedException) { return }
            catch (e: Exception) { try { Thread.sleep(1000) } catch (_: InterruptedException) { return } }
        }
    }
}
