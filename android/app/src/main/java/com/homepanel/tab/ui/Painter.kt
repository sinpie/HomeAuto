package com.homepanel.tab.ui

import android.content.res.Resources
import android.graphics.BitmapFactory
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.RoundRect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ColorFilter
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.PathOperation
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.clipRect
import androidx.compose.ui.text.TextLayoutResult
import androidx.compose.ui.text.TextMeasurer
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.drawText
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.TextUnit
import androidx.compose.ui.unit.TextUnitType
import kotlin.math.roundToInt

// The panel's drawing primitives (HomePanel/gfx.cpp) on a Compose DrawScope. Coordinates are the panel's design pixels
// (1024 x 600 in landscape, 600 x 1024 in portrait), scaled by `u` to the tablet's pixels; alpha is 0..256 like the
// panel. While drawing, touch targets are recorded (hit); a tap goes to the topmost one under the finger.

// Palette (gfx.h): dark glass over the photo background, one emerald accent.
const val WHITE = 0xFFFFFF; const val BLACK = 0x000000; const val GLASS = 0x0B1230
const val TEXT = 0xF8FAFC; const val MUTED = 0xB6C2D9; const val FAINT = 0x8C99B5
const val ACCENT = 0x34D399; const val ON_ACCENT = 0x052E21; const val WARN = 0xFBBF24; const val ON_WARN = 0x3B2503
const val DANGER = 0xF87171; const val HEAT = 0xFB923C; const val ON_HEAT = 0x3A1503
const val WX_SUN = 0xFDB813; const val WX_RAYS = 0xFCD34D; const val WX_MOON = 0xDADCE0; const val WX_MOON_DARK = 0x475569
const val WX_CLOUD_D = 0xF1F5F9; const val WX_SHADE_D = 0xCBD5E1; const val WX_CLOUD_N = 0xCBD5E1; const val WX_SHADE_N = 0x94A3B8
const val WX_BACK = 0x94A3B8; const val WX_RAIN_C = 0x60A5FA; const val WX_SNOW_C = 0xE0F2FE; const val WX_BOLT_C = 0xFACC15; const val WX_FOG_C = 0xCBD5E1

// Fonts of tools/make_font.py: pixel size, weight, line box height, and the baseline below the box top.
enum class Font(val px: Int, val weight: Int, val height: Int, val baseline: Int) {
    CAPTION(19, 400, 24, 18), BODY(23, 500, 27, 21), TITLE(30, 700, 36, 28), DISPLAY(60, 600, 47, 46), SMALL(14, 400, 17, 13)
}
const val S24 = 24; const val S32 = 32; const val S56 = 56; const val S80 = 80

fun color(c: Int, alpha: Int = 256) = Color(0xFF000000.toInt() or c).copy(alpha = (alpha.coerceIn(0, 256) / 256f))

class Hit(val rect: Rect, val circle: Boolean, val flash: Rect?, val flashR: Float, val action: (Float, Float) -> Unit)

class Painter(res: Resources, val measurer: TextMeasurer, val moon: MoonRender) {
    lateinit var d: DrawScope
    var u = 1f; private set
    var ox = 0f; private set
    var oy = 0f; private set
    var w = 1024f; private set     // design width / height of the current layout
    var h = 600f; private set
    val hits = ArrayList<Hit>()
    var flash: Rect? = null; var flashR = 18f; var flashUntil = 0L

    private val icons = IconId.entries.associateWith { BitmapFactory.decodeResource(res, it.res, BitmapFactory.Options().apply { inScaled = false }).asImageBitmap() }
    private val styles = HashMap<Pair<Font, Float>, TextStyle>()
    // Laid-out text per font for the current scale: a text is measured (width) and drawn many times per frame, and
    // TextMeasurer's own cache still builds and hashes a full layout input each time. Cleared when the scale changes.
    private val layouts = Array(Font.entries.size) {   // least recently used go first (clocks and countdowns make new strings)
        object : LinkedHashMap<String, TextLayoutResult>(64, 0.75f, true) {
            override fun removeEldestEntry(e: MutableMap.MutableEntry<String, TextLayoutResult>?) = size > 400
        }
    }
    private var layoutU = 0f
    private val tints = HashMap<Long, ColorFilter>()   // icon tint per colour (a ColorFilter is a native object)

    fun begin(scope: DrawScope, designW: Float, designH: Float) {
        d = scope
        w = designW; h = designH
        u = minOf(scope.size.width / designW, scope.size.height / designH)
        ox = (scope.size.width - designW * u) / 2; oy = (scope.size.height - designH * u) / 2
        hits.clear()
    }
    fun px(x: Float) = ox + x * u
    fun py(y: Float) = oy + y * u
    /** Design coordinates of a touch at tablet pixel (x, y). */
    fun toDesign(x: Float, y: Float) = Offset((x - ox) / u, (y - oy) / u)

    // ---- touch targets ----
    fun hit(x: Number, y: Number, w: Number, h: Number, flash: Boolean = true, r: Number = 18, action: (Float, Float) -> Unit) {
        val rc = Rect(x.toFloat(), y.toFloat(), x.toFloat() + w.toFloat(), y.toFloat() + h.toFloat())
        hits += Hit(rc, false, if (flash) rc else null, r.toFloat(), action)
    }
    fun hitFlash(x: Number, y: Number, w: Number, h: Number, fx: Number, fy: Number, fw: Number, fh: Number, r: Number = 18, action: (Float, Float) -> Unit) {
        hits += Hit(Rect(x.toFloat(), y.toFloat(), x.toFloat() + w.toFloat(), y.toFloat() + h.toFloat()), false,
            Rect(fx.toFloat(), fy.toFloat(), fx.toFloat() + fw.toFloat(), fy.toFloat() + fh.toFloat()), r.toFloat(), action)
    }
    fun hitCircle(cx: Number, cy: Number, r: Number, flashR: Number, action: (Float, Float) -> Unit) {
        val c = cx.toFloat(); val e = cy.toFloat(); val rr = r.toFloat(); val f = flashR.toFloat()
        hits += Hit(Rect(c - rr, e - rr, c + rr, e + rr), true, Rect(c - f, e - f, c + f, e + f), f, action)
    }
    /** The targets added since index `from` belong to a scrolled pane showing top..bottom: those outside it are
     *  dropped, the others are cut to it. */
    fun clipHits(from: Int, top: Float, bottom: Float) {
        var i = from
        while (i < hits.size) {
            val hh = hits[i]; val r = hh.rect
            val gone = if (hh.circle) r.center.y < top || r.center.y > bottom else minOf(r.bottom, bottom) - maxOf(r.top, top) < 16
            if (gone) { hits.removeAt(i); continue }
            if (!hh.circle && (r.top < top || r.bottom > bottom)) {
                val f = hh.flash?.let { Rect(it.left, maxOf(it.top, top), it.right, maxOf(minOf(it.bottom, bottom), maxOf(it.top, top) + 1)) }
                hits[i] = Hit(Rect(r.left, maxOf(r.top, top), r.right, minOf(r.bottom, bottom)), false, f, hh.flashR, hh.action)
            }
            i++
        }
    }
    /** An overlay: taps outside its own targets do nothing. */
    fun modal() { hits.clear(); hits += Hit(Rect(-1e5f, -1e5f, 1e5f, 1e5f), false, null, 0f) { _, _ -> } }
    fun tap(x: Float, y: Float): Boolean {
        for (i in hits.indices.reversed()) {
            val hh = hits[i]
            val inside = if (hh.circle) { val c = hh.rect.center; val r = hh.rect.width / 2; (x - c.x) * (x - c.x) + (y - c.y) * (y - c.y) <= r * r } else hh.rect.contains(Offset(x, y))
            if (inside) {
                hh.flash?.let { flash = it; flashR = hh.flashR; flashUntil = System.currentTimeMillis() + 160 }
                hh.action(x, y); return true
            }
        }
        return false
    }
    fun drawFlash() {
        val f = flash ?: return
        if (System.currentTimeMillis() > flashUntil) { flash = null; return }
        shape(f.left - 3, f.top - 3, f.width + 6, f.height + 6, flashR + 3, ACCENT, 220, 3f)
    }

    // ---- shapes ----
    fun shape(x: Number, y: Number, w: Number, h: Number, r: Number, c: Int, alpha: Int = 256, ring: Float = 0f) {
        val xf = x.toFloat(); val yf = y.toFloat(); val wf = w.toFloat(); val hf = h.toFloat(); val rf = r.toFloat()
        if (ring > 0) {
            val inset = ring / 2
            d.drawRoundRect(color(c, alpha), Offset(px(xf + inset), py(yf + inset)), Size((wf - ring) * u, (hf - ring) * u),
                CornerRadius(maxOf(0f, rf - inset) * u), style = Stroke(ring * u))
        } else d.drawRoundRect(color(c, alpha), Offset(px(xf), py(yf)), Size(wf * u, hf * u), CornerRadius(rf * u))
    }
    fun glass(x: Number, y: Number, w: Number, h: Number, r: Number, alpha: Int = 168) {
        shape(x, y, w, h, r, GLASS, alpha)
        shape(x, y, w, h, r, WHITE, 36, 1.2f)
    }
    fun circle(cx: Number, cy: Number, r: Number, c: Int, alpha: Int = 256) =
        d.drawCircle(color(c, alpha), r.toFloat() * u, Offset(px(cx.toFloat()), py(cy.toFloat())))
    fun disc(cx: Float, cy: Float, r: Float, c: Int, alpha: Int = 256, clipY: Float = 1e9f) {
        if (clipY < 1e8f) d.clipRect(0f, 0f, d.size.width, py(clipY)) { drawCircle(color(c, alpha), r * u, Offset(px(cx), py(cy))) }
        else d.drawCircle(color(c, alpha), r * u, Offset(px(cx), py(cy)))
    }
    /** A picture stretched into the box (x, y, w, h). */
    fun image(b: ImageBitmap, x: Number, y: Number, w: Number, h: Number) {
        d.drawImage(b, IntOffset.Zero, IntSize(b.width, b.height), IntOffset(px(x.toFloat()).roundToInt(), py(y.toFloat()).roundToInt()),
            IntSize((w.toFloat() * u).roundToInt(), (h.toFloat() * u).roundToInt()), filterQuality = androidx.compose.ui.graphics.FilterQuality.Low)
    }
    fun span(x: Number, y: Number, w: Number, c: Int, alpha: Int) = shape(x, y, w, 1, 0, c, alpha)
    fun divider(x: Number, y: Number, w: Number) = span(x, y, w, WHITE, 28)
    fun dim() = d.drawRect(Color(0f, 0f, 0f, 0.625f))
    fun plot(x: Float, y: Float, c: Int, alpha: Int) = d.drawCircle(color(c, alpha), maxOf(0.7f, 0.75f * u), Offset(px(x + 0.5f), py(y + 0.5f)))
    /** Many plot() dots in one draw call; xy: design x, y pairs. */
    fun plots(xy: FloatArray, n: Int, c: Int, alpha: Int) {
        if (n == 0) return
        val pts = ArrayList<Offset>(n)
        for (i in 0 until n) pts.add(Offset(px(xy[2 * i] + 0.5f), py(xy[2 * i + 1] + 0.5f)))
        d.drawPoints(pts, androidx.compose.ui.graphics.PointMode.Points, color(c, alpha), strokeWidth = 2 * maxOf(0.7f, 0.75f * u),
            cap = androidx.compose.ui.graphics.StrokeCap.Round)
    }

    /** A filled shape through n design points (x, y pairs). */
    fun fill(xy: FloatArray, n: Int, c: Int, alpha: Int = 256) {
        if (n < 3) return
        val path = Path().apply { moveTo(px(xy[0]), py(xy[1])); for (i in 1 until n) lineTo(px(xy[2 * i]), py(xy[2 * i + 1])); close() }
        d.drawPath(path, color(c, alpha))
    }
    /** A line through n design points (x, y pairs), optionally dashed (dash design px). */
    fun polyline(xy: FloatArray, n: Int, c: Int, alpha: Int = 256, width: Float = 2.5f, dash: Float = 0f) {
        if (n < 2) return
        val path = Path().apply { moveTo(px(xy[0]), py(xy[1])); for (i in 1 until n) lineTo(px(xy[2 * i]), py(xy[2 * i + 1])) }
        d.drawPath(path, color(c, alpha), style = Stroke(width * u, cap = androidx.compose.ui.graphics.StrokeCap.Round,
            join = androidx.compose.ui.graphics.StrokeJoin.Round,
            pathEffect = if (dash > 0) androidx.compose.ui.graphics.PathEffect.dashPathEffect(floatArrayOf(dash * u, dash * u)) else null))
    }

    // ---- text ----
    private fun style(f: Font): TextStyle = styles.getOrPut(f to u) {
        TextStyle(fontSize = TextUnit(f.px * u / d.density / d.fontScale, TextUnitType.Sp), fontWeight = FontWeight(f.weight))
    }
    fun layout(s: String, f: Font): TextLayoutResult {
        if (u != layoutU) { layoutU = u; layouts.forEach { it.clear() } }
        val m = layouts[f.ordinal]
        m[s]?.let { return it }
        val r = measurer.measure(s, style(f), overflow = TextOverflow.Clip, softWrap = false, maxLines = 1, constraints = Constraints())
        m[s] = r
        return r
    }
    fun textWidth(s: String, f: Font = Font.BODY) = if (s.isEmpty()) 0f else layout(s, f).size.width / u
    fun text(x: Number, y: Number, s: String, c: Int, f: Font = Font.BODY, alpha: Int = 256) {
        if (s.isEmpty()) return
        val r = layout(s, f)
        d.drawText(r, color(c, alpha), Offset(px(x.toFloat()), py(y.toFloat() + f.baseline) - r.firstBaseline))
    }
    fun centerText(x: Number, y: Number, w: Number, s: String, c: Int, f: Font = Font.BODY) =
        text(x.toFloat() + (w.toFloat() - textWidth(s, f)) / 2, y, s, c, f)
    fun rightText(right: Number, y: Number, s: String, c: Int, f: Font = Font.BODY) = text(right.toFloat() - textWidth(s, f), y, s, c, f)
    /** Text cut with "…" to fit w. */
    fun fitText(x: Number, y: Number, w: Number, s: String, c: Int, f: Font) {
        var t = s
        if (textWidth(t, f) > w.toFloat()) {
            while (t.isNotEmpty() && textWidth("$t…", f) > w.toFloat()) t = t.dropLast(1)
            t += "…"
        }
        text(x, y, t, c, f)
    }

    // ---- icons ----
    fun icon(id: IconId, size: Int, x: Number, y: Number, c: Int, alpha: Int = 256) {
        val img = icons.getValue(id)
        d.drawImage(img, IntOffset.Zero, IntSize(img.width, img.height),
            IntOffset(px(x.toFloat()).roundToInt(), py(y.toFloat()).roundToInt()), IntSize((size * u).roundToInt(), (size * u).roundToInt()),
            colorFilter = tint(c, alpha))
    }
    private fun tint(c: Int, alpha: Int): ColorFilter {
        val k = (c.toLong() shl 12) or alpha.coerceIn(0, 256).toLong()
        return tints.getOrPut(k) { ColorFilter.tint(color(c, alpha)) }
    }
    fun iconCenter(id: IconId, size: Int, cx: Number, cy: Number, c: Int, alpha: Int = 256) =
        icon(id, size, cx.toFloat() - size / 2f, cy.toFloat() - size / 2f, c, alpha)
    fun iconChip(x: Number, y: Number, id: IconId, fill: Int, alpha: Int, ink: Int) {
        shape(x, y, 52, 52, 16, fill, alpha)
        iconCenter(id, S32, x.toFloat() + 26, y.toFloat() + 26, ink)
    }
    fun button(x: Number, y: Number, w: Number, h: Number, label: String, fill: Int, alpha: Int, ink: Int, iconId: IconId? = null) {
        val xf = x.toFloat(); val yf = y.toFloat(); val wf = w.toFloat(); val hf = h.toFloat()
        shape(xf, yf, wf, hf, minOf(20f, hf / 2), fill, alpha)
        val tw = textWidth(label, Font.BODY) + (if (iconId != null) 32 else 0)
        var tx = xf + (wf - tw) / 2
        if (iconId != null) { iconCenter(iconId, S24, tx + 12, yf + hf / 2, ink); tx += 32 }
        text(tx, yf + (hf - Font.BODY.height) / 2, label, ink)
    }

    // ---- sun and moon ----
    fun moonDisc(cx: Float, cy: Float, r: Float, age: Double, lit: Int, dark: Int, darkAlpha: Int, shadow: MoonShadow? = null) {
        val rp = r * u
        val img = DrawStats.time("moon") { moon.disc(rp, age, lit, dark, darkAlpha, shadow) }
        val half = img.width / 2f
        d.drawImage(img, Offset(px(cx) - half, py(cy) - half))
    }
    fun sunDisc(cx: Float, cy: Float, r: Float, c: Int, cover: SunCoverF? = null) {
        if (cover == null) { disc(cx, cy, r, c); return }
        val sun = Path().apply { addOval(Rect(Offset(px(cx), py(cy)), r * u)) }
        val mr = cover.moonR * r * u
        val m = Path().apply { addOval(Rect(Offset(px(cx + cover.dx * r), py(cy + cover.dy * r)), mr)) }
        val out = Path().apply { op(sun, m, PathOperation.Difference) }
        d.drawPath(out, color(c))
    }
    @Suppress("unused") fun roundRectPath(x: Float, y: Float, w: Float, h: Float, r: Float) =
        Path().apply { addRoundRect(RoundRect(px(x), py(y), px(x + w), py(y + h), CornerRadius(r * u))) }
}

class MoonShadow(val dx: Float, val dy: Float, val umbraR: Float, val penumbraR: Float)
class SunCoverF(val dx: Float, val dy: Float, val moonR: Float)
