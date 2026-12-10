package com.homepanel.tab.link

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

private object NoNet : NetworkInfo {
    override fun up() = false
    override fun localIp(): String? = null
    override fun rssi() = 0
}

private fun withChecksum(vararg body: Int): IntArray {
    var x = 0
    for (b in body) x = x xor b
    return body + (x and 0x7F)
}

class WallpadLinkTest {
    // ---- the bus through LANcap (RS|.. lines, WALLPAD_PROXY.md 7.4) ----
    private fun hex(p: IntArray) = p.joinToString("") { "%02x".format(it) }
    private fun rsLink(sent: MutableList<String>, accept: Boolean = true): WallpadLink {
        val link = WallpadLink(NoNet)
        link.rsSend = { sent += it; accept }
        link.rsMode(true); link.rsLink(true)
        link.rsLine("RS|S|up|10|2|1")
        return link
    }

    @Test fun rsStateAndPairsAreRead() {
        val link = WallpadLink(NoNet)
        link.rsLine("RS|S|up|1|0|1")   // not in this mode: ignored
        assertFalse(link.snapshot().rs)
        link.rsMode(true)
        assertTrue(link.snapshot().rs); assertFalse(link.snapshot().rsLive)
        link.rsLine("RS|S|up|1|0|1")   // no LANcap session yet: ignored
        assertEquals("", link.snapshot().rsState)
        link.rsLink(true)
        link.rsLine("RS|S|quiet|10|3|0")
        var s = link.snapshot()
        assertEquals(LinkState.CONNECTED, s.state); assertEquals("quiet", s.rsState); assertFalse(s.rsTx); assertEquals(3, s.badBytes)
        link.rsLine("RS|P|" + hex(intArrayOf(0xAE, 0x7C, 0x01, 0, 0, 0, 0, 0x53)) + "|" + hex(withChecksum(0xB0, 0x7C, 0x01, 0x01, 23, 21, 0xFF)))
        link.rsLine("RS|P|" + hex(withChecksum(0xA1, 0x32, 0x00)) + "|-")   // common door bell, no reply
        link.rsLine("RS|P|" + hex(withChecksum(0xAA, 0x6F, 0x00)) + "|" + hex(withChecksum(0xB0, 0x6F, 0x00, 0x00, 0x12, 0x34)))
        s = link.snapshot()
        assertTrue(s.zones[0].seen); assertEquals(23, s.zones[0].set)
        assertEquals(1, s.doorbells); assertEquals(2, s.lastDoorbell)
        assertEquals(1234, s.energy[0].value)
        assertEquals(5, s.packets)
        assertTrue(s.rsLive)
        link.rsLine("RS|S|down|10|3|0")   // LANcap's port is gone: the EW11 path again (none set here)
        s = link.snapshot()
        assertFalse(s.rsLive); assertEquals("down", s.rsState); assertEquals(LinkState.NOT_CONFIGURED, s.state)
        assertFalse(link.light(1, true))
        link.rsLine("RS|P|" + hex(withChecksum(0xA1, 0x32, 0x00)) + "|-")   // not read while the EW11 path is in use
        assertEquals(5, link.snapshot().packets)
        link.rsLine("RS|S|up|11|3|1")
        assertTrue(link.snapshot().rsLive); assertEquals(LinkState.CONNECTED, link.snapshot().state)
    }

    @Test fun rsBadPairsAreDropped() {
        val link = rsLink(ArrayList())
        val q = hex(intArrayOf(0xAE, 0x7C, 0x01, 0, 0, 0, 0, 0x53))
        link.rsLine("RS|P|$q|b07c0101171500")                       // reply checksum wrong
        link.rsLine("RS|P|ae7c0100000000|-")                         // query checksum wrong
        link.rsLine("RS|P|" + hex(withChecksum(0xB0, 0x41, 0x00)) + "|-")   // a reply where the query belongs
        link.rsLine("RS|P|$q|$q")                                    // a query where the reply belongs
        link.rsLine("RS|P|zz|-"); link.rsLine("RS|P"); link.rsLine("RS|X|1|2")
        val s = link.snapshot()
        assertEquals(0, s.packets); assertFalse(s.zones[0].seen)
    }

    @Test fun rsCommandGoesOutOnceAndIsConfirmedByResult() {
        val sent = ArrayList<String>()
        val link = rsLink(sent)
        assertTrue(link.light(2, true))
        assertEquals(listOf("RS|C|1|ac7a0201"), sent)   // body without the checksum
        var c = link.snapshot().command
        assertEquals(CommandState.SENDING, c.state); assertEquals(1, c.attempts)
        link.rsTick()
        assertEquals(1, sent.size)   // LANcap retries, not the pad
        // an ordinary poll pair in between does not confirm it
        link.rsLine("RS|P|" + hex(withChecksum(0xAC, 0x79, 0x00, 0x02)) + "|" + hex(withChecksum(0xB0, 0x79, 0x12, 0x00)))
        assertEquals(CommandState.SENDING, link.snapshot().command.state)
        link.rsLine("RS|R|7|ok|" + hex(withChecksum(0xB0, 0x7A, 0x02, 0x01)))   // another id: not ours
        assertEquals(CommandState.SENDING, link.snapshot().command.state)
        link.rsLine("RS|R|1|ok|" + hex(withChecksum(0xB0, 0x7A, 0x02, 0x01)))
        c = link.snapshot().command
        assertEquals(CommandState.DONE, c.state)
        assertTrue(link.heatingSet(3, 24))
        assertEquals("RS|C|2|ae7f0318000000", sent[1])
        link.rsLine("RS|R|2|fail|noreply")
        c = link.snapshot().command
        assertEquals(CommandState.FAILED, c.state); assertEquals("noreply", c.reason)
    }

    @Test fun rsEveryBuilderMakesAnApprovedLine() {
        val sent = ArrayList<String>()
        val link = rsLink(sent)
        fun done() { link.rsLine("RS|R|${sent.size}|fail|busy"); link.rsTick() }
        assertTrue(link.closeGas()); done()
        assertTrue(link.heatingPower(8, false)); done()
        assertTrue(link.light(0, false)); done()
        assertTrue(link.outletPower(4, true)); done()
        assertTrue(link.vent(6)); done()
        assertEquals(listOf("RS|C|1|ab7800", "RS|C|2|ae7d0800000000", "RS|C|3|ac7a0000", "RS|C|4|c66e04010000000000", "RS|C|5|c24f060000"), sent)
        assertFalse(link.light(0, true)); assertFalse(link.heatingSet(1, 31)); assertFalse(link.vent(7))
        assertEquals(5, sent.size)
    }

    @Test fun rsGasCloseIsRecordedOnlyWhenConfirmed() {
        val sent = ArrayList<String>()
        val link = rsLink(sent)
        assertTrue(link.closeGas())
        assertEquals(0, link.snapshot().gas.closedAt)
        link.rsLine("RS|R|1|ok|" + hex(withChecksum(0xB0, 0x78, 0x00)))
        assertTrue(link.snapshot().gas.closedAt != 0L)
    }

    @Test fun rsLinkLossFailsTheCommandAndRefusesNewOnes() {
        val sent = ArrayList<String>()
        val link = rsLink(sent)
        assertTrue(link.light(1, true))
        assertTrue(link.light(2, true))   // waits behind the first
        assertEquals(1, sent.size)
        link.rsLink(false)
        val s = link.snapshot()
        assertEquals(CommandState.FAILED, s.command.state); assertEquals("link", s.command.reason); assertTrue(s.queue.isEmpty())
        assertFalse(s.rsLive); assertEquals(LinkState.NOT_CONFIGURED, s.state)
        assertFalse(link.light(1, false))
        link.rsLine("RS|R|1|ok|" + hex(withChecksum(0xB0, 0x7A, 0x01, 0x01)))   // from the old session: ignored
        assertEquals(CommandState.FAILED, link.snapshot().command.state)
        assertEquals(1, sent.size)
    }

    @Test fun rsSendRefusedFailsAtOnce() {
        val sent = ArrayList<String>()
        val link = rsLink(sent, accept = false)
        assertTrue(link.light(1, true))
        val c = link.snapshot().command
        assertEquals(CommandState.FAILED, c.state); assertEquals("link", c.reason)
    }

    @Test fun rsQueuedCommandStartsAfterTheResult() {
        val sent = ArrayList<String>()
        val link = rsLink(sent)
        assertTrue(link.light(1, true)); assertTrue(link.outletPower(2, false))
        assertEquals(1, sent.size)
        link.rsLine("RS|R|1|ok|" + hex(withChecksum(0xB0, 0x7A, 0x01, 0x01)))
        link.rsTick()
        assertEquals(listOf("RS|C|1|ac7a0101", "RS|C|2|c66e02000000000000"), sent)
    }

    @Test fun rsModeOffGoesBackToTheEw11Path() {
        val link = rsLink(ArrayList())
        link.rsMode(false)
        val s = link.snapshot()
        assertFalse(s.rs); assertEquals(LinkState.NOT_CONFIGURED, s.state)
        link.feedAll(intArrayOf(0xAD, 0x41, 0x00, 0x6C))
        assertEquals(1, link.snapshot().packets)
    }

    @Test fun rsLancapBuilders() {
        assertEquals("RS|SUB|1", LancapLink.rsSubCommand(true)); assertEquals("RS|SUB|0", LancapLink.rsSubCommand(false))
        assertNull(LancapLink.rsCommand(0, intArrayOf(0xAB, 0x78, 0)))
        assertNull(LancapLink.rsCommand(100_000_000, intArrayOf(0xAB, 0x78, 0)))
        assertNull(LancapLink.rsCommand(1, intArrayOf(0xAB, 0x78)))
        assertTrue(LancapLink.lancapEvent("RS|S|up|1|0|1"))
        assertTrue(LancapLink.rsCommand(99_999_999, IntArray(9) { 0xC6 })!!.length < LancapLink.LINE)
    }

    private fun WallpadLink.feedAll(vararg packets: IntArray) {
        for (p in packets) for (b in p) feed(b)
        flushIdle()
    }

    @Test fun heatingReplyIsParsed() {
        val link = WallpadLink(NoNet)
        // AE 7C 01 00 00 00 00 53 is the poll from tools/test_rs485.py; then the thermostat answers.
        link.feedAll(intArrayOf(0xAE, 0x7C, 0x01, 0, 0, 0, 0, 0x53), withChecksum(0xB0, 0x7C, 0x01, 0x01, 23, 21, 0xFF))
        val z = link.snapshot().zones[0]
        assertTrue(z.seen); assertTrue(z.on); assertEquals(23, z.set); assertEquals(21, z.current)
        assertEquals(2, link.snapshot().packets)
    }

    @Test fun publicChecksumExamples() {
        val link = WallpadLink(NoNet)
        // same examples as tools/test_rs485.py
        link.feedAll(intArrayOf(0xAD, 0x41, 0x00, 0x6C), intArrayOf(0xB0, 0x41, 0x00, 0x71), intArrayOf(0xB0, 0x10, 0x01, 0x01, 0x20))
        assertEquals(3, link.snapshot().packets)
        assertEquals(0, link.snapshot().badBytes)
    }

    @Test fun garbageIsCounted() {
        val link = WallpadLink(NoNet)
        link.feedAll(intArrayOf(0x12, 0x34), intArrayOf(0xAD, 0x41, 0x00, 0x6C))
        assertEquals(2, link.snapshot().badBytes)
        assertEquals(1, link.snapshot().packets)
    }

    @Test fun gasPollMarksControllerSeen() {
        val link = WallpadLink(NoNet)
        link.feedAll(withChecksum(0xAB, 0x41, 0x00), withChecksum(0xB0, 0x41, 0x01))
        assertTrue(link.snapshot().gas.seen)
        assertEquals(0, link.snapshot().gas.closedAt)
    }

    @Test fun doorbellCountsOncePerRing() {
        val link = WallpadLink(NoNet)
        link.feedAll(withChecksum(0xA1, 0x31, 0x00), withChecksum(0xA2, 0x31, 0x00), withChecksum(0xA3, 0x32, 0x00))
        val s = link.snapshot()
        assertEquals(2, s.doorbells)          // home door once (repeated to two intercoms), common door once
        assertEquals(2, s.lastDoorbell)
        assertEquals(IntercomPhase.RINGING, s.intercom.phase)
    }

    @Test fun energyMeterBcd() {
        val link = WallpadLink(NoNet)
        link.feedAll(withChecksum(0xAA, 0x6F, 0x00), withChecksum(0xB0, 0x6F, 0x00, 0x00, 0x12, 0x34))
        val e = link.snapshot().energy[0]
        assertTrue(e.seen); assertEquals(1234, e.value)
    }

    @Test fun outletTenByteReply() {
        val link = WallpadLink(NoNet)
        link.feedAll(withChecksum(0xC6, 0x4A, 0x02, 0, 0, 0, 0, 0, 0), withChecksum(0xB0, 0x4A, 0x02, 0x01, 0x00, 0x2A, 0, 0, 0))
        val o = link.snapshot().outlets[1]
        assertTrue(o.seen); assertEquals(1, o.mode); assertEquals(42, o.watts)
    }

    @Test fun commandsNeedConnection() {
        val link = WallpadLink(NoNet)
        assertFalse(link.closeGas())
        assertFalse(link.heatingSet(1, 9))   // range
    }

    @Test fun heatingSetPacketAndConfirmation() {
        val link = WallpadLink(NoNet)
        link.testSetConnected()
        assertTrue(link.heatingSet(4, 26))
        val packet = link.testPendingPacket()
        assertNotNull(packet)
        assertEquals(withChecksum(0xAE, 0x7F, 0x04, 26, 0, 0, 0).toList(), packet!!.toList())
        // A poll reply that is not after our packet must not count.
        link.feedAll(withChecksum(0xB0, 0x7F, 0x04, 0x01, 26, 20, 0xFF))
        assertEquals(CommandState.SENDING, link.snapshot().command.state)
        link.testMarkSent()
        link.feedAll(withChecksum(0xB0, 0x7F, 0x04, 0x01, 26, 20, 0xFF))
        assertEquals(CommandState.DONE, link.snapshot().command.state)
        assertEquals(26, link.snapshot().zones[3].set)
    }

    @Test fun lateHeatingReplyWithOurValueCounts() {
        val link = WallpadLink(NoNet)
        link.testSetConnected()
        assertTrue(link.heatingSet(1, 24))
        link.testPendingPacket(); link.testMarkSent()
        // the wallpad polls something else before the thermostat's answer arrives
        link.feedAll(withChecksum(0xAE, 0x7C, 0x02, 0, 0, 0, 0), withChecksum(0xB0, 0x7F, 0x01, 0x00, 23, 22, 0xFF))
        assertEquals(CommandState.SENDING, link.snapshot().command.state)   // another value: not ours
        link.feedAll(withChecksum(0xB0, 0x7F, 0x01, 0x00, 24, 22, 0xFF))
        assertEquals(CommandState.DONE, link.snapshot().command.state)
    }

    @Test fun lateLightReplyDoesNotCount() {
        val link = WallpadLink(NoNet)
        link.testSetConnected()
        assertTrue(link.light(1, true))
        link.testPendingPacket(); link.testMarkSent()
        link.feedAll(withChecksum(0xAC, 0x79, 0x00, 0x01), withChecksum(0xB0, 0x79, 0x31, 0x07))   // an ordinary poll answer
        assertEquals(CommandState.SENDING, link.snapshot().command.state)
    }

    @Test fun queueKeepsNewestValuePerDevice() {
        val link = WallpadLink(NoNet)
        link.testSetConnected()
        assertTrue(link.heatingSet(1, 20))   // sending
        assertTrue(link.heatingSet(1, 21))   // queued
        assertTrue(link.heatingSet(1, 22))   // replaces the queued value
        assertEquals(listOf(QueuedCommand(CommandKind.HEAT_SET, 1, 22)), link.snapshot().queue)
        assertTrue(link.heatingSet(1, 20))   // back to the value being sent: queued change cancelled
        assertTrue(link.snapshot().queue.isEmpty())
    }

    @Test fun lightAllOnIsRefused() {
        val link = WallpadLink(NoNet)
        link.testSetConnected()
        assertFalse(link.light(0, true))
        assertTrue(link.light(0, false))
    }
}

class LancapTest {
    private val kenc = ByteArray(32) { it.toByte() }
    private val kmac = ByteArray(32) { (it + 100).toByte() }

    // LANcap side, written from the protocol text (lancap-events header): keystream block b = HMAC(kenc, seq b),
    // tag = HMAC(kmac, "L2P|" seq ct) cut to 16 bytes.
    private fun seal(text: String, seq: Long): String = sealBytes(text.toByteArray(), seq)
    private fun sealBytes(pt: ByteArray, seq: Long): String {
        val ct = ByteArray(pt.size)
        for (i in pt.indices) {
            val ks = LancapLink.hmac(kenc, LancapLink.be(seq) + LancapLink.be((i / 32).toLong()))
            ct[i] = (pt[i].toInt() xor ks[i % 32].toInt()).toByte()
        }
        val tag = LancapLink.hmac(kmac, "L2P|".toByteArray() + LancapLink.be(seq) + ct)
        return "E|$seq|${LancapLink.toHex(ct)}|${LancapLink.toHex(tag, 16)}"
    }

    @Test fun framesOpen() {
        val long = "ELEV|12|-1|1" + "x".repeat(40)   // more than one keystream block
        assertEquals("PING", LancapLink.openFrame(seal("PING", 1), 1, kenc, kmac))
        assertEquals(long, LancapLink.openFrame(seal(long, 2), 2, kenc, kmac))
    }

    @Test fun badSequenceOrTagIsRejected() {
        assertNull(LancapLink.openFrame(seal("PING", 2), 1, kenc, kmac))
        val f = seal("PING", 1)
        val forged = f.dropLast(1) + (if (f.last() == '0') '1' else '0')
        assertNull(LancapLink.openFrame(forged, 1, kenc, kmac))
    }

    @Test fun utf8LinesOpenButBrokenUtf8OrControlsDoNot() {
        val t = "NOTICE|T|12|0|엘리베이터 점검 안내"
        assertEquals(t, LancapLink.openFrame(seal(t, 1), 1, kenc, kmac))
        assertNull(LancapLink.openFrame(sealBytes(byteArrayOf(0x41, 0xEC.toByte(), 0x41), 1), 1, kenc, kmac))   // cut UTF-8
        assertNull(LancapLink.openFrame(sealBytes(byteArrayOf(0x41, 0xC2.toByte(), 0x85.toByte()), 1), 1, kenc, kmac))   // U+0085
        assertNull(LancapLink.openFrame(seal("A	B", 1), 1, kenc, kmac))
    }

    @Test fun commandFrameMatchesSpec() {
        val frame = LancapLink.commandFrame("CALL|D", 1, kenc, kmac)
        val parts = frame.split('|')
        assertEquals("C", parts[0]); assertEquals("1", parts[1])
        val ct = LancapLink.fromHex(parts[2])!!
        val ks = LancapLink.hmac(kenc, byteArrayOf('P'.code.toByte()) + LancapLink.be(1) + LancapLink.be(0))
        assertEquals("CALL|D", String(ByteArray(ct.size) { (ct[it].toInt() xor ks[it].toInt()).toByte() }))
        val tag = LancapLink.hmac(kmac, "P2L|".toByteArray() + LancapLink.be(1) + ct)
        assertEquals(LancapLink.toHex(tag, 16), parts[3])
    }

    @Test fun onlyEventLinesPass() {
        assertTrue(LancapLink.lancapEvent("WALLPAD|10.0.0.2"))
        assertFalse(LancapLink.lancapEvent("TAP|1|2"))
        assertFalse(LancapLink.lancapEvent("SHOT"))
    }
}
