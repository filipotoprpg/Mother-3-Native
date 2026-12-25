// host_load.h: what the windowed loop does when the host cannot finish every
// frame in time (a weak PC).
//
// Without it a frame that costs more than its 16.7 ms simply takes longer, so
// the whole game (and its music) runs in slow motion. HostLoad notices a host
// that is over budget most of the time, and only then lets the runtime leave
// out the drawing (composition + present) of single frames: guest code, sound
// and input still run for every frame, so the game keeps its speed and only
// pictures are lost, no more than needed. A host that keeps up, and a single
// hitch on one that does, never enter this mode: nothing changes for them.
//
// SlowHost (GBARECOMP_SLOW_HOST=N, tests only) makes this thread behave like
// one on a CPU N times slower: it burns N-1 times the CPU time each part of
// the frame really used.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace gbarecomp {

class HostLoad {
public:
    using clock = std::chrono::steady_clock;

    // GBARECOMP_AUTO_SKIP=0 turns it off.
    HostLoad() {
        const char* e = std::getenv("GBARECOMP_AUTO_SKIP");
        enabled_ = !(e && e[0] == '0' && e[1] == '\0');
    }

    bool active() const { return active_; }

    // Once per emulated frame, before the pacer waits. `last`: the previous
    // frame from end to end, its wait included (its real length). `work`: this
    // frame so far; `waited`: the part of it spent blocked on the display.
    // `behind`: how far its deadline is past (negative: still ahead). Returns
    // true when the next frame should not be drawn. `changed` is set when the
    // mode was entered or left.
    //
    // Entered only when the game loses speed (32 frames together longer than
    // they should be) and drawing less can help: either this thread is busy
    // nearly all the time, or the loss goes on window after window (a graphics
    // card or a refresh rate too slow for the game). A missed refresh, one
    // long hitch or the pacer moving its phase is neither.
    bool frame(std::chrono::nanoseconds last, std::chrono::nanoseconds work,
               std::chrono::nanoseconds waited, std::chrono::nanoseconds behind,
               std::chrono::nanoseconds period, bool* changed) {
        *changed = false;
        if (!enabled_) return false;
        if (!active_) {
            length_ += std::min(last, 2 * period);      // (a hitch counts once)
            busy_ += std::min(work - waited, 2 * period);
            if (++seen_ < kWindow) return false;
            const auto budget = period * kWindow;
            lost_pct_ = 100.0 * static_cast<double>(length_.count()) / static_cast<double>(budget.count()) - 100.0;
            busy_pct_ = 100.0 * static_cast<double>(busy_.count()) / static_cast<double>(budget.count());
            length_ = busy_ = {};
            seen_ = 0;
            lossy_ = lost_pct_ >= 3.0 ? lossy_ + 1 : 0;
            if (!(lost_pct_ >= 1.0 && busy_pct_ >= 80.0) && lossy_ < kLossyWindows) return false;
            reset();
            active_ = true;
            calm_ = 0;
            *changed = true;
            return true;
        }
        // Half a frame behind: the next one without its picture. Never more
        // than kMaxRun in a row, so the picture always moves.
        const bool late = behind > period / 2;
        calm_ = late ? 0 : calm_ + 1;
        if (calm_ >= kLeaveCalm) {
            reset();
            active_ = false;
            *changed = true;
            return false;
        }
        if (late && run_ < kMaxRun) {
            ++run_;
            return true;
        }
        run_ = 0;
        return false;
    }

    // The window that made it enter, for the log.
    double lost_percent() const { return lost_pct_; }
    double busy_percent() const { return busy_pct_; }

    // After a pause, a state load or a menu: the past says nothing.
    void reset() {
        run_ = 0;
        seen_ = 0;
        lossy_ = 0;
        length_ = busy_ = {};
    }

private:
    static constexpr int kWindow = 32;
    static constexpr int kLossyWindows = 6;   // about three seconds of losing speed
    static constexpr int kLeaveCalm = 600;    // frames with nothing to leave out, in a row (10 s)
    static constexpr int kMaxRun = 3;

    bool enabled_ = true;
    bool active_ = false;
    std::chrono::nanoseconds length_{};   // of this window's frames
    std::chrono::nanoseconds busy_{};     // of it, not waiting
    double lost_pct_ = 0.0, busy_pct_ = 0.0;
    int seen_ = 0;
    int lossy_ = 0;
    int calm_ = 0;
    int run_ = 0;
};

class SlowHost {
public:
    SlowHost() {
        const char* e = std::getenv("GBARECOMP_SLOW_HOST");
        factor_ = e && *e ? std::atof(e) : 1.0;
        if (!(factor_ > 1.0) || factor_ > 100.0) factor_ = 1.0;
    }
    bool on() const { return factor_ > 1.0; }
    // Start of a stretch of work.
    void begin() { if (on()) from_ = cpu_now(); }
    // End of it: burn the extra time, then start the next stretch.
    void end() {
        if (!on()) return;
        const std::uint64_t extra =
            static_cast<std::uint64_t>(static_cast<double>(cpu_now() - from_) * (factor_ - 1.0));
        const std::uint64_t start = cpu_now();
        while (cpu_now() - start < extra) {}
        from_ = cpu_now();
    }

private:
    // CPU time of this thread only (waiting for a VSync costs nothing on a
    // slow CPU either).
    static std::uint64_t cpu_now() {
#if defined(_WIN32)
        ULONG64 c = 0;
        QueryThreadCycleTime(GetCurrentThread(), &c);
        return c;
#else
        return static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
#endif
    }
    double factor_ = 1.0;
    std::uint64_t from_ = 0;
};

}  // namespace gbarecomp
