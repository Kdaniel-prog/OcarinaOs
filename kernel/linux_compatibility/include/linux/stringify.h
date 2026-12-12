/* linux/stringify.h — macro argument to string. */
#pragma once

#define __stringify_1(...) #__VA_ARGS__
#define __stringify(...)   __stringify_1(__VA_ARGS__)
