package com.homepanel.tab.link

import android.content.SharedPreferences
import com.homepanel.tab.link.LancapLink.Companion.be
import com.homepanel.tab.link.LancapLink.Companion.fromHex
import com.homepanel.tab.link.LancapLink.Companion.hmac
import com.homepanel.tab.link.LancapLink.Companion.sameBytes
import com.homepanel.tab.link.LancapLink.Companion.toHex
import java.io.BufferedReader
import java.io.InputStreamReader
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit

/** Test key (never the real PANEL_KEY). */
const val TEST_KEY = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"

/** A LANcap event port on 127.0.0.1, written from the protocol text in lancap-events (header): HELLO/AUTH/OK, then
 *  E|seq|ct|tag lines to the pad and C|seq|ct|tag commands from it. One connection at a time. */
class FakeLancap(keyHex: String = TEST_KEY) : AutoCloseable {
    private val key = fromHex(keyHex)!!
    private val server = ServerSocket(0, 4, InetAddress.getByName("127.0.0.1")).apply { soTimeout = 8000 }
    val port get() = server.localPort
    @Volatile private var sock: Socket? = null
    private var kenc = ByteArray(0); private var kmac = ByteArray(0)
    private var seq = 0L
    val commands = LinkedBlockingQueue<String>()   // pad -> LANcap plaintext, in order
    @Volatile var badCommands = 0
    /** false: answer AUTH with an OK made from another key (a LANcap that is not ours). */
    var honest = true

    /** Accepts the pad's next connection and runs the handshake; false if the pad's AUTH was wrong. */
    fun accept(): Boolean {
        val s = server.accept(); sock = s
        s.soTimeout = 8000
        val nl = ByteArray(8) { (it * 7 + 3).toByte() }
        val out = s.getOutputStream()
        out.write("HELLO|LANcap|${toHex(nl)}\n".toByteArray()); out.flush()
        val r = BufferedReader(InputStreamReader(s.getInputStream(), Charsets.US_ASCII))
        val auth = r.readLine()?.split('|') ?: return false
        if (auth.size != 3 || auth[0] != "AUTH") return false
        val np = fromHex(auth[1]) ?: return false
        if (!sameBytes(hmac(key, "P|".toByteArray() + nl + np), fromHex(auth[2])!!, 16)) return false
        val okKey = if (honest) key else ByteArray(32) { 9 }
        out.write("OK|${toHex(hmac(okKey, "L|".toByteArray() + np + nl), 16)}\n".toByteArray()); out.flush()
        kenc = hmac(key, "enc|".toByteArray() + nl + np); kmac = hmac(key, "mac|".toByteArray() + nl + np)
        seq = 0
        s.soTimeout = 0   // the command reader waits as long as the link lives
        val ke = kenc; val km = kmac
        Thread({
            var rx = 0L
            try {
                while (true) {
                    val l = r.readLine() ?: break
                    val t = openCommand(l, ++rx, ke, km)
                    if (t == null) { badCommands++; break } else commands.add(t)
                }
            } catch (_: Exception) {}
        }, "fake-lancap-rx").apply { isDaemon = true; start() }
        return true
    }

    /** One event line, framed with the next sequence number. */
    fun seal(text: String, s: Long = ++seq): String {
        val pt = text.toByteArray()
        val ct = ByteArray(pt.size) { i ->
            val ks = hmac(kenc, be(s) + be((i / 32).toLong()))
            (pt[i].toInt() xor ks[i % 32].toInt()).toByte()
        }
        val tag = hmac(kmac, "L2P|".toByteArray() + be(s) + ct)
        return "E|$s|${toHex(ct)}|${toHex(tag, 16)}\n"
    }
    fun send(vararg lines: String) = raw(lines.joinToString("") { seal(it) })
    /** Bytes as they are, optionally in pieces of `piece` bytes with a pause between (TCP fragments). */
    fun raw(text: String, piece: Int = 0) {
        val out = sock!!.getOutputStream()
        val b = text.toByteArray()
        if (piece <= 0) { out.write(b); out.flush(); return }
        var i = 0
        while (i < b.size) { val n = minOf(piece, b.size - i); out.write(b, i, n); out.flush(); i += n; Thread.sleep(2) }
    }
    fun command(ms: Long = 3000): String? = commands.poll(ms, TimeUnit.MILLISECONDS)

    /** A video port that only does the handshake and keeps every viewer open (the voice needs a live video link). */
    fun videoPort(): Int {
        val vs = ServerSocket(0, 4, InetAddress.getByName("127.0.0.1"))
        videoServer = vs
        Thread({
            try {
                while (true) {
                    val s = vs.accept(); viewers += s
                    val nl = ByteArray(8) { (it + 40).toByte() }
                    s.getOutputStream().write("HELLO|LANcap|${toHex(nl)}\n".toByteArray())
                    val auth = BufferedReader(InputStreamReader(s.getInputStream())).readLine()?.split('|') ?: continue
                    val np = fromHex(auth.getOrElse(1) { "" }) ?: continue
                    s.getOutputStream().write("OK|${toHex(hmac(key, "VL|".toByteArray() + np + nl), 16)}\n".toByteArray())
                }
            } catch (_: Exception) {}
        }, "fake-video").apply { isDaemon = true; start() }
        return vs.localPort
    }
    private var videoServer: ServerSocket? = null
    private val viewers = java.util.concurrent.CopyOnWriteArrayList<Socket>()
    fun drop() { try { sock?.close() } catch (_: Exception) {} }
    override fun close() { drop(); server.close(); videoServer?.close(); viewers.forEach { try { it.close() } catch (_: Exception) {} } }

    companion object {
        fun openCommand(l: String, s: Long, kenc: ByteArray, kmac: ByteArray): String? {
            val f = l.split('|')
            if (f.size != 4 || f[0] != "C" || f[1].toLongOrNull() != s) return null
            val ct = fromHex(f[2]) ?: return null
            if (!sameBytes(hmac(kmac, "P2L|".toByteArray() + be(s) + ct), fromHex(f[3]) ?: return null, 16)) return null
            return String(ByteArray(ct.size) { i ->
                val ks = hmac(kenc, byteArrayOf('P'.code.toByte()) + be(s) + be((i / 32).toLong()))
                (ct[i].toInt() xor ks[i % 32].toInt()).toByte()
            })
        }
        fun freeUdpPort() = DatagramSocket(0).use { it.localPort }
    }
}

object UpNet : NetworkInfo {
    override fun up() = true
    override fun localIp(): String? = "127.0.0.1"
    override fun rssi() = 0
}

/** Waits for cond, calling step meanwhile (e.g. the controller's tick); false after ms. */
fun waitFor(ms: Long = 5000, step: () -> Unit = {}, cond: () -> Boolean): Boolean {
    val end = System.currentTimeMillis() + ms
    while (System.currentTimeMillis() < end) { step(); if (cond()) return true; Thread.sleep(10) }
    return cond()
}

/** SharedPreferences in memory (Config in tests). */
class MemPrefs : SharedPreferences {
    private val m = HashMap<String, Any?>()
    override fun getAll(): MutableMap<String, *> = m
    override fun getString(k: String, d: String?) = m[k] as String? ?: d
    override fun getStringSet(k: String, d: MutableSet<String>?) = d
    override fun getInt(k: String, d: Int) = m[k] as Int? ?: d
    override fun getLong(k: String, d: Long) = m[k] as Long? ?: d
    override fun getFloat(k: String, d: Float) = m[k] as Float? ?: d
    override fun getBoolean(k: String, d: Boolean) = m[k] as Boolean? ?: d
    override fun contains(k: String) = m.containsKey(k)
    override fun registerOnSharedPreferenceChangeListener(l: SharedPreferences.OnSharedPreferenceChangeListener?) {}
    override fun unregisterOnSharedPreferenceChangeListener(l: SharedPreferences.OnSharedPreferenceChangeListener?) {}
    override fun edit(): SharedPreferences.Editor = object : SharedPreferences.Editor {
        override fun putString(k: String, v: String?) = apply { m[k] = v }
        override fun putStringSet(k: String, v: MutableSet<String>?) = apply { m[k] = v }
        override fun putInt(k: String, v: Int) = apply { m[k] = v }
        override fun putLong(k: String, v: Long) = apply { m[k] = v }
        override fun putFloat(k: String, v: Float) = apply { m[k] = v }
        override fun putBoolean(k: String, v: Boolean) = apply { m[k] = v }
        override fun remove(k: String) = apply { m.remove(k) }
        override fun clear() = apply { m.clear() }
        override fun commit() = true
        override fun apply() {}
    }
}
