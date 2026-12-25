// host_platform.h — Host-side things: file I/O, time, threads,
// window + audio device output.

#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

namespace gbarecomp {

// Read an entire file into memory. Returns empty vector + sets `error`
// on failure. Used for ROM and BIOS loading.
std::vector<unsigned char> read_file(const std::string& path,
                                     std::string* error = nullptr);

// ── FramePacer ─────────────────────────────────────────────────────
// Wall-clock frame limiter. Emulation speed must be governed by the
// GBA's real frame rate (59.7275 Hz), NOT by the host monitor's refresh
// rate — relying on SDL's PRESENTVSYNC made the game run at monitor
// speed (e.g. 2.75x on a 164 Hz panel; see MinishCapRecomp MC-HP-004).
//
// Maintains a monotonic deadline advanced by exactly one GBA frame
// period each call. wait() blocks until that deadline using a hybrid
// sleep-then-spin (Windows' default ~15.6 ms timer granularity is too
// coarse for a 16.74 ms target, so the pacer raises timer resolution to
// 1 ms for its lifetime and spins the final sub-ms). If the host falls
// more than a frame behind, the deadline resyncs to now rather than
// trying to catch up (no death spiral).
class FramePacer {
public:
    // GBA: 16'777'216 Hz / 280'896 cycles-per-frame = 59.7275 Hz.
    static constexpr double kGbaFrameHz = 16777216.0 / 280896.0;

    explicit FramePacer(double target_hz = kGbaFrameHz);
    ~FramePacer();

    FramePacer(const FramePacer&) = delete;
    FramePacer& operator=(const FramePacer&) = delete;

    // Block until the next frame's deadline. Call once per presented
    // frame.
    void wait_for_next_frame();

    // Realign the deadline to "now". Call after any non-real-time jump
    // (startup, a restart) so the pacer doesn't try to catch up.
    void reset();

    // Display-locked pacing ("Movimento suave", runtime.cpp SmoothPacing): a
    // deliberate, gated exception to the rule above. Only while VSync is on
    // and the display runs at ~60 Hz (never 2.75x on a fast panel) the period
    // becomes the measured refresh period and a phase loop nudges the next
    // deadline so each present lands a few ms before a vblank. While locked
    // the late-wake rebase is off (the phase loop owns the phase).
    void set_period_hz(double hz);
    double period_hz() const;
    void set_locked(bool on) { locked_ = on; }
    bool locked() const { return locked_; }
    // A host over its budget (host_load.h): lost time is made up for by the
    // frames that are not drawn, so a late frame keeps the next deadline
    // unless it is four frames behind.
    void set_catch_up(bool on) { catch_up_ = on; }
    // How far the next deadline is past (negative: still ahead).
    std::chrono::nanoseconds behind() const { return clock::now() - next_; }
    std::chrono::nanoseconds period() const { return period_; }
    // Moves the next deadline by `d` (positive: later).
    void nudge(std::chrono::nanoseconds d) { next_ += d; }

private:
    using clock = std::chrono::steady_clock;
    std::chrono::nanoseconds period_{};
    clock::time_point next_{};
    bool locked_ = false;
    bool catch_up_ = false;
    bool raised_timer_res_ = false;
    // HP-002: Windows high-resolution waitable timer (HANDLE, void* here to
    // keep windows.h out of this header). sleep_until quantizes to the 64 Hz
    // system tick under load; the phase drift between that grid and the
    // 16.742 ms frame period produced a measured 234 ms beat of 20-24 ms
    // oversleeps (52/75 late frames in the frame-phase ring). The hi-res
    // timer waits on the exact deadline instead; null = pre-1803 fallback
    // to the old hybrid sleep.
    void* wait_timer_ = nullptr;
};

}  // namespace gbarecomp
