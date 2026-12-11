"""PE header / import / embedded-shader summary for game executables. Needs `pip install pefile`."""
import sys, os, re, struct, datetime, collections
import pefile

GFX_HINTS = ("d3d", "dxgi", "opengl", "vulkan", "ddraw", "d3dx", "d3dcompiler")

def analyze(path):
    print("=" * 80)
    print(os.path.basename(path), f"({os.path.getsize(path):,} bytes)")
    pe = pefile.PE(path, fast_load=False)
    m = pe.FILE_HEADER.Machine
    arch = {0x14c: "x86 (32-bit)", 0x8664: "x64 (64-bit)"}.get(m, hex(m))
    ts = datetime.datetime.fromtimestamp(pe.FILE_HEADER.TimeDateStamp, datetime.timezone.utc)
    chars = pe.FILE_HEADER.Characteristics
    dllch = pe.OPTIONAL_HEADER.DllCharacteristics
    print(f"  arch: {arch} | linked: {ts:%Y-%m-%d} | LAA: {bool(chars & 0x20)} | ASLR: {bool(dllch & 0x40)} | subsystem: {pe.OPTIONAL_HEADER.Subsystem}")
    print(f"  ImageBase: {hex(pe.OPTIONAL_HEADER.ImageBase)}  EntryPoint RVA: {hex(pe.OPTIONAL_HEADER.AddressOfEntryPoint)}")
    print("  sections:", ", ".join(f"{s.Name.rstrip(b'\\0').decode(errors='replace')}({s.Misc_VirtualSize:,})" for s in pe.sections))
    if hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
        dlls = []
        for e in pe.DIRECTORY_ENTRY_IMPORT:
            name = e.dll.decode(errors="replace")
            funcs = [i.name.decode(errors="replace") if i.name else f"ord{i.ordinal}" for i in e.imports]
            dlls.append(name)
            if any(h in name.lower() for h in GFX_HINTS):
                print(f"  GFX IMPORT {name}: {', '.join(funcs)}")
        print("  imports:", ", ".join(dlls))
    if hasattr(pe, "DIRECTORY_ENTRY_DELAY_IMPORT"):
        for e in pe.DIRECTORY_ENTRY_DELAY_IMPORT:
            print("  delay-import:", e.dll.decode(errors="replace"))
    # version info
    try:
        for fi in pe.FileInfo:
            for st in fi:
                if hasattr(st, "StringTable"):
                    for tbl in st.StringTable:
                        for k, v in tbl.entries.items():
                            if k in (b"FileDescription", b"FileVersion", b"ProductName", b"CompanyName", b"OriginalFilename"):
                                print(f"  {k.decode()}: {v.decode(errors='replace')}")
    except Exception:
        pass
    data = open(path, "rb").read()
    # D3D9 shader bytecode version tokens (vs_x_y = 0xFFFEyyxx? actually 0xFFFE0000|major<<8|minor)
    counts = collections.Counter()
    for kind, hi in (("vs", 0xFFFE), ("ps", 0xFFFF)):
        for major in (1, 2, 3):
            for minor in (0, 1, 2, 3, 4):
                tok = struct.pack("<I", (hi << 16) | (major << 8) | minor)
                n = data.count(tok)
                if n:
                    counts[f"{kind}_{major}_{minor}"] = n
    print("  D3D9 shader version tokens:", dict(counts) or "none")
    print("  DXBC (D3D10/11 shader blobs):", data.count(b"DXBC"))
    # interesting strings
    pats = [rb"d3d9[\w.]*", rb"d3d11[\w.]*", rb"dxgi[\w.]*", rb"d3dx9_\d+", rb"D3DCompiler_\d+", rb"Direct3DCreate9\w*",
            rb"D3D11CreateDevice\w*", rb"SetTransform", rb"SetVertexShaderConstantF", rb"\.fx\b", rb"\.hlsl", rb"\.cso",
            rb"[vp]s_[1-5]_[0-9x]", rb"Shader[A-Za-z]{2,30}"]
    found = collections.Counter()
    for p in pats:
        for mt in re.finditer(p, data, re.I):
            s = mt.group(0).decode(errors="replace")
            if len(s) < 60:
                found[s] += 1
    print("  notable strings:", ", ".join(f"{k}x{v}" if v > 1 else k for k, v in found.most_common(60)))
    pe.close()

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import paths
# usage: pe_recon.py [exe/dll ...]   (default: FFX.exe)
for p in sys.argv[1:] or [str(paths.FFX_EXE)]:
    try:
        analyze(p)
    except Exception as ex:
        print(p, "ERROR", ex)
