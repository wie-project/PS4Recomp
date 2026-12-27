// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - cached shader translations read ahead of the command processor (PS4_GNM_GCN_AHEAD=1).
 *
 * The first frame of a scene asks for hundreds of cached translations, one after the other on the
 * command processor's thread: 0.2 ms each to read, check and rebuild (0.6 ms when the game fills the
 * memory), 0.1-0.3 s in one frame. Which programs it will ask for stands in the command buffer it was
 * just given: they are looked for there, and rebuilt on other threads while it works its way to them.
 *
 * Nothing depends on it: what is not ready when it is asked for is read as before, and what is never
 * asked for is thrown away after some seconds.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps4gnm_ahead {

// The SH registers (from 0x2C00) that hold the low half of a program's address: PS, VS, GS, ES, HS, LS, CS.
inline constexpr uint32_t kProgramRegs[] = {0x08, 0x48, 0x88, 0xC8, 0x108, 0x148, 0x20C};

// Calls found(address) for every program address that n words of PM4 packets set, in their order.
// load(address, dwords, &out): the words of an indirect buffer, false: not followed.
template <class Found, class Load>
void ScanPrograms(const uint32_t* w, size_t n, Found&& found, Load&& load, int depth = 0) {
    for (size_t i = 0; i < n;) {
        const uint32_t h = w[i];
        if (h == 0 || (h >> 30) == 2) { // filler
            ++i;
            continue;
        }
        const size_t body = ((h >> 16) & 0x3FFF) + 1;
        if (body > n - i - 1) return; // cut off, or not packets
        const uint32_t* p = w + i + 1;
        i += 1 + body;
        if ((h >> 30) != 3) continue;
        const uint32_t op = (h >> 8) & 0xFF;
        if (op == 0x76) { // SET_SH_REG
            const uint64_t first = p[0] & 0xFFFF, end = first + (body - 1);
            for (const uint64_t lo : kProgramRegs) {
                if (lo < first || lo >= end) continue;
                const uint32_t hi = lo + 1 < end ? p[1 + (lo + 1 - first)] & 0xFF : 0;
                const uint64_t address = (uint64_t)hi << 40 | (uint64_t)p[1 + (lo - first)] << 8;
                if (address) found(address);
            }
        } else if (op == 0x3F && body >= 3 && depth < 3) { // INDIRECT_BUFFER
            std::vector<uint32_t> ib;
            const uint64_t address = ((uint64_t)p[0] & ~3ull) | (uint64_t)(p[1] & 0xFFFF) << 32;
            const uint32_t dwords = p[2] & 0xFFFFF;
            if (address && dwords && load(address, dwords, &ib)) ScanPrograms(ib.data(), ib.size(), found, load, depth + 1);
        }
    }
}

// Which program addresses are news: not met for a while. One thread.
class Seen {
  public:
    explicit Seen(uint64_t gap_ns) : gap_ns_(gap_ns) {}
    bool News(uint64_t address, uint64_t now_ns) {
        if (last_.size() > kMax) last_.clear();
        auto [it, first] = last_.try_emplace(address, now_ns);
        const bool news = first || now_ns - it->second > gap_ns_;
        it->second = now_ns;
        return news;
    }

  private:
    static constexpr size_t kMax = 65536;
    const uint64_t gap_ns_;
    std::unordered_map<uint64_t, uint64_t> last_;
};

// Objects made ahead, by name. Any thread. What is in it is owned by it until it is taken.
template <class T>
class Ready {
  public:
    Ready(void (*destroy)(T*), size_t limit) : destroy_(destroy), limit_(limit) {}
    Ready(const Ready&) = delete;
    Ready& operator=(const Ready&) = delete;

    // True: the caller makes the object and hands it to Put. False: it is there or being made, or there
    // is no room.
    bool Claim(const std::string& name) {
        std::lock_guard<std::mutex> lk(mu_);
        if (slots_.size() >= limit_) return false;
        return slots_.try_emplace(name).second;
    }

    // After Claim; nullptr: it could not be made.
    void Put(const std::string& name, T* object, uint64_t now_ns) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = slots_.find(name);
            if (it != slots_.end()) {
                if (object && !it->second.late) {
                    it->second.object = object;
                    it->second.ns = now_ns;
                    return;
                }
                slots_.erase(it);
            }
        }
        if (object) destroy_(object);
    }

    // The object, now the caller's; nullptr: there is none (one still being made is no longer wanted).
    T* Take(const std::string& name) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = slots_.find(name);
        if (it == slots_.end()) return nullptr;
        T* object = it->second.object;
        if (!object) {
            it->second.late = true;
            return nullptr;
        }
        slots_.erase(it);
        return object;
    }

    // Destroys what was made before then and never taken; how many.
    size_t Expire(uint64_t before_ns) {
        std::vector<T*> old;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto it = slots_.begin(); it != slots_.end();) {
                if (it->second.object && it->second.ns < before_ns) {
                    old.push_back(it->second.object);
                    it = slots_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (T* o : old) destroy_(o);
        return old.size();
    }

    size_t Size() {
        std::lock_guard<std::mutex> lk(mu_);
        return slots_.size();
    }

  private:
    struct Slot {
        T* object = nullptr; // nullptr: being made
        uint64_t ns = 0;
        bool late = false;
    };
    void (*const destroy_)(T*);
    const size_t limit_;
    std::mutex mu_;
    std::unordered_map<std::string, Slot> slots_;
};

} // namespace ps4gnm_ahead
