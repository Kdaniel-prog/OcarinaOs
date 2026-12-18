/* ASLR probe (dynamic PIE, run by linux_abi_test): prints its executable, loader, stack, heap and mmap addresses. */
#define _GNU_SOURCE
#include <stdio.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
    int stack_variable = 0;
    void *mapping = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    printf("%lx %lx %lx %lx %lx\n", (unsigned long)&main, getauxval(AT_BASE), (unsigned long)&stack_variable,
           (unsigned long)sbrk(0), (unsigned long)mapping);
    return 0;
}
