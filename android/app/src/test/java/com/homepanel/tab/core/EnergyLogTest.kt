package com.homepanel.tab.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class EnergyLogTest {
    private val midnight = 1_800_000_000L
    private fun sample(at: Long, v: Double) = EnergySample(at, DoubleArray(5) { v })
    private fun log(vararg s: Pair<Long, Double>) = EnergyLog().apply { s.forEach { add(sample(it.first, it.second)) } }

    @Test fun todayCountsFromTheLastReadingBeforeMidnight() {
        val v = log(midnight - 600 to 100.0, midnight + 3600 to 101.5).view(0, midnight)!!
        assertEquals(1.5, v.today, 1e-9); assertEquals(0L, v.todaySince)
    }
    @Test fun anOldReadingBeforeMidnightGivesWayToTheDaysOwnStart() {
        // readings stopped five hours before midnight: what was used in the gap is not today's
        val l = log(midnight - 5 * 3600 to 100.0, midnight + 3600 to 104.0)
        assertEquals(1.0, l.view(0, midnight, dayStart = 103.0)!!.today, 1e-9)
        assertEquals(4.0, l.view(0, midnight)!!.today, 1e-9)   // no day start known: the old reading is all there is
    }
    @Test fun aMeterThatWentDownGivesNoUse() {
        val v = log(midnight - 600 to 100.0, midnight + 3600 to 3.0).view(0, midnight)!!
        assertTrue(v.today.isNaN()); assertEquals(3.0, v.latest, 1e-9)
    }
}
