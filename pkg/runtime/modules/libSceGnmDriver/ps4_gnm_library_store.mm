// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - persistent store of compiled Metal shader libraries (see ps4_gnm_library_store.h).
#include "ps4_gnm_library_store.h"

#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <map>
#include <set>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <memory>
#include <vector>

namespace ps4gnm_lib_store {
namespace {

constexpr char kMagic[8] = {'P', 'S', '4', 'M', 'L', 'I', 'B', 0};
constexpr const char* kSuffix = ".mlib";
// A larger file is not an entry of this store (an entry is one pipeline's archive).
constexpr size_t kMaxFileBytes = 32u << 20;

uint64_t Fnv(const void* data, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

// 64-bit word mixing with a splitmix64 finalizer; independent of FNV.
uint64_t WordHash(const uint8_t* p, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xBF58476D1CE4E5B9ull;
        h ^= h >> 31;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 0x94D049BB133111EBull;
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBull;
    return h ^ (h >> 31);
}

bool IsHex(const char* s, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (!isxdigit((unsigned char)s[i])) return false;
    return true;
}

bool EndsWith(const char* s, const char* suffix) {
    const size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

constexpr unsigned kWriters = 4;

struct StoreState {
    id<MTLDevice> dev = nil;
    std::atomic<bool> enabled{false};
    std::string dir;
    uint64_t budget = 0;
    dispatch_queue_t q = nil;       // use marks, in order
    // Writes: each takes 60 ms on an idle CPU and ten times that beside a busy game, and a new area
    // brings more than one a second.
    dispatch_queue_t writers[kWriters] = {};
    std::atomic<unsigned> next_writer{0};
    std::mutex mu;                  // present, pending, touched, bytes
    std::set<std::pair<uint64_t, uint64_t>> present, pending, touched;
    // entries that already counted toward the circuit breaker (each counts once per session)
    std::set<std::pair<uint64_t, uint64_t>> counted;
    // canonical text hash, stage -> the entry's key (aliases.bin); the entries that have one
    std::map<std::pair<std::pair<uint64_t, uint64_t>, uint32_t>, Key> aliases;
    std::set<std::pair<uint64_t, uint64_t>> aliased;
    std::unordered_set<uint64_t> keep; // SetProtected
    uint64_t bytes = 0;             // size of the entries on disk
    bool full = false;              // over the budget: no more writes this session
    std::atomic<bool> preparing{false}; // SetPreparing
    // statistics (session)
    std::atomic<uint64_t> loads{0}, load_us{0}, load_fail{0}, writes{0}, write_us{0}, write_fail{0};
    std::atomic<uint32_t> failures{0}; // circuit breaker (refused loads + reported pipelines)
    size_t opened = 0;
};
StoreState G;

std::pair<uint64_t, uint64_t> Id(const Key& k) {
    return {k.h1, k.h2};
}

std::string PathOf(const Key& k) {
    return G.dir + "/" + FileName(k);
}

bool ReadAll(const std::string& path, std::vector<uint8_t>* out, size_t limit) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || (uint64_t)st.st_size > limit) {
        close(fd);
        return false;
    }
    out->resize((size_t)st.st_size);
    size_t got = 0;
    while (got < out->size()) {
        const ssize_t r = read(fd, out->data() + got, out->size() - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    return got == out->size();
}

// The file's bytes, mapped; unmapped with the last reference. nullptr if it cannot be mapped, is
// empty or larger than limit.
dispatch_data_t MapFile(const std::string& path, size_t limit) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return nullptr;
    struct stat st;
    void* p = MAP_FAILED;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && (uint64_t)st.st_size <= limit)
        p = mmap(nullptr, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return nullptr;
    const size_t n = (size_t)st.st_size;
    return dispatch_data_create(p, n, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        munmap(p, n);
    });
}

bool WriteAll(const std::string& path, const std::vector<uint8_t>& data) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    size_t put = 0;
    while (put < data.size()) {
        const ssize_t w = write(fd, data.data() + put, data.size() - put);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        put += (size_t)w;
    }
    const bool ok = close(fd) == 0 && put == data.size();
    return ok;
}

// Temporary files are "<name>.tmp<pid>"; those of processes that no longer run are removed.
bool StaleTemp(const char* name) {
    const char* t = strstr(name, ".tmp");
    if (!t) return false;
    const long pid = strtol(t + 4, nullptr, 10);
    if (pid <= 0) return true;
    return pid != getpid() && kill((pid_t)pid, 0) == -1 && errno == ESRCH;
}

constexpr const char* kManifest = "/config";
constexpr const char* kAliases = "/aliases.bin";
struct AliasRecord {
    uint64_t c1, c2, h1, h2;
    uint32_t len, stage;
};
static_assert(sizeof(AliasRecord) == 40, "alias record layout");

std::string ReadText(const std::string& path) {
    std::string s;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char b[4096];
        for (size_t n; (n = fread(b, 1, sizeof(b), f)) > 0;) s.append(b, n);
        fclose(f);
    }
    return s;
}

void WriteText(const std::string& path, const std::string& s) {
    const std::string tmp = path + ".tmp" + std::to_string((int)getpid());
    if (WriteAll(tmp, std::vector<uint8_t>(s.begin(), s.end())) && rename(tmp.c_str(), path.c_str()) == 0) return;
    unlink(tmp.c_str());
}

// Configuration directories under root other than keep, the most recently changed first.
std::vector<std::string> OtherConfigs(const std::string& root, const std::string& keep) {
    std::vector<std::pair<time_t, std::string>> v;
    if (DIR* d = opendir(root.c_str())) {
        while (dirent* de = readdir(d)) {
            struct stat st;
            if (strlen(de->d_name) == 16 && IsHex(de->d_name, 16) && keep != de->d_name &&
                stat((root + "/" + de->d_name).c_str(), &st) == 0)
                v.push_back({st.st_mtimespec.tv_sec, de->d_name});
        }
        closedir(d);
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<std::string> out;
    for (const auto& e : v) out.push_back(e.second);
    return out;
}

// Deletes the entries (and temporaries) of all but the newest other configurations under root.
void RemoveOtherConfigs(const std::string& root, const std::string& keep) {
    const std::vector<std::string> other = OtherConfigs(root, keep);
    for (size_t i = kMaxOtherConfigs; i < other.size(); ++i) {
        const std::string& o = other[i];
        const std::string p = root + "/" + o;
        DIR* sd = opendir(p.c_str());
        if (!sd) continue;
        size_t removed = 0;
        while (dirent* de = readdir(sd)) {
            if (EndsWith(de->d_name, kSuffix) || strstr(de->d_name, ".tmp") || !strcmp(de->d_name, kManifest + 1) ||
                !strcmp(de->d_name, kAliases + 1)) {
                unlink((p + "/" + de->d_name).c_str());
                removed++;
            }
        }
        closedir(sd);
        rmdir(p.c_str());
        fprintf(stderr, "[gnm-lib-store] removed %zu entries of another configuration (%s)\n", removed, o.c_str());
    }
}

// The directory of this configuration does not exist: an earlier OS build's that may serve it becomes it.
void TakeOver(const std::string& root, const std::string& config, const std::string& manifest) {
    struct stat st;
    const std::string dir = root + "/" + config;
    if (stat(dir.c_str(), &st) == 0) return;
    for (const std::string& o : OtherConfigs(root, config)) {
        const std::string old = ReadText(root + "/" + o + kManifest);
        if (!MayFollow(old, manifest) || rename((root + "/" + o).c_str(), dir.c_str()) != 0) continue;
        fprintf(stderr, "[gnm-lib-store] the libraries of an earlier system build (%s) are kept\n", o.c_str());
        return;
    }
}

void LoadAliases() {
    G.aliases.clear();
    G.aliased.clear();
    const std::string b = ReadText(G.dir + kAliases);
    for (size_t at = 0; at + sizeof(AliasRecord) <= b.size(); at += sizeof(AliasRecord)) {
        AliasRecord r;
        memcpy(&r, b.data() + at, sizeof(r));
        if (r.stage < kVertex || r.stage > kKernel) continue;
        Key k;
        k.h1 = r.h1;
        k.h2 = r.h2;
        k.len = r.len;
        G.aliases[{{r.c1, r.c2}, r.stage}] = k;
        G.aliased.insert(Id(k));
    }
}

// was_unused: the entry's header says kUnused; it is cleared (in place: the mapped payload does not
// change).
void MarkUsed(const Key& k, bool was_unused) {
    {
        std::lock_guard<std::mutex> lk(G.mu);
        if (!G.touched.insert(Id(k)).second && !was_unused) return;
    }
    const std::string path = PathOf(k);
    dispatch_async(G.q, ^{
        if (was_unused) {
            const int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
            const uint32_t flags = 0;
            if (fd >= 0) {
                (void)!pwrite(fd, &flags, sizeof(flags), offsetof(Header, flags));
                close(fd);
            }
        }
        utimes(path.c_str(), nullptr);
    });
}

void Forget(const Key& k, bool remove_file) {
    if (remove_file) unlink(PathOf(k).c_str());
    std::lock_guard<std::mutex> lk(G.mu);
    G.present.erase(Id(k));
}

// Counts one failure for an event involving the given entries, unless every one of them has
// counted already (a failed load racing a reported pipeline of the same entry counts once); at
// kMaxFailuresPerSession the store is disabled for the session. Returns true if it counted.
bool CountFailure(const Key* const* keys, size_t n) {
    bool any = false;
    {
        std::lock_guard<std::mutex> lk(G.mu);
        for (size_t i = 0; i < n; ++i)
            if (keys[i] && G.counted.insert(Id(*keys[i])).second) any = true;
    }
    if (!any) return false;
    if (G.failures.fetch_add(1) + 1 == kMaxFailuresPerSession) {
        G.enabled = false;
        fprintf(stderr,
                "[gnm-lib-store] %u stored libraries failed this session: store disabled until the next start, "
                "libraries come from MSL\n",
                kMaxFailuresPerSession);
    }
    return true;
}

struct Item {
    Key key;
    uint32_t stage;
};

// Keeps the items without an entry and marks them pending; false if nothing is left.
bool Claim(std::vector<Item>& items) {
    std::lock_guard<std::mutex> lk(G.mu);
    if (G.full) return false;
    std::vector<Item> keep;
    for (const Item& it : items)
        if (!G.present.count(Id(it.key)) && G.pending.insert(Id(it.key)).second) keep.push_back(it);
    items.swap(keep);
    return !items.empty();
}

dispatch_queue_t Writer() {
    return G.writers[G.next_writer.fetch_add(1, std::memory_order_relaxed) % kWriters];
}

// Runs on a writer queue: archives the pipeline (add), serializes it and writes one entry per item.
void WriteEntries(const std::vector<Item>& items, BOOL (^add)(id<MTLBinaryArchive>, NSError**)) {
    const double t0 = CFAbsoluteTimeGetCurrent();
    NSError* e = nil;
    std::string why;
    std::vector<uint8_t> payload;
    const std::string metal_tmp = G.dir + "/" + FileName(items[0].key) + ".metalar.tmp" + std::to_string((int)getpid());
    @autoreleasepool {
        MTLBinaryArchiveDescriptor* ad = [MTLBinaryArchiveDescriptor new];
        id<MTLBinaryArchive> ar = [G.dev newBinaryArchiveWithDescriptor:ad error:&e];
        if (!ar)
            why = "new archive";
        else if (!add(ar, &e))
            why = "add";
        else if (![ar serializeToURL:[NSURL fileURLWithPath:@(metal_tmp.c_str())] error:&e])
            why = "serialize";
        else if (!ReadAll(metal_tmp, &payload, kMaxFileBytes))
            why = "read back";
    }
    unlink(metal_tmp.c_str());
    size_t written = 0;
    uint64_t added = 0;
    if (why.empty()) {
        std::vector<uint8_t> file;
        for (const Item& it : items) {
            Encode(it.key, it.stage, payload.data(), payload.size(), &file, G.preparing ? kUnused : 0);
            const std::string final_path = PathOf(it.key);
            const std::string tmp = final_path + ".tmp" + std::to_string((int)getpid());
            if (!WriteAll(tmp, file) || rename(tmp.c_str(), final_path.c_str()) != 0) {
                unlink(tmp.c_str());
                why = "write " + final_path + ": " + strerror(errno);
                continue;
            }
            std::lock_guard<std::mutex> lk(G.mu);
            G.present.insert(Id(it.key));
            G.touched.insert(Id(it.key)); // just written: its time is current
            ++written;
            added += file.size();
        }
    }
    {
        std::lock_guard<std::mutex> lk(G.mu);
        for (const Item& it : items) G.pending.erase(Id(it.key));
        G.bytes += added;
        if (G.bytes > G.budget && !G.full) {
            G.full = true;
            fprintf(stderr, "[gnm-lib-store] %llu MB reached the budget (%llu MB): no more entries this session\n",
                    (unsigned long long)(G.bytes >> 20), (unsigned long long)(G.budget >> 20));
        }
    }
    G.writes += written;
    G.write_us += (uint64_t)((CFAbsoluteTimeGetCurrent() - t0) * 1e6);
    if (!why.empty()) {
        G.write_fail++;
        fprintf(stderr, "[gnm-lib-store] could not store %016llx: %s%s%s\n", (unsigned long long)items[0].key.h1,
                why.c_str(), e ? ": " : "", e ? e.localizedDescription.UTF8String : "");
    }
}

} // namespace

bool operator==(const Key& a, const Key& b) {
    return a.h1 == b.h1 && a.h2 == b.h2 && a.len == b.len;
}

Key MakeKey(const char* msl, size_t len) {
    Key k;
    k.h1 = Fnv(msl, len);
    k.h2 = WordHash((const uint8_t*)msl, len);
    k.len = (uint32_t)std::min<size_t>(len, UINT32_MAX);
    return k;
}

std::string CanonicalText(const char* msl, size_t len) {
    const auto word = [](char c) { return isalnum((unsigned char)c) || c == '_'; };
    std::string out;
    out.reserve(len);
    std::unordered_map<std::string, uint32_t> names;
    bool gap = false; // blanks since the last token
    const auto put = [&](const char* p, size_t n) {
        // a blank means something only between two words, and between operators ("a - -b")
        if (gap && !out.empty()) out += ' ';
        gap = false;
        out.append(p, n);
    };
    bool line_start = true;
    for (size_t i = 0; i < len;) {
        const char c = msl[i];
        if (c == '\n') {
            // only a directive's end means something; other line ends are blanks
            gap = true;
            line_start = true;
            ++i;
        } else if (isspace((unsigned char)c)) {
            gap = true;
            ++i;
        } else if (c == '/' && i + 1 < len && msl[i + 1] == '/') {
            while (i < len && msl[i] != '\n') ++i;
            gap = true;
        } else if (c == '/' && i + 1 < len && msl[i + 1] == '*') {
            for (i += 2; i + 1 < len && !(msl[i] == '*' && msl[i + 1] == '/');) ++i;
            i = std::min(len, i + 2);
            gap = true;
        } else if (c == '#' && line_start) {
            size_t end = i;
            while (end < len && msl[end] != '\n') ++end;
            size_t d = i + 1;
            while (d < end && (msl[d] == ' ' || msl[d] == '\t')) ++d;
            const bool mark = (end - d >= 4 && !strncmp(msl + d, "line", 4)) || (d < end && isdigit((unsigned char)msl[d]));
            if (!mark) {
                out += '\n';
                out.append(msl + i, end - i);
                out += '\n';
            }
            gap = false;
            i = end;
        } else if (c == '"') {
            size_t end = i + 1;
            while (end < len && msl[end] != '"' && msl[end] != '\n') end += msl[end] == '\\' ? 2 : 1;
            end = std::min(len, end + 1);
            std::string lit(msl + i, end - i);
            // the loop budget's log names the text by its hash (ps4_gnm_loop_budget.h)
            const size_t at = lit.find("(msl ");
            if (at != std::string::npos && lit.size() >= at + 21 && IsHex(lit.c_str() + at + 5, 16)) lit.replace(at + 5, 16, "#");
            put(lit.data(), lit.size());
            i = end;
            line_start = false;
        } else if (word(c)) {
            size_t end = i;
            while (end < len && word(msl[end])) ++end;
            bool numbered = c == '_' && end - i > 1;
            for (size_t k = i + 1; numbered && k < end; ++k) numbered = isdigit((unsigned char)msl[k]);
            if (numbered) {
                const auto it = names.emplace(std::string(msl + i, end - i), (uint32_t)names.size()).first;
                const std::string n = "\x01" + std::to_string(it->second);
                put(n.data(), n.size());
            } else {
                put(msl + i, end - i);
            }
            i = end;
            line_start = false;
        } else {
            put(&c, 1);
            ++i;
            line_start = false;
        }
    }
    return out;
}

Key Canonical(const char* msl, size_t len) {
    const std::string t = CanonicalText(msl, len);
    return MakeKey(t.data(), t.size());
}

std::string FileName(const Key& k) {
    char b[64];
    snprintf(b, sizeof(b), "%016llx_%016llx%s", (unsigned long long)k.h1, (unsigned long long)k.h2, kSuffix);
    return b;
}

bool ParseFileName(const char* name, Key* k) {
    // 16 hex, '_', 16 hex, ".mlib"
    if (strlen(name) != 33 + strlen(kSuffix) || name[16] != '_' || strcmp(name + 33, kSuffix) != 0 ||
        !IsHex(name, 16) || !IsHex(name + 17, 16))
        return false;
    char hex[17];
    memcpy(hex, name, 16);
    hex[16] = 0;
    k->h1 = strtoull(hex, nullptr, 16);
    memcpy(hex, name + 17, 16);
    k->h2 = strtoull(hex, nullptr, 16);
    return true;
}

const char* StatusName(Status s) {
    switch (s) {
        case Status::kOk: return "ok";
        case Status::kTooSmall: return "too small";
        case Status::kBadMagic: return "not a library store entry";
        case Status::kBadVersion: return "other format version";
        case Status::kWrongKey: return "entry of another MSL";
        case Status::kWrongStage: return "entry of another stage";
        case Status::kBadSize: return "truncated or extended";
        case Status::kBadHash: return "contents damaged";
    }
    return "?";
}

uint64_t PayloadHash(const uint8_t* p, size_t n) {
    return WordHash(p, n);
}

void Encode(const Key& k, uint32_t stage, const uint8_t* payload, size_t n, std::vector<uint8_t>* out, uint32_t flags) {
    Header h;
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, kMagic, sizeof(kMagic));
    h.version = kFormatVersion;
    h.stage = stage;
    h.h1 = k.h1;
    h.h2 = k.h2;
    h.msl_len = k.len;
    h.flags = flags;
    h.payload_size = n;
    h.payload_hash = PayloadHash(payload, n);
    out->resize(sizeof(h) + n);
    memcpy(out->data(), &h, sizeof(h));
    if (n) memcpy(out->data() + sizeof(h), payload, n);
}

Status Decode(const uint8_t* data, size_t n, const Key& want, uint32_t stage, const uint8_t** payload,
              size_t* payload_n) {
    if (n < sizeof(Header)) return Status::kTooSmall;
    Header h;
    memcpy(&h, data, sizeof(h));
    if (memcmp(h.magic, kMagic, sizeof(kMagic)) != 0) return Status::kBadMagic;
    if (h.version != kFormatVersion) return Status::kBadVersion;
    if (h.h1 != want.h1 || h.h2 != want.h2 || h.msl_len != want.len) return Status::kWrongKey;
    if (h.stage != stage) return Status::kWrongStage;
    if (h.payload_size != n - sizeof(Header)) return Status::kBadSize;
    const uint8_t* p = data + sizeof(Header);
    if (PayloadHash(p, (size_t)h.payload_size) != h.payload_hash) return Status::kBadHash;
    *payload = p;
    *payload_n = (size_t)h.payload_size;
    return Status::kOk;
}

std::string ConfigName(const char* options_tag, const char* os_build, const char* device) {
    uint64_t h = Fnv(&kFormatVersion, sizeof(kFormatVersion));
    h = Fnv(options_tag, strlen(options_tag) + 1, h);
    h = Fnv(os_build, strlen(os_build) + 1, h);
    h = Fnv(device, strlen(device) + 1, h);
    char b[17];
    snprintf(b, sizeof(b), "%016llx", (unsigned long long)h);
    return b;
}

std::string Manifest(const char* options_tag, const char* os_build, const char* os_version, const char* device) {
    return "format=" + std::to_string(kFormatVersion) + "\noptions=" + options_tag + "\ndevice=" + device +
           "\nos=" + os_version + "\nbuild=" + os_build + "\n";
}

bool MayFollow(const std::string& old, const std::string& now) {
    const auto value = [](const std::string& m, const char* name) {
        const std::string n = std::string("\n") + name + "=", t = "\n" + m;
        const size_t at = t.find(n);
        if (at == std::string::npos) return std::string();
        const size_t b = at + n.size();
        return t.substr(b, t.find('\n', b) - b);
    };
    for (const char* n : {"format", "options", "device"})
        if (value(old, n).empty() || value(old, n) != value(now, n)) return false;
    const std::string a = value(old, "os"), b = value(now, "os");
    return !a.empty() && a.substr(0, a.find('.')) == b.substr(0, b.find('.'));
}

void SetProtected(std::unordered_set<uint64_t> h1) {
    std::lock_guard<std::mutex> lk(G.mu);
    G.keep = std::move(h1);
}

Key Resolve(const char* msl, size_t len, uint32_t stage, bool* aliased) {
    if (aliased) *aliased = false;
    const Key k = MakeKey(msl, len);
    if (!G.enabled) return k;
    bool there, noted;
    {
        std::lock_guard<std::mutex> lk(G.mu);
        there = G.present.count(Id(k)) != 0;
        noted = G.aliased.count(Id(k)) != 0;
        if (!there && (G.pending.count(Id(k)) || G.aliases.empty())) return k;
    }
    if (there) {
        if (!noted) NoteText(msl, len, k, stage);
        return k;
    }
    const Key c = Canonical(msl, len);
    std::lock_guard<std::mutex> lk(G.mu);
    auto it = G.aliases.find({Id(c), stage});
    if (it == G.aliases.end() || !G.present.count(Id(it->second))) return k;
    if (aliased) *aliased = true;
    return it->second;
}

void NoteText(const char* msl, size_t len, const Key& k, uint32_t stage) {
    if (!G.enabled || !G.q) return;
    {
        std::lock_guard<std::mutex> lk(G.mu);
        if (!G.aliased.insert(Id(k)).second) return;
    }
    const auto text = std::make_shared<std::string>(msl, len);
    const Key key = k; // (a block keeps a reference, not what it refers to)
    dispatch_async(G.q, ^{
        const Key c = Canonical(text->data(), text->size());
        {
            std::lock_guard<std::mutex> lk(G.mu);
            Key& at = G.aliases[{Id(c), stage}];
            if (G.present.count(Id(at))) return; // a twin has it
            at = key;
        }
        const AliasRecord r = {c.h1, c.h2, key.h1, key.h2, key.len, stage};
        const int fd = open((G.dir + kAliases).c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) return;
        (void)!write(fd, &r, sizeof(r));
        close(fd);
    });
}

std::string OptionsTag(MTLCompileOptions* o) {
    std::string t;
    char b[96];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    snprintf(b, sizeof(b), "fastMath=%d;", (int)o.fastMathEnabled);
#pragma clang diagnostic pop
    t += b;
    if (@available(macOS 15.0, *)) {
        snprintf(b, sizeof(b), "mathMode=%ld;mathFP=%ld;", (long)o.mathMode, (long)o.mathFloatingPointFunctions);
        t += b;
    }
    snprintf(b, sizeof(b), "invariance=%d;lang=%lu;libType=%ld;", (int)o.preserveInvariance, (unsigned long)o.languageVersion,
             (long)o.libraryType);
    t += b;
    if (@available(macOS 13.0, *)) {
        snprintf(b, sizeof(b), "opt=%ld;", (long)o.optimizationLevel);
        t += b;
    }
    t += "install=";
    if (o.installName) t += o.installName.UTF8String;
    t += ";macros=";
    NSArray* names = [o.preprocessorMacros.allKeys sortedArrayUsingSelector:@selector(compare:)];
    for (NSString* n in names) {
        t += n.UTF8String;
        t += "=";
        t += [[o.preprocessorMacros[n] description] UTF8String];
        t += ",";
    }
    return t;
}

bool Open(id<MTLDevice> dev, const std::string& title_dir, MTLCompileOptions* options, uint64_t budget_bytes) {
    const char* off = getenv("PS4_GNM_NO_LIB_STORE");
    if ((off && strcmp(off, "1") == 0) || !dev || title_dir.empty()) return false;
    char os[64] = {0};
    size_t osn = sizeof(os) - 1;
    if (sysctlbyname("kern.osversion", os, &osn, nullptr, 0) != 0) os[0] = 0;
    const std::string root = title_dir + "/mlib";
    const std::string tag = OptionsTag(options);
    char osv[64] = {0};
    osn = sizeof(osv) - 1;
    if (sysctlbyname("kern.osproductversion", osv, &osn, nullptr, 0) != 0) osv[0] = 0;
    // for tests/gnm_metal_test: another system build
    if (const char* t = getenv("PS4_GNM_LIB_STORE_TEST_OS"); t && strchr(t, ':'))
        snprintf(osv, sizeof(osv), "%.*s", (int)(strchr(t, ':') - t), t), snprintf(os, sizeof(os), "%s", strchr(t, ':') + 1);
    const std::string config = ConfigName(tag.c_str(), os, dev.name.UTF8String ? dev.name.UTF8String : "");
    const std::string manifest = Manifest(tag.c_str(), os, osv, dev.name.UTF8String ? dev.name.UTF8String : "");
    TakeOver(root, config, manifest);
    G.dir = root + "/" + config;
    if (![[NSFileManager defaultManager] createDirectoryAtPath:@(G.dir.c_str())
                                   withIntermediateDirectories:YES
                                                    attributes:nil
                                                         error:nil]) {
        fprintf(stderr, "[gnm-lib-store] cannot create %s: disabled\n", G.dir.c_str());
        return false;
    }
    RemoveOtherConfigs(root, config);
    if (ReadText(G.dir + kManifest) != manifest) WriteText(G.dir + kManifest, manifest);
    struct F {
        std::string name;
        Key key;
        uint64_t size;
        struct timespec mtime;
    };
    std::vector<F> files;
    uint64_t total = 0;
    if (DIR* d = opendir(G.dir.c_str())) {
        while (dirent* de = readdir(d)) {
            if (strstr(de->d_name, ".tmp")) {
                if (StaleTemp(de->d_name)) unlink((G.dir + "/" + de->d_name).c_str());
                continue;
            }
            Key k;
            if (!ParseFileName(de->d_name, &k)) continue;
            struct stat st;
            if (stat((G.dir + "/" + de->d_name).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            files.push_back({de->d_name, k, (uint64_t)st.st_size, st.st_mtimespec});
            total += (uint64_t)st.st_size;
        }
        closedir(d);
    }
    if (total > budget_bytes) {
        std::sort(files.begin(), files.end(), [](const F& a, const F& b) {
            return a.mtime.tv_sec != b.mtime.tv_sec ? a.mtime.tv_sec < b.mtime.tv_sec : a.mtime.tv_nsec < b.mtime.tv_nsec;
        });
        const uint64_t target = budget_bytes / 4 * 3, before = total;
        size_t i = 0;
        size_t removed = 0, kept = 0;
        std::vector<F> left;
        for (; i < files.size(); ++i) {
            const bool keep = G.keep.count(files[i].key.h1) != 0;
            if (total > target && !keep && unlink((G.dir + "/" + files[i].name).c_str()) == 0) {
                total -= files[i].size;
                removed++;
            } else {
                kept += keep;
                left.push_back(files[i]);
            }
        }
        fprintf(stderr, "[gnm-lib-store] over the budget (%llu MB > %llu MB): removed %zu least recently used entries, "
                        "kept %zu the title uses\n",
                (unsigned long long)(before >> 20), (unsigned long long)(budget_bytes >> 20), removed, kept);
        files.swap(left);
        if (total > budget_bytes) budget_bytes = total + (64ull << 20); // all of it in use: room for what is new
    }
    G.present.clear();
    for (const F& f : files) G.present.insert(Id(f.key));
    G.bytes = total;
    G.budget = budget_bytes;
    G.full = false;
    G.dev = dev;
    G.q = dispatch_queue_create("ps4.gnm.lib_store",
                                dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    for (unsigned i = 0; i < kWriters; ++i)
        G.writers[i] = dispatch_queue_create("ps4.gnm.lib_store.write",
                                             dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    LoadAliases();
    G.opened = G.present.size();
    G.failures = 0;
    G.counted.clear();
    G.enabled = true;
    fprintf(stderr, "[gnm-lib-store] %s: %zu libraries (%.1f MB)\n", G.dir.c_str(), G.opened, total / 1048576.0);
    return true;
}

bool Enabled() {
    return G.enabled;
}

const std::string& Dir() {
    return G.dir;
}

bool Has(const Key& k) {
    if (!G.enabled) return false;
    std::lock_guard<std::mutex> lk(G.mu);
    return G.present.count(Id(k)) || G.pending.count(Id(k));
}

bool Peek(const Key& k, Key* full, uint32_t* stage, bool* unused) {
    if (!G.enabled) return false;
    const int fd = open(PathOf(k).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    Header h;
    const bool ok = read(fd, &h, sizeof(h)) == (ssize_t)sizeof(h);
    close(fd);
    if (!ok || memcmp(h.magic, kMagic, sizeof(kMagic)) != 0 || h.version != kFormatVersion || h.h1 != k.h1 ||
        h.h2 != k.h2)
        return false;
    full->h1 = h.h1;
    full->h2 = h.h2;
    full->len = h.msl_len;
    *stage = h.stage;
    if (unused) *unused = (h.flags & kUnused) != 0;
    return true;
}

id<MTLFunction> Load(const Key& k, uint32_t stage, std::string* why, bool mark) {
    if (!G.enabled) return nil;
    {
        std::lock_guard<std::mutex> lk(G.mu);
        if (!G.present.count(Id(k))) {
            if (why) *why = "no entry";
            return nil;
        }
    }
    const double t0 = CFAbsoluteTimeGetCurrent();
    const uint8_t* payload = nullptr;
    size_t payload_n = 0;
    std::string fail;
    // The library keeps its bytes, so they are mapped from the file instead of read: macOS can
    // drop the pages again. Entries are only ever replaced or unlinked, never rewritten in place.
    dispatch_data_t dd = MapFile(PathOf(k), kMaxFileBytes);
    const uint8_t* bytes = nullptr;
    size_t bytes_n = 0;
    bool was_unused = false;
    dispatch_data_t whole = dd ? dispatch_data_create_map(dd, (const void**)&bytes, &bytes_n) : nullptr;
    id<MTLFunction> fn = nil;
    if (!whole) {
        fail = "unreadable, empty or over the size limit";
    } else if (Status s = Decode(bytes, bytes_n, k, stage, &payload, &payload_n); s != Status::kOk) {
        fail = StatusName(s);
    } else {
        Header h;
        memcpy(&h, bytes, sizeof(h));
        was_unused = (h.flags & kUnused) != 0;
        @autoreleasepool {
            NSError* e = nil;
            id<MTLLibrary> lib =
                [G.dev newLibraryWithData:dispatch_data_create_subrange(whole, (size_t)(payload - bytes), payload_n)
                                    error:&e];
            if (!lib) {
                fail = std::string("library: ") + (e ? e.localizedDescription.UTF8String : "unknown error");
            } else {
                for (NSString* name in lib.functionNames) {
                    MTLFunctionConstantValues* cv = [MTLFunctionConstantValues new];
                    id<MTLFunction> f = [lib newFunctionWithName:name constantValues:cv error:nil];
                    if (!f) f = [lib newFunctionWithName:name];
                    if (!f || (uint32_t)f.functionType != stage) continue;
                    if (fn) {
                        fail = "more than one function of the stage";
                        fn = nil;
                        break;
                    }
                    fn = f;
                }
                if (!fn && fail.empty()) fail = "no function of the stage";
            }
        }
    }
    G.load_us += (uint64_t)((CFAbsoluteTimeGetCurrent() - t0) * 1e6);
    if (!fn) {
        G.load_fail++;
        fprintf(stderr, "[gnm-lib-store] entry %s unusable (%s): deleted\n", FileName(k).c_str(), fail.c_str());
        // only the caller that removes the entry counts it (another thread may have reported or
        // refused it meanwhile)
        bool was_present;
        {
            std::lock_guard<std::mutex> lk(G.mu);
            was_present = G.present.erase(Id(k)) != 0;
        }
        unlink(PathOf(k).c_str());
        const Key* kp = &k;
        if (was_present) CountFailure(&kp, 1);
        if (why) *why = fail;
        return nil;
    }
    G.loads++;
    if (mark) MarkUsed(k, was_unused);
    return fn;
}

void SetPreparing(bool on) {
    G.preparing = on;
}

bool ReportPipelineFailure(const Key* a, const Key* b) {
    if (G.dir.empty()) return false;
    const Key* keys[2] = {a, b};
    for (const Key* k : keys) {
        if (!k) continue;
        fprintf(stderr, "[gnm-lib-store] a pipeline could not be built from the stored library %s: deleted, compiling the MSL\n",
                FileName(*k).c_str());
        Forget(*k, true);
    }
    return CountFailure(keys, 2);
}

uint32_t Failures() {
    return G.failures.load();
}

void StoreRender(const Key* vs, const Key* ps, MTLRenderPipelineDescriptor* d) {
    if (!G.enabled || !d) return;
    std::vector<Item> items;
    if (vs) items.push_back({*vs, kVertex});
    if (ps) items.push_back({*ps, kFragment});
    if (!Claim(items)) return;
    // The copy keeps the descriptor's binary archives: they are only searched (Metal can take
    // the pipeline's GPU code from them instead of compiling it again), never copied whole.
    MTLRenderPipelineDescriptor* c = [d copy];
    dispatch_async(Writer(), ^{
        WriteEntries(items, ^BOOL(id<MTLBinaryArchive> a, NSError** e) {
            return [a addRenderPipelineFunctionsWithDescriptor:c error:e];
        });
    });
}

void StoreCompute(const Key& cs, MTLComputePipelineDescriptor* d) {
    if (!G.enabled || !d) return;
    std::vector<Item> items{{cs, kKernel}};
    if (!Claim(items)) return;
    MTLComputePipelineDescriptor* c = [d copy];
    dispatch_async(Writer(), ^{
        WriteEntries(items, ^BOOL(id<MTLBinaryArchive> a, NSError** e) {
            return [a addComputePipelineFunctionsWithDescriptor:c error:e];
        });
    });
}

// Every write queued so far raised to user-initiated QoS (the writers run at utility QoS, below the
// game); the group is empty when they are done.
static dispatch_group_t Hurried() {
    dispatch_group_t g = dispatch_group_create();
    const auto mark = [g](dispatch_queue_t q) { // by value: the block runs after this function returned
        dispatch_group_enter(g);
        dispatch_async(q, dispatch_block_create_with_qos_class(DISPATCH_BLOCK_ENFORCE_QOS_CLASS,
                                                               QOS_CLASS_USER_INITIATED, 0, ^{
                                                                   dispatch_group_leave(g);
                                                               }));
    };
    for (dispatch_queue_t w : G.writers) mark(w);
    mark(G.q); // use marks
    return g;
}

void Hurry() {
    if (G.q) Hurried();
}

size_t Queued() {
    std::lock_guard<std::mutex> lk(G.mu);
    return G.pending.size();
}

bool Flush(double timeout_s) {
    if (!G.q) return true;
    return dispatch_group_wait(Hurried(), dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeout_s * NSEC_PER_SEC))) == 0;
}

void PrintStats() {
    if (!G.q) return;
    size_t present;
    uint64_t bytes;
    {
        std::lock_guard<std::mutex> lk(G.mu);
        present = G.present.size();
        bytes = G.bytes;
    }
    fprintf(stderr,
            "[gnm-lib-store] session: %llu loaded (%.0f ms), %llu unusable; %llu written (%.0f ms in the background), "
            "%llu write failures; %zu entries (%zu at start), %.1f MB; %u failures%s\n",
            (unsigned long long)G.loads.load(), G.load_us.load() / 1000.0, (unsigned long long)G.load_fail.load(),
            (unsigned long long)G.writes.load(), G.write_us.load() / 1000.0, (unsigned long long)G.write_fail.load(),
            present, G.opened, bytes / 1048576.0, G.failures.load(), G.enabled ? "" : " (disabled)");
}

} // namespace ps4gnm_lib_store
