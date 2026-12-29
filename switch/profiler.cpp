// Sampling profiler (profile = true in the settings), after the one in R-drg's defjam-sw (src/switch_nx.c, MIT).
// The console has no profiler and the emulator's costs are not the console's. A thread above the game's wakes every
// millisecond, pauses each busy registered thread (svcSetThreadActivity), reads its pc, lr and up to five return
// addresses of the x29 chain (svcGetThreadContext3) and lets it run again. "Busy" is decided every 100 ms from the
// threads' tick counts: over 10 % of a core. Samples go to logs/prof.bin every 10 s as 32 byte records (thread slot,
// time, pc, lr, returns, as offsets into the NRO); the log names the slots. tools/prof_report.py turns them into
// tables per function with the ELF: nothing is resolved on the console. A few percent of one core while on.
#include <switch.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "host.h"
#include "kernel/kernel.h"

// the NRO's load address: _start is the first instruction, ELF address 0
extern "C" void _start(void);

namespace {

struct Sample {
    uint16_t slot, time;  // time in 10 ms units since the profiler started (wraps after 655 s)
    uint32_t pc, lr, ret[5];
};
static_assert(sizeof(Sample) == 32);

constexpr int kMaxThreads = 48;
constexpr unsigned kMaxSamples = 60000;  // 10 s at 1 kHz of up to six busy threads

std::mutex g_lock;
Handle g_handles[kMaxThreads];
char g_names[kMaxThreads][24];
int g_count = 0;

Sample g_samples[kMaxSamples];
unsigned g_n = 0;
uint64_t g_t0 = 0;
std::string g_path;
Thread g_thread;

uint32_t Offset(uint64_t a) {
    uint64_t base = reinterpret_cast<uintptr_t>(&_start);
    return a >= base && a - base < 0xFFFFFFFFull ? uint32_t(a - base) : 0xFFFFFFFFu;
}

void Flush() {
    if (!g_n) return;
    if (FILE* f = std::fopen(g_path.c_str(), "ab")) {
        std::fwrite(g_samples, sizeof(Sample), g_n, f);
        std::fclose(f);
    }
    g_n = 0;
}

void LogSlots() {
    std::string line = "prof: slots";
    std::lock_guard lock(g_lock);
    for (int i = 0; i < g_count; i++) line += " " + std::to_string(i) + "=" + g_names[i];
    LOGR("%s", line.c_str());
}

void Loop(void*) {
    Handle h[kMaxThreads];
    uint64_t last[kMaxThreads] = {}, t_list = 0, t_flush = armGetSystemTick();
    bool busy[kMaxThreads] = {};
    int n = 0;
    const uint64_t freq = armGetSystemTickFreq();
    for (;;) {
        svcSleepThread(1000000ull);
        uint64_t now = armGetSystemTick();
        if (now - t_list > freq / 10) {
            {
                std::lock_guard lock(g_lock);
                n = g_count;
                std::memcpy(h, g_handles, sizeof(Handle) * size_t(n));
            }
            uint64_t span = now - t_list;
            for (int i = 0; i < n; i++) {
                uint64_t t = 0;
                if (R_FAILED(svcGetInfo(&t, InfoType_ThreadTickCount, h[i], uint64_t(-1)))) t = 0;
                busy[i] = t_list && (t - last[i]) * 10 > span;  // thread ticks run at the system tick's 19.2 MHz
                last[i] = t;
            }
            t_list = now;
        }
        for (int i = 0; i < n && g_n < kMaxSamples; i++) {
            if (!busy[i] || R_FAILED(svcSetThreadActivity(h[i], ThreadActivity_Paused))) continue;
            ThreadContext ctx;
            if (R_SUCCEEDED(svcGetThreadContext3(&ctx, h[i]))) {
                Sample& o = g_samples[g_n++];
                o.slot = uint16_t(i);
                o.time = uint16_t((now - g_t0) / (freq / 100));
                o.pc = Offset(ctx.pc.x);
                o.lr = Offset(ctx.lr);
                std::memset(o.ret, 0xFF, sizeof(o.ret));
                // the x29 chain inside the stack's own mapping: the thread is paused and its stack is ours
                MemoryInfo mi;
                u32 pi;
                if (!(ctx.fp & 7) && R_SUCCEEDED(svcQueryMemory(&mi, &pi, ctx.fp)) && (mi.perm & Perm_R)) {
                    uint64_t fp = ctx.fp, lo = mi.addr, hi = mi.addr + mi.size;
                    for (int k = 0; k < 5 && fp >= lo && fp + 16 <= hi && !(fp & 7); k++) {
                        const uint64_t* frame = reinterpret_cast<const uint64_t*>(fp);
                        o.ret[k] = Offset(frame[1]);
                        if (frame[0] <= fp) break;
                        fp = frame[0];
                    }
                }
            }
            svcSetThreadActivity(h[i], ThreadActivity_Runnable);
        }
        if (now - t_flush > freq * 10) {
            LogSlots();
            Flush();
            t_flush = armGetSystemTick();
        }
    }
}

}  // namespace

// perf (GRAPHICSMODS.md, "CPU cores"): Horizon keeps a thread on the core it was made on unless its affinity mask
// lets it go elsewhere, and libnx makes every thread (pthread, std::thread, threadCreate -2) on the process's default
// core with that core alone in the mask. So the title's threads, the render thread and the audio shared core 0. Each
// named thread is placed here, from its own context: the title's threads prefer core 0, the render thread has core 1,
// audio and the vertical blank prefer core 2; all but the render thread may run on any application core (0 to 2), so
// the kernel moves them to an idle one.
extern "C" void port_place_thread(const char* name) {
    u64 process = 0;
    if (R_FAILED(svcGetInfo(&process, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) return;
    uint32_t cores = uint32_t(process) & 0x7;  // the application cores
    if (!cores) return;
    int ideal = 0;
    uint32_t mask = cores;
    if (!std::strcmp(name, "render")) {
        ideal = 1;
        mask = 1u << 1;
    } else if (!std::strcmp(name, "dsound") || !std::strcmp(name, "vertical_blank") || !std::strcmp(name, "vertical blank") || !std::strcmp(name, "audio_out") ||
               !std::strcmp(name, "shader_compiler")) {
        ideal = 2;
    }
    if (!(cores >> ideal & 1)) {  // a core the process may not use: its first one
        ideal = __builtin_ctz(cores);
        mask = cores;
    }
    mask &= cores;
    if (!mask) mask = 1u << ideal;
    Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, ideal, mask);
    static int logged = 0;
    if (logged++ < 24) LOGR("cores: %s on core %d (mask %X)%s", name, ideal, mask, R_FAILED(rc) ? " failed" : "");
}

// every named host thread (guest threads, the render thread) offers itself; read only while profiling
extern "C" void mvp_profile_thread(const char* name) {
    port_place_thread(name);
    std::lock_guard lock(g_lock);
    if (g_count >= kMaxThreads) return;
    g_handles[g_count] = threadGetCurHandle();
    std::snprintf(g_names[g_count], sizeof(g_names[0]), "%s", name);
    for (char* c = g_names[g_count]; *c; c++)
        if (*c == ' ' || *c == '=') *c = '_';
    g_count++;
}

namespace host {

void StartProfiler() {
    g_path = (app::ExeDir() / "logs" / "prof.bin").string();
    std::remove(g_path.c_str());
    g_t0 = armGetSystemTick();
    // 0x2A: above every game and host thread, so it samples on time
    if (R_FAILED(threadCreate(&g_thread, Loop, nullptr, nullptr, 0x4000, 0x2A, -2)) || R_FAILED(threadStart(&g_thread))) {
        LOGE("prof: the profiler thread could not start");
        return;
    }
    LOGR("prof: sampling busy threads at 1 kHz into logs/prof.bin (NRO base %p)", reinterpret_cast<void*>(&_start));
}

// conkerlnr: a hang that takes the log and the sound with it (PROBLEME.md 13). This thread waits for no lock of the
// runtime, allocates nothing (a hang inside malloc stops everyone who does) and uses no stdio: it writes through a file of its own. After 8 s without a frame: each host thread's share of a core, its
// pc and return addresses (offsets into the NRO = ELF addresses), then the guest registers and code addresses.
}  // namespace host

namespace app { extern std::atomic<uint64_t> g_frames; }

namespace {

Thread g_hang_thread;
FsFile g_hang_file;
std::atomic<s64> g_hang_at{0};  // several threads write: each takes its place first
char g_hang_text[16384];
size_t g_hang_n = 0;

void HangWrite() {
    if (g_hang_n) fsFileWrite(&g_hang_file, g_hang_at.fetch_add(s64(g_hang_n)), g_hang_text, g_hang_n, FsWriteOption_Flush);
    g_hang_n = 0;
}

__attribute__((format(printf, 1, 2))) void HangLine(const char* fmt, ...) {
    if (g_hang_n > sizeof(g_hang_text) - 1024) HangWrite();
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(g_hang_text + g_hang_n, 1024, fmt, ap);
    va_end(ap);
    if (n > 0) g_hang_n += size_t(n < 1023 ? n : 1023);
}

// pc, lr and up to 14 return addresses of a paused thread
int HangTrace(Handle h, uint32_t* out) {
    if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) return 0;
    int n = 0;
    ThreadContext ctx;
    if (R_SUCCEEDED(svcGetThreadContext3(&ctx, h))) {
        out[n++] = Offset(ctx.pc.x);
        out[n++] = Offset(ctx.lr);
        MemoryInfo mi;
        u32 pi;
        if (!(ctx.fp & 7) && R_SUCCEEDED(svcQueryMemory(&mi, &pi, ctx.fp)) && (mi.perm & Perm_R)) {
            uint64_t fp = ctx.fp, hi = mi.addr + mi.size;
            while (n < 16 && fp >= mi.addr && fp + 16 <= hi && !(fp & 7)) {
                const uint64_t* frame = reinterpret_cast<const uint64_t*>(fp);
                out[n++] = Offset(frame[1]);
                if (frame[0] <= fp) break;
                fp = frame[0];
            }
        }
    }
    svcSetThreadActivity(h, ThreadActivity_Runnable);
    return n;
}

void HangTraceLine(const char* name, Handle h) {
    uint32_t a[16];
    int n = HangTrace(h, a);
    HangLine("  %-16s", name);
    for (int i = 0; i < n; i++) HangLine(" %08X", a[i]);
    HangLine("\n");
}

void HangLoop(void* main_thread) {
    static Handle h[kMaxThreads + 1];
    static char names[kMaxThreads + 1][24];
    static uint64_t ticks[kMaxThreads + 1];
    static kernel::ThreadView guests[kMaxThreads];
    int guest_count = 0;
    uint64_t beat = 0;
    const uint64_t freq = armGetSystemTickFreq();
    uint64_t frames = 0, since = armGetSystemTick();
    int n = 0, dumps = 0;
    for (;;) {
        svcSleepThread(250000000ull);
        const uint64_t f = app::g_frames.load(), now = armGetSystemTick();
        if (now - beat > freq * 5) {
            beat = now;
            u64 used = 0;
            svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
            HangLine("[%u s] frame %llu, %u MB used\n", unsigned(now / freq), (unsigned long long)f, unsigned(used >> 20));
            HangWrite();
        }
        if (f != frames) {
            frames = f;
            since = now;
            dumps = 0;
            // the lists are taken while the game runs: in a hang their locks may never come free
            kernel::ViewThreads(guests, kMaxThreads, guest_count);
            std::unique_lock lock(g_lock, std::try_to_lock);
            if (!lock) continue;
            n = g_count;
            std::memcpy(h, g_handles, sizeof(Handle) * size_t(n));
            std::memcpy(names, g_names, sizeof(g_names));
            h[n] = Handle(reinterpret_cast<uintptr_t>(main_thread));
            std::strcpy(names[n++], "main");
            continue;
        }
        if (!f || dumps >= 3 || now - since < freq * uint64_t(8 + dumps * 6)) continue;
        dumps++;
        HangLine("== no frame for %u s, frame %llu, guest lock: thread %X, %d waiting\n", unsigned((now - since) / freq),
                 (unsigned long long)f, kernel::gil::OwnerIdUnlocked(), kernel::gil::Waiting());
        auto count = [&](int i) {
            u64 t = 0;
            return R_SUCCEEDED(svcGetInfo(&t, InfoType_ThreadTickCount, h[i], uint64_t(-1))) ? uint64_t(t) : 0;
        };
        for (int i = 0; i < n; i++) ticks[i] = count(i);
        svcSleepThread(1000000000ull);
        int busiest = 0;
        uint64_t most = 0;
        for (int i = 0; i < n; i++) {
            const uint64_t used = count(i) - ticks[i];
            s32 prio = -1, core = -1;
            u64 mask = 0;
            svcGetThreadPriority(&prio, h[i]);
            svcGetThreadCoreMask(&core, &mask, h[i]);
            HangLine("  %-16s %3u %% of a core, priority %X, core %d mask %llX\n", names[i], unsigned(used * 100 / freq), prio,
                     core, (unsigned long long)mask);
            if (used > most) most = used, busiest = i;
        }
        HangWrite();
        for (int i = 0; i < n; i++) HangTraceLine(names[i], h[i]);
        HangWrite();
        HangLine("-- busiest: %s\n", names[busiest]);
        for (int k = 0; k < 40; k++) {
            HangTraceLine("", h[busiest]);
            svcSleepThread(3000000ull);
        }
        HangWrite();
        for (int i = 0; i < guest_count; i++) {
            const kernel::ThreadView* t = &guests[i];
            const X86Context& c = *t->ctx;
            HangLine("guest %X icall %08X eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X\n ",
                     t->id, c.last_icall, c.eax, c.ecx, c.edx, c.ebx, c.esp, c.ebp, c.esi, c.edi);
            for (uint32_t a = c.esp & ~3u, k = 0; k < 400 && a >= t->stack_top - t->stack_size && a < t->stack_top; k++, a += 4) {
                const uint32_t v = kernel::R32(a);
                if (v >= X86CodeBase && v < X86CodeEnd) HangLine(" +%X:%08X", k * 4, v);
            }
            HangLine("\n");
        }
        HangWrite();
    }
}

}  // namespace

namespace host {

void StartHangRecorder() {
    FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
    std::string path = (app::ExeDir() / "logs" / "hang.txt").string();
    if (auto c = path.find(':'); c != std::string::npos) path = path.substr(c + 1);
    char name[FS_MAX_PATH] = {};
    std::snprintf(name, sizeof(name), "%s", path.c_str());
    Result rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    if (sd) {
        fsFsDeleteFile(sd, name);
        fsFsCreateFile(sd, name, 0, 0);
        rc = fsFsOpenFile(sd, name, FsOpenMode_Write | FsOpenMode_Append, &g_hang_file);
    }
    if (R_SUCCEEDED(rc)) {
        HangLine("recorder ready, NRO base %p, frame counter at %p\n", reinterpret_cast<void*>(&_start), static_cast<void*>(&app::g_frames));
        HangWrite();
        rc = threadCreate(&g_hang_thread, HangLoop, reinterpret_cast<void*>(uintptr_t(threadGetCurHandle())), nullptr, 0x10000, 0x2A, -2);
    }
    if (R_SUCCEEDED(rc)) {
        svcSetThreadCoreMask(g_hang_thread.handle, 1, 7);
        rc = threadStart(&g_hang_thread);
    }
    LOGR("hang recorder: %X, %s", rc, name);
}

}  // namespace host

// conkerlnr: deko3d's errors and libnx's (diagAbortWithResult, a broken mutex) end in svcBreak, which left no line in the
// log and no crash report: the picture stood and every thread was gone (PROBLEME.md 13). --wrap=svcBreak brings them
// here first; hang.txt gets the reason, the result and the callers (ELF addresses).
extern "C" Result __real_svcBreak(u32 reason, uintptr_t inval1, uintptr_t inval2);
extern "C" Result __wrap_svcBreak(u32 reason, uintptr_t inval1, uintptr_t inval2) {
    static std::atomic<bool> once{false};
    if (once.exchange(true)) svcSleepThread(INT64_MAX);
    static char text[1024];
    const uint32_t result = inval1 && inval2 == 4 ? *reinterpret_cast<const uint32_t*>(inval1) : 0;
    int n = std::snprintf(text, sizeof(text), "== svcBreak: reason %X, result %X (module %u, code %u), thread %s, frame %llu:", reason,
                          result, R_MODULE(result), R_DESCRIPTION(result), kernel::Current() ? "guest" : "host",
                          (unsigned long long)app::g_frames.load());
    auto* frame = static_cast<const uint64_t*>(__builtin_frame_address(0));
    for (int i = 0; i < 24 && frame && n < int(sizeof(text)) - 16; i++) {
        n += std::snprintf(text + n, sizeof(text) - size_t(n), " %08X", Offset(frame[1]));
        auto* next = reinterpret_cast<const uint64_t*>(frame[0]);
        if (next <= frame || (reinterpret_cast<uintptr_t>(next) & 7)) break;
        frame = next;
    }
    text[n++] = '\n';
    if (g_hang_at) fsFileWrite(&g_hang_file, g_hang_at.fetch_add(n), text, size_t(n), FsWriteOption_Flush);
    LOGE("%.*s", n - 1, text);
    logx::Flush();
    return __real_svcBreak(reason, inval1, inval2);
}

// conkerlnr (PROBLEME.md 13): with frames of 100 ms and more the driver refuses the next kickoff with "timeout" while the
// GPU is still at work on the ones before (seen: up to 550 ms). deko3d takes that for a dead channel and ends the process,
// so the kickoff is tried again here. A real GPU error has its reason in the notifier (8 idle timeout, 13 graphics
// exception, 31 MMU fault) and the registers of the fault in the error info.
namespace host {
void HangNote(const char* fmt, ...) {
    static char text[1024];
    static std::mutex m;
    std::lock_guard lock(m);
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(text, sizeof(text) - 1, fmt, ap);
    va_end(ap);
    n = n < 0 ? 0 : n > int(sizeof(text)) - 2 ? int(sizeof(text)) - 2 : n;
    text[n++] = '\n';
    if (g_hang_at) fsFileWrite(&g_hang_file, g_hang_at.fetch_add(n), text, size_t(n), FsWriteOption_Flush);
}
}  // namespace host

extern "C" Result __real_nvGpuChannelKickoff(NvGpuChannel* c);
extern "C" Result __real_nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold);

namespace {
constexpr Result kKickoffTimeout = MAKERESULT(Module_LibnxNvidia, LibnxNvidiaError_Timeout);

// libnx tries again on "busy" only and keeps the commands of a refused kickoff: the same again until the GPU takes them
Result KickoffUntilTaken(NvGpuChannel* c, const char* from) {
    static uint32_t times = 0;
    const uint64_t t0 = armGetSystemTick();
    Result rc = kKickoffTimeout;
    for (int tries = 0; rc == kKickoffTimeout && tries < 2000; tries++) {
        svcSleepThread(5'000'000);
        rc = __real_nvGpuChannelKickoff(c);
    }
    static bool append_seen = false;
    const bool first_append = from[0] == 'a' && !append_seen;
    if (first_append) append_seen = true;
    if (++times <= 5 || times % 20 == 0 || first_append || R_FAILED(rc))
        host::HangNote("GPU behind: %s #%u refused at frame %u, %X after %llu ms", from, times, unsigned(app::g_frames.load()), rc,
                       (unsigned long long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
    return rc;
}

void NoteGpuError(NvGpuChannel* c, const char* from, Result rc) {
    NvNotification note{};
    NvError error{};
    const Result rn = nvGpuChannelGetErrorNotification(c, &note), re = nvGpuChannelGetErrorInfo(c, &error);
    host::HangNote("== GPU: %s %X; notifier (%X) %u info16 %u status %X; error (%X) type %u", from, rc, rn, note.info32,
                   note.info16, note.status, re, error.type);
    for (int i = 0; i < 31; i += 8)
        host::HangNote("   info %2d: %08X %08X %08X %08X %08X %08X %08X %08X", i, error.info[i], error.info[i + 1],
                       error.info[i + 2], error.info[i + 3], error.info[i + 4], error.info[i + 5], error.info[i + 6],
                       i + 7 < 31 ? error.info[i + 7] : 0);
}
}  // namespace

extern "C" Result __wrap_nvGpuChannelKickoff(NvGpuChannel* c) {
    Result rc = __real_nvGpuChannelKickoff(c);
    if (rc == kKickoffTimeout) rc = KickoffUntilTaken(c, "kickoff");
    if (R_FAILED(rc)) NoteGpuError(c, "kickoff", rc);
    return rc;
}

// a full list of entries is kicked off inside libnx, past the wrapper above; the entry is not in the list when that fails
extern "C" Result __wrap_nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold) {
    Result rc = __real_nvGpuChannelAppendEntry(c, start, num_cmds, flags, flush_threshold);
    if (rc == kKickoffTimeout) {
        rc = KickoffUntilTaken(c, "append");
        if (R_SUCCEEDED(rc)) rc = __real_nvGpuChannelAppendEntry(c, start, num_cmds, flags, flush_threshold);
    }
    if (R_FAILED(rc)) NoteGpuError(c, "append", rc);
    return rc;
}
