// skin_sheen.frag: the highlight of skin, added over the lit (and softened) picture for the pixels marked as skin (doc/vulkan/PLAN-skin-trial.md): light mirrored by the skin's surface, a broad soft lobe
// and a tighter glint on top of it, from the sun (or moon) with its shadow and from the lights near the view (the list the blended surfaces use). It sits on top of whatever the surface shows (surface
// reflection does not take the colour under it), so the softening below does not blur it. pairs with fullscreen.vert.
// The lobes are the glTF lighting's own (lib/pbr_core.glsl) with the reflectance of skin, so their strength is on the lights' scale: the sun times 3, a local light times 3.25 and its distance attenuation.
// Where the surface has a shine map (legacy material), the sheen takes its VARIATION from it: the map here over its average on the skin around (about a centimetre), so pores show and a body with a map stays as
// bright as a head without one. While this pass draws, the lighting leaves the surface's own highlight out (skin_sheen_on in resolve.frag and lib/lightvol.glsl). A glTF (PBR) skin keeps its own highlight and
// gets none here.

#define RESOLVE_PASS 1          // (lib/atmos.glsl: the lit form of the sky terms)

#include "lib/color.glsl"
#include "lib/flags.glsl"
#include "lib/gbuffer.glsl"
#include "lib/viewpos.glsl"
#include "lib/pbr_core.glsl"

layout(std140, set = 0, binding = 0) uniform RKLooseUniforms
{
    mat4 inv_proj;
    vec2 screen_res;
    float sheen_strength;       // 0 none, 1 the sheen as the numbers below give it (RKSkinSheenStrength, percent, up to 400)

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
    uint rk_ti_normalMap;
    uint rk_ti_depthMap;
    uint rk_ti_emissiveRect;    // alpha 0.5 = skin
    uint rk_ti_lightMap;        // red: the sun's shadow
    uint rk_ti_specularRect;    // a legacy surface's shine colour (sRGB) and gloss: its shine map where it has one
};

layout(location = 0) in vec2 vary_fragcoord;
layout(location = 0) out vec4 frag_color;

#define SS_TAP(slot) rk_tbl2d[RK_HM(slot)]

const vec3 SKIN_F0 = vec3(0.028);
const float ROUGH_BROAD = 0.5;      // the soft sheen
const float ROUGH_GLINT = 0.3;      // the tighter highlight on top
const float GLINT_SHARE = 0.15;

// what one direction of light mirrors off the skin, per unit of light
float skin_lobes(PbrSurface broad, PbrSurface glint, vec3 l)
{
    float nl, nl2;
    const float a = pbr_punctual(broad, l, nl).r;
    const float b = pbr_punctual(glint, l, nl2).r;
    return dot(broad.n, l) > 0.0 ? nl * mix(a, b, GLINT_SHARE) : 0.0;
}

// a legacy skin pixel: marked, and a lit legacy surface
bool legacy_skin(ivec2 p)
{
    return abs(texelFetch(SS_TAP(rk_ti_emissiveRect), p, 0).a - 0.5) < 0.1 && GET_GBUFFER_FLAG(texelFetch(SS_TAP(rk_ti_normalMap), p, 0).w, GBUFFER_FLAG_HAS_ATMOS);
}

float map_shine(ivec2 p)
{
    return dot(srgb_to_linear(texelFetch(SS_TAP(rk_ti_specularRect), p, 0).rgb), vec3(0.2126, 0.7152, 0.0722));
}

const float NO_MAP = 0.002;         // under this the surface has no shine of its own
const int AVERAGE_TAPS = 48;

// the shine map's variation here: its value over its average on the mapped skin within about a centimetre; 1 where there is no map
float map_detail(ivec2 here, float radius_pixels)
{
    const float value = map_shine(here);
    if (value < NO_MAP)
    {
        return 1.0;
    }
    float sum = value;
    float count = 1.0;
    const ivec2 last = ivec2(screen_res) - 1;
    for (int i = 0; i < AVERAGE_TAPS; ++i)
    {
        const float r = radius_pixels * sqrt((float(i) + 0.5) / float(AVERAGE_TAPS));
        const float angle = float(i) * 2.39996323;
        const ivec2 at = clamp(ivec2(gl_FragCoord.xy + r * vec2(cos(angle), sin(angle))), ivec2(0), last);
        if (legacy_skin(at))
        {
            const float other = map_shine(at);
            if (other >= NO_MAP)            // (skin without a map beside it, the head against the body, does not pull the average down)
            {
                sum += other;
                count += 1.0;
            }
        }
    }
    return clamp(value * count / sum, 0.0, 2.5);
}

void main()
{
    const ivec2 here = ivec2(gl_FragCoord.xy);
    if (!legacy_skin(here))
    {
        discard;
    }
    const vec4 normal_info = texelFetch(SS_TAP(rk_ti_normalMap), here, 0);
    const vec2 uv = gl_FragCoord.xy / screen_res;
    const vec3 pos = rk_view_pos(inv_proj, uv, texelFetch(SS_TAP(rk_ti_depthMap), here, 0).r);
    const vec3 n = rk_decode_normal(normal_info.xy);
    const vec3 v = -normalize(pos);
    // (diffuse zero: only the mirrored part)
    const PbrSurface broad = pbr_surface(n, v, vec3(0.0), SKIN_F0, ROUGH_BROAD);
    const PbrSurface glint = pbr_surface(n, v, vec3(0.0), SKIN_F0, ROUGH_GLINT);

    // the sun or the moon, as the lighting resolve takes it
    const vec3 light_dir = sun_up_factor == 1 ? sun_dir : moon_dir;
    vec3 sunlit, amblit, additive, atten;
    atmos_terms_lit(pos, n, light_dir, sunlit, amblit, additive, atten);
    if (classic_mode > 0)
    {
        sunlit = srgb_to_linear(sunlit * 1.35);
    }
#ifdef SUN_SHADOW
    const float shadow = texelFetch(SS_TAP(rk_ti_lightMap), here, 0).r;
#else
    const float shadow = 1.0;
#endif
    vec3 sum = sunlit * (skin_lobes(broad, glint, normalize(light_dir)) * 3.0 * shadow);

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
        sum += l1.rgb * (att * spot * spot * 3.25 * skin_lobes(broad, glint, l));
    }
    const float pixels_per_metre = screen_res.y * 0.5 / (abs(inv_proj[1][1]) * max(-pos.z, 0.01));
    const float detail = map_detail(here, clamp(0.01 * pixels_per_metre, 3.0, 64.0));
    frag_color = vec4(clamp(sum * (sheen_strength * detail), vec3(0.0), vec3(4.0)), 0.0);
}
