// live.inc -- live stream to the 64-bit Remix host over the named pipe FFXRTX_PIPE (records as in ../common/ffxc.h).
// Included by ffxhook.cpp after capture.inc. Enabled with live=1 in hook.ini; the host must already be running
// (`ffxhost.exe --live` creates the pipe). Resources are sent once, at creation, with their initial data; each frame's
// main-pass draws are sent in one write at Present. A failed write turns the stream off for the rest of the run.

static HANDLE g_pipe = INVALID_HANDLE_VALUE;   // g_live, g_bbW, g_bbH: declared in ffxhook.cpp
static std::vector<uint8_t> g_liveFrame;
static uint32_t g_liveSeq = 0;
static uint64_t g_liveBytes = 0, g_liveRecs = 0, g_livePatchBytes = 0;

static bool LiveWriteAll(const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    while (n) {
        DWORD w = 0, chunk = (DWORD)(std::min)(n, (size_t)(16u << 20));
        if (!WriteFile(g_pipe, b, chunk, &w, nullptr) || w == 0) return false;
        b += w; n -= w; g_liveBytes += w;
    }
    return true;
}
static void LiveFail(const char* what) {
    Log("live: %s failed (error %lu) after %llu records, %llu MB: stream off", what, GetLastError(), g_liveRecs, g_liveBytes >> 20);
    g_live = false;
    if (g_pipe != INVALID_HANDLE_VALUE) { CloseHandle(g_pipe); g_pipe = INVALID_HANDLE_VALUE; }
}
// One record: header + up to three payload parts (written back to back, under the lock).
static void LiveSend(uint32_t type, const void* a, size_t na, const void* b = nullptr, size_t nb = 0, const void* c = nullptr, size_t nc = 0) {
    if (!g_live) return;
    Lock l;
    uint32_t h[2] = {type, (uint32_t)(na + nb + nc)};
    if (!LiveWriteAll(h, 8) || (na && !LiveWriteAll(a, na)) || (nb && !LiveWriteAll(b, nb)) || (nc && !LiveWriteAll(c, nc))) { LiveFail("WriteFile"); return; }
    g_liveRecs++;
}
static void LiveHello() {   // version, pid, the swapchain's size (0 0 until it is known): the host's main-picture test was fixed at 1280x720
    if (!g_live) return;
    uint32_t hello[4] = {g_uiOn ? 4u : 3u, GetCurrentProcessId(), g_bbW, g_bbH};
    LiveSend(REC_HELLO, hello, sizeof(hello));
}
static void LiveConnect() {
    if (!g_cfg.live || g_live) return;
    g_pipe = CreateFileA(FFXRTX_PIPE, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (g_pipe == INVALID_HANDLE_VALUE) { Log("live: no host pipe %s (error %lu): start `ffxhost.exe --live` first; stream off", FFXRTX_PIPE, GetLastError()); return; }
    g_live = true;
    g_uiOn = g_cfg.uiLayer || g_cfg.uiDual;
    LiveHello();
    Log("live: connected to %s", FFXRTX_PIPE);
}

static void LiveShader(const ShaderInfo& si, uint32_t isPS) {
    if (!g_live) return;
    std::vector<uint8_t> p = ShaderPayload(si, isPS); LiveSend(REC_SHADER, p.data(), p.size());
}
static void LiveLayout(const LayoutInfo& li) {
    if (!g_live) return;
    std::vector<uint8_t> p; Put(p, (uint32_t)li.id); Put(p, (uint32_t)li.elems.size());
    for (auto& e : li.elems) Put(p, e);
    LiveSend(REC_LAYOUT, p.data(), p.size());
}
static void LiveBuffer(const BufInfo& b, const void* init) {
    if (!g_live || !(b.desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER))) return;
    uint32_t h[6] = {(uint32_t)b.id, (uint32_t)b.version, b.desc.BindFlags, (uint32_t)b.desc.Usage, b.desc.ByteWidth, init ? b.desc.ByteWidth : 0};
    LiveSend(REC_BUFFER, h, sizeof(h), init, init ? b.desc.ByteWidth : 0);
}
static void LiveBufferPatch(const BufInfo& b, UINT off, UINT size, const void* data, uint32_t version, uint32_t flags) {
    if (!g_live || !(b.desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)) || !data || !size) return;
    uint32_t h[5] = {(uint32_t)b.id, version, off, size, flags};
    LiveSend(REC_BUFFER_PATCH, h, sizeof(h), data, size);
}
static void LiveTexture(const TexInfo& ti, const D3D11_SUBRESOURCE_DATA* init) {
    const D3D11_TEXTURE2D_DESC& d = ti.desc;
    if (!g_live || !init || (d.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)) || d.SampleDesc.Count > 1) return;
    uint32_t bpe, blk; FmtBlock(d.Format, bpe, blk);
    if (!bpe) return;
    uint32_t mips = d.MipLevels ? d.MipLevels : 1, nsub = mips * d.ArraySize;
    std::vector<uint8_t> hdr, data;
    Put(hdr, (uint32_t)ti.id); Put(hdr, d.Width); Put(hdr, d.Height); Put(hdr, mips); Put(hdr, d.ArraySize); Put(hdr, (uint32_t)d.Format);
    Put(hdr, d.BindFlags); Put(hdr, d.MiscFlags); Put(hdr, nsub);
    for (uint32_t a = 0; a < d.ArraySize; a++)
        for (uint32_t m = 0; m < mips; m++) {
            const D3D11_SUBRESOURCE_DATA& sd = init[a * mips + m];
            uint32_t w = (std::max)(1u, d.Width >> m), h = (std::max)(1u, d.Height >> m);
            uint32_t rowBytes = ((w + blk - 1) / blk) * bpe, rows = (h + blk - 1) / blk, size = rowBytes * rows;
            Put(hdr, w); Put(hdr, h); Put(hdr, rowBytes); Put(hdr, rows); Put(hdr, size);
            size_t at = data.size(); data.resize(at + size);
            for (uint32_t r = 0; r < rows; r++)
                memcpy(data.data() + at + (size_t)r * rowBytes, (const uint8_t*)sd.pSysMem + (size_t)r * sd.SysMemPitch, rowBytes);
        }
    LiveSend(REC_TEXTURE, hdr.data(), hdr.size(), data.data(), data.size());
}

// The main 3D pass: lit/scene shaders, indexed triangle lists, into a backbuffer-sized target with depth.
static bool LiveIsMainDraw(uint32_t kind) {
    if (!(kind == 0 || kind == 2) || g_st.topo != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST || !g_st.dsv) return false;
    auto vit = g_vs.find(g_st.vs); if (vit == g_vs.end()) return false;
    if (vit->second.offScene < 0) {   // effects (vfx*.fx: flames, sparkles): World + WVP, no scene struct, blended
        bool sprite2d = vit->second.hash == 0x96a928ed381d65c1ULL;   // the engine's 2D sprites (boot auto-save notice)
        if ((!sprite2d && (vit->second.offWorld < 0 || vit->second.offWVP < 0)) || !g_st.blend) return false;
        D3D11_BLEND_DESC bd{}; ((ID3D11BlendState*)g_st.blend)->GetDesc(&bd);
        if (!bd.RenderTarget[0].BlendEnable) return false;
    }
    void* res = nullptr; TexIdOfView(g_st.rtv0, &res);
    auto t = g_texs.find(res);
    return t != g_texs.end() && t->second.desc.Width == g_bbW && t->second.desc.Height == g_bbH;
}
static void LiveDraw(uint32_t kind, UINT count, UINT start, INT base, UINT inst) {
    if (!g_live || !LiveIsMainDraw(kind)) return;
    if (g_frame == g_cfg.liveDebugFrame)
        for (int i = 0; i < 8; i++) {
            auto b = g_bufs.find(g_st.vb[i]);
            if (b != g_bufs.end() && b->second.desc.Usage == D3D11_USAGE_DYNAMIC)
                Log("dbg draw seq %u slot %d buf %d off %u stride %u count %u (ww %p mapped %p)", g_liveSeq, i, b->second.id, g_st.vbOff[i], g_st.stride[i], count, b->second.ww, b->second.mapped);
        }
    BuildDrawRec(g_liveFrame, false, g_liveSeq++, kind, count, start, base, inst);
}
static void LiveEndFrame(int frame) {
    if (!g_live) { g_liveFrame.clear(); g_liveSeq = 0; g_fadeK = 1; g_fadeC[0] = g_fadeC[1] = g_fadeC[2] = 0; return; }
    uint32_t fe[7] = {(uint32_t)frame, g_liveSeq};   // + fade k, rgb; fe[6] bit 0: a painted background this frame (host: Renderer::bgHook)
    fe[6] = g_fs.paintedBg ? 1u : 0u;
    memcpy(&fe[2], &g_fadeK, 4); memcpy(&fe[3], g_fadeC, 12);
    g_fadeK = 1; g_fadeC[0] = g_fadeC[1] = g_fadeC[2] = 0;
    Put(g_liveFrame, (uint32_t)REC_FRAME_END); Put(g_liveFrame, (uint32_t)sizeof(fe)); PutBytes(g_liveFrame, fe, sizeof(fe));
    {
        Lock l;
        if (!LiveWriteAll(g_liveFrame.data(), g_liveFrame.size())) LiveFail("frame write"); else g_liveRecs += g_liveSeq + 1;
    }
    g_liveFrame.clear(); g_liveSeq = 0;
}

// Dynamic VB/IB in live mode: Map hands the game a CPU shadow allocated with MEM_WRITE_WATCH; at Unmap the pages it
// wrote go to the driver's memory and to the host as REC_BUFFER_PATCH. (The cloth simulation stream COLOR1 lives in
// two 12 MB dynamic ring buffers; a frame writes a few KB of it.)
static bool LiveWatchMap(BufInfo& b, void* driverPtr) {
    if (b.desc.Usage != D3D11_USAGE_DYNAMIC || !(b.desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER))) return false;
    if (!b.ww) b.ww = (uint8_t*)VirtualAlloc(nullptr, b.desc.ByteWidth, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!b.ww) return false;
    b.mapped = driverPtr;
    return true;
}
static void LiveWatchUnmap(BufInfo& b) {
    static std::vector<void*> addrs;
    size_t pages = ((size_t)b.desc.ByteWidth + 4095) / 4096; addrs.resize(pages);
    ULONG_PTR n = pages; ULONG gran = 4096;
    // The draws after this Unmap reference version + 1 (CapOnUnmap increments it next). WRITE_DISCARD: that version holds
    // only what was written now (the game maps the cloth rings with DISCARD several times a frame, always from offset 0).
    uint32_t ver = (uint32_t)b.version + 1, flags = b.mapType == D3D11_MAP_WRITE_DISCARD ? PATCH_DISCARD : 0;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, b.ww, b.desc.ByteWidth, addrs.data(), &n, &gran) != 0) {   // should not happen: copy all
        memcpy(b.mapped, b.ww, b.desc.ByteWidth); LiveBufferPatch(b, 0, b.desc.ByteWidth, b.ww, ver, flags); b.mapped = nullptr; return;
    }
    if (g_frame == g_cfg.liveDebugFrame) Log("dbg Unmap buf %d: %lu dirty pages", b.id, (unsigned long)n);
    for (ULONG_PTR i = 0; i < n;) {   // coalesce runs of consecutive pages
        size_t off = (uint8_t*)addrs[i] - b.ww, end = off + gran;
        ULONG_PTR j = i + 1;
        while (j < n && (size_t)((uint8_t*)addrs[j] - b.ww) == end) { end += gran; j++; }
        if (end > b.desc.ByteWidth) end = b.desc.ByteWidth;
        memcpy((uint8_t*)b.mapped + off, b.ww + off, end - off);
        LiveBufferPatch(b, (UINT)off, (UINT)(end - off), b.ww + off, ver, flags);
        if (g_frame == g_cfg.liveDebugFrame) Log("dbg    patch buf %d off %zu size %zu", b.id, off, end - off);
        g_livePatchBytes += end - off;
        i = j;
    }
    b.mapped = nullptr;
}
