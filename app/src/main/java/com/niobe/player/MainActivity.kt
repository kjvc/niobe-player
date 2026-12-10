package com.niobe.player

import android.content.Context
import android.database.Cursor
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.PowerManager
import android.provider.OpenableColumns
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.niobe.player.engine.*
import kotlinx.coroutines.delay

private val TrueBlack = Color(0xFF000000)
private val HudGlass = Color(0xCC070B14)
private val PanelBg = Color(0xE60B101C)
private val NiobeCyan = Color(0xFF00E5FF)
private val NiobeGold = Color(0xFFFFC107)
private val NiobeGreen = Color(0xFF00E676)
private val NiobeBorder = Color(0xFF1E2B45)

class MainActivity : ComponentActivity() {

    private lateinit var vulkanEngine: NativeNiobeEngine
    private lateinit var pipeline: NiobeMediaPipeline

    private val metaState = mutableStateOf(PlaybackMeta())
    private val positionUsState = mutableStateOf(0L)
    private val isPlayingState = mutableStateOf(false)
    private val activeSurfaceRef = mutableStateOf<Surface?>(null)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        enableImmersiveFullscreen()

        vulkanEngine = NativeNiobeEngine()
        pipeline = NiobeMediaPipeline(
            context = applicationContext,
            vulkanEngine = vulkanEngine,
            onMetaReady = { meta -> metaState.value = meta },
            onPositionUs = { pts -> positionUsState.value = pts },
            onPlaybackStateChanged = { playing -> isPlayingState.value = playing }
        )

        val powerMgr = getSystemService(Context.POWER_SERVICE) as PowerManager

        setContent {
            MaterialTheme(colorScheme = darkColorScheme(primary = NiobeCyan, background = TrueBlack)) {
                NiobeCockpitScreen(
                    meta = metaState.value,
                    positionUs = positionUsState.value,
                    isPlaying = isPlayingState.value,
                    powerManager = powerMgr,
                    vulkanEngine = vulkanEngine,
                    onSurfaceReady = { surface -> activeSurfaceRef.value = surface },
                    onApplyRefreshLock = { hz -> applySurfaceRefreshRate(activeSurfaceRef.value, hz) },
                    onLoadVideo = { uri ->
                        val name = resolveFileName(uri)
                        pipeline.start(uri, name)
                    },
                    onTogglePlayPause = { pipeline.togglePause() },
                    onSeekUs = { target -> pipeline.seekToUs(target) }
                )
            }
        }

        // Support opening videos directly from Files / Gallery ("Open with Niobe Player")
        intent?.data?.let { uri ->
            pipeline.start(uri, resolveFileName(uri))
        }
    }

    private fun enableImmersiveFullscreen() {
        WindowCompat.setDecorFitsSystemWindows(window, false)
        val ctrl = WindowInsetsControllerCompat(window, window.decorView)
        ctrl.hide(WindowInsetsCompat.Type.systemBars())
        ctrl.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
    }

    private fun applySurfaceRefreshRate(surface: Surface?, hz: Int) {
        if (surface == null || !surface.isValid) return
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            surface.setFrameRate(
                hz.toFloat(),
                Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                Surface.CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS
            )
        } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            surface.setFrameRate(hz.toFloat(), Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE)
        }
    }

    private fun resolveFileName(uri: Uri): String {
        var result = uri.lastPathSegment ?: "Video Clip"
        if (uri.scheme == "content") {
            val cursor: Cursor? = contentResolver.query(uri, null, null, null, null)
            cursor?.use {
                if (it.moveToFirst()) {
                    val idx = it.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                    if (idx >= 0) result = it.getString(idx)
                }
            }
        }
        return result
    }

    override fun onDestroy() {
        pipeline.stop()
        vulkanEngine.destroySurface()
        vulkanEngine.release()
        super.onDestroy()
    }
}

@Composable
private fun NiobeCockpitScreen(
    meta: PlaybackMeta,
    positionUs: Long,
    isPlaying: Boolean,
    powerManager: PowerManager,
    vulkanEngine: NativeNiobeEngine,
    onSurfaceReady: (Surface) -> Unit,
    onApplyRefreshLock: (Int) -> Unit,
    onLoadVideo: (Uri) -> Unit,
    onTogglePlayPause: () -> Unit,
    onSeekUs: (Long) -> Unit
) {
    var tuning by remember { mutableStateOf(OpticsTuning()) }
    var targetHz by remember { mutableIntStateOf(120) }
    var showHud by remember { mutableStateOf(true) }
    var showOpticsDrawer by remember { mutableStateOf(true) }
    var showControls by remember { mutableStateOf(true) }

    var telemetry by remember { mutableStateOf(VulkanTelemetry()) }
    val frameTimeHistory = remember { mutableStateListOf<Float>() }
    var thermalLabel by remember { mutableStateOf("NOMINAL") }

    // Sync video rotation metadata into shader tuning
    LaunchedEffect(meta.rotationDeg) {
        tuning = tuning.copy(rotationDeg = meta.rotationDeg)
    }

    // Push tuning updates straight into Vulkan push constants
    LaunchedEffect(tuning) {
        vulkanEngine.applyTuning(tuning)
        if (!isPlaying) vulkanEngine.rePresent()
    }

    // Live Telemetry Polling (5 Hz HUD refresh)
    LaunchedEffect(Unit) {
        while (true) {
            val snap = vulkanEngine.readTelemetry()
            telemetry = snap
            if (snap.frameMs > 0f) {
                frameTimeHistory.add(snap.frameMs)
                if (frameTimeHistory.size > 60) frameTimeHistory.removeAt(0)
            }
            thermalLabel = when (powerManager.currentThermalStatus) {
                PowerManager.THERMAL_STATUS_NONE -> "NOMINAL"
                PowerManager.THERMAL_STATUS_LIGHT -> "LIGHT"
                PowerManager.THERMAL_STATUS_MODERATE -> "MODERATE"
                else -> "HOT"
            }
            delay(200)
        }
    }

    val openVideoLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument()
    ) { uri ->
        if (uri != null) onLoadVideo(uri)
    }

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(TrueBlack)
    ) {
        // 1. FULL-BLEED VULKAN 120Hz ZERO-COPY VIDEO SURFACE
        AndroidView(
            modifier = Modifier
                .fillMaxSize()
                .clickable(
                    interactionSource = remember { MutableInteractionSource() },
                    indication = null
                ) { showControls = !showControls },
            factory = { ctx ->
                SurfaceView(ctx).apply {
                    holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceCreated(h: SurfaceHolder) {
                            vulkanEngine.initSurface(h.surface)
                            onSurfaceReady(h.surface)
                            onApplyRefreshLock(targetHz)
                        }
                        override fun surfaceChanged(h: SurfaceHolder, format: Int, width: Int, height: Int) {
                            vulkanEngine.resizeSurface(width, height)
                            onApplyRefreshLock(targetHz)
                        }
                        override fun surfaceDestroyed(h: SurfaceHolder) {
                            vulkanEngine.destroySurface()
                        }
                    })
                }
            }
        )

        // Empty State Prompt
        if (meta.width == 0) {
            Column(
                modifier = Modifier.align(Alignment.Center),
                horizontalAlignment = Alignment.CenterHorizontally
            ) {
                Text(
                    "NIOBE PLAYER // PHASE 1",
                    color = NiobeCyan,
                    fontSize = 26.sp,
                    fontWeight = FontWeight.Black,
                    letterSpacing = 2.5.sp
                )
                Spacer(Modifier.height(6.dp))
                Text(
                    "Zero-Copy Vulkan AHardwareBuffer • 120Hz AMOLED • Live CAS Optics",
                    color = Color(0xFF90A4C4),
                    fontSize = 13.sp
                )
                Spacer(Modifier.height(20.dp))
                Button(
                    onClick = { openVideoLauncher.launch(arrayOf("video/*")) },
                    colors = ButtonDefaults.buttonColors(containerColor = NiobeCyan, contentColor = TrueBlack),
                    shape = RoundedCornerShape(12.dp)
                ) {
                    Icon(Icons.Default.FolderOpen, contentDescription = null)
                    Spacer(Modifier.width(8.dp))
                    Text("LOAD LOCAL / microSD VIDEO", fontWeight = FontWeight.Black)
                }
            }
        }

        // 2. TOP-LEFT REAL-TIME VULKAN SILICON TELEMETRY HUD
        if (showHud) {
            Column(
                modifier = Modifier
                    .align(Alignment.TopStart)
                    .padding(14.dp)
                    .width(300.dp)
                    .clip(RoundedCornerShape(12.dp))
                    .background(HudGlass)
                    .border(1.dp, NiobeBorder, RoundedCornerShape(12.dp))
                    .padding(12.dp)
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text("NIOBE v0.1 // VULKAN HUD", color = NiobeCyan, fontSize = 11.sp, fontWeight = FontWeight.Black)
                    Text(
                        if (telemetry.zeroCopyActive) "ZERO-COPY AHB" else "STANDBY",
                        color = if (telemetry.zeroCopyActive) NiobeGreen else NiobeGold,
                        fontSize = 10.sp,
                        fontWeight = FontWeight.Bold
                    )
                }
                Spacer(Modifier.height(4.dp))
                Text(
                    "${telemetry.gpu} (VK ${telemetry.vulkanApi})",
                    color = Color.White,
                    fontSize = 11.sp,
                    fontFamily = FontFamily.Monospace
                )
                Text(
                    "SRC: ${meta.width}x${meta.height} ${meta.codecMime} @ ${"%.2f".format(meta.sourceFps)}fps",
                    color = Color(0xFFB0C4DE),
                    fontSize = 10.sp,
                    fontFamily = FontFamily.Monospace
                )
                Text(
                    "EXT FMT: ${telemetry.extFmtHex}  •  LOCK: ${targetHz}Hz  •  THERM: $thermalLabel",
                    color = NiobeGold,
                    fontSize = 10.sp,
                    fontFamily = FontFamily.Monospace
                )
                Spacer(Modifier.height(6.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween
                ) {
                    Text(
                        "GPU: ${"%.2f".format(telemetry.frameMs)} ms",
                        color = NiobeCyan,
                        fontSize = 12.sp,
                        fontWeight = FontWeight.Bold,
                        fontFamily = FontFamily.Monospace
                    )
                    Text(
                        "OUT: ${"%.1f".format(telemetry.presentFps)} FPS",
                        color = NiobeGreen,
                        fontSize = 12.sp,
                        fontWeight = FontWeight.Bold,
                        fontFamily = FontFamily.Monospace
                    )
                }
                Spacer(Modifier.height(6.dp))
                // Frametime Oscilloscope Sparkline (Target budget line = 8.33ms for 120Hz)
                Canvas(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(32.dp)
                        .clip(RoundedCornerShape(6.dp))
                        .background(Color(0xFF04070E))
                ) {
                    val budgetY = size.height * (1f - (8.33f / 16.67f))
                    drawLine(
                        color = Color(0x55FFC107),
                        start = Offset(0f, budgetY),
                        end = Offset(size.width, budgetY),
                        strokeWidth = 1.5f
                    )
                    if (frameTimeHistory.size >= 2) {
                        val path = Path()
                        val stepX = size.width / 59f
                        frameTimeHistory.forEachIndexed { idx, ms ->
                            val x = idx * stepX
                            val norm = (ms / 16.67f).coerceIn(0f, 1f)
                            val y = size.height * (1f - norm)
                            if (idx == 0) path.moveTo(x, y) else path.lineTo(x, y)
                        }
                        drawPath(path, color = NiobeCyan, style = Stroke(width = 2.2f))
                    }
                }
            }
        }

        // 3. RIGHT-SIDE LIVE OPTICS & AMOLED CALIBRATION DRAWER
        if (showControls && showOpticsDrawer) {
            Column(
                modifier = Modifier
                    .align(Alignment.CenterEnd)
                    .padding(end = 14.dp, top = 14.dp, bottom = 86.dp)
                    .width(290.dp)
                    .clip(RoundedCornerShape(14.dp))
                    .background(PanelBg)
                    .border(1.dp, NiobeBorder, RoundedCornerShape(14.dp))
                    .padding(14.dp)
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                Text("REFRESH LOCK (SURFACEFLINGER)", color = NiobeCyan, fontSize = 10.sp, fontWeight = FontWeight.Black)
                Row(horizontalArrangement = Arrangement.spacedBy(6.dp), modifier = Modifier.fillMaxWidth()) {
                    listOf(60, 80, 120).forEach { hz ->
                        val active = targetHz == hz
                        OutlinedButton(
                            onClick = {
                                targetHz = hz
                                onApplyRefreshLock(hz)
                            },
                            modifier = Modifier.weight(1f).height(34.dp),
                            contentPadding = PaddingValues(0.dp),
                            colors = ButtonDefaults.outlinedButtonColors(
                                containerColor = if (active) Color(0xFF063042) else Color.Transparent,
                                contentColor = if (active) NiobeCyan else Color.White
                            )
                        ) {
                            Text("${hz}Hz", fontSize = 12.sp, fontWeight = FontWeight.Bold)
                        }
                    }
                }

                HorizontalDivider(color = NiobeBorder)
                Text("FUSED CAS SHARPNESS & OLED PUNCH", color = NiobeCyan, fontSize = 10.sp, fontWeight = FontWeight.Black)

                OpticSlider("CAS Sharpness", tuning.casStrength, 0f..1f) { tuning = tuning.copy(casStrength = it) }
                OpticSlider("OLED Vibrance", tuning.vibrance, -0.3f..0.8f) { tuning = tuning.copy(vibrance = it) }
                OpticSlider("Saturation", tuning.saturation, 0.6f..1.5f) { tuning = tuning.copy(saturation = it) }
                OpticSlider("Contrast", tuning.contrast, 0.8f..1.4f) { tuning = tuning.copy(contrast = it) }
                OpticSlider("Black Floor", tuning.blackFloor, -0.06f..0.05f) { tuning = tuning.copy(blackFloor = it) }

                HorizontalDivider(color = NiobeBorder)
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Text("A/B Split Compare", color = Color.White, fontSize = 12.sp, fontWeight = FontWeight.SemiBold)
                    Switch(
                        checked = tuning.splitEnabled,
                        onCheckedChange = { tuning = tuning.copy(splitEnabled = it) }
                    )
                }
                if (tuning.splitEnabled) {
                    OpticSlider("Raw | Niobe Curtain", tuning.splitX, 0.05f..0.95f) {
                        tuning = tuning.copy(splitX = it)
                    }
                }

                TextButton(
                    onClick = { tuning = OpticsTuning(rotationDeg = meta.rotationDeg) },
                    modifier = Modifier.align(Alignment.End)
                ) {
                    Text("Reset Optics", color = NiobeGold, fontSize = 11.sp)
                }
            }
        }

        // 4. BOTTOM TRANSPORT BAR
        if (showControls) {
            Column(
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .fillMaxWidth()
                    .background(HudGlass)
                    .padding(horizontal = 18.dp, vertical = 10.dp)
            ) {
                val dur = meta.durationUs.coerceAtLeast(1L)
                val progress = (positionUs.toFloat() / dur.toFloat()).coerceIn(0f, 1f)
                Slider(
                    value = progress,
                    onValueChange = { frac -> onSeekUs((frac * dur).toLong()) },
                    colors = SliderDefaults.colors(thumbColor = NiobeCyan, activeTrackColor = NiobeCyan),
                    modifier = Modifier.fillMaxWidth().height(26.dp)
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween
                ) {
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        IconButton(onClick = onTogglePlayPause) {
                            Icon(
                                if (isPlaying) Icons.Default.Pause else Icons.Default.PlayArrow,
                                contentDescription = "Play/Pause",
                                tint = NiobeCyan
                            )
                        }
                        IconButton(onClick = { onSeekUs((positionUs - 10_000_000L).coerceAtLeast(0L)) }) {
                            Icon(Icons.Default.Replay10, contentDescription = "-10s", tint = Color.White)
                        }
                        IconButton(onClick = { onSeekUs((positionUs + 10_000_000L).coerceAtMost(dur)) }) {
                            Icon(Icons.Default.Forward10, contentDescription = "+10s", tint = Color.White)
                        }
                        Text(
                            "${formatTime(positionUs)} / ${formatTime(meta.durationUs)}  •  ${meta.title}",
                            color = Color.White,
                            fontSize = 12.sp,
                            maxLines = 1
                        )
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                        IconButton(onClick = { openVideoLauncher.launch(arrayOf("video/*")) }) {
                            Icon(Icons.Default.FolderOpen, contentDescription = "Open Video", tint = Color.White)
                        }
                        IconButton(onClick = { showHud = !showHud }) {
                            Icon(
                                if (showHud) Icons.Default.Visibility else Icons.Default.VisibilityOff,
                                contentDescription = "Toggle HUD",
                                tint = if (showHud) NiobeCyan else Color.Gray
                            )
                        }
                        IconButton(onClick = { showOpticsDrawer = !showOpticsDrawer }) {
                            Icon(
                                Icons.Default.Tune,
                                contentDescription = "Optics Drawer",
                                tint = if (showOpticsDrawer) NiobeCyan else Color.Gray
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun OpticSlider(
    label: String,
    value: Float,
    range: ClosedFloatingPointRange<Float>,
    onChange: (Float) -> Unit
) {
    Column {
        Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
            Text(label, color = Color(0xFFDCE6F7), fontSize = 11.sp)
            Text("${"%.2f".format(value)}", color = NiobeCyan, fontSize = 11.sp, fontFamily = FontFamily.Monospace)
        }
        Slider(
            value = value,
            onValueChange = onChange,
            valueRange = range,
            colors = SliderDefaults.colors(thumbColor = NiobeCyan, activeTrackColor = NiobeCyan),
            modifier = Modifier.height(24.dp)
        )
    }
}

private fun formatTime(us: Long): String {
    val totalSec = (us / 1_000_000L).coerceAtLeast(0L)
    val min = totalSec / 60L
    val sec = totalSec % 60L
    return "%02d:%02d".format(min, sec)
}
