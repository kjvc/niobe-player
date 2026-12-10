#version 450

layout(set = 0, binding = 0) uniform sampler2D uVideoTex;

layout(location = 0) in vec2 inUv;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PushParams {
    vec2 texelSize;      // (1.0 / videoW, 1.0 / videoH)
    vec2 scaleUv;        // Letterbox / pillarbox aspect scaling
    float casStrength;   // 0.0 .. 1.0 (FidelityFX CAS sharpening)
    float vibrance;      // -0.5 .. 1.0 (Smart AMOLED vibrance)
    float saturation;    // 0.5 .. 1.6
    float contrast;      // 0.7 .. 1.5
    float blackFloor;    // -0.08 .. 0.08 (AMOLED deep-black bias)
    float splitX;        // 0.0 = full Niobe, 0.01..0.99 = A/B curtain, 1.0 = full Raw
    int rotationDeg;     // 0, 90, 180, 270
    int splitEnabled;    // 0 or 1
} pc;

float calcLuma(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

vec2 applyRotation(vec2 uv, int deg) {
    if (deg == 90)  return vec2(uv.y, 1.0 - uv.x);
    if (deg == 180) return vec2(1.0 - uv.x, 1.0 - uv.y);
    if (deg == 270) return vec2(1.0 - uv.y, uv.x);
    return uv;
}

vec3 sampleVideo(vec2 uv) {
    return texture(uVideoTex, clamp(uv, vec2(0.0005), vec2(0.9995))).rgb;
}

// AMD FidelityFX Contrast Adaptive Sharpening (luma-clamped anti-ringing)
vec3 applyCas(vec2 uv, vec3 e, float strength) {
    if (strength <= 0.002) return e;

    vec2 dx = vec2(pc.texelSize.x, 0.0);
    vec2 dy = vec2(0.0, pc.texelSize.y);

    vec3 a = sampleVideo(uv - dx - dy);
    vec3 b = sampleVideo(uv - dy);
    vec3 c = sampleVideo(uv + dx - dy);
    vec3 d = sampleVideo(uv - dx);
    vec3 f = sampleVideo(uv + dx);
    vec3 g = sampleVideo(uv - dx + dy);
    vec3 h = sampleVideo(uv + dy);
    vec3 i = sampleVideo(uv + dx + dy);

    vec3 mnRGB  = min(min(min(d, e), min(f, b)), h);
    vec3 mnRGB2 = min(mnRGB, min(min(a, c), min(g, i)));
    mnRGB += mnRGB2;

    vec3 mxRGB  = max(max(max(d, e), max(f, b)), h);
    vec3 mxRGB2 = max(mxRGB, max(max(a, c), max(g, i)));
    mxRGB += mxRGB2;

    vec3 rcpMRGB = 1.0 / max(mxRGB, vec3(1e-5));
    vec3 ampRGB  = clamp(min(mnRGB, 2.0 - mxRGB) * rcpMRGB, 0.0, 1.0);
    ampRGB = sqrt(ampRGB);

    float peak = -1.0 / mix(8.0, 5.0, clamp(strength, 0.0, 1.0));
    vec3 wRGB = ampRGB * peak;
    vec3 rcpWeight = 1.0 / (1.0 + 4.0 * wRGB);

    vec3 sharp = clamp(((b + d + f + h) * wRGB + e) * rcpWeight, 0.0, 1.0);

    // Luma-only delta with anti-ringing guard so chroma noise stays clean
    float delta = clamp(calcLuma(sharp) - calcLuma(e), -0.15, 0.15);
    return clamp(e + vec3(delta), 0.0, 1.0);
}

// OLED Perceptual Calibration (Vibrance + Contrast + Black Floor)
vec3 applyOledGrade(vec3 c) {
    // 1. Deep black floor + midtone contrast
    vec3 graded = (c - 0.5) * pc.contrast + 0.5 + vec3(pc.blackFloor);
    graded = clamp(graded, 0.0, 1.0);

    // 2. Perceptual Vibrance (boosts muted tones without clipping skin/neon)
    float l = calcLuma(graded);
    float mx = max(graded.r, max(graded.g, graded.b));
    float mn = min(graded.r, min(graded.g, graded.b));
    float satEst = mx - mn;
    float vibBoost = 1.0 + pc.vibrance * (1.0 - satEst);
    graded = mix(vec3(l), graded, vibBoost);

    // 3. Master Saturation
    float l2 = calcLuma(graded);
    graded = mix(vec3(l2), graded, pc.saturation);
    return clamp(graded, 0.0, 1.0);
}

void main() {
    // Aspect-correct letterbox / pillarbox mapping
    vec2 centered = (inUv - 0.5) * pc.scaleUv + 0.5;
    if (centered.x < 0.0 || centered.x > 1.0 || centered.y < 0.0 || centered.y > 1.0) {
        outColor = vec4(0.0, 0.0, 0.0, 1.0); // True OLED pixel-off black
        return;
    }

    vec2 sampleUv = applyRotation(centered, pc.rotationDeg);
    vec3 rawRgb = sampleVideo(sampleUv);

    // Split-Screen A/B Comparison Mode (Left = Raw Source, Right = Niobe Optics)
    if (pc.splitEnabled != 0) {
        float distLine = abs(inUv.x - pc.splitX);
        if (distLine < 0.0018) {
            outColor = vec4(0.0, 0.90, 1.0, 1.0); // Crisp cyan divider line
            return;
        }
        if (inUv.x < pc.splitX) {
            outColor = vec4(rawRgb, 1.0);
            return;
        }
    }

    vec3 sharpRgb = applyCas(sampleUv, rawRgb, pc.casStrength);
    vec3 finalRgb = applyOledGrade(sharpRgb);
    outColor = vec4(finalRgb, 1.0);
}
