#pragma once

/* Mouse pointer on the framebuffer: initialize draws it, move erases and redraws it. */
void software_cursor_initialize(int x, int y);
void software_cursor_move(int x, int y);
