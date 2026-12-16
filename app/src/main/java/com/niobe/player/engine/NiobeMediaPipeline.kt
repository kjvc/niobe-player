package com.niobe.player.engine

import android.content.Context
import android.graphics.ImageFormat
import android.hardware.HardwareBuffer
import android.media.*
import android.net.Uri
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.min

data class PlaybackMeta(
    val title: String = "No Clip Loaded",
    val width: Int = 0,
    val height: Int = 0,
    val sourceFps: Float = 0f,
    val rotationDeg: Int = 0,
    val durationUs: Long = 0L,
    val codecMime: String = "",
    val hasAudio: Boolean = false
)

class NiobeMediaPipeline(
    private val context: Context,
    private val vulkanEngine: NativeNiobeEngine,
    private val onMetaReady: (PlaybackMeta) -> Unit,
    private val onPositionUs: (Long) -> Unit,
    private val onPlaybackStateChanged: (Boolean) -> Unit
) {
    companion object {
        private const val TAG = "NiobePipeline"
        private const val RING_SLOTS = 2
    }

    private val running = AtomicBoolean(false)
    private val paused = AtomicBoolean(false)
    private val pendingVideoSeekUs = AtomicLong(-1L)
    private val pendingAudioSeekUs = AtomicLong(-1L)
    private val targetFpsAtomic = AtomicInteger(120)
    // User fine-tune offset in microseconds (+ advances video, - delays video for BT headphones)
    private val userAudioOffsetUs = AtomicLong(0L)

    // Startup & seek barrier so audio never runs ahead while Vulkan/decoder initializes or seeks
    private val audioReleaseGate = AtomicBoolean(false)

    // Monotonic 1.00x real-time master clock steered by hardware-compensated AudioTrack
    private val clockLock = Any()
    private var clockInitialized = false
    private var clockBasePtsUs = 0L
    private var clockBaseWallUs = 0L
    private var pausedAtPtsUs = 0L

    // Live hardware/Bluetooth latency-compensated audio playhead
    private val audioClockValid = AtomicBoolean(false)
    private val audioPlayedPtsUs = AtomicLong(0L)
    private val audioPlayedWallUs = AtomicLong(0L)

    private var videoThread: Thread? = null
    private var audioThread: Thread? = null

    fun setTargetFps(fps: Int) {
        targetFpsAtomic.set(fps)
    }

    fun setAudioOffsetMs(offsetMs: Int) {
        userAudioOffsetUs.set(offsetMs.toLong() * 1_000L)
    }

    fun start(uri: Uri, displayName: String) {
        stop()
        running.set(true)
        paused.set(false)
        pendingVideoSeekUs.set(-1L)
        pendingAudioSeekUs.set(-1L)
        audioReleaseGate.set(false)
        audioClockValid.set(false)
        synchronized(clockLock) {
            clockInitialized = false
            clockBasePtsUs = 0L
            clockBaseWallUs = nowUs()
            pausedAtPtsUs = 0L
        }
        onPlaybackStateChanged(true)
        videoThread = Thread({ runVideoLoop(uri, displayName) }, "Niobe-Video-FlowPacer").apply {
            priority = Thread.MAX_PRIORITY
            start()
        }
    }

    fun togglePause(): Boolean {
        val willPause = !paused.get()
        synchronized(clockLock) {
            if (willPause) {
                pausedAtPtsUs = currentMasterPtsUsLocked()
            } else {
                clockBasePtsUs = pausedAtPtsUs
                clockBaseWallUs = nowUs()
            }
        }
        paused.set(willPause)
        onPlaybackStateChanged(!willPause)
        return !willPause
    }

    fun seekToUs(targetUs: Long) {
        val clamped = max(0L, targetUs)
        audioReleaseGate.set(false)
        audioClockValid.set(false)
        synchronized(clockLock) {
            clockBasePtsUs = clamped
            clockBaseWallUs = nowUs()
            pausedAtPtsUs = clamped
            clockInitialized = true
        }
        pendingVideoSeekUs.set(clamped)
        // Audio waits until video lands on its exact post-seek PTS and releases audioReleaseGate
        pendingAudioSeekUs.set(clamped)
    }

    fun stop() {
        running.set(false)
        paused.set(false)
        audioReleaseGate.set(true)
        videoThread?.join(1500)
        audioThread?.join(1000)
        videoThread = null
        audioThread = null
        onPlaybackStateChanged(false)
    }

    private fun nowUs(): Long = System.nanoTime() / 1000L

    private fun anchorMasterClock(ptsUs: Long) {
        synchronized(clockLock) {
            clockBasePtsUs = ptsUs
            clockBaseWallUs = nowUs()
            pausedAtPtsUs = ptsUs
            clockInitialized = true
        }
    }

    private fun currentMasterPtsUsLocked(): Long {
        if (!clockInitialized) return 0L
        if (paused.get()) return pausedAtPtsUs
        val wallPts = clockBasePtsUs + max(0L, nowUs() - clockBaseWallUs)
        if (audioClockValid.get()) {
            val aWall = audioPlayedWallUs.get()
            val ageUs = nowUs() - aWall
            if (ageUs in 0L..500_000L) {
                // True audio playhead (already compensated for HAL/Bluetooth output latency) + user fine-tune
                val estAudioPts = audioPlayedPtsUs.get() + ageUs + userAudioOffsetUs.get()
                val drift = estAudioPts - wallPts
                when {
                    abs(drift) > 150_000L -> {
                        // Large desync: snap immediately so A/V never stays permanently drifted
                        clockBasePtsUs += drift
                        return wallPts + drift
                    }
                    abs(drift) > 10_000L -> {
                        // Small drift: smooth PLL steering with zero visible stutter
                        val nudge = drift / 8L
                        clockBasePtsUs += nudge
                        return wallPts + nudge
                    }
                }
            }
        }
        return wallPts
    }

    private fun currentMasterPtsUs(): Long = synchronized(clockLock) { currentMasterPtsUsLocked() }

    private fun sleepUntilPts(targetPtsUs: Long): Boolean {
        while (running.get() && !paused.get() && pendingVideoSeekUs.get() < 0L) {
            val waitUs = targetPtsUs - currentMasterPtsUs()
            if (waitUs <= 800L) return true
            if (waitUs > 1_500_000L) {
                // Guard against broken container timestamps only if audio isn't actively holding us
                if (!audioClockValid.get()) {
                    anchorMasterClock(targetPtsUs)
                    return true
                }
            }
            val sliceUs = min(waitUs - 500L, 8_000L)
            if (sliceUs > 200L) {
                try {
                    Thread.sleep(sliceUs / 1000L, ((sliceUs % 1000L) * 1000L).toInt())
                } catch (_: InterruptedException) {
                    return false
                }
            }
        }
        return false
    }

    private fun runVideoLoop(uri: Uri, displayName: String) {
        val extractor = MediaExtractor()
        var decoder: MediaCodec? = null
        var imageReader: ImageReader? = null
        val readerThread = HandlerThread("Niobe-ImageReader").apply { start() }
        val retainedImages = arrayOfNulls<Image>(RING_SLOTS)
        var ringCursor = 0
        try {
            extractor.setDataSource(context, uri, null)
            var videoTrack = -1
            var audioTrack = -1
            for (i in 0 until extractor.trackCount) {
                val mime = extractor.getTrackFormat(i).getString(MediaFormat.KEY_MIME) ?: continue
                if (mime.startsWith("video/") && videoTrack < 0) videoTrack = i
                if (mime.startsWith("audio/") && audioTrack < 0) audioTrack = i
            }
            if (videoTrack < 0) return

            val vFmt = extractor.getTrackFormat(videoTrack)
            val mime = vFmt.getString(MediaFormat.KEY_MIME)!!
            val width = vFmt.getInteger(MediaFormat.KEY_WIDTH)
            val height = vFmt.getInteger(MediaFormat.KEY_HEIGHT)
            val durationUs = if (vFmt.containsKey(MediaFormat.KEY_DURATION)) vFmt.getLong(MediaFormat.KEY_DURATION) else 0L
            val rotation = if (vFmt.containsKey(MediaFormat.KEY_ROTATION)) vFmt.getInteger(MediaFormat.KEY_ROTATION) else 0
            val srcFps = if (vFmt.containsKey(MediaFormat.KEY_FRAME_RATE)) {
                try { vFmt.getFloat(MediaFormat.KEY_FRAME_RATE) } catch (_: Exception) { vFmt.getInteger(MediaFormat.KEY_FRAME_RATE).toFloat() }
            } else 30f

            onMetaReady(PlaybackMeta(displayName, width, height, srcFps, rotation, durationUs, mime.removePrefix("video/").uppercase(), audioTrack >= 0))
            if (audioTrack >= 0) {
                audioThread = Thread({ runAudioLoop(uri, audioTrack) }, "Niobe-Audio-Clock").apply { start() }
            }

            imageReader = ImageReader.newInstance(width, height, ImageFormat.PRIVATE, 6, HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE)
            val pendingImageLock = Object()
            var latestImage: Image? = null
            imageReader.setOnImageAvailableListener({ reader ->
                val img = try { reader.acquireNextImage() } catch (_: Exception) { null } ?: return@setOnImageAvailableListener
                synchronized(pendingImageLock) {
                    latestImage?.close()
                    latestImage = img
                    pendingImageLock.notifyAll()
                }
            }, Handler(readerThread.looper))

            extractor.selectTrack(videoTrack)
            decoder = MediaCodec.createDecoderByType(mime)
            decoder.configure(vFmt, imageReader.surface, null, 0)
            decoder.start()

            val bufInfo = MediaCodec.BufferInfo()
            var inputEos = false
            var prevPtsUs = -1L
            var currPtsUs = -1L
            var hasFrame = false
            var hasPair = false
            var nextSynthPtsUs = -1L
            var seekSkipUntilUs = -1L

            while (running.get()) {
                if (paused.get()) {
                    vulkanEngine.rePresent()
                    Thread.sleep(16)
                    continue
                }

                val seekTarget = pendingVideoSeekUs.getAndSet(-1L)
                if (seekTarget >= 0L) {
                    audioReleaseGate.set(false)
                    extractor.seekTo(seekTarget, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                    decoder.flush()
                    synchronized(pendingImageLock) { latestImage?.close(); latestImage = null }
                    inputEos = false
                    prevPtsUs = -1L
                    currPtsUs = -1L
                    hasFrame = false
                    hasPair = false
                    nextSynthPtsUs = -1L
                    seekSkipUntilUs = max(0L, seekTarget - 40_000L)
                }

                if (!inputEos) {
                    val inIdx = decoder.dequeueInputBuffer(1_500)
                    if (inIdx >= 0) {
                        val inBuf = decoder.getInputBuffer(inIdx)!!
                        val sampleSize = extractor.readSampleData(inBuf, 0)
                        if (sampleSize < 0) {
                            decoder.queueInputBuffer(inIdx, 0, 0, 0L, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                            inputEos = true
                        } else {
                            decoder.queueInputBuffer(inIdx, 0, sampleSize, extractor.sampleTime, 0)
                            extractor.advance()
                        }
                    }
                }

                val outIdx = decoder.dequeueOutputBuffer(bufInfo, if (!hasFrame) 10_000 else 2_000)
                if (outIdx < 0) continue

                if ((bufInfo.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                    decoder.releaseOutputBuffer(outIdx, false)
                    audioReleaseGate.set(false)
                    audioClockValid.set(false)
                    extractor.seekTo(0, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                    decoder.flush()
                    synchronized(pendingImageLock) { latestImage?.close(); latestImage = null }
                    inputEos = false
                    prevPtsUs = -1L
                    currPtsUs = -1L
                    hasFrame = false
                    hasPair = false
                    nextSynthPtsUs = -1L
                    seekSkipUntilUs = -1L
                    anchorMasterClock(0L)
                    pendingAudioSeekUs.set(0L)
                    continue
                }

                val ptsUs = bufInfo.presentationTimeUs

                // Fast-skip pre-target frames after SEEK_TO_PREVIOUS_SYNC so video lands on exact seekTarget
                if (seekSkipUntilUs >= 0L && ptsUs < seekSkipUntilUs) {
                    decoder.releaseOutputBuffer(outIdx, false)
                    continue
                }
                val justLandedAfterSeek = (seekSkipUntilUs >= 0L)
                seekSkipUntilUs = -1L

                // Late-frame catch-up: if video fell > 90ms behind audio, drop frame without running Vulkan flow
                if (hasFrame && audioClockValid.get() && ptsUs < currentMasterPtsUs() - 90_000L) {
                    decoder.releaseOutputBuffer(outIdx, false)
                    prevPtsUs = ptsUs
                    currPtsUs = ptsUs
                    nextSynthPtsUs = ptsUs
                    hasPair = false
                    continue
                }

                val isFirstFrame = !hasFrame
                if (isFirstFrame) {
                    prevPtsUs = ptsUs
                    currPtsUs = ptsUs
                    nextSynthPtsUs = ptsUs
                    hasFrame = true
                    hasPair = false
                } else {
                    prevPtsUs = currPtsUs
                    currPtsUs = ptsUs
                    hasPair = (currPtsUs > prevPtsUs)
                }

                decoder.releaseOutputBuffer(outIdx, true)
                var img: Image? = null
                synchronized(pendingImageLock) {
                    if (latestImage == null) pendingImageLock.wait(25)
                    img = latestImage
                    latestImage = null
                }

                if (img != null) {
                    val hwBuf = img!!.hardwareBuffer
                    if (hwBuf != null) {
                        // Note: on the very first frame, this compiles Vulkan pipelines BEFORE audio is released!
                        vulkanEngine.pushDecodedFrame(hwBuf, width, height)
                        hwBuf.close()
                        retainedImages[ringCursor]?.close()
                        retainedImages[ringCursor] = img
                        ringCursor = (ringCursor + 1) % RING_SLOTS
                    } else {
                        img!!.close()
                        continue
                    }
                } else {
                    continue
                }

                if (isFirstFrame) {
                    // Present first frame, anchor clock, and release audio at the EXACT same instant & PTS
                    vulkanEngine.renderInterpolatedStep(1.0f)
                    onPositionUs(currPtsUs)
                    anchorMasterClock(currPtsUs)
                    if (justLandedAfterSeek) {
                        pendingAudioSeekUs.set(currPtsUs)
                    }
                    audioReleaseGate.set(true)
                    nextSynthPtsUs = currPtsUs
                    continue
                }

                val modeFps = targetFpsAtomic.get()
                if (!hasPair || modeFps <= 0) {
                    if (sleepUntilPts(currPtsUs)) {
                        vulkanEngine.renderInterpolatedStep(1.0f)
                        onPositionUs(currPtsUs)
                    }
                    nextSynthPtsUs = currPtsUs
                } else {
                    val spanUs = (currPtsUs - prevPtsUs).coerceAtLeast(1L)
                    var stepUs = (1_000_000L / modeFps).coerceAtLeast(4_000L)

                    if (nextSynthPtsUs < prevPtsUs || nextSynthPtsUs > currPtsUs + stepUs * 2L) {
                        nextSynthPtsUs = prevPtsUs + stepUs
                    } else if (nextSynthPtsUs <= prevPtsUs) {
                        nextSynthPtsUs = prevPtsUs + stepUs
                    }

                    if (nextSynthPtsUs > currPtsUs) {
                        if (sleepUntilPts(currPtsUs)) {
                            vulkanEngine.renderInterpolatedStep(1.0f)
                            onPositionUs(currPtsUs)
                        }
                        continue
                    }

                    while (nextSynthPtsUs <= currPtsUs && running.get() && !paused.get() && pendingVideoSeekUs.get() < 0L) {
                        val liveFps = targetFpsAtomic.get()
                        if (liveFps <= 0) {
                            if (sleepUntilPts(currPtsUs)) {
                                vulkanEngine.renderInterpolatedStep(1.0f)
                                onPositionUs(currPtsUs)
                            }
                            nextSynthPtsUs = currPtsUs
                            break
                        }
                        stepUs = (1_000_000L / liveFps).coerceAtLeast(4_000L)

                        val nowMaster = currentMasterPtsUs()
                        val lagUs = nowMaster - nextSynthPtsUs
                        if (lagUs > stepUs * 2L && nextSynthPtsUs < currPtsUs) {
                            val jumped = min(currPtsUs, nowMaster)
                            nextSynthPtsUs = max(nextSynthPtsUs + stepUs, jumped)
                            continue
                        }

                        if (!sleepUntilPts(nextSynthPtsUs)) break

                        val t = ((nextSynthPtsUs - prevPtsUs).toFloat() / spanUs.toFloat()).coerceIn(0f, 1f)
                        vulkanEngine.renderInterpolatedStep(t)
                        onPositionUs(nextSynthPtsUs)
                        nextSynthPtsUs += stepUs
                    }
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "Video pipeline error", e)
        } finally {
            audioReleaseGate.set(true)
            for (i in retainedImages.indices) {
                runCatching { retainedImages[i]?.close() }
                retainedImages[i] = null
            }
            runCatching { decoder?.stop(); decoder?.release() }
            runCatching { imageReader?.close() }
            runCatching { extractor.release() }
            readerThread.quitSafely()
        }
    }

    private fun buildAudioTrack(sampleRate: Int, channels: Int): AudioTrack {
        val chMask = if (channels == 1) AudioFormat.CHANNEL_OUT_MONO else AudioFormat.CHANNEL_OUT_STEREO
        val minBuf = AudioTrack.getMinBufferSize(sampleRate, chMask, AudioFormat.ENCODING_PCM_16BIT)
        return AudioTrack.Builder()
            .setAudioAttributes(
                AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE)
                    .build()
            )
            .setAudioFormat(
                AudioFormat.Builder()
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .setSampleRate(sampleRate)
                    .setChannelMask(chMask)
                    .build()
            )
            .setBufferSizeInBytes(max(minBuf * 2, 16384))
            .setTransferMode(AudioTrack.MODE_STREAM)
            .build()
    }

    private fun runAudioLoop(uri: Uri, audioTrackIdx: Int) {
        val extractor = MediaExtractor()
        var codec: MediaCodec? = null
        var audioTrack: AudioTrack? = null
        try {
            extractor.setDataSource(context, uri, null)
            extractor.selectTrack(audioTrackIdx)
            val fmt = extractor.getTrackFormat(audioTrackIdx)
            val mime = fmt.getString(MediaFormat.KEY_MIME)!!
            var activeRate = fmt.getInteger(MediaFormat.KEY_SAMPLE_RATE)
            var activeCh = fmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT)

            codec = MediaCodec.createDecoderByType(mime)
            codec.configure(fmt, null, null, 0)
            codec.start()

            // Wait for video's first frame + Vulkan pipeline init before starting AudioTrack
            while (running.get() && !audioReleaseGate.get()) {
                Thread.sleep(3)
            }
            if (!running.get()) return

            audioTrack = buildAudioTrack(activeRate, activeCh)
            audioTrack.play()

            val info = MediaCodec.BufferInfo()
            val audioTs = AudioTimestamp()
            var audioBasePtsUs = -1L
            var audioSkipUntilUs = -1L
            var smoothedLatencyUs = 0L
            var hasMeasuredLatency = false
            var lastTsQueryNs = 0L

            while (running.get()) {
                if (paused.get() || !audioReleaseGate.get()) {
                    if (audioTrack?.playState == AudioTrack.PLAYSTATE_PLAYING) audioTrack?.pause()
                    audioClockValid.set(false)
                    Thread.sleep(10)
                    continue
                }

                val seekTarget = pendingAudioSeekUs.getAndSet(-1L)
                if (seekTarget >= 0L) {
                    audioClockValid.set(false)
                    extractor.seekTo(seekTarget, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                    codec.flush()
                    // Recreate AudioTrack cleanly so playbackHeadPosition & getTimestamp() reset cleanly to 0
                    runCatching { audioTrack?.stop(); audioTrack?.release() }
                    audioTrack = buildAudioTrack(activeRate, activeCh)
                    audioTrack.play()
                    audioBasePtsUs = -1L
                    audioSkipUntilUs = max(0L, seekTarget - 25_000L)
                    lastTsQueryNs = 0L
                } else if (audioTrack?.playState != AudioTrack.PLAYSTATE_PLAYING) {
                    audioTrack?.play()
                }

                val inIdx = codec.dequeueInputBuffer(5_000)
                if (inIdx >= 0) {
                    val buf = codec.getInputBuffer(inIdx)!!
                    val sz = extractor.readSampleData(buf, 0)
                    if (sz < 0) {
                        extractor.seekTo(0, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                        codec.queueInputBuffer(inIdx, 0, 0, 0L, 0)
                    } else {
                        codec.queueInputBuffer(inIdx, 0, sz, extractor.sampleTime, 0)
                        extractor.advance()
                    }
                }

                val outIdx = codec.dequeueOutputBuffer(info, 5_000)
                if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    val outFmt = codec.outputFormat
                    val newRate = outFmt.getInteger(MediaFormat.KEY_SAMPLE_RATE)
                    val newCh = outFmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT)
                    if (newRate != activeRate || newCh != activeCh) {
                        activeRate = newRate
                        activeCh = newCh
                        runCatching { audioTrack?.stop(); audioTrack?.release() }
                        audioTrack = buildAudioTrack(activeRate, activeCh)
                        audioTrack.play()
                        audioBasePtsUs = -1L
                        hasMeasuredLatency = false
                        smoothedLatencyUs = 0L
                        audioClockValid.set(false)
                    }
                } else if (outIdx >= 0) {
                    val outBuf = codec.getOutputBuffer(outIdx)
                    if (outBuf != null && info.size > 0) {
                        if (audioSkipUntilUs >= 0L && info.presentationTimeUs < audioSkipUntilUs) {
                            codec.releaseOutputBuffer(outIdx, false)
                            continue
                        }
                        audioSkipUntilUs = -1L

                        if (audioBasePtsUs < 0L) {
                            audioBasePtsUs = info.presentationTimeUs
                        }
                        outBuf.position(info.offset)
                        outBuf.limit(info.offset + info.size)
                        val pcm = ByteArray(info.size)
                        outBuf.get(pcm)
                        audioTrack?.write(pcm, 0, pcm.size)

                        val track = audioTrack
                        if (track != null && activeRate > 0) {
                            val nowNs = System.nanoTime()
                            val headFrames = track.playbackHeadPosition.toLong() and 0xFFFFFFFFL

                            // Query hardware/Bluetooth output timestamp every ~250ms to measure true HAL + A2DP latency
                            if (nowNs - lastTsQueryNs >= 250_000_000L) {
                                lastTsQueryNs = nowNs
                                if (track.getTimestamp(audioTs) && audioTs.framePosition > 0L) {
                                    val ageNs = nowNs - audioTs.nanoTime
                                    if (ageNs in 0L..1_500_000_000L) {
                                        val tsFramesNow = audioTs.framePosition + (ageNs * activeRate) / 1_000_000_000L
                                        val rawLatUs = ((headFrames - tsFramesNow) * 1_000_000L) / activeRate
                                        if (rawLatUs in 0L..800_000L) {
                                            smoothedLatencyUs = if (!hasMeasuredLatency) {
                                                hasMeasuredLatency = true
                                                rawLatUs
                                            } else {
                                                (smoothedLatencyUs * 4L + rawLatUs) / 5L
                                            }
                                        }
                                    }
                                }
                            }

                            if (headFrames > 0L) {
                                val headUs = (headFrames * 1_000_000L) / activeRate
                                val truePlayedUs = max(0L, audioBasePtsUs + headUs - smoothedLatencyUs)
                                audioPlayedPtsUs.set(truePlayedUs)
                                audioPlayedWallUs.set(nowNs / 1000L)
                                audioClockValid.set(true)
                            }
                        }
                    }
                    codec.releaseOutputBuffer(outIdx, false)
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "Audio loop error", e)
            audioClockValid.set(false)
        } finally {
            audioClockValid.set(false)
            runCatching { audioTrack?.stop(); audioTrack?.release() }
            runCatching { codec?.stop(); codec?.release() }
            runCatching { extractor.release() }
        }
    }
}
