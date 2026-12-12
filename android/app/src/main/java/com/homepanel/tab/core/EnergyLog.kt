package com.homepanel.tab.core

// "실시간 에너지" page (user request 2026-12-10): LANcap reads the complex server's meter readings (running totals) every
// few minutes and sends each reading as ELOG|S|<epoch>|<E>|<G>|<W>|<H>|<T> (CAPS elog; "-" = not read). The usage of a
// span is the difference of two readings. The server updates its readings at its own pace (maybe hours or a day late),
// so the page measures from the moment a NEW value was first seen ("server update time"), and a reading equal to the
// one before is "no update", never zero use.

/** One reading: epoch seconds (LANcap's clock, NTP-synced) and the five meters, NaN = not read. */
class EnergySample(val at: Long, val v: DoubleArray) {
    override fun equals(other: Any?) = other is EnergySample && other.at == at && other.v.contentEquals(v)
    override fun hashCode() = at.hashCode() * 31 + v.contentHashCode()
}

/** What the page shows for one meter. */
data class EnergyView(
    val latest: Double,           // the newest reading
    val seenAt: Long,             // epoch s of the newest reading
    val updatedAt: Long,          // epoch s the newest value was first seen (its server update, to within a reading step)
    val updateKnown: Boolean,     // false: the value never changed in the readings held (updatedAt is just the first one)
    val noUpdate: Boolean,        // the newest reading equals the one before it
    val lastDelta: Double,        // use between the last two server updates (NaN: fewer than two updates seen)
    val lastSpan: Long,           // seconds between those two updates
    val spanExact: Boolean,       // false: the earlier end is the first reading held, not a seen update (span is a guess)
    val today: Double,            // use since local midnight (NaN: no reading after midnight)
    val todaySince: Long,         // 0: today counts from midnight; else epoch s of the first reading it counts from
)

object EnergyItems {
    val NAMES = listOf("전기", "가스", "수도", "온수", "난방")
    val UNITS = listOf("kWh", "㎥", "㎥", "㎥", "㎥")
    val UNIT_SURE = listOf(true, true, true, true, false)   // heating: the server's unit is not confirmed (LANcap sends m3?)
    const val COUNT = 5
    private val NUMBER = Regex("""-?[0-9]{1,9}(\.[0-9]{1,6})?""")

    /** ELOG|S|<epoch>|<E>|<G>|<W>|<H>|<T> -> sample; null: malformed or a time that cannot be right (before 2023 or
     *  more than 10 min ahead of nowS). */
    fun parse(line: String, nowS: Long): EnergySample? {
        val f = line.split('|')
        if (f.size != 3 + COUNT || f[0] != "ELOG" || f[1] != "S") return null
        val at = f[2].takeIf { it.length in 1..12 && it.all(Char::isDigit) }?.toLong() ?: return null
        if (at < 1_672_531_200L || at > nowS + 600) return null
        val v = DoubleArray(COUNT)
        for (k in 0 until COUNT) {
            val s = f[3 + k]
            v[k] = when { s == "-" -> Double.NaN; NUMBER.matches(s) -> s.toDouble(); else -> return null }
        }
        return EnergySample(at, v)
    }
}

class EnergyLog(private val max: Int = 600) {
    /** Oldest first, one per time. Main thread only. */
    val samples = ArrayList<EnergySample>()
    var changes = 0L; private set   // bumped on every change (redraw signature)

    /** Adds or replaces (same time) a reading; false if nothing changed. */
    fun add(s: EnergySample): Boolean {
        var i = samples.size
        while (i > 0 && samples[i - 1].at > s.at) i--
        if (i > 0 && samples[i - 1].at == s.at) {
            if (samples[i - 1] == s) return false
            samples[i - 1] = s
        } else samples.add(i, s)
        while (samples.size > max) samples.removeAt(0)
        changes++
        return true
    }
    fun clear() { if (samples.isNotEmpty()) { samples.clear(); changes++ } }
    fun newest(): Long = samples.lastOrNull()?.at ?: 0L

    /** Meter k (0..4) as of the readings held; midnight = epoch s of today's local midnight. null: never read. */
    /** dayStart: today's EDAY reading (taken 00:00~00:10), used when no reading before midnight is held. */
    fun view(k: Int, midnight: Long, dayStart: Double = Double.NaN): EnergyView? {
        var latest = Double.NaN; var seenAt = 0L; var prev = Double.NaN
        var firstAt = 0L
        // the server updates: (time first seen, value)
        var upAt = 0L; var upV = Double.NaN; var prevUpAt = 0L; var prevUpV = Double.NaN; var updates = 0
        var base = Double.NaN; var baseAt = 0L; var baseAfter = Double.NaN; var afterAt = 0L
        for (s in samples) {
            val x = s.v[k]
            if (x.isNaN()) continue
            if (firstAt == 0L) { firstAt = s.at; upAt = s.at; upV = x }
            else if (x != latest) { prevUpAt = upAt; prevUpV = upV; upAt = s.at; upV = x; updates++ }
            if (s.at < midnight) { base = x; baseAt = s.at } else if (baseAfter.isNaN()) { baseAfter = x; afterAt = s.at }
            prev = latest; latest = x; seenAt = s.at
        }
        if (firstAt == 0L) return null
        // The last sample before midnight is the day's start only when it is from the hour before it: after a gap in
        // the samples the day's own start value (EDAY) is the better one.
        if (!base.isNaN() && !dayStart.isNaN() && midnight - baseAt > 3600) base = Double.NaN
        val since = if (!base.isNaN() || !dayStart.isNaN()) 0L else afterAt
        val todayBase = if (!base.isNaN()) base else if (!dayStart.isNaN()) dayStart else baseAfter
        return EnergyView(latest, seenAt, upAt, updates > 0, !prev.isNaN() && prev == latest,
            if (updates >= 1) upV - prevUpV else Double.NaN, if (updates >= 1) upAt - prevUpAt else 0L, updates >= 2,
            if (seenAt >= midnight && !todayBase.isNaN() && latest >= todayBase) latest - todayBase else Double.NaN, since)   // a meter that went down: not known
    }


    // ---------- month chart (EDAY day starts, ENERGY month figures) ----------
    /** yyyymmdd -> the day's first reading (taken 00:00~00:10, LANcap's EDAY). */
    val days = java.util.TreeMap<Int, DoubleArray>()
    /** yyyymm -> the server's reading and the month's use (ENERGY|<yyyymm>|<item>|<use>|<reading>|<unit>), NaN unknown. */
    val monthRead = HashMap<Int, DoubleArray>()
    val monthUse = HashMap<Int, DoubleArray>()
    private val monthAt = HashMap<Int, Long>()   // yyyymm -> epoch ms its figures were received
    fun addDay(ymd: Int, v: DoubleArray): Boolean {
        if (days[ymd]?.contentEquals(v) == true) return false
        days[ymd] = v
        while (days.size > 70) days.pollFirstEntry()
        changes++; return true
    }
    fun setMonth(ym: Int, k: Int, use: Double, read: Double, atMs: Long = System.currentTimeMillis()) {
        monthAt[ym] = atMs
        monthUse.getOrPut(ym) { DoubleArray(EnergyItems.COUNT) { Double.NaN } }[k] = use
        monthRead.getOrPut(ym) { DoubleArray(EnergyItems.COUNT) { Double.NaN } }[k] = read
        changes++
    }
    fun monthReceivedAt(ym: Int): Long = monthAt[ym] ?: 0L
    /** The server had nothing for month ym (before the meters' history begins): kept so it is not asked again. */
    fun setMonthEmpty(ym: Int, atMs: Long = System.currentTimeMillis()) {
        monthAt[ym] = atMs
        monthUse.getOrPut(ym) { DoubleArray(EnergyItems.COUNT) { Double.NaN } }
        monthRead.getOrPut(ym) { DoubleArray(EnergyItems.COUNT) { Double.NaN } }
    }
    /** Month ym has to be asked for: nothing held, or its figures were received before it ended (then they are the
     *  use up to that day, not the month's: "last month" would stay at the day this month's figures were asked). */
    fun needsMonth(ym: Int, nowMs: Long): Boolean {
        if (monthRead[ym] == null) return true
        val end = java.util.Calendar.getInstance().apply { clear(); set(ym / 100, ym % 100, 1) }.timeInMillis   // the next month's start
        return nowMs >= end && (monthAt[ym] ?: 0L) < end
    }
    fun newestDay(): Int = if (days.isEmpty()) 0 else days.lastKey()

    /** Meter k this month as of nowMs (local time). null: nothing read this month. */
    fun month(k: Int, nowMs: Long): MonthChart? {
        val cal = java.util.Calendar.getInstance().apply { timeInMillis = nowMs }
        val y = cal.get(java.util.Calendar.YEAR); val m = cal.get(java.util.Calendar.MONTH) + 1; val today = cal.get(java.util.Calendar.DAY_OF_MONTH)
        val dim = cal.getActualMaximum(java.util.Calendar.DAY_OF_MONTH)
        val ym = y * 100 + m
        cal.set(java.util.Calendar.DAY_OF_MONTH, 1); cal.set(java.util.Calendar.HOUR_OF_DAY, 0); cal.set(java.util.Calendar.MINUTE, 0)
        cal.set(java.util.Calendar.SECOND, 0); cal.set(java.util.Calendar.MILLISECOND, 0)
        val monthStartS = cal.timeInMillis / 1000
        // the month's start: last month's final reading = this month's server reading - this month's use
        val fromServer = (monthRead[ym]?.get(k) ?: Double.NaN) - (monthUse[ym]?.get(k) ?: Double.NaN)
        val xs = ArrayList<Float>(); val vs = ArrayList<Double>()
        if (!fromServer.isNaN()) { xs += 0f; vs += fromServer }
        for (d in 1..today) {
            val v = days[ym * 100 + d]?.get(k) ?: continue
            if (v.isNaN()) continue
            if (xs.isNotEmpty() && xs.last() == (d - 1).toFloat()) { vs[vs.size - 1] = v; continue }   // day 1: the reading itself
            xs += (d - 1).toFloat(); vs += v
        }
        val last = samples.lastOrNull { it.at >= monthStartS && !it.v[k].isNaN() }
        if (last != null) {
            val x = ((last.at - monthStartS) / 86400.0).toFloat()
            if (xs.isEmpty() || x > xs.last()) { xs += x; vs += last.v[k] }
        }
        if (xs.isEmpty()) return null
        val startKnown = xs[0] == 0f
        val base = vs[0]
        // the line from the server's start value to the first day reading is drawn straight: "estimated"
        val firstReal = if (!fromServer.isNaN() && days[ym * 100 + 1]?.get(k)?.isNaN() != false) xs.getOrElse(1) { 0f } else 0f
        // daily average over the last 7 days (day-start readings, also from last month): (newest - oldest) / days apart
        var newestV = Double.NaN; var newestI = 0; var oldestV = Double.NaN; var oldestI = 0
        val c2 = java.util.Calendar.getInstance().apply { timeInMillis = nowMs }
        for (i in 0..7) {
            if (i > 0) c2.add(java.util.Calendar.DAY_OF_MONTH, -1)
            val key = c2.get(java.util.Calendar.YEAR) * 10000 + (c2.get(java.util.Calendar.MONTH) + 1) * 100 + c2.get(java.util.Calendar.DAY_OF_MONTH)
            val v = days[key]?.get(k) ?: continue
            if (v.isNaN()) continue
            if (newestV.isNaN()) { newestV = v; newestI = i } else { oldestV = v; oldestI = i }
        }
        val span = oldestI - newestI
        // a reading that went down (a meter changed or reset) gives no rate
        val avg = if (!oldestV.isNaN() && span >= 2 && newestV >= oldestV) (newestV - oldestV) / span else Double.NaN
        val nowX = xs.last()
        // (without the month's start the use so far is not known, so neither is its end)
        val forecast = if (avg.isNaN() || !startKnown) Double.NaN else vs.last() - base + avg * (dim - nowX)
        val ly = if (m == 1) (y - 1) * 100 + 12 else ym - 1
        return MonthChart(dim, xs.toFloatArray(), DoubleArray(vs.size) { vs[it] - base }, startKnown, firstReal, avg, forecast,
            monthUse[ly]?.get(k) ?: Double.NaN)
    }
}

/** This month's running use of one meter: x = days since the 1st 00:00, y = use since then (or since the first
 *  reading when !startKnown). estimatedTo: x up to which the line only joins the start value to the first day reading.
 *  dailyAvg: last 7 days' average per day (NaN: under 2 days of readings); forecast: use at the month's end. */
class MonthChart(val days: Int, val xs: FloatArray, val ys: DoubleArray, val startKnown: Boolean, val estimatedTo: Float,
                 val dailyAvg: Double, val forecast: Double, val lastMonth: Double)

object EnergyLines {
    private val NUMBER = Regex("""-?[0-9]{1,9}(\.[0-9]{1,6})?""")
    private val ITEM = "EGWHT"
    /** EDAY|S|<yyyymmdd>|<E>|<G>|<W>|<H>|<T> -> (yyyymmdd, values). */
    fun day(line: String): Pair<Int, DoubleArray>? {
        val f = line.split('|')
        if (f.size != 3 + EnergyItems.COUNT || f[0] != "EDAY" || f[1] != "S" || f[2].length != 8 || !f[2].all(Char::isDigit)) return null
        val ymd = f[2].toInt()
        if (ymd / 10000 < 2023 || ymd / 100 % 100 !in 1..12 || ymd % 100 !in 1..31) return null
        val v = DoubleArray(EnergyItems.COUNT)
        for (k in v.indices) { val s = f[3 + k]; v[k] = when { s == "-" -> Double.NaN; NUMBER.matches(s) -> s.toDouble(); else -> return null } }
        return ymd to v
    }
    /** ENERGY|<yyyymm>|<E|G|W|H|T>|<use>|<reading>|<unit> -> (yyyymm, item, use, reading). */
    fun month(line: String): EnergyMonthLine? {
        val f = line.split('|')
        if (f.size != 6 || f[0] != "ENERGY" || f[1].length != 6 || !f[1].all(Char::isDigit) || f[2].length != 1) return null
        val k = ITEM.indexOf(f[2][0]); if (k < 0) return null
        if (!NUMBER.matches(f[3]) || !NUMBER.matches(f[4])) return null
        return EnergyMonthLine(f[1].toInt(), k, f[3].toDouble(), f[4].toDouble())
    }
}
data class EnergyMonthLine(val ym: Int, val item: Int, val use: Double, val read: Double)
