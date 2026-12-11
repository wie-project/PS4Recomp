// SPDX-License-Identifier: GPL-2.0-or-later

// The sizes libSceSaveData reports for saves. A game adds up the blocks of all its saves against
// the title's limit and refuses to save when they exceed it, so each save must be reported with
// the size it was made with, not with the largest one.

#include "../host_guest_mem.h"
#include "ps4_savedata.h"
#include "ps4_vfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// What the library uses of the rest of the runtime.
int ps4_vfs_mount(const char *g, const char *h) { (void)g; (void)h; return 0; }
int ps4_vfs_unmount(const char *g) { (void)g; return 0; }
int ps4_vfs_resolve(const char *g, char *o, size_t n) { (void)g; (void)o; (void)n; return -1; }
const char *ps4_vfs_get_app_root(void) { return NULL; }
void ps4_metal_screen_toast(const char *t, unsigned ms);
void ps4_metal_screen_toast(const char *t, unsigned ms) { (void)t; (void)ms; }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static GuestContext C;
static SdMountResult R;

static int mount_save(int i, uint64_t blocks, uint32_t mode) {
    static SdDirName dir;
    static SdMount2 m;
    memset(&dir, 0, sizeof(dir));
    memset(&m, 0, sizeof(m));
    snprintf(dir.data, sizeof(dir.data), "SAVE%d", i);
    m.userId = 1;
    m.dirName = A(&dir);
    m.blocks = blocks;
    m.mountMode = mode;
    return sceSaveDataMount2(&C, &m, &R);
}

static void unmount(void) { CHECK(sceSaveDataUmount(&C, A(&R.mountPoint)) == 0); }

// The number of saves; *total is the sum of their blocks, *least the smallest free space.
static uint32_t search(uint64_t *total, uint64_t *least) {
    static SdDirName names[16];
    static SdSearchInfo infos[16];
    static SdDirNameSearchCond c;
    static SdDirNameSearchResult r;
    memset(&c, 0, sizeof(c));
    memset(&r, 0, sizeof(r));
    c.userId = 1;
    r.dirNames = A(names);
    r.dirNamesNum = 16;
    r.infos = A(infos);
    CHECK(sceSaveDataDirNameSearch(&C, &c, &r) == 0);
    *total = 0;
    *least = UINT64_MAX;
    for (uint32_t i = 0; i < r.setNum; i++) {
        CHECK(infos[i].freeBlocks <= infos[i].blocks);
        *total += infos[i].blocks;
        if (infos[i].freeBlocks < *least) *least = infos[i].freeBlocks;
    }
    return r.setNum;
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    const char *name = argv[1];
    char root[] = "/tmp/savedata_blocks.XXXXXX";
    CHECK(mkdtemp(root) != NULL);
    setenv("PS4RECOMP_DATA_DIR", root, 1);
    C.mem_base = GUEST_MEM;
    C.mem_size = (uint64_t)1 << 47;
    CHECK(sceSaveDataInitialize3(NULL) == 0);
    uint64_t total, least;

    if (!strcmp(name, "eight_small_saves")) {
        // eight saves of 3 MiB are 24 MiB, not 8 GiB
        for (int i = 0; i < 8; i++) {
            CHECK(mount_save(i, 96, SD_MOUNT_MODE_RDWR | SD_MOUNT_MODE_CREATE) == 0);
            unmount();
        }
        CHECK(search(&total, &least) == 8);
        CHECK(total == 8 * 96);
        CHECK(least > 0);
    } else if (!strcmp(name, "size_is_kept")) {
        // mounted again without a size, and with its texts written again: still the size it was made with
        CHECK(mount_save(0, 320, SD_MOUNT_MODE_RDWR | SD_MOUNT_MODE_CREATE) == 0);
        unmount();
        CHECK(mount_save(0, 0, SD_MOUNT_MODE_RDWR) == 0);
        static SdMountInfo info;
        CHECK(sceSaveDataGetMountInfo(&C, A(&R.mountPoint), &info) == 0);
        CHECK(info.blocks == 320 && info.freeBlocks < 320);
        static char title[16] = "again";
        CHECK(sceSaveDataSetParam(&C, A(&R.mountPoint), SD_PARAM_TITLE, A(title), sizeof(title)) == 0);
        unmount();
        CHECK(search(&total, &least) == 1);
        CHECK(total == 320);
    } else if (!strcmp(name, "unknown_size_is_small")) {
        // a save without a size in its param.sfo counts as the smallest one, or as what it uses
        CHECK(mount_save(0, 96, SD_MOUNT_MODE_RDWR | SD_MOUNT_MODE_CREATE) == 0);
        unmount();
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "f=$(find '%s' -name param.sfo) && perl -pi -e 's/SAVEDATA_BLOCKS/SAVEDATA_OTHERS/' \"$f\"", root);
        CHECK(system(cmd) == 0);
        CHECK(search(&total, &least) == 1);
        CHECK(total == SD_BLOCKS_MIN);
        snprintf(cmd, sizeof(cmd), "d=$(find '%s' -name SAVE0) && dd if=/dev/zero of=\"$d/BIG\" bs=1m count=5 2>/dev/null", root);
        CHECK(system(cmd) == 0);
        CHECK(search(&total, &least) == 1);
        CHECK(total > SD_BLOCKS_MIN && total < 2 * SD_BLOCKS_MIN && least == 0);
    } else {
        return 2;
    }
    printf("PASS %s\n", name);
    return 0;
}
