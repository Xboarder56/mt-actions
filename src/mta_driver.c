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
 * queued by mta_event_invoke_with_args_scope (with the instance's scope) and runs after that
 * handler. The instance stays pinned until then: the pin is recorded per (instance, task) and
 * dropped when the outermost dispatch to that plugin on that task returns, which is after the
 * queue has been run.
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

// Pins kept for queued re-entrant events (see above). Entries merge per (instance, task), so a
// handful covers every connected device on every dispatching task.
#define DEFERRED_PINS_MAX 16

typedef struct {
    mta_driver_instance_t* instance;
    TaskHandle_t task;
    uint16_t count;
} deferred_pin_t;

static deferred_pin_t _deferred[DEFERRED_PINS_MAX];

// L held. Adds a pin on instance owned by (instance, task) until release_deferred().
static bool defer_pin_locked(mta_driver_instance_t* instance, TaskHandle_t task) {
    deferred_pin_t* slot = NULL;

    for (int i = 0; i < DEFERRED_PINS_MAX; i++) {
        if (_deferred[i].instance == instance && _deferred[i].task == task) {
            slot = &_deferred[i];
            break;
        }
        if (slot == NULL && _deferred[i].instance == NULL) slot = &_deferred[i];
    }

    if (slot == NULL) return false;
    if (slot->instance == NULL) {
        slot->instance = instance;
        slot->task = task;
        slot->count = 0;
    }
    slot->count++;
    instance->refs++;
    return true;
}

static void release_deferred(mta_plugin_t* plugin, TaskHandle_t task) {
    list_lock();
    for (int i = 0; i < DEFERRED_PINS_MAX; i++) {
        deferred_pin_t* d = &_deferred[i];
        if (d->instance == NULL || d->task != task || d->instance->plugin != plugin) continue;
        d->instance->refs -= d->count;
        d->instance = NULL;
        d->task = NULL;
        d->count = 0;
    }
    list_unlock();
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

static bool pin(mta_driver_instance_t* instance) {
    list_lock();
    bool live = !instance->dead;
    if (live) instance->refs++;
    list_unlock();
    return live;
}

static void unpin(mta_driver_instance_t* instance) {
    list_lock();
    if (instance->refs > 0) instance->refs--;
    list_unlock();
}

// The caller has the instance pinned (or is destroying it).
static int invoke(
    mta_driver_instance_t* instance, const char* event, mta_arg_t* value, mta_result_t* result
) {
    mta_plugin_t* plugin = instance->plugin;
#if MTA_HAS_RTOS
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    bool nested = plugin->lock != NULL && xSemaphoreGetMutexHolder(plugin->lock) == self;
#endif

    int ret = mta_event_invoke_with_args_scope(plugin, event, value, 1, instance->scope, result);

#if MTA_HAS_RTOS
    if (nested) {
        // Queued with this instance's scope; runs when the running handler of this plugin ends.
        if (ret == 0) {
            list_lock();
            bool kept = defer_pin_locked(instance, self);
            list_unlock();
            if (!kept) MTA_LOGW("mt-actions:driver", "no slot to keep a queued event's instance pinned");
        }
    } else {
        // Outermost dispatch to this plugin on this task: its queued events have run.
        release_deferred(plugin, self);
    }
#endif

    return ret;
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
        !mta_event_has_handler(instance->plugin, event) || !pin(instance)) {
        fail_result(result);
        return -1;
    }

    mta_arg_t value = { 0 };
    value.val.i = arg;
    int ret = invoke(instance, event, &value, result);
    unpin(instance);
    return ret;
}

int mta_driver_instance_dispatch_all(const char* event, int arg) {
    int handled = 0;
    if (event == NULL) return 0;

    uint32_t below = UINT32_MAX;
    mta_driver_instance_t* instance;

    while ((instance = walk_next(&below, event)) != NULL) {
        mta_arg_t value = { 0 };
        value.val.i = arg;
        if (invoke(instance, event, &value, NULL) == 0) handled++;
        unpin(instance);
    }

    return handled;
}

void mta_driver_instance_foreach(mta_driver_instance_cb_t cb, void* arg) {
    if (cb == NULL) return;

    uint32_t below = UINT32_MAX;
    mta_driver_instance_t* instance;

    while ((instance = walk_next(&below, NULL)) != NULL) {
        cb(instance, arg);
        unpin(instance);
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
