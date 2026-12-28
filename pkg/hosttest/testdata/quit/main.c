// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of ps4_quit.c: a quit waits for a save that is being written, and SIGTERM quits that way.
#include "ps4_quit.h"

#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static char g_dir[64];
static _Atomic int g_writing;

static bool writing(void) { return atomic_load(&g_writing) != 0; }
static double age(void) { return ps4_quit_newest_file_age(g_dir); }
static const ps4_quit_saves g_saves = {writing, age};

static double now_s(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

static void make_dir(void) {
  snprintf(g_dir, sizeof(g_dir), "/tmp/ps4quit.XXXXXX");
  CHECK(mkdtemp(g_dir));
}

static void put(const char *name, double age_s) {
  char p[256];
  snprintf(p, sizeof(p), "%s/%s", g_dir, name);
  FILE *f = fopen(p, "w");
  CHECK(f);
  fputs("save", f);
  fclose(f);
  struct timeval t[2];
  gettimeofday(&t[0], NULL);
  const double at = (double)t[0].tv_sec + t[0].tv_usec / 1e6 - age_s;
  t[0].tv_sec = t[1].tv_sec = (time_t)floor(at);
  t[0].tv_usec = t[1].tv_usec = (suseconds_t)((at - floor(at)) * 1e6);
  CHECK(utimes(p, t) == 0);
}

static void sub(const char *name) {
  char p[256];
  snprintf(p, sizeof(p), "%s/%s", g_dir, name);
  CHECK(mkdir(p, 0755) == 0);
}

static void rule(void) {
  CHECK(ps4_quit_may_end(0, false, -1));        // no save at all
  CHECK(ps4_quit_may_end(0, false, 3600));      // an old one
  CHECK(ps4_quit_may_end(0, false, INFINITY));
  CHECK(!ps4_quit_may_end(0, true, 3600));      // being written
  CHECK(!ps4_quit_may_end(0, false, 0));        // just written
  CHECK(!ps4_quit_may_end(0.5, false, PS4_QUIT_SAVE_QUIET_S - 0.01));
  CHECK(ps4_quit_may_end(0.5, false, PS4_QUIT_SAVE_QUIET_S));
  CHECK(ps4_quit_may_end(0, false, -5));        // the clock went back
  CHECK(!ps4_quit_may_end(PS4_QUIT_SAVE_CAP_S - 0.01, true, 0));
  CHECK(ps4_quit_may_end(PS4_QUIT_SAVE_CAP_S, true, 0)); // not for ever
}

static void files(void) {
  make_dir();
  CHECK(age() < 0);
  CHECK(ps4_quit_newest_file_age("/nonexistent/x") < 0);
  CHECK(ps4_quit_newest_file_age("") < 0 && ps4_quit_newest_file_age(NULL) < 0);
  sub("TITLE");
  CHECK(age() < 0); // folders do not count
  put("TITLE/old", 100);
  CHECK(fabs(age() - 100) < 2);
  sub("TITLE/user");
  sub("TITLE/user/save");
  put("TITLE/user/save/new", 5);
  CHECK(fabs(age() - 5) < 2);
  put("TITLE/older", 300);
  CHECK(fabs(age() - 5) < 2);
  put("TITLE/future", -60);
  CHECK(fabs(age() - 5) < 2); // a file from the future does not hide the newest real one
  put("TITLE/user/save/now", -1);
  CHECK(age() >= 0 && age() < 0.5); // a second ahead (a slewed clock): just written
  put("TITLE/user/save/now", 0);
  CHECK(age() < 2);
}

static void *unmount_soon(void *arg) {
  usleep((useconds_t)(uintptr_t)arg * 1000);
  atomic_store(&g_writing, 0);
  return NULL;
}

static void idle(void) {
  make_dir();
  put("old", 100);
  CHECK(ps4_quit_wait_for_saves(&g_saves) < 0.04); // nothing to wait for
}

static void mounted(void) {
  make_dir();
  atomic_store(&g_writing, 1);
  pthread_t t;
  CHECK(pthread_create(&t, NULL, unmount_soon, (void *)400) == 0);
  const double w = ps4_quit_wait_for_saves(&g_saves);
  CHECK(w > 0.35 && w < 2.0);
  pthread_join(t, NULL);
}

static void fresh(void) {
  make_dir();
  put("save", 0);
  const double w = ps4_quit_wait_for_saves(&g_saves);
  CHECK(w > PS4_QUIT_SAVE_QUIET_S - 0.2 && w < PS4_QUIT_SAVE_QUIET_S + 1.0);
}

static void stuck(void) { // a title that never lets its save go
  make_dir();
  atomic_store(&g_writing, 1);
  const double w = ps4_quit_wait_for_saves(&g_saves);
  CHECK(w >= PS4_QUIT_SAVE_CAP_S && w < PS4_QUIT_SAVE_CAP_S + 2.0);
}

// A signal that reaches the sleeping thread ends sleep() and usleep() early (SA_RESTART does not
// restart them), so the child would end by itself, before the second SIGTERM: sleep the whole time.
static void sleep_full(double s) {
  const double end = now_s() + s;
  for (double left = s; left > 0; left = end - now_s()) usleep(left > 0.05 ? 50000 : (useconds_t)(left * 1e6) + 1);
}

static void quit_after_save(int code) {
  ps4_quit_wait_for_saves(&g_saves);
  char p[128];
  snprintf(p, sizeof(p), "%s/complete", g_dir);
  _exit(access(p, F_OK) == 0 ? code : 99);
}

static void quit_never(int code) {
  (void)code;
  sleep_full(30);
}

// A child whose save is being written (for write_ms) gets `terms` SIGTERMs; its exit status and how long
// it took.
static int term_child(void (*quit)(int), int write_ms, int terms, double *took) {
  make_dir();
  int ready[2];
  CHECK(pipe(ready) == 0);
  const pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    atomic_store(&g_writing, 1);
    ps4_quit_on_term(quit);
    CHECK(write(ready[1], "r", 1) == 1);
    sleep_full(write_ms / 1000.0);
    char p[128];
    snprintf(p, sizeof(p), "%s/complete", g_dir);
    FILE *f = fopen(p, "w");
    CHECK(f);
    fclose(f);
    atomic_store(&g_writing, 0);
    sleep_full(30);
    _exit(98);
  }
  char c;
  CHECK(read(ready[0], &c, 1) == 1);
  usleep(50000);
  const double t0 = now_s();
  for (int i = 0; i < terms; i++) {
    CHECK(kill(pid, SIGTERM) == 0);
    usleep(200000);
  }
  int st = 0;
  CHECK(waitpid(pid, &st, 0) == pid);
  *took = now_s() - t0;
  return st;
}

static void term(void) {
  double took;
  const int st = term_child(quit_after_save, 600, 1, &took);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 143); // 99: ended before the save was complete
  CHECK(took > 0.4 && took < 5.0);
}

static void term_twice(void) {
  double took;
  const int st = term_child(quit_never, 60000, 2, &took);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 143);
  CHECK(took < 3.0);
}

int main(int argc, char **argv) {
  static const struct { const char *name; void (*run)(void); } cases[] = {
      {"rule", rule}, {"files", files}, {"idle", idle}, {"mounted", mounted}, {"fresh", fresh},
      {"stuck", stuck}, {"term", term}, {"term-twice", term_twice},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    if (argc > 1 && !strcmp(argv[1], cases[i].name)) {
      cases[i].run();
      printf("PASS %s\n", cases[i].name);
      return 0;
    }
  fprintf(stderr, "no such case\n");
  return 2;
}
