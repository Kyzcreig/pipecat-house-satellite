// Host tests for led_ring.h (t_c3651519): the real LedRing and /led/diag JSON
// against a fake ring chip that ACKs frames, holds them, and can go wrong.
#include <functional>
#include <string>
#include <vector>

#include "led_ring.h"

static int fails = 0;
static const char *scenario = "";
#define CHECK(c)                                                 \
  do {                                                           \
    if (!(c)) {                                                  \
      printf("FAIL %s: %s (line %d)\n", scenario, #c, __LINE__); \
      fails++;                                                   \
    }                                                            \
  } while (0)

struct Chip {
  uint32_t held[12] = {};
  uint8_t effect = 5;  // the boot splash has written frames by now
  bool power = true, power_next = true;  // the pin reads its old level until
                                         // the bus has been idle 20 ms
  bool write_fails = false, read_fails = false, power_stuck = false;
  int corrupt_writes = 0, corrupt_reads = 0;
  int writes = 0, reads = 0, power_writes = 0, effect_reads = 0;
  std::vector<LedEventRow> events;

  bool write_ring(const uint32_t *rgb) {
    if (write_fails)
      return false;
    writes++;
    memcpy(held, rgb, sizeof held);
    if (corrupt_writes > 0)
      corrupt_writes--, held[7] ^= 0x400000;
    effect = 5;
    return true;
  }
  bool read_ring(uint32_t *rgb) {
    reads++;
    if (read_fails)
      return false;
    memcpy(rgb, held, sizeof held);
    if (corrupt_reads > 0)
      corrupt_reads--, rgb[2] ^= 1;
    return true;
  }
  bool read_effect(uint8_t *e) {
    effect_reads++;
    *e = effect;
    return !read_fails;
  }
  bool write_effect(uint8_t e) {
    effect = e;
    return true;
  }
  bool write_power(bool on) {
    power_writes++;
    if (!power_stuck)
      power_next = on;
    return true;
  }
  bool read_power(bool *on) {
    *on = power;
    return !read_fails;
  }
  void event(LedEvent k, uint8_t a, uint32_t w, uint32_t g) {
    events.push_back({0, w, g, 1, k, a});
  }
  int count(LedEvent k) const {
    int n = 0;
    for (auto &e : events)
      n += e.kind == k;
    return n;
  }
};

struct Rig {
  Chip chip;
  LedRingCounters n;
  LedRing<Chip> ring{chip, n};
  uint32_t now = 5000;
  uint8_t mode;
  uint32_t frame[12] = {};
  explicit Rig(uint8_t m) : mode(m) {}
  void fill(uint32_t c) {
    for (auto &f : frame)
      f = c;
  }
  void run(int steps, LedInject inject = LedInject::NONE) {
    for (int i = 0; i < steps; i++) {
      bool due = ring.step(mode, frame, now, i == 0 ? inject : LedInject::NONE);
      chip.power = chip.power_next;
      if (due)
        ring.verify();
      now += 50;
    }
  }
};

static void mode0_is_todays_ring() {
  Rig r(0);
  r.run(200);
  CHECK(r.chip.writes == 200);
  CHECK(r.n.verified == 200);
  CHECK(r.chip.reads == 200);
  CHECK(r.chip.effect_reads == 0);
  CHECK(r.chip.power_writes == 1);  // confirms the pin once, at start
  CHECK(r.n.frames_skipped == 0 && r.n.bad_writes == 0 && r.n.bad_reads == 0);
  CHECK(r.chip.events.empty());
}

static void mode1_sends_on_change_and_once_more() {
  Rig r(1);
  r.run(3);  // the first frame, and again once the power pin is confirmed
  int start = r.chip.writes;
  CHECK(start == 2);
  r.run(18);
  CHECK(r.chip.writes == start);
  uint32_t before = r.now;
  while (r.chip.writes == start && r.now - before < 5000)
    r.run(1);
  CHECK(r.now - before <= 200);  // the one repeat, 1 s after the last send
  r.run(1000);
  CHECK(r.chip.writes == start + 1);
  CHECK(r.chip.power && r.n.power_writes == 1);
  r.fill(0x102030);
  r.run(1);
  CHECK(r.chip.writes == start + 2 && r.chip.held[0] == 0x102030);
  // an animated ring is written every step
  int w = r.chip.writes;
  for (int i = 0; i < 40; i++) {
    r.fill(i + 1);
    r.run(1);
  }
  CHECK(r.chip.writes == w + 40);
}

static void a_failed_write_is_sent_again() {
  Rig r(1);
  r.run(100);
  r.fill(0x55);
  r.chip.write_fails = true;
  r.run(3);
  CHECK(r.n.frames_failed == 3);
  r.chip.write_fails = false;
  r.run(1);
  CHECK(r.chip.held[0] == 0x55);
}

static void a_bad_write_is_named_and_repaired() {
  for (int mode = 0; mode <= 2; mode++) {
    Rig r(mode);
    r.fill(0x0A0B0C);
    r.run(100);
    r.chip.corrupt_writes = 1;
    r.fill(0x0A0B0D);
    r.run(2);
    CHECK(r.n.bad_writes == 1 && r.n.bad_reads == 0);
    CHECK(r.chip.count(LedEvent::BAD_WRITE) == 1);
    const LedEventRow &e = r.chip.events.back();
    CHECK(e.a == 7 && e.want == 0x0A0B0D && e.got == 0x4A0B0D);
    CHECK(r.chip.held[7] == 0x0A0B0D);
  }
}

static void a_bad_read_is_not_a_bad_write() {
  Rig r(1);
  r.run(100);
  int w = r.chip.writes;
  r.fill(9);
  r.chip.corrupt_reads = 1;
  r.run(10);
  CHECK(r.n.bad_reads == 1 && r.n.bad_writes == 0);
  CHECK(r.chip.writes == w + 1);
  r.chip.read_fails = true;
  r.fill(10);
  r.run(1);
  CHECK(r.n.unverified == 1 && r.n.bad_writes == 0);
}

static void a_restarted_chip_gets_the_frame_again() {
  for (int mode = 1; mode <= 2; mode++) {
    Rig r(mode);
    r.run(200);
    CHECK(r.chip.power == (mode == 1));
    memset(r.chip.held, 0x33, sizeof r.chip.held);  // factory light, pins reset
    r.chip.effect = 3;
    r.chip.power = r.chip.power_next = true;
    r.run(25);
    CHECK(r.n.effect_lost == 1);
    CHECK(r.chip.effect == 5 && r.chip.held[0] == 0);
    CHECK(r.n.power_lost == (mode == 2 ? 1u : 0u));
    r.run(60);
    CHECK(r.chip.power == (mode == 1));
  }
}

static void mode2_cuts_power_only_when_settled_dark() {
  Rig r(2);
  r.fill(0x20);
  r.run(200);
  CHECK(r.chip.power);
  r.fill(0);
  r.run(18);
  CHECK(r.chip.power);  // a dark frame inside an animation does not toggle it
  r.run(6);
  CHECK(!r.chip.power);
  CHECK(r.ring.power() == 0);
  int w = r.chip.writes, rd = r.chip.reads;
  r.run(400);
  CHECK(r.chip.writes == w && r.chip.reads == rd);  // quiet
  // a wake: power and the frame in the same step, the frame again when the pin
  // is confirmed
  r.fill(0x800080);
  r.run(1);
  CHECK(r.chip.power && r.chip.held[0] == 0x800080);
  r.run(1);
  CHECK(r.chip.writes == w + 2);
}

static void a_lost_power_on_is_retried_until_it_reads_back() {
  Rig r(2);
  r.run(100);
  CHECK(!r.chip.power);
  r.chip.power_stuck = true;
  r.fill(0x70);
  r.run(5);
  CHECK(!r.chip.power && r.n.power_retries == 5);
  r.chip.power_stuck = false;
  r.run(2);
  CHECK(r.chip.power && r.ring.power() == 1);
  CHECK(r.chip.held[0] == 0x70);
}

static void leaving_mode2_powers_the_ring() {
  for (int to = 0; to <= 1; to++) {
    Rig r(2);
    r.run(100);
    CHECK(!r.chip.power);
    r.mode = to;
    r.run(1);
    CHECK(r.chip.power);
  }
}

static void injected_faults_move_their_counter() {
  Rig r(0);
  r.run(10);
  r.run(3, LedInject::WRITE);
  CHECK(r.n.injected == 1 && r.n.bad_writes == 1 && r.chip.held[0] == 0);
  r.run(3, LedInject::POWER);  // mode 0 could not repair it, so it is refused
  CHECK(r.n.injected == 1 && r.chip.power);
  // the HTTP handler asks the same rule, so it never says ok to a dropped fault
  for (auto what : {LedInject::EFFECT, LedInject::POWER})
    CHECK(!led_inject_allowed(0, what) && led_inject_allowed(1, what) &&
          led_inject_allowed(2, what));
  CHECK(led_inject_allowed(0, LedInject::WRITE));
  r.mode = 2;
  r.run(100);
  r.run(30, LedInject::WRITE);
  CHECK(r.n.injected == 2 && r.n.bad_writes == 2 && r.chip.held[0] == 0);
  r.run(100);
  r.run(100, LedInject::EFFECT);
  CHECK(r.n.effect_lost == 1 && r.chip.effect == 5);
  r.run(100, LedInject::POWER);
  CHECK(r.n.power_lost == 1 && !r.chip.power);
}

static void the_event_log_merges_a_storm_and_keeps_32() {
  LedEventLog log = {};
  for (int i = 0; i < 1000; i++)
    log.add(LedEvent::BUS_ERROR, 0, 1, 2, 1000 + i * 50);
  CHECK(log.total == 1 && log.rows[0].count == 1000 &&
        log.rows[0].ms == 1000 + 999 * 50);
  for (int i = 0; i < 100; i++)
    log.add(LedEvent::HEAP_LOW, 0, 0, i, 90000 + i);
  LedRingCounters n;
  n.bad_writes = 4;
  std::vector<char> buf(6144);
  CHECK(
      led_ring_diag_json(buf.data(), buf.size(), "\"ok\":true", n, log, 91000));
  std::string s(buf.data());
  CHECK(s.find("\"bad_writes\":4") != std::string::npos);
  CHECK(s.find("\"events_total\":101,\"events\":[{\"seq\":70,") !=
        std::string::npos);
  CHECK(s.find("{\"seq\":101,\"age_ms\":901,\"kind\":\"heap_low\",\"n\":1,"
               "\"a\":0,\"want\":0,\"got\":99}]}") != std::string::npos);
  // the longest possible body fits the buffer ota.cpp allocates; a short one is
  // refused, never cut
  LedEventLog big = {};
  for (uint32_t i = 0; i < 64; i++)
    big.add(LedEvent::POWER_RETRY, 255, 0xFFFFFFFFu, 0xFFFFFFFFu - i, i);
  for (auto &e : big.rows)
    e.count = 65535;
  big.total = 0xFFFFFFE0u;
#define X(name) n.name = 0xFFFFFFFFu;
  LED_RING_COUNTERS(X)
#undef X
  std::string head(255, 'h');
  CHECK(led_ring_diag_json(buf.data(), buf.size(), head.c_str(), n, big,
                           0xFFFFFFFFu));
  size_t len = strlen(buf.data());
  CHECK(
      !led_ring_diag_json(buf.data(), len, head.c_str(), n, big, 0xFFFFFFFFu));
  printf("  longest /led/diag body: %zu bytes\n", len);
  FILE *f = fopen("diag.json", "w");
  led_ring_diag_json(buf.data(), buf.size(), "\"ok\":true", n, log, 91000);
  fputs(buf.data(), f);
  fclose(f);
}

int main() {
#define RUN(f)   \
  scenario = #f; \
  f();
  RUN(mode0_is_todays_ring)
  RUN(mode1_sends_on_change_and_once_more)
  RUN(a_failed_write_is_sent_again)
  RUN(a_bad_write_is_named_and_repaired)
  RUN(a_bad_read_is_not_a_bad_write)
  RUN(a_restarted_chip_gets_the_frame_again)
  RUN(mode2_cuts_power_only_when_settled_dark)
  RUN(a_lost_power_on_is_retried_until_it_reads_back)
  RUN(leaving_mode2_powers_the_ring)
  RUN(injected_faults_move_their_counter)
  RUN(the_event_log_merges_a_storm_and_keeps_32)
  if (fails == 0)
    printf("ok - led_ring: 11 scenarios\n");
  return fails != 0;
}
