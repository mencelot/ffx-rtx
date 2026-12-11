// ffxc.h -- record format shared by the 32-bit hook (writer) and the 64-bit host (reader).
// Used for capture files (runs\capture-NNNNN.ffxc) and, unchanged, for the live shared-memory stream.
//
//   file header : u32 'FFXC', u32 version (3: 16 shader offsets; 2: 8 vertex-buffer slots), u32 frame, u32 backbufferW, u32 backbufferH
//   records     : u32 type, u32 payloadSize, payload
//     REC_SHADER  u32 id, u32 isPS, u64 hash, i32 off[16] (see ShaderOff), u32 len + inputs, u32 len + binds
//                 (version 2 had i32 off[8]:
//                 u32 len + inputs, u32 len + binds
//     REC_LAYOUT  u32 id, u32 n, n x LayoutElem
//     REC_BUFFER  u32 id, u32 version, u32 bindFlags, u32 usage, u32 byteWidth, u32 dataSize, data
//     REC_TEXTURE u32 id, w, h, mips, arraySize, fmt, bindFlags, miscFlags, nsub, nsub x {u32 w, h, rowBytes, rows, size}, data
//     REC_DRAW    CapDrawRec, vsCb bytes (vsCbSize), psCb bytes (psCbSize)
//     REC_FRAME_END u32 frame, u32 draws
#pragma once
#include <cstdint>

enum : uint32_t { REC_SHADER = 1, REC_LAYOUT = 2, REC_BUFFER = 3, REC_TEXTURE = 4, REC_DRAW = 5, REC_FRAME_END = 6,
                  REC_BUFFER_PATCH = 7,   // live: u32 id, u32 version, u32 offset, u32 size, u32 flags, data. Dynamic VB/IB: the bytes a
                                          // Map wrote, tagged with the version the following draws reference; flags & PATCH_DISCARD:
                                          // the version starts empty (MAP_WRITE_DISCARD), else it inherits the previous version.
                  REC_HELLO = 8,          // live: u32 version (4: the stream carries REC_UI), u32 pid, u32 backbufferW, u32 backbufferH (0 0 until known; sent again at the first Present)
                  REC_UI = 9 };           // live: u32 frame, u32 w, u32 h, u32 flags, then w * h * 4 bytes (rows top to bottom,
                                          // premultiplied colour + alpha) unless UI_SAME / UI_EMPTY: the game's 2D layer of the
                                          // frame (its backbuffer with the 3D draws left out), sent before REC_FRAME_END
// REC_FRAME_END payload: u32 frame, u32 draws [, live: f32 fadeK, f32 fadeC[3]]: the game's screenfade.fx quads of the frame
// composed: shown = scene * fadeK + fadeC (fadeK = 1, fadeC = 0: no fade)        // live: u32 version, u32 pid (first record on the pipe)
enum : uint32_t { PATCH_DISCARD = 1 };
enum : uint32_t { UI_BGRA = 1, UI_SAME = 2, UI_EMPTY = 4 };   // REC_UI flags: byte order B G R A (else R G B A); same pixels as the
                                                              // previous frame (no data); fully transparent (no data)
static const char* const FFXRTX_PIPE = "\\\\.\\pipe\\ffxrtx";
static const uint32_t FFXC_MAGIC = 0x43584646;   // 'FFXC'

// REC_SHADER offsets into $Globals (-1 = absent)
enum ShaderOff { SO_CBSIZE, SO_SCENE, SO_WORLD, SO_WORLDVIEW, SO_WVP, SO_VIEWPROJ, SO_BONES, SO_BONESSIZE,
                 SO_CLOTHWORLD, SO_LGTMATVEC, SO_LGTMATCLR, SO_ALPHATHRESHOLD, SO_COUNT = 16 };
#pragma pack(push, 4)
struct LayoutElem { char sem[32]; uint32_t semIdx, fmt, slot, off, inst; };

struct CapDrawRec {
    uint32_t kind, count, start; int32_t base; uint32_t inst, topo;      // kind: 0 DrawIndexed, 1 Draw, 2 DrawIndexedInstanced, 3 DrawInstanced
    uint32_t layoutId, vsId, psId, seq;
    uint64_t vsHash, psHash;
    uint32_t vb[8], vbVer[8], stride[8], vbOff[8];
    uint32_t ib, ibVer, ibFmt, ibOff;
    uint32_t srv[8];
    uint32_t rtTex, rtW, rtH, rtFmt, hasDsv, rtCount;
    uint32_t blendEnable, srcBlend, destBlend, blendOp, srcBlendA, destBlendA, writeMask, alphaToCoverage;
    uint32_t depthEnable, depthWrite, depthFunc, stencilEnable;
    uint32_t cull, frontCCW, fill, scissor;
    float vp[6];
    uint32_t vsCbSize, psCbSize;
};
#pragma pack(pop)
static_assert(sizeof(CapDrawRec) == 352, "CapDrawRec layout");
static_assert(sizeof(LayoutElem) == 52, "LayoutElem layout");
