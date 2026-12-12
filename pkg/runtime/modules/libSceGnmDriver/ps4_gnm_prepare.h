// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - fills a title's library store (ps4_gnm_library_store.h) before it is played.
 *
 * The renderer compiles a shader's Metal library when the game first draws with it (100-300 ms in the
 * background, the draws are skipped meanwhile). A pack of the Metal texts the title's shader files
 * translate to (made offline) is compiled here instead, with the renderer's own options and into the
 * renderer's own store: an entry is found by the hash of its text, so a text the renderer never asks
 * for is never used and cannot change what is drawn.
 *
 * A store entry is an archive with one pipeline using the function. The real pipelines are not known
 * here (they depend on the draw's state), so each function gets a stand-in: a vertex shader alone, a
 * pixel shader behind a generated vertex shader that writes the inputs it declares.
 */
#pragma once

#import <Metal/Metal.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ps4gnm_threads {
class Controller;
}

namespace ps4gnm_prepare {

enum Kind : uint32_t {
    kVertex = 1,
    kPixel = 2,
    kCompute = 3,
    // the two vertex shaders of a RectList or per-vertex-parameter draw (ps4_gnm_rectlist.h)
    kCapture = 4,
    kExpansion = 5,
};

struct Text {
    Kind kind;
    std::string msl;
};

// ---- Pack: {u32 'PMSL', u32 kind, u32 bytes, text}*, little-endian (no Metal) ----
// Reads the next text at *at; false at the end or at damaged data (*at stays there then).
bool NextText(const uint8_t* data, size_t n, size_t* at, Text* out);
// Appends a text to a pack.
void PutText(std::vector<uint8_t>* pack, uint32_t kind, const std::string& msl);

// ---- Stage interface of a pixel shader's text as SPIRV-Cross writes it (no Metal) ----
struct PixelInterface {
    std::vector<std::pair<std::string, uint32_t>> inputs; // Metal type, [[user(locnN)]]
    std::vector<std::pair<uint32_t, char>> colors;        // [[color(n)]], 'f' float / 'u' uint / 'i' int
    bool depth = false, stencil = false;
};
PixelInterface ParsePixel(const std::string& msl);
// A vertex shader ("ps4_prepare_vs") that writes every input of `p`.
std::string StandInVertex(const PixelInterface& p);

struct Progress {
    size_t total = 0, done = 0, present = 0, stored = 0, failed = 0;
};
// Compiles the texts of the pack into the open store (ps4gnm_lib_store::Open) on `jobs` threads,
// skipping those with an entry. tick (optional) runs on the calling thread about twice a second.
// seen: the game asked for them in an earlier session (the entries are then not marked unused).
// ctl (optional, ps4_gnm_prepare_threads.h): the thread count then follows it (jobs is not used).
Progress Run(id<MTLDevice> dev, const std::vector<uint8_t>& pack, unsigned jobs, size_t limit,
             const std::function<void(const Progress&)>& tick, bool seen = false, ps4gnm_threads::Controller* ctl = nullptr);

// What the stage of a text is, from its entry point (kVertex for an expansion shader too); 0: none found.
uint32_t KindOf(const std::string& msl);

// The texts of the MSL cache directory without an entry in the open store, as a pack: shaders an earlier
// session compiled whose library was not written (the process was killed, or no pipeline was built).
std::vector<uint8_t> MissingTexts(const std::string& msl_dir);

// Builds the pipelines of pipelines.rec records (ps4_gnm_pipeline_state.h) whose shaders the open
// store holds into the open archive (ps4gnm_pso_archive::Open), skipping those it has. present also
// counts the records whose shaders have no entry. built gets the stable hash of every one added, refused
// (optional) of every one Metal did not make.
Progress RunPipelines(id<MTLDevice> dev, const std::vector<std::string>& states, unsigned jobs,
                      const std::function<void(const Progress&)>& tick, std::vector<uint64_t>* built,
                      std::vector<uint64_t>* refused = nullptr, ps4gnm_threads::Controller* ctl = nullptr);

// The whole file; false (and out empty) if it cannot be read.
bool ReadFile(const std::string& path, std::vector<uint8_t>* out);

} // namespace ps4gnm_prepare
