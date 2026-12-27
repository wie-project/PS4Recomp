// SPDX-License-Identifier: GPL-2.0-or-later
// gnm-record: the guest shader records of a title (<title cache>/guest.rec, ps4_gnm_guest_record.h).
//   gnm-record merge [--lists] <out> <in>...   out = out (if it is there) and every in, each thing once, in the
//                                              order it was first used; --lists: without the game's programs and memory
//   gnm-record stat <file>                     what is in it, one name=value line
//   gnm-record list <file>                     shaders and pipelines in order of use
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "ps4_gnm_guest_record.h"

namespace pg = ps4gnm_guest;

static void Stat(const char* name, const pg::Contents& c) {
    size_t again = 0;
    for (const pg::Shader& s : c.shaders) again += s.code_addr && c.Code(s);
    printf("%s shaders=%zu translatable=%zu variants=%zu pipelines=%zu programs=%zu used=%zu damaged_bytes=%zu\n", name,
           c.shaders.size(), again, c.variants.size(), c.pipelines.size(), c.code.size(), c.uses.size(), c.damaged_bytes);
}

int main(int argc, char** argv) {
    const std::string what = argc > 1 ? argv[1] : "";
    if (what == "merge") {
        int i = 2;
        bool lists = false;
        if (i < argc && !strcmp(argv[i], "--lists")) lists = true, ++i;
        if (argc - i < 2) return fprintf(stderr, "usage: gnm-record merge [--lists] <out> <in>...\n"), 2;
        const std::string out = argv[i++];
        pg::Contents c;
        if (!pg::Merge(out, std::vector<std::string>(argv + i, argv + argc), lists, &c))
            return fprintf(stderr, "gnm-record: an input cannot be read, or %s not written\n", out.c_str()), 1;
        Stat(out.c_str(), c);
        return 0;
    }
    if ((what == "stat" || what == "list") && argc == 3) {
        pg::Contents c;
        if (!pg::Load(argv[2], &c)) return fprintf(stderr, "gnm-record: cannot read %s\n", argv[2]), 1;
        Stat(argv[2], c);
        if (what == "stat") return 0;
        std::vector<pg::Item> items;
        std::vector<std::string> names;
        const auto add = [&](const pg::Id& id, const std::string& name) {
            items.push_back({id, 0});
            names.push_back(name);
        };
        for (const pg::Shader& s : c.shaders)
            add(s.id, s.rt.hw_stage == GCN_HW_PS ? "pixel shader" : s.rt.hw_stage == GCN_HW_CS ? "compute shader" : "vertex shader");
        for (const pg::Variant& v : c.variants) add(v.id, v.expand ? "expansion" : "capture");
        for (const pg::Pipeline& p : c.pipelines) add(p.id, p.kind == 'c' ? "compute pipeline" : "render pipeline");
        for (size_t i : pg::Order(items, c.uses, 0)) {
            auto u = c.uses.find(items[i].id);
            printf("%016llx %-16s %8.1f s %6u sessions\n", (unsigned long long)items[i].id.a, names[i].c_str(),
                   u == c.uses.end() ? -1.0 : u->second.seconds, u == c.uses.end() ? 0 : u->second.sessions);
        }
        return 0;
    }
    return fprintf(stderr, "usage: gnm-record merge|stat|list ...\n"), 2;
}
