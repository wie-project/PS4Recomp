// Host test of ps4_gnm_compile_status.h (run by tools/compile_notice_unit.sh): the counts of compiles
// in flight stay balanced across threads, and the draws left out are counted per frame.
#include <cstdio>
#include <thread>
#include <vector>
#include "ps4_gnm_compile_status.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static bool early(bool fail) {
    ps4gnm_compile::Scope compiling;
    return !fail; // a failed compile returns early: counted out too
}

int main() {
    auto& s = ps4gnm_compile::g_status;
    CHECK(s.in_flight == 0);
    {
        ps4gnm_compile::Scope a;
        CHECK(s.in_flight == 1);
        ps4gnm_compile::Begin(); // an asynchronous one that outlives the scope
    }
    CHECK(s.in_flight == 1);
    ps4gnm_compile::End();
    early(true), early(false);
    CHECK(s.in_flight == 0);

    std::vector<std::thread> t;
    for (int i = 0; i < 8; i++)
        t.emplace_back([] {
            for (int k = 0; k < 10000; k++) {
                ps4gnm_compile::Scope a;
                ps4gnm_compile::Begin();
                ps4gnm_compile::End();
            }
        });
    for (auto& x : t) x.join();
    CHECK(s.in_flight == 0);

    ps4gnm_compile::NoteFrame(0);
    CHECK(s.draws_waiting == 0);
    ps4gnm_compile::NoteFrame(17);
    CHECK(s.draws_waiting == 17);
    ps4gnm_compile::NoteFrame(20);
    CHECK(s.draws_waiting == 3);
    ps4gnm_compile::NoteFrame(20);
    CHECK(s.draws_waiting == 0);
    if (!fails) puts("compile_status: OK");
    return fails != 0;
}
