package com.homepanel.tab

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.util.Log
import kotlin.math.PI
import kotlin.math.exp
import kotlin.math.sin

/**
 * The visitor-call ringtone, looped until stopped: the same melody the LANcap broker sends to the lobby station
 * (res/raw/ring.wav, made by LANcap/ebyte/relay/make_ring.py, 24000 Hz mono 16 bit, one 4.2 s cycle that fades to 0).
 * If the file can't be read, a two-note door chime made in code. Other tunes made in code can be chosen (NAMES).
 * Plays on the ringtone volume (USAGE_NOTIFICATION_RINGTONE), so the tablet's ring volume and silent mode apply.
 * set() is called every UI tick and only acts on a change.
 */
class Chime(private val load: () -> ByteArray? = { null }) {
    companion object {
        const val RATE = 22050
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

        // The ringtones to choose from (settings). 0 is the melody file; the others are made here from bell-like
        // notes: start s, frequency Hz, decay s, gain. Each is one cycle, looped.
        val NAMES = listOf("기본 멜로디", "딩동", "실로폰", "산책", "종소리", "방울")
        private const val C5 = 523.25; private const val D5 = 587.33; private const val E5 = 659.25; private const val G5 = 783.99
        private const val A5 = 880.0; private const val C6 = 1046.5; private const val D6 = 1174.66; private const val E6 = 1318.51
        private const val G6 = 1567.98
        private fun n(at: Double, f: Double, decay: Double, gain: Double = 0.34) = doubleArrayOf(at, f, decay, gain)
        private val TUNES: List<Pair<Double, List<DoubleArray>>> = listOf(
            3.0 to listOf(n(0.0, E5, 0.45, 0.42), n(0.45, C5, 0.80, 0.42)),                                  // ding dong
            2.6 to listOf(n(0.0, C5, 0.22), n(0.13, E5, 0.22), n(0.26, G5, 0.22), n(0.39, C6, 0.45),         // xylophone run, twice
                          n(0.90, C5, 0.22), n(1.03, E5, 0.22), n(1.16, G5, 0.22), n(1.29, C6, 0.55)),
            3.4 to listOf(n(0.0, G5, 0.30), n(0.22, C6, 0.30), n(0.44, E6, 0.30), n(0.66, D6, 0.30),         // a walk up and back
                          n(0.88, C6, 0.30), n(1.10, E6, 0.30), n(1.40, G6, 0.70), n(1.95, E6, 0.30), n(2.17, C6, 0.80)),
            4.0 to listOf(n(0.0, C6, 0.95, 0.36), n(0.60, G5, 0.95, 0.36), n(1.20, A5, 0.95, 0.36), n(1.80, E5, 1.2, 0.38)),   // slow bells
            2.4 to listOf(n(0.0, E6, 0.12, 0.30), n(0.09, G6, 0.12, 0.30), n(0.18, E6, 0.12, 0.30), n(0.27, G6, 0.12, 0.30),   // a small bell shaken
                          n(0.36, E6, 0.12, 0.30), n(0.45, G6, 0.35, 0.30), n(0.95, E6, 0.12, 0.30), n(1.04, G6, 0.12, 0.30),
                          n(1.13, E6, 0.12, 0.30), n(1.22, G6, 0.12, 0.30), n(1.31, E6, 0.12, 0.30), n(1.40, G6, 0.45, 0.30)))

        /** One cycle of the fallback chime (ding dong) as 16-bit PCM at RATE. */
        fun cycle(): ShortArray = synth(1)
        /** One cycle of made tune `tune` (1 .. NAMES.size - 1) as 16-bit PCM at RATE. */
        fun synth(tune: Int): ShortArray {
            val (cycleS, notes) = TUNES[(tune - 1).coerceIn(0, TUNES.size - 1)]
            val n = (RATE * cycleS).toInt()
            val pcm = FloatArray(n)
            for (note in notes) {
                val s0 = (note[0] * RATE).toInt(); val freq = note[1]; val decayS = note[2]; val gain = note[3]
                for (i in s0 until n) {
                    val t = (i - s0).toDouble() / RATE
                    val env = exp(-t / decayS) * minOf(1.0, t / 0.004)      // 4 ms attack: no click
                    if (t > 0.01 && env < 1e-4) break   // faded out (not during the attack, which starts at 0)
                    // a bell-like tone: the note plus two softer overtones that fade faster
                    val v = sin(2 * PI * freq * t) + 0.35 * sin(2 * PI * 2 * freq * t) * exp(-t / 0.25) +
                        0.15 * sin(2 * PI * 3 * freq * t) * exp(-t / 0.12)
                    pcm[i] += (gain * env * v).toFloat()
                }
            }
            val fade = RATE / 2                // the last 0.5 s fades to 0: no click where the loop starts again
            for (i in n - fade until n) pcm[i] *= (n - 1 - i).toFloat() / fade
            return ShortArray(n) { (pcm[it].coerceIn(-1f, 1f) * 32767).toInt().toShort() }
        }
    }

    private val fileSound: Pair<Int, ShortArray>? by lazy {
        (try { load()?.let { parseWav(it) } } catch (e: Exception) { Log.w(TAG, "ring file: $e"); null })?.takeIf { it.second.isNotEmpty() }
    }
    private var made: Pair<Int, ShortArray>? = null   // the made tune last played (tune index, PCM)
    /** Which ringtone (index of NAMES) and how loud (10..100 % of the tablet's ring volume). A change while it rings
     *  starts it again. */
    var tune = 0
        set(v) { val t = v.coerceIn(0, NAMES.size - 1); if (t != field) { field = t; restart() } }
    var volume = 100
        set(v) { field = v.coerceIn(10, 100); track?.let { try { it.setVolume(gain()) } catch (_: Exception) {} } }
    private fun gain() = (volume / 100f).let { it * it }   // the ear hears level steps, not amplitude
    private val sound: Pair<Int, ShortArray> get() {
        if (tune == 0) fileSound?.let { return it }
        val t = if (tune == 0) 1 else tune
        made?.takeIf { it.first == t }?.let { return RATE to it.second }
        return RATE to synth(t).also { made = t to it }
    }
    private var wanted = false            // the call's own ringing (set)
    private var previewUntil = 0L         // settings: one cycle to hear the choice
    /** Plays one cycle now (settings: a tune or a volume was chosen). */
    fun preview() {
        val (rate, pcm) = sound
        previewUntil = System.currentTimeMillis() + pcm.size * 1000L / rate
        restart(); start()
    }
    private fun restart() { if (track != null) { stop(); if (wanted || System.currentTimeMillis() < previewUntil) start() } }
    private var track: AudioTrack? = null
    private var failed = false            // no retry every tick until the next stop

    fun set(on: Boolean) { wanted = on; if (on) start() else if (System.currentTimeMillis() >= previewUntil) stop() }

    private fun start() {
        if (track != null || failed) return
        val (rate, pcm) = sound
        track = try {
            AudioTrack.Builder()
                .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_NOTIFICATION_RINGTONE)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION).build())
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

    fun stop() {
        failed = false
        val t = track ?: return
        track = null
        try { t.stop() } catch (_: Exception) {}
        t.release()
    }
}
