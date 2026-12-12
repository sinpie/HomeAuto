package com.homepanel.tab.link

import com.homepanel.tab.core.CallLog
import com.homepanel.tab.core.Config
import com.homepanel.tab.core.PanelController
import com.homepanel.tab.core.PanelController.Talk
import com.homepanel.tab.core.PanelHost
import com.homepanel.tab.core.SkyCache
import com.homepanel.tab.weather.Weather
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/** The lobby call flow of the controller, driven by a fake LANcap over TCP: ring, answer, open, hang up, link drops. */
class CallFlowTest {
    private val fake = FakeLancap()
    private val link = LancapLink(UpNet)
    private val host = object : PanelHost {
        override fun setBrightness(percent: Int) {}
        override fun bridgeOut(line: String) {}
        override fun ringtone(on: Boolean) {}
        override fun joinSetupWifi(ssid: String, psk: String) {}
        override fun leaveSetupWifi() {}
        override fun lowLatency(on: Boolean) {}
        override fun scanWifi() {}
    }
    private val config = Config(MemPrefs()).apply { lancapKey = TEST_KEY }
    private val c = PanelController(WallpadLink(UpNet), link, Weather(UpNet, config), SkyCache(), config, host, CallLog(null), VideoLink {})

    private fun until(ms: Long = 5000, cond: () -> Boolean) = assertTrue(waitFor(ms, { c.tick() }, cond))

    @Before fun connect() {
        c.videoHost = "127.0.0.1:${fake.videoPort()}"   // handshake only: the voice is not tested here
        link.begin(FakeLancap.freeUdpPort(), TEST_KEY)
        link.testPeer = "127.0.0.1" to fake.port
        assertTrue(fake.accept())
        fake.send("PING", "WALLPAD|10.0.0.2")
        until { c.lancapLive && link.status().connected }
    }
    @After fun end() { link.testPeer = null; fake.close() }

    /** The next command the pad sends, ticking the controller meanwhile (commands go out from tick()). */
    private fun sent(ms: Long = 5000): String? { waitFor(ms, { c.tick() }) { fake.commands.isNotEmpty() }; return fake.commands.poll() }
    private fun ring(station: String = "8003", index: Int = 1) {
        fake.send("RING|$index", "DOOR|ring|$station")
        until { c.activeRing == index && c.ringStation == station }
    }
    private fun answer(station: String = "8003") {
        c.answerCall()
        assertEquals(Talk.ANSWERING, c.talk)
        assertEquals("ANSWER|$station", sent())
        fake.send("RES|ANSWER|OK")
        until { c.talk == Talk.TALKING }
    }

    @Test fun ringThenStationMakesOneEntry() {
        ring()
        assertEquals(1, c.callEntries().size)
        assertEquals("8003", c.callEntries()[0].station); assertEquals(1, c.callEntries()[0].door)
    }

    @Test fun aCallClosedHereDoesNotRingAgainOnANewLink() {
        fake.send("RING|1", "DOOR|ring|8003|1797000000")
        until { c.activeRing == 1 && c.ringStation == "8003" }
        c.dismissRing()
        fake.send("RING|2"); until { c.activeRing == 2 }; c.dismissRing()
        val n = c.callEntries().size
        fake.send("DOOR|ring|8003|1797000000", "STAT|1|1|1")        // LANcap repeats the call on every connect
        until { c.lancapStat == "1|1|1" }
        assertEquals(-1, c.activeRing); assertEquals(n, c.callEntries().size)
        fake.send("DOOR|ring|8003|1797000099")                       // another call
        until { c.activeRing >= 0 }
        assertEquals(n + 1, c.callEntries().size)
    }

    @Test fun twoSettingsChangedOfflineAreBothSent() {
        fake.drop(); until { !c.lancapStatus.connected }
        c.setEnergyGoal(0, 300); c.pickLocation(37.5, 127.0)
        assertTrue(fake.accept())
        val got = listOf(sent(), sent())
        assertTrue(got.toString(), got.any { it!!.startsWith("SET|egoal|300|") } && got.any { it!!.startsWith("SET|loc|37.5") })
    }

    @Test fun aHomeDoorBellIsNotTheLobbyCallOfTheSameMinute() {
        c.addRing(0); c.dismissRing()
        fake.send("HIST|V|${System.currentTimeMillis() / 1000}|8003|miss|-|-|1f", "HIST|END|1")
        until { c.callEntries().size == 2 }
        assertEquals(setOf(0, 1), c.callEntries().map { it.door }.toSet())
    }

    @Test fun answerOpenHangUp() {
        ring(); answer()
        assertTrue(c.canOpenDoor())
        c.openDoor()
        assertEquals("OPEN", sent())
        fake.send("RES|OPEN|SENT")
        until { c.hangupAt != 0L }
        assertEquals("open@here", c.callEntries()[0].outcome)
        c.hangUp()
        assertEquals("HANGUP", sent())
        assertEquals(-1, c.activeRing)
        fake.send("DOOR|end|8003")   // comes up to ~1.5 s after HANGUP: the outcome stays
        repeat(20) { c.tick(); Thread.sleep(20) }
        assertEquals("open@here", c.callEntries()[0].outcome)
    }

    @Test fun answeredOnTheWallpadClosesThePopup() {
        ring()
        fake.send("DOOR|talk|8003|wallpad")
        until { c.activeRing == -1 }
        assertEquals("talk", c.callEntries()[0].outcome)
    }

    @Test fun unansweredCallIsMarkedMissed() {
        ring()
        fake.send("DOOR|end|8003")
        until { c.activeRing == -1 }
        assertEquals("miss", c.callEntries()[0].outcome)
    }

    @Test fun idleClosesALeftoverCall() {
        ring(); answer()
        fake.send("DOOR|idle")   // LANcap restarted: it has no call
        until { c.talk == Talk.NONE && c.activeRing == -1 }
        ring("8004", 2)
        fake.send("DOOR|idle")
        until { c.activeRing == -1 }
        assertEquals(2, c.callEntries().size)
    }

    @Test fun lostAnswerEndsTalk() {
        ring()
        c.answerCall(); assertEquals("ANSWER|8003", sent())
        fake.send("RES|ANSWER|LOST|wallpad")
        until { c.talk == Talk.NONE }
        assertTrue(c.talkError.isNotEmpty())
    }

    @Test fun stationWithoutIndexOrNumberStillRings() {
        fake.send("DOOR|ring|8105")            // no RING index (e.g. B1 lobby)
        until { c.activeRing == 3 && c.ringStation == "8105" }
        fake.send("DOOR|end|8105")
        until { c.activeRing == -1 }
        fake.send("DOOR|ring|?")               // LANcap could not read the number
        until { c.activeRing == 3 && c.ringStation == "?" }
        c.answerCall()
        assertEquals(Talk.NONE, c.talk)
        assertTrue(c.talkError.isNotEmpty())
        assertNull(fake.command(300))          // nothing sent
    }

    @Test fun homeBellDuringATalkIsOnlyWrittenDown() {
        ring(); answer()
        c.serialLine("RING|0")                 // the home door on the bus (debug equivalent)
        assertEquals(1, c.activeRing); assertEquals(Talk.TALKING, c.talk)
        assertEquals(2, c.callEntries().size); assertEquals(0, c.callEntries()[0].door)
    }

    @Test fun homeBellJustBeforeALobbyCallKeepsItsOwnEntry() {
        c.serialLine("RING|0")
        fake.send("DOOR|ring|8105")            // no RING index: not the station of the home-door bell
        until { c.ringStation == "8105" }
        assertEquals(2, c.callEntries().size)
        assertEquals("", c.callEntries()[1].station)
    }

    @Test fun linkDropDuringTalkKeepsTheCallWhenLancapConfirmsAgain() {
        ring(); answer()
        fake.drop()
        assertTrue(fake.accept())
        fake.send("PING", "RES|ANSWER|OK")     // LANcap kept the call for this panel
        until { link.sessions == 2L }
        Thread.sleep(PanelController.REJOIN_WAIT_MS + 500)
        repeat(5) { c.tick(); Thread.sleep(20) }
        assertEquals(Talk.TALKING, c.talk); assertEquals(1, c.activeRing)
    }

    @Test fun linkDropDuringTalkWithoutConfirmationEndsTheCall() {
        ring(); answer()
        fake.drop()
        assertTrue(fake.accept())
        fake.send("PING")                       // a restarted LANcap: the call is gone
        until(PanelController.REJOIN_WAIT_MS + 3000) { c.activeRing == -1 }
        assertEquals(Talk.NONE, c.talk)
    }

    @Test fun answerWaitsForTheVideoLinkAndGivesUpWithoutIt() {
        c.videoHost = "127.0.0.1:1"            // no video port
        ring()
        c.answerCall()
        assertEquals(Talk.ANSWERING, c.talk)
        until(PanelController.ANSWER_VIDEO_MS + 2000) { c.talk == Talk.NONE }
        assertTrue(c.talkError.isNotEmpty())
        assertNull(fake.command(300))           // ANSWER never went out (LANcap would say novideo)
        c.hangUp()
        assertNull(fake.command(300))           // and no HANGUP for a call never asked for
    }

    @Test fun capsWithoutRelayHidesAnswer() {
        fake.send("CAPS|1|video,stat")
        until { c.lancapCaps != null }
        ring()
        assertTrue(!c.canAnswer())
        c.answerCall()
        assertEquals(Talk.NONE, c.talk); assertNull(fake.command(300))
    }

    @Test fun anyStationAnswersButOnlyLobbyDoorsOpen() {
        fake.send("DOOR|ring|9100")             // e.g. the guard room: no RING number
        until { c.ringStation == "9100" }
        assertTrue(c.canAnswer())
        answer("9100")
        assertTrue(!c.canOpenDoor())
        c.openDoor(); assertNull(fake.command(300))
    }

    @Test fun callerAddressIsWrittenToTheEntry() {
        fake.send("RING|1", "DOOR|ring|8003", "CALLER|8003|10.0.0.9")
        until { c.callEntries().firstOrNull()?.caller == "10.0.0.9" }
        fake.send("CALLER|8003|10.0.0.10")      // a repeat after a reconnect does not change it
        repeat(10) { c.tick(); Thread.sleep(20) }
        assertEquals("10.0.0.9", c.callEntries()[0].caller)
        fake.send("CALLER|8003|bad addr", "CALLER|8003|1;rm")
        repeat(10) { c.tick(); Thread.sleep(20) }
        assertEquals(1, c.callEntries().size)
    }

    @Test fun historyFillsMissedCallsAndMergesKnownOnes() {
        ring()                                   // seen here
        fake.send("DOOR|end|8003")
        until { c.activeRing == -1 }
        val here = c.callEntries()[0].at / 1000
        fake.send("CAPS|1|relay,video,hist")
        val ask = sent()
        assertTrue(ask, ask!!.startsWith("HIST|"))
        val now = System.currentTimeMillis() / 1000
        fake.send("HIST|V|${here + 2}|8003|miss|-|10.0.0.9",           // the call above: merged
                  "HIST|V|${now - 7200}|8004|talk|wallpad|10.0.0.8",    // while this panel was off
                  "HIST|C|${now - 3600}|in|1234",
                  "HIST|V|0|8003|miss|-|10.0.0.9",                      // no time: skipped
                  "HIST|V|${now - 100}|8003|miss",                      // short: skipped
                  "HIST|END|5")
        until { c.histAdded == 2 }
        Thread.sleep(200); c.tick()
        val e = c.callEntries()
        assertEquals(3, e.size)
        assertEquals("10.0.0.9", e[0].caller); assertEquals("miss", e[0].outcome)
        assertTrue(e[1].car); assertEquals("1234", e[1].plate)
        assertEquals("8004", e[2].station); assertEquals("talk", e[2].outcome); assertEquals(3, e[2].door)
        assertEquals(e.sortedByDescending { it.at }, e)
    }

    // One history (user 2026-12-11): LANcap's recordings are visits like the others; the category names the door.
    @Test fun recordingsAreVisitsWithTheirCategory() {
        val now = System.currentTimeMillis() / 1000
        fake.send("CAPS|1|relay,video,hist")
        assertTrue(sent()!!.startsWith("HIST|"))
        fake.send("HIST|V|${now - 7200}|8005|miss|-|10.0.0.7|office", "HIST|END|1")
        until { c.histAdded == 1 }
        assertEquals(4, c.callEntries()[0].door)
        fake.send("REC|S|ok|2|1|100")
        assertEquals("REC|LIST|0|10", sent())
        fake.send("REC|L|${now - 600}|42|8003|300|vaow|1f", "REC|L|${now - 7195}|10|8005|80|va|office", "REC|LEND|2|0")
        until { c.histAdded == 2 }
        Thread.sleep(200); c.tick()
        val e = c.callEntries()
        assertEquals(2, e.size)   // the office call was in the history already: not twice
        assertEquals(1, e[0].door); assertEquals("open", e[0].outcome); assertEquals("8003", e[0].station)
        assertEquals(now - 600, c.recFor(e[0])?.id); assertEquals(now - 7195, c.recFor(e[1])?.id)
        assertTrue(c.recs.recording())
        // deleting: the visit made only from the recording goes with it, the one in LANcap's history stays (user 2026-12-12)
        fake.send("REC|D|${now - 600}|ok", "REC|D|${now - 7195}|ok")
        until { c.callEntries().size == 1 }
        assertEquals("8005", c.callEntries()[0].station)
    }

    // ELEVLAST (the last move LANcap saw) and the shared energy goals (SET|egoal), WALLPAD_PROXY.md 7.6
    @Test fun lastElevatorMoveAndSharedGoals() {
        val now = System.currentTimeMillis() / 1000
        fake.send("ELEVLAST|${now - 300}|7|1", "SET|egoal|300|20|10|5|0", "SET|egoal|1|2")
        until { c.elev.floor == 7 && config.energyGoal(0) == 300 }
        assertEquals(1, c.elev.dir)
        assertTrue(kotlin.math.abs(nowMs() - c.elev.changedAt - 300_000) < 5_000)
        assertEquals(20, config.energyGoal(1)); assertEquals(5, config.energyGoal(3))   // the short line changed nothing
        fake.send("ELEVLAST|0|0|0")
        Thread.sleep(200); c.tick()
        assertEquals(7, c.elev.floor)
        c.setEnergyGoal(0, 250)
        assertEquals("SET|egoal|250|20|10|5|0", sent())
    }

    // The example lines LANcap sent (2026-12-10, test addresses); times moved to the past (the examples were ahead of the clock).
    @Test fun lancapExampleLines() {
        val b = System.currentTimeMillis() / 1000 - 4000
        fake.send("CAPS|1|relay,video,hist,stat,door2,anycall")
        assertEquals("HIST|0", sent())          // no entries here yet: everything
        fake.send("STAT|86400|1|1", "STAT|120|0|-")
        fake.send("HIST|V|${b}|8003|miss|-|10.99.0.8",
                  "HIST|V|${b + 600}|8004|open|panel|10.99.0.9",
                  "HIST|V|${b + 1200}|8003|talk|wallpad|10.99.0.8",
                  "HIST|V|0|8003|miss|-|-",
                  "HIST|C|${b + 1900}|in|1234",
                  "HIST|END|5")
        until { c.histAdded == 4 && c.lancapStat == "120|0|-" }
        val e = c.callEntries()
        assertEquals(listOf(b + 1900, b + 1200, b + 600, b).map { it * 1000 }, e.map { it.at })
        assertTrue(e[0].car)
        assertEquals("talk", e[1].outcome); assertEquals("10.99.0.8", e[1].caller)
        assertEquals("open@other", e[2].outcome); assertEquals("8004", e[2].station)
        assertEquals("miss", e[3].outcome)
        fake.send("DOOR|ring|?", "CALLER|?|10.99.0.9")
        until { c.ringStation == "?" && c.callEntries()[0].caller == "10.99.0.9" }
        assertTrue(!c.canAnswer())
        fake.send("DOOR|end|?")
        until { c.activeRing == -1 }
        fake.send("DOOR|ring|8003", "CALLER|8003|-")   // address not known
        until { c.ringStation == "8003" }
        repeat(5) { c.tick(); Thread.sleep(20) }
        assertEquals("", c.callEntries()[0].caller)
    }

    @Test fun energyRequestsAndLines() {
        fake.send("CAPS|1|elog,eday,energy")
        val asked = listOf(sent(), sent(), sent())
        val c0 = java.util.Calendar.getInstance()
        val ym = "${c0.get(java.util.Calendar.YEAR)}|${"%02d".format(c0.get(java.util.Calendar.MONTH) + 1)}"
        assertEquals(listOf("ELOG|0", "EDAY|0", "ENERGY|$ym"), asked)
        assertNull(fake.command(300))                          // one ENERGY at a time
        val now = System.currentTimeMillis() / 1000
        val ymd = c0.get(java.util.Calendar.YEAR) * 10000 + (c0.get(java.util.Calendar.MONTH) + 1) * 100 + c0.get(java.util.Calendar.DAY_OF_MONTH)
        fake.send("ELOG|S|${now - 600}|65939.4|91.4|2199.1|1483.1|13.67", "ELOG|S|${now}|65939.6|91.4|2199.1|1483.1|13.67", "ELOG|END|2",
                  "EDAY|S|$ymd|65930.0|91.0|2199.0|1483.0|13.6", "EDAY|END|1",
                  "ENERGY|${ym.replace("|", "")}|E|531.1|65223.5|kWh", "ENERGY|190001|G|3.1|87.7|m3",   // another month: ignored
                  "ENERGY|${ym.replace("|", "")}|END|1")
        until { c.elogState == "ok" && c.elog.samples.size == 2 && c.elog.days.size == 1 }
        assertTrue(sent()!!.startsWith("ENERGY|"))             // then last month
        assertEquals(531.1, c.elog.monthUse[ym.replace("|", "").toInt()]!![0], 0.0)
        assertTrue(c.elog.monthUse[190001] == null)
        fake.send("ELOG|S|${now + 1}|65939.7|91.4|2199.1|1483.1|13.67")   // pushed live
        until { c.elog.samples.size == 3 }
    }

    @Test fun busyMonthIsAskedOnceMoreThenSkipped() {
        fake.send("CAPS|1|energy")
        val first = sent()!!
        assertTrue(first.startsWith("ENERGY|"))
        val ym = first.substring(7).replace("|", "")
        fake.send("ENERGY|$ym|FAIL|busy")
        assertNull(fake.command(2000))                         // not at once
        assertEquals(first, sent(12000))                       // once more after 10 s
        fake.send("ENERGY|$ym|FAIL|busy")
        val next = sent()!!                                    // not a third time: last month
        assertTrue(next.startsWith("ENERGY|") && next != first)
    }

    @Test fun missingDaysAndMonthsAreAskedAgainLater() {
        fake.send("CAPS|1|eday,energy")
        assertEquals("EDAY|0", sent())
        val cal = java.util.Calendar.getInstance()
        fun ym() = cal.get(java.util.Calendar.YEAR) * 100 + cal.get(java.util.Calendar.MONTH) + 1
        val thisYm = ym()
        assertEquals("ENERGY|${thisYm / 100}|${"%02d".format(thisYm % 100)}", sent())
        fake.send("ENERGY|$thisYm|E|10.0|110.0|kWh", "ENERGY|$thisYm|END|1")
        val last = sent()!!
        fake.send("${last.replace("|", "").replace("ENERGY", "ENERGY|")}|FAIL|server")   // last month: not read
        val y = java.util.Calendar.getInstance().apply { add(java.util.Calendar.DAY_OF_MONTH, -1) }
        val yesterday = y.get(java.util.Calendar.YEAR) * 10000 + (y.get(java.util.Calendar.MONTH) + 1) * 100 + y.get(java.util.Calendar.DAY_OF_MONTH)
        fake.send("EDAY|S|$yesterday|100.0|-|-|-|-", "EDAY|END|1")
        until { c.elog.days.size == 1 }
        assertNull(fake.command(500))                          // nothing more by itself
        c.energyRefreshDue()                                   // 30 min later
        assertEquals("EDAY|$yesterday", sent())                // today's start is not here yet
        assertEquals(last, sent())                             // the month that failed; this month is known
        assertNull(fake.command(500))
    }

    @Test fun statIsKept() {
        fake.send("STAT|3600|1|-")
        until { c.lancapStat == "3600|1|-" }
    }

    @Test fun noAnswerReplySendsHangup() {
        ring()
        c.answerCall(); assertEquals("ANSWER|8003", sent())
        until(PanelController.ANSWER_WAIT_MS + 3000) { c.talk == Talk.NONE }
        assertEquals("HANGUP", sent())   // a late OK must not leave the caller with nobody
    }
}
