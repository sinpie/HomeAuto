package com.homepanel.tab

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.util.Log
import kotlin.math.PI
import kotlin.math.exp
import kotlin.math.sin

/**
 * The visitor-call ringtone: a two-note door chime ("ding-dong") made in code (no sound file), looped until stopped.
 * Plays on the ringtone volume (USAGE_NOTIFICATION_RINGTONE), so the tablet's ring volume and silent mode apply.
 * set() is called every UI tick and only acts on a change.
 */
class Chime {
    companion object {
        const val RATE = 22050
        const val CYCLE_S = 3.0                       // ding at 0 s, dong at 0.45 s, quiet until 3 s, then again
        private const val TAG = "Chime"

        /** One cycle of the chime as 16-bit PCM. */
        fun cycle(): ShortArray {
            val n = (RATE * CYCLE_S).toInt()
            val pcm = FloatArray(n)
            fun note(startS: Double, freq: Double, decayS: Double, gain: Double) {
                val s0 = (startS * RATE).toInt()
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
            note(0.0, 659.25, 0.45, 0.42)     // E5
            note(0.45, 523.25, 0.80, 0.42)    // C5
            val fade = RATE / 2                // the last 0.5 s fades to 0: no click where the loop starts again
            for (i in n - fade until n) pcm[i] *= (n - 1 - i).toFloat() / fade
            return ShortArray(n) { (pcm[it].coerceIn(-1f, 1f) * 32767).toInt().toShort() }
        }
    }

    private val pcm by lazy { cycle() }
    private var track: AudioTrack? = null
    private var failed = false            // no retry every tick until the next stop

    fun set(on: Boolean) { if (on) start() else stop() }

    private fun start() {
        if (track != null || failed) return
        track = try {
            AudioTrack.Builder()
                .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_NOTIFICATION_RINGTONE)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION).build())
                .setAudioFormat(AudioFormat.Builder().setSampleRate(RATE).setChannelMask(AudioFormat.CHANNEL_OUT_MONO)
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setTransferMode(AudioTrack.MODE_STATIC)
                .setBufferSizeInBytes(pcm.size * 2)
                .build().apply {
                    write(pcm, 0, pcm.size)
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
