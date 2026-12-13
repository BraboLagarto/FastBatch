// FastBatch.cpp - DllMain, self-regenerating log (spec section 5), DXGI Present hook, C-ABI (1.3)
#include "FastBatch.h"
#include <dxgi1_2.h>

namespace fb {
namespace {

// ---------------------------------------------------------------------------
// Tiny formatter: no CRT printf, no heap. (wsprintfA has no reliable 64-bit support.)
// ---------------------------------------------------------------------------
struct LineBuf {
    char b[512];
    int  n = 0;
    void C(char ch) { if (n < (int)sizeof(b) - 1) b[n++] = ch; }
    void S(const char* s) { while (*s) C(*s++); }
    void U(uint64_t v, bool commas = false) {
        char t[24]; int k = 0;
        do { t[k++] = char('0' + (v % 10)); v /= 10; } while (v);
        for (int i = k - 1; i >= 0; --i) { C(t[i]); if (commas && i > 0 && (i % 3) == 0) C(','); }
    }
    void UPad(uint64_t v, int width) {   // left-aligned, space padded
        const int start = n; U(v);
        while (n - start < width) C(' ');
    }
    void Hex(uintptr_t v) {
        S("0x");
        for (int i = (int)sizeof(uintptr_t) * 2 - 1; i >= 0; --i) C("0123456789ABCDEF"[(v >> (i * 4)) & 0xF]);
    }
};

constexpr uint32_t kMaxLogBytes = 256 * 1024;   // 256 KB cap

HANDLE   g_hLog = INVALID_HANDLE_VALUE;
uint32_t g_bytes = 0;
SRWLOCK  g_lock = SRWLOCK_INIT;

const char* ArchName() {
#ifdef FB_ARCH_X64
    return "x64";
#else
    return "x86";
#endif
}

void WriteHeader() {   // lock held
    LineBuf l;
    l.S("[FastBatch] Log Regenerated | Arch: "); l.S(ArchName());
    l.S(" | PID: "); l.U(GetCurrentProcessId()); l.S("\r\n");
    l.S("--------------------------------------------------------------------------------\r\n");
    DWORD w = 0;
    WriteFile(g_hLog, l.b, (DWORD)l.n, &w, nullptr);
    g_bytes = w;
}

void Emit(LineBuf& l) {
    l.S("\r\n");
    AcquireSRWLockExclusive(&g_lock);
    if (g_hLog != INVALID_HANDLE_VALUE) {
        if (g_bytes + (uint32_t)l.n > kMaxLogBytes) {      // regenerate: truncate and write a fresh header
            SetFilePointer(g_hLog, 0, nullptr, FILE_BEGIN);
            SetEndOfFile(g_hLog);
            WriteHeader();
        }
        DWORD w = 0;
        WriteFile(g_hLog, l.b, (DWORD)l.n, &w, nullptr);
        g_bytes += w;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

} // namespace

void LogInit() {
    wchar_t path[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);   // directory of the game executable
    if (!n || n >= MAX_PATH) return;
    // FastBatch_<exe name>.log: tells games apart, and a launcher no longer overwrites the game's log
    DWORD dir = n;
    while (dir > 0 && path[dir - 1] != L'\\') --dir;
    DWORD end = n;                                           // end of the name without its extension
    while (end > dir && path[end - 1] != L'.') --end;
    end = end > dir ? end - 1 : n;
    wchar_t stem[MAX_PATH];
    const DWORD len = end - dir;
    for (DWORD i = 0; i < len; ++i) stem[i] = path[dir + i];
    DWORD o = dir;                                           // path has 32 spare characters: prefix + ".log" fit
    for (const wchar_t* s = L"FastBatch_"; *s; ++s) path[o++] = *s;
    for (DWORD i = 0; i < len; ++i) path[o++] = stem[i];
    for (const wchar_t* s = L".log"; *s; ++s) path[o++] = *s;
    path[o] = 0;
    AcquireSRWLockExclusive(&g_lock);
    // CREATE_ALWAYS wipes any previous session's log
    g_hLog = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_hLog != INVALID_HANDLE_VALUE) WriteHeader();
    ReleaseSRWLockExclusive(&g_lock);
}

void LogShutdown() {
    AcquireSRWLockExclusive(&g_lock);
    if (g_hLog != INVALID_HANDLE_VALUE) { CloseHandle(g_hLog); g_hLog = INVALID_HANDLE_VALUE; }
    ReleaseSRWLockExclusive(&g_lock);
}

void LogBanner(const char* api) {
    LineBuf l;
    l.S("[FastBatch] Init | Arch: "); l.S(ArchName());
    l.S(" | API: "); l.S(api);
    l.S(" | RingBuffer: "); l.U(FB_RING_BUFFER_BYTES / 1024); l.S(" KB");
    l.S(" | PID: "); l.U(GetCurrentProcessId());
    Emit(l);
}

void LogHook(const char* name, const void* addr) {
    LineBuf l;
    l.S("[FastBatch] Hooked "); l.S(name); l.S(" ("); l.Hex((uintptr_t)addr); l.S(")");
    Emit(l);
}

void LogText(const char* msg) {
    LineBuf l; l.S("[FastBatch] "); l.S(msg); Emit(l);
}

void LogGuid(const char* prefix, const GUID& g) {
    LineBuf l;
    l.S("[FastBatch] "); l.S(prefix); l.S(" {");
    auto hex = [&](uint64_t v, int digits) { for (int i = digits - 1; i >= 0; --i) l.C("0123456789ABCDEF"[(v >> (i * 4)) & 0xF]); };
    hex(g.Data1, 8); l.C('-'); hex(g.Data2, 4); l.C('-'); hex(g.Data3, 4); l.C('-');
    hex(((uint64_t)g.Data4[0] << 8) | g.Data4[1], 4); l.C('-');
    for (int i = 2; i < 8; ++i) hex(g.Data4[i], 2);
    l.C('}');
    Emit(l);
}

HMODULE g_self = nullptr;
Config  g_cfg  = { 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 0, 1, 0, 0 };

namespace {
const char kDefaultIni[] = R"FBINI(; FastBatch.ini - created automatically on first run. Keep it next to the game executable.
; 1 = on, 0 = off. Read once at startup: restart the game after editing.
; Delete this file to get a fresh copy with the defaults. Options added by a newer version are appended to an
; existing file with their default value; your own settings are never changed.

[FastBatch]
; Merge contiguous draw calls (D3D11). Turn off to keep only the state de-duplication.
D3D11_MergeDraws=1
; Direct3D 9
D3D9_MergeIndexedDraws=1
D3D9_BatchUP=1
D3D9_BatchUPVertex=1
D3D9_BatchUPIndexed=1

[D3D11]
; DrawIndexedInstanced: merge single-instance draws over contiguous indices
InstancedBatching=1
; ... and contiguous instance ranges of the same mesh (only when the vertex shader does not read SV_InstanceID)
InstanceRangeMerge=1
; Drop *SetConstantBuffers/1 and *SetShaderResources calls that rebind exactly what is already bound
ConstantBufferDedup=1
ShaderResourceDedup=1
; EXPERIMENTAL: do not upload a constant buffer whose contents did not change (immediate context only)
SkipUnchangedConstants=0
; EXPERIMENTAL: hold constant buffer writes until a draw or dispatch uses the buffer (immediate context only)
UploadOnlyWhenUsed=0
; 1 = log what ends batches and how redundant the binds are, plus a suggested configuration. Costs a little CPU.
Diagnostics=0

[D3D12]
; Merge contiguous single-instance DrawIndexedInstanced draws
DrawMerge=1
; Drop calls that rebind exactly what is already bound: descriptor heaps, the compute root signature, root descriptor
; tables and root CBV/SRV/UAV views. Root constants and index/vertex buffers are left alone.
BindDedup=1
Diagnostics=0

[Compat]
; Forget cached D3D11 state after every Present (overlays such as Special K, ReShade or RTSS draw there)
D3D11_ResyncAfterPresent=1

[Chain]
; Load ANOTHER wrapper behind FastBatch instead of the system DLL, e.g. a renamed ReShade, Special K or dgVoodoo.
; The key is the API (d3d9, d3d11, d3d12); the value is a file name next to the game executable, or a full path.
; Leave a key empty to use the DLL in System32. Pointing a key at FastBatch itself is ignored.
; Example: d3d12=d3d12_next.dll
d3d9=
d3d11=
d3d12=
)FBINI";

// FastBatch.ini next to the game executable
bool IniPath(wchar_t (&path)[MAX_PATH + 32]) {
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    while (n > 0 && path[n - 1] != L'\\') --n;
    const wchar_t name[] = L"FastBatch.ini";
    for (size_t i = 0; i < sizeof(name) / sizeof(name[0]); ++i) path[n + i] = name[i];
    return true;
}
}

// Adds to an existing ini every key of the default text that it lacks. [Chain] is left alone (empty means unset).
void AddMissingKeys(const wchar_t* path) {
    wchar_t section[32] = L"", key[48], value[16], probe[4];
    uint64_t added = 0, failed = 0;
    for (const char* p = kDefaultIni; *p;) {
        const char* end = p;
        while (*end && *end != '\n') ++end;
        if (*p == '[') {
            size_t n = 0;
            for (const char* q = p + 1; q < end && *q != ']' && n + 1 < 32; ++q) section[n++] = (wchar_t)*q;
            section[n] = 0;
        } else if (*p != ';' && p != end && lstrcmpW(section, L"Chain") != 0) {
            const char* q = p;
            size_t n = 0;
            for (; q < end && *q != '=' && n + 1 < 48; ++q) key[n++] = (wchar_t)*q;
            key[n] = 0;
            if (q < end && *q == '=') {
                n = 0;
                for (++q; q < end && n + 1 < 16; ++q) value[n++] = (wchar_t)*q;
                value[n] = 0;
                // "\x01" can only come back when the key is absent
                GetPrivateProfileStringW(section, key, L"\x01", probe, 4, path);
                if (probe[0] == L'\x01') {
                    if (WritePrivateProfileStringW(section, key, value, path)) ++added; else ++failed;
                }
            }
        }
        p = *end ? end + 1 : end;
    }
    if (added || failed) LogCounters("FastBatch.ini updated | options added | could not be written", added, failed, 0, 0);
}

// Writes the default ini when there is none. CREATE_NEW makes it race-free if several wrappers start together.
void CreateDefaultIni(const wchar_t* path) {
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) return;
        LogCounters("FastBatch.ini not found and could not be created (Win32 error)", e, 0, 0, 0);
        return;
    }
    static char buf[sizeof(kDefaultIni) * 2];
    size_t n = 0;
    for (const char* p = kDefaultIni; *p; ++p) { if (*p == '\n') buf[n++] = '\r'; buf[n++] = *p; }   // CRLF
    DWORD written = 0;
    const BOOL ok = WriteFile(h, buf, (DWORD)n, &written, nullptr);
    CloseHandle(h);
    LogText(ok && written == n ? "FastBatch.ini not found: created one next to the executable with the defaults"
                               : "FastBatch.ini was created but writing it failed");
}

void LoadConfig() {
    wchar_t path[MAX_PATH + 32];
    if (!IniPath(path)) return;
    CreateDefaultIni(path);
    AddMissingKeys(path);
    g_cfg.d3d9MergeIndexed = GetPrivateProfileIntW(L"FastBatch", L"D3D9_MergeIndexedDraws", 1, path) != 0;
    g_cfg.d3d9BatchUP      = GetPrivateProfileIntW(L"FastBatch", L"D3D9_BatchUP", 1, path) != 0;
    g_cfg.d3d11MergeDraws  = GetPrivateProfileIntW(L"FastBatch", L"D3D11_MergeDraws", 1, path) != 0;
    g_cfg.d3d9BatchUPVertex  = GetPrivateProfileIntW(L"FastBatch", L"D3D9_BatchUPVertex",  1, path) != 0;
    g_cfg.d3d9BatchUPIndexed = GetPrivateProfileIntW(L"FastBatch", L"D3D9_BatchUPIndexed", 1, path) != 0;
    g_cfg.d3d11Instanced     = GetPrivateProfileIntW(L"D3D11", L"InstancedBatching",  1, path) != 0;
    g_cfg.d3d11InstanceRange = GetPrivateProfileIntW(L"D3D11", L"InstanceRangeMerge", 1, path) != 0;
    g_cfg.d3d11Diag          = GetPrivateProfileIntW(L"D3D11", L"Diagnostics", 0, path) != 0;
    g_cfg.d3d11CBDedup       = GetPrivateProfileIntW(L"D3D11", L"ConstantBufferDedup", 1, path) != 0;
    g_cfg.d3d11SRVDedup      = GetPrivateProfileIntW(L"D3D11", L"ShaderResourceDedup", 1, path) != 0;
    g_cfg.d3d11SkipCB        = GetPrivateProfileIntW(L"D3D11", L"SkipUnchangedConstants", 0, path) != 0;
    g_cfg.d3d11DeferCB       = GetPrivateProfileIntW(L"D3D11", L"UploadOnlyWhenUsed", 0, path) != 0;
    g_cfg.d3d12Diag          = GetPrivateProfileIntW(L"D3D12", L"Diagnostics", 0, path) != 0;
    g_cfg.d3d12MergeDraws    = GetPrivateProfileIntW(L"D3D12", L"DrawMerge", 1, path) != 0;
    g_cfg.d3d12BindDedup     = GetPrivateProfileIntW(L"D3D12", L"BindDedup", 1, path) != 0;
    g_cfg.d3d11Resync      = GetPrivateProfileIntW(L"Compat", L"D3D11_ResyncAfterPresent", 1, path) != 0;
    LogCounters("config: D3D9 merge indexed | D3D9 batch UP | D3D11 merge draws | FastBatch.ini found",
                (uint64_t)g_cfg.d3d9MergeIndexed, (uint64_t)g_cfg.d3d9BatchUP, (uint64_t)g_cfg.d3d11MergeDraws,
                GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES ? 1 : 0);
}

void LogCounters(const char* label, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    LineBuf l;
    l.S("[FastBatch] "); l.S(label); l.S(": ");
    l.U(a, true); l.S(" | "); l.U(b, true); l.S(" | "); l.U(c, true); l.S(" | "); l.U(d, true);
    Emit(l);
}

void LogD3D12Status(uint64_t hooked, uint64_t skipped, uint64_t passthrough) {
    LineBuf l;
    l.S("[FastBatch] D3D12 command lists | hooked: "); l.U(hooked, true);
    l.S(" | skipped (created via newer IID): "); l.U(skipped, true);
    l.S(" | switched to pass-through: "); l.U(passthrough, true);
    Emit(l);
}

void LogFrame(uint64_t frame, Stats& s) {
    // Called from Present() only: one line per second / 120 frames, never from Draw*/Set*.
    LineBuf l;
    l.S("[FastBatch] Frame "); l.UPad(frame, 6);
    l.S("| Incoming: "); l.U(s.incoming, true);
    l.S(" | Submitted: "); l.U(s.submitted, true);
    if (s.incoming > 0 && s.incoming >= s.submitted) {
        const uint64_t p10 = ((s.incoming - s.submitted) * 1000) / s.incoming;   // tenths of a percent
        l.S(" (-"); l.U(p10 / 10); l.C('.'); l.U(p10 % 10); l.S("%)");
    }
    l.S(" | Redundant States Dropped: "); l.U(s.droppedStates, true);
    l.S(" | Flushes: "); l.U(s.flushes, true);
    Emit(l);
    memset(&s, 0, sizeof(s));
}

namespace {
void NarrowTo(char* dst, int cap, const wchar_t* w) { if (WideCharToMultiByte(CP_UTF8, 0, w, -1, dst, cap, nullptr, nullptr) == 0) dst[0] = 0; }
const wchar_t* BaseName(const wchar_t* p) { const wchar_t* b = p; for (; *p; ++p) if (*p == L'\\' || *p == L'/') b = p + 1; return b; }
}

// Loads the "real" API DLL. Default: System32 (SysWOW64 for 32-bit). With FastBatch.ini
//     [Chain]
//     d3d11=d3d11_next.dll        ; relative to the game exe, or an absolute path
// the named DLL is loaded instead, so another wrapper (dgVoodoo, a renamed ReShade/Special K ...) can sit BEHIND us.
HMODULE LoadSystemDll(const wchar_t* name) {
    wchar_t ini[MAX_PATH + 32];
    if (IniPath(ini)) {
        wchar_t key[32]; size_t k = 0;
        while (name[k] && name[k] != L'.' && k < 31) { key[k] = name[k]; ++k; }
        key[k] = 0;
        wchar_t val[MAX_PATH];
        if (GetPrivateProfileStringW(L"Chain", key, L"", val, MAX_PATH, ini) && val[0]) {
            wchar_t full[MAX_PATH * 2];
            const bool absolute = val[1] == L':' || val[0] == L'\\' || val[0] == L'/';
            full[0] = 0;
            if (!absolute) {                                   // next to the game executable
                DWORD n = GetModuleFileNameW(nullptr, full, MAX_PATH);
                while (n > 0 && full[n - 1] != L'\\') --n;
                full[n] = 0;
            }
            size_t o = lstrlenW(full);
            for (size_t i = 0; val[i] && o < MAX_PATH * 2 - 1; ++i) full[o++] = val[i];
            full[o] = 0;
            char msg[400], nb[300];
            HMODULE m = LoadLibraryW(full);
            if (m && m == g_self) { m = nullptr; LogText("[Chain] entry points at FastBatch itself - ignored"); }
            NarrowTo(nb, sizeof(nb), full);
            lstrcpynA(msg, m ? "chain-loaded instead of the system DLL: " : "[Chain] could not load (falling back to System32): ", sizeof(msg));
            lstrcatA(msg, nb);
            LogText(msg);
            if (m) return m;
        }
    }
    wchar_t path[MAX_PATH + 32];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n >= MAX_PATH) return nullptr;
    path[n++] = L'\\';
    for (size_t i = 0; ; ++i) { path[n + i] = name[i]; if (!name[i]) break; }
    return LoadLibraryW(path);
}

// ---------------------------------------------------------------------------
// "Who else is in here?" diagnostics. Everything below only logs; it never changes behaviour.
// ---------------------------------------------------------------------------
void LogModuleOf(const char* what, const void* addr) {
    HMODULE m = nullptr;
    char msg[400], nb[260] = "?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &m) && m) {
        wchar_t path[MAX_PATH];
        if (GetModuleFileNameW(m, path, MAX_PATH)) NarrowTo(nb, sizeof(nb), path);      // full path: two dxgi.dll can be loaded
    }
    // inline-detour entry patterns: jmp rel32, jmp [rip+x]/[abs], push imm32+ret, mov rax,imm64+jmp rax
    const unsigned char* p = static_cast<const unsigned char*>(addr);
    const bool detour = p[0] == 0xE9 || p[0] == 0xEB || (p[0] == 0xFF && p[1] == 0x25) || (p[0] == 0x68 && p[5] == 0xC3) ||
                        (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0);
    lstrcpynA(msg, what, sizeof(msg));
    lstrcatA(msg, " is implemented by ");
    lstrcatA(msg, nb);
    lstrcatA(msg, detour ? " (entry looks inline-detoured by someone)" : "");
    LogText(msg);
}

namespace {
void LogOverlayScan(const char* when) {
    static const wchar_t* const kKnown[] = {
        L"SpecialK64.dll", L"SpecialK32.dll", L"ReShade64.dll", L"ReShade32.dll", L"reshade.dll",
        L"RTSSHooks64.dll", L"RTSSHooks.dll", L"GameOverlayRenderer64.dll", L"GameOverlayRenderer.dll",
        L"DiscordHook64.dll", L"DiscordHook.dll", L"graphics-hook64.dll", L"graphics-hook32.dll",
        L"nvspcap64.dll", L"nvspcap.dll", L"EOSOVH-Win64-Shipping.dll", L"EOSOVH-Win32-Shipping.dll", L"d3d11_chain.dll" };
    char msg[300], nb[100];
    for (const wchar_t* k : kKnown) {
        if (!GetModuleHandleW(k)) continue;
        NarrowTo(nb, sizeof(nb), k);
        lstrcpynA(msg, "loaded alongside us (", sizeof(msg)); lstrcatA(msg, when); lstrcatA(msg, "): "); lstrcatA(msg, nb);
        LogText(msg);
    }
    // A d3d11.dll / dxgi.dll that is not the Windows one means another wrapper lives in the game folder.
    wchar_t sys[MAX_PATH]; const UINT sl = GetSystemDirectoryW(sys, MAX_PATH);
    static const wchar_t* const kNames[] = { L"dxgi.dll", L"d3d11.dll", L"d3d9.dll", L"d3d12.dll" };
    for (const wchar_t* nm : kNames) {
        HMODULE m = GetModuleHandleW(nm);
        wchar_t path[MAX_PATH];
        if (!m || m == g_self || !GetModuleFileNameW(m, path, MAX_PATH) || !sl) continue;
        if (CompareStringOrdinal(path, (int)sl, sys, (int)sl, TRUE) == CSTR_EQUAL) continue;   // lives in System32: fine
        NarrowTo(nb, sizeof(nb), path);
        lstrcpynA(msg, "non-system wrapper DLL loaded (", sizeof(msg)); lstrcatA(msg, when); lstrcatA(msg, "): "); lstrcatA(msg, nb);
        LogText(msg);
    }
}
}

// Graphics-related modules actually loaded in the process. Runs from a timer, NOT from Present, so it also reports on
// games where none of our hooks ever fired (that is exactly when it is needed).
void LogGraphicsModules(const char* when) {
    typedef BOOL (WINAPI* PFN_Enum)(HANDLE, HMODULE*, DWORD, LPDWORD);
    PFN_Enum enumMods = reinterpret_cast<PFN_Enum>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32EnumProcessModules"));
    if (!enumMods) return;
    static HMODULE mods[1024];
    DWORD bytes = 0;
    if (!enumMods(GetCurrentProcess(), mods, sizeof(mods), &bytes)) return;
    const DWORD count = bytes / sizeof(HMODULE) < 1024 ? bytes / sizeof(HMODULE) : 1024;
    wchar_t sys[MAX_PATH]; const UINT sl = GetSystemDirectoryW(sys, MAX_PATH);
    char msg[420], nb[260];
    DWORD shown = 0;
    for (DWORD i = 0; i < count; ++i) {
        wchar_t path[MAX_PATH];
        if (!GetModuleFileNameW(mods[i], path, MAX_PATH)) continue;
        const wchar_t* base = BaseName(path);
        const bool gfx = !_wcsnicmp(base, L"d3d", 3) || !_wcsnicmp(base, L"dxgi", 4) || !_wcsnicmp(base, L"nvapi", 5) ||
                         !_wcsnicmp(base, L"vulkan", 6) || !_wcsnicmp(base, L"opengl", 6) || !_wcsnicmp(base, L"amd_ags", 7) ||
                         !_wcsnicmp(base, L"sl.", 3) || !_wcsnicmp(base, L"nvngx", 5);
        if (!gfx) continue;
        const bool system = sl && CompareStringOrdinal(path, (int)sl, sys, (int)sl, TRUE) == CSTR_EQUAL;
        NarrowTo(nb, sizeof(nb), path);
        lstrcpynA(msg, "graphics module (", sizeof(msg)); lstrcatA(msg, when); lstrcatA(msg, "): ");
        lstrcatA(msg, nb);
        lstrcatA(msg, mods[i] == g_self ? "  <-- FastBatch" : (system ? "  [system]" : "  [NOT in System32]"));
        LogText(msg);
        ++shown;
    }
    if (!shown) LogText("graphics module scan found nothing");
}

DWORD WINAPI ModuleSnapshotThread(LPVOID) {
    Sleep(20000); LogGraphicsModules("20 s after load");
    Sleep(40000); LogGraphicsModules("60 s after load");
    return 0;
}

// ---------------------------------------------------------------------------
// DXGI Present hook (frame boundary for D3D11/D3D12)
// ---------------------------------------------------------------------------
namespace {

typedef HRESULT (STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE* PFN_Present1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
volatile LONG g_dxgiHooked = 0;

// One original per patched vtable. Wrappers (ReShade, Special K ...) hand the game their own swap-chain class with its
// own vtable, while the runtime's real swap chain has another: a single global "original" would make one of them call
// the other's Present with the wrong `this`.
constexpr int kMaxSwapVt = 8;
struct PresentEntry  { void** vt; PFN_Present  orig; };
struct Present1Entry { void** vt; PFN_Present1 orig; };
PresentEntry  g_pr[kMaxSwapVt];   volatile LONG g_prN  = 0;
Present1Entry g_pr1[kMaxSwapVt];  volatile LONG g_pr1N = 0;

template <class E, class F> F LookupOrig(E* tbl, volatile LONG& count, void** vt) {
    const LONG n = count < kMaxSwapVt ? count : kMaxSwapVt;
    for (LONG i = 0; i < n; ++i) if (tbl[i].vt == vt) return tbl[i].orig;
    return n ? tbl[n - 1].orig : nullptr;       // vptr replaced behind our back: best effort, never null-call
}

volatile LONG g_seenPresent = 0, g_seenPresent1 = 0;
thread_local int t_presentDepth = 0;            // Present -> Present1 (or a foreign hook re-entering) must count once

HRESULT STDMETHODCALLTYPE H_Present(IDXGISwapChain* sc, UINT si, UINT fl) {
    if (InterlockedExchange(&g_seenPresent, 1) == 0) LogText("IDXGISwapChain::Present observed (frame hook is live)");
    PFN_Present orig = LookupOrig<PresentEntry, PFN_Present>(g_pr, g_prN, *reinterpret_cast<void***>(sc));
    if (!orig) return E_FAIL;
    const bool counted = !(fl & DXGI_PRESENT_TEST);
    const bool real = counted && t_presentDepth++ == 0;      // outermost real Present on this thread
    if (real) OnPresent();
    const HRESULT hr = orig(sc, si, fl);
    if (real) OnPostPresent();
    if (counted) --t_presentDepth;
    return hr;
}
HRESULT STDMETHODCALLTYPE H_Present1(IDXGISwapChain1* sc, UINT si, UINT fl, const DXGI_PRESENT_PARAMETERS* pp) {
    if (InterlockedExchange(&g_seenPresent1, 1) == 0) LogText("IDXGISwapChain1::Present1 observed (frame hook is live)");
    PFN_Present1 orig = LookupOrig<Present1Entry, PFN_Present1>(g_pr1, g_pr1N, *reinterpret_cast<void***>(sc));
    if (!orig) return E_FAIL;
    const bool counted = !(fl & DXGI_PRESENT_TEST);
    const bool real = counted && t_presentDepth++ == 0;      // outermost real Present on this thread
    if (real) OnPresent();
    const HRESULT hr = orig(sc, si, fl, pp);
    if (real) OnPostPresent();
    if (counted) --t_presentDepth;
    return hr;
}

bool PatchSlot(void** vt, size_t slot, void* hook) {
    DWORD old = 0;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    vt[slot] = hook;
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

void PatchSwapChain(IDXGISwapChain* sc) {
    void** vt = *reinterpret_cast<void***>(sc);
    if (vt[8] != reinterpret_cast<void*>(&H_Present)) {                       // IDXGISwapChain::Present
        const LONG i = InterlockedIncrement(&g_prN) - 1;
        if (i < kMaxSwapVt) {
            g_pr[i].orig = reinterpret_cast<PFN_Present>(vt[8]);             // record BEFORE the hook can be reached
            g_pr[i].vt = vt;
            MemoryBarrier();
            PatchSlot(vt, 8, reinterpret_cast<void*>(&H_Present));
        } else LogText("more distinct swap-chain vtables than expected - Present not hooked on this one");
    }
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) && sc1) {
        void** vt1 = *reinterpret_cast<void***>(sc1);
        if (vt1[22] != reinterpret_cast<void*>(&H_Present1)) {                // IDXGISwapChain1::Present1
            const LONG i = InterlockedIncrement(&g_pr1N) - 1;
            if (i < kMaxSwapVt) {
                g_pr1[i].orig = reinterpret_cast<PFN_Present1>(vt1[22]);
                g_pr1[i].vt = vt1;
                MemoryBarrier();
                PatchSlot(vt1, 22, reinterpret_cast<void*>(&H_Present1));
            }
        }
        sc1->Release();
    }
}

} // namespace

bool InstallDxgiPresentHook(IUnknown* deviceOrQueue, bool flipModel, void* existingSwapChain) {
    if (existingSwapChain) {           // game-created swap chain handed to us (D3D11CreateDeviceAndSwapChain)
        PatchSwapChain(static_cast<IDXGISwapChain*>(existingSwapChain));
        InterlockedExchange(&g_dxgiHooked, 1);
        return true;
    }
    if (!deviceOrQueue || InterlockedCompareExchange(&g_dxgiHooked, 1, 0) != 0) return true;

    // Standard trick: create a throw-away swap chain on a hidden window to reach the shared vtable.
    bool ok = false;
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    typedef HRESULT (WINAPI* PFN_CF)(REFIID, void**);
    PFN_CF cf = dxgi ? reinterpret_cast<PFN_CF>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory* factory = nullptr;
    if (cf && SUCCEEDED(cf(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))) && factory) {
        HWND hwnd = CreateWindowExW(0, L"STATIC", L"FBDummy", WS_OVERLAPPED, 0, 0, 8, 8, nullptr, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
        DXGI_SWAP_CHAIN_DESC d = {};
        d.BufferDesc.Width = 8; d.BufferDesc.Height = 8; d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = flipModel ? 2 : 1;
        d.OutputWindow = hwnd;
        d.Windowed = TRUE;
        d.SwapEffect = flipModel ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
        IDXGISwapChain* sc = nullptr;
        if (hwnd && SUCCEEDED(factory->CreateSwapChain(deviceOrQueue, &d, &sc)) && sc) {
            PatchSwapChain(sc);
            sc->Release();
            ok = true;
            LogText("DXGI Present/Present1 hook installed via dummy swap chain");
        }
        if (hwnd) DestroyWindow(hwnd);
        factory->Release();
    }
    if (!ok) {
        InterlockedExchange(&g_dxgiHooked, 0);
        LogText("DXGI Present hook unavailable - call FB_Flush(wrapper) before Present() yourself");
    }
    return ok;
}

void OnPresent() {
    static volatile LONG frames = 0;
    const LONG f = InterlockedIncrement(&frames);
    if (f == 1) LogOverlayScan("first Present");
    else if (f == 900) LogOverlayScan("~15 s in");       // overlays that load late
    D3D11_OnPresent(); D3D12_OnPresent();
}
void OnPostPresent() { D3D11_OnPostPresent(); }

} // namespace fb

// ---------------------------------------------------------------------------
// DLL entry
// ---------------------------------------------------------------------------
BOOL APIENTRY DllMain(HMODULE hMod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        fb::g_self = hMod; DisableThreadLibraryCalls(hMod); fb::LogInit(); fb::LoadConfig();
        HMODULE pin = nullptr;      // the timer thread must never outlive the DLL
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&DllMain), &pin);
        if (HANDLE h = CreateThread(nullptr, 0, fb::ModuleSnapshotThread, nullptr, 0, nullptr)) CloseHandle(h);
    }
    else if (reason == DLL_PROCESS_DETACH) { fb::LogShutdown(); }
    return TRUE;
}

// ---------------------------------------------------------------------------
// 1.3 Direct engine C-ABI
//   The returned "wrapper" is the SAME object, vtable-hooked in place; use it exactly like the
//   original interface pointer. On failure the input pointer is returned unchanged.
// ---------------------------------------------------------------------------
extern "C" {
    __declspec(dllexport) void* FB_API FB_WrapD3D9Device(void* p)  { return p ? fb::D3D9_Wrap(p)  : nullptr; }
    __declspec(dllexport) void* FB_API FB_WrapD3D11Context(void* p) { return p ? fb::D3D11_Wrap(p) : nullptr; }
    __declspec(dllexport) void* FB_API FB_WrapD3D12CmdList(void* pDevice, void* pCmdList) {
        return pCmdList ? fb::D3D12_Wrap(pDevice, pCmdList) : nullptr;
    }
    __declspec(dllexport) void  FB_API FB_Flush(void* p) {
        if (!p) return;
        if (fb::D3D9_Control(p, false)) return;
        if (fb::D3D11_Control(p, false)) return;
        fb::D3D12_Control(p, false);
    }
    __declspec(dllexport) void  FB_API FB_Destroy(void* p) {   // flush + unhook (restores the original vtable)
        if (!p) return;
        if (fb::D3D9_Control(p, true)) return;
        if (fb::D3D11_Control(p, true)) return;
        fb::D3D12_Control(p, true);
    }
    // Extra (not in the spec): the global Sig_Draw / Sig_DrawIndexed command signatures for a hooked device.
    __declspec(dllexport) void* FB_API FB_GetD3D12CommandSignature(void* pDevice, int indexed) {
        return fb::D3D12_GetSig(pDevice, indexed);
    }
}
