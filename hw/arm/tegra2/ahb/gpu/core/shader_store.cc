/*
 * The shader cache's records, see shader_store.h.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "shader_store.h"

#include <cstring>
#include <type_traits>

#include "shader_build_id.h"
#include "snapshot.h"

namespace tegra_gpu {

namespace {

/*
 * Shader::Info is stored as its bytes, except for its containers. A member
 * that changes its size may be one of those: check save_info() and load_info(),
 * then update this.
 */
#if defined(__GLIBCXX__) && defined(__x86_64__)
static_assert(sizeof(Shader::Info) == 728, "Shader::Info changed, see above");
#endif

/* The byte ranges of Shader::Info around its map and before its vectors. */
struct InfoLayout {
    size_t map_begin, map_end, vectors;

    explicit InfoLayout(const Shader::Info &info)
    {
        const auto at = [&](const void *member) {
            return size_t(static_cast<const char *>(member) -
                          reinterpret_cast<const char *>(&info));
        };
        map_begin = at(&info.legacy_stores_mapping);
        map_end = map_begin + sizeof(info.legacy_stores_mapping);
        vectors = at(&info.constant_buffer_descriptors);
    }
};

template <typename T> void save_vector(SnapWriter &w, const std::vector<T> &v)
{
    static_assert(std::is_trivially_copyable_v<T>);
    w.u64(v.size());
    w.bytes(v.data(), v.size() * sizeof(T));
}

template <typename T> void load_vector(SnapReader &r, std::vector<T> &v)
{
    static_assert(std::is_trivially_copyable_v<T>);
    v.resize(r.count(4096, sizeof(T)));
    r.bytes(v.data(), v.size() * sizeof(T));
}

void save_info(SnapWriter &w, const Shader::Info &info)
{
    const InfoLayout layout(info);
    const char *base = reinterpret_cast<const char *>(&info);
    w.bytes(base, layout.map_begin);
    w.bytes(base + layout.map_end, layout.vectors - layout.map_end);
    w.u64(info.legacy_stores_mapping.size());
    for (const auto &[from, to] : info.legacy_stores_mapping) {
        w.u64(uint64_t(from));
        w.u64(uint64_t(to));
    }
    save_vector(w, info.constant_buffer_descriptors);
    save_vector(w, info.storage_buffers_descriptors);
    save_vector(w, info.texture_buffer_descriptors);
    save_vector(w, info.image_buffer_descriptors);
    save_vector(w, info.texture_descriptors);
    save_vector(w, info.image_descriptors);
}

void load_info(SnapReader &r, Shader::Info &info)
{
    const InfoLayout layout(info);
    char *base = reinterpret_cast<char *>(&info);
    r.bytes(base, layout.map_begin);
    r.bytes(base + layout.map_end, layout.vectors - layout.map_end);
    info.legacy_stores_mapping.clear();
    for (size_t n = r.count(4096, 16); n; n--) {
        const auto from = Shader::IR::Attribute(r.u64());
        info.legacy_stores_mapping[from] = Shader::IR::Attribute(r.u64());
    }
    load_vector(r, info.constant_buffer_descriptors);
    load_vector(r, info.storage_buffers_descriptors);
    load_vector(r, info.texture_buffer_descriptors);
    load_vector(r, info.image_buffer_descriptors);
    load_vector(r, info.texture_descriptors);
    load_vector(r, info.image_descriptors);
}

void save_string(SnapWriter &w, const std::string &s)
{
    w.u64(s.size());
    w.bytes(s.data(), s.size());
}

void load_string(SnapReader &r, std::string &s)
{
    s.resize(r.count(16u << 20));
    r.bytes(s.data(), s.size());
}

void save_key(SnapWriter &w, const std::vector<uint8_t> &key)
{
    w.u64(key.size());
    w.bytes(key.data(), key.size());
}

bool same_key(SnapReader &r, const std::vector<uint8_t> &key)
{
    if (r.u64() != key.size()) {
        return false;
    }
    std::vector<uint8_t> have(key.size());
    return r.bytes(have.data(), have.size()) && have == key;
}

void save_values(SnapWriter &w, const CbufValues &values)
{
    w.u64(values.size());
    for (const auto &[k, value] : values) {
        w.u64(k);
        w.u32(value);
    }
}

void load_values(SnapReader &r, CbufValues &values)
{
    values.resize(r.count(1u << 20, 12));
    for (auto &[k, value] : values) {
        k = r.u64();
        value = r.u32();
    }
}

} // namespace

std::string shader_cache_identity(const std::string &driver)
{
    return std::string("build " T239_SHADER_BUILD_ID " " __VERSION__ " info ") +
           std::to_string(sizeof(Shader::Info)) + "\n" + driver;
}

static void save_queries(SnapWriter &w, const std::vector<TextureQuery> &textures)
{
    w.u64(textures.size());
    for (const TextureQuery &q : textures) {
        w.u64(q.source[0]);
        w.u64(q.source[1]);
        w.u32(q.shift[0]);
        w.u32(q.shift[1]);
        w.u32(uint32_t(q.kind));
        w.u32(q.answer);
    }
}

static bool load_queries(SnapReader &r, std::vector<TextureQuery> &textures)
{
    textures.resize(r.count(1u << 16, 48));
    for (TextureQuery &q : textures) {
        q.source[0] = r.u64();
        q.source[1] = r.u64();
        q.shift[0] = r.u32();
        q.shift[1] = r.u32();
        const uint32_t kind = r.u32();
        q.kind = TextureQuery::Kind(kind);
        q.answer = r.u32();
        /* The stage indexes an array, and shifting by 32 or more is undefined. */
        if (kind > uint32_t(TextureQuery::Kind::Integer) || (q.source[0] >> 40) >= kNumHostStages ||
            (q.source[1] >> 40) >= kNumHostStages || q.shift[0] >= 32 || q.shift[1] >= 32) {
            return false;
        }
    }
    return true;
}

std::vector<uint8_t> save_graphics_record(const std::vector<uint8_t> &key,
                                          const std::vector<TextureQuery> &textures,
                                          const CbufValues &cbuf_values,
                                          const GraphicsPipeline &pipeline)
{
    SnapWriter w;
    save_key(w, key);
    save_queries(w, textures);
    save_values(w, cbuf_values);
    w.u64(pipeline.id);
    w.u32(pipeline.gs_output_vertices);
    w.u32(uint32_t(pipeline.gs_output_topology));
    for (uint32_t s = 0; s < kNumHostStages; s++) {
        w.boolean(pipeline.present[s]);
        if (pipeline.present[s]) {
            save_string(w, pipeline.glsl[s]);
            save_info(w, pipeline.info[s]);
        }
    }
    return w.take();
}

bool load_graphics_record(const std::vector<uint8_t> &record, const std::vector<uint8_t> &key,
                          std::vector<TextureQuery> &textures, CbufValues &cbuf_values,
                          GraphicsPipeline &pipeline)
{
    SnapReader r(record.data(), record.size());
    if (!same_key(r, key)) {
        return false;
    }
    if (!load_queries(r, textures)) {
        return false;
    }
    load_values(r, cbuf_values);
    for (const auto &[k, value] : cbuf_values) {
        if ((k >> 40) >= kNumHostStages) {
            return false;
        }
    }
    pipeline.id = r.u64();
    pipeline.gs_output_vertices = r.u32();
    pipeline.gs_output_topology = Shader::OutputTopology(r.u32());
    for (uint32_t s = 0; s < kNumHostStages; s++) {
        pipeline.present[s] = r.boolean();
        if (pipeline.present[s]) {
            load_string(r, pipeline.glsl[s]);
            load_info(r, pipeline.info[s]);
        }
    }
    return r.ok() && !r.left();
}

std::vector<uint8_t> save_compute_record(const std::vector<uint8_t> &key,
                                         const std::vector<TextureQuery> &textures,
                                         const CbufValues &cbuf_values,
                                         const ComputePipeline &pipeline)
{
    SnapWriter w;
    save_key(w, key);
    save_queries(w, textures);
    save_values(w, cbuf_values);
    w.u64(pipeline.id);
    w.u32s(pipeline.workgroup);
    save_string(w, pipeline.glsl);
    save_info(w, pipeline.info);
    return w.take();
}

bool load_compute_record(const std::vector<uint8_t> &record, const std::vector<uint8_t> &key,
                         std::vector<TextureQuery> &textures, CbufValues &cbuf_values,
                         ComputePipeline &pipeline)
{
    SnapReader r(record.data(), record.size());
    if (!same_key(r, key)) {
        return false;
    }
    if (!load_queries(r, textures)) {
        return false;
    }
    load_values(r, cbuf_values);
    pipeline.id = r.u64();
    r.u32s(pipeline.workgroup);
    load_string(r, pipeline.glsl);
    load_info(r, pipeline.info);
    return r.ok() && !r.left();
}

std::vector<uint8_t> save_program_record(uint64_t id, uint64_t check, uint32_t format,
                                         const std::vector<uint8_t> &binary)
{
    SnapWriter w;
    w.u64(id);
    w.u64(check);
    w.u32(format);
    w.bytes(binary.data(), binary.size());
    return w.take();
}

bool load_program_record(const std::vector<uint8_t> &record, uint64_t id, uint64_t check,
                         uint32_t &format, std::vector<uint8_t> &binary)
{
    SnapReader r(record.data(), record.size());
    if (r.u64() != id || r.u64() != check) {
        return false;
    }
    format = r.u32();
    binary.resize(r.left());
    r.bytes(binary.data(), binary.size());
    return r.ok() && !binary.empty();
}

} // namespace tegra_gpu
