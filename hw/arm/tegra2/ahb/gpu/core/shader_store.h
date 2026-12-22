/*
 * The shader cache's records: translations and host program binaries, as
 * bytes for DiskCache.
 *
 * A translation record starts with everything the translation read that is
 * known beforehand (@key: code, register state, sizes), compared byte for
 * byte, followed by what it asked for on the way (constant buffer values and
 * texture queries), which the caller has to check again.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "shader.h"

namespace tegra_gpu {

/* DiskCache record types. */
enum : uint32_t { kRecordGraphics = 1, kRecordCompute = 2, kRecordProgram = 3 };

using CbufValues = std::vector<std::pair<uint64_t, uint32_t>>;

/* What the cache files must agree on: this build, and @driver of the host GPU. */
std::string shader_cache_identity(const std::string &driver);

std::vector<uint8_t> save_graphics_record(const std::vector<uint8_t> &key,
                                          const std::vector<TextureQuery> &textures,
                                          const CbufValues &cbuf_values,
                                          const GraphicsPipeline &pipeline);
/* False if @record is of another key or malformed. */
bool load_graphics_record(const std::vector<uint8_t> &record, const std::vector<uint8_t> &key,
                          std::vector<TextureQuery> &textures, CbufValues &cbuf_values,
                          GraphicsPipeline &pipeline);

std::vector<uint8_t> save_compute_record(const std::vector<uint8_t> &key,
                                         const std::vector<TextureQuery> &textures,
                                         const CbufValues &cbuf_values,
                                         const ComputePipeline &pipeline);
bool load_compute_record(const std::vector<uint8_t> &record, const std::vector<uint8_t> &key,
                         std::vector<TextureQuery> &textures, CbufValues &cbuf_values,
                         ComputePipeline &pipeline);

/* @check tells apart sources whose pipeline ids collide. */
std::vector<uint8_t> save_program_record(uint64_t id, uint64_t check, uint32_t format,
                                         const std::vector<uint8_t> &binary);
bool load_program_record(const std::vector<uint8_t> &record, uint64_t id, uint64_t check,
                         uint32_t &format, std::vector<uint8_t> &binary);

} // namespace tegra_gpu
