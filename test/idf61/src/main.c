/*
 * Link test for the IDF 6.1 build of mt-actions: references the loaders and the driver entry
 * points so the linker has to resolve the whole runtime. Nothing is loaded or run.
 */
#include "mt_actions.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

static const void* volatile keep[] = {
    (const void*)mta_load_plugin,
    (const void*)mta_load_plugin_stream,
    (const void*)mta_init_builtins,
    (const void*)mta_register_event,
    (const void*)mta_register_system_function,
    (const void*)mta_raise,
    (const void*)mta_event_invoke_with_args_scope,
    (const void*)mta_driver_instance_add,
    (const void*)mta_driver_instance_remove,
};

void app_main(void) {
    // Every element is read at run time, so the array and every function it names are kept.
    uintptr_t sum = 0;
    for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
        sum += (uintptr_t)keep[i];
    }
    printf("mt-actions link test: %u entry points (%08x)\n",
           (unsigned)(sizeof(keep) / sizeof(keep[0])), (unsigned)sum);
}
