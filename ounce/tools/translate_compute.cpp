// SPDX-License-Identifier: GPL-2.0-or-later
// Translates dumped SM80 compute programs (<key>.p6.sm80, written with
// TEGRA_GPU_SHADER_DUMP_DIR) to GLSL without the emulator.
// Link against the emulator build's libtegra2_shader_recompiler.a.
//
//   translate_compute <outdir> [--ir] <program.p6.sm80>...
//
// Writes <outdir>/<key>.glsl and the storage buffers (the constant buffer words
// with their pointers, w: written) to <key>.buffers, or <outdir>/<key>.err with
// the reason. With --ir
// also <outdir>/<key>.ir: the IR as the storage buffer pass sees it.
// Constant buffers read as zero and the launch's block and shared memory sizes
// are not in the dump, so fixed ones are used.

#include <array>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/glsl/emit_glsl.h"
#include "shader_recompiler/frontend/ir/post_order.h"
#include "shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/frontend/sm80/instruction.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace {
using namespace Shader;
namespace fs = std::filesystem;

class ComputeEnvironment final : public Environment {
public:
    explicit ComputeEnvironment(const std::vector<u64>& code) : code{code} {
        stage = Stage::Compute;
        is_sm80 = true;
        is_proprietary_driver = true;
    }
    u64 ReadInstruction(u32 address) override {
        return address / 8 < code.size() ? code[address / 8] : 0;
    }
    u32 ReadCbufValue(u32, u32) override { return 0; }
    u32 ReadTextureHandle(u32, u32, u32, u32, u32, u32) override { return 0; }
    TextureType ReadTextureType(u32) override { return TextureType::Color2D; }
    TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 0; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0x800; }
    u32 SharedMemorySize() const override { return 0xc000; }
    std::array<u32, 3> WorkgroupSize() const override { return {32, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override { return {}; }
    void Dump(u64, u64) override {}

private:
    const std::vector<u64>& code;
};

// The same as the emulator's GL profile and host info (core/shader.cc).
Profile MakeProfile() {
    Profile p{};
    p.support_int64 = true;
    p.support_vertex_instance_id = true;
    p.support_vote = true;
    p.support_derivative_control = true;
    p.support_native_ndc = true;
    p.support_gl_derivative_control = true;
    p.lower_left_origin_mode = true;
    p.need_declared_frag_colors = true;
    p.has_broken_spirv_clamp = true;
    p.has_broken_unsigned_image_offsets = true;
    p.has_broken_signed_operations = true;
    p.ignore_nan_fp_comparisons = true;
    p.gl_max_compute_smem_size = 0xc000;
    p.min_ssbo_alignment = 256;
    p.max_user_clip_distances = 8;
    return p;
}

HostTranslateInfo MakeHostInfo() {
    HostTranslateInfo h{};
    h.support_float64 = true;
    h.support_int64 = true;
    h.min_ssbo_alignment = 256;
    return h;
}

struct Pools {
    ObjectPool<IR::Inst> inst;
    ObjectPool<IR::Block> block;
    ObjectPool<Maxwell::Flow::Block> flow;
};

std::string Translate(const std::vector<u64>& code, std::string& buffers) {
    Pools pools;
    ComputeEnvironment env(code);
    Maxwell::Flow::CFG cfg{env, pools.flow, Sm80::IndexToLocation(0)};
    const HostTranslateInfo host_info{MakeHostInfo()};
    IR::Program program{
        Maxwell::TranslateProgram(pools.inst, pools.block, env, cfg, host_info)};
    for (const auto& buffer : program.info.storage_buffers_descriptors) {
        char text[32];
        std::snprintf(text, sizeof(text), " c%u[0x%x]%s", buffer.cbuf_index, buffer.cbuf_offset,
                      buffer.is_written ? "w" : "");
        buffers += text;
    }
    Backend::Bindings bindings;
    return Backend::GLSL::EmitGLSL(MakeProfile(), RuntimeInfo{}, program, bindings);
}

std::string DumpBeforeStorage(const std::vector<u64>& code) {
    Pools pools;
    ComputeEnvironment env(code);
    Maxwell::Flow::CFG cfg{env, pools.flow, Sm80::IndexToLocation(0)};
    IR::Program program;
    program.syntax_list =
        Maxwell::BuildASL(pools.inst, pools.block, env, cfg, MakeHostInfo());
    for (const auto& node : program.syntax_list) {
        if (node.type == IR::AbstractSyntaxNode::Type::Block) {
            program.blocks.push_back(node.data.block);
        }
    }
    program.post_order_blocks = IR::PostOrder(program.syntax_list.front());
    program.stage = Stage::Compute;
    Optimization::SsaRewritePass(program);
    Optimization::ConstantPropagationPass(env, program);
    Optimization::DeadCodeEliminationPass(program);
    return IR::DumpProgram(program);
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <outdir> [--ir] <program.p6.sm80>...\n", argv[0]);
        return 2;
    }
    const fs::path out{argv[1]};
    fs::create_directories(out);
    bool dump_ir{};
    size_t done{};
    size_t failed{};
    for (int i = 2; i < argc; ++i) {
        if (std::string_view{argv[i]} == "--ir") {
            dump_ir = true;
            continue;
        }
        const fs::path path{argv[i]};
        const std::string key{path.filename().string().substr(0, 16)};
        std::ifstream file(path, std::ios::binary);
        std::vector<u64> code;
        for (u64 word; file.read(reinterpret_cast<char*>(&word), sizeof(word));) {
            code.push_back(word);
        }
        fs::remove(out / (key + ".glsl"));
        fs::remove(out / (key + ".err"));
        fs::remove(out / (key + ".buffers"));
        try {
            if (dump_ir) {
                std::ofstream(out / (key + ".ir")) << DumpBeforeStorage(code);
            }
            std::string buffers;
            const std::string glsl{Translate(code, buffers)};
            std::ofstream(out / (key + ".buffers")) << buffers << '\n';
            std::ofstream(out / (key + ".glsl"), std::ios::binary) << glsl;
            ++done;
        } catch (const std::exception& e) {
            std::ofstream(out / (key + ".err")) << e.what() << '\n';
            std::printf("%s: %s\n", key.c_str(), e.what());
            ++failed;
        }
    }
    std::printf("%zu translated, %zu failed\n", done, failed);
    return 0;
}
