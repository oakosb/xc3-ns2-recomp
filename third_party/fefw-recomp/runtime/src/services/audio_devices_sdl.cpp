// SPDX-License-Identifier: GPL-3.0-or-later
// Lists the audio output devices through SDL3 for [audio] device and for the start-up log of the SDL sink. The device id is the
// decimal SDL_AudioDeviceID (what SDL_OpenAudioDeviceStream takes, so [audio] device can name it exactly); the name is what
// SDL reports for it. The default device (SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) opens whatever the system's default output is, so
// it is listed first with an empty id, as "default". audio_devices.cpp is the Windows backend.
#if !defined(_WIN32)
#include <SDL3/SDL.h>

#include <string>
#include <vector>

#include "nxrt/audio_sink.h"

namespace nxrt::audio {

std::vector<OutputDevice> list_output_devices() {
    std::vector<OutputDevice> out;
    OutputDevice def;
    def.is_default = true;
    def.name = "default";
    out.push_back(def);
    int count = 0;
    SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&count);
    if (!ids) return out;
    for (int i = 0; i < count; ++i) {
        OutputDevice d;
        const char* name = SDL_GetAudioDeviceName(ids[i]);
        d.name = name ? name : "";
        const std::string id = std::to_string(static_cast<unsigned long>(ids[i]));
        d.id.assign(id.begin(), id.end());
        out.push_back(std::move(d));
    }
    SDL_free(ids);
    return out;
}

}  // namespace nxrt::audio
#endif  // !defined(_WIN32)
