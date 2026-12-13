#ifndef USER_POINTER_H
#define USER_POINTER_H

/* Marks a pointer that holds a user-space address: Sparse then rejects a direct dereference (docs/testing.md, "Static analysis"). */
#ifdef __CHECKER__
#define __user __attribute__((noderef, address_space(__user)))
#else
#define __user
#endif

#endif
