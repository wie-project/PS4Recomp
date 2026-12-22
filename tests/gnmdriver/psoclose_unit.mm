// Host test of which pipeline-archive files stay closed (PS4_GNM_PSO_BULK words), incl. "2" = all (PS4_LOW_MEMORY).
#include "ps4_gnm_pipeline_archive.h"
#include <stdio.h>
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
namespace ar = ps4gnm_pso_archive;
int main() {
    CHECK(!ar::StaysClosed(0, 0, nullptr) && !ar::StaysClosed(81, 64, nullptr));              // stock: play files open
    CHECK(ar::StaysClosed(56, 512, nullptr) && ar::StaysClosed(ar::kPreparedFirst, 64, nullptr));
    CHECK(!ar::StaysClosed(56, 512, "1") && !ar::StaysClosed(ar::kPreparedFirst, 64, "1"));     // bulk: all open
    CHECK(ar::StaysClosed(0, 0, "2") && ar::StaysClosed(81, 64, "2") && ar::StaysClosed(9999, 1, "2")); // all closed
    CHECK(!ar::StaysClosed(81, 64, "22") && !ar::StaysClosed(81, 64, "0") && !ar::StaysClosed(81, 64, ""));
    if (fails) return 1;
    printf("psoclose_unit: OK\n");
    return 0;
}
