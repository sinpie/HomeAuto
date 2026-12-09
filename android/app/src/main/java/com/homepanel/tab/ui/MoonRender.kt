package com.homepanel.tab.ui

import android.content.res.AssetManager
import android.graphics.Bitmap
import android.util.LruCache
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.PI
import kotlin.math.ceil
import kotlin.math.cos
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin
import kotlin.math.sqrt

// The moon at its real phase, drawn per pixel from the surface map (assets/moon.bin, tools/make_moon.py: seas and
// craters at their real positions, mipmapped) exactly like HomePanel/gfx.cpp moonDisc(): phase, earthshine on the night
// side, crater relief lit by the real sun direction, and Earth's copper shadow during a lunar eclipse.
// Rendered at the tablet's pixel size into a bitmap and kept (LRU) while the inputs are the same.
class MoonRender(assets: AssetManager) {
    private class Level(val size: Int, val pixels: ShortArray, val relief: ByteArray)
    private val levels: List<Level> = try {
        val b = ByteBuffer.wrap(assets.open("moon.bin").use { it.readBytes() }).order(ByteOrder.LITTLE_ENDIAN)
        List(b.short.toInt() and 0xFFFF) {
            val n = b.short.toInt() and 0xFFFF
            val px = ShortArray(n * n).also { a -> for (i in a.indices) a[i] = b.short }
            val rel = ByteArray(n * n).also { a -> b.get(a) }
            Level(n, px, rel)
        }
    } catch (_: Exception) { emptyList() }
    val loaded get() = levels.isNotEmpty()
    private data class Key(val r10: Int, val ageQ: Int, val lit: Int, val dark: Int, val darkAlpha: Int, val sh: List<Int>?)
    private val cache = LruCache<Key, ImageBitmap>(24)

    private fun level(r: Float): Level? {   // smallest level >= 1.8 r, else the largest
        var best: Level? = null
        for (m in levels) {
            val fits = m.size >= 1.8f * r
            if (best == null) best = m
            else if (fits && (best.size < 1.8f * r || m.size < best.size)) best = m
            else if (!fits && best.size < 1.8f * r && m.size > best.size) best = m
        }
        return best
    }

    fun disc(r: Float, age: Double, lit: Int, dark: Int, darkAlpha: Int, shadow: MoonShadow?): ImageBitmap {
        val ageQ = (age * 20).roundToInt()   // 0.05 day steps: the phase moves ~1 px per hour at most
        // (a String.format key cost about 1 ms a frame with two moons on the weather page)
        val key = Key((r * 10).roundToInt(), ageQ, lit, dark, darkAlpha,
            shadow?.let { s -> listOf(s.dx, s.dy, s.umbraR, s.penumbraR).map { (it * 1000).roundToInt() } })
        cache.get(key)?.let { return it }
        val img = render(r, ageQ / 20.0, lit, dark, darkAlpha, shadow)
        cache.put(key, img)
        return img
    }

    private fun smooth(e0: Float, e1: Float, x: Float): Float { var t = (x - e0) / (e1 - e0); t = t.coerceIn(0f, 1f); return t * t * (3 - 2 * t) }
    private fun r8(c: Int) = (c shr 16) and 255
    private fun g8(c: Int) = (c shr 8) and 255
    private fun b8(c: Int) = c and 255
    private fun c565r(p: Int) = ((p shr 11) and 31) * (255f / 31)
    private fun c565g(p: Int) = ((p shr 5) and 63) * (255f / 63)
    private fun c565b(p: Int) = (p and 31) * (255f / 31)

    private fun render(r: Float, age: Double, lit: Int, dark: Int, darkAlpha: Int, shadow: MoonShadow?): ImageBitmap {
        val n = ceil(2 * r + 2).toInt()
        val c = n / 2f
        val out = IntArray(n * n)
        val theta = 2 * PI * age / 29.530588853
        val sx = sin(theta).toFloat(); val sz = -cos(theta).toFloat()
        val dR = r8(dark).toFloat(); val dG = g8(dark).toFloat(); val dB = b8(dark).toFloat()
        val fR = r8(lit).toFloat(); val fG = g8(lit).toFloat(); val fB = b8(lit).toFloat()
        val map = level(r)
        val edgeSoft = 1.5f / r; val invR = 1f / r
        val sample = FloatArray(4)
        for (py in 0 until n) for (px in 0 until n) {
            val dx = px + 0.5f - c; val dy = py + 0.5f - c; val dist = sqrt(dx * dx + dy * dy)
            val cov = min(1f, max(0f, r + 0.5f - dist))
            if (cov <= 0) continue
            val nx = (dx * invR).coerceIn(-1f, 1f); val ny = (dy * invR).coerceIn(-1f, 1f)
            val rr = min(1f, dist * invR); val z = sqrt(max(0f, 1 - rr * rr))
            val inc = nx * sx + z * sz
            val litCov = smooth(-edgeSoft, edgeSoft * 2.5f, inc)
            if (map != null) sampleMoon(map, nx, ny, sample) else { sample[0] = fR; sample[1] = fG; sample[2] = fB; sample[3] = 0f }
            val sR = sample[0]; val sG = sample[1]; val sB = sample[2]; val slope = sample[3]
            // background (night side, earthshine) then the lit surface over it, as the panel blends them
            var oR = 0f; var oG = 0f; var oB = 0f; var oA = 0f
            if (cov * litCov < 0.999f) {
                val a = darkAlpha / 256f * cov * (1 - litCov)
                oR = dR + (sR - dR) * 0.08f; oG = dG + (sG - dG) * 0.08f; oB = dB + (sB - dB) * 0.08f; oA = a
            }
            if (litCov > 0) {
                val relief = min(1.35f, max(0.45f, (inc - slope * sx) / max(inc, 0.12f)))
                val k1 = 0.55f + 0.45f * smooth(0f, 0.5f, inc)
                var cR = 200 + (sR - 200) * k1; var cG = 203 + (sG - 203) * k1; var cB = 209 + (sB - 209) * k1
                val k2 = (0.84f + 0.16f * smooth(0f, 0.6f, inc)) * relief
                cR *= k2; cG *= k2; cB *= k2
                if (shadow != null) {
                    val dd = hypot(nx - shadow.dx, ny - shadow.dy)
                    val pen = 1 - smooth(shadow.umbraR, shadow.penumbraR, dd)
                    val umb = 1 - smooth(shadow.umbraR - 0.06f, shadow.umbraR + 0.06f, dd)
                    val lum = (sR + sG + sB) / 3
                    cR += (dR - cR) * pen * 0.35f; cG += (dG - cG) * pen * 0.35f; cB += (dB - cB) * pen * 0.35f
                    val k = 0.6f + 0.4f * smooth(170f, 225f, lum)
                    cR += (124 * k - cR) * umb * 0.85f; cG += (45 * k - cG) * umb * 0.85f; cB += (18 * k - cB) * umb * 0.85f
                }
                val a = cov * litCov
                // "over" composite of the lit layer onto the dark layer
                val outA = a + oA * (1 - a)
                if (outA > 0) {
                    oR = (cR * a + oR * oA * (1 - a)) / outA; oG = (cG * a + oG * oA * (1 - a)) / outA; oB = (cB * a + oB * oA * (1 - a)) / outA
                }
                oA = outA
            }
            if (oA <= 0) continue
            out[py * n + px] = ((oA * 255).roundToInt().coerceIn(0, 255) shl 24) or (oR.roundToInt().coerceIn(0, 255) shl 16) or
                (oG.roundToInt().coerceIn(0, 255) shl 8) or oB.roundToInt().coerceIn(0, 255)
        }
        return Bitmap.createBitmap(out, n, n, Bitmap.Config.ARGB_8888).asImageBitmap()
    }

    private fun sampleMoon(m: Level, nx: Float, ny: Float, o: FloatArray) {
        val n = m.size
        val u = (nx + 1) * 0.5f * n - 0.5f; val v = (ny + 1) * 0.5f * n - 0.5f
        val x0 = max(0, min(n - 2, floor(u).toInt())); val y0 = max(0, min(n - 2, floor(v).toInt()))
        val fx = (u - x0).coerceIn(0f, 1f); val fy = (v - y0).coerceIn(0f, 1f)
        val i = y0 * n + x0
        val p0 = m.pixels[i].toInt() and 0xFFFF; val p1 = m.pixels[i + 1].toInt() and 0xFFFF
        val p2 = m.pixels[i + n].toInt() and 0xFFFF; val p3 = m.pixels[i + n + 1].toInt() and 0xFFFF
        fun lerp(a: Float, b: Float, t: Float) = a + (b - a) * t
        o[0] = lerp(lerp(c565r(p0), c565r(p1), fx), lerp(c565r(p2), c565r(p3), fx), fy)
        o[1] = lerp(lerp(c565g(p0), c565g(p1), fx), lerp(c565g(p2), c565g(p3), fx), fy)
        o[2] = lerp(lerp(c565b(p0), c565b(p1), fx), lerp(c565b(p2), c565b(p3), fx), fy)
        val q = m.relief
        val ra = q[i] + (q[i + 1] - q[i]) * fx; val rb = q[i + n] + (q[i + n + 1] - q[i + n]) * fx
        o[3] = (ra + (rb - ra) * fy) / 64f
    }
}
