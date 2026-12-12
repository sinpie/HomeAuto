/* HomePanel: JNI side of com.homepanel.tab.link.NativeCodecs (G.723.1 voice, H.263 pictures, record cipher).
 * Each handle is used by one thread at a time (the Kotlin wrappers make sure of it). Array lengths are checked here so
 * a wrong call from Kotlin cannot write outside an array. */
#include <jni.h>
#include <stdlib.h>
#include "g723_api.h"
#include "h263dec.h"
#include "record.h"

#define FN(name) Java_com_homepanel_tab_link_NativeCodecs_##name

JNIEXPORT jlong JNICALL FN(g723New)(JNIEnv *env, jclass cls, jboolean encoder, jboolean postfilter)
{
    G723_1_Context *s = malloc(sizeof(*s));
    if (!s) return 0;
    if (encoder) hp_g723_encode_init(s); else hp_g723_decode_init(s, postfilter ? 1 : 0);
    return (jlong)(intptr_t)s;
}

JNIEXPORT void JNICALL FN(g723Free)(JNIEnv *env, jclass cls, jlong h) { free((void *)(intptr_t)h); }

/* One frame from in[off..off+len) into out (240 samples). Returns the bytes used, 0: too short / bad arguments. */
JNIEXPORT jint JNICALL FN(g723Decode)(JNIEnv *env, jclass cls, jlong h, jbyteArray in, jint off, jint len, jshortArray out)
{
    if (!h || off < 0 || len <= 0 || len > (*env)->GetArrayLength(env, in) - off ||
        (*env)->GetArrayLength(env, out) < HP_G723_SAMPLES) return 0;
    uint8_t buf[HP_G723_FRAME_BYTES];
    int n = len < HP_G723_FRAME_BYTES ? len : HP_G723_FRAME_BYTES;
    (*env)->GetByteArrayRegion(env, in, off, n, (jbyte *)buf);
    int16_t pcm[HP_G723_SAMPLES];
    int used = hp_g723_decode((G723_1_Context *)(intptr_t)h, buf, n, pcm);
    if (used > 0) (*env)->SetShortArrayRegion(env, out, 0, HP_G723_SAMPLES, pcm);
    return used;
}

/* 240 samples -> one 24-byte frame in out. Returns 24, 0: bad arguments. */
JNIEXPORT jint JNICALL FN(g723Encode)(JNIEnv *env, jclass cls, jlong h, jshortArray in, jbyteArray out)
{
    if (!h || (*env)->GetArrayLength(env, in) < HP_G723_SAMPLES || (*env)->GetArrayLength(env, out) < HP_G723_FRAME_BYTES) return 0;
    int16_t pcm[HP_G723_SAMPLES];
    uint8_t buf[HP_G723_FRAME_BYTES];
    (*env)->GetShortArrayRegion(env, in, 0, HP_G723_SAMPLES, pcm);
    int n = hp_g723_encode((G723_1_Context *)(intptr_t)h, pcm, buf);
    (*env)->SetByteArrayRegion(env, out, 0, n, (const jbyte *)buf);
    return n;
}

JNIEXPORT jlong JNICALL FN(h263New)(JNIEnv *env, jclass cls) { return (jlong)(intptr_t)hp_h263_new(); }
JNIEXPORT void JNICALL FN(h263Free)(JNIEnv *env, jclass cls, jlong h) { hp_h263_free((HpH263 *)(intptr_t)h); }

/* One picture (in[0..len)). Returns an HP_H263_* code. */
JNIEXPORT jint JNICALL FN(h263Decode)(JNIEnv *env, jclass cls, jlong h, jbyteArray in, jint len)
{
    if (!h || len <= 0 || len > (*env)->GetArrayLength(env, in)) return HP_H263_NOT_PICTURE;
    jbyte *b = (*env)->GetPrimitiveArrayCritical(env, in, NULL);
    if (!b) return HP_H263_NOT_PICTURE;
    int rc = hp_h263_decode((HpH263 *)(intptr_t)h, (const uint8_t *)b, len);
    (*env)->ReleasePrimitiveArrayCritical(env, in, b, JNI_ABORT);
    return rc;
}

/* Size of the last picture as (w << 16) | h, 0: none yet. */
JNIEXPORT jint JNICALL FN(h263Size)(JNIEnv *env, jclass cls, jlong h)
{
    int w = 0, ht = 0;
    if (h) hp_h263_size((HpH263 *)(intptr_t)h, &w, &ht);
    return (w << 16) | ht;
}

/* The last picture as ARGB pixels into out (at least w * h). Returns 1, 0: no picture or out too small. */
JNIEXPORT jint JNICALL FN(h263Argb)(JNIEnv *env, jclass cls, jlong h, jintArray out)
{
    int w = 0, ht = 0;
    if (!h) return 0;
    hp_h263_size((HpH263 *)(intptr_t)h, &w, &ht);
    if (w == 0 || (*env)->GetArrayLength(env, out) < w * ht) return 0;
    jint *p = (*env)->GetPrimitiveArrayCritical(env, out, NULL);
    if (!p) return 0;
    hp_h263_argb((HpH263 *)(intptr_t)h, (uint32_t *)p);
    (*env)->ReleasePrimitiveArrayCritical(env, out, p, 0);
    return 1;
}

/* A record key's HMAC states into st (16 words). Returns 1, 0: bad arguments. */
JNIEXPORT jint JNICALL FN(recKey)(JNIEnv *env, jclass cls, jbyteArray key, jintArray st)
{
    jint n = (*env)->GetArrayLength(env, key);
    if (n <= 0 || n > 64 || (*env)->GetArrayLength(env, st) < 16) return 0;
    uint8_t k[64];
    uint32_t s[16];
    (*env)->GetByteArrayRegion(env, key, 0, n, (jbyte *)k);
    hp_rec_key(k, n, s);
    (*env)->SetIntArrayRegion(env, st, 0, 16, (const jint *)s);
    return 1;
}

/* dst[dstOff..+n) = src[srcOff..+n) xor the record's keystream (two different arrays). Returns 1, 0: bad arguments. */
JNIEXPORT jint JNICALL FN(recXor)(JNIEnv *env, jclass cls, jintArray st, jint prefix, jint seq, jbyteArray src, jint srcOff, jbyteArray dst, jint dstOff, jint n)
{
    if (n < 0 || srcOff < 0 || dstOff < 0 || n > (*env)->GetArrayLength(env, src) - srcOff ||
        n > (*env)->GetArrayLength(env, dst) - dstOff || (*env)->GetArrayLength(env, st) < 16) return 0;
    uint32_t s[16];
    (*env)->GetIntArrayRegion(env, st, 0, 16, (jint *)s);
    jbyte *a = (*env)->GetPrimitiveArrayCritical(env, src, NULL);
    if (!a) return 0;
    jbyte *b = (*env)->GetPrimitiveArrayCritical(env, dst, NULL);
    if (b) {
        hp_rec_xor(s, (uint8_t)prefix, (uint32_t)seq, (const uint8_t *)a + srcOff, (uint8_t *)b + dstOff, n);
        (*env)->ReleasePrimitiveArrayCritical(env, dst, b, 0);
    }
    (*env)->ReleasePrimitiveArrayCritical(env, src, a, JNI_ABORT);
    return b ? 1 : 0;
}

/* HMAC(key, label(4) seq(4 BE) data[off..off+n)) into out (32 bytes). Returns 1, 0: bad arguments. */
JNIEXPORT jint JNICALL FN(recTag)(JNIEnv *env, jclass cls, jintArray st, jint label, jint seq, jbyteArray data, jint off, jint n, jbyteArray out)
{
    if (n < 0 || off < 0 || n > (*env)->GetArrayLength(env, data) - off || (*env)->GetArrayLength(env, out) < 32 ||
        (*env)->GetArrayLength(env, st) < 16) return 0;
    uint32_t s[16];
    uint8_t l[4] = {(uint8_t)(label >> 24), (uint8_t)(label >> 16), (uint8_t)(label >> 8), (uint8_t)label}, t[32];
    (*env)->GetIntArrayRegion(env, st, 0, 16, (jint *)s);
    jbyte *d = (*env)->GetPrimitiveArrayCritical(env, data, NULL);
    if (!d) return 0;
    hp_rec_tag(s, l, (uint32_t)seq, (const uint8_t *)d + off, n, t);
    (*env)->ReleasePrimitiveArrayCritical(env, data, d, JNI_ABORT);
    (*env)->SetByteArrayRegion(env, out, 0, 32, (const jbyte *)t);
    return 1;
}
