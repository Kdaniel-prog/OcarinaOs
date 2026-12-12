/* xen/xen.h — OcarinaOs never runs as a Xen guest. */
#pragma once

#define xen_domain()     0
#define xen_pv_domain()  0
#define xen_hvm_domain() 0
