// Standalone ARM64 test. Pass two MP4s with video at index 0 and AAC at
// index 1. The second file must also have another audio track.
// From the repository root in the ARM64 dev container (FFmpeg 4.2):
// g++ -std=gnu++2a -O1 -ffunction-sections -fdata-sections -Wl,--gc-sections
//   -Iplatform/common -Ithunks/ndk -Ithunks/ndk/cedar_include -Ijavastubs
//   -Iloader -Ithunks -Ilibjnivm/include -Itomlplusplus/include -I/usr/include/SDL2
//   tools/tests/test_media_audio_poll.cpp thunks/ndk/ffmpeg_optional.cpp
//   thunks/ndk/cedar_decoder.cpp -ldl -pthread -o /tmp/testpoll
// /tmp/testpoll single.mp4 multiple.mp4
// Repeat with -DBD_IMMEDIATE_MULTITRACK_AAC for the H700 build.
#include "../../thunks/ndk/media.cpp"
#include <cassert>

static void check(const char* path, const char* trimui, bool immediate)
{
    if (trimui)
        setenv("BD_CEDAR_TRIMUI", trimui, 1);
    else
        unsetenv("BD_CEDAR_TRIMUI");
    auto* extractor = AMediaExtractor_new();
    assert(extractor && AMediaExtractor_setDataSource(extractor, path) == 0);
    auto* format = AMediaExtractor_getTrackFormat(extractor, 1);
    auto* codec = AMediaCodec_createDecoderByType("audio/mp4a-latm");
    assert(format && codec);
    assert(AMediaCodec_configure(codec, format, nullptr, nullptr, 0) == 0);
    AMediaFormat_delete(format);
    AMediaExtractor_delete(extractor);
    assert(AMediaCodec_start(codec) == 0);
    AMediaCodecBufferInfo info{};
    auto poll = [&](int64_t us) { return AMediaCodec_dequeueOutputBuffer(codec, &info, us); };
    assert(poll(0) == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED);
    // Check the actual backoff counter instead of timing a scheduler wakeup.
    for (int i = 1; i <= POLL_BACKOFF_AFTER; ++i) {
        assert(poll(0) == AMEDIACODEC_INFO_TRY_AGAIN_LATER);
        assert(codec->output_empty_polls == (immediate ? 0 : i));
    }
    const auto before = monotonic_us();
    assert(poll(5000) == AMEDIACODEC_INFO_TRY_AGAIN_LATER);
    assert(monotonic_us() - before >= 5000);
    codec->push_eos(123456);
    assert(poll(0) >= 0);
    assert(info.presentationTimeUs == 123456);
    assert(info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
    assert(AMediaCodec_flush(codec) == 0);
    assert(poll(0) == AMEDIACODEC_INFO_TRY_AGAIN_LATER);
    assert(codec->output_empty_polls == (immediate ? 0 : 1));
    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
}

int main(int argc, char** argv)
{
    assert(argc == 3);
    check(argv[1], nullptr, false);
    check(argv[1], "1", false);
#ifdef BD_IMMEDIATE_MULTITRACK_AAC
    check(argv[2], nullptr, true);
#else
    check(argv[2], nullptr, false);
#endif
    check(argv[2], "0", false);
    check(argv[2], "1", true);
}
