// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - how many threads the before-play shader work (ps4_gnm_prepare.h) uses.
 *
 * No fixed number: the start is max(0.8 x active CPUs, Metal's own compile-task limit), capped at the
 * active CPUs, at least 2. While a phase runs, windows of a few seconds measure items finished per second
 * and the count is moved by one thread at a time toward the faster side (bounded 2..active CPUs). The
 * best count is remembered per machine (model, CPUs, Metal limit, OS major) in a small file of the local
 * cache directory, and the next start begins there. PS4_GNM_PREPARE_THREADS=n fixes the count (no
 * adapting, nothing remembered). No Metal or Foundation in here: host tests drive it with synthetic curves.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ps4gnm_threads {

// max(floor(0.8 * cpus), metal_limit), at most cpus, at least 2.
inline unsigned StartCount(unsigned cpus, unsigned metal_limit) {
    if (cpus < 1) cpus = 1;
    unsigned n = std::max<unsigned>((unsigned)(cpus * 8u / 10u), metal_limit);
    n = std::min(n, cpus);
    return std::max(n, 2u);
}

// A fixed count from the environment value (PS4_GNM_PREPARE_THREADS); 0: none or not a number.
inline unsigned ParseOverride(const char* e) {
    if (!e || !e[0]) return 0;
    char* end = nullptr;
    const long v = strtol(e, &end, 10);
    if (end == e || *end || v < 1 || v > 1024) return 0;
    return (unsigned)v;
}

// Hill climbing on a measured rate, one thread a step. Feed each window's rate to Observe(); it returns
// the count to run the next window with. Moves up while the rate gains more than 3 %, moves down while it
// loses less than 3 % of the best (fewer threads for the same speed), turns round at a loss, and settles
// after two losses in a row (or at a bound). Settled, the best count is kept.
class Tuner {
public:
    Tuner(unsigned start, unsigned lo, unsigned hi) : lo_(std::max(1u, lo)), hi_(std::max(lo_, hi)) {
        cur_ = best_n_ = std::min(std::max(start, lo_), hi_);
    }
    unsigned Observe(double rate) {
        windows_++;
        if (settled_) return best_n_;
        if (windows_ == 1) {
            best_rate_ = rate;
            best_n_ = cur_;
            dir_ = cur_ < hi_ ? 1 : -1;
            return Move();
        }
        const bool better = dir_ > 0 ? rate > best_rate_ * kGain : rate >= best_rate_ * kKeep;
        if (better) {
            best_n_ = cur_;
            best_rate_ = std::max(best_rate_, rate);
            fails_ = 0;
            return Move();
        }
        fails_++;
        cur_ = best_n_;
        dir_ = -dir_;
        if (fails_ >= 2) return Settle();
        return Move();
    }
    unsigned Current() const { return cur_; }
    unsigned Best() const { return best_n_; }
    bool Settled() const { return settled_; }
    unsigned Windows() const { return windows_; }

private:
    static constexpr double kGain = 1.03, kKeep = 0.97;
    unsigned Move() {
        const long next = (long)cur_ + dir_;
        if (next < (long)lo_ || next > (long)hi_) {
            // at a bound: try the other side once from the best, unless that was just tried
            if (fails_ > 0 || cur_ != best_n_) return Settle();
            dir_ = -dir_;
            const long n2 = (long)cur_ + dir_;
            if (n2 < (long)lo_ || n2 > (long)hi_) return Settle();
            fails_ = 1;
            cur_ = (unsigned)n2;
            return cur_;
        }
        cur_ = (unsigned)next;
        return cur_;
    }
    unsigned Settle() {
        settled_ = true;
        cur_ = best_n_;
        return cur_;
    }
    unsigned lo_, hi_, cur_ = 0, best_n_ = 0, windows_ = 0, fails_ = 0;
    int dir_ = 1;
    double best_rate_ = 0;
    bool settled_ = false;
};

// The threads' side: workers 0..hi-1 exist, worker id runs while id < Active(). Tick() is called by the
// waiting thread with the items finished so far and the clock; every window it asks the Tuner.
class Controller {
public:
    // adapt false: a fixed count (the override, or the remembered one when asked not to adapt).
    Controller(unsigned start, unsigned lo, unsigned hi, bool adapt, double window_s)
        : tuner_(start, lo, hi), adapt_(adapt), window_(window_s), hi_(std::max(hi, 1u)) {
        active_ = tuner_.Current();
        start_ = active_;
    }
    unsigned Active() const { return active_.load(std::memory_order_relaxed); }
    unsigned Threads() const { return hi_; } // how many workers to create
    bool Allowed(unsigned id) const { return id < Active(); }
    unsigned Start() const { return start_; }
    unsigned Best() const { return tuner_.Best(); }
    unsigned Windows() const { return tuner_.Windows(); }
    bool Settled() const { return tuner_.Settled(); }
    void Tick(size_t done, double now) {
        if (!adapt_) return;
        if (!began_) {
            began_ = true;
            w0_ = now;
            d0_ = done;
            return;
        }
        if (now - w0_ < window_) return;
        const double rate = (double)(done - d0_) / (now - w0_);
        w0_ = now;
        d0_ = done;
        active_ = tuner_.Observe(rate);
    }
    // The count to remember: the best one found, or the one started with when no window was measured.
    unsigned Learned() const { return tuner_.Windows() >= 2 ? tuner_.Best() : start_; }

private:
    Tuner tuner_;
    std::atomic<unsigned> active_{0};
    bool adapt_;
    double window_;
    unsigned hi_, start_ = 0;
    bool began_ = false;
    double w0_ = 0;
    size_t d0_ = 0;
};

// ---- The memory: one "key<TAB>count" line per machine and phase (no Metal) ----
inline std::string Key(const std::string& model, unsigned cpus, unsigned metal_limit, unsigned os_major, const char* phase) {
    return model + "|" + std::to_string(cpus) + "|" + std::to_string(metal_limit) + "|" + std::to_string(os_major) + "|" + phase;
}

struct Entry {
    std::string key;
    unsigned count;
};

// Reads the file; lines that are not "key<TAB>count" (counts 1..1024) are dropped, a missing or unreadable
// file is an empty list.
inline std::vector<Entry> Load(const std::string& path) {
    std::vector<Entry> out;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return out;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char* tab = strchr(line, '\t');
        if (!tab || tab == line) continue;
        *tab = 0;
        char* end = nullptr;
        const long v = strtol(tab + 1, &end, 10);
        if (end == tab + 1 || v < 1 || v > 1024 || (*end && *end != '\n' && *end != '\r')) continue;
        out.push_back({line, (unsigned)v});
    }
    fclose(f);
    return out;
}

inline unsigned Find(const std::vector<Entry>& es, const std::string& key) {
    for (const Entry& e : es)
        if (e.key == key) return e.count;
    return 0;
}

// Sets one machine's count and writes the file (through a temporary file, renamed); false if it cannot.
inline bool Save(const std::string& path, const std::string& key, unsigned count) {
    if (path.empty() || key.empty() || key.find_first_of("\t\n") != std::string::npos || count < 1 || count > 1024) return false;
    std::vector<Entry> es = Load(path);
    bool found = false;
    for (Entry& e : es)
        if (e.key == key) e.count = count, found = true;
    if (!found) es.push_back({key, count});
    const std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = true;
    for (const Entry& e : es) ok = ok && fprintf(f, "%s\t%u\n", e.key.c_str(), e.count) > 0;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
}

} // namespace ps4gnm_threads
