package com.homepanel.tab.link

import android.util.Log

// The app's own codecs for lobby door calls (libhomecodec.so, src/main/cpp; ARM tablets only), for tablets that have
// none of their own: Android has no G.723.1 at all, and an H.263 decoder only on some devices.
//   G.723.1 (FFmpeg 7.1 code, LGPL 2.1): 8 kHz mono, 240 samples (30 ms) per frame; the encoder makes 6.3 kbit/s frames
//   (24 bytes), the decoder takes 6.3k, 5.3k (20 bytes), silence (4) and untransmitted (1) frames.
//   H.263: baseline pictures (I and P) and unrestricted vectors (Annex D); other options -> UNSUPPORTED.
// Each wrapper is used by one thread only and closed by that thread.
object NativeCodecs {
    const val G723_SAMPLES = 240
    const val G723_FRAME_BYTES = 24
    const val H263_OK = 0
    const val H263_NOT_PICTURE = -1
    const val H263_UNSUPPORTED = -2
    const val H263_NO_REFERENCE = -3
    const val H263_DAMAGED = -4

    /** False where the library cannot load (unit tests on the PC, a tablet that is not ARM). */
    val loaded: Boolean = try { System.loadLibrary("homecodec"); true } catch (e: Throwable) { Log.w(VideoLink.TAG, "codecs: $e"); false }

    @JvmStatic external fun g723New(encoder: Boolean, postfilter: Boolean): Long
    @JvmStatic external fun g723Free(h: Long)
    @JvmStatic external fun g723Decode(h: Long, input: ByteArray, off: Int, len: Int, out: ShortArray): Int
    @JvmStatic external fun g723Encode(h: Long, pcm: ShortArray, out: ByteArray): Int
    @JvmStatic external fun h263New(): Long
    @JvmStatic external fun h263Free(h: Long)
    @JvmStatic external fun h263Decode(h: Long, input: ByteArray, len: Int): Int
    @JvmStatic external fun h263Size(h: Long): Int
    @JvmStatic external fun h263Argb(h: Long, out: IntArray): Int
    // the link's record cipher (record.c, used by VideoLink.RecordCipher): 1 = done, 0 = bad arguments
    @JvmStatic external fun recKey(key: ByteArray, state: IntArray): Int
    @JvmStatic external fun recXor(state: IntArray, prefix: Int, seq: Int, src: ByteArray, srcOff: Int, dst: ByteArray, dstOff: Int, n: Int): Int
    @JvmStatic external fun recTag(state: IntArray, label: Int, seq: Int, data: ByteArray, off: Int, n: Int, out: ByteArray): Int

    /** Size in bytes of the G.723.1 frame that starts with this byte (from its 2 low bits). */
    fun g723FrameBytes(first: Byte) = when (first.toInt() and 3) { 0 -> 24; 1 -> 20; 2 -> 4; else -> 1 }
}

/** G.723.1 decoder (postfilter on, as FFmpeg and the ITU reference decoder use it). */
class G723Decoder : AutoCloseable {
    private var h = NativeCodecs.g723New(false, true).also { if (it == 0L) throw OutOfMemoryError("g723") }
    val pcm = ShortArray(NativeCodecs.G723_SAMPLES)
    /** One frame from input[off until off + len] into [pcm]. Returns the bytes used, 0: too short. */
    fun decode(input: ByteArray, off: Int, len: Int): Int = if (h == 0L) 0 else NativeCodecs.g723Decode(h, input, off, len, pcm)
    override fun close() { if (h != 0L) { NativeCodecs.g723Free(h); h = 0 } }
}

/** G.723.1 encoder, 6.3 kbit/s. */
class G723Encoder : AutoCloseable {
    private var h = NativeCodecs.g723New(true, false).also { if (it == 0L) throw OutOfMemoryError("g723") }
    /** 240 samples -> one 24-byte frame in out. Returns 24. */
    fun encode(pcm: ShortArray, out: ByteArray): Int = if (h == 0L) 0 else NativeCodecs.g723Encode(h, pcm, out)
    override fun close() { if (h != 0L) { NativeCodecs.g723Free(h); h = 0 } }
}

/** The app's H.263 picture decoder. */
class AppH263 : AutoCloseable {
    private var h = NativeCodecs.h263New().also { if (it == 0L) throw OutOfMemoryError("h263") }
    /** One picture (start code first). Returns NativeCodecs.H263_*: OK and DAMAGED leave a picture to read. */
    fun decode(pic: ByteArray, len: Int = pic.size): Int = if (h == 0L) NativeCodecs.H263_NOT_PICTURE else NativeCodecs.h263Decode(h, pic, len)
    /** Width and height of the last picture, null: none yet. */
    fun size(): Pair<Int, Int>? { val s = if (h == 0L) 0 else NativeCodecs.h263Size(h); return if (s == 0) null else (s ushr 16) to (s and 0xFFFF) }
    /** The last picture as ARGB pixels into out (at least w * h). */
    fun argb(out: IntArray): Boolean = h != 0L && NativeCodecs.h263Argb(h, out) == 1
    override fun close() { if (h != 0L) { NativeCodecs.h263Free(h); h = 0 } }
}
