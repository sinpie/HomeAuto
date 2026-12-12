package com.homepanel.tab

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.media.MediaPlayer
import android.os.Handler
import android.os.Looper
import java.io.File
import android.util.Log
import kotlin.math.PI
import kotlin.math.exp
import kotlin.math.sin

/**
 * The visitor-call ringtone, looped until stopped. Seven to choose from (settings): six tunes made here from modelled
 * instruments (vibraphone, piano, marimba, music box, harp: the partials of each with their own decays, two slightly
 * detuned voices, a small room reverb; 44100 Hz), and a music file the user picked (mp3 and the like, MediaPlayer).
 * Tune 0 is the melody the LANcap broker sends to the lobby station (LANcap/ebyte/relay/make_ring.py), played here on
 * a vibraphone with a soft harmony; res/raw/ring.wav (that script's own output) plays while a tune is still being
 * made, or if the picked file can't be played.
 * Plays on the ringtone volume (USAGE_NOTIFICATION_RINGTONE), so the tablet's ring volume and silent mode apply.
 * set() is called every UI tick and only acts on a change.
 */
class Chime(private val load: () -> ByteArray? = { null }) {
    companion object {
        const val RATE = 44100
        const val CYCLE_S = 3.0                       // ding at 0 s, dong at 0.45 s, quiet until 3 s, then again
        private const val TAG = "Chime"

        /** A 16-bit mono PCM WAV: (rate, samples), or null if it is not one. */
        fun parseWav(b: ByteArray): Pair<Int, ShortArray>? {
            fun u16(o: Int) = (b[o].toInt() and 0xff) or ((b[o + 1].toInt() and 0xff) shl 8)
            fun u32(o: Int) = u16(o) or (u16(o + 2) shl 16)
            fun tag(o: Int) = String(b, o, 4, Charsets.US_ASCII)
            if (b.size < 44 || tag(0) != "RIFF" || tag(8) != "WAVE") return null
            var o = 12; var rate = 0; var ok = false
            while (o + 8 <= b.size) {
                val id = tag(o); val len = u32(o + 4); val body = o + 8
                if (len < 0 || body + len > b.size) return null
                when (id) {
                    "fmt " -> { if (len < 16) return null
                        ok = u16(body) == 1 && u16(body + 2) == 1 && u16(body + 14) == 16; rate = u32(body + 4) }
                    "data" -> {
                        if (!ok || rate !in 8000..48000) return null
                        return rate to ShortArray(len / 2) { u16(body + 2 * it).toShort() }
                    }
                }
                o = body + len + (len and 1)
            }
            return null
        }

        val NAMES = listOf("기본 멜로디", "마림바", "산책", "오르골", "아침 햇살", "내 파일")
        const val CUSTOM = 5                           // NAMES index of the user's own file
        // An instrument: its partials (frequency ratio, level, decay relative to the note's), how far its two voices
        // are detuned, the attack in seconds and the depth of a 5 Hz tremolo.
        private class Inst(val partials: Array<DoubleArray>, val detune: Double, val attack: Double, val tremolo: Double = 0.0, val stiff: Double = 0.0)
        private fun pt(ratio: Double, level: Double, decay: Double) = doubleArrayOf(ratio, level, decay)
        private val VIBES = Inst(arrayOf(pt(1.0, 1.0, 1.0), pt(4.0, 0.20, 0.30), pt(10.0, 0.04, 0.08)), 0.0012, 0.006, 0.16)
        private val PIANO = Inst(arrayOf(pt(1.0, 1.0, 1.0), pt(2.0, 0.52, 0.72), pt(3.0, 0.30, 0.55), pt(4.0, 0.18, 0.44), pt(5.0, 0.11, 0.36),
            pt(6.0, 0.07, 0.30), pt(7.0, 0.04, 0.25)), 0.0007, 0.004, 0.0, 0.00035)
        private val MARIMBA = Inst(arrayOf(pt(1.0, 1.0, 1.0), pt(3.9, 0.26, 0.18), pt(9.2, 0.07, 0.06)), 0.0, 0.003)
        private val MUSICBOX = Inst(arrayOf(pt(1.0, 1.0, 1.0), pt(2.76, 0.30, 0.45), pt(5.40, 0.13, 0.22), pt(8.93, 0.05, 0.10)), 0.0010, 0.002)
        private val HARP = Inst(arrayOf(pt(1.0, 1.0, 1.0), pt(2.0, 0.42, 0.60), pt(3.0, 0.20, 0.42), pt(4.0, 0.10, 0.30), pt(5.0, 0.05, 0.22),
            pt(6.0, 0.03, 0.18)), 0.0005, 0.002)
        /** loop: the tune runs round without a gap (notes still sounding at the end carry over into the start). */
        private class Tune(val cycleS: Double, val inst: Inst, val notes: List<DoubleArray>, val loop: Boolean = true)
        // A note: start s, MIDI key, decay s, level.
        private fun n(at: Double, key: Int, decay: Double, gain: Double = 0.30) = doubleArrayOf(at, key.toDouble(), decay, gain)
        private fun roll(at: Double, keys: IntArray, decay: Double, gap: Double = 0.075) = keys.mapIndexed { i, k -> n(at + i * gap, k, decay, if (i == keys.size - 1) 0.30 else 0.22) }
        /** Notes on a beat grid: (beat, key) pairs, one beat = unit seconds. */
        private fun line(unit: Double, decay: Double, gain: Double, vararg p: Pair<Double, Int>) = p.map { n(it.first * unit, it.second, decay, gain) }
        /** The same keys together at a beat (a chord under the melody). */
        private fun chord(unit: Double, beat: Double, decay: Double, gain: Double, vararg keys: Int) = keys.map { n(beat * unit, it, decay, gain) }
        // ding dong: E5 then C5, each with a soft note under and over it, then a pause. Not in the list (user 2026-12-11):
        // only what plays if nothing else can.
        private val DING = Tune(3.0, VIBES, listOf(n(0.0, 76, 0.75, 0.36), n(0.0, 83, 0.45, 0.09), n(0.0, 64, 0.6, 0.12),
            n(0.50, 72, 1.1, 0.36), n(0.50, 79, 0.6, 0.09), n(0.50, 60, 0.9, 0.12)), loop = false)
        // Each tune is arranged like the harp one the user liked (2026-12-11): a chord progression
        // of four or eight bars that leads back into its own start, broken chords underneath, the melody on top, and
        // no gap at the loop point.
        private val TUNES: List<Tune> = listOf(
            // the lobby melody (make_ring.py: D5 F#5 A5 D6, B5 A5 F#5 D5) carried on through D - Bm - G - A
            Tune(32 * 0.22, VIBES,
                line(0.22, 1.1, 0.30, 0.0 to 74, 1.0 to 78, 2.0 to 81, 3.0 to 86, 5.0 to 83, 6.0 to 81, 7.0 to 78,
                    8.0 to 74, 12.0 to 78, 13.0 to 81, 14.0 to 83,
                    16.0 to 86, 17.0 to 83, 18.0 to 79, 19.0 to 83, 21.0 to 86, 22.0 to 88, 23.0 to 86,
                    24.0 to 85, 25.0 to 81, 26.0 to 76, 28.0 to 81, 30.0 to 83, 31.0 to 81) +
                line(0.22, 1.4, 0.13, 0.0 to 50, 2.0 to 57, 4.0 to 62, 6.0 to 57, 8.0 to 47, 10.0 to 54, 12.0 to 59, 14.0 to 54,
                    16.0 to 43, 18.0 to 50, 20.0 to 55, 22.0 to 50, 24.0 to 45, 26.0 to 52, 28.0 to 57, 30.0 to 52)),
            // marimba: a syncopated figure through C - Am - F - G with a walking bass
            Tune(32 * 0.15, MARIMBA,
                line(0.15, 0.40, 0.30, 0.0 to 72, 1.5 to 76, 3.0 to 79, 4.0 to 84, 5.5 to 79, 7.0 to 76,
                    8.0 to 69, 9.5 to 72, 11.0 to 76, 12.0 to 81, 13.5 to 76, 15.0 to 72,
                    16.0 to 65, 17.5 to 69, 19.0 to 72, 20.0 to 77, 21.5 to 81, 23.0 to 84,
                    24.0 to 67, 25.5 to 71, 27.0 to 74, 28.0 to 79, 29.5 to 83, 31.0 to 74) +
                line(0.15, 0.9, 0.24, 0.0 to 48, 3.0 to 55, 4.0 to 60, 6.0 to 55, 8.0 to 45, 11.0 to 52, 12.0 to 57, 14.0 to 52,
                    16.0 to 41, 19.0 to 48, 20.0 to 53, 22.0 to 48, 24.0 to 43, 27.0 to 50, 28.0 to 55, 30.0 to 47)),
            // a walk (piano, G - Em - C - D): the tune strolls up, looks back, climbs to E6 and turns for home, over a
            // rolling left hand in quavers
            Tune(16 * 0.25, PIANO,
                line(0.25, 0.8, 0.32, 0.0 to 74, 1.0 to 79, 1.5 to 81, 2.0 to 83, 3.0 to 86, 4.0 to 83, 4.5 to 81, 5.0 to 79, 6.0 to 76, 7.0 to 79,
                    8.0 to 81, 9.0 to 83, 9.5 to 84, 10.0 to 86, 11.0 to 88, 12.0 to 86, 13.0 to 83, 13.5 to 81, 14.0 to 78, 15.0 to 76) +
                line(0.125, 0.8, 0.13, 0.0 to 43, 1.0 to 50, 2.0 to 55, 3.0 to 59, 4.0 to 62, 5.0 to 59, 6.0 to 55, 7.0 to 50,
                    8.0 to 40, 9.0 to 47, 10.0 to 52, 11.0 to 55, 12.0 to 59, 13.0 to 55, 14.0 to 52, 15.0 to 47,
                    16.0 to 36, 17.0 to 43, 18.0 to 48, 19.0 to 52, 20.0 to 55, 21.0 to 52, 22.0 to 48, 23.0 to 43,
                    24.0 to 38, 25.0 to 45, 26.0 to 50, 27.0 to 54, 28.0 to 57, 29.0 to 54, 30.0 to 50, 31.0 to 45)),
            // music box: an eight-bar waltz in F (F - Dm - Bb - C, F - Dm - Bb - C7), bass on one and two rising notes after
            Tune(24 * 0.26, MUSICBOX,
                line(0.26, 0.9, 0.30, 0.0 to 81, 2.0 to 84, 3.0 to 89, 4.0 to 88, 5.0 to 86, 6.0 to 86, 8.0 to 82, 9.0 to 84, 10.0 to 82, 11.0 to 79,
                    12.0 to 81, 14.0 to 84, 15.0 to 89, 16.0 to 88, 17.0 to 86, 18.0 to 86, 19.0 to 89, 20.0 to 91, 21.0 to 88, 22.0 to 86, 23.0 to 82) +
                line(0.26, 1.0, 0.14, 0.0 to 53, 1.0 to 60, 2.0 to 65, 3.0 to 50, 4.0 to 57, 5.0 to 62, 6.0 to 46, 7.0 to 53, 8.0 to 58,
                    9.0 to 48, 10.0 to 55, 11.0 to 60, 12.0 to 53, 13.0 to 60, 14.0 to 65, 15.0 to 50, 16.0 to 57, 17.0 to 62,
                    18.0 to 46, 19.0 to 53, 20.0 to 58, 21.0 to 48, 22.0 to 55, 23.0 to 58)),
            // morning light (harp, D - Bm - G - A): the strings run up each chord and three notes sing on top
            // (no closing run: user request)
            Tune(32 * 0.20, HARP,
                line(0.20, 1.1, 0.20, 0.0 to 50, 1.0 to 57, 2.0 to 62, 3.0 to 66, 4.0 to 69,
                    8.0 to 47, 9.0 to 54, 10.0 to 59, 11.0 to 62, 12.0 to 66,
                    16.0 to 43, 17.0 to 50, 18.0 to 55, 19.0 to 59, 20.0 to 62,
                    24.0 to 45, 25.0 to 52, 26.0 to 57, 27.0 to 61, 28.0 to 64) +
                line(0.20, 1.2, 0.32, 5.0 to 78, 6.0 to 81, 7.0 to 86, 13.0 to 78, 14.0 to 83, 15.0 to 81,
                    21.0 to 79, 22.0 to 83, 23.0 to 88, 29.0 to 85, 30.0 to 83, 31.0 to 81)))

        /** One cycle of the ding dong as 16-bit PCM at RATE. */
        fun cycle(): ShortArray = render(DING)
        /** One cycle of made tune `tune` (0 .. CUSTOM - 1) as 16-bit PCM at RATE. */
        fun synth(tune: Int): ShortArray = render(TUNES[tune.coerceIn(0, TUNES.size - 1)])
        private fun render(tn: Tune): ShortArray {
            val n = (RATE * tn.cycleS).toInt()
            val dry = FloatArray(n)
            val inst = tn.inst
            val voices = if (inst.detune > 0) doubleArrayOf(1 - inst.detune, 1 + inst.detune) else doubleArrayOf(1.0)
            for (note in tn.notes) {
                val s0 = (note[0] * RATE).toInt(); val gain = note[3] / voices.size
                val f0 = 440.0 * Math.pow(2.0, (note[1] - 69) / 12.0)
                for ((pi, part) in inst.partials.withIndex()) {
                    val tau = note[2] * part[2]
                    val len = minOf(if (tn.loop) 2 * n else n - s0, (tau * 7 * RATE).toInt())   // to -60 dB; a looped tune's tail runs on into its start
                    val stretch = if (inst.stiff > 0) Math.sqrt(1 + inst.stiff * (pi + 1) * (pi + 1)) else 1.0   // a stiff string's partials run sharp
                    for (dv in voices) {
                        val f = f0 * part[0] * stretch * dv
                        if (f > RATE * 0.45) continue
                        val w = 2 * PI * f / RATE; val a = gain * part[1]
                        // the sine by rotation and the decay by a factor per sample (no sin or exp per sample)
                        val cw = kotlin.math.cos(w); val sw = sin(w)
                        var sn = 0.0; var cs = 1.0
                        val fall = exp(-1.0 / (tau * RATE)); var env = 1.0
                        val rise = (inst.attack * RATE).toInt().coerceAtLeast(1)
                        val trem = inst.tremolo > 0 && pi == 0
                        val tw = 2 * PI * 5.2 / RATE; val tcw = kotlin.math.cos(tw); val tsw = sin(tw); var tsn = 0.0; var tcs = 1.0
                        for (i in 0 until len) {
                            var e = env * (if (i < rise) i.toDouble() / rise else 1.0)
                            if (trem) { e *= 1 - inst.tremolo * 0.5 * (1 - tcs); val x = tcs * tcw - tsn * tsw; tsn = tsn * tcw + tcs * tsw; tcs = x }
                            dry[(s0 + i) % n] += (a * e * sn).toFloat()
                            val x = cs * cw - sn * sw; sn = sn * cw + cs * sw; cs = x
                            env *= fall
                        }
                    }
                }
            }
            // a small room (Schroeder): four feedback combs, two all-pass stages, mixed under the dry sound. A looped
            // tune goes through twice and the second round is kept, so the room's tail also carries over the loop point.
            val m = if (tn.loop) 2 * n else n
            val wet = FloatArray(m)
            for ((d, g) in listOf(1557 to 0.78f, 1617 to 0.77f, 1491 to 0.79f, 1422 to 0.80f)) {
                val buf = FloatArray(m)
                for (i in 0 until m) { buf[i] = dry[i % n] + (if (i >= d) buf[i - d] * g else 0f); wet[i] += buf[i] * 0.25f }
            }
            for (d in intArrayOf(225, 556)) {
                val src = wet.copyOf()
                for (i in 0 until m) { val back = if (i >= d) wet[i - d] else 0f; val inp = if (i >= d) src[i - d] else 0f; wet[i] = -0.5f * src[i] + inp + 0.5f * back }
            }
            val pcm = FloatArray(n) { dry[it] + 0.16f * wet[m - n + it] }
            if (!tn.loop) {
                val fade = RATE / 2            // the last 0.5 s fades to 0: no click where the loop starts again
                for (i in n - fade until n) pcm[i] *= (n - 1 - i).toFloat() / fade
            }
            var peak = 1e-6f
            for (v in pcm) if (v > peak) peak = v else if (-v > peak) peak = -v
            val k = 0.82f / peak               // every tune equally loud
            return ShortArray(n) { (pcm[it] * k * 32767).toInt().toShort() }
        }
    }

    private val fileSound: Pair<Int, ShortArray>? by lazy {
        (try { load()?.let { parseWav(it) } } catch (e: Exception) { Log.w(TAG, "ring file: $e"); null })?.takeIf { it.second.isNotEmpty() }
    }
    private val made = arrayOfNulls<ShortArray>(CUSTOM)   // the tunes made so far (a tune takes a second or two: on its own thread)
    private val making = BooleanArray(CUSTOM)
    private val after = Array(CUSTOM) { ArrayList<() -> Unit>() }   // what to do when a tune being made is there
    private val main by lazy { Handler(Looper.getMainLooper()) }
    /** Makes tune t on its own thread if it is not there yet; then() runs on the main thread when it is. */
    private fun prepare(t: Int, then: () -> Unit = {}) {
        if (t !in 0 until CUSTOM) return then()
        if (made[t] != null) return then()
        after[t] += then
        if (making[t]) return
        making[t] = true
        Thread({
            val pcm = try { synth(t) } catch (e: Throwable) { Log.w(TAG, "tune $t: $e"); null }
            main.post { made[t] = pcm; making[t] = false; val run = after[t].toList(); after[t].clear(); if (pcm != null) run.forEach { it() } }
        }, "chime-tune").apply { priority = Thread.MIN_PRIORITY }.start()
    }
    /** Makes the chosen tune ahead of the first call (at start). */
    fun warm() { prepare(tune) { warmNext(0) } }
    private fun warmNext(t: Int) { if (t < CUSTOM) prepare(t) { warmNext(t + 1) } }   // then the others, one after another: a choice in settings plays at once
    /** The user's own music file (NAMES[CUSTOM]); null or missing: the default melody plays instead. */
    var customFile: File? = null
    /** Which ringtone (index of NAMES) and how loud (10..100 % of the tablet's ring volume). A change while it rings
     *  starts it again. */
    var tune = 0
        set(v) { val t = v.coerceIn(0, NAMES.size - 1); if (t != field) { field = t; prepare(t); restart() } }
    var volume = 100
        set(v) {
            field = v.coerceIn(10, 100)
            try { track?.setVolume(gain()); player?.setVolume(gain(), gain()) } catch (_: Exception) {}
        }
    private fun gain() = (volume / 100f).let { it * it }   // the ear hears level steps, not amplitude
    /** The PCM to loop now: the chosen tune if it is made, else the melody file (the tune is being made meanwhile). */
    private fun sound(): Pair<Int, ShortArray> {
        val t = if (tune in 0 until CUSTOM) tune else 0
        made[t]?.let { return RATE to it }
        prepare(t)
        return fileSound ?: (RATE to cycle())
    }
    private var wanted = false            // the call's own ringing (set)
    private var previewUntil = 0L         // settings: one cycle to hear the choice
    /** Plays the choice once now (settings: a tune or a volume was chosen). */
    fun preview() {
        val t = tune
        prepare(t) {
            if (t != tune) return@prepare
            val ms = if (t == CUSTOM && customFile?.exists() == true) 8000L else (made.getOrNull(t) ?: made[0])?.let { it.size * 1000L / RATE } ?: 4200L   // "my file" without a file plays the default melody
            previewUntil = System.currentTimeMillis() + ms
            stopNow(); start()
        }
    }
    private fun restart() { if (track != null || player != null) { stopNow(); if (wanted || System.currentTimeMillis() < previewUntil) start() } }
    private var track: AudioTrack? = null
    private var player: MediaPlayer? = null
    private var failed = false            // no retry every tick until the next stop
    private fun attrs() = AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_NOTIFICATION_RINGTONE)
        .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION).build()

    fun set(on: Boolean) { wanted = on; if (on) start() else if (System.currentTimeMillis() >= previewUntil) stopNow() }

    private fun start() {
        if (track != null || player != null || failed) return
        val f = customFile
        if (tune == CUSTOM && f != null && f.exists()) {
            val m = MediaPlayer()
            player = try {
                m.apply {
                    setAudioAttributes(attrs()); setDataSource(f.path); isLooping = true
                    setVolume(gain(), gain()); prepare(); start()
                }
            } catch (e: Exception) { Log.w(TAG, "own file: $e"); m.release(); null }
            if (player != null) return     // a file that can't be played: the melody below
        }
        val (rate, pcm) = sound()
        track = try {
            AudioTrack.Builder()
                .setAudioAttributes(attrs())
                .setAudioFormat(AudioFormat.Builder().setSampleRate(rate).setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setTransferMode(AudioTrack.MODE_STATIC)
                .setBufferSizeInBytes(pcm.size * 2)
                .build().apply {
                    write(pcm, 0, pcm.size)
                    setVolume(gain())
                    setLoopPoints(0, pcm.size, -1)   // loop until stopped
                    play()
                }
        } catch (e: Exception) { Log.w(TAG, "chime: $e"); failed = true; null }
    }

    private fun stopNow() {
        failed = false
        track?.let { t -> track = null; try { t.stop() } catch (_: Exception) {}; t.release() }
        player?.let { m -> player = null; try { m.stop() } catch (_: Exception) {}; m.release() }
    }
    /** Stops everything (the activity is paused). */
    fun stop() { previewUntil = 0L; stopNow() }
}
