// fabric_sheen.frag: the soft glow of cloth at shallow angles, added over the lit picture for the pixels marked as worn and not skin (emissive alpha 0.25; doc/vulkan/PLAN-fabric-sheen.md). Nothing says what is
// fabric: how much a surface gets comes from what it stores (the older materials: less the more shine colour it has; PBR: more the rougher, none on metal). The lobe is the "Charlie" distribution of cloth
// (fibres stand off the surface, so it lights where the half vector lies nearly in the surface) with a soft visibility term, KEPT to the edges and folds as the eye sees them: without that, a room of lamps
// lifted a black jacket to a flat olive grey over most of its surface (seen 2026-12-03). The tint is the fabric's own colour with a little white, less on dark fabric, so black stays black.
// The sun (or moon) with the lightmap's shadow and the lights near the view (the list the blended surfaces use). Settings RKFabricSheen, RKFabricSheenStrength (percent; 100 is 3 of cloth_strength). pairs with fullscreen.vert.

#define RESOLVE_PASS 1          // (lib/atmos.glsl: the lit form of the sky terms)

#include "lib/color.glsl"
#include "lib/flags.glsl"
#include "lib/gbuffer.glsl"
#include "lib/viewpos.glsl"

layout(std140, set = 0, binding = 0) uniform RKLooseUniforms
{
    mat4 inv_proj;
    vec2 screen_res;
    float cloth_strength;       // 0 none, 1 as the numbers below give it

    // the sky of the pass (the names the lighting resolve uses)
    vec3 lightnorm;
    vec3 sunlight_color;
    vec3 moonlight_color;
    int sun_up_factor;
    vec3 ambient_color;
    vec3 blue_horizon;
    vec3 blue_density;
    float haze_horizon;
    float haze_density;
    float cloud_shadow;
    float density_multiplier;
    float distance_multiplier;
    float max_y;
    vec3 glow;
    float sun_moon_glow_factor;
    float sky_sunlight_scale;
    float sky_ambient_scale;
    int classic_mode;
    vec3 sun_dir;
    vec3 moon_dir;

    // the light list of the view (LLRender::setAlphaLights): three vec4 a light, -1: no list
    int alpha_light_count;
    vec4 alpha_lights[192];
};

#include "lib/atmos.glsl"

layout(std140, set = 0, binding = 5) uniform RKLooseDraw
{
    uint rk_ti_diffuseRect;
    uint rk_ti_specularRect;    // a legacy surface's shine colour (sRGB) and gloss; PBR: occlusion, roughness, metallic
    uint rk_ti_normalMap;
    uint rk_ti_depthMap;
    uint rk_ti_emissiveRect;    // alpha 0.25 = worn and not skin
    uint rk_ti_lightMap;        // red: the sun's shadow
};

layout(location = 0) in vec2 vary_fragcoord;
layout(location = 0) out vec4 frag_color;

#define FS_TAP(slot) rk_tbl2d[RK_HM(slot)]

const float CLOTH_ROUGHNESS = 0.5;
const float WHITE_IN_TINT = 0.15;       // the rest of the tint is the fabric's colour ...
const float WHITE_IN_DARK = 0.04;       // ... and dark fabric takes less white
const float EDGE_POWER = 3.0;           // how closely the glow keeps to where the surface turns away from the eye
const float EDGE_GAIN = 2.0;            // makes up at the edges for what the narrowing takes there
const float PI = 3.14159265;

// what one direction of light gives, per unit of light (nl included)
float cloth_lobe(vec3 n, vec3 v, float nv, vec3 l)
{
    const float nl = dot(n, l);
    if (nl <= 0.0)
    {
        return 0.0;
    }
    const vec3 h = normalize(l + v);
    const float nh = clamp(dot(n, h), 0.0, 1.0);
    const float sin2 = max(1.0 - nh * nh, 0.0078125);
    const float inv = 1.0 / CLOTH_ROUGHNESS;
    const float distribution = (2.0 + inv) * pow(sin2, 0.5 * inv) / (2.0 * PI);
    const float visibility = 1.0 / (4.0 * max(nl + nv - nl * nv, 0.01));
    return distribution * visibility * nl;
}

void main()
{
    const ivec2 here = ivec2(gl_FragCoord.xy);
    if (abs(texelFetch(FS_TAP(rk_ti_emissiveRect), here, 0).a - 0.25) > 0.1)
    {
        discard;
    }
    const vec4 normal_info = texelFetch(FS_TAP(rk_ti_normalMap), here, 0);
    const bool pbr = GET_GBUFFER_FLAG(normal_info.w, GBUFFER_FLAG_HAS_PBR);
    if (!pbr && !GET_GBUFFER_FLAG(normal_info.w, GBUFFER_FLAG_HAS_ATMOS))
    {
        discard;
    }

    // how much, from what the surface stores
    const vec4 stored = texelFetch(FS_TAP(rk_ti_specularRect), here, 0);
    vec3 albedo = texelFetch(FS_TAP(rk_ti_diffuseRect), here, 0).rgb;
    float amount;
    if (pbr)
    {
        amount = smoothstep(0.3, 0.8, stored.g) * (1.0 - stored.b);
    }
    else
    {
        albedo = srgb_to_linear(albedo);
        amount = 1.0 - smoothstep(0.0, 0.2, dot(srgb_to_linear(stored.rgb), vec3(0.2126, 0.7152, 0.0722)));
    }
    if (amount <= 0.0)
    {
        discard;
    }

    const vec2 uv = gl_FragCoord.xy / screen_res;
    const vec3 pos = rk_view_pos(inv_proj, uv, texelFetch(FS_TAP(rk_ti_depthMap), here, 0).r);
    const vec3 n = rk_decode_normal(normal_info.xy);
    const vec3 v = -normalize(pos);
    const float nv = clamp(abs(dot(n, v)), 0.001, 1.0);

    // the sun or the moon, as the lighting resolve takes it
    const vec3 light_dir = sun_up_factor == 1 ? sun_dir : moon_dir;
    vec3 sunlit, amblit, additive, atten;
    atmos_terms_lit(pos, n, light_dir, sunlit, amblit, additive, atten);
    if (classic_mode > 0)
    {
        sunlit = srgb_to_linear(sunlit * 1.35);
    }
#ifdef SUN_SHADOW
    const float shadow = texelFetch(FS_TAP(rk_ti_lightMap), here, 0).r;
#else
    const float shadow = 1.0;
#endif
    vec3 sum = sunlit * (cloth_lobe(n, v, nv, normalize(light_dir)) * 3.0 * shadow);

    for (int i = 0; i < alpha_light_count; ++i)
    {
        const vec4 l0 = alpha_lights[i * 3];            // centre, size
        const vec3 lv = l0.xyz - pos;
        const float d2 = dot(lv, lv);
        if (d2 >= l0.w * l0.w || d2 <= 0.0)
        {
            continue;
        }
        const vec4 l1 = alpha_lights[i * 3 + 1];        // colour, falloff
        const vec4 l2 = alpha_lights[i * 3 + 2];        // spot axis, 1 for a point light
        const float reach = sqrt(d2);
        float att = clamp(1.0 - (reach / l0.w + l1.w) / (1.0 + l1.w), 0.0, 1.0);
        att = 2.0 * att * att;
        const vec3 l = lv / reach;
        const float spot = max(dot(-l2.xyz, l), l2.w);
        sum += l1.rgb * (att * spot * spot * 3.25 * cloth_lobe(n, v, nv, l));
    }
    const float white = mix(WHITE_IN_DARK, WHITE_IN_TINT, smoothstep(0.02, 0.2, dot(albedo, vec3(0.2126, 0.7152, 0.0722))));
    const vec3 tint = mix(albedo, vec3(1.0), white);
    const float edge = EDGE_GAIN * pow(1.0 - min(nv, 1.0), EDGE_POWER);
    frag_color = vec4(clamp(sum * tint * (edge * amount * cloth_strength), vec3(0.0), vec3(4.0)), 0.0);
}
