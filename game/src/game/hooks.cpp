// Conker: Live & Reloaded: hooks for default.xbe. A strong definition replaces the recompiled function at that address:
//
// #include "xdk/hle.h"
//
// X86_EXTERN_FUNC(__imp__sub_00012345);
// X86_FUNC(sub_00012345) {
//     __imp__sub_00012345(ctx, base);  // the original
// }
//
// [[hook]] entries in config/game.toml call the functions below (void name(X86Context&, uint8_t*)).
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_set>

#include "app/app.h"
#include "core/log.h"
#include "cpu/x86_context.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

// The D3D lock functions hand out the write combined view of a surface at 0xF0000000. The Switch does not map it, so
// each such pointer is folded onto the same memory at 0x80000000. tools/analysis/wcsearch.py lists the instructions
// ("or <reg>, 0xF0000000"); add one [[hook]] with after = true for each one in the D3D section and name the function
// of its register.
#ifdef __SWITCH__
#define PORT_FOLD(name, reg) \
    void name(X86Context& ctx, uint8_t*) { if (ctx.reg >= 0xF0000000u) ctx.reg -= 0x70000000u; }
#else
#define PORT_FOLD(name, reg) \
    void name(X86Context&, uint8_t*) {}
#endif
PORT_FOLD(PortFoldWriteCombinedEax, eax)
PORT_FOLD(PortFoldWriteCombinedEcx, ecx)
PORT_FOLD(PortFoldWriteCombinedEdx, edx)
PORT_FOLD(PortFoldWriteCombinedEbx, ebx)
PORT_FOLD(PortFoldWriteCombinedEsi, esi)
PORT_FOLD(PortFoldWriteCombinedEdi, edi)

// on_true hook that always takes its jump: skips code that only waits for the console's hardware
bool PortAlways(X86Context&, uint8_t*) { return true; }

// The sound chip's sample counter (0xFE80200C, 48 kHz): XACT times its sounds by it. on_true jumps over the read.
static uint32_t SoundClock() {
    using namespace std::chrono;
    return uint32_t(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count() * 48 / 1000);
}
bool PortSoundClockEax(X86Context& ctx, uint8_t*) { ctx.eax = SoundClock(); return true; }
bool PortSoundClockEbx(X86Context& ctx, uint8_t*) { ctx.ebx = SoundClock(); return true; }

// free(pointer, attributes) at its first instruction: true for an object of the host's pool, freed here
bool PortFreeHostObject(X86Context& ctx, uint8_t* base) {
    uint32_t p = *reinterpret_cast<uint32_t*>(base + ctx.esp + 4);
    if (p < mem::kSystemBase || p >= mem::kSystemBase + mem::kSystemSize) return false;
    mem::FreeSystem(p);
    return true;
}

// the loading screen 0x2AD3B0 draws without a swap until its callback says the loaders are done (loop 0x2AAE96)
void PortShowLoadingScreen(X86Context&, uint8_t*) { d3d::ShowWithoutSwap(); }

// diagnosis, with a file named uvdiag beside the NRO: the texture addressing in the title's materials as loaded
// (0x3F4E20: material eax, layer ecx; 0x2C bytes per layer, address U V W at +4 +5 +6)
X86_EXTERN_FUNC(__imp__sub_003F4E20);
X86_FUNC(sub_003F4E20) {
    static const bool want = [] {
        FILE* f = std::fopen((app::ExeDir() / "uvdiag").string().c_str(), "rb");
        if (f) std::fclose(f);
        return f != nullptr;
    }();
    if (want) {
        static std::unordered_set<uint64_t> seen;
        const uint8_t* layers = static_cast<const uint8_t*>(
            kernel::HostPtr(*static_cast<const uint32_t*>(kernel::HostPtr(ctx.eax + 8))));
        const uint8_t* m = layers + ctx.ecx * 0x2C;
        if (seen.size() < 1500 && seen.insert(uint64_t(ctx.eax) << 8 | ctx.ecx).second) {
            uint32_t w[11];
            std::memcpy(w, m, sizeof(w));
            LOGR("uvmat: %08X layer %u from %08X: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X", ctx.eax, ctx.ecx,
                 *static_cast<const uint32_t*>(kernel::HostPtr(ctx.esp)), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10]);
        }
    }
    __imp__sub_003F4E20(ctx, base);
}
