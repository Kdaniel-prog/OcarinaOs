/* tools/fuzz/host_kernel.h — host replacements for kernel services, used only by the fuzz harnesses. */
#pragma once

/* Frees every kernel-heap block still live, so mounts that are never unmounted do not pile up between inputs. */
void host_heap_release_all(void);
