// SPDX-License-Identifier: GPL-2.0-or-later
// Shaders and pipelines by what the game says they are (ps4_gnm_guest_key.h, ps4_gnm_guest_record.h), and the
// caches below (library store, pipeline archive): what may change without compiling anything again, and that
// nothing recorded or compiled is lost. Run by TestMetalGuestRecord (pkg/runtime) with a scratch directory.
// Built with GCN_LIB=1 (and the recompiler's library), it also translates a recorded shader again.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <dirent.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "archive_probe.h"
#include "ps4_gnm_compile_options.h"
#include "ps4_gnm_guest_record.h"
#include "ps4_gnm_library_store.h"
#include "ps4_gnm_pipeline_archive.h"
#include "ps4_gnm_pipeline_state.h"
#include "ps4_gnm_prepare.h"

namespace {

namespace pg = ps4gnm_guest;
namespace ls = ps4gnm_lib_store;
namespace pr = ps4gnm_prepare;
namespace ar = ps4gnm_pso_archive;
namespace st = ps4gnm_pipeline_state;

int g_failed = 0, g_checks = 0;
void Check(bool ok, const std::string& what) {
    ++g_checks;
    if (ok) return;
    fprintf(stderr, "FAIL: %s\n", what.c_str());
    g_failed = 1;
}

std::string g_dir;
std::string Path(const char* name) { return g_dir + "/" + name; }
std::string Sub(const char* name) {
    const std::string p = Path(name);
    mkdir(p.c_str(), 0755);
    return p;
}

std::vector<uint8_t> Bytes(const std::string& path) {
    std::vector<uint8_t> b;
    pr::ReadFile(path, &b);
    return b;
}
void WriteBytes(const std::string& path, const std::vector<uint8_t>& b) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fwrite(b.data(), 1, b.size(), f);
    fclose(f);
}

gcn_runtime_info Rt(uint32_t hw, uint32_t sw, uint8_t fill = 0) {
    gcn_runtime_info rt;
    memset((void*)&rt, fill, sizeof(rt)); // what is not set below is padding or leftovers
    // every field of every stage that counts, 0, whatever the fill
    for (uint32_t s : {(uint32_t)GCN_HW_VS, (uint32_t)GCN_HW_PS, (uint32_t)GCN_HW_CS}) {
        rt.hw_stage = s;
        rt.sw_stage = s == GCN_HW_VS ? (uint32_t)GCN_SW_VERTEX : s == GCN_HW_PS ? (uint32_t)GCN_SW_FRAGMENT : (uint32_t)GCN_SW_COMPUTE;
        rt.fs.num_inputs = 32;
        pg::ForEachField(rt, [&](const char* n, auto& v) {
            if (strcmp(n, "hw_stage") && strcmp(n, "sw_stage") && strcmp(n, "fs.num_inputs")) v = 0;
        });
    }
    rt.hw_stage = hw;
    rt.sw_stage = sw;
    rt.fs.num_inputs = 2;
    return rt;
}

pg::Id IdOf(const gcn_runtime_info& rt, uint64_t spec = 7, uint64_t code = 1) {
    const uint64_t h[2] = {code, code * 3};
    return pg::ShaderId(h, 256, rt, spec);
}

pg::Shader MakeShader(uint32_t n, uint32_t hw = GCN_HW_PS) {
    pg::Shader s;
    s.code_hash[0] = 1000 + n;
    s.code_hash[1] = 2000 + n;
    s.code_size = 64;
    s.rt = Rt(hw, hw == GCN_HW_PS ? GCN_SW_FRAGMENT : GCN_SW_COMPUTE);
    s.spec = n;
    s.code_addr = 0x100000 + n * 0x100;
    s.id = pg::ShaderId(s.code_hash, s.code_size, s.rt, s.spec);
    return s;
}
std::vector<uint8_t> CodeOf(uint32_t n) { return std::vector<uint8_t>(64, (uint8_t)n); }

// ---- 1. Keys ----
void TestShaderIds() {
    const struct {
        uint32_t hw, sw;
        const char* name;
    } stages[] = {{GCN_HW_VS, GCN_SW_VERTEX, "VS"}, {GCN_HW_PS, GCN_SW_FRAGMENT, "PS"}, {GCN_HW_CS, GCN_SW_COMPUTE, "CS"}};
    std::set<pg::Id> all;
    for (const auto& sg : stages) {
        const std::string in = std::string(" (") + sg.name + ")";
        const gcn_runtime_info base = Rt(sg.hw, sg.sw);
        const pg::Id id = IdOf(base);
        Check((bool)id && all.insert(id).second, "a stage has its own id" + in);
        Check(IdOf(Rt(sg.hw, sg.sw, 0xAA)) == id, "padding and leftovers do not count" + in);
        gcn_runtime_info rt = base;
        if (auto* b = pg::BorderTable(rt, 0)) *b = 0x123456789000;
        Check(IdOf(rt) == id, "the border color table's address does not count" + in);
        rt = base;
        rt.gs.vs_copy_addr = 0x8000;
        rt.gs.mode = 3;
        rt.es.vertex_data_size = 16;
        rt.ls.ls_stride = 4;
        Check(IdOf(rt) == id, "other stages' state does not count" + in);
        rt = base;
        rt.fs.inputs[2].param_index = 9; // num_inputs is 2
        Check(IdOf(rt) == id, "a pixel shader input past the last does not count" + in);
        if (sg.hw != GCN_HW_CS) {
            rt = base;
            rt.cs.workgroup_size[0] = 64;
            Check(IdOf(rt) == id, "compute state does not count" + in);
        }
        // every field that counts makes another id, all different
        size_t fields = 0;
        pg::ForEachField(base, [&](const char*, const auto&) { ++fields; });
        for (size_t k = 0; k < fields; ++k) {
            rt = base;
            size_t i = 0;
            std::string name;
            pg::ForEachField(rt, [&](const char* n, auto& v) {
                if (i++ != k) return;
                name = n;
                if (name == "hw_stage" || name == "sw_stage" || name == "fs.num_inputs") return;
                v = 1;
            });
            if (name == "hw_stage" || name == "sw_stage" || name == "fs.num_inputs") continue;
            Check(all.insert(IdOf(rt)).second, name + " counts" + in);
        }
        Check(all.insert(IdOf(base, 8)).second, "the specialization counts" + in);
        Check(all.insert(IdOf(base, 7, 2)).second, "the program counts" + in);
        const uint64_t h[2] = {1, 3};
        Check(all.insert(pg::ShaderId(h, 256, base, 7, 1)).second, "a twin of another text has its own id" + in);
        Check(all.insert(pg::ShaderId(h, 260, base, 7)).second, "the program's size counts" + in);
    }
    // The ids of every build and source tree: if these change, every record there is starts anew (kIdVersion).
    const uint64_t golden[3] = {0xeb572d10682af418ull, 0xe31f68a35a289ee7ull, 0xa5bda94399a0afa7ull};
    for (int i = 0; i < 3; ++i) {
        gcn_runtime_info rt = Rt(stages[i].hw, stages[i].sw);
        rt.num_user_data = 5;
        const pg::Id id = IdOf(rt);
        char hex[64];
        snprintf(hex, sizeof(hex), "0x%016llxull", (unsigned long long)(id.a ^ id.b));
        Check((id.a ^ id.b) == golden[i], std::string("the id of a ") + stages[i].name + " is what it always was: " + hex);
    }
    gcn_runtime_info a = Rt(GCN_HW_PS, GCN_SW_FRAGMENT), b = a;
    b.fs.mrtz_mask = 1;
    b.fs.color_buffers[0].num_format = 9;
    const std::string d = pg::FieldDiff(a, b);
    Check(d.find("fs.mrtz_mask 0 -> 1") != std::string::npos && d.find("fs.color[0].num_format 0 -> 9") != std::string::npos,
          "differing fields are named: " + d);
    Check(pg::FieldDiff(a, a).empty(), "no difference, nothing named");
    b.fs.num_inputs = 3;
    b.fs.inputs[2].is_flat = 1;
    Check(pg::FieldDiff(a, b).find("fs.inputs[2].is_flat 0 -> 1") != std::string::npos, "a field only one side has is named");
    Check(pg::FieldDiff(b, a).find("fs.inputs[2].is_flat 1 -> 0") != std::string::npos, "and the other way around");
}

void TestPipelineIds() {
    const pg::Id v{1, 2}, p{3, 4};
    std::set<pg::Id> all;
    Check(all.insert(pg::PipelineId('r', v, p, "abcd", 4)).second, "pipeline id");
    Check(!all.insert(pg::PipelineId('r', v, p, "abcd", 4)).second, "the same state, the same id");
    Check(all.insert(pg::PipelineId('r', v, p, "abce", 4)).second, "the state counts");
    Check(all.insert(pg::PipelineId('r', p, v, "abcd", 4)).second, "which shader is which counts");
    Check(all.insert(pg::PipelineId('r', v, {}, "abcd", 4)).second, "no pixel shader is another pipeline");
    Check(all.insert(pg::PipelineId('c', v, p, "abcd", 4)).second, "the kind counts");
    Check(all.insert(pg::PipelineId('r', v, p, "abc", 3)).second, "the length counts");
}

// ---- 2. The record ----
void TestRecord() {
    const std::string f = Path("a.rec");
    pg::Shader s = MakeShader(1);
    s.reads = {{0x5000, {1, 2, 3}}, {0x6000, {4}}};
    s.ud[3] = 42;
    if (auto* b = pg::BorderTable(s.rt, 0)) *b = 0x777000;
    s.rt.fs.inputs[1].is_flat = 1;
    s.id = pg::ShaderId(s.code_hash, s.code_size, s.rt, s.spec);
    s.pool = {pg::Id{9, 9}};
    pg::Pipeline p;
    p.vs = s.id;
    p.rest = "state";
    p.id = pg::PipelineId('r', p.vs, p.ps, p.rest.data(), p.rest.size());
    {
        pg::Recorder r;
        Check(r.Open(f, 11), "record opened");
        Check(!r.Known(s.id), "nothing known yet");
        r.Add(s, CodeOf(1).data(), 64);
        r.Add(s, CodeOf(1).data(), 64);
        Check(r.Known(s.id), "known at once");
        r.AddPipeline(p);
        r.AddPipeline(p);
        r.Used('s', s.id);
        r.Used('s', s.id);
        r.Used('p', p.id);
        Check(r.SetText(s.id, {5, 6, 7, 2}), "a text");
        Check(r.SetText(s.id, {5, 6, 7, 2}), "the same text again");
        Check(!r.SetText(s.id, {8, 6, 7, 2}), "another text of the same shader is told");
    } // not closed cleanly on purpose elsewhere (TestKilled)
    pg::Contents c;
    Check(pg::Load(f, &c), "loaded");
    Check(c.records == 6 && c.damaged_bytes == 0 && c.duplicates == 0,
          "each thing once: " + std::to_string(c.records) + " records");
    Check(c.shaders.size() == 1 && c.pipelines.size() == 1 && c.uses.size() == 2, "shader, pipeline, uses");
    if (c.shaders.size() != 1 || c.pipelines.size() != 1) return;
    const pg::Shader& t = c.shaders[0];
    Check(t.id == s.id && t.code_addr == s.code_addr && t.ud[3] == 42 && (!pg::BorderTable(t.rt, 0) || *pg::BorderTable(t.rt, 0) == 0x777000) &&
              t.rt.fs.inputs[1].is_flat == 1 && t.rt.fs.num_inputs == 2 && t.spec == 1,
          "the shader's state survives");
    Check(t.reads.size() == 2 && t.reads[0].addr == 0x5000 && t.reads[0].bytes == std::vector<uint8_t>({1, 2, 3}) &&
              t.reads[1].bytes.size() == 1,
          "the memory it read survives");
    Check(t.pool == s.pool, "what it was translated beside survives");
    Check(c.Code(t) && *c.Code(t) == CodeOf(1), "the program survives");
    Check(c.pipelines[0].rest == "state" && c.pipelines[0].vs == s.id, "the pipeline survives");
    Check(c.uses[s.id].order == 0 && c.uses[p.id].order == 1 && c.uses[p.id].kind == 'p', "in order of use");
    Check(c.texts[11][s.id].h1 == 5, "the text of this build");
    {
        pg::Recorder r;
        r.Open(f, 12); // another build of the translator
        pg::TextKey k;
        Check(!r.Text(s.id, &k), "another build's texts are not this one's");
        Check(r.SetText(s.id, {8, 6, 7, 2}), "which may differ");
        Check(r.Known(s.id), "the shader is known to every build");
        r.Add(s, CodeOf(1).data(), 64);
        r.Used('s', s.id);
    }
    pg::Contents c2;
    pg::Load(f, &c2);
    Check(c2.shaders.size() == 1 && c2.texts.size() == 2 && c2.uses[s.id].sessions == 2, "a second session adds its use only");
    pg::Contents none;
    Check(!pg::Load(Path("none.rec"), &none), "a missing file is none");
    pg::Recorder closed;
    closed.Add(s, nullptr, 0);
    closed.Used('s', s.id);
    Check(!closed.Enabled() && closed.SetText(s.id, {1, 1, 1, 1}), "a recorder that is not open does nothing");
}

void TestDamage() {
    const std::string f = Path("d.rec");
    {
        pg::Recorder r;
        r.Open(f, 1);
        for (uint32_t i = 0; i < 20; ++i) r.Add(MakeShader(i), CodeOf(i).data(), 64);
    }
    const std::vector<uint8_t> whole = Bytes(f);
    pg::Contents all;
    pg::Parse(whole.data(), whole.size(), &all);
    Check(all.shaders.size() == 20 && all.code.size() == 20, "twenty shaders");
    // cut off anywhere: what is before stays, and the rest appended after it is read
    bool cuts = true, appends = true;
    for (size_t n = 0; n < whole.size(); n += 37) {
        pg::Contents c;
        pg::Parse(whole.data(), n, &c);
        cuts = cuts && c.shaders.size() <= 20 && c.records <= all.records;
        std::vector<uint8_t> b(whole.begin(), whole.begin() + (ptrdiff_t)n);
        b.insert(b.end(), whole.begin(), whole.end()); // a later session
        pg::Contents d;
        pg::Parse(b.data(), b.size(), &d);
        appends = appends && d.shaders.size() == 20 && d.code.size() == 20;
    }
    Check(cuts, "a cut-off file is read up to the cut");
    Check(appends, "records after a cut-off one are read");
    // one damaged byte costs one record at most
    bool one = true;
    for (size_t at = 0; at < whole.size(); at += 53) {
        std::vector<uint8_t> b = whole;
        b[at] ^= 0x5A;
        pg::Contents c;
        pg::Parse(b.data(), b.size(), &c);
        one = one && c.records >= all.records - 1;
    }
    Check(one, "a damaged byte costs one record at most");
    // sizes that run over the end, and noise
    std::vector<uint8_t> noise(4096);
    for (size_t i = 0; i < noise.size(); ++i) noise[i] = (uint8_t)(i * 167 + (i >> 5));
    memcpy(noise.data() + 64, "PGR1\x02\x00\x00\x00\xff\xff\xff\x7f", 12);
    pg::Contents c;
    pg::Parse(noise.data(), noise.size(), &c);
    Check(c.records == 0, "noise is no record");
    // a well-formed record whose id does not belong to its contents (another identity version)
    pg::Contents odd;
    pg::Shader bad = MakeShader(3);
    bad.id = pg::Id{1, 1};
    odd.shaders.push_back(bad);
    odd.shader_at[bad.id] = 0;
    const std::vector<uint8_t> sb = pg::Serialize(odd);
    pg::Contents back;
    pg::Parse(sb.data(), sb.size(), &back);
    Check(back.shaders.empty() && back.records == 1, "a record of another identity version is left out");
}

// Vertex shaders made of others, and pipelines that cannot be made.
void TestVariantsAndFailures() {
    const std::string f = Path("v.rec");
    std::set<pg::Id> ids;
    const pg::Id base = MakeShader(1).id;
    for (bool expand : {false, true})
        for (bool tri : {false, true})
            for (uint64_t loc : {0ull, 5ull})
                for (uint32_t bary : {0u, 3u}) ids.insert(pg::VariantId(base, expand, tri, loc, bary));
    Check(ids.size() == 16 && !ids.count(base), "everything that makes another variant counts");
    Check(pg::VariantId(MakeShader(2).id, false, false, 0, 0) != pg::VariantId(base, false, false, 0, 0), "and what it is made of");
    pg::Variant v;
    v.base = base;
    v.expand = v.triangles = true;
    v.locations = 5;
    v.barycentrics = 3;
    v.id = pg::VariantId(v.base, true, true, 5, 3);
    pg::Pipeline p;
    p.vs = v.id;
    p.rest = "x";
    p.id = pg::PipelineId('r', p.vs, p.ps, p.rest.data(), 1);
    {
        pg::Recorder r;
        r.Open(f, 1);
        r.AddVariant(v);
        r.AddVariant(v);
        r.AddVariant(pg::Variant{});
        r.AddPipeline(p);
        r.SetFailed(p.id, false); // it never failed: nothing to say
        r.SetFailed(p.id, true);
        r.SetFailed(p.id, true);
    }
    pg::Contents c;
    pg::Load(f, &c);
    Check(c.variants.size() == 1 && c.variants[0].id == v.id && c.variants[0].expand && c.variants[0].triangles &&
              c.variants[0].locations == 5 && c.variants[0].barycentrics == 3,
          "the variant survives");
    Check(c.records == 3 && c.texts[1][p.id].stage == pg::kFailed, "a pipeline that cannot be made is remembered, once");
    {
        pg::Recorder r;
        r.Open(f, 1);
        r.SetFailed(p.id, false);
        pg::TextKey t;
        Check(r.Text(p.id, &t) && t.stage != pg::kFailed, "until it can");
        r.SetFailed(base, true);
        Check(r.SetText(base, {4, 4, 4, 1}) && r.Text(base, &t) && t.h1 == 4 && t.stage == 1, "a shader that could not be made, made by play");
        Check(!r.SetText(base, {5, 4, 4, 1}) && r.Text(base, &t) && t.h1 == 4, "and no other text of it after that");
    }
    pg::Contents d;
    pg::Load(f, &d);
    Check(d.texts[1][p.id].stage != pg::kFailed && d.texts.count(2) == 0, "which is remembered too, for this build only");
    pg::Contents m;
    Check(pg::Merge(Path("v2.rec"), {f}, true, &m) && m.variants.size() == 1, "variants are merged");
    pg::Contents l;
    pg::Load(Path("v2.rec"), &l);
    Check(l.variants.size() == 1 && l.pipelines.size() == 1, "and listed");
}

// Years of sessions do not make the file grow for ever.
void TestCompact() {
    const std::string f = Path("old.rec");
    pg::Contents c;
    for (uint32_t i = 0; i < 50; ++i) {
        const pg::Shader s = MakeShader(i);
        c.shader_at[s.id] = c.shaders.size();
        c.code[pg::Id{s.code_hash[0], s.code_hash[1]}] = CodeOf(i);
        c.shaders.push_back(s);
        pg::Use u;
        u.id = s.id;
        u.order = i;
        u.seconds = (float)i;
        u.sessions = 1;
        c.uses[s.id] = u;
    }
    const std::vector<uint8_t> one = pg::Serialize(c);
    std::vector<uint8_t> many;
    for (int i = 0; i < 150; ++i) many.insert(many.end(), one.begin(), one.end());
    WriteBytes(f, many);
    {
        // another process has it open: it is left alone
        int fd[2], rc = 0;
        (void)!pipe(fd);
        const pid_t pid = fork();
        if (pid == 0) {
            close(fd[0]);
            pg::Recorder r;
            r.Open(f, 1);
            (void)!write(fd[1], "x", 1);
            usleep(300000);
            r.Add(MakeShader(77), CodeOf(77).data(), 64);
            _exit(0);
        }
        char x;
        close(fd[1]);
        (void)!read(fd[0], &x, 1);
        close(fd[0]);
        pg::Recorder r;
        Check(r.Open(f, 1), "opened beside another process");
        r.Add(MakeShader(78), CodeOf(78).data(), 64);
        waitpid(pid, &rc, 0);
        r.Close();
        pg::Contents d;
        pg::Load(f, &d);
        Check(d.shaders.size() == 52 && d.damaged_bytes == 0, "and nothing of either is lost: " + std::to_string(d.shaders.size()));
    }
    WriteBytes(f, many);
    {
        pg::Recorder r;
        Check(r.Open(f, 1) && r.Known(MakeShader(49).id), "opened alone");
        r.Add(MakeShader(79), CodeOf(79).data(), 64);
    }
    const size_t size = Bytes(f).size();
    Check(size < one.size() * 2, "a file of repetitions is written anew: " + std::to_string(many.size()) + " -> " + std::to_string(size));
    pg::Contents d;
    pg::Load(f, &d);
    Check(d.shaders.size() == 51 && d.code.size() == 51 && d.uses[MakeShader(3).id].sessions == 150 && d.uses[MakeShader(3).id].order == 3,
          "without losing anything");
    // texts of many builds: this one's stay
    for (uint64_t abi = 1; abi <= 8; ++abi) {
        pg::Recorder r;
        r.Open(f, abi);
        r.SetText(MakeShader(3).id, {abi, 1, 1, 1});
        r.SetText(MakeShader(4).id, {abi, 2, 1, 1});
    }
    pg::Recorder r;
    r.Open(f, 8);
    pg::TextKey t;
    Check(r.Text(MakeShader(4).id, &t) && t.h1 == 8, "this build's texts stay");
    r.Close();
    pg::Contents e;
    pg::Load(f, &e);
    Check(e.texts.size() < 8 && e.shaders.size() == 51, "those of older ones go");
}

// Records in a child that is killed, or in several at once.
void TestKilled() {
    const std::string f = Path("k.rec");
    const pid_t pid = fork();
    if (pid == 0) {
        pg::Recorder r;
        r.Open(f, 1);
        for (uint32_t i = 0; i < 100; ++i) {
            r.Add(MakeShader(i), CodeOf(i).data(), 64);
            r.Used('s', MakeShader(i).id);
        }
        kill(getpid(), SIGKILL);
        _exit(1);
    }
    int rc = 0;
    waitpid(pid, &rc, 0);
    Check(WIFSIGNALED(rc) && WTERMSIG(rc) == SIGKILL, "the session was killed");
    pg::Contents c;
    pg::Load(f, &c);
    Check(c.shaders.size() == 100 && c.code.size() == 100 && c.uses.size() == 100 && c.damaged_bytes == 0,
          "a killed session loses nothing");

    const std::string g = Path("many.rec");
    std::vector<pid_t> kids;
    for (int k = 0; k < 4; ++k) {
        const pid_t q = fork();
        if (q == 0) {
            pg::Recorder r;
            r.Open(g, 1);
            for (uint32_t i = 0; i < 300; ++i) r.Add(MakeShader((uint32_t)k * 1000 + i % 400), CodeOf(i).data(), 64);
            r.Close();
            _exit(0);
        }
        kids.push_back(q);
    }
    for (pid_t q : kids) waitpid(q, &rc, 0);
    pg::Contents m;
    pg::Load(g, &m);
    Check(m.shaders.size() == 1200 && m.damaged_bytes == 0,
          "four processes record at once: " + std::to_string(m.shaders.size()) + " shaders, " + std::to_string(m.damaged_bytes));
}

void TestMerge() {
    const std::string a = Path("m1.rec"), b = Path("m2.rec"), out = Path("out.rec");
    {
        pg::Recorder r;
        r.Open(a, 1);
        for (uint32_t i : {1u, 2u, 3u}) r.Add(MakeShader(i), CodeOf(i).data(), 64), r.Used('s', MakeShader(i).id);
    }
    {
        pg::Recorder r;
        r.Open(b, 2);
        for (uint32_t i : {3u, 4u}) r.Add(MakeShader(i), CodeOf(i).data(), 64), r.Used('s', MakeShader(i).id);
        r.SetText(MakeShader(4).id, {1, 2, 3, 2});
    }
    pg::Contents m;
    Check(pg::Merge(out, {a, b}, false, &m), "merged");
    Check(m.shaders.size() == 4 && m.code.size() == 4, "the union");
    Check(m.uses[MakeShader(3).id].sessions == 2 && m.uses[MakeShader(3).id].order == 0, "sessions add up, the earliest use counts");
    const std::vector<uint8_t> first = Bytes(out);
    Check(pg::Merge(out, {}, false, &m) && Bytes(out) == first, "merging nothing changes nothing");
    pg::Contents c;
    pg::Load(out, &c);
    Check(c.shaders.size() == 4 && c.texts.empty(), "the merged list has no texts: each build makes its own");
    Check(!pg::Merge(out, {Path("none.rec")}, false, nullptr) && Bytes(out) == first, "a missing input leaves the list as it was");
    pg::Contents cm;
    for (int i = 0; i < 3; ++i) pg::Load(out, &cm);
    Check(cm.shaders.size() == 4 && cm.records == 3 * c.records, "the same list three times is one list");

    // lists only: nothing of the game in it
    pg::Shader s = MakeShader(50);
    s.reads = {{0x5000, std::vector<uint8_t>(16, 0xEE)}};
    {
        pg::Recorder r;
        r.Open(a, 1);
        r.Add(s, std::vector<uint8_t>(64, 0xDD).data(), 64);
    }
    const std::string lists = Path("lists.rec");
    Check(pg::Merge(lists, {a}, true, nullptr), "lists");
    const std::vector<uint8_t> lb = Bytes(lists);
    const auto holds = [&](uint8_t v) {
        size_t run = 0;
        for (uint8_t x : lb)
            if ((run = x == v ? run + 1 : 0) >= 12) return true;
        return false;
    };
    Check(!holds(0xDD) && !holds(0xEE), "a list holds no program and no memory");
    pg::Contents lc;
    pg::Load(lists, &lc);
    Check(lc.shaders.size() == 4 && lc.code.empty() && lc.shader_at.count(s.id), "and still names every shader");
    Check(pg::Merge(lists, {a}, false, &lc) && lc.shaders.size() == 4 && lc.Code(lc.shaders[lc.shader_at[s.id]]) &&
              lc.shaders[lc.shader_at[s.id]].reads.size() == 1,
          "a full record merged into a list completes it");
}

void TestOrder() {
    std::unordered_map<pg::Id, pg::Use, pg::IdHash> uses;
    const auto use = [&](uint64_t id, uint32_t order, float seconds) {
        pg::Use u;
        u.id = {id, id};
        u.order = order;
        u.seconds = seconds;
        uses[u.id] = u;
    };
    use(1, 0, 0.5f);
    use(2, 1, 1.0f);
    use(3, 2, 40.0f);
    use(4, 3, 30.0f);
    std::vector<pg::Item> items = {{{9, 9}, 999}, {{1, 1}, 10}, {{3, 3}, 500}, {{2, 2}, 100}, {{4, 4}, 5}, {{8, 8}, 1}};
    const std::vector<size_t> o = pg::Order(items, uses);
    Check(o == std::vector<size_t>({3, 1, 4, 2, 0, 5}),
          "the first seconds' biggest first, then by first use, then the unused in file order");
    Check(pg::Order({}, uses).empty(), "nothing to order");
    Check(pg::Order(items, {}) == std::vector<size_t>({0, 1, 2, 3, 4, 5}), "nothing used: file order");
}

bool FromMemory(void* ctx, uint64_t addr, void* dst, uint64_t n) {
    const auto& m = *(const std::vector<uint8_t>*)ctx;
    if (addr < 0x1000 || addr + n > 0x1000 + m.size()) return false;
    memcpy(dst, m.data() + (addr - 0x1000), n);
    return true;
}

void TestTrace() {
    std::vector<uint8_t> mem(0x400);
    for (size_t i = 0; i < mem.size(); ++i) mem[i] = (uint8_t)(i * 7);
    pg::Tracer t;
    t.read = FromMemory;
    t.ctx = &mem;
    uint8_t b[64];
    Check(pg::Tracer::Fn(&t, 0x1000, b, 16) && b[1] == 7, "a traced read reads");
    pg::Tracer::Fn(&t, 0x1010, b, 16);  // adjoining
    pg::Tracer::Fn(&t, 0x1008, b, 16);  // overlapping
    pg::Tracer::Fn(&t, 0x1100, b, 8);
    pg::Tracer::Fn(&t, 0x1104, b, 2);   // inside
    pg::Tracer::Fn(&t, 0x1200, b, 32);  // the program
    Check(!pg::Tracer::Fn(&t, 0x2000, b, 4), "a failing read fails");
    pg::Shader s = MakeShader(1);
    s.code_addr = 0x1200;
    s.code_size = 0x100;
    s.reads = t.Take(s.code_addr, s.code_size);
    Check(s.reads.size() == 2 && s.reads[0].addr == 0x1000 && s.reads[0].bytes.size() == 32 && s.reads[1].bytes.size() == 8,
          "reads are joined, the program's left out");
    const std::vector<uint8_t> code(mem.begin() + 0x200, mem.begin() + 0x300);
    pg::Replay r;
    r.s = &s;
    r.code = &code;
    Check(pg::Replay::Fn(&r, 0x1004, b, 20) && !memcmp(b, mem.data() + 4, 20), "a read over two traced ones is answered");
    Check(pg::Replay::Fn(&r, 0x1204, b, 8) && !memcmp(b, mem.data() + 0x204, 8), "and one of the program");
    Check(!pg::Replay::Fn(&r, 0x1ff0, b, 4) && !pg::Replay::Fn(&r, 0x101c, b, 8) && r.missing == 2, "what was not read fails");
    Check(!pg::Replay::Fn(&r, ~0ull - 2, b, 16), "an address at the end of memory fails");
    pg::Tracer big;
    big.read = [](void*, uint64_t, void*, uint64_t) { return true; };
    std::vector<uint8_t> mb(1 << 20);
    for (int i = 0; i < 6; ++i) pg::Tracer::Fn(&big, 0x10000000ull * (uint64_t)i, mb.data(), mb.size());
    Check(big.over && big.spans.empty(), "a translation that reads megabytes is not kept");
}

void TestNearest() {
    pg::Recorder r;
    r.Open(Path("n.rec"), 1);
    pg::Shader s = MakeShader(1);
    r.Add(s, CodeOf(1).data(), 64);
    Check(r.Nearest(MakeShader(2)) == "new program", "a new program");
    pg::Shader t = s;
    t.rt.fs.mrtz_mask = 3;
    t.id = pg::ShaderId(t.code_hash, t.code_size, t.rt, t.spec);
    const std::string w = r.Nearest(t);
    Check(w.find("fs.mrtz_mask 0 -> 3") != std::string::npos, "the field a new permutation differs in: " + w);
    t.spec = 99;
    t.rt = s.rt;
    t.id = pg::ShaderId(t.code_hash, t.code_size, t.rt, t.spec);
    Check(r.Nearest(t).find("specialization") != std::string::npos, "or its resources");
    Check(r.Nearest(s).find("not prepared") != std::string::npos, "a recorded one");
}

double Now() { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
size_t Footprint() {
    task_vm_info_data_t i;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n) == KERN_SUCCESS ? (size_t)i.phys_footprint : 0;
}

void TestBigRecord() {
    const std::string f = Path("big.rec");
    pg::Contents c;
    for (uint32_t i = 0; i < 12600; ++i) {
        pg::Shader s = MakeShader(i);
        s.reads = {{0x5000, std::vector<uint8_t>(128, (uint8_t)i)}};
        c.shader_at[s.id] = c.shaders.size();
        c.code[pg::Id{s.code_hash[0], s.code_hash[1]}] = std::vector<uint8_t>(2048, (uint8_t)i);
        c.shaders.push_back(std::move(s));
    }
    WriteBytes(f, pg::Serialize(c));
    const size_t before = Footprint();
    const double t0 = Now();
    pg::Recorder r;
    Check(r.Open(f, 1), "12,600 shaders");
    const double s = Now() - t0;
    const double mb = (double)(Footprint() - before) / 1048576.0;
    Check(r.Known(MakeShader(12599).id), "all there");
    fprintf(stderr, "record of 12600 shaders: %.0f MB file, opened in %.2f s, %.0f MB in memory\n", Bytes(f).size() / 1048576.0, s, mb);
    Check(s < 2.0, "opened in under two seconds");
    Check(mb < 200, "under 200 MB in memory");
}

// ---- 3. The library store ----
const char* kHead = "#include <metal_stdlib>\nusing namespace metal;\n";
std::string Kernel(const char* name, int value, const char* note = "") {
    return std::string(kHead) + note + "struct " + name + "\n{\n    uint data[1];\n};\n" + "kernel void main0(device " + name +
           "& b [[buffer(0)]], uint _31 [[thread_position_in_grid]])\n{\n    b.data[_31] = " + std::to_string(value) + "u;\n}\n";
}

void TestCanonical() {
    const auto canon = [](const std::string& s) { return ls::CanonicalText(s.data(), s.size()); };
    const struct {
        const char *a, *b;
        bool same;
        const char* what;
    } t[] = {
        {"int _12 = _13;", "int _40 = _41;", true, "numbered names"},
        {"int _12 = _12;", "int _40 = _41;", false, "numbered names used differently"},
        {"a _1 _2 _1", "a _2 _1 _2", true, "numbered names swapped throughout"},
        {"a _1 _2 _1", "a _1 _2 _2", false, "another use of a name"},
        {"float _m0;", "float _m1;", false, "member names"},
        {"_12x", "_13x", false, "names that only begin like numbered ones"},
        {"x_12", "x_13", false, "names that only end like numbered ones"},
        {"a = 1; // one", "a = 1; // two", true, "comments"},
        {"a = 1; /* x\ny */ b", "a = 1; b", true, "long comments"},
        {"a = b / c;", "a = b;", false, "a division is no comment"},
        {"a\n\n  = 1;", "a = 1;", true, "line ends and blanks"},
        {"ab", "a b", false, "a blank between words"},
        {"a - -b", "a --b", false, "a blank between operators"},
        {"#line 4\na;", "a;", true, "line marks"},
        {"# 12 \"f\"\na;", "a;", true, "the other kind of line mark"},
        {"#define X 1\na;", "a;", false, "other directives"},
        {"#define X\n1;", "#define X 1\n;", false, "a directive's end"},
        {"log(\"a  b\");", "log(\"a b\");", false, "blanks in a string"},
        {"log(\"// a\");", "log(\"// b\");", false, "no comments in a string"},
        {"log(\"x (msl 0123456789abcdef loop 1)\");", "log(\"x (msl fedcba9876543210 loop 1)\");", true, "the text's own hash in its log line"},
        {"log(\"x (msl 0123456789abcdef loop 1)\");", "log(\"x (msl 0123456789abcdef loop 2)\");", false, "the loop in it"},
        {"1.0", "1.5", false, "numbers"},
        {"[[buffer(1)]]", "[[buffer(2)]]", false, "bindings"},
        {"", "", true, "nothing"},
        {"/*", "/*x", true, "an unfinished comment"},
        {"\"", "\"", true, "an unfinished string"},
    };
    for (const auto& r : t) Check((canon(r.a) == canon(r.b)) == r.same, std::string(r.what) + (r.same ? " do not count" : " count"));
}

id<MTLDevice> Dev() {
    static id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    return d;
}

bool OpenStore(const std::string& dir, uint64_t budget = 64ull << 20) {
    return ls::Open(Dev(), dir, ps4gnm::ShaderCompileOptions(), budget);
}

// Compiles a kernel as play does, into the store.
void StoreKernel(const std::string& msl, const ls::Key& k) {
    NSError* e = nil;
    id<MTLLibrary> lib = [Dev() newLibraryWithSource:@(msl.c_str()) options:ps4gnm::ShaderCompileOptions() error:&e];
    MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
    d.computeFunction = [lib newFunctionWithName:@"main0"];
    ls::StoreCompute(k, d);
}

ls::Key Res(const std::string& s, uint32_t stage = ls::kKernel, bool* aliased = nullptr) {
    return ls::Resolve(s.data(), s.size(), stage, aliased);
}

void TestResolve() {
    const std::string dir = Sub("resolve");
    Check(OpenStore(dir), "store opened");
    const std::string a = Kernel("_5", 1), b = Kernel("_77", 1, "// a translator that writes more\n"), other = Kernel("_5", 2);
    bool al = true;
    const ls::Key ka = Res(a, ls::kKernel, &al);
    Check(!al && ka == ls::MakeKey(a.data(), a.size()), "a new text has its own key");
    StoreKernel(a, ka);
    Check(ls::Flush(30), "written");
    ls::NoteText(a.data(), a.size(), ka, ls::kKernel);
    Check(ls::Flush(30), "noted");
    const ls::Key kb = Res(b, ls::kKernel, &al);
    Check(al && kb == ka, "a text that compiles to the same code uses its entry");
    std::string why;
    Check(ls::Load(kb, ls::kKernel, &why) != nil, "which loads: " + why);
    Check(Res(other, ls::kKernel, &al) == ls::MakeKey(other.data(), other.size()) && !al, "a text that differs does not");
    Check(Res(b, ls::kFragment, &al) != ka, "nor one of another stage");
    // the next session
    Check(OpenStore(dir), "reopened");
    Check(Res(b, ls::kKernel, &al) == ka && al, "the next session knows");
    // an entry written by a build that knew nothing of this: noted when its own text is asked for
    unlink((ls::Dir() + "/aliases.bin").c_str());
    OpenStore(dir);
    Check(Res(b, ls::kKernel, &al) != ka && !al, "without the list it has its own key");
    Check(Res(a, ls::kKernel, &al) == ka && !al, "the stored text's own");
    ls::Flush(30);
    Check(Res(b, ls::kKernel, &al) == ka && al, "learnt from it");
    // damage
    std::vector<uint8_t> bytes = Bytes(ls::Dir() + "/aliases.bin");
    Check(bytes.size() > 7, "the list was written");
    if (bytes.size() <= 7) return; // nothing to cut (a store that kept nothing): the checks above failed already
    bytes.resize(bytes.size() - 7);
    WriteBytes(ls::Dir() + "/aliases.bin", bytes);
    Check(OpenStore(dir) && Res(b, ls::kKernel, &al) != ka, "a cut-off list is read up to the cut");
    ls::Flush(30);
    Res(a);
    ls::Flush(30);
    // the entry is gone
    OpenStore(dir);
    unlink((ls::Dir() + "/" + ls::FileName(ka)).c_str());
    OpenStore(dir);
    Check(Res(b, ls::kKernel, &al) == ls::MakeKey(b.data(), b.size()) && !al, "an entry that is gone serves nobody");
}

size_t Entries() {
    size_t n = 0;
    if (DIR* d = opendir(ls::Dir().c_str())) {
        ls::Key k;
        while (dirent* e = readdir(d)) n += ls::ParseFileName(e->d_name, &k);
        closedir(d);
    }
    return n;
}

void TestSystemUpdate() {
    const std::string m = ls::Manifest("opt", "26A1", "27.1", "GPU");
    const struct {
        std::string old;
        bool ok;
        const char* what;
    } t[] = {
        {m, true, "the same"},
        {ls::Manifest("opt", "26B2", "27.2.1", "GPU"), true, "another build of the same macOS"},
        {ls::Manifest("opt", "27A1", "28.0", "GPU"), false, "another macOS"},
        {ls::Manifest("opt", "26A1", "2.71", "GPU"), false, "a version that only begins alike"},
        {ls::Manifest("opt2", "26A1", "27.1", "GPU"), false, "other compile options"},
        {ls::Manifest("opt", "26A1", "27.1", "GPU2"), false, "another GPU"},
        {"", false, "no manifest"},
        {"format=1\n", false, "half a manifest"},
    };
    for (const auto& r : t) Check(ls::MayFollow(r.old, m) == r.ok, std::string("taking over: ") + r.what);

    const std::string dir = Sub("update");
    const std::string a = Kernel("_5", 1);
    const ls::Key k = ls::MakeKey(a.data(), a.size());
    setenv("PS4_GNM_LIB_STORE_TEST_OS", "27.1:A", 1);
    OpenStore(dir);
    const std::string first = ls::Dir();
    StoreKernel(a, k);
    ls::Flush(30);
    setenv("PS4_GNM_LIB_STORE_TEST_OS", "27.2:B", 1);
    OpenStore(dir);
    Check(ls::Dir() != first && ls::Has(k) && ls::Load(k, ls::kKernel, nullptr) != nil, "a macOS update keeps the libraries");
    const std::string second = ls::Dir();
    setenv("PS4_GNM_LIB_STORE_TEST_OS", "28.0:C", 1);
    OpenStore(dir);
    Check(!ls::Has(k), "another macOS starts anew");
    Check(Bytes(second + "/" + ls::FileName(k)).size() > 0, "and leaves the old ones alone");
    setenv("PS4_GNM_LIB_STORE_TEST_OS", "27.2:B", 1);
    OpenStore(dir);
    Check(ls::Has(k), "which are there on the way back");
    for (const char* os : {"29.0:D", "30.0:E", "31.0:F"}) {
        setenv("PS4_GNM_LIB_STORE_TEST_OS", os, 1);
        OpenStore(dir);
    }
    size_t dirs = 0;
    if (DIR* d = opendir((dir + "/mlib").c_str())) {
        while (dirent* e = readdir(d)) dirs += strlen(e->d_name) == 16;
        closedir(d);
    }
    Check(dirs == 1 + ls::kMaxOtherConfigs, "but not for ever: " + std::to_string(dirs) + " directories");
    unsetenv("PS4_GNM_LIB_STORE_TEST_OS");
}

void TestBudget() {
    const std::string dir = Sub("budget");
    OpenStore(dir);
    std::vector<std::string> msl;
    std::unordered_set<uint64_t> keep;
    for (int i = 0; i < 8; ++i) {
        msl.push_back(Kernel("_5", 100 + i));
        const ls::Key k = ls::MakeKey(msl[(size_t)i].data(), msl[(size_t)i].size());
        StoreKernel(msl[(size_t)i], k);
        ls::Flush(30);
        if (i < 2) keep.insert(k.h1); // the oldest: the first to go
    }
    Check(Entries() == 8, "eight entries");
    const auto has = [&](int i) { return ls::Has(ls::MakeKey(msl[(size_t)i].data(), msl[(size_t)i].size())); };
    ls::SetProtected(keep);
    OpenStore(dir, 8000); // two or three entries' worth
    Check(has(0) && has(1), "what the title's record names stays");
    Check(!has(2) && Entries() < 8, "others go, the least recently used first");
    ls::SetProtected({});
    const std::string more = Kernel("_5", 999);
    OpenStore(dir, 1);
    Check(Entries() == 0, "nothing named: the budget holds");
    StoreKernel(more, ls::MakeKey(more.data(), more.size()));
    ls::Flush(30);
    // all of it named: it all stays, and there is room for what is new
    std::unordered_set<uint64_t> all = {ls::MakeKey(more.data(), more.size()).h1};
    ls::SetProtected(all);
    OpenStore(dir, 1);
    StoreKernel(msl[5], ls::MakeKey(msl[5].data(), msl[5].size()));
    ls::Flush(30);
    Check(Entries() == 2 && has(5), "a full store of things in use still takes new ones");
    ls::SetProtected({});
}

void TestDamagedEntry() {
    const std::string dir = Sub("damaged");
    OpenStore(dir);
    const std::string a = Kernel("_5", 1), b = Kernel("_5", 2);
    const ls::Key ka = ls::MakeKey(a.data(), a.size()), kb = ls::MakeKey(b.data(), b.size());
    StoreKernel(a, ka);
    StoreKernel(b, kb);
    ls::Flush(30);
    const std::string f = ls::Dir() + "/" + ls::FileName(ka);
    std::vector<uint8_t> bytes = Bytes(f);
    bytes[bytes.size() / 2] ^= 0xff;
    WriteBytes(f, bytes);
    OpenStore(dir);
    std::string why;
    Check(ls::Load(ka, ls::kKernel, &why) == nil && !ls::Has(ka), "a damaged entry is dropped: " + why);
    Check(ls::Load(kb, ls::kKernel, nullptr) != nil && ls::Enabled(), "the others load");
}

// Thousands of entries prepared before play are looked at, not loaded.
void TestManyEntries() {
    const std::string dir = Sub("many");
    OpenStore(dir);
    std::vector<uint8_t> file;
    const std::vector<uint8_t> payload(6000, 1);
    for (uint32_t i = 0; i < 12600; ++i) {
        ls::Key k;
        k.h1 = 0x1000 + i;
        k.h2 = 0x2000 + i;
        k.len = 100;
        ls::Encode(k, ls::kFragment, payload.data(), payload.size(), &file, ls::kUnused);
        WriteBytes(ls::Dir() + "/" + ls::FileName(k), file);
    }
    const size_t before = Footprint();
    double t0 = Now();
    OpenStore(dir, 1ull << 30);
    const double open_s = Now() - t0;
    t0 = Now();
    size_t unused = 0;
    for (uint32_t i = 0; i < 12600; ++i) {
        ls::Key k, full;
        k.h1 = 0x1000 + i;
        k.h2 = 0x2000 + i;
        uint32_t stage = 0;
        bool u = false;
        if (ls::Peek(k, &full, &stage, &u) && u) ++unused;
    }
    const double mb = (double)(Footprint() - before) / 1048576.0;
    fprintf(stderr, "store of 12600 entries: opened in %.2f s, looked through in %.2f s, %.1f MB\n", open_s, Now() - t0, mb);
    Check(unused == 12600, "all marked unused: the warm-up leaves them alone");
    Check(open_s < 2.0 && Now() - t0 < 3.0, "in under two and three seconds");
    Check(mb < 40, "without keeping them in memory");
}

// ---- 4. The pipeline archive ----
// (One directory a process: its archive state is opened once.)
void ArchiveChild(const std::string& dir, const char* what) {
    unsetenv("PS4_GNM_PSO_ARCHIVE_MAX_FILES");
    const std::string src = Kernel("_5", 1);
    const auto desc = [&](int i) {
        const std::string s = Kernel("_5", 500 + i);
        MTLComputePipelineDescriptor* d = [MTLComputePipelineDescriptor new];
        d.computeFunction = [[Dev() newLibraryWithSource:@(s.c_str()) options:ps4gnm::ShaderCompileOptions() error:nil]
            newFunctionWithName:@"main0"];
        return d;
    };
    if (!strcmp(what, "fill")) {
        ar::Open(Dev(), dir, 64u << 20);
        for (int i = 0; i < 6; ++i) {
            ar::Add((uint64_t)(1000 + i), desc(i));
            ar::SaveNow(30); // a file each
        }
    } else if (!strcmp(what, "check")) {
        ar::Open(Dev(), dir, 64u << 20);
        for (int i = 0; i < 6; ++i) Check(ar::Contains((uint64_t)(1000 + i)), "a pipeline archived earlier");
    } else if (!strcmp(what, "evict")) {
        setenv("PS4_GNM_PSO_ARCHIVE_MAX_FILES", "3", 1);
        ar::SetProtected({1000, 1001}); // the oldest
        ar::Open(Dev(), dir, 64u << 20);
        Check(ar::Contains(1000) && ar::Contains(1001), "files with pipelines of the record stay");
        Check(!ar::Contains(1002) && ar::Contains(1005) == false, "others go, the oldest first, down to the limit");
    }
    _exit(g_failed);
}

void TestArchive(const char* self) {
    const std::string dir = Sub("archive");
    const auto run = [&](const char* what) {
        const pid_t pid = fork();
        if (pid == 0) {
            execl(self, self, dir.c_str(), what, (char*)nullptr);
            _exit(9);
        }
        int rc = 0;
        waitpid(pid, &rc, 0);
        return WIFEXITED(rc) && WEXITSTATUS(rc) == 0;
    };
    Check(run("fill"), "pipelines archived");
    Check(run("check"), "and there in the next session");
    // the GPU's registry number, of another start of the Mac
    const std::string index = dir + "/pipelines_archived.bin";
    std::vector<uint8_t> b = Bytes(index);
    Check(b.size() > 216, "an index");
    if (b.size() <= 216) return;
    b[208] ^= 0x55;
    WriteBytes(index, b);
    Check(run("check"), "and after a restart of the Mac");
    Check(run("evict"), "the record's pipelines stay");
}

// ---- 5. Prepared, then played ----
void TestPrepared() {
    const std::string dir = Sub("play");
    OpenStore(dir);
    Check(ar::Open(Dev(), dir, 64u << 20), "archive opened");
    // a session made these; another build's translator names things differently
    std::vector<uint8_t> pack, again;
    std::vector<std::string> states;
    for (int i = 0; i < 10; ++i) {
        const std::string s = Kernel("_5", 300 + i);
        pr::PutText(&pack, pr::kCompute, s);
        pr::PutText(&again, pr::kCompute, Kernel("_91", 300 + i, "// other build\n"));
        const uint64_t ck[2] = {ls::MakeKey(s.data(), s.size()).h1, 1};
        states.push_back(std::string((const char*)ck, sizeof(ck)));
    }
    pr::Progress p = pr::Run(Dev(), pack, 4, 0, nullptr);
    Check(p.stored == 10 && p.failed == 0 && p.present == 0, "ten libraries prepared");
    p = pr::RunPipelines(Dev(), states, 4, nullptr, nullptr);
    Check(p.stored == 10 && p.failed == 0, "ten pipelines prepared");
    p = pr::Run(Dev(), again, 4, 0, nullptr);
    Check(p.present == 10 && p.stored == 0, "the other build's texts compile nothing: " + std::to_string(p.present));
    size_t live = 0;
    for (int i = 0; i < 10; ++i) {
        const std::string s = Kernel("_91", 300 + i, "// other build\n");
        const ls::Key k = Res(s);
        const uint64_t ck[2] = {k.h1, 1};
        live += ls::Load(k, ls::kKernel, nullptr) == nil;
        live += !ar::Contains(st::StableHash(ck, sizeof(ck)));
    }
    Check(live == 0, "play compiles nothing: " + std::to_string(live));
    p = pr::RunPipelines(Dev(), states, 4, nullptr, nullptr);
    Check(p.present == 10 && p.stored == 0, "and preparing again neither");
    // what cannot be made is told apart from what has no shader yet
    std::vector<uint64_t> built, refused;
    const std::string nonsense(40, '\x7f');
    const uint64_t nk[2] = {0xdeadbeef, 1};
    const std::string no_shader((const char*)nk, sizeof(nk));
    p = pr::RunPipelines(Dev(), {nonsense, no_shader, states[0]}, 2, nullptr, &built, &refused);
    Check(refused.size() == 1 && refused[0] == st::StableHash(nonsense.data(), nonsense.size()) && built.empty(),
          "a pipeline that cannot be made is refused, one without its shader is not");
}

#ifdef GCN_LIB
// ---- 6. A recorded shader translated again ----
alignas(8) uint32_t g_code[16] = {0xBEEB03FFu, 2u, 0x7E020280u, 0xE0701000u, 0x80000001u, 0xBF810000u};
constexpr uint64_t kAddr = 0x10000;
bool ReadGuest(void*, uint64_t addr, void* out, uint64_t n) {
    if (addr < kAddr || addr + n > kAddr + sizeof(g_code)) return false;
    memcpy(out, (const uint8_t*)g_code + (addr - kAddr), n);
    return true;
}

gcn_shader* Translate(const gcn_runtime_info& rt, uint64_t addr, const uint32_t ud[16], gcn_read_guest_fn read, void* ctx) {
    gcn_compile_desc d{};
    d.hw_stage = GCN_HW_CS;
    d.sw_stage = GCN_SW_COMPUTE;
    d.code_addr = addr;
    memcpy(d.user_data, ud, 64);
    d.runtime = &rt;
    d.read_guest = read;
    d.read_ctx = ctx;
    d.flags = GCN_COMPILE_EMIT_MSL;
    gcn_shader* sh = nullptr;
    char err[256] = {0};
    gcn_compile(&d, &sh, err, sizeof(err));
    return sh;
}

void TestTranslateAgain() {
    memcpy(&g_code[6], "OrbShdr\x01", 8);
    g_code[8] = 24u << 8; // program length in bytes
    g_code[10] = 0x1234;  // program hash
    gcn_runtime_info rt{};
    rt.hw_stage = GCN_HW_CS;
    rt.sw_stage = GCN_SW_COMPUTE;
    rt.num_allocated_vgprs = 4;
    rt.num_user_data = 4;
    rt.cs.workgroup_size[0] = rt.cs.workgroup_size[1] = rt.cs.workgroup_size[2] = 1;
    const uint32_t ud[16] = {0x600000, 0, 4096, 4 | (5 << 3) | (6 << 6) | (7 << 9) | (4 << 12) | (4 << 15)};
    pg::Tracer t;
    t.read = ReadGuest;
    gcn_shader* sh = Translate(rt, kAddr, ud, pg::Tracer::Fn, &t);
    Check(sh && gcn_shader_msl(sh), "translated");
    if (!sh || !gcn_shader_msl(sh)) return;
    uint64_t all[GCN_STAGE_RESOURCE_MASK_WORDS];
    for (uint64_t& w : all) w = ~0ull;
    pg::Shader s;
    s.code_hash[0] = 1;
    s.code_size = 24;
    s.rt = rt;
    s.spec = gcn_shader_spec_hash(sh, all);
    s.code_addr = kAddr;
    memcpy(s.ud, ud, sizeof(ud));
    s.reads = t.Take(kAddr, 24);
    s.id = pg::ShaderId(s.code_hash, s.code_size, s.rt, s.spec);
    const std::string f = Path("t.rec");
    {
        pg::Recorder r;
        r.Open(f, 1);
        r.Add(s, (const uint8_t*)g_code, 24);
    }
    const std::string msl = gcn_shader_msl(sh);
    memset(g_code, 0, sizeof(g_code)); // the game is not running any more
    pg::Contents c;
    pg::Load(f, &c);
    Check(c.shaders.size() == 1, "recorded");
    if (c.shaders.size() != 1) return;
    const pg::Shader& q = c.shaders[0];
    pg::Replay rp;
    rp.s = &q;
    rp.code = c.Code(q);
    gcn_shader* again = Translate(q.rt, q.code_addr, q.ud, pg::Replay::Fn, &rp);
    Check(again && gcn_shader_msl(again) && msl == gcn_shader_msl(again), "translated again without the game: the same text");
    Check(again && gcn_shader_spec_hash(again, all) == s.spec, "and the same permutation");
    pg::Contents none = c;
    none.code.clear();
    pg::Shader bare = q;
    bare.reads.clear();
    pg::Replay rn;
    rn.s = &bare;
    gcn_shader* fails = Translate(q.rt, q.code_addr, q.ud, pg::Replay::Fn, &rn);
    Check(!fails && rn.missing > 0, "without its program it fails, and is told");
    if (fails) gcn_shader_destroy(fails);
    if (again) gcn_shader_destroy(again);
    gcn_shader_destroy(sh);
}
#endif

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    g_dir = argv[1];
    @autoreleasepool {
        if (!Dev() || !DeviceKeepsBinaryArchives(Dev())) return 77;
        if (argc > 2) ArchiveChild(g_dir, argv[2]);
        const struct {
            const char* name;
            std::function<void()> run;
        } tests[] = {
            {"shader ids", TestShaderIds},
            {"pipeline ids", TestPipelineIds},
            {"record", TestRecord},
            {"variants and failures", TestVariantsAndFailures},
            {"compact", TestCompact},
            {"damage", TestDamage},
            {"killed and at once", TestKilled},
            {"merge", TestMerge},
            {"order", TestOrder},
            {"trace", TestTrace},
            {"nearest", TestNearest},
            {"12600 shaders", TestBigRecord},
            {"canonical text", TestCanonical},
            {"resolve", TestResolve},
            {"system update", TestSystemUpdate},
            {"budget", TestBudget},
            {"damaged entry", TestDamagedEntry},
            {"12600 entries", TestManyEntries},
            {"archive", [&] { TestArchive(argv[0]); }},
            {"prepared", TestPrepared},
#ifdef GCN_LIB
            {"translated again", TestTranslateAgain},
#endif
        };
        size_t n = 0;
        for (const auto& t : tests) {
            const int before = g_checks;
            t.run();
            fprintf(stderr, "%s: %d checks\n", t.name, g_checks - before);
            ++n;
        }
        fprintf(stderr, "%zu tests, %d checks%s\n", n, g_checks, g_failed ? ": FAILED" : ": passed");
    }
    return g_failed;
}
