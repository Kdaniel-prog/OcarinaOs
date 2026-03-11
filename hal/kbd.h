#pragma once
#include <stdint.h>

void kbd_init(void);
int  kbd_poll(void);    // returns ASCII char or -1 if buffer empty
int  kbd_getc(void);    // blocks (with hlt) until a key is available
