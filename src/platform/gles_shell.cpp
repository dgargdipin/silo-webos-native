#include "platform/gles_shell.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

#include <GLES2/gl2.h>

#include "platform/frame_png.hpp"
#include "ui/theme.hpp"

namespace platform {
namespace {

unsigned buildShader(GLenum type, const char* src) {
    unsigned s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[1024];
        glGetShaderInfoLog(s, sizeof(buf), nullptr, buf);
        std::fprintf(stderr, "silo-gles-shell: shader log: %s\n", buf);
    }
    return s;
}

unsigned linkProgram(const char* vsSrc, const char* fsSrc,
                     std::initializer_list<std::pair<int, const char*>> attribs) {
    unsigned p = glCreateProgram();
    const unsigned vs = buildShader(GL_VERTEX_SHADER, vsSrc);
    const unsigned fs = buildShader(GL_FRAGMENT_SHADER, fsSrc);
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    for (const auto& [slot, name] : attribs) glBindAttribLocation(p, slot, name);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &linked);
    if (!linked) {
        char buf[1024];
        glGetProgramInfoLog(p, sizeof(buf), nullptr, buf);
        std::fprintf(stderr, "silo-gles-shell: program log: %s\n", buf);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

// Dedicated ultra-lean full-screen Hero program (runs on all 2.07M pixels:
// 4 floats/vertex, ZERO sdRoundBox, ZERO glass/cover/shadow branches).
constexpr const char* kHeroVert = R"(
attribute vec2 aPos;
attribute vec2 aUv;
varying vec2 vUv;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vUv = aUv;
}
)";

constexpr const char* kHeroFrag = R"(
precision mediump float;
uniform sampler2D uCurrHero;
uniform sampler2D uPriorHero;
uniform vec2 uCurrAspect;
uniform vec2 uPriorAspect;
uniform vec3 uCurrColor;
uniform vec3 uPriorColor;
// x=currHasTex, y=priorHasTex, z=fadeAlpha, w=vignetteOn
uniform vec4 uHeroFlags;
varying vec2 vUv;

void main() {
    vec2 p = vUv;
    vec3 baseBg = vec3(0.0431, 0.0471, 0.0627);
    vec3 currRgb;
    if (uHeroFlags.x > 0.5) {
        vec2 uv = (p - 0.5) * uCurrAspect + 0.5;
        currRgb = texture2D(uCurrHero, clamp(uv, 0.0, 1.0)).rgb;
    } else {
        vec2 a = (p - vec2(0.72, 0.26)) * vec2(1.7, 1.4);
        vec2 b = (p - vec2(0.34, 0.58)) * vec2(1.8, 1.6);
        vec2 c = (p - vec2(0.96, 0.64)) * vec2(2.4, 1.8);
        float da = max(0.0, 1.0 - dot(a, a));
        float db = max(0.0, 1.0 - dot(b, b));
        float dc = max(0.0, 1.0 - dot(c, c));
        currRgb = baseBg + vec3(0.12, 0.22, 0.31) * (da * da * da)
                         + vec3(0.16, 0.09, 0.18) * (db * db * db)
                         + vec3(0.06, 0.07, 0.16) * (dc * dc * dc);
    }
    vec3 rgb = currRgb;
    if (uHeroFlags.z < 0.995) {
        vec3 priorRgb = uPriorColor;
        if (uHeroFlags.y > 0.5) {
            vec2 puv = (p - 0.5) * uPriorAspect + 0.5;
            priorRgb = texture2D(uPriorHero, clamp(puv, 0.0, 1.0)).rgb;
        }
        rgb = mix(priorRgb, currRgb, uHeroFlags.z);
    }
    if (uHeroFlags.w > 0.5) {
        float sx = smoothstep(0.30, 0.69, p.x);
        float leftKeep = mix(0.06, 1.0, sx * sx * (3.0 - 2.0 * sx));
        float sy = 1.0 - smoothstep(0.39, 1.0, p.y);
        float botKeep = mix(0.0, 1.0, sy * sy * (3.0 - 2.0 * sy));
        float topKeep = mix(0.63, 1.0, smoothstep(0.0, 0.25, p.y));
        rgb = mix(baseBg, rgb, leftKeep * botKeep * topKeep);
    }
    gl_FragColor = vec4(rgb, 1.0);
}
)";

// Dedicated lean Cover program (posters & episode cards: zero hero/glass/shadow branches).
constexpr const char* kCoverVert = R"(
attribute vec2 aPos;
attribute vec4 aColor;
attribute vec4 aLocal;
attribute vec4 aShape;
attribute vec2 aTex;
varying vec4 vColor;
varying vec4 vLocal;
varying vec4 vShape;
varying vec2 vTex;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vColor = aColor;
    vLocal = aLocal;
    vShape = aShape;
    vTex = aTex;
}
)";

constexpr const char* kCoverFrag = R"(
precision mediump float;
uniform sampler2D uCover;
varying vec4 vColor;
varying vec4 vLocal;
varying vec4 vShape;
varying vec2 vTex;

float sdRoundBox(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

void main() {
    vec2 p = vLocal.xy;
    vec2 size = vLocal.zw;
    float focusAmt = vShape.z;
    vec3 rgb;
    if (vShape.y > 0.5) {
        rgb = texture2D(uCover, clamp(vTex, 0.0, 1.0)).rgb;
    } else {
        vec2 d = (p - vec2(0.75, 0.25)) * vec2(1.3, 1.0);
        float glow = max(0.0, 1.0 - 1.15 * length(d));
        rgb = mix(vColor.rgb * 0.34, vColor.rgb * 0.95 + vec3(0.10, 0.11, 0.14), glow * glow);
        rgb *= mix(1.08, 0.52, p.y);
    }
    rgb *= mix(0.88, 1.03, focusAmt);
    rgb *= (1.0 - 0.32 * smoothstep(0.68, 1.0, p.y));
    float tl = (1.0 - smoothstep(0.0, 0.48, p.x)) * (1.0 - smoothstep(0.0, 0.34, p.y));
    rgb *= (1.0 - 0.22 * tl);
    float topSheen = 1.0 - smoothstep(0.0, 0.18, p.y);
    rgb += vec3(0.07, 0.075, 0.09) * topSheen * (0.45 + 0.95 * focusAmt);

    float dist = sdRoundBox((p - 0.5) * size, 0.5 * size, vShape.x);
    float alpha = vColor.a * clamp(0.5 - dist, 0.0, 1.0);
    if (focusAmt > 0.005) {
        float rimW = mix(1.0, 2.0, focusAmt);
        float ring = smoothstep(-rimW - 0.6, -rimW + 0.4, dist);
        rgb = mix(rgb, vec3(0.95, 0.97, 1.0), ring * focusAmt * 0.88 * mix(1.0, 0.52, p.y));
    } else if (vShape.w > 0.001) {
        float band = smoothstep(-1.6, -0.6, dist);
        rgb = mix(rgb, vec3(1.0), band * vShape.w);
    }
    gl_FragColor = vec4(rgb, alpha);
}
)";

// Fast branch-light surface shader for Glass, Shadow, Plain, and Image quads.
constexpr const char* kVert = R"(
attribute vec2 aPos;
attribute vec4 aColor;
attribute vec4 aColor2;
attribute vec4 aLocal;
attribute vec4 aShape;
attribute vec4 aBorder;
attribute vec3 aExtra;
varying vec4 vColor;
varying vec4 vColor2;
varying vec4 vBox;
varying vec4 vShape;
varying vec4 vBorder;
varying float vBorderW;
varying vec2 vTex;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vColor = aColor;
    vColor2 = aColor2;
    vBox = aLocal;
    vShape = aShape;
    vBorder = aBorder;
    vBorderW = aExtra.z;
    vTex = (aLocal.xy - 0.5) * aExtra.xy + 0.5;
}
)";

constexpr const char* kFrag = R"(
precision mediump float;
uniform sampler2D uCover;
uniform sampler2D uFrost;
uniform sampler2D uPrior;
uniform sampler2D uPriorHero;
// Inverse viewport, fade fraction, artwork presence.
uniform vec4 uGlass;
// Single-pass opaque hero crossfade: prior aspect scale (xy), prior has tex (z), fade (w).
uniform vec4 uHeroXform;
uniform vec3 uPriorHeroColor;
varying vec4 vColor;
varying vec4 vColor2;
varying vec4 vBox;
varying vec4 vShape;
varying vec4 vBorder;
varying float vBorderW;
varying vec2 vTex;

float sdRoundBox(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

void main() {
    vec2 p = vBox.xy;
    vec2 size = vBox.zw;
    float mode = vShape.y;

    // Mode 4: soft analytical drop shadow
    if (mode > 3.5 && mode < 4.5) {
        float blur = max(vShape.z, 1.0);
        float d = sdRoundBox((p - 0.5) * size, 0.5 * size - blur, vShape.x);
        float s = 1.0 - smoothstep(-blur * 0.15, blur, d);
        gl_FragColor = vec4(vColor.rgb, vColor.a * s * s);
        return;
    }

    vec3 rgb = vColor.rgb;
    float alpha = vColor.a;

    if (mode > 4.5) {
        // Mode 5: crisp flat image (e.g. QR code or transparent title logo — zero vignette/darkening)
        if (vShape.z > 0.5) {
            vec4 texel = texture2D(uCover, clamp(vTex, 0.0, 1.0));
            rgb = texel.rgb;
            alpha = vColor.a * texel.a;
        }
    } else if (mode < 0.5) {
        if (vShape.z > 0.5) {
            float t = vShape.z > 1.5 ? clamp(p.x, 0.0, 1.0) : clamp(p.y, 0.0, 1.0);
            vec4 g = mix(vColor, vColor2, t);
            rgb = g.rgb;
            alpha = g.a;
        }
    } else if (mode < 1.5) {
        vec3 baseBg = vec3(0.0431, 0.0471, 0.0627);
        vec3 currRgb = baseBg;
        if (vShape.z > 0.5) {
            currRgb = texture2D(uCover, clamp(vTex, 0.0, 1.0)).rgb;
        } else {
            // Diffuse ambient illumination for screens without artwork.
            vec2 a = (p - vec2(0.72, 0.26)) * vec2(1.7, 1.4);
            vec2 b = (p - vec2(0.34, 0.58)) * vec2(1.8, 1.6);
            vec2 c = (p - vec2(0.96, 0.64)) * vec2(2.4, 1.8);
            currRgb = baseBg + vec3(0.12,0.22,0.31) * pow(max(0.0,1.0-dot(a,a)),3.0)
                             + vec3(0.16,0.09,0.18) * pow(max(0.0,1.0-dot(b,b)),3.0)
                             + vec3(0.06,0.07,0.16) * pow(max(0.0,1.0-dot(c,c)),3.0);
        }
        if (uHeroXform.w < 0.995) {
            vec3 priorRgb = uPriorHeroColor;
            if (uHeroXform.z > 0.5) {
                vec2 priorTex = (p - 0.5) * uHeroXform.xy + 0.5;
                priorRgb = texture2D(uPriorHero, clamp(priorTex, 0.0, 1.0)).rgb;
            }
            rgb = mix(priorRgb, currRgb, uHeroXform.w);
        } else {
            rgb = currRgb;
        }
        if (vShape.z > 0.5 || (uHeroXform.w < 0.995 && uHeroXform.z > 0.5)) {
            // Silky OLED vignette computed ONCE even during hero crossfades.
            float sx = smoothstep(0.30, 0.69, p.x);
            float leftKeep = mix(0.06, 1.0, sx * sx * (3.0 - 2.0 * sx));
            float sy = 1.0 - smoothstep(0.39, 1.0, p.y);
            float botKeep = mix(0.0, 1.0, sy * sy * (3.0 - 2.0 * sy));
            float topKeep = mix(0.63, 1.0, smoothstep(0.0, 0.25, p.y));
            rgb = mix(baseBg, rgb, leftKeep * botKeep * topKeep);
        }
        gl_FragColor = vec4(rgb, 1.0);
        return;
    } else if (mode > 2.5) {
        // A thin refractive edge, soft transmitted colour and a neutral veil.
        float d = sdRoundBox((p - 0.5) * size, 0.5 * size, vShape.x);
        vec2 uv = gl_FragCoord.xy * uGlass.xy;
        uv.y = 1.0 - uv.y;
        uv += (0.5-p) * vec2(0.04,0.065) * smoothstep(-12.0,0.0,d);
        vec3 light = texture2D(uFrost, uv).rgb;
        if (uGlass.z < 0.995) light = mix(texture2D(uPrior,uv).rgb,light,uGlass.z);
        light *= max(0.0,uGlass.w) * (0.15 + 0.85*smoothstep(0.08,0.68,uv.x));
        float active = step(0.5, vShape.w);
        float white = step(0.9, vColor.g);
        // Keep clear control tints separate from larger, light-absorbing panels.
        vec3 frost = vec3(0.123,0.128,0.142) + 0.34 * light;
        rgb = mix(frost, vColor.rgb, white);
        if (vColor.r > vColor.g + 0.1) rgb += vec3(0.18,0.0,0.01);
        // Ambient backdrops are already diffuse, so let their colour pass
        // through a lighter film. Video is a separate composited plane.
        if (uGlass.w < -0.5) {
            alpha *= mix(0.83,1.0,white);
        } else if (uGlass.w < 0.5 && white < 0.5) {
            rgb += vec3(0.14,0.15,0.17);
            alpha *= 0.34;
        }
        if (active > 0.5) {
            rgb = vec3(0.91,0.94,1.0);
            alpha = vColor.a * (0.26 + 0.055*abs(p.x+p.y-1.0));
        }
        // Opposed highlights taper around the curved contour only.
        float glint = pow(abs(p.x+p.y-1.0), 3.0);
        float edge = smoothstep(-1.85,-0.35,d) * (0.10+0.58*glint+0.14*active);
        rgb = mix(rgb, vec3(1.0), edge);
        alpha = min(1.0, alpha*(1.0+edge*2.6));
    } else {
        // Mode 2: Cover artwork with gentle unfocused calm + Apple TV focus sheen
        float focusAmt = clamp(vShape.w, 0.0, 1.0);
        if (vShape.z > 0.5) {
            rgb = texture2D(uCover, clamp(vTex, 0.0, 1.0)).rgb;
        } else {
            vec2 d = (p - vec2(0.75, 0.25)) * vec2(1.3, 1.0);
            float glow = max(0.0, 1.0 - 1.15 * length(d));
            rgb = mix(vColor.rgb * 0.34, vColor.rgb * 0.95 + vec3(0.10, 0.11, 0.14), glow * glow);
            rgb *= mix(1.08, 0.52, p.y);
        }
        // Subtle 12% ambient dim at rest so the focused card naturally commands attention.
        rgb *= mix(0.88, 1.03, focusAmt);
        // Bottom gradient scrim for crisp Continue Watching progress bar readability.
        rgb *= (1.0 - 0.32 * smoothstep(0.68, 1.0, p.y));
        float tl = (1.0 - smoothstep(0.0, 0.48, p.x)) * (1.0 - smoothstep(0.0, 0.34, p.y));
        rgb *= (1.0 - 0.22 * tl);
        // Subtle Apple TV top-edge specular sheen on focus.
        float topSheen = 1.0 - smoothstep(0.0, 0.18, p.y);
        rgb += vec3(0.07, 0.075, 0.09) * topSheen * (0.45 + 0.95 * focusAmt);
        alpha = vColor.a;
    }

    if (vShape.x > 0.0 || vShape.w > 0.0 || vBorder.a > 0.001) {
        float dist = sdRoundBox((p - 0.5) * size, 0.5 * size, max(vShape.x, 0.0));
        alpha *= clamp(0.5 - dist, 0.0, 1.0);
        if (mode > 1.5 && mode < 2.5 && vShape.w > 0.005) {
            // Refined 2.0px directional specular luminous rim (replaces harsh 3px solid box).
            float focusAmt = clamp(vShape.w, 0.0, 1.0);
            float rimW = mix(1.0, 2.0, focusAmt);
            float ring = smoothstep(-rimW - 0.6, -rimW + 0.4, dist);
            float rimLight = mix(1.0, 0.52, p.y);
            rgb = mix(rgb, vec3(0.95, 0.97, 1.0), ring * focusAmt * 0.88 * rimLight);
        }
        if (mode < 2.5 && vBorder.a > 0.001 && vBorderW > 0.0) {
            float band = smoothstep(-vBorderW - 0.6, -vBorderW + 0.4, dist);
            float rimGain = 1.0;
            rgb = mix(rgb, vBorder.rgb, band * min(1.0, vBorder.a * rimGain));
        }
    }
    gl_FragColor = vec4(rgb, alpha);
}
)";

// Dedicated tiny SDF icon program (only executes on small 18–26 px icon quads!).
constexpr const char* kIconVert = R"(
attribute vec2 aPos;
attribute vec2 aUv;
attribute vec4 aColor;
attribute vec2 aMeta;
varying vec2 vUv;
varying vec4 vColor;
varying vec2 vMeta;
void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vUv = aUv;
    vColor = aColor;
    vMeta = aMeta;
}
)";

constexpr const char* kIconFrag = R"(
precision highp float;
varying vec2 vUv;
varying vec4 vColor;
varying vec2 vMeta;

float sdRoundBox(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float sdSegment(vec2 p, vec2 a, vec2 b) {
    vec2 pa = p - a, ba = b - a;
    float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-5), 0.0, 1.0);
    return length(pa - ba * h);
}

float sdTriangle(vec2 p, vec2 p0, vec2 p1, vec2 p2) {
    vec2 e0 = p1 - p0, e1 = p2 - p1, e2 = p0 - p2;
    vec2 v0 = p - p0, v1 = p - p1, v2 = p - p2;
    vec2 pq0 = v0 - e0 * clamp(dot(v0, e0) / max(dot(e0, e0), 1e-5), 0.0, 1.0);
    vec2 pq1 = v1 - e1 * clamp(dot(v1, e1) / max(dot(e1, e1), 1e-5), 0.0, 1.0);
    vec2 pq2 = v2 - e2 * clamp(dot(v2, e2) / max(dot(e2, e2), 1e-5), 0.0, 1.0);
    float s = sign(e0.x * e2.y - e0.y * e2.x);
    vec2 d = min(min(vec2(dot(pq0, pq0), s * (v0.x * e0.y - v0.y * e0.x)),
                     vec2(dot(pq1, pq1), s * (v1.x * e1.y - v1.y * e1.x))),
                     vec2(dot(pq2, pq2), s * (v2.x * e2.y - v2.y * e2.x)));
    return -sqrt(d.x) * sign(d.y);
}

float iconSdf(vec2 p, float id) {
    float d = 10.0;
    if (abs(id - 1.0) < 0.1) d = sdTriangle(p, vec2(-0.34, -0.52), vec2(-0.34, 0.52), vec2(0.56, 0.0)) - 0.06;
    else if (abs(id - 2.0) < 0.1) d = min(sdRoundBox(p - vec2(-0.28, 0.0), vec2(0.14, 0.46), 0.06), sdRoundBox(p - vec2(0.28, 0.0), vec2(0.14, 0.46), 0.06));
    else if (abs(id - 3.0) < 0.1) d = min(abs(length(p - vec2(-0.10, -0.10)) - 0.38) - 0.095, sdSegment(p, vec2(0.18, 0.18), vec2(0.54, 0.54)) - 0.095);
    else if (abs(id - 4.0) < 0.1) d = min(sdTriangle(p, vec2(-0.56, 0.0), vec2(-0.02, -0.40), vec2(-0.02, 0.40)) - 0.03, sdTriangle(p, vec2(0.02, 0.0), vec2(0.56, -0.40), vec2(0.56, 0.40)) - 0.03);
    else if (abs(id - 5.0) < 0.1) d = min(sdTriangle(p, vec2(-0.56, -0.40), vec2(-0.56, 0.40), vec2(-0.02, 0.0)) - 0.03, sdTriangle(p, vec2(0.02, -0.40), vec2(0.02, 0.40), vec2(0.56, 0.0)) - 0.03);
    else if (abs(id - 6.0) < 0.1) d = min(sdRoundBox(p - vec2(-0.42, 0.0), vec2(0.09, 0.44), 0.04), sdTriangle(p, vec2(-0.24, 0.0), vec2(0.46, -0.44), vec2(0.46, 0.44)) - 0.04);
    else if (abs(id - 7.0) < 0.1) d = min(sdRoundBox(p - vec2(0.42, 0.0), vec2(0.09, 0.44), 0.04), sdTriangle(p, vec2(-0.46, -0.44), vec2(-0.46, 0.44), vec2(0.24, 0.0)) - 0.04);
    else if (abs(id - 8.0) < 0.1) {
        float l = min(min(sdSegment(p, vec2(-0.20, -0.36), vec2(0.52, -0.36)), sdSegment(p, vec2(-0.20, 0.0), vec2(0.52, 0.0))), sdSegment(p, vec2(-0.20, 0.36), vec2(0.52, 0.36))) - 0.075;
        float dt = min(min(length(p - vec2(-0.48, -0.36)), length(p - vec2(-0.48, 0.0))), length(p - vec2(-0.48, 0.36))) - 0.09;
        d = min(l, dt);
    } else if (abs(id - 9.0) < 0.1) {
        float body = sdRoundBox(p - vec2(-0.38, 0.0), vec2(0.14, 0.22), 0.04);
        float cone = sdTriangle(p, vec2(-0.42, 0.0), vec2(0.06, -0.46), vec2(0.06, 0.46)) - 0.03;
        float w1 = max(abs(length(p - vec2(0.06, 0.0)) - 0.26) - 0.065, -(p.x - 0.16));
        float w2 = max(abs(length(p - vec2(0.06, 0.0)) - 0.48) - 0.065, -(p.x - 0.26));
        d = min(min(body, cone), min(w1, w2));
    } else if (abs(id - 10.0) < 0.1) {
        d = min(abs(sdRoundBox(p, vec2(0.60, 0.44), 0.14)) - 0.07,
                min(sdSegment(p, vec2(-0.34, 0.02), vec2(0.34, 0.02)) - 0.055,
                    sdSegment(p, vec2(-0.34, 0.20), vec2(0.12, 0.20)) - 0.055));
    } else if (abs(id - 11.0) < 0.1) {
        vec2 pr = mat2(0.7071, -0.7071, 0.7071, 0.7071) * p;
        d = max(min(abs(length(p) - 0.32) - 0.12,
                    min(min(sdRoundBox(p, vec2(0.56, 0.12), 0.04), sdRoundBox(p, vec2(0.12, 0.56), 0.04)),
                        min(sdRoundBox(pr, vec2(0.56, 0.11), 0.04), sdRoundBox(pr, vec2(0.11, 0.56), 0.04)))),
                0.19 - length(p));
    } else if (abs(id - 12.0) < 0.1) d = min(sdSegment(p, vec2(-0.46, 0.04), vec2(-0.12, 0.38)), sdSegment(p, vec2(-0.12, 0.38), vec2(0.50, -0.34))) - 0.10;
    else if (abs(id - 13.0) < 0.1) d = min(sdSegment(p, vec2(-0.46, 0.0), vec2(0.46, 0.0)), sdSegment(p, vec2(0.0, -0.46), vec2(0.0, 0.46))) - 0.095;
    else if (abs(id - 14.0) < 0.1) d = min(sdSegment(p, vec2(0.24, -0.46), vec2(-0.26, 0.0)), sdSegment(p, vec2(-0.26, 0.0), vec2(0.24, 0.46))) - 0.10;
    else if (abs(id - 15.0) < 0.1) {
        float arc = abs(length(p) - 0.40) - 0.085;
        if (p.x < -0.05 && p.y < -0.05) arc = max(arc, -(p.y + 0.05));
        d = min(min(arc, sdTriangle(p, vec2(-0.24, -0.38), vec2(0.16, -0.60), vec2(0.16, -0.16)) - 0.02),
                sdRoundBox(p - vec2(-0.42, 0.0), vec2(0.075, 0.30), 0.03));
    } else if (abs(id - 16.0) < 0.1) {
        float front = abs(sdRoundBox(p - vec2(-0.10, 0.10), vec2(0.42, 0.30), 0.08)) - 0.065;
        float back1 = max(abs(sdRoundBox(p - vec2(0.04, -0.04), vec2(0.42, 0.30), 0.08)) - 0.055, -sdRoundBox(p - vec2(-0.10, 0.10), vec2(0.46, 0.34), 0.08));
        d = min(front, back1);
    } else if (abs(id - 17.0) < 0.1) {
        float roof = min(sdSegment(p, vec2(-0.56, 0.02), vec2(0.0, -0.48)), sdSegment(p, vec2(0.0, -0.48), vec2(0.56, 0.02))) - 0.085;
        d = min(roof, max(sdRoundBox(p - vec2(0.0, 0.22), vec2(0.38, 0.30), 0.06), -sdRoundBox(p - vec2(0.0, 0.36), vec2(0.12, 0.18), 0.04)));
    } else if (abs(id - 18.0) < 0.1) d = min(sdRoundBox(p - vec2(0.0, 0.10), vec2(0.52, 0.34), 0.10), sdRoundBox(p - vec2(-0.24, -0.24), vec2(0.26, 0.12), 0.07));
    else if (abs(id - 19.0) < 0.1) d = min(sdSegment(p, vec2(-0.36, -0.36), vec2(0.36, 0.36)), sdSegment(p, vec2(0.36, -0.36), vec2(-0.36, 0.36))) - 0.09;
    else if (abs(id - 20.0) < 0.1) d = min(sdSegment(p, vec2(-0.46, 0.0), vec2(0.46, 0.0)), min(sdSegment(p, vec2(-0.46, 0.0), vec2(-0.12, -0.34)), sdSegment(p, vec2(-0.46, 0.0), vec2(-0.12, 0.34)))) - 0.08;
    else if (abs(id - 21.0) < 0.1) d = min(sdSegment(p, vec2(-0.56, 0.22), vec2(0.56, 0.22)), min(sdSegment(p, vec2(-0.56, 0.22), vec2(-0.56, -0.02)), sdSegment(p, vec2(0.56, 0.22), vec2(0.56, -0.02)))) - 0.075;
    else if (abs(id - 22.0) < 0.1) d = min(sdSegment(p, vec2(-0.22, -0.44), vec2(0.24, 0.0)), sdSegment(p, vec2(0.24, 0.0), vec2(-0.22, 0.44))) - 0.10;
    else if (abs(id - 23.0) < 0.1) d = min(abs(sdRoundBox(p, vec2(0.58, 0.40), 0.14)) - 0.085, sdTriangle(p, vec2(-0.14, -0.18), vec2(-0.14, 0.18), vec2(0.20, 0.0)) - 0.03);
    else if (abs(id - 24.0) < 0.1) {
        float cap = sdRoundBox(p - vec2(0.0, -0.22), vec2(0.20, 0.34), 0.20);
        float arc = max(abs(length(p - vec2(0.0, -0.08)) - 0.38) - 0.07, -(p.y + 0.08));
        float stem = sdSegment(p, vec2(0.0, 0.30), vec2(0.0, 0.58)) - 0.065;
        float base = sdSegment(p, vec2(-0.24, 0.58), vec2(0.24, 0.58)) - 0.065;
        d = min(min(cap, arc), min(stem, base));
    }
    return d;
}

void main() {
    vec2 ip = (vUv - 0.5) * 2.0;
    float aa = 2.0 / max(vMeta.y, 1.0);
    float d = iconSdf(ip, vMeta.x);
    gl_FragColor = vec4(vColor.rgb, vColor.a * clamp(0.5 - d / max(aa, 0.001), 0.0, 1.0));
}
)";

// Fallback low-pass copy when an image did not precompute its frost map on the
// background decode worker thread.
std::shared_ptr<const ui::Image> frostMap(const ui::Image* art) {
    if (art && art->frost) return art->frost;
    constexpr int w = 48, h = 27;
    auto image = std::make_shared<ui::Image>();
    image->width = w;
    image->height = h;
    image->rgba.resize(size_t(w) * h * 4, 255);
    const bool hasRgba =
        art && art->width > 0 && art->height > 0 &&
        art->rgba.size() == size_t(art->width) * art->height * 4;
    const bool hasRgb =
        !hasRgba && art && art->width > 0 && art->height > 0 &&
        art->rgb.size() == size_t(art->width) * art->height * 3;
    if (!hasRgba && !hasRgb) return image;
    const uint8_t* src = hasRgba ? art->rgba.data() : art->rgb.data();
    const int stride = hasRgba ? 4 : 3;
    std::array<int, w * h * 3> samples{};
    for (int y = 0; y < 4 * h; ++y) {
        const int iy = (2 * y + 1) * art->height / (8 * h);
        for (int x = 0; x < 4 * w; ++x) {
            const int ix = (2 * x + 1) * art->width / (8 * w);
            const size_t srcIdx = (size_t(iy) * art->width + ix) * stride;
            for (int c = 0; c < 3; ++c)
                samples[3 * (y / 4 * w + x / 4) + c] += src[srcIdx + c];
        }
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            for (int c = 0; c < 3; ++c) {
                int sum = 0;
                for (int j = -1; j <= 1; ++j) {
                    const int row = std::clamp(y + j, 0, h - 1) * w;
                    for (int i = -1; i <= 1; ++i)
                        sum += samples[3 * (row + std::clamp(x + i, 0, w - 1)) + c] *
                               (i == 0 ? 2 : 1) * (j == 0 ? 2 : 1);
                }
                image->rgba[(size_t(y) * w + x) * 4 + c] = static_cast<uint8_t>(sum / 256);
            }
            image->rgba[(size_t(y) * w + x) * 4 + 3] = 255;
        }
    }
    return image;
}

} // namespace

GlesShellPainter::~GlesShellPainter() {
    for (auto& t : textures_) glDeleteTextures(1, &t.name);
    for (auto& p : pendingUploads_) glDeleteTextures(1, &p.name);
    if (vbo_) glDeleteBuffers(1, &vbo_);
    if (program_) glDeleteProgram(program_);
    if (heroProgram_) glDeleteProgram(heroProgram_);
    if (coverProgram_) glDeleteProgram(coverProgram_);
    if (iconProgram_) glDeleteProgram(iconProgram_);
}

bool GlesShellPainter::init() {
    if (program_ && heroProgram_ && coverProgram_ && iconProgram_ && vbo_) return true;
    if (!vbo_) {
        glGenBuffers(1, &vbo_);
        if (!vbo_) return false;
    }
    if (!program_) {
        program_ = linkProgram(kVert, kFrag, {
            {0, "aPos"}, {1, "aColor"}, {2, "aColor2"},
            {3, "aLocal"}, {4, "aShape"}, {5, "aBorder"}, {6, "aExtra"},
        });
        if (!program_) return false;
        coverUniform_ = glGetUniformLocation(program_, "uCover");
        glUseProgram(program_);
        glUniform1i(glGetUniformLocation(program_, "uFrost"), 1);
        glUniform1i(glGetUniformLocation(program_, "uPrior"), 2);
        glassUniform_ = glGetUniformLocation(program_, "uGlass");
    }
    if (!heroProgram_) {
        heroProgram_ = linkProgram(kHeroVert, kHeroFrag, {{0, "aPos"}, {1, "aUv"}});
        if (!heroProgram_) return false;
        glUseProgram(heroProgram_);
        heroCurrTexUniform_ = glGetUniformLocation(heroProgram_, "uCurrHero");
        heroPriorTexUniform_ = glGetUniformLocation(heroProgram_, "uPriorHero");
        heroCurrXformUniform_ = glGetUniformLocation(heroProgram_, "uCurrAspect");
        heroPriorXformUniform_ = glGetUniformLocation(heroProgram_, "uPriorAspect");
        heroCurrColorUniform_ = glGetUniformLocation(heroProgram_, "uCurrColor");
        heroPriorColorUniform_ = glGetUniformLocation(heroProgram_, "uPriorColor");
        heroFlagsUniform_ = glGetUniformLocation(heroProgram_, "uHeroFlags");
        if (heroCurrTexUniform_ >= 0) glUniform1i(heroCurrTexUniform_, 0);
        if (heroPriorTexUniform_ >= 0) glUniform1i(heroPriorTexUniform_, 3);
    }
    if (!coverProgram_) {
        coverProgram_ = linkProgram(kCoverVert, kCoverFrag, {
            {0, "aPos"}, {1, "aColor"}, {2, "aLocal"}, {3, "aShape"}, {4, "aTex"},
        });
        if (!coverProgram_) return false;
        glUseProgram(coverProgram_);
        coverTexUniform_ = glGetUniformLocation(coverProgram_, "uCover");
        if (coverTexUniform_ >= 0) glUniform1i(coverTexUniform_, 0);
    }
    if (!iconProgram_) {
        iconProgram_ = linkProgram(kIconVert, kIconFrag, {
            {0, "aPos"}, {1, "aUv"}, {2, "aColor"}, {3, "aMeta"},
        });
        if (!iconProgram_) return false;
    }
    return true;
}

unsigned GlesShellPainter::texture(const std::shared_ptr<const ui::Image>& image, int& uploadsLeft) {
    if (!image) return 0;
    for (const auto& t : textures_)
        if (t.owner.lock() == image) return t.name;
    if (uploadsLeft <= 0 || image->width <= 0 || image->height <= 0) return 0;
    const size_t pixels = size_t(image->width) * size_t(image->height);
    const bool hasRgba = image->rgba.size() == pixels * 4;
    const bool hasRgb = !hasRgba && image->rgb.size() == pixels * 3;
    if (!hasRgba && !hasRgb) return 0;
    // Large hero backdrops (>400k pixels) upload in bounded 256-row stripes
    // via glTexSubImage2D across 2-3 frames (~1.2 MB/frame ≈ 1.5 ms on Mali)
    // so no single frame ever stalls on a synchronous multi-MB texture upload.
    if (pixels > 400'000) {
        constexpr int kStripeRows = 256;
        uploadsLeft = std::max(0, uploadsLeft - 1);
        auto it = std::find_if(pendingUploads_.begin(), pendingUploads_.end(),
                               [&](const PendingUpload& p) { return p.owner.lock() == image; });
        if (it == pendingUploads_.end()) {
            unsigned name = 0;
            glGenTextures(1, &name);
            if (!name) return 0;
            glBindTexture(GL_TEXTURE_2D, name);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            const GLenum fmt = hasRgba ? GL_RGBA : GL_RGB;
            glPixelStorei(GL_UNPACK_ALIGNMENT, hasRgba ? 4 : 1);
            glTexImage2D(GL_TEXTURE_2D, 0, fmt, image->width, image->height, 0, fmt,
                         GL_UNSIGNED_BYTE, nullptr);
            if (glGetError() != GL_NO_ERROR) {
                glDeleteTextures(1, &name);
                return 0;
            }
            pendingUploads_.push_back({image, name, 0, image->width, image->height, hasRgba});
            it = std::prev(pendingUploads_.end());
        }
        const int y0 = it->nextRow;
        const int rows = std::min(kStripeRows, it->height - y0);
        if (rows > 0) {
            glBindTexture(GL_TEXTURE_2D, it->name);
            const GLenum fmt = it->hasRgba ? GL_RGBA : GL_RGB;
            const size_t stride = size_t(it->width) * (it->hasRgba ? 4u : 3u);
            const uint8_t* src = (it->hasRgba ? image->rgba.data() : image->rgb.data()) +
                                 size_t(y0) * stride;
            glPixelStorei(GL_UNPACK_ALIGNMENT, it->hasRgba ? 4 : 1);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, it->width, rows, fmt, GL_UNSIGNED_BYTE, src);
            if (glGetError() != GL_NO_ERROR) {
                glDeleteTextures(1, &it->name);
                pendingUploads_.erase(it);
                return 0;
            }
            it->nextRow = y0 + rows;
        }
        if (it->nextRow >= it->height) {
            const unsigned ready = it->name;
            textures_.push_back({image, ready});
            pendingUploads_.erase(it);
            return ready;
        }
        return 0; // still streaming stripes; caller holds current hero seamlessly
    }
    uploadsLeft = std::max(0, uploadsLeft - 1);
    unsigned name = 0;
    glGenTextures(1, &name);
    if (!name) return 0;
    glBindTexture(GL_TEXTURE_2D, name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (hasRgba) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, image->width, image->height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, image->rgba.data());
    } else {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, image->width, image->height, 0, GL_RGB,
                     GL_UNSIGNED_BYTE, image->rgb.data());
    }
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &name);
        return 0;
    }
    textures_.push_back({image, name});
    return name;
}

void GlesShellPainter::draw(int width, int height, std::span<const ui::PaintRect> paint) {
    if (width <= 0 || height <= 0 || !init()) return;
    std::erase_if(textures_, [](const Texture& t) {
        if (!t.owner.expired()) return false;
        glDeleteTextures(1, &t.name);
        return true;
    });
    std::erase_if(pendingUploads_, [](const PendingUpload& p) {
        if (!p.owner.expired()) return false;
        glDeleteTextures(1, &p.name);
        return true;
    });
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_DITHER);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    enum class ActiveProg { Surface, Cover, Icon, Hero };
    ActiveProg activeProg = ActiveProg::Surface;
    auto bindProg = [&](ActiveProg next) {
        if (activeProg == next) return;
        auto attribCount = [](ActiveProg p) {
            switch (p) {
                case ActiveProg::Surface: return 7;
                case ActiveProg::Cover: return 5;
                case ActiveProg::Icon: return 4;
                case ActiveProg::Hero: return 2;
            }
            return 7;
        };
        const int curN = attribCount(activeProg);
        const int nextN = attribCount(next);
        for (int i = nextN; i < curN; ++i) glDisableVertexAttribArray(i);
        for (int i = curN; i < nextN; ++i) glEnableVertexAttribArray(i);
        switch (next) {
            case ActiveProg::Surface: glUseProgram(program_); break;
            case ActiveProg::Cover: glUseProgram(coverProgram_); break;
            case ActiveProg::Icon: glUseProgram(iconProgram_); break;
            case ActiveProg::Hero: glUseProgram(heroProgram_); break;
        }
        activeProg = next;
    };

    glUseProgram(program_);
    glActiveTexture(GL_TEXTURE0);
    glUniform4f(glassUniform_, 1.f/width, 1.f/height, 1.f, -1.f);
    if (coverUniform_ >= 0) glUniform1i(coverUniform_, 0);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    for (int i = 0; i < 7; ++i) glEnableVertexAttribArray(i);
    vertices_.clear();
    vertices_.reserve(paint.size() * 12);
    coverVertices_.clear();
    coverVertices_.reserve(paint.size() * 6);
    iconVertices_.clear();
    unsigned current = 0;
    unsigned currentCover = 0;
    int uploadsLeft = 2; // 1 hero backdrop OR 2 small posters per frame (zero hitching)

    auto flush = [&] {
        if (vertices_.empty()) return;
        bindProg(ActiveProg::Surface);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, current);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(vertices_.size() * sizeof(vertices_[0])),
                     vertices_.data(), GL_STREAM_DRAW);
        const auto attr = [&](int slot, int count, std::size_t offsetFloats) {
            glVertexAttribPointer(slot, count, GL_FLOAT, GL_FALSE, sizeof(vertices_[0]),
                                  reinterpret_cast<const void*>(offsetFloats * sizeof(float)));
        };
        attr(0, 2, 0);
        attr(1, 4, 2);
        attr(2, 4, 6);
        attr(3, 4, 10);
        attr(4, 4, 14);
        attr(5, 4, 18);
        attr(6, 3, 22);
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices_.size()));
        vertices_.clear();
    };

    auto flushCovers = [&] {
        if (coverVertices_.empty()) return;
        bindProg(ActiveProg::Cover);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, currentCover);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(coverVertices_.size() * sizeof(coverVertices_[0])),
                     coverVertices_.data(), GL_STREAM_DRAW);
        const auto cattr = [&](int slot, int count, std::size_t offsetFloats) {
            glVertexAttribPointer(slot, count, GL_FLOAT, GL_FALSE, sizeof(coverVertices_[0]),
                                  reinterpret_cast<const void*>(offsetFloats * sizeof(float)));
        };
        cattr(0, 2, 0);
        cattr(1, 4, 2);
        cattr(2, 4, 6);
        cattr(3, 4, 10);
        cattr(4, 2, 14);
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(coverVertices_.size()));
        coverVertices_.clear();
    };

    const auto emitQuad = [&](float x, float y, float w, float h, float fullH,
                              const std::array<float, 4>& c1, const std::array<float, 4>& c2,
                              float radius, float mode, float sub, float stroke,
                              const std::array<float, 4>& border, float bw,
                              float ax, float ay) {
        const auto push = [&](float u, float v) {
            vertices_.push_back({
                -1.0f + 2.0f * (x + u * w) / width,
                1.0f - 2.0f * (y + v * h) / height,
                c1[0], c1[1], c1[2], c1[3],
                c2[0], c2[1], c2[2], c2[3],
                u, v * h / fullH, w, fullH,
                radius, mode, sub, stroke,
                border[0], border[1], border[2], border[3],
                ax, ay, bw,
            });
        };
        push(0, 0); push(1, 0); push(0, 1);
        push(1, 0); push(1, 1); push(0, 1);
    };

    auto flushIcons = [&] {
        if (iconVertices_.empty()) return;
        bindProg(ActiveProg::Icon);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(iconVertices_.size() * sizeof(iconVertices_[0])),
                     iconVertices_.data(), GL_STREAM_DRAW);
        const auto iattr = [&](int slot, int count, std::size_t offsetFloats) {
            glVertexAttribPointer(slot, count, GL_FLOAT, GL_FALSE, sizeof(iconVertices_[0]),
                                  reinterpret_cast<const void*>(offsetFloats * sizeof(float)));
        };
        iattr(0, 2, 0);
        iattr(1, 2, 2);
        iattr(2, 4, 4);
        iattr(3, 2, 8);
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(iconVertices_.size()));
        iconVertices_.clear();
    };

    for (const auto& r : paint) {
        const auto& b = r.rect;
        const float rx = r.useFloatRect ? r.fx : float(b.x);
        const float ry = r.useFloatRect ? r.fy : float(b.y);
        const float rw = r.useFloatRect ? r.fw : float(b.w);
        const float rh = r.useFloatRect ? r.fh : float(b.h);
        if (rw <= 0.0f || rh <= 0.0f) continue;

        if (r.icon != ui::IconKind::None) {
            flush();
            flushCovers();
            const float x = rx, y = ry, w = rw, h = rh;
            const float id = float(static_cast<int>(r.icon));
            const float md = std::min(rw, rh);
            const float cr = r.iconColor.r / 255.0f, cg = r.iconColor.g / 255.0f,
                        cb = r.iconColor.b / 255.0f, ca = r.iconAlpha / 255.0f;
            const auto ipush = [&](float u, float v) {
                iconVertices_.push_back({
                    -1.0f + 2.0f * (x + u * w) / width,
                    1.0f - 2.0f * (y + v * h) / height,
                    u, v, cr, cg, cb, ca, id, md, 0.0f,
                });
            };
            ipush(0, 0); ipush(1, 0); ipush(0, 1);
            ipush(1, 0); ipush(1, 1); ipush(0, 1);
            continue;
        }
        if (!iconVertices_.empty()) flushIcons();

        if (r.shadowSize > 0.0f && r.shadowAlpha > 0) {
            flushCovers();
            if (current != 0) { flush(); current = 0; }
            const float pad = r.shadowSize;
            const std::array<float, 4> sc{0.0f, 0.0f, 0.0f, r.shadowAlpha / 255.0f};
            emitQuad(rx - pad, ry - pad + r.shadowOffsetY, rw + 2.0f * pad, rh + 2.0f * pad,
                     rh + 2.0f * pad, sc, sc, float(r.radius), 4.0f, pad, 0.0f,
                     {0, 0, 0, 0}, 0.0f, 1.0f, 1.0f);
        }

        if (r.decoration == ui::Decoration::Hero) {
            flush();
            flushCovers();
            const auto now = std::chrono::steady_clock::now();
            constexpr float kHeroFadeMs = 300.0f;
            // Stream large hero textures across 2-3 frames via striped
            // glTexSubImage2D before switching currHeroImage_ so neither upload
            // latency nor decode latency ever flashes dark or drops a frame.
            unsigned incomingTex = 0;
            bool incomingStreaming = false;
            if (r.image && r.image != currHeroImage_) {
                glActiveTexture(GL_TEXTURE0);
                incomingTex = texture(r.image, uploadsLeft);
                if (incomingTex == 0) incomingStreaming = true;
            }
            const bool holdCurrent =
                hasHeroState_ && currHeroImage_ && (r.artworkPending || incomingStreaming);
            const std::shared_ptr<const ui::Image>& targetImage =
                holdCurrent ? currHeroImage_ : r.image;
            const ui::Rgb targetColor = holdCurrent ? currHeroColor_ : r.color;
            const bool heroChanged = !hasHeroState_ || targetImage != currHeroImage_ ||
                                     (!targetImage && !(targetColor == currHeroColor_));
            if (heroChanged) {
                if (hasHeroState_ && !ui::theme::reducedMotion()) {
                    prevHeroImage_ = currHeroImage_;
                    prevHeroColor_ = currHeroColor_;
                    heroFadeStart_ = now;
                } else {
                    prevHeroImage_.reset();
                }
                previousFrost_ = std::move(frost_);
                frost_ = frostMap(targetImage.get());
                currHeroImage_ = targetImage;
                currHeroColor_ = targetColor;
                hasHeroState_ = true;
            }
            float fadeAlpha = 1.0f;
            if (!ui::theme::reducedMotion() && (prevHeroImage_ || heroFadeStart_.time_since_epoch().count() > 0)) {
                const float elapsedMs = std::chrono::duration<float, std::milli>(now - heroFadeStart_).count();
                if (elapsedMs < kHeroFadeMs) {
                    const float t = std::clamp(elapsedMs / kHeroFadeMs, 0.0f, 1.0f);
                    const float u = 1.0f - t;
                    fadeAlpha = 1.0f - u * u * u;
                } else {
                    prevHeroImage_.reset();
                    heroFadeStart_ = {};
                }
            }
            const float h = std::max(rh, float(r.fullHeight));
            if (fadeAlpha >= 0.995f) previousFrost_.reset();
            int mapsLeft = 2;
            glActiveTexture(GL_TEXTURE1);
            const unsigned map = texture(frost_, mapsLeft);
            glBindTexture(GL_TEXTURE_2D, map);
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, previousFrost_ ? texture(previousFrost_, mapsLeft) : map);
            unsigned prevTex = 0;
            float prevAx = 1.0f, prevAy = 1.0f;
            if (fadeAlpha < 0.995f) {
                prevTex = texture(prevHeroImage_, uploadsLeft);
                const float prevAspect =
                    prevTex ? rw * float(prevHeroImage_->height) / (h * prevHeroImage_->width) : 1.0f;
                prevAx = std::min(prevAspect, 1.0f);
                prevAy = std::min(1.0f / prevAspect, 1.0f);
            }
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, prevTex);
            glActiveTexture(GL_TEXTURE0);
            bindProg(ActiveProg::Surface);
            glUniform4f(glassUniform_, 1.f / width, 1.f / height, fadeAlpha, targetImage ? 1.f : 0.f);
            const unsigned tex =
                (incomingTex && targetImage == r.image) ? incomingTex
                                                        : texture(targetImage, uploadsLeft);
            glBindTexture(GL_TEXTURE_2D, tex);
            const float aspect = tex ? rw * float(targetImage->height) / (h * targetImage->width) : 1.0f;
            const float currAx = std::min(aspect, 1.0f);
            const float currAy = std::min(1.0f / aspect, 1.0f);
            const float vignetteOn =
                (tex || (fadeAlpha < 0.995f && prevTex)) ? 1.0f : 0.0f;

            // Dedicated ultra-lean opaque Hero pass (4 floats/vert, zero SDF/glass branches).
            bindProg(ActiveProg::Hero);
            if (heroCurrXformUniform_ >= 0) glUniform2f(heroCurrXformUniform_, currAx, currAy);
            if (heroPriorXformUniform_ >= 0) glUniform2f(heroPriorXformUniform_, prevAx, prevAy);
            if (heroCurrColorUniform_ >= 0)
                glUniform3f(heroCurrColorUniform_, targetColor.r / 255.0f, targetColor.g / 255.0f,
                            targetColor.b / 255.0f);
            if (heroPriorColorUniform_ >= 0)
                glUniform3f(heroPriorColorUniform_, prevHeroColor_.r / 255.0f,
                            prevHeroColor_.g / 255.0f, prevHeroColor_.b / 255.0f);
            if (heroFlagsUniform_ >= 0)
                glUniform4f(heroFlagsUniform_, tex ? 1.0f : 0.0f, prevTex ? 1.0f : 0.0f,
                            fadeAlpha, vignetteOn);
            const float x0 = -1.0f + 2.0f * rx / width;
            const float x1 = -1.0f + 2.0f * (rx + rw) / width;
            const float y0 = 1.0f - 2.0f * ry / height;
            const float y1 = 1.0f - 2.0f * (ry + rh) / height;
            const float v1 = rh / h;
            const float hverts[16] = {
                x0, y0, 0.0f, 0.0f,
                x1, y0, 1.0f, 0.0f,
                x0, y1, 0.0f, v1,
                x1, y1, 1.0f, v1,
            };
            glDisable(GL_BLEND);
            glBufferData(GL_ARRAY_BUFFER, sizeof(hverts), hverts, GL_STREAM_DRAW);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                                  reinterpret_cast<const void*>(2 * sizeof(float)));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glEnable(GL_BLEND);
            current = tex;
            continue;
        }

        if (r.decoration == ui::Decoration::Cover) {
            flush();
            const unsigned tex = texture(r.image, uploadsLeft);
            if (tex != currentCover) {
                flushCovers();
                currentCover = tex;
            }
            const float h = std::max(rh, float(r.fullHeight));
            const float aspect = tex ? rw * float(r.image->height) / (h * r.image->width) : 1.0f;
            const float ax = std::min(aspect, 1.0f);
            const float ay = std::min(1.0f / aspect, 1.0f);
            const float focusAmt =
                std::clamp(r.focusAmount > 0.0f ? r.focusAmount : (r.stroke > 0 ? 1.0f : 0.0f),
                           0.0f, 1.0f);
            const float cr = r.color.r / 255.0f, cg = r.color.g / 255.0f,
                        cb = r.color.b / 255.0f, ca = r.alpha / 255.0f;
            const float ba = r.borderAlpha / 255.0f;
            const float rad = float(r.radius);
            const float hasT = tex ? 1.0f : 0.0f;
            const auto cpush = [&](float u, float v) {
                const float lv = v * rh / h;
                coverVertices_.push_back({
                    -1.0f + 2.0f * (rx + u * rw) / width,
                    1.0f - 2.0f * (ry + v * rh) / height,
                    cr, cg, cb, ca,
                    u, lv, rw, h,
                    rad, hasT, focusAmt, ba,
                    (u - 0.5f) * ax + 0.5f, (lv - 0.5f) * ay + 0.5f,
                });
            };
            cpush(0, 0); cpush(1, 0); cpush(0, 1);
            cpush(1, 0); cpush(1, 1); cpush(0, 1);
            continue;
        }

        flushCovers();
        const unsigned tex = texture(r.image, uploadsLeft);
        if (tex != current) { flush(); current = tex; }
        const float h = std::max(rh, float(r.fullHeight));
        const float aspect = tex ? rw * float(r.image->height) / (h * r.image->width) : 1.0f;
        const float mode = r.decoration == ui::Decoration::Glass && !ui::theme::highContrast() ? 3.0f
                           : r.decoration == ui::Decoration::Image ? 5.0f
                                                                   : 0.0f;
        float sub = 0.0f;
        if (mode > 4.5f) sub = tex ? 1.0f : 0.0f;
        else sub = r.gradient == ui::GradientDir::Vertical     ? 1.0f
                   : r.gradient == ui::GradientDir::Horizontal ? 2.0f
                                                               : 0.0f;
        const float shapeW = r.decoration == ui::Decoration::Glass
                                 ? (r.focusAmount > 0.0f ? r.focusAmount : (r.stroke > 0 ? 1.0f : 0.0f))
                                 : float(r.stroke);
        const std::array<float, 4> c1{r.color.r / 255.0f, r.color.g / 255.0f,
                                      r.color.b / 255.0f, r.alpha / 255.0f};
        const std::array<float, 4> c2{r.color2.r / 255.0f, r.color2.g / 255.0f,
                                      r.color2.b / 255.0f, r.alpha2 / 255.0f};
        const std::array<float, 4> border{r.borderColor.r / 255.0f, r.borderColor.g / 255.0f,
                                          r.borderColor.b / 255.0f, r.borderAlpha / 255.0f};
        emitQuad(rx, ry, rw, rh, h,
                 c1, c2, float(r.radius), mode, sub, shapeW,
                 border, r.borderWidth, std::min(aspect, 1.0f), std::min(1.0f / aspect, 1.0f));
    }
    flush();
    flushCovers();
    if (!iconVertices_.empty()) flushIcons();
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    for (int i = 0; i < 7; ++i) glDisableVertexAttribArray(i);
}

bool readGlesFramePng(int width, int height, std::string& pngOut) {
    if (width <= 0 || height <= 0) return false;
    glFinish();
    std::vector<uint8_t> bottomUp((size_t)width * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, bottomUp.data());
    if (glGetError() != GL_NO_ERROR) return false;
    std::vector<uint8_t> topDown(bottomUp.size());
    const size_t stride = (size_t)width * 4;
    for (int y = 0; y < height; ++y)
        std::memcpy(&topDown[(size_t)y * stride], &bottomUp[(size_t)(height - 1 - y) * stride],
                    stride);
    pngOut = encodePng(topDown, width, height);
    return !pngOut.empty();
}

} // namespace platform
