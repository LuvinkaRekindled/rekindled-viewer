// skin_soften.frag: subsurface scattering in screen space for the pixels marked as skin (doc/vulkan/PLAN-skin-trial.md): light that falls on skin comes out a little way off. Drawn over the lit picture
// after the sun and the local lights and before everything blended, haze and water. pairs with fullscreen.vert.
// What is averaged is the LIGHT, not the colour: light = sum(w colour) / sum(w albedo), result = this pixel's albedo times that. Under even light the input comes back exactly, whatever the texture shows, so
// tattoos and make up stay sharp. The colour holds the highlight too: highlights are softened a little with the rest.
// Red spreads furthest, green less, blue least. Pixels without the mark (the emissive target's alpha 0.5, written by the G-buffer programs) are left as they are, and give nothing to their neighbours.
// Two directions, as a gaussian allows: SKIN_ACROSS sums along the row into two targets (the weighted colours and the weighted albedos); the program without it sums those down the column and blends the
// result over the picture. Every pixel along the way is read (up to 32 each side; past that the step grows): a sparse pattern left faint copies of edges (2026-12-02, fingers at 20 mm and at 7 mm).

#include "lib/color.glsl"
#include "lib/flags.glsl"
#include "lib/gbuffer.glsl"
#include "lib/viewpos.glsl"

layout(std140, set = 0, binding = 0) uniform RKLooseUniforms
{
    mat4 inv_proj;
    vec2 screen_res;
    float soften_radius;        // metres: about how far red light spreads (RKSkinSofteningRadius, millimetres, default 7)
    float soften_strength;      // 0 none, 1 the softened light (RKSkinSofteningStrength, percent)
};

layout(std140, set = 0, binding = 5) uniform RKLooseDraw
{
    uint rk_ti_diffuseMap;      // across: the lit picture; down: the row sums of the weighted colours
    uint rk_ti_specularMap;     // down: the row sums of the weighted albedos
    uint rk_ti_diffuseRect;     // the G-buffer: albedo
    uint rk_ti_specularRect;    // ... specular, or occlusion / roughness / metallic
    uint rk_ti_normalMap;       // ... normal and the surface flag
    uint rk_ti_depthMap;
    uint rk_ti_emissiveRect;    // ... emissive, alpha 0.5 = skin
};

layout(location = 0) in vec2 vary_fragcoord;
layout(location = 0) out vec4 frag_color;
#ifdef SKIN_ACROSS
layout(location = 1) out vec4 frag_albedo_sum;
#endif

#define SS_TAP(slot) rk_tbl2d[RK_HM(slot)]

const int SIDE_TAPS = 32;       // taps to each side at most

bool is_skin(ivec2 p)
{
    if (abs(texelFetch(SS_TAP(rk_ti_emissiveRect), p, 0).a - 0.5) > 0.1)
    {
        return false;
    }
    const float flag = texelFetch(SS_TAP(rk_ti_normalMap), p, 0).w;        // (the sky writes the emissive alpha too: only a lit surface counts)
    return GET_GBUFFER_FLAG(flag, GBUFFER_FLAG_HAS_ATMOS) || GET_GBUFFER_FLAG(flag, GBUFFER_FLAG_HAS_PBR);
}

// the albedo as the lighting uses it (resolve.frag, lib/lightvol.glsl)
vec3 lit_albedo(ivec2 p)
{
    const vec3 albedo = texelFetch(SS_TAP(rk_ti_diffuseRect), p, 0).rgb;
    if (GET_GBUFFER_FLAG(texelFetch(SS_TAP(rk_ti_normalMap), p, 0).w, GBUFFER_FLAG_HAS_PBR))
    {
        return albedo * 0.96 * (1.0 - texelFetch(SS_TAP(rk_ti_specularRect), p, 0).b);
    }
    return srgb_to_linear(albedo);
}

vec3 view_position(ivec2 p)
{
    const vec2 uv = (vec2(p) + 0.5) / screen_res;
    return rk_view_pos(inv_proj, uv, texelFetch(SS_TAP(rk_ti_depthMap), p, 0).r);
}

// how much a pixel d metres away across the screen counts as the same patch of skin: it must lie near this pixel's tangent plane (a little curve is allowed, more the farther it is), face a like way,
// and not be far off in space (a finger in front of another)
float same_surface(ivec2 q, vec3 here_pos, vec3 here_normal, float d)
{
    const vec3 off = view_position(q) - here_pos;
    const float allow = 0.0008 + 0.35 * d;
    float w = clamp(2.0 - abs(dot(off, here_normal)) / allow, 0.0, 1.0);
    w *= clamp(2.0 - length(off) / (2.5 * d + 0.002), 0.0, 1.0);
    return w * smoothstep(0.0, 0.5, dot(rk_decode_normal(texelFetch(SS_TAP(rk_ti_normalMap), q, 0).xy), here_normal));
}

void main()
{
    const ivec2 here = ivec2(gl_FragCoord.xy);
    if (!is_skin(here))
    {
        discard;
    }
    const vec3 here_pos = view_position(here);
    const vec3 here_normal = rk_decode_normal(texelFetch(SS_TAP(rk_ti_normalMap), here, 0).xy);
    const float pixels_per_metre = screen_res.y * 0.5 / (abs(inv_proj[1][1]) * max(-here_pos.z, 0.01));
    // the spread of each colour as a gaussian's sigma: red half the radius, green and blue less
    const vec3 sigma = soften_radius * 0.5 * vec3(1.0, 0.45, 0.3) * pixels_per_metre;
    const float reach = sigma.r * 3.0;                  // pixels
    const bool spreads = reach >= 1.0;                  // (under a pixel: nothing to do)
    const float step_pixels = max(1.0, reach / float(SIDE_TAPS));
    const int taps = spreads ? int(ceil(reach / step_pixels)) : 0;
    const vec3 falloff = 0.5 / max(sigma * sigma, vec3(1.0e-4));
    const ivec2 last = ivec2(screen_res) - 1;
#ifdef SKIN_ACROSS
    const ivec2 direction = ivec2(1, 0);
    vec3 colour_sum = texelFetch(SS_TAP(rk_ti_diffuseMap), here, 0).rgb;
    vec3 albedo_sum = lit_albedo(here);
#else
    if (!spreads)
    {
        discard;
    }
    const ivec2 direction = ivec2(0, 1);
    vec3 colour_sum = texelFetch(SS_TAP(rk_ti_diffuseMap), here, 0).rgb;
    vec3 albedo_sum = texelFetch(SS_TAP(rk_ti_specularMap), here, 0).rgb;
#endif
    for (int k = -taps; k <= taps; ++k)
    {
        const int offset = int(round(float(k) * step_pixels));
        if (offset == 0)
        {
            continue;
        }
        const ivec2 at = clamp(here + direction * offset, ivec2(0), last);
#ifdef SKIN_ACROSS
        if (!is_skin(at))
        {
            continue;
        }
#else
        // the row pass wrote (cleared to 0 first) only the pixels is_skin() accepts, with alpha 1: one read gives that answer and the albedo sum
        const vec4 albedo_row = texelFetch(SS_TAP(rk_ti_specularMap), at, 0);
        if (albedo_row.a < 0.5)
        {
            continue;
        }
#endif
        const float r = abs(float(offset));
        const vec3 weight = exp(-r * r * falloff) * same_surface(at, here_pos, here_normal, r / pixels_per_metre);
        colour_sum += weight * texelFetch(SS_TAP(rk_ti_diffuseMap), at, 0).rgb;
#ifdef SKIN_ACROSS
        albedo_sum += weight * lit_albedo(at);
#else
        albedo_sum += weight * albedo_row.rgb;
#endif
    }
#ifdef SKIN_ACROSS
    frag_color = vec4(colour_sum, 0.0);
    frag_albedo_sum = vec4(albedo_sum, 1.0);       // alpha 1: a skin pixel (the column pass reads it)
#else
    const vec3 centre_albedo = lit_albedo(here);
    const vec3 light = colour_sum / max(albedo_sum, vec3(1.0e-4));
    // blended over the picture by the strength; near black ink keeps its own colour: its shine is not carried by its albedo
    const float strength = soften_strength * smoothstep(0.003, 0.02, dot(centre_albedo, vec3(0.2126, 0.7152, 0.0722)));
    frag_color = vec4(centre_albedo * light, strength);
#endif
}
