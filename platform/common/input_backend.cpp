// SPDX-License-Identifier: GPL-3.0-or-later
// Substantial additions Copyright (c) 2025-2026 jenny92-tech <jennyliu90223@gmail.com>
// (Upstream attribution preserved via git log.)
#include "input_backend.h"
#include "android.h"
#include "device_display.h"
#include "logging.h"
#include "sys_volume.h"
#include "haptics_backend.h"
#include <map>
#include <string>
#include <vector>
#include <cstring>
#include <cctype>
#include <cmath>
#include <algorithm>
#include <atomic>
#include "input_observer.h"
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <sstream>

#include "toml++/toml.hpp"
#include <cstdlib>
extern toml::table config;

extern "C" void bd_flush_prefs_impl();

static bool input_enable_controller = false;
static bool input_mouse_touch_mode = false;
static bool input_mouse_accurate_mode = false;
static bool input_controller_key_events = true;
static int buttonState;

// wsm.toml [input.remap] — SDL controller button → Android KEYCODE.
static std::map<int, int> g_button_remap;

// Plugin-injected touchscreen pointers, keyed by plugin-defined pointer id.
struct InjectedTouchState {
    float x;
    float y;
    long downTime;
};
static std::map<int, InjectedTouchState> g_injected_active_touches;

// Some handhelds route D-pad / Select / Start through the keyboard scancode
// path instead of the joystick path; mirror the same remap there.
static std::map<int, int> g_scancode_remap;

// Physical D-pad direction -> logical D-pad direction. This is for rotated
// handheld layouts only; it never maps analog sticks to D-pad.
static std::map<int, int> g_dpad_button_remap;
static std::map<int, int> g_dpad_scancode_remap;

enum BD_AxisDir : int {
    BD_LSTICK_LEFT = 0, BD_LSTICK_RIGHT, BD_LSTICK_UP, BD_LSTICK_DOWN,
    BD_RSTICK_LEFT,     BD_RSTICK_RIGHT, BD_RSTICK_UP, BD_RSTICK_DOWN,
    BD_L2,              BD_R2,
    BD_AXIS_DIR_COUNT
};
static std::map<int, int> g_axis_remap;
static bool g_axis_pressed[BD_AXIS_DIR_COUNT] = { false };
// Hysteresis prevents auto-repeat near the threshold.
static constexpr float BD_AXIS_PRESS_THR   = 0.60f;
static constexpr float BD_AXIS_RELEASE_THR = 0.30f;

// false → no HAT axis; D-pad delivered only as KEYCODE_DPAD_*. Sidesteps
// Unity InputSystem's NavigationModel sticky-latch race on quick taps.
// true  → AOSP-standard (HAT + KEYCODE), but exposes the race.
static bool input_dpad_synthesize_hat = true;
// D-pad → left-stick axes (AXIS_X/AXIS_Y). Handhelds without an analog stick
// need this so a title reading Horizontal/Vertical still moves.
static bool input_dpad_synthesize_stick = true;
static bool input_start_select_exit = true;
static bool g_exit_hotkey_start_down = false;
static bool g_exit_hotkey_select_down = false;
static std::atomic<bool> g_controller_input_captured{false};

static void bd_exit_hotkey_update(bool is_start, bool is_select, bool down, const char* source)
{
    if (!input_start_select_exit || (!is_start && !is_select)) return;
    if (is_start) g_exit_hotkey_start_down = down;
    if (is_select) g_exit_hotkey_select_down = down;

    if (g_exit_hotkey_start_down && g_exit_hotkey_select_down) {
        BD_LOG("EXIT", "Start+Select exit hotkey (%s)", source ? source : "input");
        bd_flush_prefs_impl();
        bd_haptics::shutdown();
        _exit(0);
    }
}

// (deviceId, keyCode) -> last ACTION_DOWN eventTime, so getDownTime() reads
// the press start (Android contract: hold time = eventTime - downTime).
static std::map<std::pair<int,int>, long> g_key_down_time;
static long bd_stamp_keyevent_downtime(int deviceId, int keyCode, int action, long eventTime)
{
    auto key = std::make_pair(deviceId, keyCode);
    if (action == jnivm::android::view::KeyEvent::ACTION_DOWN) {
        g_key_down_time[key] = eventTime;
        return eventTime;
    }
    auto it = g_key_down_time.find(key);
    return (it != g_key_down_time.end()) ? it->second : eventTime;
}

static long bd_active_touch_downtime_or(long fallback)
{
    long downTime = fallback;
    bool have = false;
    for (const auto& active : g_injected_active_touches) {
        if (!have || active.second.downTime < downTime) {
            downTime = active.second.downTime;
            have = true;
        }
    }
    return have ? downTime : fallback;
}

static void bd_axis_synth(BD_AxisDir dir, float value, int sign,
                          const std::shared_ptr<jnivm::android::view::InputDevice>& dev,
                          std::function<void(std::shared_ptr<jnivm::android::view::KeyEvent>)>& onKey);
static void bd_axis_synth_pair(BD_AxisDir negativeDir, BD_AxisDir positiveDir, float value,
                               const std::shared_ptr<jnivm::android::view::InputDevice>& dev,
                               std::function<void(std::shared_ptr<jnivm::android::view::KeyEvent>)>& onKey);
static int bd_remap_dpad_button(int button);
static bool bd_keycode_uses_keyboard_device(int keyCode);

// "E" / "TAB" / "DPAD_UP" / "KEYCODE_M" -> KeyEvent::KEYCODE_*; -1 if unknown.
static int parse_keycode_name(std::string s)
{
    if (s.empty()) return -1;
    for (auto& c : s) c = (char)std::toupper((unsigned char)c);
    if (s.rfind("KEYCODE_", 0) == 0) s = s.substr(8);

    using K = jnivm::android::view::KeyEvent;

    if (s.size() == 1 && s[0] >= 'A' && s[0] <= 'Z')
        return K::KEYCODE_A + (s[0] - 'A');
    if (s.size() == 1 && s[0] >= '0' && s[0] <= '9')
        return K::KEYCODE_0 + (s[0] - '0');

    if (s == "TAB")        return K::KEYCODE_TAB;
    if (s == "ENTER")      return K::KEYCODE_ENTER;
    if (s == "ESCAPE" || s == "ESC") return K::KEYCODE_ESCAPE;
    if (s == "SPACE")      return K::KEYCODE_SPACE;
    if (s == "DEL" || s == "BACKSPACE") return K::KEYCODE_DEL;
    if (s == "DPAD_UP")    return K::KEYCODE_DPAD_UP;
    if (s == "DPAD_DOWN")  return K::KEYCODE_DPAD_DOWN;
    if (s == "DPAD_LEFT")  return K::KEYCODE_DPAD_LEFT;
    if (s == "DPAD_RIGHT") return K::KEYCODE_DPAD_RIGHT;
    if (s == "BUTTON_A")   return K::KEYCODE_BUTTON_A;
    if (s == "BUTTON_B")   return K::KEYCODE_BUTTON_B;
    if (s == "BUTTON_C")   return K::KEYCODE_BUTTON_C;
    if (s == "BUTTON_X")   return K::KEYCODE_BUTTON_X;
    if (s == "BUTTON_Y")   return K::KEYCODE_BUTTON_Y;
    if (s == "BUTTON_Z")   return K::KEYCODE_BUTTON_Z;
    if (s == "BUTTON_L3")  return K::KEYCODE_BUTTON_THUMBL;
    if (s == "BUTTON_R3")  return K::KEYCODE_BUTTON_THUMBR;
    if (s == "BUTTON_L1")  return K::KEYCODE_BUTTON_L1;
    if (s == "BUTTON_L2")  return K::KEYCODE_BUTTON_L2;
    if (s == "BUTTON_R1")  return K::KEYCODE_BUTTON_R1;
    if (s == "BUTTON_R2")  return K::KEYCODE_BUTTON_R2;
    if (s == "BUTTON_START")  return K::KEYCODE_BUTTON_START;
    if (s == "BUTTON_SELECT") return K::KEYCODE_BUTTON_SELECT;
    // Android spells the Guide / "Home" button KEYCODE_BUTTON_MODE. Do NOT bind
    // a handheld's Menu button to ESCAPE: ESCAPE reaches the game as
    // KeyCode.Escape, which is the framework-level "Back" for titles built on
    // input abstractions (InControl's Android profiles map Back -> Escape), so
    // it pops their quit/pause prompt. Samurai2/Maximus2 tolerate it; Oddmar does
    // not (docs/ODDMAR.md §0.13).
    if (s == "BUTTON_MODE")   return K::KEYCODE_BUTTON_MODE;
    if (s == "BUTTON_THUMBL") return K::KEYCODE_BUTTON_THUMBL;
    if (s == "BUTTON_THUMBR") return K::KEYCODE_BUTTON_THUMBR;
    if (s == "NONE" || s == "DISABLE" || s == "OFF") return K::KEYCODE_UNKNOWN;
    return -1;
}

static int parse_dpad_button_name(std::string s)
{
    if (s.empty()) return -1;
    for (auto& c : s) c = (char)std::toupper((unsigned char)c);
    if (s.rfind("KEYCODE_", 0) == 0) s = s.substr(8);
    if (s.rfind("DPAD_", 0) == 0) s = s.substr(5);

    if (s == "UP")    return SDL_CONTROLLER_BUTTON_DPAD_UP;
    if (s == "DOWN")  return SDL_CONTROLLER_BUTTON_DPAD_DOWN;
    if (s == "LEFT")  return SDL_CONTROLLER_BUTTON_DPAD_LEFT;
    if (s == "RIGHT") return SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
    return -1;
}

static int keycode_for_dpad_button(int button)
{
    using K = jnivm::android::view::KeyEvent;
    switch (button) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP:    return K::KEYCODE_DPAD_UP;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  return K::KEYCODE_DPAD_DOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  return K::KEYCODE_DPAD_LEFT;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return K::KEYCODE_DPAD_RIGHT;
    default: return K::KEYCODE_UNKNOWN;
    }
}

static bool is_dpad_button(int button)
{
    return button >= SDL_CONTROLLER_BUTTON_DPAD_UP &&
           button <= SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
}

static bool bd_keycode_uses_keyboard_device(int keyCode)
{
    using K = jnivm::android::view::KeyEvent;
    if (keyCode == K::KEYCODE_UNKNOWN)
        return false;
    if (keyCode >= K::KEYCODE_BUTTON_A && keyCode <= K::KEYCODE_BUTTON_MODE)
        return false;
    if (keyCode == K::KEYCODE_DPAD_UP ||
        keyCode == K::KEYCODE_DPAD_DOWN ||
        keyCode == K::KEYCODE_DPAD_LEFT ||
        keyCode == K::KEYCODE_DPAD_RIGHT ||
        keyCode == K::KEYCODE_DPAD_CENTER)
        return false;
    return true;
}

static int bd_remap_dpad_button(int button)
{
    if (!is_dpad_button(button)) return button;
    auto it = g_dpad_button_remap.find(button);
    return (it != g_dpad_button_remap.end()) ? it->second : button;
}

static void load_input_remap()
{
    static bool loaded = false;
    if (loaded) return;
    loaded = true;

    // Trigger default: digital-trigger handhelds (R36S etc.) expect L2/R2
    // keycodes. SDL exposes triggers as 0..32767 axes; we synthesize on cross.
    g_axis_remap[BD_L2] = jnivm::android::view::KeyEvent::KEYCODE_BUTTON_L2;
    g_axis_remap[BD_R2] = jnivm::android::view::KeyEvent::KEYCODE_BUTTON_R2;

    auto remap = config["input"]["remap"];
    auto* tbl = remap.is_table() ? remap.as_table() : nullptr;

    auto bind = [&](const char* cfg_key, int sdl_button) {
        if (!tbl) return;
        auto v = (*tbl)[cfg_key].value<std::string>();
        if (!v) return;
        int kc = parse_keycode_name(*v);
        if (kc >= 0) {
            g_button_remap[sdl_button] = kc;
            BD_LOG("INPUT-REMAP", "%s -> %s (keycode %d)",
                    cfg_key, v->c_str(), kc);
        }
    };
    // SDL button surface; L2/R2 and stick directions are axes — bound below.
    bind("a",       SDL_CONTROLLER_BUTTON_A);
    bind("b",       SDL_CONTROLLER_BUTTON_B);
    bind("x",       SDL_CONTROLLER_BUTTON_X);
    bind("y",       SDL_CONTROLLER_BUTTON_Y);
    bind("select",  SDL_CONTROLLER_BUTTON_BACK); // SDL calls Select "BACK"
    bind("back",    SDL_CONTROLLER_BUTTON_BACK); // alias
    bind("start",   SDL_CONTROLLER_BUTTON_START);
    bind("guide",   SDL_CONTROLLER_BUTTON_GUIDE);
    bind("l1",      SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    bind("r1",      SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    bind("l3",      SDL_CONTROLLER_BUTTON_LEFTSTICK);
    bind("r3",      SDL_CONTROLLER_BUTTON_RIGHTSTICK);
    bind("dpup",    SDL_CONTROLLER_BUTTON_DPAD_UP);
    bind("dpdown",  SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    bind("dpleft",  SDL_CONTROLLER_BUTTON_DPAD_LEFT);
    bind("dpright", SDL_CONTROLLER_BUTTON_DPAD_RIGHT);

    // D-pad rotation is independent from [input.remap]. It describes the
    // physical handheld layout, while [input.remap] describes logical buttons.
    auto dpad_remap = config["input"]["dpad_remap"];
    if (dpad_remap.is_table()) {
        auto* dpad_tbl = dpad_remap.as_table();
        auto bind_dpad = [&](const char* cfg_key, int physical_button, SDL_Scancode physical_scancode) {
            auto v = (*dpad_tbl)[cfg_key].value<std::string>();
            if (!v) return;
            int logical_button = parse_dpad_button_name(*v);
            if (logical_button < 0) {
                BD_LOG("INPUT-REMAP", "ignore input.dpad_remap.%s = %s (expected up/down/left/right)",
                        cfg_key, v->c_str());
                return;
            }
            g_dpad_button_remap[physical_button] = logical_button;
            g_dpad_scancode_remap[physical_scancode] = keycode_for_dpad_button(logical_button);
            BD_LOG("INPUT-REMAP", "dpad %s -> %s", cfg_key, v->c_str());
        };
        bind_dpad("up",    SDL_CONTROLLER_BUTTON_DPAD_UP,    SDL_SCANCODE_UP);
        bind_dpad("down",  SDL_CONTROLLER_BUTTON_DPAD_DOWN,  SDL_SCANCODE_DOWN);
        bind_dpad("left",  SDL_CONTROLLER_BUTTON_DPAD_LEFT,  SDL_SCANCODE_LEFT);
        bind_dpad("right", SDL_CONTROLLER_BUTTON_DPAD_RIGHT, SDL_SCANCODE_RIGHT);
    }

    // Stick / trigger -> keycode (synthesized on threshold cross alongside MotionEvent).
    auto bind_axis = [&](const char* cfg_key, BD_AxisDir dir) {
        if (!tbl) return;
        auto v = (*tbl)[cfg_key].value<std::string>();
        if (!v) return;
        int kc = parse_keycode_name(*v);
        if (kc >= 0) {
            g_axis_remap[dir] = kc;
            BD_LOG("INPUT-REMAP", "%s -> %s (keycode %d)",
                    cfg_key, v->c_str(), kc);
        }
    };
    bind_axis("lstick_left",  BD_LSTICK_LEFT);
    bind_axis("lstick_right", BD_LSTICK_RIGHT);
    bind_axis("lstick_up",    BD_LSTICK_UP);
    bind_axis("lstick_down",  BD_LSTICK_DOWN);
    bind_axis("rstick_left",  BD_RSTICK_LEFT);
    bind_axis("rstick_right", BD_RSTICK_RIGHT);
    bind_axis("rstick_up",    BD_RSTICK_UP);
    bind_axis("rstick_down",  BD_RSTICK_DOWN);
    bind_axis("l2",           BD_L2);
    bind_axis("r2",           BD_R2);

    // Mirror remap on the scancode path (some handhelds route here, not joystick).
    auto bind_scancode = [&](const char* cfg_key, SDL_Scancode sc) {
        if (!tbl) return;
        auto v = (*tbl)[cfg_key].value<std::string>();
        if (!v) return;
        int kc = parse_keycode_name(*v);
        if (kc >= 0) {
            g_scancode_remap[sc] = kc;
            BD_LOG("INPUT-REMAP", "%s (scancode %d) -> %s (keycode %d)",
                    cfg_key, sc, v->c_str(), kc);
        }
    };
    bind_scancode("dpup",    SDL_SCANCODE_UP);
    bind_scancode("dpdown",  SDL_SCANCODE_DOWN);
    bind_scancode("dpleft",  SDL_SCANCODE_LEFT);
    bind_scancode("dpright", SDL_SCANCODE_RIGHT);
    bind_scancode("select",  SDL_SCANCODE_ESCAPE);
    bind_scancode("back",    SDL_SCANCODE_ESCAPE);
    bind_scancode("start",   SDL_SCANCODE_RETURN);
}

static void bd_load_gamecontroller_mappings()
{
    // Keep device mappings in the shipped database, so a per-device correction
    // is not overwritten by an embedded mapping after loading this file.
    const char* db = getenv("SDL_GAMECONTROLLERCONFIG_FILE");
    if (db && db[0]) {
        int n = SDL_GameControllerAddMappingsFromFile(db);
        BD_LOG("INPUT", "SDL_GameControllerAddMappingsFromFile(%s) = %d", db, n);
    } else if (SDL_GameControllerAddMappingsFromFile("gamecontrollerdb.txt") >= 0) {
        BD_LOG("INPUT", "loaded ./gamecontrollerdb.txt");
    }
}

static void bd_log_sdl_joysticks()
{
    int n = SDL_NumJoysticks();
    BD_LOG("INPUT", "SDL_NumJoysticks=%d", n);
    for (int i = 0; i < n; i++) {
        SDL_JoystickGUID guid = SDL_JoystickGetDeviceGUID(i);
        char guid_str[33];
        SDL_JoystickGetGUIDString(guid, guid_str, sizeof(guid_str));
        const char* name = SDL_JoystickNameForIndex(i);
        BD_LOG("INPUT", "joy[%d] name='%s' guid=%s gamecontroller=%s",
               i, name ? name : "(null)", guid_str,
               SDL_IsGameController(i) ? "yes" : "NO");
    }
}

InputBackend& InputBackend::instance()
{
    static InputBackend backend;
    return backend;
}

InputBackend::InputBackend()
{
    input_enable_controller = config["input"]["controller"].value_or<bool>(false);
    input_mouse_touch_mode = config["input"]["touch_mode"].value_or<bool>(false);
    input_mouse_accurate_mode = config["input"]["accurate_mode"].value_or<bool>(false);
    input_controller_key_events =
        config["input"]["controller_key_events"].value_or<bool>(true);
    BD_LOG("INPUT-TOUCH", "controller_key_events=%d",
           input_controller_key_events ? 1 : 0);
    input_dpad_synthesize_hat = config["input"]["dpad_synthesize_hat"].value_or<bool>(true);
    input_dpad_synthesize_stick =
        config["input"]["dpad_synthesize_stick"].value_or<bool>(true);
    input_start_select_exit = config["input"]["start_select_exit"].value_or<bool>(true);
    BD_LOG("EXIT", "Start+Select hotkey enabled=%d", input_start_select_exit);
    if (auto* calibration = config["input"]["axis_calibration"].as_table()) {
        auto read_range = [&](const char* key, float fallback) {
            auto configured = (*calibration)[key].value<double>();
            float value = configured ? static_cast<float>(*configured) : fallback;
            if (!std::isfinite(value) || value < 0.1f || value > 2.0f) {
                BD_LOG("INPUT", "ignore input.axis_calibration.%s=%.3f (expected 0.1..2.0)",
                       key, static_cast<double>(value));
                return fallback;
            }
            return value;
        };
        mLeftStickRange = read_range("left_stick_range", 1.0f);
        mRightStickRange = read_range("right_stick_range", 1.0f);
        mClampStickVector = (*calibration)["clamp_vector"].value_or<bool>(true);
        BD_LOG("INPUT", "axis calibration left_range=%.3f right_range=%.3f clamp_vector=%d",
               static_cast<double>(mLeftStickRange),
               static_cast<double>(mRightStickRange),
               mClampStickVector ? 1 : 0);
    }
    if (!input_dpad_synthesize_hat) {
        BD_LOG("INPUT-REMAP", "dpad_synthesize_hat = false (D-pad → KeyEvent only, no HAT axis)");
    } else {
        BD_LOG("INPUT-REMAP", "dpad_synthesize_hat = true (D-pad → KEYCODE + AXIS_HAT)");
    }
    BD_LOG("INPUT-REMAP", "dpad_synthesize_stick = %s (D-pad → AXIS_X/AXIS_Y)",
           input_dpad_synthesize_stick ? "true" : "false");
    load_input_remap();

    if (SDL_Init(SDL_INIT_EVENTS) < 0) {
        BD_LOG("INPUT", "SDL_Init(EVENTS) failed: %s", SDL_GetError());
        return;
    }

    // Add default devices
    addDevice(INPUT_ID_KEYBOARD, "Bogodroid Keyboard", 0x046d, 0xc316, jnivm::android::view::InputDevice::SOURCE_KEYBOARD);
    auto mouse = addDevice(INPUT_ID_MOUSE, "Bogodroid Mouse", 0x046D, 0xC077,
                           input_mouse_touch_mode
                               ? jnivm::android::view::InputDevice::SOURCE_TOUCHSCREEN
                               : jnivm::android::view::InputDevice::SOURCE_MOUSE);
    mouse->addMotionRange(jnivm::android::view::MotionEvent::AXIS_X, mouse->source,
                          0.0f, static_cast<float>(bd_device_display_width()),
                          0.0f, 1.0f);
    mouse->addMotionRange(jnivm::android::view::MotionEvent::AXIS_Y, mouse->source,
                          0.0f, static_cast<float>(bd_device_display_height()),
                          0.0f, 1.0f);

    if (input_enable_controller) {
        if (SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) < 0) {
            BD_LOG("INPUT", "SDL_Init(JOYSTICK|GAMECONTROLLER) failed: %s", SDL_GetError());
            return;
        }

        bd_load_gamecontroller_mappings();
        bd_log_sdl_joysticks();

        // AOSP gamepad contract (AndroidGameControllerState.cs):
        //   stick L/R = AXIS_X/Y, AXIS_Z/RZ ; trigger L/R = AXIS_LTRIGGER/RTRIGGER
        //   dpad = AXIS_HAT_X/Y. Source bits intentionally omit KEYBOARD —
        //   setting it makes Unity spawn a duplicate device and split routing.
        // Legacy games often select their button layout by exact joystick name.
        // Keep this configurable so a title can match the name used by its
        // built-in gamepad database (for example, Samurai II's Xbox profile).
        const std::string controllerName = config["input"]["controller_name"]
                                               .value_or<std::string>("Xbox 360 Controller");
        auto xbox = addDevice(INPUT_ID_XBOX, controllerName, 0x045E, 0x028E,
                              jnivm::android::view::InputDevice::SOURCE_GAMEPAD
                            | jnivm::android::view::InputDevice::SOURCE_JOYSTICK
                            | jnivm::android::view::InputDevice::SOURCE_DPAD);
        BD_LOG("INPUT", "Android controller name='%s'", controllerName.c_str());
        xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_X,        xbox->source, -1.0f, 1.0f, 0.12f, 0.0f);
        xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_Y,        xbox->source, -1.0f, 1.0f, 0.12f, 0.0f);
        xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_Z,        xbox->source, -1.0f, 1.0f, 0.12f, 0.0f);
        xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_RZ,       xbox->source, -1.0f, 1.0f, 0.12f, 0.0f);
        if (input_dpad_synthesize_hat) {
            // Registering HAT motionRange flips Unity to GamepadWithDpadAxes.
            xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_HAT_X, xbox->source, -1.0f, 1.0f, 0.0f, 0.0f);
            xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_HAT_Y, xbox->source, -1.0f, 1.0f, 0.0f, 0.0f);
        }
        // Triggers fan out to both LTRIGGER/RTRIGGER and BRAKE/GAS — different
        // Unity AndroidSupport layouts read different axes; cover all four.
        xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_LTRIGGER, xbox->source,  0.0f, 1.0f, 0.0f,  0.0f);
        xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_RTRIGGER, xbox->source,  0.0f, 1.0f, 0.0f,  0.0f);
        xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_BRAKE,    xbox->source,  0.0f, 1.0f, 0.0f,  0.0f);
        xbox->addMotionRange(jnivm::android::view::MotionEvent::AXIS_GAS,      xbox->source,  0.0f, 1.0f, 0.0f,  0.0f);

        // Open game controllers
        for (int i = 0; i < SDL_NumJoysticks(); ++i) {
            if (SDL_IsGameController(i)) {
                SDL_GameController* gc = SDL_GameControllerOpen(i);
                BD_LOG("INPUT", "Opened GameController[%d] %s ptr=%p",
                       i, SDL_GameControllerNameForIndex(i), (void*)gc);
                // Dump the bindings SDL actually resolved out of the mapping table.
                // "handheld reports the wrong button index" and "mapping table maps
                // that index to the wrong SDL button" are indistinguishable from the
                // game's side; this line names the culprit. Pair with the BD-PAD
                // lines emitted per press.
                if (gc) {
                    // Raw device geometry. This handheld exposes KEY_ESC, two
                    // KEY_VOLUME* keys and the BTN_* gamepad range on the SAME
                    // event node, so if SDL counts every set EV_KEY bit the whole
                    // mapping table shifts and "press A" lands on the entry that
                    // results in ESCAPE. button count is the tell.
                    {
                        SDL_Joystick* js = SDL_GameControllerGetJoystick(gc);
                        if (js) {
                            BD_LOG("PAD-MAP", "device '%s': %d raw buttons, %d axes, %d hats",
                                   SDL_JoystickName(js),
                                   SDL_JoystickNumButtons(js),
                                   SDL_JoystickNumAxes(js),
                                   SDL_JoystickNumHats(js));
                        }
                        for (auto& kv : g_button_remap) {
                            BD_LOG("PAD-MAP", "remap[sdl btn %d] -> android keycode %d",
                                   kv.first, kv.second);
                        }
                    }
                    for (int b = SDL_CONTROLLER_BUTTON_A;
                         b <= SDL_CONTROLLER_BUTTON_DPAD_RIGHT; ++b) {
                        const char* nm = SDL_GameControllerGetStringForButton(
                            (SDL_GameControllerButton)b);
                        SDL_GameControllerButtonBind bind =
                            SDL_GameControllerGetBindForButton(gc, (SDL_GameControllerButton)b);
                        if (bind.bindType == SDL_CONTROLLER_BINDTYPE_BUTTON) {
                            BD_LOG("PAD-MAP", "%-12s <- joy button %d", nm ? nm : "?", bind.value.button);
                        } else if (bind.bindType == SDL_CONTROLLER_BINDTYPE_HAT) {
                            BD_LOG("PAD-MAP", "%-12s <- hat %d.%d", nm ? nm : "?",
                                   bind.value.hat.hat, bind.value.hat.hat_mask);
                        } else if (bind.bindType == SDL_CONTROLLER_BINDTYPE_AXIS) {
                            BD_LOG("PAD-MAP", "%-12s <- axis %d", nm ? nm : "?", bind.value.axis);
                        } else {
                            BD_LOG("PAD-MAP", "%-12s <- (unbound)", nm ? nm : "?");
                        }
                    }
                }
            } else {
                BD_LOG("INPUT", "skip joy[%d] (not a GameController)", i);
            }
        }

        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_X]        = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_Y]        = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_Z]        = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_RZ]       = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_HAT_X]    = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_HAT_Y]    = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_LTRIGGER] = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_RTRIGGER] = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_BRAKE]    = 0.0f;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_GAS]      = 0.0f;
        mControllerRawAxisState[jnivm::android::view::MotionEvent::AXIS_X]     = 0.0f;
        mControllerRawAxisState[jnivm::android::view::MotionEvent::AXIS_Y]     = 0.0f;
        mControllerRawAxisState[jnivm::android::view::MotionEvent::AXIS_Z]     = 0.0f;
        mControllerRawAxisState[jnivm::android::view::MotionEvent::AXIS_RZ]    = 0.0f;
        mControllerStickAxisState[jnivm::android::view::MotionEvent::AXIS_X]   = 0.0f;
        mControllerStickAxisState[jnivm::android::view::MotionEvent::AXIS_Y]   = 0.0f;
        mControllerStickAxisState[jnivm::android::view::MotionEvent::AXIS_Z]   = 0.0f;
        mControllerStickAxisState[jnivm::android::view::MotionEvent::AXIS_RZ]  = 0.0f;
        mDpadAxisX = 0.0f;
        mDpadAxisY = 0.0f;
        bd_haptics::refresh_devices();
    }
}

InputBackend::~InputBackend()
{
    bd_haptics::shutdown();
    if (input_enable_controller) {
        // Clean up controllers
        for (int i = 0; i < SDL_NumJoysticks(); ++i) {
            if (SDL_IsGameController(i)) {
                SDL_GameController* controller = SDL_GameControllerFromInstanceID(SDL_JoystickGetDeviceInstanceID(i));
                if (controller) {
                    SDL_GameControllerClose(controller);
                }
            }
        }
    }
    SDL_Quit();
}

// ---- Device Management ----
std::shared_ptr<jnivm::android::view::InputDevice> InputBackend::addDevice(int id, const std::string& name, int vendor, int product, int sources)
{
    std::lock_guard<std::mutex> lock(deviceMutex);
    auto device = std::make_shared<jnivm::android::view::InputDevice>();
    device->id = id;
    device->name = std::make_shared<FakeJni::JString>(name);
    device->vendor = vendor;
    device->product = product;
    device->source = sources;
    devices[id] = device;
    return device;
}

std::shared_ptr<jnivm::android::view::InputDevice> InputBackend::getDevice(int id)
{
    std::lock_guard<std::mutex> lock(deviceMutex);
    auto it = devices.find(id);
    const bool found = it != devices.end();
    BD_LOG("INPUT-ENUM", "getDevice(%d) -> %s", id,
           found ? it->second->getName()->asStdString().c_str() : "(none)");
    return found ? it->second : nullptr;
}

std::shared_ptr<FakeJni::JArray<FakeJni::JInt>> InputBackend::getDeviceIds()
{
    std::lock_guard<std::mutex> lock(deviceMutex);
    auto ids = std::make_shared<FakeJni::JArray<FakeJni::JInt>>(devices.size());
    int i = 0;
    for (const auto& kv : devices) {
        (*ids)[i++] = kv.first;
    }
    // Whether the engine enumerates input devices at all decides if a pad
    // exists in Unity's eyes: with an empty list Input.GetJoystickNames() stays
    // empty and every KeyCode.JoystickButtonN event is dropped even though
    // nativeInjectEvent accepted it.
    BD_LOG("INPUT-ENUM", "getDeviceIds() -> %d device(s)", i);
    return ids;
}

void InputBackend::dispatchControllerAxisMotion(int sdlAxis, Sint16 rawAxisValue)
{
    if (!input_enable_controller || !onMotion) return;

    int axis  = -1;
    int axis2 = -1;
    bool isTrigger = false;

    switch (sdlAxis) {
    case SDL_CONTROLLER_AXIS_LEFTX:
        axis = jnivm::android::view::MotionEvent::AXIS_X;
        break;
    case SDL_CONTROLLER_AXIS_LEFTY:
        axis = jnivm::android::view::MotionEvent::AXIS_Y;
        break;
    case SDL_CONTROLLER_AXIS_RIGHTX:
        axis = jnivm::android::view::MotionEvent::AXIS_Z;
        break;
    case SDL_CONTROLLER_AXIS_RIGHTY:
        axis = jnivm::android::view::MotionEvent::AXIS_RZ;
        break;
    case SDL_CONTROLLER_AXIS_TRIGGERLEFT:
        axis  = jnivm::android::view::MotionEvent::AXIS_LTRIGGER;
        axis2 = jnivm::android::view::MotionEvent::AXIS_BRAKE;
        isTrigger = true;
        break;
    case SDL_CONTROLLER_AXIS_TRIGGERRIGHT:
        axis  = jnivm::android::view::MotionEvent::AXIS_RTRIGGER;
        axis2 = jnivm::android::view::MotionEvent::AXIS_GAS;
        isTrigger = true;
        break;
    }

    if (axis == -1) return;

    const float rawValue = isTrigger
        ? rawAxisValue / 32767.0f
        : (rawAxisValue < 0 ? rawAxisValue / 32768.0f : rawAxisValue / 32767.0f);
    float motionValue = rawValue;

    if (isTrigger) {
        mControllerAxisState[axis] = motionValue;
        if (axis2 != -1)
            mControllerAxisState[axis2] = motionValue;
    } else {
        const bool isLeftStick =
            sdlAxis == SDL_CONTROLLER_AXIS_LEFTX ||
            sdlAxis == SDL_CONTROLLER_AXIS_LEFTY;
        const int xAxis = isLeftStick
            ? jnivm::android::view::MotionEvent::AXIS_X
            : jnivm::android::view::MotionEvent::AXIS_Z;
        const int yAxis = isLeftStick
            ? jnivm::android::view::MotionEvent::AXIS_Y
            : jnivm::android::view::MotionEvent::AXIS_RZ;
        const float range = isLeftStick ? mLeftStickRange : mRightStickRange;

        mControllerRawAxisState[axis] = rawValue;
        float x = std::clamp(mControllerRawAxisState[xAxis] / range, -1.0f, 1.0f);
        float y = std::clamp(mControllerRawAxisState[yAxis] / range, -1.0f, 1.0f);
        const float magnitude = std::sqrt(x * x + y * y);
        if (mClampStickVector && magnitude > 1.0f) {
            x /= magnitude;
            y /= magnitude;
        }
        // Keep the physical stick separate; D-pad synthesis is merged on top so
        // releasing one source never cancels the other.
        mControllerStickAxisState[xAxis] = x;
        mControllerStickAxisState[yAxis] = y;
        if (isLeftStick) {
            mControllerAxisState[xAxis] =
                std::clamp(x + (input_dpad_synthesize_stick ? mDpadAxisX : 0.f), -1.0f, 1.0f);
            mControllerAxisState[yAxis] =
                std::clamp(y + (input_dpad_synthesize_stick ? mDpadAxisY : 0.f), -1.0f, 1.0f);
        } else {
            mControllerAxisState[xAxis] = x;
            mControllerAxisState[yAxis] = y;
        }
        motionValue = mControllerAxisState[axis];
    }

    // MotionEvent carries the configured stick value. The InputDevice
    // MotionRange advertises flat=0.12, and Unity is expected to apply its own
    // stick deadzone. The filtered value below is only for optional
    // axis->KeyEvent synthesis.
    float synthValue = motionValue;
    if (!isTrigger) {
        constexpr float kFlat = 0.12f;
        if (synthValue > -kFlat && synthValue < kFlat) {
            synthValue = 0.0f;
        } else if (synthValue > 0.0f) {
            synthValue = (synthValue - kFlat) / (1.0f - kFlat);
        } else {
            synthValue = (synthValue + kFlat) / (1.0f - kFlat);
        }
    }

    auto dev = devices[INPUT_ID_XBOX];
    auto motionEvent = std::make_shared<jnivm::android::view::MotionEvent>(
        dev, jnivm::android::view::MotionEvent::ACTION_MOVE, 0.0f, 0.0f);
    motionEvent->axisValues = mControllerAxisState;
    onMotion(motionEvent);

    auto keyDev = devices[INPUT_ID_XBOX];
    switch (sdlAxis) {
    case SDL_CONTROLLER_AXIS_LEFTX:
        bd_axis_synth_pair(BD_LSTICK_LEFT, BD_LSTICK_RIGHT, synthValue, keyDev, onKey);
        break;
    case SDL_CONTROLLER_AXIS_LEFTY:
        bd_axis_synth_pair(BD_LSTICK_UP, BD_LSTICK_DOWN, synthValue, keyDev, onKey);
        break;
    case SDL_CONTROLLER_AXIS_RIGHTX:
        bd_axis_synth_pair(BD_RSTICK_LEFT, BD_RSTICK_RIGHT, synthValue, keyDev, onKey);
        break;
    case SDL_CONTROLLER_AXIS_RIGHTY:
        bd_axis_synth_pair(BD_RSTICK_UP, BD_RSTICK_DOWN, synthValue, keyDev, onKey);
        break;
    case SDL_CONTROLLER_AXIS_TRIGGERLEFT:
        bd_axis_synth(BD_L2, synthValue, +1, keyDev, onKey);
        break;
    case SDL_CONTROLLER_AXIS_TRIGGERRIGHT:
        bd_axis_synth(BD_R2, synthValue, +1, keyDev, onKey);
        break;
    }
}

// Merge the physical left stick and the D-pad-derived axis state, then publish
// one MotionEvent. Called for D-pad edges; analog-stick motion publishes through
// dispatchControllerAxisMotion().
void InputBackend::publishControllerAxes()
{
    auto stick = [&](int axis) {
        auto it = mControllerStickAxisState.find(axis);
        return it == mControllerStickAxisState.end() ? 0.0f : it->second;
    };
    const float leftX = stick(jnivm::android::view::MotionEvent::AXIS_X);
    const float leftY = stick(jnivm::android::view::MotionEvent::AXIS_Y);
    mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_X] =
        std::clamp(leftX + (input_dpad_synthesize_stick ? mDpadAxisX : 0.f), -1.0f, 1.0f);
    mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_Y] =
        std::clamp(leftY + (input_dpad_synthesize_stick ? mDpadAxisY : 0.f), -1.0f, 1.0f);
    if (input_dpad_synthesize_hat) {
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_HAT_X] = mDpadAxisX;
        mControllerAxisState[jnivm::android::view::MotionEvent::AXIS_HAT_Y] = mDpadAxisY;
    }
    if (!onMotion)
        return;
    auto dev = devices[INPUT_ID_XBOX];
    auto motionEvent = std::make_shared<jnivm::android::view::MotionEvent>(
        dev, jnivm::android::view::MotionEvent::ACTION_MOVE, 0.0f, 0.0f);
    motionEvent->axisValues = mControllerAxisState;
    onMotion(motionEvent);
}

void InputBackend::updateDpadAxes(int logicalButton, bool down)
{
    if (!input_dpad_synthesize_stick && !input_dpad_synthesize_hat)
        return;
    switch (logicalButton) {
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
        mDpadAxisY = down ? -1.0f : 0.0f; break;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        mDpadAxisY = down ? +1.0f : 0.0f; break;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
        mDpadAxisX = down ? -1.0f : 0.0f; break;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
        mDpadAxisX = down ? +1.0f : 0.0f; break;
    default:
        return;
    }
    BD_LOG("PAD", "dpad axis %s x=%.1f y=%.1f",
           down ? "down" : "up",
           static_cast<double>(mDpadAxisX), static_cast<double>(mDpadAxisY));
    publishControllerAxes();
}

// ---- Event Loop ----
void InputBackend::runEventLoop()
{
    running = true;
    bool controller_input_captured = false;
    std::map<int, std::pair<int, int>> delivered_controller_keys;

    // Diagnostic input playback. BD_PAD_REPLAY="8000:a,12000:b,16000:guide"
    // presses controller buttons at the given millisecond offsets, holding each
    // for BD_PAD_REPLAY_HOLD ms (default 120). This drives the *whole* controller
    // path — SDL button -> remap -> Android KeyEvent -> Unity — with nobody at
    // the pad, which is the only way to test input routing in a headless
    // container run. Inert unless the variable is set.
    struct ReplayStep { Uint32 at, hold; int button; bool down_done, up_done; };
    std::vector<ReplayStep> replay;
    if (const char* spec = std::getenv("BD_PAD_REPLAY")) {
        Uint32 hold = 120;
        if (const char* h = std::getenv("BD_PAD_REPLAY_HOLD"))
            hold = (Uint32)std::atoi(h);
        std::string s(spec);
        size_t start = 0;
        while (start <= s.size()) {
            size_t comma = s.find(',', start);
            std::string item = s.substr(start, comma == std::string::npos
                                               ? std::string::npos : comma - start);
            start = (comma == std::string::npos) ? s.size() + 1 : comma + 1;
            if (item.empty()) continue;
            size_t colon = item.find(':');
            if (colon == std::string::npos) continue;
            Uint32 at = (Uint32)std::atoi(item.substr(0, colon).c_str());
            std::string name = item.substr(colon + 1);
            while (!name.empty() && std::isspace((unsigned char)name.front())) name.erase(name.begin());
            while (!name.empty() && std::isspace((unsigned char)name.back()))  name.pop_back();
            // Optional per-press hold: "18000:a:4000". Useful for verifying
            // held-button ownership across scene transitions and UI drags.
            Uint32 step_hold = hold;
            const size_t hold_separator = name.find(':');
            if (hold_separator != std::string::npos) {
                step_hold = static_cast<Uint32>(std::max(1,
                    std::atoi(name.substr(hold_separator + 1).c_str())));
                name.resize(hold_separator);
            }
            SDL_GameControllerButton b = SDL_GameControllerGetButtonFromString(name.c_str());
            if (b == SDL_CONTROLLER_BUTTON_INVALID) {
                BD_LOG("PAD", "replay: unknown button name '%s' — skipped", name.c_str());
                continue;
            }
            replay.push_back({ at, step_hold, (int)b, false, false });
            BD_LOG("PAD", "replay: %s at %u ms (hold %u ms)", name.c_str(), at, step_hold);
        }
        if (!replay.empty())
            BD_LOG("PAD", "replay armed: %zu step(s)", replay.size());
    }

    struct PowerReplayStep { Uint32 at, hold; bool down_done, up_done; };
    std::vector<PowerReplayStep> power_replay;
    if (const char* spec = std::getenv("BD_POWER_REPLAY")) {
        Uint32 hold = 120;
        if (const char* h = std::getenv("BD_POWER_REPLAY_HOLD"))
            hold = static_cast<Uint32>(std::max(0, std::atoi(h)));
        std::string s(spec);
        size_t start = 0;
        while (start <= s.size()) {
            size_t comma = s.find(',', start);
            std::string item = s.substr(start, comma == std::string::npos
                                               ? std::string::npos : comma - start);
            start = (comma == std::string::npos) ? s.size() + 1 : comma + 1;
            if (!item.empty()) {
                const Uint32 at = static_cast<Uint32>(std::max(0, std::atoi(item.c_str())));
                power_replay.push_back({at, hold, false, false});
                BD_LOG("POWER", "test replay at %u ms (press %u ms)", at, hold);
            }
        }
    }
    const Uint32 replay_t0 = SDL_GetTicks();

    // Diagnostic axis playback. BD_PAD_AXIS_REPLAY="14000:leftx:-32768,16000:leftx:0"
    // Drives the same controller-axis -> Android MotionEvent path a physical
    // pad uses, so headless runs can validate a title's native joystick axes.
    struct AxisReplayStep { Uint32 at; int axis; Sint16 value; bool done; };
    std::vector<AxisReplayStep> axis_replay;
    if (const char* spec = std::getenv("BD_PAD_AXIS_REPLAY")) {
        std::string s(spec);
        size_t start = 0;
        while (start <= s.size()) {
            size_t comma = s.find(',', start);
            std::string item = s.substr(start, comma == std::string::npos
                                               ? std::string::npos : comma - start);
            start = (comma == std::string::npos) ? s.size() + 1 : comma + 1;
            if (item.empty()) continue;
            size_t c1 = item.find(':');
            size_t c2 = (c1 == std::string::npos) ? std::string::npos : item.find(':', c1 + 1);
            if (c1 == std::string::npos || c2 == std::string::npos) continue;
            Uint32 at = (Uint32)std::atoi(item.substr(0, c1).c_str());
            std::string name = item.substr(c1 + 1, c2 - c1 - 1);
            while (!name.empty() && std::isspace((unsigned char)name.front())) name.erase(name.begin());
            while (!name.empty() && std::isspace((unsigned char)name.back()))  name.pop_back();
            int value = std::atoi(item.substr(c2 + 1).c_str());
            if (value < -32768) value = -32768;
            if (value > 32767) value = 32767;
            SDL_GameControllerAxis a = SDL_GameControllerGetAxisFromString(name.c_str());
            if (a == SDL_CONTROLLER_AXIS_INVALID) {
                BD_LOG("PAD", "axis replay: unknown axis '%s' — skipped", name.c_str());
                continue;
            }
            axis_replay.push_back({at, (int)a, (Sint16)value, false});
            BD_LOG("PAD", "axis replay: %s=%d at %u ms", name.c_str(), value, at);
        }
        if (!axis_replay.empty())
            BD_LOG("PAD", "axis replay armed: %zu step(s)", axis_replay.size());
    }

    auto replayInject = [&](int button, bool down) {
        const char* bname = SDL_GameControllerGetStringForButton(
            (SDL_GameControllerButton)button);
        SDL_ControllerButtonEvent cbe{};
        cbe.type = down ? SDL_CONTROLLERBUTTONDOWN : SDL_CONTROLLERBUTTONUP;
        cbe.button = (Uint8)button;
        int action = down ? jnivm::android::view::KeyEvent::ACTION_DOWN
                          : jnivm::android::view::KeyEvent::ACTION_UP;
        int keyCode = this->toAndroidKeycode(cbe);
        bd_input_observer_note_button(button, down ? 1 : 0);
        BD_LOG("PAD", "REPLAY %s btn=%d (%s) kc=%d",
               down ? "DOWN" : "UP", button, bname ? bname : "?", keyCode);
        // Route the combo through the same hotkey logic a pad press uses, so a
        // replay can validate (or falsify) the hold behaviour too.
        bd_exit_hotkey_update(button == SDL_CONTROLLER_BUTTON_START,
                              button == SDL_CONTROLLER_BUTTON_BACK,
                              down, "replay");
        if (controller_input_captured)
            return;
        // Exercise the D-pad → left-stick synthesis exactly as a real pad does,
        // even with controller_key_events = false.
        if (is_dpad_button(button))
            updateDpadAxes(bd_remap_dpad_button(button), down);
        if (!input_controller_key_events)
            return;
        if (!onKey) {
            BD_LOG("PAD", "REPLAY %s btn=%d (%s) dropped: onKey=null",
                   down ? "DOWN" : "UP", button, bname ? bname : "?");
            return;
        }
        if (keyCode == jnivm::android::view::KeyEvent::KEYCODE_UNKNOWN) {
            BD_LOG("PAD", "REPLAY %s btn=%d dropped: KEYCODE_UNKNOWN",
                   down ? "DOWN" : "UP", button);
            return;
        }
        auto dev = bd_keycode_uses_keyboard_device(keyCode)
            ? devices[INPUT_ID_KEYBOARD]
            : devices[INPUT_ID_XBOX];
        auto keyEvent = std::make_shared<jnivm::android::view::KeyEvent>(
            dev, action, keyCode, 0);
        keyEvent->downTime = bd_stamp_keyevent_downtime(
            dev->id, keyCode, action, keyEvent->timestamp);
        onKey(keyEvent);
        if (down)
            delivered_controller_keys[button] = {dev->id, keyCode};
        else
            delivered_controller_keys.erase(button);
    };

    // ---- UDP remote input (BD_INPUT_UDP=<port>) --------------------------
    // Text protocol, one command per datagram, so a harness can drive the
    // virtual cursor (axis), buttons (btn/tap) and the touch pointer (touch)
    // at runtime instead of pre-scheduling BD_PAD_REPLAY. Inert unless the
    // variable is set. Every command goes through the same path a physical pad
    // or a touchscreen would take.
    //   axis leftx 1.0        axis 0 -32768        (name or SDL axis index)
    //   btn a down | btn a up | tap a [ms]
    //   touch down 320 240 | touch move 400 240 | touch up
    int udp_fd = -1;
    if (const char* spec = std::getenv("BD_INPUT_UDP")) {
        int port = std::atoi(spec);
        if (port > 0 && port < 65536) {
            udp_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (udp_fd >= 0) {
                int one = 1;
                ::setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_addr.s_addr = htonl(INADDR_ANY);
                addr.sin_port = htons((uint16_t)port);
                if (::bind(udp_fd, (sockaddr*)&addr, sizeof(addr)) == 0) {
                    int flags = ::fcntl(udp_fd, F_GETFL, 0);
                    ::fcntl(udp_fd, F_SETFL, flags | O_NONBLOCK);
                    BD_LOG("UDP", "input channel listening on :%d", port);
                } else {
                    BD_LOG("UDP", "bind failed on :%d", port);
                    ::close(udp_fd);
                    udp_fd = -1;
                }
            }
        }
    }

    struct PendingUdpTap { Uint32 at; int button; };
    std::vector<PendingUdpTap> udp_taps;
    float udp_touch_x = 0.0f, udp_touch_y = 0.0f;
    bool udp_touch_active = false;
    // 拖拽：drag x1 y1 x2 y2 [steps] [ms] —— 章节地图这类要拖的界面用它
    struct UdpDrag {
        bool active = false;
        float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        int steps = 16, done = 0;
        Uint32 t0 = 0, dur = 600;
    };
    UdpDrag udp_drag;

    auto udpTick = [&]() {
        if (udp_fd >= 0) {
            char buf[512];
            for (;;) {
                sockaddr_in from{};
                socklen_t flen = sizeof(from);
                ssize_t n = ::recvfrom(udp_fd, buf, sizeof(buf) - 1, 0,
                                       (sockaddr*)&from, &flen);
                if (n <= 0) break;
                buf[n] = 0;
                std::string line(buf);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r' ||
                                         line.back() == ' '))
                    line.pop_back();
                if (line.empty()) continue;
                std::istringstream iss(line);
                std::string cmd;
                iss >> cmd;
                if (cmd == "axis") {
                    std::string name;
                    double value = 0.0;
                    iss >> name >> value;
                    SDL_GameControllerAxis a = SDL_GameControllerGetAxisFromString(name.c_str());
                    if (a == SDL_CONTROLLER_AXIS_INVALID)
                        a = (SDL_GameControllerAxis)std::atoi(name.c_str());
                    if (a == SDL_CONTROLLER_AXIS_INVALID) {
                        BD_LOG("UDP", "axis: unknown '%s'", name.c_str());
                        continue;
                    }
                    if (value >= -1.0 && value <= 1.0 && value != 0.0)
                        value *= 32767.0;
                    if (value > 32767.0) value = 32767.0;
                    if (value < -32768.0) value = -32768.0;
                    Sint16 raw = (Sint16)std::lround(value);
                    BD_LOG("UDP", "axis %s=%d", name.c_str(), (int)raw);
                    bd_input_observer_note_axis((int)a, raw);
                    if (!controller_input_captured)
                        dispatchControllerAxisMotion((int)a, raw);
                } else if (cmd == "btn" || cmd == "tap") {
                    std::string name, action;
                    iss >> name >> action;
                    SDL_GameControllerButton b = SDL_GameControllerGetButtonFromString(name.c_str());
                    if (b == SDL_CONTROLLER_BUTTON_INVALID) {
                        BD_LOG("UDP", "btn: unknown '%s'", name.c_str());
                        continue;
                    }
                    if (cmd == "btn" && (action == "down" || action == "up")) {
                        replayInject((int)b, action == "down");
                    } else {
                        int hold = 120;
                        if (action.size() > 0) hold = std::max(1, std::atoi(action.c_str()));
                        replayInject((int)b, true);
                        udp_taps.push_back({SDL_GetTicks() + (Uint32)hold, (int)b});
                    }
                } else if (cmd == "touch") {
                    std::string op;
                    iss >> op;
                    float x = udp_touch_x, y = udp_touch_y;
                    iss >> x >> y;
                    const float dw = (float)bd_device_display_width();
                    const float dh = (float)bd_device_display_height();
                    if (op == "down") {
                        udp_touch_x = x; udp_touch_y = y; udp_touch_active = true;
                        injectTouch(0, x, y, dw, dh, true, "udp");
                    } else if (op == "move") {
                        udp_touch_x = x; udp_touch_y = y;
                        injectTouch(0, x, y, dw, dh, true, "udp");
                    } else if (op == "up") {
                        injectTouch(0, udp_touch_x, udp_touch_y, dw, dh, false, "udp");
                        udp_touch_active = false;
                    }
                    BD_LOG("UDP", "touch %s %.0f,%.0f", op.c_str(), x, y);
                } else if (cmd == "drag") {
                    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
                    iss >> x1 >> y1 >> x2 >> y2;
                    int steps = 16;
                    int ms = 600;
                    iss >> steps >> ms;
                    if (steps < 2) steps = 2;
                    if (ms < 60) ms = 60;
                    const float dw = (float)bd_device_display_width();
                    const float dh = (float)bd_device_display_height();
                    udp_drag.active = true;
                    udp_drag.x1 = x1; udp_drag.y1 = y1;
                    udp_drag.x2 = x2; udp_drag.y2 = y2;
                    udp_drag.steps = steps;
                    udp_drag.done = 0;
                    udp_drag.t0 = SDL_GetTicks();
                    udp_drag.dur = (Uint32)ms;
                    injectTouch(0, x1, y1, dw, dh, true, "udp-drag");
                    BD_LOG("UDP", "drag %.0f,%.0f -> %.0f,%.0f steps=%d ms=%d",
                           x1, y1, x2, y2, steps, ms);
                } else if (cmd == "mark") {
                    std::string tag;
                    std::getline(iss, tag);
                    BD_LOG("UDP", "mark%s", tag.c_str());
                } else {
                    BD_LOG("UDP", "unknown command '%s'", line.c_str());
                }
            }
        }
        if (!udp_taps.empty()) {
            Uint32 now = SDL_GetTicks();
            for (auto it = udp_taps.begin(); it != udp_taps.end();) {
                if (now >= it->at) {
                    replayInject(it->button, false);
                    it = udp_taps.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (udp_drag.active) {
            const float dw = (float)bd_device_display_width();
            const float dh = (float)bd_device_display_height();
            Uint32 now = SDL_GetTicks();
            float p = udp_drag.dur == 0 ? 1.0f
                    : (float)(now - udp_drag.t0) / (float)udp_drag.dur;
            if (p > 1.0f) p = 1.0f;
            int want = (int)(p * (float)udp_drag.steps);
            while (udp_drag.done < want) {
                udp_drag.done++;
                float k = (float)udp_drag.done / (float)udp_drag.steps;
                injectTouch(0,
                            udp_drag.x1 + (udp_drag.x2 - udp_drag.x1) * k,
                            udp_drag.y1 + (udp_drag.y2 - udp_drag.y1) * k,
                            dw, dh, true, "udp-drag");
            }
            if (p >= 1.0f) {
                injectTouch(0, udp_drag.x2, udp_drag.y2, dw, dh, false, "udp-drag");
                BD_LOG("UDP", "drag done %.0f,%.0f -> %.0f,%.0f",
                       udp_drag.x1, udp_drag.y1, udp_drag.x2, udp_drag.y2);
                udp_drag.active = false;
            }
        }
    };

    auto replayTick = [&]() {
        if (replay.empty() && power_replay.empty() && axis_replay.empty()) return;
        Uint32 now = SDL_GetTicks() - replay_t0;
        for (auto& step : axis_replay) {
            if (!step.done && now >= step.at) {
                step.done = true;
                BD_LOG("PAD", "AXIS REPLAY axis=%d value=%d", step.axis, (int)step.value);
                bd_input_observer_note_axis(step.axis, step.value);
                if (!controller_input_captured)
                    dispatchControllerAxisMotion(step.axis, step.value);
            }
        }
        for (auto& step : replay) {
            if (!step.down_done && now >= step.at) {
                step.down_done = true;
                replayInject(step.button, true);
            } else if (step.down_done && !step.up_done && now >= step.at + step.hold) {
                step.up_done = true;
                replayInject(step.button, false);
            }
        }
        for (auto& step : power_replay) {
            bool down = false;
            bool inject = false;
            if (!step.down_done && now >= step.at) {
                step.down_done = true;
                down = true;
                inject = true;
            } else if (step.down_done && !step.up_done && now >= step.at + step.hold) {
                step.up_done = true;
                inject = true;
            }
            if (inject) {
                SDL_Event event{};
                event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
                event.key.type = event.type;
                event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
                event.key.keysym.scancode = SDL_SCANCODE_POWER;
                event.key.keysym.sym = SDL_GetKeyFromScancode(SDL_SCANCODE_POWER);
                SDL_PushEvent(&event);
            }
        }
    };

    bool power_key_down = false;
    bool suppress_power_key_up = false;
    Uint32 ignore_power_until = 0;
    while (running) {
        const bool capture_requested =
            g_controller_input_captured.load(std::memory_order_acquire);
        if (capture_requested != controller_input_captured) {
            if (capture_requested) {
                for (const auto& entry : delivered_controller_keys) {
                    const int device_id = entry.second.first;
                    const int key_code = entry.second.second;
                    auto device = devices[device_id];
                    if (!device || !onKey)
                        continue;
                    auto key_event = std::make_shared<jnivm::android::view::KeyEvent>(
                        device, jnivm::android::view::KeyEvent::ACTION_UP,
                        key_code, 0);
                    key_event->downTime = bd_stamp_keyevent_downtime(
                        device_id, key_code,
                        jnivm::android::view::KeyEvent::ACTION_UP,
                        key_event->timestamp);
                    onKey(key_event);
                }
                delivered_controller_keys.clear();
                bool axes_active = mDpadAxisX != 0.f || mDpadAxisY != 0.f;
                for (const auto& axis : mControllerAxisState)
                    axes_active = axes_active || axis.second != 0.f;
                if (axes_active) {
                    for (int button : {SDL_CONTROLLER_BUTTON_DPAD_UP,
                                   SDL_CONTROLLER_BUTTON_DPAD_DOWN,
                                   SDL_CONTROLLER_BUTTON_DPAD_LEFT,
                                   SDL_CONTROLLER_BUTTON_DPAD_RIGHT})
                        updateDpadAxes(button, false);
                    for (int axis : {SDL_CONTROLLER_AXIS_LEFTX,
                                 SDL_CONTROLLER_AXIS_LEFTY,
                                 SDL_CONTROLLER_AXIS_RIGHTX,
                                 SDL_CONTROLLER_AXIS_RIGHTY,
                                 SDL_CONTROLLER_AXIS_TRIGGERLEFT,
                                 SDL_CONTROLLER_AXIS_TRIGGERRIGHT})
                        dispatchControllerAxisMotion(axis, 0);
                }
                BD_LOG("PAD", "controller input captured; sent neutral/release state");
            } else {
                BD_LOG("PAD", "controller input released to Unity");
            }
            controller_input_captured = capture_requested;
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_JOYDEVICEADDED:
            case SDL_JOYDEVICEREMOVED:
                bd_haptics::refresh_devices();
                break;
            case SDL_QUIT:
                running = false;
                break;

            case SDL_KEYDOWN:
            case SDL_KEYUP: {
                if (e.key.keysym.scancode == SDL_SCANCODE_POWER) {
                    const bool down = e.type == SDL_KEYDOWN;
                    if (down && ignore_power_until &&
                        !SDL_TICKS_PASSED(SDL_GetTicks(), ignore_power_until)) {
                        suppress_power_key_up = true;
                        BD_LOG("POWER", "ignored wake-key event after standby");
                        break;
                    }
                    if (!down && suppress_power_key_up) {
                        suppress_power_key_up = false;
                        break;
                    }
                    if (down && !power_key_down) {
                        power_key_down = true;
                        bd_haptics::set_suspended(true);
                        BD_LOG("POWER", "power key down");
                        if (onPowerKey) onPowerKey(true);
                    } else if (!down && power_key_down) {
                        power_key_down = false;
                        if (onPowerKey) onPowerKey(false);
                        bd_haptics::set_suspended(false);
                        // Some wake-capable input drivers leave the wake press
                        // queued for SDL. Discard that paired event, but allow
                        // the next deliberate power press shortly afterward.
                        ignore_power_until = SDL_GetTicks() + 500;
                    }
                    break;
                }
                if (e.key.keysym.scancode == SDL_SCANCODE_VOLUMEUP ||
                    e.key.keysym.scancode == SDL_SCANCODE_VOLUMEDOWN) {
                    if (bd_sys_volume_owns_keys()) {
                        if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                            bd_sys_volume_adjust(
                                e.key.keysym.scancode == SDL_SCANCODE_VOLUMEUP ? +1 : -1);
                        }
                        break;
                    }
                }
                if (!onKey)
                    break;
                int action = (e.type == SDL_KEYDOWN) ? jnivm::android::view::KeyEvent::ACTION_DOWN : jnivm::android::view::KeyEvent::ACTION_UP;
                int keyCode = InputBackend::toAndroidKeycode(e.key.keysym.scancode);
                bd_exit_hotkey_update(e.key.keysym.scancode == SDL_SCANCODE_RETURN,
                                      e.key.keysym.scancode == SDL_SCANCODE_ESCAPE,
                                      action == jnivm::android::view::KeyEvent::ACTION_DOWN,
                                      "keyboard");
                if (e.type == SDL_KEYDOWN) {
                    BD_DEBUG("INPUT", "KEYDOWN scancode=%d -> KEYCODE=%d",
                            e.key.keysym.scancode, keyCode);
                }
                auto keyEvent = std::make_shared<jnivm::android::view::KeyEvent>(devices[INPUT_ID_KEYBOARD], action, keyCode, 0);
                keyEvent->downTime = bd_stamp_keyevent_downtime(
                    INPUT_ID_KEYBOARD, keyCode, action, keyEvent->timestamp);
                onKey(keyEvent);
                break;
            }

            case SDL_MOUSEMOTION: {
                if (!onMotion)
                    break;

                // In touch screen emulation move events are only generated when a button is pressed.
                if (input_mouse_touch_mode && !buttonState)
                    break;

                // Mouse motion is a generic motion event.
                auto motionEvent = std::make_shared<jnivm::android::view::MotionEvent>(devices[INPUT_ID_MOUSE],
                    buttonState == 0 ? jnivm::android::view::MotionEvent::ACTION_HOVER_MOVE : jnivm::android::view::MotionEvent::ACTION_MOVE,
                    (float)e.motion.x, (float)e.motion.y);
                motionEvent->buttonState = buttonState;
                onMotion(motionEvent);
                break;
            }

            case SDL_MOUSEBUTTONDOWN: {
                if (!onMotion)
                    break;

                int previousButtonState = buttonState; // Store previous state for comparison

                // Update button state based on which button was pressed
                if (e.button.button == SDL_BUTTON_LEFT)
                    buttonState |= jnivm::android::view::MotionEvent::BUTTON_PRIMARY;
                if (e.button.button == SDL_BUTTON_RIGHT)
                    buttonState |= jnivm::android::view::MotionEvent::BUTTON_SECONDARY;
                if (e.button.button == SDL_BUTTON_MIDDLE)
                    buttonState |= jnivm::android::view::MotionEvent::BUTTON_TERTIARY;

                // Create the main motion event
                auto motionEvent = std::make_shared<jnivm::android::view::MotionEvent>(
                    devices[INPUT_ID_MOUSE],
                    jnivm::android::view::MotionEvent::ACTION_DOWN,
                    (float)e.button.x, (float)e.button.y);

                if (input_mouse_touch_mode) {
                    if(previousButtonState != 0)
                        break; // Don't send another event if another button is already pressed down
                    motionEvent->buttonState = jnivm::android::view::MotionEvent::BUTTON_PRIMARY;
                } else
                    motionEvent->buttonState = buttonState;

                // In non-touch mode, send an additional button press event
                if (!input_mouse_touch_mode && input_mouse_accurate_mode) {
                    auto motionEvent2 = std::make_shared<jnivm::android::view::MotionEvent>(
                        devices[INPUT_ID_MOUSE],
                        jnivm::android::view::MotionEvent::ACTION_BUTTON_PRESS,
                        (float)e.button.x, (float)e.button.y);
                    motionEvent2->buttonState = buttonState;
                    onMotion(motionEvent2);

                    if(previousButtonState == 0) // Additional HOVER_EXIT event is sent when the first button is pressed
                    {
                        auto motionEvent3 = std::make_shared<jnivm::android::view::MotionEvent>(
                            devices[INPUT_ID_MOUSE],
                            jnivm::android::view::MotionEvent::ACTION_HOVER_EXIT,
                            (float)e.button.x, (float)e.button.y);
                            motionEvent3->buttonState = buttonState;
                            onMotion(motionEvent3);
                    }
                }

                onMotion(motionEvent);
                break;
            }

            case SDL_MOUSEBUTTONUP: {
                if (!onMotion)
                    break;

                // Update button state based on which button was released
                if (e.button.button == SDL_BUTTON_LEFT)
                    buttonState &= ~jnivm::android::view::MotionEvent::BUTTON_PRIMARY;
                if (e.button.button == SDL_BUTTON_RIGHT)
                    buttonState &= ~jnivm::android::view::MotionEvent::BUTTON_SECONDARY;
                if (e.button.button == SDL_BUTTON_MIDDLE)
                    buttonState &= ~jnivm::android::view::MotionEvent::BUTTON_TERTIARY;

                // Create the main motion event
                auto motionEvent = std::make_shared<jnivm::android::view::MotionEvent>(
                    devices[INPUT_ID_MOUSE],
                    jnivm::android::view::MotionEvent::ACTION_UP,
                    (float)e.button.x, (float)e.button.y);

                if (input_mouse_touch_mode)
                {
                    if(buttonState != 0)
                        break; // Don't send another event if another button is still pressed down
                    motionEvent->buttonState = 0;
                }
                else
                    motionEvent->buttonState = buttonState;

                // In non-touch mode, send an additional button release event
                if (!input_mouse_touch_mode && input_mouse_accurate_mode) {
                    auto motionEvent2 = std::make_shared<jnivm::android::view::MotionEvent>(
                        devices[INPUT_ID_MOUSE],
                        jnivm::android::view::MotionEvent::ACTION_BUTTON_RELEASE,
                        (float)e.button.x, (float)e.button.y);
                    motionEvent2->buttonState = buttonState;
                    onMotion(motionEvent2);

                    if(buttonState == 0) // Additional HOVER_ENTER event is sent when the last button is released
                    {
                        auto motionEvent3 = std::make_shared<jnivm::android::view::MotionEvent>(
                            devices[INPUT_ID_MOUSE],
                            jnivm::android::view::MotionEvent::ACTION_HOVER_ENTER,
                            (float)e.button.x, (float)e.button.y);
                            motionEvent3->buttonState = buttonState;
                            onMotion(motionEvent3);
                    }
                }

                onMotion(motionEvent);
                break;
            }

            case SDL_CONTROLLERAXISMOTION: {
                bd_input_observer_note_axis(e.caxis.axis, e.caxis.value);
                if (!controller_input_captured)
                    dispatchControllerAxisMotion(e.caxis.axis, e.caxis.value);
                break;
            }

            case SDL_CONTROLLERBUTTONDOWN:
            case SDL_CONTROLLERBUTTONUP: {
                const bool down = e.type == SDL_CONTROLLERBUTTONDOWN;
                const uint8_t physicalButton = e.cbutton.button;
                // Notify plugins about the raw SDL event before the Android
                // compatibility path can filter or remap it.
                bd_input_observer_note_button(physicalButton, down ? 1 : 0);
                bd_exit_hotkey_update(physicalButton == SDL_CONTROLLER_BUTTON_START,
                                      physicalButton == SDL_CONTROLLER_BUTTON_BACK,
                                      down, "controller");
                if (controller_input_captured)
                    break;
                if (!input_enable_controller)
                    break;
                // D-pad → left-stick axes must happen even when controller key
                // events are disabled; many handhelds have no analog stick.
                if (is_dpad_button(physicalButton))
                    updateDpadAxes(bd_remap_dpad_button(physicalButton), down);
                if (!onKey && input_controller_key_events)
                    break;
                int action  = (e.type == SDL_CONTROLLERBUTTONDOWN)
                              ? jnivm::android::view::KeyEvent::ACTION_DOWN
                              : jnivm::android::view::KeyEvent::ACTION_UP;
                int logicalButton = bd_remap_dpad_button(physicalButton);
                int keyCode = toAndroidKeycode(e.cbutton);
                // Ground truth for which button SDL reported for the key the user
                // actually pressed. Pair with the PAD-MAP dump to name the exact
                // mapping-table entry responsible.
                {
                    const char* bname = SDL_GameControllerGetStringForButton(
                        (SDL_GameControllerButton)physicalButton);
                    BD_LOG("PAD", "%s btn=%d (%s) kc=%d remapped=%s start=%d select=%d",
                           (action == jnivm::android::view::KeyEvent::ACTION_DOWN) ? "DOWN" : "UP",
                           (int)physicalButton, bname ? bname : "?",
                           keyCode, g_button_remap.count(logicalButton) ? "yes" : "no",
                           (int)(physicalButton == SDL_CONTROLLER_BUTTON_START),
                           (int)(physicalButton == SDL_CONTROLLER_BUTTON_BACK));
                }
                if (!input_controller_key_events)
                    break;
                auto keyDev = bd_keycode_uses_keyboard_device(keyCode)
                    ? devices[INPUT_ID_KEYBOARD]
                    : devices[INPUT_ID_XBOX];
                auto keyEvent = std::make_shared<jnivm::android::view::KeyEvent>(
                    keyDev, action, keyCode, 0);
                keyEvent->downTime = bd_stamp_keyevent_downtime(
                    keyDev->id, keyCode, action, keyEvent->timestamp);

                onKey(keyEvent);
                if (action == jnivm::android::view::KeyEvent::ACTION_DOWN)
                    delivered_controller_keys[physicalButton] = {
                        keyDev->id, keyCode};
                else
                    delivered_controller_keys.erase(physicalButton);
                if (onMotion && bd_keycode_uses_keyboard_device(keyCode) &&
                    action == jnivm::android::view::KeyEvent::ACTION_UP) {
                    auto dev = devices[INPUT_ID_XBOX];
                    auto flushEvent = std::make_shared<jnivm::android::view::MotionEvent>(
                        dev, jnivm::android::view::MotionEvent::ACTION_MOVE, 0.0f, 0.0f);
                    flushEvent->axisValues = mControllerAxisState;
                    BD_LOG("PAD", "flush neutral motion after keyboard-remapped keycode=%d", keyCode);
                    onMotion(flushEvent);
                }
                break;
            }

            default:
                break;
            }
        }
        bd_haptics::update();
        SDL_Delay(4); // Be a good citizen
        replayTick();
        udpTick();
    }
    bd_haptics::shutdown();
}

// Edge-trigger a synthesized KeyEvent for one axis-direction slot.
// value in [-1,1] (sticks) or [0,1] (triggers); sign = ±1 selects the slot.
static void bd_axis_synth(BD_AxisDir dir, float value, int sign,
                          const std::shared_ptr<jnivm::android::view::InputDevice>& dev,
                          std::function<void(std::shared_ptr<jnivm::android::view::KeyEvent>)>& onKey)
{
    auto it = g_axis_remap.find(dir);
    if (it == g_axis_remap.end()) return;        // not bound -> ignore
    if (!onKey) return;
    int keycode = it->second;
    float v = value * (float)sign;               // make "press direction" positive
    bool& pressed = g_axis_pressed[dir];
    if (!pressed && v >= BD_AXIS_PRESS_THR) {
        pressed = true;
        auto ev = std::make_shared<jnivm::android::view::KeyEvent>(
            dev, jnivm::android::view::KeyEvent::ACTION_DOWN, keycode, 0);
        ev->downTime = bd_stamp_keyevent_downtime(
            dev->id, keycode, jnivm::android::view::KeyEvent::ACTION_DOWN, ev->timestamp);
        onKey(ev);
    } else if (pressed && v <= BD_AXIS_RELEASE_THR) {
        pressed = false;
        auto ev = std::make_shared<jnivm::android::view::KeyEvent>(
            dev, jnivm::android::view::KeyEvent::ACTION_UP, keycode, 0);
        ev->downTime = bd_stamp_keyevent_downtime(
            dev->id, keycode, jnivm::android::view::KeyEvent::ACTION_UP, ev->timestamp);
        onKey(ev);
    }
}

static void bd_axis_synth_pair(BD_AxisDir negativeDir, BD_AxisDir positiveDir, float value,
                               const std::shared_ptr<jnivm::android::view::InputDevice>& dev,
                               std::function<void(std::shared_ptr<jnivm::android::view::KeyEvent>)>& onKey)
{
    if (value < 0.0f) {
        bd_axis_synth(positiveDir, value, +1, dev, onKey);
        bd_axis_synth(negativeDir, value, -1, dev, onKey);
    } else if (value > 0.0f) {
        bd_axis_synth(negativeDir, value, -1, dev, onKey);
        bd_axis_synth(positiveDir, value, +1, dev, onKey);
    } else {
        bd_axis_synth(negativeDir, value, -1, dev, onKey);
        bd_axis_synth(positiveDir, value, +1, dev, onKey);
    }
}

int InputBackend::toAndroidKeycode(SDL_ControllerButtonEvent sdl_button)
{
    int button = bd_remap_dpad_button(sdl_button.button);
    auto it = g_button_remap.find(button);
    if (it != g_button_remap.end()) {
        return it->second;
    }
    switch (button) {
    case SDL_CONTROLLER_BUTTON_A:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_B;
    case SDL_CONTROLLER_BUTTON_B:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_A;
    case SDL_CONTROLLER_BUTTON_X:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_Y;
    case SDL_CONTROLLER_BUTTON_Y:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_X;
    case SDL_CONTROLLER_BUTTON_BACK:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_SELECT;
    case SDL_CONTROLLER_BUTTON_GUIDE:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_MODE;
    case SDL_CONTROLLER_BUTTON_START:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_START;
    case SDL_CONTROLLER_BUTTON_LEFTSTICK:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_THUMBL;
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_THUMBR;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_L1;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
        return jnivm::android::view::KeyEvent::KEYCODE_BUTTON_R1;
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_UP;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_DOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_LEFT;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_RIGHT;
    default:
        return jnivm::android::view::KeyEvent::KEYCODE_UNKNOWN;
    }
}

int InputBackend::toAndroidKeycode(SDL_Scancode sdl_scancode)
{
    auto dpad_it = g_dpad_scancode_remap.find(sdl_scancode);
    if (dpad_it != g_dpad_scancode_remap.end()) {
        return dpad_it->second;
    }
    auto it = g_scancode_remap.find(sdl_scancode);
    if (it != g_scancode_remap.end()) {
        return it->second;
    }
    switch (sdl_scancode) {
    case SDL_SCANCODE_0:
        return jnivm::android::view::KeyEvent::KEYCODE_0;
    case SDL_SCANCODE_1:
        return jnivm::android::view::KeyEvent::KEYCODE_1;
    case SDL_SCANCODE_2:
        return jnivm::android::view::KeyEvent::KEYCODE_2;
    case SDL_SCANCODE_3:
        return jnivm::android::view::KeyEvent::KEYCODE_3;
    case SDL_SCANCODE_4:
        return jnivm::android::view::KeyEvent::KEYCODE_4;
    case SDL_SCANCODE_5:
        return jnivm::android::view::KeyEvent::KEYCODE_5;
    case SDL_SCANCODE_6:
        return jnivm::android::view::KeyEvent::KEYCODE_6;
    case SDL_SCANCODE_7:
        return jnivm::android::view::KeyEvent::KEYCODE_7;
    case SDL_SCANCODE_8:
        return jnivm::android::view::KeyEvent::KEYCODE_8;
    case SDL_SCANCODE_9:
        return jnivm::android::view::KeyEvent::KEYCODE_9;
    case SDL_SCANCODE_A:
        return jnivm::android::view::KeyEvent::KEYCODE_A;
    case SDL_SCANCODE_APOSTROPHE:
        return jnivm::android::view::KeyEvent::KEYCODE_APOSTROPHE;
    case SDL_SCANCODE_B:
        return jnivm::android::view::KeyEvent::KEYCODE_B;
    case SDL_SCANCODE_BACKSLASH:
        return jnivm::android::view::KeyEvent::KEYCODE_BACKSLASH;
    case SDL_SCANCODE_BACKSPACE:
        return jnivm::android::view::KeyEvent::KEYCODE_DEL;
    case SDL_SCANCODE_C:
        return jnivm::android::view::KeyEvent::KEYCODE_C;
    case SDL_SCANCODE_CAPSLOCK:
        return jnivm::android::view::KeyEvent::KEYCODE_CAPS_LOCK;
    case SDL_SCANCODE_CLEAR:
        return jnivm::android::view::KeyEvent::KEYCODE_CLEAR;
    case SDL_SCANCODE_COMMA:
        return jnivm::android::view::KeyEvent::KEYCODE_COMMA;
    case SDL_SCANCODE_D:
        return jnivm::android::view::KeyEvent::KEYCODE_D;
    case SDL_SCANCODE_DELETE:
        return jnivm::android::view::KeyEvent::KEYCODE_FORWARD_DEL;
    case SDL_SCANCODE_DOWN:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_DOWN;
    case SDL_SCANCODE_E:
        return jnivm::android::view::KeyEvent::KEYCODE_E;
    case SDL_SCANCODE_END:
        return jnivm::android::view::KeyEvent::KEYCODE_MOVE_END;
    case SDL_SCANCODE_EQUALS:
        return jnivm::android::view::KeyEvent::KEYCODE_EQUALS;
    case SDL_SCANCODE_ESCAPE:
        return jnivm::android::view::KeyEvent::KEYCODE_ESCAPE;
    case SDL_SCANCODE_F:
        return jnivm::android::view::KeyEvent::KEYCODE_F;
    case SDL_SCANCODE_F1:
        return jnivm::android::view::KeyEvent::KEYCODE_F1;
    case SDL_SCANCODE_F2:
        return jnivm::android::view::KeyEvent::KEYCODE_F2;
    case SDL_SCANCODE_F3:
        return jnivm::android::view::KeyEvent::KEYCODE_F3;
    case SDL_SCANCODE_F4:
        return jnivm::android::view::KeyEvent::KEYCODE_F4;
    case SDL_SCANCODE_F5:
        return jnivm::android::view::KeyEvent::KEYCODE_F5;
    case SDL_SCANCODE_F6:
        return jnivm::android::view::KeyEvent::KEYCODE_F6;
    case SDL_SCANCODE_F7:
        return jnivm::android::view::KeyEvent::KEYCODE_F7;
    case SDL_SCANCODE_F8:
        return jnivm::android::view::KeyEvent::KEYCODE_F8;
    case SDL_SCANCODE_F9:
        return jnivm::android::view::KeyEvent::KEYCODE_F9;
    case SDL_SCANCODE_F10:
        return jnivm::android::view::KeyEvent::KEYCODE_F10;
    case SDL_SCANCODE_F11:
        return jnivm::android::view::KeyEvent::KEYCODE_F11;
    case SDL_SCANCODE_F12:
        return jnivm::android::view::KeyEvent::KEYCODE_F12;
    case SDL_SCANCODE_G:
        return jnivm::android::view::KeyEvent::KEYCODE_G;
    case SDL_SCANCODE_GRAVE:
        return jnivm::android::view::KeyEvent::KEYCODE_GRAVE;
    case SDL_SCANCODE_H:
        return jnivm::android::view::KeyEvent::KEYCODE_H;
    case SDL_SCANCODE_HOME:
        return jnivm::android::view::KeyEvent::KEYCODE_MOVE_HOME;
    case SDL_SCANCODE_I:
        return jnivm::android::view::KeyEvent::KEYCODE_I;
    case SDL_SCANCODE_INSERT:
        return jnivm::android::view::KeyEvent::KEYCODE_INSERT;
    case SDL_SCANCODE_J:
        return jnivm::android::view::KeyEvent::KEYCODE_J;
    case SDL_SCANCODE_K:
        return jnivm::android::view::KeyEvent::KEYCODE_K;
    case SDL_SCANCODE_KP_0:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_0;
    case SDL_SCANCODE_KP_1:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_1;
    case SDL_SCANCODE_KP_2:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_2;
    case SDL_SCANCODE_KP_3:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_3;
    case SDL_SCANCODE_KP_4:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_4;
    case SDL_SCANCODE_KP_5:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_5;
    case SDL_SCANCODE_KP_6:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_6;
    case SDL_SCANCODE_KP_7:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_7;
    case SDL_SCANCODE_KP_8:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_8;
    case SDL_SCANCODE_KP_9:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_9;
    case SDL_SCANCODE_KP_DIVIDE:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_DIVIDE;
    case SDL_SCANCODE_KP_ENTER:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_ENTER;
    case SDL_SCANCODE_KP_MINUS:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_SUBTRACT;
    case SDL_SCANCODE_KP_MULTIPLY:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_MULTIPLY;
    case SDL_SCANCODE_KP_PERIOD:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_DOT;
    case SDL_SCANCODE_KP_PLUS:
        return jnivm::android::view::KeyEvent::KEYCODE_NUMPAD_ADD;
    case SDL_SCANCODE_L:
        return jnivm::android::view::KeyEvent::KEYCODE_L;
    case SDL_SCANCODE_LALT:
        return jnivm::android::view::KeyEvent::KEYCODE_ALT_LEFT;
    case SDL_SCANCODE_LCTRL:
        return jnivm::android::view::KeyEvent::KEYCODE_CTRL_LEFT;
    case SDL_SCANCODE_LEFT:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_LEFT;
    case SDL_SCANCODE_LEFTBRACKET:
        return jnivm::android::view::KeyEvent::KEYCODE_LEFT_BRACKET;
    case SDL_SCANCODE_LSHIFT:
        return jnivm::android::view::KeyEvent::KEYCODE_SHIFT_LEFT;
    case SDL_SCANCODE_M:
        return jnivm::android::view::KeyEvent::KEYCODE_M;
    case SDL_SCANCODE_MENU:
        return jnivm::android::view::KeyEvent::KEYCODE_MENU;
    case SDL_SCANCODE_MINUS:
        return jnivm::android::view::KeyEvent::KEYCODE_MINUS;
    case SDL_SCANCODE_MUTE:
        return jnivm::android::view::KeyEvent::KEYCODE_MUTE;
    case SDL_SCANCODE_N:
        return jnivm::android::view::KeyEvent::KEYCODE_N;
    case SDL_SCANCODE_NUMLOCKCLEAR:
        return jnivm::android::view::KeyEvent::KEYCODE_NUM_LOCK;
    case SDL_SCANCODE_O:
        return jnivm::android::view::KeyEvent::KEYCODE_O;
    case SDL_SCANCODE_P:
        return jnivm::android::view::KeyEvent::KEYCODE_P;
    case SDL_SCANCODE_PAGEDOWN:
        return jnivm::android::view::KeyEvent::KEYCODE_PAGE_DOWN;
    case SDL_SCANCODE_PAGEUP:
        return jnivm::android::view::KeyEvent::KEYCODE_PAGE_UP;
    case SDL_SCANCODE_PAUSE:
        return jnivm::android::view::KeyEvent::KEYCODE_BREAK;
    case SDL_SCANCODE_PERIOD:
        return jnivm::android::view::KeyEvent::KEYCODE_PERIOD;
    case SDL_SCANCODE_POWER:
        return jnivm::android::view::KeyEvent::KEYCODE_POWER;
    case SDL_SCANCODE_PRINTSCREEN:
        return jnivm::android::view::KeyEvent::KEYCODE_SYSRQ;
    case SDL_SCANCODE_Q:
        return jnivm::android::view::KeyEvent::KEYCODE_Q;
    case SDL_SCANCODE_R:
        return jnivm::android::view::KeyEvent::KEYCODE_R;
    case SDL_SCANCODE_RALT:
        return jnivm::android::view::KeyEvent::KEYCODE_ALT_RIGHT;
    case SDL_SCANCODE_RCTRL:
        return jnivm::android::view::KeyEvent::KEYCODE_CTRL_RIGHT;
    case SDL_SCANCODE_RETURN:
        return jnivm::android::view::KeyEvent::KEYCODE_ENTER;
    case SDL_SCANCODE_RIGHT:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_RIGHT;
    case SDL_SCANCODE_RIGHTBRACKET:
        return jnivm::android::view::KeyEvent::KEYCODE_RIGHT_BRACKET;
    case SDL_SCANCODE_RSHIFT:
        return jnivm::android::view::KeyEvent::KEYCODE_SHIFT_RIGHT;
    case SDL_SCANCODE_S:
        return jnivm::android::view::KeyEvent::KEYCODE_S;
    case SDL_SCANCODE_SCROLLLOCK:
        return jnivm::android::view::KeyEvent::KEYCODE_SCROLL_LOCK;
    case SDL_SCANCODE_SELECT:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_CENTER;
    case SDL_SCANCODE_SEMICOLON:
        return jnivm::android::view::KeyEvent::KEYCODE_SEMICOLON;
    case SDL_SCANCODE_SLASH:
        return jnivm::android::view::KeyEvent::KEYCODE_SLASH;
    case SDL_SCANCODE_SPACE:
        return jnivm::android::view::KeyEvent::KEYCODE_SPACE;
    case SDL_SCANCODE_T:
        return jnivm::android::view::KeyEvent::KEYCODE_T;
    case SDL_SCANCODE_TAB:
        return jnivm::android::view::KeyEvent::KEYCODE_TAB;
    case SDL_SCANCODE_U:
        return jnivm::android::view::KeyEvent::KEYCODE_U;
    case SDL_SCANCODE_UP:
        return jnivm::android::view::KeyEvent::KEYCODE_DPAD_UP;
    case SDL_SCANCODE_V:
        return jnivm::android::view::KeyEvent::KEYCODE_V;
    case SDL_SCANCODE_VOLUMEDOWN:
        return jnivm::android::view::KeyEvent::KEYCODE_VOLUME_DOWN;
    case SDL_SCANCODE_VOLUMEUP:
        return jnivm::android::view::KeyEvent::KEYCODE_VOLUME_UP;
    case SDL_SCANCODE_W:
        return jnivm::android::view::KeyEvent::KEYCODE_W;
    case SDL_SCANCODE_X:
        return jnivm::android::view::KeyEvent::KEYCODE_X;
    case SDL_SCANCODE_Y:
        return jnivm::android::view::KeyEvent::KEYCODE_Y;
    case SDL_SCANCODE_Z:
        return jnivm::android::view::KeyEvent::KEYCODE_Z;
    default:
        return jnivm::android::view::KeyEvent::KEYCODE_UNKNOWN;
    }
}

// constexpr int InputBackend::toAndroidMetaState(SDL_KeyboardEvent event)
// {
//     SDL_Keymod mods = event.keysym.mod;
// }

void InputBackend::stop()
{
    running = false;
}

bool InputBackend::injectTouch(int pointerId, float x, float y,
                               float designWidth, float designHeight,
                               bool down, const char* source)
{
    if (!onMotion || designWidth <= 0.0f || designHeight <= 0.0f ||
        !std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(designWidth) || !std::isfinite(designHeight))
        return false;

    const int displayWidth = bd_device_display_width();
    const int displayHeight = bd_device_display_height();
    if (displayWidth <= 0 || displayHeight <= 0)
        return false;

    const float touchX = x * (static_cast<float>(displayWidth) / designWidth);
    const float touchY = y * (static_cast<float>(displayHeight) / designHeight);
    std::vector<jnivm::android::view::MotionEvent::Pointer> before;
    for (const auto& active : g_injected_active_touches) {
        before.push_back({
            active.first,
            active.second.x,
            active.second.y
        });
    }

    const bool wasActive =
        g_injected_active_touches.find(pointerId) != g_injected_active_touches.end();

    long eventDownTime = 0;
    if (down) {
        if (wasActive) {
            auto& active = g_injected_active_touches[pointerId];
            active.x = touchX;
            active.y = touchY;
            eventDownTime = bd_active_touch_downtime_or(active.downTime);
        } else {
            auto motionTimeProbe = std::make_shared<jnivm::android::view::MotionEvent>(
                devices[INPUT_ID_MOUSE], jnivm::android::view::MotionEvent::ACTION_MOVE,
                touchX, touchY);
            eventDownTime = bd_active_touch_downtime_or(motionTimeProbe->timestamp);
            g_injected_active_touches[pointerId] = {
                touchX,
                touchY,
                eventDownTime
            };
        }
    } else {
        auto active = g_injected_active_touches.find(pointerId);
        if (active == g_injected_active_touches.end())
            return false;
        eventDownTime = bd_active_touch_downtime_or(active->second.downTime);
        g_injected_active_touches.erase(active);
    }

    std::vector<jnivm::android::view::MotionEvent::Pointer> after;
    for (const auto& active : g_injected_active_touches) {
        after.push_back({
            active.first,
            active.second.x,
            active.second.y
        });
    }

    auto& eventPointers = down ? after : before;
    if (eventPointers.empty())
        eventPointers.push_back({pointerId, touchX, touchY});
    int action = down
        ? jnivm::android::view::MotionEvent::ACTION_DOWN
        : jnivm::android::view::MotionEvent::ACTION_UP;
    if (down && wasActive) {
        action = jnivm::android::view::MotionEvent::ACTION_MOVE;
    } else if ((down ? before.size() : after.size()) > 0) {
        int pointerIndex = 0;
        for (size_t i = 0; i < eventPointers.size(); ++i) {
            if (eventPointers[i].id == pointerId) {
                pointerIndex = static_cast<int>(i);
                break;
            }
        }
        action = (pointerIndex << 8) |
            (down ? jnivm::android::view::MotionEvent::ACTION_POINTER_DOWN
                  : jnivm::android::view::MotionEvent::ACTION_POINTER_UP);
    }

    auto motionEvent = std::make_shared<jnivm::android::view::MotionEvent>(
        devices[INPUT_ID_MOUSE], action, touchX, touchY);
    if (eventDownTime > 0)
        motionEvent->downTime = eventDownTime;
    motionEvent->pointers = eventPointers;
    motionEvent->buttonState = down
        ? jnivm::android::view::MotionEvent::BUTTON_PRIMARY
        : (after.empty() ? 0 : jnivm::android::view::MotionEvent::BUTTON_PRIMARY);
    const char* verb = down ? (wasActive ? "MOVE" : "DOWN") : "UP";
    static uint64_t move_log_count = 0;
    const bool log_event = !(down && wasActive) ||
        (++move_log_count <= 8 || (move_log_count % 120) == 0);
    if (log_event) {
        BD_LOG("TOUCH", "%s %s pointer=%d action=%d pointers=%zu x=%.1f y=%.1f design=%.0fx%.0f display=%dx%d",
               source ? source : "plugin", verb,
               pointerId, action, eventPointers.size(),
               (double)touchX, (double)touchY,
               (double)designWidth, (double)designHeight,
               displayWidth, displayHeight);
    }
    onMotion(motionEvent);
    return true;
}

extern "C" int bd_input_inject_touch(int pointerId, float x, float y,
                                      float designWidth, float designHeight,
                                      int down, const char* source)
{
    return InputBackend::instance().injectTouch(pointerId, x, y, designWidth,
                                                designHeight, down != 0,
                                                source) ? 1 : 0;
}

// Pointer move without a press. The il2cpp UI-automation patch in main.cpp
// (ui_hover / ui_click) calls this with Android MotionEvent action codes:
// 7 = ACTION_HOVER_MOVE, 2 = ACTION_MOVE, 0 = ACTION_DOWN, 1 = ACTION_UP.
bool InputBackend::injectHover(float x, float y, float designWidth, float designHeight)
{
    if (!onMotion || designWidth <= 0.0f || designHeight <= 0.0f ||
        !std::isfinite(x) || !std::isfinite(y))
        return false;

    const int displayWidth = bd_device_display_width();
    const int displayHeight = bd_device_display_height();
    if (displayWidth <= 0 || displayHeight <= 0)
        return false;

    const float touchX = x * (static_cast<float>(displayWidth) / designWidth);
    const float touchY = y * (static_cast<float>(displayHeight) / designHeight);
    auto motionEvent = std::make_shared<jnivm::android::view::MotionEvent>(
        devices[INPUT_ID_MOUSE],
        jnivm::android::view::MotionEvent::ACTION_HOVER_MOVE, touchX, touchY);
    motionEvent->pointers = { { 0, touchX, touchY } };
    motionEvent->buttonState = 0;
    onMotion(motionEvent);
    return true;
}

extern "C" int bd_input_inject_mouse(float x, float y, float designWidth,
                                     float designHeight, int action)
{
    auto& backend = InputBackend::instance();
    switch (action) {
    case 7:  // ACTION_HOVER_MOVE
        return backend.injectHover(x, y, designWidth, designHeight) ? 1 : 0;
    case 2:  // ACTION_MOVE
    case 0:  // ACTION_DOWN
        return backend.injectTouch(0, x, y, designWidth, designHeight, true,
                                   "mouse") ? 1 : 0;
    case 1:  // ACTION_UP
        return backend.injectTouch(0, x, y, designWidth, designHeight, false,
                                   "mouse") ? 1 : 0;
    default:
        return 0;
    }
}

extern "C" int bd_input_set_controller_capture(int enabled)
{
    g_controller_input_captured.store(enabled != 0, std::memory_order_release);
    return 1;
}

// ---- Callbacks ----
void InputBackend::setKeyCallback(std::function<void(std::shared_ptr<jnivm::android::view::KeyEvent>)> cb) { onKey = std::move(cb); }
void InputBackend::setMotionCallback(std::function<void(std::shared_ptr<jnivm::android::view::MotionEvent>)> cb) { onMotion = std::move(cb); }
void InputBackend::setPowerKeyCallback(std::function<void(bool)> cb) { onPowerKey = std::move(cb); }
