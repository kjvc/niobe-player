package com.niobe.player.engine

import android.hardware.HardwareBuffer
import android.view.Surface
import org.json.JSONObject

data class OpticsTuning(
    val casStrength: Float = 0.28f,
    val vibrance: Float = 0.20f,
    val saturation: Float = 1.06f,
    val contrast: Float = 1.04f,
    val blackFloor: Float = -0.01f,
    val splitEnabled: Boolean = false,
    val splitX: Float = 0.50f,
    val rotationDeg: Int = 0
)

data class VulkanTelemetry(
    val gpu: String = "Standby",
    val vulkanApi: String = "1.x",
    val extFmtHex: String = "0x0",
    val videoWidth: Int = 0,
    val videoHeight: Int = 0,
    val surfaceWidth: Int = 0,
    val surfaceHeight: Int = 0,
    val frameMs: Float = 0f,
    val presentFps: Float = 0f,
    val renderedFrames: Long = 0L,
    val zeroCopyActive: Boolean = false
)

class NativeNiobeEngine {
    companion object {
        init {
            System.loadLibrary("niobe_engine")
        }
    }

    private var handle: Long = nativeCreate()

    fun initSurface(surface: Surface): Boolean =
        if (handle != 0L) nativeInitSurface(handle, surface) else false

    fun resizeSurface(width: Int, height: Int) {
        if (handle != 0L) nativeResizeSurface(handle, width, height)
    }

    fun destroySurface() {
        if (handle != 0L) nativeDestroySurface(handle)
    }

    fun submitHardwareBuffer(buffer: HardwareBuffer, videoWidth: Int, videoHeight: Int): Boolean =
        if (handle != 0L) nativeSubmitHardwareBuffer(handle, buffer, videoWidth, videoHeight) else false

    fun rePresent(): Boolean =
        if (handle != 0L) nativeRePresent(handle) else false

    fun applyTuning(t: OpticsTuning) {
        if (handle != 0L) {
            nativeUpdateTuning(
                handle,
                t.casStrength, t.vibrance, t.saturation,
                t.contrast, t.blackFloor, t.splitX,
                t.rotationDeg, t.splitEnabled
            )
        }
    }

    fun readTelemetry(): VulkanTelemetry {
        if (handle == 0L) return VulkanTelemetry()
        return try {
            val j = JSONObject(nativeGetTelemetryJson(handle))
            VulkanTelemetry(
                gpu = j.optString("gpu", "Unknown"),
                vulkanApi = j.optString("vk", "1.1"),
                extFmtHex = j.optString("extFmt", "0x0"),
                videoWidth = j.optInt("vw", 0),
                videoHeight = j.optInt("vh", 0),
                surfaceWidth = j.optInt("sw", 0),
                surfaceHeight = j.optInt("sh", 0),
                frameMs = j.optDouble("frameMs", 0.0).toFloat(),
                presentFps = j.optDouble("fps", 0.0).toFloat(),
                renderedFrames = j.optLong("frames", 0L),
                zeroCopyActive = j.optBoolean("zeroCopy", false)
            )
        } catch (_: Exception) {
            VulkanTelemetry()
        }
    }

    fun release() {
        if (handle != 0L) {
            nativeDestroy(handle)
            handle = 0L
        }
    }

    private external fun nativeCreate(): Long
    private external fun nativeInitSurface(handle: Long, surface: Surface): Boolean
    private external fun nativeResizeSurface(handle: Long, width: Int, height: Int)
    private external fun nativeDestroySurface(handle: Long)
    private external fun nativeSubmitHardwareBuffer(
        handle: Long, hwBuffer: HardwareBuffer, videoWidth: Int, videoHeight: Int
    ): Boolean
    private external fun nativeRePresent(handle: Long): Boolean
    private external fun nativeUpdateTuning(
        handle: Long,
        casStrength: Float, vibrance: Float, saturation: Float,
        contrast: Float, blackFloor: Float, splitX: Float,
        rotationDeg: Int, splitEnabled: Boolean
    )
    private external fun nativeGetTelemetryJson(handle: Long): String
    private external fun nativeDestroy(handle: Long)
}
