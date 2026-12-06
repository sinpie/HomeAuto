package com.homepanel.tab.astro

import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.acos
import kotlin.math.asin
import kotlin.math.atan
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.min
import kotlin.math.sin
import kotlin.math.sqrt
import kotlin.math.tan

// Port of HomePanel/astro.h + astro.cpp (ESP32 firmware). Same algorithms, same constants.
//
// Sun and moon positions, rise/set, phase and eclipses, computed on the device
// (Meeus, "Astronomical Algorithms", low-precision series: sun ~0.01 deg, moon
// ~0.05 deg). Checked against NASA eclipse data: lunar eclipse maxima within ~3
// minutes, magnitudes within ~0.02; local solar eclipse magnitudes within ~0.1.
//
// Port notes: time_t is epoch seconds (Long). The public API takes and returns Double where the
// C++ used float (lat/lon, altitudes, azimuths, magnitudes); the moon series and the planet
// orbits keep the C++ float arithmetic on purpose so the results match the firmware.

/** Equatorial position: radians, radians, km. */
data class SkyPoint(val ra: Double, val dec: Double, val distKm: Double)

/** Azimuth (degrees from north through east) and altitude (degrees). */
data class AzAlt(val az: Double, val alt: Double)

/** Rise and set (epoch seconds UTC); 0 when it does not happen in the window. */
data class RiseSet(val rise: Long, val set: Long)

enum class EclipseKind { NONE, PENUMBRAL, PARTIAL, ANNULAR, TOTAL }

data class Eclipse(
    val solar: Boolean,
    val kind: EclipseKind,
    val visible: Boolean,   // lunar: moon above the horizon at maximum; solar: only local ones are found
    val peak: Long,         // UTC of the maximum
    val start: Long,        // first contact (lunar: penumbra; solar: as seen from here)
    val end: Long,          // last contact
    val magnitude: Double,
)

/** Lunar: Earth's umbra/penumbra centre relative to the moon centre, in moon radii. */
data class LunarShadow(val dx: Double, val dy: Double, val umbraR: Double, val penumbraR: Double)

/** Solar: the moon's centre relative to the sun centre, in sun radii. */
data class SolarCover(val dx: Double, val dy: Double, val moonR: Double)

object Astro {
    // Naked-eye planets (JPL approximate elements, valid 1800-2050, a few arcminutes; precessed
    // from J2000 to the date like the sun and moon): Mercury, Venus, Mars, Jupiter, Saturn.
    const val PLANETS = 5

    private const val D2R = PI / 180.0
    private const val SYNODIC = 29.530588853
    private const val AU_KM = 149597870.7

    private fun norm360(a0: Double): Double { val a = a0 % 360.0; return if (a < 0) a + 360.0 else a }

    private class Term(val d: Int, val m: Int, val mp: Int, val f: Int, val k: Int)
    private fun t(d: Int, m: Int, mp: Int, f: Int, k: Int) = Term(d, m, mp, f, k)

    // Main terms of Meeus tables 47.A/47.B.
    private val MOON_L = arrayOf(
        t(0,0,1,0,6288774),t(2,0,-1,0,1274027),t(2,0,0,0,658314),t(0,0,2,0,213618),t(0,1,0,0,-185116),t(0,0,0,2,-114332),
        t(2,0,-2,0,58793),t(2,-1,-1,0,57066),t(2,0,1,0,53322),t(2,-1,0,0,45758),t(0,1,-1,0,-40923),t(1,0,0,0,-34720),
        t(0,1,1,0,-30383),t(2,0,0,-2,15327),t(0,0,1,2,-12528),t(0,0,1,-2,10980),t(4,0,-1,0,10675),t(0,0,3,0,10034),
        t(4,0,-2,0,8548),t(2,1,-1,0,-7888),t(2,1,0,0,-6766),t(1,0,-1,0,-5163),t(1,1,0,0,4987),t(2,-1,1,0,4036))
    private val MOON_R = arrayOf(
        t(0,0,1,0,-20905355),t(2,0,-1,0,-3699111),t(2,0,0,0,-2955968),t(0,0,2,0,-569925),t(0,1,0,0,48888),t(0,0,0,2,-3149),
        t(2,0,-2,0,246158),t(2,-1,-1,0,-152138),t(2,0,1,0,-170733),t(2,-1,0,0,-204586),t(0,1,-1,0,-129620),t(1,0,0,0,108743),
        t(0,1,1,0,104755),t(2,0,0,-2,10321),t(0,0,1,-2,79661),t(4,0,-1,0,-34782),t(0,0,3,0,-23210),t(4,0,-2,0,-21636),
        t(2,1,-1,0,24208),t(2,1,0,0,30824),t(1,0,-1,0,-8379),t(1,1,0,0,-16675),t(2,-1,1,0,-12831))
    private val MOON_B = arrayOf(
        t(0,0,0,1,5128122),t(0,0,1,1,280602),t(0,0,1,-1,277693),t(2,0,0,-1,173237),t(2,0,-1,1,55413),t(2,0,-1,-1,46271),
        t(2,0,0,1,32573),t(0,0,2,1,17198),t(2,0,1,-1,9266),t(0,0,2,-1,8822),t(2,-1,0,-1,8216),t(2,0,-2,-1,4324),t(2,0,1,1,4200))

    private fun obliquity(jd: Double) = 23.439291 - 0.0130042 * (jd - 2451545.0) / 36525.0

    private fun toEquatorial(lonDeg: Double, latDeg: Double, distKm: Double, jd: Double): SkyPoint {
        val l = lonDeg * D2R; val b = latDeg * D2R; val e = obliquity(jd) * D2R
        return SkyPoint(
            ra = atan2(sin(l) * cos(e) - tan(b) * sin(e), cos(l)),
            dec = asin(sin(b) * cos(e) + cos(b) * sin(e) * sin(l)),
            distKm = distKm,
        )
    }

    /** Apparent solar longitude (degrees) and distance (km). */
    private fun sunLongitude(jd: Double): Pair<Double, Double> {
        val T = (jd - 2451545.0) / 36525.0
        val L0 = norm360(280.46646 + 36000.76983 * T)
        val M = norm360(357.52911 + 35999.05029 * T)
        val C = (1.914602 - 0.004817 * T) * sin(M * D2R) + 0.019993 * sin(2 * M * D2R) + 0.000289 * sin(3 * M * D2R)
        val e = 0.016708634 - 0.000042037 * T; val v = M + C
        val dist = 1.000001018 * (1 - e * e) / (1 + e * cos(v * D2R)) * AU_KM
        val om = 125.04 - 1934.136 * T
        return Pair(norm360(L0 + C - 0.00569 - 0.00478 * sin(om * D2R)), dist)
    }

    /** Geocentric ecliptic longitude, latitude (degrees) and distance (km) of the moon. */
    private fun moonEcliptic(jd: Double): DoubleArray {
        val T = (jd - 2451545.0) / 36525.0
        val Lp = norm360(218.3164477 + 481267.88123421 * T)
        val D = norm360(297.8501921 + 445267.1114034 * T)
        val M = norm360(357.5291092 + 35999.0502909 * T)
        val Mp = norm360(134.9633964 + 477198.8675055 * T)
        val F = norm360(93.2720950 + 483202.0175233 * T)
        val A1 = norm360(119.75 + 131.849 * T); val A2 = norm360(53.09 + 479264.290 * T); val A3 = norm360(313.45 + 481266.484 * T)
        val E = 1 - 0.002516 * T
        val Dr = (D * D2R).toFloat(); val Mr = (M * D2R).toFloat(); val Mpr = (Mp * D2R).toFloat(); val Fr = (F * D2R).toFloat()   // 0..2pi
        fun arg(t: Term): Float = t.d * Dr + t.m * Mr + t.mp * Mpr + t.f * Fr   // |arg| < 26 rad: float sin is fine
        fun ecc(t: Term): Double = if (t.m == 0) 1.0 else if (abs(t.m) == 1) E else E * E
        var sl = 0.0; var sr = 0.0; var sb = 0.0
        for (t in MOON_L) sl += t.k * ecc(t) * sin(arg(t))
        for (t in MOON_R) sr += t.k * ecc(t) * cos(arg(t))
        for (t in MOON_B) sb += t.k * ecc(t) * sin(arg(t))
        sl += 3958 * sin(A1 * D2R) + 1962 * sin((Lp - F) * D2R) + 318 * sin(A2 * D2R)
        sb += -2235 * sin(Lp * D2R) + 382 * sin(A3 * D2R) + 175 * sin((A1 - F) * D2R) + 175 * sin((A1 + F) * D2R) +
            127 * sin((Lp - Mp) * D2R) - 115 * sin((Lp + Mp) * D2R)
        return doubleArrayOf(norm360(Lp + sl / 1e6), sb / 1e6, 385000.56 + sr / 1000)
    }

    private fun gmst(jd: Double): Double {
        val T = (jd - 2451545.0) / 36525.0
        return norm360(280.46061837 + 360.98564736629 * (jd - 2451545.0) + 0.000387933 * T * T) * D2R
    }

    private fun separationDeg(a: SkyPoint, b: SkyPoint): Double {
        val c = sin(a.dec) * sin(b.dec) + cos(a.dec) * cos(b.dec) * cos(a.ra - b.ra)
        return acos(if (c > 1) 1.0 else if (c < -1) -1.0 else c) / D2R
    }

    private fun wrapPi(a0: Double): Double { val a = (a0 + PI) % (2 * PI); return (if (a < 0) a + 2 * PI else a) - PI }

    private fun elongationDeg(jd: Double): Double = norm360(moonEcliptic(jd)[0] - sunLongitude(jd).first)

    // Next time (after jd) the elongation reaches target (0 new moon, 180 full moon).
    private fun nextPhase(jd: Double, target: Double): Double {
        // Estimate from the mean motion, then Newton steps: ~5 moon evaluations instead of ~90.
        val rate = 360.0 / SYNODIC   // degrees of elongation per day (mean)
        var t = jd + (target - elongationDeg(jd) + 720.0) % 360.0 / rate
        for (i in 0 until 6) {
            val d = (elongationDeg(t) - target + 540.0) % 360.0 - 180.0
            t -= d / rate
            if (abs(d) < 1e-4) break
        }
        return t
    }

    // An eclipse needs the moon near a node: |ecliptic latitude| below ~1.6 degrees.
    private fun nearNode(jd: Double): Boolean = abs(moonEcliptic(jd)[1]) < 1.75

    private class Shadow(val sep: Double, val umbra: Double, val penumbra: Double, val moonR: Double)

    private fun earthShadow(jd: Double): Shadow {
        val s = sunPosition(jd); val m = moonPosition(jd)
        val anti = s.copy(ra = s.ra + PI, dec = -s.dec)
        val pm = asin(6378.14 / m.distKm) / D2R; val au = s.distKm / AU_KM
        val ss = 959.63 / 3600 / au; val ps = 8.794 / 3600 / au
        return Shadow(separationDeg(m, anti), 1.02 * (0.99834 * pm - ss + ps), 1.02 * (0.99834 * pm + ss + ps), 0.272481 * pm)
    }

    // Edge of an eclipse by bisection: `inside` at the peak side, `outside` beyond the edge.
    private inline fun contact(touching: (Double) -> Boolean, inside0: Double, outside0: Double): Double {
        if (touching(outside0)) return outside0
        var inside = inside0; var outside = outside0
        for (i in 0 until 12) { val mid = (inside + outside) / 2; if (touching(mid)) inside = mid else outside = mid }
        return inside   // 0.25 day / 4096: ~5 seconds
    }

    private fun timeToJd(t: Long): Double = t.toDouble() / 86400.0 + 2440587.5
    private fun jdToTime(jd: Double): Long = ((jd - 2440587.5) * 86400.0 + 0.5).toLong()

    private inline fun riseSet(day: Long, h0: Double, alt: (Long) -> Double): RiseSet {
        var rise = 0L; var set = 0L
        var prev = alt(day) - h0
        for (i in 1..144) {            // 10-minute steps
            val t = day + i * 600L
            val cur = alt(t) - h0
            if (prev < 0 && cur >= 0 && rise == 0L) rise = t - (600 * cur / (cur - prev)).toLong()
            if (prev >= 0 && cur < 0 && set == 0L) set = t - (600 * cur / (cur - prev)).toLong()
            prev = cur
        }
        return RiseSet(rise, set)
    }

    fun julianDay(utc: Long): Double = timeToJd(utc)

    /** Geocentric. */
    fun sunPosition(jd: Double): SkyPoint {
        val (lon, dist) = sunLongitude(jd)
        return toEquatorial(lon, 0.0, dist, jd)
    }

    /** Geocentric. */
    fun moonPosition(jd: Double): SkyPoint {
        val e = moonEcliptic(jd)
        return toEquatorial(e[0], e[1], e[2], jd)
    }

    fun topocentric(p: SkyPoint, jd: Double, lat: Double, lon: Double): SkyPoint {
        val phi = lat * D2R; val u = atan(0.99664719 * tan(phi))
        val rs = 0.99664719 * sin(u); val rc = cos(u); val sp = 6378.14 / p.distKm
        val H = gmst(jd) + lon * D2R - p.ra
        val dra = atan2(-rc * sp * sin(H), cos(p.dec) - rc * sp * cos(H))
        return p.copy(
            ra = p.ra + dra,
            dec = atan2((sin(p.dec) - rs * sp) * cos(dra), cos(p.dec) - rc * sp * cos(H)),
        )
    }

    fun altitudeDeg(p: SkyPoint, jd: Double, lat: Double, lon: Double): Double {
        val H = gmst(jd) + lon * D2R - p.ra; val phi = lat * D2R
        return asin(sin(phi) * sin(p.dec) + cos(phi) * cos(p.dec) * cos(H)) / D2R
    }

    fun azAlt(p: SkyPoint, jd: Double, lat: Double, lon: Double): AzAlt {
        val H = gmst(jd) + lon * D2R - p.ra; val phi = lat * D2R
        val alt = asin(sin(phi) * sin(p.dec) + cos(phi) * cos(p.dec) * cos(H)) / D2R
        val az = norm360(atan2(sin(H), cos(H) * sin(phi) - tan(p.dec) * cos(phi)) / D2R + 180)   // Meeus: from south
        return AzAlt(az, alt)
    }

    // Keplerian elements at J2000 and their rates per century: a, e, I, L, long. perihelion, long. node
    private class Orbit(val el: FloatArray, val rate: FloatArray)
    private val ORBITS = arrayOf(
        Orbit(floatArrayOf(0.38709927f, 0.20563593f, 7.00497902f, 252.25032350f, 77.45779628f, 48.33076593f),
            floatArrayOf(0.00000037f, 0.00001906f, -0.00594749f, 149472.67411175f, 0.16047689f, -0.12534081f)),   // Mercury
        Orbit(floatArrayOf(0.72333566f, 0.00677672f, 3.39467605f, 181.97909950f, 131.60246718f, 76.67984255f),
            floatArrayOf(0.00000390f, -0.00004107f, -0.00078890f, 58517.81538729f, 0.00268329f, -0.27769418f)),   // Venus
        Orbit(floatArrayOf(1.52371034f, 0.09339410f, 1.84969142f, -4.55343205f, -23.94362959f, 49.55953891f),
            floatArrayOf(0.00001847f, 0.00007882f, -0.00813131f, 19140.30268499f, 0.44441088f, -0.29257343f)),    // Mars
        Orbit(floatArrayOf(5.20288700f, 0.04838624f, 1.30439695f, 34.39644051f, 14.72847983f, 100.47390909f),
            floatArrayOf(-0.00011607f, -0.00013253f, -0.00183714f, 3034.74612775f, 0.21252668f, 0.20469106f)),    // Jupiter
        Orbit(floatArrayOf(9.53667594f, 0.05386179f, 2.48599187f, 49.95424423f, 92.59887831f, 113.66242448f),
            floatArrayOf(-0.00125060f, -0.00050991f, 0.00193609f, 1222.49362201f, -0.41897216f, -0.28867794f)),   // Saturn
        Orbit(floatArrayOf(1.00000261f, 0.01671123f, -0.00001531f, 100.46457166f, 102.93768193f, 0.0f),
            floatArrayOf(0.00000562f, -0.00004392f, -0.01294668f, 35999.37244981f, 0.32327364f, 0.0f)))          // Earth-Moon barycentre

    // Heliocentric ecliptic position (AU). The mean longitude is reduced in double (large rate).
    // Float arithmetic as on the device.
    private fun heliocentric(o: Orbit, T: Double): FloatArray {
        val Tf = T.toFloat(); val d2r = D2R.toFloat()
        val a = o.el[0] + o.rate[0] * Tf; val e = o.el[1] + o.rate[1] * Tf
        val I = (o.el[2] + o.rate[2] * Tf) * d2r
        val L = norm360(o.el[3] + o.rate[3] * T)
        val wb = o.el[4] + o.rate[4] * Tf; val Om = o.el[5] + o.rate[5] * Tf
        val M = (norm360(L - wb) * D2R).toFloat(); val w = (wb - Om) * d2r; val O = Om * d2r
        var E = M + e * sin(M)
        for (i in 0 until 5) E -= (E - e * sin(E) - M) / (1 - e * cos(E))
        val xp = a * (cos(E) - e); val yp = a * sqrt(1 - e * e) * sin(E)
        val cw = cos(w); val sw = sin(w); val cO = cos(O); val sO = sin(O); val cI = cos(I); val sI = sin(I)
        return floatArrayOf(
            (cw * cO - sw * sO * cI) * xp + (-sw * cO - cw * sO * cI) * yp,
            (cw * sO + sw * cO * cI) * xp + (-sw * sO + cw * cO * cI) * yp,
            sw * sI * xp + cw * sI * yp,
        )
    }

    /** Mercury, Venus, Mars, Jupiter, Saturn (PLANETS entries). */
    fun planetsAzAlt(utc: Long, lat: Double, lon: Double): List<AzAlt> {
        val jd = timeToJd(utc); val T = (jd - 2451545.0) / 36525.0
        val ea = heliocentric(ORBITS[PLANETS], T)
        return List(PLANETS) { i ->
            val p = heliocentric(ORBITS[i], T)
            val gx = p[0] - ea[0]; val gy = p[1] - ea[1]; val gz = p[2] - ea[2]
            val dist = sqrt(gx * gx + gy * gy + gz * gz)
            val lonJ2000 = atan2(gy, gx) / D2R; val latDeg = asin(gz / dist) / D2R
            val lonDeg = norm360(lonJ2000 + 1.396971 * T + 0.0003086 * T * T)   // precession to the date
            azAlt(toEquatorial(lonDeg, latDeg, dist * AU_KM, jd), jd, lat, lon)
        }
    }

    fun sunAzAlt(utc: Long, lat: Double, lon: Double): AzAlt {
        val jd = timeToJd(utc)
        return azAlt(sunPosition(jd), jd, lat, lon)
    }

    /** Topocentric. */
    fun moonAzAlt(utc: Long, lat: Double, lon: Double): AzAlt {
        val jd = timeToJd(utc)
        return azAlt(topocentric(moonPosition(jd), jd, lat, lon), jd, lat, lon)
    }

    fun sunAltitude(utc: Long, lat: Double, lon: Double): Double {
        val jd = timeToJd(utc)
        return altitudeDeg(sunPosition(jd), jd, lat, lon)
    }

    /** Topocentric. */
    fun moonAltitude(utc: Long, lat: Double, lon: Double): Double {
        val jd = timeToJd(utc)
        return altitudeDeg(topocentric(moonPosition(jd), jd, lat, lon), jd, lat, lon)
    }

    /** Moon age in days from the true sun-moon elongation (0 new .. 14.77 full .. 29.53). */
    fun moonAge(utc: Long): Double = elongationDeg(timeToJd(utc)) / 360.0 * SYNODIC

    /** 0..1 */
    fun moonIllumination(utc: Long): Double = (1 - cos(elongationDeg(timeToJd(utc)) * D2R)) / 2

    /** Rise and set within [dayStartUtc, dayStartUtc + 24 h). 0 when it does not happen. */
    fun sunRiseSet(dayStartUtc: Long, lat: Double, lon: Double): RiseSet =
        riseSet(dayStartUtc, -0.833) { sunAltitude(it, lat, lon) }

    fun moonRiseSet(dayStartUtc: Long, lat: Double, lon: Double): RiseSet =
        riseSet(dayStartUtc, -0.833) { moonAltitude(it, lat, lon) }

    // One lunar eclipse around a full moon (closest approach within +-3 h).
    private fun lunarNear(full: Double, lat: Double, lon: Double): Eclipse? {
        var best = 1e9; var bestJd = full; var bs = Shadow(0.0, 0.0, 0.0, 0.0)
        for (i in -36..36) {
            val jd = full + i * 5.0 / 1440
            val s = earthShadow(jd)
            if (s.sep < best) { best = s.sep; bestJd = jd; bs = s }
        }
        val kind = when {
            best < bs.umbra - bs.moonR -> EclipseKind.TOTAL
            best < bs.umbra + bs.moonR -> EclipseKind.PARTIAL
            best < bs.penumbra + bs.moonR -> EclipseKind.PENUMBRAL
            else -> EclipseKind.NONE
        }
        if (kind == EclipseKind.NONE) return null
        val touching = { jd: Double -> val s = earthShadow(jd); s.sep < s.penumbra + s.moonR }
        val a = contact(touching, bestJd, bestJd - 0.25); val b = contact(touching, bestJd, bestJd + 0.25)
        // umbral magnitude; a penumbral eclipse reports its penumbral magnitude instead
        val mag = if (kind == EclipseKind.PENUMBRAL) (bs.penumbra + bs.moonR - best) / (2 * bs.moonR)
                  else (bs.umbra + bs.moonR - best) / (2 * bs.moonR)
        return Eclipse(false, kind, moonAltitude(jdToTime(bestJd), lat, lon) > 0, jdToTime(bestJd), jdToTime(a), jdToTime(b), mag)
    }

    // One solar eclipse around a new moon as seen from (lat, lon), while the sun is up.
    private fun solarNear(fresh: Double, lat: Double, lon: Double): Eclipse? {
        var best = 1e9; var bestJd = 0.0; var ss = 0.0; var sm = 0.0
        for (i in -60..60) {
            val jd = fresh + i * 4.0 / 1440
            val s = sunPosition(jd); val m = topocentric(moonPosition(jd), jd, lat, lon)
            val d = separationDeg(s, m)
            val sunR = 959.63 / 3600 / (s.distKm / AU_KM); val moonR = asin(1737.4 / m.distKm) / D2R
            if (altitudeDeg(s, jd, lat, lon) > -0.8 && d < sunR + moonR && d < best) { best = d; bestJd = jd; ss = sunR; sm = moonR }
        }
        if (bestJd == 0.0) return null
        val kind = if (sm > ss && best < sm - ss) EclipseKind.TOTAL
                   else if (sm < ss && best < ss - sm) EclipseKind.ANNULAR else EclipseKind.PARTIAL
        val touching = { jd: Double ->
            val s = sunPosition(jd); val m = topocentric(moonPosition(jd), jd, lat, lon)
            separationDeg(s, m) < 959.63 / 3600 / (s.distKm / AU_KM) + asin(1737.4 / m.distKm) / D2R
        }
        val a = contact(touching, bestJd, bestJd - 0.2); val b = contact(touching, bestJd, bestJd + 0.2)
        return Eclipse(true, kind, true, jdToTime(bestJd), jdToTime(a), jdToTime(b), (ss + sm - best) / (2 * ss))
    }

    /**
     * Eclipses from `from` over the next ~3 years, in time order (at most [max]). Solar eclipses only
     * when visible from (lat, lon). Takes a while (the device needs seconds): call it off the main thread.
     */
    fun findEclipses(from: Long, lat: Double, lon: Double, max: Int): List<Eclipse> {
        val out = ArrayList<Eclipse>()
        val t = timeToJd(from) - 1
        val end = t + 3 * 365.25
        var full = nextPhase(t, 180.0); var fresh = nextPhase(t, 0.0)
        while (min(full, fresh) < end && out.size < max) {
            // (the firmware yields here with vTaskDelay(1); not needed on a background coroutine)
            if (full < fresh) {
                if (nearNode(full)) lunarNear(full, lat, lon)?.let { out += it }
                full = nextPhase(full + 1, 180.0)
            } else {
                if (nearNode(fresh)) solarNear(fresh, lat, lon)?.let { out += it }
                fresh = nextPhase(fresh + 1, 0.0)
            }
        }
        return out
    }

    /** The eclipse at the new (solar) or full (lunar) moon within 3 days of utc, if any. */
    fun eclipseNear(utc: Long, solar: Boolean, lat: Double, lon: Double): Eclipse? {
        val jd = timeToJd(utc)
        val phase = nextPhase(jd - 3, if (solar) 0.0 else 180.0)
        if (abs(phase - jd) > 3) return null   // the next phase is a month away: no eclipse "near" utc
        return if (solar) solarNear(phase, lat, lon) else lunarNear(phase, lat, lon)
    }

    // Live eclipse geometry for drawing, in units of the body's radius, as seen facing
    // south from the northern hemisphere (x to the west = right, y down = south).

    /** Lunar: Earth's umbra/penumbra centre relative to the moon centre; null when no eclipse. */
    fun lunarShadow(utc: Long): LunarShadow? {
        val jd = timeToJd(utc)
        val s = sunPosition(jd); val m = moonPosition(jd)
        val sh = earthShadow(jd)
        if (sh.sep > sh.penumbra + sh.moonR) return null
        val ara = s.ra + PI; val adec = -s.dec
        return LunarShadow(
            dx = -(wrapPi(ara - m.ra) * cos(m.dec)) / D2R / sh.moonR,   // east (larger RA) to the left
            dy = -((adec - m.dec) / D2R) / sh.moonR,                    // north up
            umbraR = sh.umbra / sh.moonR,
            penumbraR = sh.penumbra / sh.moonR,
        )
    }

    /** Solar: the moon's centre relative to the sun centre, as seen from (lat, lon); null when no eclipse. */
    fun solarCover(utc: Long, lat: Double, lon: Double): SolarCover? {
        val jd = timeToJd(utc)
        val s = sunPosition(jd); val m = topocentric(moonPosition(jd), jd, lat, lon)
        val sunR = 959.63 / 3600 / (s.distKm / AU_KM); val mr = asin(1737.4 / m.distKm) / D2R
        if (separationDeg(s, m) > sunR + mr) return null
        return SolarCover(
            dx = -(wrapPi(m.ra - s.ra) * cos(s.dec)) / D2R / sunR,
            dy = -((m.dec - s.dec) / D2R) / sunR,
            moonR = mr / sunR,
        )
    }
}
