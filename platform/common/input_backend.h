#pragma once

#include "android.h" // Your main android shim header
#include <SDL2/SDL.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define INPUT_ID_KEYBOARD 1
#define INPUT_ID_XBOX 2
#define INPUT_ID_MOUSE 3

class InputBackend {
private:
    std::unordered_map<int, std::shared_ptr<jnivm::android::view::InputDevice>> devices;
    std::mutex deviceMutex;
    bool running = false;

    // Callbacks to dispatch events to the Android shim layer
    std::function<void(std::shared_ptr<jnivm::android::view::KeyEvent>)> onKey;
    std::function<void(std::shared_ptr<jnivm::android::view::MotionEvent>)> onMotion;
    std::function<void(bool)> onPowerKey;

    std::unordered_map<int, float> mControllerAxisState;
    std::unordered_map<int, float> mControllerRawAxisState;
    // Physical stick values, kept separate so D-pad synthesis can be merged in
    // without the D-pad release zeroing an active analog stick (and vice versa).
    std::unordered_map<int, float> mControllerStickAxisState;
    float mDpadAxisX = 0.0f;
    float mDpadAxisY = 0.0f;
    float mLeftStickRange = 1.0f;
    float mRightStickRange = 1.0f;
    bool mClampStickVector = false;

    InputBackend(); // Private constructor for singleton
    void dispatchControllerAxisMotion(int sdlAxis, Sint16 rawValue);
    void publishControllerAxes();
    void updateDpadAxes(int logicalButton, bool down);

public:
    // Singleton access
    static InputBackend& instance();

    ~InputBackend();

    // Prevent copying
    InputBackend(const InputBackend&) = delete;
    void operator=(const InputBackend&) = delete;

    // ---- Device Management ----
    std::shared_ptr<jnivm::android::view::InputDevice> addDevice(int id, const std::string& name, int vendor, int product, int sources);
    std::shared_ptr<jnivm::android::view::InputDevice> getDevice(int id);
    std::shared_ptr<FakeJni::JArray<FakeJni::JInt>> getDeviceIds();

    // ---- Event Loop ----
    void runEventLoop();
    void stop();

    // ---- Callbacks ----
    void setKeyCallback(std::function<void(std::shared_ptr<jnivm::android::view::KeyEvent>)> cb);
    void setMotionCallback(std::function<void(std::shared_ptr<jnivm::android::view::MotionEvent>)> cb);
    void setPowerKeyCallback(std::function<void(bool)> cb);
    bool injectTouch(int pointerId, float x, float y,
                     float designWidth, float designHeight,
                     bool down, const char* source);
    // Move the pointer without pressing (ACTION_HOVER_MOVE). Backs the
    // il2cpp ui-hover automation path (bd_input_inject_mouse action 7).
    bool injectHover(float x, float y, float designWidth, float designHeight);

    // Utilities
    static int toAndroidKeycode(SDL_Scancode sdl_scancode);
    static int toAndroidKeycode(SDL_ControllerButtonEvent sdl_button);
};

extern "C" int bd_input_inject_touch(int pointerId, float x, float y,
                                      float designWidth, float designHeight,
                                      int down, const char* source);
