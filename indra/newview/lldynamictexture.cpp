/**
 * @file lldynamictexture.cpp
 * @brief Implementation of LLViewerDynamicTexture class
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

#include "lldynamictexture.h"

// Linden library includes
#include "rkrenderheaders.h"
#include "llwindow.h"           // getPosition()

// Viewer includes
#include "llviewerwindow.h"
#include "llviewercamera.h"
#include "llviewercontrol.h"
#include "llviewertexture.h"
#include "llvertexbuffer.h"
#include "llviewerdisplay.h"
#include "llrender.h"
#include "pipeline.h"
#include "rkshaderprogram.h"

// static
LLViewerDynamicTexture::instance_list_t LLViewerDynamicTexture::sInstances[ LLViewerDynamicTexture::ORDER_COUNT ];
S32 LLViewerDynamicTexture::sNumRenders = 0;

//-----------------------------------------------------------------------------
// LLViewerDynamicTexture()
//-----------------------------------------------------------------------------
LLViewerDynamicTexture::LLViewerDynamicTexture(S32 width, S32 height, S32 components, EOrder order, bool clamp) :
    LLViewerTexture(width, height, components, false),
    mClamp(clamp)
{
    llassert((1 <= components) && (components <= 4));

    generateImageTexture();

    llassert( 0 <= order && order < ORDER_COUNT );
    LLViewerDynamicTexture::sInstances[ order ].insert(this);
}

//-----------------------------------------------------------------------------
// LLViewerDynamicTexture()
//-----------------------------------------------------------------------------
LLViewerDynamicTexture::~LLViewerDynamicTexture()
{
    for( S32 order = 0; order < ORDER_COUNT; order++ )
    {
        LLViewerDynamicTexture::sInstances[order].erase(this);  // will fail in all but one case.
    }
}

//virtual
S8 LLViewerDynamicTexture::getType() const
{
    return LLViewerTexture::DYNAMIC_TEXTURE ;
}

//-----------------------------------------------------------------------------
// generateImageTexture()
//-----------------------------------------------------------------------------
void LLViewerDynamicTexture::generateImageTexture()
{
    LLViewerTexture::generateImageTexture() ;
    generateImageTexture(TexelFormat::None, PixelFormat::None, ComponentType::None);
}

void LLViewerDynamicTexture::generateImageTexture(TexelFormat internal_format, PixelFormat primary_format, ComponentType type_format)
{
    if (mComponents < 1 || mComponents > 4)
    {
        LL_ERRS() << "Bad number of components in dynamic texture: " << mComponents << LL_ENDL;
    }

    LLPointer<LLImageRaw> raw_image = new LLImageRaw(mFullWidth, mFullHeight, mComponents);
    if (internal_format != TexelFormat::None)
    {
        setExplicitFormat(internal_format, primary_format, type_format);
    }
    createImageTexture(0, raw_image, 0, true, RKBaseTexture::DYNAMIC_TEX);
    setAddressMode((mClamp) ? LLTexUnit::TAM_CLAMP : LLTexUnit::TAM_WRAP);
    mImageTexp->setImageTextureCreated(false);
}

//-----------------------------------------------------------------------------
// render()
//-----------------------------------------------------------------------------
bool LLViewerDynamicTexture::render()
{
    return false;
}

//-----------------------------------------------------------------------------
// preRender()
//-----------------------------------------------------------------------------
void LLViewerDynamicTexture::preRender(bool clear_depth)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_UI;

     //use the bottom left corner
    mOrigin.set(0, 0);

    gRender.getTexUnit(0)->bindWhite();
    // Set up camera
    LLViewerCamera* camera = LLViewerCamera::getInstance();
    mCamera.setOrigin(*camera);
    mCamera.setAxes(*camera);
    mCamera.setAspect(camera->getAspect());
    mCamera.setView(camera->getView());
    mCamera.setNear(camera->getNear());

    gRender.setViewport(mOrigin.mX, mOrigin.mY, mFullWidth, mFullHeight);
    if (clear_depth)
    {
        gRender.clearBuffers(ClearBits::Depth);
    }
}

//-----------------------------------------------------------------------------
// postRender()
//-----------------------------------------------------------------------------
void LLViewerDynamicTexture::postRender(bool success)
{
    {
        if (success)
        {
            if(mImageTexp.isNull())
            {
                generateImageTexture() ;
            }
            else if(!mImageTexp->getHasImageTexture())
            {
                generateImageTexture() ;
            }
            else if(mImageTexp->getDiscardLevel() != 0)//do not know how it happens, but regenerate one if it does.
            {
                generateImageTexture() ;
            }

            success = mImageTexp->setSubImageFromFrameBuffer(0, 0, mOrigin.mX, mOrigin.mY, mFullWidth, mFullHeight);
        }
    }

    // restore viewport
    gViewerWindow->setup2DViewport();

    // restore camera
    LLViewerCamera* camera = LLViewerCamera::getInstance();
    camera->setOrigin(mCamera);
    camera->setAxes(mCamera);
    camera->setAspect(mCamera.getAspect());
    camera->setViewNoBroadcast(mCamera.getView());
    camera->setNear(mCamera.getNear());
}

//-----------------------------------------------------------------------------
// static
// updateDynamicTextures()
// Calls update on each dynamic texture.  Calls each group in order: "first," then "middle," then "last."
//-----------------------------------------------------------------------------
bool LLViewerDynamicTexture::updateAllInstances()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_UI;

    sNumRenders = 0;
    if (gDeviceCaps.mIsDisabled)
    {
        return true;
    }
    // <FS:Beq> Add dedicated preview target 
    // LLRenderTarget& preview_target = gPipeline.mAuxillaryRT.deferredScreen;
    LLRenderTarget& preview_target = gPipeline.mPreviewScreen; 
    // </FS:Beq>
    LLRenderTarget& bake_target = gPipeline.mBakeMap;
    if (!bake_target.isComplete())
    {
        llassert(false);
        return false;
    }
    llassert(bake_target.getWidth() >= (U32) LLAvatarAppearanceDefines::SCRATCH_TEX_WIDTH);
    llassert(bake_target.getHeight() >= (U32) LLAvatarAppearanceDefines::SCRATCH_TEX_HEIGHT);

    // <FS> 2026-12-14: the preview target (2048 x 2048 with depth, 32 MB) was made with the screen buffers and held all the time. It is made while there is a preview to draw into it (upload and
    // preview windows, appearance hints) and released a while after the last one has gone
    bool have_previews = false;
    for (S32 order = 0; order < ORDER_LAST; ++order)
    {
        have_previews = have_previews || !sInstances[order].empty();
    }
    static U32 calls_without = 0;
    if (have_previews)
    {
        calls_without = 0;
        if (!preview_target.isComplete() && !preview_target.allocate(LLPipeline::MAX_PREVIEW_WIDTH, LLPipeline::MAX_PREVIEW_HEIGHT, TexelFormat::RGBA8, true))
        {
            have_previews = false;
        }
    }
    else if (preview_target.isComplete() && ++calls_without > 600)
    {
        preview_target.release();
    }

    RKShaderProgram::unbind();
    LLVertexBuffer::unbind();

    bool result = false;
    bool ret = false ;
    auto update_func = [&](LLViewerDynamicTexture* dynamicTexture, LLRenderTarget& renderTarget, S32 width, S32 height)
        {
            LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
            if (dynamicTexture->needsRender())
            {
                LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("needsRender");
                llassert(dynamicTexture->getFullWidth() <= width);
                llassert(dynamicTexture->getFullHeight() <= height);

                // <FS> a dynamic texture is drawn with whatever colour mask the last pass left, and a frame ends with the alpha writes off (the HUD's post deferred pass, LLPipeline::renderGeomPostDeferred);
                // only a reflection probe face before display() turned them on again (every second frame). The clear of this renderer writes all four channels whatever the mask (the GL clear
                // left a masked channel alone), so on the other frames the picture kept alpha 0: the glTF material preview was transparent (2026-11-10). The caller sets the same mask after any render.
                gRender.setColorMask(true, true);

                gRender.clearBuffers(ClearBits::Depth);

                gRender.color4f(1.f, 1.f, 1.f, 1.f);
                dynamicTexture->setBoundTarget(&renderTarget);
                dynamicTexture->preRender();    // Must be called outside of startRender()
                result = false;
                {
                    LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("DynTexture->render");
                if (dynamicTexture->render())
                {
                    ret = true;
                    result = true;
                    sNumRenders++;
                }
                }
                {
                    LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("flush");
                gRender.flush();
                }
                LLVertexBuffer::unbind();
                dynamicTexture->setBoundTarget(nullptr);
                dynamicTexture->postRender(result);
            }
        };

    // ORDER_FIRST is unused, ORDER_MIDDLE is various ui preview
    if (have_previews)
    {
        RenderPassScope pass_208(preview_target, RenderPass::LoadOp::Clear);
        for(S32 order = 0; order < ORDER_LAST; ++order)
        {
            for (LLViewerDynamicTexture* dynamicTexture : LLViewerDynamicTexture::sInstances[order])
            {
                update_func(dynamicTexture, preview_target, LLPipeline::MAX_PREVIEW_WIDTH, LLPipeline::MAX_PREVIEW_WIDTH);
            }
        }
    }

    // ORDER_LAST is baked skin preview, ORDER_RESET resets appearance parameters and does not render.
    {
        RenderPassScope pass(bake_target, RenderPass::LoadOp::Clear);

        result = false;
        ret = false;
        for (S32 order = ORDER_LAST; order < ORDER_COUNT; ++order)
        {
            for (LLViewerDynamicTexture* dynamicTexture : LLViewerDynamicTexture::sInstances[order])
            {
                update_func(dynamicTexture, bake_target, LLAvatarAppearanceDefines::SCRATCH_TEX_WIDTH, LLAvatarAppearanceDefines::SCRATCH_TEX_HEIGHT);
            }
        }
    }

    gRender.flush();

    return ret;
}

//-----------------------------------------------------------------------------
// static
// destroyResources()
//-----------------------------------------------------------------------------
void LLViewerDynamicTexture::destroyResources()
{
    for( S32 order = 0; order < ORDER_COUNT; order++ )
    {
        for (instance_list_t::iterator iter = LLViewerDynamicTexture::sInstances[order].begin();
             iter != LLViewerDynamicTexture::sInstances[order].end(); ++iter)
        {
            LLViewerDynamicTexture *dynamicTexture = *iter;
            dynamicTexture->destroyImageTexture() ;
        }
    }
}

//-----------------------------------------------------------------------------
// static
// restoreResources()
//-----------------------------------------------------------------------------
void LLViewerDynamicTexture::restoreResources()
{
    if (gDeviceCaps.mIsDisabled)
    {
        return ;
    }

    for( S32 order = 0; order < ORDER_COUNT; order++ )
    {
        for (instance_list_t::iterator iter = LLViewerDynamicTexture::sInstances[order].begin();
             iter != LLViewerDynamicTexture::sInstances[order].end(); ++iter)
        {
            LLViewerDynamicTexture *dynamicTexture = *iter;
            dynamicTexture->restoreImageTexture() ;
        }
    }
}
