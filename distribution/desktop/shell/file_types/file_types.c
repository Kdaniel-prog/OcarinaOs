/* distribution/desktop/shell/file_types/file_types.c — extensions sorted for bsearch, each with its icon and type name. */
#include "file_types.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define EXTENSION_CAPACITY 16

typedef struct {
    const char *extension;
    file_type_t type;
} extension_type_t;

#define TEXT_ICON     "ic_fluent_document_text_48_color"
#define IMAGE_ICON    "ic_fluent_image_48_color"
#define VIDEO_ICON    "ic_fluent_video_48_color"
#define AUDIO_ICON    "ic_fluent_headphones_48_color"
#define PACKAGE_ICON  "ic_fluent_box_24_regular"
#define WINDOWS_ICON  "ic_fluent_arrow_square_down_32_color"
#define DOCUMENT_ICON "ic_fluent_document_48_color"

/* Sorted by extension: bsearch needs the order. */
static const extension_type_t extensions[] = {
    { "7z",   { PACKAGE_ICON, "7-Zip archive" } },
    { "avi",  { VIDEO_ICON, "AVI video" } },
    { "bmp",  { IMAGE_ICON, "Bitmap image" } },
    { "conf", { TEXT_ICON, "Settings file" } },
    { "deb",  { PACKAGE_ICON, "Debian package" } },
    { "desktop", { DOCUMENT_ICON, "Program shortcut" } },
    { "exe",  { WINDOWS_ICON, "Windows program" } },
    { "flac", { AUDIO_ICON, "FLAC audio" } },
    { "gif",  { IMAGE_ICON, "GIF image" } },
    { "gz",   { PACKAGE_ICON, "Gzip archive" } },
    { "jpeg", { IMAGE_ICON, "JPEG image" } },
    { "jpg",  { IMAGE_ICON, "JPEG image" } },
    { "log",  { TEXT_ICON, "Log file" } },
    { "m4a",  { AUDIO_ICON, "MPEG-4 audio" } },
    { "md",   { TEXT_ICON, "Markdown" } },
    { "mkv",  { VIDEO_ICON, "Matroska video" } },
    { "mov",  { VIDEO_ICON, "QuickTime video" } },
    { "mp3",  { AUDIO_ICON, "MP3 audio" } },
    { "mp4",  { VIDEO_ICON, "MPEG-4 video" } },
    { "msi",  { WINDOWS_ICON, "Windows installer" } },
    { "ogg",  { AUDIO_ICON, "Ogg audio" } },
    { "pdf",  { DOCUMENT_ICON, "PDF document" } },
    { "png",  { IMAGE_ICON, "PNG image" } },
    { "rpm",  { PACKAGE_ICON, "RPM package" } },
    { "svg",  { IMAGE_ICON, "SVG image" } },
    { "tar",  { PACKAGE_ICON, "Tar archive" } },
    { "txt",  { TEXT_ICON, "Text" } },
    { "wav",  { AUDIO_ICON, "WAV audio" } },
    { "webm", { VIDEO_ICON, "WebM video" } },
    { "webp", { IMAGE_ICON, "WebP image" } },
    { "xz",   { PACKAGE_ICON, "XZ archive" } },
    { "zip",  { PACKAGE_ICON, "ZIP archive" } },
};

static int extension_order(const void *key, const void *entry) {
    return strcmp(key, ((const extension_type_t *)entry)->extension);
}

file_type_t file_type_of(const char *file_name, int is_directory) {
    if (is_directory) return (file_type_t){ "folder", "Folder" };
    const char *dot = strrchr(file_name, '.');
    char extension[EXTENSION_CAPACITY];
    size_t length = dot && dot != file_name ? strlen(dot + 1) : 0;
    if (length == 0 || length >= sizeof(extension)) return (file_type_t){ DOCUMENT_ICON, "File" };
    for (size_t index = 0; index <= length; index++) extension[index] = (char)tolower((unsigned char)dot[1 + index]);
    const extension_type_t *found = bsearch(extension, extensions, sizeof(extensions) / sizeof(extensions[0]), sizeof(extensions[0]), extension_order);
    return found ? found->type : (file_type_t){ DOCUMENT_ICON, "File" };
}
