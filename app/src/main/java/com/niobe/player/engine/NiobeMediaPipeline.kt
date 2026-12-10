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
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.max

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

/**
 * Zero-Copy Hardware MediaCodec -> ImageReader(PRIVATE | USAGE_GPU_SAMPLED_IMAGE)
 * -> AHardwareBuffer -> NiobeVulkanEngine pipeline with low-latency AudioTrack sync.
 */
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

    // Master sync clock shared between audio thread and video decode/present thread
    private val masterClockStartWallUs = AtomicLong(0L)
    private val masterClockBasePtsUs = AtomicLong(0L)
    private val audioClockActive = AtomicBoolean(false)
    private val audioHeadPtsUs = AtomicLong(0L)

    private var videoThread: Thread? = null
    private var audioThread: Thread? = null

    fun start(uri: Uri, displayName: String) {
        stop()
        running.set(true)
        paused.set(false)
        pendingVideoSeekUs.set(-1L)
        pendingAudioSeekUs.set(-1L)
        audioClockActive.set(false)
        onPlaybackStateChanged(true)

        videoThread = Thread({ runVideoLoop(uri, displayName) }, "Niobe-Video-ZeroCopy").apply {
            priority = Thread.MAX_PRIORITY
            start()
        }
    }

    fun togglePause(): Boolean {
        val next = !paused.get()
        paused.set(next)
        if (!next) {
            masterClockStartWallUs.set(System.nanoTime() / 1000L)
        }
        onPlaybackStateChanged(!next)
        return !next
    }

    fun seekToUs(targetUs: Long) {
        val clamped = max(0L, targetUs)
        pendingVideoSeekUs.set(clamped)
        pendingAudioSeekUs.set(clamped)
    }

    fun stop() {
        running.set(false)
        paused.set(false)
        videoThread?.join(1500)
        audioThread?.join(1000)
        videoThread = null
        audioThread = null
        onPlaybackStateChanged(false)
    }

    private fun currentMasterPtsUs(): Long {
        if (audioClockActive.get()) {
            return audioHeadPtsUs.get()
        }
        val elapsed = (System.nanoTime() / 1000L) - masterClockStartWallUs.get()
        return masterClockBasePtsUs.get() + max(0L, elapsed)
    }

    private fun runVideoLoop(uri: Uri, displayName: String) {
        val extractor = MediaExtractor()
        var decoder: MediaCodec? = null
        var imageReader: ImageReader? = null
        val readerThread = HandlerThread("Niobe-ImageReader").apply { start() }

        // Retain the active 2 Image slots so MediaCodec cannot recycle buffers Vulkan still holds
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
            if (videoTrack < 0) {
                Log.e(TAG, "No video track in URI")
                return
            }

            val vFmt = extractor.getTrackFormat(videoTrack)
            val mime = vFmt.getString(MediaFormat.KEY_MIME)!!
            val width = vFmt.getInteger(MediaFormat.KEY_WIDTH)
            val height = vFmt.getInteger(MediaFormat.KEY_HEIGHT)
            val durationUs = if (vFmt.containsKey(MediaFormat.KEY_DURATION)) vFmt.getLong(MediaFormat.KEY_DURATION) else 0L
            val rotation = if (vFmt.containsKey(MediaFormat.KEY_ROTATION)) vFmt.getInteger(MediaFormat.KEY_ROTATION) else 0
            val srcFps = when {
                vFmt.containsKey(MediaFormat.KEY_FRAME_RATE) -> {
                    try { vFmt.getFloat(MediaFormat.KEY_FRAME_RATE) }
                    catch (_: Exception) { vFmt.getInteger(MediaFormat.KEY_FRAME_RATE).toFloat() }
                }
                else -> 30f
            }

            onMetaReady(
                PlaybackMeta(
                    title = displayName,
                    width = width,
                    height = height,
                    sourceFps = srcFps,
                    rotationDeg = rotation,
                    durationUs = durationUs,
                    codecMime = mime.removePrefix("video/").uppercase(),
                    hasAudio = audioTrack >= 0
                )
            )

            if (audioTrack >= 0) {
                audioThread = Thread({ runAudioLoop(uri, audioTrack) }, "Niobe-Audio-Clock").apply {
                    start()
                }
            }

            // ZERO-COPY IMAGE READER: PRIVATE format + USAGE_GPU_SAMPLED_IMAGE -> direct AHardwareBuffer
            imageReader = ImageReader.newInstance(
                width,
                height,
                ImageFormat.PRIVATE,
                6,
                HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE
            )

            val pendingImageLock = Object()
            var latestImage: Image? = null

            imageReader.setOnImageAvailableListener({ reader ->
                val img = try { reader.acquireNextImage() } catch (_: Exception) { null }
                    ?: return@setOnImageAvailableListener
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
            var clockInitialized = false

            while (running.get()) {
                if (paused.get()) {
                    vulkanEngine.rePresent()
                    Thread.sleep(12)
                    continue
                }

                val seekTarget = pendingVideoSeekUs.getAndSet(-1L)
                if (seekTarget >= 0L) {
                    extractor.seekTo(seekTarget, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                    decoder.flush()
                    inputEos = false
                    clockInitialized = false
                    masterClockBasePtsUs.set(seekTarget)
                    masterClockStartWallUs.set(System.nanoTime() / 1000L)
                    audioHeadPtsUs.set(seekTarget)
                }

                if (!inputEos) {
                    val inIdx = decoder.dequeueInputBuffer(2_000)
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

                val outIdx = decoder.dequeueOutputBuffer(bufInfo, 2_000)
                if (outIdx >= 0) {
                    val ptsUs = bufInfo.presentationTimeUs
                    if (!clockInitialized) {
                        masterClockBasePtsUs.set(ptsUs)
                        masterClockStartWallUs.set(System.nanoTime() / 1000L)
                        clockInitialized = true
                    }

                    val aheadUs = ptsUs - currentMasterPtsUs()
                    if (aheadUs > 2_000L && aheadUs < 250_000L) {
                        Thread.sleep(aheadUs / 1000L, ((aheadUs % 1000L) * 1000L).toInt())
                    }

                    decoder.releaseOutputBuffer(outIdx, true)

                    var img: Image? = null
                    synchronized(pendingImageLock) {
                        if (latestImage == null) {
                            pendingImageLock.wait(25)
                        }
                        img = latestImage
                        latestImage = null
                    }

                    if (img != null) {
                        val hwBuf = img!!.hardwareBuffer
                        if (hwBuf != null) {
                            // Submit to Vulkan (waits on prior GPU fence & replaces slot ringCursor)
                            vulkanEngine.submitHardwareBuffer(hwBuf, width, height)
                            hwBuf.close()
                            // Safe to return the previous Image in this slot back to MediaCodec now
                            retainedImages[ringCursor]?.close()
                            retainedImages[ringCursor] = img
                            ringCursor = (ringCursor + 1) % RING_SLOTS
                        } else {
                            img!!.close()
                        }
                    }

                    onPositionUs(ptsUs)

                    if ((bufInfo.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                        extractor.seekTo(0, MediaExtractor.SEEK_TO_PREVIOUS_SYNC)
                        decoder.flush()
                        inputEos = false
                        clockInitialized = false
                        pendingAudioSeekUs.set(0L)
                    }
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "Video pipeline error", e)
        } finally {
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
            .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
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

            audioTrack = buildAudioTrack(activeRate, activeCh)
            codec = MediaCodec.createDecoderByType(mime)
            codec.configure(fmt, null, null, 0)
            codec.start()
            audioTrack?.play()
            audioClockActive.set(true)

            val info = MediaCodec.BufferInfo()

            while (running.get()) {
                if (paused.get()) {
                    if (audioTrack?.playState == AudioTrack.PLAYSTATE_PLAYING) audioTrack?.pause()
                    Thread.sleep(15)
                    continue
                } else if (audioTrack?.playState != AudioTrack.PLAYSTATE_PLAYING) {
                    audioTrack?.play()
                }

                val seekTarget = pendingAudioSeekUs.getAndSet(-1L)
                if (seekTarget >= 0L) {
                    extractor.seekTo(seekTarget, MediaExtractor.SEEK_TO_CLOSEST_SYNC)
                    codec.flush()
                    audioTrack?.flush()
                    audioHeadPtsUs.set(seekTarget)
                }

                val inIdx = codec.dequeueInputBuffer(5_000)
                if (inIdx >= 0) {
                    val buf = codec.getInputBuffer(inIdx)!!
                    val sz = extractor.readSampleData(buf, 0)
                    if (sz < 0) {
                        extractor.seekTo(0, MediaExtractor.SEEK_TO_CLOSEST_SYNC)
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
                        audioTrack?.stop()
                        audioTrack?.release()
                        audioTrack = buildAudioTrack(activeRate, activeCh)
                        audioTrack?.play()
                    }
                } else if (outIdx >= 0) {
                    val outBuf = codec.getOutputBuffer(outIdx)
                    if (outBuf != null && info.size > 0) {
                        outBuf.position(info.offset)
                        outBuf.limit(info.offset + info.size)
                        val pcm = ByteArray(info.size)
                        outBuf.get(pcm)
                        audioTrack?.write(pcm, 0, pcm.size)
                        audioHeadPtsUs.set(info.presentationTimeUs)
                    }
                    codec.releaseOutputBuffer(outIdx, false)
                }
            }
        } catch (e: Exception) {
            Log.e(TAG, "Audio loop error", e)
            audioClockActive.set(false)
        } finally {
            audioClockActive.set(false)
            runCatching { audioTrack?.stop(); audioTrack?.release() }
            runCatching { codec?.stop(); codec?.release() }
            runCatching { extractor.release() }
        }
    }
}
