// contact_shadow.frag: the sun's (or moon's) shadow close to its caster, which the cascades cannot hold: their bias moves the receiver toward the light by 8 to 48 mm and the offset by up to 20 mm more
// (doc/vulkan/PLAN-contact-shadows.md). For each lit pixel the visible depth is walked a short way toward the light; if something stands in that way the sun channel of the lightmap is darkened.
// Written as (shadow, 1, 1, 1) and MULTIPLIED into the lightmap, so occlusion and the projector shadows stay. After the lightmap's blur and upsample, at full resolution; every opaque surface; only what is
// on screen can cast. Settings RKContactShadows, RKContactShadowStrength (percent), RKContactShadowLength (how far the walk goes, millimetres), RKContactShadowHair (the see-through hair near the camera casts too). Not with ray traced shadows (their rays start a few mm off the surface). pairs with fullscreen.vert.
#include "lib/flags.glsl"
#include "lib/gbuffer.glsl"
#include "lib/viewpos.glsl"

layout(std140, set = 0, binding = 0) uniform RKLooseUniforms
{
    mat4 inv_proj;
    vec2 screen_res;
    vec3 sun_dir;
    vec3 moon_dir;
    int sun_up_factor;
    float contact_strength;     // 0 none, 1 a full shadow where the walk is blocked
    float contact_length;       // metres the walk goes toward the light
    int contact_hair;           // 1: a second depth (rk_ti_diffuseMap) holds the see-through hair near the camera, drawn before this pass
};

layout(std140, set = 0, binding = 5) uniform RKLooseDraw
{
    uint rk_ti_normalMap;
    uint rk_ti_depthMap;
    uint rk_ti_diffuseMap;      // the see-through hair's depth (contact_hair 1 only)
};

layout(location = 0) in vec2 vary_fragcoord;
layout(location = 0) out vec4 frag_color;

#define CS_TAP(slot) rk_tbl2d[RK_HM(slot)]

// the walk is sampled every STEP_PX pixels of its length on screen: coarser steps leave saw teeth on the shadow's edges (seen 2026-12-02 with a fixed 24 steps). A distant walk gets few samples, a close one up
// to MOST_STEPS (beyond that the spacing grows again)
const float STEP_PX = 2.0;
const int LEAST_STEPS = 8;
const int MOST_STEPS = 128;
const float THICKNESS = 0.02;       // metres: how deep a thing in the depth buffer is taken to be (it has no back faces)

// the view position of the surface seen at a pixel
vec3 surface_at(ivec2 px)
{
    return rk_view_pos(inv_proj, (vec2(px) + 0.5) / screen_res, texelFetch(CS_TAP(rk_ti_depthMap), px, 0).r);
}

// where a view position is on the screen, in pixels (the inverse of rk_view_pos's x and y)
vec2 pixel_of(vec3 p)
{
    const float w_over = inv_proj[3][2] / p.z;       // 1 / rw
    const vec2 sc = (p.xy * w_over - vec2(inv_proj[3][0], inv_proj[3][1])) / vec2(inv_proj[0][0], inv_proj[1][1]);
    return (sc * 0.5 + 0.5) * screen_res;
}

// does what was seen at a pixel (a depth) stand in the walk's way at p? start, plane, tolerance: the surface the walk started from
bool blocks(ivec2 px, float seen, vec3 p, vec3 start, vec3 plane, float tolerance)
{
    if (rk_depth_is_far(seen))
    {
        return false;
    }
    const vec3 q = rk_view_pos(inv_proj, (vec2(px) + 0.5) / screen_res, seen);
    const float in_front = q.z - p.z;       // view z grows toward the eye: positive = the surface there is nearer than the walk
    return in_front > tolerance && in_front < THICKNESS && dot(q - start, plane) > tolerance;
}

void main()
{
    const ivec2 here = ivec2(gl_FragCoord.xy);
    const ivec2 last = ivec2(screen_res) - 1;
    const float depth = texelFetch(CS_TAP(rk_ti_depthMap), here, 0).r;
    if (rk_depth_is_far(depth))
    {
        discard;
    }
    const vec4 normal_info = texelFetch(CS_TAP(rk_ti_normalMap), here, 0);
    if (!GET_GBUFFER_FLAG(normal_info.w, GBUFFER_FLAG_HAS_PBR) && !GET_GBUFFER_FLAG(normal_info.w, GBUFFER_FLAG_HAS_ATMOS))
    {
        discard;
    }
    const vec3 pos = surface_at(here);
    const vec3 light = normalize(sun_up_factor == 1 ? sun_dir : moon_dir);
    if (dot(rk_decode_normal(normal_info.xy), light) <= 0.0)
    {
        discard;        // facing away: the sun gives it nothing
    }

    // a walk that is only a pixel or two long on screen has nothing to find
    const vec3 end = pos + light * contact_length;
    if (end.z > -0.05)
    {
        discard;        // (it would pass the eye)
    }
    const float length_px = distance(pixel_of(pos), pixel_of(end));
    const float fade_in = clamp((length_px - 2.0) * 0.5, 0.0, 1.0);
    if (fade_in <= 0.0)
    {
        discard;
    }

    // the surface's own plane, from the depth around the pixel (the closer neighbour each way, so an edge does not tilt it). Not the G-buffer's normal: a bump map's tilt would make the surface shade itself
    const vec3 right = surface_at(min(here + ivec2(1, 0), last)) - pos;
    const vec3 left = pos - surface_at(max(here - ivec2(1, 0), ivec2(0)));
    const vec3 up = surface_at(min(here + ivec2(0, 1), last)) - pos;
    const vec3 down = pos - surface_at(max(here - ivec2(0, 1), ivec2(0)));
    vec3 plane = cross(abs(right.z) < abs(left.z) && right != vec3(0.0) ? right : left, abs(up.z) < abs(down.z) && up != vec3(0.0) ? up : down);
    if (dot(plane, plane) <= 0.0)
    {
        discard;
    }
    plane = normalize(plane);
    if (dot(plane, pos) > 0.0)
    {
        plane = -plane;     // toward the eye
    }
    // how far above that plane, and how far in front of the walk, a surface must be to count: a pixel's width there, at least a millimetre
    const float pixel_size = contact_length / length_px;
    const float tolerance = max(0.001, min(pixel_size, 0.005));

    float hit = 0.0;
    const int steps = clamp(int(ceil(length_px / STEP_PX)), LEAST_STEPS, MOST_STEPS);
    for (int i = 1; i <= steps; ++i)
    {
        const float along = float(i) / float(steps);
        const vec3 p = pos + light * (contact_length * along);
        const ivec2 px = ivec2(floor(pixel_of(p)));
        if (any(lessThan(px, ivec2(0))) || any(greaterThan(px, last)))
        {
            break;
        }
        if (px == here)
        {
            continue;
        }
        // the opaque surfaces (read once a step), then, if they leave the way free, the see-through hair
        if (blocks(px, texelFetch(CS_TAP(rk_ti_depthMap), px, 0).r, p, pos, plane, tolerance)
            || (contact_hair == 1 && blocks(px, texelFetch(CS_TAP(rk_ti_diffuseMap), px, 0).r, p, pos, plane, tolerance)))
        {
            hit = 1.0 - smoothstep(0.6, 1.0, along);        // fades out toward the end of the walk
            break;
        }
    }
    frag_color = vec4(1.0 - hit * fade_in * contact_strength, 1.0, 1.0, 1.0);
}
