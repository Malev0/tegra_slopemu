// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Texture and surface instructions. Operand layouts follow Mesa NAK
// (nak_nir_lower_tex.c and sm70_encode.rs):
//
//  - Bound ("constant buffer") forms 0xb6x name the handle as a word offset at 40-53 and a
//    constant buffer at 54-58. Bindless forms 0x36x (bit 59) take the handle as the first
//    operand of the B vector (the A vector for TXD and TXQ). Both become a handle read from
//    the constant buffer, which the texture pass tracks.
//  - Vector A (register 24): [array index (low 16 bits; min LOD in the high half for clamp
//    modes)], coordinates. Vector B (register 32): [handle], [LOD or bias], [offset],
//    [depth reference], [sample]. With bit 60 (scalar) the operands of both vectors were all
//    in A: the first (n+1)/2 stay in A and the rest move to B.
//  - Results: components enabled by the mask at 72-75 go to the register at 16 and the next
//    one, then to the register at 64 and the next one. Packed F16 (79-80 = 1) holds two
//    components per register. The residency predicate is at 81-83.

#include <vector>

#include "shader_recompiler/frontend/sm80/visitor.h"

namespace Shader::Sm80 {
namespace {
using TextureType = Shader::TextureType;

enum class LodMode { Auto, Zero, Bias, Lod, Clamp, BiasClamp };

struct Dim {
    TextureType type;
    int coords;
    bool array;
};

Dim DecodeDim(int dim) {
    switch (dim) {
    case 0:
        return {TextureType::Color1D, 1, false};
    case 1:
        return {TextureType::Color2D, 2, false};
    case 2:
        return {TextureType::Color3D, 3, false};
    case 3:
        return {TextureType::ColorCube, 3, false};
    case 4:
        return {TextureType::ColorArray1D, 1, true};
    case 5:
        return {TextureType::ColorArray2D, 2, true};
    case 7:
        return {TextureType::ColorArrayCube, 3, true};
    default:
        throw NotImplementedException("SM80 texture dimension {}", dim);
    }
}

/// Reads the operands of a texture instruction in order
class Operands {
public:
    Operands(Visitor& v_, int a_count, int b_count) : v{v_} {
        int reg_a{v.inst.SrcA()};
        int reg_b{v.inst.SrcB()};
        if (v.inst.Bit(60) && b_count == 0) {
            const int total{a_count};
            a_count = (total + 1) / 2;
            b_count = total - a_count;
        }
        for (int i = 0; i < a_count; ++i) {
            values.push_back(v.R(reg_a == RZ ? RZ : reg_a + i));
        }
        for (int i = 0; i < b_count; ++i) {
            values.push_back(v.R(reg_b == RZ ? RZ : reg_b + i));
        }
    }

    IR::U32 Next() {
        if (next >= values.size()) {
            throw NotImplementedException("SM80 texture operand count");
        }
        return values[next++];
    }
    IR::F32 NextF() {
        return v.ir.BitCast<IR::F32>(Next());
    }

private:
    Visitor& v;
    std::vector<IR::U32> values;
    size_t next{};
};

bool IsBindless(const Inst& inst) {
    return (inst.Opcode() >> 8) == 0x3;
}

IR::Value BoundHandle(Visitor& v) {
    return v.Cbuf(static_cast<u32>(v.inst.Field(54, 5)),
                  static_cast<u32>(v.inst.Field(40, 14)) * 4);
}

IR::Value MakeCoords(Visitor& v, const Dim& dim, const std::vector<IR::Value>& coords,
                     const std::optional<IR::Value>& array) {
    std::vector<IR::Value> parts{coords};
    if (array) {
        parts.push_back(*array);
    }
    switch (parts.size()) {
    case 1:
        return parts[0];
    case 2:
        return v.ir.CompositeConstruct(parts[0], parts[1]);
    case 3:
        return v.ir.CompositeConstruct(parts[0], parts[1], parts[2]);
    default:
        return v.ir.CompositeConstruct(parts[0], parts[1], parts[2], parts[3]);
    }
}

IR::Value MakeOffset(Visitor& v, const IR::U32& packed, int count, u32 bits) {
    const auto component{[&](int i) {
        return v.ir.BitFieldExtract(packed, v.Imm(static_cast<u32>(i) * bits), v.Imm(bits), true);
    }};
    switch (count) {
    case 1:
        return component(0);
    case 2:
        return v.ir.CompositeConstruct(component(0), component(1));
    default:
        return v.ir.CompositeConstruct(component(0), component(1), component(2));
    }
}

/// Writes the enabled components of a result to the destination registers
void WriteResult(Visitor& v, const std::vector<IR::F32>& components) {
    const int rd{v.inst.Dest()};
    const int rd2{v.inst.Field(64, 8)};
    const bool packed{v.inst.Field(79, 2) == 1};
    std::vector<IR::U32> words;
    if (packed) {
        for (size_t i = 0; i < components.size(); i += 2) {
            const IR::F32 high{i + 1 < components.size() ? components[i + 1] : v.ImmF(0.0f)};
            words.push_back(v.ir.PackHalf2x16(v.ir.CompositeConstruct(components[i], high)));
        }
    } else {
        for (const IR::F32& component : components) {
            words.push_back(v.ir.BitCast<IR::U32>(component));
        }
    }
    for (size_t i = 0; i < words.size(); ++i) {
        int reg;
        if (rd2 != RZ && i >= 2) {
            reg = rd2 + static_cast<int>(i - 2);
        } else {
            reg = rd == RZ ? RZ : rd + static_cast<int>(i);
        }
        v.SetR(reg, words[i]);
    }
    v.SetP(v.inst.Field(81, 3), v.ir.Imm1(true));
}

std::vector<IR::F32> Masked(Visitor& v, const IR::Value& sample, bool is_depth, bool is_int) {
    std::vector<IR::F32> components;
    const int mask{v.inst.Field(72, 4)};
    for (int element = 0; element < 4; ++element) {
        if (((mask >> element) & 1) == 0) {
            continue;
        }
        if (is_depth) {
            components.push_back(element < 3 ? IR::F32{sample} : v.ImmF(1.0f));
        } else if (is_int) {
            components.push_back(v.ir.BitCast<IR::F32>(
                IR::U32{v.ir.CompositeExtract(sample, static_cast<size_t>(element))}));
        } else {
            components.push_back(
                IR::F32{v.ir.CompositeExtract(sample, static_cast<size_t>(element))});
        }
    }
    return components;
}

IR::F32 ArrayToFloat(Visitor& v, const IR::U32& value) {
    return v.ir.ConvertUToF(32, 32, v.ir.BitwiseAnd(value, v.Imm(0xffff)));
}
} // Anonymous namespace

void Visitor::TEX() {
    const Dim dim{DecodeDim(inst.Field(61, 3))};
    const LodMode lod_mode{static_cast<LodMode>(inst.Field(87, 3))};
    const bool bindless{IsBindless(inst)};
    const bool aoffi{inst.Bit(76)};
    const bool dref{inst.Bit(78)};
    const bool clamp{lod_mode == LodMode::Clamp || lod_mode == LodMode::BiasClamp};
    const bool has_lod{lod_mode == LodMode::Bias || lod_mode == LodMode::Lod ||
                       lod_mode == LodMode::BiasClamp};
    const int a_count{(dim.array || clamp ? 1 : 0) + dim.coords};
    const int b_count{(bindless ? 1 : 0) + (has_lod ? 1 : 0) + (aoffi ? 1 : 0) + (dref ? 1 : 0)};
    Operands ops{*this, inst.Bit(60) ? a_count + b_count : a_count, inst.Bit(60) ? 0 : b_count};

    std::optional<IR::Value> array;
    if (dim.array || clamp) {
        const IR::U32 value{ops.Next()};
        if (dim.array) {
            array = ArrayToFloat(*this, value);
        }
    }
    std::vector<IR::Value> coords;
    for (int i = 0; i < dim.coords; ++i) {
        coords.push_back(ops.NextF());
    }
    const IR::Value handle{bindless ? IR::Value{ops.Next()} : BoundHandle(*this)};
    IR::F32 lod{ImmF(0.0f)};
    if (has_lod) {
        lod = ops.NextF();
    }
    IR::Value offset;
    if (aoffi) {
        offset = MakeOffset(*this, ops.Next(), dim.coords, 4);
    }
    IR::F32 dref_value;
    if (dref) {
        dref_value = ops.NextF();
    }
    const IR::Value coord_value{MakeCoords(*this, dim, coords, array)};
    IR::TextureInstInfo info{};
    info.type.Assign(dim.type);
    info.is_depth.Assign(dref ? 1 : 0);
    info.has_bias.Assign(lod_mode == LodMode::Bias || lod_mode == LodMode::BiasClamp ? 1 : 0);
    info.ndv_is_active.Assign(inst.Bit(77) ? 1 : 0);
    const bool explicit_lod{lod_mode == LodMode::Zero || lod_mode == LodMode::Lod};
    IR::Value sample;
    if (dref) {
        sample = explicit_lod
                     ? IR::Value{ir.ImageSampleDrefExplicitLod(handle, coord_value, dref_value,
                                                               lod, offset, info)}
                     : IR::Value{ir.ImageSampleDrefImplicitLod(handle, coord_value, dref_value,
                                                               lod, offset, {}, info)};
    } else {
        sample = explicit_lod
                     ? ir.ImageSampleExplicitLod(handle, coord_value, lod, offset, info)
                     : ir.ImageSampleImplicitLod(handle, coord_value, lod, offset, {}, info);
    }
    WriteResult(*this, Masked(*this, sample, dref, false));
}

void Visitor::TLD() {
    const Dim dim{DecodeDim(inst.Field(61, 3))};
    const LodMode lod_mode{static_cast<LodMode>(inst.Field(87, 3))};
    const bool bindless{IsBindless(inst)};
    const bool aoffi{inst.Bit(76)};
    const bool ms{inst.Bit(78)};
    const bool has_lod{lod_mode == LodMode::Lod};
    const int a_count{(dim.array ? 1 : 0) + dim.coords};
    const int b_count{(bindless ? 1 : 0) + (has_lod ? 1 : 0) + (aoffi ? 1 : 0) + (ms ? 1 : 0)};
    Operands ops{*this, inst.Bit(60) ? a_count + b_count : a_count, inst.Bit(60) ? 0 : b_count};

    std::optional<IR::Value> array;
    if (dim.array) {
        array = ir.BitwiseAnd(ops.Next(), Imm(0xffff));
    }
    std::vector<IR::Value> coords;
    for (int i = 0; i < dim.coords; ++i) {
        coords.push_back(ops.Next());
    }
    const IR::Value handle{bindless ? IR::Value{ops.Next()} : BoundHandle(*this)};
    IR::U32 lod{Imm(0)};
    if (has_lod) {
        lod = ops.Next();
    }
    IR::Value offset;
    if (aoffi) {
        offset = MakeOffset(*this, ops.Next(), dim.coords, 4);
    }
    IR::U32 sample_index;
    if (ms) {
        sample_index = ops.Next();
    }
    IR::TextureInstInfo info{};
    info.type.Assign(dim.type);
    const IR::Value sample{ir.ImageFetch(handle, MakeCoords(*this, dim, coords, array), offset,
                                         lod, sample_index, info)};
    WriteResult(*this, Masked(*this, sample, false, false));
}

void Visitor::TLD4() {
    const Dim dim{DecodeDim(inst.Field(61, 3))};
    const bool bindless{IsBindless(inst)};
    const int offset_mode{inst.Field(76, 2)};
    const bool dref{inst.Bit(78)};
    const int a_count{(dim.array ? 1 : 0) + dim.coords};
    const int b_count{(bindless ? 1 : 0) + offset_mode + (dref ? 1 : 0)};
    Operands ops{*this, inst.Bit(60) ? a_count + b_count : a_count, inst.Bit(60) ? 0 : b_count};

    std::optional<IR::Value> array;
    if (dim.array) {
        array = ArrayToFloat(*this, ops.Next());
    }
    std::vector<IR::Value> coords;
    for (int i = 0; i < dim.coords; ++i) {
        coords.push_back(ops.NextF());
    }
    const IR::Value handle{bindless ? IR::Value{ops.Next()} : BoundHandle(*this)};
    IR::Value offset;
    IR::Value offset2;
    if (offset_mode == 1) {
        offset = MakeOffset(*this, ops.Next(), dim.coords, 8);
    } else if (offset_mode == 2) {
        const auto make_vector{[&](const IR::U32& value) {
            const auto c{[&](u32 i) { return ir.BitFieldExtract(value, Imm(i * 8), Imm(6), true); }};
            return ir.CompositeConstruct(c(0), c(1), c(2), c(3));
        }};
        offset = make_vector(ops.Next());
        offset2 = make_vector(ops.Next());
    }
    IR::F32 dref_value;
    if (dref) {
        dref_value = ops.NextF();
    }
    IR::TextureInstInfo info{};
    info.type.Assign(dim.type);
    info.is_depth.Assign(dref ? 1 : 0);
    info.gather_component.Assign(static_cast<u32>(inst.Field(87, 2)));
    const IR::Value coord_value{MakeCoords(*this, dim, coords, array)};
    const IR::Value sample{
        dref ? ir.ImageGatherDref(handle, coord_value, offset, offset2, dref_value, info)
             : ir.ImageGather(handle, coord_value, offset, offset2, info)};
    WriteResult(*this, Masked(*this, sample, false, false));
}

void Visitor::TMML() {
    const Dim dim{DecodeDim(inst.Field(61, 3))};
    const bool bindless{IsBindless(inst)};
    const int a_count{(dim.array ? 1 : 0) + dim.coords};
    Operands ops{*this, a_count, bindless ? 1 : 0};
    if (dim.array) {
        ops.Next();
    }
    std::vector<IR::Value> coords;
    for (int i = 0; i < dim.coords; ++i) {
        coords.push_back(ops.NextF());
    }
    const IR::Value handle{bindless ? IR::Value{ops.Next()} : BoundHandle(*this)};
    IR::TextureInstInfo info{};
    info.type.Assign(dim.type);
    // The LOD query takes the coordinates without the array index
    const IR::Value sample{ir.ImageQueryLod(handle, MakeCoords(*this, dim, coords, {}), info)};
    std::vector<IR::F32> components;
    const int mask{inst.Field(72, 4)};
    for (int element = 0; element < 4; ++element) {
        if (((mask >> element) & 1) == 0) {
            continue;
        }
        const IR::F32 value{ir.CompositeExtract(sample, static_cast<size_t>(element))};
        if (element < 2) {
            // Fixed point with 8 fractional bits
            components.push_back(ir.BitCast<IR::F32>(
                IR::U32{ir.ShiftLeftLogical(ir.ConvertFToU(32, value), Imm(8))}));
        } else {
            components.push_back(value);
        }
    }
    WriteResult(*this, components);
}

void Visitor::TXQ() {
    const bool bindless{IsBindless(inst)};
    const int query{inst.Field(62, 2)};
    if (query != 0) {
        Unsupported("query");
    }
    int reg{inst.SrcA()};
    const auto next{[&] { return R(reg == RZ ? RZ : reg++); }};
    const IR::Value handle{bindless ? IR::Value{next()} : BoundHandle(*this)};
    const IR::U32 lod{next()};
    const IR::Value dims{ir.ImageQueryDimension(handle, lod, ir.Imm1(false))};
    std::vector<IR::F32> components;
    const int mask{inst.Field(72, 4)};
    for (int element = 0; element < 4; ++element) {
        if (((mask >> element) & 1) != 0) {
            components.push_back(ir.BitCast<IR::F32>(
                IR::U32{ir.CompositeExtract(dims, static_cast<size_t>(element))}));
        }
    }
    WriteResult(*this, components);
}

void Visitor::TXD() {
    const Dim dim{DecodeDim(inst.Field(61, 3))};
    const bool bindless{IsBindless(inst)};
    const bool aoffi{inst.Bit(76)};
    if (dim.coords > 2) {
        Unsupported("3D or cube gradients");
    }
    if (aoffi) {
        Unsupported("offset");
    }
    // A: [handle], coordinates, [array index]; B: ddx0, ddy0, ddx1, ddy1
    int reg_a{inst.SrcA()};
    const auto next_a{[&] { return R(reg_a == RZ ? RZ : reg_a++); }};
    const IR::Value handle{bindless ? IR::Value{next_a()} : BoundHandle(*this)};
    std::vector<IR::Value> coords;
    for (int i = 0; i < dim.coords; ++i) {
        coords.push_back(ir.BitCast<IR::F32>(next_a()));
    }
    std::optional<IR::Value> array;
    if (dim.array) {
        array = ArrayToFloat(*this, next_a());
    }
    const int reg_b{inst.SrcB()};
    const auto deriv{[&](int i) { return RF(reg_b == RZ ? RZ : reg_b + i); }};
    const IR::Value derivatives{dim.coords == 1
                                    ? ir.CompositeConstruct(deriv(0), deriv(1))
                                    : ir.CompositeConstruct(deriv(0), deriv(1), deriv(2), deriv(3))};
    IR::TextureInstInfo info{};
    info.type.Assign(dim.type);
    info.num_derivatives.Assign(static_cast<u32>(dim.coords));
    const IR::Value sample{ir.ImageGradient(handle, MakeCoords(*this, dim, coords, array),
                                            derivatives, {}, {}, info)};
    WriteResult(*this, Masked(*this, sample, false, false));
}

namespace {
struct ImageDim {
    TextureType type;
    int coords;
};

ImageDim DecodeImageDim(int dim) {
    switch (dim) {
    case 0:
        return {TextureType::Color1D, 1};
    case 1:
        return {TextureType::Buffer, 1};
    case 2:
        return {TextureType::ColorArray1D, 2};
    case 3:
        return {TextureType::Color2D, 2};
    case 4:
        return {TextureType::ColorArray2D, 3};
    case 5:
        return {TextureType::Color3D, 3};
    default:
        throw NotImplementedException("SM80 image dimension {}", dim);
    }
}

IR::Value ImageCoords(Visitor& v, int count) {
    const int reg{v.inst.SrcA()};
    const auto c{[&](int i) { return v.R(reg == RZ ? RZ : reg + i); }};
    switch (count) {
    case 1:
        return c(0);
    case 2:
        return v.ir.CompositeConstruct(c(0), c(1));
    default:
        return v.ir.CompositeConstruct(c(0), c(1), c(2));
    }
}
} // Anonymous namespace

/// SULD.P (formatted, 0x998): coordinates at 24, handle at 64, mask at 72-75
void Visitor::SULD() {
    if (inst.Opcode() != 0x998) {
        Unsupported("binary access");
    }
    const ImageDim dim{DecodeImageDim(inst.Field(61, 3))};
    const IR::Value handle{R(inst.SrcC())};
    IR::TextureInstInfo info{};
    info.type.Assign(dim.type);
    info.image_format.Assign(ImageFormat::Typeless);
    const IR::Value result{ir.ImageRead(handle, ImageCoords(*this, dim.coords), info)};
    const int mask{inst.Field(72, 4)};
    int dest{inst.Dest()};
    for (int element = 0; element < 4; ++element) {
        if (((mask >> element) & 1) == 0) {
            continue;
        }
        SetR(dest == RZ ? RZ : dest++, IR::U32{ir.CompositeExtract(result,
                                                                  static_cast<size_t>(element))});
    }
    SetP(inst.Field(81, 3), ir.Imm1(true));
}

/// SUST.P (formatted, 0x99c): coordinates at 24, data at 32, handle at 64, mask at 72-75
void Visitor::SUST() {
    if (inst.Opcode() != 0x99c) {
        Unsupported("binary access");
    }
    const ImageDim dim{DecodeImageDim(inst.Field(61, 3))};
    const IR::Value handle{R(inst.SrcC())};
    const int mask{inst.Field(72, 4)};
    int data{inst.SrcB()};
    std::array<IR::U32, 4> components{Imm(0), Imm(0), Imm(0), Imm(0)};
    for (int element = 0; element < 4; ++element) {
        if (((mask >> element) & 1) != 0) {
            components[static_cast<size_t>(element)] = R(data == RZ ? RZ : data++);
        }
    }
    IR::TextureInstInfo info{};
    info.type.Assign(dim.type);
    info.image_format.Assign(ImageFormat::Typeless);
    ir.ImageWrite(handle, ImageCoords(*this, dim.coords),
                  ir.CompositeConstruct(components[0], components[1], components[2],
                                        components[3]),
                  info);
}

} // namespace Shader::Sm80
