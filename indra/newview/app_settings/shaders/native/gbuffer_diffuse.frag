// gbuffer_diffuse.frag: a plain (legacy prim) opaque surface of the G-buffer pass. Albedo = vertex colour times the diffuse map, the specular target holds the vertex alpha in all four channels (it doubles as the
// environment intensity of a plain prim), the normal target holds the octahedral normal, the vertex alpha and the flag HAS_ATMOS (0.34); the emissive target (RenderEnableEmissiveBuffer) is zero.
// Matches "Deferred Diffuse Pull Shader" (diffuseIndexedF.glsl). Pairs with gbuffer.vert.

#include "alpha_pass.inc"
#include "lib/clip.glsl"

layout(location = 0) in vec3 vary_position;
layout(location = 1) in vec4 vertex_color;
layout(location = 2) in vec2 vary_texcoord0;
layout(location = 3) flat in uint vary_slot;
layout(location = 4) in vec3 vary_normal;
layout(location = 5, component = 1) flat in float vary_body_skin;

#ifdef GB_MOTION
#include "lib/motion.glsl"
layout(location = 14) in vec4 vary_cur;
layout(location = 15) in vec4 vary_prev;
#endif

layout(location = 0) out vec4 frag_albedo;
layout(location = 1) out vec4 frag_spec;
layout(location = 2) out vec4 frag_normal;
#if defined(HAS_EMISSIVE)
layout(location = 3) out vec4 frag_emissive;
#endif
// the motion target (attachment 4 of the world pass, RG16 unorm, only when an upscaler is on; an output no attachment backs is dropped): this surface does not move by itself, so it writes the value the clear holds, 1.0 in x = "no motion of its own" (the motion pass then takes the camera motion)
layout(location = 4) out vec2 frag_velocity;

void main()
{
#ifdef GB_MOTION
    frag_velocity = rk_motion_encode(vary_cur, vary_prev, render_res);
#else
    frag_velocity = vec2(1.0, 0.0);
#endif
    mirror_clip(vary_position);
    const vec3 col = vertex_color.rgb * texture(rk_tbl2d[nonuniformEXT(RK_HM(vary_slot))], vary_texcoord0).rgb;
    const vec3 n = normalize(vary_normal);
    frag_albedo = vec4(col, 0.0);
    frag_spec = vec4(vertex_color.a);
    // the octahedral encoding of the viewer (encodeNormal in globalF.glsl)
    frag_normal = vec4(n.xy / sqrt(8.0 * n.z + 8.0) + 0.5, vertex_color.a, 0.34);
#if defined(HAS_EMISSIVE)
    frag_emissive = vec4(0.0, 0.0, 0.0, vary_body_skin * 0.5);       // (alpha 0.5: skin, 0.25: worn and not skin; read only for the optional Realism effects)
#endif
}
