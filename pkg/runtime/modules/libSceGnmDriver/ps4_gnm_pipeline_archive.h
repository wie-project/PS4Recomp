// Persistent Metal binary archive of the game's pipelines (their GPU code), so a pipeline built
// in an earlier session loads in about a millisecond. Earlier measurements showed the system
// Metal pipeline cache is not reliable across rebuilds of the game; this archive does not
// depend on it.
#pragma once
#import <Metal/Metal.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace ps4gnm_pso_archive {
// Opens the archive files written earlier (<dir>/pipelines-<n>.metalar, only read) and their key
// index <dir>/pipelines_archived.bin (which records the keys of each file), and starts a new
// archive for additions. Each save writes the additions since the previous save into the next
// pipelines-<n>.metalar file; a save also starts after every 64 additions, the periodic save
// only once there are 16. The index starts with a header (OS build and GPU name);
// on a different header or a corrupt index everything is deleted and a new archive started. With
// more than 128 files or more than budget_bytes in them, the oldest files and their keys are
// deleted down to 3/4 of both limits; an unreadable file is deleted with its keys. Once the files
// pass budget_bytes during a session, no more pipelines are added. Leftover temporary files of
// processes that no longer run are removed. Returns false (archive disabled) only when Metal
// cannot create an archive or the index cannot be written, or with PS4_GNM_NO_PSO_ARCHIVE=1
// (only the value "1").
// Only one process changes the directory: Open takes <dir>/pipelines.lock (flock, held until the
// process ends). If another process holds it, the archive opens lookup only: the files its index
// lists are attached and their keys known, but nothing is added, saved, evicted, rewritten or
// cleaned up (returns false only if the index is missing or not for this OS/GPU).
// Only the pipelines real play used are opened at the start. The files of a whole-title preparation
// (numbered from kPreparedFirst, WritePrepared; before that: those of more than kBulkKeys pipelines) stay
// closed: Metal keeps every pipeline of an open file in memory, used or not (30 files of 512 took 3.4 GiB
// and 5 s, 48 files of play 79 MiB and 0.3 s). Contains() is false for their pipelines; one the game asks
// for is built in the background (BuildClosed), and archived as used from then on. Closed files count for
// budget_bytes, not for the 128 files. PS4_GNM_PSO_BULK=1 opens them all.
bool Open(id<MTLDevice> dev, const std::string& dir, uint64_t budget_bytes);
// Before Open: keys of pipelines the title's record names; a file that holds one is not evicted.
void SetProtected(std::unordered_set<uint64_t> keys);
constexpr size_t kBulkKeys = 128;
constexpr int kPreparedFirst = 10000;
// True if file number file_no with `keys` pipelines stays closed (bulk: PS4_GNM_PSO_BULK, or nullptr).
// PS4_GNM_PSO_BULK=2 (set by PS4_LOW_MEMORY unless the word is set): every file stays closed, those of play too; a
// pipeline the game asks for is looked up in its file on demand (Metal holds an open file's pipelines in memory:
// 216 play files of 8 k pipelines took 0.8 GiB of heap).
inline bool StaysClosed(int file_no, size_t keys, const char* bulk) {
    if (bulk && bulk[0] == '2' && !bulk[1]) return true;
    return (file_no >= kPreparedFirst || keys > kBulkKeys) && !(bulk && bulk[0] == '1' && !bulk[1]);
}
// What an open file takes in memory, from measurements (a 43 MB file of 512 pipelines 240 MiB, a 12 MB one
// 190, a 3.5 MB one of 64 pipelines 3 to 7): more than its size, and faster with the count.
inline uint64_t EstimateBytes(uint64_t file_bytes, size_t keys) {
    return file_bytes * 2 + (uint64_t)keys * keys * 600;
}
// A closed file opened for one pipeline stays open for its neighbours (they were recorded together), until
// nothing asked for one for idle_ns or the open ones take more than cap together: which of them to close.
struct DemandFile {
    int file_no;
    uint64_t bytes, last_ns;
};
inline std::vector<int> DemandToClose(std::vector<DemandFile> open, uint64_t now, uint64_t cap, uint64_t idle_ns) {
    std::vector<int> out;
    std::sort(open.begin(), open.end(), [](const DemandFile& a, const DemandFile& b) { return a.last_ns < b.last_ns; });
    uint64_t total = 0;
    for (const DemandFile& f : open) total += f.bytes;
    for (const DemandFile& f : open) {
        if (total <= cap && now - f.last_ns < idle_ns) break; // the later ones are younger still
        out.push_back(f.file_no);
        total -= f.bytes;
    }
    return out;
}
// The files written from now on are those of a whole-title preparation.
void WritePrepared();
struct Stats {
    size_t known = 0;                // pipelines in the open files and those added
    size_t closed = 0, closed_files = 0;
    uint64_t asked = 0;              // pipelines of closed files the game asked for
    uint64_t from_file = 0;          // of them, loaded from their file (the others were compiled)
    size_t open_files = 0;           // closed files open at the moment
    uint64_t open_bytes = 0;         // their estimated memory
};
Stats GetStats();
bool Enabled();
// True if Open found the directory owned by another process.
bool LookupOnly();
// Makes pipeline creation look in the archive first (descriptor.binaryArchives).
void Attach(MTLRenderPipelineDescriptor* d);
void Attach(MTLComputePipelineDescriptor* d);
// True if the pipeline with this stable key is in the archive or queued for it.
bool Contains(uint64_t stable_key);
// True if only a file that stays closed holds the pipeline: building it takes as long as a new one.
bool InClosedFile(uint64_t stable_key);
// Whether the renderer builds a pipeline inside the frame, or in the background with its draw left out
// meanwhile. Inside the frame only what is quick there, i.e. what an open archive holds (`archived`): the
// list of pipelines built by earlier sessions (`listed`) also names those whose archive is closed, was
// deleted or was never written, and they take Metal 20 to 90 ms each. Without an archive the list is all
// there is to go by. A pass without depth is drawn once for the whole screen and may not be left out.
// trust_list: PS4_GNM_PSO_TRUST_LIST=1, every listed one inside the frame, as before.
inline bool BuiltInFrame(bool can_wait, bool archive, bool archived, bool listed, bool closed, bool trust_list) {
    if (!can_wait) return true;
    if (trust_list || !archive) return listed && !closed;
    return archived;
}
// Builds such a pipeline without the caller waiting: a queue of its own opens its file and loads it, or,
// if the file takes more than a quarter of the cap (PS4_GNM_PSO_DEMAND_MB, default 256; 0: never opened),
// Metal compiles it in the background. done runs on another thread.
void BuildClosed(uint64_t stable_key, MTLRenderPipelineDescriptor* d, void (^done)(id<MTLRenderPipelineState>, NSError*));
// Adds the pipeline's GPU code to the archive on its queue (the descriptor is copied).
void Add(uint64_t stable_key, MTLRenderPipelineDescriptor* d);
void Add(uint64_t stable_key, MTLComputePipelineDescriptor* d);
// How many additions start a save (0: the default, 64). A preparation adds thousands at once: more per
// file keeps them within the 128 files.
void SetSaveBatch(size_t n);
// Pipelines passed to Add that are not in the archive yet.
size_t Pending();
// Writes the additions since the last save into a new archive file (temporary file + rename)
// after the queued additions; waits at most timeout_s. Returns false on error or timeout.
bool SaveNow(double timeout_s);
// Saves every period_s seconds while there are unsaved additions.
void StartPeriodicSave(double period_s);
} // namespace ps4gnm_pso_archive

// Called by ps4_host_quit (core/recomp_runtime.c, weak reference).
extern "C" void ps4_gnm_pso_archive_save_for_quit(double timeout_s);
