// skin_through.frag: sunlight coming THROUGH thin parts of skin (ears, nostrils, fingers), mostly red (doc/vulkan/PLAN-skin-trial.md). Added over the lit picture for the pixels marked as skin whose surface faces
// away from the sun (or nearly so), BEFORE the softening, which then smooths it. Settings RKSkinGlow, RKSkinGlowStrength (percent), RKSkinGlowDepth (how far red travels, millimetres). pairs with fullscreen.vert.
//   thickness: the point is moved toward the sun until the sun's cascade calls it lit (it is past the front surface), then the step is halved a few times. No shadow bias and none of sun_shadow()'s offset: both
//   are as big as what is measured (the viewer's bias came to 8 to 48 mm; measured 2026-12-02: finger about 19 mm, elf ear about 10). Whatever else shades the spot (hair, clothes) reads thick: no glow.
//   light: the sun after the air (as the lighting takes it) x how far the surface faces away x exp(-thickness / depth) x the albedo; green travels 0.4 of red's depth, blue 0.27. More when looking toward the sun.
// Only with the sun's cascades: not with ray traced shadows. Point lights have no shadow maps: the sun only.

#define RESOLVE_PASS 1          // (lib/atmos.glsl: the lit form of the sky terms)

#include "lib/color.glsl"
#include "lib/flags.glsl"
#include "lib/gbuffer.glsl"
#include "lib/viewpos.glsl"

layout(std140, set = 0, binding = 0) uniform RKLooseUniforms
{
    mat4 inv_proj;
    vec2 screen_res;
    float through_strength;     // 0 none, 1 as the numbers give it
    float through_depth;        // metres: red falls to 1/e over this much skin

    // the sun's cascades
    mat4 shadow_matrix[6];
    vec4 shadow_clip;
    vec2 shadow_res;
    float shadow_bias;
    float shadow_offset;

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
};

#include "lib/atmos.glsl"

layout(std140, set = 0, binding = 5) uniform RKLooseDraw
{
    uint rk_ti_diffuseRect;
    uint rk_ti_specularRect;
    uint rk_ti_normalMap;
    uint rk_ti_depthMap;
    uint rk_ti_emissiveRect;    // alpha 0.5 = skin
    uint rk_ti_shadow_shadowMap0;
    uint rk_ti_shadow_shadowMap1;
    uint rk_ti_shadow_shadowMap2;
    uint rk_ti_shadow_shadowMap3;
};

layout(location = 0) in vec2 vary_fragcoord;
layout(location = 0) out vec4 frag_color;

#define SS_TAP(slot) rk_tbl2d[RK_HM(slot)]

#include "lib/shadow.glsl"

int cascade_of(float view_z)
{
    return view_z > -shadow_clip.x ? 0 : (view_z > -shadow_clip.y ? 1 : (view_z > -shadow_clip.z ? 2 : 3));
}

// how lit the point is (1 lit, 0 shaded): four taps around it, no bias
float lit_at(int c, vec3 p)
{
#ifdef SUN_SHADOW
    const uint slot = c == 0 ? rk_ti_shadow_shadowMap0 : (c == 1 ? rk_ti_shadow_shadowMap1 : (c == 2 ? rk_ti_shadow_shadowMap2 : rk_ti_shadow_shadowMap3));
    const vec4 s = shadow_matrix[c] * vec4(p, 1.0);
    const vec3 stc = s.xyz / s.w;
    const vec2 half_texel = 0.5 / shadow_res;
    float lit = texture(SHADOW_MAP(slot), vec3(stc.xy + vec2( half_texel.x,  half_texel.y), stc.z));
    lit += texture(SHADOW_MAP(slot), vec3(stc.xy + vec2(-half_texel.x,  half_texel.y), stc.z));
    lit += texture(SHADOW_MAP(slot), vec3(stc.xy + vec2( half_texel.x, -half_texel.y), stc.z));
    lit += texture(SHADOW_MAP(slot), vec3(stc.xy + vec2(-half_texel.x, -half_texel.y), stc.z));
    return lit * 0.25;
#else
    return 0.0;
#endif
}

const int STEPS = 10;
const float STEP_MM[STEPS] = float[STEPS](2.0, 4.0, 6.0, 8.0, 11.0, 14.0, 18.0, 22.0, 27.0, 33.0);

// millimetres of body toward the sun; below zero: still shaded at the last step
float thickness_mm(vec3 pos, vec3 light, int cascade)
{
    float shaded = 0.0;
    for (int i = 0; i < STEPS; ++i)
    {
        if (lit_at(cascade, pos + light * (STEP_MM[i] * 0.001)) > 0.5)
        {
            float low = shaded, high = STEP_MM[i];
            for (int k = 0; k < 3; ++k)
            {
                const float mid = 0.5 * (low + high);
                if (lit_at(cascade, pos + light * (mid * 0.001)) > 0.5)
                {
                    high = mid;
                }
                else
                {
                    low = mid;
                }
            }
            return 0.5 * (low + high);
        }
        shaded = STEP_MM[i];
    }
    return -1.0;
}

void main()
{
    const ivec2 here = ivec2(gl_FragCoord.xy);
    if (abs(texelFetch(SS_TAP(rk_ti_emissiveRect), here, 0).a - 0.5) > 0.1)
    {
        discard;
    }
    const vec4 normal_info = texelFetch(SS_TAP(rk_ti_normalMap), here, 0);
    const bool pbr = GET_GBUFFER_FLAG(normal_info.w, GBUFFER_FLAG_HAS_PBR);
    if (!pbr && !GET_GBUFFER_FLAG(normal_info.w, GBUFFER_FLAG_HAS_ATMOS))
    {
        discard;
    }
    const vec2 uv = gl_FragCoord.xy / screen_res;
    const vec3 pos = rk_view_pos(inv_proj, uv, texelFetch(SS_TAP(rk_ti_depthMap), here, 0).r);
    const vec3 n = rk_decode_normal(normal_info.xy);
    const vec3 light = normalize(sun_up_factor == 1 ? sun_dir : moon_dir);
    // how far the surface faces away from the sun (a little past side on still counts)
    const float away = clamp((0.2 - dot(n, light)) / 1.2, 0.0, 1.0);
    if (away <= 0.0)
    {
        discard;
    }
    const float t = thickness_mm(pos, light, cascade_of(pos.z));
    if (t < 0.0)
    {
        discard;
    }
    // (under 2 mm the reading is not to be trusted: speckle without a bias, silhouettes)
    const vec3 depth_mm = max(through_depth * 1000.0, 0.1) * vec3(1.0, 0.4, 0.27);
    const vec3 passes = exp(-vec3(max(t, 2.0)) / depth_mm);

    vec3 albedo = texelFetch(SS_TAP(rk_ti_diffuseRect), here, 0).rgb;
    albedo = pbr ? albedo * 0.96 * (1.0 - texelFetch(SS_TAP(rk_ti_specularRect), here, 0).b) : srgb_to_linear(albedo);

    vec3 sunlit, amblit, additive, atten;
    atmos_terms_lit(pos, n, light, sunlit, amblit, additive, atten);
    if (classic_mode > 0)
    {
        sunlit = srgb_to_linear(sunlit * 1.35);
    }
    const float toward = pow(clamp(dot(normalize(pos), light), 0.0, 1.0), 4.0);      // looking toward the sun
    const vec3 through = sunlit * albedo * passes * (away * (1.0 + toward) * through_strength);
    frag_color = vec4(clamp(through, vec3(0.0), vec3(4.0)), 0.0);
}
