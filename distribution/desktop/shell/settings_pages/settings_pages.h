/* distribution/desktop/shell/settings_pages/settings_pages.h — the Settings pages, shared by Settings and search (docs/desktop/shell.md#settings-pages). */
#pragma once

#define SETTINGS_PAGE_COUNT 5

typedef struct {
    const char *argument;                  /* ocarina-settings <argument> opens the page */
    const char *title, *icon, *keywords;
} settings_page_entry_t;

/* In the order of the Settings navigation. */
extern const settings_page_entry_t settings_pages[SETTINGS_PAGE_COUNT];

/* Whether the query (any case) is part of the page's title or keywords; an empty query matches every page. */
int settings_page_matches(const settings_page_entry_t *entry, const char *query);
