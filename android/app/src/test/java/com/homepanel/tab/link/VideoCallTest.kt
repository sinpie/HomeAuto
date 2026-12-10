package com.homepanel.tab.link

import com.homepanel.tab.core.CallEntry
import com.homepanel.tab.core.CallFormat
import com.homepanel.tab.link.LancapLink.Companion.fromHex
import com.homepanel.tab.link.LancapLink.Companion.hmac
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class VideoCallTest {
    // Test key of LANcap/ebyte/tests/fake_viewer.py (never the real PANEL_KEY); nonces fixed for the vector.
    private val key = fromHex("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff")!!
    private val nl = fromHex("0102030405060708")!!
    private val np = fromHex("1112131415161718")!!
    private val kenc = hmac(key, "venc|".toByteArray() + nl + np)
    private val kmac = hmac(key, "vmac|".toByteArray() + nl + np)
    // seq 1, plaintext "S9003" + 40 x "x" (two keystream blocks), made with the algorithm of fake_viewer.py
    private val body = fromHex("0000000151ca8c13fbc5086fdcf14b5773d8e828339ce88330335f886cf01da5cfa8eaaa77c48c9127936d62c3a0cbd3d252be89fe02f1d97400ca4c6e9211e462")!!

    @Test fun recordOpensLikeTheReferenceViewer() {
        val pt = VideoLink.openRecord(body, 1, kenc, kmac)
        assertArrayEquals(("S9003" + "x".repeat(40)).toByteArray(), pt)
    }
    @Test fun voiceRecordUpIsSealedLikeTheReferenceViewer() {
        // seq 3, plaintext "A" + bytes 0..39 (two keystream blocks), made with fake_viewer.py's send_up algorithm
        val want = fromHex("0000003d00000003cde6c6e6c34531b3cf225ebe5d98520a4d31075e8003c23fabe90a7ec8fa8050b108c19a8356213afd5b6416b3f4755fd4190bbde785506c36")!!
        val pt = byteArrayOf('A'.code.toByte()) + ByteArray(40) { it.toByte() }
        assertArrayEquals(want, VideoLink.sealUp(pt, 3, kenc, kmac))
    }
    @Test fun g723FrameSizes() {
        assertEquals(24, NativeCodecs.g723FrameBytes(0x00)); assertEquals(20, NativeCodecs.g723FrameBytes(0x01))
        assertEquals(4, NativeCodecs.g723FrameBytes(0x02)); assertEquals(1, NativeCodecs.g723FrameBytes(0x7F))
    }
    @Test fun recordWithWrongSeqOrTagIsRefused() {
        assertNull(VideoLink.openRecord(body, 2, kenc, kmac))
        val bad = body.copyOf(); bad[bad.size - 1] = (bad[bad.size - 1].toInt() xor 1).toByte()
        assertNull(VideoLink.openRecord(bad, 1, kenc, kmac))
        val flipped = body.copyOf(); flipped[6] = (flipped[6].toInt() xor 1).toByte()
        assertNull(VideoLink.openRecord(flipped, 1, kenc, kmac))
        assertNull(VideoLink.openRecord(body.copyOf(20), 1, kenc, kmac))
    }
    @Test fun h263PictureSize() {
        // first bytes of a CIF picture (ffmpeg's H.263 encoder): PSC, TR, PTYPE source format 3
        assertEquals(352 to 288, VideoLink.h263Size(fromHex("000080020c042692")!!))
        assertEquals(176 to 144, VideoLink.h263Size(fromHex("0000800208")!!))
        assertNull(VideoLink.h263Size(fromHex("000084020c")!!))   // not a picture start code
        assertNull(VideoLink.h263Size(fromHex("000080021c")!!))   // format 7: extended PTYPE
    }
    @Test fun yuvGreyAndColour() {
        val out = IntArray(4)
        VideoLink.yuvToArgb(ByteArray(4) { 235.toByte() }, 2, byteArrayOf(128.toByte()), byteArrayOf(128.toByte()), 1, 1, 2, 2, out)
        assertTrue(out.all { (it ushr 24) == 0xFF && ((it shr 16) and 0xFF) >= 253 && ((it shr 8) and 0xFF) >= 253 && (it and 0xFF) >= 253 })
        VideoLink.yuvToArgb(ByteArray(4) { 81 }, 2, byteArrayOf(90), byteArrayOf(240.toByte()), 1, 1, 2, 2, out)   // BT.601 red
        val r = (out[0] shr 16) and 0xFF; val g = (out[0] shr 8) and 0xFF; val b = out[0] and 0xFF
        assertTrue("red $r $g $b", r > 240 && g < 10 && b < 10)
    }
    @Test fun lancapAcceptsDoorAndCarLines() {
        assertTrue(LancapLink.lancapEvent("DOOR|ring|9003"))
        assertTrue(LancapLink.lancapEvent("CAR|in|18:32|1234"))
        assertTrue(LancapLink.lancapEvent("RES|ANSWER|FAIL|off"))
        assertTrue(LancapLink.lancapEvent("RES|OPEN|SENT"))
        assertTrue(!LancapLink.lancapEvent("RES|OTHER|x"))
    }
    @Test fun intercomCommands() {
        assertEquals("ANSWER|9003", LancapLink.answerCommand("9003"))
        assertNull(LancapLink.answerCommand(""))
        assertNull(LancapLink.answerCommand("9003|OPEN"))   // no second field smuggled into the line
        assertEquals("OPEN", LancapLink.OPEN_COMMAND); assertEquals("HANGUP", LancapLink.HANGUP_COMMAND)
    }
    @Test fun callHistoryLinesRoundTrip() {
        val v = CallEntry(false, 1765100000000, 1, "9003", "talk", "v1765100000000.jpg")
        val c = CallEntry(true, 1765100100000, time = "18:32", plate = "1234", kind = "in")
        assertEquals(v, CallFormat.parse(CallFormat.line(v)))
        assertEquals(c, CallFormat.parse(CallFormat.line(c)))
        assertNull(CallFormat.parse("V\tx\t1\t\t\t"))
        assertNull(CallFormat.parse("V\t1\t9\t\t\t"))   // no such door
        assertNull(CallFormat.parse("garbage"))
        val m = v.copy(outcome = "open@other")
        assertEquals(m, CallFormat.parse(CallFormat.line(m)))
    }
    @Test fun clipsRoundTripAndOldLinesStillRead() {
        val v = CallEntry(false, 1765100000000, 3, "8004", "miss", "v1765100000000.jpg", clip = "c1765100000000.mp4")
        assertEquals(v, CallFormat.parse(CallFormat.line(v)))
        assertEquals("", CallFormat.parse("V\t1765100000000\t3\t8004\topen\tv1765100000000.jpg")?.clip)   // before clips
        val withCaller = v.copy(caller = "10.0.0.9")
        assertEquals(withCaller, CallFormat.parse(CallFormat.line(withCaller)))
        assertEquals("", CallFormat.parse(CallFormat.line(v.copy(caller = ""))).let { it?.caller })
    }
    @Test fun oldestClipsGoFirstOverTheLimit() {
        val sizes = mapOf("c300.mp4" to 400L, "c100.mp4" to 400L, "c200.mp4" to 400L)
        assertEquals(listOf("c100.mp4"), com.homepanel.tab.core.CallLog.clipsOver(sizes, 1000))
        assertEquals(listOf("c100.mp4", "c200.mp4"), com.homepanel.tab.core.CallLog.clipsOver(sizes, 500))
        assertEquals(emptyList<String>(), com.homepanel.tab.core.CallLog.clipsOver(sizes, 1200))
    }
    @Test fun voicesAreAddedAndClipped() {
        val mix = ShortArray(6)
        assertEquals(3, CallRecorder.mixInto(mix, 1, shortArrayOf(100, 30000, -30000), 2))
        assertEquals(5, CallRecorder.mixInto(mix, 2, shortArrayOf(10000, -10000, 7), 3))
        assertEquals(listOf<Short>(0, 100, 32767, -10000, 7, 0), mix.toList())
        assertEquals(8, CallRecorder.mixInto(mix, 5, shortArrayOf(1, 2, 3), 3))   // past the end: dropped
        assertEquals(1.toShort(), mix[5])
    }
    @Test fun answeredKeepsAnOpenedDoor() {
        assertEquals("talk@here", CallFormat.answered("", "talk", "@here"))
        assertEquals("open", CallFormat.answered("talk@here", "open", ""))
        assertEquals("open@here", CallFormat.answered("open@here", "talk", ""))   // the door was opened: that stays
        assertEquals("open@other", CallFormat.answered("open", "open", "@other"))
        assertEquals("talk", CallFormat.answered("miss", "talk", ""))
    }
}
