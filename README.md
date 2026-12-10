# Niobe Player — Phase 1 (v0.1-alpha)
**Exclusive Zero-Copy Vulkan 1.4 / Mali-G1 Ultra Engine for Samsung Galaxy Tab S12+ 5G**

## What Phase 1 Proves (Pass / Fail Gate Before Phase 2 Optical Flow)
1. **100% Zero-Copy Hardware Decode:** `MediaCodec` -> `ImageReader(ImageFormat.PRIVATE, USAGE_GPU_SAMPLED_IMAGE)` -> `AHardwareBuffer` -> `VK_ANDROID_external_memory_android_hardware_buffer` + `VkSamplerYcbcrConversion`. Zero CPU pixel copies.
2. **Dual-Slot Frame Retention Ring (`kRingSlots = 2`):** Already locks previous & current `AHardwareBuffer` textures in Vulkan memory—the exact anchor foundation required for Phase 2's Bidirectional Dense Optical Flow compute shaders.
3. **Fused Single-Pass Display Shader:** FidelityFX Contrast Adaptive Sharpening (`CAS`) + AMOLED Perceptual Vibrance / Contrast / Black Floor + live **A/B Split-Screen Curtain** compiled into embedded SPIR-V.
4. **Live Silicon Telemetry HUD:** Displays detected GPU, Vulkan API version, external hardware buffer format ID (`0x...`), real-time GPU ms/frame sparkline (with 8.33ms 120Hz budget line), present FPS, and thermal state.
5. **Native SurfaceFlinger Refresh Lock:** Switches between **60 / 80 / 120 Hz** via `Surface.setFrameRate(FIXED_SOURCE)`.

## How to Build the Installable `.apk` From Your Tablet Browser (No PC Required)
1. Create a new private (or public) repository on **github.com** (e.g. `niobe-player`).
2. Extract `NiobePlayer-Phase1-v0.1-alpha.zip` and upload all files (including the `.github` folder!) to the repo root—or push from Termux with `git push`.
3. Open the **Actions** tab in GitHub -> click **Build Niobe Player v0.1-alpha (S12+ ARM64 APK)** -> click **Run workflow** (it also runs automatically on push).
4. Wait ~3–4 minutes for the green checkmark -> scroll to **Artifacts** -> download `NiobePlayer-v0.1-alpha-arm64.zip`, unzip, and tap `NiobePlayer-v0.1-alpha-arm64.apk` to install on your Tab S12+ 5G.

## Telemetry Report Needed to Unlock Phase 2 (Optical Flow Core)
Open a 1080p clip and a 4K clip, then send back:
- **GPU & Vulkan version** shown in the top-left HUD
- **EXT FMT** hex ID + confirm `ZERO-COPY AHB` is green
- **GPU ms** average on 1080p vs 4K (tells us exact millisecond headroom for Phase 2 compute shaders!)
- Any visual quirks (rotation, aspect ratio, color range, or audio sync offset)
