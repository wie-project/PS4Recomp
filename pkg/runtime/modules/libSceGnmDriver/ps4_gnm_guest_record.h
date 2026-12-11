// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - the record of the guest shaders and pipelines a title used, in first-use order.
 *
 * <title cache>/guest.rec is an append-only list of checked records (ps4_gnm_guest_key.h names them):
 *
 *   code      a guest program's bytes (once per program)
 *   shader    one permutation: its program, state and the guest memory the translation read, so that any
 *             translator build can translate it again without the game running
 *   variant   a vertex shader made of another one (VariantId)
 *   pipeline  two shaders (or a kernel) and the state: formats, blending, vertex layout
 *   use       a session used a shader or pipeline for the first time: its position, the time
 *   text      what a translator build (the ABI) made of a shader: the key of its Metal text; or
 *             that a shader or pipeline could not be made (kFailed)
 *
 * Each record is one write() to a file opened for appending: kill -9 loses nothing, several processes
 * may record at once, and a damaged stretch costs only its own records (the reader looks for the next
 * mark). The program bytes are the title's own: this file belongs in its cache directory and nowhere
 * else. Merge() makes one list of many, and leaves programs and memory out on request.
 *
 * No Metal here; tested by tests/gnm_metal_test/guest_record.mm.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ps4_gnm_guest_key.h"

namespace ps4gnm_guest {

// Key of a Metal text (ps4gnm_lib_store::Key without Metal).
struct TextKey {
    uint64_t h1 = 0, h2 = 0;
    uint32_t len = 0, stage = 0;
};

constexpr uint32_t kFailed = 0xff; // TextKey::stage of what could not be made

struct Span {
    uint64_t addr = 0;
    std::vector<uint8_t> bytes;
};

struct Shader {
    Id id;
    uint64_t code_hash[2] = {0, 0};
    uint32_t code_size = 0;
    uint64_t spec = 0;
    uint32_t alt = 0; // tells apart permutations the specialization hash does not
    gcn_runtime_info rt{};
    // how to translate it again
    uint64_t code_addr = 0;
    uint32_t ud[16] = {};
    std::vector<Span> reads; // guest memory read besides the program; sorted, not overlapping
    std::vector<Id> pool;    // the permutations it was translated beside, in order
};

struct Variant {
    Id id, base;
    bool expand = false, triangles = false;
    uint64_t locations = 0;
    uint32_t barycentrics = 0;
};

struct Pipeline {
    Id id;
    char kind = 'r'; // 'c': compute
    Id vs, ps;       // 'c': vs is the kernel
    std::string rest;
};

struct Use {
    char kind = 's'; // 's' shader, 'p' pipeline
    Id id;
    uint32_t order = 0; // position in the first session that used it
    float seconds = 0;  // since that session's start
    uint32_t sessions = 0;
};

// Everything of a record file, deduplicated; the order of `shaders` and `pipelines` is that of the file.
struct Contents {
    std::vector<Shader> shaders;
    std::vector<Variant> variants;
    std::vector<Pipeline> pipelines;
    std::unordered_map<Id, size_t, IdHash> shader_at, variant_at, pipeline_at;
    std::map<Id, std::vector<uint8_t>> code; // by {code_hash[0], code_hash[1]}
    std::unordered_map<Id, Use, IdHash> uses;
    std::map<uint64_t, std::unordered_map<Id, TextKey, IdHash>> texts; // ABI -> shader -> text
    size_t records = 0, damaged_bytes = 0, duplicates = 0, use_records = 0;

    const std::vector<uint8_t>* Code(const Shader& s) const {
        auto it = code.find(Id{s.code_hash[0], s.code_hash[1]});
        return it == code.end() ? nullptr : &it->second;
    }
};

// The state of a recorded pipeline (ps4_gnm_pipeline_state.h) with its shaders named as in `texts` (one build's
// of Contents::texts). Empty: a shader of it has none there.
inline std::string PipelineState(const Pipeline& p, const std::unordered_map<Id, TextKey, IdHash>& texts) {
    auto v = texts.find(p.vs);
    if (v == texts.end()) return {};
    std::string state((const char*)&v->second.h1, 8);
    if (p.kind == 'r') {
        uint64_t ps = 0;
        if (p.ps) {
            auto f = texts.find(p.ps);
            if (f == texts.end()) return {};
            ps = f->second.h1;
        }
        state.append((const char*)&ps, 8);
    }
    return state + p.rest;
}

// Adds the records in data to *c. Damaged stretches are skipped.
void Parse(const uint8_t* data, size_t n, Contents* c);
bool Load(const std::string& path, Contents* c);
// The records of *c but for the texts as file bytes, in order of use. lists_only: without programs and
// guest memory.
std::vector<uint8_t> Serialize(const Contents& c, bool lists_only = false);
// out = the union of the files in order (out itself first, if it exists); temporary file and rename.
// False if a file cannot be read or out cannot be written; *n gets what out holds.
bool Merge(const std::string& out, const std::vector<std::string>& in, bool lists_only, Contents* merged);

// The order to prepare things in: those of the first seconds first (the biggest first among them: they
// take longest and are needed first), then by the first use, then those never used, in file order.
struct Item {
    Id id;
    uint64_t size = 0; // bytes of text or program
};
std::vector<size_t> Order(const std::vector<Item>& items, const std::unordered_map<Id, Use, IdHash>& uses,
                          float first_seconds = 5.0f);

// Reads guest memory through `read` and keeps what it read (gcn_compile's reader while a shader that is
// to be recorded is translated). over: more than 4 MiB, not worth keeping.
struct Tracer {
    gcn_read_guest_fn read = nullptr;
    void* ctx = nullptr;
    std::vector<Span> spans;
    size_t bytes = 0;
    bool over = false;
    static bool Fn(void* self, uint64_t addr, void* dst, uint64_t n);
    // What was read outside [code_addr, code_addr + code_size): sorted, joined.
    std::vector<Span> Take(uint64_t code_addr, uint64_t code_size);
};
// The reverse: answers a translation's reads from a record; what is not there fails.
struct Replay {
    const Shader* s = nullptr;
    const std::vector<uint8_t>* code = nullptr;
    size_t missing = 0;
    static bool Fn(void* self, uint64_t addr, void* dst, uint64_t n);
};

// ---- Recording (any thread) ----
class Recorder {
public:
    ~Recorder() { Close(); }
    // Reads the file and appends to it from now on. abi: names the translator build. A file that has
    // become mostly repetition (sessions' uses, texts of old builds) is written anew first, unless
    // another process has it open.
    bool Open(const std::string& path, uint64_t abi);
    void Close();
    bool Enabled() const { return fd_ >= 0; }
    uint64_t abi() const { return abi_; }

    // True if the permutation is recorded already (then nothing has to be traced).
    bool Known(const Id& id);
    // Appends the shader (and its program) unless it is known.
    void Add(const Shader& s, const uint8_t* code, size_t n);
    void AddVariant(const Variant& v);
    void AddPipeline(const Pipeline& p);
    // The shader's or pipeline's first use in this session; later ones cost a lookup.
    void Used(char kind, const Id& id);
    // What this build's translator made of it. False if it is known to have made another text of it
    // (which stays).
    bool SetText(const Id& id, const TextKey& t);
    bool Text(const Id& id, TextKey* t);
    // A shader or pipeline this build cannot make (or can, after all): the preparation leaves it out.
    void SetFailed(const Id& id, bool failed);
    // A copy of what is recorded (file and session).
    Contents Snapshot();
    // For a live compile: the recorded permutation of the same program that is nearest to rt, and in what.
    std::string Nearest(const Shader& s);

private:
    void Write(uint32_t type, const std::vector<uint8_t>& payload); // mu_ held
    void Compact(const std::string& path);                            // mu_ held
    std::mutex mu_;
    Contents c_;
    std::unordered_set<Id, IdHash> used_; // this session
    uint64_t abi_ = 0;
    int fd_ = -1;
    double t0_ = 0;
    uint32_t order_ = 0;
};

} // namespace ps4gnm_guest
