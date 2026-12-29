// Direct3D 8 (XDK 5849) entry points the title calls, implemented on the host renderer.
// Resource creation, locking and the XG helpers stay recompiled: they only manage memory.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <set>
#include <tuple>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#include "core/diag.h"
#include "gpu/backend.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"
#include "xdk/layout.h"

using namespace kernel;

// configs written before the SDK knew the name
#ifndef SYM_D3DDevice_BeginPush
#define SYM_D3DDevice_BeginPush FFFFFE00
#define HAS_D3DDevice_BeginPush 0
#endif
#ifndef SYM_D3DDevice_EndPush
#define SYM_D3DDevice_EndPush FFFFFE01
#define HAS_D3DDevice_EndPush 0
#endif
#ifndef HAS_D3D_FvfShader
#define HAS_D3D_FvfShader 0
#endif
#ifndef SYM_D3DDevice_SetPalette
#define SYM_D3DDevice_SetPalette FFFFFE02
#define HAS_D3DDevice_SetPalette 0
#endif
// conkerlnr: names of this title's D3D8LTCG build
#ifndef SYM_D3D_FlushWriteCombine
#define SYM_D3D_FlushWriteCombine FFFFFE04
#define HAS_D3D_FlushWriteCombine 0
#endif
#ifndef SYM_D3D_SetDirtyState
#define SYM_D3D_SetDirtyState FFFFFE05
#define HAS_D3D_SetDirtyState 0
#endif
#ifndef SYM_D3D_SetVertexInputs
#define SYM_D3D_SetVertexInputs FFFFFE06
#define HAS_D3D_SetVertexInputs 0
#endif
#ifndef SYM_D3DDevice_SetRenderTargetFast
#define SYM_D3DDevice_SetRenderTargetFast FFFFFE07
#define HAS_D3DDevice_SetRenderTargetFast 0
#endif
#ifndef SYM_D3D_StaticVertexShader
#define SYM_D3D_StaticVertexShader 0
#define HAS_D3D_StaticVertexShader 0
#endif
#ifndef SYM_D3DDevice_GetVertexShaderFunction
#define SYM_D3DDevice_GetVertexShaderFunction FFFFFE03
#define HAS_D3DDevice_GetVertexShaderFunction 0
#endif

namespace d3d {

namespace {

// A/B switch: 0 draws on the title's thread, as before
#ifndef XBE_RENDER_THREAD
#define XBE_RENDER_THREAD 1
#endif
constexpr bool kRenderThread = XBE_RENDER_THREAD;

// D3D globals of this build
constexpr uint32_t kDevice = SYM(D3D_Device);        // the static CDevice, g_pDevice points at it
constexpr uint32_t kDevicePtr = SYM(D3D_pDevice);
constexpr uint32_t kIndexData = SYM(D3D_IndexData);  // index data base the inline draws read
constexpr uint32_t kDirtyFlags = SYM(D3D_DirtyFlags);
constexpr uint32_t kTextureState = SYM(D3D_DeferredTextureState);  // [4][32]
constexpr uint32_t kRenderState = SYM(D3D_RenderState);            // [166]
constexpr uint32_t kStreams = SYM(D3D_Streams);                    // [16] stride, offset, buffer
constexpr uint32_t kSimpleEncode = SYM(D3D_SimpleRenderStateEncode);

// CDevice fields mirrored so the recompiled getters and resource code see what the XDK would
constexpr uint32_t kDevPush = XDK_CDevice_Push, kDevThreshold = XDK_CDevice_PushThreshold,
                   kDevBaseVertex = XDK_CDevice_BaseVertex, kDevIndexBuffer = XDK_CDevice_IndexBuffer,
                   kDevTextures = XDK_CDevice_Textures, kDevRenderTarget = XDK_CDevice_RenderTarget,
                   kDevDepth = XDK_CDevice_Depth, kDevSwapCount = XDK_CDevice_SwapCount,
                   kDevBackBuffer = XDK_CDevice_BackBuffer, kDevFrontBuffer = XDK_CDevice_FrontBuffer,
                   kDevZScale = XDK_CDevice_ZScale, kDevSuperX = XDK_CDevice_SuperSampleX,
                   kDevSuperY = XDK_CDevice_SuperSampleY, kDevTransforms = XDK_CDevice_Transforms,
                   kDevPalettes = XDK_CDevice_Palettes;
constexpr uint32_t kStageStates = XDK_TextureState_Stage, kStreamSize = XDK_Stream_Size;

gpu::State g_state;
// MVP05: every write to g_state marks its blocks for the render thread (gpu::g_track_state)
#define TOUCH(field) gpu::TouchState(g_state, &(field), sizeof(field))
std::unique_ptr<gpu::Backend> g_backend;
std::recursive_mutex g_lock;

std::unordered_map<uint32_t, std::shared_ptr<gpu::VertexShader>> g_vs;
std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> g_ps;
std::array<uint32_t, 3> g_buffers{};  // front, back surfaces
uint32_t g_buffer_count = 2;
uint32_t g_depth = 0;
uint32_t g_scratch_push = 0, g_scratch_size = 0;
uint32_t g_walk = 0;  // first scratch command not read yet

uint32_t Dev(uint32_t off) { return R32(kDevice + off); }
void SetDev(uint32_t off, uint32_t v) { W32(kDevice + off, v); }
uint32_t g_gpu_time = 0;  // FABLE: the word the device's GPU time pointer names

// The device's own references: a count in bits 19 to 22 of the resource's first dword. A surface's first one
// also holds its parent. The library's functions do it when the image has them, inlined ones are done here.
void AddRef(X86Context& ctx, uint32_t res) {
    if (!res) return;
#if HAS_D3D_InternalAddRef
    kernel::gil::NoPreempt np;  // FABLE: callers may hold g_lock
    GUEST_CALL(D3D_InternalAddRef, ctx, {res});
#else
    (void)ctx;
    uint32_t common = R32(res);
    if (!(common & 0x780000) && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) W32(parent, R32(parent) + 0x80000);
    W32(res, R32(res) + 0x80000);
#endif
}
void Release(X86Context& ctx, uint32_t res) {
    if (!res) return;
#if HAS_D3D_InternalRelease
    kernel::gil::NoPreempt np;  // FABLE: callers may hold g_lock
    GUEST_CALL(D3D_InternalRelease, ctx, {res});
#else
    (void)ctx;
    // the library frees a resource nothing holds any more; without its function the memory stays
    auto drop = [](uint32_t r) {
        W32(r, R32(r) - 0x80000);
        if (!(R32(r) & 0x78FFFF)) LOG_FIRST(8, "d3d: resource %08X is not freed, the image has no D3D_InternalRelease", r);
    };
    uint32_t common = R32(res);
    if ((common & 0x780000) == 0x80000 && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) drop(parent);
    drop(res);
#endif
}

void Walk(uint32_t end);

// conkerlnr: draws the title pushed itself (its text, 0x3D3D00) are read before a call changes the state they were made
// with. Otherwise the last text of a page came out with the state, or in the target, of what followed
void WalkPending() {
    if (Dev(kDevPush) == g_walk) return;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
}

// Hardware commands a caller still pushes go to a scratch buffer, rewound at every request once Walk has read it
uint32_t ScratchPush(uint32_t bytes = 0) {
    Walk(Dev(kDevPush));
    uint32_t need = std::max<uint32_t>(0x10000, (bytes + 0x1FFF) & ~0xFFFu);
    if (need > g_scratch_size) {
        if (g_scratch_push) mem::FreeContiguous(g_scratch_push);
        g_scratch_push = mem::AllocContiguous(need, 0, 0xFFFFFFFF, 0x1000);
        g_scratch_size = need;
    }
    SetDev(kDevPush, g_scratch_push);
    SetDev(kDevThreshold, g_scratch_push + g_scratch_size - 0x1000);
    g_walk = g_scratch_push;
    return g_scratch_push;
}

// conkerlnr: the vertex side of the GPU as the title drives it. Its meshes bypass streams and declarations:
// SetVertexShaderInput (0x536DD0) and its push buffer fixup (0x53B330) write the address (0x1720) and format (0x1760)
// of all 16 attributes, LoadVertexShaderProgram (0x536120) writes instructions (0x1E9C, 0x0B00) and
// SelectVertexShaderDirect (0x5361B0) picks the start (0x1EA0). The library's code runs, its commands are kept here.
constexpr uint32_t kDirtyDirectInput = 0x40000000;  // D3D_DirtyFlags: SetVertexShaderInput is in force
constexpr uint32_t kDirtyStreams = 0x50, kDirtyVertexShader = 0x70;
struct VertexUnit {
    std::array<uint32_t, 16> address{}, format{};  // format: D3DVSDT in the low byte, stride << 8
    bool direct = false;         // address and format were written by the title, not by the library's streams
    bool inputs_dirty = true;    // since the last layout was built
    std::array<uint32_t, 136 * 4> program{};
    uint32_t load = 0, start = 0;                  // dword the next instruction data goes to, start instruction
    std::shared_ptr<gpu::VertexShader> layout;     // the bound declaration
    std::shared_ptr<gpu::VertexShader> whole;      // the shader whose program lies untouched at slot 0
    bool program_dirty = false;                    // start or program changed since ResolveProgram
} g_vu;

bool ApplyVertexMethod(uint32_t m, uint32_t v) {
    if (m >= 0x1720 && m < 0x17A0) {
        bool format = m >= 0x1760;
        uint32_t i = (m - (format ? 0x1760 : 0x1720)) / 4;
        uint32_t& at = format ? g_vu.format[i] : g_vu.address[i];
        if (at != v) at = v, g_vu.inputs_dirty = true;
        g_vu.direct = true;
        return true;
    }
    if (m == 0x1E9C) {  // NV097_SET_TRANSFORM_PROGRAM_LOAD
        g_vu.load = v * 4;
        return true;
    }
    if (m == 0x1EA0) {  // NV097_SET_TRANSFORM_PROGRAM_START
        if (g_vu.start != v) g_vu.start = v, g_vu.program_dirty = true;
        return true;
    }
    if (m >= 0x0B00 && m < 0x0B80) {
        if (g_vu.load < g_vu.program.size() && g_vu.program[g_vu.load] != v) {
            g_vu.program[g_vu.load] = v;
            g_vu.whole = nullptr;
            g_vu.program_dirty = true;
        }
        g_vu.load++;
        return true;
    }
    return false;
}

// the program from the start slot to its last instruction, one object per distinct program
std::shared_ptr<gpu::VertexShader> LoadedProgram() {
    static std::unordered_map<uint64_t, std::vector<std::shared_ptr<gpu::VertexShader>>> known;
    uint32_t from = g_vu.start * 4, n = 0;
    uint64_t h = 1469598103934665603ull;
    for (uint32_t p = from; p + 4 <= g_vu.program.size(); p += 4) {
        for (int i = 0; i < 4; i++) h = (h ^ g_vu.program[p + i]) * 1099511628211ull;
        n += 4;
        if (g_vu.program[p + 3] & 1) break;
        if (p + 8 > g_vu.program.size()) return nullptr;  // nothing loaded there
    }
    if (!n) return nullptr;
    const uint32_t* code = &g_vu.program[from];
    for (auto& k : known[h])
        if (k->program.size() == n && std::equal(k->program.begin(), k->program.end(), code)) return k;
    auto vs = std::make_shared<gpu::VertexShader>();
    vs->program.assign(code, code + n);
    vs->program_type = 0x2078;
    known[h].push_back(vs);
    return vs;
}

// joins the bound declaration and the loaded program when they are not one shader's
void ResolveProgram() {
    if (!g_vu.program_dirty) return;
    g_vu.program_dirty = false;
    if (!(g_state.vs_handle & 1) || !g_vu.layout) return;
    g_state.vs = g_vu.layout;
    if (g_vu.whole == g_vu.layout && !g_vu.start) return;
    if (g_vu.layout->program.empty() && g_vu.layout->handle) return;  // a declaration for the fixed pipeline
    auto prog = LoadedProgram();
    if (!prog) {
        LOG_FIRST(8, "d3d: no vertex program at slot %u for shader %08X", g_vu.start, g_state.vs_handle);
        return;
    }
    if (prog->program == g_vu.layout->program) return;
    // both parts are kept by the entry, so the pointers stay theirs
    using Pair = std::array<std::shared_ptr<gpu::VertexShader>, 3>;
    static std::map<std::pair<const void*, const void*>, Pair> pairs;
    Pair& pair = pairs[{g_vu.layout.get(), prog.get()}];
    if (!pair[2]) {
        pair = {g_vu.layout, prog, std::make_shared<gpu::VertexShader>(*g_vu.layout)};
        pair[2]->program = prog->program;
        pair[2]->program_type = prog->program_type;
        pair[2]->hash = 0;
    }
    g_state.vs = pair[2];
}

// a vertex buffer header for a physical address; never rewritten while a queued draw may still read it
uint32_t HeaderAt(uint32_t physical) {
    constexpr uint32_t kHeaders = 1u << 15, kBytes = 16;
    static uint32_t pool = 0, next = 0;
    static std::vector<uint32_t> owner(kHeaders, 0xFFFFFFFF);
    static std::unordered_map<uint32_t, uint32_t> at;
    if (!pool) pool = mem::AllocSystem(kHeaders * kBytes, 16);
    auto it = at.find(physical);
    if (it != at.end()) return pool + it->second * kBytes;
    uint32_t i = next++ % kHeaders;
    if (owner[i] != 0xFFFFFFFF) at.erase(owner[i]);
    owner[i] = physical;
    at[physical] = i;
    uint32_t h = pool + i * kBytes;
    W32(h, 1);  // vertex buffer, one reference
    W32(h + 4, physical);
    W32(h + 8, 0);
    W32(h + 12, 0);
    return h;
}

// the attributes as streams: those within one stride of each other are one interleaved buffer
struct DirectLayout {
    std::shared_ptr<gpu::VertexShader> base, vs;
    std::array<gpu::State::Stream, 16> streams{};
} g_direct;
void BuildDirectLayout() {
    std::shared_ptr<gpu::VertexShader> base = g_state.vs_handle & 1 ? g_state.vs : nullptr;
    if (g_direct.vs && !g_vu.inputs_dirty && g_direct.base == base) return;
    g_vu.inputs_dirty = false;
    g_direct.base = base;
    g_direct.streams = {};
    std::array<uint32_t, 32> key{};  // register: type, group, offset; then the strides
    std::array<uint32_t, 16> low{};
    uint32_t groups = 0;
    auto type = [](uint32_t r) { return g_vu.format[r] & 0xFF; };
    auto used = [&](uint32_t r) { return type(r) != 0x02 && (type(r) & 0xF0); };
    auto addr = [](uint32_t r) { return g_vu.address[r] & 0x0FFFFFFF; };
    for (uint32_t r = 0; r < 16; r++) {
        if (!used(r)) continue;
        uint32_t stride = g_vu.format[r] >> 8 & 0xFF, g = 0;
        for (; g < groups; g++)
            if (key[16 + g] == stride && addr(r) >= low[g] && addr(r) - low[g] < std::max(stride, 1u)) break;
        if (g == groups) {
            // the lowest attribute that shares a vertex with this one
            uint32_t from = addr(r);
            for (uint32_t o = r + 1; o < 16; o++)
                if (used(o) && (g_vu.format[o] >> 8 & 0xFF) == stride && addr(o) < addr(r) && addr(r) - addr(o) < stride)
                    from = std::min(from, addr(o));
            low[g] = from;
            key[16 + g] = stride;
            g_direct.streams[g] = {HeaderAt(from), stride};
            groups++;
        }
        key[r] = type(r) | g << 8 | (addr(r) - low[g]) << 16;
    }
    static std::map<std::pair<const void*, std::array<uint32_t, 32>>, DirectLayout> made;
    DirectLayout& m = made[{base.get(), key}];
    if (!m.vs) {
        m.base = base;
        m.vs = std::make_shared<gpu::VertexShader>();
        if (base) {
            m.vs->program = base->program;
            m.vs->program_type = base->program_type;
        }
        for (uint32_t r = 0; r < 16; r++)
            if (key[r]) m.vs->inputs[r] = {int(key[r] >> 8 & 0xFF), key[r] >> 16, key[r] & 0xFF};
        for (uint32_t g = 0; g < 16; g++) m.vs->stream_stride[g] = key[16 + g];
        LOG_FIRST(16, "d3d: direct vertex input layout %zu, %u buffers, program of %zu instructions", made.size(), groups,
                  m.vs->program.size() / 4);
    }
    g_direct.vs = m.vs;
}

// what D3D_SetVertexInputs decides: the library's streams replace the title's inputs once they were set again
void FlushInputs() {
    uint32_t flags = R32(kDirtyFlags);
    if (!(flags & kDirtyDirectInput) && (flags & kDirtyStreams)) g_vu.direct = false;
    if (flags & kDirtyStreams) W32(kDirtyFlags, flags & ~kDirtyStreams);
}
void MarkDirty(uint32_t bits) { W32(kDirtyFlags, R32(kDirtyFlags) | bits); }

// conkerlnr: a title that draws without end never swaps; the third and later samples show where its loop turns
uint32_t g_draws_since_swap = 0;
void CountDraw(uint32_t prim, uint32_t count) {
    uint32_t n = ++g_draws_since_swap;
    if (n < 6000 || n % 2000 || n > 14000) return;
    LOGE("d3d: %u draws since the last swap (primitive %u, %u vertices, target %08X)", n, prim, count, g_state.rt.data);
    if (kernel::Thread* t = kernel::Current(); t && t->ctx) kernel::LogGuestStack(*t->ctx, 512);
}

void DrawBound(uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (!g_backend) return;
    CountDraw(prim, count);
    ResolveProgram();
    if (!g_vu.direct) {
        g_backend->Draw(g_state, prim, start, count, indices);
        return;
    }
    BuildDirectLayout();
    auto vs = g_state.vs;
    auto streams = g_state.streams;
    uint32_t handle = g_state.vs_handle, base = g_state.base_vertex;
    g_state.vs = g_direct.vs;
    g_state.streams = g_direct.streams;
    TOUCH(g_state.vs_handle);
    TOUCH(g_state.base_vertex);
    g_state.vs_handle = handle | 1;
    g_state.base_vertex = 0;  // already in the addresses
    g_backend->Draw(g_state, prim, start, count, indices);
    g_state.vs = vs;
    g_state.streams = streams;
    TOUCH(g_state.vs_handle);
    TOUCH(g_state.base_vertex);
    g_state.vs_handle = handle;
    g_state.base_vertex = base;
}

// conkerlnr: the title's recorded meshes bring their pixel shader as raw combiner registers (0x0260.., 0x0AC0..,
// 0x1E40.., stage modes 0x1E70), with no SetPixelShader. The renderer goes by the bound definition, so one is made of
// the registers, one object per distinct shader. It stays bound as it stays in the hardware.
bool IsCombinerMethod(uint32_t m) {
    return (m >= 0x0260 && m < 0x0280) || m == 0x0288 || m == 0x028C || (m >= 0x0AA0 && m < 0x0AE0) || m == 0x17F8 ||
           (m >= 0x1E40 && m < 0x1E64) || m == 0x1E70 || m == 0x1E74 || m == 0x1E78;
}
void SetComplex(uint32_t rs, uint32_t v);
void BindCombiners() {
    using Def = std::array<uint32_t, 0xF0 / 4>;
    static std::map<Def, std::shared_ptr<gpu::PixelShader>> made;
    Def d{};
    if (g_state.ps) std::memcpy(d.data(), g_state.ps->def, sizeof(d));
    else d[57] = d[58] = d[59] = 0xFFFFFFFF;  // no constant of the interface goes to a stage
    auto reg = [](uint32_t method) { return g_state.simple[method >> 2]; };
    for (uint32_t i = 0; i < 8; i++) {
        d[0 + i] = reg(gpu::kMPsAlphaInputs + i * 4);
        d[10 + i] = d[18 + i] = 0;  // the constants are read from the registers
        d[26 + i] = reg(gpu::kMPsAlphaOutputs + i * 4);
        d[34 + i] = reg(gpu::kMPsRgbInputs + i * 4);
        d[45 + i] = reg(gpu::kMPsRgbOutputs + i * 4);
    }
    d[8] = reg(gpu::kMPsFinalAbcd);
    d[9] = reg(gpu::kMPsFinalEfgh);
    d[42] = reg(gpu::kMPsCompareMode);
    d[43] = d[44] = 0;
    d[53] = reg(gpu::kMPsCombinerCount);
    d[54] = reg(0x1E70);
    d[55] = reg(gpu::kMPsDotMapping);
    d[56] = reg(gpu::kMPsInputTexture);
    auto& ps = made[d];
    if (!ps) {
        ps = std::make_shared<gpu::PixelShader>();
        std::memcpy(ps->def, d.data(), sizeof(d));
        LOG_FIRST(24, "d3d: pixel shader %zu from a push buffer: %u stages, modes %X", made.size(), d[53] & 0xFF, d[54]);
    }
    g_state.ps = ps;
    SetComplex(gpu::kRsPsTextureModes, d[54]);
}

gpu::Surface SurfaceOf(uint32_t header) {
    gpu::Surface s;
    s.header = header;
    if (header) {
        s.data = R32(header + 4);
        s.format = R32(header + 12);
        s.size = R32(header + 16);
    }
    return s;
}

uint32_t NewSurface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t bpp) {
    uint32_t pitch = (w * bpp + 63) & ~63u;
    uint32_t data = mem::AllocContiguous(pitch * h, 0, 0xFFFFFFFF, 0x1000);
    uint32_t hdr = mem::AllocSystem(24);
    W32(hdr + 0, 0x000D0001);  // surface, one reference, one internal reference held by the device
    W32(hdr + 4, mem::PhysicalFromVirtual(data));
    W32(hdr + 8, 0);
    W32(hdr + 12, 0x00010021 | (fmt << 8));  // dma A, 2D, one level
    W32(hdr + 16, (w - 1) | (h - 1) << 12 | (pitch / 64 - 1) << 24);
    W32(hdr + 20, 0);
    return hdr;
}

// conkerlnr: the world's push buffers write texture addressing and filter to the hardware themselves (0x1B08, 0x1B14).
// They hold until the title changes the same states of the stage in the library's table
struct StageHw {
    uint32_t address = 0, filter = 0, was[7] = {};  // was: the table's address and filter states at that time
    void Take(const uint32_t* row) { std::memcpy(was, row, sizeof(was)); }
    bool Apply(const uint32_t* row, uint32_t* t) {
        if (std::memcmp(was, row, sizeof(was))) {
            address = filter = 0;
            return false;
        }
        if (address) {
            t[gpu::kTssAddressU] = address & 15;
            t[gpu::kTssAddressV] = address >> 8 & 15;
            t[gpu::kTssAddressW] = address >> 16 & 15;
        }
        if (filter) {
            // min: 1 point, 2 linear, 3 and 4 the same with the nearest mip, 5 and 6 between mips; mag: 1 point, 2 linear
            static const uint8_t mip[8] = {0, 0, 0, 1, 1, 2, 2, 0};
            uint32_t min = filter >> 16 & 7, mag = filter >> 24 & 7;
            if (min >= 1 && min <= 6) t[gpu::kTssMinFilter] = min & 1 ? 1 : 2, t[gpu::kTssMipFilter] = mip[min];
            if (mag == 1 || mag == 2) t[gpu::kTssMagFilter] = mag;
            float bias = float(int32_t(filter << 19) >> 19) / 256.0f;
            std::memcpy(&t[gpu::kTssMipLodBias], &bias, 4);
        }
        return true;
    }
} g_stage_hw[4];

void SyncDeferred() {
    // deferred states live in the title's memory, the inline SetRenderState and SetTextureStageState write them
    // compared as blocks first: on most draws nothing changed
    constexpr uint32_t kFirst = gpu::kRsDeferredFirst, kEnd = gpu::kRsComplexFirst;
    if (std::memcmp(&g_state.rs[kFirst], HostPtr(kRenderState + kFirst * 4), (kEnd - kFirst) * 4)) {
        for (uint32_t i = kFirst; i < kEnd; i++) {
            uint32_t v = R32(kRenderState + i * 4);
            if (v != g_state.rs[i]) TOUCH(g_state.rs[i]), g_state.rs[i] = v;
        }
    }
    // conkerlnr: the title inlines the setters of complex states too (ZEnable at 0x1050C4 pushes 0x030C and stores
    // [0x549C34]); every host setter writes the table as well, so the table is what counts
    if (std::memcmp(&g_state.rs[kEnd], HostPtr(kRenderState + kEnd * 4), (gpu::kRsMax - kEnd) * 4)) {
        for (uint32_t i = kEnd; i < gpu::kRsMax; i++) {
            uint32_t v = R32(kRenderState + i * 4);
            if (v != g_state.rs[i]) TOUCH(g_state.rs[i]), g_state.rs[i] = v;
        }
    }
    for (int s = 0; s < 4; s++) {
        const uint32_t* row = static_cast<const uint32_t*>(HostPtr(kTextureState + s * kStageStates * 4));
        uint32_t merged[gpu::kTssBumpEnvMat00];
        if (g_stage_hw[s].address || g_stage_hw[s].filter) {
            std::memcpy(merged, row, sizeof(merged));
            row = g_stage_hw[s].Apply(row, merged) ? merged : row;
        }
        if (!std::memcmp(&g_state.tss[s][0], row, sizeof(merged))) continue;
        for (uint32_t i = 0; i < gpu::kTssBumpEnvMat00; i++) {
            uint32_t v = row[i];
            if (v != g_state.tss[s][i]) TOUCH(g_state.tss[s][i]), g_state.tss[s][i] = v;
        }
    }
}

float ZScale(const gpu::Surface& zs) {
    uint32_t f = zs.header ? (zs.format >> 8) & 0xFF : 0x2E;
    return f == 0x2C || f == 0x30 ? 65535.0f : 16777215.0f;
}

bool g_own_constants = false;  // D3DSCM_NORESERVEDCONSTANTS: c-38 and c-37 are the title's

// c-38 and c-37 hold the viewport scale and offset, as D3D_GetViewportOffsetAndScale computes them
void UpdateViewportConstants() {
    auto& v = g_state.viewport;
    TOUCH(g_state.zscale);
    g_state.zscale = ZScale(g_state.zs);
    float hw = v.w * 0.5f, hh = v.h * 0.5f;
    if (!g_own_constants) {
        gpu::TouchVsc(g_state, 58, 2);
        g_state.vsc[58] = {hw, -hh, (v.max_z - v.min_z) * g_state.zscale, 0};
        g_state.vsc[59] = {v.x + g_state.ss_offset_x + hw, v.y + g_state.ss_offset_y + hh, v.min_z * g_state.zscale, 0};
    }
    // the viewport as the library's SetViewport stores it, for inlined readers
    if (XDK_CDevice_Viewport != xdk::kUnknown) {
        uint32_t p = kDevice + XDK_CDevice_Viewport;
        W32(p, v.x);
        W32(p + 4, v.y);
        W32(p + 8, v.w);
        W32(p + 12, v.h);
        std::memcpy(HostPtr(p + 16), &v.min_z, 4);
        std::memcpy(HostPtr(p + 20), &v.max_z, 4);
    }
}

void SetComplex(uint32_t rs, uint32_t v) {
    TOUCH(g_state.rs[rs]);
    g_state.rs[rs] = v;
    W32(kRenderState + rs * 4, v);
}

// The library's default render and texture stage states; its pushes land in the scratch buffer
void ApplyDefaultStates(X86Context& ctx) {
#if HAS_D3D_InitDefaultState
    kernel::gil::NoPreempt np;  // FABLE: callers may hold g_lock
    GUEST_CALL(D3D_InitDefaultState, ctx, {});
#else
    (void)ctx;
    LOG_FIRST(1, "d3d: the image has no D3D_InitDefaultState, default states were not applied");
#endif
}

constexpr bool kVBlank = XDK_CDevice_VBlankCount != xdk::kUnknown && XDK_CDevice_VBlankEvent != xdk::kUnknown &&
                         XDK_CDevice_VBlankCallback != xdk::kUnknown;

// what the library's vertical blank interrupt leaves for the title: count, event, callback
void VerticalBlank(X86Context& ctx) {
    using clock = std::chrono::steady_clock;
    uint32_t info = mem::AllocSystem(12), shown = 0;
    auto next = clock::now();
    for (;;) {
        next = std::max(next + std::chrono::microseconds(16667), clock::now());
        std::this_thread::sleep_until(next);
        uint32_t count = Dev(XDK_CDevice_VBlankCount) + 1, swaps = Dev(kDevSwapCount);
        SetDev(XDK_CDevice_VBlankCount, count);
        ObjectRef event = FromPointer(kDevice + XDK_CDevice_VBlankEvent);
        SetEvent(*event);
        if (uint32_t callback = Dev(XDK_CDevice_VBlankCallback)) {
            // blank count, swaps shown, 1 when this blank showed one
            W32(info, count);
            W32(info + 4, swaps);
            W32(info + 8, swaps != shown);
            kernel::GilHold hold;  // FABLE
            CallGuest(ctx, callback, {info});
        }
        shown = swaps;
        // the title clears the event in its own memory before a wait, which the host object does not see
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ResetEvent(*event);
    }
}

}  // namespace

gpu::State& State() { return g_state; }
std::recursive_mutex& Lock() { return g_lock; }

}  // namespace d3d

using namespace d3d;

// device

HLE_STDCALL(Direct3D_CreateDevice, 6) {
    XDK_REQUIRE("d3d", XDK_DATA(D3D_Device), XDK_DATA(D3D_pDevice), XDK_DATA(D3D_DirtyFlags),
                XDK_DATA(D3D_DeferredTextureState), XDK_DATA(D3D_RenderState), XDK_DATA(D3D_Streams),
                XDK_DATA(D3D_SimpleRenderStateEncode));
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Push), XDK_KEY(CDevice_PushThreshold), XDK_KEY(CDevice_BaseVertex),
                XDK_KEY(CDevice_IndexBuffer), XDK_KEY(CDevice_ZScale), XDK_KEY(CDevice_SuperSampleX),
                XDK_KEY(CDevice_SuperSampleY), XDK_KEY(CDevice_Transforms), XDK_KEY(CDevice_Textures),
                XDK_KEY(CDevice_RenderTarget), XDK_KEY(CDevice_Depth), XDK_KEY(CDevice_BackBuffer),
                XDK_KEY(CDevice_FrontBuffer), XDK_KEY(CDevice_SwapCount), XDK_KEY(CDevice_Size),
                XDK_KEY(DirtyFlags_Texture), XDK_KEY(TextureState_Stage), XDK_KEY(Stream_Size),
                XDK_KEY(Stream_Stride), XDK_KEY(Stream_Buffer));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t pp = a[4];  // D3DPRESENT_PARAMETERS
    uint32_t w = R32(pp), h = R32(pp + 4), fmt = R32(pp + 8), count = std::max<uint32_t>(R32(pp + 12), 1);
    uint32_t auto_depth = R32(pp + 0x20), depth_fmt = R32(pp + 0x24), interval = R32(pp + 0x30);
    if (!w) w = 640;
    if (!h) h = 480;
    LOGR("d3d: CreateDevice %ux%u format %X buffers %u depth %u format %X interval %X flags %X", w, h, fmt, count,
         auto_depth, depth_fmt, interval, R32(pp + 0x28));
    std::memset(HostPtr(kDevice), 0, XDK_CDevice_Size);
    W32(kDevicePtr, kDevice);
    ScratchPush();

    uint32_t color_fmt = gpu::LinearColorFormat(fmt);
    g_buffer_count = std::min<uint32_t>(count + 1, 3);
    for (uint32_t i = 0; i < g_buffer_count; i++) g_buffers[i] = NewSurface(w, h, color_fmt, 4);
    g_depth = 0;
    if (auto_depth) {
        uint32_t zf = gpu::LinearDepthFormat(depth_fmt);
        g_depth = NewSurface(w, h, zf, zf == 0x30 || zf == 0x31 ? 2 : 4);  // 0x30 LIN_D16, 0x31 LIN_F16
    }
    if (!g_backend) {
        g_backend = gpu::CreateBackend();
        if (!g_backend->Init(w, h)) LOGE("d3d: renderer init failed");
        if (kRenderThread) g_backend = gpu::CreateThreadedBackend(std::move(g_backend));
    }
    g_state = gpu::State{};
    gpu::TouchAllState();
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    SetDev(kDevRenderTarget, g_buffers[1]);
    SetDev(kDevDepth, g_depth);
    SetDev(kDevBackBuffer, g_buffers[1]);
    SetDev(kDevFrontBuffer, g_buffers[1]);
    float one = 1.0f, zs = g_depth && (R32(g_depth + 12) >> 8 & 0xFF) == 0x30 ? 65535.0f : 16777215.0f;
    std::memcpy(HostPtr(kDevice + kDevSuperX), &one, 4);
    std::memcpy(HostPtr(kDevice + kDevSuperY), &one, 4);
    std::memcpy(HostPtr(kDevice + kDevZScale), &zs, 4);
    // fields the library's init sets that inlined library code and the default states read
    if (XDK_CDevice_AutoDepth != xdk::kUnknown) SetDev(XDK_CDevice_AutoDepth, g_depth);
    // FABLE: +4 past the CPU time is a pointer to the time the GPU has reached. Inlined IsBusy (Fable 0x8548B0) takes
    // a resource whose lock time is past it as busy and waits up to a second; the GPU here is always caught up
    if (XDK_CDevice_Time != xdk::kUnknown && !Dev(XDK_CDevice_Time + 4)) {
        g_gpu_time = mem::AllocSystem(16, 16);
        W32(g_gpu_time, Dev(XDK_CDevice_Time));
        SetDev(XDK_CDevice_Time + 4, g_gpu_time);
    }
    if (XDK_CDevice_BackBufferScale != xdk::kUnknown) {
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale), &one, 4);
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale + 4), &one, 4);
    }
    // 60 Hz, widescreen
    if (XDK_CDevice_DisplayFlags != xdk::kUnknown) SetDev(XDK_CDevice_DisplayFlags, 0x400000 | (app::Widescreen() ? 0x10000 : 0));
#if HAS_D3D_FvfShader
    if (XDK_CDevice_VertexShader != xdk::kUnknown) SetDev(XDK_CDevice_VertexShader, SYM(D3D_FvfShader));
#endif
    if (kVBlank) {
        // notification event, signalled
        SetDev(XDK_CDevice_VBlankEvent, 0x00040000);
        SetDev(XDK_CDevice_VBlankEvent + 4, 1);
        static bool started = false;
        if (!started) StartHostThread("vertical blank", VerticalBlank);
        started = true;
    }
    g_state.rt = SurfaceOf(g_buffers[1]);
    g_state.zs = SurfaceOf(g_depth);
    UpdateViewportConstants();
    ApplyDefaultStates(ctx);
    if (a[5]) W32(a[5], kDevice);
    return 0;
}

// FABLE: the library's Reset frees and allocates the frame buffers and programs the NV2A tile and display registers
// itself (0x84E7B0 -> 0x857990 -> SetTile 0x85907F, which reads the registers back until they match and so hangs
// without the hardware). Here the device keeps the buffers CreateDevice made; a new size gets new buffers.
HLE_STDCALL(D3DDevice_Reset, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t pp = a[0];  // D3DPRESENT_PARAMETERS
    uint32_t w = pp ? R32(pp) : 0, h = pp ? R32(pp + 4) : 0;
    uint32_t fmt = pp ? R32(pp + 8) : 0, count = pp ? std::max<uint32_t>(R32(pp + 12), 1) : 1;
    uint32_t auto_depth = pp ? R32(pp + 0x20) : 0, depth_fmt = pp ? R32(pp + 0x24) : 0;
    if (!w) w = 640;
    if (!h) h = 480;
    uint32_t cw = 0, ch = 0;
    gpu::SurfaceSize(SurfaceOf(g_buffers[1]), cw, ch);
    LOGR("d3d: Reset %ux%u format %X buffers %u depth %u format %X (device %ux%u)", w, h, fmt, count, auto_depth,
         depth_fmt, cw, ch);
    if (w != cw || h != ch) {
        LOGW("d3d: Reset to another size, new buffers; the renderer keeps its guest size %ux%u", cw, ch);
        uint32_t color_fmt = gpu::LinearColorFormat(fmt);
        g_buffer_count = std::min<uint32_t>(count + 1, 3);
        for (uint32_t i = 0; i < g_buffer_count; i++) g_buffers[i] = NewSurface(w, h, color_fmt, 4);
        g_depth = 0;
        if (auto_depth) {
            uint32_t zf = gpu::LinearDepthFormat(depth_fmt);
            g_depth = NewSurface(w, h, zf, zf == 0x30 || zf == 0x31 ? 2 : 4);
        }
        if (XDK_CDevice_AutoDepth != xdk::kUnknown) SetDev(XDK_CDevice_AutoDepth, g_depth);
    }
    SetDev(kDevRenderTarget, g_buffers[1]);
    SetDev(kDevDepth, g_depth);
    SetDev(kDevBackBuffer, g_buffers[1]);
    SetDev(kDevFrontBuffer, g_buffers[1]);
    g_state.rt = SurfaceOf(g_buffers[1]);
    g_state.zs = SurfaceOf(g_depth);
    TOUCH(g_state.viewport);
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_Release, 0) { return 1; }

// synchronisation, the renderer never runs behind

HLE_STDCALL(D3D_BlockOnResource, 1) {
    uint32_t res = a[0];
    if (res && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        uint32_t type = R32(res) & 0x70000;  // 0x40000 texture, 0x50000 surface
        if (type == 0x40000 || type == 0x50000) {
            uint32_t data = mem::VirtualFromPhysical(R32(res + 4));
            // perf diagnostic: who blocks on which surface, once each
            static std::unordered_set<uint32_t> seen;
            if (diag::Perf() && seen.insert(data).second) {
                uint32_t code[4] = {}, n = 0;
                for (uint32_t i = 0; i < 32 && n < 4; i++) {
                    uint32_t v = R32(ctx.esp + i * 4);
                    if (v >= X86CodeBase && v < X86CodeEnd) code[n++] = v;
                }
                LOGI("d3d: BlockOnResource on surface %08X, stack %08X %08X %08X %08X", data, code[0], code[1], code[2], code[3]);
            }
            g_backend->Sync(data, 0);
        } else {
            g_backend->WaitResource(res);
        }
    }
    gpu::MarkDirty(res);
    return 0;
}
// lock(resource, face, level, locked, rect, flags): D3DLOCK_NOOVERWRITE skips the block above, yet a
// title may read what the GPU drew
HLE_WRAP(Lock2DSurface, 6) {
    uint32_t res = a[0];
    if ((a[5] & 0x20) && res && g_backend) {  // D3DLOCK_NOOVERWRITE
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->SyncLate(mem::VirtualFromPhysical(R32(res + 4)));
    }
}
HLE_STDCALL(D3DResource_BlockUntilNotBusy, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}
HLE_STDCALL(D3DResource_IsBusy, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t res = a[0];
    if (!res) return 0;
    // set on the device, a surface also through its texture
    uint32_t common = R32(res), parent = (common & 0x70000) == 0x50000 ? R32(res + 0x14) : 0;
    if ((common & 0x780000) || (parent && (R32(parent) & 0x780000))) return 1;  // internal reference count
    return g_backend && g_backend->Busy(res) ? 1 : 0;
}
HLE_STDCALL(D3D_BlockOnTime, 2) { return 0; }
// conkerlnr: a title that draws into the shown buffer, waits for the GPU and never swaps (its loading screen): the
// picture so far is shown, and the other guest threads run until it is, as they did while the console's GPU drew
void d3d::ShowWithoutSwap() {
    {
        kernel::GilRelease others;
        app::Pace();
    }
    gpu::Backend* backend;
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        Walk(Dev(kDevPush));
        g_draws_since_swap = 0;
        backend = g_backend.get();
        if (backend) backend->Present(SurfaceOf(g_buffers[1]));
    }
    kernel::GilRelease others;
    if (backend) backend->WaitFrame();
}
HLE_STDCALL(D3DDevice_BlockOnFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->WaitFence(a[0]);  // keeps the guest lock: it is taken before g_lock
    return 0;
}
// the device's CPU time (the time the next fence gets) moves on with every fence, as on the console: games that
// inline the XDK's time checks (Fable 0x12F7F0) insert fences until a resource's time is no longer the current one
void AdvanceDeviceTime() {
    if (XDK_CDevice_Time == xdk::kUnknown) return;
    SetDev(XDK_CDevice_Time, Dev(XDK_CDevice_Time) + 1);
    if (g_gpu_time) W32(g_gpu_time, Dev(XDK_CDevice_Time));
}
HLE_STDCALL(D3DDevice_InsertFence, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    AdvanceDeviceTime();
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3DDevice_IsFencePending, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend && g_backend->FencePending(a[0]) ? 1 : 0;
}
HLE_STDCALL(D3D_SetFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    AdvanceDeviceTime();
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3D_KickOffAndWaitForIdle, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->Flush();
    return 0;
}
HLE_FASTCALL(CDevice_KickOff, 0) { return 0; }

HLE_STDCALL(D3DDevice_MakeSpace, 0) {
    LOG_FIRST(16, "d3d: MakeSpace from %08X, some caller still pushes hardware commands", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}
// FABLE: between BeginPushBuffer (0x855C90) and EndPushBuffer (0x855D10), flag 4 of the device, the library's push
// pointer stands in the title's own push buffer. What the title records there (the mesh loader 0xD49xx and 0xD52xx:
// draws and room for bone matrices, played by RunPushBuffer) must land in it as the library writes it: the calls we
// replace run their guest original then.
static bool Recording() { return (Dev(8) & 4) != 0; }
// conkerlnr: a state set between Begin and EndPushBuffer belongs into the buffer. Which of them the title uses there
// is not known yet: the log names them.
static void NoteRecorded(const char* what) {
    if (Recording()) LOG_FIRST(24, "d3d: %s while recording push buffer %08X takes effect now, not on playback", what, Dev(0x764));
}
static uint32_t RecordOriginal(X86Context& ctx, void (*original)(X86Context&, uint8_t*)) {
    uint32_t esp = ctx.esp;  // the original pops its return address and arguments, the wrapper does so again
    original(ctx, static_cast<uint8_t*>(HostPtr(0)));
    ctx.esp = esp;
    return ctx.eax;
}
HLE_STDCALL(D3D_MakeRequestedSpace, 2) {
    if (Recording()) {  // as 0x8553E4: the title's buffer is full, count what did not fit and start over
        uint32_t data = R32(Dev(0x764) + 4);
        SetDev(0x768, Dev(0x768) + Dev(kDevPush) - data);
        SetDev(kDevPush, data);
        LOG_FIRST(16, "d3d: recorded push buffer %08X overflows, %u bytes so far", Dev(0x764), Dev(0x768));
        return data;
    }
    LOG_FIRST(16, "d3d: MakeRequestedSpace from %08X, %X / %X dwords", R32(ctx.esp), a[0], a[1]);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    // FABLE: room for what the caller asked (dwords), capped: an inlined pusher writes all of it before it checks again
    return ScratchPush(std::min<uint32_t>(std::max(a[0], a[1]), 1u << 20) * 4);
}

// conkerlnr: the write combine flush polls a register of the memory controller, 0x3EED00's fixups call it
HLE_STDCALL(D3D_FlushWriteCombine, 0) { return 0; }
// conkerlnr: the lazy states come from the title's memory (SyncDeferred). The library's own pushes would write its
// fixed function combiners over those of the pixel shader the host bound.
HLE_STDCALL(D3D_SetDirtyState, 0) {
    W32(kDirtyFlags, R32(kDirtyFlags) & 0xC0000070);
    return 0;
}
X86_EXTERN_FUNC(GUEST_ORIG(D3D_SetVertexInputs));
HLE_STDCALL(D3D_SetVertexInputs, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (Recording()) return RecordOriginal(ctx, GUEST_ORIG(D3D_SetVertexInputs));  // its streams go into the buffer
    FlushInputs();
    return 0;
}

HLE_STDCALL(D3DDevice_BlockUntilVerticalBlank, 0) {
    kernel::GilRelease rel;  // FABLE
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
    return 0;
}
HLE_STDCALL(D3DDevice_SetFlickerFilter, 1) { return 0; }
HLE_STDCALL(D3DDevice_SetSoftDisplayFilter, 1) { return 0; }
HLE_STDCALL(D3DDevice_EnableOverlay, 1) { return 0; }
// the front buffer, read back at the guest size, is kept for the next instance after a quick reboot, which may
// fade from it at its first frames
HLE_STDCALL(D3DDevice_PersistDisplay, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t front = g_buffers[0], size = R32(front + 0x10);
    uint32_t pitch = ((size >> 24 & 0xFF) + 1) * 64, height = (size >> 12 & 0xFFF) + 1, bytes = pitch * height;
    uint32_t data = mem::VirtualFromPhysical(R32(front + 4));
    if (g_backend) g_backend->Sync(data, bytes);
    kernel::SavePersistedDisplay(R32(front), R32(front + 0xC), size, HostPtr(data), bytes);
    LOGI("d3d: PersistDisplay, %u bytes", bytes);
    return 0;
}
HLE_STDCALL(D3DDevice_FlushVertexCache, 0) { return 0; }

HLE_STDCALL(D3DDevice_SetGammaRamp, 2) {
    uint8_t ramp[768];
    std::memcpy(ramp, HostPtr(a[1]), 768);
    if (g_backend) g_backend->SetGamma(ramp);
    return 0;
}

// targets and presentation

HLE_STDCALL(D3DDevice_SetRenderTarget, 2) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    NoteRecorded("SetRenderTarget");
    uint32_t rt = a[0] ? a[0] : Dev(kDevRenderTarget), zs = a[1];
    AddRef(ctx, rt);
    uint32_t old_rt = Dev(kDevRenderTarget), old_zs = Dev(kDevDepth);
    SetDev(kDevRenderTarget, rt);
    SetDev(kDevDepth, zs);
    AddRef(ctx, zs);
    Release(ctx, old_rt);
    Release(ctx, old_zs);
    g_state.rt = SurfaceOf(rt);
    g_state.zs = SurfaceOf(zs);
    // SetRenderTarget resets the viewport to the whole target
    uint32_t w, h;
    gpu::SurfaceSize(g_state.rt, w, h);
    TOUCH(g_state.viewport);
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    UpdateViewportConstants();
    return 0;
}

// conkerlnr: as SetRenderTarget, but the viewport stays (0x5390C0 pushes the two surfaces only)
HLE_STDCALL(D3DDevice_SetRenderTargetFast, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    uint32_t rt = a[0], zs = a[1], old_rt = Dev(kDevRenderTarget), old_zs = Dev(kDevDepth);
    AddRef(ctx, rt);
    AddRef(ctx, zs);
    SetDev(kDevRenderTarget, rt);
    SetDev(kDevDepth, zs);
    Release(ctx, old_rt);
    Release(ctx, old_zs);
    g_state.rt = SurfaceOf(rt);
    g_state.zs = SurfaceOf(zs);
    return 0;
}

HLE_STDCALL(D3DDevice_GetBackBuffer2, 1) {
    int32_t i = int32_t(a[0]);
    uint32_t s = i < 0 ? g_buffers[0] : g_buffers[std::min<uint32_t>(uint32_t(i) + 1, g_buffer_count - 1)];
    W32(s, R32(s) + 1);
    return s;
}

HLE_STDCALL(D3DDevice_GetRenderTarget2, 0) {
    uint32_t s = Dev(kDevRenderTarget);
    if (s) W32(s, R32(s) + 1);
    return s;
}

HLE_STDCALL(D3DDevice_GetDepthStencilSurface2, 0) {
    uint32_t s = Dev(kDevDepth);
    if (s) W32(s, R32(s) + 1);
    return s;
}

namespace {
std::atomic<uint32_t> g_presents{0};
}  // namespace

HLE_STDCALL(D3DDevice_Swap, 1) {
    static unsigned boot_swaps = 0;
    const bool trace_boot = std::getenv("MVP05_CAPTURE_BOOT") && boot_swaps++ < 120;
    if (trace_boot) LOGR("MVP05 swap: enter");
    app::SplashFirstFrame();
    if (trace_boot) LOGR("MVP05 swap: splash complete");
    // handed over from the previous instance: the window opens on the second frame, the first picture with
    // anything drawn over it right after
    if (app::HandingOver() && g_presents >= 2) {
        {
            std::lock_guard<std::recursive_mutex> lock(g_lock);
            if (g_backend) g_backend->Flush();
        }
        app::FinishHandover();
    }
    {
        // the frame rate limit waits here, before the picture is handed over: pictures then leave evenly, however long
        // the title took for each. The other guest threads run meanwhile
        kernel::GilRelease others;
        app::Pace();
    }
    std::unique_lock<std::recursive_mutex> lock(g_lock);
    g_presents++;
    // the kept display is shown until the title presents its own
    kernel::SetSavedDataAddress(0);
    // the ramp an inlined SetGammaRamp left for the vertical blank that shows this swap
    if (g_backend && XDK_CDevice_GammaPending != xdk::kUnknown && XDK_CDevice_GammaRamps != xdk::kUnknown) {
        uint32_t i = Dev(kDevSwapCount) & 1;
        if (Dev(XDK_CDevice_GammaPending + i * 4) == 1) {
            SetDev(XDK_CDevice_GammaPending + i * 4, 0);
            g_backend->SetGamma(static_cast<const uint8_t*>(HostPtr(kDevice + XDK_CDevice_GammaRamps + i * 0x300)));
        }
    }
    Walk(Dev(kDevPush));  // reports asked for at the end of the frame
    if (trace_boot) LOGR("MVP05 swap: walk complete, presenting");
    g_draws_since_swap = 0;
    if (g_backend) g_backend->Present(SurfaceOf(g_buffers[1]));
    {   // FABLE test switch: with sdmc:/switch/conkerlnr/diagnow the next frame is saved as a screenshot, the file taken away
        static auto next = std::chrono::steady_clock::now();
        auto now = std::chrono::steady_clock::now();
        if (now >= next) {
            next = now + std::chrono::milliseconds(500);
            static const std::string file = (app::ExeDir() / "diagnow").string();
            FILE* want = std::fopen(file.c_str(), "rb");  // remove() alone reports success without the file
            if (want) std::fclose(want), std::remove(file.c_str());
            if (want) gpu::g_screenshot = true;
        }
    }
    if (trace_boot) LOGR("MVP05 swap: present complete");
    // like the XDK, the surfaces stay put and their memory rotates: titles keep back buffer pointers and copy its data
    uint32_t last = g_buffers[g_buffer_count - 1], data = R32(last + 4), lk = R32(last + 8);
    for (uint32_t i = g_buffer_count - 1; i > 0; i--) {
        W32(g_buffers[i] + 4, R32(g_buffers[i - 1] + 4));
        W32(g_buffers[i] + 8, R32(g_buffers[i - 1] + 8));
    }
    W32(g_buffers[0] + 4, data);
    W32(g_buffers[0] + 8, lk);
    g_state.rt = SurfaceOf(Dev(kDevRenderTarget));
    uint32_t n = Dev(kDevSwapCount) + 1;
    SetDev(kDevSwapCount, n);
    // FABLE: the title waits here for most of a frame. The other guest threads, the sound's mixer among them, run
    // meanwhile. g_lock goes first: a thread that has the guest lock may be waiting for it.
    gpu::Backend* const backend = g_backend.get();
    lock.unlock();
    {
        kernel::GilRelease others;
        if (backend) backend->WaitFrame();
    }
    return n;
}

HLE_STDCALL(D3DDevice_Clear, 6) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const uint8_t* rects = a[0] && a[1] ? static_cast<const uint8_t*>(HostPtr(a[1])) : nullptr;
    if (g_backend) g_backend->Clear(g_state, a[0], rects, a[2], a[3], ArgF(a, 4), a[5]);
    return 0;
}

HLE_STDCALL(D3DDevice_CopyRects, 5) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->Copy(SurfaceOf(a[0]), SurfaceOf(a[3]), a[2], a[1], a[4]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetViewport, 1) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t v = a[0];
    // MVP05 XBE 00537DD8 tests EBP, 00537DE1 jumps to the common
    // update at 00537FC3 when null; preserve the existing viewport.
    TOUCH(g_state.viewport);
    TOUCH(g_state.scissor_count);
    if (v)
    g_state.viewport = {R32(v), R32(v + 4), R32(v + 8), R32(v + 12), GF(v + 16), GF(v + 20)};
    g_state.scissor_count = 0;
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_SetScissors, 3) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    TOUCH(g_state.scissor_count);
    TOUCH(g_state.scissors);
    g_state.scissor_count = std::min<uint32_t>(a[0], 8);
    for (uint32_t i = 0; i < g_state.scissor_count * 4; i++) g_state.scissors[i] = R32(a[2] + i * 4);
    return 0;
}

HLE_STDCALL(D3DDevice_SetScreenSpaceOffset, 2) {
    WalkPending();
    TOUCH(g_state.ss_offset_x);
    TOUCH(g_state.ss_offset_y);
    g_state.ss_offset_x = ArgF(a, 0);
    g_state.ss_offset_y = ArgF(a, 1);
    UpdateViewportConstants();
    return 0;
}

// render states

HLE_FASTCALL(D3DDevice_SetRenderState_Simple, 0) {
    WalkPending();
    uint32_t method = a[0] & 0x1FFC, value = a[1];
    gpu::TouchSimple(g_state, method >> 2);
    g_state.simple[method >> 2] = value;
    return 0;
}

HLE_STDCALL(D3DDevice_SetRenderStateNotInline, 2) {
    WalkPending();
    uint32_t rs = a[0], v = a[1];
    if (rs < gpu::kRsDeferredFirst) {
        uint32_t method = R32(kSimpleEncode + rs * 4) & 0x1FFC;
        gpu::TouchSimple(g_state, method >> 2);
        g_state.simple[method >> 2] = v;
        W32(kRenderState + rs * 4, v);  // titles read their states back from the library's table
    } else if (rs < gpu::kRsMax) {
        SetComplex(rs, v);
    }
    return 0;
}

#define COMPLEX_STATE(name, rs)                       \
    HLE_STDCALL(D3DDevice_SetRenderState_##name, 1) { \
        WalkPending();                                \
        SetComplex(rs, a[0]);                         \
        return 0;                                     \
    }
COMPLEX_STATE(PSTextureModes, gpu::kRsPsTextureModes)
COMPLEX_STATE(VertexBlend, gpu::kRsVertexBlend)
COMPLEX_STATE(FogColor, gpu::kRsFogColor)
COMPLEX_STATE(FillMode, gpu::kRsFillMode)
COMPLEX_STATE(BackFillMode, gpu::kRsBackFillMode)
COMPLEX_STATE(TwoSidedLighting, gpu::kRsTwoSidedLighting)
COMPLEX_STATE(NormalizeNormals, gpu::kRsNormalizeNormals)
COMPLEX_STATE(ZEnable, gpu::kRsZEnable)
COMPLEX_STATE(StencilEnable, gpu::kRsStencilEnable)
COMPLEX_STATE(StencilFail, gpu::kRsStencilFail)
COMPLEX_STATE(FrontFace, gpu::kRsFrontFace)
COMPLEX_STATE(CullMode, gpu::kRsCullMode)
COMPLEX_STATE(TextureFactor, gpu::kRsTextureFactor)
COMPLEX_STATE(LogicOp, gpu::kRsLogicOp)
COMPLEX_STATE(EdgeAntiAlias, gpu::kRsEdgeAntiAlias)
COMPLEX_STATE(MultiSampleAntiAlias, gpu::kRsMultiSampleAntiAlias)
COMPLEX_STATE(MultiSampleMask, gpu::kRsMultiSampleMask)
COMPLEX_STATE(MultiSampleMode, gpu::kRsMultiSampleMode)
COMPLEX_STATE(MultiSampleRenderTargetMode, gpu::kRsMultiSampleRenderTargetMode)
COMPLEX_STATE(ShadowFunc, gpu::kRsShadowFunc)
COMPLEX_STATE(LineWidth, gpu::kRsLineWidth)
COMPLEX_STATE(SampleAlpha, gpu::kRsSampleAlpha)
COMPLEX_STATE(Dxt1NoiseEnable, gpu::kRsDxt1NoiseEnable)
COMPLEX_STATE(YuvEnable, gpu::kRsYuvEnable)
COMPLEX_STATE(OcclusionCullEnable, gpu::kRsOcclusionCullEnable)
COMPLEX_STATE(StencilCullEnable, gpu::kRsStencilCullEnable)
COMPLEX_STATE(RopZCmpAlwaysRead, gpu::kRsRopZCmpAlwaysRead)
COMPLEX_STATE(RopZRead, gpu::kRsRopZRead)
COMPLEX_STATE(DoNotCullUncompressed, gpu::kRsDoNotCullUncompressed)

HLE_STDCALL(D3DDevice_SetTextureState_TexCoordIndex, 2) {
    WalkPending();
    TOUCH(g_state.tss[a[0] & 3]);
    g_state.tss[a[0] & 3][gpu::kTssTexCoordIndex] = a[1];
    W32(kTextureState + ((a[0] & 3) * kStageStates + gpu::kTssTexCoordIndex) * 4, a[1]);
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BumpEnv, 3) {
    WalkPending();
    TOUCH(g_state.tss[a[0] & 3]);
    if (a[1] >= gpu::kTssBumpEnvMat00 && a[1] <= gpu::kTssBumpEnvLOffset) g_state.tss[a[0] & 3][a[1]] = a[2];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BorderColor, 2) {
    WalkPending();
    TOUCH(g_state.tss[a[0] & 3]);
    g_state.tss[a[0] & 3][gpu::kTssBorderColor] = a[1];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_ColorKeyColor, 2) {
    WalkPending();
    TOUCH(g_state.tss[a[0] & 3]);
    g_state.tss[a[0] & 3][gpu::kTssColorKeyColor] = a[1];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureStageStateNotInline, 3) {
    WalkPending();
    uint32_t stage = a[0] & 3, type = a[1], v = a[2];
    if (type < gpu::kTssCount) {
        TOUCH(g_state.tss[stage][type]);
        g_state.tss[stage][type] = v;
        W32(kTextureState + (stage * kStageStates + type) * 4, v);
    }
    return 0;
}

// the XDK's transform types: view 0, projection 1, texture 2-5, world 6-9; the renderer keeps Direct3D 8's numbers
// (view 2, projection 3, texture 16, world 256). The device copy is what GetTransform reads.
HLE_STDCALL(D3DDevice_SetTransform, 2) {
    WalkPending();
    uint32_t t = a[0];
    if (t >= 10) return 0;
    std::memcpy(HostPtr(kDevice + kDevTransforms + t * 64), HostPtr(a[1]), 64);
    uint32_t pc = t < 2 ? t + 2 : t < 6 ? t + 14 : t + 250;
    TOUCH(g_state.transforms[pc]);
    std::memcpy(g_state.transforms[pc].data(), HostPtr(a[1]), 64);
    return 0;
}

HLE_STDCALL(D3DDevice_SetMaterial, 1) {
    WalkPending();
    TOUCH(g_state.material);
    std::memcpy(g_state.material.data(), HostPtr(a[0]), 17 * 4);
    return 0;
}

// the XDK keeps its own light lists, the renderer gets a copy
HLE_WRAP(D3DDevice_SetLight, 2) {
    WalkPending();
    uint32_t i = a[0], l = a[1];
    if (i < 8 && l) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        TOUCH(g_state.lights[i]);
        std::memcpy(g_state.lights[i].data(), HostPtr(l), 26 * 4);
    }
}
HLE_WRAP(D3DDevice_LightEnable, 2) {
    WalkPending();
    uint32_t i = a[0], on = a[1];
    if (i < 8) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        TOUCH(g_state.light_enable);
        g_state.light_enable = on ? g_state.light_enable | 1u << i : g_state.light_enable & ~(1u << i);
    }
}

// resources in use

HLE_STDCALL(D3DDevice_SetTexture, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush)); // Submit queued draws before replacing their texture state.
    NoteRecorded("SetTexture");
    uint32_t stage = a[0] & 3, tex = a[1];
    uint32_t old = Dev(kDevTextures + stage * 4);
    AddRef(ctx, tex);
    SetDev(kDevTextures + stage * 4, tex);
    Release(ctx, old);
    g_state.textures[stage] = tex;
    W32(kDirtyFlags, R32(kDirtyFlags) | XDK_DirtyFlags_Texture);
    return 0;
}

// SetPalette(stage, palette): the colours a P8 texture of the stage looks up
HLE_STDCALL(D3DDevice_SetPalette, 2) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Palettes));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush)); // Preserve palette state of queued indexed-font draws.
    uint32_t stage = a[0] & 3, pal = a[1];
    uint32_t old = Dev(kDevPalettes + stage * 4);
    AddRef(ctx, pal);
    SetDev(kDevPalettes + stage * 4, pal);
    Release(ctx, old);
    g_state.palettes[stage] = pal;
    return 0;
}

// SwitchTexture(method, data, format), fastcall: a swizzled texture of the bound one's shape replaces it. It is
// bound through a header of the stage's own holding the bound texture's fields with the new data and format.
HLE_FASTCALL(D3DDevice_SwitchTexture, 1) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    static uint32_t headers[4];
    // texture methods from 0x1B00, 0x40 per stage
    uint32_t stage = (((a[0] & 0x1FFC) - 0x1B00) >> 6) & 3, cur = g_state.textures[stage];
    uint32_t& h = headers[stage];
    if (!h) h = mem::AllocSystem(20);
    if (cur && cur != h) std::memcpy(HostPtr(h), HostPtr(cur), 20);
    W32(h + 4, a[1]);
    W32(h + 12, a[2]);
    g_state.textures[stage] = h;
    return 0;
}

HLE_STDCALL(D3DDevice_SetStreamSource, 3) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t n = a[0] & 15, vb = a[1], stride = a[2];
    uint32_t old = R32(kStreams + n * kStreamSize + XDK_Stream_Buffer);
    AddRef(ctx, vb);
    W32(kStreams + n * kStreamSize + XDK_Stream_Stride, stride);
    W32(kStreams + n * kStreamSize + XDK_Stream_Buffer, vb);
    Release(ctx, old);
    g_state.streams[n] = {vb, stride};
    MarkDirty(kDirtyVertexShader);
    return 0;
}

HLE_STDCALL(D3DDevice_SetIndices, 2) {
    WalkPending();
    XDK_REQUIRE("d3d", XDK_DATA(D3D_IndexData));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t ib = a[0];
    uint32_t old = Dev(kDevIndexBuffer);
    AddRef(ctx, ib);
    W32(kIndexData, ib ? R32(ib + 4) : 0);
    SetDev(kDevIndexBuffer, ib);
    SetDev(kDevBaseVertex, a[1]);
    Release(ctx, old);
    TOUCH(g_state.index_buffer);
    TOUCH(g_state.index_data);
    TOUCH(g_state.base_vertex);
    g_state.index_buffer = ib;
    g_state.index_data = ib ? R32(ib + 4) : 0;
    g_state.base_vertex = a[1];
    MarkDirty(kDirtyStreams & 0x40);
    return 0;
}

// shaders

HLE_STDCALL(D3DDevice_CreateVertexShader, 4) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t decl = a[0], func = a[1], out = a[2];
    auto vs = std::make_shared<gpu::VertexShader>();
    if (decl) {
        for (uint32_t i = 0; i < 1024; i++) {
            uint32_t t = R32(decl + i * 4);
            vs->decl.push_back(t);
            if (t == 0xFFFFFFFF) break;
        }
    }
    if (func) {
        uint32_t hdr = R32(func);
        vs->program_type = hdr & 0xFFFF;
        uint32_t n = hdr >> 16;
        for (uint32_t i = 0; i < n * 4; i++) vs->program.push_back(R32(func + 4 + i * 4));
    }
    gpu::ParseDeclaration(*vs);
    // conkerlnr: the whole object, library code that still runs reads it (0x5432xx the attributes at +0x14 of 16 bytes
    // {stream, offset, format}, 0x536090 the upload packets at +0x114, 0x537E30 the flags)
    const uint32_t words = uint32_t(vs->program.size()), packets = (words + 31) / 32, bytes = 0x118 + (words + packets) * 4;
    uint32_t rec = mem::AllocSystem(bytes, 16);
    std::memset(HostPtr(rec), 0, bytes);
    W32(rec + 0, 1);
    W32(rec + 4, func ? 0x10 : 0x02);  // program, or passthrough
    W32(rec + 8, words / 4);
    W32(rec + 0xC, words + packets);
    for (uint32_t r = 0; r < 16; r++) {
        const auto& in = vs->inputs[r];
        W32(rec + 0x14 + r * 16, in.stream < 0 ? 0 : uint32_t(in.stream));
        W32(rec + 0x18 + r * 16, in.offset);
        W32(rec + 0x1C + r * 16, in.stream < 0 ? 0x02 : in.type);
    }
    for (uint32_t i = 0, p = rec + 0x114; i < words; i += 32) {
        uint32_t n = std::min(words - i, 32u);
        W32(p, 0x0B00 | n << 18);
        std::memcpy(HostPtr(p + 4), &vs->program[i], n * 4);
        p += 4 + n * 4;
    }
    vs->handle = rec | 1;
    g_vs[vs->handle] = vs;
    W32(out, vs->handle);
    LOG_FIRST(64, "d3d: vertex shader %08X, %zu decl tokens, %zu instructions, type %X", vs->handle, vs->decl.size(),
              vs->program.size() / 4, vs->program_type);
    return 0;
}

HLE_STDCALL(D3DDevice_DeleteVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    if (it != g_vs.end()) {
        mem::FreeSystem(a[0] & ~1u);
        g_vs.erase(it);
    }
    return 0;
}

// (handle, data, size in and out): the program as it was given, the size alone without data or room
HLE_STDCALL(D3DDevice_GetVertexShaderFunction, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    uint32_t words = it == g_vs.end() ? 0 : uint32_t(it->second->program.size());
    uint32_t need = words ? 4 + words * 4 : 0, room = R32(a[2]);
    W32(a[2], need);
    if (need > room) return a[1] ? 0x88760867 : 0;  // D3DERR_MOREDATA
    if (!a[1] || !need) return 0;
    W32(a[1], it->second->program_type | words / 4 << 16);
    for (uint32_t i = 0; i < words; i++) W32(a[1] + 4 + i * 4, it->second->program[i]);
    return 0;
}

namespace {
// conkerlnr: binds a shader's declaration; the device names the object too, library code reads it there
void BindLayout(uint32_t h, std::shared_ptr<gpu::VertexShader> vs) {
    if (XDK_CDevice_VertexShader != xdk::kUnknown) {
        uint32_t object = h & 1 ? h - 1 : 0;
#if HAS_D3D_FvfShader
        if (!object) object = SYM(D3D_FvfShader);
#endif
        SetDev(XDK_CDevice_VertexShader, object);
        SetDev(XDK_CDevice_VertexShader + 4, h);
    }
    TOUCH(g_state.vs_handle);
    g_state.vs_handle = h;
    g_state.vs = vs;
    g_vu.layout = std::move(vs);
    g_vu.program_dirty = true;
    MarkDirty(kDirtyVertexShader);
}
// a program written into the instruction slots
void LoadProgram(uint32_t slot, const std::shared_ptr<gpu::VertexShader>& vs) {
    if (vs->program.empty() || size_t(slot) * 4 + vs->program.size() > g_vu.program.size()) return;
    std::copy(vs->program.begin(), vs->program.end(), g_vu.program.begin() + slot * 4);
    g_vu.whole = slot ? nullptr : vs;
    g_vu.program_dirty = true;
}
}  // namespace
X86_EXTERN_FUNC(GUEST_ORIG(D3DDevice_SetVertexShader));
HLE_STDCALL(D3DDevice_SetVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush)); // Queued vertices retain the declaration used when submitted.
    uint32_t h = a[0];
    if (Recording()) RecordOriginal(ctx, GUEST_ORIG(D3DDevice_SetVertexShader));
    // MVP05 native SetVertexShader at 0053A134 stores the handle at device+0798.
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_VertexShader));
    BindLayout(h, nullptr);
    if (h & 1) {
        auto it = g_vs.find(h);
        if (it != g_vs.end()) {
            BindLayout(h, it->second);
            LoadProgram(0, it->second);
            g_vu.start = 0;
            // constants declared with the shader load when it is selected
            for (auto& [reg, v] : it->second->constants)
                if (reg < 192) gpu::TouchVsc(g_state, reg), g_state.vsc[reg] = v;
        } else {
            LOG_FIRST(8, "d3d: SetVertexShader with unknown handle %08X", h);
        }
    }
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1Fast, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));  // constants pushed as raw commands before this call land first
    uint32_t reg = a[0];
    gpu::TouchVsc(g_state, reg);
    if (reg < 192) std::memcpy(g_state.vsc[reg].data(), HostPtr(a[1]), 16);
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));  // constants pushed as raw commands before this call land first
    uint32_t reg = a[0];
    gpu::TouchVsc(g_state, reg);
    if (reg < 192) std::memcpy(g_state.vsc[reg].data(), HostPtr(a[1]), 16);
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant4, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));  // constants pushed as raw commands before this call land first
    uint32_t reg = a[0], src = a[1];
    gpu::TouchVsc(g_state, reg, 4);
    for (uint32_t i = 0; i < 4 && reg + i < 192; i++) std::memcpy(g_state.vsc[reg + i].data(), HostPtr(src + i * 16), 16);
    return 0;
}

X86_EXTERN_FUNC(GUEST_ORIG(D3DDevice_SetVertexShaderConstantNotInlineFast));
HLE_FASTCALL(D3DDevice_SetVertexShaderConstantNotInlineFast, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (Recording()) return RecordOriginal(ctx, GUEST_ORIG(D3DDevice_SetVertexShaderConstantNotInlineFast));
    Walk(Dev(kDevPush));  // constants pushed as raw commands before this call land first
    uint32_t reg = a[0], src = a[1], dwords = a[2];
    gpu::TouchVsc(g_state, reg, dwords / 4);
    for (uint32_t i = 0; i < dwords / 4 && reg + i < 192; i++) std::memcpy(g_state.vsc[reg + i].data(), HostPtr(src + i * 16), 16);
    return 0;
}

HLE_STDCALL(D3DDevice_LoadVertexShader, 2) {
    LOG_FIRST(4, "d3d: LoadVertexShader %08X at %u is not supported", a[0], a[1]);
    return 0;
}
// SelectVertexShader(handle, address): the handle gives the declaration (often a stand-in), the address the program
// loaded into the instruction slots before. Handle 0 keeps the declaration.
// conkerlnr: the slots are kept as the hardware has them (VertexUnit), ResolveProgram joins both before a draw. The
// handle may be the library's static object, whose attributes SelectVertexShaderDirect has just copied.
void d3d::NoteProgramLoad(uint32_t slot, uint32_t handle) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(handle);
    if (it != g_vs.end()) LoadProgram(slot, it->second);
}
namespace {
std::shared_ptr<gpu::VertexShader> StaticLayout() {
    constexpr uint32_t kAttributes = SYM(D3D_StaticVertexShader) + 0x14;
    static std::map<std::array<uint32_t, 48>, std::shared_ptr<gpu::VertexShader>> made;
    std::array<uint32_t, 48> key;
    for (uint32_t r = 0; r < 16; r++)
        for (uint32_t i = 0; i < 3; i++) key[r * 3 + i] = R32(kAttributes + r * 16 + i * 4);
    auto& vs = made[key];
    if (!vs) {
        vs = std::make_shared<gpu::VertexShader>();
        for (uint32_t r = 0; r < 16; r++) {
            uint32_t stream = key[r * 3], offset = key[r * 3 + 1], type = key[r * 3 + 2] & 0xFF;
            if (type != 0x02 && (type & 0xF0) && stream < 16) vs->inputs[r] = {int(stream), offset, type};
        }
    }
    return vs;
}
}  // namespace
X86_EXTERN_FUNC(GUEST_ORIG(D3DDevice_SelectVertexShader));
HLE_STDCALL(D3DDevice_SelectVertexShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    uint32_t h = a[0], address = a[1];
    if (Recording()) RecordOriginal(ctx, GUEST_ORIG(D3DDevice_SelectVertexShader));
    if (h & 1) {
        auto it = g_vs.find(h);
        if (HAS_D3D_StaticVertexShader && h == (SYM(D3D_StaticVertexShader) | 1)) {
            BindLayout(h, StaticLayout());
        } else if (it != g_vs.end()) {
            BindLayout(h, it->second);
            for (auto& [reg, v] : it->second->constants)
                if (reg < 192) gpu::TouchVsc(g_state, reg), g_state.vsc[reg] = v;
        } else {
            BindLayout(h, nullptr);
            LOG_FIRST(8, "d3d: SelectVertexShader with unknown handle %08X at %u", h, address);
        }
    } else if (h) {
        BindLayout(h, nullptr);
        LOG_FIRST(4, "d3d: SelectVertexShader with FVF %08X at %u: the loaded program is not run", h, address);
    }
    g_vu.start = address;
    g_vu.program_dirty = true;
    return 0;
}
HLE_STDCALL(D3DDevice_SetShaderConstantMode, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_own_constants = a[0] & 0x10;  // D3DSCM_NORESERVEDCONSTANTS
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_CreatePixelShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto ps = std::make_shared<gpu::PixelShader>();
    std::memcpy(ps->def, HostPtr(a[0]), sizeof(ps->def));
    uint32_t rec = mem::AllocSystem(16, 16);
    ps->handle = rec;
    g_ps[rec] = ps;
    W32(a[1], rec);
    return 0;
}

HLE_STDCALL(D3DDevice_DeletePixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_ps.erase(a[0])) mem::FreeSystem(a[0]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShader, 1) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    NoteRecorded("SetPixelShader");
    g_state.ps = nullptr;
    if (!a[0]) return 0;
    auto it = g_ps.find(a[0]);
    if (it != g_ps.end()) {
        g_state.ps = it->second;
    } else if (XDK_PixelShader_Definition != xdk::kUnknown) {
        // made by library code the title inlined: the object points at its definition, handles are reused
        static std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> made;
        const void* def = HostPtr(R32(a[0] + XDK_PixelShader_Definition));
        auto& ps = made[a[0]];
        if (!ps || std::memcmp(ps->def, def, sizeof(ps->def))) {
            ps = std::make_shared<gpu::PixelShader>();
            ps->handle = a[0];
            std::memcpy(ps->def, def, sizeof(ps->def));
        }
        g_state.ps = ps;
    } else {
        LOG_FIRST(8, "d3d: SetPixelShader with unknown handle %08X", a[0]);
        return 0;
    }
    // the definition loads the combiner state like the XDK pushes it
    const uint32_t* d = g_state.ps->def;
    auto put = [&](uint32_t method, uint32_t v) {
        gpu::TouchSimple(g_state, method >> 2);
        g_state.simple[method >> 2] = v;
    };
    for (int i = 0; i < 8; i++) {
        put(gpu::kMPsAlphaInputs + i * 4, d[0 + i]);
        put(gpu::kMPsConstant0 + i * 4, d[10 + i]);
        put(gpu::kMPsConstant1 + i * 4, d[18 + i]);
        put(gpu::kMPsAlphaOutputs + i * 4, d[26 + i]);
        put(gpu::kMPsRgbInputs + i * 4, d[34 + i]);
        put(gpu::kMPsRgbOutputs + i * 4, d[45 + i]);
    }
    put(gpu::kMPsFinalAbcd, d[8]);
    put(gpu::kMPsFinalEfgh, d[9]);
    put(gpu::kMPsCompareMode, d[42]);
    put(gpu::kMPsFinalConstant0, d[43]);
    put(gpu::kMPsFinalConstant1, d[44]);
    put(gpu::kMPsCombinerCount, d[53]);
    put(gpu::kMPsDotMapping, d[55]);
    put(gpu::kMPsInputTexture, d[56]);
    put(0x1E70, d[54]);
    SetComplex(gpu::kRsPsTextureModes, d[54]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShaderConstant, 3) {
    WalkPending();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t reg = a[0], src = a[1], n = a[2];
    TOUCH(g_state.psc);
    for (uint32_t i = 0; i < n && reg + i < 16; i++) std::memcpy(g_state.psc[reg + i].data(), HostPtr(src + i * 16), 16);
    gpu::ApplyPixelConstants(g_state, reg, n);
    return 0;
}

// drawing

X86_EXTERN_FUNC(GUEST_ORIG(D3DDevice_DrawVertices));
HLE_STDCALL(D3DDevice_DrawVertices, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (Recording()) return RecordOriginal(ctx, GUEST_ORIG(D3DDevice_DrawVertices));
    Walk(Dev(kDevPush));  // a visibility test begun since the last draw counts this one
    SyncDeferred();
    FlushInputs();
    DrawBound(a[0], a[1], a[2], nullptr);
    return 0;
}

X86_EXTERN_FUNC(GUEST_ORIG(D3DDevice_DrawIndexedVertices));
HLE_STDCALL(D3DDevice_DrawIndexedVertices, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (Recording()) {
        return RecordOriginal(ctx, GUEST_ORIG(D3DDevice_DrawIndexedVertices));
    }
    Walk(Dev(kDevPush));
    SyncDeferred();
    const uint8_t* indices = a[2] ? static_cast<const uint8_t*>(HostPtr(a[2])) : nullptr;
    FlushInputs();
    DrawBound(a[0], 0, a[1], indices);
    return 0;
}

// DrawVerticesUP(prim, count, vertices, stride): the vertices are copied to a ring the render thread reads, stream 0
// points there through a vertex buffer header for the draw. A half of the ring is written again once the draws
// that read it are done.
namespace {
constexpr uint32_t kUpRing = 4u << 20, kUpHalf = kUpRing / 2;
uint32_t g_up_ring = 0, g_up_pos = 0, g_up_header = 0, g_up_fence[2] = {};

uint32_t UpVertices(const void* src, uint32_t bytes) {
    if (!g_up_ring) {
        g_up_ring = mem::AllocContiguous(kUpRing, 0, 0xFFFFFFFF, 0x1000);
        g_up_header = mem::AllocSystem(20);
        std::memset(HostPtr(g_up_header), 0, 20);
        W32(g_up_header, 1);  // a vertex buffer, one reference
    }
    bytes = std::min(bytes, kUpHalf);
    uint32_t room = (bytes + 63) & ~63u;
    uint32_t pos = g_up_pos + room > kUpRing ? 0 : g_up_pos;
    uint32_t from = g_up_pos ? (g_up_pos - 1) / kUpHalf : 1, to = (pos + room - 1) / kUpHalf;
    if (to != from) {
        g_up_fence[from] = g_backend->Fence();
        g_backend->WaitFence(g_up_fence[to]);
    }
    std::memcpy(HostPtr(g_up_ring + pos), src, bytes);
    g_up_pos = pos + room;
    W32(g_up_header + 4, mem::PhysicalFromVirtual(g_up_ring + pos));
    return g_up_header;
}

void DrawUp(uint32_t prim, uint32_t count, const void* vertices, uint32_t stride) {
    if (!g_backend || !count || !stride) return;
    SyncDeferred();
    ResolveProgram();
    auto stream = g_state.streams[0];
    g_state.streams[0] = {UpVertices(vertices, count * stride), stride};
    CountDraw(prim, count);
    g_backend->Draw(g_state, prim, 0, count, nullptr);
    g_state.streams[0] = stream;
    MarkDirty(kDirtyStreams);  // conkerlnr: the vertices went inline, the streams are set again for the next draw
}

// bytes per vertex of the bound format: stream 0 of the FVF or of the shader's declaration
uint32_t VertexBytes() {
    ResolveProgram();
    if (g_state.vs_handle & 1) return g_state.vs ? g_state.vs->stream_stride[0] : 0;
    gpu::VertexShader fvf;
    gpu::FvfInputs(g_state.vs_handle, fvf);
    return fvf.stream_stride[0];
}

// conkerlnr: vertices pushed inline (0x1818). The hardware takes the attributes in slot order, each at a multiple of its
// component size, and a vertex ends on a dword; a declaration may pack them tighter (3 shorts at 16, 2 floats at 22 of
// 30 bytes arrive at 24 of 32). False when the words are no whole vertices.
bool DrawInline(uint32_t prim, const std::vector<uint32_t>& words) {
    const uint32_t bytes = uint32_t(words.size()) * 4, declared = VertexBytes();
    if (!declared) return false;
    std::shared_ptr<gpu::VertexShader> bound = g_state.vs;
    if (declared % 4 == 0 || !(g_state.vs_handle & 1) || !bound) {
        if (bytes % declared) return false;
        DrawUp(prim, bytes / declared, words.data(), declared);
        return true;
    }
    struct Made {
        std::shared_ptr<gpu::VertexShader> from, vs;
    };
    // the render thread tells shaders apart by pointer: one object per declaration, both kept alive
    static std::map<const void*, Made> made;
    Made& m = made[bound.get()];
    if (!m.vs) {
        m.from = bound;
        m.vs = std::make_shared<gpu::VertexShader>(*bound);
        uint32_t end = 0;
        for (uint32_t r = 0; r < 16; r++) {
            auto& in = m.vs->inputs[r];
            if (in.stream != 0 || !in.type || in.type == 0x02) continue;
            const uint32_t kind = in.type & 15, n = in.type >> 4 & 15;
            const uint32_t comp = kind == 1 || kind == 5 ? 2 : kind == 4 ? 1 : 4;
            const uint32_t size = kind == 0 || kind == 6 ? 4 : in.type == 0x72 ? 12 : comp * n;
            const uint32_t at = (end + comp - 1) & ~(comp - 1);
            LOG_FIRST(16, "inline layout: v%u type %02X offset %u, declared %u", r, in.type, at, in.offset);
            in.offset = at;
            end = at + size;
        }
        m.vs->stream_stride[0] = (end + 3) & ~3u;
        for (uint32_t i = 0; i + 8 <= words.size() && i < 16; i += 8)
            LOG_FIRST(8, "inline words: %08X %08X %08X %08X %08X %08X %08X %08X", words[i], words[i + 1], words[i + 2],
                      words[i + 3], words[i + 4], words[i + 5], words[i + 6], words[i + 7]);
    }
    const uint32_t stride = m.vs->stream_stride[0];
    if (!stride || bytes % stride) return false;
    g_state.vs = m.vs;
    TOUCH(g_state.vs_handle);
    DrawUp(prim, bytes / stride, words.data(), stride);
    g_state.vs = bound;
    TOUCH(g_state.vs_handle);
    return true;
}

uint32_t g_push_begin = 0;
}  // namespace

// Begin/End immediate mode. Titles inline Begin and the vertex data calls, so their commands are read from the scratch buffer.
namespace d3d {
namespace {
uint32_t g_im_prim = 0, g_im_mask = 0;  // open primitive, slots it wrote
float g_im_attr[64];                    // 16 slots of x y z w
std::vector<float> g_im_vertices;       // every slot per vertex
std::vector<uint32_t> g_im_inline;      // NV097_INLINE_ARRAY words across packets

// visibility tests: depth passing pixels are counted while enabled, a report gets the count since the clear,
// at a physical address in the first 16 MB
inline void ApplyVisibilityMethod(uint32_t m, uint32_t v) {
    if (m < gpu::kMClearReport || m > gpu::kMGetReport) return;  // nearly every method
    constexpr uint32_t kReportAddressMask = 0xFFFFFF;
    if (m == gpu::kMCountEnable) gpu::TouchSimple(g_state, gpu::kMCountEnable >> 2), g_state.simple[gpu::kMCountEnable >> 2] = v;
    if (!g_backend) return;
    if (m == gpu::kMClearReport) g_backend->ClearReport();
    if (m == gpu::kMGetReport) g_backend->GetReport(mem::VirtualFromPhysical(v & kReportAddressMask));
}

// vertex shader constants written as raw commands (the inline SetVertexShaderConstant and titles' own pushes,
// e.g. skinning matrices): NV097_SET_TRANSFORM_CONSTANT_LOAD picks the slot (0..191, register + 96), each
// write to NV097_SET_TRANSFORM_CONSTANT[0..31] fills the next component, the slot advancing every four.
// Returns true when the method was one of them.
uint32_t g_vsc_slot = 0, g_vsc_comp = 0;
bool ApplyConstantMethod(uint32_t m, uint32_t v) {
    constexpr uint32_t kConstantLoad = 0x1EA4, kConstant = 0x0B80, kConstantEnd = 0x0C00;
    if (m == kConstantLoad) {
        g_vsc_slot = v;
        g_vsc_comp = 0;
        return true;
    }
    if (m < kConstant || m >= kConstantEnd) return false;
    if (g_vsc_slot < 192) {
        gpu::TouchVsc(g_state, g_vsc_slot);
        float f;
        std::memcpy(&f, &v, 4);
        g_state.vsc[g_vsc_slot][g_vsc_comp] = f;
    }
    if (++g_vsc_comp == 4) {
        g_vsc_comp = 0;
        g_vsc_slot++;
    }
    return true;
}

// A packet of n values from the guest address p, all of them for the constants: taken in one go. False when it is not one.
bool ApplyConstantPacket(uint32_t head, uint32_t method, uint32_t n, uint32_t p) {
    constexpr uint32_t kConstant = 0x0B80, kConstantEnd = 0x0C00;
    if (!n || (head & 0x40000000) || method < kConstant || method + n * 4 > kConstantEnd) return false;
    const uint32_t at = g_vsc_slot * 4 + g_vsc_comp;
    if (g_vsc_slot >= 192 || at + n > 192 * 4) return false;
    gpu::TouchVsc(g_state, g_vsc_slot, (g_vsc_comp + n + 3) / 4);
    std::memcpy(g_state.vsc[0].data() + at, HostPtr(p), n * 4);
    g_vsc_slot = (at + n) / 4;
    g_vsc_comp = (at + n) % 4;
    return true;
}

// draws the open primitive: the slots it wrote are FLOAT4 inputs of the bound program, or of the fixed pipeline
void EndPrimitive() {
    struct Made {
        std::shared_ptr<gpu::VertexShader> from, vs;
    };
    // the render thread tells shaders apart by pointer: one object per program and slot set, the program kept alive
    static std::map<std::pair<gpu::VertexShader*, uint32_t>, Made> made;
    static std::vector<float> packed;
    ResolveProgram();
    uint32_t prim = g_im_prim, count = uint32_t(g_im_vertices.size() / 64), handle = g_state.vs_handle;
    g_im_prim = 0;
    if (prim && !g_im_inline.empty()) {
        if (!DrawInline(prim, g_im_inline))
            LOGR("inline draw rejected: bytes=%u stride=%u", uint32_t(g_im_inline.size()) * 4, VertexBytes());
        g_im_inline.clear();
        return;
    }
    if (!prim || !count) return;
    if (!(handle & 1) && (handle & 0xE) == 4) LOG_FIRST(1, "d3d: pretransformed immediate mode vertices are not supported");
    auto bound = g_state.vs, from = handle & 1 ? bound : nullptr;
    Made& m = made[{from.get(), g_im_mask}];
    if (!m.vs) {
        m.from = from;
        m.vs = std::make_shared<gpu::VertexShader>();
        if (from) {
            m.vs->program = from->program;
            m.vs->program_type = from->program_type;
        }
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) {
                m.vs->inputs[s] = {0, m.vs->stream_stride[0], 0x42};
                m.vs->stream_stride[0] += 16;
            }
    }
    packed.clear();
    for (uint32_t v = 0; v < count; v++)
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) packed.insert(packed.end(), &g_im_vertices[v * 64 + s * 4], &g_im_vertices[v * 64 + s * 4] + 4);
    g_state.vs = m.vs;
    TOUCH(g_state.vs_handle);
    g_state.vs_handle = handle | 1;
    DrawUp(prim, count, packed.data(), m.vs->stream_stride[0]);
    g_state.vs = bound;
    TOUCH(g_state.vs_handle);
    g_state.vs_handle = handle;
}

// reads the commands pushed since the last call: vertex data between a begin and an end is drawn, visibility tests
// are run, the rest is skipped
void Walk(uint32_t end) {
    if (!g_walk || end < g_walk || end > g_scratch_push + g_scratch_size) return;
    for (uint32_t p = g_walk; p + 4 <= end;) {
        // count in bits 18 to 28, bit 30 keeps the method for every value
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        p += 4;
        if ((head & 0xA0030003) || n * 4 > end - p) break;  // anything but a method header
        if (ApplyConstantPacket(head, method, n, p)) {
            p += n * 4;
            continue;
        }
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4, v = R32(p);
            float f, *a = g_im_attr;
            bool last = true;  // the slot's last component
            std::memcpy(&f, &v, 4);
            ApplyVisibilityMethod(m, v);
            if (ApplyConstantMethod(m, v) || ApplyVertexMethod(m, v)) continue;
            if (m == 0x1818) {
                if (g_im_prim) g_im_inline.push_back(v);
                continue;
            }
            if (m == 0x17FC) {  // begin/end, 0 ends
                if (v) {
                    g_im_prim = v;
                    g_im_mask = 0;
                    g_im_vertices.clear();
                    g_im_inline.clear();
                } else {
                    EndPrimitive();
                }
                continue;
            } else if (m >= 0x1880 && m < 0x1900) {  // 2 floats, z = 0 and w = 1
                a += (m - 0x1880) / 8 * 4;
                last = (m - 0x1880) / 4 & 1;
                a[last] = f;
                a[2] = 0;
                a[3] = 1;
            } else if (m >= 0x1900 && m < 0x1940) {
                // conkerlnr: 2 signed 16 bit numbers, z = 0 and w = 1: the quad that copies the picture into another
                // texture (0x3EB547, 0x3EA934), which rain drops then show bent
                a += (m - 0x1900) / 4 * 4;
                a[0] = int16_t(v);
                a[1] = int16_t(v >> 16);
                a[2] = 0;
                a[3] = 1;
            } else if (m >= 0x1980 && m < 0x1A00) {  // 4 signed 16 bit numbers
                a += (m - 0x1980) / 8 * 4;
                last = (m - 0x1980) / 4 & 1;
                a[last * 2] = int16_t(v);
                a[last * 2 + 1] = int16_t(v >> 16);
            } else if (m >= 0x1940 && m < 0x1980) {  // 4 bytes
                a += (m - 0x1940) / 4 * 4;
                for (int c = 0; c < 4; c++) a[c] = (v >> c * 8 & 0xFF) / 255.0f;
            } else if (m >= 0x1A00 && m < 0x1B00) {  // 4 floats
                a += (m - 0x1A00) / 16 * 4;
                last = ((m - 0x1A00) / 4 & 3) == 3;
                a[(m - 0x1A00) / 4 & 3] = f;
            } else if (m >= 0x1500 && m < 0x150C) {  // position, 3 floats and w = 1
                last = m == 0x1508;
                a[(m - 0x1500) / 4] = f;
                a[3] = 1;
            } else if (m >= 0x1518 && m < 0x1528) {  // position, 4 floats
                last = m == 0x1524;
                a[(m - 0x1518) / 4] = f;
            } else {
                // FABLE: the title's inlined render state setters (0x851410..0x851CF0, called by its state cache
                // 0x654D0) push their methods here: kept as simple states, as EndPush does
                if (m >> 2 < g_state.simple.size()) gpu::TouchSimple(g_state, m >> 2), g_state.simple[m >> 2] = v;
                continue;
            }
            if (!g_im_prim) continue;
            g_im_mask |= 1u << (a - g_im_attr) / 4;
            if (a == g_im_attr && last) g_im_vertices.insert(g_im_vertices.end(), g_im_attr, g_im_attr + 64);
        }
    }
    g_walk = end;
}
}  // namespace
}  // namespace d3d

// FABLE: DrawIndexedVerticesUP(prim, count, 16 bit indices, vertices, stride); the library writes the vertices inline
// into the push buffer and hangs past the scratch buffer. The indices are resolved into a vertex list for DrawUp.
HLE_STDCALL(D3DDevice_DrawIndexedVerticesUP, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    uint32_t prim = a[0], count = a[1], stride = a[4];
    if (!count || !stride || !a[2] || !a[3]) return 0;
    static std::vector<uint8_t> list;
    list.resize(size_t(count) * stride);
    const uint16_t* idx = static_cast<const uint16_t*>(HostPtr(a[2]));
    const uint8_t* src = static_cast<const uint8_t*>(HostPtr(a[3]));
    for (uint32_t i = 0; i < count; i++) std::memcpy(&list[size_t(i) * stride], src + size_t(idx[i]) * stride, stride);
    DrawUp(prim, count, list.data(), stride);
    return 0;
}

HLE_STDCALL(D3DDevice_DrawVerticesUP, 4) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    DrawUp(a[0], a[1], HostPtr(a[2]), a[3]);
    return 0;
}

// BeginPush(dwords) hands out room for raw hardware commands, EndPush(end) runs what the title wrote there:
// a primitive between two begin/end writes with its vertices inline, any other method as a simple state.
HLE_STDCALL(D3DDevice_BeginPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_push_begin = ScratchPush(a[0] * 4);
    return g_push_begin;
}

HLE_STDCALL(D3DDevice_EndPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    constexpr uint32_t kBeginEnd = 0x17FC, kInlineArray = 0x1818;
    static std::vector<uint32_t> vertices;
    uint32_t prim = 0;
    for (uint32_t p = g_push_begin, end = a[0]; g_push_begin && p + 4 <= end;) {
        // count in bits 18 to 28, bit 30 keeps the method for every value
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        p += 4;
        if ((head & 0xA0030003) || n * 4 > end - p) {  // anything but a method header
            LOG_FIRST(8, "d3d: EndPush stops at command %08X, %u bytes before the end", head, end - p);
            break;
        }
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4, v = R32(p);
            ApplyVisibilityMethod(m, v);
            if (ApplyConstantMethod(m, v) || ApplyVertexMethod(m, v)) continue;
            if (m == kInlineArray) {
                if (prim) vertices.push_back(v);
            } else if (m != kBeginEnd) {
                if (m >> 2 < g_state.simple.size()) gpu::TouchSimple(g_state, m >> 2), g_state.simple[m >> 2] = v;
            } else if (v) {
                prim = v;
                vertices.clear();
            } else if (prim) {
                if (!DrawInline(prim, vertices))
                    LOG_FIRST(8, "d3d: EndPush primitive %u dropped, %u bytes of vertices of %u", prim,
                              uint32_t(vertices.size()) * 4, VertexBytes());
                prim = 0;
            }
        }
    }
    g_push_begin = 0;
    ScratchPush();
    return a[0];
}

// frame buffer compression tiles are the console's memory controller's business
HLE_STDCALL(D3DDevice_SetTile, 2) { return 0; }
// FABLE: the library's tile write to the NV2A registers (game.toml D3D_SetTileHardware), which reads them back and
// waits for the graphics engine to idle: there are no such registers here, and tiles do not matter to the renderer
HLE_STDCALL(D3D_SetTileHardware, 2) { return 1; }
HLE_STDCALL(D3D_SetTileHardwareSet, 7) { return 1; }

// the library's Begin pushes the start of the primitive, here it is opened
HLE_STDCALL(D3DDevice_Begin, 1) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    g_im_prim = a[0];
    g_im_mask = 0;
    g_im_vertices.clear();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) | 0x800);
    return 0;
}
// the library's End pushes the end of the primitive, here it is drawn
HLE_STDCALL(D3DDevice_End, 0) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    EndPrimitive();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) & ~0x1800u);
    return 0;
}

// FABLE: RunPushBuffer(push buffer, fixup) plays a precompiled NV2A command buffer. Fable's buffers hold a reserved
// NOP block and texture binds (0x1B00 + stage * 0x40: offset, format), patched per run by the fixup
// (D3DFixup: +4 data, +0xC run offset; entries {bytes, offset, words} up to 0xFFFFFFFF). The fixup is applied
// and the texture binds are bound through per-stage headers; constants are taken. The meshes with more bones than the
// palette holds (0x199AB0: bodies, legs, torsos) are recorded whole: per bone batch the constants (fixup), then
// begin/end (0x17FC) around index packets (0x1800 two 16 bit indices a word, 0x1808 one 32 bit index) or vertex ranges
// (0x1810 start | count - 1 << 24). Those are drawn from the bound streams, in order with the constants before them.
// conkerlnr: vertex inputs (0x1720, 0x1760) and programs are taken as from the scratch buffer, jumps inside the buffer
// (0x53B620 writes them to skip hidden parts and to choose a variant) are followed, other methods are kept as simple
// states (0x53B5C0 patches render states in). The last dword is the library's return jump.
HLE_STDCALL(D3DDevice_RunPushBuffer, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    static uint32_t headers[4];
    uint32_t pb = a[0], data = pb ? R32(pb + 4) : 0, size = pb ? R32(pb + 0xC) : 0;
    if (!data || !size) return 0;
    if (uint32_t f = a[1]) {
        uint32_t fd = R32(f + 4);
        for (uint32_t p = fd ? fd + R32(f + 0xC) : 0, guard = 0; p && guard < 4096; guard++) {
            uint32_t bytes = R32(p);
            if (bytes == 0xFFFFFFFF || bytes > size) break;
            uint32_t off = R32(p + 4);
            if (off + bytes > size) break;
            for (uint32_t i = 0; i < bytes; i += 4) W32(data + off + i, R32(p + 8 + i));
            p += 8 + ((bytes + 3) & ~3u);
        }
    }
    if (Recording()) {  // a buffer played into another one: its commands are copied there
        uint32_t to = Dev(kDevPush), n = size - 4;
        LOG_FIRST(8, "d3d: push buffer %08X (%u bytes) played while recording %08X", pb, n, Dev(0x764));
        if (to + n < Dev(kDevThreshold) + 0x200) {
            std::memcpy(HostPtr(to), HostPtr(data), n);
            SetDev(kDevPush, to + n);
        } else {
            LOG_FIRST(8, "d3d: no room for it");
        }
        return 0;
    }
    FlushInputs();
    // the addresses are the library's with base vertex 0
    struct BaseVertex {
        uint32_t was = g_state.base_vertex;
        BaseVertex() { TOUCH(g_state.base_vertex), g_state.base_vertex = 0; }
        ~BaseVertex() { TOUCH(g_state.base_vertex), g_state.base_vertex = was; }
    } base_vertex;
    uint32_t tex[4][2] = {}, set = 0, jumps = 0;
    uint32_t prim = 0, next_vertex = 0, first_vertex = 0, ranged = 0, draws = 0;
    bool stage_hw = false;   // it wrote texture addressing or filters since then
    bool combiners = false;  // the buffer wrote combiner registers since its last draw
    static std::vector<uint16_t> list;  // the open primitive's indices; the backend copies them in Draw
    auto bind_textures = [&] {
        for (uint32_t st = 0; st < 4; st++) {
            if (!(set >> st & 1)) continue;
            TOUCH(g_state.textures[st]);
            if (!tex[st][0] && !tex[st][1]) {  // unbound
                g_state.textures[st] = 0;
                continue;
            }
            uint32_t& h = headers[st];
            if (!h) {
                h = mem::AllocSystem(20, 16);
                W32(h, 0x00040001);  // texture, one reference
                W32(h + 8, 0);
                W32(h + 16, 0);
            }
            W32(h + 4, tex[st][0]);
            W32(h + 12, tex[st][1]);
            g_state.textures[st] = h;
        }
        set = 0;
    };
    auto end_primitive = [&] {
        uint32_t count = ranged ? ranged : uint32_t(list.size());
        if (prim && count) {
            if (combiners) BindCombiners(), combiners = false;
            bind_textures();  // every part of a mesh may bring its own (0xD4B96 records them before each draw)
            if (!draws++ || stage_hw) SyncDeferred();
            stage_hw = false;
            DrawBound(prim, ranged ? first_vertex : 0, count,
                      ranged ? nullptr : reinterpret_cast<const uint8_t*>(list.data()));
        }
        prim = 0;
    };
    const uint32_t end = data + size - 4;
    for (uint32_t p = data; p + 4 <= end;) {
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        p += 4;
        if ((head & 3) == 1 || (head & 0xE0000003) == 0x20000000) {
            uint32_t to = ((head & 0x0FFFFFFC) - (data & 0x0FFFFFFF)) & 0x0FFFFFFF;
            if (to < size - 4 && jumps++ < 4096) {
                p = data + to;
                continue;
            }
            LOG_FIRST(8, "d3d: RunPushBuffer %08X leaves through jump %08X at %X of %X", pb, head, p - 4 - data, size);
            break;
        }
        if ((head & 0xA0030003) || n * 4 > end - p) {
            LOG_FIRST(8, "d3d: RunPushBuffer %08X stops at command %08X, %X of %X", pb, head, p - 4 - data, size);
            break;
        }
        if (method == 0x100) {  // NOP: reserved space
            p += n * 4;
            continue;
        }
        if (ApplyConstantPacket(head, method, n, p)) {
            p += n * 4;
            continue;
        }
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4, v = R32(p);
            if (ApplyConstantMethod(m, v) || ApplyVertexMethod(m, v)) continue;
            if (m >= 0x1B00 && m < 0x1C00 && ((m - 0x1B00) & 0x3F) < 8) {
                uint32_t st = (m - 0x1B00) >> 6;
                tex[st][((m - 0x1B00) & 0x3F) >> 2] = v;
                set |= 1u << st;
                continue;
            }
            if (m >= 0x1B00 && m < 0x1C00 && ((m & 0x3F) == 0x08 || (m & 0x3F) == 0x14)) {
                uint32_t st = (m - 0x1B00) >> 6;
                StageHw& hw = g_stage_hw[st];
                hw.Take(static_cast<const uint32_t*>(HostPtr(kTextureState + st * kStageStates * 4)));
                ((m & 0x3F) == 0x08 ? hw.address : hw.filter) = v;
                stage_hw = true;
                continue;
            }
            if (m == 0x17FC) {
                end_primitive();
                prim = v, ranged = 0;
                list.clear();
                continue;
            }
            if (m == 0x1800) {
                if (prim) list.push_back(uint16_t(v)), list.push_back(uint16_t(v >> 16));
                continue;
            }
            if (m == 0x1808) {
                if (prim) list.push_back(uint16_t(v));
                continue;
            }
            if (m == 0x1810) {
                uint32_t start = v & 0xFFFFFF, n_v = (v >> 24) + 1;
                if (!ranged) first_vertex = start;
                else if (start != next_vertex) LOG_FIRST(8, "d3d: RunPushBuffer vertex ranges with a gap: %u after %u", start, next_vertex);
                next_vertex = start + n_v, ranged += n_v;
                continue;
            }
            combiners |= IsCombinerMethod(m);
            // each method is reported once
            static std::array<bool, 0x800> seen{};
            if (m >> 2 < seen.size() && !seen[m >> 2]) {
                seen[m >> 2] = true;
                LOGR("d3d: RunPushBuffer method %04X = %08X kept as a simple state", m, v);
            }
            if (m >> 2 < g_state.simple.size()) gpu::TouchSimple(g_state, m >> 2), g_state.simple[m >> 2] = v;
        }
    }
    if (combiners) BindCombiners();
    bind_textures();
    return 0;
}
