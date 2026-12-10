package com.homepanel.tab.link

import android.graphics.Bitmap
import android.graphics.Paint
import android.graphics.Rect
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.media.MediaMuxer
import android.util.Log
import android.view.Surface
import java.io.File
import java.nio.ByteBuffer

// The first CLIP_MS of a lobby call as one MP4 (the user's request: about 30 s of picture and sound, less when the
// call ends sooner). Pictures: each decoded picture is drawn on the input surface of the tablet's hardware H.264
// encoder as it arrives (the surface stamps it with System.nanoTime). Sound: both voices, the caller's and this
// tablet's microphone, are added into one 8 kHz track by the time they come (the caller's only reaches the panel
// that has the call), then AAC-encoded when the clip ends. The encoded pictures stay in memory (about 1 MB) and the
// file is written on its own thread at the end, so the receive thread never waits for the disk.
class CallRecorder(private val file: File, private val done: (File?, String) -> Unit) {
    companion object {
        const val CLIP_MS = 30_000L
        const val RATE = 8000                  // the call's voice rate (G.723.1)
        const val VIDEO_BPS = 300_000          // 352x288 at the station's ~15 pictures/s
        const val AUDIO_BPS = 16_000
        const val FPS = 15
        private const val TAG = "HomePanel"
        /** caller voice / this tablet's microphone (VideoLink.voice's src) */
        const val CALLER = 0; const val MIC = 1

        /** The H.264 encoders, hardware ones first (their names do not start with OMX.google / c2.android). */
        fun avcEncoders(): List<String> = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos
            .filter { it.isEncoder && it.supportedTypes.any { t -> t.equals(MediaFormat.MIMETYPE_VIDEO_AVC, true) } }
            .sortedBy { if (it.isHardwareAccelerated) 0 else 1 }.map { it.name }

        /** Adds n samples of s into mix at sample index at, clipped to 16 bits; returns the index after them. */
        fun mixInto(mix: ShortArray, at: Int, s: ShortArray, n: Int): Int {
            for (k in 0 until n) {
                val i = at + k
                if (i < 0) continue
                if (i >= mix.size) break
                mix[i] = (mix[i] + s[k]).coerceIn(Short.MIN_VALUE.toInt(), Short.MAX_VALUE.toInt()).toShort()
            }
            return at + n
        }
    }
    private class Sample(val data: ByteArray, val ptsUs: Long, val flags: Int)

    @Volatile var encoderName = "-"; private set
    private var enc: MediaCodec? = null
    private var surface: Surface? = null
    private var dst = Rect()
    private val paint = Paint(Paint.FILTER_BITMAP_FLAG)
    private var videoFormat: MediaFormat? = null
    private val video = ArrayList<Sample>()
    private val info = MediaCodec.BufferInfo()
    private val lock = Any()
    private var t0 = 0L                        // System.nanoTime of the first picture (sound sample 0)
    private val mix = ShortArray((RATE * CLIP_MS / 1000).toInt())
    private val next = intArrayOf(-1, -1)      // where each voice's next frame goes
    private var voiced = false
    @Volatile var finished = false; private set

    /** A decoded picture (receive thread). Draws it on the encoder's surface; at CLIP_MS the clip ends. */
    fun picture(bmp: Bitmap) {
        if (finished) return
        val now = System.nanoTime()
        if (enc == null) {
            if (!open(bmp.width, bmp.height)) { finish(); return }
            synchronized(lock) { t0 = now }
        }
        if (now - t0 >= CLIP_MS * 1_000_000) { finish(); return }
        try {
            val s = surface ?: return
            val c = s.lockHardwareCanvas()
            try { c.drawBitmap(bmp, null, dst, paint) } finally { s.unlockCanvasAndPost(c) }
            drain(false)
        } catch (e: Exception) { Log.w(TAG, "clip: $e"); finish() }
    }

    /** n samples of 8 kHz voice from src (CALLER: receive thread, MIC: talk thread), placed by when they come:
     *  right after the same voice's last frame, unless that is over 0.3 s behind (a gap) or 0.5 s ahead (a burst). */
    fun voice(src: Int, s: ShortArray, n: Int) {
        synchronized(lock) {
            if (finished || t0 == 0L) return
            val now = ((System.nanoTime() - t0) * RATE / 1_000_000_000L).toInt()
            val at = if (next[src] < now - RATE * 3 / 10) now else next[src]
            if (at > now + RATE / 2) return
            next[src] = mixInto(mix, at, s, n)
            voiced = true
        }
    }

    private fun open(w0: Int, h0: Int): Boolean {
        val w = w0 and 1.inv(); val h = h0 and 1.inv()
        if (w < 16 || h < 16) return false
        val fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, VIDEO_BPS)
            setInteger(MediaFormat.KEY_FRAME_RATE, FPS)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
        }
        for (name in avcEncoders()) {
            val c = try { MediaCodec.createByCodecName(name) } catch (e: Exception) { continue }
            try {
                c.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                surface = c.createInputSurface()
                c.start()
                enc = c; encoderName = name; dst = Rect(0, 0, w, h)
                return true
            } catch (e: Exception) {
                Log.w(TAG, "clip: $name: $e")
                surface?.release(); surface = null
                c.release()
            }
        }
        return false
    }

    private fun drain(end: Boolean) {
        val c = enc ?: return
        var waits = 0
        while (true) {
            val i = c.dequeueOutputBuffer(info, if (end) 10_000 else 0)
            when {
                i == MediaCodec.INFO_TRY_AGAIN_LATER -> if (!end || ++waits > 100) return
                i == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> videoFormat = c.outputFormat
                i >= 0 -> {
                    val b = c.getOutputBuffer(i)
                    if (b != null && info.size > 0 && info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0) {
                        val d = ByteArray(info.size); b.position(info.offset); b.get(d)
                        video += Sample(d, info.presentationTimeUs, info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME)
                    }
                    c.releaseOutputBuffer(i, false)
                    if (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) return
                }
            }
        }
    }

    /** Ends the clip (at CLIP_MS, or the link ended) and writes the file on its own thread; done(file or null, why). */
    fun finish() {
        synchronized(lock) { if (finished) return; finished = true }
        Thread({ write() }, "clip").apply { isDaemon = true; start() }
    }

    private fun write() {
        var why = "ok"
        var out: File? = null
        try {
            enc?.let { c -> try { c.signalEndOfInputStream(); drain(true) } catch (e: Exception) { Log.w(TAG, "clip end: $e") } }
            val vf = videoFormat
            if (vf == null || video.isEmpty()) { why = "nopicture"; return }
            val base = video[0].ptsUs
            val durUs = video.last().ptsUs - base + 1_000_000L / FPS
            val audio = if (voiced) try { aac(minOf(mix.size.toLong(), durUs * RATE / 1_000_000).toInt()) } catch (e: Exception) {
                Log.w(TAG, "clip audio: $e"); null } else null
            val tmp = File(file.path + ".tmp")
            val m = MediaMuxer(tmp.path, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
            try {
                val vt = m.addTrack(vf)
                val at = audio?.let { m.addTrack(it.first) } ?: -1
                m.start()
                val bi = MediaCodec.BufferInfo()
                var ia = 0
                for (s in video) {   // interleaved by time
                    val t = s.ptsUs - base
                    while (audio != null && ia < audio.second.size && audio.second[ia].ptsUs <= t) {
                        val a = audio.second[ia++]; bi.set(0, a.data.size, a.ptsUs, a.flags); m.writeSampleData(at, ByteBuffer.wrap(a.data), bi)
                    }
                    bi.set(0, s.data.size, t, s.flags); m.writeSampleData(vt, ByteBuffer.wrap(s.data), bi)
                }
                while (audio != null && ia < audio.second.size) {
                    val a = audio.second[ia++]; bi.set(0, a.data.size, a.ptsUs, a.flags); m.writeSampleData(at, ByteBuffer.wrap(a.data), bi)
                }
                m.stop()
            } finally { m.release() }
            if (!tmp.renameTo(file)) { tmp.delete(); why = "rename"; return }
            out = file
            if (audio == null) why = "novoice"
        } catch (e: Exception) {
            Log.w(TAG, "clip: $e"); why = "failed:${e.javaClass.simpleName}"
            File(file.path + ".tmp").delete()
        } finally {
            try { enc?.stop() } catch (_: Exception) {}
            try { enc?.release() } catch (_: Exception) {}
            surface?.release()
            enc = null; surface = null; video.clear()
            done(out, why)
        }
    }

    /** mix[0 until n] -> AAC-LC (mono, RATE); the track format and its samples. */
    private fun aac(n: Int): Pair<MediaFormat, List<Sample>> {
        val fmt = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, RATE, 1).apply {
            setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
            setInteger(MediaFormat.KEY_BIT_RATE, AUDIO_BPS)
            setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 4096)
        }
        val c = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
        val out = ArrayList<Sample>()
        var format: MediaFormat? = null
        try {
            c.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            c.start()
            val bi = MediaCodec.BufferInfo()
            var pos = 0; var inputDone = false; var spins = 0
            while (true) {
                if (!inputDone) {
                    val i = c.dequeueInputBuffer(10_000)
                    if (i >= 0) {
                        val b = c.getInputBuffer(i)!!
                        b.clear(); b.order(java.nio.ByteOrder.LITTLE_ENDIAN)   // MediaCodec takes little-endian PCM
                        val k = minOf(n - pos, b.capacity() / 2, 1024)
                        for (j in 0 until k) b.putShort(mix[pos + j])
                        val pts = pos * 1_000_000L / RATE
                        pos += k
                        inputDone = pos >= n
                        c.queueInputBuffer(i, 0, k * 2, pts, if (inputDone) MediaCodec.BUFFER_FLAG_END_OF_STREAM else 0)
                        spins = 0
                    }
                }
                val o = c.dequeueOutputBuffer(bi, 10_000)
                when {
                    o == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> format = c.outputFormat
                    o >= 0 -> {
                        val b = c.getOutputBuffer(o)
                        if (b != null && bi.size > 0 && bi.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0) {
                            val d = ByteArray(bi.size); b.position(bi.offset); b.get(d)
                            out += Sample(d, bi.presentationTimeUs, 0)
                        }
                        c.releaseOutputBuffer(o, false)
                        if (bi.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0) break
                    }
                    // nothing came out: 5 s after the last input, or 60 s with the encoder taking no input at all
                    ++spins > (if (inputDone) 500 else 3000) -> break
                }
            }
        } finally { try { c.stop() } catch (_: Exception) {}; c.release() }
        return (format ?: throw IllegalStateException("aac format")) to out
    }
}
