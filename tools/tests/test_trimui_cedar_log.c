// Standalone TrimUI 1.0.6 test. Run in a separate process with and without
// the filter. No video, audio or allocated ION buffers are required.
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int log_printf(const char *format, ...) __asm__("printf");

int main(int argc, char **argv)
{
    assert(argc == 1 || argc == 2);
    // Pass /usr/lib/libvdecoder.so to exercise the indirect /usr/lib64 path.
    void *base = dlopen(argc == 2 ? argv[1] : "/usr/lib/libcdc_base.so",
                        RTLD_NOW | RTLD_GLOBAL);
    assert(base);
    int (*legacy)(int) = dlsym(base, "CdcIonIsLegacy");
    int (*release)(int, int) = dlsym(base, "CdcIonFree");
    assert(legacy && release);
    int fd = open("/dev/ion", O_RDWR | O_CLOEXEC);
    assert(fd >= 0);

    puts("BEGIN probes");
    for (int i = 0; i < 39; ++i) {
        assert(legacy(fd) == 1);
        assert(errno == EINVAL);
    }
    puts("END probes");
    // Same format, same errno and same printf site, different caller.
    assert(release(fd, 0) == -EINVAL);
    // Same probe call site, different failure.
    assert(legacy(-1) == 1);
    assert(errno == EBADF);
    close(fd);
    errno = ENOENT;
    assert(log_printf("decoder error %d (%s)\n", 42, "test") == 24);
    assert(errno == ENOENT);
    puts("END control");
    return 0;
}
