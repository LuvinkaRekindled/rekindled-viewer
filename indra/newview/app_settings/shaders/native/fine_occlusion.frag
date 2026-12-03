// fine_occlusion.frag: ambient occlusion of the small scale (folds, seams, straps), which the sun pass's occlusion cannot see: its taps count only what stands more than 5 cm above the surface
// (doc/vulkan/PLAN-fine-occlusion.md). Two programs, both drawn at HALF resolution (at full resolution it cost about 0.9 ms a frame in a close view, 2026-12-02): a pixel i stands for the full resolution
// pixel 2i, whose depth and normal it reads; screen_res is the full resolution.
//   without FINE_APPLY: how open that pixel is (1 open, 0 enclosed), into a target of one channel, with 16 taps on a disc of occlusion_radius around it, the disc turned by a fixed 4x4 pattern;
//   FINE_APPLY: the 4x4 average of that over the same surface (which holds all 16 turns), written as (1, open, 1, 1). lightmap_upsample.frag then brings it to full resolution along the surfaces and
//   MULTIPLIES it into the lightmap, whose g is the occlusion of the ambient light.
// Settings RKFineOcclusion, RKFineOcclusionStrength (percent), RKFineOcclusionRadius (millimetres). Nothing moves from frame to frame. pairs with fullscreen.vert.
#include "lib/flags.glsl"
#include "lib/gbuffer.glsl"
#include "lib/viewpos.glsl"

layout(std140, set = 0, binding = 0) uniform RKLooseUniforms
{
    mat4 inv_proj;
    vec2 screen_res;
    float occlusion_radius;     // metres
    float occlusion_strength;   // 0 none, 1 as the taps give it
};

layout(std140, set = 0, binding = 5) uniform RKLooseDraw
{
#ifdef FINE_APPLY
    uint rk_ti_diffuseMap;      // the openness of the first program
#endif
    uint rk_ti_normalMap;
    uint rk_ti_depthMap;
};

layout(location = 0) in vec2 vary_fragcoord;
layout(location = 0) out vec4 frag_color;

#define FO_TAP(slot) rk_tbl2d[RK_HM(slot)]

const int TAPS = 16;
const float MOST_PIXELS = 128.0;        // the disc's radius on screen at most

vec3 position_of(ivec2 px, float depth)
{
    return rk_view_pos(inv_proj, (vec2(px) + 0.5) / screen_res, depth);
}

vec3 surface_at(ivec2 px)
{
    return position_of(px, texelFetch(FO_TAP(rk_ti_depthMap), px, 0).r);
}

// a lit opaque surface (the sky and what takes no light are left alone)
bool is_surface(ivec2 px)
{
    if (rk_depth_is_far(texelFetch(FO_TAP(rk_ti_depthMap), px, 0).r))
    {
        return false;
    }
    const float flag = texelFetch(FO_TAP(rk_ti_normalMap), px, 0).w;
    return GET_GBUFFER_FLAG(flag, GBUFFER_FLAG_HAS_PBR) || GET_GBUFFER_FLAG(flag, GBUFFER_FLAG_HAS_ATMOS);
}

// the surface's own plane from the depth around the pixel (the closer neighbour each way, so an edge does not tilt it; not the G-buffer's normal: a bump map's tilt would make a flat surface occlude itself)
bool plane_at(ivec2 here, vec3 pos, out vec3 plane)
{
    const ivec2 last = ivec2(screen_res) - 1;
    const vec3 right = surface_at(min(here + ivec2(1, 0), last)) - pos;
    const vec3 left = pos - surface_at(max(here - ivec2(1, 0), ivec2(0)));
    const vec3 up = surface_at(min(here + ivec2(0, 1), last)) - pos;
    const vec3 down = pos - surface_at(max(here - ivec2(0, 1), ivec2(0)));
    plane = cross(abs(right.z) < abs(left.z) && right != vec3(0.0) ? right : left, abs(up.z) < abs(down.z) && up != vec3(0.0) ? up : down);
    if (dot(plane, plane) <= 0.0)
    {
        return false;
    }
    plane = normalize(plane);
    if (dot(plane, pos) > 0.0)
    {
        plane = -plane;     // toward the eye
    }
    return true;
}

void main()
{
    const ivec2 half_px = ivec2(gl_FragCoord.xy);
    const ivec2 last = ivec2(screen_res) - 1;
    const ivec2 here = min(half_px * 2, last);      // the full resolution pixel this one stands for (lightmap_upsample.frag with half_offset 0)
    if (!is_surface(here))
    {
        discard;
    }
    const vec3 pos = surface_at(here);
    const float pixels_per_metre = screen_res.y * 0.5 / (abs(inv_proj[1][1]) * max(-pos.z, 0.01));
    const float radius_px = occlusion_radius * pixels_per_metre;
    // (a disc of a pixel or two has nothing to find: a close view effect; fades in between 2 and 4 pixels)
    const float fade_in = clamp((radius_px - 2.0) * 0.5, 0.0, 1.0);
    vec3 plane;
    if (fade_in <= 0.0 || !plane_at(here, pos, plane))
    {
        discard;
    }
    const float pixel_size = 1.0 / pixels_per_metre;

#ifdef FINE_APPLY
    // the 4x4 block (of half resolution pixels) around the pixel: every turn of the disc once
    const ivec2 half_last = (ivec2(screen_res) + 1) / 2 - 1;
    const float tolerance = max(4.0 * pixel_size, 0.002);
    float sum = 0.0;
    float weight = 0.0;
    for (int y = -2; y <= 1; ++y)
    {
        for (int x = -2; x <= 1; ++x)
        {
            const ivec2 half_at = clamp(half_px + ivec2(x, y), ivec2(0), half_last);
            const ivec2 at = min(half_at * 2, last);
            if (!is_surface(at))
            {
                continue;
            }
            const float w = clamp(2.0 - abs(dot(surface_at(at) - pos, plane)) / tolerance, 0.0, 1.0);
            sum += w * texelFetch(FO_TAP(rk_ti_diffuseMap), half_at, 0).r;
            weight += w;
        }
    }
    const float open = weight > 0.0 ? sum / weight : 1.0;
    frag_color = vec4(1.0, 1.0 - (1.0 - open) * occlusion_strength, 1.0, 1.0);
#else
    // the turn and the start of the spiral from the pixel's place in a 4x4 block
    const int cell = (half_px.x & 3) + 4 * (half_px.y & 3);
    const float turn = float((cell * 7) & 15) / 16.0 * 6.2831853;
    const float start = float((cell * 5) & 15) / 16.0;
    const float reach = min(radius_px, MOST_PIXELS);
    const float radius = reach * pixel_size;
    const float bias = max(pixel_size, 0.0005);     // what stands less than a pixel (or half a millimetre) above the plane is the surface itself
    float hidden = 0.0;
    for (int i = 0; i < TAPS; ++i)
    {
        const float along = (float(i) + start) / float(TAPS);
        const float angle = turn + float(i) * 2.3999632;        // the golden angle
        const ivec2 at = clamp(here + ivec2(round(vec2(cos(angle), sin(angle)) * max(along * reach, 1.0))), ivec2(0), last);
        const float seen = texelFetch(FO_TAP(rk_ti_depthMap), at, 0).r;
        if (at == here || rk_depth_is_far(seen))
        {
            continue;
        }
        const vec3 to = position_of(at, seen) - pos;
        const float d = length(to);
        const float above = dot(to, plane) - bias;
        if (above <= 0.0)
        {
            continue;
        }
        // how steeply it stands over the plane, less the farther it is; beyond the radius (a thing far in front) not at all
        const float near_part = clamp(1.0 - (d * d) / (radius * radius * 2.0), 0.0, 1.0);
        hidden += clamp(above / max(d, 1.0e-5), 0.0, 1.0) * near_part;
    }
    const float open = 1.0 - clamp(2.0 * hidden / float(TAPS), 0.0, 1.0) * fade_in;
    frag_color = vec4(open, 0.0, 0.0, 1.0);
#endif
}
