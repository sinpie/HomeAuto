# libhomecodec.so: the app's own codecs for lobby door calls, for tablets without them (ARM ABIs only, see build.gradle.kts):
#   g723/  G.723.1 voice encoder and decoder (FFmpeg 7.1 code, LGPL 2.1: g723/COPYING.LGPLv2.1)
#   h263/  H.263 picture decoder (used when the platform has no H.263 decoder)
#   record.c  the picture/voice link's record cipher (HMAC-SHA256 keystream and tag)
#   jni.c  the Java side: com.homepanel.tab.link.NativeCodecs
# test/ holds PC-only test tools (built by tools/native_codecs_ref.py), not part of this library.
cmake_minimum_required(VERSION 3.22.1)
project(homecodec C)

add_library(homecodec SHARED
    jni.c
    record.c
    h263/h263dec.c
    g723/g723_1.c
    g723/g723_1dec.c
    g723/g723_1enc.c)
target_include_directories(homecodec PRIVATE g723 g723/shim h263)
target_compile_options(homecodec PRIVATE -O2 -Wall)
# FFmpeg's G.723.1 code as it is (unused helpers, unbracketed conditions): only its warnings are quiet
set_source_files_properties(g723/g723_1.c g723/g723_1dec.c g723/g723_1enc.c PROPERTIES
    COMPILE_OPTIONS "-Wno-parentheses;-Wno-unused-variable;-Wno-unused-function")
# 16 KB page alignment (Android 15+ devices)
target_link_options(homecodec PRIVATE "-Wl,-z,max-page-size=16384")
target_link_libraries(homecodec m)
