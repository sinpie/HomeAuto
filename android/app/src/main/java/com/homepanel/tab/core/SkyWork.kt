package com.homepanel.tab.core

import com.homepanel.tab.astro.Eclipse
import com.homepanel.tab.astro.SkyPass
import com.homepanel.tab.astro.computePass
import com.homepanel.tab.astro.findEclipses
import com.homepanel.tab.link.nowMs
import com.homepanel.tab.weather.SkyWork
import java.util.Calendar

// The sky work of the panel's weather task (weather.cpp), run on the weather thread: the sun's pass for today
// (computed for local noon, new each day), the moon's pass it is on or the next one (new after each set), and the
// eclipses of the next ~3 years for the location (daily, and on a location change, after the first forecast).
class SkyCache : SkyWork {
    private val lock = Object()
    private var sun: SkyPass? = null
    private var moon: SkyPass? = null
    private var passLat = 0.0; private var passLon = 0.0
    private val triedAt = LongArray(2)
    private var eclipses: List<Eclipse> = emptyList()
    private var eclipsesAt = 0L
    private var eclipseLat = Double.NaN; private var eclipseLon = Double.NaN

    override fun update(lat: Double, lon: Double, located: Boolean, forecastTried: Boolean) {
        val now = System.currentTimeMillis() / 1000
        if (!clockReady() || !located) return
        val moved = passLat != lat || passLon != lon
        val noon = localMidnight(now) + 12 * 3600
        for (body in 0..1) {
            val published = synchronized(lock) { if (body == 1) moon else sun }
            val at = if (body == 1) now else noon
            val stale = if (body == 1) published == null || now > published.set else published == null || published.from != noon
            // A failed pass (e.g. polar night) is retried 10 min after the last attempt.
            val due = moved || (if (published?.valid == true) stale else (triedAt[body] == 0L || now - triedAt[body] > 600))
            if (!due) continue
            triedAt[body] = now
            val p = computePass(body == 1, at, lat, lon)
            synchronized(lock) { if (body == 1) moon = p else sun = p; passLat = lat; passLon = lon }
        }
        // after the first forecast (seconds of work; the weather comes first)
        if (forecastTried && (eclipseLat != lat || eclipseLon != lon || nowMs() - eclipsesAt > 24L * 3600 * 1000)) {
            val found = findEclipses(lat, lon, now)
            synchronized(lock) { eclipses = found }
            eclipsesAt = nowMs(); eclipseLat = lat; eclipseLon = lon
        }
    }

    /** The passes for now and the location they were computed for (null until the first ones exist). */
    fun passes(): Triple<SkyPass?, SkyPass?, Pair<Double, Double>> = synchronized(lock) { Triple(sun, moon, passLat to passLon) }
    fun eclipses(): List<Eclipse> = synchronized(lock) { eclipses }

    companion object {
        fun clockReady() = System.currentTimeMillis() > 1_700_000_000_000L
        /** utc seconds -> the local midnight before it. Without a Calendar when the zone offset is the same at both
         *  (always here: no daylight saving), as this runs several times per frame on the weather page. */
        fun localMidnight(utc: Long): Long {
            val tz = java.util.TimeZone.getDefault()
            val off = tz.getOffset(utc * 1000) / 1000
            val m = utc - Math.floorMod(utc + off, 86400L)
            if (tz.getOffset(m * 1000) / 1000 == off) return m
            val c = Calendar.getInstance().apply { timeInMillis = utc * 1000; set(Calendar.HOUR_OF_DAY, 0); set(Calendar.MINUTE, 0); set(Calendar.SECOND, 0); set(Calendar.MILLISECOND, 0) }
            return c.timeInMillis / 1000
        }
    }
}
