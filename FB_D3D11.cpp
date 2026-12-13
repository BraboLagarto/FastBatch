// FB_D3D11.cpp - Direct3D 11 backend (spec 3.2) + d3d11.dll proxy exports
#include "FastBatch.h"
#include <d3d11_4.h>   // pulls in d3d11_1.h .. d3d11_3.h (Device1-4, DeviceContext1-4, ID3D11Multithread)
#include <dxgi.h>
#include <cstdio>
#include <malloc.h>
#include <new>
#include <vector>

using namespace fb;

namespace {

// ID3D11DeviceContext vtable slots (IUnknown 0-2, ID3D11DeviceChild 3-6, ID3D11DeviceContext 7..114, ...Context1 115..133)
constexpr unsigned S_QI = 0, S_AddRef = 1, S_Release = 2,
    S_VSSetConstantBuffers = 7, S_PSSetShaderResources = 8, S_PSSetShader = 9, S_PSSetSamplers = 10,
    S_VSSetShader = 11, S_DrawIndexed = 12, S_Draw = 13, S_Map = 14, S_Unmap = 15, S_PSSetConstantBuffers = 16,
    S_IASetInputLayout = 17, S_IASetVertexBuffers = 18, S_IASetIndexBuffer = 19,
    S_DrawIndexedInstanced = 20, S_DrawInstanced = 21, S_GSSetConstantBuffers = 22, S_GSSetShader = 23,
    S_IASetPrimitiveTopology = 24, S_VSSetShaderResources = 25, S_VSSetSamplers = 26, S_Begin = 27, S_End = 28,
    S_SetPredication = 30, S_GSSetShaderResources = 31, S_GSSetSamplers = 32, S_OMSetRenderTargets = 33,
    S_OMSetRTAndUAV = 34, S_OMSetBlendState = 35, S_OMSetDepthStencilState = 36, S_SOSetTargets = 37,
    S_DrawAuto = 38, S_DrawIndexedInstancedIndirect = 39, S_DrawInstancedIndirect = 40, S_Dispatch = 41,
    S_DispatchIndirect = 42, S_RSSetState = 43, S_RSSetViewports = 44, S_RSSetScissorRects = 45,
    S_CopySubresourceRegion = 46, S_CopyResource = 47, S_UpdateSubresource = 48, S_CopyStructureCount = 49,
    S_ClearRTV = 50, S_ClearUAVUint = 51, S_ClearUAVFloat = 52, S_ClearDSV = 53, S_GenerateMips = 54,
    S_SetResourceMinLOD = 55, S_ResolveSubresource = 57, S_ExecuteCommandList = 58,
    S_HSSetShaderResources = 59, S_HSSetShader = 60, S_HSSetSamplers = 61, S_HSSetConstantBuffers = 62,
    S_DSSetShaderResources = 63, S_DSSetShader = 64, S_DSSetSamplers = 65, S_DSSetConstantBuffers = 66,
    S_CSSetShaderResources = 67, S_CSSetUAV = 68, S_CSSetShader = 69, S_CSSetSamplers = 70,
    S_CSSetConstantBuffers = 71, S_ClearState = 110, S_Flush = 111, S_FinishCommandList = 114,
    // ID3D11DeviceContext1
    S_CopySubresourceRegion1 = 115, S_UpdateSubresource1 = 116, S_DiscardResource = 117, S_DiscardView = 118,
    S_VSSetCB1 = 119, S_HSSetCB1 = 120, S_DSSetCB1 = 121, S_GSSetCB1 = 122, S_PSSetCB1 = 123, S_CSSetCB1 = 124,
    S_SwapDeviceContextState = 131, S_ClearView = 132, S_DiscardView1 = 133;

// ID3D11DeviceContext2/3/4 additions (after Context1 ends at 133). Hooked with flush-then-forward so a QueryInterface for them
// no longer has to switch coalescing off: tiled-resource ops, annotations (marker placement), Flush1, fence Signal/Wait.
constexpr unsigned S_UpdateTileMappings = 134, S_CopyTileMappings = 135, S_CopyTiles = 136, S_UpdateTiles = 137,
                   S_ResizeTilePool = 138, S_TiledResourceBarrier = 139, S_SetMarkerInt = 141, S_BeginEventInt = 142,
                   S_EndEvent = 143, S_Flush1 = 144, S_Signal = 147, S_Wait = 148;

// ID3D11Device vtable slots (IUnknown 0-2, ID3D11Device 3..42, Device1 43..49, Device2 50..53, Device3 54..64)
constexpr unsigned D_CreateVertexShader = 12, D_CreateDeferredContext = 27, D_CreateDeferredContext1 = 44,
                   D_CreateDeferredContext2 = 51, D_CreateDeferredContext3 = 62;

// Concurrent contexts we can track. Deferred contexts are normally one per worker thread (UE, id Tech, Frostbite ...
// use 8-32). ~2 KB each, static storage. Override with -DFB_D3D11_MAX_CTX=n.
#ifndef FB_D3D11_MAX_CTX
#define FB_D3D11_MAX_CTX 64
#endif

enum : uint32_t { V_VS = 1, V_PS = 2, V_GS = 4, V_HS = 8, V_DS = 16, V_IL = 32, V_BS = 64, V_DSS = 128, V_RS = 256 };

// ---- diagnostics (Diagnostics=1): counting only, never changes the data or draws that reach the runtime ----
// (to compare constant uploads it routes Map(WRITE_DISCARD) through a CPU copy, which moves the real Map to Unmap)
enum : unsigned {
    // what ended a pending batch
    K_Map, K_CB, K_SRV, K_Sampler, K_Shader, K_IA, K_State, K_Target, K_Resource, K_Draw, K_FrameEnd, K_Other,
    // merged draws by kind, plus instance merges refused because of the vertex shader
    M_Draw, M_Indexed, M_InstIndex, M_InstRange, M_InstRefused,
    // bind redundancy: calls | identical to what is bound | identical AND ended a pending batch
    B_CB, B_CBSame, B_CBSameBroke, B_SRV, B_SRVSame, B_SRVSameBroke, B_CB1, B_CB1Same, B_CB1SameBroke,
    // constant-buffer uploads on the immediate context: all | same bytes as the previous upload | same AND a batch was pending
    U_Map, U_MapSame, U_MapSameBroke, U_Upd, U_UpdSame, U_UpdSameBroke,
    // UploadOnlyWhenUsed: writes held back | replaced before anything read them | uploaded | of those, unchanged
    D_Held, D_Replaced, D_Pushed, D_PushedSame,
    kDiagCount
};
constexpr unsigned kNoSlot = ~0u;
volatile LONG64 g_diag[kDiagCount];

unsigned CauseOf(unsigned slot) {
    switch (slot) {
    case S_Map: return K_Map;
    case S_VSSetConstantBuffers: case S_HSSetConstantBuffers: case S_DSSetConstantBuffers: case S_GSSetConstantBuffers:
    case S_PSSetConstantBuffers: case S_CSSetConstantBuffers: case S_VSSetCB1: case S_HSSetCB1: case S_DSSetCB1:
    case S_GSSetCB1: case S_PSSetCB1: case S_CSSetCB1: return K_CB;
    case S_VSSetShaderResources: case S_HSSetShaderResources: case S_DSSetShaderResources: case S_GSSetShaderResources:
    case S_PSSetShaderResources: case S_CSSetShaderResources: return K_SRV;
    case S_VSSetSamplers: case S_HSSetSamplers: case S_DSSetSamplers: case S_GSSetSamplers: case S_PSSetSamplers:
    case S_CSSetSamplers: return K_Sampler;
    case S_VSSetShader: case S_HSSetShader: case S_DSSetShader: case S_GSSetShader: case S_PSSetShader:
    case S_CSSetShader: return K_Shader;
    case S_IASetInputLayout: case S_IASetVertexBuffers: case S_IASetIndexBuffer: case S_IASetPrimitiveTopology: return K_IA;
    case S_OMSetBlendState: case S_OMSetDepthStencilState: case S_RSSetState: case S_RSSetViewports:
    case S_RSSetScissorRects: return K_State;
    case S_OMSetRenderTargets: case S_OMSetRTAndUAV: case S_SOSetTargets: case S_CSSetUAV: case S_ClearRTV:
    case S_ClearDSV: return K_Target;
    case S_CopySubresourceRegion: case S_CopyResource: case S_UpdateSubresource: case S_CopySubresourceRegion1:
    case S_UpdateSubresource1: case S_GenerateMips: case S_ResolveSubresource: return K_Resource;
    case S_Draw: case S_DrawIndexed: case S_DrawIndexedInstanced: case S_DrawInstanced: case S_DrawAuto:
    case S_DrawIndexedInstancedIndirect: case S_DrawInstancedIndirect: return K_Draw;
    case S_FinishCommandList: return K_FrameEnd;
    default: return K_Other;
    }
}

// Constant-buffer bindings of one shader stage. A CB cannot carry any other bind flag, so the runtime never unbinds one
// behind our back for a hazard: only whole-state resets (InvalidateAll) can make this stale.
constexpr UINT kCbSlots = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;   // 14
constexpr UINT kWholeBuffer = ~0u;     // range of a plain *SetConstantBuffers bind
struct CbStage {
    uint32_t valid;                    // one bit per slot
    void* buf[kCbSlots];
    UINT  first[kCbSlots], num[kCbSlots];

    static bool Cacheable(UINT start, UINT n, const void* pp, const UINT* f, const UINT* c) {
        return pp && n && start < kCbSlots && n <= kCbSlots - start && !f == !c;
    }
    bool Same(UINT start, UINT n, ID3D11Buffer* const* pp, const UINT* f, const UINT* c) const {
        const uint32_t mask = ((1u << n) - 1u) << start;
        if ((valid & mask) != mask) return false;
        for (UINT i = 0; i < n; ++i) {
            const UINT s = start + i;
            if (buf[s] != pp[i] || first[s] != (f ? f[i] : 0u) || num[s] != (c ? c[i] : kWholeBuffer)) return false;
        }
        return true;
    }
    void Store(UINT start, UINT n, ID3D11Buffer* const* pp, const UINT* f, const UINT* c) {
        for (UINT i = 0; i < n; ++i) {
            const UINT s = start + i;
            buf[s] = pp[i]; first[s] = f ? f[i] : 0u; num[s] = c ? c[i] : kWholeBuffer;
            valid |= 1u << s;
        }
    }
    void Forget(UINT start, UINT n) {
        for (UINT s = start; s < kCbSlots && s - start < n; ++s) valid &= ~(1u << s);
    }
};

// SRV bindings of one shader stage. The runtime nulls SRV slots by itself when their resource is bound for output
// (RTV, DSV, UAV, stream output), and binds NULL instead of an SRV whose resource is already an output. So EVERY output
// change forgets all SRV slots of all stages; between two output changes a repeated bind has the same result.
constexpr UINT kSrvSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;   // 128
struct SrvStage {
    uint64_t valid[2];                 // one bit per slot
    void* view[kSrvSlots];

    static bool Cacheable(UINT start, UINT n, const void* pp) {
        return pp && n && start < kSrvSlots && n <= kSrvSlots - start;
    }
    bool Same(UINT start, UINT n, ID3D11ShaderResourceView* const* pp) const {
        for (UINT i = 0; i < n; ++i) {
            const UINT s = start + i;
            if (!(valid[s >> 6] & (1ull << (s & 63))) || view[s] != pp[i]) return false;
        }
        return true;
    }
    void Store(UINT start, UINT n, ID3D11ShaderResourceView* const* pp) {
        for (UINT i = 0; i < n; ++i) {
            const UINT s = start + i;
            view[s] = pp[i];
            valid[s >> 6] |= 1ull << (s & 63);
        }
    }
    void Forget(UINT start, UINT n) {
        for (UINT s = start; s < kSrvSlots && s - start < n; ++s) valid[s >> 6] &= ~(1ull << (s & 63));
    }
    void ForgetAll() { valid[0] = valid[1] = 0; }
};

struct D3D11Ctx {
    void*  vt[kMaxVtSlots];            // MUST be first
    void** origVt;
    ID3D11DeviceContext* self;

    FastStateBlock blk;
    Stats    stats;
    uint64_t frame, lastLogFrame, lastLogTick;
    bool     idleLogged;               // an all-zero summary line was already written for this context
    bool     passthrough;              // set when the app QI's a newer/unknown interface (we can't see those calls)
    bool     deferred;                 // D3D11_DEVICE_CONTEXT_DEFERRED: owned by a worker thread, never touched from Present
    bool     mtSeen;                   // someone QI'd ID3D11Multithread: poll GetMultithreadProtected() after each Present
    struct Uploads* up;                // UploadOnlyWhenUsed state (immediate context only), else nullptr
    bool     predicated;               // SetPredication is active: the GPU may discard writes, so do not trust shadows

    // ---- pointer caches (raw; the context holds the references) ----
    uint32_t valid;
    void *vs, *ps, *gs, *hs, *ds, *il, *bs, *dss, *rs;
    UINT  topo;                        // 0 = unknown
    float bf[4]; UINT sampleMask, stencilRef;
    ID3D11Buffer* vb[16]; UINT vbStride[16], vbOff[16]; uint32_t vbValid;
    ID3D11Buffer* ib; DXGI_FORMAT ibFmt; UINT ibOff; bool ibValid;

    // pending DrawIndexedInstanced (index range and base vertex live in blk)
    UINT instCount, startInst;
    bool vsInstSafe;                   // bound VS is known NOT to read SV_InstanceID (meaningful only if valid & V_VS)

    CbStage cb[6];                     // VS PS GS HS DS CS

    SrvStage srv[6];

    // diagnostics counters
    uint32_t diag[kDiagCount];

    void Flush(unsigned slot = kNoSlot);
    void Count(unsigned k) { if (g_cfg.d3d11Diag) diag[k]++; }
    void ForgetSrv() { for (SrvStage& s : srv) s.ForgetAll(); }
    void ForgetBinds() { for (CbStage& s : cb) s.valid = 0; ForgetSrv(); }
    void PublishDiag();
    void BeginBatch(BatchType t);
    void PublishStats();
    void InvalidateAll() { valid = 0; topo = 0; vbValid = 0; ibValid = false; blk.dirtyFlags = DF_ALL; ForgetBinds(); }
    void InvalidateIA()  { vbValid = 0; ibValid = false; blk.dirtyFlags |= DF_IA; ForgetSrv(); }
};
static_assert(offsetof(D3D11Ctx, vt) == 0, "vt must be first");
inline void FlushFor(D3D11Ctx* c, unsigned slot) { c->Flush(slot); }

// Per-device hook: only used to intercept ID3D11Device::CreateDeferredContext{,1,2,3}.
struct D3D11DevCtx {
    void*  vt[kMaxVtSlots];            // MUST be first
    void** origVt;
    ID3D11Device* dev;
};
static_assert(offsetof(D3D11DevCtx, vt) == 0, "vt must be first");

Pool<D3D11Ctx, FB_D3D11_MAX_CTX> g_pool;
Pool<D3D11DevCtx, 16>            g_devs;   // a device that dies through another interface's Release keeps its slot: leave headroom

// Deferred-context statistics: folded into these globals on FinishCommandList / final Release and logged from Present,
// so the Present thread never reads a context that a worker thread is still recording into.
volatile LONG64 g_dIn, g_dSub, g_dDrop, g_dFl;
volatile LONG   g_immHooked, g_defHooked, g_poolFull;

// constant-buffer upload filtering (see below)
volatile LONG g_cbGen = 1;             // bumped when writes we cannot attribute to a buffer may have happened
volatile LONG g_cbUnsafe = 0;          // set for good once some context can write behind our back

void D3D11Ctx::PublishDiag() {
    if (!g_cfg.d3d11Diag) return;
    for (unsigned i = 0; i < kDiagCount; ++i)
        if (diag[i]) { InterlockedExchangeAdd64(&g_diag[i], diag[i]); diag[i] = 0; }
}

void D3D11Ctx::PublishStats() {
    PublishDiag();
    if (!deferred) return;             // immediate contexts keep their own stats (read on the Present thread)
    if (stats.incoming)      InterlockedExchangeAdd64(&g_dIn,   (LONG64)stats.incoming);
    if (stats.submitted)     InterlockedExchangeAdd64(&g_dSub,  (LONG64)stats.submitted);
    if (stats.droppedStates) InterlockedExchangeAdd64(&g_dDrop, (LONG64)stats.droppedStates);
    if (stats.flushes)       InterlockedExchangeAdd64(&g_dFl,   (LONG64)stats.flushes);
    memset(&stats, 0, sizeof(stats));
}

#define O11(c, Slot, Name, ...) \
    (reinterpret_cast<PmfFn<decltype(&ID3D11DeviceContext::Name)>::type>((c)->origVt[Slot]))((c)->self, __VA_ARGS__)

inline uint32_t VPP11(UINT topo) {    // list topologies only; strips/adjacency/patches are never merged
    switch (topo) { case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return 1; case D3D_PRIMITIVE_TOPOLOGY_LINELIST: return 2;
                    case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: return 3; default: return 0; }
}

void D3D11Ctx::BeginBatch(BatchType t) {
    blk.dirtyFlags = 0;                 // the new batch starts from the current state
    blk.batchType = t; blk.primitiveType = (uint8_t)topo; blk.accumulatedCount = 0;
    blk.pActiveBuffer = (t != BatchType::D3D11_Draw) ? (uintptr_t)ib : (uintptr_t)vb[0];
}

void D3D11Ctx::Flush(unsigned slot) {
    if (blk.batchType == BatchType::None) return;
    if (g_cfg.d3d11Diag) diag[slot == kNoSlot ? (unsigned)K_Other : CauseOf(slot)]++;
    const BatchType t = blk.batchType;
    blk.batchType = BatchType::None;
    if (!blk.accumulatedCount) return;
    stats.flushes++; stats.submitted++;
    if (t == BatchType::D3D11_DrawIndexedInstanced)
        O11(this, S_DrawIndexedInstanced, DrawIndexedInstanced, blk.accumulatedCount, instCount, (UINT)blk.baseOffset, blk.baseVertex, startInst);
    else if (t == BatchType::D3D11_DrawIndexed)
        O11(this, S_DrawIndexed, DrawIndexed, blk.accumulatedCount, (UINT)blk.baseOffset, blk.baseVertex);
    else
        O11(this, S_Draw, Draw, blk.accumulatedCount, (UINT)blk.baseOffset);
    blk.accumulatedCount = 0;
}

#define CTX11() D3D11Ctx* c = FromSelf<D3D11Ctx>(self)

// ---------------- draws: contiguous merging ----------------
void STDMETHODCALLTYPE H_DrawIndexed(ID3D11DeviceContext* self, UINT count, UINT start, INT baseVertex) {
    CTX11();
    c->stats.incoming++;
    const uint32_t vpp = VPP11(c->topo);
    if (c->passthrough || !g_cfg.d3d11MergeDraws || !vpp || !count || (count % vpp) != 0) {
        c->Flush(S_DrawIndexed); c->stats.submitted++;
        O11(c, S_DrawIndexed, DrawIndexed, count, start, baseVertex);
        return;
    }
    FastStateBlock& b = c->blk;
    if (b.batchType == BatchType::D3D11_DrawIndexed && b.dirtyFlags == 0 && b.baseVertex == baseVertex &&
        (uint64_t)start == b.baseOffset + b.accumulatedCount) {
        b.accumulatedCount += count;
        c->Count(M_Indexed);
        return;
    }
    c->Flush(S_DrawIndexed);
    c->BeginBatch(BatchType::D3D11_DrawIndexed);
    b.baseOffset = start; b.baseVertex = baseVertex; b.accumulatedCount = count;
}

void STDMETHODCALLTYPE H_Draw(ID3D11DeviceContext* self, UINT count, UINT start) {
    CTX11();
    c->stats.incoming++;
    const uint32_t vpp = VPP11(c->topo);
    if (c->passthrough || !g_cfg.d3d11MergeDraws || !vpp || !count || (count % vpp) != 0) {
        c->Flush(S_Draw); c->stats.submitted++;
        O11(c, S_Draw, Draw, count, start);
        return;
    }
    FastStateBlock& b = c->blk;
    if (b.batchType == BatchType::D3D11_Draw && b.dirtyFlags == 0 && (uint64_t)start == b.baseOffset + b.accumulatedCount) {
        b.accumulatedCount += count;
        c->Count(M_Draw);
        return;
    }
    c->Flush(S_Draw);
    c->BeginBatch(BatchType::D3D11_Draw);
    b.baseOffset = start; b.baseVertex = 0; b.accumulatedCount = count;
}

// Two independent, order-preserving merges:
//   index range    : one instance each, same StartInstanceLocation, contiguous indices, list topology
//   instance range : same mesh, contiguous instances, any topology. SV_InstanceID restarts at 0 on every draw and
//                    ignores StartInstanceLocation, so this one requires a VS that is known not to read it.
void STDMETHODCALLTYPE H_DrawIndexedInstanced(ID3D11DeviceContext* self, UINT count, UINT instances, UINT start,
        INT baseVertex, UINT startInstance) {
    CTX11();
    c->stats.incoming++;
    if (c->passthrough || !g_cfg.d3d11MergeDraws || !g_cfg.d3d11Instanced || !count || !instances) {
        c->Flush(S_DrawIndexedInstanced); c->stats.submitted++;
        O11(c, S_DrawIndexedInstanced, DrawIndexedInstanced, count, instances, start, baseVertex, startInstance);
        return;
    }
    // Fast path: with instances > 1 the index-range merge never applies, and without a VS known to ignore
    // SV_InstanceID (vsInstSafe is also false when InstanceRangeMerge=0) neither does the instance-range merge.
    // Nothing to defer: emit any pending batch and forward. Skipped with Diagnostics=1 to keep its counters exact.
    if (instances > 1 && !((c->valid & V_VS) && c->vsInstSafe) && !g_cfg.d3d11Diag) {
        c->Flush(S_DrawIndexedInstanced); c->stats.submitted++;
        O11(c, S_DrawIndexedInstanced, DrawIndexedInstanced, count, instances, start, baseVertex, startInstance);
        return;
    }
    const uint32_t vpp = VPP11(c->topo);
    const bool wholePrims = vpp && (count % vpp) == 0;
    FastStateBlock& b = c->blk;
    if (b.batchType == BatchType::D3D11_DrawIndexedInstanced && b.dirtyFlags == 0 && b.baseVertex == baseVertex) {
        if (wholePrims && instances == 1 && c->instCount == 1 && startInstance == c->startInst &&
            (b.accumulatedCount % vpp) == 0 && (uint64_t)start == b.baseOffset + b.accumulatedCount &&
            count <= UINT32_MAX - b.accumulatedCount) {
            b.accumulatedCount += count;
            c->Count(M_InstIndex);
            return;
        }
        if (g_cfg.d3d11InstanceRange && count == b.accumulatedCount &&
            (uint64_t)start == b.baseOffset && (uint64_t)startInstance == (uint64_t)c->startInst + c->instCount &&
            instances <= UINT32_MAX - c->instCount) {
            if ((c->valid & V_VS) && c->vsInstSafe) {
                c->instCount += instances;
                c->Count(M_InstRange);
                return;
            }
            c->Count(M_InstRefused);
        }
    }
    c->Flush(S_DrawIndexedInstanced);
    c->BeginBatch(BatchType::D3D11_DrawIndexedInstanced);
    b.baseOffset = start; b.baseVertex = baseVertex; b.accumulatedCount = count;
    c->instCount = instances; c->startInst = startInstance;
}

// ---------------- SV_InstanceID detection ----------------
// {6B1E0C52-93A4-4F57-A0D1-2C7E5B9F4A31}: private data set on vertex shaders that do not declare SV_InstanceID
const GUID kInstSafeTag = { 0x6b1e0c52, 0x93a4, 0x4f57, { 0xa0, 0xd1, 0x2c, 0x7e, 0x5b, 0x9f, 0x4a, 0x31 } };

// Returns true only if the DXBC input signature was parsed completely and has no SV_InstanceID.
bool LacksInstanceId(const void* code, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(code);
    auto u32 = [p](size_t off) { uint32_t v; memcpy(&v, p + off, 4); return v; };
    if (!p || len < 32 || memcmp(p, "DXBC", 4) != 0) return false;
    const uint32_t chunks = u32(28);
    if (chunks > (len - 32) / 4) return false;
    for (uint32_t i = 0; i < chunks; ++i) {
        const size_t off = u32(32 + 4 * (size_t)i);
        if (off > len - 8) return false;
        const bool v0 = memcmp(p + off, "ISGN", 4) == 0, v1 = memcmp(p + off, "ISG1", 4) == 0;
        if (!v0 && !v1) continue;
        const size_t size = u32(off + 4), data = off + 8;
        if (size > len - data || size < 8) return false;
        const uint32_t n = u32(data);
        const size_t stride = v1 ? 32 : 24, skip = v1 ? 4 : 0;   // ISG1 elements start with a stream index
        if (n > (size - 8) / stride) return false;
        for (uint32_t e = 0; e < n; ++e) {
            const size_t el = data + 8 + e * stride + skip;
            if (u32(el + 8) == 8 /* D3D_NAME_INSTANCE_ID */) return false;
        }
        return true;
    }
    return false;
}

bool IsInstanceSafe(ID3D11VertexShader* vs) {
    if (!vs) return false;
    uint8_t tag = 0; UINT size = sizeof(tag);
    return SUCCEEDED(vs->GetPrivateData(kInstSafeTag, &size, &tag)) && size == sizeof(tag) && tag == 1;
}

// ---------------- pointer deduplication ----------------
#define DEFINE_SHADER_HOOK(NAME, SHTYPE, MEMBER, BIT, SLOT)                                                         \
void STDMETHODCALLTYPE H_##NAME(ID3D11DeviceContext* self, SHTYPE* sh, ID3D11ClassInstance* const* ci, UINT n) {   \
    CTX11();                                                                                                        \
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, SHTYPE*, ID3D11ClassInstance* const*, UINT);        \
    if (!c->passthrough && n == 0 && (c->valid & BIT) && c->MEMBER == static_cast<void*>(sh)) {                     \
        c->stats.droppedStates++; return;                                                                           \
    }                                                                                                               \
    c->Flush(SLOT);                                                                                                 \
    reinterpret_cast<Fn>(c->origVt[SLOT])(self, sh, ci, n);                                                         \
    if (n == 0) { c->MEMBER = sh; c->valid |= BIT; } else c->valid &= ~(uint32_t)BIT;                               \
    c->blk.dirtyFlags |= DF_PIPE;                                                                                   \
}
DEFINE_SHADER_HOOK(PSSetShader, ID3D11PixelShader,    ps, V_PS, S_PSSetShader)
DEFINE_SHADER_HOOK(GSSetShader, ID3D11GeometryShader, gs, V_GS, S_GSSetShader)
DEFINE_SHADER_HOOK(HSSetShader, ID3D11HullShader,     hs, V_HS, S_HSSetShader)
DEFINE_SHADER_HOOK(DSSetShader, ID3D11DomainShader,   ds, V_DS, S_DSSetShader)

// Same as above, plus the SV_InstanceID lookup (only when the binding really changes).
DEFINE_SHADER_HOOK(VSSetShaderBase, ID3D11VertexShader, vs, V_VS, S_VSSetShader)
void STDMETHODCALLTYPE H_VSSetShader(ID3D11DeviceContext* self, ID3D11VertexShader* sh, ID3D11ClassInstance* const* ci, UINT n) {
    CTX11();
    const bool redundant = !c->passthrough && n == 0 && (c->valid & V_VS) && c->vs == static_cast<void*>(sh);
    H_VSSetShaderBase(self, sh, ci, n);
    if (!redundant) c->vsInstSafe = g_cfg.d3d11InstanceRange && IsInstanceSafe(sh);
}

void STDMETHODCALLTYPE H_IASetInputLayout(ID3D11DeviceContext* self, ID3D11InputLayout* l) {
    CTX11();
    if (!c->passthrough && (c->valid & V_IL) && c->il == static_cast<void*>(l)) { c->stats.droppedStates++; return; }
    c->Flush(S_IASetInputLayout);
    O11(c, S_IASetInputLayout, IASetInputLayout, l);
    c->il = l; c->valid |= V_IL; c->blk.dirtyFlags |= DF_PIPE;
}

void STDMETHODCALLTYPE H_IASetPrimitiveTopology(ID3D11DeviceContext* self, D3D11_PRIMITIVE_TOPOLOGY t) {
    CTX11();
    if (!c->passthrough && c->topo == (UINT)t) { c->stats.droppedStates++; return; }
    c->Flush(S_IASetPrimitiveTopology);
    O11(c, S_IASetPrimitiveTopology, IASetPrimitiveTopology, t);
    c->topo = (UINT)t; c->blk.dirtyFlags |= DF_PIPE;
}

void STDMETHODCALLTYPE H_OMSetBlendState(ID3D11DeviceContext* self, ID3D11BlendState* s, const FLOAT f[4], UINT mask) {
    CTX11();
    static const FLOAT kDefault[4] = { 1.f, 1.f, 1.f, 1.f };
    const FLOAT* nf = f ? f : kDefault;
    if (!c->passthrough && (c->valid & V_BS) && c->bs == static_cast<void*>(s) && c->sampleMask == mask &&
        c->bf[0] == nf[0] && c->bf[1] == nf[1] && c->bf[2] == nf[2] && c->bf[3] == nf[3]) {
        c->stats.droppedStates++; return;
    }
    c->Flush(S_OMSetBlendState);
    O11(c, S_OMSetBlendState, OMSetBlendState, s, f, mask);
    c->bs = s; c->sampleMask = mask; for (int i = 0; i < 4; ++i) c->bf[i] = nf[i];
    c->valid |= V_BS; c->blk.dirtyFlags |= DF_RS;
}

void STDMETHODCALLTYPE H_OMSetDepthStencilState(ID3D11DeviceContext* self, ID3D11DepthStencilState* s, UINT ref) {
    CTX11();
    if (!c->passthrough && (c->valid & V_DSS) && c->dss == static_cast<void*>(s) && c->stencilRef == ref) { c->stats.droppedStates++; return; }
    c->Flush(S_OMSetDepthStencilState);
    O11(c, S_OMSetDepthStencilState, OMSetDepthStencilState, s, ref);
    c->dss = s; c->stencilRef = ref; c->valid |= V_DSS; c->blk.dirtyFlags |= DF_RS;
}

void STDMETHODCALLTYPE H_RSSetState(ID3D11DeviceContext* self, ID3D11RasterizerState* s) {
    CTX11();
    if (!c->passthrough && (c->valid & V_RS) && c->rs == static_cast<void*>(s)) { c->stats.droppedStates++; return; }
    c->Flush(S_RSSetState);
    O11(c, S_RSSetState, RSSetState, s);
    c->rs = s; c->valid |= V_RS; c->blk.dirtyFlags |= DF_RS;
}

void STDMETHODCALLTYPE H_IASetVertexBuffers(ID3D11DeviceContext* self, UINT start, UINT num, ID3D11Buffer* const* ppVB,
        const UINT* pStrides, const UINT* pOffsets) {
    CTX11();
    // written this way so that a huge start/num cannot wrap around
    const bool cacheable = !c->passthrough && ppVB && pStrides && pOffsets && num && start < 16 && num <= 16 - start;
    const uint32_t mask = cacheable ? ((1u << num) - 1u) << start : 0u;
    // one AND rejects uncached slots; the arrays are contiguous, so the rest is three block compares
    if (cacheable && (c->vbValid & mask) == mask &&
        memcmp(c->vb + start, ppVB, num * sizeof(ppVB[0])) == 0 &&
        memcmp(c->vbStride + start, pStrides, num * sizeof(UINT)) == 0 &&
        memcmp(c->vbOff + start, pOffsets, num * sizeof(UINT)) == 0) {
        c->stats.droppedStates++;
        return;
    }
    c->Flush(S_IASetVertexBuffers);
    O11(c, S_IASetVertexBuffers, IASetVertexBuffers, start, num, ppVB, pStrides, pOffsets);
    if (cacheable) {
        memcpy(c->vb + start, ppVB, num * sizeof(ppVB[0]));
        memcpy(c->vbStride + start, pStrides, num * sizeof(UINT));
        memcpy(c->vbOff + start, pOffsets, num * sizeof(UINT));
        c->vbValid |= mask;
    } else {
        for (UINT s = start; s < 16 && s - start < num; ++s) c->vbValid &= ~(1u << s);
    }
    c->blk.dirtyFlags |= DF_IA;
}

void STDMETHODCALLTYPE H_IASetIndexBuffer(ID3D11DeviceContext* self, ID3D11Buffer* b, DXGI_FORMAT fmt, UINT off) {
    CTX11();
    if (!c->passthrough && c->ibValid && c->ib == b && c->ibFmt == fmt && c->ibOff == off) { c->stats.droppedStates++; return; }
    c->Flush(S_IASetIndexBuffer);
    O11(c, S_IASetIndexBuffer, IASetIndexBuffer, b, fmt, off);
    c->ib = b; c->ibFmt = fmt; c->ibOff = off; c->ibValid = true; c->blk.dirtyFlags |= DF_IA;
}

// ---------------- operations that invalidate cached bindings ----------------
void STDMETHODCALLTYPE H_ExecuteCommandList(ID3D11DeviceContext* self, ID3D11CommandList* cl, BOOL restore) {
    CTX11();
    c->Flush();
    O11(c, S_ExecuteCommandList, ExecuteCommandList, cl, restore);
    InterlockedIncrement(&g_cbGen);    // the list may have written any buffer
    c->InvalidateAll();
}

void STDMETHODCALLTYPE H_ClearState(ID3D11DeviceContext* self) {
    CTX11();
    c->Flush();
    reinterpret_cast<void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*)>(c->origVt[S_ClearState])(self);
    c->predicated = false;             // ClearState also resets predication
    c->InvalidateAll();
}

HRESULT STDMETHODCALLTYPE H_FinishCommandList(ID3D11DeviceContext* self, BOOL restore, ID3D11CommandList** out) {
    CTX11();
    c->Flush(S_FinishCommandList);
    const HRESULT hr = O11(c, S_FinishCommandList, FinishCommandList, restore, out);
    c->PublishStats();
    c->InvalidateAll();
    return hr;
}

void STDMETHODCALLTYPE H_SwapDeviceContextState(ID3D11DeviceContext1* self, ID3DDeviceContextState* st, ID3DDeviceContextState** prev) {
    CTX11();
    c->Flush();
    reinterpret_cast<PmfFn<decltype(&ID3D11DeviceContext1::SwapDeviceContextState)>::type>(c->origVt[S_SwapDeviceContextState])(self, st, prev);
    c->InvalidateAll();
}

// ---------------- constant-buffer upload filtering ----------------
// Each tracked constant buffer carries a CPU shadow (attached as private data, so it dies with the buffer). `last`
// mirrors what the GPU buffer holds. Map(WRITE_DISCARD) hands the game `pending` instead of driver memory; Unmap
// compares the two and, with SkipUnchangedConstants=1, performs no upload at all when they are equal. A pending draw
// batch is then left alone, because the buffer it reads does not change.
// Only the immediate context is tracked. Anything else that can write the buffer makes the shadow stale.
// {2F4C7A91-5D0E-4B8A-9E63-1C7B3A55D902}
const GUID kCbShadowTag = { 0x2f4c7a91, 0x5d0e, 0x4b8a, { 0x9e, 0x63, 0x1c, 0x7b, 0x3a, 0x55, 0xd9, 0x02 } };
constexpr UINT kMaxShadowBytes = 65536;

struct CbShadow final : IUnknown {
    volatile LONG refs = 1;
    UINT     size = 0;
    LONG     gen = 0;
    bool     valid = false;            // `last` matches the GPU buffer (if gen is current too)
    bool     mapped = false;           // the game holds `pending`
    bool     brokeBatch = false;       // diagnostics: a batch was pending when the game mapped
    bool     dynamic = false;          // D3D11_USAGE_DYNAMIC: upload with Map, otherwise UpdateSubresource
    bool     dirty = false;            // `pending` holds a write the GPU buffer has not received yet
    size_t   dirtyIndex = 0;
    ID3D11Resource* res = nullptr;     // the owner; referenced only while dirty
    uint8_t* pending = nullptr;        // 16-byte aligned, like driver memory
    uint8_t* last = nullptr;

    bool Matches(const void* p) const { return valid && gen == g_cbGen && memcmp(last, p, size) == 0; }
    void Remember(const void* p) { memcpy(last, p, size); gen = g_cbGen; valid = true; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override {
        if (!pp) return E_POINTER;
        if (IsEqualIID(riid, __uuidof(IUnknown))) { *pp = static_cast<IUnknown*>(this); AddRef(); return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&refs);
        if (!n) { _aligned_free(pending); delete this; }
        return (ULONG)n;
    }
};

// The shadow of `res`, or nullptr. With `create`, attaches one to a constant buffer that has none yet.
CbShadow* ShadowOf(ID3D11Resource* res, bool create) {
    if (!res) return nullptr;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return nullptr;
    D3D11_BUFFER_DESC bd;              // much cheaper than GetPrivateData, and rules out vertex/index buffers
    static_cast<ID3D11Buffer*>(res)->GetDesc(&bd);
    if (bd.BindFlags != D3D11_BIND_CONSTANT_BUFFER || !bd.ByteWidth || bd.ByteWidth > kMaxShadowBytes) return nullptr;

    IUnknown* u = nullptr; UINT bytes = sizeof(u);
    if (SUCCEEDED(res->GetPrivateData(kCbShadowTag, &bytes, &u)) && u) {
        u->Release();                  // the buffer keeps its own reference
        return static_cast<CbShadow*>(u);
    }
    if (!create) return nullptr;

    CbShadow* s = new (std::nothrow) CbShadow();
    if (!s) return nullptr;
    s->size = bd.ByteWidth;
    s->res = res;
    s->dynamic = bd.Usage == D3D11_USAGE_DYNAMIC;
    s->pending = static_cast<uint8_t*>(_aligned_malloc(2 * (size_t)bd.ByteWidth, 16));
    if (!s->pending) { delete s; return nullptr; }
    memset(s->pending, 0, 2 * (size_t)bd.ByteWidth);
    s->last = s->pending + bd.ByteWidth;
    const HRESULT hr = res->SetPrivateDataInterface(kCbShadowTag, s);
    s->Release();                      // on success the buffer owns it now; on failure this frees it
    return SUCCEEDED(hr) ? s : nullptr;
}

inline bool CanTrack(const D3D11Ctx* c) { return !c->passthrough && !c->predicated && !g_cbUnsafe; }
inline void StopTracking() { InterlockedExchange(&g_cbUnsafe, 1); }

// ---- UploadOnlyWhenUsed ----
// A whole-buffer write only lands in `pending`. It reaches the GPU when a draw or dispatch has the buffer bound, or
// when something else is about to read or partly overwrite it. A write replaced before that is never uploaded.
// A dirty shadow holds a reference on its buffer, so it can still be uploaded after the game releases its own.
constexpr unsigned kStages = 6, kUseSlots = 14;      // VS HS DS GS PS CS
constexpr unsigned kCsStage = 5;
constexpr unsigned kSweepEvery = 60;                // Presents between sweeps for orphaned held writes
struct Uploads {
    CbShadow* bound[kStages][kUseSlots] = {};
    uint16_t  mask[kStages] = {};
    ID3D11Buffer* buffer[kStages][kUseSlots] = {};  // what `bound` was looked up from
    uint8_t   recheck = 0;                          // bit per stage: a write or a new binding since its last scan
    unsigned  presents = 0;
    std::vector<CbShadow*> dirty;
    void*     next[S_DiscardView1 + 1] = {};        // the hook (or original) each wrapper below forwards to
    bool      active = true;                        // false: stop holding writes back
};

inline bool Deferring(const D3D11Ctx* c) { return c->up && c->up->active && CanTrack(c); }

// Takes `s` off the dirty list. The caller releases s->res afterwards.
void Unlink(D3D11Ctx* c, CbShadow* s) {
    std::vector<CbShadow*>& d = c->up->dirty;
    d[s->dirtyIndex] = d.back(); d[s->dirtyIndex]->dirtyIndex = s->dirtyIndex; d.pop_back();
    s->dirty = false;
}
void DropDirty(D3D11Ctx* c, CbShadow* s) {
    if (!s->dirty) return;
    ID3D11Resource* r = s->res;
    Unlink(c, s); r->Release();        // may destroy the buffer and `s`
}
void MarkDirty(D3D11Ctx* c, CbShadow* s) {
    c->Count(D_Held);
    if (s->dirty) { c->Count(D_Replaced); c->stats.droppedStates++; return; }
    s->res->AddRef();
    s->dirty = true; s->dirtyIndex = c->up->dirty.size();
    c->up->recheck = (1u << kStages) - 1;           // it may be bound in any stage
    c->up->dirty.push_back(s);
}

// Uploads a held write now.
void Push(D3D11Ctx* c, CbShadow* s) {
    if (!s->dirty || s->mapped) return;
    ID3D11Resource* r = s->res;
    Unlink(c, s);
    const bool compare = g_cfg.d3d11SkipCB || g_cfg.d3d11Diag;
    const bool same = compare && s->Matches(s->pending);
    c->Count(D_Pushed);
    if (same) c->Count(D_PushedSame);
    if (same && g_cfg.d3d11SkipCB) c->stats.droppedStates++;
    else {
        c->Flush(S_Map);                                          // pending draws must see the old contents
        bool ok = true;
        if (s->dynamic) {
            D3D11_MAPPED_SUBRESOURCE m = {};
            ok = SUCCEEDED(O11(c, S_Map, Map, r, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m)) && m.pData;
            if (ok) { memcpy(m.pData, s->pending, s->size); O11(c, S_Unmap, Unmap, r, 0u); }
        } else {
            O11(c, S_UpdateSubresource, UpdateSubresource, r, 0u, nullptr, s->pending, s->size, 0u);
        }
        if (ok && compare) s->Remember(s->pending); else s->valid = false;
    }
    r->Release();                      // may destroy the buffer and `s`
}

// Before a draw or dispatch: upload what the stages it uses have bound.
void PushBound(D3D11Ctx* c, unsigned first, unsigned last) {
    Uploads* u = c->up;
    if (!u || u->dirty.empty()) return;
    for (unsigned st = first; st <= last; ++st) {
        if (!(u->recheck & (1u << st))) continue;   // nothing new since this stage was last scanned
        u->recheck &= (uint8_t)~(1u << st);
        unsigned bits = u->mask[st];
        for (unsigned i = 0; bits; ++i, bits >>= 1)
            if ((bits & 1) && u->bound[st][i]->dirty) Push(c, u->bound[st][i]);
    }
}

void PushAll(D3D11Ctx* c) {
    if (!c->up) return;
    for (size_t i = c->up->dirty.size(); i-- > 0;) Push(c, c->up->dirty[i]);
}

// Something else is about to write `res`: upload a held write first, then forget what the buffer holds.
void Settle(D3D11Ctx* c, ID3D11Resource* res) {
    if (CbShadow* s = ShadowOf(res, false)) { Push(c, s); s->valid = false; }
}
// Something is about to read `res`.
void Materialize(D3D11Ctx* c, ID3D11Resource* res) {
    if (c->up) if (CbShadow* s = ShadowOf(res, false)) Push(c, s);
}

void NoteBinding(Uploads* u, unsigned stage, UINT start, UINT num, ID3D11Buffer* const* pp, bool reread = false) {
    for (UINT i = 0; i < num && start + i < kUseSlots; ++i) {
        const UINT slot = start + i;
        ID3D11Buffer* b = pp ? pp[i] : nullptr;
        if (!reread && u->buffer[stage][slot] == b) continue;       // same buffer: no lookup needed
        u->buffer[stage][slot] = b;
        u->recheck |= (uint8_t)(1u << stage);
        CbShadow* s = b ? ShadowOf(b, true) : nullptr;
        u->bound[stage][slot] = s;
        if (s) u->mask[stage] |= (uint16_t)(1u << slot); else u->mask[stage] &= (uint16_t)~(1u << slot);
    }
}

// Reads the bindings back from the runtime (at hook time, after a state swap, after Present).
void ForgetBindings(Uploads* u) {
    memset(u->mask, 0, sizeof(u->mask));
    memset(u->bound, 0, sizeof(u->bound));
    memset(u->buffer, 0, sizeof(u->buffer));
}

void Requery(D3D11Ctx* c) {
    ID3D11DeviceContext* x = static_cast<ID3D11DeviceContext*>(c->self);
    ID3D11Buffer* b[kUseSlots];
#define RQ(Stage, Idx) x->Stage##GetConstantBuffers(0, kUseSlots, b); NoteBinding(c->up, Idx, 0, kUseSlots, b, true); \
    for (ID3D11Buffer* p : b) if (p) p->Release()
    RQ(VS, 0); RQ(HS, 1); RQ(DS, 2); RQ(GS, 3); RQ(PS, 4); RQ(CS, 5);
#undef RQ
}

// Gives up held writes for buffers only we still reference and nothing has bound: nobody can read them any more.
void Sweep(D3D11Ctx* c) {
    Uploads* u = c->up;
    if (!u) return;
    for (size_t i = u->dirty.size(); i-- > 0;) {
        CbShadow* s = u->dirty[i];
        s->res->AddRef();
        if (s->res->Release() != 1) continue;
        bool isBound = false;
        for (unsigned st = 0; st < kStages; ++st)
            for (unsigned k = 0; k < kUseSlots; ++k) isBound |= u->bound[st][k] == s;
        if (!isBound) DropDirty(c, s);
    }
}

void StopDeferring(D3D11Ctx* c) {
    if (!c->up) return;
    PushAll(c); c->up->active = false;
}
void FreeUploads(D3D11Ctx* c) {        // the context is going away: release references without uploading
    if (!c->up) return;
    while (!c->up->dirty.empty()) DropDirty(c, c->up->dirty.back());
    delete c->up; c->up = nullptr;
}

#define NEXT(Slot, ...) reinterpret_cast<Fn>(c->up->next[Slot])(__VA_ARGS__)
template <unsigned Slot, unsigned Stage>
void STDMETHODCALLTYPE H_UseSetCB(ID3D11DeviceContext* self, UINT start, UINT num, ID3D11Buffer* const* pp) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
    CTX11(); NoteBinding(c->up, Stage, start, num, pp);
    NEXT(Slot, self, start, num, pp);
}
template <unsigned Slot, unsigned Stage>
void STDMETHODCALLTYPE H_UseSetCB1(ID3D11DeviceContext1* self, UINT start, UINT num, ID3D11Buffer* const* pp,
        const UINT* first, const UINT* count) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext1*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
    D3D11Ctx* c = FromSelf<D3D11Ctx>(self); NoteBinding(c->up, Stage, start, num, pp);
    NEXT(Slot, self, start, num, pp, first, count);
}
void STDMETHODCALLTYPE H_UseDrawIndexed(ID3D11DeviceContext* self, UINT n, UINT start, INT base) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, UINT, UINT, INT);
    CTX11(); PushBound(c, 0, 4); NEXT(S_DrawIndexed, self, n, start, base);
}
void STDMETHODCALLTYPE H_UseDraw(ID3D11DeviceContext* self, UINT n, UINT start) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, UINT, UINT);
    CTX11(); PushBound(c, 0, 4); NEXT(S_Draw, self, n, start);
}
void STDMETHODCALLTYPE H_UseDrawIndexedInstanced(ID3D11DeviceContext* self, UINT n, UINT inst, UINT start, INT base, UINT first) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
    CTX11(); PushBound(c, 0, 4); NEXT(S_DrawIndexedInstanced, self, n, inst, start, base, first);
}
void STDMETHODCALLTYPE H_UseDrawInstanced(ID3D11DeviceContext* self, UINT n, UINT inst, UINT start, UINT first) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
    CTX11(); PushBound(c, 0, 4); NEXT(S_DrawInstanced, self, n, inst, start, first);
}
void STDMETHODCALLTYPE H_UseDrawAuto(ID3D11DeviceContext* self) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*);
    CTX11(); PushBound(c, 0, 4); NEXT(S_DrawAuto, self);
}
template <unsigned Slot, unsigned First, unsigned Last>   // indirect draws and DispatchIndirect share a signature
void STDMETHODCALLTYPE H_UseIndirect(ID3D11DeviceContext* self, ID3D11Buffer* args, UINT off) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
    CTX11(); PushBound(c, First, Last); NEXT(Slot, self, args, off);
}
void STDMETHODCALLTYPE H_UseDispatch(ID3D11DeviceContext* self, UINT x, UINT y, UINT z) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, UINT, UINT, UINT);
    CTX11(); PushBound(c, kCsStage, kCsStage); NEXT(S_Dispatch, self, x, y, z);
}
void STDMETHODCALLTYPE H_UseExecuteCommandList(ID3D11DeviceContext* self, ID3D11CommandList* cl, BOOL restore) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
    CTX11(); PushAll(c);               // the list may read any buffer
    NEXT(S_ExecuteCommandList, self, cl, restore);
    if (!restore) ForgetBindings(c->up);
}
void STDMETHODCALLTYPE H_UseClearState(ID3D11DeviceContext* self) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*);
    CTX11(); NEXT(S_ClearState, self);
    ForgetBindings(c->up);
    Sweep(c);
}
void STDMETHODCALLTYPE H_UseSwapState(ID3D11DeviceContext1* self, ID3DDeviceContextState* st, ID3DDeviceContextState** prev) {
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext1*, ID3DDeviceContextState*, ID3DDeviceContextState**);
    D3D11Ctx* c = FromSelf<D3D11Ctx>(self); NEXT(S_SwapDeviceContextState, self, st, prev);
    Requery(c);
}
#undef NEXT

// Wraps whatever is in the vtable, so it must be installed after every other hook.
void InstallDeferHooks(D3D11Ctx* c) {
    c->up = new (std::nothrow) Uploads();
    if (!c->up) return;
#define WR(Slot, ...) c->up->next[Slot] = c->vt[Slot]; c->vt[Slot] = reinterpret_cast<void*>(&__VA_ARGS__)
#define CB(Stage, Idx) WR(S_##Stage##SetConstantBuffers, H_UseSetCB<S_##Stage##SetConstantBuffers, Idx>); \
    WR(S_##Stage##SetCB1, H_UseSetCB1<S_##Stage##SetCB1, Idx>)
    CB(VS, 0); CB(HS, 1); CB(DS, 2); CB(GS, 3); CB(PS, 4); CB(CS, 5);
    WR(S_DrawIndexed, H_UseDrawIndexed); WR(S_Draw, H_UseDraw);
    WR(S_DrawIndexedInstanced, H_UseDrawIndexedInstanced); WR(S_DrawInstanced, H_UseDrawInstanced);
    WR(S_DrawAuto, H_UseDrawAuto);
    WR(S_DrawIndexedInstancedIndirect, H_UseIndirect<S_DrawIndexedInstancedIndirect, 0, 4>);
    WR(S_DrawInstancedIndirect, H_UseIndirect<S_DrawInstancedIndirect, 0, 4>);
    WR(S_Dispatch, H_UseDispatch); WR(S_DispatchIndirect, H_UseIndirect<S_DispatchIndirect, 5, 5>);
    WR(S_ExecuteCommandList, H_UseExecuteCommandList); WR(S_ClearState, H_UseClearState);
    WR(S_SwapDeviceContextState, H_UseSwapState);
#undef CB
#undef WR
}

HRESULT STDMETHODCALLTYPE H_Map(ID3D11DeviceContext* self, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags,
        D3D11_MAPPED_SUBRESOURCE* out) {
    CTX11();
    if (type == D3D11_MAP_WRITE_DISCARD && sub == 0 && flags == 0 && out && CanTrack(c)) {
        if (CbShadow* s = ShadowOf(res, true)) {
            if (s->mapped) return E_INVALIDARG;                   // as the runtime does for a double Map
            s->mapped = true;
            s->brokeBatch = c->blk.batchType != BatchType::None;
            if (!g_cfg.d3d11SkipCB && !Deferring(c)) c->Flush(S_Map);   // otherwise the upload decides
            out->pData = s->pending; out->RowPitch = out->DepthPitch = s->size;
            return S_OK;
        }
    }
    c->Flush(S_Map);
    if (type != D3D11_MAP_READ) Settle(c, res);                   // e.g. WRITE_NO_OVERWRITE
    else Materialize(c, res);
    return O11(c, S_Map, Map, res, sub, type, flags, out);
}

void STDMETHODCALLTYPE H_Unmap(ID3D11DeviceContext* self, ID3D11Resource* res, UINT sub) {
    CTX11();
    CbShadow* s = sub == 0 ? ShadowOf(res, false) : nullptr;
    if (!s || !s->mapped) { O11(c, S_Unmap, Unmap, res, sub); return; }
    s->mapped = false;
    if (Deferring(c)) { c->Count(U_Map); MarkDirty(c, s); return; }
    DropDirty(c, s);                                              // this write supersedes a held one
    const bool same = s->Matches(s->pending);
    c->Count(U_Map);
    if (same) {
        c->Count(U_MapSame);
        if (s->brokeBatch) c->Count(U_MapSameBroke);
        if (g_cfg.d3d11SkipCB && CanTrack(c)) { c->stats.droppedStates++; return; }
    }
    c->Flush(S_Map);                                              // pending draws must see the old contents
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(O11(c, S_Map, Map, res, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m)) || !m.pData) { s->valid = false; return; }
    memcpy(m.pData, s->pending, s->size);
    O11(c, S_Unmap, Unmap, res, 0u);
    s->Remember(s->pending);
}

// Common part of UpdateSubresource and UpdateSubresource1. Returns true if the call must be swallowed.
bool FilterUpdate(D3D11Ctx* c, unsigned slot, ID3D11Resource* res, UINT sub, const D3D11_BOX* box, const void* data) {
    CbShadow* s = (sub == 0 && !box && data && CanTrack(c)) ? ShadowOf(res, true) : nullptr;
    if (!s) { c->Flush(slot); Settle(c, res); return false; }     // partial update, not a CB, or untrackable
    if (Deferring(c) && !s->dynamic) {                            // (on a DYNAMIC buffer the call is invalid)
        memcpy(s->pending, data, s->size);
        c->Count(U_Upd); MarkDirty(c, s);
        return true;
    }
    DropDirty(c, s);
    const bool same = s->Matches(data);
    c->Count(U_Upd);
    if (same) {
        c->Count(U_UpdSame);
        if (c->blk.batchType != BatchType::None) c->Count(U_UpdSameBroke);
        if (g_cfg.d3d11SkipCB) { c->stats.droppedStates++; return true; }
    }
    c->Flush(slot);
    s->Remember(data);
    return false;
}

void STDMETHODCALLTYPE H_UpdateSubresource(ID3D11DeviceContext* self, ID3D11Resource* res, UINT sub, const D3D11_BOX* box,
        const void* data, UINT rowPitch, UINT depthPitch) {
    CTX11();
    if (FilterUpdate(c, S_UpdateSubresource, res, sub, box, data)) return;
    O11(c, S_UpdateSubresource, UpdateSubresource, res, sub, box, data, rowPitch, depthPitch);
}

void STDMETHODCALLTYPE H_UpdateSubresource1(ID3D11DeviceContext1* self, ID3D11Resource* res, UINT sub, const D3D11_BOX* box,
        const void* data, UINT rowPitch, UINT depthPitch, UINT copyFlags) {
    D3D11Ctx* c = FromSelf<D3D11Ctx>(self);
    if (FilterUpdate(c, S_UpdateSubresource1, res, sub, box, data)) return;
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT, UINT);
    reinterpret_cast<Fn>(c->origVt[S_UpdateSubresource1])(self, res, sub, box, data, rowPitch, depthPitch, copyFlags);
}

void STDMETHODCALLTYPE H_CopyResource(ID3D11DeviceContext* self, ID3D11Resource* dst, ID3D11Resource* src) {
    CTX11();
    Materialize(c, src); c->Flush(S_CopyResource); Settle(c, dst);
    O11(c, S_CopyResource, CopyResource, dst, src);
}

void STDMETHODCALLTYPE H_CopySubresourceRegion(ID3D11DeviceContext* self, ID3D11Resource* dst, UINT dstSub, UINT x, UINT y,
        UINT z, ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box) {
    CTX11();
    Materialize(c, src); c->Flush(S_CopySubresourceRegion); Settle(c, dst);
    O11(c, S_CopySubresourceRegion, CopySubresourceRegion, dst, dstSub, x, y, z, src, srcSub, box);
}

void STDMETHODCALLTYPE H_CopySubresourceRegion1(ID3D11DeviceContext1* self, ID3D11Resource* dst, UINT dstSub, UINT x, UINT y,
        UINT z, ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box, UINT copyFlags) {
    D3D11Ctx* c = FromSelf<D3D11Ctx>(self);
    Materialize(c, src); c->Flush(S_CopySubresourceRegion1); Settle(c, dst);
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT,
                                         const D3D11_BOX*, UINT);
    reinterpret_cast<Fn>(c->origVt[S_CopySubresourceRegion1])(self, dst, dstSub, x, y, z, src, srcSub, box, copyFlags);
}

void STDMETHODCALLTYPE H_CopyStructureCount(ID3D11DeviceContext* self, ID3D11Buffer* dst, UINT off,
        ID3D11UnorderedAccessView* src) {
    CTX11();
    c->Flush(S_CopyStructureCount); Settle(c, dst);
    O11(c, S_CopyStructureCount, CopyStructureCount, dst, off, src);
}

void STDMETHODCALLTYPE H_DiscardResource(ID3D11DeviceContext1* self, ID3D11Resource* res) {
    D3D11Ctx* c = FromSelf<D3D11Ctx>(self);
    c->Flush(S_DiscardResource); Settle(c, res);
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext1*, ID3D11Resource*);
    reinterpret_cast<Fn>(c->origVt[S_DiscardResource])(self, res);
}

void STDMETHODCALLTYPE H_SetPredication(ID3D11DeviceContext* self, ID3D11Predicate* p, BOOL value) {
    CTX11();
    c->Flush(S_SetPredication);
    if (p) PushAll(c);                 // uploads issued under predication could be discarded
    O11(c, S_SetPredication, SetPredication, p, value);
    c->predicated = p != nullptr;
    InterlockedIncrement(&g_cbGen);
}

// Immediate contexts only: deferred writes are covered by the generation bump in H_ExecuteCommandList.
void InstallUploadHooks(D3D11Ctx* c) {
#define UP(Slot, Fn) c->vt[Slot] = reinterpret_cast<void*>(&Fn)
    UP(S_Map, H_Map); UP(S_Unmap, H_Unmap);
    UP(S_UpdateSubresource, H_UpdateSubresource); UP(S_UpdateSubresource1, H_UpdateSubresource1);
    UP(S_CopyResource, H_CopyResource); UP(S_CopySubresourceRegion, H_CopySubresourceRegion);
    UP(S_CopySubresourceRegion1, H_CopySubresourceRegion1); UP(S_CopyStructureCount, H_CopyStructureCount);
    UP(S_DiscardResource, H_DiscardResource); UP(S_SetPredication, H_SetPredication);
#undef UP
}

// QueryInterface: a SUCCESSFUL query for an interface outside {IUnknown, DeviceChild, DeviceContext 1-4, UserDefinedAnnotation,
// Multithread} exposes calls we don't intercept -> switch this context to pass-through. Failed queries are ignored.
HRESULT STDMETHODCALLTYPE H_QueryInterface(ID3D11DeviceContext* self, REFIID riid, void** pp) {
    CTX11();
    D3D11Ctx* cc = c;
    const HRESULT hr = reinterpret_cast<QIFn>(cc->origVt[S_QI])(self, riid, pp);
    // Only a QI that SUCCEEDS can expose methods we do not see. Failed ones are probes (wrappers and overlays such as
    // Special K ask for private / newer GUIDs to detect each other) and must not cost the game its coalescing.
    if (SUCCEEDED(hr) && !cc->passthrough) {
        if (IsEqualIID(riid, __uuidof(ID3D11Multithread))) {
            StopDeferring(cc);                         // the held-write list is not thread-safe
            cc->mtSeen = true;                         // harmless until protection is actually switched on: polled per Present
        } else if (!(IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(ID3D11DeviceChild)) ||
                     IsEqualIID(riid, __uuidof(ID3D11DeviceContext))  || IsEqualIID(riid, __uuidof(ID3D11DeviceContext1)) ||
                     IsEqualIID(riid, __uuidof(ID3D11DeviceContext2)) || IsEqualIID(riid, __uuidof(ID3D11DeviceContext3)) ||
                     IsEqualIID(riid, __uuidof(ID3D11DeviceContext4)) || IsEqualIID(riid, __uuidof(ID3DUserDefinedAnnotation)))) {
            StopDeferring(cc); cc->Flush(); cc->passthrough = true; StopTracking();
            LogGuid("D3D11 context handed out an interface we do not intercept (coalescing disabled for it):", riid);
        }
    }
    return hr;
}

ULONG STDMETHODCALLTYPE H_Release(ID3D11DeviceContext* self) {
    CTX11();
    typedef ULONG (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*);
    Fn addRef = reinterpret_cast<Fn>(c->origVt[S_AddRef]);
    Fn rel    = reinterpret_cast<Fn>(c->origVt[S_Release]);
    D3D11Ctx* cc = c;
    if (addRef(self) == 2) {                       // ours is the last reference: this Release destroys the object
        PushAll(cc);                               // the runtime may hand this immediate context out again
        cc->Flush(); cc->PublishStats();
        rel(self);                                 // drop the temporary reference
        *reinterpret_cast<void***>(self) = cc->origVt;   // runtime teardown must see its own, unpatched vtable
        const ULONG r = rel(self);
        if (r == 0) { FreeUploads(cc); g_pool.Free(cc); }
        else { cc->InvalidateAll(); *reinterpret_cast<void***>(self) = cc->vt; }   // another thread grabbed a ref meanwhile: stay hooked
        return r;
    }
    rel(self);                                     // drop the temporary reference
    const ULONG r = rel(self);
    if (r == 0) { FreeUploads(cc); g_pool.Free(cc); }  // refcount did not look like we expected: still reclaim the slot
    return r;
}

// ---- ID3D11Device: make every deferred context hooked too ----
ULONG STDMETHODCALLTYPE H_DevRelease(ID3D11Device* self) {
    D3D11DevCtx* d = FromSelf<D3D11DevCtx>(self);
    typedef ULONG (STDMETHODCALLTYPE* Fn)(ID3D11Device*);
    Fn addRef = reinterpret_cast<Fn>(d->origVt[S_AddRef]);
    Fn rel    = reinterpret_cast<Fn>(d->origVt[S_Release]);
    D3D11DevCtx* dd = d;
    if (addRef(self) == 2) {
        rel(self);
        *reinterpret_cast<void***>(self) = dd->origVt;
        const ULONG r = rel(self);
        if (r == 0) g_devs.Free(dd);
        else *reinterpret_cast<void***>(self) = dd->vt;
        return r;
    }
    rel(self);
    const ULONG r = rel(self);
    if (r == 0) g_devs.Free(dd);
    return r;
}

void* HookContext(ID3D11DeviceContext* ctx);

HRESULT STDMETHODCALLTYPE H_CreateVertexShader(ID3D11Device* self, const void* code, SIZE_T len,
        ID3D11ClassLinkage* linkage, ID3D11VertexShader** out) {
    D3D11DevCtx* d = FromSelf<D3D11DevCtx>(self);
    typedef HRESULT (STDMETHODCALLTYPE* Fn)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
    const HRESULT hr = reinterpret_cast<Fn>(d->origVt[D_CreateVertexShader])(self, code, len, linkage, out);
    if (hr == S_OK && out && *out) {
        // always written (0 or 1): the runtime may hand back an existing object for identical bytecode
        const uint8_t tag = LacksInstanceId(code, len) ? 1 : 0;
        (*out)->SetPrivateData(kInstSafeTag, sizeof(tag), &tag);
    }
    return hr;
}

template <class Dev, class Ctx, unsigned Slot>
HRESULT STDMETHODCALLTYPE H_CreateDeferred(Dev* self, UINT flags, Ctx** pp) {
    D3D11DevCtx* d = FromSelf<D3D11DevCtx>(self);
    typedef HRESULT (STDMETHODCALLTYPE* Fn)(Dev*, UINT, Ctx**);
    const HRESULT hr = reinterpret_cast<Fn>(d->origVt[Slot])(self, flags, pp);
    if (SUCCEEDED(hr) && pp && *pp) HookContext(*pp);
    return hr;
}

D3D11DevCtx* HookDevice(ID3D11Device* dev) {
    if (!dev) return nullptr;
    if (D3D11DevCtx* e = g_devs.Find(*reinterpret_cast<void**>(dev))) return e;
    D3D11DevCtx* d = g_devs.AllocHidden();
    if (!d) { LogText("D3D11 device pool exhausted - CreateDeferredContext not intercepted for this device"); return nullptr; }
    d->dev = dev;
    const size_t n = CloneVtable(dev, d->vt, &d->origVt, kMaxVtSlots);
    if (n < 43) { g_devs.Free(d); return nullptr; }
    d->vt[S_Release] = reinterpret_cast<void*>(&H_DevRelease);
    d->vt[D_CreateVertexShader] = reinterpret_cast<void*>(&H_CreateVertexShader);
    d->vt[D_CreateDeferredContext] = reinterpret_cast<void*>(&H_CreateDeferred<ID3D11Device,  ID3D11DeviceContext,  D_CreateDeferredContext>);
    if (n > D_CreateDeferredContext1)
        d->vt[D_CreateDeferredContext1] = reinterpret_cast<void*>(&H_CreateDeferred<ID3D11Device1, ID3D11DeviceContext1, D_CreateDeferredContext1>);
    if (n > D_CreateDeferredContext2)
        d->vt[D_CreateDeferredContext2] = reinterpret_cast<void*>(&H_CreateDeferred<ID3D11Device2, ID3D11DeviceContext2, D_CreateDeferredContext2>);
    if (n > D_CreateDeferredContext3)
        d->vt[D_CreateDeferredContext3] = reinterpret_cast<void*>(&H_CreateDeferred<ID3D11Device3, ID3D11DeviceContext3, D_CreateDeferredContext3>);
    g_devs.Publish(d);
    *reinterpret_cast<void***>(dev) = d->vt;
    LogText("D3D11 device hooked (CreateVertexShader, CreateDeferredContext/1/2/3 intercepted)");
    return d;
}

// ---------------------------------------------------------------------------------------------------
// Frame boundary: find the game's REAL swap chain from the back-buffer render target
// (RTV -> resource -> IDXGISurface::GetParent(IDXGISwapChain)). No dummy window / dummy swap chain, which
// confused tools that track swap chains (e.g. Special K) and broke alt-tab.
// ---------------------------------------------------------------------------------------------------
volatile LONG g_swapFound = 0, g_swapTries = 0;

void TryDiscoverSwapChain(UINT n, ID3D11RenderTargetView* const* rtv) {
    if (g_swapFound || !rtv) return;
    const LONG t = InterlockedIncrement(&g_swapTries);
    if (t > 2000 && (t & 63)) return;                       // keep trying for the whole session, but cheaply
    for (UINT i = 0; i < n && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (!rtv[i]) continue;
        ID3D11Resource* res = nullptr;
        rtv[i]->GetResource(&res);
        if (!res) continue;
        IDXGISurface* surf = nullptr;
        if (SUCCEEDED(res->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(&surf))) && surf) {
            IDXGISwapChain* sc = nullptr;
            if (SUCCEEDED(surf->GetParent(__uuidof(IDXGISwapChain), reinterpret_cast<void**>(&sc))) && sc) {
                if (InterlockedExchange(&g_swapFound, 1) == 0) {
                    InstallDxgiPresentHook(sc);
                    LogText("swap chain discovered via back-buffer render target; Present hook installed (no dummy window)");
                }
                sc->Release();
            }
            surf->Release();
        }
        res->Release();
    }
}

void STDMETHODCALLTYPE H_OMSetRenderTargets(ID3D11DeviceContext* self, UINT n, ID3D11RenderTargetView* const* ppRTV,
        ID3D11DepthStencilView* dsv) {
    CTX11();
    c->Flush(S_OMSetRenderTargets);
    O11(c, S_OMSetRenderTargets, OMSetRenderTargets, n, ppRTV, dsv);
    c->ForgetSrv();
    if (n && ppRTV) c->InvalidateIA();   // a BUFFER render-target view also unbinds that buffer from VB/IB inside the runtime
    // Also from deferred contexts: some engines only ever bind the back buffer there. One-time, guarded by g_swapFound.
    TryDiscoverSwapChain(n, ppRTV);
}

void STDMETHODCALLTYPE H_OMSetRTAndUAV(ID3D11DeviceContext* self, UINT n, ID3D11RenderTargetView* const* ppRTV,
        ID3D11DepthStencilView* dsv, UINT uavStart, UINT uavCount, ID3D11UnorderedAccessView* const* ppUAV, const UINT* counts) {
    CTX11();
    c->Flush(S_OMSetRTAndUAV);
    O11(c, S_OMSetRTAndUAV, OMSetRenderTargetsAndUnorderedAccessViews, n, ppRTV, dsv, uavStart, uavCount, ppUAV, counts);
    c->InvalidateIA();
    if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) TryDiscoverSwapChain(n, ppRTV);
}

// ---------------- CB / SRV deduplication (and its diagnostics) ----------------
// Returns true if the call must be swallowed.
bool FilterBind(D3D11Ctx* c, unsigned slot, bool dedup, bool same, unsigned calls, unsigned sameK, unsigned brokeK) {
    c->Count(calls);
    if (same) {
        c->Count(sameK);
        if (dedup) { c->stats.droppedStates++; return true; }
        if (c->blk.batchType != BatchType::None) c->Count(brokeK);
    }
    c->Flush(slot);
    return false;
}

template <unsigned Slot, unsigned Stage>
void STDMETHODCALLTYPE H_SetCB(ID3D11DeviceContext* self, UINT start, UINT num, ID3D11Buffer* const* pp) {
    CTX11();
    CbStage& s = c->cb[Stage];
    const bool ok = !c->passthrough && CbStage::Cacheable(start, num, pp, nullptr, nullptr);
    if (FilterBind(c, Slot, g_cfg.d3d11CBDedup, ok && s.Same(start, num, pp, nullptr, nullptr), B_CB, B_CBSame, B_CBSameBroke)) return;
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
    reinterpret_cast<Fn>(c->origVt[Slot])(self, start, num, pp);
    if (ok) s.Store(start, num, pp, nullptr, nullptr); else s.Forget(start, num);
}

template <unsigned Slot, unsigned Stage>
void STDMETHODCALLTYPE H_SetCB1(ID3D11DeviceContext1* self, UINT start, UINT num, ID3D11Buffer* const* pp,
        const UINT* first, const UINT* count) {
    D3D11Ctx* c = FromSelf<D3D11Ctx>(self);
    CbStage& s = c->cb[Stage];
    const bool ok = !c->passthrough && CbStage::Cacheable(start, num, pp, first, count);
    if (FilterBind(c, Slot, g_cfg.d3d11CBDedup, ok && s.Same(start, num, pp, first, count), B_CB1, B_CB1Same, B_CB1SameBroke)) return;
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext1*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
    reinterpret_cast<Fn>(c->origVt[Slot])(self, start, num, pp, first, count);
    if (ok) s.Store(start, num, pp, first, count); else s.Forget(start, num);
}

template <unsigned Slot, unsigned Stage>
void STDMETHODCALLTYPE H_SetSRV(ID3D11DeviceContext* self, UINT start, UINT num, ID3D11ShaderResourceView* const* pp) {
    CTX11();
    SrvStage& s = c->srv[Stage];
    const bool ok = !c->passthrough && SrvStage::Cacheable(start, num, pp);
    if (FilterBind(c, Slot, g_cfg.d3d11SRVDedup, ok && s.Same(start, num, pp), B_SRV, B_SRVSame, B_SRVSameBroke)) return;
    typedef void (STDMETHODCALLTYPE* Fn)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
    reinterpret_cast<Fn>(c->origVt[Slot])(self, start, num, pp);
    if (ok) s.Store(start, num, pp); else s.Forget(start, num);
}

void InstallSrvHooks(D3D11Ctx* c) {
#define SR(Stage, Idx) c->vt[S_##Stage##SetShaderResources] = reinterpret_cast<void*>(&H_SetSRV<S_##Stage##SetShaderResources, Idx>)
    SR(VS, 0); SR(PS, 1); SR(GS, 2); SR(HS, 3); SR(DS, 4); SR(CS, 5);
#undef SR
}

void InstallCbHooks(D3D11Ctx* c) {
#define CB(Stage, Idx) \
    c->vt[S_##Stage##SetConstantBuffers] = reinterpret_cast<void*>(&H_SetCB<S_##Stage##SetConstantBuffers, Idx>); \
    c->vt[S_##Stage##SetCB1] = reinterpret_cast<void*>(&H_SetCB1<S_##Stage##SetCB1, Idx>)
    CB(VS, 0); CB(PS, 1); CB(GS, 2); CB(HS, 3); CB(DS, 4); CB(CS, 5);
#undef CB
}

// Config suggestion from session totals. Heuristic: it counts how often each feature acts, it does not measure FPS.
// A feature that is switched off and therefore cannot be observed is reported as "not measured", never as useless.
void Suggest(const char* section, const char* key, int now, int verdict /* -1 = no verdict */, const char* why, double pct) {
    char m[256];
    char reason[128];
    snprintf(reason, sizeof(reason), why, pct);
    snprintf(m, sizeof(m), "suggest [%s] %s=%d   ; %s", section, key, verdict < 0 ? now : verdict, reason);
    LogText(m);
}

void LogSuggestion(const unsigned long long* t) {
    constexpr unsigned long long kMinDraws = 500000, kMinBinds = 100000;
    unsigned long long draws = 0;
    for (unsigned k = K_Map; k <= K_Other; ++k) draws += t[k];          // draws that ended a batch ...
    const unsigned long long inst = t[M_InstIndex] + t[M_InstRange];
    const unsigned long long merged = t[M_Draw] + t[M_Indexed] + inst;
    draws += merged;                                                      // ... plus draws merged into one
    const bool mergeOn = g_cfg.d3d11MergeDraws != 0;
    if (mergeOn && draws < kMinDraws) return;                             // not enough gameplay yet

    LogText("suggested FastBatch.ini for this game (from activity counts, not an FPS measurement):");
    auto pc = [](unsigned long long a, unsigned long long b) { return b ? 100.0 * (double)a / (double)b : 0.0; };

    const double m = pc(merged, draws);
    Suggest("FastBatch", "D3D11_MergeDraws", mergeOn, mergeOn ? m >= 0.1 : -1,
            mergeOn ? "%.2f%% of draws merged" : "not measured while off", m);

    const bool instOn = mergeOn && g_cfg.d3d11Instanced;
    const double i = pc(inst, draws);
    Suggest("D3D11", "InstancedBatching", g_cfg.d3d11Instanced, instOn ? i >= 0.1 : -1,
            instOn ? "%.2f%% of draws merged by it" : "not measured while off", i);

    const bool rangeOn = instOn && g_cfg.d3d11InstanceRange;
    const double r = pc(t[M_InstRange], draws);
    Suggest("D3D11", "InstanceRangeMerge", g_cfg.d3d11InstanceRange, rangeOn ? r >= 0.1 : -1,
            rangeOn ? "%.2f%% of draws merged by it" : "not measured while off", r);

    const unsigned long long cbCalls = t[B_CB] + t[B_CB1];
    const double cbSame = pc(t[B_CBSame] + t[B_CB1Same], cbCalls);
    Suggest("D3D11", "ConstantBufferDedup", g_cfg.d3d11CBDedup, cbCalls >= kMinBinds ? cbSame >= 1.0 : -1,
            cbCalls >= kMinBinds ? "%.2f%% of binds redundant" : "too few binds to matter", cbSame);

    const double srvSame = pc(t[B_SRVSame], t[B_SRV]);
    Suggest("D3D11", "ShaderResourceDedup", g_cfg.d3d11SRVDedup, t[B_SRV] >= kMinBinds ? srvSame >= 1.0 : -1,
            t[B_SRV] >= kMinBinds ? "%.2f%% of binds redundant" : "too few binds to matter", srvSame);

    const bool deferOn = g_cfg.d3d11DeferCB != 0;
    const unsigned long long writes = t[U_Map] + t[U_Upd];
    const unsigned long long checked = deferOn ? t[D_Pushed] : writes;
    Suggest("D3D11", "SkipUnchangedConstants", g_cfg.d3d11SkipCB, -1 /* only a frame-time test can tell */,
            "%.2f%% of uploads unchanged; compare frame times", pc(deferOn ? t[D_PushedSame] : t[U_MapSame] + t[U_UpdSame], checked));
    const unsigned long long avoided = t[D_Held] > t[D_Pushed] ? t[D_Held] - t[D_Pushed] : 0;
    Suggest("D3D11", "UploadOnlyWhenUsed", g_cfg.d3d11DeferCB, -1,
            deferOn ? "%.2f%% of writes not uploaded so far; compare frame times" : "not measured while off", pc(avoided, t[D_Held]));

    LogText("suggest [D3D11] Diagnostics=0   ; turn off again after reading this");
}

void LogDiag() {
    static uint64_t lastTick;                       // Present thread only
    const uint64_t now = GetTickCount64();
    if (now - lastTick < 5000) return;
    lastTick = now;
    unsigned long long v[kDiagCount], any = 0;
    for (unsigned i = 0; i < kDiagCount; ++i) { v[i] = (unsigned long long)InterlockedExchange64(&g_diag[i], 0); any |= v[i]; }
    if (!any) return;
    char m[512];
    snprintf(m, sizeof(m), "diag batch ended by | Map %llu | CB %llu | SRV %llu | Sampler %llu | Shader %llu | IA %llu | State %llu | "
             "Target %llu | Copy/Update %llu | NextDraw %llu | FrameEnd %llu | Other %llu",
             v[K_Map], v[K_CB], v[K_SRV], v[K_Sampler], v[K_Shader], v[K_IA], v[K_State], v[K_Target], v[K_Resource],
             v[K_Draw], v[K_FrameEnd], v[K_Other]);
    LogText(m);
    snprintf(m, sizeof(m), "diag merged draws | Draw %llu | DrawIndexed %llu | Instanced(indices) %llu | Instanced(instances) %llu | "
             "refused by VS %llu", v[M_Draw], v[M_Indexed], v[M_InstIndex], v[M_InstRange], v[M_InstRefused]);
    LogText(m);
    snprintf(m, sizeof(m), "diag binds | CB calls %llu, redundant %llu, redundant that ended a batch %llu | SRV calls %llu, "
             "redundant %llu, redundant that ended a batch %llu | CB1 calls %llu, redundant %llu, redundant that ended a batch %llu",
             v[B_CB], v[B_CBSame], v[B_CBSameBroke], v[B_SRV], v[B_SRVSame], v[B_SRVSameBroke], v[B_CB1],
             v[B_CB1Same], v[B_CB1SameBroke]);
    LogText(m);
    snprintf(m, sizeof(m), "diag constant uploads | Map %llu, unchanged %llu, unchanged that ended a batch %llu | "
             "UpdateSubresource %llu, unchanged %llu, unchanged that ended a batch %llu",
             v[U_Map], v[U_MapSame], v[U_MapSameBroke], v[U_Upd], v[U_UpdSame], v[U_UpdSameBroke]);
    LogText(m);
    if (g_cfg.d3d11DeferCB) {          // unchanged uploads are then judged when a draw needs them, not when written
        snprintf(m, sizeof(m), "diag deferred uploads | writes held %llu | replaced before use %llu | uploaded %llu, "
                 "of those unchanged %llu", v[D_Held], v[D_Replaced], v[D_Pushed], v[D_PushedSame]);
        LogText(m);
    }

    static unsigned long long total[kDiagCount];    // whole session
    static unsigned interval;
    for (unsigned i = 0; i < kDiagCount; ++i) total[i] += v[i];
    if (++interval % 12 == 0) LogSuggestion(total);  // about once a minute, so the latest one is near the end of the log
}

void* HookContext(ID3D11DeviceContext* ctx) {
    if (!ctx) return ctx;
    if (g_pool.Find(*reinterpret_cast<void**>(ctx))) return ctx;
    D3D11Ctx* c = g_pool.AllocHidden();
    if (!c) {
        const LONG n = InterlockedIncrement(&g_poolFull);
        if ((n & (n - 1)) == 0)        // 1st, 2nd, 4th, 8th ... occurrence: do not flood the log
            LogCounters("D3D11 context pool exhausted - contexts left unhooked | pool size | unhooked so far", FB_D3D11_MAX_CTX, (uint64_t)n, 0, 0);
        return ctx;
    }
    c->self = ctx;
    const size_t nSlots = CloneVtable(ctx, c->vt, &c->origVt, kMaxVtSlots);
    if (nSlots < 115) { g_pool.Free(c); return ctx; }
    c->deferred = ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED;   // still the original vtable here
    c->InvalidateAll();
    c->sampleMask = 0xFFFFFFFFu; for (int i = 0; i < 4; ++i) c->bf[i] = 1.f;

    c->vt[S_QI]       = reinterpret_cast<void*>(&H_QueryInterface);
    c->vt[S_Release]  = reinterpret_cast<void*>(&H_Release);
    c->vt[S_OMSetRenderTargets] = reinterpret_cast<void*>(&H_OMSetRenderTargets);
    c->vt[S_DrawIndexed] = reinterpret_cast<void*>(&H_DrawIndexed);
    c->vt[S_Draw]        = reinterpret_cast<void*>(&H_Draw);
    c->vt[S_DrawIndexedInstanced] = reinterpret_cast<void*>(&H_DrawIndexedInstanced);
    c->vt[S_VSSetShader] = reinterpret_cast<void*>(&H_VSSetShader);
    c->vt[S_PSSetShader] = reinterpret_cast<void*>(&H_PSSetShader);
    c->vt[S_GSSetShader] = reinterpret_cast<void*>(&H_GSSetShader);
    c->vt[S_HSSetShader] = reinterpret_cast<void*>(&H_HSSetShader);
    c->vt[S_DSSetShader] = reinterpret_cast<void*>(&H_DSSetShader);
    c->vt[S_IASetInputLayout]        = reinterpret_cast<void*>(&H_IASetInputLayout);
    c->vt[S_IASetPrimitiveTopology]  = reinterpret_cast<void*>(&H_IASetPrimitiveTopology);
    c->vt[S_IASetVertexBuffers]      = reinterpret_cast<void*>(&H_IASetVertexBuffers);
    c->vt[S_IASetIndexBuffer]        = reinterpret_cast<void*>(&H_IASetIndexBuffer);
    c->vt[S_OMSetBlendState]         = reinterpret_cast<void*>(&H_OMSetBlendState);
    c->vt[S_OMSetDepthStencilState]  = reinterpret_cast<void*>(&H_OMSetDepthStencilState);
    c->vt[S_RSSetState]              = reinterpret_cast<void*>(&H_RSSetState);
    c->vt[S_ExecuteCommandList]      = reinterpret_cast<void*>(&H_ExecuteCommandList);
    c->vt[S_ClearState]              = reinterpret_cast<void*>(&H_ClearState);
    c->vt[S_FinishCommandList]       = reinterpret_cast<void*>(&H_FinishCommandList);
    c->vt[S_SwapDeviceContextState]  = reinterpret_cast<void*>(&H_SwapDeviceContextState);

    // Flush-then-forward (superset of the spec's table; Unmap intentionally excluded - Map already flushed).
#define F11(Slot, Name) FB_PATCH_FLUSH(D3D11Ctx, c, Slot, ID3D11DeviceContext, Name)
#define D11(Slot, Name) FB_PATCH_FLUSH_DRAW(D3D11Ctx, c, Slot, ID3D11DeviceContext, Name)
#define I11(Slot, Name) FB_PATCH_FLUSH_IA(D3D11Ctx, c, Slot, ID3D11DeviceContext, Name)
    F11(S_VSSetConstantBuffers, VSSetConstantBuffers); F11(S_HSSetConstantBuffers, HSSetConstantBuffers);
    F11(S_DSSetConstantBuffers, DSSetConstantBuffers); F11(S_GSSetConstantBuffers, GSSetConstantBuffers);
    F11(S_PSSetConstantBuffers, PSSetConstantBuffers); F11(S_CSSetConstantBuffers, CSSetConstantBuffers);
    F11(S_VSSetShaderResources, VSSetShaderResources); F11(S_HSSetShaderResources, HSSetShaderResources);
    F11(S_DSSetShaderResources, DSSetShaderResources); F11(S_GSSetShaderResources, GSSetShaderResources);
    F11(S_PSSetShaderResources, PSSetShaderResources); F11(S_CSSetShaderResources, CSSetShaderResources);
    F11(S_VSSetSamplers, VSSetSamplers); F11(S_HSSetSamplers, HSSetSamplers); F11(S_DSSetSamplers, DSSetSamplers);
    F11(S_GSSetSamplers, GSSetSamplers); F11(S_PSSetSamplers, PSSetSamplers); F11(S_CSSetSamplers, CSSetSamplers);
    F11(S_CSSetShader, CSSetShader);
    F11(S_Map, Map);                          F11(S_Begin, Begin);                 F11(S_End, End);
    F11(S_SetPredication, SetPredication);    
    F11(S_Dispatch, Dispatch);                F11(S_DispatchIndirect, DispatchIndirect);
    F11(S_RSSetViewports, RSSetViewports);    F11(S_RSSetScissorRects, RSSetScissorRects);
    F11(S_CopySubresourceRegion, CopySubresourceRegion); F11(S_CopyResource, CopyResource);
    F11(S_UpdateSubresource, UpdateSubresource);         F11(S_CopyStructureCount, CopyStructureCount);
    F11(S_ClearRTV, ClearRenderTargetView);   F11(S_ClearUAVUint, ClearUnorderedAccessViewUint);
    F11(S_ClearUAVFloat, ClearUnorderedAccessViewFloat); F11(S_ClearDSV, ClearDepthStencilView);
    F11(S_GenerateMips, GenerateMips);        F11(S_SetResourceMinLOD, SetResourceMinLOD);
    F11(S_ResolveSubresource, ResolveSubresource);       F11(S_Flush, Flush);
    // ---- Bind-hazard rules (the runtime silently unbinds the OTHER side when a resource gets conflicting bindings) ----
    //   binding as UAV (OM / CS), SO target or buffer RTV -> runtime unbinds the same buffer from VB/IB     => I11 below drops our IA cache,
    //                                               otherwise a later "same VB again" call would be swallowed while the slot is empty.
    //   binding as VB/IB                       ->  runtime unbinds it from SO / UAV                => nothing cached on that side today.
    //   binding as RTV/DSV/UAV/SO              ->  runtime unbinds the resource from every SRV slot => matters once SRV caching lands:
    //                                               OMSetRenderTargets, OMSetRTAndUAV, CSSetUAV and SOSetTargets must clear the SRV cache.
    //   binding as SRV                         ->  runtime unbinds it from RTV/DSV/UAV             => same hooks, other direction.
    // These unbind conflicting IA bindings inside the runtime -> also drop our IA caches
    c->vt[S_OMSetRTAndUAV] = reinterpret_cast<void*>(&H_OMSetRTAndUAV);
    I11(S_SOSetTargets, SOSetTargets);
    I11(S_CSSetUAV, CSSetUnorderedAccessViews);
    D11(S_DrawInstanced, DrawInstanced);
    D11(S_DrawAuto, DrawAuto);
    D11(S_DrawIndexedInstancedIndirect, DrawIndexedInstancedIndirect);
    D11(S_DrawInstancedIndirect, DrawInstancedIndirect);
#undef F11
#undef D11
#undef I11
    // ID3D11DeviceContext1 additions
#define F111(Slot, Name) FB_PATCH_FLUSH(D3D11Ctx, c, Slot, ID3D11DeviceContext1, Name)
    F111(S_CopySubresourceRegion1, CopySubresourceRegion1); F111(S_UpdateSubresource1, UpdateSubresource1);
    F111(S_DiscardResource, DiscardResource);               F111(S_DiscardView, DiscardView);
    F111(S_VSSetCB1, VSSetConstantBuffers1); F111(S_HSSetCB1, HSSetConstantBuffers1);
    F111(S_DSSetCB1, DSSetConstantBuffers1); F111(S_GSSetCB1, GSSetConstantBuffers1);
    F111(S_PSSetCB1, PSSetConstantBuffers1); F111(S_CSSetCB1, CSSetConstantBuffers1);
    F111(S_ClearView, ClearView);            F111(S_DiscardView1, DiscardView1);
#undef F111
    if (nSlots > S_Wait) {             // wrapper / runtime implements up to ID3D11DeviceContext4
#define F112(Slot, Name) FB_PATCH_FLUSH(D3D11Ctx, c, Slot, ID3D11DeviceContext2, Name)
#define F113(Slot, Name) FB_PATCH_FLUSH(D3D11Ctx, c, Slot, ID3D11DeviceContext3, Name)
#define F114(Slot, Name) FB_PATCH_FLUSH(D3D11Ctx, c, Slot, ID3D11DeviceContext4, Name)
        F112(S_UpdateTileMappings, UpdateTileMappings); F112(S_CopyTileMappings, CopyTileMappings);
        F112(S_CopyTiles, CopyTiles);                   F112(S_UpdateTiles, UpdateTiles);
        F112(S_ResizeTilePool, ResizeTilePool);         F112(S_TiledResourceBarrier, TiledResourceBarrier);
        F112(S_SetMarkerInt, SetMarkerInt);             F112(S_BeginEventInt, BeginEventInt);
        F112(S_EndEvent, EndEvent);
        F113(S_Flush1, Flush1);
        F114(S_Signal, Signal);                         F114(S_Wait, Wait);
#undef F112
#undef F113
#undef F114
    }

    if (g_cfg.d3d11CBDedup || g_cfg.d3d11Diag) InstallCbHooks(c);
    if (g_cfg.d3d11SRVDedup || g_cfg.d3d11Diag) InstallSrvHooks(c);
    c->up = nullptr;
    if ((g_cfg.d3d11SkipCB || g_cfg.d3d11DeferCB || g_cfg.d3d11Diag) && !c->deferred) InstallUploadHooks(c);
    if (g_cfg.d3d11DeferCB && !c->deferred) InstallDeferHooks(c);      // last: it wraps the hooks above

    g_pool.Publish(c);                 // visible to Find()/Present from here on
    *reinterpret_cast<void***>(ctx) = c->vt;
    if (c->up) Requery(c);             // FB_WrapD3D11Context may hook a context that already has bindings
    if (c->deferred) {
        if (InterlockedIncrement(&g_defHooked) == 1) LogText("first D3D11 deferred context hooked (further ones are only counted)");
    } else if (InterlockedIncrement(&g_immHooked) == 1) {
        LogBanner("D3D11");
        LogHook("ID3D11DeviceContext::DrawIndexed", c->origVt[S_DrawIndexed]);
        LogHook("ID3D11DeviceContext::Draw", c->origVt[S_Draw]);
        // Not d3d11.dll? Then a wrapper (Special K wraps the context in its own class) or a detour sits underneath us.
        LogModuleOf("ID3D11DeviceContext::DrawIndexed (below FastBatch)", c->origVt[S_DrawIndexed]);
    }
    return ctx;
}

HMODULE RealD3D11() { static HMODULE m = LoadSystemDll(L"d3d11.dll"); return m; }

void PostCreate(ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain* sc) {
    ID3D11DeviceContext* imm = ctx;
    if (imm) imm->AddRef(); else if (dev) dev->GetImmediateContext(&imm);
    ID3D11Device* d = dev;                                   // the app may have asked for the context only
    if (d) d->AddRef(); else if (imm) imm->GetDevice(&d);
    if (d) { HookDevice(d); d->Release(); }                  // deferred contexts created later come back hooked
    if (imm) { HookContext(imm); imm->Release(); }
    if (sc) InstallDxgiPresentHook(sc);      // swap chain handed to us by D3D11CreateDeviceAndSwapChain
}

} // anonymous namespace

// ======================================================================================
namespace fb {

void* D3D11_Wrap(void* p) {
    ID3D11DeviceContext* ctx = static_cast<ID3D11DeviceContext*>(p);
    void* r = HookContext(ctx);
    ID3D11Device* dev = nullptr;                             // C-ABI users: also catch deferred contexts made from this device
    ctx->GetDevice(&dev);
    if (dev) { HookDevice(dev); dev->Release(); }
    return r;
}

bool D3D11_Control(void* p, bool destroy) {
    if (D3D11Ctx* c = g_pool.Find(*reinterpret_cast<void**>(p))) {
        c->Flush(); c->PublishStats();
        if (destroy) {                 // writes made while unhooked are invisible to us
            StopDeferring(c); c->Flush();
            *reinterpret_cast<void***>(p) = c->origVt; FreeUploads(c); g_pool.Free(c);
            InterlockedIncrement(&g_cbGen);
        }
        return true;
    }
    if (D3D11DevCtx* d = g_devs.Find(*reinterpret_cast<void**>(p))) {
        if (destroy) { *reinterpret_cast<void***>(p) = d->origVt; g_devs.Free(d); }
        return true;
    }
    return false;
}

// After the real Present returned. Overlays (Special K OSD, ReShade, RTSS, Steam, Discord ...) render inside the Present
// call chain; if any of them reached the runtime without going through our vtable (saved trampolines), our caches no
// longer describe the pipeline. Drop them: costs a handful of forwarded state calls per frame, saves a class of
// "texture/state sticks after enabling overlay X" bugs.
void D3D11_OnPostPresent() {
    g_pool.ForEach([](D3D11Ctx* c) {
        if (c->deferred || c->passthrough) return;
        c->ForgetSrv();                // a flip-model Present unbinds the back buffer, whatever Resync says
        if (g_cfg.d3d11Resync) c->InvalidateAll();
        if (c->up) {
            Requery(c);                                       // overlays may have rebound
            if (++c->up->presents % kSweepEvery == 0) Sweep(c);   // drop writes nobody can read any more
        }
        if (c->mtSeen) {               // multithread protection ON => the app may call us from several threads: step aside
            typedef HRESULT (STDMETHODCALLTYPE* QIFn2)(ID3D11DeviceContext*, REFIID, void**);
            ID3D11Multithread* mt = nullptr;
            if (SUCCEEDED(reinterpret_cast<QIFn2>(c->origVt[S_QI])(c->self, __uuidof(ID3D11Multithread), reinterpret_cast<void**>(&mt))) && mt) {
                if (mt->GetMultithreadProtected()) {
                    StopDeferring(c); c->Flush(); c->passthrough = true; StopTracking();
                    LogText("ID3D11Multithread protection switched on - coalescing disabled for this context");
                }
                mt->Release();
            }
        }
    });
}

void D3D11_OnPresent() {
    uint64_t live = 0;
    g_pool.ForEach([&](D3D11Ctx* c) {
        ++live;
        if (c->deferred) return;       // owned by a worker thread; FinishCommandList flushes it - never touch it from here
        c->Flush(S_FinishCommandList);          // counted as frame end
        c->PublishDiag();
        c->frame++;
        if (LogDue(c->frame, c->lastLogFrame, c->lastLogTick)) {
            const Stats& s = c->stats;
            const bool idle = !(s.incoming | s.submitted | s.droppedStates | s.flushes);
            if (!idle || !c->idleLogged) LogFrame(c->frame, c->stats);   // idle contexts (overlays, secondary devices): once only
            else memset(&c->stats, 0, sizeof(c->stats));
            c->idleLogged = idle;
        }
    });

    if (g_cfg.d3d11Diag) LogDiag();

    if (g_defHooked || g_poolFull) {   // aggregated view of all deferred contexts + pool health
        static uint64_t frame, lastFrame, lastTick; static uint32_t interval;
        ++frame;
        if (LogDue(frame, lastFrame, lastTick)) {
            const uint64_t in   = (uint64_t)InterlockedExchange64(&g_dIn, 0),  sub = (uint64_t)InterlockedExchange64(&g_dSub, 0);
            const uint64_t drop = (uint64_t)InterlockedExchange64(&g_dDrop, 0), fl = (uint64_t)InterlockedExchange64(&g_dFl, 0);
            if (in | sub | drop | fl)
                LogCounters("D3D11 deferred contexts | incoming | submitted | redundant states dropped | flushes", in, sub, drop, fl);
            if ((interval++ % 30) == 0)
                LogCounters("D3D11 contexts | immediate hooked | deferred hooked | unhooked (pool full) | live now",
                            (uint64_t)g_immHooked, (uint64_t)g_defHooked, (uint64_t)g_poolFull, live);
        }
    }
}

} // namespace fb

// ======================================================================================
// d3d11.dll proxy exports
// ======================================================================================
extern "C" HRESULT WINAPI D3D11CreateDevice(IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE type, HMODULE sw, UINT flags,
        const D3D_FEATURE_LEVEL* pFL, UINT nFL, UINT sdk, ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pOutFL,
        ID3D11DeviceContext** ppCtx) {
    static PFN_D3D11_CREATE_DEVICE real = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(RealD3D11(), "D3D11CreateDevice"));
    if (!real) return E_FAIL;
    const HRESULT hr = real(pAdapter, type, sw, flags, pFL, nFL, sdk, ppDevice, pOutFL, ppCtx);
    if (SUCCEEDED(hr) && ((ppDevice && *ppDevice) || (ppCtx && *ppCtx))) PostCreate(ppDevice ? *ppDevice : nullptr, ppCtx ? *ppCtx : nullptr, nullptr);
    return hr;
}

extern "C" HRESULT WINAPI D3D11CreateDeviceAndSwapChain(IDXGIAdapter* pAdapter, D3D_DRIVER_TYPE type, HMODULE sw, UINT flags,
        const D3D_FEATURE_LEVEL* pFL, UINT nFL, UINT sdk, const DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSC,
        ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pOutFL, ID3D11DeviceContext** ppCtx) {
    static PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN real =
        reinterpret_cast<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>(GetProcAddress(RealD3D11(), "D3D11CreateDeviceAndSwapChain"));
    if (!real) return E_FAIL;
    const HRESULT hr = real(pAdapter, type, sw, flags, pFL, nFL, sdk, pDesc, ppSC, ppDevice, pOutFL, ppCtx);
    if (SUCCEEDED(hr) && ((ppDevice && *ppDevice) || (ppCtx && *ppCtx))) PostCreate(ppDevice ? *ppDevice : nullptr, ppCtx ? *ppCtx : nullptr, ppSC ? *ppSC : nullptr);
    return hr;
}
