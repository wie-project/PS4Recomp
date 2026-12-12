// SPDX-License-Identifier: GPL-2.0-or-later
// PS4Recomp - ending the program without cutting a save short (ps4_host_quit, core/recomp_runtime.c).
//
// A quit - the window's close button, Cmd+Q, or SIGTERM - used to end the process whatever the guest was
// doing. A title that was just writing its save then left half of it. Now a quit waits until no save data
// call is under way and the newest save file has been left alone for a moment, at most some seconds.
#ifndef PS4_QUIT_H
#define PS4_QUIT_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// A save file that was not written for this long is complete.
#define PS4_QUIT_SAVE_QUIET_S 1.0
// The longest a quit waits for a save.
#define PS4_QUIT_SAVE_CAP_S 10.0

// Whether a quit asked for `waited` seconds ago may go on. writing: a save data call is under way;
// age: seconds since the newest save file was written, negative if there is none or the clock went back.
bool ps4_quit_may_end(double waited, bool writing, double age);

// Seconds since the newest regular file below dir (and its folders, some levels deep) was written;
// negative if there is none. Files more than 2 s in the future are left out; one less far ahead
// counts as just written.
double ps4_quit_newest_file_age(const char *dir);

// What a quit has to know of the saves (libSceSaveData).
typedef struct {
  bool (*writing)(void);
  double (*age)(void);
} ps4_quit_saves;

// Waits until ps4_quit_may_end. Returns the seconds it took.
double ps4_quit_wait_for_saves(const ps4_quit_saves *saves);

// From now on SIGTERM calls quit(143) on a thread of its own instead of ending the process at once; a
// second SIGTERM ends it at once. Later calls do nothing.
void ps4_quit_on_term(void (*quit)(int code));

#ifdef __cplusplus
}
#endif

#endif
