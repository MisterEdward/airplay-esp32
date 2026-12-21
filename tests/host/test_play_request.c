// Every interleaving of a finishing pause with the requests that follow it.
#include "audio_play_request.h"
#include <assert.h>
#include <stdio.h>

static audio_play_request_t request;
static bool pending, engine, fixed;
static int cases, broken;

// Render: 0 capture, 1 see the pause, 2 clear it, 3 stop the engine, 4 check
// for a newer request, 5 apply it (then 4 again), 6 done.
typedef struct {
  int step;
  uint32_t seen;
  bool play;
} render_t;

static void render_step(render_t *r) {
  switch (r->step) {
  case 0:
    r->seen = audio_play_request_get(&request);
    r->step = 1;
    break;
  case 1:
    r->step = pending ? 2 : 6;
    break;
  case 2:
    pending = false;
    r->step = 3;
    break;
  case 3:
    engine = false;
    r->step = fixed ? 4 : 6;
    break;
  case 4:
    r->step = audio_play_request_changed(&request, &r->seen, &r->play) ? 5 : 6;
    break;
  case 5:
    engine = r->play;
    r->step = 4;
    break;
  }
}

// Control: per request, cancel the pending pause, record, apply.
static void control_step(int step, const bool *wanted) {
  const bool play = wanted[step / 3];
  if (step % 3 == 0)
    pending = false;
  else if (step % 3 == 1)
    audio_play_request_set(&request, play);
  else
    engine = play;
}

static void explore(render_t r, int control, int steps, const bool *wanted) {
  if (r.step == 6 && control == steps) {
    cases++;
    broken += engine != wanted[steps / 3 - 1];
    return;
  }
  const audio_play_request_t q = request;
  const bool p = pending, e = engine;
  if (r.step != 6) {
    render_t next = r;
    render_step(&next);
    explore(next, control, steps, wanted);
    request = q, pending = p, engine = e;
  }
  if (control < steps) {
    control_step(control, wanted);
    explore(r, control + 1, steps, wanted);
    request = q, pending = p, engine = e;
  }
}

static int run(bool with_fix, const bool *wanted, int n) {
  fixed = with_fix;
  request = (audio_play_request_t){0};
  audio_play_request_set(&request, true);
  pending = engine = true;
  cases = broken = 0;
  explore((render_t){0}, 0, 3 * n, wanted);
  return broken;
}

int main(void) {
  static const bool resume[] = {true}, stop[] = {true, false},
                    again[] = {true, false, true};
  assert(run(false, resume, 1) > 0); // the bug
  printf("resume undone in %d of %d interleavings before\n", broken, cases);
  assert(run(true, resume, 1) == 0);
  assert(run(true, stop, 2) == 0); // teardown right after a resume
  assert(run(true, again, 3) == 0);
  printf("host play request tests passed (%d interleavings)\n", cases);
  return 0;
}
