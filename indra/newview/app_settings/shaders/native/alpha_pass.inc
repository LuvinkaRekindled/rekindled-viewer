// alpha_pass.inc: the loose uniform blocks of the native alpha programs (alpha.vert and the alpha fragment shaders include this file, so both stages declare the same blocks).
// Every name and type is the one the viewer's alpha programs use: the viewer's C++ callers set them by name (a member they do not set stays zero).
// ALPHA_LIT (a define of the manifest line) adds what a lit surface needs: the sun, the shadow cascades, the lights.

// ALPHA_PBR (a glTF blend surface: alpha_pbr.vert / alpha_pbr.frag) uses the same probes and screen space reflections as a material one
#if defined(ALPHA_MAT) || (defined(ALPHA_PBR) && !defined(ALPHA_PBR_HUD))
#define ALPHA_REFLECTS 1
#endif

#ifdef HAS_SKIN
#define RK_PALIDS 1
#endif

layout(std140, set = 0, binding = 0) uniform RKLooseUniforms
{
    // the scene table of the record: three buffer addresses (rows, model matrices, texture matrices), written by the draw record
    uvec2 rk_packet_table;
    uvec2 rk_packet_models;
    uvec2 rk_packet_texmats;
#ifdef HAS_SKIN
    uvec2 rk_packet_palids;     // D5 step 4: the frame's palette table by palette id index (an address each, rows.glsl row_palette): a persistent rigged row names its palette by id, so it is not copied every frame
#endif
    mat4 rk_packet_proj;        // the pass's projection (GL clip space), set by the worker (rkvkworker.cpp geo_draw / geo_alpha_draw) for a rigged draw and a worn rigid one (rows.glsl slot_anchor); all zeros where nothing set it
#ifdef ALPHA_PBR
    uvec2 rk_packet_pbr;        // the glTF material rows of the record (10 vec4 a row: four texture transforms, roughness / metallic / emissive, the cutoff)
#endif
#ifdef GB_MOTION
    // a rigged draw of the G-buffer that writes motion (the viewer sets these on the program before the draw record: LLRenderPass::pushGeometryPackets): the unjittered view projection of this frame and of the one
    // before, and the render size in pixels
    mat4 view_proj_cur;
    mat4 view_proj_prev;
    vec2 render_res;
#ifndef HAS_SKIN
    uvec2 rk_packet_motion;     // a draw that is not rigged: the table of the frame's moving model matrices (this frame's and last frame's, rows.glsl MotionTable), set by the worker with the draw
#endif
#endif
#ifdef PBR_PREVIEW
    // the material preview (alpha_pbr_preview.vert): the material of the draw as loose values (the row of the pull program): the texture transforms (scale and rotation, offset) and the factors
    vec4 texture_base_color_transform[2];
    vec4 texture_normal_transform[2];
    vec4 texture_metallic_roughness_transform[2];
    vec4 texture_emissive_transform[2];
    vec3 emissiveColor;
    float metallicFactor;
    float roughnessFactor;
#endif

    // the sky of the pass (the haze and the sun/moon terms)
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
    float sky_hdr_scale;

    // the water plane (eye space), the water fog, and the clip plane of a mirror view
    vec4 waterPlane;
    float waterSign;
    vec4 waterFogColor;
    float waterFogDensity;
    float waterFogKS;
    float mirror_flag;
    vec4 clipPlane;

#ifdef AVATAR_PASS
    // the system avatar (avatar.vert): the projection (its palette matrices are in eye space) and, with the cloth on, the wind of the clothing
    mat4 projection_matrix;
#ifdef AVATAR_CLOTH
    vec4 gWindDir;
    vec4 gSinWaveParams;
    vec4 gGravity;
#endif
#endif

#ifdef PBR_TERRAIN_PASS
    // the PBR terrain (pbrterrain.vert / .frag): the four materials' texture transforms (5 floats each: scale, rotation, offset), the paint map's scale, the materials' factors
    vec4 terrain_texture_transforms[5];
    float region_scale;
    vec4 baseColorFactors[4];
    vec4 metallicFactors;
    vec4 roughnessFactors;
    vec3 emissiveColors[4];
    vec4 minimum_alphas;
#endif

#ifdef TERRAIN_PASS
    // the legacy terrain (terrain.vert): the plane the detail textures are projected from (the texture matrix is not a uniform here: the pull path takes it from the row, row_texture_matrix)
    vec4 object_plane_s;
    vec4 object_plane_t;
#endif

#ifdef ALPHA_IMPOSTOR
    int classic_mode;                   // (the impostor render's colour scale: alpha_impostor.frag)
#endif

#ifdef ALPHA_LIT
    int classic_mode;
    float sky_sunlight_scale;
    float sky_ambient_scale;
    vec3 sun_dir;
    vec3 moon_dir;
    vec2 screen_res;

    // the sun shadow cascades
    mat4 shadow_matrix[6];
    vec4 shadow_clip;
    vec2 shadow_res;
    float shadow_bias;
    float shadow_offset;

    // the hardware light slots (slot 1: the avatar backlight, 2-7: the nearest local lights when there is no list)
    vec4 light_position[8];
    vec3 light_direction[8];
    vec4 light_attenuation[8];
    vec3 light_diffuse[8];

    // the light list of the view (LLRender::setAlphaLights): three vec4 a light, alpha_light_count -1: no list
    int alpha_light_count;
    vec4 alpha_lights[192];

    // the lamps of the list sorted into 32 x 18 screen tiles and 32 depth bands (LLRender::buildAlphaGrid): 64 bits each, two to a vec4, the tiles first
    vec4 alpha_grid_proj;           // P00, P11, P20, P21 of the projection it was made for; x 0: no grid, the whole list
    vec4 alpha_light_grid[304];
#endif

#ifdef ALPHA_PROBES
    mat3 env_mat;               // world to the probes' frame (the sky's rotation)
    float max_probe_lod;
    int cube_snapshot;
#endif

#if defined(ALPHA_REFLECTS) && defined(SSR)
    // screen space reflections: the previous frame's camera (the picture and depth are its), the marcher's settings
    mat4 projection_matrix;
    mat4 inv_proj;
    mat4 inv_modelview_delta;
    float iterationCount;
    float rayStep;
    float distanceBias;
    float depthRejectBias;
    float adaptiveStepMultiplier;
    float ssrTraceMode;                 // bits of the improved reflection trace (pipeline.cpp ssr_trace_mode_bits): 1 water, 2 other surfaces (read here), 4 water takes fewer steps
#endif

#ifdef RK_RT_QUERY
    // a session with ray queries (the manifest option rtquery): the sun shadow of a transparent surface is a ray (lib/shadow_alpha.glsl); the alpha pass sets the sun disc, the samples and the limits by name
#include "lib/rt_uniforms.inc"
#endif
    float rk_tie;           // the tie break of nearly coplanar surfaces (rk_native.glsl RK_TIE; the setting RKDepthTieBreak)
};

#ifdef ALPHA_LIT
// the lamps that can reach a point in view space: those of its screen tile that are also in its depth band
uvec2 alpha_lights_near(vec3 pos)
{
    if (alpha_grid_proj.x == 0.0)
    {
        return uvec2(0xffffffffu);
    }
    const float depth = max(-pos.z, 0.5);
    const vec2 ndc = alpha_grid_proj.xy * pos.xy / depth - alpha_grid_proj.zw;
    const ivec2 tile = clamp(ivec2((ndc * 0.5 + 0.5) * vec2(32.0, 18.0)), ivec2(0), ivec2(31, 17));
    const int at = tile.y * 32 + tile.x;
    const int band = clamp(int(log2(depth * 2.0) * 3.2), 0, 31);
    const vec4 t = alpha_light_grid[at >> 1];
    const vec4 b = alpha_light_grid[288 + (band >> 1)];
    return floatBitsToUint((at & 1) != 0 ? t.zw : t.xy) & floatBitsToUint((band & 1) != 0 ? b.zw : b.xy);
}
#endif

#ifdef ALPHA_PROBES
#include "lib/probe_block.glsl"
#endif

layout(std140, set = 0, binding = 6) uniform RKLooseMaterial
{
#ifdef HIGHLIGHT_PASS
    vec4 color;                 // the highlight colour of the draw (the Highlight Transparent view: highlight.frag)
#else
    float minimum_alpha;        // the alpha cutoff of the draw (changes with the draw: its own block)
#endif
};

#if defined(ALPHA_LIT) || defined(ALPHA_PROBES) || defined(AVATAR_PASS)
layout(std140, set = 0, binding = 5) uniform RKLooseDraw
{
#ifdef AVATAR_PASS
    uint rk_ti_diffuseMap;              // the body part's texture
#endif
#ifdef PBR_PREVIEW
    // the material preview: the matrices of the draw and the material's textures (the slots a row of the pull program holds)
    mat4 modelview_matrix;
    mat4 modelview_projection_matrix;
    mat3 normal_matrix;
    mat4 texture_matrix0;
    uint rk_ti_diffuseMap;
    uint rk_ti_bumpMap;
    uint rk_ti_specularMap;
    uint rk_ti_emissiveMap;
#endif
#ifdef MASK_NOCOLOR
    // a mesh drawn by range under the matrices of the pass (mask_nocolor.vert): the draw's own matrices, loose
    mat4 modelview_projection_matrix;
    mat4 texture_matrix0;
    mat3 normal_matrix;
#endif
#ifdef ALPHA_LIT
    uint rk_ti_shadow_shadowMap0;
    uint rk_ti_shadow_shadowMap1;
    uint rk_ti_shadow_shadowMap2;
    uint rk_ti_shadow_shadowMap3;
#endif
#ifdef ALPHA_PROBES
    uint rk_ti_cubearray_irradianceProbes;
    uint rk_ti_cubearray_reflectionProbes;
#ifdef HERO_PROBES
    uint rk_ti_cubearray_heroProbes;
    uint rk_ti_mirrorView;              // the planar mirror's reflected view (the old programs' sampler mirrorView)
#endif
#endif
#ifdef ALPHA_MAT
    uint rk_ti_lightFunc;               // the sun's specular lobe table
#endif
#ifdef ALPHA_PBR
    uint rk_ti_brdfLut;                 // the split sum lookup of the image based light (x: scale of the specular colour, y: bias)
#endif
#if defined(ALPHA_REFLECTS) && defined(SSR)
    uint rk_ti_sceneMap;                // the previous frame's picture and depth
    uint rk_ti_sceneDepth;
#endif
};
#endif
