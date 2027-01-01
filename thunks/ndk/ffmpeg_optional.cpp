#define BD_FFMPEG_OPTIONAL_IMPLEMENTATION
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include "ffmpeg_optional.h"

#include <dlfcn.h>
#include <mutex>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include "logging.h"

namespace bd_ffmpeg {
#define BD_FFMPEG_DEFINE(name) decltype(&::name) name = nullptr;
BD_FFMPEG_SYMBOLS(BD_FFMPEG_DEFINE)
#undef BD_FFMPEG_DEFINE

namespace {
std::once_flag g_once;
bool g_available = false;

void* open_one(const char* soname) {
    dlerror();
    void* handle = dlopen(soname, RTLD_LAZY | RTLD_GLOBAL);
    if (!handle) {
        const char* error = dlerror();
        BD_LOG("FFMPEG", "dlopen %s failed: %s", soname,
               error ? error : "unknown error");
    }
    return handle;
}

void load_once() {
#if LIBAVCODEC_VERSION_MAJOR >= 60
    // FFmpeg 6.1: MiniLoong (RK3566) firmware only ships this generation, and
    // its h264_rkmpp decoder is the Rockchip MPP hardware path. The loader is
    // still dlopen-only; this is just the soname set of the same API.
    void* avutil = open_one("libavutil.so.58");
    void* swresample = open_one("libswresample.so.4");
    void* swscale = open_one("libswscale.so.7");
    void* avcodec = open_one("libavcodec.so.60");
    void* avformat = open_one("libavformat.so.60");
#else
    void* avutil = open_one("libavutil.so.56");
    void* swresample = open_one("libswresample.so.3");
    void* swscale = open_one("libswscale.so.5");
    void* avcodec = open_one("libavcodec.so.58");
    void* avformat = open_one("libavformat.so.58");
#endif
    g_available = avutil && swresample && swscale && avcodec && avformat;
#define BD_FFMPEG_LOAD(name) \
    name = reinterpret_cast<decltype(name)>(dlsym(RTLD_DEFAULT, #name)); \
    if (!name) BD_LOG("FFMPEG", "symbol missing: %s", #name); \
    g_available = g_available && name;
    BD_FFMPEG_SYMBOLS(BD_FFMPEG_LOAD)
#undef BD_FFMPEG_LOAD
}
} // namespace

bool ensure_loaded() {
    std::call_once(g_once, load_once);
    return g_available;
}

const AVCodec* preferred_video_decoder(AVCodecID id)
{
#if LIBAVCODEC_VERSION_MAJOR >= 60
    // MiniLoong's FFmpeg 6.1 is built with Rockchip MPP. Prefer the hardware
    // decoder for H.264 when the MPP device is present; every other codec and
    // every device without h264_rkmpp keeps the software decoder. "software"
    // (or "0") in BD_VIDEO_DECODER forces the old FFmpeg path for A/B runs.
    if (id == AV_CODEC_ID_H264) {
        const char* forced = std::getenv("BD_VIDEO_DECODER");
        const bool force_software =
            forced && (std::strcmp(forced, "software") == 0 ||
                       std::strcmp(forced, "0") == 0);
        static const bool mpp_device = ::access("/dev/mpp_service", F_OK) == 0;
        if (mpp_device && !force_software) {
            if (const AVCodec* hardware =
                    avcodec_find_decoder_by_name("h264_rkmpp")) {
                BD_LOG("FFMPEG", "H264 decoder: %s (Rockchip MPP hardware)",
                       hardware->name);
                return hardware;
            }
            BD_LOG("FFMPEG", "h264_rkmpp unavailable, using software H264");
        }
    }
#endif
    return avcodec_find_decoder(id);
}
} // namespace bd_ffmpeg
