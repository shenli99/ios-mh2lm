// tex_sample_wide_air: hakios::metal::Kernel fixture, generated for Adreno 640 (chip id 0x06040001, a6xx_gen2).
// SPDX-License-Identifier: MIT
#pragma once

#include "hakios-metal/kernel.hpp"

namespace hakios::metal::kernels {

constexpr uint32_t tex_sample_wide_air_words[] = {
    0x00000013, 0x03820000, 0x00000012, 0x02820000,
    0x00000008, 0x20244903, 0x00000000, 0x20244905,
    0x00031000, 0x46500007, 0x00041001, 0x46500008,
    0x00071000, 0x61818003, 0x00081001, 0x61820004,
    0x00031008, 0x61828009, 0x00049009, 0x61830006,
    0x00000009, 0x208c400c, 0x00000006, 0x208c4006,
    0x00000000, 0x00000400, 0x0000000c, 0x8010000a,
    0x00000000, 0x00000000, 0x00000006, 0x8010000b,
    0x00000000, 0x00001000, 0x03800012, 0xc7060010,
    0x00000000, 0x14021000, 0x00000004, 0x2824490d,
    0x00000008, 0x2024490f, 0x000d00c0, 0x4218090d,
    0x00000000, 0x204cc011, 0x00000010, 0x20244012,
    0x1008000d, 0x46500013, 0x1009000e, 0x46500014,
    0x0013000d, 0x6187800f, 0x0014000e, 0x61880010,
    0x000f1008, 0x6186800d, 0x00109009, 0x6187000e,
    0x0000000d, 0x4210000d, 0x0001000e, 0x4218000e,
    0x0000000d, 0x208c4015, 0x0000000e, 0x208c4018,
    0x1010000e, 0x4650081f, 0x28010015, 0x40100015,
    0x28010018, 0x40100018, 0x001f000e, 0x61890812,
    0x10110015, 0x40700015, 0x10120018, 0x40700018,
    0x00121010, 0x6187080e, 0x10200015, 0x40700016,
    0x10200018, 0x40700017, 0x000d000e, 0x4210080e,
    0x10210016, 0x40100919, 0x2002000e, 0x46d8080e,
    0x00000000, 0x00000100, 0x00002233, 0xa1401f1b,
    0x00000000, 0x00000000, 0x0e677000, 0xd026001b,
    0x00000000, 0x03000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
};

constexpr uint32_t tex_sample_wide_air_immediates[] = {
    0x40400000, 0xbf800000,
};

constexpr Kernel tex_sample_wide_air = {
    /* .words = */ tex_sample_wide_air_words,
    /* .numWords = */ 128,
    /* .instrlen = */ 4,
    /* .constlen = */ 12,
    /* .maxReg = */ 7,
    /* .maxHalfReg = */ -1,
    /* .doubleThreadsize = */ false,
    /* .mergedRegs = */ true,
    /* .earlyPreamble = */ false,
    /* .branchstackHw = */ 1,
    /* .sharedSize = */ 0,
    /* .pvtmemSize = */ 0,
    /* .pvtmemPerWave = */ true,
    /* .localSize = */ {0, 0, 0},
    /* .localSizeVariable = */ true,
    /* .localIdRegid = */ 0x00,
    /* .workGroupIdRegid = */ 0xc0,
    /* .immediates = */ tex_sample_wide_air_immediates,
    /* .numImmediates = */ 2,
    /* .immediatesOffsetVec4 = */ 8,
    /* .driverParamsOffsetVec4 = */ 0,
    /* .numUbos = */ 0,
    /* .numSsbos = */ 1,
    /* .numIbos = */ 1,
    /* .numSamp = */ 1,
    /* .uboRanges = */ {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}},
    /* .numUboRanges = */ 0,
    /* .numBufs = */ 0,
    /* .bufs = */ {{0, 0xff}, {0, 0xff}, {0, 0xff}, {0, 0xff}},
    /* .numwgConstRegid = */ 0xff,
    /* .constantDataOffset = */ 0,
    /* .constantDataSize = */ 0,
    /* .name = */ "tex_sample_wide_air",
    /* .source = */ R"ir3(; tex_sample_wide, the AIR side: tex_sample_gid with the coordinate spread over
; [-1, 2] on each axis, as the LLVM IR a Metal compiler would emit for
;     kernel void tex_sample_wide(texture2d<float, access::sample> in [[texture(0)]],
;                                 sampler s                           [[sampler(0)]],
;                                 device float4 *out                  [[buffer(0)]],
;                                 uint2 gid                           [[thread_position_in_grid]],
;                                 uint2 grid                          [[threads_per_grid]])
;     {
;       out[gid.y * grid.x + gid.x] = in.sample(s, (float2(gid) + 0.5) / float2(grid) * 3.0 - 1.0);
;     }
; Hand-written, ours, MIT: only the SHAPE of the metadata and of the intrinsic
; signature is Apple's convention.
;
; Why it exists: two thirds of these coordinates are outside the texture, which
; is where a sampler's address mode and border colour decide the texel -- the
; probe holds each mode against its own rule and against the others'.
source_filename = "tex_sample_wide"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define void @tex_sample_wide(ptr addrspace(1) %in, ptr addrspace(2) %s, ptr addrspace(1) %out, <2 x i32> %gid, <2 x i32> %grid) local_unnamed_addr {
  %gf = uitofp <2 x i32> %gid to <2 x float>
  %gc = fadd <2 x float> %gf, <float 5.000000e-01, float 5.000000e-01>
  %nf = uitofp <2 x i32> %grid to <2 x float>
  %c0 = fdiv <2 x float> %gc, %nf
  %c3 = fmul <2 x float> %c0, <float 3.000000e+00, float 3.000000e+00>
  %c = fsub <2 x float> %c3, <float 1.000000e+00, float 1.000000e+00>
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %in, ptr addrspace(2) %s, <2 x float> %c, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %v = extractvalue { <4 x float>, i8 } %r, 0
  %gx = extractelement <2 x i32> %gid, i32 0
  %gy = extractelement <2 x i32> %gid, i32 1
  %nx = extractelement <2 x i32> %grid, i32 0
  %row = mul i32 %gy, %nx
  %idx = add i32 %row, %gx
  %t = zext i32 %idx to i64
  %po = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %t
  store <4 x float> %v, ptr addrspace(1) %po, align 16
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tex_sample_wide, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!9 = !{i32 4, !"air.threads_per_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"grid"}
)ir3",
    /* .textures = */ {
        {1, 2, 0, 0, 0, 1, 0, 0, 0},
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
    /* .samplerMask = */ 0x1,
    /* .constantDataUbo = */ 0,
};

} // namespace hakios::metal::kernels
