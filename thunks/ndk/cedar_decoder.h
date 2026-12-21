// cedar_decoder.h - Allwinner CedarC (VPU) H.264 decoder for H700 and TrimUI.
//
// The loader must not link against libcedarc: the libraries are shipped next to
// the executable in `libs/` and are only present on the handheld. Everything is
// therefore resolved with dlopen/dlsym at runtime; when the libraries are
// missing, available() stays false and the caller uses FFmpeg.
//
// The CedarC API is a pull model: the decoder owns a ring buffer that we fill
// with Annex-B data (RequestVideoStreamBuffer / SubmitVideoStreamData), we pump
// DecodeVideoStream, and every decoded picture is handed back through a sink so
// the caller can pack it into I420 without this file knowing about the bridge.

#ifndef BD_CEDAR_DECODER_H
#define BD_CEDAR_DECODER_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace cedar {

struct Picture {
    const uint8_t* y{};
    const uint8_t* u{};   // CedarC YV12: pData2 is U, pData1 is V.
    const uint8_t* v{};
    int width{};
    int height{};
    int stride_y{};
    int stride_u{};
    int stride_v{};
    int top_offset{};
    int left_offset{};
    int64_t pts_us{};
    bool bt709{};
    bool auto_matrix{};
    bool full_range{};
};

using PictureSink = std::function<void(const Picture&)>;

class Decoder {
public:
    // Resolves the library set. `libs_dir` is the directory holding
    // libvdecoder.so and the libaw*.so plugins. Returns false once and then
    // remembers the failure so the port does not retry on every video.
    static bool ensure_loaded(const std::string& libs_dir);
    static bool available();

    Decoder();
    ~Decoder();
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    // `extradata` is the H.264 AVCDecoderConfigurationRecord (avcC) from the
    // container. It supplies SPS/PPS, which are injected ahead of every IDR.
    bool open(const uint8_t* extradata, int extradata_size, int width, int height);
    // Discard queued frames after a seek. False asks the caller to reopen.
    bool reset();
    void close();
    bool is_open() const { return handle_ != nullptr; }

    // One compressed access unit in AVCC form (4-byte big-endian NAL lengths).
    bool feed_avcc(const uint8_t* data, int size, int64_t pts_us, const PictureSink& sink);

    // End of stream: drains everything the decoder still holds.
    void flush(const PictureSink& sink);

private:
    int pump(int end_of_stream, const PictureSink& sink);
    bool submit(const uint8_t* data, int size, int64_t pts_us);

    void** handle_{};          // libcedarc's VideoDecoder is a void**
    std::vector<uint8_t> csd_; // Annex-B SPS/PPS
    std::vector<uint8_t> avcc_scratch_;
    bool initialized_{};
    int in_flight_{};
    int width_{};
    int height_{};
};

// Parses libcedarc's vdecoder.h ABI out of an avcC record. Exposed for tests.
std::vector<uint8_t> annexb_parameter_sets(const uint8_t* extradata, int size);

}  // namespace cedar

#endif  // BD_CEDAR_DECODER_H
