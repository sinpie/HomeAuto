package com.homepanel.tab.weather

import com.homepanel.tab.link.NetworkInfo
import com.homepanel.tab.link.nowMs
import org.json.JSONArray
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.net.URLEncoder
import java.util.Calendar
import kotlin.math.roundToInt

// Internet weather and location (port of HomePanel/weather.cpp):
//  - Location: picked on the panel (saved) -> configured place -> estimated from the public IP (ip-api.com, often
//    only the ISP's city), rounded to ~1 km.
//  - Weather: Open-Meteo forecast, ECMWF IFS model (best_match picked JMA in Korea, 2~3 °C off the services the
//    user compared with); ECMWF has no UV, so UV comes from a second, default-model request. Every 30 minutes,
//    retries 2 -> 30 minutes after failures.
//  - Place names and search: OpenStreetMap Nominatim (one request per change / search, as its policy asks).
//  - Time: the tablet's own clock and time zone (Android keeps them; the panel used NTP).

const val WX_HOURS = 48   // hourly values from today 00:00 local time
const val WX_DAYS = 7

data class WeatherHour(val temp: Int, val code: Int, val pop: Int)
data class WeatherDay(val month: Int, val day: Int, val weekday: Int, val code: Int, val tmax: Int, val tmin: Int,
                      val pop: Int, val sunrise: Int, val sunset: Int, val uv: Int /* 255 unknown */)
data class WeatherData(
    val valid: Boolean = false,
    val fetchedAt: Long = 0,          // nowMs() of the last successful update
    val firstNoon: Long = 0,          // epoch seconds of local noon of days[0]: hours[0] is that day's 00:00
    val place: String = "",
    val lat: Double = 0.0, val lon: Double = 0.0,
    val temp: Double = 0.0, val feels: Double = 0.0, val wind: Double = 0.0,
    val humidity: Int = 0, val code: Int = 0, val isDay: Boolean = true,
    val hours: List<WeatherHour> = emptyList(),
    val days: List<WeatherDay> = emptyList(),
)
enum class WeatherState { WAIT_NETWORK, LOCATING, FETCHING, READY, ERROR }
data class PlaceResult(val name: String, val lat: Double, val lon: Double)
enum class SearchState { IDLE, BUSY, DONE, FAILED }

/** Saved and configured location (SharedPreferences on Android). */
interface LocationStore {
    fun saved(): Triple<Double, Double, String>?
    fun save(lat: Double, lon: Double, place: String)
    fun configured(): Triple<Double, Double, String>?   // local_config equivalent, null when not set
}

/** Work the weather thread does for the sky (astro package); kept apart so the weather can be tested alone. */
interface SkyWork {
    fun update(lat: Double, lon: Double, located: Boolean, forecastTried: Boolean)
}

class Weather(private val net: NetworkInfo, private val store: LocationStore) {
    companion object {
        const val REFRESH_MS = 30L * 60 * 1000
        const val RETRY_MS = 2L * 60 * 1000
        const val USER_AGENT = "HomePanel/1.0 (Android wall panel)"

        fun text(code: Int): String = when {
            code == 0 -> "맑음"; code == 1 -> "대체로 맑음"; code == 2 -> "구름 조금"; code == 3 -> "흐림"
            code == 45 || code == 48 -> "안개"
            code in 51..57 -> "이슬비"; code in 61..67 -> "비"; code in 71..77 -> "눈"
            code in 80..82 -> "소나기"; code == 85 || code == 86 -> "눈 소나기"; code >= 95 -> "뇌우"
            else -> "알 수 없음"
        }
        fun severity(code: Int): Int = when {   // higher = worse, for summaries
            code >= 95 -> 8
            code in 71..86 && code !in 80..82 -> 7
            code in 61..67 || code in 80..82 -> 6
            code in 51..57 -> 5
            code == 45 || code == 48 -> 4
            else -> code
        }
        private fun minutesOf(iso: String) = iso.substring(11, 13).toInt() * 60 + iso.substring(14, 16).toInt()   // "YYYY-MM-DDTHH:MM"
        private fun round2(v: Double) = (v * 100).roundToInt() / 100.0

        /** Parses Open-Meteo's forecast JSON (fields as requested in fetch()). Public for tests. */
        fun parseForecast(body: String, lat: Double, lon: Double, place: String, now: Long): WeatherData? {
            val o = JSONObject(body)
            val cur = o.optJSONObject("current") ?: return null
            val hourly = o.optJSONObject("hourly") ?: return null
            val daily = o.optJSONObject("daily") ?: return null
            if (cur.isNull("temperature_2m")) return null
            fun JSONArray?.nums(): List<Double> {   // null keeps the previous value
                if (this == null) return emptyList()
                var last = 0.0
                return List(length()) { i -> if (isNull(i)) last else getDouble(i).also { last = it } }
            }
            val t = hourly.optJSONArray("temperature_2m").nums().take(WX_HOURS)
            val c = hourly.optJSONArray("weather_code").nums()
            val pr = hourly.optJSONArray("precipitation_probability").nums()
            val hours = t.indices.map { WeatherHour(t[it].roundToInt(), c.getOrElse(it) { 0.0 }.toInt(), pr.getOrElse(it) { 0.0 }.toInt()) }
            val dates = daily.optJSONArray("time") ?: return null
            val dc = daily.optJSONArray("weather_code").nums(); val dmax = daily.optJSONArray("temperature_2m_max").nums()
            val dmin = daily.optJSONArray("temperature_2m_min").nums(); val dp = daily.optJSONArray("precipitation_probability_max").nums()
            val uvArr = daily.optJSONArray("uv_index_max")
            val rise = daily.optJSONArray("sunrise"); val set = daily.optJSONArray("sunset")
            var firstNoon = 0L
            val days = (0 until minOf(dates.length(), WX_DAYS)).map { i ->
                val d = dates.getString(i)
                val cal = Calendar.getInstance().apply {
                    clear(); set(d.substring(0, 4).toInt(), d.substring(5, 7).toInt() - 1, d.substring(8, 10).toInt(), 12, 0, 0)
                }
                if (i == 0) firstNoon = cal.timeInMillis / 1000
                val uv = if (uvArr == null || uvArr.isNull(i)) 255 else uvArr.getDouble(i).roundToInt()   // ECMWF: null (unknown)
                WeatherDay(cal.get(Calendar.MONTH) + 1, cal.get(Calendar.DAY_OF_MONTH), cal.get(Calendar.DAY_OF_WEEK) - 1,
                    dc.getOrElse(i) { 0.0 }.toInt(), dmax.getOrElse(i) { 0.0 }.roundToInt(), dmin.getOrElse(i) { 0.0 }.roundToInt(),
                    dp.getOrElse(i) { 0.0 }.toInt(),
                    if (rise != null && i < rise.length()) minutesOf(rise.getString(i)) else 0,
                    if (set != null && i < set.length()) minutesOf(set.getString(i)) else 0, uv)
            }
            if (days.isEmpty() || hours.isEmpty()) return null   // a cut-off answer must not replace the forecast on screen
            return WeatherData(true, now, firstNoon, place, lat, lon,
                cur.getDouble("temperature_2m"), cur.optDouble("apparent_temperature", 0.0), cur.optDouble("wind_speed_10m", 0.0),
                cur.optDouble("relative_humidity_2m", 0.0).toInt(), cur.optDouble("weather_code", 0.0).toInt(),
                if (cur.isNull("is_day")) true else cur.optDouble("is_day", 1.0) > 0.5, hours, days)
        }

        /** "OO시 OO구" from a Nominatim reverse answer. Public for tests. */
        fun placeNameFrom(body: String): String? {
            val a = JSONObject(body).optJSONObject("address") ?: return null
            var city = listOf("city", "county", "province", "state").firstNotNullOfOrNull { a.optString(it).ifEmpty { null } } ?: ""
            val district = listOf("borough", "city_district", "town", "suburb", "village").firstNotNullOfOrNull { a.optString(it).ifEmpty { null } } ?: ""
            if (district.isNotEmpty()) for (s in listOf("특별자치시", "특별시", "광역시")) if (city.length > s.length && city.endsWith(s)) city = city.dropLast(s.length)
            val name = listOf(city, district).filter { it.isNotEmpty() }.joinToString(" ")
            return name.ifEmpty { null }
        }
    }

    private val lock = Object()
    @Volatile private var data = WeatherData()   // replaced whole under the lock; read without it by the thread
    @Volatile var state = WeatherState.WAIT_NETWORK; private set
    @Volatile var error = ""; private set
    private var lat = 0.0; private var lon = 0.0; private var place = ""
    var sky: SkyWork? = null

    // Requests from the UI (location picker), handled by the thread.
    private var searchQuery = ""; private var searchSeq = 0; @Volatile private var searchRequested = false
    private var searchState = SearchState.IDLE; private var searchResults = emptyList<PlaceResult>()
    @Volatile private var ipRequested = false; @Volatile private var ipKnown = false; @Volatile var ipFailed = false; private set
    private var ipLat = 0.0; private var ipLon = 0.0
    @Volatile private var newLocation = false; private var pickSeq = 0; private var picked = 0.0 to 0.0
    private var lastHttpCode = 0
    private var thread: Thread? = null

    fun begin() {
        val saved = store.saved()
        val configured = store.configured()
        synchronized(lock) {
            if (saved != null) { lat = saved.first; lon = saved.second; place = saved.third.ifEmpty { "%.3f, %.3f".format(lat, lon) } }
            else if (configured != null && configured.third.isNotEmpty()) { lat = round2(configured.first); lon = round2(configured.second); place = configured.third }
        }
        if (thread == null) thread = Thread({ task() }, "weather").apply { isDaemon = true; start() }
    }

    @Volatile private var configChanged = false
    /** A configured place pushed while running: used now unless a location was picked on the map (that one wins). */
    fun useConfigured() {
        if (store.saved() != null) return
        val c = store.configured() ?: return
        synchronized(lock) { lat = round2(c.first); lon = round2(c.second); place = c.third }
        configChanged = true
    }
    fun copy(): WeatherData = synchronized(lock) { data }
    fun location(): Triple<Double, Double, String> = synchronized(lock) { Triple(lat, lon, place) }
    fun setLocation(la: Double, lo: Double) = synchronized(lock) { picked = la to lo; ++pickSeq; newLocation = true }
    fun locationPending() = newLocation
    fun requestIpLocation() { ipFailed = false; ipRequested = true }
    fun ipLocation(): Pair<Double, Double>? = synchronized(lock) { if (ipKnown) ipLat to ipLon else null }
    fun search(query: String) = synchronized(lock) { searchQuery = query; ++searchSeq; searchState = SearchState.BUSY; searchRequested = true }
    fun searchResults(): Pair<SearchState, List<PlaceResult>> = synchronized(lock) { searchState to searchResults }

    private fun httpGet(url: String): String? {
        return try {
            val c = URL(url).openConnection() as HttpURLConnection
            c.connectTimeout = 8000; c.readTimeout = 10000
            c.setRequestProperty("User-Agent", USER_AGENT)
            c.instanceFollowRedirects = true
            lastHttpCode = c.responseCode
            if (lastHttpCode != 200) { c.disconnect(); return null }
            c.inputStream.use { String(readCapped(it, 512 * 1024) ?: return null, Charsets.UTF_8) }
        } catch (e: Exception) { lastHttpCode = -1; null }
    }
    private fun failure(what: String) = "$what ($lastHttpCode)"

    private fun ipLookup(report: Boolean): Triple<Double, Double, String>? {
        val body = httpGet("http://ip-api.com/json/?fields=status,city,regionName,lat,lon,offset")
        if (body == null) { if (report) error = failure("위치 조회 실패"); return null }
        return try {
            val o = JSONObject(body)
            if (o.optString("status") != "success" || !o.has("lat") || !o.has("lon")) { if (report) error = "위치 응답 오류"; return null }
            val city = o.optString("city"); val region = o.optString("regionName")
            Triple(o.getDouble("lat"), o.getDouble("lon"), listOf(city, region).filter { it.isNotEmpty() }.joinToString(", "))
        } catch (e: Exception) { if (report) error = "위치 응답 오류"; null }
    }
    private fun placeName(la: Double, lo: Double): String? {
        val body = httpGet("https://nominatim.openstreetmap.org/reverse?format=jsonv2&lat=%.3f&lon=%.3f&zoom=14&accept-language=ko".format(java.util.Locale.ROOT, la, lo)) ?: return null
        return try { placeNameFrom(body) } catch (e: Exception) { null }
    }
    private fun fetch(): Boolean {
        val (la, lo, pl) = synchronized(lock) { Triple(lat, lon, place) }
        val url = ("https://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f" +
            "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m,is_day" +
            "&hourly=temperature_2m,weather_code,precipitation_probability" +
            "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,sunrise,sunset,uv_index_max" +
            "&timezone=auto&forecast_days=7&wind_speed_unit=ms&models=ecmwf_ifs025").format(java.util.Locale.ROOT, la, lo)
        val body = httpGet(url) ?: run { error = failure("날씨 서버 연결 실패"); return false }
        var next = try { parseForecast(body, la, lo, pl, nowMs()) } catch (e: Exception) { null }
        if (next == null) { error = "날씨 응답 오류"; return false }
        // UV index from Open-Meteo's default model (small second request; 255 = unknown if it fails)
        httpGet("https://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f&daily=uv_index_max&timezone=auto&forecast_days=7".format(java.util.Locale.ROOT, la, lo))?.let { uvBody ->
            try {
                val uv = JSONObject(uvBody).getJSONObject("daily").getJSONArray("uv_index_max")
                next = next!!.copy(days = next!!.days.mapIndexed { i, d -> if (i < uv.length() && !uv.isNull(i)) d.copy(uv = maxOf(0.0, uv.getDouble(i)).roundToInt()) else d })
            } catch (_: Exception) {}
        }
        synchronized(lock) { data = next!! }
        return true
    }
    private fun runSearch() {
        val (q, seq) = synchronized(lock) { searchQuery to searchSeq }
        val body = httpGet("https://nominatim.openstreetmap.org/search?format=jsonv2&limit=4&accept-language=ko&q=" + URLEncoder.encode(q, "UTF-8"))
        val found = ArrayList<PlaceResult>()
        if (body != null) try {
            val a = JSONArray(body)
            for (i in 0 until minOf(4, a.length())) {
                val o = a.getJSONObject(i)
                val la = o.optString("lat").toDoubleOrNull(); val lo = o.optString("lon").toDoubleOrNull()
                if (la != null && lo != null) found.add(PlaceResult(o.optString("display_name"), la, lo))
            }
        } catch (_: Exception) {}
        synchronized(lock) {
            if (seq == searchSeq) { searchResults = found; searchState = if (body != null) SearchState.DONE else SearchState.FAILED }   // still the newest query
        }
    }

    private fun task() {
        var located = synchronized(lock) { place.isNotEmpty() }   // configured or saved location: no IP lookup
        var nextAt = 0L; var retryMs = RETRY_MS
        var fetchTried = false
        while (true) {
            try {
                val (la, lo) = synchronized(lock) { lat to lon }
                sky?.update(la, lo, la != 0.0 || lo != 0.0, data.valid || fetchTried)
                if (!net.up()) {
                    if (!data.valid) state = WeatherState.WAIT_NETWORK
                    synchronized(lock) { if (searchRequested) { searchRequested = false; searchState = SearchState.FAILED } }
                    if (ipRequested) { ipRequested = false; ipFailed = true }
                    Thread.sleep(2000); continue
                }
                if (searchRequested) { searchRequested = false; runSearch() }
                if (ipRequested) {
                    ipRequested = false
                    val r = ipLookup(false)   // quiet: keeps the weather card's message
                    synchronized(lock) { if (r != null) { ipLat = r.first; ipLon = r.second; ipKnown = true } }
                    ipFailed = r == null
                }
                if (newLocation) {
                    val (p, seq) = synchronized(lock) { picked to pickSeq }
                    val name = placeName(p.first, p.second) ?: "%.3f, %.3f".format(p.first, p.second)   // keeps the coordinates if the lookup fails
                    var saved = false
                    synchronized(lock) {
                        if (seq == pickSeq) { lat = p.first; lon = p.second; place = name; newLocation = false; saved = true }
                    }
                    if (!saved) continue   // a newer pick arrived: handle that one
                    store.save(p.first, p.second, name)
                    located = true
                    nextAt = nowMs()
                }
                if (configChanged) { configChanged = false; located = true; nextAt = nowMs() }
                if (nowMs() < nextAt) { Thread.sleep(500); continue }
                if (!located) {
                    state = WeatherState.LOCATING
                    val r = ipLookup(true)
                    if (r == null) { state = WeatherState.ERROR; nextAt = nowMs() + RETRY_MS; continue }
                    synchronized(lock) { lat = round2(r.first); lon = round2(r.second); place = r.third }   // ~1 km is enough for a forecast
                    located = true
                }
                state = WeatherState.FETCHING
                fetchTried = true   // the sky work may start even if this fails (server down)
                if (fetch()) { state = WeatherState.READY; error = ""; nextAt = nowMs() + REFRESH_MS; retryMs = RETRY_MS }
                else {
                    state = if (data.valid) WeatherState.READY else WeatherState.ERROR
                    nextAt = nowMs() + retryMs
                    retryMs = minOf(retryMs * 2, REFRESH_MS)
                }
            } catch (e: InterruptedException) { return }
            catch (e: Exception) { error = e.javaClass.simpleName; try { Thread.sleep(2000) } catch (_: InterruptedException) { return } }
        }
    }
}

/** All of input, or null if it is longer than max bytes (a hostile or broken server cannot fill the memory). */
fun readCapped(input: java.io.InputStream, max: Int): ByteArray? {
    val out = java.io.ByteArrayOutputStream(); val buf = ByteArray(8192)
    while (true) {
        val n = input.read(buf); if (n < 0) return out.toByteArray()
        if (out.size() + n > max) return null
        out.write(buf, 0, n)
    }
}
