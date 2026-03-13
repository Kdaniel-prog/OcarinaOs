/*
 * kshell.h — OcarinaOs interactive kernel shell  (Phase 14)
 *
 * FONTOS: Ez a header CSAK deklarációkat tartalmaz.
 * Az összes implementáció (cmd_*, dispatch, stb.) a kshell.c-ben van.
 *
 * A régi kshell.h static függvényeket tartalmazott, ezért minden
 * .c fájlban "redefinition" hibát okozott includeoláskor.
 */
#pragma once
#include <stdint.h>

/* One-time initialisation: prints banner + first prompt.
 * Must be called before kshell_feed(). */
void kshell_init(void);

/* Feed one character to the shell state machine.
 * Non-blocking: returns immediately after processing c.
 * Calling with c==0 is a no-op. */
void kshell_feed(char c);

/* Legacy blocking entry point.
 * Calls kshell_init() then loops on kbd_getc() + kshell_feed(). */
void kshell_run(void);