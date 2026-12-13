// FastBatch.h - shared definitions (spec sections 1, 2 and hook infrastructure)
// Build as C++17 (needs `if constexpr`).
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <unknwn.h>   // IUnknown / STDMETHODCALLTYPE (windows.h omits them under WIN32_LEAN_AND_MEAN)

// ---------------------------------------------------------------------------
// 1.1 Calling convention / architecture macros
// ---------------------------------------------------------------------------
#if defined(_M_X64) || defined(__x86_64__)
    #define FB_ARCH_X64 1
    #define FB_API __fastcall
    #define FB_RING_BUFFER_BYTES (8 * 1024 * 1024)   // 8 MB
#else
    #define FB_ARCH_X86 1
    #define FB_API __stdcall
    #define FB_RING_BUFFER_BYTES (2 * 1024 * 1024)   // 2 MB (preserves 32-bit VA space)
#endif
#define FB_HOOK_CALL STDMETHODCALLTYPE

// ---------------------------------------------------------------------------
// 2. Cache-aligned state block
// ---------------------------------------------------------------------------
enum class BatchType : uint8_t {
    None = 0,
    D3D9_UP_Vertex = 1,
    D3D9_UP_Indexed = 2,
    D3D9_Static_Indexed = 3,
    D3D11_Draw = 4,
    D3D11_DrawIndexed = 5,
    D3D12_Indirect = 6,        // ExecuteIndirect (16-byte stride)
    D3D12_IndirectIndexed = 7, // ExecuteIndirect (20-byte stride)
    D3D11_DrawIndexedInstanced = 8,
    D3D12_DrawIndexed = 9
};

struct alignas(64) FastStateBlock {
    uintptr_t pActiveBuffer;    // D3D12 ArgBuffer, D3D11 IB/VB0, or D3D9 dynamic ring VB
    uint64_t  baseOffset;       // StartIndexLocation, StartVertex, or byte offset in ArgBuffer
    uint32_t  accumulatedCount; // merged vertices, indices, or indirect command count
    int32_t   baseVertex;       // BaseVertexIndex / BaseVertexLocation
    uint32_t  stride;           // vertex stride (D3D9 UP) or 16/20 (D3D12 indirect)
    uint16_t  dirtyFlags;       // 1=Pipeline, 2=Resources, 4=IA/Stream, 8=RenderStates
    BatchType batchType;
    uint8_t   primitiveType;    // D3DPRIMITIVETYPE or D3D_PRIMITIVE_TOPOLOGY
};
static_assert(sizeof(FastStateBlock) == 64, "FastStateBlock must fit in a single 64-byte cache line");

namespace fb {

constexpr uint16_t DF_PIPE = 1, DF_RES = 2, DF_IA = 4, DF_RS = 8, DF_ALL = 15;

struct Stats {
    uint64_t incoming;       // draw calls issued by the application
    uint64_t submitted;      // draw calls actually forwarded to the runtime
    uint64_t droppedStates;  // redundant state calls swallowed
    uint64_t flushes;        // non-empty flushes
};

constexpr size_t kMaxVtSlots = 192;

// ---- logging (FastBatch.cpp) -------------------------------------------
void LogInit();
void LogShutdown();
void LogBanner(const char* api);                    // "Init | Arch | API | RingBuffer | PID"
void LogHook(const char* name, const void* addr);   // "Hooked X (0x...)"
void LogText(const char* msg);
void LogGuid(const char* prefix, const GUID& g);

// Optional per-game switches, read from FastBatch.ini (next to the game exe). All default to 1 (on).
//   [FastBatch]  D3D9_MergeIndexedDraws=1  D3D9_BatchUP=1  D3D11_MergeDraws=1
//   [FastBatch]  D3D9_BatchUPVertex=1  D3D9_BatchUPIndexed=1   (finer switches under D3D9_BatchUP, for bisecting a game bug)
//   [D3D11]         InstancedBatching=1  InstanceRangeMerge=1   (DrawIndexedInstanced merging)
//   [D3D11]         ConstantBufferDedup=1   (drop *SetConstantBuffers/1 calls that rebind exactly what is bound)
//   [D3D11]         ShaderResourceDedup=1   (same for *SetShaderResources)
//   [D3D11]         Diagnostics=0     (log what breaks batches and how redundant CB/SRV binds are; default off)
//   [D3D12]         Diagnostics=0   (log draw census, what ends batches, redundant IB/VB/heap/root binds; default off)
//   [D3D12]         DrawMerge=1   (merge contiguous single-instance DrawIndexedInstanced)
//   [Compat]        D3D11_ResyncAfterPresent=1     (drop cached D3D11 state after every Present: overlays render there)
//   [Chain]         d3d11=<dll> / d3d9=<dll> / d3d12=<dll>   (load this DLL instead of the one in System32; relative = next to the exe)
struct Config { int d3d9MergeIndexed; int d3d9BatchUP; int d3d11MergeDraws; int d3d11Resync; int d3d9BatchUPVertex; int d3d9BatchUPIndexed; int d3d11Instanced; int d3d11InstanceRange; int d3d11Diag; int d3d11CBDedup; int d3d11SRVDedup; int d3d12MergeDraws; int d3d12Diag; int d3d12BindDedup; int d3d11SkipCB; int d3d11DeferCB; };
extern Config g_cfg;
void LoadConfig();

void LogCounters(const char* label, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
void LogD3D12Status(uint64_t listsHooked, uint64_t listsSkipped, uint64_t listsPassthrough);
void LogFrame(uint64_t frame, Stats& s);            // formats the summary line and zeroes `s`

// Once per second or every 120 frames, whichever comes first.
inline bool LogDue(uint64_t frame, uint64_t& lastFrame, uint64_t& lastTick) {
    const uint64_t now = GetTickCount64();
    if (frame - lastFrame >= 120 || now - lastTick >= 1000) { lastFrame = frame; lastTick = now; return true; }
    return false;
}

// ---- hashing (64-bit avalanche mixer, xxHash/FNV style) ---------------------
inline uint64_t Mix64(uint64_t x) {
    x ^= x >> 33; x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33; x *= 0xC4CEB9FE1A85EC53ull;
    x ^= x >> 33; return x;
}
inline uint64_t HashCombine(uint64_t h, uint64_t v) {
    return Mix64(h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2)));
}

// ---- misc services (FastBatch.cpp) --------------------------------------
HMODULE LoadSystemDll(const wchar_t* name);
// Hooks IDXGISwapChain::Present/Present1 (shared vtable, patched in place) so pending
// batches are flushed and the log summary is emitted once per frame.
bool InstallDxgiPresentHook(IUnknown* deviceOrQueue, bool flipModel, void* existingSwapChain);
void OnPresent();       // before the real Present: flush pending batches, log
void OnPostPresent();   // after the real Present returned: overlays (Special K, ReShade, RTSS ...) have drawn by now
// Diagnostics: which module implements `addr`, and does its entry look like an inline detour? ("who else is hooking this?")
void LogModuleOf(const char* what, const void* addr);

// ---- backend entry points (one per API) ---------------------------------------
void* D3D9_Wrap(void* device);
void* D3D11_Wrap(void* context);
void* D3D12_Wrap(void* device, void* cmdList);
void* D3D12_GetSig(void* device, int indexed);
bool  D3D9_Control(void* p, bool destroy);   // returns true if `p` is one of ours
bool  D3D11_Control(void* p, bool destroy);
bool  D3D12_Control(void* p, bool destroy);
void  D3D11_OnPresent();
void  D3D11_OnPostPresent();
void  D3D12_OnPresent();

// ---------------------------------------------------------------------------
// Per-object vtable cloning.
// The hooked object's vptr is redirected to a private copy of its vtable that lives
// INSIDE our context struct (vt must be the first member), so the context is found in
// O(1) from `self` without any lookup: ctx = *(void**)self.
// ---------------------------------------------------------------------------
inline size_t CloneVtable(void* obj, void** dst, void*** outOrig, size_t maxSlots) {
    void** orig = *reinterpret_cast<void***>(obj);
    size_t n = 0;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(orig, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
        const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        n = (end - reinterpret_cast<uintptr_t>(orig)) / sizeof(void*);
    }
    if (n > maxSlots) n = maxSlots;
    for (size_t i = 0; i < n; ++i) dst[i] = orig[i];
    *outOrig = orig;
    return n;
}

template <class T> inline T* FromSelf(void* self) {
    return reinterpret_cast<T*>(*reinterpret_cast<void**>(self));
}

// Fixed-size, zero-allocation context pool. T must be an aggregate with `void* vt[]` as FIRST member.
// Slot states: 0 = free, 1 = claimed (being initialised: invisible to Find/ForEach), 2 = live.
// AllocHidden()+Publish() lets a backend finish filling a context before the Present thread's ForEach()
// (or another thread's Find()) can see it; Alloc() is the old "claim and publish at once" behaviour.
template <class T, int N>
struct Pool {
    T item[N];
    volatile LONG busy[N];

    T* AllocHidden() {
        for (int i = 0; i < N; ++i)
            if (InterlockedCompareExchange(&busy[i], 1, 0) == 0) { memset(&item[i], 0, sizeof(T)); return &item[i]; }
        return nullptr;
    }
    void Publish(T* p) { InterlockedExchange(&busy[p - item], 2); }
    T* Alloc() { T* p = AllocHidden(); if (p) Publish(p); return p; }
    void Free(T* p) { InterlockedExchange(&busy[p - item], 0); }
    // `vtPtr` = the vtable pointer read from an object; returns its context if it is one of ours.
    T* Find(const void* vtPtr) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(vtPtr);
        const uintptr_t b = reinterpret_cast<uintptr_t>(&item[0]);
        const uintptr_t e = reinterpret_cast<uintptr_t>(&item[N]);
        if (a < b || a >= e) return nullptr;
        const size_t i = (a - b) / sizeof(T);
        if (reinterpret_cast<uintptr_t>(&item[i].vt[0]) != a || busy[i] != 2) return nullptr;
        return &item[i];
    }
    template <class F> void ForEach(F f) { for (int i = 0; i < N; ++i) if (busy[i] == 2) f(&item[i]); }
};

// Pointer-to-member -> plain function pointer type (so vtable slots can be called without hand-written typedefs)
// MSVC x64 tags member-function-pointer types with an explicit __cdecl, x86 COM methods are __stdcall.
// Spell the convention the way the compiler reports it so the partial specializations always match.
#if defined(FB_ARCH_X64)
    #define FB_MF_CC __cdecl
#else
    #define FB_MF_CC __stdcall
#endif

template <class T> struct PmfFn;
template <class R, class C, class... A>
struct PmfFn<R (FB_MF_CC C::*)(A...)> { using type = R (FB_MF_CC*)(C*, A...); };

// d3d9.h declares its methods through STDMETHOD(), which adds __declspec(nothrow) (COM_DECLSPEC_NOTHROW).
// In C++17 the member-pointer type can then be noexcept, so it needs its own specialization
// (the MIDL-generated D3D11/D3D12 headers don't have the attribute).
#if defined(__cpp_noexcept_function_type) || (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L)
template <class R, class C, class... A>
struct PmfFn<R (FB_MF_CC C::*)(A...) noexcept> { using type = R (FB_MF_CC*)(C*, A...); };
#endif

// Early, readable failure if the pattern above ever stops matching the compiler's member-pointer type.
static_assert(std::is_same<PmfFn<decltype(&IUnknown::AddRef)>::type, ULONG (FB_MF_CC*)(IUnknown*)>::value,
              "PmfFn did not match IUnknown::AddRef - check FB_MF_CC for this toolchain");

// IUnknown::QueryInterface is overloaded (template overload in unknwn.h), so &Iface::QueryInterface is ambiguous.
using QIFn = HRESULT (STDMETHODCALLTYPE*)(void*, REFIID, void**);

// Backends may overload this (found by ADL) to learn which vtable slot forced the flush.
template <class Ctx> inline void FlushFor(Ctx* c, unsigned /*slot*/) { c->Flush(); }

// Generic "flush pending batch, then forward unchanged" hook.
// Mode 0 = plain, 1 = also counts as a draw call, 2 = also invalidates cached IA bindings (D3D11).
template <class Ctx, unsigned Slot, class Fn, int Mode> struct FlushThunk;
template <class Ctx, unsigned Slot, int Mode, class R, class C, class... A>
struct FlushThunk<Ctx, Slot, R (FB_MF_CC*)(C*, A...), Mode> {
    static R STDMETHODCALLTYPE Call(C* self, A... a) {
        Ctx* c = FromSelf<Ctx>(self);
        FlushFor(c, Slot);
        if constexpr (Mode == 1) { c->stats.incoming++; c->stats.submitted++; }
        auto fn = reinterpret_cast<R (STDMETHODCALLTYPE*)(C*, A...)>(c->origVt[Slot]);
        if constexpr (Mode == 2) { fn(self, a...); c->InvalidateIA(); }
        else { return fn(self, a...); }
    }
};

#define FB_PATCH(Ctx, c, Slot, Iface, Name, Mode) \
    (c)->vt[Slot] = reinterpret_cast<void*>(&::fb::FlushThunk<Ctx, Slot, ::fb::PmfFn<decltype(&Iface::Name)>::type, Mode>::Call)
#define FB_PATCH_FLUSH(Ctx, c, Slot, Iface, Name)      FB_PATCH(Ctx, c, Slot, Iface, Name, 0)
#define FB_PATCH_FLUSH_DRAW(Ctx, c, Slot, Iface, Name) FB_PATCH(Ctx, c, Slot, Iface, Name, 1)
#define FB_PATCH_FLUSH_IA(Ctx, c, Slot, Iface, Name)   FB_PATCH(Ctx, c, Slot, Iface, Name, 2)

} // namespace fb
