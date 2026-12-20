/* kernel/driver_compatibility/linux/device/backlight_self_test.c — boot self-test: Linux's backlight class serves /sys/class/backlight through the bridge's attribute files. */
#include <linux/backlight.h>
#include <linux/err.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include "driver_compatibility/linux/internal.h"

#define PANEL_NAME             "self_test_panel"
#define PANEL_DIRECTORY        "/sys/class/backlight/" PANEL_NAME "/"
#define PANEL_MAXIMUM          255
#define PANEL_START_BRIGHTNESS 100
#define ATTRIBUTE_TEXT_LENGTH  16

static int panel_level;   // what the simulated panel shows

static int panel_update_status(struct backlight_device *backlight)
{
    panel_level = backlight_get_brightness(backlight);
    return 0;
}

static int panel_get_brightness(struct backlight_device *backlight)
{
    (void)backlight;
    return panel_level;
}

static const struct backlight_ops panel_operations = {
    .update_status = panel_update_status, .get_brightness = panel_get_brightness,
};

static bool attribute_reads(const char *name, const char *expected)
{
    char path[sizeof(PANEL_DIRECTORY) + ATTRIBUTE_TEXT_LENGTH + 2];
    char text[ATTRIBUTE_TEXT_LENGTH] = { 0 };
    snprintf(path, sizeof(path), PANEL_DIRECTORY "%s", name);
    return linux_compatibility_sysfs_read(path, text, sizeof(text) - 1) > 0 && !strcmp(text, expected);
}

static bool brightness_written(const char *text)
{
    return linux_compatibility_sysfs_write(PANEL_DIRECTORY "brightness", text, strlen(text)) == (long)strlen(text);
}

bool linux_compatibility_backlight_self_test(void)
{
    const struct backlight_properties properties = {
        .type = BACKLIGHT_PLATFORM, .max_brightness = PANEL_MAXIMUM, .brightness = PANEL_START_BRIGHTNESS,
    };
    panel_level = PANEL_START_BRIGHTNESS;
    struct backlight_device *backlight = backlight_device_register(PANEL_NAME, NULL, NULL, &panel_operations, &properties);
    if (IS_ERR(backlight))
        return false;
    bool passed = attribute_reads("max_brightness", "255\n") && attribute_reads("type", "platform\n")
               && attribute_reads("brightness", "100\n") && brightness_written("42\n") && panel_level == 42
               && attribute_reads("actual_brightness", "42\n") && !brightness_written("256\n") && panel_level == 42;
    struct backlight_device *found = backlight_device_get_by_name(PANEL_NAME);
    if (found)
        put_device(&found->dev);   // the lookup's reference
    backlight_device_unregister(backlight);
    return passed && found == backlight && linux_compatibility_sysfs_read(PANEL_DIRECTORY "type", (char[1]){ 0 }, 1) == -ENOENT;
}
