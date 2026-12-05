/**
 * @file lldrawpoolalpha.cpp
 * @brief LLDrawPoolAlpha class implementation
 *
 * $LicenseInfo:firstyear=2002&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"

#include "lldrawpoolalpha.h"
#include "llviewerpartsim.h"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include "rkvkplatform.h"

#include "rkrenderheaders.h"
#include "llviewercontrol.h"
#include "llcriticaldamp.h"
#include "llfasttimer.h"
#include "llrender.h"

#include "llcubemap.h"
#include "llsky.h"
#include "lldrawable.h"
#include "llface.h"
#include "llviewercamera.h"
#include "llviewertexturelist.h"    // For debugging
#include "llviewerobjectlist.h" // For debugging
#include "llviewerwindow.h"
#include "rkitemcensus.h"
#include "pipeline.h"
#include "rkvkbridge.h"          // <FS> rtShadowMode()
#include "rkalphatransient.h"      // <FS> S5f F3
#include "llviewershadermgr.h"
#include "llviewerregion.h"
#include "lldrawpoolwater.h"
#include "llspatialpartition.h"
#include "rkrendercommonfunc.h"
#include "llvoavatar.h"
#include "gltfscenemanager.h"

#include "llenvironment.h"
#include "glm/gtc/type_ptr.hpp"
#include "rkdiag.h"        // <FS> RK_DIAG: the statistics lines are off unless RK_VK_DIAG is set

bool LLDrawPoolAlpha::sShowDebugAlpha = false;
bool LLDrawPoolAlpha::sShowDebugAlphaRigged = false;

#define current_shader (RKShaderProgram::sCurBoundShaderPtr)

LLVector4 LLDrawPoolAlpha::sWaterPlane;

// minimum alpha before discarding a fragment
static const F32 MINIMUM_ALPHA = 0.004f; // ~ 1/255

// minimum alpha before discarding a fragment when rendering impostors
static const F32 MINIMUM_IMPOSTOR_ALPHA = 0.1f;

LLDrawPoolAlpha::LLDrawPoolAlpha(U32 type) :
        LLRenderPass(type),
        mColorSFactor(LLRender::BF_UNDEF), mColorDFactor(LLRender::BF_UNDEF),
        mAlphaSFactor(LLRender::BF_UNDEF), mAlphaDFactor(LLRender::BF_UNDEF)
{

}

LLDrawPoolAlpha::~LLDrawPoolAlpha()
{
}


void LLDrawPoolAlpha::prerender()
{
    mShaderLevel = LLViewerShaderMgr::instance()->getShaderLevel(LLViewerShaderMgr::SHADER_OBJECT);
}

S32 LLDrawPoolAlpha::getNumPostDeferredPasses()
{
    return 1;
}

// set some common parameters on the given shader to prepare for alpha rendering
extern S32 rrAlphaSunOld();    // pipeline.cpp: test switch, 1 = the old one hard sun ray


static void prepare_alpha_shader(RKShaderProgram* shader, bool deferredEnvironment, F32 water_sign)
{
    static LLCachedControl<F32> displayGamma(gSavedSettings, "RenderDeferredDisplayGamma");
    F32 gamma = displayGamma;

    static LLStaticHashedString waterSign("waterSign");

    // Does this deferred shader need environment uniforms set such as sun_dir, etc. ?
    // NOTE: We don't actually need a gbuffer since we are doing forward rendering (for transparency) post deferred rendering
    // TODO: bindDeferredShader() probably should have the updating of the environment uniforms factored out into updateShaderEnvironmentUniforms()
    // i.e. shaders\class1\deferred\alphaF.glsl
    if (deferredEnvironment)
    {
        shader->mCanBindFast = false;
    }
    // <FS> the environment uniforms of the program (the eye space water and mirror planes: they depend on the modelview of the view being drawn) are made again now, for THIS pass: the first bind after an environment
    // update takes them with whatever view was current then (an avatar impostor's camera, a probe), and the program would keep them for the main view's pass (leaves cut by a plane of another view)
    shader->mUniformsDirty = true;
    shader->bind();
    shader->uniform1f(LLShaderMgr::DISPLAY_GAMMA, (gamma > 0.1f) ? 1.0f / gamma : (1.0f / 2.2f));
    // <FS> a skinned blended program (GB_MOTION in the native manifest: lib/cover.glsl writes its own screen motion into the blended pass's motion attachment) takes this frame's and last frame's unjittered view projection and the render size
    {
        extern bool rk_motion_fold_uniforms(RKShaderProgram* program);
        rk_motion_fold_uniforms(shader);
        extern void rk_tie_uniform(RKShaderProgram* program);
        rk_tie_uniform(shader);       // (the tie break of nearly coplanar surfaces, reversed depth only)
    }

    if (RKVkBridge::rtShadowMode())
    {
        // <FS> ray traced sun shadows on alpha blended surfaces (hair, glass, flat decals like a logo on the floor): these shaders used to leave the sun's size and the sample count at 0 and trace ONE HARD ray, so
        // the shadow of a leaf fell crisp on the hair while the opaque surfaces next to it (skin, clothes, the ground) get the soft sun disc of the lightmap, accumulated and blurred. They get the same
        // sun disc now, with more rays per pixel because nothing blurs or accumulates what they trace. Test switch (third number of rr-debug.txt): 1 = the old single hard ray (set explicitly: uniforms
        // stay in the program), 0 and 2 = a disc twice the sun's (the default), 3 / 4 = 4 / 8 times with more rays (the lightmap's blur softens the ground more than the sun disc alone does).
        const S32 alpha_sun = rrAlphaSunOld();
        static LLCachedControl<F32> rt_softness(gSavedSettings, "RenderRTShadowSoftness", 0.35f);
        static LLCachedControl<S32> rt_samples(gSavedSettings, "RenderRTShadowSamples", 1);
        static LLStaticHashedString radius_s("rt_sun_radius"), samples_s("rt_sun_samples"), frame_s("rt_noise_frame");
        F32 scale = 2.f;                    // chosen by eye (the user, plaza: a logo on the floor next to the ground): twice the sun disc, 6 rays per sample setting
        static LLCachedControl<S32> alpha_rays(gSavedSettings, "RenderRTShadowAlphaRays", 1);
        S32 samples = alpha_rays() > 0 ? alpha_rays() : rt_samples() * 6;      // (one jittered ray by default: doc/vulkan/MAINTHREAD-candidates.md, the alpha sun ray count; 0 = the old 12)
        if (alpha_sun == 3) { scale = 4.f; samples = rt_samples() * 6; }
        else if (alpha_sun == 4) { scale = 8.f; samples = rt_samples() * 6; }
        else if (alpha_sun >= 5 && alpha_sun <= 8) { samples = alpha_sun == 5 ? 6 : (alpha_sun == 6 ? 3 : (alpha_sun == 7 ? 2 : 1)); }       // test (rr-debug.txt third number): the default disc with 6 / 3 / 2 rays, 8: ONE ray on the disc (a different point of it every frame, the upscaler averages)
        shader->uniform1f(radius_s, alpha_sun == 1 ? 0.f : tanf(llclamp(rt_softness() * scale, 0.f, 20.f) * DEG_TO_RAD));
        shader->uniform1i(samples_s, alpha_sun == 1 ? 1 : llclamp(samples, 1, 16));
        {
            const S32 noise = RKVkBridge::rtSunNoise();     // rt-debug.txt sunnoise: 1 every frame (default), 2 every 4th frame, 0 a fixed pattern (the same key as the sun lightmap pass)
            shader->uniform1f(frame_s, (LLPipeline::sDLSS && noise != 0) ? (F32)((noise == 2 ? (gPipeline.mJitterIndex / 4) : gPipeline.mJitterIndex) % 64) : 0.f);
        }
        static LLCachedControl<F32> rt_lod_near(gSavedSettings, "RenderRTShadowAlphaLodNear", 4.f);
        static LLCachedControl<F32> rt_lod_far(gSavedSettings, "RenderRTShadowAlphaLodFar", 20.f);
        static LLStaticHashedString lod_s("rt_sun_lod");
        shader->uniform2f(lod_s, alpha_sun == 1 ? 0.f : rt_lod_near(), rt_lod_far());
        static LLCachedControl<F32> rt_max_dist(gSavedSettings, "RenderRTShadowAlphaMaxDistance", 48.f);
        static LLStaticHashedString maxdist_s("rt_sun_maxdist");
        shader->uniform1f(maxdist_s, rt_max_dist());
        static LLStaticHashedString alpha_pass_s("rt_sun_alpha");
        shader->uniform1f(alpha_pass_s, 1.f);        // <FS> a blended surface (hair): its sun ray starts off the surface by RK_RT_SUN_BIAS_ALPHA, not RK_RT_SUN_BIAS (cards must not shade the cards next to them)
        static LLStaticHashedString self_off_s("rt_sun_self_off");
        const S32 self = RKVkBridge::rtSunSelfShadow();
        shader->uniform1f(self_off_s, self == 0 ? 1.f : (self == 2 ? 2.f : 0.f));      // rt-debug.txt sunself=0: the avatar self shadow work off, 2: on with the full hair walk (same-lap cost A/Bs)
        static LLStaticHashedString pen_rays_s("rt_sun_pen_rays");
        {
            // <FS> the rays of a pixel whose first ray met a close skinned surface (hair on the face): 2 while the upscaler accumulates the noise (laps of 2026-11-03: sun program -0.5 ms, rigged alpha -0.9 ms, the user: fine by eye),
            // the shader's 8 without it (a snapshot, no upscaler). rt-debug.txt penrays=N overrides (8 = the old number)
            extern bool gSnapshot;
            const S32 pen = RKVkBridge::rtSunPenRays();
            shader->uniform1i(pen_rays_s, pen > 0 ? pen : ((LLPipeline::sDLSS && !gSnapshot) ? 2 : 0));
        }
    }

    if (LLPipeline::sRenderingHUDs)
    { // for HUD attachments, only the pre-water pass is executed and we never want to clip anything
        LLVector4 near_clip(0, 0, -1, 0);
        shader->uniform1f(waterSign, 1.f);
        shader->uniform4fv(LLShaderMgr::WATER_WATERPLANE, 1, near_clip.mV);
    }
    else
    {
        shader->uniform1f(waterSign, water_sign);
        shader->uniform4fv(LLShaderMgr::WATER_WATERPLANE, 1, LLDrawPoolAlpha::sWaterPlane.mV);
    }

    if (LLPipeline::sImpostorRender)
    {
        shader->setMinimumAlpha(MINIMUM_IMPOSTOR_ALPHA);
    }
    else
    {
        shader->setMinimumAlpha(MINIMUM_ALPHA);
    }
    //also prepare rigged variant
    if (shader->mRiggedVariant && shader->mRiggedVariant != shader)
    {
        prepare_alpha_shader(shader->mRiggedVariant, deferredEnvironment, water_sign);
    }
}

extern bool gCubeSnapshot;

void LLDrawPoolAlpha::renderPostDeferred(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;

    if (LLPipeline::isWaterClip() && getType() == LLDrawPool::POOL_ALPHA_PRE_WATER)
    { // don't render alpha objects on the other side of the water plane if water is opaque
        return;
    }

    F32 water_sign = 1.f;

    if (getType() == LLDrawPool::POOL_ALPHA_PRE_WATER)
    {
        water_sign = -1.f;
    }

    if (LLPipeline::sUnderWaterRender)
    {
        water_sign *= -1.f;
    }

    // prepare shaders
    llassert(LLPipeline::sRenderDeferred);

    // <FS> S5g: the pull programs are primed (prepare_alpha_shader) by renderAlpha when a run first binds them in a pass: only the programs a pass uses, in that pass's own view
    mWaterSign = water_sign;

    // explicitly unbind here so render loop doesn't make assumptions about the last shader
    // already being setup for rendering
    RKShaderProgram::unbind();

    if (!LLPipeline::sRenderingHUDs)
    {
        // first pass, render rigged objects only and render to depth buffer
        forwardRender(true);
    }

    // second pass, regular forward alpha rendering
    forwardRender();

    if (mFringePending)
    {   // <FS> the soft part of the rigged alpha (below the depth cutoff), over the static alpha it was left out of: see forwardRender
        mFringePending = false;
        forwardRender(true, true);
    }

    // final pass, render to depth for depth of field effects
    if (!LLPipeline::sImpostorRender && LLPipeline::RenderDepthOfField && !gCubeSnapshot && !LLPipeline::sRenderingHUDs && getType() == LLDrawPool::POOL_ALPHA_POST_WATER)
    {
        // mask off color buffer writes as we're only writing to depth buffer
        gRender.setColorMask(false, false);

        // If the face is more than 90% transparent, then don't update the Depth buffer for Dof
        // We don't want the nearly invisible objects to cause of DoF effects
        renderAlpha(getVertexDataMask() | LLVertexBuffer::MAP_TEXTURE_INDEX | LLVertexBuffer::MAP_TANGENT | LLVertexBuffer::MAP_TEXCOORD1 | LLVertexBuffer::MAP_TEXCOORD2,
            true); // <--- discard mostly transparent faces

        gRender.setColorMask(true, false);
    }
}

// <FS> contact shadows from see-through hair (doc/vulkan/PLAN-contact-hair.md): the rigged alpha's depth, as the depth only pass of forwardRender draws it, but before the lighting and into the target the caller
// bound, with the camera's matrices. Only avatars within max_distance (a contact shadow is some centimetres long), only texels of at least `cutoff` alpha, only the plain blend (a glow like blend is given a
// minimum alpha of 0: its whole card would cast)
void LLDrawPoolAlpha::renderContactHairDepth(F32 max_distance, F32 cutoff)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;

    mWaterSign = LLPipeline::sUnderWaterRender ? -1.f : 1.f;
    mFringePass = false;
    mDepthCutoff = cutoff;
    mDepthCutoffShaders.clear();
    mContactHairDistance = max_distance;

    mColorSFactor = LLRender::BF_SOURCE_ALPHA;
    mColorDFactor = LLRender::BF_ONE_MINUS_SOURCE_ALPHA;
    mAlphaSFactor = LLRender::BF_ZERO;
    mAlphaDFactor = LLRender::BF_ONE_MINUS_SOURCE_ALPHA;
    {
        RKRenderPresetPipelineAlpha gls_pipeline_alpha;
        RKShaderProgram::unbind();
        gRender.blendFunc(mColorSFactor, mColorDFactor, mAlphaSFactor, mAlphaDFactor);
        gRender.setColorMask(false, false);
        renderAlpha(getVertexDataMask() | LLVertexBuffer::MAP_TEXTURE_INDEX | LLVertexBuffer::MAP_TANGENT | LLVertexBuffer::MAP_TEXCOORD1 | LLVertexBuffer::MAP_TEXCOORD2, true, true);

        // every shader that drew with the cutoff goes back to the usual one
        RKShaderProgram::unbind();
        mDepthCutoff = 0.f;
        mContactHairDistance = 0.f;
        for (RKShaderProgram* shader : mDepthCutoffShaders)
        {
            shader->bind();
            shader->setMinimumAlpha(MINIMUM_ALPHA);
        }
        mDepthCutoffShaders.clear();
        RKShaderProgram::unbind();
        gRender.setColorMask(true, true);
    }
}

// <FS> is there any static alpha blended draw to be drawn after the rigged ones (foliage, glass, particles...)?
bool LLDrawPoolAlpha::hasStaticAlpha()
{
    for (LLCullResult::sg_iterator i = gPipeline.beginAlphaGroups(); i != gPipeline.endAlphaGroups(); ++i)
    {
        LLSpatialGroup* group = *i;
        if (group && !group->isDead() && (rk_group_has_static_alpha(group) || !group->mParticleRuns.empty()))
        {
            return true;
        }
    }
    return false;
}

void LLDrawPoolAlpha::forwardRender(bool rigged, bool fringe)
{
    gPipeline.enableLightsDynamic();

    RKRenderPresetPipelineAlpha gls_pipeline_alpha;

    //enable writing to alpha for emissive effects
    gRender.setColorMask(true, true);

    // <FS> Hair halo. The rigged pass writes depth so that rigged layers hide each other and the static alpha drawn after it (foliage behind the avatar) is cut away
    // behind them, but every fragment above 1/255 alpha wrote it: the nearly transparent texels around hair strands then cut a halo of the mesh edge out of the foliage
    // behind. With static alpha to draw afterwards the rigged alpha is now drawn in three steps: (1) a depth only pass that writes depth just where the texture alpha
    // reaches the cutoff, (2) the colour of those texels (alpha >= cutoff) against that depth, (3) after the static alpha, the colour of the soft texels (alpha below
    // the cutoff) over everything, rejected where step 1 wrote depth (same triangles, drawn a little farther, depth test LESS). Foliage behind the soft part of the hair is
    // then under it, as it should be, and the cutoff can stay high enough that semi transparent front hair does not hide the layers behind it.
    static LLCachedControl<F32> rigged_depth_cutoff(gSavedSettings, "RenderRiggedAlphaDepthCutoff", 0.33f);
    // The depth only pass (RenderRiggedAlphaDepthPrepass, off by default: it skins the rigged alpha a second time, 1 ms of GPU in a crowd) makes the depth of the rigged layers independent of their
    // draw order; without it the colour pass itself writes depth for the texels at or above the cutoff, in draw order, as the viewer always did (with the cutoff instead of 1/255).
    static LLCachedControl<bool> rigged_prepass(gSavedSettings, "RenderRiggedAlphaDepthPrepass", false);
    const bool split = rigged && !fringe && rigged_depth_cutoff() > 0.f && !LLPipeline::sImpostorRender && !gCubeSnapshot && !LLPipeline::sRenderingHUDs && hasStaticAlpha();
    const bool depth_prepass = split && rigged_prepass();
    if (split)
    {
        mFringePending = true;
        mDepthCutoff = rigged_depth_cutoff();
        mDepthCutoffShaders.clear();
    }

    bool write_depth = (rigged && !depth_prepass && !fringe) ||
        LLDrawPoolWater::sSkipScreenCopy
        // we want depth written so that rendered alpha will
        // contribute to the alpha mask used for impostors
        || LLPipeline::sImpostorRenderAlphaDepthPass
        || getType() == LLDrawPoolAlpha::POOL_ALPHA_PRE_WATER; // needed for accurate water fog
    if (fringe)
    {
        write_depth = false;
    }

    RKRenderState::DepthScope depth(true, write_depth ? true : false, fringe ? RKRenderState::CompareOp::Less : RKRenderState::CompareOp::LessEqual);

    mColorSFactor = LLRender::BF_SOURCE_ALPHA;           // } regular alpha blend
    mColorDFactor = LLRender::BF_ONE_MINUS_SOURCE_ALPHA; // }
    mAlphaSFactor = LLRender::BF_ZERO;                         // } glow suppression
    mAlphaDFactor = LLRender::BF_ONE_MINUS_SOURCE_ALPHA;       // }
    gRender.blendFunc(mColorSFactor, mColorDFactor, mAlphaSFactor, mAlphaDFactor);

    if (rigged && !fringe && mType == LLDrawPool::POOL_ALPHA_POST_WATER)
    { // draw GLTF scene to depth buffer before rigged alpha
        RK_GPU_TIMER_ZONE("alpha: gltf scene depth"); // <FS>
        LL::GLTFSceneManager::instance().render(false, false);
        LL::GLTFSceneManager::instance().render(false, true);
        LL::GLTFSceneManager::instance().render(false, false, true);
        LL::GLTFSceneManager::instance().render(false, true, true);
    }

    if (depth_prepass)
    {
        RK_GPU_TIMER_ZONE("alpha: rigged depth");
        gRender.setColorMask(false, false);
        {
            RKRenderState::DepthScope prepass_depth(true, true);
            // the colour pass draws the same triangles and tests with LEQUAL: written a hair farther so that no rounding between the two passes makes them fail
            RKRenderState::PolygonOffsetScope offset(true);
            gRender.setPolygonOffset(1.f, 4.f);
            renderAlpha(getVertexDataMask() | LLVertexBuffer::MAP_TEXTURE_INDEX | LLVertexBuffer::MAP_TANGENT | LLVertexBuffer::MAP_TEXCOORD1 | LLVertexBuffer::MAP_TEXCOORD2, true, true);
        }
        gRender.setColorMask(true, true);
        gRender.setPolygonOffset(0.f, 0.f);

        RKShaderProgram::unbind();
    }

    // If the face is more than 90% transparent, then don't update the Depth buffer for Dof
    // We don't want the nearly invisible objects to cause of DoF effects
    {
        // <FS> GPU timer zone per alpha pass
        RK_GPU_TIMER_ZONE(fringe ? "alpha: rigged fringe" : rigged ? (mType == LLDrawPool::POOL_ALPHA_POST_WATER ? "alpha: rigged (post water)" : "alpha: rigged (pre water)")
                                 : (mType == LLDrawPool::POOL_ALPHA_POST_WATER ? "alpha: static (post water)" : "alpha: static (pre water)"));
        // the soft part: drawn a little farther than the depth only pass wrote the same triangles, so that what wrote depth there fails the strict test
        RKRenderState::PolygonOffsetScope fringe_offset(true, fringe);
        // F3.5c: this alpha pass writes no depth (unless write_depth): its draws sample the depth buffer (soft particles, water fog) and the pass takes the read-only depth layout
        RKRenderState::DepthReadOnlyScope depth_read_only(true, !write_depth);
        if (fringe)
        {
            gRender.setPolygonOffset(1.f, 8.f);
            mFringePass = true;
        }
        renderAlpha(getVertexDataMask() | LLVertexBuffer::MAP_TEXTURE_INDEX | LLVertexBuffer::MAP_TANGENT | LLVertexBuffer::MAP_TEXCOORD1 | LLVertexBuffer::MAP_TEXCOORD2, false, rigged);
        mFringePass = false;
        if (fringe)
        {
            gRender.setPolygonOffset(0.f, 0.f);
        }
    }

    if (split)
    {   // every shader that drew with the cutoff goes back to the usual one (the static alpha and the soft part do not set it again)
        RKShaderProgram::unbind();
        mDepthCutoff = 0.f;
        for (RKShaderProgram* shader : mDepthCutoffShaders)
        {
            shader->bind();
            shader->setMinimumAlpha(MINIMUM_ALPHA);
        }
        mDepthCutoffShaders.clear();
        RKShaderProgram::unbind();
    }

    gRender.setColorMask(true, false);

    if (!rigged && (LLPipeline::sRenderingHUDs || getType() == LLDrawPoolAlpha::POOL_ALPHA_POST_WATER))
    { //render "highlight alpha" on final non-rigged pass for non-HUDs (HUDs only run pre-water alpha pass)
        // NOTE -- hacky call here protected by !rigged instead of alongside "forwardRender"
        // so renderDebugAlpha is executed while gls_pipeline_alpha and depth GL state
        // variables above are still in scope
        renderDebugAlpha();
    }
}

void LLDrawPoolAlpha::renderDebugAlpha()
{
    if (sShowDebugAlpha && !gCubeSnapshot && !LLPipeline::sReflectionRender)
    {
        gHighlightProgram.bind();
        gRender.diffuseColor4f(1, 0, 0, 1);
        gRender.getTexUnit(0)->bindFast(LLViewerFetchedTexture::getSmokeImage());


        renderAlphaHighlight();

        // <FS> K6 B1 step 1: the alpha masked and the invisible draws are table items (the render map no longer lists them in a view the table serves): the same items are drawn again with the colour program's
        // pull twin, one colour a group of types, as the water exclusion pool draws PASS_INVISIBLE (red: the alpha mask and the invisible alpha draws, blue: the material, glTF and fullbright masks, green: the invisible draws). The HUD view
        // lists, prepares and elides these types while this view is on (rk_scene_geo_hud_type), so it draws them the same way.
        {
            RKShaderProgram* color = &gDrawColorProgram;
            static LLStaticHashedString waterSign("waterSign");
            color->bind();
            color->uniform1f(waterSign, 1.f);
            color->uniform4f(LLShaderMgr::DIFFUSE_COLOR, 1, 0, 0, 1);
            pushGeometryPackets(LLRenderPass::PASS_ALPHA_MASK);
            pushGeometryPackets(LLRenderPass::PASS_ALPHA_INVISIBLE);

            // Material alpha mask
            color->uniform4f(LLShaderMgr::DIFFUSE_COLOR, 0, 0, 1, 1);
            pushGeometryPackets(LLRenderPass::PASS_MATERIAL_ALPHA_MASK);
            pushGeometryPackets(LLRenderPass::PASS_NORMMAP_MASK);
            pushGeometryPackets(LLRenderPass::PASS_SPECMAP_MASK);
            pushGeometryPackets(LLRenderPass::PASS_NORMSPEC_MASK);
            pushGeometryPackets(LLRenderPass::PASS_FULLBRIGHT_ALPHA_MASK);
            pushGeometryPackets(LLRenderPass::PASS_GLTF_PBR_ALPHA_MASK);

            color->uniform4f(LLShaderMgr::DIFFUSE_COLOR, 0, 1, 0, 1);
            pushGeometryPackets(LLRenderPass::PASS_INVISIBLE);
            gHighlightProgram.bind();
        }
        gRender.diffuseColor4f(0, 1, 0, 1);
        // <FS:Beq> FIRE-32132 et al. Allow rigged mesh transparency highlights to be toggled
        // <FS> K6 B1 (rigged): the rigged masked and invisible draws are table items too: drawn again with the "Highlight Pull Skin Shader" (its native stand-in: alpha.vert with HAS_SKIN and a flat colour), the
        // palettes the items have from the frame's own bindings; the colours are the old ones (green: the alpha mask and the invisible draws, cyan: the other masks)
        if (sShowDebugAlphaRigged)
        {
            gHighlightPullSkinProgram.bind();
            static LLStaticHashedString waterSign("waterSign");
            gHighlightPullSkinProgram.uniform1f(waterSign, 1.f);
            gHighlightPullSkinProgram.uniform4f(LLShaderMgr::DIFFUSE_COLOR, 0, 1, 0, 1);
            pushGeometryPackets(LLRenderPass::PASS_ALPHA_MASK_RIGGED, true);
            pushGeometryPackets(LLRenderPass::PASS_ALPHA_INVISIBLE_RIGGED, true);

            // Material alpha mask
            gHighlightPullSkinProgram.uniform4f(LLShaderMgr::DIFFUSE_COLOR, 0, 1, 1, 1);
            pushGeometryPackets(LLRenderPass::PASS_MATERIAL_ALPHA_MASK_RIGGED, true);
            pushGeometryPackets(LLRenderPass::PASS_NORMMAP_MASK_RIGGED, true);
            pushGeometryPackets(LLRenderPass::PASS_SPECMAP_MASK_RIGGED, true);
            pushGeometryPackets(LLRenderPass::PASS_NORMSPEC_MASK_RIGGED, true);
            pushGeometryPackets(LLRenderPass::PASS_FULLBRIGHT_ALPHA_MASK_RIGGED, true);
            pushGeometryPackets(LLRenderPass::PASS_GLTF_PBR_ALPHA_MASK_RIGGED, true);

            gHighlightPullSkinProgram.uniform4f(LLShaderMgr::DIFFUSE_COLOR, 0, 1, 0, 1);
            pushGeometryPackets(LLRenderPass::PASS_INVISIBLE_RIGGED, true);
        }
        // </FS:Beq>
        RKShaderProgram::sCurBoundShaderPtr->unbind();
    }
}

// <FS> K6 B1 step 3: the blended alpha draws of the groups that have a current alpha plan (rk_alpha_plan: the fragment's served items) are drawn red from the table: one record of the plans' served ranges
// (the record the alpha loop sends for a run: kind 29, {fragment handle, first item, count} each), drawn with the colour program's pull twin. Returns the groups it drew all of; the old walk below draws
// the others (a group without a plan: a fragment that is not current, a view the table does not serve, a segment the table does not carry).
// (K6 B1: the Batch Size / Texture Animation views draw the same ranges with their own programs and colour: a view says which)
struct AlphaTableView
{
    RKShaderProgram* mStatic = nullptr;
    RKShaderProgram* mRigged = nullptr;
    F32 mColor[4] = { 0.f, 0.f, 0.f, 1.f };
};
static void highlight_alpha_from_table(std::unordered_set<const LLSpatialGroup*> (&drawn)[2], const AlphaTableView* view = nullptr)
{
    drawn[0].clear();
    drawn[1].clear();
    if (!rk_alpha_serving() || (LLPipeline::sRenderingHUDs && !rk_scene_geo_hud_any()))
    {
        return;
    }
    // pass 0: the static draws (the colour program's pull twin, red); pass 1: the rigged ones, when the rigged highlight is on (the "Highlight Pull Skin Shader", orange; the palette bindings of the
    // items are the ones the rigged alpha pass sent this frame, persistent at the worker: only the ranges go)
    for (int rig = 0; rig < 2; ++rig)
    {
    RKShaderProgram* color = rig ? (RKShaderProgram*)(LLDrawPoolAlpha::sShowDebugAlphaRigged && !LLPipeline::sRenderingHUDs ? &gHighlightPullSkinProgram : nullptr) : &gDrawColorProgram;
    if (view)
    {
        color = rig ? view->mRigged : view->mStatic;
    }
    if (!color)
    {
        continue;
    }
    struct Range { U32 mHandle, mFirst, mCount; };
    static thread_local std::vector<Range> ranges;
    ranges.clear();
    for (LLCullResult::sg_iterator i = rig ? gPipeline.beginRiggedAlphaGroups() : gPipeline.beginAlphaGroups(); i != (rig ? gPipeline.endRiggedAlphaGroups() : gPipeline.endAlphaGroups()); ++i)
    {
        LLSpatialGroup* group = *i;
        if (!group || group->isDead() || !group->getSpatialPartition()->mRenderByGroup)
        {
            continue;
        }
        const U32 partition = group->getSpatialPartition()->mPartitionType;
        if (partition == LLViewerRegion::PARTITION_PARTICLE || partition == LLViewerRegion::PARTITION_HUD_PARTICLE)
        {
            continue;
        }
        RKAlphaPlanView plan;
        if (rk_alpha_plan(group, plan, rig != 0) != 1 || plan.mHandle == 0)
        {
            continue;
        }
        bool all_served = true;
        for (U32 sg = 0; sg < plan.mSegCount; ++sg)
        {
            const RKAlphaPlanSeg& seg = plan.mSegs[sg];
            if (seg.mServed)
            {
                ranges.push_back({ plan.mHandle, seg.mRank, seg.mCount });
            }
            else
            {
                all_served = false;
            }
        }
        if (all_served)
        {
            drawn[rig].insert(group);
        }
    }
    if (ranges.empty())
    {
        continue;
    }
    static LLStaticHashedString waterSign("waterSign");
    color->bind();
    color->uniform1f(waterSign, 1.f);
    if (view)
    {
        color->uniform4f(LLShaderMgr::DIFFUSE_COLOR, view->mColor[0], view->mColor[1], view->mColor[2], view->mColor[3]);
    }
    else if (rig)
    {
        color->uniform4f(LLShaderMgr::DIFFUSE_COLOR, 1, 0.5f, 0, 1);
    }
    else
    {
        color->uniform4f(LLShaderMgr::DIFFUSE_COLOR, 1, 0, 0, 1);
    }
    F32 matrices[32];
    memcpy(matrices, glm::value_ptr(gRender.getModelviewMatrix()), 16 * sizeof(F32));
    memcpy(matrices + 16, glm::value_ptr(gRender.getShaderProjectionMatrix()), 16 * sizeof(F32));
    RKVkBridge::ShadowPacketsHeader begin_header;
    begin_header.mKind = 29;
    begin_header.mEntries = 0;
    RKVkBridge::shadowPackets(begin_header, matrices, sizeof(matrices));
    RKVkBridge::ShadowPacketsHeader header;
    header.mKind = 29;
    header.mEntries = (U32)ranges.size();
    header.mPass = rig ? 1 : 0;
    header.mFragment = 0;
    {
        RKRenderState::CullScope cull_face(false, true);        // (both sides: a highlight, not a surface)
        RKVkBridge::shadowPackets(header, ranges.data(), ranges.size() * sizeof(Range));
    }
    }
}

// <FS> K6 B1: the Batch Size and Texture Animation debug views from the scene table (they walked every group's draw infos and drew each with pushVerts). The visible fragments' items of every table type are
// drawn again with the "Debug Batch Pull Shader" (native: alpha.vert + debug_batch.frag): Batch Size gives each draw the colour RKDrawBatch::getDebugColor made for it when its entry was built (carried in the
// table row), Texture Animation tints the draws that have a texture matrix yellow. The blended alpha draws come from the alpha plans' ranges as in the highlight; the rigged ones use the skinned twin.
void rk_render_table_debug()
{
    const bool batch = gPipeline.hasRenderDebugMask(LLPipeline::RENDER_DEBUG_BATCH_SIZE);
    const bool anim = gPipeline.hasRenderDebugMask(LLPipeline::RENDER_DEBUG_TEXTURE_ANIM);
    if (!(batch || anim))
    {
        return;
    }
    for (int view = 0; view < 2; ++view)
    {
        if (view == 0 ? !batch : !anim)
        {
            continue;
        }
        const F32 mode = view == 1 ? 1.f : 0.f;
        RKRenderState::PolygonOffsetScope offset(true);
        gRender.setPolygonOffset(-1.f, 1.f);
        RKRenderState::BlendScope blend(true);
        RKRenderState::DepthScope depth(true, false, RKRenderState::CompareOp::LessEqual);
        RKShaderProgram* programs[2] = { &gDebugBatchPullProgram, &gDebugBatchPullSkinProgram };
        for (int rig = 0; rig < 2; ++rig)
        {
            programs[rig]->bind();
            programs[rig]->uniform4f(LLShaderMgr::DIFFUSE_COLOR, mode, 0, 0, 1);
            for (int tn = 0; tn < rk_scene_geo_type_count(); ++tn)
            {
                const U32 pass = rk_scene_geo_type_pass(tn);
                if (!rig)
                {
                    LLRenderPass::pushGeometryPackets(pass);
                }
                else if (pass != LLRenderPass::PASS_GRASS)
                {
                    LLRenderPass::pushGeometryPackets(pass + 1, true);      // (the rigged variant of a pass type is the next number; grass has none)
                }
            }
        }
        AlphaTableView alpha_view;
        alpha_view.mStatic = programs[0];
        alpha_view.mRigged = !LLPipeline::sRenderingHUDs ? programs[1] : nullptr;
        alpha_view.mColor[0] = mode;
        static thread_local std::unordered_set<const LLSpatialGroup*> table_drawn[2];
        highlight_alpha_from_table(table_drawn, &alpha_view);
        RKShaderProgram::unbind();
    }
}

void LLDrawPoolAlpha::renderAlphaHighlight()
{
    static thread_local std::unordered_set<const LLSpatialGroup*> table_drawn[2];
    highlight_alpha_from_table(table_drawn);
    for (int pass = 0; pass < 2; ++pass)
    { //two passes, one rigged and one not
        const LLVOAvatar* lastAvatar = nullptr;
        U64 lastMeshId = 0;
        bool skipLastSkin = false;

        LLCullResult::sg_iterator begin = pass == 0 ? gPipeline.beginAlphaGroups() : gPipeline.beginRiggedAlphaGroups();
        LLCullResult::sg_iterator end = pass == 0 ? gPipeline.endAlphaGroups() : gPipeline.endRiggedAlphaGroups();

        for (LLCullResult::sg_iterator i = begin; i != end; ++i)
        {
            LLSpatialGroup* group = *i;
            if (group->getSpatialPartition()->mRenderByGroup &&
                !group->isDead() &&
                !table_drawn[pass].count(group))       // (drawn from the table above)
            {
                // (2026-11-12: from the fragment's transient items of the set, no draw info: the set `pass` is the static one, then the rigged one)
                const int highlight_count = rk_alpha_transient_count(group, pass == 1);
                for (int highlight_k = 0; highlight_k < highlight_count; ++highlight_k)
                {
                    RKAlphaTransientDraw params;
                    if (!rk_alpha_transient_draw(group, pass == 1, (U32)highlight_k, params) || !params.mVb)
                    {
                        continue;
                    }

                    bool rigged = (params.mAvatar != nullptr);
                    gHighlightProgram.bind(rigged);

                    if (rigged)
                    {
                        if (!uploadMatrixPalette(params.mAvatar, params.mSkin, lastAvatar, lastMeshId, skipLastSkin))
                        { // failed to upload matrix palette, skip rendering
                            continue;
                        }
                    }

                    // <FS:Beq> FIRE-32132 et al. Allow rigged mesh transparency highlights to be toggled
                    if (rigged && !sShowDebugAlphaRigged)
                    {
                        // if we don't want to show rigged alpha highlights then skip
                        continue;
                    }
                    else if (rigged && sShowDebugAlphaRigged)
                    {
                        // if we do and this is rigged then use a different colour
                        gRender.diffuseColor4f(1, 0.5, 0, 1);
                    }
                    else // NB dangling else to drop through to "normal behaviour"
                    // </FS:Beq>
                    gRender.diffuseColor4f(1, 0, 0, 1);
                    LLRenderPass::applyModelMatrix(params.mModel);
                    params.mVb->setBuffer();
                    params.mVb->drawRange(LLRender::TRIANGLES, params.mStart, params.mEnd, params.mCount, params.mOffset);
                }
            }
        }
    }

    // make sure static version of highlight shader is bound before returning
    gHighlightProgram.bind();
}

extern U32 gFrameCount;

// <FS> GPU particles G1: the order of a record store is written by the GPU (default on since 2026-11-02; RK_VK_GPU_PARTICLE_SORT=0 sorts on the CPU; implies the shader evaluation of G0)
bool rk_particle_sort_on()
{
    static const bool on = []() { const char* v = getenv("RK_VK_GPU_PARTICLE_SORT"); return !v || atoi(v) != 0; }();
    return on;
}

// <FS> S5a: what the alpha loop sent to the scene table (log tag VkScene, every 600 frames)
static struct AlphaSceneStats
{
    U64 mCalls = 0, mRecords = 0, mRanges = 0, mServed = 0, mDropped = 0, mMismatch = 0, mBytes = 0, mGlowServed = 0, mTrRecords = 0, mTrEntries = 0, mTrFromInfo = 0;       // (mTrFromInfo: transient entries made from a group's draw infos, J1 K6 S5c; the rest are particle runs and glow second draws)
    U32 mLast = 0;
} sAlphaScene;

// item E (doc/vulkan/PLAN-crowd-worker-and-gpu.md): the rigged draws of the world's colour pass (and its depth passes) draw a simplified index list when the avatar is far enough for the allowed error
// (rk_rigged_lod_lookup in pipeline.cpp). The lists are made on a background thread (item A's cache); until one is ready the draw's own list is used. RK_VK_RIGLOD=0 keeps every draw's own list.
extern bool rk_rigged_lod_lookup(const GeoRange& r, F32 error_m, F32 unit, U32& ib_name, U32& count);
extern void rk_shadow_lod_sweep_tick();

// How many metres of the world one unit of a rigged mesh's vertex positions is. The simplifier measures its error in those units (the positions of the vertex buffer: the bind shape is applied), and a mesh may
// carry part of its size in its inverse bind matrices, so a unit is not always a metre. Taken from the matrix palette (inverse bind times joint, so the scales of the collision bones of a fitted mesh cancel as
// they do on screen): the longest basis vector over the joints. Measured once a skin, on the first avatar that asks. Main thread only.
static F32 rigged_unit_metres(LLVOAvatar* avatar, const LLMeshSkinInfo* skin)
{
    static std::unordered_map<U64, F32> units;
    auto found = units.find(skin->mHash);
    if (found != units.end())
    {
        return found->second;
    }
    const LLVOAvatar::MatrixPaletteCache& mpc = avatar->updateSkinInfoMatrixPalette(skin);
    F32 longest = 0.f, shortest = FLT_MAX;
    for (const LLMatrix4a& m : mpc.mMatrixPalette)
    {
        for (U32 axis = 0; axis < 3; ++axis)
        {
            const F32 length = m.mMatrix[axis].getLength3().getF32();
            if (llfinite(length))
            {
                longest = llmax(longest, length);
                shortest = llmin(shortest, length);
            }
        }
    }
    if (longest <= 0.f)
    {
        return 0.f;     // no palette yet: not kept, asked again
    }
    units.emplace(skin->mHash, longest);
    return longest;
}

static bool rigged_lod_for(const GeoRange& range, LLVOAvatar* avatar, const LLMeshSkinInfo* skin, U32& ib_name, U32& count)
{
    ib_name = 0;
    count = 0;
    static const bool lod_on = []() { const char* v = getenv("RK_VK_RIGLOD"); return !v || atoi(v) != 0; }();
    if (!lod_on)
    {
        rk_shadow_lod_sweep_tick();     // (the shared list cache is still filled by the sun cascades; with ray traced shadows nothing else clears it)
        return false;
    }
    extern bool gSnapshot;
    if (gSnapshot || LLPipeline::sRenderingHUDs || LLPipeline::sImpostorRender || LLViewerCamera::sCurCameraID != LLViewerCamera::CAMERA_WORLD)
    {
        return false;
    }
    LLViewerCamera* camera = LLViewerCamera::getInstance();
    if (camera->getZoomFactor() > 1.f)
    {
        return false;
    }
    if (!avatar || avatar->isSelf() || avatar->mDrawable.isNull())
    {
        return false;
    }
    const F32 distance = avatar->mDrawable->mDistanceWRTCamera - 1.5f;       // (to the nearest part of the avatar, not its centre)
    if (distance < 3.f)
    {
        return false;
    }
    const F32 height = (F32)gViewerWindow->getWorldViewHeightRaw();
    const F32 pixel = 2.f * distance * tanf(0.5f * camera->getView()) / llmax(height, 1.f);        // the world size of a pixel of the window at that distance
    if (!skin)
    {
        return false;
    }
    const F32 unit = rigged_unit_metres(avatar, skin);
    if (unit <= 0.f)
    {
        return false;
    }
    return rk_rigged_lod_lookup(range, 0.5f * pixel / unit, unit, ib_name, count);      // (error: half a pixel, in the mesh's own units; the lookup allows a quarter of it)
}

// the scene table's opaque rigged items (pipeline.cpp, the frame record's palette bindings)
bool rk_rigged_lod_opaque(const GeoRange& range, LLVOAvatar* avatar, const LLMeshSkinInfo* skin, U32& ib_name, U32& count)
{
    return rigged_lod_for(range, avatar, skin, ib_name, count);
}

void LLDrawPoolAlpha::renderAlpha(U32 mask, bool depth_only, bool rigged)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    // <FS> S5g (doc/vulkan/S5-design.md): the scene table is the ONLY alpha path. The main view's passes draw the groups' plans from the fragments (one record per run, in the loop's order), every other draw as a
    // transient entry; a draw that neither can draw is not drawn (counted, logged once by rk_alpha_transient)
    const bool post_water = getType() == LLDrawPool::POOL_ALPHA_POST_WATER;
    // diagnostics (crash / blink hunt 2026-10-22): RK_VK_ALPHA_NO_FRAGMENTS=1 draws every alpha draw as a transient entry (the fragments' plans are not used), RK_VK_ALPHA_NO_TRANSIENT=1 draws no transient entry (what only they draw is missing)
    static const bool dbg_no_fragments = getenv("RK_VK_ALPHA_NO_FRAGMENTS") != nullptr, dbg_no_transient = getenv("RK_VK_ALPHA_NO_TRANSIENT") != nullptr;
    // J1 K6 S5c: the impostor images and the probes' cube faces are views the table serves (their cull results are prepared): their alpha draws come from the fragments' plans too (RK_VK_ALPHA_VIEWS=0 = transient entries from the draw infos as before)
    static const bool alpha_views = !getenv("RK_VK_ALPHA_VIEWS") || getenv("RK_VK_ALPHA_VIEWS")[0] != '0';
    const bool alpha_table = !dbg_no_fragments && (alpha_views || !LLPipeline::sImpostorRender) && (!LLPipeline::sRenderingHUDs || rk_scene_geo_hud_any()) && (alpha_views || !gCubeSnapshot) && !LLPipeline::sReflectionRender && rk_alpha_serving();       // S5d: the rigged passes (colour and fringe) too
    // S5f F4: the draws the fragments do not keep are sent as transient entries in EVERY view that has its pull programs (HUD, impostor render, probe and reflection renders, the depth only passes): a pass
    // that is not the main view's has no fragments to serve (alpha_table false) but draws all of its draws that way
    const bool transient_ok = !dbg_no_transient && rk_alpha_ab_on() && !(LLPipeline::sRenderingHUDs && rigged);
    struct PendingRange { U32 mHandle, mFirst, mCount; };
    struct PendingSrc { const GeoRigSource* mRig; const U32* mWire; U32 mRank, mCount, mHandle; U32* mBound = nullptr; };       // (S5d: where the items of a rigged range are, for their palette bindings)
    static thread_local std::vector<PendingRange> pending;
    static thread_local std::vector<PendingSrc> pending_src;
    pending.clear();
    pending_src.clear();
    // S5e: the glow second draw of the served alpha items, per group: ranges by class (0 plain, 1 glTF, 2 glTF double sided)
    static thread_local std::vector<PendingRange> glow_range[3];
    static thread_local std::vector<PendingSrc> glow_src[3];
    const bool glow_pass = post_water && !depth_only && !mFringePass;       // (the glow second draw is made by the colour passes only)
    const bool glow_plain_table = (alpha_table || transient_ok) && glow_pass && rk_alpha_glow_table(false);
    const bool glow_pbr_table = (alpha_table || transient_ok) && glow_pass && rk_alpha_glow_table(true);
    // S5f F1: the depth only passes (the depth of field depth pass: minimum alpha 0.33 on the mask program; the rigged depth prepass: mDepthCutoff) are served by the same runs: the lit key draws with the fullbright
    // (mask) pull program, as the old code sets simple_shader = fullbright_shader = the mask program for them
    const bool dof_pass = transient_ok && depth_only && mDepthCutoff <= 0.f;
    auto min_alpha_of = [&](RKShaderProgram* program) -> F32
    {
        if (mDepthCutoff > 0.f)
        {
            return mDepthCutoff;
        }
        return dof_pass && (program == &gDeferredFullbrightMaskPullProgram || program == &gDeferredFullbrightMaskPullSkinProgram) ? 0.33f : MINIMUM_ALPHA;
    };
    // item D1 / D2 (doc/vulkan/PLAN-crowd-worker-and-gpu.md): the colour pass of the world draws the fullbright and the material alpha draws with the lit program (ALPHA_UBER, ALPHA_UBER_MAT: the row's GEO_FULLBRIGHT and
    // GEO_MATERIAL flags), so a lit, a fullbright and a material draw in the blend order are one run (the A/B keys alphauber and alphamat, RK_VK_ALPHAUBER and RK_VK_ALPHAMAT are gone: PLAN-twin-removal.md, section 8)
    // (the HUD draws all its plain draws with its fullbright program; the depth only passes draw lit and fullbright ones with the mask program)
    const bool uber_ctx = !depth_only && !LLPipeline::sRenderingHUDs && !LLPipeline::sImpostorRender;
    const bool mat_ctx = uber_ctx;
    auto run_key = [&](U32 key) -> int
    {
        if (uber_ctx && (key & 0xFF) == 1)
        {
            return (int)(key & ~0xFFu);         // a fullbright draw runs with the lit ones (the merged program)
        }
        if (mat_ctx && ((key & 0xFF) == 3 || (key & 0xFF) == 7 || (key & 0xFF) == 11 || (key & 0xFF) == 15))
        {
            return (int)(key & ~0xFFu);         // item D2: a material blend draw (the materials 1, 5, 9, 13: the program 2 + the mask) runs with the lit ones too
        }
        return (depth_only || LLPipeline::sRenderingHUDs) && (key & 0xFF) == 0 ? (int)((key & ~0xFFu) | 1u) : (int)key;
    };
    static thread_local std::vector<RKShaderProgram*> primed_programs;
    primed_programs.clear();
    bool pass_begun = false;
    RKShaderProgram* min_alpha_zero_program = nullptr;       // the pull program whose minimum alpha a custom blend run set to 0 (put back by the next run of it with a standard blend)
    int setup_key = -1;     // the key whose pull program is bound with its blend function, lights and values in place, since the last old draw or glow pass (anything that could change them clears it)
    // S5f F3: the draws the table does not keep (particle groups, a group without a current fragment, ...) of this pass as transient entries (kind 32): batched like the ranges of a run, in the pass's order (the pending
    // ranges and the pending entries are never both non-empty: whichever comes second flushes the other first)
    struct TransientBatch
    {
        std::vector<RKVkBridge::GeoEntry> mEntries;
        std::vector<F32> mMatrices, mTexmats, mPbr;
        std::vector<const LLMatrix4*> mMatrixKeys;
        std::vector<U8> mBlob;
    };
    if (rk_particle_sort_on() && !LLPipeline::sImpostorRender && !LLPipeline::sRenderingHUDs && !gCubeSnapshot && !LLPipeline::sReflectionRender && !depth_only && !rigged)
    {
        LLViewerPartSim::getInstance()->sortStores();       // G1: the GPU sorts the particle stores of the frame before the first main view alpha pass draws them
    }
    static thread_local TransientBatch tr;
    tr.mEntries.clear();
    tr.mMatrices.clear();
    tr.mTexmats.clear();
    tr.mPbr.clear();
    tr.mMatrixKeys.clear();
    const glm::mat4 tr_view = gRender.getModelviewMatrix();         // (what the old draws start from before their model matrix: the HUD and probe renders set it on the stack)
    const glm::mat4 tr_proj = gRender.getShaderProjectionMatrix();
    // the matrices the shader would get from LLRender::syncMatrices() for a model matrix: modelview, modelview * projection, normal matrix (as the geometry packets of the deferred passes)
    auto tr_matrix = [&](const LLMatrix4* model) -> U32
    {
        if (tr.mMatrices.empty() || model)
        {
            for (size_t k = 0; k < tr.mMatrixKeys.size(); ++k)
            {
                if (tr.mMatrixKeys[k] == model)
                {
                    return (U32)k;
                }
            }
        }
        glm::mat4 mv = tr_view;
        if (model)
        {
            mv = tr_view * glm::make_mat4((const F32*)model->mMatrix);
        }
        const glm::mat4 mvp = tr_proj * mv;
        const glm::mat4 n = glm::transpose(glm::inverse(mv));
        const size_t at = tr.mMatrices.size();
        tr.mMatrices.resize(at + 44);
        memcpy(&tr.mMatrices[at], glm::value_ptr(mv), 64);
        memcpy(&tr.mMatrices[at + 16], glm::value_ptr(mvp), 64);
        for (int col = 0; col < 3; ++col)
        {
            F32* d = &tr.mMatrices[at + 32 + 4 * col];
            d[0] = n[col][0];
            d[1] = n[col][1];
            d[2] = n[col][2];
            d[3] = 0.f;
        }
        tr.mMatrixKeys.push_back(model);
        return (U32)(at / 44);
    };
    int pending_key = -1;
    const bool tr_rigged = rigged;
    auto tr_flush = [&]()
    {
        if (tr.mEntries.empty())
        {
            return;
        }
        ItemCensus::Scope census_scope(ItemCensus::ALPHA_TR_FLUSH);
        ItemCensus::add(ItemCensus::ALPHA_TR_FLUSH, tr.mEntries.size());
        const size_t entries_bytes = tr.mEntries.size() * sizeof(RKVkBridge::GeoEntry), matrix_bytes = tr.mMatrices.size() * sizeof(F32), texmat_bytes = tr.mTexmats.size() * sizeof(F32), pbr_bytes = tr.mPbr.size() * sizeof(F32);
        tr.mBlob.resize(entries_bytes + matrix_bytes + texmat_bytes + pbr_bytes);
        U8* at = tr.mBlob.data();
        memcpy(at, tr.mEntries.data(), entries_bytes);
        at += entries_bytes;
        memcpy(at, tr.mMatrices.data(), matrix_bytes);
        at += matrix_bytes;
        if (texmat_bytes)
        {
            memcpy(at, tr.mTexmats.data(), texmat_bytes);
            at += texmat_bytes;
        }
        if (pbr_bytes)
        {
            memcpy(at, tr.mPbr.data(), pbr_bytes);
        }
        RKVkBridge::ShadowPacketsHeader header;
        header.mKind = 32;
        header.mEntries = (U32)tr.mEntries.size();
        header.mMatrices = (U32)(tr.mMatrices.size() / 44);
        header.mFragment = (U32)(tr.mTexmats.size() / 16);
        header.mPaletteFloats = (U32)(tr.mPbr.size() / 40);
        header.mPass = tr_rigged ? 1u : 0u;
        if (tr_rigged)
        {
            rk_frame_palette_flush();       // (the shared palettes the entries point into go first)
        }
        {
            RKRenderState::CullScope cull_face(false, pending_key >= 0 && (((pending_key >> 16) & 1) != 0 || ((pending_key >> 18) & 1) != 0));       // a double sided glTF material, a particle group: culling off
            RKVkBridge::shadowPackets(header, tr.mBlob.data(), tr.mBlob.size());
        }
        ++sAlphaScene.mTrRecords;
        sAlphaScene.mTrEntries += tr.mEntries.size();
        sAlphaScene.mBytes += tr.mBlob.size();
        tr.mEntries.clear();
        tr.mMatrices.clear();
        tr.mTexmats.clear();
        tr.mPbr.clear();
        tr.mMatrixKeys.clear();
        pending_key = -1;
    };
    // an entry for the draw (its GL names made now: the old bind marks a texture in use, regenerates a deleted one and applies its sampler options, prepareFast does the same)
    auto tr_add = [&](const RKAlphaTransient& t, const RKAlphaTransientDraw* draw_p)       // (draw_p null = a particle run: no model or texture matrix, never rigged)
    {
        ItemCensus::Scope census_scope(ItemCensus::ALPHA_TR_ADD);
        ItemCensus::add(ItemCensus::ALPHA_TR_ADD, tr_rigged ? 1 : 0);
        if (tr.mMatrices.empty())
        {
            tr_matrix(nullptr);         // matrix 0: the view alone
        }
        RKVkBridge::GeoEntry e = t.mEntry;
        if (tr_rigged && draw_p)
        {
            U32 offset = 0, joints = 0;
            if (!rk_frame_palette(draw_p->mAvatar, draw_p->mSkin, offset, joints))
            {
                return;                 // the skin is not loaded yet: not drawn, as the old path
            }
            e.mPaletteOffset = offset;
            e.mJoints = joints;
            rk_rig_census_add(8, 1);
        }
        U32* fields[6] = { &e.mTextures[0], &e.mTextures[1], &e.mTextures[2], &e.mTextures[3], &e.mNormalMap, &e.mSpecularMap };
        for (int k = 0; k < 6; ++k)
        {
            *fields[k] = t.mTextures[k] ? gRender.getTexUnit(0)->prepareFast(t.mTextures[k]) : 0u;
        }
        e.mMatrix = (draw_p && draw_p->mModel) ? tr_matrix(draw_p->mModel) : 0u;
        if (draw_p && t.mUseTexMatrix && draw_p->mTexMat)
        {
            tr.mTexmats.insert(tr.mTexmats.end(), (const F32*)draw_p->mTexMat->mMatrix, (const F32*)draw_p->mTexMat->mMatrix + 16);
            e.mPad3 = (U32)(tr.mTexmats.size() / 16);
        }
        if (t.mPbr)
        {
            e.mPbrRow = (U32)(tr.mPbr.size() / 40);
            tr.mPbr.insert(tr.mPbr.end(), t.mPbrValues, t.mPbrValues + 40);
        }
        tr.mEntries.push_back(e);
    };
    // S5f F3: the glow second draw of the transient draws, per group by class (as glow_range for the fragment items): the draws, built again as entries at the glow pass
    static thread_local std::vector<U32> glow_draws[3];       // (the transient items of the group in hand, by glow class)
    static thread_local std::vector<const RKParticleRun*> glow_particle_runs;       // C5 J2: the particle runs with a glow (plain class), of the group in hand; glow_particle_rows: their group's buffer
    const LLVertexBuffer* glow_particle_rows = nullptr;
    auto run_flush = [&]()
    {
        tr_flush();
        if (pending.empty())
        {
            return;
        }
        ItemCensus::Scope census_scope(ItemCensus::ALPHA_RUN_FLUSH);
        ItemCensus::add(ItemCensus::ALPHA_RUN_FLUSH, pending.size());
        if (!pass_begun)
        {   // the pass's matrices, once: the runs that follow carry only their ranges
            F32 matrices[32];
            // the matrix stack's top (what the old draws started from, and what the transient entries use): gRenderModelView is the camera's copy; they must agree, and the log says when they do not
            memcpy(matrices, glm::value_ptr(gRender.getModelviewMatrix()), 16 * sizeof(F32));
            memcpy(matrices + 16, glm::value_ptr(gRender.getShaderProjectionMatrix()), 16 * sizeof(F32));
            {
                F32 worst = 0.f;
                for (int k = 0; k < 16; ++k)
                {
                    worst = std::max(worst, fabsf(matrices[k] - gRenderModelView[k]));
                }
                static U32 said = 0;
                if (worst > 1e-5f && said++ < 20)
                {
                    LL_WARNS("VkScene") << "[alpha matrices] the stack's modelview differs from gRenderModelView by " << worst << " (rigged " << rigged << ", HUD " << LLPipeline::sRenderingHUDs << ", impostor " << LLPipeline::sImpostorRender << ")" << LL_ENDL;
                }
            }
            RKVkBridge::ShadowPacketsHeader begin_header;
            begin_header.mKind = 29;
            begin_header.mEntries = 0;
            RKVkBridge::shadowPackets(begin_header, matrices, sizeof(matrices));
            pass_begun = true;
            sAlphaScene.mBytes += sizeof(matrices);
        }
        if (rigged)
        {   // S5d: the palettes of this run's rigged items for the frame (the shared list: a skin once), bound to the items' rows before the run draws
            struct Binding { U32 mHandle, mItem, mOffset, mJoints, mLodIb, mLodCount; };       // (item E: the simplified list of the item this frame, 0 = its own)
            static thread_local std::vector<Binding> bindings;
            bindings.clear();
            // <FS> P2 step 2: the binding of a rigged alpha item (palette id, joints, simplified list) is persistent at the worker (the kind 21 record says so): only the ones that changed are sent, the worker
            // resolves the palettes of the run's items itself when the run is named
            extern bool rk_geo_persist();
            extern U32 rk_geo_rebind_epoch();
            const bool persist = rk_geo_persist();
            const U32 epoch = rk_geo_rebind_epoch();
            LLVOAvatar* last_avatar = nullptr;
            const LLMeshSkinInfo* last_skin = nullptr;
            U32 last_offset = ~0u, last_joints = 0;
            for (const PendingSrc& src : pending_src)
            {
                for (U32 k = 0; k < src.mCount; ++k)
                {
                    const GeoRigSource& rig = src.mRig[src.mRank + k];
                    LLVOAvatar* avatar = rig.mAvatar.get();
                    const LLMeshSkinInfo* skin = rig.mSkin.get();
                    if (avatar != last_avatar || skin != last_skin)
                    {
                        last_avatar = avatar;
                        last_skin = skin;
                        U32 offset = 0, joints = 0;
                        if (rk_frame_palette(avatar, skin, offset, joints))
                        {
                            last_offset = offset;
                            last_joints = joints;
                        }
                        else
                        {
                            last_offset = ~0u;
                            last_joints = 0;
                        }
                    }
                    U32 lod_ib = 0, lod_count = 0;
                    if (last_offset != ~0u)
                    {
                        rigged_lod_for(rig.range(), avatar, skin, lod_ib, lod_count);
                    }
                    if (persist && src.mBound)
                    {
                        U32* bound = src.mBound + 5 * (size_t)(src.mRank + k);
                        if (bound[0] == epoch && bound[1] == last_offset && bound[2] == last_joints && bound[3] == lod_ib && bound[4] == lod_count)
                        {
                            continue;
                        }
                        bound[0] = epoch;
                        bound[1] = last_offset;
                        bound[2] = last_joints;
                        bound[3] = lod_ib;
                        bound[4] = lod_count;
                    }
                    bindings.push_back({ src.mHandle, src.mWire[src.mRank + k], last_offset, last_joints, lod_ib, lod_count });
                }
            }
            rk_frame_palette_flush();
            if (!persist || !bindings.empty())
            {
                RKVkBridge::ShadowPacketsHeader palette_header;
                palette_header.mKind = 31;
                palette_header.mEntries = (U32)bindings.size();
                RKVkBridge::shadowPackets(palette_header, bindings.data(), bindings.size() * sizeof(Binding));
                sAlphaScene.mBytes += bindings.size() * sizeof(Binding);
            }
        }
        RKVkBridge::ShadowPacketsHeader header;
        header.mKind = 29;
        header.mEntries = (U32)pending.size();
        header.mPass = rigged ? 1 : 0;
        header.mFragment = depth_only ? 2u : (mFringePass ? 1u : 0u);       // (the worker names the GPU time of the kinds of pass: 1 the rigged fringe, 2 a depth only pass)
        {
            RKRenderState::CullScope cull_face(false, ((pending_key >> 16) & 1) != 0 || ((pending_key >> 18) & 1) != 0);       // a double sided glTF material, a particle group: culling off for its run
            RKVkBridge::shadowPackets(header, pending.data(), pending.size() * sizeof(PendingRange));
        }
        ++sAlphaScene.mRecords;
        sAlphaScene.mRanges += pending.size();
        sAlphaScene.mBytes += pending.size() * sizeof(PendingRange);
        pending.clear();
        pending_src.clear();
        pending_key = -1;
    };
    auto add_range = [&](const RKAlphaPlanView& pv, const RKAlphaPlanSeg& seg)
    {
        pending.push_back({ pv.mHandle, seg.mRank, seg.mCount });
        if (rigged)
        {
            pending_src.push_back({ pv.mItemRig, pv.mItemWire, seg.mRank, seg.mCount, pv.mHandle, pv.mItemBound });
        }
    };
    // S5e: a served draw with a glow buffer: into the group's glow ranges when the table draws its glow (true); false when its class has no glow pull program (no glow is drawn for it)
    auto glow_add = [&](const RKAlphaPlanView& pv, int cls, U32 rank) -> bool
    {
        const bool pbr_draw = cls != 0;
        if (!(pbr_draw ? glow_pbr_table : glow_plain_table))
        {
            return false;
        }
        std::vector<PendingRange>& r = glow_range[cls];
        std::vector<PendingSrc>& src = glow_src[cls];
        if (!r.empty() && r.back().mHandle == pv.mHandle && r.back().mFirst + r.back().mCount == rank)
        {
            ++r.back().mCount;
            ++src.back().mCount;
        }
        else
        {
            r.push_back({ pv.mHandle, rank, 1 });
            src.push_back({ pv.mItemRig, pv.mItemWire, rank, 1, pv.mHandle, pv.mItemBound });
        }
        ++sAlphaScene.mGlowServed;
        return true;
    };
    // a new run: the pull program of its key bound, the blend function, the per-draw values a plain draw has (spec 1, env 0, brightness 1)
    auto run_begin = [&](int key)
    {
        // RK_VK_ALPHAKEYCENSUS=1 (doc/vulkan/PLAN-crowd-worker-and-gpu.md item D): which keys the alpha runs have and how they follow each other. A run starts where the key of the next draw in the
        // blend order differs (program, blend function pair, double sided, rigged): a transition that keeps the program only changes the blend or the culling, one that changes the program needs
        // another pull program. Logged every 6000 runs.
        static const bool key_census = getenv("RK_VK_ALPHAKEYCENSUS") != nullptr;
        if (key_census)
        {
            static int prev = -1;
            static U64 runs = 0, same_program = 0, other_program = 0, same_key = 0;
            static std::map<int, U64> keys;
            static std::map<std::pair<int, int>, U64> trans;
            ++runs;
            ++keys[key];
            if (prev >= 0)
            {
                const bool same_prog = ((prev & 0xFF) == (key & 0xFF)) && (((prev >> 17) & 1) == ((key >> 17) & 1));
                ++(prev == key ? same_key : (same_prog ? same_program : other_program));
                ++trans[{ prev, key }];
            }
            prev = key;
            if (runs % 6000 == 0)
            {
                auto name = [](int k) { return std::string("p") + std::to_string(k & 0xFF) + "/b" + std::to_string((k >> 8) & 0xFF) + ((k >> 16) & 1 ? "/ds" : "") + ((k >> 17) & 1 ? "/rig" : ""); };
                std::vector<std::pair<U64, int>> topk;
                for (const auto& kv : keys) topk.push_back({ kv.second, kv.first });
                std::sort(topk.rbegin(), topk.rend());
                std::vector<std::pair<U64, std::pair<int, int>>> topt;
                for (const auto& kv : trans) topt.push_back({ kv.second, kv.first });
                std::sort(topt.rbegin(), topt.rend());
                std::string text = "alpha run keys over " + std::to_string(runs) + " runs: " + std::to_string(keys.size()) + " distinct keys; consecutive runs with the same key " + std::to_string(same_key)
                    + ", the same program and another blend or side " + std::to_string(same_program) + ", another program " + std::to_string(other_program) + "; top keys:";
                for (size_t k = 0; k < topk.size() && k < 8; ++k) text += " [" + name(topk[k].second) + " " + std::to_string(topk[k].first) + "]";
                text += "; top transitions:";
                for (size_t k = 0; k < topt.size() && k < 10; ++k) text += " [" + name(topt[k].second.first) + " > " + name(topt[k].second.second) + " " + std::to_string(topt[k].first) + "]";
                RK_DIAG("VkScene") << text << LL_ENDL;
            }
        }
        ItemCensus::Scope census_scope(ItemCensus::ALPHA_RUN_BEGIN);
        const int pkey = key & 0xFF;        // the program: 0 lit, 1 fullbright, 2 + mask a material, 18 PBR; the blend function pair id is in bits 8-15, bit 16: double sided, bit 17: rigged
        const bool skinned = ((key >> 17) & 1) != 0;
        RKShaderProgram* pull;
        if (pkey == 18)
        {
            pull = LLPipeline::sRenderingHUDs ? &gHUDPBRAlphaPullProgram : (skinned ? &gDeferredPBRAlphaPullSkinProgram : &gDeferredPBRAlphaPullProgram);
        }
        else if (pkey >= 2)
        {
            pull = skinned ? &gDeferredMaterialPullSkinProgram[pkey - 2] : &gDeferredMaterialPullProgram[pkey - 2];
        }
        else if (pkey == 1)
        {   // fullbright: the HUD's program in the HUD; the mask program (no atmosphere, no water clip) in the depth only passes and the impostor render; else the fullbright alpha program
            pull = LLPipeline::sRenderingHUDs ? &gHUDFullbrightAlphaPullProgram
                : ((depth_only || LLPipeline::sImpostorRender) ? (skinned ? &gDeferredFullbrightMaskPullSkinProgram : &gDeferredFullbrightMaskPullProgram)
                : (skinned ? &gDeferredFullbrightAlphaPullSkinProgram : &gDeferredFullbrightAlphaPullProgram));
        }
        else
        {
            pull = LLPipeline::sImpostorRender ? (skinned ? &gDeferredAlphaImpostorPullSkinProgram : &gDeferredAlphaImpostorPullProgram)
                : (mat_ctx ? (skinned ? &gDeferredAlphaUberMatPullSkinProgram : &gDeferredAlphaUberMatPullProgram)
                    : (uber_ctx ? (skinned ? &gDeferredAlphaUberPullSkinProgram : &gDeferredAlphaUberPullProgram) : (skinned ? &gDeferredAlphaPullSkinProgram : &gDeferredAlphaPullProgram)));
        }
        if (std::find(primed_programs.begin(), primed_programs.end(), pull) == primed_programs.end())
        {   // the first run of this program in this pass: its per pass uniforms (gamma, water planes, sun shadow settings, minimum alpha) for this view
            prepare_alpha_shader(pull, true, mWaterSign);
            primed_programs.push_back(pull);
            if (dof_pass && (pull == &gDeferredFullbrightMaskPullProgram || pull == &gDeferredFullbrightMaskPullSkinProgram))
            {
                pull->setMinimumAlpha(0.33f);       // (prepare_alpha_shader is bound to it)
            }
            RKShaderProgram::unbind();              // (it left the program bound: without this the bindDeferredShaderFast below, which binds the shadow, light and probe maps, would be skipped)
            setup_key = -1;
        }
        if (setup_key == key && current_shader == pull)
        {
            pending_key = key;
            return;
        }
        if (current_shader != pull)
        {
            gPipeline.bindDeferredShaderFast(*pull);
            if (pkey == 1)
            {
                S32 channel = pull->enableTexture(LLShaderMgr::EXPOSURE_MAP);
                if (channel > -1)
                {
                    gRender.getTexUnit(channel)->bind(&gPipeline.mExposureMap);
                }
            }
        }
        int blend_src = (int)LLRender::BF_SOURCE_ALPHA, blend_dst = (int)LLRender::BF_ONE_MINUS_SOURCE_ALPHA;
        rk_alpha_blend_pair(((U32)key >> 8) & 0xFF, &blend_src, &blend_dst);
        gRender.blendFunc((LLRender::eBlendFactor)blend_src, (LLRender::eBlendFactor)blend_dst, mAlphaSFactor, mAlphaDFactor);
        {   // a custom blend function may need "invisible" fragments: the minimum alpha is 0 for it, as the old loop sets it per draw (and back for the next run of this program)
            const bool zero_alpha = blend_dst != (int)LLRender::BF_SOURCE_ALPHA && blend_src != (int)LLRender::BF_SOURCE_ALPHA;
            if (zero_alpha)
            {
                current_shader->setMinimumAlpha(0.f);
                min_alpha_zero_program = current_shader;
            }
            else if (min_alpha_zero_program == current_shader)
            {
                current_shader->setMinimumAlpha(min_alpha_of(current_shader));
                min_alpha_zero_program = nullptr;
            }
            if (mDepthCutoff > 0.f && !zero_alpha)
            {   // the colour pass of the rigged alpha with a depth cutoff (hair halo, see forwardRender): the shader cuts at the cutoff instead of 1/255, and goes back to the usual one after the pass
                if (std::find(mDepthCutoffShaders.begin(), mDepthCutoffShaders.end(), current_shader) == mDepthCutoffShaders.end())
                {
                    mDepthCutoffShaders.push_back(current_shader);
                }
                current_shader->setMinimumAlpha(mDepthCutoff);
            }
        }
        gRender.syncLightState();       // the old draws upload the lights (point lights, sun up factor, ambient) into the bound program in syncMatrices(); a table run has no such draw: without this the program's lights stay 0 and the lit shader divides by them (NaN: black)
        if (pkey < 2)
        {
            current_shader->uniform4f(LLShaderMgr::SPECULAR_COLOR, 1.f, 1.f, 1.f, 1.f);
            current_shader->uniform1f(LLShaderMgr::ENVIRONMENT_INTENSITY, 0.f);
            current_shader->uniform1f(LLShaderMgr::EMISSIVE_BRIGHTNESS, 1.f);
        }
        pending_key = key;
        setup_key = key;
    };
    if (alpha_table)
    {
        ++sAlphaScene.mCalls;
    }
    LLCullResult::sg_iterator begin;
    LLCullResult::sg_iterator end;

    if (rigged)
    {
        begin = gPipeline.beginRiggedAlphaGroups();
        end = gPipeline.endRiggedAlphaGroups();
    }
    else
    {
        begin = gPipeline.beginAlphaGroups();
        end = gPipeline.endAlphaGroups();
    }

    LLEnvironment& env = LLEnvironment::instance();
    F32 water_height = env.getWaterHeight();

    bool above_water = getType() == LLDrawPool::POOL_ALPHA_POST_WATER;
    if (LLPipeline::sUnderWaterRender)
    {
        above_water = !above_water;
    }


    for (LLCullResult::sg_iterator i = begin; i != end; ++i)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DRAWPOOL("renderAlpha - group");
        LLSpatialGroup* group = *i;
        llassert(group);
        llassert(group->getSpatialPartition());

        if (group->getSpatialPartition()->mRenderByGroup &&
            !group->isDead())
        {

            LLSpatialBridge* bridge = group->getSpatialPartition()->asBridge();
            const LLVector4a* ext = bridge ? bridge->getSpatialExtents() : group->getExtents();

            // <FS> the fringe pass (the soft texels of the rigged alpha, drawn a second time over the static alpha) is left out for the avatars farther than RenderRiggedAlphaFringeMaxDistance:
            // the halo of a hair texture is a fraction of a pixel there (0.37 ms of GPU a frame in a crowd)
            static LLCachedControl<F32> fringe_max_distance(gSavedSettings, "RenderRiggedAlphaFringeMaxDistance", 20.f);
            if (mFringePass && rigged && fringe_max_distance > 0.f)
            {
                LLVOAvatar* owner = nullptr;
                U32 place = 0;
                if (rk_rigged_group_owner(group, owner, place) && !owner->isSelf() && owner->mDrawable.notNull()
                    && owner->mDrawable->mDistanceWRTCamera * LLPipeline::farDistanceScale() > fringe_max_distance)
                {
                    continue;
                }
            }

            if (mContactHairDistance > 0.f)
            {   // <FS> renderContactHairDepth: the avatars near the camera only, above or under water alike
                LLVOAvatar* owner = nullptr;
                U32 place = 0;
                if (!rk_rigged_group_owner(group, owner, place) || owner->mDrawable.isNull() || owner->mDrawable->mDistanceWRTCamera * LLPipeline::farDistanceScale() > mContactHairDistance)
                {
                    continue;
                }
            }

            if (!LLPipeline::sRenderingHUDs && mContactHairDistance <= 0.f) // ignore above/below water for HUD render
            {
                if (above_water)
                { // reject any spatial groups that have no part above water
                    if (ext[1].getF32ptr()[2] < water_height)
                    {
                        continue;
                    }
                }
                else
                { // reject any spatial groups that he no part below water
                    if (ext[0].getF32ptr()[2] > water_height)
                    {
                        continue;
                    }
                }
            }

            for (int cls = 0; cls < 3; ++cls)
            {
                glow_range[cls].clear();
                glow_src[cls].clear();
                glow_draws[cls].clear();
            }
            glow_particle_runs.clear();

            bool is_particle_or_hud_particle = group->getSpatialPartition()->mPartitionType == LLViewerRegion::PARTITION_PARTICLE
                                                      || group->getSpatialPartition()->mPartitionType == LLViewerRegion::PARTITION_HUD_PARTICLE;

            // <FS:LO> Dont suspend partical processing while particles are hidden, just skip over drawing them
            if(!(gPipeline.sRenderParticles) && (
                                                 group->getSpatialPartition()->mPartitionType == LLViewerRegion::PARTITION_PARTICLE ||
                                                 group->getSpatialPartition()->mPartitionType == LLViewerRegion::PARTITION_HUD_PARTICLE))
            {
                continue;
            }
            // </FS:LO>

            bool disable_cull = is_particle_or_hud_particle;
            RKAlphaPlanView plan;
            bool group_plan;
            {
                ItemCensus::Scope census_scope(ItemCensus::ALPHA_PLAN);
                group_plan = alpha_table && !is_particle_or_hud_particle && rk_alpha_plan(group, plan, rigged) == 1 && plan.mHandle != 0;
                ItemCensus::add(ItemCensus::ALPHA_PLAN, group_plan ? 1 : 0);
            }
            if (!group_plan)
            {
                run_flush();        // (the culling state of a group the table does not continue is its own)
                setup_key = -1;
            }
            RKRenderState::CullScope cull(false, disable_cull);

            // C5 J2: a particle group's draws are runs of rows (no draw infos): transient entries made from the runs, in the sorted order
            if (!rigged && is_particle_or_hud_particle && !group->mParticleRuns.empty())
            {
                if (transient_ok)
                {
                    glow_particle_rows = group->mVertexBuffer.get();
                    for (const RKParticleRun& run : group->mParticleRuns)
                    {
                        RKAlphaTransient transient;
                        if (!rk_particle_transient(run, group->mVertexBuffer.get(), depth_only, transient))
                        {
                            ++sAlphaScene.mDropped;
                            continue;
                        }
                        const int key = run_key(transient.mKey) | (1 << 18);        // (particle groups draw with culling off)
                        if (pending_key != key || !pending.empty())
                        {
                            run_flush();
                            run_begin(key);
                        }
                        tr_add(transient, nullptr);
                        if (glow_pass && run.mGlow && group->mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_EMISSIVE) && glow_plain_table)
                        {
                            glow_particle_runs.push_back(&run);
                        }
                    }
                }
                else
                {
                    sAlphaScene.mDropped += (U32)group->mParticleRuns.size();
                }
            }

            // S5f F3: the table does not keep this draw (or this view has no fragments): a transient entry (the same pull program as a fragment item of its key), in the pass's order. Made from the fragment's transient
            // item `k` of the set (2026-11-12: no draw info is read; the item path was compared with the draw info path over 5.5 million draws: none differed)
            auto transient_draw = [&](U32 k) -> bool
            {
                if (!transient_ok)
                {
                    return false;
                }
                RKAlphaTransient transient;
                RKAlphaTransientDraw tdraw;
                if (!rk_alpha_transient_item(group, rigged, k, depth_only, transient, tdraw))
                {
                    return false;
                }
                int key = run_key(transient.mKey);
                if (is_particle_or_hud_particle)
                {
                    key |= 1 << 18;         // (particle groups draw with culling off)
                }
                if (mContactHairDistance > 0.f && ((key >> 8) & 0xFF) != 0)
                {
                    return true;            // <FS> renderContactHairDepth: a custom blend casts nothing
                }
                if (pending_key != key || !pending.empty())
                {
                    run_flush();
                    run_begin(key);
                }
                tr_add(transient, &tdraw);
                ++sAlphaScene.mTrFromInfo;
                if (glow_pass && tdraw.mGlowCls != 255)
                {
                    if (tdraw.mGlowCls != 0 ? glow_pbr_table : glow_plain_table)
                    {
                        glow_draws[tdraw.mGlowCls].push_back(k);
                    }
                }
                return true;
            };

            // J1 K6 S5c: a group with a plan draws from the plan's segments, in their order: a served segment is one range of one run, an old segment (none in the laps: 0 transient entries from draw infos) draws the plan's own
            // list of its draws as transient entries. The group's draw map is not iterated.
            if (group_plan)
            {
                U32 glow_at_p = 0;
                for (U32 sg = 0; sg < plan.mSegCount; ++sg)
                {
                    const RKAlphaPlanSeg& seg = plan.mSegs[sg];
                    if (seg.mServed)
                    {
                        if (mContactHairDistance > 0.f && ((seg.mKey >> 8) & 0xFF) != 0)
                        {
                            continue;       // <FS> renderContactHairDepth: a custom blend casts nothing
                        }
                        if (pending_key != run_key(seg.mKey) || !tr.mEntries.empty())
                        {
                            run_flush();
                            run_begin(run_key(seg.mKey));
                        }
                        add_range(plan, seg);
                        sAlphaScene.mServed += seg.mCount;
                        if (glow_pass)
                        {
                            while (glow_at_p < plan.mGlowCount && plan.mGlowIdx[glow_at_p] < seg.mFirst)
                            {
                                ++glow_at_p;
                            }
                            while (glow_at_p < plan.mGlowCount && plan.mGlowIdx[glow_at_p] < seg.mFirst + seg.mCount)
                            {
                                glow_add(plan, plan.mGlowCls[glow_at_p], seg.mRank + (plan.mGlowIdx[glow_at_p] - seg.mFirst));       // (drawn from the table after the group)
                                ++glow_at_p;
                            }
                        }
                        continue;
                    }
                    // an old segment: a draw the table cannot carry (none in the laps: the refusal reasons are producer invariants, the tables grow). Not drawn, counted.
                    sAlphaScene.mDropped += seg.mCount;
                }
            }

            // groups without a plan (the HUD without table alpha, the reflection renders): the draws as transient entries from the fragment's transient items, in the group's order. A group whose fragment is not
            // current has no items: not drawn this frame (counted)
            if (!group_plan)
            {
                const int transient_count = rk_alpha_transient_count(group, rigged);
                if (transient_count < 0)
                {
                    ++sAlphaScene.mDropped;
                }
                for (int k = 0; k < transient_count; ++k)
                {
                    LL_PROFILE_ZONE_NAMED_CATEGORY_DRAWPOOL("ra - push batch");
                    if (transient_draw((U32)k))
                    {
                        continue;
                    }
                    // S5g: no old path: a draw neither the fragments nor a transient entry can draw is not drawn
                    ++sAlphaScene.mDropped;
                }
            }

            // render emissive faces into alpha channel for bloom effects (the glow second draw of the group's draws, from the table: one run a class)
            if (glow_pass)
            {
                const bool glow_served = !glow_range[0].empty() || !glow_range[1].empty() || !glow_range[2].empty() || !glow_draws[0].empty() || !glow_draws[1].empty() || !glow_draws[2].empty() || !glow_particle_runs.empty();
                if (glow_served)
                {
                    LLPipeline::sGlowDrawn = true;      // <FS> the bloom has something to extract this frame
                    run_flush();
                    setup_key = -1;
                    gPipeline.enableLightsDynamic();

                    // install glow-accumulating blend mode
                    // don't touch color, add to alpha (glow)
                    gRender.blendFunc(LLRender::BF_ZERO, LLRender::BF_ONE, LLRender::BF_ONE, LLRender::BF_ONE);

                    RKShaderProgram* lastShader = current_shader;
                    // glTF double sided: culling off; the rigged ones with depth writes off ("emissive" is additive, so sorting does not matter)
                    for (int cls = 0; cls < 3; ++cls)
                    {
                        RKShaderProgram* glow_program = cls == 0 ? (rigged ? &gDeferredEmissivePullSkinProgram : &gDeferredEmissivePullProgram) : (rigged ? &gPBRGlowPullSkinProgram : &gPBRGlowPullProgram);
                        if (!glow_draws[cls].empty() || (cls == 0 && !glow_particle_runs.empty()))
                        {   // the transient draws' glow: entries made again, one record
                            glow_program->bind();
                            pending_key = (cls == 2 ? (1 << 16) : 0) | (is_particle_or_hud_particle ? (1 << 18) : 0);       // (a particle group draws with culling off, its glow too)
                            for (U32 glow_k : glow_draws[cls])
                            {
                                RKAlphaTransient glow_transient;
                                RKAlphaTransientDraw glow_draw;
                                if (rk_alpha_transient_item(group, rigged, glow_k, false, glow_transient, glow_draw))
                                {
                                    tr_add(glow_transient, &glow_draw);
                                }
                            }
                            if (cls == 0)
                            {
                                for (const RKParticleRun* glow_run : glow_particle_runs)
                                {
                                    RKAlphaTransient glow_transient;
                                    if (rk_particle_transient(*glow_run, glow_particle_rows, false, glow_transient))
                                    {
                                        tr_add(glow_transient, nullptr);
                                    }
                                }
                                glow_particle_runs.clear();
                            }
                            if (rigged)
                            {   // (the rigged glow draws with depth writes off, as the old rigged glow passes; the static glow draws with the pass's own depth state, which writes none: a glow quad that wrote depth would hide whatever is drawn behind it after, wherever its fragments are invisible)
                                RKRenderState::DepthScope depth(true, false);
                                tr_flush();
                            }
                            else
                            {
                                tr_flush();
                            }
                            glow_draws[cls].clear();
                        }
                        if (!glow_range[cls].empty())
                        {   // the fragment items' glow: ranges
                            glow_program->bind();
                            pending.swap(glow_range[cls]);
                            pending_src.swap(glow_src[cls]);
                            pending_key = (cls == 2 ? (1 << 16) : 0) | (is_particle_or_hud_particle ? (1 << 18) : 0);
                            if (rigged)
                            {
                                RKRenderState::DepthScope depth(true, false);
                                run_flush();
                            }
                            else
                            {
                                run_flush();
                            }
                            glow_range[cls].clear();
                            glow_src[cls].clear();
                        }
                    }

                    // restore our alpha blend mode
                    gRender.blendFunc(mColorSFactor, mColorDFactor, mAlphaSFactor, mAlphaDFactor);

                    if (lastShader)
                    {
                        lastShader->bind();
                    }
                }
            }
        }
    }

    run_flush();
    if (alpha_table && gFrameCount >= sAlphaScene.mLast + 600)
    {
        const double frames = (double)std::max<U32>(1, gFrameCount - sAlphaScene.mLast);
        sAlphaScene.mLast = gFrameCount;
        RK_DIAG("VkScene") << "alpha from the scene table, viewer side per frame (main view's passes): " << (double)sAlphaScene.mCalls / frames << " passes, " << (double)sAlphaScene.mRecords / frames << " records, "
            << (double)sAlphaScene.mRanges / frames << " ranges, " << (double)sAlphaScene.mServed / frames << " draws served from fragments, " << (double)sAlphaScene.mBytes / frames << " bytes sent, glow draws served "
            << (double)sAlphaScene.mGlowServed / frames << ", transient " << (double)sAlphaScene.mTrEntries / frames << " draws in " << (double)sAlphaScene.mTrRecords / frames << " records, plan mismatches "
            << sAlphaScene.mMismatch << ", draws not drawn (neither fragment nor transient) " << (double)sAlphaScene.mDropped / frames << "; transient entries made from draw infos (not particle runs) " << (double)sAlphaScene.mTrFromInfo / frames << LL_ENDL;
        sAlphaScene.mTrFromInfo = 0;
        sAlphaScene.mCalls = sAlphaScene.mRecords = sAlphaScene.mRanges = sAlphaScene.mServed = sAlphaScene.mDropped = sAlphaScene.mBytes = sAlphaScene.mGlowServed = sAlphaScene.mTrRecords = sAlphaScene.mTrEntries = 0;
    }

    gRender.setSceneBlendType(LLRender::BT_ALPHA);

    LLVertexBuffer::unbind();
}
