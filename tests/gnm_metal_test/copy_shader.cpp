// SPDX-License-Identifier: GPL-2.0-or-later
#include "ps4_gnm_copy_shader.h"

#include <array>
#include <cstdio>

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (false)

int main() {
    constexpr uint64_t copy_hash = 0xfefebf9f;
    std::array<gcn_buffer_binding, 4> bindings{};
    bindings[0].type = GCN_BUFFER_FLATBUF;
    bindings[1].is_read = bindings[2].is_read = bindings[3].is_written = true;

    std::array<gcn_buffer_desc, 4> descriptors{};
    for (uint32_t i = 1; i < descriptors.size(); ++i) {
        descriptors[i].valid = true;
        descriptors[i].base_address = 0x10000 * i;
        descriptors[i].size_bytes = 96;
        descriptors[i].stride = i == 1 ? 12 : 16;
    }
    unsigned reads = 0;
    const auto read = [&](uint32_t index, gcn_buffer_desc& desc) {
        ++reads;
        desc = descriptors.at(index);
        return true;
    };
    ps4gnm::CopyShaderBuffers matched{};
    const auto match = [&](uint64_t hash, uint32_t x, uint32_t y, uint32_t z, uint64_t indirect) {
        return ps4gnm::MatchCopyShader(hash, x, y, z, indirect, bindings.data(), bindings.size(), read, matched);
    };
    CHECK(match(copy_hash, 8, 1, 1, 0));
    CHECK(reads == 3 && matched.control.base_address == descriptors[1].base_address &&
          matched.source.base_address == descriptors[2].base_address &&
          matched.destination.base_address == descriptors[3].base_address);
    CHECK(!match(copy_hash, 8, 2, 1, 0));
    CHECK(!match(copy_hash, 8, 1, 2, 0));
    CHECK(!match(copy_hash, 8, 1, 1, 1));
    CHECK(!match(copy_hash, 0, 1, 1, 0));
    CHECK(reads == 3);
    CHECK(!match(copy_hash, 9, 1, 1, 0));

    descriptors[1].stride = 16;
    CHECK(!match(copy_hash, 1, 1, 1, 0));
    descriptors[1].stride = 12;
    descriptors[3].stride = 8;
    CHECK(!match(copy_hash, 1, 1, 1, 0));
    descriptors[3].stride = 16;
    descriptors[3].valid = false;
    CHECK(!match(copy_hash, 1, 1, 1, 0));
    descriptors[3].valid = true;
    bindings[3].is_written = false;
    CHECK(!match(copy_hash, 1, 1, 1, 0));
    bindings[3].is_written = true;
    bindings[0].type = GCN_BUFFER_GUEST;
    bindings[0].is_read = true;
    CHECK(!match(copy_hash, 1, 1, 1, 0));
    bindings[0].type = GCN_BUFFER_FLATBUF;

    // Translate a different GCN program at the former address trigger. It has an
    // ordinary MSL kernel and must be rejected before the copy path reads any V#s.
    const uint32_t code[] = {0xbf800000, 0xbf810000}; // s_nop 0; s_endpgm
    gcn_runtime_info rt{};
    for (auto& dim : rt.cs.workgroup_size) dim = 1;
    gcn_compile_desc desc{};
    desc.hw_stage = GCN_HW_CS;
    desc.sw_stage = GCN_SW_COMPUTE;
    desc.code_addr = 0xdf920100;
    desc.code = code;
    desc.code_size = sizeof(code);
    desc.runtime = &rt;
    desc.flags = GCN_COMPILE_ALLOW_NO_FOOTER | GCN_COMPILE_EMIT_MSL;
    gcn_shader* shader = nullptr;
    char err[256] = {};
    if (gcn_compile(&desc, &shader, err, sizeof(err)) != GCN_OK) {
        std::fprintf(stderr, "translate foreign compute shader: %s\n", err);
        return 1;
    }
    gcn_shader_info info{};
    gcn_shader_get_info(shader, &info);
    const bool emitted_msl = gcn_shader_msl(shader) != nullptr;
    gcn_shader_destroy(shader);
    CHECK(emitted_msl && info.pgm_hash != copy_hash);
    reads = 0;
    CHECK(!match(info.pgm_hash, 8, 1, 1, 0));
    CHECK(reads == 0);
    return 0;
}
