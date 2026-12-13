// ui.inc -- the game's 2D layer for the host (uiLayer=1 in hook.ini, live mode). Included by ffxhook.cpp before OnDraw.
//
// The host path-traces the 3D scene, so the game's own 3D picture is not needed. With the layer on, the hook
//   - skips the draws it streams as world geometry (UiSkipDraw: the same test the host uses to path-trace a draw),
//   - clears backbuffer-sized colour targets to transparent black (UiClearOverride),
// so what the game leaves in its backbuffer is the 2D layer alone: menus, dialogue text, movies, fades. At Present the
// backbuffer is read back and sent as REC_UI (premultiplied colour, coverage in alpha as far as the game's blends keep it).
// uiKeep3D=1 keeps the game's 3D picture (diagnosis); uiDumpEvery=N writes runs\ui-NNNNN.rgba every N frames.
//
// uiDual=1 (compare runs, the game's own window stays as the original): nothing is left out and no clear is changed.
// Instead every draw that would stay in the layer is drawn a second time into a private transparent target
// (UiDualWants / UiDualDraw), and that target is what goes to the host as REC_UI. Differences from the layer above: the
// second draw has no depth buffer and does not pass through the game's post-processing chain.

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
    if (!g_uiOn || g_cfg.uiDual) return false;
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
// Called under the lock, for a draw that passed LiveIsMainDraw. 0: 2D, stays; 1: a main-pass draw the host does not draw,
// stays; 2: world geometry, the host's.
// A blended effect draw on a plane fixed to the camera is 2D whatever its shader (12 Dec 2026: the FINAL FANTASY X logo at
// the end of the intro is 17 vfx draws, lettering and wings alpha blended with vfxdefaultshader a377bbac, which the host
// draws as additive glow: a white ghost of the logo without its black lettering). WorldViewProjection of such a plane:
// x and y each depend on their own axis only, w on z only, with a constant part (row 3 = 0 0 c d, d != 0). Billboards the
// game builds in view space have a bare projection there (row 3 = 0 0 1 0) and stay world effects.
static bool UiCameraPlane(const float* M) {
    float a = fabsf(M[0]), b = fabsf(M[5]);
    float s = (a > b ? a : b) * 1e-4f; if (s < 1e-13f) s = 1e-13f;
    return fabsf(M[1]) < s && fabsf(M[2]) < s && fabsf(M[4]) < s && fabsf(M[6]) < s &&
           fabsf(M[12]) < s && fabsf(M[13]) < s && fabsf(M[15]) > 1e-3f;
}
// Pixel shaders the host draws as effects only with certain blend factors (Scene::FxMoreBlend in the host: keep the two alike).
static bool UiFxBlendOk(uint64_t ps) {
    const int k = (ps == 0x2bf8874965d39ec7ULL || ps == 0x7e584a6cb520a0c0ULL) ? 3 : ps == 0x3ebaabd4be0633b4ULL ? 4 : ps == 0xde0115bfc88fc6d3ULL ? 1 : 0;
    if (!k || !g_st.blend || !g_cfg.fxMore) return false;
    D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd); const D3D11_RENDER_TARGET_BLEND_DESC& r = bd.RenderTarget[0];
    if (!r.BlendEnable) return false;
    if (k == 4) return r.SrcBlend == D3D11_BLEND_SRC_ALPHA && r.DestBlend == D3D11_BLEND_ONE;
    return r.SrcBlend == D3D11_BLEND_ONE && (r.DestBlend == D3D11_BLEND_ONE || (k == 3 && r.DestBlend == D3D11_BLEND_INV_SRC_ALPHA));
}
static int UiDrawClass() {
    auto vit = g_vs.find(g_st.vs); if (vit == g_vs.end()) return 0;
    const ShaderInfo& vs = vit->second;
    if (vs.hash == 0x96a928ed381d65c1ULL) return 0;
    auto pit = g_ps.find(g_st.ps); uint64_t ps = pit != g_ps.end() ? pit->second.hash : 0;
    if (vs.offScene < 0 && vs.offWVP >= 0 && g_st.blend) {
        D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd);
        const float* M = CBFloat(g_st.vsCB[0], vs.offWVP);
        if (bd.RenderTarget[0].BlendEnable && M && UiCameraPlane(M)) return 0;
    }
    // A prerendered quad after a scene-struct draw of another shader in the same frame (g_fs.worldDraws: the character shadow pass)
    // is the painted background of a room with 3D characters (Besaid tents, 13 Dec 2026). The game draws it first, at the far depth;
    // left in the layer it covered the path-traced characters (faint ghosts). The host draws it behind the 3D draws (Renderer::bgFrame,
    // told by the frame end record). The boot logo and the title screen are the first draws of a frame: 2D, they stay.
    int kind2d = (ps == 0xa7f564f9729de741ULL && vs.offScene < 0) ? 1 : vs.hash == kPrerenderedVs ? 2 : 0;
    if (kind2d && vs.offWVP >= 0 && g_st.blend) {
        D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd);
        const float* M = CBFloat(g_st.vsCB[0], vs.offWVP);
        if (bd.RenderTarget[0].BlendEnable && M && fabsf(M[12]) < 1e-6f && fabsf(M[13]) < 1e-6f && fabsf(M[14]) < 1e-6f && fabsf(M[15] - 1) < 1e-6f)
            return kind2d == 2 && g_fs.worldDraws ? 2 : 0;
    }
    if (vs.offScene < 0 && ps != 0xdcd859b2e33c28a2ULL && ps != 0xb08d6ba085560253ULL && ps != 0x5041113418efdc4aULL &&
        ps != 0xdc8d087b034b49f9ULL && ps != 0xa7f564f9729de741ULL && ps != 0xa377bbac22c47c36ULL && !UiFxBlendOk(ps)) return 1;   // not one of the host's effects
    return 2;
}
// Called under the lock.
static bool UiSkipDraw(uint32_t kind) {
    if (!g_uiOn || g_cfg.uiDual || g_cfg.uiKeep3D || !LiveIsMainDraw(kind)) return false;
    int c = UiDrawClass();
    if (c == 1) g_uiKept++;
    if (c == 2) g_uiSkipped++;
    return c == 2;
}

// ---- uiDual: the layer in a private target, the game's own picture untouched
static ID3D11Texture2D* g_uiDualTex = nullptr; static ID3D11RenderTargetView* g_uiDualRTV = nullptr;
static uint32_t g_uiDualW = 0, g_uiDualH = 0; static DXGI_FORMAT g_uiDualFmt = DXGI_FORMAT_UNKNOWN, g_uiDualSrcFmt = DXGI_FORMAT_UNKNOWN;
static bool g_uiDualDirty = false;
static void* g_uiMainRes = nullptr;   // this frame's main target (reset at Present)
// The HD menus draw onto the backbuffer with their own depth/stencil buffer and clip with it (12 Dec 2026: without one the
// "Load this file?" box had a faint second rectangle beside it). Every draw onto the backbuffer is repeated, so a private
// depth/stencil buffer bound for those draws, cleared whenever the game clears its own (h_ClearDSV), ends up the same.
// Draws into the main target get none: their depth buffer holds the 3D scene, which the layer does not have.
static ID3D11Texture2D* g_uiDualDS = nullptr; static ID3D11DepthStencilView* g_uiDualDSV = nullptr;
static void* g_uiBBDsv = nullptr;     // the game's depth/stencil view last used with the backbuffer
static bool g_uiDualOnBB = false;     // the draw UiDualWants just accepted goes onto the backbuffer
static uint64_t g_uiDualDraws = 0, g_uiDualFail = 0;
// The layer needs coverage in alpha (the host draws it premultiplied over the path-traced picture), which the game's own
// alpha blend factors do not keep (mostly ONE / ZERO: the last sprite's alpha replaces what was there). For the second
// draw the colour blend stays the game's and the alpha blend becomes: "over" blends (ONE or SRC_ALPHA / INV_SRC_ALPHA)
// accumulate coverage, additive blends (dest ONE) leave it alone. Other blends and unblended draws keep the game's state.
static std::unordered_map<ID3D11BlendState*, ID3D11BlendState*> g_uiDualBlend;   // the game's state (kept alive) -> ours, or null
static ID3D11BlendState* UiDualBlend(ID3D11BlendState* b) {
    if (!b || !g_dev) return nullptr;
    auto it = g_uiDualBlend.find(b); if (it != g_uiDualBlend.end()) return it->second;
    D3D11_BLEND_DESC d{}; b->GetDesc(&d);
    D3D11_RENDER_TARGET_BLEND_DESC& r = d.RenderTarget[0];
    ID3D11BlendState* out = nullptr; bool change = false;
    if (r.BlendEnable && r.BlendOp == D3D11_BLEND_OP_ADD) {
        if (r.DestBlend == D3D11_BLEND_ONE) { r.SrcBlendAlpha = D3D11_BLEND_ZERO; r.DestBlendAlpha = D3D11_BLEND_ONE; change = true; }
        else if (r.DestBlend == D3D11_BLEND_INV_SRC_ALPHA && (r.SrcBlend == D3D11_BLEND_ONE || r.SrcBlend == D3D11_BLEND_SRC_ALPHA)) {
            r.SrcBlendAlpha = D3D11_BLEND_ONE; r.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; change = true;
        }
    }
    if (change) {
        r.BlendOpAlpha = D3D11_BLEND_OP_ADD; r.RenderTargetWriteMask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
        if (FAILED(g_dev->CreateBlendState(&d, &out))) out = nullptr;
    }
    b->AddRef(); g_uiDualBlend[b] = out;
    return out;
}
static std::set<uint64_t> g_uiDualOther;   // blended draws into the picture that are not taken, logged once each
// Is this draw part of the 2D layer? The same split as above: what the host path-traces is not, what the layer would
// have kept is. Post-processing passes are non-indexed draws without a depth buffer and are never taken; the screen fade
// (screenfade.fx) always is, because the host leaves the fade to the layer when it has one. Called under the lock.
static bool UiDualWants(uint32_t kind) {
    if (!g_uiOn || !g_cfg.uiDual || g_internal || !g_st.rtv0) return false;
    auto vit = g_vs.find(g_st.vs); if (vit == g_vs.end()) return false;
    // Only two targets are the picture: the backbuffer, and the frame's main target (the first picture-sized colour target
    // with depth that is drawn into). Other picture-sized targets are intermediates: the HD menus draw their text strings
    // into one, blur it for the shadow and composite both onto the backbuffer (12 Dec 2026: taking the strings there gave
    // white text without shadows on the save list).
    auto v = g_views.find(g_st.rtv0); void* res = v != g_views.end() ? (void*)v->second.res : nullptr;
    if (!res) return false;
    DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    const bool onBB = res == g_bbRes;
    if (!onBB) {
        auto t = g_texs.find(res);
        if (t == g_texs.end() || t->second.desc.Width != g_bbW || t->second.desc.Height != g_bbH || !UiIsRgba8(t->second.desc.Format)) return false;
        if (!g_uiMainRes && g_st.dsv) g_uiMainRes = res;
        if (res != g_uiMainRes) return false;
        fmt = t->second.desc.Format;
    }
    auto pit = g_ps.find(g_st.ps); uint64_t ps = pit != g_ps.end() ? pit->second.hash : 0;
    bool blendOn = false;
    if (g_st.blend) { D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd); blendOn = bd.RenderTarget[0].BlendEnable != 0; }
    bool indexed = kind == 0 || kind == 2, want;
    if (onBB) want = !(ps == 0x504775e2a14a8264ULL && !blendOn);   // everything drawn onto the backbuffer except the final copy of the picture
    else if (ps == 0x3f74d24417b0471cULL) want = true;
    else if (!indexed || !g_st.dsv) want = false;
    else if (LiveIsMainDraw(kind)) want = UiDrawClass() != 2;
    else want = vit->second.offScene < 0;
    if (want) { g_uiDualSrcFmt = fmt; g_uiDualOnBB = onBB; if (onBB && g_st.dsv) g_uiBBDsv = g_st.dsv; return true; }
    if (g_st.blend && g_uiDualOther.size() < 48) {
        D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd);
        uint64_t key = ps ^ ((uint64_t)kind << 1) ^ (g_st.dsv ? 1 : 0);
        if (bd.RenderTarget[0].BlendEnable && g_uiDualOther.insert(key).second)
            Log("ui dual: not taken (frame %d): kind %u dsv %d scene %d vs %016llx ps %016llx blend %d/%d", g_frame, kind, g_st.dsv ? 1 : 0,
                vit->second.offScene >= 0, (unsigned long long)vit->second.hash, (unsigned long long)ps, (int)bd.RenderTarget[0].SrcBlend, (int)bd.RenderTarget[0].DestBlend);
    }
    return false;
}
static bool UiDualTarget() {
    if (g_uiDualRTV && g_uiDualW == g_bbW && g_uiDualH == g_bbH) return true;
    if (!g_dev || !g_bbW || !g_bbH) return false;
    if (g_uiDualRTV) { g_uiDualRTV->Release(); g_uiDualRTV = nullptr; }
    if (g_uiDualTex) { g_uiDualTex->Release(); g_uiDualTex = nullptr; }
    if (g_uiDualDSV) { g_uiDualDSV->Release(); g_uiDualDSV = nullptr; }
    if (g_uiDualDS) { g_uiDualDS->Release(); g_uiDualDS = nullptr; }
    bool srgb = g_uiDualSrcFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || g_uiDualSrcFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    D3D11_TEXTURE2D_DESC d{}; d.Width = g_bbW; d.Height = g_bbH; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1;
    d.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
    g_internal = true;
    HRESULT hr = g_dev->CreateTexture2D(&d, nullptr, &g_uiDualTex);
    if (SUCCEEDED(hr) && g_uiDualTex) hr = g_dev->CreateRenderTargetView(g_uiDualTex, nullptr, &g_uiDualRTV);
    D3D11_TEXTURE2D_DESC z = d; z.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; z.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    HRESULT hz = g_dev->CreateTexture2D(&z, nullptr, &g_uiDualDS);
    if (SUCCEEDED(hz) && g_uiDualDS) hz = g_dev->CreateDepthStencilView(g_uiDualDS, nullptr, &g_uiDualDSV);
    if (FAILED(hz)) { Log("ui dual: private depth/stencil failed hr=%08lx (menu clipping will be missing)", hz); g_uiDualDSV = nullptr; }
    else o_ClearDSV(g_imm, g_uiDualDSV, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    g_internal = false;
    Log("ui dual: private layer target %ux%u %s (the game's target: %s) hr=%08lx", d.Width, d.Height, FmtName(d.Format), FmtName(g_uiDualSrcFmt), hr);
    if (FAILED(hr) || !g_uiDualRTV) { if (g_uiDualTex) { g_uiDualTex->Release(); g_uiDualTex = nullptr; } g_uiDualRTV = nullptr; return false; }
    g_uiDualW = g_bbW; g_uiDualH = g_bbH; g_uiDualFmt = d.Format;
    static const FLOAT zero[4] = {0, 0, 0, 0};
    o_ClearRTV(g_imm, g_uiDualRTV, zero);
    return true;
}
// The same draw again, with the same state, into the private target. Not under the lock (creation hooks take it).
static void UiDualDraw(ID3D11DeviceContext* c, uint32_t kind, UINT n, UINT inst, UINT s, INT b, UINT si) {
    const bool onBB = g_uiDualOnBB;
    if (!UiDualTarget()) { g_uiDualFail++; return; }
    ID3D11RenderTargetView* rt[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {}; ID3D11DepthStencilView* ds = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, &ds);
    ID3D11BlendState* bs = nullptr; FLOAT bf[4] = {}; UINT sm = 0xFFFFFFFF;
    c->OMGetBlendState(&bs, bf, &sm);
    ID3D11BlendState* alt = UiDualBlend(bs);
    o_SetRT(c, 1, &g_uiDualRTV, onBB ? g_uiDualDSV : nullptr);
    if (alt) o_SetBlend(c, alt, bf, sm);
    if (kind == 0) o_DrawIndexed(c, n, s, b); else if (kind == 1) o_Draw(c, n, s);
    else if (kind == 2) o_DrawIndexedInstanced(c, n, inst, s, b, si); else o_DrawInstanced(c, n, inst, s, si);
    if (alt) o_SetBlend(c, bs, bf, sm);
    if (bs) bs->Release();
    o_SetRT(c, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rt, ds);
    for (auto* r : rt) if (r) r->Release();
    if (ds) ds->Release();
    g_uiDualDraws++; g_uiDualDirty = true;
}
// At Present, before LiveEndFrame: backbuffer -> REC_UI in this frame's stream.
//   payload: u32 frame, u32 w, u32 h, u32 flags, then w * h * 4 bytes (rows top to bottom) unless UI_SAME / UI_EMPTY
static void UiCaptureLayer(IDXGISwapChain* sc) {
    if (!g_uiOn || !g_live || !sc) return;
    double t0 = Now();
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) { g_uiFail++; return; }
    g_bbRes = bb; g_uiMainRes = nullptr;
    ID3D11Texture2D* src = bb;
    if (g_cfg.uiDual) {
        if (!g_uiDualDirty || !g_uiDualTex) {   // no 2D draw this frame: an empty layer, nothing to read back
            bb->Release();
            uint32_t eh[4] = {(uint32_t)g_frame, g_bbW, g_bbH, UI_EMPTY};
            Put(g_liveFrame, (uint32_t)REC_UI); Put(g_liveFrame, (uint32_t)sizeof(eh)); PutBytes(g_liveFrame, eh, sizeof(eh));
            g_uiLastValid = false; g_uiEmpty++; g_uiA0 = g_bbW * g_bbH; g_uiA255 = g_uiAmid = g_uiLit = 0;
            return;
        }
        src = g_uiDualTex;
    }
    D3D11_TEXTURE2D_DESC d{}; src->GetDesc(&d);
    bool ok = d.SampleDesc.Count == 1 && UiIsRgba8(d.Format), got = false;
    uint32_t w = d.Width, h = d.Height;
    if (ok && (!g_uiStage || g_uiStageDesc.Width != w || g_uiStageDesc.Height != h || g_uiStageDesc.Format != d.Format)) {
        if (g_uiStage) { g_uiStage->Release(); g_uiStage = nullptr; }
        D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
        sd.MipLevels = 1; sd.ArraySize = 1;
        g_internal = true; HRESULT hr = g_dev->CreateTexture2D(&sd, nullptr, &g_uiStage); g_internal = false;
        g_uiStageDesc = sd;
        Log("ui layer: %s %ux%u %s, staging texture hr=%08lx", g_cfg.uiDual ? "private target" : "backbuffer", w, h, FmtName(d.Format), hr);
        if (FAILED(hr)) g_uiStage = nullptr;
    }
    if (ok && g_uiStage) {
        g_internal = true;
        g_imm->CopyResource(g_uiStage, src);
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
    if (g_cfg.uiDual) {   // transparent again for the next frame
        static const FLOAT zero[4] = {0, 0, 0, 0};
        o_ClearRTV(g_imm, g_uiDualRTV, zero); g_uiDualDirty = false;
    }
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
