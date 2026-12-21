// Standalone ARM64 regression test. Compile this file alone with -ldl -pthread
// and -Ithunks/ndk/cedar_include. Inject the API in this translation unit only.
#include "../../thunks/ndk/cedar_decoder.cpp"
#include <cassert>

namespace {
char head[3], tail[64], planes[3];
VideoPicture pic{};
int submitted, returned, resets;
bool ready, short_ring;

void exercise(bool trimui)
{
    using namespace cedar;
    g_ok = true;
    g_trimui = trimui;
    g_api = {};
    g_api.create = []() -> VideoDecoder* { static VideoDecoder decoder; return &decoder; };
    g_api.destroy = [](VideoDecoder*) {};
    g_api.init = [](VideoDecoder*, VideoStreamInfo* stream, void* cfg) {
        assert(stream->eCodecFormat == 0x115 && stream->bIsFramePackage == g_trimui);
        if (g_trimui) {
            auto* config = static_cast<TrimuiConfig*>(cfg);
            assert(config->pixel_format == 4 && config->frame_buffers == 8 && !config->memops);
        } else {
            assert(static_cast<VConfig*>(cfg)->nFrameBufferNum == 20);
        }
        return 0;
    };
    if (trimui)
        g_api.reset = [](VideoDecoder*) { ++resets; };
    g_api.request_buf = [](VideoDecoder*, int, char** a, int* n, char** b, int* m, int) {
        *a = head; *n = sizeof(head); *b = tail; *m = short_ring ? 1 : sizeof(tail);
        return 0;
    };
    g_api.submit = [](VideoDecoder*, VideoStreamDataInfo* packet, int) {
        assert(packet->pData == head && packet->nPts == 1234567);
        assert(packet->bIsFirstPart && packet->bIsLastPart && packet->bValid == g_trimui);
        std::vector<uint8_t> actual(head, head + sizeof(head));
        actual.insert(actual.end(), tail, tail + packet->nLength - sizeof(head));
        std::vector<uint8_t> expected{0,0,0,1,0x67, 0,0,0,1,0x68, 0,0,0,1,0x65,7};
        if (g_trimui)
            expected.insert(expected.begin(), {0,0,0,1,9,0xf0});
        assert(expected == actual);
        ++submitted;
        ready = true;
        return 0;
    };
    g_api.decode = [](VideoDecoder*, int, int, int, int64_t) -> int {
        return ready ? VDECODE_RESULT_FRAME_DECODED : VDECODE_RESULT_NO_BITSTREAM;
    };
    g_api.request_picture = [](VideoDecoder*, int) -> VideoPicture* {
        if (!ready) return nullptr;
        ready = false;
        pic.nWidth = pic.nLineStride = 1296;
        pic.nHeight = 736;
        pic.nRightOffset = 1280;
        pic.nBottomOffset = 720;
        pic.ePixelFormat = PIXEL_FORMAT_YV12;
        pic.matrix_coeffs = VIDEO_MATRIX_COEFFS_BT709;
        pic.video_full_range_flag = VIDEO_FULL_RANGE_FULL;
        pic.nPts = 1234567;
        pic.pData0 = planes; pic.pData1 = planes + 1; pic.pData2 = planes + 2;
        return &pic;
    };
    g_api.return_picture = [](VideoDecoder*, VideoPicture*) { ++returned; return 0; };

    Decoder decoder;
    const uint8_t csd[]{1,100,0,31,255,225,0,1,0x67,1,0,1,0x68};
    const uint8_t packet[]{0,0,0,2,0x65,7};
    int seen = 0;
    const auto sink = [&](const Picture& p) {
        assert(p.pts_us == 1234567 && p.bt709 && p.full_range == trimui);
        assert(p.u == p.y + 2 && p.v == p.y + 1 && p.stride_u == 648);
        assert(p.width == (trimui ? 1280 : 1296) && p.height == (trimui ? 720 : 736));
        ++seen;
    };
    assert(decoder.open(csd, sizeof(csd), 1280, 720));
    assert(!decoder.feed_avcc(packet, sizeof(packet)-1, 1234567, sink));
    short_ring = true;
    assert(!decoder.feed_avcc(packet, sizeof(packet), 1234567, sink));
    short_ring = false;
    assert(decoder.feed_avcc(packet, sizeof(packet), 1234567, sink));
    assert(decoder.reset() == trimui);
    decoder.flush(sink);
    assert(seen == 1);
}
}

int main()
{
    setenv("BD_CEDAR_TRIMUI", "0", 1);
    assert(!cedar::Decoder::ensure_loaded("/usr/lib"));
    exercise(false);
    exercise(true);
    assert(submitted == 2 && returned == 2 && resets == 1);
}
