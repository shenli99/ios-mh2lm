// tri_nullfb_fs_air: hakios::metal::Stage fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/render.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tri_nullfb_fs_air_words[] = {
    0x00000015, 0x03820000, 0x00000014, 0x02820000,
    0x00000000, 0x20488008, 0x00000000, 0x20488009,
    0x00000000, 0x2048800a, 0x00000000, 0x2048800b,
    0x00000000, 0x2048800c, 0x00000000, 0x2048800d,
    0x00000000, 0x2048800e, 0x00000000, 0x2048800f,
    0x00000000, 0x00000500, 0x1e000010, 0xa1801f08,
    0x1c000010, 0xa1801f0c, 0x04800010, 0xd7060000,
    0x000b2802, 0x4010100b, 0x04800018, 0xc7060004,
    0x00000000, 0x00000200, 0x000f000b, 0x4018080b,
    0x00000000, 0x00000200, 0x01800016, 0xc7060008,
    0x00000000, 0x14021000, 0x00000000, 0x280c4900,
    0x00000000, 0x204cc010, 0x00000008, 0x202cc004,
    0x10100000, 0x40700900, 0x00000000, 0x00000100,
    0x00000000, 0x20054911, 0x00000000, 0x00000500,
    0x00002023, 0xa0401713, 0x10020013, 0x50100013,
    0x10000014, 0x40180914, 0x00000000, 0x00000000,
    0x10060013, 0x40100003, 0x10040014, 0x40180901,
    0x00000000, 0x03000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr uint32_t tri_nullfb_fs_air_immediates[] = {
    0x3d800000,
};

constexpr Stage tri_nullfb_fs_air = {
    /* .k = */ {
        /* .words = */ tri_nullfb_fs_air_words,
        /* .numWords = */ 96,
        /* .instrlen = */ 3,
        /* .constlen = */ 8,
        /* .maxReg = */ 5,
        /* .maxHalfReg = */ -1,
        /* .doubleThreadsize = */ true,
        /* .mergedRegs = */ true,
        /* .earlyPreamble = */ false,
        /* .branchstackHw = */ 1,
        /* .sharedSize = */ 0,
        /* .pvtmemSize = */ 0,
        /* .pvtmemPerWave = */ false,
        /* .localSize = */ {0, 0, 0},
        /* .localSizeVariable = */ false,
        /* .localIdRegid = */ 0xfc,
        /* .workGroupIdRegid = */ 0xfc,
        /* .immediates = */ tri_nullfb_fs_air_immediates,
        /* .numImmediates = */ 1,
        /* .immediatesOffsetVec4 = */ 4,
        /* .driverParamsOffsetVec4 = */ -1,
        /* .numUbos = */ 0,
        /* .numSsbos = */ 0,
        /* .numIbos = */ 0,
        /* .numSamp = */ 16,
        /* .uboRanges = */ {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}},
        /* .numUboRanges = */ 0,
        /* .numBufs = */ 0,
        /* .bufs = */ {{0, 0xff}, {0, 0xff}, {0, 0xff}, {0, 0xff}},
        /* .numwgConstRegid = */ 0xff,
        /* .constantDataOffset = */ 0,
        /* .constantDataSize = */ 0,
        /* .name = */ "tri_nullfb_fs_air",
        /* .source = */ R"ir3(; tri_nullfb_fs, a fragment function that both samples the front end's null texture and reads its render target: the
; shape of CoreAnimation's fixed_frag_lph_cpf, written as the LLVM IR a Metal compiler would emit for
;
;     fragment float4 tri_nullfb_fs(float4 c [[color(0)]], texture2d<float> t [[texture(14)]], sampler s [[sampler(0)]])
;     {
;       float4 z = texture2d<float>().sample(s, float2(0));   // the null texture: zeros
;       return float4(c.g, c.b, c.r, 1) + z + t.sample(s, float2(0));
;     }
;
; A texture is sampled at slot 14, as CoreAnimation's reach that high, and the null texture's slot is the front end's
; next to it (15); the framebuffer read needs a slot of its own too. It used to be "one past the highest sampled
; slot" -- 16 here, past the table -- and is now the lowest free one.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "tri_nullfb_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare ptr addrspace(1) @air.get_null_texture_2d()
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @tri_nullfb_fs(<4 x float> %c, ptr addrspace(1) %t, ptr addrspace(2) %s) local_unnamed_addr {
  %t2 = tail call ptr addrspace(1) @air.get_null_texture_2d()
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t2, ptr addrspace(2) %s, <2 x float> zeroinitializer, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %z = extractvalue { <4 x float>, i8 } %r, 0
  %v = shufflevector <4 x float> %c, <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, <4 x i32> <i32 1, i32 2, i32 0, i32 7>
  %r15 = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> zeroinitializer, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %s15 = extractvalue { <4 x float>, i8 } %r15, 0
  %o0 = fadd <4 x float> %v, %z
  %o = fadd <4 x float> %o0, %s15
  ret <4 x float> %o
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_nullfb_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !8, !7}
!6 = !{i32 0, !"air.render_target", i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"c"}
!8 = !{i32 1, !"air.texture", !"air.location_index", i32 14, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"t"}
!7 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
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
            {1, 2, 0, 0, 0, 1, 0, 0, 0},
            {1, 2, 0, 0, 0, 1, 0, 1, 0},
        },
        /* .numTextureSlots = */ 16,
        /* .samplerMask = */ 0x1,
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
        {4, 0x01, 0, 0},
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
    /* .colorRegid = */ {0x01, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc},
    /* .colorHalf = */ {0, 0, 0, 0, 0, 0, 0, 0},
    /* .numColorOutputs = */ 1,
    /* .depthRegid = */ 0xfc, /* .sampleMaskRegid = */ 0xfc, /* .stencilRefRegid = */ 0xfc,
    /* .writesPos = */ 0, /* .writesSmask = */ 0, /* .writesStencilref = */ 0, /* .dualSrcBlend = */ 0,
    /* .hasKill = */ 0, /* .perSamp = */ 0, /* .readsPrimid = */ 0, /* .fbRead = */ 1,
    /* .needPixlod = */ 1, /* .needFullQuad = */ 1,
    /* .pad2 = */ {0, 0},
    /* .numSamplerPrefetch = */ 0,
    /* .prefetch = */ {
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
        {0x00, 0, 0, 0x00, 0x0, 0, 0, 0},
    },
    /* .prefetchEndOfQuad = */ 1,
    /* .pad3 = */ {0, 0, 0},
};

} // namespace hakios::metal::kernels
