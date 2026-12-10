package com.homepanel.tab.link

import com.homepanel.tab.link.LancapLink.Companion.be
import com.homepanel.tab.link.LancapLink.Companion.fromHex
import com.homepanel.tab.link.LancapLink.Companion.hmac
import com.homepanel.tab.link.LancapLink.Companion.toHex
import org.junit.Assert.assertEquals
import org.junit.Test
import java.io.DataOutputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket

/** VideoLink against a fake LANcap video port (lancap-events header "Video"): records, keepalive, end, bad records. */
class VideoPeerTest {
    private val key = fromHex(TEST_KEY)!!
    private class Peer(val sock: Socket, val kenc: ByteArray, val kmac: ByteArray) {
        val out = DataOutputStream(sock.getOutputStream())
        var seq = 0L
        fun record(pt: ByteArray, s: Long = ++seq) {
            val ct = ByteArray(pt.size) { i -> (pt[i].toInt() xor hmac(kenc, byteArrayOf('V'.code.toByte()) + be(s) + be((i / 32).toLong()))[i % 32].toInt()).toByte() }
            val tag = hmac(kmac, "VID|".toByteArray() + be(s) + ct).copyOf(16)
            out.writeInt(4 + ct.size + 16); out.write(be(s)); out.write(ct); out.write(tag); out.flush()
        }
    }
    private fun session(test: (Peer, VideoLink) -> Unit) {
        ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { server ->
            val v = VideoLink {}
            v.start("127.0.0.1", server.localPort, TEST_KEY)
            server.accept().use { s ->
                val nl = ByteArray(8) { it.toByte() }
                s.getOutputStream().write("HELLO|LANcap|${toHex(nl)}\n".toByteArray())
                val auth = s.getInputStream().bufferedReader().readLine().split('|')
                val np = fromHex(auth[1])!!
                s.getOutputStream().write("OK|${toHex(hmac(key, "VL|".toByteArray() + np + nl), 16)}\n".toByteArray())
                val p = Peer(s, hmac(key, "venc|".toByteArray() + nl + np), hmac(key, "vmac|".toByteArray() + nl + np))
                waitFor { v.state == VideoLink.State.LIVE }
                test(p, v)
            }
            v.stop()
        }
    }

    @Test fun stationKeepaliveAndEnd() = session { p, v ->
        p.record("S8003".toByteArray()); p.record("K".toByteArray()); p.record("Eanswered on the wallpad".toByteArray())
        waitFor { v.state == VideoLink.State.ENDED }
        assertEquals(VideoLink.State.ENDED, v.state)
        assertEquals("8003", v.station); assertEquals("answered on the wallpad", v.endReason); assertEquals(3L, v.records)
    }

    @Test fun shortPictureRecordIsSkipped() = session { p, v ->
        p.record(byteArrayOf('F'.code.toByte(), 1, 0, 0, 0, 0))   // flags + timestamp, no picture
        p.record("K".toByteArray())
        waitFor { v.records == 2L }
        assertEquals(VideoLink.State.LIVE, v.state)
    }

    @Test fun tooLongRecordFails() = session { p, v ->
        p.out.writeInt(VideoLink.MAX_RECORD + 1); p.out.flush()
        waitFor { v.state == VideoLink.State.FAILED }
        assertEquals("length", v.endReason)
    }

    @Test fun wrongSequenceFails() = session { p, v ->
        p.record("K".toByteArray(), 2)
        waitFor { v.state == VideoLink.State.FAILED }
        assertEquals("record", v.endReason)
    }

    @Test fun closedByLancapEnds() = session { p, v ->
        p.record("S8003".toByteArray())
        waitFor { v.records == 1L }
        p.sock.close()
        waitFor { !v.active() }
        assertEquals(VideoLink.State.ENDED, v.state)
    }
}
