/**
 * @file lldrawpoolavatar.cpp
 * @brief LLDrawPoolAvatar class implementation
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

#include "lldrawpoolavatar.h"
#include "llskinningutil.h"
#include "llrender.h"

#include "llvoavatar.h"
#include "m3math.h"
#include "llmatrix4a.h"

#include "llagent.h" //for gAgent.needsRenderAvatar()
#include "lldrawable.h"
#include "lldrawpoolbump.h"
#include "llface.h"
#include "llmeshrepository.h"
#include "llsky.h"
#include "llviewercamera.h"
#include "llviewerregion.h"
#include "noise.h"
#include "pipeline.h"
#include "llviewershadermgr.h"
#include "llvovolume.h"
#include "llvolume.h"
#include "llappviewer.h"
#include "llrendersphere.h"
#include "llviewerpartsim.h"
#include "llviewercontrol.h" // for gSavedSettings
#include "llviewertexturelist.h"
#include "llviewerjointmesh.h"
#include "rkvkbridge.h"
#include "glm/glm.hpp"
#include "glm/gtc/type_ptr.hpp"

// <FS:Zi> Add avatar hitbox debug
#include "llviewercontrol.h"
// (See *NOTE: in renderAvatars why this forward declatation is commented out)
// void drawBoxOutline(const LLVector3& pos,const LLVector3& size); // llspatialpartition.cpp
// </FS:Zi>
#include "llnetmap.h"


static U32 sShaderLevel = 0;

RKShaderProgram* LLDrawPoolAvatar::sVertexProgram = NULL;
bool    LLDrawPoolAvatar::sSkipOpaque = false;
bool    LLDrawPoolAvatar::sSkipTransparent = false;
S32     LLDrawPoolAvatar::sShadowPass = -1;
S32 LLDrawPoolAvatar::sDiffuseChannel = 0;
F32 LLDrawPoolAvatar::sMinimumAlpha = 0.2f;

static bool is_deferred_render = false;
static bool is_post_deferred_render = false;

extern bool gUseGLPick;

F32 CLOTHING_GRAVITY_EFFECT = 0.7f;
F32 CLOTHING_ACCEL_FORCE_FACTOR = 0.2f;

// Format for gAGPVertices
// vertex format for bumpmapping:
//  vertices   12
//  pad         4
//  normals    12
//  pad         4
//  texcoords0  8
//  texcoords1  8
// total       48
//
// for no bumpmapping
//  vertices       12
//  texcoords   8
//  normals    12
// total       32
//

S32 AVATAR_OFFSET_POS = 0;
S32 AVATAR_OFFSET_NORMAL = 16;
S32 AVATAR_OFFSET_TEX0 = 32;
S32 AVATAR_OFFSET_TEX1 = 40;
S32 AVATAR_VERTEX_BYTES = 48;

bool gAvatarEmbossBumpMap = false;
static bool sRenderingSkinned = false;
S32 normal_channel = -1;
S32 specular_channel = -1;
S32 cube_channel = -1;

LLDrawPoolAvatar::LLDrawPoolAvatar(U32 type) :
    LLFacePool(type)
{
}

LLDrawPoolAvatar::~LLDrawPoolAvatar()
{
    if (!isDead())
    {
        LL_WARNS() << "Destroying avatar drawpool that still contains faces" << LL_ENDL;
    }
}

// virtual
bool LLDrawPoolAvatar::isDead()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (!LLFacePool::isDead())
    {
        return false;
    }

    return true;
}

S32 LLDrawPoolAvatar::getShaderLevel() const
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    return (S32) LLViewerShaderMgr::instance()->getShaderLevel(LLViewerShaderMgr::SHADER_AVATAR);
}

void LLDrawPoolAvatar::prerender()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    mShaderLevel = LLViewerShaderMgr::instance()->getShaderLevel(LLViewerShaderMgr::SHADER_AVATAR);

    sShaderLevel = mShaderLevel;
}

LLMatrix4& LLDrawPoolAvatar::getModelView()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    static LLMatrix4 ret;

    ret.initRows(LLVector4(gRenderModelView+0),
                 LLVector4(gRenderModelView+4),
                 LLVector4(gRenderModelView+8),
                 LLVector4(gRenderModelView+12));

    return ret;
}

//-----------------------------------------------------------------------------
// render()
//-----------------------------------------------------------------------------



void LLDrawPoolAvatar::beginDeferredPass(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    sSkipTransparent = true;
    is_deferred_render = true;

    if (LLPipeline::sImpostorRender)
    { //impostor pass does not have impostor rendering
        ++pass;
    }

    switch (pass)
    {
    case 0:
        beginDeferredImpostor();
        break;
    case 1:
        beginDeferredRigid();
        break;
    case 2:
        beginDeferredSkinned();
        break;
    }
}

void LLDrawPoolAvatar::endDeferredPass(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    sSkipTransparent = false;
    is_deferred_render = false;

    if (LLPipeline::sImpostorRender)
    {
        ++pass;
    }

    switch (pass)
    {
    case 0:
        endDeferredImpostor();
        break;
    case 1:
        endDeferredRigid();
        break;
    case 2:
        endDeferredSkinned();
        break;
    }
}

void LLDrawPoolAvatar::renderDeferred(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    render(pass);
}

S32 LLDrawPoolAvatar::getNumPostDeferredPasses()
{
    return 1;
}

void LLDrawPoolAvatar::beginPostDeferredPass(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    sSkipOpaque = true;
    sShaderLevel = mShaderLevel;
    sVertexProgram = &gDeferredAvatarAlphaProgram;
    sRenderingSkinned = true;

    gPipeline.bindDeferredShader(*sVertexProgram);

    sVertexProgram->setMinimumAlpha(LLDrawPoolAvatar::sMinimumAlpha);

    sDiffuseChannel = sVertexProgram->enableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
}

void LLDrawPoolAvatar::endPostDeferredPass(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;
    // if we're in software-blending, remember to set the fence _after_ we draw so we wait till this rendering is done
    sRenderingSkinned = false;
    sSkipOpaque = false;

    gPipeline.unbindDeferredShader(*sVertexProgram);
    sDiffuseChannel = 0;
    sShaderLevel = mShaderLevel;
}

void LLDrawPoolAvatar::renderPostDeferred(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    is_post_deferred_render = true;
    // F3.5c: the avatar alpha samples the depth buffer; it writes none here (a draw that does is reported by the worker's declared-depth check)
    // <FS> it did write some: nothing turned the depth mask off, so the draws kept the mask the lighting stage left (the original viewer's behaviour) and the declaration was ignored (DepthRO warning, 2026-11-01).
    // Now the pass writes none, as declared: the soft edges of classic hair and eyelashes no longer cut a halo into what is drawn later and into the depth of field and AO; overlapping strands blend in draw order.
    const bool alpha_read_only = !LLPipeline::sImpostorRender;
    RKRenderState::DepthReadOnlyScope depth_read_only(true, alpha_read_only);
    RKRenderState::DepthScope alpha_depth(true, false, RKRenderState::CompareOp::LessEqual, alpha_read_only);
    if (LLPipeline::sImpostorRender)
    { //HACK for impostors so actual pass ends up being proper pass
        render(0);
    }
    else
    {
        render(2);
    }
    is_post_deferred_render = false;
}


// <FS> the shadow passes of the system avatars' bodies (the pool's own shadow passes, getNumShadowPasses, are gone: a pass draws the avatars its pool fill listed, renderShadowBodies below). The program of the
// pass and the state it needs are bound once for all the avatars of the pass, as the pool's beginShadowPass did.
static void shadow_bodies_begin(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (pass == LLDrawPoolAvatar::SHADOW_PASS_AVATAR_OPAQUE)
    {
        LLDrawPoolAvatar::sVertexProgram = &gDeferredAvatarShadowProgram;

        if ((sShaderLevel > 0))  // for hardware blending
        {
            sRenderingSkinned = true;
            LLDrawPoolAvatar::sVertexProgram->bind();
        }

        gRender.diffuseColor4f(1, 1, 1, 1);
    }
    else if (pass == LLDrawPoolAvatar::SHADOW_PASS_AVATAR_ALPHA_BLEND)
    {
        LLDrawPoolAvatar::sVertexProgram = &gDeferredAvatarAlphaShadowProgram;

        // bind diffuse tex so we can reference the alpha channel...
        S32 loc = LLDrawPoolAvatar::sVertexProgram->getUniformLocation(LLViewerShaderMgr::DIFFUSE_MAP);
        LLDrawPoolAvatar::sDiffuseChannel = 0;
        if (loc != -1)
        {
            LLDrawPoolAvatar::sDiffuseChannel = LLDrawPoolAvatar::sVertexProgram->enableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
        }

        if ((sShaderLevel > 0))  // for hardware blending
        {
            sRenderingSkinned = true;
            LLDrawPoolAvatar::sVertexProgram->bind();
        }

        gRender.diffuseColor4f(1, 1, 1, 1);
    }
    else if (pass == LLDrawPoolAvatar::SHADOW_PASS_AVATAR_ALPHA_MASK)
    {
        LLDrawPoolAvatar::sVertexProgram = &gDeferredAvatarAlphaMaskShadowProgram;

        // bind diffuse tex so we can reference the alpha channel...
        S32 loc = LLDrawPoolAvatar::sVertexProgram->getUniformLocation(LLViewerShaderMgr::DIFFUSE_MAP);
        LLDrawPoolAvatar::sDiffuseChannel = 0;
        if (loc != -1)
        {
            LLDrawPoolAvatar::sDiffuseChannel = LLDrawPoolAvatar::sVertexProgram->enableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
        }

        if ((sShaderLevel > 0))  // for hardware blending
        {
            sRenderingSkinned = true;
            LLDrawPoolAvatar::sVertexProgram->bind();
        }

        gRender.diffuseColor4f(1, 1, 1, 1);
    }
}

static void shadow_bodies_end()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (sShaderLevel > 0)
    {
        LLDrawPoolAvatar::sVertexProgram->unbind();
    }
    LLDrawPoolAvatar::sVertexProgram = NULL;
    sRenderingSkinned = false;
    LLDrawPoolAvatar::sShadowPass = -1;
}

// the parts a pass collected as one record (kind 32, rigged form: indexed draws, every entry names its palette by an id of the frame's shared list and its texture by GL name; the same record the rigged alpha
// pass sends). Matrix 0 of the record is the pass's view alone (modelview, modelview * projection, normal matrix: what a draw under the pass's matrices would carry): every part is skinned to world space by its
// palette (a rigid part by its one joint) and the record's matrix takes it from there.
static void send_shadow_body_record(const std::vector<LLViewerJointMesh::ShadowPart>& parts)
{
    if (parts.empty())
    {
        return;
    }
    static std::vector<RKVkBridge::GeoEntry> entries;
    static std::vector<U8> blob;
    entries.clear();
    entries.reserve(parts.size());
    for (const LLViewerJointMesh::ShadowPart& p : parts)
    {
        RKVkBridge::GeoEntry e = {};
        e.mVertexBuffer = p.mVertexBuffer;
        e.mIndexBuffer = p.mIndexBuffer;
        e.mFirstIndex = p.mFirstIndex;
        e.mIndexCount = p.mIndexCount;
        e.mMatrix = 0;
        e.mTexcoordOffset = p.mTexcoordOffset;
        e.mTextures[0] = p.mTexture;
        e.mWeightOffset = p.mWeightOffset;
        e.mPaletteOffset = p.mPaletteId;
        e.mJoints = p.mJoints;
        e.mSpecular[3] = p.mColorAlpha;
        entries.push_back(e);
    }
    const glm::mat4 mv = gRender.getModelviewMatrix();
    const glm::mat4 mvp = gRender.getShaderProjectionMatrix() * mv;
    const glm::mat4 n = glm::transpose(glm::inverse(mv));
    F32 matrix[44];
    memcpy(matrix, glm::value_ptr(mv), 64);
    memcpy(matrix + 16, glm::value_ptr(mvp), 64);
    for (int col = 0; col < 3; ++col)
    {
        matrix[32 + 4 * col + 0] = n[col][0];
        matrix[32 + 4 * col + 1] = n[col][1];
        matrix[32 + 4 * col + 2] = n[col][2];
        matrix[32 + 4 * col + 3] = 0.f;
    }
    const size_t entries_bytes = entries.size() * sizeof(RKVkBridge::GeoEntry);
    blob.resize(entries_bytes + sizeof(matrix));
    memcpy(blob.data(), entries.data(), entries_bytes);
    memcpy(blob.data() + entries_bytes, matrix, sizeof(matrix));
    RKVkBridge::ShadowPacketsHeader header;
    header.mKind = 32;
    header.mEntries = (U32)entries.size();
    header.mMatrices = 1;
    header.mFragment = 0;
    header.mPaletteFloats = 0;
    header.mPass = 1;           // the rigged form: indexed draws, palettes of the shared list
    rk_frame_palette_flush();   // (the palettes the entries name go first)
    gRender.flush();
    RKVkBridge::shadowPackets(header, blob.data(), blob.size());
}

// the avatars a shadow pass's pool fill listed, of one render type (the avatars and the animesh are two pool types): the three passes in turn, each with its program bound once for all of them
void LLDrawPoolAvatar::renderShadowBodies(const std::vector<LLDrawable*>& avatars, U32 render_type)
{
    bool any = false;
    for (LLDrawable* d : avatars)
    {
        if (d->getRenderType() == render_type)
        {
            any = true;
            break;
        }
    }
    if (!any)
    {
        return;
    }
    sShaderLevel = LLViewerShaderMgr::instance()->getShaderLevel(LLViewerShaderMgr::SHADER_AVATAR);      // (what the pool's prerender set)
    static std::vector<LLViewerJointMesh::ShadowPart> parts;
    for (S32 pass = 0; pass < NUM_SHADOW_PASSES; ++pass)
    {
        LLVertexBuffer::unbind();
        shadow_bodies_begin(pass);
        // the walk of the avatars collects the parts the pass draws (the avatar's own rules decide which: renderShadowBody, LLVOAvatar::renderSkinned and the joints' render), the pass sends them as one record
        parts.clear();
        LLViewerJointMesh::sShadowCollect = &parts;
        for (LLDrawable* d : avatars)
        {
            if (d->getRenderType() == render_type && !d->isDead())
            {
                renderShadowBody((LLVOAvatar*)d->getVObj().get(), pass);
            }
        }
        LLViewerJointMesh::sShadowCollect = nullptr;
        send_shadow_body_record(parts);
        shadow_bodies_end();
        LLVertexBuffer::unbind();
    }
}

void LLDrawPoolAvatar::renderShadowBody(LLVOAvatar* avatarp, S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (!avatarp || avatarp->isDead() || avatarp->isUIAvatar() || avatarp->mDrawable.isNull())
    {
        return;
    }

    static LLCachedControl<bool> friends_only(gSavedSettings, "RenderAvatarFriendsOnly", false);
    if (friends_only()
        && !avatarp->isControlAvatar()
        && !avatarp->isSelf()
        && !avatarp->isBuddy())
    {
        return;
    }

    LLVOAvatar::AvatarOverallAppearance oa = avatarp->getOverallAppearance();
    bool impostor = !LLPipeline::sImpostorRender && avatarp->isImpostor();
    // no shadows if the shadows are causing this avatar to breach the limit.
    if (avatarp->isTooSlow() || impostor || (oa == LLVOAvatar::AOA_INVISIBLE))
    {
        // No shadows for impostored (including jellydolled) or invisible avs.
        return;
    }

    LLDrawPoolAvatar::sShadowPass = pass;

    if (pass == SHADOW_PASS_AVATAR_OPAQUE)
    {
        LLDrawPoolAvatar::sSkipTransparent = true;
        avatarp->renderSkinned();
        LLDrawPoolAvatar::sSkipTransparent = false;
    }
    else if (pass == SHADOW_PASS_AVATAR_ALPHA_BLEND)
    {
        LLDrawPoolAvatar::sSkipOpaque = true;
        avatarp->renderSkinned();
        LLDrawPoolAvatar::sSkipOpaque = false;
    }
    else if (pass == SHADOW_PASS_AVATAR_ALPHA_MASK)
    {
        LLDrawPoolAvatar::sSkipOpaque = true;
        avatarp->renderSkinned();
        LLDrawPoolAvatar::sSkipOpaque = false;
    }
}

S32 LLDrawPoolAvatar::getNumPasses()
{
    return 3;
}


S32 LLDrawPoolAvatar::getNumDeferredPasses()
{
    return 3;
}


void LLDrawPoolAvatar::render(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;
    if (LLPipeline::sImpostorRender)
    {
        renderAvatars(NULL, ++pass);
        return;
    }

    renderAvatars(NULL, pass); // render all avatars
}

void LLDrawPoolAvatar::beginRenderPass(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;
    //reset vertex buffer mappings
    LLVertexBuffer::unbind();

    if (LLPipeline::sImpostorRender)
    { //impostor render does not have impostors or rigid rendering
        ++pass;
    }

    switch (pass)
    {
    case 0:
        beginImpostor();
        break;
    case 1:
        beginRigid();
        break;
    case 2:
        beginSkinned();
        break;
    }

    if (pass == 0)
    { //make sure no stale colors are left over from a previous render
        gRender.diffuseColor4f(1,1,1,1);
    }
}

void LLDrawPoolAvatar::endRenderPass(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (LLPipeline::sImpostorRender)
    {
        ++pass;
    }

    switch (pass)
    {
    case 0:
        endImpostor();
        break;
    case 1:
        endRigid();
        break;
    case 2:
        endSkinned();
        break;
    }
}

void LLDrawPoolAvatar::beginImpostor()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (!LLPipeline::sReflectionRender && getType() == POOL_AVATAR)     // (the people's pools only: see beginDeferredImpostor)
    {
        LLVOAvatar::sNumVisibleAvatars = 0;
    }

        gImpostorProgram.bind();
        gImpostorProgram.setMinimumAlpha(0.01f);

    gPipeline.enableLightsFullbright();
    sDiffuseChannel = 0;
}

void LLDrawPoolAvatar::endImpostor()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

        gImpostorProgram.unbind();
    gPipeline.enableLightsDynamic();
}

void LLDrawPoolAvatar::beginRigid()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (gPipeline.shadersLoaded())
    {
        sVertexProgram = &gObjectAlphaMaskNoColorProgram;

        if (sVertexProgram != NULL)
        {   //eyeballs render with the specular shader
            sVertexProgram->bind();
            sVertexProgram->setMinimumAlpha(LLDrawPoolAvatar::sMinimumAlpha);
        }
    }
    else
    {
        sVertexProgram = NULL;
    }
}

void LLDrawPoolAvatar::endRigid()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    sShaderLevel = mShaderLevel;
    if (sVertexProgram != NULL)
    {
        sVertexProgram->unbind();
    }
}

// <FS> 2026-11-10: the avatar impostors of a pass are the rows of one record (RKVkBridge kind 41, sent by endDeferredImpostor), not an immediate mode quad with three texture binds each
static std::vector<RKVkBridge::ImpostorQuadRow> sImpostorRows;

void LLDrawPoolAvatar::beginDeferredImpostor()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    // <FS> sNumVisibleAvatars is the PEOPLE drawn this frame. The animated objects' pools are a type of their own, drawn after the people's, and begin here too: set to zero there as well (stock does), the count
    // held only the animated objects whenever any were about, so crowds got no detail reduction and the statistics showed the wrong number
    if (!LLPipeline::sReflectionRender && getType() == POOL_AVATAR)
    {
        LLVOAvatar::sNumVisibleAvatars = 0;
    }

    sVertexProgram = &gDeferredImpostorProgram;
    sDiffuseChannel = sVertexProgram->enableTexture(LLViewerShaderMgr::DIFFUSE_MAP);      // (the debug outline binds white here)
    sVertexProgram->bind();
    sVertexProgram->setMinimumAlpha(0.01f);
    sImpostorRows.clear();
}

void LLDrawPoolAvatar::endDeferredImpostor()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    sShaderLevel = mShaderLevel;
    if (!sImpostorRows.empty())
    {
        // the impostors of the pass in one record: the program is the one bound at the start of the pass, the matrices those of the pass (the quads are in agent space: no model matrix)
        gRender.syncMatrices();
        extern bool rk_motion_fold_uniforms(RKShaderProgram* program);
        rk_motion_fold_uniforms(sVertexProgram);       // (the impostors' motion vectors)
        RKVkBridge::ShadowPacketsHeader header;
        header.mKind = 41;
        header.mEntries = (U32)sImpostorRows.size();
        RKVkBridge::shadowPackets(header, sImpostorRows.data(), sImpostorRows.size() * sizeof(sImpostorRows[0]));
        sImpostorRows.clear();
    }
    sVertexProgram->disableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
    gPipeline.unbindDeferredShader(*sVertexProgram);
   sVertexProgram = NULL;
   sDiffuseChannel = 0;
}

void LLDrawPoolAvatar::beginDeferredRigid()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    sVertexProgram = &gDeferredNonIndexedDiffuseAlphaMaskNoColorProgram;       // S6.6 (the native pull program: there is no other form of it)
    sDiffuseChannel = sVertexProgram->enableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
    sVertexProgram->bind();
    sVertexProgram->setMinimumAlpha(LLDrawPoolAvatar::sMinimumAlpha);
}

void LLDrawPoolAvatar::endDeferredRigid()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    sShaderLevel = mShaderLevel;
    sVertexProgram->disableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
    sVertexProgram->unbind();
}


void LLDrawPoolAvatar::beginSkinned()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    // Used for preview only, like LLVisualParamHint
    // Uses deprecated logic!!!
    if (!gAvatarProgram.isComplete())
    {
        llassert(false); // Avatar shader shouldn't have failed if deferred shader loaded
        sVertexProgram = nullptr;
        RKShaderProgram::unbind();
        return;
    }

    sVertexProgram = &gAvatarProgram;

    sRenderingSkinned = true;

    sVertexProgram->bind();
    sVertexProgram->setMinimumAlpha(LLDrawPoolAvatar::sMinimumAlpha);
    sDiffuseChannel = sVertexProgram->enableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
}

void LLDrawPoolAvatar::endSkinned()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (sVertexProgram == nullptr)
    {
        return;
    }

    // if we're in software-blending, remember to set the fence _after_ we draw so we wait till this rendering is done
    sRenderingSkinned = false;
    sVertexProgram->disableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
    sVertexProgram->disableTexture(LLViewerShaderMgr::BUMP_MAP);
    sVertexProgram->unbind();
    sShaderLevel = mShaderLevel;

}

void LLDrawPoolAvatar::beginDeferredSkinned()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    sShaderLevel = mShaderLevel;
    sVertexProgram = &gDeferredAvatarProgram;
    sRenderingSkinned = true;

    sVertexProgram->bind();
    sVertexProgram->setMinimumAlpha(LLDrawPoolAvatar::sMinimumAlpha);
    sDiffuseChannel = sVertexProgram->enableTexture(LLViewerShaderMgr::DIFFUSE_MAP);
}

void LLDrawPoolAvatar::endDeferredSkinned()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    // if we're in software-blending, remember to set the fence _after_ we draw so we wait till this rendering is done
    sRenderingSkinned = false;
    sVertexProgram->unbind();

    sVertexProgram->disableTexture(LLViewerShaderMgr::DIFFUSE_MAP);

    sShaderLevel = mShaderLevel;

}

void LLDrawPoolAvatar::renderAvatars(LLVOAvatar* single_avatar, S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR; //LL_RECORD_BLOCK_TIME(FTM_RENDER_CHARACTERS);

    if (pass == -1)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("pass -1"); // <FS:Beq/> Tracy markup
        for (S32 i = 1; i < getNumPasses(); i++)
        { //skip impostor pass
            prerender();
            beginRenderPass(i);
            renderAvatars(single_avatar, i);
            endRenderPass(i);
        }

        return;
    }


    if (mDrawFace.empty() && !single_avatar)
    {
        return;
    }

    LLVOAvatar *avatarp { nullptr };

    if (single_avatar)
    {
        avatarp = single_avatar;
    }
    else
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("Find avatarp"); // <FS:Beq/> Tracy markup
        const LLFace *facep = mDrawFace[0];
        if (!facep || !facep->getDrawable()) // <FS:Beq/> trap possible null dereference
        {
            return;
        }
        avatarp = (LLVOAvatar *)facep->getDrawable()->getVObj().get();
    }

    if (!avatarp || avatarp->isDead() || avatarp->mDrawable.isNull()) // <FS:Beq/> trap possible null dereference
    {
        return;
    }

    // <FS:Zi> Add avatar hitbox debug
    static LLCachedControl<bool> render_hitbox(gSavedSettings, "DebugRenderHitboxes", false);
    if (render_hitbox && pass == 2 && !avatarp->isControlAvatar())
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("render_hitbox");

        // load the debug output shader
        RKShaderProgram* current_shader_program = RKShaderProgram::sCurBoundShaderPtr;
        gDebugProgram.bind();

        // set up drawing mode and remove any textures used
        RKRenderState::BlendScope blend(true);
        gRender.getTexUnit(0)->bindWhite();

        LLColor4 avatar_color = LLNetMap::getAvatarColor(avatarp->getID());
        gRender.diffuseColor4f(avatar_color.mV[VRED], avatar_color.mV[VGREEN], avatar_color.mV[VBLUE], avatar_color.mV[VALPHA]);
        gRender.setLineWidth(2.0f);

        const LLQuaternion& rot = avatarp->getRotationRegion();
        const LLVector3& pos = avatarp->getPositionAgent();
        const LLVector3& size = avatarp->getScale();

        // drawBoxOutline partly copied from llspatialpartition.cpp below

        // set up and rotate hitbox to avatar orientation, half the avatar scale in either direction
        LLVector3 v1 = size.scaledVec(LLVector3( 0.5f, 0.5f, 0.5f)) * rot;
        LLVector3 v2 = size.scaledVec(LLVector3(-0.5f, 0.5f, 0.5f)) * rot;
        LLVector3 v3 = size.scaledVec(LLVector3(-0.5f,-0.5f, 0.5f)) * rot;
        LLVector3 v4 = size.scaledVec(LLVector3( 0.5f,-0.5f, 0.5f)) * rot;

        // render the box
        gRender.begin(LLRender::LINES);

        //top
        gRender.vertex3fv((pos + v1).mV);
        gRender.vertex3fv((pos + v2).mV);
        gRender.vertex3fv((pos + v2).mV);
        gRender.vertex3fv((pos + v3).mV);
        gRender.vertex3fv((pos + v3).mV);
        gRender.vertex3fv((pos + v4).mV);
        gRender.vertex3fv((pos + v4).mV);
        gRender.vertex3fv((pos + v1).mV);

        //bottom
        gRender.vertex3fv((pos - v1).mV);
        gRender.vertex3fv((pos - v2).mV);
        gRender.vertex3fv((pos - v2).mV);
        gRender.vertex3fv((pos - v3).mV);
        gRender.vertex3fv((pos - v3).mV);
        gRender.vertex3fv((pos - v4).mV);
        gRender.vertex3fv((pos - v4).mV);
        gRender.vertex3fv((pos - v1).mV);

        //right
        gRender.vertex3fv((pos + v1).mV);
        gRender.vertex3fv((pos - v3).mV);

        gRender.vertex3fv((pos + v4).mV);
        gRender.vertex3fv((pos - v2).mV);

        //left
        gRender.vertex3fv((pos + v2).mV);
        gRender.vertex3fv((pos - v4).mV);

        gRender.vertex3fv((pos + v3).mV);
        gRender.vertex3fv((pos - v1).mV);

        gRender.end();

        // unload debug shader
        gDebugProgram.unbind();
        if (current_shader_program)
        {
            current_shader_program->bind();
        }
    }
    // </FS:Zi>
// <FS:Beq> rendertime Tracy annotations
{
    LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("check fully_loaded");
// </FS:Beq>
    if (!single_avatar && !avatarp->isFullyLoaded() )
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("avatar not loaded"); // <FS:Beq/> Tracy markup
        if (pass==0 && (!gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_PARTICLES) || LLViewerPartSim::getMaxPartCount() <= 0))
        {
            // debug code to draw a sphere in place of avatar
            gRender.getTexUnit(0)->bind(LLViewerFetchedTexture::sWhiteImagep);
            gRender.setColorMask(true, true);
            LLVector3 pos = avatarp->getPositionAgent();
            gRender.color4f(1.0f, 1.0f, 1.0f, 0.7f);

            RKRenderMatrix::push(RKRenderMatrix::Kind::Modelview);
            RKRenderMatrix::translate(RKRenderMatrix::Kind::Modelview, (F32)(pos.mV[VX]),
                           (F32)(pos.mV[VY]),
                            (F32)(pos.mV[VZ]));
             RKRenderMatrix::scale(RKRenderMatrix::Kind::Modelview, 0.15f, 0.15f, 0.3f);

             gSphere.renderGGL();

             RKRenderMatrix::pop(RKRenderMatrix::Kind::Modelview);
             gRender.setColorMask(true, false);
        }
        // don't render please
        return;
    }
}// <FS:Beq/> rendertime Tracy annotations

    static LLCachedControl<bool> friends_only(gSavedSettings, "RenderAvatarFriendsOnly", false);
    if (!single_avatar
        && friends_only()
        && !avatarp->isUIAvatar()
        && !avatarp->isControlAvatar()
        && !avatarp->isSelf()
        && !avatarp->isBuddy())
    {
        return;
    }

    bool impostor = !LLPipeline::sImpostorRender && avatarp->isImpostor() && !single_avatar;

// <FS:Beq> rendertime Tracy annotations
{
    LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("check appearance");
// </FS:Beq>
    if (( /*avatarp->isInMuteList() // <FS:Ansariel> Partially undo MAINT-5700: Draw imposter for muted avatars
          ||*/ impostor
          || (LLVOAvatar::AOA_NORMAL != avatarp->getOverallAppearance() && !avatarp->needsImpostorUpdate()) ) && pass != 0)
//        || (LLVOAvatar::AV_DO_NOT_RENDER == avatarp->getVisualMuteSettings() && !avatarp->needsImpostorUpdate()) ) && pass != 0)
    { //don't draw anything but the impostor for impostored avatars
        return;
    }
}// <FS:Beq/> rendertime Tracy annotations

    if (pass == 0 && !impostor && LLPipeline::sUnderWaterRender)
    { //don't draw foot shadows under water
        return;
    }

    LLVOAvatar *attached_av = avatarp->getAttachedAvatar();
    if (attached_av && (LLVOAvatar::AOA_NORMAL != attached_av->getOverallAppearance() || !gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_AVATAR)))
    {
        // Animesh attachment of a jellydolled or invisible parent - don't show
        return;
    }

    if (pass == 0)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("pass 0"); // <FS:Beq/> Tracy markup
        if (!LLPipeline::sReflectionRender && !avatarp->isControlAvatar())     // (people only, not animated objects)
        {
            LLVOAvatar::sNumVisibleAvatars++;
        }

//      if (impostor || (LLVOAvatar::AV_DO_NOT_RENDER == avatarp->getVisualMuteSettings() && !avatarp->needsImpostorUpdate()))
        if (impostor || (LLVOAvatar::AOA_NORMAL != avatarp->getOverallAppearance() && !avatarp->needsImpostorUpdate()))
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("render impostor"); // <FS:Beq/> Tracy markup
            RKVkBridge::ImpostorQuadRow row;
            if (avatarp->fillImpostorQuad(row))
            {
                sImpostorRows.push_back(row);
            }
            avatarp->renderImpostorDebug(sDiffuseChannel);
        }
        return;
    }

    if (pass == 1)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("render rigid meshes (eyeballs)"); // <FS:Beq/> Tracy markup
        // render rigid meshes (eyeballs) first
        avatarp->renderRigid();
        return;
    }

    if (LLPipeline::RenderAvatarCloth)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("shader level > CLOTH"); // <FS:Beq/> Tracy markup
        avatarp->updateWindEffectForDraw();     // <FS> B3d: the wind state is worked out here, once a frame, not in the update
        LLMatrix4 rot_mat;
        LLViewerCamera::getInstance()->getMatrixToLocal(rot_mat);
        LLMatrix4 cfr(OGL_TO_CFR_ROTATION);
        rot_mat *= cfr;

        LLVector4 wind;
        wind.setVec(avatarp->mWindVec);
        wind.mV[VW] = 0;
        wind = wind * rot_mat;
        wind.mV[VW] = avatarp->mWindVec.mV[VW];

        sVertexProgram->uniform4fv(LLViewerShaderMgr::AVATAR_WIND, 1, wind.mV);
        F32 phase = -1.f * (avatarp->mRipplePhase);

        F32 freq = 7.f + (noise1(avatarp->mRipplePhase) * 2.f);
        LLVector4 sin_params(freq, freq, freq, phase);
        sVertexProgram->uniform4fv(LLViewerShaderMgr::AVATAR_SINWAVE, 1, sin_params.mV);

        LLVector4 gravity(0.f, 0.f, -CLOTHING_GRAVITY_EFFECT, 0.f);
        gravity = gravity * rot_mat;
        sVertexProgram->uniform4fv(LLViewerShaderMgr::AVATAR_GRAVITY, 1, gravity.mV);
    }

    if( !single_avatar || (avatarp == single_avatar) )
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_AVATAR("renderSkinned"); // <FS:Beq/> Tracy markup
        avatarp->renderSkinned();
    }
}

static LLTrace::BlockTimerStatHandle FTM_RIGGED_VBO("Rigged VBO");

//-----------------------------------------------------------------------------
// getDebugTexture()
//-----------------------------------------------------------------------------
LLViewerTexture *LLDrawPoolAvatar::getDebugTexture()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (mReferences.empty())
    {
        return NULL;
    }
    LLFace *face = mReferences[0];
    if (!face->getDrawable())
    {
        return NULL;
    }
    const LLViewerObject *objectp = face->getDrawable()->getVObj();

    // Avatar should always have at least 1 (maybe 3?) TE's.
    return objectp->getTEImage(0);
}


LLColor3 LLDrawPoolAvatar::getDebugColor() const
{
    return LLColor3(0.f, 1.f, 0.f);
}


