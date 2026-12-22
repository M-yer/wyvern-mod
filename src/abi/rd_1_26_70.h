// RenderDragon / bgfx fork ABI for Minecraft Bedrock Android 1.26.70.3 and 1.26.71.1 (ARM64)
// Static RE draft (M1) — validate field values at runtime via M0 passthrough logger.
//
// Reference binary: mcpe-1.26.70.3/libminecraftpe.so
//   GNU Build ID : c49cfa3e05869104c8915406b8865945b9d9c8a7
//   SHA-256 pfx  : 0ce861be6f1c
//
// All hex VAs in comments are ELF virtual addresses relative to libminecraftpe.so
// load bias on 1.26.70.3 (ARM64 AAPCS64).
//
// Struct layout notes vs upstream bgfx (circa 2018-2020, 45-slot RendererContextI):
//   - RendererContextI has 59 vtable slots (net +14 fork slots).
//   - View embeds a 16-entry float4 clear color palette (+0x008..+0x108), stride 0x240.
//   - RenderBind holds 64 Binding records of 20 bytes (0x500 bytes total);
//     fork adds BindingType::StorageBuffer (4) and separated BindingType::Sampler (9).
//   - RenderDraw adds explicit indexSize (+0x48) and depth bias (+0x68..+0x74), size 0x80.
//   - UniformBuffer uses UniformType::End == 1 (Sampler=0, End=1, Vec4=2, Mat3=3, Mat4=4).

#pragma once

#include <cstddef>
#include <cstdint>

namespace wyvern::abi::rd_1_26_70 {

// ---------------------------------------------------------------------------
// 1. Shared context layout (build-specific addresses in loader/resolve.cpp)
// ---------------------------------------------------------------------------
// bgfx::Context field offsets (evidence: Context::renderFrame 0x135adcc0)
inline constexpr uint32_t kContextRenderFramePtrOffset = 0x1d35040U; // 0x135adce0/0x135adcec: m_render (Frame*)
inline constexpr uint32_t kContextSubmitFramePtrOffset = 0x1d35048U; // 0x135ade84: ldp x8, x10, [x26] -> m_submit (Frame*)
inline constexpr uint32_t kContextRenderCtxOffset      = 0x2003250U; // 0x135adcfc+0x134 / 0x135b24e0: m_renderCtx (RendererContextI*)
inline constexpr uint32_t kContextClearQuadOffset      = 0x20031e0U; // 0x135adee8/0x135adef8: submit arg x2
inline constexpr uint32_t kContextBlitterOffset        = 0x2003170U; // 0x135adeec/0x135adefc: submit arg x3

inline constexpr uint32_t kRendererVtableSlotCount = 59U;
inline constexpr uint32_t kMaxViews                = 256U;
inline constexpr uint32_t kMaxDrawCalls            = 65536U;
inline constexpr uint32_t kMaxTextureSamplers      = 64U;
inline constexpr uint32_t kMaxVertexStreams        = 4U;
inline constexpr uint32_t kMaxBlitItems            = 1024U;
inline constexpr uint32_t kCommandBufferCapacity   = 262144U; // 256 KiB (0x40000)
inline constexpr uint16_t kInvalidHandle           = 0xffffU;

// ---------------------------------------------------------------------------
// 2. Handles & Basic Primitives
// ---------------------------------------------------------------------------
struct Handle16 {
    uint16_t idx;
};
static_assert(sizeof(Handle16) == 2);

using IndexBufferHandle        = Handle16;
using VertexLayoutHandle       = Handle16;
using VertexBufferHandle       = Handle16;
using DynamicIndexBufferHandle = Handle16;
using DynamicVertexBufferHandle = Handle16;
using ShaderHandle             = Handle16;
using ProgramHandle            = Handle16;
using TextureHandle            = Handle16;
using StorageBufferHandle      = Handle16; // Fork-only
using FrameBufferHandle        = Handle16;
using UniformHandle            = Handle16;
using OcclusionQueryHandle     = Handle16;
using AccelStructHandle        = Handle16; // Fork-only (RTX BLAS/TLAS)

// Typed handle passed to RendererContextI::setName (slot 50, 0x135d2944)
enum class NamedHandleType : uint16_t {
    Shader        = 0, // GL_SHADER (0x82e1), 0x135d2968
    Texture       = 1, // GL_TEXTURE (0x1702), 0x135d2960
    StorageBuffer = 2, // GL_BUFFER (0x82e0), 0x135d2958 (fork-only)
};

struct TypedHandle {
    uint16_t type; // NamedHandleType (low 16 bits, 0x135d2950)
    uint16_t idx;  // Resource handle index (high 16 bits, 0x135d296c/0x135d2994/0x135d29d0)
};
static_assert(sizeof(TypedHandle) == 4);

// Evidence: s_rendererCreator @ 0x1410c308 (11 entries, stride 0x28)
enum class RendererType : uint32_t {
    Noop        = 0,
    Direct3D11  = 1,
    Direct3D12  = 2,
    Direct3D12Rtx = 3, // Fork-only ("Direct3D 12 RTX")
    Gnm         = 4,
    Metal       = 5,
    Nvn         = 6,
    OpenGLES    = 7,   // Slot 2 returns 7 (0x135d04b0)
    OpenGL      = 8,
    Vulkan      = 9,
    Count       = 10,
};

struct Memory {
    uint8_t* data; // +0x00 (e.g. 0x135d0700)
    uint32_t size; // +0x08 (e.g. 0x135d06f4)
    uint32_t _pad; // +0x0c
};
static_assert(offsetof(Memory, data) == 0x00);
static_assert(offsetof(Memory, size) == 0x08);
static_assert(sizeof(Memory) == 0x10);

struct Rect {
    uint16_t x;      // +0x00 (0x135ce3ec)
    uint16_t y;      // +0x02 (0x135ce3cc)
    uint16_t width;  // +0x04 (0x135ce3c4)
    uint16_t height; // +0x06 (0x135ce3c0)
};
static_assert(offsetof(Rect, x) == 0x00);
static_assert(offsetof(Rect, y) == 0x02);
static_assert(offsetof(Rect, width) == 0x04);
static_assert(offsetof(Rect, height) == 0x06);
static_assert(sizeof(Rect) == 0x08);

struct Matrix4 {
    float val[16];
};
static_assert(sizeof(Matrix4) == 0x40);

// Evidence: op 20 (0x135b39c8..0x135b39e0) reads num * 6 bytes; slot 40 (0x135d1efc) copies num * 6 bytes.
struct Attachment {
    TextureHandle handle; // +0x00
    uint16_t      mip;    // +0x02
    uint16_t      layer;  // +0x04
};
static_assert(sizeof(Attachment) == 0x06);

// Evidence: op 2 (0x135b2fb4) and slot 13 (0x135d0814) copy 0x54 bytes.
struct VertexLayout {
    uint32_t hash;        // +0x00
    uint16_t stride;      // +0x04
    uint16_t offset[18];  // +0x06..+0x29 (Attrib::Count == 18)
    uint16_t attributes[18]; // +0x2a..+0x4d
    uint8_t  _tail[6];    // +0x4e..+0x53 (total 0x54 verified at 0x135d0824)
};
static_assert(sizeof(VertexLayout) == 0x54);

// Evidence: GL::submit 0x135cb4c8..0x135cb520, 0x135cbbc4..0x135cbbc8
struct Resolution {
    uint32_t width;  // +0x00 (Frame + 0xdd5808)
    uint32_t height; // +0x04 (Frame + 0xdd580c)
    uint32_t reset;  // +0x08 (Frame + 0xdd5810; bit 0x12 cleared in renderFrame 0x135add1c)
};
static_assert(offsetof(Resolution, width)  == 0x00);
static_assert(offsetof(Resolution, height) == 0x04);
static_assert(offsetof(Resolution, reset)  == 0x08);
static_assert(sizeof(Resolution) == 0x0c);

// Evidence: GL::submit 0x135cb768..0x135cb77c (IB), 0x135cb82c..0x135cb838 (VB)
struct TransientIndexBuffer {
    uint8_t*          data;       // +0x00 (0x135cb77c)
    uint32_t          size;       // +0x08
    uint32_t          startIndex; // +0x0c
    IndexBufferHandle handle;     // +0x10 (0x135cb778)
    uint16_t          _pad;       // +0x12
};
static_assert(offsetof(TransientIndexBuffer, data)   == 0x00);
static_assert(offsetof(TransientIndexBuffer, handle) == 0x10);

struct TransientVertexBuffer {
    uint8_t*           data;         // +0x00 (0x135cb838)
    uint32_t           size;         // +0x08
    uint32_t           startVertex;  // +0x0c
    uint16_t           stride;       // +0x10
    VertexBufferHandle handle;       // +0x12 (0x135cb834)
    VertexLayoutHandle layoutHandle; // +0x14
    uint16_t           _pad;         // +0x16
};
static_assert(offsetof(TransientVertexBuffer, data)   == 0x00);
static_assert(offsetof(TransientVertexBuffer, handle) == 0x12);

// ---------------------------------------------------------------------------
// 3. View & Clear (Frame + 0x300, stride 0x240, 256 entries)
// ---------------------------------------------------------------------------
// Evidence: GL::submit 0x135cb9c4..0x135cbb84, 0x135cc1b8..0x135cc1cc, 0x135ce3b4..0x135ce6a0
// NOTE (vs 1.26.60/66): palette[16][4] (0x100 bytes) was added inline at +0x008 in 1.26.70.3,
// shifting depth/stencil/flags/rect/scissor/matrices/fbh by +0x100.
struct Clear {
    uint8_t  index[8];        // +0x000 (RGBA8 when !(flags & 0x8000), or 8 MRT palette indices; 0x135ce450..0x135ce478, 0x135ce5e4)
    float    palette[16][4];  // +0x008 (16 RGBA float clear colors; 0x135ce524..0x135ce538, 0x135ce5d4..0x135ce5f4)
    float    depth;           // +0x108 (glClearDepthf; 0x135ce564)
    uint8_t  stencil;         // +0x10c (glClearStencil; 0x135ce580)
    uint8_t  _pad;            // +0x10d
    uint16_t flags;           // +0x10e (bit0=color, bit1=depth, bit2=stencil, bits3..10=discardMRT, bit15=usePalette; 0x135ce3f4)
};
static_assert(offsetof(Clear, index)   == 0x000);
static_assert(offsetof(Clear, palette) == 0x008);
static_assert(offsetof(Clear, depth)   == 0x108);
static_assert(offsetof(Clear, stencil) == 0x10c);
static_assert(offsetof(Clear, flags)   == 0x10e);
static_assert(sizeof(Clear) == 0x110);

struct View {
    Clear             clear;          // +0x000..+0x10f
    Rect              rect;           // +0x110 (glViewport; 0x135ce3b4)
    Rect              scissor;        // +0x118 (view scissor; 0x135ce3c8)
    Matrix4           view[1];        // +0x120 (left/main view matrix; 0x135cb9d0)
    Matrix4           proj[1];        // +0x160 (left/main proj matrix; 0x135cbaf4, 0x135ce9f4)
    Matrix4           viewStereo;     // +0x1a0 (right-eye view matrix; 0x135cba3c)
    Matrix4           projStereo;     // +0x1e0 (right-eye proj matrix; 0x135cba2c)
    float             viewExtra[4];   // +0x220 (16B vec4 copied to viewCache+0xc0d4, 0x135cba18)
    FrameBufferHandle fbh;            // +0x230 (0x135cc1cc)
    uint8_t           _reserved[14];  // +0x232..+0x23f (flags/mode/padding to stride 0x240)
};
static_assert(offsetof(View, clear)      == 0x000);
static_assert(offsetof(View, rect)       == 0x110);
static_assert(offsetof(View, scissor)    == 0x118);
static_assert(offsetof(View, view)       == 0x120);
static_assert(offsetof(View, proj)       == 0x160);
static_assert(offsetof(View, viewStereo) == 0x1a0);
static_assert(offsetof(View, projStereo) == 0x1e0);
static_assert(offsetof(View, viewExtra)  == 0x220);
static_assert(offsetof(View, fbh)        == 0x230);
static_assert(sizeof(View) == 0x240);

// ---------------------------------------------------------------------------
// 4. SortKey (64-bit, Frame + 0x24700)
// ---------------------------------------------------------------------------
// Evidence: Frame::sort 0x135ad21c..0x135ad238, GL::submit 0x135cbf98..0x135cc024
namespace sort_key {
    enum class ItemKind : uint32_t {
        Compute = 0, // bits [53:52] == 0b00 (0x135cbfa0/0x135cc24c -> 0x135ce71c)
        Draw    = 1, // bits [53:52] == 0b01 (0x135cbfc4)
        Skip    = 2, // bits [53:52] == 0b10 (0x135cbfa4 -> 0x135ce958 skips item)
    };

    inline uint8_t decodeRawView(uint64_t key) {
        return static_cast<uint8_t>((key >> 54) & 0xffU); // 0x135cbfa8
    }

    inline ItemKind decodeKind(uint64_t key) {
        const uint64_t bits = (key >> 52) & 0x3ULL; // 0x135cbfa0
        if (bits == 0) return ItemKind::Compute;
        if (bits == 2) return ItemKind::Skip;
        return ItemKind::Draw;
    }

    inline uint16_t decodeProgram(uint64_t key) {
        const ItemKind kind = decodeKind(key);
        if (kind == ItemKind::Compute) {
            return static_cast<uint16_t>((key >> 21) & 0x7ffU); // 0x135cbff0
        }
        if (kind == ItemKind::Draw) {
            const uint64_t sub = (key >> 50) & 0x3ULL; // 0x135cbfcc
            if (sub == 2) return static_cast<uint16_t>((key >> 17) & 0x7ffU); // 0x135cc00c (Sequence)
            if (sub == 1) return static_cast<uint16_t>((key >> 5)  & 0x7ffU); // 0x135cbfe8 (Depth)
            return static_cast<uint16_t>((key >> 37) & 0x7ffU);               // 0x135cc014 (Program/Default)
        }
        return kInvalidHandle;
    }
} // namespace sort_key

// ---------------------------------------------------------------------------
// 5. RenderItem: RenderDraw & RenderCompute (Frame + 0xc4700, stride 0x80)
// ---------------------------------------------------------------------------
// Evidence: GL::submit 0x135cdba0..0x135cde54
struct Stream {
    uint32_t           startVertex;  // +0x00 (0x135cdd7c, 0x135cde08, 0x135cde28)
    VertexBufferHandle handle;       // +0x04 (0x135cdbe0, 0x135cdde8)
    VertexLayoutHandle layoutHandle; // +0x06 (0x135cddec)
};
static_assert(offsetof(Stream, startVertex)  == 0x00);
static_assert(offsetof(Stream, handle)       == 0x04);
static_assert(offsetof(Stream, layoutHandle) == 0x06);
static_assert(sizeof(Stream) == 0x08);

// Evidence: GL::submit 0x135cc250..0x135ce270
struct RenderDraw {
    Stream               stream[kMaxVertexStreams]; // +0x00..+0x1f (4 x 8B; 0x135cdbcc)
    uint64_t             stateFlags;                // +0x20 (BGFX_STATE_*; bit 62 = occlusion query; 0x135cc270, 0x135cc5b0)
    uint64_t             stencil;                   // +0x28 (front[31:0] | back[63:32]; 0x135cc5b0, 0x135cc90c)
    uint32_t             rgba;                      // +0x30 (blend factor RGBA8; 0x135ccb58, 0x135ccc2c)
    uint32_t             uniformBegin;              // +0x34 (0x135cccb4)
    uint32_t             uniformEnd;                // +0x38 (0x135cccb4)
    uint32_t             matrix;                    // +0x3c (index into Frame::matrixCache; 0x135ccf10, 0x135ccfd4)
    uint32_t             startIndex;                // +0x40 (0x135ce130)
    uint32_t             numIndices;                // +0x44 (UINT32_MAX = whole IB; 0x135ce108)
    uint32_t             indexSize;                 // +0x48 (fork-only explicit 2 or 4 bytes/index; 0x135ce108..0x135ce118, 0x135ce188)
    uint32_t             numVertices;               // +0x4c (UINT32_MAX = derive from stream; 0x135cdf20)
    uint32_t             instanceDataOffset;        // +0x50 (0x135cdc5c, 0x135cdec4)
    uint32_t             numInstances;              // +0x54 (0x135ce134, 0x135ce224, 0x135cf2f8)
    uint16_t             instanceDataStride;        // +0x58 (0x135cdc6c, 0x135cdec0)
    uint16_t             startIndirect;             // +0x5a (scaled << 5 = 32B/cmd; 0x135ce1b0, 0x135ce1e4)
    uint16_t             numIndirect;               // +0x5c (0xffff = whole buffer/32; 0x135ce18c, 0x135ce1d0)
    uint16_t             numMatrices;               // +0x5e (0x135ccfcc)
    uint16_t             scissor;                   // +0x60 (index into Frame::rectCache, 0xffff = none; 0x135cc524)
    int8_t               submitFlags;               // +0x62 (signed <0 = inverted occlusion condition; 0x135cc2a0, 0x135cc510)
    uint8_t              streamMask;                // +0x63 (bitmask of active streams 0..3; 0x135cdba0, 0x135cdf34)
    uint8_t              uniformIdx;                // +0x64 (index into Frame::uniformBuffer[]; 0x135cccd4)
    uint8_t              _pad65[3];                 // +0x65..+0x67
    int32_t              depthBias;                 // +0x68 (fork-only polygon offset units; 0x135cc87c, 0x135cc8d8)
    float                slopeScaledDepthBias;      // +0x6c (fork-only polygon offset factor; 0x135cc86c, 0x135cc8dc)
    float                depthBiasClamp;            // +0x70 (fork-only clamp; 0x135cc86c)
    IndexBufferHandle    indexBuffer;               // +0x74 (0xffff = non-indexed; 0x135cdc8c, 0x135ce0f8)
    VertexBufferHandle   instanceDataBuffer;        // +0x76 (0xffff = none; 0x135cdc18, 0x135cde94)
    VertexBufferHandle   indirectBuffer;            // +0x78 (0xffff = direct draw; 0x135ce0cc)
    OcclusionQueryHandle occlusionQuery;            // +0x7a (0xffff = none; 0x135cc258, 0x135cdfc0)
    uint32_t             _pad7c;                    // +0x7c..+0x7f
};
static_assert(offsetof(RenderDraw, stream)               == 0x00);
static_assert(offsetof(RenderDraw, stateFlags)           == 0x20);
static_assert(offsetof(RenderDraw, stencil)              == 0x28);
static_assert(offsetof(RenderDraw, rgba)                 == 0x30);
static_assert(offsetof(RenderDraw, uniformBegin)         == 0x34);
static_assert(offsetof(RenderDraw, uniformEnd)           == 0x38);
static_assert(offsetof(RenderDraw, matrix)               == 0x3c);
static_assert(offsetof(RenderDraw, startIndex)           == 0x40);
static_assert(offsetof(RenderDraw, numIndices)           == 0x44);
static_assert(offsetof(RenderDraw, indexSize)            == 0x48);
static_assert(offsetof(RenderDraw, numVertices)          == 0x4c);
static_assert(offsetof(RenderDraw, instanceDataOffset)   == 0x50);
static_assert(offsetof(RenderDraw, numInstances)         == 0x54);
static_assert(offsetof(RenderDraw, instanceDataStride)   == 0x58);
static_assert(offsetof(RenderDraw, startIndirect)        == 0x5a);
static_assert(offsetof(RenderDraw, numIndirect)          == 0x5c);
static_assert(offsetof(RenderDraw, numMatrices)          == 0x5e);
static_assert(offsetof(RenderDraw, scissor)              == 0x60);
static_assert(offsetof(RenderDraw, submitFlags)          == 0x62);
static_assert(offsetof(RenderDraw, streamMask)           == 0x63);
static_assert(offsetof(RenderDraw, uniformIdx)           == 0x64);
static_assert(offsetof(RenderDraw, depthBias)            == 0x68);
static_assert(offsetof(RenderDraw, slopeScaledDepthBias) == 0x6c);
static_assert(offsetof(RenderDraw, depthBiasClamp)       == 0x70);
static_assert(offsetof(RenderDraw, indexBuffer)          == 0x74);
static_assert(offsetof(RenderDraw, instanceDataBuffer)   == 0x76);
static_assert(offsetof(RenderDraw, indirectBuffer)       == 0x78);
static_assert(offsetof(RenderDraw, occlusionQuery)       == 0x7a);
static_assert(sizeof(RenderDraw) == 0x80);

// Evidence: GL::submit 0x135ce968..0x135cf2d8
struct RenderCompute {
    uint32_t           uniformBegin;   // +0x00 (0x135ce970)
    uint32_t           uniformEnd;     // +0x04 (0x135ce970)
    uint32_t           matrix;         // +0x08 (0x135cea94, 0x135ceb5c)
    VertexBufferHandle indirectBuffer; // +0x0c (0xffff = direct dispatch; 0x135cf1f0)
    uint16_t           _pad0e;         // +0x0e
    uint32_t           numX;           // +0x10 (0x135cf21c)
    uint32_t           numY;           // +0x14 (0x135cf21c)
    uint32_t           numZ;           // +0x18 (0x135cf224)
    uint16_t           startIndirect;  // +0x1c (scaled << 5; 0x135cf294)
    uint16_t           numIndirect;    // +0x1e (0xffff = whole buffer/32; 0x135cf278)
    uint16_t           numMatrices;    // +0x20 (0x135ceb54)
    uint8_t            uniformIdx;     // +0x22 (0x135ce96c)
    uint8_t            submitFlags;    // +0x23
    uint8_t            _pad24[0x5c];   // +0x24..+0x7f
};
static_assert(offsetof(RenderCompute, uniformBegin)   == 0x00);
static_assert(offsetof(RenderCompute, uniformEnd)     == 0x04);
static_assert(offsetof(RenderCompute, matrix)         == 0x08);
static_assert(offsetof(RenderCompute, indirectBuffer) == 0x0c);
static_assert(offsetof(RenderCompute, numX)           == 0x10);
static_assert(offsetof(RenderCompute, numY)           == 0x14);
static_assert(offsetof(RenderCompute, numZ)           == 0x18);
static_assert(offsetof(RenderCompute, startIndirect)  == 0x1c);
static_assert(offsetof(RenderCompute, numIndirect)    == 0x1e);
static_assert(offsetof(RenderCompute, numMatrices)    == 0x20);
static_assert(offsetof(RenderCompute, uniformIdx)     == 0x22);
static_assert(sizeof(RenderCompute) == 0x80);

union RenderItem {
    RenderDraw    draw;
    RenderCompute compute;
};
static_assert(sizeof(RenderItem) == 0x80);

// ---------------------------------------------------------------------------
// 6. RenderBind & Binding (Frame + 0x8c4700 -> RenderBind*, stride 0x500)
// ---------------------------------------------------------------------------
// Evidence: GL::submit 0x135cd930..0x135cdb9c (draw), 0x135ce758..0x135ce948 (compute)
enum class BindingType : uint8_t {
    Image         = 0, // glBindImageTexture (0x135ce848/0x135ce8a4)
    IndexBuffer   = 1, // GL_SHADER_STORAGE_BUFFER from m_indexBuffers (0x135cdb20, 0x135ce84c)
    VertexBuffer  = 2, // GL_SHADER_STORAGE_BUFFER from m_vertexBuffers (0x135cda64, 0x135ce7c0)
    Texture       = 3, // glActiveTexture + glBindTexture (0x135cdab0, 0x135ce7d0)
    StorageBuffer = 4, // Fork-only: GL_SHADER_STORAGE_BUFFER from m_storageBuffers (0x135cdaaa, 0x135ce7c8)
    Sampler       = 9, // Fork-only: detached sampler override via stageBitmask (0x135cd968)
};

// NOTE (vs 1.26.52.3): stageBitmask (+0x0c, 4B) was inserted in 1.26.60+, growing
// Binding from 0x10 -> 0x14 bytes and RenderBind from 0x400 -> 0x500 bytes.
struct Binding {
    uint32_t flags;        // +0x00 (sampler flags; bit 29 = 0x20000000 -> use texture default; 0x135cdacc, 0x135ce7ec)
    uint32_t _reserved04;  // +0x04..+0x07
    uint16_t _reserved08;  // +0x08..+0x09
    uint16_t idx;          // +0x0a (resource handle, 0xffff = unused; 0x135cda14, 0x135ce7a8)
    uint32_t stageBitmask; // +0x0c (when type == Sampler(9), bits 0..31 select target texture stages; 0x135cd974)
    uint8_t  format;       // +0x10 (Image format index; 0x135ce8f0)
    uint8_t  access;       // +0x11 (Image Access::Enum; 0x135ce8ec)
    uint8_t  mip;          // +0x12 (Image mip level; 0x135ce914)
    uint8_t  type;         // +0x13 (BindingType; 0x135cd968, 0x135cda28, 0x135ce7b4)
};
static_assert(offsetof(Binding, flags)        == 0x00);
static_assert(offsetof(Binding, idx)          == 0x0a);
static_assert(offsetof(Binding, stageBitmask) == 0x0c);
static_assert(offsetof(Binding, format)       == 0x10);
static_assert(offsetof(Binding, access)       == 0x11);
static_assert(offsetof(Binding, mip)          == 0x12);
static_assert(offsetof(Binding, type)         == 0x13);
static_assert(sizeof(Binding) == 0x14);

struct RenderBind {
    Binding bind[kMaxTextureSamplers]; // 64 x 0x14 = 0x500 bytes
};
static_assert(sizeof(RenderBind) == 0x500);

// ---------------------------------------------------------------------------
// 7. UniformBuffer Encoding
// ---------------------------------------------------------------------------
// Evidence: rendererUpdateUniforms @ 0x135b3e9c..0x135b4008, table @ 0x25b1108, Frame::create @ 0x135af838..0x135af878
enum class UniformType : uint32_t {
    Sampler = 0, // 4 bytes  (table[0] = 4)
    End     = 1, // 0 bytes  (table[1] = 0; terminator opcode == 1 at 0x135b3f40)
    Vec4    = 2, // 16 bytes (table[2] = 16)
    Mat3    = 3, // 36 bytes (table[3] = 36)
    Mat4    = 4, // 64 bytes (table[4] = 64)
    Count   = 5, // 1 byte   (table[5] = 1; used by Marker: type > 4 -> slot 48 setMarker at 0x135b3f5c)
};

inline constexpr uint32_t kUniformTypeSize[6] = { 4, 0, 16, 36, 64, 1 };

struct UniformBufferHeader {
    uint32_t size; // +0x00 (default 0x100000 = 1 MiB, 0x135af86c)
    uint32_t pos;  // +0x04 (0x135af878)
    // Followed immediately at +0x08 by uint8_t buffer[size] (0x135b3ef4: add x26, x1, #8)
};
static_assert(offsetof(UniformBufferHeader, size) == 0x00);
static_assert(offsetof(UniformBufferHeader, pos)  == 0x04);
static_assert(sizeof(UniformBufferHeader) == 0x08);

namespace uniform_opcode {
    // 32-bit record header word layout (evidence: 0x135b3f40..0x135b3fcc):
    //   bit  0      : copy (1 = inline data at pos+4, 0 = uint64_t pointer at pos+4)
    //   bits 1..10  : num  (10-bit element count, ubfx w9, w25, #1, #0xa)
    //   bits 11..26 : loc  (16-bit UniformHandle, ubfx x24, x25, #0xb, #0x15 + uxth)
    //   bits 27..31 : type (5-bit UniformType, ubfx x10, x25, #0x1b, #5)
    inline constexpr uint32_t kEndOpcode = 1U;

    inline bool        isCopy(uint32_t op)   { return (op & 1U) != 0; }
    inline uint16_t    num(uint32_t op)      { return static_cast<uint16_t>((op >> 1) & 0x3ffU); }
    inline uint16_t    handle(uint32_t op)   { return static_cast<uint16_t>((op >> 11) & 0xffffU); }
    inline UniformType type(uint32_t op)     { return static_cast<UniformType>((op >> 27) & 0x1fU); }
    inline uint32_t    byteSize(uint32_t op) {
        const uint32_t t = (op >> 27) & 0x1fU;
        const uint32_t elem = (t < 6U) ? kUniformTypeSize[t] : 0U;
        return elem * num(op);
    }
} // namespace uniform_opcode

// ---------------------------------------------------------------------------
// 8. CommandBuffer & Pre/Post Command Opcodes
// ---------------------------------------------------------------------------
// Evidence: Context::rendererExecCommands @ 0x135b24bc..0x135b3e9c,
//           jump table @ 0x25b1078 (base 0x135b2570, 40 entries for opcodes 1..40).
// Every field read aligns m_pos to alignof(T) before memcpy(dst, m_buffer + m_pos, sizeof(T)).
enum class CommandOpcode : uint8_t {
    RendererInit              = 0x00, // Handled when m_renderCtx == nullptr (0x135b3cb0..0x135b3e64)
    RendererShutdownBegin     = 0x01, // Clears m_rendererInitialized (0x135b25ec)
    CreateVertexLayout        = 0x02, // -> slot 13 (+0x068)
    CreateIndexBuffer         = 0x03, // -> slot 11 (+0x058)
    CreateVertexBuffer        = 0x04, // -> slot 15 (+0x078)
    CreateDynamicIndexBuffer  = 0x05, // -> slot 17 (+0x088)
    UpdateDynamicIndexBuffer  = 0x06, // -> slot 18 (+0x090)
    CreateDynamicVertexBuffer = 0x07, // -> slot 20 (+0x0a0)
    UpdateDynamicVertexBuffer = 0x08, // -> slot 21 (+0x0a8)
    Noop09                    = 0x09, // Loops directly to 0x135b25ac
    CreateBottomLevelAS       = 0x0a, // Fork-only (RTX BLAS) -> slot 56 (+0x1c0)
    CreateOrUpdateTopLevelAS  = 0x0b, // Fork-only (RTX TLAS) -> slot 57 (+0x1c8)
    CreateShader              = 0x0c, // -> slot 23 (+0x0b8)
    CreateProgram             = 0x0d, // -> slot 25 (+0x0c8)
    CreateTexture             = 0x0e, // -> slot 27 (+0x0d8)
    CreateStorageBuffer       = 0x0f, // Fork-only -> slot 37 (+0x128)
    UpdateTexture             = 0x10, // Batched -> rendererUpdateTexture -> slots 28/29/30
    ResizeTexture             = 0x11, // -> slot 32 (+0x100)
    CreateTextureFromExternal = 0x12, // Fork-only -> slot 36 (+0x120)
    UpdateStorageBuffer       = 0x13, // Fork-only -> slot 38 (+0x130)
    CreateFrameBuffer         = 0x14, // -> slot 40 (+0x140 attachments) or slot 41 (+0x148 window)
    CreateUniform             = 0x15, // -> slot 43 (+0x158)
    UpdateViewName            = 0x16, // -> slot 46 (+0x170)
    InvalidateOcclusionQuery  = 0x17, // -> slot 49 (+0x188)
    SetName                   = 0x18, // -> slot 50 (+0x190)
    End                       = 0x19, // Flushes texture updates & returns (0x135b3d3c)
    RendererShutdownEnd       = 0x1a, // Destroys m_renderCtx, sets m_exit, flushes & returns (0x135b3d04)
    DestroyVertexLayout       = 0x1b, // -> slot 14 (+0x070)
    DestroyIndexBuffer        = 0x1c, // -> slot 12 (+0x060)
    DestroyVertexBuffer       = 0x1d, // -> slot 16 (+0x080)
    DestroyDynamicIndexBuffer = 0x1e, // -> slot 19 (+0x098)
    DestroyDynamicVertexBuffer= 0x1f, // -> slot 22 (+0x0b0)
    DestroyShader             = 0x20, // -> slot 24 (+0x0c0)
    DestroyProgram            = 0x21, // -> slot 26 (+0x0d0)
    DestroyTexture            = 0x22, // -> slot 35 (+0x118)
    DestroyStorageBuffer      = 0x23, // Fork-only -> slot 39 (+0x138)
    DestroyFrameBuffer        = 0x24, // -> slot 42 (+0x150)
    DestroyUniform            = 0x25, // -> slot 44 (+0x160)
    DestroyAccelStruct        = 0x26, // Fork-only (RTX) -> slot 58 (+0x1d0)
    ReadTexture               = 0x27, // -> slot 31 (+0x0f8)
    RequestScreenShot         = 0x28, // -> slot 45 (+0x168)
};

struct CommandBuffer {
    uint32_t pos;                           // +0x00000 (0x135b24f8)
    uint32_t size;                          // +0x00004
    uint8_t  buffer[kCommandBufferCapacity]; // +0x00008 (0x135b2548: add x25, x19, #8)
};
static_assert(offsetof(CommandBuffer, pos)    == 0x00000);
static_assert(offsetof(CommandBuffer, size)   == 0x00004);
static_assert(offsetof(CommandBuffer, buffer) == 0x00008);
static_assert(sizeof(CommandBuffer) == 0x40008);

// ---------------------------------------------------------------------------
// 9. BlitItem, MatrixCache, RectCache, and Frame (1.26.70.3)
// ---------------------------------------------------------------------------
// Evidence: GL::blit @ 0x135caf5c..0x135cb048 (stride 0x40 at Frame + 0x945780)
struct BlitItem {
    uint16_t      srcX;      // +0x00 (0x135cb024)
    uint16_t      srcY;      // +0x02 (0x135cb02c)
    uint16_t      srcZ;      // +0x04 (0x135cb044)
    uint16_t      dstX;      // +0x06 (0x135cb03c)
    uint16_t      dstY;      // +0x08 (0x135cb040)
    uint16_t      dstZ;      // +0x0a
    uint16_t      width;     // +0x0c (0x135cb028)
    uint16_t      height;    // +0x0e (0x135cb038)
    uint16_t      depth;     // +0x10
    uint8_t       srcMip;    // +0x12
    uint8_t       dstMip;    // +0x13
    TextureHandle src;       // +0x14 (0x135cb000)
    TextureHandle dst;       // +0x16 (0x135cb014)
    uint8_t       _pad[0x28];// +0x18..+0x3f (stride 0x40 verified at 0x135cafec: lsl #6)
};
static_assert(offsetof(BlitItem, srcX)   == 0x00);
static_assert(offsetof(BlitItem, srcY)   == 0x02);
static_assert(offsetof(BlitItem, srcZ)   == 0x04);
static_assert(offsetof(BlitItem, dstX)   == 0x06);
static_assert(offsetof(BlitItem, dstY)   == 0x08);
static_assert(offsetof(BlitItem, width)  == 0x0c);
static_assert(offsetof(BlitItem, height) == 0x0e);
static_assert(offsetof(BlitItem, src)    == 0x14);
static_assert(offsetof(BlitItem, dst)    == 0x16);
static_assert(sizeof(BlitItem) == 0x40);

// Evidence: GL::submit 0x135cbdc0/0x135cbddc (MatrixCache at 0x9557c0), 0x135cbd7c (RectCache at 0xd557d0)
struct MatrixCache {
    Matrix4  cache[kMaxDrawCalls]; // +0x000000..+0x3fffff (4 MiB)
    uint32_t num;                  // +0x400000
    uint32_t _pad[3];              // +0x400004..+0x40000f
};
static_assert(sizeof(MatrixCache) == 0x400010);

struct RectCache {
    Rect     cache[kMaxDrawCalls]; // +0x00000..+0x7ffff (512 KiB)
    uint32_t num;                  // +0x80000
    uint32_t _pad[3];              // +0x80004..+0x8000f
};
static_assert(sizeof(RectCache) == 0x80010);

// Evidence: Frame::create @ 0x135af7d8..0x135af8a0, GL::submit @ 0x135cc04c
struct GuardedBindArray {
    RenderBind* data;     // +0x00 (points to 65536 * 0x500 = 80 MiB guarded buffer)
    uint32_t    capacity; // +0x08 (0x10000 = 65536, 0x135af898..0x135af8a0)
    uint32_t    _pad0c;
};
static_assert(offsetof(GuardedBindArray, data)     == 0x00);
static_assert(offsetof(GuardedBindArray, capacity) == 0x08);

// Full Frame layout in 1.26.70.3.
// Uninspected sub-regions (free-handle queues, TextVideoMem, PerfStats tail) are
// represented as explicit byte padding so every verified offset is enforced by static_assert.
struct Frame {
    uint16_t               viewRemap[kMaxViews];           // +0x000000 (0x135ad1cc, 0x135cbfb8)
    float                  colorPalette[16][4];            // +0x000200 (border color palette; 0x135cbdd4, 0x135ce828)
    View                   view[kMaxViews];                // +0x000300 (256 x 0x240; 0x135cb9cc, 0x135cc1b8)
    int32_t                occlusion[kMaxViews];           // +0x024300 (256 x 4B; 0x135cbd4c/0x135cbd70, 0x135cf3f8)
    uint64_t               sortKeys[kMaxDrawCalls];        // +0x024700 (65536 x 8B; 0x135cbcfc, 0x135ad1ac)
    uint16_t               sortValues[kMaxDrawCalls];      // +0x0a4700 (65536 x 2B; 0x135cbd18, 0x135ad2a4)
    RenderItem             renderItem[kMaxDrawCalls];      // +0x0c4700 (65536 x 0x80; 0x135cbd30, 0x135cc248)
    GuardedBindArray       renderItemBind;                 // +0x8c4700 (0x135af7d8, 0x135cc04c)
    uint8_t                _gap_8c4710[0x80038];           // +0x8c4710..+0x944747 (guarded array metadata + auxiliary table)
    uint32_t               blitKeys[kMaxBlitItems];        // +0x944748 (1024 x 4B; 0x135ad1a4, 0x135caff0)
    uint8_t                _gap_945748[0x38];              // +0x945748..+0x94577f
    BlitItem               blitItem[kMaxBlitItems];        // +0x945780 (1024 x 0x40; 0x135cafbc/0x135cafec)
    uint8_t                _gap_955780[0x40];              // +0x955780..+0x9557bf
    MatrixCache            matrixCache;                    // +0x9557c0 (0x135cbdc0/0x135cbddc)
    RectCache              rectCache;                      // +0xd557d0 (0x135cbd7c)
    UniformBufferHeader**  uniformBuffer;                  // +0xdd57e0 (0x135cb3b4, 0x135cccd8, 0x135af820)
    uint32_t               numRenderItems;                 // +0xdd57e8 (0x135ad1f0, 0x135cbcec)
    uint16_t               numBlitItems;                   // +0xdd57ec (0x135ad2b8, 0x135cafa4)
    uint16_t               _pad_dd57ee;                    // +0xdd57ee
    uint32_t               iboffset;                       // +0xdd57f0 (0x135cb758)
    uint32_t               vboffset;                       // +0xdd57f4 (0x135cb808)
    TransientIndexBuffer*  transientIb;                    // +0xdd57f8 (0x135cb768)
    TransientVertexBuffer* transientVb;                    // +0xdd5800 (0x135cb82c)
    Resolution             resolution;                     // +0xdd5808 (width +0xdd5808, height +0xdd580c, reset +0xdd5810)
    uint32_t               debug;                          // +0xdd5814 (0x135cbbc8, 0x135cf8a0)
    CommandBuffer          cmdPre;                         // +0xdd5818 (0x135aded0)
    CommandBuffer          cmdPost;                        // +0xe15820 (0x135adf1c)
    uint8_t                _gap_e55828[0x275b8];           // +0xe55828..+0xe7cddf (free handles, textVideoMem, etc.)
    uint8_t                perfStatsHead[0x60];            // +0xe7cde0 (0x135cb804/0x135cb810; cpuTimeBegin +0xe7cdf0, End +0xe7cdf8, Freq +0xe7ce00)
    int64_t                perfWaitRender;                 // +0xe7ce40 (0x135adea4)
    uint8_t                _gap_e7ce48[0x48];              // +0xe7ce48..+0xe7ce8f
    uint32_t               numPrims[5];                    // +0xe7ce90 (20B = 5 primitive types; 0x135cf884, Noop::submit 0x135d5b20)
    uint8_t                _gap_e7cea4[0x24];              // +0xe7cea4..+0xe7cec7
    uint8_t                viewStatsBase[0x13800];         // +0xe7cec8 (256 x 0x138 ViewStats; 0x135cbd54, 0x135cc0b8)
    uint8_t                _gap_e906c8[0x0000];
    int64_t                waitSubmit;                     // +0xe906c8 (0x135ade88..0x135ade94, 0x135cb704)
    uint8_t                _gap_e906d0[0x2a9];             // +0xe906d0..+0xe90978
    uint8_t                capture;                        // +0xe90979 (0x135adeb8..0x135adec0)
    uint8_t                _tail_pad[6];                   // align to 8B
};

static_assert(offsetof(Frame, viewRemap)      == 0x000000);
static_assert(offsetof(Frame, colorPalette)   == 0x000200);
static_assert(offsetof(Frame, view)           == 0x000300);
static_assert(offsetof(Frame, occlusion)      == 0x024300);
static_assert(offsetof(Frame, sortKeys)       == 0x024700);
static_assert(offsetof(Frame, sortValues)     == 0x0a4700);
static_assert(offsetof(Frame, renderItem)     == 0x0c4700);
static_assert(offsetof(Frame, renderItemBind) == 0x8c4700);
static_assert(offsetof(Frame, blitKeys)       == 0x944748);
static_assert(offsetof(Frame, blitItem)       == 0x945780);
static_assert(offsetof(Frame, matrixCache)    == 0x9557c0);
static_assert(offsetof(Frame, rectCache)      == 0xd557d0);
static_assert(offsetof(Frame, uniformBuffer)  == 0xdd57e0);
static_assert(offsetof(Frame, numRenderItems) == 0xdd57e8);
static_assert(offsetof(Frame, numBlitItems)   == 0xdd57ec);
static_assert(offsetof(Frame, iboffset)       == 0xdd57f0);
static_assert(offsetof(Frame, vboffset)       == 0xdd57f4);
static_assert(offsetof(Frame, transientIb)    == 0xdd57f8);
static_assert(offsetof(Frame, transientVb)    == 0xdd5800);
static_assert(offsetof(Frame, resolution)     == 0xdd5808);
static_assert(offsetof(Frame, debug)          == 0xdd5814);
static_assert(offsetof(Frame, cmdPre)         == 0xdd5818);
static_assert(offsetof(Frame, cmdPost)        == 0xe15820);
static_assert(offsetof(Frame, perfStatsHead)  == 0xe7cde0);
static_assert(offsetof(Frame, perfWaitRender) == 0xe7ce40);
static_assert(offsetof(Frame, numPrims)       == 0xe7ce90);
static_assert(offsetof(Frame, viewStatsBase)  == 0xe7cec8);
static_assert(offsetof(Frame, waitSubmit)     == 0xe906c8);
static_assert(offsetof(Frame, capture)        == 0xe90979);

// ---------------------------------------------------------------------------
// 10. RendererContextI 59-Slot Vtable (vptr 0x13fffa88 in 1.26.70.3)
// ---------------------------------------------------------------------------
struct RendererContextI;
struct ClearQuad;
struct TextVideoMemBlitter;
struct StringView {
    const char* ptr;
    int32_t     len;
    int32_t     _pad;
};

enum class RendererSlot : uint32_t {
    DtorComplete              = 0,  // +0x000
    DtorDeleting              = 1,  // +0x008
    GetRendererType           = 2,  // +0x010
    GetShaderVersion          = 3,  // +0x018 (fork-only)
    GetMaxShaderVersion       = 4,  // +0x020 (fork-only; base forwards to slot 3)
    GetRendererName           = 5,  // +0x028
    IsDeviceRemoved           = 6,  // +0x030
    Flip                      = 7,  // +0x038
    PreDeviceCheck            = 8,  // +0x040 (fork-only; no-op in GL/Noop)
    SuspendContext            = 9,  // +0x048 (fork-only; EGL surface/ctx suspend)
    ResumeContext             = 10, // +0x050 (fork-only; EGL surface/ctx resume)
    CreateIndexBuffer         = 11, // +0x058
    DestroyIndexBuffer        = 12, // +0x060
    CreateVertexLayout        = 13, // +0x068
    DestroyVertexLayout       = 14, // +0x070
    CreateVertexBuffer        = 15, // +0x078
    DestroyVertexBuffer       = 16, // +0x080
    CreateDynamicIndexBuffer  = 17, // +0x088
    UpdateDynamicIndexBuffer  = 18, // +0x090
    DestroyDynamicIndexBuffer = 19, // +0x098
    CreateDynamicVertexBuffer = 20, // +0x0a0
    UpdateDynamicVertexBuffer = 21, // +0x0a8
    DestroyDynamicVertexBuffer= 22, // +0x0b0
    CreateShader              = 23, // +0x0b8
    DestroyShader             = 24, // +0x0c0
    CreateProgram             = 25, // +0x0c8
    DestroyProgram            = 26, // +0x0d0
    CreateTexture             = 27, // +0x0d8
    UpdateTextureBegin        = 28, // +0x0e0
    UpdateTexture             = 29, // +0x0e8
    UpdateTextureEnd          = 30, // +0x0f0
    ReadTexture               = 31, // +0x0f8
    ResizeTexture             = 32, // +0x100
    OverrideInternal          = 33, // +0x108 (fork adds bool external arg)
    GetInternal               = 34, // +0x110
    DestroyTexture            = 35, // +0x118
    CreateTextureFromExternal = 36, // +0x120 (fork-only)
    CreateStorageBuffer       = 37, // +0x128 (fork-only)
    UpdateStorageBuffer       = 38, // +0x130 (fork-only)
    DestroyStorageBuffer      = 39, // +0x138 (fork-only)
    CreateFrameBufferAttach   = 40, // +0x140
    CreateFrameBufferWindow   = 41, // +0x148
    DestroyFrameBuffer        = 42, // +0x150
    CreateUniform             = 43, // +0x158
    DestroyUniform            = 44, // +0x160
    RequestScreenShot         = 45, // +0x168
    UpdateViewName            = 46, // +0x170
    UpdateUniform             = 47, // +0x178 (fork adds void* cmdCtx arg in x1)
    SetMarker                 = 48, // +0x180 (fork adds void* cmdCtx arg in x1)
    InvalidateOcclusionQuery  = 49, // +0x188
    SetName                   = 50, // +0x190
    Submit                    = 51, // +0x198
    BlitSetup                 = 52, // +0x1a0
    BlitRender                = 53, // +0x1a8
    PostFlipFlush             = 54, // +0x1b0 (fork-only; gated by reset bit 23)
    CopyOrSkinVertexBuffer    = 55, // +0x1b8 (fork-only; 0x135b9dc8)
    CreateBottomLevelAS       = 56, // +0x1c0 (fork-only; RTX BLAS)
    CreateOrUpdateTopLevelAS  = 57, // +0x1c8 (fork-only; RTX TLAS)
    DestroyAccelStruct        = 58, // +0x1d0 (fork-only; RTX AS destroy)
    Count                     = 59,
};

// Explicit C-ABI function-pointer mirror of the 59-slot ARM64 vtable.
// Use in M0 passthrough proxy or M2+ Vulkan backend vtable construction.
struct RendererContextVtable {
    void         (*dtorComplete)(RendererContextI*);                                                                        // 00 +0x000
    void         (*dtorDeleting)(RendererContextI*);                                                                        // 01 +0x008
    RendererType (*getRendererType)(const RendererContextI*);                                                               // 02 +0x010
    uint64_t     (*getShaderVersion)(const RendererContextI*);                                                              // 03 +0x018
    uint64_t     (*getMaxShaderVersion)(const RendererContextI*);                                                           // 04 +0x020
    const char*  (*getRendererName)(const RendererContextI*);                                                               // 05 +0x028
    bool         (*isDeviceRemoved)(RendererContextI*);                                                                     // 06 +0x030
    void         (*flip)(RendererContextI*);                                                                                // 07 +0x038
    void         (*preDeviceCheck)(RendererContextI*);                                                                      // 08 +0x040
    void         (*suspendContext)(RendererContextI*);                                                                      // 09 +0x048
    void         (*resumeContext)(RendererContextI*);                                                                       // 10 +0x050
    void         (*createIndexBuffer)(RendererContextI*, IndexBufferHandle, const Memory*, uint16_t flags);                 // 11 +0x058
    void         (*destroyIndexBuffer)(RendererContextI*, IndexBufferHandle);                                               // 12 +0x060
    void         (*createVertexLayout)(RendererContextI*, VertexLayoutHandle, const VertexLayout&);                         // 13 +0x068
    void         (*destroyVertexLayout)(RendererContextI*, VertexLayoutHandle);                                             // 14 +0x070
    void         (*createVertexBuffer)(RendererContextI*, VertexBufferHandle, const Memory*, VertexLayoutHandle, uint16_t); // 15 +0x078
    void         (*destroyVertexBuffer)(RendererContextI*, VertexBufferHandle);                                             // 16 +0x080
    void         (*createDynamicIndexBuffer)(RendererContextI*, IndexBufferHandle, uint32_t size, uint16_t flags);          // 17 +0x088
    void         (*updateDynamicIndexBuffer)(RendererContextI*, IndexBufferHandle, uint32_t offset, uint32_t size, const Memory*); // 18 +0x090
    void         (*destroyDynamicIndexBuffer)(RendererContextI*, IndexBufferHandle);                                        // 19 +0x098
    void         (*createDynamicVertexBuffer)(RendererContextI*, VertexBufferHandle, uint32_t size, uint16_t flags);        // 20 +0x0a0
    void         (*updateDynamicVertexBuffer)(RendererContextI*, VertexBufferHandle, uint32_t offset, uint32_t size, const Memory*); // 21 +0x0a8
    void         (*destroyDynamicVertexBuffer)(RendererContextI*, VertexBufferHandle);                                      // 22 +0x0b0
    void         (*createShader)(RendererContextI*, ShaderHandle, const Memory*);                                           // 23 +0x0b8
    void         (*destroyShader)(RendererContextI*, ShaderHandle);                                                         // 24 +0x0c0
    void         (*createProgram)(RendererContextI*, ProgramHandle, ShaderHandle vsh, ShaderHandle fsh);                    // 25 +0x0c8
    void         (*destroyProgram)(RendererContextI*, ProgramHandle);                                                       // 26 +0x0d0
    void*        (*createTexture)(RendererContextI*, TextureHandle, const Memory*, uint32_t flags, uint8_t skip, const void* external); // 27 +0x0d8
    void         (*updateTextureBegin)(RendererContextI*, TextureHandle, uint8_t side, uint8_t mip);                        // 28 +0x0e0
    void         (*updateTexture)(RendererContextI*, TextureHandle, uint8_t side, uint8_t mip, const Rect&, uint16_t z, uint16_t depth, uint16_t pitch, const Memory*); // 29 +0x0e8
    void         (*updateTextureEnd)(RendererContextI*);                                                                    // 30 +0x0f0
    void         (*readTexture)(RendererContextI*, TextureHandle, void* data, uint8_t mip);                                 // 31 +0x0f8
    void         (*resizeTexture)(RendererContextI*, TextureHandle, uint16_t width, uint16_t height, uint8_t numMips, uint16_t numLayers); // 32 +0x100
    void         (*overrideInternal)(RendererContextI*, TextureHandle, uintptr_t ptr, bool externalOes);                    // 33 +0x108
    uintptr_t    (*getInternal)(RendererContextI*, TextureHandle);                                                          // 34 +0x110
    void         (*destroyTexture)(RendererContextI*, TextureHandle);                                                       // 35 +0x118
    void         (*createTextureFromExternal)(RendererContextI*, TextureHandle, uint32_t flags, const void* res, const void* aux); // 36 +0x120
    void         (*createStorageBuffer)(RendererContextI*, StorageBufferHandle, uint32_t size, uint32_t stride, uint16_t flags);   // 37 +0x128
    void         (*updateStorageBuffer)(RendererContextI*, StorageBufferHandle, uint32_t offset, const Memory*);            // 38 +0x130
    void         (*destroyStorageBuffer)(RendererContextI*, StorageBufferHandle);                                           // 39 +0x138
    void         (*createFrameBufferAttach)(RendererContextI*, FrameBufferHandle, uint8_t num, const Attachment*);          // 40 +0x140
    void         (*createFrameBufferWindow)(RendererContextI*, FrameBufferHandle, void* nwh, uint16_t width, uint16_t height, uint32_t depthFormat); // 41 +0x148
    void         (*destroyFrameBuffer)(RendererContextI*, FrameBufferHandle);                                               // 42 +0x150
    void         (*createUniform)(RendererContextI*, UniformHandle, UniformType type, uint16_t num, const char* name);      // 43 +0x158
    void         (*destroyUniform)(RendererContextI*, UniformHandle);                                                       // 44 +0x160
    void         (*requestScreenShot)(RendererContextI*, FrameBufferHandle, const char* filePath);                          // 45 +0x168
    void         (*updateViewName)(RendererContextI*, uint16_t viewId, const char* name);                                   // 46 +0x170
    void         (*updateUniform)(RendererContextI*, void* cmdCtx, uint16_t loc, const void* data, uint32_t size);          // 47 +0x178
    void         (*setMarker)(RendererContextI*, void* cmdCtx, const char* marker, uint16_t len);                           // 48 +0x180
    void         (*invalidateOcclusionQuery)(RendererContextI*, OcclusionQueryHandle);                                      // 49 +0x188
    void         (*setName)(RendererContextI*, TypedHandle handle, const char* name);                                       // 50 +0x190
    void         (*submit)(RendererContextI*, Frame* render, ClearQuad& clearQuad, TextVideoMemBlitter& blitter);           // 51 +0x198
    void         (*blitSetup)(RendererContextI*, TextVideoMemBlitter& blitter);                                             // 52 +0x1a0
    void         (*blitRender)(RendererContextI*, TextVideoMemBlitter& blitter, uint32_t numIndices);                       // 53 +0x1a8
    void         (*postFlipFlush)(RendererContextI*);                                                                       // 54 +0x1b0
    void         (*copyOrSkinVertexBuffer)(RendererContextI*, VertexBufferHandle dstVb, uint32_t dstOff, VertexBufferHandle srcVb, uint32_t srcOff, uint16_t arg5, uint32_t arg6, uint64_t arg7, const StringView& name); // 55 +0x1b8
    void         (*createBottomLevelAS)(RendererContextI*, AccelStructHandle, VertexBufferHandle vb, VertexLayoutHandle layout, uint32_t numVerts, uint32_t startVert, IndexBufferHandle ib, uint32_t numIndices, uint32_t startIdxBytes, uint16_t indexSize, uint16_t flags); // 56 +0x1c0
    void         (*createOrUpdateTopLevelAS)(RendererContextI*, AccelStructHandle, uint32_t countOrFlags, const Memory*);   // 57 +0x1c8
    void         (*destroyAccelStruct)(RendererContextI*, AccelStructHandle);                                               // 58 +0x1d0
};
static_assert(sizeof(RendererContextVtable) == kRendererVtableSlotCount * sizeof(void*));
static_assert(offsetof(RendererContextVtable, flip)   == 7  * sizeof(void*));
static_assert(offsetof(RendererContextVtable, submit) == 51 * sizeof(void*));
static_assert(offsetof(RendererContextVtable, destroyAccelStruct) == 58 * sizeof(void*));

struct RendererContextI {
    const RendererContextVtable* vptr;
};

} // namespace wyvern::abi::rd_1_26_70
