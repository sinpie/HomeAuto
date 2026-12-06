package com.homepanel.tab.astro

import java.time.LocalDateTime
import java.time.ZoneOffset
import kotlin.math.abs
import kotlin.math.min
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class AstroTest {
    private val seoulLat = 37.56
    private val seoulLon = 126.99
    private val kst = ZoneOffset.ofHours(9)

    private fun utc(y: Int, mo: Int, d: Int, h: Int = 0, mi: Int = 0) =
        LocalDateTime.of(y, mo, d, h, mi).toEpochSecond(ZoneOffset.UTC)

    private fun kstText(t: Long) = LocalDateTime.ofEpochSecond(t, 0, kst).toString()

    @Test
    fun totalLunarEclipse2026_03_03() {
        // NASA: greatest eclipse 2026-03-03 11:33:39 TD (~11:32:30 UTC), umbral magnitude 1.151.
        // The panel notes say maximum ~20:3x KST. A 10 minute window covers the TD/UT difference and
        // the stated ~3 minute accuracy.
        val list = findEclipses(seoulLat, seoulLon, utc(2026, 1, 1))
        val e = list.firstOrNull { !it.solar && abs(it.peak - utc(2026, 3, 3, 11, 33)) < 86400 }
        assertNotNull("lunar eclipse of 2026-03-03 not found in $list", e)
        e!!
        assertEquals(EclipseKind.TOTAL, e.kind)
        assertTrue("peak ${kstText(e.peak)} KST", abs(e.peak - utc(2026, 3, 3, 11, 33)) <= 600)
        assertTrue("magnitude ${e.magnitude}", e.magnitude in 1.10..1.20)
        assertTrue("moon up in Seoul at 20:33 KST", e.visible)
        assertTrue(e.start < e.peak && e.peak < e.end)
        // Time order
        assertTrue(list.zipWithNext().all { (a, b) -> a.peak <= b.peak })
        // eclipseNear finds the same one
        val near = Astro.eclipseNear(utc(2026, 3, 3, 10), false, seoulLat, seoulLon)
        assertNotNull(near)
        assertEquals(e.peak, near!!.peak)
    }

    @Test
    fun solarEclipse2035_09_02_fromSeoul() {
        // Total eclipse of 2035-09-02; the path crosses North Korea just north of Seoul. The project notes
        // (MEMORY.md, PC prototype) give magnitude 0.97 at the configured location; the stated accuracy for
        // local solar magnitudes is ~0.1, so this checks a loose band around 0.97 and allows TOTAL too.
        val list = findEclipses(seoulLat, seoulLon, utc(2035, 8, 1))
        val e = list.firstOrNull { it.solar && abs(it.peak - utc(2035, 9, 2, 1, 0)) < 86400 }
        assertNotNull("solar eclipse of 2035-09-02 not found in $list", e)
        e!!
        println("2035-09-02 solar: kind=${e.kind} mag=${e.magnitude} peak=${kstText(e.peak)} KST " +
            "start=${kstText(e.start)} end=${kstText(e.end)}")
        assertTrue("magnitude ${e.magnitude}", e.magnitude in 0.92..1.05)
        assertTrue(e.kind == EclipseKind.PARTIAL || e.kind == EclipseKind.TOTAL)
        assertTrue(e.start < e.peak && e.peak < e.end)
    }

    @Test
    fun seoulSunriseSunset2026_06_21() {
        // KASI / timeanddate list Seoul on the June solstice at about 05:11 sunrise and 19:57 sunset KST.
        val dayStart = LocalDateTime.of(2026, 6, 21, 0, 0).toEpochSecond(kst)
        val rs = Astro.sunRiseSet(dayStart, seoulLat, seoulLon)
        println("Seoul 2026-06-21 sunrise ${kstText(rs.rise)} sunset ${kstText(rs.set)} KST")
        val expRise = LocalDateTime.of(2026, 6, 21, 5, 11).toEpochSecond(kst)
        val expSet = LocalDateTime.of(2026, 6, 21, 19, 57).toEpochSecond(kst)
        assertTrue("sunrise ${kstText(rs.rise)}", abs(rs.rise - expRise) <= 120)
        assertTrue("sunset ${kstText(rs.set)}", abs(rs.set - expSet) <= 120)

        // The sky pass for local noon must agree with the 10-minute-step rise/set (finer search: ~2 s).
        val pass = computePass(false, LocalDateTime.of(2026, 6, 21, 12, 0).toEpochSecond(kst), seoulLat, seoulLon)
        assertTrue(pass.valid)
        assertTrue(abs(pass.rise - rs.rise) <= 60)
        assertTrue(abs(pass.set - rs.set) <= 60)
        assertEquals(PASS_POINTS, pass.alt.size)
        assertEquals(-0.833, pass.alt[0], 0.05)
        assertEquals(-0.833, pass.alt[PASS_POINTS - 1], 0.05)
        // Solstice noon altitude in Seoul: 90 - 37.56 + 23.44 = 75.9 deg
        assertEquals(75.9, pass.alt.max(), 0.3)
    }

    @Test
    fun moonAgeAtNewMoon() {
        // New moon 2026-02-17 12:01 UTC (the annular solar eclipse of that day).
        val t = utc(2026, 2, 17, 12, 1)
        val age = Astro.moonAge(t)
        val fromNew = min(age, 29.530588853 - age)   // the elongation may wrap to just below 360
        assertTrue("age $age", fromNew < 0.1)
        assertTrue(Astro.moonIllumination(t) < 0.001)
        assertEquals("삭", moonPhaseName(age))
        // Seven and a half days later: first quarter (상현달), about half lit.
        val q = Astro.moonAge(t + 7 * 86400 + 9 * 3600)
        assertEquals("상현달", moonPhaseName(q))
        assertEquals(0.5, Astro.moonIllumination(t + 7 * 86400 + 9 * 3600), 0.1)
    }

    @Test
    fun planetsAreFinite() {
        val p = Astro.planetsAzAlt(utc(2026, 6, 21, 12), seoulLat, seoulLon)
        assertEquals(Astro.PLANETS, p.size)
        assertTrue(p.all { it.az in 0.0..360.0 && it.alt in -90.0..90.0 })
    }
}
