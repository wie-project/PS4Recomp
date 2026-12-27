// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - the record of the guest shaders and pipelines a title used (see ps4_gnm_guest_record.h).
#include "ps4_gnm_guest_record.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ps4gnm_guest {
namespace {

constexpr uint32_t kMark = 0x31524750u; // "PGR1"
constexpr size_t kMaxPayload = 16u << 20, kMaxTrace = 4u << 20;
enum Type : uint32_t { kCode = 1, kShader = 2, kPipeline = 3, kUse = 4, kText = 5, kVariant = 6 };
struct Head {
    uint32_t mark, type, size, check;
};

uint32_t Check(uint32_t type, const uint8_t* p, size_t n) {
    Hasher h;
    h.U64(type);
    h.U64(n);
    h.Bytes(p, n);
    const Id i = h.Done();
    return (uint32_t)(i.b ^ (i.b >> 32));
}

struct Out {
    std::vector<uint8_t> b;
    void Raw(const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
    template <class T> void Pod(const T& v) { Raw(&v, sizeof(v)); }
    void Str(const std::string& s) {
        Pod((uint32_t)s.size());
        Raw(s.data(), s.size());
    }
};
struct In {
    const uint8_t *p, *end;
    bool ok = true;
    void Raw(void* d, size_t n) {
        if (!ok || (size_t)(end - p) < n) {
            ok = false;
            memset(d, 0, n);
            return;
        }
        memcpy(d, p, n);
        p += n;
    }
    template <class T> T Pod() {
        T v;
        Raw(&v, sizeof(v));
        return v;
    }
    size_t Count(size_t each) { // a count of things of at least `each` bytes that are still to come
        const uint32_t n = Pod<uint32_t>();
        if (n > (size_t)(end - p) / each) ok = false;
        return ok ? n : 0;
    }
    std::string Str() {
        const size_t n = Count(1);
        std::string s((const char*)p, n);
        p += n;
        return s;
    }
};

// The state by field name, so that trees whose gcn_runtime_info differs read each other's records.
void PutState(Out& o, const gcn_runtime_info& rt) {
    Out f;
    uint32_t n = 0;
    ForEachField(rt, [&](const char* name, const auto& v) {
        if (!v) return;
        f.Pod((uint8_t)strlen(name));
        f.Raw(name, strlen(name));
        f.Pod((uint64_t)v);
        ++n;
    });
    o.Pod(n);
    o.Raw(f.b.data(), f.b.size());
    const auto* border = BorderTable(rt, 0); // an address: needed to translate, no part of the identity
    o.Pod(border ? (uint64_t)*border : 0);
}

bool GetState(In& in, gcn_runtime_info* rt) {
    std::map<std::string, uint64_t> f;
    for (size_t n = in.Count(9); n && in.ok; --n) {
        char name[256];
        const uint8_t k = in.Pod<uint8_t>();
        in.Raw(name, k);
        f[std::string(name, k)] = in.Pod<uint64_t>();
    }
    *rt = gcn_runtime_info{};
    const uint64_t border = in.Pod<uint64_t>();
    if (auto* b = BorderTable(*rt, 0)) *b = border;
    if (!in.ok) return false;
    // the stage first: it decides which fields there are; then num_inputs, which does too
    const auto get = [&](const char* name, auto& v) {
        auto it = f.find(name);
        if (it != f.end()) v = (std::decay_t<decltype(v)>)it->second;
    };
    get("hw_stage", rt->hw_stage);
    get("sw_stage", rt->sw_stage);
    get("fs.num_inputs", rt->fs.num_inputs);
    ForEachField(*rt, get);
    return true;
}

std::vector<uint8_t> Encode(const Shader& s, bool lists_only) {
    Out o;
    o.Pod(s.id);
    o.Pod(s.code_hash);
    o.Pod(s.code_size);
    o.Pod(s.spec);
    o.Pod(s.alt);
    PutState(o, s.rt);
    o.Pod(lists_only ? (uint64_t)0 : s.code_addr);
    if (lists_only) {
        const uint32_t none[16] = {};
        o.Pod(none);
        o.Pod((uint32_t)0);
    } else {
        o.Pod(s.ud);
        o.Pod((uint32_t)s.reads.size());
        for (const Span& r : s.reads) {
            o.Pod(r.addr);
            o.Pod((uint32_t)r.bytes.size());
            o.Raw(r.bytes.data(), r.bytes.size());
        }
    }
    o.Pod((uint32_t)s.pool.size());
    for (const Id& i : s.pool) o.Pod(i);
    return std::move(o.b);
}

bool Decode(In in, Shader* s) {
    s->id = in.Pod<Id>();
    in.Raw(s->code_hash, sizeof(s->code_hash));
    s->code_size = in.Pod<uint32_t>();
    s->spec = in.Pod<uint64_t>();
    s->alt = in.Pod<uint32_t>();
    if (!GetState(in, &s->rt)) return false;
    s->code_addr = in.Pod<uint64_t>();
    in.Raw(s->ud, sizeof(s->ud));
    s->reads.resize(in.Count(12));
    for (Span& r : s->reads) {
        r.addr = in.Pod<uint64_t>();
        r.bytes.resize(in.Count(1));
        in.Raw(r.bytes.data(), r.bytes.size());
    }
    s->pool.resize(in.Count(sizeof(Id)));
    for (Id& i : s->pool) i = in.Pod<Id>();
    // the id is recomputed: a record of another identity version is none of ours
    return in.ok && s->id == ShaderId(s->code_hash, s->code_size, s->rt, s->spec, s->alt);
}

std::vector<uint8_t> Encode(const Pipeline& p) {
    Out o;
    o.Pod(p.id);
    o.Pod(p.kind);
    o.Pod(p.vs);
    o.Pod(p.ps);
    o.Str(p.rest);
    return std::move(o.b);
}

bool Decode(In in, Pipeline* p) {
    p->id = in.Pod<Id>();
    p->kind = in.Pod<char>();
    p->vs = in.Pod<Id>();
    p->ps = in.Pod<Id>();
    p->rest = in.Str();
    return in.ok && p->id == PipelineId(p->kind, p->vs, p->ps, p->rest.data(), p->rest.size());
}

std::vector<uint8_t> Encode(const Variant& v) {
    Out o;
    o.Pod(v.id);
    o.Pod(v.base);
    o.Pod((uint32_t)v.expand | (uint32_t)v.triangles << 1);
    o.Pod(v.locations);
    o.Pod(v.barycentrics);
    return std::move(o.b);
}

bool Decode(In in, Variant* v) {
    v->id = in.Pod<Id>();
    v->base = in.Pod<Id>();
    const uint32_t f = in.Pod<uint32_t>();
    v->expand = f & 1;
    v->triangles = f & 2;
    v->locations = in.Pod<uint64_t>();
    v->barycentrics = in.Pod<uint32_t>();
    return in.ok && v->id == VariantId(v->base, v->expand, v->triangles, v->locations, v->barycentrics);
}

std::vector<uint8_t> Encode(const Use& u) {
    Out o;
    o.Pod(u.kind);
    o.Pod(u.id);
    o.Pod(u.order);
    o.Pod(u.seconds);
    o.Pod(u.sessions);
    return std::move(o.b);
}

std::vector<uint8_t> EncodeText(uint64_t abi, const Id& id, const TextKey& t) {
    Out o;
    o.Pod(abi);
    o.Pod(id);
    o.Pod(t.h1);
    o.Pod(t.h2);
    o.Pod(t.len);
    o.Pod(t.stage);
    return std::move(o.b);
}

std::vector<uint8_t> EncodeCode(const Id& h, const uint8_t* p, size_t n) {
    Out o;
    o.Pod(h);
    o.Raw(p, n);
    return std::move(o.b);
}

void Frame(uint32_t type, const std::vector<uint8_t>& payload, std::vector<uint8_t>* out) {
    const Head h = {kMark, type, (uint32_t)payload.size(), Check(type, payload.data(), payload.size())};
    out->insert(out->end(), (const uint8_t*)&h, (const uint8_t*)&h + sizeof(h));
    out->insert(out->end(), payload.begin(), payload.end());
}

// The order of use of two records of the same thing: the earliest counts, the sessions add up.
void Join(Use* a, const Use& b) {
    if (b.seconds < a->seconds || (b.seconds == a->seconds && b.order < a->order)) {
        a->seconds = b.seconds;
        a->order = b.order;
    }
    a->sessions += b.sessions;
}

void Take(uint32_t type, const uint8_t* p, size_t n, Contents* c) {
    In in{p, p + n};
    switch (type) {
        case kCode: {
            const Id h = in.Pod<Id>();
            if (in.ok && !c->code.emplace(h, std::vector<uint8_t>(in.p, in.end)).second) c->duplicates++;
            break;
        }
        case kShader: {
            Shader s;
            if (!Decode(in, &s)) break;
            auto at = c->shader_at.find(s.id);
            if (at == c->shader_at.end()) {
                c->shader_at[s.id] = c->shaders.size();
                c->shaders.push_back(std::move(s));
            } else {
                c->duplicates++;
                // one that can be translated again replaces one of a list
                Shader& old = c->shaders[at->second];
                if (!old.code_addr && s.code_addr) old = std::move(s);
            }
            break;
        }
        case kPipeline: {
            Pipeline q;
            if (!Decode(in, &q)) break;
            if (c->pipeline_at.emplace(q.id, c->pipelines.size()).second) c->pipelines.push_back(std::move(q));
            else c->duplicates++;
            break;
        }
        case kVariant: {
            Variant v;
            if (!Decode(in, &v)) break;
            if (c->variant_at.emplace(v.id, c->variants.size()).second) c->variants.push_back(v);
            else c->duplicates++;
            break;
        }
        case kUse: {
            Use u;
            u.kind = in.Pod<char>();
            u.id = in.Pod<Id>();
            u.order = in.Pod<uint32_t>();
            u.seconds = in.Pod<float>();
            u.sessions = in.Pod<uint32_t>();
            if (!in.ok) break;
            c->use_records++;
            auto [it, fresh] = c->uses.emplace(u.id, u);
            if (!fresh) Join(&it->second, u);
            break;
        }
        case kText: {
            const uint64_t abi = in.Pod<uint64_t>();
            const Id id = in.Pod<Id>();
            TextKey t;
            t.h1 = in.Pod<uint64_t>();
            t.h2 = in.Pod<uint64_t>();
            t.len = in.Pod<uint32_t>();
            t.stage = in.Pod<uint32_t>();
            if (in.ok) c->texts[abi][id] = t;
            break;
        }
        default: break; // of a later version
    }
}

bool ReadAll(const std::string& path, std::vector<uint8_t>* out) {
    out->clear();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    bool ok = fstat(fd, &st) == 0;
    if (ok) out->resize((size_t)st.st_size);
    size_t got = 0;
    while (ok && got < out->size()) {
        const ssize_t r = read(fd, out->data() + got, out->size() - got);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) ok = false;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    out->resize(ok ? got : 0);
    return ok;
}

bool WriteAll(int fd, const uint8_t* p, size_t n) {
    while (n) {
        const ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

double Now() {
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

} // namespace

void Parse(const uint8_t* data, size_t n, Contents* c) {
    for (size_t at = 0; at + sizeof(Head) <= n;) {
        Head h;
        memcpy(&h, data + at, sizeof(h));
        if (h.mark != kMark || h.size > kMaxPayload || h.size > n - at - sizeof(h) ||
            Check(h.type, data + at + sizeof(h), h.size) != h.check) {
            ++at;
            ++c->damaged_bytes;
            continue;
        }
        Take(h.type, data + at + sizeof(h), h.size, c);
        c->records++;
        at += sizeof(h) + h.size;
    }
}

bool Load(const std::string& path, Contents* c) {
    std::vector<uint8_t> b;
    if (!ReadAll(path, &b)) return false;
    Parse(b.data(), b.size(), c);
    return true;
}

std::vector<size_t> Order(const std::vector<Item>& items, const std::unordered_map<Id, Use, IdHash>& uses,
                          float first_seconds) {
    struct Rank {
        int group;
        uint64_t size;
        float seconds;
        uint32_t order;
    };
    std::vector<Rank> rank(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        auto u = uses.find(items[i].id);
        if (u == uses.end()) rank[i] = {2, 0, 0, 0};
        else if (u->second.seconds < first_seconds) rank[i] = {0, items[i].size, u->second.seconds, u->second.order};
        else rank[i] = {1, 0, u->second.seconds, u->second.order};
    }
    std::vector<size_t> out(items.size());
    for (size_t i = 0; i < out.size(); ++i) out[i] = i;
    std::stable_sort(out.begin(), out.end(), [&](size_t a, size_t b) {
        const Rank &x = rank[a], &y = rank[b];
        if (x.group != y.group) return x.group < y.group;
        if (x.size != y.size) return x.size > y.size;
        if (x.seconds != y.seconds) return x.seconds < y.seconds;
        return x.order < y.order;
    });
    return out;
}

std::vector<uint8_t> Serialize(const Contents& c, bool lists_only) {
    std::vector<uint8_t> out;
    if (!lists_only)
        for (const auto& [h, code] : c.code) Frame(kCode, EncodeCode(h, code.data(), code.size()), &out);
    std::vector<Item> items;
    for (const Shader& s : c.shaders) items.push_back({s.id, 0});
    for (size_t i : Order(items, c.uses, 0)) Frame(kShader, Encode(c.shaders[i], lists_only), &out);
    for (const Variant& v : c.variants) Frame(kVariant, Encode(v), &out);
    items.clear();
    for (const Pipeline& p : c.pipelines) items.push_back({p.id, 0});
    for (size_t i : Order(items, c.uses, 0)) Frame(kPipeline, Encode(c.pipelines[i]), &out);
    std::vector<Use> uses;
    for (const auto& [id, u] : c.uses) uses.push_back(u);
    std::sort(uses.begin(), uses.end(), [](const Use& a, const Use& b) {
        return a.seconds != b.seconds ? a.seconds < b.seconds : a.order != b.order ? a.order < b.order : a.id < b.id;
    });
    for (const Use& u : uses) Frame(kUse, Encode(u), &out);
    // no texts: each build makes its own again in a second or two, and those of old builds would pile up
    return out;
}

bool Merge(const std::string& out, const std::vector<std::string>& in, bool lists_only, Contents* merged) {
    Contents c;
    Load(out, &c); // none yet: fine
    for (const std::string& f : in)
        if (f != out && !Load(f, &c)) return false;
    const std::vector<uint8_t> b = Serialize(c, lists_only);
    const std::string tmp = out + ".tmp" + std::to_string((int)getpid());
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = WriteAll(fd, b.data(), b.size());
    ok = close(fd) == 0 && ok;
    if (ok) ok = rename(tmp.c_str(), out.c_str()) == 0;
    if (!ok) unlink(tmp.c_str());
    if (merged) *merged = std::move(c);
    return ok;
}

bool Tracer::Fn(void* self, uint64_t addr, void* dst, uint64_t n) {
    Tracer& t = *(Tracer*)self;
    if (!t.read(t.ctx, addr, dst, n)) return false;
    if (t.over || !n) return true;
    t.bytes += n;
    if (t.bytes > kMaxTrace) {
        t.over = true;
        t.spans.clear();
        return true;
    }
    const uint8_t* p = (const uint8_t*)dst;
    t.spans.push_back({addr, std::vector<uint8_t>(p, p + n)});
    return true;
}

std::vector<Span> Tracer::Take(uint64_t code_addr, uint64_t code_size) {
    std::stable_sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.addr < b.addr; });
    std::vector<Span> out;
    for (Span& s : spans) {
        const uint64_t end = s.addr + s.bytes.size();
        if (s.addr >= code_addr && end <= code_addr + code_size) continue;
        if (!out.empty() && s.addr <= out.back().addr + out.back().bytes.size()) {
            Span& o = out.back();
            const uint64_t oend = o.addr + o.bytes.size();
            if (end > oend) o.bytes.insert(o.bytes.end(), s.bytes.begin() + (ptrdiff_t)(oend - s.addr), s.bytes.end());
        } else {
            out.push_back(std::move(s));
        }
    }
    spans.clear();
    return out;
}

bool Replay::Fn(void* self, uint64_t addr, void* dst, uint64_t n) {
    Replay& r = *(Replay*)self;
    const auto from = [&](uint64_t base, const std::vector<uint8_t>& b) {
        if (addr < base || n > b.size() || addr - base > b.size() - n) return false;
        memcpy(dst, b.data() + (addr - base), n);
        return true;
    };
    for (const Span& s : r.s->reads)
        if (from(s.addr, s.bytes)) return true;
    if (r.code && from(r.s->code_addr, *r.code)) return true;
    r.missing++;
    return false;
}

bool Recorder::Open(const std::string& path, uint64_t abi) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ >= 0) return true;
    abi_ = abi;
    t0_ = Now();
    order_ = 0;
    used_.clear();
    for (int i = 0; i < 10; ++i) {
        fd_ = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd_ < 0) return false;
        flock(fd_, LOCK_SH); // held until the process ends: nobody writes the file anew meanwhile
        struct stat a, b;
        if (fstat(fd_, &a) == 0 && stat(path.c_str(), &b) == 0 && a.st_ino == b.st_ino) break;
        close(fd_); // it was just written anew
        fd_ = -1;
    }
    c_ = Contents{};
    Load(path, &c_);
    if (fd_ >= 0 && (c_.use_records > 16 * c_.uses.size() + 5000 || c_.texts.size() > 6)) Compact(path);
    return fd_ >= 0;
}

void Recorder::Compact(const std::string& path) {
    if (flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        flock(fd_, LOCK_SH); // (a failed upgrade may have dropped the lock)
        return;
    }
    std::vector<uint8_t> b = Serialize(c_);
    if (auto it = c_.texts.find(abi_); it != c_.texts.end()) {
        for (const auto& [id, t] : it->second) Frame(kText, EncodeText(abi_, id, t), &b);
        auto own = std::move(it->second);
        c_.texts.clear();
        c_.texts[abi_] = std::move(own);
    } else {
        c_.texts.clear();
    }
    const std::string tmp = path + ".tmp" + std::to_string((int)getpid());
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) flock(fd, LOCK_SH);
    if (fd >= 0 && WriteAll(fd, b.data(), b.size()) && fsync(fd) == 0 && rename(tmp.c_str(), path.c_str()) == 0) {
        close(fd_);
        fd_ = fd;
        return;
    }
    if (fd >= 0) {
        close(fd);
        unlink(tmp.c_str());
    }
    flock(fd_, LOCK_SH);
}

void Recorder::Close() {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ >= 0) close(fd_);
    fd_ = -1;
}

void Recorder::Write(uint32_t type, const std::vector<uint8_t>& payload) {
    if (fd_ < 0 || payload.size() > kMaxPayload) return;
    std::vector<uint8_t> f;
    Frame(type, payload, &f);
    WriteAll(fd_, f.data(), f.size()); // one write; a failed one leaves a stretch the reader skips
}

bool Recorder::Known(const Id& id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = c_.shader_at.find(id);
    return it != c_.shader_at.end() && c_.shaders[it->second].code_addr != 0;
}

void Recorder::Add(const Shader& s, const uint8_t* code, size_t n) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return;
    auto it = c_.shader_at.find(s.id);
    if (it != c_.shader_at.end() && c_.shaders[it->second].code_addr) return;
    if (code && n && c_.code.emplace(Id{s.code_hash[0], s.code_hash[1]}, std::vector<uint8_t>(code, code + n)).second)
        Write(kCode, EncodeCode(Id{s.code_hash[0], s.code_hash[1]}, code, n));
    if (it == c_.shader_at.end()) {
        c_.shader_at[s.id] = c_.shaders.size();
        c_.shaders.push_back(s);
    } else {
        c_.shaders[it->second] = s;
    }
    Write(kShader, Encode(s, false));
}

void Recorder::AddVariant(const Variant& v) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0 || !v.base) return;
    if (!c_.variant_at.emplace(v.id, c_.variants.size()).second) return;
    c_.variants.push_back(v);
    Write(kVariant, Encode(v));
}

void Recorder::AddPipeline(const Pipeline& p) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0 || !p.vs) return;
    if (!c_.pipeline_at.emplace(p.id, c_.pipelines.size()).second) return;
    c_.pipelines.push_back(p);
    Write(kPipeline, Encode(p));
}

void Recorder::Used(char kind, const Id& id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0 || !id || !used_.insert(id).second) return;
    Use u;
    u.kind = kind;
    u.id = id;
    u.order = order_++;
    u.seconds = (float)(Now() - t0_);
    u.sessions = 1;
    auto [it, fresh] = c_.uses.emplace(id, u);
    if (!fresh) Join(&it->second, u);
    Write(kUse, Encode(u));
}

bool Recorder::SetText(const Id& id, const TextKey& t) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return true;
    auto& m = c_.texts[abi_];
    auto [it, fresh] = m.emplace(id, t);
    if (!fresh && it->second.stage != kFailed) return it->second.h1 == t.h1 && it->second.h2 == t.h2;
    it->second = t;
    Write(kText, EncodeText(abi_, id, t));
    return true;
}

bool Recorder::Text(const Id& id, TextKey* t) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& m = c_.texts[abi_];
    auto it = m.find(id);
    if (it == m.end()) return false;
    *t = it->second;
    return true;
}

void Recorder::SetFailed(const Id& id, bool failed) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0 || !id) return;
    auto& m = c_.texts[abi_];
    auto it = m.find(id);
    if ((it != m.end() && it->second.stage == kFailed) == failed) return;
    const TextKey t = {0, 0, 0, failed ? kFailed : 0};
    m[id] = t;
    Write(kText, EncodeText(abi_, id, t)); // (the last one read counts)
}

Contents Recorder::Snapshot() {
    std::lock_guard<std::mutex> lk(mu_);
    return c_;
}

std::string Recorder::Nearest(const Shader& s) {
    std::lock_guard<std::mutex> lk(mu_);
    const Shader* best = nullptr;
    size_t best_n = SIZE_MAX, same = 0;
    std::string best_d;
    for (const Shader& o : c_.shaders) {
        if (o.id == s.id || o.code_hash[0] != s.code_hash[0] || o.code_hash[1] != s.code_hash[1]) continue;
        ++same;
        std::string d = FieldDiff(o.rt, s.rt);
        if (o.spec != s.spec) d += (d.empty() ? "" : ", ") + std::string("resources (specialization)");
        const size_t n = (size_t)std::count(d.begin(), d.end(), ',') + (d.find("(+") != std::string::npos ? 100 : 0);
        if (n < best_n) {
            best_n = n;
            best = &o;
            best_d = d;
        }
    }
    if (c_.shader_at.count(s.id)) return "recorded: its library or pipeline was not prepared";
    if (!best) return "new program";
    char b[96];
    snprintf(b, sizeof(b), "new permutation of a program with %zu: nearest %016llx differs in ", same,
             (unsigned long long)best->id.a);
    return b + best_d;
}

} // namespace ps4gnm_guest
