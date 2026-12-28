 /**
 * @file llrender.cpp
 * @brief LLRender implementation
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

#include "linden_common.h"

#include "llrender.h"
#include "rkdiag.h"
#include "rkreversez.h"
#include "rkvktexanim.h"

#include "llvertexbuffer.h"
#include "llcubemap.h"
#include "rkshaderprogram.h"
#include "rkimagetex.h"
#include "llrendertarget.h"
#include "lltexture.h"
#include "llshadermgr.h"
#if defined(RK_VULKAN)
#include "rkvkasync.h"
#endif
#include "glm/gtc/type_ptr.hpp"
#include "rkvkplatform.h"
#include "rkvkstate.h"
#include "rkrendermatrix.h"
#include "llframetimer.h"
#include <algorithm>
#include <map>
#include <vector>
#include "rkvktex.h"
#include "rkvkquery.h"
#include "rkvkcontext.h"
#include "rkvkbuf.h"
#include "rkvktarget.h"

thread_local LLRender gRender;

// Handy copies of last good GL matrices
F32 gRenderModelView[16];
F32 gRenderLastModelView[16];
F32 gRenderLastProjection[16];
F32 gRenderProjection[16];

// transform from last frame's camera space to this frame's camera space (and inverse)
glm::mat4 gRenderDeltaModelView;
glm::mat4 gRenderInverseDeltaModelView;

S32 gRenderViewport[4];


U32 LLRender::sUICalls = 0;
U32 LLRender::sUIVerts = 0;
U32 LLTexUnit::sWhiteTexture = 0;
bool LLRender::sGLCoreProfile = false;
bool LLRender::sNsightDebugSupport = false;
LLVector2 LLRender::sUIGLScaleFactor = LLVector2(1.f, 1.f);
bool LLRender::sClassicMode = false;

static thread_local std::list<LLVertexBufferData> *sBufferDataList = nullptr;

bool LLRender::sUiHashing = false;
U64 LLRender::sUiHashAccum = 0;
U64 LLRender::sUiHashCycles = 0;
U64 LLRender::sUiCensusCycles[LLRender::UI_CENSUS_SLOTS] = {};
U64 LLRender::sUiCensusCalls[LLRender::UI_CENSUS_SLOTS] = {};
U64 LLRender::sUiCensusVerts = 0;
U32 LLRender::sSegmentEpoch = 1;

// static
void LLRender::segmentBoundary()
{
    gRender.flush();        // immediate mode batches vertices until the next state change: the batch of the widget drawn last belongs to the stretch of records it was drawn in, with its texture
    RKVkAsync::segmentBoundary();
    ++sSegmentEpoch;
    for (LLTexUnit& unit : gRender.mTexUnits)
    {
        unit.mCurrTexture = 0;
    }
    if (RKVkAsync::mainOnlyProducer())
    {
        RKShaderProgram::announceBound();
    }
}
LLRender::UiCensusScope::UiCensusScope(int slot) : mSlot(sUiHashing ? slot : -1), mStart(sUiHashing ? __rdtsc() : 0) {}
LLRender::UiCensusScope::~UiCensusScope()
{
    if (mSlot >= 0)
    {
        sUiCensusCycles[mSlot] += __rdtsc() - mStart;
        ++sUiCensusCalls[mSlot];
    }
}

U64 LLRender::uiMix(U64 h, const void* data, size_t bytes)
{
    const unsigned char* p = (const unsigned char*)data;
    while (bytes >= 8)
    {
        U64 w;
        memcpy(&w, p, 8);
        h = (h ^ w) * 0x100000001b3ULL;
        p += 8;
        bytes -= 8;
    }
    if (bytes)
    {
        U64 w = 0;
        memcpy(&w, p, bytes);
        h = (h ^ w) * 0x100000001b3ULL;
    }
    return h;
}

void LLRender::uiHashCachedDraw(const void* vb, U32 mode, U32 count, U32 tex_name, const glm::mat4& model_view)
{
    const U64 t0 = __rdtsc();
    U64 h = sUiHashAccum;
    h = uiMix(h, &vb, sizeof(vb));
    h = uiMix(h, &mode, sizeof(mode));
    h = uiMix(h, &count, sizeof(count));
    h = uiMix(h, &tex_name, sizeof(tex_name));
    h = uiMix(h, glm::value_ptr(model_view), sizeof(glm::mat4));
    h = uiMix(h, glm::value_ptr(gRender.matrixOf(MM_MODELVIEW)), sizeof(glm::mat4));
    sUiHashAccum = h;
    sUiHashCycles += __rdtsc() - t0;
}

static const TextureTarget sTextureTarget[] =
{
    TextureTarget::Tex2D,
    TextureTarget::Rect,
    TextureTarget::Cube,
    TextureTarget::CubeArray,
    TextureTarget::Multisample2D,
    TextureTarget::Tex3D
};

static const TextureWrap sTextureWrap[] =
{
    TextureWrap::Repeat,
    TextureWrap::MirroredRepeat,
    TextureWrap::ClampToEdge
};

const U32 immediate_mask = LLVertexBuffer::MAP_VERTEX | LLVertexBuffer::MAP_COLOR | LLVertexBuffer::MAP_TEXCOORD0;

static const RKRenderState::BlendFactor sBlendFactor[] =
{
    RKRenderState::BlendFactor::One,
    RKRenderState::BlendFactor::Zero,
    RKRenderState::BlendFactor::DstColor,
    RKRenderState::BlendFactor::SrcColor,
    RKRenderState::BlendFactor::OneMinusDstColor,
    RKRenderState::BlendFactor::OneMinusSrcColor,
    RKRenderState::BlendFactor::DstAlpha,
    RKRenderState::BlendFactor::SrcAlpha,
    RKRenderState::BlendFactor::OneMinusDstAlpha,
    RKRenderState::BlendFactor::OneMinusSrcAlpha,

    RKRenderState::BlendFactor::Zero // 'BF_UNDEF'
};

LLTexUnit::LLTexUnit(S32 index)
    : mCurrTexType(TT_NONE),
    mCurrTexture(0),
    mHasMipMaps(false),
    mIndex(index)
{
    llassert_always(index < (S32)LL_NUM_TEXTURE_LAYERS);
}

//static
// <FS> F1.2: a texture bind is a slot write (the typed record carries the unit); the active unit is only the producer's own bookkeeping for the helpers that act on 'the bound texture'
static U32 sSlotId[LL_NUM_TEXTURE_LAYERS];                    // F3.4: what the producer wrote to each slot last (0 until the first write)
static const char* sSlotWriter[LL_NUM_TEXTURE_LAYERS];        // and which LLTexUnit function wrote it
static const char* sSlotFile[LL_NUM_TEXTURE_LAYERS];          // the call site of unbind / bindManual that wrote it (file, line)
static int sSlotLine[LL_NUM_TEXTURE_LAYERS];
static const char* sNextFile = nullptr;                       // set by those functions just before they write the slot
static int sNextLine = 0;
static inline void rk_bindTexUnit_impl(S32 unit_index, U32 texture, const char* who)
{
    // a unit holds a texture: its dimension is the texture's own
    if (unit_index >= 0 && unit_index < (S32)LL_NUM_TEXTURE_LAYERS)
    {
        sSlotId[unit_index] = texture;
        sSlotWriter[unit_index] = who;
        sSlotFile[unit_index] = sNextFile;
        sSlotLine[unit_index] = sNextLine;
        sNextFile = nullptr;
        sNextLine = 0;
    }
    RKVkTex::bindSlot(unit_index, texture);
}
#define rk_bindTexUnit(unit, texture) rk_bindTexUnit_impl(unit, texture, __func__)

TextureTarget LLTexUnit::getInternalType(eTextureType type)
{
    return sTextureTarget[type];
}

void LLTexUnit::refreshState(void)
{
    // We set dirty to true so that the tex unit knows to ignore caching
    // and we reset the cached tex unit state

    gRender.flush();


    if (mCurrTexType != TT_NONE)
    {
        rk_bindTexUnit(mIndex, mCurrTexture);
    }
    else
    {
        rk_bindTexUnit(mIndex, 0);
    }
}

void LLTexUnit::clear()
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_STATE);
    if (mIndex < 0) return;

    if (mCurrTexType != TT_NONE)
    {
        unbind(mCurrTexType);
        mCurrTexType = TT_NONE;
    }
}

void LLTexUnit::applyTexOptions(RKImageTex* gl_tex)
{
    mCurrTexture = gl_tex->getTexName();
    mCurrTexType = gl_tex->getTarget();
    rk_bindTexUnit(mIndex, mCurrTexture);
    mHasMipMaps = gl_tex->mHasMipMaps;
    gl_tex->mTexOptionsDirty = false;
    setTextureAddressModeFast(gl_tex->mAddressMode, gl_tex->getTarget());
    setTextureFilteringOptionFast(gl_tex->mFilterOption, gl_tex->getTarget());
}

void LLTexUnit::bindFast(LLTexture* texture)
{
    if (RKUniCensus::sOn) RKUniCensus::note_tex();
    RKImageTex* gl_tex = texture->getImageTexture();
    texture->setActive();
    mCurrTexture = gl_tex->getTexName();
    mCurrTexType = gl_tex->getTarget();
    if (!mCurrTexture)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_PIPELINE("MISSING TEXTURE");
        //if deleted, will re-generate it immediately
        texture->forceImmediateUpdate();
        gl_tex->forceUpdateBindStats();
        // <FS> the update may just have made the texture: bind that one (the name read before it was 0, which drew the face white for the frame the texture appeared in)
        if (RKImageTex* updated = texture->getImageTexture())
        {
            gl_tex = updated;
            mCurrTexture = gl_tex->getTexName();
            mCurrTexType = gl_tex->getTarget();
        }
        if (!mCurrTexture)
        {
            texture->bindDefaultImage(mIndex);
        }
    }
    rk_bindTexUnit(mIndex, mCurrTexture);
    mHasMipMaps = gl_tex->mHasMipMaps;
    if (gl_tex->mTexOptionsDirty)
    {
        gl_tex->mTexOptionsDirty = false;
        setTextureAddressModeFast(gl_tex->mAddressMode, gl_tex->getTarget());
        setTextureFilteringOptionFast(gl_tex->mFilterOption, gl_tex->getTarget());
    }
}

U32 LLTexUnit::prepareFast(LLTexture* texture)
{
    RKImageTex* gl_tex = texture->getImageTexture();
    if (gl_tex->mTexOptionsDirty)
    {
        // the options are set on the bound texture: the full path
        bindFast(texture);
        return gl_tex->getTexName();
    }
    texture->setActive();
    U32 name = gl_tex->getTexName();
    if (!name)
    {
        //if deleted, will re-generate it immediately
        texture->forceImmediateUpdate();
        gl_tex->forceUpdateBindStats();
        // <FS> the update may just have made the texture: its name now, not the 0 read before (the face was drawn white for the frame it appeared in)
        if (RKImageTex* updated = texture->getImageTexture())
        {
            name = updated->getTexName();
        }
        if (!name)
        {
            name = texture->getDefaultImageName();      // no data yet (still loading, or the server refused it): the default image, as bindFast() binds
        }
    }
    return name;
}

bool LLTexUnit::bind(LLTexture* texture, bool for_rendering, bool forceBind)
{
    LLRender::UiCensusScope ui_census(6);
    if (RKUniCensus::sOn) RKUniCensus::note_tex();
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_BIND);
    LL_PROFILE_ZONE_SCOPED_CATEGORY_PIPELINE;
    if (mIndex >= 0)
    {
        gRender.flush();

        RKImageTex* gl_tex = NULL ;

        if (texture != NULL && (gl_tex = texture->getImageTexture()))
        {
            if (gl_tex->getTexName()) //if texture exists
            {
                //in audit, replace the selected texture by the default one.
                if ((mCurrTexture != gl_tex->getTexName()) || forceBind)
                {
                    mCurrTexType = gl_tex->getTarget();
                    mCurrTexture = gl_tex->getTexName();
                    rk_bindTexUnit(mIndex, mCurrTexture);
                    if(gl_tex->updateBindStats())
                    {
                        texture->setActive() ;
                        texture->updateBindStatsForTester() ;
                    }
                    mHasMipMaps = gl_tex->mHasMipMaps;
                    if (gl_tex->mTexOptionsDirty)
                    {
                        gl_tex->mTexOptionsDirty = false;
                        setTextureAddressMode(gl_tex->mAddressMode);
                        setTextureFilteringOption(gl_tex->mFilterOption);
                    }
                }
            }
            else
            {
                //if deleted, will re-generate it immediately
                texture->forceImmediateUpdate() ;

                gl_tex->forceUpdateBindStats() ;
                return texture->bindDefaultImage(mIndex);
            }
        }
        else
        {
            if (texture)
            {
                LL_DEBUGS() << "NULL LLTexUnit::bind GL image" << LL_ENDL;
            }
            else
            {
                LL_DEBUGS() << "NULL LLTexUnit::bind texture" << LL_ENDL;
            }
            return false;
        }
    }
    else
    { // mIndex < 0
        return false;
    }

    return true;
}

bool LLTexUnit::bind(RKImageTex* texture, bool for_rendering, bool forceBind, S32 usename)
{
    LLRender::UiCensusScope ui_census(6);
    if (RKUniCensus::sOn) RKUniCensus::note_tex();
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_BIND);
    if (mIndex < 0) return false;

    if(!texture)
    {
        LL_DEBUGS() << "NULL LLTexUnit::bind texture" << LL_ENDL;
        return false;
    }

    // #7038 (the same change as upstream commit 8b5d9728c): the name is read only after the null test
    U32 texname = usename ? usename : texture->getTexName();

    if(!texname)
    {
        if(RKImageTex::sDefaultImageTexture && RKImageTex::sDefaultImageTexture->getTexName())
        {
            return bind(RKImageTex::sDefaultImageTexture) ;
        }
        return false ;
    }

    if ((mCurrTexture != texname) || forceBind)
    {
        gRender.flush();
        mCurrTexType = texture->getTarget();
        mCurrTexture = texname;
        rk_bindTexUnit(mIndex, mCurrTexture);
        texture->updateBindStats();
        mHasMipMaps = texture->mHasMipMaps;
        if (texture->mTexOptionsDirty)
        {
            texture->mTexOptionsDirty = false;
            setTextureAddressMode(texture->mAddressMode);
            setTextureFilteringOption(texture->mFilterOption);
        }
    }


    return true;
}

bool LLTexUnit::bind(LLCubeMap* cubeMap)
{
    if (RKUniCensus::sOn) RKUniCensus::note_tex();
    if (mIndex < 0) return false;

    gRender.flush();

    if (cubeMap == NULL)
    {
        LL_WARNS() << "NULL LLTexUnit::bind cubemap" << LL_ENDL;
        return false;
    }

    if (mCurrTexture != cubeMap->mImages[0]->getTexName())
    {
        if (LLCubeMap::sUseCubeMaps)
        {
            mCurrTexType = LLTexUnit::TT_CUBE_MAP;
            mCurrTexture = cubeMap->mImages[0]->getTexName();
            rk_bindTexUnit(mIndex, mCurrTexture);
            mHasMipMaps = cubeMap->mImages[0]->mHasMipMaps;
            cubeMap->mImages[0]->updateBindStats();
            if (cubeMap->mImages[0]->mTexOptionsDirty)
            {
                cubeMap->mImages[0]->mTexOptionsDirty = false;
                setTextureAddressMode(cubeMap->mImages[0]->mAddressMode);
                setTextureFilteringOption(cubeMap->mImages[0]->mFilterOption);
            }
            return true;
        }
        else
        {
            LL_WARNS() << "Using cube map without extension!" << LL_ENDL;
            return false;
        }
    }
    return true;
}

// LLRenderTarget is unavailible on the mapserver since it uses FBOs.
bool LLTexUnit::bind(LLRenderTarget* renderTarget, bool bindDepth)
{
    if (RKUniCensus::sOn) RKUniCensus::note_tex();
    if (mIndex < 0) return false;

    gRender.flush();

    if (bindDepth)
    {
        llassert(renderTarget->getDepth()); // target MUST have a depth buffer attachment

        bindManual(renderTarget->getUsage(), renderTarget->getDepth());
    }
    else
    {
        bindManual(renderTarget->getUsage(), renderTarget->getTexture());
    }

    return true;
}

bool LLTexUnit::bindManual(eTextureType type, U32 texture, bool hasMips, const char* file, int line)
{
    LLRender::UiCensusScope ui_census(6);
    if (RKUniCensus::sOn) RKUniCensus::note_tex();
    sNextFile = file;
    sNextLine = line;
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_MANUAL);
    if (mIndex < 0)
    {
        return false;
    }

    if(mCurrTexture != texture)
    {
        gRender.flush();

        if (type != TT_NONE)
        {
            mCurrTexType = type;
        }
        mCurrTexture = texture;
        rk_bindTexUnit(mIndex, texture);
        mHasMipMaps = hasMips;
    }
    return true;
}

// an unbind(TT_TEXTURE) did nothing when the unit held another type (mCurrTexType); bindWhite always writes white. RK_VK_TEXUNIT_VERIFY counts the calls where that is a difference.
static U64 sWhiteOverOtherType = 0;
static std::map<std::string, U64> sWhiteOverSites;                 // call site and the type the unit held

void LLTexUnit::bindWhite(const char* file, int line)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_UNBIND);
    if (mIndex < 0) return;
    gRender.flush();
    sNextFile = file;
    sNextLine = line;
    if (mCurrTexType != TT_TEXTURE && mCurrTexType != TT_NONE)
    {
        ++sWhiteOverOtherType;
        const char* base = file ? strrchr(file, '\\') : nullptr;
        ++sWhiteOverSites[std::string(base ? base + 1 : (file ? file : "?")) + ":" + std::to_string(line) + " held type " + std::to_string((int)mCurrTexType)];
    }
    mCurrTexture = 0;
    rk_bindTexUnit(mIndex, sWhiteTexture);
}

void LLTexUnit::bindWhiteFast(const char* file, int line)
{
    sNextFile = file;
    sNextLine = line;
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_UNBIND);
    if (mIndex < 0) return;
    mCurrTexture = 0;
    rk_bindTexUnit(mIndex, sWhiteTexture);
}

void LLTexUnit::bindNone(eTextureType type)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_UNBIND);
    if (mIndex < 0) return;
    gRender.flush();
    mCurrTexture = 0;
    rk_bindTexUnit(mIndex, 0);
}

void LLTexUnit::unbind(eTextureType type, const char* file, int line)
{
    sNextFile = file;
    sNextLine = line;
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_UNBIND);

    if (mIndex < 0) return;

    //always flush for consistency
    //   some code paths assume unbind always flushes (it is the boundary between a textured and an untextured immediate batch)
    gRender.flush();

    // Disabled caching of binding state.
    if (mCurrTexType == type)
    {
        mCurrTexture = 0;

        if (type == LLTexUnit::TT_TEXTURE)
        {
            rk_bindTexUnit(mIndex, sWhiteTexture);
        }
        else
        {
            rk_bindTexUnit(mIndex, 0);
        }
    }
}

void LLTexUnit::unbindFast(eTextureType type, const char* file, int line)
{
    sNextFile = file;
    sNextLine = line;
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_UNBIND);

    // Disabled caching of binding state.
    if (mCurrTexType == type)
    {
        mCurrTexture = 0;

        if (type == LLTexUnit::TT_TEXTURE)
        {
            rk_bindTexUnit(mIndex, sWhiteTexture);
        }
        else
        {
            rk_bindTexUnit(mIndex, 0);
        }
    }
}

void LLTexUnit::setTextureAddressMode(eTextureAddressMode mode)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_OPTIONS);
    if (mIndex < 0 || mCurrTexture == 0) return;

    gRender.flush();

    setTextureAddressModeFast(mode, mCurrTexType);
}

// <FS> F1.2: the sampler parameters of one texture are written as one record that names the texture
struct TexParams
{
    U32 mId;
    RKVkFormat::Setting mE[8];
    U32 mN = 0;
    explicit TexParams(U32 id) : mId(id) {}
    void add(const RKVkFormat::Setting& s) { mE[mN++] = s; }
    ~TexParams() { RKVkTex::params(mId, mE, mN); }
};

void LLTexUnit::applyAddressMode(U32 tex_name, eTextureType tex_type, eTextureAddressMode mode)
{
    TexParams p(tex_name);
    p.add(RKVkFormat::setWrapS(sTextureWrap[mode]));
    p.add(RKVkFormat::setWrapT(sTextureWrap[mode]));
    if (tex_type == TT_CUBE_MAP || tex_type == TT_CUBE_MAP_ARRAY || tex_type == TT_TEXTURE_3D)
    {
        p.add(RKVkFormat::setWrapR(sTextureWrap[mode]));
    }
}

void LLTexUnit::setTextureAddressModeFast(eTextureAddressMode mode, eTextureType tex_type)
{
    applyAddressMode(mCurrTexture, tex_type, mode);
}

void LLTexUnit::setTextureFilteringOption(LLTexUnit::eTextureFilterOptions option)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_TEXUNIT_OPTIONS);
    if (mIndex < 0 || mCurrTexture == 0 || mCurrTexType == LLTexUnit::TT_MULTISAMPLE_TEXTURE) return;

    gRender.flush();

    setTextureFilteringOptionFast(option, mCurrTexType);
}

void LLTexUnit::applyFilteringOption(U32 tex_name, eTextureType tex_type, LLTexUnit::eTextureFilterOptions option, bool has_mips)
{
    TexParams p(tex_name);
    p.add(RKVkFormat::setMagFilter(option == TFO_POINT ? TextureFilter::Nearest : TextureFilter::Linear));

    if (option >= TFO_TRILINEAR && has_mips)
    {
        p.add(RKVkFormat::setMinFilter(TextureFilter::LinearMipLinear));
    }
    else if (option >= TFO_BILINEAR)
    {
        p.add(RKVkFormat::setMinFilter(has_mips ? TextureFilter::LinearMipNearest : TextureFilter::Linear));
    }
    else
    {
        p.add(RKVkFormat::setMinFilter(has_mips ? TextureFilter::NearestMipNearest : TextureFilter::Nearest));
    }

    if (gDeviceCaps.mHasAnisotropic)
    {
        if (RKImageTex::sGlobalUseAnisotropic && option == TFO_ANISOTROPIC)
        {
            p.add(RKVkFormat::setAnisotropy(gDeviceCaps.mMaxAnisotropy));
        }
        else
        {
            p.add(RKVkFormat::setAnisotropy(1.f));
        }
    }
}

void LLTexUnit::setTextureFilteringOptionFast(LLTexUnit::eTextureFilterOptions option, eTextureType tex_type)
{
    applyFilteringOption(mCurrTexture, tex_type, option, mHasMipMaps);
}

// Useful for debugging that you've manually assigned a texture operation to the correct
// texture unit based on the currently set active texture in opengl.

LLLightState::LLLightState(S32 index)
: mIndex(index),
  mEnabled(false),
  mConstantAtten(1.f),
  mLinearAtten(0.f),
  mQuadraticAtten(0.f),
  mSpotExponent(0.f),
  mSpotCutoff(180.f)
{
    if (mIndex == 0)
    {
        mDiffuse.set(1,1,1,1);
        mDiffuseB.set(0,0,0,0);
        mSpecular.set(1,1,1,1);
    }

    mSunIsPrimary = true;

    mAmbient.set(0,0,0,1);
    mPosition.set(0,0,1,0);
    mSpotDirection.set(0,0,-1);
}

void LLLightState::enable()
{
    mEnabled = true;
}

void LLLightState::disable()
{
    mEnabled = false;
}

void LLLightState::setDiffuse(const LLColor4& diffuse)
{
    if (mDiffuse != diffuse)
    {
        ++gRender.mLightHash;
        mDiffuse = diffuse;
    }
}

void LLLightState::setDiffuseB(const LLColor4& diffuse)
{
    if (mDiffuseB != diffuse)
    {
        ++gRender.mLightHash;
        mDiffuseB = diffuse;
    }
}

void LLLightState::setSunPrimary(bool v)
{
    if (mSunIsPrimary != v)
    {
        ++gRender.mLightHash;
        mSunIsPrimary = v;
    }
}

void LLLightState::setSize(F32 v)
{
    if (mSize != v)
    {
        ++gRender.mLightHash;
        mSize = v;
    }
}

void LLLightState::setFalloff(F32 v)
{
    if (mFalloff != v)
    {
        ++gRender.mLightHash;
        mFalloff = v;
    }
}

void LLLightState::setAmbient(const LLColor4& ambient)
{
    if (mAmbient != ambient)
    {
        ++gRender.mLightHash;
        mAmbient = ambient;
    }
}

void LLLightState::setSpecular(const LLColor4& specular)
{
    if (mSpecular != specular)
    {
        ++gRender.mLightHash;
        mSpecular = specular;
    }
}

void LLLightState::setPosition(const LLVector4& position)
{
    //always set position because modelview matrix may have changed
    ++gRender.mLightHash;
    mPosition = position;
    //transform position by current modelview matrix
    glm::vec4 pos(position);
    pos = gRender.getModelviewMatrix() * pos;
    mPosition.set(glm::value_ptr(pos));
}

void LLLightState::setConstantAttenuation(const F32& atten)
{
    if (mConstantAtten != atten)
    {
        mConstantAtten = atten;
        ++gRender.mLightHash;
    }
}

void LLLightState::setLinearAttenuation(const F32& atten)
{
    if (mLinearAtten != atten)
    {
        ++gRender.mLightHash;
        mLinearAtten = atten;
    }
}

void LLLightState::setQuadraticAttenuation(const F32& atten)
{
    if (mQuadraticAtten != atten)
    {
        ++gRender.mLightHash;
        mQuadraticAtten = atten;
    }
}

void LLLightState::setSpotExponent(const F32& exponent)
{
    if (mSpotExponent != exponent)
    {
        ++gRender.mLightHash;
        mSpotExponent = exponent;
    }
}

void LLLightState::setSpotCutoff(const F32& cutoff)
{
    if (mSpotCutoff != cutoff)
    {
        ++gRender.mLightHash;
        mSpotCutoff = cutoff;
    }
}

void LLLightState::setSpotDirection(const LLVector3& direction)
{
    //always set direction because modelview matrix may have changed
    ++gRender.mLightHash;

    //transform direction by current modelview matrix
    glm::vec3 dir(direction);
    const glm::mat3 mat(gRender.getModelviewMatrix());
    dir = mat * dir;

    mSpotDirection.set(glm::value_ptr(dir));
}

LLRender::LLRender()
  : mDirty(false),
    mCount(0),
    mMode(LLRender::TRIANGLES),
    mLineWidth(1.f), // <FS> Line width OGL core profile fix by Rye Mutt
    // <FS:Ansariel> Don't ignore OpenGL max line width
    mMaxLineWidthSmooth(1.f),
    mMaxLineWidthAliased(1.f)
    // </FS:Ansariel>
{
    for (U32 i = 0; i < LL_NUM_TEXTURE_LAYERS; i++)
    {
        mTexUnits[i].mIndex = i;
    }

    for (U32 i = 0; i < LL_NUM_LIGHT_UNITS; ++i)
    {
        mLightState[i].mIndex = i;
    }

    for (U32 i = 0; i < 4; i++)
    {
        mCurrColorMask[i] = true;
    }

    mCurrBlendColorSFactor = BF_UNDEF;
    mCurrBlendAlphaSFactor = BF_UNDEF;
    mCurrBlendColorDFactor = BF_UNDEF;
    mCurrBlendAlphaDFactor = BF_UNDEF;


    for (U32 i = 0; i < NUM_MATRIX_MODES; ++i)
    {
        for (U32 j = 0; j < LL_MATRIX_STACK_DEPTH; ++j)
        {
            mMatrix[i][j] = glm::identity<glm::mat4>();
        }
        mMatIdx[i] = 0;
        mMatHash[i] = 0;
        mCurMatHash[i] = 0xFFFFFFFF;
    }

    mLightHash = 0;
}

LLRender::~LLRender()
{
    shutdown();
}

bool LLRender::init(bool needs_vertex_buffer)
{
    // <FS> the worker threads' form (init(false): the image thread, the render work queue) has no pipeline state to start: the context's state belongs to the main producer, so the blend and cull defaults
    // were dropped there and logged (VkState, once each in every run)
    if (needs_vertex_buffer)
    {
        gRender.setSceneBlendType(LLRender::BT_ALPHA);
    }
    gRender.setAmbientLightColor(LLColor4::black);

    if (needs_vertex_buffer)
    {
        RKVkState::setCullFace(RKRenderState::CullFace::Back);
    }

    // necessary for reflection maps

    if (needs_vertex_buffer)
    {
        initVertexBuffer();
    }

    // <FS:Ansariel> Don't ignore OpenGL max line width
    mMaxLineWidthAliased = RKVk::Context::instance().getCaps().mLineWidthRange[1];
    mMaxLineWidthSmooth = mMaxLineWidthAliased;
    // </FS:Ansariel>

    return true;
}

void LLRender::initVertexBuffer()
{
    llassert_always(mBuffer.isNull()) ;
    mBuffer = new LLVertexBuffer(immediate_mask);
    // <FS:Ansariel> Warn in case of allocation failure
    //mBuffer->allocateBuffer(4096, 0);
    if (!mBuffer->allocateBuffer(4096, 0))
    {
        // If this doesn't work, we're knee-deep in trouble!
        LL_WARNS() << "Failed to allocate Vertex Buffer for common rendering" << LL_ENDL;
    }
    mBuffer->getVertexStrider(mVerticesp);
    mBuffer->getTexCoord0Strider(mTexcoordsp);
    mBuffer->getColorStrider(mColorsp);
}

void LLRender::resetVertexBuffer()
{
    mBuffer = NULL;
}

void LLRender::shutdown()
{
    resetVertexBuffer();
}

void LLRender::refreshState(void)
{
    mDirty = true;

    for (U32 i = 0; i < mTexUnits.size(); i++)
    {
        mTexUnits[i].refreshState();
    }

    setColorMask(mCurrColorMask[0], mCurrColorMask[1], mCurrColorMask[2], mCurrColorMask[3]);

    flush();

    mDirty = false;
}

void LLRender::setAlphaLights(const F32* rows, S32 count, const F32* projection)
{
    count = count < 0 ? -1 : llmin(count, kAlphaLightMax);
    const size_t bytes = sizeof(F32) * 12 * (size_t)llmax(count, 0);
    F32 proj[4] = {};
    if (projection && count > 0 && projection[15] == 0.f)
    {
        proj[0] = projection[0]; proj[1] = projection[5]; proj[2] = projection[8]; proj[3] = projection[9];
    }
    if (count != mAlphaLightCount || (bytes && memcmp(rows, mAlphaLights, bytes) != 0) || memcmp(proj, mAlphaGridProj, sizeof(proj)) != 0)
    {
        memcpy(mAlphaGridProj, proj, sizeof(proj));
        if (proj[0] != 0.f)
        {
            buildAlphaGrid(rows, count);
        }
        if (bytes)
        {
            memcpy(mAlphaLights, rows, bytes);
        }
        mAlphaLightCount = count;
        ++mAlphaLightStamp;
    }
}

// <RK> every lamp (a sphere in view space) into the screen tiles and depth bands it can reach, by the same sums the shader uses (alpha_pass.inc)
void LLRender::buildAlphaGrid(const F32* rows, S32 count)
{
    static U32 tiles[kGridX * kGridY][2];
    static U32 bands[kGridZ][2];
    memset(tiles, 0, sizeof(tiles));
    memset(bands, 0, sizeof(bands));
    const F32 p00 = mAlphaGridProj[0], p11 = mAlphaGridProj[1], p20 = mAlphaGridProj[2], p21 = mAlphaGridProj[3];
    auto band_of = [](F32 depth) { return llclamp((S32)(log2f(llmax(depth, 0.5f) * 2.f) * 3.2f), 0, (S32)kGridZ - 1); };
    for (S32 i = 0; i < count; ++i)
    {
        const F32* light = rows + 12 * i;
        const F32 depth = -light[2], radius = light[3];
        const U32 word = (U32)i >> 5, bit = 1u << (i & 31);
        if (depth + radius <= 0.f)
        {
            continue;       // behind the camera
        }
        for (S32 z = band_of(depth - radius), z_end = band_of(depth + radius); z <= z_end; ++z)
        {
            bands[z][word] |= bit;
        }
        S32 x0 = 0, x1 = kGridX - 1, y0 = 0, y1 = kGridY - 1;
        if (depth - radius > 0.2f)      // (a lamp that reaches the camera plane is in every tile)
        {
            F32 low_x = 1e9f, high_x = -1e9f, low_y = 1e9f, high_y = -1e9f;
            for (S32 k = 0; k < 4; ++k)
            {
                const F32 side = (k & 1) ? radius : -radius, at = (k & 2) ? depth + radius : depth - radius;
                const F32 x = p00 * (light[0] + side) / at - p20, y = p11 * (light[1] + side) / at - p21;
                low_x = llmin(low_x, x); high_x = llmax(high_x, x);
                low_y = llmin(low_y, y); high_y = llmax(high_y, y);
            }
            if (high_x < -1.f || low_x > 1.f || high_y < -1.f || low_y > 1.f)
            {
                continue;       // off the screen
            }
            x0 = llclamp((S32)floorf((low_x * 0.5f + 0.5f) * kGridX), 0, (S32)kGridX - 1);
            x1 = llclamp((S32)floorf((high_x * 0.5f + 0.5f) * kGridX), 0, (S32)kGridX - 1);
            y0 = llclamp((S32)floorf((low_y * 0.5f + 0.5f) * kGridY), 0, (S32)kGridY - 1);
            y1 = llclamp((S32)floorf((high_y * 0.5f + 0.5f) * kGridY), 0, (S32)kGridY - 1);
        }
        for (S32 y = y0; y <= y1; ++y)
        {
            for (S32 x = x0; x <= x1; ++x)
            {
                tiles[y * kGridX + x][word] |= bit;
            }
        }
    }
    static_assert(sizeof(tiles) + sizeof(bands) == sizeof(F32) * 4 * kGridVectors, "lamp grid layout");
    memcpy(mAlphaGrid, tiles, sizeof(tiles));
    memcpy(mAlphaGrid + kGridX * kGridY * 2, bands, sizeof(bands));
    static U32 s_built = 0;
    if ((++s_built % 600) == 1)
    {
        U64 held = 0;
        for (const auto& t : tiles)
        {
            for (U32 w : t)
            {
                for (U32 v = w; v; v &= v - 1)
                {
                    ++held;
                }
            }
        }
        RK_DIAG("LampGrid") << "see-through lamp grid " << s_built << ": " << count << " lamps in the view, " << (F32)held / (F32)(kGridX * kGridY) << " a screen tile on average (before the depth bands)" << LL_ENDL;
    }
}

void LLRender::syncLightState()
{
    RKShaderProgram *shader = RKShaderProgram::sCurBoundShaderPtr;

    if (!shader)
    {
        return;
    }

    if (shader->mAlphaLightStamp != mAlphaLightStamp)
    {   // <FS> shaders family 2: the light list of the transparent surfaces (only the programs that declare it)
        static const LLStaticHashedString alpha_lights("alpha_lights");
        static const LLStaticHashedString alpha_light_count("alpha_light_count");
        if (shader->mHasAlphaLights < 0)
        {
            shader->mHasAlphaLights = shader->getUniformLocation(alpha_light_count) >= 0 ? 1 : 0;
        }
        if (shader->mHasAlphaLights == 1)
        {
            shader->uniform1i(alpha_light_count, mAlphaLightCount);
            if (mAlphaLightCount > 0)
            {
                shader->uniform4fv(alpha_lights, (U32)mAlphaLightCount * 3, mAlphaLights);
            }
            static const LLStaticHashedString alpha_grid_proj("alpha_grid_proj");
            static const LLStaticHashedString alpha_light_grid("alpha_light_grid");
            shader->uniform4fv(alpha_grid_proj, 1, mAlphaGridProj);
            if (mAlphaGridProj[0] != 0.f)
            {
                shader->uniform4fv(alpha_light_grid, (U32)kGridVectors, mAlphaGrid);
            }
        }
        shader->mAlphaLightStamp = mAlphaLightStamp;
    }

    static const bool light_log = getenv("RK_VK_LIGHTLOG") != nullptr;
    if (light_log)
    {   // diagnostic: the light state a program is given (and whether it is uploaded at all): one line when the lit slots differ from the last line of this program, or every 300 calls
        static std::map<const RKShaderProgram*, std::pair<std::string, U32>> last;
        std::string sig;
        char buf[160];
        for (U32 i = 1; i < LL_NUM_LIGHT_UNITS; ++i)
        {
            const LLLightState* l = &mLightState[i];
            snprintf(buf, sizeof(buf), " [%u d=%.2f,%.2f,%.2f z=%.0f w=%.2f]", i, l->mDiffuse.mV[0], l->mDiffuse.mV[1], l->mDiffuse.mV[2], l->mSpecular.mV[2], l->mSpecular.mV[3]);
            sig += buf;
        }
        auto& e = last[shader];
        if (e.first != sig || ++e.second >= 300)
        {
            e.first = sig;
            e.second = 0;
            LL_INFOS("LightLog") << "LIGHTLOG frame " << LLFrameTimer::getFrameCount() << " prog " << shader->getName() << (shader->mLightHash != mLightHash ? " UPLOAD" : " same-hash") << sig << LL_ENDL;
        }
    }
    if (shader->mLightHash != mLightHash)
    {
        shader->mLightHash = mLightHash;

        LLVector4 position[LL_NUM_LIGHT_UNITS];
        LLVector3 direction[LL_NUM_LIGHT_UNITS];
        LLVector4 attenuation[LL_NUM_LIGHT_UNITS];
        LLVector3 diffuse[LL_NUM_LIGHT_UNITS];
        LLVector3 diffuse_b[LL_NUM_LIGHT_UNITS];
        bool      sun_primary[LL_NUM_LIGHT_UNITS];
        LLVector2 size[LL_NUM_LIGHT_UNITS];

        for (U32 i = 0; i < LL_NUM_LIGHT_UNITS; i++)
        {
            LLLightState *light = &mLightState[i];

            position[i]  = light->mPosition;
            direction[i] = light->mSpotDirection;
            attenuation[i].set(light->mLinearAtten, light->mQuadraticAtten, light->mSpecular.mV[2], light->mSpecular.mV[3]);
            diffuse[i].set(light->mDiffuse.mV);
            diffuse_b[i].set(light->mDiffuseB.mV);
            sun_primary[i] = light->mSunIsPrimary;
            size[i].set(light->mSize, light->mFalloff);
        }

        shader->uniform4fv(LLShaderMgr::LIGHT_POSITION, LL_NUM_LIGHT_UNITS, position[0].mV);
        shader->uniform3fv(LLShaderMgr::LIGHT_DIRECTION, LL_NUM_LIGHT_UNITS, direction[0].mV);
        shader->uniform4fv(LLShaderMgr::LIGHT_ATTENUATION, LL_NUM_LIGHT_UNITS, attenuation[0].mV);
        shader->uniform2fv(LLShaderMgr::LIGHT_DEFERRED_ATTENUATION, LL_NUM_LIGHT_UNITS, size[0].mV);
        shader->uniform3fv(LLShaderMgr::LIGHT_DIFFUSE, LL_NUM_LIGHT_UNITS, diffuse[0].mV);
        shader->uniform3fv(LLShaderMgr::LIGHT_AMBIENT, 1, mAmbientLightColor.mV);
        shader->uniform1i(LLShaderMgr::SUN_UP_FACTOR, sun_primary[0] ? 1 : 0);

        if (sClassicMode)
        {
            shader->uniform3fv(LLShaderMgr::AMBIENT, 1, mAmbientLightColor.mV);
            shader->uniform3fv(LLShaderMgr::SUNLIGHT_COLOR, 1, diffuse[0].mV);
            shader->uniform3fv(LLShaderMgr::MOONLIGHT_COLOR, 1, diffuse_b[0].mV);
        }
    }
}

void LLRender::syncMatrices()
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_SYNC_MATRICES);
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DISPLAY;

    static const U32 name[] =
    {
        LLShaderMgr::MODELVIEW_MATRIX,
        LLShaderMgr::PROJECTION_MATRIX,
        LLShaderMgr::TEXTURE_MATRIX0,
        LLShaderMgr::TEXTURE_MATRIX1,
        LLShaderMgr::TEXTURE_MATRIX2,
        LLShaderMgr::TEXTURE_MATRIX3,
    };

    RKShaderProgram* shader = RKShaderProgram::sCurBoundShaderPtr;
    if (shader && shader->mMatEpoch != sSegmentEpoch)
    {
        // <FS> a UI segment was recorded or replayed since: what this shader was given is unknown, send the matrices again
        for (U32 k = 0; k < NUM_MATRIX_MODES; ++k)
        {
            shader->mMatHash[k] = 0xFFFFFFFF;
        }
        shader->mMatEpoch = sSegmentEpoch;
    }

    static glm::mat4 cached_mvp;
    static glm::mat4 cached_inv_mdv;
    static U32 cached_inv_hash = 0xFFFFFFFF;    // <FS> modelview hash cached_inv_mdv was computed for
    static U32 cached_mvp_mdv_hash = 0xFFFFFFFF;
    static U32 cached_mvp_proj_hash = 0xFFFFFFFF;

    static glm::mat4 cached_normal;
    static U32 cached_normal_hash = 0xFFFFFFFF;

    if (shader)
    {
        bool mvp_done = false;

        U32 i = MM_MODELVIEW;
        if (mMatHash[MM_MODELVIEW] != shader->mMatHash[MM_MODELVIEW])
        { //update modelview, normal, and MVP
            const glm::mat4& mat = mMatrix[MM_MODELVIEW][mMatIdx[MM_MODELVIEW]];

            // <FS> only invert the modelview matrix when the bound shader actually uses the inverse or the normal matrix
            const S32 normal_loc = shader->getUniformLocation(LLShaderMgr::NORMAL_MATRIX);
            const S32 inv_mdv_loc = shader->getUniformLocation(LLShaderMgr::INVERSE_MODELVIEW_MATRIX);
            if ((normal_loc > -1 || inv_mdv_loc > -1) && cached_inv_hash != mMatHash[MM_MODELVIEW])
            {
                cached_inv_mdv = glm::inverse(mat);
                cached_inv_hash = mMatHash[MM_MODELVIEW];
            }
            // </FS>

            shader->uniformMatrix4fv(name[MM_MODELVIEW], 1, false, glm::value_ptr(mat));
            shader->mMatHash[MM_MODELVIEW] = mMatHash[MM_MODELVIEW];

            //update normal matrix
            S32 loc = normal_loc;
            if (loc > -1)
            {
                if (cached_normal_hash != mMatHash[i])
                {
                    cached_normal = glm::transpose(cached_inv_mdv);
                    cached_normal_hash = mMatHash[i];
                }

                auto norm = glm::value_ptr(cached_normal);

                F32 norm_mat[] =
                {
                    norm[0], norm[1], norm[2],
                    norm[4], norm[5], norm[6],
                    norm[8], norm[9], norm[10]
                };

                shader->uniformMatrix3fv(LLShaderMgr::NORMAL_MATRIX, 1, false, norm_mat);
            }

            if (inv_mdv_loc > -1)
            {
                shader->uniformMatrix4fv(LLShaderMgr::INVERSE_MODELVIEW_MATRIX, 1, false, glm::value_ptr(cached_inv_mdv));
            }

            //update MVP matrix
            mvp_done = true;
            loc = shader->getUniformLocation(LLShaderMgr::MODELVIEW_PROJECTION_MATRIX);
            if (loc > -1)
            {
                U32 proj = MM_PROJECTION;

                if (cached_mvp_mdv_hash != mMatHash[i] || cached_mvp_proj_hash != mMatHash[MM_PROJECTION])
                {
                    cached_mvp = mat;
                    cached_mvp = getShaderProjectionMatrix() * cached_mvp;
                    cached_mvp_mdv_hash = mMatHash[i];
                    cached_mvp_proj_hash = mMatHash[MM_PROJECTION];
                }

                shader->uniformMatrix4fv(LLShaderMgr::MODELVIEW_PROJECTION_MATRIX, 1, false, glm::value_ptr(cached_mvp));
            }
        }

        i = MM_PROJECTION;
        if (mMatHash[MM_PROJECTION] != shader->mMatHash[MM_PROJECTION])
        { //update projection matrix, normal, and MVP
            const glm::mat4& mat = getShaderProjectionMatrix();

            // GZ: This was previously disabled seemingly due to a bug involving the deferred renderer's regular pushing and popping of mats.
            // We're reenabling this and cleaning up the code around that - that would've been the appropriate course initially.
            // Anything beyond the standard proj and inv proj mats are special cases.  Please setup special uniforms accordingly in the future.
            if (shader->getUniformLocation(LLShaderMgr::INVERSE_PROJECTION_MATRIX) > -1)       // <FS> (was a bare truthiness test: a uniform at location 0, the first one of a program, was never written)
            {
                glm::mat4 inv_proj = glm::inverse(mat);
                shader->uniformMatrix4fv(LLShaderMgr::INVERSE_PROJECTION_MATRIX, 1, false, glm::value_ptr(inv_proj));
            }

            // Used by some full screen effects - such as full screen lights, glow, etc.
            if (shader->getUniformLocation(LLShaderMgr::IDENTITY_MATRIX) > -1)       // <FS> (was a bare truthiness test: a uniform at location 0, the first one of a program, was never written)
            {
                shader->uniformMatrix4fv(LLShaderMgr::IDENTITY_MATRIX, 1, false, glm::value_ptr(glm::identity<glm::mat4>()));
            }

            shader->uniformMatrix4fv(name[MM_PROJECTION], 1, false, glm::value_ptr(mat));
            shader->mMatHash[MM_PROJECTION] = mMatHash[MM_PROJECTION];

            if (!mvp_done)
            {
                //update MVP matrix
                S32 loc = shader->getUniformLocation(LLShaderMgr::MODELVIEW_PROJECTION_MATRIX);
                if (loc > -1)
                {
                    if (cached_mvp_mdv_hash != mMatHash[MM_PROJECTION] || cached_mvp_proj_hash != mMatHash[MM_PROJECTION])
                    {
                        U32 mdv = MM_MODELVIEW;
                        cached_mvp = mat;
                        cached_mvp *= mMatrix[mdv][mMatIdx[mdv]];
                        cached_mvp_mdv_hash = mMatHash[MM_MODELVIEW];
                        cached_mvp_proj_hash = mMatHash[MM_PROJECTION];
                    }

                    shader->uniformMatrix4fv(LLShaderMgr::MODELVIEW_PROJECTION_MATRIX, 1, false, glm::value_ptr(cached_mvp));
                }
            }
        }

        for (i = MM_TEXTURE0; i < NUM_MATRIX_MODES; ++i)
        {
            if (mMatHash[i] != shader->mMatHash[i])
            {
                const F32* texture_matrix = glm::value_ptr(mMatrix[i][mMatIdx[i]]);
                if (RKVkTexAnim::isParams(texture_matrix))
                {
                    // <FS> a texture animation's matrix slot holds its parameters (rkvktexanim.h): a program that is not a pull program gets the matrix they give now
                    F32 evaluated[16];
                    RKVkTexAnim::evaluateNow(texture_matrix, evaluated);
                    shader->uniformMatrix4fv(name[i], 1, false, evaluated);
                }
                else
                {
                    shader->uniformMatrix4fv(name[i], 1, false, texture_matrix);
                }
                shader->mMatHash[i] = mMatHash[i];
            }
        }


        if (shader->mFeatures.hasLighting || shader->mFeatures.calculatesLighting || shader->mFeatures.calculatesAtmospherics)
        { //also sync light state
            syncLightState();
        }
    }
}

void LLRender::translateOf(eMatrixMode mode, const glm::vec3& v)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_XFORM);
    flush();

    {
        mMatrix[mode][mMatIdx[mode]] = glm::translate(mMatrix[mode][mMatIdx[mode]], v);
        mMatHash[mode]++;
    }
}

void LLRender::scaleOf(eMatrixMode mode, const glm::vec3& v)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_XFORM);
    flush();

    {
        mMatrix[mode][mMatIdx[mode]] = glm::scale(mMatrix[mode][mMatIdx[mode]], v);
        mMatHash[mode]++;
    }
}

void LLRender::orthoOf(eMatrixMode mode, F32 left, F32 right, F32 bottom, F32 top, F32 zNear, F32 zFar)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_LOAD);
    flush();

    {
        mMatrix[mode][mMatIdx[mode]] *= glm::ortho(left, right, bottom, top, zNear, zFar);
        mMatHash[mode]++;
    }
}

void LLRender::rotateOf(eMatrixMode mode, F32 degrees, const glm::vec3& axis)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_XFORM);
    flush();

    {
        mMatrix[mode][mMatIdx[mode]] = glm::rotate(mMatrix[mode][mMatIdx[mode]], glm::radians(degrees), axis);
        mMatHash[mode]++;
    }
}

void LLRender::pushMatrixOf(eMatrixMode mode)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_STACK);
    flush();

    {
        if (mMatIdx[mode] < LL_MATRIX_STACK_DEPTH-1)
        {
            mMatrix[mode][mMatIdx[mode]+1] = mMatrix[mode][mMatIdx[mode]];
            ++mMatIdx[mode];
        }
        else
        {
            LL_WARNS() << "Matrix stack overflow." << LL_ENDL;
        }
    }
}

void LLRender::popMatrixOf(eMatrixMode mode)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_STACK);
    flush();
    {
        if (mMatIdx[mode] > 0)
        {
            --mMatIdx[mode];
            mMatHash[mode]++;
        }
        else
        {
            LL_WARNS() << "Matrix stack underflow." << LL_ENDL;
        }
    }
}

void LLRender::setMatrixOf(eMatrixMode mode, const glm::mat4& m)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_LOAD);
    flush();
    {
        mMatrix[mode][mMatIdx[mode]] = m;
        mMatHash[mode]++;
    }
}

void LLRender::multMatrixOf(eMatrixMode mode, const glm::mat4& m)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_LOAD);
    flush();
    {
        mMatrix[mode][mMatIdx[mode]] *= m;
        mMatHash[mode]++;
    }
}

void LLRender::loadIdentityOf(eMatrixMode mode)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_MATRIX_LOAD);
    flush();

    {
        llassert_always(mode < NUM_MATRIX_MODES) ;

        mMatrix[mode][mMatIdx[mode]] = glm::identity<glm::mat4>();
        mMatHash[mode]++;
    }
}

const glm::mat4& LLRender::getModelviewMatrix()
{
    return mMatrix[MM_MODELVIEW][mMatIdx[MM_MODELVIEW]];
}

const glm::mat4& LLRender::getProjectionMatrix()
{
    return mMatrix[MM_PROJECTION][mMatIdx[MM_PROJECTION]];
}

bool LLRender::sStandardClipZ = false;

void LLRender::setStandardClipZ(bool on)
{
    if (on != sStandardClipZ)
    {
        sStandardClipZ = on;
        ++mMatHash[MM_PROJECTION];      // (every program gets the projection, its inverse and the products again)
    }
}

// the GL projection P (clip z between -w and w, 0 at the near plane in the depth buffer) as the reversed Vulkan one: z' = (w - z) / 2 is 1 at the near plane and 0 at the far plane (a row operation, in double:
// for a perspective matrix the entries of the new row are n / (f - n) and f n / (f - n)). Its inverse is the inverse of the matrix the shaders get, as the unprojection needs.
const glm::mat4& LLRender::getShaderProjectionMatrix()
{
    const glm::mat4& p = mMatrix[MM_PROJECTION][mMatIdx[MM_PROJECTION]];
    if (sStandardClipZ)
    {
        return p;
    }
    static glm::mat4 reversed;
    static U32 reversed_hash = 0xFFFFFFFF;
    if (reversed_hash != mMatHash[MM_PROJECTION] || reversed[3][3] != p[3][3] || reversed[0][0] != p[0][0])
    {
        reversed = p;
        for (int c = 0; c < 4; ++c)
        {
            reversed[c][2] = (F32)(((double)p[c][3] - (double)p[c][2]) * 0.5);
        }
        reversed_hash = mMatHash[MM_PROJECTION];
    }
    return reversed;
}

void LLRender::translateUI(F32 x, F32 y, F32 z)
{
    if (mUIOffset.empty())
    {
        LL_ERRS() << "Need to push a UI translation frame before offsetting" << LL_ENDL;
    }

    mUIOffset.back().add(LLVector4a(x, y, z));
}

void LLRender::scaleUI(F32 x, F32 y, F32 z)
{
    if (mUIScale.empty())
    {
        LL_ERRS() << "Need to push a UI transformation frame before scaling." << LL_ENDL;
    }

    mUIScale.back().mul(LLVector4a(x, y, z));
}

void LLRender::pushUIMatrix()
{
    if (mUIOffset.empty())
    {
        mUIOffset.emplace_back(0.f);
    }
    else
    {
        mUIOffset.push_back(mUIOffset.back());
    }

    if (mUIScale.empty())
    {
        mUIScale.emplace_back(1.f);
    }
    else
    {
        mUIScale.push_back(mUIScale.back());
    }
}

void LLRender::popUIMatrix()
{
    if (mUIOffset.empty())
    {
        LL_ERRS() << "UI offset stack blown." << LL_ENDL;
    }
    mUIOffset.pop_back();
    mUIScale.pop_back();
}

LLVector3 LLRender::getUITranslation()
{
    if (mUIOffset.empty())
    {
        return LLVector3::zero;
    }

    return LLVector3(mUIOffset.back().getF32ptr());
}

LLVector3 LLRender::getUIScale()
{
    if (mUIScale.empty())
    {
        return LLVector3::all_one;
    }

    return LLVector3(mUIScale.back().getF32ptr());
}


void LLRender::loadUIIdentity()
{
    if (mUIOffset.empty())
    {
        LL_ERRS() << "Need to push UI translation frame before clearing offset." << LL_ENDL;
    }

    mUIOffset.back().clear();
    mUIScale.back().splat(1);
}

void LLRender::setColorMask(bool writeColor, bool writeAlpha)
{
    setColorMask(writeColor, writeColor, writeColor, writeAlpha);
}

void LLRender::setColorMask(bool writeColorR, bool writeColorG, bool writeColorB, bool writeAlpha)
{
    flush();

    if (mCurrColorMask[0] != writeColorR ||
        mCurrColorMask[1] != writeColorG ||
        mCurrColorMask[2] != writeColorB ||
        mCurrColorMask[3] != writeAlpha)
    {
        mCurrColorMask[0] = writeColorR;
        mCurrColorMask[1] = writeColorG;
        mCurrColorMask[2] = writeColorB;
        mCurrColorMask[3] = writeAlpha;

        RKVkState::setColorMask(writeColorR, writeColorG, writeColorB, writeAlpha);
    }
}

void LLRender::clearBuffers(ClearBits mask)
{
    RKVkTarget::clear(hasBits(mask, ClearBits::Color), hasBits(mask, ClearBits::Depth), mClearColor);
}

void LLRender::setClearColor(F32 r, F32 g, F32 b, F32 a)
{
    mClearColor[0] = r; mClearColor[1] = g; mClearColor[2] = b; mClearColor[3] = a;
}

void LLRender::setViewport(S32 x, S32 y, S32 width, S32 height)
{
    RKVkState::setViewport(x, y, width, height);
}

void LLRender::setCullFace(RKRenderState::CullFace face)
{
    RKVkState::setCullFace(face);
}

void LLRender::setPolygonOffset(F32 factor, F32 units)
{
    RKVkState::setPolygonOffset(factor, units);
}

void LLRender::setPolygonMode(RKRenderState::PolygonMode mode)
{
    RKVkState::setPolygonMode(mode);
}

void LLRender::setPointSize(F32 size)
{
    (void)size;         // nothing reads a point size
}

void LLRender::setStencilFunc(RKRenderState::CompareOp op, S32 ref, U32 mask)
{
    RKVkState::setStencilFunc(op, ref, mask);
}

void LLRender::setStencilOp(RKRenderState::StencilOp sfail, RKRenderState::StencilOp dpfail, RKRenderState::StencilOp dppass)
{
    RKVkState::setStencilOp(sfail, dpfail, dppass);
}

void LLRender::setStencilMask(U32 mask)
{
    RKVkState::setStencilMask(mask);
}

void LLRender::readPixels(S32 x, S32 y, S32 width, S32 height, PixelFormat format, ComponentType type, void* data, const char* file, int line)
{
    RKVkTarget::readPixels(LLRenderTarget::currentId(file, line), x, y, width, height, format, type, data, file, line);
}

std::shared_ptr<RKReadbackTicket> rk_read_pixels_async(S32 x, S32 y, S32 width, S32 height, PixelFormat format, ComponentType type, size_t bytes)
{
    return RKVkTarget::readPixelsAsync(LLRenderTarget::currentId(__FILE__, __LINE__), x, y, width, height, format, type, bytes, __FILE__, __LINE__);
}

void LLRender::genQueries(S32 count, U32* ids)
{
    RKVkQuery::create(count, ids);
}

void LLRender::deleteQueries(S32 count, const U32* ids)
{
    RKVkQuery::destroy(count, ids);
}

void LLRender::beginQuery(QueryKind kind, U32 id)
{
    RKVkQuery::begin((RKVkQuery::Kind)kind, id);
}

void LLRender::endQuery(QueryKind kind)
{
    RKVkQuery::end((RKVkQuery::Kind)kind);
}

bool LLRender::queryReady(U32 id)
{
    return RKVkQuery::ready(id);
}

U64 LLRender::queryResult(U32 id)
{
    return RKVkQuery::result(id);
}

void LLRender::genBuffers(S32 count, U32* ids)
{
    RKVkBuf::create(count, ids);
}

void LLRender::deleteBuffers(S32 count, const U32* ids)
{
    RKVkBuf::destroy(count, ids);
}

void LLRender::bufferData(U32 buffer, BufferKind kind, S64 size, const void* data)
{
    RKVkBuf::setData(buffer, kind, size, data);
}

void LLRender::bindUniformBlock(U32 binding, U32 id)
{
    RKVkBuf::bindUniformBlock(binding, id);
}

void LLRender::copyTexSubImage2D(U32 texture, TextureTarget target, S32 level, S32 xoffset, S32 yoffset, S32 x, S32 y, S32 width, S32 height, const LLRenderTarget* source)
{
    RKVkTex::copySubImage(texture, target, level, xoffset, yoffset, 0, x, y, width, height, LLRenderTarget::idOf(source));
}

void LLRender::copyTexSubImage3D(U32 texture, TextureTarget target, S32 level, S32 xoffset, S32 yoffset, S32 zoffset, S32 x, S32 y, S32 width, S32 height, const LLRenderTarget* source)
{
    RKVkTex::copySubImage(texture, target, level, xoffset, yoffset, zoffset, x, y, width, height, LLRenderTarget::idOf(source));
}

void LLRender::generateMipmap(U32 texture)
{
    RKVkTex::generateMipmap(texture);
}

void LLRender::setTexFilter(U32 texture, bool mag, TextureFilter filter)
{
    RKVkTex::set(texture, mag ? RKVkFormat::setMagFilter(filter) : RKVkFormat::setMinFilter(filter));
}

void LLRender::setTexWrap(U32 texture, TextureWrap s, TextureWrap t)
{
    const RKVkFormat::Setting settings[2] = { RKVkFormat::setWrapS(s), RKVkFormat::setWrapT(t) };
    RKVkTex::params(texture, settings, 2);
}

void LLRender::setTexCompare(U32 texture, bool on, RKRenderState::CompareOp func)
{
    if (on)
    {
        const RKVkFormat::Setting settings[2] = { RKVkFormat::setCompareMode(true), RKVkFormat::setCompareFunc(func) };
        RKVkTex::params(texture, settings, 2);
    }
    else
    {
        RKVkTex::set(texture, RKVkFormat::setCompareMode(false));
    }
}

void LLRender::texImage2D(U32 texture, TextureTarget target, S32 level, TexelFormat internal_format, S32 width, S32 height, PixelFormat format, ComponentType type, const void* data, const char* file, int line)
{
    RKVkTex::image2D(texture, target, level, internal_format, width, height, format, type, data, file, line);
}

void LLRender::bindTextureSlot(S32 unit, U32 id)
{
    if (unit >= 0 && unit < (S32)LL_NUM_TEXTURE_LAYERS)
    {
        sSlotId[unit] = id;
        sSlotWriter[unit] = "bindTextureSlot";
    }
    RKVkTex::bindSlot(unit, id);
}

void LLRender::deleteTextures(S32 count, const U32* ids)
{
    RKVkTex::destroy(count, ids);
}

void LLRender::setScissor(S32 x, S32 y, S32 width, S32 height)
{
    RKVkState::setScissor(x, y, width, height);
}

void LLRender::getTexLevelParameteriv(U32 texture, TextureTarget target, S32 level, LevelQuery query, S32* result)
{
    *result = RKVkTex::levelParameter(texture, target, level, query);
}

void LLRender::getTexImage(U32 texture, TextureTarget target, S32 level, PixelFormat format, ComponentType type, void* pixels, const char* file, int line)
{
    RKVkTex::getImage(texture, target, level, format, type, pixels, file, line);
}

void LLRender::setSceneBlendType(eBlendType type)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_BLEND);
    switch (type)
    {
        case BT_ALPHA:
            blendFunc(BF_SOURCE_ALPHA, BF_ONE_MINUS_SOURCE_ALPHA);
            break;
        case BT_ADD:
            blendFunc(BF_ONE, BF_ONE);
            break;
        case BT_ADD_WITH_ALPHA:
            blendFunc(BF_SOURCE_ALPHA, BF_ONE);
            break;
        case BT_MULT:
            blendFunc(BF_DEST_COLOR, BF_ZERO);
            break;
        case BT_MULT_ALPHA:
            blendFunc(BF_DEST_ALPHA, BF_ZERO);
            break;
        case BT_MULT_X2:
            blendFunc(BF_DEST_COLOR, BF_SOURCE_COLOR);
            break;
        case BT_REPLACE:
            blendFunc(BF_ONE, BF_ZERO);
            break;
        default:
            LL_ERRS() << "Unknown Scene Blend Type: " << type << LL_ENDL;
            break;
    }
}

void LLRender::blendFunc(eBlendFactor sfactor, eBlendFactor dfactor)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_BLEND);
    llassert(sfactor < BF_UNDEF);
    llassert(dfactor < BF_UNDEF);
    if (mCurrBlendColorSFactor != sfactor || mCurrBlendColorDFactor != dfactor ||
        mCurrBlendAlphaSFactor != sfactor || mCurrBlendAlphaDFactor != dfactor)
    {
        mCurrBlendColorSFactor = sfactor;
        mCurrBlendAlphaSFactor = sfactor;
        mCurrBlendColorDFactor = dfactor;
        mCurrBlendAlphaDFactor = dfactor;
        flush();
        RKVkState::setBlendFunc(sBlendFactor[sfactor], sBlendFactor[dfactor], sBlendFactor[sfactor], sBlendFactor[dfactor]);
    }
}

void LLRender::blendFunc(eBlendFactor color_sfactor, eBlendFactor color_dfactor,
             eBlendFactor alpha_sfactor, eBlendFactor alpha_dfactor)
{
    RKVkAsync::FrontLap front_lap(RKVkAsync::FP_BLEND);
    llassert(color_sfactor < BF_UNDEF);
    llassert(color_dfactor < BF_UNDEF);
    llassert(alpha_sfactor < BF_UNDEF);
    llassert(alpha_dfactor < BF_UNDEF);

    if (mCurrBlendColorSFactor != color_sfactor || mCurrBlendColorDFactor != color_dfactor ||
        mCurrBlendAlphaSFactor != alpha_sfactor || mCurrBlendAlphaDFactor != alpha_dfactor)
    {
        mCurrBlendColorSFactor = color_sfactor;
        mCurrBlendAlphaSFactor = alpha_sfactor;
        mCurrBlendColorDFactor = color_dfactor;
        mCurrBlendAlphaDFactor = alpha_dfactor;
        flush();

        RKVkState::setBlendFunc(sBlendFactor[color_sfactor], sBlendFactor[color_dfactor],
                                sBlendFactor[alpha_sfactor], sBlendFactor[alpha_dfactor]);
    }
}

LLTexUnit* LLRender::getTexUnit(U32 index)
{
    if (index < mTexUnits.size())
    {
        return &mTexUnits[index];
    }
    else
    {
        LL_DEBUGS() << "Non-existing texture unit layer requested: " << index << LL_ENDL;
        return &mDummyTexUnit;
    }
}

LLLightState* LLRender::getLight(U32 index)
{
    if (index < mLightState.size())
    {
        return &mLightState[index];
    }

    return NULL;
}

void LLRender::setAmbientLightColor(const LLColor4& color)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_PIPELINE;
    if (color != mAmbientLightColor)
    {
        ++mLightHash;
        mAmbientLightColor = color;
    }
}

// <FS> Line width OGL core profile fix by Rye Mutt
void LLRender::setLineWidth(F32 line_width)
{
    if (line_width > 1.f)
    {
        line_width = llmin(line_width, mMaxLineWidthAliased);
    }
    if (mLineWidth != line_width || mDirty)
    {
        if (mMode == LLRender::LINES || mMode == LLRender::LINE_STRIP)
        {
            flush();
        }
        mLineWidth = line_width;
        RKVkState::setLineWidth(line_width);
    }
}
// </FS>


void LLRender::clearErrors()
{
}

void LLRender::beginList(std::list<LLVertexBufferData> *list)
{
    if (sBufferDataList)
    {
        LL_ERRS() << "beginList called while another list is open." << LL_ENDL;
    }
    llassert(RKShaderProgram::sCurBoundShaderPtr == &gUIProgram);
    flush();
    sBufferDataList = list;
}

void LLRender::endList()
{
    if (sBufferDataList)
    {
        flush();
        sBufferDataList = nullptr;
    }
    else
    {
        llassert(false); // endList called without an open list
    }
}

void LLRender::begin(const U32& mode)
{
    if (mode != mMode)
    {
        if (mMode == LLRender::LINES ||
            mMode == LLRender::TRIANGLES ||
            mMode == LLRender::POINTS)
        {
            flush();
        }
        else if (mCount != 0)
        {
            LL_ERRS() << "gRender.begin() called redundantly." << LL_ENDL;
        }

        mMode = mode;
    }
}

void LLRender::end()
{
    if (mCount == 0)
    {
        return;
        //IMM_ERRS << "GL begin and end called with no vertices specified." << LL_ENDL;
    }

    if ((mMode != LLRender::LINES &&
        mMode != LLRender::TRIANGLES &&
        mMode != LLRender::POINTS) ||
        mCount > 2048)
    {
        flush();
    }
}

// ---- F3.4a: RK_VK_TEXUNIT_VERIFY=1 -----------------------------------------------------------------------------------------------------------------------------------
// At every immediate-mode (scratch) draw: what would "an untextured batch (no texCoord call since the last flush) samples white from its own draw record" change?
//   A: untextured batch and unit 0 holds something that is not white  -> today this draw depends on an unbind that did not happen (the rule would change its picture: it would get white)
//   B: batch with texture coordinates and unit 0 holds white           -> the draw wants white and gets it by an explicit unbind today: needs LLTexUnit::bindWhite() once the unbinds go
// Reported every 600 frames (tag TexUnitVerify), by the shader that draws and the LLTexUnit function that last wrote unit 0.
namespace TexUnitVerify
{
static const bool sOn = []() { const char* e = getenv("RK_VK_TEXUNIT_VERIFY"); return e && e[0] == '1'; }();
struct Key { std::string mShader; std::string mWriter; char mKind; };
static std::map<std::string, U64> sCounts;
static U64 sBatches = 0, sUntextured = 0, sTextured = 0, sA = 0, sB = 0;
static U32 sLastReport = 0;

void note(bool has_texcoord, U32 count, const char* tex_file, int tex_line)
{
    if (!sOn)
    {
        return;
    }
    ++sBatches;
    const bool white = sSlotId[0] == LLTexUnit::sWhiteTexture;
    char kind = 0;
    if (!has_texcoord)
    {
        ++sUntextured;
        if (!white)
        {
            ++sA;
            kind = 'A';
        }
    }
    else
    {
        ++sTextured;
        if (white)
        {
            ++sB;
            kind = 'B';
        }
    }
    if (kind)
    {
        const char* writer = sSlotWriter[0] ? sSlotWriter[0] : "nobody";
        const std::string shader = RKShaderProgram::sCurBoundShaderPtr ? RKShaderProgram::sCurBoundShaderPtr->mName : std::string("?");
        std::string site;
        if (sSlotFile[0])
        {
            const char* base = strrchr(sSlotFile[0], '\\');
            site = std::string(" at ") + (base ? base + 1 : sSlotFile[0]) + ":" + std::to_string(sSlotLine[0]);
        }
        std::string tex_site;
        if (has_texcoord && tex_file)
        {
            const char* tb = strrchr(tex_file, '\\');
            tex_site = std::string(", first texCoord at ") + (tb ? tb + 1 : tex_file) + ":" + std::to_string(tex_line);
        }
        sCounts[std::string(1, kind) + " " + shader + tex_site + " / last write of unit 0 by " + writer + site + (kind == 'A' ? (" (texture " + std::to_string(sSlotId[0]) + ")") : std::string())] += 1;
    }
    (void)count;
    const U32 frame = LLFrameTimer::getFrameCount();
    if (frame - sLastReport >= 600)
    {
        if (sLastReport)
        {
            std::vector<std::pair<U64, std::string>> v;
            for (auto& e : sCounts)
            {
                v.push_back({ e.second, e.first });
            }
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            std::string lines;
            for (size_t i = 0; i < v.size() && i < 12; ++i)
            {
                lines += "\n   " + std::to_string(v[i].first) + "  " + v[i].second;
            }
            LL_INFOS("TexUnitVerify") << "immediate batches in " << (frame - sLastReport) << " frames: " << sBatches << " (untextured " << sUntextured << ", with texture coordinates " << sTextured
                << "); A (untextured, unit 0 not white) " << sA << ", B (textured, unit 0 white) " << sB << "; bindWhite over a unit that held another type (an unbind would have done nothing) " << sWhiteOverOtherType << lines << [&]() { std::string w; std::vector<std::pair<U64, std::string>> ws; for (auto& e : sWhiteOverSites) ws.push_back({ e.second, e.first }); std::sort(ws.begin(), ws.end(), [](const auto& a, const auto& b) { return a.first > b.first; }); for (size_t i = 0; i < ws.size() && i < 8; ++i) w += "\n   bindWhite over another type: " + std::to_string(ws[i].first) + "  " + ws[i].second; return w; }() << LL_ENDL;
        }
        sCounts.clear();
        sBatches = sUntextured = sTextured = sA = sB = 0;
        sLastReport = frame;
    }
}
}

void LLRender::flush()
{
    if (mCount <= 0)
    {
        if (sUiHashing)
        {
            ++sUiCensusCalls[9];
        }
        return;
    }
    LLRender::UiCensusScope ui_census(3);
    if (mCount > 0)
    {
        if (sUiHashing)
        {
            sUiCensusVerts += mCount;
        }
        LL_PROFILE_ZONE_SCOPED_CATEGORY_PIPELINE;
        RKVkAsync::FrontLap front_lap(RKVkAsync::FP_FLUSH);
        llassert_always(RKShaderProgram::sCurBoundShaderPtr != nullptr);

        if (!mUIOffset.empty())
        {
            sUICalls++;
            sUIVerts += mCount;
        }

        //store mCount in a local variable to avoid re-entrance (drawArrays may call flush)
        U32 count = mCount;

        if (mMode == LLRender::TRIANGLES)
        {
            if (mCount%3 != 0)
            {
            count -= (mCount % 3);
            LL_WARNS() << "Incomplete triangle requested." << LL_ENDL;
            }
        }

        if (mMode == LLRender::LINES)
        {
            if (mCount%2 != 0)
            {
                count -= (mCount % 2);
                LL_WARNS() << "Incomplete line requested." << LL_ENDL;
            }
        }

        mCount = 0;

        if (mBuffer)
        {

            LLVertexBuffer *vb;

            U32 attribute_mask = RKShaderProgram::sCurBoundShaderPtr->mAttributeMask;

            if (sBufferDataList)
            {
                // a list that is kept and drawn again later (the font cache): real vertex buffers
                vb = genBuffer(attribute_mask, count);
                sBufferDataList->emplace_back(
                    vb,
                    mMode,
                    count,
                    gRender.getTexUnit(0)->mCurrTexture,
                    mMatrix[MM_MODELVIEW][mMatIdx[MM_MODELVIEW]],
                    mMatrix[MM_PROJECTION][mMatIdx[MM_PROJECTION]],
                    mMatrix[MM_TEXTURE0][mMatIdx[MM_TEXTURE0]]
                    );
                drawBuffer(vb, mMode, count);
            }
            else
            {
                // F3.1: the vertices travel in the draw record (no vertex buffer, no hash cache): position always, texcoord and colour when the shader reads them
                static_assert((U32)RKVkAsync::SCRATCH_POSITION == (U32)LLVertexBuffer::MAP_VERTEX && (U32)RKVkAsync::SCRATCH_TEXCOORD0 == (U32)LLVertexBuffer::MAP_TEXCOORD0 &&
                              (U32)RKVkAsync::SCRATCH_COLOR == (U32)LLVertexBuffer::MAP_COLOR, "scratch attribute bits are the vertex buffer's");
                if (attribute_mask & ~immediate_mask)
                {
                    LL_WARNS_ONCE("Vulkan") << "immediate mode: the bound shader reads attributes (mask 0x" << std::hex << attribute_mask << std::dec << ") that immediate vertices do not have: they read the constant value" << LL_ENDL;
                }
                TexUnitVerify::note(mBatchHasTexCoord, count, mBatchTexFile, mBatchTexLine);
                if (sUiHashing)
                {
                    const U64 t0 = __rdtsc();
                    U64 h = sUiHashAccum;
                    h = uiMix(h, mVerticesp.get(), count * sizeof(LLVector4a));
                    h = uiMix(h, mTexcoordsp.get(), count * sizeof(LLVector2));
                    h = uiMix(h, mColorsp.get(), count * sizeof(LLColor4U));
                    h = uiMix(h, glm::value_ptr(matrixOf(MM_MODELVIEW)), sizeof(glm::mat4));
                    const U32 mode = (U32)mMode;
                    h = uiMix(h, &mode, sizeof(mode));
                    const auto tex = gRender.getTexUnit(0)->mCurrTexture;
                    h = uiMix(h, &tex, sizeof(tex));
                    sUiHashAccum = h;
                    sUiHashCycles += __rdtsc() - t0;
                }
                RKVkAsync::FrontLap draw_lap(RKVkAsync::FP_DRAW);
                ++LLVertexBuffer::sDrawCalls;
                gRender.syncMatrices();
                RKVkAsync::drawScratch(LLVertexBuffer::sPrimitive[mMode], (S32)count, (attribute_mask & immediate_mask) | LLVertexBuffer::MAP_VERTEX,
                                       mVerticesp.get(), mTexcoordsp.get(), mColorsp.get());
            }
        }
        else
        {
            // mBuffer is present in main thread and not present in an image thread
            LL_ERRS() << "A flush call from outside main rendering thread" << LL_ENDL;
        }

        resetStriders(count);
        mBatchHasTexCoord = false;
    }
}

LLVertexBuffer* LLRender::genBuffer(U32 attribute_mask, S32 count)
{
    LLVertexBuffer * vb = new LLVertexBuffer(attribute_mask);
    vb->allocateBuffer(count, 0);

    // Non-Apple path uses glBufferSubData inside setXxxData, so the VBO
    // must already be bound. On Apple, the VBO is lazily created in
    // _unmapBuffer (LLAppleVBOPool); calling setBuffer() here would bind
    // mVertexBufferId == 0 and then setupVertexBuffer would issue
    // glVertexAttribIPointer with a non-null offset against no bound
    // GL_ARRAY_BUFFER -> GL_INVALID_OPERATION in core profile.
    if (!gDeviceCaps.mIsApple)
    {
        vb->setBuffer();
    }

    vb->setPositionData(mVerticesp.get());

    if (attribute_mask & LLVertexBuffer::MAP_TEXCOORD0)
    {
        vb->setTexCoord0Data(mTexcoordsp.get());
    }

    if (attribute_mask & LLVertexBuffer::MAP_COLOR)
    {
        vb->setColorData(mColorsp.get());
    }

#if LL_DARWIN
    // unmapBuffer creates the GL buffer, uploads, and leaves it bound,
    // drawBuffer's later setBuffer() then runs setupVertexBuffer against
    // a valid VBO.
    vb->unmapBuffer();
#endif
    vb->unbind();

    return vb;
}

void LLRender::drawBuffer(LLVertexBuffer* vb, U32 mode, S32 count)
{
    vb->setBuffer();
    vb->drawArrays(mode, 0, count);
}

void LLRender::resetStriders(S32 count)
{
    mVerticesp[0] = mVerticesp[count];
    mTexcoordsp[0] = mTexcoordsp[count];
    mColorsp[0] = mColorsp[count];

    mCount = 0;
}

void LLRender::vertex3f(const F32& x, const F32& y, const F32& z)
{
    //the range of mVerticesp, mColorsp and mTexcoordsp is [0, 4095]
    if (mCount > 2048)
    { //break when buffer gets reasonably full to keep GL command buffers happy and avoid overflow below
        switch (mMode)
        {
            case LLRender::POINTS: flush(); break;
            case LLRender::TRIANGLES: if (mCount%3==0) flush(); break;
            case LLRender::LINES: if (mCount%2 == 0) flush(); break;
        }
    }

    if (mCount > 4094)
    {
    //  LL_WARNS() << "GL immediate mode overflow.  Some geometry not drawn." << LL_ENDL;
        return;
    }

    if (mUIOffset.empty())
    {
        mVerticesp[mCount].set(x,y,z);
    }
    else
    {
        LLVector4a vert(x, y, z);
        vert.add(mUIOffset.back());
        vert.mul(mUIScale.back());
        mVerticesp[mCount] = vert;
    }

    mCount++;
    mVerticesp[mCount] = mVerticesp[mCount-1];
    mColorsp[mCount] = mColorsp[mCount-1];
    mTexcoordsp[mCount] = mTexcoordsp[mCount-1];
}

void LLRender::vertexBatchPreTransformed(LLVector4a* verts, S32 vert_count)
{
    if (mCount + vert_count > 4094)
    {
        //  LL_WARNS() << "GL immediate mode overflow.  Some geometry not drawn." << LL_ENDL;
        return;
    }

    for (S32 i = 0; i < vert_count; i++)
    {
        mVerticesp[mCount] = verts[i];

        mCount++;
        mTexcoordsp[mCount] = mTexcoordsp[mCount-1];
        mColorsp[mCount] = mColorsp[mCount-1];
    }

    if( mCount > 0 ) // ND: Guard against crashes if mCount is zero, yes it can happen
        mVerticesp[mCount] = mVerticesp[mCount-1];
}

void LLRender::vertexBatchPreTransformed(LLVector4a* verts, LLVector2* uvs, S32 vert_count)
{
    mBatchHasTexCoord = true;
    if (mCount + vert_count > 4094)
    {
        //  LL_WARNS() << "GL immediate mode overflow.  Some geometry not drawn." << LL_ENDL;
        return;
    }

    for (S32 i = 0; i < vert_count; i++)
    {
        mVerticesp[mCount] = verts[i];
        mTexcoordsp[mCount] = uvs[i];

        mCount++;
        mColorsp[mCount] = mColorsp[mCount-1];
    }

    if (mCount > 0)
    {
        mVerticesp[mCount] = mVerticesp[mCount - 1];
        mTexcoordsp[mCount] = mTexcoordsp[mCount - 1];
    }
}

void LLRender::vertexBatchPreTransformed(LLVector4a* verts, LLVector2* uvs, LLColor4U* colors, S32 vert_count)
{
    mBatchHasTexCoord = true;
    if (mCount + vert_count > 4094)
    {
        //  LL_WARNS() << "GL immediate mode overflow.  Some geometry not drawn." << LL_ENDL;
        return;
    }

    for (S32 i = 0; i < vert_count; i++)
    {
        mVerticesp[mCount] = verts[i];
        mTexcoordsp[mCount] = uvs[i];
        mColorsp[mCount] = colors[i];

        mCount++;
    }

    if (mCount > 0)
    {
        mVerticesp[mCount] = mVerticesp[mCount - 1];
        mTexcoordsp[mCount] = mTexcoordsp[mCount - 1];
        mColorsp[mCount] = mColorsp[mCount - 1];
    }
}

void LLRender::vertex2i(const S32& x, const S32& y)
{
    vertex3f((F32) x, (F32) y, 0);
}

void LLRender::vertex2f(const F32& x, const F32& y)
{
    vertex3f(x,y,0);
}

void LLRender::vertex2fv(const F32* v)
{
    vertex3f(v[0], v[1], 0);
}

void LLRender::vertex3fv(const F32* v)
{
    vertex3f(v[0], v[1], v[2]);
}

void LLRender::texCoord2f(const F32& x, const F32& y, const char* file, int line)
{
    if (!mBatchHasTexCoord)
    {
        mBatchTexFile = file;
        mBatchTexLine = line;
    }
    mBatchHasTexCoord = true;
    mTexcoordsp[mCount] = LLVector2(x,y);
}

void LLRender::texCoord2i(const S32& x, const S32& y, const char* file, int line)
{
    texCoord2f((F32) x, (F32) y, file, line);
}

void LLRender::texCoord2fv(const F32* tc, const char* file, int line)
{
    texCoord2f(tc[0], tc[1], file, line);
}

void LLRender::color4ub(const U8& r, const U8& g, const U8& b, const U8& a)
{
    if (!RKShaderProgram::sCurBoundShaderPtr || RKShaderProgram::sCurBoundShaderPtr->mAttributeMask & LLVertexBuffer::MAP_COLOR)
    {
        mColorsp[mCount] = LLColor4U(r,g,b,a);
    }
    else
    { //not using shaders or shader reads color from a uniform
        diffuseColor4ub(r,g,b,a);
    }
}
void LLRender::color4ubv(const U8* c)
{
    color4ub(c[0], c[1], c[2], c[3]);
}

void LLRender::color4f(const F32& r, const F32& g, const F32& b, const F32& a)
{
    color4ub((U8) (llclamp(r, 0.f, 1.f)*255),
        (U8) (llclamp(g, 0.f, 1.f)*255),
        (U8) (llclamp(b, 0.f, 1.f)*255),
        (U8) (llclamp(a, 0.f, 1.f)*255));
}

void LLRender::color4fv(const F32* c)
{
    color4f(c[0],c[1],c[2],c[3]);
}

void LLRender::color3f(const F32& r, const F32& g, const F32& b)
{
    color4f(r,g,b,1);
}

void LLRender::color3fv(const F32* c)
{
    color4f(c[0],c[1],c[2],1);
}

void LLRender::diffuseColor3f(F32 r, F32 g, F32 b)
{
    RKShaderProgram* shader = RKShaderProgram::sCurBoundShaderPtr;
    llassert(shader != NULL);

    if (shader)
    {
        shader->uniform4f(LLShaderMgr::DIFFUSE_COLOR, r,g,b,1.f);
    }
}

void LLRender::diffuseColor3fv(const F32* c)
{
    RKShaderProgram* shader = RKShaderProgram::sCurBoundShaderPtr;
    llassert(shader != NULL);

    if (shader)
    {
        shader->uniform4f(LLShaderMgr::DIFFUSE_COLOR, c[0], c[1], c[2], 1.f);
    }
}

void LLRender::diffuseColor4f(F32 r, F32 g, F32 b, F32 a)
{
    RKShaderProgram* shader = RKShaderProgram::sCurBoundShaderPtr;
    llassert(shader != NULL);

    if (shader)
    {
        shader->uniform4f(LLShaderMgr::DIFFUSE_COLOR, r,g,b,a);
    }
}

void LLRender::diffuseColor4fv(const F32* c)
{
    RKShaderProgram* shader = RKShaderProgram::sCurBoundShaderPtr;
    llassert(shader != NULL);

    if (shader)
    {
        shader->uniform4fv(LLShaderMgr::DIFFUSE_COLOR, 1, c);
    }
}

void LLRender::diffuseColor4ubv(const U8* c)
{
    RKShaderProgram* shader = RKShaderProgram::sCurBoundShaderPtr;
    llassert(shader != NULL);

    if (shader)
    {
        shader->uniform4f(LLShaderMgr::DIFFUSE_COLOR, c[0]/255.f, c[1]/255.f, c[2]/255.f, c[3]/255.f);
    }
}

void LLRender::diffuseColor4ub(U8 r, U8 g, U8 b, U8 a)
{
    RKShaderProgram* shader = RKShaderProgram::sCurBoundShaderPtr;
    llassert(shader != NULL);

    if (shader)
    {
        shader->uniform4f(LLShaderMgr::DIFFUSE_COLOR, r/255.f, g/255.f, b/255.f, a/255.f);
    }
}


void LLRender::debugTexUnits(void)
{
    for (U32 i = 0; i < mTexUnits.size(); i++)
    {
        if (getTexUnit(i)->mCurrTexType != LLTexUnit::TT_NONE)
        {
            LL_INFOS("TextureUnit") << "TexUnit: " << i << " Enabled" << LL_ENDL;
            LL_INFOS("TextureUnit") << "Enabled As: " ;
            switch (getTexUnit(i)->mCurrTexType)
            {
                case LLTexUnit::TT_TEXTURE:
                    LL_CONT << "Texture 2D";
                    break;
                case LLTexUnit::TT_RECT_TEXTURE:
                    LL_CONT << "Texture Rectangle";
                    break;
                case LLTexUnit::TT_CUBE_MAP:
                    LL_CONT << "Cube Map";
                    break;
                default:
                    LL_CONT << "ARGH!!! NONE!";
                    break;
            }
            LL_CONT << ", Texture Bound: " << getTexUnit(i)->mCurrTexture << LL_ENDL;
        }
    }
}

glm::mat4 get_current_modelview()
{
    return glm::make_mat4(gRenderModelView);
}

glm::mat4 get_current_projection()
{
    return glm::make_mat4(gRenderProjection);
}

glm::mat4 get_last_modelview()
{
    return glm::make_mat4(gRenderLastModelView);
}

glm::mat4 get_last_projection()
{
    return glm::make_mat4(gRenderLastProjection);
}

void copy_matrix(const glm::mat4& src, F32* dst)
{
    auto matp = glm::value_ptr(src);
    for (U32 i = 0; i < 16; i++)
    {
        dst[i] = matp[i];
    }
}

void set_current_modelview(const glm::mat4& mat)
{
    copy_matrix(mat, gRenderModelView);
}

void set_current_projection(const glm::mat4& mat)
{
    copy_matrix(mat, gRenderProjection);
}

void set_last_modelview(const glm::mat4& mat)
{
    copy_matrix(mat, gRenderLastModelView);
}

void set_last_projection(const glm::mat4& mat)
{
    copy_matrix(mat, gRenderLastProjection);
}

glm::vec3 mul_mat4_vec3(const glm::mat4& mat, const glm::vec3& vec)
{
#if 1 // SIMD path results in strange crashes. Fall back to scalar for now.
    const float w = vec[0] * mat[0][3] + vec[1] * mat[1][3] + vec[2] * mat[2][3] + mat[3][3];
    return glm::vec3(
       (vec[0] * mat[0][0] + vec[1] * mat[1][0] + vec[2] * mat[2][0] + mat[3][0]) / w,
       (vec[0] * mat[0][1] + vec[1] * mat[1][1] + vec[2] * mat[2][1] + mat[3][1]) / w,
       (vec[0] * mat[0][2] + vec[1] * mat[1][2] + vec[2] * mat[2][2] + mat[3][2]) / w
    );
#else
    LLVector4a x, y, z, s, t, p, q;

    x.splat(vec.x);
    y.splat(vec.y);
    z.splat(vec.z);

    s.splat<3>(mat[0].data);
    t.splat<3>(mat[1].data);
    p.splat<3>(mat[2].data);
    q.splat<3>(mat[3].data);

    s.mul(x);
    t.mul(y);
    p.mul(z);
    q.add(s);
    t.add(p);
    q.add(t);

    x.mul(mat[0].data);
    y.mul(mat[1].data);
    z.mul(mat[2].data);

    x.add(y);
    z.add(mat[3].data);
    LLVector4a res;
    res.load3(glm::value_ptr(vec));
    res.setAdd(x, z);
    res.div(q);
    return glm::make_vec3(res.getF32ptr());
#endif
}


// ---- F3.3: the named-matrix operations of rkrendermatrix.h ----
namespace RKRenderMatrix
{

bool sGuardCheck = []() { const char* e = getenv("RK_VK_MATRIX_GUARD_CHECK"); return e && e[0] == '1'; }();

namespace
{
inline LLRender::eMatrixMode mode_of(Kind kind) { return (LLRender::eMatrixMode)kind; }

struct Site { const char* mFile; int mLine; };
std::vector<Site> gSites;
}

void push(Kind kind) { gRender.pushMatrixOf(mode_of(kind)); }
void pop(Kind kind) { gRender.popMatrixOf(mode_of(kind)); }
void set(Kind kind, const glm::mat4& m) { gRender.setMatrixOf(mode_of(kind), m); }
void load(Kind kind, const F32* m) { gRender.setMatrixOf(mode_of(kind), glm::make_mat4(m)); }
void multiply(Kind kind, const glm::mat4& m) { gRender.multMatrixOf(mode_of(kind), m); }
void multiply(Kind kind, const F32* m) { gRender.multMatrixOf(mode_of(kind), glm::make_mat4(m)); }
void identity(Kind kind) { gRender.loadIdentityOf(mode_of(kind)); }
void translate(Kind kind, const glm::vec3& v) { gRender.translateOf(mode_of(kind), v); }
void translate(Kind kind, F32 x, F32 y, F32 z) { gRender.translateOf(mode_of(kind), glm::vec3(x, y, z)); }
void rotate(Kind kind, F32 degrees, const glm::vec3& axis) { gRender.rotateOf(mode_of(kind), degrees, axis); }
void rotate(Kind kind, F32 degrees, F32 x, F32 y, F32 z) { gRender.rotateOf(mode_of(kind), degrees, glm::vec3(x, y, z)); }
void scale(Kind kind, const glm::vec3& v) { gRender.scaleOf(mode_of(kind), v); }
void scale(Kind kind, F32 x, F32 y, F32 z) { gRender.scaleOf(mode_of(kind), glm::vec3(x, y, z)); }
void ortho(Kind kind, F32 left, F32 right, F32 bottom, F32 top, F32 zNear, F32 zFar) { gRender.orthoOf(mode_of(kind), left, right, bottom, top, zNear, zFar); }
const glm::mat4& get(Kind kind) { return gRender.matrixOf(mode_of(kind)); }
U32 depth(Kind kind) { return gRender.matrixDepth(mode_of(kind)); }

void warnUnbalanced(Kind kind, U32 expected_depth, U32 found_depth, const char* file, int line)
{
    for (const Site& s : gSites)
    {
        if (s.mLine == line && s.mFile == file)
        {
            return;
        }
    }
    if (gSites.size() < 100)
    {
        gSites.push_back({ file, line });
        LL_WARNS("MatrixGuard") << "matrix " << (int)kind << " (0 modelview, 1 projection, 2-5 texture): the stack is " << found_depth << " deep at the end of the scope, the scope left it " << expected_depth
            << " deep (an unbalanced push or pop inside it), scope made at " << (file ? file : "?") << ":" << line << LL_ENDL;
    }
}

void checkFrameEnd()
{
    if (!sGuardCheck)
    {
        return;
    }
    static U32 last[6] = { 0, 0, 0, 0, 0, 0 };
    for (int k = 0; k < 6; ++k)
    {
        const U32 d = gRender.matrixDepth((LLRender::eMatrixMode)k);
        if (d != last[k])
        {
            LL_WARNS("MatrixGuard") << "matrix " << k << " (0 modelview, 1 projection, 2-5 texture): stack depth at the end of the frame is " << d << " (was " << last[k] << ")" << LL_ENDL;
            last[k] = d;
        }
    }
}

}
