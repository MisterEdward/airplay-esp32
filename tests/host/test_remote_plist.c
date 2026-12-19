// SPDX-License-Identifier: GPL-3.0-or-later
// Build the AirPlay 2 remote control plists (rtsp_remote.c) and write each
// one to <dir>/<name>.bplist for test_remote_plist.py, which decodes them with
// plistlib.  Every smaller output capacity must fail cleanly (return 0) under
// the sanitizers, and every larger one must give the same bytes.
#include "audio_stream.h"
#include "plist.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GROUP      "343F4AF7-9158-4466-AC59-250A1281FFD6"
#define COMMAND_ID "11111111-2222-4333-8444-555555555555"

// Only bplist_build_stream_setup uses it; not under test here.
bool audio_stream_uses_buffer(audio_stream_type_t type) {
  (void)type;
  return false;
}

typedef enum { ARCHIVE, COMMAND, VOLUME } kind_t;
typedef struct {
  kind_t kind;
  unsigned command;
  double volume;
  const double *position;
} req_t;

static size_t build(const req_t *r, uint8_t *out, size_t cap) {
  if (r->kind == ARCHIVE)
    return bplist_build_group_archive(out, cap, GROUP);
  if (r->kind == VOLUME)
    return bplist_build_volume_command(out, cap, r->volume);
  uint8_t archive[512];
  size_t alen = bplist_build_group_archive(archive, sizeof(archive), GROUP);
  return alen ? bplist_build_media_remote_command(out, cap, r->command,
                                                  COMMAND_ID, archive, alen,
                                                  r->position)
              : 0;
}

static bool emit(const char *dir, const char *name, const req_t *r) {
  uint8_t ref[4096];
  size_t len = build(r, ref, sizeof(ref));
  if (!len) {
    fprintf(stderr, "%s: no output\n", name);
    return false;
  }
  for (size_t cap = 0; cap <= len + 1; cap++) {
    uint8_t *out = malloc(cap ? cap : 1);
    size_t got = build(r, out, cap);
    bool ok = cap < len ? got == 0 : got == len && !memcmp(out, ref, len);
    free(out);
    if (!ok) {
      fprintf(stderr, "%s: capacity %zu gave %zu (need %zu)\n", name, cap, got,
              len);
      return false;
    }
  }
  char path[512];
  snprintf(path, sizeof(path), "%s/%s.bplist", dir, name);
  FILE *f = fopen(path, "wb");
  bool ok = f && fwrite(ref, 1, len, f) == len;
  if (f)
    fclose(f);
  return ok;
}

int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  bool ok = emit(argv[1], "archive", &(req_t){.kind = ARCHIVE});
  for (unsigned c = 0; c <= 5; c++) {
    char name[16];
    snprintf(name, sizeof(name), "command%u", c);
    ok = emit(argv[1], name, &(req_t){.kind = COMMAND, .command = c}) && ok;
  }
  double start = 0, middle = 71.25;
  ok = emit(argv[1], "seek0",
            &(req_t){.command = 24, .kind = COMMAND, .position = &start}) &&
       ok;
  ok = emit(argv[1], "seek71",
            &(req_t){.command = 24, .kind = COMMAND, .position = &middle}) &&
       ok;
  ok = emit(argv[1], "volume0", &(req_t){.kind = VOLUME, .volume = 0.0}) && ok;
  ok =
      emit(argv[1], "volume42", &(req_t){.kind = VOLUME, .volume = 0.42}) && ok;
  ok = emit(argv[1], "volume1", &(req_t){.kind = VOLUME, .volume = 1.0}) && ok;
  puts(ok ? "PASS: remote plists build at every capacity" : "FAIL");
  return ok ? 0 : 1;
}
