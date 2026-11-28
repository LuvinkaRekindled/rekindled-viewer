// avatar_shadow.vert: the system avatar's body parts (skin, hair, eyes, eyelashes) in the shadow passes, from the geometry packet path: one row of the record a body part, drawn as an indexed draw (the rigged form of
// the geometry record: the hardware reads the indices, gl_VertexIndex is the vertex), skinned by the part's joint palette and projected by the record's model block 0 (the pass's view and view projection).
// Stands in for the pull programs "Deferred Avatar Shadow Shader pull", "Deferred Avatar Alpha Shadow Shader pull" and "Deferred Avatar Alpha Mask Shadow Shader pull" (deferred/avatarShadowV.glsl and
// avatarAlphaShadowV.glsl with RK_VERTEX_PULL). Define SHADOW_ALPHA: the two alpha tested ones, which need the texture coordinate, the texture slot of the row and (SHADOW_COLOR_ALPHA) its colour alpha
// (avatar_shadow.frag). The old programs also skinned the normal (three dot products and a normalize that nothing read) and handed the fragment stage `pos_w` and `target_pos_x` for the dither of the semi
// transparent parts: the fragment stage takes the pixel column from gl_FragCoord now, so the vertex stage hands over the texture coordinate only.
// The palette is the row's (a palette of the frame's shared list, named by the worker from the id of the entry): joint i has its three rows (a vec4 each, the three coefficients and the translation) at 3 * i,
// 3 * i + 1 and 3 * i + 2, in WORLD space (before 2026-11-29 the palette was a uniform block in eye space and the projection a uniform). A part without weights is a palette of one joint (row.joints == 1).
// The weight of a vertex is one float: the joint number in the integer part, the share of the next joint in the fraction.

#include "lib/rows.glsl"

#include "avatar_shadow.inc"

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer RowFloats { float f[]; };

#ifdef SHADOW_ALPHA
layout(location = 0) out vec2 vary_texcoord0;
layout(location = 1) flat out uint vary_slot;
#ifdef SHADOW_COLOR_ALPHA
layout(location = 2) flat out float vary_color_alpha;
#endif
#endif

void main()
{
    const Row row = RowTable(rk_packet_table).r[gl_InstanceIndex];
    const ModelBlock model = ModelTable(rk_packet_models).m[row.model];
    const uint index = uint(gl_VertexIndex);
    const vec4 pos_in = vec4(RowVec4(row.positions).v[index].xyz, 1.0);

    // a NaN or out of range weight reads joint 0 (the vertex data is rewritten every update); joint 14 blends with itself
    float wx = 0.0;
    if (row.joints > 1u)
    {
        wx = RowFloats(row.weights).f[index];
        if (!(wx >= 0.0 && wx <= 14.0))
        {
            wx = 0.0;
        }
    }
    const uint i = uint(floor(wx));
    const uint n = min(i + 1u, 14u);
    const float x = fract(wx);
    RowVec4 palette = RowVec4(row.palette);
    vec4 t0 = palette.v[3u * i];
    vec4 t1 = palette.v[3u * i + 1u];
    vec4 t2 = palette.v[3u * i + 2u];
    if (x > 0.0)
    {
        t0 = mix(t0, palette.v[3u * n], x);
        t1 = mix(t1, palette.v[3u * n + 1u], x);
        t2 = mix(t2, palette.v[3u * n + 2u], x);
    }
    gl_Position = model.mvp * vec4(dot(t0, pos_in), dot(t1, pos_in), dot(t2, pos_in), 1.0);
    // GL clip space z is [-w, w], Vulkan's is [0, w]: the viewer's own vertex shaders get this line from the translator, a native one does it itself (see alpha.vert)
    RK_CLIP_Z_STD(gl_Position);
#ifdef SHADOW_ALPHA
    vary_texcoord0 = RowVec2(row.texcoords).t[index];
    vary_slot = row.slots.x & 0xFFFFu;
#ifdef SHADOW_COLOR_ALPHA
    vary_color_alpha = row.specular.w;
#endif
#endif
}
