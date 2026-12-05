// SPDX-License-Identifier: GPL-3.0-or-later
// SDL3 host sink: an AudioSink that plays the guest's interleaved int16 PCM through SDL3 on the output device chosen by [audio]
// device (the default device unless it names another one). The device sink of the hosts without XAudio2 ([audio] sink = sdl3, and
// "auto" there; make_platform_sink picks it).
// A stream is opened per open(); write() copies the caller's frames into it and SDL's device thread drains it at the device's own
// clock. The stream queue holds at most about kQueueSeconds of audio (the same room XAudio2's 60 buffers give): when it is full,
// write() waits a few milliseconds for room before it drops the rest, so a guest that delivers its frames in batches does not lose
// whole batches (the audout pacing relies on this). The device thread's get callback (SDL_SetAudioStreamGetCallback, the
// counterpart of XAudio2's voice callback) reports an underrun each time the device asks for audio and the queue has none.
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::audio {
namespace {

constexpr double kQueueSeconds = 1.25;     // the queue cap, in seconds of audio (XAudio2: 60 buffers of 1024 frames)
constexpr int kWaitMs = 5;                 // how long write() waits for room in a full queue before it drops frames

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void log_devices(const std::vector<OutputDevice>& devices) {
    if (devices.empty()) NXLOG_I("audio", "sdl3: no audio output devices");
    for (const OutputDevice& d : devices) {
        const std::string id(d.id.begin(), d.id.end());   // the device id is ASCII (an SDL instance id)
        NXLOG_I("audio", "sdl3: output device%s: %s [%s]", d.is_default ? " (default)" : "", d.name.c_str(), id.c_str());
    }
}

class SdlSink final : public AudioSink {
public:
    ~SdlSink() override { close(); }

    bool open(uint32_t sample_rate, uint32_t channels) override;
    void close() override;
    uint32_t write(const int16_t* pcm, uint32_t frames) override;
    uint32_t queued_frames() override;
    bool has_device_clock() const override { return true; }   // the stream queue drains at the device's rate
    const char* name() const override { return "sdl3"; }
    SinkStats stats() override;

private:
    // Opens the device the config asks for; false when there is none.
    bool open_device(const SDL_AudioSpec& format);
    void close_locked();                          // closes the stream and the device; the caller holds mu_
    uint32_t queued_now_locked();                 // frames in the stream, not yet handed to the device
    // The device thread's word that the queue ran dry (it runs under SDL's stream lock and must not call SDL): an underrun
    // each time the device asks for audio the queue does not have (once per dry stretch).
    void note_device_pull(int requested_bytes);
    // The writer's side: the queue marks (peak in frames and buffers, low water mark) and the end of a dry stretch.
    void note_level(uint32_t queued_frames);
    static void SDLCALL get_callback(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount);
    static constexpr uint32_t kStatBufferFrames = 1024;   // the unit of the "queued peak N buffers" stat
    uint32_t capacity_frames() const { return static_cast<uint32_t>(static_cast<double>(rate_) * kQueueSeconds); }

    std::mutex mu_;             // guards stream_ and the counters below
    SDL_AudioStream* stream_ = nullptr;
    SDL_AudioDeviceID device_ = 0;
    bool subsystem_ = false;    // this sink called SDL_InitSubSystem(SDL_INIT_AUDIO)
    uint32_t channels_ = 0;
    uint32_t rate_ = 48000;
    float applied_gain_ = 1.0f;

    std::atomic<uint64_t> frames_written_{0};
    std::atomic<uint64_t> frames_accepted_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<uint64_t> frames_waited_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint32_t> queued_peak_{0};            // in buffers of kStatBufferFrames, for the "queued peak N buffers" stat
    std::atomic<uint64_t> submitted_frames_{0};
    std::atomic<uint32_t> queue_peak_frames_{0};
    std::atomic<uint32_t> queue_low_frames_{0xffffffffu};
    std::atomic<bool> started_{false};
    std::atomic<bool> starved_{false};
};

bool SdlSink::open_device(const SDL_AudioSpec& format) {
    const std::vector<OutputDevice> devices = list_output_devices();
    log_devices(devices);
    const std::string want = config_get_str("audio", "device", "default");
    std::string device_id;
    if (!want.empty() && lower_ascii(want) != "default") {
        for (const OutputDevice& d : devices) {
            const std::string id(d.id.begin(), d.id.end());
            if (id == want) { device_id = id; break; }
        }
        if (device_id.empty()) {
            const std::string needle = lower_ascii(want);
            for (const OutputDevice& d : devices) {
                if (lower_ascii(d.name).find(needle) != std::string::npos) { device_id.assign(d.id.begin(), d.id.end()); break; }
            }
        }
        if (device_id.empty()) NXLOG_W("audio", "sdl3: [audio] device = %s matches no output device; using the default device", want.c_str());
    }
    auto open_at = [&](SDL_AudioDeviceID id) {
        device_ = id;
        stream_ = SDL_OpenAudioDeviceStream(id, &format, nullptr, nullptr);
        if (!stream_) return false;
        SDL_SetAudioStreamGetCallback(stream_, &SdlSink::get_callback, this);
        return SDL_ResumeAudioStreamDevice(stream_);
    };
    if (!device_id.empty()) {
        char* end = nullptr;
        const long parsed = std::strtol(device_id.c_str(), &end, 10);
        if (end && *end == '\0' && parsed > 0 && parsed <= std::numeric_limits<SDL_AudioDeviceID>::max() &&
            !open_at(static_cast<SDL_AudioDeviceID>(parsed))) {
            NXLOG_W("audio", "sdl3: the chosen output device failed (%s); using the default device", SDL_GetError());
        }
    }
    if (!stream_ && !open_at(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK)) {
        NXLOG_W("audio", "sdl3: no audio output device (%s)", SDL_GetError());
        return false;
    }
    return true;
}

bool SdlSink::open(uint32_t sample_rate, uint32_t channels) {
    std::lock_guard<std::mutex> lk(mu_);
    if (channels != 2 && channels != 6) {
        NXLOG_W("audio", "sdl3: %u channels not supported (2 or 6)", channels);
        return false;
    }
    if (sample_rate == 0 || sample_rate > 768000) {
        NXLOG_W("audio", "sdl3: sample rate %u out of range", sample_rate);
        return false;
    }
    close_locked();
    if (!subsystem_) {
        subsystem_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
        if (!subsystem_) {
            NXLOG_W("audio", "sdl3: SDL_InitSubSystem(SDL_INIT_AUDIO) failed: %s", SDL_GetError());
            return false;
        }
    }
    // The format fields are set before the device thread can start (it reads them in the get callback).
    channels_ = channels;
    rate_ = sample_rate;
    started_.store(false);
    starved_.store(false);
    submitted_frames_.store(0);
    const SDL_AudioSpec format{SDL_AUDIO_S16, static_cast<int>(channels), static_cast<int>(sample_rate)};
    if (!open_device(format)) {
        close_locked();
        return false;
    }
    applied_gain_ = effective_volume();
    SDL_SetAudioStreamGain(stream_, applied_gain_);
    NXLOG_I("audio", "sdl3: opened %u Hz, %u channels, volume %.2f", sample_rate, channels, applied_gain_);
    return true;
}

void SdlSink::close_locked() {
    if (stream_) {
        NXLOG_I("audio", "%s", format_stats(name(), stats()).c_str());
        SDL_DestroyAudioStream(stream_);   // unbinds the stream from its device and closes the device
        stream_ = nullptr;
    }
    device_ = 0;
    channels_ = 0;
    started_.store(false);
}

void SdlSink::close() {
    std::lock_guard<std::mutex> lk(mu_);
    close_locked();
    if (subsystem_) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        subsystem_ = false;
    }
}

uint32_t SdlSink::queued_now_locked() {
    if (!stream_) return 0;
    const int bytes = SDL_GetAudioStreamQueued(stream_);
    return bytes > 0 ? static_cast<uint32_t>(bytes) / (static_cast<int>(channels_) * 2) : 0;
}

uint32_t SdlSink::write(const int16_t* pcm, uint32_t frames) {
    uint32_t accepted = 0;
    {
        std::unique_lock<std::mutex> lk(mu_);
        if (stream_ && pcm && frames) {
            const float gain = effective_volume();
            if (gain != applied_gain_) {
                SDL_SetAudioStreamGain(stream_, gain);
                applied_gain_ = gain;
            }
            const uint32_t cap = capacity_frames();
            const size_t frame_bytes = static_cast<size_t>(channels_) * 2;
            while (accepted < frames) {
                uint32_t room = cap > queued_now_locked() ? cap - queued_now_locked() : 0;
                if (room == 0) {
                    // Handover 63 §234: the movie's audio arrives in batches; dropping a batch at once broke the player's A/V sync.
                    // Wait for room instead: a few milliseconds buys a continuous timeline, and the guest's own thread waits.
                    // The device thread is what drains the queue, so the lock is let go while waiting.
                    frames_waited_.fetch_add(1, std::memory_order_relaxed);
                    bool got_room = false;
                    for (int ms = 0; ms < kWaitMs && !got_room; ++ms) {
                        lk.unlock();
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        lk.lock();
                        if (!stream_) break;   // closed from another thread meanwhile
                        room = cap > queued_now_locked() ? cap - queued_now_locked() : 0;
                        got_room = room > 0;
                    }
                    if (!got_room) break;
                }
                const uint32_t n = std::min<uint32_t>(frames - accepted, room);
                if (!SDL_PutAudioStreamData(stream_, pcm + static_cast<size_t>(accepted) * channels_, static_cast<int>(n * frame_bytes))) break;
                accepted += n;
                submitted_frames_.fetch_add(n, std::memory_order_relaxed);
                started_.store(true);
                note_level(queued_now_locked());
            }
        }
    }
    frames_written_.fetch_add(frames, std::memory_order_relaxed);
    frames_accepted_.fetch_add(accepted, std::memory_order_relaxed);
    frames_dropped_.fetch_add(frames - accepted, std::memory_order_relaxed);
    return accepted;
}

uint32_t SdlSink::queued_frames() {
    std::lock_guard<std::mutex> lk(mu_);
    const uint32_t q = queued_now_locked();
    note_level(q);
    return q;
}

// The queue level as seen by the writer's side: the peak (in frames and in kStatBufferFrames buffers), the low water mark after
// playback started, and the end of a dry stretch.
void SdlSink::note_level(uint32_t q) {
    uint32_t peak = queue_peak_frames_.load(std::memory_order_relaxed);
    while (q > peak && !queue_peak_frames_.compare_exchange_weak(peak, q, std::memory_order_relaxed)) {}
    const uint32_t buffers = q / kStatBufferFrames + (q % kStatBufferFrames ? 1 : 0);
    peak = queued_peak_.load(std::memory_order_relaxed);
    while (buffers > peak && !queued_peak_.compare_exchange_weak(peak, buffers, std::memory_order_relaxed)) {}
    if (!started_.load()) return;
    if (q > 0) {
        starved_.store(false);
        // Not the start-up fill: after half a second has been handed to the device.
        if (submitted_frames_.load(std::memory_order_relaxed) > rate_ / 2 + q) {
            uint32_t low = queue_low_frames_.load(std::memory_order_relaxed);
            while (q < low && !queue_low_frames_.compare_exchange_weak(low, q, std::memory_order_relaxed)) {}
        }
    } else if (submitted_frames_.load(std::memory_order_relaxed) > rate_ / 2) {
        // Dry: the lowest level there is.
        uint32_t low = queue_low_frames_.load(std::memory_order_relaxed);
        while (queue_low_frames_.compare_exchange_weak(low, 0, std::memory_order_relaxed)) {}
        if (!starved_.exchange(true)) underruns_.fetch_add(1, std::memory_order_relaxed);
    }
}



// Runs on SDL's device thread, under the stream's lock, each time the device asks the stream for audio. It makes no SDL call:
// calling back into the stream from here deadlocks on SDL 3.4 (measured: SDL_GetAudioStreamQueued in the get callback never
// returns, and close() then blocks on the stream lock). SDL itself says how much the device wanted beyond what the queue held.
void SdlSink::get_callback(void* userdata, SDL_AudioStream*, int additional_amount, int) {
    static_cast<SdlSink*>(userdata)->note_device_pull(additional_amount);
}

void SdlSink::note_device_pull(int requested_bytes) {
    if (!started_.load() || requested_bytes <= 0) return;   // nothing was ever submitted, or the queue already had enough
    // The device wants more than the queue holds. Only an underrun is counted here; the queue level itself is read from the
    // writer's side (queued_frames, the periodic stats sampler), which is on a thread that may call SDL.
    if (!starved_.exchange(true)) underruns_.fetch_add(1, std::memory_order_relaxed);
}

SinkStats SdlSink::stats() {
    SinkStats s;
    s.frames_written = frames_written_.load(std::memory_order_relaxed);
    s.frames_accepted = frames_accepted_.load(std::memory_order_relaxed);
    s.frames_dropped = frames_dropped_.load(std::memory_order_relaxed);
    s.underruns = underruns_.load(std::memory_order_relaxed);
    s.queued_peak = queued_peak_.load(std::memory_order_relaxed);
    s.queued_peak_frames = queue_peak_frames_.load(std::memory_order_relaxed);
    const uint32_t low = queue_low_frames_.load(std::memory_order_relaxed);
    s.queued_low_frames = low == 0xffffffffu ? 0 : low;
    s.sample_rate = rate_;
    return s;
}

}  // namespace

std::shared_ptr<AudioSink> make_sdl_sink() { return std::make_shared<SdlSink>(); }

// The device sink of the host: XAudio2 where the system has it (Windows: audio_xaudio2.cpp answers the sink), else SDL3.
std::shared_ptr<AudioSink> make_platform_sink() {
    std::shared_ptr<AudioSink> xaudio = make_xaudio2_sink();
    return xaudio ? xaudio : make_sdl_sink();
}

}  // namespace nxrt::audio
