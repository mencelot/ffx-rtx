// ui.inc -- the game's 2D layer for the host (uiLayer=1 in hook.ini, live mode). Included by ffxhook.cpp before OnDraw.
//
// The host path-traces the 3D scene, so the game's own 3D picture is not needed. With the layer on, the hook
//   - skips the draws it streams as world geometry (UiSkipDraw: the same test the host uses to path-trace a draw),
//   - clears backbuffer-sized colour targets to transparent black (UiClearOverride),
// so what the game leaves in its backbuffer is the 2D layer alone: menus, dialogue text, movies, fades. At Present the
// backbuffer is read back and sent as REC_UI (premultiplied colour, coverage in alpha as far as the game's blends keep it).
// uiKeep3D=1 keeps the game's 3D picture (diagnosis); uiDumpEvery=N writes runs\ui-NNNNN.rgba every N frames.

// g_uiOn (ffxhook.cpp): set by LiveConnect when uiLayer=1 and the host pipe is there
static void* g_bbRes = nullptr;        // the swapchain's backbuffer texture (set at the first Present)
static ID3D11Texture2D* g_uiStage = nullptr; static D3D11_TEXTURE2D_DESC g_uiStageDesc{};
static std::vector<uint8_t> g_uiPix;
static uint64_t g_uiLastHash = 0; static bool g_uiLastValid = false;
static uint64_t g_uiSkipped = 0, g_uiKept = 0, g_uiSent = 0, g_uiSame = 0, g_uiEmpty = 0, g_uiFail = 0;
static uint32_t g_uiA0 = 0, g_uiA255 = 0, g_uiAmid = 0, g_uiLit = 0;   // last layer: pixels with alpha 0 / 255 / between; with any colour
static double g_uiMs = 0;

static bool UiIsRgba8(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
           f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_TYPELESS;
}
// A clear of the backbuffer or of a backbuffer-sized 8-bit colour target: cleared to (0 0 0 0) instead.
static bool UiClearOverride(void* rtv) {
    if (!g_uiOn) return false;
    Lock l;
    auto v = g_views.find(rtv); if (v == g_views.end()) return false;
    if (v->second.res == g_bbRes) return true;
    auto t = g_texs.find(v->second.res);
    return t != g_texs.end() && t->second.desc.Width == g_bbW && t->second.desc.Height == g_bbH && UiIsRgba8(t->second.desc.Format);
}
// World geometry the host path-traces: not drawn by the game. The test mirrors the host exactly (Scene::IsMain3D, IsEffect,
// UiKind), so every draw shows once: what the host draws is left out here, what the host ignores stays in the layer.
//   - the engine's 2D sprites, and vfxdefault / prerendered quads with an orthographic WorldViewProjection: 2D, stay;
//   - scene-struct shaders: world, skipped;
//   - World + WVP shaders without a scene struct: skipped only with the pixel shaders the host draws as effects. All others
//     stay (11 Dec 2026: the title menu's Load / start options screen is drawn this way and was black with a wider rule).
// Called under the lock.
static bool UiSkipDraw(uint32_t kind) {
    if (!g_uiOn || g_cfg.uiKeep3D || !LiveIsMainDraw(kind)) return false;
    auto vit = g_vs.find(g_st.vs); if (vit == g_vs.end()) return false;
    const ShaderInfo& vs = vit->second;
    if (vs.hash == 0x96a928ed381d65c1ULL) return false;
    auto pit = g_ps.find(g_st.ps); uint64_t ps = pit != g_ps.end() ? pit->second.hash : 0;
    int kind2d = (ps == 0xa7f564f9729de741ULL && vs.offScene < 0) ? 1 : vs.hash == 0x09d9c35315771609ULL ? 2 : 0;
    if (kind2d && vs.offWVP >= 0 && g_st.blend) {
        D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd);
        const float* M = CBFloat(g_st.vsCB[0], vs.offWVP);
        if (bd.RenderTarget[0].BlendEnable && M && fabsf(M[12]) < 1e-6f && fabsf(M[13]) < 1e-6f && fabsf(M[14]) < 1e-6f && fabsf(M[15] - 1) < 1e-6f) return false;
    }
    if (vs.offScene < 0 && ps != 0xdcd859b2e33c28a2ULL && ps != 0xb08d6ba085560253ULL && ps != 0x5041113418efdc4aULL &&
        ps != 0xdc8d087b034b49f9ULL && ps != 0xa7f564f9729de741ULL && ps != 0xa377bbac22c47c36ULL) { g_uiKept++; return false; }   // not one of the host's effects
    g_uiSkipped++;
    return true;
}
// At Present, before LiveEndFrame: backbuffer -> REC_UI in this frame's stream.
//   payload: u32 frame, u32 w, u32 h, u32 flags, then w * h * 4 bytes (rows top to bottom) unless UI_SAME / UI_EMPTY
static void UiCaptureLayer(IDXGISwapChain* sc) {
    if (!g_uiOn || !g_live || !sc) return;
    double t0 = Now();
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) { g_uiFail++; return; }
    g_bbRes = bb;
    D3D11_TEXTURE2D_DESC d{}; bb->GetDesc(&d);
    bool ok = d.SampleDesc.Count == 1 && UiIsRgba8(d.Format), got = false;
    uint32_t w = d.Width, h = d.Height;
    if (ok && (!g_uiStage || g_uiStageDesc.Width != w || g_uiStageDesc.Height != h || g_uiStageDesc.Format != d.Format)) {
        if (g_uiStage) { g_uiStage->Release(); g_uiStage = nullptr; }
        D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
        sd.MipLevels = 1; sd.ArraySize = 1;
        g_internal = true; HRESULT hr = g_dev->CreateTexture2D(&sd, nullptr, &g_uiStage); g_internal = false;
        g_uiStageDesc = sd;
        Log("ui layer: backbuffer %ux%u %s, staging texture hr=%08lx", w, h, FmtName(d.Format), hr);
        if (FAILED(hr)) g_uiStage = nullptr;
    }
    if (ok && g_uiStage) {
        g_internal = true;
        g_imm->CopyResource(g_uiStage, bb);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(g_imm->Map(g_uiStage, 0, D3D11_MAP_READ, 0, &m)) && m.pData) {
            g_uiPix.resize((size_t)w * h * 4);
            for (uint32_t y = 0; y < h; y++) memcpy(g_uiPix.data() + (size_t)y * w * 4, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
            g_imm->Unmap(g_uiStage, 0);
            got = true;
        }
        g_internal = false;
    }
    bb->Release();
    if (!got) { g_uiFail++; return; }
    uint32_t a0 = 0, a255 = 0, lit = 0, h1 = 2166136261u, h2 = 0x9747b28cu;
    const uint32_t* px = (const uint32_t*)g_uiPix.data(); size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        uint32_t p = px[i], a = p >> 24;
        a0 += a == 0; a255 += a == 255; lit += (p & 0xFFFFFF) != 0;
        h1 = (h1 ^ p) * 16777619u; h2 = (h2 + p) * 2654435761u + (h2 >> 15);
    }
    g_uiA0 = a0; g_uiA255 = a255; g_uiAmid = (uint32_t)n - a0 - a255; g_uiLit = lit;
    uint64_t hash = ((uint64_t)h1 << 32) | h2;
    bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    bool empty = lit == 0 && a0 == n, same = g_uiLastValid && hash == g_uiLastHash;
    uint32_t hdr[4] = {(uint32_t)g_frame, w, h, (bgra ? UI_BGRA : 0u) | (empty ? UI_EMPTY : same ? UI_SAME : 0u)};
    size_t bytes = (empty || same) ? 0 : n * 4;
    Put(g_liveFrame, (uint32_t)REC_UI); Put(g_liveFrame, (uint32_t)(sizeof(hdr) + bytes)); PutBytes(g_liveFrame, hdr, sizeof(hdr));
    if (bytes) PutBytes(g_liveFrame, g_uiPix.data(), bytes);
    g_uiLastHash = hash; g_uiLastValid = true;
    if (empty) g_uiEmpty++; else if (same) g_uiSame++; else g_uiSent++;
    if (g_cfg.uiDumpEvery > 0 && (g_frame % g_cfg.uiDumpEvery) == 0) {
        char p[MAX_PATH]; snprintf(p, sizeof(p), "%sruns\\ui-%05d.rgba", g_root.c_str(), g_frame);
        FILE* f = fopen(p, "wb");
        if (f) { fwrite(hdr, 1, sizeof(hdr), f); fwrite(g_uiPix.data(), 1, n * 4, f); fclose(f); }
    }
    g_uiMs = (Now() - t0) * 1000.0;
}
