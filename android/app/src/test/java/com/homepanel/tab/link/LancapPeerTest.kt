package com.homepanel.tab.link

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** LancapLink against a fake LANcap over real TCP (127.0.0.1): framing, robustness, commands, reconnects. */
class LancapPeerTest {
    private val fake = FakeLancap()
    private val link = LancapLink(UpNet)

    private fun connect() {
        link.begin(FakeLancap.freeUdpPort(), TEST_KEY)
        link.testPeer = "127.0.0.1" to fake.port
        assertTrue(fake.accept())
        assertTrue("connected", waitFor { link.status().connected })
    }
    private fun popAll(n: Int, ms: Long = 5000): List<String> {
        val got = ArrayList<String>()
        waitFor(ms) { while (got.size < n) { got += link.pop() ?: break }; got.size >= n }
        return got
    }
    @After fun end() { link.testPeer = null; fake.close() }

    @Test fun linesInOneWriteAndSplitAcrossFragments() {
        connect()
        fake.send("PING", "RING|1", "DOOR|ring|8003")   // three lines in one TCP write
        fake.raw(fake.seal("DOOR|talk|8003|wallpad") + fake.seal("DOOR|end|8003"), piece = 1)   // a byte at a time
        fake.raw(fake.seal("CAR|in|18:32|1234"), piece = 7)
        assertEquals(listOf("PING", "RING|1", "DOOR|ring|8003", "DOOR|talk|8003|wallpad", "DOOR|end|8003", "CAR|in|18:32|1234"), popAll(6))
        assertTrue(link.status().connected)
    }

    @Test fun unknownLinesAreSkippedAndTheLinkStays() {
        connect()
        fake.send("ST|door|idle|1|1", "NEWTHING|1", "RES|CALL|OK|D", "PING")
        assertEquals(listOf("PING"), popAll(1))
        assertEquals(3L, link.status().rejected)
        assertTrue(link.status().connected)
    }

    @Test fun burstIsNotDroppedWhenTheUiIsSlow() {
        connect()
        fake.send(*Array(150) { "ELEV|${it % 20 + 1}|0|0" })   // more than the queue holds
        Thread.sleep(500)                                       // the UI does not take any meanwhile
        val got = popAll(150)
        assertEquals(150, got.size)
        assertEquals("ELEV|1|0|0", got.first()); assertEquals("ELEV|10|0|0", got.last())
        assertEquals(0L, link.status().rejected)
    }

    @Test fun aUiThatStoodStillGetsANewSession() {
        connect()
        val s1 = link.sessions
        fake.send(*Array(70) { "ELEV|${it % 20 + 1}|0|0" })        // the queue holds 64; nobody takes any for over 5 s
        assertTrue("lost", waitFor(9000) { link.linesLost })
        link.resync()
        assertTrue(fake.accept()); assertTrue(waitFor { link.sessions == s1 + 1 && link.status().connected })
        assertFalse(link.linesLost)
        fake.send("CAPS|1|rs")
        assertEquals(listOf("CAPS|1|rs"), popAll(1))               // the old session's lines are gone, this one's first is there
    }

    @Test fun sequenceGapDropsTheLinkAndItComesBackAtOnce() {
        connect()
        val s1 = link.sessions
        fake.send("PING")
        fake.raw(fake.seal("PING", 5))   // a gap: replayed or forged
        assertTrue("dropped", waitFor { !link.status().connected })
        assertTrue(fake.accept())           // reconnects without a beacon (the quick path)
        assertTrue(waitFor { link.status().connected })
        assertEquals(s1 + 1, link.sessions)
    }

    @Test fun replayedFrameDropsTheLink() {
        connect()
        val f = fake.seal("PING")
        fake.raw(f); fake.raw(f)
        assertTrue(waitFor { !link.status().connected })
    }

    @Test fun overlongOrBrokenLineDropsTheLink() {
        connect()
        fake.raw("E|1|" + "a".repeat(300) + "\n")
        assertTrue(waitFor { !link.status().connected })
        assertTrue(fake.accept()); assertTrue(waitFor { link.status().connected })
        fake.raw("garbage\n")
        assertTrue(waitFor { !link.status().connected })
    }

    @Test fun notPrintableLineDropsTheLink() {
        connect()
        fake.send("DOOR|ring|80\u000103")
        assertTrue(waitFor { !link.status().connected })
    }

    @Test fun newLinesFromLancapPass() {
        connect()
        fake.send("CAPS|1|relay,video,hist", "STAT|3600|1|1", "CALLER|8003|10.0.0.9", "HIST|END|0")
        assertEquals(listOf("CAPS|1|relay,video,hist", "STAT|3600|1|1", "CALLER|8003|10.0.0.9", "HIST|END|0"), popAll(4))
        assertEquals(0L, link.status().rejected)
    }

    @Test fun commandsGoOutFramedInOrder() {
        connect()
        assertTrue(link.send("ANSWER|8003"))
        assertTrue(link.sendAll(listOf("OPEN", "HANGUP")))
        assertEquals("ANSWER|8003", fake.command()); assertEquals("OPEN", fake.command()); assertEquals("HANGUP", fake.command())
        assertEquals(0, fake.badCommands)
    }

    @Test fun commandsAreRefusedWithoutALinkAndNeverSentLater() {
        assertFalse(link.send("HANGUP"))
        connect()
        fake.drop()
        assertTrue(waitFor { !link.status().connected })
        assertFalse(link.send("OPEN"))
        assertTrue(fake.accept()); assertTrue(waitFor { link.status().connected })
        assertTrue(link.send("PING"))
        assertEquals("PING", fake.command())   // nothing older came first
    }

    @Test fun aLancapWithoutOurKeyIsRefused() {
        fake.honest = false
        link.begin(FakeLancap.freeUdpPort(), TEST_KEY)
        link.testPeer = "127.0.0.1" to fake.port
        assertTrue(fake.accept())
        assertTrue(waitFor { link.status().rejected >= 1 })
        assertFalse(link.status().connected)
    }

    @Test fun silentHandshakeTimesOut() {
        link.begin(FakeLancap.freeUdpPort(), TEST_KEY)
        // a port that accepts but never says HELLO
        java.net.ServerSocket(0, 1, java.net.InetAddress.getByName("127.0.0.1")).use { mute ->
            link.testPeer = "127.0.0.1" to mute.localPort
            val s = mute.accept()
            assertTrue(waitFor(LancapLink.STEP_MS + 3000) { link.status().rejected >= 1 })
            assertFalse(link.status().connected)
            s.close()
        }
    }
}
