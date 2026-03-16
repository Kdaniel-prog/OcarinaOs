/*
 * kernel/clipboard/clipboard.c — OcarinaOs system clipboard implementation
 */

#include "clipboard.h"
#include <stdint.h>

static uint8_t g_buf[CLIPBOARD_MAX];
static int     g_len = 0;

void clipboard_init(void)
{
    for (int i = 0; i < CLIPBOARD_MAX; i++) g_buf[i] = 0;
    g_len = 0;
}

int clipboard_write(const void *data, int len)
{
    if (!data || len <= 0) return 0;
    if (len > CLIPBOARD_MAX) len = CLIPBOARD_MAX;
    const uint8_t *src = (const uint8_t *)data;
    for (int i = 0; i < len; i++) g_buf[i] = src[i];
    g_len = len;
    return len;
}

int clipboard_read(void *buf, int maxlen)
{
    if (!buf || maxlen <= 0 || g_len == 0) return 0;
    int n = g_len < maxlen ? g_len : maxlen;
    uint8_t *dst = (uint8_t *)buf;
    for (int i = 0; i < n; i++) dst[i] = g_buf[i];
    return n;
}

int clipboard_len(void)
{
    return g_len;
}
