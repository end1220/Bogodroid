// SPDX-License-Identifier: GPL-3.0-or-later
// Substantial additions Copyright (c) 2025-2026 jenny92-tech <jennyliu90223@gmail.com>
// (Upstream attribution preserved via git log.)
#include "globals.h"
#include <cstdlib>
#include <execinfo.h>
#include <iostream>

#include "toml++/toml.hpp"
toml::table config;
#include "config.h"

#include "io_util.h"
#include "javastubs/binding.h"
#include "monocompat/monobridge.h"
#include "monocompat/il2cpp_log_shim.h"
#include "platform.h"
#include "input_backend.h"
#include "haptics_backend.h"
#include "so_util.h"
#include <baron/baron.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <cstring>
#include <vector>
#include <stdlib.h>
#include <unistd.h>

#include "alooper.h"
#include "anative_activity.h"
#include "ndk.h"
// Decode benchmark entry point (BD_MEDIA_BENCH); implemented in thunks/ndk/media.cpp.
extern "C" void bd_media_bench(const char* path, int frames);
extern "C" int bd_present_viewport_set(int enabled, double renderScale,
                                        const char* anchor, int offsetY);
extern "C" int bd_present_viewport_set_filter(int enabled, double renderScale,
                                               const char* anchor, int offsetY,
                                               const char* filter);
extern "C" int bd_present_cursor_set(int visible, float x, float y,
                                      float designWidth, float designHeight);
extern "C" int bd_input_set_controller_capture(int enabled);

// Unity 2018's AndroidVideoMedia rejects the unpacked, hostless
// jar:file://!/assets/... form before it reaches the NDK extractor. The
// corresponding helper is at a stable offset in Oddmar's libunity build. Keep
// this opt-in so other Unity ports retain the original behavior.
//
// ABI of libunity+0x4c124c -- a virtual-call forwarding thunk (see
// docs/ODDMAR.md §0.6-C). Its consumer starts at 0x53f020 and calls it
// at 0x53f150. Read of the *whole* consumer path (2026-09-22, verified against
// the 979746-byte splash mp4):
//
//   53f084  add  x0, sp, #0x480      ; a1 = &local_string (string object!)
//   53f08c  bl   <string assign>     ; a1 <- original "jar:file://!/assets/..."
//   53f090  ...  "http:" / "https:" / "file:" prefix checks on a1
//   53f12c  mov  x1, xzr
//   53f130  mov  w2, wzr
//   53f13c  bl   106178              ; ★ a1 <- (NULL, 0)  i.e. the string is CLEARED
//   53f138  str  xzr, [sp, #16]      ; slot a2 pre-cleared
//   53f140  add  x0, sp, #0x48       ; a0 = object
//   53f144  add  x1, sp, #0x480      ; a1 = &local_string   (in/out!)
//   53f148  add  x2, sp, #0x10       ; a2 -> slot (data base)
//   53f14c  add  x3, sp, #0x18       ; a3 -> slot (data length)
//   53f150  bl   4c124c
//   53f154  tbz  w0, #0, <fail>      ; return value is BOOL (bit0)
//   53f158  ldp  x8, x3, [sp, #16]   ; x8 = slot a2, x3 = slot a3
//   53f15c  add  x9, x20, x22        ; x9 = size + offset  (x20/x22 = consumer's
//   53f160  add  x8, x8,  x22        ; x8 = base + offset   offset/size args)
//   53f164  cmp  x9, x3              ; bounds: offset+size <= slot a3
//   53f16c  b.ls 53f25c              ; -> success path
//   ...
//   53f300  cbnz x22, 53f308         ; x22 = base(slot a2) + offset
//   53f308  ldr  x8, [sp, #0x480]    ; ★ data ptr of the translated string
//   53f30c  mov  w1, wzr             ; O_RDONLY
//   53f314  csel x0, x25, x8, eq     ; (x25 = &string+8 = inline buffer if data==0)
//   53f318  bl   open@plt            ; open(<translated path>)
//   53f32c  mov  x2, x22             ; base + offset
//   53f338  mov  x3, x20             ; length
//   53f33c  blr  x8                  ; [vtbl+136](obj, fd, offset, length)
//                                    ;  == SetDataSourceFd(fd, offset, length)
//   ...or, when x22 == 0, 53f2c4: [vtbl+144](obj, path) == SetDataSourcePath(path)
//
// So the helper's contract is:
//     bool f(obj, string* path_in_out, void** out_base, size_t* out_len)
// * path_in_out arrives holding the original URL and is CLEARED just before the
//   call; the helper must store the *translated local path* back into it.
//   Downstream consumers (prefix checks, open) read its first 8 bytes as the
//   data pointer, using &obj+8 as the inline buffer when that pointer is 0.
// * out_base/out_len describe where the media bytes live: out_base == NULL means
//   "they live in a file" and out_base + offset becomes the file offset handed
//   to the extractor. out_len is the total length and also the bound checked
//   against offset+size.
//
// History of this hook (each step measured):
//   v1  returned a path pointer     -> bit0 == 0, `tbz w0,#0` always "failure"
//                                      -> could not translate -> -10004
//   v2  wrote {path,path_len} slots -> tbz passed, but the path was never put
//                                      back into a1 and slot a3 was 48 bytes,
//                                      so open("") -> unable to open, error: 0
//   v3  wrote a1 + {buffer,len}     -> path/open OK (fd=30!), but slot a2 fed a
//                                      heap pointer into the offset, giving
//                                      "offset=70369750858784" -> invalid data
//   v4  a1 = path, a2 = NULL, a3 = length  (this one)
static uintptr_t g_video_translate_orig = 0;

// --- video URL -> local file mapping (BD_BYPASS_VIDEO_TRANSLATE) -----------
// Where the original URL actually lives
// -------------------------------------
// It is in NO argument we receive. The consumer at libunity+0x53f020 takes it
// as its 3rd argument and parks it in x23 (`53f044 mov x23, x2`), where it
// survives untouched all the way to `53f150 bl 4c124c` -- verified by
// disassembling 0x53f020..0x53f160, there is not a single write to x23 in
// between:
//
//   53f020  str  x28, [sp, #-96]!
//   53f044  mov  x23, x2           ; x23 = const char* url   <-- the URL
//   53f07c  bl   strlen@plt
//   53f08c  bl   <string::assign>  ; copies url into the sp+0x480 local ...
//   53f13c  bl   <string::assign>  ; ... then CLEARS that local: (null, 0)
//   53f150  bl   4c124c            ; <-- our detour
//   ...downstream: open(<translated path>) or [vtbl+136](fd, offset, length)
//
// x23 is callee-saved, so at our entry it still holds the caller's value --
// which is why reading it here is the only way to see the URL at all. The
// earlier "read *(char**)a1" probe always printed '' because a1 is the output
// slot and had just been cleared.
static std::string g_video_root;        // <...>/gamedata
static std::string g_video_fallback;    // splash, used only if mapping fails
// AndroidFullScreenVideoImplementation may extract the managed video's
// IAssetReader into ../cache/temporary_video.mp4 before handing it to the
// Unity VideoPlayer.  That second URL carries no assets/ component, so keep
// the source resolved by the immediately preceding real request.
static std::string g_video_last_source;
static std::map<std::string, std::string> g_video_url_cache;   // url -> path
static std::map<std::string, long long> g_video_size_cache;    // path -> bytes

static std::string bd_gamedata_root()
{
    char cwd[PATH_MAX] = {};
    if (!getcwd(cwd, sizeof(cwd))) return std::string();
    std::string root(cwd);
    if (root.size() < 8 || root.compare(root.size() - 8, 8, "gamedata") != 0)
        root += "/gamedata";
    return root;
}

static long long bd_file_size(const std::string& p)
{
    std::ifstream in(p.c_str(), std::ios::binary | std::ios::ate);
    if (!in) return -1;
    std::streamoff n = in.tellg();
    return n > 0 ? (long long)n : -1;
}

extern "C" void bd_video_note_asset_source(const char* path)
{
    if (!path || !*path) return;
    std::string p(path);
    if (p.size() < 4) return;
    const std::string ext = p.substr(p.size() - 4);
    if (ext != ".m4v" && ext != ".mp4") return;
    if (g_video_root.empty()) {
        g_video_root = bd_gamedata_root();
        g_video_fallback = g_video_root +
            "/assets/Videos/mobge_and_senri_splash_video.mp4";
    }
    if (!p.empty() && p[0] != '/')
        p = g_video_root + "/" + p;
    if (bd_file_size(p) <= 0) return;
    g_video_last_source = p;
    BD_LOG("MEDIA", "xlat: noted asset video source %s", p.c_str());
}

// jar:file://!/assets/Videos/W1L1start.m4v
// jar:file:///data/app/<pkg>-x/base.apk!/assets/Videos/W1L1start.m4v
// file:///sdcard/Android/data/<pkg>/files/assets/Videos/W1L1start.m4v
//                     -> "Videos/W1L1start.m4v" in every case.
// The scan is bounded because url_ptr comes out of a register rather than a
// validated parameter.
static bool bd_video_relpath_from_url(const char* url, std::string& out)
{
    if (!url) return false;
    size_t n = 0;
    while (n < 1024 && url[n]) ++n;
    if (n == 0 || n >= 1024) return false;
    std::string s(url, n);
    size_t cut = s.find_first_of("?#");
    if (cut != std::string::npos) s.resize(cut);
    static const char kKey[] = "assets/";
    size_t p = s.find(kKey);
    if (p == std::string::npos) return false;
    std::string rel = s.substr(p + sizeof(kKey) - 1);
    if (rel.empty() || rel.find('/') == std::string::npos) return false;
    out = rel;
    return true;
}

// --- L2 diagnostics -------------------------------------------------------
// libunity's load address; needed to resolve the absolute addresses of its
// private globals. Filled in by main() right after libunity is mapped.
static uintptr_t g_lunity_base = 0;
namespace il2cpp_patch {
    void probe_app_paths_pub(const char* tag);
    void probe_fs_source_pub(const char* tag, uintptr_t base);
}
static uintptr_t bypass_video_translate(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                                        uintptr_t a3, uintptr_t a4, uintptr_t a5,
                                        uintptr_t a6, uintptr_t a7)
{
    // FIRST statement on purpose: the caller's x23 still holds the original
    // URL. x23 is callee-saved, so it survived our prologue untouched -- but
    // anything below (a call, a string op) may reuse it, so read it now.
    uintptr_t url_ptr = 0;
    __asm__ volatile("mov %0, x23" : "=r"(url_ptr));
    const char* url = reinterpret_cast<const char*>(url_ptr);

    if (g_video_root.empty()) {
        g_video_root = bd_gamedata_root();
        g_video_fallback = g_video_root +
            "/assets/Videos/mobge_and_senri_splash_video.mp4";
    }

    // L2 probe anchor. This hook fires on every video request and always after
    // Unity has built the StreamingAssets URL, so it stays a safe late point to
    // ask the managed runtime for Application.*Path.
    if (std::getenv("BD_PROBE_APPPATHS")) {
        BD_LOG("L2", "video translate in-URL = '%s'",
               url ? url : "(<null / inline buffer>)");
        il2cpp_patch::probe_app_paths_pub("video");
        il2cpp_patch::probe_fs_source_pub("video", g_lunity_base);
    }

    // Resolve THIS url to ITS OWN file. Every request used to be pointed at the
    // splash mp4, which is why the 18 level cutscenes were never really played
    // -- and why re-encoding them could not have had any effect.
    //
    // The path we hand out must outlive this call (Unity reads it after we
    // return), so it is stored in the map node / static fallback rather than in
    // a local std::string. std::map nodes are stable across inserts, so the
    // string's buffer is a safe target for the pointer.
    std::string key = url ? std::string(url) : std::string();
    if (key.size() > 512) key.resize(512);
    const bool temporary_cache_url = url && std::strstr(url, "temporary_video.mp4");
    if (temporary_cache_url && !g_video_last_source.empty() &&
        bd_file_size(g_video_last_source) > 0) {
        // Do this before the URL cache lookup: the same temporary pathname is
        // reused for multiple cutscenes and must follow the newest source.
        g_video_url_cache[key] = g_video_last_source;
        BD_LOG("MEDIA", "xlat: TEMP '%s' -> LAST_SOURCE %s",
               url, g_video_last_source.c_str());
    }
    auto ins = g_video_url_cache.emplace(key, std::string());
    std::string& path = ins.first->second;
    if (ins.second && !temporary_cache_url) {
        std::string rel;
        if (bd_video_relpath_from_url(url, rel)) {
            std::string cand = g_video_root + "/assets/" + rel;
            if (bd_file_size(cand) > 0) {
                path = cand;
                g_video_last_source = path;
            } else {
                BD_LOG("MEDIA", "xlat: url='%s' -> NOT FOUND (%s)",
                       url, cand.c_str());
            }
        } else {
            BD_LOG("MEDIA", "xlat: url='%s' has no assets/ component -> splash",
                   url ? url : "(null)");
        }
    }
    bool fell_back = false;
    if (path.empty()) {
        path = g_video_fallback;   // never regress into "cannot open"
        fell_back = true;
    }

    // Only the size is needed: the media stays in the file. 0 == unreadable.
    long long size = 0;
    auto it = g_video_size_cache.find(path);
    if (it == g_video_size_cache.end()) {
        long long n = bd_file_size(path);
        it = g_video_size_cache.emplace(path, n > 0 ? n : 0).first;
    }
    size = it->second;

    BD_LOG("MEDIA", "xlat: %s '%s' -> %s (%lld bytes)",
           fell_back ? "FALLBACK" : "ok", url ? url : "(null)",
           path.c_str(), size);

    // a1 is the caller's string object; it was cleared just before this call
    // and the translated local path has to go back into it. Its first 8 bytes
    // are the data pointer (0 == "use the inline buffer at obj+8"). Pointing
    // that at our static path is enough for every downstream reader.
    if (a1) {
        const char** slot = reinterpret_cast<const char**>(a1);
        *slot = path.c_str();
    }

    // a2: NULL -- the media lives in a file, so the extractor gets a plain file
    // offset. A non-NULL base would be added to the caller's offset and end up
    // as a bogus file position.
    if (a2) *reinterpret_cast<void**>(a2) = nullptr;
    // a3: total length; also the bound the caller checks offset+size against.
    if (a3) *reinterpret_cast<size_t*>(a3) = (size_t)size;

    return 1;   // bool true - NOT a pointer
}

#include "logging.h"

#include "debug_utils.h"
#include "egl_sdl.h"
#include "glad.h"
#include "glad_egl.h"
#include "gles2.h"
#include "input_backend.h"
#include "plugin_api.h"
#include "input_observer.h"
#include "shader_cache.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_hints.h>
#include <cstdarg>
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <unordered_map>
#include <ctime>
#include <cstdio>
#include <cinttypes>
#include <glob.h>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstdint>
#include <set>
#include "startup_trace.h"
#include "startup_splash.h"

// A physical power-button tap must stop Unity's frame/update loop before the
// kernel suspends the handheld. The input thread enters /sys/power/state after
// key-up; this frame thread acknowledges at a safe boundary and sleeps on a CV.
static std::mutex g_power_mutex;
static std::condition_variable g_power_cv;
static bool g_power_pending = false;
static bool g_power_key_down = false;
static bool g_power_main_paused = false;
static bool g_power_release_seen = false;

static void bd_power_key_event(bool down)
{
    if (down) {
        {
            std::lock_guard<std::mutex> lock(g_power_mutex);
            if (g_power_pending)
                return;
            g_power_pending = true;
            g_power_key_down = true;
            g_power_release_seen = false;
        }
        BD_LOG("POWER", "standby requested by power key");
        g_power_cv.notify_all();
        return;
    }

    std::unique_lock<std::mutex> lock(g_power_mutex);
    if (!g_power_key_down)
        return;
    g_power_key_down = false;
    if (!g_power_cv.wait_for(lock, std::chrono::seconds(5), [] {
            return g_power_main_paused || !g_power_pending;
        })) {
        g_power_pending = false;
        g_power_main_paused = false;
        g_power_release_seen = false;
        lock.unlock();
        g_power_cv.notify_all();
        BD_LOG("POWER", "standby canceled: Unity frame loop did not pause");
        return;
    }
    if (!g_power_pending)
        return;
    g_power_release_seen = true;
    g_power_cv.notify_all();
    lock.unlock();

    const char* override_path = std::getenv("BD_POWER_STATE_PATH");
    const char* state_path = override_path && *override_path
        ? override_path : "/sys/power/state";
    BD_LOG("POWER", "requesting system mem standby via %s", state_path);
    int fd = open(state_path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        const int error = errno;
        BD_LOG("POWER", "cannot open %s: errno=%d (%s)", state_path,
               error, std::strerror(error));
    } else {
        const char command[] = "mem\n";
        const ssize_t written = write(fd, command, sizeof(command) - 1);
        const int error = errno;
        close(fd);
        if (written != static_cast<ssize_t>(sizeof(command) - 1)) {
            BD_LOG("POWER", "standby write failed: bytes=%lld errno=%d (%s)",
                   static_cast<long long>(written), error, std::strerror(error));
        } else if (override_path && *override_path) {
            // Deterministic host-side simulation; never affects production
            // unless the explicit test-only state path override is supplied.
            const char* hold = std::getenv("BD_POWER_TEST_HOLD_MS");
            const int hold_ms = hold ? std::atoi(hold) : 0;
            BD_LOG("POWER", "test standby active; Unity updates remain paused");
            if (hold_ms > 0 && hold_ms <= 10000)
                std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
            BD_LOG("POWER", "test wake; resuming Unity updates");
        } else {
            // A sysfs state write returns only after the wake source resumes us.
            BD_LOG("POWER", "system woke from mem standby");
        }
    }

    lock.lock();
    g_power_pending = false;
    g_power_main_paused = false;
    g_power_release_seen = false;
    lock.unlock();
    g_power_cv.notify_all();
}

static void bd_power_wait_if_requested(uint64_t render_frame)
{
    std::unique_lock<std::mutex> lock(g_power_mutex);
    if (!g_power_pending)
        return;

    const auto paused_at = std::chrono::steady_clock::now();
    g_power_main_paused = true;
    BD_LOG("POWER", "Unity nativeRender paused at frame=%llu",
           static_cast<unsigned long long>(render_frame));
    g_power_cv.notify_all();

    // A stuck key must not freeze a game forever. Once the physical release is
    // observed, wait without a timeout until the kernel resumes the device.
    if (!g_power_cv.wait_for(lock, std::chrono::seconds(3), [] {
            return g_power_release_seen || !g_power_pending;
        }) && g_power_pending) {
        g_power_pending = false;
        g_power_key_down = false;
        g_power_main_paused = false;
        lock.unlock();
        g_power_cv.notify_all();
        BD_LOG("POWER", "standby canceled: power key was not released");
        return;
    }
    if (g_power_pending)
        g_power_cv.wait(lock, [] { return !g_power_pending; });

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - paused_at).count();
    g_power_main_paused = false;
    lock.unlock();
    g_power_cv.notify_all();
    BD_LOG("POWER", "Unity nativeRender resumed at frame=%llu after %lld ms",
           static_cast<unsigned long long>(render_frame),
           static_cast<long long>(elapsed));
}

static struct timespec g_bd_start_ts;
static int g_bd_start_inited = 0;

static void bd_time_init() {
    clock_gettime(CLOCK_MONOTONIC, &g_bd_start_ts);
    g_bd_start_inited = 1;
}

static long bd_time_ms() {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long ms = (now.tv_sec - g_bd_start_ts.tv_sec) * 1000L +
              (now.tv_nsec - g_bd_start_ts.tv_nsec) / 1000000L;
    return ms;
}

#define BD_TIME(tag) do { \
    if (g_bd_start_inited) \
        BD_LOG("TIME", "+%ld ms %s", bd_time_ms(), tag); \
    } while(0)

thread_local int tls0[2 << 12] = {};
int foo() { return tls0[0]++; }

using namespace FakeJni;

// bool il2cpp_gc_is_incremental_stub()
// {
//     return false;
// }
// #include "thunk_gen.h"
// DynLibFunction symtable_il2cppfake[] = {
//     NO_THUNK("il2cpp_gc_is_incremental",(uintptr_t)&il2cpp_gc_is_incremental_stub),
//     NULL
// };

extern DynLibFunction symtable_monobridge[];
extern DynLibFunction symtable_il2cpp_log[];
extern DynLibFunction symtable_libc[];
extern DynLibFunction symtable_ndk[];
extern DynLibFunction symtable_gles2[];
extern DynLibFunction symtable_egl_sdl[];
extern DynLibFunction symtable_zlib[];
extern DynLibFunction symtable_opensles[];

extern "C" double remainder(double, double);

static double bd_remainder(double x, double y)
{
    return remainder(x, y);
}

static DynLibFunction symtable_libm[] = {
    {"remainder", (uintptr_t)&bd_remainder},
    {NULL, (uintptr_t)NULL}
};

DynLibFunction* so_static_patches[32] = {
    NULL,
};

DynLibFunction* so_dynamic_libraries[32] = {
    symtable_libc,
    symtable_libm,
    symtable_ndk,
    symtable_egl_sdl,
    symtable_gles2,
    symtable_zlib,
#ifdef BD_ENABLE_OPENSLES_SHIM
    symtable_opensles,
#endif
    NULL
};

so_module* loaded_modules[128] = {
    NULL
};

extern SDL_Window* sdl_win;
extern SDL_GLContext sdl_ctx;
extern EGLDisplay egl_display;
extern EGLContext egl_context;
extern EGLSurface egl_surface;

bool llcompat = true;

Baron::Jvm vm;

#pragma GCC push_options
#pragma GCC optimize("O0")
void gdb_break_here()
{
}
#pragma GCC pop_options
/**
 * @brief Checks if a string ends with a given suffix.
 */
static int ends_with(const char* str, const char* suffix)
{
    if (!str || !suffix)
        return 0;
    size_t len_str = strlen(str);
    size_t len_suffix = strlen(suffix);
    if (len_suffix > len_str)
        return 0;
    return strncmp(str + len_str - len_suffix, suffix, len_suffix) == 0;
}



// Unity reads its command line from the Activity Intent extra "unity", and
// Unity 6 additionally hands it to UnityPlayer.initJni() as a String (it must
// not be null). [package] mainIntentBundle is the loader's only Intent source,
// so mirror that, with an escape hatch for one-off experiments:
// BD_UNITY_CMDLINE env > [unity] cmdline in the toml > mainIntentBundle.unity.
static std::string bd_unity_cmdline() {
    if (const char* env = getenv("BD_UNITY_CMDLINE")) {
        if (*env)
            return env;
    }
    if (auto value = config["unity"]["cmdline"].value<std::string>())
        return *value;
    if (auto value = config["package"]["mainIntentBundle"]["unity"].value<std::string>())
        return *value;
    return "";
}

extern "C" void bd_flush_prefs_impl();

#ifdef BD_ENABLE_LOG
// libunity attaches its player/render natives with RegisterNatives() during
// JNI_OnLoad, so when the loader invokes a name/signature it did not register
// the only symptom is a bare "No such Method!" from MethodProxy. Dumping the
// registered set turns that into a diff. Only compiled with logging on.
static void bd_dump_natives(JClass* clazz, const char* which) {
    if (!clazz)
        return;
    BD_LOG("UNITY6", "%s: class=%s ptr=%p methods=%zu natives=%zu", which, clazz->nativeprefix.c_str(),
           (void*)clazz, clazz->methods.size(), clazz->natives.size());
    for (auto& m : clazz->methods) {
        if (m && m->native)
            BD_LOG("UNITY6", "  %s%s%s", m->_static ? "static " : "", m->name.c_str(), m->signature.c_str());
    }
}
#else
#define bd_dump_natives(clazz, which) ((void)0)
#endif

#ifdef BD_ENABLE_LOG
// Diagnostic for the Java surface Unity 6 actually talks to. GetMethodID()
// walks `baseclasses`, and a baseclass whose `typecheck[typeid(T)]` slot was
// never filled in resolves to a null shared_ptr that the traversal skips in
// silence (the "Fatal BaseClass not registred!" throw in extends.h is
// NDEBUG-only). The lookup then falls through to Baron's fabricated
// placeholder, which has no handle, logs a single [STUB-MISS] and returns a
// type default. Printing the chain and marking which entries are callable
// (H = handle, D = dynamic lambda, N = registered native) shows whether a
// missing Java member is a missing stub or a broken parent link.
static void bd_dump_members(JClass* clazz, const char* filter, int depth) {
    if (!clazz || depth > 8)
        return;
    BD_LOG("JNI-CHAIN", "%*s%s (methods=%zu fields=%zu)", depth * 2, "",
           clazz->nativeprefix.c_str(), clazz->methods.size(), clazz->fields.size());
    for (auto& m : clazz->methods) {
        if (!m || !m->name.size())
            continue;
        if (filter && m->name.find(filter) == std::string::npos)
            continue;
        BD_LOG("JNI-CHAIN", "%*s  %s%s%s%s", depth * 2, "", m->_static ? "static " : "",
               m->name.c_str(), m->signature.c_str(),
               m->nativehandle ? " [H]" : m->dynamic ? " [D]" : m->native ? " [N]" : " [NO-HANDLE]");
    }
    if (!clazz->baseclasses)
        return;
    jnivm::ENV* env = jnivm::ENV::FromJNIEnv(&FakeJni::JniEnvContext().getJniEnv());
    for (auto& base : clazz->baseclasses(env)) {
        if (!base) {
            BD_LOG("JNI-CHAIN", "%*s  <null baseclass: typecheck slot never filled>", depth * 2, "");
            continue;
        }
        bd_dump_members(base.get(), filter, depth + 1);
    }
}
#else
#define bd_dump_members(clazz, filter, depth) ((void)0)
#endif

#ifdef BD_ENABLE_LOG
// Reproduces the exact lookup Unity performs (FindClass + GetMethodID) and
// reports whether the returned jmethodID carries a callable implementation.
// A miss does not fail loudly: GetMethodID fabricates a placeholder Method
// (pushed into the class' own table, which is why methods grows past natives)
// that only logs [STUB-MISS] once and returns a type default at call time.
static void bd_probe_method(const char* className, const char* name, const char* sig) {
    JNIEnv* env = &FakeJni::JniEnvContext().getJniEnv();
    jclass cl = env->FindClass(className);
    if (!cl) {
        BD_LOG("JNI-PROBE", "%s.%s%s -> class not found", className, name, sig);
        return;
    }
    jmethodID mid = env->GetMethodID(cl, name, sig);
    auto* m = reinterpret_cast<jnivm::Method*>(mid);
    if (!mid) {
        BD_LOG("JNI-PROBE", "%s.%s%s -> NULL id", className, name, sig);
        return;
    }
    BD_LOG("JNI-PROBE", "%s.%s%s -> %s (static=%d native=%d handle=%d dynamic=%d)",
           className, name, sig,
           m->nativehandle ? "REAL" : m->dynamic ? "DYNAMIC" : m->native ? "NATIVE" : "PLACEHOLDER",
           (int)m->_static, (m->native ? 1 : 0), (m->nativehandle ? 1 : 0), (m->dynamic ? 1 : 0));
}

// One line per "why is this member missing" question, so the next [STUB-MISS]
// can be answered without recompiling:
//   M <class>|<method-or-field>|<signature>   probe one lookup
//   D <class>|<substring>                     dump matching members + parents
// Set BD_JNI_PROBE_FILE to the path; BD_JNI_PROBE=1 uses the built-in Unity 6
// set. Blank lines and '#' comments are skipped.
static void bd_probe_script(const char* path) {
    std::ifstream in(path);
    if (!in) {
        BD_LOG("JNI-PROBE", "cannot open %s", path);
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        if (line.back() == '\r')
            line.pop_back();
        const bool dump = line[0] == 'D';
        if (line[0] != 'D' && line[0] != 'M')
            continue;
        // Skip the whitespace between the directive and the class name: a
        // stray leading space makes FindClass invent a phantom class.
        size_t start = 1;
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
            start++;
        const std::string rest = line.substr(start);
        const size_t bar = rest.find('|');
        if (bar == std::string::npos)
            continue;
        const std::string cls = rest.substr(0, bar);
        const std::string arg = rest.substr(bar + 1);
        if (dump) {
            // Same lookup the guest uses, not vm.findClass(): the two can
            // disagree about which Class object a name resolves to.
            JNIEnv* env = &FakeJni::JniEnvContext().getJniEnv();
            auto viaVm = vm.findClass(cls.c_str());
            auto viaEnv = reinterpret_cast<JClass*>(env->FindClass(cls.c_str()));
            BD_LOG("JNI-PROBE", "%s: vm=%p threadVM=%p vmFind=%s(%zu) envFind=%s(%zu) sameObject=%d",
                   cls.c_str(), (void*)&vm, (void*)jnivm::ENV::FromJNIEnv(env)->GetVM(),
                   viaVm ? "hit" : "null",
                   viaVm ? viaVm->methods.size() : 0, viaEnv ? "hit" : "null",
                   viaEnv ? viaEnv->methods.size() : 0, viaVm.get() == viaEnv);
            bd_dump_members(viaVm.get(), arg.c_str(), 0);
            bd_dump_members(viaEnv, arg.c_str(), 0);
            continue;
        }
        const size_t bar2 = arg.find('|');
        if (bar2 == std::string::npos || bar2 + 1 >= arg.size()) {
            BD_LOG("JNI-PROBE", "skipping malformed line: %s", line.c_str());
            continue;
        }
        bd_probe_method(cls.c_str(), arg.substr(0, bar2).c_str(), arg.substr(bar2 + 1).c_str());
    }
}
#else
#define bd_probe_method(className, name, sig) ((void)0)
#define bd_probe_script(path) ((void)0)
#endif

// Generic config-driven IL2CPP value patcher. Reads [[il2cpp_patch]] from the
// game toml; after il2cpp_init, resolves each (class, method) by name via the
// exported il2cpp_* API and detours it to scale a float field of a pointer arg.
// No game-specific names here — targets live in config. mult==1.0 installs no
// hook. See IL2CPP_VALUE_PATCH_DESIGN.md.
//
// Limitation: the C pass-through forwards x0-x7 and an int/ptr return only;
// methods taking/returning floats in d0-d7 would need an asm trampoline.
namespace il2cpp_patch {
    typedef void* (*p_domain_get)();
    typedef void** (*p_domain_get_assemblies)(void* domain, size_t* size);
    typedef void* (*p_assembly_get_image)(void* assembly);
    typedef const char* (*p_image_get_name)(void* image);
    typedef void* (*p_class_from_name)(void* image, const char* ns, const char* name);
    typedef void* (*p_class_get_method_from_name)(void* klass, const char* name, int argc);
    typedef void* (*p_runtime_invoke)(void* method, void* obj, void** params, void** exc);

    static p_domain_get                 il2cpp_domain_get;
    static p_domain_get_assemblies      il2cpp_domain_get_assemblies;
    static p_assembly_get_image         il2cpp_assembly_get_image;
    static p_image_get_name             il2cpp_image_get_name;
    static p_class_from_name            il2cpp_class_from_name;
    static p_class_get_method_from_name il2cpp_class_get_method_from_name;
    static p_runtime_invoke             il2cpp_runtime_invoke;
    static bool                         g_probe_app_paths = false;

    typedef void* (*p_il2cpp_init)(const char*);

    // mode 0 = SCALE (existing): pre-orig, *(arg+field) *= mult. f32 only.
    // mode 1 = FREEZE: post-orig, *(obj+field) = src_field>=0 ? *(obj+src_field)
    //                  : setval. Used for "infinite resource" — hook the value's
    //                  setter, let it run, then force the field back (curr=max or
    //                  a constant). Robust: the orig's float-arg (d0) may be
    //                  clobbered by this int-only thunk, but we overwrite the
    //                  result field anyway, so the final value is always exact.
    struct Patch {
        std::string cls, method;
        int   argc  = 0;   // param count (excludes hidden this/MethodInfo*)
        int   arg   = 0;   // which param holds the obj pointer (0-based); -1 = `this`
        int   field = -1;  // field offset inside that pointer
        float mult  = 1.0f;
        int   mode  = 0;   // 0=scale, 1=freeze
        int   src_field = -1;   // freeze: copy from this offset; <0 => use setval
        int   type  = 0;   // 0=f32, 1=i32 (field/src width)
        float setval = 0;  // freeze constant when src_field<0
        uintptr_t orig = 0;
    };

    static const int MAXP = 8;
    static Patch        g_p[MAXP];
    static int          g_n = 0;
    static so_module*   g_mod = nullptr;
    static p_il2cpp_init g_orig_init = nullptr;
    static bool         g_installed = false;
    static const int MAX_POST_INIT = 16;
    struct PostInitCallback {
        void (*cb)(void*) = nullptr;
        void* userdata = nullptr;
    };
    static PostInitCallback g_post_init_cb[MAX_POST_INIT] = {};
    static int g_post_init_n = 0;
    static int register_post_init(void (*cb)(void*), void* userdata) {
        if (!cb || g_post_init_n >= MAX_POST_INIT) return 0;
        g_post_init_cb[g_post_init_n++] = { cb, userdata };
        return 1;
    }
    static void post_init_compat(void* userdata) {
        void (*cb)() = (void (*)())userdata;
        if (cb) cb();
    }
    static void register_post_init(void (*cb)()) {
        register_post_init(&post_init_compat, (void*)cb);
    }

    typedef uintptr_t (*orig8_t)(uintptr_t,uintptr_t,uintptr_t,uintptr_t,
                                 uintptr_t,uintptr_t,uintptr_t,uintptr_t);

    // One hook per slot, statically bound to g_p[K]. Hot path is a couple of
    // loads/stores around a single original call — only fires when the game
    // itself invokes the hooked method (a damage event or a value setter), never
    // per-frame. obj = `this` (x0) when arg<0, else the arg-th pointer param.
    //   SCALE  (mode 0): scale obj.field by mult, then call original.
    //   FREEZE (mode 1): call original, then force obj.field (= obj.src_field, or
    //                    setval). f32/i32 per `type`. See Patch comment.
    //   FORCE_RETURN (mode 2): call original (side effects preserved), then return
    //                    a constant (int)setval instead of its real return. Used to
    //                    pin a bool/int gate true (e.g. "skill ready" → no cooldown).
    #define IL2CPP_HOOK(K) \
    static uintptr_t hook##K(uintptr_t x0,uintptr_t x1,uintptr_t x2,uintptr_t x3, \
                             uintptr_t x4,uintptr_t x5,uintptr_t x6,uintptr_t x7){ \
        Patch* p = &g_p[K]; \
        uintptr_t* a[8] = {&x0,&x1,&x2,&x3,&x4,&x5,&x6,&x7}; \
        uintptr_t obj = (p->arg < 0) ? x0 : *a[1 + p->arg]; \
        if (p->mode == 0) { \
            if (p->field >= 0 && obj) { \
                float* f = (float*)(obj + p->field); \
                *f = *f * p->mult; \
            } \
            return ((orig8_t)p->orig)(x0,x1,x2,x3,x4,x5,x6,x7); \
        } \
        if (p->mode == 2) { \
            ((orig8_t)p->orig)(x0,x1,x2,x3,x4,x5,x6,x7); \
            return (uintptr_t)(int)p->setval; \
        } \
        uintptr_t ret = ((orig8_t)p->orig)(x0,x1,x2,x3,x4,x5,x6,x7); \
        if (p->field >= 0 && obj) { \
            if (p->type == 1) { \
                int* d = (int*)(obj + p->field); \
                *d = (p->src_field >= 0) ? *(int*)(obj + p->src_field) : (int)p->setval; \
            } else { \
                float* d = (float*)(obj + p->field); \
                *d = (p->src_field >= 0) ? *(float*)(obj + p->src_field) : p->setval; \
            } \
        } \
        return ret; \
    }
    IL2CPP_HOOK(0) IL2CPP_HOOK(1) IL2CPP_HOOK(2) IL2CPP_HOOK(3)
    IL2CPP_HOOK(4) IL2CPP_HOOK(5) IL2CPP_HOOK(6) IL2CPP_HOOK(7)
    static void* g_hookfn[MAXP] = { (void*)hook0,(void*)hook1,(void*)hook2,(void*)hook3,
                                    (void*)hook4,(void*)hook5,(void*)hook6,(void*)hook7 };

    static void* find_image(const char* want) {
        void* dom = il2cpp_domain_get();
        size_t n = 0;
        void** as = il2cpp_domain_get_assemblies(dom, &n);
        for (size_t i = 0; i < n; i++) {
            void* img = il2cpp_assembly_get_image(as[i]);
            const char* nm = il2cpp_image_get_name(img);
            if (nm && strstr(nm, want)) return img;
        }
        return nullptr;
    }

    // ---- Application.*Path probe (BD_PROBE_APPPATHS=1) ----------------------
    // Pure diagnostics: ask the managed runtime what Unity itself believes its
    // data/streaming-assets paths are, at several points during startup. The
    // port has no Java side, so Unity derives these from Context/ApplicationInfo
    // JNI calls the loader fakes; when a StreamingAssets URL comes out as
    // "jar:file://!/assets/..." (empty host) this is the fastest way to see
    // whether dataPath is really empty or whether something else builds the URL.
    struct Il2CppStringLayout {
        void*    klass;
        void*    monitor;
        int32_t  length;
        uint16_t chars[1];
    };
    static std::string il2cpp_to_utf8(void* s) {
        if (!s) return std::string("<null>");
        const Il2CppStringLayout* str = (const Il2CppStringLayout*)s;
        int32_t n = str->length;
        if (n < 0 || n > 8192) return std::string("<bad-length>");
        std::string out;
        out.reserve((size_t)n);
        for (int32_t i = 0; i < n; i++) {
            uint16_t c = str->chars[i];
            out.push_back(c < 0x80 ? (char)c : '?');
        }
        return out;
    }
    static void probe_app_paths(const char* tag) {
        if (!g_probe_app_paths || !il2cpp_runtime_invoke || !il2cpp_class_from_name) return;
        void* img = find_image("UnityEngine.CoreModule");
        if (!img) img = find_image("UnityEngine");
        if (!img) { BD_LOG("PATH-PROBE", "[%s] UnityEngine image not found", tag); return; }
        void* klass = il2cpp_class_from_name(img, "UnityEngine", "Application");
        if (!klass) { BD_LOG("PATH-PROBE", "[%s] class Application not found", tag); return; }
        static const char* props[] = {
            "get_dataPath",
            "get_streamingAssetsPath",
            "get_persistentDataPath",
            "get_temporaryCachePath",
        };
        for (const char* prop : props) {
            void* m = il2cpp_class_get_method_from_name(klass, prop, 0);
            if (!m) { BD_LOG("PATH-PROBE", "[%s] %s -> (method not found)", tag, prop); continue; }
            void* exc = nullptr;
            void* ret = il2cpp_runtime_invoke(m, nullptr, nullptr, &exc);
            BD_LOG("PATH-PROBE", "[%s] Application.%s = '%s'%s",
                   tag, prop + 4, il2cpp_to_utf8(ret).c_str(), exc ? "  <-- THREW" : "");
        }
    }

    void probe_app_paths_pub(const char* tag) { probe_app_paths(tag); }

    // ---- L2: what really produces the StreamingAssets URL host ---------------
    // libunity 0x47e940 assembles
    //     streamingAssetsPath = "jar:file://" + F() + "!/assets"
    // and F() = 0x39f800 -> 0x4bbe14 (FS singleton) -> 0x4bfbe8, the latter a tail
    // call to the virtual method in vtable slot 0x170 of *(singleton+8).
    // Oddmar's URL is "jar:file://!/assets/..." i.e. F() == "" -- print the
    // resolved slot so the actual producer can be disassembled statically.
    void probe_fs_source_pub(const char* tag, uintptr_t base) {
        if (!base) { BD_LOG("L2", "[%s] no libunity base (hook not armed?)", tag); return; }
        const uintptr_t gp = base + 0xf0b000 + 0xB88;    // singleton pointer slot
        uintptr_t s = *reinterpret_cast<uintptr_t*>(gp);
        uintptr_t o = s ? *reinterpret_cast<uintptr_t*>(s + 8) : 0;
        uintptr_t v = o ? *reinterpret_cast<uintptr_t*>(o) : 0;
        uintptr_t f = v ? *reinterpret_cast<uintptr_t*>(v + 0x170) : 0;
        BD_LOG("L2", "[%s] singleton@%p =%p  obj=%p  vtbl=%p  vtbl[0x170]=%p (libunity+%p)",
               tag, (void*)gp, (void*)s, (void*)o, (void*)v, (void*)f,
               (void*)(f ? f - base : 0));
    }

    static void install_once() {
        if (g_installed) return;
        g_installed = true;
        void* img = find_image("Assembly-CSharp");
        if (!img) { BD_LOG("DMG", "Assembly-CSharp image not found"); return; }
        for (int i = 0; i < g_n; i++) {
            Patch* p = &g_p[i];
            void* klass = il2cpp_class_from_name(img, "", p->cls.c_str());
            if (!klass) { BD_LOG("DMG", "class %s not found", p->cls.c_str()); continue; }
            void* m = il2cpp_class_get_method_from_name(klass, p->method.c_str(), p->argc);
            if (!m) { BD_LOG("DMG", "method %s.%s(%d) not found", p->cls.c_str(), p->method.c_str(), p->argc); continue; }
            uintptr_t ptr = *(uintptr_t*)m;       // MethodInfo.methodPointer @ offset 0
            uintptr_t orig = 0;
            hook_address_detour(g_mod, ptr, (uintptr_t)g_hookfn[i], &orig);
            if (!orig) { BD_LOG("DMG", "detour FAILED for %s.%s", p->cls.c_str(), p->method.c_str()); continue; }
            p->orig = orig;
            if (p->mode == 2)
                BD_LOG("DMG", "patch ACTIVE [force_return]: %s.%s = %d @ %p",
                       p->cls.c_str(), p->method.c_str(), (int)p->setval, (void*)ptr);
            else if (p->mode == 1)
                BD_LOG("DMG", "patch ACTIVE [freeze]: %s.%s arg%d field0x%x = %s @ %p",
                       p->cls.c_str(), p->method.c_str(), p->arg, p->field,
                       p->src_field >= 0 ? "src" : "setval", (void*)ptr);
            else
                BD_LOG("DMG", "patch ACTIVE [scale]: %s.%s arg%d+0x%x x%.2f @ %p",
                       p->cls.c_str(), p->method.c_str(), p->arg, p->field, (double)p->mult, (void*)ptr);
        }
    }

    static void* il2cpp_init_hook(const char* name) {
        BD_TIME("before il2cpp runtime init");
        void* dom;
        { bd_startup::Scope elapsed("il2cpp runtime init"); dom = g_orig_init(name); }
        BD_TIME("after il2cpp runtime init");
        bd_startup::Scope post_init("il2cpp post-init hooks");
        install_once();
        probe_app_paths("post-init");           // L2: early snapshot (may be too early)
        for (int i = 0; i < g_post_init_n; i++) {
            if (g_post_init_cb[i].cb) g_post_init_cb[i].cb(g_post_init_cb[i].userdata);
        }
        return dom;
    }

    // Parse [[il2cpp_patch]] from config.
    //   scale (default): class/method/argc/arg/field/mult. mult==1.0 => no-op, skipped.
    //   freeze:          mode="freeze", field + (src_field | setval), type="f32"|"i32".
    //                    arg=-1 targets `this`. enabled=false => skipped.
    static void load_config() {
        auto arr = config["il2cpp_patch"].as_array();
        if (!arr) return;
        for (auto&& node : *arr) {
            auto t = node.as_table();
            if (!t) continue;
            Patch p;
            p.cls    = (*t)["class"].value<std::string>().value_or("");
            p.method = (*t)["method"].value<std::string>().value_or("");
            p.argc   = (int)(*t)["argc"].value<int64_t>().value_or(0);
            p.arg    = (int)(*t)["arg"].value<int64_t>().value_or(0);
            p.field  = (int)(*t)["field"].value<int64_t>().value_or(-1);
            p.mult   = (float)(*t)["mult"].value<double>().value_or(1.0);
            std::string mode = (*t)["mode"].value<std::string>().value_or("scale");
            p.mode      = (mode == "freeze") ? 1 : (mode == "force_return") ? 2 : 0;
            p.src_field = (int)(*t)["src_field"].value<int64_t>().value_or(-1);
            p.setval    = (float)(*t)["setval"].value<double>().value_or(0.0);
            p.type      = ((*t)["type"].value<std::string>().value_or("f32") == "i32") ? 1 : 0;
            bool enabled = (*t)["enabled"].value<bool>().value_or(true);
            if (p.cls.empty() || p.method.empty()) continue;
            if (p.mode != 2 && p.field < 0) continue;      // scale/freeze need a field; force_return doesn't
            if (!enabled) continue;
            if (p.mode == 0 && p.mult == 1.0f) continue;   // scale "正常" = no change
            if (g_n < MAXP) g_p[g_n++] = p;
        }
    }

    // Call right after libil2cpp.so is loaded (before il2cpp_init runs).
    static void init(so_module* lil2cpp) {
        g_mod = lil2cpp;
        load_config();
        g_probe_app_paths = std::getenv("BD_PROBE_APPPATHS") != nullptr;
        // No patches, no post-init hook and no probe -> fully inert.
        if (g_n == 0 && g_post_init_n == 0 && !g_probe_app_paths) return;
        il2cpp_domain_get                 = (p_domain_get)so_symbol(lil2cpp, "il2cpp_domain_get");
        il2cpp_domain_get_assemblies      = (p_domain_get_assemblies)so_symbol(lil2cpp, "il2cpp_domain_get_assemblies");
        il2cpp_assembly_get_image         = (p_assembly_get_image)so_symbol(lil2cpp, "il2cpp_assembly_get_image");
        il2cpp_image_get_name             = (p_image_get_name)so_symbol(lil2cpp, "il2cpp_image_get_name");
        il2cpp_class_from_name            = (p_class_from_name)so_symbol(lil2cpp, "il2cpp_class_from_name");
        il2cpp_class_get_method_from_name = (p_class_get_method_from_name)so_symbol(lil2cpp, "il2cpp_class_get_method_from_name");
        // Needed by the BD_PROBE_APPPATHS probe only; not part of the hard set.
        il2cpp_runtime_invoke = (p_runtime_invoke)so_symbol(lil2cpp, "il2cpp_runtime_invoke");
        if (!il2cpp_domain_get || !il2cpp_class_from_name || !il2cpp_class_get_method_from_name) {
            BD_LOG("DMG", "missing il2cpp API exports, patches disabled");
            return;
        }
        uintptr_t init_addr = so_symbol(lil2cpp, "il2cpp_init");
        if (!init_addr) { BD_LOG("DMG", "il2cpp_init not found"); return; }
        uintptr_t orig = 0;
        hook_address_detour(lil2cpp, init_addr, (uintptr_t)&il2cpp_init_hook, &orig);
        if (!orig) { BD_LOG("DMG", "failed to hook il2cpp_init"); return; }
        g_orig_init = (p_il2cpp_init)orig;
        BD_LOG("DMG", "%d patch(es) armed; resolving on runtime init", g_n);
    }
}

namespace plugin_host {
    struct JniInitEntry { BogoJniInitCallback cb; void* userdata; };
    struct PresentEntry { BogoPresentCallback cb; void* userdata; };
    struct AssetSourceEntry { BogoAssetSourceCallback cb; void* userdata; };
    struct ModuleLoadedEntry {
        std::string name;
        BogoModuleLoadedCallback cb;
        void* userdata;
    };
    static std::vector<JniInitEntry> g_jni_init_callbacks;
    static std::vector<PresentEntry> g_present_callbacks;
    static std::vector<AssetSourceEntry> g_asset_source_callbacks;
    static std::vector<ModuleLoadedEntry> g_module_loaded_callbacks;
    static std::set<std::string> g_loaded_paths;
    static std::vector<void*> g_handles;
    static std::mutex g_plugin_object_mutex;
    static std::unordered_map<void*, void*> g_plugin_object_userdata;
    static std::vector<std::shared_ptr<jnivm::Object>> g_plugin_objects;
    static std::string g_config_path;
    static so_module* g_il2cpp = nullptr;
    static FakeJni::Jvm* g_jvm = nullptr;
    static BogoPluginApi g_api = {};

    static const toml::node* config_node(const char* dotted_key) {
        if (!dotted_key || !*dotted_key) return nullptr;
        const toml::node* node = &config;
        const char* p = dotted_key;
        while (*p) {
            const char* dot = strchr(p, '.');
            std::string part = dot ? std::string(p, dot - p) : std::string(p);
            auto table = node ? node->as_table() : nullptr;
            if (!table) return nullptr;
            node = table->get(part);
            if (!node) return nullptr;
            if (!dot) break;
            p = dot + 1;
        }
        return node;
    }

    static const char* api_getenv(const char* name) {
        return name ? getenv(name) : nullptr;
    }

    static const char* api_config_get_string(const char* dotted_key, const char* fallback) {
        thread_local std::string value;
        const toml::node* node = config_node(dotted_key);
        value = node ? node->value<std::string>().value_or(fallback ? fallback : "") : (fallback ? fallback : "");
        return value.c_str();
    }

    static int api_config_get_bool(const char* dotted_key, int fallback) {
        const toml::node* node = config_node(dotted_key);
        return node ? (node->value<bool>().value_or(fallback != 0) ? 1 : 0) : fallback;
    }

    static int64_t api_config_get_i64(const char* dotted_key, int64_t fallback) {
        const toml::node* node = config_node(dotted_key);
        return node ? node->value<int64_t>().value_or(fallback) : fallback;
    }

    static double api_config_get_f64(const char* dotted_key, double fallback) {
        const toml::node* node = config_node(dotted_key);
        return node ? node->value<double>().value_or(fallback) : fallback;
    }

    static uintptr_t api_so_symbol(BogoSoModule* mod, const char* name) {
        return name ? so_symbol((so_module*)mod, name) : 0;
    }

    static uintptr_t api_so_base(BogoSoModule* mod) {
        return mod ? ((so_module*)mod)->base : 0;
    }

    static bool module_name_matches(const so_module* mod, const char* name) {
        if (!mod || !name || !*name) return false;
        const char* soname = mod->soname;
        const char* path = mod->path;
        if (soname && strcmp(soname, name) == 0) return true;
        if (path && strcmp(path, name) == 0) return true;
        if (path) {
            const char* slash = strrchr(path, '/');
            const char* base = slash ? slash + 1 : path;
            if (strcmp(base, name) == 0) return true;
        }
        return false;
    }

    static BogoSoModule* api_find_module(const char* name) {
        if (!name || !*name) return nullptr;
        for (so_module** p = loaded_modules; p && *p; ++p) {
            if (module_name_matches(*p, name))
                return (BogoSoModule*)*p;
        }
        return nullptr;
    }

    static void api_hook_address_detour(BogoSoModule* mod, uintptr_t addr, uintptr_t dst, uintptr_t* orig_out) {
        if (!mod || !addr || !dst) {
            if (orig_out) *orig_out = 0;
            return;
        }
        hook_address_detour((so_module*)mod, addr, dst, orig_out);
    }

    static int api_register_il2cpp_post_init(BogoIl2cppPostInitCallback cb, void* userdata) {
        return il2cpp_patch::register_post_init(cb, userdata);
    }

    static int api_register_jni_init(BogoJniInitCallback cb, void* userdata) {
        if (!cb || !g_jvm) return 0;
        g_jni_init_callbacks.push_back({cb, userdata});
        return 1;
    }

    static int api_register_module_loaded(const char* name,
                                          BogoModuleLoadedCallback cb,
                                          void* userdata) {
        if (!name || !*name || !cb) return 0;
        g_module_loaded_callbacks.push_back({name, cb, userdata});
        if (BogoSoModule* mod = api_find_module(name))
            cb(name, mod, userdata);
        return 1;
    }

    static int api_register_present_callback(BogoPresentCallback cb, void* userdata) {
        if (!cb) return 0;
        g_present_callbacks.push_back({cb, userdata});
        return 1;
    }

    static int api_register_input_observer(const BogoInputObserver* observer) {
        return bd_register_input_observer(observer);
    }

    static int api_inject_touch(int pointer_id, float x, float y,
                                float design_width, float design_height,
                                int down, const char* source) {
        return bd_input_inject_touch(pointer_id, x, y, design_width,
                                     design_height, down, source);
    }

    static int api_set_controller_capture(int enabled) {
        return bd_input_set_controller_capture(enabled);
    }

    static int api_set_present_cursor(int visible, float x, float y,
                                      float design_width, float design_height) {
        return bd_present_cursor_set(visible, x, y, design_width,
                                     design_height);
    }

    static int api_set_present_viewport(int enabled, double render_scale,
                                        const char* anchor, int offset_y) {
        return bd_present_viewport_set(enabled, render_scale, anchor, offset_y);
    }

    static int api_set_present_viewport_filter(int enabled, double render_scale,
                                               const char* anchor, int offset_y,
                                               const char* filter) {
        return bd_present_viewport_set_filter(enabled, render_scale, anchor,
                                              offset_y, filter);
    }

    static int api_register_asset_source_callback(BogoAssetSourceCallback cb,
                                                   void* userdata) {
        if (!cb) return 0;
        g_asset_source_callbacks.push_back({cb, userdata});
        return 1;
    }

    static void notify_asset_source(const char* path) {
        for (const AssetSourceEntry& entry : g_asset_source_callbacks)
            if (entry.cb) entry.cb(path, entry.userdata);
    }

    static void run_present_callbacks() {
        for (const PresentEntry& e : g_present_callbacks) {
            if (e.cb)
                e.cb(e.userdata);
        }
    }

    static void notify_module_loaded(const char* path, so_module* mod) {
        if (!mod) return;
        for (const ModuleLoadedEntry& e : g_module_loaded_callbacks) {
            if (e.cb && module_name_matches(mod, e.name.c_str()))
                e.cb(path ? path : e.name.c_str(), (BogoSoModule*)mod,
                     e.userdata);
        }
    }

    static uint32_t jni_argument_count(const char* signature) {
        if (!signature || *signature != '(') return 0;
        uint32_t count = 0;
        for (const char* p = signature + 1; *p && *p != ')'; ++count) {
            while (*p == '[') ++p;
            if (*p == 'L') {
                p = strchr(p, ';');
                if (!p) return 0;
                ++p;
            } else if (*p) {
                ++p;
            }
        }
        return count;
    }

    static int api_register_jni_class(const char* class_name,
                                      const BogoJniMethod* methods,
                                      uint32_t method_count) {
        if (!g_jvm || !class_name || (!methods && method_count)) return 0;
        static_assert(sizeof(BogoJniValue) == sizeof(jvalue),
                      "plugin JNI value must match jvalue");

        auto clazz = g_jvm->findClass(class_name);
        if (!clazz) return 0;
        if (!clazz->Instantiate) {
            std::weak_ptr<jnivm::Class> weak_class = clazz;
            clazz->Instantiate = [weak_class](jnivm::ENV*) {
                auto object = std::make_shared<jnivm::Object>();
                object->clazz = weak_class;
                return object;
            };
        }

        std::lock_guard<std::mutex> lock(clazz->mtx);
        for (uint32_t i = 0; i < method_count; ++i) {
            const BogoJniMethod& descriptor = methods[i];
            if (!descriptor.name || !descriptor.signature || !descriptor.callback)
                return 0;
            const bool is_static =
                (descriptor.flags & BOGO_JNI_METHOD_STATIC) != 0;
            auto existing = std::find_if(
                clazz->methods.begin(), clazz->methods.end(),
                [&](const std::shared_ptr<jnivm::Method>& method) {
                    return method->_static == is_static &&
                           method->name == descriptor.name &&
                           method->signature == descriptor.signature;
                });
            auto method = existing != clazz->methods.end()
                ? *existing
                : std::make_shared<jnivm::Method>();
            method->name = descriptor.name;
            method->signature = descriptor.signature;
            method->_static = is_static;
            // GetMethodID uses the native bit to select methods registered by
            // JNI_OnLoad-style code. The actual implementation is the safe
            // C-ABI dynamic callback below; the non-null marker only makes
            // the method discoverable through that JNI lookup path.
            method->native = reinterpret_cast<void*>(1);
            const uint32_t argument_count =
                jni_argument_count(descriptor.signature);
            const BogoJniMethodCallback callback = descriptor.callback;
            void* userdata = descriptor.userdata;
            method->dynamic = [callback, userdata, argument_count](
                JNIEnv* env, jobject object, jclass clazz_ref,
                const jvalue* arguments) {
                BogoJniValue result = callback(
                    env, object ? (void*)object : (void*)clazz_ref,
                    reinterpret_cast<const BogoJniValue*>(arguments),
                    argument_count, userdata);
                jvalue value{};
                std::memcpy(&value, &result, sizeof(value));
                return value;
            };
            if (existing == clazz->methods.end())
                clazz->methods.push_back(std::move(method));
        }
        return 1;
    }

    static int api_jni_string_utf8(void* env_ptr, void* string_ref,
                                   char* output, uint32_t output_size) {
        auto* env = static_cast<JNIEnv*>(env_ptr);
        auto string = static_cast<jstring>(string_ref);
        if (!env || !string) return 0;
        const char* utf8 = env->GetStringUTFChars(string, nullptr);
        if (!utf8) return 0;
        const size_t length = std::strlen(utf8);
        if (output && output_size) {
            const size_t copy_length = std::min<size_t>(length, output_size - 1);
            std::memcpy(output, utf8, copy_length);
            output[copy_length] = '\0';
        }
        env->ReleaseStringUTFChars(string, utf8);
        return static_cast<int>(length);
    }

    static void* api_jni_new_string_utf8(void* env_ptr, const char* value) {
        auto* env = static_cast<JNIEnv*>(env_ptr);
        return env ? (void*)env->NewStringUTF(value ? value : "") : nullptr;
    }

    static void* api_jni_new_object(void* env_ptr, const char* class_name,
                                    void* userdata) {
        auto* env = static_cast<JNIEnv*>(env_ptr);
        if (!env || !class_name || !*class_name || !g_jvm) return nullptr;
        auto clazz = g_jvm->findClass(class_name);
        if (!clazz || !clazz->Instantiate) return nullptr;
        auto object = clazz->Instantiate(jnivm::ENV::FromJNIEnv(env));
        if (!object) return nullptr;
        void* raw = static_cast<void*>(object.get());
        {
            std::lock_guard<std::mutex> lock(g_plugin_object_mutex);
            g_plugin_object_userdata[raw] = userdata;
            g_plugin_objects.push_back(std::move(object));
        }
        BD_LOG("PLUGIN", "jni_new_object %s raw=%p userdata=%p", class_name,
               raw, userdata);
        return raw;
    }

    static void* api_jni_object_userdata(void* object) {
        std::lock_guard<std::mutex> lock(g_plugin_object_mutex);
        auto it = g_plugin_object_userdata.find(object);
        if (it != g_plugin_object_userdata.end()) return it->second;
        // JNI references normally are the underlying Object pointer in this
        // VM, but a few return paths hand callbacks a Global/Weak wrapper.
        // Unwrap those references before consulting the host-owned map.
        if (auto* global = dynamic_cast<jnivm::Global*>(static_cast<jnivm::Object*>(object))) {
            auto wrapped = global->wrapped;
            auto inner = g_plugin_object_userdata.find(wrapped.get());
            if (inner != g_plugin_object_userdata.end()) return inner->second;
        }
        if (auto* weak = dynamic_cast<jnivm::Weak*>(static_cast<jnivm::Object*>(object))) {
            auto wrapped = weak->wrapped.lock();
            auto inner = g_plugin_object_userdata.find(wrapped.get());
            if (inner != g_plugin_object_userdata.end()) return inner->second;
        }
        return nullptr;
    }

    static void* api_jni_new_byte_array(void* env_ptr, uint32_t length) {
        auto* env = static_cast<JNIEnv*>(env_ptr);
        return env ? (void*)env->NewByteArray((jsize)length) : nullptr;
    }

    static int api_jni_byte_array_write(void* env_ptr, void* array,
                                        const int8_t* data, uint32_t length) {
        auto* env = static_cast<JNIEnv*>(env_ptr);
        if (!env || !array || (length && !data)) return 0;
        env->SetByteArrayRegion((jbyteArray)array, 0, (jsize)length,
                                (const jbyte*)data);
        return 1;
    }

    static void* api_jni_new_string_array(void* env_ptr, uint32_t length) {
        auto* env = static_cast<JNIEnv*>(env_ptr);
        if (!env) return nullptr;
        auto string_class = env->FindClass("java/lang/String");
        return (void*)env->NewObjectArray((jsize)length, string_class, nullptr);
    }

    static int api_jni_string_array_set(void* env_ptr, void* array,
                                        uint32_t index, void* string_ref) {
        auto* env = static_cast<JNIEnv*>(env_ptr);
        if (!env || !array) return 0;
        env->SetObjectArrayElement((jobjectArray)array, (jsize)index,
                                   (jobject)string_ref);
        return 1;
    }

    static void set_jvm(FakeJni::Jvm* vm) { g_jvm = vm; }

    static void api_log(const char* tag, const char* fmt, ...) {
#ifdef BD_ENABLE_LOG
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
        va_end(ap);
        fprintf(stderr, "[BD-%s] %s\n", tag ? tag : "PLUGIN", buf);
#else
        (void)tag;
        (void)fmt;
#endif
    }

    static BogoPluginApi make_api() {
        BogoPluginApi api = {};
        api.abi_version = BOGODROID_PLUGIN_ABI_VERSION;
        api.struct_size = sizeof(api);
        api.config_path = g_config_path.c_str();
        api.il2cpp = (BogoSoModule*)g_il2cpp;
        api.jvm = g_jvm;
        api.getenv = &api_getenv;
        api.config_get_string = &api_config_get_string;
        api.config_get_bool = &api_config_get_bool;
        api.config_get_i64 = &api_config_get_i64;
        api.config_get_f64 = &api_config_get_f64;
        api.so_symbol = &api_so_symbol;
        api.so_base = &api_so_base;
        api.find_module = &api_find_module;
        api.hook_address_detour = &api_hook_address_detour;
        api.register_il2cpp_post_init = &api_register_il2cpp_post_init;
        api.register_jni_init = &api_register_jni_init;
        api.register_module_loaded = &api_register_module_loaded;
        api.register_present_callback = &api_register_present_callback;
        api.register_input_observer = &api_register_input_observer;
        api.inject_touch = &api_inject_touch;
        api.set_present_viewport = &api_set_present_viewport;
        api.set_present_viewport_filter = &api_set_present_viewport_filter;
        api.set_startup_image = &bd_startup_set_image;
        api.startup_scene_ready = &bd_startup_scene_ready;
        api.set_startup_animation = &bd_startup_set_animation;
        api.set_startup_video = &bd_startup_set_video;
        api.set_controller_capture = &api_set_controller_capture;
        api.set_present_cursor = &api_set_present_cursor;
        api.register_asset_source_callback = &api_register_asset_source_callback;
        api.register_jni_class = &api_register_jni_class;
        api.jni_string_utf8 = &api_jni_string_utf8;
        api.jni_new_string_utf8 = &api_jni_new_string_utf8;
        api.jni_new_object = &api_jni_new_object;
        api.jni_object_userdata = &api_jni_object_userdata;
        api.jni_new_byte_array = &api_jni_new_byte_array;
        api.jni_byte_array_write = &api_jni_byte_array_write;
        api.jni_new_string_array = &api_jni_new_string_array;
        api.jni_string_array_set = &api_jni_string_array_set;
        api.log = &api_log;
        return api;
    }

    static void load_one(const char* path, const BogoPluginApi& api) {
        if (!path || g_loaded_paths.count(path)) return;
        void* handle = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        if (!handle) {
            BD_LOG("PLUGIN", "dlopen failed: %s: %s", path, dlerror());
            return;
        }
        auto init = (BogoPluginInit)dlsym(handle, "bogodroid_plugin_init");
        if (!init) {
            BD_LOG("PLUGIN", "missing bogodroid_plugin_init: %s", path);
            dlclose(handle);
            return;
        }
        int rc = init(&api);
        if (rc == BOGO_PLUGIN_DEFERRED) {
            dlclose(handle);
            return;
        }
        if (rc != BOGO_PLUGIN_OK) {
            BD_LOG("PLUGIN", "init failed rc=%d: %s", rc, path);
            dlclose(handle);
            return;
        }
        g_handles.push_back(handle);
        g_loaded_paths.insert(path);
    }

    static void load(so_module* lil2cpp, const char* config_path) {
        g_il2cpp = lil2cpp;
        g_config_path = config_path ? config_path : "";
        g_api = make_api();

        std::string plugin_glob = "unityloader.d/*.so";
        if (!g_config_path.empty()) {
            std::filesystem::path cfg(g_config_path);
            auto dir = cfg.parent_path();
            if (!dir.empty())
                plugin_glob = (dir / "unityloader.d" / "*.so").string();
        }

        glob_t gl = {};
        int gr = glob(plugin_glob.c_str(), 0, nullptr, &gl);
        if (gr == GLOB_NOMATCH) {
            globfree(&gl);
            return;
        }
        if (gr != 0) {
            BD_LOG("PLUGIN", "glob failed for %s rc=%d", plugin_glob.c_str(), gr);
            globfree(&gl);
            return;
        }
        for (size_t i = 0; i < gl.gl_pathc; i++) {
            load_one(gl.gl_pathv[i], g_api);
        }
        globfree(&gl);
    }

    static void run_jni_init(FakeJni::Jvm* vm) {
        g_jvm = vm;
        for (const auto& entry : g_jni_init_callbacks)
            entry.cb((void*)vm, entry.userdata);
    }
}

extern "C" void bd_plugin_notify_asset_source(const char* path) {
    plugin_host::notify_asset_source(path);
}

extern "C" void bd_plugin_run_present_callbacks(void) {
    plugin_host::run_present_callbacks();
}

// ───────────────────────────────────────────────────────────────────────────
// ui_layout: one-shot HUD surgery. Reads [ui_layout], hooks <class>::<method>
// (the HUD builder, e.g. UI_InGame_Main::Start) and after it runs: hide[] each
// listed control, and optionally move move_to onto move_from. Calls UnityEngine
// methods (resolved + cached once). methodPointer takes a trailing MethodInfo*;
// Vector2/3 are arm64 HFAs (s0/s1[/s2]) — the typedefs set up registers.
namespace ui_layout {
    struct Vector2 { float x, y; };
    struct Vector3 { float x, y, z; };

    typedef void* (*p_domain_get)();
    typedef void** (*p_domain_get_assemblies)(void*, size_t*);
    typedef void* (*p_assembly_get_image)(void*);
    typedef const char* (*p_image_get_name)(void*);
    typedef void* (*p_class_from_name)(void*, const char*, const char*);
    typedef void* (*p_get_method)(void*, const char*, int);
    typedef uintptr_t (*orig8_t)(uintptr_t,uintptr_t,uintptr_t,uintptr_t,
                                 uintptr_t,uintptr_t,uintptr_t,uintptr_t);

    static p_domain_get            f_domain_get;
    static p_domain_get_assemblies f_domain_assemblies;
    static p_assembly_get_image    f_assembly_image;
    static p_image_get_name        f_image_name;
    static p_class_from_name       f_class_from_name;
    static p_get_method            f_get_method;

    // engine method thunks (methodPointer, MethodInfo*), resolved once post-init
    typedef void*   (*go_of_t)(void* comp, void* mi);            // Component.get_gameObject
    typedef void    (*setactive_t)(void* go, bool on, void* mi); // GameObject.SetActive(bool)
    typedef void*   (*tf_of_t)(void* comp, void* mi);            // Component.get_transform
    typedef Vector2 (*get_v2_t)(void* rt, void* mi);            // RectTransform Vector2 getter (pivot)
    typedef void    (*set_v2_t)(void* rt, Vector2 v, void* mi); // RectTransform Vector2 setter
    typedef Vector3 (*get_v3_t)(void* tf, void* mi);           // Transform.get_position (world)
    typedef void    (*set_v3_t)(void* tf, Vector3 v, void* mi); // Transform.set_position / set_localScale
    typedef int     (*get_i_t)(void* mi);                      // static int getter, e.g. Screen.get_width

    static go_of_t     m_get_go;    static void* mi_get_go;
    static setactive_t m_setactive; static void* mi_setactive;
    static tf_of_t     m_get_tf;    static void* mi_get_tf;
    static get_v2_t    m_get_piv;   static void* mi_get_piv;    // pivot
    static set_v2_t    m_set_piv;   static void* mi_set_piv;
    static get_v3_t    m_get_pos;   static void* mi_get_pos;    // world position (move)
    static set_v3_t    m_set_pos;   static void* mi_set_pos;
    static set_v3_t    m_set_scale; static void* mi_set_scale;  // localScale (hide backstop)
    static get_i_t     m_screen_w;  static void* mi_screen_w;   // Screen.width

    static const int MAXH = 16;
    static std::string g_cls, g_method;
    static int  g_hide[MAXH]; static int g_hide_n = 0;
    static int  g_move_from = -1, g_move_to = -1;
    static int  g_move_dx = 0, g_move_dy = 0;     // extra world-px offset after the move
    static int  g_right_margin = -1;              // >=0: pin x = Screen.width - margin (dynamic, 跨分辨率)
    static so_module* g_mod = nullptr;
    static uintptr_t  g_start_orig = 0;
    static bool       g_have_config = false;

    static void* find_image(const char* want) {
        void* dom = f_domain_get(); size_t n = 0;
        void** as = f_domain_assemblies(dom, &n);
        for (size_t i = 0; i < n; i++) {
            void* img = f_assembly_image(as[i]);
            const char* nm = f_image_name(img);
            if (nm && strstr(nm, want)) return img;
        }
        return nullptr;
    }

    // resolve a method to (methodPointer @ MethodInfo offset 0, MethodInfo*)
    static bool resolve(void* img, const char* ns, const char* cls,
                        const char* method, int argc, void** out_ptr, void** out_mi) {
        void* k = f_class_from_name(img, ns, cls);
        if (!k) { BD_LOG("UI", "class %s.%s not found", ns, cls); return false; }
        void* m = f_get_method(k, method, argc);
        if (!m) { BD_LOG("UI", "method %s.%s(%d) not found", cls, method, argc); return false; }
        *out_ptr = *(void**)m;
        *out_mi  = m;
        return *out_ptr != nullptr;
    }

    static void do_layout(void* self) {
        // move: match pivot + copy world position (parent-independent)
        if (g_move_from >= 0 && g_move_to >= 0) {
            void* from = *(void**)((uintptr_t)self + g_move_from);
            void* to   = *(void**)((uintptr_t)self + g_move_to);
            if (from && to) {
                void* rf = m_get_tf(from, mi_get_tf);
                void* rt = m_get_tf(to,   mi_get_tf);
                if (rf && rt) {
                    m_set_piv(rt, m_get_piv(rf, mi_get_piv), mi_set_piv);
                    Vector3 wp = m_get_pos(rf, mi_get_pos);   // 重击位 (y = 按钮行高度)
                    // 横向: right_margin 优先 (动态贴右, 跨分辨率), 否则固定 dx
                    if (g_right_margin >= 0) wp.x = (float)(m_screen_w(mi_screen_w) - g_right_margin);
                    else                     wp.x += (float)g_move_dx;
                    wp.y += (float)g_move_dy;
                    m_set_pos(rt, wp, mi_set_pos);
                    BD_LOG("UI", "move -> world(%.0f,%.0f) margin=%d dx=%d dy=%d", (double)wp.x, (double)wp.y, g_right_margin, g_move_dx, g_move_dy);
                }
            }
        }
        // hide: SetActive(false) + localScale=0 backstop (some buttons get
        // SetActive(true)'d again by game state; scale=0 keeps them invisible)
        Vector3 zero = {0.0f, 0.0f, 0.0f};
        for (int i = 0; i < g_hide_n; i++) {
            void* comp = *(void**)((uintptr_t)self + g_hide[i]);
            if (!comp) continue;
            void* go = m_get_go(comp, mi_get_go);
            if (go) m_setactive(go, false, mi_setactive);
            void* tf = m_get_tf(comp, mi_get_tf);
            if (tf) m_set_scale(tf, zero, mi_set_scale);
        }
        BD_LOG("UI", "applied: hid %d, move %#x->%#x", g_hide_n, g_move_from, g_move_to);
    }

    static uintptr_t start_hook(uintptr_t x0,uintptr_t x1,uintptr_t x2,uintptr_t x3,
                                uintptr_t x4,uintptr_t x5,uintptr_t x6,uintptr_t x7) {
        uintptr_t ret = ((orig8_t)g_start_orig)(x0,x1,x2,x3,x4,x5,x6,x7);
        // guard: do_layout calls into il2cpp/JNI, a stray throw must not kill the game
        if (x0) try { do_layout((void*)x0); } catch (...) { BD_LOG("UI", "do_layout threw, skipped"); }
        return ret;
    }

    // post-init: resolve engine thunks + HUD class, detour the HUD builder
    static void install() {
        if (!g_have_config) return;
        void* asmImg  = find_image("Assembly-CSharp");
        void* coreImg = find_image("UnityEngine.CoreModule");
        if (!asmImg || !coreImg) { BD_LOG("UI", "image missing asm=%p core=%p", asmImg, coreImg); return; }

        bool ok = true;
        ok &= resolve(coreImg, "UnityEngine", "Component",     "get_gameObject",       0, (void**)&m_get_go,    &mi_get_go);
        ok &= resolve(coreImg, "UnityEngine", "GameObject",    "SetActive",            1, (void**)&m_setactive, &mi_setactive);
        ok &= resolve(coreImg, "UnityEngine", "Component",     "get_transform",        0, (void**)&m_get_tf,    &mi_get_tf);
        ok &= resolve(coreImg, "UnityEngine", "RectTransform", "get_pivot",      0, (void**)&m_get_piv,   &mi_get_piv);
        ok &= resolve(coreImg, "UnityEngine", "RectTransform", "set_pivot",      1, (void**)&m_set_piv,   &mi_set_piv);
        ok &= resolve(coreImg, "UnityEngine", "Transform",     "get_position",   0, (void**)&m_get_pos,   &mi_get_pos);
        ok &= resolve(coreImg, "UnityEngine", "Transform",     "set_position",   1, (void**)&m_set_pos,   &mi_set_pos);
        ok &= resolve(coreImg, "UnityEngine", "Transform",     "set_localScale", 1, (void**)&m_set_scale, &mi_set_scale);
        ok &= resolve(coreImg, "UnityEngine", "Screen",        "get_width",      0, (void**)&m_screen_w, &mi_screen_w);
        if (!ok) { BD_LOG("UI", "engine thunk resolve failed; ui_layout disabled"); return; }

        void* k = f_class_from_name(asmImg, "", g_cls.c_str());
        if (!k) { BD_LOG("UI", "HUD class %s not found", g_cls.c_str()); return; }
        void* m = f_get_method(k, g_method.c_str(), 0);
        if (!m) { BD_LOG("UI", "%s.%s() not found", g_cls.c_str(), g_method.c_str()); return; }
        uintptr_t ptr = *(uintptr_t*)m;
        uintptr_t orig = 0;
        hook_address_detour(g_mod, ptr, (uintptr_t)&start_hook, &orig);
        if (!orig) { BD_LOG("UI", "detour %s.%s FAILED", g_cls.c_str(), g_method.c_str()); return; }
        g_start_orig = orig;
        BD_LOG("UI", "armed on %s.%s: hide=%d move=%#x->%#x @ %p",
               g_cls.c_str(), g_method.c_str(), g_hide_n, g_move_from, g_move_to, (void*)ptr);
    }

    static void load_config() {
        auto t = config["ui_layout"].as_table();
        if (!t) return;
        g_cls    = (*t)["class"].value<std::string>().value_or("");
        g_method = (*t)["method"].value<std::string>().value_or("Start");
        if (g_cls.empty()) return;
        if (auto arr = (*t)["hide"].as_array()) {
            for (auto&& n : *arr) {
                if (g_hide_n >= MAXH) break;
                auto v = n.value<int64_t>();
                if (v) g_hide[g_hide_n++] = (int)*v;
            }
        }
        g_move_from = (int)(*t)["move_from"].value<int64_t>().value_or(-1);
        g_move_to   = (int)(*t)["move_to"].value<int64_t>().value_or(-1);
        g_move_dx   = (int)(*t)["move_dx"].value<int64_t>().value_or(0);
        g_move_dy   = (int)(*t)["move_dy"].value<int64_t>().value_or(0);
        g_right_margin = (int)(*t)["right_margin"].value<int64_t>().value_or(-1);
        if (g_hide_n == 0 && (g_move_from < 0 || g_move_to < 0)) return;  // nothing to do
        g_have_config = true;
    }

    // call BEFORE il2cpp_patch::init so the post-init callback is registered first
    static void init(so_module* lil2cpp) {
        g_mod = lil2cpp;
        load_config();
        if (!g_have_config) return;
        f_domain_get        = (p_domain_get)so_symbol(lil2cpp, "il2cpp_domain_get");
        f_domain_assemblies = (p_domain_get_assemblies)so_symbol(lil2cpp, "il2cpp_domain_get_assemblies");
        f_assembly_image    = (p_assembly_get_image)so_symbol(lil2cpp, "il2cpp_assembly_get_image");
        f_image_name        = (p_image_get_name)so_symbol(lil2cpp, "il2cpp_image_get_name");
        f_class_from_name   = (p_class_from_name)so_symbol(lil2cpp, "il2cpp_class_from_name");
        f_get_method        = (p_get_method)so_symbol(lil2cpp, "il2cpp_class_get_method_from_name");
        if (!f_domain_get || !f_class_from_name || !f_get_method) {
            BD_LOG("UI", "missing il2cpp exports; ui_layout disabled");
            g_have_config = false; return;
        }
        il2cpp_patch::register_post_init(&install);
        BD_LOG("UI", "config loaded (%d hide, move %#x->%#x); install after runtime init",
               g_hide_n, g_move_from, g_move_to);
    }
}

int main(int argc, char* argv[])
{
    // Unbuffered stderr — glibc full-buffers (4KB) when stderr is a file,
    // and SIGKILL on lid-close would drop the tail of log.txt.
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IOLBF, 0);

    bd_time_init();
    bd_startup::init();
    BD_TIME("main() start");
    print_backtrace_on_segfault(); // Registers a signal handler to print backtrace on segfaults
    exit_on_signals(); // Exits when CTRL-C is presset (or SIGINT or SIGTERM is received)


    // Decode benchmark mode: measure FFmpeg on this CPU and exit without ever
    // touching Unity. See bd_media_bench() in thunks/ndk/media.cpp.
    if (const char* bench = getenv("BD_MEDIA_BENCH")) {
        const char* frames = getenv("BD_MEDIA_BENCH_FRAMES");
        bd_media_bench(bench, frames ? atoi(frames) : 0);
        return 0;
    }
    // On Android the main thread already owns an ALooper by the time any app
    // code runs: ActivityThread.main() calls Looper.prepareMainLooper(), which
    // creates it through ALooper_prepare(). Bogodroid has no ART, so the main
    // thread is looper-less — and Unity 6 looks the looper up during libunity.so
    // static init with ALooper_forThread() ("Couldn't retrieve native ALooper
    // for UI thread."); the resulting null ALooper becomes a null NdkLooper,
    // whose CreateHandler()/WaitForCreation() then dereference `this` and
    // SIGSEGV. Prepare it here, while we are still single-threaded, so the
    // lookup succeeds exactly like it does on device.
    ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);

    if (argc < 2) {
        fatal_error("Usage: %s <config file>\n", argv[0]);
        return -1;
    }

    std::string config_path_abs = std::filesystem::absolute(argv[1]).lexically_normal().string();

    // Init config, GLES pointers, JNI VN and bindings
    { bd_startup::Scope elapsed("config parse/chdir"); init_config(config_path_abs.c_str()); }
    // The video blit shader is rewritten at glShaderSource time, so a program
    // cached by an earlier (or pre-rewrite) build would silently skip the
    // rewrite and play the clip to an empty texture. Stamp the cache and drop it
    // when the stamp does not match. See platform/common/shader_cache.h.
    { bd_startup::Scope elapsed("shader cache scan"); bd_shader_cache::prepare(); }
    // Load JNI-aware plugins before class registration. Plugins that need
    // IL2CPP defer this early phase and are loaded again below.
    plugin_host::set_jvm(&vm);
    plugin_host::load(nullptr, config_path_abs.c_str());
    const bool track_first_game_frame = bd_startup_show();
    // sdl_initialize_gles();
    { bd_startup::Scope elapsed("plugin JNI init"); plugin_host::run_jni_init(&vm); }
    { bd_startup::Scope elapsed("JNI class registration"); InitJNIBinding(&vm); }

    // Unity 6 resolves DVM::FindLibrary() through
    // java.lang.Object.getClass().getClassLoader().findLibrary(), so a
    // getClass() that does not resolve kills il2cpp loading outright. These
    // dumps are opt-in (BD_JNI_PROBE=1) because they are only useful while
    // wiring up a new player version; BD_JNI_PROBE=<file> answers the next
    // [STUB-MISS] question without a rebuild (see bd_probe_script).
    if (const char* probe = getenv("BD_JNI_PROBE"); probe && *probe && *probe != '0') {
        {
            // Does re-running a registration land members on the class the VM
            // hands back? Separates "registration never happened" from
            // "findClass disagrees about which Class object we want".
            auto before = vm.findClass("com/unity3d/player/UnityPlayer");
            auto again = jnivm::com::unity3d::player::UnityPlayer::registerClass();
            auto after = vm.findClass("com/unity3d/player/UnityPlayer");
            BD_LOG("JNI-PROBE", "re-register UnityPlayer: before=%zu same=%d after=%zu methods=%zu",
                   before ? before->methods.size() : 0, before.get() == again.get(),
                   after ? after->methods.size() : 0, again->methods.size());
        }
        if (probe[1] != '\0') {
            bd_probe_script(probe);
        } else {
            bd_dump_members(vm.findClass("com/unity3d/player/UnityPlayerForActivityOrService").get(),
                            "getClass", 0);
            bd_dump_members(vm.findClass("android/app/Activity").get(), "Service", 0);
            bd_probe_method("java/lang/Object", "getClass", "()Ljava/lang/Class;");
            bd_probe_method("com/unity3d/player/UnityPlayerForActivityOrService", "getClass",
                            "()Ljava/lang/Class;");
            bd_probe_method("android/app/Activity", "getSystemService",
                            "(Ljava/lang/String;)Ljava/lang/Object;");
            bd_probe_method("android/content/Context", "getSystemService",
                            "(Ljava/lang/String;)Ljava/lang/Object;");
        }
    }

    JClass* unityBaseClass = vm.findClass("com/unity3d/player/UnityPlayer").get();

    // Unity 6 (6000.x) moved the player/render natives (initJni, nativeRender,
    // nativeResume, nativeRecreateGfxState, ...) off
    // com/unity3d/player/UnityPlayer onto
    // com/unity3d/player/UnityPlayerForActivityOrService, which is the class
    // UnityPlayerActivity instantiates. That class exists in every Unity 6
    // package, but which of the two actually carries the natives is only known
    // after libunity's JNI_OnLoad has registered them, so `unityClass` starts
    // as the pre-6 layout and is re-resolved below.
    JClass* unityV6Class = vm.findClass("com/unity3d/player/UnityPlayerForActivityOrService").get();
    JClass* unityClass = unityBaseClass;

    auto unityActivity = std::make_shared<jnivm::com::unity3d::player::UnityPlayerActivity>();
    std::shared_ptr<jnivm::com::unity3d::player::UnityPlayer> unityPlayer;
    if (unityV6Class)
        unityPlayer = std::make_shared<jnivm::com::unity3d::player::UnityPlayerForActivityOrService>();
    else
        unityPlayer = std::make_shared<jnivm::com::unity3d::player::UnityPlayer>();
    auto unityPlayerObj = std::dynamic_pointer_cast<jnivm::Object>(unityPlayer);
    unityActivity->mUnityPlayer = unityPlayer;
    jnivm::com::unity3d::player::UnityPlayer::currentActivity = unityActivity;
    BD_LOG("JNI", "UnityPlayerActivity=%p mUnityPlayer=%p currentActivity=%p",
           unityActivity.get(), unityActivity->mUnityPlayer.get(),
           jnivm::com::unity3d::player::UnityPlayer::currentActivity.get());
    auto& backend = InputBackend::instance();

    int module_count = 0;
    auto add_loaded_module = [&](so_module* mod, const char* path) {
        loaded_modules[module_count++] = mod;
        plugin_host::notify_module_loaded(path, mod);
    };

    // There is a weird incompatibility with Unity's incremental GC. Luckily there's a commandline parameter to overwrite it.
    putenv("GC_DISABLE_INCREMENTAL=1");

    BOOT_LOG("Loading libc++\n");
    so_module lcpp = {};
    uintptr_t addr_lcpp = 0x3100000000;
    const char* path_lcpp = "lib/arm64-v8a/libc++_shared.so";
    if (!load_so_from_file(&lcpp, path_lcpp, addr_lcpp)) {
        BOOT_LOG("No libhelp found\n");
    }
    add_loaded_module(&lcpp, path_lcpp);

    so_module lbootstrap = {};
    uintptr_t addr_lbootstrap = 0x4200000000;
    const char* path_lbootstrap = "lib/arm64-v8a/libBootstrap.so";

    so_module ldobby = {};
    uintptr_t addr_ldobby = 0x4250000000;
    const char* path_ldobby = "lib/arm64-v8a/libdobby.so";
    if (llcompat) {
        BOOT_LOG("LemonLoader Compat active, loading libBootstrap.so and libdobby.so\n");
        if (!load_so_from_file(&ldobby, path_ldobby, addr_ldobby)) {
            BOOT_LOG("No libdobby found\n");
        }
        add_loaded_module(&ldobby, path_ldobby);

        if (!load_so_from_file(&lbootstrap, path_lbootstrap, addr_lbootstrap)) {
            BOOT_LOG("No libbootstrap found\n");
        }
        add_loaded_module(&lbootstrap, path_lbootstrap);

        so_module* mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lcrypto = "lib/arm64-v8a/libcrypto.so";
        if (mod && load_so_from_file(mod, path_lcrypto, 0x4251000000)) {
            BOOT_LOG("  Loaded: libcrypto.so\n");
            add_loaded_module(mod, path_lcrypto);
        }

        mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lssl = "lib/arm64-v8a/libssl.so";
        if (mod && load_so_from_file(mod, path_lssl, 0x4252000000)) {
            BOOT_LOG("  Loaded: libssl.so\n");
            add_loaded_module(mod, path_lssl);
        }

        mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lhostfxr = "assets/dotnet/host/fxr/8.0.6/libhostfxr.so";
        if (mod && load_so_from_file(mod, path_lhostfxr, 0x4253000000)) {
            BOOT_LOG("  Loaded: libhostfxr.so\n");
            add_loaded_module(mod, path_lhostfxr);
        }

        mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lhostpolicy = "assets/dotnet/shared/Microsoft.NETCore.App/8.0.6/libhostpolicy.so";
        if (mod && load_so_from_file(mod, path_lhostpolicy, 0x4254000000)) {
            BOOT_LOG("  Loaded: libhostpolicy.so\n");
            add_loaded_module(mod, path_lhostpolicy);
        }

        mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lcoreclr = "assets/dotnet/shared/Microsoft.NETCore.App/8.0.6/libcoreclr.so";
        if (mod && load_so_from_file(mod, path_lcoreclr, 0x4255000000)) {
            BOOT_LOG("  Loaded: libcoreclr.so\n");
            add_loaded_module(mod, path_lcoreclr);
        }

        mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lsystem_native = "assets/dotnet/shared/Microsoft.NETCore.App/8.0.6/libSystem.Native.so";
        if (mod && load_so_from_file(mod, path_lsystem_native, 0x4256000000)) {
            BOOT_LOG("  Loaded: libSystem.Native.so\n");
            add_loaded_module(mod, path_lsystem_native);
        }

        mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lglobalization_native = "assets/dotnet/shared/Microsoft.NETCore.App/8.0.6/libSystem.Globalization.Native.so";
        if (mod && load_so_from_file(mod, path_lglobalization_native, 0x4257000000)) {
            BOOT_LOG("  Loaded: libSystem.Globalization.Native.so\n");
            add_loaded_module(mod, path_lglobalization_native);
        }

        mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lcompression_native = "assets/dotnet/shared/Microsoft.NETCore.App/8.0.6/libSystem.IO.Compression.Native.so";
        if (mod && load_so_from_file(mod, path_lcompression_native, 0x4258000000)) {
            BOOT_LOG("  Loaded: libSystem.IO.Compression.Native.so\n");
            add_loaded_module(mod, path_lcompression_native);
        }

        mod = (so_module*)calloc(1, sizeof(so_module));
        const char* path_lcrypto_native = "assets/dotnet/shared/Microsoft.NETCore.App/8.0.6/libSystem.Security.Cryptography.Native.OpenSsl.so";
        if (mod && load_so_from_file(mod, path_lcrypto_native, 0x4259000000)) {
            BOOT_LOG("  Loaded: libSystem.Security.Cryptography.Native.OpenSsl.so\n");
            add_loaded_module(mod, path_lcrypto_native);
        }

        auto lemonBootJNI_OnLoad = (jint (*)(JavaVM* vm, void* reserved))(so_symbol(&lbootstrap, "JNI_OnLoad"));
        if (lemonBootJNI_OnLoad) {
            BOOT_LOG("calling JNI_OnLoad from libBootstrap.so\n");
            lemonBootJNI_OnLoad(&vm, nullptr);
        }
    }

    BD_TIME("before loading libmain.so");
    BOOT_LOG("Loading libmain\n");
    so_module lmain = {};
    uintptr_t addr_lmain = 0x3200000000;
    const char* path_lmain = "lib/arm64-v8a/libmain.so";
    if (!load_so_from_file(&lmain, path_lmain, addr_lmain)) {
        return 1;
    }
    add_loaded_module(&lmain, path_lmain);
    BD_TIME("after loading libmain.so");

    BD_TIME("before loading libil2cpp.so");
    BOOT_LOG("Loading libil2cpp\n");
    so_module lil2cpp = {};
    so_module lposix = {};
    so_module lmnative = {};
    uintptr_t addr_lil2cpp = 0x3600000000;
    const char* path_lil2cpp = "lib/arm64-v8a/libil2cpp.so";
    const char* loaded_runtime_path = path_lil2cpp;
    if (!load_so_from_file(&lil2cpp, path_lil2cpp, addr_lil2cpp)) {
        BOOT_LOG("il2cpp not found, trying libmono\n");
        const char* path_mono = "lib/arm64-v8a/libmonobdwgc-2.0.so";
        if (!load_so_from_file(&lil2cpp, path_mono, addr_lil2cpp)) {
            return 1;
        }
        loaded_runtime_path = path_mono;
        BOOT_LOG("Loading libMonoPosixHelper.so\n");
        uintptr_t addr_lposix = 0x3700000000;
        const char* path_lposix = "lib/arm64-v8a/libMonoPosixHelper.so";
        if (!load_so_from_file(&lposix, path_lposix, addr_lposix)) {
            return 1;
        }
        add_loaded_module(&lposix, path_lposix);

        BOOT_LOG("Loading libmono-native.so\n");
        uintptr_t addr_lmnative = 0x3750000000;
        const char* path_lmnative = "lib/arm64-v8a/libmono-native.so";
        if (!load_so_from_file(&lmnative, path_lmnative, addr_lmnative)) {
            return 1;
        }
        add_loaded_module(&lmnative, path_lmnative);

        so_dynamic_libraries[4] = symtable_monobridge;
        so_dynamic_libraries[5] = NULL;
        monobridge_init(&lil2cpp);
    }
    add_loaded_module(&lil2cpp, loaded_runtime_path);
    BD_TIME("after loading libil2cpp.so");

    plugin_host::load(&lil2cpp, config_path_abs.c_str());

    // HUD surgery (reads [ui_layout]). MUST precede il2cpp_patch::init. Inert if absent.
    ui_layout::init(&lil2cpp);

    // Arm the generic il2cpp value-patch framework (reads [[il2cpp_patch]] from
    // config; resolves + hooks once il2cpp_init runs). Inert if no patches.
    il2cpp_patch::init(&lil2cpp);

#ifdef IL2CPP_TRACE
    if(config["debug"]["log_il2cpp"].value_or<bool>(false))
        il2cpp_log_shim_init(&lil2cpp, symtable_monobridge);
#endif

    BD_TIME("before loading libunity.so");
    BOOT_LOG("Loading libunity\n");
    so_module lunity = {};
    uintptr_t addr_lunity = 0x3800000000;
    const char* path_lunity = "lib/arm64-v8a/libunity.so";
    if (!load_so_from_file(&lunity, path_lunity, addr_lunity)) {
        return 1;
    }
    add_loaded_module(&lunity, path_lunity);
    g_lunity_base = addr_lunity;
    BD_TIME("after loading libunity.so");

    // libAkSoundEngine.so (Wwise). IL2CPP resolves [DllImport("AkSoundEngine")]
    // by dlopen("libAkSoundEngine.so") + dlsym, and dlopen_impl only answers for
    // modules that are already registered in its head list. Left out here, the
    // dlopen falls through to the 0xDEAD sentinel, every dlsym miss becomes an
    // EntryPointNotFoundException in the managed layer, and the whole
    // AkSoundEngineController.Init / RegisterGameObj chain throws on startup.
    // Loading it eagerly up front is what the Android linker would have done
    // anyway (it lives in the app's own lib/arm64-v8a alongside libunity).
    BOOT_LOG("Loading libAkSoundEngine\n");
    so_module lak = {};
    uintptr_t addr_lak = 0x3A00000000;
    const char* path_lak = "lib/arm64-v8a/libAkSoundEngine.so";
    if (!load_so_from_file(&lak, path_lak, addr_lak)) {
        BOOT_LOG("No libAkSoundEngine found\n");
    } else {
        add_loaded_module(&lak, path_lak);

        // Wwise caches the JavaVM in exactly one place, and JNI_OnLoad is it: the
        // whole function is `adrp x2,<bss>; mov w1,#0x10006; str x0,[x2,#1088]; ret`
        // -- store the vm, return JNI_VERSION_1_6. The Android linker would have run
        // this at dlopen time; so_load() only runs .init_array, so the cached vm stays
        // NULL, AK::SoundEngine::Init returns AK_Fail, and the engine never comes up
        // ("AkInitializer.cs Awake() was not executed yet" every frame, PostEvent a
        // no-op). libmain/libil2cpp/libunity are all called explicitly below; Wwise
        // was the one module left out.
        auto akJNI_OnLoad = (jint (*)(JavaVM* vm, void* reserved))(so_symbol(&lak, "JNI_OnLoad"));
        if (akJNI_OnLoad) {
            BD_TIME("before libAkSoundEngine JNI_OnLoad");
            jint ak_ver = akJNI_OnLoad(&vm, nullptr);
            BD_LOG("AUDIO", "libAkSoundEngine JNI_OnLoad(%p) -> 0x%x (JavaVM cached)",
                   (void*)akJNI_OnLoad, (unsigned)ak_ver);
            BD_TIME("after libAkSoundEngine JNI_OnLoad");
        } else {
            BD_LOG("AUDIO", "libAkSoundEngine: JNI_OnLoad symbol not found");
        }
    }
    BD_TIME("after loading libAkSoundEngine.so");

    BOOT_LOG("Loading libburst\n");
    so_module lburst = {};
    uintptr_t addr_lburst = 0x4000000000;
    const char* path_lburst = "lib/arm64-v8a/lib_burst_generated.so";
    if (!load_so_from_file(&lburst, path_lburst, addr_lburst)) {
        BOOT_LOG("No libburst found\n");
    } else
        add_loaded_module(&lburst, path_lburst);

    BOOT_LOG("Loading libUnityHelp\n");
    so_module lhelpers = {};
    uintptr_t addr_lhelpers = 0x4200000000;
    const char* path_lhelpers = "lib/arm64-v8a/libUnityHelpers_Android.so";
    if (!load_so_from_file(&lhelpers, path_lhelpers, addr_lhelpers)) {
        BOOT_LOG("No libhelp found\n");
    }
    add_loaded_module(&lhelpers, path_lhelpers);

    const char* directory = "assets/bin/Data/Managed/";
    DIR* d = opendir(directory);
    if (!d) {
        perror(directory);
        return -1;
    }

    BOOT_LOG("Loading assemblies from: %s\n", directory);
    struct dirent* entry;
    while ((entry = readdir(d)) != NULL) {
        if (!ends_with(entry->d_name, ".dll.so")) {
            continue;
        }

        char path[512];
        // Assumes the directory path has a trailing slash
        snprintf(path, sizeof(path), "%s%s", directory, entry->d_name);

        so_module* mod = (so_module*)calloc(1, sizeof(so_module));
        if (mod && load_so_from_file(mod, path, (uintptr_t)NULL)) {
            BOOT_LOG("  Loaded: %s\n", entry->d_name);
            add_loaded_module(mod, path);
        } else {
            warning("  Failed to load: %s\n", path);
            free(mod); // It is safe to call free() on a NULL pointer
        }
    }
    closedir(d);

    auto mainJNI_OnLoad = (jint (*)(JavaVM* vm, void* reserved))(so_symbol(&lmain, "JNI_OnLoad"));
    if (mainJNI_OnLoad) {
        BD_TIME("before libmain JNI_OnLoad");
        BOOT_LOG("calling JNI_OnLoad from libmain.so\n");
        mainJNI_OnLoad(&vm, nullptr);
        BD_TIME("after libmain JNI_OnLoad");
    }

    JClass* nativeLoaderClass = vm.findClass("com/unity3d/player/NativeLoader").get();
    LocalFrame frame(vm);
    auto mainLoad = nativeLoaderClass->getMethod("(Ljava/lang/String;)Z", "load");

    BOOT_LOG("calling com/unity3d/player/NativeLoader/load from libmain.so\n");
    jvalue ret = mainLoad.invoke(frame.getJniEnv(), nativeLoaderClass, (JString) "lib/arm64-v8a");
    if (!ret.z) {
        BOOT_LOG("libmain.so:load returned false, game could not be loaded\n");
        return 1;
    }

    auto il2cppJNI_OnLoad = (jint (*)(JavaVM* vm, void* reserved))(so_symbol(&lil2cpp, "JNI_OnLoad"));
    if (il2cppJNI_OnLoad) {
        BD_TIME("before libil2cpp JNI_OnLoad");
        BOOT_LOG("calling JNI_OnLoad from libil2cpp.so (%p)\n", (void*)il2cppJNI_OnLoad);
        il2cppJNI_OnLoad(&vm, nullptr);
        BD_TIME("after libil2cpp JNI_OnLoad");
    }

    auto unityJNI_OnLoad = (jint (*)(JavaVM* vm, void* reserved))(so_symbol(&lunity, "JNI_OnLoad"));
    if (unityJNI_OnLoad) {
        BD_TIME("before libunity JNI_OnLoad");
        BOOT_LOG("calling JNI_OnLoad from libunity.so (%p)\n", (void*)unityJNI_OnLoad);
        unityJNI_OnLoad(&vm, nullptr);
        BD_TIME("after libunity JNI_OnLoad");
    }

    // Unity's Java UnityPlayer constructor news an HFPStatus, stores it in
    // m_HFPStatus and its constructor calls the (libunity-owned) native
    // HFPStatus.initHFPStatusJni() — that call is how libunity caches the
    // object it later drives for Bluetooth hands-free (SCO) audio routing
    // (clearHFPStat/getHFPStat/setHFPRecordingStat). Our Java side does not run,
    // so both steps happen here. It has to be *after* the JNI_OnLoad above:
    // before it, initHFPStatusJni does not exist yet and the call would resolve
    // to nothing, leaving libunity with a null object to call clearHFPStat on
    // ("CallMethod object is null", Class=`Invalid`).
    if (auto hfpClass = vm.findClass("com/unity3d/player/HFPStatus")) {
        unityPlayer->m_HFPStatus =
            std::make_shared<jnivm::com::unity3d::player::HFPStatus>(unityActivity);
        auto hfpObj = std::dynamic_pointer_cast<jnivm::Object>(unityPlayer->m_HFPStatus);
        LocalFrame hfpFrame(vm);
        if (auto initHfp = hfpClass->getMethod("()V", "initHFPStatusJni")) {
            initHfp.invoke(hfpFrame.getJniEnv(), hfpObj.get());
            BD_LOG("HFPStatus", "initHFPStatusJni() invoked (libunity caches the object)");
        } else {
            BD_LOG("HFPStatus",
                   "initHFPStatusJni not registered by libunity; SCO audio path has no object");
        }
    } else {
        BD_LOG("HFPStatus", "class not found; SCO audio path has no object");
    }

    bd_dump_natives(unityBaseClass, "UnityPlayer");
    bd_dump_natives(unityV6Class, "UnityPlayerForActivityOrService");

    // libunity has registered its natives by now: Unity 6 attaches the render
    // entry points to UnityPlayerForActivityOrService, older versions keep
    // them on UnityPlayer. Drive whichever one actually has nativeRender.
    if (unityV6Class && unityV6Class->getMethod("()Z", "nativeRender")) {
        unityClass = unityV6Class;
        BD_LOG("JNI", "Unity 6 layout: player natives live on %s", unityClass->getName().c_str());
    }

    backend.setKeyCallback([unityActivity](std::shared_ptr<jnivm::android::view::KeyEvent> event) {
        unityActivity->injectEvent(event);
    });

    backend.setMotionCallback([unityActivity](std::shared_ptr<jnivm::android::view::MotionEvent> event) {
        unityActivity->injectEvent(event);
    });
    backend.setPowerKeyCallback(bd_power_key_event);

    // initJni does not necessarily live on the class that carries nativeRender.
    // Unity 6000.0.x keeps it on com/unity3d/player/UnityPlayer while
    // nativeRender / nativeResume / nativeRecreateGfxState have already moved to
    // UnityPlayerForActivityOrService. Blackmoor 2 (6000.0.70f1) is exactly
    // that shape: RegisterNatives logs
    //   initJni (Landroid/content/Context;I)V  ->  under UnityPlayer
    // while the ForActivityOrService table has 41 entries and none of them is
    // initJni. Probing only the render class aborts with "did not register it",
    // so try the render class first and fall back to the base player class.
    auto find_init_jni = [&](const char* sig) {
        auto m = unityClass->getMethod(sig, "initJni");
        if (!m && unityBaseClass && unityClass != unityBaseClass)
            m = unityBaseClass->getMethod(sig, "initJni");
        return m;
    };

    auto unityInitJni = find_init_jni("(Landroid/content/Context;ILjava/lang/String;)V");
    auto activity = std::make_shared<jnivm::android::app::Activity>();
    LocalFrame frame2(vm);
    if (unityInitJni) {
        // Unity 6: initJni(Context, contextType, cmdline). The int is
        // UnityPlayer's context type enum — 0 = "ActivityOrService",
        // 1 = "GameActivity" (com.unity3d.player.a.l in the Java sources).
        // The String is the same "-force-..." command line Unity would read
        // from the Intent extra "unity", so it has to be non-null.
        const std::string cmdline = bd_unity_cmdline();
        BOOT_LOG("calling initJni(Context, 0, \"%s\") from libunity.so\n", cmdline.c_str());
        unityInitJni.invoke(frame2.getJniEnv(), unityPlayerObj.get(), activity,
                            (FakeJni::JInt)0, std::make_shared<FakeJni::JString>(cmdline));
    } else if ((unityInitJni = find_init_jni("(Landroid/content/Context;I)V"))) {
        // Unity 6000.0.x: initJni(Context, contextType) -- same enum, but the
        // cmdline String argument does not exist yet (it appears in later 6000.x).
        BOOT_LOG("calling initJni(Context, 0) from libunity.so (Unity 6000.0.x)\n");
        unityInitJni.invoke(frame2.getJniEnv(), unityPlayerObj.get(), activity,
                            (FakeJni::JInt)0);
    } else {
        unityInitJni = find_init_jni("(Landroid/content/Context;)V");
        if (!unityInitJni) {
            fatal_error("initJni not found on %s or %s: libunity.so did not register it\n",
                        unityClass->getName().c_str(),
                        unityBaseClass ? unityBaseClass->getName().c_str() : "(none)");
        }
        BOOT_LOG("calling initJni from libunity.so\n");
        unityInitJni.invoke(frame2.getJniEnv(), unityPlayerObj.get(), activity);
    }

    // initJni() is where Unity commits to the ActivityOrService role; a second
    // dump shows whether the render entry points were attached during it.
    bd_dump_natives(unityClass, "player (after initJni)");

    // In another thread, start the event loop
    std::thread([&backend]() {
        backend.runEventLoop();
    }).detach();

    // vm.printStatistics();
    // return 0;

    auto unityNRecreateGfxState = unityClass->getMethod("(ILandroid/view/Surface;)V", "nativeRecreateGfxState");
    if (!unityNRecreateGfxState)
        fatal_error("nativeRecreateGfxState not registered on %s\n", unityClass->getName().c_str());
    BOOT_LOG("calling nativeRecreateGfxState from libunity.so\n");
    auto surface = std::make_shared<jnivm::android::view::Surface>();
    LocalFrame frame3(vm);
    { bd_startup::Scope elapsed("Unity nativeRecreateGfxState");
      unityNRecreateGfxState.invoke(frame3.getJniEnv(), unityPlayerObj.get(), 0, surface); }

    auto unityNRestartACtivityIndicator = unityClass->getMethod("()V", "nativeRestartActivityIndicator");
    if (unityNRestartACtivityIndicator) {
        BOOT_LOG("calling nativeRestartActivityIndicator from libunity.so\n");
        unityNRestartACtivityIndicator.invoke(frame3.getJniEnv(), unityPlayerObj.get());
    }

    // Unity 2018.2 does not register nativeSendSurfaceChangedEvent, while
    // newer Unity Android players do. Treat it as an optional lifecycle hook
    // so older IL2CPP players can reach nativeResume/nativeRender.
    auto unityNSendSurfaceChangedEvent =
        unityClass->getMethod("()V", "nativeSendSurfaceChangedEvent");
    if (unityNSendSurfaceChangedEvent) {
        BOOT_LOG("calling nativeSendSurfaceChangedEvent from libunity.so\n");
        unityNSendSurfaceChangedEvent.invoke(frame3.getJniEnv(), unityPlayerObj.get());
    } else {
        BOOT_LOG("nativeSendSurfaceChangedEvent unavailable; continuing\n");
    }

    gdb_break_here();

    bd_startup_wait_before_resume();

    auto unityNResume = unityClass->getMethod("()V", "nativeResume");
    BOOT_LOG("calling nativeResume from libunity.so\n");
    { bd_startup::Scope elapsed("Unity nativeResume");
      unityNResume.invoke(frame3.getJniEnv(), unityPlayerObj.get()); }

    auto unityNFocusChanged = unityClass->getMethod("(Z)V", "nativeFocusChanged");
    BOOT_LOG("calling nativeFocusChanged from libunity.so\n");
    { bd_startup::Scope elapsed("Unity nativeFocusChanged");
      unityNFocusChanged.invoke(frame3.getJniEnv(), unityPlayerObj.get(), true); }

    auto unityNRender = unityClass->getMethod("()Z", "nativeRender");
    BD_TIME("before first nativeRender");
    BOOT_LOG("calling nativeRender from libunity.so\n");
    bd_power_wait_if_requested(0);
    bd_input_observer_begin_frame();
    { bd_startup::Scope elapsed("first nativeRender");
      unityNRender.invoke(frame3.getJniEnv(), unityPlayerObj.get()); }
    BD_TIME("after first nativeRender");

    // Unity presents its own splash while Time.frameCount is still zero.
    // Query on the Unity main thread only, after internal call registration.
    using FrameCount = int (*)();
    FrameCount startup_frame_count = nullptr;
    if (track_first_game_frame) {
        using Resolve = void* (*)(const char*);
        auto resolve = reinterpret_cast<Resolve>(so_symbol(&lil2cpp, "il2cpp_resolve_icall"));
        if (resolve)
            startup_frame_count = reinterpret_cast<FrameCount>(resolve("UnityEngine.Time::get_frameCount()"));
        if (!startup_frame_count) bd_startup_use_swap_fallback();
    }

    BOOT_LOG("Entering nativeRender loop...\n");
    fflush(stdout);
    fflush(stderr);

    // nativeRender() returns false after Application.Quit() — must stop rendering
    // or Unity crashes mid-shutdown. OnApplicationQuit has already saved PlayerPrefs;
    // we only flush our own SharedPreferences and fast-exit (skip dtor cascade).
#ifdef BD_ENABLE_LOG
    unsigned startup_frames = 0, startup_slow_reports = 0;
#endif
    uint64_t native_render_frames = 1;
    while (true) {
        if (startup_frame_count && startup_frame_count() > 0) {
            bd_startup::mark("first Unity game frame completed");
            bd_startup_scene_ready();
            startup_frame_count = nullptr;
        }
        bd_power_wait_if_requested(native_render_frames);
        bd_input_observer_begin_frame();
#ifdef BD_ENABLE_LOG
        const double render_begin = bd_startup::ms();
#endif
        auto ret4 = unityNRender.invoke(frame3.getJniEnv(), unityPlayerObj.get());
        ++native_render_frames;
#ifdef BD_ENABLE_LOG
        if (render_begin < 20000 && startup_slow_reports < 12) {
            const double duration = bd_startup::ms() - render_begin;
            if (duration > 100) {
                ++startup_slow_reports;
                BD_LOG("STARTUP", "+%.3fms nativeRender frame=%u duration=%.3fms",
                       bd_startup::ms(), startup_frames + 2, duration);
            }
        }
        ++startup_frames;
#endif
        if (jnivm::com::unity3d::player::activity_finish_ready()) {
            BD_LOG("EXIT", "Activity.finish requested and input idle - stopping Unity render loop");
            bd_flush_prefs_impl();
            bd_haptics::prepare_exit();
            _exit(0);
        }
        if (!ret4.z) {
            BD_LOG("EXIT", "nativeRender returned false - Unity requested quit");
            bd_flush_prefs_impl();
            bd_haptics::prepare_exit();
            _exit(0);
        }
    }

    BOOT_LOG("Exit.\n");
    return 0;
}
