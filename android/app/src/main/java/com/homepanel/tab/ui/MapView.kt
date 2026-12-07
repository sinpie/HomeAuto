package com.homepanel.tab.ui

import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import com.homepanel.tab.core.PanelController
import com.homepanel.tab.weather.MAP_MAX_ZOOM
import com.homepanel.tab.weather.MAP_MIN_ZOOM
import com.homepanel.tab.weather.MapTiles
import com.homepanel.tab.weather.SearchState
import com.homepanel.tab.weather.mapLatLon
import com.homepanel.tab.weather.mapWorldPixel
import kotlin.math.floor
import kotlin.math.roundToInt

// The location picker (HomePanel/app.cpp drawPicker / pickerTap / pickerTouch): a map to drag and pinch, a pin at the
// centre, OK takes the centre. The search uses the Android keyboard (the panel has its own on-screen keyboard).
// Tiles are drawn at 256 dp (the panel draws them 1:1 on its own screen).
class MapView(private val tiles: MapTiles) {
    var zoom = 13; private set
    private var cx = 0.0; private var cy = 0.0          // map centre in world pixels at `zoom`
    var moved = false; private set
    var waitIp = false; private set
    var searchOpen by mutableStateOf(false); private set
    var query by mutableStateOf("")
    /** Where the search text field goes (design coordinates), while the search is open. */
    var searchField: Rect? = null; private set
    private var portrait = false
    private var tilePx = 256f   // tile size on screen (device px)

    fun setDensity(density: Float) { tilePx = 256f * density }

    fun open(c: PanelController) {
        val s = c.pickerStart ?: Triple(37.5665, 126.978, 11)
        // Saved location: stay there (OK without moving keeps it, the location is shared); nothing saved: go to the IP estimate.
        zoom = s.third; moved = false; waitIp = c.pickerWaitIp; searchOpen = false; query = ""
        center(s.first, s.second)
    }
    private fun normalize() {
        val world = 256.0 * (1 shl zoom)
        cx = ((cx % world) + world) % world
        cy = cy.coerceIn(0.0, world - 1)
    }
    fun center(lat: Double, lon: Double) {
        val (x, y) = mapWorldPixel(lat.coerceIn(-85.0, 85.0), lon, zoom)
        cx = x; cy = y; normalize()
    }
    fun centerLatLon(): Pair<Double, Double> = mapLatLon(cx, cy, zoom)

    // ---- gestures (device pixels) ----
    fun drag(dx: Float, dy: Float) {
        val k = tilePx / 256f
        cx -= dx / k; cy -= dy / k; normalize()
        moved = true; waitIp = false
    }
    /** One map level per 1.5x pinch, around the fingers' midpoint (device px relative to the view centre). */
    fun zoomAt(d: Int, ox: Float, oy: Float) {
        val z = (zoom + d).coerceIn(MAP_MIN_ZOOM, MAP_MAX_ZOOM)
        if (z == zoom) return
        val k = tilePx / 256f
        val mx = ox / k; val my = oy / k
        val f = Math.scalb(1.0, z - zoom)
        cx = (cx + mx) * f - mx; cy = (cy + my) * f - my; zoom = z; normalize()
        moved = true; waitIp = false
    }
    private fun zoomStep(d: Int) {
        val z = (zoom + d).coerceIn(MAP_MIN_ZOOM, MAP_MAX_ZOOM)
        if (z == zoom) return
        val f = Math.scalb(1.0, z - zoom)
        cx *= f; cy *= f; zoom = z; normalize()
    }

    fun draw(p: Painter, c: PanelController) {
        portrait = p.w < p.h
        val ip = c.ipLocation
        if (waitIp && !moved && ip != null) { center(ip.first, ip.second); waitIp = false }
        drawTiles(p)
        val pcx = p.w / 2; val pcy = p.h / 2
        p.circle(pcx, pcy + 3, 15, BLACK, 70)
        p.circle(pcx, pcy, 15, WHITE)
        p.circle(pcx, pcy, 11, ACCENT)
        p.circle(pcx, pcy, 4, WHITE)
        if (searchOpen) { drawSearch(p, c); return }
        searchField = null
        val w = p.w; val h = p.h
        val (lat, lon) = centerLatLon()
        val coords = "끌어서 이동 · 두 손가락으로 확대 · %.4f, %.4f".format(lat, lon)
        val okX: Float; val searchX: Float
        if (portrait) {
            p.glass(12, 12, w - 24, 130, 24, 225)
            searchX = w - 24 - 120 - 12 - 112; okX = w - 24 - 120
            p.centerText(144, 36, searchX - 144, "위치 설정", TEXT, Font.TITLE)
            p.centerText(24, 100, w - 48, coords, MUTED, Font.CAPTION)
        } else {
            p.glass(12, 12, w - 24, 84, 24, 225)
            searchX = 756f; okX = 880f
            p.centerText(156, 22, 588, "위치 설정", TEXT, Font.TITLE)
            p.centerText(156, 62, 588, coords, MUTED, Font.CAPTION)
        }
        p.hit(-1e4, -1e4, 2e4, 2e4, flash = false) { _, _ -> }   // map: taps do nothing
        p.button(24, 26, 120, 56, "취소", WHITE, 34, TEXT)
        p.hit(24, 26, 120, 56) { _, _ -> c.closePicker() }
        p.button(searchX, 26, 112, 56, "검색", WHITE, 34, TEXT, IconId.SEARCH)
        p.hit(searchX, 26, 112, 56) { _, _ -> searchOpen = true; c.clearSearch() }
        p.button(okX, 26, 120, 56, "OK", ACCENT, 256, ON_ACCENT, IconId.CHECK)
        p.hit(okX, 26, 120, 56) { _, _ -> val (la, lo) = centerLatLon(); c.pickLocation(la, lo) }
        for (i in 0..1) {
            val zx = w - 56; val zy = h - 148 + i * 72
            p.circle(zx, zy, 30, GLASS, 215)
            p.shape(zx - 30, zy - 30, 60, 60, 30, WHITE, 40, 1.2f)
            p.iconCenter(if (i != 0) IconId.MINUS else IconId.PLUS, S32, zx, zy, TEXT)
            p.hitCircle(zx, zy, 36, 30) { _, _ -> zoomStep(if (i != 0) -1 else 1); moved = true; c.invalidate() }
        }
        val ipText = if (ip != null) "IP 위치" else if (c.ipFailed) "IP 확인 실패" else "IP 확인 중"
        p.button(24, h - 80, 160, 56, ipText, GLASS, 215, if (ip != null) TEXT else FAINT)
        p.hit(24, h - 80, 160, 56) { _, _ ->
            ip?.let { center(it.first, it.second) }
            moved = false; waitIp = true   // the answer may arrive later: let it move the map
            c.requestIp()
        }
        p.button(196, h - 80, 160, 56, "현재 설정", GLASS, 215, TEXT)
        p.hit(196, h - 80, 160, 56) { _, _ ->
            val (la, lo, _) = c.weatherSvc.location()
            if (la != 0.0 || lo != 0.0) center(la, lo)
            moved = true; waitIp = false
        }
        val err = tiles.error
        val line = "$err${if (err.isNotEmpty()) " · " else ""}지도 © Esri"
        val lw = p.textWidth(line, Font.CAPTION)
        p.shape(w - 14 - lw - 16, h - 26, lw + 16, 24, 8, GLASS, 190)
        p.text(w - 14 - lw - 8, h - 24, line, if (err.isNotEmpty()) WARN else MUTED, Font.CAPTION)
    }

    private fun drawTiles(p: Painter) {
        val d = p.d
        d.drawRect(Color(0xFF1E293B))
        val k = tilePx / 256f
        val scrW = d.size.width; val scrH = d.size.height
        val left = cx - scrW / 2 / k; val top = cy - scrH / 2 / k
        val n = 1 shl zoom
        val tx0 = floor(left / 256).toInt(); val tx1 = floor((left + scrW / k) / 256).toInt()
        val ty0 = maxOf(0, floor(top / 256).toInt()); val ty1 = minOf(n - 1, floor((top + scrH / k) / 256).toInt())
        val size = tilePx.roundToInt() + 1
        for (ty in ty0..ty1) for (tx in tx0..tx1) {
            val wx = ((tx % n) + n) % n
            val sx = ((tx * 256 - left) * k).toFloat(); val sy = ((ty * 256 - top) * k).toFloat()
            val b = tiles.tile(zoom, wx, ty)
            if (b != null) {
                d.drawImage(b.asImageBitmap(), IntOffset.Zero, IntSize(b.width, b.height), IntOffset(sx.roundToInt(), sy.roundToInt()), IntSize(size, size))
                continue
            }
            // not loaded yet: a part of a coarser tile already in the cache
            for (up in 1..4) {
                val z = zoom - up; if (z < 0) break
                val pb = tiles.cached(z, wx shr up, ty shr up) ?: continue
                val part = 256 shr up
                val ox = (wx and ((1 shl up) - 1)) * part; val oy = (ty and ((1 shl up) - 1)) * part
                d.drawImage(pb.asImageBitmap(), IntOffset(ox, oy), IntSize(part, part), IntOffset(sx.roundToInt(), sy.roundToInt()), IntSize(size, size))
                break
            }
        }
    }

    private fun drawSearch(p: Painter, c: PanelController) {
        val w = p.w
        p.glass(12, 12, w - 24, 84, 24, 230)
        val closeW = if (portrait) 100f else 120f
        val goW = if (portrait) 112f else 120f
        val goX = w - 24 - goW
        val fx = 24 + closeW + 12; val fw = goX - 12 - fx
        p.hit(-1e4, -1e4, 2e4, 2e4, flash = false) { _, _ -> }
        p.button(24, 26, closeW, 56, "닫기", WHITE, 34, TEXT)
        p.hit(24, 26, closeW, 56) { _, _ -> searchOpen = false; searchField = null; c.invalidate() }
        p.shape(fx, 24, fw, 60, 16, WHITE, 36)
        p.shape(fx, 24, fw, 60, 16, ACCENT, 200, 1.5f)
        p.icon(IconId.SEARCH, S24, fx + 16, 42, MUTED)
        searchField = Rect(fx + 48, 24f, fx + fw - 8, 84f)
        p.button(goX, 26, goW, 56, "검색", ACCENT, 256, ON_ACCENT, IconId.SEARCH)
        p.hit(goX, 26, goW, 56) { _, _ -> c.search(query) }
        if (c.searchState != SearchState.IDLE) {
            p.glass(12, 104, w - 24, 164, 22, 230)
            when {
                c.searchState == SearchState.BUSY -> p.centerText(12, 172, w - 24, "찾는 중", MUTED, Font.CAPTION)
                c.searchState == SearchState.FAILED -> p.centerText(12, 172, w - 24, "검색 실패 (인터넷 연결 확인)", WARN, Font.CAPTION)
                c.searchResults.isEmpty() -> p.centerText(12, 172, w - 24, "결과가 없습니다", MUTED, Font.CAPTION)
            }
            if (c.searchState == SearchState.DONE) c.searchResults.take(3).forEachIndexed { i, r ->
                val ry = 108 + i * 52
                if (i != 0) p.divider(36, ry, w - 72)
                p.circle(48, ry + 26, 7, ACCENT)
                p.fitText(68, ry + 26 - Font.CAPTION.height / 2f, w - 104, r.name, TEXT, Font.CAPTION)
                p.hit(12, ry, w - 24, 52, r = 0) { _, _ ->
                    zoom = 15; center(r.lat, r.lon); moved = true; waitIp = false
                    searchOpen = false; searchField = null; c.invalidate()
                }
            }
        }
    }
}
