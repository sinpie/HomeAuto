package com.homepanel.tab.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.Calendar

class EnergyStatsTest {
    // 2026-12-11 12:00 local
    private val now = Calendar.getInstance().apply { clear(); set(2026, 11, 11, 12, 0) }.timeInMillis
    private fun months(from: Int, n: Int, use: (Int) -> Double) = EnergyLog().apply {
        var ym = from
        repeat(n) { setMonth(ym, 0, use(ym), 1000.0 + it); ym = EnergyStats.addMonths(ym, 1) }
    }

    @Test fun monthArithmetic() {
        assertEquals(202512, EnergyStats.prevMonth(202601))
        assertEquals(202511, EnergyStats.addMonths(202612, -13))
        assertEquals(202701, EnergyStats.addMonths(202612, 1))
        assertEquals(2025 to 3, EnergyStats.seasonOf(202601))   // January belongs to the winter before
        assertEquals(2026 to 3, EnergyStats.seasonOf(202612))
        assertEquals(2026 to 1, EnergyStats.seasonOf(202607))
    }
    @Test fun monthlyComparesWithTheMonthBeforeAndTheYearBefore() {
        // 2025-01 .. 2026-11: 100 a month in 2025, 110 in 2026, November 2026 is 132
        val log = months(202501, 23) { if (it == 202611) 132.0 else if (it / 100 == 2025) 100.0 else 110.0 }
        val st = EnergyStats.monthly(log, 0, now, 13)
        assertEquals(13, st.months.size); assertEquals(202512, st.months.first().ym); assertTrue(st.months.last().partial)
        assertEquals(100.0 + 10 * 110.0 + 132.0, st.sum12, 1e-9)
        assertEquals(0.2, st.vsLastMonth, 1e-9); assertEquals(0.32, st.vsLastYear, 1e-9)
        assertEquals(202611, st.max!!.ym); assertEquals(202512, st.min!!.ym)
        assertEquals(100.0, st.prevYear[11], 1e-9)             // November 2025 behind November 2026
        assertTrue(st.prevYear[0].isNaN())                     // December 2024 is not known
    }
    @Test fun twelveMonthSumNeedsTwelveMonths() {
        assertTrue(EnergyStats.monthly(months(202606, 6) { 50.0 }, 0, now, 13).sum12.isNaN())
    }
    @Test fun yearsAndTheSamePeriodOfLastYear() {
        val log = months(202501, 23) { if (it / 100 == 2025) 100.0 else 110.0 }
        val years = EnergyStats.yearly(log, 0, now, 4)
        assertEquals(listOf(2025, 2026), years.map { it.year })
        assertEquals(1200.0, years[0].use, 1e-9); assertFalse(years[0].partial)
        assertEquals(1210.0, years[1].use, 1e-9); assertTrue(years[1].partial); assertEquals(11, years[1].months)
        val (ytd, same) = EnergyStats.yearToLastMonth(log, 0, now)   // January .. November of both years
        assertEquals(1210.0, ytd, 1e-9); assertEquals(1100.0, same, 1e-9)
    }
    @Test fun seasonsSumTheirMonthsAndWinterCrossesTheYear() {
        val log = months(202412, 24) { (it % 100).toDouble() }   // a month's use = its number
        val s = EnergyStats.seasons(log, 0, now, 8)
        assertEquals(8, s.size)
        assertEquals(listOf(0, 1, 2, 3, 0, 1, 2, 3), s.map { it.season })
        val winter25 = s.first { it.year == 2025 && it.season == 3 }   // December 2025, January and February 2026
        assertEquals(12.0 + 1.0 + 2.0, winter25.use, 1e-9); assertEquals(3, winter25.months)
        assertEquals(6.0 + 7.0 + 8.0, s.first { it.year == 2026 && it.season == 1 }.use, 1e-9)
        assertEquals(2026, s.last().year); assertEquals(3, s.last().season)   // the season under way: December 2026 has no figure here
        assertTrue(s.last().use.isNaN())
    }
    @Test fun dailyUseIsTheDifferenceOfDayStartsAndAMeterResetIsNotKnown() {
        val log = EnergyLog()
        log.addDay(20261207, DoubleArray(5) { 100.0 }); log.addDay(20261208, DoubleArray(5) { 110.0 })
        log.addDay(20261209, DoubleArray(5) { 125.0 }); log.addDay(20261210, DoubleArray(5) { 5.0 })   // the meter was reset
        log.addDay(20261211, DoubleArray(5) { 12.0 })
        val st = EnergyStats.daily(log, 0, now, 7)
        val use = st.days.associate { it.ymd to it.use }
        assertEquals(10.0, use[20261207]!!, 1e-9); assertEquals(15.0, use[20261208]!!, 1e-9)
        assertTrue(use[20261209]!!.isNaN()); assertEquals(7.0, use[20261210]!!, 1e-9)
        assertTrue(use[20261206]!!.isNaN())
        assertEquals((10.0 + 15.0 + 7.0) / 3, st.avg, 1e-9)
        assertEquals(20261208, st.max!!.ymd); assertEquals(20261210, st.min!!.ymd)
        assertTrue(st.days.last().partial)
        assertEquals(10.0, st.byWeekday[0], 1e-9)   // 2026-12-07 is a Monday
    }
    @Test fun aMonthWithoutDayStartsIsForecastAtItsOwnPace() {
        val log = EnergyLog().apply { setMonth(202612, 0, 105.0, 5000.0) }
        val (f, simple) = EnergyStats.forecast(log, 0, now)   // 10.5 days of 31 have passed
        assertTrue(simple); assertEquals(105.0 * 31 / 10.5, f, 1e-6)
        val early = Calendar.getInstance().apply { clear(); set(2026, 11, 2, 6, 0) }.timeInMillis
        assertTrue(EnergyStats.forecast(log, 0, early).first.isNaN())   // too early in the month to say
    }
    @Test fun monthFiguresSurviveSavingAndEmptyMonthsStayEmpty() {
        val log = EnergyLog().apply { setMonth(202611, 0, 544.2, 65767.7); setMonth(202611, 2, 13.3, 2190.0); setMonthEmpty(202311, now) }
        val back = EnergyLog()
        assertEquals(2, EnergyStats.loadMonths(back, EnergyStats.monthsText(log) + "junk\n209913|0|1|1|5\n"))
        assertEquals(544.2, back.monthUse[202611]!![0], 1e-9); assertEquals(2190.0, back.monthRead[202611]!![2], 1e-9)
        assertTrue(back.monthUse[202611]!![1].isNaN())
        assertTrue(back.monthUse.containsKey(202311)); assertTrue(back.monthUse[202311]!!.all { it.isNaN() })
        assertFalse(back.needsMonth(202311, now))   // not asked again
    }
}
