package com.homepanel.tab.link

import com.homepanel.tab.link.LancapLink.Companion.be
import com.homepanel.tab.link.LancapLink.Companion.fromHex
import com.homepanel.tab.link.LancapLink.Companion.hmac
import com.homepanel.tab.link.LancapLink.Companion.toHex
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.DataInputStream
import java.io.DataOutputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.ConcurrentLinkedQueue

/** RecPlayer against a fake LANcap video port playing recordings (WALLPAD_PROXY.md 7.5): P/T/X up, R/F/Z down. */
class RecPlayerTest {
    private val key = fromHex(TEST_KEY)!!
    private class Peer(val sock: Socket, val kenc: ByteArray, val kmac: ByteArray) {
        val out = DataOutputStream(sock.getOutputStream())
        val input = DataInputStream(sock.getInputStream())
        var seq = 0L; var upSeq = 0L
        fun record(pt: ByteArray) {
            val s = ++seq
            val ct = ByteArray(pt.size) { i -> (pt[i].toInt() xor hmac(kenc, byteArrayOf('V'.code.toByte()) + be(s) + be((i / 32).toLong()))[i % 32].toInt()).toByte() }
            val tag = hmac(kmac, "VID|".toByteArray() + be(s) + ct).copyOf(16)
            out.writeInt(4 + ct.size + 16); out.write(be(s)); out.write(ct); out.write(tag); out.flush()
        }
        fun record(s: String) = record(s.toByteArray())
        /** The next record from the panel, opened as lancap-events does ("U" keystream, "VUP|" tag, seq 1, 2..). */
        fun up(): String {
            val len = input.readInt()
            val s = input.readInt().toLong()
            val ct = ByteArray(len - 4 - 16).also { input.readFully(it) }
            val tag = ByteArray(16).also { input.readFully(it) }
            assertEquals(++upSeq, s)
            assertArrayEquals(hmac(kmac, "VUP|".toByteArray() + be(s) + ct).copyOf(16), tag)
            return String(ByteArray(ct.size) { i -> (ct[i].toInt() xor hmac(kenc, byteArrayOf('U'.code.toByte()) + be(s) + be((i / 32).toLong()))[i % 32].toInt()).toByte() })
        }
    }
    private val thumbs = ConcurrentLinkedQueue<String>()
    private fun session(test: (Peer, RecPlayer) -> Unit) {
        ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { server ->
            val r = RecPlayer({}) { id, b, why -> thumbs.add("$id|${b != null}|$why") }
            r.open("127.0.0.1", server.localPort, TEST_KEY)
            server.accept().use { s ->
                val nl = ByteArray(8) { it.toByte() }
                s.getOutputStream().write("HELLO|LANcap|${toHex(nl)}\n".toByteArray())
                val line = StringBuilder()
                while (true) { val ch = s.getInputStream().read(); if (ch == '\n'.code) break; line.append(ch.toChar()) }
                val np = fromHex(line.split('|')[1])!!
                s.getOutputStream().write("OK|${toHex(hmac(key, "VL|".toByteArray() + np + nl), 16)}\n".toByteArray())
                val p = Peer(s, hmac(key, "venc|".toByteArray() + nl + np), hmac(key, "vmac|".toByteArray() + nl + np))
                waitFor { r.ready() }
                test(p, r)
            }
            r.close()
        }
    }
    private fun picture(intra: Boolean, ms: Long) = byteArrayOf('F'.code.toByte(), if (intra) 1 else 0) + be(ms * 90) + ByteArray(8)

    @Test fun playSeekAndStop() = session { p, r ->
        r.play(42, 5)
        assertEquals("P42|5", p.up())
        assertTrue(r.busy())
        p.record("R42|60|8003|4")
        waitFor { r.playing == 42L }
        assertEquals(60, r.lengthS); assertEquals(4000L, r.positionMs()); assertEquals(0L, r.asked)
        p.record(picture(true, 6000))   // the picture's time is the position (no decoder here: only the time counts)
        waitFor { r.positionMs() == 6000L }
        r.play(42, 30)                  // again while playing: LANcap ends it (Zstop) and starts from there
        assertEquals("P42|30", p.up())
        p.record("Zstop"); p.record("R42|60|8003|28")
        waitFor { r.playing == 42L && r.positionMs() == 28000L }
        r.stop()
        assertEquals("X", p.up())
        p.record("Zstop")
        waitFor { r.playing == 0L }
        assertEquals("stop", r.ended); assertEquals(42L, r.endedId); assertFalse(r.busy())
    }

    @Test fun thumbnailsInOrderAndRefusals() = session { p, r ->
        r.thumb(7); r.thumb(8)
        assertEquals("T7", p.up()); assertEquals("T8", p.up())
        p.record("R7|10|-|0"); p.record(picture(true, 0)); p.record("Zthumb")   // no decoder in a unit test: no picture
        p.record("Zgone")
        waitFor { thumbs.size == 2 }
        assertEquals(listOf("7|false|thumb", "8|false|gone"), thumbs.toList())
        r.play(9, 0)
        assertEquals("P9|0", p.up())
        p.record("Zbusy")               // still recording: a reply without R
        waitFor { r.endedId == 9L }
        assertEquals("busy", r.ended); assertEquals(0L, r.playing); assertFalse(r.busy())
    }

    // The complex's CCTV on the same link (7.7): C<ch> up, J<ch>|<JPEG> (up to 128 kB) and Q<ch>|<why> down
    @Test fun cctvPicturesAndEnd() = session { p, r ->
        r.cctv(2)
        assertEquals("C2", p.up())
        assertTrue(r.busy())                       // no thumbnails while watching
        p.record("J2|".toByteArray() + ByteArray(128 * 1024))   // the largest picture: the link stays (no decoder here: a bad picture)
        p.record("J1|".toByteArray() + ByteArray(10))            // a channel not asked for: ignored
        waitFor { r.cctvBad == 1L }
        assertTrue(r.ready())
        r.cctv(3)
        assertEquals("C3", p.up())
        p.record("Q2|stop")                        // the end of the channel left: not this one
        p.record("Q3|gone")
        waitFor { r.cctvAsked == 0 }
        assertEquals("gone", r.cctvEnded); assertFalse(r.busy())
        r.cctv(0)                                  // nothing asked: no C0
        r.cctv(4); assertEquals("C4", p.up())
        r.cctv(0); assertEquals("C0", p.up())
        assertEquals(0, r.cctvAsked)
    }

    @Test fun lateStopOfAnEarlierViewingIsIgnored() = session { p, r ->
        r.cctv(2); assertEquals("C2", p.up())
        r.cctv(0); assertEquals("C0", p.up())
        r.cctv(2); assertEquals("C2", p.up())
        p.record("Q2|stop"); p.record("J2|x")      // the C0's answer comes after the second C2
        waitFor { r.cctvBad == 1L }
        assertEquals(2, r.cctvAsked); assertEquals("", r.cctvEnded)
    }

    @Test fun brokenLinkKeepsThePosition() = session { p, r ->
        r.play(5, 0); assertEquals("P5|0", p.up())
        p.record("R5|60|8003|20")
        waitFor { r.playing == 5L }
        p.sock.close()
        waitFor { !r.isOpen() }
        assertEquals(5L, r.endedId); assertEquals("link", r.ended)
        assertTrue(r.positionMs() in 20000L..25000L)
    }

    @Test fun lobbyCallClosesTheLink() = session { p, r ->
        r.play(5, 0)
        assertEquals("P5|0", p.up())
        p.record("R5|20|8003|0")
        waitFor { r.playing == 5L }
        p.record("Zcall"); p.record("S8003")
        waitFor { !r.isOpen() }
        assertEquals(RecPlayer.State.CLOSED, r.state); assertEquals("call", r.why)
        assertEquals("call", r.ended); assertEquals(5L, r.endedId)
    }
}
