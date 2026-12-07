/**
 * Driver instances: one persistent scope per connected device bound to a driver plugin.
 */
#include "mt_actions_internal.h"
#include <stdlib.h>

/*
 * Instances are walked and dispatched to from several tasks (event dispatch, the driver tick,
 * menus) and destroyed from another. The instance list lock (L) guards the list and each
 * instance's seq/refs/dead fields only; it is held while walking, linking or unlinking and
 * pinning, never across a plugin handler or a foreach callback. An instance in use is pinned
 * (refs > 0) instead: destroy unlinks it and marks it dead under L, then waits, without L, until
 * the last pin is gone and tears it down on its own task. So a handler of one driver blocks only
 * callers dispatching to the same plugin (its plugin lock), never other drivers, walks, or events
 * the driver does not handle.
 *
 * Lock order: plugin lock -> L. A handler (plugin lock held) may dispatch again and so take L;
 * nothing takes a plugin lock or calls out with L held.
 *
 * An event dispatched to an instance from inside a handler of the same plugin on the same task is
 * queued by mta_event_invoke_instance (with the instance's scope) and runs after that handler,
 * possibly on another task that drains the plugin's queue. The queued entry holds its own pin,
 * dropped by whichever task runs it; if the instance cannot be pinned (destroy has started) the
 * event is refused instead of queued.
 */

static mta_driver_instance_t* _instances = NULL;
static uint32_t _next_seq = 1; // wraps after 2^32 adds

#if MTA_HAS_RTOS
static SemaphoreHandle_t _instances_lock = NULL;

void mta_driver_init_lock(void) {
    if (_instances_lock == NULL) _instances_lock = xSemaphoreCreateRecursiveMutex();
}

static void list_lock(void) {
    if (_instances_lock != NULL) xSemaphoreTakeRecursive(_instances_lock, portMAX_DELAY);
}

static void list_unlock(void) {
    if (_instances_lock != NULL) xSemaphoreGiveRecursive(_instances_lock);
}

#else
void mta_driver_init_lock(void) {}
static void list_lock(void) {}
static void list_unlock(void) {}
#endif

// L held.
static void unlink_locked(mta_driver_instance_t* instance) {
    mta_driver_instance_t** link = &_instances;

    for (mta_driver_instance_t* it = _instances; it != NULL; it = it->next) {
        if (instance == it) {
            *link = instance->next;
            instance->next = NULL;
            return;
        }

        link = &it->next;
    }
}

// L held. The live instance added most recently before `below` (by seq) that handles `event`
// (any instance if NULL). Walks resume from the seq of the last instance they visited, so an
// instance unlinked meanwhile, or added since, does not disturb them.
static mta_driver_instance_t* next_below_locked(uint32_t below, const char* event) {
    mta_driver_instance_t* best = NULL;

    for (mta_driver_instance_t* it = _instances; it != NULL; it = it->next) {
        if (it->dead || it->seq >= below) continue;
        if (best != NULL && it->seq <= best->seq) continue;
        if (event != NULL && !mta_event_has_handler(it->plugin, event)) continue;
        best = it;
    }

    return best;
}

// Pins the next instance of a walk; NULL at the end.
static mta_driver_instance_t* walk_next(uint32_t* below, const char* event) {
    list_lock();
    mta_driver_instance_t* instance = next_below_locked(*below, event);
    if (instance != NULL) {
        instance->refs++;
        *below = instance->seq;
    }
    list_unlock();
    return instance;
}

bool mta_driver_instance_pin(mta_driver_instance_t* instance) {
    list_lock();
    bool live = !instance->dead;
    if (live) instance->refs++;
    list_unlock();
    return live;
}

void mta_driver_instance_unpin(mta_driver_instance_t* instance) {
    list_lock();
    if (instance->refs > 0) instance->refs--;
    list_unlock();
}

// The caller has the instance pinned (or is destroying it).
static int invoke(
    mta_driver_instance_t* instance, const char* event, mta_arg_t* value, mta_result_t* result
) {
    return mta_event_invoke_instance(instance->plugin, event, value, 1, instance, result);
}

static void fail_result(mta_result_t* result) {
    if (result == NULL) return;
    result->type = MTA_ARG_INT;
    result->val.i = 0;
    result->status = -1;
}

mta_driver_instance_t*
mta_driver_instance_create(mta_plugin_t* plugin, void* device, const mta_io_backend_t* io) {
    if (plugin == NULL) return NULL;

    mta_driver_instance_t* instance = calloc(1, sizeof(mta_driver_instance_t));
    if (instance == NULL) return NULL;

    instance->scope = mta_scope_create();

    if (instance->scope == NULL) {
        free(instance);
        return NULL;
    }

    mta_init_scope_from_plugin_vars(plugin, instance->scope);
    mta_scope_set_user_data(instance->scope, instance);

    instance->plugin = plugin;
    instance->device = device;
    instance->io = io;
    instance->next = NULL;
    return instance;
}

void mta_driver_instance_add(mta_driver_instance_t* instance) {
    if (instance == NULL) return;

    list_lock();
    for (mta_driver_instance_t* it = _instances; it != NULL; it = it->next) {
        if (it == instance) {
            list_unlock();
            return;
        }
    }

    instance->seq = _next_seq++;
    instance->next = _instances;
    _instances = instance;
    list_unlock();
}

void mta_driver_instance_remove(mta_driver_instance_t* instance) {
    if (instance == NULL) return;

    list_lock();
    unlink_locked(instance);
    list_unlock();
}

void mta_driver_instance_destroy(mta_driver_instance_t* instance) {
    if (instance == NULL) return;

    // Unlinked and dead: no walk finds it and no dispatch pins it any more.
    list_lock();
    unlink_locked(instance);
    instance->dead = true;
    list_unlock();

#if MTA_HAS_RTOS
    // Let other tasks finish with it (a running handler, a callback, a queued event).
    for (;;) {
        list_lock();
        bool busy = instance->refs != 0;
        list_unlock();
        if (!busy) break;
        vTaskDelay(1);
    }
#endif

    if (instance->plugin != NULL && instance->scope != NULL) {
        mta_arg_t arg = { 0 };
        invoke(instance, "disconnect", &arg, NULL);
    }

    if (instance->io != NULL && instance->io->close != NULL) {
        instance->io->close(instance->device);
    }

    if (instance->scope != NULL) mta_scope_destroy(instance->scope);
    free(instance);
}

int mta_driver_instance_dispatch(
    mta_driver_instance_t* instance, const char* event, int arg, mta_result_t* result
) {
    if (instance == NULL || instance->plugin == NULL || instance->scope == NULL || event == NULL ||
        !mta_event_has_handler(instance->plugin, event) || !mta_driver_instance_pin(instance)) {
        fail_result(result);
        return -1;
    }

    mta_arg_t value = { 0 };
    value.val.i = arg;
    int ret = invoke(instance, event, &value, result);
    mta_driver_instance_unpin(instance);
    return ret;
}

int mta_driver_instance_dispatch_all(const char* event, int arg) {
    int handled = 0;
    if (event == NULL) return 0;

    uint32_t below = UINT32_MAX;
    mta_driver_instance_t* instance;

    // What an instance's handler defers (mta_defer_dispatch) runs when that handler returns,
    // before the next instance's: invoke_event() does it for the outermost handler.
    while ((instance = walk_next(&below, event)) != NULL) {
        mta_arg_t value = { 0 };
        value.val.i = arg;
        if (invoke(instance, event, &value, NULL) == 0) handled++;
        mta_driver_instance_unpin(instance);
    }

    return handled;
}

void mta_driver_instance_foreach(mta_driver_instance_cb_t cb, void* arg) {
    if (cb == NULL) return;

    uint32_t below = UINT32_MAX;
    mta_driver_instance_t* instance;

    while ((instance = walk_next(&below, NULL)) != NULL) {
        cb(instance, arg);
        mta_driver_instance_unpin(instance);
    }
}

mta_plugin_t* mta_driver_instance_get_plugin(mta_driver_instance_t* instance) {
    if (instance == NULL) return NULL;
    return instance->plugin;
}

mta_scope_t* mta_driver_instance_get_scope(mta_driver_instance_t* instance) {
    if (instance == NULL) return NULL;
    return instance->scope;
}

void* mta_driver_instance_get_device(mta_driver_instance_t* instance) {
    if (instance == NULL) return NULL;
    return instance->device;
}
