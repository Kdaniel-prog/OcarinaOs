/* linux/moduleparam.h — module parameters keep their default value (no command line yet). */
#pragma once

#define module_param(name, type, permissions)
#define module_param_named(name, value, type, permissions)
#define module_param_array(name, type, count_pointer, permissions)
#define module_param_string(name, string, length, permissions)
#define module_param_cb(name, operations, argument, permissions)
#define MODULE_PARM_DESC(parameter, description)
