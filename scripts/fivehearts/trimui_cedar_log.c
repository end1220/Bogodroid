// Optional, per-process TrimUI 1.0.6 log filter. See docs/FIVEHEARTS.md §11.
// The launcher must check the exact libcdc_base.so SHA-256 before loading.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if !defined(__aarch64__) || !defined(__LP64__)
#error This filter is specific to the TrimUI AArch64 firmware.
#endif

static const char ion_format[] =
    "%s: %s <%s:%u>: \033[40;31mfree ion_handle err, ret %d errno:%d\033[0m\n";
static const char probe_line[] =
    "ERROR  : cedarc <CdcIonFree:265>: \033[40;31mfree ion_handle err, ret -1 errno:22\033[0m\n";

static int is_probe(const char *format, va_list args, void *pc, const void *frame)
{
    if (strcmp(format, ion_format) != 0)
        return 0;

    // Only inspect the caller's frame at the known CdcIonFree printf site.
    // The same site also logs failures of real (non-probe) frees.
    Dl_info info;
    // dlopen by path uses /usr/lib, but libvdecoder's dependency resolves
    // via /usr/lib64. The launcher verifies that these are the same file.
    if (!dladdr(pc, &info) || !info.dli_fname ||
        (strcmp(info.dli_fname, "/usr/lib/libcdc_base.so") != 0 &&
         strcmp(info.dli_fname, "/usr/lib64/libcdc_base.so") != 0))
        return 0;
    const uintptr_t base = (uintptr_t)info.dli_fbase;
    if ((uintptr_t)pc != base + 0x3dd0 || (uintptr_t)format != base + 0x9240)
        return 0;

    // AAPCS64 frame record: previous FP, saved LR. The verified firmware
    // saves both in CdcIonFree. Only CdcIonIsLegacy calls it at 0x3dec,
    // with handle 0. No unwind tables are available for this library.
    uintptr_t caller, lr;
    memcpy(&caller, frame, sizeof(caller));
    if (caller <= (uintptr_t)frame || caller - (uintptr_t)frame > 4096 || (caller & 15))
        return 0;
    memcpy(&lr, (const void *)(caller + sizeof(uintptr_t)), sizeof(lr));
    if (lr != base + 0x3df0)
        return 0;

    char line[sizeof(probe_line)];
    va_list copy;
    va_copy(copy, args);
    int length = vsnprintf(line, sizeof(line), format, copy);
    va_end(copy);
    return length == (int)sizeof(probe_line) - 1 &&
           memcmp(line, probe_line, sizeof(probe_line)) == 0;
}

// Keep libc's fortified inline printf declaration separate.
int cedar_log_printf(const char *format, ...) __asm__("printf");
int cedar_log_printf(const char *format, ...)
{
    const int saved_errno = errno;
    va_list args;
    va_start(args, format);
    int skip = is_probe(format, args, __builtin_return_address(0),
                        __builtin_frame_address(0));
    errno = saved_errno;
    int result = skip ? (int)sizeof(probe_line) - 1 : vfprintf(stdout, format, args);
    va_end(args);
    return result;
}
