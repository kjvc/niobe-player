#version 450

precision mediump float;
precision mediump sampler2D;

layout(set = 0, binding = 0) uniform sampler2D uDisplayTex;

layout(location = 0) in highp vec2 inUv;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PushParams {
    highp vec2 texelSize;
    highp vec2 scaleUv;
    float casStrength;
    float vibrance;
    float saturation;
    float contrast;
    float blackFloor;
    highp float splitX;
    int rotationDeg;
    int splitEnabled;
} pc;

float calcLuma(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

highp vec2 applyRotation(highp vec2 uv, int deg) {
    if (deg == 90)  return vec2(uv.y, 1.0 - uv.x);
    if (deg == 180) return vec2(1.0 - uv.x, 1.0 - uv.y);
    if (deg == 270) return vec2(1.0 - uv.y, uv.x);
    return uv;
}

vec3 applyOledGrade(vec3 c) {
    vec3 graded = clamp((c - 0.5) * pc.contrast + 0.5 + vec3(pc.blackFloor), 0.0, 1.0);
    float l = calcLuma(graded);
    float mx = max(graded.r, max(graded.g, graded.b));
    float mn = min(graded.r, min(graded.g, graded.b));
    float satEst = mx - mn;
    graded = mix(vec3(l), graded, 1.0 + pc.vibrance * (1.0 - satEst));
    float l2 = calcLuma(graded);
    return clamp(mix(vec3(l2), graded, pc.saturation), 0.0, 1.0);
}

void main() {
    highp vec2 centered = (inUv - 0.5) * pc.scaleUv + 0.5;
    if (centered.x < 0.0 || centered.x > 1.0 || centered.y < 0.0 || centered.y > 1.0) {
        outColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    highp vec2 sampleUv = applyRotation(centered, pc.rotationDeg);
    vec3 rawRgb = texture(uDisplayTex, clamp(sampleUv, vec2(0.0005), vec2(0.9995))).rgb;

    if (pc.splitEnabled != 0) {
        if (abs(inUv.x - pc.splitX) < 0.0018) {
            outColor = vec4(0.0, 0.90, 1.0, 1.0);
            return;
        }
        if (inUv.x < pc.splitX) {
            outColor = vec4(rawRgb, 1.0);
            return;
        }
    }

    outColor = vec4(applyOledGrade(rawRgb), 1.0);
}
