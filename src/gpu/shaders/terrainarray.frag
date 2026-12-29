#version 440
#extension GL_GOOGLE_include_directive : enable
// GLES mediump overflows world coordinates and regionHash.
precision highp float;
precision highp int;
layout(location = 0) in vec2 v_texcoord;
layout(location = 0) out vec4 fragColor;

#include "terrain_common.glsl"
#include "terrain_material.glsl"
#include "terrain_lighting.glsl"
#include "terrain_outline.glsl"

void main() {
    vec2 world = uView.xy + v_texcoord * uView.zw;
    if (uTint.w > 0.5) {
        // Diagnostic overlay: enabled by uVoidOptions.w from Settings.
        if (uVoidOptions.w > 0.5) {
            if (any(lessThanEqual(uOverviewRect.zw, vec2(0.0)))) {
                fragColor = vec4(1.0, 0.5, 0.0, 1.0);
                return;
            }
            vec2 ouv = (world - uOverviewRect.xy) / uOverviewRect.zw;
            if (any(lessThan(ouv, vec2(0.0))) || any(greaterThanEqual(ouv, vec2(1.0)))) {
                fragColor = vec4(0.6, 0.0, 0.6, 1.0);
                return;
            }
            vec4 ov = textureLod(uOverview, ouv, 0.0);
            if (ov.a < 0.5) {
                fragColor = vec4(1.0);
                return;
            }
            fragColor = vec4(ov.rgb, 1.0);
            return;
        }
        fragColor = overviewOrEmpty(world);
        return;
    }

    int lod;
    vec3 address;
    vec4 color;
    vec2 heights;
    float metadata;
    int flags;
    int state = terrainSample(world, lod, address, color, heights, metadata, flags);
    if (state != TILE_RESIDENT || (flags & MISSING_CHUNK) != 0) {
        // Diagnostic overlay: color-code why the GPU rejected the terrain sample.
        if (uVoidOptions.w > 0.5) {
            int desired = int(uParams.z + 0.5);
            float tw = max(uParams.x, 1.0) * exp2(float(desired));
            vec2 tc = floor(world / tw);
            ivec2 vc = ivec2(tc) & ivec2(int(uParams.y) - 1);
            vec4 entry = texelFetch(uPageTable, ivec3(vc, desired), 0);
            int fl = int(floor(entry.b * 255.0 + 0.5));
            int code;
            if ((fl & 0x80) == 0) {
                code = 1;
            } else if (((uint(fl & 0x3F) << 8) | uint(floor(entry.a * 255.0 + 0.5))) != regionHash(ivec2(tc))) {
                code = 2;
            } else if ((fl & 0x40) != 0) {
                code = 3;
            } else {
                int ly = int(floor(entry.r * 255.0 + 0.5)) + int(floor(entry.g * 255.0 + 0.5)) * 256;
                vec3 ad = vec3(fract(world / tw), float(ly));
                vec2 dh;
                float dm;
                int df;
                code = (textureLod(uColor, ad, 0.0).a <= 0.0) ? 4 : (readSurface(ad, dh, dm, df) ? 6 : 5);
            }
            vec3 dc = code == 1 ? vec3(1.0, 0.0, 0.0) :
                      code == 2 ? vec3(0.0, 1.0, 0.0) :
                      code == 3 ? vec3(0.0, 0.0, 1.0) :
                      code == 4 ? vec3(1.0, 1.0, 0.0) :
                      code == 5 ? vec3(1.0, 0.0, 1.0) : vec3(0.0, 1.0, 1.0);
            fragColor = vec4(dc, 1.0);
            return;
        }
        fragColor = vec4(withTerrainOutline(emptyColor(world), world), 1.0) * uChecker.a;
        return;
    }
    vec3 background = uVoidOptions.x > 0.5 ? emptyColor(world) : voidColor();
    if (heights.g <= VOID_HEIGHT) {
        // Diagnostic overlay: resident tile with a void top height.
        if (uVoidOptions.w > 0.5) {
            fragColor = vec4(0.8, 0.8, 0.8, 1.0);
            return;
        }
        fragColor = vec4(withTerrainOutline(background, world), 1.0);
        return;
    }
    vec3 surface = color.rgb;
    address.xy = (floor(address.xy * uParams.x) + 0.5) / uParams.x;
    if (lod == 0) surface = surfaceMaterial(world, address, surface, heights, metadata, flags);
    vec3 light = terrainLighting(world, address, lod, heights, flags, dot(surface, LUMA));
    fragColor = vec4(mix(background, gradeColor(surface, light), color.a), 1.0);
}
