/* Two sessions, one toy game each, a bad network between them, and virtual time.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/session.h"
#include "omc/live.h"
#include "omc/udp.h"
#include "../src/evidence.h"
#include "../src/session_internal.h"
#include "toy.h"

static uint32_t meet_us;
static const char* schema_of[2];
static uint16_t width_of[2] = {TOY_BYTES, TOY_BYTES};
static const char* release_of[2] = {"", ""};
static const char* equiv_of[2]; /* each side's OMC_EQUIV, NULL: none */
static const char* player = "A\nB";
static int unclean; /* the host sends inputs as they are */
static int failed, quiet, careless; /* careless: the host checks nothing */
int omc_session_rogue_setup(omc_session*);
/* For omc_session_fail_sends: the RESULT's signature, ours and theirs, what every signature is over, and
 * keeping the other player's identity. */
enum { FAIL_SIGN = 256, FAIL_VERIFY, FAIL_PART, FAIL_IDENTITY };
int omc_session_rogue_skip(omc_session*, const uint8_t* body, size_t);
int omc_session_fail_sends(omc_session*, int type, int n);
#define CHECK(x) \
  do { \
    if (!(x) && !quiet) failed++, printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); \
  } while (0)

typedef struct {
  const char* name;
  uint32_t one_way_us, jitter_us, loss, dup, skew; /* loss, dup: per 1000. skew: per 100000 */
  int delay, window, cheat, frames, new_delay, spare; /* spare: 1 = roll back early, refresh */
} net;

typedef struct {
  uint64_t at;
  int to;
  size_t len;
  uint8_t b[1200];
} flying;

static flying air[4096];
static int n_air, pick_leaves;
static const net* cfg;
static uint64_t t_now;
static uint32_t rnd = 7;
enum workload { UNTIMED, VARIABLE, STEADY, SPIKE };
static enum workload timed;
static uint32_t budget;
static int pacing_mode, long_match;
static size_t token_len = 3;
/* Wall time on the caller, including signed completion, excluding teardown.
 * Informational only: scheduling and filesystem latency vary between hosts. */
static uint64_t update_us, max_update_us, update_calls;
static uint32_t extra_delay;
static uint64_t spike_start, spike_end;
/* --skip: from the first SKIP to this side on (or the first LEAVE), nothing reaches it for cut_us */
static int cutting, cut_leave;
static uint32_t cut_frame; /* or from this frame of the sender's game on, before its input is out */
static uint64_t cut_until, cut_us = 1000000;
static uint32_t cut_at; /* the sender's frame then */

static uint32_t roll(uint32_t n) {
  rnd = rnd * 1664525u + 1013904223u;
  return (rnd >> 8) % n;
}

typedef struct {
  omc_session* s;
  toy game, saved[64];
  uint32_t bot;
  uint8_t in[8], setup[8];
  int unsafe, me, mute, swap, ports, playing, results, desyncs, left, connected, rejected, advanced;
  char why[80];
  uint64_t final_l1;
  uint32_t inputs_seen;
  uint32_t pick, picked, n_selects, backwards, in_match; /* SELECT: newest seen, how many, problems */
  int hold, held; /* guest: its player is still choosing, so it doesn't get to the start yet */
  int load_notes; /* OMC_SLOW "load": the other side is heard but hasn't played its first frame */
  uint64_t clock, trace;
  int32_t adjustment, last_adjustment;
  uint64_t last_step, steps[5];
  uint32_t corrections, flips, positive, negative, last_step_frame, peak_flips, before_spike;
  uint32_t settled_samples, settled_inside;
  float peak_lead;
  uint32_t replays, peak_us, raised_at, fell_at, peak_delay, expensive_p95, clock_calls;
  uint64_t raised_us, recovered_us, fell_us;
  uint32_t quit_at, again_at; /* --skip: this player's quit buttons, and restart button, on these frames. 0: never */
  uint32_t skip_at;           /* --skip: say so on this frame, whatever the game shows. 0: never */
  int skipped, lie, changed, last_action;
  uint32_t skip_frame;
  uint8_t buttons[2][4096];
} side;

enum { QUIT = 4, AGAIN = 8 }; /* toy buttons the toy itself ignores */
static int skipping;

static uint64_t frame_clock(void* ctx) {
  side* d = (side*)ctx;
  d->clock_calls++;
  return d->clock;
}

static void fly(void* ctx, const void* p, size_t len) {
  int copies = 1 + (roll(1000) < cfg->dup), to = !((side*)ctx)->me;
  if (schema_of[!to] && ((const uint8_t*)p)[5] == 1) {
    /* These unsigned HELLOs have no identity and fit in one piece. Field 12 is last. */
    size_t n = strlen(schema_of[!to]);
    const uint8_t* field = (const uint8_t*)p + len - 8 - n - 7;
    CHECK(field[0] == 12 && !memcmp(field + 1, "\0\0\0", 3) && field[4] == n + 2);
    CHECK(field[5] == 0 && field[6] == width_of[!to] && !memcmp(field + 7, schema_of[!to], n));
  }
  if (len == 24 + 5 + 8 && ((const uint8_t*)p)[5] == 34 && !memcmp((const uint8_t*)p + 24, "picks", 5))
    pick_leaves++;
  if (cutting && !cut_until && to == cutting - 1 &&
      (((const uint8_t*)p)[5] == 11 || (cut_leave && ((const uint8_t*)p)[5] == 34) ||
       (cut_frame && ((side*)ctx)->playing && ((side*)ctx)->game.frame >= cut_frame)))
    cut_until = t_now + cut_us, cut_at = ((side*)ctx)->game.frame;
  if (cutting && to == cutting - 1 && t_now < cut_until) return;
  if (roll(1000) < cfg->loss) return;
  while (copies-- && n_air < 4096) {
    flying* f = &air[n_air++];
    f->at = t_now + cfg->one_way_us + (cfg->jitter_us ? roll(cfg->jitter_us) : 0);
    if (to) f->at += extra_delay;
    if (!to && t_now >= spike_start && t_now < spike_end) f->at += 75000;
    f->to = to, f->len = len;
    memcpy(f->b, p, len);
  }
}

static void deliver(side* d, uint64_t now) {
  int i;
  for (i = 0; i < n_air; i++)
    if (air[i].to == d->me && air[i].at <= now) {
      flying f = air[i];
      air[i--] = air[--n_air];
      omc_receive(d->s, f.b, f.len, now);
    }
}

static int n_early, n_kept, n_spared;
static void run_events(side* d, uint64_t now);

/* Inputs that come while a rollback's frames run. One for a frame still to run costs nothing more; one for
 * a frame already run still rolls back. */
static void refresh(side* d, uint32_t frame, uint64_t now) {
  omc_stats was = {sizeof was}, st = {sizeof st};
  deliver(d, now);
  omc_get_stats(d->s, &was);
  omc_refresh(d->s, frame);
  omc_get_stats(d->s, &st);
  if (!was.wrong_frames) return;
  if (was.frame - was.wrong_frames < frame) {
    n_kept++;
    CHECK(st.wrong_frames == was.wrong_frames);
  } else {
    n_spared++;
    CHECK(!st.wrong_frames);
  }
}

static void frame(side* d, uint64_t now) {
  int i;
  if (cfg->spare && d->playing) {
    omc_stats st = {sizeof st};
    omc_get_stats(d->s, &st);
    if (st.wrong_frames) n_early++, run_events(d, now);
  }
  if (d->playing && !d->mute) {
    toy_bot(&d->bot, d->in);
    if (skipping) { /* the frame this input is for, so a repeated update asks for the same */
      uint32_t f = d->game.frame + (uint32_t)cfg->delay;
      d->in[2] = (uint8_t)((d->in[2] & 3) | (f == d->quit_at ? QUIT : 0) | (f == d->again_at ? AGAIN : 0));
    }
    for (i = 0; i < 2; i++)
      if (d->ports >> i & 1) {
        if (unclean && !d->me) d->in[3] = 0xEE;
        omc_add_input(d->s, i, d->in);
      }
  }
  run_events(d, now);
}

/* What a game does: the quit's frame and the ten after it decide, by the inputs both sides ran on. */
static void look_for_quit(side* d, const omc_event* e) {
  uint32_t f = e->frame - TOY_FIRST, q, k;
  int action, port, p;
  for (p = 0; p < 2; p++) d->buttons[p][f % 4096] = e->inputs[p * TOY_BYTES + 2];
  if (d->skip_at) {
    if (e->frame == d->skip_at) CHECK(!omc_skip(d->s, e->frame, OMC_SKIP_BACK));
    return;
  }
  if (f < 10) return;
  q = f - 10;
  port = d->buttons[0][q] & QUIT ? 0 : d->buttons[1][q] & QUIT ? 1 : -1;
  if (port < 0) return;
  for (k = 0; k < q; k++)
    if ((d->buttons[0][k] | d->buttons[1][k]) & QUIT) return;
  for (action = OMC_SKIP_BACK, k = q; k <= f; k++)
    if (d->buttons[port][k] & AGAIN) action = OMC_SKIP_RESTART;
  if (d->lie) action = OMC_SKIP_BACK + OMC_SKIP_RESTART - action;
  if (!omc_can_skip(d->s)) {
    CHECK(omc_skip(d->s, e->frame, (omc_skip_action)action) == 1);
    return;
  }
  CHECK(omc_skip(d->s, e->frame, (omc_skip_action)3) == 1);
  CHECK(omc_skip(d->s, e->frame + 1, (omc_skip_action)action) == 1); /* hasn't run */
  CHECK(!omc_skip(d->s, e->frame, (omc_skip_action)action));
  CHECK(omc_skip(d->s, e->frame, OMC_SKIP_BACK) == 1); /* said once, until a rollback takes it away */
  CHECK(omc_skip(d->s, e->frame, OMC_SKIP_RESTART) == 1);
  d->changed += d->last_action && d->last_action != action, d->last_action = action;
}

static void run_events(side* d, uint64_t now) {
  static omc_event copy[512];
  const omc_event* e;
  int n, i;
  uint64_t before = d->clock;
  uint64_t start = long_match ? omc_now_us() : 0;
  e = omc_update(d->s, now, &n);
  if (long_match) {
    uint64_t elapsed = omc_now_us() - start;
    update_us += elapsed;
    if (elapsed > max_update_us) max_update_us = elapsed;
    update_calls++;
  }
  CHECK(n <= 512);
  memcpy(copy, e, (size_t)n * sizeof *e);
  for (e = copy, i = 0; i < n; i++, e++) switch (e->type) {
      case OMC_CONNECTED: d->connected = 1; break;
      case OMC_REJECTED: d->rejected = 1, snprintf(d->why, sizeof d->why, "%s", e->text); break;
      case OMC_SETUP:
        memcpy(d->setup, e->data, e->len < 8 ? e->len : 8), d->ports = e->ports;
        if (d->me) break;
        d->setup[1] ^= 0x55; /* something only the loaded match can tell */
        d->setup[7] ^= (uint8_t)d->swap;
        CHECK(omc_ready(d->s, 0) && !omc_barrier(d->s, d->setup, 8));
        /* fall through */
      case OMC_BARRIER:
        if (d->me) memcpy(d->setup, e->data, e->len < 8 ? e->len : 8);
        if (d->me && d->hold) {
          d->held = 1;
          break;
        }
        toy_start(&d->game, d->setup);
        CHECK(!omc_ready(d->s, toy_l1(&d->game) + (cfg->cheat == 2 && d->me)));
        break;
      case OMC_START: d->playing = 1; break;
      case OMC_SAVE:
        CHECK(d->game.frame == e->frame);
        d->saved[e->frame % 64] = d->game;
        break;
      case OMC_LOAD:
        d->game = d->saved[e->frame % 64];
        CHECK(d->game.frame == e->frame);
        break;
      case OMC_ADVANCE:
        CHECK(d->game.frame == e->frame);
        if (timed) {
          uint32_t cost = timed == STEADY || e->frame < TOY_FIRST + 200 ? 5500 : 400;
          if (timed == SPIKE) cost = d->replays ? 400 : 100000;
          d->clock += e->rolling_back ? cost : 6000;
          d->replays += e->rolling_back;
        }
        if (cfg->spare) refresh(d, e->frame, now += 1500);
        toy_run(&d->game, e->inputs);
        if (cfg->cheat == 1 && d->me && e->frame == 300) d->game.hp[0]++;
        d->advanced++;
        d->unsafe |= e->inputs[3] == 0xEE || e->inputs[TOY_BYTES + 3] == 0xEE;
        if (cfg->new_delay && e->frame % 200 == 0)
          CHECK(!omc_set_delay(d->s, (uint8_t)(e->frame % 400 ? cfg->new_delay : cfg->delay)));
        if (e->frame % TOY_EVERY == 0) CHECK(!omc_add_hash(d->s, e->frame, toy_l1(&d->game)));
        if (skipping) look_for_quit(d, e);
        if (d->game.frame == d->game.end && !d->skip_at) {
          omc_result r = {0};
          r.final_frame = e->frame, r.final_l1 = toy_l1(&d->game), r.n_ports = 2;
          r.ports[1].port = 1, r.ports[1].damage_bits = (uint32_t)d->game.hp[1];
          CHECK(!omc_finish(d->s, &r));
        }
        if (timed) omc_frame_done(d->s, e->frame);
        break;
      case OMC_SELECT: {
        uint32_t v = e->len == 4 ? (uint32_t)e->data[0] << 24 | e->data[1] << 16 | e->data[2] << 8 | e->data[3] : 0;
        d->backwards += v <= d->picked, d->in_match += d->playing, d->picked = v, d->n_selects++;
        break;
      }
      case OMC_SLOW: d->load_notes += e->text && !strcmp(e->text, "load"); break;
      case OMC_RESULT: d->results++, d->playing = 0; break;
      case OMC_DESYNC: d->desyncs++, d->playing = 0; break;
      case OMC_SKIPPED:
        d->skipped = !strcmp(e->text, "back") ? OMC_SKIP_BACK : !strcmp(e->text, "restart") ? OMC_SKIP_RESTART : -1;
        d->skip_frame = e->frame, d->playing = 0;
        break;
      case OMC_LEFT: d->left++, d->playing = 0, snprintf(d->why, sizeof d->why, "%s", e->text); break;
      default: break;
    }
  if (pacing_mode) {
    omc_stats st = {sizeof st};
    int32_t step = d->adjustment = omc_take_pacing_us(d->s);
    CHECK(!omc_take_pacing_us(d->s));
    CHECK(!omc_get_stats(d->s, &st));
    if (st.pacing_flips_per_minute > d->peak_flips) d->peak_flips = st.pacing_flips_per_minute;
    if (st.frame > TOY_FIRST + 500 && d->playing) {
      float lead = st.frames_ahead < 0 ? -st.frames_ahead : st.frames_ahead;
      if (lead > d->peak_lead) d->peak_lead = lead;
      d->settled_samples++;
      d->settled_inside += lead < 0.65f;
    }
    if (now < spike_start) d->before_spike = d->corrections;
    /* No step from the start of the spike through the update that drops the extra delay. */
    if (budget && now >= spike_start && !d->fell_at) CHECK(!step);
    if (step) {
      int reverse = (int64_t)step * d->last_adjustment < 0;
      CHECK(step == 2000 || step == -2000);
      CHECK(n && copy[n - 1].type == OMC_ADVANCE && !copy[n - 1].rolling_back);
      CHECK(!st.wrong_frames && st.effective_delay == (uint32_t)cfg->delay);
      if (d->corrections >= 5) CHECK(now - d->steps[d->corrections % 5] >= 1000000);
      if (d->last_step) {
        CHECK(now - d->last_step >= (reverse ? 400000 : 200000));
        CHECK(st.frame - d->last_step_frame >= (reverse ? 20u : 10u));
      }
      d->steps[d->corrections++ % 5] = now;
      d->last_step = now, d->last_step_frame = st.frame, d->last_adjustment = step;
      d->flips += reverse, d->positive += step > 0, d->negative += step < 0;
    }
    CHECK(st.pacing_corrections == d->corrections && st.pacing_flips == d->flips);
    CHECK(st.pacing_held_us == 2000ull * d->positive);
  }
  if (timed) {
    omc_stats st = {sizeof st};
    omc_get_stats(d->s, &st);
    if (d->clock - before > d->peak_us) d->peak_us = (uint32_t)(d->clock - before);
    if (st.effective_delay > d->peak_delay) d->peak_delay = st.effective_delay;
    CHECK(st.effective_delay >= (uint32_t)cfg->delay);
    if (st.effective_delay > (uint32_t)cfg->delay && !d->raised_at)
      d->raised_at = st.frame, d->raised_us = now;
    if (st.effective_delay == (uint32_t)cfg->delay && d->raised_at && !d->fell_at)
      d->fell_at = st.frame, d->fell_us = now;
    if (st.resim_p95_us > d->expensive_p95) d->expensive_p95 = st.resim_p95_us;
    if (timed == SPIKE && d->raised_at && st.resim_p95_us <= 400 && !d->recovered_us)
      d->recovered_us = now;
    /* Include update boundaries and every SAVE/LOAD/ADVANCE, even on a wait. */
    d->trace = d->trace * 31 + n;
    for (i = 0; i < n; i++)
      d->trace = d->trace * 65537 + copy[i].type + 64 * copy[i].frame + copy[i].rolling_back;
  }
}

static void clean(uint8_t* in) {
  if (in[3] == 0xEE) in[3] = 0;
}

/* As toy_check, for a record that takes several packets: its first eight bytes are the toy's. */
static size_t record_len = 8;
static int long_check(const char* mode, const void* record, size_t len, const void* setup, size_t setup_len,
                      uint8_t ports) {
  return toy_check(mode, record, len == record_len ? 8 : len, setup, setup_len == record_len ? 8 : setup_len, ports);
}

static void setup_side(side* d, int me, const char* mode, int fp0) {
  static const char token[3000] = "tok";
  omc_config c = {sizeof c};
  uint8_t fp[32] = {0};
  memset(d, 0, sizeof *d);
  d->me = me, d->bot = 99u + (uint32_t)me;
  c.host = !me, c.secret = "0123456789", c.secret_len = 10, c.profile = TOY_PROFILE;
  c.build = me ? "guest" : "host", c.name = player, c.token = token, c.token_len = token_len;
  c.input_schema = schema_of[me], c.input_bytes = width_of[me];
  c.first_frame = TOY_FIRST, c.hash_every = TOY_EVERY;
  c.frame_us = 16683, c.delay = (uint8_t)cfg->delay, c.max_prediction = (uint8_t)cfg->window;
  c.meet_us = meet_us, c.send = fly, c.ctx = d, c.check = careless && !me ? NULL : long_check;
  c.clean = unclean && !me ? NULL : clean;
  c.engine_release = release_of[me];
  c.resim_budget_us = budget;
  if (pacing_mode > 0) c.pacing = 1;
  if (timed) c.frame_clock_us = frame_clock, c.frame_clock_ctx = d;
  c.equiv = equiv_of[me] ? equiv_of[me] : "";
  if (long_match) {
    omc_identity id;
    omc_key key;
    c.unix_time = 1700000000, c.engine_release = "f6";
    CHECK(!omc_identity_new(&id, NULL) && !omc_key_new(&key));
    CHECK(!omc_seat_sign(&id.seats[0], &key, TOY_PROFILE, id.session.id, 0, c.unix_time + 3600));
    id.n_seats = 1, c.me = &id;
    d->s = omc_session_new(&c);
    omc_evidence_configure(omc_session_evidence(d->s), "F6", NULL, NULL);
    omc_evidence_peer(omc_session_evidence(d->s), "direct", "192.0.2.1:1000");
  } else d->s = omc_session_new(&c);
  if (pacing_mode < 0) omc_set_pacing(d->s, 0);
  fp[0] = (uint8_t)fp0;
  CHECK(d->s && !omc_offer_mode(d->s, mode, fp));
}

/* Run the simulator's delayed/lost datagrams through real sockets at delivery.
 * Only the guest's outside port changes. Both sessions and their clocks stay live. */
static omc_udp *listener, *guest;
static char join_code[OMC_CODE];
static int changes;

static void rebind(void) {
  omc_udp* next = omc_udp_join(join_code); /* bind before closing: guaranteed different port */
  CHECK(next);
  omc_udp_free(guest);
  guest = next;
}

static void poll_pair(side* d) {
  omc_udp_poll_at(listener, d[0].s, t_now);
  omc_udp_poll_at(guest, d[1].s, t_now);
  if (d[1].playing && changes < 2 && d[1].game.frame >= TOY_FIRST + 50u + 80u * changes) {
    rebind();
    changes++;
  }
}

/* One step is a quarter of a frame; each side runs on its own clock. */
static void run(side* d, double seconds, int (*stop)(side*)) {
  static double due[2];
  uint64_t end = t_now + (uint64_t)(seconds * 1e6);
  due[0] = due[1] = (double)t_now;
  for (; t_now < end && !(stop && stop(d)); t_now += 1000) {
    int i;
    for (i = 0; i < n_air; i++)
      if (air[i].at <= t_now) {
        flying f = air[i];
        air[i--] = air[--n_air];
        if (listener) omc_udp_send(f.to ? listener : guest, f.b, f.len);
        else omc_receive(d[f.to].s, f.b, f.len, t_now);
      }
    if (listener) poll_pair(d);
    for (i = 0; i < 2; i++)
      if (t_now >= due[i]) {
        due[i] += 16683.0 * (i ? 1 + cfg->skew / 1e5 : 1);
        frame(&d[i], t_now);
        due[i] += d[i].adjustment;
      }
  }
}

static int both_connected(side* d) { return d[0].connected && d[1].connected; }
static int both_done(side* d) {
  return d[0].results + d[0].desyncs && d[1].results + d[1].desyncs;
}

static void match(const net* n) {
  static side d[2];
  uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 0, 0};
  int round;
  cfg = n, n_air = 0;
  setup[6] = (uint8_t)(n->frames >> 8), setup[7] = (uint8_t)n->frames;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 10, both_connected);
  CHECK(both_connected(d));
  for (round = 0; round < 2; round++) {
    omc_stats a = {sizeof a}, b = {sizeof b};
    omc_record *ra, *rb;
    omc_compare c;
    d[0].results = d[1].results = d[0].desyncs = d[1].desyncs = 0;
    changes = 0;
    setup[0]++;
    CHECK(!omc_setup(d[0].s, setup, 8, round ? 2 : 1, round ? 1 : 2));
    run(d, n->frames / 60.0 * 3 + 10, both_done);
    if (listener) CHECK(changes == 2 && !d[0].left && !d[1].left);
    omc_get_stats(d[0].s, &a), omc_get_stats(d[1].s, &b);
    { /* the raw round trips: some kept, oldest first, the median one of them */
      uint32_t i, lo = 0xffffffffu, hi = 0;
      CHECK(a.rtt_count >= 1 && a.rtt_count <= OMC_RTT_KEPT);
      for (i = 0; i < a.rtt_count; i++)
        lo = a.rtt_recent_us[i] < lo ? a.rtt_recent_us[i] : lo, hi = a.rtt_recent_us[i] > hi ? a.rtt_recent_us[i] : hi;
      CHECK(a.rtt_median_us >= lo && a.rtt_median_us <= hi);
    }
    if (n->cheat) {
      CHECK(d[0].desyncs == 1 && d[1].desyncs == 1 && !d[0].results && !d[1].results);
    } else {
      toy t;
      uint32_t f, first, count, k;
      CHECK(d[0].results == 1 && d[1].results == 1 && !d[0].desyncs && !d[1].desyncs);
      ra = omc_session_record(d[0].s), rb = omc_session_record(d[1].s);
      CHECK(!omc_record_compare(ra, rb, &c) && (int)c.compared_hashes >= n->frames / TOY_EVERY - 1);
      CHECK(a.checks_equal == c.compared_hashes && b.checks_equal == c.compared_hashes);
      CHECK(omc_didnt_start(d[0].s, "late") == -1); /* a real match: no didnt-start */
      /* The record alone replays the match. */
      toy_start(&t, d[0].setup);
      CHECK(!omc_record_inputs(ra, &first, &count, NULL, NULL, NULL) && first == TOY_FIRST);
      CHECK((int)count >= n->frames);
      for (f = TOY_FIRST, k = 0; f < t.end; f++) {
        uint32_t hf;
        uint64_t l1;
        toy_run(&t, omc_record_input(ra, f));
        if (!omc_record_hash_at(ra, k, &hf, &l1) && hf == f) {
          CHECK(l1 == toy_l1(&t));
          k++;
        }
      }
      CHECK(toy_l1(&t) == toy_l1(&d[0].game) && toy_l1(&t) == toy_l1(&d[1].game));
    }
    printf("%-14s rtt %3u ms  rollbacks %3u/%3u  longest %2u/%2u  waits %3u/%3u\n", n->name,
           a.rtt_us / 1000, a.rollbacks, b.rollbacks, a.longest_rollback, b.longest_rollback,
           a.waits, b.waits);
  }
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

static int select_pick(side* d, uint32_t v) {
  uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
  return omc_select(d->s, b, 4);
}

static int guest_saw_60(side* d) { return d[0].picked == 60; }
static int both_playing(side* d) { return d[0].playing && d[1].playing; }

/* SELECT over a network that loses, repeats and reorders: the newest pick arrives, nothing older after it. */
static void selects(void) {
  static const net n = {"select", 30000, 80000, 300, 300, 0, 0, 8, 0, 300};
  static side d[2];
  uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 1, 44};
  uint32_t v;
  int i, ev;
  cfg = &n, n_air = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  CHECK(!select_pick(&d[1], 1)); /* before HELLO is answered: kept, sent once choosing */
  run(d, 10, both_connected);
  CHECK(both_connected(d));
  for (v = 2; v <= 60; v++) {
    CHECK(!select_pick(&d[1], v) && !select_pick(&d[1], v)); /* the same again is nothing new */
    run(d, 0.03, NULL);
  }
  run(d, 3, guest_saw_60);
  CHECK(d[0].picked == 60 && !d[0].backwards && d[0].n_selects <= 60 && d[0].n_selects > 5);
  CHECK(!d[1].n_selects); /* the host chose nothing */

  /* A flood the other side doesn't read for a while leaves one event: the newest. */
  for (v = 100; v < 200; v++) {
    CHECK(!select_pick(&d[1], v));
    t_now += 51000, omc_update(d[1].s, t_now, &ev);
  }
  for (i = 0; i < n_air; i++)
    if (air[i].to == 0) omc_receive(d[0].s, air[i].b, air[i].len, t_now);
  n_air = 0, ev = d[0].n_selects;
  run_events(&d[0], t_now);
  CHECK(d[0].n_selects == ev + 1 && !d[0].backwards);

  /* A match: picks are made; nothing is sent or shown until it ends. */
  CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
  run(d, 5, both_playing); /* over a lossy network the start can take longer than half a second */
  CHECK(select_pick(&d[1], 500) && select_pick(&d[0], 500));
  run(d, 20, both_done);
  CHECK(d[0].results == 1 && d[1].results == 1 && !d[0].in_match && !d[1].in_match);
  /* Back to choosing: SELECT works again, numbers go on. */
  CHECK(!select_pick(&d[1], 600));
  run(d, 3, NULL);
  CHECK(d[0].picked == 600 && !d[0].backwards);
  printf("select         %u of 160 picks shown, newest last\n", d[0].n_selects);
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

/* A hostile other side: it has the key, and sends nonsense. Anything may happen except a crash. */
static int any_left(side* d) { return d[0].left || d[1].left; }

/* Choosing has no time limit while the link lives; 7 s of nothing from them ends it (SELECT.md). */
static void choosing(void) {
  static const net n = {"choosing", 20000, 5000, 10, 0, 0, 0, 8, 0, 300};
  static side d[2];
  uint64_t quiet_from;
  cfg = &n, n_air = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 10, both_connected);
  CHECK(both_connected(d));
  run(d, 300, any_left); /* five minutes on the character screen, nobody picks */
  CHECK(!any_left(d));
  quiet_from = t_now; /* their last packet may have landed up to a frame or so before this */
  while (!d[0].left && t_now - quiet_from < 70000000u) t_now += 16683, n_air = 0, run_events(&d[0], t_now);
  CHECK(d[0].left && t_now - quiet_from >= 6800000u && t_now - quiet_from <= 7200000u);
  printf("choosing       300 s with no picks: still on; silent %.1f s: left\n", (t_now - quiet_from) / 1e6);
}

/* Both picks are in (PROPOSAL) and the host never sets up: 180 s from the last pick, then both sides
 * leave with "lobby" instead of sitting connected. A new pick (SELECT) starts the wait again. */
static int both_left(side* d) { return d[0].left && d[1].left; }
static void stuck_lobby(void) {
  static const net n = {"stuck lobby", 20000, 5000, 10, 0, 0, 0, 8, 0, 300};
  static side d[2];
  const uint8_t picks[4] = {0, 0, 0, 1}, pick[4] = {0, 0, 0, 2};
  uint64_t from;
  cfg = &n, n_air = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 10, both_connected);
  CHECK(both_connected(d));
  CHECK(!omc_propose(d[0].s, picks, sizeof picks));
  CHECK(!omc_propose(d[1].s, picks, sizeof picks));
  run(d, 100, any_left);
  CHECK(!any_left(d));
  CHECK(!omc_select(d[1].s, pick, sizeof pick)); /* still choosing something: the wait starts again */
  from = t_now;
  run(d, 170, any_left);
  CHECK(!any_left(d));
  run(d, 20, both_left);
  CHECK(both_left(d) && !strcmp(d[0].why, "lobby") && !strcmp(d[1].why, "lobby"));
  CHECK(t_now - from >= 179000000u && t_now - from <= 182000000u);
  printf("stuck lobby    PROPOSAL, no SETUP: \"%s\" / \"%s\" %.1f s after the last pick\n", d[0].why, d[1].why,
         (t_now - from) / 1e6);
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

/* The first lock starts a deadline, on either seat, even on a busy select screen. */
static void pick_wait(int first, uint32_t limit) { /* seconds; 0: as the library has it */
  static const net n = {"one pick", 20000, 5000, 0, 0, 0, 0, 8, 0, 600};
  static side d[2];
  const uint8_t picks[4] = {0, 0, 0, 1}, hover[4] = {0, 0, 0, 2};
  uint64_t from;
  cfg = &n, n_air = 0, pick_leaves = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  CHECK(!omc_offer_shared_picks(d[first].s)); /* other HELLO is legacy: no field 11 */
  run(d, 10, both_connected);
  CHECK(both_connected(d) && !omc_shared_picks(d[0].s) && !omc_shared_picks(d[1].s));
  CHECK(omc_offer_shared_picks(d[!first].s));
  from = t_now;
  CHECK(!omc_propose(d[first].s, picks, sizeof picks));
  if (limit) { /* also once the first pick is in, on either side */
    omc_session_second_pick(d[0].s, limit * 1000000u), omc_session_second_pick(d[1].s, limit * 1000000u);
  } else limit = 60;
  run(d, limit - 10, any_left);
  if (!first) { /* a failed SETUP must not erase the first player's pick deadline */
    const uint8_t setup[8] = {9, 2, 3, 4, 0, 0, 1, 44};
    omc_defer_host_setup(d[0].s);
    omc_session_fail_sends(d[0].s, 3, 1);
    CHECK(omc_setup(d[0].s, setup, sizeof setup, 1, 2) == 1);
    CHECK(!omc_session_fail_sends(d[0].s, 0, 0));
  }
  CHECK(!omc_select(d[!first].s, hover, sizeof hover));
  run(d, 9, any_left);
  CHECK(!any_left(d));
  run(d, 2, both_left);
  CHECK(both_left(d) && pick_leaves && !strcmp(d[first].why, "pick-timeout") &&
        !strcmp(d[!first].why, "picks") && !d[0].results && !d[1].results);
  CHECK(!strcmp(omc_left_text(d[first].why), "The other player didn't pick in time"));
  CHECK(!strcmp(omc_session_evidence(d[first].s)->reason, "pick-timeout"));
  CHECK(!strcmp(omc_session_evidence(d[!first].s)->reason, "picks"));
  CHECK(t_now - from >= limit * 1000000u - 100000u && t_now - from <= limit * 1000000u + 100000u);
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

/* The guest still chooses after the host's SETUP (Orca sets up from early picks). The host is at the start at
 * once, so it waits 90 s for the guest to commit (SELECT.md, "The start wait"); then a load that never ends
 * stops at 120 s from the commit with "load", never as a lost link. A guest that never commits: no contest at
 * 90 s, "start" on the host and "picks" on the guest, nothing scored. */
static int any_result(side* d) { return d[0].results || d[1].results; }
static void wait_in_lobby(void) {
  static const net n = {"deferred setup", 20000, 5000, 10, 0, 0, 0, 8, 0, 300};
  static side d[2];
  uint8_t setup[8] = {9, 2, 3, 4, 0, 0, 1, 44};
  enum { LEGACY, ACCEPT, SILENT, LATE };
  int guest_mode;
  for (guest_mode = LEGACY; guest_mode <= LATE; ++guest_mode) {
    cfg = &n, n_air = 0;
    setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
    run(d, 10, both_connected);
    omc_defer_host_setup(d[0].s);
    d[1].hold = guest_mode == SILENT || guest_mode == LATE;
    /* Two seconds elapse before SETUP can be queued. Neither six nor ninety
     * seconds may start over on the second failure or the successful retry. */
    omc_session_fail_sends(d[0].s, 3, 2);
    CHECK(omc_setup(d[0].s, setup, sizeof setup, 1, 2) == 1);
    run(d, 1, any_left);
    CHECK(omc_setup(d[0].s, setup, sizeof setup, 1, 2) == 1);
    run(d, 1, any_left);
    CHECK(!d[0].ports && !d[1].ports && !omc_session_fail_sends(d[0].s, 0, 0));
    CHECK(!omc_setup(d[0].s, setup, sizeof setup, 1, 2));
    run(d, 2, any_left);
    CHECK(!any_left(d) && !d[0].ports && d[1].ports == 2 && !d[0].playing);
    if (guest_mode == ACCEPT) {
      CHECK(!omc_accept(d[1].s));
      run(d, 1, any_left);
      CHECK(d[0].ports == 1); /* no fallback delay */
    } else {
      run(d, 3, any_left);
      CHECK(d[0].ports == 1); /* BARRIER without ACCEPT */
    }
    if (guest_mode == LATE) {
      CHECK(d[1].held && !omc_accept(d[1].s));
      toy_start(&d[1].game, d[1].setup);
      CHECK(!omc_ready(d[1].s, toy_l1(&d[1].game)));
    }
    if (guest_mode == SILENT) {
      run(d, 82, any_left);
      CHECK(d[1].held && !any_left(d));
      run(d, 1.5, both_left);
      CHECK(both_left(d) && !strcmp(d[0].why, "pick-timeout") && !strcmp(d[1].why, "picks"));
      CHECK(!any_result(d));
    } else {
      run(d, 30, both_done);
      CHECK(!any_left(d) && d[0].results == 1 && d[1].results == 1);
    }
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
}

static void late_pick(void) {
  static const net n = {"late pick", 20000, 5000, 10, 0, 0, 0, 8, 0, 300};
  static side d[2];
  uint8_t setup[8] = {9, 2, 3, 4, 0, 0, 1, 44};
  uint64_t from;
  int round;
  for (round = 0; round < 3; round++) {
    cfg = &n, n_air = 0;
    setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
    d[1].hold = 1;
    run(d, 10, both_connected);
    CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
    from = t_now;
    if (round == 2) { /* never commits */
      run(d, 120, any_left);
      run(d, 2, NULL);
      CHECK(d[0].left && !strcmp(d[0].why, "start") && d[1].left && !strcmp(d[1].why, "picks"));
      CHECK(t_now - from >= 89000000u && t_now - from <= 93000000u && !any_result(d));
      CHECK(!strcmp(omc_left_text(d[1].why), "The other player stopped waiting for your pick"));
      printf("late pick      guest never commits: \"%s\" / \"%s\" after %.1f s\n", d[0].why, d[1].why,
             (t_now - from) / 1e6);
      omc_session_free(d[0].s), omc_session_free(d[1].s);
      continue;
    }
    run(d, 50, any_left); /* 50 s on the guest's stage screen after the SETUP */
    CHECK(!any_left(d) && d[1].held);
    from = t_now;
    CHECK(!omc_accept(d[1].s) && omc_accept(d[0].s));
    if (!round) { /* it loads: the match plays */
      toy_start(&d[1].game, d[1].setup);
      CHECK(!omc_ready(d[1].s, toy_l1(&d[1].game)));
      run(d, 30, both_done);
      CHECK(!any_left(d) && d[0].results && d[1].results);
      printf("late pick      guest committed 50 s after SETUP: match played\n");
    } else { /* its load never ends */
      run(d, 200, any_left);
      run(d, 2, NULL);
      CHECK(d[0].left && !strcmp(d[0].why, "load") && d[1].left && !strcmp(d[1].why, "load-here"));
      CHECK(t_now - from >= 119000000u && t_now - from <= 124000000u && !any_result(d));
      printf("late pick      then a load that never ends: \"%s\" / \"%s\" after %.1f s\n", d[0].why, d[1].why,
             (t_now - from) / 1e6);
    }
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
}

static void hostile(void) {
  static const net calm = {"calm", 20000, 5000, 10, 0, 0, 1, 8, 0, 0};
  static side d[2];
  uint8_t key[32], mac[32], setup[8] = {9, 9, 9, 9, 0, 0, 2, 0};
  int i, k, round;
  omc_hmac_sha256("0123456789", 10, "omc key", 7, key);
  cfg = &calm;
  for (round = 0; round < 300; round++) {
    n_air = 0;
    setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
    for (i = 0; i < 400; i++) {
      t_now += 16683;
      quiet = 1, frame(&d[0], t_now), frame(&d[1], t_now), quiet = 0;
      if (i == 20) omc_setup(d[0].s, setup, 8, 1, 2);
      for (k = 0; k < n_air; k++)
        if (air[k].at <= t_now) {
          flying f = air[k];
          air[k--] = air[--n_air];
          if (f.len > 40 && !roll(i < 20 ? 200 : 20)) {
            f.b[roll(2) ? 24 + roll((uint32_t)f.len - 32) : 4 + roll(4)] = (uint8_t)roll(256);
            if (!roll(3)) f.len = 32 + roll(roll(2) ? (uint32_t)f.len - 32 : sizeof f.b - 32);
            omc_hmac_sha256(key, 32, f.b, f.len - 8, mac);
            memcpy(f.b + f.len - 8, mac, 8);
          }
          omc_receive(d[f.to].s, f.b, f.len, t_now);
        }
    }
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
}

static int playing(side* d) { return d[0].advanced > 60 && d[1].advanced > 60; }

/* A host that has the key and breaks the contract. The guest must leave, and say so. */
static void rogue(void) {
  static const net calm = {"calm", 20000, 5000, 10, 0, 0, 0, 8, 0, 0};
  static const struct {
    uint8_t setup[8], host, guest, swap, again, mute;
    const char* why;
  } t[] = {{{1, 2, 3, 4, 255, 255, 255, 255}, 1, 2, 0, 0, 0, "error"},
           {{1, 2, 3, 4, 0, 0, 2, 0}, 1, 4, 0, 0, 0, "error"},
           {{1, 2, 3, 4, 0, 0, 2, 0}, 1, 2, 1, 0, 0, "error"},
           {{1, 2, 3, 4, 0, 0, 2, 0}, 1, 2, 0, 1, 0, "error"},
           {{1, 2, 3, 4, 0, 0, 2, 0}, 1, 2, 0, 0, 1, "timeout"},
           {{1, 2, 3, 4, 0, 0, 2, 0}, 1, 2, 0, 0, 2, "timeout"}};
  static side d[2];
  size_t i;
  cfg = &calm, careless = 1;
  for (i = 0; i < sizeof t / sizeof *t; i++) {
    uint64_t began;
    n_air = 0;
    setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
    run(d, 5, both_connected);
    d[0].swap = t[i].swap, d[0].mute = t[i].mute == 2; /* 2: never plays a frame at all */
    CHECK(!omc_setup(d[0].s, t[i].setup, 8, t[i].host, t[i].guest));
    if (t[i].again || t[i].mute == 1) {
      run(d, 10, playing);
      CHECK(playing(d));
      d[0].mute = t[i].mute;
      if (t[i].again) omc_session_rogue_setup(d[0].s);
    }
    began = t_now;
    run(d, t[i].mute == 2 ? 140 : 40, any_left);
    run(d, 1, NULL);
    CHECK(d[0].left == 1 && !strcmp(d[0].why, t[i].why) && d[1].left == 1 && !strcmp(d[1].why, t[i].why));
    /* 2: a game that never plays its first frame looks like one still loading while its packets come: 120 s */
    CHECK(t_now - began < (t[i].mute == 2 ? 126000000u : 10000000u));
    if (t[i].mute == 2) CHECK(t_now - began > 115000000u);
    CHECK(!d[0].results && !d[1].results && !d[1].desyncs);
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
  careless = 0;
  n_air = 0; /* and a host's own mistake is refused before it is sent */
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 5, both_connected);
  CHECK(omc_setup(d[0].s, t[0].setup, 8, 1, 2) && !omc_setup(d[0].s, t[1].setup, 8, 1, 2));
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

/* A slow machine that takes 41 s to play its first frame, while its packets keep coming, still plays (S32). */
static void slow_start(void) {
  static const net calm = {"calm", 20000, 5000, 10, 0, 0, 0, 8, 0, 0};
  static side d[2];
  uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 2, 0};
  cfg = &calm, n_air = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 5, both_connected);
  d[0].mute = 1;
  CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
  run(d, 41, any_left);
  CHECK(!d[0].left && !d[1].left);
  CHECK(d[1].load_notes == 1 && d[0].load_notes == 0); /* the waiting side is told once why nothing moves */
  d[0].mute = 0;
  run(d, 10, playing);
  if (!playing(d)) printf("slow_start: adv %d/%d left %d/%d why %s/%s\n", d[0].advanced, d[1].advanced, d[0].left, d[1].left, d[0].why, d[1].why);
  CHECK(playing(d) && !d[0].left && !d[1].left);
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

/* An input no controller gives must not reach the other game, and the match is void. */
static void cleaned(void) {
  static const net calm = {"calm", 20000, 5000, 10, 0, 0, 1, 8, 0, 0};
  static side d[2];
  uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 2, 0};
  cfg = &calm, n_air = 0, unclean = 1;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 5, both_connected);
  CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
  run(d, 30, both_done);
  CHECK(d[0].desyncs == 1 && d[1].desyncs == 1 && d[0].unsafe && !d[1].unsafe);
  omc_session_free(d[0].s), omc_session_free(d[1].s);
  unclean = 0;
}

static void names(void) {
  static const net calm = {"calm", 1000, 0, 0, 0, 0, 0, 8, 0, 0};
  static const char* const t[][2] = {
      {"Zo\xC3\xAB \xF0\x9F\xA6\x8A", "Zo\xC3\xAB \xF0\x9F\xA6\x8A"},
      {"a\xE2\x80\xAE" "b\xC2\x85" "c\x7F", "a b c "},       /* turns the text around; controls */
      {"a\xC0\xAF" "b\xED\xA0\x80" "c\xFF" "d\xE2\x82", "abcd"}, /* not UTF-8 */
      {"0123456789012345678901234567890\xC3\xAB", "0123456789012345678901234567890"},
      {"", "Player"}, /* never empty: no name (and no OMC_PLAYER_NAME) sends "Player" */
      {"\xFF", "Player"}, {"  \n", "Player"}};
  static side d[2];
  omc_peer_info p;
  size_t i;
  cfg = &calm;
  for (i = 0; i < sizeof t / sizeof *t; i++) {
    n_air = 0, player = t[i][0];
    setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
    run(d, 5, both_connected);
    CHECK(!omc_peer(d[0].s, &p) && !strcmp(p.name, t[i][1]));
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
  putenv((char*)"OMC_PLAYER_NAME=Ann"), n_air = 0, player = NULL; /* the launcher's name, when the game has none */
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 5, both_connected);
  CHECK(!omc_peer(d[0].s, &p) && !strcmp(p.name, "Ann"));
  omc_session_free(d[0].s), omc_session_free(d[1].s), putenv((char*)"OMC_PLAYER_NAME=");
  player = "A\nB";
}

static int rejected(side* d) { return d[0].rejected && d[1].rejected; }

static void schema_case(const char* host, const char* guest, uint16_t width, int mismatch) {
  static const net calm = {"schema", 20000, 0, 0, 0, 0, 0, 8};
  static side d[2];
  int i;
  cfg = &calm, n_air = 0;
  schema_of[0] = host, schema_of[1] = guest;
  width_of[0] = 64, width_of[1] = width;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 5, mismatch ? rejected : both_connected);
  for (i = 0; i < 2; i++) {
    CHECK(!d[i].advanced && !d[i].left);
    CHECK(mismatch ? d[i].rejected && !d[i].connected && !strcmp(d[i].why, OMC_INPUT_MISMATCH)
                   : d[i].connected && !d[i].rejected);
    if (mismatch) {
      const char* reason = omc_session_evidence(d[i].s)->reason;
      CHECK(reason && !strcmp(reason, "input-schema"));
    }
    omc_session_free(d[i].s);
    schema_of[i] = NULL, width_of[i] = TOY_BYTES;
  }
}

static void refusals(void) {
  static const net calm = {"calm", 20000, 0, 0, 0, 0, 0, 8, 0, 0};
  static side d[2];
  omc_peer_info p;
  int k;
  cfg = &calm, n_air = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 1);
  run(d, 5, rejected);
  CHECK(rejected(d) && !strcmp(d[0].why, "fingerprint") && !strcmp(d[1].why, "fingerprint"));
  omc_session_free(d[0].s), omc_session_free(d[1].s);

  n_air = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "doubles", 0);
  run(d, 5, rejected);
  CHECK(rejected(d) && !strcmp(d[0].why, "mode") && !strcmp(d[1].why, "mode"));
  omc_session_free(d[0].s), omc_session_free(d[1].s);

  n_air = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 5, both_connected);
  CHECK(!omc_peer(d[0].s, &p) && !strcmp(p.build, "guest") && !strcmp(p.name, "A B"));
  CHECK(p.token_len == 3 && !memcmp(p.token, "tok", 3) && p.max_prediction == 8);
  omc_leave(d[1].s, "quit");
  run(d, 1, NULL);
  CHECK(d[0].left == 1 && !strcmp(d[0].why, "quit"));
  omc_session_free(d[0].s), omc_session_free(d[1].s);

  n_air = 0; /* a side that vanishes */
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  run(d, 5, both_connected);
  for (; !d[0].left && t_now < 1000000000; t_now += 16683) frame(&d[0], t_now);
  CHECK(!strcmp(d[0].why, "timeout"));
  omc_session_free(d[0].s), omc_session_free(d[1].s);

  const uint32_t waits[] = {0, 1, 12000000, 30000000, OMC_MEET_US, 65000000};
  for (size_t i = 0; i < sizeof waits / sizeof *waits; i++) { /* a side that is never there */
    uint64_t began = t_now;
    meet_us = waits[i];
    const uint32_t limit = meet_us < OMC_MEET_US ? OMC_MEET_US : meet_us;
    setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
    for (; !d[0].left && t_now < began + 70000000; t_now += 16683) frame(&d[0], t_now), n_air = 0;
    if (meet_us) CHECK(!strcmp(d[0].why, "unreachable") && t_now - began >= limit && t_now - began < limit + 50000);
    else CHECK(!d[0].left && (run(d, 5, both_connected), both_connected(d)));
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
  meet_us = OMC_MEET_US, n_air = 0; /* a cold boot 59 s late: still in time */
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  for (k = 0; k < 3540; k++, t_now += 16683) frame(&d[0], t_now), n_air = 0;
  run(d, 5, both_connected);
  CHECK(both_connected(d) && !d[0].left);
  omc_session_free(d[0].s), omc_session_free(d[1].s);
  meet_us = 0;
}

/* Equivalence groups (WIRE.md HELLO field 9): builds the matchmaker proved equal meet with different fingerprints. */
#define FP0 "0000000000000000000000000000000000000000000000000000000000000000"
#define FP1 "0100000000000000000000000000000000000000000000000000000000000000"
#define FP2 "0200000000000000000000000000000000000000000000000000000000000000"
static int equiv_case(const char* a, const char* b, int fp_a, int fp_b, const char* why) {
  static const net calm = {"calm", 20000, 0, 0, 0, 0, 0, 8, 0, 0};
  static side d[2];
  int ok;
  cfg = &calm, n_air = 0, equiv_of[0] = a, equiv_of[1] = b;
  setup_side(&d[0], 0, "1v1", fp_a), setup_side(&d[1], 1, "1v1", fp_b);
  run(d, 5, why ? rejected : both_connected);
  ok = why ? rejected(d) && !strcmp(d[0].why, why) && !strcmp(d[1].why, why) : both_connected(d);
  if (ok && !why && fp_a != fp_b) { /* a match: each record keeps both real fingerprints and the group */
    uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 0, 60};
    omc_record* r[2];
    int i;
    CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
    run(d, 10, both_done);
    CHECK(d[0].results == 1 && d[1].results == 1);
    for (i = 0; i < 2; i++) {
      const char* g;
      r[i] = omc_session_record(d[i].s);
      g = omc_record_get(r[i], "equiv_group");
      CHECK(g && strlen(g) == 64);
      CHECK(!strcmp(omc_record_get(r[i], "fingerprint"), i ? FP1 : FP0));
      CHECK(!strcmp(omc_record_get(r[i], "other-fingerprint"), i ? FP0 : FP1));
    }
    CHECK(!strcmp(omc_record_get(r[0], "equiv_group"), omc_record_get(r[1], "equiv_group")));
  } else if (ok && !why) { /* equal fingerprints: no group in the record */
    uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 0, 60};
    CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
    run(d, 10, both_done);
    CHECK(!omc_record_get(omc_session_record(d[0].s), "equiv_group"));
  }
  omc_session_free(d[0].s), omc_session_free(d[1].s);
  equiv_of[0] = equiv_of[1] = NULL;
  return ok;
}

static void stale_handoff(void) {
  static const net calm = {"calm", 1000, 0, 0, 0, 0, 0, 8, 0, 0};
  static side d;
  const omc_event* e;
  uint8_t fp[32] = {1};
  int n;
  cfg = &calm, n_air = 0;
  setup_side(&d, 0, "other", 0);
  putenv((char*)"OMC_SESSION=test"), putenv((char*)"OMC_MODE=1v1");
  putenv((char*)"OMC_FINGERPRINT=" FP0);
  CHECK(omc_offer_mode(d.s, "1v1", fp) != 0);
  putenv((char*)"OMC_SESSION="), putenv((char*)"OMC_MODE="), putenv((char*)"OMC_FINGERPRINT=");
  e = omc_update(d.s, 0, &n);
  CHECK(n == 1 && e->type == OMC_REJECTED && strstr(e->text, "fingerprint") && !n_air);
  omc_session_free(d.s);

  /* Release is session-wide, even when the launcher did not supply a mode or fingerprint. */
  release_of[0] = "net-1";
  putenv((char*)"OMC_SESSION=test"), putenv((char*)"OMC_ENGINE_RELEASE=net-1");
  setup_side(&d, 0, "other", 0);
  putenv((char*)"OMC_ENGINE_RELEASE=net-2");
  CHECK(omc_offer_mode(d.s, "1v1", fp) != 0);
  putenv((char*)"OMC_SESSION="), putenv((char*)"OMC_ENGINE_RELEASE=");
  e = omc_update(d.s, 0, &n);
  CHECK(n == 1 && e->type == OMC_REJECTED && strstr(e->text, "engine release") && !n_air);
  omc_session_free(d.s);
  release_of[0] = "";
}

static void engine_release(void) {
  release_of[0] = release_of[1] = "net-1";
  CHECK(equiv_case(NULL, NULL, 0, 0, NULL)); /* different build labels */
  CHECK(equiv_case(NULL, NULL, 0, 1, "fingerprint"));
  CHECK(equiv_case(FP0 "," FP1, FP0 "," FP1, 0, 1, NULL));
  release_of[1] = "net-2";
  CHECK(equiv_case(NULL, NULL, 0, 0, OMC_ENGINE_MISMATCH));
  CHECK(equiv_case(FP0 "," FP1, FP0 "," FP1, 0, 1, OMC_ENGINE_MISMATCH));
  release_of[0] = "";
  CHECK(equiv_case(NULL, NULL, 0, 0, OMC_ENGINE_MISMATCH));
  release_of[0] = "net-1", release_of[1] = "";
  CHECK(equiv_case(NULL, NULL, 0, 0, OMC_ENGINE_MISMATCH));
  release_of[0] = "";
  CHECK(equiv_case(NULL, NULL, 0, 0, NULL));
}

static void equiv(void) {
  CHECK(equiv_case(FP0 "," FP1, FP0 "," FP1, 0, 1, NULL));                 /* (a) the same group */
  CHECK(equiv_case(FP0 "," FP1, NULL, 0, 1, "fingerprint"));               /* (b) one side has none */
  CHECK(equiv_case(NULL, FP0 "," FP1, 0, 1, "fingerprint"));
  CHECK(equiv_case(FP0 "," FP1, FP0 "," FP1 "," FP2, 0, 1, "fingerprint")); /* (c) different groups */
  CHECK(equiv_case(FP1 "," FP2, FP1 "," FP2, 0, 1, "fingerprint"));        /* (d) the host isn't in it */
  CHECK(equiv_case(FP0 "," FP2, FP0 "," FP2, 0, 1, "fingerprint"));        /*     the guest isn't */
  CHECK(equiv_case(FP0 "," FP1, FP0 "," FP1, 0, 0, NULL));                 /* (e) equal: with a group */
  CHECK(equiv_case(NULL, NULL, 0, 0, NULL));                               /*     and without */
  CHECK(equiv_case(FP0 "," FP1, NULL, 1, 1, NULL));
  /* lists that don't parse are no group */
  CHECK(equiv_case(FP1 "," FP0, FP1 "," FP0, 0, 1, "fingerprint"));        /* not sorted */
  CHECK(equiv_case(FP0 "," FP0 "," FP1, FP0 "," FP0 "," FP1, 0, 1, "fingerprint")); /* twice */
  CHECK(equiv_case(FP0 ";" FP1, FP0 ";" FP1, 0, 1, "fingerprint"));
  CHECK(equiv_case(FP0 "," FP1 ",", FP0 "," FP1 ",", 0, 1, "fingerprint"));
  CHECK(equiv_case("0" FP0, "0" FP0, 0, 1, "fingerprint"));
}

/* Every packet of a match, damaged: nothing may crash, and nothing may get through. */
static void damage(void) {
  static const net calm = {"calm", 1000, 0, 0, 0, 0, 0, 8, 0, 0};
  static side d[2];
  int i, k;
  cfg = &calm, n_air = 0;
  setup_side(&d[0], 0, "1v1", 0), setup_side(&d[1], 1, "1v1", 0);
  for (i = 0; i < 2000; i++) {
    uint8_t b[1300];
    t_now += 16683;
    frame(&d[0], t_now);
    for (k = 0; k < n_air; k++) {
      size_t len = air[k].len;
      memcpy(b, air[k].b, len);
      if (roll(3)) b[roll((uint32_t)len)] ^= (uint8_t)(1 + roll(255));
      else len = roll((uint32_t)len);
      omc_receive(d[1].s, b, len, t_now);
      omc_receive(d[0].s, air[k].b, air[k].len, t_now); /* sent back at the sender */
    }
    n_air = 0;
    frame(&d[1], t_now);
    n_air = 0;
  }
  CHECK(!d[0].connected && !d[1].connected && !d[1].rejected);
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

static void left_text(void) {
  CHECK(!strcmp(omc_left_text("picks"), "The other player stopped waiting for your pick"));
  CHECK(!strcmp(omc_left_text("timeout"), "The connection to the other player was lost"));
  CHECK(!strcmp(omc_left_text("quit"), "The other player left"));
  CHECK(!strcmp(omc_left_text("something new"), "The other player left"));
  CHECK(!strcmp(omc_left_text(""), "The other player left"));
  CHECK(!strcmp(omc_left_text(NULL), "The other player left"));
}

/* omc_didnt_start: the launcher's file, or -2 with nobody listening. */
static void didnt_start(void) {
  static const char* path = "didnt-start.test";
  char line[64] = {0};
  FILE* f;
  static const net calm = {"calm", 20000, 5000, 10, 0, 0, 1, 8, 0, 0};
  static side d[1];
  cfg = &calm;
  setup_side(&d[0], 0, "1v1", 0);
#ifdef _WIN32
  _putenv_s("OMC_DIDNT_START", "");
#else
  unsetenv("OMC_DIDNT_START");
#endif
  CHECK(omc_didnt_start(d[0].s, "backed out") == -2);
#ifdef _WIN32
  _putenv_s("OMC_DIDNT_START", path);
#else
  setenv("OMC_DIDNT_START", path, 1);
#endif
  remove(path);
  CHECK(omc_didnt_start(d[0].s, "backed out") == 0);
  CHECK(omc_didnt_start(NULL, NULL) == 0); /* again, no session: replaces the file */
  f = fopen(path, "rb");
  CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, "didnt-start\n"));
  if (f) fclose(f);
  remove(path);
  omc_session_free(d[0].s);
}

/* At 120 ms RTT, a normal frame plus two expensive replays misses the deadline.
 * At 60 ms, one extra frame of delay stops replays, so a spike must age out by time. */
static uint64_t budget_match(uint32_t us, enum workload load) {
  net link = {"120 ms", 60000, 0, 0, 0, 0, 1, 8, 0, 1200};
  static side d[2];
  uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 4, 176};
  omc_compare cmp;
  uint64_t trace = 0;
  int i;
  if (load == STEADY) link.one_way_us = 40000;
  if (load == SPIKE) link.one_way_us = 30000;
  cfg = &link, n_air = 0, rnd = 7, t_now = 1000000, budget = us, timed = load;
  for (i = 0; i < 2; i++) setup_side(&d[i], i, "1v1", 0);
  run(d, 10, both_connected);
  CHECK(both_connected(d) && !omc_setup(d[0].s, setup, 8, 1, 2));
  run(d, 60, both_done);
  CHECK(!omc_record_compare(omc_session_record(d[0].s), omc_session_record(d[1].s), &cmp));
  CHECK(cmp.compared_hashes == 40 && toy_l1(&d[0].game) == toy_l1(&d[1].game));
  for (i = 0; i < 2; i++) {
    omc_stats st = {sizeof st};
    omc_get_stats(d[i].s, &st);
    CHECK(d[i].results == 1 && !d[i].desyncs && st.checks_equal == 40);
    CHECK(st.resim_frames == d[i].replays && st.resim_frames > 32);
    CHECK(us ? d[i].clock_calls > 0 : d[i].clock_calls == 0);
    if (load == STEADY) {
      CHECK(st.resim_p95_us == 5500 && st.delay_raises >= 1 && st.delay_raises <= 2);
      CHECK(d[i].peak_delay == 2 && st.effective_delay == 2);
    } else if (load == SPIKE) {
      CHECK(d[i].expensive_p95 == 100000 && st.budget_overruns == 1);
      CHECK(d[i].recovered_us >= d[i].raised_us + 2000000 && d[i].recovered_us < d[i].raised_us + 2100000);
      CHECK(d[i].fell_us >= d[i].recovered_us + 3000000);
      CHECK(st.delay_raises == 1 && st.effective_delay == 1 && st.resim_p95_us == 400);
    } else if (us) {
      CHECK(d[i].expensive_p95 == 5500 && st.resim_p95_us == 400);
      CHECK(st.resim_ewma_us >= 400 && st.resim_ewma_us < 410);
      CHECK(d[i].peak_us <= 16683 && d[i].peak_delay == 2);
      CHECK(st.delay_raises == 1 && st.effective_delay == 1);
      CHECK(d[i].raised_at && d[i].fell_us >= d[i].raised_us + 3000000);
      CHECK(us == OMC_RESIM_AUTO ? !st.budget_overruns : st.budget_overruns > 0);
    } else {
      CHECK(!st.resim_p95_us && !st.resim_ewma_us);
      CHECK(d[i].peak_us > 16683 && !st.delay_raises && !st.budget_overruns);
      CHECK(d[i].peak_delay == 1 && st.longest_rollback > 1);
    }
    printf("budget %u RTT %u ms side %d peak %u us, %u replays, %u overruns, %u raises, delay +1 at %u until %u\n",
           us, link.one_way_us / 500, i, d[i].peak_us, st.resim_frames, st.budget_overruns, st.delay_raises,
           d[i].raised_at, d[i].fell_at);
    trace = trace * 31 + d[i].trace + toy_l1(&d[i].game);
    omc_session_free(d[i].s);
  }
  return trace;
}

/* With pacing off the host runs 8e5fafb's estimator even while blocked at
 * the prediction limit. Its fresh SYNCs extrapolate a paused guest for 3 s. */
static void legacy_pause(void) {
  net link = {"legacy pause", 12000, 0, 0, 0, 0, 2, 4, 0, 900};
  static side d[2];
  uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 3, 132};
  uint64_t resume, due;
  uint32_t holds, cuts;
  omc_stats st = {sizeof st};
  cfg = &link, n_air = 0, t_now = 1000000, timed = UNTIMED, budget = extra_delay = 0;
  spike_start = spike_end = 0;
  pacing_mode = 0;
  setup_side(&d[0], 0, "1v1", 0);
  pacing_mode = 1;
  setup_side(&d[1], 1, "1v1", 0);
  run(d, 10, both_connected);
  CHECK(both_connected(d) && !omc_setup(d[0].s, setup, 8, 1, 2));
  run(d, 3, NULL);
  holds = d[1].positive, cuts = d[1].negative;
  due = t_now;
  for (resume = t_now + 3000000; t_now < resume; t_now += 1000) {
    deliver(&d[0], t_now);
    deliver(&d[1], t_now);
    if (t_now >= due) frame(&d[0], t_now), due += 16683;
  }
  CHECK(d[0].game.frame == d[1].game.frame + 6);
  CHECK(!omc_get_stats(d[1].s, &st) && st.rtt_us == 24000);
  CHECK(st.frames_ahead <= 0.65f);
  run(d, 2, NULL);
  printf("legacy recovery: %u holds, %u cuts\n", d[1].positive - holds, d[1].negative - cuts);
  CHECK(d[1].positive == holds && d[1].negative > cuts);
  CHECK(!omc_get_stats(d[1].s, &st) && st.frames_ahead < 0);
  run(d, 20, both_done);
  CHECK(d[0].results && d[1].results && toy_l1(&d[0].game) == toy_l1(&d[1].game));
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

static uint64_t pacing_match(int mode, uint32_t skew, uint32_t asymmetry, int spike, uint32_t us) {
  net link = {"pacing", 12000, asymmetry ? 5000 : 0, 0, 0, skew, 2, 16, 0, 7200};
  static side d[2];
  uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 28, 32};
  omc_compare cmp;
  uint64_t trace = 0;
  int i;
  cfg = &link, n_air = 0, rnd = 7, t_now = 1000000, timed = spike ? STEADY : VARIABLE, budget = us;
  pacing_mode = mode, extra_delay = asymmetry;
  spike_start = t_now + 15000000, spike_end = spike ? spike_start + 133000 : 0;
  for (i = 0; i < 2; i++) setup_side(&d[i], i, "1v1", 0);
  run(d, 10, both_connected);
  CHECK(both_connected(d) && !omc_setup(d[0].s, setup, 8, 1, 2));
  run(d, 180, both_done);
  CHECK(!omc_record_compare(omc_session_record(d[0].s), omc_session_record(d[1].s), &cmp));
  CHECK(cmp.compared_hashes == 240 && toy_l1(&d[0].game) == toy_l1(&d[1].game));
  for (i = 0; i < 2; i++) {
    omc_stats st = {sizeof st};
    side* p = &d[i];
    CHECK(!omc_get_stats(p->s, &st));
    if (!us) CHECK(!p->clock_calls);
    CHECK(p->results == 1 && !p->desyncs && st.checks_equal == 240);
    printf("mode %d skew %u extra %u spike %d budget %u seat %d: +%u -%u flips %u peak/min %u "
           "dead %u/%u settled %u/%u peak %.3f waits %u raises %u\n",
           mode, skew, asymmetry, spike, us, i, p->positive, p->negative, p->flips, p->peak_flips,
           st.pacing_deadband, st.pacing_samples, p->settled_inside, p->settled_samples,
           p->peak_lead, st.waits, st.delay_raises);
    if (us) {
      CHECK(p->flips == 1 && p->peak_flips == 1 && !st.pacing_flips_per_minute);
      CHECK(st.delay_raises == 1 && st.budget_overruns && p->fell_us >= p->raised_us + 3000000);
      CHECK(p->raised_us >= spike_start && p->raised_us < spike_end + 200000);
    }
    if (mode <= 0) {
      CHECK(!st.pacing_corrections && !st.pacing_samples);
      if (!i) CHECK(st.waits > 5);
    } else {
      CHECK(st.pacing_samples > 6500 && p->peak_flips <= 1 && p->flips <= 2);
      CHECK(st.pacing_deadband * 10 >= st.pacing_samples * 9);
      if (asymmetry) CHECK(p->corrections > 0 && !p->flips);
      if (skew && !asymmetry) {
        CHECK(i ? p->negative && !p->positive : p->positive && !p->negative);
        CHECK(p->settled_inside * 100 >= p->settled_samples * 99 && p->peak_lead < 0.8f);
      }
      if (spike && !us) CHECK(!p->flips);
    }
    trace = trace * 31 + p->trace + toy_l1(&p->game);
    omc_session_free(p->s);
  }
  if (spike && !us) {
    CHECK(d[0].corrections == d[0].before_spike + 1 && d[1].corrections == d[1].before_spike);
    CHECK(d[0].last_step >= spike_start && d[0].last_step < spike_end + 200000);
  }
  return trace;
}

static void check_journal(omc_session* s, const omc_stats* st, const omc_saved* saved) {
  const omc_evidence* e = omc_session_evidence(s);
  char file[800], log[16384], want[512];
  FILE* f;
  size_t n;
  CHECK(e->done && !saved->failed);
  snprintf(file, sizeof file, "%s/match.log", saved->dir);
  f = fopen(file, "rb");
  CHECK(f);
  if (!f) return;
  n = fread(log, 1, sizeof log - 1, f);
  CHECK(feof(f));
  fclose(f);
  log[n] = 0;
  CHECK(strstr(log, "version=") && strstr(log, "engine_release=f6 compat_key=" FP1));
  CHECK(strstr(log, e->host ? "open seat=host " : "open seat=guest "));
  CHECK(strstr(log, "peer path=direct peer_addr=192.0.2.1:1000\n"));
  CHECK(strstr(log, "peer path=direct peer_addr=192.0.2.1:2000\n"));
  CHECK(strstr(log, "path_changes=1\n") && strstr(log, "start frame0=equal\n"));
  CHECK(!strstr(log, "tok") && !strstr(log, "0123456789"));
  snprintf(want, sizeof want, "stats checks_equal=240 checks_total=240 first_mismatch=-1 rollbacks=%u max_depth=%u "
           "resim_frames=%u budget_overruns=%u delay_raises=%u effective_delay=%u "
           "pacing_corrections=%u pacing_held_us=%llu pacing_flips=%u pacing_samples=%u pacing_deadband=%u\n"
           "HELLO: accepted\ncheckpoints: 240 compared, 240 equal\nreplay archive: SKIPPED\n"
           "end reason=result peer_reported=0 peer_reason=none frame0=equal signed_result=complete receipt_saved=1 record_saved=1",
           st->rollbacks, st->longest_rollback, st->resim_frames, st->budget_overruns, st->delay_raises,
           st->effective_delay, st->pacing_corrections, (unsigned long long)st->pacing_held_us,
           st->pacing_flips, st->pacing_samples, st->pacing_deadband);
  CHECK(strstr(log, want));
}

/* F6: a full two minutes on both clocks. Jitter is additive in fly(), so
 * center it around 30/60 ms each way. Same seed for every run. */
typedef struct {
  const omc_live_manifest* manifest;
  omc_live_cursor cursor;
  uint8_t sig[2][64];
  int seat, retry, gap, replayed;
} live_sink;

static int post_live(void* ctx, const char* suffix, const uint8_t* bytes, size_t len) {
  live_sink* sink = ctx;
  if (!*suffix) {
    const char* at = strstr((const char*)bytes, "\"signature\":\"");
    int i;
    CHECK(at && len < 16384 && !strstr((const char*)bytes, "192.0.2.1"));
    if (!at) return 400;
    for (i = 0; i < 64; ++i) {
      unsigned v;
      if (sscanf(at+13+i*2, "%2x", &v) != 1) return 400;
      sink->sig[sink->seat][i] = (uint8_t)v;
    }
    return sink->seat ? 200 : 202;
  }
  CHECK(strlen(suffix) == 40 && !strcmp(suffix+33, "/frames"));
  if (sink->retry) { sink->retry = 0; return 503; }
  if (sink->gap) {
    sink->gap = 0;
    memset(&sink->cursor, 0, sizeof sink->cursor); /* relay lost its setup */
    return omc_live_gap(sink->cursor.seq);
  }
  if (sink->replayed && !sink->cursor.seq) sink->replayed++;
  {
    omc_live_cursor before = sink->cursor;
    uint8_t* bad = malloc(len);
    memcpy(bad, bytes, len);
    bad[len-65] ^= 1;
    CHECK(omc_live_verify(&sink->cursor, sink->manifest, bad, len));
    CHECK(!memcmp(&before, &sink->cursor, sizeof before));
    free(bad);
  }
  CHECK(!omc_live_verify(&sink->cursor, sink->manifest, bytes, len));
  CHECK(omc_live_verify(&sink->cursor, sink->manifest, bytes, len));
  return 200;
}

static int safe_toy(const uint8_t* bytes, size_t len) { return bytes && len == 8; }

static void check_live(side* d) {
  omc_live_policy policy = {0};
  omc_live* live[2];
  omc_live_batch* batch;
  const uint64_t expires[2] = {1700000060, 1700000070};
  live_sink sink = {0};
  omc_live_manifest changed;
  int i;
  policy.minor = 4, policy.audience = OMC_LIVE_PUBLIC, policy.publisher = 1;
  policy.declarations[0][0] = 1, policy.declarations[1][0] = 2;
  CHECK(!omc_live_open(d[0].s, &policy, 1, NULL));
  CHECK(!omc_live_open(d[0].s, &policy, 2, safe_toy));
  for (i = 0; i < 2; ++i) {
    live[i] = omc_live_open(d[i].s, &policy, (uint8_t)(1u << i), safe_toy);
    CHECK(live[i]);
    if (!live[i]) return;
    sink.seat = i;
    CHECK(omc_live_publish(live[i], expires[i], post_live, &sink) == (i ? 200 : 202));
  }
  sink.manifest = omc_live_info(live[0]);
  CHECK(!omc_live_check(sink.manifest, expires, sink.sig, 1700000000));
  CHECK(omc_live_check(sink.manifest, expires, sink.sig, expires[0]));
  changed = *sink.manifest;
  changed.policy.audience = OMC_LIVE_PRIVATE;
  CHECK(omc_live_check(&changed, expires, sink.sig, 1700000000));
  CHECK(!omc_live_capture(live[0], d[0].s));
  sink.retry = 1;
  while ((batch = omc_live_capture(live[1], d[1].s))) {
    CHECK(!omc_live_forward(live[0], batch, post_live, &sink));
    if (sink.retry) CHECK(omc_live_forward(live[1], batch, post_live, &sink) == 503);
    if (sink.cursor.seq == 1 && !sink.replayed) {
      sink.gap = sink.replayed = 1;
      CHECK(omc_live_forward(live[1], batch, post_live, &sink) == 202);
      sink.retry = 1; /* a dropped retry does not advance either cursor */
      CHECK(omc_live_forward(live[1], batch, post_live, &sink) == 503);
      CHECK(omc_live_forward(live[1], batch, post_live, &sink) == 202);
      CHECK(sink.replayed == 2 && sink.cursor.seq == 1);
    }
    CHECK(omc_live_forward(live[1], batch, post_live, &sink) == 200);
    omc_live_batch_free(batch);
  }
  CHECK(sink.replayed == 2 && sink.cursor.seq >= 2 && sink.cursor.next == TOY_FIRST + 7200);
  CHECK(omc_live_publish(live[1], 0, post_live, &sink) == 200);
  CHECK(omc_live_check(sink.manifest, expires, sink.sig, 1700000000));
  omc_live_free(live[0]), omc_live_free(live[1]);
}

static void long_matches(void) {
  static const struct {
    net link;
    unsigned max_rollbacks, max_depth;
  } cases[] = {
    {{"0 ms", 0, 0, 0, 0, 0, 1, 8, 0, 7200}, 1, 1},
    {{"60 ms", 24000, 12000, 0, 0, 50, 2, 8, 0, 7200}, 600, 2},
    {{"120 ms", 50000, 20000, 0, 0, 50, 4, 8, 0, 7200}, 450, 3}
  };
  static side d[2];
  size_t k;
  long_match = 1, timed = VARIABLE, budget = OMC_RESIM_AUTO, pacing_mode = 1;
  spike_start = UINT64_MAX;
  for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
    uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 28, 32};
    omc_record* records[2];
    omc_result result[2] = {0};
    omc_receipt receipts[2] = {0};
    omc_compare cmp;
    int i;
    cfg = &cases[k].link, n_air = 0, rnd = 7, t_now = 1000000;
    for (i = 0; i < 2; i++) setup_side(&d[i], i, "1v1", 1);
    run(d, 10, both_connected);
    /* Simulate a port change without changing the carrier. Repeats are not events. */
    for (i = 0; i < 2; i++) {
      omc_evidence_peer(omc_session_evidence(d[i].s), "direct", "192.0.2.1:2000");
      omc_evidence_peer(omc_session_evidence(d[i].s), "direct", "192.0.2.1:2000");
    }
    CHECK(both_connected(d) && !omc_setup(d[0].s, setup, 8, 1, 2));
    run(d, 180, both_done);
    check_live(d);
    for (i = 0; i < 2; i++) {
      omc_session* s = d[i].s;
      omc_saved saved = {0};
      omc_stats st = {sizeof st};
      uint8_t bytes[8192];
      char file[800];
      FILE* f;
      CHECK(d[i].results == 1 && !d[i].desyncs && !d[i].left);
      CHECK(!omc_get_stats(s, &st) && st.checks_equal == 240);
      printf("F6 %s seat %d: %u equal, %u rollbacks depth %u, %u corrections\n",
             cfg->name, i, st.checks_equal, st.rollbacks, st.longest_rollback, st.pacing_corrections);
      CHECK(st.rollbacks <= cases[k].max_rollbacks && st.longest_rollback <= cases[k].max_depth);
      if (k) CHECK(st.rollbacks && st.pacing_corrections && st.resim_frames);
      CHECK(omc_evidence_collect(&omc_session_evidence(s)->writer, &saved, 1));
      check_journal(s, &st, &saved);
      snprintf(file, sizeof file, "%s/match.omr", saved.dir);
      records[i] = omc_record_load_file(file);
      CHECK(records[i] && omc_record_hash_count(records[i]) == 240 && !omc_record_result(records[i], &result[i]));
      CHECK(result[i].final_frame == TOY_FIRST + 7199 && result[i].final_l1 == toy_l1(&d[i].game));
      snprintf(file, sizeof file, "%s/match.receipt", saved.dir);
      f = fopen(file, "rb");
      CHECK(f && !omc_receipt_read(&receipts[i], bytes, fread(bytes, 1, sizeof bytes, f)));
      if (f) fclose(f);
      CHECK(receipts[i].kind == OMC_COMPLETE);
      {
        char id[33];
        int j;
        for (j = 0; j < 16; j++) snprintf(id + 2 * j, 3, "%02x", receipts[i].match[j]);
        CHECK(strstr(saved.dir, id));
      }
    }
    CHECK(records[0] && records[1] && !omc_record_compare(records[0], records[1], &cmp) &&
          cmp.compared_hashes == 240 && !cmp.start_l1);
    CHECK(!memcmp(receipts[0].id, receipts[1].id, 32));
    CHECK(result[0].final_l1 == result[1].final_l1 && result[0].input_hash == result[1].input_hash);
    CHECK(result[0].n_ports == 2 && result[1].n_ports == 2);
    for (i = 0; i < 2; i++) {
      const omc_port_result *a = &result[0].ports[i], *b = &result[1].ports[i];
      CHECK(a->port == b->port && a->placement == b->placement && a->stocks == b->stocks &&
            a->damage_bits == b->damage_bits);
      omc_record_free(records[i]);
      omc_session_free(d[i].s);
    }
  }
}

/* When memory runs out a HELLO or a SETUP can't be queued. It is tried again, whole, and counts once: both sides
 * must number the games alike, or neither can check what the other signs, in this game and in every later one.
 * And a HELLO that never gets out doesn't keep the search waiting for longer. */
static void retries(void) {
  static const net calm = {"retries", 20000, 0, 0, 0, 0, 1, 8, 0, 200};
  static side d[2];
  static uint8_t setup[3000] = {0, 2, 3, 4, 0, 0, 0, 200};
  uint64_t began;
  int i, who, game, k, round;
  cfg = &calm, long_match = 1, token_len = 3000; /* a HELLO of three packets, and the last one fails */
  record_len = sizeof setup;                     /* the same for SETUP */
  for (round = 0; round < 4; round++) { /* the HELLO can't be queued, or the identity in theirs can't be kept */
    who = round & 1, n_air = 0; /* nothing from the last two sessions */
    for (i = 0; i < 2; i++) setup_side(&d[i], i, "1v1", 0);
    omc_session_fail_sends(d[who].s, round < 2 ? 1 : FAIL_IDENTITY, 5);
    run(d, 10, both_connected);
    CHECK(both_connected(d) && !omc_session_fail_sends(d[who].s, 0, 0));
    if (who) omc_defer_host_setup(d[0].s); /* also check signed rematches through BO's held SETUP */
    for (game = 1; game <= 6; game++) { /* SETUP in the first and the third, then one kind each */
      static const int types[] = {0, 0, 8, 0, FAIL_PART, 4, 5}; /* RESULT, the match part, READY, the host's GO */
      int fails = game == 1 || game == 3 ? 2 : 0;
      setup[0] = (uint8_t)game;
      for (i = 0; i < 2; i++) d[i].results = d[i].desyncs = 0;
      omc_session_fail_sends(d[0].s, 3, fails);
      for (k = 0; k < fails; k++) CHECK(omc_setup(d[0].s, setup, sizeof setup, 1, 2) == 1);
      CHECK(!omc_setup(d[0].s, setup, sizeof setup, 1, 2));
      k = game == 6 ? 0 : who;
      /* Not sent, so nobody goes on alone, and no signed match starts that nobody can sign. */
      if (types[game]) omc_session_fail_sends(d[k].s, types[game], 5);
      run(d, 30, both_done);
      CHECK(!omc_session_fail_sends(d[k].s, 0, 0)); /* all five were asked for */
      for (i = 0; i < 2; i++) {
        omc_peer_info peer = {0};
        omc_receipt r = {0};
        size_t len;
        const void* receipt = omc_session_receipt(d[i].s, &len);
        int read = receipt && !omc_receipt_read(&r, receipt, len);
        int ok = d[i].results == 1 && !d[i].desyncs && !d[i].left && read && r.kind == OMC_COMPLETE &&
                 r.count == (uint32_t)game && !omc_peer(d[i].s, &peer) && peer.token_len == 3000;
        if (!ok) printf("retries %d, game %d, side %d: results %d desyncs %d left %d (%s) receipt %d kind %d count %u "
                        "token %u\n", round, game, i, d[i].results, d[i].desyncs, d[i].left, d[i].why, read, r.kind, r.count,
                        (unsigned)peer.token_len);
        CHECK(ok);
      }
    }
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
  for (who = 0; who < 2; who++) { /* it never can: that side leaves, and doesn't play as if they didn't sign */
    n_air = 0;
    for (i = 0; i < 2; i++) setup_side(&d[i], i, "1v1", 0);
    omc_session_fail_sends(d[who].s, FAIL_IDENTITY, 1 << 30);
    run(d, 25, NULL);
    CHECK(!d[who].connected && d[who].left == 1 && d[!who].left == 1);
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
  meet_us = OMC_MEET_US, began = t_now;
  setup_side(&d[0], 0, "1v1", 0);
  omc_session_fail_sends(d[0].s, 1, 1 << 30);
  for (; !d[0].left && t_now < began + 70000000; t_now += 16683) frame(&d[0], t_now), n_air = 0;
  CHECK(!strcmp(d[0].why, "unreachable") && t_now - began >= OMC_MEET_US && t_now - began < OMC_MEET_US + 50000);
  omc_session_free(d[0].s);
  meet_us = 0, long_match = 0, token_len = 3, record_len = 8;
}

/* ---- SKIP: a player quits a game and both stay ---- */

static int both_ended(side* d) {
  int i, n = 0;
  for (i = 0; i < 2; i++) n += d[i].skipped || d[i].results || d[i].desyncs || d[i].left;
  return n == 2;
}

static void skip_pair(side* d, const net* n, int offers) {
  int i;
  cfg = n, n_air = 0;
  for (i = 0; i < 2; i++) {
    setup_side(&d[i], i, "1v1", 0);
    if (offers >> i & 1) CHECK(!omc_offer_skip(d[i].s));
    CHECK(!omc_can_skip(d[i].s) && omc_skip(d[i].s, TOY_FIRST, OMC_SKIP_BACK) == 1);
  }
  run(d, 10, both_connected);
  CHECK(both_connected(d));
  for (i = 0; i < 2; i++) {
    CHECK(omc_can_skip(d[i].s) == (offers == 3));
    CHECK(omc_offer_skip(d[i].s) == 1);                     /* too late */
    CHECK(omc_skip(d[i].s, TOY_FIRST, OMC_SKIP_BACK) == 1); /* no match yet */
  }
}

static void skip_game(side* d, int frames, uint8_t seed) {
  uint8_t setup[8] = {0, 2, 3, 4, 0, 0, 0, 0};
  int i;
  setup[0] = seed, setup[6] = (uint8_t)(frames >> 8), setup[7] = (uint8_t)frames;
  for (i = 0; i < 2; i++) {
    d[i].skipped = d[i].results = d[i].desyncs = d[i].changed = d[i].last_action = 0;
    memset(d[i].buttons, 0, sizeof d[i].buttons);
  }
  CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
  run(d, frames / 60.0 * 3 + 20, both_ended);
}

/* again: frames after the quit. -1: never. want: the action both must agree on. Then a whole game on the
 * same connection, so nothing of the quit game is left behind. */
static int skip_case(const net* n, int who, int again, int want) {
  static side d[2];
  const uint32_t q = TOY_FIRST + 400;
  size_t len = 1;
  int i, round, changed = 0;
  skip_pair(d, n, 3);
  for (round = 0; round < 3; round++) { /* twice quit, then played to the end */
    for (i = 0; i < 2; i++) {
      d[i].quit_at = round < 2 && who >> i & 1 ? q : 0;
      d[i].again_at = d[i].quit_at && again >= 0 ? q + (uint32_t)again : 0;
    }
    skip_game(d, 900, (uint8_t)(round + 1));
    for (i = 0; i < 2; i++) {
      omc_result r;
      CHECK(!d[i].desyncs && !d[i].left && omc_can_skip(d[i].s));
      if (round < 2) {
        CHECK(d[i].skipped == want && d[i].skip_frame == q + 10 && !d[i].results);
        CHECK(!omc_session_receipt(d[i].s, &len) && !len);
        CHECK(omc_record_input(omc_session_record(d[i].s), q + 10)); /* both recordings end on that frame */
        CHECK(!omc_record_input(omc_session_record(d[i].s), q + 11));
        CHECK(omc_record_result(omc_session_record(d[i].s), &r)); /* no result in it */
        CHECK(omc_session_end_state(d[i].s) == OMC_END_VOID);
        changed += d[i].changed;
      } else {
        CHECK(!d[i].skipped && d[i].results == 1);
        CHECK(!omc_record_result(omc_session_record(d[i].s), &r));
        CHECK(!long_match || omc_session_receipt(d[i].s, &len));
      }
    }
  }
  for (i = 0; i < 2; i++) omc_session_free(d[i].s);
  return changed;
}

/* The games disagree about a quit: both close void, on their own and not by a timeout. */
static void void_both(side* d, uint64_t since, double limit, const char* what) {
  int i;
  for (i = 0; i < 2; i++) {
    omc_result r;
    size_t len = 1;
    int ok = d[i].left == 1 && !strcmp(d[i].why, "error") && !d[i].skipped && !d[i].results && !d[i].desyncs &&
             omc_session_end_state(d[i].s) == OMC_END_VOID && !omc_session_receipt(d[i].s, &len) && !len &&
             omc_record_result(omc_session_record(d[i].s), &r) && t_now - since < (uint64_t)(limit * 1e6);
    if (!ok) printf("%s, side %d: left %d (%s) skipped %d results %d desyncs %d, %u ms\n", what, i, d[i].left,
                    d[i].why, d[i].skipped, d[i].results, d[i].desyncs, (unsigned)((t_now - since) / 1000));
    CHECK(ok);
    omc_session_free(d[i].s);
  }
}

static int both_at_300(side* d) { return d[0].game.frame > TOY_FIRST + 300 && d[1].game.frame > TOY_FIRST + 300; }
static int cut_over(side* d) {
  (void)d;
  return cut_until && t_now >= cut_until;
}

/* Quit on 199 against 200: two end frames, so two different games. With and without input delay, and the
 * signed kind, where a receipt would be made. */
static void skip_frames(void) {
  static const net nets[] = {{"delay 0", 30000, 5000, 0, 0, 0, 0, 8, 0, 900},
                             {"delay 2", 30000, 5000, 0, 0, 0, 2, 8, 0, 900},
                             {"delay 0, loss", 60000, 20000, 100, 20, 0, 0, 8, 0, 900},
                             {"delay 2, loss", 60000, 20000, 100, 20, 0, 2, 8, 0, 900},
                             {"lockstep", 10000, 0, 0, 0, 0, 3, 0, 0, 900}};
  static side d[2];
  size_t n;
  int who;
  long_match = 1;
  for (n = 0; n < sizeof nets / sizeof *nets; n++)
    for (who = 0; who < 2; who++) {
      uint64_t from;
      skip_pair(d, &nets[n], 3);
      d[who].skip_at = TOY_FIRST + 209, d[!who].skip_at = TOY_FIRST + 210;
      from = t_now;
      skip_game(d, 900, 1);
      void_both(d, from, 7, nets[n].name); /* 3.5 s of game; a timeout takes 7 more */
    }
  long_match = 0;
}

/* What a broken or lying build could send. Each once, over a game that is on. */
static void skip_bodies(void) {
#define F1(b) 1, 0, 0, 0, 4, 0, 1, 0, b
#define F3(m) 3, 0, 0, 0, 1, m
#define F4(a) 4, 0, 0, 0, 1, a
  static const struct {
    const char* what;
    uint8_t b[40];
    size_t n;
    int fine;
  } t[] = {{"whole, much later", {F1(0), F3(1), F4(1)}, 21, 1},
           {"an unknown field", {F1(0), F3(1), F4(1), 9, 0, 0, 0, 1, 7}, 27, 1},
           {"another match", {F1(0), F3(9), F4(1)}, 21, 1},
           {"no end frame", {F3(1), F4(1)}, 12, 0},
           {"no match", {F1(0), F4(1)}, 15, 0},
           {"no action", {F1(0), F3(1)}, 15, 0},
           {"end frame twice", {F1(0), F1(0), F3(1), F4(1)}, 30, 0},
           {"match twice", {F1(0), F3(1), F3(1), F4(1)}, 27, 0},
           {"action twice", {F1(0), F3(1), F4(1), F4(1)}, 27, 0},
           {"two actions", {F1(0), F3(1), F4(1), F4(2)}, 27, 0},
           {"wide match", {F1(0), 3, 0, 0, 0, 2, 0, 1, F4(1)}, 22, 0},
           {"wide action", {F1(0), F3(1), 4, 0, 0, 0, 2, 0, 1}, 22, 0},
           {"short end frame", {1, 0, 0, 0, 2, 0, 1, F3(1), F4(1)}, 19, 0},
           {"action 0", {F1(0), F3(1), F4(0)}, 21, 0},
           {"action 3", {F1(0), F3(1), F4(3)}, 21, 0},
           {"broken end", {F1(0), F3(1), F4(1), 9, 0}, 23, 0},
           {"end past the message", {F1(0), F3(1), F4(1), 9, 0, 0, 0, 5, 1}, 27, 0},
           {"already played", {1, 0, 0, 0, 4, 0, 0, 0, 1, F3(1), F4(1)}, 21, 0},
           {"nothing", {0}, 0, 0}};
#undef F1
#undef F3
#undef F4
  static const net fair = {"bodies", 20000, 5000, 0, 0, 0, 2, 8, 0, 900};
  static side d[2];
  size_t k;
  int i, who;
  for (k = 0; k < sizeof t / sizeof *t; k++)
    for (who = 0; who < 2; who++) {
      uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 0x40, 0};
      uint64_t from;
      skip_pair(d, &fair, 3);
      CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
      run(d, 20, both_at_300);
      CHECK(both_at_300(d));
      CHECK(!omc_session_rogue_skip(d[who].s, t[k].b, t[k].n));
      from = t_now;
      run(d, 2, t[k].fine ? NULL : both_ended);
      if (!t[k].fine) {
        void_both(d, from, 1, t[k].what);
        continue;
      }
      for (i = 0; i < 2; i++) {
        if (d[i].left || !d[i].playing) printf("%s: ended it\n", t[k].what);
        CHECK(!d[i].left && d[i].playing);
        omc_session_free(d[i].s);
      }
    }
}

/* Nothing reaches one side from the moment the other's SKIP goes out. The other has both SKIPs then, but may
 * not go on before this side has its own. */
static void skip_waits(void) {
  static const net fair = {"cut", 20000, 5000, 0, 0, 0, 2, 8, 0, 900};
  static side d[2];
  int i, who;
  for (who = 0; who < 2; who++) {
    uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 0x03, 0x84};
    skip_pair(d, &fair, 3);
    memset(d[0].buttons, 0, sizeof d[0].buttons), memset(d[1].buttons, 0, sizeof d[1].buttons);
    d[0].quit_at = TOY_FIRST + 300;
    CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
    cutting = who + 1, cut_until = 0;
    run(d, 20, cut_over);
    CHECK(cut_until && !d[0].skipped && !d[1].skipped && !d[0].left && !d[1].left);
    cutting = 0;
    run(d, 5, both_ended);
    for (i = 0; i < 2; i++) {
      CHECK(d[i].skipped == OMC_SKIP_BACK && d[i].skip_frame == TOY_FIRST + 310 && !d[i].left);
      omc_session_free(d[i].s);
    }
  }
  cut_until = 0;
}

static int n_uploads[2];
static void on_upload(void* ctx, const uint8_t* bytes, size_t len) {
  (void)bytes, (void)len;
  n_uploads[((side*)ctx)->me]++;
}

/* The review's case: a quit on the frame where the other side's game ends, and nothing from the quitter gets
 * through from its SKIP on. Its three goodbyes are lost with it. The other side may not turn that into a
 * signed result of its own, however long the link is gone. us 0: the same game without a quit or an outage. */
static void skip_outage(uint32_t us, int delay, int who, int noisy) {
  static side d[2];
  net n = {"outage", 30000, 0, 0, 0, 0, 0, 8, 0, 200};
  char what[80];
  int i;
  n.delay = delay;
  if (noisy) n.jitter_us = 21000, n.loss = 100, n.dup = 25;
  snprintf(what, sizeof what, "%u ms outage, delay %d, side %d quits%s", us / 1000, delay, who, noisy ? ", bad link" : "");
  n_uploads[0] = n_uploads[1] = 0;
  skip_pair(d, &n, 3);
  for (i = 0; i < 2; i++) {
    omc_evidence* e = omc_session_evidence(d[i].s);
    e->ctx = &d[i], e->upload = on_upload;
  }
  if (us) d[who].skip_at = TOY_FIRST + 199, cutting = 1 + !who, cut_leave = 1, cut_us = us, cut_until = 0;
  skip_game(d, 200, 1);
  CHECK(!us == !cut_until);
  cutting = cut_leave = 0;
  for (i = 0; i < 2; i++) {
    size_t len = 1;
    omc_result r;
    const void* receipt = omc_session_receipt(d[i].s, &len);
    int state = omc_session_end_state(d[i].s), left = d[i].left, results = d[i].results;
    int recorded = !omc_record_result(omc_session_record(d[i].s), &r), ok;
    omc_session_free(d[i].s); /* waits for an upload that is still on its way */
    if (!us) ok = !left && results == 1 && recorded && state == OMC_END_RESULT && receipt && n_uploads[i] == 1;
    else ok = left == 1 && !results && !recorded && !d[i].skipped && !d[i].desyncs && state == OMC_END_VOID &&
              !receipt && !len && !n_uploads[i];
    /* A short outage: the news still gets there. A long one: they gave up by themselves. */
    if (us) ok &= !strcmp(d[i].why, i == who || us < 5000000 ? "error" : "timeout") ||
                  (noisy && us > 5000000 && !strcmp(d[i].why, "timeout")); /* its last inputs were lost before */
    if (us && us < 5000000) ok &= t_now - cut_until < 1000000;
    if (!ok) printf("%s: side %d left %d (%s) results %d recorded %d state %d receipt %d uploads %d\n", what, i, left,
                    d[i].why, results, recorded, state, receipt != NULL, n_uploads[i]);
    CHECK(ok);
  }
  cut_until = 0, cut_us = 1000000;
}

/* "skip-conflict" ends their game at once: no grace, not one more frame. */
static void skip_stops(void) {
  static const net fair = {"stop", 20000, 0, 0, 0, 0, 2, 8, 0, 900};
  static side d[2];
  uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 0x40, 0};
  int frames;
  skip_pair(d, &fair, 3);
  CHECK(!omc_setup(d[0].s, setup, 8, 1, 2));
  run(d, 20, both_at_300);
  omc_leave(d[0].s, "skip-conflict");
  run(d, 0.06, NULL); /* 20 ms away, and a frame to say so */
  CHECK(d[1].left == 1 && !strcmp(d[1].why, "error") && omc_session_end_state(d[1].s) == OMC_END_VOID);
  frames = d[1].advanced;
  run(d, 1, NULL);
  CHECK(d[1].advanced == frames);
  omc_session_free(d[0].s), omc_session_free(d[1].s);
}

/* One side's messages stop before the inputs up to the end frame are out, until the other side gives up. That
 * one never hears of a quit, and all it holds is a signed checkpoint: not a receipt where a player may quit.
 * what 0: a quit, 1: the games also drift apart, and both hear so, 2: nobody quits, 3: the same without SKIP,
 * where the checkpoint still makes an unfinished receipt, 4: they drift apart too late for both to hear.
 * second: a quit game came first on the connection. */
static void skip_unheard(int who, int what, int second, int delay) {
  static side d[2];
  net n = {"unheard", 30000, 0, 0, 0, 0, 0, 8, 0, 200};
  const uint32_t q = what == 4 ? 291 : 302; /* the last checkpoint is 300 */
  int i;
  n.delay = delay, n.cheat = what == 1 || what == 4;
  n_uploads[0] = n_uploads[1] = 0;
  skip_pair(d, &n, what == 3 ? 1 : 3);
  for (i = 0; i < 2; i++) {
    omc_evidence* e = omc_session_evidence(d[i].s);
    e->ctx = &d[i], e->upload = on_upload;
  }
  if (second) {
    d[!who].quit_at = TOY_FIRST + 50;
    skip_game(d, 100, 1);
    CHECK(d[0].skipped == OMC_SKIP_BACK && d[1].skipped == OMC_SKIP_BACK);
  }
  d[!who].quit_at = 0, d[who].quit_at = what < 2 || what == 4 ? q : 0;
  cutting = 1 + !who, cut_frame = q + 10 - (uint32_t)delay, cut_us = 60000000, cut_until = 0;
  skip_game(d, 900, 2);
  CHECK(cut_until ? cut_at == cut_frame : what == 1); /* in this game, and just before its last inputs */
  cutting = 0, cut_frame = 0;
  for (i = 0; i < 2; i++) {
    omc_stats st = {sizeof st};
    omc_receipt r;
    size_t len = 1;
    const void* receipt = omc_session_receipt(d[i].s, &len);
    int state = omc_session_end_state(d[i].s), kind = receipt ? omc_receipt_read(&r, receipt, len) ? -1 : r.kind : 0;
    int ok = !d[i].results && !d[i].skipped && d[i].left + d[i].desyncs == 1 && !omc_get_stats(d[i].s, &st);
    omc_session_free(d[i].s);
    ok &= st.checks_equal > 2; /* it had something to sign */
    ok &= what == 4 || (what == 1 ? d[i].desyncs : d[i].left) == 1;
    if (what == 3) ok &= state == OMC_END_NONE && kind == OMC_UNFINISHED && n_uploads[i] == 1;
    else ok &= state == OMC_END_VOID && !receipt && !len && !n_uploads[i];
    if (!ok) printf("unheard side %d of %d, case %d, second %d, delay %d: left %d (%s) desyncs %d results %d skipped %d "
                    "state %d receipt %d uploads %d checkpoints %u\n", i, who, what, second, delay, d[i].left, d[i].why,
                    d[i].desyncs, d[i].results, d[i].skipped, state, kind, n_uploads[i], st.checks_equal);
    CHECK(ok);
  }
  cut_until = 0, cut_us = 1000000;
}

/* An agreed game where one side can't check the other's signature, or gets a RESULT without one. Where a player
 * may quit that side has no receipt. Without SKIP it still makes a one-sided one. The other side has both. */
static void skip_incomplete(int who, int offers, int type) {
  static const net fair = {"incomplete", 20000, 0, 0, 0, 0, 2, 8, 0, 200};
  static side d[2];
  int i;
  n_uploads[0] = n_uploads[1] = 0;
  skip_pair(d, &fair, offers);
  for (i = 0; i < 2; i++) {
    omc_evidence* e = omc_session_evidence(d[i].s);
    e->ctx = &d[i], e->upload = on_upload;
  }
  omc_session_fail_sends(d[type == FAIL_SIGN ? !who : who].s, type, type == FAIL_SIGN ? 1 : 1000);
  skip_game(d, 200, 1);
  for (i = 0; i < 2; i++) {
    omc_receipt r = {0};
    size_t len = 1;
    const void* receipt = omc_session_receipt(d[i].s, &len);
    int kind = receipt ? omc_receipt_read(&r, receipt, len) ? -1 : r.kind : 0, results = d[i].results;
    int want = i != who ? OMC_COMPLETE : offers == 3 ? 0 : OMC_ONE_SIDED;
    omc_session_free(d[i].s);
    if (results != 1 || kind != want || n_uploads[i] != !!want)
      printf("incomplete %d, side %d of %d, offers %d: results %d receipt %d uploads %d\n", type, i, who, offers,
             results, kind, n_uploads[i]);
    CHECK(results == 1 && kind == want && n_uploads[i] == !!want);
  }
}

/* A RESULT that can't be signed or queued, or a SKIP that can't be queued, is said again. It never counts as
 * sent, so nobody goes on alone, and a signed match never has an unsigned RESULT. */
static void skip_retries(void) {
  static const int types[] = {8, 11, FAIL_SIGN, FAIL_PART}; /* RESULT, SKIP */
  static const net fair = {"retry", 20000, 0, 0, 0, 0, 2, 8, 0, 200};
  static side d[2];
  int i, k, who;
  long_match = 1;
  for (who = 0; who < 2; who++) {
    skip_incomplete(who, 3, FAIL_VERIFY), skip_incomplete(who, 1, FAIL_VERIFY);
    skip_incomplete(who, 1, FAIL_SIGN); /* a RESULT went out unsigned, as ever */
  }
  for (i = 1; i <= 3; i += 2) { /* the conflict's word means something only where both can skip */
    skip_pair(d, &fair, i);
    omc_leave(d[0].s, "skip-conflict");
    run(d, 3, NULL);
    CHECK(d[1].left == 1 && !strcmp(d[1].why, i == 3 ? "error" : "skip-conflict"));
    omc_session_free(d[0].s), omc_session_free(d[1].s);
  }
  for (k = 0; k < 4; k++)
    for (who = 0; who < 2; who++) {
      const int type = types[k], plays = type != 11;
      skip_pair(d, &fair, 3);
      d[0].quit_at = type == 11 ? TOY_FIRST + 100 : 0;
      omc_session_fail_sends(d[who].s, type, 5);
      skip_game(d, 200, 1);
      CHECK(!omc_session_fail_sends(d[who].s, 0, 0)); /* all five were asked for */
      for (i = 0; i < 2; i++) {
        size_t len = 1;
        const void* receipt = omc_session_receipt(d[i].s, &len);
        omc_receipt r = {0};
        int ok = !d[i].left && !d[i].desyncs && d[i].results == plays && !!receipt == plays &&
                 d[i].skipped == (plays ? 0 : OMC_SKIP_BACK);
        if (receipt) ok &= !omc_receipt_read(&r, receipt, len) && r.kind == OMC_COMPLETE;
        if (!ok) printf("retry of type %d by side %d, side %d: left %d (%s) results %d skipped %d receipt %d\n", type, who,
                        i, d[i].left, d[i].why, d[i].results, d[i].skipped, receipt != NULL);
        CHECK(ok);
        omc_session_free(d[i].s);
      }
    }
  long_match = 0;
}

static void skip_unheards(void) {
  int who, what, second, delay;
  long_match = 1;
  for (who = 0; who < 2; who++)
    for (what = 0; what < 5; what++)
      for (second = 0; second < (what == 3 ? 1 : 2); second++)
        for (delay = 0; delay <= 2; delay += 2) skip_unheard(who, what, second, delay);
  long_match = 0;
}

static void skip_outages(void) {
  static const uint32_t gone[] = {250000, 650000, 30000000};
  static const int delays[] = {0, 2, 8};
  int g, k, who, noisy;
  long_match = 1;
  skip_outage(0, 2, 0, 0);
  for (g = 0; g < 3; g++)
    for (k = 0; k < 3; k++)
      for (who = 0; who < 2; who++)
        for (noisy = 0; noisy < 2; noisy++) skip_outage(gone[g], delays[k], who, noisy);
  long_match = 0;
}

static void skips(void) {
  static const net nets[] = {{"lan", 0, 0, 0, 0, 0, 0, 8, 0, 900},
                             {"100 ms", 50000, 10000, 30, 10, 0, 1, 8, 0, 900},
                             {"200 ms bad", 100000, 60000, 150, 50, 0, 0, 12, 0, 900},
                             {"lockstep", 10000, 0, 10, 0, 0, 3, 0, 0, 900}};
  static const net fair = {"cross", 40000, 10000, 20, 0, 0, 1, 8, 0, 900};
  static side d[2];
  size_t n;
  uint64_t from;
  int i, who, changed = 0;
  skipping = 1;
  for (n = 0; n < sizeof nets / sizeof *nets; n++) {
    long_match = n == 1; /* with identities: receipts */
    for (who = 1; who <= 3; who++) { /* host, guest, both on one frame */
      changed += skip_case(&nets[n], who, -1, OMC_SKIP_BACK);
      changed += skip_case(&nets[n], who, 0, OMC_SKIP_RESTART);
      changed += skip_case(&nets[n], who, 10, OMC_SKIP_RESTART); /* the last frame that counts */
      changed += skip_case(&nets[n], who, 11, OMC_SKIP_BACK);    /* one too late */
    }
    long_match = 0;
  }
  CHECK(changed > 0); /* a late restart button did take a guessed "back" away again */
  printf("skip: %d guessed actions corrected\n", changed);

  /* Both quit on one frame, only the higher port asks for a restart: the lower port counts. */
  skip_pair(d, &fair, 3);
  d[0].quit_at = d[1].quit_at = d[1].again_at = TOY_FIRST + 300;
  skip_game(d, 900, 1);
  CHECK(d[0].skipped == OMC_SKIP_BACK && d[1].skipped == OMC_SKIP_BACK);
  for (i = 0; i < 2; i++) omc_session_free(d[i].s);

  /* An older build on one side: no SKIP. A quit is a LEAVE, as before. */
  for (who = 0; who < 3; who++) {
    skip_pair(d, &fair, who);
    d[0].quit_at = TOY_FIRST + 300;
    skip_game(d, 600, 1);
    for (i = 0; i < 2; i++) CHECK(!d[i].skipped && d[i].results == 1); /* the toy plays on */
    d[0].quit_at = 0;
    CHECK(!omc_setup(d[0].s, d[0].setup, 8, 1, 2));
    run(d, 3, NULL);
    CHECK(d[0].playing && d[1].playing);
    omc_leave(d[0].s, "quit");
    run(d, 3, NULL);
    CHECK(d[1].left == 1 && !strcmp(d[1].why, "quit") && !d[1].skipped);
    for (i = 0; i < 2; i++) omc_session_free(d[i].s);
  }

  /* The two games disagree about the action. */
  skip_pair(d, &fair, 3);
  d[1].lie = 1, d[0].quit_at = TOY_FIRST + 300;
  from = t_now, skip_game(d, 900, 1);
  void_both(d, from, 8, "two actions");

  /* One side's SKIP crosses the other's RESULT, on the same frame, with identities: nobody gets a result or a
   * signature. With and without a slower way to the guest,
   * so that either message is the first to arrive. */
  long_match = 1;
  for (who = 0; who < 2; who++)
    for (i = 0; i < 2; i++)
      for (n = 0; n < sizeof nets / sizeof *nets; n++) {
        extra_delay = i ? 60000 : 0;
        skip_pair(d, &nets[n], 3);
        d[who].skip_at = TOY_FIRST + 599;
        from = t_now, skip_game(d, 600, 1);
        void_both(d, from, 16, "SKIP against RESULT");
      }
  extra_delay = 0;
  long_match = 0;

  /* Only one side ever says it. The other side's game ran that frame on the same inputs and saw no quit. */
  for (who = 0; who < 2; who++) {
    skip_pair(d, &fair, 3);
    d[who].skip_at = TOY_FIRST + 300;
    from = t_now, skip_game(d, 900, 1);
    void_both(d, from, 8, "one side only");
  }

  skip_frames();
  skip_bodies();
  skip_waits();
  skip_stops();
  skip_outages();
  skip_unheards();
  skip_retries();
  skipping = 0;
}

int main(int argc, char** argv) {
  static const net nets[] = {
      {"lan", 0, 0, 0, 0, 0, 0, 8, 0, 1800},
      {"40 ms", 20000, 10000, 10, 0, 0, 0, 8, 0, 1800},
      {"100 ms", 50000, 10000, 30, 10, 0, 1, 8, 0, 1800},
      {"200 ms", 100000, 10000, 50, 10, 0, 2, 8, 0, 1800},
      {"200 ms bad", 100000, 60000, 150, 50, 0, 0, 12, 0, 1800},
      {"fast clock", 30000, 5000, 10, 0, 500, 1, 8, 0, 3600},
      {"lockstep", 10000, 0, 10, 0, 0, 3, 0, 0, 900},
      {"lockstep d0", 1000, 0, 10, 0, 0, 0, 0, 0, 900},
      {"short", 40000, 10000, 50, 0, 0, 1, 8, 0, 7},
      {"new delay", 40000, 10000, 20, 0, 0, 1, 8, 0, 1800, 6},
      {"spare time", 50000, 20000, 30, 10, 0, 1, 8, 0, 1800, 0, 1},
      {"cheat", 40000, 10000, 20, 0, 0, 1, 8, 1, 900},
      {"bad start", 40000, 10000, 20, 0, 0, 1, 8, 2, 900}};
  size_t i;
  if (argc == 2 && !strcmp(argv[1], "--migration")) {
    static const net moving = {"rebinding", 15000, 5000, 10, 10, 0, 1, 8, 0, 240};
    const char* stale = "127.0.0.1:9";
    t_now = 1000000;
    for (i = 0; i < 12; i++) { /* two matches per session, 12 matches of each kind */
      listener = omc_udp_host(0, NULL, join_code);
      if (!listener) return 1;
      if (i % 2) CHECK(!omc_udp_peers(listener, &stale, 1)); /* address changed before HELLO */
      omc_udp_set_migration(listener, 1);
      rebind();
      match(&moving); /* compares every checkpoint and independently replays the record */
      omc_udp_free(listener), omc_udp_free(guest);
      listener = guest = NULL;
    }
    return failed != 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--skip")) {
    t_now = 1000000;
    skips();
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed != 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--stage-wait")) {
    t_now = 1000000;
    pick_wait(0, 0), pick_wait(1, 0), pick_wait(0, 100), pick_wait(1, 100);
    wait_in_lobby();
    late_pick(); /* non-BO hosts retain the original order */
    return failed != 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--schema")) {
    schema_case("brawl-gfpad-v1", "brawl-gfpad-v1", 64, 0);
    schema_case("brawl-gfpad-v1", "brawl-gfpad-v1", 38, 1);
    schema_case("brawl-gfpad-v1", "brawl-gfpad-v2", 64, 1);
    schema_case("brawl-gfpad-v1", NULL, 64, 0);
    schema_case(NULL, "brawl-gfpad-v1", 64, 0);
    return failed != 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--long-match")) {
    long_matches();
    printf("F6 omc_update: %llu calls, mean %.3f us, max %llu us\n",
           (unsigned long long)update_calls, (double)update_us / update_calls,
           (unsigned long long)max_update_us);
    return failed != 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--pacing")) {
    /* Update boundaries, events and both final L1s on main (8e5fafb), with clock skew. */
    const uint64_t legacy = UINT64_C(0x53c54cab8b925283);
    CHECK(pacing_match(0, 200, 0, 0, 0) == legacy);
    CHECK(pacing_match(-1, 200, 0, 0, 0) == legacy);
    pacing_match(1, 200, 0, 0, 0);
    pacing_match(1, 100, 45000, 0, 0);
    pacing_match(1, 0, 0, 1, 0);
    pacing_match(1, 0, 0, 1, 4500);
    legacy_pause();
    return failed != 0;
  }
  if (argc == 2 && !strcmp(argv[1], "--budget")) {
    /* Update boundaries, event traces and final L1s captured against main (71c999e). */
    CHECK(budget_match(0, VARIABLE) == UINT64_C(0xf9646968b0cef6f7));
    budget_match(OMC_RESIM_AUTO, STEADY);
    budget_match(OMC_RESIM_AUTO, SPIKE);
    budget_match(OMC_RESIM_AUTO, VARIABLE);
    budget_match(4500, VARIABLE); /* a single replay won't fit: count it once and keep making progress */
    return failed != 0;
  }
  t_now = 1000000;
  for (i = 0; i < sizeof nets / sizeof *nets; i++) match(&nets[i]);
  CHECK(n_early > 100 && n_kept > 10 && n_spared > 10);
  refusals();
  stale_handoff();
  engine_release();
  equiv();
  rogue();
  slow_start();
  cleaned();
  names();
  damage();
  hostile();
  selects();
  choosing();
  late_pick();
  stuck_lobby();
  pick_wait(0, 0), pick_wait(1, 0), pick_wait(0, 100), pick_wait(1, 100);
  left_text();
  didnt_start();
  wait_in_lobby();
  retries();
  printf(failed ? "%d failed\n" : "all passed\n", failed);
  return failed != 0;
}
