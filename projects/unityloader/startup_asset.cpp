#include <cstdint>
#include <climits>
#include <cstring>
#include <dlfcn.h>
#include <sha256.h>
#include <vector>
extern "C" {
#include <libavutil/aes_ctr.h>
}
#include "startup_asset.h"
#include "startup_video.h"
#include "logging.h"

asm(".pushsection .rodata\n"
    ".global bd_movie_start, bd_movie_end\n"
    ".hidden bd_movie_start, bd_movie_end\n"
    "bd_movie_start:\n"
    ".incbin \"" BD_STARTUP_ASSET "\"\n"
    "bd_movie_end:\n"
    ".popsection\n");
extern "C" const uint8_t bd_movie_start[], bd_movie_end[];

// Called after ensure_loaded(). Keep these optional symbols local to the
// bundled movie so a minimal libavutil still works for ordinary game media.
bool bd_load_startup_movie(std::vector<uint8_t>& data) {
    const auto size = reinterpret_cast<uintptr_t>(bd_movie_end) -
                      reinterpret_cast<uintptr_t>(bd_movie_start);
    if (size <= AES_CTR_IV_SIZE || size > INT_MAX) return false;
    static_assert(sizeof(kStartupKey) == AES_CTR_KEY_SIZE);
#define RESOLVE(name) auto name = reinterpret_cast<decltype(&::name)>(dlsym(RTLD_DEFAULT, #name))
    RESOLVE(av_aes_ctr_alloc);
    RESOLVE(av_aes_ctr_init);
    RESOLVE(av_aes_ctr_set_iv);
    RESOLVE(av_aes_ctr_crypt);
    RESOLVE(av_aes_ctr_free);
#undef RESOLVE
    if (!av_aes_ctr_alloc || !av_aes_ctr_init || !av_aes_ctr_set_iv ||
        !av_aes_ctr_crypt || !av_aes_ctr_free) {
        BD_LOG("SPLASH", "libavutil AES-CTR unavailable");
        return false;
    }
    data.resize(size - AES_CTR_IV_SIZE);
    std::unique_ptr<AVAESCTR, decltype(av_aes_ctr_free)> aes(av_aes_ctr_alloc(), av_aes_ctr_free);
    if (!aes || av_aes_ctr_init(aes.get(), kStartupKey) < 0) return false;
    av_aes_ctr_set_iv(aes.get(), bd_movie_start);
    av_aes_ctr_crypt(aes.get(), data.data(), bd_movie_start + AES_CTR_IV_SIZE, data.size());
    char digest[65];
    if (!SHA256Data(data.data(), data.size(), digest) || std::strcmp(digest, kStartupDigest)) {
        BD_LOG("SPLASH", "embedded movie checksum mismatch");
        return false;
    }
    return true;
}
