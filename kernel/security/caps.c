#include "caps.h"
#include "../sched/process.h"

static const struct { cap_t bit; const char *name; } cap_table[] = {
    { CAP_NET,      "Network Access"       },
    { CAP_CAM,      "Camera"               },
    { CAP_MIC,      "Microphone"           },
    { CAP_FS_WRITE, "File System Write"    },
    { CAP_FS_READ,  "File System Read"     },
    { CAP_DISPLAY,  "Display / GPU"        },
    { CAP_PROC,     "Process Inspection"   },
    { CAP_DRIVER,   "Kernel Driver"        },
    { CAP_AUDIO,    "Audio Output"         },
    { CAP_LOCATION, "Location Services"    },
    { 0, NULL }
};

const char *cap_name(cap_t cap) {
    for (int i = 0; cap_table[i].name; i++)
        if (cap_table[i].bit == cap) return cap_table[i].name;
    return "Unknown Capability";
}

int cap_check(process_t *proc, cap_t cap) {
    if (!proc) return 0;
    return (proc->capabilities & cap) == cap;
}

void cap_grant(process_t *proc, cap_t cap) {
    if (!proc) return;
    proc->capabilities |= cap;
}

void cap_revoke(process_t *proc, cap_t cap) {
    if (!proc) return;
    proc->capabilities &= ~cap;
}
