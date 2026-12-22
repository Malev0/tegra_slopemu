/*
 * Tegra X1 GM20B GPU core: Metal renderer (macOS / Apple Silicon UMA).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "renderer.h"

#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#import <Metal/Metal.h>

#include "shader_recompiler/backend/msl/emit_msl.h"

#include "../core.h"
#include "detiler.h"
#include "uma_buffer.h"

namespace tegra_gpu::metal {

namespace {

/* Word offsets of 3D engine registers (matching gl/renderer.cc). */
enum : uint32_t {
    kRenderTarget0 = 0x200,
    kViewportTransform0 = 0x280,
    kDepthMode = 0x35f,
    kRasterizeEnable = 0xdf,
    kScissor0 = 0x380,
    kSurfaceClip = 0x3fd,
    kColorMaskCommon = 0x3e4,
    kVertexAttribFormat0 = 0x458,
    kDepthTestEnable = 0x4b3,
    kBlendPerTargetEnabled = 0x4b9,
    kDepthWriteEnable = 0x4ba,
    kDepthTestFunc = 0x4c3,
    kBlendColor = 0x4c7,
    kBlend = 0x4cf,
    kBlendEnable0 = 0x4d8,
    kStencilEnable = 0x4e0,
    kStencilFrontOpFail = 0x4e1,
    kStencilFrontOpZFail = 0x4e2,
    kStencilFrontOpZPass = 0x4e3,
    kStencilFrontFunc = 0x4e4,
    kStencilFrontRef = 0x4e5,
    kStencilFrontFuncMask = 0x4e6,
    kStencilFrontWriteMask = 0x4e7,
    kWindowOrigin = 0x4eb,
    kZetaEnable = 0x54e,
    kStencilTwoSideEnable = 0x565,
    kStencilBackOpFail = 0x566,
    kStencilBackOpZFail = 0x567,
    kStencilBackOpZPass = 0x568,
    kStencilBackFunc = 0x569,
    kFramebufferSrgb = 0x56e,
    kPrimitiveRestartEnable = 0x591,
    kPrimitiveRestartIndex = 0x592,
    kVertexStreamInstanced0 = 0x620,
    kCullEnable = 0x646,
    kFrontFace = 0x647,
    kCullFace = 0x648,
    kViewportScaleOffsetEnabled = 0x64b,
    kStencilBackFuncMask = 0x655,
    kStencilBackWriteMask = 0x656,
    kStencilBackRef = 0x657,
    kColorMask0 = 0x680,
    kVertexStream0 = 0x700,
    kBlendPerTarget0 = 0x780,
};

struct MslDrawState {
    float y_direction;
    float clip_y_scale;
    float z_scale;
    float z_bias;
    float render_area[4];
};

float reg_float(const EngineRegs &regs, uint32_t method)
{
    float f;
    std::memcpy(&f, &regs[method], sizeof(f));
    return f;
}

struct MtlRtFormat {
    MTLPixelFormat pixel_format;
    bool is_integer;
};

std::optional<MtlRtFormat> render_target_format(uint32_t format)
{
    switch (format) {
    case 0xc0: return MtlRtFormat{ MTLPixelFormatRGBA32Float, false };
    case 0xc2: return MtlRtFormat{ MTLPixelFormatRGBA32Uint, true };
    case 0xc6: return MtlRtFormat{ MTLPixelFormatRGBA16Unorm, false };
    case 0xca: return MtlRtFormat{ MTLPixelFormatRGBA16Float, false };
    case 0xcb: return MtlRtFormat{ MTLPixelFormatRG32Float, false };
    case 0xcf: return MtlRtFormat{ MTLPixelFormatBGRA8Unorm, false };
    case 0xd0: return MtlRtFormat{ MTLPixelFormatBGRA8Unorm_sRGB, false };
    case 0xd1: return MtlRtFormat{ MTLPixelFormatRGB10A2Unorm, false };
    case 0xd5: return MtlRtFormat{ MTLPixelFormatRGBA8Unorm, false };
    case 0xd6: return MtlRtFormat{ MTLPixelFormatRGBA8Unorm_sRGB, false };
    case 0xd7: return MtlRtFormat{ MTLPixelFormatRGBA8Snorm, false };
    case 0xd9: return MtlRtFormat{ MTLPixelFormatRGBA8Uint, true };
    case 0xda: return MtlRtFormat{ MTLPixelFormatRG16Unorm, false };
    case 0xde: return MtlRtFormat{ MTLPixelFormatRG16Float, false };
    case 0xe0: return MtlRtFormat{ MTLPixelFormatRG11B10Float, false };
    case 0xe4: return MtlRtFormat{ MTLPixelFormatR32Uint, true };
    case 0xe5: return MtlRtFormat{ MTLPixelFormatR32Float, false };
    case 0xe8: return MtlRtFormat{ MTLPixelFormatB5G6R5Unorm, false };
    case 0xea: return MtlRtFormat{ MTLPixelFormatRG8Unorm, false };
    case 0xee: return MtlRtFormat{ MTLPixelFormatR16Unorm, false };
    case 0xf2: return MtlRtFormat{ MTLPixelFormatR16Float, false };
    case 0xf3: return MtlRtFormat{ MTLPixelFormatR8Unorm, false };
    default: return std::nullopt;
    }
}

MTLPixelFormat texture_mtl_format(HostFormat f)
{
    using H = HostFormat;
    switch (f) {
    case H::RGBA8: return MTLPixelFormatRGBA8Unorm;
    case H::RGBA8_SRGB: return MTLPixelFormatRGBA8Unorm_sRGB;
    case H::RGBA8_SNORM: return MTLPixelFormatRGBA8Snorm;
    case H::RGBA8UI: return MTLPixelFormatRGBA8Uint;
    case H::B5G6R5: return MTLPixelFormatB5G6R5Unorm;
    case H::A1B5G5R5: return MTLPixelFormatA1BGR5Unorm;
    case H::A5B5G5R1: return MTLPixelFormatBGR5A1Unorm;
    case H::A4B4G4R4: return MTLPixelFormatABGR4Unorm;
    case H::RGB10A2: return MTLPixelFormatRGB10A2Unorm;
    case H::R8: return MTLPixelFormatR8Unorm;
    case H::R8_SNORM: return MTLPixelFormatR8Snorm;
    case H::R8UI: return MTLPixelFormatR8Uint;
    case H::RG8: return MTLPixelFormatRG8Unorm;
    case H::RG8_SNORM: return MTLPixelFormatRG8Snorm;
    case H::RGBA16F: return MTLPixelFormatRGBA16Float;
    case H::RGBA16: return MTLPixelFormatRGBA16Unorm;
    case H::R16F: return MTLPixelFormatR16Float;
    case H::R16: return MTLPixelFormatR16Unorm;
    case H::RG16F: return MTLPixelFormatRG16Float;
    case H::RG16: return MTLPixelFormatRG16Unorm;
    case H::R11G11B10F: return MTLPixelFormatRG11B10Float;
    case H::RGB9E5: return MTLPixelFormatRGB9E5Float;
    case H::RGBA32F: return MTLPixelFormatRGBA32Float;
    case H::RGBA32UI: return MTLPixelFormatRGBA32Uint;
    case H::R32F: return MTLPixelFormatR32Float;
    case H::R32UI: return MTLPixelFormatR32Uint;
    case H::BC1: return MTLPixelFormatBC1_RGBA;
    case H::BC1_SRGB: return MTLPixelFormatBC1_RGBA_sRGB;
    case H::BC2: return MTLPixelFormatBC2_RGBA;
    case H::BC2_SRGB: return MTLPixelFormatBC2_RGBA_sRGB;
    case H::BC3: return MTLPixelFormatBC3_RGBA;
    case H::BC3_SRGB: return MTLPixelFormatBC3_RGBA_sRGB;
    case H::BC4: return MTLPixelFormatBC4_RUnorm;
    case H::BC4_SNORM: return MTLPixelFormatBC4_RSnorm;
    case H::BC5: return MTLPixelFormatBC5_RGUnorm;
    case H::BC5_SNORM: return MTLPixelFormatBC5_RGSnorm;
    case H::BC6H_UF16: return MTLPixelFormatBC6H_RGBUfloat;
    case H::BC7: return MTLPixelFormatBC7_RGBAUnorm;
    case H::BC7_SRGB: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
    }
    return MTLPixelFormatRGBA8Unorm;
}

MTLTextureSwizzle swizzle_source(uint32_t source)
{
    switch (source) {
    case 0: return MTLTextureSwizzleZero;
    case 2: return MTLTextureSwizzleRed;
    case 3: return MTLTextureSwizzleGreen;
    case 4: return MTLTextureSwizzleBlue;
    case 5: return MTLTextureSwizzleAlpha;
    default: return MTLTextureSwizzleOne;
    }
}

MTLSamplerAddressMode wrap_mode(uint32_t mode)
{
    switch (mode) {
    case 0: return MTLSamplerAddressModeRepeat;
    case 1: return MTLSamplerAddressModeMirrorRepeat;
    case 3: case 6: return MTLSamplerAddressModeClampToBorderColor;
    case 5: case 7: return MTLSamplerAddressModeMirrorClampToEdge;
    default: return MTLSamplerAddressModeClampToEdge;
    }
}

std::optional<MTLPrimitiveType> primitive_mode(Topology topology)
{
    switch (topology) {
    case Topology::Points: return MTLPrimitiveTypePoint;
    case Topology::Lines: return MTLPrimitiveTypeLine;
    case Topology::LineLoop:
    case Topology::LineStrip: return MTLPrimitiveTypeLineStrip;
    case Topology::Triangles:
    case Topology::TriangleFan:
    case Topology::Quads:
    case Topology::Polygon: return MTLPrimitiveTypeTriangle;
    case Topology::TriangleStrip:
    case Topology::QuadStrip: return MTLPrimitiveTypeTriangleStrip;
    default: return std::nullopt;
    }
}

struct MtlDepthFormat {
    MTLPixelFormat pixel_format;
    bool has_depth;
    bool has_stencil;
};

std::optional<MtlDepthFormat> depth_target_format(uint32_t format)
{
    switch (format) {
    case 0x0a: return MtlDepthFormat{ MTLPixelFormatDepth32Float, true, false };
    case 0x13: return MtlDepthFormat{ MTLPixelFormatDepth16Unorm, true, false };
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x19: return MtlDepthFormat{ MTLPixelFormatDepth32Float_Stencil8, true, true };
    case 0x17: return MtlDepthFormat{ MTLPixelFormatStencil8, false, true };
    default: return std::nullopt;
    }
}

MTLCompareFunction compare_func(uint32_t f)
{
    switch (f) {
    case 1: case 0x200: return MTLCompareFunctionNever;
    case 2: case 0x201: return MTLCompareFunctionLess;
    case 3: case 0x202: return MTLCompareFunctionEqual;
    case 4: case 0x203: return MTLCompareFunctionLessEqual;
    case 5: case 0x204: return MTLCompareFunctionGreater;
    case 6: case 0x205: return MTLCompareFunctionNotEqual;
    case 7: case 0x206: return MTLCompareFunctionGreaterEqual;
    default: return MTLCompareFunctionAlways;
    }
}

MTLStencilOperation stencil_op(uint32_t op)
{
    switch (op) {
    case 2: case 0x0000: return MTLStencilOperationZero;
    case 3: case 0x1e01: return MTLStencilOperationReplace;
    case 4: case 0x1e02: return MTLStencilOperationIncrementClamp;
    case 5: case 0x1e03: return MTLStencilOperationDecrementClamp;
    case 6: case 0x150a: return MTLStencilOperationInvert;
    case 7: case 0x8507: return MTLStencilOperationIncrementWrap;
    case 8: case 0x8508: return MTLStencilOperationDecrementWrap;
    default: return MTLStencilOperationKeep;
    }
}

MTLBlendOperation blend_equation(uint32_t eq)
{
    switch (eq) {
    case 2: case 0x800a: return MTLBlendOperationSubtract;
    case 3: case 0x800b: return MTLBlendOperationReverseSubtract;
    case 4: case 0x8007: return MTLBlendOperationMin;
    case 5: case 0x8008: return MTLBlendOperationMax;
    default: return MTLBlendOperationAdd;
    }
}

MTLBlendFactor blend_factor(uint32_t f)
{
    switch (f) {
    case 0x1: case 0x4000: return MTLBlendFactorZero;
    case 0x2: case 0x4001: return MTLBlendFactorOne;
    case 0x3: case 0x4300: return MTLBlendFactorSourceColor;
    case 0x4: case 0x4301: return MTLBlendFactorOneMinusSourceColor;
    case 0x5: case 0x4302: return MTLBlendFactorSourceAlpha;
    case 0x6: case 0x4303: return MTLBlendFactorOneMinusSourceAlpha;
    case 0x7: case 0x4304: return MTLBlendFactorDestinationAlpha;
    case 0x8: case 0x4305: return MTLBlendFactorOneMinusDestinationAlpha;
    case 0x9: case 0x4306: return MTLBlendFactorDestinationColor;
    case 0xa: case 0x4307: return MTLBlendFactorOneMinusDestinationColor;
    case 0xb: case 0x4308: return MTLBlendFactorSourceAlphaSaturated;
    case 0xe: case 0xc001: return MTLBlendFactorBlendColor;
    case 0xf: case 0xc002: return MTLBlendFactorOneMinusBlendColor;
    case 0xc003: return MTLBlendFactorBlendAlpha;
    case 0xc004: return MTLBlendFactorOneMinusBlendAlpha;
    case 0x10: case 0xc900: return MTLBlendFactorSource1Color;
    case 0x11: case 0xc901: return MTLBlendFactorOneMinusSource1Color;
    case 0x12: case 0xc902: return MTLBlendFactorSource1Alpha;
    case 0x13: case 0xc903: return MTLBlendFactorOneMinusSource1Alpha;
    default: return MTLBlendFactorOne;
    }
}

std::optional<MTLVertexFormat> vertex_format(uint32_t format)
{
    const uint32_t size = (format >> 21) & 0x3f;
    const uint32_t type = (format >> 27) & 7;
    const bool bgra = format >> 31;
    const bool is_signed = type == 1 || type == 3 || type == 6;
    const bool is_norm = type == 1 || type == 2;
    const bool is_float = type == 7;

    switch (size) {
    case 0x01: return is_float ? MTLVertexFormatFloat4 : is_signed ? MTLVertexFormatInt4 : MTLVertexFormatUInt4;
    case 0x02: return is_float ? MTLVertexFormatFloat3 : is_signed ? MTLVertexFormatInt3 : MTLVertexFormatUInt3;
    case 0x04: return is_float ? MTLVertexFormatFloat2 : is_signed ? MTLVertexFormatInt2 : MTLVertexFormatUInt2;
    case 0x12: return is_float ? MTLVertexFormatFloat : is_signed ? MTLVertexFormatInt : MTLVertexFormatUInt;
    case 0x03: return is_float ? MTLVertexFormatHalf4 : is_norm ? (is_signed ? MTLVertexFormatShort4Normalized : MTLVertexFormatUShort4Normalized) : (is_signed ? MTLVertexFormatShort4 : MTLVertexFormatUShort4);
    case 0x05: return is_float ? MTLVertexFormatHalf3 : is_norm ? (is_signed ? MTLVertexFormatShort3Normalized : MTLVertexFormatUShort3Normalized) : (is_signed ? MTLVertexFormatShort3 : MTLVertexFormatUShort3);
    case 0x0f: return is_float ? MTLVertexFormatHalf2 : is_norm ? (is_signed ? MTLVertexFormatShort2Normalized : MTLVertexFormatUShort2Normalized) : (is_signed ? MTLVertexFormatShort2 : MTLVertexFormatUShort2);
    case 0x1b: return is_float ? MTLVertexFormatHalf : is_norm ? (is_signed ? MTLVertexFormatShortNormalized : MTLVertexFormatUShortNormalized) : (is_signed ? MTLVertexFormatShort : MTLVertexFormatUShort);
    case 0x0a: case 0x33:
        if (bgra && is_norm && !is_signed) return MTLVertexFormatUChar4Normalized_BGRA;
        return is_norm ? (is_signed ? MTLVertexFormatChar4Normalized : MTLVertexFormatUChar4Normalized) : (is_signed ? MTLVertexFormatChar4 : MTLVertexFormatUChar4);
    case 0x13: return is_norm ? (is_signed ? MTLVertexFormatChar3Normalized : MTLVertexFormatUChar3Normalized) : (is_signed ? MTLVertexFormatChar3 : MTLVertexFormatUChar3);
    case 0x18: return is_norm ? (is_signed ? MTLVertexFormatChar2Normalized : MTLVertexFormatUChar2Normalized) : (is_signed ? MTLVertexFormatChar2 : MTLVertexFormatUChar2);
    case 0x1d: case 0x34:
        return is_norm ? (is_signed ? MTLVertexFormatCharNormalized : MTLVertexFormatUCharNormalized) : (is_signed ? MTLVertexFormatChar : MTLVertexFormatUChar);
    case 0x30:
        return is_signed ? MTLVertexFormatInt1010102Normalized : MTLVertexFormatUInt1010102Normalized;
    case 0x31:
        return MTLVertexFormatFloatRG11B10;
    default:
        return std::nullopt;
    }
}

static NSString *const kClearMslSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct ClearOut { float4 pos [[position]]; };
vertex ClearOut clear_vs(uint vid [[vertex_id]]) {
    float2 p = float2((vid & 1u) ? 3.0f : -1.0f, (vid & 2u) ? 3.0f : -1.0f);
    return { float4(p, 0.0f, 1.0f) };
}
fragment float4 clear_fs(constant float4& color [[buffer(0)]]) {
    return color;
}
struct MslDrawState { float y_direction; float clip_y_scale; float z_scale; float z_bias; float4 render_area; };
struct GsVertex { float4 gl_Position; float4 attr[16]; };
struct GsPassOut {
    float4 gl_Position [[position]];
    float4 out_attr0 [[user(locn0)]]; float4 out_attr1 [[user(locn1)]];
    float4 out_attr2 [[user(locn2)]]; float4 out_attr3 [[user(locn3)]];
    float4 out_attr4 [[user(locn4)]]; float4 out_attr5 [[user(locn5)]];
    float4 out_attr6 [[user(locn6)]]; float4 out_attr7 [[user(locn7)]];
    float4 out_attr8 [[user(locn8)]]; float4 out_attr9 [[user(locn9)]];
    float4 out_attr10 [[user(locn10)]]; float4 out_attr11 [[user(locn11)]];
    float4 out_attr12 [[user(locn12)]]; float4 out_attr13 [[user(locn13)]];
    float4 out_attr14 [[user(locn14)]]; float4 out_attr15 [[user(locn15)]];
};
vertex GsPassOut gs_passthrough_vs(device const GsVertex* verts [[buffer(20)]],
                                   constant MslDrawState& msl_state [[buffer(11)]],
                                   uint vid [[vertex_id]]) {
    GsVertex v = verts[vid];
    GsPassOut o{};
    o.gl_Position = v.gl_Position;
    o.gl_Position.y *= msl_state.clip_y_scale;
    o.gl_Position.z = o.gl_Position.z * msl_state.z_scale + o.gl_Position.w * msl_state.z_bias;
    o.out_attr0 = v.attr[0]; o.out_attr1 = v.attr[1]; o.out_attr2 = v.attr[2]; o.out_attr3 = v.attr[3];
    o.out_attr4 = v.attr[4]; o.out_attr5 = v.attr[5]; o.out_attr6 = v.attr[6]; o.out_attr7 = v.attr[7];
    o.out_attr8 = v.attr[8]; o.out_attr9 = v.attr[9]; o.out_attr10 = v.attr[10]; o.out_attr11 = v.attr[11];
    o.out_attr12 = v.attr[12]; o.out_attr13 = v.attr[13]; o.out_attr14 = v.attr[14]; o.out_attr15 = v.attr[15];
    return o;
}
)";

struct GsVertexHost {
    float pos[4];
    float attr[16][4];
};
struct GsParamsHost {
    uint32_t prim_count;
    uint32_t verts_per_prim;
    uint32_t out_topo;
    uint32_t max_out_verts;
    uint32_t indexed;
    uint32_t base_vertex;
};
struct GsIndirectArgsHost {
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t vertex_start;
    uint32_t base_instance;
};

std::mutex g_shared_mutex;
id<MTLDevice> g_shared_device = nil;
id<MTLCommandQueue> g_shared_queue = nil;

class MetalRenderer final : public Renderer {
public:
    MetalRenderer(Core &core, id<MTLDevice> device, id<MTLCommandQueue> queue)
        : core_(core), device_([device retain]), queue_([queue retain]),
          pool_(device_), detiler_(core, device_, pool_)
    {
        @autoreleasepool {
            NSError *err = nil;
            clear_lib_ = [device_ newLibraryWithSource:kClearMslSource options:nil error:&err];
            if (clear_lib_) {
                clear_vs_ = [clear_lib_ newFunctionWithName:@"clear_vs"];
                clear_fs_ = [clear_lib_ newFunctionWithName:@"clear_fs"];
                gs_pass_vs_ = [clear_lib_ newFunctionWithName:@"gs_passthrough_vs"];
            }
            const uint32_t zeros[4] = {};
            zero_vbuf_ = [device_ newBufferWithBytes:zeros
                                              length:sizeof(zeros)
                                             options:MTLResourceStorageModeShared];
            const uint8_t dummy_px[4] = { 0, 0, 0, 255 };
            MTLTextureDescriptor *td2d =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                   width:1
                                                                  height:1
                                                               mipmapped:NO];
            td2d.storageMode = MTLStorageModeShared;
            td2d.usage = MTLTextureUsageShaderRead;
            dummy_tex_2d_ = [device_ newTextureWithDescriptor:td2d];
            [dummy_tex_2d_ replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                             mipmapLevel:0
                               withBytes:dummy_px
                             bytesPerRow:4];
            td2d.textureType = MTLTextureType2DArray;
            td2d.arrayLength = 1;
            dummy_tex_2d_array_ = [device_ newTextureWithDescriptor:td2d];
            [dummy_tex_2d_array_ replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                                   mipmapLevel:0
                                         slice:0
                                     withBytes:dummy_px
                                   bytesPerRow:4
                                 bytesPerImage:4];
            MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
            dummy_sampler_ = [device_ newSamplerStateWithDescriptor:sd];
            [sd release];
        }
    }

    ~MetalRenderer() override
    {
        std::lock_guard lock(command_mutex_);
        flush_cmd(true);
        for (auto &[key, state] : kernels_) {
            [state release];
        }
        for (auto &[tid, t] : targets_) {
            [t.texture release];
        }
        for (auto &[k, dt] : depth_targets_) {
            [dt.texture release];
        }
        for (auto &[k, ds] : depth_states_) {
            [ds release];
        }
        for (auto &[k, c] : textures_) {
            [c.view release];
            [c.texture release];
        }
        for (auto &[k, s] : samplers_) {
            [s release];
        }
        for (auto &[k, p] : pipelines_) {
            [p release];
        }
        for (auto &[k, p] : clear_pipelines_) {
            [p release];
        }
        for (auto &[k, m] : shader_modules_) {
            [m.vs release];
            [m.fs release];
            [m.gs_pso release];
            [m.vs_lib release];
            [m.fs_lib release];
            [m.gs_lib release];
        }
        [dummy_sampler_ release];
        [dummy_tex_2d_array_ release];
        [dummy_tex_2d_ release];
        [zero_vbuf_ release];
        [gs_pass_vs_ release];
        [clear_vs_ release];
        [clear_fs_ release];
        [clear_lib_ release];
        [queue_ release];
        [device_ release];
    }

    bool supports_target(uint32_t format) const override
    {
        std::lock_guard lock(command_mutex_);
        return render_target_format(format).has_value();
    }

    void upload_target(uint64_t target_id, uint32_t format, const Surface &surface,
                       const std::vector<uint8_t> *raw) override
    {
        std::lock_guard lock(command_mutex_);
        @autoreleasepool {
            const auto fmt = render_target_format(format);
            if (!fmt) {
                return;
            }
            const uint32_t w = surface.width, h = surface.height;
            Target &t = targets_[target_id];
            if (!t.texture || t.format != format || t.width != w || t.height != h) {
                [t.texture release];
                MTLTextureDescriptor *desc =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt->pixel_format
                                                                       width:w
                                                                      height:h
                                                                   mipmapped:NO];
                desc.storageMode = MTLStorageModePrivate;
                desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                             MTLTextureUsageShaderWrite;
                t.texture = [device_ newTextureWithDescriptor:desc];
                t.format = format;
                t.pixel_format = fmt->pixel_format;
                t.is_integer = fmt->is_integer;
                t.width = w;
                t.height = h;
            }
            if (raw && !raw->empty()) {
                UmaSlice raw_slice = pool_.stage_shared(raw->data(), raw->size());
                const uint32_t bpr = w * rt_format_bytes(format);
                const uint32_t bpi = bpr * h;
                id<MTLCommandBuffer> cmd = ensure_cmd();
                id<MTLBuffer> lin = detiler_.upload_to_texture(
                    cmd, surface, 1, raw_slice.buffer, raw_slice.offset, raw->size(), raw->size(),
                    t.texture, bpr, bpi);
                pending_bufs_.push_back(lin);
                pending_slices_.push_back(raw_slice);
                maybe_flush_batch();
            }
        }
    }

    bool read_target(uint64_t target_id, const Surface &surface, std::vector<uint8_t> &raw) override
    {
        std::lock_guard lock(command_mutex_);
        @autoreleasepool {
            auto it = targets_.find(target_id);
            if (it == targets_.end() || !it->second.texture) {
                return false;
            }
            const Target &t = it->second;
            const uint32_t bpr = t.width * rt_format_bytes(t.format);
            id<MTLBuffer> raw_buf = pool_.acquire_shared(raw.size());
            if (!surface.covers_all_bytes()) {
                std::memcpy([raw_buf contents], raw.data(), raw.size());
            }
            id<MTLCommandBuffer> cmd = ensure_cmd();
            id<MTLBuffer> lin = detiler_.read_from_texture(cmd, t.texture, surface, raw_buf, 0,
                                                           raw.size(), bpr);
            pending_bufs_.push_back(lin);
            flush_cmd(true);
            std::memcpy(raw.data(), [raw_buf contents], raw.size());
            pool_.recycle(raw_buf);
            return true;
        }
    }

    void clear_target(uint64_t target_id, const TargetClear &c) override
    {
        std::lock_guard lock(command_mutex_);
        @autoreleasepool {
            auto it = targets_.find(target_id);
            if (it == targets_.end() || !it->second.texture) {
                return;
            }
            const Target &t = it->second;
            const bool full = (c.x0 == 0 && c.y0 == 0 && c.x1 >= t.width && c.y1 >= t.height &&
                               (c.color_mask & 0xf) == 0xf);
            id<MTLCommandBuffer> cmd = ensure_cmd();
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = t.texture;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            if (full) {
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].clearColor =
                    MTLClearColorMake(c.color[0], c.color[1], c.color[2], c.color[3]);
                id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
                [enc endEncoding];
            } else {
                rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
                id<MTLRenderPipelineState> pso = get_clear_pipeline(t.pixel_format, c.color_mask);
                if (pso) {
                    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:pso];
                    const uint32_t sx = std::min(c.x0, t.width);
                    const uint32_t sy = std::min(c.y0, t.height);
                    const uint32_t sw = std::min(c.x1, t.width) - sx;
                    const uint32_t sh = std::min(c.y1, t.height) - sy;
                    if (sw > 0 && sh > 0) {
                        [enc setScissorRect:{ sx, sy, sw, sh }];
                        [enc setFragmentBytes:c.color length:sizeof(c.color) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [enc endEncoding];
                }
            }
            maybe_flush_batch();
        }
    }

    bool supports_depth_clear() const override { return true; }

    bool clear_depth_target(const DepthClear &c) override
    {
        std::lock_guard lock(command_mutex_);
        @autoreleasepool {
            DepthTarget *dt = get_depth_target(c.key, c.width, c.height, c.format);
            if (!dt || !dt->texture) {
                return false;
            }
            id<MTLCommandBuffer> cmd = ensure_cmd();
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            if (dt->has_depth) {
                rpd.depthAttachment.texture = dt->texture;
                rpd.depthAttachment.loadAction =
                    c.clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                rpd.depthAttachment.clearDepth = c.depth;
            }
            if (dt->has_stencil) {
                rpd.stencilAttachment.texture = dt->texture;
                rpd.stencilAttachment.loadAction =
                    c.clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.stencilAttachment.storeAction = MTLStoreActionStore;
                rpd.stencilAttachment.clearStencil = c.stencil;
            }
            id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
            [enc endEncoding];
            maybe_flush_batch();
            return true;
        }
    }

    void drop_target(uint64_t target_id) override
    {
        std::lock_guard lock(command_mutex_);
        auto it = targets_.find(target_id);
        if (it != targets_.end()) {
            flush_cmd(true);
            [it->second.texture release];
            targets_.erase(it);
        }
    }

    void flush() override
    {
        std::lock_guard lock(command_mutex_);
        flush_cmd(true);
    }

    bool has_texture(uint64_t key, uint64_t seq) const override
    {
        std::lock_guard lock(command_mutex_);
        auto it = textures_.find(key);
        return it != textures_.end() && it->second.seq >= seq;
    }

    bool dispatch(ComputeInput &in) override
    {
        std::lock_guard lock(command_mutex_);
        @autoreleasepool {
            using namespace Shader::Backend::MSL;
            if (!in.pipeline || in.uniform_buffers.size() > kStorageBufferBase ||
                in.storage_buffers.size() > kScratchIndex - kStorageBufferBase) {
                return false;
            }
            const auto &pipeline = *in.pipeline;
            auto [it, fresh] = kernels_.try_emplace(pipeline.id, nil);
            if (fresh) {
                NSError *error = nil;
                NSString *source = [NSString stringWithUTF8String:pipeline.glsl.c_str()];
                id<MTLLibrary> lib = [device_ newLibraryWithSource:source options:nil error:&error];
                id<MTLFunction> fn = [lib newFunctionWithName:@"main0"];
                if (fn) {
                    it->second = [device_ newComputePipelineStateWithFunction:fn error:&error];
                }
                [fn release];
                [lib release];
                if (!it->second) {
                    core_.log_once("gpu: metal: compute compile failed %" PRIx64 ": %s",
                                   pipeline.id, error ? error.localizedDescription.UTF8String : "no main0");
                }
            }
            id<MTLComputePipelineState> state = it->second;
            const auto &wg = pipeline.workgroup;
            if (!state || uint64_t(wg[0]) * wg[1] * wg[2] > state.maxTotalThreadsPerThreadgroup ||
                state.staticThreadgroupMemoryLength > device_.maxThreadgroupMemoryLength) {
                return false;
            }
            if (!in.grid[0] || !in.grid[1] || !in.grid[2]) {
                return true;
            }
            id<MTLBuffer> scratch = nil;
            if (pipeline.scratch_per_group) {
                NSUInteger bytes = pipeline.scratch_per_group;
                for (uint32_t dim : in.grid) {
                    if (bytes > device_.maxBufferLength / dim) {
                        return false;
                    }
                    bytes *= dim;
                }
                scratch = [device_ newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
                if (!scratch) {
                    return false;
                }
            }
            // Complete prior draws before exposing compute writes to guest memory.
            flush_cmd(true);
            id<MTLCommandBuffer> cmd = [queue_ commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
            [enc setComputePipelineState:state];
            if (scratch) {
                [enc setBuffer:scratch offset:0 atIndex:kScratchIndex];
                [scratch release]; // retained by the command buffer
            }
            std::vector<id<MTLBuffer>> storage;
            for (size_t i = 0; i < in.uniform_buffers.size(); ++i) {
                const auto &bytes = in.uniform_buffers[i];
                auto slice = pool_.stage_shared(bytes.data(), bytes.size());
                [enc setBuffer:slice.buffer offset:slice.offset atIndex:kUniformBufferBase + i];
                pending_slices_.push_back(slice);
            }
            for (size_t i = 0; i < in.storage_buffers.size(); ++i) {
                const auto &bytes = in.storage_buffers[i].data;
                id<MTLBuffer> buf = pool_.acquire_shared(std::max<size_t>(4, bytes.size()));
                if (!bytes.empty()) {
                    std::memcpy(buf.contents, bytes.data(), bytes.size());
                } else {
                    std::memset(buf.contents, 0, 4);
                }
                storage.push_back(buf);
                [enc setBuffer:buf offset:0 atIndex:kStorageBufferBase + i];
            }
            [enc dispatchThreadgroups:MTLSizeMake(in.grid[0], in.grid[1], in.grid[2])
                 threadsPerThreadgroup:MTLSizeMake(wg[0], wg[1], wg[2])];
            [enc endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            const bool ok = cmd.status == MTLCommandBufferStatusCompleted;
            for (size_t i = 0; i < storage.size(); ++i) {
                auto &b = in.storage_buffers[i];
                if (ok && b.written && !b.data.empty()) {
                    std::memcpy(b.data.data(), [storage[i] contents], b.data.size());
                }
                pool_.recycle(storage[i]);
            }
            for (auto &slice : pending_slices_) {
                pool_.release_slice(slice);
            }
            pending_slices_.clear();
            if (!ok) {
                core_.log_once("gpu: metal: dispatch failed %" PRIx64 ": %s", pipeline.id,
                               cmd.error.localizedDescription.UTF8String);
            } else if (std::getenv("T239_GPU_STATS")) {
                core_.log_once("gpu: metal: completed compute kernel %" PRIx64, pipeline.id);
            }
            return ok;
        }
    }

    bool draw(DrawInput &in) override
    {
        std::lock_guard lock(command_mutex_);
        @autoreleasepool {
            const auto prim = primitive_mode(in.call.topology);
            if (!prim) {
                core_.log_once("gpu: metal: unimplemented: topology %u",
                               uint32_t(in.call.topology));
                return false;
            }
            if (!in.pipeline || !in.pipeline->present[0] || !in.pipeline->present[4]) {
                return false;
            }
            const ShaderModule *mod = get_shader_module(*in.pipeline);
            if (!mod || !mod->vs || !mod->fs) {
                return false;
            }

            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            MTLRenderPassDescriptor *cap_rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            bool any_target = false;
            MTLPixelFormat rt_formats[kNumRenderTargets] = {};
            uint32_t target_width = 1, target_height = 1;
            for (uint32_t i = 0; i < kNumRenderTargets; i++) {
                auto it = in.targets[i].id ? targets_.find(in.targets[i].id) : targets_.end();
                if (it == targets_.end() || !it->second.texture) {
                    rt_formats[i] = MTLPixelFormatInvalid;
                    continue;
                }
                rpd.colorAttachments[i].texture = it->second.texture;
                rpd.colorAttachments[i].loadAction = MTLLoadActionLoad;
                rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
                cap_rpd.colorAttachments[i].texture = it->second.texture;
                cap_rpd.colorAttachments[i].loadAction = MTLLoadActionLoad;
                cap_rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
                rt_formats[i] = it->second.pixel_format;
                if (!any_target) {
                    target_width = it->second.width;
                    target_height = it->second.height;
                }
                any_target = true;
            }

            MTLPixelFormat depth_fmt = MTLPixelFormatInvalid;
            MTLPixelFormat stencil_fmt = MTLPixelFormatInvalid;
            bool has_depth = false, has_stencil = false;
            if (in.depth_target.key) {
                DepthTarget *dt = get_depth_target(in.depth_target.key, in.depth_target.width,
                                                   in.depth_target.height, in.depth_target.format);
                if (dt && dt->texture &&
                    (!any_target || (dt->width >= target_width && dt->height >= target_height))) {
                    if (!any_target) {
                        target_width = dt->width;
                        target_height = dt->height;
                    }
                    if (dt->has_depth) {
                        rpd.depthAttachment.texture = dt->texture;
                        rpd.depthAttachment.loadAction = MTLLoadActionLoad;
                        rpd.depthAttachment.storeAction = MTLStoreActionStore;
                        depth_fmt = dt->pixel_format;
                        has_depth = true;
                    }
                    if (dt->has_stencil) {
                        rpd.stencilAttachment.texture = dt->texture;
                        rpd.stencilAttachment.loadAction = MTLLoadActionLoad;
                        rpd.stencilAttachment.storeAction = MTLStoreActionStore;
                        stencil_fmt = dt->pixel_format;
                        has_stencil = true;
                    }
                }
            }
            if (!any_target && !has_depth && !has_stencil) {
                return false;
            }

            /* Build vertex descriptor & stage vertex buffers. */
            int binding_of[kNumVertexStreams];
            std::fill(std::begin(binding_of), std::end(binding_of), -1);
            uint32_t next_binding = 0;
            MTLVertexDescriptor *vdesc = [MTLVertexDescriptor vertexDescriptor];
            uint64_t vdesc_hash = 0xcbf29ce484222325ull;
            std::vector<UmaSlice> vertex_slices;

            for (uint32_t i = 0; i < 32; i++) {
                const uint32_t format = in.regs[kVertexAttribFormat0 + i];
                const uint32_t stream = format & 0x1f;
                const auto vf = vertex_format(format);
                const bool used = !(format & (1u << 6)) && vf && in.streams[stream].enabled;
                if (!used) {
                    continue;
                }
                if (binding_of[stream] < 0) {
                    if (next_binding >= Shader::Backend::MSL::kMaxVertexBuffers) {
                        continue;
                    }
                    const VertexStreamData &d = in.streams[stream];
                    const uint32_t b = next_binding++;
                    binding_of[stream] = int(b);
                    const uint32_t buf_idx = Shader::Backend::MSL::kVertexBufferBase + b;
                    if (d.stride == 0) {
                        vdesc.layouts[buf_idx].stride =
                            std::min<uint32_t>(std::max<uint32_t>(uint32_t(d.data.size()), 16u), 2048u);
                        vdesc.layouts[buf_idx].stepFunction = MTLVertexStepFunctionConstant;
                        vdesc.layouts[buf_idx].stepRate = 0;
                    } else {
                        vdesc.layouts[buf_idx].stride = d.stride;
                        vdesc.layouts[buf_idx].stepFunction =
                            d.divisor ? MTLVertexStepFunctionPerInstance
                                      : MTLVertexStepFunctionPerVertex;
                        vdesc.layouts[buf_idx].stepRate = d.divisor ? d.divisor : 1;
                    }
                    vertex_slices.push_back(pool_.stage_shared(d.data.data(), d.data.size()));
                    const uint32_t lh[3] = { buf_idx, d.stride, d.divisor };
                    vdesc_hash = hash_bytes(lh, sizeof(lh), vdesc_hash);
                }
                const uint32_t offset = (format >> 7) & 0x3fff;
                const uint32_t buf_idx = Shader::Backend::MSL::kVertexBufferBase + binding_of[stream];
                vdesc.attributes[i].format = *vf;
                vdesc.attributes[i].offset = offset;
                vdesc.attributes[i].bufferIndex = buf_idx;
                const uint32_t ah[3] = { i, uint32_t(*vf), (buf_idx << 16) | offset };
                vdesc_hash = hash_bytes(ah, sizeof(ah), vdesc_hash);
            }

            /* Satisfy any vertex shader attributes not bound by guest streams with constant zeros. */
            constexpr uint32_t kZeroVbufSlot = 30;
            bool need_zero_vbuf = false;
            for (uint32_t i = 0; i < 32; i++) {
                if (in.pipeline->info[0].loads.Generic(i) &&
                    vdesc.attributes[i].format == MTLVertexFormatInvalid) {
                    vdesc.attributes[i].format = MTLVertexFormatFloat4;
                    vdesc.attributes[i].offset = 0;
                    vdesc.attributes[i].bufferIndex = kZeroVbufSlot;
                    const uint32_t ah[3] = { i, uint32_t(MTLVertexFormatFloat4), kZeroVbufSlot << 16 };
                    vdesc_hash = hash_bytes(ah, sizeof(ah), vdesc_hash);
                    need_zero_vbuf = true;
                }
            }
            if (need_zero_vbuf) {
                vdesc.layouts[kZeroVbufSlot].stride = 16;
                vdesc.layouts[kZeroVbufSlot].stepFunction = MTLVertexStepFunctionConstant;
                vdesc.layouts[kZeroVbufSlot].stepRate = 0;
            }

            const bool has_gs = in.pipeline->present[3] && mod->gs_pso != nil && gs_pass_vs_ != nil;
            id<MTLRenderPipelineState> pso = has_gs
                ? get_render_pipeline(*in.pipeline, gs_pass_vs_, mod->fs, nil, 0, rt_formats,
                                      depth_fmt, stencil_fmt, in.regs, true)
                : get_render_pipeline(*in.pipeline, mod->vs, mod->fs, vdesc, vdesc_hash, rt_formats,
                                      depth_fmt, stencil_fmt, in.regs, true);
            id<MTLRenderPipelineState> vs_cap_pso = has_gs
                ? get_render_pipeline(*in.pipeline, mod->vs, nil, vdesc, vdesc_hash, rt_formats,
                                      MTLPixelFormatInvalid, MTLPixelFormatInvalid, in.regs, false)
                : nil;
            if (!pso || (has_gs && !vs_cap_pso)) {
                for (auto &s : vertex_slices) pool_.release_slice(s);
                return false;
            }

            id<MTLCommandBuffer> cmd = ensure_cmd();

            /* Upload any new/updated textures first in the same command buffer. */
            for (const TextureData &t : in.textures) {
                if (t.key && !t.data.empty()) {
                    upload_texture(cmd, t, pending_bufs_, pending_slices_);
                }
            }

            /* Prepare per-stage UBO slices (VertexB=0, Geometry=3, Fragment=4). */
            std::vector<UmaSlice> ubo_slices;
            size_t ubo_cursor = 0;
            const size_t vs_ubos = in.pipeline->info[0].constant_buffer_descriptors.size();
            const size_t gs_ubos = has_gs ? in.pipeline->info[3].constant_buffer_descriptors.size() : 0;
            const size_t fs_ubos = in.pipeline->info[4].constant_buffer_descriptors.size();
            std::vector<UmaSlice> vs_ubo_list, gs_ubo_list, fs_ubo_list;
            auto stage_ubos = [&](size_t count, std::vector<UmaSlice> &dst) {
                for (size_t i = 0; i < count && ubo_cursor < in.uniform_buffers.size(); i++, ubo_cursor++) {
                    const auto &u = in.uniform_buffers[ubo_cursor];
                    UmaSlice sl = pool_.stage_shared(u.data(), u.size());
                    dst.push_back(sl);
                    ubo_slices.push_back(sl);
                }
            };
            stage_ubos(vs_ubos, vs_ubo_list);
            stage_ubos(gs_ubos, gs_ubo_list);
            stage_ubos(fs_ubos, fs_ubo_list);

            MslDrawState dstate{};
            const float scale_y = reg_float(in.regs, kViewportTransform0 + 1);
            const bool lower_left = in.regs[kWindowOrigin] & 1;
            const bool flip_y = (scale_y < 0.0f) != lower_left;
            const bool zero_to_one = in.regs[kDepthMode] == 1;
            dstate.y_direction = flip_y ? -1.0f : 1.0f;
            dstate.clip_y_scale = flip_y ? 1.0f : -1.0f;
            dstate.z_scale = zero_to_one ? 1.0f : 0.5f;
            dstate.z_bias = zero_to_one ? 0.0f : 0.5f;
            dstate.render_area[0] = float(target_width);
            dstate.render_area[1] = float(target_height);

            /* Prepare per-stage SSBOs. */
            std::vector<id<MTLBuffer>> ssbo_bufs;
            size_t ssbo_cursor = 0;
            const size_t vs_ssbos = in.pipeline->info[0].storage_buffers_descriptors.size();
            const size_t gs_ssbos = has_gs ? in.pipeline->info[3].storage_buffers_descriptors.size() : 0;
            const size_t fs_ssbos = in.pipeline->info[4].storage_buffers_descriptors.size();
            std::vector<id<MTLBuffer>> vs_ssbo_list, gs_ssbo_list, fs_ssbo_list;
            bool need_wait = false;
            auto stage_ssbos = [&](size_t count, std::vector<id<MTLBuffer>> &dst) {
                for (size_t i = 0; i < count && ssbo_cursor < in.storage_buffers.size(); i++, ssbo_cursor++) {
                    const auto &b = in.storage_buffers[ssbo_cursor];
                    id<MTLBuffer> buf = pool_.acquire_shared(b.data.size());
                    std::memcpy([buf contents], b.data.data(), b.data.size());
                    dst.push_back(buf);
                    ssbo_bufs.push_back(buf);
                    need_wait |= b.written;
                }
            };
            stage_ssbos(vs_ssbos, vs_ssbo_list);
            stage_ssbos(gs_ssbos, gs_ssbo_list);
            stage_ssbos(fs_ssbos, fs_ssbo_list);

            const DrawCall &call = in.call;
            UmaSlice idx_slice{};
            MTLIndexType itype = MTLIndexTypeUInt32;
            std::vector<uint32_t> gs_idx_u32;
            uint32_t max_vid = call.first + call.count;
            if (call.indexed) {
                if (call.index_format == kIndexU8) {
                    std::vector<uint16_t> expanded(in.indices.size());
                    gs_idx_u32.resize(in.indices.size());
                    max_vid = 0;
                    for (size_t k = 0; k < in.indices.size(); k++) {
                        expanded[k] = in.indices[k];
                        gs_idx_u32[k] = in.indices[k];
                        max_vid = std::max<uint32_t>(max_vid, in.indices[k] + call.base_vertex + 1);
                    }
                    idx_slice = pool_.stage_shared(expanded.data(), expanded.size() * 2);
                    itype = MTLIndexTypeUInt16;
                } else if (call.index_format == kIndexU16) {
                    idx_slice = pool_.stage_shared(in.indices.data(), in.indices.size());
                    itype = MTLIndexTypeUInt16;
                    if (has_gs) {
                        const size_t n = in.indices.size() / 2;
                        const auto *p16 = reinterpret_cast<const uint16_t *>(in.indices.data());
                        gs_idx_u32.resize(n);
                        max_vid = 0;
                        for (size_t k = 0; k < n; k++) {
                            gs_idx_u32[k] = p16[k];
                            max_vid = std::max<uint32_t>(max_vid, p16[k] + call.base_vertex + 1);
                        }
                    }
                } else {
                    idx_slice = pool_.stage_shared(in.indices.data(), in.indices.size());
                    itype = MTLIndexTypeUInt32;
                    if (has_gs) {
                        const size_t n = in.indices.size() / 4;
                        const auto *p32 = reinterpret_cast<const uint32_t *>(in.indices.data());
                        gs_idx_u32.assign(p32, p32 + n);
                        max_vid = 0;
                        for (size_t k = 0; k < n; k++) {
                            max_vid = std::max<uint32_t>(max_vid, p32[k] + call.base_vertex + 1);
                        }
                    }
                }
            }

            auto count_stage_tex = [](const Shader::Info &si) {
                size_t n = 0;
                for (const auto &d : si.texture_buffer_descriptors) n += d.count;
                for (const auto &d : si.texture_descriptors) n += d.count;
                return n;
            };
            const size_t vs_tex_count = count_stage_tex(in.pipeline->info[0]);
            const size_t gs_tex_count = has_gs ? count_stage_tex(in.pipeline->info[3]) : 0;

            if (has_gs) {
                /* 3-stage Metal GS emulation: VS capture -> GS compute -> Indirect render. */
                const uint32_t verts_per_prim =
                    (call.topology == Topology::Points) ? 1u :
                    (call.topology == Topology::Lines || call.topology == Topology::LineStrip) ? 2u : 3u;
                const uint32_t prim_count = call.count / verts_per_prim;
                if (prim_count == 0) {
                    if (idx_slice.buffer) pool_.release_slice(idx_slice);
                    for (auto &s : ubo_slices) pool_.release_slice(s);
                    for (auto &s : vertex_slices) pool_.release_slice(s);
                    for (id<MTLBuffer> b : ssbo_bufs) pool_.recycle(b);
                    return true;
                }
                const uint32_t max_gs_in = std::max<uint32_t>(max_vid, 1);
                const uint32_t max_out_per_prim = std::max<uint32_t>(in.pipeline->gs_output_vertices, 4) * 3;
                const uint32_t max_out_verts = std::min<uint32_t>(prim_count * max_out_per_prim, 65536u);

                id<MTLBuffer> gs_in_buf = pool_.acquire_shared(size_t(max_gs_in) * sizeof(GsVertexHost));
                id<MTLBuffer> gs_out_buf = pool_.acquire_shared(size_t(max_out_verts) * sizeof(GsVertexHost));
                id<MTLBuffer> gs_ind_buf = pool_.acquire_shared(sizeof(GsIndirectArgsHost));
                GsIndirectArgsHost init_ind{ 0, 1, 0, 0 };
                std::memcpy([gs_ind_buf contents], &init_ind, sizeof(init_ind));

                id<MTLBuffer> gs_idx_buf = pool_.acquire_shared(std::max<size_t>(gs_idx_u32.size() * 4, 16));
                if (!gs_idx_u32.empty()) {
                    std::memcpy([gs_idx_buf contents], gs_idx_u32.data(), gs_idx_u32.size() * 4);
                }

                /* Pass 1: Vertex capture (rasterizationEnabled = NO). */
                id<MTLRenderCommandEncoder> cap = [cmd renderCommandEncoderWithDescriptor:cap_rpd];
                [cap setRenderPipelineState:vs_cap_pso];
                for (size_t b = 0; b < vertex_slices.size(); b++) {
                    if (vertex_slices[b].buffer) {
                        [cap setVertexBuffer:vertex_slices[b].buffer offset:vertex_slices[b].offset
                                     atIndex:Shader::Backend::MSL::kVertexBufferBase + b];
                    }
                }
                if (need_zero_vbuf) {
                    [cap setVertexBuffer:zero_vbuf_ offset:0 atIndex:kZeroVbufSlot];
                }
                for (size_t i = 0; i < vs_ubo_list.size(); i++) {
                    if (vs_ubo_list[i].buffer) {
                        [cap setVertexBuffer:vs_ubo_list[i].buffer offset:vs_ubo_list[i].offset
                                     atIndex:Shader::Backend::MSL::kUniformBufferBase + i];
                    }
                }
                [cap setVertexBytes:&dstate length:sizeof(dstate) atIndex:Shader::Backend::MSL::kStateBufferIndex];
                for (size_t i = 0; i < vs_ssbo_list.size(); i++) {
                    [cap setVertexBuffer:vs_ssbo_list[i] offset:0 atIndex:Shader::Backend::MSL::kStorageBufferBase + i];
                }
                [cap setVertexBuffer:gs_in_buf offset:0 atIndex:Shader::Backend::MSL::kGsCaptureBufferIndex];
                for (const TextureData &t : in.textures) {
                    if (t.unit < vs_tex_count) {
                        id<MTLTexture> tex = t.array ? dummy_tex_2d_array_ : dummy_tex_2d_;
                        id<MTLSamplerState> samp = dummy_sampler_;
                        if (t.key) {
                            auto it = textures_.find(t.key);
                            if (it != textures_.end()) {
                                tex = it->second.view ? it->second.view : it->second.texture;
                                samp = get_sampler(t.tsc);
                            }
                        }
                        [cap setVertexTexture:tex atIndex:t.unit];
                        [cap setVertexSamplerState:samp atIndex:t.unit & 15u];
                    }
                }
                if (call.indexed && idx_slice.buffer) {
                    [cap drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:call.count
                                     indexType:itype indexBuffer:idx_slice.buffer
                             indexBufferOffset:idx_slice.offset instanceCount:1
                                    baseVertex:call.base_vertex baseInstance:call.base_instance];
                } else {
                    [cap drawPrimitives:MTLPrimitiveTypePoint vertexStart:call.first vertexCount:call.count];
                }
                [cap endEncoding];

                /* Pass 2: Geometry Shader compute kernel. */
                GsParamsHost gsp{};
                gsp.prim_count = prim_count;
                gsp.verts_per_prim = verts_per_prim;
                const auto out_topo = in.pipeline->gs_output_topology;
                gsp.out_topo = (out_topo == Shader::OutputTopology::PointList) ? 0u :
                               (out_topo == Shader::OutputTopology::LineStrip) ? 1u : 2u;
                gsp.max_out_verts = max_out_verts;
                gsp.indexed = call.indexed ? 1u : 0u;
                gsp.base_vertex = call.base_vertex;

                id<MTLComputeCommandEncoder> comp = [cmd computeCommandEncoder];
                [comp setComputePipelineState:mod->gs_pso];
                for (size_t i = 0; i < gs_ubo_list.size(); i++) {
                    if (gs_ubo_list[i].buffer) {
                        [comp setBuffer:gs_ubo_list[i].buffer offset:gs_ubo_list[i].offset
                                atIndex:Shader::Backend::MSL::kUniformBufferBase + i];
                    }
                }
                for (size_t i = 0; i < gs_ssbo_list.size(); i++) {
                    [comp setBuffer:gs_ssbo_list[i] offset:0 atIndex:Shader::Backend::MSL::kStorageBufferBase + i];
                }
                [comp setBuffer:gs_in_buf offset:0 atIndex:20];
                [comp setBuffer:gs_out_buf offset:0 atIndex:21];
                [comp setBuffer:gs_ind_buf offset:0 atIndex:22];
                [comp setBytes:&gsp length:sizeof(gsp) atIndex:23];
                [comp setBuffer:gs_idx_buf offset:0 atIndex:24];
                for (const TextureData &t : in.textures) {
                    if (t.unit >= vs_tex_count && t.unit < vs_tex_count + gs_tex_count) {
                        id<MTLTexture> tex = t.array ? dummy_tex_2d_array_ : dummy_tex_2d_;
                        id<MTLSamplerState> samp = dummy_sampler_;
                        if (t.key) {
                            auto it = textures_.find(t.key);
                            if (it != textures_.end()) {
                                tex = it->second.view ? it->second.view : it->second.texture;
                                samp = get_sampler(t.tsc);
                            }
                        }
                        const uint32_t gu = t.unit - uint32_t(vs_tex_count);
                        [comp setTexture:tex atIndex:gu];
                        [comp setSamplerState:samp atIndex:gu & 15u];
                    }
                }
                const NSUInteger tg = std::min<NSUInteger>(mod->gs_pso.maxTotalThreadsPerThreadgroup, 64);
                [comp dispatchThreads:MTLSizeMake(prim_count, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
                [comp endEncoding];

                /* Pass 3: Render pass with passthrough VS + Fragment shader via indirect draw. */
                id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                apply_dynamic_state(enc, in.regs, target_width, target_height, has_depth, has_stencil);
                [enc setVertexBuffer:gs_out_buf offset:0 atIndex:20];
                [enc setVertexBytes:&dstate length:sizeof(dstate) atIndex:Shader::Backend::MSL::kStateBufferIndex];
                for (size_t i = 0; i < fs_ubo_list.size(); i++) {
                    if (fs_ubo_list[i].buffer) {
                        [enc setFragmentBuffer:fs_ubo_list[i].buffer offset:fs_ubo_list[i].offset
                                       atIndex:Shader::Backend::MSL::kUniformBufferBase + i];
                    }
                }
                [enc setFragmentBytes:&dstate length:sizeof(dstate) atIndex:Shader::Backend::MSL::kStateBufferIndex];
                for (size_t i = 0; i < fs_ssbo_list.size(); i++) {
                    [enc setFragmentBuffer:fs_ssbo_list[i] offset:0 atIndex:Shader::Backend::MSL::kStorageBufferBase + i];
                }
                for (const TextureData &t : in.textures) {
                    if (t.unit >= vs_tex_count + gs_tex_count) {
                        id<MTLTexture> tex = t.array ? dummy_tex_2d_array_ : dummy_tex_2d_;
                        id<MTLSamplerState> samp = dummy_sampler_;
                        if (t.key) {
                            auto it = textures_.find(t.key);
                            if (it != textures_.end()) {
                                tex = it->second.view ? it->second.view : it->second.texture;
                                samp = get_sampler(t.tsc);
                            }
                        }
                        const uint32_t fu = t.unit - uint32_t(vs_tex_count + gs_tex_count);
                        [enc setFragmentTexture:tex atIndex:fu];
                        [enc setFragmentSamplerState:samp atIndex:fu & 15u];
                    }
                }
                const MTLPrimitiveType out_prim =
                    gsp.out_topo == 0u ? MTLPrimitiveTypePoint :
                    gsp.out_topo == 1u ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle;
                [enc drawPrimitives:out_prim indirectBuffer:gs_ind_buf indirectBufferOffset:0];
                [enc endEncoding];

                pending_bufs_.push_back(gs_in_buf);
                pending_bufs_.push_back(gs_out_buf);
                pending_bufs_.push_back(gs_ind_buf);
                pending_bufs_.push_back(gs_idx_buf);
            } else {
                id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                apply_dynamic_state(enc, in.regs, target_width, target_height, has_depth, has_stencil);

                for (size_t b = 0; b < vertex_slices.size(); b++) {
                    if (vertex_slices[b].buffer) {
                        [enc setVertexBuffer:vertex_slices[b].buffer
                                      offset:vertex_slices[b].offset
                                     atIndex:Shader::Backend::MSL::kVertexBufferBase + b];
                    }
                }
                if (need_zero_vbuf) {
                    [enc setVertexBuffer:zero_vbuf_ offset:0 atIndex:kZeroVbufSlot];
                }
                for (size_t i = 0; i < vs_ubo_list.size(); i++) {
                    if (vs_ubo_list[i].buffer) {
                        [enc setVertexBuffer:vs_ubo_list[i].buffer
                                      offset:vs_ubo_list[i].offset
                                     atIndex:Shader::Backend::MSL::kUniformBufferBase + i];
                    }
                }
                for (size_t i = 0; i < fs_ubo_list.size(); i++) {
                    if (fs_ubo_list[i].buffer) {
                        [enc setFragmentBuffer:fs_ubo_list[i].buffer
                                        offset:fs_ubo_list[i].offset
                                       atIndex:Shader::Backend::MSL::kUniformBufferBase + i];
                    }
                }
                [enc setVertexBytes:&dstate length:sizeof(dstate) atIndex:Shader::Backend::MSL::kStateBufferIndex];
                [enc setFragmentBytes:&dstate length:sizeof(dstate) atIndex:Shader::Backend::MSL::kStateBufferIndex];

                for (size_t i = 0; i < vs_ssbo_list.size(); i++) {
                    [enc setVertexBuffer:vs_ssbo_list[i] offset:0 atIndex:Shader::Backend::MSL::kStorageBufferBase + i];
                }
                for (size_t i = 0; i < fs_ssbo_list.size(); i++) {
                    [enc setFragmentBuffer:fs_ssbo_list[i] offset:0 atIndex:Shader::Backend::MSL::kStorageBufferBase + i];
                }

                for (const TextureData &t : in.textures) {
                    id<MTLTexture> tex = t.array ? dummy_tex_2d_array_ : dummy_tex_2d_;
                    id<MTLSamplerState> samp = dummy_sampler_;
                    if (t.key) {
                        auto it = textures_.find(t.key);
                        if (it != textures_.end()) {
                            tex = it->second.view ? it->second.view : it->second.texture;
                            samp = get_sampler(t.tsc);
                        }
                    }
                    if (t.unit < vs_tex_count) {
                        [enc setVertexTexture:tex atIndex:t.unit];
                        [enc setVertexSamplerState:samp atIndex:t.unit & 15u];
                    } else {
                        const uint32_t fs_unit = t.unit - uint32_t(vs_tex_count);
                        [enc setFragmentTexture:tex atIndex:fs_unit];
                        [enc setFragmentSamplerState:samp atIndex:fs_unit & 15u];
                    }
                }

                const bool expand_fan = (call.topology == Topology::TriangleFan ||
                                         call.topology == Topology::Polygon);
                const bool expand_quads = (call.topology == Topology::Quads);
                const bool expand_loop = (call.topology == Topology::LineLoop);
                if ((expand_fan || expand_quads || expand_loop) && call.count > 0) {
                    /* Expand unsupported Metal topologies into triangles/line strips via index buffer. */
                    std::vector<uint32_t> src_idx(call.count);
                    if (call.indexed) {
                        if (call.index_format == kIndexU8) {
                            for (uint32_t k = 0; k < call.count && k < in.indices.size(); k++)
                                src_idx[k] = in.indices[k];
                        } else if (call.index_format == kIndexU16) {
                            const auto *p = reinterpret_cast<const uint16_t *>(in.indices.data());
                            for (uint32_t k = 0; k < call.count && k < in.indices.size() / 2; k++)
                                src_idx[k] = p[k];
                        } else {
                            const auto *p = reinterpret_cast<const uint32_t *>(in.indices.data());
                            for (uint32_t k = 0; k < call.count && k < in.indices.size() / 4; k++)
                                src_idx[k] = p[k];
                        }
                    } else {
                        for (uint32_t k = 0; k < call.count; k++) src_idx[k] = call.first + k;
                    }
                    std::vector<uint32_t> out_idx;
                    if (expand_fan && call.count >= 3) {
                        out_idx.reserve((call.count - 2) * 3);
                        for (uint32_t k = 1; k + 1 < call.count; k++) {
                            out_idx.push_back(src_idx[0]);
                            out_idx.push_back(src_idx[k]);
                            out_idx.push_back(src_idx[k + 1]);
                        }
                    } else if (expand_quads && call.count >= 4) {
                        out_idx.reserve((call.count / 4) * 6);
                        for (uint32_t k = 0; k + 3 < call.count; k += 4) {
                            out_idx.push_back(src_idx[k]);
                            out_idx.push_back(src_idx[k + 1]);
                            out_idx.push_back(src_idx[k + 2]);
                            out_idx.push_back(src_idx[k]);
                            out_idx.push_back(src_idx[k + 2]);
                            out_idx.push_back(src_idx[k + 3]);
                        }
                    } else if (expand_loop && call.count >= 2) {
                        out_idx = src_idx;
                        out_idx.push_back(src_idx[0]);
                    }
                    if (!out_idx.empty()) {
                        UmaSlice exp_slice = pool_.stage_shared(out_idx.data(), out_idx.size() * 4);
                        [enc drawIndexedPrimitives:*prim
                                        indexCount:out_idx.size()
                                         indexType:MTLIndexTypeUInt32
                                       indexBuffer:exp_slice.buffer
                                 indexBufferOffset:exp_slice.offset
                                     instanceCount:call.instance_count
                                        baseVertex:call.indexed ? call.base_vertex : 0
                                      baseInstance:call.base_instance];
                        pending_slices_.push_back(exp_slice);
                    }
                } else if (call.indexed) {
                    if (idx_slice.buffer) {
                        [enc drawIndexedPrimitives:*prim
                                        indexCount:call.count
                                         indexType:itype
                                       indexBuffer:idx_slice.buffer
                                 indexBufferOffset:idx_slice.offset
                                     instanceCount:call.instance_count
                                        baseVertex:call.base_vertex
                                      baseInstance:call.base_instance];
                    }
                } else {
                    [enc drawPrimitives:*prim
                            vertexStart:call.first
                            vertexCount:call.count
                          instanceCount:call.instance_count
                           baseInstance:call.base_instance];
                }
                [enc endEncoding];
            }
            if (idx_slice.buffer) pending_slices_.push_back(idx_slice);
            for (auto &s : ubo_slices) pending_slices_.push_back(s);
            for (auto &s : vertex_slices) pending_slices_.push_back(s);

            if (need_wait) {
                flush_cmd(true);
                for (size_t i = 0; i < ssbo_bufs.size() && i < in.storage_buffers.size(); i++) {
                    if (in.storage_buffers[i].written) {
                        std::memcpy(in.storage_buffers[i].data.data(), [ssbo_bufs[i] contents],
                                    in.storage_buffers[i].data.size());
                    }
                    pool_.recycle(ssbo_bufs[i]);
                }
            } else {
                for (id<MTLBuffer> b : ssbo_bufs) pending_bufs_.push_back(b);
                maybe_flush_batch();
            }
            evict_textures(in);
            return true;
        }
    }

private:
    struct ShaderModule {
        id<MTLLibrary> vs_lib = nil;
        id<MTLLibrary> fs_lib = nil;
        id<MTLLibrary> gs_lib = nil;
        id<MTLFunction> vs = nil;
        id<MTLFunction> fs = nil;
        id<MTLComputePipelineState> gs_pso = nil;
    };

    struct CachedTexture {
        id<MTLTexture> texture = nil;
        id<MTLTexture> view = nil;
        uint64_t seq = 0;
    };

    struct Target {
        id<MTLTexture> texture = nil;
        uint32_t format = 0;
        MTLPixelFormat pixel_format = MTLPixelFormatInvalid;
        bool is_integer = false;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    struct DepthTarget {
        id<MTLTexture> texture = nil;
        uint32_t format = 0;
        MTLPixelFormat pixel_format = MTLPixelFormatInvalid;
        bool has_depth = false;
        bool has_stencil = false;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    DepthTarget *get_depth_target(uint64_t key, uint32_t width, uint32_t height, uint32_t format)
    {
        const auto fmt = depth_target_format(format);
        if (!fmt || width == 0 || height == 0) {
            return nullptr;
        }
        DepthTarget &dt = depth_targets_[key];
        if (!dt.texture || dt.format != format || dt.width != width || dt.height != height) {
            [dt.texture release];
            MTLTextureDescriptor *desc =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt->pixel_format
                                                                   width:width
                                                                  height:height
                                                               mipmapped:NO];
            desc.storageMode = MTLStorageModePrivate;
            desc.usage = MTLTextureUsageRenderTarget;
            dt.texture = [device_ newTextureWithDescriptor:desc];
            dt.format = format;
            dt.pixel_format = fmt->pixel_format;
            dt.has_depth = fmt->has_depth;
            dt.has_stencil = fmt->has_stencil;
            dt.width = width;
            dt.height = height;
        }
        return &dt;
    }

    id<MTLDepthStencilState> get_depth_stencil_state(const EngineRegs &r, bool has_depth,
                                                     bool has_stencil)
    {
        const bool d_test = has_depth && (r[kDepthTestEnable] != 0);
        const bool d_write = d_test && (r[kDepthWriteEnable] != 0);
        const uint32_t d_func = d_test ? r[kDepthTestFunc] : 0x207;
        const bool s_en = has_stencil && (r[kStencilEnable] != 0);
        const bool s_two = s_en && (r[kStencilTwoSideEnable] != 0);

        uint32_t key_words[15] = {
            uint32_t(d_test) | (uint32_t(d_write) << 1) | (uint32_t(s_en) << 2) | (uint32_t(s_two) << 3),
            d_func,
            s_en ? r[kStencilFrontOpFail] : 0u,
            s_en ? r[kStencilFrontOpZFail] : 0u,
            s_en ? r[kStencilFrontOpZPass] : 0u,
            s_en ? r[kStencilFrontFunc] : 0u,
            s_en ? (r[kStencilFrontFuncMask] & 0xffu) : 0u,
            s_en ? (r[kStencilFrontWriteMask] & 0xffu) : 0u,
            s_two ? r[kStencilBackOpFail] : 0u,
            s_two ? r[kStencilBackOpZFail] : 0u,
            s_two ? r[kStencilBackOpZPass] : 0u,
            s_two ? r[kStencilBackFunc] : 0u,
            s_two ? (r[kStencilBackFuncMask] & 0xffu) : 0u,
            s_two ? (r[kStencilBackWriteMask] & 0xffu) : 0u,
            0u,
        };
        const uint64_t key = hash_bytes(key_words, sizeof(key_words));
        auto it = depth_states_.find(key);
        if (it != depth_states_.end()) {
            return it->second;
        }

        MTLDepthStencilDescriptor *desc = [[MTLDepthStencilDescriptor alloc] init];
        desc.depthCompareFunction = d_test ? compare_func(d_func) : MTLCompareFunctionAlways;
        desc.depthWriteEnabled = d_write ? YES : NO;
        if (s_en) {
            MTLStencilDescriptor *front = [[MTLStencilDescriptor alloc] init];
            front.stencilFailureOperation = stencil_op(r[kStencilFrontOpFail]);
            front.depthFailureOperation = stencil_op(r[kStencilFrontOpZFail]);
            front.depthStencilPassOperation = stencil_op(r[kStencilFrontOpZPass]);
            front.stencilCompareFunction = compare_func(r[kStencilFrontFunc]);
            front.readMask = r[kStencilFrontFuncMask] & 0xffu;
            front.writeMask = r[kStencilFrontWriteMask] & 0xffu;
            desc.frontFaceStencil = front;
            if (s_two) {
                MTLStencilDescriptor *back = [[MTLStencilDescriptor alloc] init];
                back.stencilFailureOperation = stencil_op(r[kStencilBackOpFail]);
                back.depthFailureOperation = stencil_op(r[kStencilBackOpZFail]);
                back.depthStencilPassOperation = stencil_op(r[kStencilBackOpZPass]);
                back.stencilCompareFunction = compare_func(r[kStencilBackFunc]);
                back.readMask = r[kStencilBackFuncMask] & 0xffu;
                back.writeMask = r[kStencilBackWriteMask] & 0xffu;
                desc.backFaceStencil = back;
                [back release];
            } else {
                desc.backFaceStencil = front;
            }
            [front release];
        }
        id<MTLDepthStencilState> state = [device_ newDepthStencilStateWithDescriptor:desc];
        [desc release];
        depth_states_[key] = state;
        return state;
    }

    const ShaderModule *get_shader_module(const GraphicsPipeline &pipeline)
    {
        auto it = shader_modules_.find(pipeline.id);
        if (it != shader_modules_.end()) {
            return &it->second;
        }
        ShaderModule mod{};
        NSError *err = nil;
        NSString *vs_src = [NSString stringWithUTF8String:pipeline.glsl[0].c_str()];
        mod.vs_lib = [device_ newLibraryWithSource:vs_src options:nil error:&err];
        if (!mod.vs_lib) {
            core_.log_once("gpu: metal: vs compile failed for %" PRIx64 ": %s", pipeline.id,
                           err ? [[err localizedDescription] UTF8String] : "unknown");
        } else {
            mod.vs = [mod.vs_lib newFunctionWithName:@"main0"];
        }

        NSString *fs_src = [NSString stringWithUTF8String:pipeline.glsl[4].c_str()];
        mod.fs_lib = [device_ newLibraryWithSource:fs_src options:nil error:&err];
        if (!mod.fs_lib) {
            core_.log_once("gpu: metal: fs compile failed for %" PRIx64 ": %s", pipeline.id,
                           err ? [[err localizedDescription] UTF8String] : "unknown");
        } else {
            mod.fs = [mod.fs_lib newFunctionWithName:@"main0"];
        }

        if (pipeline.present[3]) {
            NSString *gs_src = [NSString stringWithUTF8String:pipeline.glsl[3].c_str()];
            mod.gs_lib = [device_ newLibraryWithSource:gs_src options:nil error:&err];
            if (!mod.gs_lib) {
                core_.log_once("gpu: metal: gs compile failed for %" PRIx64 ": %s", pipeline.id,
                               err ? [[err localizedDescription] UTF8String] : "unknown");
            } else {
                id<MTLFunction> gs_fn = [mod.gs_lib newFunctionWithName:@"main0"];
                mod.gs_pso = [device_ newComputePipelineStateWithFunction:gs_fn error:&err];
                [gs_fn release];
                if (!mod.gs_pso) {
                    core_.log_once("gpu: metal: gs pso failed for %" PRIx64 ": %s", pipeline.id,
                                   err ? [[err localizedDescription] UTF8String] : "unknown");
                }
            }
        }
        auto [ins, _] = shader_modules_.emplace(pipeline.id, mod);
        return &ins->second;
    }

    id<MTLRenderPipelineState> get_render_pipeline(const GraphicsPipeline &pipeline,
                                                   id<MTLFunction> vs_fn,
                                                   id<MTLFunction> fs_fn,
                                                   MTLVertexDescriptor *vdesc,
                                                   uint64_t vdesc_hash,
                                                   const MTLPixelFormat rt_formats[kNumRenderTargets],
                                                   MTLPixelFormat depth_fmt,
                                                   MTLPixelFormat stencil_fmt,
                                                   const EngineRegs &r,
                                                   bool rasterize_override = true)
    {
        uint64_t key = hash_bytes(&pipeline.id, sizeof(pipeline.id));
        const uint64_t fn_tag = (reinterpret_cast<uintptr_t>(vs_fn) ^
                                 (reinterpret_cast<uintptr_t>(fs_fn) << 1)) ^
                                (rasterize_override ? 0ull : 0x55aa55aaull);
        key = hash_bytes(&fn_tag, sizeof(fn_tag), key);
        key = hash_bytes(&vdesc_hash, sizeof(vdesc_hash), key);
        key = hash_bytes(rt_formats, sizeof(MTLPixelFormat) * kNumRenderTargets, key);
        const MTLPixelFormat ds_fmts[2] = { depth_fmt, stencil_fmt };
        key = hash_bytes(ds_fmts, sizeof(ds_fmts), key);
        const uint32_t blend_meta[2] = { r[kColorMaskCommon], r[kBlendPerTargetEnabled] };
        key = hash_bytes(blend_meta, sizeof(blend_meta), key);
        for (uint32_t i = 0; i < kNumRenderTargets; i++) {
            const uint32_t m = r[kColorMaskCommon] ? r[kColorMask0] : r[kColorMask0 + i];
            const uint32_t en = r[kBlendEnable0 + i];
            const uint32_t h[2] = { m, en };
            key = hash_bytes(h, sizeof(h), key);
            if (en) {
                uint32_t b[7];
                if (r[kBlendPerTargetEnabled]) {
                    for (uint32_t k = 0; k < 7; k++) b[k] = r[kBlendPerTarget0 + 8 * i + k];
                } else {
                    for (uint32_t k = 0; k < 6; k++) b[k] = r[kBlend + k];
                    b[6] = r[kBlend + 7];
                }
                key = hash_bytes(b, sizeof(b), key);
            }
        }

        auto it = pipelines_.find(key);
        if (it != pipelines_.end()) {
            return it->second;
        }

        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = vs_fn;
        desc.fragmentFunction = rasterize_override ? fs_fn : nil;
        desc.vertexDescriptor = vdesc;
        desc.rasterizationEnabled = rasterize_override && (r[kRasterizeEnable] != 0);
        desc.depthAttachmentPixelFormat = depth_fmt;
        desc.stencilAttachmentPixelFormat = stencil_fmt;

        const bool per_target = r[kBlendPerTargetEnabled] != 0;
        for (uint32_t i = 0; i < kNumRenderTargets; i++) {
            if (rt_formats[i] == MTLPixelFormatInvalid) {
                continue;
            }
            MTLRenderPipelineColorAttachmentDescriptor *att = desc.colorAttachments[i];
            att.pixelFormat = rt_formats[i];
            const uint32_t m = r[kColorMaskCommon] ? r[kColorMask0] : r[kColorMask0 + i];
            MTLColorWriteMask mask = MTLColorWriteMaskNone;
            if (m & 1) mask |= MTLColorWriteMaskRed;
            if ((m >> 4) & 1) mask |= MTLColorWriteMaskGreen;
            if ((m >> 8) & 1) mask |= MTLColorWriteMaskBlue;
            if ((m >> 12) & 1) mask |= MTLColorWriteMaskAlpha;
            att.writeMask = mask;
            if (r[kBlendEnable0 + i]) {
                uint32_t b[7];
                if (per_target) {
                    for (uint32_t k = 0; k < 7; k++) b[k] = r[kBlendPerTarget0 + 8 * i + k];
                } else {
                    for (uint32_t k = 0; k < 6; k++) b[k] = r[kBlend + k];
                    b[6] = r[kBlend + 7];
                }
                att.blendingEnabled = YES;
                att.rgbBlendOperation = blend_equation(b[1]);
                att.sourceRGBBlendFactor = blend_factor(b[2]);
                att.destinationRGBBlendFactor = blend_factor(b[3]);
                att.alphaBlendOperation = blend_equation(b[4]);
                att.sourceAlphaBlendFactor = blend_factor(b[5]);
                att.destinationAlphaBlendFactor = blend_factor(b[6]);
            }
        }

        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [device_ newRenderPipelineStateWithDescriptor:desc error:&err];
        [desc release];
        if (!pso) {
            core_.log_once("gpu: metal: pipeline state failed: %s",
                           err ? [[err localizedDescription] UTF8String] : "unknown");
        }
        pipelines_[key] = pso;
        return pso;
    }

    id<MTLRenderPipelineState> get_clear_pipeline(MTLPixelFormat fmt, uint32_t color_mask)
    {
        const uint64_t key = (uint64_t(fmt) << 8) | (color_mask & 0xf);
        auto it = clear_pipelines_.find(key);
        if (it != clear_pipelines_.end()) {
            return it->second;
        }
        if (!clear_vs_ || !clear_fs_) {
            return nil;
        }
        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = clear_vs_;
        desc.fragmentFunction = clear_fs_;
        desc.colorAttachments[0].pixelFormat = fmt;
        MTLColorWriteMask mask = MTLColorWriteMaskNone;
        if (color_mask & 1) mask |= MTLColorWriteMaskRed;
        if (color_mask & 2) mask |= MTLColorWriteMaskGreen;
        if (color_mask & 4) mask |= MTLColorWriteMaskBlue;
        if (color_mask & 8) mask |= MTLColorWriteMaskAlpha;
        desc.colorAttachments[0].writeMask = mask;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [device_ newRenderPipelineStateWithDescriptor:desc error:&err];
        [desc release];
        clear_pipelines_[key] = pso;
        return pso;
    }

    void apply_dynamic_state(id<MTLRenderCommandEncoder> enc, const EngineRegs &r,
                             uint32_t target_width, uint32_t target_height,
                             bool has_depth, bool has_stencil)
    {
        if (has_depth || has_stencil) {
            [enc setDepthStencilState:get_depth_stencil_state(r, has_depth, has_stencil)];
            if (has_stencil && r[kStencilEnable]) {
                const uint32_t fref = r[kStencilFrontRef] & 0xffu;
                const uint32_t bref = r[kStencilTwoSideEnable] ? (r[kStencilBackRef] & 0xffu) : fref;
                [enc setStencilFrontReferenceValue:fref backReferenceValue:bref];
            }
        }
        const uint32_t vt = kViewportTransform0;
        const float scale_y = reg_float(r, vt + 1);
        const bool lower_left = r[kWindowOrigin] & 1;

        /* Metal window Y points down, opposite OpenGL's glFrontFace sign convention. */
        bool flip_faces = false;
        if (r[kWindowOrigin] & (1u << 4)) flip_faces = !flip_faces;
        if (scale_y < 0.0f) flip_faces = !flip_faces;
        const bool cw = (r[kFrontFace] == 0x0900) != flip_faces;
        [enc setFrontFacingWinding:cw ? MTLWindingClockwise : MTLWindingCounterClockwise];

        if (r[kCullEnable]) {
            const uint32_t cf = r[kCullFace];
            [enc setCullMode:cf == 0x0404 ? MTLCullModeFront : MTLCullModeBack];
        } else {
            [enc setCullMode:MTLCullModeNone];
        }

        MTLViewport vp{};
        if (r[kViewportScaleOffsetEnabled]) {
            const float scale_x = reg_float(r, vt);
            float x = reg_float(r, vt + 3) - scale_x;
            float y = reg_float(r, vt + 4) - scale_y;
            float width = scale_x * 2.0f;
            float height = scale_y * 2.0f;
            if (height < 0.0f) {
                y += height;
                height = -height;
            }
            vp.originX = x;
            vp.originY = y;
            vp.width = width != 0.0f ? width : 1.0;
            vp.height = height != 0.0f ? height : 1.0;
            const double zero_to_one = r[kDepthMode] == 1 ? 0.0 : 1.0;
            const double scale_z = reg_float(r, vt + 2);
            const double translate_z = reg_float(r, vt + 5);
            vp.znear = std::clamp(translate_z - scale_z * zero_to_one, 0.0, 1.0);
            vp.zfar = std::clamp(translate_z + scale_z, 0.0, 1.0);
        } else {
            const uint32_t h = r[kSurfaceClip], v = r[kSurfaceClip + 1];
            vp.originX = h & 0xffff;
            vp.originY = v & 0xffff;
            vp.width = (h >> 16) ? (h >> 16) : target_width;
            vp.height = (v >> 16) ? (v >> 16) : target_height;
            vp.znear = 0.0;
            vp.zfar = 1.0;
        }
        [enc setViewport:vp];

        if (r[kScissor0] & 1) {
            const uint32_t h = r[kScissor0 + 1], v = r[kScissor0 + 2];
            int32_t x0 = h & 0xffff, x1 = h >> 16;
            int32_t y0 = v & 0xffff, y1 = v >> 16;
            if (lower_left) {
                const int32_t t = y0;
                y0 = int32_t(target_height) - y1;
                y1 = int32_t(target_height) - t;
            }
            x0 = std::clamp<int32_t>(x0, 0, target_width);
            y0 = std::clamp<int32_t>(y0, 0, target_height);
            x1 = std::clamp<int32_t>(x1, x0, target_width);
            y1 = std::clamp<int32_t>(y1, y0, target_height);
            [enc setScissorRect:{ NSUInteger(x0), NSUInteger(y0), NSUInteger(x1 - x0),
                                  NSUInteger(y1 - y0) }];
        }

        [enc setBlendColorRed:reg_float(r, kBlendColor)
                        green:reg_float(r, kBlendColor + 1)
                         blue:reg_float(r, kBlendColor + 2)
                        alpha:reg_float(r, kBlendColor + 3)];
    }

    void upload_texture(id<MTLCommandBuffer> cmd, const TextureData &t,
                        std::vector<id<MTLBuffer>> &temp_lin_bufs,
                        std::vector<UmaSlice> &temp_slices)
    {
        const MTLPixelFormat fmt = texture_mtl_format(t.format.host);
        const uint32_t w = t.tic.width(), h = t.tic.height();
        MTLTextureDescriptor *desc =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                               width:w
                                                              height:h
                                                           mipmapped:NO];
        desc.textureType = t.array ? MTLTextureType2DArray : MTLTextureType2D;
        desc.arrayLength = t.array ? t.layers : 1;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageShaderRead;

        id<MTLTexture> tex = [device_ newTextureWithDescriptor:desc];
        if (!tex) {
            return;
        }

        const uint32_t bpr = t.linear ? w * 4 : t.layout.width * t.layout.bytes_per_pixel;
        const uint32_t bpi = bpr * (t.linear ? h : t.layout.height);

        UmaSlice raw_slice = pool_.stage_shared(t.data.data(), t.data.size());
        if (t.linear) {
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            for (uint32_t layer = 0; layer < t.layers; layer++) {
                [blit copyFromBuffer:raw_slice.buffer
                        sourceOffset:raw_slice.offset + size_t(layer) * bpi
                   sourceBytesPerRow:bpr
                 sourceBytesPerImage:bpi
                          sourceSize:MTLSizeMake(w, h, 1)
                           toTexture:tex
                    destinationSlice:layer
                    destinationLevel:0
                   destinationOrigin:MTLOriginMake(0, 0, 0)];
            }
            [blit endEncoding];
        } else {
            id<MTLBuffer> lin = detiler_.upload_to_texture(
                cmd, t.layout, t.layers, raw_slice.buffer, raw_slice.offset, t.data.size(),
                t.layer_bytes, tex, bpr, bpi);
            temp_lin_bufs.push_back(lin);
        }
        temp_slices.push_back(raw_slice);

        MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(
            swizzle_source(t.tic.swizzle(0)), swizzle_source(t.tic.swizzle(1)),
            swizzle_source(t.tic.swizzle(2)), swizzle_source(t.tic.swizzle(3)));
        id<MTLTexture> view =
            [tex newTextureViewWithPixelFormat:fmt
                                   textureType:desc.textureType
                                        levels:NSMakeRange(0, 1)
                                        slices:NSMakeRange(0, desc.arrayLength)
                                       swizzle:swz];

        auto it = textures_.find(t.key);
        if (it != textures_.end()) {
            [it->second.view release];
            [it->second.texture release];
            it->second = { tex, view, t.seq };
        } else {
            textures_.emplace(t.key, CachedTexture{ tex, view, t.seq });
        }
    }

    id<MTLSamplerState> get_sampler(const uint32_t tsc[8])
    {
        const uint64_t key = hash_bytes(tsc, sizeof(uint32_t) * 8);
        auto it = samplers_.find(key);
        if (it != samplers_.end()) {
            return it->second;
        }
        MTLSamplerDescriptor *desc = [[MTLSamplerDescriptor alloc] init];
        desc.sAddressMode = wrap_mode(tsc[0] & 7);
        desc.tAddressMode = wrap_mode((tsc[0] >> 3) & 7);
        desc.rAddressMode = wrap_mode((tsc[0] >> 6) & 7);
        desc.magFilter = (tsc[1] & 3) == 2 ? MTLSamplerMinMagFilterLinear
                                           : MTLSamplerMinMagFilterNearest;
        desc.minFilter = ((tsc[1] >> 4) & 3) == 2 ? MTLSamplerMinMagFilterLinear
                                                  : MTLSamplerMinMagFilterNearest;
        desc.mipFilter = MTLSamplerMipFilterNotMipmapped;
        id<MTLSamplerState> samp = [device_ newSamplerStateWithDescriptor:desc];
        [desc release];
        samplers_[key] = samp;
        return samp;
    }

    void evict_textures(const DrawInput &in)
    {
        constexpr size_t kMaxTextures = 1024;
        if (textures_.size() <= kMaxTextures) {
            return;
        }
        std::unordered_map<uint64_t, CachedTexture> keep;
        for (const TextureData &t : in.textures) {
            auto it = textures_.find(t.key);
            if (it != textures_.end()) {
                keep.insert(*it);
                textures_.erase(it);
            }
        }
        for (auto &[k, c] : textures_) {
            [c.view release];
            [c.texture release];
        }
        textures_ = std::move(keep);
    }

    id<MTLCommandBuffer> ensure_cmd()
    {
        if (!pending_cmd_) {
            pending_cmd_ = [[queue_ commandBuffer] retain];
            pending_ops_ = 0;
        }
        pending_ops_++;
        return pending_cmd_;
    }

    void flush_cmd(bool wait)
    {
        if (!pending_cmd_) {
            return;
        }
        [pending_cmd_ commit];
        if (wait) {
            [pending_cmd_ waitUntilCompleted];
        }
        [pending_cmd_ release];
        pending_cmd_ = nil;
        pending_ops_ = 0;
        for (auto &s : pending_slices_) {
            pool_.release_slice(s);
        }
        pending_slices_.clear();
        for (id<MTLBuffer> b : pending_bufs_) {
            pool_.recycle(b);
        }
        pending_bufs_.clear();
    }

    void maybe_flush_batch()
    {
        if (pending_ops_ >= 32) {
            flush_cmd(true);
        }
    }

    // The display thread reads targets while guest channels submit draws.
    // Hold through encoding, commit and recycling of all resources in the batch.
    mutable std::mutex command_mutex_;
    std::unordered_map<uint64_t, id<MTLComputePipelineState>> kernels_;
    Core &core_;
    id<MTLDevice> device_ = nil;
    id<MTLCommandQueue> queue_ = nil;
    id<MTLCommandBuffer> pending_cmd_ = nil;
    uint32_t pending_ops_ = 0;
    std::vector<UmaSlice> pending_slices_;
    std::vector<id<MTLBuffer>> pending_bufs_;
    UmaBufferPool pool_;
    Detiler detiler_;
    id<MTLLibrary> clear_lib_ = nil;
    id<MTLFunction> clear_vs_ = nil;
    id<MTLFunction> clear_fs_ = nil;
    id<MTLFunction> gs_pass_vs_ = nil;
    id<MTLBuffer> zero_vbuf_ = nil;
    id<MTLTexture> dummy_tex_2d_ = nil;
    id<MTLTexture> dummy_tex_2d_array_ = nil;
    id<MTLSamplerState> dummy_sampler_ = nil;
    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint64_t, DepthTarget> depth_targets_;
    std::unordered_map<uint64_t, id<MTLDepthStencilState>> depth_states_;
    std::unordered_map<uint64_t, ShaderModule> shader_modules_;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> pipelines_;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> clear_pipelines_;
    std::unordered_map<uint64_t, CachedTexture> textures_;
    std::unordered_map<uint64_t, id<MTLSamplerState>> samplers_;
};

} // namespace

std::unique_ptr<Renderer> make_renderer(Core &core, std::string &error)
{
    @autoreleasepool {
        std::lock_guard lock(g_shared_mutex);
        if (!g_shared_device) {
            g_shared_device = MTLCreateSystemDefaultDevice();
            if (!g_shared_device) {
                error = "no Metal device available";
                return nullptr;
            }
            g_shared_queue = [g_shared_device newCommandQueue];
            if (!g_shared_queue) {
                error = "failed to create Metal command queue";
                return nullptr;
            }
        }
        core.log("gpu: renderer Metal (%s, UMA=%s)",
                 [[g_shared_device name] UTF8String],
                 [g_shared_device hasUnifiedMemory] ? "yes" : "no");
        return std::make_unique<MetalRenderer>(core, g_shared_device, g_shared_queue);
    }
}

} // namespace tegra_gpu::metal

extern "C" {

void *tegra_metal_shared_device(void)
{
    std::lock_guard lock(tegra_gpu::metal::g_shared_mutex);
    if (!tegra_gpu::metal::g_shared_device) {
        tegra_gpu::metal::g_shared_device = MTLCreateSystemDefaultDevice();
        if (tegra_gpu::metal::g_shared_device) {
            tegra_gpu::metal::g_shared_queue =
                [tegra_gpu::metal::g_shared_device newCommandQueue];
        }
    }
    return (__bridge void *)tegra_gpu::metal::g_shared_device;
}

void *tegra_metal_shared_queue(void)
{
    (void)tegra_metal_shared_device();
    std::lock_guard lock(tegra_gpu::metal::g_shared_mutex);
    return (__bridge void *)tegra_gpu::metal::g_shared_queue;
}

} // extern "C"
