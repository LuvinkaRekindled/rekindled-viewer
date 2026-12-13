// avatar_alpha.frag: the system avatar's blended parts (the alpha pass of the avatar pool: clothing layers, the skin's alpha layers): the body part's texture, lit as every other lit transparent surface
// (lib/shade_lit.glsl: the sky, the sun with its cascade shadow, the view's lights, the air or water between it and the eye). A translation of "Deferred Avatar Alpha Shader" (deferred/alphaF.glsl with
// IS_AVATAR_SKIN, USE_DIFFUSE_TEX): no vertex colour (white), the alpha cutoff of the draw, no water clip (an avatar is not clipped against the water plane). Pairs with avatar.vert (AVATAR_PASS, no cloth).
// What is different: the lit shading is the function the object programs share (alpha_lit.frag), not a copy.

#include "alpha_pass.inc"
#include "lib/color.glsl"
#include "lib/clip.glsl"
#include "lib/atmos.glsl"
#include "lib/fog.glsl"
#include "lib/shadow.glsl"
#include "lib/shadow_alpha.glsl"
#include "lib/light.glsl"
#ifdef ALPHA_PROBES
#include "lib/probe.glsl"
#endif
#include "lib/shade_lit.glsl"

layout(location = 0) in vec3 vary_position;
layout(location = 1) in vec2 vary_texcoord0;
layout(location = 2) in vec3 vary_normal;
#ifdef GB_MOTION
layout(location = 14) in vec4 vary_cur;
layout(location = 15) in vec4 vary_prev;
#endif

layout(location = 0) out vec4 frag_color;
#define COVER_STATIC 0.35      // (the system avatar's clothing alpha moves with the body: the class of a rigged surface)
#include "lib/cover.glsl"

void main()
{
    mirror_clip(vary_position);
    const vec4 texel = texture(rk_tbl2d[nonuniformEXT(RK_HM(rk_ti_diffuseMap))], vary_texcoord0);
    frag_color = shade_lit(vary_position, vary_normal, texel, vec4(1.0));
    rk_write_cover(frag_color.a, 1.0);      // (the system avatar's clothing alpha moves with the body)
#ifdef GB_MOTION
    // the body's own motion (skirt, eyelashes, hair), as avatar.vert gives it to the solid parts
    rk_write_motion(frag_color.a, vary_cur.w > 0.0 && vary_prev.w > 0.0, (vary_prev.xy / vary_prev.w - vary_cur.xy / vary_cur.w) * 0.5 * render_res);
#endif
}
