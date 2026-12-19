/* distribution/userspace/time_sync/location.h — the time zone of the network's public address, from a location service (docs/desktop/time-sync.md). */
#pragma once
#include <stddef.h>

#define LOCATION_DEFAULT_URL "http://ifconfig.co/json"   /* echoip: answers plain HTTP, "time_zone" in its JSON */

/* GETs the URL (plain HTTP; the body is a zone name, or JSON with a "time_zone" string) and checks the name; 0 with zone filled, or -1. */
int location_time_zone(const char *url, char *zone, size_t capacity);
