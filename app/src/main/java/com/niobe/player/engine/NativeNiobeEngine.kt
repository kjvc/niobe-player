package com.niobe.player.engine

import android.hardware.HardwareBuffer
import android.view.Surface
import org.json.JSONObject

enum class TargetFpsMode(val fps: Int, val label: String, val displayHz: Int) {
    SOURCE(0, "SRC", 120),
    FPS_60(60, "60 FPS", 60),
    FPS_80(80, "80 FPS", 80),
    FPS_120(120, "120 FPS", 120)
}

enum class SharpnessEngineMode(val id: Int, val label: String) {
    OFF(0, "Raw Off"),
    RETAIN(1, "Retain Sharp"),
    ENHANCE(2, "Add Sharp")
}

enum class VideoScaleMode(val id: Int, val label: String) {
    FIT(0, "Fit"),
    FILL(1, "Fill"),
    STRETCH(2, "Stretch");

    fun next(): VideoScaleMode {
        val all = entries
        return all[(ordinal + 1) % all.size]
    }
}

data class OpticsTuning(
    val targetFps: TargetFpsMode = TargetFpsMode.FPS_120,
    val sharpMode: SharpnessEngineMode = SharpnessEngineMode.RETAIN,
    val casStrength: Float = 0.28f,
    val vibrance: Float = 0.20f,
    val saturation: Float = 1.06f,
    val contrast: Float = 1.04f,
    val blackFloor: Float = -0.01f,
    val splitEnabled: Boolean = false,
    val splitX: Float = 0.50f,
    val rotationDeg: Int = 0,
    val scaleMode: VideoScaleMode = VideoScaleMode.FIT,
    val zoom: Float = 1.0f,
    val audioOffsetMs: Int = 0
)

data class VulkanTelemetry(
    val gpu: String = "Standby",
    val vulkanApi: String = "1.x",
    val extFmtHex: String = "0x0",
    val videoWidth: Int = 0,
    val videoHeight: Int = 0,
    val surfaceWidth: Int = 0,
    val surfaceHeight: Int = 0,
    val activeTargetFps: Int = 120,
    val frameMs: Float = 0f,
    val flowMs: Float = 0f,
    val presentFps: Float = 0f,
    val renderedFrames: Long = 0L,
    val sceneCutScore: Float = 0f,
    val sceneCutCount: Long = 0L,
    val zeroCopyActive: Boolean = false,
    val flowValid: Boolean = false
)

class NativeNiobeEngine {
    companion object { init { System.loadLibrary("niobe_engine") } }
    private var handle: Long = nativeCreate()
    fun initSurface(surface: Surface): Boolean = if (handle != 0L) nativeInitSurface(handle, surface) else false
    fun resizeSurface(width: Int, height: Int) { if (handle != 0L) nativeResizeSurface(handle, width, height) }
    fun destroySurface() { if (handle != 0L) nativeDestroySurface(handle) }
    fun pushDecodedFrame(buffer: HardwareBuffer, videoWidth: Int, videoHeight: Int): Boolean =
        if (handle != 0L) nativePushDecodedFrame(handle, buffer, videoWidth, videoHeight) else false
    fun renderInterpolatedStep(timestep: Float): Boolean =
        if (handle != 0L) nativeRenderInterpolatedStep(handle, timestep.coerceIn(0f, 1f)) else false
    fun rePresent(): Boolean = if (handle != 0L) nativeRePresent(handle) else false
    fun applyTuning(t: OpticsTuning) {
        if (handle != 0L) {
            nativeUpdateTuning(
                handle, t.targetFps.fps, t.sharpMode.id, t.casStrength, t.vibrance,
                t.saturation, t.contrast, t.blackFloor, t.splitX, t.rotationDeg, t.splitEnabled,
                t.scaleMode.id, t.zoom
            )
        }
    }
    fun readTelemetry(): VulkanTelemetry {
        if (handle == 0L) return VulkanTelemetry()
        return try {
            val j = JSONObject(nativeGetTelemetryJson(handle))
            VulkanTelemetry(
                gpu = j.optString("gpu", "Unknown"), vulkanApi = j.optString("vk", "1.1"),
                extFmtHex = j.optString("extFmt", "0x0"), videoWidth = j.optInt("vw", 0),
                videoHeight = j.optInt("vh", 0), surfaceWidth = j.optInt("sw", 0),
                surfaceHeight = j.optInt("sh", 0), activeTargetFps = j.optInt("targetFps", 120),
                frameMs = j.optDouble("frameMs", 0.0).toFloat(), flowMs = j.optDouble("flowMs", 0.0).toFloat(),
                presentFps = j.optDouble("fps", 0.0).toFloat(), renderedFrames = j.optLong("frames", 0L),
                sceneCutScore = j.optDouble("cutScore", 0.0).toFloat(), sceneCutCount = j.optLong("cuts", 0L),
                zeroCopyActive = j.optBoolean("zeroCopy", false), flowValid = j.optBoolean("flowValid", false)
            )
        } catch (_: Exception) { VulkanTelemetry() }
    }
    fun release() { if (handle != 0L) { nativeDestroy(handle); handle = 0L } }
    private external fun nativeCreate(): Long
    private external fun nativeInitSurface(handle: Long, surface: Surface): Boolean
    private external fun nativeResizeSurface(handle: Long, width: Int, height: Int)
    private external fun nativeDestroySurface(handle: Long)
    private external fun nativePushDecodedFrame(handle: Long, hwBuffer: HardwareBuffer, videoWidth: Int, videoHeight: Int): Boolean
    private external fun nativeRenderInterpolatedStep(handle: Long, timestep: Float): Boolean
    private external fun nativeRePresent(handle: Long): Boolean
    private external fun nativeUpdateTuning(
        handle: Long, targetFps: Int, sharpMode: Int,
        casStrength: Float, vibrance: Float, saturation: Float, contrast: Float, blackFloor: Float,
        splitX: Float, rotationDeg: Int, splitEnabled: Boolean,
        scaleMode: Int, zoom: Float
    )
    private external fun nativeGetTelemetryJson(handle: Long): String
    private external fun nativeDestroy(handle: Long)
}
