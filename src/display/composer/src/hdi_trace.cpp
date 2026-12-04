/*
 * Bring-up trace of the display composer VDI: display_composer_vdi_impl.cpp logs every HDI call with
 * DeconTrace() (the name comes from the star2lte DECON backend). Here it goes to the kernel log, which
 * hmos-preinit keeps on the CACHE partition.  License: Apache-2.0
 */
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace OHOS {
namespace HDI {
namespace DISPLAY {
/* same namespace as the declaration in display_composer_vdi_impl.cpp */
void DeconTrace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void DeconTrace(const char *fmt, ...)
{
    static int kfd = -2;
    if (kfd == -2) {
        kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    if (kfd < 0) {
        return;
    }
    char msg[256];
    int n = snprintf(msg, sizeof(msg), "<6>composer: ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg + n, sizeof(msg) - n, fmt, ap);
    va_end(ap);
    (void)write(kfd, msg, strnlen(msg, sizeof(msg)));
}
} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
