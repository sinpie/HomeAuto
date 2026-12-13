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
import com.homepanel.tab.core.EnergyLog
import com.homepanel.tab.core.EnergyStats
import com.homepanel.tab.core.Page
import com.homepanel.tab.core.RecItem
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

private const val PICTURES_MAX = 12 * 1024 * 1024   // about 30 visit pictures of 352 x 288
private const val BOLT_UP = 10f                     // WX_BOLT sits low in its box (it hangs under a cloud)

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
        Page.CONTROL to IconId.POWER, Page.ENERGY to IconId.WX_BOLT, Page.CALLS to IconId.BELL, Page.CCTV to IconId.CCTV, Page.SETTINGS to IconId.GEAR)
    private val doorIcons = listOf(IconId.DOOR, IconId.BUILDING, IconId.PARKING, IconId.BUILDING, IconId.HEADSET, IconId.HEADSET)
    // calls page: which page of the history, and the photo shown large ("" = none)
    private var callsPage = 0
    private var photoOpen = ""
    var clipOpen = ""; private set   // the clip playing in the photo popup (PanelScreen puts a video view over clipBox)
    // Photos (v<at>.jpg) and recordings' thumbnails (r<id>.jpg): read and decoded on a thread of their own, kept up to
    // PICTURES_MAX bytes while the history is shown, dropped when another page is.
    private val pictures = object : android.util.LruCache<String, ImageBitmap>(PICTURES_MAX) { override fun sizeOf(key: String, value: ImageBitmap) = value.width * value.height * 4 }
    private val pictureMiss = HashMap<String, Long>()
    private val pictureAsked = HashSet<String>()
    private val picturesIn = java.util.concurrent.ConcurrentLinkedQueue<Pair<String, Bitmap?>>()
    private val pictureThread = java.util.concurrent.ThreadPoolExecutor(0, 1, 10, java.util.concurrent.TimeUnit.SECONDS, java.util.concurrent.LinkedBlockingQueue()) { r -> Thread(r, "pictures").apply { isDaemon = true } }
    private fun picture(name: String): ImageBitmap? {
        while (true) {
            val (n, b) = picturesIn.poll() ?: break
            pictureAsked -= n
            if (b != null) { pictures.put(n, b.asImageBitmap()); pictureMiss -= n } else pictureMiss[n] = nowMs()
        }
        if (name.isEmpty()) return null
        pictures.get(name)?.let { return it }
        c.calls.freshPhoto(name)?.let { b -> return b.asImageBitmap().also { pictures.put(name, it) } }
        pictureMiss[name]?.let { if (nowMs() - it < 2000) return null }   // not there a moment ago: not looked for on every frame
        if (pictureAsked.add(name)) pictureThread.execute {
            picturesIn.add(name to try { c.calls.readPhoto(name) } catch (_: Throwable) { null })
            c.invalidate()
        }
        return null
    }
    private var frameSrc: Bitmap? = null; private var frameImg: ImageBitmap? = null
    // recordings kept on LANcap: thumbnails (r<id>.jpg), the player's picture
    private var recFrameSrc: Bitmap? = null; private var recFrameImg: ImageBitmap? = null
    private fun recThumb(id: Long): ImageBitmap? = picture(c.calls.recThumbName(id))
    private var cctvSrc: Bitmap? = null; private var cctvImg: ImageBitmap? = null
    private fun cctvFrame(): ImageBitmap? {
        val f = c.recPlayer.cctvFrame ?: run { cctvSrc = null; cctvImg = null; return null }
        if (f !== cctvSrc) { cctvSrc = f; cctvImg = f.asImageBitmap() }
        return cctvImg
    }
    private fun recFrame(): ImageBitmap? {
        val f = c.recPlayer.frame ?: return null
        if (f !== recFrameSrc) { recFrameSrc = f; recFrameImg = f.asImageBitmap() }
        return recFrameImg
    }
    private fun photo(name: String): ImageBitmap? = picture(name)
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
        scrollRect = null
        if (c.dimmed) { photoOpen = ""; clipOpen = "" }   // nobody looks at it any more, and the page under it may have changed
        if (c.page != scrollPage) { if (scrollPage == Page.CALLS) { pictures.evictAll(); pictureMiss.clear() }; scrollPage = c.page; scrollY = 0f; scrollMax = 0f }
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
                Page.CONTROL -> drawControl(); Page.ENERGY -> drawEnergy(); Page.CALLS -> drawCalls(); Page.CCTV -> drawCctv(); Page.SETTINGS -> drawSettings()
            }
        }
        drawNotice()
        if (c.gasConfirm) drawGasConfirm()
        wifiListRect = null
        if (c.gasConfirm || c.wifi.open || c.activeRing >= 0 || photoOpen.isNotEmpty() || c.recOpen != 0L) scrollRect = null   // an overlay: the pane under it does not scroll
        if (c.wifi.open && c.activeRing < 0) drawWifiSetup()
        if (c.activeRing >= 0) { photoOpen = ""; clipOpen = ""; DrawStats.time("ring") { drawRingOverlay() } }   // a call closes the picture popup (its recording would start again after the call)
        else if (photoOpen.isNotEmpty()) drawPhoto()
        else if (c.recOpen != 0L) DrawStats.time("rec") { drawRecPlayer() }
        if (c.activeRing < 0 && c.updates?.installing == true) { scrollRect = null; drawInstalling() }   // a call goes over it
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
        val pitch = if (pages.size > 7) 54 else if (pages.size > 6) 61 else 66   // seven or eight pages still end above the date
        pages.forEachIndexed { k, pg ->
            val y = 112 + k * pitch
            val on = c.page == pg
            if (on) { p.shape(24, y, 160, 54, 16, WHITE, 30); p.shape(24, y + 15, 4, 24, 2, ACCENT) }
            if (pg == Page.ENERGY) p.iconCenter(IconId.WX_BOLT, 40, 54, y + 27 - BOLT_UP, if (on) ACCENT else FAINT)   // the bolt is drawn small in its box
            else p.icon(pageIcons.getValue(pg), S24, 42, y + 15, if (on) ACCENT else FAINT)
            p.text(78, y + (54 - Font.BODY.height) / 2, pg.title, if (on) TEXT else MUTED)
            if (pg == Page.CALLS && c.totalRings != c.seenRings && c.page != Page.CALLS) p.circle(168, y + 27, 5, WARN)
            if (pg == Page.SETTINGS && c.page != Page.SETTINGS && c.updates?.link?.newer() == true) p.circle(168, y + 27, 5, ACCENT)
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
            p.iconCenter(pageIcons.getValue(pg), if (pg == Page.ENERGY) 40 else S24, x + iw / 2, 950f - (if (pg == Page.ENERGY) BOLT_UP else 0f), if (on) ACCENT else FAINT)
            p.centerText(x, 970, iw, if (p.textWidth(pg.title, Font.CAPTION) > iw - 4) pg.title.substringBefore(' ') else pg.title, if (on) TEXT else MUTED, Font.CAPTION)
            if (pg == Page.CALLS && c.totalRings != c.seenRings && c.page != Page.CALLS) p.circle(x + iw / 2 + 20, 940, 5, WARN)
            if (pg == Page.SETTINGS && c.page != Page.SETTINGS && c.updates?.link?.newer() == true) p.circle(x + iw / 2 + 20, 940, 5, ACCENT)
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
        val (ev, evAt) = if (c.skyReady()) c.skyEvent() else (null to 0L)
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
            drawEclipseHalf(ev, x + 176, y, w - 176, h, evAt)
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
            if (e != null && !e.car && e.photo.isNotEmpty()) { photoOpen = e.photo; clipOpen = e.clip }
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
        val line = if (c.demo || !wx.valid || msg.startsWith("날씨 갱신")) "" else homeEnergyLine()
        if (line.isEmpty()) note(msg, if (c.demo) WARN else FAINT)
        else {   // one tap from home to the energy report
            note(line, MUTED)
            p.icon(IconId.CHEVRON, S24, min(contentX + p.textWidth(line, Font.CAPTION) + 6, contentX + contentW - 24), noteY, FAINT)
            p.hit(contentX, noteY - 10, contentW, 44, flash = false) { _, _ -> c.energySel = 0; c.go(Page.ENERGY); c.energyView = 0 }   // the line's own figures: the summary
        }
    }
    /** "오늘 전기 .. · 이번 달 .. · 월말 예상 .." from what is known ("" when nothing is). */
    private var energyLineKey: List<Any?> = emptyList(); private var energyLine = ""
    private fun homeEnergyLine(): String {   // worked out once a minute and at a new reading, not on every redraw
        val log = c.energyLog(); val now = System.currentTimeMillis()
        val key = listOf(now / 60000, log.samples.lastOrNull()?.at, log.days.size, c.energyPosted(0))
        if (key != energyLineKey) { energyLine = makeEnergyLine(log, now); energyLineKey = key }
        return energyLine
    }
    private fun makeEnergyLine(log: com.homepanel.tab.core.EnergyLog, now: Long): String {
        val key = Calendar.getInstance().let { it.get(Calendar.YEAR) * 10000 + (it.get(Calendar.MONTH) + 1) * 100 + it.get(Calendar.DAY_OF_MONTH) }
        val today = log.view(0, SkyCache.localMidnight(now / 1000), log.days[key]?.get(0) ?: Double.NaN)?.today ?: Double.NaN
        val soFar = EnergyStats.monthSoFar(log, 0, now)
        val forecast = EnergyStats.forecast(log, 0, now).first
        if (today.isNaN() && soFar.isNaN()) return ""
        return "전기" + (if (today.isNaN()) "" else " ${if (c.energyPosted(0)) "어제" else "오늘"} ${nf(today, 1)}") + (if (soFar.isNaN()) "" else " · 이번 달 ${nf(soFar, 1)}") +
            (if (forecast.isNaN()) "" else " · 월말 예상 ${nf(forecast, 1)}") + " kWh"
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
        val hms = two(h) + ":" + two(m) + (if (c.dimmed) "" else ":" + two(s))   // dark: redrawn once a minute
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
        val top = if (portrait) 216f else 126f; val pitch = 124 + gy
        val viewH = rows * pitch - gy
        val allRows = (cards.size + cols - 1) / cols
        scrollMax = max(0f, allRows * pitch - gy - viewH)
        if (scrollY > scrollMax) scrollY = scrollMax
        if (scrollMax > 0) {   // more cards than fit: the cards scroll under a finger
            val hits0 = p.hits.size
            p.d.clipRect(p.px(contentX), p.py(top), p.px(contentX + contentW), p.py(top + viewH)) {
                for (i in cards.indices) {
                    val cy = top + (i / cols) * pitch - scrollY
                    if (cy + 124 > top && cy < top + viewH) controlCard(contentX + (i % cols) * (cw + gx), cy, cw, 124f, cards[i])
                }
            }
            p.clipHits(hits0, top, top + viewH)
            scrollRect = Rect(contentX, top, contentX + contentW, top + viewH)
            scrollBar(contentX + contentW + 4, top + 8, top + viewH - 8)
        } else for (i in cards.indices) controlCard(contentX + (i % cols) * (cw + gx), top + (i / cols) * pitch, cw, 124f, cards[i])
        val msg = if (c.demo) "체험 모드: 예시 값입니다" else if (scrollMax > 0) "장치 ${cards.size}개 · 위아래로 밀어 더 볼 수 있습니다 · 명령 결과는 장치 응답으로 확인합니다"
            else "월패드 버스에서 읽은 상태 · 명령 결과는 장치 응답으로 확인합니다"
        p.fitText(contentX, if (portrait) 880f else 548f, contentW, msg, if (c.demo) WARN else FAINT, Font.CAPTION)
    }
    /** While Android takes the update in (Updates.Phase): nothing else can be pressed. */
    private fun drawInstalling() {
        val u = c.updates ?: return
        p.dim(); p.modal()
        val w = 480f; val x = designW / 2 - w / 2; val y = designH / 2 - 140
        p.shape(x, y, w, 280, 32, GLASS, 244)
        p.shape(x, y, w, 280, 32, WHITE, 60, 1.5f)
        p.circle(x + w / 2, y + 60, 34, ACCENT)
        p.iconCenter(IconId.DOWN, S32, x + w / 2, y + 60, ON_ACCENT)
        val now = u.phase == com.homepanel.tab.core.Updates.Phase.INSTALLING
        p.centerText(x, y + 108, w, if (now) "새 버전을 설치하는 중" else "설치를 준비하는 중", TEXT, Font.TITLE)
        for (k in 0..2) p.circle(x + w / 2 - 24 + k * 24, y + 164, 5, if (k == u.dot()) ACCENT else WHITE, if (k == u.dot()) 256 else 70)
        p.centerText(x, y + 190, w, if (now) "Google의 앱 검사 창이 뜨면 골라 주세요 · 1분쯤 걸립니다" else "잠시 뒤 Android가 설치할지 묻습니다", MUTED, Font.CAPTION)
        p.centerText(x, y + 222, w, "앱이 10초쯤 꺼졌다가 저절로 다시 켜집니다", MUTED, Font.CAPTION)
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
    private val playMark = FloatArray(6)
    /** A filled play mark centred at (cx, cy), r its size. */
    private fun playTriangle(cx: Float, cy: Float, r: Float, ink: Int) {
        playMark[0] = cx - r * 0.42f; playMark[1] = cy - r * 0.62f; playMark[2] = cx + r * 0.62f; playMark[3] = cy
        playMark[4] = cx - r * 0.42f; playMark[5] = cy + r * 0.62f
        p.fill(playMark, 3, ink)
    }
    private fun pauseBars(cx: Float, cy: Float, r: Float, ink: Int) {
        p.shape(cx - r * 0.5f, cy - r * 0.6f, r * 0.34f, r * 1.2f, 2, ink)
        p.shape(cx + r * 0.16f, cy - r * 0.6f, r * 0.34f, r * 1.2f, 2, ink)
    }
    /** Page buttons at the top right of a box (44 px targets); returns where the space left of them ends. */
    private fun pageButtons(right: Float, y0: Float, cur: Int, pages: Int, set: (Int) -> Unit): Float {
        if (pages <= 1) return right
        p.iconCenter(IconId.DOWN, S24, right - 22, y0 + 34, if (cur < pages - 1) TEXT else FAINT)
        p.hit(right - 44, y0 + 12, 44, 44) { _, _ -> if (cur < pages - 1) set(cur + 1) }
        p.iconCenter(IconId.UP, S24, right - 74, y0 + 34, if (cur > 0) TEXT else FAINT)
        p.hit(right - 96, y0 + 12, 44, 44) { _, _ -> if (cur > 0) set(cur - 1) }
        val label = "${cur + 1}/$pages"
        val lw = p.textWidth(label, Font.CAPTION)
        p.rightText(right - 104, y0 + 24, label, MUTED, Font.CAPTION)
        p.hit(right - 104 - max(lw + 8, 44f), y0 + 12, max(lw + 8, 44f), 44) { _, _ -> set(0) }   // back to the newest
        return right - (104 + lw + 16)
    }
    private fun mmss(s: Int) = "${s / 60}:${two((s % 60).toLong())}"
    private fun recPlace(r: RecItem) = c.recEntry(r)?.let { DOOR_NAMES[it.door] } ?: com.homepanel.tab.core.doorOfKind(r.kind)?.let { DOOR_NAMES[it] } ?: DOOR_NAMES[3]
    private fun recWhat(r: RecItem) = when {
        r.running -> "녹화 중"
        r.opened -> "문 열림"
        'p' in r.flags -> "패드에서 받음"
        'w' in r.flags -> "월패드에서 받음"
        else -> "받지 않음"
    }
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
        val right = pageButtons(x + w - 32, y0, callsPage, pages) { callsPage = it }
        val ic = c.devices().intercom
        val phase = when (ic.phase) {
            IntercomPhase.RINGING -> if (ic.ringDoor == 1) "현관 벨 울리는 중" else "1층 현관 벨 울리는 중"
            IntercomPhase.CALL -> "인터폰 통화 중"; IntercomPhase.BUSY -> "다른 인터폰 사용 중"
            else -> ""
        }
        if (phase.isNotEmpty()) p.rightText(right, y0 + 24, phase, WARN, Font.CAPTION)
        if (list.isEmpty()) { p.centerText(x, y0 + h / 2 - 14, w, "호출 기록이 없습니다", FAINT); return }
        // the recordings LANcap keeps are listed (and matched to these entries) as far back as this page goes
        list.getOrNull(min(list.size, (callsPage + 1) * max) - 1)?.let { c.recNeedOlder(it.at) }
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
            if (e.car) continue
            val rec = c.recFor(e)   // LANcap's recording of this call (whole call, both voices) comes before the pad's own clip
            val img = photo(e.photo) ?: rec?.let { recThumb(it.id) }
            if (img == null && rec == null) continue
            val tx = x + w - 32 - p.textWidth(day, Font.CAPTION) - 16 - 76
            if (img != null) p.image(img, tx, y + 6, 72, 54) else p.shape(tx, y + 6, 72, 54, 6, BLACK, 170)
            p.shape(tx, y + 6, 72, 54, 6, WHITE, 60, 1f)
            val name = e.photo; val clip = e.clip; val rid = rec?.id ?: 0L
            if (rec != null) {   // a recording (LANcap's): marked on the picture with its length, the tap plays it at once
                p.circle(tx + 36, y + 27, 13, BLACK, 150)
                playTriangle(tx + 37, y + 27, 11f, WHITE)
                val d = if (rec.running) "녹화 중" else mmss(rec.sec)
                val dw = p.textWidth(d, Font.SMALL) + 10
                p.shape(tx + 72 - dw - 3, y + 6 + 54 - 21, dw, 18, 9, if (rec.running) DANGER else BLACK, 200)
                p.centerText(tx + 72 - dw - 3, y + 6 + 54 - 21, dw, d, WHITE, Font.SMALL)
            } else if (clip.isNotEmpty()) {   // this pad's own recording (when LANcap could not record)
                p.circle(tx + 36, y + 33, 15, BLACK, 150)
                playTriangle(tx + 37, y + 33, 13f, WHITE)
            }
            val running = rec?.running == true
            if (rid != 0L) p.hit(x + 32, y + 1, w - 64, 64, flash = false) { _, _ -> if (running) c.notice("아직 녹화 중입니다") else c.openRec(rid) }
            else if (img != null && name.isNotEmpty()) p.hit(x + 32, y + 1, w - 64, 64, flash = false) { _, _ -> photoOpen = name; clipOpen = clip }
        }
    }

    /** The player: a recording kept on LANcap, picture and both voices, with a seek bar, 10 s steps, the recordings
     *  before and after it, and delete (asked first: it goes from every pad). */
    /** The complex's CCTV: the live channels LANcap found (CCTV|S), the chosen one's pictures as they come. */
    private fun drawCctv() {
        val x = contentX; val w = contentW
        val y0 = if (portrait) 216f else 126f
        val h = if (portrait) 690f else 460f
        p.glass(x, y0, w, h, 26)
        val chans = c.cctvChannels()
        val pl = c.recPlayer
        if (chans.isEmpty()) {
            if (c.cctvLive == null) { p.centerText(x, y0 + h / 2 - 12, w, "LANcap에 연결하는 중입니다", FAINT); return }
            p.centerText(x, y0 + h / 2 - 30, w, if (c.cctvLive?.all { it == '-' } == true) "카메라를 확인하는 중입니다" else "응답하는 카메라가 없습니다", FAINT)
            p.centerText(x, y0 + h / 2 + 6, w, "LANcap이 한 시간마다 다시 확인합니다", FAINT, Font.CAPTION)
            return
        }
        // the picture: as large as fits, buttons beside it (landscape) or under it (portrait)
        val bw = if (portrait) 0f else 168f
        val vx = x + 22; val vy = y0 + 22
        val vw = w - 44 - (if (portrait) 0f else bw + 18)
        val vh = if (portrait) vw * 3 / 4 else h - 44
        p.shape(vx, vy, vw, vh, 14, BLACK, 256)
        val showing = !c.dimmed && pl.cctvCh == c.cctvCh && pl.cctvAsked == c.cctvCh
        val img = if (showing) cctvFrame() else null
        if (img != null) {
            val k = min(vw / img.width, vh / img.height)
            p.image(img, vx + (vw - img.width * k) / 2, vy + (vh - img.height * k) / 2, img.width * k, img.height * k)
        }
        val status = when {
            c.activeRing >= 0 || c.talk != PanelController.Talk.NONE -> "통화 중에는 볼 수 없습니다"
            pl.state == com.homepanel.tab.link.RecPlayer.State.FAILED -> "LANcap에 연결할 수 없습니다"
            !pl.ready() -> "연결 중"
            pl.cctvAsked == 0 && pl.cctvEnded.isNotEmpty() -> when (pl.cctvEnded) {
                "gone" -> "이 카메라가 응답하지 않습니다"; "off" -> "CCTV가 꺼져 있습니다"; "busy" -> "지금은 볼 수 없습니다"
                "call" -> "호출이 와서 멈췄습니다"; else -> "다시 연결하는 중"
            }
            c.dimmed -> ""   // stopped (C0) until the screen is touched
            img == null || c.cctvLate() -> "화면을 받는 중"
            else -> ""
        }
        if (status.isNotEmpty()) {
            val sw = p.textWidth(status, Font.CAPTION) + 32
            p.shape(vx + vw / 2 - sw / 2, vy + vh / 2 - 17, sw, 34, 17, BLACK, 200)
            p.centerText(vx + vw / 2 - sw / 2, vy + vh / 2 - 12, sw, status, TEXT, Font.CAPTION)
        }
        p.hit(vx, vy, vw, vh, flash = false) { _, _ -> c.cctvRetry() }
        // one button per live channel
        chans.forEachIndexed { i, ch ->
            val on = ch == c.cctvCh
            val (bx, by, bwd) = if (portrait) Triple(vx + (i % 2) * ((vw + 16) / 2), vy + vh + 22 + (i / 2) * 74, (vw - 16) / 2)
                                else Triple(vx + vw + 18, vy + i * 74, bw)
            p.button(bx, by, bwd, 60, "카메라 $ch", if (on) ACCENT else WHITE, if (on) 256 else 30, if (on) ON_ACCENT else TEXT, IconId.CCTV)
            p.hit(bx, by, bwd, 60) { _, _ -> c.cctvPick(ch) }
        }
    }

    private fun drawRecPlayer() {
        val it = c.recs.items.firstOrNull { r -> r.id == c.recOpen } ?: run { c.closeRec(); return }
        val pl = c.recPlayer
        p.dim(); p.modal()
        val x0 = if (portrait) 16f else 20f; val y0 = if (portrait) 44f else 14f
        val pw = designW - 2 * x0; val ph = if (portrait) 936f else designH - 28
        p.shape(x0, y0, pw, ph, 30, GLASS, 252)
        p.shape(x0, y0, pw, ph, 30, WHITE, 60, 1.2f)
        // the picture (4:3)
        val vx = x0 + 22; val vy = y0 + 22
        val vh = if (portrait) (pw - 44) * 3 / 4 else 404f
        val vw = vh * 4 / 3
        p.shape(vx, vy, vw, vh, 14, BLACK, 256)
        val img = (if (pl.frameId == it.id) recFrame() else null) ?: recThumb(it.id)
        if (img != null) {
            val k = min(vw / img.width, vh / img.height)
            p.image(img, vx + (vw - img.width * k) / 2, vy + (vh - img.height * k) / 2, img.width * k, img.height * k)
        }
        val playing = c.recPlaying()
        val status = when {
            pl.state == com.homepanel.tab.link.RecPlayer.State.FAILED -> "LANcap에 연결할 수 없습니다"
            playing && !pl.ready() -> "연결 중"
            pl.asked == it.id -> "불러오는 중"
            pl.endedId == it.id && pl.playing != it.id -> when (pl.ended) {
                "gone" -> "녹화가 없습니다"; "busy" -> "아직 녹화 중이거나 다른 재생 중입니다"; "err" -> "녹화를 읽지 못했습니다"
                "call" -> "호출이 와서 멈췄습니다"; else -> ""
            }
            !it.video -> "그림 없이 음성만 녹화되었습니다"
            else -> ""
        }
        if (status.isNotEmpty()) {
            val sw = p.textWidth(status, Font.CAPTION) + 32
            p.shape(vx + vw / 2 - sw / 2, vy + vh - 48, sw, 34, 17, BLACK, 200)
            p.centerText(vx + vw / 2 - sw / 2, vy + vh - 43, sw, status, TEXT, Font.CAPTION)
        }
        if (!playing) { p.circle(vx + vw / 2, vy + vh / 2, 40, BLACK, 150); playTriangle(vx + vw / 2 + 3, vy + vh / 2, 34f, WHITE) }
        p.hit(vx, vy, vw, vh, flash = false) { _, _ -> c.recToggle() }
        // the seek bar: tap anywhere on it to go there
        val len = maxOf(1, it.sec)
        val pos = c.recPosition().coerceIn(0f, len.toFloat())
        val bx = vx; val bw = vw; val by = vy + vh + 26
        p.shape(bx, by - 3, bw, 6, 3, WHITE, 50)
        p.shape(bx, by - 3, bw * pos / len, 6, 3, ACCENT)
        p.circle(bx + bw * pos / len, by, 10, WHITE)
        p.hit(bx - 14, by - 24, bw + 28, 48, flash = false) { tx, _ -> c.recSeek(((tx - bx) / bw * len).roundToInt()) }
        p.text(bx, by + 12, mmss(pos.toInt()), MUTED, Font.CAPTION)
        p.rightText(bx + bw, by + 12, mmss(it.sec), MUTED, Font.CAPTION)
        // play / pause and 10 s steps under the picture
        val mid = vx + vw / 2; val cy = by + 48
        p.button(mid - 64 - 136, cy, 136, 56, "10초 전", WHITE, 30, TEXT)
        p.hit(mid - 64 - 136, cy, 136, 56) { _, _ -> c.recSkip(-PanelController.REC_SKIP_S) }
        p.circle(mid, cy + 28, 32, ACCENT)
        if (playing) pauseBars(mid, cy + 28, 26f, ON_ACCENT) else playTriangle(mid + 2, cy + 28, 26f, ON_ACCENT)
        p.hitCircle(mid, cy + 28, 34, 34) { _, _ -> c.recToggle() }
        p.button(mid + 64, cy, 136, 56, "10초 후", WHITE, 30, TEXT)
        p.hit(mid + 64, cy, 136, 56) { _, _ -> c.recSkip(PanelController.REC_SKIP_S) }
        // about it, other recordings, delete and close: right of the picture (landscape) or under it (portrait)
        val ix = if (portrait) vx else vx + vw + 28
        val iy = if (portrait) cy + 80 else vy + 4
        val iw = if (portrait) vw else x0 + pw - 22 - ix
        val t = Calendar.getInstance().apply { timeInMillis = it.atMs }
        val hour = t.get(Calendar.HOUR_OF_DAY)
        p.text(ix, iy, recPlace(it), TEXT, Font.TITLE)
        p.text(ix, iy + 46, "${t.get(Calendar.MONTH) + 1}월 ${t.get(Calendar.DAY_OF_MONTH)}일 (${WEEKDAYS[t.get(Calendar.DAY_OF_WEEK) - 1]})", MUTED)
        p.text(ix, iy + 76, "${if (hour < 12) "오전" else "오후"} ${if (hour % 12 == 0) 12 else hour % 12}:${two(t.get(Calendar.MINUTE).toLong())} · ${mmss(it.sec)}", MUTED)
        p.text(ix, iy + 118, recWhat(it), TEXT)
        val voices = listOfNotNull(if ('a' in it.flags) "방문자" else null, if ('b' in it.flags) "집" else null)
        p.text(ix, iy + 148, if (voices.isEmpty()) "음성 없음" else "음성: ${voices.joinToString("·")}", MUTED, Font.CAPTION)
        c.recEntry(it)?.caller?.takeIf { s -> s.isNotEmpty() }?.let { s -> p.text(ix, iy + 174, "발신 $s", MUTED, Font.CAPTION) }
        val bw2 = (iw - 12) / 2
        val ny = if (portrait) iy + 210 else vy + vh - 150
        val newer = c.recNeighbor(-1); val older = c.recNeighbor(1)
        p.button(ix, ny, bw2, 56, "최근 녹화", WHITE, if (newer != null) 30 else 12, if (newer != null) TEXT else FAINT)
        if (newer != null) p.hit(ix, ny, bw2, 56) { _, _ -> c.openRec(newer.id) }
        p.button(ix + bw2 + 12, ny, bw2, 56, "지난 녹화", WHITE, if (older != null) 30 else 12, if (older != null) TEXT else FAINT)
        if (older != null) p.hit(ix + bw2 + 12, ny, bw2, 56) { _, _ -> c.openRec(older.id) }
        val ly = if (portrait) ny + 72 else cy
        p.shape(ix, ly, bw2, 56, 20, DANGER, 220, 1.5f)
        p.centerText(ix, ly + (56 - Font.BODY.height) / 2, bw2, "삭제", DANGER)
        p.hit(ix, ly, bw2, 56) { _, _ -> c.recConfirmDelete = true }
        p.button(ix + bw2 + 12, ly, bw2, 56, "닫기", ACCENT, 256, ON_ACCENT, IconId.CHECK)
        p.hit(ix + bw2 + 12, ly, bw2, 56) { _, _ -> c.closeRec() }
        if (c.recConfirmDelete) {   // asked first: LANcap removes it for every pad, and it cannot come back
            p.dim(); p.modal()
            val dw = 520f; val dh = 236f
            val dx = designW / 2 - dw / 2; val dy = designH / 2 - dh / 2
            p.shape(dx, dy, dw, dh, 28, GLASS, 250)
            p.shape(dx, dy, dw, dh, 28, WHITE, 60, 1.2f)
            p.centerText(dx, dy + 30, dw, "이 녹화를 지울까요?", TEXT, Font.TITLE)
            p.centerText(dx, dy + 80, dw, "모든 패드에서 지워지며 되돌릴 수 없습니다", MUTED, Font.CAPTION)
            p.button(dx + 30, dy + dh - 92, 215, 62, "취소", WHITE, 40, TEXT)
            p.hit(dx + 30, dy + dh - 92, 215, 62) { _, _ -> c.recConfirmDelete = false }
            p.button(dx + dw - 245, dy + dh - 92, 215, 62, "지우기", DANGER, 256, WHITE)
            p.hit(dx + dw - 245, dy + dh - 92, 215, 62) { _, _ -> c.deleteRec() }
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
    // ---------- energy report (user request 2026-12-11) ----------
    // One page, four views of the meter picked on top: summary (today, this month, the month's forecast against last
    // month and the goal, the running chart), daily (30 days, weekday pattern), monthly (13 months against the year
    // before), yearly and seasons. Figures: core/EnergyStats.kt. What is not known is "—", never a guess.
    private val energyViews = listOf("요약", "일별", "월별", "연간·계절")
    private val barXY = FloatArray(4)
    /** Value for a figure of meter k: fewer decimals as it grows (1,234 / 123.4 / 12.34). */
    private fun nf(v: Double, dec: Int) = num(v, if (abs(v) >= 1000) 0 else if (abs(v) >= 100) min(dec, 1) else dec)
    /** "▲12%" / "▼8%" for a ratio - 1 ("" when not known). */
    private fun pct(r: Double): String = if (r.isNaN()) "" else (if (r >= 0) "▲" else "▼") + num(abs(r) * 100, if (abs(r) < 0.1) 1 else 0) + "%"
    private fun pctColor(r: Double) = if (r.isNaN()) MUTED else if (r > 0.02) WARN else if (r < -0.02) ACCENT else MUTED
    private fun energyTile(x: Float, y: Float, w: Float, h: Float, label: String, value: String, sub: String, subColor: Int = MUTED, valueColor: Int = TEXT) {
        p.shape(x, y, w, h, 16, WHITE, 16)
        p.text(x + 14, y + 8, label, FAINT, Font.CAPTION)
        p.fitText(x + 14, y + 31, w - 28, value, valueColor, Font.TITLE)
        if (sub.isNotEmpty()) p.fitText(x + 14, y + h - 23, w - 28, sub, subColor, Font.SMALL)
    }
    private fun statLine(x: Float, y: Float, w: Float, label: String, value: String, color: Int = TEXT) {
        p.text(x, y, label, FAINT, Font.SMALL)
        p.fitText(x, y + 17, w, value, color, Font.CAPTION)
    }
    /** Bars in (gx, gy, gw, gh): values (NaN = no bar), an optional ghost value behind each (the year before), the
     *  index drawn in the warm colour (today / this month) and an extension above it (the forecast). Returns the top
     *  of the scale. */
    private fun bars(gx: Float, gy: Float, gw: Float, gh: Float, v: DoubleArray, ghost: DoubleArray?, hot: Int, hotTo: Double, avg: Double, dec: Int): Double {
        var top = 0.0
        for (i in v.indices) { if (!v[i].isNaN()) top = maxOf(top, v[i]); if (ghost != null && !ghost[i].isNaN()) top = maxOf(top, ghost[i]) }
        if (!hotTo.isNaN()) top = maxOf(top, hotTo)
        if (top <= 0) top = 1.0
        val scale = top * 1.12
        fun yOf(u: Double) = (gy + gh - gh * (u.coerceIn(0.0, scale) / scale)).toFloat()
        p.span(gx, gy + gh, gw, WHITE, 60)
        for (f in doubleArrayOf(0.5, 1.0)) { val yy = yOf(top * f); p.span(gx, yy, gw, WHITE, 16); p.rightText(gx - 6, yy - 9, nf(top * f, dec), FAINT, Font.SMALL) }
        val n = v.size; val slot = gw / n; val bw = (slot * 0.62f).coerceIn(3f, 34f)
        for (i in 0 until n) {
            val bx = gx + slot * i + (slot - bw) / 2
            if (ghost != null && !ghost[i].isNaN() && ghost[i] > 0) { val yy = yOf(ghost[i]); p.shape(bx - bw * 0.22f, yy, bw, gy + gh - yy, min(4f, bw / 2), WHITE, 44) }
            if (i == hot && !hotTo.isNaN() && hotTo > (if (v[i].isNaN()) 0.0 else v[i])) {
                val yy = yOf(hotTo); p.shape(bx, yy, bw, gy + gh - yy, min(4f, bw / 2), WARN, 70); p.shape(bx, yy, bw, gy + gh - yy, min(4f, bw / 2), WARN, 200, 1.2f)
            }
            if (v[i].isNaN() || v[i] <= 0) continue
            val yy = yOf(v[i])
            p.shape(bx, yy, bw, max(2f, gy + gh - yy), min(4f, bw / 2), if (i == hot) WARN else ACCENT, if (i == hot) 256 else 230)
        }
        if (!avg.isNaN() && avg > 0) {
            val yy = yOf(avg)
            barXY[0] = gx; barXY[1] = yy; barXY[2] = gx + gw; barXY[3] = yy
            p.polyline(barXY, 2, TEXT, 150, 1.5f, 5f)
        }
        return top
    }

    private fun drawEnergy() {
        val x = contentX; val w = contentW
        val y1 = if (portrait) 216f else 126f; val h1 = 106f
        val y2 = y1 + h1 + 12; val h2 = (if (portrait) 868f else 546f) - y2
        val log = c.energyLog()
        val k = c.energySel
        val unit = EnergyItems.UNITS[k] + if (EnergyItems.UNIT_SURE[k]) "" else "?"
        val dec = if (k == 0) 1 else 2
        val nowMs = System.currentTimeMillis()
        // meters, then the views
        p.glass(x, y1, w, h1, 26)
        val cw = (w - 32 - 4 * 8) / 5
        for (i in 0 until EnergyItems.COUNT) {
            val bx = x + 16 + i * (cw + 8); val on = i == k
            p.shape(bx, y1 + 10, cw, 44, 16, if (on) ACCENT else WHITE, if (on) 256 else 24)
            p.centerText(bx, y1 + 10 + (44 - Font.BODY.height) / 2, cw, EnergyItems.NAMES[i], if (on) ON_ACCENT else MUTED)
            p.hit(bx, y1 + 8, cw, 48) { _, _ -> c.energySel = i }
        }
        val tw = (w - 32) / energyViews.size
        for (i in energyViews.indices) {
            val tx = x + 16 + i * tw; val on = i == c.energyView
            p.centerText(tx, y1 + 66, tw, energyViews[i], if (on) TEXT else MUTED, Font.CAPTION)
            if (on) p.shape(tx + tw / 2 - 28, y1 + 94, 56, 3, 1.5f, ACCENT)
            p.hit(tx, y1 + 58, tw, 46, flash = false) { _, _ -> c.energyView = i }
        }
        p.glass(x, y2, w, h2, 26)
        if (log.samples.isEmpty() && log.days.isEmpty() && log.monthUse.isEmpty()) {
            val why = when {
                !c.lancapLive -> "LANcap 연결 없음"
                !c.elogSupported() -> "LANcap이 에너지 자료를 아직 보내지 않음"
                c.elogState.startsWith("fail:") -> "자료를 받지 못함 (${c.elogState.substring(5)})"
                else -> "자료 기다리는 중"
            }
            p.centerText(x, y2 + h2 / 2 - 12, w, why, FAINT); return
        }
        when (c.energyView) {
            0 -> energySummary(log, k, unit, dec, nowMs, x, y2, w, h2)
            1 -> energyDaily(log, k, unit, dec, nowMs, x, y2, w, h2)
            2 -> energyMonthly(log, k, unit, dec, nowMs, x, y2, w, h2)
            else -> energyYearly(log, k, unit, dec, nowMs, x, y2, w, h2)
        }
        val (held, asking) = c.energyHistory()
        if (asking && !c.demo && c.energyView >= 2) note("지난 달들의 자료를 받는 중입니다 · 지금까지 ${held}개월", FAINT)
        else note(if (c.demo) "체험 모드: 예시 값입니다" else "단지 서버의 검침값 기준 · 서버가 갱신한 만큼만 반영됩니다", FAINT)
    }

    private fun energySummary(log: EnergyLog, k: Int, unit: String, dec: Int, nowMs: Long, x: Float, y: Float, w: Float, h: Float) {
        val midnight = SkyCache.localMidnight(nowMs / 1000)
        val todayKey = Calendar.getInstance().let { it.get(Calendar.YEAR) * 10000 + (it.get(Calendar.MONTH) + 1) * 100 + it.get(Calendar.DAY_OF_MONTH) }
        val v = log.view(k, midnight, log.days[todayKey]?.get(k) ?: Double.NaN)
        val ch = log.month(k, nowMs)
        val posted = c.energyPosted(k)   // the server posts this meter once a day: "today" is yesterday's use
        val daily = EnergyStats.daily(log, k, nowMs, 8, posted)
        val yesterday = daily.days.getOrNull(daily.days.size - (if (posted) 3 else 2))?.use ?: Double.NaN
        val cur = Calendar.getInstance().let { it.get(Calendar.YEAR) * 100 + it.get(Calendar.MONTH) + 1 }
        val lastMonth = EnergyStats.monthUse(log, k, EnergyStats.prevMonth(cur))
        val lastYear = EnergyStats.monthUse(log, k, EnergyStats.addMonths(cur, -12))
        val soFar = EnergyStats.monthSoFar(log, k, nowMs)
        val (forecast, simple) = EnergyStats.forecast(log, k, nowMs)
        val goal = c.energyGoal(k).toDouble()
        fun ratio(a: Double, b: Double) = if (a.isNaN() || b.isNaN() || b <= 0) Double.NaN else a / b - 1
        val cols = if (portrait) 2 else 4
        val tw = (w - 32 - (cols - 1) * 10) / cols; val th = 86f
        fun tile(i: Int, label: String, value: String, sub: String, subColor: Int = MUTED, valueColor: Int = TEXT) =
            energyTile(x + 16 + (i % cols) * (tw + 10), y + 14 + (i / cols) * (th + 10), tw, th, label, value, sub, subColor, valueColor)
        val today = v?.today ?: Double.NaN
        tile(0, if (posted) "어제" else "오늘", if (today.isNaN()) "—" else "${nf(today, dec)} $unit",
            if (!yesterday.isNaN()) "${if (posted) "그제" else "어제"} ${nf(yesterday, dec)} $unit" else if (posted) "서버가 하루 한 번 갱신" else if (v != null && v.todaySince != 0L && !today.isNaN()) "${hm(v.todaySince)} 이후" else "")
        tile(1, "이번 달", if (soFar.isNaN()) "—" else "${nf(soFar, dec)} $unit",
            if (ch != null && !ch.dailyAvg.isNaN()) "하루 평균 ${nf(ch.dailyAvg, dec)} $unit" else "")
        val fr = if (goal > 0) ratio(forecast, goal) else ratio(forecast, lastMonth)
        tile(2, "월말 예상", if (forecast.isNaN()) "—" else "${nf(forecast, dec)} $unit",
            if (forecast.isNaN()) "이틀 이상의 자료 필요" else if (goal > 0) "목표 ${nf(goal, 0)}의 ${num((fr + 1) * 100, 0)}%" else if (!fr.isNaN()) "지난달보다 ${pct(fr)}" else if (simple) "이번 달 평균으로 추정" else "",
            if (goal > 0 && !fr.isNaN()) (if (fr > 0) WARN else ACCENT) else pctColor(fr), if (goal > 0 && !fr.isNaN() && fr > 0) WARN else TEXT)
        val yr = ratio(lastMonth, lastYear)
        tile(3, "지난달", if (lastMonth.isNaN()) "—" else "${nf(lastMonth, dec)} $unit",
            if (!yr.isNaN()) "전년 같은 달보다 ${pct(yr)}" else if (!lastYear.isNaN()) "" else "전년 자료 없음", pctColor(yr))
        // the month's running use with the forecast, last month and the goal
        val gy = y + 14 + (if (portrait) 2 else 1) * (th + 10) + 22; val gx = x + 66; val gw = w - 66 - 24
        val gh = y + h - 58 - gy
        p.text(x + 16, gy - 24, "이번 달 누적", MUTED, Font.SMALL)
        if (ch == null) { p.centerText(x, gy + gh / 2 - 12, w, "이번 달 자료가 없습니다", FAINT) }
        else {
            val now = ch.ys.last()
            var top = maxOf(now, if (forecast.isNaN()) 0.0 else forecast, if (lastMonth.isNaN()) 0.0 else lastMonth, goal)
            if (top <= 0) top = 1.0
            val scale = top * 1.12
            fun gxOf(d: Float) = gx + gw * d / ch.days
            fun gyOf(u: Double) = (gy + gh - gh * (u.coerceIn(0.0, scale) / scale)).toFloat()
            p.span(gx, gy + gh, gw, WHITE, 60)
            for (f in doubleArrayOf(0.5, 1.0)) { p.span(gx, gyOf(top * f), gw, WHITE, 16); p.rightText(gx - 6, gyOf(top * f) - 9, nf(top * f, if (top > 100) 0 else 1), FAINT, Font.SMALL) }
            for (d in listOf(1, 10, 20, ch.days)) p.centerText(gxOf(d - 0.5f) - 20, gy + gh + 4, 40, "${d}일", FAINT, Font.SMALL)
            if (!lastMonth.isNaN()) {
                val ly = gyOf(lastMonth)
                p.polyline(floatArrayOf(gx, ly, gx + gw, ly), 2, MUTED, 130, 1.5f, 6f)
                p.text(gx + 6, ly - 18, "지난달 ${nf(lastMonth, dec)}", MUTED, Font.SMALL)
            }
            if (goal > 0) {
                val ly = gyOf(goal)
                p.polyline(floatArrayOf(gx, ly, gx + gw, ly), 2, DANGER, 170, 1.5f, 3f)
                p.rightText(gx + gw - 6, ly - 18, "목표 ${nf(goal, 0)}", DANGER, Font.SMALL)
            }
            val n = ch.xs.size
            val pts = FloatArray(2 * n) { if (it % 2 == 0) gxOf(ch.xs[it / 2]) else gyOf(ch.ys[it / 2]) }
            val est = ch.xs.indexOfFirst { it >= ch.estimatedTo }.coerceAtLeast(0)   // points up to here only join the start
            if (est > 0) p.polyline(pts, est + 1, FAINT, 256, 2.5f, 5f)
            p.polyline(pts.copyOfRange(2 * est, 2 * n), n - est, ACCENT, 256, 3f)
            for (i in est until n) p.circle(pts[2 * i], pts[2 * i + 1], if (n > 16) 2.5f else 3.5f, ACCENT)
            if (!forecast.isNaN()) {
                val fx = gxOf(ch.days.toFloat()); val fy = gyOf(forecast)
                p.polyline(floatArrayOf(pts[2 * n - 2], pts[2 * n - 1], fx, fy), 2, WARN, 256, 2.5f, 7f)
                p.circle(fx, fy, 5f, WARN)
            }
        }
        // the meter itself: reading, when the server last changed it, the rate between its last two changes
        val foot = if (v == null) "검침값 없음" else {
            val rate = if (v.lastDelta.isNaN() || v.lastSpan <= 0) Double.NaN else v.lastDelta * 3600 / v.lastSpan
            "검침 ${num(v.latest, dec)} $unit · " + (if (v.updateKnown) "서버 갱신 " else "확인 ") + hm(v.updatedAt) +
                (if (rate.isNaN()) (if (v.noUpdate) " · 그 뒤 갱신 없음" else "") else " · 최근 ${num(rate, dec + 1)} $unit/시" + (if (!v.spanExact) " (추정)" else ""))
        }
        p.fitText(x + 16, y + h - 30, w - 32, foot, FAINT, Font.SMALL)
    }

    private fun energyDaily(log: EnergyLog, k: Int, unit: String, dec: Int, nowMs: Long, x: Float, y: Float, w: Float, h: Float) {
        val n = if (portrait) 21 else 30
        val posted = c.energyPosted(k)
        val st = EnergyStats.daily(log, k, nowMs, n, posted)
        val sideW = if (portrait) 0f else 196f
        val gx = x + 62; val gw = w - 62 - 20 - sideW
        val gy = y + 46; val gh = (if (portrait) 250f else h - 46 - 44)
        p.text(x + 16, y + 14, "하루 사용량 · 최근 ${n}일", TEXT, Font.CAPTION)
        if (st.days.all { it.use.isNaN() }) { p.centerText(x, y + h / 2 - 12, w, "일별 자료가 아직 없습니다 (자정의 검침값이 이틀 이상 필요)", FAINT, Font.CAPTION); return }
        val hot = st.days.indexOfLast { it.partial }
        bars(gx, gy, gw, gh, DoubleArray(n) { st.days[it].use }, null, hot, Double.NaN, st.avg, dec)
        val slot = gw / n
        for (i in 0 until n) {
            val d = st.days[i]
            if (i == n - 1 || d.day == 1 || (n - 1 - i) % 5 == 0)
                p.centerText(gx + slot * i - 16, gy + gh + 4, slot + 32, if (d.day == 1 || i == 0) "${d.month}/${d.day}" else "${d.day}", if (i == hot) WARN else FAINT, Font.SMALL)
        }
        p.rightText(gx + gw, y + 16, if (posted) "점선: 평균 · 서버가 하루 한 번 갱신: 어제까지" else "점선: 평균 · 주황: 오늘(진행 중)", FAINT, Font.SMALL)
        // figures and the weekday pattern
        val sx = if (portrait) x + 16 else x + w - sideW - 4; val sw = if (portrait) (w - 32 - 10) / 2 else sideW - 12
        val sy = if (portrait) gy + gh + 34 else y + 16
        fun stat(i: Int, label: String, value: String, color: Int = TEXT) {
            if (portrait) statLine(sx + (i % 2) * (sw + 10), sy + (i / 2) * 46, sw, label, value, color) else statLine(sx, sy + i * 44, sw, label, value, color)
        }
        stat(0, "하루 평균", if (st.avg.isNaN()) "—" else "${nf(st.avg, dec)} $unit")
        stat(1, "가장 많은 날", st.max?.let { "${it.month}/${it.day} · ${nf(it.use, dec)} $unit" } ?: "—")
        stat(2, "가장 적은 날", st.min?.let { "${it.month}/${it.day} · ${nf(it.use, dec)} $unit" } ?: "—")
        val wr = if (st.weekdayAvg.isNaN() || st.weekendAvg.isNaN() || st.weekdayAvg <= 0) Double.NaN else st.weekendAvg / st.weekdayAvg - 1
        stat(3, "평일 · 주말 평균", if (st.weekdayAvg.isNaN() && st.weekendAvg.isNaN()) "—" else "${nf(st.weekdayAvg, dec)} · ${nf(st.weekendAvg, dec)}" + (if (wr.isNaN()) "" else "  주말 ${pct(wr)}"))
        // weekday pattern: seven small bars
        val wy = if (portrait) sy + 2 * 46 + 26 else sy + 4 * 44 + 22
        val wh = (y + h - 30 - wy).coerceAtMost(70f)
        if (wh >= 26 && st.byWeekday.any { !it.isNaN() }) {
            p.text(sx, wy - 20, "요일별 평균", FAINT, Font.SMALL)
            val top = st.byWeekday.filter { !it.isNaN() }.maxOrNull() ?: 1.0
            val fullW = if (portrait) w - 32 else sw
            val bs = fullW / 7
            for (i in 0 until 7) {
                val u = st.byWeekday[i]
                val bh = if (u.isNaN() || top <= 0) 0f else ((wh - 18) * (u / top)).toFloat()
                if (bh > 0) p.shape(sx + bs * i + bs * 0.2f, wy + wh - 18 - bh, bs * 0.6f, max(2f, bh), 3, if (i >= 5) WARN else ACCENT, 210)
                p.centerText(sx + bs * i, wy + wh - 16, bs, EnergyStats.WEEKDAYS_MON[i], if (i >= 5) WARN else FAINT, Font.SMALL)
            }
        }
    }

    private fun energyMonthly(log: EnergyLog, k: Int, unit: String, dec: Int, nowMs: Long, x: Float, y: Float, w: Float, h: Float) {
        val n = 13
        val st = EnergyStats.monthly(log, k, nowMs, n)
        val sideW = if (portrait) 0f else 196f
        val gx = x + 62; val gw = w - 62 - 20 - sideW
        val gy = y + 46; val gh = (if (portrait) 250f else h - 46 - 44)
        p.text(x + 16, y + 14, "월별 사용량 · 최근 13개월", TEXT, Font.CAPTION)
        if (st.months.all { it.use.isNaN() }) { p.centerText(x, y + h / 2 - 12, w, "월별 자료가 아직 없습니다", FAINT, Font.CAPTION); return }
        val forecast = EnergyStats.forecast(log, k, nowMs).first
        bars(gx, gy, gw, gh, DoubleArray(n) { st.months[it].use }, st.prevYear, n - 1, forecast, st.avg12, dec)
        val slot = gw / n
        for (i in 0 until n) {
            val m = st.months[i]
            p.centerText(gx + slot * i - 10, gy + gh + 4, slot + 20, if (m.month == 1 || i == 0) "${m.year % 100}.${m.month}" else "${m.month}", if (i == n - 1) WARN else FAINT, Font.SMALL)
        }
        p.rightText(gx + gw, y + 16, "흐린 막대: 1년 전 · 주황: 이번 달(테두리는 월말 예상)", FAINT, Font.SMALL)
        val sx = if (portrait) x + 16 else x + w - sideW - 4; val sw = if (portrait) (w - 32 - 10) / 2 else sideW - 12
        val sy = if (portrait) gy + gh + 34 else y + 16
        fun stat(i: Int, label: String, value: String, color: Int = TEXT) {
            if (portrait) statLine(sx + (i % 2) * (sw + 10), sy + (i / 2) * 46, sw, label, value, color) else statLine(sx, sy + i * 44, sw, label, value, color)
        }
        stat(0, "최근 12개월 합계", if (st.sum12.isNaN()) "자료 부족" else "${nf(st.sum12, dec)} $unit", if (st.sum12.isNaN()) FAINT else TEXT)
        stat(1, "월 평균", if (st.avg12.isNaN()) "—" else "${nf(st.avg12, dec)} $unit")
        stat(2, "가장 많은 달", st.max?.let { "${it.year % 100}년 ${it.month}월 · ${nf(it.use, dec)}" } ?: "—")
        stat(3, "가장 적은 달", st.min?.let { "${it.year % 100}년 ${it.month}월 · ${nf(it.use, dec)}" } ?: "—")
        stat(4, "지난달: 그 전달보다", pct(st.vsLastMonth).ifEmpty { "—" }, pctColor(st.vsLastMonth))
        stat(5, "지난달: 1년 전보다", pct(st.vsLastYear).ifEmpty { "—" }, pctColor(st.vsLastYear))
    }

    private fun energyYearly(log: EnergyLog, k: Int, unit: String, dec: Int, nowMs: Long, x: Float, y: Float, w: Float, h: Float) {
        val years = EnergyStats.yearly(log, k, nowMs, 4)
        val seasons = EnergyStats.seasons(log, k, nowMs, 8)   // the last four and the four a year before them
        val half = if (portrait) w - 32 else (w - 32 - 24) / 2
        val gh = if (portrait) (h - 150) / 2 - 40 else h - 46 - 78
        // years
        val ax = x + 16; val ay = y + 46
        p.text(ax, y + 14, "연도별 사용량", TEXT, Font.CAPTION)
        if (years.isEmpty()) p.centerText(ax, ay + gh / 2 - 12, half, "자료 없음", FAINT, Font.CAPTION)
        else {
            val gx = ax + 46; val gw = half - 46
            val thisYear = Calendar.getInstance().get(Calendar.YEAR)
            bars(gx, ay, gw, gh, DoubleArray(years.size) { years[it].use }, null, years.indexOfFirst { it.year == thisYear }, Double.NaN, Double.NaN, dec)
            val slot = gw / years.size
            for (i in years.indices) {
                val yy = years[i]
                p.centerText(gx + slot * i, ay + gh + 4, slot, "${yy.year}" + (if (yy.months < 12) " (${yy.months}개월)" else ""), if (yy.year == thisYear) WARN else FAINT, Font.SMALL)
                p.centerText(gx + slot * i, ay + gh + 22, slot, nf(yy.use, dec), MUTED, Font.SMALL)
            }
            val (ytd, same) = EnergyStats.yearToLastMonth(log, k, nowMs)
            val r = if (ytd.isNaN() || same.isNaN() || same <= 0) Double.NaN else ytd / same - 1
            val lastM = Calendar.getInstance().get(Calendar.MONTH)   // the last finished month (0 in January)
            p.fitText(ax, ay + gh + 46, half, if (r.isNaN()) "작년 같은 기간과의 비교: 자료 부족" else "1~${lastM}월 ${nf(ytd, dec)} $unit · 작년 같은 기간 ${nf(same, dec)} (${pct(r)})",
                if (r.isNaN()) FAINT else pctColor(r), Font.SMALL)
        }
        // seasons: the last four, each against the same season a year before
        val bx = if (portrait) x + 16 else x + 16 + half + 24; val by = if (portrait) ay + gh + 96 else ay
        p.text(bx, by - 32, "계절별 사용량", TEXT, Font.CAPTION)
        p.rightText(bx + half, by - 30, "흐린 막대: 1년 전 같은 계절", FAINT, Font.SMALL)
        val last4 = seasons.takeLast(4); val before = seasons.take(4)
        if (last4.all { it.use.isNaN() }) { p.centerText(bx, by + gh / 2 - 12, half, "자료 없음", FAINT, Font.CAPTION); return }
        val gx = bx + 46; val gw = half - 46
        bars(gx, by, gw, gh, DoubleArray(4) { last4[it].use }, DoubleArray(4) { before[it].use }, 3, Double.NaN, Double.NaN, dec)
        val slot = gw / 4
        for (i in 0 until 4) {
            val s = last4[i]
            p.centerText(gx + slot * i, by + gh + 4, slot, "'${two((s.year % 100).toLong())} ${EnergyStats.SEASONS[s.season]}" + (if (s.months in 1..2) " (${s.months}개월)" else ""), if (i == 3) WARN else FAINT, Font.SMALL)
            p.centerText(gx + slot * i, by + gh + 22, slot, nf(s.use, dec), MUTED, Font.SMALL)
        }
        val full = last4.filter { !it.use.isNaN() && it.months == 3 }
        if (full.size >= 2) {
            val hi = full.maxByOrNull { it.use }!!
            p.fitText(bx, by + gh + 46, half, "가장 많이 쓴 계절: '${two((hi.year % 100).toLong())} ${EnergyStats.SEASONS[hi.season]} · ${nf(hi.use, dec)} $unit", MUTED, Font.SMALL)
        }
    }

    // ---------- settings ----------
    // One pane of rows that scrolls under a finger (PanelScreen: a drag that starts inside scrollRect); the page
    // buttons, the header and the note stay where they are. The control page uses the same scroll when it has more
    // cards than fit.
    var scrollRect: Rect? = null; private set
    private var scrollMax = 0f; private var scrollY = 0f; private var scrollPage: Page? = null
    fun scrollBy(dy: Float) { scrollY = (scrollY + dy).coerceIn(0f, scrollMax) }
    private fun scrollBar(x: Float, top: Float, bottom: Float) {
        if (scrollMax <= 0) return
        val trackH = bottom - top; val barH = max(28f, trackH * trackH / (trackH + scrollMax))
        p.shape(x, top + (trackH - barH) * scrollY / scrollMax, 3, barH, 1.5f, WHITE, 90)
    }
    private fun roundButton(cx: Float, cy: Float, r: Float, id: IconId) { p.circle(cx, cy, r, WHITE, 34); p.iconCenter(id, if (r < 26) S24 else S32, cx, cy, TEXT) }
    private val idleChoices = intArrayOf(30, 60, 120, 300, 600, 1800)
    private fun idleText(s: Int) = if (s < 60) "${s}초" else "${s / 60}분"
    private fun drawSettings() {
        val x = contentX; val y = if (portrait) 216f else 126f; val w = contentW
        val h = if (portrait) 652f else 420f
        p.glass(x, y, w, h, 26)
        val top = y + 6; val bottom = y + h - 6
        val cfg = c.config
        val hits0 = p.hits.size
        var ry = top - scrollY
        fun section(title: String) { p.text(x + 32, ry + 14, title, FAINT, Font.SMALL); ry += 40 }
        fun rowLabel(id: IconId, label: String, sub: String = "", iconColor: Int = MUTED) {
            val cy = ry + 32
            p.icon(id, S24, x + 32, cy - 12, iconColor)
            if (sub.isEmpty()) p.text(x + 66, cy - Font.BODY.height / 2f, label, TEXT)
            else { p.text(x + 66, cy - 25, label, TEXT); p.fitText(x + 66, cy + 4, w - 66 - 250, sub, FAINT, Font.SMALL) }
        }
        fun rowEnd() { ry += 64; p.divider(x + 32, ry, w - 64) }
        fun stepper(value: String, valueColor: Int, minus: () -> Unit, plus: () -> Unit, vw: Float = 108f) {
            val cy = ry + 32; val right = x + w - 32
            roundButton(right - 22, cy, 22f, IconId.PLUS)
            roundButton(right - 44 - vw - 22, cy, 22f, IconId.MINUS)
            p.centerText(right - 44 - vw, cy - Font.BODY.height / 2f, vw, value, valueColor)
            p.hitFlash(right - 54, cy - 30, 60, 60, right - 44, cy - 22, 44, 44, 22) { _, _ -> plus() }
            p.hitFlash(right - 44 - vw - 50, cy - 30, 60, 60, right - 44 - vw - 44, cy - 22, 44, 44, 22) { _, _ -> minus() }
        }
        fun toggle(on: Boolean, action: () -> Unit) {
            val cy = ry + 32; val sx = x + w - 32 - 72
            p.shape(sx, cy - 20, 72, 40, 20, if (on) ACCENT else WHITE, if (on) 256 else 44)
            p.circle(if (on) sx + 52 else sx + 20, cy, 15, if (on) WHITE else MUTED)
            p.hitFlash(sx - 16, cy - 30, 104, 60, sx, cy - 20, 72, 40, 20) { _, _ -> action() }
        }
        p.d.clipRect(p.px(x), p.py(top), p.px(x + w), p.py(bottom)) {
            // ---- screen ----
            section("화면")
            p.icon(IconId.SUN, S24, x + 32, ry + 8, MUTED)
            p.text(x + 66, ry + 6, "화면 밝기", TEXT)
            p.rightText(x + w - 32, ry + 6, "${c.brightness}%", ACCENT)
            val barX = x + 108; val barW = w - 216; val by = ry + 68
            roundButton(x + 54, by, 22f, IconId.MINUS)
            p.shape(barX, by - 4, barW, 8, 4, WHITE, 40)
            val fill = barW * c.brightness / 100
            p.shape(barX, by - 4, fill, 8, 4, ACCENT)
            p.circle(barX + fill, by, 13, WHITE)
            roundButton(x + w - 54, by, 22f, IconId.PLUS)
            p.hit(barX, by - 24, barW, 48, flash = false) { tx, _ -> c.setBrightnessLevel((((tx - barX) * 100 / barW + 5) / 10).toInt() * 10) }
            p.hitCircle(x + 54, by, 30, 22) { _, _ -> c.setBrightnessLevel(c.brightness - 10) }
            p.hitCircle(x + w - 54, by, 30, 22) { _, _ -> c.setBrightnessLevel(c.brightness + 10) }
            ry += 104; p.divider(x + 32, ry, w - 64)
            rowLabel(IconId.MOON, "대기 화면 밝기", "손대지 않을 때의 밝기")
            stepper(if (cfg.dimLevel == 0) "최소" else "${cfg.dimLevel}%", TEXT, { c.setDimLevel(cfg.dimLevel - 10) }, { c.setDimLevel(cfg.dimLevel + 10) })
            rowEnd()
            rowLabel(IconId.MOON, "대기 화면까지", "마지막 터치 뒤 어두워지는 시간")
            val ii = idleChoices.indexOfFirst { it >= cfg.idleSec }.let { if (it < 0) idleChoices.size - 1 else it }
            stepper(idleText(idleChoices[ii]), TEXT, { cfg.idleSec = idleChoices[max(0, ii - 1)] }, { cfg.idleSec = idleChoices[min(idleChoices.size - 1, ii + 1)] })
            rowEnd()
            rowLabel(IconId.HOME, "대기 때 홈으로", "어두워질 때 홈 화면으로 돌아감")
            toggle(cfg.homeOnIdle) { cfg.homeOnIdle = !cfg.homeOnIdle }
            rowEnd()
            // ---- visitors ----
            section("방문 호출")
            rowLabel(IconId.BELL, "벨소리", "호출이 오면 소리로 알림")
            toggle(cfg.chimeOn) { cfg.chimeOn = !cfg.chimeOn }
            rowEnd()
            rowLabel(IconId.BELL, "벨소리 종류", "고르면 한 번 들려줌", if (cfg.chimeOn) MUTED else FAINT)
            stepper(com.homepanel.tab.Chime.NAMES[cfg.chimeTune.coerceIn(0, com.homepanel.tab.Chime.NAMES.size - 1)], if (cfg.chimeOn) TEXT else FAINT,
                { c.setChime(cfg.chimeTune - 1, cfg.chimeVolume) }, { c.setChime(cfg.chimeTune + 1, cfg.chimeVolume) }, 150f)
            rowEnd()
            rowLabel(IconId.BELL, "내 벨소리 파일", cfg.chimeFile.ifEmpty { "mp3 같은 음악 파일을 벨소리로 씀" }, if (cfg.chimeOn) MUTED else FAINT)
            p.button(x + w - 132, ry + 8, 100, 48, "선택", WHITE, 34, TEXT)
            p.hitFlash(x + w - 140, ry + 2, 116, 60, x + w - 132, ry + 8, 100, 48) { _, _ -> c.pickChimeFile() }
            rowEnd()
            rowLabel(IconId.BELL, "벨소리 볼륨", "태블릿 벨 볼륨 안에서의 크기", if (cfg.chimeOn) MUTED else FAINT)
            stepper("${cfg.chimeVolume}%", if (cfg.chimeOn) TEXT else FAINT, { c.setChime(cfg.chimeTune, cfg.chimeVolume - 10) }, { c.setChime(cfg.chimeTune, cfg.chimeVolume + 10) })
            rowEnd()
            rowLabel(IconId.HEADSET, "통화 볼륨", "방문자 목소리의 크기")
            stepper("${cfg.talkVolume}%", TEXT, { c.setTalkVolume(cfg.talkVolume - 10) }, { c.setTalkVolume(cfg.talkVolume + 10) })
            rowEnd()
            rowLabel(IconId.DOOR, "방문 녹화", "공동현관 호출의 영상을 태블릿에 저장")
            toggle(cfg.recordOn) { cfg.recordOn = !cfg.recordOn }
            rowEnd()
            // ---- energy ----
            section("에너지 월 목표 · 요약 화면의 예상과 비교 (0 = 없음)")
            for (k in 0..3) {
                val g = cfg.energyGoal(k); val step = if (k == 0) 50 else 1
                rowLabel(if (k == 0) IconId.WX_BOLT else if (k == 1) IconId.FLAME else IconId.DROP, EnergyItems.NAMES[k])
                stepper(if (g <= 0) "없음" else "$g ${EnergyItems.UNITS[k]}", if (g <= 0) FAINT else TEXT, { c.setEnergyGoal(k, g - step) }, { c.setEnergyGoal(k, g + step) })
                rowEnd()
            }
            // ---- place and links ----
            section("위치 · 연결")
            val (_, _, place) = c.weatherSvc.location()
            val pending = c.weatherSvc.locationPending()
            rowLabel(IconId.BUILDING, "날씨 위치", if (pending) "위치 확인 중" else place.ifEmpty { "인터넷 주소로 추정" })
            p.button(x + w - 132, ry + 8, 100, 48, "변경", WHITE, 34, TEXT)
            p.hitFlash(x + w - 140, ry + 2, 116, 60, x + w - 132, ry + 8, 100, 48) { _, _ -> c.openPicker(); map.open(c) }
            rowEnd()
            // wallpad: RS485 (LANcap or EW11), LANcap and the wallpad itself (-.-.-.- = not known yet)
            val lc = c.lancapStatus
            val ws = c.wallpad
            val left = arrayOf("RS485 ${c.busSourceText()}",
                "LANcap ${if (lc.connected) lc.peer else "-.-.-.-"}", "월패드 ${c.wallpadAddr.ifEmpty { "-.-.-.-" }}")
            val right = arrayOf(
                if (ws.state != LinkState.CONNECTED) c.wallpadStatusText()
                else if (ws.rsLive) "${if (ws.rsTx) "읽기·명령" else "읽기만"} · 패킷 ${ws.packets % 10000}"
                else "${if (ws.rssi != 0) "WiFi ${ws.rssi}dBm" else "WiFi -dBm"} · 패킷 ${ws.packets % 10000}",
                if (lc.connected) "WiFi ${if (c.lancapRssi != 0) "${c.lancapRssi}" else "-"}dBm · 패킷 ${lc.lines % 10000}"
                else if (c.lancapMissingLong()) "3분 넘게 없음" else if (lc.enabled) "연결 대기" else "꺼짐", "")
            val ink = intArrayOf(if (c.wallpadLive()) ACCENT else MUTED, if (lc.connected) ACCENT else MUTED, if (c.wallpadAddr.isNotEmpty()) TEXT else FAINT)
            p.icon(IconId.BUILDING, S24, x + 32, ry + 14, if (c.wallpadLive()) ACCENT else MUTED)
            for (k in 0..2) {
                val ly = ry + 12 + k * 28f
                p.text(x + 66, ly, left[k], ink[k], Font.CAPTION)
                if (right[k].isNotEmpty()) p.rightText(x + w - 32, ly + 3, right[k], MUTED, Font.SMALL)
            }
            ry += 104; p.divider(x + 32, ry, w - 64)
            if (WifiSetup.ENABLED && lc.enabled && !c.demo) {   // give LANcap a Wi-Fi profile; stands out once LANcap has been gone 3 minutes
                val missing = c.lancapMissingLong()
                rowLabel(IconId.GEAR, "LANcap Wi-Fi", "LANcap이 쓸 Wi-Fi를 알려 줌")
                p.button(x + w - 132, ry + 8, 100, 48, "설정", if (missing) ACCENT else WHITE, if (missing) 256 else 34, if (missing) ON_ACCENT else TEXT)
                p.hitFlash(x + w - 140, ry + 2, 116, 60, x + w - 132, ry + 8, 100, 48) { _, _ -> c.wifi.begin() }
                rowEnd()
            }
            // ---- the app's own update ----
            c.updates?.let { u ->
                section("소프트웨어")
                val latest = u.latest(lc.connected); val label = u.button(); val strong = label.isNotEmpty() && !c.updating()
                val cy = ry + 32
                p.icon(if (latest) IconId.CHECK else IconId.DOWN, S24, x + 32, cy - 12, if (strong || latest) ACCENT else MUTED)
                val right = x + w - if (label.isNotEmpty()) 148 else 32
                p.rightText(right, cy - 25, "버전 ${u.installed}", TEXT)
                p.rightText(right, cy + 4, "빌드 ${com.homepanel.tab.core.Updates.buildText(u.link.current)}", FAINT, Font.SMALL)
                p.text(x + 66, cy - 25, "소프트웨어", TEXT)
                p.fitText(x + 66, cy + 4, right - x - 66 - 170, u.text(lc.connected), if (strong || latest) ACCENT else MUTED, Font.SMALL)
                if (label.isNotEmpty()) {
                    p.button(x + w - 132, ry + 8, 100, 48, label, if (strong) ACCENT else WHITE, if (strong) 256 else 34, if (strong) ON_ACCENT else TEXT)
                    p.hitFlash(x + w - 140, ry + 2, 116, 60, x + w - 132, ry + 8, 100, 48) { _, _ -> c.pressUpdate() }
                }
                rowEnd()
            }
            // ---- demo ----
            section("체험")
            rowLabel(IconId.CHECK, "체험 모드", "화면에서만 동작 · 실제 기기를 제어하지 않음", if (c.demo) WARN else MUTED)
            p.shape(x + w - 104, ry + 12, 72, 40, 20, if (c.demo) WARN else WHITE, if (c.demo) 256 else 44)
            p.circle(if (c.demo) x + w - 52 else x + w - 84, ry + 32, 15, if (c.demo) WHITE else MUTED)
            p.hitFlash(x + w - 120, ry + 2, 104, 60, x + w - 104, ry + 12, 72, 40, 20) { _, _ -> c.setDemo(!c.demo) }
            rowEnd()
            if (c.demo) {
                rowLabel(IconId.BELL, "방문 호출 시험", "체험 모드에서 호출 화면을 띄움")
                p.button(x + w - 132, ry + 8, 100, 48, "시험", WHITE, 34, TEXT)
                p.hitFlash(x + w - 140, ry + 2, 116, 60, x + w - 132, ry + 8, 100, 48) { _, _ -> c.testRing() }
                rowEnd()
            }
            ry += 8
        }
        scrollMax = max(0f, ry + scrollY - bottom)
        if (scrollY > scrollMax) scrollY = scrollMax
        scrollRect = Rect(x, top, x + w, bottom)
        p.clipHits(hits0, top, bottom)
        scrollBar(x + w - 8, top + 12, bottom - 12)
        if (!portrait) note(if (scrollMax > 0 && scrollY < scrollMax - 4) "위아래로 밀어 더 많은 설정을 볼 수 있습니다" else "설정은 바로 적용되고 태블릿에 저장됩니다", FAINT)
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
        val img = photo(photoOpen)
        if (img == null && photoOpen in pictureMiss) { photoOpen = ""; clipOpen = ""; return }   // gone or damaged; else being read
        val clip = c.callEntries().firstOrNull { !it.car && it.photo == photoOpen }?.clip ?: ""
        if (clip.isEmpty()) clipOpen = ""
        p.dim(); p.modal()
        val r = clipBox()
        val pw = r.width + 48; val ph = r.height + 48 + 92
        val x = r.left - 24; val y = r.top - 24
        p.shape(x, y, pw, ph, 34, GLASS, 236)
        p.shape(x, y, pw, ph, 34, WHITE, 60, 1.2f)
        if (clipOpen.isEmpty() && img != null) p.image(img, r.left, r.top, r.width, r.height)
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
