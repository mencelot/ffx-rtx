// capture.inc -- one-frame capture of everything the game draws, for offline replay by the 64-bit host.
// Included by ffxhook.cpp inside the context-hook section (needs g_bufs, g_texs, g_views, g_layouts, g_vs, g_ps, g_st, g_imm).
//
// File: runs\capture-NNNNN.ffxc
//   header  : "FFXC" u32 version(1) u32 frame u32 backbufferW u32 backbufferH
//   records : u32 type, u32 payloadSize, payload
//     REC_SHADER  u32 id, u32 isPS, u64 hash, i32 cbSize, scene, world, worldView, wvp, viewProj, bones, bonesSize,
//                 u32 len + inputs, u32 len + binds
//     REC_LAYOUT  u32 id, u32 n, n x LayoutElem{char sem[32]; u32 semIdx, fmt, slot, off, inst}
//     REC_BUFFER  u32 id, u32 version, u32 bindFlags, u32 usage, u32 byteWidth, u32 dataSize, data
//     REC_TEXTURE u32 id, w, h, mips, arraySize, fmt, bindFlags, miscFlags, nsub, then nsub x {u32 w, h, rowBytes, rows, size}, then data
//     REC_DRAW    CapDrawRec, vsCb bytes (vsCbSize), psCb bytes (psCbSize)
//     REC_FRAME_END u32 frame, u32 draws

static ID3D11Device* g_dev = nullptr;
static bool g_capArm = false;   // take snapshots of dynamic VB/IB writes (armed one frame early)
static bool g_capRec = false;   // record draws (the capture frame itself)
static std::vector<uint8_t> g_capDraws;
static std::set<void*> g_capTexs, g_capLayouts, g_capVS, g_capPS;
static std::set<std::pair<void*, int>> g_capBufVers;                       // (buffer, version) referenced by draws
static std::map<std::pair<int, int>, std::vector<uint8_t>> g_capSnap;      // (buffer id, version) -> bytes
static int g_capDrawCount = 0;

#include "../common/ffxc.h"

template <class T> static void Put(std::vector<uint8_t>& v, const T& x) { const uint8_t* p = (const uint8_t*)&x; v.insert(v.end(), p, p + sizeof(T)); }
static void PutBytes(std::vector<uint8_t>& v, const void* p, size_t n) { if (n) v.insert(v.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
static void PutStr(std::vector<uint8_t>& v, const std::string& s) { Put(v, (uint32_t)s.size()); PutBytes(v, s.data(), s.size()); }

static uint32_t TexIdOfView(void* view, void** resOut) {
    if (resOut) *resOut = nullptr;
    auto v = g_views.find(view); if (v == g_views.end()) return 0;
    auto t = g_texs.find(v->second.res); if (t == g_texs.end()) return 0;
    if (resOut) *resOut = v->second.res;
    return (uint32_t)t->second.id;
}

// Serialize the current draw (REC_DRAW) into out. track = remember referenced resources for a capture file.
static void BuildDrawRec(std::vector<uint8_t>& out, bool track, uint32_t seq, uint32_t kind, UINT count, UINT start, INT base, UINT inst) {
    CapDrawRec d{};
    d.kind = kind; d.count = count; d.start = start; d.base = base; d.inst = inst; d.topo = (uint32_t)g_st.topo; d.seq = seq;
    auto lit = g_layouts.find(g_st.il); if (lit != g_layouts.end()) { d.layoutId = lit->second.id; if (track) g_capLayouts.insert(g_st.il); }
    auto vit = g_vs.find(g_st.vs); if (vit != g_vs.end()) { d.vsId = vit->second.id; d.vsHash = vit->second.hash; if (track) g_capVS.insert(g_st.vs); }
    auto pit = g_ps.find(g_st.ps); if (pit != g_ps.end()) { d.psId = pit->second.id; d.psHash = pit->second.hash; if (track) g_capPS.insert(g_st.ps); }
    for (int i = 0; i < 8; i++) {
        d.stride[i] = g_st.stride[i]; d.vbOff[i] = g_st.vbOff[i];
        auto b = g_bufs.find(g_st.vb[i]);
        if (b != g_bufs.end()) { d.vb[i] = b->second.id; d.vbVer[i] = b->second.version; if (track) g_capBufVers.insert({g_st.vb[i], b->second.version}); }
    }
    auto ib = g_bufs.find(g_st.ib);
    if (ib != g_bufs.end()) { d.ib = ib->second.id; d.ibVer = ib->second.version; if (track) g_capBufVers.insert({g_st.ib, ib->second.version}); }
    d.ibFmt = g_st.ibFmt; d.ibOff = g_st.ibOff;
    for (int i = 0; i < 8; i++) { void* res = nullptr; d.srv[i] = TexIdOfView(g_st.psSRV[i], &res); if (res && track) g_capTexs.insert(res); }
    {
        void* res = nullptr; d.rtTex = TexIdOfView(g_st.rtv0, &res);
        auto t = g_texs.find(res); if (t != g_texs.end()) { d.rtW = t->second.desc.Width; d.rtH = t->second.desc.Height; d.rtFmt = t->second.desc.Format; }
        d.hasDsv = g_st.dsv != nullptr;
    }
    if (g_st.blend) {
        D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd);
        const auto& r = bd.RenderTarget[0];
        d.blendEnable = r.BlendEnable; d.srcBlend = r.SrcBlend; d.destBlend = r.DestBlend; d.blendOp = r.BlendOp;
        d.srcBlendA = r.SrcBlendAlpha; d.destBlendA = r.DestBlendAlpha; d.writeMask = r.RenderTargetWriteMask; d.alphaToCoverage = bd.AlphaToCoverageEnable;
    } else { d.writeMask = 0xF; d.srcBlend = D3D11_BLEND_ONE; d.destBlend = D3D11_BLEND_ZERO; }
    if (g_st.depth) {
        D3D11_DEPTH_STENCIL_DESC dd{}; ((ID3D11DepthStencilState*)g_st.depth)->GetDesc(&dd);
        d.depthEnable = dd.DepthEnable; d.depthWrite = dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL; d.depthFunc = dd.DepthFunc; d.stencilEnable = dd.StencilEnable;
    } else { d.depthEnable = 1; d.depthWrite = 1; d.depthFunc = D3D11_COMPARISON_LESS; }
    if (g_st.rs) {
        D3D11_RASTERIZER_DESC rd{}; ((ID3D11RasterizerState*)g_st.rs)->GetDesc(&rd);
        d.cull = rd.CullMode; d.frontCCW = rd.FrontCounterClockwise; d.fill = rd.FillMode; d.scissor = rd.ScissorEnable;
    } else { d.cull = D3D11_CULL_BACK; d.fill = D3D11_FILL_SOLID; }
    d.vp[0] = g_st.vp.TopLeftX; d.vp[1] = g_st.vp.TopLeftY; d.vp[2] = g_st.vp.Width; d.vp[3] = g_st.vp.Height; d.vp[4] = g_st.vp.MinDepth; d.vp[5] = g_st.vp.MaxDepth;
    const std::vector<uint8_t>* vcb = nullptr; const std::vector<uint8_t>* pcb = nullptr;
    auto vb0 = g_bufs.find(g_st.vsCB[0]); if (vb0 != g_bufs.end()) vcb = &vb0->second.shadow;
    auto pb0 = g_bufs.find(g_st.psCB[0]); if (pb0 != g_bufs.end()) pcb = &pb0->second.shadow;
    d.vsCbSize = vcb ? (uint32_t)vcb->size() : 0; d.psCbSize = pcb ? (uint32_t)pcb->size() : 0;
    Put(out, (uint32_t)REC_DRAW); Put(out, (uint32_t)(sizeof(d) + d.vsCbSize + d.psCbSize));
    Put(out, d);
    if (vcb) PutBytes(out, vcb->data(), vcb->size());
    if (pcb) PutBytes(out, pcb->data(), pcb->size());
}
static void CaptureDraw(uint32_t kind, UINT count, UINT start, INT base, UINT inst) {
    BuildDrawRec(g_capDraws, true, (uint32_t)g_capDrawCount++, kind, count, start, base, inst);
}

// REC_SHADER payload (shared by capture and live)
static std::vector<uint8_t> ShaderPayload(const ShaderInfo& si, uint32_t isPS) {
    std::vector<uint8_t> p; Put(p, (uint32_t)si.id); Put(p, isPS); Put(p, si.hash);
    int32_t o[SO_COUNT]; for (auto& x : o) x = -1;
    o[SO_CBSIZE] = si.cbSize; o[SO_SCENE] = si.offScene; o[SO_WORLD] = si.offWorld; o[SO_WORLDVIEW] = si.offWorldView; o[SO_WVP] = si.offWVP;
    o[SO_VIEWPROJ] = si.offViewProj; o[SO_BONES] = si.offBones; o[SO_BONESSIZE] = si.bonesSize; o[SO_CLOTHWORLD] = si.offCloth;
    o[SO_LGTMATVEC] = si.offLgtVec; o[SO_LGTMATCLR] = si.offLgtClr; o[SO_ALPHATHRESHOLD] = si.offAlphaThr;
    PutBytes(p, o, sizeof(o)); PutStr(p, si.inputs); PutStr(p, si.binds);
    return p;
}

// Map/Unmap snapshot of dynamic vertex/index buffers while armed.
static void CapOnMap(ID3D11Resource* r, D3D11_MAP t, void* pData) {
    if (!g_capArm || g_internal || !pData) return;
    if (t != D3D11_MAP_WRITE_DISCARD && t != D3D11_MAP_WRITE_NO_OVERWRITE && t != D3D11_MAP_WRITE) return;
    auto it = g_bufs.find(r);
    if (it == g_bufs.end() || !(it->second.desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER))) return;
    it->second.capMap = pData;
}
static void CapOnUnmap(ID3D11Resource* r) {
    if (g_internal) return;
    auto it = g_bufs.find(r);
    if (it == g_bufs.end()) return;
    BufInfo& b = it->second;
    if (b.desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)) b.version++;
    if (b.capMap) {
        auto& snap = g_capSnap[{b.id, b.version}];
        snap.assign((uint8_t*)b.capMap, (uint8_t*)b.capMap + b.desc.ByteWidth);   // write-combined read; capture frames only
        b.capMap = nullptr;
    }
}

static bool ReadbackBuffer(ID3D11Buffer* b, const D3D11_BUFFER_DESC& d, std::vector<uint8_t>& out) {
    D3D11_BUFFER_DESC sd{}; sd.ByteWidth = d.ByteWidth; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* st = nullptr;
    if (FAILED(g_dev->CreateBuffer(&sd, nullptr, &st)) || !st) return false;
    g_imm->CopyResource(st, b);
    D3D11_MAPPED_SUBRESOURCE m{};
    bool ok = SUCCEEDED(g_imm->Map(st, 0, D3D11_MAP_READ, 0, &m));
    if (ok) { out.assign((uint8_t*)m.pData, (uint8_t*)m.pData + d.ByteWidth); g_imm->Unmap(st, 0); }
    st->Release();
    return ok;
}

// bytes per element and block size (1 = pixels, 4 = BC blocks); 0 = unknown format
static void FmtBlock(DXGI_FORMAT f, uint32_t& bpe, uint32_t& blk) {
    blk = 1; bpe = 0;
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM: blk = 4; bpe = 8; return;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB: blk = 4; bpe = 16; return;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS: bpe = 16; return;
    case DXGI_FORMAT_R32G32B32_FLOAT: bpe = 12; return;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: bpe = 8; return;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: bpe = 4; return;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM: bpe = 2; return;
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM: bpe = 1; return;
    default: return;
    }
}

static void WriteRec(FILE* f, uint32_t type, const std::vector<uint8_t>& payload) {
    uint32_t h[2] = {type, (uint32_t)payload.size()};
    fwrite(h, 4, 2, f); if (!payload.empty()) fwrite(payload.data(), 1, payload.size(), f);
}

static uint64_t WriteTexture(FILE* f, ID3D11Texture2D* tex, const TexInfo& ti) {
    const D3D11_TEXTURE2D_DESC& d = ti.desc;
    uint32_t bpe, blk; FmtBlock(d.Format, bpe, blk);
    bool skipData = (d.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) || d.SampleDesc.Count > 1 || bpe == 0;
    uint32_t mips = d.MipLevels ? d.MipLevels : 1, nsub = skipData ? 0 : mips * d.ArraySize;
    struct Sub { uint32_t w, h, rowBytes, rows, size; };
    std::vector<Sub> subs;
    for (uint32_t a = 0; a < (skipData ? 0 : d.ArraySize); a++)
        for (uint32_t m = 0; m < mips; m++) {
            Sub s{}; s.w = (std::max)(1u, d.Width >> m); s.h = (std::max)(1u, d.Height >> m);
            s.rowBytes = ((s.w + blk - 1) / blk) * bpe; s.rows = (s.h + blk - 1) / blk; s.size = s.rowBytes * s.rows; subs.push_back(s);
        }
    ID3D11Texture2D* st = nullptr;
    if (!skipData) {
        D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags &= D3D11_RESOURCE_MISC_TEXTURECUBE; sd.MipLevels = mips;
        if (FAILED(g_dev->CreateTexture2D(&sd, nullptr, &st)) || !st) { st = nullptr; nsub = 0; subs.clear(); }
        else g_imm->CopyResource(st, tex);
    }
    std::vector<uint8_t> hdr;
    Put(hdr, (uint32_t)ti.id); Put(hdr, d.Width); Put(hdr, d.Height); Put(hdr, mips); Put(hdr, d.ArraySize); Put(hdr, (uint32_t)d.Format);
    Put(hdr, d.BindFlags); Put(hdr, d.MiscFlags); Put(hdr, nsub);
    uint64_t total = 0;
    for (auto& s : subs) { Put(hdr, s.w); Put(hdr, s.h); Put(hdr, s.rowBytes); Put(hdr, s.rows); Put(hdr, s.size); total += s.size; }
    uint32_t h2[2] = {REC_TEXTURE, (uint32_t)(hdr.size() + total)};
    fwrite(h2, 4, 2, f); fwrite(hdr.data(), 1, hdr.size(), f);
    for (uint32_t i = 0; i < nsub; i++) {
        D3D11_MAPPED_SUBRESOURCE m{};
        const Sub& s = subs[i];
        if (SUCCEEDED(g_imm->Map(st, i, D3D11_MAP_READ, 0, &m))) {
            for (uint32_t r = 0; r < s.rows; r++) fwrite((uint8_t*)m.pData + (size_t)r * m.RowPitch, 1, s.rowBytes, f);
            g_imm->Unmap(st, i);
        } else {
            std::vector<uint8_t> z(s.size, 0); fwrite(z.data(), 1, z.size(), f);
        }
    }
    if (st) st->Release();
    return total;
}

// The game's own picture of the capture frame (backbuffer before Present), as a 24-bit BMP next to the capture.
static void WriteBackbufferBmp(IDXGISwapChain* sc, const char* path) {
    ID3D11Texture2D* bb = nullptr;
    if (!sc || FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return;
    D3D11_TEXTURE2D_DESC d{}; bb->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0; sd.MipLevels = 1; sd.ArraySize = 1;
    ID3D11Texture2D* st = nullptr;
    if (d.SampleDesc.Count == 1 && SUCCEEDED(g_dev->CreateTexture2D(&sd, nullptr, &st)) && st) {
        g_imm->CopyResource(st, bb);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(g_imm->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            FILE* f = fopen(path, "wb");
            if (f) {
                uint32_t w = d.Width, h = d.Height, row = (w * 3 + 3) & ~3u, size = 54 + row * h;
                uint8_t hdr[54] = {'B', 'M'}; memcpy(hdr + 2, &size, 4); uint32_t off = 54, dib = 40; memcpy(hdr + 10, &off, 4); memcpy(hdr + 14, &dib, 4);
                memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); hdr[26] = 1; hdr[28] = 24;
                fwrite(hdr, 1, 54, f);
                bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
                std::vector<uint8_t> line(row, 0);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const uint8_t* src = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                    for (uint32_t x = 0; x < w; x++) {
                        const uint8_t* px = src + x * 4;
                        line[x * 3 + 0] = bgra ? px[0] : px[2]; line[x * 3 + 1] = px[1]; line[x * 3 + 2] = bgra ? px[2] : px[0];
                    }
                    fwrite(line.data(), 1, row, f);
                }
                fclose(f);
            }
            g_imm->Unmap(st, 0);
        }
        st->Release();
    }
    bb->Release();
}

static void WriteCapture(IDXGISwapChain* sc) {
    g_internal = true;
    // capture-NNNNN by the game's frame counter; when that exists (the counter restarts with the game), the date and time are added
    char stem[96]; snprintf(stem, sizeof(stem), "capture-%05d", g_frame);
    char path[MAX_PATH]; snprintf(path, sizeof(path), "%sruns\\%s.ffxc", g_root.c_str(), stem);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        SYSTEMTIME st; GetLocalTime(&st);
        snprintf(stem, sizeof(stem), "capture-%05d-%04d%02d%02d-%02d%02d%02d", g_frame, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        snprintf(path, sizeof(path), "%sruns\\%s.ffxc", g_root.c_str(), stem);
    }
    FILE* f = fopen(path, "wb");
    if (!f) { Log("capture: cannot open %s", path); g_internal = false; return; }
    double t0 = Now();
    DXGI_SWAP_CHAIN_DESC scd{}; if (sc) sc->GetDesc(&scd);
    uint32_t hdr[5] = {0x43584646 /* 'FFXC' */, 3, (uint32_t)g_frame, scd.BufferDesc.Width, scd.BufferDesc.Height};
    fwrite(hdr, 4, 5, f);
    auto shaderRec = [&](const ShaderInfo& si, uint32_t isPS) { WriteRec(f, REC_SHADER, ShaderPayload(si, isPS)); };
    for (void* v : g_capVS) { auto it = g_vs.find(v); if (it != g_vs.end()) shaderRec(it->second, 0); }
    for (void* v : g_capPS) { auto it = g_ps.find(v); if (it != g_ps.end()) shaderRec(it->second, 1); }
    for (void* l : g_capLayouts) {
        auto it = g_layouts.find(l); if (it == g_layouts.end()) continue;
        std::vector<uint8_t> p; Put(p, (uint32_t)it->second.id); Put(p, (uint32_t)it->second.elems.size());
        for (auto& e : it->second.elems) Put(p, e);
        WriteRec(f, REC_LAYOUT, p);
    }
    uint64_t bufBytes = 0, texBytes = 0; int nb = 0, nt = 0, nsnap = 0, nfail = 0;
    std::map<void*, std::vector<uint8_t>> readback;   // current contents, read once per buffer
    for (auto& bv : g_capBufVers) {
        auto it = g_bufs.find(bv.first); if (it == g_bufs.end()) continue;
        BufInfo& b = it->second;
        const std::vector<uint8_t>* data = nullptr;
        auto sn = g_capSnap.find({b.id, bv.second});
        if (sn != g_capSnap.end()) { data = &sn->second; nsnap++; }
        else {
            auto rb = readback.find(bv.first);
            if (rb == readback.end()) {
                std::vector<uint8_t> tmp;
                if (!ReadbackBuffer((ID3D11Buffer*)bv.first, b.desc, tmp)) { nfail++; continue; }
                rb = readback.emplace(bv.first, std::move(tmp)).first;
            }
            data = &rb->second;
        }
        std::vector<uint8_t> p; Put(p, (uint32_t)b.id); Put(p, (uint32_t)bv.second); Put(p, b.desc.BindFlags); Put(p, (uint32_t)b.desc.Usage);
        Put(p, b.desc.ByteWidth); Put(p, (uint32_t)data->size()); PutBytes(p, data->data(), data->size());
        WriteRec(f, REC_BUFFER, p); bufBytes += data->size(); nb++;
    }
    readback.clear();
    for (void* t : g_capTexs) {
        auto it = g_texs.find(t); if (it == g_texs.end()) continue;
        texBytes += WriteTexture(f, (ID3D11Texture2D*)t, it->second); nt++;
    }
    fwrite(g_capDraws.data(), 1, g_capDraws.size(), f);
    { char bmp[MAX_PATH]; snprintf(bmp, sizeof(bmp), "%sruns\\%s.bmp", g_root.c_str(), stem); WriteBackbufferBmp(sc, bmp); }
    std::vector<uint8_t> p; Put(p, (uint32_t)g_frame); Put(p, (uint32_t)g_capDrawCount); WriteRec(f, REC_FRAME_END, p);
    long long fileSize = _ftelli64(f);
    fclose(f);
    if (g_cfg.live) {   // the host saves its path-traced picture as runs\<stem>-remix.bmp (ffxhost: ShotRequest)
        char rq[MAX_PATH]; snprintf(rq, sizeof(rq), "%sruns\\shot.req", g_root.c_str());
        if (FILE* q = fopen(rq, "w")) { fputs(stem, q); fclose(q); }
    }
    Log("capture frame %d -> %s: %d draws, %zu VS, %zu PS, %zu layouts, %d buffers (%llu KB, %d from snapshots, %d failed), %d textures (%llu KB), file %lld KB, %.0f ms",
        g_frame, path, g_capDrawCount, g_capVS.size(), g_capPS.size(), g_capLayouts.size(), nb, (unsigned long long)(bufBytes >> 10), nsnap, nfail, nt,
        (unsigned long long)(texBytes >> 10), fileSize >> 10, (Now() - t0) * 1000.0);
    g_capDraws.clear(); g_capDraws.shrink_to_fit(); g_capTexs.clear(); g_capLayouts.clear(); g_capVS.clear(); g_capPS.clear();
    g_capBufVers.clear(); g_capSnap.clear(); g_capDrawCount = 0;
    g_internal = false;
}
