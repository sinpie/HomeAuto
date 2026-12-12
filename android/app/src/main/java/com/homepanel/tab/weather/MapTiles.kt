package com.homepanel.tab.weather

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Rect
import android.util.LruCache
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.Executors
import kotlin.math.PI
import kotlin.math.atan
import kotlin.math.ln
import kotlin.math.min
import kotlin.math.sin

// Map tiles for the location picker (port of HomePanel/geo_map.cpp): Esri World_Street_Map up to level 13, World_Imagery
// above (the street map has no data deeper in Korea), with the road and place-name label layers (up to level 14, deeper
// levels scale the level-14 label tile) drawn on the imagery. Downloads run on a small pool; finished tiles are kept in
// an LRU cache and `onTile` is called (any thread) so the screen can redraw.
const val MAP_MIN_ZOOM = 5
const val MAP_MAX_ZOOM = 17
const val MAP_STREET_MAX_ZOOM = 13
private const val LABEL_MAX_ZOOM = 14
private const val TILE = 256
private val LABEL_LAYERS = listOf("Reference/World_Transportation", "Reference/World_Boundaries_and_Places")
private const val BASE = "https://server.arcgisonline.com/ArcGIS/rest/services/"

fun mapWorldPixel(lat: Double, lon: Double, zoom: Int): Pair<Double, Double> {
    val n = TILE * (1 shl zoom).toDouble(); val s = sin(lat * PI / 180)
    return (lon + 180) / 360 * n to (0.5 - ln((1 + s) / (1 - s)) / (4 * PI)) * n
}
fun mapLatLon(px: Double, py: Double, zoom: Int): Pair<Double, Double> {
    val n = TILE * (1 shl zoom).toDouble()
    val lat = atan(Math.sinh(PI * (1 - 2 * py / n))) * 180 / PI
    return lat to px / n * 360 - 180
}

class MapTiles(private val onTile: () -> Unit) {
    private val cache = object : LruCache<Long, Bitmap>(48 * 1024 * 1024) { override fun sizeOf(key: Long, value: Bitmap) = value.byteCount }
    private val labels = LruCache<String, Any>(64)   // key "k|z|x|y" -> Bitmap or EMPTY
    private val pending = HashSet<Long>()
    private val failedAt = HashMap<Long, Long>()
    private val pool = Executors.newFixedThreadPool(3) { r -> Thread(r, "map").apply { isDaemon = true } }
    @Volatile var error = ""; private set
    private object EMPTY
    /** The picker closed: its tiles (up to ~65 MB) are not kept for the weeks until it opens again. */
    fun release() { synchronized(pending) { ++round }; cache.evictAll(); labels.evictAll() }
    @Volatile private var round = 0   // a download of an earlier round is not kept (it would fill the released cache)

    private fun key(z: Int, x: Int, y: Int) = (z.toLong() shl 48) or (x.toLong() shl 24) or y.toLong()

    /** The tile if loaded; otherwise starts its download (unless one is under way or failed in the last 10 s). */
    fun tile(z: Int, x: Int, y: Int): Bitmap? {
        val k = key(z, x, y)
        cache.get(k)?.let { return it }
        synchronized(pending) {
            if (k in pending) return null
            failedAt[k]?.let { if (System.currentTimeMillis() - it < 10000) return null }
            pending += k
        }
        val r = round
        pool.execute {
            val b = if (r != round) null else try { fetch(z, x, y, r) } catch (_: Throwable) { null }   // out of memory while decoding too: the tile must leave `pending`
            synchronized(pending) { pending -= k; if (r != round) failedAt.remove(k) else if (b == null) failedAt[k] = System.currentTimeMillis() else failedAt.remove(k) }
            if (b != null) synchronized(pending) { if (r == round) { cache.put(k, b); error = "" } }
            onTile()
        }
        return null
    }
    /** The tile if it is already in the cache (no download). */
    fun cached(z: Int, x: Int, y: Int): Bitmap? = cache.get(key(z, x, y))
    /** Downloads under way (the picker shows a spinner). */
    fun busy() = synchronized(pending) { pending.isNotEmpty() }

    private val lastCode = ThreadLocal.withInitial { 0 }   // per download thread (three run at once)
    private fun download(url: String): ByteArray? {
        val c = URL(url).openConnection() as HttpURLConnection
        c.connectTimeout = 8000; c.readTimeout = 8000
        c.setRequestProperty("User-Agent", "HomePanel/1.0 (Android wall panel)")
        return try {
            val code = c.responseCode
            lastCode.set(code)
            if (code == 404) { null }
            else if (code != 200) { error = "지도 서버 오류 ($code)"; null }
            else c.inputStream.use { readCapped(it, 2 * 1024 * 1024) }
        } catch (e: Exception) { lastCode.set(-1); error = "지도 연결 실패"; null } finally { c.disconnect() }
    }

    private fun fetch(z: Int, x: Int, y: Int, r: Int): Bitmap? {
        val satellite = z > MAP_STREET_MAX_ZOOM
        val bytes = download("$BASE${if (satellite) "World_Imagery" else "World_Street_Map"}/MapServer/tile/$z/$y/$x") ?: return null
        // RGB 565 like the panel's own screen: half the memory (twice the tiles in the cache), labels still blend onto it
        val opts = BitmapFactory.Options().apply { inMutable = true; inPreferredConfig = Bitmap.Config.RGB_565 }
        val base = BitmapFactory.decodeByteArray(bytes, 0, bytes.size, opts) ?: run { error = "지도 해독 실패"; return null }
        if (!satellite) return base
        val lz = min(z, LABEL_MAX_ZOOM); val shift = z - lz
        val px = x shr shift; val py = y shr shift
        val subX = x and ((1 shl shift) - 1); val subY = y and ((1 shl shift) - 1)
        val canvas = Canvas(base)
        val paint = Paint(Paint.FILTER_BITMAP_FLAG)
        for (k in LABEL_LAYERS.indices) {   // a missing label layer still leaves a usable tile
            val lk = "$k|$lz|$px|$py"
            var label = labels.get(lk)
            if (label == null) {
                val b = download("$BASE${LABEL_LAYERS[k]}/MapServer/tile/$lz/$py/$px")
                label = b?.let { BitmapFactory.decodeByteArray(it, 0, it.size) } ?: if (lastCode.get() == 404) EMPTY else null
                if (label != null) synchronized(pending) { if (r == round) labels.put(lk, label) }
            }
            if (label is Bitmap) {
                val part = TILE shr shift
                canvas.drawBitmap(label, Rect(subX * part, subY * part, (subX + 1) * part, (subY + 1) * part), Rect(0, 0, TILE, TILE), paint)
            }
        }
        return base
    }
}

