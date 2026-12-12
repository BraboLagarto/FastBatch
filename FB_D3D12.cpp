// FB_D3D12.cpp - Direct3D 12 backend (spec 3.3) + d3d12.dll proxy exports
#include <cstdio>
#include "FastBatch.h"
#include <d3d12.h>
#if defined(_MSC_VER)
#include <intrin.h>
#define FB_RETURN_ADDRESS() _ReturnAddress()
#else
#define FB_RETURN_ADDRESS() __builtin_return_address(0)
#endif

using namespace fb;

namespace {

// ID3D12GraphicsCommandList vtable slots
constexpr unsigned S_QI = 0, S_AddRef = 1, S_Release = 2, S_Close = 9, S_Reset = 10, S_ClearState = 11,
    S_DrawInstanced = 12, S_DrawIndexedInstanced = 13, S_Dispatch = 14, S_CopyBufferRegion = 15,
    S_CopyTextureRegion = 16, S_CopyResource = 17, S_CopyTiles = 18, S_ResolveSubresource = 19,
    S_IASetPrimitiveTopology = 20, S_RSSetViewports = 21, S_RSSetScissorRects = 22, S_OMSetBlendFactor = 23,
    S_OMSetStencilRef = 24, S_SetPipelineState = 25, S_ResourceBarrier = 26, S_ExecuteBundle = 27,
    S_SetDescriptorHeaps = 28, S_SetComputeRootSignature = 29, S_SetGraphicsRootSignature = 30,
    S_SetComputeRootDescriptorTable = 31, S_SetGraphicsRootDescriptorTable = 32,
    S_SetComputeRoot32BitConstant = 33, S_SetGraphicsRoot32BitConstant = 34,
    S_SetComputeRoot32BitConstants = 35, S_SetGraphicsRoot32BitConstants = 36,
    S_SetComputeRootCBV = 37, S_SetGraphicsRootCBV = 38, S_SetComputeRootSRV = 39, S_SetGraphicsRootSRV = 40,
    S_SetComputeRootUAV = 41, S_SetGraphicsRootUAV = 42, S_IASetIndexBuffer = 43, S_IASetVertexBuffers = 44,
    S_SOSetTargets = 45, S_OMSetRenderTargets = 46, S_ClearDSV = 47, S_ClearRTV = 48, S_ClearUAVUint = 49,
    S_ClearUAVFloat = 50, S_DiscardResource = 51, S_BeginQuery = 52, S_EndQuery = 53, S_ResolveQueryData = 54,
    S_SetPredication = 55, S_ExecuteIndirect = 59;

// ID3D12Device vtable slots
constexpr unsigned D_CreateCommandList = 12, D_CreateCommandSignature = 41, D_CreateCommandQueue = 8,
    D_CreateCommandList1 = 51,   // ID3D12Device4::CreateCommandList1
    D_CreateCommandQueue1 = 75;  // ID3D12Device9::CreateCommandQueue1

// ID3D12CommandQueue vtable slots
constexpr unsigned QS_Release = 2, QS_ExecuteCommandLists = 10, QS_Signal = 14, QS_Wait = 15;

volatile LONG g_hookedLists, g_skippedLists, g_passthroughLists;
volatile LONG g_types[8];      // command lists created, by D3D12_COMMAND_LIST_TYPE
#define FB_ONCE(msg) do { static volatile LONG once_ = 0; if (InterlockedExchange(&once_, 1) == 0) LogText(msg); } while (0)

// ---- diagnostics (D3D12 Diagnostics=1): counting only, never changes what reaches the runtime ----
enum : unsigned {
    // what ended a pending batch
    K_Draw, K_PSO, K_RootSig, K_RootArgs, K_Heaps, K_IA, K_Target, K_Barrier, K_Copy, K_Dispatch, K_CloseReset, K_Other,
    // census of draw-like calls
    C_DrawInstanced, C_DiiMergeable, C_DiiOtherTopo, C_DiiMulti, C_EiPlain, C_EiOther, C_Dispatch, C_OnPassthrough,
    // merges done
    M_Dii, M_Ei,
    // redundancy: calls | identical to what is bound | identical AND a batch was pending
    B_IB, B_IBSame, B_IBSameBroke, B_VB, B_VBSame, B_VBSameBroke, B_Heap, B_HeapSame, B_HeapSameBroke,
    B_Root, B_RootSame, B_RootSameBroke,
    // calls actually dropped by BindDedup
    B_HeapDropped, B_RootDropped,
    // list churn
    L_Reset, L_Close, L_Bundle,
    // ExecuteIndirect, plain calls that did NOT extend the pending batch (their sum + M_Ei == C_EiPlain)
    E_NoPending, E_OtherPending, E_SigDiff, E_BufDiff, E_GapNear, E_GapFar, E_Backward,
    // what ended a pending ExecuteIndirect batch (same causes as K_*, restricted to EI batches, draws split in two)
    KE_NextEI, KE_OtherDraw, KE_PSO, KE_RootSig, KE_RootArgs, KE_Heaps, KE_IA, KE_Target, KE_Barrier, KE_Copy, KE_Dispatch,
    KE_CloseReset, KE_Other,
    kDiagCount
};
constexpr unsigned kNoSlot = ~0u;
volatile LONG64 g_diag[kDiagCount];

struct RootShadow {                   // last value per root parameter (graphics and compute kept apart)
    uint64_t valid, a[64], b[64];
};

struct D3D12Ctx {
    void*  vt[kMaxVtSlots];            // MUST be first
    void** origVt;
    ID3D12GraphicsCommandList* list;

    FastStateBlock blk;
    ID3D12CommandSignature* pendSig;   // signature of the pending merged ExecuteIndirect
    Stats stats;
    bool  passthrough;

    ID3D12PipelineState* pso;      bool psoValid;
    ID3D12RootSignature* gRoot;    bool gRootValid;
    ID3D12RootSignature* cRoot;    bool cRootValid;      // compute root signature (tracked for BindDedup)
    D3D12_PRIMITIVE_TOPOLOGY topo;                 // 0 = unknown / undefined
    UINT drawStartInstance;                        // pending DrawIndexedInstanced (rest lives in blk)

    uint32_t diag[kDiagCount];
    RootShadow rootG, rootC;
    bool ibKnown, ibNull; D3D12_INDEX_BUFFER_VIEW ib;
    uint32_t vbValid; D3D12_VERTEX_BUFFER_VIEW vb[16];
    bool heapKnown; UINT heapNum; ID3D12DescriptorHeap* heaps[2];

    void Flush(unsigned slot = kNoSlot);
    void Publish();
    void Count(unsigned k) { if (g_cfg.d3d12Diag) diag[k]++; }
    void ForgetArgs()  { rootG.valid = rootC.valid = 0; ibKnown = false; vbValid = 0; }   // root arguments + IA buffers
    void ForgetBinds() { ForgetArgs(); heapKnown = false; }
    void InvalidateAll() { psoValid = false; gRootValid = false; cRootValid = false; topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED; ForgetBinds(); }
};
static_assert(offsetof(D3D12Ctx, vt) == 0, "vt must be first");
inline void FlushFor(D3D12Ctx* c, unsigned slot) { c->Flush(slot); }

struct D3D12DevCtx {
    void*  vt[kMaxVtSlots];
    void** origVt;
    ID3D12Device* dev;
    ID3D12CommandSignature* sigDraw;      // Sig_Draw        (16-byte stride)
    ID3D12CommandSignature* sigIndexed;   // Sig_DrawIndexed (20-byte stride)
    volatile LONG skipQueueHook;          // set while we create our own throw-away queue
};

Pool<D3D12Ctx, 128>   g_lists;
Pool<D3D12DevCtx, 4>  g_devs;

// ---- global (cross-thread) stats, published on Close/Reset, logged from Present ----
volatile LONG64 g_in, g_sub, g_drop, g_fl;
uint64_t g_frame, g_lastFrame, g_lastTick;

void D3D12Ctx::Publish() {
    if (stats.incoming)      InterlockedExchangeAdd64(&g_in,   (LONG64)stats.incoming);
    if (stats.submitted)     InterlockedExchangeAdd64(&g_sub,  (LONG64)stats.submitted);
    if (stats.droppedStates) InterlockedExchangeAdd64(&g_drop, (LONG64)stats.droppedStates);
    if (stats.flushes)       InterlockedExchangeAdd64(&g_fl,   (LONG64)stats.flushes);
    if (g_cfg.d3d12Diag)
        for (unsigned i = 0; i < kDiagCount; ++i)
            if (diag[i]) { InterlockedExchangeAdd64(&g_diag[i], diag[i]); diag[i] = 0; }
    memset(&stats, 0, sizeof(stats));
}

// ---- command-signature registry: which signatures are plain DRAW / DRAW_INDEXED ----
struct SigEntry { ID3D12CommandSignature* sig; ID3D12Device* dev; uint32_t kind; };   // kind 1 = draw, 2 = indexed
constexpr LONG kMaxSigs = 64;
SigEntry      g_sigs[kMaxSigs];
volatile LONG g_sigCount;

void RegisterSig(ID3D12Device* dev, ID3D12CommandSignature* sig, uint32_t kind) {
    const LONG i = InterlockedIncrement(&g_sigCount) - 1;
    if (i >= kMaxSigs) return;
    sig->AddRef();            // pin: guarantees the address cannot be recycled for a different signature
    g_sigs[i].dev = dev; g_sigs[i].kind = kind;
    MemoryBarrier();
    g_sigs[i].sig = sig;
}
uint32_t LookupSig(ID3D12CommandSignature* sig) {
    LONG n = g_sigCount; if (n > kMaxSigs) n = kMaxSigs;
    for (LONG i = 0; i < n; ++i) if (g_sigs[i].sig == sig) return g_sigs[i].kind;
    return 0;
}
void ReleaseSigsFor(ID3D12Device* dev) {
    LONG n = g_sigCount; if (n > kMaxSigs) n = kMaxSigs;
    for (LONG i = 0; i < n; ++i)
        if (g_sigs[i].sig && g_sigs[i].dev == dev) { ID3D12CommandSignature* s = g_sigs[i].sig; g_sigs[i].sig = nullptr; s->Release(); }
}

#define O12(c, Slot, Name, ...) \
    (reinterpret_cast<PmfFn<decltype(&ID3D12GraphicsCommandList::Name)>::type>((c)->origVt[Slot]))((c)->list, __VA_ARGS__)
#define CTX12() D3D12Ctx* c = FromSelf<D3D12Ctx>(self)

unsigned CauseOf(unsigned slot) {
    switch (slot) {
    case S_DrawInstanced: case S_DrawIndexedInstanced: case S_ExecuteIndirect: return K_Draw;
    case S_SetPipelineState: return K_PSO;
    case S_SetGraphicsRootSignature: case S_SetComputeRootSignature: return K_RootSig;
    case S_SetDescriptorHeaps: return K_Heaps;
    case S_IASetIndexBuffer: case S_IASetVertexBuffers: case S_IASetPrimitiveTopology: return K_IA;
    case S_OMSetRenderTargets: case S_RSSetViewports: case S_RSSetScissorRects: case S_OMSetBlendFactor:
    case S_OMSetStencilRef: case S_SOSetTargets: case S_ClearDSV: case S_ClearRTV: case S_ClearUAVUint:
    case S_ClearUAVFloat: return K_Target;
    case S_ResourceBarrier: return K_Barrier;
    case S_CopyBufferRegion: case S_CopyTextureRegion: case S_CopyResource: case S_CopyTiles: case S_ResolveSubresource:
    case S_DiscardResource: case S_BeginQuery: case S_EndQuery: case S_ResolveQueryData: case S_SetPredication: return K_Copy;
    case S_Dispatch: return K_Dispatch;
    case S_Close: case S_Reset: case S_ClearState: case S_ExecuteBundle: return K_CloseReset;
    default:
        return (slot >= S_SetComputeRootDescriptorTable && slot <= S_SetGraphicsRootUAV) ? (unsigned)K_RootArgs : (unsigned)K_Other;
    }
}

// Same causes as CauseOf, for a pending ExecuteIndirect batch: "draw" is split into "the next EI did not merge" and "another draw".
unsigned CauseOfEI(unsigned slot) {
    if (slot == S_ExecuteIndirect) return KE_NextEI;
    const unsigned k = CauseOf(slot);
    return k == K_Draw ? (unsigned)KE_OtherDraw : (unsigned)(KE_PSO + (k - K_PSO));   // KE_PSO.. mirror K_PSO.. in the same order
}

void D3D12Ctx::Flush(unsigned slot) {
    const BatchType t = blk.batchType;
    if (t == BatchType::None) return;
    if (g_cfg.d3d12Diag) diag[slot == kNoSlot ? (unsigned)K_Other : CauseOf(slot)]++;
    if (g_cfg.d3d12Diag && (t == BatchType::D3D12_Indirect || t == BatchType::D3D12_IndirectIndexed))
        diag[slot == kNoSlot ? (unsigned)KE_Other : CauseOfEI(slot)]++;
    blk.batchType = BatchType::None;
    if (!blk.accumulatedCount) return;
    stats.flushes++; stats.submitted++;
    if (t == BatchType::D3D12_DrawIndexed) {
        O12(this, S_DrawIndexedInstanced, DrawIndexedInstanced, blk.accumulatedCount, 1u, (UINT)blk.baseOffset,
            blk.baseVertex, drawStartInstance);
        blk.accumulatedCount = 0;
        return;
    }
    O12(this, S_ExecuteIndirect, ExecuteIndirect, pendSig, blk.accumulatedCount,
        reinterpret_cast<ID3D12Resource*>(blk.pActiveBuffer), blk.baseOffset, nullptr, (UINT64)0);
    blk.accumulatedCount = 0;
}

bool AllowedRiid(REFIID r) {   // anything newer exposes commands we don't intercept
    return IsEqualIID(r, __uuidof(IUnknown)) || IsEqualIID(r, __uuidof(ID3D12Object)) ||
           IsEqualIID(r, __uuidof(ID3D12DeviceChild)) || IsEqualIID(r, __uuidof(ID3D12CommandList)) ||
           IsEqualIID(r, __uuidof(ID3D12GraphicsCommandList));
}

// Public newer command-list interfaces: their extra methods record commands we do not intercept, so a list that is asked
// for one must always be passed through.
bool IsKnownNewerListIid(REFIID r) {
#define FB_NEWER(N) if (IsEqualIID(r, __uuidof(ID3D12GraphicsCommandList##N))) return true
#ifdef __ID3D12GraphicsCommandList1_INTERFACE_DEFINED__
    FB_NEWER(1);
#endif
#ifdef __ID3D12GraphicsCommandList2_INTERFACE_DEFINED__
    FB_NEWER(2);
#endif
#ifdef __ID3D12GraphicsCommandList3_INTERFACE_DEFINED__
    FB_NEWER(3);
#endif
#ifdef __ID3D12GraphicsCommandList4_INTERFACE_DEFINED__
    FB_NEWER(4);
#endif
#ifdef __ID3D12GraphicsCommandList5_INTERFACE_DEFINED__
    FB_NEWER(5);
#endif
#ifdef __ID3D12GraphicsCommandList6_INTERFACE_DEFINED__
    FB_NEWER(6);
#endif
#ifdef __ID3D12GraphicsCommandList7_INTERFACE_DEFINED__
    FB_NEWER(7);
#endif
#ifdef __ID3D12GraphicsCommandList8_INTERFACE_DEFINED__
    FB_NEWER(8);
#endif
#ifdef __ID3D12GraphicsCommandList9_INTERFACE_DEFINED__
    FB_NEWER(9);
#endif
#ifdef __ID3D12GraphicsCommandList10_INTERFACE_DEFINED__
    FB_NEWER(10);
#endif
#undef FB_NEWER
    return false;
}

// ---------------- hooks: command list ----------------
void STDMETHODCALLTYPE H_SetPipelineState(ID3D12GraphicsCommandList* self, ID3D12PipelineState* p) {
    CTX12();
    FB_ONCE("first hooked SetPipelineState call observed (list vtable hook is live)");
    if (!c->passthrough && c->psoValid && c->pso == p) { c->stats.droppedStates++; return; }
    c->Flush(S_SetPipelineState);
    O12(c, S_SetPipelineState, SetPipelineState, p);
    c->pso = p; c->psoValid = true;
}

void STDMETHODCALLTYPE H_SetGraphicsRootSignature(ID3D12GraphicsCommandList* self, ID3D12RootSignature* r) {
    CTX12();
    FB_ONCE("first hooked SetGraphicsRootSignature call observed");
    if (!c->passthrough && c->gRootValid && c->gRoot == r) { c->stats.droppedStates++; return; }
    c->Flush(S_SetGraphicsRootSignature);
    O12(c, S_SetGraphicsRootSignature, SetGraphicsRootSignature, r);
    c->rootG.valid = 0;
    c->gRoot = r; c->gRootValid = true;
}

void STDMETHODCALLTYPE H_ExecuteIndirect(ID3D12GraphicsCommandList* self, ID3D12CommandSignature* sig, UINT maxCount,
        ID3D12Resource* argBuf, UINT64 argOff, ID3D12Resource* countBuf, UINT64 countOff) {
    CTX12();
    FB_ONCE("first hooked ExecuteIndirect call observed");
    c->stats.incoming++;
    const uint32_t kind = c->passthrough ? 0 : LookupSig(sig);
    if (c->passthrough) c->Count(C_OnPassthrough);
    c->Count(kind && !countBuf && maxCount && argBuf ? C_EiPlain : C_EiOther);
    if (!kind || countBuf || !maxCount || !argBuf) {
        c->Flush(S_ExecuteIndirect); c->stats.submitted++;
        O12(c, S_ExecuteIndirect, ExecuteIndirect, sig, maxCount, argBuf, argOff, countBuf, countOff);
        if (!kind) c->ForgetArgs();   // an unknown command signature may rebind root arguments / buffers: undefined afterwards
        return;
    }
    const uint32_t stride = kind == 1 ? 16u : 20u;
    const BatchType bt = kind == 1 ? BatchType::D3D12_Indirect : BatchType::D3D12_IndirectIndexed;
    FastStateBlock& b = c->blk;
    if (b.batchType == bt && c->pendSig == sig && b.pActiveBuffer == reinterpret_cast<uintptr_t>(argBuf) &&
        argOff == b.baseOffset + (uint64_t)b.accumulatedCount * stride) {
        b.accumulatedCount += maxCount;         // tightly packed -> one bigger ExecuteIndirect
        c->Count(M_Ei);
        return;
    }
    if (g_cfg.d3d12Diag) {       // why did this plain call not extend the pending batch? (evaluated before Flush clears it)
        if (b.batchType == BatchType::None)        c->diag[E_NoPending]++;      // something already ended the previous batch
        else if (b.batchType != bt)                c->diag[E_OtherPending]++;   // a draw / other EI kind is pending
        else if (c->pendSig != sig)                c->diag[E_SigDiff]++;
        else if (b.pActiveBuffer != reinterpret_cast<uintptr_t>(argBuf)) c->diag[E_BufDiff]++;
        else {
            const uint64_t expect = b.baseOffset + (uint64_t)b.accumulatedCount * stride;
            if (argOff < expect)                   c->diag[E_Backward]++;
            else if (argOff - expect <= 256)       c->diag[E_GapNear]++;        // e.g. a per-draw header between structs
            else                                   c->diag[E_GapFar]++;
        }
    }
    c->Flush(S_ExecuteIndirect);
    b.batchType = bt; b.stride = stride; b.pActiveBuffer = reinterpret_cast<uintptr_t>(argBuf);
    b.baseOffset = argOff; b.accumulatedCount = maxCount; b.dirtyFlags = 0;
    c->pendSig = sig;
}

// Vertices per primitive for list topologies; 0 = strip or unknown (never merged).
uint32_t VPP12(D3D12_PRIMITIVE_TOPOLOGY t) {
    switch ((unsigned)t) {
    case 1: return 1;  case 2: return 2;  case 4: return 3;  case 10: return 4;  case 12: return 6;
    default: return ((unsigned)t >= 33 && (unsigned)t <= 64) ? (unsigned)t - 32 : 0;      // patch lists
    }
}

void STDMETHODCALLTYPE H_IASetPrimitiveTopology(ID3D12GraphicsCommandList* self, D3D12_PRIMITIVE_TOPOLOGY t) {
    CTX12();
    if (!c->passthrough && c->topo && c->topo == t) { c->stats.droppedStates++; return; }
    c->Flush(S_IASetPrimitiveTopology);
    O12(c, S_IASetPrimitiveTopology, IASetPrimitiveTopology, t);
    c->topo = t;
}

// Merges only single-instance draws over contiguous indices of a list topology. Every other recorded command flushes
// first, so nothing can change between the merged draws. Instance ranges are NOT merged (SV_InstanceID).
void STDMETHODCALLTYPE H_DrawIndexedInstanced(ID3D12GraphicsCommandList* self, UINT count, UINT instances, UINT start,
        INT baseVertex, UINT startInstance) {
    CTX12();
    c->stats.incoming++;
    const uint32_t vpp = VPP12(c->topo);
    if (c->passthrough) c->Count(C_OnPassthrough);
    c->Count(instances != 1 ? C_DiiMulti : (vpp && count && (count % vpp) == 0) ? C_DiiMergeable : C_DiiOtherTopo);
    if (c->passthrough || !g_cfg.d3d12MergeDraws || instances != 1 || !vpp || !count || (count % vpp) != 0) {
        c->Flush(S_DrawIndexedInstanced); c->stats.submitted++;
        O12(c, S_DrawIndexedInstanced, DrawIndexedInstanced, count, instances, start, baseVertex, startInstance);
        return;
    }
    FastStateBlock& b = c->blk;
    if (b.batchType == BatchType::D3D12_DrawIndexed && b.baseVertex == baseVertex && c->drawStartInstance == startInstance &&
        (uint64_t)start == b.baseOffset + b.accumulatedCount && count <= UINT32_MAX - b.accumulatedCount) {
        b.accumulatedCount += count;
        c->Count(M_Dii);
        return;
    }
    c->Flush(S_DrawIndexedInstanced);
    b.batchType = BatchType::D3D12_DrawIndexed; b.baseOffset = start; b.baseVertex = baseVertex;
    b.accumulatedCount = count; b.dirtyFlags = 0;
    c->drawStartInstance = startInstance;
}

// The D3D12 runtime rewrites a list's vtable pointer back to its own table when the list is Reset (logs from Wild Hearts
// and Atelier Yumia: every list lost our table at its first Reset). Put ours back when that happened; if some third party
// installed a table of its own, leave it alone.
inline void Reassert(D3D12Ctx* c, void* list) {
    void*** pv = reinterpret_cast<void***>(list);
    if (*pv == c->origVt) *pv = c->vt;
}

void STDMETHODCALLTYPE H_DrawInstanced(ID3D12GraphicsCommandList* self, UINT vc, UINT ic, UINT sv, UINT si) {
    CTX12();
    c->Flush(S_DrawInstanced);
    c->stats.incoming++; c->stats.submitted++;
    if (g_cfg.d3d12Diag) { c->diag[C_DrawInstanced]++; if (c->passthrough) c->diag[C_OnPassthrough]++; }
    O12(c, S_DrawInstanced, DrawInstanced, vc, ic, sv, si);
}

// ---------------- diagnostics hooks (installed only with Diagnostics=1; they count, then behave like the flush thunks) ----
void STDMETHODCALLTYPE H_DiagDispatch(ID3D12GraphicsCommandList* self, UINT x, UINT y, UINT z) {
    CTX12();
    c->Flush(S_Dispatch); c->diag[C_Dispatch]++;
    O12(c, S_Dispatch, Dispatch, x, y, z);
}

void STDMETHODCALLTYPE H_DiagIB(ID3D12GraphicsCommandList* self, const D3D12_INDEX_BUFFER_VIEW* v) {
    CTX12();
    c->diag[B_IB]++;
    const bool same = c->ibKnown && ((!v && c->ibNull) || (v && !c->ibNull && memcmp(v, &c->ib, sizeof(*v)) == 0));
    if (same) { c->diag[B_IBSame]++; if (c->blk.batchType != BatchType::None) c->diag[B_IBSameBroke]++; }
    c->Flush(S_IASetIndexBuffer);
    O12(c, S_IASetIndexBuffer, IASetIndexBuffer, v);
    c->ibKnown = true; c->ibNull = !v; if (v) c->ib = *v;
}

void STDMETHODCALLTYPE H_DiagVB(ID3D12GraphicsCommandList* self, UINT start, UINT num, const D3D12_VERTEX_BUFFER_VIEW* v) {
    CTX12();
    c->diag[B_VB]++;
    const bool ok = v && num && start < 16 && num <= 16 - start;
    const uint32_t mask = ok ? ((1u << num) - 1u) << start : 0u;
    const bool same = ok && (c->vbValid & mask) == mask && memcmp(c->vb + start, v, num * sizeof(*v)) == 0;
    if (same) { c->diag[B_VBSame]++; if (c->blk.batchType != BatchType::None) c->diag[B_VBSameBroke]++; }
    c->Flush(S_IASetVertexBuffers);
    O12(c, S_IASetVertexBuffers, IASetVertexBuffers, start, num, v);
    if (ok) { memcpy(c->vb + start, v, num * sizeof(*v)); c->vbValid |= mask; }
    else for (UINT s = start; s < 16 && s - start < num; ++s) c->vbValid &= ~(1u << s);
}

// ---------------- bind hooks: descriptor heaps, compute root signature, root tables / CBV / SRV / UAV ----------------
// Installed with BindDedup=1 or Diagnostics=1. They always track what is bound (and count, with Diagnostics=1); with
// BindDedup=1 they also drop a call that repeats exactly what is already bound, WITHOUT flushing the pending batch.
// A drop is only valid while nothing can have changed the binding behind our back, so every path that can do that
// forgets the shadow: a root signature change, a descriptor heap change, Reset / ClearState / ExecuteBundle, and
// ExecuteIndirect with a command signature we do not know. Pass-through lists never drop anything.
inline bool CanDrop(const D3D12Ctx* c) { return g_cfg.d3d12BindDedup && !c->passthrough; }

void STDMETHODCALLTYPE H_SetDescriptorHeaps(ID3D12GraphicsCommandList* self, UINT n, ID3D12DescriptorHeap* const* pp) {
    CTX12();
    c->Count(B_Heap);
    const bool ok = pp && n && n <= 2;
    const bool same = ok && c->heapKnown && c->heapNum == n && memcmp(c->heaps, pp, n * sizeof(pp[0])) == 0;
    if (same) {
        c->Count(B_HeapSame);
        if (c->blk.batchType != BatchType::None) c->Count(B_HeapSameBroke);
        if (CanDrop(c)) { c->stats.droppedStates++; c->Count(B_HeapDropped); return; }
    }
    c->Flush(S_SetDescriptorHeaps);
    O12(c, S_SetDescriptorHeaps, SetDescriptorHeaps, n, pp);
    if (ok) { c->heapKnown = true; c->heapNum = n; memcpy(c->heaps, pp, n * sizeof(pp[0])); } else c->heapKnown = false;
    if (!same) c->rootG.valid = c->rootC.valid = 0;        // conservative: tables may point into the old heap
}

void STDMETHODCALLTYPE H_SetComputeRootSignature(ID3D12GraphicsCommandList* self, ID3D12RootSignature* r) {
    CTX12();
    if (CanDrop(c) && c->cRootValid && c->cRoot == r) { c->stats.droppedStates++; return; }
    c->Flush(S_SetComputeRootSignature);
    O12(c, S_SetComputeRootSignature, SetComputeRootSignature, r);
    c->rootC.valid = 0;                                    // root arguments are undefined after a root signature change
    c->cRoot = r; c->cRootValid = true;
}

// Records the value now bound at a root parameter and says whether it repeats the previous one.
// (Approximate for 32-bit constants: compared per parameter index. Constants are never dropped, only counted.)
bool RootCheck(D3D12Ctx* c, bool compute, UINT idx, uint64_t a, uint64_t b) {
    RootShadow& s = compute ? c->rootC : c->rootG;
    c->Count(B_Root);
    if (idx >= 64) return false;
    const uint64_t bit = 1ull << idx;
    const bool same = (s.valid & bit) && s.a[idx] == a && s.b[idx] == b;
    if (same) {
        c->Count(B_RootSame);
        if (c->blk.batchType != BatchType::None) c->Count(B_RootSameBroke);
    }
    s.a[idx] = a; s.b[idx] = b; s.valid |= bit;
    return same;
}

template <unsigned Slot, bool Compute>
void STDMETHODCALLTYPE H_RootTable(ID3D12GraphicsCommandList* self, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    CTX12();
    if (RootCheck(c, Compute, i, h.ptr, 1) && CanDrop(c)) { c->stats.droppedStates++; c->Count(B_RootDropped); return; }
    c->Flush(Slot);
    reinterpret_cast<void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>(c->origVt[Slot])(c->list, i, h);
}
template <unsigned Slot, bool Compute, unsigned Tag>
void STDMETHODCALLTYPE H_RootView(ID3D12GraphicsCommandList* self, UINT i, D3D12_GPU_VIRTUAL_ADDRESS va) {
    CTX12();
    if (RootCheck(c, Compute, i, va, Tag) && CanDrop(c)) { c->stats.droppedStates++; c->Count(B_RootDropped); return; }
    c->Flush(Slot);
    reinterpret_cast<void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(c->origVt[Slot])(c->list, i, va);
}

void InstallBindHooks(D3D12Ctx* c) {
    c->vt[S_SetDescriptorHeaps]      = reinterpret_cast<void*>(&H_SetDescriptorHeaps);
    c->vt[S_SetComputeRootSignature] = reinterpret_cast<void*>(&H_SetComputeRootSignature);
#define RT(Slot, Cmp) c->vt[Slot] = reinterpret_cast<void*>(&H_RootTable<Slot, Cmp>)
#define RV(Slot, Cmp, Tag) c->vt[Slot] = reinterpret_cast<void*>(&H_RootView<Slot, Cmp, Tag>)
    RT(S_SetGraphicsRootDescriptorTable, false); RT(S_SetComputeRootDescriptorTable, true);
    RV(S_SetGraphicsRootCBV, false, 2);          RV(S_SetComputeRootCBV, true, 2);
    RV(S_SetGraphicsRootSRV, false, 3);          RV(S_SetComputeRootSRV, true, 3);
    RV(S_SetGraphicsRootUAV, false, 4);          RV(S_SetComputeRootUAV, true, 4);
#undef RT
#undef RV
}

template <unsigned Slot, bool Compute>
void STDMETHODCALLTYPE H_DiagConst1(ID3D12GraphicsCommandList* self, UINT i, UINT value, UINT off) {
    CTX12();
    RootCheck(c, Compute, i, value, 5ull | ((uint64_t)off << 32));
    c->Flush(Slot);
    reinterpret_cast<void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT)>(c->origVt[Slot])(c->list, i, value, off);
}
template <unsigned Slot, bool Compute>
void STDMETHODCALLTYPE H_DiagConstN(ID3D12GraphicsCommandList* self, UINT i, UINT n, const void* data, UINT off) {
    CTX12();
    uint64_t h = 0x9E3779B97F4A7C15ull;
    if (data) for (UINT k = 0; k < n && k < 64; ++k) h = HashCombine(h, static_cast<const uint32_t*>(data)[k]);
    RootCheck(c, Compute, i, h, 6ull | ((uint64_t)n << 8) | ((uint64_t)off << 32));
    c->Flush(Slot);
    reinterpret_cast<void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT)>(c->origVt[Slot])(c->list, i, n, data, off);
}

void InstallDiagHooks(D3D12Ctx* c) {      // counting-only hooks (bind hooks are installed by InstallBindHooks)
    c->vt[S_Dispatch]               = reinterpret_cast<void*>(&H_DiagDispatch);
    c->vt[S_IASetIndexBuffer]       = reinterpret_cast<void*>(&H_DiagIB);
    c->vt[S_IASetVertexBuffers]     = reinterpret_cast<void*>(&H_DiagVB);
#define D1(Slot, Cmp) c->vt[Slot] = reinterpret_cast<void*>(&H_DiagConst1<Slot, Cmp>)
#define DN(Slot, Cmp) c->vt[Slot] = reinterpret_cast<void*>(&H_DiagConstN<Slot, Cmp>)
    D1(S_SetGraphicsRoot32BitConstant, false);   D1(S_SetComputeRoot32BitConstant, true);
    DN(S_SetGraphicsRoot32BitConstants, false);  DN(S_SetComputeRoot32BitConstants, true);
#undef D1
#undef DN
}

HRESULT STDMETHODCALLTYPE H_Close(ID3D12GraphicsCommandList* self) {
    CTX12();
    FB_ONCE("first hooked Close call observed");
    c->Count(L_Close);
    c->Flush(S_Close);
    c->Publish();
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&ID3D12GraphicsCommandList::Close)>::type>(c->origVt[S_Close])(self);
    Reassert(c, self);
    return hr;
}

HRESULT STDMETHODCALLTYPE H_Reset(ID3D12GraphicsCommandList* self, ID3D12CommandAllocator* a, ID3D12PipelineState* init) {
    CTX12();
    FB_ONCE("first hooked Reset call observed");
    c->Count(L_Reset);
    c->Flush(S_Reset);
    c->Publish();
    const HRESULT hr = O12(c, S_Reset, Reset, a, init);
    Reassert(c, self);
    c->InvalidateAll();
    if (SUCCEEDED(hr) && init) { c->pso = init; c->psoValid = true; }
    return hr;
}

void STDMETHODCALLTYPE H_ClearState(ID3D12GraphicsCommandList* self, ID3D12PipelineState* init) {
    CTX12();
    c->Flush(S_ClearState);
    O12(c, S_ClearState, ClearState, init);
    Reassert(c, self);
    c->InvalidateAll();
    if (init) { c->pso = init; c->psoValid = true; }
}

void STDMETHODCALLTYPE H_ExecuteBundle(ID3D12GraphicsCommandList* self, ID3D12GraphicsCommandList* bundle) {
    CTX12();
    c->Count(L_Bundle);
    c->Flush(S_ExecuteBundle);
    O12(c, S_ExecuteBundle, ExecuteBundle, bundle);
    c->InvalidateAll();                          // bundle may change PSO / root signature of the parent list
}

// Logs each distinct interface once: who asked, and whether the object granted it.
void NoteInterfaceQuery(REFIID riid, HRESULT hr, void* caller) {
    static GUID seen[16];
    static volatile LONG count = 0;
    const LONG n = count < 16 ? count : 16;
    for (LONG i = 0; i < n; ++i) if (IsEqualGUID(seen[i], riid)) return;
    const LONG slot = InterlockedIncrement(&count) - 1;
    if (slot >= 16) return;
    seen[slot] = riid;
    char m[200];
    snprintf(m, sizeof(m), "D3D12 command list QueryInterface | result 0x%08lX | %s | public newer list interface: %s",
             (unsigned long)hr, SUCCEEDED(hr) ? "GRANTED -> this list switched to pass-through" : "refused -> list stays hooked",
             IsKnownNewerListIid(riid) ? "yes" : "no");
    LogGuid(m, riid);
    LogModuleOf("  caller", caller);
}

// Only a query that SUCCEEDS hands out an object whose methods bypass our hooks. A refused probe (E_NOINTERFACE, the usual
// outcome for private or vendor IIDs) changes nothing, so the list keeps being optimised.
HRESULT STDMETHODCALLTYPE H_QueryInterface(ID3D12GraphicsCommandList* self, REFIID riid, void** pp) {
    CTX12();
    if (AllowedRiid(riid) || c->passthrough)
        return reinterpret_cast<QIFn>(c->origVt[S_QI])(self, riid, pp);
    void* const caller = FB_RETURN_ADDRESS();
    c->Flush();                                   // whatever is pending must be emitted before such an object can be used
    const HRESULT hr = reinterpret_cast<QIFn>(c->origVt[S_QI])(self, riid, pp);
    if (SUCCEEDED(hr)) {
        c->passthrough = true;
        InterlockedIncrement(&g_passthroughLists);
    }
    NoteInterfaceQuery(riid, hr, caller);
    return hr;
}

ULONG STDMETHODCALLTYPE H_ListRelease(ID3D12GraphicsCommandList* self) {
    CTX12();
    typedef ULONG (STDMETHODCALLTYPE* Fn)(ID3D12GraphicsCommandList*);
    Fn rel = reinterpret_cast<Fn>(c->origVt[S_Release]);
    D3D12Ctx* cc = c;
    const ULONG r = rel(self);
    if (r == 0) { cc->Publish(); g_lists.Free(cc); }
    return r;
}

bool HookList(ID3D12GraphicsCommandList* l, ID3D12PipelineState* initial) {
    if (g_lists.Find(*reinterpret_cast<void**>(l))) return true;
    D3D12Ctx* c = g_lists.Alloc();
    if (!c) return false;
    c->list = l;
    if (CloneVtable(l, c->vt, &c->origVt, kMaxVtSlots) < 60) { g_lists.Free(c); return false; }
    c->pso = initial; c->psoValid = initial != nullptr;
    c->topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;

    c->vt[S_QI]                 = reinterpret_cast<void*>(&H_QueryInterface);
    c->vt[S_Release]            = reinterpret_cast<void*>(&H_ListRelease);
    c->vt[S_Close]              = reinterpret_cast<void*>(&H_Close);
    c->vt[S_Reset]              = reinterpret_cast<void*>(&H_Reset);
    c->vt[S_ClearState]         = reinterpret_cast<void*>(&H_ClearState);
    c->vt[S_ExecuteBundle]      = reinterpret_cast<void*>(&H_ExecuteBundle);
    c->vt[S_SetPipelineState]   = reinterpret_cast<void*>(&H_SetPipelineState);
    c->vt[S_SetGraphicsRootSignature] = reinterpret_cast<void*>(&H_SetGraphicsRootSignature);
    c->vt[S_ExecuteIndirect]    = reinterpret_cast<void*>(&H_ExecuteIndirect);

#define F12(Slot, Name) FB_PATCH_FLUSH(D3D12Ctx, c, Slot, ID3D12GraphicsCommandList, Name)
    c->vt[S_DrawInstanced] = reinterpret_cast<void*>(&H_DrawInstanced);
    c->vt[S_DrawIndexedInstanced] = reinterpret_cast<void*>(&H_DrawIndexedInstanced);
    F12(S_Dispatch, Dispatch);                       F12(S_CopyBufferRegion, CopyBufferRegion);
    F12(S_CopyTextureRegion, CopyTextureRegion);     F12(S_CopyResource, CopyResource);
    F12(S_CopyTiles, CopyTiles);                     F12(S_ResolveSubresource, ResolveSubresource);
    c->vt[S_IASetPrimitiveTopology] = reinterpret_cast<void*>(&H_IASetPrimitiveTopology);
    F12(S_RSSetViewports, RSSetViewports);           F12(S_RSSetScissorRects, RSSetScissorRects);
    F12(S_OMSetBlendFactor, OMSetBlendFactor);       F12(S_OMSetStencilRef, OMSetStencilRef);
    F12(S_ResourceBarrier, ResourceBarrier);         F12(S_SetDescriptorHeaps, SetDescriptorHeaps);
    F12(S_SetComputeRootSignature, SetComputeRootSignature);
    F12(S_SetComputeRootDescriptorTable, SetComputeRootDescriptorTable);
    F12(S_SetGraphicsRootDescriptorTable, SetGraphicsRootDescriptorTable);
    F12(S_SetComputeRoot32BitConstant, SetComputeRoot32BitConstant);
    F12(S_SetGraphicsRoot32BitConstant, SetGraphicsRoot32BitConstant);
    F12(S_SetComputeRoot32BitConstants, SetComputeRoot32BitConstants);
    F12(S_SetGraphicsRoot32BitConstants, SetGraphicsRoot32BitConstants);
    F12(S_SetComputeRootCBV, SetComputeRootConstantBufferView);
    F12(S_SetGraphicsRootCBV, SetGraphicsRootConstantBufferView);
    F12(S_SetComputeRootSRV, SetComputeRootShaderResourceView);
    F12(S_SetGraphicsRootSRV, SetGraphicsRootShaderResourceView);
    F12(S_SetComputeRootUAV, SetComputeRootUnorderedAccessView);
    F12(S_SetGraphicsRootUAV, SetGraphicsRootUnorderedAccessView);
    F12(S_IASetIndexBuffer, IASetIndexBuffer);       F12(S_IASetVertexBuffers, IASetVertexBuffers);
    F12(S_SOSetTargets, SOSetTargets);               F12(S_OMSetRenderTargets, OMSetRenderTargets);
    F12(S_ClearDSV, ClearDepthStencilView);          F12(S_ClearRTV, ClearRenderTargetView);
    F12(S_ClearUAVUint, ClearUnorderedAccessViewUint);
    F12(S_ClearUAVFloat, ClearUnorderedAccessViewFloat);
    F12(S_DiscardResource, DiscardResource);         F12(S_BeginQuery, BeginQuery);
    F12(S_EndQuery, EndQuery);                       F12(S_ResolveQueryData, ResolveQueryData);
    F12(S_SetPredication, SetPredication);
#undef F12
    if (g_cfg.d3d12BindDedup || g_cfg.d3d12Diag) InstallBindHooks(c);
    if (g_cfg.d3d12Diag) InstallDiagHooks(c);

    *reinterpret_cast<void***>(l) = c->vt;
    static volatile LONG announced = 0;
    if (InterlockedCompareExchange(&announced, 1, 0) == 0) {
        LogBanner("D3D12");
        LogHook("ID3D12GraphicsCommandList::ExecuteIndirect", c->origVt[S_ExecuteIndirect]);
    }
    return true;
}

// ---------------- hooks: device ----------------
HRESULT STDMETHODCALLTYPE H_CreateCommandList(ID3D12Device* self, UINT node, D3D12_COMMAND_LIST_TYPE type,
        ID3D12CommandAllocator* alloc, ID3D12PipelineState* init, REFIID riid, void** pp) {
    D3D12DevCtx* d = FromSelf<D3D12DevCtx>(self);
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&ID3D12Device::CreateCommandList)>::type>(d->origVt[D_CreateCommandList])(
        self, node, type, alloc, init, riid, pp);
    if (SUCCEEDED(hr) && (unsigned)type < 8) InterlockedIncrement(&g_types[(unsigned)type]);
    if (SUCCEEDED(hr) && pp && *pp && type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (AllowedRiid(riid)) { if (HookList(static_cast<ID3D12GraphicsCommandList*>(*pp), init)) InterlockedIncrement(&g_hookedLists); }
        else InterlockedIncrement(&g_skippedLists);
    }
    return hr;
}

// ID3D12Device4::CreateCommandList1 creates a list that starts CLOSED; engines using DLSS/DXR-era code paths
// often use it, and it bypasses CreateCommandList.
HRESULT STDMETHODCALLTYPE H_CreateCommandList1(ID3D12Device4* self, UINT node, D3D12_COMMAND_LIST_TYPE type,
        D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, void** pp) {
    D3D12DevCtx* d = FromSelf<D3D12DevCtx>(self);
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&ID3D12Device4::CreateCommandList1)>::type>(d->origVt[D_CreateCommandList1])(
        self, node, type, flags, riid, pp);
    if (SUCCEEDED(hr) && (unsigned)type < 8) InterlockedIncrement(&g_types[(unsigned)type]);
    if (SUCCEEDED(hr) && pp && *pp && type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (AllowedRiid(riid)) { if (HookList(static_cast<ID3D12GraphicsCommandList*>(*pp), nullptr)) InterlockedIncrement(&g_hookedLists); }
        else InterlockedIncrement(&g_skippedLists);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE H_CreateCommandSignature(ID3D12Device* self, const D3D12_COMMAND_SIGNATURE_DESC* desc,
        ID3D12RootSignature* root, REFIID riid, void** pp) {
    D3D12DevCtx* d = FromSelf<D3D12DevCtx>(self);
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&ID3D12Device::CreateCommandSignature)>::type>(d->origVt[D_CreateCommandSignature])(
        self, desc, root, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp && desc && !root && desc->NumArgumentDescs == 1 && desc->pArgumentDescs &&
        IsEqualIID(riid, __uuidof(ID3D12CommandSignature))) {
        const D3D12_INDIRECT_ARGUMENT_TYPE t = desc->pArgumentDescs[0].Type;
        if (t == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW && desc->ByteStride == 16)
            RegisterSig(self, static_cast<ID3D12CommandSignature*>(*pp), 1);
        else if (t == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && desc->ByteStride == 20)
            RegisterSig(self, static_cast<ID3D12CommandSignature*>(*pp), 2);
    }
    return hr;
}

// ---------------- ID3D12CommandQueue instrumentation (Diagnostics=1 only) ----------------
// Counts only: nothing is deferred, merged or reordered. It answers "would coalescing ExecuteCommandLists help?":
// how many calls, how many lists per call, CPU time inside the runtime call, how many calls follow another one with no
// Signal / Wait / Present in between (the upper bound of what coalescing could remove), and how close together they are.
struct D3D12QueueCtx {
    void*  vt[kMaxVtSlots];            // MUST be first
    void** origVt;
    ID3D12CommandQueue* q;
    unsigned type;                     // D3D12_COMMAND_LIST_TYPE of the queue
    volatile LONG   sinceSync;         // ExecuteCommandLists calls since the last Signal / Wait / Present on this queue
    volatile LONG64 lastEnd;           // QPC at the end of the previous ExecuteCommandLists
};
static_assert(offsetof(D3D12QueueCtx, vt) == 0, "vt must be first");
Pool<D3D12QueueCtx, 16> g_queues;

struct QueueStats {
    volatile LONG64 calls, lists, ticks, maxTicks, tight, coalescable, signals, waits, hist[5];   // hist: 1 | 2 | 3-4 | 5-8 | 9+ lists per call
};
QueueStats g_qs[8];                    // indexed by D3D12_COMMAND_LIST_TYPE
LONGLONG   g_qpcFreq, g_qTightTicks;   // g_qTightTicks = 200 us

void AtomicMax64(volatile LONG64* p, LONG64 v) {
    LONG64 cur = *p;
    while (v > cur) { const LONG64 prev = InterlockedCompareExchange64(p, v, cur); if (prev == cur) return; cur = prev; }
}

void STDMETHODCALLTYPE H_QExecute(ID3D12CommandQueue* self, UINT n, ID3D12CommandList* const* lists) {
    D3D12QueueCtx* c = FromSelf<D3D12QueueCtx>(self);
    FB_ONCE("first hooked ExecuteCommandLists call observed (queue vtable hook is live)");
    QueueStats& s = g_qs[c->type < 8 ? c->type : 7];
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    reinterpret_cast<void (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(c->origVt[QS_ExecuteCommandLists])(self, n, lists);
    QueryPerformanceCounter(&t1);
    const LONG64 dt = t1.QuadPart - t0.QuadPart;
    const LONG64 prevEnd = InterlockedExchange64(&c->lastEnd, t1.QuadPart);
    InterlockedIncrement64(&s.calls);
    InterlockedExchangeAdd64(&s.lists, (LONG64)n);
    InterlockedExchangeAdd64(&s.ticks, dt);
    AtomicMax64(&s.maxTicks, dt);
    if (n) InterlockedIncrement64(&s.hist[n == 1 ? 0 : n == 2 ? 1 : n <= 4 ? 2 : n <= 8 ? 3 : 4]);
    const LONG64 gap = t0.QuadPart - prevEnd;
    if (prevEnd && gap >= 0 && gap < g_qTightTicks) InterlockedIncrement64(&s.tight);
    if (InterlockedIncrement(&c->sinceSync) > 1) InterlockedIncrement64(&s.coalescable);
}

HRESULT STDMETHODCALLTYPE H_QSignal(ID3D12CommandQueue* self, ID3D12Fence* f, UINT64 v) {
    D3D12QueueCtx* c = FromSelf<D3D12QueueCtx>(self);
    InterlockedExchange(&c->sinceSync, 0);
    InterlockedIncrement64(&g_qs[c->type < 8 ? c->type : 7].signals);
    return reinterpret_cast<HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64)>(c->origVt[QS_Signal])(self, f, v);
}

HRESULT STDMETHODCALLTYPE H_QWait(ID3D12CommandQueue* self, ID3D12Fence* f, UINT64 v) {
    D3D12QueueCtx* c = FromSelf<D3D12QueueCtx>(self);
    InterlockedExchange(&c->sinceSync, 0);
    InterlockedIncrement64(&g_qs[c->type < 8 ? c->type : 7].waits);
    return reinterpret_cast<HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64)>(c->origVt[QS_Wait])(self, f, v);
}

ULONG STDMETHODCALLTYPE H_QRelease(ID3D12CommandQueue* self) {
    D3D12QueueCtx* c = FromSelf<D3D12QueueCtx>(self);
    typedef ULONG (STDMETHODCALLTYPE* Fn)(ID3D12CommandQueue*);
    D3D12QueueCtx* cc = c;
    const ULONG r = reinterpret_cast<Fn>(c->origVt[QS_Release])(self);
    if (r == 0) g_queues.Free(cc);
    return r;
}

void HookQueue(ID3D12CommandQueue* q, unsigned type) {
    if (!q || g_queues.Find(*reinterpret_cast<void**>(q))) return;
    D3D12QueueCtx* c = g_queues.Alloc();
    if (!c) { FB_ONCE("D3D12 queue instrumentation: queue pool exhausted (further queues left unhooked)"); return; }
    c->q = q; c->type = type;
    if (CloneVtable(q, c->vt, &c->origVt, kMaxVtSlots) < 16) { g_queues.Free(c); return; }
    if (!g_qpcFreq) { LARGE_INTEGER f; if (QueryPerformanceFrequency(&f) && f.QuadPart) { g_qpcFreq = f.QuadPart; g_qTightTicks = f.QuadPart / 5000; } }
    c->vt[QS_Release]              = reinterpret_cast<void*>(&H_QRelease);
    c->vt[QS_ExecuteCommandLists]  = reinterpret_cast<void*>(&H_QExecute);
    c->vt[QS_Signal]               = reinterpret_cast<void*>(&H_QSignal);
    c->vt[QS_Wait]                 = reinterpret_cast<void*>(&H_QWait);
    *reinterpret_cast<void***>(q) = c->vt;
    char m[96]; snprintf(m, sizeof(m), "D3D12 command queue instrumented (diagnostics) | type %u", type);
    LogText(m);
}

// Only the interfaces that share the queue's own vtable layout: anything else could be a different object.
bool QueueRiidOk(REFIID r) {
    return IsEqualIID(r, __uuidof(ID3D12CommandQueue)) || IsEqualIID(r, __uuidof(ID3D12Pageable)) ||
           IsEqualIID(r, __uuidof(ID3D12DeviceChild)) || IsEqualIID(r, __uuidof(ID3D12Object)) || IsEqualIID(r, __uuidof(IUnknown));
}

HRESULT STDMETHODCALLTYPE H_CreateCommandQueue(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** pp) {
    D3D12DevCtx* d = FromSelf<D3D12DevCtx>(self);
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&ID3D12Device::CreateCommandQueue)>::type>(d->origVt[D_CreateCommandQueue])(self, desc, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp && !d->skipQueueHook && QueueRiidOk(riid))
        HookQueue(static_cast<ID3D12CommandQueue*>(*pp), desc ? (unsigned)desc->Type : 0u);
    return hr;
}

// ID3D12Device9::CreateCommandQueue1 (queue with a creator id); declared by hand so older SDK headers still build.
HRESULT STDMETHODCALLTYPE H_CreateCommandQueue1(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFGUID creator, REFIID riid, void** pp) {
    typedef HRESULT (STDMETHODCALLTYPE* Fn)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFGUID, REFIID, void**);
    D3D12DevCtx* d = FromSelf<D3D12DevCtx>(self);
    const HRESULT hr = reinterpret_cast<Fn>(d->origVt[D_CreateCommandQueue1])(self, desc, creator, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp && !d->skipQueueHook && QueueRiidOk(riid))
        HookQueue(static_cast<ID3D12CommandQueue*>(*pp), desc ? (unsigned)desc->Type : 0u);
    return hr;
}

// The two pre-compiled global signatures (spec 3.3.1). Safe to call again: only missing ones are created.
void CreateGlobalSigs(D3D12DevCtx* d) {
    ID3D12Device* dev = d->dev;
    D3D12_INDIRECT_ARGUMENT_DESC arg = {};
    D3D12_COMMAND_SIGNATURE_DESC sd = {};
    sd.NumArgumentDescs = 1; sd.pArgumentDescs = &arg;
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;         sd.ByteStride = 16;
    if (!d->sigDraw && SUCCEEDED(dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&d->sigDraw)))) RegisterSig(dev, d->sigDraw, 1);
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED; sd.ByteStride = 20;
    if (!d->sigIndexed && SUCCEEDED(dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&d->sigIndexed)))) RegisterSig(dev, d->sigIndexed, 2);
}

ULONG STDMETHODCALLTYPE H_DevRelease(ID3D12Device* self) {
    D3D12DevCtx* d = FromSelf<D3D12DevCtx>(self);
    typedef ULONG (STDMETHODCALLTYPE* Fn)(ID3D12Device*);
    Fn addRef = reinterpret_cast<Fn>(d->origVt[S_AddRef]);
    Fn rel    = reinterpret_cast<Fn>(d->origVt[S_Release]);
    D3D12DevCtx* dd = d;
    if (addRef(self) == 2) {                   // last game reference: drop the signatures we pinned
        ReleaseSigsFor(self);
        if (d->sigDraw)    { d->sigDraw->Release();    d->sigDraw = nullptr; }
        if (d->sigIndexed) { d->sigIndexed->Release(); d->sigIndexed = nullptr; }
        rel(self);
        *reinterpret_cast<void***>(self) = dd->origVt;       // runtime teardown must see its own, unpatched vtable
        const ULONG r = rel(self);
        if (r == 0) g_devs.Free(dd);
        else {                                 // someone else still holds the device (e.g. a debug / DRED interface): stay hooked
            CreateGlobalSigs(dd);              // (called through the original vtable) the signatures were released above
            *reinterpret_cast<void***>(self) = dd->vt;
        }
        return r;
    }
    rel(self);                                 // drop the temporary reference
    const ULONG r = rel(self);
    if (r == 0) g_devs.Free(dd);               // refcount did not look as expected: still reclaim the slot
    return r;
}

D3D12DevCtx* HookDevice(ID3D12Device* dev) {
    if (!dev) return nullptr;
    if (D3D12DevCtx* e = g_devs.Find(*reinterpret_cast<void**>(dev))) return e;
    D3D12DevCtx* d = g_devs.Alloc();
    if (!d) { LogText("D3D12 device not hooked: device pool exhausted"); return nullptr; }
    d->dev = dev;
    const size_t nslots = CloneVtable(dev, d->vt, &d->origVt, kMaxVtSlots);
    if (nslots < 52) { LogText("D3D12 device not hooked: vtable too short or unreadable"); g_devs.Free(d); return nullptr; }

    // Pre-compile the two global signatures (spec 3.3.1) before our hooks are live
    CreateGlobalSigs(d);

    d->vt[S_Release]                = reinterpret_cast<void*>(&H_DevRelease);
    d->vt[D_CreateCommandList]      = reinterpret_cast<void*>(&H_CreateCommandList);
    d->vt[D_CreateCommandList1]     = reinterpret_cast<void*>(&H_CreateCommandList1);
    d->vt[D_CreateCommandSignature] = reinterpret_cast<void*>(&H_CreateCommandSignature);
    if (g_cfg.d3d12Diag) {                      // queue instrumentation is a diagnostics feature: normal runs are unchanged
        d->vt[D_CreateCommandQueue] = reinterpret_cast<void*>(&H_CreateCommandQueue);
        if (nslots > D_CreateCommandQueue1) d->vt[D_CreateCommandQueue1] = reinterpret_cast<void*>(&H_CreateCommandQueue1);
    }
    *reinterpret_cast<void***>(dev) = d->vt;

    // Frame boundary: hook Present through a throw-away flip-model swap chain on a dummy queue
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* q = nullptr;
    d->skipQueueHook = 1;                       // our own throw-away queue is not worth instrumenting
    const bool madeQueue = SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) && q;
    d->skipQueueHook = 0;
    if (madeQueue) {
        InstallDxgiPresentHook(q, true, nullptr);
        q->Release();
    }
    return d;
}

HMODULE RealD3D12() { static HMODULE m = LoadSystemDll(L"d3d12.dll"); return m; }

} // anonymous namespace

// ======================================================================================
namespace fb {

void* D3D12_Wrap(void* pDevice, void* pList) {
    if (pDevice) HookDevice(static_cast<ID3D12Device*>(pDevice));
    HookList(static_cast<ID3D12GraphicsCommandList*>(pList), nullptr);
    return pList;
}

void* D3D12_GetSig(void* pDevice, int indexed) {
    if (!pDevice) return nullptr;
    D3D12DevCtx* d = g_devs.Find(*reinterpret_cast<void**>(pDevice));
    return d ? (indexed ? d->sigIndexed : d->sigDraw) : nullptr;
}

bool D3D12_Control(void* p, bool destroy) {
    if (D3D12Ctx* c = g_lists.Find(*reinterpret_cast<void**>(p))) {
        c->Flush(); c->Publish();
        if (destroy) { *reinterpret_cast<void***>(p) = c->origVt; g_lists.Free(c); }
        return true;
    }
    if (D3D12DevCtx* d = g_devs.Find(*reinterpret_cast<void**>(p))) {
        if (destroy) { *reinterpret_cast<void***>(p) = d->origVt; g_devs.Free(d); }
        return true;
    }
    if (D3D12QueueCtx* qc = g_queues.Find(*reinterpret_cast<void**>(p))) {
        if (destroy) { *reinterpret_cast<void***>(p) = qc->origVt; g_queues.Free(qc); }
        return true;
    }
    return false;
}

void LogD12Diag() {
    static uint64_t lastTick;
    const uint64_t now = GetTickCount64();
    if (now - lastTick < 5000) return;
    lastTick = now;
    unsigned long long v[kDiagCount], any = 0;
    for (unsigned i = 0; i < kDiagCount; ++i) { v[i] = (unsigned long long)InterlockedExchange64(&g_diag[i], 0); any |= v[i]; }
    if (!any) return;
    char m[512];
    snprintf(m, sizeof(m), "diag D3D12 draw calls | DrawInstanced %llu | DrawIndexed 1 instance, list topology %llu | DrawIndexed 1 instance, other %llu | "
             "DrawIndexed >1 instances %llu | ExecuteIndirect plain %llu | ExecuteIndirect other %llu | Dispatch %llu | on pass-through lists %llu",
             v[C_DrawInstanced], v[C_DiiMergeable], v[C_DiiOtherTopo], v[C_DiiMulti], v[C_EiPlain], v[C_EiOther], v[C_Dispatch], v[C_OnPassthrough]);
    LogText(m);
    snprintf(m, sizeof(m), "diag D3D12 merged | DrawIndexed %llu | ExecuteIndirect %llu", v[M_Dii], v[M_Ei]);
    LogText(m);
    snprintf(m, sizeof(m), "diag D3D12 batch ended by | Draw %llu | PSO %llu | RootSig %llu | RootArgs %llu | Heaps %llu | IA %llu | Target/State %llu | "
             "Barrier %llu | Copy/Query %llu | Dispatch %llu | Close/Reset %llu | Other %llu",
             v[K_Draw], v[K_PSO], v[K_RootSig], v[K_RootArgs], v[K_Heaps], v[K_IA], v[K_Target], v[K_Barrier], v[K_Copy], v[K_Dispatch], v[K_CloseReset], v[K_Other]);
    LogText(m);
    snprintf(m, sizeof(m), "diag D3D12 binds (calls, redundant, redundant that ended a batch) | IB %llu, %llu, %llu | VB %llu, %llu, %llu | "
             "Heaps %llu, %llu, %llu | RootArgs %llu, %llu, %llu | dropped by BindDedup: heaps %llu, root args %llu",
             v[B_IB], v[B_IBSame], v[B_IBSameBroke], v[B_VB], v[B_VBSame], v[B_VBSameBroke], v[B_Heap], v[B_HeapSame], v[B_HeapSameBroke],
             v[B_Root], v[B_RootSame], v[B_RootSameBroke], v[B_HeapDropped], v[B_RootDropped]);
    LogText(m);
    snprintf(m, sizeof(m), "diag D3D12 lists | Reset %llu | Close %llu | ExecuteBundle %llu", v[L_Reset], v[L_Close], v[L_Bundle]);
    LogText(m);
    snprintf(m, sizeof(m), "diag D3D12 ExecuteIndirect plain %llu | merged %llu | not merged: no batch pending %llu | other batch pending %llu | "
             "signature differs %llu | arg buffer differs %llu | gap <=256B %llu | gap >256B %llu | backwards %llu",
             v[C_EiPlain], v[M_Ei], v[E_NoPending], v[E_OtherPending], v[E_SigDiff], v[E_BufDiff], v[E_GapNear], v[E_GapFar], v[E_Backward]);
    LogText(m);
    snprintf(m, sizeof(m), "diag D3D12 ExecuteIndirect batch ended by | next EI %llu | other draw %llu | PSO %llu | RootSig %llu | RootArgs %llu | Heaps %llu | "
             "IA %llu | Target/State %llu | Barrier %llu | Copy/Query %llu | Dispatch %llu | Close/Reset %llu | Other %llu",
             v[KE_NextEI], v[KE_OtherDraw], v[KE_PSO], v[KE_RootSig], v[KE_RootArgs], v[KE_Heaps], v[KE_IA], v[KE_Target], v[KE_Barrier],
             v[KE_Copy], v[KE_Dispatch], v[KE_CloseReset], v[KE_Other]);
    LogText(m);
}

void LogD12QueueDiag() {
    static uint64_t lastTick;
    const uint64_t now = GetTickCount64();
    if (now - lastTick < 5000) return;
    lastTick = now;
    static const char* const names[8] = { "direct", "bundle", "compute", "copy", "video decode", "video process", "video encode", "other" };
    for (unsigned i = 0; i < 8; ++i) {
        QueueStats& s = g_qs[i];
        const unsigned long long calls = (unsigned long long)InterlockedExchange64(&s.calls, 0);
        const unsigned long long lists = (unsigned long long)InterlockedExchange64(&s.lists, 0);
        const unsigned long long ticks = (unsigned long long)InterlockedExchange64(&s.ticks, 0);
        const unsigned long long maxT  = (unsigned long long)InterlockedExchange64(&s.maxTicks, 0);
        const unsigned long long tight = (unsigned long long)InterlockedExchange64(&s.tight, 0);
        const unsigned long long coal  = (unsigned long long)InterlockedExchange64(&s.coalescable, 0);
        const unsigned long long sigs  = (unsigned long long)InterlockedExchange64(&s.signals, 0);
        const unsigned long long waits = (unsigned long long)InterlockedExchange64(&s.waits, 0);
        unsigned long long h[5];
        for (int k = 0; k < 5; ++k) h[k] = (unsigned long long)InterlockedExchange64(&s.hist[k], 0);
        if (!calls && !sigs && !waits) continue;
        const unsigned long long f = g_qpcFreq > 0 ? (unsigned long long)g_qpcFreq : 1ull;
        char m[700];
        snprintf(m, sizeof(m), "diag D3D12 queue [%s] | ExecuteCommandLists %llu (%llu lists; per call 1: %llu | 2: %llu | 3-4: %llu | 5-8: %llu | 9+: %llu) | "
                 "CPU inside call: avg %llu us, max %llu us, total %llu us | calls within 200 us of the previous one %llu | "
                 "calls with no Signal/Wait/Present since the previous one %llu | Signal %llu | Wait %llu",
                 names[i], calls, lists, h[0], h[1], h[2], h[3], h[4],
                 calls ? ticks * 1000000ull / f / calls : 0ull, maxT * 1000000ull / f, ticks * 1000000ull / f, tight, coal, sigs, waits);
        LogText(m);
    }
}

void D3D12_OnPresent() {
    g_frame++;
    if (g_cfg.d3d12Diag) {
        g_queues.ForEach([](D3D12QueueCtx* q) { InterlockedExchange(&q->sinceSync, 0); });   // Present is a sync point for the coalescing estimate
        LogD12QueueDiag();
    }
    if (g_cfg.d3d12Diag && (g_hookedLists || g_skippedLists)) LogD12Diag();
    if (!LogDue(g_frame, g_lastFrame, g_lastTick)) return;
    Stats s;
    s.incoming      = (uint64_t)InterlockedExchange64(&g_in, 0);
    s.submitted     = (uint64_t)InterlockedExchange64(&g_sub, 0);
    s.droppedStates = (uint64_t)InterlockedExchange64(&g_drop, 0);
    s.flushes       = (uint64_t)InterlockedExchange64(&g_fl, 0);
    static uint32_t interval = 0;
    if (g_hookedLists == 0 && g_skippedLists == 0) return;          // D3D12 never used by this process: stay quiet
    if ((interval++ % 30) == 0) LogD3D12Status((uint64_t)g_hookedLists, (uint64_t)g_skippedLists, (uint64_t)g_passthroughLists);
    if (interval == 1 || (interval % 30) == 1) {                     // right after each status line: extra diagnostics
        uint64_t live = 0, peekIn = 0, peekDrop = 0;
        g_lists.ForEach([&](D3D12Ctx* c) { ++live; peekIn += c->stats.incoming; peekDrop += c->stats.droppedStates; });
        LogCounters("D3D12 lists created by type (direct | bundle | compute | copy)", (uint64_t)g_types[0], (uint64_t)g_types[1], (uint64_t)g_types[2], (uint64_t)g_types[3]);
        LogCounters("D3D12 live hooked lists | unpublished draws | unpublished dropped states | total lists hooked", live, peekIn, peekDrop, (uint64_t)g_hookedLists);
        // Who owns each list's vtable pointer now? ours = our clone | original = the runtime's own table (someone put it
        // back) | other = a third party's table (logged once per sample with the module that owns its Close entry).
        uint64_t ours = 0, original = 0, other = 0, unreadable = 0;
        static LONG shown = 0;
        g_lists.ForEach([&](D3D12Ctx* c) {
            void* vptr = nullptr; SIZE_T got = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), c->list, &vptr, sizeof(vptr), &got) || got != sizeof(vptr)) { ++unreadable; return; }
            if (vptr == static_cast<void*>(c->vt)) { ++ours; return; }
            if (vptr == static_cast<void*>(c->origVt)) { ++original; return; }
            if (++other == 1 && shown < 6) {
                void* closeFn = nullptr;
                if (ReadProcessMemory(GetCurrentProcess(), static_cast<void**>(vptr) + S_Close, &closeFn, sizeof(closeFn), &got) && got == sizeof(closeFn)) {
                    InterlockedIncrement(&shown);
                    LogModuleOf("list vtable replaced by a third party; its Close entry lives in", closeFn);
                }
            }
        });
        LogCounters("D3D12 list vtables (ours | original runtime table | other | unreadable)", ours, original, other, unreadable);
    }
    LogFrame(g_frame, s);                                            // zero lines included: proves the frame hook runs
}

} // namespace fb

// ======================================================================================
// d3d12.dll proxy exports
// ======================================================================================
extern "C" HRESULT WINAPI D3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** ppDevice) {
    static PFN_D3D12_CREATE_DEVICE real = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(RealD3D12(), "D3D12CreateDevice"));
    if (!real) return E_FAIL;
    const HRESULT hr = real(pAdapter, fl, riid, ppDevice);
    static volatile LONG calls = 0;
    const LONG n = InterlockedIncrement(&calls);
    bool hooked = false;
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) hooked = HookDevice(static_cast<ID3D12Device*>(*ppDevice)) != nullptr;
    if (n <= 6) {                                       // so a game that never gets hooked still leaves a trace
        char m[200];
        snprintf(m, sizeof(m), "D3D12CreateDevice called (#%ld) | hr 0x%08lX | device returned: %s | hooked: %s | feature level 0x%X",
                 (long)n, (unsigned long)hr, (ppDevice && *ppDevice) ? "yes" : "no (support query)", hooked ? "yes" : "no", (unsigned)fl);
        LogText(m);
    }
    return hr;
}

extern "C" HRESULT WINAPI D3D12GetDebugInterface(REFIID riid, void** ppv) {
    typedef HRESULT (WINAPI* Fn)(REFIID, void**);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D12(), "D3D12GetDebugInterface"));
    return real ? real(riid, ppv) : E_FAIL;
}

extern "C" HRESULT WINAPI D3D12SerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* d, D3D_ROOT_SIGNATURE_VERSION v,
        ID3DBlob** blob, ID3DBlob** err) {
    typedef HRESULT (WINAPI* Fn)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D12(), "D3D12SerializeRootSignature"));
    return real ? real(d, v, blob, err) : E_FAIL;
}

extern "C" HRESULT WINAPI D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d,
        ID3DBlob** blob, ID3DBlob** err) {
    typedef HRESULT (WINAPI* Fn)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D12(), "D3D12SerializeVersionedRootSignature"));
    return real ? real(d, blob, err) : E_FAIL;
}

// Extras beyond the spec's .def (a missing import would make the game fail to start)
extern "C" HRESULT WINAPI D3D12CreateRootSignatureDeserializer(LPCVOID data, SIZE_T size, REFIID riid, void** pp) {
    typedef HRESULT (WINAPI* Fn)(LPCVOID, SIZE_T, REFIID, void**);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D12(), "D3D12CreateRootSignatureDeserializer"));
    return real ? real(data, size, riid, pp) : E_FAIL;
}
extern "C" HRESULT WINAPI D3D12CreateVersionedRootSignatureDeserializer(LPCVOID data, SIZE_T size, REFIID riid, void** pp) {
    typedef HRESULT (WINAPI* Fn)(LPCVOID, SIZE_T, REFIID, void**);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D12(), "D3D12CreateVersionedRootSignatureDeserializer"));
    return real ? real(data, size, riid, pp) : E_FAIL;
}
extern "C" HRESULT WINAPI D3D12EnableExperimentalFeatures(UINT n, const IID* ids, void* cfg, UINT* cfgSizes) {
    typedef HRESULT (WINAPI* Fn)(UINT, const IID*, void*, UINT*);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D12(), "D3D12EnableExperimentalFeatures"));
    return real ? real(n, ids, cfg, cfgSizes) : E_FAIL;
}
