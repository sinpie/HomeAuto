package com.homepanel.tab.ui

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.key
import androidx.compose.runtime.remember
import androidx.compose.ui.viewinterop.AndroidView
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.unit.TextUnit
import androidx.compose.ui.unit.TextUnitType
import com.homepanel.tab.R
import com.homepanel.tab.core.PanelController
import kotlin.math.abs
import kotlin.math.hypot

/** Draw-time statistics for the debug port (PERF): the whole frame, and the slowest time of each section since the
 *  last PERF (main thread only, like the panel's per-section PERF). */
object DrawStats {
    @Volatile var lastUs = 0L; @Volatile var maxUs = 0L; @Volatile var frames = 0L
    val sections = LinkedHashMap<String, Long>()
    inline fun <T> time(name: String, block: () -> T): T {
        val t0 = System.nanoTime()
        val r = block()
        val us = (System.nanoTime() - t0) / 1000
        if (us > (sections[name] ?: -1L)) sections[name] = us
        return r
    }
}

// The whole panel screen: background photo, the painter canvas, and (only while searching in the map picker) a real
// text field for the Android keyboard. A touch first goes through the controller's wake rule (dim screen: the touch
// only wakes it; a repeat at the same spot right after is a ghost touch); then a touch that does not move is a tap,
// sent on release like the panel. In the map picker one finger drags and two fingers zoom (one level per 1.5x).
@Composable
fun PanelScreen(c: PanelController, painter: Painter, screens: Screens, map: MapView) {
    BoxWithConstraints(Modifier.fillMaxSize()) {
        val density = LocalDensity.current
        val wPx = constraints.maxWidth.toFloat(); val hPx = constraints.maxHeight.toFloat()
        screens.portrait = hPx > wPx
        map.setDensity(density.density)
        Image(painterResource(R.drawable.background), null, Modifier.fillMaxSize(), contentScale = ContentScale.Crop)
        Canvas(Modifier.fillMaxSize().pointerInput(Unit) {
            awaitEachGesture {
                val down = awaitFirstDown(requireUnconsumed = false)
                val start = painter.toDesign(down.position.x, down.position.y)
                if (!c.touchDown(start.x, start.y)) {   // woke the screen, or a ghost touch: nothing else happens
                    c.refresh()
                    do { val e = awaitPointerEvent(PointerEventPass.Main); e.changes.forEach { it.consume() } } while (e.changes.any { it.pressed })
                    return@awaitEachGesture
                }
                val slop = 12 * painter.u
                val pickerDrag = c.pickerOpen && !map.searchOpen && start.y > (if (screens.portrait) 142f else 100f)
                val listDrag = screens.wifiListRect?.contains(start) == true   // LANcap Wi-Fi pick list
                val paneDrag = !listDrag && !c.pickerOpen && screens.scrollRect?.contains(start) == true   // settings rows, control cards
                var moved = false; var pinched = false; var pinchStart = 0f
                var last = down.position
                while (true) {
                    val e = awaitPointerEvent(PointerEventPass.Main)
                    val pressed = e.changes.filter { it.pressed }
                    if (pressed.isEmpty()) break
                    if (pressed.size >= 2) {
                        val a = pressed[0].position; val b = pressed[1].position
                        val dist = hypot(a.x - b.x, a.y - b.y)
                        if (!pinched) { pinched = true; moved = true; pinchStart = maxOf(dist, 20f) }
                        else if (pickerDrag || (c.pickerOpen && !map.searchOpen)) {
                            val mx = (a.x + b.x) / 2 - wPx / 2; val my = (a.y + b.y) / 2 - hPx / 2
                            if (dist > pinchStart * 1.5f) { map.zoomAt(1, mx, my); pinchStart = dist; c.refresh() }
                            else if (dist < pinchStart / 1.5f) { map.zoomAt(-1, mx, my); pinchStart = dist; c.refresh() }
                        }
                        e.changes.forEach { it.consume() }
                        continue
                    }
                    if (pinched) continue   // one finger left after a pinch: wait for release
                    val p = pressed[0].position
                    if (!moved && abs(p.x - down.position.x) + abs(p.y - down.position.y) > slop) moved = true
                    if (moved && pickerDrag) { map.drag(p.x - last.x, p.y - last.y); c.refresh() }
                    if (moved && paneDrag) { screens.scrollBy(-(p.y - last.y) / painter.u); c.refresh() }
                    if (moved && listDrag) { screens.scrollWifiList(-(p.y - last.y) / painter.u); c.refresh() }
                    last = p
                    pressed[0].consume()
                }
                if (!moved && !pinched) { painter.tap(start.x, start.y); c.refresh() }
            }
        }) {
            val t0 = System.nanoTime()
            @Suppress("UNUSED_VARIABLE") val v = c.version   // redraw when the controller says something changed
            painter.begin(this, screens.designW, screens.designH)
            screens.draw()
            val us = (System.nanoTime() - t0) / 1000
            DrawStats.lastUs = us; DrawStats.maxUs = maxOf(DrawStats.maxUs, us); DrawStats.frames++
        }
        SearchField(c, screens, map, wPx, hPx)
        WifiFields(c, screens, wPx, hPx)
        ClipPlayer(c, screens, wPx, hPx)
    }
}

// A lobby call's recording (calls/c<at>.mp4), played in the photo popup over the box Screens drew; a new view per
// clip (it plays once; the view and its player go when the popup closes or turns back to the photo).
@Composable
private fun ClipPlayer(c: PanelController, screens: Screens, wPx: Float, hPx: Float) {
    @Suppress("UNUSED_VARIABLE") val v = c.version
    if (c.activeRing >= 0) return   // a call came: its popup is on top, and the recording must not play over the bell
    val f = c.calls.clipFile(screens.clipOpen) ?: return
    val r = screens.clipBox()
    val density = LocalDensity.current
    val u = minOf(wPx / screens.designW, hPx / screens.designH)
    val ox = (wPx - screens.designW * u) / 2; val oy = (hPx - screens.designH * u) / 2
    key(f.path) {
        with(density) {
            Box(Modifier.offset((ox + r.left * u).toDp(), (oy + r.top * u).toDp()).size((r.width * u).toDp(), (r.height * u).toDp()),
                contentAlignment = Alignment.Center) {
                // a texture view: drawn inside the panel's window (a surface view, VideoView's, left the rest of the
                // screen blank while it played on this tablet)
                AndroidView({ ctx -> ClipView(ctx, f.path) }, Modifier.fillMaxSize())
            }
        }
    }
}

// The search text field (Android keyboard) over the drawn search box. Its own composable: it reads the controller's
// version, so only this part is recomposed on a change (the canvas above only redraws).
@Composable
private fun SearchField(c: PanelController, screens: Screens, map: MapView, wPx: Float, hPx: Float) {
    val density = LocalDensity.current
    @Suppress("UNUSED_VARIABLE") val v2 = c.version
    val call = c.activeRing >= 0   // its popup is on top: no text field over it, and the keyboard goes
    val field = if (c.pickerOpen && map.searchOpen && !call) map.searchField else null
    if (call && c.pickerOpen) { val kb = LocalSoftwareKeyboardController.current; LaunchedEffect(Unit) { kb?.hide() } }
    if (field != null) {
        val u = minOf(wPx / screens.designW, hPx / screens.designH)
        val ox = (wPx - screens.designW * u) / 2; val oy = (hPx - screens.designH * u) / 2
        val focus = remember { FocusRequester() }
        val keyboard = LocalSoftwareKeyboardController.current
        with(density) {
            Box(Modifier.offset((ox + field.left * u).toDp(), (oy + field.top * u).toDp()).size((field.width * u).toDp(), (field.height * u).toDp()),
                contentAlignment = Alignment.CenterStart) {
                BasicTextField(map.query, { map.query = it; c.refresh() },
                    Modifier.focusRequester(focus),
                    singleLine = true,
                    textStyle = TextStyle(color = color(TEXT), fontSize = TextUnit(19 * u / density.density / density.fontScale, TextUnitType.Sp)),
                    cursorBrush = SolidColor(color(ACCENT)),
                    keyboardOptions = KeyboardOptions(imeAction = ImeAction.Search),
                    keyboardActions = KeyboardActions(onSearch = { c.search(map.query); keyboard?.hide(); c.refresh() }))
            }
        }
        LaunchedEffect(Unit) { focus.requestFocus(); keyboard?.show() }
    }
}


// The LANcap Wi-Fi form's two text fields (name, password) over the boxes Screens drew; only while it is editable.
@Composable
private fun WifiFields(c: PanelController, screens: Screens, wPx: Float, hPx: Float) {
    val density = LocalDensity.current
    @Suppress("UNUSED_VARIABLE") val v3 = c.version
    val keyboard = LocalSoftwareKeyboardController.current
    val w0 = c.wifi
    if (!w0.open || w0.step != com.homepanel.tab.core.WifiSetup.Step.EDIT || w0.listOpen || c.activeRing >= 0) {
        // form closed, sending, or the pick list / a call over it: no fields, and the keyboard goes with them
        if (w0.open) LaunchedEffect(w0.step, w0.listOpen) { keyboard?.hide() }
        return
    }
    val rects = screens.wifiFieldRects()
    val w = c.wifi
    val u = minOf(wPx / screens.designW, hPx / screens.designH)
    val ox = (wPx - screens.designW * u) / 2; val oy = (hPx - screens.designH * u) / 2
    val nameFocus = remember { FocusRequester() }; val pskFocus = remember { FocusRequester() }
    val style = TextStyle(color = color(TEXT), fontSize = TextUnit(19 * u / density.density / density.fontScale, TextUnitType.Sp))
    @Composable
    fun field(r: Rect, value: String, onChange: (String) -> Unit, focus: FocusRequester, password: Boolean, last: Boolean) = with(density) {
        Box(Modifier.offset((ox + r.left * u).toDp(), (oy + r.top * u).toDp()).size((r.width * u).toDp(), (r.height * u).toDp()),
            contentAlignment = Alignment.CenterStart) {
            BasicTextField(value, onChange, Modifier.focusRequester(focus), singleLine = true, textStyle = style,
                cursorBrush = SolidColor(color(ACCENT)),
                visualTransformation = if (password && !w.showPsk) PasswordVisualTransformation() else VisualTransformation.None,
                keyboardOptions = KeyboardOptions(autoCorrect = false, keyboardType = if (password) KeyboardType.Password else KeyboardType.Text,
                    imeAction = if (last) ImeAction.Done else ImeAction.Next),
                keyboardActions = KeyboardActions(onNext = { pskFocus.requestFocus() },
                    onDone = { keyboard?.hide(); w.submit(c.lancapStatus.connected); c.refresh() }))
        }
    }
    field(rects.first, w.ssid, { w.ssid = it; c.refresh() }, nameFocus, false, false)
    field(rects.second, w.psk, { w.psk = it; c.refresh() }, pskFocus, true, true)
    LaunchedEffect(Unit) { (if (w.ssid.isEmpty()) nameFocus else pskFocus).requestFocus(); keyboard?.show() }
}

/** Plays one file once, fitted (letterboxed) into the view; the player goes with the view's texture. */
private class ClipView(ctx: android.content.Context, private val path: String) : android.view.TextureView(ctx),
    android.view.TextureView.SurfaceTextureListener {
    private var player: android.media.MediaPlayer? = null
    private var surface: android.view.Surface? = null
    init { surfaceTextureListener = this }
    override fun onSurfaceTextureAvailable(st: android.graphics.SurfaceTexture, w: Int, h: Int) {
        val s = android.view.Surface(st).also { surface = it }
        player = try {
            android.media.MediaPlayer().apply {
                setDataSource(path); setSurface(s)
                setOnVideoSizeChangedListener { _, vw, vh -> fit(vw, vh) }
                setOnPreparedListener { it.start() }
                prepareAsync()
            }
        } catch (e: Exception) { android.util.Log.w("HomePanel", "clip play: $e"); null }
    }
    private fun fit(vw: Int, vh: Int) {
        if (vw <= 0 || vh <= 0 || width == 0 || height == 0) return
        val k = minOf(width / vw.toFloat(), height / vh.toFloat())
        val sx = vw * k / width; val sy = vh * k / height
        setTransform(android.graphics.Matrix().apply { setScale(sx, sy, width / 2f, height / 2f) })
    }
    override fun onSurfaceTextureSizeChanged(st: android.graphics.SurfaceTexture, w: Int, h: Int) {
        player?.let { fit(it.videoWidth, it.videoHeight) }
    }
    override fun onSurfaceTextureDestroyed(st: android.graphics.SurfaceTexture): Boolean {
        player?.release(); player = null
        surface?.release(); surface = null
        return true
    }
    override fun onSurfaceTextureUpdated(st: android.graphics.SurfaceTexture) {}
}
