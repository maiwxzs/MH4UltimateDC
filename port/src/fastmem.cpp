// Fastmem (fastmem.h): the game's address space as a flat block of host memory.
#include "fastmem.h"

#include <atomic>

#include "common/logging/log.h"
#include "core/memory.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xmmintrin.h>

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#endif

namespace Port::Fastmem {

namespace {

std::atomic<u64> s_faults{0}, s_cached{0}, s_other{0}, s_unmapped{0}, s_maps{0}, s_unmaps{0};

} // namespace

#ifdef _WIN32

namespace {

// ── Windows 10 1803's placeholder API, looked up at run time ──────────────────────────────
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

VirtualAlloc2Fn pVirtualAlloc2 = nullptr;
MapViewOfFile3Fn pMapViewOfFile3 = nullptr;
UnmapViewOfFile2Fn pUnmapViewOfFile2 = nullptr;

bool LoadApi() {
    static const bool loaded = [] {
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        if (!kb) {
            kb = LoadLibraryW(L"kernelbase.dll");
        }
        if (!kb) {
            return false;
        }
        pVirtualAlloc2 = reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kb, "VirtualAlloc2"));
        pMapViewOfFile3 = reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kb, "MapViewOfFile3"));
        pUnmapViewOfFile2 = reinterpret_cast<UnmapViewOfFile2Fn>(GetProcAddress(kb, "UnmapViewOfFile2"));
        return pVirtualAlloc2 && pMapViewOfFile3 && pUnmapViewOfFile2;
    }();
    return loaded;
}

constexpr std::size_t PAGE = 4096;
constexpr u32 GUEST_PAGES = 1u << 20;              // 4 GiB of 4 KiB pages
constexpr u32 ARENA_PAGES = GUEST_PAGES + 16;      // and 64 KiB past the end, for an access
                                                   // that runs over 0xFFFFFFFF
constexpr u32 NO_PAGE = 0xFFFFFFFFu;
constexpr u32 SCRATCH_PAGES = 4;                   // pages one instruction can fault on at once
constexpr u32 MIRROR_PAGES = 4;                    // copies of pages backed outside the RAM
constexpr std::size_t SECTION_SIZE = Memory::RAM_BLOCK_SIZE + (SCRATCH_PAGES + MIRROR_PAGES) * PAGE;
constexpr u32 MIRROR_OFFSET = 0xFFFFFF00u;         // g_offset of a mirror: this + its slot

constexpr std::size_t WINDOW = 128;                // bytes an instruction can reach from where it
                                                   // faulted (the widest copy is 32 words)

// A guest page is either out of the block (NONE: an access faults and the handler stands a
// scratch page in for it, TEMPORARY), or a view of its RAM page (VIEW) with one of three
// protections:
//   RW: an ordinary page;
//   RO: a page the GPU's cache watches (Azahar's RasterizerCachedMemory) whose memory is up to
//       date: the game reads it directly; a write faults, so the cache hears of it first: the
//       page becomes the CPU's (RW, g_cpu_owned) with a copy of what it held (Tracked), and
//       before the GPU next works only the bytes that changed are invalidated in the cache
//       (OnGpuWork); without room for a copy, the whole page is invalidated and the page is
//       the CPU's until the cache next loads memory there (OnGpuRead);
//   NA: such a page the GPU has drawn on since it was last flushed (OnGpuWrite): any access
//       faults, and flushes it first.
// Moving between them is one VirtualProtect; the view stays.
enum : u8 { NONE = 0, VIEW = 1, TEMPORARY = 2 };
enum : u8 { RW = 0, RO = 1, NA = 2 };

bool g_enabled = false;
HANDLE g_section = nullptr;
u8* g_view = nullptr;   // the section where Azahar reaches the RAM
u8* g_arena = nullptr;  // the flat block
std::vector<u8> g_state;      // per arena page
std::vector<u8> g_prot;       // per guest page: its protection while VIEW
std::vector<u32> g_offset;    // per guest page: its section page while VIEW
std::vector<u8> g_dirty;      // per section page: the GPU drew there since it was last flushed
std::vector<u8> g_cpu_owned;  // per guest page: a cached page invalidated for the CPU's writes
                              // until the cache loads it again
std::array<u32, MIRROR_PAGES> g_mirror_page{};    // guest page a mirror shows, NO_PAGE: free
std::array<const u8*, MIRROR_PAGES> g_mirror_src{};
std::map<u32, u32> g_holes;   // the arena's placeholders: first page -> end page
std::shared_ptr<Memory::PageTable> g_table;
Memory::MemorySystem* g_memory = nullptr;
std::recursive_mutex g_mutex;
PVOID g_handler = nullptr;

std::atomic<u64> s_cached_reads{0}, s_cached_writes{0}, s_protects{0};
std::atomic<u64> s_tracked_runs{0}, s_tracked_bytes{0}, s_tracked_peak{0};
std::map<u32, std::array<u32, 2>> g_hot;  // trace: faults per guest page this window (reads, writes)

DWORD WinProtect(u8 prot) {
    return prot == RW ? PAGE_READWRITE : prot == RO ? PAGE_READONLY : PAGE_NOACCESS;
}

// ── the arena's pages ──────────────────────────────────────────────────────────────────

/// The section page `pointer` is the start of, or NO_PAGE when it isn't one of the RAM's.
u32 SectionPage(const u8* pointer) {
    if (!g_view || pointer < g_view || pointer >= g_view + Memory::RAM_BLOCK_SIZE) {
        return NO_PAGE;
    }
    const std::size_t offset = static_cast<std::size_t>(pointer - g_view);
    return offset % PAGE == 0 ? static_cast<u32>(offset / PAGE) : NO_PAGE;
}

/// Makes arena page `page` a placeholder of its own (splitting the one it is in), so a view can
/// replace it exactly.
bool IsolateHole(u32 page) {
    auto it = g_holes.upper_bound(page);
    if (it == g_holes.begin()) {
        return false;
    }
    --it;
    const u32 lo = it->first, hi = it->second;
    if (page < lo || page >= hi) {
        return false;
    }
    if (lo < page) {
        if (!VirtualFree(g_arena + std::size_t{lo} * PAGE, std::size_t{page - lo} * PAGE,
                         MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            return false;
        }
        it->second = page;
        it = g_holes.emplace(page, hi).first;
    }
    if (page + 1 < hi) {
        if (!VirtualFree(g_arena + std::size_t{page} * PAGE, PAGE, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            return false;
        }
        it->second = page + 1;
        g_holes.emplace(page + 1, hi);
    }
    g_holes.erase(page);
    return true;
}

bool MapView(u32 page, u64 section_offset, u8 prot = RW) {
    if (!IsolateHole(page)) {
        LOG_CRITICAL(Core_ARM11, "fastmem: no placeholder at page {:05X}", page);
        return false;
    }
    void* at = g_arena + std::size_t{page} * PAGE;
    void* view = pMapViewOfFile3(g_section, GetCurrentProcess(), at, section_offset, PAGE, MEM_REPLACE_PLACEHOLDER,
                                 prot == RW ? PAGE_READWRITE : PAGE_READONLY, nullptr, 0);
    if (view != at) {
        LOG_CRITICAL(Core_ARM11, "fastmem: can't map page {:05X} (error {})", page, GetLastError());
        g_holes.emplace(page, page + 1);
        return false;
    }
    if (prot == NA) {
        DWORD old;
        VirtualProtect(at, PAGE, PAGE_NOACCESS, &old);
    }
    s_maps.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void UnmapView(u32 page) {
    if (page < GUEST_PAGES && g_state[page] == VIEW && g_offset[page] >= MIRROR_OFFSET) {
        g_mirror_page[g_offset[page] - MIRROR_OFFSET] = NO_PAGE;
    }
    if (!pUnmapViewOfFile2(GetCurrentProcess(), g_arena + std::size_t{page} * PAGE, MEM_PRESERVE_PLACEHOLDER)) {
        LOG_CRITICAL(Core_ARM11, "fastmem: can't unmap page {:05X} (error {})", page, GetLastError());
        return;
    }
    g_holes.emplace(page, page + 1);
    g_state[page] = NONE;
    s_unmaps.fetch_add(1, std::memory_order_relaxed);
}

bool Protect(u32 page, u8 prot) {
    DWORD old;
    if (!VirtualProtect(g_arena + std::size_t{page} * PAGE, PAGE, WinProtect(prot), &old)) {
        LOG_CRITICAL(Core_ARM11, "fastmem: can't protect page {:05X} (error {})", page, GetLastError());
        return false;
    }
    g_prot[page] = prot;
    s_protects.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool IsCached(Memory::PageType type) {
    return type == Memory::PageType::RasterizerCachedMemory;
}

/// What guest page `page` should be in the block: its section page (NO_PAGE: out) and protection.
std::pair<u32, u8> Desired(u32 page, const u8* pointer) {
    if (pointer) {
        g_cpu_owned[page] = 0;
        return {SectionPage(pointer), RW};
    }
    if (g_memory && g_table && IsCached(g_table->attributes[page])) {
        const u32 section_page = SectionPage(g_memory->GetCachedPagePointer(page << 12).GetPtr());
        if (section_page != NO_PAGE) {
            if (g_dirty[section_page]) {
                g_cpu_owned[page] = 0;
                return {section_page, NA};
            }
            return {section_page, g_cpu_owned[page] ? RW : RO};
        }
    }
    g_cpu_owned[page] = 0;
    return {NO_PAGE, RW};
}

/// Puts guest page `page` in the block as the page table has it (Desired). A page the fault
/// handler is using is left to it (it applies this when done).
void Apply(u32 page, const u8* pointer) {
    if (page >= GUEST_PAGES || g_state[page] == TEMPORARY) {
        return;
    }
    const auto [want, prot] = Desired(page, pointer);
    if (g_state[page] == VIEW) {
        if (g_offset[page] == want) {
            if (g_prot[page] != prot) {
                Protect(page, prot);
            }
            return;
        }
        UnmapView(page);
    }
    if (want != NO_PAGE && MapView(page, u64{want} * PAGE, prot)) {
        g_state[page] = VIEW;
        g_prot[page] = prot;
        g_offset[page] = want;
    }
}

/// Calls `fn(section_page, aliases)` for each page of physical memory [start, start+size) in the
/// RAM, with the guest pages Azahar's cache maps it at (as PhysicalToVirtualAddressForRasterizer).
template <class Fn>
void ForPhysicalPages(PAddr start, u32 size, Fn&& fn) {
    const u64 end = u64{start} + size;
    for (u64 paddr = start & ~u64{PAGE - 1}; paddr < end; paddr += PAGE) {
        u32 section_page;
        std::array<u64, 2> vaddrs{~u64{0}, ~u64{0}};
        if (paddr >= Memory::FCRAM_PADDR && paddr < u64{Memory::FCRAM_PADDR} + Memory::FCRAM_N3DS_SIZE) {
            const u64 offset = paddr - Memory::FCRAM_PADDR;
            section_page = static_cast<u32>(offset / PAGE);
            if (offset < Memory::FCRAM_SIZE) {
                vaddrs[0] = Memory::LINEAR_HEAP_VADDR + offset;
            }
            vaddrs[1] = Memory::NEW_LINEAR_HEAP_VADDR + offset;
        } else if (paddr >= Memory::VRAM_PADDR && paddr < u64{Memory::VRAM_PADDR} + Memory::VRAM_SIZE) {
            const u64 offset = paddr - Memory::VRAM_PADDR;
            section_page = static_cast<u32>((Memory::FCRAM_N3DS_SIZE + offset) / PAGE);
            vaddrs[0] = Memory::VRAM_VADDR + offset;
        } else {
            continue;
        }
        std::array<u32, 2> pages{NO_PAGE, NO_PAGE};
        for (std::size_t i = 0; i < 2; ++i) {
            const u64 page = vaddrs[i] / PAGE;
            if (page < GUEST_PAGES && g_state[page] == VIEW && g_offset[page] == section_page) {
                pages[i] = static_cast<u32>(page);
            }
        }
        fn(section_page, pages);
    }
}

// ── cached pages the CPU writes, watched by comparison ──────────────────────────────────
// The game writes a few cached pages every frame (data that shares a page with a texture). Each
// write used to invalidate the whole page: every surface on it was dropped and built again, and a
// texture pack's replacement uploaded again (a new image, megabytes copied) every frame. Instead
// such a page stays the CPU's with a copy of what it held, and before the GPU next works
// (OnGpuWork) only the bytes that changed are invalidated, as Azahar's own writes would have.
struct Tracked {
    u32 section_page = 0;
    std::array<u32, 2> pages{NO_PAGE, NO_PAGE};  // the guest pages the CPU wrote it through
    u32 idle = 0;                                // GPU works in a row it didn't change
    std::unique_ptr<u8[]> copy;
};
constexpr std::size_t MAX_TRACKED = 256;
constexpr u32 IDLE_UNTRACK = 240;  // unchanged this long: read only again, the copy let go
constexpr u32 GRAIN = 16;          // bytes compared at a time
std::vector<Tracked> g_tracked;
std::vector<std::unique_ptr<u8[]>> g_spare_copies;
std::vector<u16> g_tracked_index;  // per section page: 1 + its index in g_tracked, 0: none
std::atomic<std::size_t> g_tracked_count{0};

u8* SectionHost(u32 section_page) {
    return g_view + std::size_t{section_page} * PAGE;
}

Tracked* FindTracked(u32 section_page) {
    if (section_page >= g_tracked_index.size() || !g_tracked_index[section_page]) {
        return nullptr;
    }
    return &g_tracked[g_tracked_index[section_page] - 1];
}

/// Invalidates in the cache what changed on `t`'s page since its copy, and brings the copy up to
/// date; whether anything had.
bool DiffTracked(Tracked& t) {
    const u8* now = SectionHost(t.section_page);
    u8* copy = t.copy.get();
    const u32 page = t.pages[0] != NO_PAGE ? t.pages[0] : t.pages[1];
    bool changed = false;
    u32 run = PAGE;  // where the run of changed bytes started (PAGE: none)
    for (u32 off = 0; off <= PAGE; off += GRAIN) {
        if (off < PAGE && std::memcmp(now + off, copy + off, GRAIN) != 0) {
            if (run == PAGE) {
                run = off;
            }
            continue;
        }
        if (run != PAGE) {
            const u32 length = off - run;
            std::memcpy(copy + run, now + run, length);
            if (page != NO_PAGE) {
                g_memory->RasterizerFlushVirtualRegion((page << 12) + run, length,
                                                       Memory::FlushMode::Invalidate);
            }
            s_tracked_runs.fetch_add(1, std::memory_order_relaxed);
            s_tracked_bytes.fetch_add(length, std::memory_order_relaxed);
            run = PAGE;
            changed = true;
        }
    }
    return changed;
}

void Apply(u32 page, const u8* pointer);

/// Stops watching g_tracked[i] (just compared): its pages are read only again where cached.
void Untrack(std::size_t i) {
    Tracked t = std::move(g_tracked[i]);
    g_tracked_index[t.section_page] = 0;
    if (i + 1 != g_tracked.size()) {
        g_tracked[i] = std::move(g_tracked.back());
        g_tracked_index[g_tracked[i].section_page] = static_cast<u16>(i + 1);
    }
    g_tracked.pop_back();
    g_tracked_count.store(g_tracked.size(), std::memory_order_relaxed);
    g_spare_copies.push_back(std::move(t.copy));
    for (const u32 page : t.pages) {
        if (page != NO_PAGE && g_cpu_owned[page] == 1) {
            g_cpu_owned[page] = 0;
            Apply(page, g_table->GetPointerArray()[page]);
        }
    }
}

/// The CPU is about to write cached guest page `page` (a view, not yet invalidated whole): from
/// now on it's watched by comparison; false when there's no room (the old way, then).
bool Track(u32 page) {
    const u32 section_page = g_offset[page];
    if (Tracked* t = FindTracked(section_page)) {
        DiffTracked(*t);  // through the other alias, or read only again since: catch up first
        t->idle = 0;
        if (t->pages[0] != page && t->pages[1] != page) {
            t->pages[t->pages[0] == NO_PAGE ? 0 : 1] = page;
        }
        return true;
    }
    if (g_tracked.size() >= MAX_TRACKED || section_page >= g_tracked_index.size()) {
        return false;
    }
    Tracked t;
    t.section_page = section_page;
    t.pages[0] = page;
    if (!g_spare_copies.empty()) {
        t.copy = std::move(g_spare_copies.back());
        g_spare_copies.pop_back();
    } else {
        t.copy = std::make_unique<u8[]>(PAGE);
    }
    std::memcpy(t.copy.get(), SectionHost(section_page), PAGE);
    g_tracked.push_back(std::move(t));
    g_tracked_index[section_page] = static_cast<u16>(g_tracked.size());
    g_tracked_count.store(g_tracked.size(), std::memory_order_relaxed);
    u64 peak = s_tracked_peak.load(std::memory_order_relaxed);
    if (g_tracked.size() > peak) {
        s_tracked_peak.store(g_tracked.size(), std::memory_order_relaxed);
    }
    return true;
}

/// The GPU is about to work (a command, a register, a screen): it hears of the CPU's writes to
/// the watched pages first.
void OnGpuWork() {
    if (g_tracked_count.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    if (!g_table || !g_memory) {
        return;
    }
    for (std::size_t i = 0; i < g_tracked.size();) {
        Tracked& t = g_tracked[i];
        if (DiffTracked(t)) {
            t.idle = 0;
        } else if (++t.idle >= IDLE_UNTRACK) {
            Untrack(i);
            continue;
        }
        ++i;
    }
}

void ClearTracked() {
    g_tracked.clear();
    g_spare_copies.clear();
    std::fill(g_tracked_index.begin(), g_tracked_index.end(), u16{0});
    g_tracked_count.store(0, std::memory_order_relaxed);
}

/// The GPU drew on physical memory [start, start+size): the cached pages showing it fault again,
/// so that an access flushes the drawing to memory first, as Azahar's slow path would.
u64 g_clean_generation = 0;  // counts dirty marks cleared (a flush), for OnGpuWrite's shortcut

void OnGpuWrite(PAddr start, u32 size) {
    if (!g_table || size == 0) {
        return;
    }
    // the GPU draws into the same render target over and over: once its pages are all marked, a
    // call for the same range has nothing to do until a flush clears one of them
    static PAddr last_start = 0;
    static u32 last_size = 0;
    static u64 last_generation = ~u64{0};
    if (start == last_start && size == last_size && last_generation == g_clean_generation) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    last_start = start;
    last_size = size;
    last_generation = g_clean_generation;
    ForPhysicalPages(start, size, [](u32 section_page, const std::array<u32, 2>& pages) {
        if (g_dirty[section_page]) {
            return;
        }
        g_dirty[section_page] = 1;
        for (const u32 page : pages) {
            if (page != NO_PAGE) {
                Apply(page, g_table->GetPointerArray()[page]);
            }
        }
    });
}

/// The GPU's cache loaded physical memory [start, start+size): the CPU's writes there have to be
/// heard of again, so the pages it had for writing are read only again.
void OnGpuRead(PAddr start, u32 size) {
    if (!g_table || size == 0) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    ForPhysicalPages(start, size, [](u32, const std::array<u32, 2>& pages) {
        for (const u32 page : pages) {
            if (page != NO_PAGE && g_cpu_owned[page] == 1 && !FindTracked(g_offset[page])) {
                g_cpu_owned[page] = 0;
                Apply(page, g_table->GetPointerArray()[page]);
            }
        }
    });
}

void UnmapAll() {
    for (u32 page = 0; page < GUEST_PAGES; ++page) {
        if (g_state[page] != NONE) {
            UnmapView(page);
        }
    }
}

void Resync() {
    auto& raw = g_table->GetPointerArray();
    for (u32 page = 0; page < GUEST_PAGES; ++page) {
        Apply(page, raw[page]);
    }
}

void OnPageChange(const Memory::PageTable::Pointers* pointers, std::size_t idx, u8* pointer) {
    if (!g_table || pointers != &g_table->pointers) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    if (idx >= GUEST_PAGES) {
        Resync();
    } else {
        Apply(static_cast<u32>(idx), pointer);
    }
}

// ── the fault handler ─────────────────────────────────────────────────────────────────

enum class Kind : u8 { Cached, OtherMemory, Api, Unmapped, Reprotect };

struct Pending {
    u32 page;
    u32 vaddr;      // the window's start
    u32 length;
    Kind kind;
    u8* source;     // OtherMemory: where the bytes live
    u8 before[WINDOW];
};

// one instruction's worth, on the thread that faulted (one emulation thread)
thread_local std::array<Pending, SCRATCH_PAGES> t_pending;
thread_local u32 t_pending_count = 0;

u8* ScratchHost(u32 slot) {
    return g_view + Memory::RAM_BLOCK_SIZE + std::size_t{slot} * PAGE;
}

enum class Action { NotOurs, Retry, Step };

bool Readable(u32 page) {
    return g_state[page] == VIEW && g_prot[page] != NA;
}

bool Writable(u32 page) {
    return g_state[page] == VIEW && g_prot[page] == RW;
}

/// A cached page's view faulted: does what Azahar's slow path does before such an access (flush
/// what the GPU drew there; before a write, invalidate what it holds there), then lets the
/// instruction run on the view itself: again (Retry) once the page allows the access, or once,
/// single-stepped, with the page made writable for it (Step).
Action CachedViewFault(u32 page, u64 offset, bool write) {
    const VAddr base = page << 12;
    if (g_prot[page] == NA) {
        g_memory->RasterizerFlushVirtualRegion(base, PAGE, Memory::FlushMode::Flush);
        if (Tracked* t = FindTracked(g_offset[page])) {
            // memory has what the GPU drew now, not a write of the CPU's
            std::memcpy(t->copy.get(), SectionHost(t->section_page), PAGE);
        }
        g_dirty[g_offset[page]] = 0;
        ++g_clean_generation;
        Apply(page, g_table->GetPointerArray()[page]);
    }
    if (!write) {
        s_cached_reads.fetch_add(1, std::memory_order_relaxed);
        return Readable(page) ? Action::Retry : Action::NotOurs;
    }
    s_cached_writes.fetch_add(1, std::memory_order_relaxed);
    if (Writable(page)) {
        return Action::Retry;
    }
    // as Azahar's CPU writes, before the write: one of at most 8 bytes lets the cache drop its
    // surfaces there (and so, often, stop watching the page); then the rest an instruction can reach
    const u32 at = static_cast<u32>(offset);
    const u32 reach = static_cast<u32>(std::min<u64>(WINDOW, u64{base} + PAGE - at));
    const u32 head = std::min(reach, 8u);
    g_memory->RasterizerFlushVirtualRegion(at, head, Memory::FlushMode::Invalidate);
    if (reach > head) {
        g_memory->RasterizerFlushVirtualRegion(at + head, reach - head, Memory::FlushMode::Invalidate);
    }
    if (g_state[page] != VIEW) {
        return Action::NotOurs;
    }
    if (Writable(page)) {
        return Action::Retry; // the cache let go of the page
    }
    // still watched (other surfaces there): the CPU's to write, watched by comparison (Track);
    // without room for that, the whole page invalidated until the cache loads it again (OnGpuRead)
    if (g_state[page] != VIEW || g_prot[page] == NA || !Track(page)) {
        g_memory->RasterizerFlushVirtualRegion(base, PAGE, Memory::FlushMode::Invalidate);
    }
    if (g_state[page] == VIEW && g_prot[page] != NA) {
        g_cpu_owned[page] = 1;
        Apply(page, g_table->GetPointerArray()[page]);
    }
    if (Writable(page)) {
        return Action::Retry;
    }
    // (not expected) writable for this one instruction
    if (!Protect(page, RW)) {
        return Action::NotOurs;
    }
    Pending& p = t_pending[t_pending_count++];
    p.page = page;
    p.kind = Kind::Reprotect;
    return Action::Step;
}

/// An access to arena offset `offset` faulted: makes the page allow it when that is all it takes
/// (Retry: the instruction runs again), or lets the instruction run once on a stand-in (Step).
Action BeginFault(u64 offset, bool write) {
    std::scoped_lock lock{g_mutex};
    if (!g_table || !g_memory || t_pending_count >= SCRATCH_PAGES) {
        return Action::NotOurs;
    }
    const u32 page = static_cast<u32>(offset / PAGE);
    if (page < ARENA_PAGES && g_state[page] == TEMPORARY) {
        return Action::NotOurs; // can't fault on a page that is there
    }
    if (page < GUEST_PAGES && g_state[page] == VIEW && g_offset[page] >= MIRROR_OFFSET) {
        if (!write) {
            return Action::Retry;
        }
        UnmapView(page); // a write to a mirror: through the scratch page, to where it lives
    }
    if (page < GUEST_PAGES && g_state[page] == VIEW) {
        if (write ? Writable(page) : Readable(page)) {
            return Action::Retry; // allowed since
        }
        auto& hot = g_hot[page];
        ++hot[write ? 1 : 0];
        s_faults.fetch_add(1, std::memory_order_relaxed);
        s_cached.fetch_add(1, std::memory_order_relaxed);
        return CachedViewFault(page, offset, write);
    }
    // out of the block: a scratch page with what the access should see, for one instruction
    const u32 slot = t_pending_count;
    Pending& p = t_pending[slot];
    p.page = page;
    p.source = nullptr;
    u8* scratch = ScratchHost(slot);
    const u64 page_start = u64{page} * PAGE;
    const u64 start = std::max<u64>(page_start, offset & ~u64{3});
    p.vaddr = static_cast<u32>(start);
    p.length = static_cast<u32>(std::min<u64>(WINDOW, page_start + PAGE - start));
    u8* window = scratch + (start - page_start);

    if (page >= GUEST_PAGES) {
        p.kind = Kind::Unmapped;
    } else {
        const auto type = g_table->attributes[page];
        u8* raw = g_table->GetPointerArray()[page];
        if (type == Memory::PageType::RasterizerCachedMemory ||
            type == Memory::PageType::RasterizerCachedMemoryWatchpoint) {
            p.kind = Kind::Cached;
        } else if (raw) {
            p.kind = Kind::OtherMemory;
            p.source = raw + (start - page_start);
        } else if (type == Memory::PageType::Unmapped && !(p.vaddr & 0x80000000u)) {
            p.kind = Kind::Unmapped;
        } else {
            p.kind = Kind::Api; // watchpoints, Luma's alias of physical memory: Azahar's own Read
        }
    }
    if (page < GUEST_PAGES) {
        auto& hot = g_hot[page];
        ++hot[write ? 1 : 0];
    }
    if (p.kind == Kind::OtherMemory && !write && (page == 0x1FF80 || page == 0x1FF81)) {
        // the config memory and the shared page (Azahar's own, the system's clock and such),
        // which the game reads often: a read-only copy in the block, brought up to date every
        // frame (OnFrame). Not other memory outside the RAM: a service's, say, could change
        // within a frame or go away.
        const u8* page_source = g_table->GetPointerArray()[page];
        for (u32 i = 0; i < MIRROR_PAGES; ++i) {
            if (g_mirror_page[i] != NO_PAGE) {
                continue;
            }
            u8* copy = ScratchHost(SCRATCH_PAGES + i);
            std::memcpy(copy, page_source, PAGE);
            if (!MapView(page, Memory::RAM_BLOCK_SIZE + u64{SCRATCH_PAGES + i} * PAGE, RO)) {
                break;
            }
            g_state[page] = VIEW;
            g_prot[page] = RO;
            g_offset[page] = MIRROR_OFFSET + i;
            g_mirror_page[i] = page;
            g_mirror_src[i] = page_source;
            s_other.fetch_add(1, std::memory_order_relaxed);
            return Action::Retry;
        }
    }
    switch (p.kind) {
    case Kind::Cached: {
        g_memory->RasterizerFlushVirtualRegion(p.vaddr, p.length, Memory::FlushMode::Flush);
        auto ref = g_memory->GetCachedPagePointer(p.vaddr);
        std::memcpy(window, ref.GetPtr(), p.length);
        s_cached.fetch_add(1, std::memory_order_relaxed);
        break;
    }
    case Kind::OtherMemory:
        std::memcpy(window, p.source, p.length);
        s_other.fetch_add(1, std::memory_order_relaxed);
        break;
    case Kind::Api:
        for (u32 i = 0; i < p.length; i += 4) {
            const u32 v = g_memory->Read32(p.vaddr + i);
            std::memcpy(window + i, &v, 4);
        }
        s_other.fetch_add(1, std::memory_order_relaxed);
        break;
    case Kind::Unmapped:
    case Kind::Reprotect:
        std::memset(window, 0, p.length);
        if (s_unmapped.fetch_add(1, std::memory_order_relaxed) < 20) {
            LOG_ERROR(HW_Memory, "fastmem: access to unmapped memory @ 0x{:08X}", p.vaddr);
        }
        break;
    }
    if (page < GUEST_PAGES && g_state[page] == VIEW) {
        // the flush put the page in the block meanwhile: run again on it
        return write ? CachedViewFault(page, offset, write) : (Readable(page) ? Action::Retry : Action::NotOurs);
    }
    std::memcpy(p.before, window, p.length);
    if (!MapView(page, Memory::RAM_BLOCK_SIZE + u64{slot} * PAGE)) {
        return Action::NotOurs;
    }
    g_state[page] = TEMPORARY;
    ++t_pending_count;
    s_faults.fetch_add(1, std::memory_order_relaxed);
    return Action::Step;
}

/// The single-stepped instruction ran: what it wrote goes where Azahar would have put it, and the
/// pages go back to what the page table says.
void EndFaults() {
    std::scoped_lock lock{g_mutex};
    for (u32 slot = 0; slot < t_pending_count; ++slot) {
        Pending& p = t_pending[slot];
        if (p.kind == Kind::Reprotect) {
            Apply(p.page, g_table->GetPointerArray()[p.page]);
            continue;
        }
        const u8* window = ScratchHost(slot) + (p.vaddr - u64{p.page} * PAGE);
        u32 first = p.length, last = 0;
        for (u32 i = 0; i < p.length; ++i) {
            if (window[i] != p.before[i]) {
                first = std::min(first, i);
                last = i + 1;
            }
        }
        if (first < last) {
            switch (p.kind) {
            case Kind::Cached: {
                auto ref = g_memory->GetCachedPagePointer(p.vaddr + first);
                std::memcpy(ref.GetPtr(), window + first, last - first);
                const u32 head = std::min(last - first, 8u);
                g_memory->RasterizerFlushVirtualRegion(p.vaddr + first, head, Memory::FlushMode::Invalidate);
                if (last - first > head) {
                    g_memory->RasterizerFlushVirtualRegion(p.vaddr + first + head, last - first - head,
                                                           Memory::FlushMode::Invalidate);
                }
                break;
            }
            case Kind::OtherMemory:
                std::memcpy(p.source + first, window + first, last - first);
                break;
            case Kind::Api:
                for (u32 i = first & ~3u; i < last; i += 4) {
                    u32 v;
                    std::memcpy(&v, window + i, 4);
                    g_memory->Write32(p.vaddr + i, v);
                }
                break;
            case Kind::Unmapped:
            case Kind::Reprotect:
                if (s_unmapped.load(std::memory_order_relaxed) < 20) {
                    LOG_ERROR(HW_Memory, "fastmem: write to unmapped memory @ 0x{:08X}", p.vaddr + first);
                }
                break;
            }
        }
        UnmapView(p.page);
        if (p.page < GUEST_PAGES) {
            Apply(p.page, g_table->GetPointerArray()[p.page]);
        }
    }
    t_pending_count = 0;
}

constexpr DWORD TRAP_FLAG = 0x100;

LONG CALLBACK Handler(EXCEPTION_POINTERS* info) {
    const auto* record = info->ExceptionRecord;
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && g_arena && record->NumberParameters >= 2) {
        const auto address = static_cast<uintptr_t>(record->ExceptionInformation[1]);
        const auto base = reinterpret_cast<uintptr_t>(g_arena);
        if (address < base || address >= base + std::size_t{ARENA_PAGES} * PAGE) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        // Azahar's code expects the host's default rounding, not the guest's
        const unsigned csr = _mm_getcsr();
        _mm_setcsr(0x1F80);
        const Action action = BeginFault(address - base, record->ExceptionInformation[0] == 1);
        _mm_setcsr(csr);
        if (action == Action::NotOurs) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        if (action == Action::Step) {
            info->ContextRecord->EFlags |= TRAP_FLAG;
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (record->ExceptionCode == EXCEPTION_SINGLE_STEP && t_pending_count > 0) {
        const unsigned csr = _mm_getcsr();
        _mm_setcsr(0x1F80);
        EndFaults();
        _mm_setcsr(csr);
        info->ContextRecord->EFlags &= ~TRAP_FLAG;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ── the RAM's section ────────────────────────────────────────────────────────────────

u8* AllocateRam(std::size_t size) {
    if (size != Memory::RAM_BLOCK_SIZE || g_view) {
        return nullptr;
    }
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        static_cast<DWORD>(u64{SECTION_SIZE} >> 32),
                                        static_cast<DWORD>(SECTION_SIZE & 0xFFFFFFFFu), nullptr);
    if (!section) {
        LOG_ERROR(Core_ARM11, "fastmem: no memory section for the RAM (error {})", GetLastError());
        return nullptr;
    }
    auto* view = static_cast<u8*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, SECTION_SIZE));
    if (!view) {
        LOG_ERROR(Core_ARM11, "fastmem: can't map the RAM's section (error {})", GetLastError());
        CloseHandle(section);
        return nullptr;
    }
    std::scoped_lock lock{g_mutex};
    g_section = section;
    g_view = view;
    LOG_INFO(Core_ARM11, "fastmem: the RAM is in a shared section ({} MiB)", SECTION_SIZE >> 20);
    return view;
}

void ReleaseRam(u8* block, std::size_t) {
    std::scoped_lock lock{g_mutex};
    if (block != g_view) {
        return;
    }
    ClearTracked();
    if (g_arena) {
        UnmapAll();
    }
    g_table.reset();
    g_memory = nullptr;
    UnmapViewOfFile(g_view);
    CloseHandle(g_section);
    g_view = nullptr;
    g_section = nullptr;
}

} // namespace

bool Available() {
    return LoadApi();
}

bool Enable(std::string& error) {
    if (!LoadApi()) {
        error = "this version of Windows can't map memory the way the code library needs (Windows 10 "
                "version 1803 or newer)";
        return false;
    }
    if (!g_handler) {
        g_handler = AddVectoredExceptionHandler(1, Handler);
        if (!g_handler) {
            error = "can't install the memory fault handler";
            return false;
        }
    }
    Memory::PageTable::Pointers::on_change = OnPageChange;
    Memory::MemorySystem::on_gpu_write = OnGpuWrite;
    Memory::MemorySystem::on_gpu_read = OnGpuRead;
    Memory::MemorySystem::on_gpu_work = OnGpuWork;
    Memory::SetRamAllocator({AllocateRam, ReleaseRam});
    g_enabled = true;
    return true;
}

void Disable() {
    Memory::SetRamAllocator({});
    g_enabled = false;
}

bool Enabled() {
    return g_enabled;
}

void OnFrame() {
    if (!g_arena) {
        return;
    }
    std::scoped_lock lock{g_mutex};
    for (u32 i = 0; i < MIRROR_PAGES; ++i) {
        if (g_mirror_page[i] != NO_PAGE) {
            std::memcpy(ScratchHost(SCRATCH_PAGES + i), g_mirror_src[i], PAGE);
        }
    }
}

u8* Bind(const std::shared_ptr<Memory::PageTable>& table, Memory::MemorySystem& memory) {
    std::scoped_lock lock{g_mutex};
    if (!g_enabled || !g_view || !table) {
        return nullptr;
    }
    if (!g_arena) {
        g_arena = static_cast<u8*>(pVirtualAlloc2(GetCurrentProcess(), nullptr, std::size_t{ARENA_PAGES} * PAGE,
                                                  MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
                                                  nullptr, 0));
        if (!g_arena) {
            LOG_ERROR(Core_ARM11, "fastmem: can't reserve 4 GiB of address space (error {})", GetLastError());
            return nullptr;
        }
        g_state.assign(ARENA_PAGES, NONE);
        g_prot.assign(GUEST_PAGES, RW);
        g_cpu_owned.assign(GUEST_PAGES, 0);
        g_mirror_page.fill(NO_PAGE);
        g_dirty.assign(Memory::RAM_BLOCK_SIZE / PAGE, 0);
        g_tracked_index.assign(Memory::RAM_BLOCK_SIZE / PAGE, 0);
        ClearTracked();
        g_offset.assign(GUEST_PAGES, NO_PAGE);
        g_holes.clear();
        g_holes.emplace(0, ARENA_PAGES);
        LOG_INFO(Core_ARM11, "fastmem: the game's address space at {}", static_cast<void*>(g_arena));
    }
    g_memory = &memory;
    if (g_table != table) {
        // The block follows the game's process: the recompiled code is its code. Another process
        // (only ever interpreted) taking the CPU for a while doesn't remap 4 GiB; the block moves
        // on only once the old process is gone (nothing but this holds its table any more).
        if (g_table && g_table.use_count() > 1) {
            static bool told = false;
            if (!told) {
                told = true;
                LOG_WARNING(Core_ARM11, "fastmem: another process's page table; the block stays the game's");
            }
            return g_arena;
        }
        if (g_table) {
            ClearTracked();
            UnmapAll();
            LOG_INFO(Core_ARM11, "fastmem: following a new process's page table");
        }
        g_table = table;
        Resync();
    }
    return g_arena;
}

Stats TakeStats() {
    Stats s;
    s.faults = s_faults.exchange(0);
    s.cached = s_cached.exchange(0);
    s.cached_reads = s_cached_reads.exchange(0);
    s.cached_writes = s_cached_writes.exchange(0);
    s.other_memory = s_other.exchange(0);
    s.unmapped = s_unmapped.exchange(0);
    s.maps = s_maps.exchange(0);
    s.unmaps = s_unmaps.exchange(0);
    s.protects = s_protects.exchange(0);
    s.tracked_runs = s_tracked_runs.exchange(0);
    s.tracked_bytes = s_tracked_bytes.exchange(0);
    s.tracked_peak = s_tracked_peak.exchange(0);
    std::scoped_lock lock{g_mutex};
    s.tracked = g_tracked.size();
    std::vector<std::pair<u32, std::array<u32, 2>>> hot(g_hot.begin(), g_hot.end());
    g_hot.clear();
    std::sort(hot.begin(), hot.end(), [](const auto& a, const auto& b) {
        return a.second[0] + a.second[1] > b.second[0] + b.second[1];
    });
    for (std::size_t i = 0; i < hot.size() && i < 8; ++i) {
        const auto& [page, n] = hot[i];
        s.hot += fmt::format("{}{:08X} r{} w{} ({})", i ? ", " : "", page << 12, n[0], n[1],
                             g_table && page < GUEST_PAGES ? static_cast<int>(g_table->attributes[page]) : -1);
    }
    return s;
}

#else // !_WIN32

Stats TakeStats() {
    return {};
}

void OnFrame() {}

bool Available() {
    return false;
}

bool Enable(std::string& error) {
    error = "fastmem code libraries are for Windows only";
    return false;
}

void Disable() {}

bool Enabled() {
    return false;
}

u8* Bind(const std::shared_ptr<Memory::PageTable>&, Memory::MemorySystem&) {
    return nullptr;
}

#endif

} // namespace Port::Fastmem
