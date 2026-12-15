// tri_fb_fs_air: hakios::metal::Stage fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/render.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tri_fb_fs_air_words[] = {
    0x00000000, 0x200c4900, 0x00000000, 0x204cc004,
    0x3f800000, 0x204cc00b, 0x10000000, 0x40700900,
    0x00000000, 0x00000100, 0x00000000, 0x20054905,
    0x00000000, 0x00000500, 0x0000080b, 0xa0401707,
    0x00000007, 0x300cc00a, 0x00000000, 0x03000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr uint32_t tri_fb_fs_air_immediates[] = {
    0x3d800000,
};

constexpr Stage tri_fb_fs_air = {
    /* .k = */ {
        /* .words = */ tri_fb_fs_air_words,
        /* .numWords = */ 32,
        /* .instrlen = */ 1,
        /* .constlen = */ 4,
        /* .maxReg = */ 2,
        /* .maxHalfReg = */ -1,
        /* .doubleThreadsize = */ true,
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
        /* .immediates = */ tri_fb_fs_air_immediates,
        /* .numImmediates = */ 1,
        /* .immediatesOffsetVec4 = */ 0,
        /* .driverParamsOffsetVec4 = */ -1,
        /* .numUbos = */ 0,
        /* .numSsbos = */ 0,
        /* .numIbos = */ 0,
        /* .numSamp = */ 1,
        /* .uboRanges = */ {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}},
        /* .numUboRanges = */ 0,
        /* .numBufs = */ 0,
        /* .bufs = */ {{0, 0xff}, {0, 0xff}, {0, 0xff}, {0, 0xff}},
        /* .numwgConstRegid = */ 0xff,
        /* .constantDataOffset = */ 0,
        /* .constantDataSize = */ 0,
        /* .name = */ "tri_fb_fs_air",
        /* .source = */ R"ir3(; tri_fb_fs, a fragment function that reads its own colour target (framebuffer
; fetch): the LLVM IR a Metal compiler would emit for
;
;     fragment float4 tri_fb_fs(float4 c [[color(0)]])
;     {
;       return float4(c.g, c.b, c.r, 1);   // [[color(0)]]
;     }
;
; which is the shape of QuartzCore's luma_boost_lph (a layer re-coloured in place
; from what is under it), the pipeline CoreAnimation's window server exits on when
; it cannot be made. Paired with tri_flat_vs. Over a target cleared to 40 80 bf ff
; one draw leaves 80 bf 40 ff, and a second draw in the same pass bf 40 80 ff: the
; second must read what the first wrote, not the clear colour a stale cache would
; still hold, and a fetch that read nothing would give 00 00 00 ff.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the
; metadata (an air.render_target among the fragment inputs) is Apple's convention.

source_filename = "tri_fb_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @tri_fb_fs(<4 x float> %c) local_unnamed_addr {
  %v = shufflevector <4 x float> %c, <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <4 x i32> <i32 1, i32 2, i32 0, i32 7>
  ret <4 x float> %v
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_fb_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
)ir3",
        /* .textures = */ {
            {1, 2, 0, 0, 0, 1, 0, 0, 1},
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
        /* .numTextureSlots = */ 1,
        /* .samplerMask = */ 0x0,
        /* .constantDataUbo = */ 0,
    },
    /* .kind = */ 1,
    /* .pad0 = */ {0, 0, 0},
    /* .inputs = */ {
        {0, 0xfc, 0x0, 0, 0, 0, 0, 0},
        {56, 0xfc, 0x3, 0, 1, 0, 0, 0},
        {19, 0x00, 0xf, 0, 1, 0, 0, 0},
    },
    /* .numInputs = */ 3,
    /* .outputs = */ {
        {4, 0x08, 0, 0},
    },
    /* .numOutputs = */ 1,
    /* .numAttributes = */ 0,
    /* .vertexIdRegid = */ 0xfc,
    /* .instanceIdRegid = */ 0xfc,
    /* .positionRegid = */ 0xfc,
    /* .pointSizeRegid = */ 0xfc,
    /* .clipMask = */ 0x0, /* .cullMask = */ 0x0, /* .writesLayer = */ 0, /* .writesViewport = */ 0,
    /* .totalIn = */ 0,
    /* .fragCoordRegid = */ 0x00,
    /* .fragcoordCompmask = */ 0x3,
    /* .pad1 = */ {0, 0, 0},
    /* .ijRegid = */ {0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .faceRegid = */ 0xfc,
    /* .sampleIdRegid = */ 0xfc, /* .sampleMaskInRegid = */ 0xfc,
    /* .colorRegid = */ {0x08, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .colorHalf = */ {0, 0, 0, 0, 0, 0, 0, 0},
    /* .numColorOutputs = */ 1,
    /* .depthRegid = */ 0xfc, /* .sampleMaskRegid = */ 0xfc, /* .stencilRefRegid = */ 0xfc,
    /* .writesPos = */ 0, /* .writesSmask = */ 0, /* .writesStencilref = */ 0, /* .dualSrcBlend = */ 0,
    /* .hasKill = */ 0, /* .perSamp = */ 0, /* .readsPrimid = */ 0, /* .fbRead = */ 1,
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
