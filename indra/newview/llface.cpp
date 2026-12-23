/**
 * @file llface.cpp
 * @brief LLFace class implementation
 *
 * $LicenseInfo:firstyear=2001&license=viewerlgpl$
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
#include "rkdiag.h"        // <FS> RK_DIAG: the statistics lines are off unless RK_VK_DIAG is set

#include "lldrawable.h" // lldrawable needs to be included before llface
#include "llface.h"
#include "rkmatrixtable.h"
#include "rkrigstore.h"

static_assert(LLRender::NUM_TEXTURE_CHANNELS == 7, "RKFaceRow::recIdx (rkfacetable.h) has one slot per texture channel");   // <FS> C3.3
#include "llviewertextureanim.h"

#include "llviewercontrol.h"
#include "llvolume.h"
#include <atomic>
#include <mutex>
#include <set>
#include <unordered_map>
#include "lljoint.h"      // <FS> the joints' dirty flags (gRKTexPreDirtyReads)
#include "m3math.h"
#include "llmatrix4a.h"
#include "v3color.h"

#include "lldefs.h"

#include "lldrawpoolavatar.h"
#include "lldrawpoolbump.h"
#include "rkdevicecaps.h"
#include "llrender.h"
#include "lllightconstants.h"
#include "llsky.h"
#include "llviewercamera.h"
#include "llviewertexturelist.h"
#include "rkviewertexturerecs.h"
#include "llvopartgroup.h"
#include "llvovolume.h"
#include "pipeline.h"
#include "llviewerregion.h"
#include "llviewerwindow.h"
#include "llviewershadermgr.h"
#include "llviewertexture.h"
#include "llvoavatar.h"
#include "llsculptidsize.h"
#include "llmeshrepository.h"
#include "llskinningutil.h"
// [RLVa:KB] - Checked: RLVa-2.0.0
#include "rlvhandler.h"
// [/RLVa:KB]
#include "llperfstats.h"
#include "rkvktexanim.h"
#include "rkgpuzonetimer.h"

#if LL_LINUX
// Work-around spurious used before init warning on Vector4a
//
#pragma GCC diagnostic ignored "-Wuninitialized"
#endif

#define LL_MAX_INDICES_COUNT 1000000

static LLStaticHashedString sTextureIndexIn("texture_index_in");
static LLStaticHashedString sColorIn("color_in");

bool LLFace::sSafeRenderSelect = true; // false
thread_local bool LLFace::sStampedByCaller = false;
thread_local std::vector<LLFace::Ref>* LLFace::sStampSink = nullptr;


#define DOTVEC(a,b) (a.mV[0]*b.mV[0] + a.mV[1]*b.mV[1] + a.mV[2]*b.mV[2])

/*
For each vertex, given:
    B - binormal
    T - tangent
    N - normal
    P - position

The resulting texture coordinate <u,v> is:

    u = 2(B dot P)
    v = 2(T dot P)
*/
void planarProjection(LLVector2 &tc, const LLVector4a& normal,
                      const LLVector4a &center, const LLVector4a& vec)
{
    LLVector4a binormal;
    F32 d = normal[0];

    if (d >= 0.5f || d <= -0.5f)
    {
        if (d < 0)
        {
            binormal.set(0,-1,0);
        }
        else
        {
            binormal.set(0, 1, 0);
        }
    }
    else
    {
        if (normal[1] > 0)
        {
            binormal.set(-1,0,0);
        }
        else
        {
            binormal.set(1,0,0);
        }
    }
    LLVector4a tangent;
    tangent.setCross3(binormal,normal);

    tc.mV[1] = -((tangent.dot3(vec).getF32())*2 - 0.5f);
    tc.mV[0] = 1.0f+((binormal.dot3(vec).getF32())*2 - 0.5f);
}

////////////////////
//
// LLFace implementation
//

void LLFace::init(LLDrawable* drawablep, LLViewerObject* objp)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;
    row().lastUpdateTime = gFrameTimeSeconds;
    row().lastMoveTime = 0.f;
    row().lastSkinTime = gFrameTimeSeconds;
    row().vSize = 0.f;
    row().pixelArea = 16.f;
    row().state      = GLOBAL;
    mDrawPoolp  = NULL;
    mPoolType = 0;
    row().centerLocal = objp->getPosition();
    row().centerAgent = drawablep->getPositionAgent();
    row().distance   = 0.f;

    row().geomCount      = 0;
    row().geomIndex      = 0;
    row().indicesCount   = 0;

    //special value to indicate uninitialized position
    row().indicesIndex   = 0xFFFFFFFF;

    for (U32 i = 0; i < LLRender::NUM_TEXTURE_CHANNELS; ++i)
    {
        mIndexInTex[i] = 0;
        mTexture[i] = NULL;
    }

    row().teOffset       = -1;
    row().textureIndex = FACE_DO_NOT_BATCH_TEXTURES;

    setDrawable(drawablep);
    mVObjp = objp;

    row().referenceIndex = -1;

    mTextureMatrix = NULL;
    // <FS> a new face of a volume with a texture animation has no matrix slot, so no parameters yet: the animation is visited at the next updateClass (the GPU path writes parameters when an input changed)
    if (objp && objp->getPCode() == LL_PCODE_VOLUME)
    {
        if (LLViewerTextureAnim* anim = static_cast<LLVOVolume*>(objp)->mTextureAnimp)
        {
            anim->markDirty();
        }
    }

    row().faceColor = LLColor4(1,0,0,1);

    row().importanceToCamera = 0.f ;
    row().boundingSphereRadius = 0.0f ;

    row().texExtents[0].set(0, 0);
    row().texExtents[1].set(1, 1);
    row().hasMedia = false ;
    row().isMediaAllowed = true;

// [SL:KB] - Patch: Render-TextureToggle (Catznip-4.0)
    mShowDiffTexture = true;
// [/SL:KB]
}

void LLFace::destroy()
{
    if (gDebugRender)
    {
        gPipeline.checkReferences(this);
    }

    for (U32 i = 0; i < LLRender::NUM_TEXTURE_CHANNELS; ++i)
    {
        if(mTexture[i].notNull())
        {
            mTexture[i]->removeFace(i, this) ;
            mTexture[i] = NULL;
        }
    }

    if (isState(LLFace::PARTICLE))
    {
        clearState(LLFace::PARTICLE);
    }

    if (mDrawPoolp)
    {
        mDrawPoolp->removeFace(this);
        mDrawPoolp = NULL;
    }

    if (mTextureMatrix)
    {
        RKMatrixTable::free(mTextureMatrix);       // <FS> C3.4: a matrix of the matrix table (rkmatrixtable.h): its row is quarantined, a stale pointer still reads it
        mTextureMatrix = NULL;

        if (mDrawablep)
        {
            LLSpatialGroup* group = mDrawablep->getSpatialGroup();
            if (group)
            {
                group->dirtyGeom();
                gPipeline.markRebuild(group);
            }
        }
    }

    mDrawablep = NULL;
    mVObjp = NULL;
}

void LLFace::setWorldMatrix(const LLMatrix4 &mat)
{
    LL_ERRS() << "Faces on this drawable are not independently modifiable\n" << LL_ENDL;
}

void LLFace::setPool(LLFacePool* pool)
{
    mDrawPoolp = pool;
}

void LLFace::setPool(LLFacePool* new_pool, LLViewerTexture *texturep)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;

    if (!new_pool)
    {
        LL_ERRS() << "Setting pool to null!" << LL_ENDL;
    }

    if (new_pool != mDrawPoolp)
    {
        // Remove from old pool
        if (mDrawPoolp)
        {
            mDrawPoolp->removeFace(this);

            if (mDrawablep)
            {
                gPipeline.markRebuild(mDrawablep, LLDrawable::REBUILD_ALL);
            }
        }
        row().geomIndex = 0;

        // Add to new pool
        if (new_pool)
        {
            new_pool->addFace(this);
        }
        mDrawPoolp = new_pool;
    }

    setTexture(texturep) ;
}

void LLFace::setTexture(U32 ch, LLViewerTexture* tex)
{
    llassert(ch < LLRender::NUM_TEXTURE_CHANNELS);

    if(mTexture[ch] == tex)
    {
        return ;
    }

// [SL:KB] - Patch: Render-TextureToggle (Catznip-4.0)
    if ( (LLRender::DIFFUSE_MAP == ch) && (!mShowDiffTexture) )
    {
        mOrigDiffTexture = tex;
        if (LLViewerFetchedTexture::sDefaultDiffuseImagep.get() == mTexture[ch].get())
            return;
    }
// [/SL:KB]

    if(mTexture[ch].notNull())
    {
        mTexture[ch]->removeFace(ch, this) ;
    }

    if(tex)
    {
        tex->addFace(ch, this) ;
    }

    mTexture[ch] = tex ;

    if (tex)
    {
        // <FS> C2 (doc/vulkan/PLAN-clean-core.md): every texture a face uses gets its handle, and the handle is checked to give the same texture back. Nothing else uses the handles yet;
        // this exercises the table at the rate of the viewer's own face traffic and logs its figures (the first check, then every 50,000th).
        static std::atomic<U64> sChecks{0}, sBad{0};
        const U32 handle = tex->getRenderHandle();
        if (handle && LLViewerTexture::fromRenderHandle(handle) != tex)
        {
            ++sBad;
        }
        const U64 n = ++sChecks;
        if (n == 1 || n % 50000 == 0)
        {
            const RKTexHandles::Stats s = RKTexHandles::stats();
            RK_DIAG("TexHandle") << "texture handles: " << n << " face uses checked, " << sBad.load() << " did not resolve to their texture; live " << s.mLive << ", peak " << s.mPeak
                                  << ", slots used " << s.mNext << ", handed out " << s.mAcquired << ", table full " << s.mFull << LL_ENDL;
        }
    }
}

void LLFace::setTexture(LLViewerTexture* tex)
{
    setDiffuseMap(tex);
}

void LLFace::setDiffuseMap(LLViewerTexture* tex)
{
    setTexture(LLRender::DIFFUSE_MAP, tex);
}

void LLFace::setAlternateDiffuseMap(LLViewerTexture* tex)
{
    setTexture(LLRender::ALTERNATE_DIFFUSE_MAP, tex);
}

void LLFace::setNormalMap(LLViewerTexture* tex)
{
    setTexture(LLRender::NORMAL_MAP, tex);
}

void LLFace::setSpecularMap(LLViewerTexture* tex)
{
    setTexture(LLRender::SPECULAR_MAP, tex);
}

void LLFace::dirtyTexture()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;

    LLDrawable* drawablep = getDrawable();

    if (mVObjp.notNull() && mVObjp->getVolume())
    {
        for (U32 ch = 0; ch < LLRender::NUM_TEXTURE_CHANNELS; ++ch)
        {
            if (mTexture[ch].notNull() && mTexture[ch]->getComponents() == 4)
            { //dirty texture on an alpha object should be treated as an LoD update
                LLVOVolume* vobj = drawablep->getVOVolume();
                if (vobj)
                {
                    vobj->mLODChanged = true;

                    vobj->updateVisualComplexity();
                }
                gPipeline.markRebuild(drawablep, LLDrawable::REBUILD_VOLUME);
            }
        }
    }

    gPipeline.markTextured(drawablep);
}

void LLFace::switchTexture(U32 ch, LLViewerTexture* new_texture)
{
    llassert(ch < LLRender::NUM_TEXTURE_CHANNELS);

    if(mTexture[ch] == new_texture)
    {
        return ;
    }

    if(!new_texture)
    {
        LL_ERRS() << "Can not switch to a null texture." << LL_ENDL;
        return;
    }

    if (ch == LLRender::DIFFUSE_MAP)
    {
        if (getViewerObject())
        {
            getViewerObject()->changeTEImage(row().teOffset, new_texture);
        }
    }

    setTexture(ch, new_texture);
    dirtyTexture();
}

void LLFace::stampTextures()
{
    row().lastPixelAreaUpdate = 0.f;     // the size read by the texture priority is refreshed at most every 0.1 s (calcPixelArea): after a change the next evaluation must not read the old one
    RKTexRecs::faceChanged(this);   // <FS> H6: its record is filled again
    for (U32 ch = 0; ch < LLRender::NUM_TEXTURE_CHANNELS; ++ch)
    {
        if (mTexture[ch].notNull())
        {
            mTexture[ch]->bumpFaceStamp();
        }
    }
}

// <FS> the same as stampTextures, for a batch of stamps made in one frame: each texture is bumped once that frame (the stamp is only ever compared for equality)
void LLFace::stampTexturesOnce(U32 frame)
{
    row().lastPixelAreaUpdate = 0.f;
    RKTexRecs::faceChanged(this);
    for (U32 ch = 0; ch < LLRender::NUM_TEXTURE_CHANNELS; ++ch)
    {
        if (mTexture[ch].notNull())
        {
            mTexture[ch]->bumpFaceStampOnce(frame);
        }
    }
}

void LLFace::setTEOffset(const S32 te_offset)
{
    row().teOffset = te_offset;
    stampTextures();
}


void LLFace::setFaceColor(const LLColor4& color)
{
    row().faceColor = color;
    setState(USE_FACE_COLOR);
}

void LLFace::unsetFaceColor()
{
    clearState(USE_FACE_COLOR);
}

void LLFace::setDrawable(LLDrawable *drawable)
{
    mDrawablep  = drawable;
    mXform      = &drawable->xform();
    stampTextures();
}

void LLFace::setSize(S32 num_vertices, S32 num_indices, bool align)
{
    if (align)
    {
        //allocate vertices in blocks of 4 for alignment
        num_vertices = (num_vertices + 0x3) & ~0x3;
    }

    if (row().geomCount != num_vertices ||
        row().indicesCount != num_indices)
    {
        row().geomCount    = num_vertices;
        row().indicesCount = num_indices;
        mVertexBuffer = NULL;
    }

    llassert(verify());
}

void LLFace::setGeomIndex(U16 idx)
{
    if (row().geomIndex != idx)
    {
        row().geomIndex = idx;
        mVertexBuffer = NULL;
    }
}

void LLFace::setTextureIndex(U8 index)
{
    if (index != row().textureIndex)
    {
        row().textureIndex = index;

        if (row().textureIndex != FACE_DO_NOT_BATCH_TEXTURES)
        {
            mDrawablep->setState(LLDrawable::REBUILD_POSITION);
        }
    }
}

void LLFace::setIndicesIndex(S32 idx)
{
    if (row().indicesIndex != idx)
    {
        row().indicesIndex = idx;
        mVertexBuffer = NULL;
    }
}

//============================================================================

U16 LLFace::getGeometryAvatar(
                        LLStrider<LLVector3> &vertices,
                        LLStrider<LLVector3> &normals,
                        LLStrider<LLVector2> &tex_coords,
                        LLStrider<F32>       &vertex_weights,
                        // <FS:Ansariel> Vectorized Weight4Strider and ClothWeightStrider by Drake Arconis
                        //LLStrider<LLVector4> &clothing_weights)
                        LLStrider<LLVector4a> &clothing_weights)
                        // </FS:Ansariel>
{
    if (mVertexBuffer.notNull())
    {
        mVertexBuffer->getVertexStrider      (vertices, row().geomIndex, row().geomCount);
        mVertexBuffer->getNormalStrider      (normals, row().geomIndex, row().geomCount);
        mVertexBuffer->getTexCoord0Strider    (tex_coords, row().geomIndex, row().geomCount);
        mVertexBuffer->getWeightStrider(vertex_weights, row().geomIndex, row().geomCount);
        mVertexBuffer->getClothWeightStrider(clothing_weights, row().geomIndex, row().geomCount);
    }

    return row().geomIndex;
}

U16 LLFace::getGeometry(LLStrider<LLVector3> &vertices, LLStrider<LLVector3> &normals,
                        LLStrider<LLVector2> &tex_coords, LLStrider<U16> &indicesp)
{
    if (mVertexBuffer.notNull())
    {
        mVertexBuffer->getVertexStrider(vertices,   row().geomIndex, row().geomCount);
        if (mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_NORMAL))
        {
            mVertexBuffer->getNormalStrider(normals,    row().geomIndex, row().geomCount);
        }
        if (mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_TEXCOORD0))
        {
            mVertexBuffer->getTexCoord0Strider(tex_coords, row().geomIndex, row().geomCount);
        }

        mVertexBuffer->getIndexStrider(indicesp, row().indicesIndex, row().indicesCount);
    }

    return row().geomIndex;
}

void LLFace::updateCenterAgent()
{
    if (sStampSink)
    {
        sStampSink->push_back({ this, mRowId });
    }
    else
    {
        stampTextures();
    }
    if (mDrawablep->isActive())
    {
        // <FS> PLAN-avatars.md stage C: nobody reads row().centerAgent of an active drawable (getPositionAgent() works the position out from centerLocal and the render matrix when it is asked for), and an
        // attachment never becomes static (LLDrawable::makeStatic leaves it active), so its stored centre is not kept up to date every move
        if (!(mVObjp.notNull() && mVObjp->isAttachment()))
        {
            row().centerAgent = row().centerLocal * getRenderMatrix();
        }
    }
    else
    {
        row().centerAgent = row().centerLocal;
    }
}

void LLFace::renderSelected(LLViewerTexture *imagep, const LLColor4& color)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;

    if (mDrawablep == NULL || mDrawablep->getSpatialGroup() == NULL)
    {
        return;
    }

    mDrawablep->getSpatialGroup()->rebuildGeom();
    mDrawablep->getSpatialGroup()->rebuildMesh();

    if (mVertexBuffer.isNull())
    {
        return;
    }

    if (row().geomCount > 0 && row().indicesCount > 0)
    {
        gRender.getTexUnit(0)->bind(imagep);

        RKRenderMatrix::push(RKRenderMatrix::Kind::Modelview);
        if (mDrawablep->isActive())
        {
            RKRenderMatrix::multiply(RKRenderMatrix::Kind::Modelview, (F32*)mDrawablep->getRenderMatrix().mMatrix);
        }
        else
        {
            RKRenderMatrix::multiply(RKRenderMatrix::Kind::Modelview, (F32*)mDrawablep->getRegion()->mRenderMatrix.mMatrix);
        }

        gRender.diffuseColor4fv(color.mV);

        if (mDrawablep->isState(LLDrawable::RIGGED))
        {
#if 0 // TODO --  there is no way this won't destroy our GL machine as implemented, rewrite it to not rely on software skinning
            LLVOVolume* volume = mDrawablep->getVOVolume();
            if (volume)
            {
                LLRiggedVolume* rigged = volume->getRiggedVolume();
                if (rigged)
                {
                    // called when selecting a face during edit of a mesh object
                    RKRenderState::PolygonOffsetScope offset(true);
                    gRender.setPolygonOffset(-1.f, -1.f);
                    RKRenderMatrix::multiply(RKRenderMatrix::Kind::Modelview, (F32*) volume->getRelativeXform().mMatrix);
                    const LLVolumeFace& vol_face = rigged->getVolumeFace(getTEOffset());
                    // <FS:Ansariel> Use a vbo for the static LLVertexBuffer::drawArray/Element functions; by Drake Arconis/Shyotl Kuhr
                    //LLVertexBuffer::unbind();
                    //glVertexPointer(3, GL_FLOAT, 16, vol_face.mPositions);
                    //if (vol_face.mTexCoords)
                    //{
                    //  glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                    //  glTexCoordPointer(2, GL_FLOAT, 8, vol_face.mTexCoords);
                    //}
                    //gRender.syncMatrices();
                    //glDrawElements(GL_TRIANGLES, vol_face.mNumIndices, GL_UNSIGNED_SHORT, vol_face.mIndices);
                    //glDisableClientState(GL_TEXTURE_COORD_ARRAY);
                    LLVertexBuffer::drawElements(LLRender::TRIANGLES, vol_face.mPositions, vol_face.mTexCoords, vol_face.mNumIndices, vol_face.mIndices);
                    // </FS:Ansariel>
                }
            }
#endif
        }
        else
        {
            // cheaters sometimes prosper...
            //
            LLVertexBuffer* vertex_buffer = mVertexBuffer.get();
            // To display selection markers (white squares with the rounded cross at the center)
            // on faces with GLTF textures we use a spectal vertex buffer with other transforms
            if (const LLTextureEntry* te = getTextureEntry())
            {
                if (te->getGLTFRenderMaterial())
                {
                    vertex_buffer = mVertexBufferGLTF.get();
                }
            }
            // Draw the selection marker using the correctly chosen vertex buffer
            if (vertex_buffer)
            {
                vertex_buffer->setBuffer();
                vertex_buffer->draw(LLRender::TRIANGLES, row().indicesCount, row().indicesIndex);
            }
        }

        RKRenderMatrix::pop(RKRenderMatrix::Kind::Modelview);
    }
}


// <FS> The selection's wireframe of a mesh draws the volume face's CPU arrays. Through the immediate mode that is one call per index and a flush every 2048 vertices: for a worn body mesh about 1.5 ms a frame on the main
// thread (a hundred draws), for as long as it is selected, and the arrays do not change while it is selected. A face's positions and indices are copied into a vertex buffer once and the buffer is drawn in one call;
// it is made again when the face's arrays, counts or (for a rigged volume) the count of skinning updates change. RK_VK_SELWIRE=0: the immediate mode as before. Main thread only.
namespace
{
struct SelWire
{
    LLPointer<LLVertexBuffer> mBuf;
    const void* mPos = nullptr;
    const void* mIdx = nullptr;
    S32 mVerts = 0, mIndices = 0;
    U32 mSerial = 0, mUsed = 0;
};
std::unordered_map<const LLVolumeFace*, SelWire> sSelWire;
U32 sSelWireSweep = 0;
}

void renderFace(LLDrawable* drawable, LLFace *face)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;

    LLVOVolume* vobj = drawable->getVOVolume();
    if (vobj)
    {
        LLVolume* volume = NULL;
        U32 serial = 0;

        if (drawable->isState(LLDrawable::RIGGED))
        {
            LLRiggedVolume* rigged = vobj->getRiggedVolume();
            volume = rigged;
            serial = rigged ? rigged->mSkinSerial : 0;
        }
        else
        {
            volume = vobj->getVolume();
        }

        if (volume)
        {
            const LLVolumeFace& vol_face = volume->getVolumeFace(face->getTEOffset());
            static const bool wire_cache = !getenv("RK_VK_SELWIRE") || atoi(getenv("RK_VK_SELWIRE")) != 0;
            if (wire_cache && vol_face.mPositions && vol_face.mIndices && vol_face.mNumVertices > 0 && vol_face.mNumIndices > 0 && (!vobj->isSculpted() || vobj->isMesh()) && !vobj->isFlexible())
            {
                const U32 frame = LLFrameTimer::getFrameCount();
                if (frame - sSelWireSweep >= 120)
                {
                    for (auto it = sSelWire.begin(); it != sSelWire.end();)
                    {
                        it = (frame - it->second.mUsed >= 120) ? sSelWire.erase(it) : std::next(it);        // (not drawn for two seconds: the selection moved on)
                    }
                    sSelWireSweep = frame;
                }
                SelWire& w = sSelWire[&vol_face];
                static U64 wire_calls = 0, wire_new = 0, wire_ptr = 0, wire_count = 0, wire_serial = 0, wire_verts = 0, wire_tris = 0;
                ++wire_calls;
                if (w.mBuf.isNull() || w.mPos != vol_face.mPositions || w.mIdx != vol_face.mIndices || w.mVerts != vol_face.mNumVertices || w.mIndices != vol_face.mNumIndices || w.mSerial != serial)
                {
                    wire_new += w.mBuf.isNull();
                    wire_ptr += !w.mBuf.isNull() && (w.mPos != vol_face.mPositions || w.mIdx != vol_face.mIndices);
                    wire_count += !w.mBuf.isNull() && (w.mVerts != vol_face.mNumVertices || w.mIndices != vol_face.mNumIndices);
                    wire_serial += !w.mBuf.isNull() && w.mSerial != serial;
                    wire_verts += vol_face.mNumVertices;
                    RK_CPU_ZONE("selection: wireframe buffer build");
                    w.mBuf = nullptr;
                    LLPointer<LLVertexBuffer> buf = new LLVertexBuffer(LLVertexBuffer::MAP_VERTEX);
                    LLStrider<LLVector3> verts;
                    LLStrider<U16> indices;
                    if (buf->allocateBuffer(vol_face.mNumVertices, vol_face.mNumIndices) && buf->getVertexStrider(verts) && buf->getIndexStrider(indices))
                    {
                        for (S32 i = 0; i < vol_face.mNumVertices; ++i)
                        {
                            verts[i].set(vol_face.mPositions[i].getF32ptr());
                        }
                        memcpy(indices.get(), vol_face.mIndices, sizeof(U16) * (size_t)vol_face.mNumIndices);
                        buf->unmapBuffer();
                        w.mBuf = buf;
                    }
                    w.mPos = vol_face.mPositions;
                    w.mIdx = vol_face.mIndices;
                    w.mVerts = vol_face.mNumVertices;
                    w.mIndices = vol_face.mNumIndices;
                    w.mSerial = serial;
                }
                w.mUsed = frame;
                wire_tris += vol_face.mNumIndices / 3;
                if ((wire_calls % 2000) == 0)
                {
                    RK_DIAG("SelWire") << "selection wireframe faces drawn " << wire_calls << ": buffer made new " << wire_new << ", again because the arrays moved " << wire_ptr << ", the counts changed " << wire_count << ", the skinning serial changed " << wire_serial
                        << "; vertices copied " << wire_verts << ", triangles drawn " << wire_tris << LL_ENDL;
                }
                if (w.mBuf.notNull())
                {
                    RK_CPU_ZONE("selection: wireframe buffer draw");
                    gRender.syncMatrices();
                    w.mBuf->setBuffer();
                    w.mBuf->drawRange(LLRender::TRIANGLES, 0, vol_face.mNumVertices - 1, vol_face.mNumIndices, 0);
                    LLVertexBuffer::unbind();
                    return;
                }
            }
            LLVertexBuffer::drawElements(LLRender::TRIANGLES, vol_face.mPositions, NULL, vol_face.mNumIndices, vol_face.mIndices);
        }
    }
}

void LLFace::renderOneWireframe(const LLColor4 &color, F32 fogCfx, bool wireframe_selection, bool bRenderHiddenSelections, bool shader)
{
    if (bRenderHiddenSelections)
    {
        gRender.blendFunc(LLRender::BF_SOURCE_COLOR, LLRender::BF_ONE);
        RKRenderState::DepthScope gls_depth(true, false, RKRenderState::CompareOp::GreaterEqual);
        if (shader)
        {
            gRender.diffuseColor4f(color.mV[VRED], color.mV[VGREEN], color.mV[VBLUE], 0.4f);
            renderFace(mDrawablep, this);
        }
        else
        {
            gRender.flush();
            {
                gRender.diffuseColor4f(color.mV[VRED], color.mV[VGREEN], color.mV[VBLUE], 0.4f);
                renderFace(mDrawablep, this);
            }
        }
    }

    gRender.flush();
    gRender.setSceneBlendType(LLRender::BT_ALPHA);

    gRender.diffuseColor4f(color.mV[VRED] * 2, color.mV[VGREEN] * 2, color.mV[VBLUE] * 2, color.mV[VALPHA]);

    {
        RKRenderState::BlendScope depth(false, !wireframe_selection);

        // F3.2: LLGLEnable offset(GL_POLYGON_OFFSET_LINE) had no effect on the render state block (never mapped); dropped
        gRender.setPolygonOffset(3.f, 3.f);
        gRender.setLineWidth(5.f); // <FS> Line width OGL core profile fix by Rye Mutt
        gRender.setPolygonMode(RKRenderState::PolygonMode::Line);
        renderFace(mDrawablep, this);
    }
}

void LLFace::printDebugInfo() const
{
    LLFacePool *poolp = getPool();
    LL_INFOS() << "Object: " << getViewerObject()->mID << LL_ENDL;
    if (getDrawable())
    {
        LL_INFOS() << "Type: " << LLPrimitive::pCodeToString(getDrawable()->getVObj()->getPCode()) << LL_ENDL;
    }
    if (getTexture())
    {
        LL_INFOS() << "Texture: " << getTexture() << " Comps: " << (U32)getTexture()->getComponents() << LL_ENDL;
    }
    else
    {
        LL_INFOS() << "No texture: " << LL_ENDL;
    }

    LL_INFOS() << "Face: " << this << LL_ENDL;
    LL_INFOS() << "State: " << getState() << LL_ENDL;
    LL_INFOS() << "Geom Index Data:" << LL_ENDL;
    LL_INFOS() << "--------------------" << LL_ENDL;
    LL_INFOS() << "GI: " << row().geomIndex << " Count:" << row().geomCount << LL_ENDL;
    LL_INFOS() << "Face Index Data:" << LL_ENDL;
    LL_INFOS() << "--------------------" << LL_ENDL;
    LL_INFOS() << "II: " << row().indicesIndex << " Count:" << row().indicesCount << LL_ENDL;
    LL_INFOS() << LL_ENDL;

    if (poolp)
    {
        poolp->printDebugInfo();

        S32 pool_references = 0;
        for (std::vector<LLFace*>::iterator iter = poolp->mReferences.begin();
             iter != poolp->mReferences.end(); iter++)
        {
            LLFace *facep = *iter;
            if (facep == this)
            {
                LL_INFOS() << "Pool reference: " << pool_references << LL_ENDL;
                pool_references++;
            }
        }

        if (pool_references != 1)
        {
            LL_INFOS() << "Incorrect number of pool references!" << LL_ENDL;
        }
    }

#if 0
    LL_INFOS() << "Indices:" << LL_ENDL;
    LL_INFOS() << "--------------------" << LL_ENDL;

    const U32 *indicesp = getRawIndices();
    S32 indices_count = getIndicesCount();
    S32 geom_start = getGeomStart();

    for (S32 i = 0; i < indices_count; i++)
    {
        LL_INFOS() << i << ":" << indicesp[i] << ":" << (S32)(indicesp[i] - geom_start) << LL_ENDL;
    }
    LL_INFOS() << LL_ENDL;

    LL_INFOS() << "Vertices:" << LL_ENDL;
    LL_INFOS() << "--------------------" << LL_ENDL;
    for (S32 i = 0; i < row().geomCount; i++)
    {
        LL_INFOS() << row().geomIndex + i << ":" << poolp->getVertex(row().geomIndex + i) << LL_ENDL;
    }
    LL_INFOS() << LL_ENDL;
#endif
}

// Transform the texture coordinates for this face.
// <FS> a face's texture matrix slot holds the parameters of its animation when RKTexAnimOnGPU is on (rkvktexanim.h; the vertex shader makes the matrix): what is baked into texture
// coordinates (small faces, a rebuild before the face is in the animated state) is the matrix the parameters give at this moment
static const LLMatrix4& bake_tex_matrix(const LLMatrix4* m, LLMatrix4& scratch)
{
    if (!RKVkTexAnim::isParams((const F32*)m->mMatrix))
    {
        return *m;
    }
    RKVkTexAnim::evaluateNow((const F32*)m->mMatrix, (F32*)scratch.mMatrix);
    return scratch;
}

static void xform(LLVector2 &tex_coord, F32 cosAng, F32 sinAng, F32 offS, F32 offT, F32 magS, F32 magT)
{
    // New, good way
    F32 s = tex_coord.mV[0];
    F32 t = tex_coord.mV[1];

    // Texture transforms are done about the center of the face.
    s -= 0.5;
    t -= 0.5;

    // Handle rotation
    F32 temp = s;
    s  = s     * cosAng + t * sinAng;
    t  = -temp * sinAng + t * cosAng;

    // Then scale
    s *= magS;
    t *= magT;

    // Then offset
    s += offS + 0.5f;
    t += offT + 0.5f;

    tex_coord.mV[0] = s;
    tex_coord.mV[1] = t;
}

// Transform the texture coordinates for this face.
static void xform4a(LLVector4a &tex_coord, const LLVector4a& trans, const LLVector4Logical& mask, const LLVector4a& rot0, const LLVector4a& rot1, const LLVector4a& offset, const LLVector4a& scale)
{
    //tex coord is two coords, <s0, t0, s1, t1>
    LLVector4a st;

    // Texture transforms are done about the center of the face.
    st.setAdd(tex_coord, trans);

    // <s0 * cosAng, s0*-sinAng, s1*cosAng, s1*-sinAng>
    LLVector4a s0;
    s0.splat(st, 0);
    LLVector4a s1;
    s1.splat(st, 2);
    LLVector4a ss;
    ss.setSelectWithMask(mask, s1, s0);

    LLVector4a a;
    a.setMul(rot0, ss);

    // <t0*sinAng, t0*cosAng, t1*sinAng, t1*cosAng>
    LLVector4a t0;
    t0.splat(st, 1);
    LLVector4a t1;
    t1.splat(st, 3);
    LLVector4a tt;
    tt.setSelectWithMask(mask, t1, t0);

    LLVector4a b;
    b.setMul(rot1, tt);

    st.setAdd(a,b);

    // Then scale
    st.mul(scale);

    // Then offset
    tex_coord.setAdd(st, offset);
}


bool less_than_max_mag(const LLVector4a& vec)
{
    LLVector4a MAX_MAG;
    MAX_MAG.splat(1024.f*1024.f);

    LLVector4a val;
    val.setAbs(vec);

    S32 lt = val.lessThan(MAX_MAG).getGatheredBits() & 0x7;

    return lt == 0x7;
}

bool LLFace::genVolumeBBoxes(const LLVolume &volume, S32 f,
                             const LLMatrix4& mat_vert_in, bool global_volume)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;

    //get bounding box
    if (mDrawablep->isState(LLDrawable::REBUILD_VOLUME | LLDrawable::REBUILD_POSITION | LLDrawable::REBUILD_RIGGED))
    {
        if (f >= volume.getNumVolumeFaces())
        {
            LL_WARNS() << "Generating bounding box for invalid face index!" << LL_ENDL;
            f = 0;
        }

        const LLVolumeFace &face = volume.getVolumeFace(f);

        // MAINT-8264 - stray vertices, especially in low LODs, cause bounding box errors.
        if (face.mNumVertices < 3)
        {
            LL_DEBUGS("RiggedBox") << "skipping face " << f << ", bad num vertices "
                                   << face.mNumVertices << " " << face.mNumIndices << " " << face.mWeights << LL_ENDL;
            return false;
        }

        //VECTORIZE THIS
        LLMatrix4a mat_vert;
        mat_vert.loadu(mat_vert_in);

        llassert(less_than_max_mag(face.mExtents[0]));
        llassert(less_than_max_mag(face.mExtents[1]));

        matMulBoundBox(mat_vert, face.mExtents, row().extents);

        if (!mDrawablep->isActive())
        {   // Shift position for region
            LLVector4a offset;
            offset.load3(mDrawablep->getRegion()->getOriginAgent().mV);
            row().extents[0].add(offset);
            row().extents[1].add(offset);
        }

        LLVector4a t;
        t.setAdd(row().extents[0],row().extents[1]);
        t.mul(0.5f);

        row().centerLocal.set(t.getF32ptr());

        t.setSub(row().extents[1],row().extents[0]);
        row().boundingSphereRadius = t.getLength3().getF32()*0.5f;

        updateCenterAgent();
    }

    return true;
}



// convert surface coordinates to texture coordinates, based on
// the values in the texture entry.  probably should be
// integrated with getGeometryVolume() for its texture coordinate
// generation - but i'll leave that to someone more familiar
// with the implications.
LLVector2 LLFace::surfaceToTexture(LLVector2 surface_coord, const LLVector4a& position, const LLVector4a& normal)
{
    LLVector2 tc = surface_coord;

    const LLTextureEntry *tep = getTextureEntry();

    if (tep == NULL)
    {
        // can't do much without the texture entry
        return surface_coord;
    }

    //VECTORIZE THIS
    // see if we have a non-default mapping
    U8 texgen = tep->getTexGen();
    if (texgen != LLTextureEntry::TEX_GEN_DEFAULT)
    {
        LLVector4a& center = *(mDrawablep->getVOVolume()->getVolume()->getVolumeFace(row().teOffset).mCenter);

        LLVector4a volume_position;
        LLVector3 v_position(position.getF32ptr());

        volume_position.load3(mDrawablep->getVOVolume()->agentPositionToVolume(v_position).mV);

        if (!mDrawablep->getVOVolume()->isVolumeGlobal())
        {
            LLVector4a scale;
            scale.load3(mVObjp->getScale().mV);
            volume_position.mul(scale);
        }

        LLVector4a volume_normal;
        LLVector3 v_normal(normal.getF32ptr());
        volume_normal.load3(mDrawablep->getVOVolume()->agentDirectionToVolume(v_normal).mV);
        volume_normal.normalize3fast();

        if (texgen == LLTextureEntry::TEX_GEN_PLANAR)
        {
            planarProjection(tc, volume_normal, center, volume_position);
        }
    }

    if (mTextureMatrix) // if we have a texture matrix, use it
    {
        LLVector3 tc3(tc);
        LLMatrix4 tex_mat_scratch;
        tc3 = tc3 * bake_tex_matrix(mTextureMatrix, tex_mat_scratch);
        tc = LLVector2(tc3);
    }

    else // otherwise use the texture entry parameters
    {
        xform(tc, cos(tep->getRotation()), sin(tep->getRotation()),
              tep->mOffsetS, tep->mOffsetT, tep->mScaleS, tep->mScaleT);
    }


    return tc;
}

// Returns scale compared to default texgen, and face orientation as calculated
// by planarProjection(). This is needed to match planar texgen parameters.
void LLFace::getPlanarProjectedParams(LLQuaternion* face_rot, LLVector3* face_pos, F32* scale) const
{
    const LLMatrix4& vol_mat = getWorldMatrix();
    if( ! getViewerObject() )
    {
        LL_WARNS() << "No viewer object" << LL_ENDL;
        return;
    }
    if( ! getViewerObject()->getVolume() )
    {
        LL_WARNS() << "No volume" << LL_ENDL;
        return;
    }

    if( getViewerObject()->getVolume()->getNumVolumeFaces() <= row().teOffset )
    {
        LL_WARNS() << "No volume face" << (S32)row().teOffset << LL_ENDL;
        return;
    }

    const LLVolumeFace& vf = getViewerObject()->getVolume()->getVolumeFace(row().teOffset);
    if (! (vf.mNormals && vf.mTangents))
    {
        return;
    }
    const LLVector4a& normal4a = *vf.mNormals;
    const LLVector4a& tangent  = *vf.mTangents;

    LLVector4a binormal4a;
    binormal4a.setCross3(normal4a, tangent);
    binormal4a.mul(tangent.getF32ptr()[3]);

    LLVector2 projected_binormal;
    planarProjection(projected_binormal, normal4a, *vf.mCenter, binormal4a);
    projected_binormal -= LLVector2(0.5f, 0.5f); // this normally happens in xform()
    *scale = projected_binormal.length();
    // rotate binormal to match what planarProjection() thinks it is,
    // then find rotation from that:
    projected_binormal.normalize();
    F32 ang = acos(projected_binormal.mV[VY]);
    ang = (projected_binormal.mV[VX] < 0.f) ? -ang : ang;

    //VECTORIZE THIS
    LLVector3 binormal(binormal4a.getF32ptr());
    LLVector3 normal(normal4a.getF32ptr());
    binormal.rotVec(ang, normal);
    LLQuaternion local_rot( binormal % normal, binormal, normal );
    *face_rot = local_rot * vol_mat.quaternion();
    *face_pos = vol_mat.getTranslation();
}

// Returns the necessary texture transform to align this face's TE to align_to's TE
bool LLFace::calcAlignedPlanarTE(const LLFace* align_to,  LLVector2* res_st_offset,
                                 LLVector2* res_st_scale, F32* res_st_rot, LLRender::eTexIndex map) const
{
    if (!align_to)
    {
        return false;
    }
    const LLTextureEntry *orig_tep = align_to->getTextureEntry();
    if (!orig_tep)
    {
        return false;
    }
    const LLTextureEntry* tep = getTextureEntry();
    if (!tep)
    {
        return false;
    }
    if ((orig_tep->getTexGen() != LLTextureEntry::TEX_GEN_PLANAR) ||
        (tep->getTexGen() != LLTextureEntry::TEX_GEN_PLANAR))
    {
        return false;
    }

    F32 map_rot = 0.f, map_scaleS = 0.f, map_scaleT = 0.f, map_offsS = 0.f, map_offsT = 0.f;

    LLMaterial* mat = orig_tep->getMaterialParams();
    if (!mat && map != LLRender::DIFFUSE_MAP)
    {
        LL_WARNS_ONCE("llface") << "Face is set to use specular or normal map but has no material, defaulting to diffuse" << LL_ENDL;
        map = LLRender::DIFFUSE_MAP;
    }

    switch (map)
    {
    case LLRender::DIFFUSE_MAP:
        map_rot = orig_tep->getRotation();
        map_scaleS = orig_tep->mScaleS;
        map_scaleT = orig_tep->mScaleT;
        map_offsS = orig_tep->mOffsetS;
        map_offsT = orig_tep->mOffsetT;
        break;
    case LLRender::NORMAL_MAP:
        if (mat->getNormalID().isNull())
        {
            return false;
        }
        map_rot = mat->getNormalRotation();
        map_scaleS = mat->getNormalRepeatX();
        map_scaleT = mat->getNormalRepeatY();
        map_offsS = mat->getNormalOffsetX();
        map_offsT = mat->getNormalOffsetY();
        break;
    case LLRender::SPECULAR_MAP:
        if (mat->getSpecularID().isNull())
        {
            return false;
        }
        map_rot = mat->getSpecularRotation();
        map_scaleS = mat->getSpecularRepeatX();
        map_scaleT = mat->getSpecularRepeatY();
        map_offsS = mat->getSpecularOffsetX();
        map_offsT = mat->getSpecularOffsetY();
        break;
    default: /*make compiler happy*/
        break;
    }

    LLVector3 orig_pos, this_pos;
    LLQuaternion orig_face_rot, this_face_rot;
    F32 orig_proj_scale, this_proj_scale;
    align_to->getPlanarProjectedParams(&orig_face_rot, &orig_pos, &orig_proj_scale);
    getPlanarProjectedParams(&this_face_rot, &this_pos, &this_proj_scale);

    // The rotation of "this face's" texture:
    LLQuaternion orig_st_rot = LLQuaternion(map_rot, LLVector3::z_axis) * orig_face_rot;
    LLQuaternion this_st_rot = orig_st_rot * ~this_face_rot;
    F32 x_ang, y_ang, z_ang;
    this_st_rot.getEulerAngles(&x_ang, &y_ang, &z_ang);
    *res_st_rot = z_ang;

    // Offset and scale of "this face's" texture:
    LLVector3 centers_dist = (this_pos - orig_pos) * ~orig_st_rot;
    LLVector3 st_scale(map_scaleS, map_scaleT, 1.f);
    st_scale *= orig_proj_scale;
    centers_dist.scaleVec(st_scale);
    LLVector2 orig_st_offset(map_offsS, map_offsT);

    *res_st_offset = orig_st_offset + (LLVector2)centers_dist;
    res_st_offset->mV[VX] -= (S32)res_st_offset->mV[VX];
    res_st_offset->mV[VY] -= (S32)res_st_offset->mV[VY];

    st_scale /= this_proj_scale;
    *res_st_scale = (LLVector2)st_scale;
    return true;
}

F32 dot_product(const LLVector3& a, const LLVector3& b)
{
    return a.mV[VX] * b.mV[VX] + a.mV[VY] * b.mV[VY] + a.mV[VZ] * b.mV[VZ];
}

bool LLFace::calcAlignedPlanarGLTF(
    const LLFace* align_to,
    LLVector2* res_st_offset,
    LLVector2* res_st_scale,
    F32* res_st_rot,
    S32 gltf_info_index) const
{
    if (!align_to)
    {
        return false;
    }

    const LLTextureEntry* orig_tep = align_to->getTextureEntry();
    const LLTextureEntry* tep = getTextureEntry();
    if (!orig_tep || !tep)
    {
        return false;
    }

    // Only support planar mapping for now
    if (orig_tep->getTexGen() != LLTextureEntry::TEX_GEN_PLANAR ||
        tep->getTexGen() != LLTextureEntry::TEX_GEN_PLANAR)
    {
        return false;
    }

    LLGLTFMaterial* orig_mat = orig_tep->getGLTFRenderMaterial();
    LLGLTFMaterial* this_mat = tep->getGLTFRenderMaterial();
    if (!orig_mat || !this_mat)
    {
        return false;
    }

    // Get the original GLTF transform for the specified channel
    const auto& orig_tt = orig_mat->mTextureTransform[gltf_info_index];

    // Calculate aligments
    LLVector3 orig_pos, this_pos;
    LLQuaternion orig_face_rot, this_face_rot;
    F32 orig_proj_scale, this_proj_scale;
    align_to->getPlanarProjectedParams(&orig_face_rot, &orig_pos, &orig_proj_scale);
    getPlanarProjectedParams(&this_face_rot, &this_pos, &this_proj_scale);

    // <RK> Worked out on the material's own values: going through the old texture settings and back is only exact
    // with the material turned by 0, 90, 180 or 270 degrees.
    // The planar coordinates of the two faces relate as a - c = k * turn(theta) * (b - c) + d, with c = (0.5, 0.5)
    // and turn() as in the shader (native/lib/gltf.glsl), which computes offset + turn(rotation) * (scale * uv) with v down.
    LLQuaternion face_to_face = orig_face_rot * ~this_face_rot;
    F32 x_ang, y_ang, theta;
    face_to_face.getEulerAngles(&x_ang, &y_ang, &theta);

    const LLVector3 centers_dist = (this_pos - orig_pos) * ~orig_face_rot;
    const F32 k = orig_proj_scale / this_proj_scale;
    const F32 cos_sq = cosf(theta) * cosf(theta);
    const F32 sin_sq = sinf(theta) * sinf(theta);
    const LLVector2 orig_scale = orig_tt.mScale;

    // exact for faces at right angles to each other on their plane; at other angles with unequal scales no
    // transform without a shear fits, and this is the closest one, matching at the middle of the face
    res_st_scale->set(k * (orig_scale.mV[VX] * cos_sq + orig_scale.mV[VY] * sin_sq),
                      k * (orig_scale.mV[VX] * sin_sq + orig_scale.mV[VY] * cos_sq));
    *res_st_rot = remainderf(orig_tt.mRotation - theta, F_TWO_PI);

    auto turn = [](F32 angle, F32 x, F32 y)
    {
        return LLVector2(cosf(angle) * x + sinf(angle) * y, -sinf(angle) * x + cosf(angle) * y);
    };
    // the first face's texture point under the middle of this face
    const F32 qx = 0.5f + centers_dist.mV[VX] * orig_proj_scale;
    const F32 qy = 0.5f - centers_dist.mV[VY] * orig_proj_scale;
    const LLVector2 there = turn(orig_tt.mRotation, qx * orig_scale.mV[VX], qy * orig_scale.mV[VY]) + orig_tt.mOffset;
    const LLVector2 here = turn(*res_st_rot, 0.5f * res_st_scale->mV[VX], 0.5f * res_st_scale->mV[VY]);
    res_st_offset->set(fmodf(there.mV[VX] - here.mV[VX], 1.f), fmodf(there.mV[VY] - here.mV[VY], 1.f));

    return true;
}

void LLFace::updateRebuildFlags()
{
    if (mDrawablep->isState(LLDrawable::REBUILD_VOLUME))
    { //this rebuild is zero overhead (direct consequence of some change that affects this face)
        row().lastUpdateTime = gFrameTimeSeconds;
    }
    else
    { //this rebuild is overhead (side effect of some change that does not affect this face)
        row().lastMoveTime = gFrameTimeSeconds;
    }
}


bool LLFace::canRenderAsMask()
{
    const LLTextureEntry* te = getTextureEntry();
    if( !te || !getViewerObject() || !getTexture() )
    {
        return false;
    }

    if (te->getGLTFRenderMaterial())
    {
        return false;
    }

    if (LLPipeline::sNoAlpha)
    {
        return true;
    }

    if (isState(LLFace::RIGGED))
    { // never auto alpha-mask rigged faces
        return false;
    }


    LLMaterial* mat = te->getMaterialParams();
    if (mat && mat->getDiffuseAlphaMode() == LLMaterial::DIFFUSE_ALPHA_MODE_BLEND)
    {
        return false;
    }

    if ((te->getColor().mV[3] == 1.0f) &&           // can't treat as mask if we have face alpha
        (te->getGlow() == 0.f) &&                   // glowing masks are hard to implement - don't mask
        !getViewerObject()->isHUDAttachment() &&    // Fix from CoolVL: hud attachments are NOT maskable (else they would get affected by day light)
        getTexture()->getIsAlphaMask())             // texture actually qualifies for masking (lazily recalculated but expensive)
    {
        // Fix from CoolVL: hud attachments are NOT maskable at all - see above
        if (/*getViewerObject()->isHUDAttachment() ||*/ te->getFullbright())
        { //hud attachments and fullbright objects are NOT subject to the deferred rendering pipe
            return LLPipeline::sAutoMaskAlphaNonDeferred;
        }
        else
        {
            return LLPipeline::sAutoMaskAlphaDeferred;
        }
    }

    return false;
}

//helper function for pushing primitives for transform shaders and cleaning up
//uninitialized data on the tail, plus tracking number of expected primitives
void push_for_transform(LLVertexBuffer* buff, U32 source_count, U32 dest_count)
{
    if (source_count > 0 && dest_count >= source_count) //protect against possible U32 wrapping
    {
        //push source primitives
        buff->drawArrays(LLRender::POINTS, 0, source_count);
        U32 tail = dest_count-source_count;
        for (U32 i = 0; i < tail; ++i)
        { //copy last source primitive into each element in tail
            buff->drawArrays(LLRender::POINTS, source_count-1, 1);
        }
        gPipeline.mTransformFeedbackPrimitives += dest_count;
    }
}

// <FS> cheaper fill: the transpose of the inverse of a skin's bind shape matrix (the normal matrix of a rigged face) was worked out for every face; the faces of a batch share a skin, so the last one is kept,
// per thread, with the matrix it came from (compared by value: a changed bind shape matrix gives a new result). RK_VK_CHEAP_FILL=0 turns it off, 2 checks every hit.
static int face_cheap_fill_mode()
{
    static const int mode = getenv("RK_VK_CHEAP_FILL") ? atoi(getenv("RK_VK_CHEAP_FILL")) : 1;
    return mode;
}

static void bind_shape_normal_matrix(const LLMatrix4a& bind, LLMatrix4a& out)
{
    static thread_local bool have = false;
    static thread_local LLMatrix4a last_src, last_out;
    const F32* src = bind.getF32ptr();
    const int mode = face_cheap_fill_mode();
    if (mode != 0 && have && memcmp(last_src.getF32ptr(), src, 16 * sizeof(F32)) == 0)
    {
        out = last_out;
        if (mode == 2)
        {
            glm::mat4 m = glm::make_mat4((F32*)src);
            m = glm::transpose(glm::inverse(m));
            LLMatrix4a check;
            check.loadu(glm::value_ptr(m));
            if (memcmp(check.getF32ptr(), out.getF32ptr(), 16 * sizeof(F32)) != 0)
            {
                LL_WARNS_ONCE("CheapFill") << "a cached bind shape normal matrix differs from the computed one" << LL_ENDL;
            }
        }
        return;
    }
    glm::mat4 m = glm::make_mat4((F32*)src);
    m = glm::transpose(glm::inverse(m));
    out.loadu(glm::value_ptr(m));
    last_src = bind;
    last_out = out;
    have = true;
}

// <FS> RK_VK_GEOMCHECK (default on while the "bad range in a structure to build" warnings of the ray scene are open, 0 = off): a face's geometry is checked as it is written, and the owner is named once per object and
// kind of defect: positions of the volume face that are not finite or beyond 1e5 (the volume's own data), positions written to the buffer that are (the transform), indices of the volume face past its vertex count, indices
// whose buffer position (the face's offset) leaves the face's slots or wraps the 16 bits. The ray scene builder skips such a range (it names the buffers only).
static bool geom_check_on()
{
    static const bool on = getenv("RK_VK_GEOMCHECK") && atoi(getenv("RK_VK_GEOMCHECK")) != 0;      // (loops over every vertex and index of every face filled: off since the release sweep of 2026-12-05)
    return on;
}

static void geom_check_report(const LLFace* face, const char* what, S32 face_index, const std::string& detail)
{
    static std::mutex lock;
    static std::set<std::string> seen;
    static U32 total = 0;
    LLViewerObject* obj = face->getViewerObject();
    std::string key = std::string(what) + (obj ? obj->getID().asString() : std::string("(no object)"));
    std::lock_guard<std::mutex> guard(lock);
    ++total;
    if (seen.size() >= 80 || !seen.insert(key).second)
    {
        return;
    }
    std::string who = "(no object)";
    if (obj)
    {
        const LLVector3& s = obj->getScale();
        who = llformat("object %s pcode %u scale (%g, %g, %g)%s%s%s", obj->getID().asString().c_str(), (U32)obj->getPCode(), s.mV[0], s.mV[1], s.mV[2],
                       obj->isAttachment() ? ", attachment" : "", obj->isMesh() ? ", mesh" : "", obj->isSculpted() ? ", sculpted" : "");
        if (obj->getPCode() == LL_PCODE_VOLUME)
        {
            LLVOVolume* vol = static_cast<LLVOVolume*>(obj);
            who += llformat(", lod %d%s", (S32)vol->getLOD(), vol->isRiggedMesh() ? ", rigged" : "");
            if (vol->getVolume())
            {
                const LLVolumeParams& vp = vol->getVolume()->getParams();
                who += llformat(", profile curve %u hollow %g, path curve %u", (U32)vp.getProfileParams().getCurveType(), vp.getProfileParams().getHollow(), (U32)vp.getPathParams().getCurveType());
            }
        }
    }
    // <FS> what the rebuild flags of the drawable were and where this ran (a face that kept the size of an older LOD: was REBUILD_VOLUME lost?)
    std::string where = llformat(", drawable state 0x%08x (rebuild volume %d, position %d, in rebuild queue %d, dead %d), %s thread", face->getDrawable() ? face->getDrawable()->getState() : 0u,
                                 face->getDrawable() ? (int)face->getDrawable()->isState(LLDrawable::REBUILD_VOLUME) : -1, face->getDrawable() ? (int)face->getDrawable()->isState(LLDrawable::REBUILD_POSITION) : -1,
                                 face->getDrawable() ? (int)face->getDrawable()->isState(LLDrawable::IN_REBUILD_Q) : -1, face->getDrawable() ? (int)face->getDrawable()->isDead() : -1, on_main_thread() ? "main" : "worker");
    LL_WARNS("GeomCheck") << what << ": face " << face_index << " of " << who << where << ": " << detail << " (" << total << " reports so far, " << seen.size() << " distinct)" << LL_ENDL;
}

static bool geom_coord_bad(F32 c)
{
    return !(c > -1e5f && c < 1e5f);
}

static void geom_check_positions(const LLFace* face, const LLVolumeFace& vf, S32 face_index, S32 num_vertices, const F32* out, S32 slots)
{
    S32 src_bad = 0, src_first = -1, out_bad = 0, out_first = -1;
    for (S32 i = 0; i < num_vertices; ++i)
    {
        const F32* p = vf.mPositions[i].getF32ptr();
        if (geom_coord_bad(p[0]) || geom_coord_bad(p[1]) || geom_coord_bad(p[2]))
        {
            if (!src_bad) { src_first = i; }
            ++src_bad;
        }
    }
    for (S32 i = 0; i < slots; ++i)
    {
        if (geom_coord_bad(out[4 * i]) || geom_coord_bad(out[4 * i + 1]) || geom_coord_bad(out[4 * i + 2]))
        {
            if (!out_bad) { out_first = i; }
            ++out_bad;
        }
    }
    if (src_bad || out_bad)
    {
        geom_check_report(face, src_bad ? "volume face positions are bad" : "written positions are bad (the volume face's are fine: the transform)", face_index,
                          llformat("%d of %d volume face vertices bad (first %d), %d of %d written slots bad (first %d), %d vertices in the face", src_bad, num_vertices, src_first, out_bad, slots, out_first, (S32)vf.mNumVertices));
    }
}

static void geom_check_indices(const LLFace* face, const LLVolumeFace& vf, S32 face_index, S32 num_vertices, S32 num_indices, U16 index_offset, S32 slots)
{
    S32 past_face = 0, outside = 0, wrapped = 0, first = -1;
    for (S32 i = 0; i < num_indices; ++i)
    {
        const U32 v = vf.mIndices[i];
        const U32 at = v + (U32)index_offset;
        if (v >= (U32)vf.mNumVertices) { if (!past_face) { first = i; } ++past_face; }
        if (at > 0xFFFFu) { ++wrapped; }
        else if (at < (U32)index_offset || at >= (U32)index_offset + (U32)slots) { ++outside; }
    }
    if (past_face || outside || wrapped)
    {
        geom_check_report(face, "indices are bad", face_index,
                          llformat("%d of %d indices past the volume face's %d vertices (first at %d), %d outside the face's %d slots at offset %u, %d wrap 16 bits", past_face, num_indices, (S32)vf.mNumVertices, first, outside, slots, (U32)index_offset, wrapped));
    }
}

bool LLFace::getGeometryVolume(const LLVolume& volume,
                                S32 face_index,
                                const LLMatrix4& mat_vert_in,
                                const LLMatrix3& mat_norm_in,
                                U16 index_offset,
                                bool force_rebuild,
                                bool no_debug_assert,
                                bool rebuild_for_gltf)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;
    if (mRigStore)
    {
        rk_rigstore_note_blocked();     // <FS> D4 1b-3: a shared buffer is never written in place
        return true;
    }
    if (!sStampedByCaller) stampTextures();        // <FS> a rebuild of the face's vertices and texture coordinates is how a change of the texture entry (scale, offset, colour) reaches the face: the texture priority cache starts over
    llassert(verify());

    if (face_index < 0 || face_index >= volume.getNumVolumeFaces())
    {
        if (gDebugRender)
        {
            LL_WARNS() << "Face index is out of bounds!" << LL_ENDL;
            LL_WARNS() << "Attempt get volume face out of range!"
                " Total Faces: " << volume.getNumVolumeFaces() <<
                " Attempt get access to: " << face_index << LL_ENDL;
            llassert(no_debug_assert);
        }
        return false;
    }

    bool rigged = isState(RIGGED);

    const LLVolumeFace &vf = volume.getVolumeFace(face_index);
    S32 num_vertices = (S32)vf.mNumVertices;
    S32 num_indices = (S32) vf.mNumIndices;

    if (gPipeline.hasRenderDebugMask(LLPipeline::RENDER_DEBUG_OCTREE))
    {
        updateRebuildFlags();
    }


    // <FS:ND> The volume face vf can have more indices/vertices than this face. All striders below are aquired with a size of this face, but then written with num_verices/num_indices values,
    // thus overflowing the buffer when vf holds more data.
    // We can either clamp num_* down like here, or aquire all striders not using the face size, but the size if vf (that is swapping out row().geomCount with num_vertices and mIndicesCout with num_indices
    // in all calls to nVertbuffer->get*Strider(...). Final solution is to just return false and be done with it.
    //
    // The correct poison of choice is debatable, either copying not all data of vf (clamping) or writing more data than this face claims to have (aquiring bigger striders). Returning will not display this face at all.
    //
    // clamping it is for now.

    num_vertices = llclamp( num_vertices, (S32)0, (S32)row().geomCount );
    num_indices = llclamp( num_indices, (S32)0, (S32)row().indicesCount );
    // </FS:ND>

    if (mVertexBuffer.notNull())
    {
        if (num_indices + row().indicesIndex > mVertexBuffer->getNumIndices())
        {
            if (gDebugRender)
            {
                LL_WARNS() << "Index buffer overflow!" << LL_ENDL;
                LL_WARNS() << "Indices Count: " << row().indicesCount
                        << " VF Num Indices: " << num_indices
                        << " Indices Index: " << row().indicesIndex
                        << " VB Num Indices: " << mVertexBuffer->getNumIndices() << LL_ENDL;
                LL_WARNS()  << " Face Index: " << face_index
                        << " Pool Type: " << mPoolType << LL_ENDL;
                llassert(no_debug_assert);
            }
            return false;
        }

        if (num_vertices + (U32)row().geomIndex > mVertexBuffer->getNumVerts())
        {
            if (gDebugRender)
            {
                LL_WARNS() << "Vertex buffer overflow!" << LL_ENDL;
                llassert(no_debug_assert);
            }
            return false;
        }
    }

    const LLTextureEntry* tep = mVObjp->getTE(face_index);
    llassert(tep);
    if (!tep)
        return false;

    LLGLTFMaterial* gltf_mat = tep->getGLTFRenderMaterial();
    // To display selection markers (white squares with the rounded cross at the center)
    // on faces with GLTF textures we use a special vertex buffer with other transforms
    if (gltf_mat && !rebuild_for_gltf && tep->isSelected() && mVertexBuffer.notNull())
    {
        // Create a temporary vertex buffer to provide transforms for GLTF textures
        if (mVertexBufferGLTF.isNull())
        {
            mVertexBufferGLTF = new LLVertexBuffer(mVertexBuffer->getTypeMask());
        }

        // Clone the existing vertex buffer into the temporary   one
        // TODO: factor out the need for mVertexBufferGLTF and make selection highlight shader work with the existing vertex buffer
        mVertexBuffer->clone(*mVertexBufferGLTF);

        // Recursive call the same function with the argument rebuild_for_gltf set to true
        // This call will make geometry in mVertexBuffer but in fact for mVertexBufferGLTF
        mVertexBufferGLTF.swap(mVertexBufferGLTF, mVertexBuffer);
        getGeometryVolume(volume, face_index, mat_vert_in, mat_norm_in, index_offset, force_rebuild, no_debug_assert, true);
        mVertexBufferGLTF.swap(mVertexBufferGLTF, mVertexBuffer);
        mVertexBufferGLTF->unmapBuffer();
    }
    else if (!tep->isSelected() && mVertexBufferGLTF.notNull())
    {
        // Free the temporary vertex buffer when it is not needed anymore
        mVertexBufferGLTF = nullptr;
    }

    LLGLTFMaterial::TextureInfo gltf_info_index = (LLGLTFMaterial::TextureInfo)0;
    if (gltf_mat && rebuild_for_gltf)
    {
        switch (LLPipeline::sRenderHighlightTextureChannel)
        {
        case LLRender::BASECOLOR_MAP:
            gltf_info_index = LLGLTFMaterial::GLTF_TEXTURE_INFO_BASE_COLOR;
            break;
        case LLRender::METALLIC_ROUGHNESS_MAP:
            gltf_info_index = LLGLTFMaterial::GLTF_TEXTURE_INFO_METALLIC_ROUGHNESS;
            break;
        case LLRender::GLTF_NORMAL_MAP:
            gltf_info_index = LLGLTFMaterial::GLTF_TEXTURE_INFO_NORMAL;
            break;
        case LLRender::EMISSIVE_MAP:
            gltf_info_index = LLGLTFMaterial::GLTF_TEXTURE_INFO_EMISSIVE;
            break;
        default:; // just to make clang happy
        }
    }

    LLStrider<LLVector3> vert;
    LLStrider<LLVector2> tex_coords0;
    LLStrider<LLVector2> tex_coords1;
    LLStrider<LLVector2> tex_coords2;
    LLStrider<LLVector3> norm;
    LLStrider<LLColor4U> colors;
    LLStrider<LLVector3> tangent;
    LLStrider<U16> indicesp;
    // <FS:Ansariel> Vectorized Weight4Strider and ClothWeightStrider by Drake Arconis
    //LLStrider<LLVector4> wght;
    LLStrider<LLVector4a> wght;

    bool full_rebuild = force_rebuild || mDrawablep->isState(LLDrawable::REBUILD_VOLUME);

    bool global_volume = mDrawablep->getVOVolume()->isVolumeGlobal();
    LLVector3 scale;
    if (global_volume)
    {
        scale.setVec(1, 1, 1);
    }
    else
    {
        scale = mVObjp->getScale();
    }

    bool rebuild_pos = full_rebuild || mDrawablep->isState(LLDrawable::REBUILD_POSITION);
    bool rebuild_color = full_rebuild || mDrawablep->isState(LLDrawable::REBUILD_COLOR);
    bool rebuild_emissive = rebuild_color && mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_EMISSIVE);
    bool rebuild_tcoord = full_rebuild || mDrawablep->isState(LLDrawable::REBUILD_TCOORD);
    bool rebuild_normal = rebuild_pos && mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_NORMAL);
    bool rebuild_tangent = rebuild_pos && mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_TANGENT);
    bool rebuild_weights = rebuild_pos && mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_WEIGHT4);

    const U8 bump_code = tep ? tep->getBumpmap() : 0;

    bool is_static = mDrawablep->isStatic();
    bool is_global = is_static;

    LLVector3 center_sum(0.f, 0.f, 0.f);

    if (is_global)
    {
        setState(GLOBAL);
    }
    else
    {
        clearState(GLOBAL);
    }

    LLColor4U color{};
    if (tep)
    {
        color = tep->getColor();

        if (tep->getGLTFRenderMaterial())
        {
            color = tep->getGLTFRenderMaterial()->mBaseColor;
        }
    }

    if (rebuild_color)
    { //decide if shiny goes in alpha channel of color
        if (tep &&
            !isInAlphaPool() && tep->getGLTFRenderMaterial() == nullptr)  // <--- alpha channel MUST contain transparency, not shiny
    {
            LLMaterial* mat = tep->getMaterialParams().get();

            bool shiny_in_alpha = false;

            //store shiny in alpha if we don't have a specular map
            if  (!mat || mat->getSpecularID().isNull())
            {
                shiny_in_alpha = true;
            }

            if (shiny_in_alpha)
            {
                static const F32 SHININESS_TO_ALPHA[4] =
                {
                    0.0000f,
                    0.25f,
                    0.5f,
                    0.75f
                };

                llassert(tep->getShiny() <= 3);
                color.mV[3] = U8 (SHININESS_TO_ALPHA[tep->getShiny()] * 255);
            }
        }
    }

    // INDICES
    if (full_rebuild)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - indices");
        mVertexBuffer->getIndexStrider(indicesp, row().indicesIndex, row().indicesCount);

        // <FS> the face no longer fits its slots (a level of detail or a size changed under it): the counts were clamped above, but its indices would still name vertices past the slots (the next face's, or past the
        // buffer, where the card reads whatever is there). Empty triangles until the next rebuild (release sweep 2026-12-05, 2.2)
        const bool fits = (S32)vf.mNumVertices <= (S32)row().geomCount && (S32)vf.mNumIndices <= (S32)row().indicesCount;
        if (!fits)
        {
            U16* all = indicesp.get();
            for (S32 i = 0; i < (S32)row().indicesCount; ++i)
            {
                all[i] = (U16)index_offset;
            }
        }

        volatile __m128i* dst = (__m128i*) indicesp.get();
        __m128i* src = (__m128i*) vf.mIndices;
        __m128i offset = _mm_set1_epi16(index_offset);

        S32 end = fits ? num_indices/8 : 0;

        for (S32 i = 0; i < end; i++)
        {
            __m128i res = _mm_add_epi16(src[i], offset);
            _mm_storeu_si128((__m128i*) dst++, res);
        }

        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - indices tail");
            U16* idx = (U16*) dst;

            for (S32 i = end*8; fits && i < num_indices; ++i)
            {
                *idx++ = vf.mIndices[i]+index_offset;
            }
        }
        if (fits && geom_check_on())
        {
            geom_check_indices(this, vf, face_index, num_vertices, num_indices, index_offset, (S32)row().geomCount);
        }
    }


    // <FS:ND> Protection against faces w/o te set.
    // LLMaterial* mat = tep->getMaterialParams().get();
    LLMaterial* mat = tep ? tep->getMaterialParams().get() : 0;
    // </FS:ND>

    F32 r = 0, os = 0, ot = 0, ms = 0, mt = 0, cos_ang = 0, sin_ang = 0;

    constexpr S32 XFORM_NONE = 0;
    constexpr S32 XFORM_BLINNPHONG_COLOR = 1;
    constexpr S32 XFORM_BLINNPHONG_NORMAL = 1 << 1;
    constexpr S32 XFORM_BLINNPHONG_SPECULAR = 1 << 2;

    S32 xforms = XFORM_NONE;
    // For GLTF, transforms will be applied later
    if (rebuild_tcoord && tep && (!gltf_mat || rebuild_for_gltf))
    {
        if (gltf_mat && rebuild_for_gltf)
        {
            // Apply special transformations for mVertexBufferGLTF
            // They are used only to display a face selection marker
            // (white square with a rounded cross at the center)
            const auto& tt = gltf_mat->mTextureTransform[gltf_info_index];
            LLGLTFMaterial::convertPBRTransformToTexture(
                tt.mScale,
                tt.mOffset,
                tt.mRotation,
                ms, mt, os, ot, r);
        }
        else
        {
            r = tep->getRotation();
            tep->getOffset(&os, &ot);
            tep->getScale(&ms, &mt);
        }

        cos_ang = cos(r);
        sin_ang = sin(r);

        if (cos_ang != 1.f ||
            sin_ang != 0.f ||
            os != 0.f ||
            ot != 0.f ||
            ms != 1.f ||
            mt != 1.f)
        {
            xforms |= XFORM_BLINNPHONG_COLOR;
        }
        if (mat)
        {
            F32 r_norm = 0, os_norm = 0, ot_norm = 0, ms_norm = 0, mt_norm = 0, cos_ang_norm = 0, sin_ang_norm = 0;
            mat->getNormalOffset(os_norm, ot_norm);
            mat->getNormalRepeat(ms_norm, mt_norm);
            r_norm = mat->getNormalRotation();
            cos_ang_norm = cos(r_norm);
            sin_ang_norm = sin(r_norm);
            if (cos_ang_norm != 1.f ||
                sin_ang_norm != 0.f ||
                os_norm != 0.f ||
                ot_norm != 0.f ||
                ms_norm != 1.f ||
                mt_norm != 1.f)
            {
                xforms |= XFORM_BLINNPHONG_NORMAL;
            }
        }
        if (mat)
        {
            F32 r_spec = 0, os_spec = 0, ot_spec = 0, ms_spec = 0, mt_spec = 0, cos_ang_spec = 0, sin_ang_spec = 0;
            mat->getSpecularOffset(os_spec, ot_spec);
            mat->getSpecularRepeat(ms_spec, mt_spec);
            r_spec = mat->getSpecularRotation();
            cos_ang_spec = cos(r_spec);
            sin_ang_spec = sin(r_spec);
            if (cos_ang_spec != 1.f ||
                sin_ang_spec != 0.f ||
                os_spec != 0.f ||
                ot_spec != 0.f ||
                ms_spec != 1.f ||
                mt_spec != 1.f)
            {
                xforms |= XFORM_BLINNPHONG_SPECULAR;
            }
        }
    }

    const LLMeshSkinInfo* skin = nullptr;
    LLMatrix4a mat_vert;
    LLMatrix4a mat_normal;

    // prepare mat_vert
    if (rebuild_pos)
    {
        if (rigged)
        { //override with bind shape matrix if rigged
            skin = mSkinInfo;
            mat_vert = skin->mBindShapeMatrix;
        }
        else
        {
            mat_vert.loadu(mat_vert_in);
        }
    }

    if (rebuild_normal || rebuild_tangent)
    { //override mat_normal with inverse of skin->mBindShapeMatrix
        LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - norm mat override");
        if (rigged)
        {
            if (skin == nullptr)
            {
                skin = mSkinInfo;
            }

            bind_shape_normal_matrix(skin->mBindShapeMatrix, mat_normal);       // <FS> (kept for the faces of a batch that share the skin)
        }
        else
        {
            mat_normal.loadu(mat_norm_in);
        }
    }

    {
        //if it's not fullbright and has no normals, bake sunlight based on face normal
        //bool bake_sunlight = !getTextureEntry()->getFullbright() &&
        //  !mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_NORMAL);

        if (rebuild_tcoord)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - tcoord");

            //bump setup
            LLVector4a binormal_dir( -sin_ang, cos_ang, 0.f );
            LLVector4a bump_s_primary_light_ray(0.f, 0.f, 0.f);
            LLVector4a bump_t_primary_light_ray(0.f, 0.f, 0.f);

            LLQuaternion bump_quat;
            if (mDrawablep->isActive())
            {
                bump_quat = LLQuaternion(mDrawablep->getRenderMatrix());
            }

            if (bump_code)
            {
                mVObjp->getVolume()->genTangents(face_index);
                F32 offset_multiple;
                switch( bump_code )
                {
                    case BE_NO_BUMP:
                    offset_multiple = 0.f;
                    break;
                    case BE_BRIGHTNESS:
                    case BE_DARKNESS:
                    if( mTexture[LLRender::DIFFUSE_MAP].notNull() && mTexture[LLRender::DIFFUSE_MAP]->hasImageTexture())
                    {
                        // Offset by approximately one texel
                        S32 cur_discard = mTexture[LLRender::DIFFUSE_MAP]->getDiscardLevel();
                        S32 max_size = llmax( mTexture[LLRender::DIFFUSE_MAP]->getWidth(), mTexture[LLRender::DIFFUSE_MAP]->getHeight() );
                        max_size <<= cur_discard;
                        const F32 ARTIFICIAL_OFFSET = 2.f;
                        offset_multiple = ARTIFICIAL_OFFSET / (F32)max_size;
                    }
                    else
                    {
                        offset_multiple = 1.f/256;
                    }
                    break;

                    default:  // Standard bumpmap textures.  Assumed to be 256x256
                    offset_multiple = 1.f / 256;
                    break;
                }

                F32 s_scale = tep->getScaleS();
                F32 t_scale = tep->getScaleT();

                // Use the nudged south when coming from above sun angle, such
                // that emboss mapping always shows up on the upward faces of cubes when
                // it's noon (since a lot of builders build with the sun forced to noon).
                LLVector3   sun_ray  = gSky.mVOSkyp->mBumpSunDir;
                LLVector3   moon_ray = gSky.mVOSkyp->getMoon().getDirection();
                LLVector3& primary_light_ray = (sun_ray.mV[VZ] > 0) ? sun_ray : moon_ray;

                bump_s_primary_light_ray.load3((offset_multiple * s_scale * primary_light_ray).mV);
                bump_t_primary_light_ray.load3((offset_multiple * t_scale * primary_light_ray).mV);
            }

            const LLTextureEntry* tep = getTextureEntry();
            U8 texgen = tep ? tep->getTexGen() : LLTextureEntry::TEX_GEN_DEFAULT;
            if (rebuild_tcoord && texgen != LLTextureEntry::TEX_GEN_DEFAULT)
            { //planar texgen needs binormals
                mVObjp->getVolume()->genTangents(face_index);
            }

            U8 tex_mode = 0;

            bool tex_anim = false;

            LLVOVolume* vobj = (LLVOVolume*)mVObjp.get();
            tex_mode = vobj->mTexAnimMode;

            if (vobj->mTextureAnimp)
            { //texture animation is in play, override specular and normal map tex coords with diffuse texcoords
                tex_anim = true;
            }

            if (isState(TEXTURE_ANIM))
            {
                if (!tex_mode)
                {
                    clearState(TEXTURE_ANIM);
                }
                else
                {
                    os = ot = 0.f;
                    r = 0.f;
                    cos_ang = 1.f;
                    sin_ang = 0.f;
                    ms = mt = 1.f;

                    xforms = XFORM_NONE;
                }

                if (getVirtualSize() >= MIN_TEX_ANIM_SIZE) // || isState(LLFace::RIGGED))
                { //don't override texture transform during tc bake
                    tex_mode = 0;
                }
            }

            LLVector4a scalea;
            scalea.load3(scale.mV);

            bool do_bump = bump_code && mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_TEXCOORD1);

            if ((mat || gltf_mat) && !do_bump)
            {
                do_bump  = mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_TEXCOORD1)
                         || mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_TEXCOORD2);
            }

            // For GLTF materials: Transforms will be applied later
            bool do_tex_mat = tex_mode && mTextureMatrix && !gltf_mat;
            LLMatrix4 tex_mat_scratch;       // <FS> (a texture animation's slot may hold parameters: the matrix baked into coordinates is the one they give now)
            const LLMatrix4* bake_matrix = mTextureMatrix ? &bake_tex_matrix(mTextureMatrix, tex_mat_scratch) : nullptr;

            if (!do_bump)
            { //not bump mapped, might be able to do a cheap update
                mVertexBuffer->getTexCoord0Strider(tex_coords0, row().geomIndex, row().geomCount);

                if (texgen != LLTextureEntry::TEX_GEN_PLANAR)
                {
                    LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - texgen");
                    if (!do_tex_mat)
                    {
                        if (xforms == XFORM_NONE)
                        {
                            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("ggv - texgen 1");

                            // <FS:ND> Don't round up, or there's high risk to write past buffer

                            // S32 tc_size = (num_vertices*2*sizeof(F32)+0xF) & ~0xF;
                            S32 tc_size = (num_vertices*2*sizeof(F32));

                            // </FS:ND>

                            LLVector4a::memcpyNonAliased16((F32*) tex_coords0.get(), (F32*) vf.mTexCoords, tc_size);
                        }
                        else
                        {
                            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("ggv - texgen 2");
                            F32* dst = (F32*) tex_coords0.get();
                            LLVector4a* src = (LLVector4a*) vf.mTexCoords;

                            LLVector4a trans;
                            trans.splat(-0.5f);

                            LLVector4a rot0;
                            rot0.set(cos_ang, -sin_ang, cos_ang, -sin_ang);

                            LLVector4a rot1;
                            rot1.set(sin_ang, cos_ang, sin_ang, cos_ang);

                            LLVector4a scale;
                            scale.set(ms, mt, ms, mt);

                            LLVector4a offset;
                            offset.set(os+0.5f, ot+0.5f, os+0.5f, ot+0.5f);

                            LLVector4Logical mask;
                            mask.clear();
                            mask.setElement<2>();
                            mask.setElement<3>();

                            S32 count = num_vertices/2 + num_vertices%2;

                            for (S32 i = 0; i < count; i++)
                            {
                                LLVector4a res = *src++;
                                xform4a(res, trans, mask, rot0, rot1, offset, scale);
                                res.store4a(dst);
                                dst += 4;
                            }
                        }
                    }
                    else
                    { //do tex mat, no texgen, no bump
                        for (S32 i = 0; i < num_vertices; i++)
                        {
                            LLVector2 tc(vf.mTexCoords[i]);

                            LLVector3 tmp(tc.mV[0], tc.mV[1], 0.f);
                            tmp = tmp * *bake_matrix;
                            tc.mV[0] = tmp.mV[0];
                            tc.mV[1] = tmp.mV[1];
                            *tex_coords0++ = tc;
                        }
                    }
                }
                else
                { //no bump, tex gen planar
                    LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - texgen planar");
                    if (do_tex_mat)
                    {
                        for (S32 i = 0; i < num_vertices; i++)
                        {
                            LLVector2 tc(vf.mTexCoords[i]);
                            LLVector4a& norm = vf.mNormals[i];
                            LLVector4a& center = *(vf.mCenter);
                            LLVector4a vec = vf.mPositions[i];
                            vec.mul(scalea);
                            planarProjection(tc, norm, center, vec);

                            LLVector3 tmp(tc.mV[0], tc.mV[1], 0.f);
                            tmp = tmp * *bake_matrix;
                            tc.mV[0] = tmp.mV[0];
                            tc.mV[1] = tmp.mV[1];

                            *tex_coords0++ = tc;
                        }
                    }
                    else if (xforms != XFORM_NONE)
                    {
                        for (S32 i = 0; i < num_vertices; i++)
                        {
                            LLVector2 tc(vf.mTexCoords[i]);
                            LLVector4a& norm = vf.mNormals[i];
                            LLVector4a& center = *(vf.mCenter);
                            LLVector4a vec = vf.mPositions[i];
                            vec.mul(scalea);
                            planarProjection(tc, norm, center, vec);

                            xform(tc, cos_ang, sin_ang, os, ot, ms, mt);

                            *tex_coords0++ = tc;
                        }
                    }
                    else
                    {
                        for (S32 i = 0; i < num_vertices; i++)
                        {
                            LLVector2 tc(vf.mTexCoords[i]);
                            LLVector4a& norm = vf.mNormals[i];
                            LLVector4a& center = *(vf.mCenter);
                            LLVector4a vec = vf.mPositions[i];
                            vec.mul(scalea);
                            planarProjection(tc, norm, center, vec);

                            *tex_coords0++ = tc;
                        }
                    }
                }
            }
            else
            { //bump mapped or has material, just do the whole expensive loop
                LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - texgen default");

                LLStrider<LLVector2> bump_tc;

                if (mat && !mat->getNormalID().isNull())
                { //writing out normal and specular texture coordinates, not bump offsets
                    do_bump = false;
                }

                LLStrider<LLVector2> dst;

                for (U32 ch = 0; ch < 3; ++ch)
                {
                    S32 xform_channel = XFORM_NONE;
                    switch (ch)
                    {
                        case 0:
                            xform_channel = XFORM_BLINNPHONG_COLOR;
                            mVertexBuffer->getTexCoord0Strider(dst, row().geomIndex, row().geomCount);
                            break;
                        case 1:
                            xform_channel = XFORM_BLINNPHONG_NORMAL;
                            if (mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_TEXCOORD1))
                            {
                                mVertexBuffer->getTexCoord1Strider(dst, row().geomIndex, row().geomCount);
                                if (mat && !tex_anim)
                                {
                                    r  = mat->getNormalRotation();
                                    mat->getNormalOffset(os, ot);
                                    mat->getNormalRepeat(ms, mt);

                                    cos_ang = cos(r);
                                    sin_ang = sin(r);

                                }
                            }
                            else
                            {
                                continue;
                            }
                            break;
                        case 2:
                            xform_channel = XFORM_BLINNPHONG_SPECULAR;
                            if (mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_TEXCOORD2))
                            {
                                mVertexBuffer->getTexCoord2Strider(dst, row().geomIndex, row().geomCount);
                                if (mat && !tex_anim)
                                {
                                    r  = mat->getSpecularRotation();
                                    mat->getSpecularOffset(os, ot);
                                    mat->getSpecularRepeat(ms, mt);

                                    cos_ang = cos(r);
                                    sin_ang = sin(r);
                                }
                            }
                            else
                            {
                                continue;
                            }
                            break;
                    }
                    const bool do_xform = (xforms & xform_channel) != XFORM_NONE;

                    // hold onto strider to front of TC array for use later
                    bump_tc = dst;

                    if (face_cheap_fill_mode() != 0 && texgen != LLTextureEntry::TEX_GEN_PLANAR && !(tex_mode && mTextureMatrix) && !do_xform)
                    {
                        // <FS> cheaper fill: not planar, no texture matrix, no transform on this channel: the loop below would copy the coordinates one by one
                        if (num_vertices > 0)
                        {
                            memcpy((void*)dst.get(), (const void*)vf.mTexCoords, num_vertices * sizeof(LLVector2));
                        }
                    }
                    else
                    {
                        // NOTE: split TEX_GEN_PLANAR implementation to reduce branchiness of inner loop
                        // These are per-vertex operations and every little bit counts
                        if (texgen == LLTextureEntry::TEX_GEN_PLANAR)
                        {
                            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("tgd - planar");
                            for (S32 i = 0; i < num_vertices; i++)
                            {
                                LLVector2 tc(vf.mTexCoords[i]);
                                LLVector4a& norm = vf.mNormals[i];
                                LLVector4a& center = *(vf.mCenter);
                                LLVector4a vec = vf.mPositions[i];

                                vec.mul(scalea);

                                planarProjection(tc, norm, center, vec);

                                if (tex_mode && mTextureMatrix)
                                {
                                    LLVector3 tmp(tc.mV[0], tc.mV[1], 0.f);
                                    tmp = tmp * *bake_matrix;
                                    tc.mV[0] = tmp.mV[0];
                                    tc.mV[1] = tmp.mV[1];
                                }
                                else if (do_xform)
                                {
                                    xform(tc, cos_ang, sin_ang, os, ot, ms, mt);
                                }

                                *dst++ = tc;
                            }
                        }
                        else
                        {
                            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("tgd - transform");

                            for (S32 i = 0; i < num_vertices; i++)
                            {
                                LLVector2 tc(vf.mTexCoords[i]);

                                if (tex_mode && mTextureMatrix)
                                {
                                    LLVector3 tmp(tc.mV[0], tc.mV[1], 0.f);
                                    tmp = tmp * *bake_matrix;
                                    tc.mV[0] = tmp.mV[0];
                                    tc.mV[1] = tmp.mV[1];
                                }
                                else if (do_xform)
                                {
                                    xform(tc, cos_ang, sin_ang, os, ot, ms, mt);
                                }

                                *dst++ = tc;
                            }
                        }
                    }
                }

                if ((!mat && !gltf_mat) && do_bump)
                {
                    LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("tgd - do bump");
                    mVertexBuffer->getTexCoord1Strider(tex_coords1, row().geomIndex, row().geomCount);

                    mVObjp->getVolume()->genTangents(face_index);

                    for (S32 i = 0; i < num_vertices; i++)
                    {
                        LLVector4a tangent = vf.mTangents[i];

                        LLVector4a binorm;
                        binorm.setCross3(vf.mNormals[i], tangent);
                        binorm.mul(tangent.getF32ptr()[3]);

                        LLMatrix4a tangent_to_object;
                        tangent_to_object.setRows(tangent, binorm, vf.mNormals[i]);
                        LLVector4a t;
                        tangent_to_object.rotate(binormal_dir, t);
                        LLVector4a binormal;
// <FS:Zi> GCC12 warning: maybe-uninitialized - probably bogus
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
// </FS:Zi>
                        mat_normal.rotate(t, binormal);
// <FS:Zi> GCC12 warning: maybe-uninitialized - probably bogus
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic pop
#endif
// </FS:Zi>
                        //VECTORIZE THIS
                        if (mDrawablep->isActive())
                        {
                            LLVector3 t;
                            t.set(binormal.getF32ptr());
                            t *= bump_quat;
                            binormal.load3(t.mV);
                        }

                        binormal.normalize3fast();

                        LLVector2 tc = bump_tc[i];
                        tc += LLVector2( bump_s_primary_light_ray.dot3(tangent).getF32(), bump_t_primary_light_ray.dot3(binormal).getF32() );

                        *tex_coords1++ = tc;
                    }
                }
            }
        }

        if (rebuild_pos)
        {
            LLVector4a* src = vf.mPositions;

            //_mm_prefetch((char*)src, _MM_HINT_T0);

            LLVector4a* end = src+num_vertices;
            //LLVector4a* end_64 = end-4;

            llassert(num_vertices > 0);

            mVertexBuffer->getVertexStrider(vert, row().geomIndex, row().geomCount);


            F32* dst = (F32*) vert.get();
            F32* end_f32 = dst+row().geomCount*4;

            //_mm_prefetch((char*)dst, _MM_HINT_NTA);
            //_mm_prefetch((char*)src, _MM_HINT_NTA);

            //_mm_prefetch((char*)dst, _MM_HINT_NTA);


            LLVector4a res0; //,res1,res2,res3;
            res0.clear();       // <FS> the padding loop below stores it for the slots after the last vertex, and for all of them when the face has no vertices: it was read uninitialized

            LLVector4a texIdx;

            S32 index = row().textureIndex < FACE_DO_NOT_BATCH_TEXTURES ? row().textureIndex : 0;

            F32 val = 0.f;
            S32* vp = (S32*) &val;
            *vp = index;

            llassert(index < RKShaderProgram::sIndexedTextureChannels);

            LLVector4Logical mask;
            mask.clear();
            mask.setElement<3>();

            texIdx.set(0,0,0,val);

            LLVector4a tmp;


            while (src < end)
            {
                mat_vert.affineTransform(*src++, res0);
                tmp.setSelectWithMask(mask, texIdx, res0);
                tmp.store4a((F32*) dst);
                dst += 4;
            }

            while (dst < end_f32)
            {
// <FS:Zi> GCC12 warning: maybe-uninitialized - probably bogus
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
// </FS:Zi>
                res0.store4a((F32*) dst);
// <FS:Zi> GCC12 warning: maybe-uninitialized - probably bogus
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic pop
#endif
// </FS:Zi>
                dst += 4;
            }
            if (geom_check_on())
            {
                geom_check_positions(this, vf, face_index, num_vertices, (const F32*)vert.get(), (S32)row().geomCount);
            }
        }

        if (rebuild_normal)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - normal");

            mVertexBuffer->getNormalStrider(norm, row().geomIndex, row().geomCount);
            F32* normals = (F32*) norm.get();
            LLVector4a* src = vf.mNormals;
            LLVector4a* end = src+num_vertices;

            while (src < end)
            {
                LLVector4a normal;
// <FS:Zi> GCC12 warning: maybe-uninitialized - probably bogus
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
// </FS:Zi>
                mat_normal.rotate(*src++, normal);
// <FS:Zi> GCC12 warning: maybe-uninitialized - probably bogus
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic pop
#endif
// </FS:Zi>
                normal.store4a(normals);
                normals += 4;
            }
        }

        if (rebuild_tangent)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - tangent");
            mVertexBuffer->getTangentStrider(tangent, row().geomIndex, row().geomCount);
            F32* tangents = (F32*) tangent.get();

            mVObjp->getVolume()->genTangents(face_index);

            LLVector4Logical mask;
            mask.clear();
            mask.setElement<3>();

            LLVector4a* src = vf.mTangents;
            LLVector4a* end = vf.mTangents +num_vertices;

            while (src < end)
            {
                LLVector4a tangent_out;
// <FS:Zi> GCC12 warning: maybe-uninitialized - probably bogus
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
// </FS:Zi>
                mat_normal.rotate(*src, tangent_out);
// <FS:Zi> GCC12 warning: maybe-uninitialized - probably bogus
#if defined(__GNUC__) && (__GNUC__ >= 12)
#pragma GCC diagnostic pop
#endif
// </FS:Zi>
                tangent_out.setSelectWithMask(mask, *src, tangent_out);
                tangent_out.store4a(tangents);

                src++;
                tangents += 4;
            }
        }

        if (rebuild_weights && vf.mWeights)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - weight");
            mVertexBuffer->getWeight4Strider(wght, row().geomIndex, row().geomCount);
            // <FS:Ansariel> Vectorized Weight4Strider and ClothWeightStrider by Drake Arconis
            //F32* weights = (F32*) wght.get();
            //LLVector4a::memcpyNonAliased16(weights, (F32*) vf.mWeights, num_vertices*4*sizeof(F32));
            for (S32 i = 0; i < num_vertices; ++i)
            {
                *(wght++) = vf.mWeights[i];
            }
            // </FS:Ansariel>
        }

        if (rebuild_color && mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_COLOR) )
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - color");
            mVertexBuffer->getColorStrider(colors, row().geomIndex, row().geomCount);

            LLVector4a src;

            U32 vec[4];
            vec[0] = vec[1] = vec[2] = vec[3] = color.asRGBA();

            src.loadua((F32*) vec);

            F32* dst = (F32*) colors.get();
            S32 num_vecs = num_vertices/4;
            if (num_vertices%4 > 0)
            {
                ++num_vecs;
            }

            for (S32 i = 0; i < num_vecs; i++)
            {
                src.store4a(dst);
                dst += 4;
            }
        }

        if (rebuild_emissive)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("getGeometryVolume - emissive");
            LLStrider<LLColor4U> emissive;
            mVertexBuffer->getEmissiveStrider(emissive, row().geomIndex, row().geomCount);

            const LLTextureEntry* tep = getTextureEntry();
            U8 glow = 0;
            if (tep)
            {
                glow = (U8)llclamp((S32)(tep->getGlow() * 255), 0, 255);
            }

            LLVector4a src;


            LLColor4U glow4u = LLColor4U(0,0,0,glow);

            U32 glow32 = glow4u.asRGBA();

            U32 vec[4];
            vec[0] = vec[1] = vec[2] = vec[3] = glow32;

            src.loadua((F32*) vec);

            F32* dst = (F32*) emissive.get();
            S32 num_vecs = num_vertices/4;
            if (num_vertices%4 > 0)
            {
                ++num_vecs;
            }

            for (S32 i = 0; i < num_vecs; i++)
            {
                src.store4a(dst);
                dst += 4;
            }
        }
    }

    if (rebuild_tcoord)
    {
        row().texExtents[0].setVec(0,0);
        row().texExtents[1].setVec(1,1);
        xform(row().texExtents[0], cos_ang, sin_ang, os, ot, ms, mt);
        xform(row().texExtents[1], cos_ang, sin_ang, os, ot, ms, mt);

        F32 es = vf.mTexCoordExtents[1].mV[0] - vf.mTexCoordExtents[0].mV[0] ;
        F32 et = vf.mTexCoordExtents[1].mV[1] - vf.mTexCoordExtents[0].mV[1] ;
        row().texExtents[0][0] *= es ;
        row().texExtents[1][0] *= es ;
        row().texExtents[0][1] *= et ;
        row().texExtents[1][1] *= et ;
    }


    return true;
}

void LLFace::renderIndexed()
{
    if (mVertexBuffer.notNull())
    {
        mVertexBuffer->setBuffer();
        mVertexBuffer->drawRange(LLRender::TRIANGLES, getGeomIndex(), getGeomIndex() + getGeomCount()-1, getIndicesCount(), getIndicesStart());
    }
}

//check if the face has a media
bool LLFace::hasMedia() const
{
    if(row().hasMedia)
    {
        return true ;
    }
    if(mTexture[LLRender::DIFFUSE_MAP].notNull())
    {
        return mTexture[LLRender::DIFFUSE_MAP]->hasParcelMedia() ;  //if has a parcel media
    }

    return false ; //no media.
}

const F32 LEAST_IMPORTANCE = 0.05f ;
const F32 LEAST_IMPORTANCE_FOR_LARGE_IMAGE = 0.3f ;

void LLFace::resetVirtualSize()
{
    setVirtualSize(0.f);
    row().importanceToCamera = 0.f;
}

F32 LLFace::getTextureVirtualSize()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;

    F32 radius;
    F32 cos_angle_to_view_dir;
    bool in_frustum = calcPixelArea(cos_angle_to_view_dir, radius);


    if (row().pixelArea < F_ALMOST_ZERO || !in_frustum)
    {
        setVirtualSize(0.f) ;
        return 0.f;
    }

    //get area of circle in texture space
    LLVector2 tdim = row().texExtents[1] - row().texExtents[0];
    F32 texel_area = (tdim * 0.5f).lengthSquared()*3.14159f;
    if (texel_area <= 0)
    {
        // Probably animated, use default
        texel_area = 1.f;
    }

    F32 face_area;
    if (mVObjp->isSculpted() && texel_area > 1.f)
    {
        //sculpts can break assumptions about texel area
        face_area = row().pixelArea;
    }
    else
    {
        //apply texel area to face area to get accurate ratio
        //face_area /= llclamp(texel_area, 1.f/64.f, 16.f);
        face_area =  row().pixelArea / llclamp(texel_area, 0.015625f, 128.f);
    }

    face_area = LLFace::adjustPixelArea(row().importanceToCamera, face_area);
    if(face_area > LLViewerTexture::sMinLargeImageSize) //if is large image, shrink face_area by considering the partial overlapping.
    {
        if(row().importanceToCamera > LEAST_IMPORTANCE_FOR_LARGE_IMAGE && mTexture[LLRender::DIFFUSE_MAP].notNull() && mTexture[LLRender::DIFFUSE_MAP]->isLargeImage())
        {
            face_area *= adjustPartialOverlapPixelArea(cos_angle_to_view_dir, radius );
        }
    }

    setVirtualSize(face_area) ;

    return face_area;
}

// <FS> the texture priority jobs run calcPixelArea of rigged faces on pool threads, which is safe only while every joint they read is clean (getWorldMatrix recomputes and writes a dirty one):
// the jobs count the dirty joints they meet (the expectation is 0; plan 8.26)
thread_local bool gRKTexPreJob = false;
std::atomic<U32> gRKTexPreDirtyReads{0};

bool LLFace::calcPixelArea(F32& cos_angle_to_view_dir, F32& radius)
{
    // <FS> rigged faces transform the bounding box of every joint they use, which makes them the expensive case; their result
    // only feeds texture priorities, so refresh it less often
    const F32 PIXEL_AREA_UPDATE_PERIOD = isState(LLFace::RIGGED) ? 0.25f : 0.1f;
    // </FS>
    // this is an expensive operation and the result is valid (enough) for several frames
    // don't update every frame
    if (gFrameTimeSeconds - row().lastPixelAreaUpdate < PIXEL_AREA_UPDATE_PERIOD)
    {
        return true;
    }

    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;

    //get area of circle around face
    LLVector4a center;
    LLVector4a size;

    if (isState(LLFace::RIGGED))
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_FACE("calcPixelArea - rigged");
        //override with joint volume face joint bounding boxes
        LLVOAvatar* avatar = mVObjp.notNull() ? mVObjp->getAvatar() : nullptr;
        bool hasRiggedExtents = false;

        if (avatar && avatar->mDrawable)
        {
            LLVolume* volume = mVObjp->getVolume();
            if (volume)
            {
                LLVolumeFace& face = volume->getVolumeFace(row().teOffset);

                auto& rigInfo = face.mJointRiggingInfoTab;

                if (rigInfo.needsUpdate())
                {
                    LLVOVolume* vo_volume = (LLVOVolume*)mVObjp.get();
                    const LLMeshSkinInfo* skin = vo_volume->getSkinInfo();
                    if (skin)
                    {
                        LLSkinningUtil::updateRiggingInfo(skin, avatar, face);
                    }
                }

                // calculate the world space bounding box of the face by combining the bounding boxes of all the joints
                LLVector4a& minp = row().riggedExtents[0];
                LLVector4a& maxp = row().riggedExtents[1];
                minp = LLVector4a(FLT_MAX, FLT_MAX, FLT_MAX);
                maxp = LLVector4a(-FLT_MAX, -FLT_MAX, -FLT_MAX);

                for (S32 i = 0; i < rigInfo.size(); i++)
                {
                    auto& jointInfo = rigInfo[i];
                    if (jointInfo.isRiggedTo())
                    {
                        LLJoint* joint = avatar->getJoint(i);

                        if (joint)
                        {
                            if (gRKTexPreJob && (joint->mDirtyFlags & LLJoint::MATRIX_DIRTY))
                            {
                                ++gRKTexPreDirtyReads;
                            }
                            LLMatrix4a worldMat;
                            worldMat.loadu((F32*)&joint->getWorldMatrix().mMatrix[0][0]);

                            LLVector4a extents[2];

                            matMulBoundBox(worldMat, jointInfo.getRiggedExtents(), extents);

                            minp.setMin(minp, extents[0]);
                            maxp.setMax(maxp, extents[1]);
                            hasRiggedExtents = true;
                        }
                    }
                }
            }
        }

        if (!hasRiggedExtents)
        {
            // no rigged extents, zero out bounding box and skip update
            row().riggedExtents[0] = row().riggedExtents[1] = LLVector4a(0.f, 0.f, 0.f);

            return false;
        }

        center.setAdd(row().riggedExtents[1], row().riggedExtents[0]);
        center.mul(0.5f);
        size.setSub(row().riggedExtents[1], row().riggedExtents[0]);
    }
    else if (mDrawablep && mVObjp.notNull() && mVObjp->getPartitionType() == LLViewerRegion::PARTITION_PARTICLE && mDrawablep->getSpatialGroup())
    { // use box of spatial group for particles (over approximates size, but we don't actually have a good size per particle)
        LLSpatialGroup* group = mDrawablep->getSpatialGroup();
        const LLVector4a* extents = group->getExtents();
        size.setSub(extents[1], extents[0]);
        center.setAdd(extents[1], extents[0]);
        center.mul(0.5f);
    }
    else
    {
        center.load3(getPositionAgent().mV);
        size.setSub(row().extents[1], row().extents[0]);
    }
    size.mul(0.5f);

    LLViewerCamera* camera = LLViewerCamera::getInstance();

    F32 size_squared = size.dot3(size).getF32();
    LLVector4a lookAt;
    LLVector4a t;
    t.load3(camera->getOrigin().mV);
    lookAt.setSub(center, t);

    F32 dist = lookAt.getLength3().getF32();
    dist = llmax(dist-size.getLength3().getF32(), 0.001f);

    lookAt.normalize3fast() ;

    //get area of circle around node
    F32 app_angle = atanf((F32) sqrt(size_squared) / dist);
    radius = app_angle*LLDrawable::sCurPixelAngle;
    row().pixelArea = radius*radius * 3.14159f;

    // remember last update time, add 10% noise to avoid all faces updating at the same time
    row().lastPixelAreaUpdate = gFrameTimeSeconds + ll_frand() * PIXEL_AREA_UPDATE_PERIOD * 0.1f;

    LLVector4a x_axis;
    x_axis.load3(camera->getXAxis().mV);
    cos_angle_to_view_dir = lookAt.dot3(x_axis).getF32();

    //if has media, check if the face is out of the view frustum.
    if(hasMedia())
    {
        if(!camera->AABBInFrustum(center, size))
        {
            row().importanceToCamera = 0.f ;
            return false ;
        }
        if(cos_angle_to_view_dir > camera->getCosHalfFov()) //the center is within the view frustum
        {
            cos_angle_to_view_dir = 1.0f ;
        }
        else
        {
            LLVector4a d;
            d.setSub(lookAt, x_axis);

            if(dist * dist * d.dot3(d) < size_squared)
            {
                cos_angle_to_view_dir = 1.0f ;
            }
        }
    }

    if(dist < row().boundingSphereRadius) //camera is very close
    {
        cos_angle_to_view_dir = 1.0f ;
        row().importanceToCamera = 1.0f ;
    }
    else
    {
        row().importanceToCamera = LLFace::calcImportanceToCamera(cos_angle_to_view_dir, dist) ;
    }

    return true ;
}

//the projection of the face partially overlaps with the screen
F32 LLFace::adjustPartialOverlapPixelArea(F32 cos_angle_to_view_dir, F32 radius )
{
    F32 screen_radius = (F32)llmax(gViewerWindow->getWindowWidthRaw(), gViewerWindow->getWindowHeightRaw()) ;
    F32 center_angle = acosf(cos_angle_to_view_dir) ;
    F32 d = center_angle * LLDrawable::sCurPixelAngle ;

    if(d + radius > screen_radius + 5.f)
    {
        //----------------------------------------------
        //calculate the intersection area of two circles
        //F32 radius_square = radius * radius ;
        //F32 d_square = d * d ;
        //F32 screen_radius_square = screen_radius * screen_radius ;
        //face_area =
        //  radius_square * acosf((d_square + radius_square - screen_radius_square)/(2 * d * radius)) +
        //  screen_radius_square * acosf((d_square + screen_radius_square - radius_square)/(2 * d * screen_radius)) -
        //  0.5f * sqrtf((-d + radius + screen_radius) * (d + radius - screen_radius) * (d - radius + screen_radius) * (d + radius + screen_radius)) ;
        //----------------------------------------------

        //the above calculation is too expensive
        //the below is a good estimation: bounding box of the bounding sphere:
        F32 alpha = 1.f;
        if (!is_approx_zero(radius)) // radius can be something like -1e-10
        {
            alpha = 0.5f * (radius + screen_radius - d) / radius;
        }
        alpha = llclamp(alpha, 0.f, 1.f) ;
        return alpha * alpha ;
    }
    return 1.0f ;
}

const S8 FACE_IMPORTANCE_LEVEL = 4 ;
const F32 FACE_IMPORTANCE_TO_CAMERA_OVER_DISTANCE[FACE_IMPORTANCE_LEVEL][2] = //{distance, importance_weight}
    {{16.1f, 1.0f}, {32.1f, 0.5f}, {48.1f, 0.2f}, {96.1f, 0.05f} } ;
const F32 FACE_IMPORTANCE_TO_CAMERA_OVER_ANGLE[FACE_IMPORTANCE_LEVEL][2] =    //{cos(angle), importance_weight}
    {{0.985f /*cos(10 degrees)*/, 1.0f}, {0.94f /*cos(20 degrees)*/, 0.8f}, {0.866f /*cos(30 degrees)*/, 0.64f}, {0.0f, 0.36f}} ;

//static
F32 LLFace::calcImportanceToCamera(F32 cos_angle_to_view_dir, F32 dist)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_FACE;
    F32 importance = 0.f ;

    if(cos_angle_to_view_dir > LLViewerCamera::getInstance()->getCosHalfFov() &&
        dist < FACE_IMPORTANCE_TO_CAMERA_OVER_DISTANCE[FACE_IMPORTANCE_LEVEL - 1][0])
    {
        LLViewerCamera* camera = LLViewerCamera::getInstance();
        F32 camera_moving_speed = camera->getAverageSpeed() ;
        F32 camera_angular_speed = camera->getAverageAngularSpeed();

        if(camera_moving_speed > 10.0f || camera_angular_speed > 1.0f)
        {
            //if camera moves or rotates too fast, ignore the importance factor
            return 0.f ;
        }

        S32 i = 0 ;
        for(i = 0; i < FACE_IMPORTANCE_LEVEL && dist > FACE_IMPORTANCE_TO_CAMERA_OVER_DISTANCE[i][0]; ++i);
        i = llmin(i, FACE_IMPORTANCE_LEVEL - 1) ;
        F32 dist_factor = FACE_IMPORTANCE_TO_CAMERA_OVER_DISTANCE[i][1] ;

        for(i = 0; i < FACE_IMPORTANCE_LEVEL && cos_angle_to_view_dir < FACE_IMPORTANCE_TO_CAMERA_OVER_ANGLE[i][0] ; ++i) ;
        i = llmin(i, FACE_IMPORTANCE_LEVEL - 1) ;
        importance = dist_factor * FACE_IMPORTANCE_TO_CAMERA_OVER_ANGLE[i][1] ;
    }

    return importance ;
}

//static
F32 LLFace::adjustPixelArea(F32 importance, F32 pixel_area)
{
    if(pixel_area > LLViewerTexture::sMaxSmallImageSize)
    {
        if(importance < LEAST_IMPORTANCE) //if the face is not important, do not load hi-res.
        {
            static const F32 MAX_LEAST_IMPORTANCE_IMAGE_SIZE = 128.0f * 128.0f ;
            pixel_area = llmin(pixel_area * 0.5f, MAX_LEAST_IMPORTANCE_IMAGE_SIZE) ;
        }
        else if(pixel_area > LLViewerTexture::sMinLargeImageSize) //if is large image, shrink face_area by considering the partial overlapping.
        {
            if(importance < LEAST_IMPORTANCE_FOR_LARGE_IMAGE)//if the face is not important, do not load hi-res.
            {
                pixel_area = (F32)LLViewerTexture::sMinLargeImageSize ;
            }
        }
    }

    return pixel_area ;
}

bool LLFace::verify(const U32* indices_array) const
{
    bool ok = true;

    if( mVertexBuffer.isNull() )
    { //no vertex buffer, face is implicitly valid
        return true;
    }

    // First, check whether the face data fits within the pool's range.
    if ((U32)(row().geomIndex + row().geomCount) > mVertexBuffer->getNumVerts())
    {
        ok = false;
        LL_INFOS() << "Face references invalid vertices!" << LL_ENDL;
    }

    S32 indices_count = (S32)getIndicesCount();

    if (!indices_count)
    {
        return true;
    }

    if (indices_count > LL_MAX_INDICES_COUNT)
    {
        ok = false;
        LL_INFOS() << "Face has bogus indices count" << LL_ENDL;
    }

    if (row().indicesIndex + row().indicesCount > mVertexBuffer->getNumIndices())
    {
        ok = false;
        LL_INFOS() << "Face references invalid indices!" << LL_ENDL;
    }

#if 0
    S32 geom_start = getGeomStart();
    S32 geom_count = row().geomCount;

    const U32 *indicesp = indices_array ? indices_array + row().indicesIndex : getRawIndices();

    for (S32 i = 0; i < indices_count; i++)
    {
        S32 delta = indicesp[i] - geom_start;
        if (0 > delta)
        {
            LL_WARNS() << "Face index too low!" << LL_ENDL;
            LL_INFOS() << "i:" << i << " Index:" << indicesp[i] << " GStart: " << geom_start << LL_ENDL;
            ok = false;
        }
        else if (delta >= geom_count)
        {
            LL_WARNS() << "Face index too high!" << LL_ENDL;
            LL_INFOS() << "i:" << i << " Index:" << indicesp[i] << " GEnd: " << geom_start + geom_count << LL_ENDL;
            ok = false;
        }
    }
#endif

    if (!ok)
    {
        printDebugInfo();
    }
    return ok;
}


void LLFace::setViewerObject(LLViewerObject* objp)
{
    mVObjp = objp;
    stampTextures();
}


const LLMatrix4& LLFace::getRenderMatrix() const
{
    return mDrawablep->getRenderMatrix();
}

//============================================================================
// From llface.inl

S32 LLFace::getColors(LLStrider<LLColor4U> &colors)
{
    if (!row().geomCount)
    {
        return -1;
    }

    // llassert(row().geomIndex >= 0);
    mVertexBuffer->getColorStrider(colors, row().geomIndex, row().geomCount);
    return row().geomIndex;
}

S32 LLFace::getIndices(LLStrider<U16> &indicesp)
{
    mVertexBuffer->getIndexStrider(indicesp, row().indicesIndex, row().indicesCount);
    llassert(indicesp[0] != indicesp[1]);
    return row().indicesIndex;
}

LLVector3 LLFace::getPositionAgent() const
{
    if (mDrawablep->isStatic())
    {
        return row().centerAgent;
    }
    else
    {
        return row().centerLocal * getRenderMatrix();
    }
}

LLViewerTexture* LLFace::getTexture(U32 ch) const
{
    llassert(ch < LLRender::NUM_TEXTURE_CHANNELS);

// [SL:KB] - Patch: Render-TextureToggle (Catznip-4.0)
    // Check whether the diffuse texture needs to be obscured or restored
    if (mShowDiffTexture != LLPipeline::sRenderTextures)
        setDefaultTexture(LLRender::DIFFUSE_MAP, !LLPipeline::sRenderTextures);
// [/SL:KB]

    return mTexture[ch] ;
}

// [SL:KB] - Patch: Render-TextureToggle (Catznip-4.0)
bool LLFace::isDefaultTexture(U32 nChannel) const
{
    // NOTE: mShowDiffTexture gets flipped before the clear (good) but also before the restore (bad) and hence can't
    //       be used to tell whether we're usurping a texture channel for our own use
    return (LLRender::DIFFUSE_MAP == nChannel) ? mOrigDiffTexture.notNull() : false;
}

void LLFace::setDefaultTexture(U32 nChannel, bool fShowDefault) const
{
    bool fUpdated = false;
    if ( (LLRender::DIFFUSE_MAP == nChannel) && (mVObjp) && (!mVObjp->isDead()) && ((LL_PCODE_VOLUME == mVObjp->getPCode()) || (LLViewerObject::LL_VO_PART_GROUP == mVObjp->getPCode())) )
    {
        if ( ((mShowDiffTexture) && (fShowDefault)) ||
             ((!mShowDiffTexture) && (fShowDefault) && (mOrigDiffTexture.notNull()) && (mTexture[nChannel]) && (mTexture[nChannel]->getID() != LLViewerFetchedTexture::sDefaultDiffuseImagep->getID())) )
        {
            if (mOrigDiffTexture.notNull())
                mShowDiffTexture = true;                // Swap out the default texture
            else
                mOrigDiffTexture = mTexture[nChannel];  // Cache the original texture

            if ( (!gRlvHandler.hasBehaviour(RLV_BHVR_SETCAM_TEXTURES)) || (!mVObjp->isAttachment()) )
            {
                if (LL_PCODE_VOLUME == mVObjp->getPCode())
                    const_cast<LLFace*>(this)->switchTexture(nChannel, LLViewerFetchedTexture::sDefaultDiffuseImagep);
                else
                    const_cast<LLFace*>(this)->setTexture(nChannel, LLViewerFetchedTexture::sDefaultDiffuseImagep);
            }
            mShowDiffTexture = false; fUpdated = true;
        }
        else if ( (!mShowDiffTexture) && (!fShowDefault) && (mOrigDiffTexture.notNull()) )
        {
            mShowDiffTexture = true;
            if (LL_PCODE_VOLUME == mVObjp->getPCode())
                const_cast<LLFace*>(this)->switchTexture(nChannel, mOrigDiffTexture);
            else
                const_cast<LLFace*>(this)->setTexture(nChannel, mOrigDiffTexture);
            mOrigDiffTexture = nullptr; fUpdated = true;
        }

        if ((fUpdated) && (mDrawablep))
        {
            gPipeline.markTextured(mDrawablep);
            mDrawablep->updateTexture();
        }
    }

    // Always flip the flag even if we didn't obscure so we don't keep wasting cycles with negative checks
    mShowDiffTexture = !fShowDefault;
}
// [/SL:KB]

void LLFace::setVertexBuffer(LLVertexBuffer* buffer)
{
    if (buffer)
    {
        LLSculptIDSize::instance().inc(mDrawablep, buffer->getSize() + buffer->getIndicesSize());
    }

    if (mVertexBuffer)
    {
        LLSculptIDSize::instance().dec(mDrawablep);
    }

    mVertexBuffer = buffer;
    llassert(verify());
}

void LLFace::clearVertexBuffer()
{
    if (mVertexBuffer)
    {
        LLSculptIDSize::instance().dec(mDrawablep);
    }

    mVertexBuffer = NULL;
}

S32 LLFace::getRiggedIndex(U32 type) const
{
    if (mRiggedIndex.empty())
    {
        return -1;
    }

    llassert(type < mRiggedIndex.size());

    return mRiggedIndex[type];
}

U64 LLFace::getSkinHash()
{
    return mSkinInfo ? mSkinInfo->mHash : 0;
}

bool LLFace::isInAlphaPool() const
{
    return  getPoolType() == LLDrawPool::POOL_ALPHA ||
        getPoolType() == LLDrawPool::POOL_ALPHA_PRE_WATER ||
        getPoolType() == LLDrawPool::POOL_ALPHA_POST_WATER;
}
