// Opt-in timing for diagnostic builds. Redirect stderr to tmpfs, never to
// synchronous SD storage. All event times are steady-clock microseconds.
#pragma once

#ifdef BD_ENABLE_LOG
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace bd_audio_probe {
inline bool enabled()
{
    static const bool active = [] {
        const char* value = std::getenv("BD_AUDIO_PROBE");
        return value && !std::strcmp(value, "1");
    }();
    return active;
}

inline long long now()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Optional raw FMOD output before gain and SDL buffering. Only create a new
// file; a restarted audio device must never overwrite an earlier recording.
class Capture {
    FILE* file = nullptr;
    size_t remaining = 0;
public:
    Capture(int rate, int channels)
    {
        if (!enabled()) return;
        const char* path = std::getenv("BD_AUDIO_PROBE_PCM");
        if (!path || !*path) return;
        file = std::fopen(path, "wbx");
        if (!file) {
            std::perror("BD_AUDIO_PROBE_PCM");
            return;
        }
        std::setvbuf(file, nullptr, _IONBF, 0);
        remaining = size_t(rate) * channels * 2 * 120;
    }
    ~Capture() { if (file) std::fclose(file); }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    void write(const void* data, size_t bytes)
    {
        if (!file || remaining < bytes) return;
        if (std::fwrite(data, 1, bytes, file) != bytes) {
            std::perror("BD_AUDIO_PROBE_PCM write");
            remaining = 0;
        } else {
            remaining -= bytes;
        }
    }
};
} // namespace bd_audio_probe
#endif
