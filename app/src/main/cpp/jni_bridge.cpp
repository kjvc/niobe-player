#include "niobe_vulkan_engine.h"

#include <jni.h>
#include <android/native_window_jni.h>
#include <android/hardware_buffer_jni.h>
#include <cstdio>

extern "C" {

JNIEXPORT jlong JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeCreate(JNIEnv*, jobject) {
    auto* engine = new niobe::NiobeVulkanEngine();
    return reinterpret_cast<jlong>(engine);
}

JNIEXPORT jboolean JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeInitSurface(
    JNIEnv* env, jobject, jlong handle, jobject surface) {
    auto* engine = reinterpret_cast<niobe::NiobeVulkanEngine*>(handle);
    if (!engine || !surface) return JNI_FALSE;
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (!win) return JNI_FALSE;
    bool ok = engine->initSurface(win);
    ANativeWindow_release(win); // engine acquired its own ref
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeResizeSurface(
    JNIEnv*, jobject, jlong handle, jint width, jint height) {
    auto* engine = reinterpret_cast<niobe::NiobeVulkanEngine*>(handle);
    if (engine) engine->resizeSurface(width, height);
}

JNIEXPORT void JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeDestroySurface(
    JNIEnv*, jobject, jlong handle) {
    auto* engine = reinterpret_cast<niobe::NiobeVulkanEngine*>(handle);
    if (engine) engine->destroySurface();
}

JNIEXPORT jboolean JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeSubmitHardwareBuffer(
    JNIEnv* env, jobject, jlong handle, jobject hwBufferObj, jint videoWidth, jint videoHeight) {
    auto* engine = reinterpret_cast<niobe::NiobeVulkanEngine*>(handle);
    if (!engine || !hwBufferObj) return JNI_FALSE;
    AHardwareBuffer* ahb = AHardwareBuffer_fromHardwareBuffer(env, hwBufferObj);
    if (!ahb) return JNI_FALSE;
    return engine->submitHardwareBufferAndPresent(ahb, videoWidth, videoHeight) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeRePresent(
    JNIEnv*, jobject, jlong handle) {
    auto* engine = reinterpret_cast<niobe::NiobeVulkanEngine*>(handle);
    if (!engine) return JNI_FALSE;
    return engine->rePresentCurrentFrame() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeUpdateTuning(
    JNIEnv*, jobject, jlong handle,
    jfloat casStrength, jfloat vibrance, jfloat saturation,
    jfloat contrast, jfloat blackFloor, jfloat splitX,
    jint rotationDeg, jboolean splitEnabled) {
    auto* engine = reinterpret_cast<niobe::NiobeVulkanEngine*>(handle);
    if (!engine) return;
    niobe::RenderTuning t{};
    t.casStrength = casStrength;
    t.vibrance = vibrance;
    t.saturation = saturation;
    t.contrast = contrast;
    t.blackFloor = blackFloor;
    t.splitX = splitX;
    t.rotationDeg = rotationDeg;
    t.splitEnabled = splitEnabled ? 1 : 0;
    engine->updateTuning(t);
}

JNIEXPORT jstring JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeGetTelemetryJson(
    JNIEnv* env, jobject, jlong handle) {
    auto* engine = reinterpret_cast<niobe::NiobeVulkanEngine*>(handle);
    if (!engine) return env->NewStringUTF("{}");
    auto s = engine->getTelemetry();
    char buf[512];
    std::snprintf(
        buf, sizeof(buf),
        "{\"gpu\":\"%s\",\"vk\":\"%u.%u.%u\",\"extFmt\":\"0x%llx\","
        "\"vw\":%u,\"vh\":%u,\"sw\":%u,\"sh\":%u,"
        "\"frameMs\":%.2f,\"fps\":%.1f,\"frames\":%llu,\"zeroCopy\":%s}",
        s.gpuName.c_str(),
        s.apiVersionMajor, s.apiVersionMinor, s.apiVersionPatch,
        static_cast<unsigned long long>(s.externalFormatId),
        s.videoWidth, s.videoHeight, s.surfaceWidth, s.surfaceHeight,
        s.lastFrameMs, s.presentFps,
        static_cast<unsigned long long>(s.renderedFrames),
        s.zeroCopyActive ? "true" : "false"
    );
    return env->NewStringUTF(buf);
}

JNIEXPORT void JNICALL
Java_com_niobe_player_engine_NativeNiobeEngine_nativeDestroy(
    JNIEnv*, jobject, jlong handle) {
    auto* engine = reinterpret_cast<niobe::NiobeVulkanEngine*>(handle);
    delete engine;
}

} // extern "C"
