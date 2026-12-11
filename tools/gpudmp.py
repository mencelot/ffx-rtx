"""Decode an Aftermath GPU crash dump (host/*.nv-gpudmp) to JSON with the runtime's own GFSDK_Aftermath_Lib.x64.dll (no Nsight needed).
   python gpudmp.py <runtime dir with the dll> <dump.nv-gpudmp> <shaderDebugInfo dir> <out.json>
Shows the page fault address, the Remix pass markers and which shader (ray tracing / internal traversal) faulted."""
import ctypes, sys, os, glob, json
from ctypes import c_uint32, c_uint64, c_void_p, c_char_p, POINTER, byref, CFUNCTYPE, Structure
sdk, dump, dbgdir, out = sys.argv[1:5]
dll = ctypes.CDLL(os.path.join(sdk, "GFSDK_Aftermath_Lib.x64.dll"))
API = 0x21B
class Ident(Structure): _fields_ = [("id", c_uint64 * 2)]
data = open(dump, "rb").read()
dec = c_void_p()
r = dll.GFSDK_Aftermath_GpuCrashDump_CreateDecoder(API, data, len(data), byref(dec))
print("CreateDecoder", hex(r & 0xffffffff))
dbg = {}
for f in glob.glob(os.path.join(dbgdir, "*.nvdbg")):
    b = open(f, "rb").read(); i = Ident()
    rr = dll.GFSDK_Aftermath_GetShaderDebugInfoIdentifier(API, b, len(b), byref(i))
    dbg[(i.id[0], i.id[1])] = b; print("nvdbg", os.path.basename(f), hex(rr & 0xffffffff), hex(i.id[0]), hex(i.id[1]))
SETDATA = CFUNCTYPE(None, c_void_p, c_uint32)
DBGCB = CFUNCTYPE(None, POINTER(Ident), SETDATA, c_void_p)
ANYCB = CFUNCTYPE(None, c_void_p, SETDATA, c_void_p)
asked = []
def dbgcb(pid, setdata, ud):
    k = (pid.contents.id[0], pid.contents.id[1]); asked.append(("dbg", hex(k[0]), hex(k[1])))
    if k in dbg: setdata(dbg[k], len(dbg[k]))
def nocb(p, setdata, ud): asked.append(("other",))
c1, c2, c3 = DBGCB(dbgcb), ANYCB(nocb), ANYCB(nocb)
size = c_uint32()
dll.GFSDK_Aftermath_GpuCrashDump_GenerateJSON.argtypes = [c_void_p, c_uint32, c_uint32, DBGCB, ANYCB, ANYCB, c_void_p, POINTER(c_uint32)]
r = dll.GFSDK_Aftermath_GpuCrashDump_GenerateJSON(dec, 0x3FFF, 0, c1, c2, c3, None, byref(size))
print("GenerateJSON", hex(r & 0xffffffff), size.value, "callbacks", asked)
buf = ctypes.create_string_buffer(size.value)
dll.GFSDK_Aftermath_GpuCrashDump_GetJSON.argtypes = [c_void_p, c_uint32, c_char_p]
r = dll.GFSDK_Aftermath_GpuCrashDump_GetJSON(dec, size.value, buf)
print("GetJSON", hex(r & 0xffffffff))
open(out, "wb").write(buf.value)
