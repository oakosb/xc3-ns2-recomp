// SPDX-License-Identifier: GPL-3.0-or-later
// Scheduling for the audio renderer's two threads (the DSP thread and the thread that paces it). Not in the Ryujinx port. The renderer has
// to deliver a 5 ms frame every 5 ms while the game's render and loading threads keep every core busy; a frame that comes late is a click
// on the sound card. The threads join the multimedia class scheduling task "Pro Audio" (os::mm_thread_boost: on Windows the Multimedia
// Class Scheduler Service, the way for an audio thread to get the CPU on time; a real-time scheduling policy where the host has one), and
// on Windows the system timer runs at 1 ms while the renderer is up, so the pacing sleeps are not rounded up to 15 ms.
#pragma once
#include <atomic>

#include "nxrt/os.h"

namespace nxrt::audren {

// Call at the top of an audio thread. The registration is kept for the life of the thread (the host drops it when the thread ends).
inline void BoostAudioThread() {
    os::mm_thread_boost("Pro Audio");
}

// Raises the calling thread's priority for the lifetime of the object and restores it afterwards. Used by the thread that updates the
// renderer while it holds the renderer's lock (a stand-in for priority inheritance).
class ScopedAudioLockBoost {
  public:
    ScopedAudioLockBoost() {
        const int old = os::get_thread_priority();
        if (old < 2) {   // below THREAD_PRIORITY_HIGHEST
            _old = old;
            _changed = os::set_thread_priority(2);
        }
    }
    ~ScopedAudioLockBoost() {
        if (_changed) {
            os::set_thread_priority(_old);
        }
    }
    ScopedAudioLockBoost(const ScopedAudioLockBoost&) = delete;
    ScopedAudioLockBoost& operator=(const ScopedAudioLockBoost&) = delete;

  private:
    int _old = 0;
    bool _changed = false;
};

// Holds the 1 ms timer resolution for as long as any renderer runs (reference counted). The boost of os::mm_thread_boost covers the
// timer resolution on Windows, so this only counts the renderers.
class TimerResolutionScope {
  public:
    static void Acquire() {
        _count.fetch_add(1);
    }
    static void Release() {
        _count.fetch_sub(1);
    }

  private:
    static inline std::atomic<int> _count{0};
};

}  // namespace nxrt::audren
