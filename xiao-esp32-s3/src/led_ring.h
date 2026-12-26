// Ring write policy, read-back and event record (t_c3651519). Finds out why a
// dark ring flickers: was the frame corrupted on the bus, did the ring chip
// restart, or does the chip hold the right colours and still show a wrong one?
//
// No ESP-IDF here: media.cpp supplies the bus (Io), tests/host a fake chip.
// LedRing belongs to the LED task alone. Only LedEventLog is shared, and
// media.cpp guards it.
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <atomic>

// led_ring_mode (tune knob, NVS "led"/"ring_mode", default 0):
//   0  send every frame, ~18 a second, as every image before this one did
//   1  send a frame when it changes, once more 1 s after it settles, then stop
//   2  as 1, and cut the LEDs' power (X0D33) while the ring is settled dark
#define LED_RING_MODE_MAX 2

static constexpr int LED_RING_LEDS = 12;
static constexpr uint8_t LED_RING_EFFECT_HOST = 5;  // chip shows our frame
static constexpr uint32_t LED_RING_SETTLE_MS = 1000;
static constexpr uint32_t LED_RING_CHECK_MS = 1000;

enum class LedEvent : uint8_t {
  BUS_ERROR,    // want = resid << 8 | cmd, got = esp_err_t
  BAD_READ,     // read-back differed once, second read matched
  BAD_WRITE,    // both reads differed: a = LED, want/got = 0xRRGGBB
  EFFECT_LOST,  // the chip left host mode (it restarted): got = LED_EFFECT
  POWER_LOST,   // the power pin moved by itself: want/got = level
  POWER_RETRY,  // a power write did not read back: want = level
  WIFI_DROP,    // got = link losses since boot
  PEER_UP,
  PEER_DOWN,
  HEAP_LOW,  // got = new internal-heap low, bytes
  MODE,      // got = led_ring_mode
  INJECTED,  // a = LedInject: a test fault, not a finding
};

static inline const char *led_event_name(LedEvent kind) {
  static const char *const names[] = {
      "bus_error",  "bad_read",    "bad_write", "effect_lost",
      "power_lost", "power_retry", "wifi_drop", "peer_up",
      "peer_down",  "heap_low",    "mode",      "injected"};
  return names[static_cast<int>(kind)];
}

struct LedEventRow {
  uint32_t ms;  // uptime of the latest occurrence
  uint32_t want;
  uint32_t got;
  uint16_t count;  // occurrences merged into this row
  LedEvent kind;
  uint8_t a;
};

// The last 32 events. The same event again within a second is counted on its
// row, so a storm cannot push everything else out.
struct LedEventLog {
  static constexpr uint32_t kRows = 32;
  LedEventRow rows[kRows];
  uint32_t total;  // rows ever started; row n lives at (n - 1) % kRows

  void add(LedEvent kind, uint8_t a, uint32_t want, uint32_t got,
           uint32_t now_ms) {
    if (total > 0) {
      LedEventRow &last = rows[(total - 1) % kRows];
      if (last.kind == kind && last.a == a && last.want == want &&
          last.got == got && now_ms - last.ms < 1000 && last.count < 0xFFFF) {
        last.count++;
        last.ms = now_ms;
        return;
      }
    }
    rows[total % kRows] = {now_ms, want, got, 1, kind, a};
    total++;
  }
};

// Counters since boot. Written by the LED task and, for the bus rows, by any
// task that talks to the chip; read by GET /led/diag.
#define LED_RING_COUNTERS(X)                                         \
  X(frames_sent)    /* ring writes the chip acknowledged */          \
  X(frames_skipped) /* modes 1 and 2: unchanged, not sent */         \
  X(frames_failed)  /* ring writes that returned an error */         \
  X(verified)       /* read-backs equal to what was sent */          \
  X(unverified)     /* read-back itself failed, says nothing */      \
  X(bad_reads)      /* first read differed, second matched */        \
  X(bad_writes)     /* both reads differed */                        \
  X(effect_lost)    /* chip found outside host mode */               \
  X(power_writes)   /* ring power switched (or tried) */             \
  X(power_retries)  /* power write that did not read back */         \
  X(power_lost)     /* power pin moved by itself */                  \
  X(bus_failed)     /* NACK, hardware timeout or lost arbitration */ \
  X(bus_timeouts)   /* bus busy too long */                          \
  X(read_waits)     /* chip answered "wait" or "retry" */            \
  X(read_gave_up)   /* still waiting after the last retry */         \
  X(read_refused)   /* chip answered with an error status */         \
  X(injected)       /* test faults */

struct LedRingCounters {
#define X(name) std::atomic<uint32_t> name{0};
  LED_RING_COUNTERS(X)
#undef X
};

// One-shot test faults (POST /led/diag?inject=...), done to the real chip so
// the bench can prove each counter moves.
enum class LedInject : uint8_t { NONE, WRITE, EFFECT, POWER };

// Mode 0 never looks at the chip's mode or power pin, so nothing would undo
// those faults: they are refused there.
static inline bool led_inject_allowed(uint8_t mode, LedInject what) {
  return mode != 0 || what == LedInject::WRITE;
}

// Io: bool write_ring(const uint32_t *), bool read_ring(uint32_t *),
//     bool read_effect(uint8_t *), bool write_effect(uint8_t),
//     bool write_power(bool), bool read_power(bool *),
//     void event(LedEvent, uint8_t a, uint32_t want, uint32_t got)
template <class Io>
class LedRing {
 public:
  LedRing(Io &io, LedRingCounters &counters) : io_(io), n_(counters) {}

  // One LED frame. Returns true when verify() is due: call it ~20 ms later,
  // because the power pin reads back its OLD level right after a write.
  bool step(uint8_t mode, const uint32_t *rgb, uint32_t now_ms,
            LedInject inject = LedInject::NONE) {
    if (mode != mode_) {
      mode_ = mode;
      valid_ = false;
      io_.event(LedEvent::MODE, 0, 0, mode);
    }
    if (inject != LedInject::NONE) {
      do_inject(inject);
    }
    bool dark = true;
    for (int i = 0; i < LED_RING_LEDS; i++) {
      dark = dark && rgb[i] == 0;
    }
    if (mode != 0 && now_ms - checked_ms_ >= LED_RING_CHECK_MS) {
      checked_ms_ = now_ms;
      check_chip();
    }

    const bool same = valid_ && memcmp(sent_, rgb, sizeof(sent_)) == 0;
    if (!same) {
      settled_ = false;
    }
    if (mode != 2 || !dark) {
      set_power(true);
    } else if (settled_) {
      set_power(false);
    }
    if (mode != 0 && same &&
        (settled_ || now_ms - sent_ms_ < LED_RING_SETTLE_MS)) {
      n_.frames_skipped++;
      return power_pending_;
    }

    uint32_t out[LED_RING_LEDS];
    memcpy(out, rgb, sizeof(out));
    if (inject == LedInject::WRITE) {
      out[0] ^= 0x000010;
    }
    if (!io_.write_ring(out)) {
      n_.frames_failed++;
      valid_ = false;  // the next step sends it again
      return power_pending_;
    }
    n_.frames_sent++;
    memcpy(sent_, rgb, sizeof(sent_));
    sent_ms_ = now_ms;
    settled_ = same;  // this was the one repeat
    valid_ = true;
    frame_pending_ = true;
    return true;
  }

  void verify() {
    if (frame_pending_) {
      frame_pending_ = false;
      verify_frame();
    }
    if (power_pending_) {
      power_pending_ = false;
      bool on = false;
      if (io_.read_power(&on) && on == power_want_) {
        power_known_ = true;
        if (on) {
          valid_ = false;  // LEDs that just got power missed the last frame
        }
      } else {
        n_.power_retries++;
        io_.event(LedEvent::POWER_RETRY, 0, power_want_, !power_want_);
      }
    }
  }

  // The level we last confirmed: 1, 0, or -1 while unknown.
  int power() const {
    return power_known_ ? power_want_ : -1;
  }

 private:
  void set_power(bool on) {
    if (power_known_ && power_want_ == on) {
      return;
    }
    n_.power_writes++;
    power_want_ = on;
    power_known_ = false;
    power_pending_ = true;
    io_.write_power(on);  // a lost write shows up in verify()
  }

  // Modes 1 and 2 stop sending, so a chip that restarted would keep its
  // factory light. Look once a second and start over if it did.
  void check_chip() {
    uint8_t effect = 0;
    if (io_.read_effect(&effect) && effect != LED_RING_EFFECT_HOST) {
      n_.effect_lost++;
      io_.event(LedEvent::EFFECT_LOST, 0, LED_RING_EFFECT_HOST, effect);
      io_.write_effect(LED_RING_EFFECT_HOST);
      valid_ = false;
    }
    bool on = false;
    if (power_known_ && io_.read_power(&on) && on != power_want_) {
      n_.power_lost++;
      io_.event(LedEvent::POWER_LOST, 0, power_want_, on);
      power_known_ = false;
      valid_ = false;
    }
  }

  static int first_diff(const uint32_t *want, const uint32_t *got) {
    for (int i = 0; i < LED_RING_LEDS; i++) {
      if (want[i] != got[i]) {
        return i;
      }
    }
    return -1;
  }

  void verify_frame() {
    uint32_t got[LED_RING_LEDS];
    if (!io_.read_ring(got)) {
      n_.unverified++;
      return;
    }
    int led = first_diff(sent_, got);
    if (led < 0) {
      n_.verified++;
      return;
    }
    uint32_t again[LED_RING_LEDS];
    if (!io_.read_ring(again)) {
      n_.unverified++;
      return;
    }
    int still = first_diff(sent_, again);
    if (still < 0) {
      n_.bad_reads++;
      io_.event(LedEvent::BAD_READ, led, sent_[led], got[led]);
      return;
    }
    n_.bad_writes++;
    io_.event(LedEvent::BAD_WRITE, still, sent_[still], again[still]);
    valid_ = false;
  }

  void do_inject(LedInject what) {
    if (!led_inject_allowed(mode_, what)) {
      return;  // the mode changed after the request was accepted
    }
    n_.injected++;
    io_.event(LedEvent::INJECTED, static_cast<uint8_t>(what), 0, 0);
    if (what == LedInject::EFFECT) {
      io_.write_effect(0);
    } else if (what == LedInject::POWER && power_known_) {
      io_.write_power(!power_want_);
    } else if (what == LedInject::WRITE) {
      valid_ = false;  // a settled ring would not send at all
    }
  }

  Io &io_;
  LedRingCounters &n_;
  uint32_t sent_[LED_RING_LEDS] = {};
  uint32_t sent_ms_ = 0;
  uint32_t checked_ms_ = 0;
  uint8_t mode_ = 0;
  bool valid_ = false;    // sent_ is what the chip should be holding
  bool settled_ = false;  // sent_ was repeated; nothing more to send
  bool frame_pending_ = false;
  bool power_want_ = true;
  bool power_known_ = false;
  bool power_pending_ = false;
};

// GET /led/diag. `head` is the caller's leading members (uptime, mac, ...)
// without braces. Rows are oldest first; age_ms counts back from now_ms, so
// the hub needs no shared clock. Returns false when it did not fit.
static inline bool led_ring_diag_json(char *out, size_t cap, const char *head,
                                      const LedRingCounters &n,
                                      const LedEventLog &log, uint32_t now_ms) {
  size_t used = 0;
  auto put = [&](int wrote) {
    if (wrote < 0 || static_cast<size_t>(wrote) >= cap - used) {
      return false;
    }
    used += static_cast<size_t>(wrote);
    return true;
  };
  if (!put(snprintf(out, cap, "{%s,\"counters\":{", head))) {
    return false;
  }
  const char *sep = "";
#define X(name)                                                         \
  if (!put(snprintf(out + used, cap - used, "%s\"" #name "\":%lu", sep, \
                    (unsigned long)n.name.load()))) {                   \
    return false;                                                       \
  }                                                                     \
  sep = ",";
  LED_RING_COUNTERS(X)
#undef X
  if (!put(snprintf(out + used, cap - used,
                    "},\"events_total\":%lu,\"events\":[",
                    (unsigned long)log.total))) {
    return false;
  }
  uint32_t first =
      log.total > LedEventLog::kRows ? log.total - LedEventLog::kRows : 0;
  for (uint32_t i = first; i < log.total; i++) {
    const LedEventRow &e = log.rows[i % LedEventLog::kRows];
    if (!put(snprintf(out + used, cap - used,
                      "%s{\"seq\":%lu,\"age_ms\":%lu,\"kind\":\"%s\","
                      "\"n\":%u,\"a\":%u,\"want\":%lu,\"got\":%lu}",
                      i == first ? "" : ",", (unsigned long)(i + 1),
                      (unsigned long)(now_ms - e.ms), led_event_name(e.kind),
                      (unsigned)e.count, (unsigned)e.a, (unsigned long)e.want,
                      (unsigned long)e.got))) {
      return false;
    }
  }
  return put(snprintf(out + used, cap - used, "]}"));
}
