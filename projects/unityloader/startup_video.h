#pragma once
#include <cstdint>
#include <memory>
#include <vector>

bool bd_load_startup_movie(std::vector<uint8_t>& data);

// A bounded, silent video decoder. Owned by the startup presentation thread;
// keeps the displayed RGB24 frame, the latest due frame, and one pending frame.
class StartupVideo {
public:
    StartupVideo();
    ~StartupVideo();
    // A null path selects the built-in movie, played once.
    bool open(const char* path);
    bool update(uint32_t elapsed_ms);
    int width() const;
    int height() const;
    const uint8_t* pixels() const;
private:
    struct State;
    std::unique_ptr<State> state;
};
