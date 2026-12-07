// Portable, allocation-free clock arithmetic shared by FrameLock and its host-side tests.
// Everything the Windows DLL uses to decide WHICH timestamp a game sees lives here, so the
// portable tests exercise the production decision logic instead of a separate model.
#pragma once
#include <cstdint>
#include <limits>

namespace flclock {

// Computes floor(a * b / c) without forming the potentially overflowing a*b product.
// Inputs and result are non-negative; c must be positive. This form keeps the remainder
// below c and is safe for FrameLock's bounded FPS numerator.
inline bool MulDivFloor(int64_t a, int64_t b, int64_t c, int64_t& out) noexcept {
    if (a < 0 || b < 0 || c <= 0) return false;
    const uint64_t A = static_cast<uint64_t>(a);
    const uint64_t B = static_cast<uint64_t>(b);
    const uint64_t C = static_cast<uint64_t>(c);
    const uint64_t bWhole = B / C;
    const uint64_t bRem = B % C;
    const uint64_t limit = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());

    if (bWhole && A > limit / bWhole) return false;
    const uint64_t whole = A * bWhole;

    // Compute floor(A*bRem/C) with a bitwise long division. Since bRem < C and
    // the bitwise remainder remains below C, intermediate values stay bounded.
    uint64_t quotient = 0;
    uint64_t remainder = 0;
    for (int bit = 63; bit >= 0; --bit) {
        if (remainder > (limit - bRem) / 2) return false;
        const uint64_t v = remainder * 2 + ((A >> bit) & 1u ? bRem : 0u);
        const uint64_t digit = v / C;
        remainder = v % C;
        if (quotient > (limit - digit) / 2) return false;
        quotient = quotient * 2 + digit;
    }

    if (whole > limit - quotient) return false;
    out = static_cast<int64_t>(whole + quotient);
    return true;
}

inline bool FrameTicks(int64_t frame, int64_t qpcFrequency,
                       int64_t fpsNumerator, int64_t fpsDenominator,
                       int64_t& out) noexcept {
    if (frame < 0 || qpcFrequency <= 0 || fpsNumerator <= 0 ||
        fpsDenominator <= 0) return false;
    if (qpcFrequency > (std::numeric_limits<int64_t>::max)() / fpsDenominator)
        return false;
    const int64_t scale = qpcFrequency * fpsDenominator;
    return MulDivFloor(frame, scale, fpsNumerator, out);
}

// One locked simulation step. During step n every clock read returns exactly base = B(n).
// Two explicit exceptions exist, and both are bounded so time never goes backwards and the
// next step (which starts at B(n+1)) never repeats or skips a boundary:
//  * boundaryReleased (review7, AUTO clock policy only): the game demonstrably waits on its
//    own clock (frame limiter / Sleep loop) longer than the adaptive hold. Reads then return
//    B(n+1) = base + step, i.e. the NEXT boundary, never anything beyond it.
//  * released: an explicit user stop. The unrecorded in-flight step is discarded and time
//    runs from B(n+1) so a blocked game can return to Present and the take can end.
struct StepState {
    int64_t base = 0;
    int64_t step = 0;
    int64_t anchor = 0;          // real QPC when this step began (end of the previous Present)
    bool released = false;       // user stop
    int64_t releaseAt = 0;
    bool boundaryReleased = false;   // AUTO policy: game is waiting on the clock
    int64_t boundaryReleaseAt = 0;   // real QPC of that release (diagnostic)
};

inline int64_t NextBoundary(const StepState& s) noexcept {
    if (s.base > (std::numeric_limits<int64_t>::max)() - s.step) return (std::numeric_limits<int64_t>::max)();
    return s.base + s.step;
}

inline int64_t Evaluate(const StepState& s, int64_t realQpc) noexcept {
    if (s.released) {
        const int64_t elapsed = realQpc > s.releaseAt ? realQpc - s.releaseAt : 0;
        const int64_t next = NextBoundary(s);
        if (elapsed > (std::numeric_limits<int64_t>::max)() - next) return (std::numeric_limits<int64_t>::max)();
        return next + elapsed;
    }
    if (s.boundaryReleased) return NextBoundary(s);   // clamped: never beyond B(n+1)
    return s.base;
}

// ------------------------------------------------------------------ wait detection (AUTO policy)
// Per-thread evidence collected by the clock-read and Sleep/yield detours. Reset whenever the
// thread first touches a new step.
struct ThreadWaitObs {
    int64_t step = -1;
    uint32_t reads = 0;          // clock reads on this thread during this step
    uint32_t waits = 0;          // Sleep/SleepEx/NtDelayExecution/yield calls that followed a clock read
    int64_t waitStartReal = 0;   // real QPC when the wait pattern was first observed (0 = not yet)
};

constexpr uint32_t kWaitCallsForRelease = 2;      // read -> sleep -> read -> sleep: a time-based wait loop
constexpr uint32_t kSpinReadsForRelease = 4096;   // pure busy-wait loop on the clock
constexpr uint32_t kSpinReadsWaitStart  = 256;    // read count used as the spin-wait start estimate

enum class Policy : int { Auto = 0, Strict = 1 };

inline void ObserveRead(ThreadWaitObs& o, int64_t step, int64_t realNow) noexcept {
    if (o.step != step) { o = ThreadWaitObs{}; o.step = step; }
    if (o.reads < (std::numeric_limits<uint32_t>::max)()) ++o.reads;
    if (o.reads == kSpinReadsWaitStart && o.waitStartReal == 0) o.waitStartReal = realNow;
}
inline void ObserveWait(ThreadWaitObs& o, int64_t step, int64_t realNow) noexcept {
    if (o.step != step || o.reads == 0) return;   // a sleep that is not part of a clock-polling loop
    if (o.waits < (std::numeric_limits<uint32_t>::max)()) ++o.waits;
    if (o.waitStartReal == 0) o.waitStartReal = realNow;
}
inline bool HasWaitEvidence(const ThreadWaitObs& o, int64_t step) noexcept {
    return o.step == step && (o.waits >= kWaitCallsForRelease || o.reads >= kSpinReadsForRelease);
}

// Pure decision: may this clock read release the held boundary of `step`?
// Never in STRICT policy, never while FrameLock itself is capturing/saving/presenting (slow
// GPU or storage must only make the export slower), never before the adaptive hold expired,
// and never without positive evidence that a thread is polling the clock in a wait loop.
inline bool ShouldReleaseBoundary(Policy policy, int64_t holdTicks, const StepState& s, int64_t step,
                                  int64_t realNow, bool frameLockBusy, const ThreadWaitObs& o) noexcept {
    if (policy != Policy::Auto) return false;
    if (s.released || s.boundaryReleased || frameLockBusy) return false;
    if (holdTicks <= 0 || realNow < s.anchor || realNow - s.anchor < holdTicks) return false;
    return HasWaitEvidence(o, step);
}

// Adaptive hold: hold = clamp(3 x median(recent game work time per step), minHold, maxHold).
// Work time is the real time from the start of a step to the next Present (steps that needed
// no release), or to the start of the observed wait loop (steps that needed a release). On weak
// hardware the work time grows and the hold grows with it (up to maxHold), so a slow but busy
// frame is not mistaken for a wait loop.
class HoldTuner {
    static constexpr int kSamples = 31;
    int64_t samples_[kSamples] = {};
    int count_ = 0, next_ = 0;
    int64_t min_ = 0, max_ = 0, initial_ = 0;
public:
    void Reset(int64_t minHold, int64_t maxHold, int64_t initialHold) noexcept {
        count_ = 0; next_ = 0; min_ = minHold; max_ = maxHold < minHold ? minHold : maxHold;
        initial_ = initialHold < min_ ? min_ : (initialHold > max_ ? max_ : initialHold);
    }
    void Add(int64_t workTicks) noexcept {
        if (workTicks < 0) workTicks = 0;
        samples_[next_] = workTicks; next_ = (next_ + 1) % kSamples; if (count_ < kSamples) ++count_;
    }
    int Count() const noexcept { return count_; }
    int64_t Hold() const noexcept {
        if (count_ < 4) return initial_;
        int64_t tmp[kSamples];
        for (int i = 0; i < count_; ++i) tmp[i] = samples_[i];
        for (int i = 1; i < count_; ++i) {            // insertion sort, <= 31 items, allocation-free
            const int64_t v = tmp[i]; int j = i - 1;
            while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; }
            tmp[j + 1] = v;
        }
        const int64_t median = tmp[count_ / 2];
        const int64_t h = median > (std::numeric_limits<int64_t>::max)() / 3 ? (std::numeric_limits<int64_t>::max)() : median * 3;
        return h < min_ ? min_ : (h > max_ ? max_ : h);
    }
};

} // namespace flclock
