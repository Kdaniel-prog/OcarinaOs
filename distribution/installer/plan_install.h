/* distribution/installer/plan_install.h — runs a partition plan from the first safety check to the installed system (docs/desktop/installer.md). */
#pragma once
#include "plan.h"

/* Logs each step on the serial port ("[installer] ..."); 0 when the system is installed. */
int plan_install(plan_t *plan);
