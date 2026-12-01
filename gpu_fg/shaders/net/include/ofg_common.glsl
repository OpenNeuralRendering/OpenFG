// SPDX-License-Identifier: GPL-3.0-or-later
// Shared declarations of the OpenFG kernels. Buffers by device address from the push constants (as in OpenRR,
// OpenNR-Denoiser gpu/shaders/include/onr_common.glsl, commit 3d36ea5). Every f16 operation the reference rounds is
// `precise` (no fma contraction, no reassociation).
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#extension GL_EXT_shader_16bit_storage : require
#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require

layout(buffer_reference, scalar, buffer_reference_align = 2) buffer F16Buf { float16_t v[]; };

// LeakyReLU 0.01 as the DLL: max(x, f16(0.01) * x) in f16. The slope as bits: glslang folds float16_t(0.01)
// toward zero (0x211e), the DLL's cvt.rn gives 0x211f.
float16_t leaky(float16_t x) {
    precise float16_t a = uint16BitsToFloat16(uint16_t(0x211f)) * x;
    return max(x, a);
}

// conv epilogue: 0 linear, 1 leaky, 2 leaky + clamp [-6, 6] (DL2 custom_*), 3 clamp only
float16_t act(float16_t v, int mode) {
    if (mode == 1 || mode == 2) v = leaky(v);
    if (mode >= 2) v = clamp(v, float16_t(-6.0), float16_t(6.0));
    return v;
}
