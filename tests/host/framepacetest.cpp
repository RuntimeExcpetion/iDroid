// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the display's pace (kernel/frame_pace.h): how many refreshes after the one it
// asked for a swap's picture is shown, as the frames' way to the screen gets longer and shorter.
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>

#include "../../kernel/frame_pace.h"
#include "../../kernel/frame_phase.h"
#include "../../kernel/gpu_link.h"

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

using idroid::FramePace;

constexpr uint64_t kMs = 1000000;
constexpr uint64_t k60 = 1000000000ull / 60, k120 = 1000000000ull / 120;
constexpr uint64_t kLead = 10 * kMs;

// Give each feedback record a distinct target. The fake host sends at a
// specified distance from the original latch. Presentation can be late even
// when the buffer was ready early.
struct Stream {
  FramePace pace;
  uint64_t period, beat = 1000000000ull;
  uint32_t swap = 0;
  explicit Stream(uint64_t p) : period(p) {}

  uint64_t issue() {
    beat += period;
    return pace.not_before(++swap, beat + period + kLead, beat, kLead, period);
  }
  void frame(uint64_t before, uint64_t copy, unsigned late = 0, bool feedback = true) {
    const auto target = issue() + period / 4;
    const auto sent = beat + period - before;
    const auto glass = target + late * period;
    pace.returned(swap, sent + copy);
    pace.shown(swap, glass, feedback ? glass - sent : 0, feedback ? copy : 0);
  }
};

}  // namespace

int main() {
  {
    using namespace idroid::gpulink;
    Shown out[kShownMax]{};
    for (unsigned flags : {0u, kTimeline, kTransit, kTimeline | kTransit}) {
      const unsigned stride = shown_stride(flags);
      const unsigned count = (kScalars - 1) / stride;
      Reply rp{};
      rp.out[0] = count;
      rp.scalars_out = 1 + count * stride;
      for (unsigned i = 1; i < rp.scalars_out; ++i) rp.out[i] = i;
      const auto& last = out[count - 1];
      const unsigned start = 1 + (count - 1) * stride;
      check(read_shown(rp, out, kShownMax) == int(count) && last.swap == start &&
                last.glass_ns == start + 1 && last.lead_ns == start + 2 &&
                last.budget == (flags ? start + 3 : 0) &&
                last.delivery == ((flags & kTransit) ? start + 4 : 0),
            "decode a full batch of presentation feedback");
      --rp.scalars_out;
      check(read_shown(rp, out, kShownMax) == -1, "reject a truncated batch");
    }
    Reply rp{};
    rp.out[0] = kShownMax + 1;
    rp.scalars_out = kScalars;
    check(read_shown(rp, out, kShownMax) == -1, "reject an oversized count");
  }
  check(FramePace::most(k60) == 1, "at 60 Hz a picture is kept one refresh at most");
  check(FramePace::most(1000000000ull / 90) == 2, "at 90 Hz two");
  check(FramePace::most(k120) == 3, "at 120 Hz three: the same two sixtieths from the beat");
  check(FramePace::most(k120 + 20000) == 3, "a period a little over its nominal one is the same rate's");
  check(FramePace::most(1000000000ull / 240) == FramePace::kDeepest, "and no more than kDeepest");
  check(FramePace::most(1000000000ull / 50) == 0, "at 50 Hz none: a second refresh ends past the two sixtieths");
  check(FramePace::most(1000000000ull / 30) == 0, "nor at 30 Hz, where the refresh asked for is all of them");
  check(FramePace::most(1000000000ull / 24) == 0, "nor on a slower screen");
  check(FramePace::most(0) == 0, "no period, no pace");

  {
    FramePace pace;
    check(!pace.not_before(1, 50 * kMs, 40 * kMs, kLead, 0), "no period, no timing");
    check(!pace.not_before(2, 50 * kMs, 40 * kMs, 0, k60), "no latch lead, no timing");
    check(!pace.not_before(3, 0, 40 * kMs, kLead, k60), "untimed swap stays untimed");
    check(!pace.budget_ns(), "no device constant before the first sample");
  }
  for (const auto p : {k60, k120}) {
    Stream s(p);
    const auto first = s.issue();
    check(first == s.beat + p + kLead - p / 4, "quarter-period tolerance");
    for (int i = 0; i < 40; ++i) s.frame(p / 2, p / 16);
    check(!s.pace.later() && s.pace.budget_ns() == p / 16, "light delivery learns real transit");
    s.frame(p / 2, p, 1);
    check(!s.pace.later() && s.pace.budget_ns() == p / 16, "one stall cannot raise budget or depth");
    for (int i = 0; i < 8; ++i) s.frame(p / 2, p / 16);
    s.frame(p / 2, p / 16, 1);
    s.frame(p / 2, p / 16, 1);
    check(!s.pace.later(), "two misses are not enough");
    s.frame(p / 2, p / 16, 1);
    check(s.pace.later() == 1, "three late presentations add one refresh");
    for (int i = 0; i < 32; ++i) s.frame(p / 16, p / 16);
    check(s.pace.later() == 1, "borderline earlier deadlines retain the step");
    for (int i = 0; i < 15; ++i) s.frame(p / 2, p / 16);
    check(s.pace.later() == 1, "do not drop a step prematurely");
    s.frame(p / 2, p / 16);
    check(s.pace.later() == 1, "back-to-back beats wait for a non-colliding gap to step down");
    s.beat += p;  // next frame's asked advances by 2*p: zero desiredPresentTime collision
    s.frame(p / 2, p / 16);
    check(!s.pace.later(), "16 safe frames recover cleanly on the next 2-refresh beat gap");
    // Under latch-unsignaled, a GPU acquire fence that finishes after SF latch
    // still hits glass on time without triggering phantom step-ups.
    for (int i = 0; i < 40; ++i) s.frame(p / 4, p / 3);
    check(s.pace.budget_ns() == p / 3 && !s.pace.later(),
          "latch-unsignaled on-time GPU work after latch does not phantom step-up");
    // A high P90 transit budget predicts misses when a later send pushes send + budget past target.
    for (int i = 0; i < 6; ++i) s.frame(p / 2, p / 2 + kLead - p / 16);
    check(s.pace.budget_ns() == p / 2 + kLead - p / 16 && !s.pace.later(),
          "high on-time transit populates budget without false misses");
    for (int i = 0; i < 6; ++i) s.frame(p / 8, p / 16);
    check(s.pace.later() == 1, "later send with high transit budget predicts miss past target");
    for (int i = 0; i < 6; ++i) s.frame(3 * p / 4, p / 4);
    s.beat += 4 * p;
    s.issue();
    check(!s.pace.later(), "ample headroom permits recovery at a pause");
    for (int i = 0; i < 40; ++i) s.frame(p / 2, p / 16, 0, false);
    check(!s.pace.budget_ns(), "old host replies never masquerade as transit");
    for (int i = 0; i < 3; ++i) s.frame(p / 2, p / 16, 1, false);
    check(s.pace.later() == 1, "old host still reports late presentations");
    for (int i = 0; i < 18; ++i) s.frame(p / 2, p / 16, 0, false);
    s.beat += p;
    s.frame(p / 2, p / 16, 0, false);
    check(!s.pace.later(), "old host can recover with repeated early replies");
    for (int i = 0; i < 40; ++i) s.frame(p / 4, p / 8, 1);
    check(s.pace.later() == FramePace::most(p), "a sustained overload respects the cap");
    s.beat += 150 * p;
    s.issue();
    check(!s.pace.later() && !s.pace.budget_ns(), "a long idle expires the estimate and tier");
  }
  {
    Stream s(k120);
    for (int i = 0; i < 12; ++i) s.frame(k120 / 4, k120 / 8, 1);
    check(s.pace.later() == 3, "120 Hz reaches three steps under persistent misses");
    // The first on-time frame shares the last late frame's presentation.
    s.frame(k120 / 2, k120 / 8);
    for (int i = 0; i < 15; ++i) s.frame(k120 / 2, k120 / 8);
    s.beat += k120;
    s.frame(k120 / 2, k120 / 8);
    check(s.pace.later() == 3, "a repeated glass timestamp cannot count toward recovery");
    s.beat += k120;
    s.frame(k120 / 2, k120 / 8);
    check(s.pace.later() == 2, "recover one step per window without colliding desiredPresentTime");
    s.period = k60;
    s.issue();
    check(!s.pace.budget_ns() && !s.pace.later(), "rate switch discards old samples");
    s.pace.shown(s.swap - 1, s.beat + k60, kLead, kMs);
    check(!s.pace.budget_ns(), "stale rate feedback cannot retrain");
  }
  {
    Stream s(k60);
    const uint64_t glass = s.issue() + k60 / 4;
    s.pace.shown(s.swap + 1, glass, kLead, kMs);
    check(!s.pace.budget_ns(), "unknown swap ignored");
    s.pace.shown(s.swap, glass, kLead, kMs);
    s.pace.shown(s.swap, glass + k60, kLead, 2 * kMs);
    check(s.pace.budget_ns() == kMs, "duplicate feedback ignored");
    s.issue();
    s.pace.shown(s.swap, glass + k60, kMs, kLead);
    check(s.pace.budget_ns() == kMs, "invalid timing order ignored");
    for (int i = 0; i < 3; ++i) {
      const auto target = s.issue() + k60 / 4;
      s.pace.shown(s.swap, target, kLead + 3 * kMs, kMs, true, -int64_t(kMs) - 1);
    }
    check(s.pace.later() == 1, "timeline deadlines also report sustained pressure");
  }
  {
    Stream s(k120);
    // Queue six frames before any feedback comes back. The last three
    // still target the old depth when the first three trigger a step.
    uint64_t targets[6];
    for (auto& t : targets) t = s.issue() + k120 / 4;
    for (unsigned i = 0; i < 6; ++i)
      s.pace.shown(i + 1, targets[i], kLead + k120 / 2, k120 / 8, true, -int64_t(k120 / 8) - 1);
    check(s.pace.later() == 1, "in-flight feedback cannot force a second step");
    s.beat += 4 * k120;
    s.issue();
    check(s.pace.later() == 1, "a pause alone does not prove there is headroom");
  }
  {
    Stream s(k60);
    for (int i = 0; i < 9; ++i) {
      const auto glass = s.issue() + k60 / 4;
      s.pace.shown(s.swap, glass, kLead + k60 / 2, k60 / 8, true,
                   i % 4 ? int64_t(kMs) : -int64_t(k60 / 8) - 1);
    }
    check(!s.pace.later(), "misses outside the last six frames expire");
    const auto glass = s.issue() + k60 / 4;
    s.pace.shown(s.swap, glass, kLead + k60 / 2, k60 / 8, true, -int64_t(k60 / 8) - 1);
    check(s.pace.later() == 1, "three nonconsecutive misses in six frames raise depth");
  }
  {
    Stream s(1000000000ull / 30);
    for (int i = 0; i < 50; ++i) s.frame(kMs, 2 * kMs, 1);
    check(s.pace.later() == 0, "a slow screen never adds delay");
  }
  {
    // Non-latch-unsignaled (CLIENT composition) display: GPU finishes after SF
    // latch and causes real late frames. FramePace learns gpu_lead at step-up
    // and holds the step instead of oscillating.
    Stream s(k120);
    for (int i = 0; i < 8; ++i) s.frame(k120 / 2, 2 * kMs);
    check(!s.pace.later() && !s.pace.gpu_lead_ns(), "on-time frames keep gpu_lead at zero");
    // Single freak miss does not poison gpu_lead.
    s.frame(k120 / 2, 7 * kMs, 1);
    check(!s.pace.later() && !s.pace.gpu_lead_ns(), "single late frame does not raise gpu_lead");
    for (int i = 0; i < 8; ++i) s.frame(k120 / 2, 2 * kMs);
    // Sustained CLIENT-composited misses (GPU finishes ~7 ms before glass, after 10 ms latch).
    for (int i = 0; i < 3; ++i) s.frame(k120 / 2, 7 * kMs, 1);
    check(s.pace.later() == 1 && s.pace.gpu_lead_ns() >= 7 * kMs,
          "sustained GPU-window misses learn gpu_lead at step-up");
    // At later=1, frames that barely beat latch on the extra refresh must not step down.
    for (int i = 0; i < 32; ++i) s.frame(k120 / 2, 7 * kMs);
    check(s.pace.later() == 1, "learned gpu_lead prevents CLIENT-composition oscillation");
    // An on-time frame finishing closer to glass tightens gpu_lead back down.
    s.frame(k120 / 8, 16 * kMs);
    check(s.pace.gpu_lead_ns() <= 4 * kMs, "on-time close-to-glass frame lowers gpu_lead");
  }
  {
    // Non-latch-unsignaled (CLIENT) display where GPU finishes only 1 ms before
    // glass at later=0: initial step-up learns >= 1 ms, then later=1 misses
    // ~9.3 ms before glass (still past 10 ms latch) and learns ~kLead via max,
    // holding later=2 without oscillating.
    Stream s(k120);
    for (int i = 0; i < 8; ++i) s.frame(k120 / 2, 2 * kMs);
    const uint64_t near_glass = k120 / 2 + kLead - kMs;
    for (int i = 0; i < 3; ++i) s.frame(k120 / 2, near_glass, 1);
    check(s.pace.later() == 1 && s.pace.gpu_lead_ns() > kMs,
          "near-glass CLIENT misses step up and record initial lower bound");
    // Same transit at later=1 now finishes ~9.3 ms before glass, still after 10 ms latch.
    for (int i = 0; i < 3; ++i) s.frame(k120 / 2, near_glass, 1);
    check(s.pace.later() == 2 && s.pace.gpu_lead_ns() == kLead,
          "subsequent CLIENT misses raise gpu_lead to kLead via max");
    for (int i = 0; i < 32; ++i) s.frame(k120 / 2, near_glass);
    s.beat += k120;
    s.frame(k120 / 2, near_glass);
    check(s.pace.later() == 2, "learned kLead prevents CLIENT oscillation even across a beat gap");
  }
  {
    // Cold-start CLIENT stream: first three frames miss before P90 warms up (count_ < 4).
    // gpu_lead must still be learned at step-up so later safe frames do not drop back to 0.
    Stream s(k120);
    for (int i = 0; i < 3; ++i) s.frame(k120 / 2, 7 * kMs, 1);
    check(s.pace.later() == 1 && s.pace.gpu_lead_ns() >= 7 * kMs,
          "cold-start CLIENT misses learn gpu_lead before P90 warms up");
    for (int i = 0; i < 32; ++i) s.frame(k120 / 2, 7 * kMs);
    s.beat += k120;
    s.frame(k120 / 2, 7 * kMs);
    check(s.pace.later() == 1, "cold-start learned gpu_lead holds depth across a beat gap");
  }
  {
    // An isolated GPU-window miss that expires from the six-frame vote window
    // must not inflate gpu_lead during a later CPU-driven step-up.
    Stream s(k120);
    for (int i = 0; i < 8; ++i) s.frame(k120 / 2, 2 * kMs);
    s.frame(k120 / 2, 7 * kMs, 1);   // accepted vote 1: GPU-window miss
    s.beat += k120;                  // advance past late glass so vote 2 is accepted
    s.frame(k120 / 2, 2 * kMs);      // accepted vote 2: on time
    s.frame(k120 / 2, 2 * kMs);      // accepted vote 3: on time
    s.frame(k120 / 2, 2 * kMs);      // accepted vote 4: on time
    s.frame(k120 / 2, 2 * kMs, 1);   // accepted vote 5: non-GPU miss (GPU ready before latch)
    s.beat += k120;                  // advance past late glass so vote 6 is accepted
    s.frame(k120 / 2, 2 * kMs);      // accepted vote 6: on time
    s.frame(k120 / 2, 2 * kMs, 1);   // accepted vote 7: expires vote 1
    s.frame(k120 / 2, 2 * kMs, 1);   // accepted vote 8: 3 misses in window {5,7,8}, none GPU-window
    check(s.pace.later() == 1 && !s.pace.gpu_lead_ns(),
          "expired GPU-window miss does not inflate gpu_lead on later step-up");
  }
  {
    // An unreported (glass == 0) swap leaves last_ behind by a refresh, so the
    // following cascaded miss must not bypass the cascade filter and inflate gpu_lead.
    Stream s(k120);
    for (int i = 0; i < 8; ++i) s.frame(k120 / 2, 2 * kMs);
    s.frame(k120 / 2, 18 * kMs, 1);  // miss 1: GPU finished past target (not GPU-window)
    s.issue();                       // swap with missing / glass == 0 feedback
    s.pace.shown(s.swap, 0, 0, 0);
    s.frame(k120 / 2, 7 * kMs, 1);   // miss 2: cascaded behind unreported swap, GPU inside window
    s.frame(k120 / 2, 2 * kMs, 1);   // miss 3: triggers step-up
    check(s.pace.later() == 1 && !s.pace.gpu_lead_ns(),
          "unreported swap before a cascaded miss does not inflate gpu_lead");
  }
  {
    // A miss sent only ~1 ms before SurfaceFlinger's latch can miss latch due to
    // socket/Binder IPC jitter rather than GPU readiness, so it must not inflate gpu_lead.
    Stream s(k120);
    for (int i = 0; i < 8; ++i) s.frame(k120 / 2, 2 * kMs);
    for (int i = 0; i < 3; ++i) s.frame(kMs, 5 * kMs, 1);
    check(s.pace.later() == 1 && !s.pace.gpu_lead_ns(),
          "near-latch CPU/IPC miss does not inflate gpu_lead");
  }
  {
    // 120 Hz direct-AHB (latch-unsignaled) stream like Twitter/X: 10 ms latch lead,
    // 11 ms GPU transit, CPU submits 2.5 ms after SwapEnd. Keep transit < age on
    // every frame so samples populate budget_, verify back-to-back beats hold depth
    // without colliding desiredPresentTime, and verify recovery on a 2-refresh beat gap.
    FramePace pace;
    uint64_t beat = 1000000000ull;
    uint32_t swap = 0;
    auto push = [&](uint64_t transit, unsigned late) {
      beat += k120;
      const uint64_t asked = beat + 14500000ull;
      const uint64_t target = pace.not_before(++swap, asked, beat, kLead, k120) + k120 / 4;
      const uint64_t sent = beat + 2500000ull;
      const uint64_t glass = target + late * k120;
      pace.returned(swap, sent + 200000ull);
      pace.shown(swap, glass, glass - sent, transit);
    };
    for (int i = 0; i < 6; ++i) push(11 * kMs, 0);
    check(pace.budget_ns() == 11 * kMs && !pace.later(),
          "120 Hz latch-unsignaled 11 ms GPU transit stays sampled without phantom step-up");
    for (int i = 0; i < 6; ++i) push(20 * kMs, 1);  // transient heavy GPU burst raises depth to 2
    check(pace.later() == 2 && pace.budget_ns() == 20 * kMs,
          "heavy 20 ms 120 Hz GPU burst enters budget and raises depth");
    for (int i = 0; i < 48; ++i) push(11 * kMs, 0);
    check(pace.budget_ns() == 11 * kMs && pace.later() == 2,
          "back-to-back 120 Hz beats hold depth until a non-colliding gap");
    beat += k120;  // 2-refresh beat gap allows collision-free step-down
    push(11 * kMs, 0);
    check(pace.later() == 1, "120 Hz latch-unsignaled stream recovers back to kept=1");
  }
  {
    // 120 Hz latch-unsignaled stream with --adaptive-phase (Android timeline slack):
    // Choreographer deadline is 12 ms before glass (2 ms earlier than latch). GPU
    // readiness finishes after deadline/latch (raw slack < 0) while CPU send beats
    // deadline (due - sent > 0) and frames hit glass on time.
    FramePace pace;
    uint64_t beat = 1000000000ull;
    uint32_t swap = 0;
    constexpr uint64_t kDueLead = 12 * kMs;
    auto push = [&](uint64_t send_delay, uint64_t transit, unsigned late) {
      beat += k120;
      const uint64_t asked = beat + 15 * kMs;
      const uint64_t target = pace.not_before(++swap, asked, beat, kLead, k120) + k120 / 4;
      const uint64_t sent = beat + send_delay;
      const uint64_t glass = target + late * k120;
      const uint64_t ready = sent + transit;
      const int64_t due = int64_t(target - kDueLead);
      int64_t slack = due - int64_t(ready);
      if (late && slack > 0) slack = 0;
      pace.returned(swap, sent + 200000ull);
      pace.shown(swap, glass, glass - sent, transit, true, slack);
    };
    for (int i = 0; i < 8; ++i) push(2 * kMs, 11 * kMs, 0);
    check(!pace.later(), "adaptive-phase latch-unsignaled GPU after deadline does not phantom step-up");
    for (int i = 0; i < 6; ++i) push(2 * kMs, 20 * kMs, 1);
    check(pace.later() == 2, "adaptive-phase heavy GPU burst still steps up");
    for (int i = 0; i < 48; ++i) push(2 * kMs, 11 * kMs, 0);
    beat += k120;
    push(2 * kMs, 11 * kMs, 0);
    check(pace.later() == 1, "adaptive-phase latch-unsignaled stream recovers despite low raw slack");
  }
  {
    // Isolated --adaptive-phase CPU deadline check: light 2 ms GPU transit leaves
    // plenty of cpu_room and gpu_room, so only eff_slack < 0 (send past Android's
    // earlier 12 ms deadline) can step depth up; unsampled raw slack < 0 also fires.
    FramePace pace;
    uint64_t beat = 1000000000ull;
    uint32_t swap = 0;
    constexpr uint64_t kDueLead = 12 * kMs;
    auto push = [&](uint64_t send_delay, uint64_t transit) {
      beat += k120;
      const uint64_t asked = beat + 15 * kMs;
      const uint64_t target = pace.not_before(++swap, asked, beat, kLead, k120) + k120 / 4;
      const uint64_t sent = beat + send_delay;
      const int64_t slack = int64_t(target - kDueLead) - int64_t(sent + transit);
      pace.returned(swap, sent + 200000ull);
      pace.shown(swap, target, transit ? target - sent : 0, transit, true, slack);
    };
    for (int i = 0; i < 8; ++i) push(2 * kMs, 2 * kMs);
    check(!pace.later(), "light adaptive-phase stream stays at kept=0");
    // send_delay=3.5 ms -> target-sent=11.5 ms: cpu_room=+1.5 ms, gpu_room=+9.5 ms, eff_slack=-0.5 ms.
    for (int i = 0; i < 3; ++i) push(3500000ull, 2 * kMs);
    check(pace.later() == 1, "adaptive-phase CPU send missing Android deadline steps up in isolation");
    // Unsampled (transit=0) negative raw slack also steps up.
    for (int i = 0; i < 3; ++i) push(13 * kMs, 0);
    check(pace.later() == 2, "adaptive-phase unsampled raw slack fallback still steps up");
  }
  {
    // Non-latch-unsignaled (CLIENT) stream with --adaptive-phase: late frames learn
    // gpu_lead and hold depth across a gap even when eff_slack has ample headroom.
    Stream s(k120);
    constexpr uint64_t kDueLead = 12 * kMs;
    auto push = [&](uint64_t transit, unsigned late) {
      const uint64_t target = s.issue() + k120 / 4;
      const uint64_t sent = s.beat + k120 / 2;
      const uint64_t glass = target + late * k120;
      int64_t slack = int64_t(target - kDueLead) - int64_t(sent + transit);
      if (late && slack > 0) slack = 0;
      s.pace.returned(s.swap, sent + transit);
      s.pace.shown(s.swap, glass, glass - sent, transit, true, slack);
    };
    for (int i = 0; i < 8; ++i) push(2 * kMs, 0);
    for (int i = 0; i < 3; ++i) push(7 * kMs, 1);
    check(s.pace.later() == 1 && s.pace.gpu_lead_ns() >= 7 * kMs,
          "adaptive-phase CLIENT stream learns gpu_lead from late frames");
    for (int i = 0; i < 32; ++i) push(7 * kMs, 0);
    s.beat += k120;
    push(7 * kMs, 0);
    check(s.pace.later() == 1, "adaptive-phase CLIENT stream holds depth across a beat gap");
  }

  // Closed loop: if only W of lead is needed, the spare time is L-W.
  for (uint64_t period : {k60, k120}) {
    idroid::FramePhase phase;
    const uint64_t measured = period * 9 / 10;
    uint64_t now = 1000000000;
    auto frame = [&](int64_t needed, bool valid = true) {
      now += period;
      const int64_t slack = int64_t(phase.lead(measured)) - needed;
      phase.observe(now, period, measured, slack, valid);
    };
    for (int i = 0; i < 31; ++i) frame(period / 5);
    check(phase.lead(measured) == measured, "phase waits for a full window");
    frame(period / 5);
    check(phase.lead(measured) == measured - period / 12, "first phase step is bounded");
    for (int i = 0; i < 80; ++i) frame(period / 5);
    const uint64_t steady = phase.lead(measured);
    check(steady >= period / 4 && steady <= period / 2, "slack moves the beat later with a margin");
    for (uint64_t stamp : {now, now - period}) {
      auto copy = phase;
      copy.observe(stamp, period, measured, 0, true);
      check(copy.lead(measured) == steady, "duplicate or stale feedback keeps the learned phase");
    }
    frame(period);
    for (int i = 0; i < 40; ++i) frame(period / 5);
    check(phase.lead(measured) == steady, "one spike cannot hold the phase back");
    now += period * 10;
    frame(period / 5);
    check(phase.lead(measured) == steady, "a short idle retains the learned phase");
    for (int i = 0; i < 64; ++i) frame(i % 2 ? period / 3 : period / 12);
    check(phase.lead(measured) > steady, "jitter adds headroom");
    for (int i = 0; i < 64; ++i) frame(period * 4 / 5);
    check(phase.lead(measured) >= period * 4 / 5 && phase.lead(measured) <= measured,
          "a sustained heavier load increases lead up to the measured ceiling");
    for (int i = 0; i < 80; ++i) frame(period / 5);
    for (int i = 0; i < 32; ++i) frame(0, false);
    check(phase.lead(measured) == measured, "missing or mismatched timelines restore the measured lead");
    for (int i = 0; i < 80; ++i) frame(period / 5);
    phase.observe(now + period, period / 2, measured / 2, 0, true);
    check(phase.lead(measured / 2) == measured / 2, "refresh change discards the old phase");
  }

  printf("%s\n", failures ? "FAILED" : "done");
  return failures ? 1 : 0;
}
