#include "arm_recomp.h"

#include <algorithm>
#include <functional>
#include <string>
#include <map>
#include <chrono>
#include <array>
#include <cstdlib>
#include <vector>
#include <fmt/format.h>

#include "common/assert.h"
#include "common/logging/log.h"
#include "core/arm/dyncom/arm_dyncom.h"
#include "core/arm/skyeye_common/armstate.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/client_session.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/memory.h"
#include "video_core/gpu.h"
#include "fastmem.h"
#include "common/file_util.h"
#include "fiber.h"
#include "hooks.h"
#include "profiler.h"

#include "common/dynamic_library.h"

// The C runtime contract; included last because it defines short macros (R, C_EQ, ...).
extern "C" {
#include "recomp.h"
void rc_slow_write(RCtx* ctx, u32 a, u32 v, u32 size);
u32 rc_slow_read(RCtx* ctx, u32 a, u32 size);
}

namespace Port {

namespace {

// ── trace_perf: where the emulation thread's time goes. Execute's time is the game's code plus
// its system calls (each timed on its own: SendSyncRequest by the service asked, so a GPU
// command list shows as gsp::Gpu); the rest of the wall time is Azahar's own (timed events:
// the DSP, the screens' vblank and presenting; the frame limiter's wait).
using PerfClock = std::chrono::steady_clock;
struct PerfWindow {
    PerfClock::time_point start{};
    s64 exec_ns = 0;
    std::array<s64, 128> svc_ns{};
    std::array<u32, 128> svc_n{};
    std::map<std::string, std::pair<s64, u32>> ipc;  // service -> time, requests
    u64 frames_at_start = 0;
    // the GPU's commands, by GSP command id (0 DMA, 1 command list, 2 memory fill, 3 display
    // transfer, 4 texture copy, 5 cache flush), timed in GPU::Execute
    std::array<s64, 8> gsp_ns{};
    std::array<u32, 8> gsp_n{};
    // how much the game does between a command list done and its next wait for the GPU (the
    // GSP's interrupt event): what a GPU on its own thread could do alongside the game
    s64 slack_ns = 0;
    u32 slack_n = 0;
    s64 slack_max = 0;
    s64 gsp_wait_ns = 0;  // the game's threads parked waiting for the GPU's interrupt event
    u32 gsp_waits = 0;
    // while a command list runs: whether another of the game's threads is ready to run (what a
    // GPU on its own thread would let run meanwhile), by thread (id -> lists, priority)
    u32 lists_with_ready = 0;
    std::map<u32, std::pair<u32, u32>> ready_during_lists;
    std::map<u32, u32> list_submitters;  // thread id -> lists it sent
    // where in the game the main thread sends command lists and waits for the GPU (guest stacks)
    std::map<std::string, u32> list_stacks, wait_stacks;
};
PerfWindow perf;
PerfClock::time_point g_list_done{};  // when the last command list was done (none: epoch)

void OnGpuCommand(u32 id, s64 ns) {
    const std::size_t slot = std::min<std::size_t>(id, perf.gsp_ns.size() - 1);
    perf.gsp_ns[slot] += ns;
    ++perf.gsp_n[slot];
    if (id == 1) {
        g_list_done = PerfClock::now();
        auto& kernel = Core::System::GetInstance().Kernel();
        const auto current = kernel.GetCurrentThreadManager().GetCurrentThread();
        const auto process = kernel.GetCurrentProcess();
        if (current) {
            ++perf.list_submitters[current->thread_id];
            if (current->thread_id == 1) {
                ++perf.list_stacks[Profiler::GuestStack(8)];
            }
        }
        bool any = false;
        for (const auto& thread : kernel.GetCurrentThreadManager().GetThreadList()) {
            if (thread && thread.get() != current && thread->status == Kernel::ThreadStatus::Ready &&
                thread->owner_process.lock() == process) {
                any = true;
                auto& v = perf.ready_during_lists[thread->thread_id];
                ++v.first;
                v.second = thread->current_priority;
            }
        }
        perf.lists_with_ready += any;
    }
}

s64 Ns(PerfClock::duration d) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
}

void PerfReport(PerfClock::time_point now, float seconds) {
    const s64 wall = Ns(now - perf.start);
    const u64 frames = Hooks::FrameCount() - perf.frames_at_start;
    s64 svc_total = 0;
    for (const s64 v : perf.svc_ns) {
        svc_total += v;
    }
    const auto pct = [wall](s64 v) { return wall > 0 ? 100.0 * static_cast<double>(v) / static_cast<double>(wall) : 0.0; };
    const double secs = static_cast<double>(wall) / 1e9;
    LOG_INFO(Core_ARM11,
             "perf: {:.1f} s, {} game frames ({:.1f} fps, {:.2f} ms each): game code {:.1f}%, system calls {:.1f}%, "
             "Azahar's own (events, presenting, waiting) {:.1f}%",
             secs, frames, secs > 0 ? static_cast<double>(frames) / secs : 0.0,
             frames ? static_cast<double>(wall) / 1e6 / static_cast<double>(frames) : 0.0, pct(perf.exec_ns - svc_total),
             pct(svc_total), pct(wall - perf.exec_ns));
    std::vector<std::pair<s64, std::string>> top;
    for (std::size_t i = 0; i < perf.svc_ns.size(); ++i) {
        if (perf.svc_n[i] && i != 0x32) {
            top.emplace_back(perf.svc_ns[i], fmt::format("svc {:02X} x{}", i, perf.svc_n[i]));
        }
    }
    for (const auto& [name, v] : perf.ipc) {
        top.emplace_back(v.first, fmt::format("{} x{}", name.empty() ? "(unnamed)" : name, v.second));
    }
    std::sort(top.begin(), top.end(), std::greater<>());
    std::string line;
    for (std::size_t i = 0; i < top.size() && i < 8; ++i) {
        line += fmt::format("{}{} {:.1f}%", i ? ", " : "", top[i].second, pct(top[i].first));
    }
    LOG_INFO(Core_ARM11, "perf: the system calls' time: {}", line);
    static constexpr const char* gsp_names[] = {"DMA", "command lists", "memory fills", "display transfers",
                                                "texture copies", "cache flushes", "other", "other"};
    std::string gsp;
    for (std::size_t i = 0; i < perf.gsp_ns.size(); ++i) {
        if (perf.gsp_n[i]) {
            gsp += fmt::format("{}{} x{} {:.1f}% ({:.0f} us each)", gsp.empty() ? "" : ", ", gsp_names[i],
                               perf.gsp_n[i], pct(perf.gsp_ns[i]),
                               static_cast<double>(perf.gsp_ns[i]) / 1e3 / perf.gsp_n[i]);
        }
    }
    LOG_INFO(Core_ARM11,
             "perf: the GPU: {}; after a command list the game ran {:.0f} us on average (at most {:.0f}) before "
             "waiting for the GPU (x{}); its threads waited for the GPU's interrupt {:.1f}% (x{})",
             gsp.empty() ? "nothing" : gsp, perf.slack_n ? static_cast<double>(perf.slack_ns) / 1e3 / perf.slack_n : 0.0,
             static_cast<double>(perf.slack_max) / 1e3, perf.slack_n, pct(perf.gsp_wait_ns), perf.gsp_waits);
    std::string submitters, ready;
    for (const auto& [tid, n] : perf.list_submitters) {
        submitters += fmt::format("{}thread {} x{}", submitters.empty() ? "" : ", ", tid, n);
    }
    std::vector<std::pair<u32, std::pair<u32, u32>>> by_count(perf.ready_during_lists.begin(),
                                                             perf.ready_during_lists.end());
    std::sort(by_count.begin(), by_count.end(),
              [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    for (std::size_t i = 0; i < by_count.size() && i < 4; ++i) {
        ready += fmt::format("{}thread {} (priority {}) {:.0f}%", i ? ", " : "", by_count[i].first,
                             by_count[i].second.second,
                             perf.gsp_n[1] ? 100.0 * by_count[i].second.first / perf.gsp_n[1] : 0.0);
    }
    LOG_INFO(Core_ARM11,
             "perf: the GPU: command lists sent by {}; another of the game's threads ready to run during "
             "{:.0f}% of them ({})",
             submitters.empty() ? "nobody" : submitters,
             perf.gsp_n[1] ? 100.0 * perf.lists_with_ready / perf.gsp_n[1] : 0.0, ready.empty() ? "none" : ready);
    const auto top_stacks = [](const std::map<std::string, u32>& stacks) {
        std::vector<std::pair<u32, std::string>> v;
        for (const auto& [k, n] : stacks) {
            v.emplace_back(n, k);
        }
        std::sort(v.begin(), v.end(), std::greater<>());
        std::string out;
        for (std::size_t i = 0; i < v.size() && i < 3; ++i) {
            out += fmt::format("{}x{}: {}", i ? " | " : "", v[i].first, v[i].second.empty() ? "?" : v[i].second);
        }
        return out;
    };
    LOG_INFO(Core_ARM11, "perf: the main thread sends command lists from {}", top_stacks(perf.list_stacks));
    LOG_INFO(Core_ARM11, "perf: the main thread waits for the GPU at {}", top_stacks(perf.wait_stacks));
    if (Fastmem::Enabled()) {
        const auto fm = Fastmem::TakeStats();
        LOG_INFO(Core_ARM11,
                 "perf: fastmem: {} slow accesses ({} to the GPU's cached pages: {} reads after it drew, "
                 "{} writes; {} to other memory, {} unmapped), {} pages mapped, {} unmapped, {} "
                 "protection changes; most: {}",
                 fm.faults, fm.cached, fm.cached_reads, fm.cached_writes, fm.other_memory, fm.unmapped,
                 fm.maps, fm.unmaps, fm.protects, fm.hot);
        LOG_INFO(Core_ARM11,
                 "perf: fastmem: {} cached pages the CPU writes watched by comparison (at most {}): "
                 "{} changes found, {} bytes invalidated",
                 fm.tracked, fm.tracked_peak, fm.tracked_runs, fm.tracked_bytes);
    }
    (void)seconds;
    perf = PerfWindow{};
    perf.start = now;
    perf.frames_at_start = Hooks::FrameCount();
}

constexpr u32 SVC_EXIT_PROCESS = 0x03;
constexpr u32 SVC_EXIT_THREAD = 0x09;
constexpr u32 CPSR_T = 1u << 5;
// Bits that recomp.h keeps outside of the separate flag words (mode, masks, E, ...).
constexpr u32 CPSR_MISC_MASK = 0x07F0FFFFu & ~CPSR_T;

/// The recompiled program: its function table and the code it was made from.
RCodeInfo g_code{};
/// Recompiled functions by entry address; Thumb entries have bit 0 set.
std::unordered_map<u32, RFunc> g_functions;
// The code was compared with the library's once this boot (by the first core to run: the game
// starts on core 0 before anything can have changed its code; a core that starts later, as
// the threads the New 3DS's extra cores run, would see what Azahar's cheats wrote over it).
bool g_code_checked = false;
/// Keeps a loaded code library mapped.
std::unique_ptr<Common::DynamicLibrary> g_library;
/// rc_call_counts() of a diagnostic code library (-DRC_CALL_COUNTS), or null.
using RCallCounts = u32 (*)(u32* out, u32 max);
RCallCounts g_call_counts = nullptr;
/// rc_build_mode of a library built for fastmem (RC_FASTMEM: flat memory, fastmem.h).
constexpr u32 RC_BUILD_FASTMEM = 3;
/// The loaded library reaches guest memory at ctx->mem + address (fastmem), not via the page table.
bool g_fastmem = false;

/// The code library's functions as (host address, 3DS address), for the profiler and crash report.
std::vector<std::pair<std::uintptr_t, u32>> GuestFunctionTable() {
    std::vector<std::pair<std::uintptr_t, u32>> out;
    out.reserve(g_functions.size());
    for (const auto& [addr, fn] : g_functions) {
        out.emplace_back(reinterpret_cast<std::uintptr_t>(fn), addr & ~1u);
    }
    return out;
}

const std::unordered_map<u32, RFunc>& Functions() {
    return g_functions;
}

ARM_Recomp& Self(RCtx* ctx) {
    return *static_cast<ARM_Recomp*>(ctx->user);
}

u32 Crc32(const u8* p, std::size_t n) {
    static const auto table = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
            }
            t[i] = c;
        }
        return t;
    }();
    u32 crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) {
        crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

} // namespace

struct ARM_Recomp::GuestThread {
    std::unique_ptr<Fiber> fiber;
    bool finished = false;
};

ARM_Recomp::ARM_Recomp(Core::System& system_, Memory::MemorySystem& memory_, u32 core_id,
                       std::shared_ptr<Core::Timing::Timer> timer_)
    : ARM_Interface(core_id, std::move(timer_)), system(system_), memory(memory_),
      svc_context(system_), ctx(std::make_unique<RCtx>()) {
    *ctx = RCtx{};
    ctx->user = this;
    ctx->cpsr_misc = 0x10; // user mode
    SetPageTable(memory.GetCurrentPageTable());
}

ARM_Recomp::~ARM_Recomp() = default;

std::size_t ARM_Recomp::FunctionCount() {
    return g_code.count;
}

u64 ARM_Recomp::CodeTitleId() {
    return g_code.title_id;
}

bool ARM_Recomp::IsRecompiledCode(const std::vector<u8>& code) {
    return code.size() >= g_code.text_size && Crc32(code.data(), g_code.text_size) == g_code.text_crc32;
}

void ARM_Recomp::SetCode(const RCodeInfo& info) {
    g_code = info;
    g_code_checked = false;
    g_functions.clear();
    g_functions.reserve(info.count);
    for (u32 i = 0; i < info.count; ++i) {
        g_functions.emplace(info.table[i].addr | info.table[i].mode, info.table[i].fn);
    }
}

bool ARM_Recomp::HasCallCounts() {
    return g_call_counts != nullptr;
}

std::vector<std::pair<u32, u32>> ARM_Recomp::CallCounts() {
    std::vector<std::pair<u32, u32>> counts;
    if (!g_call_counts) {
        return counts;
    }
    std::vector<u32> pairs;
    u32 n = g_call_counts(nullptr, 0);
    do { // functions may run for the first time between the two calls: size again
        pairs.resize(2 * std::size_t{n} + 64);
        n = g_call_counts(pairs.data(), static_cast<u32>(pairs.size() / 2));
    } while (2 * std::size_t{n} > pairs.size());
    counts.reserve(n);
    for (u32 i = 0; i < n; ++i) {
        counts.emplace_back(pairs[2 * i], pairs[2 * i + 1]);
    }
    std::sort(counts.begin(), counts.end());
    return counts;
}

bool ARM_Recomp::LoadCode(const std::string& path, std::string& error) {
    auto library = std::make_unique<Common::DynamicLibrary>();
    if (!library->Load(path)) {
        error = fmt::format("can't load {}: {}", path, library->GetLoadError());
        return false;
    }
    const auto init = library->GetSymbol<RCodeInit>(RC_CODE_INIT_SYMBOL);
    if (!init) {
        error = fmt::format("{} is not a recompiled code library", path);
        return false;
    }
    // A library built by the native branch's tools for its own runtime (RC_NATIVE: flat memory, a
    // preemption flag instead of cycle charging) can't run on Azahar's page table. Those tools'
    // libraries export rc_build_mode (0 for RC_PAGED); main's export none and are RC_PAGED, or
    // export 3 (RC_FASTMEM: flat memory, fastmem.h).
    const auto* mode = library->GetSymbol<const u32*>("rc_build_mode");
    const bool fastmem = mode && *mode == RC_BUILD_FASTMEM;
    if (mode && *mode != 0 && !fastmem) {
        error = fmt::format("{} was built for the native runtime (rc_build_mode {}: {}); "
                            "build the library for Azahar without --native",
                            path, *mode, *mode == 2 ? "RC_NATIVE_DETERMINISTIC" : "RC_NATIVE");
        return false;
    }
    // preempt_flag is only read by RC_NATIVE builds, which are refused above.
    static const RHost host{RC_HOST_VERSION, sizeof(RCtx), rc_call, rc_svc, rc_trap,
                            rc_bad_return, rc_budget, rc_slow_read, rc_slow_write,
                            /*preempt_flag=*/nullptr};
    RCodeInfo info{};
    if (!init(&host, &info)) {
        // (a library built by another version of the port's tools: RC_HOST_VERSION, recomp.h)
#if defined(__ANDROID__)
        error = fmt::format("{} was built by another version of the port's tools: build it again with the "
                            "tools of the PC package of the same release as this APK",
                            path);
#else
        error = fmt::format("{} was built by another version of the port's tools: build it again with this "
                            "version's tools",
                            path);
#endif
        return false;
    }
    if (fastmem) {
        std::string why;
        if (!Fastmem::Enable(why)) {
            error = fmt::format("{} reaches memory directly (fastmem), but {}: build it again with "
                                "build_game.py --paged",
                                path, why);
            return false;
        }
    } else {
        Fastmem::Disable();
    }
    g_fastmem = fastmem;
    Profiler::InstallCrashReport(FileUtil::GetUserPath(FileUtil::UserPath::LogDir) + "mh4u_crash.txt",
                                 GuestFunctionTable);
    g_call_counts = library->GetSymbol<RCallCounts>("rc_call_counts");
    g_library = std::move(library);
    SetCode(info);
    for (const auto& line : Hooks::Install(info)) {
        LOG_INFO(Core_ARM11, "hooks: {}", line);
    }
    return true;
}

// ── execution ───────────────────────────────────────────────────────────────────────

void ARM_Recomp::Run() {
    Execute(GetTimer().GetDowncount());
}

void ARM_Recomp::Step() {
    Execute(1); // runs to the end of the current basic block
}

void ARM_Recomp::Execute(s64 budget) {
    if (break_flag || HasFailed() || !loaded) {
        return;
    }
    if (!host) {
        host = Fiber::FromCurrentThread(); // the emulation thread, created lazily
    }
    if (!g_code_checked) {
        g_code_checked = true;
        // The recompiled code is only valid for exactly the code it came from. Checked as the
        // game starts: cheats that rewrite code a moment later don't apply to recompiled code
        // (they would make every core fall back to the interpreter, which is far too slow).
        std::vector<u8> text(g_code.text_size);
        memory.ReadBlock(g_code.text_base, text.data(), text.size());
        const u32 crc = Crc32(text.data(), text.size());
        if (crc != g_code.text_crc32) {
            // Wrong version (e.g. the update isn't installed): keep going, slowly, with
            // everything in the interpreter.
            LOG_CRITICAL(Core_ARM11,
                         "the running program's code ({:08X}+{:X}, crc32 {:08X}) is not the code "
                         "that was recompiled (crc32 {:08X}): interpreting everything",
                         g_code.text_base, g_code.text_size, crc, g_code.text_crc32);
            g_functions.clear();
        }
    }
    auto& slot = threads[loaded];
    if (!slot) {
        // first time this thread runs
        slot = std::make_unique<GuestThread>();
#if defined(__ANDROID__)
        // The game's start-up call chain is too deep for the desktop port's 8 MiB fiber on
        // Android, where ART attributes the fiber-stack fault to the Java thread. Give guest
        // fibers more room; it is reserved lazily, so untouched pages cost nothing.
        constexpr std::size_t guest_stack = 32u << 20;
#else
        constexpr std::size_t guest_stack = 8u << 20;
#endif
        slot->fiber = Fiber::Create([this] { GuestMain(); }, guest_stack);
    }
    // Other cores may have written memory since this core last ran: a reservation taken
    // before then must not let a STREX succeed.
    ctx->excl_valid = 0;
    reschedule = false;
    slice_start = budget;
    ctx->budget = budget;
    running = slot.get();
    running_context = loaded;
    Profiler::Tick(Hooks::TraceProfileSeconds(), GuestFunctionTable);
    const float trace_perf = Hooks::TracePerfSeconds();
    const auto exec_start = trace_perf > 0.0f ? PerfClock::now() : PerfClock::time_point{};
    host->SwitchTo(*running->fiber);
    if (trace_perf > 0.0f) {
        const auto now = PerfClock::now();
        if (perf.start == PerfClock::time_point{}) {
            perf.start = exec_start;
            perf.frames_at_start = Hooks::FrameCount();
        }
        perf.exec_ns += Ns(now - exec_start);
        if (Ns(now - perf.start) >= static_cast<s64>(trace_perf * 1e9)) {
            PerfReport(now, trace_perf);
        }
    }
    if (running->finished) {
        // The thread exited; its fiber is parked for good and nothing on its stack needs
        // unwinding, so the stack can go.
        threads.erase(running_context);
    }
    running = nullptr;
    running_context = nullptr;
    SyncTicks();
}

void ARM_Recomp::GuestMain() {
    const u32 entry = ctx->r[15] | (thumb ? 1u : 0u);
    // Guest code runs with the host FPU rounding like FPSCR.RMode says (each fiber keeps
    // its own FPU control state across switches).
    rc_apply_rounding(ctx->fpscr);
    Call(entry);
    Fail(fmt::format("thread entry {:08X} returned to {:08X}", entry, ctx->r[15]));
}

void ARM_Recomp::YieldToHost() {
    running->fiber->SwitchTo(*host);
}

void ARM_Recomp::SyncTicks() {
    const s64 used = slice_start - ctx->budget;
    if (used > 0) {
        GetTimer().AddTicks(static_cast<u64>(used));
    }
    slice_start = ctx->budget;
}

void ARM_Recomp::Call(u32 target) {
    const auto& functions = Functions();
    const auto it = functions.find(target);
    if (it == functions.end()) {
        Interpret(target);
        return;
    }
    it->second(ctx.get());
}

// Code that wasn't recompiled (an entry point the analysis missed, or code created at run
// time) runs in Azahar's interpreter until it returns to where the recompiled code expects
// it to (LR, or the caller's return address for a tail call), with the stack pointer back
// where it was or above. Slow, but the game keeps going; the address is logged so it can be
// added to the next recompilation (--extra).
void ARM_Recomp::Interpret(u32 target) {
    if (missing_logged.insert(target).second) {
        LOG_WARNING(Core_ARM11, "interpreting {:08X}, which is not recompiled code (lr {:08X})",
                    target, ctx->r[14]);
    }
    if (!interp) {
        interp = std::make_unique<Core::ARM_DynCom>(system, memory, USER32MODE, GetID(), timer);
    }
    // A tail call says where the code should come back to (the caller's own return
    // address, which LR may no longer hold); a callee that also pops its caller's frame
    // comes back with the stack pointer above where it was.
    const u32 return_to = ctx->expect_next ? ctx->expect_next : ctx->r[14];
    ctx->expect_next = 0;
    const u32 return_sp = ctx->r[13];
    SyncTicks();
    ctx->r[15] = target & ~1u;
    thumb = (target & 1) != 0;
    ToInterpreter();
    while (true) {
        const bool exits = ExitsThread();
        interp->Step();
        if (exits) {
            interpreting = false;
            running->finished = true;
            YieldToHost();
            UNREACHABLE_MSG("exited guest thread resumed");
        }
        if (loaded != running_context) {
            // The kernel switched threads inside a system call (it saved our state from the
            // interpreter); `ctx` belongs to the other thread now.
            interpreting = false;
            YieldToHost();
            ToInterpreter();
            continue;
        }
        const u32 pc = interp->GetPC() | ((interp->GetCPSR() & CPSR_T) ? 1u : 0u);
        if (pc == return_to && interp->GetReg(13) >= return_sp) {
            break;
        }
        if (HasFailed()) {
            YieldToHost(); // the interpreter hit something it couldn't handle
        }
        if (reschedule || GetTimer().GetDowncount() <= 0) {
            // A system call blocked or the time slice is over: park the thread with its
            // state in ctx (where SaveContext looks), then pick it up again.
            FromInterpreter();
            YieldToHost();
            ToInterpreter();
        }
    }
    FromInterpreter();
    slice_start = ctx->budget = GetTimer().GetDowncount();
    rc_apply_rounding(ctx->fpscr);
}

bool ARM_Recomp::ExitsThread() const {
    const u32 pc = interp->GetPC();
    if (interp->GetCPSR() & CPSR_T) {
        const u16 hw = memory.Read16(pc);
        return hw == 0xDF00 + SVC_EXIT_THREAD || hw == 0xDF00 + SVC_EXIT_PROCESS;
    }
    const u32 w = memory.Read32(pc);
    return (w & 0x0FFFFFFF) == 0x0F000000 + SVC_EXIT_THREAD || (w & 0x0FFFFFFF) == 0x0F000000 + SVC_EXIT_PROCESS;
}

void ARM_Recomp::ToInterpreter() {
    rc_apply_rounding(0); // the interpreter's VFP is software and honours FPSCR itself
    ThreadContext tc;
    SaveContext(tc);
    interp->LoadContext(tc);
    interp->SetCP15Register(CP15_THREAD_UPRW, ctx->tpidrurw);
    interp->SetCP15Register(CP15_THREAD_URO, ctx->tpidruro);
    interpreting = true;
}

void ARM_Recomp::FromInterpreter() {
    interpreting = false;
    ThreadContext tc;
    interp->SaveContext(tc);
    const auto* keep = loaded;
    LoadContext(tc);
    loaded = keep;
    ctx->tpidrurw = interp->GetCP15Register(CP15_THREAD_UPRW);
}

void ARM_Recomp::Svc(u32 imm, u32 next_pc) {
    SyncTicks();
    ctx->r[15] = next_pc & ~1u;
    thumb = (next_pc & 1) != 0;
    rc_apply_rounding(0); // Azahar's own code runs with the default rounding
    PerfClock::time_point gpu_wait_start{};  // trace_perf: this thread waits for the GPU's interrupt
    if (Hooks::TracePerfSeconds() > 0.0f) {
        std::string service;
        if (imm == 0x32) { // SendSyncRequest: which service
            if (const auto process = system.Kernel().GetCurrentProcess()) {
                if (const auto session = process->handle_table.Get<Kernel::ClientSession>(ctx->r[0])) {
                    service = session->GetName();
                }
            }
        }
        VideoCore::GPU::on_command_traced = OnGpuCommand;
        bool gpu_wait = false;
        if (imm == 0x24 || imm == 0x25) { // WaitSynchronization1 / N: on the GPU's interrupt event?
            if (const auto process = system.Kernel().GetCurrentProcess()) {
                const auto is_gpu_event = [&](u32 handle) {
                    const auto object = process->handle_table.GetGeneric(handle);
                    return object && object->GetName() == "GSP_GPU::interrupt_event";
                };
                if (imm == 0x24) {
                    gpu_wait = is_gpu_event(ctx->r[0]);
                } else {
                    for (u32 i = 0; i < ctx->r[2] && i < 16 && !gpu_wait; ++i) {
                        gpu_wait = is_gpu_event(system.Memory().Read32(ctx->r[1] + 4 * i));
                    }
                }
            }
        }
        const auto t0 = PerfClock::now();
        if (gpu_wait) {
            ++perf.gsp_waits;
            const auto* waiter = system.Kernel().GetCurrentThreadManager().GetCurrentThread();
            if (waiter && waiter->thread_id == 1) {
                ++perf.wait_stacks[fmt::format("{} (lr {:08X})", Profiler::GuestStack(8), ctx->r[14])];
            }
            if (g_list_done != PerfClock::time_point{}) {
                const s64 slack = Ns(t0 - g_list_done);
                perf.slack_ns += slack;
                perf.slack_max = std::max(perf.slack_max, slack);
                ++perf.slack_n;
                g_list_done = {};
            }
            gpu_wait_start = t0;
        }
        svc_context.CallSVC(imm);
        const s64 spent = Ns(PerfClock::now() - t0);
        const std::size_t slot = imm & 0x7f;
        perf.svc_ns[slot] += spent;
        ++perf.svc_n[slot];
        if (imm == 0x32) {
            auto& v = perf.ipc[service];
            v.first += spent;
            ++v.second;
        }
    } else {
        svc_context.CallSVC(imm);
    }
    if (imm == SVC_EXIT_THREAD || imm == SVC_EXIT_PROCESS) {
        running->finished = true;
        YieldToHost();
        UNREACHABLE_MSG("exited guest thread resumed");
    }
    if (reschedule || loaded != running_context) {
        // The kernel wants another thread (or another core) to run, or already switched
        // threads during the call: park this one until its context is loaded again.
        YieldToHost();
    }
    if (gpu_wait_start != PerfClock::time_point{}) {
        perf.gsp_wait_ns += Ns(PerfClock::now() - gpu_wait_start);
    }
    slice_start = ctx->budget = GetTimer().GetDowncount();
    rc_apply_rounding(ctx->fpscr);
}

void ARM_Recomp::Budget() {
    SyncTicks();
    YieldToHost();
}

void ARM_Recomp::Fail(std::string message) {
    LOG_CRITICAL(Core_ARM11, "recompiled code: {}", message);
    failure = std::move(message);
    SetBreakFlag();
    running->finished = true;
    YieldToHost();
    std::abort(); // never resumed
}

void ARM_Recomp::PrepareReschedule() {
    reschedule = true;
}

// ── memory ──────────────────────────────────────────────────────────────────────────

void ARM_Recomp::SetPageTable(const std::shared_ptr<Memory::PageTable>& page_table_) {
    page_table = page_table_;
    ctx->pages = page_table ? page_table->GetPointerArray().data() : nullptr;
    if (g_fastmem) {
        // the hooks keep using the page table (RC_PAGED in hooks.cpp); the code, the flat block
        ctx->mem = page_table ? Fastmem::Bind(page_table, memory) : nullptr;
        if (page_table && !ctx->mem) {
            LOG_CRITICAL(Core_ARM11, "fastmem: the game's memory can't be mapped; the code library "
                                     "needs building again with build_game.py --paged");
        }
    }
}

std::shared_ptr<Memory::PageTable> ARM_Recomp::GetPageTable() const {
    return page_table;
}

u32 ARM_Recomp::SlowRead(u32 addr, u32 size) {
    const bool crosses = (addr & Memory::CITRA_PAGE_MASK) > Memory::CITRA_PAGE_SIZE - size;
    if (size == 1) {
        return memory.Read8(addr);
    }
    if (crosses) {
        u32 v = 0;
        for (u32 i = 0; i < size; ++i) {
            v |= static_cast<u32>(memory.Read8(addr + i)) << (8 * i);
        }
        return v;
    }
    return size == 2 ? memory.Read16(addr) : memory.Read32(addr);
}

void ARM_Recomp::SlowWrite(u32 addr, u32 value, u32 size) {
    const bool crosses = (addr & Memory::CITRA_PAGE_MASK) > Memory::CITRA_PAGE_SIZE - size;
    if (size == 1) {
        memory.Write8(addr, static_cast<u8>(value));
    } else if (crosses) {
        for (u32 i = 0; i < size; ++i) {
            memory.Write8(addr + i, static_cast<u8>(value >> (8 * i)));
        }
    } else if (size == 2) {
        memory.Write16(addr, static_cast<u16>(value));
    } else {
        memory.Write32(addr, value);
    }
}

void ARM_Recomp::InvalidateCacheRange(u32 start_address, std::size_t length) {
    // Code is compiled ahead of time; nothing to invalidate. Code written at run time
    // (CROs, self-modifying code) would show up as jumps to non-recompiled addresses.
    LOG_TRACE(Core_ARM11, "ignoring code invalidation {:08X}+{:X}", start_address, length);
}

void ARM_Recomp::ClearExclusiveState() {
    ctx->excl_valid = 0;
}

// ── registers ───────────────────────────────────────────────────────────────────────

void ARM_Recomp::SetPC(u32 addr) {
    ctx->r[15] = addr;
}

u32 ARM_Recomp::GetPC() const {
    if (interpreting) {
        return interp->GetPC();
    }
    return ctx->r[15]; // exact at system calls, which is when the kernel asks
}

u32 ARM_Recomp::GetReg(int index) const {
    if (interpreting) {
        return interp->GetReg(index);
    }
    return ctx->r[index];
}

void ARM_Recomp::SetReg(int index, u32 value) {
    if (interpreting) {
        interp->SetReg(index, value);
        return;
    }
    ctx->r[index] = value;
}

u32 ARM_Recomp::GetVFPReg(int index) const {
    if (interpreting) {
        return interp->GetVFPReg(index);
    }
    return index < 32 ? ctx->f.sw[index] : 0;
}

void ARM_Recomp::SetVFPReg(int index, u32 value) {
    if (interpreting) {
        interp->SetVFPReg(index, value);
        return;
    }
    if (index < 32) {
        ctx->f.sw[index] = value;
    }
}

u32 ARM_Recomp::GetVFPSystemReg(VFPSystemRegister reg) const {
    switch (reg) {
    case VFP_FPSCR:
        return ctx->fpscr;
    case VFP_FPEXC:
        return fpexc;
    default:
        return 0;
    }
}

void ARM_Recomp::SetVFPSystemReg(VFPSystemRegister reg, u32 value) {
    switch (reg) {
    case VFP_FPSCR:
        ctx->fpscr = value;
        break;
    case VFP_FPEXC:
        fpexc = value;
        break;
    default:
        break;
    }
}

u32 ARM_Recomp::GetCPSR() const {
    if (interpreting) {
        return interp->GetCPSR();
    }
    return rc_get_cpsr(ctx.get()) | (thumb ? CPSR_T : 0);
}

void ARM_Recomp::SetCPSR(u32 cpsr) {
    rc_set_cpsr(ctx.get(), cpsr, 8 | 4);
    ctx->cpsr_misc = cpsr & CPSR_MISC_MASK;
    thumb = (cpsr & CPSR_T) != 0;
}

u32 ARM_Recomp::GetCP15Register(CP15Register reg) const {
    switch (reg) {
    case CP15_THREAD_UPRW:
        return ctx->tpidrurw;
    case CP15_THREAD_URO:
        return ctx->tpidruro;
    default:
        return 0;
    }
}

void ARM_Recomp::SetCP15Register(CP15Register reg, u32 value) {
    switch (reg) {
    case CP15_THREAD_UPRW:
        ctx->tpidrurw = value;
        break;
    case CP15_THREAD_URO:
        ctx->tpidruro = value;
        break;
    default:
        break;
    }
}

void ARM_Recomp::SaveContext(ThreadContext& tc) {
    if (interpreting) {
        interp->SaveContext(tc);
        return;
    }
    for (int i = 0; i < 16; ++i) {
        tc.cpu_registers[i] = ctx->r[i];
    }
    tc.cpsr = GetCPSR();
    for (int i = 0; i < 64; ++i) {
        tc.fpu_registers[i] = i < 32 ? ctx->f.sw[i] : 0;
    }
    tc.fpscr = ctx->fpscr;
    tc.fpexc = fpexc;
}

void ARM_Recomp::LoadContext(const ThreadContext& tc) {
    for (int i = 0; i < 16; ++i) {
        ctx->r[i] = tc.cpu_registers[i];
    }
    SetCPSR(tc.cpsr);
    for (int i = 0; i < 32; ++i) {
        ctx->f.sw[i] = tc.fpu_registers[i];
    }
    ctx->fpscr = tc.fpscr;
    fpexc = tc.fpexc;
    loaded = &tc;
}

} // namespace Port

// ── runtime callbacks for the generated code ────────────────────────────────────────

extern "C" {

void rc_call(RCtx* ctx, u32 target) {
    Port::Self(ctx).Call(target);
}

void rc_svc(RCtx* ctx, u32 imm, u32 next_pc) {
    Port::Self(ctx).Svc(imm, next_pc);
}

void rc_trap(RCtx* ctx, u32 pc, u32 kind) {
    static const char* const kinds[] = {"?", "undefined instruction", "unsupported instruction",
                                        "breakpoint", "bad jump"};
    Port::Self(ctx).Fail(fmt::format("{} at {:08X}", kinds[kind < 5 ? kind : 0], pc));
}

void rc_bad_return(RCtx* ctx, u32 got, u32 expected) {
    Port::Self(ctx).Fail(fmt::format("returned to {:08X}, expected {:08X}", got, expected));
}

void rc_budget(RCtx* ctx) {
    Port::Self(ctx).Budget();
}

u32 rc_slow_read(RCtx* ctx, u32 a, u32 size) {
    return Port::Self(ctx).SlowRead(a, size);
}

void rc_slow_write(RCtx* ctx, u32 a, u32 v, u32 size) {
    Port::Self(ctx).SlowWrite(a, v, size);
}

} // extern "C"
