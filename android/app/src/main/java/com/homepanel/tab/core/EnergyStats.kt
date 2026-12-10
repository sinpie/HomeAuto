package com.homepanel.tab.core

import java.util.Calendar

// Figures for the energy report (user request 2026-12-11: daily, monthly, yearly and seasonal views, this month's
// forecast, comparisons). Everything is computed from what EnergyLog holds: the readings (ELOG), the day starts
// (EDAY) and the server's month figures (ENERGY, kept on the tablet for up to 36 months). A value that is not known
// is NaN and is drawn as "—": nothing is filled in or guessed, and a use that would be negative (a meter changed or
// reset) is not known either.

/** One day's use (NaN: not known). partial: today, counted up to the newest reading. */
class DayUse(val ymd: Int, val use: Double, val partial: Boolean = false) {
    val day get() = ymd % 100
    val month get() = ymd / 100 % 100
    /** 1 = Sunday .. 7 = Saturday (Calendar.DAY_OF_WEEK) */
    val weekday: Int get() = Calendar.getInstance().apply { clear(); set(ymd / 10000, ymd / 100 % 100 - 1, ymd % 100) }.get(Calendar.DAY_OF_WEEK)
}
/** One month's use (NaN: not known). partial: the month under way, use so far. */
class MonthUse(val ym: Int, val use: Double, val partial: Boolean = false) {
    val year get() = ym / 100
    val month get() = ym % 100
}
class DailyStats(val days: List<DayUse>, val avg: Double, val max: DayUse?, val min: DayUse?,
                 val weekdayAvg: Double, val weekendAvg: Double, val byWeekday: DoubleArray /* index 0 = Monday .. 6 = Sunday */)
class YearUse(val year: Int, val use: Double, val months: Int, val partial: Boolean)
/** season: 0 spring (Mar-May), 1 summer (Jun-Aug), 2 autumn (Sep-Nov), 3 winter (Dec-Feb, named by December's year). */
class SeasonUse(val year: Int, val season: Int, val use: Double, val months: Int)
class MonthlyStats(val months: List<MonthUse>, val prevYear: DoubleArray /* the same month a year before, per entry */,
                   val sum12: Double, val avg12: Double, val max: MonthUse?, val min: MonthUse?,
                   val vsLastMonth: Double /* this month's forecast or last full month vs the one before, ratio - 1 */,
                   val vsLastYear: Double  /* last full month vs the same month a year before, ratio - 1 */)

object EnergyStats {
    val SEASONS = listOf("봄", "여름", "가을", "겨울")
    val WEEKDAYS_MON = listOf("월", "화", "수", "목", "금", "토", "일")

    private fun ymd(c: Calendar) = c.get(Calendar.YEAR) * 10000 + (c.get(Calendar.MONTH) + 1) * 100 + c.get(Calendar.DAY_OF_MONTH)
    fun prevMonth(ym: Int) = if (ym % 100 == 1) (ym / 100 - 1) * 100 + 12 else ym - 1
    fun addMonths(ym: Int, n: Int): Int { val t = (ym / 100) * 12 + (ym % 100 - 1) + n; return (t / 12) * 100 + t % 12 + 1 }
    private fun mean(v: List<Double>) = if (v.isEmpty()) Double.NaN else v.sum() / v.size

    /** Whether meter k is posted once a day: (every change since midnight came within the first hour, and that is
     *  settled). Settled as false by a change later in the day; as true once six hours of readings show only the
     *  early change. */
    fun postedDaily(log: EnergyLog, k: Int, midnight: Long, nowS: Long): Pair<Boolean, Boolean> {
        var prev = Double.NaN; var early = false; var lastAt = 0L
        for (s in log.samples) {
            val v = s.v[k]
            if (v.isNaN()) continue
            if (s.at >= midnight && !prev.isNaN() && v != prev) { if (s.at - midnight > 3600) return false to true; early = true }
            prev = v; lastAt = s.at
        }
        return early to (early && lastAt - midnight >= 6 * 3600)
    }
    /** The last n days up to today, oldest first. A day's use = the next day's start - its own start; today's = the
     *  newest reading - today's start. */
    fun daily(log: EnergyLog, k: Int, nowMs: Long, n: Int, posted: Boolean = false): DailyStats {
        val c = Calendar.getInstance().apply { timeInMillis = nowMs }
        val today = ymd(c)
        val todayUse = log.view(k, SkyCache.localMidnight(nowMs / 1000), log.days[today]?.get(k) ?: Double.NaN)?.today ?: Double.NaN   // as the summary shows it
        val out = ArrayList<DayUse>(n)
        c.add(Calendar.DAY_OF_MONTH, -(n - 1))
        for (i in 0 until n) {
            val d = ymd(c)
            val start = log.days[d]?.get(k) ?: Double.NaN
            c.add(Calendar.DAY_OF_MONTH, 1)
            // posted once a day just after midnight: what arrives on a day is the day before's use, so each day
            // takes the next day's difference, yesterday takes today's and today has none yet
            val use = if (posted) {
                if (d == today) Double.NaN else {
                    val next = log.days[ymd(c)]?.get(k) ?: Double.NaN
                    c.add(Calendar.DAY_OF_MONTH, 1); val after = ymd(c); c.add(Calendar.DAY_OF_MONTH, -1)
                    if (ymd(c) == today) todayUse else (log.days[after]?.get(k) ?: Double.NaN) - next
                }
            } else if (d == today) todayUse else (log.days[ymd(c)]?.get(k) ?: Double.NaN) - start
            out += DayUse(d, if (use.isNaN() || use < 0) Double.NaN else use, d == today)
        }
        val full = out.filter { !it.partial && !it.use.isNaN() }
        val byWd = DoubleArray(7) { i -> mean(full.filter { (it.weekday + 5) % 7 == i }.map { it.use }) }
        return DailyStats(out, mean(full.map { it.use }), full.maxByOrNull { it.use }, full.minByOrNull { it.use },
            mean(full.filter { it.weekday in 2..6 }.map { it.use }), mean(full.filter { it.weekday == 1 || it.weekday == 7 }.map { it.use }), byWd)
    }

    /** The month under way: its use so far (from the readings when its start is known, else the server's figure). */
    fun monthSoFar(log: EnergyLog, k: Int, nowMs: Long): Double {
        val ch = log.month(k, nowMs)
        if (ch != null && ch.startKnown && ch.xs.last() > 0f && ch.ys.last() >= 0) return ch.ys.last()   // a reading after the month's start
        val c = Calendar.getInstance().apply { timeInMillis = nowMs }
        return log.monthUse[c.get(Calendar.YEAR) * 100 + c.get(Calendar.MONTH) + 1]?.get(k) ?: Double.NaN
    }
    /** This month's use at its end, and whether it is the simple estimate. From the last 7 days' average
     *  (EnergyLog.month) when the day starts are there; else, once two days of the month have passed, the use so far
     *  stretched over the whole month at the same pace (simple = true). NaN when neither is known. */
    fun forecast(log: EnergyLog, k: Int, nowMs: Long): Pair<Double, Boolean> {
        val f = log.month(k, nowMs)?.forecast ?: Double.NaN
        if (!f.isNaN()) return f to false
        val soFar = monthSoFar(log, k, nowMs)
        val c = Calendar.getInstance().apply { timeInMillis = nowMs }
        val days = c.getActualMaximum(Calendar.DAY_OF_MONTH)
        val elapsed = (c.get(Calendar.DAY_OF_MONTH) - 1) + (c.get(Calendar.HOUR_OF_DAY) * 60 + c.get(Calendar.MINUTE)) / 1440.0
        if (soFar.isNaN() || soFar <= 0 || elapsed < 2.0) return Double.NaN to true
        return soFar * days / elapsed to true
    }
    /** Use of month ym (a past month: the server's figure). */
    fun monthUse(log: EnergyLog, k: Int, ym: Int): Double = (log.monthUse[ym]?.get(k) ?: Double.NaN).let { if (it < 0) Double.NaN else it }

    /** The last n months up to the one under way, oldest first. */
    fun monthly(log: EnergyLog, k: Int, nowMs: Long, n: Int): MonthlyStats {
        val c = Calendar.getInstance().apply { timeInMillis = nowMs }
        val cur = c.get(Calendar.YEAR) * 100 + c.get(Calendar.MONTH) + 1
        val out = ArrayList<MonthUse>(n)
        for (i in n - 1 downTo 0) {
            val ym = addMonths(cur, -i)
            out += if (ym == cur) MonthUse(ym, monthSoFar(log, k, nowMs), true) else MonthUse(ym, monthUse(log, k, ym))
        }
        val prev = DoubleArray(n) { monthUse(log, k, addMonths(out[it].ym, -12)) }
        val full = out.filter { !it.partial && !it.use.isNaN() }.takeLast(12)
        val sum12 = if (full.size == 12) full.sumOf { it.use } else Double.NaN
        val last = monthUse(log, k, addMonths(cur, -1)); val before = monthUse(log, k, addMonths(cur, -2))
        val lastYear = monthUse(log, k, addMonths(cur, -13))
        fun ratio(a: Double, b: Double) = if (a.isNaN() || b.isNaN() || b <= 0) Double.NaN else a / b - 1
        return MonthlyStats(out, prev, sum12, mean(full.map { it.use }), full.maxByOrNull { it.use }, full.minByOrNull { it.use },
            ratio(last, before), ratio(last, lastYear))
    }

    /** Calendar years with at least one known month, oldest first; the year under way is partial. */
    fun yearly(log: EnergyLog, k: Int, nowMs: Long, years: Int): List<YearUse> {
        val c = Calendar.getInstance().apply { timeInMillis = nowMs }
        val y = c.get(Calendar.YEAR); val m = c.get(Calendar.MONTH) + 1
        val out = ArrayList<YearUse>()
        for (yy in y - years + 1..y) {
            var sum = 0.0; var n = 0
            for (mm in 1..12) {
                val u = if (yy == y && mm == m) monthSoFar(log, k, nowMs) else if (yy == y && mm > m) Double.NaN else monthUse(log, k, yy * 100 + mm)
                if (!u.isNaN()) { sum += u; n++ }
            }
            if (n > 0) out += YearUse(yy, sum, n, yy == y || n < 12)
        }
        return out
    }
    /** January .. the last finished month, this year and last year (the month under way is left out of both, so the
     *  two cover the same months). NaN when a month of it is not known, or in January. */
    fun yearToLastMonth(log: EnergyLog, k: Int, nowMs: Long): Pair<Double, Double> {
        val c = Calendar.getInstance().apply { timeInMillis = nowMs }
        val y = c.get(Calendar.YEAR); val m = c.get(Calendar.MONTH) + 1
        fun sum(yy: Int): Double { if (m == 1) return Double.NaN; var t = 0.0
            for (mm in 1 until m) { val u = monthUse(log, k, yy * 100 + mm); if (u.isNaN()) return Double.NaN; t += u }
            return t }
        return sum(y) to sum(y - 1)
    }

    /** The season of month m (1..12) and the year it is named by (January and February belong to the winter before). */
    fun seasonOf(ym: Int): Pair<Int, Int> {
        val m = ym % 100; val y = ym / 100
        return when (m) { in 3..5 -> y to 0; in 6..8 -> y to 1; in 9..11 -> y to 2; 12 -> y to 3; else -> (y - 1) to 3 }
    }
    /** The last n seasons up to the one under way, oldest first (a season with no known month has NaN). */
    fun seasons(log: EnergyLog, k: Int, nowMs: Long, n: Int): List<SeasonUse> {
        val c = Calendar.getInstance().apply { timeInMillis = nowMs }
        val cur = c.get(Calendar.YEAR) * 100 + c.get(Calendar.MONTH) + 1
        var (y, s) = seasonOf(cur)
        val out = ArrayList<SeasonUse>()
        repeat(n) {
            val months = when (s) { 0 -> listOf(y * 100 + 3, y * 100 + 4, y * 100 + 5); 1 -> listOf(y * 100 + 6, y * 100 + 7, y * 100 + 8)
                2 -> listOf(y * 100 + 9, y * 100 + 10, y * 100 + 11); else -> listOf(y * 100 + 12, (y + 1) * 100 + 1, (y + 1) * 100 + 2) }
            var sum = 0.0; var cnt = 0
            for (ym in months) {
                val u = if (ym == cur) monthSoFar(log, k, nowMs) else if (ym > cur) Double.NaN else monthUse(log, k, ym)
                if (!u.isNaN()) { sum += u; cnt++ }
            }
            out.add(0, SeasonUse(y, s, if (cnt > 0) sum else Double.NaN, cnt))
            if (s == 0) { s = 3; y -= 1 } else s -= 1
        }
        return out
    }

    // ---------- the month figures kept on the tablet ----------
    /** One line per month and meter: yyyymm|k|use|reading|received ms. Empty months (asked, the server had nothing)
     *  are kept as yyyymm|-|||<ms> so they are not asked again. */
    fun monthsText(log: EnergyLog): String {
        val sb = StringBuilder()
        for (ym in log.monthRead.keys.sorted()) {
            val at = log.monthReceivedAt(ym)
            val use = log.monthUse[ym]; val read = log.monthRead[ym]
            var any = false
            for (k in 0 until EnergyItems.COUNT) {
                val u = use?.get(k) ?: Double.NaN; val r = read?.get(k) ?: Double.NaN
                if (u.isNaN() && r.isNaN()) continue
                sb.append(ym).append('|').append(k).append('|').append(if (u.isNaN()) "" else u.toString()).append('|')
                    .append(if (r.isNaN()) "" else r.toString()).append('|').append(at).append('\n')
                any = true
            }
            if (!any) sb.append(ym).append("|-|||").append(at).append('\n')
        }
        return sb.toString()
    }
    /** Reads monthsText back; lines that do not parse are skipped. Returns the number of months read. */
    fun loadMonths(log: EnergyLog, text: String): Int {
        val seen = HashSet<Int>()
        for (line in text.lineSequence()) {
            val f = line.split('|')
            if (f.size != 5) continue
            val ym = f[0].toIntOrNull() ?: continue
            val at = f[4].toLongOrNull() ?: continue
            if (ym / 100 !in 2000..2200 || ym % 100 !in 1..12) continue
            if (f[1] == "-") { log.setMonthEmpty(ym, at); seen += ym; continue }
            val k = f[1].toIntOrNull()?.takeIf { it in 0 until EnergyItems.COUNT } ?: continue
            log.setMonth(ym, k, f[2].toDoubleOrNull() ?: Double.NaN, f[3].toDoubleOrNull() ?: Double.NaN, at)
            seen += ym
        }
        return seen.size
    }
}
