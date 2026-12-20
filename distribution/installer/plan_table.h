/* distribution/installer/plan_table.h — a plan's partition changes applied to the GPT entries in memory (docs/desktop/installer.md#partition-plan). */
#pragma once
#include "gpt_table.h"
#include "plan.h"

/* Deletes, retypes and creates entries (a created one's number goes into its operation) and checks bounds and overlaps; logs the reason on -1. */
int plan_table_apply(plan_t *plan, gpt_table_t *table);
