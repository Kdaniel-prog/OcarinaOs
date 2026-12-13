/* DRM thread stress on 4 CPUs (glibc -static, make test step 10): its own boot, so the scheduler timings stay undisturbed. */
#include <fcntl.h>
#include "drm_thread_stress.h"

#define DRM_STRESS_ROUNDS 100

int main(void) {
    int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (card < 0) {
        printf("OCARINA-DRM-STRESS-FAIL no /dev/dri/card0\n");
        return 1;
    }
    int failures = drm_thread_stress(card, DRM_STRESS_ROUNDS);
    close(card);
    printf("OCARINA-DRM-STRESS-%s %d threads, %d rounds, %d failed checks\n", failures ? "FAIL" : "OK",
           DRM_STRESS_THREADS, DRM_STRESS_ROUNDS, failures);
    fflush(stdout);
    return failures != 0;
}
