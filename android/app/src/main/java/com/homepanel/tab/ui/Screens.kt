package com.homepanel.tab.ui

import com.homepanel.tab.astro.Eclipse

import com.homepanel.tab.astro.SkyPass
import com.homepanel.tab.astro.moonPhaseName
import com.homepanel.tab.astro.Astro
import com.homepanel.tab.core.CallEntry
import com.homepanel.tab.core.CardKind
import com.homepanel.tab.core.ControlCard
import com.homepanel.tab.core.DOOR_NAMES
import com.homepanel.tab.core.EnergyItems
import com.homepanel.tab.core.Page
import com.homepanel.tab.core.PanelController
import com.homepanel.tab.core.ROOM_NAMES
import com.homepanel.tab.core.RoomView
import com.homepanel.tab.core.SkyCache
import com.homepanel.tab.core.WifiSetup
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.graphics.drawscope.clipRect
import com.homepanel.tab.core.WEEKDAYS
import com.homepanel.tab.link.CommandKind
import com.homepanel.tab.link.CommandState
import com.homepanel.tab.link.IntercomPhase
import com.homepanel.tab.link.LinkState
import com.homepanel.tab.link.VideoLink
import android.graphics.Bitmap
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import com.homepanel.tab.link.nowMs
import java.util.Calendar
import kotlin.math.abs
import kotlin.math.acos
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sqrt

// The panel's pages (HomePanel/app.cpp draw* functions), drawn with Painter. Landscape uses the panel's own 1024 x 600
// layout; portrait (600 x 1024) rearranges the same cards: header and elevator on top, cards stacked, the page
// buttons at the bottom. Touch targets are registered where each control is drawn.
class Screens(private val p: Painter, private val c: PanelController, private val map: MapView) {
    var portrait = false
    val designW get() = if (portrait) 600f else 1024f
    val designH get() = if (portrait) 1024f else 600f
    private val contentX get() = if (portrait) 12f else 224f
    private val contentW get() = if (portrait) 576f else 776f
    private val noteY get() = if (portrait) 880f else 554f

    private val pageIcons = mapOf(Page.HOME to IconId.HOME, Page.WEATHER to IconId.CLOUD_SUN, Page.BOILER to IconId.FLAME,
        Page.CONTROL to IconId.POWER, Page.ENERGY to IconId.WX_BOLT, Page.CALLS to IconId.BELL, Page.SETTINGS to IconId.GEAR)
    private val doorIcons = listOf(IconId.DOOR, IconId.BUILDING, IconId.PARKING, IconId.BUILDING)
    // calls page: which page of the history, and the photo shown large ("" = none)
    private var callsPage = 0
    private var photoOpen = ""
    var clipOpen = ""; private set   // the clip playing in the photo popup (PanelScreen puts a video view over clipBox)
    private val photos = LinkedHashMap<String, ImageBitmap>()
    private var frameSrc: Bitmap? = null; private var frameImg: ImageBitmap? = null
    private fun photo(name: String): ImageBitmap? {
        if (name.isEmpty()) return null
        photos[name]?.let { return it }
        val b = c.calls.loadPhoto(name)?.asImageBitmap() ?: return null   // not written yet: tried again next time
        photos[name] = b
        while (photos.size > 24) photos.remove(photos.keys.first())
        return b
    }
    private fun videoFrame(): ImageBitmap? {
        val f = c.video.frame ?: return null
        if (f !== frameSrc) { frameSrc = f; frameImg = f.asImageBitmap() }
        return frameImg
    }

    fun draw() {
        drawPage()
        if (c.dimmed) p.d.drawRect(androidx.compose.ui.graphics.Color(0f, 0f, 0f, PanelController.DIM_SHADE))   // dark: also the pixels
    }
    private fun drawPage() {
        if (c.pickerOpen) {
            map.draw(p, c)
            if (c.activeRing >= 0) drawRingOverlay()
            p.drawFlash()
            return
        }
        DrawStats.time("nav") {
            if (portrait) { drawTopBar(); drawElevator(12f, 112f, 576f); drawBottomNav() }
            else { drawSidebar(); drawHeader(); drawElevator(600f, 14f, 400f) }
        }
        DrawStats.time("page_" + c.page.name.lowercase()) {
            when (c.page) {
                Page.HOME -> drawHome(); Page.WEATHER -> drawWeather(); Page.BOILER -> drawBoiler()
                Page.CONTROL -> drawControl(); Page.ENERGY -> drawEnergy(); Page.CALLS -> drawCalls(); Page.SETTINGS -> drawSettings()
            }
        }
        drawNotice()
        if (c.gasConfirm) drawGasConfirm()
        wifiListRect = null
        if (c.wifi.open && c.activeRing < 0) drawWifiSetup()
        if (c.activeRing >= 0) { photoOpen = ""; clipOpen = ""; DrawStats.time("ring") { drawRingOverlay() } }   // a call closes the picture popup (its recording would start again after the call)
        else if (photoOpen.isNotEmpty()) drawPhoto()
        p.drawFlash()
    }

    // ---------- shared widgets ----------
    private fun dateText(): String {
        val n = Calendar.getInstance()
        return if (SkyCache.clockReady()) "${n.get(Calendar.MONTH) + 1}월 ${n.get(Calendar.DAY_OF_MONTH)}일 (${WEEKDAYS[n.get(Calendar.DAY_OF_WEEK) - 1]})"
        else "가동 ${nowMs() / 60000}분"
    }
    private fun drawSidebar() {
        p.glass(12, 12, 184, 576, 26, 150)
        p.circle(46, 52, 22, ACCENT)
        p.iconCenter(IconId.HOME, S24, 46, 51, ON_ACCENT)
        p.text(80, 34, "우리집", TEXT, Font.TITLE)
        val pages = c.navPages()
        val pitch = if (pages.size > 6) 61 else 66   // seven pages still end above the date
        pages.forEachIndexed { k, pg ->
            val y = 112 + k * pitch
            val on = c.page == pg
            if (on) { p.shape(24, y, 160, 54, 16, WHITE, 30); p.shape(24, y + 15, 4, 24, 2, ACCENT) }
            if (pg == Page.ENERGY) p.iconCenter(IconId.WX_BOLT, 40, 54, y + 27, if (on) ACCENT else FAINT)   // the bolt is drawn small in its box
            else p.icon(pageIcons.getValue(pg), S24, 42, y + 15, if (on) ACCENT else FAINT)
            p.text(78, y + (54 - Font.BODY.height) / 2, pg.title, if (on) TEXT else MUTED)
            if (pg == Page.CALLS && c.totalRings != c.seenRings && c.page != Page.CALLS) p.circle(168, y + 27, 5, WARN)
            p.hit(0, y, 196, pitch, flash = false) { _, _ -> c.go(pg) }
        }
        p.text(36, 548, dateText(), FAINT, Font.CAPTION)
    }
    private fun statusLine(x: Float, y: Float) {
        val rs = c.wallpadLive(); val lan = c.lancapLive
        val dot = if (c.demo) WARN else if (rs || lan) ACCENT else FAINT
        p.circle(x + 6, y + 13, 4, dot)
        p.text(x + 18, y, c.linkStatusText(), MUTED, Font.CAPTION)
    }
    private fun drawHeader() {
        p.text(224, 22, c.page.title, TEXT, Font.TITLE)
        statusLine(224f, 66f)
    }
    private fun drawTopBar() {
        p.text(24, 22, c.page.title, TEXT, Font.TITLE)
        statusLine(24f, 66f)
        p.rightText(576, 30, dateText(), FAINT, Font.CAPTION)
    }
    private fun drawBottomNav() {
        p.glass(12, 920, 576, 92, 26, 150)
        val pages = c.navPages()
        val iw = 552f / pages.size
        pages.forEachIndexed { k, pg ->
            val x = 24 + k * iw
            val on = c.page == pg
            if (on) p.shape(x + 4, 928, iw - 8, 76, 16, WHITE, 30)
            p.iconCenter(pageIcons.getValue(pg), if (pg == Page.ENERGY) 40 else S24, x + iw / 2, 950, if (on) ACCENT else FAINT)
            p.centerText(x, 970, iw, pg.title, if (on) TEXT else MUTED, Font.CAPTION)
            if (pg == Page.CALLS && c.totalRings != c.seenRings && c.page != Page.CALLS) p.circle(x + iw / 2 + 20, 940, 5, WARN)
            p.hit(x, 920, iw, 92, flash = false) { _, _ -> c.go(pg) }
        }
    }

    // Elevator card at (x, y), width w (panel: 600, 14, 400 x 94). Down (the usual call) is the big button; up keeps the
    // right edge, half its width apart; the gap does nothing.
    private fun drawElevator(x: Float, y: Float, w: Float) {
        val upW = 56f; val gap = upW / 2; val upX = x + w - 70; val downW = 74f; val downX = upX - gap - downW
        p.glass(x, y, w, 94, 26)
        p.circle(x + 46, y + 47, 26, WHITE, 26)
        p.iconCenter(IconId.ELEVATOR, S32, x + 46, y + 47, TEXT)
        val e = c.elev
        var cap = "엘리베이터"
        if (!c.demo && e.snapshot && e.floor != 0) {
            val s = (nowMs() - e.changedAt) / 1000
            cap = when { s < 60 -> "방금"; s < 3600 -> "${s / 60}분 전"; s < 86400 -> "${s / 3600}시간 전"; else -> "${s / 86400}일 전" }
        }
        if (c.recent(e.failedAt, PanelController.NOTICE_MS)) cap = "호출 실패"
        else if (e.pending) cap = "요청 중"
        else if (e.calling) cap = if (e.busCallAt != 0L) "호출됨" else "요청 중"
        else if (c.recent(e.arrivedAt, 5000)) cap = "도착"
        else if (!c.demo && !c.online()) cap = "미연결"
        p.text(x + 86, y + 8, cap, MUTED, Font.CAPTION)
        val f = PanelController.formatFloor(e.floor)
        p.text(x + 86, y + 34, f, if (e.floor != 0 && !(!c.demo && c.elevStale())) TEXT else FAINT, Font.DISPLAY)
        var tx = x + 86 + p.textWidth(f, Font.DISPLAY) + 4
        if (e.floor >= 0) { p.text(tx, y + 52, "층", MUTED); tx += p.textWidth("층", Font.BODY) + 6 }
        if (e.dir > 0) p.icon(IconId.UP, S24, tx, y + 53, ACCENT) else if (e.dir < 0) p.icon(IconId.DOWN, S24, tx, y + 53, ACCENT)
        val callable = c.elevatorCallable()
        for (k in 0..1) {
            val dir = if (k == 0) -1 else 1
            val bx = if (k == 0) downX else upX; val bw = if (k == 0) downW else upW
            var fill = ACCENT; var ink = ON_ACCENT; var a = 256
            val mine = e.callDir == dir
            if (c.recent(e.failedAt, PanelController.NOTICE_MS)) { if (mine) { fill = DANGER; ink = DANGER; a = 48 } else { fill = WHITE; ink = FAINT; a = 26 } }
            else if (e.pending) { if (mine) { fill = WHITE; ink = WARN; a = 30 } else { fill = WHITE; ink = FAINT; a = 26 } }
            else if (e.calling) { if (mine) { fill = WARN; ink = ON_WARN } else { fill = WHITE; ink = FAINT; a = 26 } }
            else if (c.recent(e.arrivedAt, 5000)) { if (!mine) { fill = WHITE; ink = FAINT; a = 26 } }
            else if (!callable) { fill = WHITE; ink = FAINT; a = 26 }
            p.shape(bx, y + 14, bw, 66, 18, fill, a)
            p.iconCenter(if (dir > 0) IconId.UP else IconId.DOWN, if (dir > 0) S24 else S32, bx + bw / 2, y + 47, ink)
        }
        // left of the gap = down (the whole card), right of it = up, the gap itself = nothing
        p.hitFlash(x, y, downX + downW - x, 94, downX, y + 14, downW, 66) { _, _ -> c.callElevator(-1) }
        p.hit(downX + downW, y, gap, 94, flash = false) { _, _ -> }
        p.hitFlash(upX, y, x + w - upX, 94, upX, y + 14, upW, 66) { _, _ -> c.callElevator(1) }
    }

    private fun drawNotice() {
        if (!c.noticeVisible()) return
        val tw = p.textWidth(c.noticeText, Font.CAPTION) + 40
        val (cx, y) = if (portrait) 300f to 864f else 612f to 540f
        val w = min(tw, contentW)
        val x = cx - w / 2
        p.shape(x, y, w, 40, 20, GLASS, 240)
        p.shape(x, y, w, 40, 20, WARN, 200, 1.5f)
        p.fitText(x + 20, y + 20 - Font.CAPTION.height / 2, w - 40, c.noticeText, WARN, Font.CAPTION)
    }
    private fun note(text: String, color: Int) = p.fitText(contentX, noteY, contentW, text, color, Font.CAPTION)

    // ---------- weather icons ----------
    private enum class Sky { CLEAR, MOSTLY, PARTLY, OVERCAST, FOG, DRIZZLE, RAIN, HEAVY, SHOWER, SNOW, SLEET, STORM }
    private fun skyOf(code: Int) = when (code) {
        0 -> Sky.CLEAR; 1 -> Sky.MOSTLY; 2 -> Sky.PARTLY; 3 -> Sky.OVERCAST; 45, 48 -> Sky.FOG; 51, 53, 55 -> Sky.DRIZZLE
        56, 57, 66, 67 -> Sky.SLEET; 61, 63 -> Sky.RAIN; 65 -> Sky.HEAVY; 80, 81, 82 -> Sky.SHOWER
        71, 73, 75, 77, 85, 86 -> Sky.SNOW; else -> if (code >= 95) Sky.STORM else Sky.OVERCAST
    }
    private fun moonAgeNow() = Astro.moonAge(System.currentTimeMillis() / 1000 / 60 * 60)
    fun weatherIcon(code: Int, day: Boolean, cx: Float, cy: Float, size: Int, twilight: Int = 0) {
        val n = size.toFloat(); val x0 = cx - n / 2; val y0 = cy - n / 2
        val sky = skyOf(code)
        fun layer(id: IconId, col: Int) = p.icon(id, size, x0, y0, col)
        val calm = sky == Sky.CLEAR || sky == Sky.MOSTLY || sky == Sky.PARTLY
        if (twilight != 0 && calm) {
            layer(IconId.WX_TWILIGHT_RAYS, WX_RAYS)
            p.disc(x0 + 0.50f * n, y0 + 0.70f * n, 0.22f * n, WX_SUN, 256, y0 + 0.70f * n)
            layer(IconId.WX_HORIZON, WX_FOG_C)
            layer(if (twilight == 1) IconId.WX_ARROW_UP else IconId.WX_ARROW_DOWN, WX_RAYS)
            return
        }
        fun body(part: Boolean) {
            val bx = x0 + (if (part) 0.36f else 0.50f) * n; val by = y0 + (if (part) 0.36f else 0.50f) * n; val br = (if (part) 0.19f else 0.25f) * n
            if (day) { layer(if (part) IconId.WX_RAYS_PART else IconId.WX_RAYS_FULL, WX_RAYS); p.disc(bx, by, br, WX_SUN) }
            else p.moonDisc(bx, by, if (part) br else br * 1.1f, moonAgeNow(), WX_MOON, WX_MOON_DARK, 150)
        }
        val cloud = if (day) WX_CLOUD_D else WX_CLOUD_N; val shade = if (day) WX_SHADE_D else WX_SHADE_N
        when (sky) {
            Sky.CLEAR -> { body(false); return }
            Sky.MOSTLY -> { body(true); layer(IconId.WX_CLOUD_SMALL, cloud); return }
            Sky.PARTLY -> { body(true); layer(IconId.WX_CLOUD_PART, cloud); layer(IconId.WX_CLOUD_PART_SHADE, shade); return }
            else -> {}
        }
        if (sky == Sky.OVERCAST || sky == Sky.STORM || sky == Sky.HEAVY) layer(IconId.WX_CLOUD_BACK, WX_BACK)
        if (sky == Sky.SHOWER) body(true)
        layer(IconId.WX_CLOUD_MAIN, cloud)
        layer(IconId.WX_CLOUD_MAIN_SHADE, shade)
        when (sky) {
            Sky.FOG -> layer(IconId.WX_FOG, WX_FOG_C); Sky.DRIZZLE -> layer(IconId.WX_DRIZZLE, WX_RAIN_C)
            Sky.RAIN, Sky.SHOWER -> layer(IconId.WX_RAIN, WX_RAIN_C); Sky.HEAVY -> layer(IconId.WX_RAIN_HEAVY, WX_RAIN_C)
            Sky.SNOW -> layer(IconId.WX_SNOW, WX_SNOW_C); Sky.SLEET -> layer(IconId.WX_SLEET, WX_RAIN_C)
            Sky.STORM -> layer(IconId.WX_BOLT, WX_BOLT_C); else -> {}
        }
    }

    // ---------- home ----------
    private fun degrees(r: RoomView, setPoint: Boolean) = if (!r.known) "--°" else "${if (setPoint) r.set else r.current}°"
    private fun drawClockCard(x: Float, y: Float, w: Float, h: Float) {
        p.glass(x, y, w, h, 26)
        if (SkyCache.clockReady()) {
            val n = Calendar.getInstance()
            p.text(x + 24, y + 22, if (n.get(Calendar.HOUR_OF_DAY) < 12) "오전" else "오후", MUTED, Font.CAPTION)
            p.text(x + 22, y + 48, "%02d:%02d".format(n.get(Calendar.HOUR_OF_DAY), n.get(Calendar.MINUTE)), TEXT, Font.DISPLAY)
            p.text(x + 24, y + 112, "${n.get(Calendar.MONTH) + 1}월 ${n.get(Calendar.DAY_OF_MONTH)}일 ${WEEKDAYS[n.get(Calendar.DAY_OF_WEEK) - 1]}요일", TEXT)
        } else {
            p.text(x + 24, y + 22, "현재 시각", MUTED, Font.CAPTION)
            p.text(x + 22, y + 48, "--:--", FAINT, Font.DISPLAY)
            p.text(x + 24, y + 112, "인터넷 시간 동기화 중", FAINT)
        }
        if (c.skyPlace.isNotEmpty()) {
            p.icon(IconId.BUILDING, S24, x + 22, y + h - 42, FAINT)
            p.fitText(x + 52, y + h - 42, w - 70, c.skyPlace, FAINT, Font.CAPTION)
        }
    }
    private fun drawWeatherCard(x: Float, y: Float, w: Float, h: Float) {
        p.glass(x, y, w, h, 26)
        p.hit(x, y, w, h, flash = false) { _, _ -> c.go(Page.WEATHER) }
        val wx = c.weather
        val sky = if (c.skyReady()) c.skyNow() else null
        val ev = sky?.event
        if (ev != null) {
            if (wx.valid) {
                weatherIcon(wx.code, wx.isDay, x + 62, y + 60, S56, c.twilightNow())
                p.text(x + 24, y + 98, "${wx.temp.roundToInt()}°", TEXT, Font.TITLE)
                p.text(x + 24, y + 138, c.conditionText(), TEXT, Font.CAPTION)
                wx.days.getOrNull(c.todayIndex())?.let { p.text(x + 24, y + 164, "최고 ${it.tmax}° 최저 ${it.tmin}°", MUTED, Font.CAPTION) }
            } else {
                p.iconCenter(IconId.CLOUD_SUN, S56, x + 62, y + 60, FAINT)
                p.text(x + 24, y + 110, "날씨", TEXT, Font.CAPTION)
                p.fitText(x + 24, y + 136, 128, c.weatherStatusText(), FAINT, Font.CAPTION)
            }
            p.shape(x + 160, y + 24, 1, h - 48, 0, WHITE, 28)
            drawEclipseHalf(ev, x + 176, y, w - 176, h, sky.t)
            return
        }
        if (!wx.valid) {
            p.iconCenter(IconId.CLOUD_SUN, S56, x + 60, y + 66, FAINT)
            p.text(x + 110, y + 42, "날씨", TEXT)
            p.fitText(x + 110, y + 72, w - 130, c.weatherStatusText(), FAINT, Font.CAPTION)
            return
        }
        weatherIcon(wx.code, wx.isDay, x + 58, y + 60, S80, c.twilightNow())
        val t = "${wx.temp.roundToInt()}°"
        p.text(x + 102, y + 30, t, TEXT, Font.DISPLAY)
        val tw = p.textWidth(t, Font.DISPLAY)
        p.text(x + 110 + tw, y + 34, c.conditionText(), TEXT)
        p.text(x + 110 + tw, y + 64, "체감 ${wx.feels.roundToInt()}° · 습도 ${wx.humidity}%", MUTED, Font.CAPTION)
        val names = listOf("아침", "점심", "저녁"); val ranges = listOf(6 to 10, 11 to 15, 17 to 21)
        val colW = (w - 32) / 3
        for (i in 0..2) {
            val s = c.summarize(ranges[i].first, ranges[i].second)
            val cx = x + 16 + i * colW
            p.shape(cx + 4, y + 106, colW - 8, h - 120, 16, WHITE, 18)
            p.centerText(cx + 4, y + 112, colW - 8, names[i], MUTED, Font.CAPTION)
            if (s == null) { p.centerText(cx + 4, y + 140, colW - 8, "--", FAINT); continue }
            val tt = "${s.second}°"
            val rowW = 32 + 6 + p.textWidth(tt, Font.BODY); val rx = cx + 4 + (colW - 8 - rowW) / 2
            weatherIcon(s.first, i < 2, rx + 16, y + 152, S32)
            p.text(rx + 38, y + 140, tt, TEXT)
        }
    }
    private fun drawBoilerCard(x: Float, y: Float, w: Float, h: Float) {
        p.glass(x, y, w, h, 26)
        p.hit(x, y, w, h, flash = false) { _, _ -> c.go(Page.BOILER) }
        val n = c.heatingCount()
        p.iconChip(x + 24, y + 20, IconId.FLAME, if (n > 0) HEAT else WHITE, if (n > 0) 256 else 30, if (n > 0) ON_HEAT else TEXT)
        p.text(x + 92, y + 20, "보일러", TEXT)
        val summary = if (!c.anyRoomKnown()) c.wallpadStatusText() else if (n > 0) "${n}개 방 난방 중" else "모두 꺼짐"
        p.text(x + 92, y + 48, summary, if (n > 0) HEAT else if (c.anyRoomKnown()) MUTED else FAINT, Font.CAPTION)
        p.icon(IconId.CHEVRON, S24, x + w - 36, y + 30, FAINT)
        val colW = (w - 48) / 4
        c.rooms.forEachIndexed { i, r ->
            val cx = x + 24 + i * colW
            p.text(cx, y + 96, ROOM_NAMES[i], MUTED, Font.CAPTION)
            p.text(cx, y + 122, degrees(r, false), if (r.known) (if (r.on) HEAT else TEXT) else FAINT, Font.TITLE)
        }
    }
    private fun drawDoorCard(x: Float, y: Float, w: Float, h: Float) {
        p.glass(x, y, w, h, 26)
        p.hit(x, y, w, h, flash = false) { _, _ ->
            // a call not looked at yet: straight to its recording (or picture), over the list
            val e = if (c.totalRings != c.seenRings) c.callEntries().firstOrNull() else null
            c.go(Page.CALLS)
            if (e != null && !e.car && photo(e.photo) != null) { photoOpen = e.photo; clipOpen = e.clip }
        }
        p.icon(IconId.BELL, S24, x + 24, y + 20, MUTED)
        p.text(x + 58, y + 18, "방문 호출", TEXT)
        p.icon(IconId.CHEVRON, S24, x + w - 48, y + 20, FAINT)
        // the doors of RING|<n>, and 3 (a lobby station LANcap has no RING index for: INTERCOM_DOORS) only if it rang
        val at3 = c.lastRingEpoch(3)
        val rows = if (at3 != 0L) 4 else 3
        val pitch = if (rows == 4) (h - 72) / 4 else 38f
        for (i in 0 until rows) {
            val ry = y + (if (rows == 4) 58 else 62) + i * pitch
            val at = if (i == 3) at3 else c.lastRingEpoch(i)
            val fresh = at != 0L && System.currentTimeMillis() - at < 10 * 60000L
            p.icon(doorIcons[i], S24, x + 24, ry, if (fresh) WARN else MUTED)
            p.text(x + 58, ry - 2, DOOR_NAMES[i], TEXT, Font.CAPTION)
            p.rightText(x + w - 24, ry - 2, c.formatAgoEpoch(at), if (fresh) WARN else FAINT, Font.CAPTION)
        }
    }
    private fun drawHome() {
        if (portrait) {
            drawClockCard(12f, 216f, 282f, 206f); drawDoorCard(306f, 216f, 282f, 206f)
            drawWeatherCard(12f, 434f, 576f, 206f); drawBoilerCard(12f, 652f, 576f, 184f)
        } else {
            DrawStats.time("clock_card") { drawClockCard(224f, 126f, 300f, 206f) }; DrawStats.time("weather_card") { drawWeatherCard(540f, 126f, 460f, 206f) }
            drawBoilerCard(224f, 348f, 384f, 184f); drawDoorCard(624f, 348f, 376f, 184f)
        }
        val wx = c.weather
        val msg = if (c.demo) "체험 모드: 실제 기기와 연결되지 않은 화면입니다"
            else if (!wx.valid) "" else if (c.weatherError().isNotEmpty() && nowMs() - wx.fetchedAt > 3L * 3600 * 1000)
                "날씨 갱신 실패 · 표시 중인 날씨는 3시간 이상 지난 정보입니다" else "날씨: Open-Meteo · 위치는 설정 탭에서 바꿀 수 있습니다"
        note(msg, if (c.demo) WARN else FAINT)
    }

    // ---------- sun, moon and eclipses ----------
    private fun localMidnight(t: Long) = SkyCache.localMidnight(t)
    private fun cal(t: Long) = Calendar.getInstance().apply { timeInMillis = t * 1000 }
    private fun two(v: Long) = if (v < 10) "0$v" else v.toString()
    /** hh:mm of utc seconds t (local time; no Calendar or String.format: called many times per weather frame) */
    private fun formatClock(t: Long): String {
        if (t == 0L) return "--:--"
        val local = t + java.util.TimeZone.getDefault().getOffset(t * 1000) / 1000
        val d = Math.floorMod(local, 86400L)
        return two(d / 3600) + ":" + two(d / 60 % 60)
    }
    private fun formatWhen(t: Long, now: Long): String {
        val a = cal(t); val b = cal(now)
        return if (a.get(Calendar.DAY_OF_YEAR) == b.get(Calendar.DAY_OF_YEAR) && a.get(Calendar.YEAR) == b.get(Calendar.YEAR)) formatClock(t)
        else "${a.get(Calendar.MONTH) + 1}월 ${a.get(Calendar.DAY_OF_MONTH)}일 ${formatClock(t)}"
    }
    private fun formatCountdown(left: Long): String {
        val d = left / 86400; val h = left / 3600 % 24; val m = left / 60 % 60; val s = left % 60
        val hms = two(h) + ":" + two(m) + ":" + two(s)
        return if (d != 0L) "${d}일 $hms" else hms
    }
    private fun shadowAt(t: Long) = Astro.lunarShadow(t)?.let { MoonShadow(it.dx.toFloat(), it.dy.toFloat(), it.umbraR.toFloat(), it.penumbraR.toFloat()) }
    private fun coverAt(t: Long) = Astro.solarCover(t, c.skyLat, c.skyLon)?.let { SunCoverF(it.dx.toFloat(), it.dy.toFloat(), it.moonR.toFloat()) }
    private fun drawEclipseHalf(e: Eclipse, x: Float, y: Float, w: Float, h: Float, now: Long) {
        val running = now >= e.start
        p.text(x, y + 18, c.eclipseName(e), WARN)
        p.text(x, y + 48, if (running) "진행 중" else "시작까지 ${formatCountdown(e.start - now)}", if (running) WARN else MUTED, Font.CAPTION)
        val t = if (running) now else e.peak
        val bx = x + 40; val by = y + 128; val br = 32f
        if (e.solar) {
            val cover = coverAt(t)
            if (cover == null) p.disc(bx, by, br + 10, WX_SUN, 36)
            p.sunDisc(bx, by, br, WX_SUN, cover)
        } else {
            p.disc(bx, by, br + 9, WX_MOON, 16)
            p.moonDisc(bx, by, br, Astro.moonAge(t), WX_MOON, WX_MOON_DARK, 200, shadowAt(t))
        }
        p.centerText(x, y + 170, 80, if (running) "지금" else "최대 때", FAINT, Font.CAPTION)
        val tx = x + 92
        val labels = listOf("시작", "최대", "종료"); val times = listOf(e.start, e.peak, e.end)
        for (i in 0..2) {
            p.text(tx, y + 84 + i * 26, labels[i], MUTED, Font.CAPTION)
            p.text(tx + 40, y + 84 + i * 26, formatWhen(times[i], now), TEXT, Font.CAPTION)
        }
        p.text(tx, y + 162, "식분 %.2f".format(e.magnitude), MUTED, Font.CAPTION)
    }
    private fun riseSetRow(x0: Float, y: Float, rise: Long, set: Long, riseC: Int, setC: Int, ref: Long, right: Float) {
        var x = x0
        val tr = formatClock(rise); val ts = formatClock(set)
        fun mark(t: Long): String { if (t == 0L || ref == 0L) return ""; val d = (localMidnight(t) - localMidnight(ref)) / 86400; return if (d > 0) "+$d" else if (d < 0) "$d" else "" }
        val mr = mark(rise); val ms = mark(set)
        fun width(t: String, m: String) = 26 + p.textWidth(t, Font.CAPTION) + (if (m.isNotEmpty()) 2 + p.textWidth(m, Font.CAPTION) else 0f)
        val second = max(78f, width(tr, mr) + 8)
        val total = second + width(ts, ms)
        if (x + total > right) x = right - total
        fun one(ix: Float, id: IconId, col: Int, t: String, m: String) {
            p.icon(id, S24, ix, y, col)
            p.text(ix + 26, y, t, TEXT, Font.CAPTION)
            if (m.isNotEmpty()) p.text(ix + 26 + p.textWidth(t, Font.CAPTION) + 2, y - 4, m, FAINT, Font.CAPTION)
        }
        one(x, IconId.SUNRISE, riseC, tr, mr)
        one(x + second, IconId.SUNSET, setC, ts, ms)
    }
    /** Fraction of a unit disc covered by a disc of radius r at distance d. */
    private fun covered(r: Float, d: Float): Float {
        if (d >= 1 + r) return 0f
        if (d <= abs(r - 1)) return if (r < 1) r * r else 1f
        val a = acos((d * d + 1 - r * r) / (2 * d)); val b = acos((d * d + r * r - 1) / (2 * d * r))
        return ((a + r * r * b - 0.5f * sqrt(max(0f, (-d + 1 + r) * (d + 1 - r) * (d - 1 + r) * (d + 1 + r)))) / Math.PI).toFloat()
    }
    private fun drawSunMoonCard(x: Float, y: Float, w: Float, h: Float) {
        p.glass(x, y, w, h, 26)
        p.text(x + 24, y + 18, "해와 달", TEXT)
        val sky = DrawStats.time("sky_now") { c.skyNow() }
        val t = sky.t
        val tag = if (c.demo) "체험 · " else ""
        val e = sky.event
        val badge = if (e != null) { if (t >= e.start) "$tag${c.eclipseName(e)} 진행 중" else "$tag${c.eclipseName(e)}까지 ${formatCountdown(e.start - t)}" }
            else if (c.demo) "체험 · ${formatClock(t)}" else ""
        if (badge.isNotEmpty()) p.rightText(x + w - 20, y + 22, badge, WARN, Font.CAPTION)
        val half = w / 2
        p.shape(x + half, y + 58, 1, h - 76, 0, WHITE, 28)
        val sunAz = sky.sun.az.toFloat(); val sunAlt = sky.sun.alt.toFloat(); val moonAz = sky.moon.az.toFloat(); val moonAlt = sky.moon.alt.toFloat()
        val cover = sky.cover?.let { SunCoverF(it.dx.toFloat(), it.dy.toFloat(), it.moonR.toFloat()) }
        val sh = sky.shadow?.let { MoonShadow(it.dx.toFloat(), it.dy.toFloat(), it.umbraR.toFloat(), it.penumbraR.toFloat()) }
        val solar = cover != null; val lunar = sh != null
        val hx0 = x + 34; val hx1 = x + half - 28; val horizon = y + 118; val top = y + 56
        fun skyX(az: Float) = hx0 + (hx1 - hx0) * (az.coerceIn(45f, 315f) - 45f) / 270f
        fun skyY(alt: Float) = horizon - (horizon - top) * min(alt, 80f) / 80f
        p.span(hx0 - 6, horizon, hx1 - hx0 + 12, FAINT, 120)
        p.text(x + 14, horizon - Font.CAPTION.height / 2f, "동", FAINT, Font.CAPTION)
        p.text(hx1 + 8, horizon - Font.CAPTION.height / 2f, "서", FAINT, Font.CAPTION)
        val sunP = DrawStats.time("passes") { c.passFor(false, localMidnight(t) + 12 * 3600) }
        val moonP = DrawStats.time("passes") { c.passFor(true, t) }
        fun drawPass(ps: SkyPass?, col: Int) {
            if (ps == null || !ps.valid) return
            val xy = FloatArray(ps.az.size * 2); var n = 0
            for (i in ps.az.indices) if (ps.alt[i] >= 0) {
                xy[2 * n] = skyX(ps.az[i].toFloat()).toInt().toFloat(); xy[2 * n + 1] = skyY(ps.alt[i].toFloat()).toInt().toFloat(); n++
            }
            p.plots(xy, n, col, 150)
        }
        drawPass(sunP, WARN); drawPass(moonP, MUTED)
        val sunRise = if (sunP?.valid == true) sunP.rise else 0L; val sunSet = if (sunP?.valid == true) sunP.set else 0L
        val moonRise = if (moonP?.valid == true) moonP.rise else 0L; val moonSet = if (moonP?.valid == true) moonP.set else 0L
        run {   // planets, faded in with the darkness of the sky
            fun ramp(a: Float, b: Float, v: Float): Float { var q = (v - a) / (b - a); q = q.coerceIn(0f, 1f); return q * q * (3 - 2 * q) }
            val hidden = if (cover != null) covered(cover.moonR, hypot(cover.dx, cover.dy)) else 0f
            val darkness = max(ramp(0f, 12f, -sunAlt), if (sunAlt > -1) ramp(0.5f, 1f, hidden) else 0f)
            val names = listOf("수", "금", "화", "목", "토")
            val colors = listOf(0xB8B8B8, 0xFFF4C8, 0xFF8A5C, 0xF2D9B0, 0xE8C77A)
            val bright = listOf(0.35f, 1.0f, 0.5f, 0.8f, 0.4f)
            val order = listOf(1, 3, 2, 4, 0)
            val labels = ArrayList<Pair<Float, Float>>()
            for (k in 0 until sky.planets.size) {
                val i = order[k]
                val pl = sky.planets[i]
                if (pl.alt < 0) continue
                val start = 0.45f - 0.35f * bright[i]
                val alpha = (256 * ramp(start, start + 0.3f, darkness)).toInt()
                if (alpha == 0) continue
                val px = skyX(pl.az.toFloat()); val py = skyY(pl.alt.toFloat())
                fun behind(az: Float, alt: Float, r: Float) = alt >= 0 && hypot(px - skyX(az), py - skyY(alt)) < r + 3
                if (behind(sunAz, sunAlt, if (solar) 7f else 11f) || behind(moonAz, moonAlt, 7f)) continue
                p.disc(px, py, if (i == 1 || i == 3) 3.2f else 2.5f, colors[i], alpha)
                val lx = px.toInt() + 4f; val ly = py.toInt() - Font.CAPTION.height + 4f
                if (labels.any { abs(lx - it.first) < 22 && abs(ly - it.second) < 20 }) continue
                labels += lx to ly
                p.text(lx, ly, names[i], colors[i], Font.CAPTION, alpha)
            }
        }
        if (moonAlt >= 0) p.moonDisc(skyX(moonAz), skyY(moonAlt), 7f, sky.age, WX_MOON, WX_MOON_DARK, 200, sh)
        if (sunAlt >= 0) {
            if (!solar) p.disc(skyX(sunAz), skyY(sunAlt), 11f, WX_SUN, 40)
            p.sunDisc(skyX(sunAz), skyY(sunAlt), 7f, WX_SUN, cover)
        }
        p.centerText(x + 8, horizon + 8, half - 16, "해 ${sunAlt.roundToInt()}° · 달 ${moonAlt.roundToInt()}°", MUTED, Font.CAPTION)
        riseSetRow(x + 22, y + h - 32, sunRise, sunSet, WARN, HEAT, t, x + half - 6)
        // right: one big body. An eclipse in progress first, then the sun while it is up, else the moon
        val showSun = solar || (!(lunar && moonAlt > -1) && sunAlt >= 0)
        val bx = x + half + 50; val by = y + 96; val br = 32f
        val tx = bx + br + 16
        if (showSun) {
            if (!solar) p.disc(bx, by, br + 10, WX_SUN, 36)
            p.sunDisc(bx, by, br, WX_SUN, cover)
            p.text(tx, y + 62, "태양", TEXT, Font.CAPTION)
            if (cover != null) p.text(tx, y + 88, "가림 ${(covered(cover.moonR, hypot(cover.dx, cover.dy)) * 100).roundToInt()}%", WARN, Font.CAPTION)
            p.text(tx, y + 114, "고도 ${sunAlt.roundToInt()}°", MUTED, Font.CAPTION)
        } else {
            p.disc(bx, by, br + 9, WX_MOON, 16)
            p.moonDisc(bx, by, br, sky.age, WX_MOON, WX_MOON_DARK, 200, sh)
            p.text(tx, y + 62, if (lunar) "월식" else moonPhaseName(sky.age), if (lunar) WARN else TEXT, Font.CAPTION)
            val line = if (sh != null) {
                val inUmbra = covered(sh.umbraR, hypot(sh.dx, sh.dy))
                if (inUmbra > 0.005f) "가림 ${(inUmbra * 100).roundToInt()}%" else "반영 속"
            } else "밝기 ${(sky.illum * 100).roundToInt()}%"
            p.text(tx, y + 88, line, if (lunar) WARN else MUTED, Font.CAPTION)
            p.text(tx, y + 114, "고도 ${moonAlt.roundToInt()}°", if (moonAlt >= 0) MUTED else FAINT, Font.CAPTION)
        }
        riseSetRow(x + half + 14, y + h - 32, moonRise, moonSet, MUTED, FAINT, t, x + w - 10)
    }
    private fun drawSkyOrWait(x: Float, y: Float, w: Float, h: Float) {
        if (c.skyReady()) DrawStats.time("sun_moon") { drawSunMoonCard(x, y, w, h) }
        else { p.glass(x, y, w, h, 26); p.centerText(x, y + 84, w, "시간·위치 확인 중", FAINT) }
    }

    // ---------- weather page ----------
    private fun drawWeather() {
        val wx = c.weather
        val (cur, skyR) = if (portrait) floatArrayOf(12f, 216f, 576f, 196f) to floatArrayOf(12f, 424f, 576f, 196f)
                          else floatArrayOf(224f, 126f, 380f, 196f) to floatArrayOf(618f, 126f, 382f, 196f)
        val hourY = if (portrait) 632f else 336f
        val weekY = if (portrait) 742f else 446f
        if (!wx.valid) {
            p.glass(cur[0], cur[1], cur[2], cur[3], 26)
            p.iconCenter(IconId.CLOUD_SUN, S56, cur[0] + cur[2] / 2, cur[1] + 74, FAINT)
            p.centerText(cur[0], cur[1] + 122, cur[2], "날씨 정보 없음", MUTED)
            drawSkyOrWait(skyR[0], skyR[1], skyR[2], skyR[3])
            val hh = if (portrait) 204f else 204f
            p.glass(contentX, hourY, contentW, hh, 22)
            p.centerText(contentX, hourY + 88, contentW, c.weatherStatusText(), MUTED)
            return
        }
        val x = cur[0]; val y = cur[1]
        p.glass(x, y, cur[2], cur[3], 26)
        weatherIcon(wx.code, wx.isDay, x + 60, y + 62, S80, c.twilightNow())
        p.text(x + 108, y + 20, "${wx.temp.roundToInt()}°", TEXT, Font.DISPLAY)
        p.text(x + 108, y + 74, c.conditionText(), TEXT)
        val today0 = c.todayIndex()
        val today = wx.days.getOrNull(today0)
        if (today != null) p.text(x + 24, y + 122, "최고 ${today.tmax}° · 최저 ${today.tmin}° · 체감 ${wx.feels.roundToInt()}°", MUTED, Font.CAPTION)
        p.icon(IconId.DROP, S24, x + 24, y + 154, MUTED); p.text(x + 52, y + 154, "${wx.humidity}%", TEXT, Font.CAPTION)
        p.icon(IconId.WIND, S24, x + 120, y + 154, MUTED); p.text(x + 148, y + 154, "%.1fm/s".format(wx.wind), TEXT, Font.CAPTION)
        p.icon(IconId.SUN, S24, x + 246, y + 154, MUTED)
        p.text(x + 274, y + 154, if (today == null || today.uv == 255) "UV --" else "UV ${today.uv}", TEXT, Font.CAPTION)
        drawSkyOrWait(skyR[0], skyR[1], skyR[2], skyR[3])

        DrawStats.time("hourly") {
        p.glass(contentX, hourY, contentW, 98, 22)
        val slots = if (portrait) 9 else 12
        val pitch = (contentW - 24) / slots
        val hourNow = if (SkyCache.clockReady()) Calendar.getInstance().get(Calendar.HOUR_OF_DAY) else 0
        val startHour = today0 * 24 + hourNow
        for (i in 0 until slots) {
            val hi = startHour + i
            if (hi >= wx.hours.size) break
            val wh = wx.hours[hi]
            val cx = contentX + 12 + i * pitch
            p.centerText(cx, hourY + 8, pitch - 7, if (i == 0) "지금" else "${hi % 24}시", if (i != 0) MUTED else TEXT, Font.CAPTION)
            weatherIcon(wh.code, c.isDayHour(hi % 24), cx + (pitch - 7) / 2, hourY + 48, S32, if (i != 0) c.twilightAt((hi % 24) * 60 + 30) else c.twilightNow())
            p.centerText(cx, hourY + 64, pitch - 7, "${wh.temp}°", TEXT, Font.BODY)
        }
        }
        DrawStats.time("weekly") {
        p.glass(contentX, weekY, contentW, 94, 22)
        val dayPitch = if (portrait) (contentW - 16) / 7 else 110f
        val narrow = dayPitch < 100
        for (i in 0 until wx.days.size - today0) {
            val dd = wx.days[i + today0]
            val cx = contentX + 8 + i * dayPitch
            p.centerText(cx, weekY + 6, dayPitch - 10, if (i == 0) "오늘" else "${WEEKDAYS[dd.weekday]} ${dd.day}",
                if (i != 0) (if (dd.weekday == 0) DANGER else MUTED) else TEXT, Font.CAPTION)
            val ic = if (narrow) cx + 20 else cx + 28
            val tx = if (narrow) cx + 40 else cx + 54
            weatherIcon(dd.code, true, ic, weekY + 46, S32)
            p.text(tx, weekY + 30, "${dd.tmax}°", TEXT, Font.CAPTION)
            p.text(tx, weekY + 54, "${dd.tmin}°", MUTED, Font.CAPTION)
            if (dd.pop >= 30) p.centerText(ic - 24, weekY + 66, 48, "${dd.pop}%", 0x7DD3FC, Font.CAPTION)
        }
        }
        val age = (nowMs() - wx.fetchedAt) / 60000
        val ago = when { age < 60 -> "${age}분 전"; age < 48 * 60 -> "${age / 60}시간 전"; else -> "${age / 1440}일 전" }
        note("${wx.place} · Open-Meteo · $ago 갱신${if (c.weatherError().isNotEmpty()) " · 갱신 실패" else ""}", FAINT)
    }

    // ---------- boiler ----------
    private fun commandStatus(st: CommandState, done: String?): Pair<String, Int>? = when {
        st == CommandState.SENDING -> "요청 중" to WARN
        st == CommandState.FAILED -> c.commandFailText() to DANGER
        st == CommandState.DONE && done != null -> done to ACCENT
        else -> null
    }
    private fun drawRoom(i: Int, x: Float, y: Float, w: Float, h: Float, tall: Boolean) {
        val r = c.rooms[i]
        p.glass(x, y, w, h, 26)
        p.hit(x, y, w, h, flash = false) { _, _ -> }   // the card itself swallows taps
        p.text(x + 24, y + 18, ROOM_NAMES[i], TEXT)
        var status = if (!r.known) "미확인" else if (r.on) "난방 중" else "꺼짐"
        var statusColor = if (r.known) (if (r.on) HEAT else MUTED) else FAINT
        commandStatus(c.commandFor(CommandKind.HEAT_POWER, i + 1, CommandKind.HEAT_SET), null)?.let { status = it.first; statusColor = it.second }
        p.text(x + 24, y + 48, status, statusColor, Font.CAPTION)
        val sx = x + w - 24 - 72; val sy = y + 18
        val onNow = c.requested(CommandKind.HEAT_POWER, i + 1)?.let { it != 0 } ?: r.on
        if (r.known) {
            p.shape(sx, sy, 72, 40, 20, if (onNow) HEAT else WHITE, if (onNow) 256 else 44)
            p.circle(if (onNow) sx + 52 else sx + 20, sy + 20, 15, if (onNow) WHITE else MUTED)
            p.hitFlash(x + w - 24 - 72 - 12, y + 6, 96, 64, sx, sy, 72, 40, 20) { _, _ -> c.heatingPowerTap(i) }
        } else p.shape(sx, sy, 72, 40, 20, WHITE, 20)
        p.text(x + 24, y + 90, "현재", FAINT, Font.CAPTION)
        p.text(x + 22, y + 116, degrees(r, false), if (r.known) TEXT else FAINT, Font.DISPLAY)
        val want = c.requested(CommandKind.HEAT_SET, i + 1)
        val changing = r.known && want != null && want != r.set
        val set = if (changing) "$want°" else degrees(r, true)
        // set temperature with -/+ : right column in the wide card, a bottom row in the tall one
        val (lx, ly, lw) = if (tall) Triple(x, y + 186, w) else Triple(x + w - 150, y + 90, 108f)
        val vy = if (tall) y + 218 else y + 122
        p.centerText(lx, ly, lw, if (changing) "설정 중" else "설정", if (changing) ACCENT else FAINT, Font.CAPTION)
        p.centerText(lx, vy, lw, set, if (changing) ACCENT else (if (r.known) TEXT else FAINT), Font.TITLE)
        if (r.known) {
            val (mx, plx, cy) = if (tall) Triple(x + 52, x + w - 52, y + 236) else Triple(x + w - 172, x + w - 46, y + 140)
            p.circle(mx, cy, 22, WHITE, 34); p.iconCenter(IconId.MINUS, S24, mx, cy, TEXT)
            p.circle(plx, cy, 22, WHITE, 34); p.iconCenter(IconId.PLUS, S24, plx, cy, TEXT)
            p.hitFlash(mx - 32, cy - 32, 64, 64, mx - 22, cy - 22, 44, 44, 22) { _, _ -> c.heatingStep(i, false) }
            p.hitFlash(plx - 32, cy - 32, 64, 64, plx - 22, cy - 22, 44, 44, 22) { _, _ -> c.heatingStep(i, true) }
        }
    }
    private fun drawBoiler() {
        for (i in 0..3) {
            if (portrait) drawRoom(i, 12f + (i % 2) * 294f, 216f + (i / 2) * 322f, 282f, 310f, true)
            else drawRoom(i, 224f + (i % 2) * 396f, 126f + (i / 2) * 204f, 380f, 190f, false)
        }
        val msg = if (c.demo) "체험 모드: 예시 값입니다" else if (c.wallpadLive()) "월패드에서 읽은 값 · 켜기/끄기와 설정 온도를 바꿀 수 있습니다"
            else "${c.wallpadStatusText()} · RS485 ${c.busSourceText()}"
        p.fitText(contentX, if (portrait) 880f else 548f, contentW, msg, if (c.demo) WARN else FAINT, Font.CAPTION)
    }

    // ---------- control ----------
    private fun controlCard(x: Float, y: Float, w: Float, h: Float, card: ControlCard) {
        val d = c.devices()
        p.glass(x, y, w, h, 22)
        p.hit(x, y, w, h, flash = false) { _, _ -> }
        var title: String; var status: String; var detail = ""
        var glyph = IconId.POWER
        var active = false
        var statusColor = MUTED
        var dots = 0; var dotBits = 0
        var gasButton = false
        var action1: String? = null; var action2: String? = null
        when (card.kind) {
            CardKind.GAS -> {
                glyph = IconId.FLAME; title = "가스 밸브"
                if (d.gas.closedAt != 0L) {
                    val mins = (nowMs() - d.gas.closedAt) / 60000
                    status = if (mins == 0L) "방금 잠금 확인" else if (mins < 60) "${mins}분 전 잠금" else "${mins / 60}시간 전 잠금"
                    statusColor = ACCENT
                } else { status = "상태 미확인"; statusColor = FAINT }
                if (c.demo && c.recent(c.demoGasDoneAt, 2500)) { status = "잠금 확인"; statusColor = ACCENT }
                commandStatus(c.commandFor(CommandKind.GAS_CLOSE, 0), "잠금 확인")?.let { status = it.first; statusColor = it.second }
                gasButton = true
            }
            CardKind.LIGHT -> {
                val g = d.lights[card.index]
                glyph = IconId.SUN; title = "조명 ${card.index + 1}"
                val on = Integer.bitCount(g.bits and ((1 shl g.count) - 1))
                status = if (on > 0) "$on/${g.count} 켜짐" else "꺼짐"
                active = on > 0; statusColor = if (active) HEAT else MUTED
                dots = min(g.count, 4); dotBits = g.bits
                val wantOn = c.requested(CommandKind.LIGHT, card.index + 1)?.let { it != 0 } ?: (on > 0)
                action1 = if (wantOn) "끄기" else "켜기"
                commandStatus(c.commandFor(CommandKind.LIGHT, card.index + 1), null)?.let { status = it.first; statusColor = it.second }
            }
            CardKind.VENT -> {
                glyph = IconId.GEAR; title = "환기"
                status = if (!d.vent.on) "꺼짐" else if (d.vent.automatic) "자동" else "${d.vent.speed}단"
                active = d.vent.on; statusColor = if (active) HEAT else MUTED
                action2 = if (c.ventRequested(d.vent).on) "끄기" else "켜기"
                action1 = "풍량"
                commandStatus(c.commandFor(CommandKind.VENT, 0), null)?.let { status = it.first; statusColor = it.second }
            }
            CardKind.OUTLET -> {
                val o = d.outlets[card.index]
                title = "콘센트 ${card.index + 1}"
                status = if (o.mode == 0x10) "차단됨" else if (o.mode == 0x11) "대기전력 차단" else "켜짐"
                detail = "${o.watts}W"
                active = o.mode != 0x10; statusColor = if (active) HEAT else MUTED
                val wantOn = c.requested(CommandKind.OUTLET, card.index + 1)?.let { it != 0 } ?: active
                action1 = if (wantOn) "끄기" else "켜기"
                commandStatus(c.commandFor(CommandKind.OUTLET, card.index + 1), null)?.let { status = it.first; statusColor = it.second }
            }
            CardKind.METER -> {
                val names = listOf("전기", "가스", "수도")
                val e = d.energy[card.index]
                glyph = IconId.BUILDING; title = "${names[card.index]} 사용량"
                status = if (card.index == 0) "${e.value}W" else "%d.%02d".format(e.value / 100, e.value % 100)
                detail = "에너지 미터"; statusColor = TEXT
            }
            CardKind.ENTRANCE -> {
                val en = d.entrance
                glyph = IconId.DOOR; title = "현관 스위치"
                status = if (en.away == 1) "외출 설정" else if (en.away == 0) "외출 해제" else "연결됨"
                detail = "가스 ${if (en.gasClosed < 0) "-" else if (en.gasClosed != 0) "잠김" else "열림"} · 일괄소등 ${if (en.lightsAllOff < 0) "-" else if (en.lightsAllOff != 0) "켜짐" else "꺼짐"}"
                active = en.away == 1; statusColor = if (active) HEAT else MUTED
            }
        }
        val chipFill = if (card.kind == CardKind.GAS) statusColor else HEAT
        p.iconChip(x + 16, y + 16, glyph, if (active) chipFill else WHITE, if (active) 256 else 30, if (active) ON_HEAT else TEXT)
        p.fitText(x + 80, y + 16, w - 96, title, TEXT, Font.BODY)
        p.fitText(x + 80, y + 44, w - 96, status, statusColor, Font.CAPTION)
        if (dots > 0) {
            for (b in 0 until dots) {
                val cx = x + 26 + b * 22; val cy = y + 98
                if (dotBits and (1 shl b) != 0) p.circle(cx, cy, 7, HEAT) else p.shape(cx - 7, cy - 7, 14, 14, 7, MUTED, 200, 1.5f)
            }
        } else if (gasButton) p.text(x + 18, y + 86, "잠그기만 가능", FAINT, Font.CAPTION)
        else if (detail.isNotEmpty() && action2 == null) p.fitText(x + 18, y + 86, w - 36, detail, FAINT, Font.CAPTION)
        val bx = x + w - 16 - 100
        if (gasButton) p.button(bx, y + 72, 100, 40, "잠그기", WHITE, 40, TEXT)
        action1?.let { p.button(bx, y + 72, 100, 40, it, WHITE, 40, TEXT) }
        action2?.let { p.button(x + 16, y + 72, 100, 40, it, WHITE, 40, TEXT) }
        // touch: the bottom band of the card (44 px+), right half = right button, left half = left button
        val band = y + 66; val bh = h - 66
        when (card.kind) {
            CardKind.GAS -> p.hitFlash(x + w / 2, band, w / 2, bh, bx, y + 72, 100, 40, 20) { _, _ -> c.askGasClose() }
            CardKind.LIGHT -> p.hitFlash(x + w / 2, band, w / 2, bh, bx, y + 72, 100, 40, 20) { _, _ -> c.lightTap(card.index) }
            CardKind.OUTLET -> p.hitFlash(x + w / 2, band, w / 2, bh, bx, y + 72, 100, 40, 20) { _, _ -> c.outletTap(card.index) }
            CardKind.VENT -> {
                p.hitFlash(x + w / 2, band, w / 2, bh, bx, y + 72, 100, 40, 20) { _, _ -> c.ventTap(true) }
                p.hitFlash(x, band, w / 2, bh, x + 16, y + 72, 100, 40, 20) { _, _ -> c.ventTap(false) }
            }
            else -> {}
        }
    }
    private fun drawControl() {
        val cards = c.controlCards()
        val cols = if (portrait) 2 else 3; val rows = if (portrait) 5 else 3
        val cw = if (portrait) 282f else 249f; val gx = if (portrait) 12f else 14f; val gy = if (portrait) 8f else 14f
        val shown = min(cards.size, cols * rows)
        for (i in 0 until shown) controlCard(contentX + (i % cols) * (cw + gx), (if (portrait) 216f else 126f) + (i / cols) * (124 + gy), cw, 124f, cards[i])
        val msg = if (c.demo) "체험 모드: 예시 값입니다" else if (cards.size > shown) "장치 ${cards.size}개 중 ${shown}개 표시 · 명령 결과는 장치 응답으로 확인합니다"
            else "월패드 버스에서 읽은 상태 · 명령 결과는 장치 응답으로 확인합니다"
        p.fitText(contentX, if (portrait) 880f else 548f, contentW, msg, if (c.demo) WARN else FAINT, Font.CAPTION)
    }
    private fun drawGasConfirm() {
        p.dim(); p.modal()
        val x = designW / 2 - 220; val y = designH / 2 - 150
        p.shape(x, y, 440, 300, 32, GLASS, 236)
        p.shape(x, y, 440, 300, 32, WHITE, 60, 1.5f)
        p.circle(x + 220, y + 64, 34, WARN)
        p.iconCenter(IconId.FLAME, S32, x + 220, y + 64, ON_WARN)
        p.centerText(x, y + 112, 440, "가스 밸브를 잠글까요?", TEXT, Font.TITLE)
        p.centerText(x, y + 156, 440, "원격으로는 다시 열 수 없습니다", MUTED, Font.CAPTION)
        p.button(x + 28, y + 216, 180, 60, "취소", WHITE, 40, TEXT)
        p.button(x + 232, y + 216, 180, 60, "잠그기", WARN, 256, ON_WARN)
        p.hit(x + 28, y + 216, 180, 60) { _, _ -> c.gasConfirmAnswer(false) }
        p.hit(x + 232, y + 216, 180, 60) { _, _ -> c.gasConfirmAnswer(true) }
    }

    // ---------- calls ----------
    private fun dayText(at: Long, clock: String = ""): String {
        val t = Calendar.getInstance().apply { timeInMillis = at }
        val now = Calendar.getInstance()
        val hm = clock.ifEmpty { "%02d:%02d".format(t.get(Calendar.HOUR_OF_DAY), t.get(Calendar.MINUTE)) }
        val today = t.get(Calendar.YEAR) == now.get(Calendar.YEAR) && t.get(Calendar.DAY_OF_YEAR) == now.get(Calendar.DAY_OF_YEAR)
        return if (today) hm else "${t.get(Calendar.MONTH) + 1}/${t.get(Calendar.DAY_OF_MONTH)} $hm"
    }
    private fun outcomeText(e: CallEntry) = outcomeOnly(e).let { o -> if (e.car || e.caller.isEmpty()) o else if (o.isEmpty()) "발신 ${e.caller}" else "$o · 발신 ${e.caller}" }
    private fun outcomeOnly(e: CallEntry) = when {
        e.car -> if (e.kind == "in") "번호 끝 ${e.plate}" else "번호 끝 ${e.plate} · 알 수 없는 알림"
        e.outcome == "miss" -> "받지 않음"
        e.outcome.isEmpty() -> ""
        else -> {
            val where = when (e.outcome.substringAfter('@', "")) { "here" -> "이 패드에서"; "other" -> "다른 기기에서"; else -> "월패드에서" }
            if (e.outcome.startsWith("open")) "$where 문 열림" else "$where 받음"
        }
    }
    private val playMark = FloatArray(8)
    private fun drawCalls() {
        c.seeCalls()
        val h = if (portrait) 640f else 406f
        val y0 = if (portrait) 216f else 126f
        val x = contentX; val w = contentW
        p.glass(x, y0, w, h, 26)
        p.icon(IconId.BELL, S24, x + 32, y0 + 24, MUTED)
        p.text(x + 66, y0 + 22, "방문 호출 · 차량 입차", TEXT)
        val list = c.callEntries()
        val max = if (portrait) 8 else 5
        val pages = maxOf(1, (list.size + max - 1) / max)
        if (callsPage >= pages) callsPage = pages - 1
        var right = x + w - 32
        if (pages > 1) {   // page buttons (44 px targets)
            p.iconCenter(IconId.DOWN, S24, right - 22, y0 + 34, if (callsPage < pages - 1) TEXT else FAINT)
            p.hit(right - 44, y0 + 12, 44, 44) { _, _ -> if (callsPage < pages - 1) callsPage++ }
            p.iconCenter(IconId.UP, S24, right - 74, y0 + 34, if (callsPage > 0) TEXT else FAINT)
            p.hit(right - 96, y0 + 12, 44, 44) { _, _ -> if (callsPage > 0) callsPage-- }
            val label = "${callsPage + 1}/$pages"
            val lw = p.textWidth(label, Font.CAPTION)
            p.rightText(right - 104, y0 + 24, label, MUTED, Font.CAPTION)
            p.hit(right - 104 - max(lw + 8, 44f), y0 + 12, max(lw + 8, 44f), 44) { _, _ -> callsPage = 0 }   // back to the newest
            right -= 104 + lw + 16
        }
        val ic = c.devices().intercom
        val phase = when (ic.phase) {
            IntercomPhase.RINGING -> if (ic.ringDoor == 1) "현관 벨 울리는 중" else "1층 현관 벨 울리는 중"
            IntercomPhase.CALL -> "인터폰 통화 중"; IntercomPhase.BUSY -> "다른 인터폰 사용 중"
            else -> ""
        }
        if (phase.isNotEmpty()) p.rightText(right, y0 + 24, phase, WARN, Font.CAPTION)
        if (list.isEmpty()) { p.centerText(x, y0 + h / 2 - 14, w, "호출 기록이 없습니다", FAINT); return }
        for (i in 0 until min(list.size - callsPage * max, max)) {
            val e = list[callsPage * max + i]
            val y = y0 + 66 + i * 66
            p.divider(x + 32, y, w - 64)
            p.circle(x + 58, y + 33, 24, WHITE, 30)
            p.iconCenter(if (e.car) IconId.CAR else doorIcons[e.door], S32, x + 58, y + 33, TEXT)
            val title = if (e.car) "차량 입차" else DOOR_NAMES[e.door]
            val sub = outcomeText(e)
            if (sub.isEmpty()) p.text(x + 98, y + 20, title, TEXT)
            else { p.text(x + 98, y + 8, title, TEXT); p.text(x + 98, y + 36, sub, MUTED, Font.CAPTION) }
            val day = dayText(e.at, if (e.car) e.time else "")
            p.rightText(x + w - 32, y + 22, day, MUTED, Font.CAPTION)
            val img = if (e.car) null else photo(e.photo)
            if (img != null) {   // the caller's picture: tap to see it large
                val tx = x + w - 32 - p.textWidth(day, Font.CAPTION) - 16 - 76
                p.image(img, tx, y + 6, 72, 54)
                p.shape(tx, y + 6, 72, 54, 6, WHITE, 60, 1f)
                val name = e.photo; val clip = e.clip
                if (clip.isNotEmpty()) {   // a recording: marked on the picture, and the tap plays it at once
                    p.circle(tx + 36, y + 33, 15, BLACK, 150)
                    playMark[0] = tx + 31; playMark[1] = y + 26; playMark[2] = tx + 43; playMark[3] = y + 33
                    playMark[4] = tx + 31; playMark[5] = y + 40; playMark[6] = tx + 31; playMark[7] = y + 26
                    p.polyline(playMark, 4, WHITE, 256, 3f)
                }
                p.hit(x + 32, y + 1, w - 64, 64, flash = false) { _, _ -> photoOpen = name; clipOpen = clip }
            }
        }
    }

    // ---------- energy (LANcap ELOG / EDAY / ENERGY) ----------
    /** v with dec decimals and thousands commas, "—" for NaN (no String.format in the draw path). */
    private fun num(v: Double, dec: Int): String {
        if (v.isNaN() || v.isInfinite()) return "—"
        var scale = 1L; repeat(dec) { scale *= 10 }
        val r = Math.round(abs(v) * scale)
        val ip = (r / scale).toString(); val fp = (r % scale).toString().padStart(dec, '0')
        val sb = StringBuilder(if (v < 0 && r != 0L) "-" else "")
        for (i in ip.indices) { if (i > 0 && (ip.length - i) % 3 == 0) sb.append(','); sb.append(ip[i]) }
        if (dec > 0) sb.append('.').append(fp)
        return sb.toString()
    }
    private fun hm(epochS: Long): String {
        val c = Calendar.getInstance().apply { timeInMillis = epochS * 1000 }
        val today = Calendar.getInstance()
        val t = two(c.get(Calendar.HOUR_OF_DAY).toLong()) + ":" + two(c.get(Calendar.MINUTE).toLong())
        return if (c.get(Calendar.DAY_OF_YEAR) == today.get(Calendar.DAY_OF_YEAR) && c.get(Calendar.YEAR) == today.get(Calendar.YEAR)) t
            else "${c.get(Calendar.MONTH) + 1}/${c.get(Calendar.DAY_OF_MONTH)} $t"
    }
    private fun drawEnergy() {
        val x = contentX; val w = contentW
        val y1 = if (portrait) 216f else 126f; val h1 = if (portrait) 200f else 172f
        val y2 = y1 + h1 + 12; val h2 = if (portrait) 868f - y2 else 546f - y2
        val log = c.energyLog()
        val k = c.energySel
        val unit = EnergyItems.UNITS[k] + if (EnergyItems.UNIT_SURE[k]) "" else "?"
        val dec = if (k == 0) 1 else 2
        // meters
        p.glass(x, y1, w, h1, 26)
        val cw = (w - 48 - 4 * 8) / 5
        for (i in 0 until EnergyItems.COUNT) {
            val bx = x + 24 + i * (cw + 8); val on = i == k
            p.shape(bx, y1 + 14, cw, 48, 16, if (on) ACCENT else WHITE, if (on) 256 else 24)
            p.centerText(bx, y1 + 14 + (48 - Font.BODY.height) / 2, cw, EnergyItems.NAMES[i], if (on) ON_ACCENT else MUTED)
            p.hit(bx, y1 + 14, cw, 48) { _, _ -> c.energySel = i }
        }
        val midnight = SkyCache.localMidnight(System.currentTimeMillis() / 1000)
        val todayKey = java.util.Calendar.getInstance().let { it.get(java.util.Calendar.YEAR) * 10000 + (it.get(java.util.Calendar.MONTH) + 1) * 100 + it.get(java.util.Calendar.DAY_OF_MONTH) }
        val v = log.view(k, midnight, log.days[todayKey]?.get(k) ?: Double.NaN)
        val colW = (w - 48) / 3; val sy = y1 + 76
        val labels = listOf("오늘 사용", "최근 속도 · 서버 갱신 기준", "검침값")
        val values: List<Pair<String, Int>>
        val notes: List<String>
        if (v == null) {
            values = List(3) { "—" to FAINT }
            notes = listOf("", "", when {
                !c.lancapLive -> "LANcap 연결 없음"
                !c.elogSupported() -> "LANcap이 아직 보내지 않음"
                c.elogState.startsWith("fail:") -> "받지 못함 (${c.elogState.substring(5)})"
                else -> "자료 기다리는 중"
            })
        } else {
            val rate = if (v.lastDelta.isNaN() || v.lastSpan <= 0) Double.NaN else v.lastDelta * 3600 / v.lastSpan
            values = listOf(
                (if (v.today.isNaN()) "—" else "${num(v.today, dec)} $unit") to TEXT,
                (if (v.noUpdate && rate.isNaN()) "갱신 없음" else if (rate.isNaN()) "—" else "${num(rate, dec + 1)} $unit/시") to (if (v.noUpdate) MUTED else TEXT),
                "${num(v.latest, dec)} $unit" to TEXT)
            val sign = if (v.lastDelta < 0) "" else "+"
            val span = if (v.lastSpan <= 0) "" else if (v.lastSpan < 5400) "${v.lastSpan / 60}분 동안 $sign${num(v.lastDelta, dec)}" else "${num(v.lastSpan / 3600.0, 1)}시간 동안 $sign${num(v.lastDelta, dec)}"
            notes = listOf(if (v.today.isNaN()) "오늘 자료 없음" else if (v.todaySince == 0L) "자정 이후" else "${hm(v.todaySince)} 이후 (기록 시작)",
                if (span.isEmpty()) (if (v.noUpdate) "서버 값이 아직 그대로" else "")
                else (if (v.noUpdate) "갱신 없음 · " else "") + span + (if (!v.spanExact) " (추정)" else ""),
                (if (v.updateKnown) "갱신 " else "확인 ") + hm(v.updatedAt))
        }
        for (i in 0..2) {
            val cx = x + 24 + i * colW
            p.text(cx, sy, labels[i], FAINT, Font.CAPTION)
            p.text(cx, sy + 26, values[i].first, values[i].second, if (portrait) Font.BODY else Font.TITLE)
            p.fitText(cx, sy + (if (portrait) 56 else 64), colW - 8, notes[i], MUTED, Font.CAPTION)
        }
        // month: running use, the forecast to the month's end, last month
        p.glass(x, y2, w, h2, 26)
        p.text(x + 24, y2 + 18, "이번 달 누적 · ${EnergyItems.NAMES[k]}", TEXT)
        val ch = log.month(k, System.currentTimeMillis())
        if (ch == null) { p.centerText(x, y2 + h2 / 2 - 12, w, "이번 달 자료가 없습니다", FAINT); return }
        val now = ch.ys.last()
        val summary = "이번 달 ${num(now, dec)} · 월말 예상 " + (if (ch.forecast.isNaN()) "자료 부족" else num(ch.forecast, dec)) +
            (if (ch.lastMonth.isNaN()) "" else " · 지난달 ${num(ch.lastMonth, dec)}") + " $unit"
        p.rightText(x + w - 24, y2 + 22, summary, MUTED, Font.CAPTION)
        val gx = x + 72; val gw = w - 72 - 28; val gy = y2 + 62; val gh = h2 - 62 - 72
        var top = maxOf(now, if (ch.forecast.isNaN()) 0.0 else ch.forecast, if (ch.lastMonth.isNaN()) 0.0 else ch.lastMonth)
        if (top <= 0) top = 1.0
        top *= 1.1
        fun gxOf(d: Float) = gx + gw * d / ch.days
        fun gyOf(u: Double) = (gy + gh - gh * (u.coerceIn(0.0, top) / top)).toFloat()   // a reading below the start (meter changed) stays on the axis
        p.span(gx, gy + gh, gw, WHITE, 60)
        for (f in listOf(0.5, 1.0)) { p.span(gx, gyOf(top / 1.1 * f), gw, WHITE, 18); p.rightText(gx - 8, gyOf(top / 1.1 * f) - 12, num(top / 1.1 * f, if (top > 100) 0 else 1), FAINT, Font.SMALL) }
        for (d in listOf(1, 10, 20, ch.days)) p.centerText(gxOf(d - 0.5f) - 20, gy + gh + 6, 40, "${d}일", FAINT, Font.SMALL)
        if (!ch.lastMonth.isNaN()) {
            val ly = gyOf(ch.lastMonth)
            p.polyline(floatArrayOf(gx, ly, gx + gw, ly), 2, MUTED, 120, 1.5f, 6f)
            p.text(gx + 6, ly - 20, "지난달", MUTED, Font.SMALL)
        }
        val n = ch.xs.size
        val pts = FloatArray(2 * n) { if (it % 2 == 0) gxOf(ch.xs[it / 2]) else gyOf(ch.ys[it / 2]) }
        val est = ch.xs.indexOfFirst { it >= ch.estimatedTo }.coerceAtLeast(0)   // points up to here only join the start
        if (est > 0) p.polyline(pts, est + 1, FAINT, 256, 2.5f, 5f)
        p.polyline(pts.copyOfRange(2 * est, 2 * n), n - est, ACCENT, 256, 3f)
        for (i in est until n) p.circle(pts[2 * i], pts[2 * i + 1], 3.5f, ACCENT)
        if (!ch.forecast.isNaN()) {
            val fx = gxOf(ch.days.toFloat()); val fy = gyOf(ch.forecast)
            p.polyline(floatArrayOf(pts[2 * n - 2], pts[2 * n - 1], fx, fy), 2, WARN, 256, 2.5f, 7f)
            p.circle(fx, fy, 5f, WARN)
        }
        val legend = (if (est > 0) "점선(회색): 1일~첫 기록 추정 · " else "") + (if (!ch.startKnown) "첫 기록부터 · " else "") +
            "주황 점선: 최근 7일 평균 ${num(ch.dailyAvg, dec)} $unit/일로 연장"
        p.fitText(x + 24, y2 + h2 - 34, w - 48, if (ch.dailyAvg.isNaN()) "월말 예상: 자료 부족 (최근 7일 중 2일 이상 필요)" else legend, FAINT, Font.CAPTION)
    }

    // ---------- settings ----------
    private fun roundButton(cx: Float, cy: Float, r: Float, id: IconId) { p.circle(cx, cy, r, WHITE, 34); p.iconCenter(id, S32, cx, cy, TEXT) }
    private fun drawSettings() {
        val x = contentX; val y = if (portrait) 216f else 126f; val w = contentW
        val h = if (portrait) 504f else 420f
        p.glass(x, y, w, h, 26)
        p.icon(IconId.SUN, S24, x + 32, y + 26, MUTED)
        p.text(x + 66, y + 24, "화면 밝기", TEXT)
        p.rightText(x + w - 32, y + 24, "${c.brightness}%", ACCENT)
        val barX = x + 108; val barW = w - 192
        roundButton(x + 62, y + 86, 28f, IconId.MINUS)
        p.shape(barX, y + 82, barW, 8, 4, WHITE, 40)
        val fill = barW * c.brightness / 100
        p.shape(barX, y + 82, fill, 8, 4, ACCENT)
        p.circle(barX + fill, y + 86, 13, WHITE)
        roundButton(x + w - 62, y + 86, 28f, IconId.PLUS)
        p.hit(barX, y + 62, barW, 48, flash = false) { tx, _ -> c.setBrightnessLevel((((tx - barX) * 100 / barW + 5) / 10).toInt() * 10) }
        p.hitCircle(x + 62, y + 86, 36, 28) { _, _ -> c.setBrightnessLevel(c.brightness - 10) }
        p.hitCircle(x + w - 62, y + 86, 36, 28) { _, _ -> c.setBrightnessLevel(c.brightness + 10) }
        // rows: location, touch, wallpad
        fun rowLabel(cy: Float, id: IconId, label: String, iconColor: Int) {
            p.icon(id, S24, x + 32, cy - 12, iconColor)
            p.text(x + 66, cy - Font.BODY.height / 2f, label, TEXT)
        }
        p.divider(x + 32, y + 130, w - 64)
        rowLabel(y + 163, IconId.HOME, "위치", MUTED)
        val (_, _, place) = c.weatherSvc.location()
        val pending = c.weatherSvc.locationPending()
        val placeText = if (pending) "위치 확인 중" else place.ifEmpty { "인터넷 주소로 추정" }
        val placeW = w - 148 - 140
        val shownPlace = placeText
        p.fitText(x + w - 148 - min(p.textWidth(shownPlace, Font.CAPTION), placeW), y + 163 - Font.CAPTION.height / 2f, placeW, shownPlace, if (pending) WARN else MUTED, Font.CAPTION)
        p.button(x + w - 132, y + 139, 100, 48, "변경", WHITE, 34, TEXT)
        p.hitFlash(x + w - 140, y + 132, 116, 64, x + w - 132, y + 139, 100, 48) { _, _ -> c.openPicker(); map.open(c) }
        p.divider(x + 32, y + 196, w - 64)
        rowLabel(y + 229, IconId.CHECK, "터치", ACCENT)
        p.rightText(x + w - 32, y + 229 - Font.CAPTION.height / 2f, "정상", ACCENT, Font.CAPTION)
        p.divider(x + 32, y + 262, w - 64)
        // wallpad: RS485 (EW11), LANcap and the wallpad itself (-.-.-.- = not known yet)
        val lc = c.lancapStatus
        val ws = c.wallpad
        val top = arrayOf("RS485 ${c.busSourceText()}",
            "LANcap ${if (lc.connected) lc.peer else "-.-.-.-"}", "월패드 ${c.wallpadAddr.ifEmpty { "-.-.-.-" }}")
        val bottom = arrayOf(
            if (ws.state != LinkState.CONNECTED) c.wallpadStatusText()
            else if (ws.rsLive) "${if (ws.rsTx) "읽기·명령" else "읽기만"} · 패킷 ${ws.packets % 10000}"
            else "${if (ws.rssi != 0) "WiFi ${ws.rssi}dBm" else "WiFi -dBm"} · 패킷 ${ws.packets % 10000}",
            if (lc.connected) "WiFi ${if (c.lancapRssi != 0) "${c.lancapRssi}" else "-"}dBm · 패킷 ${lc.lines % 10000}"
            else if (c.lancapMissingLong()) "3분 넘게 없음" else if (lc.enabled) "연결 대기" else "꺼짐", "")
        val ink = intArrayOf(if (c.wallpadLive()) ACCENT else MUTED, if (lc.connected) ACCENT else MUTED, if (c.wallpadAddr.isNotEmpty()) TEXT else FAINT)
        val colW = FloatArray(3) { max(p.textWidth(top[it], Font.CAPTION), p.textWidth(bottom[it], Font.SMALL)) }
        val gap = 22f
        val btnY: Float
        if (portrait) {
            rowLabel(y + 290, IconId.BUILDING, "월패드", if (c.wallpadLive()) ACCENT else MUTED)
            // one line per link: address on the left, its signal and count on the right
            for (k in 0..2) {
                val ry = y + 318 + k * 30f
                p.text(x + 66, ry, top[k], ink[k], Font.CAPTION)
                if (bottom[k].isNotEmpty()) p.rightText(x + w - 32, ry + 3, bottom[k], MUTED, Font.SMALL)
            }
            p.divider(x + 32, y + 412, w - 64)
            btnY = y + 428
        } else {
            rowLabel(y + 295, IconId.BUILDING, "월패드", if (c.wallpadLive()) ACCENT else MUTED)
            val total = colW.sum() + 2 * gap
            val cy = y + 295 - (Font.CAPTION.height + Font.SMALL.height) / 2f
            var cx = x + w - 32 - total
            for (k in 0..2) {
                p.text(cx, cy, top[k], ink[k], Font.CAPTION)
                if (bottom[k].isNotEmpty()) p.text(cx, cy + Font.CAPTION.height, bottom[k], MUTED, Font.SMALL)
                cx += colW[k] + gap
            }
            p.divider(x + 32, y + 328, w - 64)
            btnY = y + 344
        }
        val bw = if (portrait) 248f else 256f
        p.button(x + 32, btnY, bw, 56, if (c.demo) "체험 종료" else "체험 시작", if (c.demo) WARN else WHITE, if (c.demo) 256 else 34, if (c.demo) ON_WARN else TEXT)
        p.hit(x + 32, btnY, bw, 56) { _, _ -> c.setDemo(!c.demo) }
        if (c.demo) {
            p.button(x + 48 + bw, btnY, bw, 56, "방문 호출 시험", WHITE, 34, TEXT, IconId.BELL)
            p.hit(x + 48 + bw, btnY, bw, 56) { _, _ -> c.testRing() }
        } else if (lc.enabled) {   // give LANcap a Wi-Fi profile; stands out once LANcap has been gone 3 minutes
            val missing = c.lancapMissingLong()
            p.button(x + 48 + bw, btnY, bw, 56, "LANcap Wi-Fi", if (missing) ACCENT else WHITE, if (missing) 256 else 34, if (missing) ON_ACCENT else TEXT, IconId.GEAR)
            p.hit(x + 48 + bw, btnY, bw, 56) { _, _ -> c.wifi.begin() }
        }
        note("체험 모드는 화면에서만 동작하며 실제 기기를 제어하지 않습니다", FAINT)
    }

    // ---------- LANcap Wi-Fi setup ----------
    /** Where the text fields go (design px) while the form is editable, else null: PanelScreen puts real fields there. */
    /** Where the two text fields go (design px). Computed, not kept from the last draw: composition runs before the
     *  draw and would see a stale value (a field left on screen with the keyboard after the form moved on). */
    fun wifiFieldRects(): Pair<Rect, Rect> {
        val x = designW / 2 - 280; val y = if (portrait) 120f else 14f
        val fx = x + 160; val fw = 560f - 160 - 28; val fh = 52f
        return Rect(fx + 14, y + 74, fx + fw - 84, y + 74 + fh) to Rect(fx + 14, y + 138, fx + fw - 76, y + 138 + fh)
    }
    private fun drawWifiSetup() {
        val w = c.wifi
        p.dim(); p.modal()
        // near the top: the keyboard covers the lower part of the screen (the window is not resized)
        val pw = 560f; val ph = 316f
        val x = designW / 2 - pw / 2; val y = if (portrait) 120f else 14f
        p.shape(x, y, pw, ph, 30, GLASS, 240)
        p.shape(x, y, pw, ph, 30, WHITE, 60, 1.5f)
        p.icon(IconId.GEAR, S24, x + 28, y + 24, ACCENT)
        p.text(x + 62, y + 20, "LANcap Wi-Fi", TEXT, Font.TITLE)
        val via = if (c.lancapStatus.connected && w.lancapMode != "setup") "지금 연결로 보냄" else "설정 망(${WifiSetup.SETUP_SSID})으로 보냄"
        p.rightText(x + pw - 28, y + 30, via, FAINT, Font.SMALL)
        val fx = x + 160; val fw = pw - 160 - 28; val fh = 52f
        val f1 = y + 74; val f2 = y + 138
        p.text(x + 28, f1 + fh / 2 - Font.CAPTION.height / 2f, "Wi-Fi 이름", MUTED, Font.CAPTION)
        p.text(x + 28, f2 + fh / 2 - Font.CAPTION.height / 2f, "비밀번호", MUTED, Font.CAPTION)
        val editing = w.step == WifiSetup.Step.EDIT
        for (fy in floatArrayOf(f1, f2)) p.shape(fx, fy, fw, fh, 14, WHITE, if (editing) 30 else 14, if (editing) 1.2f else 0f)
        if (editing && w.listOpen) {   // the pick list covers the fields: no text fields meanwhile
            p.fitText(fx + 14, f1 + fh / 2 - Font.BODY.height / 2f, fw - 100, w.ssid, TEXT, Font.BODY)
        } else if (editing) {
            p.centerText(fx + fw - 80, f1 + fh / 2 - Font.CAPTION.height / 2f, 80, "목록", ACCENT, Font.CAPTION)
            p.hit(fx + fw - 84, f1 - 6, 84, fh + 12, flash = false) { _, _ -> w.openList(); c.refresh() }
            val tg = Rect(fx + fw - 72, f2, fx + fw, f2 + fh)
            p.centerText(tg.left, f2 + fh / 2 - Font.CAPTION.height / 2f, tg.width, if (w.showPsk) "숨김" else "보기", ACCENT, Font.CAPTION)
            p.hit(tg.left, tg.top - 6, tg.width, tg.height + 12, flash = false) { _, _ -> w.showPsk = !w.showPsk; c.refresh() }
        } else {
            p.fitText(fx + 14, f1 + fh / 2 - Font.BODY.height / 2f, fw - 28, w.ssid, TEXT, Font.BODY)
            p.text(fx + 14, f2 + fh / 2 - Font.BODY.height / 2f, if (w.psk.isEmpty()) "" else "••••••••", FAINT, Font.BODY)
        }
        val ink = when { w.messageBad -> DANGER; w.step == WifiSetup.Step.DONE -> ACCENT; w.busy || w.step == WifiSetup.Step.CHECKING -> WARN; else -> FAINT }
        p.fitText(x + 28, y + 202, pw - 56, w.message, ink, Font.CAPTION)
        val by = y + ph - 24 - 56; val bw = (pw - 56 - 16) / 2
        when (w.step) {
            WifiSetup.Step.EDIT -> {
                p.button(x + 28, by, bw, 56, "취소", WHITE, 34, TEXT)
                p.hit(x + 28, by, bw, 56) { _, _ -> w.close() }
                p.button(x + 44 + bw, by, bw, 56, "보내기", ACCENT, 256, ON_ACCENT, IconId.CHECK)
                p.hit(x + 44 + bw, by, bw, 56) { _, _ -> w.submit(c.lancapStatus.connected) }
                if (w.listOpen) drawWifiList(fx, f1 + fh + 6, fw)
            }
            WifiSetup.Step.DONE -> {
                p.button(x + 28 + bw / 2 + 8, by, bw, 56, "확인", ACCENT, 256, ON_ACCENT, IconId.CHECK)
                p.hit(x + 28 + bw / 2 + 8, by, bw, 56) { _, _ -> w.close() }
            }
            WifiSetup.Step.FAILED -> {
                p.button(x + 28, by, bw, 56, "닫기", WHITE, 34, TEXT)
                p.hit(x + 28, by, bw, 56) { _, _ -> w.close() }
                p.button(x + 44 + bw, by, bw, 56, "다시 입력", ACCENT, 256, ON_ACCENT)
                p.hit(x + 44 + bw, by, bw, 56) { _, _ -> w.edit() }
            }
            else -> {   // joining, linking, sending, checking: only stopping (checking keeps going in the background)
                val label = if (w.step == WifiSetup.Step.CHECKING) "닫기" else "중단"
                p.button(x + 28 + bw / 2 + 8, by, bw, 56, label, WHITE, 34, TEXT)
                p.hit(x + 28 + bw / 2 + 8, by, bw, 56) { _, _ -> if (w.step == WifiSetup.Step.CHECKING) w.hide() else w.close() }
            }
        }
    }

    // Nearby Wi-Fi names under the name field, strongest first, scrolled with a finger (PanelScreen); a tap outside
    // closes it.
    var wifiListRect: Rect? = null; private set
    private var wifiListMax = 0f
    fun scrollWifiList(dy: Float) { c.wifi.listScroll = (c.wifi.listScroll + dy).coerceIn(0f, wifiListMax) }
    private fun drawWifiList(x: Float, y: Float, w: Float) {
        val wf = c.wifi
        p.hit(-1e4f, -1e4f, 3e4f, 3e4f, flash = false) { _, _ -> wf.closeList(); c.refresh() }
        val rowH = 48f; val visible = 5
        val all = wf.networks
        val noteH = if (wf.listNote.isNotEmpty()) rowH else 0f
        val viewH = noteH + minOf(all.size, visible) * rowH
        val h = maxOf(rowH, viewH) + 12
        p.shape(x, y, w, h, 16, GLASS, 252)
        p.shape(x, y, w, h, 16, ACCENT, 120, 1.2f)
        var ry = y + 6
        if (noteH > 0) { p.fitText(x + 16, ry + rowH / 2 - Font.CAPTION.height / 2f, w - 32, wf.listNote, MUTED, Font.CAPTION); ry += rowH }
        val top = ry; val bottom = y + h - 6
        wifiListMax = maxOf(0f, all.size * rowH - (bottom - top))
        wf.listScroll = wf.listScroll.coerceIn(0f, wifiListMax)
        wifiListRect = Rect(x, top, x + w, bottom)
        p.d.clipRect(p.px(x), p.py(top), p.px(x + w), p.py(bottom)) {
            for ((k, n) in all.withIndex()) {
                val r0 = top + k * rowH - wf.listScroll
                if (r0 + rowH <= top || r0 >= bottom) continue
                if (k > 0) p.span(x + 16, r0, w - 32, WHITE, 20)
                val ink = if (n.ssid == wf.ssid) ACCENT else TEXT
                val sig = "${n.rssi}dBm"
                p.fitText(x + 16, r0 + rowH / 2 - Font.BODY.height / 2f, w - 32 - p.textWidth(sig, Font.SMALL) - 12, n.ssid, ink, Font.BODY)
                p.rightText(x + w - 16, r0 + rowH / 2 - Font.SMALL.height / 2f, sig, if (n.rssi >= -67) MUTED else FAINT, Font.SMALL)
                val t = maxOf(r0, top); val b = minOf(r0 + rowH, bottom)   // only the part in view takes taps
                p.hit(x, t, w, b - t, flash = false) { _, _ -> wf.pick(n.ssid); c.refresh() }
            }
        }
        if (wifiListMax > 0) {   // scroll bar
            val trackH = bottom - top; val barH = maxOf(24f, trackH * trackH / (trackH + wifiListMax))
            val barY = top + (trackH - barH) * wf.listScroll / wifiListMax
            p.shape(x + w - 6, barY, 3, barH, 1.5f, WHITE, 90)
        }
    }

    // ---------- overlays ----------
    private fun drawRingOverlay() {
        if (c.ringStation.isEmpty()) { drawRingCompact(); return }
        // A lobby call from LANcap: the caller's video (all panels see it while it rings), the call's details and
        // answer / open door / hang up (LANcap's intercom relay; the panel hangs up by itself 10 s after opening).
        p.dim(); p.modal()
        val pw = if (portrait) 560f else 860f; val ph = if (portrait) 780f else 440f
        val x = designW / 2 - pw / 2; val y = designH / 2 - ph / 2
        p.shape(x, y, pw, ph, 34, GLASS, 236)
        p.shape(x, y, pw, ph, 34, WARN, 200, 2f)
        val vw = if (portrait) 512f else 528f; val vh = vw * 3 / 4
        val vx = x + 24; val vy = y + 24
        p.shape(vx, vy, vw, vh, 18, BLACK, 200)
        val img = videoFrame()
        if (img != null && c.ringVideo) p.image(img, vx, vy, vw, vh)
        else {
            val st = c.video.state
            val msg = when {
                !c.ringVideo -> "영상 없음 · LANcap 연결 필요"
                st == VideoLink.State.CONNECTING || (st == VideoLink.State.LIVE) -> "영상 연결 중"
                st == VideoLink.State.FAILED -> "영상을 받을 수 없습니다"
                else -> "영상이 끝났습니다"
            }
            p.centerText(vx, vy + vh / 2 - 14, vw, msg, FAINT)
        }
        p.shape(vx, vy, vw, vh, 18, WHITE, 50, 1.2f)
        val ix = if (portrait) x else vx + vw; val iw = if (portrait) pw else pw - (vw + 24)
        val iy = if (portrait) vy + vh + 12 else y + 20
        p.circle(ix + iw / 2, iy + 64, 44, WARN, 40)
        p.circle(ix + iw / 2, iy + 64, 34, WARN)
        p.iconCenter(doorIcons[c.activeRing], S56, ix + iw / 2, iy + 64, ON_WARN)
        p.centerText(ix, iy + 124, iw, "방문 호출", WARN, Font.CAPTION)
        p.centerText(ix, iy + 152, iw, DOOR_NAMES[c.activeRing], TEXT, Font.TITLE)
        p.centerText(ix, iy + 196, iw, c.formatAgo(c.activeRingAt), MUTED, Font.CAPTION)
        val left = c.hangupSecondsLeft()
        val (status, ink) = when {
            left >= 0 -> "문 열기 보냄 · ${left}초 뒤 끊음" to WARN
            c.talkError.isNotEmpty() -> c.talkError to DANGER
            c.talk == PanelController.Talk.ANSWERING -> "연결 중" to MUTED
            c.openPending -> "문 여는 중" to MUTED
            c.talk == PanelController.Talk.TALKING -> "통화 중" to ACCENT
            else -> "월패드에서도 받을 수 있습니다" to FAINT
        }
        p.centerText(ix, iy + 222, iw, status, ink, Font.CAPTION)
        // two buttons: the main action (answer, or open the door while talking) and close / hang up
        val bh = 64f; val gap = 12f
        val bw = if (portrait) (pw - 48 - gap) / 2 else iw - 48
        val b1x = if (portrait) x + 24 else ix + 24; val b1y = if (portrait) y + ph - 24 - bh else y + ph - 24 - bh * 2 - gap
        val b2x = if (portrait) b1x + bw + gap else b1x; val b2y = y + ph - 24 - bh
        when (c.talk) {
            PanelController.Talk.NONE ->
                if (c.canAnswer()) {
                    p.button(b1x, b1y, bw, bh, "통화", ACCENT, 256, ON_ACCENT, IconId.HEADSET)
                    p.hit(b1x, b1y, bw, bh) { _, _ -> c.answerCall() }
                } else p.button(b1x, b1y, bw, bh, "통화 불가", WHITE, 20, FAINT, IconId.HEADSET)
            PanelController.Talk.ANSWERING -> p.button(b1x, b1y, bw, bh, "연결 중", WHITE, 20, FAINT, IconId.HEADSET)
            PanelController.Talk.TALKING ->
                if (c.canOpenDoor()) {
                    p.button(b1x, b1y, bw, bh, if (left >= 0) "다시 열기" else "문 열기", ACCENT, 256, ON_ACCENT, IconId.DOOR)
                    p.hit(b1x, b1y, bw, bh) { _, _ -> c.openDoor() }
                } else p.button(b1x, b1y, bw, bh, if (c.doorOpenable()) "문 열기" else "통화 중", WHITE, 20, FAINT, IconId.DOOR)
        }
        if (c.talk == PanelController.Talk.NONE) {
            p.button(b2x, b2y, bw, bh, "닫기", WHITE, 34, TEXT, IconId.CHECK)
            p.hit(b2x, b2y, bw, bh) { _, _ -> c.dismissRing() }
        } else {
            p.button(b2x, b2y, bw, bh, if (left >= 0) "지금 끊기" else "끊기", DANGER, 256, ON_WARN, IconId.POWER)
            p.hit(b2x, b2y, bw, bh) { _, _ -> c.hangUp() }
        }
    }
    private fun drawRingCompact() {
        p.dim(); p.modal()
        val x = designW / 2 - 250; val y = designH / 2 - 212
        p.shape(x, y, 500, 424, 34, GLASS, 236)
        p.shape(x, y, 500, 424, 34, WARN, 200, 2f)
        p.circle(x + 250, y + 90, 52, WARN, 40)
        p.circle(x + 250, y + 90, 40, WARN)
        p.iconCenter(doorIcons[c.activeRing], S56, x + 250, y + 90, ON_WARN)
        p.centerText(x, y + 164, 500, "방문 호출", WARN, Font.CAPTION)
        p.centerText(x, y + 194, 500, DOOR_NAMES[c.activeRing], TEXT, Font.TITLE)
        p.centerText(x, y + 242, 500, "일방 호출 · ${c.formatAgo(c.activeRingAt)}", MUTED, Font.CAPTION)
        p.button(x + 120, y + 324, 260, 68, "확인", ACCENT, 256, ON_ACCENT, IconId.CHECK)
        p.hit(x + 120, y + 324, 260, 68) { _, _ -> c.dismissRing() }
    }
    /** Where the photo (or its clip) goes in the photo popup (design px); computed, like wifiFieldRects. */
    fun clipBox(): Rect {
        val ih = min(512f * 3 / 4, designH - 40 - 48 - 92)   // 4:3, fits the screen with the buttons
        val pw = ih * 4 / 3 + 48
        val x = designW / 2 - pw / 2; val y = designH / 2 - (ih + 48 + 92) / 2
        return Rect(x + 24, y + 24, x + pw - 24, y + 24 + ih)
    }
    private fun drawPhoto() {
        val img = photo(photoOpen) ?: run { photoOpen = ""; clipOpen = ""; return }
        val clip = c.callEntries().firstOrNull { !it.car && it.photo == photoOpen }?.clip ?: ""
        if (clip.isEmpty()) clipOpen = ""
        p.dim(); p.modal()
        val r = clipBox()
        val pw = r.width + 48; val ph = r.height + 48 + 92
        val x = r.left - 24; val y = r.top - 24
        p.shape(x, y, pw, ph, 34, GLASS, 236)
        p.shape(x, y, pw, ph, 34, WHITE, 60, 1.2f)
        if (clipOpen.isEmpty()) p.image(img, r.left, r.top, r.width, r.height)
        else p.shape(r.left, r.top, r.width, r.height, 0, BLACK, 256)   // under the video view
        val by = y + ph - 24 - 68
        if (clip.isEmpty()) {
            p.button(x + pw / 2 - 130, by, 260, 68, "닫기", ACCENT, 256, ON_ACCENT, IconId.CHECK)
            p.hit(x + pw / 2 - 130, by, 260, 68) { _, _ -> photoOpen = "" }
        } else {   // the call's recording: play it here (picture and both voices)
            p.button(x + pw / 2 - 240, by, 220, 68, if (clipOpen.isEmpty()) "영상 재생" else "사진 보기", WHITE, 40, TEXT)
            p.hit(x + pw / 2 - 240, by, 220, 68) { _, _ -> clipOpen = if (clipOpen.isEmpty()) clip else "" }
            p.button(x + pw / 2 + 20, by, 220, 68, "닫기", ACCENT, 256, ON_ACCENT, IconId.CHECK)
            p.hit(x + pw / 2 + 20, by, 220, 68) { _, _ -> photoOpen = ""; clipOpen = "" }
        }
    }
}
