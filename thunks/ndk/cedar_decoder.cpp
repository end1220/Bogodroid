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
#include <cstring>
#include <dirent.h>

#include "cedar_include/vdecoder.h"

namespace cedar {
namespace {

struct Api {
    void (*add_plugin)() = nullptr;
    VideoDecoder* (*create)() = nullptr;
    void (*destroy)(VideoDecoder*) = nullptr;
    int (*init)(VideoDecoder*, VideoStreamInfo*, VConfig*) = nullptr;
    int (*decode)(VideoDecoder*, int, int, int, int64_t) = nullptr;
    int (*request_buf)(VideoDecoder*, int, char**, int*, char**, int*, int) = nullptr;
    int (*submit)(VideoDecoder*, VideoStreamDataInfo*, int) = nullptr;
    VideoPicture* (*request_picture)(VideoDecoder*, int) = nullptr;
    int (*return_picture)(VideoDecoder*, VideoPicture*) = nullptr;
};

Api g_api;
bool g_tried = false;
bool g_ok = false;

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
    if (g_tried)
        return g_ok;
    g_tried = true;

    const std::string dir = libs_dir.empty() ? std::string(".") : libs_dir;
    // The DT_NEEDED chains inside libcedarc are resolved by soname through the
    // process search path, not through the directory of the file being opened,
    // so every library has to be mapped first: libVE needs libcwrapper,
    // libMemAdapter needs libVE, libvdecoder needs libvideoengine, and so on.
    // Load the whole directory in passes until no further library resolves;
    // this removes any dependency on the order in the directory listing and on
    // the launcher exporting LD_LIBRARY_PATH.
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
    if (!vdecoder)
        return g_ok = false;

    if (!resolve(vdecoder, "AddVDPlugin", g_api.add_plugin) ||
        !resolve(vdecoder, "CreateVideoDecoder", g_api.create) ||
        !resolve(vdecoder, "DestroyVideoDecoder", g_api.destroy) ||
        !resolve(vdecoder, "InitializeVideoDecoder", g_api.init) ||
        !resolve(vdecoder, "DecodeVideoStream", g_api.decode) ||
        !resolve(vdecoder, "RequestVideoStreamBuffer", g_api.request_buf) ||
        !resolve(vdecoder, "SubmitVideoStreamData", g_api.submit) ||
        !resolve(vdecoder, "RequestPicture", g_api.request_picture) ||
        !resolve(vdecoder, "ReturnPicture", g_api.return_picture))
        return g_ok = false;

    // Registers every libaw*.so found next to libvdecoder.so.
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

    handle_ = g_api.create();
    if (!handle_)
        return false;

    csd_ = annexb_parameter_sets(extradata, extradata_size);
    width_ = width;
    height_ = height;

    VideoStreamInfo info;
    std::memset(&info, 0, sizeof(info));
    info.eCodecFormat = VIDEO_CODEC_FORMAT_H264;
    info.nWidth = width;
    info.nHeight = height;
    info.nFrameRate = 30;
    info.nFrameDuration = 1000 * 1000 / 30;
    info.bIsFramePackage = 0;

    VConfig config;
    std::memset(&config, 0, sizeof(config));
    config.nFrameBufferNum = 20;
    config.bDispErrorFrame = 0;

    if (g_api.init(handle_, &info, &config) != 0) {
        g_api.destroy(handle_);
        handle_ = nullptr;
        return false;
    }
    initialized_ = true;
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
    csd_.clear();
    avcc_scratch_.clear();
}

void Decoder::submit(const uint8_t* data, int size, int64_t pts_us)
{
    int offset = 0;
    while (offset < size) {
        char* buf = nullptr;
        char* ring = nullptr;
        int buf_size = 0;
        int ring_size = 0;
        const int want = size - offset;
        if (g_api.request_buf(handle_, want, &buf, &buf_size, &ring, &ring_size, 0) != 0)
            return;
        const int take = std::min(want, buf_size);
        if (take <= 0)
            return;
        std::memcpy(buf, data + offset, static_cast<size_t>(take));

        VideoStreamDataInfo packet;
        std::memset(&packet, 0, sizeof(packet));
        packet.pData = buf;
        packet.nLength = take;
        packet.bIsFirstPart = 1;
        packet.bIsLastPart = 1;
        packet.nPts = pts_us;
        if (g_api.submit(handle_, &packet, 0) != 0)
            return;
        offset += take;
    }
}

int Decoder::pump(int end_of_stream, const PictureSink& sink)
{
    int emitted = 0;
    for (;;) {
        const int result = g_api.decode(handle_, end_of_stream, 0, 0, 0);
        if (result == VDECODE_RESULT_FRAME_DECODED ||
            result == VDECODE_RESULT_KEYFRAME_DECODED) {
            VideoPicture* pic = g_api.request_picture(handle_, 0);
            if (!pic)
                continue;
            Picture picture;
            picture.y = reinterpret_cast<const uint8_t*>(pic->pData0);
            picture.v = reinterpret_cast<const uint8_t*>(pic->pData1);
            picture.u = reinterpret_cast<const uint8_t*>(pic->pData2);
            picture.width = pic->nWidth;
            picture.height = pic->nHeight;
            picture.stride_y = pic->nLineStride;
            picture.stride_u = pic->nLineStride / 2;
            picture.stride_v = pic->nLineStride / 2;
            picture.top_offset = pic->nTopOffset;
            picture.left_offset = pic->nLeftOffset;
            picture.pts_us = pic->nPts;
            picture.bt709 = pic->matrix_coeffs == VIDEO_MATRIX_COEFFS_BT709;
            sink(picture);
            ++emitted;
            g_api.return_picture(handle_, pic);
            continue;
        }
        if (result == VDECODE_RESULT_OK)
            continue;
        break;
    }
    return emitted;
}

bool Decoder::feed_avcc(const uint8_t* data, int size, int64_t pts_us, const PictureSink& sink)
{
    if (!handle_ || !data || size < 4)
        return false;

    // AVCC -> Annex-B, prepending SPS/PPS ahead of any IDR NAL unit.
    avcc_scratch_.clear();
    bool has_idr = false;
    for (int pos = 0; pos + 4 <= size;) {
        const int len = (data[pos] << 24) | (data[pos + 1] << 16) |
                        (data[pos + 2] << 8) | data[pos + 3];
        pos += 4;
        if (len <= 0 || pos + len > size)
            break;
        const int nal_type = data[pos] & 0x1f;
        if (nal_type == 5)
            has_idr = true;
        pos += len;
    }
    if (has_idr && !csd_.empty())
        avcc_scratch_.insert(avcc_scratch_.end(), csd_.begin(), csd_.end());

    for (int pos = 0; pos + 4 <= size;) {
        const int len = (data[pos] << 24) | (data[pos + 1] << 16) |
                        (data[pos + 2] << 8) | data[pos + 3];
        pos += 4;
        if (len <= 0 || pos + len > size)
            break;
        const uint8_t start[] = {0, 0, 0, 1};
        avcc_scratch_.insert(avcc_scratch_.end(), start, start + 4);
        avcc_scratch_.insert(avcc_scratch_.end(), data + pos, data + pos + len);
        pos += len;
    }
    if (avcc_scratch_.empty())
        return false;

    submit(avcc_scratch_.data(), static_cast<int>(avcc_scratch_.size()), pts_us);
    pump(0, sink);
    return true;
}

void Decoder::flush(const PictureSink& sink)
{
    if (!handle_)
        return;
    // DecodeVideoStream(1) returns one picture per call until the decoder is
    // dry; bound the loop so a stuck driver cannot hang shutdown.
    for (int i = 0; i < 600; ++i) {
        if (pump(1, sink) == 0)
            break;
    }
}

}  // namespace cedar
