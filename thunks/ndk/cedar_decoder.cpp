// cedar_decoder.cpp - see cedar_decoder.h.
//
// Layout notes that cost a day of probing, kept here so they are not lost:
//  * libcedarc must be loaded by absolute path: AddVDPlugin() finds the decoder
//    plugins by looking at the mapped path of libvdecoder.so in /proc/self/maps
//    and scandir'ing that directory. If libvdecoder.so is not mapped, or the
//    libaw*.so plugins are not next to it, the format table stays empty and
//    InitializeVideoDecoder fails with "unsupported format H264".
//  * CONF_VE_IPC_ENABLE must stay off when building libcedarc for Linux, and
//    the H700 kernel driver accepts the A133 glibc build of libVE.so unchanged.
//  * CedarC hands frames back as YV12: pData0=Y, pData1=V, pData2=U.

#include "cedar_decoder.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>

#include "cedar_include/vdecoder.h"

namespace cedar {
namespace {

// TrimUI 1.0.6 libvdecoder.so (351cc5a8...), verified against firmware
// DWARF. Only the fields used below are shared with H700, NOT VConfig.
struct TrimuiConfig {
    uint8_t reserved0[48];
    int pixel_format;
    uint8_t reserved1[24];
    int frame_buffers;
    uint8_t reserved2[56];
    void* memops;
    uint8_t reserved3[64];
};
#if defined(__aarch64__)
static_assert(sizeof(TrimuiConfig) == 208 && offsetof(TrimuiConfig, pixel_format) == 48 &&
              offsetof(TrimuiConfig, frame_buffers) == 76 && offsetof(TrimuiConfig, memops) == 136);
static_assert(sizeof(VideoStreamInfo) == 64 && offsetof(VideoStreamInfo, bIsFramePackage) == 48);
static_assert(sizeof(VideoStreamDataInfo) == 64 && offsetof(VideoStreamDataInfo, bValid) == 48 &&
              offsetof(VideoStreamDataInfo, nPts) == 16);
static_assert(offsetof(VideoPicture, nPts) == 64 && offsetof(VideoPicture, pData0) == 80 &&
              offsetof(VideoPicture, video_full_range_flag) == 200 &&
              offsetof(VideoPicture, matrix_coeffs) == 208);
#endif

struct Api {
    void (*add_plugin)() = nullptr;
    VideoDecoder* (*create)() = nullptr;
    void (*destroy)(VideoDecoder*) = nullptr;
    void (*reset)(VideoDecoder*) = nullptr;
    int (*init)(VideoDecoder*, VideoStreamInfo*, void*) = nullptr;
    int (*decode)(VideoDecoder*, int, int, int, int64_t) = nullptr;
    int (*request_buf)(VideoDecoder*, int, char**, int*, char**, int*, int) = nullptr;
    int (*submit)(VideoDecoder*, VideoStreamDataInfo*, int) = nullptr;
    VideoPicture* (*request_picture)(VideoDecoder*, int) = nullptr;
    int (*return_picture)(VideoDecoder*, VideoPicture*) = nullptr;
};

Api g_api;
bool g_tried = false;
bool g_ok = false;
bool g_trimui = false;

void* load_global(const std::string& path)
{
    // RTLD_GLOBAL so later libraries can resolve their DT_NEEDED symbols and
    // the plugin dlopen()s inside AddVDPlugin() see them too.
    return dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
}

template <typename T>
bool resolve(void* handle, const char* name, T& slot)
{
    slot = reinterpret_cast<T>(dlsym(handle, name));
    return slot != nullptr;
}

void* load_bundled(const std::string& dir)
{
    if (dir == "/usr/lib" || dir == "/usr/lib/")
        return nullptr;
    // The H700 distribution ships a private dependency set without rpaths.
    // Resolve its libraries in passes, regardless of directory listing order.
    std::vector<std::string> files;
    if (DIR* raw = opendir(dir.c_str())) {
        while (dirent* entry = readdir(raw)) {
            const std::string name = entry->d_name;
            if (name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0)
                files.push_back(name);
        }
        closedir(raw);
    }
    std::sort(files.begin(), files.end());
    std::vector<bool> loaded(files.size(), false);
    void* vdecoder = nullptr;
    for (int pass = 0; pass < 8; ++pass) {
        bool progress = false;
        for (size_t i = 0; i < files.size(); ++i) {
            if (loaded[i])
                continue;
            void* handle = load_global(dir + "/" + files[i]);
            if (!handle)
                continue;
            loaded[i] = true;
            progress = true;
            if (files[i] == "libvdecoder.so")
                vdecoder = handle;
        }
        if (!progress)
            break;
    }
    return vdecoder;
}

}  // namespace

std::vector<uint8_t> annexb_parameter_sets(const uint8_t* extradata, int size)
{
    std::vector<uint8_t> out;
    if (!extradata || size < 7 || extradata[0] != 1)
        return out;
    int pos = 5;
    const int num_sps = extradata[pos++] & 0x1f;
    for (int i = 0; i < num_sps && pos + 2 <= size; ++i) {
        const int len = (extradata[pos] << 8) | extradata[pos + 1];
        pos += 2;
        if (len <= 0 || pos + len > size) return {};
        const uint8_t start[] = {0, 0, 0, 1};
        out.insert(out.end(), start, start + 4);
        out.insert(out.end(), extradata + pos, extradata + pos + len);
        pos += len;
    }
    if (pos >= size) return out;
    const int num_pps = extradata[pos++];
    for (int i = 0; i < num_pps && pos + 2 <= size; ++i) {
        const int len = (extradata[pos] << 8) | extradata[pos + 1];
        pos += 2;
        if (len <= 0 || pos + len > size) break;
        const uint8_t start[] = {0, 0, 0, 1};
        out.insert(out.end(), start, start + 4);
        out.insert(out.end(), extradata + pos, extradata + pos + len);
        pos += len;
    }
    return out;
}

bool Decoder::ensure_loaded(const std::string& libs_dir)
{
    static std::mutex load_mutex;
    std::lock_guard<std::mutex> lock(load_mutex);
    if (g_tried)
        return g_ok;
    g_tried = true;

    // Opt in only from the TrimUI launcher after it checks the firmware and
    // excludes the H700 libraries from LD_LIBRARY_PATH. "0" forces FFmpeg.
    const char* trimui = std::getenv("BD_CEDAR_TRIMUI");
    if (trimui && std::strcmp(trimui, "1") != 0)
        return false;
    g_trimui = trimui != nullptr;
    void* vdecoder = g_trimui ? load_global("/usr/lib/libvdecoder.so")
                              : load_bundled(libs_dir.empty() ? "." : libs_dir);
    if (!vdecoder ||
        (!g_trimui && !resolve(vdecoder, "AddVDPlugin", g_api.add_plugin)) ||
        !resolve(vdecoder, "CreateVideoDecoder", g_api.create) ||
        !resolve(vdecoder, "DestroyVideoDecoder", g_api.destroy) ||
        !resolve(vdecoder, "InitializeVideoDecoder", g_api.init) ||
        !resolve(vdecoder, "DecodeVideoStream", g_api.decode) ||
        !resolve(vdecoder, "RequestVideoStreamBuffer", g_api.request_buf) ||
        !resolve(vdecoder, "SubmitVideoStreamData", g_api.submit) ||
        !resolve(vdecoder, "RequestPicture", g_api.request_picture) ||
        !resolve(vdecoder, "ReturnPicture", g_api.return_picture))
        return g_ok = false;

    // On TrimUI the generic AddVDPlugin in libvideoengine scans /usr/lib.
    // Register only the H.264 plugin, keeping both handles mapped for life.
    if (g_trimui) {
        resolve(vdecoder, "ResetVideoDecoder", g_api.reset);
        void* h264 = load_global("/usr/lib/libawh264.so");
        if (!h264 || !resolve(h264, "CedarPluginVDInit", g_api.add_plugin))
            return false;
    }
    g_api.add_plugin();
    g_ok = true;
    return g_ok;
}

bool Decoder::available()
{
    return g_ok;
}

Decoder::Decoder() = default;

Decoder::~Decoder()
{
    close();
}

bool Decoder::open(const uint8_t* extradata, int extradata_size, int width, int height)
{
    close();
    if (!g_ok)
        return false;

    csd_ = annexb_parameter_sets(extradata, extradata_size);
    if (g_trimui && (csd_.empty() || (extradata[4] & 3) != 3))
        return false;
    handle_ = g_api.create();
    if (!handle_)
        return false;

    width_ = width;
    height_ = height;

    VideoStreamInfo info;
    std::memset(&info, 0, sizeof(info));
    info.eCodecFormat = VIDEO_CODEC_FORMAT_H264;
    info.nWidth = width;
    info.nHeight = height;
    info.nFrameRate = 30;
    info.nFrameDuration = 1000 * 1000 / 30;
    info.bIsFramePackage = g_trimui ? 1 : 0;

    VConfig config;
    std::memset(&config, 0, sizeof(config));
    config.nFrameBufferNum = 20;
    config.bDispErrorFrame = 0;

    TrimuiConfig firmware{};
    firmware.pixel_format = PIXEL_FORMAT_YV12;
    firmware.frame_buffers = 8;
    void* settings = g_trimui ? static_cast<void*>(&firmware) : static_cast<void*>(&config);
    if (g_api.init(handle_, &info, settings) != 0) {
        g_api.destroy(handle_);
        handle_ = nullptr;
        return false;
    }
    initialized_ = true;
    return true;
}

bool Decoder::reset()
{
    if (!handle_ || !g_api.reset)
        return false;
    g_api.reset(handle_);
    in_flight_ = 0;
    return true;
}

void Decoder::close()
{
    if (handle_) {
        if (initialized_ && g_api.destroy)
            g_api.destroy(handle_);
        handle_ = nullptr;
    }
    initialized_ = false;
    in_flight_ = 0;
    csd_.clear();
    avcc_scratch_.clear();
}

bool Decoder::submit(const uint8_t* data, int size, int64_t pts_us)
{
    char *buf = nullptr, *ring = nullptr;
    int first = 0, second = 0;
    if (g_api.request_buf(handle_, size, &buf, &first, &ring, &second, 0) != 0)
        return false;
    if (!buf || first < 0)
        return false;
    const int one = std::min(size, first);
    const int two = size - one;
    if (two && (two > second || !ring))
        return false;
    // A wrap is still one access unit with one PTS. Splitting it into two
    // full packets causes the firmware frame SBM to drop partial slices.
    std::memcpy(buf, data, one);
    if (two)
        std::memcpy(ring, data + one, two);

    VideoStreamDataInfo packet{};
    packet.pData = buf;
    packet.nLength = size;
    packet.bIsFirstPart = packet.bIsLastPart = 1;
    packet.bValid = g_trimui ? 1 : 0;
    packet.nPts = pts_us;
    packet.nPcr = g_trimui ? -1 : 0;
    return g_api.submit(handle_, &packet, 0) == 0;
}

int Decoder::pump(int end_of_stream, const PictureSink& sink)
{
    int emitted = 0;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const int result = g_api.decode(handle_, end_of_stream, 0, 0, 0);
        if (!g_trimui && result == VDECODE_RESULT_OK)
            continue;
        if (!g_trimui && result != VDECODE_RESULT_FRAME_DECODED &&
            result != VDECODE_RESULT_KEYFRAME_DECODED)
            return emitted;
        if (result < 0)
            return -1;
        while (VideoPicture* pic = g_api.request_picture(handle_, 0)) {
            Picture picture;
            picture.y = reinterpret_cast<const uint8_t*>(pic->pData0);
            picture.v = reinterpret_cast<const uint8_t*>(pic->pData1);
            picture.u = reinterpret_cast<const uint8_t*>(pic->pData2);
            picture.width = pic->nWidth;
            picture.height = pic->nHeight;
            picture.stride_y = pic->nLineStride;
            picture.stride_u = picture.stride_v = pic->nLineStride / 2;
            picture.top_offset = pic->nTopOffset;
            picture.left_offset = pic->nLeftOffset;
            picture.pts_us = pic->nPts;
            picture.bt709 = pic->matrix_coeffs == VIDEO_MATRIX_COEFFS_BT709;
            if (g_trimui) {
                // Firmware reports padded storage dimensions and exclusive
                // crop bounds. Do not read padding as part of the image.
                int right = pic->nRightOffset > 0 ? pic->nRightOffset : width_;
                int bottom = pic->nBottomOffset > 0 ? pic->nBottomOffset : height_;
                if (pic->ePixelFormat != PIXEL_FORMAT_YV12 || !picture.y || !picture.u ||
                    !picture.v || picture.left_offset < 0 || picture.top_offset < 0 ||
                    right > pic->nWidth || right > pic->nLineStride || bottom > pic->nHeight ||
                    right <= picture.left_offset || bottom <= picture.top_offset ||
                    ((right | bottom | picture.left_offset | picture.top_offset | pic->nLineStride) & 1)) {
                    g_api.return_picture(handle_, pic);
                    return -1;
                }
                picture.width = right - picture.left_offset;
                picture.height = bottom - picture.top_offset;
                picture.full_range = pic->video_full_range_flag == VIDEO_FULL_RANGE_FULL;
                picture.auto_matrix = !picture.bt709 &&
                    pic->matrix_coeffs != VIDEO_MATRIX_COEFFS_BT601_625_0 &&
                    pic->matrix_coeffs != VIDEO_MATRIX_COEFFS_BT601_625_1;
            }
            sink(picture);
            ++emitted;
            if (in_flight_ > 0)
                --in_flight_;
            g_api.return_picture(handle_, pic);
            if (!g_trimui)
                break;
        }
        if (result != VDECODE_RESULT_OK && result != VDECODE_RESULT_FRAME_DECODED &&
            result != VDECODE_RESULT_KEYFRAME_DECODED && result != VDECODE_RESULT_CONTINUE)
            return emitted;
    }
    return -1;
}

bool Decoder::feed_avcc(const uint8_t* data, int size, int64_t pts_us, const PictureSink& sink)
{
    if (!handle_ || !data || size < 4)
        return false;

    // AVCC -> Annex-B, prepending SPS/PPS ahead of any IDR NAL unit.
    avcc_scratch_.clear();
    if (g_trimui)
        avcc_scratch_.insert(avcc_scratch_.end(), {0, 0, 0, 1, 9, 0xf0});
    bool added_csd = false;
    for (int pos = 0; pos < size;) {
        if (size - pos < 4)
            return false;
        const uint32_t len = (uint32_t(data[pos]) << 24) | (data[pos + 1] << 16) |
                             (data[pos + 2] << 8) | data[pos + 3];
        pos += 4;
        if (!len || len > static_cast<uint32_t>(size - pos))
            return false;
        const int type = data[pos] & 0x1f;
        if (type == 5 && !added_csd) {
            avcc_scratch_.insert(avcc_scratch_.end(), csd_.begin(), csd_.end());
            added_csd = true;
        }
        if (!g_trimui || type != 9) {
            avcc_scratch_.insert(avcc_scratch_.end(), {0, 0, 0, 1});
            avcc_scratch_.insert(avcc_scratch_.end(), data + pos, data + pos + len);
        }
        pos += len;
    }
    if (!submit(avcc_scratch_.data(), static_cast<int>(avcc_scratch_.size()), pts_us))
        return false;
    // TrimUI's frame SBM parses asynchronously. NO_BITSTREAM can mean the
    // previous access unit is still being parsed. Bound the backlog without
    // spinning or starving the parser, allowing room for reordered B frames.
    ++in_flight_;
    for (int retry = 0; retry < 100; ++retry) {
        if (pump(0, sink) < 0)
            return false;
        if (!g_trimui || in_flight_ < 10)
            return true;
        usleep(1000);
    }
    return false;
}

void Decoder::flush(const PictureSink& sink)
{
    if (!handle_)
        return;
    if (g_trimui) {
        // Allow the SBM to finish the last access units before signalling EOS.
        for (int i = 0; i < 20 && in_flight_ > 0; ++i) {
            if (pump(0, sink) < 0)
                return;
            usleep(1000);
        }
        for (int i = 0; i < 50 && in_flight_ > 0; ++i) {
            const int n = pump(1, sink);
            if (n < 0)
                return;
            if (!n)
                usleep(1000);
        }
        return;
    }
    // DecodeVideoStream(1) returns one picture per call until the decoder is
    // dry; bound the loop so a stuck driver cannot hang shutdown.
    for (int i = 0; i < 600; ++i) {
        if (pump(1, sink) <= 0)
            break;
    }
}

}  // namespace cedar
