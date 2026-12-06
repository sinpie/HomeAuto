package com.homepanel.tab.astro

// Port of the astronomy parts of HomePanel/weather.cpp / weather.h: computePass, SkyPass,
// PASS_POINTS, moonPhaseName and the eclipse search the weather task runs.

const val PASS_POINTS = 72

/**
 * One pass of the sun or the moon across the sky, from its rise to its set (-0.833 degrees:
 * refraction and the disc's edge), sampled at PASS_POINTS evenly spaced times. The pass is the
 * one the body is on at the given time, else its next one, so it is always whole.
 * Times are epoch seconds UTC; az/alt in degrees (azimuth from north through east).
 */
class SkyPass(
    val valid: Boolean,
    val from: Long,        // time it was computed for: valid for from <= t <= set
    val rise: Long,
    val set: Long,
    val az: DoubleArray,   // PASS_POINTS entries (all 0 when not valid)
    val alt: DoubleArray,
)

/**
 * The pass the sun (moon = false) or the moon is on at [t], else its next one.
 * A fraction of a second of math: call it off the main thread.
 */
fun computePass(moon: Boolean, t: Long, lat: Double, lon: Double): SkyPass {
    val h0 = -0.833
    fun azAlt(x: Long) = if (moon) Astro.moonAzAlt(x, lat, lon) else Astro.sunAzAlt(x, lat, lon)
    fun alt(x: Long) = azAlt(x).alt
    // the crossing between lo and hi (one side above h0, the other below), to about 2 s
    fun crossing(lo0: Long, hi0: Long, rising: Boolean): Long {
        var lo = lo0; var hi = hi0
        for (i in 0 until 10) {
            val mid = lo + (hi - lo) / 2
            if ((alt(mid) >= h0) == rising) hi = mid else lo = mid
        }
        return lo + (hi - lo) / 2
    }
    val failed = SkyPass(false, t, 0, 0, DoubleArray(PASS_POINTS), DoubleArray(PASS_POINTS))
    val step = 1800L   // 30 min: shorter than any part of a pass that could be skipped here
    var a = t
    var n = 0
    val rise: Long
    if (alt(t) >= h0) {          // up now: back to its rise
        while (alt(a - step) >= h0) { a -= step; if (++n > 60) return failed }   // up for > 30 h: no pass
        rise = crossing(a - step, a, true)
    } else {                     // down now: on to the next rise
        while (alt(a + step) < h0) { a += step; if (++n > 60) return failed }    // not rising within 30 h
        rise = crossing(a, a + step, true)
    }
    var b = rise + 60
    n = 0
    // (the firmware keeps the found rise in `out` when this fails; so does this port)
    while (alt(b + step) >= h0) { b += step; if (++n > 60) return SkyPass(false, t, rise, 0, failed.az, failed.alt) }
    val set = crossing(b, b + step, false)
    val az = DoubleArray(PASS_POINTS); val al = DoubleArray(PASS_POINTS)
    for (i in 0 until PASS_POINTS) {
        val x = rise + (set - rise) * i / (PASS_POINTS - 1)
        val p = azAlt(x)
        az[i] = p.az; al[i] = p.alt
    }
    return SkyPass(true, t, rise, set, az, al)
}

/** Moon phase name for an age in days (Astro.moonAge). */
fun moonPhaseName(age: Double): String = when {
    age < 1.85 -> "삭"
    age < 5.54 -> "초승달"
    age < 9.23 -> "상현달"
    age < 12.92 -> "차오르는 달"
    age < 16.61 -> "보름달"
    age < 20.30 -> "기우는 달"
    age < 23.99 -> "하현달"
    age < 27.68 -> "그믐달"
    else -> "삭"
}

/** Up to this many eclipses, like the weather task's `Eclipse found[8]`. */
const val ECLIPSE_MAX = 8

/**
 * The search the weather task runs (daily and on a location change): eclipses over the ~3 years
 * from [fromUtc], at most [ECLIPSE_MAX]; solar ones only when visible from (lat, lon).
 * Seconds of work on the device: run it on a background coroutine.
 */
fun findEclipses(lat: Double, lon: Double, fromUtc: Long): List<Eclipse> =
    Astro.findEclipses(fromUtc, lat, lon, ECLIPSE_MAX)
