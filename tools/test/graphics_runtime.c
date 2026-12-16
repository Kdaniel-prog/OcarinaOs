/* Exercise the installed live runtime with unmodified Linux fbdev and dynamic loader headers. */
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int check_framebuffer(void) {
    struct fb_fix_screeninfo fixed = {0};
    struct fb_var_screeninfo mode = {0};
    int descriptor = open("/dev/fb0", O_RDONLY);
    if (descriptor < 0) return 0;
    int valid = ioctl(descriptor, FBIOGET_FSCREENINFO, &fixed) == 0 &&
                ioctl(descriptor, FBIOGET_VSCREENINFO, &mode) == 0 &&
                mode.xres && mode.yres && mode.bits_per_pixel == 32 &&
                mode.red.offset == 16 && mode.green.offset == 8 && mode.blue.offset == 0 &&
                fixed.visual == FB_VISUAL_TRUECOLOR && fixed.line_length >= mode.xres * 4 &&
                fixed.smem_len == (unsigned long)fixed.line_length * mode.yres;
    close(descriptor);
    return valid;
}

int main(void) {
    const char *drivers[] = { "radeon", "nouveau", "intel", "intel_hasvk" };
    if (!check_framebuffer()) return 1;
    puts("[graphics] Linux framebuffer geometry and pitch passed");
    for (unsigned index = 0; index < sizeof(drivers) / sizeof(drivers[0]); index++) {
        char library[64];
        snprintf(library, sizeof(library), "libvulkan_%s.so", drivers[index]);
        void *module = dlopen(library, RTLD_NOW | RTLD_LOCAL);
        if (!module || !dlsym(module, "vk_icdGetInstanceProcAddr")) {
            printf("[graphics] cannot load %s: %s\n", library, dlerror());
            return 1;
        }
        printf("[graphics] loaded %s\n", library);
        dlclose(module);
    }
    return 0;
}
