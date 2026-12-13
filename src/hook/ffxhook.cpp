// ffxhook: 32-bit proxy dinput8.dll for FINAL FANTASY X HD Remaster (FFX.exe, D3D11, PhyreEngine).
//
// Load path : FFX.exe imports DINPUT8.dll!DirectInput8Create -> this DLL (game dir) -> real SysWOW64\dinput8.dll.
// At attach  : patch FFX.exe's IAT entries d3d11!D3D11CreateDevice / D3D11CreateDeviceAndSwapChain.
// On device  : vtable hooks on ID3D11Device, the immediate ID3D11DeviceContext and IDXGISwapChain::Present.
//
// M1 (this file): observe only. Logs to <game>\ffx-rtx\runs\hook.log (+ per-frame dumps and a shader table).
// Config      : <game>\ffx-rtx\hook.ini  (key=value; see LoadConfig)

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <d3d11shader.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <map>
#include <algorithm>
#include <cmath>

#pragma comment(lib, "dxguid.lib")

// ------------------------------------------------------------------ util
static CRITICAL_SECTION g_lock;
struct Lock { Lock() { EnterCriticalSection(&g_lock); } ~Lock() { LeaveCriticalSection(&g_lock); } };

static std::string g_root;          // <game>\ffx-rtx\        (trailing slash)
static FILE* g_log = nullptr;
static LARGE_INTEGER g_qpf, g_t0;

static double Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return double(t.QuadPart - g_t0.QuadPart) / double(g_qpf.QuadPart); }

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    char buf[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    fprintf(g_log, "[%9.3f] %s\n", Now(), buf);
    fflush(g_log);
}

static uint64_t Fnv1a64(const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p; uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

// ------------------------------------------------------------------ config
struct Config {
    int summaryEvery = 30;              // frames between summary lines
    std::set<int> dumpFrames;           // frames with a full per-draw dump
    std::set<int> captureFrames;        // frames written to runs\\capture-NNNNN.ffxc
    bool logShaders = true;
    bool live = false;                  // stream to ffxhost.exe --live over the named pipe (live.inc)
    int liveDebugFrame = -1;            // log dynamic VB/IB Map/Unmap and the draws using them for this frame
    bool uiLayer = false;               // live: send the game's 2D layer (REC_UI) and leave its 3D draws out (ui.inc)
    bool uiKeep3D = false;              // ui layer diagnosis: keep the game's 3D draws
    bool fxMore = true;                 // fxMore=0: the effect shaders added on 12 Dec 2026 (UiFxBlendOk in ui.inc) stay in the 2D layer; use with the host's --no-fx-more
    bool uiDual = false;                // compare runs: the game keeps its own picture, the 2D layer is drawn a second time into a private target (ui.inc)
    int uiDumpEvery = 0;                // write runs\ui-NNNNN.rgba every N frames
    int captureKey = 0x78;              // captureKey=F9 (a key name F1..F12, or a virtual key code; 0 or off: none): captures the scene as
                                        // runs\dump.req does, while the game's or the host's window is in front (h_Present)
} g_cfg;
static int ParseKey(const std::string& v) {
    if ((v[0] == 'F' || v[0] == 'f') && v.size() >= 2 && isdigit((unsigned char)v[1])) { int n = atoi(v.c_str() + 1); return n >= 1 && n <= 24 ? 0x6F + n : 0; }
    if (v == "off" || v == "none") return 0;
    return (int)strtol(v.c_str(), nullptr, 0);
}

static void LoadConfig() {
    g_cfg.dumpFrames = {300, 900, 1200, 1800, 2700};
    std::string path = g_root + "hook.ini";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char* eq = strchr(line, '='); if (!eq || line[0] == '#' || line[0] == ';') continue;
        *eq = 0; std::string k = line, v = eq + 1;
        while (!k.empty() && (k.back() == ' ')) k.pop_back();
        while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) v.pop_back();
        while (!v.empty() && v[0] == ' ') v.erase(0, 1);
        if (k == "summaryEvery") g_cfg.summaryEvery = atoi(v.c_str());
        else if (k == "logShaders") g_cfg.logShaders = atoi(v.c_str()) != 0;
        else if (k == "live") g_cfg.live = atoi(v.c_str()) != 0;
        else if (k == "liveDebugFrame") g_cfg.liveDebugFrame = atoi(v.c_str());
        else if (k == "uiLayer") g_cfg.uiLayer = atoi(v.c_str()) != 0;
        else if (k == "uiKeep3D") g_cfg.uiKeep3D = atoi(v.c_str()) != 0;
        else if (k == "fxMore") g_cfg.fxMore = atoi(v.c_str()) != 0;
        else if (k == "uiDual") g_cfg.uiDual = atoi(v.c_str()) != 0;
        else if (k == "uiDumpEvery") g_cfg.uiDumpEvery = atoi(v.c_str());
        else if (k == "captureKey" && !v.empty()) g_cfg.captureKey = ParseKey(v);
        else if (k == "captureFrames") {
            g_cfg.captureFrames.clear();
            for (char* t = strtok(&v[0], ","); t; t = strtok(nullptr, ",")) g_cfg.captureFrames.insert(atoi(t));
        }
        else if (k == "dumpFrames") {
            g_cfg.dumpFrames.clear();
            for (char* t = strtok(&v[0], ","); t; t = strtok(nullptr, ",")) g_cfg.dumpFrames.insert(atoi(t));
        }
    }
    fclose(f);
}

// ------------------------------------------------------------------ vtable patching
static void* PatchVtbl(void* obj, int idx, void* fn) {
    void** vt = *(void***)obj;
    if (vt[idx] == fn) return nullptr;
    DWORD old; VirtualProtect(&vt[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    void* orig = vt[idx]; vt[idx] = fn;
    VirtualProtect(&vt[idx], sizeof(void*), old, &old);
    return orig;
}

// ------------------------------------------------------------------ tracked objects
struct ShaderInfo {
    uint64_t hash = 0; uint32_t size = 0; int id = 0;
    // $Globals offsets (-1 = absent)
    int cbSize = -1, offScene = -1, offWorld = -1, offWorldView = -1, offWVP = -1, offViewProj = -1, offBones = -1, bonesSize = 0;
    int offCloth = -1, offLgtVec = -1, offLgtClr = -1, offAlphaThr = -1;
    std::string inputs;  // VS input signature
    std::string binds;   // bound resources "name:t0 name:s0 name:cb0"
};
struct BufInfo { D3D11_BUFFER_DESC desc{}; int id = 0; std::vector<uint8_t> shadow; void* mapped = nullptr; int version = 0; void* capMap = nullptr;
                 uint8_t* ww = nullptr; int mapType = 0; };   // ww: write-watched CPU shadow of a dynamic VB/IB (live mode)
struct TexInfo { D3D11_TEXTURE2D_DESC desc{}; int id = 0; };
struct ViewInfo { ID3D11Resource* res = nullptr; };
#include "../common/ffxc.h"
struct LayoutInfo { std::string desc; int id = 0; std::vector<LayoutElem> elems; };
// live stream (live.inc), declared here for the device hooks
static bool g_live = false;
static bool g_uiOn = false;            // live + uiLayer (ui.inc)
static float g_fadeK = 1, g_fadeC[3] = {};   // this frame's screen fade (TrackFade)
static uint32_t g_bbW = 0, g_bbH = 0;
static void LiveConnect();
static void LiveHello();
static void LiveShader(const ShaderInfo& si, uint32_t isPS);
static void LiveLayout(const LayoutInfo& li);
static void LiveBuffer(const BufInfo& b, const void* init);
static void LiveBufferPatch(const BufInfo& b, UINT off, UINT size, const void* data, uint32_t version, uint32_t flags);
static void LiveTexture(const TexInfo& ti, const D3D11_SUBRESOURCE_DATA* init);

static std::unordered_map<void*, ShaderInfo> g_vs, g_ps;
static std::unordered_map<void*, BufInfo> g_bufs;
static std::unordered_map<void*, TexInfo> g_texs;
static std::unordered_map<void*, ViewInfo> g_views;   // SRV/RTV/DSV -> resource
static std::unordered_map<void*, LayoutInfo> g_layouts;
static int g_nextId = 1;
static bool g_internal = false;   // our own capture calls: not tracked
static int g_staleBufs = 0, g_notBufMaps = 0;   // stale buffer entries dropped at texture creation / Map calls they would have caught
// g_bufs is keyed by address and entries outlive the buffer: only a resource that IS a buffer may use its entry. (11 Dec 2026:
// a movie's plane texture got a released constant buffer's shadow from Map and the game's copy ran off the heap, CoreDump.dmp.)
static bool IsBufferRes(ID3D11Resource* r) {
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN; if (r) r->GetType(&dim);
    return dim == D3D11_RESOURCE_DIMENSION_BUFFER;
}
// creation statistics [usage 0..3][has initial data]: count, bytes
static uint64_t g_bufStat[4][2][2], g_texStat[4][2][2];

// current pipeline state (immediate context)
struct State {
    void* vs = nullptr; void* ps = nullptr; void* il = nullptr;
    void* vb[8] = {}; UINT stride[8] = {}, vbOff[8] = {};
    void* ib = nullptr; DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN; UINT ibOff = 0;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    void* vsCB[4] = {}; void* psCB[2] = {};
    void* psSRV[8] = {};
    void* rtv0 = nullptr; void* dsv = nullptr;
    void* blend = nullptr; void* depth = nullptr; void* rs = nullptr;
    D3D11_VIEWPORT vp{};
} g_st;

static const uint64_t kPrerenderedVs = 0x09d9c35315771609ULL;   // phyreprerenderedshader: painted backgrounds, boot logo, title screen
// per-frame stats
struct FrameStats {
    int draws = 0, drawIdx = 0, drawInst = 0, other = 0, rtSwitches = 0, sceneDraws = 0, skinnedDraws = 0;
    int worldDraws = 0;       // scene-struct draws of other shaders than the prerendered one, in any target (the shadow pass counts)
    bool paintedBg = false;   // a prerendered quad of this frame is a painted background (ui.inc): told to the host at frame end
    uint64_t prims = 0;
    std::unordered_set<void*> vsSet, rtSet;
    bool haveCam = false; float view[16], proj[16], eye[3];
} g_fs;
static int g_frame = 0;
static FILE* g_dump = nullptr;
static FILE* g_shaderLog = nullptr;

// ------------------------------------------------------------------ reflection (d3dcompiler_47)
typedef HRESULT(WINAPI* PFN_D3DReflect)(LPCVOID, SIZE_T, REFIID, void**);
static PFN_D3DReflect g_D3DReflect = nullptr;

static void Reflect(const void* bc, SIZE_T n, ShaderInfo& si, bool isVS) {
    if (!g_D3DReflect) {
        HMODULE h = LoadLibraryA("d3dcompiler_47.dll");
        if (h) g_D3DReflect = (PFN_D3DReflect)GetProcAddress(h, "D3DReflect");
        if (!g_D3DReflect) return;
    }
    ID3D11ShaderReflection* r = nullptr;
    if (FAILED(g_D3DReflect(bc, n, IID_ID3D11ShaderReflection, (void**)&r)) || !r) return;
    ID3D11ShaderReflectionConstantBuffer* cb = r->GetConstantBufferByName("$Globals");
    D3D11_SHADER_BUFFER_DESC bd{};
    if (cb && SUCCEEDED(cb->GetDesc(&bd))) {
        si.cbSize = (int)bd.Size;
        auto off = [&](const char* nm, int* sz = nullptr) -> int {
            ID3D11ShaderReflectionVariable* v = cb->GetVariableByName(nm);
            D3D11_SHADER_VARIABLE_DESC vd{};
            if (v && SUCCEEDED(v->GetDesc(&vd))) { if (sz) *sz = (int)vd.Size; return (int)vd.StartOffset; }
            return -1;
        };
        si.offScene = off("scene"); si.offWorld = off("World"); si.offWorldView = off("WorldView");
        si.offWVP = off("WorldViewProjection"); si.offViewProj = off("ViewProjection"); si.offBones = off("BoneTransforms", &si.bonesSize);
        si.offCloth = off("ClothWorld"); si.offLgtVec = off("LgtMatVec"); si.offLgtClr = off("LgtMatClr"); si.offAlphaThr = off("AlphaThreshold");
    }
    {
        D3D11_SHADER_DESC sd{}; r->GetDesc(&sd);
        for (UINT i = 0; i < sd.BoundResources; i++) {
            D3D11_SHADER_INPUT_BIND_DESC bd2{}; r->GetResourceBindingDesc(i, &bd2);
            const char* k = bd2.Type == D3D_SIT_TEXTURE ? "t" : bd2.Type == D3D_SIT_SAMPLER ? "s" : bd2.Type == D3D_SIT_CBUFFER ? "cb" : "?";
            char t[160]; snprintf(t, sizeof(t), "%s:%s%u ", bd2.Name, k, bd2.BindPoint); si.binds += t;
        }
    }
    if (isVS) {
        D3D11_SHADER_DESC sd{}; r->GetDesc(&sd);
        for (UINT i = 0; i < sd.InputParameters; i++) {
            D3D11_SIGNATURE_PARAMETER_DESC pd{}; r->GetInputParameterDesc(i, &pd);
            char t[64]; snprintf(t, sizeof(t), "%s%u ", pd.SemanticName, pd.SemanticIndex); si.inputs += t;
        }
    }
    r->Release();
}

// ------------------------------------------------------------------ device hooks
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateBuffer)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateTexture2D)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateSRV)(ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateRTV)(ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDSV)(ID3D11Device*, ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateInputLayout)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateVS)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreatePS)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDeferredContext)(ID3D11Device*, UINT, ID3D11DeviceContext**);

static PFN_CreateBuffer o_CreateBuffer; static PFN_CreateTexture2D o_CreateTexture2D; static PFN_CreateSRV o_CreateSRV;
static PFN_CreateRTV o_CreateRTV; static PFN_CreateDSV o_CreateDSV; static PFN_CreateInputLayout o_CreateInputLayout;
static PFN_CreateVS o_CreateVS; static PFN_CreatePS o_CreatePS; static PFN_CreateDeferredContext o_CreateDeferredContext;

static HRESULT STDMETHODCALLTYPE h_CreateBuffer(ID3D11Device* d, const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) {
    HRESULT hr = o_CreateBuffer(d, desc, init, out);
    if (g_internal) return hr;
    if (SUCCEEDED(hr) && out && *out && desc && (desc->BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)) && desc->Usage < 4) {
        g_bufStat[desc->Usage][init && init->pSysMem ? 1 : 0][0]++; g_bufStat[desc->Usage][init && init->pSysMem ? 1 : 0][1] += desc->ByteWidth;
    }
    if (SUCCEEDED(hr) && out && *out && desc) {
        Lock l; BufInfo& b = g_bufs[*out];
        if (b.ww) VirtualFree(b.ww, 0, MEM_RELEASE);   // entries are never removed at Release: this address belonged to a released buffer
        b = BufInfo(); b.desc = *desc; b.id = g_nextId++; g_texs.erase(*out);
        if (desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER) {
            b.shadow.assign(desc->ByteWidth, 0);
            if (init && init->pSysMem) memcpy(b.shadow.data(), init->pSysMem, desc->ByteWidth);
        }
        LiveBuffer(b, init ? init->pSysMem : nullptr);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateTexture2D(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    HRESULT hr = o_CreateTexture2D(d, desc, init, out);
    if (g_internal) return hr;
    if (SUCCEEDED(hr) && out && *out && desc && desc->Usage < 4 && !(desc->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL))) {
        g_texStat[desc->Usage][init && init->pSysMem ? 1 : 0][0]++; g_texStat[desc->Usage][init && init->pSysMem ? 1 : 0][1] += (uint64_t)desc->Width * desc->Height;
    }
    if (SUCCEEDED(hr) && out && *out && desc) {
        Lock l;
        auto old = g_bufs.find(*out);   // a released buffer lived at this address: its entry must not catch this texture's Map
        if (old != g_bufs.end()) { if (old->second.ww) VirtualFree(old->second.ww, 0, MEM_RELEASE); g_bufs.erase(old); g_staleBufs++; }
        TexInfo& t = g_texs[*out]; t.desc = *desc; t.id = g_nextId++; LiveTexture(t, init && init->pSysMem ? init : nullptr);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateSRV(ID3D11Device* d, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ID3D11ShaderResourceView** out) {
    HRESULT hr = o_CreateSRV(d, r, desc, out);
    if (SUCCEEDED(hr) && out && *out) { Lock l; g_views[*out].res = r; }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateRTV(ID3D11Device* d, ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* desc, ID3D11RenderTargetView** out) {
    HRESULT hr = o_CreateRTV(d, r, desc, out);
    if (SUCCEEDED(hr) && out && *out) { Lock l; g_views[*out].res = r; }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateDSV(ID3D11Device* d, ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView** out) {
    HRESULT hr = o_CreateDSV(d, r, desc, out);
    if (SUCCEEDED(hr) && out && *out) { Lock l; g_views[*out].res = r; }
    return hr;
}
static const char* FmtName(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return "RGBA32F"; case DXGI_FORMAT_R32G32B32_FLOAT: return "RGB32F";
    case DXGI_FORMAT_R32G32_FLOAT: return "RG32F"; case DXGI_FORMAT_R32_FLOAT: return "R32F";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "RGBA8"; case DXGI_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
    case DXGI_FORMAT_R8G8B8A8_UINT: return "RGBA8UI"; case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
    case DXGI_FORMAT_R16G16_FLOAT: return "RG16F"; case DXGI_FORMAT_R16G16B16A16_SNORM: return "RGBA16SN";
    case DXGI_FORMAT_R8G8B8A8_SNORM: return "RGBA8SN"; case DXGI_FORMAT_R16G16_SNORM: return "RG16SN";
    case DXGI_FORMAT_R16_UINT: return "R16UI"; case DXGI_FORMAT_R32_UINT: return "R32UI";
    case DXGI_FORMAT_BC1_UNORM: return "BC1"; case DXGI_FORMAT_BC2_UNORM: return "BC2"; case DXGI_FORMAT_BC3_UNORM: return "BC3";
    case DXGI_FORMAT_BC1_UNORM_SRGB: return "BC1s"; case DXGI_FORMAT_BC3_UNORM_SRGB: return "BC3s";
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24S8"; case DXGI_FORMAT_R24G8_TYPELESS: return "R24G8T";
    case DXGI_FORMAT_D32_FLOAT: return "D32F"; case DXGI_FORMAT_R32_TYPELESS: return "R32T";
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "RGBA8T"; case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "RGBA8s";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "RGB10A2"; case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10F";
    case DXGI_FORMAT_A8_UNORM: return "A8"; case DXGI_FORMAT_R8_UNORM: return "R8";
    default: { static char b[16]; snprintf(b, sizeof(b), "fmt%d", (int)f); return b; }
    }
}
static HRESULT STDMETHODCALLTYPE h_CreateInputLayout(ID3D11Device* d, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* bc, SIZE_T bcn, ID3D11InputLayout** out) {
    HRESULT hr = o_CreateInputLayout(d, e, n, bc, bcn, out);
    if (SUCCEEDED(hr) && out && *out) {
        std::string s;
        for (UINT i = 0; i < n; i++) {
            char t[128]; snprintf(t, sizeof(t), "%s%u:%s@s%u+%u%s ", e[i].SemanticName, e[i].SemanticIndex, FmtName(e[i].Format), e[i].InputSlot,
                                  e[i].AlignedByteOffset, e[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA ? "(inst)" : "");
            s += t;
        }
        Lock l; LayoutInfo& li = g_layouts[*out]; li.desc = s; li.id = g_nextId++; li.elems.clear();
        for (UINT i = 0; i < n; i++) {
            LayoutElem le{}; strncpy(le.sem, e[i].SemanticName, sizeof(le.sem) - 1); le.semIdx = e[i].SemanticIndex; le.fmt = e[i].Format;
            le.slot = e[i].InputSlot; le.off = e[i].AlignedByteOffset; le.inst = e[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA; li.elems.push_back(le);
        }
        if (g_shaderLog) { fprintf(g_shaderLog, "IL id=%d %s\n", li.id, s.c_str()); fflush(g_shaderLog); }
        LiveLayout(li);
    }
    return hr;
}
static void LogShader(const char* kind, const ShaderInfo& si) {
    if (!g_shaderLog) return;
    fprintf(g_shaderLog, "%s id=%d hash=%016llx size=%u cb=%d scene=%d World=%d WorldView=%d WVP=%d ViewProj=%d Bones=%d(%d) in=[%s] binds=[%s]\n", kind, si.id,
            (unsigned long long)si.hash, si.size, si.cbSize, si.offScene, si.offWorld, si.offWorldView, si.offWVP, si.offViewProj, si.offBones, si.bonesSize, si.inputs.c_str(), si.binds.c_str());
    fflush(g_shaderLog);
}
static HRESULT STDMETHODCALLTYPE h_CreateVS(ID3D11Device* d, const void* bc, SIZE_T n, ID3D11ClassLinkage* cl, ID3D11VertexShader** out) {
    HRESULT hr = o_CreateVS(d, bc, n, cl, out);
    if (SUCCEEDED(hr) && out && *out) {
        ShaderInfo si; si.hash = Fnv1a64(bc, n); si.size = (uint32_t)n; Reflect(bc, n, si, true);
        Lock l; si.id = g_nextId++; g_vs[*out] = si; LogShader("VS", si); LiveShader(si, 0);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreatePS(ID3D11Device* d, const void* bc, SIZE_T n, ID3D11ClassLinkage* cl, ID3D11PixelShader** out) {
    HRESULT hr = o_CreatePS(d, bc, n, cl, out);
    if (SUCCEEDED(hr) && out && *out) {
        ShaderInfo si; si.hash = Fnv1a64(bc, n); si.size = (uint32_t)n; Reflect(bc, n, si, false);
        Lock l; si.id = g_nextId++; g_ps[*out] = si; LogShader("PS", si); LiveShader(si, 1);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE h_CreateDeferredContext(ID3D11Device* d, UINT f, ID3D11DeviceContext** out) {
    HRESULT hr = o_CreateDeferredContext(d, f, out);
    Log("CreateDeferredContext -> hr=%08lx (deferred contexts are NOT hooked)", hr);
    return hr;
}

// ------------------------------------------------------------------ context hooks
typedef void(STDMETHODCALLTYPE* PFN_SetCB)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
typedef void(STDMETHODCALLTYPE* PFN_SetSRV)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
typedef void(STDMETHODCALLTYPE* PFN_SetPS)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_SetVS)(ID3D11DeviceContext*, ID3D11VertexShader*, ID3D11ClassInstance* const*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexed)(ID3D11DeviceContext*, UINT, UINT, INT);
typedef void(STDMETHODCALLTYPE* PFN_Draw)(ID3D11DeviceContext*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Map)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
typedef void(STDMETHODCALLTYPE* PFN_Unmap)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_SetIL)(ID3D11DeviceContext*, ID3D11InputLayout*);
typedef void(STDMETHODCALLTYPE* PFN_SetVB)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
typedef void(STDMETHODCALLTYPE* PFN_SetIB)(ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexedInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_SetTopo)(ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY);
typedef void(STDMETHODCALLTYPE* PFN_SetRT)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
typedef void(STDMETHODCALLTYPE* PFN_SetBlend)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT[4], UINT);
typedef void(STDMETHODCALLTYPE* PFN_SetDepth)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT);
typedef void(STDMETHODCALLTYPE* PFN_SetRS)(ID3D11DeviceContext*, ID3D11RasterizerState*);
typedef void(STDMETHODCALLTYPE* PFN_SetVP)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
typedef void(STDMETHODCALLTYPE* PFN_UpdateSub)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_ClearRTV)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
typedef void(STDMETHODCALLTYPE* PFN_ClearDSV)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
static PFN_ClearDSV o_ClearDSV;

static PFN_SetCB o_VSSetCB, o_PSSetCB; static PFN_SetSRV o_PSSetSRV; static PFN_SetPS o_PSSetShader; static PFN_SetVS o_VSSetShader;
static PFN_DrawIndexed o_DrawIndexed; static PFN_Draw o_Draw; static PFN_Map o_Map; static PFN_Unmap o_Unmap;
static PFN_SetIL o_SetIL; static PFN_SetVB o_SetVB; static PFN_SetIB o_SetIB; static PFN_DrawIndexedInstanced o_DrawIndexedInstanced;
static PFN_DrawInstanced o_DrawInstanced; static PFN_SetTopo o_SetTopo; static PFN_SetRT o_SetRT; static PFN_SetBlend o_SetBlend;
static PFN_SetDepth o_SetDepth; static PFN_SetRS o_SetRS; static PFN_SetVP o_SetVP; static PFN_UpdateSub o_UpdateSub; static PFN_ClearRTV o_ClearRTV;

static ID3D11DeviceContext* g_imm = nullptr;
static bool IsImm(ID3D11DeviceContext* c) { return c == g_imm; }
// The D3D11 runtime keeps a per-object copy of the immediate context's vtable (vtbl == ctx+4) and rewrites
// entries (notably the Draw* slots) as state changes. So hooks are re-asserted after every hooked call.
static void Reassert(ID3D11DeviceContext* c);
static void* g_ctxOrig[128];          // originals for generically thunked slots
#include "ctx_thunks.inc"

static void STDMETHODCALLTYPE h_VSSetCB(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) {
    if (IsImm(c)) for (UINT i = 0; i < n; i++) if (s + i < 4) g_st.vsCB[s + i] = b ? b[i] : nullptr;
    o_VSSetCB(c, s, n, b); Reassert(c);
}
static void STDMETHODCALLTYPE h_PSSetCB(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b) {
    if (IsImm(c)) for (UINT i = 0; i < n; i++) if (s + i < 2) g_st.psCB[s + i] = b ? b[i] : nullptr;
    o_PSSetCB(c, s, n, b); Reassert(c);
}
static void STDMETHODCALLTYPE h_PSSetSRV(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11ShaderResourceView* const* v) {
    if (IsImm(c)) for (UINT i = 0; i < n; i++) if (s + i < 8) g_st.psSRV[s + i] = v ? v[i] : nullptr;
    o_PSSetSRV(c, s, n, v); Reassert(c);
}
static void STDMETHODCALLTYPE h_PSSetShader(ID3D11DeviceContext* c, ID3D11PixelShader* p, ID3D11ClassInstance* const* ci, UINT n) {
    if (IsImm(c)) g_st.ps = p; o_PSSetShader(c, p, ci, n); Reassert(c);
}
static void STDMETHODCALLTYPE h_VSSetShader(ID3D11DeviceContext* c, ID3D11VertexShader* v, ID3D11ClassInstance* const* ci, UINT n) {
    if (IsImm(c)) g_st.vs = v; o_VSSetShader(c, v, ci, n); Reassert(c);
}
static void STDMETHODCALLTYPE h_SetIL(ID3D11DeviceContext* c, ID3D11InputLayout* il) { if (IsImm(c)) g_st.il = il; o_SetIL(c, il); Reassert(c); }
static void STDMETHODCALLTYPE h_SetVB(ID3D11DeviceContext* c, UINT s, UINT n, ID3D11Buffer* const* b, const UINT* st, const UINT* off) {
    if (IsImm(c)) for (UINT i = 0; i < n; i++) if (s + i < 8) { g_st.vb[s + i] = b ? b[i] : nullptr; g_st.stride[s + i] = st ? st[i] : 0; g_st.vbOff[s + i] = off ? off[i] : 0; }
    o_SetVB(c, s, n, b, st, off); Reassert(c);
}
static void STDMETHODCALLTYPE h_SetIB(ID3D11DeviceContext* c, ID3D11Buffer* b, DXGI_FORMAT f, UINT o) {
    if (IsImm(c)) { g_st.ib = b; g_st.ibFmt = f; g_st.ibOff = o; } o_SetIB(c, b, f, o); Reassert(c);
}
static void STDMETHODCALLTYPE h_SetTopo(ID3D11DeviceContext* c, D3D11_PRIMITIVE_TOPOLOGY t) { if (IsImm(c)) g_st.topo = t; o_SetTopo(c, t); Reassert(c); }
static void STDMETHODCALLTYPE h_SetRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d) {
    if (IsImm(c)) {
        void* nr = (n && r) ? r[0] : nullptr;
        if (nr != g_st.rtv0) g_fs.rtSwitches++;
        g_st.rtv0 = nr; g_st.dsv = d; if (nr) g_fs.rtSet.insert(nr);
        if (g_dump) {
            Lock l; auto it = g_views.find(nr); ID3D11Resource* res = it != g_views.end() ? it->second.res : nullptr;
            auto t = g_texs.find(res);
            fprintf(g_dump, "  -- OMSetRenderTargets n=%u rtv0=%p tex=%d %ux%u %s dsv=%p\n", n, nr, t != g_texs.end() ? t->second.id : -1,
                    t != g_texs.end() ? t->second.desc.Width : 0, t != g_texs.end() ? t->second.desc.Height : 0,
                    t != g_texs.end() ? FmtName(t->second.desc.Format) : "?", d);
        }
    }
    o_SetRT(c, n, r, d); Reassert(c);
}
static void STDMETHODCALLTYPE h_SetBlend(ID3D11DeviceContext* c, ID3D11BlendState* b, const FLOAT f[4], UINT m) { if (IsImm(c)) g_st.blend = b; o_SetBlend(c, b, f, m); Reassert(c); }
static void STDMETHODCALLTYPE h_SetDepth(ID3D11DeviceContext* c, ID3D11DepthStencilState* d, UINT r) { if (IsImm(c)) g_st.depth = d; o_SetDepth(c, d, r); Reassert(c); }
static void STDMETHODCALLTYPE h_SetRS(ID3D11DeviceContext* c, ID3D11RasterizerState* r) { if (IsImm(c)) g_st.rs = r; o_SetRS(c, r); Reassert(c); }
static void STDMETHODCALLTYPE h_SetVP(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* v) { if (IsImm(c) && n && v) g_st.vp = v[0]; o_SetVP(c, n, v); Reassert(c); }
static bool UiClearOverride(void* rtv);
static void STDMETHODCALLTYPE h_ClearRTV(ID3D11DeviceContext* c, ID3D11RenderTargetView* r, const FLOAT col[4]) {
    if (IsImm(c) && g_dump) fprintf(g_dump, "  -- ClearRTV %p (%.2f %.2f %.2f %.2f)\n", r, col[0], col[1], col[2], col[3]);
    static const FLOAT zero[4] = {0, 0, 0, 0};
    o_ClearRTV(c, r, IsImm(c) && UiClearOverride(r) ? zero : col); Reassert(c);
}

#include "capture.inc"
#include "live.inc"

// Map redirect for constant buffers: the game writes into our shadow, we copy to the driver at Unmap.
static HRESULT STDMETHODCALLTYPE h_Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP t, UINT f, D3D11_MAPPED_SUBRESOURCE* m) {
    HRESULT hr = o_Map(c, r, sub, t, f, m); Reassert(c);
    if (SUCCEEDED(hr) && m && (t == D3D11_MAP_WRITE_DISCARD || t == D3D11_MAP_WRITE_NO_OVERWRITE || t == D3D11_MAP_WRITE)) {
        Lock l; auto it = g_bufs.find(r);
        if (it != g_bufs.end() && !IsBufferRes(r)) { g_notBufMaps++; it = g_bufs.end(); }
        if (it != g_bufs.end() && !it->second.shadow.empty()) { it->second.mapped = m->pData; m->pData = it->second.shadow.data(); }
        else {
            void* drv = m->pData;
            if (g_live && !g_internal && it != g_bufs.end() && LiveWatchMap(it->second, m->pData)) { m->pData = it->second.ww; it->second.mapType = (int)t; }   // live: game writes into a watched shadow
            if (g_frame == g_cfg.liveDebugFrame && it != g_bufs.end() && it->second.desc.Usage == D3D11_USAGE_DYNAMIC)
                Log("dbg Map buf %d (%u B, bind %x) type %d flags %x drv %p -> %p", it->second.id, it->second.desc.ByteWidth, it->second.desc.BindFlags, (int)t, f, drv, m->pData);
            CapOnMap(r, t, m->pData);
        }
    }
    return hr;
}
static void STDMETHODCALLTYPE h_Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    {
        Lock l; auto it = g_bufs.find(r);
        if (it != g_bufs.end() && !IsBufferRes(r)) it = g_bufs.end();
        if (it != g_bufs.end() && it->second.mapped && it->second.ww) LiveWatchUnmap(it->second);   // dirty pages -> driver memory + REC_BUFFER_PATCH
        else if (it != g_bufs.end() && it->second.mapped) { memcpy(it->second.mapped, it->second.shadow.data(), it->second.shadow.size()); it->second.mapped = nullptr; }
        CapOnUnmap(r);
    }
    o_Unmap(c, r, sub); Reassert(c);
}
static void STDMETHODCALLTYPE h_UpdateSub(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src, UINT rp, UINT dp) {
    {
        Lock l; auto it = g_bufs.find(r);
        if (it != g_bufs.end() && !IsBufferRes(r)) it = g_bufs.end();
        if (it != g_bufs.end() && !it->second.shadow.empty() && src) {
            UINT a = box ? box->left : 0, b = box ? box->right : (UINT)it->second.shadow.size();
            if (b > it->second.shadow.size()) b = (UINT)it->second.shadow.size();
            if (b > a) memcpy(it->second.shadow.data() + a, src, b - a);
        } else if (it != g_bufs.end() && src && g_live && !g_internal && (it->second.desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER))) {
            UINT a = box ? box->left : 0, b = box ? box->right : it->second.desc.ByteWidth;
            if (b > it->second.desc.ByteWidth) b = it->second.desc.ByteWidth;
            if (b > a) { it->second.version++; LiveBufferPatch(it->second, a, b - a, src, it->second.version, 0); }
        }
    }
    o_UpdateSub(c, r, sub, box, src, rp, dp); Reassert(c);
}

static const float* CBFloat(void* cb, int off) {
    if (!cb || off < 0) return nullptr;
    auto it = g_bufs.find(cb);
    if (it == g_bufs.end() || it->second.shadow.size() < (size_t)off + 64) return nullptr;
    return (const float*)(it->second.shadow.data() + off);
}

// screenfade.fx (PS hash 3f74d24417b0471c): fullscreen quad of $Globals.ScreenFadeColor (cb0 + 32), alpha blended over the
// frame. Composed per frame into shown = scene * g_fadeK + g_fadeC and sent with REC_FRAME_END (live.inc).
static void TrackFade() {
    auto pit = g_ps.find(g_st.ps);
    if (pit == g_ps.end() || pit->second.hash != 0x3f74d24417b0471cULL) return;
    auto it = g_bufs.find(g_st.psCB[0]);
    if (it == g_bufs.end() || it->second.shadow.size() < 48) return;
    const float* c = (const float*)(it->second.shadow.data() + 32);
    float a = c[3] < 0 ? 0.0f : c[3] > 1 ? 1.0f : c[3];
    g_fadeK *= 1 - a;
    for (int i = 0; i < 3; i++) g_fadeC[i] = g_fadeC[i] * (1 - a) + c[i] * a;
    static bool logged = false;
    if (!logged && g_st.blend) {   // check the blend mode once (expected SRC_ALPHA / INV_SRC_ALPHA)
        logged = true; D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd);
        Log("screenfade: blend %d src %d dst %d op %d (color %.2f %.2f %.2f %.2f)", bd.RenderTarget[0].BlendEnable, bd.RenderTarget[0].SrcBlend,
            bd.RenderTarget[0].DestBlend, bd.RenderTarget[0].BlendOp, c[0], c[1], c[2], c[3]);
    }
}

#include "ui.inc"

// uiDual: a clear of the depth/stencil buffer the game uses with the backbuffer is repeated on the private one (ui.inc).
static void STDMETHODCALLTYPE h_ClearDSV(ID3D11DeviceContext* c, ID3D11DepthStencilView* d, UINT flags, FLOAT depth, UINT8 stencil) {
    o_ClearDSV(c, d, flags, depth, stencil);
    if (IsImm(c) && g_cfg.uiDual && d && d == g_uiBBDsv && g_uiDualDSV) o_ClearDSV(c, g_uiDualDSV, flags, depth, stencil);
    Reassert(c);
}

// Returns bit 0 when the draw is not to be executed (ui layer: world geometry, see ui.inc), bit 1 when it is to be drawn
// a second time into the private layer target (uiDual).
static int OnDraw(const char* kind, UINT count, UINT start, INT base, UINT inst) {
    g_fs.draws++; g_fs.vsSet.insert(g_st.vs);
    TrackFade();
    UINT prims = count / 3; g_fs.prims += (uint64_t)prims * (inst ? inst : 1);
    Lock l;
    auto vit = g_vs.find(g_st.vs);
    const ShaderInfo* vs = vit != g_vs.end() ? &vit->second : nullptr;
    if (vs && vs->offScene >= 0) {
        g_fs.sceneDraws++;
        if (vs->hash != kPrerenderedVs) g_fs.worldDraws++;
        else if (g_fs.worldDraws && LiveIsMainDraw(kind[4] == 0 ? 1 : strcmp(kind, "DrawIndexed") == 0 ? 0 : strcmp(kind, "DrawIndexedInstanced") == 0 ? 2 : 3)) g_fs.paintedBg = true;
        if (!g_fs.haveCam) {
            const float* sc = CBFloat(g_st.vsCB[0], vs->offScene);
            if (sc) { memcpy(g_fs.eye, sc, 12); memcpy(g_fs.view, sc + 4, 64); memcpy(g_fs.proj, sc + 20, 64); g_fs.haveCam = true; }
        }
    }
    if (vs && vs->offBones >= 0) g_fs.skinnedDraws++;
    uint32_t kc = kind[4] == 0 ? 1 : strcmp(kind, "DrawIndexed") == 0 ? 0 : strcmp(kind, "DrawIndexedInstanced") == 0 ? 2 : 3;
    if (g_capRec) CaptureDraw(kc, count, start, base, inst);
    if (g_live) LiveDraw(kc, count, start, base, inst);
    bool skip = UiSkipDraw(kc);
    int ret = (skip ? 1 : 0) | (UiDualWants(kc) ? 2 : 0);
    if (!g_dump) return ret;
    auto pit = g_ps.find(g_st.ps);
    auto lit = g_layouts.find(g_st.il);
    auto sit = g_views.find(g_st.psSRV[0]);
    auto tit = g_texs.find(sit != g_views.end() ? (void*)sit->second.res : nullptr);
    fprintf(g_dump, "%s n=%u start=%u base=%d inst=%u topo=%d vs=%d(%016llx) ps=%d(%016llx) il=%d vb0=%p/%u ib=%p/%s tex0=%d(%ux%u %s) blend=%p depth=%p\n",
            kind, count, start, base, inst, (int)g_st.topo, vs ? vs->id : -1, vs ? (unsigned long long)vs->hash : 0ULL,
            pit != g_ps.end() ? pit->second.id : -1, pit != g_ps.end() ? (unsigned long long)pit->second.hash : 0ULL,
            lit != g_layouts.end() ? lit->second.id : -1, g_st.vb[0], g_st.stride[0], g_st.ib, FmtName(g_st.ibFmt),
            tit != g_texs.end() ? tit->second.id : -1, tit != g_texs.end() ? tit->second.desc.Width : 0, tit != g_texs.end() ? tit->second.desc.Height : 0,
            tit != g_texs.end() ? FmtName(tit->second.desc.Format) : "-", g_st.blend, g_st.depth);
    if (vs) {
        const float* w = CBFloat(g_st.vsCB[0], vs->offWorld);
        if (w) fprintf(g_dump, "     World t=(%.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f)\n",
                       w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
    }
    if (skip) fprintf(g_dump, "     (left out: ui layer)\n");
    if (ret & 2) fprintf(g_dump, "     (drawn again into the private 2D layer)\n");
    return ret;
}
static void STDMETHODCALLTYPE h_DrawIndexed(ID3D11DeviceContext* c, UINT n, UINT s, INT b) {
    int r = 0;
    if (IsImm(c)) { g_fs.drawIdx++; r = OnDraw("DrawIndexed", n, s, b, 0); if (r & 1) { Reassert(c); return; } }
    o_DrawIndexed(c, n, s, b); if (r & 2) UiDualDraw(c, 0, n, 0, s, b, 0); Reassert(c);
}
static void STDMETHODCALLTYPE h_Draw(ID3D11DeviceContext* c, UINT n, UINT s) {
    int r = IsImm(c) ? OnDraw("Draw", n, s, 0, 0) : 0;
    o_Draw(c, n, s); if (r & 2) UiDualDraw(c, 1, n, 0, s, 0, 0); Reassert(c);
}
static void STDMETHODCALLTYPE h_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT n, UINT inst, UINT s, INT b, UINT si) {
    int r = 0;
    if (IsImm(c)) { g_fs.drawInst++; r = OnDraw("DrawIndexedInstanced", n, s, b, inst); if (r & 1) { Reassert(c); return; } }
    o_DrawIndexedInstanced(c, n, inst, s, b, si); if (r & 2) UiDualDraw(c, 2, n, inst, s, b, si); Reassert(c);
}
static void STDMETHODCALLTYPE h_DrawInstanced(ID3D11DeviceContext* c, UINT n, UINT inst, UINT s, UINT si) {
    int r = 0;
    if (IsImm(c)) { g_fs.drawInst++; r = OnDraw("DrawInstanced", n, s, 0, inst); }
    o_DrawInstanced(c, n, inst, s, si); if (r & 2) UiDualDraw(c, 3, n, inst, s, 0, si); Reassert(c);
}

struct CtxSlot { int idx; void* hook; void** orig; const char* name; int reverts; };
static CtxSlot g_ctxCustom[] = {
    {7, (void*)h_VSSetCB, (void**)&o_VSSetCB, "VSSetConstantBuffers", 0}, {8, (void*)h_PSSetSRV, (void**)&o_PSSetSRV, "PSSetShaderResources", 0},
    {9, (void*)h_PSSetShader, (void**)&o_PSSetShader, "PSSetShader", 0}, {11, (void*)h_VSSetShader, (void**)&o_VSSetShader, "VSSetShader", 0},
    {12, (void*)h_DrawIndexed, (void**)&o_DrawIndexed, "DrawIndexed", 0}, {13, (void*)h_Draw, (void**)&o_Draw, "Draw", 0},
    {14, (void*)h_Map, (void**)&o_Map, "Map", 0}, {15, (void*)h_Unmap, (void**)&o_Unmap, "Unmap", 0},
    {16, (void*)h_PSSetCB, (void**)&o_PSSetCB, "PSSetConstantBuffers", 0}, {17, (void*)h_SetIL, (void**)&o_SetIL, "IASetInputLayout", 0},
    {18, (void*)h_SetVB, (void**)&o_SetVB, "IASetVertexBuffers", 0}, {19, (void*)h_SetIB, (void**)&o_SetIB, "IASetIndexBuffer", 0},
    {20, (void*)h_DrawIndexedInstanced, (void**)&o_DrawIndexedInstanced, "DrawIndexedInstanced", 0},
    {21, (void*)h_DrawInstanced, (void**)&o_DrawInstanced, "DrawInstanced", 0}, {24, (void*)h_SetTopo, (void**)&o_SetTopo, "IASetPrimitiveTopology", 0},
    {33, (void*)h_SetRT, (void**)&o_SetRT, "OMSetRenderTargets", 0}, {35, (void*)h_SetBlend, (void**)&o_SetBlend, "OMSetBlendState", 0},
    {36, (void*)h_SetDepth, (void**)&o_SetDepth, "OMSetDepthStencilState", 0}, {43, (void*)h_SetRS, (void**)&o_SetRS, "RSSetState", 0},
    {44, (void*)h_SetVP, (void**)&o_SetVP, "RSSetViewports", 0}, {48, (void*)h_UpdateSub, (void**)&o_UpdateSub, "UpdateSubresource", 0},
    {50, (void*)h_ClearRTV, (void**)&o_ClearRTV, "ClearRenderTargetView", 0},
    {53, (void*)h_ClearDSV, (void**)&o_ClearDSV, "ClearDepthStencilView", 0},
};
static CtxSlot g_ctxSlots[128]; static int g_ctxSlotN = 0;   // every hooked slot: custom hook or generic thunk
static void BuildCtxSlots() {
    g_ctxSlotN = 0;
    for (const auto& g : g_ctxGen) {
        CtxSlot sl{g.idx, g.thunk, &g_ctxOrig[g.idx], g.name, 0};
        for (const auto& cu : g_ctxCustom) if (cu.idx == g.idx) { sl.hook = cu.hook; sl.orig = cu.orig; }
        g_ctxSlots[g_ctxSlotN++] = sl;
    }
}
static void** g_ctxVt = nullptr; static bool g_ctxVtWritable = false; static int g_ctxVtChanges = 0;

static void Reassert(ID3D11DeviceContext* c) {
    if (!c || c != g_imm) return;
    void** vt = *(void***)c;
    if (vt != g_ctxVt) {
        MEMORY_BASIC_INFORMATION mbi{}; VirtualQuery(vt, &mbi, sizeof(mbi));
        g_ctxVtWritable = (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0;
        if (g_ctxVt) { g_ctxVtChanges++; Log("immediate context vtable pointer changed %p -> %p (writable=%d)", g_ctxVt, vt, g_ctxVtWritable); }
        g_ctxVt = vt;
    }
    for (int k = 0; k < g_ctxSlotN; k++) {
        CtxSlot& s = g_ctxSlots[k];
        void* cur = vt[s.idx];
        if (cur == s.hook) continue;
        *s.orig = cur; s.reverts++;
        if (g_ctxVtWritable) vt[s.idx] = s.hook;
        else { DWORD old; VirtualProtect(&vt[s.idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old); vt[s.idx] = s.hook; VirtualProtect(&vt[s.idx], sizeof(void*), old, &old); }
    }
}

// ------------------------------------------------------------------ swapchain
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
static PFN_Present o_Present = nullptr;

static void PrintMat(const char* nm, const float* m) {
    Log("   %s = [%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]", nm,
        m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
}

// The window in front belongs to the game or to the host (the path-traced picture): a key pressed in another program is not ours.
static bool ForegroundIsGameOrHost() {
    HWND w = GetForegroundWindow(); DWORD pid = 0; if (!w || !GetWindowThreadProcessId(w, &pid)) return false;
    if (pid == GetCurrentProcessId()) return true;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid); if (!p) return false;
    char name[MAX_PATH] = {}; DWORD n = MAX_PATH; const bool ok = QueryFullProcessImageNameA(p, 0, name, &n) != 0; CloseHandle(p);
    const char* b = strrchr(name, '\\'); return ok && _stricmp(b ? b + 1 : name, "ffxhost.exe") == 0;
}
static HRESULT STDMETHODCALLTYPE h_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    static double lastT = 0; double t = Now();
    if (g_frame == 0) {
        DXGI_SWAP_CHAIN_DESC d{}; sc->GetDesc(&d);
        if (d.BufferDesc.Width && d.BufferDesc.Height) { g_bbW = d.BufferDesc.Width; g_bbH = d.BufferDesc.Height; }
        { Lock l; LiveHello(); }   // again, now with the picture's size: the first hello goes out at D3D11CreateDevice, before the swap chain exists
        Log("first Present: swapchain %ux%u %s buffers=%u windowed=%d swapEffect=%d hwnd=%p", d.BufferDesc.Width, d.BufferDesc.Height,
            FmtName(d.BufferDesc.Format), d.BufferCount, d.Windowed, (int)d.SwapEffect, d.OutputWindow);
    }
    if (g_cfg.summaryEvery > 0 && (g_frame % g_cfg.summaryEvery) == 0) {
        Log("frame %d: draws=%d (idx %d, inst %d) prims=%llu vs=%zu rts=%zu rtSwitch=%d sceneDraws=%d skinned=%d dt=%.1fms cam=%d eye=(%.2f %.2f %.2f)",
            g_frame, g_fs.draws, g_fs.drawIdx, g_fs.drawInst, (unsigned long long)g_fs.prims, g_fs.vsSet.size(), g_fs.rtSet.size(), g_fs.rtSwitches,
            g_fs.sceneDraws, g_fs.skinnedDraws, (t - lastT) * 1000.0, g_fs.haveCam, g_fs.eye[0], g_fs.eye[1], g_fs.eye[2]);
        if (g_fs.haveCam && (g_frame % (g_cfg.summaryEvery * 10)) == 0) { PrintMat("View", g_fs.view); PrintMat("Proj", g_fs.proj); }
        {   // 32-bit process: address space left, and what the hook holds
            MEMORYSTATUSEX ms{}; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
            Log("   memory: address space free %llu MB; tracked %zu bufs %zu texs %zu views; stale buffer entries dropped %d, non-buffer Maps kept off them %d",
                ms.ullAvailVirtual >> 20, g_bufs.size(), g_texs.size(), g_views.size(), g_staleBufs, g_notBufMaps);
            if (g_uiOn) Log("   ui layer: sent %llu same %llu empty %llu failed %llu; world draws left out %llu, other main-pass draws kept %llu; last: alpha 0 %u, 255 %u, between %u, coloured %u px; %.1f ms",
                            g_uiSent, g_uiSame, g_uiEmpty, g_uiFail, g_uiSkipped, g_uiKept, g_uiA0, g_uiA255, g_uiAmid, g_uiLit, g_uiMs);
            if (g_uiOn && g_cfg.uiDual) Log("   ui dual: %llu draws repeated into the private layer, %llu failed", g_uiDualDraws, g_uiDualFail);
        }
        if ((g_frame % (g_cfg.summaryEvery * 10)) == 0) {
            std::string r; for (int k = 0; k < g_ctxSlotN; k++) { auto& sl = g_ctxSlots[k]; if (sl.reverts) { char t[64]; snprintf(t, sizeof(t), "%s=%d ", sl.name, sl.reverts); r += t; } }
            Log("   ctx slot reverts so far: %s(vtbl changes %d)", r.empty() ? "none " : r.c_str(), g_ctxVtChanges);
            static const char* un[4] = {"default", "immutable", "dynamic", "staging"};
            std::string bs, ts;
            for (int u = 0; u < 4; u++) for (int i = 0; i < 2; i++) {
                char t[96];
                if (g_bufStat[u][i][0]) { snprintf(t, sizeof(t), "%s%s=%llu/%lluKB ", un[u], i ? "+init" : "", g_bufStat[u][i][0], g_bufStat[u][i][1] >> 10); bs += t; }
                if (g_texStat[u][i][0]) { snprintf(t, sizeof(t), "%s%s=%llu/%lluKpx ", un[u], i ? "+init" : "", g_texStat[u][i][0], g_texStat[u][i][1] >> 10); ts += t; }
            }
            Log("   created VB/IB: %s| textures: %s", bs.c_str(), ts.c_str());
        }
    }
    if (g_dump) {
        fprintf(g_dump, "== end of frame %d: draws=%d sceneDraws=%d\n", g_frame, g_fs.draws, g_fs.sceneDraws);
        if (g_fs.haveCam) {
            fprintf(g_dump, "View: "); for (int i = 0; i < 16; i++) fprintf(g_dump, "%.5f ", g_fs.view[i]);
            fprintf(g_dump, "\nProj: "); for (int i = 0; i < 16; i++) fprintf(g_dump, "%.5f ", g_fs.proj[i]);
            fprintf(g_dump, "\nEye: %.4f %.4f %.4f\n", g_fs.eye[0], g_fs.eye[1], g_fs.eye[2]);
        }
        fclose(g_dump); g_dump = nullptr;
        Log("frame %d dumped", g_frame);
    }
    lastT = t;
    if (g_capRec) { Lock l; WriteCapture(sc); g_capRec = false; g_capArm = false; }
    { Lock l; UiCaptureLayer(sc); }
    LiveEndFrame(g_frame);
    Reassert(g_imm);
    HRESULT hr = o_Present(sc, sync, flags);
    g_frame++;
    g_fs.draws = g_fs.drawIdx = g_fs.drawInst = g_fs.other = g_fs.rtSwitches = g_fs.sceneDraws = g_fs.skinnedDraws = g_fs.worldDraws = 0; g_fs.prims = 0; g_fs.paintedBg = false;
    g_fs.vsSet.clear(); g_fs.rtSet.clear(); g_fs.haveCam = false;
    if (g_cfg.captureFrames.count(g_frame + 1)) g_capArm = true;                  // snapshot dynamic buffers one frame early
    if (g_cfg.captureFrames.count(g_frame)) { g_capArm = true; g_capRec = true; Log("capturing frame %d", g_frame); }
    if (g_frame % 15 == 0) {   // runs\dump.req (any content): dump and capture the next frame; the file is renamed to dump.done
        std::string rq = g_root + "runs\\dump.req";
        if (GetFileAttributesA(rq.c_str()) != INVALID_FILE_ATTRIBUTES && MoveFileExA(rq.c_str(), (g_root + "runs\\dump.done").c_str(), MOVEFILE_REPLACE_EXISTING)) {
            g_cfg.dumpFrames.insert(g_frame); g_cfg.captureFrames.insert(g_frame + 2); Log("dump.req: dumping frame %d, capturing frame %d", g_frame, g_frame + 2);
        }
    }
    if (g_cfg.captureKey) {   // the scene capture key (hook.ini captureKey): as runs\dump.req, on the key going down
        static bool was = false; const bool down = (GetAsyncKeyState(g_cfg.captureKey) & 0x8000) != 0;
        if (down && !was && ForegroundIsGameOrHost()) {
            g_cfg.dumpFrames.insert(g_frame); g_cfg.captureFrames.insert(g_frame + 2); Log("capture key: dumping frame %d, capturing frame %d", g_frame, g_frame + 2);
        }
        was = down;
    }
    if (g_cfg.dumpFrames.count(g_frame)) {
        char p[MAX_PATH]; snprintf(p, sizeof(p), "%sruns\\hook-frame-%05d.txt", g_root.c_str(), g_frame);
        g_dump = fopen(p, "w");
        if (g_dump) fprintf(g_dump, "== frame %d (t=%.3fs)\n", g_frame, Now());
    }
    return hr;
}

// ------------------------------------------------------------------ install hooks
static bool g_devHooked = false, g_scHooked = false;

static void HookSwapChain(IDXGISwapChain* sc) {
    if (g_scHooked || !sc) return;
    void* o = PatchVtbl(sc, 8, (void*)h_Present);
    if (o) o_Present = (PFN_Present)o;
    g_scHooked = true;
    Log("hooked IDXGISwapChain::Present (vtbl %p)", *(void**)sc);
}

static void HookDevice(ID3D11Device* dev) {
    if (g_devHooked || !dev) return;
    g_devHooked = true; g_dev = dev;
    o_CreateBuffer = (PFN_CreateBuffer)PatchVtbl(dev, 3, (void*)h_CreateBuffer);
    o_CreateTexture2D = (PFN_CreateTexture2D)PatchVtbl(dev, 5, (void*)h_CreateTexture2D);
    o_CreateSRV = (PFN_CreateSRV)PatchVtbl(dev, 7, (void*)h_CreateSRV);
    o_CreateRTV = (PFN_CreateRTV)PatchVtbl(dev, 9, (void*)h_CreateRTV);
    o_CreateDSV = (PFN_CreateDSV)PatchVtbl(dev, 10, (void*)h_CreateDSV);
    o_CreateInputLayout = (PFN_CreateInputLayout)PatchVtbl(dev, 11, (void*)h_CreateInputLayout);
    o_CreateVS = (PFN_CreateVS)PatchVtbl(dev, 12, (void*)h_CreateVS);
    o_CreatePS = (PFN_CreatePS)PatchVtbl(dev, 15, (void*)h_CreatePS);
    o_CreateDeferredContext = (PFN_CreateDeferredContext)PatchVtbl(dev, 27, (void*)h_CreateDeferredContext);

    ID3D11DeviceContext* ctx = nullptr; dev->GetImmediateContext(&ctx);
    g_imm = ctx;
    BuildCtxSlots();
    Reassert(ctx);   // installs every slot (counts as one "revert" each; reset below)
    for (int k = 0; k < g_ctxSlotN; k++) g_ctxSlots[k].reverts = 0;
    Log("context: %d slots hooked (%zu custom)", g_ctxSlotN, sizeof(g_ctxCustom) / sizeof(g_ctxCustom[0]));
    ctx->Release();
    Log("hooked device %p (vtbl %p) and immediate context %p (vtbl %p); feature level %04x", dev, *(void**)dev, g_imm, *(void**)g_imm,
        (unsigned)dev->GetFeatureLevel());
}

typedef HRESULT(WINAPI* PFN_D3D11CreateDevice)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
typedef HRESULT(WINAPI* PFN_D3D11CreateDeviceAndSwapChain)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
static PFN_D3D11CreateDevice r_CreateDevice; static PFN_D3D11CreateDeviceAndSwapChain r_CreateDeviceAndSwapChain;

static void HookPresentViaDummy() {
    if (g_scHooked) return;
    WNDCLASSA wc{}; wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "ffxhook_dummy";
    RegisterClassA(&wc);
    HWND hw = CreateWindowA("ffxhook_dummy", "", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{}; sd.BufferCount = 1; sd.BufferDesc.Width = 64; sd.BufferDesc.Height = 64; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = hw; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* sc = nullptr; ID3D11Device* d = nullptr; ID3D11DeviceContext* c = nullptr;
    HRESULT hr = r_CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &d, nullptr, &c);
    Log("dummy swapchain for Present hook: hr=%08lx", hr);
    if (SUCCEEDED(hr)) { HookSwapChain(sc); sc->Release(); c->Release(); d->Release(); }
    DestroyWindow(hw);
}

static HRESULT WINAPI h_D3D11CreateDevice(IDXGIAdapter* a, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fl, UINT nfl, UINT sdk,
                                          ID3D11Device** dev, D3D_FEATURE_LEVEL* outFl, ID3D11DeviceContext** ctx) {
    std::string req; for (UINT i = 0; i < nfl && fl; i++) { char t[16]; snprintf(t, sizeof(t), "%04x ", (unsigned)fl[i]); req += t; }
    LiveConnect();
    HRESULT hr = r_CreateDevice(a, dt, sw, flags, fl, nfl, sdk, dev, outFl, ctx);
    Log("D3D11CreateDevice(adapter=%p, driverType=%d, flags=%08x, levels=[%s]) -> hr=%08lx fl=%04x", a, (int)dt, flags, req.c_str(), hr,
        outFl ? (unsigned)*outFl : 0);
    if (SUCCEEDED(hr) && dev && *dev) { HookDevice(*dev); HookPresentViaDummy(); }
    return hr;
}
static HRESULT WINAPI h_D3D11CreateDeviceAndSwapChain(IDXGIAdapter* a, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fl, UINT nfl, UINT sdk,
                                                      const DXGI_SWAP_CHAIN_DESC* sd, IDXGISwapChain** sc, ID3D11Device** dev, D3D_FEATURE_LEVEL* outFl, ID3D11DeviceContext** ctx) {
    std::string req; for (UINT i = 0; i < nfl && fl; i++) { char t[16]; snprintf(t, sizeof(t), "%04x ", (unsigned)fl[i]); req += t; }
    if (sd) { g_bbW = sd->BufferDesc.Width; g_bbH = sd->BufferDesc.Height; }
    LiveConnect();
    HRESULT hr = r_CreateDeviceAndSwapChain(a, dt, sw, flags, fl, nfl, sdk, sd, sc, dev, outFl, ctx);
    Log("D3D11CreateDeviceAndSwapChain(driverType=%d, flags=%08x, levels=[%s], %ux%u windowed=%d) -> hr=%08lx fl=%04x", (int)dt, flags, req.c_str(),
        sd ? sd->BufferDesc.Width : 0, sd ? sd->BufferDesc.Height : 0, sd ? sd->Windowed : -1, hr, outFl ? (unsigned)*outFl : 0);
    if (SUCCEEDED(hr)) {
        if (dev && *dev) HookDevice(*dev);
        if (sc && *sc) HookSwapChain(*sc); else HookPresentViaDummy();
    }
    return hr;
}

static int PatchIAT(HMODULE mod, const char* dll, const char* fn, void* hook, void** orig) {
    auto base = (uint8_t*)mod;
    auto dos = (IMAGE_DOS_HEADER*)base; auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    int n = 0;
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++) {
        if (_stricmp((const char*)(base + imp->Name), dll) != 0) continue;
        auto oft = (IMAGE_THUNK_DATA*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto ft = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData; oft++, ft++) {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, fn) != 0) continue;
            DWORD old; VirtualProtect(&ft->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
            if (orig && !*orig) *orig = (void*)ft->u1.Function;
            ft->u1.Function = (ULONG_PTR)hook;
            VirtualProtect(&ft->u1.Function, sizeof(void*), old, &old);
            n++;
        }
    }
    return n;
}

// ------------------------------------------------------------------ dinput8 proxy
static HMODULE g_realDinput = nullptr;
static FARPROC RealDI(const char* name) {
    if (!g_realDinput) {
        char p[MAX_PATH]; GetSystemDirectoryA(p, MAX_PATH); strcat_s(p, "\\dinput8.dll");
        g_realDinput = LoadLibraryA(p);
    }
    return g_realDinput ? GetProcAddress(g_realDinput, name) : nullptr;
}
extern "C" HRESULT WINAPI Proxy_DirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID* o, LPUNKNOWN u) {
    typedef HRESULT(WINAPI* F)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    F f = (F)RealDI("DirectInput8Create"); return f ? f(h, v, r, o, u) : E_FAIL;
}
extern "C" HRESULT WINAPI Proxy_DllCanUnloadNow() { typedef HRESULT(WINAPI* F)(); F f = (F)RealDI("DllCanUnloadNow"); return f ? f() : S_FALSE; }
extern "C" HRESULT WINAPI Proxy_DllGetClassObject(REFCLSID c, REFIID r, LPVOID* o) {
    typedef HRESULT(WINAPI* F)(REFCLSID, REFIID, LPVOID*); F f = (F)RealDI("DllGetClassObject"); return f ? f(c, r, o) : E_FAIL;
}
extern "C" HRESULT WINAPI Proxy_DllRegisterServer() { typedef HRESULT(WINAPI* F)(); F f = (F)RealDI("DllRegisterServer"); return f ? f() : E_FAIL; }
extern "C" HRESULT WINAPI Proxy_DllUnregisterServer() { typedef HRESULT(WINAPI* F)(); F f = (F)RealDI("DllUnregisterServer"); return f ? f() : E_FAIL; }
#pragma comment(linker, "/EXPORT:DirectInput8Create=_Proxy_DirectInput8Create@20")
#pragma comment(linker, "/EXPORT:DllCanUnloadNow=_Proxy_DllCanUnloadNow@0,PRIVATE")
#pragma comment(linker, "/EXPORT:DllGetClassObject=_Proxy_DllGetClassObject@12,PRIVATE")
#pragma comment(linker, "/EXPORT:DllRegisterServer=_Proxy_DllRegisterServer@0,PRIVATE")
#pragma comment(linker, "/EXPORT:DllUnregisterServer=_Proxy_DllUnregisterServer@0,PRIVATE")

static void Init(HMODULE self) {
    InitializeCriticalSection(&g_lock);
    QueryPerformanceFrequency(&g_qpf); QueryPerformanceCounter(&g_t0);
    char p[MAX_PATH]; GetModuleFileNameA(self, p, MAX_PATH);
    char* s = strrchr(p, '\\'); if (s) s[1] = 0;
    g_root = std::string(p) + "ffx-rtx\\";
    CreateDirectoryA((g_root + "runs").c_str(), nullptr);
    LoadConfig();
    g_log = fopen((g_root + "runs\\hook.log").c_str(), "w");
    if (g_cfg.logShaders) g_shaderLog = fopen((g_root + "runs\\hook-shaders.txt").c_str(), "w");
    char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
    Log("ffxhook loaded into %s (pid %lu); root %s; summaryEvery=%d dumpFrames=%zu captureFrames=%zu live=%d uiLayer=%d", exe, GetCurrentProcessId(), g_root.c_str(),
        g_cfg.summaryEvery, g_cfg.dumpFrames.size(), g_cfg.captureFrames.size(), (int)g_cfg.live, (int)g_cfg.uiLayer);

    HMODULE d3d = LoadLibraryA("d3d11.dll");
    r_CreateDevice = (PFN_D3D11CreateDevice)GetProcAddress(d3d, "D3D11CreateDevice");
    r_CreateDeviceAndSwapChain = (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(d3d, "D3D11CreateDeviceAndSwapChain");
    void* dummy = nullptr;
    int a = PatchIAT(GetModuleHandleA(nullptr), "d3d11.dll", "D3D11CreateDevice", (void*)h_D3D11CreateDevice, &dummy);
    dummy = nullptr;
    int b = PatchIAT(GetModuleHandleA(nullptr), "d3d11.dll", "D3D11CreateDeviceAndSwapChain", (void*)h_D3D11CreateDeviceAndSwapChain, &dummy);
    Log("IAT patched: D3D11CreateDevice x%d, D3D11CreateDeviceAndSwapChain x%d (real %p / %p)", a, b, r_CreateDevice, r_CreateDeviceAndSwapChain);
}

BOOL WINAPI DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); Init(h); }
    else if (reason == DLL_PROCESS_DETACH) { Log("unloading after %d frames; live %d (%llu records, %llu MB)", g_frame, (int)g_live, g_liveRecs, g_liveBytes >> 20); if (g_log) fclose(g_log); }
    return TRUE;
}
