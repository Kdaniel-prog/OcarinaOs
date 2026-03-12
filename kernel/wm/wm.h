#pragma once
#include <stdint.h>

#define WM_MAX_WINDOWS  16
#define WM_TITLE_H      18    /* title bar height in pixels */

typedef struct {
    int      id;
    int      x, y, w, h;
    char     title[48];
    int      visible;
    int      focused;
    /* Optional: called after every draw_window() — used by terminal to repaint
     * its content and to update cached position after a drag. */
    void   (*on_draw)(void *ud);
    void    *userdata;
} window_t;

void      wm_init(void);
int       wm_open(const char *title, int x, int y, int w, int h);
void      wm_close(int id);
void      wm_redraw(int id);
void      wm_redraw_all(void);
void      wm_handle_click(int x, int y, uint8_t btn);
void      wm_handle_move (int x, int y, uint8_t buttons); /* drag support */
window_t *wm_get(int id);
int       wm_count(void);
window_t *wm_get_by_index(int i);
