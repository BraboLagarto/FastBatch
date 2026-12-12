// FB_D3D9.cpp - Direct3D 9 backend (spec 3.1) + d3d9.dll proxy exports
#include "FastBatch.h"
#include <d3d9.h>

using namespace fb;

namespace {

constexpr uint32_t kStageV      = 256u * 1024u;               // CPU staging for UP vertices
constexpr uint32_t kStageI      = 128u * 1024u;               // CPU staging for UP indices (16-bit)
constexpr uint32_t kRingIBBytes = FB_RING_BUFFER_BYTES / 4;

// IDirect3DDevice9 / IDirect3DDevice9Ex vtable slots
constexpr unsigned S_AddRef = 1, S_Release = 2, S_Reset = 16, S_Present = 17,
    S_UpdateSurface = 30, S_UpdateTexture = 31, S_GetRenderTargetData = 32, S_GetFrontBufferData = 33,
    S_StretchRect = 34, S_ColorFill = 35, S_SetRenderTarget = 37, S_SetDepthStencilSurface = 39,
    S_BeginScene = 41, S_EndScene = 42, S_Clear = 43, S_SetTransform = 44, S_MultiplyTransform = 46,
    S_SetViewport = 47, S_SetMaterial = 49, S_SetLight = 51, S_LightEnable = 53, S_SetClipPlane = 55,
    S_SetRenderState = 57, S_CreateStateBlock = 59, S_BeginStateBlock = 60, S_EndStateBlock = 61,
    S_SetClipStatus = 62, S_SetTexture = 65, S_SetTextureStageState = 67, S_SetSamplerState = 69,
    S_SetPaletteEntries = 71, S_SetCurrentTexturePalette = 73, S_SetScissorRect = 75,
    S_SetSoftwareVertexProcessing = 77, S_SetNPatchMode = 79, S_DrawPrimitive = 81,
    S_DrawIndexedPrimitive = 82, S_DrawPrimitiveUP = 83, S_DrawIndexedPrimitiveUP = 84,
    S_ProcessVertices = 85, S_SetVertexDeclaration = 87, S_SetFVF = 89, S_SetVertexShader = 92,
    S_SetVertexShaderConstantF = 94, S_SetVertexShaderConstantI = 96, S_SetVertexShaderConstantB = 98,
    S_SetStreamSource = 100, S_GetStreamSource = 101, S_SetStreamSourceFreq = 102, S_SetIndices = 104,
    S_SetPixelShader = 107, S_SetPixelShaderConstantF = 109, S_SetPixelShaderConstantI = 111,
    S_SetPixelShaderConstantB = 113, S_DrawRectPatch = 115, S_DrawTriPatch = 116,
    S_CreateTexture = 23, S_CreateCubeTexture = 25, S_CreateVertexBuffer = 26, S_CreateIndexBuffer = 27,
    S_CreateOffscreenPlainSurface = 36, S_CreateQuery = 118,
    S_PresentEx = 119, S_ResetEx = 130;

inline uint32_t VPP(D3DPRIMITIVETYPE t) {   // vertices per primitive; 0 = not a list type (never merged)
    switch (t) { case D3DPT_POINTLIST: return 1; case D3DPT_LINELIST: return 2; case D3DPT_TRIANGLELIST: return 3; default: return 0; }
}

struct D3D9Ctx {
    void*  vt[kMaxVtSlots];            // MUST be first (see FromSelf)
    void** origVt;
    IDirect3DDevice9* dev;

    FastStateBlock blk;                // hot batch descriptor (own cache line)
    uint32_t stagedVerts;              // UP indexed: vertices staged so far
    uint32_t minVtx, maxVtxEnd;        // static indexed: union of vertex ranges
    uint32_t vPos, iPos;               // ring cursors (bytes)

    Stats    stats;
    uint64_t frame, lastLogFrame, lastLogTick;

    bool     passthrough;              // optimisations disabled (resource exhaustion)
    bool     recording;                // between BeginStateBlock and EndStateBlock
    bool     isEx, s0Known, ibKnown, ringsFailed;
    uint32_t freqMask;                 // streams with SetStreamSourceFreq != 1 (instancing) -> no UP batching
    uint32_t declStreams;              // streams the CURRENT vertex declaration reads (bit n = stream n); 0xFFFF = unknown

    // -------- redundant-state caches (raw pointers; the device itself keeps the objects alive) --------
    IDirect3DVertexShader9* vs; IDirect3DPixelShader9* ps; bool vsValid, psValid;
    uintptr_t vfValue; uint8_t vfKind;                // 0 unknown, 1 declaration, 2 FVF
    IDirect3DBaseTexture9* tex[16]; uint16_t texValid;
    IDirect3DVertexBuffer9* s0vb; UINT s0off, s0stride;   // stream 0 as the game sees it
    IDirect3DIndexBuffer9*  ib;
    uint32_t rs[256];      uint8_t rsValid[256];
    uint32_t tss[8][33];   uint8_t tssValid[8][33];
    uint32_t ss[16][14];   uint8_t ssValid[16][14];

    IDirect3DVertexBuffer9* ringVB;
    IDirect3DIndexBuffer9*  ringIB;

    alignas(16) uint8_t vstage[kStageV];
    alignas(16) uint8_t istage[kStageI];

    void Flush();
    void BeginBatch(BatchType t, uint8_t prim, uint32_t stride);
    // UP batching replays the draw as DrawPrimitive(StartVertex = ring offset). That offset applies to EVERY stream the
    // declaration reads, whereas a native UP draw only replaces stream 0 -> exact semantics need "stream 0 only".
    bool CanBatch() const { return !passthrough && !recording && s0Known && freqMask == 0 && (declStreams & ~1u) == 0 && g_cfg.d3d9BatchUP; }
    bool CanFilter() const { return !passthrough && !recording; }
    bool EnsureRings();
    void ReleaseRings();
    void EmitUPVertex();
    void EmitUPIndexed();
    void EmitStaticIndexed();
    void OnDeviceReset(bool ok);
    void InvalidateAfterApply(bool lenientFreq = false);
    void OnFrame();
    void AfterNativeUP(bool indexed);
    void LogicalAfterUP(bool indexed);
};
static_assert(offsetof(D3D9Ctx, vt) == 0, "vt must be first");

Pool<D3D9Ctx, 2> g_pool;

#define O9(c, Slot, Name, ...) \
    (reinterpret_cast<PmfFn<decltype(&IDirect3DDevice9::Name)>::type>((c)->origVt[Slot]))((c)->dev, __VA_ARGS__)

// --------------------------------------------------------------------------------------
void D3D9Ctx::BeginBatch(BatchType t, uint8_t prim, uint32_t stride) {
    blk.dirtyFlags = 0;                 // the new batch starts from the current state
    blk.batchType = t; blk.primitiveType = prim; blk.stride = stride;
    blk.accumulatedCount = 0; blk.baseOffset = 0; blk.baseVertex = 0;
    blk.pActiveBuffer = reinterpret_cast<uintptr_t>(ringVB);
    stagedVerts = 0;
}

bool D3D9Ctx::EnsureRings() {
    if (ringVB && ringIB) return true;
    if (ringsFailed) return false;
    if (!ringVB && FAILED(dev->CreateVertexBuffer(FB_RING_BUFFER_BYTES, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0,
                                                  D3DPOOL_DEFAULT, &ringVB, nullptr))) ringVB = nullptr;
    if (!ringIB && FAILED(dev->CreateIndexBuffer(kRingIBBytes, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX16,
                                                 D3DPOOL_DEFAULT, &ringIB, nullptr))) ringIB = nullptr;
    vPos = iPos = 0;
    if (!ringVB || !ringIB) { ReleaseRings(); ringsFailed = true; return false; }
    return true;
}

void D3D9Ctx::ReleaseRings() {
    if (ringVB) { ringVB->Release(); ringVB = nullptr; }
    if (ringIB) { ringIB->Release(); ringIB = nullptr; }
    vPos = iPos = 0;
}

void D3D9Ctx::Flush() {
    if (blk.batchType == BatchType::None) return;
    const BatchType t = blk.batchType;
    blk.batchType = BatchType::None;                 // clear first: emit code must not re-enter
    if (blk.accumulatedCount == 0) return;
    stats.flushes++; stats.submitted++;
    switch (t) {
        case BatchType::D3D9_UP_Vertex:      EmitUPVertex();      break;
        case BatchType::D3D9_UP_Indexed:     EmitUPIndexed();     break;
        case BatchType::D3D9_Static_Indexed: EmitStaticIndexed(); break;
        default: break;
    }
    blk.accumulatedCount = 0; stagedVerts = 0;
}

void D3D9Ctx::EmitUPVertex() {
    const D3DPRIMITIVETYPE pt = (D3DPRIMITIVETYPE)blk.primitiveType;
    const uint32_t stride = blk.stride, verts = blk.accumulatedCount, bytes = verts * stride;
    const UINT primCount = verts / VPP(pt);

    void* p = nullptr;
    uint32_t startV = 0;
    if (EnsureRings()) {
        startV = (vPos + stride - 1) / stride;                   // vertex-aligned start in the ring
        DWORD lf = D3DLOCK_NOOVERWRITE;
        if ((uint64_t)startV * stride + bytes > FB_RING_BUFFER_BYTES) { startV = 0; lf = D3DLOCK_DISCARD; }  // wrap
        if (FAILED(ringVB->Lock(startV * stride, bytes, &p, lf))) p = nullptr;
    }
    if (!p) {   // ring unavailable (creation failed / device lost): still ONE native UP call for the whole batch
        O9(this, S_DrawPrimitiveUP, DrawPrimitiveUP, pt, primCount, vstage, stride);
        AfterNativeUP(false);
        return;
    }
    memcpy(p, vstage, bytes);
    ringVB->Unlock();
    vPos = startV * stride + bytes;

    // Same device state a native DrawPrimitiveUP leaves behind: stream 0 unbound (the cache already says so, see LogicalAfterUP).
    O9(this, S_SetStreamSource, SetStreamSource, 0, ringVB, 0, stride);
    O9(this, S_DrawPrimitive, DrawPrimitive, pt, startV, primCount);
    O9(this, S_SetStreamSource, SetStreamSource, 0, nullptr, 0, 0);
}

void D3D9Ctx::EmitUPIndexed() {
    const D3DPRIMITIVETYPE pt = (D3DPRIMITIVETYPE)blk.primitiveType;
    const uint32_t stride = blk.stride, idx = blk.accumulatedCount, verts = stagedVerts;
    const uint32_t vbytes = verts * stride, ibytes = idx * 2;
    const UINT primCount = idx / VPP(pt);

    void* pv = nullptr; void* pi = nullptr;
    uint32_t startV = 0, startI = 0;
    if (EnsureRings()) {
        startV = (vPos + stride - 1) / stride;
        DWORD lv = D3DLOCK_NOOVERWRITE;
        if ((uint64_t)startV * stride + vbytes > FB_RING_BUFFER_BYTES) { startV = 0; lv = D3DLOCK_DISCARD; }
        startI = (iPos + 1) / 2;
        DWORD li = D3DLOCK_NOOVERWRITE;
        if ((uint64_t)startI * 2 + ibytes > kRingIBBytes) { startI = 0; li = D3DLOCK_DISCARD; }
        if (SUCCEEDED(ringVB->Lock(startV * stride, vbytes, &pv, lv))) {
            if (FAILED(ringIB->Lock(startI * 2, ibytes, &pi, li))) { ringVB->Unlock(); pv = nullptr; pi = nullptr; }
        }
    }
    if (!pv || !pi) {
        O9(this, S_DrawIndexedPrimitiveUP, DrawIndexedPrimitiveUP, pt, 0, verts, primCount, istage, D3DFMT_INDEX16, vstage, stride);
        AfterNativeUP(true);
        return;
    }
    memcpy(pv, vstage, vbytes); memcpy(pi, istage, ibytes);
    ringIB->Unlock(); ringVB->Unlock();
    vPos = startV * stride + vbytes; iPos = startI * 2 + ibytes;

    // Native DrawIndexedPrimitiveUP leaves stream 0 AND the index buffer unbound; so do we.
    O9(this, S_SetStreamSource, SetStreamSource, 0, ringVB, 0, stride);
    O9(this, S_SetIndices, SetIndices, ringIB);
    O9(this, S_DrawIndexedPrimitive, DrawIndexedPrimitive, pt, (INT)startV, 0, verts, startI, primCount);
    O9(this, S_SetStreamSource, SetStreamSource, 0, nullptr, 0, 0);
    O9(this, S_SetIndices, SetIndices, nullptr);
}

void D3D9Ctx::EmitStaticIndexed() {
    const D3DPRIMITIVETYPE pt = (D3DPRIMITIVETYPE)blk.primitiveType;
    O9(this, S_DrawIndexedPrimitive, DrawIndexedPrimitive, pt, blk.baseVertex, minVtx, maxVtxEnd - minVtx,
       (UINT)blk.baseOffset, blk.accumulatedCount / VPP(pt));
}

void D3D9Ctx::OnDeviceReset(bool ok) {
    memset(rsValid, 0, sizeof(rsValid)); memset(tssValid, 0, sizeof(tssValid)); memset(ssValid, 0, sizeof(ssValid));
    texValid = 0; vsValid = psValid = false; vfKind = 0;
    for (int i = 0; i < 16; ++i) tex[i] = nullptr;
    vs = nullptr; ps = nullptr; s0vb = nullptr; ib = nullptr; s0off = s0stride = 0;
    s0Known = ibKnown = ok;            // after a successful Reset every stream/index binding is NULL
    freqMask = 0; declStreams = 0xFFFFu; recording = false; ringsFailed = false;
    blk.dirtyFlags = DF_ALL;
    if (ok) EnsureRings();             // recreate the D3DPOOL_DEFAULT ring right after Reset
}

// IDirect3DStateBlock9::Apply changes state behind the device's back: re-sync what the batcher depends on.
// lenientFreq: used only when wrapping an already-running device (FB_WrapD3D9Device). If GetStreamSourceFreq is
// unsupported (e.g. D3DCREATE_PUREDEVICE) assume 'no instancing yet' instead of disabling UP batching forever;
// later SetStreamSourceFreq calls are tracked by H_SetStreamSourceFreq anyway.
void D3D9Ctx::InvalidateAfterApply(bool lenientFreq) {
    memset(rsValid, 0, sizeof(rsValid)); memset(tssValid, 0, sizeof(tssValid)); memset(ssValid, 0, sizeof(ssValid));
    texValid = 0; vsValid = psValid = false; vfKind = 0;
    s0Known = ibKnown = false;
    IDirect3DVertexBuffer9* vb = nullptr; UINT off = 0, st = 0;
    if (SUCCEEDED(O9(this, S_GetStreamSource, GetStreamSource, 0, &vb, &off, &st))) {
        s0vb = vb; s0off = off; s0stride = st; s0Known = true; if (vb) vb->Release();
    }
    IDirect3DIndexBuffer9* i = nullptr;
    if (SUCCEEDED(dev->GetIndices(&i))) { ib = i; ibKnown = true; if (i) i->Release(); }
    freqMask = 0; declStreams = 0xFFFFu;      // current declaration unknown until the game sets one again
    for (UINT s = 0; s < 16; ++s) {
        UINT f = 1;
        if (FAILED(dev->GetStreamSourceFreq(s, &f))) { freqMask = lenientFreq ? 0u : 0xFFFFu; break; }
        if (f != 1) freqMask |= 1u << s;
    }
    blk.dirtyFlags = DF_ALL;
}

// Real D3D9 sets stream 0 (and, for indexed UP draws, the index buffer) to NULL after a *native* UP draw.
// Mirror that in the cache, otherwise the game's next SetStreamSource/SetIndices is dropped as "redundant"
// and the following draws run with nothing bound.
void D3D9Ctx::AfterNativeUP(bool indexed) {
    s0vb = nullptr; s0off = 0; s0stride = 0; s0Known = true;
    if (indexed) { ib = nullptr; ibKnown = true; }
    blk.dirtyFlags |= DF_IA;
}

// A batched UP draw has not touched the device yet, but the game must observe what a native one would have done:
// stream 0 (and, for indexed UP, the index buffer) are unbound afterwards. Model that in the cache (no dirty flag:
// consecutive UP draws must still merge); the device itself is brought to the same state when the batch is emitted.
void D3D9Ctx::LogicalAfterUP(bool indexed) {
    s0vb = nullptr; s0off = 0; s0stride = 0; s0Known = true;
    if (indexed) { ib = nullptr; ibKnown = true; }
}

void D3D9Ctx::OnFrame() {
    frame++;
    if (LogDue(frame, lastLogFrame, lastLogTick)) LogFrame(frame, stats);
}

// --------------------------------------------------------------------------------------
// Hooks
// --------------------------------------------------------------------------------------
#define CTX9() D3D9Ctx* c = FromSelf<D3D9Ctx>(self)

HRESULT STDMETHODCALLTYPE H_SetRenderState(IDirect3DDevice9* self, D3DRENDERSTATETYPE state, DWORD value) {
    CTX9();
    if (c->CanFilter() && (UINT)state < 256) {
        if (c->rsValid[state] && c->rs[state] == value) { c->stats.droppedStates++; return D3D_OK; }
        c->Flush();
        const HRESULT hr = O9(c, S_SetRenderState, SetRenderState, state, value);
        if (SUCCEEDED(hr)) { c->rs[state] = value; c->rsValid[state] = 1; } else c->rsValid[state] = 0;
        c->blk.dirtyFlags |= DF_RS;
        return hr;
    }
    c->Flush();
    return O9(c, S_SetRenderState, SetRenderState, state, value);
}

HRESULT STDMETHODCALLTYPE H_SetTextureStageState(IDirect3DDevice9* self, DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD value) {
    CTX9();
    if (c->CanFilter() && stage < 8 && (UINT)type < 33) {
        if (c->tssValid[stage][type] && c->tss[stage][type] == value) { c->stats.droppedStates++; return D3D_OK; }
        c->Flush();
        const HRESULT hr = O9(c, S_SetTextureStageState, SetTextureStageState, stage, type, value);
        if (SUCCEEDED(hr)) { c->tss[stage][type] = value; c->tssValid[stage][type] = 1; } else c->tssValid[stage][type] = 0;
        c->blk.dirtyFlags |= DF_RS;
        return hr;
    }
    c->Flush();
    return O9(c, S_SetTextureStageState, SetTextureStageState, stage, type, value);
}

HRESULT STDMETHODCALLTYPE H_SetSamplerState(IDirect3DDevice9* self, DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value) {
    CTX9();
    if (c->CanFilter() && sampler < 16 && (UINT)type < 14) {
        if (c->ssValid[sampler][type] && c->ss[sampler][type] == value) { c->stats.droppedStates++; return D3D_OK; }
        c->Flush();
        const HRESULT hr = O9(c, S_SetSamplerState, SetSamplerState, sampler, type, value);
        if (SUCCEEDED(hr)) { c->ss[sampler][type] = value; c->ssValid[sampler][type] = 1; } else c->ssValid[sampler][type] = 0;
        c->blk.dirtyFlags |= DF_RS;
        return hr;
    }
    c->Flush();
    return O9(c, S_SetSamplerState, SetSamplerState, sampler, type, value);
}

HRESULT STDMETHODCALLTYPE H_SetTexture(IDirect3DDevice9* self, DWORD stage, IDirect3DBaseTexture9* t) {
    CTX9();
    if (c->CanFilter() && stage < 16) {
        if ((c->texValid & (1u << stage)) && c->tex[stage] == t) { c->stats.droppedStates++; return D3D_OK; }
        c->Flush();
        const HRESULT hr = O9(c, S_SetTexture, SetTexture, stage, t);
        if (SUCCEEDED(hr)) { c->tex[stage] = t; c->texValid |= (uint16_t)(1u << stage); } else c->texValid &= (uint16_t)~(1u << stage);
        c->blk.dirtyFlags |= DF_RES;
        return hr;
    }
    c->Flush();
    return O9(c, S_SetTexture, SetTexture, stage, t);
}

HRESULT STDMETHODCALLTYPE H_SetVertexShader(IDirect3DDevice9* self, IDirect3DVertexShader9* s) {
    CTX9();
    if (c->CanFilter() && c->vsValid && c->vs == s) { c->stats.droppedStates++; return D3D_OK; }
    c->Flush();
    const HRESULT hr = O9(c, S_SetVertexShader, SetVertexShader, s);
    if (c->CanFilter()) { c->vs = s; c->vsValid = SUCCEEDED(hr); c->blk.dirtyFlags |= DF_PIPE; }
    return hr;
}

HRESULT STDMETHODCALLTYPE H_SetPixelShader(IDirect3DDevice9* self, IDirect3DPixelShader9* s) {
    CTX9();
    if (c->CanFilter() && c->psValid && c->ps == s) { c->stats.droppedStates++; return D3D_OK; }
    c->Flush();
    const HRESULT hr = O9(c, S_SetPixelShader, SetPixelShader, s);
    if (c->CanFilter()) { c->ps = s; c->psValid = SUCCEEDED(hr); c->blk.dirtyFlags |= DF_PIPE; }
    return hr;
}

HRESULT STDMETHODCALLTYPE H_SetFVF(IDirect3DDevice9* self, DWORD fvf) {
    CTX9();
    if (c->CanFilter() && c->vfKind == 2 && c->vfValue == fvf) { c->stats.droppedStates++; return D3D_OK; }
    c->Flush();
    const HRESULT hr = O9(c, S_SetFVF, SetFVF, fvf);
    if (c->CanFilter()) { c->vfKind = SUCCEEDED(hr) ? 2 : 0; c->vfValue = fvf; c->declStreams = SUCCEEDED(hr) ? 1u : 0xFFFFu; c->blk.dirtyFlags |= DF_PIPE; }
    return hr;
}

// Bit n set = the declaration reads stream n. 0xFFFF = could not tell (-> no UP batching).
uint32_t DeclStreamMask(IDirect3DVertexDeclaration9* d) {
    if (!d) return 0xFFFFu;
    D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1]; UINT n = MAXD3DDECLLENGTH + 1;
    if (FAILED(d->GetDeclaration(el, &n)) || n > MAXD3DDECLLENGTH + 1) return 0xFFFFu;
    uint32_t m = 0;
    for (UINT i = 0; i < n && el[i].Stream != 0xFF; ++i) m |= 1u << (el[i].Stream & 15);
    return m;
}

HRESULT STDMETHODCALLTYPE H_SetVertexDeclaration(IDirect3DDevice9* self, IDirect3DVertexDeclaration9* d) {
    CTX9();
    if (c->CanFilter() && c->vfKind == 1 && c->vfValue == (uintptr_t)d) { c->stats.droppedStates++; return D3D_OK; }
    c->Flush();
    const HRESULT hr = O9(c, S_SetVertexDeclaration, SetVertexDeclaration, d);
    if (c->CanFilter()) {
        c->vfKind = SUCCEEDED(hr) ? 1 : 0; c->vfValue = (uintptr_t)d; c->blk.dirtyFlags |= DF_PIPE;
        c->declStreams = SUCCEEDED(hr) ? DeclStreamMask(d) : 0xFFFFu;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE H_SetStreamSource(IDirect3DDevice9* self, UINT stream, IDirect3DVertexBuffer9* vb, UINT off, UINT stride) {
    CTX9();
    if (c->CanFilter() && stream == 0) {
        if (c->s0Known && c->s0vb == vb && c->s0off == off && c->s0stride == stride) { c->stats.droppedStates++; return D3D_OK; }
        c->Flush();
        const HRESULT hr = O9(c, S_SetStreamSource, SetStreamSource, stream, vb, off, stride);
        if (SUCCEEDED(hr)) { c->s0vb = vb; c->s0off = off; c->s0stride = stride; c->s0Known = true; } else c->s0Known = false;
        c->blk.dirtyFlags |= DF_IA;
        return hr;
    }
    c->Flush();
    return O9(c, S_SetStreamSource, SetStreamSource, stream, vb, off, stride);
}

HRESULT STDMETHODCALLTYPE H_SetStreamSourceFreq(IDirect3DDevice9* self, UINT stream, UINT setting) {
    CTX9();
    c->Flush();
    const HRESULT hr = O9(c, S_SetStreamSourceFreq, SetStreamSourceFreq, stream, setting);
    if (c->CanFilter() && stream < 32) { if (setting != 1) c->freqMask |= 1u << stream; else c->freqMask &= ~(1u << stream); }
    return hr;
}

HRESULT STDMETHODCALLTYPE H_SetIndices(IDirect3DDevice9* self, IDirect3DIndexBuffer9* i) {
    CTX9();
    if (c->CanFilter()) {
        if (c->ibKnown && c->ib == i) { c->stats.droppedStates++; return D3D_OK; }
        c->Flush();
        const HRESULT hr = O9(c, S_SetIndices, SetIndices, i);
        if (SUCCEEDED(hr)) { c->ib = i; c->ibKnown = true; } else c->ibKnown = false;
        c->blk.dirtyFlags |= DF_IA;
        return hr;
    }
    c->Flush();
    return O9(c, S_SetIndices, SetIndices, i);
}

// ---------------- draws ----------------
HRESULT STDMETHODCALLTYPE H_DrawPrimitiveUP(IDirect3DDevice9* self, D3DPRIMITIVETYPE pt, UINT primCount, const void* data, UINT stride) {
    CTX9();
    c->stats.incoming++;
    const uint32_t vpp = VPP(pt);
    const uint64_t bytes = (uint64_t)primCount * vpp * stride;
    if (!c->CanBatch() || !g_cfg.d3d9BatchUPVertex || !vpp || !data || !primCount || !stride || bytes > kStageV) {
        if (c->declStreams != 0xFFFFu && (c->declStreams & ~1u)) { static volatile LONG once; if (!InterlockedExchange(&once, 1)) LogText("D3D9 UP batching skipped: vertex declaration reads streams other than 0 (native UP semantics kept)"); }
        c->Flush(); c->stats.submitted++;
        const HRESULT hr = O9(c, S_DrawPrimitiveUP, DrawPrimitiveUP, pt, primCount, data, stride);
        c->AfterNativeUP(false);
        return hr;
    }
    const uint32_t verts = primCount * vpp;
    FastStateBlock& b = c->blk;
    const bool merge = b.batchType == BatchType::D3D9_UP_Vertex && b.dirtyFlags == 0 &&
                       b.primitiveType == (uint8_t)pt && b.stride == stride &&
                       ((uint64_t)b.accumulatedCount + verts) * stride <= kStageV;
    if (!merge) { c->Flush(); c->BeginBatch(BatchType::D3D9_UP_Vertex, (uint8_t)pt, stride); }
    memcpy(c->vstage + (size_t)b.accumulatedCount * stride, data, (size_t)bytes);
    b.accumulatedCount += verts;
    c->LogicalAfterUP(false);
    return D3D_OK;
}

HRESULT STDMETHODCALLTYPE H_DrawIndexedPrimitiveUP(IDirect3DDevice9* self, D3DPRIMITIVETYPE pt, UINT minIdx, UINT numVerts,
        UINT primCount, const void* idxData, D3DFORMAT idxFmt, const void* vtxData, UINT stride) {
    CTX9();
    c->stats.incoming++;
    const uint32_t vpp = VPP(pt);
    const uint64_t idxCount = (uint64_t)primCount * vpp;
    const bool ok = c->CanBatch() && g_cfg.d3d9BatchUPIndexed && c->ibKnown && vpp && primCount && numVerts && stride && idxData && vtxData &&
                    idxFmt == D3DFMT_INDEX16 && numVerts <= 65536 &&
                    (uint64_t)numVerts * stride <= kStageV && idxCount * 2 <= kStageI;
    if (!ok) {
        c->Flush(); c->stats.submitted++;
        const HRESULT hr = O9(c, S_DrawIndexedPrimitiveUP, DrawIndexedPrimitiveUP, pt, minIdx, numVerts, primCount, idxData, idxFmt, vtxData, stride);
        c->AfterNativeUP(true);
        return hr;
    }
    FastStateBlock& b = c->blk;
    const bool merge = b.batchType == BatchType::D3D9_UP_Indexed && b.dirtyFlags == 0 &&
                       b.primitiveType == (uint8_t)pt && b.stride == stride &&
                       c->stagedVerts + numVerts <= 65536 &&
                       (uint64_t)(c->stagedVerts + numVerts) * stride <= kStageV &&
                       ((uint64_t)b.accumulatedCount + idxCount) * 2 <= kStageI;
    if (!merge) { c->Flush(); c->BeginBatch(BatchType::D3D9_UP_Indexed, (uint8_t)pt, stride); }

    // Rebase indices into the merged vertex array, validating that they stay inside [minIdx, minIdx+numVerts)
    // Pass 1: min/max reduction (vectorises well) -> one range check. Pass 2: rebase with plain 16-bit arithmetic.
    // Exact because every index is in [minIdx, minIdx+numVerts) and add + numVerts <= 65536 (checked in `merge`).
    const uint16_t* src = static_cast<const uint16_t*>(idxData);
    uint16_t* dst = reinterpret_cast<uint16_t*>(c->istage) + b.accumulatedCount;
    const uint32_t add = c->stagedVerts, cnt = (uint32_t)idxCount;
    uint16_t mn = 0xFFFFu, mx = 0;
    for (uint32_t i = 0; i < cnt; ++i) { const uint16_t v = src[i]; mn = v < mn ? v : mn; mx = v > mx ? v : mx; }
    const bool bad = (uint32_t)mn < minIdx || (uint64_t)mx >= (uint64_t)minIdx + numVerts;
    if (!bad) {
        const uint16_t delta = (uint16_t)(add - minIdx);     // modular on purpose
        if (delta == 0) memcpy(dst, src, (size_t)cnt * 2);   // first draw of a batch with minIdx == 0
        else for (uint32_t i = 0; i < cnt; ++i) dst[i] = (uint16_t)(src[i] + delta);
    }
    if (bad) {   // inconsistent MinVertexIndex/NumVertices from the game: keep exact semantics, go native
        c->Flush(); c->stats.submitted++;
        const HRESULT hr = O9(c, S_DrawIndexedPrimitiveUP, DrawIndexedPrimitiveUP, pt, minIdx, numVerts, primCount, idxData, idxFmt, vtxData, stride);
        c->AfterNativeUP(true);
        return hr;
    }
    memcpy(c->vstage + (size_t)c->stagedVerts * stride, static_cast<const uint8_t*>(vtxData) + (size_t)minIdx * stride,
           (size_t)numVerts * stride);
    c->stagedVerts += numVerts;
    b.accumulatedCount += (uint32_t)idxCount;
    c->LogicalAfterUP(true);
    return D3D_OK;
}

HRESULT STDMETHODCALLTYPE H_DrawIndexedPrimitive(IDirect3DDevice9* self, D3DPRIMITIVETYPE pt, INT baseVertex, UINT minVertex,
        UINT numVertices, UINT startIndex, UINT primCount) {
    CTX9();
    c->stats.incoming++;
    const uint32_t vpp = VPP(pt);
    // primCount / vertex-range guards keep every 32-bit sum below exact; absurd arguments go native so the runtime reports them
    if (!vpp || !primCount || primCount > 0x3FFFFFFFu || (uint64_t)minVertex + numVertices > 0xFFFFFFFFull ||
        c->passthrough || c->recording || !g_cfg.d3d9MergeIndexed) {
        c->Flush(); c->stats.submitted++;
        return O9(c, S_DrawIndexedPrimitive, DrawIndexedPrimitive, pt, baseVertex, minVertex, numVertices, startIndex, primCount);
    }
    FastStateBlock& b = c->blk;
    const uint32_t n = primCount * vpp;
    if (b.batchType == BatchType::D3D9_Static_Indexed && b.dirtyFlags == 0 && b.primitiveType == (uint8_t)pt &&
        b.baseVertex == baseVertex && (uint64_t)startIndex == b.baseOffset + b.accumulatedCount &&
        (uint64_t)b.accumulatedCount + n <= 0xFFFFFFFFull) {
        b.accumulatedCount += n;
        if (minVertex < c->minVtx) c->minVtx = minVertex;
        if (minVertex + numVertices > c->maxVtxEnd) c->maxVtxEnd = minVertex + numVertices;
        return D3D_OK;
    }
    c->Flush();
    c->BeginBatch(BatchType::D3D9_Static_Indexed, (uint8_t)pt, 0);
    b.baseVertex = baseVertex; b.baseOffset = startIndex; b.accumulatedCount = n;
    c->minVtx = minVertex; c->maxVtxEnd = minVertex + numVertices;
    return D3D_OK;
}

// ---------------- present / reset / lifetime ----------------
HRESULT STDMETHODCALLTYPE H_Present(IDirect3DDevice9* self, const RECT* a, const RECT* b, HWND w, const RGNDATA* d) {
    CTX9();
    c->Flush();
    c->OnFrame();
    return O9(c, S_Present, Present, a, b, w, d);
}

HRESULT STDMETHODCALLTYPE H_PresentEx(IDirect3DDevice9Ex* self, const RECT* a, const RECT* b, HWND w, const RGNDATA* d, DWORD flags) {
    D3D9Ctx* c = FromSelf<D3D9Ctx>(self);
    c->Flush();
    c->OnFrame();
    return reinterpret_cast<PmfFn<decltype(&IDirect3DDevice9Ex::PresentEx)>::type>(c->origVt[S_PresentEx])(self, a, b, w, d, flags);
}

HRESULT STDMETHODCALLTYPE H_Reset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* pp) {
    CTX9();
    c->Flush();
    c->ReleaseRings();                                   // D3DPOOL_DEFAULT resources must die before Reset
    const HRESULT hr = O9(c, S_Reset, Reset, pp);
    c->OnDeviceReset(SUCCEEDED(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE H_ResetEx(IDirect3DDevice9Ex* self, D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX* fs) {
    D3D9Ctx* c = FromSelf<D3D9Ctx>(self);
    c->Flush();
    c->ReleaseRings();
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&IDirect3DDevice9Ex::ResetEx)>::type>(c->origVt[S_ResetEx])(self, pp, fs);
    c->OnDeviceReset(SUCCEEDED(hr));
    return hr;
}

ULONG STDMETHODCALLTYPE H_Release(IDirect3DDevice9* self) {
    CTX9();
    typedef ULONG (STDMETHODCALLTYPE* Fn)(IDirect3DDevice9*);
    Fn addRef = reinterpret_cast<Fn>(c->origVt[S_AddRef]);
    Fn rel    = reinterpret_cast<Fn>(c->origVt[S_Release]);
    D3D9Ctx* cc = c;
    if (addRef(self) == 2) {                 // the game's Release is about to destroy the device
        cc->Flush();                         // never drop pending draws silently
        cc->ReleaseRings();                  // free our D3DPOOL_DEFAULT buffers while the device is still alive
        rel(self);                           // drop the temporary reference
        *reinterpret_cast<void***>(self) = cc->origVt;  // runtime teardown must see its own, unpatched vtable
        const ULONG r = rel(self);
        if (r == 0) g_pool.Free(cc);
        else {                               // another thread grabbed a reference meanwhile: the device lives on, stay hooked
            cc->ringsFailed = false;         // rings are recreated on demand
            cc->InvalidateAfterApply();      // state may have changed while we were unhooked
            *reinterpret_cast<void***>(self) = cc->vt;
        }
        return r;
    }
    rel(self);                               // drop the temporary reference
    const ULONG r = rel(self);
    if (r == 0) g_pool.Free(cc);             // refcount did not look as expected: still reclaim the slot
    return r;
}

// ---------------- state blocks (Apply() mutates device state without passing through the device) ----------------
struct SBCtx {
    void*  vt[8];
    void** origVt;
    D3D9Ctx* owner;
};
Pool<SBCtx, 256> g_sbPool;
constexpr unsigned SB_Release = 2, SB_Apply = 5;

HRESULT STDMETHODCALLTYPE H_SBApply(IDirect3DStateBlock9* self) {
    SBCtx* s = FromSelf<SBCtx>(self);
    D3D9Ctx* c = s->owner;
    c->Flush();
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&IDirect3DStateBlock9::Apply)>::type>(s->origVt[SB_Apply])(self);
    c->InvalidateAfterApply();
    return hr;
}

ULONG STDMETHODCALLTYPE H_SBRelease(IDirect3DStateBlock9* self) {
    SBCtx* s = FromSelf<SBCtx>(self);
    typedef ULONG (STDMETHODCALLTYPE* Fn)(IDirect3DStateBlock9*);
    Fn rel = reinterpret_cast<Fn>(s->origVt[SB_Release]);
    const ULONG r = rel(self);
    if (r == 0) g_sbPool.Free(s);
    return r;
}

void HookStateBlock(D3D9Ctx* owner, IDirect3DStateBlock9* sb) {
    if (!sb || g_sbPool.Find(*reinterpret_cast<void**>(sb))) return;
    SBCtx* s = g_sbPool.Alloc();
    if (!s) { owner->Flush(); owner->passthrough = true; LogText("D3D9 state-block pool exhausted: optimisations disabled"); return; }
    s->owner = owner;
    if (CloneVtable(sb, s->vt, &s->origVt, 8) < 6) { g_sbPool.Free(s); owner->passthrough = true; return; }
    s->vt[SB_Apply]   = reinterpret_cast<void*>(&H_SBApply);
    s->vt[SB_Release] = reinterpret_cast<void*>(&H_SBRelease);
    *reinterpret_cast<void***>(sb) = s->vt;
}

HRESULT STDMETHODCALLTYPE H_CreateStateBlock(IDirect3DDevice9* self, D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9** out) {
    CTX9();
    c->Flush();
    const HRESULT hr = O9(c, S_CreateStateBlock, CreateStateBlock, type, out);
    if (SUCCEEDED(hr) && out && *out) HookStateBlock(c, *out);
    return hr;
}

HRESULT STDMETHODCALLTYPE H_BeginStateBlock(IDirect3DDevice9* self) {
    CTX9();
    c->Flush();
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&IDirect3DDevice9::BeginStateBlock)>::type>(c->origVt[S_BeginStateBlock])(c->dev);
    if (SUCCEEDED(hr)) c->recording = true;      // Set* calls are recorded, not applied: no filtering / batching meanwhile
    return hr;
}

HRESULT STDMETHODCALLTYPE H_EndStateBlock(IDirect3DDevice9* self, IDirect3DStateBlock9** out) {
    CTX9();
    const HRESULT hr = O9(c, S_EndStateBlock, EndStateBlock, out);
    c->recording = false;
    if (SUCCEEDED(hr) && out && *out) HookStateBlock(c, *out);
    return hr;
}

// --------------------------------------------------------------------------------------
// ---------------------------------------------------------------------------------------------------
// Anything that touches GPU-visible data or observes GPU work must see all PENDING (deferred) draws first:
//   buffer Lock / texture LockRect  -> pending draws must read the OLD contents (ring buffers: DISCARD/NOOVERWRITE)
//   IDirect3DQuery9::Issue          -> occlusion queries must cover the draws between Begin and End
// Resource objects are not wrapped; their class vtables are patched in place (once per vtable) and the
// original pointers are kept in a small table.
// ---------------------------------------------------------------------------------------------------
struct ClassPatch { void** vt; unsigned slot; void* orig; };
constexpr LONG kMaxPatches = 96;
ClassPatch    g_patches[kMaxPatches];
volatile LONG g_nPatches;

void* OrigFor(void* self, unsigned slot) {
    void** vt = *reinterpret_cast<void***>(self);
    LONG n = g_nPatches; if (n > kMaxPatches) n = kMaxPatches;
    for (LONG i = 0; i < n; ++i) if (g_patches[i].vt == vt && g_patches[i].slot == slot) return g_patches[i].orig;
    return nullptr;
}

SRWLOCK g_patchLock = SRWLOCK_INIT;

// Slow path is serialised: two threads can no longer both capture the "original" of the same slot (the second would
// capture our own hook -> infinite recursion). The entry is complete BEFORE g_nPatches publishes it, and the hook is
// installed only after that, so OrigFor never sees a half-written entry and a failed VirtualProtect burns no slot.
void PatchClassSlot(void* obj, unsigned slot, void* hook) {
    if (!obj || OrigFor(obj, slot)) return;            // lock-free fast path
    void** vt = *reinterpret_cast<void***>(obj);
    AcquireSRWLockExclusive(&g_patchLock);
    if (!OrigFor(obj, slot)) {                         // re-check inside the lock
        const LONG i = g_nPatches;
        DWORD old = 0;
        if (i < kMaxPatches && VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) {
            g_patches[i].vt = vt; g_patches[i].slot = slot; g_patches[i].orig = vt[slot];
            MemoryBarrier();
            InterlockedExchange(&g_nPatches, i + 1);   // publish the complete entry
            vt[slot] = hook;                           // hook becomes reachable only now
            VirtualProtect(&vt[slot], sizeof(void*), old, &old);
        }
    }
    ReleaseSRWLockExclusive(&g_patchLock);
}

void FlushAllD3D9() { g_pool.ForEach([](D3D9Ctx* c) { c->Flush(); }); }

HRESULT STDMETHODCALLTYPE H_BufferLock(void* self, UINT off, UINT size, void** pp, DWORD flags) {          // VB/IB::Lock (slot 11)
    FlushAllD3D9();
    typedef HRESULT (STDMETHODCALLTYPE* Fn)(void*, UINT, UINT, void**, DWORD);
    return reinterpret_cast<Fn>(OrigFor(self, 11))(self, off, size, pp, flags);
}
HRESULT STDMETHODCALLTYPE H_TexLockRect(void* self, UINT level, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags) {   // Texture::LockRect (19)
    FlushAllD3D9();
    typedef HRESULT (STDMETHODCALLTYPE* Fn)(void*, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
    return reinterpret_cast<Fn>(OrigFor(self, 19))(self, level, lr, r, flags);
}
HRESULT STDMETHODCALLTYPE H_CubeLockRect(void* self, D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags) {
    FlushAllD3D9();
    typedef HRESULT (STDMETHODCALLTYPE* Fn)(void*, D3DCUBEMAP_FACES, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
    return reinterpret_cast<Fn>(OrigFor(self, 19))(self, face, level, lr, r, flags);
}
HRESULT STDMETHODCALLTYPE H_SurfLockRect(void* self, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags) {           // Surface::LockRect (13)
    FlushAllD3D9();
    typedef HRESULT (STDMETHODCALLTYPE* Fn)(void*, D3DLOCKED_RECT*, const RECT*, DWORD);
    return reinterpret_cast<Fn>(OrigFor(self, 13))(self, lr, r, flags);
}
HRESULT STDMETHODCALLTYPE H_QueryIssue(void* self, DWORD flags) {                                              // Query::Issue (6)
    FlushAllD3D9();
    typedef HRESULT (STDMETHODCALLTYPE* Fn)(void*, DWORD);
    return reinterpret_cast<Fn>(OrigFor(self, 6))(self, flags);
}

HRESULT STDMETHODCALLTYPE H_CreateVertexBuffer(IDirect3DDevice9* self, UINT len, DWORD usage, DWORD fvf, D3DPOOL pool,
        IDirect3DVertexBuffer9** pp, HANDLE* sh) {
    CTX9();
    const HRESULT hr = O9(c, S_CreateVertexBuffer, CreateVertexBuffer, len, usage, fvf, pool, pp, sh);
    if (SUCCEEDED(hr) && pp && *pp) PatchClassSlot(*pp, 11, reinterpret_cast<void*>(&H_BufferLock));
    return hr;
}
HRESULT STDMETHODCALLTYPE H_CreateIndexBuffer(IDirect3DDevice9* self, UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
        IDirect3DIndexBuffer9** pp, HANDLE* sh) {
    CTX9();
    const HRESULT hr = O9(c, S_CreateIndexBuffer, CreateIndexBuffer, len, usage, fmt, pool, pp, sh);
    if (SUCCEEDED(hr) && pp && *pp) PatchClassSlot(*pp, 11, reinterpret_cast<void*>(&H_BufferLock));
    return hr;
}
HRESULT STDMETHODCALLTYPE H_CreateTexture(IDirect3DDevice9* self, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt,
        D3DPOOL pool, IDirect3DTexture9** pp, HANDLE* sh) {
    CTX9();
    const HRESULT hr = O9(c, S_CreateTexture, CreateTexture, w, h, levels, usage, fmt, pool, pp, sh);
    if (SUCCEEDED(hr) && pp && *pp) PatchClassSlot(*pp, 19, reinterpret_cast<void*>(&H_TexLockRect));
    return hr;
}
HRESULT STDMETHODCALLTYPE H_CreateCubeTexture(IDirect3DDevice9* self, UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt,
        D3DPOOL pool, IDirect3DCubeTexture9** pp, HANDLE* sh) {
    CTX9();
    const HRESULT hr = O9(c, S_CreateCubeTexture, CreateCubeTexture, edge, levels, usage, fmt, pool, pp, sh);
    if (SUCCEEDED(hr) && pp && *pp) PatchClassSlot(*pp, 19, reinterpret_cast<void*>(&H_CubeLockRect));
    return hr;
}
HRESULT STDMETHODCALLTYPE H_CreateOffscreenPlainSurface(IDirect3DDevice9* self, UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool,
        IDirect3DSurface9** pp, HANDLE* sh) {
    CTX9();
    const HRESULT hr = O9(c, S_CreateOffscreenPlainSurface, CreateOffscreenPlainSurface, w, h, fmt, pool, pp, sh);
    if (SUCCEEDED(hr) && pp && *pp) PatchClassSlot(*pp, 13, reinterpret_cast<void*>(&H_SurfLockRect));
    return hr;
}
HRESULT STDMETHODCALLTYPE H_CreateQuery(IDirect3DDevice9* self, D3DQUERYTYPE type, IDirect3DQuery9** pp) {
    CTX9();
    const HRESULT hr = O9(c, S_CreateQuery, CreateQuery, type, pp);
    if (SUCCEEDED(hr) && pp && *pp) PatchClassSlot(*pp, 6, reinterpret_cast<void*>(&H_QueryIssue));
    return hr;
}

void* HookDevice(IDirect3DDevice9* dev, bool isEx, bool late = false) {
    if (!dev) return dev;
    if (g_pool.Find(*reinterpret_cast<void**>(dev))) return dev;      // already hooked
    D3D9Ctx* c = g_pool.Alloc();
    if (!c) { LogText("D3D9 device pool exhausted - device left unhooked"); return dev; }
    c->dev = dev; c->isEx = isEx;
    const size_t n = CloneVtable(dev, c->vt, &c->origVt, kMaxVtSlots);
    if (n < 119 || (isEx && n < 131)) { g_pool.Free(c); LogText("IDirect3DDevice9 vtable unexpectedly small - device NOT hooked"); return dev; }

    // Fresh device (proxy mode): every binding is NULL. Device wrapped late: the game may already have bound stream 0 / IB.
    if (late) c->InvalidateAfterApply(true); else c->s0Known = c->ibKnown = true;
    c->declStreams = 0xFFFFu;          // unknown until the game sets an FVF / declaration
    c->blk.dirtyFlags = DF_ALL;

    c->vt[S_Release]               = reinterpret_cast<void*>(&H_Release);
    c->vt[S_Reset]                 = reinterpret_cast<void*>(&H_Reset);
    c->vt[S_Present]               = reinterpret_cast<void*>(&H_Present);
    c->vt[S_SetRenderState]        = reinterpret_cast<void*>(&H_SetRenderState);
    c->vt[S_SetTextureStageState]  = reinterpret_cast<void*>(&H_SetTextureStageState);
    c->vt[S_SetSamplerState]       = reinterpret_cast<void*>(&H_SetSamplerState);
    c->vt[S_SetTexture]            = reinterpret_cast<void*>(&H_SetTexture);
    c->vt[S_SetVertexShader]       = reinterpret_cast<void*>(&H_SetVertexShader);
    c->vt[S_SetPixelShader]        = reinterpret_cast<void*>(&H_SetPixelShader);
    c->vt[S_SetFVF]                = reinterpret_cast<void*>(&H_SetFVF);
    c->vt[S_SetVertexDeclaration]  = reinterpret_cast<void*>(&H_SetVertexDeclaration);
    c->vt[S_SetStreamSource]       = reinterpret_cast<void*>(&H_SetStreamSource);
    c->vt[S_SetStreamSourceFreq]   = reinterpret_cast<void*>(&H_SetStreamSourceFreq);
    c->vt[S_SetIndices]            = reinterpret_cast<void*>(&H_SetIndices);
    c->vt[S_DrawPrimitiveUP]       = reinterpret_cast<void*>(&H_DrawPrimitiveUP);
    c->vt[S_DrawIndexedPrimitiveUP]= reinterpret_cast<void*>(&H_DrawIndexedPrimitiveUP);
    c->vt[S_DrawIndexedPrimitive]  = reinterpret_cast<void*>(&H_DrawIndexedPrimitive);
    c->vt[S_CreateStateBlock]      = reinterpret_cast<void*>(&H_CreateStateBlock);
    c->vt[S_BeginStateBlock]       = reinterpret_cast<void*>(&H_BeginStateBlock);
    c->vt[S_EndStateBlock]         = reinterpret_cast<void*>(&H_EndStateBlock);
    c->vt[S_CreateVertexBuffer]    = reinterpret_cast<void*>(&H_CreateVertexBuffer);
    c->vt[S_CreateIndexBuffer]     = reinterpret_cast<void*>(&H_CreateIndexBuffer);
    c->vt[S_CreateTexture]         = reinterpret_cast<void*>(&H_CreateTexture);
    c->vt[S_CreateCubeTexture]     = reinterpret_cast<void*>(&H_CreateCubeTexture);
    c->vt[S_CreateOffscreenPlainSurface] = reinterpret_cast<void*>(&H_CreateOffscreenPlainSurface);
    c->vt[S_CreateQuery]           = reinterpret_cast<void*>(&H_CreateQuery);
    if (isEx) {
        c->vt[S_PresentEx] = reinterpret_cast<void*>(&H_PresentEx);
        c->vt[S_ResetEx]   = reinterpret_cast<void*>(&H_ResetEx);
    }

    // Everything else that can change what a pending draw would render, or that reads/writes GPU resources:
    // flush first, then forward unchanged. (Superset of the table in spec section 4.)
#define F9(Slot, Name) FB_PATCH_FLUSH(D3D9Ctx, c, Slot, IDirect3DDevice9, Name)
    F9(S_SetRenderTarget, SetRenderTarget);           F9(S_SetDepthStencilSurface, SetDepthStencilSurface);
    F9(S_BeginScene, BeginScene);                     F9(S_EndScene, EndScene);
    F9(S_Clear, Clear);                               F9(S_SetTransform, SetTransform);
    F9(S_MultiplyTransform, MultiplyTransform);       F9(S_SetViewport, SetViewport);
    F9(S_SetMaterial, SetMaterial);                   F9(S_SetLight, SetLight);
    F9(S_LightEnable, LightEnable);                   F9(S_SetClipPlane, SetClipPlane);
    F9(S_SetClipStatus, SetClipStatus);               F9(S_SetPaletteEntries, SetPaletteEntries);
    F9(S_SetCurrentTexturePalette, SetCurrentTexturePalette);
    F9(S_SetScissorRect, SetScissorRect);             F9(S_SetSoftwareVertexProcessing, SetSoftwareVertexProcessing);
    F9(S_SetNPatchMode, SetNPatchMode);               F9(S_ProcessVertices, ProcessVertices);
    F9(S_SetVertexShaderConstantF, SetVertexShaderConstantF);
    F9(S_SetVertexShaderConstantI, SetVertexShaderConstantI);
    F9(S_SetVertexShaderConstantB, SetVertexShaderConstantB);
    F9(S_SetPixelShaderConstantF, SetPixelShaderConstantF);
    F9(S_SetPixelShaderConstantI, SetPixelShaderConstantI);
    F9(S_SetPixelShaderConstantB, SetPixelShaderConstantB);
    F9(S_StretchRect, StretchRect);                   F9(S_ColorFill, ColorFill);
    F9(S_UpdateSurface, UpdateSurface);               F9(S_UpdateTexture, UpdateTexture);
    F9(S_GetRenderTargetData, GetRenderTargetData);   F9(S_GetFrontBufferData, GetFrontBufferData);
    FB_PATCH_FLUSH_DRAW(D3D9Ctx, c, S_DrawPrimitive, IDirect3DDevice9, DrawPrimitive);
    FB_PATCH_FLUSH_DRAW(D3D9Ctx, c, S_DrawRectPatch, IDirect3DDevice9, DrawRectPatch);
    FB_PATCH_FLUSH_DRAW(D3D9Ctx, c, S_DrawTriPatch,  IDirect3DDevice9, DrawTriPatch);
#undef F9

    *reinterpret_cast<void***>(dev) = c->vt;      // publish last
    LogBanner("D3D9");
    LogHook("IDirect3DDevice9::DrawPrimitiveUP", c->origVt[S_DrawPrimitiveUP]);
    LogHook("IDirect3DDevice9::DrawIndexedPrimitiveUP", c->origVt[S_DrawIndexedPrimitiveUP]);
    LogHook("IDirect3DDevice9::DrawIndexedPrimitive", c->origVt[S_DrawIndexedPrimitive]);
    return dev;
}

// ---------------- IDirect3D9 factory hook (proxy mode) ----------------
struct D3D9Factory {
    void*  vt[32];
    void** origVt;
};
Pool<D3D9Factory, 4> g_facPool;
constexpr unsigned F_Release = 2, F_CreateDevice = 16, F_CreateDeviceEx = 20;

HRESULT STDMETHODCALLTYPE H_CreateDevice(IDirect3D9* self, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
        D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    D3D9Factory* f = FromSelf<D3D9Factory>(self);
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&IDirect3D9::CreateDevice)>::type>(f->origVt[F_CreateDevice])(
        self, adapter, type, focus, flags, pp, out);
    // D3DCREATE_MULTITHREADED devices may be used concurrently; our state tracking is single-threaded -> leave them alone.
    LogText("IDirect3D9::CreateDevice intercepted");
    if (SUCCEEDED(hr) && out && *out && (flags & D3DCREATE_MULTITHREADED))
        LogText("CreateDevice used D3DCREATE_MULTITHREADED: device left unhooked (state tracking is single-threaded)");
    if (SUCCEEDED(hr) && out && *out && !(flags & D3DCREATE_MULTITHREADED)) HookDevice(*out, false);
    return hr;
}

HRESULT STDMETHODCALLTYPE H_CreateDeviceEx(IDirect3D9Ex* self, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
        D3DPRESENT_PARAMETERS* pp, D3DDISPLAYMODEEX* fs, IDirect3DDevice9Ex** out) {
    D3D9Factory* f = FromSelf<D3D9Factory>(self);
    const HRESULT hr = reinterpret_cast<PmfFn<decltype(&IDirect3D9Ex::CreateDeviceEx)>::type>(f->origVt[F_CreateDeviceEx])(
        self, adapter, type, focus, flags, pp, fs, out);
    LogText("IDirect3D9Ex::CreateDeviceEx intercepted");
    if (SUCCEEDED(hr) && out && *out && (flags & D3DCREATE_MULTITHREADED))
        LogText("CreateDeviceEx used D3DCREATE_MULTITHREADED: device left unhooked (state tracking is single-threaded)");
    if (SUCCEEDED(hr) && out && *out && !(flags & D3DCREATE_MULTITHREADED)) HookDevice(*out, true);
    return hr;
}

ULONG STDMETHODCALLTYPE H_FactoryRelease(IDirect3D9* self) {
    D3D9Factory* f = FromSelf<D3D9Factory>(self);
    typedef ULONG (STDMETHODCALLTYPE* Fn)(IDirect3D9*);
    Fn rel = reinterpret_cast<Fn>(f->origVt[F_Release]);
    const ULONG r = rel(self);
    if (r == 0) g_facPool.Free(f);
    return r;
}

void HookFactory(IDirect3D9* d3d, bool ex) {
    if (!d3d || g_facPool.Find(*reinterpret_cast<void**>(d3d))) return;
    D3D9Factory* f = g_facPool.Alloc();
    if (!f) return;
    const size_t n = CloneVtable(d3d, f->vt, &f->origVt, 32);
    if (n < 17 || (ex && n < 21)) { g_facPool.Free(f); LogText("IDirect3D9 vtable unexpectedly small - factory NOT hooked"); return; }
    f->vt[F_Release]      = reinterpret_cast<void*>(&H_FactoryRelease);
    f->vt[F_CreateDevice] = reinterpret_cast<void*>(&H_CreateDevice);
    if (ex) f->vt[F_CreateDeviceEx] = reinterpret_cast<void*>(&H_CreateDeviceEx);
    *reinterpret_cast<void***>(d3d) = f->vt;
    LogText("IDirect3D9 factory hooked (CreateDevice will be intercepted)");
}

HMODULE RealD3D9() { static HMODULE m = LoadSystemDll(L"d3d9.dll"); return m; }

bool IsOurs9(void* p) { return g_pool.Find(*reinterpret_cast<void**>(p)) != nullptr; }

} // anonymous namespace

// ======================================================================================
// Backend entry points
// ======================================================================================
namespace fb {

void* D3D9_Wrap(void* p) {
    IDirect3DDevice9* d = static_cast<IDirect3DDevice9*>(p);
    if (IsOurs9(p)) return p;
    IDirect3DDevice9Ex* ex = nullptr;
    const bool isEx = SUCCEEDED(d->QueryInterface(__uuidof(IDirect3DDevice9Ex), reinterpret_cast<void**>(&ex))) && ex;
    if (ex) ex->Release();
    return HookDevice(d, isEx, true);
}

bool D3D9_Control(void* p, bool destroy) {
    D3D9Ctx* c = g_pool.Find(*reinterpret_cast<void**>(p));
    if (!c) return false;
    c->Flush();
    if (destroy) {
        c->ReleaseRings();
        *reinterpret_cast<void***>(p) = c->origVt;
        g_pool.Free(c);
    }
    return true;
}

} // namespace fb

// ======================================================================================
// d3d9.dll proxy exports (undecorated names come from d3d9.def)
// ======================================================================================
extern "C" IDirect3D9* WINAPI Direct3DCreate9(UINT sdk) {
    typedef IDirect3D9* (WINAPI* Fn)(UINT);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D9(), "Direct3DCreate9"));
    if (!real) return nullptr;
    LogText("Direct3DCreate9 intercepted");
    IDirect3D9* d = real(sdk);
    HookFactory(d, false);
    return d;
}

extern "C" HRESULT WINAPI Direct3DCreate9Ex(UINT sdk, IDirect3D9Ex** out) {
    typedef HRESULT (WINAPI* Fn)(UINT, IDirect3D9Ex**);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D9(), "Direct3DCreate9Ex"));
    if (!real) return D3DERR_NOTAVAILABLE;
    const HRESULT hr = real(sdk, out);
    LogText("Direct3DCreate9Ex intercepted");
    if (SUCCEEDED(hr) && out && *out) HookFactory(*out, true);
    return hr;
}

extern "C" int WINAPI D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR name) {
    typedef int (WINAPI* Fn)(D3DCOLOR, LPCWSTR);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D9(), "D3DPERF_BeginEvent"));
    return real ? real(col, name) : -1;
}
extern "C" int WINAPI D3DPERF_EndEvent(void) {
    typedef int (WINAPI* Fn)(void);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D9(), "D3DPERF_EndEvent"));
    return real ? real() : -1;
}
extern "C" void WINAPI D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR name) {
    typedef void (WINAPI* Fn)(D3DCOLOR, LPCWSTR);
    static Fn real = reinterpret_cast<Fn>(GetProcAddress(RealD3D9(), "D3DPERF_SetMarker"));
    if (real) real(col, name);
}
