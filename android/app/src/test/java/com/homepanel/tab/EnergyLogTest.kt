package com.homepanel.tab

import com.homepanel.tab.core.EnergyItems
import com.homepanel.tab.core.EnergyLines
import com.homepanel.tab.core.EnergyLog
import com.homepanel.tab.core.EnergySample
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.Calendar
import java.util.TimeZone

class EnergyLogTest {
    @Before fun korea() { TimeZone.setDefault(TimeZone.getTimeZone("Asia/Seoul")) }

    private fun s(at: Long, e: Double, g: Double = Double.NaN) = EnergySample(at, doubleArrayOf(e, g, Double.NaN, Double.NaN, Double.NaN))
    private val now = 1796833800L   // a reading time from LANcap's example

    @Test fun parsesLancapExampleLines() {
        val a = EnergyItems.parse("ELOG|S|1796833800|65939.4|91.4|2199.1|1483.1|13.67", now)!!
        assertEquals(1796833800L, a.at); assertEquals(65939.4, a.v[0], 0.0); assertEquals(13.67, a.v[4], 0.0)
        assertTrue(EnergyItems.parse("ELOG|S|1796833800|65939.4|-|-|-|-", now)!!.v[1].isNaN())
        assertNull(EnergyItems.parse("ELOG|S|1796833800|65939.4|91.4|2199.1|1483.1", now))      // a meter short
        assertNull(EnergyItems.parse("ELOG|S|1796833800|1e5|91.4|2199.1|1483.1|13.67", now))  // not plain decimal
        assertNull(EnergyItems.parse("ELOG|S|${now + 3600}|1|1|1|1|1", now))                   // an hour ahead
        assertNull(EnergyItems.parse("ELOG|S|0|1|1|1|1|1", now))
        assertEquals(20261210 to 65939.4, EnergyLines.day("EDAY|S|20261210|65939.4|91.4|2199.1|1483.1|13.67")!!.let { it.first to it.second[0] })
        assertNull(EnergyLines.day("EDAY|S|20261310|1|1|1|1|1"))
        val m = EnergyLines.month("ENERGY|202610|G|3.1|87.7|m3")!!
        assertEquals(202610, m.ym); assertEquals(1, m.item); assertEquals(3.1, m.use, 0.0); assertEquals(87.7, m.read, 0.0)
        assertEquals(4, EnergyLines.month("ENERGY|202610|T|0|13.66|m3?")!!.item)
        assertNull(EnergyLines.month("ENERGY|202613|FAIL|parse"))
        assertNull(EnergyLines.month("ENERGY|202610|X|1|2|kWh"))
    }

    @Test fun samplesStaySortedAndUnique() {
        val log = EnergyLog(max = 3)
        assertTrue(log.add(s(300, 3.0))); assertTrue(log.add(s(100, 1.0))); assertTrue(log.add(s(200, 2.0)))
        assertFalse(log.add(s(200, 2.0)))                     // the same again
        assertTrue(log.add(s(400, 4.0)))                      // oldest goes
        assertEquals(listOf(200L, 300L, 400L), log.samples.map { it.at })
    }

    @Test fun repeatedReadingIsNoUpdateNotZero() {
        val log = EnergyLog()
        val mid = now - 5 * 3600
        log.add(s(mid - 600, 100.0))                          // before midnight: today's base
        log.add(s(mid + 600, 100.4)); log.add(s(mid + 1200, 100.4))
        log.add(s(mid + 4200, 101.0)); log.add(s(mid + 4800, 101.0)); log.add(s(mid + 5400, 101.0))
        val v = log.view(0, mid)!!
        assertEquals(101.0, v.latest, 0.0)
        assertTrue(v.noUpdate)
        assertEquals(mid + 4200, v.updatedAt)                 // when the new value was first seen
        assertEquals(0.6, v.lastDelta, 1e-9); assertEquals(3600L, v.lastSpan); assertTrue(v.spanExact)
        assertEquals(1.0, v.today, 1e-9)
        assertNull(log.view(2, mid))                          // never read
        assertTrue(log.view(1, mid) == null)                  // gas all NaN
    }

    @Test fun monthReceivedBeforeItEndedIsAskedAgain() {
        val log = EnergyLog()
        fun at(month: Int, day: Int) = Calendar.getInstance().apply { clear(); set(2026, month, day, 12, 0) }.timeInMillis
        assertTrue(log.needsMonth(202612, at(Calendar.DECEMBER, 10)))            // nothing held
        log.setMonth(202612, 0, 171.7, 65939.4, at(Calendar.DECEMBER, 10))
        assertTrue(!log.needsMonth(202612, at(Calendar.DECEMBER, 31)))           // this month: held is enough
        val jan = Calendar.getInstance().apply { clear(); set(2027, Calendar.JANUARY, 1, 0, 30) }.timeInMillis
        assertTrue(log.needsMonth(202612, jan))                                  // now last month: 171.7 was up to the 10th
        log.setMonth(202612, 0, 520.0, 66287.7, jan)
        assertTrue(!log.needsMonth(202612, jan + 3600_000))
    }

    @Test fun readingThatWentDownGivesNoForecast() {
        val log = EnergyLog()
        val cal = Calendar.getInstance().apply { clear(); set(2026, Calendar.DECEMBER, 10, 12, 0) }
        for (d in 5..10) log.addDay(20261200 + d, doubleArrayOf(if (d < 8) 5000.0 + d else d.toDouble(), Double.NaN, Double.NaN, Double.NaN, Double.NaN))
        val ch = log.month(0, cal.timeInMillis)!!
        assertTrue(ch.dailyAvg.isNaN()); assertTrue(ch.forecast.isNaN())
    }

    @Test fun todayCountsFromFirstReadingOrDayStart() {
        val log = EnergyLog()
        val mid = now - 5 * 3600
        log.add(s(mid + 3600, 10.0)); log.add(s(mid + 7200, 10.5))
        val v = log.view(0, mid)!!
        assertEquals(0.5, v.today, 1e-9); assertEquals(mid + 3600, v.todaySince)   // logging started after midnight
        val w = log.view(0, mid, 9.0)!!                       // today's EDAY reading
        assertEquals(1.5, w.today, 1e-9); assertEquals(0L, w.todaySince)
    }

    @Test fun monthChartFromServerStartAndForecast() {
        val log = EnergyLog()
        // 2026-12-10 12:00 KST
        val cal = Calendar.getInstance().apply { clear(); set(2026, Calendar.DECEMBER, 10, 12, 0) }
        val nowMs = cal.timeInMillis
        // the month's start from ENERGY: reading 1100 with 100 used -> 1000 on the 1st
        log.setMonth(202612, 0, 100.0, 1100.0)
        log.setMonth(202611, 0, 300.0, 1000.0)
        // day starts from the 3rd (LANcap started then), 10 a day
        for (d in 3..10) log.addDay(20261200 + d, doubleArrayOf(1000.0 + 10 * (d - 1), Double.NaN, Double.NaN, Double.NaN, Double.NaN))
        log.add(EnergySample(nowMs / 1000, doubleArrayOf(1095.0, Double.NaN, Double.NaN, Double.NaN, Double.NaN)))
        val ch = log.month(0, nowMs)!!
        assertEquals(31, ch.days)
        assertTrue(ch.startKnown)
        assertEquals(0f, ch.xs[0]); assertEquals(0.0, ch.ys[0], 0.0)
        assertEquals(2f, ch.estimatedTo)                      // the 1st and 2nd only join the start to the 3rd's reading
        assertEquals(95.0, ch.ys.last(), 1e-9)                // now: 1095 - 1000
        assertEquals(9.5f, ch.xs.last(), 1e-4f)
        assertEquals(10.0, ch.dailyAvg, 1e-9)                 // (1090 - 1020) / 7
        assertEquals(95.0 + 10.0 * (31 - 9.5), ch.forecast, 1e-6)
        assertEquals(300.0, ch.lastMonth, 0.0)
    }

    @Test fun noForecastWithoutTheMonthsStart() {
        val log = EnergyLog()
        val cal = Calendar.getInstance().apply { clear(); set(2026, Calendar.DECEMBER, 10, 12, 0) }
        for (d in 3..10) log.addDay(20261200 + d, doubleArrayOf(1000.0 + 10 * d, Double.NaN, Double.NaN, Double.NaN, Double.NaN))
        val ch = log.month(0, cal.timeInMillis)!!
        assertFalse(ch.startKnown); assertEquals(10.0, ch.dailyAvg, 1e-9)
        assertTrue(ch.forecast.isNaN())                       // the first two days' use is missing
    }

    @Test fun monthChartWithoutEnoughDays() {
        val log = EnergyLog()
        val cal = Calendar.getInstance().apply { clear(); set(2026, Calendar.DECEMBER, 10, 12, 0) }
        log.addDay(20261210, doubleArrayOf(50.0, Double.NaN, Double.NaN, Double.NaN, Double.NaN))
        log.add(EnergySample(cal.timeInMillis / 1000, doubleArrayOf(52.0, Double.NaN, Double.NaN, Double.NaN, Double.NaN)))
        val ch = log.month(0, cal.timeInMillis)!!
        assertFalse(ch.startKnown)                            // no month figures: from the first reading
        assertEquals(2.0, ch.ys.last(), 1e-9)
        assertTrue(ch.dailyAvg.isNaN()); assertTrue(ch.forecast.isNaN())
        assertNotNull(log.month(0, cal.timeInMillis))
        assertNull(log.month(1, cal.timeInMillis))
    }
}
