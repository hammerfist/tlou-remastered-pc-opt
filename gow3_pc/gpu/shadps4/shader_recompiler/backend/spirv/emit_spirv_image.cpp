// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdlib>
#include <optional>
#include <boost/container/static_vector.hpp>
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/ir/microinstruction.h"
#include "shader_recompiler/ir/passes/ir_passes.h"

namespace Shader::Backend::SPIRV {

struct ImageOperands {
    void Add(spv::ImageOperandsMask new_mask, Id value) {
        if (!Sirit::ValidId(value)) {
            return;
        }
        mask = static_cast<spv::ImageOperandsMask>(static_cast<u32>(mask) |
                                                   static_cast<u32>(new_mask));
        operands.push_back(value);
    }
    void Add(spv::ImageOperandsMask new_mask, Id value1, Id value2) {
        mask = static_cast<spv::ImageOperandsMask>(static_cast<u32>(mask) |
                                                   static_cast<u32>(new_mask));
        operands.push_back(value1);
        operands.push_back(value2);
    }

    void AddOffset(EmitContext& ctx, const IR::Value& offset,
                   bool can_use_runtime_offsets = false) {
        if (offset.IsEmpty()) {
            return;
        }
        if (offset.IsImmediate()) {
            const s32 operand = offset.U32();
            Add(spv::ImageOperandsMask::ConstOffset, ctx.ConstS32(operand));
            return;
        }
        IR::Inst* const inst{offset.Inst()};
        if (inst->AreAllArgsImmediates()) {
            switch (inst->GetOpcode()) {
            case IR::Opcode::CompositeConstructU32x2:
                Add(spv::ImageOperandsMask::ConstOffset,
                    ctx.ConstS32(static_cast<s32>(inst->Arg(0).U32()),
                                 static_cast<s32>(inst->Arg(1).U32())));
                return;
            case IR::Opcode::CompositeConstructU32x3:
                Add(spv::ImageOperandsMask::ConstOffset,
                    ctx.ConstS32(static_cast<s32>(inst->Arg(0).U32()),
                                 static_cast<s32>(inst->Arg(1).U32()),
                                 static_cast<s32>(inst->Arg(2).U32())));
                return;
            default:
                break;
            }
        }
        if (can_use_runtime_offsets) {
            Add(spv::ImageOperandsMask::Offset, ctx.Def(offset));
        } else {
            LOG_WARNING(Render_Vulkan,
                        "Runtime offset provided to unsupported image sample instruction");
        }
    }

    void AddDerivatives(EmitContext& ctx, Id derivatives_dx, Id derivatives_dy) {
        if (!Sirit::ValidId(derivatives_dx) || !Sirit::ValidId(derivatives_dy)) {
            return;
        }
        Add(spv::ImageOperandsMask::Grad, derivatives_dx, derivatives_dy);
    }

    spv::ImageOperandsMask mask{};
    boost::container::static_vector<Id, 4> operands;
};

Id EmitImageHandle(EmitContext& ctx, Id, Id) {
    UNREACHABLE_MSG("Unreachable instruction");
}

Id EmitImageSampleRaw(EmitContext& ctx, IR::Inst* inst, u32 handle, Id address1, Id address2,
                      Id address3, Id address4) {
    UNREACHABLE_MSG("Unreachable instruction");
}

/// gow3 28 Nov 2026 (The Last of Us Remastered, puddles at the university reflected the edges and
/// the corner of their cube map as lines): cube maps are read as 2D arrays of their 6 faces, with
/// the face coordinates the game's shader computed (v_cubesc/v_cubetc/v_cubeid). Where neighbor
/// pixels fall on different faces those coordinates jump by up to 1, and an implicit level of
/// detail picks the smallest mip along every cube edge. GCN derives the level from the
/// direction instead. This rebuilds the direction from (face, s, t) (continuous across faces),
/// takes its screen derivatives and projects them on the pixel's own face: the gradients the
/// hardware would use, for a sample with explicit gradients. A bias scales them (2^bias). The
/// coordinates also stay off the face's border (see below).
/// GOW3_CUBE_GRADIENTS=0: the old implicit level (Optimization::CubeGradientsOn).
/// gow3 28 Nov 2026: the direction of a cube map sample from the face coordinates FixCubeCoords
/// made ((s, t) in [0, 1], layer = face + 6 * cube), for a cube view (SampledAsCube); a cube array
/// takes the cube's index as a fourth coordinate. Inverse of v_cubesc/v_cubetc/v_cubeid with the
/// major axis at +-1. With `gradient`, (s, t) are derivatives of the face coordinates and the
/// result the derivative of the direction on the coordinates' face (`layer` from the sample).
static Id CubeDirection(EmitContext& ctx, Id coords, bool cube_array, Id gradient = {}) {
    const Id f32 = ctx.F32[1];
    const auto c = [&](float v) { return ctx.ConstF32(v); };
    const Id layer = ctx.OpCompositeExtract(f32, coords, 2U);
    const Id cube =
        ctx.OpFloor(f32, ctx.OpFMul(f32, ctx.OpFAdd(f32, layer, c(0.5f)), c(1.f / 6.f)));
    const Id face =
        ctx.OpFloor(f32, ctx.OpFAdd(f32, ctx.OpFSub(f32, layer, ctx.OpFMul(f32, cube, c(6.f))),
                                    c(0.5f)));
    const bool derivative = Sirit::ValidId(gradient);
    const Id source = derivative ? gradient : coords;
    const Id s = ctx.OpCompositeExtract(f32, source, 0U);
    const Id t = ctx.OpCompositeExtract(f32, source, 1U);
    // sc/|ma| and tc/|ma| (their derivatives: twice those of s and t).
    const Id a = derivative ? ctx.OpFMul(f32, s, c(2.f))
                            : ctx.OpFSub(f32, ctx.OpFMul(f32, s, c(2.f)), c(1.f));
    const Id b = derivative ? ctx.OpFMul(f32, t, c(2.f))
                            : ctx.OpFSub(f32, ctx.OpFMul(f32, t, c(2.f)), c(1.f));
    const Id neg_a = ctx.OpFNegate(f32, a);
    const Id neg_b = ctx.OpFNegate(f32, b);
    const Id one = derivative ? c(0.f) : c(1.f);
    const Id minus_one = derivative ? c(0.f) : c(-1.f);
    const auto pick = [&](std::array<Id, 6> v) {
        Id result = v[5];
        for (int i = 4; i >= 0; --i) {
            const Id is_face = ctx.OpFOrdEqual(ctx.U1[1], face, c(float(i)));
            result = ctx.OpSelect(f32, is_face, v[i], result);
        }
        return result;
    };
    const Id x = pick({one, minus_one, a, a, a, neg_a});
    const Id y = pick({neg_b, neg_b, one, minus_one, neg_b, neg_b});
    const Id z = pick({neg_a, a, b, neg_b, one, minus_one});
    if (cube_array && !derivative) {
        return ctx.OpCompositeConstruct(ctx.F32[4], x, y, z, cube);
    }
    return ctx.OpCompositeConstruct(ctx.F32[3], x, y, z);
}

struct CubeSample {
    Id coords; ///< face coordinates kept off the face's border
    Id dx, dy; ///< gradients of the face coordinates
};

static std::optional<CubeSample> CubeGradients(EmitContext& ctx, Id image, Id coords, Id bias) {
    if (!Optimization::CubeGradientsOn() || ctx.hw_stage != HwStage::Fragment) {
        return std::nullopt;
    }
    const Id f32 = ctx.F32[1];
    const auto c = [&](float v) { return ctx.ConstF32(v); };
    const Id s = ctx.OpCompositeExtract(f32, coords, 0U);
    const Id t = ctx.OpCompositeExtract(f32, coords, 1U);
    const Id layer = ctx.OpCompositeExtract(f32, coords, 2U);
    // Face within its cube (FixCubeCoords made the layer face + 6 * cube).
    const Id face = ctx.OpFSub(
        f32, layer, ctx.OpFMul(f32, ctx.OpFloor(f32, ctx.OpFMul(f32, layer, c(1.f / 6.f))), c(6.f)));
    const Id a = ctx.OpFSub(f32, ctx.OpFMul(f32, s, c(2.f)), c(1.f)); // sc / |ma|
    const Id b = ctx.OpFSub(f32, ctx.OpFMul(f32, t, c(2.f)), c(1.f)); // tc / |ma|
    const Id neg_a = ctx.OpFNegate(f32, a);
    const Id neg_b = ctx.OpFNegate(f32, b);
    const Id one = c(1.f);
    const Id minus_one = c(-1.f);
    // Picks per face (+X, -X, +Y, -Y, +Z, -Z); rounding guards the float face.
    const Id face_index = ctx.OpFloor(f32, ctx.OpFAdd(f32, face, c(0.5f)));
    const auto pick = [&](std::array<Id, 6> v) {
        Id result = v[5];
        for (int i = 4; i >= 0; --i) {
            const Id is_face = ctx.OpFOrdEqual(ctx.U1[1], face_index, c(float(i)));
            result = ctx.OpSelect(f32, is_face, v[i], result);
        }
        return result;
    };
    // Inverse of v_cubesc/v_cubetc with the major axis at +-1.
    const Id x = pick({one, minus_one, a, a, a, neg_a});
    const Id y = pick({neg_b, neg_b, one, minus_one, neg_b, neg_b});
    const Id z = pick({neg_a, a, b, neg_b, one, minus_one});
    const Id dir = ctx.OpCompositeConstruct(ctx.F32[3], x, y, z);
    const auto project = [&](Id d) {
        const Id dx = ctx.OpCompositeExtract(f32, d, 0U);
        const Id dy = ctx.OpCompositeExtract(f32, d, 1U);
        const Id dz = ctx.OpCompositeExtract(f32, d, 2U);
        const Id ndx = ctx.OpFNegate(f32, dx);
        const Id ndy = ctx.OpFNegate(f32, dy);
        const Id ndz = ctx.OpFNegate(f32, dz);
        const Id dsc = pick({ndz, dz, dx, dx, dx, ndx});
        const Id dtc = pick({ndy, ndy, dz, ndz, ndy, ndy});
        const Id dma = pick({dx, ndx, dy, ndy, dz, ndz});
        // d(sc/|ma|) with |ma| = 1 here, halved for [0, 1] texture coordinates.
        Id ds = ctx.OpFMul(f32, ctx.OpFSub(f32, dsc, ctx.OpFMul(f32, a, dma)), c(0.5f));
        Id dt = ctx.OpFMul(f32, ctx.OpFSub(f32, dtc, ctx.OpFMul(f32, b, dma)), c(0.5f));
        if (Sirit::ValidId(bias)) {
            const Id scale = ctx.OpExp2(f32, bias);
            ds = ctx.OpFMul(f32, ds, scale);
            dt = ctx.OpFMul(f32, dt, scale);
        }
        return ctx.OpCompositeConstruct(ctx.F32[2], ds, dt);
    };
    const Id grad_x = project(ctx.OpDPdx(ctx.F32[3], dir));
    const Id grad_y = project(ctx.OpDPdy(ctx.F32[3], dir));
    // GCN filters cube maps across faces whatever the sampler's clamp mode says; a face read as a
    // layer filters with that mode (often wrap): at every cube edge the filter mixed in texels of
    // the face's opposite border, a line along each edge. The coordinates stay half a texel of the
    // level read (the coarser of a trilinear pair, and of the anisotropic footprint) off the border:
    // the edge's own texels, as clamp to edge.
    const Id size = ctx.OpConvertUToF(
        f32, ctx.OpCompositeExtract(ctx.U32[1],
                                    ctx.OpImageQuerySizeLod(ctx.U32[3], image, ctx.ConstU32(0U)),
                                    0U));
    const auto extent = [&](Id grad) {
        const Id gx = ctx.OpFAbs(f32, ctx.OpCompositeExtract(f32, grad, 0U));
        const Id gy = ctx.OpFAbs(f32, ctx.OpCompositeExtract(f32, grad, 1U));
        return ctx.OpFMax(f32, gx, gy);
    };
    const Id longest = ctx.OpFMax(f32, extent(grad_x), extent(grad_y)); // in [0, 1] units
    const Id level = ctx.OpFMax(
        f32, ctx.OpCeil(f32, ctx.OpLog2(f32, ctx.OpFMax(f32, ctx.OpFMul(f32, longest, size),
                                                       c(1e-6f)))),
        c(0.f));
    const Id half_texel = ctx.OpFDiv(f32, ctx.OpFMul(f32, ctx.OpExp2(f32, level), c(0.5f)), size);
    const Id margin = ctx.OpFMin(
        f32, ctx.OpFMax(f32, half_texel, ctx.OpFMul(f32, longest, c(0.5f))), c(0.5f));
    const Id upper = ctx.OpFSub(f32, one, margin);
    const Id clamped_s = ctx.OpFClamp(f32, s, margin, upper);
    const Id clamped_t = ctx.OpFClamp(f32, t, margin, upper);
    return CubeSample{ctx.OpCompositeConstruct(ctx.F32[3], clamped_s, clamped_t, layer), grad_x,
                      grad_y};
}

Id EmitImageSampleImplicitLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id bias,
                              const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    if (texture.cube_view) {
        // A cube view filters across faces and derives its level from the direction; offsets
        // (none: SampledAsCube) do not apply to cubes.
        operands.Add(spv::ImageOperandsMask::Bias, bias);
        const Id sample = ctx.OpImageSampleImplicitLod(
            result_type, sampled_image, CubeDirection(ctx, coords, texture.cube_array),
            operands.mask, operands.operands);
        return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], sample) : sample;
    }
    if (texture.is_cube && texture.view_type == AmdGpu::ImageType::Color2DArray) {
        if (const auto cube = CubeGradients(ctx, image, coords, bias)) {
            operands.AddDerivatives(ctx, cube->dx, cube->dy);
            operands.AddOffset(ctx, offset);
            const Id sample = ctx.OpImageSampleExplicitLod(result_type, sampled_image, cube->coords,
                                                           operands.mask, operands.operands);
            return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], sample) : sample;
        }
    }
    operands.Add(spv::ImageOperandsMask::Bias, bias);
    operands.AddOffset(ctx, offset);
    const Id sample = ctx.OpImageSampleImplicitLod(result_type, sampled_image, coords,
                                                   operands.mask, operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], sample) : sample;
}

Id EmitImageSampleExplicitLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id lod,
                              const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Lod, lod);
    if (texture.cube_view) {
        coords = CubeDirection(ctx, coords, texture.cube_array);
    } else {
        operands.AddOffset(ctx, offset);
    }
    const Id sample = ctx.OpImageSampleExplicitLod(result_type, sampled_image, coords,
                                                   operands.mask, operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], sample) : sample;
}

Id EmitImageSampleDrefImplicitLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id dref,
                                  Id bias, const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const Id result_type = texture.data_types->Get(1);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Bias, bias);
    if (texture.cube_view) {
        coords = CubeDirection(ctx, coords, texture.cube_array);
    } else {
        operands.AddOffset(ctx, offset);
    }
    const Id sample = ctx.OpImageSampleDrefImplicitLod(result_type, sampled_image, coords, dref,
                                                       operands.mask, operands.operands);
    const Id sample_typed = texture.is_integer ? ctx.OpBitcast(ctx.F32[1], sample) : sample;
    return ctx.OpCompositeConstruct(ctx.F32[4], sample_typed, ctx.f32_zero_value,
                                    ctx.f32_zero_value, ctx.f32_zero_value);
}

Id EmitImageSampleDrefExplicitLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id dref,
                                  Id lod, const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const Id result_type = texture.data_types->Get(1);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Lod, lod);
    if (texture.cube_view) {
        coords = CubeDirection(ctx, coords, texture.cube_array);
    } else {
        operands.AddOffset(ctx, offset);
    }
    const Id sample = ctx.OpImageSampleDrefExplicitLod(result_type, sampled_image, coords, dref,
                                                       operands.mask, operands.operands);
    const Id sample_typed = texture.is_integer ? ctx.OpBitcast(ctx.F32[1], sample) : sample;
    return ctx.OpCompositeConstruct(ctx.F32[4], sample_typed, ctx.f32_zero_value,
                                    ctx.f32_zero_value, ctx.f32_zero_value);
}

Id EmitImageGather(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords,
                   const IR::Value& offset) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    const u32 comp = inst->Flags<IR::TextureInstInfo>().gather_comp.Value();
    ImageOperands operands;
    if (texture.cube_view) {
        coords = CubeDirection(ctx, coords, texture.cube_array);
    } else {
        operands.AddOffset(ctx, offset, true);
    }
    const Id texels = ctx.OpImageGather(result_type, sampled_image, coords, ctx.ConstU32(comp),
                                        operands.mask, operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], texels) : texels;
}

Id EmitImageGatherDref(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords,
                       const IR::Value& offset, Id dref) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    if (texture.cube_view) {
        coords = CubeDirection(ctx, coords, texture.cube_array);
    } else {
        operands.AddOffset(ctx, offset, true);
    }
    const Id texels = ctx.OpImageDrefGather(result_type, sampled_image, coords, dref, operands.mask,
                                            operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], texels) : texels;
}

Id EmitImageQueryDimensions(EmitContext& ctx, IR::Inst* inst, u32 handle, Id lod, bool has_mips) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const auto sharp = ctx.info.images[handle & 0xFFFF].GetSharp(ctx.info);
    const Id zero = ctx.u32_zero_value;
    const auto mips{[&] { return has_mips ? ctx.OpImageQueryLevels(ctx.U32[1], image) : zero; }};
    const bool uses_lod{texture.view_type != AmdGpu::ImageType::Color2DMsaa && !texture.is_storage};
    const auto query{[&](Id type) {
        return uses_lod ? ctx.OpImageQuerySizeLod(type, image, lod)
                        : ctx.OpImageQuerySize(type, image);
    }};
    switch (texture.view_type) {
    case AmdGpu::ImageType::Color1D:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[1]), zero, zero, mips());
    case AmdGpu::ImageType::Color1DArray:
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[2]), zero, mips());
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Color3D:
        return ctx.OpCompositeConstruct(ctx.U32[4], query(ctx.U32[3]), mips());
    default:
        UNREACHABLE_MSG("SPIR-V Instruction");
    }
}

Id EmitImageQueryLod(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    const Id zero{ctx.f32_zero_value};
    if (texture.cube_view) {
        // Query LOD takes the direction without the cube index.
        return ctx.OpImageQueryLod(ctx.F32[2], sampled_image, CubeDirection(ctx, coords, false));
    }
    return ctx.OpImageQueryLod(ctx.F32[2], sampled_image, coords);
}

Id EmitImageGradient(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id derivatives_dx,
                     Id derivatives_dy, const IR::Value& offset, const IR::Value& lod_clamp) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id image = ctx.OpLoad(texture.image_type, texture.id);
    const Id result_type = texture.data_types->Get(4);
    const Id sampler = ctx.OpLoad(ctx.sampler_type, ctx.samplers[handle >> 16]);
    const Id sampled_image = ctx.OpSampledImage(texture.sampled_type, image, sampler);
    ImageOperands operands;
    if (texture.cube_view) {
        // Derivatives of the face coordinates become derivatives of the direction.
        derivatives_dx = CubeDirection(ctx, coords, false, derivatives_dx);
        derivatives_dy = CubeDirection(ctx, coords, false, derivatives_dy);
        coords = CubeDirection(ctx, coords, texture.cube_array);
        operands.AddDerivatives(ctx, derivatives_dx, derivatives_dy);
    } else {
        operands.AddDerivatives(ctx, derivatives_dx, derivatives_dy);
        operands.AddOffset(ctx, offset);
    }
    const Id sample = ctx.OpImageSampleExplicitLod(result_type, sampled_image, coords,
                                                   operands.mask, operands.operands);
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], sample) : sample;
}

Id EmitImageRead(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id lod, Id ms) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    const Id color_type = texture.data_types->Get(4);
    ImageOperands operands;
    Id texel;
    if (!texture.is_storage) {
        const Id image = ctx.OpLoad(texture.image_type, texture.id);
        if (texture.view_type == AmdGpu::ImageType::Color2DMsaa) {
            // GCN hardware wraps out-of-range MSAA sample indices
            if (Sirit::ValidId(ms)) {
                const Id sample_count = ctx.OpImageQuerySamples(ctx.U32[1], image);
                const Id wrapped_ms = ctx.OpUMod(ctx.U32[1], ms, sample_count);
                operands.Add(spv::ImageOperandsMask::Sample, wrapped_ms);
            }
        } else {
            if (Sirit::ValidId(ms)) {
                LOG_ERROR(Render_Recompiler, "image is not MS but ms operand is provided");
            }
            operands.Add(spv::ImageOperandsMask::Lod, lod);
            operands.Add(spv::ImageOperandsMask::Sample, ms);
        }
        texel = ctx.OpImageFetch(color_type, image, coords, operands.mask, operands.operands);
    } else {
        Id image_ptr = texture.id;
        if (ctx.profile.supports_image_load_store_lod) {
            operands.Add(spv::ImageOperandsMask::Lod, lod);
        } else if (Sirit::ValidId(lod)) {
#if 1
            // It's confusing what interactions will cause this code path so leave it as
            // unreachable until a case is found.
            // Normally IMAGE_LOAD_MIP should translate -> OpImageFetch
            UNREACHABLE_MSG("Unsupported ImageRead with Lod");
#else
            LOG_WARNING(Render, "Fallback for ImageRead with LOD");
            ASSERT(texture.mip_fallback_mode == MipStorageFallbackMode::DynamicIndex);
            const Id single_image_ptr_type =
                ctx.TypePointer(spv::StorageClass::UniformConstant, texture.image_type);
            image_ptr = ctx.OpAccessChain(single_image_ptr_type, image_ptr, std::array{lod});
#endif
        }
        const Id image = ctx.OpLoad(texture.image_type, image_ptr);
        texel = ctx.OpImageRead(color_type, image, coords, operands.mask, operands.operands);
    }
    return texture.is_integer ? ctx.OpBitcast(ctx.F32[4], texel) : texel;
}

void EmitImageWrite(EmitContext& ctx, IR::Inst* inst, u32 handle, Id coords, Id lod, Id ms,
                    Id color) {
    const auto& texture = ctx.images[handle & 0xFFFF];
    Id image_ptr = texture.id;
    const Id color_type = texture.data_types->Get(4);
    ImageOperands operands;
    operands.Add(spv::ImageOperandsMask::Sample, ms);
    if (ctx.profile.supports_image_load_store_lod) {
        operands.Add(spv::ImageOperandsMask::Lod, lod);
    } else if (Sirit::ValidId(lod)) {
        LOG_WARNING(Render, "Fallback for ImageWrite with LOD");
        ASSERT(texture.mip_fallback_mode == MipStorageFallbackMode::DynamicIndex);
        // gow3 24 Oct 2026: a level past the array (one view per level of the T#) is dropped, as
        // the PS4's GPU drops stores past an image's last level. Indexed past it, the store went
        // through whatever descriptor followed: The Last of Us's 128x128 RG32F pyramid (cs
        // 4a705408) wrote to GPU address 0 at its main menu (VK_EXT_device_fault on NVIDIA).
        const Id in_range =
            ctx.OpULessThan(ctx.U1[1], lod, ctx.ConstU32(texture.num_bindings));
        const Id write_label = ctx.OpLabel();
        const Id merge_label = ctx.OpLabel();
        ctx.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        ctx.OpBranchConditional(in_range, write_label, merge_label);
        ctx.AddLabel(write_label);
        const Id single_image_ptr_type =
            ctx.TypePointer(spv::StorageClass::UniformConstant, texture.image_type);
        image_ptr = ctx.OpAccessChain(single_image_ptr_type, image_ptr, std::array{lod});
        const Id image = ctx.OpLoad(texture.image_type, image_ptr);
        const Id texel = texture.is_integer ? ctx.OpBitcast(color_type, color) : color;
        ctx.OpImageWrite(image, coords, texel, operands.mask, operands.operands);
        ctx.OpBranch(merge_label);
        ctx.AddLabel(merge_label);
        return;
    }
    const Id image = ctx.OpLoad(texture.image_type, image_ptr);
    const Id texel = texture.is_integer ? ctx.OpBitcast(color_type, color) : color;
    ctx.OpImageWrite(image, coords, texel, operands.mask, operands.operands);
}

Id EmitCubeFaceIndex(EmitContext& ctx, IR::Inst* inst, Id cube_coords) {
    if (ctx.profile.supports_native_cube_calc) {
        return ctx.OpCubeFaceIndexAMD(ctx.F32[1], cube_coords);
    } else {
        UNREACHABLE_MSG("SPIR-V Instruction");
    }
}

} // namespace Shader::Backend::SPIRV
