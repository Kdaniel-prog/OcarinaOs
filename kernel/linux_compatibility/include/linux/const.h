/* linux/const.h — integer constant suffix helpers. */
#pragma once

#define _AC(value, suffix)  (value##suffix)
#define _UL(value)          (_AC(value, UL))
#define _ULL(value)         (_AC(value, ULL))
#define UL(value)           (_UL(value))
#define ULL(value)          (_ULL(value))
#define _BITUL(bit)         (_UL(1) << (bit))
#define _BITULL(bit)        (_ULL(1) << (bit))
