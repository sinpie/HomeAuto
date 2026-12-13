package com.homepanel.tab.link

import com.homepanel.tab.link.LancapLink.Companion.be
import com.homepanel.tab.link.LancapLink.Companion.fromHex
import com.homepanel.tab.link.LancapLink.Companion.hmac
import com.homepanel.tab.link.LancapLink.Companion.toHex
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.file.Files

/** AppUpdate against a fake LANcap video port: OTA lines, O up, K/Y down. */
class AppUpdateTest {
    private val key = fromHex(TEST_KEY)!!
    private val dir = Files.createTempDirectory("update").toFile()
    private val server = ServerSocket(0, 2, InetAddress.getByName("127.0.0.1"))
    private val data = ByteArray(100_000).also { java.util.Random(3).nextBytes(it) }
    private val sha = toHex(java.security.MessageDigest.getInstance("SHA-256").digest(data))
    private val up = AppUpdate(dir, 100) {}
    @After fun end() { up.stop("user"); server.close(); dir.deleteRecursively() }

    private class Peer(val sock: Socket, kenc: ByteArray, kmac: ByteArray) {
        private val ke = kenc; private val km = kmac
        private val out = DataOutputStream(sock.getOutputStream()); private val input = DataInputStream(sock.getInputStream())
        private var seq = 0L
        fun send(pt: ByteArray) {
            val s = ++seq
            val ct = ByteArray(pt.size)
            for (b in 0..(pt.size - 1) / 32) { val k = hmac(ke, byteArrayOf('V'.code.toByte()) + be(s) + be(b.toLong())); for (i in b * 32 until minOf(pt.size, b * 32 + 32)) ct[i] = (pt[i].toInt() xor k[i % 32].toInt()).toByte() }
            out.writeInt(4 + ct.size + 16); out.write(be(s)); out.write(ct); out.write(hmac(km, "VID|".toByteArray() + be(s) + ct).copyOf(16)); out.flush()
        }
        fun send(s: String) = send(s.toByteArray())
        fun up(): String {
            val n = input.readInt(); val s = input.readInt().toLong()
            val ct = ByteArray(n - 20).also { input.readFully(it) }; input.readFully(ByteArray(16))
            val k = hmac(ke, byteArrayOf('U'.code.toByte()) + be(s) + be(0))
            return String(ByteArray(ct.size) { (ct[it].toInt() xor k[it].toInt()).toByte() })
        }
        /** Answers the next n requests as LANcap does. */
        fun serve(all: ByteArray, n: Int, build: Int = 101) = repeat(n) {
            val f = up().split('|'); val at = f[2].toInt(); val len = f[3].toInt()
            assertEquals("Otab|$build", f[0] + "|" + f[1])
            send("K$build|$at|".toByteArray() + all.copyOfRange(at, minOf(all.size, at + len)))
        }
    }
    private fun accept(): Peer {
        val s = server.accept(); val nl = ByteArray(8) { it.toByte() }
        s.getOutputStream().write("HELLO|LANcap|${toHex(nl)}\n".toByteArray())
        val np = fromHex(VideoLink.readLine(s.getInputStream(), 64)!!.split('|')[1])!!
        s.getOutputStream().write("OK|${toHex(hmac(key, "VL|".toByteArray() + np + nl), 16)}\n".toByteArray())
        return Peer(s, hmac(key, "venc|".toByteArray() + nl + np), hmac(key, "vmac|".toByteArray() + nl + np))
    }
    private fun offer(version: Long, hash: String = sha, size: Int = data.size) {
        up.line("OTA|H|p4|1|${"1".repeat(32)}")
        up.line("OTA|H|tab|1|${hash.take(32)}"); up.line("OTA|H|tab|2|${hash.drop(32)}"); up.line("OTA|S|tab|$version|$size|2026-12-13 10:00")
        up.line("OTA|S|p4|7|7|x")                      // not ours
    }
    private fun get(): Peer { up.download("127.0.0.1", server.localPort, TEST_KEY); return accept() }
    private fun done() { waitFor { !up.busy() } }

    @Test fun offersAreChecked() {
        val a = sha.take(32); val b = sha.drop(32)
        assertNotNull(AppUpdate.parseOffer("5", "10", "x", a, b))
        assertNull(AppUpdate.parseOffer("0", "0", "-", "", "")); assertNull(AppUpdate.parseOffer("-5", "10", "x", a, b))
        assertNull(AppUpdate.parseOffer("5", "0", "x", a, b)); assertNull(AppUpdate.parseOffer("5", "99999999999", "x", a, b))
        assertNull(AppUpdate.parseOffer("99999999999", "5", "x", a, b)); assertNull(AppUpdate.parseOffer("5", "10", "x", a, ""))
        assertNull(AppUpdate.parseOffer("5", "10", "x", a, b.drop(1) + "/"))
    }
    @Test fun sameOrOlderIsNotOffered() {
        assertFalse(up.told)
        offer(100); assertTrue(up.told); assertFalse(up.newer())
        up.download("127.0.0.1", server.localPort, TEST_KEY); assertFalse(up.busy())
        offer(99); assertFalse(up.newer())
        up.line("OTA|S|tab|0|0|-"); assertNull(up.offer); assertTrue(up.told)
    }
    @Test fun downloadBrokenOffGoesOn() {
        offer(101); assertTrue(up.newer())
        get().run { serve(data, 2); up(); up(); sock.close() }
        done()
        assertEquals(AppUpdate.State.FAILED, up.state); assertEquals("link", up.why); assertNull(up.file())
        offer(101); assertEquals(AppUpdate.State.FAILED, up.state)     // a new session tells the same again
        get().run { assertEquals("Otab|101|65536|32768", up()); send("K"); send("K101|65536|".toByteArray() + data.copyOfRange(65536, 98304)); serve(data, 1) }
        done()
        assertEquals(AppUpdate.State.READY, up.state); assertEquals(100, up.percent)
        assertArrayEquals(data, up.file()!!.readBytes())
        val again = AppUpdate(dir, 100) {}                             // the app started again: still there
        again.line("OTA|H|tab|1|${sha.take(32)}"); again.line("OTA|H|tab|2|${sha.drop(32)}"); again.line("OTA|S|tab|101|${data.size}|x")
        assertEquals(AppUpdate.State.READY, again.state)
        offer(102); assertEquals(AppUpdate.State.IDLE, up.state)       // a newer one: the old file goes
        assertEquals(0, dir.listFiles()!!.size)
    }
    @Test fun busyIsAskedAgain() {
        offer(101)
        get().run {
            serve(data, 1); up(); send("Y101|busy"); serve(data, 2)    // what follows the refused piece is let go by
            assertEquals("Otab|101|32768|32768", up()); send("K101|32768|".toByteArray() + data.copyOfRange(32768, 65536)); serve(data, 2)
        }
        done()
        assertEquals(AppUpdate.State.READY, up.state); assertArrayEquals(data, up.file()!!.readBytes())
    }
    @Test fun damagedFileIsDropped() {
        offer(101, hash = "0".repeat(64))
        get().serve(data, 4); done()
        assertEquals("hash", up.why); assertNull(up.file()); assertEquals(0, dir.listFiles()!!.size)
    }
    @Test fun wrongPiecesAndRefusal() {
        offer(101)
        get().run { up(); send("K101|5|".toByteArray() + ByteArray(32768)) }; done(); assertEquals("err", up.why)
        get().run { up(); send("K101|0|abc") }; done(); assertEquals("err", up.why)
        get().run { up(); send("K102|0|".toByteArray() + ByteArray(32768)) }; done(); assertEquals("err", up.why)
        get().run { up(); send("Y101|gone") }; done(); assertEquals("gone", up.why)
    }
    @Test fun aCallEndsIt() {
        offer(101)
        get().run { serve(data, 1); send("S8003") }; done(); assertEquals("call", up.why)
        get().run { up(); send("Y101|call") }; done(); assertEquals("call", up.why)
        val p = get(); p.up(); up.stop("call")
        assertEquals(AppUpdate.State.FAILED, up.state); assertEquals("call", up.why)
    }
    @Test fun anotherFileEndsTheOldDownload() {
        offer(101); val p = get(); p.serve(data, 1)
        offer(102); assertFalse(up.busy()); assertEquals(102L, up.offer!!.version); assertEquals(AppUpdate.State.IDLE, up.state)
    }
}
