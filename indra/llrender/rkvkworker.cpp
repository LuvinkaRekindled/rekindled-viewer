/**
 * @file rkvkworker.cpp
 * @brief Translation of the viewer's OpenGL call stream into Vulkan (see rkvkworker.h).
 *
 * Every hook runs after the real GL call. The hooks keep a copy of the GL state that matters (textures, framebuffer
 * attachments, buffers, vertex arrays, draw state) and, at each draw, translate it into Vulkan state and replay the
 * draw into the mirror frame.
 */

#include "linden_common.h"
#include <xmmintrin.h>

#include "rkrenderheaders.h"

#if defined(RK_VULKAN)

#include "rkvkbridge.h"
#include "rkreversez.h"
#include "rkhandletable.h"
class LLMeshSkinInfo;       // (the handle table of skins: only a pointer is needed here)
#include "llimage.h"            // <FS> rk_sparse_hash (describe_textures)
#include "rkimagebc7.h"         // <FS> RKImageBC7::lookupLevel (the mip levels of a bake slot that are not what was uploaded)
#include "rkvknative.h"
#include "rkvktexanim.h"
#include "rkshaderprogram.h"
#include "llshadermgr.h"
#include "rkvkshader.h"
#include "rkvkcontext.h"
#include "rkvkrenderer.h"
#include "rkvkstate.h"
#include "rkvktex.h"
#include "rkvkbuf.h"
#include "rkvktarget.h"
#include "rkvkquery.h"
#include "rkvkformat.h"
#include "rkvkupscale.h"
#include "rkvkngx.h"
#include "rkvkdenoise.h"
#include "rkvkdlssnr.h"
#include "rkvkrt.h"
#include "rkvkpasscensus.h"
#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>

#include <chrono>
#include <deque>
#include "rkvkworker.h"
#include "rkvkasync.h"
#include <map>
#include <mutex>
#include <condition_variable>
#include <set>
#include <cstdio>
#include <tuple>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <cstring>
#include <thread>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <string>
#include "rkdiag.h"        // <FS> RK_DIAG: the statistics lines are off unless RK_VK_DIAG is set

std::atomic<int> gRkWorkerCpu{ -1 };
std::atomic<unsigned> gRkWorkerTid{ 0 };

namespace RKVkWorker
{

bool gActive = false;
RKVkBridge::Mutex gMutex;

// CPU time spent inside the translator's draw/clear hooks (the cost of recording the work into Vulkan), in ticks of the performance counter
static long long gHookTicks = 0;

namespace
{

struct HookTimer
{
    LARGE_INTEGER mStart;
    const bool mOn = RKVkBridge::gPhaseTiming;      // the total only goes into the RK_VK_PHASES report: no clock reads (two per draw) otherwise
    HookTimer() { if (mOn) QueryPerformanceCounter(&mStart); }
    ~HookTimer()
    {
        if (mOn)
        {
            LARGE_INTEGER end;
            QueryPerformanceCounter(&end);
            gHookTicks += end.QuadPart - mStart.QuadPart;
        }
    }
};

using namespace RKVk;

//-----------------------------------------------------------------------------------------------------
// logging helpers
//-----------------------------------------------------------------------------------------------------

void warn_once(const char* what, U32 value)
{
    static std::map<std::string, bool> seen;
    const std::string key = std::string(what) + ":" + std::to_string(value);
    if (!seen[key])
    {
        seen[key] = true;
        LL_WARNS("VkGL") << "unsupported: " << what << " 0x" << std::hex << value << std::dec << LL_ENDL;
    }
}

//-----------------------------------------------------------------------------------------------------
// formats
//-----------------------------------------------------------------------------------------------------

struct FormatMap
{
    VkFormat mVk = VK_FORMAT_UNDEFINED;
    U32 mTexelBytes = 4;                    // bytes per texel in the Vulkan image
    bool mDepth = false;
    bool mCompressed = false;
    VkComponentMapping mSwizzle = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
};

const VkComponentMapping SWZ_ALPHA = { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R };
const VkComponentMapping SWZ_LUM = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE };
const VkComponentMapping SWZ_LUM_ALPHA = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G };

bool store_info(RKVkFormat::Store st, FormatMap& m)
{
    using namespace RKVkFormat;
    m = FormatMap();
    switch (st)
    {
    case S_RGBA8: case S_RGB8: m.mVk = VK_FORMAT_R8G8B8A8_UNORM; return true;
    case S_SRGBA8: case S_SRGB8: m.mVk = VK_FORMAT_R8G8B8A8_SRGB; return true;
    case S_ALPHA8: m.mVk = VK_FORMAT_R8_UNORM; m.mTexelBytes = 1; m.mSwizzle = SWZ_ALPHA; return true;
    case S_LUM8: m.mVk = VK_FORMAT_R8_UNORM; m.mTexelBytes = 1; m.mSwizzle = SWZ_LUM; return true;
    case S_LUM_ALPHA8: m.mVk = VK_FORMAT_R8G8_UNORM; m.mTexelBytes = 2; m.mSwizzle = SWZ_LUM_ALPHA; return true;
    case S_RG16F: m.mVk = VK_FORMAT_R16G16_SFLOAT; m.mTexelBytes = 4; return true;
    case S_RG32F: m.mVk = VK_FORMAT_R32G32_SFLOAT; m.mTexelBytes = 8; return true;
    case S_RG16: m.mVk = VK_FORMAT_R16G16_UNORM; m.mTexelBytes = 4; return true;
    case S_R8: m.mVk = VK_FORMAT_R8_UNORM; m.mTexelBytes = 1; return true;
    case S_RG8: m.mVk = VK_FORMAT_R8G8_UNORM; m.mTexelBytes = 2; return true;
    case S_R32F: m.mVk = VK_FORMAT_R32_SFLOAT; m.mTexelBytes = 4; return true;
    case S_R16F: m.mVk = VK_FORMAT_R16_SFLOAT; m.mTexelBytes = 2; return true;
    case S_RGBA16F: m.mVk = VK_FORMAT_R16G16B16A16_SFLOAT; m.mTexelBytes = 8; return true;
    case S_RGBA32F: m.mVk = VK_FORMAT_R32G32B32A32_SFLOAT; m.mTexelBytes = 16; return true;
    case S_RGBA16: m.mVk = VK_FORMAT_R16G16B16A16_UNORM; m.mTexelBytes = 8; return true;
    case S_R11G11B10F: m.mVk = VK_FORMAT_B10G11R11_UFLOAT_PACK32; return true;
    case S_RGB10A2: m.mVk = VK_FORMAT_A2B10G10R10_UNORM_PACK32; return true;
    case S_DEPTH: m.mVk = VK_FORMAT_D32_SFLOAT; m.mTexelBytes = 4; m.mDepth = true; return true;
    case S_DEPTH_REVERSED: m.mVk = VK_FORMAT_D32_SFLOAT; m.mTexelBytes = 4; m.mDepth = true; return true;
    case S_BC1_RGB: m.mVk = VK_FORMAT_BC1_RGB_UNORM_BLOCK; m.mTexelBytes = 8; m.mCompressed = true; return true;
    case S_BC1_RGBA: m.mVk = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; m.mTexelBytes = 8; m.mCompressed = true; return true;
    case S_BC2: m.mVk = VK_FORMAT_BC2_UNORM_BLOCK; m.mTexelBytes = 16; m.mCompressed = true; return true;
    case S_BC3: m.mVk = VK_FORMAT_BC3_UNORM_BLOCK; m.mTexelBytes = 16; m.mCompressed = true; return true;
    case S_BC7: m.mVk = VK_FORMAT_BC7_UNORM_BLOCK; m.mTexelBytes = 16; m.mCompressed = true; return true;
    case S_BC1_SRGBA: m.mVk = VK_FORMAT_BC1_RGBA_SRGB_BLOCK; m.mTexelBytes = 8; m.mCompressed = true; return true;
    case S_BC2_SRGBA: m.mVk = VK_FORMAT_BC2_SRGB_BLOCK; m.mTexelBytes = 16; m.mCompressed = true; return true;
    case S_BC3_SRGBA: m.mVk = VK_FORMAT_BC3_SRGB_BLOCK; m.mTexelBytes = 16; m.mCompressed = true; return true;
    // generic compressed formats: the driver chose; the mirror stores plain RGBA8
    case S_GENERIC_COMPRESSED: m.mVk = VK_FORMAT_R8G8B8A8_UNORM; return true;
    default: return false;
    }
}

F32 half_to_float(U16 h)
{
    const U32 sign = (h >> 15) & 1, exp = (h >> 10) & 0x1F, mant = h & 0x3FF;
    U32 f;
    if (exp == 0)
    {
        if (mant == 0) f = sign << 31;
        else
        {
            U32 e = 127 - 15 + 1, m = mant;
            while (!(m & 0x400)) { m <<= 1; --e; }
            f = (sign << 31) | (e << 23) | ((m & 0x3FF) << 13);
        }
    }
    else if (exp == 31) f = (sign << 31) | 0x7F800000 | (mant << 13);
    else f = (sign << 31) | ((exp - 15 + 127) << 23) | (mant << 13);
    F32 out;
    memcpy(&out, &f, 4);
    return out;
}

U16 float_to_half(F32 v)
{
    U32 f;
    memcpy(&f, &v, 4);
    const U32 sign = (f >> 16) & 0x8000;
    S32 exp = (S32)((f >> 23) & 0xFF) - 127 + 15;
    U32 mant = f & 0x7FFFFF;
    if (exp <= 0) return (U16)sign;
    if (exp >= 31) return (U16)(sign | 0x7C00);
    return (U16)(sign | (exp << 10) | (mant >> 13));
}

// 8-bit RGB / RGBA client rows into an RGBA8 or RGBA8 sRGB texture: nothing to decide per texel
bool is_rgba8_fast(const FormatMap& fm, RKVkFormat::Transfer tr)
{
    using namespace RKVkFormat;
    const U32 comps = compCount(tr.mComps);
    return !fm.mDepth && (fm.mVk == VK_FORMAT_R8G8B8A8_UNORM || fm.mVk == VK_FORMAT_R8G8B8A8_SRGB) && tr.mType == T_U8
        && ((comps == 4 && tr.mComps != C_BGRA) || (comps == 3 && tr.mComps != C_BGR));
}

// writes the texels front to back and never reads them back, so 'out' may be write-combined staging memory
void convert_rgba8_rows(const U8* fbase, U32 width, U32 height, U32 depth, U32 comps, U32 src_row_bytes, U8* out)
{
    for (U32 z = 0; z < depth; ++z)
    {
        for (U32 y = 0; y < height; ++y)
        {
            const U8* row = fbase + ((size_t)z * height + y) * src_row_bytes;
            U8* dst = out + (((size_t)z * height + y) * width) * 4;
            if (comps == 4)
            {
                memcpy(dst, row, (size_t)width * 4);
            }
            else
            {
                for (U32 x = 0; x < width; ++x)
                {
                    dst[x * 4 + 0] = row[x * 3 + 0];
                    dst[x * 4 + 1] = row[x * 3 + 1];
                    dst[x * 4 + 2] = row[x * 3 + 2];
                    dst[x * 4 + 3] = 255;
                }
            }
        }
    }
}

// Converts GL client pixel data into the tightly packed texels of the Vulkan format. Returns false if the
// combination is not handled.
bool convert_pixels(const FormatMap& fm, RKVkFormat::Transfer tr, const void* src, U32 width, U32 height, U32 depth,
                    U32 alignment, U32 row_length, std::vector<U8>& out)
{
    using namespace RKVkFormat;
    const U32 comps = compCount(tr.mComps);
    const U32 tb = typeBytes(tr.mType);
    if (!comps || !tb)
    {
        warn_once("pixel format/type", ((U32)tr.mComps << 8) | tr.mType);
        return false;
    }
    const U32 src_row_texels = row_length ? row_length : width;
    U32 src_row_bytes = src_row_texels * comps * tb;
    src_row_bytes = (src_row_bytes + alignment - 1) / alignment * alignment;
    const U32 dst_texel = fm.mTexelBytes;

    // the common case, an 8-bit RGBA or RGB image into an RGBA8 texture: rows are copied or widened without any per-texel decisions
    if (is_rgba8_fast(fm, tr))
    {
        out.resize((size_t)width * height * depth * 4);
        convert_rgba8_rows((const U8*)src, width, height, depth, comps, src_row_bytes, out.data());
        return true;
    }

    out.assign((size_t)width * height * depth * dst_texel, 0);

    const U8* base = (const U8*)src;
    for (U32 z = 0; z < depth; ++z)
    {
        for (U32 y = 0; y < height; ++y)
        {
            const U8* row = base + ((size_t)z * height + y) * src_row_bytes;
            U8* dst = out.data() + (((size_t)z * height + y) * width) * dst_texel;
            for (U32 x = 0; x < width; ++x)
            {
                const U8* p = row + (size_t)x * comps * tb;
                U8* d = dst + (size_t)x * dst_texel;
                if (fm.mDepth)
                {
                    F32 v = 0.f;
                    if (tr.mType == T_F32) memcpy(&v, p, 4);
                    else if (tr.mType == T_U32) { U32 u; memcpy(&u, p, 4); v = (F32)((double)u / 4294967295.0); }
                    else if (tr.mType == T_U16) { U16 u; memcpy(&u, p, 2); v = (F32)u / 65535.f; }
                    memcpy(d, &v, 4);
                    continue;
                }
                if (fm.mVk == VK_FORMAT_R8G8B8A8_UNORM || fm.mVk == VK_FORMAT_R8G8B8A8_SRGB)
                {
                    if (tr.mType != T_U8) { warn_once("rgba8 source type", tr.mType); return false; }
                    switch (comps)
                    {
                    case 4: d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = p[3]; if (tr.mComps == C_BGRA) std::swap(d[0], d[2]); break;
                    case 3: d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255; if (tr.mComps == C_BGR) std::swap(d[0], d[2]); break;
                    case 2: d[0] = p[0]; d[1] = p[0]; d[2] = p[0]; d[3] = p[1]; break;
                    default: d[0] = d[1] = d[2] = p[0]; d[3] = 255; break;
                    }
                }
                else if (fm.mVk == VK_FORMAT_R8_UNORM)
                {
                    d[0] = p[0];
                }
                else if (fm.mVk == VK_FORMAT_R8G8_UNORM)
                {
                    d[0] = p[0]; d[1] = comps > 1 ? p[1] : 255;
                }
                else if (fm.mVk == VK_FORMAT_R16G16B16A16_SFLOAT)
                {
                    U16 h[4] = { 0, 0, 0, 0x3C00 };
                    for (U32 c = 0; c < comps && c < 4; ++c)
                    {
                        if (tr.mType == T_F32) { F32 v; memcpy(&v, p + c * 4, 4); h[c] = float_to_half(v); }
                        else if (tr.mType == T_F16) memcpy(&h[c], p + c * 2, 2);
                        else if (tr.mType == T_U8) h[c] = float_to_half(p[c] / 255.f);
                        else { warn_once("rgba16f source type", tr.mType); return false; }
                    }
                    memcpy(d, h, 8);
                }
                else if (fm.mVk == VK_FORMAT_R32G32B32A32_SFLOAT)
                {
                    F32 v[4] = { 0, 0, 0, 1 };
                    for (U32 c = 0; c < comps && c < 4; ++c)
                    {
                        if (tr.mType == T_F32) memcpy(&v[c], p + c * 4, 4);
                        else if (tr.mType == T_F16) { U16 h; memcpy(&h, p + c * 2, 2); v[c] = half_to_float(h); }
                        else if (tr.mType == T_U8) v[c] = p[c] / 255.f;
                        else { warn_once("rgba32f source type", tr.mType); return false; }
                    }
                    memcpy(d, v, 16);
                }
                else if (fm.mVk == VK_FORMAT_R32_SFLOAT || fm.mVk == VK_FORMAT_R16_SFLOAT)
                {
                    F32 v = 0.f;
                    if (tr.mType == T_F32) memcpy(&v, p, 4);
                    else if (tr.mType == T_U8) v = p[0] / 255.f;
                    if (fm.mVk == VK_FORMAT_R32_SFLOAT) memcpy(d, &v, 4);
                    else { U16 h = float_to_half(v); memcpy(d, &h, 2); }
                }
                else
                {
                    memcpy(d, p, std::min<U32>(dst_texel, comps * tb));     // packed formats: copy as is
                }
            }
        }
    }
    return true;
}

//-----------------------------------------------------------------------------------------------------
// state
//-----------------------------------------------------------------------------------------------------

struct SamplerParams
{
    RKVkFormat::Filter mMin = RKVkFormat::F_NEAREST_MIP_LINEAR;
    RKVkFormat::Filter mMag = RKVkFormat::F_LINEAR;
    RKVkFormat::Wrap mWrapS = RKVkFormat::W_REPEAT;
    RKVkFormat::Wrap mWrapT = RKVkFormat::W_REPEAT;
    RKVkFormat::Wrap mWrapR = RKVkFormat::W_REPEAT;
    F32 mAnisotropy = 1.f;
    bool mCompare = false;
    RKVkFormat::Compare mCompareFunc = RKVkFormat::CMP_LEQUAL;
    S32 mBaseLevel = 0;
    S32 mMaxLevel = 1000;
};

struct Tex
{
    Image mImage;
    U8 mDim = RKVkFormat::DIM_OTHER;    // RKVkFormat::Dim
    U32 mWidth = 0, mHeight = 0, mDepth = 0;
    U32 mLevels = 0;
    U8 mStore = RKVkFormat::S_NONE;     // RKVkFormat::Store
    FormatMap mFormat;
    SamplerParams mSampler;
    U32 mValidLevels = 0;               // contiguous mip levels from 0 that hold data (the rest would sample as black)
    RKVkFormat::Swizzle mSwizzle[4] = { RKVkFormat::SW_R, RKVkFormat::SW_G, RKVkFormat::SW_B, RKVkFormat::SW_A };
    bool mSwizzleSet = false;
    // <FS> the last 32 things that happened to this texture's image (2026-11-14, the bake slots whose mip levels are not what was uploaded): 1 the image kept for the same specification, 2 a new image (size), 3 the mip chain
    // grown into a new image, 4 a compressed level uploaded (level, width), 5 a level uploaded (level, width), 6 another image committed into this texture, 7 levels dropped, 8 mipmaps generated, 9 the image destroyed
    struct Event { U64 mFrame = 0; U64 mImage = 0; S32 mA = 0, mB = 0; U8 mKind = 0; };
    Event mEvents[32];
    U32 mEventCount = 0;
    void note(U8 kind, S32 a, S32 b);
    std::map<std::pair<U32, U32>, std::unique_ptr<Image>> mViews;     // (level, layer) -> render-target view
    VkSampler mVkSampler = VK_NULL_HANDLE;      // cached sampler for the parameters hashed in mSamplerSig
    U64 mSamplerSig = 0;
    U32 mHandle = 0;                            // <FS> texture handles (doc/vulkan/PLAN-texture-handles.md, H3): its handle in the 2D table, made when the texture first has an image with data and kept until the texture goes:
                                                //   rows, pins and records carry it; what it shows follows the image (texture_handle)
    U64 mHandleViewId = 0;                      // ... the view (id) and sampler the handle shows now
    VkSampler mHandleSampler = VK_NULL_HANDLE;
    bool mHandleDirty = false;                  // ... in sHandleDirty
    bool mSeenSampled = false;                  // <FS> diagnostic (blink after load): a draw has sampled this texture with data in it
    U32 mName = 0;                              // <FS> its GL name, which is its id (set when the entry is made)
    U32 mPinIndex = 0;                          // <FS> the ray scene's pin of this texture (0 = none): a change of the texture asks for it to be looked at again
};

// <FS> something about this texture that a bindless descriptor depends on changed (image, view, sampler parameters, levels): a pin of it is looked at again at the next ray scene call
void pin_touch(Tex& t);
void pin_wake_name(U32 name);

void Tex::note(U8 kind, S32 a, S32 b)
{
    mEvents[mEventCount % 32] = { Context::instance().getFrameNumber(), (U64)mImage.mImage, a, b, kind };
    ++mEventCount;
}

VkComponentSwizzle swizzle_component(RKVkFormat::Swizzle s)
{
    switch (s)
    {
    case RKVkFormat::SW_R: return VK_COMPONENT_SWIZZLE_R;
    case RKVkFormat::SW_G: return VK_COMPONENT_SWIZZLE_G;
    case RKVkFormat::SW_B: return VK_COMPONENT_SWIZZLE_B;
    case RKVkFormat::SW_A: return VK_COMPONENT_SWIZZLE_A;
    case RKVkFormat::SW_ZERO: return VK_COMPONENT_SWIZZLE_ZERO;
    default: return VK_COMPONENT_SWIZZLE_ONE;
    }
}

VkComponentMapping swizzle_mapping(const Tex& t)
{
    return { swizzle_component(t.mSwizzle[0]), swizzle_component(t.mSwizzle[1]), swizzle_component(t.mSwizzle[2]), swizzle_component(t.mSwizzle[3]) };
}

// the sampling view of a texture whose swizzle changed: a Vulkan swizzle is part of the view, so make a new one
void rebuild_sampling_view(Tex& t)
{
    if (!t.mImage.valid() || !t.mImage.mView)
    {
        return;
    }
    Context& ctx = Context::instance();
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = t.mImage.mImage;
    vi.viewType = t.mImage.mViewType;
    vi.format = t.mImage.mFormat;
    vi.components = swizzle_mapping(t);
    vi.subresourceRange = { t.mImage.mAspect, 0, t.mImage.mMipLevels, 0, t.mImage.mLayers };
    VkImageView fresh = VK_NULL_HANDLE;
    if (vkCreateImageView(ctx.getDevice(), &vi, nullptr, &fresh) != VK_SUCCESS)
    {
        return;
    }
    VkImageView old = t.mImage.mView;
    VkDevice dev = ctx.getDevice();
    ctx.destroyLater([=]() { vkDestroyImageView(dev, old, nullptr); });
    ctx.noteDestroyedView(t.mImage.mViewId);        // (the destroyed list of the reports)
    ctx.forgetView(old);            // (the handles made for this view by handleForImage go with it)
    t.mImage.mView = fresh;
    t.mImage.mViewId = nextViewId();       // a different view: whatever keys on the view id must not take it for the old one
    pin_touch(t);                   // (the handle of this texture shows the new view from the next refresh: the descriptor of the old one stays valid until the old view is destroyed, several frames from now)
}

struct Buf
{
    Buffer mVk;
    U64 mSize = 0;
    U64 mLastUseFrame = ~0ull;
    U64 mRenameSeq = 0;                 // sRes.mRefreshSeq when its range was last renamed (or made): a resident pass has read the current range only if a refresh came after (res_in_flight_impl)
    // Large vertex / index buffers live in plain video memory and are changed with GPU copies (Renderer::updateBuffer). Small and streaming
    // buffers (and uniform / pixel buffers) keep the host-visible path below.
    bool mDevicePath = false;
    bool mPending = false;              // device path: a write has not been recorded into the command stream yet
    // Device path with the buffer arena (RK_VK_ARENA, default on): mVk is a view of mArena's range (mBuffer = the block's buffer, mAddress = the range's address,
    // mSize = the data size; it owns nothing) and draws bind mVk.mBuffer at mArena.mOffset. Without the arena mArena is empty and mVk is a buffer of its own.
    ArenaRef mArena;
    // mEpoch changes when the name gets other contents altogether (re-specified with another size, deleted, recycled by the vertex buffer pool); mVersion on every write;
    // mMoves when the same contents were copied to another range (a rename of a host-written range). A built acceleration structure keeps its own copy of the triangles, so it
    // is keyed on (name, epoch) and refitted on version; the address only matters when something reads the buffer (builds, shaders), and is looked up then.
    U64 mEpoch = 0;
    U64 mVersion = 0;
    U64 mMoves = 0;
    unsigned mRtName = 0;               // its GL name, for the list of changed watched buffers
    bool mResWatched = false;           // S2: a resident fragment of the ray scene reads it: a change (epoch, moves, version) is logged by name (sResChanged)
    U32 mResName = 0;
    bool mResPair = false;              // a resident pair reads it (set where the pair finds it): a change of its storage (epoch, moves) is logged by name (sResPairChanged) and the refresh looks at the pairs of that name
    U32 mRenamesInFrame = 0;            // the renames of this buffer in the frame mRenamedFrame (a chain: every write of a frame renamed again)
    U64 mRenamedFrame = ~0ull;          // the frame of the last rename of this buffer (RK_VK_RENAME_ONCE: a range allocated this frame has not been listed by any fragment yet)
    bool mGeoWatched = false;           // S3: a scene geometry fragment reads it: a change of its storage (epoch, moves) is logged by name (sGeoChanged), and the write path asks whether the fragments listed it lately
    bool mRtWatched = false;            // the ray scene reads this buffer at trace time (alpha records): a change of its storage is counted (sBufferTopology)
    // The Vulkan buffer lives in write-combined video memory, which is very slow to read from the CPU. This copy in ordinary memory
    // is what a renamed buffer is refilled from when only part of it is rewritten.
    std::vector<U8> mShadow;
};

struct BoundAttrib
{
    bool mEnabled = false;
    U32 mBuffer = 0;
    S32 mSize = 4;
    U8 mType = RKVkFormat::T_F32;       // RKVkFormat::PType
    bool mNormalized = false;
    bool mInteger = false;
    S32 mStride = 0;
    U64 mOffset = 0;
};

struct BoundVertices
{
    BoundAttrib mAttrib[16];
    U32 mArrayBuffer = 0;        // the buffer the next attribute pointers refer to
    U32 mElementBuffer = 0;
};
// ---- S6.4: the worker's state, by owner (doc/vulkan/S6-design.md section 7) ----
// PassState: what the records of a pass read and write that the pass before left behind. Passes are closed (every pass announces again what it reads: RK_VK_PASSCLOSE), poison mode forgets all of it at
// every pass (RKVkWorker::pass_poison). One instance: the stream is played by one thread; passes decoded on several threads would each have their own.
struct PassState
{
    U32 mUnitTex[32] = {};              // F2.6: the texture each unit holds, by id only; a sampler of dimension 'cls' samples it when the texture has that dimension
    U32 mDrawFbo = 0;                   // F1.4: the render target draws go to (0: the back buffer): set by the typed pass record only
    U32 mUboBinding[4] = {};            // GL buffer bound to each named uniform block binding point
    BoundVertices mBound;               // the vertex arrays the next draw reads (a draw record carries it when it changed)
    // what sync_target() resolved for the current draw framebuffer, valid until something that can change it happens (bumps mTargetEpoch)
    U64 mTargetEpoch = 1;
    const void* mTargetNamesOwner = nullptr;     // whose list of attachment names mCurTargets holds
    std::vector<U32> mCurTargets;       // textures attached to the current draw framebuffer
    bool mHasDepth = false;             // does the current render target have a depth attachment
    U32 mCurTargetW = 1, mCurTargetH = 1;        // size of the first colour target of the current draw framebuffer
};
PassState gPassState;
// FrameState: tables that live for one frame (the palette list the frame's records name by offset, the targets and samplers the debug dump reports), reset where the frame turns over.
struct PalSeg { U32 mStart, mFloats; U64 mAddress; };
struct PalIdSlot { U32 mId; U32 mFrame; U64 mAddress; };       // <FS> P1 step 3: a palette id's address in the frame mFrame's list
struct FrameState
{
    std::set<U32> mTargets;             // textures rendered into during the current frame (for the debug dump)
    U32 mRecentTargets[16] = {};        // cheap filter in front of mTargets: ids inserted recently this frame
    std::map<U32, U32> mSampled;        // textures read by draws this frame, with use counts
    std::map<U32, U32> mSampledLast;
    std::vector<PalSeg> mPalSegs;       // S4 A2: the palette list of the viewer's frame mPalFrame, by float offset
    U32 mPalFrame = ~0u;
    std::vector<PalIdSlot> mPalIds[2];  // <FS> P1 step 3: by the index of a palette id (kind 40 fills it), valid for the frame in the slot; P3: one table for the even and one for the odd viewer frames, so the frame before is still there (the velocity pass reads last frame's palette by the same id)
    U32 mPalIdFrame = ~0u - 1;            // the frame whose records name their shared palettes by id (a kind 40 came for it); else by offset
    U64 mPalIdsEpoch = 0;                 // <FS> counts the kind 40 records applied (any frame): a table of addresses made from mPalIds is out of date once this has moved (the rigged alpha pass of 2026-11-20, see geo_palid_table_refresh)
};
FrameState gFrameState;
// What is left at file level is owned by the resource tables (sGL: textures, buffers, targets; the bindless table and pins; the arena; the resident and scene fragments; queries), which only the
// worker writes, or is diagnostics. The Renderer singleton holds the draw state the recorder takes (program, textures, raster / depth / blend, vertex input) and moves with the recorder split.

struct FboAttachment
{
    U32 mTexture = 0;
    S32 mLevel = 0;
    U32 mLayer = 0;
};

struct Fbo
{
    FboAttachment mColor[8];
    FboAttachment mDepth;
    U32 mDrawCount = 1;
};

// state that belongs to one GL context (the viewer has a texture worker thread with its own, sharing objects)
struct PerContext
{
};
thread_local PerContext sCtxTls;
thread_local PerContext* sCtxOverride = nullptr;      // set on the async worker: the context of the thread whose call is being replayed
inline PerContext& current_ctx() { return sCtxOverride ? *sCtxOverride : sCtxTls; }
#define sCtx (current_ctx())


struct GLState
{
    // objects (shared between contexts)
    std::unordered_map<U32, Tex> mTextures;
    std::unordered_map<U32, Fbo> mFbos;
    std::unordered_map<U32, Buf> mBuffers;
    F32 mConstAttrib[16][4];

    // draw state: the render state lives in RKVkState (F1.1); only the clear colour is still kept here

    GLState()
    {
        for (auto& a : mConstAttrib) { a[0] = a[1] = a[2] = 0.f; a[3] = 1.f; }
    }
};

// never destroyed: the viewer's own statics (gPipeline's render targets, the textures of the image lists) release their GL objects when the process exits, after this file's statics would
// be gone, and every one of those calls lands here (the shutdown of the mirror itself is RKVkBridge::shutdown). A destroyed map under that call was the crash at exit.
GLState& sGL = *new GLState;

// <FS> flat lookup of the entries of sGL.mTextures / mBuffers by GL name (the names are small integers from the viewer's name pools). A hash lookup for every sampler of
// every draw cost more than the rest of the draw's bookkeeping. The pointers are to the nodes of the maps (stable until erased); erasing forgets them.
std::vector<Tex*> sTexFlat;

inline Tex* tex_ptr(U32 name)
{
    if (name < sTexFlat.size())
    {
        if (Tex* t = sTexFlat[name])
        {
            return t;
        }
    }
    auto it = sGL.mTextures.find(name);
    if (it == sGL.mTextures.end())
    {
        return nullptr;
    }
    if (name < (1u << 22))
    {
        if (name >= sTexFlat.size())
        {
            sTexFlat.resize(std::max<size_t>((size_t)name + 1, sTexFlat.size() * 2), nullptr);
        }
        sTexFlat[name] = &it->second;
    }
    return &it->second;
}
inline void tex_forget(U32 name) { if (name < sTexFlat.size()) sTexFlat[name] = nullptr; }


U32 sDraws = 0, sDrawsSkipped = 0, sCopies = 0;
std::unordered_set<U32> sSeenNames;       // <FS> diagnostic: GL names of textures drawn with a picture at least once
U64 sCopyDropFrame = 0, sCopyDropTex = 0, sCopyDropSrc = 0, sRespecs = 0, sGrows = 0, sLevelDrops = 0, sLevelDropsRefused = 0, sSampleNoName = 0, sSampleNoImage = 0, sSampleBlank = 0, sPinNoSlot = 0, sCommits = 0;     // <FS> texture copies from targets that were dropped (and why), images re-specified, mip chains grown: the downscale of textures shows in these
U64 sOutOfRangeDraws = 0;           // indexed draws left out because their index or vertex range was not inside their buffers (since the start)
U64 sDrawsTotal = 0;
std::map<std::string, U32> sPhaseProgramDraws;      // RK_VK_PHASES: draws by program name, reported with the phase line
std::map<std::string, long long> sPhaseProgramTicks; // RK_VK_PHASES: the thread's time from the previous draw to this one (the state calls in between included), by program
std::map<std::string, long long> sPhaseTargetTicks;  // the same, by the render target being drawn into (one entry per shadow cascade, the G-buffer, ...)
std::map<std::string, U32> sPhaseTargetDraws;
long long sPhaseLastDrawTick = 0;

// RK_VK_PHASES: charges the time since the previous draw to the program of this one. Gaps over 2 ms (a frame boundary, a wait) are not counted.
void note_draw_time(const std::string& program_name)
{
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (sPhaseLastDrawTick)
    {
        const long long d = now.QuadPart - sPhaseLastDrawTick;
        if (d >= 0 && d < freq.QuadPart / 500)
        {
            sPhaseProgramTicks[program_name] += d;
            const std::string target = Renderer::instance().describeTarget();
            sPhaseTargetTicks[target] += d;
        }
    }
    sPhaseLastDrawTick = now.QuadPart;
}
// draw outcomes of the current frame, by reason (and by program for the skipped ones)
struct DrawStats
{
    U32 mDone = 0, mNoProgram = 0, mNoTarget = 0, mNoVertexInput = 0, mNoElement = 0, mRendererRefused = 0, mNotInFrame = 0;
    std::map<std::string, U32> mDonePerProgram;
    std::map<std::string, U32> mSkippedPerProgram;
    std::map<std::string, std::string> mSamplerInfo;    // program + sampler -> what is bound there (lighting related programs only)
    std::map<std::string, U32> mFeedback;           // draws that sample a texture that is also a render target of the draw
    std::map<std::string, U32> mGraph;              // draws per "program -> targets <- sampled textures" (the frame's passes)
    std::vector<std::string> mGraphOrder;           // the keys of mGraph in order of first appearance
    std::vector<std::string> mBackbufferEvents;     // draws and clears that target the default framebuffer, in order
};
DrawStats sStats, sStatsLast;
bool sVerifySnapshotPending = false;   // a snapshot render is being mirrored: report on it when its off-screen frame ends
// the per-draw statistics / pass graph are only gathered when asked for (they cost string work on every draw)
const bool sStatsEnabled = getenv("RK_VK_STATS") != nullptr || getenv("RK_VK_DEBUG_SHADERS") != nullptr || getenv("RK_VK_VALIDATION") != nullptr;
// D5 step 1 (PLAN-avatars-100.md): the opaque rigged draws bind an arena block once and adjacent runs of one block are one multi draw (the index buffer's arena offset is in the commands' first index). 0 = as before.
static bool rig_merge_on()
{
    static const bool on = []() { const char* e = getenv("RK_VK_RIGMERGE"); return !(e && e[0] == '0'); }();
    return on;
}
// D5 step 4 (RK_VK_RIGROWS, default on, 0 = as before): the opaque rigged rows stay in the persistent table; see GeoState::mPalIdTable
static bool rig_rows_env_on()
{
    static const bool on = []() { const char* e = getenv("RK_VK_RIGROWS"); return !(e && e[0] == '0'); }();
    return on;
}
bool sDbgMatch = false;                 // the draw being prepared belongs to a program the debug filter selects
bool sDbgNoDepth = false, sDbgNoDepthWrite = false, sDbgNoDepthTest = false, sDbgNoBlend = false, sDbgNoCull = false, sDbgNoScissor = false,
     sDbgFullMask = false, sDbgNoFeedback = false;      // debug draw state overrides from D:\claude\vk-debug.txt
int sDbgMode = 0;                       // debug shader mode from D:\claude\vk-debug.txt (0 = off)
std::string sDbgFilter;                 // programs whose name contains this get the mode
std::string sDbgSampler;                // sampler shown by mode 2

// <FS> F1.2: a texture edit names its texture (RKVkTex): while a scope is open the edit functions below act on that texture and read the unpack state
// from the record, not from the GL bound-texture / pixel-store emulation. thread_local: the worker replays one record at a time, inline mode runs on the caller.
thread_local U32 tlsEditTex = 0;
thread_local const RKVkTex::PixelStore* tlsEditPS = nullptr;

Tex* edit_texture()
{
    if (tlsEditTex)
    {
        auto it = sGL.mTextures.find(tlsEditTex);
        return it == sGL.mTextures.end() ? nullptr : &it->second;
    }
    return nullptr;         // every texture edit names its texture (RKVkTex)
}

inline S32 edit_unpack_alignment() { return tlsEditPS ? tlsEditPS->mAlignment : 1; }
inline S32 edit_unpack_row_length() { return tlsEditPS ? tlsEditPS->mRowLength : 0; }

//-----------------------------------------------------------------------------------------------------
// textures
//-----------------------------------------------------------------------------------------------------

void destroy_tex_images(Tex& t)
{
    t.note(9, 0, 0);
    pin_touch(t);
    ++gPassState.mTargetEpoch;
    Context& ctx = Context::instance();
    VkDevice dev = ctx.getDevice();
    for (auto& kv : t.mViews)
    {
        VkImageView v = kv.second->mView;
        ctx.destroyLater([=]() { vkDestroyImageView(dev, v, nullptr); });
    }
    t.mViews.clear();
    ctx.destroyImage(t.mImage);
}

// (re)creates the Vulkan image for a texture whose level 0 was just specified
// <FS> the GL name of a texture entry: kept in the entry when it is made (mName); the three callers below used to walk the whole of sGL.mTextures to find it (tens of thousands of entries a call: the render worker spent its
// late presents in that loop in the first seconds of a turn, when hundreds of images are made: 10 of the 11 captures of the worker in the stalls of lap zx), the walk is the fallback for an entry without one
static U32 tex_gl_name(Tex& t)
{
    if (t.mName)
    {
        return t.mName;
    }
    static U64 scans = 0;
    if (++scans % 1000 == 1)
    {
        RK_DIAG("VkTex") << "a texture entry without its GL name: found by a walk of the table (" << scans << " so far)" << LL_ENDL;
    }
    for (auto& kv : sGL.mTextures)
    {
        if (&kv.second == &t)
        {
            return kv.first;
        }
    }
    return 0;
}

bool ensure_image(Tex& t, RKVkFormat::Target tg, RKVkFormat::Store st, U32 w, U32 h, U32 depth)
{
    using namespace RKVkFormat;
    FormatMap fm;
    if (!store_info(st, fm))
    {
        if (sVerifySnapshotPending)
        {
            LL_INFOS("VkVerify") << "snapshot: texture " << (S32)w << "x" << (S32)h << " with storage format " << (S32)st << " has no Vulkan format; it will not exist in Vulkan" << LL_ENDL;
        }
        return false;
    }
    TexType type = TexType::Tex2D;
    U32 d = 1;
    switch (tg.mDim)
    {
    case DIM_CUBE: type = TexType::Cube; break;
    case DIM_CUBE_ARRAY: type = TexType::CubeArray; d = std::max<U32>(1, depth / 6); break;
    case DIM_2D_ARRAY: type = TexType::Tex2DArray; d = std::max<U32>(1, depth); break;
    case DIM_3D: type = TexType::Tex3D; d = std::max<U32>(1, depth); break;
    default: break;
    }

    if (t.mImage.valid() && t.mDim == tg.mDim && t.mWidth == w && t.mHeight == h && t.mDepth == depth && t.mStore == st)
    {
        t.note(1, (S32)w, (S32)h);
        return true;        // same specification again: keep the image and just upload into it
    }
    ++gPassState.mTargetEpoch;
    // (the proof line of the GL name change above: the images made (a new image or a re-specification), the time ensure_image takes for one, its worst, a line every 1000)
    struct CreateTimer
    {
        std::chrono::steady_clock::time_point mT0 = std::chrono::steady_clock::now();
        ~CreateTimer()
        {
            if (!rk_diag_on())
            {
                return;
            }
            static U64 n = 0;
            static double total_ms = 0.0, worst_ms = 0.0, window_ms = 0.0;
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mT0).count();
            total_ms += ms;
            window_ms += ms;
            worst_ms = std::max(worst_ms, ms);
            if (++n % 1000 == 0)
            {
                RK_DIAG("VkTexCreate") << "ensure_image creates: " << n << " in all, the last 1000 took " << window_ms << " ms (" << window_ms / 1000.0 << " ms each), the worst of all " << worst_ms << " ms" << LL_ENDL;
                window_ms = 0.0;
            }
        }
    } create_timer;
    if (t.mImage.valid())
    {
        ++sRespecs;
        if (sVerifySnapshotPending)
        {
            LL_INFOS("VkVerify") << "snapshot: texture re-specified from " << t.mWidth << "x" << t.mHeight << " fmt " << (S32)t.mStore << " to " << w << "x" << h << " fmt " << (S32)st
                                 << ", Vulkan image recreated (anything drawn into it so far is lost)" << LL_ENDL;
        }
        destroy_tex_images(t);
    }

    // <FS> a swizzle that belongs to the old image's format (the user 2026-11-14: an avatar's ear face, set back from the transparent HUD texture to the skin, showed only part of the texture until a rebake): the
    // viewer sets one when it uploads an alpha-only, luminance or luminance-alpha image (R8 / RG8 here: setManualImage) and never takes it back, and the swizzle of a texture was kept for every later image
    // of it. A texture that comes back as a colour image kept (0,0,0,R) or (R,R,R,G): its colours read as alpha. A colour format (anything but R8 / RG8) drops those three, the only ones the viewer makes.
    if (t.mSwizzleSet && fm.mVk != VK_FORMAT_R8_UNORM && fm.mVk != VK_FORMAT_R8G8_UNORM)
    {
        const auto is = [&](Swizzle a, Swizzle b, Swizzle c, Swizzle e) { return t.mSwizzle[0] == a && t.mSwizzle[1] == b && t.mSwizzle[2] == c && t.mSwizzle[3] == e; };
        if (is(SW_ZERO, SW_ZERO, SW_ZERO, SW_R) || is(SW_R, SW_R, SW_R, SW_ONE) || is(SW_R, SW_R, SW_R, SW_G))
        {
            static U64 dropped = 0;
            if (++dropped <= 20)
            {
                RK_DIAG("VkTex") << "texture " << (S32)t.mStore << " -> " << (S32)st << ": its alpha / luminance swizzle was left from the old image, reset for the colour format (" << dropped << " so far)" << LL_ENDL;
            }
            t.mSwizzle[0] = SW_R; t.mSwizzle[1] = SW_G; t.mSwizzle[2] = SW_B; t.mSwizzle[3] = SW_A;
            t.mSwizzleSet = false;
        }
    }

    TextureDesc td;
    td.mType = type;
    td.mWidth = w;
    td.mHeight = h;
    td.mDepth = d;
    // a plain 2D texture starts with its base level only: the rest of the chain is allocated when something needs it (grow_levels). Most of the viewer's textures get it at once
    // (they are mipmapped right after the upload), but the UI images, the glyph pages and most render targets never do and would carry a third more memory for nothing.
    td.mMips = (tg.mDim == DIM_2D) ? 1 : (tg.mDim == DIM_3D ? mipLevelCount(std::max(w, h), depth) : mipLevelCount(w, h));
    td.mFormat = fm.mVk;
    td.mSwizzle = t.mSwizzleSet ? swizzle_mapping(t) : fm.mSwizzle;
    if (fm.mDepth)
    {
        td.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    else if (!fm.mCompressed)
    {
        td.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (RKVkUpscale::ready() && (fm.mVk == VK_FORMAT_R8G8B8A8_UNORM || fm.mVk == VK_FORMAT_R16G16B16A16_SFLOAT))
        {
            td.mUsage |= VK_IMAGE_USAGE_STORAGE_BIT;        // DLSS writes its output into an image like this
        }
    }
    if (!Renderer::instance().createTexture(td, t.mImage))
    {
        return false;
    }
    t.mImage.mReverseZ = (st == S_DEPTH_REVERSED);
    if (const U32 gl_name = tex_gl_name(t))
    {
        Context::instance().setObjectName(VK_OBJECT_TYPE_IMAGE, (U64)t.mImage.mImage, "GL texture " + std::to_string(gl_name));
        pin_wake_name(gl_name);        // a pin that has been waiting for this texture's image is looked at now, not when its backoff runs out
    }
    t.mDim = tg.mDim;
    t.mWidth = w;
    t.mHeight = h;
    t.mDepth = depth;
    t.mValidLevels = 0;
    t.mLevels = td.mMips;
    t.mStore = st;
    t.mFormat = fm;
    t.note(2, (S32)w, (S32)h);
    pin_touch(t);
    return true;
}

// The rest of the mip chain of a 2D texture that started with its base level only: a new image with every level, level 0 copied over, the old image released. Called when something
// uploads or renders into a level above 0, or generates the chain. Arrays, cubes and 3D textures own their chain from the start.
bool grow_levels(Tex& t)
{
    using namespace RKVkFormat;
    if (!t.mImage.valid() || t.mDim != DIM_2D)
    {
        return t.mImage.valid();
    }
    const U32 full = mipLevelCount(t.mWidth, t.mHeight);
    if (t.mLevels >= full)
    {
        return true;
    }
    ++sGrows;
    TextureDesc td;
    td.mType = TexType::Tex2D;
    td.mWidth = t.mWidth;
    td.mHeight = t.mHeight;
    td.mDepth = 1;
    td.mMips = full;
    td.mFormat = t.mFormat.mVk;
    td.mSwizzle = t.mSwizzleSet ? swizzle_mapping(t) : t.mFormat.mSwizzle;
    if (t.mFormat.mDepth)
    {
        td.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    else if (!t.mFormat.mCompressed)
    {
        td.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (RKVkUpscale::ready() && (t.mFormat.mVk == VK_FORMAT_R8G8B8A8_UNORM || t.mFormat.mVk == VK_FORMAT_R16G16B16A16_SFLOAT))
        {
            td.mUsage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
    }
    Image fresh;
    if (!Renderer::instance().createTexture(td, fresh))
    {
        return false;
    }
    Renderer::instance().copyBaseLevel(t.mImage, fresh);
    destroy_tex_images(t);
    t.mImage = fresh;
    t.mLevels = full;
    t.note(3, (S32)full, 0);
    pin_touch(t);
    if (const U32 gl_name = tex_gl_name(t))
    {
        Context::instance().setObjectName(VK_OBJECT_TYPE_IMAGE, (U64)t.mImage.mImage, "GL texture " + std::to_string(gl_name));
    }
    return true;
}

// <FS> native-vk: a plain 2D texture that holds its whole mip chain gives up its top k levels: a new image with the levels below them (a copy, the old image released). The viewer shrinks a texture this way
// (RKImageTex::scaleDown) instead of drawing it small into a target and copying that. False (nothing changed) when the texture does not hold all of its levels.
// <FS> why drop_levels said no, counted (the "texture will be downscaled immediately after loading" warning fires about 5000 times a lap and 4800 of the drops were refused, 2026-11-03): 1 no levels
// asked or no image, 2 not a plain 2D texture, 3 depth format, 4 compressed format, 5 the mip chain is not complete or not all levels hold data, 6 fewer levels than the drop, 7 no new image, 8 the copy failed
static U64 sDropWhy[8] = {};
bool drop_levels(Tex& t, U32 k)
{
    using namespace RKVkFormat;
    if (!k || !t.mImage.valid())
    {
        ++sDropWhy[1];
        return false;
    }
    if (t.mDim != DIM_2D)
    {
        ++sDropWhy[2];
        return false;
    }
    if (t.mFormat.mDepth)
    {
        ++sDropWhy[3];
        return false;
    }
    // (a compressed texture drops its top levels the same way: whole levels are copied, so the block alignment of the copy holds at every level. It used to be refused here, and the viewer
    // then shrank it by drawing it small into a target and copying that: about 5000 times a lap, 4893 of them compressed, 2026-11-03)
    // <FS> a chain that holds only its first levels (the rest still to arrive, or never sent for a compressed texture: 3 of 8 filled is common) used to be refused whole, which was 3000 to 5000 refusals a
    // lap once the compressed ones were accepted. What matters is that a level remains after the drop: the levels from k up are copied, the ones that held no data stay empty, and the new image is
    // valid for as many levels as the old one had left.
    if (t.mValidLevels <= k)
    {
        ++sDropWhy[4];
        return false;
    }
    if (t.mLevels <= k)
    {
        ++sDropWhy[5];
        return false;
    }
    TextureDesc td;
    td.mType = TexType::Tex2D;
    td.mWidth = std::max(1u, t.mWidth >> k);
    td.mHeight = std::max(1u, t.mHeight >> k);
    td.mDepth = 1;
    td.mMips = t.mLevels - k;
    td.mFormat = t.mFormat.mVk;
    td.mSwizzle = t.mSwizzleSet ? swizzle_mapping(t) : t.mFormat.mSwizzle;
    td.mUsage = t.mFormat.mCompressed ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;       // (a compressed format cannot be a colour attachment)
    if (!t.mFormat.mCompressed && RKVkUpscale::ready() && (t.mFormat.mVk == VK_FORMAT_R8G8B8A8_UNORM || t.mFormat.mVk == VK_FORMAT_R16G16B16A16_SFLOAT))
    {
        td.mUsage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    Image fresh;
    if (!Renderer::instance().createTexture(td, fresh))
    {
        ++sDropWhy[6];
        return false;
    }
    if (!Renderer::instance().copyMipLevels(t.mImage, k, fresh))
    {
        ++sDropWhy[7];
        Context::instance().destroyImage(fresh);
        return false;
    }
    destroy_tex_images(t);
    t.mImage = fresh;
    t.mWidth = td.mWidth;
    t.mHeight = td.mHeight;
    t.mValidLevels = t.mValidLevels - k;
    t.mLevels = td.mMips;
    t.note(7, (S32)k, 0);
    pin_touch(t);
    if (const U32 gl_name = tex_gl_name(t))
    {
        Context::instance().setObjectName(VK_OBJECT_TYPE_IMAGE, (U64)t.mImage.mImage, "GL texture " + std::to_string(gl_name));
    }
    return true;
}

void upload_converted(Tex& t, RKVkFormat::Target tg, S32 level, S32 x, S32 y, S32 z, U32 w, U32 h, U32 d, bool converted, std::vector<U8>& texels);

void upload_level(Tex& t, RKVkFormat::Target tg, S32 level, S32 x, S32 y, S32 z, U32 w, U32 h, U32 d, RKVkFormat::Transfer tr, const void* pixels)
{
    using namespace RKVkFormat;
    if (t.mImage.valid() && level > 0 && (U32)level >= t.mLevels)
    {
        grow_levels(t);
    }
    if (!t.mImage.valid() || level < 0 || (U32)level >= t.mLevels)
    {
        return;
    }
    if ((U32)level == t.mValidLevels)
    {
        ++t.mValidLevels;       // levels are normally defined in order, level 0 first
        pin_touch(t);
    }
    t.note(5, level, (S32)w);
    const void* src = pixels;
    if (!src)
    {
        return;     // nothing to upload (allocation only)
    }
    if (RKVkAsync::gEnabled && d == 1 && t.mDim != DIM_2D_ARRAY && t.mDim != DIM_CUBE_ARRAY && t.mDim != DIM_3D
        && is_rgba8_fast(t.mFormat, tr) && w && h)
    {
        // C4: the common upload (8-bit RGB or RGBA into an RGBA8 texture) is read from where the viewer left it and written straight into the staging buffer: one copy
        struct Fast { const U8* mSrc; U32 mW, mH, mComps, mRowBytes; } fast;
        const U32 alignment = edit_unpack_alignment() > 0 ? (U32)edit_unpack_alignment() : 4, row_length = (U32)edit_unpack_row_length();
        fast.mSrc = (const U8*)src;
        fast.mW = w;
        fast.mH = h;
        fast.mComps = compCount(tr.mComps);
        fast.mRowBytes = ((row_length ? row_length : w) * fast.mComps + alignment - 1) / alignment * alignment;
        const U32 layer = tg.mFace >= 0 ? (U32)tg.mFace : 0;       // cube face
        Renderer::instance().uploadTextureDirect(t.mImage, (U32)level, layer, (U32)x, (U32)y, w, h, 1, (VkDeviceSize)w * h * 4,
                                                 [](void* p, U8* dst, VkDeviceSize) { const Fast* f = (const Fast*)p; convert_rgba8_rows(f->mSrc, f->mW, f->mH, 1, f->mComps, f->mRowBytes, dst); }, &fast);
        return;
    }
    static thread_local std::vector<U8> texels;       // reused between uploads of one thread
    {
        // A large conversion takes milliseconds; the viewer's texture thread and its main thread both feed this lock, so a big image
        // is converted without holding it. Nothing the conversion reads is shared: the pixels belong to the caller, who is waiting.
        const FormatMap fm = t.mFormat;
        const U32 alignment = (U32)edit_unpack_alignment(), row_length = (U32)edit_unpack_row_length();
        const VkImage handle = t.mImage.mImage;
        const U32 name = tlsEditTex;
        const bool unlocked = (U64)w * h * d >= 16384 && !RKVkAsync::gEnabled;      // (the worker does not take the lock)
        unsigned depth_held = 0;
        if (unlocked)
        {
            depth_held = RKVkWorker::gMutex.releaseAll();
        }
        const auto t_conv = std::chrono::steady_clock::now();
        const bool converted = convert_pixels(fm, tr, src, w, h, d, alignment, row_length, texels);
        RKVkAsync::noteTexWorker((U64)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t_conv).count(), 0, 0, 0);
        if (unlocked)
        {
            RKVkWorker::gMutex.reacquire(depth_held);
            // the texture may have been deleted or replaced while the lock was free
            auto it = sGL.mTextures.find(name);
            if (it == sGL.mTextures.end() || it->second.mImage.mImage != handle)
            {
                return;
            }
            return upload_converted(it->second, tg, level, x, y, z, w, h, d, converted, texels);
        }
        if (!converted)
        {
            return;
        }
    }
    upload_converted(t, tg, level, x, y, z, w, h, d, true, texels);
}

void upload_converted(Tex& t, RKVkFormat::Target tg, S32 level, S32 x, S32 y, S32 z, U32 w, U32 h, U32 d, bool converted, std::vector<U8>& texels)
{
    using namespace RKVkFormat;
    if (!converted || !t.mImage.valid())
    {
        return;
    }
    U32 layer = 0;
    if (tg.mFace >= 0)
    {
        layer = (U32)tg.mFace;              // cube face
    }
    else if (t.mDim == DIM_2D_ARRAY || t.mDim == DIM_CUBE_ARRAY || t.mDim == DIM_3D)
    {
        layer = (U32)z;
    }
    const U32 slices = t.mDim == DIM_3D ? d : 1;
    if (t.mDim == DIM_2D_ARRAY || t.mDim == DIM_CUBE_ARRAY)
    {
        // several layers at once: upload one layer at a time
        const size_t layer_bytes = (size_t)w * h * t.mFormat.mTexelBytes;
        for (U32 l = 0; l < d; ++l)
        {
            Renderer::instance().uploadTexture(t.mImage, (U32)level, layer + l, (U32)x, (U32)y, w, h, 1, texels.data() + l * layer_bytes, layer_bytes);
        }
        return;
    }
    Renderer::instance().uploadTexture(t.mImage, (U32)level, layer, (U32)x, (U32)y, w, h, slices, texels.data(), texels.size());
}

// view of one level / layer of a texture, usable as a render target
Image* texture_view(U32 name, S32 level, U32 layer)
{
    Tex* tp = tex_ptr(name);
    if (!tp || !tp->mImage.valid())
    {
        return nullptr;
    }
    Tex& t = *tp;
    if (level > 0 && !grow_levels(t))
    {
        return nullptr;
    }
    auto key = std::make_pair((U32)level, layer);
    auto vit = t.mViews.find(key);
    if (vit != t.mViews.end())
    {
        return vit->second.get();
    }
    Context& ctx = Context::instance();
    auto view = std::make_unique<Image>();
    view->mImage = t.mImage.mImage;
    view->mFormat = t.mImage.mFormat;
    view->mAspect = t.mImage.mAspect;
    view->mExtent = { std::max<U32>(1, t.mImage.mExtent.width >> level), std::max<U32>(1, t.mImage.mExtent.height >> level), 1 };
    view->mMipLevels = 1;
    view->mLayers = 1;
    view->mOwner = &t.mImage;
    view->mReverseZ = t.mImage.mReverseZ;        // (the depth convention of the texture: the renderer reads it from the view it is given, rkreversez.h)
    view->mBaseMip = (U32)level;
    view->mBaseLayer = layer;
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = t.mImage.mImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = t.mImage.mFormat;
    vi.subresourceRange = { t.mImage.mAspect, (U32)level, 1, layer, 1 };
    if (vkCreateImageView(ctx.getDevice(), &vi, nullptr, &view->mView) != VK_SUCCESS)
    {
        return nullptr;
    }
    view->mLayout = t.mImage.mLayout;
    Image* raw = view.get();
    t.mViews[key] = std::move(view);
    return raw;
}

//-----------------------------------------------------------------------------------------------------
// framebuffer / render target
//-----------------------------------------------------------------------------------------------------

Image* attachment_image(const FboAttachment& a)
{
    return a.mTexture ? texture_view(a.mTexture, a.mLevel, a.mLayer) : nullptr;
}

// the color image reads (copies, readbacks) come from: colour attachment 0 of a render target (0: the back buffer)
Image* read_image(U32 fbo)
{
    if (fbo == 0)
    {
        return RKVkBridge::backbufferColor();
    }
    auto it = sGL.mFbos.find(fbo);
    if (it == sGL.mFbos.end())
    {
        return nullptr;
    }
    return attachment_image(it->second.mColor[0]);         // reads come from colour attachment 0
}

// <FS> the depth image a depth read (glReadPixels with GL_DEPTH_COMPONENT) comes from: the depth attachment of a render target (0: the depth of the back buffer). It used to read colour attachment 0 and
// hand back its red channel as the depth (the depth snapshots were the red channel of the picture). The depth holds the convention of its target: reversed (1 at the near plane) unless it is a shadow map.
Image* read_depth_image(U32 fbo)
{
    if (fbo == 0)
    {
        return RKVkBridge::backbufferDepth();
    }
    auto it = sGL.mFbos.find(fbo);
    if (it == sGL.mFbos.end())
    {
        return nullptr;
    }
    return attachment_image(it->second.mDepth);
}

[[maybe_unused]] Image* read_image()
{
    return read_image(gPassState.mDrawFbo);        // readbacks (glReadPixels) read the target that was last made current
}

// makes the renderer's render target match the GL draw framebuffer. Returns false if there is nothing to draw to.
// remembers that a texture was rendered into this frame; the same few textures come back on every draw, so look in a small cache first
static inline void note_frame_target(U32 texture)
{
    U32& slot = gFrameState.mRecentTargets[texture & 15];
    if (slot != texture)
    {
        slot = texture;
        gFrameState.mTargets.insert(texture);
    }
}

const RKVkState::Block* state_block();

bool sync_target()
{
    Renderer& r = Renderer::instance();
    if (gPassState.mDrawFbo == 0)
    {
        gPassState.mCurTargets.clear();
        gPassState.mTargetNamesOwner = nullptr;
    }
    if (gPassState.mDrawFbo == 0)
    {
        Image* color = RKVkBridge::backbufferColor();
        Image* depth = RKVkBridge::backbufferDepth();
        if (!color)
        {
            return false;
        }
        {
            // RK_VK_SIZELOG: what the viewer draws into the default framebuffer, logged when it changes
            static const bool size_log = getenv("RK_VK_SIZELOG") != nullptr;
            static S32 last[9] = { -1, -1, -1, -1, -1, -1, -1, -1, -1 };
            if (size_log)
            {
                // the scissor changes constantly (every UI element); only the viewport and the target size are worth a line
                const RKVkState::Block* vb = state_block();
                const S32 now[9] = { vb ? vb->mViewport[0] : 0, vb ? vb->mViewport[1] : 0, vb ? vb->mViewport[2] : 0, vb ? vb->mViewport[3] : 0, 0, 0, 0, 0, (S32)color->mExtent.width };
                if (memcmp(now, last, sizeof(now)) != 0)
                {
                    memcpy(last, now, sizeof(now));
                    LL_INFOS("VkSize") << "drawing to the backbuffer " << color->mExtent.width << "x" << color->mExtent.height << ": viewport (" << now[0] << "," << now[1] << "," << now[2] << "," << now[3]
                                       << ") scissor (" << now[4] << "," << now[5] << "," << now[6] << "," << now[7] << ")" << LL_ENDL;
                }
            }
        }
        Image* colors[1] = { color };
        r.setRenderTarget(colors, 1, depth);
        gPassState.mHasDepth = depth != nullptr;
        gPassState.mCurTargetW = color->mExtent.width;
        gPassState.mCurTargetH = color->mExtent.height;
        return true;
    }
    // the framebuffer's attachments were resolved for an earlier draw and nothing that could change them has happened since (and the frame did not turn over)
    struct TargetCache { U64 mEpoch = 0; U32 mFbo = ~0u; U64 mFrame = ~0ull; Image* mColors[8] = {}; U32 mCount = 0; Image* mDepth = nullptr; bool mOk = false; std::vector<U32> mNames; };
    static TargetCache cache;
    const U64 frame_now = Context::instance().getFrameNumber();
    if (cache.mEpoch == gPassState.mTargetEpoch && cache.mFbo == gPassState.mDrawFbo && cache.mFrame == frame_now && !sDbgMatch && cache.mOk)
    {
        if (gPassState.mTargetNamesOwner != &cache)
        {
            gPassState.mCurTargets = cache.mNames;
            gPassState.mTargetNamesOwner = &cache;
        }
        r.setRenderTarget(cache.mColors, cache.mCount, cache.mDepth);
        gPassState.mHasDepth = cache.mDepth != nullptr;
        if (cache.mCount)
        {
            gPassState.mCurTargetW = cache.mColors[0]->mExtent.width;
            gPassState.mCurTargetH = cache.mColors[0]->mExtent.height;
        }
        return true;
    }
    gPassState.mTargetNamesOwner = nullptr;
    gPassState.mCurTargets.clear();
    auto it = sGL.mFbos.find(gPassState.mDrawFbo);
    if (it == sGL.mFbos.end())
    {
        return false;
    }
    Fbo& fbo = it->second;
    Image* colors[8] = {};
    U32 count = 0;
    for (U32 i = 0; i < fbo.mDrawCount && i < 8; ++i)
    {
        Image* img = attachment_image(fbo.mColor[i]);
        if (!img)
        {
            break;
        }
        colors[count++] = img;
        note_frame_target(fbo.mColor[i].mTexture);
        gPassState.mCurTargets.push_back(fbo.mColor[i].mTexture);
    }
    if (fbo.mDepth.mTexture)
    {
        note_frame_target(fbo.mDepth.mTexture);
        gPassState.mCurTargets.push_back(fbo.mDepth.mTexture);
    }
    Image* depth = attachment_image(fbo.mDepth);
    if (sDbgMatch && sDbgNoDepth)
    {
        depth = nullptr;
    }
    if (!count && !depth)
    {
        return false;
    }
    r.setRenderTarget(colors, count, depth);
    gPassState.mHasDepth = depth != nullptr;
    if (count)
    {
        gPassState.mCurTargetW = colors[0]->mExtent.width;
        gPassState.mCurTargetH = colors[0]->mExtent.height;
    }
    cache.mEpoch = gPassState.mTargetEpoch;
    cache.mFbo = gPassState.mDrawFbo;
    cache.mFrame = frame_now;
    memcpy(cache.mColors, colors, sizeof(colors));
    cache.mCount = count;
    cache.mDepth = depth;
    cache.mNames = gPassState.mCurTargets;
    cache.mOk = true;
    gPassState.mTargetNamesOwner = &cache;
    return true;
}

//-----------------------------------------------------------------------------------------------------
// state translation
//-----------------------------------------------------------------------------------------------------

VkPrimitiveTopology topology(RKVkFormat::Topology t)
{
    switch (t)
    {
    case RKVkFormat::TOP_POINTS: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case RKVkFormat::TOP_LINES: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case RKVkFormat::TOP_LINE_STRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case RKVkFormat::TOP_TRIANGLES: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case RKVkFormat::TOP_TRIANGLE_STRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case RKVkFormat::TOP_TRIANGLE_FAN: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    default: warn_once("primitive mode", t); return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

VkSamplerAddressMode wrap_mode(RKVkFormat::Wrap w)
{
    switch (w)
    {
    case RKVkFormat::W_CLAMP_EDGE: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case RKVkFormat::W_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case RKVkFormat::W_CLAMP_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

SamplerDesc sampler_for(const Tex& t)
{
    const SamplerParams& sp = t.mSampler;
    SamplerDesc d;
    d.mMag = sp.mMag == RKVkFormat::F_NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    bool mipmapped = true;
    switch (sp.mMin)
    {
    case RKVkFormat::F_NEAREST: d.mMin = VK_FILTER_NEAREST; mipmapped = false; break;
    case RKVkFormat::F_LINEAR: d.mMin = VK_FILTER_LINEAR; mipmapped = false; break;
    case RKVkFormat::F_NEAREST_MIP_NEAREST: d.mMin = VK_FILTER_NEAREST; d.mMip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case RKVkFormat::F_LINEAR_MIP_NEAREST: d.mMin = VK_FILTER_LINEAR; d.mMip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case RKVkFormat::F_NEAREST_MIP_LINEAR: d.mMin = VK_FILTER_NEAREST; d.mMip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    default: d.mMin = VK_FILTER_LINEAR; d.mMip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    }
    d.mAddressU = wrap_mode(sp.mWrapS);
    d.mAddressV = wrap_mode(sp.mWrapT);
    d.mAddressW = wrap_mode(sp.mWrapR);
    d.mAnisotropy = sp.mAnisotropy;
    d.mCompare = sp.mCompare;
    d.mCompareOp = (VkCompareOp)sp.mCompareFunc;        // RKVkFormat::Compare has the order of VkCompareOp
    const F32 last = (F32)std::max<S32>(0, (S32)std::min(t.mLevels, std::max<U32>(1, t.mValidLevels)) - 1);
    d.mMinLod = (F32)std::max(0, sp.mBaseLevel);
    d.mMaxLod = mipmapped ? std::min(last, (F32)sp.mMaxLevel) : d.mMinLod + 0.25f;
    if (!mipmapped)
    {
        // maxLod 0.25 with linear mip mode would blend a quarter of the next (unwritten) level into every minified sample
        d.mMip = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    }
    if (d.mMaxLod < d.mMinLod) d.mMaxLod = d.mMinLod;
    return d;
}

// the Vulkan sampler for a texture, rebuilt only when one of the inputs of sampler_for() changed
VkSampler texture_sampler(Renderer& r, Tex& t)
{
    const SamplerParams& sp = t.mSampler;
    U64 h = 1469598103934665603ull;
    auto mix = [&h](U64 v) { h = (h ^ v) * 1099511628211ull; };
    mix(sp.mMin); mix(sp.mMag); mix(sp.mWrapS); mix(sp.mWrapT); mix(sp.mWrapR); mix(sp.mCompare ? 1 : 0); mix(sp.mCompareFunc);
    mix((U64)(S64)sp.mBaseLevel); mix((U64)(S64)sp.mMaxLevel);
    U32 aniso_bits;
    memcpy(&aniso_bits, &sp.mAnisotropy, 4);
    mix(aniso_bits); mix(t.mLevels); mix(t.mValidLevels);
    {
        const float bias = RKVkUpscale::lodBias();      // a new DLSS mode changes it: the sampler is made again
        U32 bias_bits;
        memcpy(&bias_bits, &bias, 4);
        mix(bias_bits);
    }
    if (!t.mVkSampler || h != t.mSamplerSig)
    {
        t.mVkSampler = r.getSampler(sampler_for(t));
        t.mSamplerSig = h;
    }
    return t.mVkSampler;
}

// <FS> F1.1: the render state comes from the typed block the producer wrote (RKVkState), not from a replayed GL state machine
const RKVkState::Block* state_block()
{
    if (!RKVkAsync::gEnabled)
    {
        // inline mode (before the queue starts): the producer and this code are one thread; the GL hooks wrote the context directly
        RKVkState::Block b;
        if (RKVkState::takeChanged(b))
        {
            RKVkState::receive(b);
        }
    }
    return RKVkState::received();
}

// translates the state block into renderer state for the next draw
void sync_draw_state(Renderer& r, bool has_depth)
{
    const RKVkState::Block* blk = state_block();
    if (!blk)
    {
        return;
    }
    if (RKVkPassCensus::sOn) RKVkPassCensus::stateRead();
    // the translation is a function of the block, has_depth and the renderer's own state generation: when none changed it is skipped
    static RKVkState::Block last;
    static U32 last_gen = 0;
    static bool last_has_depth = false;
    static bool last_valid = false;
    if (!sDbgMatch && last_valid && last_gen == r.stateGeneration() && last_has_depth == has_depth && last == *blk)
    {
        return;
    }
    RasterState rs;
    DepthStencilState ds;
    BlendState bs;
    RKVkState::toRenderer(*blk, has_depth, rs, ds, bs);
    if (sDbgMatch)
    {
        if (sDbgNoCull) rs.mCull = VK_CULL_MODE_NONE;
        if (sDbgNoDepthWrite) ds.mDepthWrite = false;
        if (sDbgNoDepthTest) ds.mDepthTest = false;
        if (sDbgNoBlend) bs.mEnable = false;
        if (sDbgFullMask) bs.mWriteMask = 0xF;
    }
    r.setRasterState(rs);
    r.setDepthStencilState(ds);
    r.setBlendState(bs);

    if (blk->mViewportSet)
    {
        r.setViewport(blk->mViewport[0], blk->mViewport[1], blk->mViewport[2], blk->mViewport[3]);
    }
    const bool scissor_on = blk->mScissorOn && !(sDbgMatch && sDbgNoScissor);
    r.setScissorEnabled(scissor_on);
    if (scissor_on)
    {
        r.setScissor(blk->mScissor[0], blk->mScissor[1], blk->mScissor[2], blk->mScissor[3]);
    }
    last = *blk;
    last_gen = r.stateGeneration();
    last_has_depth = has_depth;
    last_valid = true;
}

// the texture a sampler of dimension 'cls' reads from a unit, through the unit's id alone (a texture of another dimension is not what a sampler of this dimension samples)
inline U32 unit_texture(U32 unit, U32 cls)
{
    const U32 name = gPassState.mUnitTex[unit];
    if (!name)
    {
        return 0;
    }
    Tex* t = tex_ptr(name);
    return (t && t->mDim == cls) ? name : 0;
}

// binds the textures the program's samplers read
void sync_textures(Renderer& r, Program& program)
{
    const ProgramInfo& info = program.getInfo();
    for (size_t k = 0; k < info.mSamplers.size(); ++k)
    {
        const U32 unit = program.getSamplerUnit(k);
        if (unit >= 32)
        {
            continue;
        }
        const U32 cls = program.getSamplerClass(k);
        if (RKVkPassCensus::sOn) RKVkPassCensus::unitRead(unit);
        const U32 slot_name = unit_texture(unit, cls);
        Tex* tex = tex_ptr(slot_name);
        if (sStatsEnabled)
        {
            const std::string& type = info.mSamplers[k].mType;
            static const char* const watch[] = { "Soften", "Windlight Sky", "Deferred Sun", "Deferred Light Shader", "Irradiance Gen", "Radiance Gen", "HUD", "Copy Depth", "Haze", "Tonemap", "Reflection Mip", "Glow" };
            bool wanted = false;
            for (const char* w : watch) if (program.getName().find(w) != std::string::npos) wanted = true;
            if (wanted)
            {
                std::string what = "unit " + std::to_string(unit) + " tex " + std::to_string(slot_name) + " ";
                if (!tex) what += "UNBOUND";
                else if (!tex->mImage.valid()) what += "NO IMAGE";
                else
                {
                    const Tex& tx = *tex;
                    what += std::to_string(tx.mImage.mExtent.width) + "x" + std::to_string(tx.mImage.mExtent.height) + " vkfmt " + std::to_string((S32)tx.mImage.mFormat)
                          + " levels " + std::to_string(tx.mValidLevels) + "/" + std::to_string(tx.mLevels) + " layers " + std::to_string(tx.mDepth)
                          + " compare " + std::to_string(tx.mSampler.mCompare ? 1 : 0);
                    const SamplerDesc sd = sampler_for(tx);
                    what += std::string(" mag ") + (sd.mMag == VK_FILTER_LINEAR ? "lin" : "nearest") + " min " + (sd.mMin == VK_FILTER_LINEAR ? "lin" : "nearest")
                          + " mip " + (sd.mMip == VK_SAMPLER_MIPMAP_MODE_LINEAR ? "lin" : "nearest") + " lod " + std::to_string(sd.mMinLod) + ".." + std::to_string(sd.mMaxLod)
                          + " wrap " + std::to_string((S32)sd.mAddressU) + "," + std::to_string((S32)sd.mAddressV) + " glminfilter " + std::to_string((S32)tx.mSampler.mMin);
                }
                sStats.mSamplerInfo[program.getName() + " :: " + info.mSamplers[k].mName + " (" + type + ")"] = what;
            }
        }
        if (tex && tex->mImage.valid())
        {
            r.setTexture(unit, &tex->mImage, texture_sampler(r, *tex));
            if (sStatsEnabled)
            {
                const U32 tname = slot_name;
                ++gFrameState.mSampled[tname];
                if (std::find(gPassState.mCurTargets.begin(), gPassState.mCurTargets.end(), tname) != gPassState.mCurTargets.end())
                {
                    ++sStats.mFeedback[program.getName() + " samples " + info.mSamplers[k].mName + " = tex " + std::to_string(tname)];
                }
            }
        }
        else
        {
            r.setTexture(unit, nullptr, VK_NULL_HANDLE);
        }
    }
}

//-----------------------------------------------------------------------------------------------------
// buffers and vertex input
//-----------------------------------------------------------------------------------------------------

// numeric_class: 'f' float, 'i' signed integer, 'u' unsigned integer (what the vertex shader declares)
VkFormat vertex_format(S32 size, U8 type, bool normalized, bool integer, char numeric_class)
{
    const U32 n = (U32)std::max(1, std::min(size, 4));
    if (numeric_class == 'i' || numeric_class == 'u')
    {
        // the shader reads integers: pick the integer format of the right signedness for the stored width
        const bool sign = numeric_class == 'i';
        const VkFormat b8s[4] = { VK_FORMAT_R8_SINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8A8_SINT };
        const VkFormat b8u[4] = { VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8A8_UINT };
        const VkFormat b16s[4] = { VK_FORMAT_R16_SINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16A16_SINT };
        const VkFormat b16u[4] = { VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16A16_UINT };
        const VkFormat b32s[4] = { VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT };
        const VkFormat b32u[4] = { VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT };
        switch (type)
        {
        case RKVkFormat::T_S8: case RKVkFormat::T_U8: return sign ? b8s[n - 1] : b8u[n - 1];
        case RKVkFormat::T_S16: case RKVkFormat::T_U16: return sign ? b16s[n - 1] : b16u[n - 1];
        default: return sign ? b32s[n - 1] : b32u[n - 1];
        }
    }
    switch (type)
    {
    case RKVkFormat::T_F32:
    {
        const VkFormat f[4] = { VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT };
        return f[n - 1];
    }
    case RKVkFormat::T_F16:
    {
        const VkFormat f[4] = { VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT };
        return f[n - 1];
    }
    case RKVkFormat::T_U8:
    {
        const VkFormat un[4] = { VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
        const VkFormat ui[4] = { VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8A8_UINT };
        const VkFormat us[4] = { VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8A8_USCALED };
        return integer ? ui[n - 1] : (normalized ? un[n - 1] : us[n - 1]);
    }
    case RKVkFormat::T_S8:
    {
        const VkFormat sn[4] = { VK_FORMAT_R8_SNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8A8_SNORM };
        const VkFormat si[4] = { VK_FORMAT_R8_SINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8A8_SINT };
        return integer ? si[n - 1] : sn[n - 1];
    }
    case RKVkFormat::T_U16:
    {
        const VkFormat un[4] = { VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16A16_UNORM };
        const VkFormat ui[4] = { VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16A16_UINT };
        const VkFormat us[4] = { VK_FORMAT_R16_USCALED, VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16B16_USCALED, VK_FORMAT_R16G16B16A16_USCALED };
        return integer ? ui[n - 1] : (normalized ? un[n - 1] : us[n - 1]);
    }
    case RKVkFormat::T_S16:
    {
        const VkFormat sn[4] = { VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16A16_SNORM };
        const VkFormat si[4] = { VK_FORMAT_R16_SINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16A16_SINT };
        const VkFormat ss[4] = { VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED };
        return integer ? si[n - 1] : (normalized ? sn[n - 1] : ss[n - 1]);
    }
    case RKVkFormat::T_U32:
    {
        const VkFormat ui[4] = { VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT };
        return ui[n - 1];
    }
    case RKVkFormat::T_S32:
    {
        const VkFormat si[4] = { VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT };
        return si[n - 1];
    }
    default:
        warn_once("vertex attribute type", type);
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

U32 attrib_type_bytes(U8 type)
{
    switch (type)
    {
    case RKVkFormat::T_S8: case RKVkFormat::T_U8: return 1;
    case RKVkFormat::T_S16: case RKVkFormat::T_U16: case RKVkFormat::T_F16: return 2;
    default: return 4;
    }
}

// F3.1: vertices that travel inside a draw record (immediate mode): set around prepare_draw by draw_scratch, read by build_vertex_input
struct ScratchVerts
{
    S32 mCount = 0;
    U32 mMask = 0;                  // RKVkAsync::ScratchAttr bits (bit = attribute location)
    const U8* mBytes = nullptr;     // positions (16 bytes each), texcoords (8), colours (4), one run after the other
};
thread_local const ScratchVerts* sScratchVerts = nullptr;

// the vertex input of a scratch draw: the vertices are copied to the frame's vertex scratch; the locations the record supplies read it, the others read the constant attribute
bool build_scratch_input(Renderer& r, Program& program, VertexInput& vi)
{
    const ScratchVerts& sv = *sScratchVerts;
    const ProgramInfo& info = program.getInfo();
    const size_t n = (size_t)sv.mCount;
    const size_t pos_bytes = n * 16, uv_bytes = (sv.mMask & RKVkAsync::SCRATCH_TEXCOORD0) ? n * 8 : 0, col_bytes = (sv.mMask & RKVkAsync::SCRATCH_COLOR) ? n * 4 : 0;
    Renderer::ScratchAlloc sa = r.allocVertexScratch(pos_bytes + uv_bytes + col_bytes);
    if (!sa.mPtr)
    {
        return false;
    }
    memcpy(sa.mPtr, sv.mBytes, pos_bytes + uv_bytes + col_bytes);
    // the attribute locations are the vertex buffer's attribute types (position 0, texcoord0 2, colour 6); one binding each, stride = element size
    struct Src { U32 mLocation; U32 mBit; VkDeviceSize mOffset; U32 mStride; S32 mSize; U8 mType; bool mNormalized; };
    const Src srcs[3] = {
        { 0, RKVkAsync::SCRATCH_POSITION, 0, 16, 3, RKVkFormat::T_F32, false },
        { 2, RKVkAsync::SCRATCH_TEXCOORD0, pos_bytes, 8, 2, RKVkFormat::T_F32, false },
        { 6, RKVkAsync::SCRATCH_COLOR, pos_bytes + uv_bytes, 4, 4, RKVkFormat::T_U8, true },
    };
    for (size_t a = 0; a < info.mAttributes.size(); ++a)
    {
        const U32 loc = info.mAttributeLocations[a];
        if (loc >= 16)
        {
            continue;
        }
        const Src* src = nullptr;
        for (const Src& s : srcs)
        {
            if (s.mLocation == loc && (sv.mMask & s.mBit))
            {
                src = &s;
            }
        }
        VertexInput::Binding b;
        VertexInput::Attribute va;
        va.mLocation = loc;
        va.mOffset = 0;
        if (src)
        {
            b.mBuffer = sa.mBuffer;
            b.mOffset = sa.mOffset + src->mOffset;
            b.mStride = src->mStride;
            const std::string& stype = info.mAttributeTypes[a];
            const char numeric = stype.empty() ? 'f' : (stype[0] == 'u' ? 'u' : (stype[0] == 'i' ? 'i' : 'f'));
            va.mFormat = vertex_format(src->mSize, src->mType, src->mNormalized, false, numeric);
        }
        else
        {
            Renderer::ScratchAlloc ca = r.allocVertexScratch(16);
            if (!ca.mPtr)
            {
                return false;
            }
            memcpy(ca.mPtr, sGL.mConstAttrib[loc], 16);
            b.mBuffer = ca.mBuffer;
            b.mOffset = ca.mOffset;
            b.mStride = 0;
            va.mFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
        }
        va.mBinding = (U32)vi.mBindings.size();
        vi.mBindings.push_back(b);
        vi.mAttributes.push_back(va);
    }
    return vi.mBindings.size() <= 16;
}

// Builds the vertex input for the current VAO and the program's attributes.
bool build_vertex_input(Renderer& r, Program& program, VertexInput& vi, std::vector<U32>& used_buffers)
{
    if (sScratchVerts)
    {
        return build_scratch_input(r, program, vi);
    }
    const BoundVertices& vao = gPassState.mBound;
    const ProgramInfo& info = program.getInfo();
    // bindings made so far: buffer, stride, byte offset of the binding inside the buffer
    struct BindingKey { U32 mBuffer; S32 mStride; U64 mBase; U32 mBinding; };
    BindingKey made[16];
    U32 made_count = 0;
    // <FS> the attributes of a draw mostly come from one buffer: it is looked up once, and marked as used right here (mark_used used to look every buffer up again)
    U32 last_name = 0;
    auto last_it = sGL.mBuffers.end();
    const U64 frame_now = Context::instance().getFrameNumber();

    for (size_t a = 0; a < info.mAttributes.size(); ++a)
    {
        const U32 loc = info.mAttributeLocations[a];
        if (loc >= 16)
        {
            continue;
        }
        const BoundAttrib& at = vao.mAttrib[loc];
        auto bit = sGL.mBuffers.end();
        bool from_buffer = false;
        if (at.mEnabled && at.mBuffer)
        {
            if (at.mBuffer != last_name)
            {
                last_name = at.mBuffer;
                last_it = sGL.mBuffers.find(at.mBuffer);
            }
            bit = last_it;
            from_buffer = bit != sGL.mBuffers.end() && bit->second.mVk.valid();
        }
        if (from_buffer)
        {
            bit->second.mLastUseFrame = frame_now;
            const U32 tb = attrib_type_bytes(at.mType);
            const S32 stride = at.mStride ? at.mStride : (S32)(tb * (U32)at.mSize);
            // Vulkan limits attribute offsets to a couple of KB. An offset at least as large as the stride is the
            // start of a separate array inside the buffer: it becomes the binding's offset instead.
            const bool separate_array = at.mOffset >= (U64)stride;
            const U64 base = separate_array ? at.mOffset : 0;
            const U32 attr_offset = separate_array ? 0 : (U32)at.mOffset;
            U32 binding = ~0u;
            for (U32 m = 0; m < made_count; ++m)
            {
                if (made[m].mBuffer == at.mBuffer && made[m].mStride == stride && made[m].mBase == base)
                {
                    binding = made[m].mBinding;
                    break;
                }
            }
            if (binding == ~0u)
            {
                binding = (U32)vi.mBindings.size();
                VertexInput::Binding b;
                b.mBuffer = bit->second.mVk.mBuffer;
                b.mOffset = base + bit->second.mArena.mOffset;
                b.mStride = (U32)stride;
                vi.mBindings.push_back(b);
                if (made_count < 16) made[made_count++] = { at.mBuffer, stride, base, binding };
                used_buffers.push_back(at.mBuffer);
            }
            VertexInput::Attribute va;
            va.mLocation = loc;
            va.mBinding = binding;
            const std::string& stype = info.mAttributeTypes[a];
            const char numeric = stype.empty() ? 'f' : (stype[0] == 'u' ? 'u' : (stype[0] == 'i' ? 'i' : 'f'));
            va.mFormat = vertex_format(at.mSize, at.mType, at.mNormalized, at.mInteger, numeric);
            va.mOffset = attr_offset;
            vi.mAttributes.push_back(va);
        }
        else
        {
            // attribute array disabled: the shader reads the constant set with glVertexAttrib4f
            Renderer::ScratchAlloc sa = r.allocVertexScratch(16);
            if (!sa.mPtr)
            {
                return false;
            }
            memcpy(sa.mPtr, sGL.mConstAttrib[loc], 16);
            VertexInput::Binding b;
            b.mBuffer = sa.mBuffer;
            b.mOffset = sa.mOffset;
            b.mStride = 0;
            const U32 binding = (U32)vi.mBindings.size();
            vi.mBindings.push_back(b);
            VertexInput::Attribute va;
            va.mLocation = loc;
            va.mBinding = binding;
            va.mFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
            va.mOffset = 0;
            vi.mAttributes.push_back(va);
        }
    }
    return vi.mBindings.size() <= 16;
}


} // anonymous namespace

namespace { void flush_buffer_updates(bool frame_end = false); }


namespace
{

// hands the bound named uniform blocks to the renderer
void sync_uniform_blocks(Renderer& r, std::vector<U32>& used_buffers)
{
    for (U32 i = 0; i < 4; ++i)
    {
        if (RKVkPassCensus::sOn && gPassState.mUboBinding[i]) RKVkPassCensus::uboRead(i);
        auto it = gPassState.mUboBinding[i] ? sGL.mBuffers.find(gPassState.mUboBinding[i]) : sGL.mBuffers.end();
        if (it != sGL.mBuffers.end() && it->second.mVk.valid())
        {
            it->second.mLastUseFrame = Context::instance().getFrameNumber();      // <FS> (mark_used no longer walks the buffers of a draw)
            r.setUniformBuffer(i, it->second.mVk.mBuffer, it->second.mVk.mSize);
            used_buffers.push_back(it->first);
        }
        else
        {
            r.setUniformBuffer(i, VK_NULL_HANDLE, 0);
        }
    }
}

// common work before a draw; returns false if the draw cannot be mirrored
bool prepare_draw(VertexInput& vi, std::vector<U32>& used_buffers)
{
    RKVkBridge::gLastLap = 200;
    if (!RKVkBridge::inFrame())
    {
        ++sStats.mNotInFrame;
        return false;
    }
    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (!program || !program->isValid())
    {
        ++sDrawsSkipped;
        ++sStats.mNoProgram;
        return false;
    }
    sDbgMatch = !sDbgFilter.empty() && program->getName().find(sDbgFilter) != std::string::npos;
    RKVkBridge::gLastLap = 201;
    {
        RKVkBridge::PhaseTimer phase(RKVkBridge::PH_D_TARGET);
        if (!sync_target())
        {
            ++sDrawsSkipped;
            ++sStats.mNoTarget;
            ++sStats.mSkippedPerProgram[program->getName() + " (no target)"];
            return false;
        }
    }
    RKVkBridge::gLastLap = 202;
    {
        RKVkBridge::PhaseTimer phase(RKVkBridge::PH_D_STATE);
        sync_draw_state(r, gPassState.mHasDepth);
    }
    RKVkBridge::gLastLap = 203;
    {
        RKVkBridge::PhaseTimer phase(RKVkBridge::PH_D_TEX);
        sync_textures(r, *program);
    }
    RKVkBridge::gLastLap = 204;
    if (sStatsEnabled)
    {
        RKVkBridge::PhaseTimer phase(RKVkBridge::PH_D_STATS);
        std::string key = program->getName() + " -> ";
        if (gPassState.mDrawFbo == 0) key += "SCREEN";
        for (U32 tname : gPassState.mCurTargets) key += std::to_string(tname) + " ";
        key += "<- ";
        const ProgramInfo& gi = program->getInfo();
        for (size_t k = 0; k < gi.mSamplers.size(); ++k)
        {
            const U32 unit = program->getSamplerUnit(k);
            if (unit >= 32) continue;
            U32 bound = 0;
            for (U32 c = 0; c < 8 && !bound; ++c)
            {
                const std::string& ty = gi.mSamplers[k].mType;
                const bool cube = ty.find("Cube") != std::string::npos, arr = ty.find("Array") != std::string::npos;
                const U32 want = ty.find("CubeArray") != std::string::npos ? 2 : cube ? 1 : arr ? 3 : ty.find("3D") != std::string::npos ? 4 : 0;
                bound = unit_texture(unit, want);
                break;
            }
            if (bound && gFrameState.mTargets.count(bound)) key += std::to_string(bound) + " ";
        }
        auto git = sStats.mGraph.find(key);
        if (git == sStats.mGraph.end())
        {
            sStats.mGraphOrder.push_back(key);
            sStats.mGraph[key] = 1;
        }
        else
        {
            ++git->second;
        }
    }
    if (sStatsEnabled && gPassState.mDrawFbo == 0 && sStats.mBackbufferEvents.size() < 4000)
    {
        std::string e = program->getName();
        if (e != "UI Shader" && e.compare(0, 3, "HUD") != 0)
        {
            const ProgramInfo& pi = program->getInfo();
            for (size_t k = 0; k < pi.mSamplers.size(); ++k)
            {
                const U32 unit = program->getSamplerUnit(k);
                if (unit >= 32) continue;
                U32 cls = 0;
                const std::string& ty = pi.mSamplers[k].mType;
                if (ty.find("CubeArray") != std::string::npos) cls = 2;
                else if (ty.find("Cube") != std::string::npos) cls = 1;
                else if (ty.find("2DArray") != std::string::npos) cls = 3;
                e += " [" + pi.mSamplers[k].mName + "=" + std::to_string(unit_texture(unit, cls)) + "]";
            }
        }
        sStats.mBackbufferEvents.push_back(e);
    }
    {
        RKVkBridge::PhaseTimer phase(RKVkBridge::PH_D_UBO);
        sync_uniform_blocks(r, used_buffers);
    }
    RKVkBridge::gLastLap = 205;
    RKVkBridge::PhaseTimer phase(RKVkBridge::PH_D_VERTEX);
    if (!build_vertex_input(r, *program, vi, used_buffers))
    {
        ++sDrawsSkipped;
        ++sStats.mNoVertexInput;
        ++sStats.mSkippedPerProgram[program->getName() + " (vertex input)"];
        return false;
    }
    return true;
}

// ---- device-local buffers: writes become GPU copies, recorded when a draw is about to read the buffer ----
std::vector<U32> sPendingBufs;       // the buffers whose Buf::mPending is set
std::vector<U32> sResChanged;           // names of the buffers a resident fragment reads that changed since the ray membership was last looked at
U64 sResCause[3] = {};                  // writes of watched buffers by what changed: 0 epoch (storage given up or made again), 1 version (data written), 2 moves (same data in another range)
static U64 sGeoPinEpoch = 0;                 // <FS> S3: bumped when a pin a scene geometry fragment uses gets another bindless slot
void geo_buffer_gone_impl(U32 name);      // (defined with the scene geometry table below)
bool geo_in_flight_impl(U32 name, U64 frame, U64 min_listed = 0);
std::string geo_explain_address(unsigned long long at);
// <FS> the host-block race (doc/vulkan/crash-brief/ANALYSIS.md, doc/vulkan/PLAN-texture-handles.md 17.23) is closed by two rules that are not switches any more (they were, default on since 2026-10-26, and either one
// off brought the race back): the table draws read rows COPIED for the frame (the static G-buffer types and the alpha runs, as the rigged ones always did) and never a table the worker rewrites in place while frames are
// in flight; and a buffer renamed in this frame is not renamed again by every further write of the frame unless a fragment listed it after the rename (the chains of 5 to 53 renames that emptied the host arena in one frame)
std::vector<U32> sGeoChanged;           // S3: names of the buffers a scene geometry fragment reads whose storage changed (causes 0 and 2) since the last prepare
std::vector<U32> sResPairChanged;       // the names of the buffers a resident pair reads whose storage changed (causes 0 and 2) since the last refresh: res_refresh looks at the pairs of these names, not at every pair
bool res_in_flight_impl(U32 name, U64 rename_seq);
U64 res_refresh_seq();
inline void res_touched(const Buf& b, int cause)
{
    if (b.mResWatched) { sResChanged.push_back(b.mResName); ++sResCause[cause]; }
    if (b.mGeoWatched && cause != 1) { sGeoChanged.push_back(b.mResName); }
    if (b.mResPair && cause != 1) { sResPairChanged.push_back(b.mResName); }
}
U64 sBufferTopology = 0;                // see Buf::mRtWatched
std::vector<unsigned> sTopologyNames;  // the names behind the count (cleared when taken; sTopologyOverflow: too many)
bool sTopologyOverflow = false;
void note_topology_change(const Buf& b)
{
    ++sBufferTopology;
    if (sTopologyNames.size() < 4096)
    {
        sTopologyNames.push_back(b.mRtName);
    }
    else
    {
        sTopologyOverflow = true;
    }
}

struct BufTraffic;
void note_flush(bool frame_end, size_t buffers);

void flush_buffer_updates(bool frame_end)
{
    if (sPendingBufs.empty())
    {
        return;
    }
    const size_t pending = sPendingBufs.size();
    if (!Renderer::instance().flushBufferUpdates())
    {
        return;                         // no frame is being recorded: the writes stay queued
    }
    note_flush(frame_end, pending);
    Context::instance().flight(Context::FL_FLUSH, (unsigned long long)pending, frame_end ? 1ull : 0ull);
    for (U32 n : sPendingBufs)
    {
        auto it = sGL.mBuffers.find(n);
        if (it != sGL.mBuffers.end()) it->second.mPending = false;
    }
    sPendingBufs.clear();
}

// called before a draw is recorded: if it reads a buffer with an unrecorded write, record the writes first
void ensure_buffers_current(const std::vector<U32>& used, U32 element)
{
    if (sPendingBufs.empty())
    {
        return;
    }
    bool stale = false;
    for (U32 n : used)
    {
        auto it = sGL.mBuffers.find(n);
        if (it != sGL.mBuffers.end() && it->second.mPending) { stale = true; break; }
    }
    if (!stale && element)
    {
        auto it = sGL.mBuffers.find(element);
        stale = it != sGL.mBuffers.end() && it->second.mPending;
    }
    if (stale)
    {
        flush_buffer_updates();
    }
}

bool arena_enabled()
{
    static const bool on = []() { const char* e = getenv("RK_VK_ARENA"); return !(e && e[0] == '0'); }();
    return on;
}

// RK_VK_ARENA_POISON=1: a range that is given up is filled with 0xDEADBEEF in command order, so a draw or packet that still reads it shows garbage (not a stale picture)
bool arena_poison()
{
    static const bool on = []() { const char* e = getenv("RK_VK_ARENA_POISON"); return e && e[0] == '1'; }();
    return on;
}

// gives an arena range back (reusable once the GPU has finished the frames in flight)
void retire_range(ArenaRef& r)
{
    if (arena_poison())
    {
        static bool warned = false;
        if (!warned && Context::instance().asyncOn())
        {
            warned = true;
            LL_WARNS("Vulkan") << "RK_VK_ARENA_POISON with the ray scene on the compute queue (RK_VK_RT_EARLY 3): the fill is ordered against the graphics queue only, so a structure build running beside it can read the poison "
                               << "(a device lost in a build or a flicker of avatar shadows is then not proof of a late read). Use RK_VK_RT_EARLY=1 for the poison lap." << LL_ENDL;
        }
        Renderer::instance().fillBuffer(r.mBuffer, r.mOffset, (r.mSize + 3) & ~(VkDeviceSize)3, 0xDEADBEEFu);
        // the fill must be recorded before the range can be handed out again (a host range is rewritten by the CPU): name 0 makes the frame-end flush run
        sPendingBufs.push_back(0);
    }
    Context::instance().arenaFree(r);
}

// gives the storage of a buffer back: its arena range or its own Vulkan buffer
void release_storage(Buf& b)
{
    Context& ctx = Context::instance();
    if (b.mRtWatched)
    {
        note_topology_change(b);
    }
    if (b.mArena.valid())
    {
        retire_range(b.mArena);
        b.mVk = Buffer();
        ++b.mEpoch; res_touched(b, 0);
    }
    else if (b.mVk.valid())
    {
        ctx.destroyBuffer(b.mVk);
        ++b.mEpoch; res_touched(b, 0);
    }
}

// takes a range of the arena for a device-path buffer of 'size' bytes; true: b.mVk and b.mArena describe it
// kind Host: CPU-written memory (b.mVk.mMapped points at the range), for the small buffers
bool acquire_arena_storage(Buf& b, U64 size, ArenaKind kind)
{
    Context& ctx = Context::instance();
    ArenaRef ref;
    if (!ctx.arenaAlloc((VkDeviceSize)size, 16, kind, ref))
    {
        return false;
    }
    b.mArena = ref;
    b.mVk = Buffer();
    b.mVk.mBuffer = ref.mBuffer;
    b.mVk.mSize = (VkDeviceSize)size;
    b.mVk.mAddress = ref.mAddress;
    b.mVk.mMapped = ref.mMapped;
    ++b.mEpoch; res_touched(b, 0);
    if (b.mRtWatched)
    {
        note_topology_change(b);
    }
    return true;
}

// small vertex / index buffers (not uniform or pixel buffers) are ranges of host-written arena blocks; RK_VK_ARENA_HOST=0 gives each its own VkBuffer again
bool arena_host_enabled()
{
    static const bool on = []() { const char* e = getenv("RK_VK_ARENA_HOST"); return arena_enabled() && !(e && e[0] == '0'); }();
    return on;
}

U64 device_buffer_min_bytes()
{
    static const U64 v = []() {
        const char* e = getenv("RK_VK_DEVICE_BUF_MIN");
        return e ? (U64)atoll(e) : (U64)(128 * 1024);
    }();
    return v;
}

// <FS> the vertex and uniform buffers of a draw are marked as they are found (build_vertex_input, sync_uniform_blocks); only the element buffer is left, and only
// when the draw has one (glDrawArrays passes 0: it used to look up buffer 0 for nothing)
void mark_used(const std::vector<U32>& buffers, U32 element)
{
    (void)buffers;
    if (element)
    {
        auto eit = sGL.mBuffers.find(element);
        if (eit != sGL.mBuffers.end()) eit->second.mLastUseFrame = Context::instance().getFrameNumber();
    }
}

// writes into a GL buffer's host memory, renaming the Vulkan buffer first if a frame in flight may still read it
// how much time the buffer renames take (logged when it gets noticeable)
struct RenameStats
{
    U32 mCount = 0;
    U64 mBytes = 0;
    U64 mMicros = 0;
    U64 mShadowlessCopies = 0;
    U32 mChained = 0;                   // renames of a buffer that was already renamed in the same frame (the chain's second link and on)
    U32 mMaxChain = 0;                  // the longest chain of one buffer in one frame
    U32 mBlocks = 0;                    // host-written arena blocks created in the window
    std::chrono::steady_clock::time_point mWindowStart = std::chrono::steady_clock::now();
};
RenameStats sRenameStats;

// buffer traffic per VkPhases interval (arena baseline: how hot would the allocator and the retire list be)
struct BufTraffic
{
    U32 mSpecDevSame = 0, mSpecDevNew = 0, mSpecHost = 0;      // glBufferData: device path same size (kept), device path new allocation, host-visible path
    U64 mSpecDevNewBytes = 0, mSpecHostBytes = 0;
    U32 mSubDev = 0, mSubHost = 0;                             // glBufferSubData / write_buffer calls
    U64 mSubDevBytes = 0, mSubHostBytes = 0;
    U32 mFlushDraw = 0, mFlushFrameEnd = 0;                    // forced flushes of device-buffer writes (each ends the render pass and adds two full barriers)
    U64 mFlushBuffers = 0;                                     // buffers with pending writes, summed over the flushes
};
BufTraffic sBufTraffic;

void note_flush(bool frame_end, size_t buffers)
{
    if (frame_end) ++sBufTraffic.mFlushFrameEnd; else ++sBufTraffic.mFlushDraw;
    sBufTraffic.mFlushBuffers += buffers;
}

// RK_VK_PHASES: bytes written per buffer name in the interval, to find who writes every frame
struct WriterStat { U32 mWrites = 0; U64 mBytes = 0; U32 mFrames = 0; U64 mLastFrame = ~0ull; };      // mFrames: in how many different frames it was written
std::unordered_map<U32, WriterStat> sWriters;
const bool sWriterStatsOn = getenv("RK_VK_PHASES") != nullptr;

void report_renames()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - sRenameStats.mWindowStart < std::chrono::seconds(5))
    {
        return;
    }
    // (every 5 s, always: the exposure of the host-block race of doc/vulkan/PLAN-texture-handles.md 17.23 is the chains: a buffer renamed again and again in one frame empties the host arena and forces a new block)
    RK_DIAG("VkGL") << "rename chains in the last 5 s: " << sRenameStats.mCount << " renames, " << sRenameStats.mChained << " of them a repeat in the same frame, the longest chain " << sRenameStats.mMaxChain
                     << LL_ENDL;
    if (sRenameStats.mMicros > 20000)
    {
        U64 shadow_bytes = 0;
        for (const auto& kv : sGL.mBuffers) shadow_bytes += kv.second.mShadow.size();
        RK_DIAG("VkGL") << "buffer renames in the last 5 s: " << sRenameStats.mCount << " copies, " << (sRenameStats.mBytes >> 20) << " MB, "
                         << sRenameStats.mMicros / 1000 << " ms on the main thread (" << sRenameStats.mShadowlessCopies << " read from video memory); system memory copies hold "
                         << (shadow_bytes >> 20) << " MB" << LL_ENDL;
    }
    sRenameStats = RenameStats();
}

void write_buffer(U32 name, Buf& b, U64 offset, U64 size, const void* data, bool whole)
{
    if (sWriterStatsOn)
    {
        WriterStat& w = sWriters[name];
        ++w.mWrites;
        w.mBytes += size;
        const U64 wf = Context::instance().getFrameNumber();
        if (w.mLastFrame != wf)
        {
            w.mLastFrame = wf;
            ++w.mFrames;
        }
    }
    if (b.mDevicePath)
    {
        ++sBufTraffic.mSubDev;
        sBufTraffic.mSubDevBytes += size;
        ++b.mVersion; res_touched(b, 1);
        if (b.mVk.valid() && data && size && offset + size <= b.mVk.mSize)
        {
            Renderer::instance().updateBuffer(b.mVk.mBuffer, b.mArena.mOffset + offset, size, data);
            if (!b.mPending)
            {
                b.mPending = true;
                sPendingBufs.push_back(name);
            }
        }
        return;
    }
    ++sBufTraffic.mSubHost;
    sBufTraffic.mSubHostBytes += size;
    ++b.mVersion; res_touched(b, 1);
    Context& ctx = Context::instance();
    const U64 frame = ctx.getFrameNumber();
    const bool in_flight = (b.mLastUseFrame != ~0ull && !ctx.frameKnownFinished(b.mLastUseFrame))
        || (b.mGeoWatched && geo_in_flight_impl(b.mResName, frame, b.mRenamedFrame != ~0ull ? b.mRenamedFrame : 0ull))
        || (b.mResPair && res_in_flight_impl(name, b.mRenameSeq));
    ctx.flight(Context::FL_BUF_WRITE, (unsigned long long)name, offset, size, (unsigned long long)b.mVk.mAddress | (in_flight ? 1ull : 0ull));
    if (in_flight && b.mVk.valid())
    {
        const auto t0 = std::chrono::steady_clock::now();
        Buffer fresh;
        ArenaRef fresh_range;
        bool renamed = false;
        if (b.mArena.valid())
        {
            // a new range of the arena instead of a new VkBuffer; the old range goes back once the frames in flight are done
            if (ctx.arenaAlloc(b.mSize, 16, ArenaKind::Host, fresh_range))
            {
                const size_t keep = (size_t)std::min<U64>(b.mSize, b.mVk.mSize);
                if (!whole)
                {
                    if (b.mShadow.size() >= keep)
                    {
                        memcpy(fresh_range.mMapped, b.mShadow.data(), keep);
                    }
                    else
                    {
                        memcpy(fresh_range.mMapped, b.mVk.mMapped, keep);
                        ++sRenameStats.mShadowlessCopies;
                    }
                }
                ctx.flight(Context::FL_BUF_RENAME, (unsigned long long)name, (unsigned long long)b.mArena.mAddress, (unsigned long long)fresh_range.mAddress, (unsigned long long)b.mSize);
                retire_range(b.mArena);
                b.mArena = fresh_range;
                b.mVk = Buffer();
                b.mVk.mBuffer = fresh_range.mBuffer;
                b.mVk.mSize = (VkDeviceSize)b.mSize;
                b.mVk.mAddress = fresh_range.mAddress;
                b.mVk.mMapped = fresh_range.mMapped;
                ++b.mMoves; res_touched(b, 2);
                if (b.mRtWatched)
                {
                    note_topology_change(b);
                }
                b.mLastUseFrame = ~0ull;
                b.mRenameSeq = res_refresh_seq();
                b.mRenamesInFrame = (b.mRenamedFrame == frame) ? b.mRenamesInFrame + 1 : 1;
                sRenameStats.mChained += b.mRenamesInFrame > 1;
                sRenameStats.mMaxChain = std::max(sRenameStats.mMaxChain, b.mRenamesInFrame);
                b.mRenamedFrame = frame;
                ++sRenameStats.mCount;
                sRenameStats.mBytes += keep;
                renamed = true;
            }
        }
        else if (ctx.createBuffer(b.mSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                             Context::Memory::UploadDevice, fresh))
        {
            const size_t keep = (size_t)std::min<U64>(b.mSize, b.mVk.mSize);
            if (!whole)
            {
                if (b.mShadow.size() >= keep)
                {
                    memcpy(fresh.mMapped, b.mShadow.data(), keep);
                }
                else
                {
                    memcpy(fresh.mMapped, b.mVk.mMapped, keep);     // no copy in system memory: the slow way
                    ++sRenameStats.mShadowlessCopies;
                }
            }
            ctx.destroyBuffer(b.mVk);
            b.mVk = fresh;
            b.mLastUseFrame = ~0ull;
            b.mRenameSeq = res_refresh_seq();
            ++sRenameStats.mCount;
            sRenameStats.mBytes += keep;
            renamed = true;
        }
        if (!renamed)
        {
            // GPU-LIFETIMES.md finding 5.4: no new range could be had for a buffer a frame in flight may read: the write below goes in place, under that frame (healthy = 0)
            static U64 in_place = 0;
            ++in_place;
            if (in_place <= 20 || in_place % 2000 == 0)
            {
                LL_WARNS("Vulkan") << "write_buffer: buffer " << name << " (" << b.mSize << " bytes) is in flight and no new range could be made: written in place (" << in_place << " so far)" << LL_ENDL;
            }
        }
        sRenameStats.mMicros += (U64)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        report_renames();
    }
    if (b.mVk.valid() && data && offset + size <= b.mVk.mSize)
    {
        memcpy((U8*)b.mVk.mMapped + offset, data, (size_t)size);
        if (b.mShadow.size() >= offset + size)
        {
            memcpy(b.mShadow.data() + offset, data, (size_t)size);
        }
    }
}

} // anonymous namespace

//-----------------------------------------------------------------------------------------------------
// hooks: textures
//-----------------------------------------------------------------------------------------------------

void create_textures(S32 n, U32* textures)
{
    for (S32 i = 0; i < n; ++i)
    {
        sGL.mTextures[textures[i]].mName = textures[i];
    }
}

static U64 sPacketTextureGeneration = 0;     // <FS> bumped when a texture entry goes: the packet records' lookup cache starts over

namespace { void pin_lost(Tex& t, U32 name); }

void destroy_textures(S32 n, const U32* textures)
{
    for (S32 i = 0; i < n; ++i)
    {
        auto it = sGL.mTextures.find(textures[i]);
        if (it != sGL.mTextures.end())
        {
            pin_lost(it->second, it->first);
            if (it->second.mHandle)
            {
                Renderer::instance().handleRelease(0, it->second.mHandle);      // (rows that still name it see the placeholder; the number comes back when the frames that may read it have finished)
                it->second.mHandle = 0;
            }
            destroy_tex_images(it->second);
            tex_forget(it->first);
            sGL.mTextures.erase(it);
            ++gPassState.mTargetEpoch;
            ++sPacketTextureGeneration;
        }
        for (U32& n : gPassState.mUnitTex)
        {
            if (n == textures[i]) n = 0;
        }
        for (auto& f : sGL.mFbos)
        {
            for (auto& a : f.second.mColor) if (a.mTexture == textures[i]) a.mTexture = 0;
            if (f.second.mDepth.mTexture == textures[i]) f.second.mDepth.mTexture = 0;
        }
    }
}

void slot_set(unsigned unit, unsigned name)
{
    if (unit < 32)
    {
        if (RKVkPassCensus::sOn) RKVkPassCensus::unitSet(unit);
        gPassState.mUnitTex[unit] = name;
        if (name)
        {
            sGL.mTextures[name].mName = name;     // a name that was never generated is still a texture (the first edit makes it)
        }
    }
}

void edit_image2D(RKVkFormat::Target tg, S32 level, RKVkFormat::Store st, S32 width, S32 height, RKVkFormat::Transfer tr, const void* pixels)
{
    Tex* t = edit_texture();
    if (!t || width <= 0 || height <= 0)
    {
        return;
    }
    if (level == 0 && !ensure_image(*t, tg, st, (U32)width, (U32)height, tg.mDim == RKVkFormat::DIM_CUBE ? 6 : 1))
    {
        return;
    }
    if (level == 0 && !pixels && t->mImage.valid() && t->mImage.mLayout == VK_IMAGE_LAYOUT_UNDEFINED)
    {
        t->mImage.mZeroOnFirstUse = true;       // allocation only: GL would hand back zeros
    }
    upload_level(*t, tg, level, 0, 0, 0, (U32)width, (U32)height, 1, tr, pixels);
}

void edit_image3D(RKVkFormat::Target tg, S32 level, RKVkFormat::Store st, S32 width, S32 height, S32 depth, RKVkFormat::Transfer tr, const void* pixels)
{
    Tex* t = edit_texture();
    if (!t || width <= 0 || height <= 0 || depth <= 0)
    {
        return;
    }
    if (level == 0 && !ensure_image(*t, tg, st, (U32)width, (U32)height, (U32)depth))
    {
        return;
    }
    if (level == 0 && !pixels && t->mImage.valid() && t->mImage.mLayout == VK_IMAGE_LAYOUT_UNDEFINED)
    {
        t->mImage.mZeroOnFirstUse = true;
    }
    upload_level(*t, tg, level, 0, 0, 0, (U32)width, (U32)height, (U32)depth, tr, pixels);
}

void edit_subimage2D(RKVkFormat::Target tg, S32 level, S32 xoffset, S32 yoffset, S32 width, S32 height, RKVkFormat::Transfer tr, const void* pixels)
{
    Tex* t = edit_texture();
    if (t)
    {
        upload_level(*t, tg, level, xoffset, yoffset, 0, (U32)width, (U32)height, 1, tr, pixels);
    }
}

void edit_subimage3D(RKVkFormat::Target tg, S32 level, S32 xoffset, S32 yoffset, S32 zoffset, S32 width, S32 height, S32 depth, RKVkFormat::Transfer tr, const void* pixels)
{
    Tex* t = edit_texture();
    if (t)
    {
        upload_level(*t, tg, level, xoffset, yoffset, zoffset, (U32)width, (U32)height, (U32)depth, tr, pixels);
    }
}

void edit_compressed2D(RKVkFormat::Target tg, S32 level, RKVkFormat::Store st, S32 width, S32 height, S32 imageSize, const void* data)
{
    Tex* t = edit_texture();
    if (!t || width <= 0 || height <= 0)
    {
        return;
    }
    if (level == 0 && !ensure_image(*t, tg, st, (U32)width, (U32)height, tg.mDim == RKVkFormat::DIM_CUBE ? 6 : 1))
    {
        return;
    }
    const void* src = data;
    if (src && t->mImage.valid() && level > 0 && (U32)level >= t->mLevels)
    {
        grow_levels(*t);
    }
    if (!t->mImage.valid() || level < 0 || (U32)level >= t->mLevels)
    {
        return;
    }
    // <FS> BC7 at decode: the same bookkeeping as upload_level, which this path skipped (a chain uploaded level by level counted as holding no data and drew white, 2026-10-29)
    if ((U32)level == t->mValidLevels)
    {
        ++t->mValidLevels;
        pin_touch(*t);
    }
    if (!src)
    {
        return;
    }
    t->note(4, level, width);
    const U32 layer = tg.mFace >= 0 ? (U32)tg.mFace : 0;
    Renderer::instance().uploadTexture(t->mImage, (U32)level, layer, 0, 0, (U32)width, (U32)height, 1, src, (VkDeviceSize)imageSize);
}

// one sampler / level / swizzle setting of the texture being edited
void edit_setting(const RKVkFormat::Setting& st)
{
    using namespace RKVkFormat;
    Tex* t = edit_texture();
    if (!t)
    {
        return;
    }
    SamplerParams& sp = t->mSampler;
    switch (st.mParam)
    {
    case P_MIN_FILTER: sp.mMin = (Filter)st.mValue; break;
    case P_MAG_FILTER: sp.mMag = (Filter)st.mValue; break;
    case P_WRAP_S: sp.mWrapS = (Wrap)st.mValue; break;
    case P_WRAP_T: sp.mWrapT = (Wrap)st.mValue; break;
    case P_WRAP_R: sp.mWrapR = (Wrap)st.mValue; break;
    case P_COMPARE_MODE: sp.mCompare = st.mValue != 0; break;
    case P_COMPARE_FUNC: sp.mCompareFunc = (Compare)st.mValue; break;
    case P_ANISOTROPY: sp.mAnisotropy = st.mFloat; break;
    case P_BASE_LEVEL: sp.mBaseLevel = st.mInt; break;
    case P_MAX_LEVEL: sp.mMaxLevel = st.mInt; break;
    case P_SWIZZLE_R: case P_SWIZZLE_G: case P_SWIZZLE_B: case P_SWIZZLE_A:
        t->mSwizzle[st.mParam - P_SWIZZLE_R] = (Swizzle)st.mValue;
        t->mSwizzleSet = true;
        rebuild_sampling_view(*t);
        break;
    default: break;
    }
    pin_touch(*t);
}

void edit_mipmap()
{
    Tex* t = edit_texture();
    if (t && t->mImage.valid() && grow_levels(*t))
    {
        Renderer::instance().generateMipmaps(t->mImage);
        t->note(8, 0, 0);
        t->mValidLevels = t->mLevels;
        pin_touch(*t);
    }
}

static void copy_to_texture(RKVkFormat::Target tg, S32 level, S32 xoffset, S32 yoffset, S32 zoffset, S32 x, S32 y, S32 width, S32 height, U32 source_fbo)
{
    Tex* t = edit_texture();
    Image* src = read_image(source_fbo);
    if (!t || !t->mImage.valid() || !src || !RKVkBridge::inFrame())
    {
        ++((!t || !t->mImage.valid()) ? sCopyDropTex : !src ? sCopyDropSrc : sCopyDropFrame);
        // <FS> Rekindled 2026-11-24, a test (RK_VK_CUBEDUMP set): a copy that is refused, the first 100
        static const bool copy_log_on = getenv("RK_VK_CUBEDUMP") != nullptr;
        static int copy_log_count = 0;
        if (copy_log_on && copy_log_count < 100)
        {
            ++copy_log_count;
            LL_INFOS("VkGen") << "copy refused: " << ((!t || !t->mImage.valid()) ? "no texture image" : !src ? "no source image" : "not in a frame") << " (zoffset " << zoffset << ", level " << level << ", source " << source_fbo << ")" << LL_ENDL;
        }
        return;
    }
    {
        static const bool copy_ok_on = getenv("RK_VK_CUBEDUMP") != nullptr;
        static int copy_ok_count = 0;
        if (copy_ok_on && width <= 64 && zoffset >= 0 && copy_ok_count < 60 && t->mDim == RKVkFormat::DIM_CUBE_ARRAY)
        {
            ++copy_ok_count;
            LL_INFOS("VkGen") << "copy ok: layer " << zoffset << ", level " << level << ", " << width << "x" << height << " from source " << source_fbo << LL_ENDL;
        }
    }
    if (level > 0 && !grow_levels(*t))
    {
        return;
    }
    U32 layer = 0;
    if (tg.mFace >= 0) layer = (U32)tg.mFace;
    else if (t->mDim == RKVkFormat::DIM_2D_ARRAY || t->mDim == RKVkFormat::DIM_CUBE_ARRAY) layer = (U32)zoffset;
    Renderer::instance().copyRegion(*src, x, y, t->mImage, (U32)level, layer, xoffset, yoffset, width, height);
    pin_touch(*t);
    ++sCopies;
}



void copy_image_2d(RKVkFormat::Target tg, S32 level, RKVkFormat::Store st, S32 x, S32 y, S32 width, S32 height, U32 source_fbo)
{
    Tex* t = edit_texture();
    if (!t || width <= 0 || height <= 0)
    {
        return;
    }
    if (level == 0 && !ensure_image(*t, tg, st, (U32)width, (U32)height, 1))
    {
        return;
    }
    copy_to_texture(tg, level, 0, 0, 0, x, y, width, height, source_fbo);
}

//-----------------------------------------------------------------------------------------------------
// F1.2: texture edits that name their texture (RKVkTex). The scope replaces "the texture bound on the active unit".
//-----------------------------------------------------------------------------------------------------

namespace
{
struct EditScope
{
    U32 mPrev;
    const RKVkTex::PixelStore* mPrevPS;
    EditScope(U32 id, const RKVkTex::PixelStore* ps = nullptr) : mPrev(tlsEditTex), mPrevPS(tlsEditPS)
    {
        if (id)
        {
            sGL.mTextures[id].mName = id;      // the object is made on first use
        }
        tlsEditTex = id;
        tlsEditPS = ps ? ps : tlsEditPS;
    }
    ~EditScope() { tlsEditTex = mPrev; tlsEditPS = mPrevPS; }
};
}

void tex_image2D(unsigned id, const RKVkTex::PixelStore& ps, RKVkFormat::Target tg, int level, RKVkFormat::Store st, int width, int height, RKVkFormat::Transfer tr, const void* pixels)
{
    EditScope s(id, &ps);
    edit_image2D(tg, level, st, width, height, tr, pixels);
}

void tex_image3D(unsigned id, const RKVkTex::PixelStore& ps, RKVkFormat::Target tg, int level, RKVkFormat::Store st, int width, int height, int depth, RKVkFormat::Transfer tr, const void* pixels)
{
    EditScope s(id, &ps);
    edit_image3D(tg, level, st, width, height, depth, tr, pixels);
}

void tex_subimage2D(unsigned id, const RKVkTex::PixelStore& ps, RKVkFormat::Target tg, int level, int xoffset, int yoffset, int width, int height, RKVkFormat::Transfer tr, const void* pixels)
{
    EditScope s(id, &ps);
    edit_subimage2D(tg, level, xoffset, yoffset, width, height, tr, pixels);
}

void tex_subimage3D(unsigned id, const RKVkTex::PixelStore& ps, RKVkFormat::Target tg, int level, int xoffset, int yoffset, int zoffset, int width, int height, int depth, RKVkFormat::Transfer tr, const void* pixels)
{
    EditScope s(id, &ps);
    edit_subimage3D(tg, level, xoffset, yoffset, zoffset, width, height, depth, tr, pixels);
}

void tex_compressed2D(unsigned id, const RKVkTex::PixelStore& ps, RKVkFormat::Target tg, int level, RKVkFormat::Store st, int width, int height, int imageSize, const void* data)
{
    EditScope s(id, &ps);
    edit_compressed2D(tg, level, st, width, height, imageSize, data);
}

void tex_params(unsigned id, const RKVkFormat::Setting* settings, unsigned count)
{
    EditScope s(id);
    for (unsigned i = 0; i < count; ++i)
    {
        edit_setting(settings[i]);
    }
}

void tex_swizzle(unsigned id, const RKVkFormat::Swizzle* rgba)
{
    EditScope s(id);
    Tex* t = edit_texture();
    if (t)
    {
        for (U32 i = 0; i < 4; ++i)
        {
            t->mSwizzle[i] = rgba[i];
        }
        t->mSwizzleSet = true;
        rebuild_sampling_view(*t);
    }
}

void tex_mipmap(unsigned id)
{
    EditScope s(id);
    edit_mipmap();
}

// <FS> native-vk (texture handles H2): the image prepared under `staged` becomes the image of the texture `id`. The texture keeps its entry, its pin, its slot hints and its place in every
// record; what changes is the image (the old one goes through destroy_tex_images) and the state that describes it; its handle shows the new image from the next refresh (pin_touch, below).
void tex_commit_image(unsigned id, unsigned staged)
{
    if (!id || !staged || id == staged)
    {
        return;
    }
    auto sit = sGL.mTextures.find(staged);
    if (sit == sGL.mTextures.end())
    {
        return;                 // (nothing was prepared: a failed upload)
    }
    auto dit = sGL.mTextures.find(id);
    if (dit == sGL.mTextures.end())
    {
        const U32 gone = staged;
        destroy_textures(1, &gone);         // (the texture was deleted while its new image was prepared)
        return;
    }
    Tex& d = dit->second;
    Tex& st = sit->second;
    destroy_tex_images(d);
    d.mImage = st.mImage;
    Renderer::instance().retargetDeferredUploads(&st.mImage, &d.mImage);       // (uploads still queued for the staged image: see retargetDeferredUploads)
    d.note(6, (S32)staged, (S32)st.mValidLevels);
    d.mViews = std::move(st.mViews);
    d.mDim = st.mDim;
    d.mWidth = st.mWidth; d.mHeight = st.mHeight; d.mDepth = st.mDepth;
    d.mLevels = st.mLevels;
    d.mStore = st.mStore;
    d.mFormat = st.mFormat;
    d.mSampler = st.mSampler;
    d.mValidLevels = st.mValidLevels;
    for (int k = 0; k < 4; ++k) d.mSwizzle[k] = st.mSwizzle[k];
    d.mSwizzleSet = st.mSwizzleSet;
    d.mVkSampler = VK_NULL_HANDLE;
    d.mSamplerSig = 0;
    st.mImage = Image();                // (the image moved: the staged entry goes without destroying it)
    st.mViews.clear();
    const U32 staged_name = staged;
    destroy_textures(1, &staged_name);
    ++sCommits;
    ++gPassState.mTargetEpoch;
    ++sPacketTextureGeneration;
    pin_touch(d);
}

void tex_drop_levels(unsigned id, int levels)
{
    EditScope s(id);
    Tex* t = edit_texture();
    if (!t || levels <= 0 || !drop_levels(*t, (U32)levels))
    {
        ++sLevelDropsRefused;
        return;
    }
    ++sLevelDrops;
}

void tex_copy_sub(unsigned id, RKVkFormat::Target tg, int level, int xoffset, int yoffset, int zoffset, int x, int y, int width, int height, unsigned source)
{
    EditScope s(id);
    copy_to_texture(tg, level, xoffset, yoffset, zoffset, x, y, width, height, source);
}

void tex_copy_image(unsigned id, RKVkFormat::Target tg, int level, RKVkFormat::Store st, int x, int y, int width, int height, unsigned source)
{
    EditScope s(id);
    copy_image_2d(tg, level, st, x, y, width, height, source);
}

//-----------------------------------------------------------------------------------------------------
// hooks: framebuffers
//-----------------------------------------------------------------------------------------------------

void create_targets(S32 n, U32* framebuffers)
{
    for (S32 i = 0; i < n; ++i)
    {
        sGL.mFbos[framebuffers[i]];
    }
}

void destroy_targets(S32 n, const U32* framebuffers)
{
    for (S32 i = 0; i < n; ++i)
    {
        sGL.mFbos.erase(framebuffers[i]);
        ++gPassState.mTargetEpoch;
        if (gPassState.mDrawFbo == framebuffers[i]) gPassState.mDrawFbo = 0;
    }
}

void target_attach(unsigned fbo_name, unsigned slot, unsigned texture)
{
    if (!fbo_name)
    {
        return;
    }
    ++gPassState.mTargetEpoch;
    Fbo& fbo = sGL.mFbos[fbo_name];
    FboAttachment a;
    a.mTexture = texture;
    a.mLevel = 0;
    a.mLayer = 0;
    if (slot < 8)
    {
        fbo.mColor[slot] = a;
    }
    else if (slot == RKVkTarget::DEPTH_SLOT)
    {
        fbo.mDepth = a;
    }
}

void target_state(unsigned fbo_name, int draw_buffers)
{
    gPassState.mDrawFbo = fbo_name;
    ++gPassState.mTargetEpoch;
    if (!fbo_name)
    {
        return;
    }
    Fbo& fbo = sGL.mFbos[fbo_name];
    if (draw_buffers > 0)
    {
        fbo.mDrawCount = (U32)std::min(draw_buffers, 8);        // <FS> 8, not 4 (the GL era's limit): the world pass has a fifth attachment, the motion target (PLAN-velocity-fold-and-skin-once.md); with 4 it was allocated but never attached to the pass
    }
    else if (draw_buffers == 0)
    {
        fbo.mDrawCount = 0;         // depth only
    }
}

//-----------------------------------------------------------------------------------------------------
// hooks: buffers and vertex arrays
//-----------------------------------------------------------------------------------------------------

void create_buffers(S32 n, U32* buffers)
{
    for (S32 i = 0; i < n; ++i)
    {
        sGL.mBuffers[buffers[i]];
    }
}

static U64 sPacketBufferGeneration = 0;      // <FS> bumped when a buffer entry goes: the packet records' lookup cache starts over
static void res_buffer_gone(U32 name);       // <FS> S2: the resident fragments' cached pointers to it are dropped

void destroy_buffers(S32 n, const U32* buffers)
{
    Context& ctx = Context::instance();
    for (S32 i = 0; i < n; ++i)
    {
        auto it = sGL.mBuffers.find(buffers[i]);
        if (it != sGL.mBuffers.end())
        {
            release_storage(it->second);
            res_buffer_gone(it->first);
            geo_buffer_gone_impl(it->first);
            sGL.mBuffers.erase(it);
            ++sPacketBufferGeneration;
        }
        if (gPassState.mBound.mArrayBuffer == buffers[i]) gPassState.mBound.mArrayBuffer = 0;
        if (gPassState.mBound.mElementBuffer == buffers[i]) gPassState.mBound.mElementBuffer = 0;
    }
}

void on_bufferData(U32 name, unsigned kind, S64 size, const void* data);
void on_bufferSubData(U32 name, S64 offset, S64 size, const void* data);

void on_bufferData(U32 name, unsigned kind, S64 size, const void* data)
{
    auto it = sGL.mBuffers.find(name);
    if (it == sGL.mBuffers.end() || size < 0)
    {
        return;
    }
    Buf& b = it->second;
    Context& ctx = Context::instance();
    // large vertex / index buffers take the device path (GPU copies, no CPU access, no shadow copy)
    const bool want_device = (kind == RKVkFormat::BK_VERTEX || kind == RKVkFormat::BK_INDEX) && (U64)size >= device_buffer_min_bytes();
    if (want_device && b.mDevicePath && b.mVk.valid() && b.mVk.mSize == (VkDeviceSize)size)
    {
        // the same size again (the viewer re-specifies a buffer to rewrite it): keep the Vulkan buffer, queue the data
        b.mSize = (U64)size;
        ++sBufTraffic.mSpecDevSame;
        ++b.mVersion; res_touched(b, 1);
        if (data)
        {
            Renderer::instance().updateBuffer(b.mVk.mBuffer, b.mArena.mOffset, (VkDeviceSize)size, data);
            if (!b.mPending)
            {
                b.mPending = true;
                sPendingBufs.push_back(name);
            }
        }
        return;
    }
    release_storage(b);
    b.mSize = (U64)size;
    b.mLastUseFrame = ~0ull;
    b.mRenameSeq = res_refresh_seq();
    b.mShadow.clear();
    b.mDevicePath = want_device;
    ++b.mVersion; res_touched(b, 1);
    if (want_device)
    {
        ++sBufTraffic.mSpecDevNew;
        sBufTraffic.mSpecDevNewBytes += (U64)size;
        const bool created = arena_enabled() ? acquire_arena_storage(b, (U64)size, ArenaKind::Device)
            : ctx.createBuffer((VkDeviceSize)size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               Context::Memory::Device, b.mVk);
        if (created && data)
        {
            Renderer::instance().updateBuffer(b.mVk.mBuffer, b.mArena.mOffset, (VkDeviceSize)size, data);
            if (!b.mPending)
            {
                b.mPending = true;
                sPendingBufs.push_back(name);
            }
        }
        return;
    }
    const bool geometry = kind == RKVkFormat::BK_VERTEX || kind == RKVkFormat::BK_INDEX;
    const bool stored = size != 0 && (geometry && arena_host_enabled() ? acquire_arena_storage(b, (U64)size, ArenaKind::Host)
        : ctx.createBuffer((VkDeviceSize)size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                           Context::Memory::UploadDevice, b.mVk));
    if (!stored)
    {
        return;
    }
    ++sBufTraffic.mSpecHost;
    sBufTraffic.mSpecHostBytes += (U64)size;
    b.mShadow.assign((size_t)size, 0);
    if (data)
    {
        memcpy(b.mVk.mMapped, data, (size_t)size);
        memcpy(b.mShadow.data(), data, (size_t)size);
    }
    else
    {
        memset(b.mVk.mMapped, 0, (size_t)size);
    }
}

// the vertex buffer pool hands the name to another owner (or takes it back) without glBufferData: what was known about its contents is stale
void on_bufferRecycle(U32 name)
{
    auto it = sGL.mBuffers.find(name);
    if (it != sGL.mBuffers.end())
    {
        ++it->second.mEpoch; res_touched(it->second, 0);
    }
}

bool getTextureInfo(unsigned int name, TextureInfo& out)
{
    out = TextureInfo();
    auto it = sGL.mTextures.find(name);
    if (it == sGL.mTextures.end())
    {
        return false;
    }
    const Tex& t = it->second;
    out.mHasImage = t.mImage.valid();
    out.mWidth = t.mWidth;
    out.mHeight = t.mHeight;
    out.mLevels = t.mLevels;
    out.mValidLevels = t.mValidLevels;
    out.mCompressed = t.mFormat.mCompressed;
    return true;
}

bool getBufferInfo(unsigned int name, BufferInfo& out)
{
    out = BufferInfo();
    auto it = sGL.mBuffers.find(name);
    if (it == sGL.mBuffers.end())
    {
        return false;
    }
    const Buf& b = it->second;
    out.mAddress = b.mArena.valid() ? (unsigned long long)b.mVk.mAddress : 0;
    out.mSize = b.mSize;
    out.mEpoch = b.mEpoch;
    out.mVersion = b.mVersion;
    out.mMoves = b.mMoves;
    out.mDevice = b.mDevicePath;
    // the system-memory copy (reading the mapped video memory from the CPU is very slow); only when it covers the whole buffer
    out.mMapped = b.mArena.valid() ? b.mArena.mMapped : nullptr;
    out.mCpu = (!b.mShadow.empty() && b.mShadow.size() >= b.mSize) ? b.mShadow.data() : nullptr;
    return b.mVk.valid();
}

void markBufferUsed(unsigned int name)
{
    auto it = sGL.mBuffers.find(name);
    if (it != sGL.mBuffers.end())
    {
        it->second.mLastUseFrame = Context::instance().getFrameNumber();
    }
}

void flushPendingBufferWrites()
{
    flush_buffer_updates();
}

unsigned long long bufferTopologyVersion()
{
    return sBufferTopology;
}

bool takeTopologyChanges(std::vector<unsigned>& names)
{
    names.swap(sTopologyNames);
    sTopologyNames.clear();
    const bool complete = !sTopologyOverflow;
    sTopologyOverflow = false;
    return complete;
}

void on_bufferSubData(U32 name, S64 offset, S64 size, const void* data)
{
    auto it = sGL.mBuffers.find(name);
    if (it != sGL.mBuffers.end() && data && size > 0 && offset >= 0)
    {
        write_buffer(name, it->second, (U64)offset, (U64)size, data, false);
    }
}

// F1.3: a buffer becomes the contents of a numbered uniform block
void uniform_block_bind(unsigned index, unsigned buffer)
{
    if (buffer)
    {
        sGL.mBuffers[buffer];
    }
    if (index < 4)
    {
        gPassState.mUboBinding[index] = buffer;
    }
}

//-----------------------------------------------------------------------------------------------------
// F2.4: draw records (doc/vulkan/F2-draw-records.md)
//-----------------------------------------------------------------------------------------------------

void refusals(unsigned long long out[6])
{
    out[0] = sStats.mNoProgram; out[1] = sStats.mNoTarget; out[2] = sStats.mNoVertexInput; out[3] = sStats.mNoElement; out[4] = sStats.mRendererRefused; out[5] = sStats.mNotInFrame;
}

void pass_poison()
{
    const int mask = RKVkPassCensus::sPoisonMask;
    if (mask & 1) Program::poisonAll();
    if (mask & 2) for (U32 u = 0; u < 32; ++u) gPassState.mUnitTex[u] = 0;
    if (mask & 4) for (U32 i = 0; i < 4; ++i) gPassState.mUboBinding[i] = 0;
    if (mask & 8) for (auto& a : sGL.mConstAttrib) { a[0] = a[1] = a[2] = 0.f; a[3] = 1.f; }
    if (mask & 16) gPassState.mBound = BoundVertices();
    if (const RKVkState::Block* cur = (mask & 32) ? RKVkState::received() : nullptr)
    {
        RKVkState::Block b = *cur;
        b.mRaster.mCull = VK_CULL_MODE_FRONT_BIT;
        b.mDepth.mDepthTest = false;
        b.mDepth.mDepthWrite = false;
        b.mBlend.mEnable = true;
        b.mBlend.mWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_B_BIT;
        b.mScissorOn = true;
        b.mScissor[0] = b.mScissor[1] = 0;
        b.mScissor[2] = b.mScissor[3] = 1;
        RKVkState::receive(b);
    }
    if ((mask & 64) && RKVkBridge::isReady())
    {
        Renderer::instance().setProgram(nullptr);
    }
}

// CMD_DRAW2: the draw names its program and carries its vertex binding when it changed; the binding is written into the vertex input state the draw functions read
void draw_context_apply(void* program, const RKVkAsync::DrawBinding* binding)
{
    if (RKVkBridge::isReady())
    {
        Renderer& r = Renderer::instance();
        Program* use = (Program*)program;
        if (r.getProgram() != use)
        {
            r.setProgram(use);
        }
    }
    if (!binding)
    {
        return;
    }
    gPassState.mBound.mArrayBuffer = binding->mArray;
    if (binding->mArray)
    {
        sGL.mBuffers[binding->mArray];
    }
    gPassState.mBound.mElementBuffer = binding->mElem;
    if (binding->mElem)
    {
        sGL.mBuffers[binding->mElem];
    }
    for (unsigned i = 0; i < 16; ++i)
    {
        BoundAttrib& a = gPassState.mBound.mAttrib[i];
        if (!(binding->mPresent & (1u << i)))
        {
            a.mEnabled = false;
            continue;
        }
        const RKVkAsync::BindAttr& e = binding->mAttr[i];
        a.mEnabled = true;
        a.mBuffer = binding->mArray;
        a.mSize = e.mSize;
        a.mType = e.mType;
        a.mNormalized = e.mNormalized != 0;
        a.mInteger = e.mInteger != 0;
        a.mStride = e.mStride;
        a.mOffset = e.mOffset;
    }
}

void constant_attribute(unsigned location, float x, float y, float z, float w)
{
    if (location < 16)
    {
        sGL.mConstAttrib[location][0] = x; sGL.mConstAttrib[location][1] = y; sGL.mConstAttrib[location][2] = z; sGL.mConstAttrib[location][3] = w;
    }
}

//-----------------------------------------------------------------------------------------------------
// hooks: draws
//-----------------------------------------------------------------------------------------------------

namespace
{
bool probe_on();
void probe_note(U32 vb_name, U32 ib_name, const Buf& vb, const Buf& ib, U32 first, U32 count, U32 max_vertex);
}

void draw_arrays(unsigned topo, int first, int count)
{
    HookTimer hook_timer;
    RKVkBridge::PhaseTimer draw_phase(RKVkBridge::PH_DRAW);
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache;
    VertexInput& vi = vi_cache;
    std::vector<U32>& used = used_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used.clear();
    // <FS> Rekindled 2026-11-24, a test (RK_VK_CUBEDUMP set): what happens to the draws of the probe filter programs ("Radiance Gen Shader", "Irradiance Gen Shader"): the first 200, done or refused and why
    static const bool gen_log_on = getenv("RK_VK_CUBEDUMP") != nullptr;
    static int gen_log_count = 0;
    auto gen_log = [&](const char* what)
    {
        if (!gen_log_on || gen_log_count >= 200)
        {
            return;
        }
        auto* gp = Renderer::instance().getProgram();
        if (gp && gp->getName().find("Gen Shader") != std::string::npos)
        {
            ++gen_log_count;
            LL_INFOS("VkGen") << "draw " << gp->getName() << ": " << what << " (count " << count << ", not in frame " << sStats.mNotInFrame << ", no program " << sStats.mNoProgram << ", no target " << sStats.mNoTarget
                              << ", no vertex input " << sStats.mNoVertexInput << ", renderer refused " << sStats.mRendererRefused << ", target " << Renderer::instance().describeTarget() << ")" << LL_ENDL;
        }
    };
    if (count <= 0 || !prepare_draw(vi, used))
    {
        gen_log("prepare_draw refused");
        return;
    }
    Renderer& r = Renderer::instance();
    ensure_buffers_current(used, 0);
    RKVkBridge::gLastLap = 210;
    RKVkBridge::PhaseTimer apply_phase(RKVkBridge::PH_D_APPLY);
    r.setVertexInput(vi);
    r.setTopology(topology((RKVkFormat::Topology)topo));
    RKVkBridge::gLastLap = 211;
    const bool gen_drawn = r.draw((U32)count, (U32)first);
    gen_log(gen_drawn ? "drawn" : "renderer refused");
    if (gen_drawn)
    {
        if (RKVkBridge::gPhaseTiming)
        {
            ++sPhaseProgramDraws[r.getProgram()->getName()];
            ++sPhaseTargetDraws[r.describeTarget()];
            note_draw_time(r.getProgram()->getName());
        }
        if (sStatsEnabled)
        {
            ++sStats.mDone;
            ++sStats.mDonePerProgram[r.getProgram()->getName()];
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    mark_used(used, 0);
    ++sDraws;
    ++sDrawsTotal;
}


// <FS> native-vk diagnostic (RK_VK_UIDIFF=1): the immediate-mode draws of every frame (the UI, the name tags and floating text, the crosshair) are kept as a list of hashes (program, texture, vertex
// count, positions, texture coordinates, colours, box); a frame that differs from the frames on both sides of it (one frame A B A, or two frames A B B A) is logged with the draws that differ, tag VkUiDiff.
// Equal data with a different picture means the renderer, different data means the viewer sent it.
namespace
{
const bool sUiDiff = getenv("RK_VK_UIDIFF") != nullptr;
struct UiRec
{
    U64 mProg = 0, mPos = 0, mUv = 0, mCol = 0;
    U32 mTex0 = 0, mTex1 = 0, mCount = 0, mTopo = 0, mMask = 0, mCol0 = 0;
    F32 mMinX = 0, mMinY = 0, mMaxX = 0, mMaxY = 0;
    bool mOk = true;
};
std::vector<UiRec> sUiCur;
std::vector<UiRec> sUiHist[4];          // 0 = the frame just ended, 1 = the one before, ...
U64 sUiHash[4] = {};
U64 sUiFrames = 0, sUiEvents = 0;
std::unordered_map<U64, std::string> sUiNames;

U64 ui_fnv(const void* p, size_t n, U64 h = 1469598103934665603ull)
{
    const U8* b = (const U8*)p;
    for (size_t i = 0; i < n; ++i)
    {
        h = (h ^ b[i]) * 1099511628211ull;
    }
    return h;
}

void uidiff_note(int count, unsigned topo, unsigned mask, const void* bytes, const std::string& program, bool ok)
{
    UiRec r;
    r.mProg = std::hash<std::string>()(program);
    sUiNames.emplace(r.mProg, program);
    r.mTex0 = gPassState.mUnitTex[0];
    r.mTex1 = gPassState.mUnitTex[1];
    r.mCount = (U32)count;
    r.mTopo = topo;
    r.mMask = mask;
    r.mOk = ok;
    const U8* b = (const U8*)bytes;
    const size_t n = (size_t)count;
    r.mPos = ui_fnv(b, n * 16);
    size_t off = n * 16;
    if (mask & RKVkAsync::SCRATCH_TEXCOORD0)
    {
        r.mUv = ui_fnv(b + off, n * 8);
        off += n * 8;
    }
    if (mask & RKVkAsync::SCRATCH_COLOR)
    {
        r.mCol = ui_fnv(b + off, n * 4);
        if (n)
        {
            memcpy(&r.mCol0, b + off, 4);
        }
    }
    r.mMinX = r.mMinY = 1e30f;
    r.mMaxX = r.mMaxY = -1e30f;
    for (size_t i = 0; i < n; ++i)
    {
        const F32* v = (const F32*)(b + i * 16);
        r.mMinX = std::min(r.mMinX, v[0]); r.mMaxX = std::max(r.mMaxX, v[0]);
        r.mMinY = std::min(r.mMinY, v[1]); r.mMaxY = std::max(r.mMaxY, v[1]);
    }
    sUiCur.push_back(r);
}

U64 ui_frame_hash(const std::vector<UiRec>& v)
{
    U64 h = 1469598103934665603ull;
    for (const UiRec& r : v)
    {
        h = ui_fnv(&r.mProg, sizeof(U64), h);
        h = ui_fnv(&r.mPos, sizeof(U64), h);
        h = ui_fnv(&r.mUv, sizeof(U64), h);
        h = ui_fnv(&r.mCol, sizeof(U64), h);
        h = ui_fnv(&r.mTex0, sizeof(U32), h);
        h = ui_fnv(&r.mTex1, sizeof(U32), h);
        h = ui_fnv(&r.mCount, sizeof(U32), h);
        h = ui_fnv(&r.mOk, sizeof(bool), h);
    }
    return h;
}

void ui_describe_diff(const char* what, const std::vector<UiRec>& base, const std::vector<UiRec>& odd)
{
    std::string text;
    if (base.size() != odd.size())
    {
        text += " draw count " + std::to_string(base.size()) + " -> " + std::to_string(odd.size()) + ";";
    }
    if (base.size() != odd.size())
    {
        const std::vector<UiRec>& big = base.size() > odd.size() ? base : odd;
        const std::vector<UiRec>& small = base.size() > odd.size() ? odd : base;
        // the first position where the two lists stop matching is where the extra draw sits
        size_t k = 0;
        while (k < small.size() && big[k].mProg == small[k].mProg && big[k].mPos == small[k].mPos && big[k].mCol == small[k].mCol && big[k].mTex0 == small[k].mTex0 && big[k].mCount == small[k].mCount)
        {
            ++k;
        }
        if (k < big.size())
        {
            const UiRec& x = big[k];
            char buf[360];
            snprintf(buf, sizeof(buf), " extra draw in the %s frame at #%zu: %s tex %u/%u, %u vertices, mask %u, box (%.1f,%.1f)-(%.1f,%.1f), first colour %08x;", base.size() > odd.size() ? "base" : "odd", k,
                     sUiNames.count(x.mProg) ? sUiNames[x.mProg].c_str() : "?", x.mTex0, x.mTex1, x.mCount, x.mMask, x.mMinX, x.mMinY, x.mMaxX, x.mMaxY, x.mCol0);
            text += buf;
        }
    }
    U32 shown = 0;
    const size_t n = std::min(base.size(), odd.size());
    for (size_t i = 0; i < n && shown < 10; ++i)
    {
        const UiRec& a = base[i];
        const UiRec& b = odd[i];
        if (a.mProg == b.mProg && a.mPos == b.mPos && a.mUv == b.mUv && a.mCol == b.mCol && a.mTex0 == b.mTex0 && a.mTex1 == b.mTex1 && a.mCount == b.mCount && a.mOk == b.mOk)
        {
            continue;
        }
        ++shown;
        char buf[480];
        snprintf(buf, sizeof(buf), " [#%zu %s tex %u/%u -> %u/%u, %u -> %u vertices, %s%s%s%s%s%s box (%.0f,%.0f)-(%.0f,%.0f) -> (%.0f,%.0f)-(%.0f,%.0f), first colour %08x -> %08x]", i,
                 sUiNames.count(a.mProg) ? sUiNames[a.mProg].c_str() : "?", a.mTex0, a.mTex1, b.mTex0, b.mTex1, a.mCount, b.mCount,
                 a.mProg != b.mProg ? "program " : "", a.mPos != b.mPos ? "positions " : "", a.mUv != b.mUv ? "texcoords " : "", a.mCol != b.mCol ? "colours " : "",
                 a.mCount != b.mCount ? "count " : "", a.mOk != b.mOk ? "refused-or-not " : "", a.mMinX, a.mMinY, a.mMaxX, a.mMaxY, b.mMinX, b.mMinY, b.mMaxX, b.mMaxY, a.mCol0, b.mCol0);
        text += buf;
    }
    RK_DIAG("VkUiDiff") << what << " (frame " << sUiFrames << ", " << base.size() << " immediate draws):" << text << LL_ENDL;
}

void uidiff_frame_end()
{
    ++sUiFrames;
    sUiHist[3].swap(sUiHist[2]);
    sUiHist[2].swap(sUiHist[1]);
    sUiHist[1].swap(sUiHist[0]);
    sUiHist[0].swap(sUiCur);
    sUiCur.clear();
    sUiHash[3] = sUiHash[2]; sUiHash[2] = sUiHash[1]; sUiHash[1] = sUiHash[0];
    sUiHash[0] = ui_frame_hash(sUiHist[0]);
    if (sUiEvents < 300 && sUiFrames >= 4)
    {
        if (sUiHash[0] == sUiHash[2] && sUiHash[0] != sUiHash[1])
        {
            ++sUiEvents;
            ui_describe_diff("one frame differs", sUiHist[0], sUiHist[1]);
        }
        else if (sUiHash[0] == sUiHash[3] && sUiHash[1] == sUiHash[2] && sUiHash[0] != sUiHash[1])
        {
            ++sUiEvents;
            ui_describe_diff("two frames differ", sUiHist[0], sUiHist[1]);
        }
    }
    if (sUiFrames % 1800 == 0)
    {
        RK_DIAG("VkUiDiff") << sUiFrames << " frames seen, " << sUiEvents << " events logged" << LL_ENDL;
    }
}
}

// F3.1: a non-indexed draw with its vertices given (immediate mode); same path as draw_arrays, the vertex input comes from the given bytes
void draw_scratch(unsigned topo, int count, unsigned mask, const void* bytes)
{
    HookTimer hook_timer;
    RKVkBridge::PhaseTimer draw_phase(RKVkBridge::PH_DRAW);
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache;
    VertexInput& vi = vi_cache;
    std::vector<U32>& used = used_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used.clear();
    ScratchVerts sv;
    sv.mCount = count;
    sv.mMask = mask;
    sv.mBytes = (const U8*)bytes;
    sScratchVerts = &sv;
    const bool ok = count > 0 && prepare_draw(vi, used);
    sScratchVerts = nullptr;
    if (!ok)
    {
        return;
    }
    Renderer& r = Renderer::instance();
    RKVkBridge::PhaseTimer apply_phase(RKVkBridge::PH_D_APPLY);
    r.setVertexInput(vi);
    r.setTopology(topology((RKVkFormat::Topology)topo));
    const bool drawn = r.draw((U32)count, 0);
    if (sUiDiff)
    {
        uidiff_note(count, topo, mask, bytes, r.getProgram()->getName(), drawn);
    }
    if (drawn)
    {
        if (RKVkBridge::gPhaseTiming)
        {
            ++sPhaseProgramDraws[r.getProgram()->getName()];
            ++sPhaseTargetDraws[r.describeTarget()];
            note_draw_time(r.getProgram()->getName());
        }
        if (sStatsEnabled)
        {
            ++sStats.mDone;
            ++sStats.mDonePerProgram[r.getProgram()->getName()];
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    ++sDraws;
    ++sDrawsTotal;
}

void draw_elements(unsigned topo, unsigned start, unsigned end, int count, unsigned type, const void* indices)
{
    HookTimer hook_timer;
    RKVkBridge::PhaseTimer draw_phase(RKVkBridge::PH_DRAW);
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache;
    VertexInput& vi = vi_cache;
    std::vector<U32>& used = used_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used.clear();
    if (count <= 0 || !prepare_draw(vi, used))
    {
        return;
    }
    const BoundVertices& vao = gPassState.mBound;
    auto eit = sGL.mBuffers.find(vao.mElementBuffer);
    if (eit == sGL.mBuffers.end() || !eit->second.mVk.valid())
    {
        ++sDrawsSkipped;
        ++sStats.mNoElement;
        ++sStats.mSkippedPerProgram[Renderer::instance().getProgram()->getName() + " (no index buffer)"];
        return;
    }
    const VkIndexType itype = type == RKVkFormat::T_U32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    const U32 index_bytes = type == RKVkFormat::T_U32 ? 4 : 2;
    Renderer& r = Renderer::instance();
    if (probe_on() && type == RKVkFormat::T_U16)
    {
        // BLAS probe: positions are attribute 0 (vec4 array at the start of the vertex buffer); rigged draws (weights, joints enabled) and the UI are left out
        const BoundAttrib& pos = vao.mAttrib[0];
        auto vit = sGL.mBuffers.find(pos.mBuffer);
        if (pos.mEnabled && pos.mBuffer && vit != sGL.mBuffers.end() && pos.mType == RKVkFormat::T_F32 && pos.mSize >= 3 && pos.mOffset == 0 && (pos.mStride == 16 || (pos.mStride == 0 && pos.mSize == 4))
            && !vao.mAttrib[10].mEnabled && !vao.mAttrib[12].mEnabled)
        {
            const std::string& program_name = r.getProgram()->getName();
            if (program_name.find("UI") == std::string::npos && program_name.find("HUD") == std::string::npos)
            {
                probe_note(pos.mBuffer, vao.mElementBuffer, vit->second, eit->second, (U32)((U64)indices / 2), (U32)count, (U32)end);
            }
        }
    }
    {
        // A draw reads the index range and the vertices up to `end` from the buffers it names; a range that is not inside them (a name that was recycled or deleted since the draw was recorded, a
        // record from before a buffer changed) would read memory that belongs to something else, and a bad index there is a page fault: the device is lost. Left out and reported instead.
        static const bool check_on = !getenv("RK_VK_DRAW_RANGE_CHECK") || atoi(getenv("RK_VK_DRAW_RANGE_CHECK")) != 0;       // (a safety net, on in every session since the release sweep of 2026-12-05; RK_VK_DRAW_RANGE_CHECK=0 is for measuring its cost)
        if (check_on)
        {
            const U64 index_end = (U64)indices + (U64)count * index_bytes;
            const char* why = nullptr;
            if (index_end > eit->second.mSize)
            {
                why = "index range outside the index buffer";
            }
            for (int a = 0; !why && a < 16; ++a)
            {
                const BoundAttrib& at = vao.mAttrib[a];
                if (!at.mEnabled || !at.mBuffer)
                {
                    continue;
                }
                auto vit = sGL.mBuffers.find(at.mBuffer);
                if (vit == sGL.mBuffers.end() || !vit->second.mVk.valid())
                {
                    continue;                   // (prepare_draw decides what a missing buffer means)
                }
                const U64 element = (U64)std::max<S32>(at.mSize, 1) * RKVkFormat::typeBytes(at.mType);
                const U64 stride = at.mStride ? (U64)at.mStride : element;
                if (at.mOffset + (U64)end * stride + element > vit->second.mSize)
                {
                    why = "vertex range outside a vertex buffer";
                }
            }
            if (!why && Renderer::instance().detailPass() && eit->second.mShadow.size() >= index_end && index_bytes == 2)
            {
                // the index VALUES: what the caller says is the highest vertex is not what the data holds when the buffer was recycled or is not yet written. An impostor pass is small (a few hundred
                // draws): the indices of the draw are read from the system-memory copy and the largest one is held against what every enabled vertex buffer can supply.
                const U16* idx = (const U16*)(eit->second.mShadow.data() + (U64)indices);
                U32 largest = 0;
                for (S32 i = 0; i < count; ++i)
                {
                    largest = std::max<U32>(largest, idx[i]);
                }
                for (int a = 0; !why && a < 16; ++a)
                {
                    const BoundAttrib& at = vao.mAttrib[a];
                    auto vit = at.mEnabled && at.mBuffer ? sGL.mBuffers.find(at.mBuffer) : sGL.mBuffers.end();
                    if (vit == sGL.mBuffers.end() || !vit->second.mVk.valid())
                    {
                        continue;
                    }
                    const U64 element = (U64)std::max<S32>(at.mSize, 1) * RKVkFormat::typeBytes(at.mType);
                    const U64 stride = at.mStride ? (U64)at.mStride : element;
                    const U64 capacity = vit->second.mSize > at.mOffset + element ? (vit->second.mSize - at.mOffset - element) / stride + 1 : 0;
                    if ((U64)largest >= capacity)
                    {
                        why = "an index value past the end of a vertex buffer";
                        static U32 logged_values = 0;
                        if (logged_values++ < 30)
                        {
                            LL_WARNS("Vulkan") << "impostor draw: largest index " << largest << " but attribute " << a << " (buffer " << at.mBuffer << ") holds " << capacity << " vertices (program "
                                               << Renderer::instance().getProgram()->getName() << ", " << count << " indices)" << LL_ENDL;
                        }
                    }
                }
            }
            if (why)
            {
                static U32 logged = 0;
                if (logged++ < 30)
                {
                    LL_WARNS("Vulkan") << "draw left out: " << why << " (program " << Renderer::instance().getProgram()->getName() << ", " << count << " indices at byte " << (U64)indices << " of a buffer of "
                                       << eit->second.mSize << " bytes, highest vertex " << end << ")" << LL_ENDL;
                }
                ++sDrawsSkipped;
                ++sOutOfRangeDraws;
                return;
            }
        }
    }
    ensure_buffers_current(used, vao.mElementBuffer);
    RKVkBridge::PhaseTimer apply_phase(RKVkBridge::PH_D_APPLY);
    r.setVertexInput(vi);
    r.setTopology(topology((RKVkFormat::Topology)topo));
    r.setIndexBuffer(eit->second.mVk.mBuffer, eit->second.mArena.mOffset, itype);
    if (r.drawIndexed((U32)count, (U32)((U64)indices / index_bytes), 0))
    {
        if (RKVkBridge::gPhaseTiming)
        {
            ++sPhaseProgramDraws[r.getProgram()->getName()];
            ++sPhaseTargetDraws[r.describeTarget()];
            note_draw_time(r.getProgram()->getName());
        }
        if (sStatsEnabled)
        {
            ++sStats.mDone;
            ++sStats.mDonePerProgram[r.getProgram()->getName()];
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    mark_used(used, vao.mElementBuffer);
    ++sDraws;
    ++sDrawsTotal;
}

// <FS> Render packets with textures. The buffers and textures of the draws, found through direct-mapped caches of the entries of sGL.mBuffers and sGL.mTextures
// (their nodes keep their place until erased, and erasing starts the cache over).
static Buf* packet_buffer(U32 name)
{
    static Buf* cache_buf[1024];
    static U32 cache_name[1024];
    static U64 cache_generation = ~0ull;
    if (cache_generation != sPacketBufferGeneration)
    {
        memset(cache_buf, 0, sizeof(cache_buf));
        memset(cache_name, 0, sizeof(cache_name));
        cache_generation = sPacketBufferGeneration;
    }
    const U32 slot = (name * 2654435761u) >> 22;
    if (cache_name[slot] == name && cache_buf[slot])
    {
        return cache_buf[slot];
    }
    auto it = sGL.mBuffers.find(name);
    if (it == sGL.mBuffers.end())
    {
        return nullptr;
    }
    cache_name[slot] = name;
    cache_buf[slot] = &it->second;
    return &it->second;
}

static Tex* packet_texture(U32 name)
{
    static Tex* cache_tex[32768];
    static U32 cache_name[32768];
    static U64 cache_generation = ~0ull;
    if (cache_generation != sPacketTextureGeneration)
    {
        memset(cache_tex, 0, sizeof(cache_tex));
        memset(cache_name, 0, sizeof(cache_name));
        cache_generation = sPacketTextureGeneration;
    }
    const U32 slot = (name * 2654435761u) >> 17;
    if (cache_name[slot] == name && cache_tex[slot])
    {
        return cache_tex[slot];
    }
    auto it = sGL.mTextures.find(name);
    if (it == sGL.mTextures.end())
    {
        return nullptr;
    }
    cache_name[slot] = name;
    cache_tex[slot] = &it->second;
    return &it->second;
}

// <FS> texture handles (doc/vulkan/PLAN-texture-handles.md, H3): the handle of a texture. It is made when the texture first has an image with data (before that a row names 0, the placeholder) and then
// belongs to the texture until it is deleted: rows, pins and records keep it whatever happens to the image. What it shows follows the image: a new view is set at once (the caller sees it in the
// view id), the sampler (the levels with data, the parameters) is looked at every 16 frames, spread by name. The old descriptor stays valid until the old image is destroyed, several frames later.
static U32 texture_handle(Renderer& r, Tex& t, bool force)
{
    const bool shows = t.mImage.valid() && t.mImage.mViewType == VK_IMAGE_VIEW_TYPE_2D && t.mValidLevels > 0;
    if (!t.mHandle)
    {
        if (!shows)
        {
            return 0;
        }
        t.mHandle = r.handleNew(0);
        if (!t.mHandle)
        {
            return 0;               // (the table is full: the texture shows the placeholder, counted as refused)
        }
    }
    if (!shows)
    {
        if (t.mHandleViewId && !(t.mImage.valid() && t.mImage.mViewType != VK_IMAGE_VIEW_TYPE_2D))
        {
            r.handleClear(0, t.mHandle);        // its image is gone and the new one has no data yet: the placeholder, not a descriptor of an image that is about to be destroyed
            t.mHandleViewId = 0;
            t.mHandleSampler = VK_NULL_HANDLE;
        }
        return t.mHandle;
    }
    if (!t.mImage.mViewId)
    {
        t.mImage.mViewId = nextViewId();
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    if (!force && t.mHandleViewId == t.mImage.mViewId && ((frame_now + t.mName) & 15u) != 0)
    {
        return t.mHandle;
    }
    const VkSampler sampler = texture_sampler(r, t);
    if (t.mHandleViewId != t.mImage.mViewId || t.mHandleSampler != sampler)
    {
        if (t.mImage.mLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        {
            const char* prev_cause = r.setBarrierCause("texture handle");
            r.ensureLayout(t.mImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            r.setBarrierCause(prev_cause);
        }
        if (r.handleSet(0, t.mHandle, &t.mImage, sampler, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
        {
            t.mHandleViewId = t.mImage.mViewId;
            t.mHandleSampler = sampler;
        }
    }
    return t.mHandle;
}

static std::vector<U32> sHandleDirty;       // names of textures whose handle has to be looked at again (their image, view, levels or sampler changed: pin_touch)

// once a frame (and before a scene call): the handles of the textures that changed show their new image
static void handles_refresh()
{
    if (sHandleDirty.empty())
    {
        return;
    }
    Renderer& r = Renderer::instance();
    std::vector<U32> names;
    names.swap(sHandleDirty);
    for (U32 n : names)
    {
        if (Tex* t = packet_texture(n))
        {
            t->mHandleDirty = false;
            texture_handle(r, *t, true);
        }
    }
}

// the slot of a texture in the frame's bindless table; 0 (white) for one that has no usable image, which is what the bound-texture path samples then too
static U32 packet_texture_slot(Renderer& r, U32 name)
{
    Tex* t = packet_texture(name);
    if (!t || !t->mImage.valid() || t->mImage.mViewType != VK_IMAGE_VIEW_TYPE_2D)
    {
        // diagnostic (blink after load): a texture that was drawn with its picture before and now has none (deleted name, or no image)
        if (name)
        {
            if (!t)
            {
                if (sSeenNames.erase(name)) ++sSampleNoName;
            }
            else if (!t->mImage.valid() && t->mSeenSampled)
            {
                ++sSampleNoImage;
            }
        }
        return t && t->mHandle ? t->mHandle : 0;       // (a texture whose image is being replaced keeps its handle: it shows the placeholder meanwhile)
    }
    if (!t->mSeenSampled && t->mValidLevels > 0)
    {
        t->mSeenSampled = true;
        sSeenNames.insert(name);
    }
    else if (t->mSeenSampled && t->mValidLevels == 0)
    {
        ++sSampleBlank;     // drawn with its picture before; now an image that has had no level defined: it samples as zeros (transparent black)
    }
    return texture_handle(r, *t, false);
}

//-----------------------------------------------------------------------------------------------------
// Pinned textures for the ray scene (doc/vulkan/PLAN-rt-materials.md). The material and geometry rows name a texture by PIN INDEX; a pin owns a bindless slot for as long as anything refers
// to it (the handle of the texture, which stays), and the GPU reads index -> handle from a table the ray scene keeps (Rt::setPinSlot): nothing is looked up
// per frame. What can make a slot wrong is a change of the texture: the places that change one call pin_touch, the pin is looked at again before the next scene is built. Missed
// changes are caught by checking a slice of all pins every frame (every pin once in about 32 frames).
//-----------------------------------------------------------------------------------------------------
namespace
{
struct Pin
{
    U32 mName = 0;              // GL name (0 = free entry)
    U32 mSlot = 0;              // the pinned bindless slot (0 = none yet: the texture has no image, or is not a plain 2D one)
    U32 mRefs = 0;
    U32 mGeoRefs = 0;           // S3: how many of the refs are scene geometry fragment textures (their entries are written again when the slot changes)
    bool mQueued = false;       // in sPinDirty
    bool mWaiting = false;      // in sPinWaiting
    U64 mNextTry = 0;           // a pin with no image is tried again from this frame on (the wait doubles each time, up to 256 frames)
    U32 mBackoff = 8;
};
std::vector<Pin> sPins(1);
std::unordered_map<U32, U32> sPinByName;
std::vector<U32> sPinFree;
std::vector<U32> sPinDirty;
std::vector<U32> sPinWaiting;       // pins without a slot: looked at again in turns
size_t sPinCheckCursor = 0;
U64 sPinResolves = 0, sPinEvents = 0;

void pin_queue(U32 index)
{
    if (index && index < sPins.size() && sPins[index].mName && !sPins[index].mQueued)
    {
        sPins[index].mQueued = true;
        sPinDirty.push_back(index);
    }
}

void pin_touch(Tex& t)
{
    if (t.mHandle && !t.mHandleDirty && t.mName)
    {
        t.mHandleDirty = true;
        sHandleDirty.push_back(t.mName);
    }
    if (t.mPinIndex)
    {
        ++sPinEvents;
        pin_queue(t.mPinIndex);
    }
}

// the image of a texture appeared and a pin waits for it: no backoff, resolved in this frame's pin pass
void pin_wake_name(U32 name)
{
    auto it = sPinByName.find(name);
    if (it != sPinByName.end() && it->second < sPins.size())
    {
        Pin& p = sPins[it->second];
        if (p.mName)
        {
            p.mBackoff = 8;
            p.mNextTry = 0;
            pin_queue(it->second);
        }
    }
}

// the texture of a pin as it is now: its handle (made when the texture first has data; it stays), told to the ray scene when it was not known yet
void pin_resolve(U32 index)
{
    Pin& p = sPins[index];
    p.mQueued = false;
    if (!p.mName)
    {
        return;
    }
    ++sPinResolves;
    Renderer& r = Renderer::instance();
    U32 slot = 0;
    Tex* t = packet_texture(p.mName);
    if (t)
    {
        slot = texture_handle(r, *t, true);
        if (slot)
        {
            t->mPinIndex = index;
        }
    }
    if (slot)
    {
        p.mBackoff = 8;
    }
    else
    {
        p.mNextTry = Context::instance().getFrameNumber() + p.mBackoff;
        p.mBackoff = std::min<U32>(p.mBackoff * 2, 256);
    }
    if (slot != p.mSlot)
    {
        p.mSlot = slot;
        Rt::setPinSlot(index, slot);
        if (p.mGeoRefs)
        {
            ++sGeoPinEpoch;
        }
    }
    if (!slot)
    {
        ++sPinNoSlot;
    }
    if (!slot && !p.mWaiting)
    {
        p.mWaiting = true;
        sPinWaiting.push_back(index);
    }
}

// the texture entry goes away: the pin falls back to waiting (its handle goes with the texture: rows that still name it see the placeholder)
void pin_lost(Tex& t, U32 name)
{
    const U32 index = t.mPinIndex;
    t.mPinIndex = 0;
    if (index && index < sPins.size() && sPins[index].mName == name && sPins[index].mSlot)
    {
        sPins[index].mSlot = 0;
        Rt::setPinSlot(index, 0);
        if (sPins[index].mGeoRefs)
        {
            ++sGeoPinEpoch;
        }
        if (!sPins[index].mWaiting)
        {
            sPins[index].mWaiting = true;
            sPinWaiting.push_back(index);
        }
    }
}

} // anonymous namespace (pins)

// the texture behind a view id, for the device lost report (read after the loss, on the thread that found it: no lock, the table is only read)
std::string describe_texture_of_view(U64 view_id)
{
    if (!view_id)
    {
        return "no view id";
    }
    for (const auto& kv : sGL.mTextures)
    {
        const Tex& t = kv.second;
        if (t.mImage.mViewId == view_id)
        {
            char buf[300];
            snprintf(buf, sizeof(buf), "GL texture %u: %ux%u, %u levels allocated, %u levels hold data, dim %u, layers %u, bindless slot %u, pin %u, sampler 0x%llx, swizzle %s",
                     kv.first, t.mWidth, t.mHeight, t.mLevels, t.mValidLevels, (unsigned)t.mDim, t.mImage.mLayers, t.mHandle, t.mPinIndex, (unsigned long long)(uintptr_t)t.mVkSampler, t.mSwizzleSet ? "set" : "default");
            return buf;
        }
    }
    return "no GL texture has this view (the texture was deleted or its image replaced)";
}

// <FS> 2026-11-14 the bindless probe. A compute shader that reads a texture the way the draws do (the frame slot's handle map, then the descriptor it names in that slot's set 2 table) and, in the same
// dispatch, through a descriptor of its own that names the texture's image directly, at 16 texel centres. Run once for every frame slot: a slot whose two readings differ shows another image through the handle
// (a handle map entry or a descriptor that is stale, or written wrong). The set 2 bindings are visible to compute for this (the layout's stage flags).
namespace
{
const char* kProbeShader = R"GLSL(#version 450
#extension GL_EXT_nonuniform_qualifier : require
layout(local_size_x = 16) in;
layout(set = 0, binding = 0) uniform sampler2D tbl2d[];
layout(std430, set = 0, binding = 4) readonly buffer HandleMap { uint map[]; };
struct Out { uvec4 meta; uvec4 info; vec4 via[16]; vec4 direct[16]; };
layout(std430, set = 1, binding = 0) buffer Probe { Out o[]; } probe;
layout(set = 1, binding = 1) uniform sampler2D direct_tex;
layout(push_constant) uniform PC { uint slot; } pc;
void main()
{
    const uint i = gl_LocalInvocationID.x;
    const uvec4 m = probe.o[pc.slot].meta;
    const uint d = map[(m.y << 16) | m.x];
    const uint tx = (i & 3u) * (m.z / 4u) + m.z / 8u;
    const uint ty = (i >> 2) * (m.w / 4u) + m.w / 8u;
    const vec2 uv = (vec2(float(tx), float(ty)) + 0.5) / vec2(float(m.z), float(m.w));
    probe.o[pc.slot].via[i] = textureLod(tbl2d[nonuniformEXT(d)], uv, 0.0);
    probe.o[pc.slot].direct[i] = textureLod(direct_tex, uv, 0.0);
    if (i == 0u)
    {
        probe.o[pc.slot].info = uvec4(d, 1u, 0u, 0u);
    }
}
)GLSL";
constexpr size_t kProbeRegion = 16 + 16 + 256 + 256;
struct BindlessProbeState
{
    VkShaderModule mModule = VK_NULL_HANDLE;
    VkDescriptorSetLayout mSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout mLayout = VK_NULL_HANDLE;
    VkPipeline mPipe = VK_NULL_HANDLE;
    VkDescriptorPool mPool = VK_NULL_HANDLE;
    VkDescriptorSet mSet = VK_NULL_HANDLE;
    Buffer mBuf;
    bool mTried = false;
} sBindlessProbe;

bool bindless_probe_init()
{
    if (sBindlessProbe.mPipe != VK_NULL_HANDLE)
    {
        return true;
    }
    if (sBindlessProbe.mTried)
    {
        return false;
    }
    sBindlessProbe.mTried = true;
    Renderer& r = Renderer::instance();
    Context& ctx = Context::instance();
    VkDevice dev = ctx.getDevice();
    if (r.bindlessLayout() == VK_NULL_HANDLE)
    {
        return false;
    }
    static const bool glslang_ready = glslang::InitializeProcess();
    if (!glslang_ready)
    {
        return false;
    }
    glslang::TShader shader(EShLangCompute);
    const char* strings[1] = { kProbeShader };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, EShLangCompute, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, ECoreProfile, false, false, msgs))
    {
        LL_WARNS("VkTex") << "bindless probe: compile failed: " << shader.getInfoLog() << LL_ENDL;
        return false;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(msgs))
    {
        LL_WARNS("VkTex") << "bindless probe: link failed: " << program.getInfoLog() << LL_ENDL;
        return false;
    }
    std::vector<unsigned int> spirv;
    spv::SpvBuildLogger logger;
    glslang::SpvOptions options;
    options.validate = false;
    glslang::GlslangToSpv(*program.getIntermediate(EShLangCompute), spirv, &logger, &options);
    if (spirv.empty())
    {
        return false;
    }
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = spirv.size() * sizeof(unsigned int);
    mi.pCode = spirv.data();
    VkDescriptorSetLayoutBinding b[2] = {};
    b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; b[0].descriptorCount = 1; b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    b[1].binding = 1; b[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; b[1].descriptorCount = 1; b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo sl = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    sl.bindingCount = 2;
    sl.pBindings = b;
    VkDescriptorSetLayout set_layouts[2] = { r.bindlessLayout(), VK_NULL_HANDLE };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 };
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 }, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 } };
    VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pi.maxSets = 1;
    pi.poolSizeCount = 2;
    pi.pPoolSizes = ps;
    if (vkCreateShaderModule(dev, &mi, nullptr, &sBindlessProbe.mModule) != VK_SUCCESS || vkCreateDescriptorSetLayout(dev, &sl, nullptr, &sBindlessProbe.mSetLayout) != VK_SUCCESS)
    {
        return false;
    }
    set_layouts[1] = sBindlessProbe.mSetLayout;
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.setLayoutCount = 2;
    li.pSetLayouts = set_layouts;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(dev, &li, nullptr, &sBindlessProbe.mLayout) != VK_SUCCESS || vkCreateDescriptorPool(dev, &pi, nullptr, &sBindlessProbe.mPool) != VK_SUCCESS)
    {
        return false;
    }
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = sBindlessProbe.mPool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &sBindlessProbe.mSetLayout;
    if (vkAllocateDescriptorSets(dev, &ai, &sBindlessProbe.mSet) != VK_SUCCESS || !ctx.createBuffer((VkDeviceSize)kProbeRegion * Context::FRAMES_IN_FLIGHT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Context::Memory::Upload, sBindlessProbe.mBuf) || !sBindlessProbe.mBuf.mMapped)
    {
        return false;
    }
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = sBindlessProbe.mModule;
    ci.stage.pName = "main";
    ci.layout = sBindlessProbe.mLayout;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &sBindlessProbe.mPipe) != VK_SUCCESS)
    {
        sBindlessProbe.mPipe = VK_NULL_HANDLE;
        return false;
    }
    RK_DIAG("VkTex") << "bindless probe ready" << LL_ENDL;
    return true;
}

// the probe of one texture, for every frame slot: the text for its log line; `wrong` is set when a slot's two readings differ
std::string bindless_probe(Tex& t, bool& wrong)
{
    Renderer& r = Renderer::instance();
    Context& ctx = Context::instance();
    if (!t.mHandle || !t.mImage.valid() || t.mImage.mViewType != VK_IMAGE_VIEW_TYPE_2D || !t.mVkSampler || t.mImage.mLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || t.mImage.mExtent.width < 8 || t.mImage.mExtent.height < 8)
    {
        return " | probe skipped (no handle, sampler or 2D image in the shader read layout)";
    }
    if (!bindless_probe_init())
    {
        return " | probe unavailable";
    }
    if (RKVkBridge::inFrame() && !r.flushAndRestart(5))
    {
        return " | probe skipped (could not leave the frame)";
    }
    r.bindlessWritesNow();      // (the descriptors the handles name are written now, not at the next draw)
    const U32 slots = std::min<U32>(Context::frameCount(), Context::FRAMES_IN_FLIGHT);
    U8* base = (U8*)sBindlessProbe.mBuf.mMapped;
    memset(base, 0, kProbeRegion * Context::FRAMES_IN_FLIGHT);
    for (U32 s = 0; s < slots; ++s)
    {
        U32* meta = (U32*)(base + s * kProbeRegion);
        meta[0] = t.mHandle; meta[1] = 0; meta[2] = t.mImage.mExtent.width; meta[3] = t.mImage.mExtent.height;
    }
    VkDescriptorBufferInfo bi = { sBindlessProbe.mBuf.mBuffer, 0, VK_WHOLE_SIZE };
    VkDescriptorImageInfo ii = { t.mVkSampler, t.mImage.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w[2] = { { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }, { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET } };
    w[0].dstSet = sBindlessProbe.mSet; w[0].dstBinding = 0; w[0].descriptorCount = 1; w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[0].pBufferInfo = &bi;
    w[1].dstSet = sBindlessProbe.mSet; w[1].dstBinding = 1; w[1].descriptorCount = 1; w[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[1].pImageInfo = &ii;
    vkUpdateDescriptorSets(ctx.getDevice(), 2, w, 0, nullptr);
    const bool submitted = ctx.immediateSubmit([&](VkCommandBuffer cmd) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sBindlessProbe.mPipe);
        for (U32 s = 0; s < slots; ++s)
        {
            VkDescriptorSet sets[2] = { r.bindlessSet(s), sBindlessProbe.mSet };
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sBindlessProbe.mLayout, 0, 2, sets, 0, nullptr);
            vkCmdPushConstants(cmd, sBindlessProbe.mLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &s);
            vkCmdDispatch(cmd, 1, 1, 1);
        }
        VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    });
    if (!submitted)
    {
        return " | probe: the submit failed";
    }
    std::string text = " | bindless probe (16 texels through the handle against the image direct):";
    for (U32 s = 0; s < slots; ++s)
    {
        const U8* region = base + s * kProbeRegion;
        const U32* info = (const U32*)(region + 16);
        const float* via = (const float*)(region + 32);
        const float* direct = (const float*)(region + 32 + 256);
        float worst = 0.f;
        for (int k = 0; k < 64; ++k)
        {
            worst = std::max(worst, std::fabs(via[k] - direct[k]));
        }
        char buf[260];
        snprintf(buf, sizeof(buf), " slot%u descriptor %u max difference %.3f%s", s, info[0], worst, worst > 0.02f ? " MISMATCH" : "");
        text += buf;
        if (worst > 0.02f)
        {
            wrong = true;
            snprintf(buf, sizeof(buf), " (texel 0: via the handle %.2f %.2f %.2f %.2f, direct %.2f %.2f %.2f %.2f)", via[0], via[1], via[2], via[3], direct[0], direct[1], direct[2], direct[3]);
            text += buf;
        }
    }
    return text;
}
} // namespace

// <FS> 2026-11-14 (the user: the eyes bake slot shows a brown texture while the iris slot has the right one, until a rebake; the floater is drawn through the same handles as the avatar, so it cannot say whether
// the bake is brown or a handle shows another texture's image): per GL texture name, what the worker holds, and what the handle of the texture shows now: the image the handle points at belongs to the GL
// texture that "handle shows" names; a handle whose image belongs to ANOTHER texture is the bug
void describe_textures(const std::vector<U32>& names, const std::vector<std::string>& labels, const std::vector<U64>& finest, const std::vector<std::vector<U64>>& level_hashes, bool quiet)
{
    for (size_t i = 0; i < names.size(); ++i)
    {
        std::string text;
        bool wrong = false;
        auto found = sGL.mTextures.find(names[i]);
        if (names[i] == 0)
        {
            text = "no GL name (the texture has no image object)";
        }
        else if (found == sGL.mTextures.end())
        {
            text = "no GL texture of this name in the worker";
        }
        else
        {
            Tex& t = found->second;
            char buf[420];
            snprintf(buf, sizeof(buf), "%ux%u, %u levels allocated, %u hold data, image %s, view id %llu, bindless handle %u, pin %u, swizzle %s, store %u", t.mWidth, t.mHeight, t.mLevels, t.mValidLevels,
                     t.mImage.valid() ? "valid" : "NONE", (unsigned long long)t.mImage.mViewId, t.mHandle, t.mPinIndex, t.mSwizzleSet ? "set" : "default", (unsigned)t.mStore);
            text = buf;
            if (t.mHandle)
            {
                const std::string shows = Renderer::instance().describeSlot(t.mHandle);
                text += " | handle shows: " + shows;
                wrong = wrong || shows.find("DIFFERS") != std::string::npos || shows.find("FREE") != std::string::npos || shows.find("DESTROYED") != std::string::npos;
            }
            // the BC7 image as the GPU holds it, level 0, against what the viewer uploaded for it (a texture that was uploaded another way, or has no known hash, is not compared)
            if (i < finest.size() && finest[i] && t.mImage.valid() && formatInfo(t.mImage.mFormat).mCompressed)
            {
                Renderer& r = Renderer::instance();
                std::vector<U8> blocks;
                bool ok = true;
                if (RKVkBridge::inFrame() && !r.flushAndRestart(4))
                {
                    ok = false;
                }
                if (ok && r.readbackCompressedMip(t.mImage, 0, 0, blocks))
                {
                    const U64 h = rk_sparse_hash(blocks.data(), blocks.size());
                    char hb[160];
                    snprintf(hb, sizeof(hb), " | GPU level 0: %zu bytes hash %llx, the upload's %llx: %s", blocks.size(), (unsigned long long)h, (unsigned long long)finest[i], h == finest[i] ? "SAME" : "DIFFERENT");
                    text += hb;
                    wrong = wrong || h != finest[i];
                }
                else
                {
                    text += " | GPU level 0: readback failed";
                }
            }
            // every mip level the image holds, read back and compared with the hash of the same level of the chain the viewer uploaded: the draws of a small face sample the higher levels, which level 0 and the probe
            // (both at level 0) do not cover. And the sampler's level limits (the base and max level the viewer set, the levels that hold data)
            {
                char sb[200];
                snprintf(sb, sizeof(sb), " | sampler: base level %d, max level %d, levels holding data %u of %u", (int)t.mSampler.mBaseLevel, (int)t.mSampler.mMaxLevel, t.mValidLevels, t.mLevels);
                text += sb;
                // the image's life, oldest first (the last 32 events): kept image / new image (size) / grown chain / level uploaded (level, width) / committed from a staged name (name, its valid levels) / levels dropped / mipmaps / destroyed;
                // the tail of the image handle shows when the image changed
                static const char* const kinds[10] = { "?", "kept", "NEW", "GROWN", "up-bc", "up", "COMMIT", "drop", "mipmap", "destroy" };
                const U32 n = std::min<U32>(t.mEventCount, 32);
                text += " | image events (oldest first):";
                const U64 now_frame = Context::instance().getFrameNumber();
                for (U32 e = 0; e < n; ++e)
                {
                    const Tex::Event& ev = t.mEvents[(t.mEventCount - n + e) % 32];
                    char eb[120];
                    snprintf(eb, sizeof(eb), " [%s %d %d img..%04x %lld ago]", kinds[ev.mKind < 10 ? ev.mKind : 0], ev.mA, ev.mB, (unsigned)(ev.mImage & 0xFFFF), (long long)(now_frame - ev.mFrame));
                    text += eb;
                }
            }
            if (i < level_hashes.size() && !level_hashes[i].empty() && t.mImage.valid() && formatInfo(t.mImage.mFormat).mCompressed)
            {
                Renderer& r = Renderer::instance();
                bool ok = true;
                if (RKVkBridge::inFrame() && !r.flushAndRestart(6))
                {
                    ok = false;
                }
                std::string lv = " | mip levels against the upload:";
                for (U32 k = 0; ok && k < level_hashes[i].size() && k < t.mImage.mMipLevels; ++k)
                {
                    if (k >= t.mValidLevels)
                    {
                        lv += " L" + std::to_string(k) + " no data";
                        continue;
                    }
                    std::vector<U8> blocks;
                    if (!r.readbackCompressedMip(t.mImage, k, 0, blocks))
                    {
                        lv += " L" + std::to_string(k) + " readback failed";
                        continue;
                    }
                    const U64 gpu_hash = rk_sparse_hash(blocks.data(), blocks.size());
                    const bool same = gpu_hash == level_hashes[i][k];
                    lv += " L" + std::to_string(k) + (same ? " same" : " DIFFERENT");
                    if (!same)
                    {
                        // what the level holds instead: all zeros, the level of a known BC7 upload (the registry of the viewer's recent uploads: texture id, level, size, discard), or nothing known
                        bool zeros = true;
                        for (U8 b : blocks)
                        {
                            if (b)
                            {
                                zeros = false;
                                break;
                            }
                        }
                        const std::string known = RKImageBC7::lookupLevel(gpu_hash);
                        lv += zeros ? " (ALL ZERO)" : (known.empty() ? " (matches no known upload)" : " (holds " + known + ")");
                    }
                    wrong = wrong || !same;
                }
                text += lv;
            }
            // what the shaders see through the handle, in every frame slot, against the image read directly
            if (t.mHandle && t.mImage.valid())
            {
                text += bindless_probe(t, wrong);
            }
        }
        if (quiet && !wrong)
        {
            continue;
        }
        RK_DIAG("VkTex") << (quiet ? "own avatar texture CHECK " : "own avatar texture ") << (i < labels.size() ? labels[i] : std::string("?")) << " (GL name " << names[i] << "): " << text << LL_ENDL;
    }
}


//-----------------------------------------------------------------------------------------------------
// Arena phase 3: BLAS probe (RK_VK_BLAS_PROBE=1, needs RK_VK_RT=1 and the arena). One bottom-level acceleration structure per (vertex buffer, index buffer) pair, one geometry per
// distinct drawn index range, built or refitted at the end of the frame the buffer was drawn in. Nothing traces: the probe only measures what per-buffer structures cost
// (count, memory, build and refit rates, GPU time of the block, CPU time) while walking around and during a teleport. The positions are the vec4 array at the start of the
// vertex buffer (stride 16), the indices 16 bit.
//-----------------------------------------------------------------------------------------------------
namespace
{

bool probe_on()
{
    static const bool on = []() { const char* e = getenv("RK_VK_BLAS_PROBE"); return e && e[0] == '1'; }();
    return on;
}

U64 probe_env(const char* name, U64 fallback)
{
    const char* e = getenv(name);
    return e ? (U64)atoll(e) : fallback;
}

struct ProbeGeom
{
    U32 mFirst, mCount, mMaxVertex;
    bool operator<(const ProbeGeom& o) const { return mFirst != o.mFirst ? mFirst < o.mFirst : mCount < o.mCount; }
    bool operator==(const ProbeGeom& o) const { return mFirst == o.mFirst && mCount == o.mCount && mMaxVertex == o.mMaxVertex; }
};

struct ProbeBlas
{
    U32 mVb = 0, mIb = 0;
    U64 mVbEpoch = 0, mIbEpoch = 0;                 // the storage the geometry list and the structure belong to
    U64 mGeomVersion = ~0ull;                       // vertex buffer version the geometry list was collected under (a rewrite starts the list over)
    U64 mVbVersion = ~0ull, mIbVersion = ~0ull;     // contents at the last build
    std::vector<ProbeGeom> mGeoms;                  // drawn ranges, this version of the contents
    std::vector<ProbeGeom> mBuilt;                  // what the structure was built over (sorted)
    VkAccelerationStructureKHR mAs = VK_NULL_HANDLE;
    Buffer mStorage;
    U64 mPrims = 0;
    bool mQueued = false;
};

struct ProbeStats
{
    U64 mBuilds = 0, mRefits = 0, mGeomChanged = 0, mEvicted = 0, mPrimsBuilt = 0, mPrimsRefit = 0, mDeferred = 0, mOverBudget = 0, mRuns = 0, mFailed = 0;
    U64 mBuildBytes = 0;
    double mCpuMs = 0, mCpuMsMax = 0;
};

std::unordered_map<U64, ProbeBlas> sProbe;
std::vector<U64> sProbeTouched;         // pairs drawn since the last run
ProbeStats sProbeStats;
Buffer sProbeScratch;
U64 sProbeStorageBytes = 0;             // live structure storage
U64 sProbeRunCount = 0;

void probe_drop(ProbeBlas& p)
{
    if (p.mAs != VK_NULL_HANDLE)
    {
        Context& ctx = Context::instance();
        VkDevice dev = ctx.getDevice();
        VkAccelerationStructureKHR as = p.mAs;
        ctx.destroyLater([=]() { vkDestroyAccelerationStructureKHR(dev, as, nullptr); });     // before its storage: deferred calls run in order
        sProbeStorageBytes -= std::min<U64>(sProbeStorageBytes, p.mStorage.mSize);
        ctx.destroyBuffer(p.mStorage);
    }
    p.mAs = VK_NULL_HANDLE;
    p.mStorage = Buffer();
    p.mBuilt.clear();
    p.mVbVersion = p.mIbVersion = ~0ull;
    p.mPrims = 0;
}

// one drawn index range of a vertex / index buffer pair (called by the packet handlers for the opaque colour passes)
void probe_note(U32 vb_name, U32 ib_name, const Buf& vb, const Buf& ib, U32 first, U32 count, U32 max_vertex)
{
    if (!vb.mArena.valid() || !ib.mArena.valid() || count < 3)
    {
        return;
    }
    const U64 key = ((U64)vb_name << 32) | ib_name;
    ProbeBlas& p = sProbe[key];
    if (p.mVb == 0)
    {
        p.mVb = vb_name;
        p.mIb = ib_name;
        p.mVbEpoch = vb.mEpoch;
        p.mIbEpoch = ib.mEpoch;
    }
    else if (p.mVbEpoch != vb.mEpoch || p.mIbEpoch != ib.mEpoch)
    {
        probe_drop(p);                  // the name holds something else now
        p.mGeoms.clear();
        p.mVbEpoch = vb.mEpoch;
        p.mIbEpoch = ib.mEpoch;
        p.mGeomVersion = ~0ull;
        ++sProbeStats.mEvicted;
    }
    if (p.mGeomVersion != vb.mVersion)
    {
        p.mGeoms.clear();               // rewritten: the old ranges may not mean anything any more
        p.mGeomVersion = vb.mVersion;
    }
    bool found = false;
    for (const ProbeGeom& g : p.mGeoms)
    {
        if (g.mFirst == first && g.mCount == count)
        {
            found = true;
            break;
        }
    }
    if (!found && p.mGeoms.size() < 256)
    {
        p.mGeoms.push_back({ first, count, max_vertex });
    }
    if (!p.mQueued)
    {
        p.mQueued = true;
        sProbeTouched.push_back(key);
    }
}

struct ProbeJob
{
    ProbeBlas* mBlas = nullptr;
    bool mUpdate = false;
    std::vector<ProbeGeom> mSet;
    std::vector<VkAccelerationStructureGeometryKHR> mGeometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> mRanges;
    std::vector<U32> mCounts;
    VkAccelerationStructureBuildGeometryInfoKHR mInfo = {};
    VkDeviceSize mScratchSize = 0, mScratchOffset = 0;
    VkAccelerationStructureKHR mNewAs = VK_NULL_HANDLE;
    Buffer mNewStorage;
    U64 mPrims = 0;
    U64 mVbVersion = 0, mIbVersion = 0;
};

// builds and refits what the frame drew, outside any render pass (the frame end)
void probe_run()
{
    if (!probe_on() || sProbeTouched.empty())
    {
        return;
    }
    Context& ctx = Context::instance();
    const Capabilities& caps = ctx.getCaps();
    if (!caps.mRt.mEnabled || !caps.mRt.mUsable || !vkCmdBuildAccelerationStructuresKHR || !vkCreateAccelerationStructureKHR)
    {
        static bool said = false;
        if (!said)
        {
            said = true;
            LL_WARNS("VkGL") << "RK_VK_BLAS_PROBE: the device has no ray tracing enabled (RK_VK_RT=1)" << LL_ENDL;
        }
        for (U64 k : sProbeTouched) sProbe[k].mQueued = false;
        sProbeTouched.clear();
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    VkDevice dev = ctx.getDevice();
    static const U64 max_jobs = probe_env("RK_VK_BLAS_PROBE_MAX_BUILDS", 64);
    static const U64 max_storage = probe_env("RK_VK_BLAS_PROBE_MB", 2048) << 20;
    const VkDeviceSize align = std::max<VkDeviceSize>(caps.mRt.mScratchAlignment, 128);
    const U64 frame_now = ctx.getFrameNumber();

    // forget structures over names that are gone or hold something else (now and then: a name that is drawn again is checked when it is noted)
    if (++sProbeRunCount % 300 == 0)
    {
        for (auto it = sProbe.begin(); it != sProbe.end();)
        {
            auto vit = sGL.mBuffers.find(it->second.mVb);
            auto iit = sGL.mBuffers.find(it->second.mIb);
            if (vit == sGL.mBuffers.end() || iit == sGL.mBuffers.end() || vit->second.mEpoch != it->second.mVbEpoch || iit->second.mEpoch != it->second.mIbEpoch)
            {
                probe_drop(it->second);
                if (it->second.mQueued)
                {
                    ++it;           // still in the touched list; the next sweep takes it
                    continue;
                }
                it = sProbe.erase(it);
                ++sProbeStats.mEvicted;
            }
            else
            {
                ++it;
            }
        }
    }

    std::vector<ProbeJob> jobs;
    jobs.reserve((size_t)max_jobs);
    U64 scratch_total = 0;
    for (U64 key : sProbeTouched)
    {
        auto pit = sProbe.find(key);
        if (pit == sProbe.end())
        {
            continue;
        }
        ProbeBlas& p = pit->second;
        p.mQueued = false;
        auto vit = sGL.mBuffers.find(p.mVb);
        auto iit = sGL.mBuffers.find(p.mIb);
        if (vit == sGL.mBuffers.end() || iit == sGL.mBuffers.end() || vit->second.mEpoch != p.mVbEpoch || iit->second.mEpoch != p.mIbEpoch
            || !vit->second.mVk.mAddress || !iit->second.mVk.mAddress || p.mGeoms.empty())
        {
            continue;
        }
        Buf& vb = vit->second;
        Buf& ib = iit->second;
        std::vector<ProbeGeom> set = p.mGeoms;
        std::sort(set.begin(), set.end());
        const bool same_set = p.mAs != VK_NULL_HANDLE && set == p.mBuilt;
        if (same_set && p.mVbVersion == vb.mVersion && p.mIbVersion == ib.mVersion)
        {
            continue;               // nothing changed
        }
        if (jobs.size() >= max_jobs)
        {
            ++sProbeStats.mDeferred;
            continue;
        }
        ProbeJob job;
        job.mBlas = &p;
        job.mUpdate = same_set;
        job.mVbVersion = vb.mVersion;
        job.mIbVersion = ib.mVersion;
        for (const ProbeGeom& g : set)
        {
            if (((U64)g.mFirst + g.mCount) * 2 > ib.mVk.mSize || vb.mVk.mSize < 16)
            {
                continue;           // outside the data (a stale range): not part of the structure
            }
            const U32 max_vertex = std::min<U32>(g.mMaxVertex, (U32)((vb.mVk.mSize - 12) / 16));
            VkAccelerationStructureGeometryKHR geo = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
            geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            VkAccelerationStructureGeometryTrianglesDataKHR& t = geo.geometry.triangles;
            t.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            t.vertexData.deviceAddress = vb.mVk.mAddress;
            t.vertexStride = 16;
            t.maxVertex = max_vertex;
            t.indexType = VK_INDEX_TYPE_UINT16;
            t.indexData.deviceAddress = ib.mVk.mAddress + 2ull * g.mFirst;
            job.mGeometries.push_back(geo);
            VkAccelerationStructureBuildRangeInfoKHR range = {};
            range.primitiveCount = g.mCount / 3;
            job.mRanges.push_back(range);
            job.mCounts.push_back(range.primitiveCount);
            job.mPrims += range.primitiveCount;
            job.mSet.push_back(g);
        }
        if (job.mGeometries.empty())
        {
            continue;
        }
        job.mInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        job.mInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        job.mInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        job.mInfo.mode = job.mUpdate ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        job.mInfo.geometryCount = (U32)job.mGeometries.size();
        job.mInfo.pGeometries = job.mGeometries.data();
        VkAccelerationStructureBuildSizesInfoKHR sizes = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
        vkGetAccelerationStructureBuildSizesKHR(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &job.mInfo, job.mCounts.data(), &sizes);
        if (job.mUpdate)
        {
            job.mInfo.srcAccelerationStructure = p.mAs;
            job.mInfo.dstAccelerationStructure = p.mAs;
            job.mScratchSize = sizes.updateScratchSize;
        }
        else
        {
            if (sProbeStorageBytes + sizes.accelerationStructureSize > max_storage)
            {
                ++sProbeStats.mOverBudget;
                continue;
            }
            if (!ctx.createBuffer(sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, Context::Memory::Device, job.mNewStorage))
            {
                ++sProbeStats.mFailed;
                continue;
            }
            VkAccelerationStructureCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
            ci.buffer = job.mNewStorage.mBuffer;
            ci.size = sizes.accelerationStructureSize;
            ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            if (vkCreateAccelerationStructureKHR(dev, &ci, nullptr, &job.mNewAs) != VK_SUCCESS)
            {
                ctx.destroyBuffer(job.mNewStorage);
                ++sProbeStats.mFailed;
                continue;
            }
            sProbeStorageBytes += job.mNewStorage.mSize;
            job.mInfo.dstAccelerationStructure = job.mNewAs;
            job.mScratchSize = sizes.buildScratchSize;
        }
        job.mScratchOffset = (scratch_total + align - 1) / align * align;
        scratch_total = job.mScratchOffset + job.mScratchSize;
        vb.mLastUseFrame = frame_now;       // the GPU reads these buffers this frame: a CPU rewrite of a host-written range must rename first
        ib.mLastUseFrame = frame_now;
        jobs.push_back(std::move(job));
    }
    sProbeTouched.clear();
    if (jobs.empty())
    {
        return;
    }

    auto undo_jobs = [&]() {
        for (ProbeJob& j : jobs)
        {
            if (j.mNewAs != VK_NULL_HANDLE)
            {
                VkAccelerationStructureKHR as = j.mNewAs;
                ctx.destroyLater([=]() { vkDestroyAccelerationStructureKHR(dev, as, nullptr); });
                sProbeStorageBytes -= std::min<U64>(sProbeStorageBytes, j.mNewStorage.mSize);
                ctx.destroyBuffer(j.mNewStorage);
            }
        }
    };

    // one scratch buffer for all builds of the frame (the barrier at the start of the block orders it after the previous frame's builds)
    if (!sProbeScratch.valid() || sProbeScratch.mSize < scratch_total + align)
    {
        ctx.destroyBuffer(sProbeScratch);
        if (!ctx.createBuffer((scratch_total + align) * 3 / 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Context::Memory::Device, sProbeScratch))
        {
            undo_jobs();
            ++sProbeStats.mFailed;
            return;
        }
    }
    const VkDeviceAddress scratch_base = (sProbeScratch.mAddress + align - 1) / align * align;
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos;
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> ranges;
    for (ProbeJob& j : jobs)
    {
        j.mInfo.scratchData.deviceAddress = scratch_base + j.mScratchOffset;
        infos.push_back(j.mInfo);
        ranges.push_back(j.mRanges.data());
    }
    const bool recorded = Renderer::instance().recordExternal({}, [&](VkCommandBuffer cmd) {
        ctx.gpuStamp(Context::stampTag("blas probe"));
        VkMemoryBarrier2 before = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        before.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        before.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        before.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        before.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &before;
        vkCmdPipelineBarrier2(cmd, &dep);
        vkCmdBuildAccelerationStructuresKHR(cmd, (U32)infos.size(), infos.data(), ranges.data());
        VkMemoryBarrier2 after = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        after.srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        after.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        after.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        after.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        dep.pMemoryBarriers = &after;
        vkCmdPipelineBarrier2(cmd, &dep);
    });
    if (!recorded)
    {
        undo_jobs();            // no frame is being recorded; the ranges are noted again when they are drawn
        return;
    }
    for (ProbeJob& j : jobs)
    {
        ProbeBlas& p = *j.mBlas;
        if (j.mUpdate)
        {
            ++sProbeStats.mRefits;
            sProbeStats.mPrimsRefit += j.mPrims;
        }
        else
        {
            if (p.mAs != VK_NULL_HANDLE)
            {
                ++sProbeStats.mGeomChanged;
                probe_drop(p);
            }
            p.mAs = j.mNewAs;
            p.mStorage = j.mNewStorage;
            ++sProbeStats.mBuilds;
            sProbeStats.mPrimsBuilt += j.mPrims;
            sProbeStats.mBuildBytes += j.mNewStorage.mSize;
        }
        p.mBuilt = j.mSet;
        p.mVbVersion = j.mVbVersion;
        p.mIbVersion = j.mIbVersion;
        p.mPrims = j.mPrims;
    }
    ++sProbeStats.mRuns;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    sProbeStats.mCpuMs += ms;
    sProbeStats.mCpuMsMax = std::max(sProbeStats.mCpuMsMax, ms);
}

std::string probe_report(double frames)
{
    U32 live = 0;
    U64 prims = 0;
    for (const auto& kv : sProbe)
    {
        if (kv.second.mAs != VK_NULL_HANDLE)
        {
            ++live;
            prims += kv.second.mPrims;
        }
    }
    const ProbeStats& s = sProbeStats;
    char buf[900];
    snprintf(buf, sizeof(buf),
             "blas probe: %u live structures over %zu buffer pairs (%.0f MB storage, %.1f MB scratch, %.2f M triangles); per frame: %.2f builds (%.0f tri), %.2f refits (%.0f tri), geometry-set rebuilds %.3f, "
             "evicted %.3f, deferred by the per-frame cap %.3f, over the memory cap %.3f, failed %.3f; blocks recorded %.2f/frame, CPU %.3f ms/frame (worst block %.2f ms)",
             live, sProbe.size(), (double)sProbeStorageBytes / 1048576.0, (double)sProbeScratch.mSize / 1048576.0, (double)prims / 1e6,
             (double)s.mBuilds / frames, (double)s.mPrimsBuilt / frames, (double)s.mRefits / frames, (double)s.mPrimsRefit / frames, (double)s.mGeomChanged / frames,
             (double)s.mEvicted / frames, (double)s.mDeferred / frames, (double)s.mOverBudget / frames, (double)s.mFailed / frames, (double)s.mRuns / frames, s.mCpuMs / frames, s.mCpuMsMax);
    return buf;
}

} // anonymous namespace

// ray query shadows: a caster draw of a shadow pass, for the scene the lighting traces (rkvkrt.cpp)
static void buffer_info_of(const Buf& b, BufferInfo& out)
{
    out = BufferInfo();
    out.mAddress = b.mArena.valid() ? (unsigned long long)b.mVk.mAddress : 0;
    out.mSize = b.mSize;
    out.mEpoch = b.mEpoch;
    out.mVersion = b.mVersion;
    out.mMoves = b.mMoves;
    out.mDevice = b.mDevicePath;
    out.mMapped = b.mArena.valid() ? b.mArena.mMapped : nullptr;
    out.mCpu = (!b.mShadow.empty() && b.mShadow.size() >= b.mSize) ? b.mShadow.data() : nullptr;
    if (!b.mVk.valid())
    {
        out.mAddress = 0;
    }
}

static void note_rt_caster(U32 pass, U32 vb, U32 ib, const Buf& vbuf, const Buf& ibuf, U32 first, U32 count, U32 matrix_id, U32 kind, const F32* model, const Rt::AlphaInfo* alpha = nullptr, RKVk::Rt::CasterRef* ref = nullptr)
{
    Rt::Caster c;
    c.mVb = vb;
    c.mIb = ib;
    c.mFirst = first;
    c.mCount = count;
    c.mMatrixId = matrix_id;
    c.mKind = kind;
    c.mModel = model;
    c.mAlpha = alpha;
    c.mPass = pass;
    if (kind == 1 || alpha)
    {
        // the alpha test (and the material tables' hit shading) reads these buffers while the lighting runs: watched for moves, and in use this frame (a CPU rewrite of a host-written range has to rename it first)
        const U64 frame_now = Context::instance().getFrameNumber();
        Buf& vb_rw = const_cast<Buf&>(vbuf);
        Buf& ib_rw = const_cast<Buf&>(ibuf);
        vb_rw.mRtWatched = ib_rw.mRtWatched = true;
        vb_rw.mRtName = vb;
        ib_rw.mRtName = ib;
        vb_rw.mLastUseFrame = ib_rw.mLastUseFrame = frame_now;
    }
    buffer_info_of(vbuf, c.mVi);
    buffer_info_of(ibuf, c.mIi);
    Rt::noteCaster(c, ref);
}

// <FS> skin catcher: the palettes of a frame live in scratch memory the worker wrote (the shared list's segments, or a packet's own list); the device address a job reads is paired here with
// the host pointer of the same bytes, so the scene call can look at what the CPU side held when it made the job (a job whose vertices went to the origin: was the palette zero on the CPU too,
// or did the GPU read something else?). A ring of the frame's allocations; a lookup only answers for this frame.
struct PalCpu { U64 mAddress; U32 mBytes; const U8* mPtr; U64 mFrame; };
static std::vector<PalCpu> sPalCpu;
static void palette_cpu_register(U64 address, U32 bytes, const void* ptr)
{
    if (!address || !ptr || !bytes)
    {
        return;
    }
    if (sPalCpu.size() >= 4096)
    {
        sPalCpu.erase(sPalCpu.begin(), sPalCpu.begin() + 2048);
    }
    sPalCpu.push_back({ address, bytes, (const U8*)ptr, Context::instance().getFrameNumber() });
}
static const F32* palette_cpu_of(U64 address, U32 bytes)
{
    const U64 frame = Context::instance().getFrameNumber();
    for (size_t k = sPalCpu.size(); k-- > 0; )
    {
        const PalCpu& r = sPalCpu[k];
        if (r.mFrame != frame)
        {
            if (r.mFrame < frame)
            {
                break;                  // older entries only from here on
            }
            continue;
        }
        if (address >= r.mAddress && address + bytes <= r.mAddress + r.mBytes)
        {
            return (const F32*)(r.mPtr + (address - r.mAddress));
        }
    }
    return nullptr;
}

// a rigged caster draw for the ray scene: skinned on the GPU into a copy of its vertices (Rt::noteSkinned)
static void note_rt_skinned(U32 pass, const RKVkBridge::ShadowSkinEntry& e, const Buf& vbuf, const Buf& ibuf, U64 palette_address, const F32* model)
{
    Rt::SkinCaster c;
    c.mAvatarId = e.mAvatarId;
    c.mSkinId = e.mSkinId;
    c.mVb = e.mVertexBuffer;
    c.mIb = e.mIndexBuffer;
    c.mFirst = e.mFirstIndex;
    c.mCount = e.mIndexCount;
    c.mVertexFirst = e.mVertexFirst;
    c.mVertexCount = e.mVertexCount;
    c.mWeightOffset = e.mWeightOffset;
    c.mJoints = e.mJoints;
    c.mPalette = palette_address;
    c.mPaletteCpu = palette_cpu_of(palette_address, 48u * e.mJoints);
    c.mModel = model;
    c.mPass = pass;
    memcpy(c.mAvatarPos, e.mAvatarPos, sizeof(c.mAvatarPos));
    c.mAvatarKind = e.mAvatarKind;
    Rt::AlphaInfo info;
    if (Rt::materialsOn() && e.mMaterial)
    {
        // ray scene materials: an opaque draw names its material and the arrays the hit shading reads (no alpha test: kind 0)
        info.mFlags = (e.mTexcoordOffset ? 8u : 0u) | (e.mColorOffset ? 16u : 0u);
        info.mTexcoordOffset = e.mTexcoordOffset;
        info.mColorOffset = e.mColorOffset;
        info.mNormalOffset = e.mNormalOffset;
        info.mMaterial = e.mMaterial;
        c.mAlpha = &info;
    }
    buffer_info_of(vbuf, c.mVi);
    buffer_info_of(ibuf, c.mIi);
    Rt::noteSkinned(c);
}

// the same for a rigged alpha masked draw: the structure of its avatar gets a geometry with the alpha test
static void note_rt_skinned_alpha(U32 pass, const RKVkBridge::ShadowAlphaEntry& e, const Buf& vbuf, const Buf& ibuf, U64 palette_address, const F32* model)
{
    Rt::AlphaInfo alpha;
    alpha.mFlags = e.mFlags & (31u | RKVkBridge::ALPHA_HARD);
    alpha.mTexcoordOffset = e.mTexcoordOffset;
    alpha.mColorOffset = e.mColorOffset;
    memcpy(alpha.mTextures, e.mTextures, sizeof(alpha.mTextures));
    alpha.mCutoff = e.mCutoff;
    if (e.mFlags & (RKVkBridge::ALPHA_HARD | RKVkBridge::ALPHA_UV))
    {
        memcpy(alpha.mUv, e.mUv, sizeof(alpha.mUv));         // the glTF texture transform, or the texture animation of a rigged masked draw
    }
    if (Rt::materialsOn())
    {
        alpha.mNormalOffset = e.mNormalOffset;
        alpha.mMaterial = e.mMaterial;
    }
    Rt::SkinCaster c;
    c.mAvatarId = e.mAvatarId;
    c.mSkinId = e.mSkinId;
    c.mVb = e.mVertexBuffer;
    c.mIb = e.mIndexBuffer;
    c.mFirst = e.mFirstIndex;
    c.mCount = e.mIndexCount;
    c.mVertexFirst = e.mVertexFirst;
    c.mVertexCount = e.mVertexCount;
    c.mWeightOffset = e.mWeightOffset;
    c.mJoints = e.mJoints;
    c.mPalette = palette_address;
    c.mPaletteCpu = palette_cpu_of(palette_address, 48u * e.mJoints);
    c.mModel = model;
    c.mPass = pass;
    memcpy(c.mAvatarPos, e.mAvatarPos, sizeof(c.mAvatarPos));
    c.mAvatarKind = e.mAvatarKind;
    c.mKind = 1;
    c.mAlpha = &alpha;
    buffer_info_of(vbuf, c.mVi);
    buffer_info_of(ibuf, c.mIi);
    Rt::noteSkinned(c);
}

// the worker side of a record of casters the old path draws (kind 5): nothing is drawn, the ray scene gets them (opaque, or with the alpha test and the texture transform)
static void on_rt_only_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!Rt::active() || h.mEntries == 0)
    {
        return;
    }
    const RKVkBridge::ShadowAlphaEntry* entries = (const RKVkBridge::ShadowAlphaEntry*)blob;
    const F32* matrices = (const F32*)(blob + sizeof(RKVkBridge::ShadowAlphaEntry) * h.mEntries);
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const RKVkBridge::ShadowAlphaEntry& e = entries[i];
        Buf* vb = packet_buffer(e.mVertexBuffer);
        Buf* ib = packet_buffer(e.mIndexBuffer);
        if (!vb || !ib || !vb->mVk.valid() || !ib->mVk.valid() || !vb->mVk.mAddress || !ib->mVk.mAddress)
        {
            continue;
        }
        const F32* model = e.mMatrix ? matrices + 16 * (size_t)e.mMatrix : nullptr;
        if (e.mFlags & RKVkBridge::ALPHA_RAY_ONLY)
        {
            Rt::AlphaInfo info;
            if (Rt::materialsOn())
            {
                info.mFlags = (e.mTexcoordOffset ? 8u : 0u) | (e.mColorOffset ? 16u : 0u);
                info.mTexcoordOffset = e.mTexcoordOffset;
                info.mColorOffset = e.mColorOffset;
                info.mNormalOffset = e.mNormalOffset;
                info.mMaterial = e.mMaterial;
            }
            note_rt_caster(h.mPass, e.mVertexBuffer, e.mIndexBuffer, *vb, *ib, e.mFirstIndex, e.mIndexCount, e.mMatrixId, 0, model, Rt::materialsOn() ? &info : nullptr);
            continue;
        }
        Rt::AlphaInfo alpha;
        alpha.mFlags = e.mFlags & (31u | 64u);
        alpha.mTexcoordOffset = e.mTexcoordOffset;
        alpha.mColorOffset = e.mColorOffset;
        memcpy(alpha.mTextures, e.mTextures, sizeof(alpha.mTextures));
        alpha.mCutoff = e.mCutoff;
        memcpy(alpha.mUv, e.mUv, sizeof(alpha.mUv));
        alpha.mNormalOffset = e.mNormalOffset;
        alpha.mMaterial = e.mMaterial;
        note_rt_caster(h.mPass, e.mVertexBuffer, e.mIndexBuffer, *vb, *ib, e.mFirstIndex, e.mIndexCount, e.mMatrixId, 1, model, &alpha);
    }
}

// S4 A2: the frame's shared palette list (kind 27): segments of whole palettes, each in scratch memory of this frame, found by the absolute float offset the entries carry
static U64 palette_segment_address(U32 offset)
{
    for (size_t k = gFrameState.mPalSegs.size(); k-- > 0; )
    {
        const PalSeg& s = gFrameState.mPalSegs[k];
        if (offset >= s.mStart && offset < s.mStart + s.mFloats)
        {
            return s.mAddress + 4ull * (offset - s.mStart);
        }
    }
    return 0;
}

// what a record names a shared palette by: an id when the viewer sent this frame's ids (kind 40), else the float offset in the frame's list. 0 = not found (the draw is skipped, as before)
static U64 palette_address(U32 value)
{
    if (gFrameState.mPalIdFrame != gFrameState.mPalFrame)
    {
        return palette_segment_address(value);
    }
    const U32 index = value & 0xFFFFFFu;
    const std::vector<PalIdSlot>& table = gFrameState.mPalIds[gFrameState.mPalFrame & 1];
    if (index < table.size())
    {
        const PalIdSlot& s = table[index];
        if (s.mId == value && s.mFrame == gFrameState.mPalFrame && s.mAddress)
        {
            return s.mAddress;
        }
    }
    static U64 misses = 0;
    if (++misses <= 5)
    {
        LL_WARNS("PalId") << "palette id " << value << " has no address in frame " << gFrameState.mPalFrame << " (" << misses << " so far)" << LL_ENDL;
    }
    return 0;
}

// an id's address in this frame's table; 0 = not there (the frame's pairs did not name it)
static U64 palette_id_address(U32 id)
{
    if (gFrameState.mPalIdFrame != gFrameState.mPalFrame)
    {
        return 0;
    }
    const U32 index = id & 0xFFFFFFu;
    const std::vector<PalIdSlot>& table = gFrameState.mPalIds[gFrameState.mPalFrame & 1];
    if (index < table.size())
    {
        const PalIdSlot& s = table[index];
        if (s.mId == id && s.mFrame == gFrameState.mPalFrame && s.mAddress)
        {
            return s.mAddress;
        }
    }
    return 0;
}

// <FS> P1 step 3: kind 40: the palettes the viewer stamped into the frame's list, as (id, float offset) pairs (mEntries of them in the blob); each offset is resolved to an address now, the records that follow name the palette by its id
static void on_palette_ids(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (h.mPass != gFrameState.mPalFrame)
    {
        gFrameState.mPalFrame = h.mPass;
        gFrameState.mPalSegs.clear();
    }
    gFrameState.mPalIdFrame = h.mPass;
    ++gFrameState.mPalIdsEpoch;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        U32 pair[2];
        memcpy(pair, blob + (size_t)i * sizeof(pair), sizeof(pair));
        const U32 index = pair[0] & 0xFFFFFFu;
        std::vector<PalIdSlot>& table = gFrameState.mPalIds[h.mPass & 1];
        if (index >= table.size())
        {
            table.resize((size_t)index + 1024, PalIdSlot{ 0, ~0u, 0 });
        }
        table[index] = PalIdSlot{ pair[0], h.mPass, palette_segment_address(pair[1]) };
    }
}

// <FS> PLAN-avatars.md rigged draws as rows, P1: kind 39: part of the frame's palette list that the viewer wrote straight into a palette arena (mEntries = the arena, mFragment = the first float, mPaletteFloats = how many):
// a segment of the frame's list at the arena's own address, no copy; the arena is held until frameCount() + 3 renderer frames after this record
static void on_palette_arena(const RKVkBridge::ShadowPacketsHeader& h)
{
    if (h.mPass != gFrameState.mPalFrame)
    {
        gFrameState.mPalFrame = h.mPass;
        gFrameState.mPalSegs.clear();
    }
    RKVkBridge::PaletteArena arena;
    if (h.mPaletteFloats == 0 || !RKVkBridge::paletteArenaInfo(h.mEntries, arena) || (U64)h.mFragment + h.mPaletteFloats > arena.mFloats)
    {
        return;
    }
    const U64 address = arena.mAddress + 4ull * h.mFragment;
    gFrameState.mPalSegs.push_back({ h.mFragment, h.mPaletteFloats, address });
    palette_cpu_register(address, 4u * h.mPaletteFloats, arena.mPtr + h.mFragment);        // (the skin catcher's snapshot)
    RKVkBridge::paletteArenaSent(h.mEntries, Context::instance().getFrameNumber() + Context::frameCount() + 3);
    Context::instance().flight(Context::FL_PAL_SEG, (unsigned long long)h.mFragment, (unsigned long long)h.mPaletteFloats, (unsigned long long)address, (unsigned long long)h.mPass);
}

static void on_palette_segment(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (h.mPass != gFrameState.mPalFrame)
    {
        gFrameState.mPalFrame = h.mPass;
        gFrameState.mPalSegs.clear();
    }
    if (h.mPaletteFloats == 0)
    {
        return;
    }
    Renderer::ScratchAlloc a = Renderer::instance().allocPaletteScratch(4 * (size_t)h.mPaletteFloats);
    if (!a.mPtr || !a.mAddress)
    {
        return;
    }
    memcpy(a.mPtr, blob, 4 * (size_t)h.mPaletteFloats);
    gFrameState.mPalSegs.push_back({ h.mFragment, h.mPaletteFloats, (U64)a.mAddress });
    palette_cpu_register((U64)a.mAddress, 4u * h.mPaletteFloats, a.mPtr);        // (the skin catcher's snapshot)
    Context::instance().flight(Context::FL_PAL_SEG, (unsigned long long)h.mFragment, (unsigned long long)h.mPaletteFloats, (unsigned long long)a.mAddress, (unsigned long long)h.mPass);
}

// GPU-LIFETIMES.md step 3: the buffers a record entry draws from are found through this one: finding them IS the stamp (the GPU reads them this frame: a CPU rewrite of a host-written range
// has to rename first, see write_buffer). A record kind that looks its buffers up this way cannot forget the stamp; a buffer that was found and then not drawn is only held one frame longer.
static Buf* packet_buffer_used(U32 name, U64 frame)
{
    Buf* b = packet_buffer(name);
    if (b)
    {
        b->mLastUseFrame = frame;
    }
    return b;
}

// <FS> 2026-12-02 (two device losses in a "Deferred Shadow Pull Shader" draw, vertex_01 at the same instruction, a read just past the end of an arena block, 1,044,480 bytes past a positions base: an index near 0xFFFF):
// the static shadow pull records (the plain ones and the resident table) took the first index and the count of an entry as they came and only looked that both buffers exist. Here the entry is checked against the
// buffers' own ranges: its indices must lie inside the index buffer (16 bit indices, first + count of them), and the vertex limit the shader clamps to is the number of 16 byte vertices the vertex buffer's range
// holds. An entry that does not fit is not drawn (count 0) and said (the first ten, then every 1000th). The number of entries skipped is sShadowRangeSkipped.
static U64 sShadowRangeSkipped = 0;
static bool shadow_pull_range(const char* where, U32 vb_name, U32 ib_name, const Buf& vb, const Buf& ib, U32 first, U32 count, U32& vertex_limit)
{
    const U64 vb_bytes = (U64)vb.mVk.mSize, ib_bytes = (U64)ib.mVk.mSize;
    vertex_limit = (U32)std::min<U64>(vb_bytes / 16, 0xFFFFFFFFull);
    if (count == 0 || (vertex_limit != 0 && ((U64)first + count) * 2 <= ib_bytes))
    {
        return true;
    }
    ++sShadowRangeSkipped;
    if (sShadowRangeSkipped <= 10 || sShadowRangeSkipped % 1000 == 0)
    {
        LL_WARNS("VkShadowGuard") << "a " << where << " shadow entry does not fit its buffers and is not drawn: vertex buffer " << vb_name << " (" << vb_bytes << " bytes, " << vertex_limit << " vertices), index buffer " << ib_name << " ("
                                  << ib_bytes << " bytes), first index " << first << ", count " << count << " (needs " << ((U64)first + count) * 2 << " bytes of indices); " << sShadowRangeSkipped << " so far" << LL_ENDL;
    }
    return false;
}

// the worker side of kinds 6 and 7: rigged draws of the main view, only named to the ray scene (palettes are copied into the frame's scratch memory the scene call reads)
static void on_rigged_note_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    Context::instance().flight(Context::FL_RT_NOTE, (unsigned long long)h.mKind, (unsigned long long)h.mEntries, (unsigned long long)h.mPaletteFloats, (unsigned long long)h.mPass);
    if (!Rt::active() || h.mEntries == 0)
    {
        return;
    }
    const bool alpha_entries = h.mKind == 7;
    const size_t entry_bytes = alpha_entries ? sizeof(RKVkBridge::ShadowAlphaEntry) : sizeof(RKVkBridge::ShadowSkinEntry);
    const F32* matrices = (const F32*)(blob + entry_bytes * h.mEntries);
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        if (alpha_entries)
        {
            const RKVkBridge::ShadowAlphaEntry& e = ((const RKVkBridge::ShadowAlphaEntry*)blob)[i];
            Buf* vb = packet_buffer(e.mVertexBuffer);
            Buf* ib = packet_buffer(e.mIndexBuffer);
            // debug: why a rigged alpha entry of the main view is turned away here (counted, logged about once in 600 packets)
            static U64 why[6] = {}, packets = 0;
            static std::string examples;
            if (i == 0 && ++packets % 600 == 0)
            {
                RK_DIAG("VkRt") << "rigged alpha packets (main view naming): no vertex buffer " << why[0] << ", no index buffer " << why[1] << ", vertex buffer not valid " << why[2] << ", index buffer not valid " << why[3]
                    << ", no address " << why[4] << ", noted " << why[5] << "; skipped examples (triangles vb/ib name):" << examples << LL_ENDL;
                memset(why, 0, sizeof(why));
                examples.clear();
            }
            int reason = -1;
            if (!vb) reason = 0;
            else if (!ib) reason = 1;
            else if (!vb->mVk.valid()) reason = 2;
            else if (!ib->mVk.valid()) reason = 3;
            else if (!vb->mVk.mAddress || !ib->mVk.mAddress) reason = 4;
            if (reason >= 0)
            {
                ++why[reason];
                if (examples.size() < 400)
                {
                    examples += " " + std::to_string(e.mIndexCount / 3) + " " + std::to_string(e.mVertexBuffer) + "/" + std::to_string(e.mIndexBuffer) + "(" + std::to_string(reason) + ")";
                }
            }
            else
            {
                ++why[5];
            }
            if (!vb || !ib || !vb->mVk.valid() || !ib->mVk.valid() || !vb->mVk.mAddress || !ib->mVk.mAddress || !(e.mFlags & RKVkBridge::ALPHA_RIGGED))
            {
                continue;
            }
            const U64 pal_alpha = palette_address(e.mPaletteOffset);        // (the palettes are in the frame's shared list)
            if (!pal_alpha)
            {
                continue;
            }
            note_rt_skinned_alpha(h.mPass, e, *vb, *ib, pal_alpha, e.mMatrix ? matrices + 16 * (size_t)e.mMatrix : nullptr);
        }
        else
        {
            const RKVkBridge::ShadowSkinEntry& e = ((const RKVkBridge::ShadowSkinEntry*)blob)[i];
            Buf* vb = packet_buffer(e.mVertexBuffer);
            Buf* ib = packet_buffer(e.mIndexBuffer);
            if (!vb || !ib || !vb->mVk.valid() || !ib->mVk.valid() || !vb->mVk.mAddress || !ib->mVk.mAddress)
            {
                continue;
            }
            const U64 pal = palette_address(e.mPaletteOffset);
            if (!pal)
            {
                continue;
            }
            note_rt_skinned(h.mPass, e, *vb, *ib, pal, e.mMatrix ? matrices + 16 * (size_t)e.mMatrix : nullptr);
        }
    }
}

// the worker side of a record of the body meshes of avatars (kind 4): nothing is drawn, the ray scene skins them on the GPU
static void on_body_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!Rt::active() || h.mEntries == 0)
    {
        return;
    }
    const RKVkBridge::ShadowBodyEntry* entries = (const RKVkBridge::ShadowBodyEntry*)blob;
    const F32* palette_source = (const F32*)(blob + sizeof(RKVkBridge::ShadowBodyEntry) * h.mEntries);
    Renderer& r = Renderer::instance();
    Renderer::ScratchAlloc palettes;
    if (h.mPaletteFloats)
    {
        palettes = r.allocPaletteScratch(4 * (size_t)h.mPaletteFloats);
        palette_cpu_register((U64)palettes.mAddress, 4u * h.mPaletteFloats, palettes.mPtr);        // (the skin catcher's snapshot)       // the memory of the frame: the scene call of this frame reads it
        if (!palettes.mPtr || !palettes.mAddress)
        {
            return;
        }
        memcpy(palettes.mPtr, palette_source, 4 * (size_t)h.mPaletteFloats);
    }
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const RKVkBridge::ShadowBodyEntry& e = entries[i];
        Buf* vb = packet_buffer(e.mVertexBuffer);
        Buf* ib = packet_buffer(e.mIndexBuffer);
        if (!vb || !ib || !vb->mVk.valid() || !ib->mVk.valid() || !vb->mVk.mAddress || !ib->mVk.mAddress)
        {
            continue;
        }
        Rt::SkinCaster c;
        c.mAvatarId = e.mAvatarId;
        c.mSkinId = e.mMeshId;
        c.mVb = e.mVertexBuffer;
        c.mIb = e.mIndexBuffer;
        c.mFirst = e.mFirstIndex;
        c.mCount = e.mIndexCount;
        c.mVertexFirst = e.mVertexFirst;
        c.mVertexCount = e.mVertexCount;
        c.mWeightOffset = e.mWeightOffset;
        c.mJoints = e.mJoints;
        c.mMode = e.mMode;
        memcpy(c.mAvatarPos, e.mAvatarPos, sizeof(c.mAvatarPos));
        c.mSelf = e.mSelf;
        c.mPalette = e.mMode == 1 ? (U64)palettes.mAddress : 0;
        c.mModel = e.mMode == 2 ? e.mModel : nullptr;
        c.mPass = h.mPass;
        Rt::AlphaInfo alpha;
        if (e.mAlphaFlags)
        {
            // hair, eyelashes, skirt: one texture, the alpha cut at the cutoff (the old shadow shader's semi-transparent dithering is dropped)
            c.mKind = 1;
            alpha.mFlags = e.mAlphaFlags;
            alpha.mTexcoordOffset = e.mTexcoordOffset;
            alpha.mTextures[0] = e.mTexture;
            alpha.mCutoff = e.mCutoff;
            c.mAlpha = &alpha;
        }
        if (Rt::materialsOn() && e.mMaterial)
        {
            // ray scene materials: the arrays the hit shading reads (the texture is in the material); an alpha masked part keeps its alpha test fields
            if (!e.mAlphaFlags)
            {
                alpha.mFlags = 0;
            }
            alpha.mFlags |= e.mTexcoordOffset ? 8u : 0u;
            alpha.mTexcoordOffset = e.mTexcoordOffset;
            alpha.mNormalOffset = e.mNormalOffset;
            alpha.mMaterial = e.mMaterial;
            c.mAlpha = &alpha;
        }
        buffer_info_of(*vb, c.mVi);
        buffer_info_of(*ib, c.mIi);
        Rt::noteSkinned(c);
    }
}

// the worker side of a record of alpha masked casters (shadowAlphaPullV.glsl / shadowAlphaPullF.glsl): the entries also name their textures
// <FS> a key=value line of the live switch file (rt-debug.txt, RK_VK_RT_DEBUG_FILE) for the worker thread's own use: the ray scene reads its switches only while it runs, and the cascade shadows
// (this record) are drawn only with ray shadows off. Read again every half second; worker thread only.
struct WorkerDebugKey
{
    const char* mKey;
    S32 mValue;
    std::chrono::steady_clock::time_point mRead;
};
static S32 worker_debug_key(WorkerDebugKey& k)
{
    const auto now = std::chrono::steady_clock::now();
    if (now - k.mRead < std::chrono::milliseconds(500))
    {
        return k.mValue;
    }
    k.mRead = now;
    const char* path = rk_debug_file().c_str();
    S32 value = k.mValue;
    bool found = false;
    if (FILE* f = *path ? fopen(path, "r") : nullptr)
    {
        char line[256];
        const size_t len = strlen(k.mKey);
        while (fgets(line, sizeof(line), f))
        {
            if (strncmp(line, k.mKey, len) == 0 && line[len] == '=')
            {
                value = (S32)atoi(line + len + 1);
                found = true;
            }
        }
        fclose(f);
    }
    k.mValue = found ? value : 1;       // (no line: the default, 1)
    return k.mValue;
}

// <FS> the indexed draw of a packet record (2026-10-29): the hardware reads the indices, so the vertex shader runs once for a vertex, not once for each corner of a triangle (the post-transform cache).
// One indirect draw for each run of entries that share an index buffer; the entry's number is the first instance (gl_InstanceIndex), its first index and count are the command's. Returns the entries drawn.
// D5 step 2 (RK_VK_PKTMERGE, default on, 0 = as before): an entry whose index buffer's arena offset is even carries that offset (in indices) in its first index, and a run is the entries of one arena BLOCK (an entry with no
// buffer or no indices inside it is a command of zero indices): the block is bound once at offset 0 and the run is one indirect draw, instead of one bind and draw for each index buffer.
static bool pkt_merge_on()
{
    static const bool on = []() { const char* e = getenv("RK_VK_PKTMERGE"); return !(e && e[0] == '0'); }();
    return on;
}

static U32 draw_packet_runs(Renderer& r, U32 entries, const U32* counts, const U32* first_index, Buf* const* index_buffers)
{
    static thread_local std::vector<VkDrawIndexedIndirectCommand> icmds;
    icmds.assign(entries, VkDrawIndexedIndirectCommand{ 0, 1, 0, 0, 0 });
    const bool merge = pkt_merge_on();
    auto block_of = [&](U32 i) -> VkBuffer
    {
        return (merge && index_buffers[i] && counts[i] && !(index_buffers[i]->mArena.mOffset & 1)) ? index_buffers[i]->mVk.mBuffer : VK_NULL_HANDLE;
    };
    for (U32 i = 0; i < entries; ++i)
    {
        icmds[i] = { counts[i], 1u, first_index[i] + (block_of(i) ? (U32)(index_buffers[i]->mArena.mOffset >> 1) : 0u), 0, i };
    }
    const auto& caps = Context::instance().getCaps();
    Renderer::ScratchAlloc idraw;
    if (caps.mMultiDrawIndirect && caps.mDrawIndirectFirstInstance)
    {
        idraw = r.allocVertexScratch(sizeof(VkDrawIndexedIndirectCommand) * (size_t)entries);
        if (idraw.mPtr)
        {
            memcpy(idraw.mPtr, icmds.data(), sizeof(VkDrawIndexedIndirectCommand) * (size_t)entries);
        }
    }
    U32 drawn = 0, draws = 0;
    for (U32 a = 0; a < entries; )
    {
        if (!index_buffers[a] || !counts[a])
        {
            ++a;
            continue;
        }
        U32 b = a + 1;
        const VkBuffer block = block_of(a);
        if (block)
        {
            // (an entry with no buffer or no indices is a command of zero indices: it does not end the run)
            while (b < entries && (!index_buffers[b] || !counts[b] || block_of(b) == block))
            {
                ++b;
            }
            r.setIndexBuffer(block, 0, VK_INDEX_TYPE_UINT16);
        }
        else
        {
            while (b < entries && index_buffers[b] == index_buffers[a])
            {
                ++b;
            }
            r.setIndexBuffer(index_buffers[a]->mVk.mBuffer, index_buffers[a]->mArena.mOffset, VK_INDEX_TYPE_UINT16);
        }
        if (r.drawPacketsIndexed(icmds.data() + a, b - a, idraw.mPtr ? idraw.mBuffer : VK_NULL_HANDLE, idraw.mPtr ? idraw.mOffset + (VkDeviceSize)a * sizeof(VkDrawIndexedIndirectCommand) : 0))
        {
            drawn += b - a;
            ++draws;
        }
        a = b;
    }
    {
        // (proof it ran, RK_VK_DIAG: entries drawn and the indirect draws made for them, over 3000 records)
        static U64 calls = 0, total_entries = 0, total_draws = 0;
        total_entries += drawn;
        total_draws += draws;
        if (rk_diag_on() && ++calls % 3000 == 0)
        {
            RK_DIAG("VkPkt") << "packet runs (D5 step 2, RK_VK_PKTMERGE " << (pkt_merge_on() ? 1 : 0) << "): " << (double)total_entries / 3000.0 << " entries drawn a record, " << (double)total_draws / 3000.0 << " indirect draws a record" << LL_ENDL;
            total_entries = total_draws = 0;
        }
    }
    return drawn;
}

// RK_VK_OPSTATS=1: where the worker's time of a kind 1 record goes: the entries (buffer and texture lookups, the table row), the state set-up (program, buffers current, bindless), the draws.
// Logged every 600 calls with the entry count.
static void alpha_split_note(int part, std::chrono::steady_clock::time_point since, U32 entries)
{
    static const bool census = getenv("RK_VK_OPSTATS") != nullptr;
    if (!census)
    {
        return;
    }
    static U64 ns[3] = {}, calls = 0, total_entries = 0;
    ns[part] += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - since).count();
    if (part == 2)
    {
        total_entries += entries;
        if (++calls % 600 == 0)
        {
            RK_DIAG("VkOps") << "kind 1 split over 600 calls (" << (double)total_entries / 600.0 << " entries a call): rows " << (double)ns[0] / 600.0 / 1000.0 << " us, state " << (double)ns[1] / 600.0 / 1000.0
                << " us, draws " << (double)ns[2] / 600.0 / 1000.0 << " us a call; rows per entry " << (double)ns[0] / std::max<double>(1.0, (double)total_entries) << " ns" << LL_ENDL;
            ns[0] = ns[1] = ns[2] = 0;
            total_entries = 0;
        }
    }
}

static void on_shadow_alpha_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    const auto split_t0 = std::chrono::steady_clock::now();
    struct AlphaGpu { U32 mPositions[2]; U32 mIndices[2]; U32 mTexcoords[2]; U32 mColors[2]; U32 mFirst, mCount, mModel, mFlags; U32 mSlots[2]; F32 mCutoff; U32 mPad; U32 mWeights[2]; U32 mPalette[2]; };
    static_assert(sizeof(AlphaGpu) == 80, "alpha packet entry");
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache, packet_used;
    static thread_local std::vector<U32> counts;
    static thread_local std::vector<Buf*> alpha_index_buffers;
    VertexInput& vi = vi_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used_cache.clear();
    packet_used.clear();

    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (h.mEntries == 0 || !program || !program->isValid() || program->packetUniforms().mTable == ~0u || !r.bindlessAvailable())
    {
        ++sStats.mNoProgram;
        return;
    }
    const RKVkBridge::ShadowAlphaEntry* entries = (const RKVkBridge::ShadowAlphaEntry*)blob;
    const F32* matrices = (const F32*)(blob + sizeof(RKVkBridge::ShadowAlphaEntry) * h.mEntries);
    Renderer::ScratchAlloc table = r.allocVertexScratch(sizeof(AlphaGpu) * (size_t)h.mEntries);
    Renderer::ScratchAlloc models = r.allocVertexScratch(64 * (size_t)std::max<U32>(h.mMatrices, 1));
    if (!table.mPtr || !models.mPtr || !table.mAddress || !models.mAddress)
    {
        return;
    }
    // C5 J3: the record's texture matrices (after the palettes): slot 0 is the texture animation clock, the matrices from 1
    Renderer::ScratchAlloc texmats;
    if (h.mTexmats)
    {
        texmats = r.allocVertexScratch(64 * ((size_t)h.mTexmats + 1));
        if (texmats.mPtr && texmats.mAddress)
        {
            F32* tm = (F32*)texmats.mPtr;
            memset(tm, 0, 64);
            tm[0] = tm[5] = tm[10] = tm[15] = 1.f;
            RKVkTexAnim::writeSlot0(tm);
            memcpy(tm + 16, matrices + 16 * (size_t)h.mMatrices, 64 * (size_t)h.mTexmats);
        }
        else
        {
            texmats = Renderer::ScratchAlloc();
        }
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    counts.assign(h.mEntries, 0);
    alpha_index_buffers.assign(h.mEntries, nullptr);
    AlphaGpu* out = (AlphaGpu*)table.mPtr;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const RKVkBridge::ShadowAlphaEntry& e = entries[i];
        AlphaGpu& g = out[i];
        memset(&g, 0, sizeof(g));
        Buf* vb = packet_buffer_used(e.mVertexBuffer, frame_now);
        Buf* ib = packet_buffer_used(e.mIndexBuffer, frame_now);
        if (!vb || !ib || !vb->mVk.valid() || !ib->mVk.valid() || !vb->mVk.mAddress || !ib->mVk.mAddress)
        {
            continue;       // not created (yet): the draw is skipped, as a draw from an empty buffer is
        }
        U32 vertex_limit = 0;       // (unused here: the 80 byte alpha record has no room for it, shadow_alpha.vert does not clamp)
        if (!shadow_pull_range("alpha tested", e.mVertexBuffer, e.mIndexBuffer, *vb, *ib, e.mFirstIndex, e.mIndexCount, vertex_limit))
        {
            continue;
        }
        if (Rt::active() && !(e.mFlags & RKVkBridge::ALPHA_RIGGED) && !h.mDrawOnly)       // (mDrawOnly: step 3d, the viewer names these casters to the ray scene itself, with their materials)
        {
            Rt::AlphaInfo alpha;
            alpha.mFlags = e.mFlags & 31u;      // fullbright, tree, one texture, texcoords, colours: the bits mean the same in the ray query shader
            alpha.mTexcoordOffset = e.mTexcoordOffset;
            alpha.mColorOffset = e.mColorOffset;
            memcpy(alpha.mTextures, e.mTextures, sizeof(alpha.mTextures));
            alpha.mCutoff = e.mCutoff;
            alpha.mNormalOffset = e.mNormalOffset;
            alpha.mMaterial = e.mMaterial;
            note_rt_caster(h.mPass, e.mVertexBuffer, e.mIndexBuffer, *vb, *ib, e.mFirstIndex, e.mIndexCount, e.mMatrixId, 1, e.mMatrix ? matrices + 16 * (size_t)e.mMatrix : nullptr, &alpha);
        }
        const U64 pa = (U64)vb->mVk.mAddress, ia = (U64)ib->mVk.mAddress;
        g.mPositions[0] = (U32)pa;
        g.mPositions[1] = (U32)(pa >> 32);
        g.mIndices[0] = (U32)ia;
        g.mIndices[1] = (U32)(ia >> 32);
        U32 flags = e.mFlags;
        if (flags & RKVkBridge::ALPHA_HAS_TEXCOORD)
        {
            const U64 a = pa + e.mTexcoordOffset;
            g.mTexcoords[0] = (U32)a;
            g.mTexcoords[1] = (U32)(a >> 32);
        }
        if (flags & RKVkBridge::ALPHA_HAS_COLOR)
        {
            const U64 a = pa + e.mColorOffset;
            g.mColors[0] = (U32)a;
            g.mColors[1] = (U32)(a >> 32);
        }
        g.mFirst = e.mFirstIndex;
        g.mCount = e.mIndexCount;
        g.mModel = e.mMatrix;
        g.mFlags = flags;
        {
            // C5 J3: the draw's texture matrix (0 = none); a second one (the glTF transform after a texture animation) in the high half
            const U32 tm_a = (texmats.mAddress && e.mTexMatrix <= h.mTexmats) ? e.mTexMatrix : 0u;
            const U32 tm_b = (texmats.mAddress && e.mTexMatrix2 <= h.mTexmats) ? e.mTexMatrix2 : 0u;
            g.mPad = tm_a | (tm_b << 16);
        }
        if (flags & RKVkBridge::ALPHA_RIGGED)
        {
            const U64 wa = pa + e.mWeightOffset, pal = palette_address(e.mPaletteOffset);        // (the rigged entries name their palettes by id: the frame's shared list)
            if (!pal)
            {
                continue;       // (a palette the frame's table does not hold: not drawn)
            }
            g.mWeights[0] = (U32)wa;
            g.mWeights[1] = (U32)(wa >> 32);
            g.mPalette[0] = (U32)pal;
            g.mPalette[1] = (U32)(pal >> 32);
            if (Rt::active())
            {
                note_rt_skinned_alpha(h.mPass, e, *vb, *ib, pal, e.mMatrix ? matrices + 16 * (size_t)e.mMatrix : nullptr);
            }
            g.mCount = e.mJoints;       // the shader's joint count (the draw's index count is in the indirect command)
        }
        U32 slot[4] = {};
        for (U32 t = 0; t < 4; ++t)
        {
            if (e.mTextures[t])
            {
                slot[t] = packet_texture_slot(r, e.mTextures[t]);
            }
        }
        g.mSlots[0] = slot[0] | (slot[1] << 16);
        g.mSlots[1] = slot[2] | (slot[3] << 16);
        g.mCutoff = e.mCutoff;
        counts[i] = e.mIndexCount;
        alpha_index_buffers[i] = ib;
        if (packet_used.size() < 2 || packet_used[packet_used.size() - 2] != e.mVertexBuffer || packet_used.back() != e.mIndexBuffer)
        {
            packet_used.push_back(e.mVertexBuffer);
            packet_used.push_back(e.mIndexBuffer);
        }
    }
    memcpy(models.mPtr, matrices, 64 * (size_t)h.mMatrices);
    alpha_split_note(0, split_t0, 0);
    const auto split_t1 = std::chrono::steady_clock::now();

    const U64 table_address = (U64)table.mAddress, models_address = (U64)models.mAddress;
    const S32 table_words[2] = { (S32)(U32)table_address, (S32)(U32)(table_address >> 32) };
    const S32 models_words[2] = { (S32)(U32)models_address, (S32)(U32)(models_address >> 32) };
    {
        const Program::PacketUniforms& pu = program->packetUniforms();       // (the indices are found once for the program: no lookup by name for each record)
        if (pu.mTable != ~0u)
        {
            program->setFloatsAt(pu.mTable, reinterpret_cast<const F32*>(table_words), 2, 1);
        }
        if (pu.mModels != ~0u)
        {
            program->setFloatsAt(pu.mModels, reinterpret_cast<const F32*>(models_words), 2, 1);
        }
    }
    if (texmats.mAddress && program->packetUniforms().mTexmats != ~0u)
    {
        const U64 texmats_address = (U64)texmats.mAddress;
        const S32 texmats_words[2] = { (S32)(U32)texmats_address, (S32)(U32)(texmats_address >> 32) };
        program->setFloatsAt(program->packetUniforms().mTexmats, reinterpret_cast<const F32*>(texmats_words), 2, 1);
    }
    program->setMatrices("rk_view_proj", h.mViewProj, 4, 4, 1);
    program->setFloats("rk_target_width", &h.mTargetWidth, 1);
    // rt-debug.txt pktidx=1 (the default): the entries are drawn indexed (see draw_packet_runs)
    static WorkerDebugKey packet_idx_key = { "pktidx", 1, {} };
    const bool indexed_draw = worker_debug_key(packet_idx_key) != 0;
    if (program->hasUniform("shadow_alpha_indexed"))
    {
        const S32 flag = indexed_draw ? 1 : 0;
        program->setInts("shadow_alpha_indexed", &flag, 1);
    }

    if (!prepare_draw(vi, used_cache))
    {
        return;
    }
    ensure_buffers_current(packet_used, 0);
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLES));
    r.bindlessFlush();
    alpha_split_note(1, split_t1, 0);
    const auto split_t2 = std::chrono::steady_clock::now();


    Renderer::ScratchAlloc commands;
    const auto& caps = Context::instance().getCaps();
    if (indexed_draw)
    {
        static thread_local std::vector<U32> first_index;
        first_index.resize(h.mEntries);
        for (U32 i = 0; i < h.mEntries; ++i)
        {
            first_index[i] = entries[i].mFirstIndex;
        }
        const U32 drawn = draw_packet_runs(r, h.mEntries, counts.data(), first_index.data(), alpha_index_buffers.data());
        alpha_split_note(2, split_t2, h.mEntries);
        if (drawn)
        {
            if (sStatsEnabled)
            {
                sStats.mDone += drawn;
            }
        }
        else
        {
            ++sStats.mRendererRefused;
        }
        sDraws += h.mEntries;
        sDrawsTotal += h.mEntries;
        return;
    }
    if (caps.mMultiDrawIndirect && caps.mDrawIndirectFirstInstance)
    {
        commands = r.allocVertexScratch(sizeof(VkDrawIndirectCommand) * (size_t)h.mEntries);
        if (commands.mPtr)
        {
            VkDrawIndirectCommand* c = (VkDrawIndirectCommand*)commands.mPtr;
            for (U32 i = 0; i < h.mEntries; ++i)
            {
                c[i] = { counts[i], 1u, 0u, i };
            }
        }
    }
    if (r.drawPackets(counts.data(), h.mEntries, commands.mPtr ? commands.mBuffer : VK_NULL_HANDLE, commands.mOffset))
    {
        if (sStatsEnabled)
        {
            sStats.mDone += h.mEntries;
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    sDraws += h.mEntries;
    sDrawsTotal += h.mEntries;
}

static bool geo_indexed_on();
static Program* r_program_of_record()
{
    return Renderer::instance().getProgram();
}
// the programs of terrain.vert, tree.vert and pbrterrain.vert
static bool geo_indexed_land_program(const std::string& name)
{
    return name.compare(0, 21, "Deferred Terrain Pull") == 0 || name.compare(0, 18, "Deferred Tree Pull") == 0
        || (name.compare(0, 27, "Deferred PBR Terrain Shader") == 0 && name.size() > 4 && name.compare(name.size() - 4, 4, "pull") == 0);
}

// the worker side of a record of deferred geometry draws (diffusePullV.glsl): the draw's matrices are in the record, its textures get slots in the bindless table
static void on_geometry_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob, bool rigged)       // (kind 32 only: the transient alpha draws; a rigged record is drawn indexed)
{
    // <FS> RK_VK_GEO_INDEXED: the terrain and tree draws let the hardware read the indices too (the vertex offset of 2^30 tells their shaders)
    const Program* land = r_program_of_record();
    const bool indexed = rigged || (geo_indexed_on() && land && geo_indexed_land_program(land->getName()));
    struct GeoGpu
    {
        U32 mPositions[2]; U32 mNormals[2]; U32 mTexcoords[2]; U32 mColors[2]; U32 mIndices[2]; U32 mTangents[2]; U32 mTexcoords1[2]; U32 mTexcoords2[2];
        U32 mFirst, mModel, mFlags, mMapSlots;
        U32 mSlots[2];
        U32 mPad[2];
        F32 mSpecular[4];
        F32 mEnvIntensity, mCutoff, mBrightness, mPad2;
    };
    static_assert(sizeof(GeoGpu) == 128, "geometry packet entry");
    // S3 G0 (RK_VK_SCENE_TIMES=1): what this record costs the worker: the table build (entries, buffer and texture lookups), and the rest (matrices, state, draw)
    static const bool timed = getenv("RK_VK_SCENE_TIMES") != nullptr;
    static U64 ns_table_a[2] = {}, ns_rest_a[2] = {}, records_a[2] = {}, entries_total_a[2] = {};       // [0] static, [1] rigged (S4 A1, kind 25)
    const auto t_begin = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
    std::chrono::steady_clock::time_point t_table_end = t_begin;
    struct Account
    {
        bool mOn; std::chrono::steady_clock::time_point mBegin, &mTableEnd; U32 mEntries; bool mRigged;
        ~Account()
        {
            if (!mOn) return;
            const auto now = std::chrono::steady_clock::now();
            const int k = mRigged ? 1 : 0;
            U64& ns_table = ns_table_a[k]; U64& ns_rest = ns_rest_a[k]; U64& records = records_a[k]; U64& entries_total = entries_total_a[k];
            ns_table += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(mTableEnd - mBegin).count();
            ns_rest += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(now - mTableEnd).count();
            entries_total += mEntries;
            if (++records % 3000 == 0)
            {
                RK_DIAG("VkScene") << (mRigged ? "rigged " : "") << "geometry packets, worker time per record: table build " << (double)ns_table / 1000.0 / records << " us, matrices + state + draw " << (double)ns_rest / 1000.0 / records
                    << " us, " << (double)entries_total / records << " entries a record (" << records << " records)" << LL_ENDL;
            }
        }
    } account = { timed, t_begin, t_table_end, h.mEntries, rigged };
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache, packet_used;
    static thread_local std::vector<U32> counts;
    VertexInput& vi = vi_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used_cache.clear();
    packet_used.clear();

    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (h.mEntries == 0 || !program || !program->isValid() || program->packetUniforms().mTable == ~0u || !r.bindlessAvailable())
    {
        ++sStats.mNoProgram;
        static std::set<std::string> told;
        const std::string why = program ? program->getName() + (!program->isValid() ? ": program not valid" : program->packetUniforms().mTable == ~0u ? ": no packet table" : ": bindless not available") : std::string("no program");
        if (h.mEntries && told.insert(why).second)
        {
            LL_WARNS("VkScene") << "a geometry packet record is not drawn (" << why << ")" << LL_ENDL;
        }
        return;
    }
    const RKVkBridge::GeoEntry* entries = (const RKVkBridge::GeoEntry*)blob;
    const F32* matrices = (const F32*)(blob + sizeof(RKVkBridge::GeoEntry) * h.mEntries);
    // S4 A1: a rigged entry is the 128 bytes of GeoGpu and 32 more (weights, palette id, joints), the palettes are in the frame's shared list
    const size_t stride = 160;       // (S4 B: every record entry has the rigged tail, the pull shaders read one layout)
    Renderer::ScratchAlloc table = r.allocVertexScratch(stride * (size_t)h.mEntries);
    Renderer::ScratchAlloc models = r.allocVertexScratch(176 * (size_t)std::max<U32>(h.mMatrices, 1));
    if (!table.mPtr || !models.mPtr || !table.mAddress || !models.mAddress)
    {
        return;
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    counts.assign(h.mEntries, 0);
    static thread_local std::vector<Buf*> index_buffers;
    index_buffers.assign(h.mEntries, nullptr);
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const RKVkBridge::GeoEntry& e = entries[i];
        U8* raw = (U8*)table.mPtr + stride * i;
        memset(raw, 0, stride);
        GeoGpu& g = *(GeoGpu*)raw;
        const bool no_index = (e.mFlags & RKVkBridge::GEO_NO_INDEX) != 0;       // S6.6: a drawArrays: no index buffer
        Buf* vb = packet_buffer_used(e.mVertexBuffer, frame_now);
        Buf* ib = no_index ? nullptr : packet_buffer_used(e.mIndexBuffer, frame_now);
        if (!vb || !vb->mVk.valid() || !vb->mVk.mAddress || (!no_index && (!ib || !ib->mVk.valid() || !ib->mVk.mAddress)))
        {
            // (said once per program and reason: a draw that goes missing is not a silent one)
            static std::set<std::string> told;
            const std::string why = program->getName() + (!vb ? ": vertex buffer unknown" : !vb->mVk.valid() ? ": vertex buffer not created" : !vb->mVk.mAddress ? ": vertex buffer without an address"
                : (!no_index && !ib) ? ": index buffer unknown" : (!no_index && !ib->mVk.valid()) ? ": index buffer not created" : ": index buffer without an address");
            if (told.insert(why).second)
            {
                LL_WARNS("VkScene") << "a geometry packet entry is skipped (" << why << ")" << LL_ENDL;
            }
            continue;       // not created (yet): the draw is skipped, as a draw from an empty buffer is
        }
        // <FS> 2026-12-09: the entry has to fit its buffers, as the shadow records (shadow_pull_range, 2026-12-02) and the scene table (geo_item_ok) check. This path looked only that the buffers exist, so an index
        // range left over from before the index buffer was rewritten smaller read indices, and through them vertices, from memory past the buffers (the failure geo_item_ok's comment describes: giant triangles over
        // an alpha pass, a hang past the driver's 2 s limit). Such an entry is not drawn (count 0, as for a missing buffer) and said, the first ones.
        if (!no_index && e.mIndexCount != 0 && ((U64)e.mFirstIndex + (U64)e.mIndexCount) * 2ull > (U64)ib->mVk.mSize)
        {
            static U64 sPacketBadRange = 0;
            if (++sPacketBadRange <= 30 || sPacketBadRange % 1000 == 0)
            {
                LL_WARNS("VkScene") << "a geometry packet entry is not drawn: its index range is past the end of its index buffer: first index " << e.mFirstIndex << " count " << e.mIndexCount << " ("
                                    << ((U64)e.mFirstIndex + (U64)e.mIndexCount) * 2ull << " bytes of indices) in a buffer of " << (U64)ib->mVk.mSize << " bytes, index buffer name " << e.mIndexBuffer
                                    << ", vertex buffer name " << e.mVertexBuffer << ", program " << program->getName() << " (" << sPacketBadRange << " so far)" << LL_ENDL;
            }
            continue;
        }
        const U64 pa = (U64)vb->mVk.mAddress, ia = no_index ? 0 : (U64)ib->mVk.mAddress;
        const U64 na = pa + e.mNormalOffset, ta = pa + e.mTexcoordOffset, ca = pa + e.mColorOffset;
        const U64 tga = pa + e.mTangentOffset, t1a = pa + e.mTexcoord1Offset, t2a = pa + e.mTexcoord2Offset;
        g.mPositions[0] = (U32)pa;
        g.mPositions[1] = (U32)(pa >> 32);
        g.mNormals[0] = (U32)na;
        g.mNormals[1] = (U32)(na >> 32);
        g.mTexcoords[0] = (U32)ta;
        g.mTexcoords[1] = (U32)(ta >> 32);
        g.mColors[0] = (U32)ca;
        g.mColors[1] = (U32)(ca >> 32);
        g.mIndices[0] = (U32)ia;
        g.mIndices[1] = (U32)(ia >> 32);
        g.mTangents[0] = (U32)tga;
        g.mTangents[1] = (U32)(tga >> 32);
        g.mTexcoords1[0] = (U32)t1a;
        g.mTexcoords1[1] = (U32)(t1a >> 32);
        g.mTexcoords2[0] = (U32)t2a;
        g.mTexcoords2[1] = (U32)(t2a >> 32);
        g.mFirst = e.mFirstIndex;
        g.mModel = e.mMatrix;
        g.mFlags = e.mFlags;
        g.mPad[0] = e.mPad3;                                    // S5f F3: the texture matrix (0 = none)
        g.mPad[1] = e.mPbrRow;                                  // ... the PBR row
        {
            // <FS> the vertex limit of the row (skinPad1, byte 152 of the 160 byte row: rows.glsl row_clamp_index), which this path never set (0 = no limit): the number of vertices the position array holds, from
            // the entry's array offsets as the scene table does (geo_write_items), and never past what the vertex buffer's range holds. Particle rows count particles: no limit, as there.
            U32 vertex_limit = 0;
            if (!(e.mFlags & RKVkBridge::GEO_PARTICLE_ROWS))
            {
                U32 first_array = 0;
                const U32 offsets[8] = { e.mNormalOffset, e.mTexcoordOffset, e.mColorOffset, e.mTangentOffset, e.mTexcoord1Offset, e.mTexcoord2Offset, (e.mFlags & RKVkBridge::GEO_RIGGED) ? e.mWeightOffset : 0u, e.mEmissiveOffset };
                for (U32 off : offsets)
                {
                    if (off >= 16u && (first_array == 0 || off < first_array))
                    {
                        first_array = off;
                    }
                }
                vertex_limit = first_array / 16u;
                const U64 held = (U64)vb->mVk.mSize / 16ull;
                if (held != 0 && (vertex_limit == 0 || held < vertex_limit))
                {
                    vertex_limit = (U32)std::min<U64>(held, 0xFFFFFFFFull);
                }
            }
            static const bool clamp_on = getenv("RK_VK_VERTEX_CLAMP") == nullptr || atoi(getenv("RK_VK_VERTEX_CLAMP")) != 0;       // 0: no limit, as for the scene table
            ((U32*)(raw + 128))[6] = clamp_on ? vertex_limit : 0u;       // (weights 0-1, palette 2-3, joints 4, skinPad0 5, skinPad1 6)
        }
        memcpy(&g.mPad2, &e.mEmissiveOffset, sizeof(U32));       // ... the emissive array (the glow draw; S6 X2: the glow pass's own draws too)
        if (!rigged && e.mWeightOffset)
        {
            U32* x = (U32*)(raw + 128);         // S6.6d: a body mesh: the weights are read by address, its palette is a uniform of the program
            const U64 wa = pa + e.mWeightOffset;
            x[0] = (U32)wa;
            x[1] = (U32)(wa >> 32);
        }
        if (rigged)
        {
            U32* x = (U32*)(raw + 128);
            const U64 wa = pa + e.mWeightOffset, pal = palette_address(e.mPaletteOffset);
            if (!pal)
            {
                continue;       // (a palette the frame's list does not hold: not drawn; counts[i] stays 0)
            }
            x[0] = (U32)wa;
            x[1] = (U32)(wa >> 32);
            x[2] = (U32)pal;
            x[3] = (U32)(pal >> 32);
            x[4] = e.mJoints;
        }
        if (probe_on())
        {
            // positions are the vec4 array at the start of the vertex buffer, the normals (or the next array) follow it
            const U32 next = e.mNormalOffset ? e.mNormalOffset : e.mTexcoordOffset;
            const U32 verts = next ? next / 16 : (U32)(vb->mVk.mSize / 16);
            if (ib)
            {
                probe_note(e.mVertexBuffer, e.mIndexBuffer, *vb, *ib, e.mFirstIndex, e.mIndexCount, verts ? verts - 1 : 0);
            }
        }
        U32 slot[4] = {};
        for (U32 t = 0; t < 4; ++t)
        {
            if (e.mTextures[t])
            {
                slot[t] = packet_texture_slot(r, e.mTextures[t]);
            }
        }
        g.mSlots[0] = slot[0] | (slot[1] << 16);
        g.mSlots[1] = slot[2] | (slot[3] << 16);
        const U32 normal_slot = e.mNormalMap ? packet_texture_slot(r, e.mNormalMap) : 0;
        const U32 specular_slot = e.mSpecularMap ? packet_texture_slot(r, e.mSpecularMap) : 0;
        g.mMapSlots = normal_slot | (specular_slot << 16);
        memcpy(g.mSpecular, e.mSpecular, sizeof(g.mSpecular));
        g.mEnvIntensity = e.mEnvIntensity;
        g.mCutoff = e.mCutoff;
        g.mBrightness = e.mBrightness;
        counts[i] = e.mIndexCount;
        index_buffers[i] = ib;
        if (packet_used.size() < 2 || packet_used[packet_used.size() - 2] != e.mVertexBuffer || packet_used.back() != e.mIndexBuffer)
        {
            packet_used.push_back(e.mVertexBuffer);
            packet_used.push_back(e.mIndexBuffer);
        }
    }
    if (timed)
    {
        t_table_end = std::chrono::steady_clock::now();
    }
    memcpy(models.mPtr, matrices, 176 * (size_t)h.mMatrices);

    const U64 table_address = (U64)table.mAddress, models_address = (U64)models.mAddress;
    const S32 table_words[2] = { (S32)(U32)table_address, (S32)(U32)(table_address >> 32) };
    const S32 models_words[2] = { (S32)(U32)models_address, (S32)(U32)(models_address >> 32) };
    {
        const Program::PacketUniforms& pu = program->packetUniforms();       // (the indices are found once for the program: no lookup by name for each record)
        if (pu.mTable != ~0u)
        {
            program->setFloatsAt(pu.mTable, reinterpret_cast<const F32*>(table_words), 2, 1);
        }
        if (pu.mModels != ~0u)
        {
            program->setFloatsAt(pu.mModels, reinterpret_cast<const F32*>(models_words), 2, 1);
        }
    }
    {
        // S5f F3: the record's texture matrices (number 0 = identity) and PBR rows, in scratch memory of their own
        const U32 texmat_count = h.mFragment, pbr_count = h.mPaletteFloats;
        const F32* texmat_src = matrices + 44 * (size_t)h.mMatrices;
        const F32* pbr_src = texmat_src + 16 * (size_t)texmat_count;
        Renderer::ScratchAlloc texmats = r.allocVertexScratch(64 * ((size_t)texmat_count + 1));
        Renderer::ScratchAlloc pbr_rows = r.allocVertexScratch(160 * (size_t)std::max<U32>(pbr_count, 1));
        if (!texmats.mPtr || !texmats.mAddress || !pbr_rows.mPtr || !pbr_rows.mAddress)
        {
            return;
        }
        F32* tm = (F32*)texmats.mPtr;
        RKVkTexAnim::writeSlot0(tm);
        memcpy(tm + 16, texmat_src, 64 * (size_t)texmat_count);
        memset(pbr_rows.mPtr, 0, 160 * (size_t)std::max<U32>(pbr_count, 1));
        memcpy(pbr_rows.mPtr, pbr_src, 160 * (size_t)pbr_count);
        const U64 texmats_address = (U64)texmats.mAddress, pbr_address = (U64)pbr_rows.mAddress;
        const S32 texmats_words[2] = { (S32)(U32)texmats_address, (S32)(U32)(texmats_address >> 32) };
        const S32 pbr_words[2] = { (S32)(U32)pbr_address, (S32)(U32)(pbr_address >> 32) };
        const Program::PacketUniforms& pu2 = program->packetUniforms();
        if (pu2.mTexmats != ~0u)
        {
            program->setFloatsAt(pu2.mTexmats, reinterpret_cast<const F32*>(texmats_words), 2, 1);
        }
        if (pu2.mPbr != ~0u)
        {
            program->setFloatsAt(pu2.mPbr, reinterpret_cast<const F32*>(pbr_words), 2, 1);
        }
    }

    if (!prepare_draw(vi, used_cache))
    {
        static std::set<std::string> told;
        if (told.insert(program->getName()).second)
        {
            LL_WARNS("VkScene") << "a geometry packet record is not drawn (" << program->getName() << ": the draw could not be prepared)" << LL_ENDL;
        }
        return;
    }
    ensure_buffers_current(packet_used, 0);
    r.setVertexInput(vi);
    r.setTopology(topology(h.mEntries && (entries[0].mFlags & RKVkBridge::GEO_STRIP) ? RKVkFormat::TOP_TRIANGLE_STRIP : RKVkFormat::TOP_TRIANGLES));      // (S6.6: a strip is a record of one entry)
    r.bindlessFlush();

    if (indexed)
    {
        // S4 A1: the hardware reads the indices (the vertex shader gets the index as its vertex number: post-transform cache reuse); one indirect draw per run of entries that share an index buffer
        static thread_local std::vector<VkDrawIndexedIndirectCommand> icmds;
        icmds.assign(h.mEntries, VkDrawIndexedIndirectCommand{ 0, 1, 0, 0, 0 });
        for (U32 i = 0; i < h.mEntries; ++i)
        {
            icmds[i] = { counts[i], 1u, entries[i].mFirstIndex, rigged ? 0 : (1 << 30), i };
        }
        const auto& icaps = Context::instance().getCaps();
        Renderer::ScratchAlloc idraw;
        if (icaps.mMultiDrawIndirect && icaps.mDrawIndirectFirstInstance)
        {
            idraw = r.allocVertexScratch(sizeof(VkDrawIndexedIndirectCommand) * (size_t)h.mEntries);
            if (idraw.mPtr)
            {
                memcpy(idraw.mPtr, icmds.data(), sizeof(VkDrawIndexedIndirectCommand) * (size_t)h.mEntries);
            }
        }
        U32 drawn = 0, runs = 0;
        for (U32 a = 0; a < h.mEntries; )
        {
            if (!index_buffers[a] || !counts[a])
            {
                ++a;
                continue;
            }
            U32 b = a + 1;
            while (b < h.mEntries && index_buffers[b] == index_buffers[a])
            {
                ++b;        // (an entry with nothing to draw has a zero count: the draw is empty)
            }
            r.setIndexBuffer(index_buffers[a]->mVk.mBuffer, index_buffers[a]->mArena.mOffset, VK_INDEX_TYPE_UINT16);
            if (r.drawPacketsIndexed(icmds.data() + a, b - a, idraw.mPtr ? idraw.mBuffer : VK_NULL_HANDLE, idraw.mPtr ? idraw.mOffset + (VkDeviceSize)a * sizeof(VkDrawIndexedIndirectCommand) : 0))
            {
                drawn += b - a;
                ++runs;
            }
            a = b;
        }
        if (drawn)
        {
            if (sStatsEnabled)
            {
                sStats.mDone += drawn;
            }
        }
        else
        {
            ++sStats.mRendererRefused;
        }
        sDraws += runs;
        sDrawsTotal += runs;
        if (!rigged)
        {
            static U64 s_land = 0;
            if (rk_diag_on() && (++s_land % 600) == 1)
            {
                RK_DIAG("VkScene") << "indexed terrain and tree draws: " << s_land << " records so far, the last with " << h.mEntries << " draws (" << program->getName() << ")" << LL_ENDL;
            }
        }
        return;
    }

    Renderer::ScratchAlloc commands;
    const auto& caps = Context::instance().getCaps();
    if (caps.mMultiDrawIndirect && caps.mDrawIndirectFirstInstance)
    {
        commands = r.allocVertexScratch(sizeof(VkDrawIndirectCommand) * (size_t)h.mEntries);
        if (commands.mPtr)
        {
            VkDrawIndirectCommand* c = (VkDrawIndirectCommand*)commands.mPtr;
            for (U32 i = 0; i < h.mEntries; ++i)
            {
                c[i] = { counts[i], 1u, 0u, i };
            }
        }
    }
    if (r.drawPackets(counts.data(), h.mEntries, commands.mPtr ? commands.mBuffer : VK_NULL_HANDLE, commands.mOffset))
    {
        if (sStatsEnabled)
        {
            sStats.mDone += h.mEntries;
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    sDraws += h.mEntries;
    sDrawsTotal += h.mEntries;
}

// the worker side of a record of rigged untextured casters (shadowSkinPullV.glsl)
static void on_shadow_skin_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    struct SkinGpu { U32 mPositions[2]; U32 mIndices[2]; U32 mWeights[2]; U32 mPalette[2]; U32 mFirst, mJoints, mModel, mPad; };
    static_assert(sizeof(SkinGpu) == 48, "skin packet entry");
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache, packet_used;
    static thread_local std::vector<U32> counts;
    static thread_local std::vector<Buf*> shadow_index_buffers;
    VertexInput& vi = vi_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used_cache.clear();
    packet_used.clear();

    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (h.mEntries == 0 || !program || !program->isValid() || program->packetUniforms().mTable == ~0u)
    {
        ++sStats.mNoProgram;
        return;
    }
    const RKVkBridge::ShadowSkinEntry* entries = (const RKVkBridge::ShadowSkinEntry*)blob;
    const F32* matrices = (const F32*)(blob + sizeof(RKVkBridge::ShadowSkinEntry) * h.mEntries);
    static thread_local std::vector<RKVkBridge::ShadowSkinEntry> expanded;
    if (h.mEntryBytes == sizeof(RKVkBridge::ShadowSkinSlim))
    {
        // J1 K3b: the slim entries of a record no ray scene reads: expanded here, the rest of the handler is as it was
        const RKVkBridge::ShadowSkinSlim* slim = (const RKVkBridge::ShadowSkinSlim*)blob;
        expanded.assign(h.mEntries, RKVkBridge::ShadowSkinEntry{});
        for (U32 k = 0; k < h.mEntries; ++k)
        {
            RKVkBridge::ShadowSkinEntry& x = expanded[k];
            x.mVertexBuffer = slim[k].mVertexBuffer;
            x.mIndexBuffer = slim[k].mIndexBuffer;
            x.mFirstIndex = slim[k].mFirstIndex;
            x.mIndexCount = slim[k].mIndexCount;
            x.mMatrix = slim[k].mMatrix;
            x.mWeightOffset = slim[k].mWeightOffset;
            x.mPaletteOffset = slim[k].mPaletteOffset;
            x.mJoints = slim[k].mJoints;
        }
        entries = expanded.data();
        matrices = (const F32*)(blob + sizeof(RKVkBridge::ShadowSkinSlim) * h.mEntries);
    }
    Renderer::ScratchAlloc table = r.allocVertexScratch(sizeof(SkinGpu) * (size_t)h.mEntries);
    Renderer::ScratchAlloc models = r.allocVertexScratch(64 * (size_t)std::max<U32>(h.mMatrices, 1));
    if (!table.mPtr || !models.mPtr || !table.mAddress || !models.mAddress)
    {
        return;
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    counts.assign(h.mEntries, 0);
    shadow_index_buffers.assign(h.mEntries, nullptr);
    SkinGpu* out = (SkinGpu*)table.mPtr;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const RKVkBridge::ShadowSkinEntry& e = entries[i];
        SkinGpu& g = out[i];
        memset(&g, 0, sizeof(g));
        Buf* vb = packet_buffer_used(e.mVertexBuffer, frame_now);
        Buf* ib = packet_buffer_used(e.mIndexBuffer, frame_now);
        if (!vb || !ib || !vb->mVk.valid() || !ib->mVk.valid() || !vb->mVk.mAddress || !ib->mVk.mAddress)
        {
            continue;       // not created (yet): the draw is skipped, as a draw from an empty buffer is
        }
        const U64 pa = (U64)vb->mVk.mAddress, ia = (U64)ib->mVk.mAddress;
        const U64 wa = pa + e.mWeightOffset, pal = palette_address(e.mPaletteOffset);        // (the palettes are in the frame's shared list)
        if (!pal)
        {
            continue;       // (a palette the list does not hold: not drawn)
        }
        U32 vertex_limit = 0;
        if (!shadow_pull_range("rigged", e.mVertexBuffer, e.mIndexBuffer, *vb, *ib, e.mFirstIndex, e.mIndexCount, vertex_limit))
        {
            continue;       // (the entry's indices do not lie in its index buffer: not drawn, and not named to the ray scene either)
        }
        // the weights are read by the same index, 16 bytes a vertex like the positions, further into the buffer: the limit is what both can supply
        const U64 behind_weights = (U64)vb->mVk.mSize > (U64)e.mWeightOffset ? ((U64)vb->mVk.mSize - (U64)e.mWeightOffset) / 16 : 0;
        vertex_limit = (U32)std::min<U64>(vertex_limit, behind_weights);
        if (vertex_limit == 0)
        {
            continue;
        }
        g.mPositions[0] = (U32)pa;
        g.mPositions[1] = (U32)(pa >> 32);
        g.mIndices[0] = (U32)ia;
        g.mIndices[1] = (U32)(ia >> 32);
        g.mWeights[0] = (U32)wa;
        g.mWeights[1] = (U32)(wa >> 32);
        g.mPalette[0] = (U32)pal;
        g.mPalette[1] = (U32)(pal >> 32);
        g.mFirst = e.mFirstIndex;
        g.mJoints = e.mJoints;
        g.mModel = e.mMatrix;
        g.mPad = vertex_limit;      // shadow.vert clamps an index to it
        if (Rt::active())
        {
            note_rt_skinned(h.mPass, e, *vb, *ib, pal, e.mMatrix ? matrices + 16 * (size_t)e.mMatrix : nullptr);
        }
        counts[i] = e.mIndexCount;
        shadow_index_buffers[i] = ib;
        if (packet_used.size() < 2 || packet_used[packet_used.size() - 2] != e.mVertexBuffer || packet_used.back() != e.mIndexBuffer)
        {
            packet_used.push_back(e.mVertexBuffer);
            packet_used.push_back(e.mIndexBuffer);
        }
    }
    memcpy(models.mPtr, matrices, 64 * (size_t)h.mMatrices);

    const U64 table_address = (U64)table.mAddress, models_address = (U64)models.mAddress;
    const S32 table_words[2] = { (S32)(U32)table_address, (S32)(U32)(table_address >> 32) };
    const S32 models_words[2] = { (S32)(U32)models_address, (S32)(U32)(models_address >> 32) };
    {
        const Program::PacketUniforms& pu = program->packetUniforms();       // (the indices are found once for the program: no lookup by name for each record)
        if (pu.mTable != ~0u)
        {
            program->setFloatsAt(pu.mTable, reinterpret_cast<const F32*>(table_words), 2, 1);
        }
        if (pu.mModels != ~0u)
        {
            program->setFloatsAt(pu.mModels, reinterpret_cast<const F32*>(models_words), 2, 1);
        }
    }
    program->setMatrices("rk_view_proj", h.mViewProj, 4, 4, 1);
    // rt-debug.txt shadowidx=1 (the default): the entries are drawn indexed, a run for each index buffer (the hardware reads the indices: the vertex shader runs once for a vertex, not once for each corner of a triangle)
    static WorkerDebugKey shadow_idx_key = { "shadowidx", 1, {} };
    const bool indexed_draw = worker_debug_key(shadow_idx_key) != 0;
    if (program->hasUniform("shadow_indexed"))
    {
        const S32 flag = indexed_draw ? 1 : 0;
        program->setInts("shadow_indexed", &flag, 1);
    }

    if (!prepare_draw(vi, used_cache))
    {
        return;
    }
    ensure_buffers_current(packet_used, 0);
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLES));

    Renderer::ScratchAlloc commands;
    const auto& caps = Context::instance().getCaps();
    if (indexed_draw)
    {
        static thread_local std::vector<U32> first_index;
        first_index.resize(h.mEntries);
        for (U32 i = 0; i < h.mEntries; ++i)
        {
            first_index[i] = entries[i].mFirstIndex;
        }
        const U32 drawn = draw_packet_runs(r, h.mEntries, counts.data(), first_index.data(), shadow_index_buffers.data());
        if (drawn)
        {
            if (sStatsEnabled)
            {
                sStats.mDone += drawn;
            }
        }
        else
        {
            ++sStats.mRendererRefused;
        }
        sDraws += h.mEntries;
        sDrawsTotal += h.mEntries;
        return;
    }
    if (caps.mMultiDrawIndirect && caps.mDrawIndirectFirstInstance)
    {
        commands = r.allocVertexScratch(sizeof(VkDrawIndirectCommand) * (size_t)h.mEntries);
        if (commands.mPtr)
        {
            VkDrawIndirectCommand* c = (VkDrawIndirectCommand*)commands.mPtr;
            for (U32 i = 0; i < h.mEntries; ++i)
            {
                c[i] = { counts[i], 1u, 0u, i };
            }
        }
    }
    if (r.drawPackets(counts.data(), h.mEntries, commands.mPtr ? commands.mBuffer : VK_NULL_HANDLE, commands.mOffset))
    {
        if (sStatsEnabled)
        {
            sStats.mDone += h.mEntries;
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    sDraws += h.mEntries;
    sDrawsTotal += h.mEntries;
}

// <FS> S2 resident fragments (doc/vulkan/S2-handoff.md): the entries of static groups live in a GPU table (the same 32 byte entries the packet shader reads, plus a bounding sphere each), kept by
// slot; a compute pass tests every entry against the cascade's frustum planes and writes the draw commands (vertex count 0 for the culled ones); the draw is one indirect record. The main thread
// only tells the worker what changed (RETAIN_RESIDENT / RELEASE, kinds 14 / 12), the region matrices (15) and which pass to draw (16).
struct ResGpu32 { U32 mPositions[2]; U32 mIndices[2]; U32 mFirst, mCount, mModel, mPad; };
static_assert(sizeof(ResGpu32) == 32, "resident entry");
struct ResFrag;
struct ResPair
{
    ResFrag* mFrag = nullptr; U32 mIndex = 0;                  // its fragment and its place in the fragment's pairs (the events of its buffers find the entries by them)
    U32 mVb = 0, mIb = 0; Buf* mPvb = nullptr; Buf* mPib = nullptr; U64 mGen = ~0ull, mEvb = 0, mMvb = 0, mEib = 0, mMib = 0; bool mOk = false;
    U64 mBaseEvb = ~0ull, mBaseEib = ~0ull;                     // <FS> the epochs of both buffers when the entries were last written (kept across the lookups of a generation change): an epoch that differs later means the entries' ranges were made for other contents
};
struct ResFrag
{
    std::vector<U32> mSlots;                                    // the table slot of each entry
    std::vector<RKVkBridge::ShadowPacketEntry> mEntries;
    std::vector<U32> mPairOf;                                   // per entry: index into mPairs
    std::vector<ResPair> mPairs;
    F32 mBounds[4] = {};                                        // the sphere (the table copy is write-combined memory: never read back by the CPU)
    std::vector<RKVk::Rt::CasterRef> mRefs;                     // ray scene: the group each entry was filed under
    size_t mCullIndex = 0;                                      // its row in sRes.mCull
    bool mInCull = false;
    // ray scene alpha casters (kind 18): mMatrix = region slot, mTextures = GL names as last told (kind 19 changes them), ALPHA_NOT_READY keeps an entry out of the scene
    std::vector<RKVkBridge::ShadowAlphaEntry> mAlpha;
    std::vector<RKVk::Rt::CasterRef> mAlphaRefs;
    std::vector<U32> mAlphaPairOf;
    std::vector<U8> mAlphaHeld;
    // resident alpha masked casters the worker draws itself (RK_VK_ALPHARES, kinds 38 and 37): a row of the alpha table and a range of the index pool for each alpha entry
    std::vector<U32> mAlphaSlot;            // the row (~0u: none)
    std::vector<U32> mAlphaPoolFirst, mAlphaPoolCount;      // its indices in the pool
    std::vector<U32> mAlphaPin, mAlphaPinName;              // 4 pins (and the names they were made for) per entry
    U64 mAlphaPinEpoch = ~0ull;
    bool mAlphaRes = false;
};
// one row per fragment, contiguous, for the sphere test of the ray notes (a sweep over 5,000 fragments must not touch their scattered nodes): centre in region space, radius, the region matrix slot
struct ResCullItem { F32 mC[3]; F32 mR; U32 mSlot; U32 mId; ResFrag* mFrag; bool mHeld; bool mHasAlpha; bool mHasMaterial; };     // mHasMaterial: an opaque entry names a ray scene material
static std::unordered_multimap<U32, struct ResPair*> sResPairByName;     // the fragments' buffer pairs by the names of their buffers (to drop their cached pointers when a buffer goes)
static const U32 kResCapacity = 131072;
static const U32 kResMatrixSlots = 256;
static struct ResState
{
    // <FS> the master copy of the table, the bounds and the region matrices: ordinary memory the worker writes as it likes. A pass does not read it: it reads a copy made in the scratch of the frame
    // that draws (res_frame_copy), so a frame that is still on the GPU never sees what a later frame writes here (the table used to be one buffer that was rewritten in place: a frame in flight read
    // entries half written, and drew stray or no shadows)
    std::vector<ResGpu32> mTv;
    std::vector<F32> mBv, mMv;
    ResGpu32* mT = nullptr;
    F32* mB = nullptr;
    F32* mM = nullptr;
    U64 mVersion = 1;                                           // bumped by every write to the master copy
    U64 mCopyFrame = ~0ull, mCopyVersion = 0;                   // the frame and version the copy below was made for
    U32 mCopyN = 0;
    Renderer::ScratchAlloc mCopyT, mCopyB, mCopyM, mCopyI;
    std::vector<U32> mI;                // <FS> per slot: the first index inside its arena block, the block's number (RK_VK_GEO_INDEXED)
    std::vector<VkBuffer> mBlocks;      // <FS> the blocks by number
    bool mReady = false, mFailed = false;
    U32 mHigh = 0;                                              // slots used so far (the cull covers 0..mHigh)
    std::vector<U32> mFree;
    std::vector<std::pair<U32, U64>> mRetired;                  // slot, frame it was given up (reusable once the frames in flight are done)
    std::unordered_map<U32, ResFrag> mFrags;
    std::vector<ResCullItem> mCull;
    F32 mPlanes[4][24] = {};                                    // ray range mode: the frustum planes each sun cascade pass last named (6 planes of 4 floats)
    U32 mPlaneMask = 0;                                         // which of them are set
    std::vector<bool> mMatrixDirty = std::vector<bool>(256, false);     // slots whose region matrix changed value since the membership was last looked at
    U64 mEntered = 0, mLeft = 0, mEventNotes = 0, mMembershipFrames = 0, mMembershipNs = 0, mHeldNow = 0;
    U64 mEvBufNames = 0, mEvBufNotes = 0, mEvMatNotes = 0, mEvMatFrames = 0;
    U64 mHandleFirst[2] = {}, mHandleReplaced[2] = {}, mHandleSame[2] = {};       // full notes by kind: the first of an entry, one that found its group gone (a new one made), and the rest
    U64 mRefreshFrame = ~0ull;
    U64 mRefreshNs = 0;
    U64 mRefreshSeq = 0;                // refreshes so far (a sequence number: the write path asks whether one came after a buffer's last rename)
    U64 mSweptGeneration = ~0ull;       // the buffer table's generation the last full sweep of the pairs was made in
    U64 mPinEpochSeen = ~0ull;          // the pin epoch the resident alpha rows were last checked for
    U32 mSlice = 0;                     // the rotating slice of the fragments looked at every frame as a safety net (1 in kResSlices)
    std::vector<F32> mMatrixCpu = std::vector<F32>(16 * 256, 0.f);     // the region matrices as sent (the ray notes read them: the table copy is write-combined)
    U64 mPasses = 0, mDrawn = 0, mReport = 0, mOverflow = 0, mUnresolved = 0, mRecheck = 0;
} sRes;

static bool res_init()
{
    if (sRes.mReady)
    {
        return true;
    }
    if (sRes.mFailed)
    {
        return false;
    }
    Context& ctx = Context::instance();
    const auto& caps = ctx.getCaps();
    sRes.mFailed = true;
    if (!caps.mBufferDeviceAddress || !caps.mMultiDrawIndirect || !caps.mDrawIndirectFirstInstance)
    {
        LL_WARNS("VkScene") << "resident shadow entries: the device lacks buffer addresses or first-instance indirect draws" << LL_ENDL;
        return false;
    }
    sRes.mTv.assign(kResCapacity, ResGpu32());
    sRes.mBv.assign(4ull * kResCapacity, 0.f);
    sRes.mMv.assign(16ull * kResMatrixSlots, 0.f);
    sRes.mT = sRes.mTv.data();
    sRes.mB = sRes.mBv.data();
    sRes.mM = sRes.mMv.data();
    for (U32 i = 0; i < kResMatrixSlots; ++i)
    {
        sRes.mM[16 * i] = sRes.mM[16 * i + 5] = sRes.mM[16 * i + 10] = sRes.mM[16 * i + 15] = 1.f;
        sRes.mMatrixCpu[16 * i] = sRes.mMatrixCpu[16 * i + 5] = sRes.mMatrixCpu[16 * i + 10] = sRes.mMatrixCpu[16 * i + 15] = 1.f;
    }
    sRes.mFailed = false;
    sRes.mReady = true;
    RK_DIAG("VkScene") << "resident shadow entries: tables ready (" << kResCapacity << " entries)" << LL_ENDL;
    return true;
}

static void res_reclaim(U64 frame)
{
    // GPU-LIFETIMES.md 5.2: a slot given up in frame r comes back when frame r is finished (the one answer: Context::frameKnownFinished); `frame` is not needed
    (void)frame;
    Context& ctx = Context::instance();
    size_t keep = 0;
    for (size_t i = 0; i < sRes.mRetired.size(); ++i)
    {
        if (ctx.frameKnownFinished(sRes.mRetired[i].second))
        {
            sRes.mFree.push_back(sRes.mRetired[i].first);
        }
        else
        {
            sRes.mRetired[keep++] = sRes.mRetired[i];
        }
    }
    sRes.mRetired.resize(keep);
}

// 0: nothing changed, 1: the pair has other addresses now (or lost them), 2: not there (yet)
static void res_mark_pair_buffers(ResPair& p)
{
    if (p.mPvb) { p.mPvb->mResPair = true; p.mPvb->mResName = p.mVb; }
    if (p.mPib) { p.mPib->mResPair = true; p.mPib->mResName = p.mIb; }
}

static int res_pair_check(ResPair& p)
{
    if (p.mGen != sPacketBufferGeneration)
    {
        auto v = sGL.mBuffers.find(p.mVb);
        auto i = sGL.mBuffers.find(p.mIb);
        p.mPvb = v == sGL.mBuffers.end() ? nullptr : &v->second;
        p.mPib = i == sGL.mBuffers.end() ? nullptr : &i->second;
        res_mark_pair_buffers(p);
        p.mGen = sPacketBufferGeneration;
        p.mOk = false;
        if (!p.mPvb || !p.mPib)
        {
            return 2;
        }
        // looked up again: the recorded versions decide below
        p.mEvb = ~0ull;
    }
    if (!p.mPvb || !p.mPib || !p.mPvb->mVk.valid() || !p.mPib->mVk.valid() || !p.mPvb->mVk.mAddress || !p.mPib->mVk.mAddress)
    {
        const bool was = p.mOk;
        p.mOk = false;
        return was ? 1 : 2;
    }
    if (p.mOk && p.mEvb == p.mPvb->mEpoch && p.mMvb == p.mPvb->mMoves && p.mEib == p.mPib->mEpoch && p.mMib == p.mPib->mMoves)
    {
        return 0;
    }
    // <FS> RK_VK_RES_EPOCH_LOG (default on): the entries of a resident fragment or the scene geometry table keep the ranges (first, count) they were made with and only get the addresses written again; an epoch that changed
    // since the entries were last written means the buffer name holds other contents (respecified, deleted, recycled), the ranges may not fit them, and the viewer's renewal of the fragment is still to come. Counted and logged.
    if (p.mBaseEvb != ~0ull && (p.mBaseEvb != p.mPvb->mEpoch || p.mBaseEib != p.mPib->mEpoch))
    {
        static U64 epoch_changed = 0;
        static const bool log_on = getenv("RK_VK_RES_EPOCH_LOG") == nullptr || atoi(getenv("RK_VK_RES_EPOCH_LOG")) != 0;
        ++epoch_changed;
        if (log_on && (epoch_changed <= 40 || epoch_changed % 1000 == 0))
        {
            RK_DIAG("VkResident") << "a pair's entries are written again after its buffers' epoch changed: vb " << p.mVb << " ib " << p.mIb << ", vb epoch " << p.mBaseEvb << " -> " << p.mPvb->mEpoch << ", ib epoch " << p.mBaseEib
                                   << " -> " << p.mPib->mEpoch << " (the entries keep their ranges); " << epoch_changed << " so far" << LL_ENDL;
        }
    }
    p.mBaseEvb = p.mPvb->mEpoch; p.mBaseEib = p.mPib->mEpoch;
    p.mEvb = p.mPvb->mEpoch; p.mMvb = p.mPvb->mMoves; p.mEib = p.mPib->mEpoch; p.mMib = p.mPib->mMoves;
    p.mOk = true;
    return 1;
}

// <FS> (default on, RK_VK_GEO_INDEXED=0 turns it off) the static scenery draws (G-buffer and resident shadow casters) let the hardware read the indices (the post-transform cache), as the rigged ones do
static bool geo_indexed_on()
{
    static const bool on = []() { const char* v = getenv("RK_VK_GEO_INDEXED"); return !(v && v[0] == '0'); }();
    return on;
}

// <FS> the arena blocks the resident casters' indices lie in, by a small number the cull shader sorts its draws by (~0: too many, or an odd offset)
constexpr U32 kShadowBlocks = 64;      // (the indexed cull shader's arrays are this long)
static U32 res_block_number(VkBuffer block)
{
    for (U32 b = 0; b < (U32)sRes.mBlocks.size(); ++b)
    {
        if (sRes.mBlocks[b] == block)
        {
            return b;
        }
    }
    if (sRes.mBlocks.size() >= kShadowBlocks)
    {
        return ~0u;
    }
    sRes.mBlocks.push_back(block);
    return (U32)sRes.mBlocks.size() - 1;
}

static void res_write_entries(ResFrag& f, size_t pair_index)
{
    ++sRes.mVersion;
    const ResPair& p = f.mPairs[pair_index];
    for (size_t i = 0; i < f.mEntries.size(); ++i)
    {
        if (f.mPairOf[i] != pair_index)
        {
            continue;
        }
        const RKVkBridge::ShadowPacketEntry& e = f.mEntries[i];
        ResGpu32& g = sRes.mT[f.mSlots[i]];
        if (!p.mOk)
        {
            g.mCount = 0;
            continue;
        }
        U32 vertex_limit = 0;
        if (!shadow_pull_range("resident", p.mVb, p.mIb, *p.mPvb, *p.mPib, e.mFirstIndex, e.mIndexCount, vertex_limit))
        {
            g.mCount = 0;                   // (the entry's indices do not lie in its index buffer: not drawn; the next write of the pair looks again)
            continue;
        }
        const U64 pa = (U64)p.mPvb->mVk.mAddress, ia = (U64)p.mPib->mVk.mAddress;
        g.mPositions[0] = (U32)pa; g.mPositions[1] = (U32)(pa >> 32);
        g.mIndices[0] = (U32)ia; g.mIndices[1] = (U32)(ia >> 32);
        g.mFirst = e.mFirstIndex;
        g.mModel = e.mMatrix;
        g.mPad = vertex_limit;              // the vertices the vertex buffer's range holds: shadow.vert clamps an index to it (the cull shader reads only the count and the model)
        if (geo_indexed_on())
        {
            const size_t slot = f.mSlots[i];
            if (sRes.mI.size() < 2 * (slot + 1))
            {
                sRes.mI.resize(2 * (slot + 1024), ~0u);
            }
            const bool even = !(p.mPib->mArena.mOffset & 1);
            sRes.mI[2 * slot] = (U32)(p.mPib->mArena.mOffset >> 1) + e.mFirstIndex;
            sRes.mI[2 * slot + 1] = even ? res_block_number(p.mPib->mVk.mBuffer) : ~0u;
        }
        g.mCount = e.mIndexCount;           // last: a count of 0 is a culled entry
    }
}

static void res_register_pairs(ResFrag& f)
{
    for (size_t k = 0; k < f.mPairs.size(); ++k)
    {
        ResPair& p = f.mPairs[k];
        p.mFrag = &f;
        p.mIndex = (U32)k;
        sResPairByName.emplace(p.mVb, &p);
        sResPairByName.emplace(p.mIb, &p);
    }
}

// resident alpha masked casters (item B of doc/vulkan/PLAN-crowd-worker-and-gpu.md): defined further down
static void alpha_res_release_frag(ResFrag& f);
static void alpha_res_rows_pair(ResFrag& f, size_t pair_index);
static void alpha_res_rows_all(ResFrag& f);
static void alpha_res_entry_changed(ResFrag& f, size_t index);

static void res_unregister_pairs(ResFrag& f)
{
    for (ResPair& p : f.mPairs)
    {
        for (U32 name : { p.mVb, p.mIb })
        {
            auto range = sResPairByName.equal_range(name);
            for (auto m = range.first; m != range.second; ++m)
            {
                if (m->second == &p)
                {
                    sResPairByName.erase(m);
                    break;
                }
            }
        }
    }
}

static void res_buffer_gone(U32 name)
{
    auto range = sResPairByName.equal_range(name);
    for (auto it = range.first; it != range.second; ++it)
    {
        ResPair* p = it->second;
        if (p->mVb == name) { p->mPvb = nullptr; }
        if (p->mIb == name) { p->mPib = nullptr; }
        p->mOk = false;
        p->mGen = ~0ull;
    }
}

// <FS> the pair's cached buffer pointers, valid for the buffer table as it is now: a buffer entry that went since they were found (sPacketBufferGeneration moved on) drops both, and they are looked up again. res_buffer_gone
// drops the pointers of the pairs registered under the name of a buffer that goes, but a pair that missed it kept a pointer to a freed entry, and res_pair_ready wrote through it (the crash of 2026-11-01, 10:55:29:
// res_pair_ready <- res_enter <- res_ray_membership, a write to the index buffer entry 34 s after the start, in the minidump); res_pair_check had the generation test already, this path did not.
// (a census of what the generation test caught: a cached pointer that is not what the table holds now is one that res_buffer_gone did not drop; logged the first few times, and every 600th)
static void res_pair_note_stale(const ResPair& p, const Buf* old_v, const Buf* old_i)
{
    static U64 stale = 0;
    const bool gone_v = old_v && (p.mPvb != old_v);
    const bool gone_i = old_i && (p.mPib != old_i);
    if (gone_v || gone_i)
    {
        ++stale;
        if (stale <= 8 || stale % 600 == 0)
        {
            LL_WARNS("VkResident") << "a resident pair kept a pointer to a buffer entry that is gone (vertex buffer " << p.mVb << (gone_v ? " stale" : " ok") << ", index buffer " << p.mIb << (gone_i ? " stale" : " ok")
                << "): dropped by the generation test, " << stale << " so far" << LL_ENDL;
        }
    }
}

static bool res_pair_buffers(ResPair& p)
{
    const Buf* old_v = nullptr;
    const Buf* old_i = nullptr;
    if (p.mGen != sPacketBufferGeneration)
    {
        old_v = p.mPvb;
        old_i = p.mPib;
        p.mPvb = nullptr;
        p.mPib = nullptr;
    }
    if (!p.mPvb)
    {
        auto v = sGL.mBuffers.find(p.mVb);
        if (v == sGL.mBuffers.end())
        {
            res_pair_note_stale(p, old_v, old_i);
            return false;
        }
        p.mPvb = &v->second;
    }
    if (!p.mPib)
    {
        auto i = sGL.mBuffers.find(p.mIb);
        if (i == sGL.mBuffers.end())
        {
            res_pair_note_stale(p, old_v, old_i);
            return false;
        }
        p.mPib = &i->second;
    }
    if (old_v || old_i)
    {
        res_pair_note_stale(p, old_v, old_i);
    }
    res_mark_pair_buffers(p);
    return true;
}

// the pair's buffers, found (again) if the cached pointer was dropped, and usable by the ray scene
static bool res_pair_ready(ResPair& p)
{
    if (!res_pair_buffers(p))
    {
        return false;
    }
    p.mPvb->mResWatched = true;
    p.mPvb->mResName = p.mVb;
    p.mPib->mResWatched = true;
    p.mPib->mResName = p.mIb;
    return p.mPvb->mVk.valid() && p.mPib->mVk.valid() && p.mPvb->mVk.mAddress && p.mPib->mVk.mAddress;
}

// the entry named to the ray scene in full (creates or updates its group, ranges and buffer info, and refreshes the handle)
static void res_full_note(ResFrag& f, size_t i)
{
    ResPair& pair = f.mPairs[f.mPairOf[i]];
    const RKVkBridge::ShadowPacketEntry& e = f.mEntries[i];
    void* before = f.mRefs[i].mGroup;
    // ray scene materials: an opaque entry names its material and the arrays the hit shading reads; without them a traced hit on it is a neutral grey
    Rt::AlphaInfo info;
    const bool with_material = Rt::materialsOn() && e.mMaterial;
    if (with_material)
    {
        info.mFlags = (e.mTexcoordOffset ? 8u : 0u) | (e.mColorOffset ? 16u : 0u);
        info.mTexcoordOffset = e.mTexcoordOffset;
        info.mColorOffset = e.mColorOffset;
        info.mNormalOffset = e.mNormalOffset;
        info.mMaterial = e.mMaterial;
    }
    note_rt_caster(0, e.mVertexBuffer, e.mIndexBuffer, *pair.mPvb, *pair.mPib, e.mFirstIndex, e.mIndexCount, e.mMatrixId, 0, e.mMatrix ? sRes.mMatrixCpu.data() + 16 * (size_t)e.mMatrix : nullptr, with_material ? &info : nullptr, &f.mRefs[i]);
    ++(!before ? sRes.mHandleFirst[0] : (before != f.mRefs[i].mGroup ? sRes.mHandleReplaced[0] : sRes.mHandleSame[0]));
}

// the fragment comes into range: all its pairs have to be there, then every entry is named in full and its group held
// an alpha caster named to the ray scene in full (kind 1: the alpha test data with it)
static void res_full_note_alpha(ResFrag& f, size_t i)
{
    ResPair& pair = f.mPairs[f.mAlphaPairOf[i]];
    const RKVkBridge::ShadowAlphaEntry& e = f.mAlpha[i];
    Rt::AlphaInfo a;
    a.mFlags = e.mFlags & (31u | 64u);
    a.mTexcoordOffset = e.mTexcoordOffset;
    a.mColorOffset = e.mColorOffset;
    memcpy(a.mTextures, e.mTextures, sizeof(a.mTextures));
    a.mCutoff = e.mCutoff;
    memcpy(a.mUv, e.mUv, sizeof(a.mUv));
    a.mNormalOffset = e.mNormalOffset;
    a.mMaterial = e.mMaterial;
    void* before = f.mAlphaRefs[i].mGroup;
    note_rt_caster(0, e.mVertexBuffer, e.mIndexBuffer, *pair.mPvb, *pair.mPib, e.mFirstIndex, e.mIndexCount, e.mMatrixId, 1, e.mMatrix ? sRes.mMatrixCpu.data() + 16 * (size_t)e.mMatrix : nullptr, &a, &f.mAlphaRefs[i]);
    ++(!before ? sRes.mHandleFirst[1] : (before != f.mAlphaRefs[i].mGroup ? sRes.mHandleReplaced[1] : sRes.mHandleSame[1]));
}

static void res_alpha_hold(ResFrag& f, size_t i)
{
    if (!f.mAlphaHeld[i] && !(f.mAlpha[i].mFlags & RKVkBridge::ALPHA_NOT_READY))
    {
        res_full_note_alpha(f, i);
        RKVk::Rt::holdRange(f.mAlphaRefs[i], f.mAlpha[i].mFirstIndex, f.mAlpha[i].mIndexCount, 1);
        f.mAlphaHeld[i] = 1;
    }
}

static void res_alpha_unhold(ResFrag& f, size_t i)
{
    if (f.mAlphaHeld[i])
    {
        RKVk::Rt::holdRange(f.mAlphaRefs[i], f.mAlpha[i].mFirstIndex, f.mAlpha[i].mIndexCount, -1);
        f.mAlphaHeld[i] = 0;
    }
}

static bool res_enter(ResFrag& f)
{
    for (ResPair& p : f.mPairs)
    {
        if (!res_pair_ready(p))
        {
            return false;
        }
    }
    for (size_t i = 0; i < f.mEntries.size(); ++i)
    {
        res_full_note(f, i);
        RKVk::Rt::holdRange(f.mRefs[i], f.mEntries[i].mFirstIndex, f.mEntries[i].mIndexCount, 1);
    }
    for (size_t i = 0; i < f.mAlpha.size(); ++i)
    {
        res_alpha_hold(f, i);
    }
    return true;
}

static void res_leave(ResFrag& f)
{
    for (size_t i = 0; i < f.mEntries.size(); ++i)
    {
        RKVk::Rt::holdRange(f.mRefs[i], f.mEntries[i].mFirstIndex, f.mEntries[i].mIndexCount, -1);
    }
    for (size_t i = 0; i < f.mAlpha.size(); ++i)
    {
        res_alpha_unhold(f, i);
    }
}

static void res_release(U32 id)
{
    auto it = sRes.mFrags.find(id);
    if (it == sRes.mFrags.end())
    {
        return;
    }
    ++sRes.mVersion;
    if (it->second.mInCull && sRes.mCull[it->second.mCullIndex].mHeld)
    {
        res_leave(it->second);
        sRes.mCull[it->second.mCullIndex].mHeld = false;
    }
    alpha_res_release_frag(it->second);
    res_unregister_pairs(it->second);
    const U64 frame = Context::instance().getFrameNumber();
    for (U32 slot : it->second.mSlots)
    {
        sRes.mT[slot].mCount = 0;
        sRes.mRetired.push_back({ slot, frame });
    }
    if (it->second.mInCull)
    {
        const size_t index = it->second.mCullIndex;
        sRes.mCull[index] = sRes.mCull.back();
        sRes.mCull[index].mFrag->mCullIndex = index;
        sRes.mCull.pop_back();
    }
    sRes.mFrags.erase(it);
}

static void res_retain(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!res_init())
    {
        return;
    }
    res_release(h.mFragment);
    res_reclaim(Context::instance().getFrameNumber());
    ++sRes.mVersion;
    const RKVkBridge::ShadowPacketEntry* entries = (const RKVkBridge::ShadowPacketEntry*)blob;
    ResFrag f;
    memcpy(f.mBounds, h.mViewProj, sizeof(f.mBounds));
    f.mEntries.assign(entries, entries + h.mEntries);
    f.mRefs.assign(h.mEntries, RKVk::Rt::CasterRef());
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        U32 slot;
        if (!sRes.mFree.empty())
        {
            slot = sRes.mFree.back();
            sRes.mFree.pop_back();
        }
        else if (sRes.mHigh < kResCapacity)
        {
            slot = sRes.mHigh++;
        }
        else
        {
            if (sRes.mOverflow++ == 0)
            {
                RKVkBridge::noteSceneTableFull();
                LL_WARNS("VkScene") << "resident shadow entries: the table is full (" << kResCapacity << " entries): the rest are not drawn" << LL_ENDL;
            }
            for (U32 s : f.mSlots) { sRes.mRetired.push_back({ s, Context::instance().getFrameNumber() }); }
            return;
        }
        f.mSlots.push_back(slot);
        const RKVkBridge::ShadowPacketEntry& e = f.mEntries[i];
        size_t k = 0;
        while (k < f.mPairs.size() && !(f.mPairs[k].mVb == e.mVertexBuffer && f.mPairs[k].mIb == e.mIndexBuffer))
        {
            ++k;
        }
        if (k == f.mPairs.size())
        {
            ResPair p;
            p.mVb = e.mVertexBuffer;
            p.mIb = e.mIndexBuffer;
            f.mPairs.push_back(p);
        }
        f.mPairOf.push_back((U32)k);
        sRes.mT[slot].mCount = 0;
        F32* b = sRes.mB + 4 * (size_t)slot;
        memcpy(b, h.mViewProj, 4 * sizeof(F32));
        sRes.mT[slot].mModel = e.mMatrix;
    }
    ResFrag& stored = sRes.mFrags[h.mFragment] = std::move(f);
    res_register_pairs(stored);
    if (!stored.mSlots.empty())
    {
        bool has_material = false;
        for (const RKVkBridge::ShadowPacketEntry& e : stored.mEntries)
        {
            has_material = has_material || e.mMaterial != 0;
        }
        ResCullItem item = { { stored.mBounds[0], stored.mBounds[1], stored.mBounds[2] }, stored.mBounds[3], stored.mEntries[0].mMatrix, h.mFragment, &stored, false, false, has_material };
        stored.mCullIndex = sRes.mCull.size();
        stored.mInCull = true;
        sRes.mCull.push_back(item);
    }
    for (size_t k = 0; k < stored.mPairs.size(); ++k)
    {
        if (res_pair_check(stored.mPairs[k]) == 1)
        {
            res_write_entries(stored, k);
        }
        sRes.mUnresolved += stored.mPairs[k].mOk ? 0 : 1;       // (a pair whose buffers are not usable yet: the refresh sweeps every pair until none is left)
    }
}

// once a frame: the pairs whose buffers moved (or appeared) get their entries written again; every buffer a resident entry reads counts as used this frame (the buffer rename path asks)
static void res_refresh(U64 frame)
{
    if (sRes.mRefreshFrame == frame)
    {
        return;
    }
    sRes.mRefreshFrame = frame;
    ++sRes.mRefreshSeq;
    const auto t_refresh = std::chrono::steady_clock::now();
    struct RefreshTimer { std::chrono::steady_clock::time_point mT; ~RefreshTimer() { sRes.mRefreshNs += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - mT).count(); } } refresh_timer = { t_refresh };
    res_reclaim(frame);
    // The pairs are looked at when something says they changed, not every pair every frame (that sweep was 312 us a pass, once a frame: 1.75 ms of the 1.89 ms of kind 16, lap rt-def1):
    //  - the buffers a pair reads whose storage changed (epoch or moves: sResPairChanged, every site that changes them calls res_touched);
    //  - every pair, when a buffer entry went (the table's generation moved: the cached pointers are dropped) or a pair is not usable yet (its buffer appears without an event);
    //  - a rotating 1 in kResSlices of the fragments every frame, a safety net: an event that did not come is found within kResSlices frames.
    // That a buffer is read by a resident pass is no longer a stamp on every buffer every frame: the write path asks res_in_flight_impl.
    static const U32 kResSlices = 32;
    bool flush = false;
    for (U32 name : sPendingBufs)
    {
        if (name && sResPairByName.find(name) != sResPairByName.end())
        {
            flush = true;       // data written by the main thread this frame to a buffer a pair reads is recorded before anything reads it
            break;
        }
    }
    const auto visit = [&](ResFrag& f, size_t k)
    {
        ResPair& p = f.mPairs[k];
        const bool was_ok = p.mOk;
        if (res_pair_check(p) == 1)
        {
            res_write_entries(f, k);
            alpha_res_rows_pair(f, k);
            ++sRes.mRecheck;
        }
        if (was_ok && !p.mOk)
        {
            ++sRes.mUnresolved;
        }
        else if (!was_ok && p.mOk && sRes.mUnresolved)
        {
            --sRes.mUnresolved;
        }
    };
    if (sRes.mUnresolved > 0 || sRes.mSweptGeneration != sPacketBufferGeneration)
    {
        sRes.mSweptGeneration = sPacketBufferGeneration;
        U64 unresolved = 0;
        for (auto& kv : sRes.mFrags)
        {
            ResFrag& f = kv.second;
            for (size_t k = 0; k < f.mPairs.size(); ++k)
            {
                ResPair& p = f.mPairs[k];
                if (res_pair_check(p) == 1)
                {
                    res_write_entries(f, k);
                    alpha_res_rows_pair(f, k);
                    ++sRes.mRecheck;
                }
                unresolved += p.mOk ? 0 : 1;
            }
        }
        sRes.mUnresolved = unresolved;
        sResPairChanged.clear();
    }
    else
    {
        if (!sResPairChanged.empty())
        {
            std::sort(sResPairChanged.begin(), sResPairChanged.end());
            sResPairChanged.erase(std::unique(sResPairChanged.begin(), sResPairChanged.end()), sResPairChanged.end());
            for (U32 name : sResPairChanged)
            {
                auto range = sResPairByName.equal_range(name);
                for (auto m = range.first; m != range.second; ++m)
                {
                    ResPair* p = m->second;
                    if (p->mFrag && p->mIndex < p->mFrag->mPairs.size() && &p->mFrag->mPairs[p->mIndex] == p)
                    {
                        visit(*p->mFrag, p->mIndex);
                    }
                }
            }
            sResPairChanged.clear();
        }
        const size_t n = sRes.mCull.size();
        const size_t lo = n * sRes.mSlice / kResSlices, hi = n * (sRes.mSlice + 1) / kResSlices;
        sRes.mSlice = (sRes.mSlice + 1) % kResSlices;
        for (size_t i = lo; i < hi; ++i)
        {
            ResFrag* f = sRes.mCull[i].mFrag;
            for (size_t k = 0; f && k < f->mPairs.size(); ++k)
            {
                visit(*f, k);
            }
        }
    }
    if (sGeoPinEpoch != sRes.mPinEpochSeen)
    {
        // a pin of their textures got another bindless slot: the rows of the resident alpha fragments (only the fragments with alpha casters have a cull item with the flag)
        sRes.mPinEpochSeen = sGeoPinEpoch;
        for (const ResCullItem& item : sRes.mCull)
        {
            if (item.mHasAlpha && item.mFrag && item.mFrag->mAlphaRes && item.mFrag->mAlphaPinEpoch != sGeoPinEpoch)
            {
                alpha_res_rows_all(*item.mFrag);
            }
        }
    }
    if (flush)
    {
        flush_buffer_updates();     // data written by the main thread this frame is recorded before anything reads it
    }
}

// kind 18: the alpha masked static casters of a fragment (merges with its kind 14 record, which comes first)
static void res_retain_alpha(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!res_init() || h.mEntries == 0)
    {
        return;
    }
    const RKVkBridge::ShadowAlphaEntry* entries = (const RKVkBridge::ShadowAlphaEntry*)blob;
    auto found = sRes.mFrags.find(h.mFragment);
    ResFrag* f;
    if (found == sRes.mFrags.end())
    {
        f = &sRes.mFrags[h.mFragment];
        memcpy(f->mBounds, h.mViewProj, sizeof(f->mBounds));
    }
    else
    {
        f = &found->second;
    }
    alpha_res_release_frag(*f);
    res_unregister_pairs(*f);
    f->mAlpha.assign(entries, entries + h.mEntries);
    f->mAlphaRefs.assign(h.mEntries, RKVk::Rt::CasterRef());
    f->mAlphaHeld.assign(h.mEntries, 0);
    f->mAlphaPairOf.clear();
    for (const RKVkBridge::ShadowAlphaEntry& e : f->mAlpha)
    {
        size_t k = 0;
        while (k < f->mPairs.size() && !(f->mPairs[k].mVb == e.mVertexBuffer && f->mPairs[k].mIb == e.mIndexBuffer))
        {
            ++k;
        }
        if (k == f->mPairs.size())
        {
            ResPair p;
            p.mVb = e.mVertexBuffer;
            p.mIb = e.mIndexBuffer;
            f->mPairs.push_back(p);
        }
        f->mAlphaPairOf.push_back((U32)k);
    }
    res_register_pairs(*f);
    for (const ResPair& np : f->mPairs)
    {
        sRes.mUnresolved += np.mOk ? 0 : 1;       // (the pairs this record added are looked at by the next refresh: a full sweep)
    }
    if (!f->mInCull)
    {
        ResCullItem item = { { f->mBounds[0], f->mBounds[1], f->mBounds[2] }, f->mBounds[3], f->mAlpha[0].mMatrix, h.mFragment, f, false, true, false };
        f->mCullIndex = sRes.mCull.size();
        f->mInCull = true;
        sRes.mCull.push_back(item);
    }
    else
    {
        sRes.mCull[f->mCullIndex].mHasAlpha = true;
    }
}

// alpha entries of a held fragment that became ready (kind 19) while their buffers could not be used at that moment (res_pair_ready false): nothing else holds such an entry later (res_enter only runs when the fragment
// comes into range, and the events of changed buffers act on held entries only), so its leaves stayed out of the ray scene until the fragment left and came back or the texture changed again (2026-12-18: the plaza
// trees, shadows back after a texture refresh). res_ray_membership holds them as soon as the buffers are usable. Pairs of { fragment id, entry index }.
static std::vector<std::pair<U32, size_t>> sResAlphaRetry;

// kind 19: entries whose textures changed name or readiness: { entry index, 4 names, ready }
static void res_tex_update(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    auto it = sRes.mFrags.find(h.mFragment);
    if (it == sRes.mFrags.end())
    {
        return;
    }
    ResFrag& f = it->second;
    const U32* u = (const U32*)blob;
    const bool held = f.mInCull && sRes.mCull[f.mCullIndex].mHeld;
    for (U32 j = 0; j < h.mEntries; ++j)
    {
        const U32 index = u[6 * j];
        if (index >= f.mAlpha.size())
        {
            continue;
        }
        RKVkBridge::ShadowAlphaEntry& e = f.mAlpha[index];
        memcpy(e.mTextures, u + 6 * j + 1, sizeof(e.mTextures));
        if (u[6 * j + 5])
        {
            e.mFlags &= ~(U32)RKVkBridge::ALPHA_NOT_READY;
        }
        else
        {
            e.mFlags |= RKVkBridge::ALPHA_NOT_READY;
        }
        alpha_res_entry_changed(f, index);
        if (!held)
        {
            continue;
        }
        if (e.mFlags & RKVkBridge::ALPHA_NOT_READY)
        {
            res_alpha_unhold(f, index);
        }
        else if (res_pair_ready(f.mPairs[f.mAlphaPairOf[index]]))
        {
            if (f.mAlphaHeld[index])
            {
                res_full_note_alpha(f, index);          // the group's alpha test data changed
            }
            else
            {
                res_alpha_hold(f, index);
            }
        }
        else if (!f.mAlphaHeld[index])
        {
            sResAlphaRetry.push_back({ h.mFragment, (size_t)index });
        }
    }
}

static void res_matrices(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!res_init())
    {
        return;
    }
    const U32 n = std::min<U32>(h.mMatrices, kResMatrixSlots);
    if (memcmp(sRes.mM, blob, 64 * (size_t)n) != 0)
    {
        ++sRes.mVersion;
    }
    memcpy(sRes.mM, blob, 64 * (size_t)n);
    for (U32 s = 0; s < n; ++s)
    {
        if (memcmp(sRes.mMatrixCpu.data() + 16 * (size_t)s, blob + 64 * (size_t)s, 64) != 0)
        {
            sRes.mMatrixDirty[s] = true;
        }
    }
    memcpy(sRes.mMatrixCpu.data(), blob, 64 * (size_t)n);
}

// ---- <FS> resident alpha masked casters (item B of doc/vulkan/PLAN-crowd-worker-and-gpu.md) ----
// The alpha masked static casters of resident fragments (kind 18 holds their entries, kind 19 their texture changes) are drawn by the worker from a table of its own, as the opaque ones are (kind 16):
// a row of the packet shader's 80 byte entry per alpha entry, a bounding sphere each, a global index pool (the entries' indices copied there by kind 38, so one index buffer serves all of them), a compute
// pass that tests every row against the cascade's planes and writes an indexed draw command per row, and one indirect indexed draw for the whole pass (kind 37). The textures of the rows are pinned
// slots (permanent in every frame's descriptor set, as the scene geometry table's). The master copies are ordinary memory; a pass reads a copy made in the scratch of the frame that draws.
namespace
{
struct AlphaRow { U32 mPositions[2]; U32 mIndices[2]; U32 mTexcoords[2]; U32 mColors[2]; U32 mFirst, mCount, mModel, mFlags; U32 mSlots[2]; F32 mCutoff; U32 mPad; U32 mWeights[2]; U32 mPalette[2]; };
static_assert(sizeof(AlphaRow) == 80, "resident alpha row");
const U32 kAlphaRowCapacity = 32768;
const U32 kAlphaPoolIndices = 4u * 1024u * 1024u;
struct AlphaResState
{
    bool mReady = false, mFailed = false;
    Buffer mPool;
    U16* mPoolPtr = nullptr;
    std::map<U32, U32> mFreeRanges;                         // first index -> count
    struct RetiredRange { U32 mFirst, mCount; U64 mFrame; };
    std::vector<RetiredRange> mRetiredRanges;
    std::vector<AlphaRow> mRows;
    std::vector<F32> mBounds;
    U32 mHigh = 0;
    std::vector<U32> mFreeSlots;
    std::vector<std::pair<U32, U64>> mRetiredSlots;
    U64 mVersion = 1, mCopyFrame = ~0ull, mCopyVersion = 0;
    U32 mCopyN = 0;
    Renderer::ScratchAlloc mCopyRows, mCopyBounds, mCopyMatrices;
    U64 mMatFrame = ~0ull, mMatVersion = 0;
    U64 mPasses = 0, mDrawnRows = 0, mReport = 0, mPoolFull = 0, mRowsFull = 0, mRowWrites = 0;
} sAR;

bool alpha_res_init()
{
    if (sAR.mReady)
    {
        return true;
    }
    if (sAR.mFailed)
    {
        return false;
    }
    sAR.mFailed = true;
    Context& ctx = Context::instance();
    const auto& caps = ctx.getCaps();
    if (!caps.mBufferDeviceAddress || !caps.mMultiDrawIndirect || !caps.mDrawIndirectFirstInstance)
    {
        LL_WARNS("VkScene") << "resident alpha casters: the device lacks buffer addresses or first-instance indirect draws" << LL_ENDL;
        return false;
    }
    if (!ctx.createBuffer((VkDeviceSize)2 * kAlphaPoolIndices, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Context::Memory::UploadDevice, sAR.mPool) || !sAR.mPool.mMapped)
    {
        LL_WARNS("VkScene") << "resident alpha casters: the index pool could not be created" << LL_ENDL;
        return false;
    }
    sAR.mPoolPtr = (U16*)sAR.mPool.mMapped;
    sAR.mFreeRanges.clear();
    sAR.mFreeRanges[0] = kAlphaPoolIndices;
    sAR.mRows.assign(kAlphaRowCapacity, AlphaRow());
    sAR.mBounds.assign(4ull * kAlphaRowCapacity, 0.f);
    sAR.mFailed = false;
    sAR.mReady = true;
    RK_DIAG("VkScene") << "resident alpha casters: ready (" << kAlphaRowCapacity << " rows, an index pool of " << kAlphaPoolIndices << " indices)" << LL_ENDL;
    return true;
}

void alpha_res_reclaim(U64 frame)
{
    // <FS> device lost audit (2026-11-09): the resident rows of the shadow alpha casters carry the texture handles of their draws for as long as the object is resident (minutes). Every 120 frames each live row's
    // handles are asked of the renderer: a handle that has been released, or whose descriptor holds the view of an image destroyed lately, is a row that would sample the placeholder or freed memory.
    // (RK_VK_ROWAUDIT=1 turns it on: it asked the context's destroyed-view ring (a linear search of 16 thousand entries) for every handle of every row, a few hundred milliseconds to seconds a time
    // while a world loads; the race it looked for is fixed, see Renderer::handleSet)
    static const bool row_audit = getenv("RK_VK_ROWAUDIT") != nullptr;
    if (row_audit && sAR.mReady && frame % 120 == 0)
    {
        U32 rows = 0, released = 0, destroyed = 0, shown = 0;
        Renderer& rr = Renderer::instance();
        for (size_t i = 0; i < sAR.mRows.size(); ++i)
        {
            const AlphaRow& row = sAR.mRows[i];
            if (!row.mCount)
            {
                continue;
            }
            ++rows;
            for (U32 k = 0; k < 4; ++k)
            {
                const U32 h = (row.mSlots[k >> 1] >> ((k & 1) * 16)) & 0xFFFFu;
                if (!h)
                {
                    continue;
                }
                ++shown;
                const U32 code = rr.auditHandleState(0, h);
                if (code == 1) ++released;
                else if (code == 2) ++destroyed;
                if (code && (released + destroyed) <= 6)
                {
                    LL_WARNS("VkScene") << "resident alpha audit: row " << i << " slot " << k << " names handle " << h << (code == 1 ? ", which is released" : ", whose descriptor holds the view of an image destroyed lately")
                                        << " (row flags 0x" << std::hex << row.mFlags << std::dec << ")" << LL_ENDL;
                }
            }
        }
        static U32 audits = 0;
        if (released + destroyed || (audits++ % 10) == 0)
        {
            RK_DIAG("VkScene") << "resident alpha audit (frame " << frame << "): " << rows << " live rows, " << shown << " texture handles, " << released << " released, " << destroyed << " with a destroyed view" << LL_ENDL;
        }
    }
    Context& ctx = Context::instance();       // (GPU-LIFETIMES.md 5.2: a range or slot given up in frame r comes back when frame r is finished)
    size_t keep = 0;
    for (size_t i = 0; i < sAR.mRetiredRanges.size(); ++i)
    {
        const AlphaResState::RetiredRange r = sAR.mRetiredRanges[i];
        if (ctx.frameKnownFinished(r.mFrame))
        {
            // back to the free map, merged with its neighbours
            auto next = sAR.mFreeRanges.lower_bound(r.mFirst);
            U32 first = r.mFirst, count = r.mCount;
            if (next != sAR.mFreeRanges.begin())
            {
                auto prev = std::prev(next);
                if (prev->first + prev->second == first)
                {
                    first = prev->first;
                    count += prev->second;
                    sAR.mFreeRanges.erase(prev);
                }
            }
            if (next != sAR.mFreeRanges.end() && first + count == next->first)
            {
                count += next->second;
                sAR.mFreeRanges.erase(next);
            }
            sAR.mFreeRanges[first] = count;
        }
        else
        {
            sAR.mRetiredRanges[keep++] = r;
        }
    }
    sAR.mRetiredRanges.resize(keep);
    keep = 0;
    for (size_t i = 0; i < sAR.mRetiredSlots.size(); ++i)
    {
        if (ctx.frameKnownFinished(sAR.mRetiredSlots[i].second))
        {
            sAR.mFreeSlots.push_back(sAR.mRetiredSlots[i].first);
        }
        else
        {
            sAR.mRetiredSlots[keep++] = sAR.mRetiredSlots[i];
        }
    }
    sAR.mRetiredSlots.resize(keep);
}

U32 alpha_pool_alloc(U32 count)
{
    for (auto it = sAR.mFreeRanges.begin(); it != sAR.mFreeRanges.end(); ++it)
    {
        if (it->second >= count)
        {
            const U32 first = it->first, left = it->second - count;
            sAR.mFreeRanges.erase(it);
            if (left)
            {
                sAR.mFreeRanges[first + count] = left;
            }
            return first;
        }
    }
    return ~0u;
}

// the pins of an entry's textures: acquired for the names it holds now (a pin of a texture the scene geometry also uses is counted as theirs, so a slot change bumps the epoch that rewrites the rows)
void alpha_res_set_pins(ResFrag& f, size_t i)
{
    for (U32 t = 0; t < 4; ++t)
    {
        U32& pin = f.mAlphaPin[4 * i + t];
        U32& name = f.mAlphaPinName[4 * i + t];
        const U32 want = f.mAlpha[i].mTextures[t];
        if (pin && name == want)
        {
            continue;
        }
        if (pin)
        {
            if (sPins[pin].mGeoRefs)
            {
                --sPins[pin].mGeoRefs;
            }
            rtPinRelease(pin);
            pin = 0;
        }
        name = want;
        if (want)
        {
            pin = rtPinAcquire(want);
            if (pin)
            {
                ++sPins[pin].mGeoRefs;
            }
        }
    }
}

void alpha_res_write_row(ResFrag& f, size_t i)
{
    if (i >= f.mAlphaSlot.size() || f.mAlphaSlot[i] == ~0u)
    {
        return;
    }
    const RKVkBridge::ShadowAlphaEntry& e = f.mAlpha[i];
    AlphaRow& g = sAR.mRows[f.mAlphaSlot[i]];
    ++sAR.mVersion;
    ++sAR.mRowWrites;
    ResPair& p = f.mPairs[f.mAlphaPairOf[i]];
    if (!p.mOk || !p.mPvb || !p.mPvb->mVk.valid() || !p.mPvb->mVk.mAddress || (e.mFlags & RKVkBridge::ALPHA_RIGGED) || f.mAlphaPoolCount[i] == 0)
    {
        g.mCount = 0;
        return;
    }
    memset(&g, 0, sizeof(g));
    const U64 pa = (U64)p.mPvb->mVk.mAddress;
    g.mPositions[0] = (U32)pa;
    g.mPositions[1] = (U32)(pa >> 32);
    if (e.mFlags & RKVkBridge::ALPHA_HAS_TEXCOORD)
    {
        const U64 a = pa + e.mTexcoordOffset;
        g.mTexcoords[0] = (U32)a;
        g.mTexcoords[1] = (U32)(a >> 32);
    }
    if (e.mFlags & RKVkBridge::ALPHA_HAS_COLOR)
    {
        const U64 a = pa + e.mColorOffset;
        g.mColors[0] = (U32)a;
        g.mColors[1] = (U32)(a >> 32);
    }
    g.mFirst = f.mAlphaPoolFirst[i];
    g.mModel = e.mMatrix;
    g.mFlags = e.mFlags;
    U32 slot[4] = {};
    for (U32 t = 0; t < 4; ++t)
    {
        const U32 pin = f.mAlphaPin[4 * i + t];
        slot[t] = pin && pin < sPins.size() ? sPins[pin].mSlot : 0u;
    }
    g.mSlots[0] = slot[0] | (slot[1] << 16);
    g.mSlots[1] = slot[2] | (slot[3] << 16);
    g.mCutoff = e.mCutoff;
    g.mCount = e.mIndexCount;           // last: a count of 0 is a culled row
}
} // namespace

static U64 sAlphaRowCauses[3] = {};         // row writes by cause: a pair's buffers changed, a pin's slot changed (all rows of the fragment), a texture event (kind 19)
static void alpha_res_rows_pair(ResFrag& f, size_t pair_index)
{
    if (!f.mAlphaRes)
    {
        return;
    }
    ++sAlphaRowCauses[0];
    for (size_t i = 0; i < f.mAlpha.size(); ++i)
    {
        if (f.mAlphaPairOf[i] == pair_index)
        {
            alpha_res_write_row(f, i);
        }
    }
}

static void alpha_res_rows_all(ResFrag& f)
{
    ++sAlphaRowCauses[1];
    f.mAlphaPinEpoch = sGeoPinEpoch;
    for (size_t i = 0; i < f.mAlpha.size() && i < f.mAlphaSlot.size(); ++i)
    {
        alpha_res_write_row(f, i);
    }
}

// kind 19 changed the names or the readiness of an entry's textures
static void alpha_res_entry_changed(ResFrag& f, size_t index)
{
    if (!f.mAlphaRes || index >= f.mAlphaSlot.size())
    {
        return;
    }
    ++sAlphaRowCauses[2];
    alpha_res_set_pins(f, index);
    alpha_res_write_row(f, index);
}

static void alpha_res_release_frag(ResFrag& f)
{
    if (!f.mAlphaRes)
    {
        return;
    }
    const U64 frame = Context::instance().getFrameNumber();
    ++sAR.mVersion;
    for (size_t i = 0; i < f.mAlphaSlot.size(); ++i)
    {
        if (f.mAlphaSlot[i] != ~0u)
        {
            sAR.mRows[f.mAlphaSlot[i]].mCount = 0;
            sAR.mRetiredSlots.push_back({ f.mAlphaSlot[i], frame });
        }
        if (f.mAlphaPoolCount[i])
        {
            sAR.mRetiredRanges.push_back({ f.mAlphaPoolFirst[i], f.mAlphaPoolCount[i], frame });
        }
        for (U32 t = 0; t < 4; ++t)
        {
            U32& pin = f.mAlphaPin[4 * i + t];
            if (pin)
            {
                if (sPins[pin].mGeoRefs)
                {
                    --sPins[pin].mGeoRefs;
                }
                rtPinRelease(pin);
                pin = 0;
            }
        }
    }
    f.mAlphaSlot.clear();
    f.mAlphaPoolFirst.clear();
    f.mAlphaPoolCount.clear();
    f.mAlphaPin.clear();
    f.mAlphaPinName.clear();
    f.mAlphaRes = false;
}

// kind 38: the indices of a fragment's alpha entries (sent with kind 18, same order): per entry a count, then that many 16 bit indices (padded to a whole word). They are copied into the pool, the entries
// get their rows.
static void res_alpha_indices(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    // 2026-12-19: the viewer leaves the alpha entries of a fragment out of its own shadow lists once it has sent them here ("the worker draws them"). An entry that gets no row (the row table or the index pool is full,
    // no 16 bit indices to copy, or this record does not fit the fragment) was drawn by nobody then: shadows of trees and other cut-outs missing for good (the warnings below said "drawn the old way", which was not so),
    // and so were all of the fragment's entries in the frames before this packet was handled. The answer for the fragment (every entry has its row, or not) goes to the viewer
    // (RKVkBridge::alphaResResult) and only "every entry has its row" makes the viewer leave the entries out: until then, and for a fragment with an entry that has none, the viewer names them itself.
    auto found = sRes.mFrags.find(h.mFragment);
    if (found == sRes.mFrags.end() || !alpha_res_init())
    {
        RKVkBridge::alphaResResult(h.mFragment, false);
        return;
    }
    ResFrag& f = found->second;
    if (h.mEntries != f.mAlpha.size())
    {
        RKVkBridge::alphaResResult(h.mFragment, false);
        return;
    }
    bool complete = true;
    alpha_res_release_frag(f);
    alpha_res_reclaim(Context::instance().getFrameNumber());
    const size_t n = f.mAlpha.size();
    f.mAlphaSlot.assign(n, ~0u);
    f.mAlphaPoolFirst.assign(n, 0);
    f.mAlphaPoolCount.assign(n, 0);
    f.mAlphaPin.assign(4 * n, 0);
    f.mAlphaPinName.assign(4 * n, 0);
    f.mAlphaRes = true;
    const U32* cursor = (const U32*)blob;
    for (size_t i = 0; i < n; ++i)
    {
        const U32 count = *cursor++;
        const U16* indices = (const U16*)cursor;
        cursor += (count + 1) / 2;
        U32 slot;
        if (!sAR.mFreeSlots.empty())
        {
            slot = sAR.mFreeSlots.back();
            sAR.mFreeSlots.pop_back();
        }
        else if (sAR.mHigh < kAlphaRowCapacity)
        {
            slot = sAR.mHigh++;
        }
        else
        {
            complete = false;
            if (++sAR.mRowsFull == 1 || sAR.mRowsFull % 1000 == 0)
            {
                LL_WARNS("VkScene") << "resident alpha casters: the row table is full (" << kAlphaRowCapacity << "), " << sAR.mRowsFull << " entries so far without a row: the viewer names them itself" << LL_ENDL;
            }
            continue;
        }
        const U32 first = count ? alpha_pool_alloc(count) : ~0u;
        if (count == 0 || first == ~0u)
        {
            if (count)
            {
                complete = false;
                if (++sAR.mPoolFull == 1 || sAR.mPoolFull % 1000 == 0)
                {
                    LL_WARNS("VkScene") << "resident alpha casters: the index pool is full (" << kAlphaPoolIndices << " indices), " << sAR.mPoolFull << " entries so far without a range: the viewer names them itself" << LL_ENDL;
                }
            }
            else if (f.mAlpha[i].mIndexCount != 0)
            {
                complete = false;       // (the viewer found no 16 bit indices to send for an entry that has some)
            }
            sAR.mRows[slot].mCount = 0;
            sAR.mRetiredSlots.push_back({ slot, Context::instance().getFrameNumber() });
            continue;
        }
        memcpy(sAR.mPoolPtr + first, indices, (size_t)count * sizeof(U16));
        f.mAlphaSlot[i] = slot;
        f.mAlphaPoolFirst[i] = first;
        f.mAlphaPoolCount[i] = count;
        sAR.mRows[slot].mCount = 0;
        memcpy(sAR.mBounds.data() + 4 * (size_t)slot, f.mBounds, 4 * sizeof(F32));
        alpha_res_set_pins(f, i);
    }
    for (size_t k = 0; k < f.mPairs.size(); ++k)
    {
        res_pair_check(f.mPairs[k]);
    }
    alpha_res_rows_all(f);
    RKVkBridge::alphaResResult(h.mFragment, complete);
}

namespace
{
const char* kAlphaCullShader = R"GLSL(#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
layout(local_size_x = 64) in;
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer Table { uint t[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Bounds { vec4 b[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Models { mat4 m[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Params { vec4 planes[6]; uint count; uint planeCount; uint compact; };
layout(buffer_reference, std430, buffer_reference_align = 4) buffer Cmds { uint n; uint pad0; uint pad1; uint pad2; uint c[]; };
layout(push_constant) uniform PC { uvec2 table; uvec2 bounds; uvec2 models; uvec2 params; uvec2 cmds; } pc;
void main()
{
    Params p = Params(pc.params);
    uint i = gl_GlobalInvocationID.x;
    if (i >= p.count) return;
    Table tb = Table(pc.table);
    Bounds bd = Bounds(pc.bounds);
    Models md = Models(pc.models);
    Cmds cm = Cmds(pc.cmds);
    uint first = tb.t[i * 20u + 8u];
    uint count = tb.t[i * 20u + 9u];
    uint model = tb.t[i * 20u + 10u];
    bool visible = count != 0u;
    if (visible)
    {
        vec4 b = bd.b[i];
        vec3 c = (md.m[model] * vec4(b.xyz, 1.0)).xyz;
        for (uint k = 0u; k < p.planeCount; ++k)
        {
            if (dot(p.planes[k].xyz, c) + p.planes[k].w < -b.w) { visible = false; break; }
        }
    }
    if (p.compact != 0u)
    {
        if (visible)
        {
            uint s = atomicAdd(cm.n, 1u);
            cm.c[s * 5u + 0u] = count;
            cm.c[s * 5u + 1u] = 1u;
            cm.c[s * 5u + 2u] = first;
            cm.c[s * 5u + 3u] = 0u;
            cm.c[s * 5u + 4u] = i;
        }
        return;
    }
    cm.c[i * 5u + 0u] = visible ? count : 0u;
    cm.c[i * 5u + 1u] = visible ? 1u : 0u;
    cm.c[i * 5u + 2u] = first;
    cm.c[i * 5u + 3u] = 0u;
    cm.c[i * 5u + 4u] = i;
}
)GLSL";
struct AlphaCullPipe { VkShaderModule mModule = VK_NULL_HANDLE; VkPipelineLayout mLayout = VK_NULL_HANDLE; VkPipeline mPipe = VK_NULL_HANDLE; bool mTried = false; } sAlphaCullPipe;

bool alpha_cull_pipeline()
{
    if (sAlphaCullPipe.mPipe != VK_NULL_HANDLE)
    {
        return true;
    }
    if (sAlphaCullPipe.mTried)
    {
        return false;
    }
    sAlphaCullPipe.mTried = true;
    static const bool glslang_ready = glslang::InitializeProcess();
    if (!glslang_ready)
    {
        return false;
    }
    glslang::TShader shader(EShLangCompute);
    const char* strings[1] = { kAlphaCullShader };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, EShLangCompute, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, ECoreProfile, false, false, msgs))
    {
        LL_WARNS("VkScene") << "resident alpha cull: compile failed: " << shader.getInfoLog() << LL_ENDL;
        return false;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(msgs))
    {
        LL_WARNS("VkScene") << "resident alpha cull: link failed: " << program.getInfoLog() << LL_ENDL;
        return false;
    }
    std::vector<unsigned int> spirv;
    spv::SpvBuildLogger logger;
    glslang::SpvOptions options;
    options.validate = false;
    glslang::GlslangToSpv(*program.getIntermediate(EShLangCompute), spirv, &logger, &options);
    if (spirv.empty())
    {
        LL_WARNS("VkScene") << "resident alpha cull: no SPIR-V: " << logger.getAllMessages() << LL_ENDL;
        return false;
    }
    VkDevice dev = Context::instance().getDevice();
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = spirv.size() * sizeof(unsigned int);
    mi.pCode = spirv.data();
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 40 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pcr;
    if (vkCreateShaderModule(dev, &mi, nullptr, &sAlphaCullPipe.mModule) != VK_SUCCESS || vkCreatePipelineLayout(dev, &li, nullptr, &sAlphaCullPipe.mLayout) != VK_SUCCESS)
    {
        return false;
    }
    VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    pi.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pi.stage.module = sAlphaCullPipe.mModule;
    pi.stage.pName = "main";
    pi.layout = sAlphaCullPipe.mLayout;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &sAlphaCullPipe.mPipe) != VK_SUCCESS)
    {
        sAlphaCullPipe.mPipe = VK_NULL_HANDLE;
        return false;
    }
    RK_DIAG("VkScene") << "resident alpha cull pipeline ready" << LL_ENDL;
    return true;
}
} // namespace

void on_shadow_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob);
// kind 37: cull the resident alpha rows against the pass's planes on the GPU, then draw the survivors with one indirect indexed draw from the index pool (the packet program of kind 1 is bound by the viewer)
static void alpha_res_draw(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!sAR.mReady || sAR.mHigh == 0 || !alpha_cull_pipeline())
    {
        return;
    }
    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (!program || !program->isValid() || program->packetUniforms().mTable == ~0u)
    {
        ++sStats.mNoProgram;
        return;
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    res_refresh(frame_now);
    alpha_res_reclaim(frame_now);
    const U32 n = sAR.mHigh;
    Renderer::ScratchAlloc params = r.allocVertexScratch(112);
    Renderer::ScratchAlloc commands = r.allocVertexScratch(16ull + 20ull * n);       // (a 16 byte header with the count of the visible draws, then the commands)
    if (!params.mPtr || !commands.mPtr || !params.mAddress || !commands.mAddress)
    {
        return;
    }
    if (sAR.mCopyFrame != frame_now || sAR.mCopyVersion != sAR.mVersion || sAR.mCopyN != n || !sAR.mCopyRows.mPtr)
    {
        Renderer::ScratchAlloc rows = r.allocVertexScratch(sizeof(AlphaRow) * (size_t)n);
        Renderer::ScratchAlloc bounds = r.allocVertexScratch(16ull * n);
        if (!rows.mPtr || !bounds.mPtr || !rows.mAddress || !bounds.mAddress)
        {
            return;
        }
        memcpy(rows.mPtr, sAR.mRows.data(), sizeof(AlphaRow) * (size_t)n);
        memcpy(bounds.mPtr, sAR.mBounds.data(), 16ull * n);
        sAR.mCopyRows = rows; sAR.mCopyBounds = bounds;
        sAR.mCopyFrame = frame_now; sAR.mCopyVersion = sAR.mVersion; sAR.mCopyN = n;
    }
    if (sAR.mMatFrame != frame_now || sAR.mMatVersion != sRes.mVersion || !sAR.mCopyMatrices.mPtr)
    {
        Renderer::ScratchAlloc m = r.allocVertexScratch(64ull * kResMatrixSlots);
        if (!m.mPtr || !m.mAddress)
        {
            return;
        }
        memcpy(m.mPtr, sRes.mM, 64ull * kResMatrixSlots);
        sAR.mCopyMatrices = m;
        sAR.mMatFrame = frame_now; sAR.mMatVersion = sRes.mVersion;
    }
    memcpy(params.mPtr, blob, 96);
    ((U32*)params.mPtr)[24] = n;
    ((U32*)params.mPtr)[25] = 4u;       // the four sides of the frustum
    // J2 shader pass: the cull appends the visible draws and the pass draws that many (vkCmdDraw*IndirectCount) instead of every row with the culled ones zero sized (a row costs about 8 ns of front end even empty).
    // rt-debug.txt residentcompact=0: the old way, every row (temporary switch, delete after a week of use)
    static WorkerDebugKey compact_key = { "residentcompact", 1, {} };
    const bool compact = Context::instance().getCaps().mDrawIndirectCount && worker_debug_key(compact_key) != 0;
    memset(commands.mPtr, 0, 16);
    ((U32*)params.mPtr)[26] = compact ? 1u : 0u;
    const U64 ta = (U64)sAR.mCopyRows.mAddress, ba = (U64)sAR.mCopyBounds.mAddress, ma = (U64)sAR.mCopyMatrices.mAddress, pa = (U64)params.mAddress, ca = (U64)commands.mAddress;
    const U32 push[10] = { (U32)ta, (U32)(ta >> 32), (U32)ba, (U32)(ba >> 32), (U32)ma, (U32)(ma >> 32), (U32)pa, (U32)(pa >> 32), (U32)ca, (U32)(ca >> 32) };
    r.recordExternal({}, [&](VkCommandBuffer cmd) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sAlphaCullPipe.mPipe);
        vkCmdPushConstants(cmd, sAlphaCullPipe.mLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        vkCmdDispatch(cmd, (n + 63) / 64, 1, 1);
        VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        mb.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    });

    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache;
    VertexInput& vi = vi_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used_cache.clear();
    const S32 table_words[2] = { (S32)(U32)ta, (S32)(U32)(ta >> 32) };
    const S32 models_words[2] = { (S32)(U32)ma, (S32)(U32)(ma >> 32) };
    {
        const Program::PacketUniforms& pu = program->packetUniforms();       // (the indices are found once for the program: no lookup by name for each record)
        if (pu.mTable != ~0u)
        {
            program->setFloatsAt(pu.mTable, reinterpret_cast<const F32*>(table_words), 2, 1);
        }
        if (pu.mModels != ~0u)
        {
            program->setFloatsAt(pu.mModels, reinterpret_cast<const F32*>(models_words), 2, 1);
        }
    }
    program->setMatrices("rk_view_proj", h.mViewProj, 4, 4, 1);
    program->setFloats("rk_target_width", &h.mTargetWidth, 1);
    if (program->hasUniform("shadow_alpha_indexed"))
    {
        const S32 flag = 1;
        program->setInts("shadow_alpha_indexed", &flag, 1);
    }
    if (!prepare_draw(vi, used_cache))
    {
        return;
    }
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLES));
    r.bindlessFlush();
    r.setIndexBuffer(sAR.mPool.mBuffer, 0, VK_INDEX_TYPE_UINT16);
    if (r.drawPacketsIndexed(nullptr, n, commands.mBuffer, commands.mOffset + 16, compact ? commands.mBuffer : VK_NULL_HANDLE, commands.mOffset))
    {
        sDraws += n;
        sDrawsTotal += n;
    }
    ++sAR.mPasses;
    sAR.mDrawnRows += n;
    if (sAR.mPasses - sAR.mReport >= 2400)
    {
        sAR.mReport = sAR.mPasses;
        RK_DIAG("VkScene") << "resident alpha casters: " << n << " rows, " << sAR.mPasses << " passes drawn, row writes " << sAR.mRowWrites << " (calls: pair " << sAlphaRowCauses[0] << ", pin epoch " << sAlphaRowCauses[1]
            << ", texture event " << sAlphaRowCauses[2] << "), pool full " << sAR.mPoolFull << ", rows full " << sAR.mRowsFull << LL_ENDL;
    }
}

namespace
{
const char* kCullShader = R"GLSL(#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
layout(local_size_x = 64) in;
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer Table { uint t[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Bounds { vec4 b[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Models { mat4 m[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Params { vec4 planes[6]; uint count; uint planeCount; uint compact; };
layout(buffer_reference, std430, buffer_reference_align = 4) buffer Cmds { uint n; uint pad0; uint pad1; uint pad2; uint c[]; };
layout(push_constant) uniform PC { uvec2 table; uvec2 bounds; uvec2 models; uvec2 params; uvec2 cmds; } pc;
void main()
{
    Params p = Params(pc.params);
    uint i = gl_GlobalInvocationID.x;
    if (i >= p.count) return;
    Table tb = Table(pc.table);
    Bounds bd = Bounds(pc.bounds);
    Models md = Models(pc.models);
    Cmds cm = Cmds(pc.cmds);
    uint count = tb.t[i * 8u + 5u];
    uint model = tb.t[i * 8u + 6u];
    bool visible = count != 0u;
    if (visible)
    {
        vec4 b = bd.b[i];
        vec3 c = (md.m[model] * vec4(b.xyz, 1.0)).xyz;
        for (uint k = 0u; k < p.planeCount; ++k)
        {
            if (dot(p.planes[k].xyz, c) + p.planes[k].w < -b.w) { visible = false; break; }
        }
    }
    if (p.compact != 0u)
    {
        // the visible draws are appended and the header word counts them (vkCmdDrawIndirectCount reads it): a culled row costs no draw
        if (visible)
        {
            uint s = atomicAdd(cm.n, 1u);
            cm.c[s * 4u + 0u] = count;
            cm.c[s * 4u + 1u] = 1u;
            cm.c[s * 4u + 2u] = 0u;
            cm.c[s * 4u + 3u] = i;
        }
        return;
    }
    cm.c[i * 4u + 0u] = visible ? count : 0u;
    cm.c[i * 4u + 1u] = visible ? 1u : 0u;
    cm.c[i * 4u + 2u] = 0u;
    cm.c[i * 4u + 3u] = i;
}
)GLSL";
struct CullPipe { VkShaderModule mModule = VK_NULL_HANDLE; VkPipelineLayout mLayout = VK_NULL_HANDLE; VkPipeline mPipe = VK_NULL_HANDLE; bool mTried = false; } sCullPipe;
CullPipe sCullIndexedPipe;
// <FS> the same test, writing indexed draws: one list and one count for each arena block (the block is the index buffer of its draws)
const char* kCullIndexedShader = R"GLSL(#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
layout(local_size_x = 64) in;
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer Table { uint t[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Bounds { vec4 b[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Models { mat4 m[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Params { vec4 planes[6]; uint count; uint planeCount; uint compact; uint pad; uint base[64]; };
layout(buffer_reference, std430, buffer_reference_align = 4) buffer Cmds { uint n[64]; uint c[]; };
layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer Infos { uvec2 i[]; };
layout(push_constant) uniform PC { uvec2 table; uvec2 bounds; uvec2 models; uvec2 params; uvec2 cmds; uvec2 infos; } pc;
void main()
{
    Params p = Params(pc.params);
    uint i = gl_GlobalInvocationID.x;
    if (i >= p.count) return;
    Table tb = Table(pc.table);
    uint count = tb.t[i * 8u + 5u];
    uint model = tb.t[i * 8u + 6u];
    if (count == 0u) return;
    vec4 b = Bounds(pc.bounds).b[i];
    vec3 c = (Models(pc.models).m[model] * vec4(b.xyz, 1.0)).xyz;
    for (uint k = 0u; k < p.planeCount; ++k)
    {
        if (dot(p.planes[k].xyz, c) + p.planes[k].w < -b.w) return;
    }
    const uvec2 info = Infos(pc.infos).i[i];       // the first index in its block, the block
    if (info.y >= 64u) return;
    Cmds cm = Cmds(pc.cmds);
    const uint at = (p.base[info.y] + atomicAdd(cm.n[info.y], 1u)) * 5u;
    cm.c[at + 0u] = count;
    cm.c[at + 1u] = 1u;
    cm.c[at + 2u] = info.x;
    cm.c[at + 3u] = 1u << 30;      // the vertex offset: shadow.vert takes the index from the vertex number
    cm.c[at + 4u] = i;
}
)GLSL";
}

static bool res_cull_pipeline()
{
    if (sCullPipe.mPipe != VK_NULL_HANDLE)
    {
        return true;
    }
    if (sCullPipe.mTried)
    {
        return false;
    }
    sCullPipe.mTried = true;
    static const bool glslang_ready = glslang::InitializeProcess();
    if (!glslang_ready)
    {
        return false;
    }
    glslang::TShader shader(EShLangCompute);
    const char* strings[1] = { kCullShader };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, EShLangCompute, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, ECoreProfile, false, false, msgs))
    {
        LL_WARNS("VkScene") << "resident cull: compile failed: " << shader.getInfoLog() << LL_ENDL;
        return false;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(msgs))
    {
        LL_WARNS("VkScene") << "resident cull: link failed: " << program.getInfoLog() << LL_ENDL;
        return false;
    }
    std::vector<unsigned int> spirv;
    spv::SpvBuildLogger logger;
    glslang::SpvOptions options;
    options.validate = false;
    glslang::GlslangToSpv(*program.getIntermediate(EShLangCompute), spirv, &logger, &options);
    if (spirv.empty())
    {
        LL_WARNS("VkScene") << "resident cull: no SPIR-V: " << logger.getAllMessages() << LL_ENDL;
        return false;
    }
    VkDevice dev = Context::instance().getDevice();
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = spirv.size() * sizeof(unsigned int);
    mi.pCode = spirv.data();
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 40 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pcr;
    if (vkCreateShaderModule(dev, &mi, nullptr, &sCullPipe.mModule) != VK_SUCCESS || vkCreatePipelineLayout(dev, &li, nullptr, &sCullPipe.mLayout) != VK_SUCCESS)
    {
        return false;
    }
    VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    pi.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pi.stage.module = sCullPipe.mModule;
    pi.stage.pName = "main";
    pi.layout = sCullPipe.mLayout;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &sCullPipe.mPipe) != VK_SUCCESS)
    {
        sCullPipe.mPipe = VK_NULL_HANDLE;
        return false;
    }
    RK_DIAG("VkScene") << "resident cull pipeline ready" << LL_ENDL;
    return true;
}

static bool res_cull_indexed_pipeline()
{
    CullPipe& s = sCullIndexedPipe;
    if (s.mPipe != VK_NULL_HANDLE)
    {
        return true;
    }
    if (s.mTried)
    {
        return false;
    }
    s.mTried = true;
    static const bool glslang_ready = glslang::InitializeProcess();
    if (!glslang_ready)
    {
        return false;
    }
    glslang::TShader shader(EShLangCompute);
    const char* strings[1] = { kCullIndexedShader };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, EShLangCompute, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    glslang::TProgram program;
    if (!shader.parse(GetDefaultResources(), 450, ECoreProfile, false, false, msgs))
    {
        LL_WARNS("VkScene") << "indexed resident cull: compile failed: " << shader.getInfoLog() << LL_ENDL;
        return false;
    }
    program.addShader(&shader);
    if (!program.link(msgs))
    {
        LL_WARNS("VkScene") << "indexed resident cull: link failed: " << program.getInfoLog() << LL_ENDL;
        return false;
    }
    std::vector<unsigned int> spirv;
    spv::SpvBuildLogger logger;
    glslang::SpvOptions options;
    options.validate = false;
    glslang::GlslangToSpv(*program.getIntermediate(EShLangCompute), spirv, &logger, &options);
    if (spirv.empty())
    {
        return false;
    }
    VkDevice dev = Context::instance().getDevice();
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = spirv.size() * sizeof(unsigned int);
    mi.pCode = spirv.data();
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 48 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pcr;
    if (vkCreateShaderModule(dev, &mi, nullptr, &s.mModule) != VK_SUCCESS || vkCreatePipelineLayout(dev, &li, nullptr, &s.mLayout) != VK_SUCCESS)
    {
        return false;
    }
    VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    pi.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pi.stage.module = s.mModule;
    pi.stage.pName = "main";
    pi.layout = s.mLayout;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &s.mPipe) != VK_SUCCESS)
    {
        s.mPipe = VK_NULL_HANDLE;
        return false;
    }
    RK_DIAG("VkScene") << "indexed resident cull pipeline ready" << LL_ENDL;
    return true;
}

// kind 17 (ray shadows): the casters of a cascade pass for the ray scene, from the resident fragments: the same frustum test as the GPU cull, on the CPU, per fragment (its entries share its bounds)
static void res_note(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!Rt::active() || !sRes.mReady || sRes.mFrags.empty())
    {
        return;
    }
    static const bool range = getenv("RK_VK_SCENE_RAYRANGE") && getenv("RK_VK_SCENE_RAYRANGE")[0] == '1';
    if (range)
    {
        // membership by residency: the pass only tells where its frustum is; which fragments are in the scene is decided once a frame, before the scene call (res_ray_membership)
        if (h.mPass < 4)
        {
            memcpy(sRes.mPlanes[h.mPass], blob, 24 * sizeof(F32));
            sRes.mPlaneMask |= 1u << h.mPass;
        }
        return;
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    res_refresh(frame_now);
    const F32* planes = (const F32*)blob;
    static U64 passes = 0, noted = 0, fragments_in = 0;
    static U64 ns_refresh = 0, ns_sweep = 0, ns_notes = 0;
    static const bool timed = getenv("RK_VK_SCENE_TIMES") != nullptr;
    const auto t_start = std::chrono::steady_clock::now();
    for (const ResCullItem& item : sRes.mCull)
    {
        // the sphere: the centre is in region space, add the region matrix translation
        const F32* m0 = item.mSlot ? sRes.mMatrixCpu.data() + 16 * (size_t)item.mSlot : nullptr;
        const F32 c[3] = { item.mC[0] + (m0 ? m0[12] : 0.f), item.mC[1] + (m0 ? m0[13] : 0.f), item.mC[2] + (m0 ? m0[14] : 0.f) };
        bool inside = true;
        for (U32 p = 0; p < 4 && inside; ++p)
        {
            inside = planes[4 * p] * c[0] + planes[4 * p + 1] * c[1] + planes[4 * p + 2] * c[2] + planes[4 * p + 3] >= -item.mR;
        }
        if (!inside)
        {
            continue;
        }
        ResFrag& f = *item.mFrag;
        ++fragments_in;
        for (size_t i = 0; i < f.mEntries.size(); ++i)
        {
            ResPair& pair = f.mPairs[f.mPairOf[i]];
            if (!pair.mOk)
            {
                continue;
            }
            const RKVkBridge::ShadowPacketEntry& e = f.mEntries[i];
            note_rt_caster(h.mPass, e.mVertexBuffer, e.mIndexBuffer, *pair.mPvb, *pair.mPib, e.mFirstIndex, e.mIndexCount, e.mMatrixId, 0, e.mMatrix ? sRes.mMatrixCpu.data() + 16 * (size_t)e.mMatrix : nullptr, nullptr);
            ++noted;
        }
    }
    if (timed)
    {
        ns_notes += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_start).count();
    }
    if (++passes % 600 == 0 && timed)
    {
        RK_DIAG("VkScene") << "resident ray notes, worker time per pass: sweep + notes " << (double)ns_notes / 1000.0 / passes << " us, refresh " << (double)sRes.mRefreshNs / 1000.0 / passes << " us (once a frame)" << LL_ENDL;
    }
    if (passes % 2400 == 0)
    {
        RK_DIAG("VkScene") << "resident ray notes: " << passes << " passes, " << noted << " casters named, " << fragments_in << " fragments inside the frustum" << LL_ENDL;
    }
}

// S2 stage 2 (RK_VK_SCENE_RAYRANGE=1): once a frame, before the scene call: a resident fragment is in the ray scene while its sphere is inside the frustum of any sun cascade pass (the planes
// each pass last named: a cascade that does not render this frame keeps its last frustum, as its cached shadow map kept its casters). Only the fragments that change sides are touched
// (their groups are held or released); the groups of unchanged fragments are not named at all. Changes of what a held fragment was made from arrive as events: a buffer it reads changed (the
// worker's write sites log its name), or a region matrix changed value (a region shift).
static void res_ray_membership(U64 frame)
{
    static const bool range = getenv("RK_VK_SCENE_RAYRANGE") && getenv("RK_VK_SCENE_RAYRANGE")[0] == '1';
    static U64 last = ~0ull;
    if (!range || !Rt::active() || !sRes.mReady || last == frame)
    {
        return;
    }
    last = frame;
    const auto t0 = std::chrono::steady_clock::now();
    res_reclaim(frame);
    const U32 mask = sRes.mPlaneMask;
    U64 held = 0;
    for (ResCullItem& item : sRes.mCull)
    {
        bool inside = false;
        if (mask)
        {
            const F32* m0 = item.mSlot ? sRes.mMatrixCpu.data() + 16 * (size_t)item.mSlot : nullptr;
            const F32 c[3] = { item.mC[0] + (m0 ? m0[12] : 0.f), item.mC[1] + (m0 ? m0[13] : 0.f), item.mC[2] + (m0 ? m0[14] : 0.f) };
            for (U32 pass = 0; pass < 4 && !inside; ++pass)
            {
                if (!(mask & (1u << pass)))
                {
                    continue;
                }
                const F32* planes = sRes.mPlanes[pass];
                bool in = true;
                for (U32 p = 0; p < 4 && in; ++p)
                {
                    in = planes[4 * p] * c[0] + planes[4 * p + 1] * c[1] + planes[4 * p + 2] * c[2] + planes[4 * p + 3] >= -item.mR;
                }
                inside = in;
            }
        }
        if (inside && !item.mHeld)
        {
            if (res_enter(*item.mFrag))
            {
                item.mHeld = true;
                ++sRes.mEntered;
            }
        }
        else if (!inside && item.mHeld)
        {
            res_leave(*item.mFrag);
            item.mHeld = false;
            ++sRes.mLeft;
        }
        held += item.mHeld ? 1 : 0;
    }
    sRes.mHeldNow = held;
    // the alpha entries of held fragments that became ready while their buffers were not usable (res_tex_update): held as soon as the buffers are
    if (!sResAlphaRetry.empty())
    {
        static U64 retried = 0;
        std::vector<std::pair<U32, size_t>> keep;
        for (const std::pair<U32, size_t>& r : sResAlphaRetry)
        {
            auto fit = sRes.mFrags.find(r.first);
            if (fit == sRes.mFrags.end())
            {
                continue;
            }
            ResFrag& f = fit->second;
            if (r.second >= f.mAlpha.size() || f.mAlphaHeld[r.second] || (f.mAlpha[r.second].mFlags & RKVkBridge::ALPHA_NOT_READY) || !f.mInCull || !sRes.mCull[f.mCullIndex].mHeld)
            {
                continue;       // held already, not wanted any more, or the fragment is out of range (res_enter holds it when it comes back)
            }
            if (res_pair_ready(f.mPairs[f.mAlphaPairOf[r.second]]))
            {
                res_alpha_hold(f, r.second);
                if (++retried <= 20 || retried % 1000 == 0)
                {
                    RK_DIAG("VkScene") << "an alpha entry of a held fragment was held late, when its buffers became usable (" << retried << " so far)" << LL_ENDL;
                }
            }
            else
            {
                keep.push_back(r);
            }
        }
        sResAlphaRetry.swap(keep);
    }
    // the alpha test reads the vertex data of a held alpha caster while the lighting traces, and the hit shading that of a held opaque caster with a material: its buffers count as in use this frame
    // (a CPU rewrite of a host-written range renames it first)
    const bool materials = Rt::materialsOn();
    for (const ResCullItem& item : sRes.mCull)
    {
        if (item.mHeld && (item.mHasAlpha || (materials && item.mHasMaterial)))
        {
            for (ResPair& p : item.mFrag->mPairs)
            {
                if (res_pair_buffers(p))        // (the cached pointers of a pair are only used once they are known to be current)
                {
                    p.mPvb->mLastUseFrame = frame;
                    p.mPib->mLastUseFrame = frame;
                }
            }
        }
    }
    // events: a buffer a held fragment reads changed (its group's buffer info and ranges are made again by a full note)
    if (!sResChanged.empty())
    {
        std::sort(sResChanged.begin(), sResChanged.end());
        sResChanged.erase(std::unique(sResChanged.begin(), sResChanged.end()), sResChanged.end());
        sRes.mEvBufNames += sResChanged.size();
        for (U32 name : sResChanged)
        {
            auto range_it = sResPairByName.equal_range(name);
            for (auto it = range_it.first; it != range_it.second; ++it)
            {
                ResPair* p = it->second;
                ResFrag* f = p->mFrag;
                if (!f || !f->mInCull || !sRes.mCull[f->mCullIndex].mHeld || !res_pair_ready(*p))
                {
                    continue;
                }
                // a changed buffer refreshes the buffer info of the groups its entries belong to: the entries that share a group need one note, not one each
                static const bool dedupe = !(getenv("RK_VK_SCENE_EVDEDUPE") && getenv("RK_VK_SCENE_EVDEDUPE")[0] == '0');
                void* noted[8];
                size_t noted_count = 0;
                auto already = [&](void* group) -> bool
                {
                    for (size_t k = 0; dedupe && k < noted_count; ++k)
                    {
                        if (noted[k] == group)
                        {
                            return true;
                        }
                    }
                    return false;
                };
                for (size_t i = 0; i < f->mEntries.size(); ++i)
                {
                    if (f->mPairOf[i] == p->mIndex)
                    {
                        if (f->mRefs[i].mGroup && already(f->mRefs[i].mGroup))
                        {
                            continue;
                        }
                        res_full_note(*f, i);
                        ++sRes.mEventNotes;
                        ++sRes.mEvBufNotes;
                        if (noted_count < 8) { noted[noted_count++] = f->mRefs[i].mGroup; }
                    }
                }
                for (size_t i = 0; i < f->mAlpha.size(); ++i)
                {
                    if (f->mAlphaPairOf[i] == p->mIndex && f->mAlphaHeld[i])
                    {
                        if (f->mAlphaRefs[i].mGroup && already(f->mAlphaRefs[i].mGroup))
                        {
                            continue;
                        }
                        res_full_note_alpha(*f, i);
                        ++sRes.mEventNotes;
                        ++sRes.mEvBufNotes;
                        if (noted_count < 8) { noted[noted_count++] = f->mAlphaRefs[i].mGroup; }
                    }
                }
            }
        }
        sResChanged.clear();
    }
    // events: a region matrix changed value (the scene moved with a region shift): the entries that use it are named again
    bool any_matrix = false;
    for (U32 s = 1; s < 256; ++s)
    {
        any_matrix = any_matrix || sRes.mMatrixDirty[s];
    }
    if (any_matrix)
    {
        ++sRes.mEvMatFrames;
        for (ResCullItem& item : sRes.mCull)
        {
            if (!item.mHeld)
            {
                continue;
            }
            ResFrag& f = *item.mFrag;
            for (size_t i = 0; i < f.mEntries.size(); ++i)
            {
                if (f.mEntries[i].mMatrix && sRes.mMatrixDirty[f.mEntries[i].mMatrix] && res_pair_ready(f.mPairs[f.mPairOf[i]]))
                {
                    res_full_note(f, i);
                    ++sRes.mEventNotes;
                }
            }
            for (size_t i = 0; i < f.mAlpha.size(); ++i)
            {
                if (f.mAlphaHeld[i] && f.mAlpha[i].mMatrix && sRes.mMatrixDirty[f.mAlpha[i].mMatrix] && res_pair_ready(f.mPairs[f.mAlphaPairOf[i]]))
                {
                    res_full_note_alpha(f, i);
                    ++sRes.mEventNotes;
                    ++sRes.mEvMatNotes;
                }
            }
        }
        std::fill(sRes.mMatrixDirty.begin(), sRes.mMatrixDirty.end(), false);
    }
    sRes.mMembershipNs += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    if (++sRes.mMembershipFrames % 600 == 0)
    {
        RK_DIAG("VkScene") << "resident ray membership: " << sRes.mHeldNow << " of " << sRes.mCull.size() << " fragments in the scene, " << sRes.mEntered << " entered and " << sRes.mLeft << " left in total, "
            << "full notes (kind 0 / alpha): first " << sRes.mHandleFirst[0] << " / " << sRes.mHandleFirst[1] << ", group gone and made again " << sRes.mHandleReplaced[0] << " / " << sRes.mHandleReplaced[1] << ", same group " << sRes.mHandleSame[0] << " / " << sRes.mHandleSame[1] << "; " << sRes.mEventNotes << " event notes (" << sRes.mEvBufNotes << " from " << sRes.mEvBufNames << " changed buffer names; writes of watched buffers: " << sResCause[1] << " data, " << sResCause[0] << " storage made again, " << sResCause[2] << " moved, " << sRes.mEvMatNotes << " from matrix changes in " << sRes.mEvMatFrames << " frames), " << (double)sRes.mMembershipNs / 1000.0 / sRes.mMembershipFrames << " us a frame" << LL_ENDL;
    }
}

void on_shadow_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob);
// kind 16: cull the resident entries against the pass's planes on the GPU, then draw the commands it wrote with the packet program (already bound by the viewer: the same one as kind 0)
static void res_draw(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!res_init() || !res_cull_pipeline())
    {
        return;
    }
    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (!program || !program->isValid() || program->packetUniforms().mTable == ~0u)
    {
        ++sStats.mNoProgram;
        return;
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    res_refresh(frame_now);
    const U32 n = sRes.mHigh;
    if (n == 0 || sRes.mFrags.empty())
    {
        return;
    }
    // J2 shader pass: the cull appends the visible draws and the pass draws that many (vkCmdDraw*IndirectCount) instead of every row with the culled ones zero sized (a row costs about 8 ns of front end even empty).
    // rt-debug.txt residentcompact=0: the old way, every row (temporary switch, delete after a week of use)
    static WorkerDebugKey compact_key = { "residentcompact", 1, {} };
    const bool compact = Context::instance().getCaps().mDrawIndirectCount && worker_debug_key(compact_key) != 0;
    // <FS> indexed casters (RK_VK_GEO_INDEXED): every live slot's indices must be in a numbered block; each block gets a list of its own, as long as the live slots in it
    bool indexed = geo_indexed_on() && compact && program->getName() == "Deferred Shadow Pull Shader" && res_cull_indexed_pipeline();
    U32 block_rows[kShadowBlocks] = {}, block_base[kShadowBlocks] = {};
    if (geo_indexed_on() && sRes.mI.size() < 2ull * n)
    {
        sRes.mI.resize(2ull * n, ~0u);
    }
    if (indexed)
    {
        for (U32 i = 0; i < n; ++i)
        {
            if (sRes.mT[i].mCount)
            {
                const U32 block = sRes.mI[2 * i + 1];
                if (block >= kShadowBlocks)
                {
                    indexed = false;      // (one caster that cannot be drawn so: this pass goes the plain way)
                    break;
                }
                ++block_rows[block];
            }
        }
        for (U32 b = 1; b < kShadowBlocks; ++b)
        {
            block_base[b] = block_base[b - 1] + block_rows[b - 1];
        }
    }
    static_assert(kShadowBlocks == 64, "the indexed cull shader says 64");
    const U32 header_bytes = indexed ? 4u * kShadowBlocks : 16u;
    Renderer::ScratchAlloc params = r.allocVertexScratch(indexed ? 112 + 4 * kShadowBlocks : 112);
    Renderer::ScratchAlloc commands = r.allocVertexScratch(header_bytes + (indexed ? 20ull : 16ull) * n);       // (a header with the count of the visible draws, one a block when indexed, then the commands)
    if (!params.mPtr || !commands.mPtr || !params.mAddress || !commands.mAddress)
    {
        return;
    }
    // the table, the bounds and the matrices this frame's passes read: a copy of the master in the frame's own scratch, made once for as long as the master does not change (the passes of a frame
    // after the first usually find it as it was); nothing that is on the GPU from an earlier frame is written
    if (sRes.mCopyFrame != frame_now || sRes.mCopyVersion != sRes.mVersion || sRes.mCopyN != n || !sRes.mCopyT.mPtr)
    {
        Renderer::ScratchAlloc ct = r.allocVertexScratch(sizeof(ResGpu32) * (size_t)n);
        Renderer::ScratchAlloc cb = r.allocVertexScratch(16ull * n);
        Renderer::ScratchAlloc cm = r.allocVertexScratch(64ull * kResMatrixSlots);
        if (!ct.mPtr || !cb.mPtr || !cm.mPtr || !ct.mAddress || !cb.mAddress || !cm.mAddress)
        {
            return;
        }
        memcpy(ct.mPtr, sRes.mT, sizeof(ResGpu32) * (size_t)n);
        memcpy(cb.mPtr, sRes.mB, 16ull * n);
        memcpy(cm.mPtr, sRes.mM, 64ull * kResMatrixSlots);
        sRes.mCopyI = Renderer::ScratchAlloc();
        if (geo_indexed_on())
        {
            sRes.mCopyI = r.allocVertexScratch(8ull * n);
            if (sRes.mCopyI.mPtr)
            {
                memcpy(sRes.mCopyI.mPtr, sRes.mI.data(), 8ull * n);
            }
        }
        sRes.mCopyT = ct; sRes.mCopyB = cb; sRes.mCopyM = cm;
        sRes.mCopyFrame = frame_now; sRes.mCopyVersion = sRes.mVersion; sRes.mCopyN = n;
    }
    memcpy(params.mPtr, blob, 96);
    ((U32*)params.mPtr)[24] = n;
    ((U32*)params.mPtr)[25] = 4u;       // the four sides of the frustum
    indexed = indexed && sRes.mCopyI.mPtr && sRes.mCopyI.mAddress;
    memset(commands.mPtr, 0, header_bytes);
    ((U32*)params.mPtr)[26] = compact ? 1u : 0u;
    if (indexed)
    {
        ((U32*)params.mPtr)[27] = 0u;
        memcpy((U32*)params.mPtr + 28, block_base, sizeof(block_base));
    }
    const U64 ta = (U64)sRes.mCopyT.mAddress, ba = (U64)sRes.mCopyB.mAddress, ma = (U64)sRes.mCopyM.mAddress, pa = (U64)params.mAddress, ca = (U64)commands.mAddress;
    const U32 push[10] = { (U32)ta, (U32)(ta >> 32), (U32)ba, (U32)(ba >> 32), (U32)ma, (U32)(ma >> 32), (U32)pa, (U32)(pa >> 32), (U32)ca, (U32)(ca >> 32) };
    U32 ipush[12];
    memcpy(ipush, push, sizeof(push));
    ipush[10] = (U32)sRes.mCopyI.mAddress;
    ipush[11] = (U32)((U64)sRes.mCopyI.mAddress >> 32);
    r.recordExternal({}, [&](VkCommandBuffer cmd) {
        if (indexed)
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sCullIndexedPipe.mPipe);
            vkCmdPushConstants(cmd, sCullIndexedPipe.mLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ipush), ipush);
        }
        else
        {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sCullPipe.mPipe);
            vkCmdPushConstants(cmd, sCullPipe.mLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
        }
        vkCmdDispatch(cmd, (n + 63) / 64, 1, 1);
        VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        mb.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
    });

    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache;
    VertexInput& vi = vi_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used_cache.clear();
    const S32 table_words[2] = { (S32)(U32)ta, (S32)(U32)(ta >> 32) };
    const S32 models_words[2] = { (S32)(U32)ma, (S32)(U32)(ma >> 32) };
    {
        const Program::PacketUniforms& pu = program->packetUniforms();       // (the indices are found once for the program: no lookup by name for each record)
        if (pu.mTable != ~0u)
        {
            program->setFloatsAt(pu.mTable, reinterpret_cast<const F32*>(table_words), 2, 1);
        }
        if (pu.mModels != ~0u)
        {
            program->setFloatsAt(pu.mModels, reinterpret_cast<const F32*>(models_words), 2, 1);
        }
    }
    program->setMatrices("rk_view_proj", h.mViewProj, 4, 4, 1);
    if (!prepare_draw(vi, used_cache))
    {
        return;
    }
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLES));
    static U64 s_indexed = 0, s_plain = 0;
    if (indexed)
    {
        for (U32 b = 0; b < kShadowBlocks; ++b)
        {
            if (!block_rows[b])
            {
                continue;
            }
            r.setIndexBuffer(sRes.mBlocks[b], 0, VK_INDEX_TYPE_UINT16);
            if (r.drawPacketsIndexed(nullptr, block_rows[b], commands.mBuffer, commands.mOffset + header_bytes + 20ull * block_base[b], commands.mBuffer, commands.mOffset + 4ull * b))
            {
                sDraws += block_rows[b];
                sDrawsTotal += block_rows[b];
            }
        }
        ++s_indexed;
    }
    else
    {
        if (r.drawPackets(nullptr, n, commands.mBuffer, commands.mOffset + 16, compact ? commands.mBuffer : VK_NULL_HANDLE, commands.mOffset))
        {
            sDraws += n;
            sDrawsTotal += n;
        }
        ++s_plain;
    }
    if (geo_indexed_on() && rk_diag_on() && (s_indexed + s_plain) % 2400 == 0)
    {
        RK_DIAG("VkScene") << "indexed resident casters: " << s_indexed << " passes indexed, " << s_plain << " plain, " << sRes.mBlocks.size() << " index blocks" << LL_ENDL;
    }
    ++sRes.mPasses;
    sRes.mDrawn += n;
    if (sRes.mPasses - sRes.mReport >= 2400)
    {
        sRes.mReport = sRes.mPasses;
        RK_DIAG("VkScene") << "resident shadow entries: " << sRes.mFrags.size() << " fragments, " << n << " table slots (" << sRes.mFree.size() << " free, " << sRes.mRetired.size() << " retired), "
            << sRes.mUnresolved << " buffer pairs unresolved, " << sRes.mRecheck << " pair re-resolves, " << sRes.mPasses << " passes drawn, " << sRes.mOverflow << " overflows, res_refresh " << (double)sRes.mRefreshNs / 1000.0 / (double)std::max<U64>(sRes.mPasses, 1) << " us a pass (once a frame)" << LL_ENDL;
    }
}

// <FS> stage 3 of doc/vulkan/PLAN-visible-set-owner.md: the compare of the derived listed set with a kind 21 record's handles. Defined with the group table's worker code (kind 35) below, in this named namespace;
// declared here, outside the anonymous namespace that holds geo_prepare, which calls it (a declaration inside that anonymous namespace would name another function).
bool cull_derive_main_view(const RKVkBridge::ShadowPacketsHeader& h, const U8* view_blob, std::vector<U32>* own);

// <FS> S3 G2 / G3 (doc/vulkan/S3-design.md): the deferred geometry entries of the scene fragments, kept in a persistent GPU table (the 128 byte entry diffusePullV.glsl / materialPullV.glsl read), drawn
// from the list of fragments the viewer names once a frame (kind 21) and the pass it draws (kind 22). Nothing is looked at per entry per frame: a fragment is checked only when an EVENT says
// so (a buffer it reads got other storage or went, one of its textures was named otherwise by the viewer (kind 24), a pin of its textures got another bindless slot) and its entries are then
// written again, with its draw commands. The per-frame work is per listed fragment: one dirty test and a copy of its commands. The textures of the entries are PINNED slots (permanent in every
// frame's descriptor set, rtPinAcquire), so the single buffered, write-combined table never names a slot an earlier frame in flight cannot see. A buffer a fragment reads is marked used by the
// fragment's listed frame (geo_buffer_in_flight, asked by the write path), not by touching it every frame. RK_VK_SCENE_GEO_STALECHECK (default on, every 16th prepare) compares what the table
// holds against a fresh lookup and heals it, counting what the events missed.
namespace
{
const U32 kGeoCapacity = 131072;
const U32 kGeoTypes = RKVkBridge::kGeoPassTypes;
const U32 kGeoAlphaType = 2 * kGeoTypes;       // S5a: the item type of the alpha items
const U32 kGeoAlphaRiggedType = 2 * kGeoTypes + 1;       // S5d: ... of the rigged alpha items (weights and palette, indexed draws)
const U32 kPbrCapacity = 16384;                // S5c: rows of PBR values (160 bytes each) for the alpha items with a glTF material
struct PbrWire { U32 mItem; U32 mPad[3]; F32 mV[40]; };        // kind 20, after the texture names: the PBR values of the wire item mItem
struct GeoGpuG
{
    U32 mPositions[2]; U32 mNormals[2]; U32 mTexcoords[2]; U32 mColors[2]; U32 mIndices[2]; U32 mTangents[2]; U32 mTexcoords1[2]; U32 mTexcoords2[2];
    U32 mFirst, mModel, mFlags, mMapSlots;
    U32 mSlots[2];
    U32 mPad[2];
    F32 mSpecular[4];
    F32 mEnvIntensity, mCutoff, mBrightness;
    U32 mEmissiveOffset;        // S5e: the byte offset of the emissive array (alpha items; the glow draw)
    U32 mWeights[2]; U32 mPalette[2]; U32 mJoints; U32 mSkinPad[3];     // S4 B: rigged items (the viewer's per-frame binding writes the palette and the joints)
};
static_assert(sizeof(GeoGpuG) == 160, "geometry table entry");
struct GeoFrag
{
    // the fields every frame reads of every listed fragment (the listing, the counts, the copy, the alpha safety check, the pin epoch test), together: a fragment is about 1 KB and these were spread over it, a cache line each
    std::vector<RKVkBridge::GeoWire> mItems;
    std::vector<ResPair> mPairs;        // the distinct (vertex, index) buffers of its items
    std::vector<U64> mAddr;             // per pair: vertex and index buffer address as last written into the entries (the stale check reads these, never the write-combined table)
    std::vector<VkDrawIndirectCommand> mCmds;   // the draws of its usable items, sorted by pass type
    std::vector<U32> mCmdItem;                  // <FS> parallel to mCmds while they are built: the item a command draws
    std::vector<VkDrawIndexedIndirectCommand> mICmds;      // <FS> parallel to mCmds (RK_VK_GEO_INDEXED): the same draws with the hardware reading the indices
    std::vector<VkDrawIndexedIndirectCommand> mARCmds;      // S5d: the draws of its rigged alpha items (type 27), in item order: indexed, the count 0 until the viewer bound a palette this frame
    std::vector<VkDrawIndirectCommand> mACmds;  // S5a: the draws of its alpha items (type 26), in item order, one per item (count 0 when its buffers are not usable): a run names a range of them
    std::vector<VkDrawIndexedIndirectCommand> mAICmds;     // <FS> parallel to mACmds (RK_VK_GEO_INDEXED): the indexed forms
    std::vector<U8> mABlock;                    // <FS> and the number of the arena block of each (kShadowBlocks: drawn the plain way)
    // the non empty runs of mCmds, by type and side (P3: the double sided commands of a type follow its single sided ones): a fragment has about two commands, so a frame visits its runs, not 13 types x 2 sides
    struct SRun { U32 mType, mFirst, mCount; bool mDs; U32 mBlock; };      // mBlock: the number of the arena block its indices are in (kShadowBlocks: drawn the plain way)
    std::vector<SRun> mSRuns;
    std::vector<VkDrawIndexedIndirectCommand> mRCmds;
    std::vector<U32> mRItems;                   // the items that have a rigged command, in command order
    bool mDirtyPairs = true, mDirtyEntries = true;
    U64 mPinEpochSeen = ~0ull;
    U64 mListedFrame = ~0ull;           // the frame it was last listed (the buffers it reads count as in flight for the frames after)
    U64 mSafetyFrame = ~0ull;           // S5 safety: the frame an alpha record last checked its buffers against the live ones
    U32 mHandle = 0;
    U32 mMaxModel = 0;                          // the highest matrix slot its items name: the pass matrices must cover it whether or not the viewer sent that slot this frame (a fragment released by the viewer during the frame is still listed: an item must never index past the matrix scratch)
    // the rest: read when a fragment is built or its items are drawn
    std::vector<U32> mSlots;            // the table slot of each item
    std::vector<U32> mPairOf;           // each item's index into mPairs
    std::vector<U32> mTexName;          // the GL name the viewer last told for each local texture
    std::vector<U32> mPin;              // its pin (0 = none)
    std::vector<U32> mTexSlot;          // the slot the entries were last written with
    std::vector<U32> mPbrOfItem;                // S5c: per item, its PBR row + 1 (0 = none)
    std::vector<U32> mARCount0, mARItem, mARItemCmd;        // ... their index counts, the item of each command, the command of each item (~0u: none)
    std::vector<U32> mRLodIb, mRLodCount;                   // item E for the opaque rigged items: per command of mRCmds, the simplified list the viewer chose for this frame (GL name of its index buffer, its count); 0 = the item's own
    std::vector<U32> mARLodIb, mARLodCount;                 // item E: per command, a simplified index list (the GL name of its index buffer, its count) the viewer chose for this frame; 0 = the item's own list
    // S4 B: the rigged items (types 13-25, drawn indexed: the hardware reads the indices): commands sorted by rigged type and buffer pair, runs of one pair, the item -> command map
    struct RRun { U32 mPair, mFirst, mCount; bool mDs; };       // (P3: mDs = the run's items are double sided: drawn by the kind 22 that has culling off)
    std::vector<U32> mRCount0;                  // the index count of each (a skin without a palette this frame draws nothing: count 0)
    std::vector<RRun> mRRuns;
    U32 mRTypeFirst[kGeoTypes + 1] = {};
    std::vector<U32> mRItemCmd;                 // per item: its command in mRCmds (~0u: none)
    std::vector<U64> mPalAddr;                  // per item: the palette address last bound (0: never): an item draws only with one
    std::vector<U32> mPalJoints;
    // <FS> P2: the persistent binding of each rigged item (per item, so a rebuild keeps it): its palette id (~0u: none), joints and the simplified list the viewer chose; the viewer sends changes
    std::vector<U32> mRItemId, mRItemJoints, mRItemLodIb, mRItemLodCount;
};
struct GeoStats
{
    U64 mRetains = 0, mReleases = 0, mReleaseUnknown = 0, mOverflow = 0, mPrepares = 0, mDrawRecords = 0, mDrawStale = 0, mDrawNoProgram = 0, mScratchFail = 0, mNotInFrame = 0;
    U64 mFragsListed = 0, mFragsUnknown = 0, mItemsListed = 0, mItemsSkippedPair = 0, mCommandsTotal = 0;
    U64 mRebuilds = 0, mRebuildFirst = 0, mRebuildPairs = 0, mRebuildTex = 0, mRebuildPin = 0, mItemsRewritten = 0;
    U64 mBufEvents = 0, mBufEventFrags = 0, mBufGone = 0, mBufGoneFrags = 0, mInFlightAsks = 0, mInFlightYes = 0;
    U64 mTexUpdates = 0, mTexUpdateEntries = 0, mPinAcquires = 0, mPinReleases = 0, mPinSlotZero = 0, mFlushes = 0;
    U64 mCheckRuns = 0, mCheckFrags = 0, mStaleAddr = 0, mStaleSlot = 0, mStaleCmd = 0;
    U64 mCommands[kGeoTypes] = {}, mCommandsMax[kGeoTypes] = {}, mDrawNs[kGeoTypes] = {}, mDrawCalls[kGeoTypes] = {};
    U64 mMaxFragsFrame = 0, mMaxItemsFrame = 0;
    U64 mNsPrepare = 0, mNsEvents = 0, mNsPins = 0, mNsRebuild = 0, mNsList = 0, mNsCopy = 0, mNsCheck = 0, mNsRetain = 0, mNsRelease = 0, mNsTexUpdate = 0, mNsMatrices = 0;
    U64 mNsDerive = 0, mNsRigged = 0, mNsStatic = 0;       // the parts of a prepare that had no timer: reclaim + the derived list, the rigged bindings and palettes, the static commands inside 'command copy'
    U64 mNsDraw = 0, mNsDrawMatrices = 0, mNsDrawState = 0, mNsDrawCall = 0;
    U64 mMatricesSent = 0;
    U64 mLastLog = 0;
};
static struct GeoState
{
    std::vector<U32> mRowFrame;         // the frame each row was last written in (the device lost report: which rows name the faulting address, and when they were written)
    std::vector<GeoGpuG> mTCpu;         // every row of the scene table: CPU memory only. The GPU never reads this table: a draw reads rows copied for its frame (geo_prepare, the alpha runs) into scratch that is its own
    // the rows of the table, in device visible memory the CPU writes: the draws of the static items (opaque and alpha) read it directly. A row is written when its item is (re)built into a slot nobody has drawn from (a rebuild takes
    // fresh slots and retires the old ones until their frame is finished: geo_renew_slots), so no frame in flight ever reads a row that changes. The rigged rows change every frame (the palette): they are still copied for the frame.
    Buffer mRowsGpu;
    GeoGpuG* mRowsG = nullptr;
    bool mReady = false, mFailed = false;
    U32 mHigh = 0;
    std::vector<U32> mFree;
    std::vector<std::pair<U32, U64>> mRetired;
    Buffer mPbrTable;                                   // S5c: the PBR rows
    F32* mPbrT = nullptr;
    U32 mPbrHigh = 0;
    std::vector<U32> mPbrFree;
    std::vector<std::pair<U32, U64>> mPbrRetired;
    std::vector<GeoFrag*> mBy;                          // by the viewer's dense handle
    std::unordered_multimap<U32, U32> mByBuf;           // buffer name -> handle of a fragment that reads it
    U64 mPreparedFrame = ~0ull;
    U32 mViewerFrame = ~0u;             // P2: the viewer frame of the last kind 21 (the frame whose palette table the persistent bindings are resolved in)
    bool mPersist = false;              // P2: the viewer sends persistent bindings (kind 21's mFragment == 1): the opaque ones are resolved at kind 21, the alpha ones when a run is named (kind 29)
    Renderer::ScratchAlloc mCommands;
    U32 mFirst[kGeoTypes] = {}, mCount[kGeoTypes] = {};
    U32 mDsFirst[kGeoTypes] = {}, mDsCount[kGeoTypes] = {};      // P3: the double sided commands of type t (after its single sided ones)
    // S4 B: the frame's rigged draws by rigged type: a run = the commands of one buffer pair of one fragment (index buffer bound, one indirect indexed draw)
    // D5 step 1 (RK_VK_RIGMERGE, default on): mBaked = the commands of the run carry the index buffer's arena offset in their first index (in indices), so the draw binds the arena block (mBlock) at offset 0 and
    // adjacent runs of one block are one multi draw; mBase = the offset the prepare read (the draw checks it: a buffer that moved or went since is skipped, as a destroyed one always was)
    struct RDraw { U32 mIbName; U32 mFirst, mCount; bool mDs; bool mBaked = false; VkBuffer mBlock = VK_NULL_HANDLE; VkDeviceSize mBase = 0; };       // (the index buffer by its GL name: looked up again at the draw, a buffer destroyed since the prepare must not be used)
    U64 mRRunsListed = 0, mRDrawsIssued = 0, mRRunsStale = 0, mRAlphaCmds = 0, mRAlphaDraws = 0;       // (D5 step 1: runs the prepare listed, draws the draw issued after merging adjacent runs, runs skipped because their buffer moved or went since the prepare)
    std::vector<RDraw> mRDraws[kGeoTypes];
    Renderer::ScratchAlloc mRCommands;
    Renderer::ScratchAlloc mICommands;      // <FS> RK_VK_GEO_INDEXED: the static commands again, as indexed draws at the same places (empty without the switch)
    std::vector<VkBuffer> mIBlock;          // <FS> per static command: the arena block its indices are in, VK_NULL_HANDLE = it can only be drawn the plain way
    Renderer::ScratchAlloc mRTable;         // the rows of the rigged items of this frame (copies of the table's rows with the frame's palette), the rigged commands index it
    // D5 step 4 (RK_VK_RIGROWS, default on): the rigged rows stay in the persistent table (their palette is an id index and all ones in the high word) and the frame carries a table of palette addresses by id index
    Renderer::ScratchAlloc mPalIdTable;     // this frame's: an address per id index (a palette this frame does not hold: the zero palette, so a stale row reads zeros, not freed memory)
    U64 mPalIdTableEpoch = 0;               // <FS> gFrameState.mPalIdsEpoch when the table above was made: palettes stamped after that (a request made in the rigged alpha pass) are not in it, see geo_palid_table_refresh
    Buffer mZeroPalette;                    // a palette of zeros (64 KB: more than any mesh's joints): what an unresolved id index points at
    U64 mRowsMarked = 0, mRowsKept = 0;     // (rows whose palette marker was written, rows that already had it)
    bool mRigRowsFrame = false;             // this frame's rigged commands use the persistent rows (the table above was made)
    U64 mRBindings = 0, mRDead = 0, mRCmdsFrame = 0, mRLodCmds = 0, mRLodTris = 0, mRLodTrisFull = 0;       // (item E, opaque rigged: commands that drew a simplified list, their triangles, the same commands' own triangles)
    std::vector<U32> mRLodNames;                                // the simplified lists the frame's rigged commands draw from (made current before the draws)
    // S4 C / J1 K6 S4: slots 1-255 region matrices, 256 and up the moving ones (the viewer sends the values of the slots the listed fragments use, every frame); the tables grow with the highest slot sent
    // (they were 2048 slots, and a draw whose slot did not exist stayed on the old path: the limit is a sanity bound now)
    static constexpr U32 kSlotLimit = 1u << 16;
    std::vector<F32> mRegionMv;
    std::vector<U8> mHaveMv;
    // <FS> velocity fold (PLAN-velocity-fold-and-skin-once.md, step 3): the matrix a slot had in the viewer frame before (equal to the current one without history: a slot not sent last frame, a second record of the frame keeps
    // the first one's), and the viewer frame each slot was last set in
    std::vector<F32> mPrevMv;
    std::vector<U32> mMvStamp;
    bool have(U32 slot) const { return slot < mHaveMv.size() && mHaveMv[slot]; }
    const F32* region(U32 slot) const { return mRegionMv.data() + 16 * (size_t)slot; }
    const F32* prevRegion(U32 slot) const { return mPrevMv.data() + 16 * (size_t)slot; }
    // <FS> the point a slot's matrix is relative to (GeoSlotMatrix::mAnchor), null for a plain slot
    std::vector<F32> mAnchor;
    const F32* anchor(U32 slot) const
    {
        const F32* a = mAnchor.data() + 3 * (size_t)slot;
        return (a[0] != 0.f || a[1] != 0.f || a[2] != 0.f) ? a : nullptr;
    }
    void setMatrix(U32 slot, const F32* m, const F32* anchor_now, U32 viewer_frame)
    {
        if (slot >= mHaveMv.size())
        {
            const size_t n = ((size_t)slot + 256) / 256 * 256;
            mHaveMv.resize(n, 0);
            mRegionMv.resize(16 * n, 0.f);
            mPrevMv.resize(16 * n, 0.f);
            mMvStamp.resize(n, ~0u);
            mAnchor.resize(3 * n, 0.f);
        }
        F32* cur = mRegionMv.data() + 16 * (size_t)slot;
        F32* prev = mPrevMv.data() + 16 * (size_t)slot;
        F32* held = mAnchor.data() + 3 * (size_t)slot;
        const bool relative = anchor_now[0] != 0.f || anchor_now[1] != 0.f || anchor_now[2] != 0.f;
        const bool was_relative = held[0] != 0.f || held[1] != 0.f || held[2] != 0.f;
        if (mMvStamp[slot] == viewer_frame)
        {
            // (a second record of this viewer frame: the history stays)
        }
        else if (mMvStamp[slot] != ~0u && mMvStamp[slot] + 1 == viewer_frame && relative == was_relative)
        {
            memcpy(prev, cur, 64);          // (cur still holds what the slot had last frame)
            if (relative)
            {
                for (int k = 0; k < 3; ++k)
                {
                    prev[12 + k] += held[k] - anchor_now[k];       // (the last pose, told from this frame's point)
                }
            }
        }
        else
        {
            memcpy(prev, m, 64);            // no history: no motion
        }
        memcpy(cur, m, 64);
        memcpy(held, anchor_now, 3 * sizeof(F32));
        mMvStamp[slot] = viewer_frame;
        mHaveMv[slot] = 1;
    }
    U32 mMaxSlot = 0;
    U32 mMaxSlotAll = 0;           // the highest matrix slot any fragment ever named (the alpha passes draw fragments the G-buffer list does not name: their tables must cover them)
    size_t mFragCount = 0;
    GeoStats mS;
} sGeo;

bool geo_timed()
{
    static const bool on = getenv("RK_VK_SCENE_TIMES") != nullptr;
    return on;
}
bool geo_stale_check_on()
{
    // a diagnostic (RK_VK_DIAG=1, or RK_VK_SCENE_GEO_STALECHECK=1): the events are the mechanism and the check found nothing in 40 laps (millions of fragments looked at); about 27 us of a prepare. =0 turns it off in a diagnostic run.
    static const bool on = getenv("RK_VK_SCENE_GEO_STALECHECK") ? getenv("RK_VK_SCENE_GEO_STALECHECK")[0] != '0' : rk_diag_on();
    return on;
}
U64 geo_ns(const std::chrono::steady_clock::time_point& since)
{
    return (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - since).count();
}

bool geo_init()
{
    if (sGeo.mReady)
    {
        return true;
    }
    if (sGeo.mFailed)
    {
        return false;
    }
    sGeo.mFailed = true;
    Context& ctx = Context::instance();
    const auto& caps = ctx.getCaps();
    if (!caps.mBufferDeviceAddress || !caps.mMultiDrawIndirect || !caps.mDrawIndirectFirstInstance)
    {
        LL_WARNS("VkScene") << "scene geometry table: the device lacks buffer addresses or first-instance indirect draws" << LL_ENDL;
        return false;
    }
    sGeo.mTCpu.assign(kGeoCapacity, GeoGpuG());
    memset(sGeo.mTCpu.data(), 0, sizeof(GeoGpuG) * kGeoCapacity);
    sGeo.mRowFrame.assign(kGeoCapacity, 0u);
    if (!ctx.createBuffer((VkDeviceSize)sizeof(GeoGpuG) * kGeoCapacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Context::Memory::UploadDevice, sGeo.mRowsGpu) || !sGeo.mRowsGpu.mMapped || !sGeo.mRowsGpu.mAddress)
    {
        LL_WARNS("VkScene") << "scene geometry table: the row table could not be created (" << sizeof(GeoGpuG) * kGeoCapacity / (1024 * 1024) << " MB)" << LL_ENDL;
        return false;
    }
    sGeo.mRowsG = (GeoGpuG*)sGeo.mRowsGpu.mMapped;
    ctx.addAddressDescriber(geo_explain_address);
    if (ctx.createBuffer((VkDeviceSize)160 * kPbrCapacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Context::Memory::UploadDevice, sGeo.mPbrTable) && sGeo.mPbrTable.mMapped && sGeo.mPbrTable.mAddress)
    {
        sGeo.mPbrT = (F32*)sGeo.mPbrTable.mMapped;
        memset(sGeo.mPbrT, 0, (size_t)160 * kPbrCapacity);
    }
    else
    {
        LL_WARNS("VkScene") << "scene geometry table: the PBR rows could not be created: PBR alpha draws are not served" << LL_ENDL;
    }
    // D5 step 4: the palette of zeros the unresolved ids of a frame's table point at
    if (ctx.createBuffer((VkDeviceSize)65536, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Context::Memory::UploadDevice, sGeo.mZeroPalette) && sGeo.mZeroPalette.mMapped && sGeo.mZeroPalette.mAddress)
    {
        memset(sGeo.mZeroPalette.mMapped, 0, 65536);
    }
    else
    {
        LL_WARNS("VkScene") << "scene geometry table: the zero palette could not be created: the rigged rows keep their copies (RK_VK_RIGROWS off)" << LL_ENDL;
        sGeo.mZeroPalette = Buffer();
    }
    sGeo.mFailed = false;
    sGeo.mReady = true;
    RK_DIAG("VkScene") << "scene geometry table ready (" << kGeoCapacity << " entries, " << sizeof(GeoGpuG) * kGeoCapacity / (1024 * 1024) << " MB of CPU memory and the same in device visible memory: the draws of the static items read the device copy of a row, the rigged ones rows copied for their frame)" << LL_ENDL;
    return true;
}

void geo_reclaim(U64 frame)
{
    // GPU-LIFETIMES.md 5.2: a slot given up in frame r comes back when frame r is finished (Context::frameKnownFinished); `frame` is not needed
    (void)frame;
    Context& ctx = Context::instance();
    size_t keep = 0;
    for (size_t i = 0; i < sGeo.mRetired.size(); ++i)
    {
        if (ctx.frameKnownFinished(sGeo.mRetired[i].second))
        {
            sGeo.mFree.push_back(sGeo.mRetired[i].first);
        }
        else
        {
            sGeo.mRetired[keep++] = sGeo.mRetired[i];
        }
    }
    sGeo.mRetired.resize(keep);
    keep = 0;
    for (size_t i = 0; i < sGeo.mPbrRetired.size(); ++i)
    {
        if (ctx.frameKnownFinished(sGeo.mPbrRetired[i].second))
        {
            sGeo.mPbrFree.push_back(sGeo.mPbrRetired[i].first);
        }
        else
        {
            sGeo.mPbrRetired[keep++] = sGeo.mPbrRetired[i];
        }
    }
    sGeo.mPbrRetired.resize(keep);
}

GeoFrag* geo_find(U32 handle)
{
    return handle < sGeo.mBy.size() ? sGeo.mBy[handle] : nullptr;
}

void geo_pin_set(GeoFrag& f, size_t k, U32 name)
{
    if (f.mPin[k])
    {
        if (sPins[f.mPin[k]].mGeoRefs)
        {
            --sPins[f.mPin[k]].mGeoRefs;
        }
        rtPinRelease(f.mPin[k]);
        ++sGeo.mS.mPinReleases;
        f.mPin[k] = 0;
    }
    f.mTexName[k] = name;
    if (name)
    {
        const U32 pin = rtPinAcquire(name);
        f.mPin[k] = pin;
        if (pin)
        {
            ++sPins[pin].mGeoRefs;
            ++sGeo.mS.mPinAcquires;
        }
    }
}

void geo_release(U32 handle)
{
    GeoFrag* f = geo_find(handle);
    if (!f)
    {
        return;
    }
    const U64 frame = Context::instance().getFrameNumber();
    for (U32 slot : f->mSlots)
    {
        sGeo.mRetired.push_back({ slot, frame });
    }
    for (U32 slot1 : f->mPbrOfItem)
    {
        if (slot1)
        {
            sGeo.mPbrRetired.push_back({ slot1 - 1, frame });
        }
    }
    for (size_t k = 0; k < f->mPin.size(); ++k)
    {
        geo_pin_set(*f, k, 0);
    }
    for (const ResPair& p : f->mPairs)
    {
        for (U32 name : { p.mVb, p.mIb })
        {
            auto range = sGeo.mByBuf.equal_range(name);
            for (auto m = range.first; m != range.second; ++m)
            {
                if (m->second == handle)
                {
                    sGeo.mByBuf.erase(m);
                    break;
                }
            }
        }
    }
    sGeo.mBy[handle] = nullptr;
    --sGeo.mFragCount;
    Context::instance().flight(Context::FL_GEO_RELEASE, (unsigned long long)handle, (unsigned long long)f->mItems.size());
    delete f;
}

// kind 20: mFragment = the viewer's handle, mEntries x GeoWire, then mPaletteFloats GL names (the fragment's textures in list order)
void geo_retain(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!geo_init())
    {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    geo_release(h.mFragment);
    geo_reclaim(Context::instance().getFrameNumber());
    const RKVkBridge::GeoWire* items = (const RKVkBridge::GeoWire*)blob;
    const U32* names = (const U32*)(items + h.mEntries);
    GeoFrag* f = new GeoFrag();
    f->mHandle = h.mFragment;
    f->mItems.assign(items, items + h.mEntries);
    f->mPalAddr.assign(h.mEntries, 0);
    f->mPalJoints.assign(h.mEntries, 0);
    f->mRItemId.assign(h.mEntries, ~0u);
    f->mRItemJoints.assign(h.mEntries, 0);
    f->mRItemLodIb.assign(h.mEntries, 0);
    f->mRItemLodCount.assign(h.mEntries, 0);
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        f->mMaxModel = std::max(f->mMaxModel, items[i].mE.mMatrix);
        f->mMaxModel = std::max(f->mMaxModel, items[i].mE.mPad3);          // S5a: the texture matrix slot indexes the pass's tables too (C5: every item type; 0 = none)
    }
    sGeo.mMaxSlotAll = std::max(sGeo.mMaxSlotAll, std::min<U32>(f->mMaxModel, GeoState::kSlotLimit - 1));
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        U32 slot;
        if (!sGeo.mFree.empty())
        {
            slot = sGeo.mFree.back();
            sGeo.mFree.pop_back();
        }
        else if (sGeo.mHigh < kGeoCapacity)
        {
            slot = sGeo.mHigh++;
        }
        else
        {
            if (sGeo.mS.mOverflow++ == 0)
            {
                RKVkBridge::noteSceneTableFull();
                LL_WARNS("VkScene") << "scene geometry table is full (" << kGeoCapacity << " entries): the rest are not drawn from it" << LL_ENDL;
            }
            for (U32 s : f->mSlots)
            {
                sGeo.mRetired.push_back({ s, Context::instance().getFrameNumber() });
            }
            delete f;
            return;
        }
        f->mSlots.push_back(slot);
        const RKVkBridge::GeoEntry& e = f->mItems[i].mE;
        size_t k = 0;
        while (k < f->mPairs.size() && !(f->mPairs[k].mVb == e.mVertexBuffer && f->mPairs[k].mIb == e.mIndexBuffer))
        {
            ++k;
        }
        if (k == f->mPairs.size())
        {
            ResPair p;
            p.mVb = e.mVertexBuffer;
            p.mIb = e.mIndexBuffer;
            f->mPairs.push_back(p);
            sGeo.mByBuf.emplace(p.mVb, h.mFragment);
            sGeo.mByBuf.emplace(p.mIb, h.mFragment);
        }
        f->mPairOf.push_back((U32)k);
    }
    f->mAddr.assign(2 * f->mPairs.size(), 0);
    f->mPbrOfItem.assign(h.mEntries, 0);
    if (h.mMatrices && sGeo.mPbrT)
    {
        const PbrWire* pbr = (const PbrWire*)(names + h.mPaletteFloats);
        for (U32 k = 0; k < h.mMatrices; ++k)
        {
            U32 slot;
            if (!sGeo.mPbrFree.empty())
            {
                slot = sGeo.mPbrFree.back();
                sGeo.mPbrFree.pop_back();
            }
            else if (sGeo.mPbrHigh < kPbrCapacity)
            {
                slot = sGeo.mPbrHigh++;
            }
            else
            {
                RKVkBridge::noteSceneTableFull();
                continue;       // (the table is full: that item has no PBR row and is not drawn)
            }
            if (pbr[k].mItem < h.mEntries)
            {
                memcpy(sGeo.mPbrT + (size_t)40 * slot, pbr[k].mV, 160);
                f->mPbrOfItem[pbr[k].mItem] = slot + 1;
            }
            else
            {
                sGeo.mPbrRetired.push_back({ slot, Context::instance().getFrameNumber() });
            }
        }
    }
    const size_t textures = h.mPaletteFloats;
    f->mTexName.assign(textures, 0);
    f->mPin.assign(textures, 0);
    f->mTexSlot.assign(textures, ~0u);
    for (size_t k = 0; k < textures; ++k)
    {
        geo_pin_set(*f, k, names[k]);
    }
    if (sGeo.mBy.size() <= h.mFragment)
    {
        sGeo.mBy.resize(h.mFragment + 1 + h.mFragment / 4, nullptr);
    }
    sGeo.mBy[h.mFragment] = f;
    ++sGeo.mFragCount;
    ++sGeo.mS.mRetains;
    Context::instance().flight(Context::FL_GEO_RETAIN, (unsigned long long)h.mFragment, (unsigned long long)h.mEntries, (unsigned long long)f->mPairs.size(), (unsigned long long)f->mMaxModel);
    sGeo.mS.mNsRetain += geo_ns(t0);
}

// kind 24: mFragment = handle, mEntries x { local texture number (0 based), GL name }
void geo_tex_update(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    const auto t0 = std::chrono::steady_clock::now();
    GeoFrag* f = geo_find(h.mFragment);
    ++sGeo.mS.mTexUpdates;
    if (!f)
    {
        return;
    }
    const U32* u = (const U32*)blob;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const U32 k = u[2 * i], name = u[2 * i + 1];
        if (k < f->mTexName.size() && f->mTexName[k] != name)
        {
            geo_pin_set(*f, k, name);
            f->mDirtyEntries = true;
            ++sGeo.mS.mTexUpdateEntries;
        }
    }
    sGeo.mS.mNsTexUpdate += geo_ns(t0);
}

// the matrices a pass needs for its region matrices: modelview, modelview * projection, the normal matrix (columns of the inverse transpose of the modelview's upper 3x3), as LLRender::syncMatrices()
// would give the shader (the builder computes them with glm: float rounding differs in the last bits)
void geo_matrix(const F32* view, const F32* proj, const F32* model, F32* out)
{
    auto mul = [](const F32* a, const F32* b, F32* r)
    {
        for (int c = 0; c < 4; ++c)
        {
            for (int row = 0; row < 4; ++row)
            {
                r[c * 4 + row] = a[0 * 4 + row] * b[c * 4 + 0] + a[1 * 4 + row] * b[c * 4 + 1] + a[2 * 4 + row] * b[c * 4 + 2] + a[3 * 4 + row] * b[c * 4 + 3];
            }
        }
    };
    F32 mv[16];
    if (model)
    {
        mul(view, model, mv);
    }
    else
    {
        memcpy(mv, view, sizeof(mv));
    }
    memcpy(out, mv, 64);
    mul(proj, mv, out + 16);
    const F32* a0 = mv; const F32* a1 = mv + 4; const F32* a2 = mv + 8;
    auto cross = [](const F32* x, const F32* y, F32* r) { r[0] = x[1] * y[2] - x[2] * y[1]; r[1] = x[2] * y[0] - x[0] * y[2]; r[2] = x[0] * y[1] - x[1] * y[0]; };
    F32 c12[3], c20[3], c01[3];
    cross(a1, a2, c12);
    cross(a2, a0, c20);
    cross(a0, a1, c01);
    const F32 det = a0[0] * c12[0] + a0[1] * c12[1] + a0[2] * c12[2];
    const F32 inv = det != 0.f ? 1.f / det : 0.f;
    F32* n = out + 32;
    for (int k = 0; k < 3; ++k)
    {
        n[0 + k] = c12[k] * inv;
        n[4 + k] = c20[k] * inv;
        n[8 + k] = c01[k] * inv;
    }
    n[3] = n[7] = n[11] = 0.f;
}

// <FS> a slot's matrices for a pass. A slot relative to a point (an avatar's rigid attachment high above the ground) is combined with the view without the camera's translation, and the point goes into the three
// spare corners of the normal matrix: the vertex shader adds the camera's part as it does for a rigged vertex (rows.glsl slot_anchor)
void geo_slot_matrix(const F32* view, const F32* proj, const F32* model, const F32* anchor, F32* out)
{
    if (!anchor)
    {
        geo_matrix(view, proj, model, out);
        return;
    }
    F32 turned[16];
    memcpy(turned, view, sizeof(turned));
    turned[12] = turned[13] = turned[14] = 0.f;
    geo_matrix(turned, proj, model, out);
    out[35] = anchor[0];
    out[39] = anchor[1];
    out[43] = anchor[2];
}

U32 geo_pin_slot(U32 pin)
{
    return pin && pin < sPins.size() ? sPins[pin].mSlot : 0u;
}

// the entries of a fragment from the pairs and slots as they are now (the pairs have been looked at)
// The device lost report asks this for every data fault address (Context::addAddressDescriber): the GL buffers whose arena range holds the address or ends just below it (name, size, renames and the frame of the last
// one), and the table rows (the CPU's copy) that have a pointer within 2 MB below it (the pull shaders read up to a megabyte past an array base), with the frame each row was last written in.
std::string geo_explain_address(unsigned long long at)
{
    std::string text;
    int shown = 0;
    for (const auto& kv : sGL.mBuffers)
    {
        const Buf& b = kv.second;
        const U64 base = (U64)b.mVk.mAddress;
        if (!base || !b.mArena.valid())
        {
            continue;
        }
        const U64 size = b.mSize;
        if (at >= base && at < base + size + 0x1000)
        {
            char buf[320];
            snprintf(buf, sizeof(buf), "GL buffer %u (%llu bytes at 0x%llx, offset %llu in it): renamed %llu times in all, last rename in frame %lld, renames in that frame %u, last used by a draw in frame %lld; ", kv.first,
                     (unsigned long long)size, (unsigned long long)base, (unsigned long long)(at - base), (unsigned long long)b.mMoves, (long long)(b.mRenamedFrame == ~0ull ? -1 : (long long)b.mRenamedFrame), b.mRenamesInFrame,
                     (long long)(b.mLastUseFrame == ~0ull ? -1 : (long long)b.mLastUseFrame));
            text += buf;
            if (++shown >= 3)
            {
                break;
            }
        }
    }
    if (shown == 0)
    {
        text += "no GL buffer holds it; ";
    }
    struct Field { const char* mName; const U32* mPtr; };
    int rows = 0;
    for (U32 slot = 0; slot < (U32)sGeo.mTCpu.size() && rows < 6; ++slot)
    {
        const GeoGpuG& g = sGeo.mTCpu[slot];
        const Field fields[] = { { "positions", g.mPositions }, { "normals", g.mNormals }, { "texcoords", g.mTexcoords }, { "colors", g.mColors }, { "indices", g.mIndices }, { "tangents", g.mTangents },
                                 { "texcoords1", g.mTexcoords1 }, { "texcoords2", g.mTexcoords2 }, { "weights", g.mWeights }, { "palette", g.mPalette } };
        for (const Field& f : fields)
        {
            const U64 p = (U64)f.mPtr[0] | ((U64)f.mPtr[1] << 32);
            if (p && at >= p && at - p < 0x200000)
            {
                char buf[240];
                snprintf(buf, sizeof(buf), "table row %u, %s at 0x%llx (the address is %llu bytes past it), row written in frame %u (first %u, model %u, flags 0x%x); ", slot, f.mName, (unsigned long long)p,
                         (unsigned long long)(at - p), sGeo.mRowFrame.size() > slot ? sGeo.mRowFrame[slot] : 0u, g.mFirst, g.mModel, g.mFlags);
                text += buf;
                ++rows;
                break;
            }
        }
    }
    if (rows == 0)
    {
        text += "no table row has a pointer within 2 MB below it (the live table's CPU copy)";
    }
    return text;
}

void geo_write_items(GeoFrag& f)
{
    for (size_t i = 0; i < f.mItems.size(); ++i)
    {
        const RKVkBridge::GeoEntry& e = f.mItems[i].mE;
        const ResPair& p = f.mPairs[f.mPairOf[i]];
        if (!p.mOk)
        {
            continue;
        }
        GeoGpuG g;
        memset(&g, 0, sizeof(g));
        const U64 pa = (U64)p.mPvb->mVk.mAddress, ia = (U64)p.mPib->mVk.mAddress;
        const U64 na = pa + e.mNormalOffset, ta = pa + e.mTexcoordOffset, ca = pa + e.mColorOffset;
        const U64 tga = pa + e.mTangentOffset, t1a = pa + e.mTexcoord1Offset, t2a = pa + e.mTexcoord2Offset;
        g.mPositions[0] = (U32)pa; g.mPositions[1] = (U32)(pa >> 32);
        g.mNormals[0] = (U32)na; g.mNormals[1] = (U32)(na >> 32);
        g.mTexcoords[0] = (U32)ta; g.mTexcoords[1] = (U32)(ta >> 32);
        g.mColors[0] = (U32)ca; g.mColors[1] = (U32)(ca >> 32);
        g.mIndices[0] = (U32)ia; g.mIndices[1] = (U32)(ia >> 32);
        g.mTangents[0] = (U32)tga; g.mTangents[1] = (U32)(tga >> 32);
        g.mTexcoords1[0] = (U32)t1a; g.mTexcoords1[1] = (U32)(t1a >> 32);
        g.mTexcoords2[0] = (U32)t2a; g.mTexcoords2[1] = (U32)(t2a >> 32);
        g.mFirst = e.mFirstIndex;
        g.mModel = e.mMatrix;
        g.mFlags = e.mFlags;
        g.mPad[0] = e.mPad3;                // S5a: the slot of the draw's texture matrix (0 = none); C5: the G-buffer items carry one too
        if (i < f.mPbrOfItem.size() && f.mPbrOfItem[i])
        {
            g.mPad[1] = f.mPbrOfItem[i] - 1;       // S5c: its PBR row (S6 X4: the glTF items of the G passes have one too)
        }
        g.mEmissiveOffset = e.mEmissiveOffset;      // S5e (the alpha items' glow draw), S6 X2 (the glow pass items: the emissive array; 0 for everything else)
        if (e.mFlags & RKVkBridge::GEO_CONST_COLOR)
        {
            g.mPad[1] = e.mConstColor;          // D4 1b-1: a constant colour draw has no PBR row (glTF items are not of its class)
        }
        g.mSkinPad[2] = e.mMapMatrices;         // D4 1b-1: the texture matrix slots of the normal and specular map channels (0: the row's own slot, as before)
        g.mSkinPad[0] = e.mDebugColor;              // K6 B1: the Batch Size view's colour of the draw (the row's skinPad0)
        {
            // <FS> the vertex limit (the row's skinPad1, 2026-11-14 device lost: an index past the vertex buffer's data read memory past its end). The position array (16 bytes a vertex) is the first in the
            // buffer, so the nearest array start after it ends it: the smallest nonzero offset of the others gives the number of vertices it holds (the arrays are padded at most, never overlapped, so the
            // limit is never below the real count). Particle rows count particles, not vertices, and a draw with no other array has no limit (0): the pull shaders (rows.glsl row_clamp_index) leave those alone.
            U32 first_array = 0;
            if (!(e.mFlags & RKVkBridge::GEO_PARTICLE_ROWS))
            {
                const U32 offsets[8] = { e.mNormalOffset, e.mTexcoordOffset, e.mColorOffset, e.mTangentOffset, e.mTexcoord1Offset, e.mTexcoord2Offset, (e.mFlags & RKVkBridge::GEO_RIGGED) ? e.mWeightOffset : 0u, e.mEmissiveOffset };
                for (U32 off : offsets)
                {
                    if (off >= 16u && (first_array == 0 || off < first_array))
                    {
                        first_array = off;
                    }
                }
            }
            static const bool clamp_on = getenv("RK_VK_VERTEX_CLAMP") == nullptr || atoi(getenv("RK_VK_VERTEX_CLAMP")) != 0;       // 0: no limit (the clamp of the pull shaders does nothing): an A/B for a rigged draw that goes missing
            U32 vertex_limit = first_array / 16u;
            // <FS> never past what the vertex buffer's range really holds either (2026-12-09): the offsets above are the entry's, and an entry can outlive a buffer that was rewritten smaller; the real size is
            // the pair's own (shadow_pull_range does the same for the shadow records). A buffer holds at least the vertices its position array does, so this never cuts a real vertex.
            if (!(e.mFlags & RKVkBridge::GEO_PARTICLE_ROWS))
            {
                const U64 held = (U64)p.mPvb->mVk.mSize / 16ull;
                if (held != 0 && (vertex_limit == 0 || held < vertex_limit))
                {
                    vertex_limit = (U32)std::min<U64>(held, 0xFFFFFFFFull);
                }
            }
            g.mSkinPad[1] = clamp_on ? vertex_limit : 0u;
        }
        if (e.mFlags & RKVkBridge::GEO_RIGGED)
        {
            const U64 wa = pa + e.mWeightOffset;
            g.mWeights[0] = (U32)wa;
            g.mWeights[1] = (U32)(wa >> 32);
            g.mPalette[0] = (U32)f.mPalAddr[i];            // (the last palette bound: see the shadow in GeoFrag)
            g.mPalette[1] = (U32)(f.mPalAddr[i] >> 32);
            g.mJoints = f.mPalJoints[i];
        }
        auto slot_of = [&](U32 n) -> U32 { return n ? f.mTexSlot[n - 1] : 0u; };
        g.mSlots[0] = slot_of(e.mTextures[0]) | (slot_of(e.mTextures[1]) << 16);
        g.mSlots[1] = slot_of(e.mTextures[2]) | (slot_of(e.mTextures[3]) << 16);
        g.mMapSlots = slot_of(e.mNormalMap) | (slot_of(e.mSpecularMap) << 16);
        memcpy(g.mSpecular, e.mSpecular, sizeof(g.mSpecular));
        g.mEnvIntensity = e.mEnvIntensity;
        g.mCutoff = e.mCutoff;
        g.mBrightness = e.mBrightness;
        sGeo.mTCpu[f.mSlots[i]] = g;
        sGeo.mRowsG[f.mSlots[i]] = g;
        sGeo.mRowFrame[f.mSlots[i]] = (U32)Context::instance().getFrameNumber();
    }
}

// An item's index range has to lie inside its index buffer (16-bit indices). Nothing checked that: a range left over from before a buffer was rewritten smaller (or a buffer given a new allocation under
// the same name) made the pull shader read indices past the end and so vertices anywhere in memory. Giant triangles over a whole alpha pass, 100-700 ms frames inside the alpha run, and the hangs
// past the driver's 2 s limit that ended five of today's runs are what that would look like. A failing item is not drawn (count 0), counted, and the first ones are logged.
static U64 sGeoBadRange = 0;
static bool geo_item_ok(const GeoFrag& f, size_t i)
{
    const ResPair& p = f.mPairs[f.mPairOf[i]];
    if (!p.mOk)
    {
        return false;
    }
    const RKVkBridge::GeoEntry& e = f.mItems[i].mE;
    const U64 end = ((U64)e.mFirstIndex + (U64)e.mIndexCount) * 2ull;
    if (p.mPib && end > (U64)p.mPib->mVk.mSize)
    {
        if (++sGeoBadRange <= 30)
        {
            LL_WARNS("VkScene") << "scene table item left out: its index range is past the end of its index buffer: first index " << e.mFirstIndex << " count " << e.mIndexCount << " (" << end << " bytes of indices) in a buffer of "
                                << (U64)p.mPib->mVk.mSize << " bytes, index buffer name " << p.mIb << ", vertex buffer name " << p.mVb << ", type " << f.mItems[i].mType << " (" << sGeoBadRange << " so far)" << LL_ENDL;
        }
        return false;
    }
    return true;
}

// the draw commands of the usable items, sorted by pass type
// <FS> the arena blocks the scenery's indices lie in, numbered for good (the blocks are long lived); past kShadowBlocks a command is drawn the plain way
static std::vector<VkBuffer> sGeoBlocks;
static U32 geo_block_number(const Buf* ib)
{
    if (!ib || !ib->mVk.valid() || (ib->mArena.mOffset & 1))
    {
        return kShadowBlocks;
    }
    for (U32 b = 0; b < (U32)sGeoBlocks.size(); ++b)
    {
        if (sGeoBlocks[b] == ib->mVk.mBuffer)
        {
            return b;
        }
    }
    if (sGeoBlocks.size() >= kShadowBlocks)
    {
        return kShadowBlocks;
    }
    sGeoBlocks.push_back(ib->mVk.mBuffer);
    return (U32)sGeoBlocks.size() - 1;
}

void geo_build_commands(GeoFrag& f)
{
    f.mCmds.clear();
    f.mCmdItem.clear();
    f.mICmds.clear();
    f.mSRuns.clear();
    for (U32 t = 0; t < kGeoTypes; ++t)
    {
        for (U32 ds = 0; ds < 2; ++ds)
        {
            const U32 first = (U32)f.mCmds.size();
            for (size_t i = 0; i < f.mItems.size(); ++i)
            {
                if (f.mItems[i].mType == t && ((f.mItems[i].mE.mFlags & RKVkBridge::GEO_DOUBLE_SIDED) != 0) == (ds != 0) && geo_item_ok(f, i))
                {
                    f.mCmds.push_back({ f.mItems[i].mE.mIndexCount, 1u, 0u, f.mSlots[i] });
                    f.mCmdItem.push_back((U32)i);
                }
            }
            if (f.mCmds.size() > first)
            {
                const U32 end = (U32)f.mCmds.size();
                if (!geo_indexed_on())
                {
                    f.mSRuns.push_back({ t, first, end - first, ds != 0, kShadowBlocks });
                }
                else
                {
                    // the indexed form of each command, and the commands of one arena block side by side (a block is then one indirect draw)
                    static std::vector<std::pair<U32, U32>> order;      // block, command
                    static std::vector<VkDrawIndirectCommand> cmds;
                    order.clear();
                    for (U32 k = first; k < end; ++k)
                    {
                        order.push_back({ geo_block_number(f.mPairs[f.mPairOf[f.mCmdItem[k]]].mPib), k });
                    }
                    std::stable_sort(order.begin(), order.end(), [](const std::pair<U32, U32>& a, const std::pair<U32, U32>& b) { return a.first < b.first; });
                    cmds.assign(f.mCmds.begin() + first, f.mCmds.begin() + end);
                    f.mICmds.resize(end);
                    for (U32 n = 0; n < end - first; ++n)
                    {
                        const U32 block = order[n].first, k = order[n].second;
                        const VkDrawIndirectCommand& c = cmds[k - first];
                        f.mCmds[first + n] = c;
                        VkDrawIndexedIndirectCommand ic = { 0, 1, 0, 0, c.firstInstance };
                        if (block < kShadowBlocks)
                        {
                            const U32 item = f.mCmdItem[k];
                            const Buf* ib = f.mPairs[f.mPairOf[item]].mPib;
                            // (the vertex offset of 2^30 tells the shader the vertex number is the index itself)
                            ic = { c.vertexCount, 1u, (U32)(ib->mArena.mOffset >> 1) + f.mItems[item].mE.mFirstIndex, 1 << 30, c.firstInstance };
                        }
                        f.mICmds[first + n] = ic;
                        if (n == 0 || order[n - 1].first != block)
                        {
                            f.mSRuns.push_back({ t, first + n, 1u, ds != 0, block });
                        }
                        else
                        {
                            ++f.mSRuns.back().mCount;
                        }
                    }
                }
            }
        }
    }
    // S4 B: the rigged items, by rigged type and buffer pair
    f.mRCmds.clear();
    f.mRCount0.clear();
    f.mRRuns.clear();
    f.mRItemCmd.assign(f.mItems.size(), ~0u);
    f.mRItems.clear();
    for (U32 rt = 0; rt < kGeoTypes; ++rt)
    {
        f.mRTypeFirst[rt] = (U32)f.mRRuns.size();
        for (size_t k = 0; k < f.mPairs.size(); ++k)
        {
            for (U32 ds = 0; ds < 2; ++ds)
            {
                const U32 first = (U32)f.mRCmds.size();
                for (size_t i = 0; i < f.mItems.size(); ++i)
                {
                    if (f.mItems[i].mType == kGeoTypes + rt && f.mPairOf[i] == k && ((f.mItems[i].mE.mFlags & RKVkBridge::GEO_DOUBLE_SIDED) != 0) == (ds != 0) && geo_item_ok(f, i))
                    {
                        f.mRItemCmd[i] = (U32)f.mRCmds.size();
                        f.mRItems.push_back((U32)i);
                        f.mRCmds.push_back({ f.mPalAddr[i] ? f.mItems[i].mE.mIndexCount : 0u, 1u, f.mItems[i].mE.mFirstIndex, 0, f.mSlots[i] });
                        f.mRCount0.push_back(f.mItems[i].mE.mIndexCount);
                    }
                }
                if (f.mRCmds.size() > first)
                {
                    f.mRRuns.push_back({ (U32)k, first, (U32)f.mRCmds.size() - first, ds != 0 });
                }
            }
        }
    }
    f.mRTypeFirst[kGeoTypes] = (U32)f.mRRuns.size();
    // S5d: the rigged alpha items, in item order (indexed draws; the count is 0 until a palette is bound this frame)
    f.mARCmds.clear();
    f.mARCount0.clear();
    f.mARItem.clear();
    f.mARItemCmd.assign(f.mItems.size(), ~0u);
    for (size_t i = 0; i < f.mItems.size(); ++i)
    {
        if (f.mItems[i].mType == kGeoAlphaRiggedType)
        {
            const bool ok = geo_item_ok(f, i);
            f.mARItemCmd[i] = (U32)f.mARCmds.size();
            f.mARItem.push_back((U32)i);
            f.mARCmds.push_back({ ok && f.mPalAddr[i] ? f.mItems[i].mE.mIndexCount : 0u, 1u, f.mItems[i].mE.mFirstIndex, 0, f.mSlots[i] });
            f.mARCount0.push_back(ok ? f.mItems[i].mE.mIndexCount : 0u);
        }
    }
    // S5a: the alpha items, in item order
    f.mACmds.clear();
    f.mAICmds.clear();
    f.mABlock.clear();
    for (size_t i = 0; i < f.mItems.size(); ++i)
    {
        if (f.mItems[i].mType == kGeoAlphaType)
        {
            const bool ok = geo_item_ok(f, i);
            f.mACmds.push_back({ ok ? f.mItems[i].mE.mIndexCount : 0u, 1u, 0u, f.mSlots[i] });
            if (geo_indexed_on())
            {
                // (a particle item, flag 16, counts its vertices to make quads: it keeps the plain form)
                const Buf* ib = ok && !(f.mItems[i].mE.mFlags & 16u) ? f.mPairs[f.mPairOf[i]].mPib : nullptr;
                const U32 block = geo_block_number(ib);
                VkDrawIndexedIndirectCommand ic = { 0, 1, 0, 0, f.mSlots[i] };
                if (block < kShadowBlocks)
                {
                    ic = { f.mItems[i].mE.mIndexCount, 1u, (U32)(ib->mArena.mOffset >> 1) + f.mItems[i].mE.mFirstIndex, 1 << 30, f.mSlots[i] };
                }
                f.mAICmds.push_back(ic);
                f.mABlock.push_back((U8)block);
            }
        }
    }
}

// a rebuild of a fragment that was drawn writes its rows into slots nobody has drawn from: the device copy of a row never changes under a frame in flight. The old slots come back when their frame is finished (geo_reclaim).
// Without enough free slots the rows are rewritten in place, as before (the table is full: said once).
static void geo_renew_slots(GeoFrag& f)
{
    std::vector<U32> fresh;
    fresh.reserve(f.mSlots.size());
    for (size_t i = 0; i < f.mSlots.size(); ++i)
    {
        if (!sGeo.mFree.empty())
        {
            fresh.push_back(sGeo.mFree.back());
            sGeo.mFree.pop_back();
        }
        else if (sGeo.mHigh < kGeoCapacity)
        {
            fresh.push_back(sGeo.mHigh++);
        }
        else
        {
            for (U32 s : fresh)
            {
                sGeo.mFree.push_back(s);
            }
            return;
        }
    }
    const U64 frame = Context::instance().getFrameNumber();
    for (U32 s : f.mSlots)
    {
        sGeo.mRetired.push_back({ s, frame });
    }
    f.mSlots.swap(fresh);
}

// the fragment was named by an event (or is new): look at its buffers and textures again, write its entries and commands
void geo_rebuild(GeoFrag& f, U64 frame_now, bool first)
{
    GeoStats& s = sGeo.mS;
    ++s.mRebuilds;
    bool pairs_changed = false;
    if (f.mDirtyPairs)
    {
        for (size_t k = 0; k < f.mPairs.size(); ++k)
        {
            ResPair& p = f.mPairs[k];
            const int c = res_pair_check(p);
            if (c == 1)
            {
                pairs_changed = true;
            }
            if (p.mOk)
            {
                p.mPvb->mGeoWatched = true;
                p.mPvb->mResName = p.mVb;
                p.mPib->mGeoWatched = true;
                p.mPib->mResName = p.mIb;
                f.mAddr[2 * k] = (U64)p.mPvb->mVk.mAddress;
                f.mAddr[2 * k + 1] = (U64)p.mPib->mVk.mAddress;
            }
        }
        // a pair that is not usable yet stays dirty (looked at again next frame: its buffer appears without an event we can see)
        bool all_ok = true;
        for (const ResPair& p : f.mPairs)
        {
            all_ok = all_ok && p.mOk;
        }
        f.mDirtyPairs = !all_ok;
    }
    bool slots_changed = false;
    for (size_t k = 0; k < f.mTexSlot.size(); ++k)
    {
        const U32 slot = geo_pin_slot(f.mPin[k]);
        if (f.mTexSlot[k] != slot)
        {
            f.mTexSlot[k] = slot;
            slots_changed = true;
            s.mPinSlotZero += slot == 0 ? 1 : 0;
        }
    }
    s.mRebuildFirst += first ? 1 : 0;
    s.mRebuildPairs += pairs_changed ? 1 : 0;
    s.mRebuildTex += (slots_changed && !first) ? 1 : 0;
    s.mRebuildPin += f.mPinEpochSeen != sGeoPinEpoch ? 1 : 0;
    if (first || pairs_changed || slots_changed || f.mDirtyEntries)
    {
        s.mItemsRewritten += f.mItems.size();
        if (!first)
        {
            geo_renew_slots(f);
        }
        geo_write_items(f);
        geo_build_commands(f);
        f.mDirtyEntries = false;
    }
    f.mPinEpochSeen = sGeoPinEpoch;
    (void)frame_now;
}

bool res_in_flight_impl(U32 name, U64 rename_seq)
{
    // a buffer a resident pair reads is in flight when a refresh came after its last rename (a resident pass of that frame reads its current range) and that frame is not finished: what the per frame stamp of every pair said
    if (sRes.mRefreshSeq <= rename_seq || sRes.mRefreshFrame == ~0ull)
    {
        return false;
    }
    if (sResPairByName.find(name) == sResPairByName.end())
    {
        return false;
    }
    return !Context::instance().frameKnownFinished(sRes.mRefreshFrame);
}
U64 res_refresh_seq()
{
    return sRes.mRefreshSeq;
}

// a watched buffer got other storage (called by the write path through res_touched, causes 0 and 2): the fragments reading it look at their pairs when next listed
void geo_buffer_changed(U32 name)
{
    ++sGeo.mS.mBufEvents;
    Context::instance().flight(Context::FL_GEO_BUF, (unsigned long long)name, 0ull);
    auto range = sGeo.mByBuf.equal_range(name);
    for (auto m = range.first; m != range.second; ++m)
    {
        if (GeoFrag* f = geo_find(m->second))
        {
            f->mDirtyPairs = true;
            ++sGeo.mS.mBufEventFrags;
        }
    }
}

// a buffer entry is erased: no pair of ours may keep a pointer to it
void geo_buffer_gone_impl(U32 name)
{
    ++sGeo.mS.mBufGone;
    Context::instance().flight(Context::FL_GEO_BUF, (unsigned long long)name, 1ull);
    auto range = sGeo.mByBuf.equal_range(name);
    for (auto m = range.first; m != range.second; ++m)
    {
        GeoFrag* f = geo_find(m->second);
        if (!f)
        {
            continue;
        }
        ++sGeo.mS.mBufGoneFrags;
        f->mDirtyPairs = true;
        for (ResPair& p : f->mPairs)
        {
            if (p.mVb == name)
            {
                p.mPvb = nullptr;
                p.mOk = false;
                p.mGen = ~0ull;
            }
            if (p.mIb == name)
            {
                p.mPib = nullptr;
                p.mOk = false;
                p.mGen = ~0ull;
            }
        }
    }
}

bool geo_in_flight_impl(U32 name, U64 frame, U64 min_listed)
{
    ++sGeo.mS.mInFlightAsks;
    auto range = sGeo.mByBuf.equal_range(name);
    for (auto m = range.first; m != range.second; ++m)
    {
        const GeoFrag* f = geo_find(m->second);
        // (min_listed: only a listing at or after the buffer's last rename counts: the new range has not been read by any frame before that)
        if (f && f->mListedFrame != ~0ull && f->mListedFrame >= min_listed && !Context::instance().frameKnownFinished(f->mListedFrame))
        {
            ++sGeo.mS.mInFlightYes;
            return true;
        }
    }
    return false;
}

// writes by the main thread to a buffer the table reads are recorded before the draw that reads them
void geo_flush_if_needed()
{
    if (sPendingBufs.empty())
    {
        return;
    }
    for (U32 name : sPendingBufs)
    {
        if (sGeo.mByBuf.find(name) != sGeo.mByBuf.end())
        {
            ++sGeo.mS.mFlushes;
            flush_buffer_updates();
            return;
        }
    }
}

// the safety net, every 16th prepare: what the table holds against a fresh look (buffer addresses by a plain lookup of the names, texture slots by the pins and by the per-frame path), healed
void geo_stale_check(const std::vector<GeoFrag*>& listed)
{
    GeoStats& s = sGeo.mS;
    Renderer& r = Renderer::instance();
    ++s.mCheckRuns;
    for (GeoFrag* f : listed)
    {
        ++s.mCheckFrags;
        bool stale = false;
        for (size_t k = 0; k < f->mPairs.size(); ++k)
        {
            const ResPair& p = f->mPairs[k];
            auto v = sGL.mBuffers.find(p.mVb);
            auto i = sGL.mBuffers.find(p.mIb);
            const bool ok = v != sGL.mBuffers.end() && i != sGL.mBuffers.end() && v->second.mVk.valid() && i->second.mVk.valid() && v->second.mVk.mAddress && i->second.mVk.mAddress;
            if (ok != p.mOk || (ok && (f->mAddr[2 * k] != (U64)v->second.mVk.mAddress || f->mAddr[2 * k + 1] != (U64)i->second.mVk.mAddress)))
            {
                ++s.mStaleAddr;
                stale = true;
                static U32 said = 0;
                if (said++ < 8)
                {
                    LL_WARNS("VkScene") << "scene geometry stale check: fragment " << f->mHandle << " pair " << k << " (vb " << p.mVb << ", ib " << p.mIb << ") table " << (p.mOk ? "usable" : "not usable") << ", now "
                        << (ok ? "usable" : "not usable") << (ok ? "" : "") << LL_ENDL;
                }
            }
        }
        for (size_t k = 0; k < f->mTexSlot.size(); ++k)
        {
            // the pin's slot against the slot the per-frame lookup gives for the same GL name (0 = no image yet: both 0)
            const U32 expect = f->mTexName[k] ? packet_texture_slot(r, f->mTexName[k]) : 0u;
            if (expect != f->mTexSlot[k])
            {
                ++s.mStaleSlot;
                stale = true;
                static U32 said = 0;
                if (said++ < 8)
                {
                    LL_WARNS("VkScene") << "scene geometry stale check: fragment " << f->mHandle << " texture " << k << " (GL " << f->mTexName[k] << ") table slot " << f->mTexSlot[k] << ", per-frame lookup " << expect << LL_ENDL;
                }
            }
        }
        size_t usable = 0;
        for (size_t i = 0; i < f->mItems.size(); ++i)
        {
            usable += f->mPairs[f->mPairOf[i]].mOk ? 1 : 0;
        }
        if (usable != f->mCmds.size() + f->mRCmds.size() + f->mACmds.size() + f->mARCmds.size())
        {
            ++s.mStaleCmd;
            stale = true;
        }
        if (stale)
        {
            f->mDirtyPairs = true;
            f->mDirtyEntries = true;
        }
    }
}

// <FS> 2026-11-20 (the shell that vanished while the avatar was paused or its palettes were made at the render's request): the frame's table of palette addresses by id index is made once, in geo_prepare, from the
// pairs (kind 40) that have arrived by then. The rigged alpha pass asks for its palettes later in the frame (the pairs of those arrive after the prepare); with the persistent rows the alpha rows name their palette
// by id index, so an id stamped after the table was made read the zero palette (all vertices at the origin: nothing on the screen), while the CPU side (geo_alpha_resolve) found the address and drew the item. This makes
// the table again from the pairs the frame holds now, when more have arrived since it was made. True when the table is current.
static bool geo_palid_table_refresh(Renderer& r)
{
    if (!sGeo.mRigRowsFrame)
    {
        return false;
    }
    if (sGeo.mPalIdTableEpoch == gFrameState.mPalIdsEpoch)
    {
        return true;
    }
    if (!(gFrameState.mPalFrame == sGeo.mViewerFrame && gFrameState.mPalIdFrame == sGeo.mViewerFrame) || !sGeo.mZeroPalette.mAddress)
    {
        return true;        // (as the prepare found it: no table of this frame, the old one stays)
    }
    const std::vector<PalIdSlot>& ids = gFrameState.mPalIds[gFrameState.mPalFrame & 1];
    const size_t n = std::max<size_t>(ids.size(), 1);
    Renderer::ScratchAlloc table = r.allocVertexScratch(sizeof(U64) * n);
    if (!table.mPtr || !table.mAddress)
    {
        ++sGeo.mS.mScratchFail;
        return false;
    }
    U64* out_ids = (U64*)table.mPtr;
    const U64 zero = (U64)sGeo.mZeroPalette.mAddress;
    for (size_t k = 0; k < n; ++k)
    {
        const bool held = k < ids.size() && ids[k].mFrame == gFrameState.mPalFrame && ids[k].mAddress;
        out_ids[k] = held ? ids[k].mAddress : zero;
    }
    sGeo.mPalIdTable = table;
    sGeo.mPalIdTableEpoch = gFrameState.mPalIdsEpoch;
    static U64 refreshes = 0;
    if (rk_diag_on() && (++refreshes <= 5 || refreshes % 1200 == 0))
    {
        RK_DIAG("VkPalIdTable") << "the frame's palette id table was made again for the rigged alpha pass: " << n << " ids, frame " << gFrameState.mPalFrame << " (" << refreshes << " so far)" << LL_ENDL;
    }
    return true;
}

// the programs whose vertex shader (gbuffer.vert, alpha_pbr.vert) takes the index from the vertex number when the draw says so
static bool geo_indexed_program(const std::string& name)
{
    if (name.find("Skin") != std::string::npos || name.find("HUD") != std::string::npos || name.find("Pull Shader") == std::string::npos)
    {
        return false;
    }
    for (const char* family : { "Deferred Diffuse", "Material Pull Shader", "Deferred PBR Opaque", "Deferred Bump", "Deferred Fullbright", "Deferred Emissive", "PBR Glow" })
    {
        if (name.compare(0, strlen(family), family) == 0)
        {
            return true;
        }
    }
    return false;
}

// the see-through programs of alpha.vert and alpha_pbr.vert that draw static items (their vertex shader takes the index from the vertex number when the draw says so)
static bool geo_indexed_alpha_program(const std::string& name)
{
    for (const char* known : { "Deferred Fullbright Alpha Pull Shader", "Deferred Alpha Pull Shader", "Deferred Alpha Uber Pull Shader", "Deferred Alpha Uber Material Pull Shader", "Deferred PBR Alpha Pull Shader",
                               "Material Pull Shader 1", "Material Pull Shader 5", "Material Pull Shader 9", "Material Pull Shader 13", "Deferred Fullbright Mask Alpha Pull Shader", "Deferred Emissive Pull Shader" })
    {
        if (name == known)
        {
            return true;
        }
    }
    return false;
}

// kind 21: once a frame, before the passes. Blob: mEntries handles (U32), then mMatrices x GeoSlotMatrix
void geo_prepare(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!geo_init())
    {
        ++RKVkBridge::sGeoPrepareDropped;
        return;
    }
    if (!RKVkBridge::inFrame())
    {
        ++sGeo.mS.mNotInFrame;
        ++RKVkBridge::sGeoPrepareDropped;       // P2: the viewer sends the persistent bindings again
        return;
    }
    const bool timed = geo_timed();
    const auto t_all = std::chrono::steady_clock::now();
    GeoStats& s = sGeo.mS;
    Renderer& r = Renderer::instance();
    const U64 frame_now = Context::instance().getFrameNumber();
    const auto t_derive = std::chrono::steady_clock::now();
    geo_reclaim(frame_now);
    const U32* handles = (const U32*)blob;
    const RKVkBridge::GeoSlotMatrix* matrices = (const RKVkBridge::GeoSlotMatrix*)(handles + h.mEntries);
    struct Binding { U32 mHandle, mItem, mOffset, mJoints, mLodIb, mLodCount; };
    const Binding* bindings = (const Binding*)(matrices + h.mMatrices);       // S4 B: mPaletteFloats = how many
    U32 entries = h.mEntries;
    static thread_local std::vector<U32> own_handles;
    if (h.mCullView)
    {
        // stage 3: the listed set from the worker's own rows, against the handles of this record. Stage 5 (the viewer's switch, RK_VK_CULL_OWN=1): when the record says so and the table is up to date, the main view is drawn
        // from that derived list and the record's list is only compared (the matrices and bindings above were taken from the record's own blob positions, which do not move)
        if (cull_derive_main_view(h, (const U8*)(bindings + h.mPaletteFloats), &own_handles))
        {
            handles = own_handles.data();
            entries = (U32)own_handles.size();
        }
    }
    if (timed) s.mNsDerive += geo_ns(t_derive);
    auto t0 = std::chrono::steady_clock::now();
    // pins: textures the viewer named since last frame are resolved (their slots are permanent from here on); a slot that changed makes the fragments look at their slots again
    rtPinUpdate();
    if (timed) s.mNsPins += geo_ns(t0);
    // matrices
    t0 = std::chrono::steady_clock::now();
    std::fill(sGeo.mHaveMv.begin(), sGeo.mHaveMv.end(), (U8)0);
    sGeo.mMaxSlot = 0;
    for (U32 i = 0; i < h.mMatrices; ++i)
    {
        const U32 slot = matrices[i].mSlot;
        if (slot < GeoState::kSlotLimit)
        {
            sGeo.setMatrix(slot, matrices[i].mM, matrices[i].mAnchor, h.mPass);
            sGeo.mMaxSlot = std::max(sGeo.mMaxSlot, slot);
        }
    }
    s.mMatricesSent += h.mMatrices;
    if (timed) s.mNsMatrices += geo_ns(t0);
    // events: the buffers whose storage changed
    t0 = std::chrono::steady_clock::now();
    if (!sGeoChanged.empty())
    {
        std::sort(sGeoChanged.begin(), sGeoChanged.end());
        sGeoChanged.erase(std::unique(sGeoChanged.begin(), sGeoChanged.end()), sGeoChanged.end());
        for (U32 name : sGeoChanged)
        {
            geo_buffer_changed(name);
        }
        sGeoChanged.clear();
    }
    if (timed) s.mNsEvents += geo_ns(t0);
    // the listed fragments: rebuilt when something named them, their commands counted by type
    static thread_local std::vector<GeoFrag*> listed, rigged_listed;
    listed.clear();
    rigged_listed.clear();       // (the listed fragments with opaque rigged items: the few the rigged loops below visit)
    // a fragment is built (its commands, its slots) when it is listed, and also when a binding names it: the viewer sends a persistent binding once and counts it bound, so a binding for a fragment that is not built yet (a new one, named
    // by the rows' derive a frame after its binding, stage 5) must not be dropped here
    auto ensure_built = [&](GeoFrag* f)
    {
        const bool first = f->mPinEpochSeen == ~0ull;
        if (first || f->mDirtyPairs || f->mDirtyEntries || f->mPinEpochSeen != sGeoPinEpoch)
        {
            const auto t1 = std::chrono::steady_clock::now();
            geo_rebuild(*f, frame_now, first);
            if (timed) s.mNsRebuild += geo_ns(t1);
        }
        if (f->mDirtyEntries)
        {
            geo_rebuild(*f, frame_now, false);
        }
    };
    t0 = std::chrono::steady_clock::now();
    U32 counts[kGeoTypes] = {}, counts_ds[kGeoTypes] = {};
    U64 items_frame = 0;
    for (U32 i = 0; i < entries; ++i)
    {
        ++s.mFragsListed;
        GeoFrag* f = geo_find(handles[i]);
        if (!f)
        {
            ++s.mFragsUnknown;
            continue;
        }
        ensure_built(f);
        f->mListedFrame = frame_now;
        sGeo.mMaxSlot = std::max(sGeo.mMaxSlot, std::min<U32>(f->mMaxModel, GeoState::kSlotLimit - 1));
        // (S4 B: a rigged item draws only with a palette of THIS frame's table: every rigged command is set below, from the item's binding)
        for (VkDrawIndexedIndirectCommand& c : f->mARCmds)
        {
            c.indexCount = 0;           // S5d: a rigged alpha item draws only when the viewer bound a palette for it in THIS frame (kind 31)
        }
        listed.push_back(f);
        if (!f->mRCmds.empty() || !f->mRItems.empty())
        {
            rigged_listed.push_back(f);
        }
        items_frame += f->mItems.size();
        s.mItemsSkippedPair += f->mItems.size() - f->mCmds.size() - f->mRCmds.size() - f->mACmds.size() - f->mARCmds.size();
        for (const GeoFrag::SRun& run : f->mSRuns)
        {
            counts[run.mType] += run.mCount;
            counts_ds[run.mType] += run.mDs ? run.mCount : 0u;
        }
    }
    if (timed) s.mNsList += geo_ns(t0);
    // S4 B + <FS> P2: the rigged items' palettes. The binding of an item (palette id, joints, simplified list) is persistent: with h.mFragment == 1 the record carries the ones that changed (ids, resolved below in
    // the frame's table: h.mPass is the viewer frame whose pairs it must be); else it carries all of them as offsets and the items without one are unbound first. Then every rigged item of a listed fragment gets
    // the row's palette address and joints and the command's count (an item without a palette in this frame's table draws nothing)
    t0 = std::chrono::steady_clock::now();
    const bool persist = h.mFragment == 1;
    sGeo.mPersist = persist;
    sGeo.mViewerFrame = h.mPass;
    if (!persist)
    {
        for (GeoFrag* f : listed)
        {
            std::fill(f->mRItemId.begin(), f->mRItemId.end(), ~0u);
            std::fill(f->mRItemLodIb.begin(), f->mRItemLodIb.end(), 0u);
            std::fill(f->mRItemLodCount.begin(), f->mRItemLodCount.end(), 0u);
        }
    }
    for (U32 i = 0; i < h.mPaletteFloats; ++i)
    {
        const Binding& b = bindings[i];
        GeoFrag* f = geo_find(b.mHandle);
        if (f)
        {
            ensure_built(f);
        }
        ++sGeo.mRBindings;
        if (!f || b.mItem >= f->mItems.size() || b.mItem >= f->mRItemCmd.size() || f->mRItemCmd[b.mItem] == ~0u)
        {
            continue;
        }
        f->mRItemId[b.mItem] = b.mOffset;
        f->mRItemJoints[b.mItem] = b.mJoints;
        f->mRItemLodIb[b.mItem] = b.mLodIb;
        f->mRItemLodCount[b.mItem] = b.mLodCount;
    }
    const bool table_is_this_frame = !persist || (gFrameState.mPalFrame == h.mPass && gFrameState.mPalIdFrame == h.mPass);
    // D5 step 4: persistent rigged rows. Only with palettes named by id (persist) and a table of this frame; the frame's table maps an id index to an address (the zero palette for an index this frame does not hold)
    sGeo.mPalIdTable = Renderer::ScratchAlloc();
    sGeo.mRigRowsFrame = false;
    if (rig_rows_env_on() && persist && table_is_this_frame && sGeo.mZeroPalette.mAddress && !rigged_listed.empty())
    {
        const std::vector<PalIdSlot>& ids = gFrameState.mPalIds[gFrameState.mPalFrame & 1];
        const size_t n = std::max<size_t>(ids.size(), 1);
        Renderer::ScratchAlloc table = r.allocVertexScratch(sizeof(U64) * n);
        if (table.mPtr && table.mAddress)
        {
            U64* out_ids = (U64*)table.mPtr;
            const U64 zero = (U64)sGeo.mZeroPalette.mAddress;
            for (size_t k = 0; k < n; ++k)
            {
                const bool held = k < ids.size() && ids[k].mFrame == gFrameState.mPalFrame && ids[k].mAddress;
                out_ids[k] = held ? ids[k].mAddress : zero;
            }
            sGeo.mPalIdTable = table;
            sGeo.mPalIdTableEpoch = gFrameState.mPalIdsEpoch;
            sGeo.mRigRowsFrame = true;
        }
        else
        {
            ++s.mScratchFail;
        }
    }
    for (GeoFrag* f : rigged_listed)
    {
        if (f->mRItems.empty())
        {
            continue;
        }
        if (f->mRLodIb.size() != f->mRCmds.size())
        {
            f->mRLodIb.assign(f->mRCmds.size(), 0);
            f->mRLodCount.assign(f->mRCmds.size(), 0);
        }
        for (U32 item : f->mRItems)
        {
            const U32 cmd = f->mRItemCmd[item];
            const U32 id = f->mRItemId[item];
            f->mRLodIb[cmd] = f->mRItemLodIb[item];
            f->mRLodCount[cmd] = f->mRItemLodCount[item];
            const U64 pal = id == ~0u ? 0 : (persist ? (table_is_this_frame ? palette_id_address(id) : 0) : palette_address(id));
            if (pal)
            {
                const U32 joints = f->mRItemJoints[item];
                f->mPalAddr[item] = pal;
                f->mPalJoints[item] = joints;
                GeoGpuG& cpu_row = sGeo.mTCpu[f->mSlots[item]];
                if (sGeo.mRigRowsFrame)
                {
                    // D5 step 4: the row names the palette by its id index (all ones in the high word); written to the persistent table only when it differs (a rebind, a rewritten item)
                    const U32 index = id & 0xFFFFFFu;
                    if (cpu_row.mPalette[0] != index || cpu_row.mPalette[1] != 0xFFFFFFFFu || cpu_row.mJoints != joints)
                    {
                        cpu_row.mPalette[0] = index; cpu_row.mPalette[1] = 0xFFFFFFFFu; cpu_row.mJoints = joints;
                        GeoGpuG& gpu_row = sGeo.mRowsG[f->mSlots[item]];
                        gpu_row.mPalette[0] = index; gpu_row.mPalette[1] = 0xFFFFFFFFu; gpu_row.mJoints = joints;
                        ++sGeo.mRowsMarked;
                    }
                    else
                    {
                        ++sGeo.mRowsKept;
                    }
                }
                else
                {
                    cpu_row.mPalette[0] = (U32)pal; cpu_row.mPalette[1] = (U32)(pal >> 32); cpu_row.mJoints = joints;
                }
                f->mRCmds[cmd].indexCount = f->mRCount0[cmd];
            }
            else
            {
                f->mRCmds[cmd].indexCount = 0;
                sGeo.mRDead += id != ~0u;
            }
        }
    }
    if (timed) s.mNsRigged += geo_ns(t0);
    s.mItemsListed += items_frame;
    s.mMaxFragsFrame = std::max<U64>(s.mMaxFragsFrame, entries);
    s.mMaxItemsFrame = std::max<U64>(s.mMaxItemsFrame, items_frame);
    if (geo_stale_check_on() && (s.mPrepares & 15u) == 0)
    {
        t0 = std::chrono::steady_clock::now();
        geo_stale_check(listed);
        if (timed) s.mNsCheck += geo_ns(t0);
    }
    // the commands of the frame, by type
    t0 = std::chrono::steady_clock::now();
    size_t total = 0;
    for (U32 t = 0; t < kGeoTypes; ++t)
    {
        sGeo.mFirst[t] = (U32)total;
        sGeo.mCount[t] = counts[t] - counts_ds[t];
        sGeo.mDsFirst[t] = (U32)total + sGeo.mCount[t];       // P3: the double sided commands of the type follow its single sided ones
        sGeo.mDsCount[t] = counts_ds[t];
        total += counts[t];
        s.mCommands[t] += counts[t];
        s.mCommandsMax[t] = std::max<U64>(s.mCommandsMax[t], counts[t]);
    }
    s.mCommandsTotal += total;
    sGeo.mCommands = Renderer::ScratchAlloc();
    sGeo.mICommands = Renderer::ScratchAlloc();
    sGeo.mIBlock.clear();
    if (total)
    {
        // the static draws read the rows of the device table (the commands name them by row); only the commands are copied for the frame, a run of a fragment's list at a time
        sGeo.mCommands = r.allocVertexScratch(sizeof(VkDrawIndirectCommand) * total);
        if (!sGeo.mCommands.mPtr)
        {
            ++s.mScratchFail;
            sGeo.mCommands = Renderer::ScratchAlloc();
            std::fill(sGeo.mCount, sGeo.mCount + kGeoTypes, 0u);
            std::fill(sGeo.mDsCount, sGeo.mDsCount + kGeoTypes, 0u);
        }
        else
        {
            VkDrawIndirectCommand* out = (VkDrawIndirectCommand*)sGeo.mCommands.mPtr;
            VkDrawIndexedIndirectCommand* iout = nullptr;
            if (geo_indexed_on())
            {
                sGeo.mICommands = r.allocVertexScratch(sizeof(VkDrawIndexedIndirectCommand) * total);
                iout = (VkDrawIndexedIndirectCommand*)sGeo.mICommands.mPtr;
                if (iout)
                {
                    sGeo.mIBlock.assign(total, VK_NULL_HANDLE);
                }
            }
            U32 at[kGeoTypes], at_ds[kGeoTypes];
            for (U32 t = 0; t < kGeoTypes; ++t)
            {
                at[t] = sGeo.mFirst[t];
                at_ds[t] = sGeo.mDsFirst[t];
            }
            // <FS> RK_VK_GEO_GROUP (with the indexed draws, default on, 0 = listing order): inside each type's range the commands are placed by arena block, so a block is one indirect draw
            static const bool group_on = []() { const char* v = getenv("RK_VK_GEO_GROUP"); return !(v && v[0] == '0'); }();
            const bool grouped = iout && group_on;
            static U32 place[kGeoTypes * 2][kShadowBlocks + 1];
            if (grouped)
            {
                memset(place, 0, sizeof(place));
                for (const GeoFrag* f : listed)
                {
                    for (const GeoFrag::SRun& run : f->mSRuns)
                    {
                        place[run.mType * 2 + (run.mDs ? 1 : 0)][run.mBlock] += run.mCount;
                    }
                }
                for (U32 t = 0; t < kGeoTypes; ++t)
                {
                    for (U32 ds = 0; ds < 2; ++ds)
                    {
                        U32 next = ds ? sGeo.mDsFirst[t] : sGeo.mFirst[t];
                        for (U32 b = 0; b <= kShadowBlocks; ++b)
                        {
                            const U32 held = place[t * 2 + ds][b];
                            place[t * 2 + ds][b] = next;
                            next += held;
                        }
                    }
                }
            }
            for (const GeoFrag* f : listed)
            {
                for (const GeoFrag::SRun& run : f->mSRuns)
                {
                    U32& dest = grouped ? place[run.mType * 2 + (run.mDs ? 1 : 0)][run.mBlock] : (run.mDs ? at_ds[run.mType] : at[run.mType]);
                    memcpy(out + dest, f->mCmds.data() + run.mFirst, sizeof(VkDrawIndirectCommand) * (size_t)run.mCount);
                    if (iout && f->mICmds.size() >= (size_t)run.mFirst + run.mCount)
                    {
                        memcpy(iout + dest, f->mICmds.data() + run.mFirst, sizeof(VkDrawIndexedIndirectCommand) * (size_t)run.mCount);
                        if (run.mBlock < (U32)sGeoBlocks.size())
                        {
                            std::fill_n(sGeo.mIBlock.begin() + dest, run.mCount, sGeoBlocks[run.mBlock]);
                        }
                    }
                    dest += run.mCount;
                }
            }
        }
    }
    if (timed) s.mNsStatic += geo_ns(t0);
    // S4 B: the rigged commands of the frame, by rigged type: runs of one buffer pair
    for (U32 rt = 0; rt < kGeoTypes; ++rt)
    {
        sGeo.mRDraws[rt].clear();
    }
    sGeo.mRCommands = Renderer::ScratchAlloc();
    sGeo.mRTable = Renderer::ScratchAlloc();
    sGeo.mRLodNames.clear();
    size_t rtotal = 0;
    for (const GeoFrag* f : rigged_listed)
    {
        rtotal += f->mRCmds.size();
    }
    sGeo.mRCmdsFrame += rtotal;
    if (rtotal)
    {
        sGeo.mRCommands = r.allocVertexScratch(sizeof(VkDrawIndexedIndirectCommand) * rtotal);
        if (!sGeo.mRCommands.mPtr)
        {
            ++s.mScratchFail;
        }
        else
        {
            VkDrawIndexedIndirectCommand* rout = (VkDrawIndexedIndirectCommand*)sGeo.mRCommands.mPtr;
            // The table is one buffer the GPU reads while the next frames are being prepared: a palette written into a row now would be read by the draws of the frames still in flight
            // (rigged items out of step with each other and with the camera). The rigged items draw from rows of their own, copied for this frame: the command's first instance is the copy.
            // The scratch is write combined memory: it is only written here (a read of it costs about a microsecond, 180 commands a frame were 160 us): each command is made in a local and stored once.
            // D5 step 4: persistent rows (mRigRowsFrame): the commands name the item's row in the persistent table (their first instance as the fragment made it) and nothing is copied
            const bool persistent_rows = sGeo.mRigRowsFrame;
            GeoGpuG* rows = nullptr;
            if (!persistent_rows)
            {
                sGeo.mRTable = r.allocVertexScratch(sizeof(GeoGpuG) * (size_t)rtotal);
                rows = (sGeo.mRTable.mPtr && sGeo.mRTable.mAddress) ? (GeoGpuG*)sGeo.mRTable.mPtr : nullptr;
                if (!rows)
                {
                    sGeo.mRTable = Renderer::ScratchAlloc();
                    ++s.mScratchFail;
                }
            }
            U32 cursor = 0;
            // D5 step 1: the runs in the order the commands are laid out. Merge on: by type, then single sided before double sided, then fragment, so the runs a draw issues (one type, one sidedness) are adjacent
            // in the command list and runs of one arena block merge; off: by fragment as before (RK_VK_RIGMERGE=0).
            struct RunRef { const GeoFrag* mFrag; U32 mType; U32 mRun; };
            static thread_local std::vector<RunRef> run_order;
            run_order.clear();
            const bool merge_on = rig_merge_on();
            if (merge_on)
            {
                for (U32 rt = 0; rt < kGeoTypes; ++rt)
                {
                    for (U32 ds = 0; ds < 2; ++ds)
                    {
                        for (const GeoFrag* f : rigged_listed)
                        {
                            for (U32 k = f->mRTypeFirst[rt]; k < f->mRTypeFirst[rt + 1]; ++k)
                            {
                                if ((U32)f->mRRuns[k].mDs == ds)
                                {
                                    run_order.push_back({ f, rt, k });
                                }
                            }
                        }
                    }
                }
            }
            else
            {
                for (const GeoFrag* f : rigged_listed)
                {
                    for (U32 rt = 0; rt < kGeoTypes; ++rt)
                    {
                        for (U32 k = f->mRTypeFirst[rt]; k < f->mRTypeFirst[rt + 1]; ++k)
                        {
                            run_order.push_back({ f, rt, k });
                        }
                    }
                }
            }
            for (const RunRef& rr : run_order)
            {
                {
                    const GeoFrag* f = rr.mFrag;
                    const U32 rt = rr.mType;
                    const U32 k = rr.mRun;
                    {
                        const GeoFrag::RRun& run = f->mRRuns[k];
                        // item E: a command whose item has a simplified list (its buffer on the GPU) draws that list: its own range of the command, split into draws by index buffer
                        U32 seg = 0, seg_lod = 0;
                        const bool lods = f->mRLodIb.size() == f->mRCmds.size();
                        // D5 step 1: the run's index buffer (its arena offset goes into the commands' first index), and the run descriptor with the block the draw binds
                        Buf* run_ib = merge_on ? packet_buffer(f->mPairs[run.mPair].mIb) : nullptr;
                        auto make_rdraw = [&](U32 ib_name, U32 first, U32 count) -> GeoState::RDraw
                        {
                            GeoState::RDraw d{ ib_name, first, count, run.mDs };
                            Buf* b = merge_on ? packet_buffer(ib_name) : nullptr;
                            if (b && b->mVk.valid() && !(b->mArena.mOffset & 1))
                            {
                                d.mBaked = true;
                                d.mBlock = b->mVk.mBuffer;
                                d.mBase = b->mArena.mOffset;
                            }
                            return d;
                        };
                        for (U32 c = 0; c < run.mCount; ++c)
                        {
                            U32 lod = 0;
                            const U32 ci = run.mFirst + c;
                            VkDrawIndexedIndirectCommand cmd = f->mRCmds[ci];
                            Buf* cmd_ib = run_ib;
                            if (lods && f->mRLodIb[ci] && f->mRCmds[ci].indexCount)
                            {
                                Buf* lb = packet_buffer(f->mRLodIb[ci]);
                                if (lb && lb->mVk.valid() && lb->mVk.mAddress)        // (a list whose buffer is not on the GPU yet: the item's own list this frame)
                                {
                                    cmd_ib = lb;
                                    lod = f->mRLodIb[ci];
                                    cmd.indexCount = f->mRLodCount[ci];
                                    cmd.firstIndex = 0;
                                    sGeo.mRLodNames.push_back(lod);
                                    ++sGeo.mRLodCmds;
                                    sGeo.mRLodTrisFull += f->mRCount0[ci] / 3;
                                    sGeo.mRLodTris += f->mRLodCount[ci] / 3;
                                }
                            }
                            if (merge_on && cmd_ib && cmd_ib->mVk.valid() && !(cmd_ib->mArena.mOffset & 1))
                            {
                                cmd.firstIndex += (U32)(cmd_ib->mArena.mOffset >> 1);       // (the same test as make_rdraw's: the run is drawn from the block at offset 0)
                            }
                            if (!persistent_rows)
                            {
                                if (rows)
                                {
                                    rows[cursor + c] = sGeo.mTCpu[cmd.firstInstance];
                                }
                                cmd.firstInstance = cursor + c;
                            }
                            rout[cursor + c] = cmd;
                            if (c > 0 && lod != seg_lod)
                            {
                                sGeo.mRDraws[rt].push_back(make_rdraw(seg_lod ? seg_lod : f->mPairs[run.mPair].mIb, cursor + seg, c - seg));
                                seg = c;
                            }
                            seg_lod = lod;
                        }
                        sGeo.mRDraws[rt].push_back(make_rdraw(seg_lod ? seg_lod : f->mPairs[run.mPair].mIb, cursor + seg, run.mCount - seg));
                        cursor += run.mCount;
                        sGeo.mRRunsListed += (run.mCount > 0) ? 1 : 0;
                    }
                }
            }
        }
    }
    if (timed) s.mNsCopy += geo_ns(t0);
    geo_flush_if_needed();
    sGeo.mPreparedFrame = frame_now;
    {
        Context& fc = Context::instance();
        fc.flight(Context::FL_GEO_PREPARE, (unsigned long long)h.mEntries, (unsigned long long)items_frame, (unsigned long long)total | ((unsigned long long)rtotal << 32), (unsigned long long)sGeo.mMaxSlot | ((unsigned long long)h.mMatrices << 32));
        fc.flight(Context::FL_GEO_CMDS, (unsigned long long)sGeo.mCommands.mAddress, (unsigned long long)(sizeof(VkDrawIndirectCommand) * total), (unsigned long long)sGeo.mRCommands.mAddress, (unsigned long long)(sizeof(VkDrawIndexedIndirectCommand) * rtotal));
    }
    ++s.mPrepares;
    if (timed) s.mNsPrepare += geo_ns(t_all);
    if (s.mPrepares - s.mLastLog >= 600)
    {
        s.mLastLog = s.mPrepares;
        const double n = (double)s.mPrepares;
        std::string per_type;
        for (U32 t = 0; t < kGeoTypes; ++t)
        {
            per_type += std::string(t ? "/" : "") + std::to_string((long long)((double)s.mCommands[t] / n + 0.5)) + "(max " + std::to_string(s.mCommandsMax[t]) + ")";
        }
        U64 pins = 0, resolves = 0, events = 0;
        RKVkWorker::rtPinCounts(pins, resolves, events);
        RK_DIAG("VkScene") << "scene geometry table, per frame over " << s.mPrepares << " prepares: " << (double)s.mFragsListed / n << " fragments listed (" << s.mFragsUnknown << " unknown handles in total, max "
            << s.mMaxFragsFrame << "), " << (double)s.mItemsListed / n << " entries (max " << s.mMaxItemsFrame << "), " << (double)s.mCommandsTotal / n << " commands (" << (double)s.mItemsSkippedPair / n
            << " entries without usable buffers), rebuilds " << (double)s.mRebuilds / n << " (first " << (double)s.mRebuildFirst / n << ", buffers changed " << (double)s.mRebuildPairs / n << ", texture slots changed "
            << (double)s.mRebuildTex / n << ", entries written " << (double)s.mItemsRewritten / n << "), pin epoch bumps " << sGeoPinEpoch << ", buffer events " << (double)s.mBufEvents / n << " naming "
            << (double)s.mBufEventFrags / n << " fragments, buffers gone " << (double)s.mBufGone / n << " (" << (double)s.mBufGoneFrags / n << " fragments), in-flight asks by the write path "
            << (double)s.mInFlightAsks / n << " (" << (double)s.mInFlightYes / n << " yes), texture update records " << (double)s.mTexUpdates / n << " (" << (double)s.mTexUpdateEntries / n << " entries), pins acquired "
            << (double)s.mPinAcquires / n << " released " << (double)s.mPinReleases / n << " (entries with slot 0: " << s.mPinSlotZero << "; all pins " << pins << ", resolves since last report " << resolves
            << ", events " << events << "), matrices sent " << (double)s.mMatricesSent / n << ", flushes " << s.mFlushes << ", commands by type (simple/material/mask/glow/spec/specmask/specglow/"
            << "norm/normmask/normglow/normspec/nsmask/nsglow) " << per_type << " | stale check: " << s.mCheckRuns << " runs over " << s.mCheckFrags << " fragments found " << s.mStaleAddr << " stale buffer pairs, "
            << s.mStaleSlot << " stale texture slots, " << s.mStaleCmd << " stale command lists | table: " << sGeo.mHigh << " slots used, " << sGeo.mFree.size() << " free, " << sGeo.mRetired.size()
            << " retired, " << sGeo.mFragCount << " fragments, " << s.mRetains << " retains, " << s.mReleases << " releases (" << s.mReleaseUnknown << " unknown), " << s.mOverflow << " overflows, "
            << s.mScratchFail << " scratch failures, " << s.mNotInFrame << " prepares outside a frame, " << s.mDrawStale << " draws without this frame's prepare, " << s.mDrawNoProgram << " draws without the program" << LL_ENDL;
        RK_DIAG("VkScene") << "scene geometry table, opaque rigged commands a frame " << (double)sGeo.mRCmdsFrame / n << ", of them drawing a simplified list " << (double)sGeo.mRLodCmds / n << " (triangles " << (double)sGeo.mRLodTrisFull / n
            << " -> " << (double)sGeo.mRLodTris / n << " a frame); D5 step 1 (RK_VK_RIGMERGE " << (rig_merge_on() ? 1 : 0) << "): rigged runs listed a frame " << (double)sGeo.mRRunsListed / n << ", draws issued " << (double)sGeo.mRDrawsIssued / n
            << ", runs skipped (buffer moved or gone since the prepare) " << sGeo.mRRunsStale << "; rigged alpha (step 3): commands " << (double)sGeo.mRAlphaCmds / n << " a frame in " << (double)sGeo.mRAlphaDraws / n << " indirect draws; persistent rigged rows (step 4, RK_VK_RIGROWS " << (rig_rows_env_on() ? 1 : 0)
            << "): palette marks written " << (double)sGeo.mRowsMarked / n << " a frame, rows already marked " << (double)sGeo.mRowsKept / n << LL_ENDL;
        sGeo.mRowsMarked = sGeo.mRowsKept = 0;
        sGeo.mRCmdsFrame = sGeo.mRLodCmds = sGeo.mRLodTris = sGeo.mRLodTrisFull = 0;
        sGeo.mRRunsListed = sGeo.mRDrawsIssued = sGeo.mRRunsStale = sGeo.mRAlphaCmds = sGeo.mRAlphaDraws = 0;
        if (timed)
        {
            RK_DIAG("VkScene") << "scene geometry table, worker time per frame (us): prepare " << (double)s.mNsPrepare / 1000.0 / n << " = pins " << (double)s.mNsPins / 1000.0 / n << " + matrices "
                << (double)s.mNsMatrices / 1000.0 / n << " + buffer events " << (double)s.mNsEvents / 1000.0 / n << " + listing " << (double)s.mNsList / 1000.0 / n << " (of it rebuilds "
                << (double)s.mNsRebuild / 1000.0 / n << ") + stale check " << (double)s.mNsCheck / 1000.0 / n << " + command copy " << (double)s.mNsCopy / 1000.0 / n << " (static commands " << (double)s.mNsStatic / 1000.0 / n << "), reclaim and derived list " << (double)s.mNsDerive / 1000.0 / n << ", rigged bindings and palettes "
                << (double)s.mNsRigged / 1000.0 / n << "; retain " << (double)s.mNsRetain / 1000.0 / n
                << ", release " << (double)s.mNsRelease / 1000.0 / n << ", texture updates " << (double)s.mNsTexUpdate / 1000.0 / n << "; draw records " << (double)s.mNsDraw / 1000.0 / n << " (matrices "
                << (double)s.mNsDrawMatrices / 1000.0 / n << ", state " << (double)s.mNsDrawState / 1000.0 / n << ", draw call " << (double)s.mNsDrawCall / 1000.0 / n << ")" << LL_ENDL;
        }
    }
}

// kind 22: one pass type, with the program the viewer bound
// RK_VK_PROBE=1: the first time of each reason a scene table draw returns early, with the numbers that matter (found on Linux, where every opaque draw of the G-buffer pass was dropped)
static void geo_why(const char* why, U32 type, U64 a = 0, U64 b = 0)
{
    static const bool on = getenv("RK_VK_PROBE") != nullptr;
    if (!on)
    {
        return;
    }
    static std::set<std::string> told;
    if (told.insert(why).second)
    {
        LL_INFOS("VkProbe") << "geo_draw returns early: " << why << " (type " << type << ", values " << a << " " << b << ")" << LL_ENDL;
    }
}

void geo_draw(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    GeoStats& s = sGeo.mS;
    const U32 type = h.mPass;
    const bool rigged_draw = type >= kGeoTypes && type < 2 * kGeoTypes;       // S4 B: the rigged variants of the 13 types
    if (!sGeo.mReady || type >= 2 * kGeoTypes)
    {
        geo_why(sGeo.mReady ? "type out of range" : "scene table not ready", type);
        return;
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    if (sGeo.mPreparedFrame != frame_now)
    {
        ++s.mDrawStale;
        geo_why("no prepare for this frame", type, sGeo.mPreparedFrame, frame_now);
        return;
    }
    U32 count = 0;
    const bool ds_draw = h.mFragment == 1;      // P3: the double sided rows of the type (the viewer turned culling off for this record)
    if (rigged_draw)
    {
        if (!sGeo.mRCommands.mPtr)
        {
            return;
        }
        for (const GeoState::RDraw& d : sGeo.mRDraws[type - kGeoTypes])
        {
            count += d.mDs == ds_draw ? d.mCount : 0u;
        }
    }
    else
    {
        count = ds_draw ? sGeo.mDsCount[type] : sGeo.mCount[type];
        if (count == 0 || !sGeo.mCommands.mPtr)
        {
            geo_why(count == 0 ? "static type has no commands" : "no command buffer", type, count, ds_draw);
            return;
        }
    }
    if (count == 0)
    {
        geo_why("rigged type has no commands", type);
        return;
    }
    geo_why("a type has commands and goes on to the program checks", type, count);
    const bool timed = geo_timed();
    const auto t_all = std::chrono::steady_clock::now();
    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (!program || !program->isValid() || !r.bindlessAvailable())
    {
        ++s.mDrawNoProgram;
        {
            // the first time of each reason: why a draw of the scene table was dropped (found on Linux, where every opaque draw was)
            static std::set<std::string> told;
            const std::string why = !program ? std::string("no program bound") : program->getName() + (!program->isValid() ? ": program not valid" : ": bindless tables not available");
            if (told.insert(why).second)
            {
                LL_WARNS("VkScene") << "geo_draw: a scene table draw (type " << type << ", " << count << " commands) is dropped: " << why << LL_ENDL;
            }
        }
        return;
    }
    const Program::PacketUniforms& pu = program->packetUniforms();
    if (pu.mTable == ~0u)
    {
        ++s.mDrawNoProgram;
        {
            static std::set<std::string> told;
            const std::string why = program->getName() + ": no packet table uniform";
            if (told.insert(why).second)
            {
                LL_WARNS("VkScene") << "geo_draw: a scene table draw (type " << type << ", " << count << " commands) is dropped: " << why << LL_ENDL;
            }
        }
        return;
    }
    // the pass's matrices for the region matrix slots of this frame: made once for a view and projection (the draw records of a frame, 26 of them, share them: they were made again for each, 7 us a record)
    auto t0 = std::chrono::steady_clock::now();
    const F32* view = (const F32*)blob;
    const F32* proj = view + 16;
    const U32 slots = sGeo.mMaxSlot + 1;
    static struct SharedModels { U64 mFrame = ~0ull, mPrepares = ~0ull; U32 mSlots = 0; F32 mVP[32] = {}; Renderer::ScratchAlloc mModels; } shared;
    Renderer::ScratchAlloc models;
    const bool reuse = shared.mFrame == frame_now && shared.mPrepares == s.mPrepares && shared.mSlots == slots && memcmp(shared.mVP, view, sizeof(shared.mVP)) == 0 && shared.mModels.mPtr && shared.mModels.mAddress;
    if (reuse)
    {
        models = shared.mModels;
    }
    else
    {
        models = r.allocVertexScratch(176 * (size_t)slots);
        if (!models.mPtr || !models.mAddress)
        {
            ++s.mScratchFail;
            return;
        }
    }
    Context::instance().flight(Context::FL_GEO_DRAW, (unsigned long long)type, (unsigned long long)count, (unsigned long long)models.mAddress, (unsigned long long)slots);
    {
        // a timestamp stamp per table draw type: the device lost report ("the GPU is inside [...]") names the type when the stuck pass is the G-buffer pass (the pass was one lump)
        static U32 tags[2 * kGeoTypes] = {};
        static bool made[2 * kGeoTypes] = {};
        if (!made[type])
        {
            made[type] = true;
            tags[type] = Context::stampTag(std::string("scene table draw, type ") + std::to_string(type % kGeoTypes) + (rigged_draw ? " rigged" : ""));
        }
        Context::instance().gpuStamp(tags[type]);
    }
    if (!reuse)
    {
        F32* out = (F32*)models.mPtr;
        memset(out, 0, 176 * (size_t)slots);
        geo_matrix(view, proj, nullptr, out);               // slot 0: the view alone
        for (U32 slot = 1; slot < slots; ++slot)
        {
            if (sGeo.have(slot))
            {
                geo_slot_matrix(view, proj, sGeo.region(slot), sGeo.anchor(slot), out + 44 * (size_t)slot);
            }
        }
        shared.mFrame = frame_now;
        shared.mPrepares = s.mPrepares;
        shared.mSlots = slots;
        memcpy(shared.mVP, view, sizeof(shared.mVP));
        shared.mModels = models;
    }
    // <FS> velocity fold step 3: the model matrices of the slots that moved since the viewer frame before (this frame's and last frame's, 64 bytes each; slot s at 2s and 2s + 1), all zero for the others: the G-buffer
    // programs with GB_MOTION read it to write the motion of a moving object (a slot whose last matrix has no 1 in its corner did not move: those pixels keep the camera's motion)
    Renderer::ScratchAlloc motion;
    if (pu.mMotion != ~0u)
    {
        static struct SharedMotion { U64 mFrame = ~0ull, mPrepares = ~0ull; U32 mSlots = 0; Renderer::ScratchAlloc mTab; } sharedMotion;
        if (sharedMotion.mFrame == frame_now && sharedMotion.mPrepares == s.mPrepares && sharedMotion.mSlots == slots && sharedMotion.mTab.mPtr && sharedMotion.mTab.mAddress)
        {
            motion = sharedMotion.mTab;
        }
        else
        {
            motion = r.allocVertexScratch(128 * (size_t)slots);
            if (!motion.mPtr || !motion.mAddress)
            {
                ++s.mScratchFail;
                return;
            }
            F32* tab = (F32*)motion.mPtr;
            memset(tab, 0, 128 * (size_t)slots);
            for (U32 slot = 1; slot < slots; ++slot)
            {
                if (sGeo.have(slot) && memcmp(sGeo.region(slot), sGeo.prevRegion(slot), 64) != 0)
                {
                    F32* entry = tab + 32 * (size_t)slot;
                    memcpy(entry, sGeo.region(slot), 64);
                    memcpy(entry + 16, sGeo.prevRegion(slot), 64);
                    entry[16 + 15] = 1.f;       // (the flag: an affine matrix has a 1 there anyway)
                }
            }
            sharedMotion.mFrame = frame_now;
            sharedMotion.mPrepares = s.mPrepares;
            sharedMotion.mSlots = slots;
            sharedMotion.mTab = motion;
        }
    }
    // C5: the texture matrices of the slots (the raw matrices the viewer sent; a texture animation's slot holds its parameters, slot 0 the clock), once for the frame's records
    static struct SharedTexmats { U64 mFrame = ~0ull, mPrepares = ~0ull; U32 mSlots = 0; Renderer::ScratchAlloc mTex; } sharedTex;
    Renderer::ScratchAlloc texmats;
    if (pu.mTexmats != ~0u)
    {
        if (sharedTex.mFrame == frame_now && sharedTex.mPrepares == s.mPrepares && sharedTex.mSlots == slots && sharedTex.mTex.mPtr && sharedTex.mTex.mAddress)
        {
            texmats = sharedTex.mTex;
        }
        else
        {
            texmats = r.allocVertexScratch(64 * (size_t)slots);
            if (texmats.mPtr && texmats.mAddress)
            {
                F32* tex = (F32*)texmats.mPtr;
                for (U32 slot = 0; slot < slots; ++slot)
                {
                    F32* t = tex + 16 * (size_t)slot;
                    if (slot && sGeo.have(slot))
                    {
                        memcpy(t, sGeo.region(slot), 64);
                    }
                    else
                    {
                        memset(t, 0, 64);
                        t[0] = t[5] = t[10] = t[15] = 1.f;
                    }
                }
                RKVkTexAnim::writeSlot0(tex);
                sharedTex.mFrame = frame_now;
                sharedTex.mPrepares = s.mPrepares;
                sharedTex.mSlots = slots;
                sharedTex.mTex = texmats;
            }
            else
            {
                texmats = Renderer::ScratchAlloc();
                ++s.mScratchFail;
            }
        }
    }
    if (timed) s.mNsDrawMatrices += geo_ns(t0);
    t0 = std::chrono::steady_clock::now();
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache;
    VertexInput& vi = vi_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used_cache.clear();
    const bool persistent_rows = rigged_draw && sGeo.mRigRowsFrame;       // D5 step 4: the rigged commands name rows of the persistent table, the palettes come from the frame's id table
    const U64 table_address = (rigged_draw && !persistent_rows) ? (U64)sGeo.mRTable.mAddress : (U64)sGeo.mRowsGpu.mAddress, models_address = (U64)models.mAddress;
    if (!table_address || (persistent_rows && (pu.mPalIds == ~0u || !sGeo.mPalIdTable.mAddress)))
    {
        geo_why("no rows address for the frame's draws", type, table_address, persistent_rows);
        ++s.mScratchFail;       // (no rows for this frame's draws: nothing reads the scene table itself, so there is nothing to fall back to; a rigged program without the id table would read a row's id as an address)
        return;
    }
    Context::instance().flight(Context::FL_GEO_DRAW, 100ull + type, table_address, 1ull, (unsigned long long)count);       // (a static or rigged type draw: its rows, copied for the frame)
    const S32 table_words[2] = { (S32)(U32)table_address, (S32)(U32)(table_address >> 32) };
    const S32 models_words[2] = { (S32)(U32)models_address, (S32)(U32)(models_address >> 32) };
    program->setFloatsAt(pu.mTable, reinterpret_cast<const F32*>(table_words), 2, 1);
    if (pu.mProj != ~0u)
    {   // a rigged program projects its eye space position with the projection of this pass (the matrices of the models table were made from the same one)
        program->setFloatsAt(pu.mProj, proj, 16, 1);
    }
    if (persistent_rows)
    {
        const U64 palids_address = (U64)sGeo.mPalIdTable.mAddress;
        const S32 palids_words[2] = { (S32)(U32)palids_address, (S32)(U32)(palids_address >> 32) };
        program->setFloatsAt(pu.mPalIds, reinterpret_cast<const F32*>(palids_words), 2, 1);
    }
    if (pu.mModels != ~0u)
    {
        program->setFloatsAt(pu.mModels, reinterpret_cast<const F32*>(models_words), 2, 1);
    }
    if (pu.mMotion != ~0u && motion.mAddress)
    {   // velocity fold step 3: the motion table of the frame
        const U64 motion_address = (U64)motion.mAddress;
        const S32 motion_words[2] = { (S32)(U32)motion_address, (S32)(U32)(motion_address >> 32) };
        program->setFloatsAt(pu.mMotion, reinterpret_cast<const F32*>(motion_words), 2, 1);
    }
    if (pu.mTexmats != ~0u && texmats.mAddress)
    {   // C5: the texture matrices of the slots (a row's pad.x names one; 0 = none)
        const U64 texmats_address = (U64)texmats.mAddress;
        const S32 texmats_words[2] = { (S32)(U32)texmats_address, (S32)(U32)(texmats_address >> 32) };
        program->setFloatsAt(pu.mTexmats, reinterpret_cast<const F32*>(texmats_words), 2, 1);
    }
    if (pu.mPbr != ~0u && sGeo.mPbrT)
    {   // S6 X4: the glTF passes read their PBR rows
        const U64 pbr_address = (U64)sGeo.mPbrTable.mAddress;
        const S32 pbr_words[2] = { (S32)(U32)pbr_address, (S32)(U32)(pbr_address >> 32) };
        program->setFloatsAt(pu.mPbr, reinterpret_cast<const F32*>(pbr_words), 2, 1);
    }
    if (!prepare_draw(vi, used_cache))
    {
        unsigned long long refused[6] = {};
        refusals(refused);
        geo_why("prepare_draw refused (see the counters: no program, no target, no vertex input, no element, renderer refused, not in a frame)", type, refused[1], refused[5]);
        static int logged = 0;
        if (getenv("RK_VK_PROBE") && ++logged <= 20)
        {
            LL_INFOS("VkProbe") << "prepare_draw refusal counters: no program " << refused[0] << ", no target " << refused[1] << ", no vertex input " << refused[2] << ", no element "
                                << refused[3] << ", renderer refused " << refused[4] << ", not in a frame " << refused[5] << LL_ENDL;
        }
        return;
    }
    geo_why("prepare_draw accepted: the type is drawn", type, count);
    if (rigged_draw && !sGeo.mRLodNames.empty())
    {
        ensure_buffers_current(sGeo.mRLodNames, 0);          // item E: the simplified lists' data written by the main thread is recorded before the draws read it
    }
    geo_flush_if_needed();
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLES));
    r.bindlessFlush();
    if (timed) s.mNsDrawState += geo_ns(t0);
    t0 = std::chrono::steady_clock::now();
    // <FS> shaders family 3 (doc/vulkan/SHADERS-F3-gbuffer.md): the floor of the G-buffer pass. rt-debug.txt gfloor (temporary, a measuring key; 1 = normal, also when the line is missing):
    // 2 = every command of the table draws is made empty (the cost of the draws alone), 3 = a zero scissor round the draws (the vertex work runs, every triangle is thrown away before it is rasterised).
    static WorkerDebugKey floor_key = { "gfloor", 1, {} };
    const S32 floor_mode = worker_debug_key(floor_key);
    S32 floor_scissor[4] = {};
    const bool floor_scissor_was = r.getScissorEnabled();
    r.getScissor(floor_scissor);
    if (floor_mode == 3)
    {
        r.setScissor(0, 0, 0, 0);
        r.setScissorEnabled(true);
    }
    struct FloorRestore
    {
        Renderer& mR;
        const bool mOn;
        const bool mWas;
        const S32* mBox;
        ~FloorRestore()
        {
            if (mOn)
            {
                mR.setScissor(mBox[0], mBox[1], mBox[2], mBox[3]);
                mR.setScissorEnabled(mWas);
            }
        }
    } floor_restore = { r, floor_mode == 3, floor_scissor_was, floor_scissor };
    if (rigged_draw)
    {
        U32 drawn = 0, runs = 0;
        const std::vector<GeoState::RDraw>& rdraws = sGeo.mRDraws[type - kGeoTypes];
        for (size_t di = 0; di < rdraws.size(); ++di)
        {
            const GeoState::RDraw& d = rdraws[di];
            if (d.mDs != ds_draw)
            {
                continue;
            }
            Buf* ib = packet_buffer(d.mIbName);
            if (!ib || !ib->mVk.valid())
            {
                continue;
            }
            U32 draw_first = d.mFirst, draw_count = d.mCount;
            if (d.mBaked)
            {
                // D5 step 1: the commands carry the arena offset in their first index: the block is bound at offset 0, and the following runs of the same block whose commands follow on are drawn with this one. A
                // buffer that moved or went since the prepare is skipped (its commands would read the wrong indices).
                if (ib->mVk.mBuffer != d.mBlock || ib->mArena.mOffset != d.mBase)
                {
                    ++sGeo.mRRunsStale;
                    continue;
                }
                while (di + 1 < rdraws.size())
                {
                    const GeoState::RDraw& e = rdraws[di + 1];
                    if (e.mDs != ds_draw || !e.mBaked || e.mBlock != d.mBlock || e.mFirst != draw_first + draw_count)
                    {
                        break;
                    }
                    Buf* eb = packet_buffer(e.mIbName);
                    if (!eb || !eb->mVk.valid() || eb->mVk.mBuffer != e.mBlock || eb->mArena.mOffset != e.mBase)
                    {
                        break;      // (it is skipped or counted stale by its own turn)
                    }
                    draw_count += e.mCount;
                    ++di;
                }
                r.setIndexBuffer(d.mBlock, 0, VK_INDEX_TYPE_UINT16);
            }
            else
            {
                r.setIndexBuffer(ib->mVk.mBuffer, ib->mArena.mOffset, VK_INDEX_TYPE_UINT16);
            }
            VkBuffer cmd_buffer = sGeo.mRCommands.mBuffer;
            VkDeviceSize cmd_offset = sGeo.mRCommands.mOffset + (VkDeviceSize)draw_first * sizeof(VkDrawIndexedIndirectCommand);
            if (floor_mode == 2)
            {
                Renderer::ScratchAlloc empty = r.allocVertexScratch(sizeof(VkDrawIndexedIndirectCommand) * (size_t)draw_count);
                if (empty.mPtr)
                {
                    memcpy(empty.mPtr, (const U8*)sGeo.mRCommands.mPtr + (size_t)draw_first * sizeof(VkDrawIndexedIndirectCommand), sizeof(VkDrawIndexedIndirectCommand) * (size_t)draw_count);
                    VkDrawIndexedIndirectCommand* e = (VkDrawIndexedIndirectCommand*)empty.mPtr;
                    for (U32 c = 0; c < draw_count; ++c)
                    {
                        e[c].indexCount = 0;
                    }
                    cmd_buffer = empty.mBuffer;
                    cmd_offset = empty.mOffset;
                }
            }
            if (r.drawPacketsIndexed(nullptr, draw_count, cmd_buffer, cmd_offset))
            {
                drawn += draw_count;
                ++runs;
                ++sGeo.mRDrawsIssued;
            }
        }
        if (drawn)
        {
            if (sStatsEnabled)
            {
                sStats.mDone += drawn;
            }
        }
        else
        {
            ++sStats.mRendererRefused;
        }
        sDraws += runs;
        sDrawsTotal += runs;
    }
    else
    {
        VkBuffer cmd_buffer = sGeo.mCommands.mBuffer;
        VkDeviceSize cmd_offset = sGeo.mCommands.mOffset + (VkDeviceSize)(ds_draw ? sGeo.mDsFirst[type] : sGeo.mFirst[type]) * sizeof(VkDrawIndirectCommand);
        if (floor_mode == 2)
        {
            Renderer::ScratchAlloc empty = r.allocVertexScratch(sizeof(VkDrawIndirectCommand) * (size_t)count);
            if (empty.mPtr)
            {
                memcpy(empty.mPtr, (const U8*)sGeo.mCommands.mPtr + (size_t)(ds_draw ? sGeo.mDsFirst[type] : sGeo.mFirst[type]) * sizeof(VkDrawIndirectCommand), sizeof(VkDrawIndirectCommand) * (size_t)count);
                VkDrawIndirectCommand* e = (VkDrawIndirectCommand*)empty.mPtr;
                for (U32 c = 0; c < count; ++c)
                {
                    e[c].vertexCount = 0;
                }
                cmd_buffer = empty.mBuffer;
                cmd_offset = empty.mOffset;
            }
        }
        const U32 first_command = ds_draw ? sGeo.mDsFirst[type] : sGeo.mFirst[type];
        bool drawn_ok = false;
        if (!sGeo.mIBlock.empty() && first_command + count <= sGeo.mIBlock.size() && geo_indexed_program(program->getName()))
        {
            // <FS> a run of commands in one arena block is one indirect draw; a command with no block keeps the plain form
            static U64 s_records = 0, s_commands = 0, s_spans = 0, s_plain = 0;
            drawn_ok = true;
            const Renderer::ScratchAlloc& indexed_commands = sGeo.mICommands;
            for (U32 a = 0; a < count; )
            {
                const VkBuffer block = sGeo.mIBlock[first_command + a];
                U32 b = a + 1;
                while (b < count && sGeo.mIBlock[first_command + b] == block)
                {
                    ++b;
                }
                if (block)
                {
                    r.setIndexBuffer(block, 0, VK_INDEX_TYPE_UINT16);
                    drawn_ok = r.drawPacketsIndexed(nullptr, b - a, indexed_commands.mBuffer, indexed_commands.mOffset + (VkDeviceSize)(first_command + a) * sizeof(VkDrawIndexedIndirectCommand)) && drawn_ok;
                }
                else
                {
                    drawn_ok = r.drawPackets(nullptr, b - a, cmd_buffer, cmd_offset + (VkDeviceSize)a * sizeof(VkDrawIndirectCommand)) && drawn_ok;
                    s_plain += b - a;
                }
                ++s_spans;
                a = b;
            }
            s_commands += count;
            if (rk_diag_on() && ++s_records % 3000 == 0)
            {
                RK_DIAG("VkScene") << "indexed scenery draws over 3000 records: " << (double)s_commands / 3000.0 << " commands a record in " << (double)s_spans / 3000.0 << " indirect draws, "
                    << s_plain << " commands drawn the plain way" << LL_ENDL;
                s_commands = s_spans = s_plain = 0;
            }
        }
        else
        {
            drawn_ok = r.drawPackets(nullptr, count, cmd_buffer, cmd_offset);
        }
        if (drawn_ok)
        {
            if (sStatsEnabled)
            {
                sStats.mDone += count;
            }
        }
        else
        {
            ++sStats.mRendererRefused;
        }
        if (floor_mode == 4)
        {
            // 4 = the same draws a second time against the depth the first one wrote (less or equal, no depth write): the fragment shader then runs once for each visible pixel, so the second pass costs what the
            // pass would cost with no overshading. (first draw minus second = the most a depth pre-pass could win, before its own cost)
            const DepthStencilState saved_depth = r.getDepthStencilState();
            DepthStencilState again = saved_depth;
            again.mDepthTest = true;
            again.mDepthWrite = false;
            again.mDepthOp = VK_COMPARE_OP_LESS_OR_EQUAL;
            r.setDepthStencilState(again);
            r.drawPackets(nullptr, count, cmd_buffer, cmd_offset);
            r.setDepthStencilState(saved_depth);
        }
        sDraws += count;
        sDrawsTotal += count;
    }
    if (timed) s.mNsDrawCall += geo_ns(t0);
    ++s.mDrawRecords;
    ++s.mDrawCalls[type % kGeoTypes];
    if (timed)
    {
        const U64 ns = geo_ns(t_all);
        s.mNsDraw += ns;
        s.mDrawNs[type % kGeoTypes] += ns;
    }
}

// kind 29 (S5a, doc/vulkan/S5-design.md): the alpha pass drawn from the scene table. mEntries == 0: the pass begins, blob = 32 floats (the view and the projection matrix of the pass): the matrices (modelview,
// modelview * projection, normal; and the raw texture matrices) of the slots the prepare of the frame knew are made once and shared by the runs that follow. mEntries > 0: one run, drawn with the pull
// program the viewer bound (alphaPullV with the lit or the fullbright alpha fragment shader); blob = mEntries x AlphaRange { fragment handle, first alpha item, count }: the ranges of the fragments'
// alpha items (their own command list, in item order) the run draws, in order.
struct AlphaStats
{
    U64 mRecords = 0, mRanges = 0, mCmds = 0, mStale = 0, mNoProgram = 0, mScratchFail = 0, mBadRange = 0, mUnknown = 0, mTables = 0, mRefused = 0, mSafetyChecks = 0, mSafetyHits = 0, mZeroStatic = 0, mZeroRigged = 0;
    U64 mNsAll = 0, mNsTables = 0, mNsCopy = 0, mNsState = 0, mNsDraw = 0, mLast = 0;
    U64 mNsRanges = 0, mNsStamp = 0, mNsUniforms = 0, mNsPrepare = 0, mNsBindless = 0, mNsProgram = 0;      // S6 census: the parts of 'ranges' and 'state'
} sAlphaS;
static struct AlphaPass
{
    U64 mFrame = ~0ull, mPrepares = ~0ull;
    F32 mVP[32] = {};
    Renderer::ScratchAlloc mModels, mTexmats, mMotion;        // (mMotion: the model matrices of the slots that moved, this frame's and last frame's: the not rigged blended programs with GB_MOTION read it as the G-buffer ones do)
} sAlphaPass;

// <FS> item C (doc/vulkan/PLAN-crowd-worker-and-gpu.md): the rows the runs of a frame draw are copies (the table is read by frames in flight). Each run used to copy its own into a scratch of its own, so the
// table address the pull program reads changed with every run, which made its whole loose uniform block (about 2 KB) dirty and copied into the ring again for every run (about 1,100 copies and 1.9 MB a
// frame in the crowd lap of 2026-11-04). Now the runs of a frame share one chunk: the rows are appended, the commands' first instance counts from the run's first row, and the address stays the same.
// RK_VK_ALPHA_ROWCHUNK=0 goes back to a scratch for each run.
static struct AlphaRowChunk
{
    Renderer::ScratchAlloc mAlloc;
    U64 mFrame = ~0ull;
    U32 mCapacity = 0, mUsed = 0;
} sAlphaChunk;

static bool alpha_rows_reserve(Renderer& r, U32 rows, U32& base, Renderer::ScratchAlloc& out)
{
    static const bool chunked = !(getenv("RK_VK_ALPHA_ROWCHUNK") && getenv("RK_VK_ALPHA_ROWCHUNK")[0] == '0');
    if (!chunked)
    {
        base = 0;
        out = r.allocVertexScratch(sizeof(GeoGpuG) * (size_t)rows);
        return out.mPtr && out.mAddress;
    }
    const U64 frame = Context::instance().getFrameNumber();
    if (sAlphaChunk.mFrame != frame || !sAlphaChunk.mAlloc.mPtr || sAlphaChunk.mUsed + rows > sAlphaChunk.mCapacity)
    {
        const U32 capacity = std::max<U32>(4096u, rows);
        Renderer::ScratchAlloc a = r.allocVertexScratch(sizeof(GeoGpuG) * (size_t)capacity);
        if (!a.mPtr || !a.mAddress)
        {
            return false;
        }
        sAlphaChunk.mAlloc = a;
        sAlphaChunk.mFrame = frame;
        sAlphaChunk.mCapacity = capacity;
        sAlphaChunk.mUsed = 0;
    }
    base = sAlphaChunk.mUsed;
    sAlphaChunk.mUsed += rows;
    out = sAlphaChunk.mAlloc;
    return true;
}

// <FS> P2 step 2: the rigged alpha items of a run (commands first .. first + count of the fragment): each item's persistent binding is resolved in this frame's palette table, its row gets the palette address and
// joints, its command the count and its simplified list (an item without a palette in the table draws nothing)
static void geo_alpha_resolve(GeoFrag& f, U32 first, U32 count)
{
    if (f.mARLodIb.size() != f.mARCmds.size())
    {
        f.mARLodIb.assign(f.mARCmds.size(), 0);
        f.mARLodCount.assign(f.mARCmds.size(), 0);
    }
    const bool table_is_this_frame = gFrameState.mPalFrame == sGeo.mViewerFrame && gFrameState.mPalIdFrame == sGeo.mViewerFrame;
    for (U32 c = first; c < first + count && c < f.mARCmds.size(); ++c)
    {
        const U32 item = f.mARItem[c];
        const U32 id = f.mRItemId[item];
        f.mARLodIb[c] = f.mRItemLodIb[item];
        f.mARLodCount[c] = f.mRItemLodCount[item];
        const U64 pal = (id != ~0u && table_is_this_frame) ? palette_id_address(id) : 0;
        if (pal)
        {
            const U32 joints = f.mRItemJoints[item];
            f.mPalAddr[item] = pal;
            f.mPalJoints[item] = joints;
            GeoGpuG& cpu_row = sGeo.mTCpu[f.mSlots[item]];
            if (sGeo.mRigRowsFrame)
            {
                // D5 step 4 (the alpha rows too): the row names its palette by id index, as the opaque rigged rows do; written to the persistent table only when it differs
                const U32 index = id & 0xFFFFFFu;
                if (cpu_row.mPalette[0] != index || cpu_row.mPalette[1] != 0xFFFFFFFFu || cpu_row.mJoints != joints)
                {
                    cpu_row.mPalette[0] = index; cpu_row.mPalette[1] = 0xFFFFFFFFu; cpu_row.mJoints = joints;
                    GeoGpuG& gpu_row = sGeo.mRowsG[f.mSlots[item]];
                    gpu_row.mPalette[0] = index; gpu_row.mPalette[1] = 0xFFFFFFFFu; gpu_row.mJoints = joints;
                    ++sGeo.mRowsMarked;
                }
                else
                {
                    ++sGeo.mRowsKept;
                }
            }
            else
            {
                cpu_row.mPalette[0] = (U32)pal; cpu_row.mPalette[1] = (U32)(pal >> 32); cpu_row.mJoints = joints;
            }
            f.mARCmds[c].indexCount = f.mARCount0[c];
        }
        else
        {
            f.mARCmds[c].indexCount = 0;
        }
    }
}

void geo_alpha_draw(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    GeoStats& s = sGeo.mS;
    AlphaStats& a = sAlphaS;
    if (!sGeo.mReady)
    {
        return;
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    if (sGeo.mPreparedFrame != frame_now)
    {
        ++a.mStale;
        return;
    }
    const bool timed = geo_timed();
    const auto t_all = std::chrono::steady_clock::now();
    Renderer& r = Renderer::instance();
    AlphaPass& pass = sAlphaPass;
    auto t0 = std::chrono::steady_clock::now();
    if (h.mEntries == 0)
    {
        // the pass begins: its tables
        const F32* view = (const F32*)blob;
        const F32* proj = view + 16;
        const U32 slots = std::max(sGeo.mMaxSlot, sGeo.mMaxSlotAll) + 1;       // (every slot a fragment names: the alpha groups are not all in the G-buffer list)
        pass.mModels = r.allocVertexScratch(176 * (size_t)slots);
        pass.mTexmats = r.allocVertexScratch(64 * (size_t)slots);
        pass.mMotion = r.allocVertexScratch(128 * (size_t)slots);
        if (!pass.mModels.mPtr || !pass.mModels.mAddress || !pass.mTexmats.mPtr || !pass.mTexmats.mAddress || !pass.mMotion.mPtr || !pass.mMotion.mAddress)
        {
            pass.mModels = Renderer::ScratchAlloc();
            pass.mTexmats = Renderer::ScratchAlloc();
            pass.mMotion = Renderer::ScratchAlloc();
            ++a.mScratchFail;
            return;
        }
        {
            // the slots that moved since the viewer frame before (as geo_draw makes it for the G-buffer programs): slot s at 2s (this frame's matrix) and 2s + 1 (last frame's, the 1 in its corner flags it), all zero for the others
            F32* tab = (F32*)pass.mMotion.mPtr;
            memset(tab, 0, 128 * (size_t)slots);
            for (U32 slot = 1; slot < slots; ++slot)
            {
                if (sGeo.have(slot) && memcmp(sGeo.region(slot), sGeo.prevRegion(slot), 64) != 0)
                {
                    F32* entry = tab + 32 * (size_t)slot;
                    memcpy(entry, sGeo.region(slot), 64);
                    memcpy(entry + 16, sGeo.prevRegion(slot), 64);
                    entry[16 + 15] = 1.f;
                }
            }
        }
        F32* out = (F32*)pass.mModels.mPtr;
        F32* tex = (F32*)pass.mTexmats.mPtr;
        memset(out, 0, 176 * (size_t)slots);
        geo_matrix(view, proj, nullptr, out);               // slot 0: the view alone
        for (U32 slot = 0; slot < slots; ++slot)
        {
            F32* t = tex + 16 * (size_t)slot;
            if (slot && sGeo.have(slot))
            {
                geo_slot_matrix(view, proj, sGeo.region(slot), sGeo.anchor(slot), out + 44 * (size_t)slot);
                memcpy(t, sGeo.region(slot), 64);         // (a texture matrix slot holds the raw matrix the viewer sent)
            }
            else
            {
                memset(t, 0, 64);
                t[0] = t[5] = t[10] = t[15] = 1.f;
            }
        }
        RKVkTexAnim::writeSlot0(tex);       // (slot 0 is never a matrix: the clock of the texture animations whose slots hold parameters)
        pass.mFrame = frame_now;
        pass.mPrepares = s.mPrepares;
        memcpy(pass.mVP, view, sizeof(pass.mVP));
        ++a.mTables;
        if (timed) a.mNsTables += geo_ns(t0);
        return;
    }
    if (pass.mFrame != frame_now || pass.mPrepares != s.mPrepares || !pass.mModels.mPtr || !pass.mTexmats.mPtr || !pass.mMotion.mPtr)
    {
        ++a.mStale;         // (a run without the pass's begin record of this frame)
        return;
    }
    t0 = std::chrono::steady_clock::now();
    Program* program = r.getProgram();
    if (!program || !program->isValid() || !r.bindlessAvailable())
    {
        ++a.mNoProgram;
        return;
    }
    const Program::PacketUniforms& pu = program->packetUniforms();
    if (pu.mTable == ~0u || pu.mModels == ~0u)
    {
        ++a.mNoProgram;
        return;
    }
    if (timed) a.mNsProgram += geo_ns(t0);
    struct Range { U32 mHandle, mFirst, mCount; };
    const Range* ranges = (const Range*)blob;
    const bool rigged_run = h.mPass == 1;       // S5d: the ranges are of the rigged alpha items (indexed draws)
    t0 = std::chrono::steady_clock::now();
    static thread_local std::vector<std::pair<GeoFrag*, Range>> todo;
    todo.clear();
    size_t total = 0;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        GeoFrag* f = geo_find(ranges[i].mHandle);
        if (!f)
        {
            ++a.mUnknown;
            continue;
        }
        if (f->mSafetyFrame != frame_now)
        {
            // safety at the point of use (once a fragment a frame): the buffers of its pairs, looked up by NAME now, must be the ones its rows were written with. A buffer whose storage moved or went
            // without an event reaching us would otherwise be read from its old address until the stale check of every 16th prepare: the GPU reads freed memory (device lost).
            f->mSafetyFrame = frame_now;
            ++a.mSafetyChecks;
            bool stale = false;
            for (size_t k = 0; k < f->mPairs.size(); ++k)
            {
                ResPair& p = f->mPairs[k];
                auto v = sGL.mBuffers.find(p.mVb);
                auto ib = sGL.mBuffers.find(p.mIb);
                const bool ok = v != sGL.mBuffers.end() && ib != sGL.mBuffers.end() && v->second.mVk.valid() && ib->second.mVk.valid() && v->second.mVk.mAddress && ib->second.mVk.mAddress;
                if (ok != p.mOk || (ok && (f->mAddr[2 * k] != (U64)v->second.mVk.mAddress || f->mAddr[2 * k + 1] != (U64)ib->second.mVk.mAddress)))
                {
                    p.mGen = ~0ull;         // (looked up again by the rebuild: the pointers may be stale)
                    stale = true;
                }
            }
            if (stale)
            {
                f->mDirtyPairs = true;
                f->mDirtyEntries = true;
                ++a.mSafetyHits;
            }
        }
        const bool first = f->mPinEpochSeen == ~0ull;
        if (first || f->mDirtyPairs || f->mDirtyEntries || f->mPinEpochSeen != sGeoPinEpoch)
        {
            geo_rebuild(*f, frame_now, first);
        }
        if (f->mDirtyEntries)
        {
            geo_rebuild(*f, frame_now, false);   // (a slot given back: the rows get the stand-in now, before they are read)
        }
        f->mListedFrame = frame_now;
        Range rg = ranges[i];
        const size_t avail = rigged_run ? f->mARCmds.size() : f->mACmds.size();
        if (rg.mFirst >= avail)
        {
            ++a.mBadRange;
            continue;
        }
        rg.mCount = std::min<U32>(rg.mCount, (U32)(avail - rg.mFirst));
        if (rigged_run && sGeo.mPersist)
        {
            geo_alpha_resolve(*f, rg.mFirst, rg.mCount);
        }
        todo.push_back({ f, rg });
        total += rg.mCount;
    }
    if (timed) a.mNsRanges += geo_ns(t0);
    if (total == 0)
    {
        return;
    }
    t0 = std::chrono::steady_clock::now();
    Renderer::ScratchAlloc cmds = r.allocVertexScratch((rigged_run ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand)) * total);
    if (!cmds.mPtr)
    {
        ++a.mScratchFail;
        return;
    }
    Renderer::ScratchAlloc icmds;                     // <FS> a static run's indexed forms (RK_VK_GEO_INDEXED)
    static thread_local std::vector<VkBuffer> iblocks;
    Renderer::ScratchAlloc alpha_rows;
    static thread_local std::vector<U32> lod_use;       // item E: per command of the record, the GL name of the simplified index buffer it draws from (0 = its own)
    static thread_local std::vector<U32> lod_names;
    // D5 step 3 (RK_VK_RIGMERGE): per command, the index buffer it draws from (GL name) and, when its arena offset is in the command's first index, the arena block: the draw binds a block once and draws the
    // consecutive commands of the block with one indirect draw. The commands stay in the order they were collected in (the alpha order); a multi draw executes its commands in order.
    static thread_local std::vector<U32> cmd_ib;
    static thread_local std::vector<VkBuffer> cmd_block;
    const bool merge_on = rig_merge_on();
    const bool persistent_alpha_rows = rigged_run && sGeo.mRigRowsFrame;       // D5 step 4: the alpha rows of rigged items stay in the persistent table too (no copy per record)
    if (persistent_alpha_rows && !geo_palid_table_refresh(r))
    {
        return;         // (no table for the palettes the alpha pass asked for: the run is not drawn)
    }
    if (rigged_run)
    {
        VkDrawIndexedIndirectCommand* out = (VkDrawIndexedIndirectCommand*)cmds.mPtr;
        lod_use.assign(total, 0);
        lod_names.clear();
        cmd_ib.assign(total, 0);
        cmd_block.assign(total, VK_NULL_HANDLE);
        // as the rigged G-buffer items: the rows the draw reads are copies made for this draw (the table is read by frames in flight). The scratch is write combined memory: it is only written (each command is
        // made in a local and stored once with its row's number; a read of it costs about a microsecond)
        U32 row_base = 0;
        GeoGpuG* rows = nullptr;
        if (persistent_alpha_rows)
        {
            // (nothing is copied: the commands name the items' rows in the persistent table)
        }
        else if (alpha_rows_reserve(r, (U32)total, row_base, alpha_rows))
        {
            rows = (GeoGpuG*)alpha_rows.mPtr + row_base;
        }
        else
        {
            alpha_rows = Renderer::ScratchAlloc();
            ++a.mScratchFail;
        }
        size_t at_cmd = 0;
        for (const auto& t : todo)
        {
            const VkDrawIndexedIndirectCommand* src = t.first->mARCmds.data() + t.second.mFirst;
            const GeoFrag* lf = t.first;
            for (U32 k = 0; k < t.second.mCount; ++k)
            {
                VkDrawIndexedIndirectCommand cmd = src[k];
                a.mZeroRigged += cmd.indexCount == 0 ? 1 : 0;       // (an item that draws nothing: no palette this frame, or its buffers are not usable)
                const U32 c = t.second.mFirst + k;
                if (cmd.indexCount && c < lf->mARLodIb.size() && lf->mARLodIb[c])
                {
                    Buf* lb = packet_buffer(lf->mARLodIb[c]);
                    if (lb && lb->mVk.valid() && lb->mVk.mAddress)        // (a list whose buffer is not on the GPU yet: the item's own list this frame)
                    {
                        cmd.indexCount = lf->mARLodCount[c];
                        cmd.firstIndex = 0;
                        lod_use[at_cmd + k] = lf->mARLodIb[c];
                        lod_names.push_back(lf->mARLodIb[c]);
                    }
                }
                if (merge_on)
                {
                    const U32 name = lod_use[at_cmd + k] ? lod_use[at_cmd + k] : lf->mPairs[lf->mPairOf[lf->mARItem[c]]].mIb;
                    cmd_ib[at_cmd + k] = name;
                    Buf* b = packet_buffer(name);
                    if (b && b->mVk.valid() && !(b->mArena.mOffset & 1))
                    {
                        cmd.firstIndex += (U32)(b->mArena.mOffset >> 1);
                        cmd_block[at_cmd + k] = b->mVk.mBuffer;
                    }
                }
                if (!persistent_alpha_rows)
                {
                    if (rows)
                    {
                        rows[at_cmd + k] = sGeo.mTCpu[cmd.firstInstance];
                    }
                    cmd.firstInstance = (U32)(row_base + at_cmd + k);
                }
                out[at_cmd + k] = cmd;
            }
            at_cmd += t.second.mCount;
        }
        if (!lod_names.empty())
        {
            ensure_buffers_current(lod_names, 0);          // (the lists' data written by the main thread is recorded before the draws read it)
        }
    }
    else
    {
        VkDrawIndirectCommand* out = (VkDrawIndirectCommand*)cmds.mPtr;
        VkDrawIndexedIndirectCommand* iout = nullptr;
        iblocks.clear();
        if (geo_indexed_on() && geo_indexed_alpha_program(program->getName()))
        {
            icmds = r.allocVertexScratch(sizeof(VkDrawIndexedIndirectCommand) * total);
            iout = (VkDrawIndexedIndirectCommand*)icmds.mPtr;
        }
        // a static run reads the rows of the device table by row number: only its commands are copied
        for (const auto& t : todo)
        {
            if (iout && t.first->mAICmds.size() >= (size_t)t.second.mFirst + t.second.mCount)
            {
                memcpy(iout + iblocks.size(), t.first->mAICmds.data() + t.second.mFirst, sizeof(VkDrawIndexedIndirectCommand) * (size_t)t.second.mCount);
                for (U32 k = 0; k < t.second.mCount; ++k)
                {
                    const U32 b = t.first->mABlock[t.second.mFirst + k];
                    iblocks.push_back(b < (U32)sGeoBlocks.size() ? sGeoBlocks[b] : VK_NULL_HANDLE);
                }
            }
            else
            {
                iout = nullptr;       // (a fragment built before the switch: the run goes the plain way)
            }
            const VkDrawIndirectCommand* src = t.first->mACmds.data() + t.second.mFirst;
            memcpy(out, src, sizeof(VkDrawIndirectCommand) * (size_t)t.second.mCount);
            for (U32 k = 0; k < t.second.mCount; ++k)
            {
                a.mZeroStatic += src[k].vertexCount == 0 ? 1 : 0;      // (an item that draws nothing: its buffers are not usable: missing from the picture; counted from the source, see above)
            }
            out += t.second.mCount;
        }
    }
    if (timed) a.mNsCopy += geo_ns(t0);
    t0 = std::chrono::steady_clock::now();
    {
        static U32 tags[4] = {};
        static bool made = false;
        if (!made)
        {
            made = true;
            tags[0] = Context::stampTag("scene table draw, alpha run");
            tags[1] = Context::stampTag("scene table draw, alpha run rigged");       // (the passes of the alpha pool: their own lines in the GPU time by pass)
            tags[2] = Context::stampTag("scene table draw, alpha run rigged fringe");
            tags[3] = Context::stampTag("scene table draw, alpha run depth only");
        }
        Context::instance().gpuStamp(tags[h.mFragment == 2 ? 3 : (h.mFragment == 1 ? 2 : (h.mPass == 1 ? 1 : 0))]);
    }
    Context::instance().flight(Context::FL_GEO_DRAW, 99ull, (unsigned long long)total, (unsigned long long)pass.mModels.mAddress, (unsigned long long)(sGeo.mMaxSlot + 1));
    if (timed) { a.mNsStamp += geo_ns(t0); t0 = std::chrono::steady_clock::now(); }
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache;
    VertexInput& vi = vi_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used_cache.clear();
    const U64 table_address = (rigged_run && !persistent_alpha_rows) ? (U64)alpha_rows.mAddress : (U64)sGeo.mRowsGpu.mAddress, models_address = (U64)pass.mModels.mAddress, texmats_address = (U64)pass.mTexmats.mAddress;
    if (!table_address || (persistent_alpha_rows && (pu.mPalIds == ~0u || !sGeo.mPalIdTable.mAddress)))
    {
        return;         // (no rows for this run: counted where the scratch failed; a rigged program without the id table would read a row's id as an address)
    }
    Context::instance().flight(Context::FL_GEO_DRAW, 98ull, table_address, 1ull, (unsigned long long)total);       // (the alpha run: its rows, copied for this draw)
    const S32 table_words[2] = { (S32)(U32)table_address, (S32)(U32)(table_address >> 32) };
    const S32 models_words[2] = { (S32)(U32)models_address, (S32)(U32)(models_address >> 32) };
    const S32 texmats_words[2] = { (S32)(U32)texmats_address, (S32)(U32)(texmats_address >> 32) };
    program->setFloatsAt(pu.mTable, reinterpret_cast<const F32*>(table_words), 2, 1);
    if (pu.mProj != ~0u)
    {   // the projection of the pass (its begin record's view and projection, from which the models table was made)
        program->setFloatsAt(pu.mProj, pass.mVP + 16, 16, 1);
    }
    if (persistent_alpha_rows)
    {
        const U64 palids_address = (U64)sGeo.mPalIdTable.mAddress;
        const S32 palids_words[2] = { (S32)(U32)palids_address, (S32)(U32)(palids_address >> 32) };
        program->setFloatsAt(pu.mPalIds, reinterpret_cast<const F32*>(palids_words), 2, 1);
    }
    program->setFloatsAt(pu.mModels, reinterpret_cast<const F32*>(models_words), 2, 1);
    if (pu.mMotion != ~0u)
    {   // a not rigged blended program with GB_MOTION: the motion table of the pass
        const U64 motion_address = (U64)pass.mMotion.mAddress;
        const S32 motion_words[2] = { (S32)(U32)motion_address, (S32)(U32)(motion_address >> 32) };
        program->setFloatsAt(pu.mMotion, reinterpret_cast<const F32*>(motion_words), 2, 1);
    }
    if (pu.mTexmats != ~0u)
    {
        program->setFloatsAt(pu.mTexmats, reinterpret_cast<const F32*>(texmats_words), 2, 1);
    }
    if (pu.mPbr != ~0u && sGeo.mPbrT)
    {
        const U64 pbr_address = (U64)sGeo.mPbrTable.mAddress;
        const S32 pbr_words[2] = { (S32)(U32)pbr_address, (S32)(U32)(pbr_address >> 32) };
        program->setFloatsAt(pu.mPbr, reinterpret_cast<const F32*>(pbr_words), 2, 1);
    }
    if (timed) { a.mNsUniforms += geo_ns(t0); t0 = std::chrono::steady_clock::now(); }
    if (!prepare_draw(vi, used_cache))
    {
        return;
    }
    geo_flush_if_needed();
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLES));
    if (timed) { a.mNsPrepare += geo_ns(t0); t0 = std::chrono::steady_clock::now(); }
    r.bindlessFlush();
    if (timed) { a.mNsBindless += geo_ns(t0); }
    if (timed) a.mNsState += geo_ns(t0);
    t0 = std::chrono::steady_clock::now();
    if (rigged_run)
    {
        // runs of one buffer pair: the index buffer bound, one indirect indexed draw
        size_t cursor = 0;
        U32 drawn = 0;
        if (merge_on)
        {
            // D5 step 3: runs of one arena block over the whole record (the commands are contiguous across the fragments' ranges); a command whose arena offset is odd or whose buffer is missing keeps the old way
            for (size_t g = 0; g < total; )
            {
                const VkBuffer block = cmd_block[g];
                size_t e = g + 1;
                if (block)
                {
                    while (e < total && cmd_block[e] == block)
                    {
                        ++e;
                    }
                    r.setIndexBuffer(block, 0, VK_INDEX_TYPE_UINT16);
                }
                else
                {
                    while (e < total && !cmd_block[e] && cmd_ib[e] == cmd_ib[g])
                    {
                        ++e;
                    }
                    Buf* ib = packet_buffer(cmd_ib[g]);
                    if (!ib || !ib->mVk.valid())
                    {
                        g = e;
                        continue;
                    }
                    r.setIndexBuffer(ib->mVk.mBuffer, ib->mArena.mOffset, VK_INDEX_TYPE_UINT16);
                }
                if (r.drawPacketsIndexed(nullptr, (U32)(e - g), cmds.mBuffer, cmds.mOffset + (VkDeviceSize)g * sizeof(VkDrawIndexedIndirectCommand)))
                {
                    drawn += (U32)(e - g);
                    ++sGeo.mRAlphaDraws;
                }
                else
                {
                    ++a.mRefused;
                    ++sStats.mRendererRefused;
                }
                g = e;
            }
        }
        else
        for (const auto& t : todo)
        {
            GeoFrag* f = t.first;
            U32 k = 0;
            while (k < t.second.mCount)
            {
                const U32 pair = f->mPairOf[f->mARItem[t.second.mFirst + k]];
                const U32 lod = lod_use[cursor + k];          // item E: the simplified list's buffer, 0 = the pair's own
                U32 e = k + 1;
                while (e < t.second.mCount && f->mPairOf[f->mARItem[t.second.mFirst + e]] == pair && lod_use[cursor + e] == lod)
                {
                    ++e;
                }
                Buf* ib = packet_buffer(lod ? lod : f->mPairs[pair].mIb);
                if (ib && ib->mVk.valid())
                {
                    r.setIndexBuffer(ib->mVk.mBuffer, ib->mArena.mOffset, VK_INDEX_TYPE_UINT16);
                    if (r.drawPacketsIndexed(nullptr, e - k, cmds.mBuffer, cmds.mOffset + (VkDeviceSize)(cursor + k) * sizeof(VkDrawIndexedIndirectCommand)))
                    {
                        drawn += e - k;
                    }
                    else
                    {
                        ++a.mRefused;
                        ++sStats.mRendererRefused;
                    }
                }
                k = e;
            }
            cursor += t.second.mCount;
        }
        if (drawn && sStatsEnabled)
        {
            sStats.mDone += drawn;
        }
        sGeo.mRAlphaCmds += total;
        sDraws += drawn;
        sDrawsTotal += drawn;
    }
    else
    {
    bool drawn_ok = true;
    if (icmds.mPtr && iblocks.size() == (size_t)total)
    {
        // the order is the picture: a draw for each stretch of commands in one arena block, nothing is moved
        static U64 s_records = 0, s_commands = 0, s_spans = 0;
        for (U32 first = 0; first < (U32)total; )
        {
            const VkBuffer block = iblocks[first];
            U32 end = first + 1;
            while (end < (U32)total && iblocks[end] == block)
            {
                ++end;
            }
            if (block)
            {
                r.setIndexBuffer(block, 0, VK_INDEX_TYPE_UINT16);
                drawn_ok = r.drawPacketsIndexed(nullptr, end - first, icmds.mBuffer, icmds.mOffset + (VkDeviceSize)first * sizeof(VkDrawIndexedIndirectCommand)) && drawn_ok;
            }
            else
            {
                drawn_ok = r.drawPackets(nullptr, end - first, cmds.mBuffer, cmds.mOffset + (VkDeviceSize)first * sizeof(VkDrawIndirectCommand)) && drawn_ok;
            }
            ++s_spans;
            first = end;
        }
        s_commands += total;
        if (rk_diag_on() && ++s_records % 3000 == 0)
        {
            RK_DIAG("VkScene") << "indexed see-through runs over 3000 records: " << (double)s_commands / 3000.0 << " commands a record in " << (double)s_spans / 3000.0 << " indirect draws" << LL_ENDL;
            s_commands = s_spans = 0;
        }
    }
    else
    {
        drawn_ok = r.drawPackets(nullptr, (U32)total, cmds.mBuffer, cmds.mOffset);
    }
    if (drawn_ok)
    {
        if (sStatsEnabled)
        {
            sStats.mDone += (U32)total;
        }
    }
    else
    {
        ++a.mRefused;
        ++sStats.mRendererRefused;
    }
    sDraws += (U32)total;
    sDrawsTotal += (U32)total;
    }
    if (timed) a.mNsDraw += geo_ns(t0);
    ++a.mRecords;
    a.mRanges += h.mEntries;
    a.mCmds += total;
    if (timed) a.mNsAll += geo_ns(t_all);
    if (a.mRecords - a.mLast >= 6000)
    {
        a.mLast = a.mRecords;
        const double n = (double)a.mRecords;
        std::string tail;
        if (timed)
        {
            tail = "; us per record: all " + std::to_string((double)a.mNsAll / 1000.0 / n) + " = tables " + std::to_string((double)a.mNsTables / 1000.0 / n) + " + ranges and copy " + std::to_string((double)a.mNsCopy / 1000.0 / n)
                + " + state " + std::to_string((double)a.mNsState / 1000.0 / n) + " + draw call " + std::to_string((double)a.mNsDraw / 1000.0 / n)
                + " (program check " + std::to_string((double)a.mNsProgram / 1000.0 / n) + ", ranges loop " + std::to_string((double)a.mNsRanges / 1000.0 / n) + ", stamp+flight " + std::to_string((double)a.mNsStamp / 1000.0 / n)
                + ", uniforms " + std::to_string((double)a.mNsUniforms / 1000.0 / n) + ", prepare_draw+vertex input " + std::to_string((double)a.mNsPrepare / 1000.0 / n) + ", bindless flush " + std::to_string((double)a.mNsBindless / 1000.0 / n) + ")";
        }
        RK_DIAG("VkScene") << "alpha runs (S5a), worker, over " << a.mRecords << " records: " << (double)a.mRanges / n << " ranges and " << (double)a.mCmds / n << " draws a record; pass tables made " << a.mTables
            << " times; stale (no prepare this frame) " << a.mStale << ", no program " << a.mNoProgram << ", scratch failures " << a.mScratchFail << ", unknown handles " << a.mUnknown << ", bad ranges " << a.mBadRange
            << ", refused " << a.mRefused << "; safety: " << a.mSafetyChecks << " fragment checks, " << a.mSafetyHits << " found a buffer moved or gone; items sent that draw nothing: " << a.mZeroStatic << " static (buffers not usable), " << a.mZeroRigged << " rigged (no palette or buffers not usable)" << tail << LL_ENDL;
    }
}

// kind 33 (S6 LV1): the light volumes of a deferred lighting pass. The program is the pull light program the viewer bound; each light is an 8 vertex triangle fan drawn as one indirect command whose instance is the
// light's row.
void on_light_volumes(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (!h.mEntries || !program || !program->isValid())
    {
        return;
    }
    const Program::PacketUniforms& pu = program->packetUniforms();
    if (pu.mLights == ~0u)
    {
        return;
    }
    const bool spot = h.mPass == 1;
    const size_t row_bytes = spot ? sizeof(RKVkBridge::SpotVolumeRow) : sizeof(RKVkBridge::LightVolumeRow);
    Renderer::ScratchAlloc rows = r.allocVertexScratch(row_bytes * h.mEntries);
    Renderer::ScratchAlloc cmds = r.allocVertexScratch(sizeof(VkDrawIndirectCommand) * h.mEntries);
    if (!rows.mPtr || !rows.mAddress || !cmds.mPtr)
    {
        return;
    }
    memcpy(rows.mPtr, blob, row_bytes * h.mEntries);
    if (spot)
    {   // the projected image: the GL name in the row becomes this frame's bindless slot
        RKVkBridge::SpotVolumeRow* sr = (RKVkBridge::SpotVolumeRow*)rows.mPtr;
        const RKVkBridge::SpotVolumeRow* src = (const RKVkBridge::SpotVolumeRow*)blob;
        for (U32 i = 0; i < h.mEntries; ++i)
        {
            sr[i].mTexture = packet_texture_slot(r, src[i].mTexture);
        }
    }
    VkDrawIndirectCommand* c = (VkDrawIndirectCommand*)cmds.mPtr;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        c[i] = { 8u, 1u, 0u, i };
    }
    static thread_local VertexInput vi;
    static thread_local std::vector<U32> used;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used.clear();
    const U64 address = (U64)rows.mAddress;
    const S32 words[2] = { (S32)(U32)address, (S32)(U32)(address >> 32) };
    program->setFloatsAt(pu.mLights, reinterpret_cast<const F32*>(words), 2, 1);
    if (!prepare_draw(vi, used))
    {
        return;
    }
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLE_FAN));
    if (spot)
    {
        r.bindlessFlush();
    }
    if (r.drawPackets(nullptr, h.mEntries, cmds.mBuffer, cmds.mOffset))
    {
        if (sStatsEnabled)
        {
            sStats.mDone += h.mEntries;
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    sDraws += h.mEntries;
    sDrawsTotal += h.mEntries;
}

// kind 41: the avatar impostors of a deferred pass. Blob: mEntries x ImpostorQuadRow (the GL names of the three images become this frame's bindless slots). The program is the viewer's "Deferred Impostor
// Shader", which has no table of its own: only its native stand-in (impostor.vert / impostor.frag, which declares rk_impostor_table) draws; with the family off or the stand-in not built nothing is drawn and the
// first such record is logged. One draw of 6 vertices a row, the row chosen by the instance.
void on_impostor_quads(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    Renderer& r = Renderer::instance();
    Program* old_program = r.getProgram();
    if (!h.mEntries || !old_program || !old_program->isValid())
    {
        return;
    }
    Program* program = r.getProgram();
    const Program::PacketUniforms& pu = program->packetUniforms();
    if (pu.mImpostors == ~0u)
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            LL_WARNS("VkScene") << "avatar impostors are not drawn: the program '" << program->getName() << "' has no rk_impostor_table (its native stand-in is off or not built: native_gbuffer, impostor.vert)" << LL_ENDL;
        }
        ++sStats.mNoProgram;
        return;
    }
    Renderer::ScratchAlloc rows = r.allocVertexScratch(sizeof(RKVkBridge::ImpostorQuadRow) * h.mEntries);
    Renderer::ScratchAlloc cmds = r.allocVertexScratch(sizeof(VkDrawIndirectCommand) * h.mEntries);
    if (!rows.mPtr || !rows.mAddress || !cmds.mPtr)
    {
        return;
    }
    memcpy(rows.mPtr, blob, sizeof(RKVkBridge::ImpostorQuadRow) * h.mEntries);
    RKVkBridge::ImpostorQuadRow* rr = (RKVkBridge::ImpostorQuadRow*)rows.mPtr;
    const RKVkBridge::ImpostorQuadRow* src = (const RKVkBridge::ImpostorQuadRow*)blob;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        rr[i].mDiffuse = packet_texture_slot(r, src[i].mDiffuse);
        rr[i].mNormal = packet_texture_slot(r, src[i].mNormal);
        rr[i].mSpecular = packet_texture_slot(r, src[i].mSpecular);
    }
    VkDrawIndirectCommand* c = (VkDrawIndirectCommand*)cmds.mPtr;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        c[i] = { 6u, 1u, 0u, i };
    }
    static thread_local VertexInput vi;
    static thread_local std::vector<U32> used;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used.clear();
    const U64 address = (U64)rows.mAddress;
    const S32 words[2] = { (S32)(U32)address, (S32)(U32)(address >> 32) };
    program->setFloatsAt(pu.mImpostors, reinterpret_cast<const F32*>(words), 2, 1);
    if (!prepare_draw(vi, used))
    {
        return;
    }
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLES));
    r.bindlessFlush();
    if (r.drawPackets(nullptr, h.mEntries, cmds.mBuffer, cmds.mOffset))
    {
        if (sStatsEnabled)
        {
            sStats.mDone += h.mEntries;
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    sDraws += h.mEntries;
    sDrawsTotal += h.mEntries;
}

// kind 31 (S5d): the palettes of this frame for the rigged alpha items. Blob: mEntries x { fragment handle, item (its number in the fragment's wire list), the palette's offset in the frame's shared list
// (~0u: none), joints }. The row of the item gets the palette address and joint count, its command the index count: an item without a binding this frame draws nothing (as the rigged G-buffer items).
void geo_alpha_palettes(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (!sGeo.mReady || sGeo.mPreparedFrame != Context::instance().getFrameNumber())
    {
        if (sGeo.mPersist)
        {
            ++RKVkBridge::sGeoPrepareDropped;       // P2: the changes in this record are lost: the viewer sends every binding again
        }
        return;
    }
    struct Binding { U32 mHandle, mItem, mOffset, mJoints, mLodIb, mLodCount; };
    const Binding* bindings = (const Binding*)blob;
    if (sGeo.mPersist)
    {
        // P2 step 2: the changes of the persistent bindings of the rigged alpha items (resolved when a run names them, geo_alpha_resolve)
        for (U32 i = 0; i < h.mEntries; ++i)
        {
            const Binding& b = bindings[i];
            GeoFrag* f = geo_find(b.mHandle);
            if (!f || b.mItem >= f->mItems.size() || b.mItem >= f->mARItemCmd.size() || f->mARItemCmd[b.mItem] == ~0u)
            {
                continue;
            }
            f->mRItemId[b.mItem] = b.mOffset;
            f->mRItemJoints[b.mItem] = b.mJoints;
            f->mRItemLodIb[b.mItem] = b.mLodIb;
            f->mRItemLodCount[b.mItem] = b.mLodCount;
        }
        return;
    }
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const Binding& b = bindings[i];
        GeoFrag* f = geo_find(b.mHandle);
        if (!f || b.mItem >= f->mItems.size() || b.mItem >= f->mARItemCmd.size() || f->mARItemCmd[b.mItem] == ~0u)
        {
            continue;
        }
        const U32 cmd = f->mARItemCmd[b.mItem];
        if (f->mARLodIb.size() != f->mARCmds.size())
        {
            f->mARLodIb.assign(f->mARCmds.size(), 0);
            f->mARLodCount.assign(f->mARCmds.size(), 0);
        }
        f->mARLodIb[cmd] = b.mLodIb;
        f->mARLodCount[cmd] = b.mLodCount;
        const U64 pal = b.mOffset != ~0u ? palette_address(b.mOffset) : 0;
        if (pal)
        {
            f->mPalAddr[b.mItem] = pal;
            f->mPalJoints[b.mItem] = b.mJoints;
            GeoGpuG& cpu_row = sGeo.mTCpu[f->mSlots[b.mItem]];
            cpu_row.mPalette[0] = (U32)pal; cpu_row.mPalette[1] = (U32)(pal >> 32); cpu_row.mJoints = b.mJoints;
            f->mARCmds[cmd].indexCount = f->mARCount0[cmd];
        }
        else
        {
            f->mARCmds[cmd].indexCount = 0;
        }
    }
}

void geo_dispatch(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    if (h.mKind == 31)
    {
        geo_alpha_palettes(h, blob);
    }
    else if (h.mKind == 29)
    {
        geo_alpha_draw(h, blob);
    }
    else if (h.mKind == 20)
    {
        geo_retain(h, blob);
    }
    else if (h.mKind == 21)
    {
        geo_prepare(h, blob);
    }
    else if (h.mKind == 22)
    {
        geo_draw(h, blob);
    }
    else if (h.mKind == 24)
    {
        geo_tex_update(h, blob);
    }
    else
    {
        const auto t0 = std::chrono::steady_clock::now();
        const U32* ids = (const U32*)blob;
        for (U32 i = 0; i < h.mEntries; ++i)
        {
            ++sGeo.mS.mReleases;
            sGeo.mS.mReleaseUnknown += geo_find(ids[i]) ? 0 : 1;
            geo_release(ids[i]);
        }
        sGeo.mS.mNsRelease += geo_ns(t0);
    }
}
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
// <FS> S7 H1 (doc/vulkan/S7-design.md section 4): Hi-Z occlusion. Kind 34 carries the boxes of the occlusion groups (HizBox, 32 bytes each) and the view-projection of the pass; the worker builds a max-depth
// pyramid of the depth target that is bound at that point of the frame (first level = half resolution; sizes are the floor of half like Vulkan's mip chain, texel p of a level covers texels 2p and 2p+1 of the one below and the last texel also the odd extra row / column), and tests every box
// with one thread: the nearest depth of its 8 corners against the largest depth of the pyramid texels its screen rectangle covers (a level where the rectangle spans at most 2 texels). One word a box
// goes to a slot of a ring of host-visible cached memory: bit 0 = occluded, bits 8-15 = the pyramid level used, bit 16 = cut by the near plane (visible), bit 17 = rectangle off the screen
// (occluded: no sample of it is drawn), bit 18 = beyond the far plane (visible), bit 19 = wholly behind the camera (occluded). The viewer reads the slot when the frame's fence has signalled (hiz_poll publishes the serial); nothing ever blocks.
// ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------

namespace
{
const char* kHizDownShader = R"GLSL(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D uSrc;
layout(set = 0, binding = 1, r32f) uniform writeonly image2D uDst;
layout(push_constant) uniform PC { ivec2 srcSize; ivec2 dstSize; int srcLod; } pc;
void main()
{
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= pc.dstSize.x || p.y >= pc.dstSize.y) return;
    ivec2 b = p * 2;
    ivec2 m = pc.srcSize - 1;
    // texel p covers source texels 2p and 2p+1; the last one also takes the odd extra source row / column (the level sizes are the floor of half, as Vulkan's mip chain)
    int nx = (p.x == pc.dstSize.x - 1 && (pc.srcSize.x & 1) == 1 && pc.srcSize.x > 1) ? 3 : 2;
    int ny = (p.y == pc.dstSize.y - 1 && (pc.srcSize.y & 1) == 1 && pc.srcSize.y > 1) ? 3 : 2;
    float d = 1.0;          // the reversed convention (1.0 near, 0.0 far): the farthest depth is the smallest
    for (int y = 0; y < ny; ++y)
        for (int x = 0; x < nx; ++x)
            d = min(d, texelFetch(uSrc, min(b + ivec2(x, y), m), pc.srcLod).r);
    imageStore(uDst, p, vec4(d));
}
)GLSL";
const char* kHizTestShader = R"GLSL(#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) uniform sampler2D uPyr;
struct Box { vec4 c; vec4 h; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Boxes { Box b[]; };
layout(buffer_reference, std430, buffer_reference_align = 4) writeonly buffer Out { uint o[]; };
layout(buffer_reference, std430, buffer_reference_align = 4) writeonly buffer Dbg { float f[]; };
// watch: the index of the box the bug hunt's watcher follows (0xFFFFFFFF: none), dbgLo / dbgHi: the address of its dump (0: none)
layout(push_constant) uniform PC { mat4 vp; uvec2 boxes; uvec2 outp; uint count; uint levels; vec2 depthSize; uint fine; uint watch; uint dbgLo; uint dbgHi; } pc;
// the depth convention (rkreversez.h): the viewer gives the reversed Vulkan projection in vp (clip z from w at the near plane to 0 at the far plane) and the pyramid holds reversed depths
#define BOX_NEAR_INIT (-1e9)
#define BOX_NEAR_MERGE(a, b) max(a, b)
#define PYR_FAR_INIT 1.0
#define PYR_FAR_MERGE(a, b) min(a, b)
#define CLIP_Z(cl) ((cl).z)
#define BEHIND_NEAR(z, w) ((z) > (w))
#define NO_SURFACE(d) ((d) <= 0.0)
#define OCCLUDED(box_near, pyr_far) ((box_near) < (pyr_far))
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= pc.count) return;
    const bool dump = (i == pc.watch) && ((pc.dbgLo | pc.dbgHi) != 0u);
    if (dump) { Dbg(uvec2(pc.dbgLo, pc.dbgHi)).f[420] = 0.0; }        // (no sampled dump yet)
    Box bx = Boxes(pc.boxes).b[i];
    bool water = (floatBitsToUint(bx.c.w) & 1u) != 0u;
    float minz = BOX_NEAR_INIT;        // the nearest depth of the box
    vec2 mn = vec2(1e9), mx = vec2(-1e9);
    uint behind = 0u;
    bool near_cut = false;
    for (int k = 0; k < 8; ++k)
    {
        vec3 s = vec3((k & 1) != 0 ? 1.0 : -1.0, (k & 2) != 0 ? 1.0 : -1.0, (k & 4) != 0 ? 1.0 : -1.0);
        vec4 cl = pc.vp * vec4(bx.c.xyz + s * bx.h.xyz, 1.0);
        float z = CLIP_Z(cl);
        if (cl.w <= 1e-4) { ++behind; near_cut = true; continue; }
        if (!water && BEHIND_NEAR(z, cl.w)) near_cut = true;
        vec2 uv = cl.xy / cl.w * 0.5 + 0.5;
        mn = min(mn, uv);
        mx = max(mx, uv);
        minz = BOX_NEAR_MERGE(minz, clamp(z / cl.w, 0.0, 1.0));
    }
    uint result = 0u;
    Out(pc.outp).o[3u * i + 1u] = 0u;
    Out(pc.outp).o[3u * i + 2u] = 0u;
    if (behind == 8u) result = 1u | (1u << 19);         // wholly behind the camera: nothing of it can be drawn (what the query counted as no samples)
    else if (near_cut) result = 1u << 16;               // cut by the near plane: some of it is in front of everything, visible
    else
    {
        if (mx.x < 0.0 || mn.x > 1.0 || mx.y < 0.0 || mn.y > 1.0) result = 1u | (1u << 17);      // outside the view: no samples either
        else if (!water && NO_SURFACE(minz)) result = 1u << 18;
        else
        {
            mn = clamp(mn, vec2(0.0), vec2(1.0));
            mx = clamp(mx, vec2(0.0), vec2(1.0));
            vec2 pmn = mn * pc.depthSize, pmx = mx * pc.depthSize;
            vec2 ext = max(pmx - pmn, vec2(1.0));
            float s = max(ext.x, ext.y);
            int lod = clamp(int(ceil(log2(s))) - int(pc.fine), 0, int(pc.levels) - 1);
            float texel = exp2(float(lod + 1));
            ivec2 sz = textureSize(uPyr, lod);
            ivec2 t0 = min(ivec2(floor(pmn / texel)), sz - 1);
            ivec2 t1 = min(ivec2(floor(pmx / texel)), sz - 1);
            // every texel the rectangle covers is read: with the level chosen above it covers at most 2^(fine - 1) + 1 in a direction (17 with the default). The bound only keeps the loop finite for a broken box. A fixed 12
            // left up to a quarter of a rectangle unread, and a box whose visible part lay there was judged occluded: an avatar vanished at some distances and angles (2026-12-08)
            t1 = min(t1, t0 + (1 << clamp(int(pc.fine) - 1, 0, 6)));
            float maxd = PYR_FAR_INIT;        // the farthest depth of the pyramid texels the box covers
            for (int y = t0.y; y <= t1.y; ++y)
                for (int x = t0.x; x <= t1.x; ++x)
                    maxd = PYR_FAR_MERGE(maxd, texelFetch(uPyr, ivec2(x, y), lod).r);
            if (dump)
            {
                // the bug hunt's watcher: what this test read for the watched box. 0-15: the uv rectangle, the level, the texel range read (after the loop's bound) and before it, the box's nearest depth, the farthest depth
                // of the texels, the texel size in pixels, the level's size. 16-159: the first 12 x 12 of the texels read at the level (-1: not read). 160-163 and 164-419: a 16 x 16 window of the next level around the rectangle
                // (origin, level, texel size; -1: outside the level). 420: 1 = this dump is of a sampled test.
                Dbg d = Dbg(uvec2(pc.dbgLo, pc.dbgHi));
                ivec2 t1u = min(ivec2(floor(pmx / texel)), sz - 1);
                d.f[0] = mn.x; d.f[1] = mn.y; d.f[2] = mx.x; d.f[3] = mx.y;
                d.f[4] = float(lod); d.f[5] = float(t0.x); d.f[6] = float(t0.y); d.f[7] = float(t1.x); d.f[8] = float(t1.y);
                d.f[9] = float(t1u.x); d.f[10] = float(t1u.y); d.f[11] = minz; d.f[12] = maxd; d.f[13] = texel; d.f[14] = float(sz.x); d.f[15] = float(sz.y);
                for (int gy = 0; gy < 12; ++gy)
                    for (int gx = 0; gx < 12; ++gx)
                    {
                        ivec2 p = t0 + ivec2(gx, gy);
                        d.f[16 + gy * 12 + gx] = (p.x <= t1.x && p.y <= t1.y) ? texelFetch(uPyr, p, lod).r : -1.0;
                    }
                int lodb = min(lod + 1, int(pc.levels) - 1);
                ivec2 szb = textureSize(uPyr, lodb);
                float texb = exp2(float(lodb + 1));
                ivec2 ob = ivec2(floor(0.5 * (pmn + pmx) / texb)) - ivec2(8);
                d.f[160] = float(ob.x); d.f[161] = float(ob.y); d.f[162] = float(lodb); d.f[163] = texb;
                for (int gy = 0; gy < 16; ++gy)
                    for (int gx = 0; gx < 16; ++gx)
                    {
                        ivec2 p = ob + ivec2(gx, gy);
                        bool inside = p.x >= 0 && p.y >= 0 && p.x < szb.x && p.y < szb.y;
                        d.f[164 + gy * 16 + gx] = inside ? texelFetch(uPyr, p, lodb).r : -1.0;
                    }
                d.f[420] = 1.0;
            }
            result = (OCCLUDED(minz, maxd) ? 1u : 0u) | (uint(lod) << 8);
            Out(pc.outp).o[3u * i + 1u] = floatBitsToUint(minz);
            Out(pc.outp).o[3u * i + 2u] = floatBitsToUint(maxd);
        }
    }
    Out(pc.outp).o[3u * i] = result;
}
)GLSL";

constexpr U32 kHizSlots = 8;                // ring slots (the viewer never has more than kHizSlots - 1 serials in flight)
constexpr U32 kHizCapacity = 32768;         // boxes a slot holds
constexpr U32 kHizDbgFloats = 512;          // floats of the watched box's dump a slot holds

struct HizState
{
    bool mTried = false, mReady = false;
    VkDescriptorSetLayout mSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout mDownLayout = VK_NULL_HANDLE, mTestLayout = VK_NULL_HANDLE;
    VkPipeline mDown = VK_NULL_HANDLE, mTest = VK_NULL_HANDLE;
    VkSampler mSampler = VK_NULL_HANDLE;
    Buffer mResults;                        // kHizSlots x kHizCapacity words, cached host memory
    Buffer mDbg;                            // the bug hunt's watcher: kHizSlots x kHizDbgFloats floats, the texels the test read for the watched box (see the test shader)
    Image mPyramid;                         // R32_SFLOAT, mips, GENERAL for good
    std::vector<VkImageView> mMipViews;
    bool mPyramidInit = false;
    U32 mDepthW = 0, mDepthH = 0;
    struct Pending { U32 mSerial, mSlot; U64 mFrame; U32 mCount; U32 mWatch; F32 mK, mP23; };       // mWatch: the index of the watched box in the record (~0u: none); mK, mP23: view depth = mP23 / (depth - mK)
    std::deque<Pending> mPending;
    // counters (reported every 600 records)
    U64 mRecords = 0, mBoxes = 0, mNoDepth = 0, mNoPipeline = 0, mPyramidBuilds = 0, mTooMany = 0, mPublished = 0, mDispatches = 0, mLast = 0;
};
HizState sHiz;

VkShaderModule hiz_compile(const char* source, const char* what)
{
    static const bool glslang_ready = glslang::InitializeProcess();
    if (!glslang_ready)
    {
        return VK_NULL_HANDLE;
    }
    glslang::TShader shader(EShLangCompute);
    const char* strings[1] = { source };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, EShLangCompute, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, ECoreProfile, false, false, msgs))
    {
        LL_WARNS("VkHiz") << what << ": compile failed: " << shader.getInfoLog() << LL_ENDL;
        return VK_NULL_HANDLE;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(msgs))
    {
        LL_WARNS("VkHiz") << what << ": link failed: " << program.getInfoLog() << LL_ENDL;
        return VK_NULL_HANDLE;
    }
    std::vector<unsigned int> spirv;
    spv::SpvBuildLogger logger;
    glslang::SpvOptions options;
    options.validate = false;
    glslang::GlslangToSpv(*program.getIntermediate(EShLangCompute), spirv, &logger, &options);
    if (spirv.empty())
    {
        LL_WARNS("VkHiz") << what << ": no SPIR-V: " << logger.getAllMessages() << LL_ENDL;
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = spirv.size() * sizeof(unsigned int);
    mi.pCode = spirv.data();
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(Context::instance().getDevice(), &mi, nullptr, &module) != VK_SUCCESS)
    {
        return VK_NULL_HANDLE;
    }
    return module;
}

bool hiz_init()
{
    HizState& s = sHiz;
    if (s.mReady)
    {
        return true;
    }
    if (s.mTried)
    {
        return false;
    }
    s.mTried = true;
    Context& ctx = Context::instance();
    VkDevice dev = ctx.getDevice();
    VkShaderModule down = hiz_compile(kHizDownShader, "hiz down");
    VkShaderModule test = hiz_compile(kHizTestShader, "hiz test");
    if (down == VK_NULL_HANDLE || test == VK_NULL_HANDLE)
    {
        return false;
    }
    VkDescriptorSetLayoutBinding b[2] = {};
    b[0].binding = 0;
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b[0].descriptorCount = 1;
    b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    b[1].binding = 1;
    b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b[1].descriptorCount = 1;
    b[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo sl = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    sl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    sl.bindingCount = 2;
    sl.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev, &sl, nullptr, &s.mSetLayout) != VK_SUCCESS)
    {
        return false;
    }
    VkPushConstantRange down_pc = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 20 };
    VkPushConstantRange test_pc = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 112 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.setLayoutCount = 1;
    li.pSetLayouts = &s.mSetLayout;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &down_pc;
    if (vkCreatePipelineLayout(dev, &li, nullptr, &s.mDownLayout) != VK_SUCCESS)
    {
        return false;
    }
    li.pPushConstantRanges = &test_pc;
    if (vkCreatePipelineLayout(dev, &li, nullptr, &s.mTestLayout) != VK_SUCCESS)
    {
        return false;
    }
    VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    pi.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pi.stage.pName = "main";
    pi.stage.module = down;
    pi.layout = s.mDownLayout;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &s.mDown) != VK_SUCCESS)
    {
        return false;
    }
    pi.stage.module = test;
    pi.layout = s.mTestLayout;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &s.mTest) != VK_SUCCESS)
    {
        return false;
    }
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 16.f;
    if (vkCreateSampler(dev, &sci, nullptr, &s.mSampler) != VK_SUCCESS)
    {
        return false;
    }
    if (!ctx.createBuffer((VkDeviceSize)kHizSlots * kHizCapacity * 12, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Context::Memory::Readback, s.mResults) || !s.mResults.mMapped || !s.mResults.mAddress)
    {
        return false;
    }
    memset(s.mResults.mMapped, 0, (size_t)kHizSlots * kHizCapacity * 12);
    RKVkBridge::hizSetResults((const U32*)s.mResults.mMapped, kHizCapacity);
    if (ctx.createBuffer((VkDeviceSize)kHizSlots * kHizDbgFloats * sizeof(F32), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Context::Memory::Readback, s.mDbg) && s.mDbg.mMapped && s.mDbg.mAddress)
    {
        memset(s.mDbg.mMapped, 0, (size_t)kHizSlots * kHizDbgFloats * sizeof(F32));
    }
    else
    {
        s.mDbg = Buffer();      // (no dump of the watched box)
    }
    s.mReady = true;
    LL_INFOS("VkHiz") << "Hi-Z occlusion ready: " << kHizSlots << " result slots of " << kHizCapacity << " boxes" << LL_ENDL;
    return true;
}

// the bug hunt's watcher (RK_VK_WATCH_OBJECT): what the test read for the watched box, in metres of view depth, one dump each time the answer changes (the first 60). The texels hold the FARTHEST depth of
// their pixels (min of the reversed depths), so a texel that reads nearer than the box's nearest point has something nearer than the box in all of its pixels. Whole grids are logged: the 12 x 12 texels
// the test reads, and a 16 x 16 window of the next level around them.
void hiz_watch_log(const HizState::Pending& p)
{
    HizState& s = sHiz;
    Context& ctx = Context::instance();
    vmaInvalidateAllocation(ctx.getAllocator(), s.mDbg.mAllocation, (VkDeviceSize)p.mSlot * kHizDbgFloats * sizeof(F32), (VkDeviceSize)kHizDbgFloats * sizeof(F32));
    const U32 word = ((const U32*)s.mResults.mMapped)[((size_t)p.mSlot * kHizCapacity + p.mWatch) * 3];
    const F32* d = (const F32*)s.mDbg.mMapped + (size_t)p.mSlot * kHizDbgFloats;
    static U32 last_key = ~0u, logged = 0;
    static U64 last_frame = 0;
    const U32 key = (word & 1u) | (((word >> 16) & 0xFu) << 1);
    // a dump when the answer changes, and at least every 240 records while the box is tested (the answer stays the same while the view moves)
    if ((key == last_key && p.mFrame < last_frame + 240) || logged >= 60)
    {
        return;
    }
    last_key = key;
    last_frame = p.mFrame;
    ++logged;
    auto metres = [&](F32 z) { return (z > 0.f && fabsf(z - p.mK) > 1e-9f) ? p.mP23 / (z - p.mK) : 0.f; };
    if (d[420] != 1.f)
    {
        LL_INFOS("VkWatch") << "worker, Hi-Z test of the watched box (record serial " << p.mSerial << "): word " << word << ", " << ((word & 1u) ? "OCCLUDED" : "visible") << ", special case bits " << (word >> 16) << " (no texels were read)" << LL_ENDL;
        return;
    }
    char line[512];
    std::string text;
    snprintf(line, sizeof(line), "worker, Hi-Z test of the watched box (record serial %u): %s, word %u. uv rectangle (%.3f,%.3f)-(%.3f,%.3f), level %d (texel %g px, level size %dx%d), texels read x %d..%d y %d..%d (before the loop's bound: to x %d y %d); the box's nearest point %.1f m (depth %.5f), the farthest depth of the texels %.1f m (depth %.5f)\n",
        p.mSerial, (word & 1u) ? "OCCLUDED" : "visible", word, d[0], d[1], d[2], d[3], (int)d[4], d[13], (int)d[14], (int)d[15], (int)d[5], (int)d[7], (int)d[6], (int)d[8], (int)d[9], (int)d[10], metres(d[11]), d[11], metres(d[12]), d[12]);
    text += line;
    text += "texels read, view depth in metres of the farthest surface in each (-- not read; a value smaller than the box's nearest point = something nearer in the whole texel):\n";
    for (int gy = 0; gy < 12; ++gy)
    {
        std::string row;
        bool any = false;
        for (int gx = 0; gx < 12; ++gx)
        {
            const F32 v = d[16 + gy * 12 + gx];
            if (v < 0.f) { row += "   -- "; continue; }
            any = true;
            if (v == 0.f) { row += "  sky "; continue; }
            snprintf(line, sizeof(line), "%5.1f ", metres(v));
            row += line;
        }
        if (any) { text += row; text += "\n"; }
    }
    snprintf(line, sizeof(line), "window of level %d (texel %g px), 16 x 16 from texel (%d,%d), the rectangle in the middle:\n", (int)d[162], d[163], (int)d[160], (int)d[161]);
    text += line;
    for (int gy = 0; gy < 16; ++gy)
    {
        for (int gx = 0; gx < 16; ++gx)
        {
            const F32 v = d[164 + gy * 16 + gx];
            if (v < 0.f) { text += "   -- "; continue; }
            if (v == 0.f) { text += "  sky "; continue; }
            snprintf(line, sizeof(line), "%5.1f ", metres(v));
            text += line;
        }
        text += "\n";
    }
    LL_INFOS("VkWatch") << text << LL_ENDL;
}

void hiz_poll()
{
    HizState& s = sHiz;
    if (!s.mReady)
    {
        return;
    }
    Context& ctx = Context::instance();
    while (!s.mPending.empty() && ctx.frameFinished(s.mPending.front().mFrame))
    {
        const HizState::Pending p = s.mPending.front();
        s.mPending.pop_front();
        vmaInvalidateAllocation(ctx.getAllocator(), s.mResults.mAllocation, (VkDeviceSize)p.mSlot * kHizCapacity * 12, (VkDeviceSize)p.mCount * 12);
        if (p.mWatch != ~0u && s.mDbg.mMapped)
        {
            hiz_watch_log(p);
        }
        RKVkBridge::hizPublish(p.mSlot, p.mSerial);
        ++s.mPublished;
    }
}

// the pyramid for a depth target of this size; false when it cannot be made
bool hiz_pyramid(U32 w, U32 h)
{
    HizState& s = sHiz;
    if (s.mPyramid.valid() && s.mDepthW == w && s.mDepthH == h)
    {
        return true;
    }
    Context& ctx = Context::instance();
    if (s.mPyramid.valid())
    {
        Image old = s.mPyramid;
        std::vector<VkImageView> views = s.mMipViews;
        s.mPyramid = Image();
        s.mMipViews.clear();
        ctx.destroyLater([old, views]() mutable {
            Context& c = Context::instance();
            for (VkImageView v : views) vkDestroyImageView(c.getDevice(), v, nullptr);
            c.destroyImage(old);
        });
    }
    const U32 w0 = std::max(1u, w / 2), h0 = std::max(1u, h / 2);
    U32 mips = 1;
    for (U32 m = std::max(w0, h0); m > 1; m /= 2) ++mips;
    if (!ctx.createImage2D(w0, h0, mips, 1, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, s.mPyramid))
    {
        s.mPyramid = Image();
        return false;
    }
    s.mMipViews.clear();
    for (U32 m = 0; m < mips; ++m)
    {
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = s.mPyramid.mImage;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R32_SFLOAT;
        vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, m, 1, 0, 1 };
        VkImageView v = VK_NULL_HANDLE;
        if (vkCreateImageView(ctx.getDevice(), &vi, nullptr, &v) != VK_SUCCESS)
        {
            return false;
        }
        s.mMipViews.push_back(v);
    }
    s.mDepthW = w;
    s.mDepthH = h;
    s.mPyramidInit = false;
    ++s.mPyramidBuilds;
    LL_INFOS("VkHiz") << "Hi-Z pyramid for a " << w << "x" << h << " depth target: " << w0 << "x" << h0 << ", " << mips << " levels" << LL_ENDL;
    return true;
}

// kind 34
void on_hiz_boxes(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    HizState& s = sHiz;
    ++s.mRecords;
    s.mBoxes += h.mEntries;
    Renderer& r = Renderer::instance();
    Context& ctx = Context::instance();
    hiz_poll();
    Image* depth = r.currentDepthTarget();
    if (!hiz_init() || !h.mEntries)
    {
        ++s.mNoPipeline;
        return;
    }
    if (h.mEntries > kHizCapacity)
    {
        ++s.mTooMany;
        return;
    }
    if (!depth || !depth->valid() || !(depth->mAspect & VK_IMAGE_ASPECT_DEPTH_BIT))
    {
        ++s.mNoDepth;
        return;
    }
    Image* root = depth->mOwner ? depth->mOwner : depth;
    const U32 w = depth->mExtent.width, hgt = depth->mExtent.height;
    if (!hiz_pyramid(w, hgt))
    {
        ++s.mNoPipeline;
        return;
    }
    Renderer::ScratchAlloc boxes = r.allocVertexScratch(32ull * h.mEntries);
    if (!boxes.mPtr || !boxes.mAddress)
    {
        ++s.mNoPipeline;
        return;
    }
    memcpy(boxes.mPtr, blob, 32ull * h.mEntries);
    const U32 slot = h.mPass % kHizSlots;
    const U64 out_address = (U64)s.mResults.mAddress + (U64)slot * kHizCapacity * 12;
    const U32 levels = s.mPyramid.mMipLevels;
    struct TestPc { F32 mVp[16]; U32 mBoxes[2]; U32 mOut[2]; U32 mCount; U32 mLevels; F32 mDepth[2]; U32 mFine; U32 mPad[3]; } tpc;
    static_assert(sizeof(TestPc) == 112, "hiz test push constants");
    memcpy(tpc.mVp, h.mViewProj, sizeof(tpc.mVp));
    tpc.mBoxes[0] = (U32)boxes.mAddress; tpc.mBoxes[1] = (U32)((U64)boxes.mAddress >> 32);
    tpc.mOut[0] = (U32)out_address; tpc.mOut[1] = (U32)(out_address >> 32);
    tpc.mCount = h.mEntries;
    tpc.mLevels = levels;
    tpc.mDepth[0] = (F32)w; tpc.mDepth[1] = (F32)hgt;
    static const U32 fine = []() { const char* e = getenv("RK_VK_HIZ_FINE"); return e ? (U32)atoi(e) : 5u; }();      // how many pyramid levels finer than "the rectangle spans two texels" the test reads (5: the rectangle spans 9 to 17 texels of a level 4 finer, all of them read; 3 lost 23 % of the queries' savings, 5 lost 15 %: measured while at most 12 were read)
    tpc.mFine = fine;
    // the bug hunt's watcher: the watched group's box in this record (found by its centre), and where the test writes what it read for it
    U32 watch = ~0u;
    if (RKVkBridge::sWatchBoxOn.load() && s.mDbg.mMapped)
    {
        const F32 wc[3] = { RKVkBridge::sWatchBox0.load(), RKVkBridge::sWatchBox1.load(), RKVkBridge::sWatchBox2.load() };
        for (U32 k = 0; k < h.mEntries; ++k)
        {
            const F32* bc = (const F32*)(blob + 32ull * k);
            if (bc[0] == wc[0] && bc[1] == wc[1] && bc[2] == wc[2])
            {
                watch = k;
                break;
            }
        }
    }
    const U64 dbg_address = watch != ~0u ? (U64)s.mDbg.mAddress + (U64)slot * kHizDbgFloats * sizeof(F32) : 0ull;
    tpc.mPad[0] = watch;
    tpc.mPad[1] = (U32)dbg_address;
    tpc.mPad[2] = (U32)(dbg_address >> 32);
    // view depth = P23 / (depth - K) for this record's projection (column-major: row 2 of the matrix is K times row 3 plus (0, 0, 0, P23))
    const F32 w_len2 = h.mViewProj[3] * h.mViewProj[3] + h.mViewProj[7] * h.mViewProj[7] + h.mViewProj[11] * h.mViewProj[11];
    const F32 wk = w_len2 > 1e-12f ? (h.mViewProj[2] * h.mViewProj[3] + h.mViewProj[6] * h.mViewProj[7] + h.mViewProj[10] * h.mViewProj[11]) / w_len2 : 0.f;
    const F32 wp23 = h.mViewProj[14] - wk * h.mViewProj[15];
    const bool init = !s.mPyramidInit;
    VkImage pyramid_image = s.mPyramid.mImage;
    VkImageView pyramid_view = s.mPyramid.mView;
    const std::vector<VkImageView> mip_views = s.mMipViews;
    VkImageView depth_view = depth->mView;
    const VkSampler sampler = s.mSampler;
    const VkPipeline down = s.mDown, test = s.mTest;
    const VkPipelineLayout down_layout = s.mDownLayout, test_layout = s.mTestLayout;
    U64 dispatches = 0;
    const bool recorded = r.recordExternal({ { root, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL } }, [&](VkCommandBuffer cmd) {
        if (RKVkBridge::gPhaseTiming)
        {
            ctx.gpuStamp(Context::stampTag("hiz pyramid + box test"));
        }
        auto barrier = [&](VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
            VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
            mb.srcStageMask = src_stage; mb.srcAccessMask = src_access; mb.dstStageMask = dst_stage; mb.dstAccessMask = dst_access;
            VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            di.memoryBarrierCount = 1;
            di.pMemoryBarriers = &mb;
            vkCmdPipelineBarrier2(cmd, &di);
        };
        if (init)
        {
            VkImageMemoryBarrier2 ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            ib.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            ib.srcAccessMask = 0;
            ib.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            ib.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
            ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image = pyramid_image;
            ib.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1 };
            VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            di.imageMemoryBarrierCount = 1;
            di.pImageMemoryBarriers = &ib;
            vkCmdPipelineBarrier2(cmd, &di);
        }
        // the depth writes of the passes before, the pyramid and results of the frames before
        barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, down);
        U32 src_w = w, src_h = hgt;
        for (U32 m = 0; m < levels; ++m)
        {
            const U32 dst_w = std::max(1u, src_w / 2), dst_h = std::max(1u, src_h / 2);
            VkDescriptorImageInfo src_info = { sampler, m == 0 ? depth_view : pyramid_view, m == 0 ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL };
            VkDescriptorImageInfo dst_info = { VK_NULL_HANDLE, mip_views[m], VK_IMAGE_LAYOUT_GENERAL };
            VkWriteDescriptorSet wr[2] = {};
            wr[0].sType = wr[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[0].dstBinding = 0; wr[0].descriptorCount = 1; wr[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[0].pImageInfo = &src_info;
            wr[1].dstBinding = 1; wr[1].descriptorCount = 1; wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; wr[1].pImageInfo = &dst_info;
            vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, down_layout, 0, 2, wr);
            const S32 dpc[5] = { (S32)src_w, (S32)src_h, (S32)dst_w, (S32)dst_h, m == 0 ? 0 : (S32)(m - 1) };
            vkCmdPushConstants(cmd, down_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dpc), dpc);
            vkCmdDispatch(cmd, (dst_w + 7) / 8, (dst_h + 7) / 8, 1);
            ++dispatches;
            barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            src_w = dst_w;
            src_h = dst_h;
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, test);
        VkDescriptorImageInfo pyr_info = { sampler, pyramid_view, VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wr.dstBinding = 0; wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &pyr_info;
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, test_layout, 0, 1, &wr);
        vkCmdPushConstants(cmd, test_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tpc), &tpc);
        vkCmdDispatch(cmd, (tpc.mCount + 63) / 64, 1, 1);
        ++dispatches;
        // the results are read by the host after the fence; the depth is written again by the passes after this (a write after our reads)
        barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    });
    if (!recorded)
    {
        ++s.mNoPipeline;
        return;
    }
    s.mPyramidInit = true;
    s.mDispatches += dispatches;
    s.mPending.push_back({ h.mFragment, slot, ctx.getFrameNumber(), h.mEntries, watch, wk, wp23 });
    if (s.mRecords - s.mLast >= 600)
    {
        s.mLast = s.mRecords;
        const double n = (double)s.mRecords;
        RK_DIAG("VkHiz") << "Hi-Z worker over " << s.mRecords << " records: " << (double)s.mBoxes / n << " boxes a record, " << (double)s.mDispatches / n << " dispatches a record, depth " << w << "x" << hgt << " (pyramid "
            << s.mPyramid.mExtent.width << "x" << s.mPyramid.mExtent.height << ", " << levels << " levels, " << s.mPyramidBuilds << " builds), published " << s.mPublished << ", still pending " << s.mPending.size()
            << "; refused: no depth target " << s.mNoDepth << ", no pipeline/other " << s.mNoPipeline << ", too many boxes " << s.mTooMany << LL_ENDL;
    }
}
}

// ---- <FS> S7 C1 (doc/vulkan/S7-design.md section 14), kind 35: the flat group table against the camera frustum, shadow mode: nothing reads the bits but the viewer's comparison log ----
struct CullShadowState
{
    std::vector<RKVkBridge::CullRow> mTable;        // C1c: the worker's copy of the table, kept up to date by the delta rows of the records
    std::vector<RKVkBridge::CullMapRow> mMap;       // stage 3 of doc/vulkan/PLAN-visible-set-owner.md: the map rows, one per slot, in the same records
    std::vector<U64> mHandleStamp;                  // the record that last changed the slot's fragment handle (stage 5: a handle that just changed is the viewer's to name, the row's may be a frame behind the group's fragments)
    U64 mRecords = 0;
};
CullShadowState sCullShadow;

// ---- <FS> stage 3 of doc/vulkan/PLAN-visible-set-owner.md: the listed set the worker makes from its own rows and the view's planes, compared with the handles the viewer names (the render map's list). Compare only:
// nothing draws from the derived set yet. The filters are the render map's: dead, no handle, the partition's render type off, occluded (the row's flag and its ancestors', as the cull test reads them), over the
// auto-hide surface area, outside the frustum (the exact planes of the view, the far plane and the sphere test as the cull shader reads them, a skip-frustum group taken with a parent that passed).
struct CullDeriveStats
{
    U64 mViews = 0, mDerived = 0, mNoTable = 0, mOwnUsed = 0;
    double mMs = 0.0;
};
CullDeriveStats sCullDerive;

// LLCamera::AABBInFrustumNoFarClip: 0 outside, 1 partly in, 2 fully in (the planes of the view, the far plane (5) left to the sphere test)
int cull_box_res(const RKVkBridge::CullParams& P, const F32* c, const F32* h, F32 m = 0.f)
{
    const U32 planes = P.mPlaneCount < 7u ? P.mPlaneCount : 7u;
    bool partly = false;
    for (U32 p = 0; p < planes; ++p)
    {
        if (p == 5u && !(P.mPad[0] & 0x100u))       // (stage 10d: bit 8 of mPad[0] = the shadow culler's model, LLCamera::AABBInFrustum: the far plane is in)
        {
            continue;
        }
        const F32* pl = P.mPlanes[p];
        const F32 base = pl[0] * c[0] + pl[1] * c[1] + pl[2] * c[2] + pl[3];
        const F32 ext = fabsf(pl[0]) * (h[0] + m) + fabsf(pl[1]) * (h[1] + m) + fabsf(pl[2]) * (h[2] + m);
        if (base - ext > 0.f)
        {
            return 0;
        }
        partly = partly || (base + ext > 0.f);
    }
    return partly ? 1 : 2;
}

// AABBSphereIntersect of the box min..max with the sphere of the far limit: 2 when both corners are inside (the stock quirk: a box with its two corners inside counts as wholly in), 0 outside, 1 else
int cull_sphere_res(const RKVkBridge::CullParams& P, const F32* mn, const F32* mx, F32 m = 0.f)
{
    if (P.mCornerDist <= 0.f)
    {
        return 2;       // stage 10a: a view that says it has no far limit (a probe cube face asked for in the test RK_VK_CUBE_NOSPHERE): the sphere test passes everything
    }
    const F32 r2 = P.mCornerDist * P.mCornerDist;
    F32 a = 0.f, b = 0.f, d = 0.f;
    for (int k = 0; k < 3; ++k)
    {
        const F32 x = mn[k] - m - P.mOrigin[k], y = mx[k] + m - P.mOrigin[k];
        a += x * x;
        b += y * y;
    }
    if (a < r2 && b < r2)
    {
        // <FS> 2026-11-26: as LLViewerOctreeCull::AABBSphereIntersectGroupExtents (llvieweroctree.cpp, rk_sphere_whole_only_if_farthest_corner_in): wholly in only when the farthest corner is inside too, else partly in
        F32 farthest2 = 0.f;
        for (int k = 0; k < 3; ++k)
        {
            const F32 t = fmaxf(fabsf(mn[k] - m - P.mOrigin[k]), fabsf(mx[k] + m - P.mOrigin[k]));
            farthest2 += t * t;
        }
        return farthest2 < r2 ? 2 : 1;
    }
    for (int k = 0; k < 3; ++k)
    {
        const F32 t = fmaxf(fmaxf(mn[k] - m - P.mOrigin[k], P.mOrigin[k] - (mx[k] + m)), 0.f);
        d += t * t;
    }
    return d > r2 ? 0 : 1;
}

// the margin of the late list (the GPU test's: the translation bound plus the distance times the rotation bound, times the variant's factor); 0 for the exact test
F32 cull_margin(const RKVkBridge::CullParams& P, const RKVkBridge::CullRow& r, F32 factor)
{
    if (factor <= 0.f)
    {
        return 0.f;
    }
    const F32 dx = r.mCenter[0] - P.mOrigin[0], dy = r.mCenter[1] - P.mOrigin[1], dz = r.mCenter[2] - P.mOrigin[2];
    return (P.mMotion[0] + sqrtf(dx * dx + dy * dy + dz * dz) * P.mMotion[1]) * factor;
}

// <FS> 2026-11-27: hysteresis of the far limit. A group's verdict is made on its extents as they are now, and the extents of a group at the edge of the view distance move by centimetres (a part that moves, a member
// loaded or removed), so a group that touches the sphere by that little came and went from one frame to the next, and with it the far members of a group that is drawn whole. A group the last verdict of this kind
// accepted is now tested against a sphere kFarHysteresis metres larger: it stays while it is within that margin, and a group that was not accepted still has to touch the exact sphere to get in. The previous verdict is the
// bit set (by slot) the caller names for the length of one derive (FarHysteresisScope); a test made without one is the exact test.
constexpr F32 kFarHysteresis = 4.f;
thread_local const U32* tl_far_prev = nullptr;
thread_local size_t tl_far_prev_words = 0;
struct FarHysteresisScope
{
    const U32* mPrevData; size_t mPrevWords;
    FarHysteresisScope(const std::vector<U32>& prev) : mPrevData(tl_far_prev), mPrevWords(tl_far_prev_words) { tl_far_prev = prev.data(); tl_far_prev_words = prev.size(); }
    ~FarHysteresisScope() { tl_far_prev = mPrevData; tl_far_prev_words = mPrevWords; }
};
inline F32 cull_far_hysteresis(U32 slot)
{
    return (slot != ~0u && tl_far_prev && (size_t)(slot >> 5) < tl_far_prev_words && ((tl_far_prev[slot >> 5] >> (slot & 31u)) & 1u)) ? kFarHysteresis : 0.f;
}

// the culler's frustumCheck of the group's bounds (and, for the far limit, its extents) and its frustumCheckObjects of the object bounds
int cull_group_res(const RKVkBridge::CullParams& P, const RKVkBridge::CullRow& r, F32 factor = 0.f, U32 slot = ~0u)
{
    const F32 m = cull_margin(P, r, factor);
    int res = cull_box_res(P, r.mCenter, r.mHalf, m);
    if (res && (r.mFlags & 8u))
    {
        const int sp = cull_sphere_res(P, r.mExtMin, r.mExtMax, m + cull_far_hysteresis(slot));
        res = sp < res ? sp : res;
    }
    if (m > 0.f && res < 2)
    {
        // the margin widens what is in, it must not take away what the exact test calls wholly in: the walk keeps every descendant of such a node untested (the far limit quirk), and a grown box that is only partly in would lose them
        const int exact = cull_group_res(P, r, 0.f);
        res = exact > res ? exact : res;
    }
    return res;
}

int cull_objects_res(const RKVkBridge::CullParams& P, const RKVkBridge::CullRow& r, const RKVkBridge::CullMapRow& m, F32 factor = 0.f, U32 slot = ~0u)
{
    int res = cull_box_res(P, m.mObjCenter, m.mObjHalf, cull_margin(P, r, factor));      // (stage 10d: the margin of a view request that asks for it; 0 for the exact test)
    if (res && (r.mFlags & 8u))
    {
        F32 mn[3], mx[3];
        for (int k = 0; k < 3; ++k)
        {
            mn[k] = m.mObjCenter[k] - m.mObjHalf[k];
            mx[k] = m.mObjCenter[k] + m.mObjHalf[k];
        }
        const int sp = cull_sphere_res(P, mn, mx, cull_far_hysteresis(slot));
        res = sp < res ? sp : res;
    }
    return res;
}

// what the walk does with a node on its way down (LLViewerOctreeCull::traverse), memoised for a view: ST_OCC the node or an ancestor is dropped by earlyFail (occluded), ST_OUT the frustum check of the node or
// an ancestor fails (the subtree is never visited), ST_PART / ST_FULL the node is visited with mRes 1 / 2 (a node under a wholly-in ancestor, or a skip-frustum-check node under a partly-in one, takes its parent's mRes with no test)
enum { ST_UNKNOWN = 0, ST_OCC, ST_OUT, ST_PART, ST_FULL };

U8 cull_chain_state(const CullShadowState& s, const RKVkBridge::CullParams& P, bool occlusion, U32 slot, std::vector<U8>& memo, int depth, F32 factor = 0.f)
{
    if (memo[slot])
    {
        return memo[slot];
    }
    const RKVkBridge::CullRow& row = s.mTable[slot];
    const U32 flags = row.mFlags;
    U8 st;
    if (flags & 32u)
    {
        st = ST_OUT;
    }
    else if (occlusion && (flags & 5u) == 4u)
    {
        st = ST_OCC;                // (never the root: flag 1)
    }
    else
    {
        U8 in = 0;                  // the parent's mRes as this node is entered (0 for a root)
        bool pruned = false;
        U8 reason = ST_OUT;
        if (!(flags & 1u))
        {
            if (row.mParent >= s.mTable.size() || depth > 40)
            {
                pruned = true;
            }
            else
            {
                const U8 ps = cull_chain_state(s, P, occlusion, row.mParent, memo, depth + 1, factor);
                if (ps == ST_OCC || ps == ST_OUT)
                {
                    pruned = true;
                    reason = ps;
                }
                else
                {
                    in = ps == ST_FULL ? 2 : 1;
                }
            }
        }
        if (pruned)
        {
            st = reason;
        }
        else if (in == 2 || (in && (flags & 2u)))
        {
            st = in == 2 ? ST_FULL : ST_PART;
        }
        else
        {
            const int res = cull_group_res(P, row, factor, slot);
            st = res == 0 ? ST_OUT : res == 2 ? ST_FULL : ST_PART;
        }
    }
    memo[slot] = st;
    return st;
}

enum { CV_PASS = 0, CV_DEAD, CV_NOHANDLE, CV_TYPE, CV_OCC, CV_HIDE, CV_FRUSTUM, CV_OBJECTS, CV_GATE };

int cull_row_verdict(const CullShadowState& s, const RKVkBridge::CullParams& P, U32 slot, bool occlusion, F32 hide_limit, const U32* type_mask, std::vector<U8>& memo, const std::vector<U8>& bridge_marked, bool need_handle = true)
{
    const RKVkBridge::CullRow& row = s.mTable[slot];
    const RKVkBridge::CullMapRow& map = s.mMap[slot];
    const U32 flags = row.mFlags;
    if (flags & 32u)
    {
        return CV_DEAD;
    }
    if (!map.mHandle && need_handle)
    {
        return CV_NOHANDLE;
    }
    U32 type;
    memcpy(&type, &row.mPad0, 4);
    if (!(flags & 64u) && type < 160u && !((type_mask[type >> 5] >> (type & 31u)) & 1u))
    {
        return CV_TYPE;
    }
    if (flags & 64u)
    {
        // a group of a bridge's octree: whether the walk marked the bridge this frame (LLSpatialBridge::setVisible: the render type of the bridge as it is NOW (hasRenderType(mDrawableType): 0 for hidden attachments), the avatar
        // gate, impostor and jelly doll rule, the bridge's box, its pixel area: CPU state of the moment) is the viewer's to say, the record names the roots of the bridges it marked; then every group of the octree is marked (no
        // test of its own, no occlusion cut) and the render map drops it by its own occlusion state or the auto-hide limit. (2026-11-20: so the type in the row of such a group is not tested here: the viewer's marking is
        // the owner's verdict, with the type it has now, and a copy in each row would have to be refreshed whenever the bridge's type changes.)
        if (flags & 16u)
        {
            return CV_NOHANDLE;         // (an empty group is not marked)
        }
        U32 root = slot;
        for (int depth = 0; depth < 40 && !(s.mTable[root].mFlags & 1u) && s.mTable[root].mParent < s.mTable.size(); ++depth)
        {
            root = s.mTable[root].mParent;
        }
        if (!bridge_marked[root])
        {
            return CV_GATE;
        }
        if (occlusion && (flags & 4u))
        {
            return CV_OCC;
        }
        if (hide_limit > 0.f && map.mSurfaceArea > hide_limit * fmaxf(map.mObjectBoxSize, 10.f))
        {
            return CV_HIDE;
        }
        return CV_PASS;
    }
    const U8 st = cull_chain_state(s, P, occlusion, slot, memo, 0);
    if (st == ST_OCC)
    {
        return CV_OCC;
    }
    if (hide_limit > 0.f && map.mSurfaceArea > hide_limit * fmaxf(map.mObjectBoxSize, 10.f))
    {
        return CV_HIDE;
    }
    if (st == ST_OUT)
    {
        return CV_FRUSTUM;
    }
    if (flags & 16u)
    {
        return CV_NOHANDLE;         // (an empty group is not processed)
    }
    // LLViewerOctreeCull::checkObjects: a node with children that is only partly in needs its object bounds in the frustum too
    if ((map.mFlags & 16u) && st == ST_PART && cull_objects_res(P, row, map, 0.f, slot) == 0)
    {
        return CV_OBJECTS;
    }
    return CV_PASS;
}

// stage 4: the late set, a bit set by slot (the consumers' handle list is made from it), of the groups whose fragments the CPU consumers of the visible set (matrices of moving fragments, bindings and palettes of rigged ones, textures) have to serve. It is the exact list's
// filters of the render map without the occlusion cut (a group the Hi-Z hides can be uncovered by the time the list is read), with the planes grown by the motion margin and the chain rule of the walk (so the far limit quirk
// is in it); the groups of the bridges the walk marked are exact (the viewer says which)
bool cull_late_pass(const CullShadowState& s, const RKVkBridge::CullParams& P, U32 slot, F32 factor, F32 hide_limit, const U32* type_mask, std::vector<U8>& memo, const std::vector<U8>& bridge_marked)
{
    const RKVkBridge::CullRow& row = s.mTable[slot];
    const RKVkBridge::CullMapRow& map = s.mMap[slot];
    const U32 flags = row.mFlags;
    if ((flags & (32u | 16u)) || !map.mHandle)       // (no fragment: no handle to name; the viewer makes the alpha lists itself)
    {
        return false;
    }
    U32 type;
    memcpy(&type, &row.mPad0, 4);
    if (!(flags & 64u) && type < 160u && !((type_mask[type >> 5] >> (type & 31u)) & 1u))       // (a bridge's group: the type is the viewer's marking's, see cull_row_verdict)
    {
        return false;
    }
    if (hide_limit > 0.f && map.mSurfaceArea > hide_limit * fmaxf(map.mObjectBoxSize, 10.f))
    {
        return false;
    }
    if (flags & 64u)
    {
        U32 root = slot;
        for (int depth = 0; depth < 40 && !(s.mTable[root].mFlags & 1u) && s.mTable[root].mParent < s.mTable.size(); ++depth)
        {
            root = s.mTable[root].mParent;
        }
        return bridge_marked[root] != 0;
    }
    const U8 st = cull_chain_state(s, P, false, slot, memo, 0, factor);
    return st == ST_PART || st == ST_FULL;
}

// stage 8f: the groups the walk keeps (markNotCulled is called for them): not dead, not a bridge's, not empty, neither the node nor an ancestor dropped as occluded or out of the frustum (the chain of the walk, with the far
// quirk), and for a node with children that is only partly in, its object bounds in the frustum too. By slot, one bit each. A fragment handle is not needed: a group that still has to be built is kept as well.
// (memo: the chain states of this view, zeroed by the caller for a view of its own; stage 10a uses it for the views that ask by id)
// (type_mask: the main view's render type filter, as cull_late_pass applies it: a group of a type the view does not render is not kept (2026-11-17: the walk never visited it, and the stamps of the kept set are written for
// every bit of it). Null for the views that ask by their own parameters.)
void cull_kept_bits(const CullShadowState& s, const RKVkBridge::CullParams& P, bool occlusion, std::vector<U8>& memo, std::vector<U32>& out, F32 factor = 0.f, const U32* type_mask = nullptr)
{
    const U32 table = (U32)s.mTable.size();
    out.assign((table + 31) / 32, 0u);
    for (U32 slot = 0; slot < table; ++slot)
    {
        const RKVkBridge::CullRow& row = s.mTable[slot];
        const U32 flags = row.mFlags;
        if ((flags & (32u | 64u | 16u)) || (!(flags & 1u) && row.mParent >= table))
        {
            continue;
        }
        if (type_mask)
        {
            U32 type;
            memcpy(&type, &row.mPad0, 4);
            if (type < 160u && !((type_mask[type >> 5] >> (type & 31u)) & 1u))
            {
                continue;
            }
        }
        const U8 st = cull_chain_state(s, P, occlusion, slot, memo, 0, factor);
        if (st == ST_OCC || st == ST_OUT)
        {
            continue;
        }
        const RKVkBridge::CullMapRow& m = s.mMap[slot];
        if ((m.mFlags & 16u) && st == ST_PART && cull_objects_res(P, row, m, factor, slot) == 0)
        {
            continue;
        }
        out[slot >> 5] |= 1u << (slot & 31u);
    }
}

// <FS> 2026-11-17 (doc/vulkan/PLAN-visible-set-owner.md, "off the render thread"): what the main view's derive publishes for the viewer's consumers (the late list, the visible list, the consumers' list with the kept bits, the LOD numbers) is
// made from the table copy of the thread that runs this, one to three frames before the viewer reads it, whoever makes it. The verdict pass (the list the worker draws from in the frame) stays in cull_derive_compare.
struct DerivePub
{
    U32 mPass = 0, mLodFlag = 0;
    bool mOcclusion = false;
    F32 mHideLimit = 0.f;
    RKVkBridge::CullParams mParams;
    std::vector<U32> mVis;          // the exact derived set by slot (the verdict pass)
    std::vector<U32> mMarked;       // the root slots of the bridges the walk marked
};

void derive_publish(const CullShadowState& s, const DerivePub& job)
{
    const RKVkBridge::CullParams& P = job.mParams;
    const bool occlusion = job.mOcclusion;
    const F32 hide_limit = job.mHideLimit;
    const U32* type_mask = &P.mPad[2];
    const U32 table = (U32)s.mTable.size();
    if (!table || s.mMap.size() != s.mTable.size() || job.mVis.size() < (table + 31) / 32)
    {
        return;
    }
    const std::vector<U32>& vis_words = job.mVis;
    static std::vector<U8> memo, bridge_marked;
    memo.assign(table, 0);
    bridge_marked.assign(table, 0);
    for (const U32 root : job.mMarked)
    {
        if (root < table)
        {
            bridge_marked[root] = 1;
        }
    }
    {
        // the late list of this view, published for the viewer's consumers (the variant 1 factor of the record, 1.5)
        static std::vector<U8> memo_late;
        memo_late.assign(table, 0);
        static std::vector<U32> late_words;
        late_words.assign((table + 31) / 32, 0);
        const F32 factor = P.mFactors[1];
        U64 late_n = 0;
        for (U32 slot = 0; slot < table; ++slot)
        {
            if (cull_late_pass(s, P, slot, factor, hide_limit, type_mask, memo_late, bridge_marked))
            {
                late_words[slot >> 5] |= 1u << (slot & 31u);
                ++late_n;
            }
        }
        {
            // the viewer's consumers' list (the viewer used to walk the whole table for it each frame, with a seen array and a sort): the late set's rows with a fragment handle, one each.
            // (a handle here may be a frame or two behind the group's fragments: the viewer checks each against the group's current handle)
            auto list = std::make_shared<RKVkBridge::ConsumerList>();
            list->mFrame = job.mPass;
            list->mTable = table;
            static std::vector<U32> seen_stamp;
            static U32 stamp = 0;
            ++stamp;
            {
                // stage 8e: the alpha groups whose view direction moved (see ConsumerList::mAlphaDirty). The reference is the direction at the last time a row was named: -1 in all three components at first, as the group's row started
                static std::vector<F32> last_view;
                last_view.resize((size_t)table * 3, -1.f);
                for (U32 slot = 0; slot < table; ++slot)
                {
                    if (!((vis_words[slot >> 5] >> (slot & 31u)) & 1u) || (s.mTable[slot].mFlags & (32u | 64u)) || !(s.mMap[slot].mFlags & 2u))
                    {
                        continue;
                    }
                    const RKVkBridge::CullMapRow& m = s.mMap[slot];
                    const F32 ex = m.mObjCenter[0] - P.mOrigin[0], ey = m.mObjCenter[1] - P.mOrigin[1], ez = m.mObjCenter[2] - P.mOrigin[2];
                    const F32 len = sqrtf(ex * ex + ey * ey + ez * ez);
                    if (len < 1.0e-6f)
                    {
                        continue;
                    }
                    const F32 nx = ex / len, ny = ey / len, nz = ez / len;
                    F32* lv = &last_view[(size_t)slot * 3];
                    const F32 dx = nx - lv[0], dy = ny - lv[1], dz = nz - lv[2];
                    if (dx * dx + dy * dy + dz * dz > 0.64f * 0.64f)
                    {
                        lv[0] = nx; lv[1] = ny; lv[2] = nz;
                        list->mAlphaDirty.push_back(slot);
                    }
                }
            }
            for (U32 slot = 0; slot < table; ++slot)
            {
                if (!((late_words[slot >> 5] >> (slot & 31u)) & 1u))
                {
                    continue;
                }
                const RKVkBridge::CullMapRow& m = s.mMap[slot];
                if (!m.mHandle)
                {
                    continue;       // (no fragment: no handle to name)
                }
                // (a row whose handle changed lately is not left out here: the viewer names a handle only if it is still the group's current one, and adds the changes of the last frames itself)
                if (seen_stamp.size() <= m.mHandle)
                {
                    seen_stamp.resize((size_t)m.mHandle + 1024, 0u);
                }
                if (seen_stamp[m.mHandle] == stamp)
                {
                    continue;       // (one slot a handle, the first)
                }
                seen_stamp[m.mHandle] = stamp;
                list->mHandles.push_back(m.mHandle);
                list->mSlots.push_back(slot);
            }
            {
                // stage 8f: the groups the walk keeps (markNotCulled is called for them): not dead, not a bridge's, not empty, neither the node nor an ancestor dropped as occluded or out of the frustum (the chain of the walk, with the far
                // quirk), and for a node with children that is only partly in, its object bounds in the frustum too. By slot, one bit each. A fragment handle is not needed: a group that still has to be built is kept as well.
                {
                    // the far limit's hysteresis (cull_far_hysteresis): the previous kept set, copied (this publish can run on more than one thread)
                    static std::mutex kept_prev_mutex;
                    static std::vector<U32> kept_prev;
                    std::vector<U32> prev;
                    {
                        std::lock_guard<std::mutex> lock(kept_prev_mutex);
                        prev = kept_prev;
                    }
                    {
                        FarHysteresisScope far_scope(prev);
                        cull_kept_bits(s, P, occlusion, memo, list->mKept, 0.f, type_mask);
                    }
                    std::lock_guard<std::mutex> lock(kept_prev_mutex);
                    kept_prev = list->mKept;
                }
            }
            {
                // the groups the viewer's occluded retest asks for a verdict (ConsumerList::mOccAsk): occluded (flag 4), not the root, not a bridge's group, the parent neither occluded nor out of the frustum (the walk's chain, with the occlusion
                // cut) and the group's own box in the frustum (the chain without it: the far quirk is in it, a group past the far limit is asked when it comes inside). One slot each. The viewer tests each again with its live state.
                std::vector<U8> memo_occ(table, 0), memo_frustum(table, 0);        // (not static: this publish can run on more than one thread)
                for (U32 slot = 0; slot < table; ++slot)
                {
                    const RKVkBridge::CullRow& row = s.mTable[slot];
                    const U32 flags = row.mFlags;
                    if ((flags & (32u | 64u | 1u)) || !(flags & 4u) || row.mParent >= table)
                    {
                        continue;
                    }
                    const U8 parent_state = cull_chain_state(s, P, true, row.mParent, memo_occ, 0);
                    if (parent_state == ST_OCC || parent_state == ST_OUT)
                    {
                        continue;
                    }
                    if (cull_chain_state(s, P, false, slot, memo_frustum, 0) == ST_OUT)
                    {
                        continue;
                    }
                    list->mOccAsk.push_back(slot);
                }
            }
            RKVkBridge::consumerListPublish(std::move(list));
        }
    }
    if (job.mLodFlag & 1u)
    {
        // the LOD change bits of every row (the viewer reads them as the sort's candidates). The distance is LLSpatialPartition::calcDistance (the length from the camera to the object bounds centre, the squared ramp under 16 m) for the slop test
        // of LLSpatialGroup::changeLOD (the dirty bits and needsUpdate are the viewer's rows' flags, not looked at here). The rows of the groups of bridges hold the bridge's box, not the group's own bounds: no number for them.
        static std::vector<U32> lod_change;
        lod_change.assign((table + 31) / 32, 0);
        const U32 lod_frame = job.mLodFlag >> 1;        // (the viewer's own frame counter, LLViewerOctreeEntryData::getCurrentFrame(): needsUpdate() reads it)
        for (U32 slot = 0; slot < table; ++slot)
        {
            if (s.mTable[slot].mFlags & (32u | 64u))
            {
                continue;
            }
            const RKVkBridge::CullMapRow& m = s.mMap[slot];
            const U32 period = (m.mLodFlags >> 8) & 255u, hash = (m.mLodFlags >> 16) & 255u;
            // the whole of changeLOD(): the dirty bits, the round robin of needsUpdate() (every period frames, staggered by the group's hash), the slop test below
            // (the viewer reads this set one to three frames after the record's own: the turns of the three frames after it are in the set, its own live changeLOD() drops the ones that are not due yet; stage 8's LOD switch, RK_VK_LOD_CAND)
            bool change = (m.mLodFlags & 1u) != 0 || (period && ((lod_frame + 1) % period == hash || (lod_frame + 2) % period == hash || (lod_frame + 3) % period == hash));
            const F32 dx = m.mObjCenter[0] - P.mOrigin[0], dy = m.mObjCenter[1] - P.mOrigin[1], dz = m.mObjCenter[2] - P.mOrigin[2];
            F32 dist = sqrtf(dx * dx + dy * dy + dz * dz);
            if (dist < 16.f)
            {
                dist /= 16.f;
                dist *= dist;
                dist *= 16.f;
            }
            if (m.mSlop > 0.f)
            {
                const F32 ratio = (dist - m.mLastUpdateDistance) / (fmaxf(m.mLastUpdateDistance, m.mRadius));
                if (fabsf(ratio) >= m.mSlop)
                {
                    change = true;
                }
            }
            if (change)
            {
                lod_change[slot >> 5] |= 1u << (slot & 31u);
            }
        }
        RKVkBridge::lodListPublish(job.mPass, table, lod_change.data());
    }
}

void derive_publish_dispatch(DerivePub&& job);

// VkFlash (RK_VK_DIAG=1 only), on the worker where the drawn list is made: a view whose derived set changes by far more than a camera move changes it, while the scene is the same (geometry missing or doubled for a view or two).
// The test is the number of groups the derive lists against the view before: a sweep to a sparse direction moves it a few percent a view, a flash by a fifth or more (RK_VK_FLASH_TEST=1: 3 percent, to make events to read). A change
// starts an event: one line with the groups that left the set or joined it and why (the derive's own verdict of each row now: occluded, outside the frustum, its objects outside, no fragment, auto-hidden, dead, a bridge not marked), the
// camera's move and turn since the view before; and one line at its end: the count back within 10 percent of the one before inside 6 views is a flash, else a step. A status line every 600 views says it ran.
void flash_watch(const CullShadowState& s, const RKVkBridge::CullParams& P, bool occlusion, F32 hide_limit, const U32* type_mask, std::vector<U8>& memo, const std::vector<U8>& bridge_marked, const std::vector<U32>& vis_words, U64 count)
{
    static const bool test = getenv("RK_VK_FLASH_TEST") != nullptr;
    const double jump = test ? 0.03 : 0.20;
    static std::vector<U32> prev_vis;
    static U64 prev_count = 0, views = 0, events = 0, said = 0, base = 0, start_view = 0;
    static F32 prev_origin[3] = {}, prev_normal[3] = {};
    static bool open = false;
    ++views;
    const double change = prev_count ? ((double)count - (double)prev_count) / (double)prev_count : 0.0;
    if (open)
    {
        const bool back = fabs((double)count - (double)base) <= 0.10 * (double)base;
        if (back || views - start_view >= 6)
        {
            LL_INFOS("VkFlash") << "the change that started in view " << start_view << " " << (back ? "was a flash: back to " : "stayed: a step to ") << count << " groups after " << views - start_view << " views (before it " << base << ")" << LL_ENDL;
            open = false;
        }
    }
    else if (views > 40 && prev_count > 100 && fabs(change) > jump)
    {
        ++events;
        open = true;
        base = prev_count;
        start_view = views;
        if (said < 60)
        {
            ++said;
            U32 lost = 0, gained = 0, why[10] = {};
            const size_t words = std::min(prev_vis.size(), vis_words.size());
            for (size_t w = 0; w < words; ++w)
            {
                U32 gone = prev_vis[w] & ~vis_words[w];
                for (U32 joined = vis_words[w] & ~prev_vis[w]; joined; joined &= joined - 1)
                {
                    ++gained;
                }
                while (gone)
                {
                    U32 bit = 0;
                    while (!((gone >> bit) & 1u))
                    {
                        ++bit;
                    }
                    gone &= gone - 1;
                    const U32 slot = (U32)(w * 32 + bit);
                    if (slot >= s.mTable.size())
                    {
                        continue;
                    }
                    ++lost;
                    const int v = cull_row_verdict(s, P, slot, occlusion, hide_limit, type_mask, memo, bridge_marked);
                    ++why[v >= 0 && v < 10 ? v : 9];
                }
            }
            const F32 dx = P.mOrigin[0] - prev_origin[0], dy = P.mOrigin[1] - prev_origin[1], dz = P.mOrigin[2] - prev_origin[2];
            const F32 dot = P.mPlanes[0][0] * prev_normal[0] + P.mPlanes[0][1] * prev_normal[1] + P.mPlanes[0][2] * prev_normal[2];
            LL_INFOS("VkFlash") << "view " << views << " changes the derived set from " << prev_count << " to " << count << " groups (" << change * 100.0 << " percent): " << lost << " left the set, " << gained << " joined | why the ones that left are out now (verdict: passes "
                                << why[CV_PASS] << ", bridge not marked " << why[CV_GATE] << ", dead " << why[CV_DEAD] << ", no fragment " << why[CV_NOHANDLE] << ", render type off " << why[CV_TYPE] << ", occluded " << why[CV_OCC] << ", auto-hidden " << why[CV_HIDE]
                                << ", outside the frustum " << why[CV_FRUSTUM] << ", objects outside " << why[CV_OBJECTS] << ") | camera moved " << sqrtf(dx * dx + dy * dy + dz * dz) << " m, turned " << acosf(std::min(1.f, std::max(-1.f, dot))) * 57.29578f << " degrees since the view before" << LL_ENDL;
        }
    }
    if (views % 600 == 0)
    {
        RK_DIAG("VkFlash") << "watching: " << views << " views of the main view's derive, " << count << " groups now, " << events << " changes beyond " << jump * 100.0 << " percent so far" << (test ? " (RK_VK_FLASH_TEST)" : "") << LL_ENDL;
    }
    prev_vis = vis_words;
    prev_count = count;
    for (int k = 0; k < 3; ++k)
    {
        prev_origin[k] = P.mOrigin[k];
        prev_normal[k] = P.mPlanes[0][k];
    }
}

bool cull_derive_main_view(const RKVkBridge::ShadowPacketsHeader& h, const U8* view_blob, std::vector<U32>* own)
{
    // The main view's derive (T4b-2 of doc/vulkan/PLAN-visible-set-owner.md): the listed set from the worker's own rows and this record's planes, which the worker draws from. The record names no handles for the main view: the viewer sends the
    // groups it can say better than a row a frame old (the marked bridges' groups, the handles changed in the last 3 frames) and nothing else. What the consumers read is made by the derive thread (derive_publish).
    CullShadowState& s = sCullShadow;
    U32 own_flag, lod_flag;
    memcpy(&own_flag, view_blob + sizeof(RKVkBridge::CullParams) + 8, 4);
    memcpy(&lod_flag, view_blob + sizeof(RKVkBridge::CullParams), 4);       // (view extras [0]: bit 0 = the viewer asks for the LOD numbers, the other bits the viewer's frame counter)
    CullDeriveStats& d = sCullDerive;
    const auto t0 = std::chrono::steady_clock::now();
    if (s.mTable.empty() || s.mMap.size() != s.mTable.size())
    {
        ++d.mNoTable;
        return false;
    }
    RKVkBridge::CullParams P;
    memcpy(&P, view_blob, sizeof(P));
    std::vector<U32>* own_out = own_flag == 1 && own ? own : nullptr;       // the list the worker draws from (the derived set, by slot)
    if (own_out)
    {
        own_out->clear();
    }
    const bool occlusion = P.mPad[0] != 0;
    F32 hide_limit;
    memcpy(&hide_limit, &P.mPad[1], 4);
    const U32* type_mask = &P.mPad[2];
    U32 marked_count;
    memcpy(&marked_count, view_blob + sizeof(RKVkBridge::CullParams) + 4, 4);
    const U8* marked_slots = view_blob + sizeof(RKVkBridge::CullParams) + 16;      // (after the 16 bytes of view extras: the root slots of the bridges the walk marked)
    U32 bridge_handle_count;
    memcpy(&bridge_handle_count, view_blob + sizeof(RKVkBridge::CullParams) + 12, 4);
    const U8* bridge_handles = marked_slots + (size_t)marked_count * 4;           // (then the handles the viewer names: the marked bridges' groups and the handles changed in the last 3 frames, exact)
    ++d.mViews;
    const U32 table = (U32)s.mTable.size();
    static std::vector<U8> memo;
    memo.assign(table, 0);
    static std::vector<U8> bridge_marked;
    bridge_marked.assign(table, 0);
    for (U32 i = 0; i < marked_count; ++i)
    {
        U32 root;
        memcpy(&root, marked_slots + (size_t)i * 4, 4);
        if (root < table)
        {
            bridge_marked[root] = 1;
        }
    }
    static std::vector<U32> vis_words;
    vis_words.assign((table + 31) / 32, 0);
    const U64 derived_before = d.mDerived;
    static std::vector<U32> far_prev_draw;      // the set the last derive accepted, by slot: the far limit's hysteresis (cull_far_hysteresis)
    {
    FarHysteresisScope far_scope(far_prev_draw);
    for (U32 slot = 0; slot < table; ++slot)
    {
        const int v = cull_row_verdict(s, P, slot, occlusion, hide_limit, type_mask, memo, bridge_marked);
        if (v == CV_NOHANDLE && !(s.mTable[slot].mFlags & (16u | 32u)) && !(s.mTable[slot].mFlags & 64u) && cull_row_verdict(s, P, slot, occlusion, hide_limit, type_mask, memo, bridge_marked, false) == CV_PASS)
        {
            vis_words[slot >> 5] |= 1u << (slot & 31u);     // (a group with no fragment, an alpha-only group: not in the handle list, in the visible set: it has a stamp too)
        }
        if (v != CV_PASS)
        {
            continue;
        }
        vis_words[slot >> 5] |= 1u << (slot & 31u);         // (the exact derived set by slot, published below: the visible stamps follow it, stage 8b)
        ++d.mDerived;
        if (own_out && !(s.mTable[slot].mFlags & 64u) && s.mRecords - s.mHandleStamp[slot] > 2)
        {
            own_out->push_back(s.mMap[slot].mHandle);       // (a bridge's group, or a group whose fragment handle changed in the last records: the viewer's own handle below)
        }
    }
    {
        // <FS> 2026-11-27 bug hunt (the viewer's RK_VK_WATCH_OBJECT; stays as a debug tool, off unless the variable is set): the worker's own verdict on the watched object's group, one line when the slot, the verdict or the derived set's answer changes
        const U32 watch_slot = RKVkBridge::sWatchSlot.load();
        static U32 last_slot = ~0u;
        static int last_verdict = -1;
        static bool last_in = false;
        if (watch_slot < table)
        {
            const int verdict = cull_row_verdict(s, P, watch_slot, occlusion, hide_limit, type_mask, memo, bridge_marked);
            const bool in_set = ((vis_words[watch_slot >> 5] >> (watch_slot & 31u)) & 1u) != 0;
            static RKVkBridge::CullRow last_row;
            const bool row_changed = memcmp(&last_row, &s.mTable[watch_slot], sizeof(last_row)) != 0;
            if (watch_slot != last_slot || verdict != last_verdict || in_set != last_in || row_changed)
            {
                last_slot = watch_slot;
                last_verdict = verdict;
                last_in = in_set;
                last_row = s.mTable[watch_slot];
                const RKVkBridge::CullRow& r = s.mTable[watch_slot];
                F32 d2 = 0.f;
                for (int k = 0; k < 3; ++k)
                {
                    const F32 t = fmaxf(fmaxf(r.mExtMin[k] - P.mOrigin[k], P.mOrigin[k] - r.mExtMax[k]), 0.f);
                    d2 += t * t;
                }
                const F32 nearest = sqrtf(d2);
                LL_INFOS("VkWatch") << "worker, record of frame " << h.mPass << ", slot " << watch_slot << ": verdict " << verdict << " (0 pass, 1 dead, 2 no handle, 3 render type, 4 occluded, 5 auto-hide, 6 frustum, 7 objects, 8 bridge gate), in the derived set "
                    << in_set << " | far limit radius " << P.mCornerDist << ", the row's extents (" << r.mExtMin[0] << "," << r.mExtMin[1] << "," << r.mExtMin[2] << ")..(" << r.mExtMax[0] << "," << r.mExtMax[1] << "," << r.mExtMax[2] << "), nearest point "
                    << nearest << " m from the camera (" << (nearest - P.mCornerDist) << " m outside the limit), exact sphere answer " << cull_sphere_res(P, r.mExtMin, r.mExtMax) << ", accepted last derive " << (cull_far_hysteresis(watch_slot) > 0.f ? 1 : 0)
                    << ", row flags " << r.mFlags << LL_ENDL;
            }
        }
        else
        {
            last_slot = ~0u;
        }
    }
    }
    far_prev_draw = vis_words;
    if (rk_diag_on())
    {
        flash_watch(s, P, occlusion, hide_limit, type_mask, memo, bridge_marked, vis_words, d.mDerived - derived_before);
    }
    {
        DerivePub job;
        job.mPass = h.mPass;
        job.mLodFlag = lod_flag;
        job.mOcclusion = occlusion;
        job.mHideLimit = hide_limit;
        job.mParams = P;
        job.mVis = vis_words;
        job.mMarked.reserve(marked_count);
        for (U32 i = 0; i < marked_count; ++i)
        {
            U32 root;
            memcpy(&root, marked_slots + (size_t)i * 4, 4);
            job.mMarked.push_back(root);
        }
        derive_publish_dispatch(std::move(job));
    }
    d.mMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (d.mViews % 600 == 0)
    {
        RK_DIAG("VkCullDerive") << "main view derive, over " << d.mViews << " views: " << d.mMs / (double)d.mViews << " ms each, " << (double)d.mDerived / (double)d.mViews << " groups derived a view, no table " << d.mNoTable << ", drawn from the derive " << d.mOwnUsed << LL_ENDL;
    }
    if (own_out)
    {
        // the groups the viewer names come exactly: a bridge's groups get new fragments often (animesh, attachments), and a handle taken from rows a frame old would leave the group out for a frame (a flicker)
        for (U32 i = 0; i < bridge_handle_count; ++i)
        {
            U32 hd;
            memcpy(&hd, bridge_handles + (size_t)i * 4, 4);
            own_out->push_back(hd);
        }
        ++d.mOwnUsed;
        return true;
    }
    return false;
}

// kind 43 (stage 10a): a view asks for its kept set by id (blob: a CullParams; mFragment = the id, mPass = the viewer's frame). The kept set of the planes, no occlusion, answered under the id for the owner view to read.
// the answer to one request (stage 10a): the kept set of the view, by slot, from the table copy given (the render thread's own in the inline mode, the derive thread's in the thread mode); never both at once
void view_request_run(const CullShadowState& s, U32 id, U32 frame, const RKVkBridge::CullParams& params)
{
    static U64 asked = 0, answered = 0;
    ++asked;
    if (s.mTable.empty() || s.mMap.size() != s.mTable.size())
    {
        return;
    }
    auto set = std::make_shared<RKVkBridge::ViewSet>();
    set->mId = id;
    set->mFrame = frame;
    set->mTable = (U32)s.mTable.size();
    set->mParams = params;
    static std::vector<U8> memo;
    memo.assign(s.mTable.size(), 0);
    // (stage 10d: bit 9 of mPad[0] = the request asks for the late list's margin: the motion bounds of the request, times the factor in mFactors[1])
    const F32 factor = (set->mParams.mPad[0] & 0x200u) ? set->mParams.mFactors[1] : 0.f;
    cull_kept_bits(s, set->mParams, false, memo, set->mKept, factor);
    RKVkBridge::viewSetPublish(std::move(set));
    if (++answered % 600 == 1)
    {
        RK_DIAG("VkCullDerive") << "view requests (stage 10a): " << asked << " asked, " << answered << " answered" << LL_ENDL;
    }
}

// <FS> 2026-11-17 (doc/vulkan/PLAN-visible-set-owner.md, "off the render thread"): the requests of the cascades, the spot passes and the probe faces are answered on a thread of their own. The render thread was the frame's critical path
// (95 % busy in the stack lap st2 against 86 % in defaults, the main thread pinned in both; the main thread's pool idle): a kept pass over the whole table for each of about 4 to 6 requests a frame is work it need not do, the answer goes
// to the viewer a frame or three later whoever makes it. The thread has a table copy of its own: the render thread hands it each delta record (as it applies it to its own copy) and each request, in the order they arrive, so a request sees
// the table the inline answer saw.
struct DeriveThread
{
    struct Job
    {
        bool mRequest = false, mReset = false, mPublish = false;
        DerivePub mPub;             // mPublish: what the main view's derive publishes for the consumers (derive_publish)
        U32 mTable = 0, mId = 0, mFrame = 0;
        RKVkBridge::CullParams mParams;
        std::vector<U32> mSlots;
        std::vector<RKVkBridge::CullRow> mRows;
        std::vector<RKVkBridge::CullMapRow> mMap;
    };
    std::mutex mMutex;
    std::condition_variable mCv;
    std::deque<Job> mQueue;
    CullShadowState mS;                 // (only mTable and mMap are used)
    U64 mDropped = 0;
    bool mStarted = false;
    bool mStop = false;             // <FS> the viewer is exiting: the thread ends (it used to be detached and still waiting)
    std::thread mThread;

    void push(Job&& job)
    {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if ((job.mRequest || job.mPublish) && mQueue.size() > 400)
            {
                ++mDropped;             // (a stalled thread: a request and a publication are made again by the next frame's, a delta is never dropped)
                return;
            }
            mQueue.push_back(std::move(job));
            if (!mStarted)
            {
                mStarted = true;
                mThread = std::thread([this] { run(); });
            }
        }
        mCv.notify_one();
    }

    void apply(Job& j)
    {
        if (j.mReset)
        {
            RKVkBridge::CullRow dead;
            memset(&dead, 0, sizeof(dead));
            dead.mFlags = 33u;
            mS.mTable.assign(j.mTable, dead);
            mS.mMap.assign(j.mTable, RKVkBridge::CullMapRow());
        }
        else
        {
            RKVkBridge::CullRow dead;
            memset(&dead, 0, sizeof(dead));
            dead.mFlags = 33u;
            mS.mTable.resize(j.mTable, dead);
            mS.mMap.resize(j.mTable, RKVkBridge::CullMapRow());
        }
        for (size_t i = 0; i < j.mSlots.size(); ++i)
        {
            const U32 slot = j.mSlots[i];
            if (slot >= j.mTable)
            {
                continue;
            }
            mS.mTable[slot] = j.mRows[i];
            mS.mMap[slot] = j.mMap[i];
        }
    }

    void run()
    {
        std::deque<Job> batch;
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mCv.wait(lock, [this] { return mStop || !mQueue.empty(); });
                if (mStop)
                {
                    return;     // (what is queued was for frames that will not be drawn)
                }
                batch.swap(mQueue);
            }
            for (Job& j : batch)
            {
                if (j.mPublish)
                {
                    derive_publish(mS, j.mPub);
                }
                else if (j.mRequest)
                {
                    view_request_run(mS, j.mId, j.mFrame, j.mParams);
                }
                else
                {
                    apply(j);
                }
            }
            batch.clear();
        }
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mStop = true;
        }
        mCv.notify_all();
        if (mThread.joinable())
        {
            mThread.join();
        }
    }
};

DeriveThread& derive_thread()
{
    static DeriveThread* t = new DeriveThread();        // (never destroyed; its thread is ended by stop_derive_thread)
    return *t;
}

void stop_derive_thread()
{
    derive_thread().stop();
}

void derive_publish_dispatch(DerivePub&& job)
{
    DeriveThread::Job j;
    j.mPublish = true;
    j.mPub = std::move(job);
    derive_thread().push(std::move(j));
}

void on_view_request(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    RKVkBridge::CullParams params;
    memcpy(&params, blob, sizeof(params));
    DeriveThread::Job job;
    job.mRequest = true;
    job.mId = h.mFragment;
    job.mFrame = h.mPass;
    job.mParams = params;
    derive_thread().push(std::move(job));
}

// kind 35: delta rows for the worker's copy of the table (blob: CullParams, slots[mEntries] padded to 16 bytes, rows[mEntries]); mMatrices = rows of the whole table, mPaletteFloats 1 = start the copy afresh
void on_cull_rows(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    CullShadowState& s = sCullShadow;
    ++s.mRecords;
    const U32 table = h.mMatrices;
    if (!table)
    {
        return;
    }
    // the delta goes into the copy first, whatever happens to this record's test: the next record builds on it
    {
        RKVkBridge::CullRow dead;
        memset(&dead, 0, sizeof(dead));
        dead.mFlags = 33u;
        const RKVkBridge::CullMapRow no_map;
        if (h.mPaletteFloats == 1)
        {
            s.mTable.assign(table, dead);
            s.mMap.assign(table, no_map);
            s.mHandleStamp.assign(table, 0);
        }
        else
        {
            s.mTable.resize(table, dead);
            s.mMap.resize(table, no_map);
            s.mHandleStamp.resize(table, 0);
        }
        const U8* p = blob + sizeof(RKVkBridge::CullParams);
        const U32* slots = (const U32*)p;
        const size_t slot_bytes = ((size_t)h.mEntries * 4 + 15) & ~(size_t)15;
        const U8* rows = p + slot_bytes;
        const U8* map_rows = rows + (size_t)h.mEntries * sizeof(RKVkBridge::CullRow);        // stage 3: one map row after the rows for each of them
        for (U32 i = 0; i < h.mEntries; ++i)
        {
            U32 slot;
            memcpy(&slot, slots + i, 4);
            if (slot >= table)
            {
                continue;
            }
            memcpy(&s.mTable[slot], rows + (size_t)i * sizeof(RKVkBridge::CullRow), sizeof(RKVkBridge::CullRow));
            {
                RKVkBridge::CullMapRow incoming;
                memcpy(&incoming, map_rows + (size_t)i * sizeof(RKVkBridge::CullMapRow), sizeof(RKVkBridge::CullMapRow));
                const U32 old_handle = s.mMap[slot].mHandle;
                if (incoming.mHandle != old_handle)
                {
                    s.mHandleStamp[slot] = s.mRecords;
                }
                s.mMap[slot] = incoming;
            }
        }
        {
            // the derive thread's copy of the table gets the same delta, in the same order as the requests (see DeriveThread)
            DeriveThread::Job job;
            job.mReset = h.mPaletteFloats == 1;
            job.mTable = table;
            job.mSlots.resize(h.mEntries);
            job.mRows.resize(h.mEntries);
            job.mMap.resize(h.mEntries);
            if (h.mEntries)
            {
                memcpy(job.mSlots.data(), slots, (size_t)h.mEntries * 4);
                memcpy(job.mRows.data(), rows, (size_t)h.mEntries * sizeof(RKVkBridge::CullRow));
                memcpy(job.mMap.data(), map_rows, (size_t)h.mEntries * sizeof(RKVkBridge::CullMapRow));
            }
            derive_thread().push(std::move(job));
        }
    }
}


// <FS> GPU particles G1 (doc/vulkan/PLAN-gpu-particles-gpu-sort.md): the sort of the particle record stores. One workgroup a store (at most 1024 records): the position of each record at the frame's clock
// (the laws of RKViewerPartRecord::evaluate, the bounce as a floor only: it is an order, not a picture), its key (class, then distance along the camera's at axis, back to front), a bitonic sort in shared
// memory, and the order of the slots written 16 bits each to the store's index buffer. The draws read it (alphaPullV.glsl, rk_particle_corner, flags & 32).
static const char* kParticleSortShader = R"GLSL(
#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
layout(local_size_x = 256) in;
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer V4 { vec4 v[]; };
layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer V2 { vec2 t[]; };
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer RW { uint r[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) buffer O4 { vec4 v[]; };
layout(buffer_reference, std430, buffer_reference_align = 8) buffer O2 { vec2 t[]; };
layout(buffer_reference, std430, buffer_reference_align = 4) buffer OW { uint w[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Jobs { uint j[]; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Sources { vec4 s[]; };
layout(push_constant) uniform PC { uvec2 jobs; uvec2 sources; vec4 at; vec4 origin; } pc;
shared uint sKey[1024];
shared uint sIdx[1024];

// the job in registers: the record store's base address and the offsets of its arrays, the row buffer's, the count and the first source
uvec2 gStore;
uint gON, gOT, gOW, gOS0, gOS1, gOS2, gOC;
uvec2 gRows;
uint gRN, gRT, gRC, gRE;
uint gSrc;

uvec2 addr(uvec2 base, uint off)
{
    uint carry;
    uint lo = uaddCarry(base.x, off, carry);
    return uvec2(lo, base.y + carry);
}

// the vertical motion above a floor at height 0 with the bounce of RKViewerPartRecord::evaluate (rk_bounce_z in llviewerpartsim.cpp): the flights between the bounces
void bounce_z(float z0, float v0, float a, float age, out float z_out, out float v_out)
{
    float z = z0, v = v0, left = age;
    if (z < 0.0)
    {
        z = -z;
        v *= -0.75;
    }
    for (int bounce = 0; bounce < 24; ++bounce)
    {
        float hit = -1.0;
        if (a == 0.0)
        {
            if (v < 0.0)
            {
                hit = max(-z / v, 0.0);
            }
        }
        else
        {
            float disc = v * v - 2.0 * a * z;
            if (disc >= 0.0)
            {
                float root = sqrt(disc);
                float t1 = (-v - root) / a, t2 = (-v + root) / a;
                float lo = min(t1, t2), hi = max(t1, t2);
                if (lo > -1e-7 && v + a * lo < 0.0)
                {
                    hit = max(lo, 0.0);
                }
                else if (hi > -1e-7 && v + a * hi < 0.0)
                {
                    hit = max(hi, 0.0);
                }
            }
        }
        if (hit < 0.0 || hit > left)
        {
            z_out = z + v * left + 0.5 * a * left * left;
            v_out = v + a * left;
            return;
        }
        v = (v + a * hit) * -0.75;
        z = 0.0;
        left -= hit;
        if (abs(v) < 0.02 && a <= 0.0)
        {
            break;
        }
    }
    z_out = 0.0;
    v_out = 0.0;
}

struct Part { vec3 pos; vec3 vel; vec2 half_size; vec4 color; float glow; uint cls; };

// a record at the frame's clock: RKViewerPartRecord::evaluate, and the colour, scale and glow of its age (the same arithmetic as the CPU's, in the same order)
Part eval_record(uint slot)
{
    vec4 a = V4(gStore).v[slot];                        // pos0, t0 high
    vec4 b = V4(addr(gStore, gON)).v[slot];             // vel0, t0 low
    vec4 c = V4(addr(gStore, gOT)).v[slot];             // accel, max age
    vec4 d = V4(addr(gStore, gOW)).v[slot];             // target at spawn, floor height
    vec2 scale0 = V2(addr(gStore, gOS0)).t[slot];
    vec2 scale1 = V2(addr(gStore, gOS1)).t[slot];
    uvec2 misc = floatBitsToUint(V2(addr(gStore, gOS2)).t[slot]);
    vec4 color0 = unpackUnorm4x8(RW(addr(gStore, gOC)).r[slot]);
    vec4 color1 = unpackUnorm4x8(misc.y);
    uint flags = misc.x;
    uint mode = (flags >> 16) & 3u;
    bool bounce = ((flags >> 18) & 1u) != 0u;

    Sources table = Sources(pc.sources);
    vec4 clock = table.s[0];
    float age = (clock.x - a.w) + (clock.y - b.w);
    float max_age = c.w;
    float frac = age / max_age;
    bool alive = age >= 0.0 && age <= max_age;

    vec3 pos0 = a.xyz, vel0 = b.xyz, acc = c.xyz;
    vec3 src_pos = vec3(0.0), src_target = vec3(0.0);
    if (mode != 0u)
    {
        uint k = gSrc + (flags >> 24);
        src_pos = table.s[1u + 2u * k].xyz;
        src_target = table.s[2u + 2u * k].xyz;
    }
    Part p;
    if (mode == 2u)
    {
        vec3 delta = src_target - src_pos;
        p.pos = src_pos + delta * frac;
        p.vel = delta;
    }
    else if (mode == 3u)
    {
        // the pull towards the target solved (RKViewerPartRecord::evaluate)
        float r0 = max_age, r = max(max_age - age, 0.0);
        float rho = r / r0, rho4 = rho * rho * rho * rho;
        vec3 u0 = (d.xyz - pos0) / r0;
        vec3 w0 = u0 - vel0;
        vec3 cc = w0 + acc * (r0 / 3.0);
        vec3 u = u0 + cc * (0.25 * (1.0 - rho4)) - acc * ((r0 - r) / 3.0);
        vec3 w = cc * rho4 - acc * (r / 3.0);
        p.pos = src_target - u * r;
        p.vel = u - w;
    }
    else
    {
        vec3 base = (mode == 1u) ? src_pos : pos0;
        p.pos = base + vel0 * age + acc * (0.5 * age * age);
        p.vel = vel0 + acc * age;
        if (bounce)
        {
            float floor_z = (mode == 1u) ? src_pos.z : d.w;
            float z0 = (mode == 1u) ? 0.0 : pos0.z - d.w;
            float z, v;
            bounce_z(z0, vel0.z, acc.z, age, z, v);
            p.pos.z = floor_z + z;
            p.vel.z = v;
        }
    }
    vec2 scale = ((flags >> 20) & 1u) != 0u ? scale0 * (1.0 - frac) + frac * scale1 : scale0;
    p.color = ((flags >> 19) & 1u) != 0u ? color0 * (1.0 - frac) + color1 * frac : color0;
    float glow_start = float(flags & 255u) / 255.0, glow_end = float((flags >> 8) & 255u) / 255.0;
    p.glow = floor((glow_start + (glow_end - glow_start) * frac) * 255.0 + 0.5) / 255.0;
    p.half_size = alive ? 0.5 * scale : vec2(0.0);      // (a dead record draws a degenerate quad)
    if (((flags >> 21) & 1u) == 0u || dot(p.vel, p.vel) == 0.0)
    {
        p.vel = vec3(0.0);                              // (only a follow-velocity particle turns to its velocity)
    }
    p.cls = (flags >> 22) & 3u;
    return p;
}

uint sort_key(uint slot)
{
    Part p = eval_record(slot);
    float dist = dot(p.pos - pc.origin.xyz, pc.at.xyz);
    uint u = floatBitsToUint(dist);
    u ^= ((u >> 31) != 0u) ? 0xFFFFFFFFu : 0x80000000u;      // ascending with the distance
    return (p.cls << 30) | ((~u) >> 2);                      // the class first, the far ones first
}

void main()
{
    uint job = gl_WorkGroupID.x;
    uint tid = gl_LocalInvocationID.x;
    Jobs J = Jobs(pc.jobs);
    uint b = job * 32u;
    gStore = uvec2(J.j[b + 0u], J.j[b + 1u]);
    gON = J.j[b + 2u]; gOT = J.j[b + 3u]; gOW = J.j[b + 4u]; gOS0 = J.j[b + 5u]; gOS1 = J.j[b + 6u]; gOS2 = J.j[b + 7u]; gOC = J.j[b + 8u];
    gRows = uvec2(J.j[b + 9u], J.j[b + 10u]);
    gRN = J.j[b + 11u]; gRT = J.j[b + 12u]; gRC = J.j[b + 13u]; gRE = J.j[b + 14u];
    uint n = J.j[b + 15u];
    gSrc = J.j[b + 16u];
    if (n > 1024u) return;
    // the network covers the next power of two at or above n, not always 1024 (the stores average 34 to 96 particles: 55 stages of 1024 slots were 15 stages of 64 or 128): the padding keys still sort last
    uint N = 2u;
    while (N < n) N <<= 1;
    for (uint i = tid; i < N; i += 256u)
    {
        sKey[i] = (i < n) ? sort_key(i) : 0xFFFFFFFFu;
        sIdx[i] = i;
    }
    barrier();
    for (uint k = 2u; k <= N; k <<= 1)
    {
        for (uint j = k >> 1; j > 0u; j >>= 1)
        {
            for (uint i = tid; i < N; i += 256u)
            {
                uint ixj = i ^ j;
                if (ixj > i)
                {
                    bool up = (i & k) == 0u;
                    uint ki = sKey[i], kj = sKey[ixj];
                    if ((ki > kj) == up)
                    {
                        sKey[i] = kj;
                        sKey[ixj] = ki;
                        uint t = sIdx[i];
                        sIdx[i] = sIdx[ixj];
                        sIdx[ixj] = t;
                    }
                }
            }
            barrier();
        }
    }
    // the rows, in the sorted order, as the stage 1 draws read them (alphaPullV.glsl, flags & 16): positions (centre, kind 0), normals (velocity of a follow-velocity particle), texcoord0 (half size), colour, emissive (glow in the alpha byte)
    O4 row_pos = O4(gRows);
    O4 row_vel = O4(addr(gRows, gRN));
    O2 row_size = O2(addr(gRows, gRT));
    OW row_col = OW(addr(gRows, gRC));
    OW row_glow = OW(addr(gRows, gRE));
    for (uint r = tid; r < n; r += 256u)
    {
        Part p = eval_record(sIdx[r]);
        row_pos.v[r] = vec4(p.pos, 0.0);
        row_vel.v[r] = vec4(p.vel, 0.0);
        row_size.t[r] = p.half_size;
        row_col.w[r] = packUnorm4x8(p.color);
        row_glow.w[r] = packUnorm4x8(vec4(0.0, 0.0, 0.0, p.glow));
    }
}
)GLSL";

struct ParticleSortState
{
    bool mTried = false, mReady = false;
    VkPipelineLayout mLayout = VK_NULL_HANDLE;
    VkPipeline mPipe = VK_NULL_HANDLE;
    U64 mRecords = 0, mJobs = 0, mBad = 0, mLast = 0;
};
ParticleSortState sPartSort;

bool part_sort_init()
{
    ParticleSortState& s = sPartSort;
    if (s.mReady)
    {
        return true;
    }
    if (s.mTried)
    {
        return false;
    }
    s.mTried = true;
    VkDevice dev = Context::instance().getDevice();
    VkShaderModule mod = hiz_compile(kParticleSortShader, "particle sort");
    if (mod == VK_NULL_HANDLE)
    {
        return false;
    }
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 48 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(dev, &li, nullptr, &s.mLayout) != VK_SUCCESS)
    {
        return false;
    }
    VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    pi.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pi.stage.pName = "main";
    pi.stage.module = mod;
    pi.layout = s.mLayout;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &pi, nullptr, &s.mPipe) != VK_SUCCESS)
    {
        return false;
    }
    s.mReady = true;
    RK_DIAG("VkScene") << "particle sort pipeline ready" << LL_ENDL;
    return true;
}

// kind 36: the jobs (16 words each: store vertex buffer, row buffer, the store's offsets (normal, tangent, weight4, texcoord0, texcoord1, texcoord2, colour), the rows' (normal, texcoord0, colour, emissive), record count, first source), then the source table
// (mParticleFloats floats: a (now) row and 8 floats a source); mViewProj[0..2] = the camera's at axis, [4..6] its position
void on_particle_sort(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    ParticleSortState& s = sPartSort;
    ++s.mRecords;
    if (!part_sort_init() || h.mEntries == 0)
    {
        return;
    }
    Renderer& r = Renderer::instance();
    Context& ctx = Context::instance();
    const U32* in = (const U32*)blob;
    const F32* sources_in = (const F32*)(blob + 64ull * h.mEntries);
    Renderer::ScratchAlloc jobs = r.allocVertexScratch(128ull * h.mEntries);
    Renderer::ScratchAlloc sources = r.allocVertexScratch(4ull * std::max<U32>(h.mParticleFloats, 4));
    if (!jobs.mPtr || !jobs.mAddress || !sources.mPtr || !sources.mAddress)
    {
        ++s.mBad;
        return;
    }
    memcpy(sources.mPtr, sources_in, 4ull * h.mParticleFloats);
    U32* out = (U32*)jobs.mPtr;
    static thread_local std::vector<U32> used;
    used.clear();
    const U64 frame_now = ctx.getFrameNumber();
    U32 valid = 0;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const U32* j = in + 16ull * i;
        Buf* vb = packet_buffer_used(j[0], frame_now);
        Buf* rb = packet_buffer_used(j[1], frame_now);
        if (!vb || !rb || !vb->mVk.valid() || !rb->mVk.valid() || !vb->mVk.mAddress || !rb->mVk.mAddress)
        {
            ++s.mBad;
            continue;
        }
        {
            // <FS> the shader reads slots 0 .. count - 1 of every array of the store and writes the same of every array of the rows: a count that does not fit would read and write past the buffers (release sweep
            // 2026-12-05; the viewer no longer sends one). Element sizes as the shader declares them
            static const U32 store_bytes[7] = { 16, 16, 16, 8, 8, 8, 4 };      // normal, tangent, weight4, texcoord0, texcoord1, texcoord2, colour
            static const U32 row_bytes[4] = { 16, 8, 4, 4 };                  // normal, texcoord0, colour, emissive
            const U64 n = j[13], store_size = (U64)vb->mVk.mSize, rows_size = (U64)rb->mVk.mSize;
            bool fits = n * 16 <= store_size && n * 16 <= rows_size;          // (the positions, at the start of both)
            for (int k = 0; fits && k < 7; ++k)
            {
                fits = (U64)j[2 + k] + n * store_bytes[k] <= store_size;
            }
            for (int k = 0; fits && k < 4; ++k)
            {
                fits = (U64)j[9 + k] + n * row_bytes[k] <= rows_size;
            }
            if (!fits)
            {
                static U32 told = 0;
                if (told++ < 10)
                {
                    LL_WARNS("VkScene") << "a particle sort job does not fit its buffers and is not run: " << n << " particles, store " << store_size << " bytes, rows " << rows_size << " bytes" << LL_ENDL;
                }
                ++s.mBad;
                continue;
            }
        }
        const U64 pa = (U64)vb->mVk.mAddress, ra = (U64)rb->mVk.mAddress;
        U32* o = out + 32ull * valid;
        memset(o, 0, 128);
        o[0] = (U32)pa;
        o[1] = (U32)(pa >> 32);
        for (int k = 0; k < 7; ++k)
        {
            o[2 + k] = j[2 + k];            // the store's offsets: normal, tangent, weight4, texcoord0, texcoord1, texcoord2, colour
        }
        o[9] = (U32)ra;
        o[10] = (U32)(ra >> 32);
        for (int k = 0; k < 4; ++k)
        {
            o[11 + k] = j[9 + k];           // the rows': normal, texcoord0, colour, emissive
        }
        o[15] = j[13];
        o[16] = j[14];
        used.push_back(j[0]);
        used.push_back(j[1]);
        ++valid;
    }
    if (!valid)
    {
        return;
    }
    ensure_buffers_current(used, 0);
    struct SortPc { U32 mJobs[2]; U32 mSources[2]; F32 mAt[4]; F32 mOrigin[4]; } pc;
    static_assert(sizeof(SortPc) == 48, "particle sort push constants");
    const U64 ja = (U64)jobs.mAddress, sa = (U64)sources.mAddress;
    pc.mJobs[0] = (U32)ja; pc.mJobs[1] = (U32)(ja >> 32);
    pc.mSources[0] = (U32)sa; pc.mSources[1] = (U32)(sa >> 32);
    pc.mAt[0] = h.mViewProj[0]; pc.mAt[1] = h.mViewProj[1]; pc.mAt[2] = h.mViewProj[2]; pc.mAt[3] = 0.f;
    pc.mOrigin[0] = h.mViewProj[4]; pc.mOrigin[1] = h.mViewProj[5]; pc.mOrigin[2] = h.mViewProj[6]; pc.mOrigin[3] = 0.f;
    const VkPipeline pipe = s.mPipe;
    const VkPipelineLayout layout = s.mLayout;
    r.recordExternal({}, [&](VkCommandBuffer cmd) {
        if (RKVkBridge::gPhaseTiming)
        {
            ctx.gpuStamp(Context::stampTag("particle sort"));
        }
        VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT; mb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, valid, 1, 1);
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT; mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier2(cmd, &di);
    });
    s.mJobs += valid;
    if (s.mRecords - s.mLast >= 600)
    {
        s.mLast = s.mRecords;
        RK_DIAG("VkScene") << "particle sort over " << s.mRecords << " records: " << (double)s.mJobs / (double)s.mRecords << " stores a record, " << s.mBad << " refused" << LL_ENDL;
    }
}

// <FS> S1 retained fragments: the table id -> entries (kinds 11-13 of RKVkBridge::shadowPackets). Ordered with the draws by the queue, so a release never overtakes a pass that uses it.
static std::unordered_map<U32, std::vector<RKVkBridge::ShadowPacketEntry>> sShadowFragments;
static U64 sFragmentMissing = 0;

void on_shadow_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob);
static void on_shadow_fragments(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    typedef RKVkBridge::ShadowPacketEntry Entry;
    if (h.mKind == 18) { res_retain_alpha(h, blob); return; }
    if (h.mKind == 19) { res_tex_update(h, blob); return; }
    if (h.mKind >= 14 && h.mKind <= 17)
    {
        // timing per kind (RK_VK_SCENE_TIMES=1): what the resident records cost the worker
        static const bool timed = getenv("RK_VK_SCENE_TIMES") != nullptr;
        static U64 ns[4] = {}, calls[4] = {}, last_log = 0;
        const auto t0 = std::chrono::steady_clock::now();
        if (h.mKind == 14) res_retain(h, blob);
        else if (h.mKind == 15) res_matrices(h, blob);
        else if (h.mKind == 16) res_draw(h, blob);
        else res_note(h, blob);
        if (timed)
        {
            ns[h.mKind - 14] += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            ++calls[h.mKind - 14];
            const U64 now = (U64)Context::instance().getFrameNumber();
            if (now >= last_log + 300)
            {
                last_log = now;
                RK_DIAG("VkScene") << "resident records, worker time: retain " << ns[0] / 1000000 << " ms in " << calls[0] << " calls, matrices " << ns[1] / 1000000 << " ms in " << calls[1] << ", draw "
                    << ns[2] / 1000000 << " ms in " << calls[2] << ", note " << ns[3] / 1000000 << " ms in " << calls[3] << " (totals)" << LL_ENDL;
            }
        }
        return;
    }
    if (h.mKind == 11)
    {
        sShadowFragments[h.mFragment].assign((const Entry*)blob, (const Entry*)blob + h.mEntries);
        return;
    }
    if (h.mKind == 12)
    {
        const U32* ids = (const U32*)blob;
        for (U32 i = 0; i < h.mEntries; ++i)
        {
            sShadowFragments.erase(ids[i]);
            res_release(ids[i]);
        }
        return;
    }
    struct Ref { U32 mId, mMapOffset; };
    const Ref* refs = (const Ref*)blob;
    const U32* map = (const U32*)(blob + sizeof(Ref) * h.mEntries);
    const U8* matrices = (const U8*)(map + h.mPaletteFloats);
    static thread_local std::vector<U8> expanded;
    size_t total = 0;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        auto it = sShadowFragments.find(refs[i].mId);
        total += it == sShadowFragments.end() ? 0 : it->second.size();
    }
    expanded.resize(total * sizeof(Entry) + 64 * (size_t)h.mMatrices);
    Entry* out = (Entry*)expanded.data();
    size_t n = 0;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        auto it = sShadowFragments.find(refs[i].mId);
        if (it == sShadowFragments.end())
        {
            ++sFragmentMissing;
            continue;
        }
        const U32* local = map + refs[i].mMapOffset;
        for (const Entry& e : it->second)
        {
            Entry& o = out[n++];
            o = e;
            o.mMatrix = e.mMatrix ? local[e.mMatrix - 1] : 0;
        }
    }
    if (n == 0)
    {
        return;
    }
    memcpy(expanded.data() + n * sizeof(Entry), matrices, 64 * (size_t)h.mMatrices);
    RKVkBridge::ShadowPacketsHeader plain = h;
    plain.mKind = 0;
    plain.mEntries = (U32)n;
    plain.mPaletteFloats = 0;
    on_shadow_packets(plain, expanded.data());
}

// <FS> 2026-12-02 (two device losses in a static shadow pull draw): for the device lost report (Context::addAddressDescriber, asked for every data fault address): the static shadow entries the worker keeps, the resident
// table's and the fragments', whose vertex buffer's range starts within a megabyte below the address (a 16 bit index reaches 1 MB past the positions base at 16 bytes a vertex), with the sizes of both buffers, the
// entry's index range and whether that range lies inside the index buffer. The plain records of a pass are not kept (a record lives in the frame's scratch), but their entries come from these fragments.
static std::string shadow_pull_explain_address(unsigned long long at)
{
    std::string text;
    int shown = 0;
    auto check = [&](const char* where, U32 fragment, size_t index, const RKVkBridge::ShadowPacketEntry& e)
    {
        if (shown >= 8)
        {
            return;
        }
        const auto vi = sGL.mBuffers.find(e.mVertexBuffer);
        const auto ii = sGL.mBuffers.find(e.mIndexBuffer);
        if (vi == sGL.mBuffers.end() || ii == sGL.mBuffers.end())
        {
            return;
        }
        const U64 base = (U64)vi->second.mVk.mAddress;
        if (!base || at < base || at - base > 0x101000ull)
        {
            return;
        }
        const U64 vb_bytes = (U64)vi->second.mVk.mSize, ib_bytes = (U64)ii->second.mVk.mSize;
        const U64 index_bytes = ((U64)e.mFirstIndex + e.mIndexCount) * 2;
        char buf[420];
        snprintf(buf, sizeof(buf), "%s shadow entry (fragment %u, entry %llu): vertex buffer %u (%llu bytes at 0x%llx, the address is vertex %llu of it), index buffer %u (%llu bytes), first %u count %u (the indices end at byte %llu: %s), epochs %llu / %llu; ",
                 where, fragment, (unsigned long long)index, e.mVertexBuffer, (unsigned long long)vb_bytes, (unsigned long long)base, (unsigned long long)((at - base) / 16), e.mIndexBuffer, (unsigned long long)ib_bytes,
                 e.mFirstIndex, e.mIndexCount, (unsigned long long)index_bytes, index_bytes <= ib_bytes ? "inside" : "BEYOND THE INDEX BUFFER", (unsigned long long)vi->second.mEpoch, (unsigned long long)ii->second.mEpoch);
        text += buf;
        ++shown;
    };
    for (const auto& kv : sRes.mFrags)
    {
        for (size_t i = 0; i < kv.second.mEntries.size(); ++i)
        {
            check("resident", kv.first, i, kv.second.mEntries[i]);
        }
    }
    for (const auto& kv : sShadowFragments)
    {
        for (size_t i = 0; i < kv.second.size(); ++i)
        {
            check("fragment", kv.first, i, kv.second[i]);
        }
    }
    if (shown == 0)
    {
        text += "no static shadow entry has a vertex buffer starting within 1 MB below it";
    }
    return text;
}

// <FS> Render packets: the worker side of RKVkBridge::shadowPackets. The program bound is the one of shadowPullV.glsl: it has no vertex input and finds the position of
// every vertex itself, from the buffer addresses in the table written here (one 32 byte entry per draw; the entry number is the draw's instance index).
void on_shadow_packets_impl(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob);
// S6 census (RK_VK_OPSTATS): what the worker spends in each packet kind (calls and time per command buffer submit, which is 2 a presented frame; logged every 600 submits)
void on_shadow_packets(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    static const bool census = getenv("RK_VK_OPSTATS") != nullptr;
    if (!census || h.mKind >= 40)
    {
        on_shadow_packets_impl(h, blob);
        return;
    }
    static U64 ns[40] = {}, calls[40] = {}, entries[40] = {}, first_frame = 0, nested = 0;
    if (nested)
    {
        on_shadow_packets_impl(h, blob);        // (a kind that dispatches another through here: counted by the outer one)
        return;
    }
    const U64 now = (U64)Context::instance().getFrameNumber();
    if (!first_frame)
    {
        first_frame = now;
    }
    nested = 1;
    const auto t0 = std::chrono::steady_clock::now();
    on_shadow_packets_impl(h, blob);
    ns[h.mKind] += (U64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    ++calls[h.mKind];
    entries[h.mKind] += h.mEntries;
    nested = 0;
    if (now >= first_frame + 600)
    {
        const double frames = (double)(now - first_frame);
        std::string text;
        for (U32 k = 0; k < 40; ++k)
        {
            if (calls[k])
            {
                char buf[160];
                snprintf(buf, sizeof(buf), " | kind %u: %.1f calls, %.1f entries, %.3f ms (%.2f us each)", k, (double)calls[k] / frames, (double)entries[k] / frames, (double)ns[k] / 1.0e6 / frames, (double)ns[k] / 1000.0 / (double)calls[k]);
                text += buf;
                ns[k] = calls[k] = entries[k] = 0;
            }
        }
        first_frame = now;
        LL_INFOS("VkOps") << "packet kinds, worker, per command buffer submit (2 a frame: multiply by 2 for per frame):" << text << LL_ENDL;
    }
}

// DIAGNOSTIC (never a setting): the switch file's norigshadow=1 leaves the rigged casters (kinds 2 and 4: attachments and avatar bodies) out of the four sun cascades, so one lap can
// read what they cost the GPU (a same-lap A/B with the key driver; the shadows of the avatars are missing while it is on). Read here once per half second: the ray scene's reader only runs with RT on.
static bool rigged_shadow_skipped()
{
    static std::chrono::steady_clock::time_point last;
    static bool skip = false;
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::milliseconds(500))
    {
        last = now;
        bool v = false;
        if (FILE* f = rk_debug_file().empty() ? nullptr : fopen(rk_debug_file().c_str(), "rb"))
        {
            char line[256];
            while (fgets(line, sizeof(line), f))
            {
                long long n = 0;
                if (sscanf(line, "norigshadow=%lld", &n) == 1)
                {
                    v = n != 0;
                }
            }
            fclose(f);
        }
        skip = v;
    }
    return skip;
}

void on_shadow_packets_impl(const RKVkBridge::ShadowPacketsHeader& h, const U8* blob)
{
    static const bool describer_added = []() { Context::instance().addAddressDescriber(shadow_pull_explain_address); return true; }();      // (once: the device lost report names the static shadow entries near a fault address)
    (void)describer_added;
    if ((h.mKind == 2 || h.mKind == 4) && h.mPass <= 3 && rigged_shadow_skipped())
    {
        return;
    }
    if ((h.mKind >= 20 && h.mKind <= 24) || h.mKind == 29 || h.mKind == 31)
    {
        geo_dispatch(h, blob);      // <FS> S3 G2: the scene geometry table
        return;
    }
    if (h.mKind == 37)
    {
        alpha_res_draw(h, blob);        // <FS> resident alpha casters of the pass (planes in the blob)
        return;
    }
    if (h.mKind == 38)
    {
        res_alpha_indices(h, blob);     // <FS> the indices of a resident fragment's alpha entries
        return;
    }
    if (h.mKind >= 11 && h.mKind <= 19)
    {
        on_shadow_fragments(h, blob);
        return;
    }
    if (h.mKind == 1)
    {
        on_shadow_alpha_packets(h, blob);
        return;
    }
    if (h.mKind == 2)
    {
        on_shadow_skin_packets(h, blob);
        return;
    }
    if (h.mKind == 10)
    {
        Rt::updateMaterials((const RKVkBridge::RtMaterialDef*)blob, h.mEntries);
        return;
    }
    if (h.mKind == 27)
    {
        on_palette_segment(h, blob);
        return;
    }
    if (h.mKind == 39)
    {
        on_palette_arena(h);
        return;
    }
    if (h.mKind == 40)
    {
        on_palette_ids(h, blob);
        return;
    }
    if (h.mKind == 33)
    {
        on_light_volumes(h, blob);
        return;
    }
    if (h.mKind == 41)
    {
        on_impostor_quads(h, blob);
        return;
    }
    if (h.mKind == 34)
    {
        on_hiz_boxes(h, blob);       // <FS> S7 H1
        return;
    }
    if (h.mKind == 35)
    {
        on_cull_rows(h, blob);       // <FS> S7 C1
        return;
    }
    if (h.mKind == 43)
    {
        on_view_request(h, blob);    // <FS> stage 10a: a view asks for its kept set
        return;
    }
    if (h.mKind == 36)
    {
        on_particle_sort(h, blob);   // <FS> GPU particles G1
        return;
    }
    if (h.mKind == 32)
    {
        on_geometry_packets(h, blob, h.mPass == 1);       // S5f F3: transient alpha draws (F4: mPass 1 = rigged: indexed draws, palettes of the shared list)
        return;
    }
    if (h.mKind == 4)
    {
        on_body_packets(h, blob);
        return;
    }
    if (h.mKind == 5)
    {
        on_rt_only_packets(h, blob);
        return;
    }
    if (h.mKind == 6 || h.mKind == 7)
    {
        on_rigged_note_packets(h, blob);
        return;
    }
    struct PacketGpu { U32 mPositions[2]; U32 mIndices[2]; U32 mFirst, mCount, mModel, mPad; };
    static_assert(sizeof(PacketGpu) == 32, "packet entry");
    static thread_local VertexInput vi_cache;
    static thread_local std::vector<U32> used_cache, packet_used;
    static thread_local std::vector<U32> counts;
    VertexInput& vi = vi_cache;
    vi.mBindings.clear();
    vi.mAttributes.clear();
    used_cache.clear();
    packet_used.clear();

    Renderer& r = Renderer::instance();
    Program* program = r.getProgram();
    if (h.mEntries == 0 || !program || !program->isValid() || program->packetUniforms().mTable == ~0u)
    {
        ++sStats.mNoProgram;
        return;
    }
    const RKVkBridge::ShadowPacketEntry* entries = (const RKVkBridge::ShadowPacketEntry*)blob;
    const F32* matrices = (const F32*)(blob + sizeof(RKVkBridge::ShadowPacketEntry) * h.mEntries);
    Renderer::ScratchAlloc table = r.allocVertexScratch(sizeof(PacketGpu) * (size_t)h.mEntries);
    Renderer::ScratchAlloc models = r.allocVertexScratch(64 * (size_t)std::max<U32>(h.mMatrices, 1));
    if (!table.mPtr || !models.mPtr || !table.mAddress || !models.mAddress)
    {
        return;
    }
    const U64 frame_now = Context::instance().getFrameNumber();
    counts.assign(h.mEntries, 0);
    PacketGpu* out = (PacketGpu*)table.mPtr;
    U32 last_vb = 0, last_ib = 0;
    for (U32 i = 0; i < h.mEntries; ++i)
    {
        const RKVkBridge::ShadowPacketEntry& e = entries[i];
        PacketGpu& g = out[i];
        memset(&g, 0, sizeof(g));
        Buf* vb = packet_buffer_used(e.mVertexBuffer, frame_now);
        Buf* ib = packet_buffer_used(e.mIndexBuffer, frame_now);
        last_vb = e.mVertexBuffer;
        last_ib = e.mIndexBuffer;
        if (!vb || !ib || !vb->mVk.valid() || !ib->mVk.valid() || !vb->mVk.mAddress || !ib->mVk.mAddress)
        {
            continue;       // not created (yet): the draw is skipped, as a draw from an empty buffer is
        }
        U32 vertex_limit = 0;
        if (!shadow_pull_range("plain", e.mVertexBuffer, e.mIndexBuffer, *vb, *ib, e.mFirstIndex, e.mIndexCount, vertex_limit))
        {
            continue;       // (the entry's indices do not lie in its index buffer: not drawn, and not named to the ray scene either)
        }
        if (Rt::active() && h.mFragment != 1)       // (S6.6c: mFragment 1: the draws of this record are only drawn, they are not casters of the ray scene)
        {
            Rt::AlphaInfo info;
            if (Rt::materialsOn())
            {
                info.mFlags = (e.mTexcoordOffset ? 8u : 0u) | (e.mColorOffset ? 16u : 0u);
                info.mTexcoordOffset = e.mTexcoordOffset;
                info.mColorOffset = e.mColorOffset;
                info.mNormalOffset = e.mNormalOffset;
                info.mMaterial = e.mMaterial;
            }
            note_rt_caster(h.mPass, e.mVertexBuffer, e.mIndexBuffer, *vb, *ib, e.mFirstIndex, e.mIndexCount, e.mMatrixId, 0, e.mMatrix ? matrices + 16 * (size_t)e.mMatrix : nullptr, Rt::materialsOn() ? &info : nullptr);
        }
        const U64 pa = (U64)vb->mVk.mAddress, ia = (U64)ib->mVk.mAddress;
        g.mPositions[0] = (U32)pa;
        g.mPositions[1] = (U32)(pa >> 32);
        g.mIndices[0] = (U32)ia;
        g.mIndices[1] = (U32)(ia >> 32);
        g.mFirst = e.mFirstIndex;
        g.mCount = e.mIndexCount;
        g.mModel = e.mMatrix;
        g.mPad = vertex_limit;          // the vertices the vertex buffer's range holds: shadow.vert clamps an index to it
        counts[i] = e.mIndexCount;
        if (packet_used.size() < 2 || packet_used[packet_used.size() - 2] != last_vb || packet_used.back() != last_ib)
        {
            packet_used.push_back(last_vb);
            packet_used.push_back(last_ib);
        }
    }
    memcpy(models.mPtr, matrices, 64 * (size_t)h.mMatrices);

    const U64 table_address = (U64)table.mAddress, models_address = (U64)models.mAddress;
    const S32 table_words[2] = { (S32)(U32)table_address, (S32)(U32)(table_address >> 32) };
    const S32 models_words[2] = { (S32)(U32)models_address, (S32)(U32)(models_address >> 32) };
    {
        const Program::PacketUniforms& pu = program->packetUniforms();       // (the indices are found once for the program: no lookup by name for each record)
        if (pu.mTable != ~0u)
        {
            program->setFloatsAt(pu.mTable, reinterpret_cast<const F32*>(table_words), 2, 1);
        }
        if (pu.mModels != ~0u)
        {
            program->setFloatsAt(pu.mModels, reinterpret_cast<const F32*>(models_words), 2, 1);
        }
    }
    program->setMatrices("rk_view_proj", h.mViewProj, 4, 4, 1);

    if (!prepare_draw(vi, used_cache))
    {
        return;
    }
    ensure_buffers_current(packet_used, 0);
    r.setVertexInput(vi);
    r.setTopology(topology(RKVkFormat::TOP_TRIANGLES));

    // one indirect command for the record when the device allows the first instance in indirect draws (the draw number is the first instance)
    Renderer::ScratchAlloc commands;
    const auto& caps = Context::instance().getCaps();
    if (caps.mMultiDrawIndirect && caps.mDrawIndirectFirstInstance)
    {
        commands = r.allocVertexScratch(sizeof(VkDrawIndirectCommand) * (size_t)h.mEntries);
        if (commands.mPtr)
        {
            VkDrawIndirectCommand* c = (VkDrawIndirectCommand*)commands.mPtr;
            for (U32 i = 0; i < h.mEntries; ++i)
            {
                c[i] = { counts[i], 1u, 0u, i };
            }
        }
    }
    if (r.drawPackets(counts.data(), h.mEntries, commands.mPtr ? commands.mBuffer : VK_NULL_HANDLE, commands.mOffset))
    {
        if (sStatsEnabled)
        {
            sStats.mDone += h.mEntries;
        }
    }
    else
    {
        ++sStats.mRendererRefused;
    }
    sDraws += h.mEntries;
    sDrawsTotal += h.mEntries;
}

unsigned int rtPinAcquire(unsigned int gl_name)
{
    if (!gl_name)
    {
        return 0;
    }
    auto it = sPinByName.find(gl_name);
    U32 index;
    if (it != sPinByName.end())
    {
        index = it->second;
    }
    else
    {
        if (!sPinFree.empty())
        {
            index = sPinFree.back();
            sPinFree.pop_back();
        }
        else
        {
            index = (U32)sPins.size();
            sPins.emplace_back();
        }
        sPins[index] = Pin();
        sPins[index].mName = gl_name;
        sPinByName[gl_name] = index;
    }
    ++sPins[index].mRefs;
    if (sPins[index].mRefs == 1)
    {
        pin_queue(index);
    }
    return index;
}

void rtPinRelease(unsigned int index)
{
    if (!index || index >= sPins.size() || !sPins[index].mName || !sPins[index].mRefs)
    {
        return;
    }
    Pin& p = sPins[index];
    if (--p.mRefs)
    {
        return;
    }
    if (p.mSlot)
    {
        p.mSlot = 0;
        Rt::setPinSlot(index, 0);
    }
    sPinByName.erase(p.mName);
    if (Tex* t = packet_texture(p.mName))
    {
        if (t->mPinIndex == index)
        {
            t->mPinIndex = 0;
        }
    }
    p.mName = 0;
    sPinFree.push_back(index);
}

void rtPinUpdate()
{
    handles_refresh();
    // 1. pins whose texture changed or that are new
    for (size_t i = 0; i < sPinDirty.size(); ++i)
    {
        pin_resolve(sPinDirty[i]);
    }
    sPinDirty.clear();
    // 2. pins still waiting for an image: a slice in turns, each one only when it is due
    const U64 frame = Context::instance().getFrameNumber();
    if (!sPinWaiting.empty())
    {
        const size_t n = std::min<size_t>(sPinWaiting.size(), 256);
        std::vector<U32> batch(sPinWaiting.begin(), sPinWaiting.begin() + n);
        sPinWaiting.erase(sPinWaiting.begin(), sPinWaiting.begin() + n);
        for (U32 index : batch)
        {
            if (index < sPins.size())
            {
                sPins[index].mWaiting = false;
                if (sPins[index].mName && !sPins[index].mSlot && sPins[index].mRefs)
                {
                    if (frame < sPins[index].mNextTry)
                    {
                        sPins[index].mWaiting = true;       // not due yet: back of the line, nothing looked at
                        sPinWaiting.push_back(index);
                    }
                    else
                    {
                        pin_resolve(index);         // (puts itself back into the waiting list when there is still nothing)
                    }
                }
            }
        }
    }
    // 3. the safety net: every pin is looked at again about every 32 frames (a slice a FRAME: this runs once a prepare, 2 to 3 times a frame, and a slice a prepare made it every 12 frames at 45 us a prepare; the sweep found
    // no change that an event had missed in 40 laps)
    static U64 slice_frame = ~0ull;
    const size_t total = sPins.size();
    if (total > 1 && slice_frame != frame)
    {
        slice_frame = frame;
        const size_t n = total / 32 + 1;
        for (size_t k = 0; k < n; ++k)
        {
            if (++sPinCheckCursor >= total)
            {
                sPinCheckCursor = 1;
            }
            if (sPins[sPinCheckCursor].mName && sPins[sPinCheckCursor].mSlot)
            {
                // <FS> RK_VK_PIN_SWEEP_LOG (default on): a slot that differs from the pin's here is a change of the texture that no pin_touch told (the event path missed it), found up to 32 frames late
                const U32 before_slot = sPins[sPinCheckCursor].mSlot;
                const U32 pin_name = sPins[sPinCheckCursor].mName;
                pin_resolve((U32)sPinCheckCursor);
                if (sPins[sPinCheckCursor].mSlot != before_slot)
                {
                    static U64 swept = 0;
                    static const bool log_on = getenv("RK_VK_PIN_SWEEP_LOG") == nullptr || atoi(getenv("RK_VK_PIN_SWEEP_LOG")) != 0;
                    ++swept;
                    if (log_on && (swept <= 30 || swept % 200 == 0))
                    {
                        RK_DIAG("VkPins") << "the pin sweep found a texture change that no event reported: texture " << pin_name << " pin " << sPinCheckCursor << ", slot " << before_slot << " -> " << sPins[sPinCheckCursor].mSlot
                                           << ", refs " << sPins[sPinCheckCursor].mRefs << " (geometry " << sPins[sPinCheckCursor].mGeoRefs << "); " << swept << " so far, " << (total - 1) << " pins" << LL_ENDL;
                    }
                }
            }
        }
    }
}

void rtPinCounts(unsigned long long& pins, unsigned long long& resolves, unsigned long long& events)
{
    pins = sPinByName.size();
    resolves = sPinResolves;
    events = sPinEvents;
    sPinResolves = sPinEvents = 0;
}

// asks the memory system for what packet_texture_slot will read (see Rt::TexturePrefetchFn)
static void packet_texture_prefetch(U32 name, U32 stage)
{
    Tex* t = packet_texture(name);
    if (!t)
    {
        return;
    }
    if (stage == 0)
    {
        const char* p = (const char*)t;
        _mm_prefetch(p, _MM_HINT_T0);
        _mm_prefetch(p + 64, _MM_HINT_T0);
        _mm_prefetch(p + 128, _MM_HINT_T0);
        _mm_prefetch((const char*)&t->mVkSampler, _MM_HINT_T0);
        _mm_prefetch((const char*)&t->mHandle, _MM_HINT_T0);
        _mm_prefetch((const char*)&t->mHandleViewId, _MM_HINT_T0);
    }
    else
    {
        _mm_prefetch((const char*)&t->mImage, _MM_HINT_T0);
    }
}

// <FS> Ray query shadows: the viewer asks for the frame's scene before the lighting that samples the sun shadow (RKVkBridge::rtScene)
void on_rt_scene(const RKVkBridge::RtSceneArgs& args)
{
    if (!Rt::active())
    {
        return;
    }
    if (args.mPhase == 3)       // <FS> the ray traced shadows were switched off: no scene call is coming
    {
        Rt::releaseScene();
        return;
    }
    // E2 (RK_VK_RT_EARLY=3): the value of the timeline semaphore at which the compute queue has built this frame's scene (0: nothing pending)
    static U64 sAsyncScene = 0;
    if (args.mPhase == 2)
    {
        if (sAsyncScene)
        {
            // the join: the graphics part so far is submitted and the next part (the lighting) waits for the compute queue
            U64 unused = 0;
            Renderer::instance().splitFrame(false, unused);
            Context::instance().setNextSubmitWait(sAsyncScene);
            sAsyncScene = 0;
            return;
        }
        Rt::sceneReadyBarrier();        // RK_VK_RT_EARLY: the scene was built before the G-buffer; the lighting waits for it here
        return;
    }
    flush_buffer_updates();         // the structures are built over the vertex data: writes that are still pending are recorded first
    res_ray_membership(Context::instance().getFrameNumber());
    Rt::setDistanceScale(args.mDistanceScale);
    Rt::setSnapshotScene(args.mSnapshot != 0);
    Context& ctx = Context::instance();
    if (args.mPhase == 1 && args.mAsync && ctx.asyncOn())
    {
        // E2: what the frame recorded so far (the buffer writes the builds read included) is submitted now; the compute queue waits for it, builds, and signals; the lighting waits for that
        U64 uploaded = 0;
        if (Renderer::instance().splitFrame(true, uploaded))
        {
            VkCommandBuffer compute = ctx.beginCompute();
            Renderer::instance().setComputeRedirect(compute);
            ctx.suppressStamps(true);
            Rt::buildScene(args.mView, [](U32 name) { return packet_texture_slot(Renderer::instance(), name); }, packet_texture_prefetch, false);
            ctx.suppressStamps(false);
            Renderer::instance().setComputeRedirect(VK_NULL_HANDLE);
            U64 built = 0;
            if (ctx.submitCompute(compute, uploaded, built))
            {
                sAsyncScene = built;
            }
            return;
        }
    }
    Rt::buildScene(args.mView, [](U32 name) { return packet_texture_slot(Renderer::instance(), name); }, packet_texture_prefetch, args.mPhase != 1);
}

//-----------------------------------------------------------------------------------------------------
// hooks: state and clears
//-----------------------------------------------------------------------------------------------------

// F1.4: clears the current target (the colour and depth write masks and the scissor of the state block apply, like a GL clear)
void clear_target(bool color, bool depth, const float* rgba)
{
    HookTimer hook_timer;
    if (!RKVkBridge::inFrame() || !sync_target())
    {
        return;
    }
    U32 bits = 0;
    const RKVkState::Block* blk = state_block();
    const bool color_mask = !blk || blk->mBlend.mWriteMask != 0;
    const bool depth_mask = !blk || blk->mDepthMask;
    if (color && color_mask) bits |= CLEAR_COLOR;
    if (depth && depth_mask) bits |= CLEAR_DEPTH;
    if (bits)
    {
        Renderer::instance().clear(bits, rgba, 1.f, 0);
    }
}

//-----------------------------------------------------------------------------------------------------
// debug dump of the render targets of a frame (trigger: create the file D:\claude\vk-dump.trigger)
//-----------------------------------------------------------------------------------------------------

namespace
{

} // anonymous namespace

// what the translator currently holds in Vulkan, for the benchmark log
std::string resource_summary()
{
    std::lock_guard<RKVkBridge::Mutex> lock(gMutex);
    U64 tex_bytes = 0, rt_bytes = 0, buf_bytes = 0, unused_mip_bytes = 0, bc_bytes = 0;
    U32 tex_count = 0, rt_count = 0, views = 0, buf_count = 0, bc_count = 0;      // <FS> bc_*: the block-compressed textures (BC7 at decode) within the mirrored ones
    for (auto& kv : sGL.mTextures)
    {
        const Tex& t = kv.second;
        views += (U32)t.mViews.size();
        if (!t.mImage.valid()) continue;
        const FormatInfo fi = formatInfo(t.mImage.mFormat);
        U64 bytes = 0;
        for (U32 m = 0; m < t.mImage.mMipLevels; ++m)
        {
            const U64 w = std::max<U32>(1, t.mImage.mExtent.width >> m), h = std::max<U32>(1, t.mImage.mExtent.height >> m);
            bytes += ((w + fi.mBlockWidth - 1) / fi.mBlockWidth) * ((h + fi.mBlockHeight - 1) / fi.mBlockHeight) * fi.mBytesPerBlock * std::max<U32>(1, t.mImage.mLayers) * std::max<U32>(1, t.mImage.mExtent.depth);
        }
        const bool target = (t.mImage.mAspect != VK_IMAGE_ASPECT_COLOR_BIT) || !t.mViews.empty() || gFrameState.mTargets.count(kv.first);
        if (target) { rt_bytes += bytes; ++rt_count; } else { tex_bytes += bytes; ++tex_count; if (fi.mCompressed) { bc_bytes += bytes; ++bc_count; } }
        // the mip levels above the ones that ever received data (a texture the viewer uses without mips still owns the whole chain)
        for (U32 m = std::max<U32>(1, t.mValidLevels); m < t.mImage.mMipLevels; ++m)
        {
            const U64 w = std::max<U32>(1, t.mImage.mExtent.width >> m), h = std::max<U32>(1, t.mImage.mExtent.height >> m);
            unused_mip_bytes += ((w + fi.mBlockWidth - 1) / fi.mBlockWidth) * ((h + fi.mBlockHeight - 1) / fi.mBlockHeight) * fi.mBytesPerBlock * std::max<U32>(1, t.mImage.mLayers) * std::max<U32>(1, t.mImage.mExtent.depth);
        }
    }
    for (auto& kv : sGL.mBuffers)
    {
        if (kv.second.mVk.valid()) { buf_bytes += kv.second.mVk.mSize; ++buf_count; }
    }
    return "mirrored textures " + std::to_string(tex_count) + " (" + std::to_string(tex_bytes / (1024 * 1024)) + " MB, of which block compressed " + std::to_string(bc_count) + " (" + std::to_string(bc_bytes / (1024 * 1024)) + " MB)), render targets " + std::to_string(rt_count) + " ("
        + std::to_string(rt_bytes / (1024 * 1024)) + " MB, " + std::to_string(views) + " extra views), buffers " + std::to_string(buf_count) + " (" + std::to_string(buf_bytes / (1024 * 1024))
        + " MB), mip levels that hold no data " + std::to_string(unused_mip_bytes / (1024 * 1024)) + " MB, GL texture objects " + std::to_string(sGL.mTextures.size()) + ", pending destroys " + std::to_string(Context::instance().pendingDestroys());
}

// milliseconds of hook CPU time since the last call
double take_hook_ms()
{
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double ms = (double)gHookTicks * 1000.0 / (double)freq.QuadPart;
    gHookTicks = 0;
    return ms;
}

// called by the mirror once per frame after it presents: arms the dump if the trigger file exists
namespace { void drain_query_results(); }

// <FS> the mirror is about to close the frame: the writes to device-local buffers that no draw has read yet are recorded now (they stage in the frame's own memory,
// which a later frame reuses)
void before_end_frame()
{
    std::lock_guard<RKVkBridge::Mutex> lock(gMutex);
    flush_buffer_updates(true);
    probe_run();
}

void after_frame()
{
    {
        // <FS> RK_VK_PIN_WORKER=<logical cpu>: a test of what a core of its own does for the render worker (doc/vulkan/PLAN-texture-handles.md section 17.22)
        static bool pinned = false;
        if (!pinned)
        {
            pinned = true;
            char pin[16] = {};
            if (GetEnvironmentVariableA("RK_VK_PIN_WORKER", pin, sizeof(pin)) > 0)
            {
                const int cpu = atoi(pin);
                const DWORD_PTR previous = SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << cpu);
                LL_INFOS("CpuProbe") << "render worker thread pinned to logical cpu " << cpu << (previous ? " (done)" : " (FAILED)") << LL_ENDL;
            }
        }
    }
    gRkWorkerCpu.store((int)GetCurrentProcessorNumber(), std::memory_order_relaxed);        // <FS> RK_VK_CPUPROBE core census (pipeline.cpp)
    gRkWorkerTid.store((unsigned)GetCurrentThreadId(), std::memory_order_relaxed);
    RKVk::Context::instance().arenaPrepareTick();        // <FS> RK_VK_HOST_BLOCK_GATE: finished fills make their blocks ready, a spare host block is made ahead of need
    std::lock_guard<RKVkBridge::Mutex> lock(gMutex);
    if (sUiDiff)
    {
        uidiff_frame_end();
    }
    if (RKVkAsync::gEnabled)
    {
        drain_query_results();
    }
    hiz_poll();     // <FS> S7 H1: publish the Hi-Z results of the frames the GPU has finished
    handles_refresh();      // the handles of the textures that changed in this frame show their new image from the next frame on
    {
        // <FS> the video memory and what the textures take of it, every 1800 frames (about 30 seconds): after a teleport this shows where the memory went and whether a texture was refused
        {
            // <FS> every 300 frames (about 5 s), when something changed: what the texture copies from targets and the re-specified images did in that time (cumulative totals, the difference between two lines is the interval)
            static U32 copy_frames = 0;
            static U64 last[14] = {};
            if (++copy_frames >= 300)
            {
                copy_frames = 0;
                const U64 now_v[14] = { (U64)sCopies, sCopyDropFrame, sCopyDropTex, sCopyDropSrc, sRespecs, sGrows, sLevelDrops, sLevelDropsRefused, sSampleNoName, sSampleNoImage, sSampleBlank, sPinNoSlot,
                                        Renderer::instance().handleSets(), sCommits };
                static const char* const names[14] = { "texture copies from targets done", "dropped: not in a frame", "no texture image", "no source image", "images re-specified", "mip chains grown", "levels dropped",
                                                       "drops refused", "draw samples of a deleted name", "of a texture without an image", "of an image with no level yet", "pin resolves that ended without a handle",
                                                       "descriptors written for handles (a new image or sampler)", "images committed under the same id (a new resolution)" };
                if (memcmp(now_v, last, sizeof(now_v)) != 0)
                {
                    std::ostringstream os;
                    for (int k = 0; k < 14; ++k)
                    {
                        os << (k ? (k == 1 || k == 5 || k == 8 || k == 11 ? "; " : ", ") : "") << names[k] << " " << now_v[k] << " (+" << now_v[k] - last[k] << ")";
                    }
                    RK_DIAG("VkTexCopy") << os.str() << LL_ENDL;
                    RK_DIAG("VkTexCopy") << "level drops refused by reason: no image " << sDropWhy[1] << ", not 2D " << sDropWhy[2] << ", depth " << sDropWhy[3] << ", levels incomplete " << sDropWhy[4]
                                          << ", fewer levels than the drop " << sDropWhy[5] << ", no new image " << sDropWhy[6] << ", copy failed " << sDropWhy[7] << LL_ENDL;
                    memcpy(last, now_v, sizeof(last));
                }
            }
        }
        static U32 frames = 0;
        if (++frames >= 1800)
        {
            frames = 0;
            const Renderer::TexStats ts = Renderer::instance().takeTexStats();
            // <FS> 2026-12-01 (the all-day soak: VRAM crept up in a steady scene and nothing in the log said which kind of memory): this line also prints with RK_VK_BUDGET_LOG (the soak switch), without the
            // rest of RK_VK_DIAG. Textures, render targets and buffers of the translation layer, what the allocator holds (allocations against blocks: blocks growing while the allocations stay flat is fragmentation),
            // what the driver counts, and the running totals of image commits (a new resolution) and level drops.
            static const bool mem_log = std::getenv("RK_VK_BUDGET_LOG") != nullptr;
            if (mem_log || rk_diag_on())
            {
                LL_INFOS("VkTex") << "textures: " << resource_summary() << " | " << Context::instance().memoryBudgetText() << "| images committed " << sCommits << ", levels dropped " << sLevelDrops << " (running totals) | bindless slots in use at most " << ts.mBindlessPeak << " of "
                    << Renderer::instance().bindlessCapacity() << ", " << ts.mBindlessWrites / 1800.0 << " descriptors written per frame, refused " << ts.mBindlessRefused << " | texture images that could not be allocated " << ts.mAllocFailed << " ("
                    << ts.mAllocFailedBytes / (1024 * 1024) << " MB, last " << ts.mAllocFailedLast[0] << "x" << ts.mAllocFailedLast[1] << ")" << LL_ENDL;
            }
            const Renderer::OccStats os = Renderer::instance().takeOccStats();
            RK_DIAG("VkTex") << "occlusion queries in this period: " << os.mPassed << " with samples, " << os.mNone << " with none (the box was hidden), " << os.mNeverDrawn
                << " whose box draw never reached the GPU (counted as hidden)" << LL_ENDL;
        }
    }
    {
        // RK_VK_PHASES=1: where the main thread's time goes inside the translation layer, averaged over 600 frames
        static const bool phases = getenv("RK_VK_PHASES") != nullptr;
        if (phases)
        {
            static U32 frames = 0;
            static U64 draws_at_start = 0;
            static LARGE_INTEGER t_start = {};
            if (!RKVkBridge::gPhaseTiming)
            {
                RKVkBridge::gPhaseTiming = true;
                QueryPerformanceCounter(&t_start);
            }
            if (++frames >= 600)
            {
                LARGE_INTEGER freq, now;
                QueryPerformanceFrequency(&freq);
                QueryPerformanceCounter(&now);
                const double wall_ms = (double)(now.QuadPart - t_start.QuadPart) * 1000.0 / (double)freq.QuadPart;
                std::string text;
                for (int p = 0; p < RKVkBridge::PH_COUNT; ++p)
                {
                    char buf[64];
                    snprintf(buf, sizeof(buf), "%s %.2f | ", RKVkBridge::phaseName(p), (double)RKVkBridge::gPhaseTicks[p] * 1000.0 / (double)freq.QuadPart / frames);
                    text += buf;
                    RKVkBridge::gPhaseTicks[p] = 0;
                }
                LL_INFOS("VkPhases") << frames << " frames, " << wall_ms / frames << " ms/frame wall, " << (sDrawsTotal - draws_at_start) / frames
                                     << " draws/frame; CPU ms/frame by phase: " << text << LL_ENDL;
                {
                    {
                        const Renderer::DrawDiag dd = Renderer::instance().takeDrawDiag();
                        LL_INFOS("VkPhases") << "indexed draws per frame: " << (double)dd.mDraws / frames << ", of which changed nothing but the draw command: " << (double)dd.mUnchanged / frames
                                             << ", of which also continued the previous index range (mergeable): " << (double)dd.mMergeable / frames
                                             << "; draws left out for a range outside their buffers (since the start): " << sOutOfRangeDraws << LL_ENDL;
                    }
                    {
                        std::vector<std::pair<U32, std::string>> by_count;
                        for (const auto& kv : sPhaseProgramDraws) by_count.push_back({ kv.second, kv.first });
                        std::sort(by_count.rbegin(), by_count.rend());
                        std::string text;
                        for (size_t k = 0; k < by_count.size() && k < 16; ++k)
                        {
                            char buf[200];
                            snprintf(buf, sizeof(buf), "%s %.1f | ", by_count[k].second.c_str(), (double)by_count[k].first / frames);
                            text += buf;
                        }
                        LL_INFOS("VkPhases") << "draws per frame by program (top 16): " << text << LL_ENDL;
                        {
                            // the thread's time per frame by program (everything from the previous draw to this one), with the average cost of one draw
                            LARGE_INTEGER freq;
                            QueryPerformanceFrequency(&freq);
                            std::vector<std::pair<long long, std::string>> by_time;
                            long long total_ticks = 0;
                            for (const auto& kv : sPhaseProgramTicks) { by_time.push_back({ kv.second, kv.first }); total_ticks += kv.second; }
                            std::sort(by_time.rbegin(), by_time.rend());
                            std::string time_text;
                            for (size_t k = 0; k < by_time.size() && k < 14; ++k)
                            {
                                const auto draws_it = sPhaseProgramDraws.find(by_time[k].second);
                                const double draws = draws_it != sPhaseProgramDraws.end() ? (double)draws_it->second : 1.0;
                                char buf[220];
                                snprintf(buf, sizeof(buf), "%s %.2f ms (%.2f us/draw) | ", by_time[k].second.c_str(), (double)by_time[k].first * 1000.0 / (double)freq.QuadPart / frames,
                                         (double)by_time[k].first * 1e6 / (double)freq.QuadPart / draws);
                                time_text += buf;
                            }
                            LL_INFOS("VkPhases") << "time per frame between draws, by program (all draws " << (double)total_ticks * 1000.0 / (double)freq.QuadPart / frames << " ms): " << time_text << LL_ENDL;
                            sPhaseProgramTicks.clear();
                        }
                        {
                            LARGE_INTEGER freq;
                            QueryPerformanceFrequency(&freq);
                            std::vector<std::pair<long long, std::string>> by_time;
                            for (const auto& kv : sPhaseTargetTicks) by_time.push_back({ kv.second, kv.first });
                            std::sort(by_time.rbegin(), by_time.rend());
                            std::string text;
                            for (size_t k = 0; k < by_time.size() && k < 14; ++k)
                            {
                                const auto it = sPhaseTargetDraws.find(by_time[k].second);
                                const double draws = it != sPhaseTargetDraws.end() ? (double)it->second : 1.0;
                                char buf[200];
                                snprintf(buf, sizeof(buf), "[%s] %.2f ms, %.0f draws (%.2f us/draw) | ", by_time[k].second.c_str(), (double)by_time[k].first * 1000.0 / (double)freq.QuadPart / frames,
                                         draws / frames, (double)by_time[k].first * 1e6 / (double)freq.QuadPart / draws);
                                text += buf;
                            }
                            LL_INFOS("VkPhases") << "time per frame between draws, by render target: " << text << LL_ENDL;
                            sPhaseTargetTicks.clear();
                            sPhaseTargetDraws.clear();
                        }
                        sPhaseProgramDraws.clear();
                    }
                    {
                        unsigned long long v[2];
                        RKVkAsync::queryResultStats(v);
                        LL_INFOS("VkPhases") << "occlusion results handed to the viewer per frame: occluded (0) " << (double)v[0] / frames << ", visible " << (double)v[1] / frames << LL_ENDL;
                    }
                    {
                        U64 dev_bytes = 0, host_bytes = 0, shadow_bytes = 0;
                        U32 dev_count = 0, host_count = 0;
                        for (const auto& kv : sGL.mBuffers)
                        {
                            if (!kv.second.mVk.valid()) continue;
                            if (kv.second.mDevicePath) { dev_bytes += kv.second.mVk.mSize; ++dev_count; }
                            else { host_bytes += kv.second.mVk.mSize; ++host_count; }
                            shadow_bytes += kv.second.mShadow.size();
                        }
                        LL_INFOS("VkPhases") << "GL buffers: " << dev_count << " in video memory (copies, " << (dev_bytes >> 20) << " MB), " << host_count << " host-visible ("
                                             << (host_bytes >> 20) << " MB), system-memory shadow copies " << (shadow_bytes >> 20) << " MB" << LL_ENDL;
                        {
                            const ArenaStats as = Context::instance().arenaStats();
                            LL_INFOS("VkPhases") << "buffer arena (" << (arena_enabled() ? "on" : "off, RK_VK_ARENA=0") << "): " << as.mBlocks << " blocks, " << (as.mBlockBytes >> 20) << " MB reserved, "
                                                 << as.mAllocs << " ranges, " << (as.mUsedBytes >> 20) << " MB in use, largest free range " << (as.mLargestFree >> 20) << " MB; host-written (small buffers): "
                                                 << as.mHostBlocks << " blocks, " << (as.mHostBlockBytes >> 20) << " MB reserved, " << as.mHostAllocs << " ranges, " << (as.mHostUsedBytes >> 20)
                                                 << " MB in use; blocks created " << as.mBlocksCreated << ", released " << as.mBlocksReleased << LL_ENDL;
                            {
                                // <FS> the acceleration structure arena (the difference between two lines is the interval)
                                static ArenaStats prev;
                                const double dt = std::max(1.0, (double)frames);
                                const U64 made = as.mAccelCreateMicros - prev.mAccelCreateMicros;
                                const U64 dedicated_released = as.mAccelDedicatedReleased - prev.mAccelDedicatedReleased;
                                LL_INFOS("VkAsArena") << "acceleration structure arena: " << as.mAccelBlocks << " blocks alive (" << (as.mAccelBlockBytes >> 20) << " MB, " << (as.mAccelUsedBytes >> 20)
                                                      << " MB in use, largest free range " << (as.mAccelLargestFree >> 20) << " MB), of them " << as.mAccelDedicatedAlive << " dedicated (" << (as.mAccelDedicatedBytes >> 20)
                                                      << " MB); in this interval: " << as.mAccelAllocs - prev.mAccelAllocs << " ranges asked for (" << ((as.mAccelAllocBytes - prev.mAccelAllocBytes) >> 20)
                                                      << " MB; <1 MB " << as.mAccelBucket[0] - prev.mAccelBucket[0] << ", <8 " << as.mAccelBucket[1] - prev.mAccelBucket[1] << ", <32 " << as.mAccelBucket[2] - prev.mAccelBucket[2]
                                                      << ", <64 " << as.mAccelBucket[3] - prev.mAccelBucket[3] << ", <128 " << as.mAccelBucket[4] - prev.mAccelBucket[4] << ", more " << as.mAccelBucket[5] - prev.mAccelBucket[5]
                                                      << "), blocks made " << as.mAccelBlocksCreated - prev.mAccelBlocksCreated << " (dedicated " << as.mAccelDedicatedCreated - prev.mAccelDedicatedCreated << ", "
                                                      << ((as.mAccelCreatedBytes - prev.mAccelCreatedBytes) >> 20) << " MB, " << made / 1000.0 << " ms in vmaCreateBuffer = " << made / 1000.0 / dt << " ms/frame), blocks given back "
                                                      << as.mAccelBlocksReleased - prev.mAccelBlocksReleased << " (dedicated " << dedicated_released << ", lived "
                                                      << (dedicated_released ? (double)(as.mAccelDedicatedLifeFrames - prev.mAccelDedicatedLifeFrames) / (double)dedicated_released : 0.0) << " frames on average) | pool of empty dedicated blocks: reused " << as.mAccelPoolHits - prev.mAccelPoolHits << ", not found " << as.mAccelPoolMisses - prev.mAccelPoolMisses
                                                      << ", given back after a wait " << as.mAccelPoolTrimmed - prev.mAccelPoolTrimmed << ", holding now " << as.mAccelPooled << " blocks (" << (as.mAccelPooledBytes >> 20) << " MB)" << LL_ENDL;
                                LL_INFOS("VkAsArena") << Context::instance().arenaAccelCensus() << LL_ENDL;
                                prev = as;
                            }
                        }
                        if (probe_on())
                        {
                            LL_INFOS("VkPhases") << probe_report(std::max(1.0, (double)frames)) << LL_ENDL;
                            sProbeStats = ProbeStats();
                        }
                        if (Rt::active())
                        {
                            LL_INFOS("VkPhases") << Rt::report(std::max(1.0, (double)frames)) << LL_ENDL;
                            Rt::resetStats();
                        }
                        const BufTraffic& t = sBufTraffic;
                        LL_INFOS("VkPhases") << "buffer traffic per frame: glBufferData device same size " << (double)t.mSpecDevSame / frames << ", device new allocation "
                                             << (double)t.mSpecDevNew / frames << " (" << (double)t.mSpecDevNewBytes / frames / 1024 << " KB), host-visible " << (double)t.mSpecHost / frames
                                             << " (" << (double)t.mSpecHostBytes / frames / 1024 << " KB); sub-writes device " << (double)t.mSubDev / frames << " ("
                                             << (double)t.mSubDevBytes / frames / 1024 << " KB), host-visible " << (double)t.mSubHost / frames << " (" << (double)t.mSubHostBytes / frames / 1024 << " KB)" << LL_ENDL;
                        LL_INFOS("VkPhases") << Renderer::instance().takeFlushReport(frames) << LL_ENDL;
                        LL_INFOS("VkPhases") << "buffer flushes per frame: by a draw " << (double)t.mFlushDraw / frames << ", at frame end " << (double)t.mFlushFrameEnd / frames
                                             << "; buffers with pending writes per flush " << ((t.mFlushDraw + t.mFlushFrameEnd) ? (double)t.mFlushBuffers / (t.mFlushDraw + t.mFlushFrameEnd) : 0.0) << LL_ENDL;
                        {
                            std::vector<std::pair<U32, WriterStat>> top(sWriters.begin(), sWriters.end());
                            const size_t n = std::min<size_t>(top.size(), 6);
                            std::partial_sort(top.begin(), top.begin() + n, top.end(), [](const auto& a, const auto& b) { return a.second.mBytes > b.second.mBytes; });
                            std::string text;
                            for (size_t i = 0; i < n; ++i)
                            {
                                const auto bit = sGL.mBuffers.find(top[i].first);
                                char line[200];
                                snprintf(line, sizeof(line), "%s#%u %s %llu KB x%u (%llu KB/write)", i ? "; " : "", (unsigned)top[i].first,
                                         bit != sGL.mBuffers.end() ? (bit->second.mDevicePath ? "device" : "host") : "gone",
                                         (unsigned long long)(top[i].second.mBytes >> 10), (unsigned)top[i].second.mWrites,
                                         (unsigned long long)(top[i].second.mBytes / top[i].second.mWrites >> 10));
                                text += line;
                                if (bit != sGL.mBuffers.end()) text += " size " + std::to_string(bit->second.mSize >> 10) + " KB";
                            }
                            LL_INFOS("VkPhases") << "buffers written most in the interval (" << sWriters.size() << " distinct): " << text << LL_ENDL;
                            // who writes continuously: buffers written in at least half of the frames that wrote anything (the candidates for a per-frame stream path, as opposed to geometry that stays)
                            U32 most_frames = 0;
                            for (const auto& kv : sWriters) most_frames = std::max(most_frames, kv.second.mFrames);
                            U32 cont_dev = 0, cont_host = 0, once_dev = 0, once_host = 0;
                            U64 cont_dev_b = 0, cont_host_b = 0, once_dev_b = 0, once_host_b = 0;
                            U32 cont_host_sizes[4] = {};
                            for (const auto& kv : sWriters)
                            {
                                const auto bit = sGL.mBuffers.find(kv.first);
                                if (bit == sGL.mBuffers.end()) continue;
                                const bool dev = bit->second.mDevicePath, cont = kv.second.mFrames * 2 >= most_frames;
                                U32& n = dev ? (cont ? cont_dev : once_dev) : (cont ? cont_host : once_host);
                                U64& by = dev ? (cont ? cont_dev_b : once_dev_b) : (cont ? cont_host_b : once_host_b);
                                ++n;
                                by += kv.second.mBytes;
                                if (!dev && cont)
                                {
                                    const U64 sz = bit->second.mSize;
                                    ++cont_host_sizes[sz < 4096 ? 0 : sz < 16384 ? 1 : sz < 65536 ? 2 : 3];
                                }
                            }
                            LL_INFOS("VkPhases") << "continuous writers (written in at least half of " << most_frames << " frames): device " << cont_dev << " buffers " << (cont_dev_b >> 10) << " KB, host-visible "
                                                 << cont_host << " buffers " << (cont_host_b >> 10) << " KB (by size <4K " << cont_host_sizes[0] << ", <16K " << cont_host_sizes[1] << ", <64K " << cont_host_sizes[2]
                                                 << ", larger " << cont_host_sizes[3] << "); occasional writers: device " << once_dev << " buffers " << (once_dev_b >> 10) << " KB, host-visible " << once_host
                                                 << " buffers " << (once_host_b >> 10) << " KB" << LL_ENDL;
                            sWriters.clear();
                        }
                        sBufTraffic = BufTraffic();
                    }
                    if (RKVkAsync::gEnabled)
                    {
                        LL_INFOS("VkPhases") << "frame pacing: " << RKVkAsync::pacingReport() << LL_ENDL;
                        LL_INFOS("VkPhases") << "worker operations: " << RKVkAsync::opStatsReport((size_t)frames) << LL_ENDL;
                    }
                    if (RKVkAsync::gEnabled)
                    {
                        unsigned long long q[7];
                        RKVkAsync::queryStats(q);
                        LL_INFOS("VkPhases") << "occlusion queries per frame: marked pending " << (double)q[0] / frames << ", published " << (double)q[1] / frames << ", set idle " << (double)q[2] / frames
                                             << "; polls answered ready " << (double)q[3] / frames << ", pending " << (double)q[4] / frames << ", idle " << (double)q[5] / frames
                                             << ", result reads sent to the worker " << (double)q[6] / frames << LL_ENDL;
                    }
                    const Renderer::UploadStats up = Renderer::instance().takeUploadStats();
                    LL_INFOS("VkPhases") << "texture upload costs per frame: " << RKVkAsync::texUploadReport((size_t)frames) << LL_ENDL;
                    LL_INFOS("VkPhases") << "texture uploads per frame: " << (double)up.mCount / frames << " uploads, " << (double)up.mBytes / frames / 1024.0 << " KB, "
                                         << (double)up.mPassSplits / frames << " ended a render pass in progress" << LL_ENDL;
                    {
                        static U64 last_barriers = 0, last_built = 0, last_micros = 0;
                        const U64 barriers = gSyncStats.mImageBarriers.load(std::memory_order_relaxed);
                        const U64 built = gSyncStats.mPipelinesBuilt.load(std::memory_order_relaxed);
                        const U64 micros = gSyncStats.mPipelineBuildMicros.load(std::memory_order_relaxed);
                        const U64 slowest = gSyncStats.mPipelineBuildMaxMicros.exchange(0, std::memory_order_relaxed);
                        LL_INFOS("VkPhases") << "barrier causes: " << Renderer::instance().takeBarrierReport((size_t)frames) << LL_ENDL;
                        LL_INFOS("VkPhases") << "image barriers per frame: " << (double)(barriers - last_barriers) / frames << "; graphics pipelines built in this period: "
                                             << (built - last_built) << " (" << (double)(micros - last_micros) / 1000.0 << " ms in the driver in total, slowest "
                                             << (double)slowest / 1000.0 << " ms)" << LL_ENDL;
                        {
                            static U64 l_miss = 0, l_skip = 0, l_bg = 0, l_bgus = 0, l_pq = 0, l_pd = 0, l_pus = 0;
                            const U64 miss = gSyncStats.mPipeMisses.load(), skip = gSyncStats.mPipeSkippedDraws.load(), bg = gSyncStats.mPipeBgDone.load(), bgus = gSyncStats.mPipeBgMicros.load();
                            const U64 pq = gSyncStats.mPipePrewarmQueued.load(), pd = gSyncStats.mPipePrewarmDone.load(), pus = gSyncStats.mPipePrewarmMicros.load();
                            const U64 bgmax = gSyncStats.mPipeBgMaxMicros.exchange(0);
                            LL_INFOS("VkPhases") << "pipelines off the draw path in this period: misses queued " << (miss - l_miss) << ", draws dropped while one was building " << (skip - l_skip)
                                                 << ", background builds done for a draw " << (bg - l_bg) << " (" << (double)(bgus - l_bgus) / 1000.0 << " ms of thread time, slowest " << (double)bgmax / 1000.0
                                                 << " ms); pre-warm queued " << (pq - l_pq) << ", done " << (pd - l_pd) << " (" << (double)(pus - l_pus) / 1000.0 << " ms of thread time)" << LL_ENDL;
                            l_miss = miss; l_skip = skip; l_bg = bg; l_bgus = bgus; l_pq = pq; l_pd = pd; l_pus = pus;
                        }
                        last_barriers = barriers;
                        last_built = built;
                        last_micros = micros;
                    }
                    {
                        static U64 last_gpu_frames = 0, last_gpu = 0, last_fence = 0, last_acquire = 0, last_present = 0;
                        const U64 gpu_frames = gSyncStats.mGpuFrames.load(std::memory_order_relaxed);
                        const U64 gpu = gSyncStats.mGpuMicros.load(std::memory_order_relaxed);
                        const U64 gpu_max = gSyncStats.mGpuMaxMicros.exchange(0, std::memory_order_relaxed);
                        const U64 fence = gSyncStats.mFenceWaitMicros.load(std::memory_order_relaxed);
                        const U64 acquire = gSyncStats.mAcquireWaitMicros.load(std::memory_order_relaxed);
                        const U64 present = gSyncStats.mPresentMicros.load(std::memory_order_relaxed);
                        const double n = (double)std::max<U64>(1, gpu_frames - last_gpu_frames);
                        (void)gpu_max;
                        LL_INFOS("VkPhases") << "GPU time averaged over every command buffer (" << n / frames << " per viewer frame): " << (double)(gpu - last_gpu) / n / 1000.0
                                             << " ms each; the Vulkan thread is blocked per frame: waiting for the GPU (frame fence) " << (double)(fence - last_fence) / frames / 1000.0
                                             << " ms, swapchain acquire " << (double)(acquire - last_acquire) / frames / 1000.0 << " ms, present " << (double)(present - last_present) / frames / 1000.0 << " ms" << LL_ENDL;
                        {
                            Context::GpuPassStats gp;
                            Context::instance().takeGpuPassStats(gp);
                            const double total = (double)(gp.mMainMicros + gp.mOffMicros);
                            {
                                U64 vram_used = 0, vram_budget = 0;
                                if (Context::instance().videoMemory(vram_used, vram_budget))
                                {
                                    LL_INFOS("VkPhases") << "video memory: " << (vram_used >> 20) << " MB used of a budget of " << (vram_budget >> 20) << " MB" << LL_ENDL;
                                }
                            }
                            LL_INFOS("VkPhases") << "GPU time per viewer frame: " << total / 1000.0 / frames << " ms in all (the frame that is presented " << (double)gp.mMainMicros / 1000.0 / std::max<double>(1, (double)gp.mMainFrames)
                                                 << " ms avg, slowest " << (double)gp.mMainMax / 1000.0 << " ms; the off-screen frame after it " << (double)gp.mOffMicros / 1000.0 / std::max<double>(1, (double)gp.mOffFrames)
                                                 << " ms avg, slowest " << (double)gp.mOffMax / 1000.0 << " ms). Timestamps between passes make this a little higher than an unprofiled run" << LL_ENDL;
                            std::vector<std::pair<U64, U32>> by_time;
                            for (const auto& kv : gp.mMicros) by_time.push_back({ kv.second, kv.first });
                            std::sort(by_time.rbegin(), by_time.rend());
                            std::string text;
                            for (size_t k = 0; k < by_time.size() && k < 60; ++k)
                            {
                                char buf[220];
                                snprintf(buf, sizeof(buf), "[%s] %.2f ms (%.0f%%) | ", Context::stampTagName(by_time[k].second).c_str(), (double)by_time[k].first / 1000.0 / frames,
                                         total > 0 ? 100.0 * (double)by_time[k].first / total : 0.0);
                                text += buf;
                            }
                            LL_INFOS("VkPhases") << "GPU time by render pass (per viewer frame): " << text << LL_ENDL;
                        }
                        last_gpu_frames = gpu_frames;
                        last_gpu = gpu;
                        last_fence = fence;
                        last_acquire = acquire;
                        last_present = present;
                    }
                }
                draws_at_start = sDrawsTotal;
                frames = 0;
                QueryPerformanceCounter(&t_start);
            }
        }
    }
    {
        static U32 counter = 0;
        if (debugShadersEnabled() && (++counter % 10) == 0)
        {
            int mode = 0;
            char filter[128] = {}, sampler[128] = {};
            std::string content;
            const std::string vk_debug = rk_debug_side_file("vk-debug.txt");
            if (FILE* f = vk_debug.empty() ? nullptr : fopen(vk_debug.c_str(), "rb"))
            {
                char buffer[512] = {};
                const size_t n = fread(buffer, 1, sizeof(buffer) - 1, f);
                content.assign(buffer, n);
                fclose(f);
                sscanf(content.c_str(), "%d %127s %127s", &mode, filter, sampler);
            }
            // the words after the first line switch draw state overrides on for the selected programs
            const size_t eol = content.find('\n');
            const std::string flags = eol == std::string::npos ? std::string() : content.substr(eol);
            sDbgNoDepth = flags.find("nodepth") != std::string::npos;
            sDbgNoDepthWrite = flags.find("nodepthwrite") != std::string::npos;
            sDbgNoDepthTest = flags.find("nodepthtest") != std::string::npos;
            sDbgNoBlend = flags.find("noblend") != std::string::npos;
            sDbgNoCull = flags.find("nocull") != std::string::npos;
            sDbgNoScissor = flags.find("noscissor") != std::string::npos;
            sDbgFullMask = flags.find("fullmask") != std::string::npos;
            if (mode != sDbgMode || sDbgFilter != filter || sDbgSampler != sampler)
            {
                sDbgMode = mode;
                sDbgFilter = filter;
                sDbgSampler = sampler;
                LL_INFOS("VkGL") << "debug shader control: mode " << mode << " programs '" << filter << "' sampler '" << sampler << "'" << LL_ENDL;
            }
        }
    }
    gFrameState.mTargets.clear();
    memset(gFrameState.mRecentTargets, 0, sizeof(gFrameState.mRecentTargets));
    gFrameState.mSampledLast = gFrameState.mSampled;
    gFrameState.mSampled.clear();
    sStatsLast = sStats;
    sStats = DrawStats();
}

//-----------------------------------------------------------------------------------------------------
// hooks: calls that return data or state, answered from the mirror's own state (or the Vulkan device)
//-----------------------------------------------------------------------------------------------------

namespace
{

// ---- queries ----
struct QueryRec
{
    U32 mName = 0;                   // the GL name the query was begun under
    U64 mGen = 0;                       // the async generation of that begin (0 in inline mode)
    U32 mKind = 0;                      // RKVkQuery::Kind
    bool mOcc = false, mTime = false;
    bool mVkHave = false, mHaveStart = false, mHaveEnd = false;
    U64 mVkValue = 0, mTsStart = 0, mTsEnd = 0;
};
std::map<U64, QueryRec> sQueries;               // by serial, oldest first
std::unordered_map<U32, U64> sQueryLatest;   // GL query name -> serial of its latest begin
std::map<U32, U64> sQueryActive;                 // kind -> serial of the query in progress
U64 sQuerySerial = 0;

// pulls finished Vulkan query results and hands them to the main thread
void drain_query_results()
{
    if (!Renderer::instance().isReady())
    {
        return;
    }
    static std::vector<Renderer::QueryResult> results;
    results.clear();
    Renderer::instance().takeQueryResults(results);
    const Capabilities& caps = Context::instance().getCaps();
    const U64 mask = caps.mTimestampValidBits >= 64 ? ~0ull : ((1ull << caps.mTimestampValidBits) - 1);
    for (const Renderer::QueryResult& r : results)
    {
        auto it = sQueries.find(r.mSerial);
        if (it == sQueries.end())
        {
            continue;
        }
        QueryRec& rec = it->second;
        if (r.mKind == 0) { rec.mVkValue = r.mValue; rec.mVkHave = true; }
        else if (r.mKind == 1) { rec.mTsStart = r.mValue; rec.mHaveStart = true; }
        else { rec.mTsEnd = r.mValue; rec.mHaveEnd = true; }
        if (rec.mTime && rec.mHaveStart && rec.mHaveEnd && !rec.mVkHave)
        {
            rec.mVkValue = (U64)(((rec.mTsEnd - rec.mTsStart) & mask) * (double)caps.mTimestampPeriodNs);
            rec.mVkHave = true;
        }
        if (rec.mVkHave && RKVkAsync::gEnabled && rec.mGen)
        {
            // hand the result to the main thread, which polls without waiting for this thread
            U64 v = rec.mVkValue;
            if (rec.mOcc && rec.mKind != RKVkQuery::SAMPLES_PASSED) v = v ? 1 : 0;
            RKVkAsync::queryPublish(rec.mName, rec.mGen, v);
        }
    }
    while (sQueries.size() > 40000)         // results that never found their partner
    {
        sQueries.erase(sQueries.begin());
    }
}


} // anonymous namespace







void create_queries(S32 n, U32* ids)
{
    (void)n; (void)ids;
}

void destroy_queries(S32 n, const U32* ids)
{
    if (!ids) return;
    for (S32 i = 0; i < n; ++i) sQueryLatest.erase(ids[i]);
}

void query_begin(unsigned kind, unsigned id)
{
    if (!RKVkBridge::inFrame() || !Renderer::instance().isReady())
    {
        if (RKVkAsync::gEnabled) RKVkAsync::queryIdle(id, RKVkAsync::workerQueryGen(id));
        return;
    }
    Renderer& r = Renderer::instance();
    QueryRec rec;
    rec.mName = id;
    rec.mGen = RKVkAsync::gEnabled ? RKVkAsync::workerQueryGen(id) : 0;
    rec.mKind = kind;
    const U64 serial = ++sQuerySerial;
    bool ok = false;
    if (kind == RKVkQuery::ANY_SAMPLES || kind == RKVkQuery::SAMPLES_PASSED)
    {
        rec.mOcc = true;
        ok = r.queryBegin(serial);
    }
    else if (kind == RKVkQuery::TIME_ELAPSED)
    {
        rec.mTime = true;
        ok = r.queryTimestamp(serial, false);
    }
    if (!ok)
    {
        sQueryActive.erase(kind);
        if (RKVkAsync::gEnabled) RKVkAsync::queryIdle(id, RKVkAsync::workerQueryGen(id));
        return;
    }
    sQueries[serial] = rec;
    sQueryLatest[id] = serial;
    sQueryActive[kind] = serial;
}

void query_end(unsigned kind)
{
    auto act = sQueryActive.find(kind);
    if (act == sQueryActive.end() || !Renderer::instance().isReady())
    {
        return;
    }
    auto it = sQueries.find(act->second);
    if (it != sQueries.end() && RKVkBridge::inFrame())
    {
        if (it->second.mOcc) Renderer::instance().queryEnd();
        else if (it->second.mTime) Renderer::instance().queryTimestamp(act->second, true);
    }
    sQueryActive.erase(act);
}





// the running totals, for the log


//-----------------------------------------------------------------------------------------------------
// texel decoding and read-back helpers for glReadPixels / glGetTexImage answers
//-----------------------------------------------------------------------------------------------------

namespace
{

// Vulkan texel layout -> float RGBA per pixel (missing channels 0, missing alpha 1). False if the format is not handled.
bool decode_vk_texels(VkFormat f, const std::vector<U8>& texels, size_t pixels, std::vector<float>& out)
{
    U32 comps = 0;
    enum { B8, H16, F32, P11 } kind = B8;
    switch (f)
    {
    // <FS> Rekindled 2026-11-24: the reflection probes' format (B10G11R11, three unsigned floats in one 32 bit word: red 6 bit mantissa and 5 bit exponent in bits 0-10, green the same in bits 11-21, blue 5 bit mantissa and 5 bit exponent in bits 22-31).
    // It was missing, so a readback of a probe answered with zeros.
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    {
        if (texels.size() < pixels * 4)
        {
            return false;
        }
        out.assign(pixels * 4, 0.f);
        auto ufloat = [](U32 bits, U32 mant_bits) -> float
        {
            const U32 mant_mask = (1u << mant_bits) - 1u;
            const U32 mant = bits & mant_mask;
            const U32 expo = bits >> mant_bits;
            if (expo == 0) return (float)mant / (float)(1u << mant_bits) * (1.f / 16384.f);
            if (expo == 31) return mant == 0 ? 65504.f : 0.f;        // (infinity as the largest value, a NaN as 0)
            return (1.f + (float)mant / (float)(1u << mant_bits)) * ldexpf(1.f, (int)expo - 15);
        };
        for (size_t i = 0; i < pixels; ++i)
        {
            U32 w;
            memcpy(&w, &texels[i * 4], 4);
            float* o = &out[i * 4];
            o[0] = ufloat(w & 0x7FFu, 6);
            o[1] = ufloat((w >> 11) & 0x7FFu, 6);
            o[2] = ufloat((w >> 22) & 0x3FFu, 5);
            o[3] = 1.f;
        }
        return true;
    }
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: comps = 4; kind = B8; break;
    case VK_FORMAT_R8G8_UNORM: comps = 2; kind = B8; break;
    case VK_FORMAT_R8_UNORM: comps = 1; kind = B8; break;
    case VK_FORMAT_R16G16B16A16_SFLOAT: comps = 4; kind = H16; break;
    case VK_FORMAT_R16_SFLOAT: comps = 1; kind = H16; break;
    case VK_FORMAT_R16G16_SFLOAT: comps = 2; kind = H16; break;       // (the motion map: it was missing, a readback of it answered with zeros)
    case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_D32_SFLOAT: comps = 1; kind = F32; break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: comps = 4; kind = F32; break;
    default: return false;
    }
    const size_t comp_bytes = kind == B8 ? 1 : kind == H16 ? 2 : 4;
    const size_t bytes_per = comps * comp_bytes;
    if (texels.size() < pixels * bytes_per)
    {
        return false;
    }
    out.assign(pixels * 4, 0.f);
    for (size_t i = 0; i < pixels; ++i)
    {
        float* o = &out[i * 4];
        o[3] = 1.f;
        for (U32 c = 0; c < comps; ++c)
        {
            const U8* src = &texels[i * bytes_per + c * comp_bytes];
            if (kind == B8) o[c] = *src / 255.f;
            else if (kind == H16) { U16 h; memcpy(&h, src, 2); o[c] = half_to_float(h); }
            else { memcpy(&o[c], src, 4); }
        }
    }
    return true;
}

// the channels (indices into RGBA) a GL pixel format stores, in order
bool gl_channels(U8 comps, std::vector<int>& ch)
{
    switch (comps)
    {
    case RKVkFormat::C_RGBA: ch = { 0, 1, 2, 3 }; return true;
    case RKVkFormat::C_BGRA: ch = { 2, 1, 0, 3 }; return true;
    case RKVkFormat::C_RGB: ch = { 0, 1, 2 }; return true;
    case RKVkFormat::C_BGR: ch = { 2, 1, 0 }; return true;
    case RKVkFormat::C_RG: ch = { 0, 1 }; return true;
    case RKVkFormat::C_R: case RKVkFormat::C_DEPTH: ch = { 0 }; return true;
    default: return false;
    }
}

// the component types a readback can write
U32 gl_type_bytes(U8 type)
{
    switch (type)
    {
    case RKVkFormat::T_U8: return 1;
    case RKVkFormat::T_F16: return 2;
    case RKVkFormat::T_F32: return 4;
    default: return 0;
    }
}

struct VerifyCounters
{
    U32 mChecks = 0, mMismatching = 0, mSkipped = 0;
    std::map<std::string, U32> mSkipReasons;
};
VerifyCounters sVerify;

} // anonymous namespace


//-----------------------------------------------------------------------------------------------------
// RK_VK_OWN: the mirror owns the resources. The wrappers no longer make the sink calls in real OpenGL; the objects exist only
// in Vulkan, and the calls that return something are answered here.
//-----------------------------------------------------------------------------------------------------

void own_gen(int kind, S32 n, U32* out)
{
    static std::atomic<U32> next[5] = { 1, 1, 1, 1, 1 };       // textures, framebuffers, buffers, vertex arrays, queries; 0 is never a name
    for (S32 i = 0; i < n; ++i)
    {
        out[i] = next[kind].fetch_add(1);
    }
}

void resource_create(unsigned kind, int n, const unsigned* ids)
{
    U32* names = const_cast<U32*>(ids);
    switch (kind)
    {
    case RKVkAsync::RES_TEXTURE: create_textures(n, names); break;
    case RKVkAsync::RES_TARGET: create_targets(n, names); break;
    case RKVkAsync::RES_BUFFER: create_buffers(n, names); break;
    case RKVkAsync::RES_QUERY: create_queries(n, names); break;
    default: break;
    }
}

void resource_destroy(unsigned kind, int n, const unsigned* ids)
{
    switch (kind)
    {
    case RKVkAsync::RES_TEXTURE: destroy_textures(n, ids); break;
    case RKVkAsync::RES_TARGET: destroy_targets(n, ids); break;
    case RKVkAsync::RES_BUFFER: destroy_buffers(n, ids); break;
    case RKVkAsync::RES_QUERY: destroy_queries(n, ids); break;
    default: break;
    }
}

// the async worker: one context state per producing thread (0 is the viewer's main thread)
static PerContext* sCtxTable[256] = {};
void register_main_context()
{
    sCtxTable[0] = &sCtxTls;        // the main thread's state so far carries on in the worker
}
void set_worker_context(int id)
{
    PerContext*& slot = sCtxTable[id & 255];
    if (!slot)
    {
        slot = new PerContext;
    }
    sCtxOverride = slot;
}

namespace
{

U32 pack_alignment() { return 1; }        // readbacks hand back tightly packed rows

U16 float_to_half_bits(float f)
{
    U32 x;
    memcpy(&x, &f, 4);
    const U32 sign = (x >> 16) & 0x8000u;
    S32 exp = (S32)((x >> 23) & 0xFF) - 127 + 15;
    U32 man = x & 0x7FFFFF;
    if (exp <= 0) return (U16)sign;                              // flush denormals to zero
    if (exp >= 31) return (U16)(sign | 0x7C00u);
    return (U16)(sign | ((U32)exp << 10) | (man >> 13));
}

// writes decoded RGBA floats (w x h, row 0 first) into GL's pixel layout
bool encode_to_gl(const std::vector<float>& rgba, S32 w, S32 h, RKVkFormat::Transfer tr, U8* dst, S32 row_length = 0)
{
    std::vector<int> ch;
    const U32 tb = gl_type_bytes(tr.mType);
    if (!dst || !gl_channels(tr.mComps, ch) || !tb)
    {
        return false;
    }
    const size_t pixel_bytes = ch.size() * tb;
    const size_t row_pixels = row_length > 0 ? (size_t)row_length : (size_t)w;
    const U32 align = pack_alignment();
    const size_t stride = ((row_pixels * pixel_bytes + align - 1) / align) * align;
    for (S32 y = 0; y < h; ++y)
    {
        U8* row = dst + (size_t)y * stride;
        for (S32 x = 0; x < w; ++x)
        {
            for (size_t c = 0; c < ch.size(); ++c)
            {
                const float v = rgba[((size_t)y * w + x) * 4 + ch[c]];
                U8* p = row + (size_t)x * pixel_bytes + c * tb;
                if (tr.mType == RKVkFormat::T_U8)
                {
                    *p = (U8)std::lround(std::min(1.f, std::max(0.f, v)) * 255.f);
                }
                else if (tr.mType == RKVkFormat::T_F16)
                {
                    const U16 hb = float_to_half_bits(v);
                    memcpy(p, &hb, 2);
                }
                else
                {
                    memcpy(p, &v, 4);
                }
            }
        }
    }
    return true;
}

// The last full mip level read back, so a snapshot that reads it row by row costs one readback
struct ReadCache
{
    const Image* mImage = nullptr;
    U32 mMip = 0, mLayer = 0;
    U64 mEpoch = ~0ull;
    U32 mW = 0, mH = 0;
    VkFormat mFormat = VK_FORMAT_UNDEFINED;
    std::vector<U8> mTexels;
} sReadCache;

// tightly packed texels of the rectangle (x, y, w, h) of 'view', as the image holds them
bool fetch_rect_cached(Image& view, S32 x, S32 y, S32 w, S32 h, std::vector<U8>& out, VkFormat& fmt)
{
    Renderer& r = Renderer::instance();
    Image* root = view.mOwner ? view.mOwner : &view;
    const U32 mip = view.mOwner ? view.mBaseMip : 0, layer = view.mOwner ? view.mBaseLayer : 0;
    const FormatInfo fi = formatInfo(root->mFormat);
    if (!fi.mKnown || fi.mCompressed)
    {
        return false;
    }
    if (sReadCache.mImage != &view || sReadCache.mMip != mip || sReadCache.mLayer != layer || sReadCache.mEpoch != r.modificationCount())
    {
        if (RKVkBridge::inFrame() && !r.flushAndRestart(1))
        {
            return false;
        }
        const U32 mw = std::max<U32>(1, root->mExtent.width >> mip), mh = std::max<U32>(1, root->mExtent.height >> mip);
        sReadCache.mTexels.clear();
        if (!r.readbackRegion(view, mip, layer, 0, 0, mw, mh, sReadCache.mTexels))
        {
            sReadCache.mImage = nullptr;
            return false;
        }
        sReadCache.mImage = &view;
        sReadCache.mMip = mip;
        sReadCache.mLayer = layer;
        sReadCache.mEpoch = r.modificationCount();
        sReadCache.mW = mw;
        sReadCache.mH = mh;
        sReadCache.mFormat = root->mFormat;
    }
    if (x < 0 || y < 0 || (U32)(x + w) > sReadCache.mW || (U32)(y + h) > sReadCache.mH)
    {
        return false;
    }
    fmt = sReadCache.mFormat;
    out.resize((size_t)w * h * fi.mBytesPerBlock);
    for (S32 row = 0; row < h; ++row)
    {
        memcpy(&out[(size_t)row * w * fi.mBytesPerBlock], &sReadCache.mTexels[((size_t)(y + row) * sReadCache.mW + x) * fi.mBytesPerBlock], (size_t)w * fi.mBytesPerBlock);
    }
    return true;
}

// ---- query answers ----
bool own_query_value(U32 id, bool want_result, U64& value)
{
    drain_query_results();
    auto lat = sQueryLatest.find(id);
    auto it = lat == sQueryLatest.end() ? sQueries.end() : sQueries.find(lat->second);
    if (!want_result)
    {
        value = (it == sQueries.end() || it->second.mVkHave) ? 1 : 0;
        return true;
    }
    if (it == sQueries.end())
    {
        value = 1;               // never issued to Vulkan: report 'visible' so nothing is wrongly hidden
        return true;
    }
    if (!it->second.mVkHave)
    {
        Renderer::instance().resolveQueries();
        drain_query_results();
        it = sQueries.find(lat->second);
    }
    if (it != sQueries.end() && it->second.mVkHave)
    {
        value = it->second.mVkValue;
        if (it->second.mOcc && it->second.mKind != RKVkQuery::SAMPLES_PASSED) value = value ? 1 : 0;      // ANY_SAMPLES is a boolean
        RKVkAsync::queryResultTally(value != 0);
        sQueries.erase(it);
        sQueryLatest.erase(lat);
        if (RKVkAsync::gEnabled) RKVkAsync::queryIdle(id, RKVkAsync::workerQueryGen(id));
        return true;
    }
    value = it != sQueries.end() && it->second.mOcc ? 1 : 0;
    return true;
}

} // anonymous namespace

int tex_level_parameter(unsigned id, RKVkFormat::Target tg, int level, RKVkFormat::Level q)
{
    EditScope s(id);
    Tex* t = edit_texture();
    int v = 0;
    if (t && t->mImage.valid() && level >= 0 && (U32)level < std::max<U32>(1, t->mDim == RKVkFormat::DIM_2D ? mipLevelCount(t->mWidth, t->mHeight) : t->mLevels))
    {
        switch (q)
        {
        case RKVkFormat::LQ_WIDTH: v = (int)std::max<U32>(1, t->mWidth >> level); break;
        case RKVkFormat::LQ_HEIGHT: v = (int)std::max<U32>(1, t->mHeight >> level); break;
        case RKVkFormat::LQ_DEPTH: v = (int)(t->mDim == RKVkFormat::DIM_3D ? std::max<U32>(1, t->mDepth >> level) : std::max<U32>(1, t->mDepth)); break;
        case RKVkFormat::LQ_COMPRESSED: v = formatInfo(t->mImage.mFormat).mCompressed ? 1 : 0; break;
        case RKVkFormat::LQ_COMPRESSED_SIZE: v = (int)Renderer::compressedMipBytes(t->mImage, (U32)level); break;
        default: break;
        }
    }
    return v;
}

bool query_value(unsigned id, bool want_result, unsigned long long& value)
{
    return own_query_value(id, want_result, value);
}

void read_pixels(unsigned fbo, int x, int y, int width, int height, RKVkFormat::Transfer tr, void* pixels)
{
    U8* dst = (U8*)pixels;
    Image* img = tr.mComps == RKVkFormat::C_DEPTH ? read_depth_image(fbo) : read_image(fbo);       // <FS> a depth read comes from the depth attachment
    std::vector<U8> texels;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    std::vector<float> rgba;
    if (width <= 0 || height <= 0)
    {
        return;
    }
    if (!dst)
    {
        return;
    }
    if (!img || !img->valid() || !fetch_rect_cached(*img, x, y, width, height, texels, fmt) || !decode_vk_texels(fmt, texels, (size_t)width * height, rgba)
        || !encode_to_gl(rgba, width, height, tr, dst, 0))
    {
        static U32 reported = 0;
        if (reported++ < 5)
        {
            LL_WARNS("VkGL") << "a readback could not be answered from Vulkan (" << width << "x" << height << " components " << (S32)tr.mComps << " type " << (S32)tr.mType << ")" << LL_ENDL;
        }
        // GL would have written something; hand back zeros so the caller does not read garbage
        std::vector<int> ch;
        if (gl_channels(tr.mComps, ch) && gl_type_bytes(tr.mType))
        {
            const size_t stride = (((size_t)width * ch.size() * gl_type_bytes(tr.mType) + pack_alignment() - 1) / pack_alignment()) * pack_alignment();
            memset(dst, 0, stride * (size_t)height);
        }
    }
    return;
}

void tex_get_image(unsigned id, RKVkFormat::Target tg, int level, RKVkFormat::Transfer tr, void* pixels)
{
    EditScope s(id);
    U8* dst = (U8*)pixels;
    Tex* t = edit_texture();
    if (!dst || !t || !t->mImage.valid() || level < 0 || (U32)level >= t->mImage.mMipLevels)
    {
        return;
    }
    Renderer& r = Renderer::instance();
    if (RKVkBridge::inFrame() && !r.flushAndRestart(2))
    {
        return;
    }
    const S32 w = (S32)std::max<U32>(1, t->mImage.mExtent.width >> level), h = (S32)std::max<U32>(1, t->mImage.mExtent.height >> level);
    std::vector<int> ch;
    if (!gl_channels(tr.mComps, ch) || !gl_type_bytes(tr.mType))
    {
        return;
    }
    const size_t stride = (((size_t)w * ch.size() * gl_type_bytes(tr.mType) + pack_alignment() - 1) / pack_alignment()) * pack_alignment();
    // 2D: one image; cube map face: that face; arrays and cube maps: every layer one after the other
    U32 first_layer = 0, layers = 1;
    if (tg.mFace >= 0) first_layer = (U32)tg.mFace;
    else if (tg.mDim == RKVkFormat::DIM_CUBE_ARRAY || tg.mDim == RKVkFormat::DIM_2D_ARRAY) layers = t->mImage.mLayers;
    else if (tg.mDim == RKVkFormat::DIM_CUBE) layers = 6;
    for (U32 l = 0; l < layers; ++l)
    {
        std::vector<U8> texels;
        std::vector<float> rgba;
        if (!r.readbackRegion(t->mImage, (U32)level, first_layer + l, 0, 0, (U32)w, (U32)h, texels) || !decode_vk_texels(t->mImage.mFormat, texels, (size_t)w * h, rgba))
        {
            continue;
        }
        encode_to_gl(rgba, w, h, tr, dst + (size_t)l * stride * h, 0);
    }
}

void tex_get_compressed_image(unsigned id, RKVkFormat::Target tg, int level, void* img)
{
    EditScope s(id);
    U8* dst = (U8*)img;
    Tex* t = edit_texture();
    if (!dst || !t || !t->mImage.valid() || level < 0 || (U32)level >= t->mImage.mMipLevels)
    {
        return;
    }
    Renderer& r = Renderer::instance();
    std::vector<U8> blocks;
    if (!formatInfo(t->mImage.mFormat).mCompressed)
    {
        // generic compressed formats are stored as plain RGBA8 here, so there are no blocks to hand back
        static bool said = false;
        if (!said)
        {
            said = true;
            LL_WARNS("VkGL") << "a compressed readback on a texture the mirror stores uncompressed (generic compressed format)" << LL_ENDL;
        }
        return;
    }
    if (RKVkBridge::inFrame() && !r.flushAndRestart(3))
    {
        return;
    }
    const U32 layer = tg.mFace >= 0 ? (U32)tg.mFace : 0;
    if (r.readbackCompressedMip(t->mImage, (U32)level, layer, blocks))
    {
        memcpy(dst, blocks.data(), blocks.size());
    }
}

// <FS> DLSS-NR (doc/vulkan/PLAN-dlss-nr.md step two): the finished window-size colour through the neural renderer; depth and motion at the render size
void on_neural_render(const RKVkBridge::UpscaleArgs& a)
{
    static U32 failures = 0;
    if (!gActive)
    {
        return;
    }
    if (a.mNeuralRender == 2)
    {
        RKVkDlssNr::release();
        return;
    }
    if (!RKVkDlssNr::ready())
    {
        return;
    }
    auto find = [](U32 name) -> Tex* {
        auto it = sGL.mTextures.find(name);
        return it != sGL.mTextures.end() && it->second.mImage.valid() ? &it->second : nullptr;
    };
    Tex* color = find(a.mColor);
    Tex* depth = find(a.mDepth);
    Tex* motion = find(a.mMotion);
    Tex* output = find(a.mOutput);
    if (!color || !depth || !motion || !output)
    {
        if (failures++ < 5)
        {
            LL_WARNS("VkDlssNr") << "neural render: a texture is missing (colour " << (color != nullptr) << ", depth " << (depth != nullptr) << ", motion " << (motion != nullptr)
                                 << ", output " << (output != nullptr) << ")" << LL_ENDL;
        }
        return;
    }
    RKVkDlssNr::Params p;
    p.mColor = &color->mImage;
    p.mDepth = &depth->mImage;
    p.mMotion = &motion->mImage;
    p.mOutput = &output->mImage;
    p.mRenderWidth = a.mRenderWidth;
    p.mRenderHeight = a.mRenderHeight;
    p.mOutputWidth = a.mOutputWidth;
    p.mOutputHeight = a.mOutputHeight;
    p.mMotionScaleX = a.mMotionScaleX;
    p.mMotionScaleY = a.mMotionScaleY;
    p.mReset = a.mReset != 0;
    p.mQuality = (U32)llmax(a.mNrQuality, 0);
    p.mPreset = a.mPreset;
    p.mAutoMask = a.mNrAutoMask;
    p.mScalingRatio = a.mNrScalingRatio;
    p.mStyle = a.mNrStyle;
    p.mIntensity = a.mNrIntensity;
    p.mGlobalTone = a.mNrGlobalTone;
    p.mLocalTone = a.mNrLocalTone;
    p.mLocalStructure = a.mNrLocalStructure;
    p.mSkinStructure = a.mNrSkinStructure;
    std::vector<std::pair<Image*, VkImageLayout>> needs = {
        { p.mColor, RKVkNgx::inputLayout(*p.mColor) },
        { p.mDepth, RKVkNgx::inputLayout(*p.mDepth) },
        { p.mMotion, RKVkNgx::inputLayout(*p.mMotion) },
        { p.mOutput, RKVkNgx::outputLayout() },
    };
    bool done = false;
    Renderer::instance().recordExternal(needs, [&](VkCommandBuffer cmd) { done = RKVkDlssNr::evaluate(cmd, p); });
    if (done)
    {
        output->mValidLevels = 1;
    }
    else if (failures++ < 5)
    {
        LL_WARNS("VkDlssNr") << "the neural render did not run" << LL_ENDL;
    }
}

// the sun shadow denoiser (the same command, mKind 2): the packed hit mask, the filtered visibility out
static void on_denoise_shadows(const RKVkBridge::DenoiseArgs& a)
{
    static U32 failures = 0;
    auto find = [](U32 name) -> Tex* {
        auto it = sGL.mTextures.find(name);
        return it != sGL.mTextures.end() && it->second.mImage.valid() ? &it->second : nullptr;
    };
    Tex* hit = find(a.mHitMask);
    Tex* output = find(a.mOutput);
    Tex* depth = find(a.mDepth);
    Tex* normals = find(a.mNormals);
    Tex* motion = find(a.mMotion);
    if (!hit || !output || !depth || !normals || !motion)
    {
        if (failures++ < 5)
        {
            LL_WARNS("VkDenoise") << "denoise shadows: a texture is missing (hit mask " << (hit != nullptr) << ", output " << (output != nullptr) << ", depth " << (depth != nullptr)
                                  << ", normals " << (normals != nullptr) << ", motion " << (motion != nullptr) << ")" << LL_ENDL;
        }
        return;
    }
    std::vector<Image*> own;
    if (!RKVkDenoise::prepare(a.mWidth, a.mHeight, a.mKinds | RKVkDenoise::KIND_SHADOWS, own))
    {
        if (failures++ < 5)
        {
            LL_WARNS("VkDenoise") << "denoise shadows: the denoiser could not be prepared for " << a.mWidth << "x" << a.mHeight << LL_ENDL;
        }
        return;
    }
    RKVkDenoise::ShadowParams p;
    p.mHitSource = &hit->mImage;
    p.mOutput = &output->mImage;
    p.mDepth = &depth->mImage;
    p.mNormals = &normals->mImage;
    p.mMotion = &motion->mImage;
    p.mWidth = a.mWidth;
    p.mHeight = a.mHeight;
    memcpy(p.mInvProjection, a.mInvProjection, sizeof(p.mInvProjection));
    memcpy(p.mReprojection, a.mReprojection, sizeof(p.mReprojection));
    memcpy(p.mViewProjInverse, a.mViewProjInverse, sizeof(p.mViewProjInverse));
    memcpy(p.mEye, a.mEye, sizeof(p.mEye));
    p.mDepthSigma = a.mDepthSigma;
    p.mHistoryBlend = a.mHistoryBlend;
    p.mHistorySamples = a.mHistorySamples;
    p.mFrameIndex = a.mFrameIndex;
    std::vector<std::pair<Image*, VkImageLayout>> needs;
    for (Image* image : { p.mHitSource, p.mOutput, p.mDepth, p.mNormals, p.mMotion })
    {
        needs.push_back({ image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
    }
    for (Image* image : own)
    {
        needs.push_back({ image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
    }
    bool done = false;
    Renderer::instance().recordExternal(needs, [&](VkCommandBuffer cmd) { done = RKVkDenoise::shadows(cmd, p); });
    if (done)
    {
        output->mValidLevels = 1;
    }
    else if (failures++ < 5)
    {
        LL_WARNS("VkDenoise") << "denoise shadows: the dispatch failed or was not recorded" << LL_ENDL;
    }
}

void on_denoise_reflections(const RKVkBridge::DenoiseArgs& a)
{
    static U32 failures = 0;
    if (!gActive || !RKVkDenoise::ready())
    {
        return;
    }
    if (a.mRelease)
    {
        RKVkDenoise::release(a.mRelease);
        return;
    }
    if (a.mKind == RKVkDenoise::KIND_SHADOWS)
    {
        on_denoise_shadows(a);
        return;
    }
    auto find = [](U32 name) -> Tex* {
        auto it = sGL.mTextures.find(name);
        return it != sGL.mTextures.end() && it->second.mImage.valid() ? &it->second : nullptr;
    };
    Tex* radiance = find(a.mRadiance);
    Tex* output = find(a.mOutput);
    Tex* depth = find(a.mDepth);
    Tex* normals = find(a.mNormals);
    Tex* roughness = find(a.mRoughness);
    Tex* motion = find(a.mMotion);
    if (!radiance || !output || !depth || !normals || !roughness || !motion)
    {
        if (failures++ < 5)
        {
            LL_WARNS("VkDenoise") << "denoise: a texture is missing (radiance " << (radiance != nullptr) << ", output " << (output != nullptr) << ", depth " << (depth != nullptr)
                                  << ", normals " << (normals != nullptr) << ", roughness " << (roughness != nullptr) << ", motion " << (motion != nullptr) << ")" << LL_ENDL;
        }
        return;
    }
    std::vector<Image*> own;
    if (!RKVkDenoise::prepare(a.mWidth, a.mHeight, a.mKinds | RKVkDenoise::KIND_REFLECTIONS, own))
    {
        if (failures++ < 5)
        {
            LL_WARNS("VkDenoise") << "denoise: the denoiser could not be prepared for " << a.mWidth << "x" << a.mHeight << LL_ENDL;
        }
        return;
    }
    RKVkDenoise::ReflectionParams p;
    p.mRadiance = &radiance->mImage;
    p.mOutput = &output->mImage;
    p.mDepth = &depth->mImage;
    p.mNormals = &normals->mImage;
    p.mRoughness = &roughness->mImage;
    p.mMotion = &motion->mImage;
    p.mWidth = a.mWidth;
    p.mHeight = a.mHeight;
    memcpy(p.mInvProjection, a.mInvProjection, sizeof(p.mInvProjection));
    memcpy(p.mInvView, a.mInvView, sizeof(p.mInvView));
    memcpy(p.mPrevViewProjection, a.mPrevViewProjection, sizeof(p.mPrevViewProjection));
    p.mTemporalStability = a.mTemporalStability;
    p.mRoughnessThreshold = a.mRoughnessThreshold;
    p.mFrameIndex = a.mFrameIndex;
    p.mReset = a.mReset != 0;
    // every image is shader-read-only on both sides of the call: the denoiser's backend moves the ones a pass writes and puts them back
    std::vector<std::pair<Image*, VkImageLayout>> needs;
    for (Image* image : { p.mRadiance, p.mOutput, p.mDepth, p.mNormals, p.mRoughness, p.mMotion })
    {
        needs.push_back({ image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
    }
    for (Image* image : own)
    {
        needs.push_back({ image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
    }
    bool done = false;
    Renderer::instance().recordExternal(needs, [&](VkCommandBuffer cmd) { done = RKVkDenoise::reflections(cmd, p); });
    if (done)
    {
        output->mValidLevels = 1;       // what was written counts as the texture's content
    }
    else if (failures++ < 5)
    {
        LL_WARNS("VkDenoise") << "denoise: the dispatch failed or was not recorded" << LL_ENDL;
    }
}

void on_upscale(const RKVkBridge::UpscaleArgs& a)
{
    static U32 failures = 0;
    if (a.mRelease)
    {
        RKVkUpscale::releaseContexts();
        return;
    }
    if (a.mNeuralRender)
    {
        on_neural_render(a);
        return;
    }
    if (!gActive || !RKVkUpscale::ready())
    {
        return;
    }
    auto find = [](U32 name) -> Tex* {
        auto it = sGL.mTextures.find(name);
        return it != sGL.mTextures.end() && it->second.mImage.valid() ? &it->second : nullptr;
    };
    Tex* color = find(a.mColor);
    Tex* depth = find(a.mDepth);
    Tex* motion = find(a.mMotion);
    Tex* output = find(a.mOutput);
    Tex* reactive = a.mReactive ? find(a.mReactive) : nullptr;      // <FS> optional: none when it was not made this frame
    Tex* composition = a.mComposition ? find(a.mComposition) : nullptr;
    if (!color || !depth || !motion || !output)
    {
        if (failures++ < 5)
        {
            LL_WARNS("VkDlss") << "upscale: a texture is missing (colour " << (color != nullptr) << ", depth " << (depth != nullptr) << ", motion " << (motion != nullptr)
                               << ", output " << (output != nullptr) << ")" << LL_ENDL;
        }
        return;
    }
    RKVkUpscale::Params p;
    p.mColor = &color->mImage;
    p.mDepth = &depth->mImage;
    p.mMotion = &motion->mImage;
    p.mOutput = &output->mImage;
    p.mReactive = reactive ? &reactive->mImage : nullptr;
    p.mComposition = composition ? &composition->mImage : nullptr;
    p.mRenderWidth = a.mRenderWidth;
    p.mRenderHeight = a.mRenderHeight;
    p.mOutputWidth = a.mOutputWidth;
    p.mOutputHeight = a.mOutputHeight;
    p.mJitterX = a.mJitterX;
    p.mJitterY = a.mJitterY;
    p.mMotionScaleX = a.mMotionScaleX;
    p.mMotionScaleY = a.mMotionScaleY;
    p.mSharpness = a.mSharpness;
    p.mReactScale = a.mReactScale;
    for (int i = 0; i < 4; ++i)
    {
        p.mTune[i] = a.mTune[i];
    }
    p.mReset = a.mReset != 0;
    p.mHdr = a.mHdr != 0;
    p.mCameraNear = a.mCameraNear;
    p.mCameraFar = a.mCameraFar;
    p.mCameraFovY = a.mCameraFovY;
    p.mFrameTimeMs = a.mFrameTimeMs;
    std::vector<std::pair<Image*, VkImageLayout>> needs = {
        { p.mColor, RKVkUpscale::inputLayout(*p.mColor) },
        { p.mDepth, RKVkUpscale::inputLayout(*p.mDepth) },
        { p.mMotion, RKVkUpscale::inputLayout(*p.mMotion) },
        { p.mOutput, RKVkUpscale::outputLayout() },
    };
    if (p.mReactive)
    {
        needs.push_back({ p.mReactive, RKVkUpscale::inputLayout(*p.mReactive) });
    }
    if (p.mComposition && p.mComposition != p.mReactive)
    {
        needs.push_back({ p.mComposition, RKVkUpscale::inputLayout(*p.mComposition) });
    }
    bool done = false;
    Renderer::instance().recordExternal(needs, [&](VkCommandBuffer cmd) { done = RKVkUpscale::evaluate(cmd, p); });
    if (done)
    {
        output->mValidLevels = 1;       // what was written counts as the texture's content
    }
    else if (failures++ < 5)
    {
        LL_WARNS("VkDlss") << "the upscale did not run" << LL_ENDL;
    }
}


} // namespace RKVkWorker

#endif // RK_VULKAN

