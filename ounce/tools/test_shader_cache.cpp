// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The shader cache's file format and records, on synthetic data: no emulator,
 * GPU or firmware needed. Build the emulator first (for shader_build_id.h),
 * then, from the top of the tree:
 *
 *   c++ -std=c++20 -I hw/arm/tegra2/ahb/gpu/third_party/yuzu/src \
 *       -I build/hw/arm/tegra2 ounce/tools/test_shader_cache.cpp \
 *       hw/arm/tegra2/ahb/gpu/core/disk_cache.cc \
 *       hw/arm/tegra2/ahb/gpu/core/shader_store.cc -o build/test_shader_cache
 *   build/test_shader_cache
 *
 * It works in a directory of its own under the system's temporary directory.
 */

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../../hw/arm/tegra2/ahb/gpu/core/disk_cache.h"
#include "../../hw/arm/tegra2/ahb/gpu/core/shader_store.h"

namespace fs = std::filesystem;
using namespace tegra_gpu;

namespace {

#define CHECK(x)                                                              \
    do {                                                                      \
        if (!(x)) {                                                           \
            std::fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #x); \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

using Bytes = std::vector<uint8_t>;
constexpr uint64_t kCap = 1u << 30;

std::unique_ptr<DiskCache> open(const fs::path &dir, const std::string &id = "test",
                                uint64_t cap = kCap)
{
    std::string error;
    auto cache = DiskCache::open(dir, id, cap, error);
    if (!cache) {
        std::fprintf(stderr, "open: %s\n", error.c_str());
        std::exit(1);
    }
    return cache;
}

Bytes payload(uint32_t n, size_t size = 40)
{
    Bytes b(size);
    for (size_t i = 0; i < size; i++) {
        b[i] = uint8_t(n * 31 + i);
    }
    return b;
}

/* Whether the record stored under hash @n is there, and what was stored. */
bool has(DiskCache &c, uint32_t n, size_t size = 40)
{
    bool wrong = false;
    const bool found = c.find(1, n, [&](const Bytes &b) {
        wrong |= b != payload(n, size);
        return true;
    });
    CHECK(!wrong);
    return found;
}

Bytes read_file(const fs::path &p)
{
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

void write_file(const fs::path &p, const Bytes &b)
{
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
}

fs::path fresh(const fs::path &root, const char *name)
{
    const fs::path dir = root / name;
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

void test_round_trip(const fs::path &root)
{
    const fs::path dir = fresh(root, "round");
    {
        auto c = open(dir);
        c->store(1, 7, payload(7));
        c->store(1, 8, payload(8, 100000));
        c->store(2, 7, payload(3));
        c->flush();
        CHECK(has(*c, 7)); /* readable by the writer too */
    }
    auto c = open(dir);
    CHECK(c->entries(1) == 2 && c->entries(2) == 1 && !c->damaged());
    CHECK(has(*c, 7) && has(*c, 8, 100000) && !has(*c, 9));
    /* Newest first, and on to older ones while refused. */
    c->store(1, 7, payload(100));
    c->flush();
    std::vector<Bytes> seen;
    CHECK(!c->find(1, 7, [&](const Bytes &b) {
        seen.push_back(b);
        return false;
    }));
    CHECK(seen.size() == 2 && seen[0] == payload(100) && seen[1] == payload(7));
}

/* A process killed at any moment leaves some prefix of the file. */
void test_truncation(const fs::path &root)
{
    const fs::path dir = fresh(root, "whole");
    std::vector<size_t> ends; /* of the header, then of each record */
    fs::path file;
    {
        auto c = open(dir);
        file = c->path();
        ends.push_back(fs::file_size(file));
        for (uint32_t i = 0; i < 4; i++) {
            c->store(1, i, payload(i));
            c->flush();
            ends.push_back(fs::file_size(file));
        }
    }
    const Bytes whole = read_file(file);
    for (size_t len = 0; len <= whole.size(); len++) {
        const fs::path cut = fresh(root, "cut");
        write_file(cut / file.filename(), Bytes(whole.begin(), whole.begin() + len));
        uint32_t complete = 0;
        while (complete < 4 && ends[complete + 1] <= len) {
            complete++;
        }
        {
            auto c = open(cut);
            for (uint32_t i = 0; i < 4; i++) {
                CHECK(has(*c, i) == (i < complete));
            }
            c->store(1, 50, payload(50));
        }
        /* What is appended after a torn record is found again. */
        auto c = open(cut);
        CHECK(has(*c, 50));
        for (uint32_t i = 0; i < 4; i++) {
            CHECK(has(*c, i) == (i < complete));
        }
    }
}

/* Any one damaged byte loses at most its own record, or the file if in the header. */
void test_bad_checksum(const fs::path &root)
{
    const fs::path dir = fresh(root, "flip");
    fs::path file;
    size_t header;
    {
        auto c = open(dir);
        file = c->path();
        header = fs::file_size(file);
        for (uint32_t i = 0; i < 3; i++) {
            c->store(1, i, payload(i));
        }
    }
    const Bytes whole = read_file(file);
    const size_t record = (whole.size() - header) / 3;
    for (size_t at = 0; at < whole.size(); at++) {
        Bytes bad = whole;
        bad[at] ^= 0x41;
        write_file(file, bad);
        auto c = open(dir);
        for (uint32_t i = 0; i < 3; i++) {
            const bool lost = at < header || (at - header) / record == i;
            CHECK(has(*c, i) == !lost);
        }
        CHECK(c->damaged() == (at >= header));
    }
}

void test_mismatch(const fs::path &root)
{
    const fs::path dir = fresh(root, "version");
    fs::path first;
    {
        auto c = open(dir, "build a\ndriver 1");
        first = c->path();
        c->store(1, 1, payload(1));
    }
    {
        auto c = open(dir, "build a\ndriver 2");
        CHECK(c->path() != first && !has(*c, 1));
    }
    {
        auto c = open(dir, "build a\ndriver 1");
        CHECK(has(*c, 1));
    }
    /* A file of another format version under our name is started over. */
    Bytes b = read_file(first);
    b[8]++;
    write_file(first, b);
    auto c = open(dir, "build a\ndriver 1");
    CHECK(!has(*c, 1) && !c->entries(1));
}

void test_cap(const fs::path &root)
{
    const fs::path dir = fresh(root, "cap");
    write_file(dir / "keep.txt", payload(1, 5000));
    write_file(dir / "t239-shaders-keep.t239sc", payload(1, 5000));
    fs::path old;
    {
        auto c = open(dir, "old build");
        old = c->path();
        c->store(1, 1, payload(1, 3000));
    }
    fs::last_write_time(old, fs::last_write_time(old) - std::chrono::hours(1));
    fs::path file;
    {
        auto c = open(dir, "new build", 2000);
        file = c->path();
        CHECK(!fs::exists(old)); /* over the cap: the older file goes */
        for (uint32_t i = 0; i < 100; i++) {
            c->store(1, i, payload(i));
            c->flush();
            CHECK(fs::file_size(file) <= 2000);
        }
        CHECK(has(*c, 99) && !has(*c, 0)); /* started over */
        c->store(1, 500, payload(500, 4000));
        c->flush();
        CHECK(!has(*c, 500, 4000));
    }
    CHECK(fs::file_size(dir / "keep.txt") == 5000);
    CHECK(fs::file_size(dir / "t239-shaders-keep.t239sc") == 5000);
}

constexpr uint32_t kPerWriter = 300;

void write_many(const fs::path &dir, uint32_t first)
{
    auto c = open(dir);
    for (uint32_t i = 0; i < kPerWriter; i++) {
        c->store(1, first + i, payload(first + i, 4000));
        if (i % 16 == 0) {
            c->flush();
        }
    }
}

void test_two_writers(const fs::path &root, const char *self)
{
    for (const bool processes : { false, true }) {
        const fs::path dir = fresh(root, "two");
        const auto run = [&](uint32_t first) {
            if (!processes) {
                write_many(dir, first);
                return;
            }
            std::string command = "\"\"" + fs::absolute(self).string() + "\" --write \"" +
                                  dir.string() + "\" " + std::to_string(first) + "\"";
#ifndef _WIN32
            command = command.substr(1, command.size() - 2);
#endif
            CHECK(std::system(command.c_str()) == 0);
        };
        std::thread a(run, 0u), b(run, 1000u);
        a.join();
        b.join();
        auto c = open(dir);
        CHECK(c->entries(1) == 2 * kPerWriter && !c->damaged());
        for (uint32_t i = 0; i < kPerWriter; i++) {
            CHECK(has(*c, i, 4000) && has(*c, 1000 + i, 4000));
        }
    }
}

Shader::Info some_info()
{
    Shader::Info info;
    info.uses_local_invocation_id = true;
    info.stores.mask.set(300);
    info.legacy_stores_mapping[Shader::IR::Attribute(3)] = Shader::IR::Attribute(40);
    info.constant_buffer_mask = 0x12;
    info.constant_buffer_used_sizes[1] = 0x340;
    info.uses_render_area = true;
    info.constant_buffer_descriptors = { { 1, 1 }, { 4, 2 } };
    info.storage_buffers_descriptors = { { 0, 0x310, 1, true } };
    Shader::TextureDescriptor t{};
    t.type = Shader::TextureType::ColorArray2D;
    t.cbuf_offset = 0x48;
    t.count = 1;
    info.texture_descriptors = { t, t };
    Shader::ImageDescriptor i{};
    i.is_written = true;
    info.image_descriptors = { i };
    return info;
}

void check_info(const Shader::Info &a, const Shader::Info &b)
{
    CHECK(a.uses_local_invocation_id == b.uses_local_invocation_id);
    CHECK(a.stores.mask == b.stores.mask);
    CHECK(a.legacy_stores_mapping == b.legacy_stores_mapping);
    CHECK(a.constant_buffer_mask == b.constant_buffer_mask);
    CHECK(a.constant_buffer_used_sizes == b.constant_buffer_used_sizes);
    CHECK(a.uses_render_area == b.uses_render_area);
    CHECK(a.constant_buffer_descriptors == b.constant_buffer_descriptors);
    CHECK(a.storage_buffers_descriptors == b.storage_buffers_descriptors);
    CHECK(a.texture_buffer_descriptors == b.texture_buffer_descriptors);
    CHECK(a.image_buffer_descriptors == b.image_buffer_descriptors);
    CHECK(a.texture_descriptors == b.texture_descriptors);
    CHECK(a.image_descriptors == b.image_descriptors);
}

void test_records()
{
    const Bytes key = payload(5, 200), other = payload(6, 200);
    GraphicsPipeline p;
    p.id = 0x1234567890ull;
    p.present = { true, false, false, false, true };
    p.glsl[0] = "#version 460\nvoid main(){}\n";
    p.glsl[4] = "fragment";
    p.info[0] = some_info();
    p.gs_output_vertices = 3;
    p.gs_output_topology = Shader::OutputTopology::LineStrip;
    const std::vector<TextureQuery> textures = {
        { { (4ull << 40) | 8, (4ull << 40) | 12 }, { 0, 20 }, TextureQuery::Kind::Integer, 1 },
    };
    const CbufValues values = { { (1ull << 32) | 0x20, 99 }, { 0x24, 0 } };
    const Bytes record = save_graphics_record(key, textures, values, p);

    std::vector<TextureQuery> t;
    CbufValues v;
    GraphicsPipeline q;
    CHECK(load_graphics_record(record, key, t, v, q));
    CHECK(t == textures && v == values && q.id == p.id && q.present == p.present);
    CHECK(q.glsl == p.glsl && q.gs_output_vertices == 3);
    CHECK(q.gs_output_topology == p.gs_output_topology);
    check_info(q.info[0], p.info[0]);
    check_info(q.info[4], p.info[4]);
    CHECK(save_graphics_record(key, t, v, q) == record);
    CHECK(!load_graphics_record(record, other, t, v, q));
    for (size_t len = 0; len < record.size(); len++) {
        GraphicsPipeline cut;
        CHECK(!load_graphics_record(Bytes(record.begin(), record.begin() + len), key, t, v, cut));
    }

    ComputePipeline c;
    c.id = 9;
    c.glsl = "compute";
    c.info = some_info();
    c.workgroup = { 8, 4, 1 };
    const Bytes compute = save_compute_record(key, values, c);
    ComputePipeline d;
    CHECK(load_compute_record(compute, key, v, d));
    CHECK(v == values && d.id == 9 && d.glsl == c.glsl && d.workgroup == c.workgroup);
    check_info(d.info, c.info);
    CHECK(!load_compute_record(compute, other, v, d));
    for (size_t len = 0; len < compute.size(); len++) {
        ComputePipeline cut;
        CHECK(!load_compute_record(Bytes(compute.begin(), compute.begin() + len), key, v, cut));
    }

    const Bytes program = save_program_record(1, 2, 0x8e21, payload(1, 64));
    uint32_t format = 0;
    Bytes binary;
    CHECK(load_program_record(program, 1, 2, format, binary));
    CHECK(format == 0x8e21 && binary == payload(1, 64));
    CHECK(!load_program_record(program, 1, 3, format, binary));
    CHECK(!load_program_record(Bytes(program.begin(), program.begin() + 20), 1, 2, format, binary));
    CHECK(shader_cache_identity("x") != shader_cache_identity("y"));
}

} // namespace

int main(int argc, char **argv)
{
    if (argc == 4 && !std::strcmp(argv[1], "--write")) {
        write_many(argv[2], uint32_t(std::atoi(argv[3])));
        return 0;
    }
    const fs::path root = fs::temp_directory_path() / "t239-test-shader-cache";
    fs::create_directories(root);
    test_round_trip(root);
    std::puts("round trip: ok");
    test_truncation(root);
    std::puts("truncation at every length: ok");
    test_bad_checksum(root);
    std::puts("every byte damaged: ok");
    test_mismatch(root);
    std::puts("identity and version mismatch: ok");
    test_cap(root);
    std::puts("size cap: ok");
    test_two_writers(root, argv[0]);
    std::puts("two writers (threads, processes): ok");
    test_records();
    std::puts("pipeline records: ok");
    fs::remove_all(root);
    return 0;
}
