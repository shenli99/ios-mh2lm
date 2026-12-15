// tri_olddb_vs_air: hakios::metal::Stage fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/render.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tri_olddb_vs_air_words[] = {
    0x20020000, 0x46d80800, 0x00000000, 0x00000200,
    0x0061b000, 0xc0260201, 0x00000000, 0x13000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr Stage tri_olddb_vs_air = {
    /* .k = */ {
        /* .words = */ tri_olddb_vs_air_words,
        /* .numWords = */ 32,
        /* .instrlen = */ 1,
        /* .constlen = */ 8,
        /* .maxReg = */ 1,
        /* .maxHalfReg = */ -1,
        /* .doubleThreadsize = */ false,
        /* .mergedRegs = */ true,
        /* .earlyPreamble = */ false,
        /* .branchstackHw = */ 0,
        /* .sharedSize = */ 0,
        /* .pvtmemSize = */ 0,
        /* .pvtmemPerWave = */ false,
        /* .localSize = */ {0, 0, 0},
        /* .localSizeVariable = */ false,
        /* .localIdRegid = */ 0xfc,
        /* .workGroupIdRegid = */ 0xfc,
        /* .immediates = */ nullptr,
        /* .numImmediates = */ 0,
        /* .immediatesOffsetVec4 = */ 1,
        /* .driverParamsOffsetVec4 = */ -1,
        /* .numUbos = */ 0,
        /* .numSsbos = */ 2,
        /* .numIbos = */ 2,
        /* .numSamp = */ 0,
        /* .uboRanges = */ {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}},
        /* .numUboRanges = */ 0,
        /* .numBufs = */ 0,
        /* .bufs = */ {{0, 0xff}, {0, 0xff}, {0, 0xff}, {0, 0xff}},
        /* .numwgConstRegid = */ 0xff,
        /* .constantDataOffset = */ 0,
        /* .constantDataSize = */ 0,
        /* .name = */ "tri_olddb_vs_air",
        /* .source = */ R"ir3(; tri_olddb_vs, a vertex function in the shape of AIR 2.3 (Metal 2.3, iOS 14): its buffer's metadata carries no
; air.address_space, which later AIR writes on every buffer. The LLVM IR a Metal compiler of that version would emit for
;
;     vertex float4 tri_olddb_vs(uint vid [[vertex_id]], device float4 *at [[buffer(1)]]) { return at[vid]; }
;
; The address space is then the pointer's own (addrspace(1), a device buffer). tri_oldcb_vs and tri_olddb_vs differ
; in nothing else, so a front end that took one kind for every buffer without the key gets one of the two wrong.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "tri_olddb_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios14.0.0"

define <{ <4 x float> }> @tri_olddb_vs(i32 %vid, ptr addrspace(1) %at) local_unnamed_addr {
  %i = zext i32 %vid to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %at, i64 %i
  %v = load <4 x float>, ptr addrspace(1) %p, align 16
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %v, 0
  ret <{ <4 x float> }> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 3, i32 0}
!1 = !{!"Metal", i32 2, i32 3, i32 0}
!2 = !{ptr @tri_olddb_vs, !3, !5}
!3 = !{!4}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
)ir3",
        /* .textures = */ {
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
            {0, 0, 0, 0, 0, 0, 0, 0, 0},
        },
        /* .numTextureSlots = */ 0,
        /* .samplerMask = */ 0x0,
        /* .constantDataUbo = */ 0,
    },
    /* .kind = */ 0,
    /* .pad0 = */ {0, 0, 0},
    /* .inputs = */ {
        {9, 0x00, 0x1, 0, 1, 0, 0, 0},
    },
    /* .numInputs = */ 1,
    /* .outputs = */ {
        {0, 0x01, 0, 0},
    },
    /* .numOutputs = */ 1,
    /* .numAttributes = */ 0,
    /* .vertexIdRegid = */ 0x00,
    /* .instanceIdRegid = */ 0xfc,
    /* .positionRegid = */ 0x01,
    /* .pointSizeRegid = */ 0xfc,
    /* .clipMask = */ 0x0, /* .cullMask = */ 0x0, /* .writesLayer = */ 0, /* .writesViewport = */ 0,
    /* .totalIn = */ 1,
    /* .fragCoordRegid = */ 0xfc,
    /* .fragcoordCompmask = */ 0x0,
    /* .pad1 = */ {0, 0, 0},
    /* .ijRegid = */ {0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .faceRegid = */ 0xfc,
    /* .sampleIdRegid = */ 0xfc, /* .sampleMaskInRegid = */ 0xfc,
    /* .colorRegid = */ {0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .colorHalf = */ {0, 0, 0, 0, 0, 0, 0, 0},
    /* .numColorOutputs = */ 0,
    /* .depthRegid = */ 0xfc, /* .sampleMaskRegid = */ 0xfc, /* .stencilRefRegid = */ 0xfc,
    /* .writesPos = */ 1, /* .writesSmask = */ 0, /* .writesStencilref = */ 0, /* .dualSrcBlend = */ 0,
    /* .hasKill = */ 0, /* .perSamp = */ 0, /* .readsPrimid = */ 0, /* .fbRead = */ 0,
    /* .needPixlod = */ 0, /* .needFullQuad = */ 0,
    /* .pad2 = */ {0, 0},
    /* .numSamplerPrefetch = */ 0,
    /* .prefetch = */ {
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
    },
    /* .prefetchEndOfQuad = */ 0,
    /* .pad3 = */ {0, 0, 0},
};

} // namespace hakios::metal::kernels
