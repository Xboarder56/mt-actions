/**
 * Interpreter: action execution, variable resolution, host dispatch and event invocation.
 */
#include "mt_actions_internal.h"
#include <stdarg.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* TAG __attribute__((unused)) = "mt-actions:exec";

static mta_action_observer_t _action_observer = NULL;
static void* _action_observer_data = NULL;

static mta_unresolved_function_handler_t _unresolved_handler = NULL;
static void* _unresolved_handler_data = NULL;

static mta_error_reporter_t _error_reporter = NULL;
static void* _error_reporter_data = NULL;

static mta_system_function_entry_t* _system_functions = NULL;
static uint16_t _system_function_count = 0;
static uint16_t _system_function_capacity = 0;

static mta_event_entry_t* _events = NULL;
static uint16_t _event_count = 0;
static uint16_t _event_capacity = 0;

// ---- Per task: is it in a handler, and the dispatches kept for after it ------------------------

typedef struct {
    mta_deferred_fn_t fn;
    int arg;
    char event[MTA_DEFERRED_NAME_MAX];
} mta_deferred_t;

typedef struct {
    uint8_t count;
    char first_dropped[MTA_DEFERRED_NAME_MAX];
    mta_deferred_t entries[MTA_DEFERRED_MAX];
} mta_deferred_list_t;

// Task-local (FreeRTOS on the ESP32 keeps these on each task's stack: 16 bytes a task). Only the
// task itself reads or writes its own, so no lock.
static __thread uint16_t _task_depth;             // handlers of any plugin running on this task
static __thread bool _task_draining;              // run_deferred() is running on this task
static __thread uint32_t _task_dropped;           // deferred calls dropped since the last run
static __thread mta_deferred_list_t* _task_deferred; // allocated by the first one kept

bool mta_defer_dispatch(mta_deferred_fn_t fn, const char* event, int arg) {
    // At depth 0 the call is either from outside any handler, or run_deferred() making a kept
    // one (between handlers): either way it is made now.
    if (_task_depth == 0 || fn == NULL || event == NULL) return false;

    // Never made now instead: that is the unbounded nesting this exists to prevent.
    size_t len = strlen(event);
    if (_task_deferred == NULL) _task_deferred = calloc(1, sizeof(mta_deferred_list_t));
    mta_deferred_list_t* list = _task_deferred;

    if (list == NULL || list->count == MTA_DEFERRED_MAX || len >= MTA_DEFERRED_NAME_MAX) {
        if (_task_dropped++ == 0 && list != NULL) {
            strncpy(list->first_dropped, event, sizeof(list->first_dropped) - 1);
        }
        return true;
    }

    mta_deferred_t* entry = &list->entries[list->count++];
    entry->fn = fn;
    entry->arg = arg;
    memcpy(entry->event, event, len + 1);
    return true;
}

/**
 * Makes the calls kept by mta_defer_dispatch(), once the task's outermost handler (of `plugin`,
 * named in the warning) has returned: one after another, at most MTA_DEFERRED_BUDGET of them,
 * those kept meanwhile included (each call runs handlers, which may keep more). Each handler
 * those calls run returns to depth 0 and calls this again: the flag makes that a no-op, so the
 * calls never nest. Called from the outermost handler's own return, so a host loop over plugins
 * has these made before its next plugin runs.
 */
static void run_deferred(const mta_plugin_t* plugin) {
    if (_task_depth != 0 || _task_draining) return;
    if (_task_deferred == NULL && _task_dropped == 0) return;

    _task_draining = true;
    int ran = 0;
    mta_deferred_list_t* list;

    while ((list = _task_deferred) != NULL && list->count != 0) {
        if (ran == MTA_DEFERRED_BUDGET) {
            if (_task_dropped == 0) memcpy(list->first_dropped, list->entries[0].event, MTA_DEFERRED_NAME_MAX);
            _task_dropped += list->count;
            list->count = 0;
            break;
        }

        mta_deferred_t entry = list->entries[0];
        list->count--;
        memmove(&list->entries[0], &list->entries[1], list->count * sizeof(mta_deferred_t));
        entry.fn(entry.event, entry.arg);
        ran++;
    }

    if (_task_dropped != 0) {
        list = _task_deferred;
        MTA_LOGW(
            TAG,
            "events raised from plugin handlers, after '%s': made %d, dropped %lu (first '%s')",
            plugin != NULL && plugin->name != NULL ? plugin->name : "?",
            ran,
            (unsigned long)_task_dropped,
            list != NULL && list->first_dropped[0] != '\0' ? list->first_dropped : "?"
        );
        _task_dropped = 0;
    }

    free(_task_deferred);
    _task_deferred = NULL;
    _task_draining = false;
}

void mta_set_action_observer(mta_action_observer_t observer, void* user_data) {
    _action_observer = observer;
    _action_observer_data = user_data;
}

void mta_set_unresolved_function_handler(
    mta_unresolved_function_handler_t handler, void* user_data
) {
    _unresolved_handler = handler;
    _unresolved_handler_data = user_data;
}

void mta_set_error_reporter(mta_error_reporter_t reporter, void* user_data) {
    _error_reporter = reporter;
    _error_reporter_data = user_data;
}

static void notify(mta_plugin_t* plugin, mta_action_event_t event, const char* name, int value) {
    if (_action_observer == NULL) return;
    _action_observer(plugin, event, name ? name : "", value, _action_observer_data);
}

const char* mta_runtime_error_kind_str(mta_runtime_error_kind_t kind) {
    switch (kind) {
    case MTA_RT_ERR_VAR_NOT_SET: return "var-not-set";
    case MTA_RT_ERR_CYCLE_DETECTED: return "cycle-detected";
    case MTA_RT_ERR_MISSING_RETURN: return "missing-return";
    case MTA_RT_ERR_ARG_COUNT_MISMATCH: return "arg-count-mismatch";
    case MTA_RT_ERR_MISSING_ARG: return "missing-arg";
    case MTA_RT_ERR_UNKNOWN_ARG: return "unknown-arg";
    case MTA_RT_ERR_TYPE_MISMATCH: return "type-mismatch";
    case MTA_RT_ERR_HOST_DISPATCH_FAILED: return "host-dispatch-failed";
    default: return "unknown";
    }
}

int mta_raise(mta_plugin_t* plugin, mta_runtime_error_kind_t kind, const char* fmt, ...) {
    char msg[256];

    if (fmt != NULL) {
        va_list args;
        va_start(args, fmt);
        int ret = vsnprintf(msg, sizeof(msg), fmt, args);
        va_end(args);
        if (ret < 0) msg[0] = '\0';
    } else {
        const char* str = mta_runtime_error_kind_str(kind);
        size_t len = strlen(str);
        if (len > sizeof(msg) - 1) len = sizeof(msg) - 1;
        memcpy(msg, str, len);
        msg[len] = '\0';
    }

    notify(plugin, MTA_ACTION_ERROR, msg, kind);

    if (_error_reporter != NULL) {
        _error_reporter(plugin, msg, kind, _error_reporter_data);
    }

    return -1;
}

/**
 * Resolve the pool id of the variable named by a "$name" string id. Returns 0 if invalid.
 */
static uint16_t var_ref_id(mta_plugin_t* plugin, uint16_t str) {
    const char* name = mta_string_get(&plugin->strings, str);
    if (name == NULL) return 0;
    if (name[0] == '$') name++;
    if (name[0] == '\0') return 0;
    return mta_string_intern(&plugin->strings, name);
}

static int find_function(mta_plugin_t* plugin, const char* name) {
    if (plugin == NULL || name == NULL) return -1;

    for (uint16_t i = 0; i < plugin->function_count; i++) {
        const char* fn_name = mta_string_get(&plugin->strings, plugin->functions[i].name);
        if (fn_name != NULL && !strcmp(fn_name, name)) return i;
    }

    return -1;
}

// Called without the plugin lock, from any task: reads only name_str, never the string pool.
static int find_event(mta_plugin_t* plugin, const char* name) {
    if (plugin == NULL || name == NULL) return -1;

    for (uint16_t i = 0; i < plugin->event_count; i++) {
        const char* evt_name = plugin->events[i].name_str;
        if (evt_name != NULL && !strcmp(evt_name, name)) return i;
    }

    return -1;
}

int32_t mta_arg_as_int(mta_plugin_t* plugin, mta_scope_t* scope, const mta_arg_t* arg) {
    uint16_t chain[MTA_VAR_REF_MAX_HOPS];
    int depth = 0;

    while (arg != NULL && arg->type == MTA_ARG_VAR_REF) {
        arg = mta_resolve_var_ref_hop(plugin, scope, arg, chain, &depth);
    }

    if (arg == NULL) return 0;

    switch (arg->type) {
    case MTA_ARG_INT: return arg->val.i;
    case MTA_ARG_FLOAT: return (int32_t)arg->val.f;
    case MTA_ARG_STRING_REF: {
        const char* str = mta_string_get(&plugin->strings, arg->val.str);
        if (str == NULL || str[0] == '\0') return 0;
        if (str[1] == '\0') return (unsigned char)str[0];
        return atoi(str);
    }
    default: return 0;
    }
}

/**
 * Follow one "$name" hop, recording the chain for cycle detection.
 */
mta_arg_t* mta_resolve_var_ref_hop(
    mta_plugin_t* plugin, mta_scope_t* scope, const mta_arg_t* ref, uint16_t* chain, int* depth
) {
    uint16_t id = var_ref_id(plugin, ref->val.str);
    if (id == 0) return NULL;

    int count = *depth;

    for (int i = 0; i < count; i++) {
        if (chain[i] != id) continue;

        char path[200];
        size_t len = 0;

        for (int j = 0; j < count && len < sizeof(path); j++) {
            const char* name = mta_string_get(&plugin->strings, chain[j]);
            int ret = snprintf(
                path + len, sizeof(path) - len, "%s$%s", j ? " -> " : "", name ? name : "?"
            );
            if (ret < 0) break;
            len += ret;
        }

        if (len < sizeof(path)) {
            const char* name = mta_string_get(&plugin->strings, id);
            snprintf(path + len, sizeof(path) - len, " -> $%s", name ? name : "?");
        }

        mta_raise(plugin, MTA_RT_ERR_CYCLE_DETECTED, "variable reference cycle: %s", path);
        return NULL;
    }

    if (count >= MTA_VAR_REF_MAX_HOPS) {
        const char* name = mta_string_get(&plugin->strings, id);
        mta_raise(
            plugin,
            MTA_RT_ERR_CYCLE_DETECTED,
            "variable reference chain exceeded %d hops at $%s",
            MTA_VAR_REF_MAX_HOPS,
            name ? name : "?"
        );
        return NULL;
    }

    chain[count] = id;
    *depth = count + 1;
    return mta_scope_get_var(scope, id);
}

/**
 * Follow variable references until a concrete value is reached. Raises (with `context` as a
 * message prefix) if a reference is malformed or names an unset variable.
 */
mta_arg_t* _mta_resolve_var_ref_chain(
    mta_plugin_t* plugin,
    mta_scope_t* scope,
    const mta_arg_t* arg,
    uint16_t* chain,
    int* depth,
    const char* context
) {
    uint16_t id = 0;
    int before = 0;

    if (arg == NULL) return NULL;

    do {
        if (arg->type != MTA_ARG_VAR_REF) return (mta_arg_t*)arg;

        id = var_ref_id(plugin, arg->val.str);

        if (id == 0) {
            mta_raise(
                plugin,
                MTA_RT_ERR_VAR_NOT_SET,
                "%s%sinvalid variable reference",
                context ? context : "",
                context ? ": " : ""
            );
            return NULL;
        }

        before = *depth;
        arg = mta_resolve_var_ref_hop(plugin, scope, arg, chain, depth);
    } while (arg != NULL);

    // A hop was recorded but the variable is not in scope (cycles raise inside the hop).
    if (before < *depth) {
        const char* name = mta_string_get(&plugin->strings, id);
        mta_raise(
            plugin,
            MTA_RT_ERR_VAR_NOT_SET,
            "%s%sreferences variable '$%s' not set in scope",
            context ? context : "",
            context ? " " : "",
            name ? name : "?"
        );
    }

    return NULL;
}

const char* mta_arg_as_string(mta_plugin_t* plugin, mta_scope_t* scope, const mta_arg_t* arg) {
    uint16_t chain[MTA_VAR_REF_MAX_HOPS];
    int depth = 0;

    while (arg != NULL && arg->type == MTA_ARG_VAR_REF) {
        arg = mta_resolve_var_ref_hop(plugin, scope, arg, chain, &depth);
    }

    if (arg == NULL || arg->type != MTA_ARG_STRING_REF) return "";

    const char* str = mta_string_get(&plugin->strings, arg->val.str);
    return str ? str : "";
}

void mta_register_system_function(
    const char* fn_name, mta_system_function_t fn, const char* permission
) {
    if (fn_name == NULL || fn == NULL) return;

    for (uint16_t i = 0; i < _system_function_count; i++) {
        if (!strcmp(_system_functions[i].name, fn_name)) {
            _system_functions[i].fn = fn;
            _system_functions[i].permission = permission;
            return;
        }
    }

    if (_system_function_count == _system_function_capacity) {
        uint16_t capacity = _system_function_count ? _system_function_count * 2 : 8;
        mta_system_function_entry_t* entries =
            realloc(_system_functions, capacity * sizeof(mta_system_function_entry_t));
        if (entries == NULL) return;
        _system_functions = entries;
        _system_function_capacity = capacity;
    }

    mta_system_function_entry_t* entry = &_system_functions[_system_function_count++];
    entry->name = fn_name;
    entry->fn = fn;
    entry->permission = permission;
}

void mta_register_event(const char* event_name, const char* permission) {
    if (event_name == NULL) return;

    for (uint16_t i = 0; i < _event_count; i++) {
        if (!strcmp(_events[i].name, event_name)) {
            _events[i].permission = permission;
            return;
        }
    }

    if (_event_count == _event_capacity) {
        uint16_t capacity = _event_count ? _event_count * 2 : 8;
        mta_event_entry_t* entries = realloc(_events, capacity * sizeof(mta_event_entry_t));
        if (entries == NULL) return;
        _events = entries;
        _event_capacity = capacity;
    }

    _events[_event_count].name = event_name;
    _events[_event_count].permission = permission;
    _event_count++;
}

bool mta_check_permission(mta_plugin_t* plugin, const char* permission) {
    if (permission == NULL) return true;
    if (plugin == NULL) return false;

    cJSON* permissions = mta_plugin_get_permissions(plugin);
    if (permissions == NULL || !cJSON_IsArray(permissions)) return false;

    // "group:action" is also granted by "group:*".
    const char* colon = strchr(permission, ':');
    size_t group_len = colon ? (size_t)(colon - permission) : strlen(permission);

    for (cJSON* item = permissions->child; item != NULL; item = item->next) {
        if (!cJSON_IsString(item)) continue;
        const char* granted = item->valuestring;

        if (!strcmp(granted, permission)) return true;
        if (!strncmp(granted, permission, group_len) && !strcmp(granted + group_len, ":*")) {
            return true;
        }
    }

    return false;
}

void mta_init_scope_from_plugin_vars(mta_plugin_t* plugin, mta_scope_t* scope) {
    if (plugin == NULL || scope == NULL) return;

    for (mta_var_def_t* var = plugin->globals; var != NULL; var = var->next) {
        const char* bracket = strchr(var->name, '[');

        if (bracket == NULL) {
            uint16_t id = mta_string_intern(&plugin->strings, var->name);
            mta_arg_t value = { .name = id, .type = var->type };
            if (var->type == MTA_ARG_STRING_REF) {
                value.val.str = var->str;
            } else {
                value.val.i = var->value.i;
            }
            mta_scope_set_var(scope, id, &value);
            continue;
        }

        char name[128];
        size_t len = bracket - var->name;
        if (len >= sizeof(name)) continue;
        memcpy(name, var->name, len);
        name[len] = '\0';

        int capacity = atoi(bracket + 1);
        if (capacity < 1 || capacity > MTA_ARRAY_MAX_CAPACITY) capacity = MTA_ARRAY_DEFAULT_CAPACITY;

        mta_array_t* array = calloc(1, sizeof(mta_array_t));
        if (array == NULL) continue;

        array->data = calloc(capacity, sizeof(int32_t));
        array->capacity = capacity;
        array->length = 0;

        if (array->data == NULL) {
            free(array);
            continue;
        }

        mta_scope_register_owned_array(scope, array);

        uint16_t id = mta_string_intern(&plugin->strings, name);
        mta_arg_t value = { .name = id, .type = MTA_ARG_ARRAY, .val.arr = array };
        mta_scope_set_var(scope, id, &value);
    }
}

int mta_call_plugin_function_scope(
    mta_plugin_t* plugin,
    const char* fn_name,
    mta_arg_t* args,
    uint8_t arg_count,
    mta_scope_t* caller_scope,
    mta_result_t* result
) {
    if (plugin != NULL && fn_name != NULL) {
        for (uint16_t i = 0; i < plugin->function_count; i++) {
            mta_function_def_t* fn = &plugin->functions[i];
            const char* name = mta_string_get(&plugin->strings, fn->name);
            if (name == NULL || strcmp(name, fn_name)) continue;

            mta_scope_t scope;
            mta_scope_init(&scope);
            mta_init_scope_from_local_vars(plugin, fn->locals, &scope);
            mta_init_scope_from_plugin_vars(plugin, &scope);
            scope.user_data = caller_scope ? caller_scope->user_data : NULL;
            scope.parent = caller_scope;

            int ret = 0;
            _task_depth++;

            if (mta_bind_positional_args(
                    plugin, &scope, fn->params, fn->param_count, args, arg_count, NULL, fn_name
                ) != 0) {
                ret = -1;
            } else {
                for (uint16_t a = 0; a < fn->action_count; a++) {
                    ret = mta_execute_action(plugin, &fn->actions[a], &scope);
                    if (ret != 0) {
                        if (ret == 1) ret = 0;
                        break;
                    }
                }
            }

            mta_capture_result(plugin, &scope, result);
            mta_scope_free(&scope);
            mta_string_pool_truncate(&plugin->strings, plugin->base_string_count);
            _task_depth--;
            run_deferred(plugin);
            return ret;
        }
    }

    if (result != NULL) {
        result->type = MTA_ARG_INT;
        result->val.i = 0;
        result->status = -1;
    }

    return -1;
}

void mta_init_scope_from_local_vars(mta_plugin_t* plugin, mta_var_def_t* vars, mta_scope_t* scope) {
    if (scope == NULL) return;

    for (mta_var_def_t* var = vars; var != NULL; var = var->next) {
        const char* bracket = strchr(var->name, '[');

        if (bracket == NULL) {
            uint16_t id = mta_string_intern(&plugin->strings, var->name);
            mta_arg_t value = { .name = id, .type = var->type };
            if (var->type == MTA_ARG_STRING_REF) {
                value.val.str = var->str;
            } else {
                value.val.i = var->value.i;
            }
            mta_scope_set_var(scope, id, &value);
            continue;
        }

        char name[128];
        size_t len = bracket - var->name;
        if (len >= sizeof(name)) continue;
        memcpy(name, var->name, len);
        name[len] = '\0';

        int capacity = atoi(bracket + 1);
        if (capacity < 1 || capacity > MTA_ARRAY_MAX_CAPACITY) capacity = MTA_ARRAY_DEFAULT_CAPACITY;

        mta_array_t* array = calloc(1, sizeof(mta_array_t));
        if (array == NULL) continue;

        array->data = calloc(capacity, sizeof(int32_t));
        array->capacity = capacity;
        array->length = 0;

        if (array->data == NULL) {
            free(array);
            continue;
        }

        mta_scope_register_owned_array(scope, array);

        uint16_t id = mta_string_intern(&plugin->strings, name);
        mta_arg_t value = { .name = id, .type = MTA_ARG_ARRAY, .val.arr = array };
        mta_scope_set_var(scope, id, &value);
    }
}

/**
 * Bind call arguments to a callee's positional parameter names. "$var" arguments are resolved
 * in the caller scope (when given) at bind time.
 */
int mta_bind_positional_args(
    mta_plugin_t* plugin,
    mta_scope_t* scope,
    const uint16_t* params,
    uint8_t param_count,
    const mta_arg_t* args,
    uint8_t arg_count,
    mta_scope_t* caller_scope,
    const char* fn_name
) {
    if (plugin == NULL || scope == NULL) return -1;

    uint8_t count = param_count < arg_count ? param_count : arg_count;

    for (uint8_t i = 0; i < count; i++) {
        if (params == NULL || params[i] == 0) continue;

        mta_arg_t value = args[i];

        if (value.type == MTA_ARG_VAR_REF) {
            mta_arg_t* resolved = NULL;

            if (caller_scope != NULL) {
                const char* name = mta_string_get(&plugin->strings, value.val.str);
                if (name != NULL && name[0] == '$') name++;
                if (name != NULL && name[0] != '\0') {
                    resolved =
                        mta_scope_get_var(caller_scope, mta_string_intern(&plugin->strings, name));
                }
            }

            if (resolved == NULL) {
                const char* name = mta_string_get(&plugin->strings, args[i].val.str);
                if (name != NULL && name[0] == '$') name++;
                const char* param = mta_string_get(&plugin->strings, params[i]);

                return mta_raise(
                    plugin,
                    MTA_RT_ERR_VAR_NOT_SET,
                    "argument '%s' references variable '$%s' not set in caller scope when calling "
                    "%s",
                    param ? param : "?",
                    (name != NULL && name[0] != '\0') ? name : "?",
                    fn_name ? fn_name : "?"
                );
            }

            value = *resolved;
        }

        value.name = params[i];
        mta_scope_set_var(scope, params[i], &value);
    }

    return 0;
}

/**
 * Render call arguments for debug logging: `a=1, $x=2.5, "str"`.
 */
static void format_args(
    mta_plugin_t* plugin, mta_scope_t* scope, const mta_action_t* action, char* buf, int size
) {
    int len = 0;
    buf[0] = '\0';

    if (action->args == NULL || action->arg_count == 0) return;

    for (uint8_t i = 0; i < action->arg_count && len < size - 2; i++) {
        const mta_arg_t* arg = &action->args[i];
        const char* name = NULL;
        int ret;

        if (i != 0 && len != size - 2) {
            buf[len++] = ',';
            buf[len++] = ' ';
        }

        if (arg->name != 0) {
            name = mta_string_get(&plugin->strings, arg->name);
            if (name != NULL && name[0] != '\0' && len < size - 1) {
                ret = snprintf(buf + len, size - len, "%s=", name);
                if (ret < 0 || ret > size - 1 - len) {
                    len = size - 1;
                    break;
                }
                len += ret;
            }
        }

        switch (arg->type) {
        case MTA_ARG_INT: ret = snprintf(buf + len, size - len, "%" PRId32, arg->val.i); break;
        case MTA_ARG_FLOAT: ret = snprintf(buf + len, size - len, "%g", (double)arg->val.f); break;
        case MTA_ARG_STRING_REF: {
            const char* str = mta_string_get(&plugin->strings, arg->val.str);
            ret = snprintf(buf + len, size - len, "\"%s\"", str ? str : "");
            break;
        }
        case MTA_ARG_VAR_REF: {
            const char* ref = mta_string_get(&plugin->strings, arg->val.str);
            ret = 0;

            if ((name == NULL || name[0] == '\0') && len < size - 1) {
                ret = snprintf(buf + len, size - len, "%s", ref ? ref : "$?");
                if (ret < 0 || ret > size - 1 - len) {
                    len = size - 1;
                    ret = 0;
                } else {
                    len += ret;
                    ret = 0;
                }
            }

            if (ref != NULL && ref[0] == '$') ref++;

            if (scope != NULL && len < size - 1 && ref != NULL) {
                mta_arg_t* value =
                    mta_scope_get_var(scope, mta_string_intern(&plugin->strings, ref));

                if (value == NULL) {
                    ret = snprintf(buf + len, size - len, "=<undef>");
                } else if (value->type == MTA_ARG_INT) {
                    ret = snprintf(buf + len, size - len, "=%" PRId32, value->val.i);
                } else if (value->type == MTA_ARG_FLOAT) {
                    ret = snprintf(buf + len, size - len, "=%g", (double)value->val.f);
                } else if (value->type == MTA_ARG_STRING_REF) {
                    const char* str = mta_string_get(&plugin->strings, value->val.str);
                    ret = snprintf(buf + len, size - len, "=\"%s\"", str ? str : "");
                } else {
                    ret = snprintf(buf + len, size - len, "=?");
                }
            }
            break;
        }
        default: ret = snprintf(buf + len, size - len, "?"); break;
        }

        if (ret < 0 || ret > size - 1 - len) {
            len = size - 1;
        } else {
            len += ret;
        }
    }

    buf[len < size - 1 ? len : size - 1] = '\0';
}

/**
 * Evaluate a condition's all / any / none blocks. Returns true if the condition failed.
 */
static inline __attribute__((always_inline)) bool
condition_failed(mta_plugin_t* plugin, mta_condition_t* cond, mta_scope_t* scope) {
    int all_result = 0;
    bool any_failed = false;
    bool none_matched = false;

    if (cond->all != NULL) {
        for (uint16_t i = 0; i < cond->all_count; i++) {
            all_result = mta_execute_action(plugin, &cond->all[i], scope);
            if (all_result != 0) break;
        }
    }

    if (cond->any != NULL) {
        any_failed = true;
        for (uint16_t i = 0; i < cond->any_count; i++) {
            if (mta_execute_action(plugin, &cond->any[i], scope) == 0) {
                any_failed = false;
                break;
            }
        }
    }

    if (cond->none != NULL) {
        for (uint16_t i = 0; i < cond->none_count; i++) {
            if (mta_execute_action(plugin, &cond->none[i], scope) == 0) {
                none_matched = true;
                break;
            }
        }
    }

    if (all_result != 0 && cond->all != NULL) return true;
    if (any_failed && cond->any != NULL) return true;
    return none_matched && cond->none != NULL;
}

static int run_actions(
    mta_plugin_t* plugin, mta_action_t* actions, uint16_t count, mta_scope_t* scope
) {
    if (actions == NULL) return 0;

    for (uint16_t i = 0; i < count; i++) {
        int ret = mta_execute_action(plugin, &actions[i], scope);
        if (ret != 0) return ret;
    }

    return 0;
}

static int execute_condition(mta_plugin_t* plugin, mta_condition_t* cond, mta_scope_t* scope) {
    if (cond->type == MTA_CONDITION_WHILE) {
        for (int iteration = 0; iteration < MTA_WHILE_MAX_ITERATIONS; iteration++) {
            notify(plugin, MTA_ACTION_LOOP, "while", iteration);
            if (iteration == 0) mta_dump_scope(plugin, scope, "Before while condition");

            bool stop = condition_failed(plugin, cond, scope);
            notify(plugin, MTA_ACTION_CONDITION, "while", !stop);
            if (stop) break;

            int ret = run_actions(plugin, cond->then_actions, cond->then_count, scope);
            if (ret != 0) return ret;
        }

        return 0;
    }

    bool failed = condition_failed(plugin, cond, scope);
    const char* label = "if";

    if (cond->type == MTA_CONDITION_UNLESS) {
        label = "unless";
        failed = !failed;
    }

    notify(plugin, MTA_ACTION_CONDITION, label, !failed);

    if (failed) return run_actions(plugin, cond->else_actions, cond->else_count, scope);
    return run_actions(plugin, cond->then_actions, cond->then_count, scope);
}

static int call_plugin_function(
    mta_plugin_t* plugin,
    mta_action_t* action,
    mta_scope_t* scope,
    const char* fn_name,
    const char* name,
    int index
) {
    mta_function_def_t* fn = &plugin->functions[index];
    mta_scope_t local;

    notify(plugin, MTA_ACTION_FUNCTION_ENTER, name, action->arg_count);

    mta_scope_init(&local);
    local.user_data = scope->user_data;
    local.parent = scope;

    mta_init_scope_from_local_vars(plugin, fn->locals, &local);

    // Callee sees the caller's variables (globals propagate back via set).
    for (uint8_t i = 0; i < scope->var_count; i++) {
        mta_scope_set_var(&local, scope->vars[i].name, &scope->vars[i]);
    }

    int ret = mta_bind_positional_args(
        plugin, &local, fn->params, fn->param_count, action->args, action->arg_count, scope, name
    );

    if (ret != 0) {
        notify(plugin, MTA_ACTION_FUNCTION_EXIT, name, ret);
        mta_scope_free(&local);
        notify(plugin, MTA_ACTION_EXIT, fn_name, ret);
        return ret;
    }

    for (uint16_t i = 0; i < fn->action_count; i++) {
        ret = mta_execute_action(plugin, &fn->actions[i], &local);

        if (ret == 1) {
            notify(plugin, MTA_ACTION_FUNCTION_EXIT, name, 0);
            break;
        }

        if (ret < 0) {
            notify(plugin, MTA_ACTION_FUNCTION_EXIT, name, ret);
            mta_scope_free(&local);
            return ret;
        }
    }

    notify(plugin, MTA_ACTION_FUNCTION_EXIT, name, 0);

    uint16_t ret_id = mta_string_intern(&plugin->strings, MTA_RETURN_VAR);
    mta_arg_t* value = mta_scope_get_var(&local, ret_id);
    if (value != NULL) {
        mta_scope_set_var(scope, action->capture ? action->capture : ret_id, value);
    }

    mta_scope_free(&local);
    notify(plugin, MTA_ACTION_EXIT, fn_name, 0);
    return 0;
}

// Called only by mta_execute_action(), which counts the nesting; inlined into it, so that each
// level of nesting stays one stack frame.
static inline __attribute__((always_inline)) int
execute_action(mta_plugin_t* plugin, mta_action_t* action, mta_scope_t* scope) {
    const char* fn_name = mta_string_get(&plugin->strings, action->function);
    if (fn_name == NULL) return -1;

    notify(plugin, MTA_ACTION_ENTER, fn_name, 0);

    const char* plugin_name = mta_plugin_get_name(plugin);
    char args_str[96];
    format_args(plugin, scope, action, args_str, sizeof(args_str));
    MTA_LOGD(TAG, "[%s] %s(%s)", plugin_name ? plugin_name : "?", fn_name, args_str);
    (void)plugin_name;

    // return [value]: store into "_" and unwind the current body.
    if (!strcmp(fn_name, "return")) {
        if (action->arg_count != 0) {
            uint16_t ret_id = mta_string_intern(&plugin->strings, MTA_RETURN_VAR);
            mta_arg_t* value = action->args;

            if (value->type == MTA_ARG_VAR_REF) {
                const char* name = mta_string_get(&plugin->strings, value->val.str);
                if (name != NULL && name[0] == '$') name++;
                if (name == NULL) return 1;

                value = mta_scope_get_var(scope, mta_string_intern(&plugin->strings, name));
                if (value == NULL) return 1;
                mta_arg_as_int(plugin, scope, value);
            }

            mta_scope_set_var(scope, ret_id, value);
        }

        return 1;
    }

    if (action->condition != NULL) {
        return execute_condition(plugin, action->condition, scope);
    }

    // Plugin functions ("@name" or bare name) take precedence over host functions.
    const char* name = fn_name[0] == '@' ? fn_name + 1 : fn_name;
    int index = find_function(plugin, name);
    if (index >= 0) return call_plugin_function(plugin, action, scope, fn_name, name, index);

    mta_system_function_t fn = NULL;
    bool found = false;

    for (uint16_t i = 0; i < _system_function_count; i++) {
        if (strcmp(_system_functions[i].name, fn_name)) continue;

        if (_system_functions[i].permission != NULL &&
            !mta_check_permission(plugin, _system_functions[i].permission)) {
            return -1;
        }

        fn = _system_functions[i].fn;
        found = true;
        break;
    }

    if (!found && _unresolved_handler == NULL) {
        notify(plugin, MTA_ACTION_EXIT, fn_name, -1);
        return mta_raise(plugin, MTA_RT_ERR_HOST_DISPATCH_FAILED, "unresolved function '%s'", fn_name);
    }

    // Host functions report through "_"; preserve the caller's "_" when capturing elsewhere.
    bool had_returned = scope->has_returned;
    uint16_t ret_id = 0;
    bool capture_is_ret = false;
    bool saved = false;
    mta_arg_t saved_ret;

    scope->has_returned = false;

    if (action->capture != 0) {
        ret_id = mta_string_intern(&plugin->strings, MTA_RETURN_VAR);
        capture_is_ret = action->capture == ret_id;

        if (!capture_is_ret) {
            mta_arg_t* prev = mta_scope_get_var(scope, ret_id);
            if (prev != NULL) {
                saved_ret = *prev;
                saved = true;
            }
        }
    }

    int ret;

    if (found) {
        ret = fn(plugin, scope, action->args, action->arg_count);
    } else {
        ret = _unresolved_handler(
            plugin, scope, fn_name, action->args, action->arg_count, _unresolved_handler_data
        );
    }

    if (ret == 0 && !scope->has_returned) {
        ret = mta_raise(
            plugin,
            MTA_RT_ERR_MISSING_RETURN,
            "host function '%s' returned success without declaring a return value",
            fn_name
        );
        scope->has_returned = had_returned;
    } else {
        scope->has_returned = had_returned;

        if (ret == 0 && action->capture != 0) {
            if (found) mta_string_get(&plugin->strings, action->capture);

            mta_arg_t* value =
                mta_scope_get_var(scope, mta_string_intern(&plugin->strings, MTA_RETURN_VAR));

            if (value != NULL) {
                if (found) mta_arg_as_int(plugin, scope, value);
                mta_scope_set_var(scope, action->capture, value);
                if (found) mta_dump_scope(plugin, scope, "After 'to' capture (host fn)");
            }

            if (!capture_is_ret && saved) mta_scope_set_var(scope, ret_id, &saved_ret);
        }
    }

    notify(plugin, MTA_ACTION_EXIT, fn_name, ret);
    return ret;
}

/**
 * Runs one action, one level deeper than the action that runs it (MTA_EXEC_DEPTH_MAX). The only
 * way into execute_action(), so that none of its returns can leave the count wrong.
 */
int mta_execute_action(mta_plugin_t* plugin, mta_action_t* action, mta_scope_t* scope) {
    if (plugin == NULL || action == NULL) return -1;

    // Past the limit, nothing more runs until the outermost action returns. Failing the one
    // action is not enough: a failed action in an if / while test only makes the test fail, and
    // the plugin goes on, to call the function again (a function that calls itself twice would
    // fail 2^MTA_EXEC_DEPTH_MAX times, each raising an error).
    if (plugin->exec_aborted) return -1;

    if (plugin->exec_depth >= MTA_EXEC_DEPTH_MAX) {
        plugin->exec_aborted = true;
        plugin->exec_aborted_at = action->function;
        return -1;
    }

    plugin->exec_depth++;
    int ret = execute_action(plugin, action, scope);
    plugin->exec_depth--;

    // Raised once, from the outermost action, where the stack has room for the error reporter.
    if (plugin->exec_depth == 0 && plugin->exec_aborted) {
        plugin->exec_aborted = false;
        const char* name = mta_string_get(&plugin->strings, plugin->exec_aborted_at);
        ret = mta_raise(
            plugin,
            MTA_RT_ERR_CYCLE_DETECTED,
            "actions nested deeper than %d levels at '%s' (a function that calls itself?)",
            MTA_EXEC_DEPTH_MAX,
            name ? name : "?"
        );
    }

    return ret;
}

void mta_capture_result(mta_plugin_t* plugin, mta_scope_t* scope, mta_result_t* result) {
    if (result == NULL) return;

    result->type = MTA_ARG_INT;
    result->val.i = 0;
    result->status = 0;

    if (scope == NULL || scope->var_count == 0) return;

    for (uint8_t i = 0; i < scope->var_count; i++) {
        const char* name = mta_string_get(&plugin->strings, scope->vars[i].name);
        if (name == NULL || strcmp(name, MTA_RETURN_VAR)) continue;

        mta_arg_t* value = &scope->vars[i];
        result->type = (mta_arg_type_t)value->type;

        if (value->type == MTA_ARG_STRING_REF) {
            const char* str = mta_string_get(&plugin->strings, value->val.str);
            result->val.s = str ? strdup(str) : NULL;
        } else {
            result->val.i = value->val.i;
        }

        break;
    }

    for (uint8_t i = 0; i < scope->var_count; i++) {
        const char* name = mta_string_get(&plugin->strings, scope->vars[i].name);
        if (name == NULL || strcmp(name, MTA_STATUS_VAR)) continue;

        result->status = scope->vars[i].val.i;
        return;
    }
}

// The same check mta_event_invoke_with_args_scope makes before it takes the plugin lock.
bool mta_event_has_handler(mta_plugin_t* plugin, const char* event) {
    if (plugin == NULL || event == NULL) return false;

    for (uint16_t i = 0; i < _event_count; i++) {
        if (!strcmp(_events[i].name, event)) {
            if (!mta_check_permission(plugin, _events[i].permission)) return false;
            break;
        }
    }

    return find_event(plugin, event) >= 0;
}

static int invoke(
    mta_plugin_t* plugin,
    const char* event,
    mta_arg_t* args,
    uint8_t arg_count,
    mta_scope_t* scope,
    struct mta_driver_instance* instance,
    mta_result_t* result
);

#if MTA_HAS_RTOS
// A string argument names its string by pool id. Strings made while a handler runs (concat,
// to_string, a host function's string result) have ids from base_string_count up and are
// released when that handler ends, which is before the events it queued run: the id would then
// name nothing, or whatever string the queued handler makes next. So a queued entry carries
// copies of such strings, and they are interned again when the entry runs. Strings from the
// plugin file keep their ids and need no copy.

// An id that names no string (the pool never has this many).
#define STRING_ID_NONE UINT16_MAX

static bool names_string(const mta_arg_t* arg) {
    return arg->type == MTA_ARG_STRING_REF || arg->type == MTA_ARG_VAR_REF;
}

/**
 * Fill a queue entry's arguments from the caller's, copying the strings that will not outlive
 * the running handler. Returns false, with nothing allocated, if there is no memory for them.
 */
static bool pending_set_args(
    mta_plugin_t* plugin, mta_pending_event_t* pending, const mta_arg_t* args, uint8_t count
) {
    size_t size = 0;

    pending->arg_count = count;
    pending->string_mask = 0;
    pending->strings = NULL;

    for (uint8_t i = 0; i < count; i++) {
        pending->args[i] = args[i];
        if (!names_string(&args[i]) || args[i].val.str < plugin->base_string_count) continue;

        const char* str = mta_string_get(&plugin->strings, args[i].val.str);

        if (str == NULL) {
            // Names nothing already; keep it that way.
            pending->args[i].val.str = STRING_ID_NONE;
        } else {
            pending->string_mask |= (uint8_t)(1u << i);
            size += strlen(str) + 1;
        }
    }

    if (pending->string_mask == 0) return true;

    char* out = malloc(size);

    if (out == NULL) {
        pending->string_mask = 0;
        return false;
    }

    pending->strings = out;

    for (uint8_t i = 0; i < count; i++) {
        if (!(pending->string_mask & (1u << i))) continue;

        const char* str = mta_string_get(&plugin->strings, args[i].val.str);
        size_t len = strlen(str) + 1;
        memcpy(out, str, len);
        out += len;
    }

    return true;
}

/**
 * Put a queued entry's strings back into the pool and point its arguments at them. Called with
 * the plugin lock held, at the start of the entry's handler; they are released with the
 * handler's own run-time strings when it ends.
 */
static void pending_restore_strings(
    mta_plugin_t* plugin, mta_arg_t* args, uint8_t count, const char* strings, uint8_t mask
) {
    for (uint8_t i = 0; i < count && strings != NULL; i++) {
        if (!(mask & (1u << i))) continue;

        uint16_t id = mta_string_intern(&plugin->strings, strings);
        // Without memory the id names nothing yet, and must not come to name a later string.
        args[i].val.str = mta_string_get(&plugin->strings, id) != NULL ? id : STRING_ID_NONE;
        strings += strlen(strings) + 1;
    }
}
#endif

static int invoke_event(
    mta_plugin_t* plugin,
    const char* event,
    mta_arg_t* args,
    uint8_t arg_count,
    mta_scope_t* scope,
    struct mta_driver_instance* instance,
    mta_result_t* result,
    bool queued,
    const char* queued_strings,
    uint8_t queued_string_mask
);

int mta_event_invoke_with_args_scope(
    mta_plugin_t* plugin,
    const char* event,
    mta_arg_t* args,
    uint8_t arg_count,
    mta_scope_t* scope,
    mta_result_t* result
) {
    return invoke(plugin, event, args, arg_count, scope, NULL, result);
}

int mta_event_invoke_instance(
    mta_plugin_t* plugin,
    const char* event,
    mta_arg_t* args,
    uint8_t arg_count,
    struct mta_driver_instance* instance,
    mta_result_t* result
) {
    mta_scope_t* scope = instance != NULL ? instance->scope : NULL;
    return invoke(plugin, event, args, arg_count, scope, instance, result);
}

static int invoke(
    mta_plugin_t* plugin,
    const char* event,
    mta_arg_t* args,
    uint8_t arg_count,
    mta_scope_t* scope,
    struct mta_driver_instance* instance,
    mta_result_t* result
) {
    return invoke_event(plugin, event, args, arg_count, scope, instance, result, false, NULL, 0);
}

#if MTA_HAS_RTOS
/**
 * Runs the events queued from inside handlers of the plugin, once the handler that ran first has
 * finished (its call of invoke_event() is the only one that drains). Entries are taken under the
 * plugin lock: another task that has just run a handler of this plugin may be draining the same
 * queue, and the lock holder may be adding to it. Whoever takes an entry drops its instance pin
 * afterwards. The unlocked count is only a hint: entries are added by the lock holder, which
 * drains after giving the lock, so none is left behind.
 *
 * The entries run one after another here, never inside each other, so a handler that raises
 * its own event again takes no more stack. It would still run for ever (on the device, a
 * mode_set handler that calls request_motor_control raises mode_set again): after
 * MTA_PENDING_EVENTS_BUDGET entries, the ones then queued are dropped and an error is raised.
 */
static void drain_pending(mta_plugin_t* plugin) {
    int budget = MTA_PENDING_EVENTS_BUDGET;
    int to_drop = -1; // once the budget is spent: the entries queued then, which are dropped
    int dropped = 0;
    char first_dropped[MTA_PENDING_EVENT_NAME_MAX];

    while (plugin->pending_count != 0) {
        xSemaphoreTake(plugin->lock, portMAX_DELAY);

        if (budget == 0 && to_drop < 0) to_drop = plugin->pending_count;

        if (plugin->pending_count == 0 || to_drop == 0) {
            xSemaphoreGive(plugin->lock);
            break;
        }

        mta_pending_event_t pending = plugin->pending[0];
        plugin->pending_count--;
        memmove(
            &plugin->pending[0],
            &plugin->pending[1],
            plugin->pending_count * sizeof(mta_pending_event_t)
        );
        xSemaphoreGive(plugin->lock);

        if (to_drop > 0) {
            if (dropped++ == 0) memcpy(first_dropped, pending.name, sizeof(first_dropped));
            to_drop--;
        } else {
            budget--;
            invoke_event(
                plugin,
                pending.name,
                pending.args,
                pending.arg_count,
                pending.scope,
                NULL,
                NULL,
                true,
                pending.strings,
                pending.string_mask
            );
        }

        free(pending.strings);
        if (pending.instance != NULL) mta_driver_instance_unpin(pending.instance);
    }

    if (plugin->pending_dropped != 0) {
        // The hint read unlocked; the count is the lock holder's.
        xSemaphoreTake(plugin->lock, portMAX_DELAY);
        uint32_t more = plugin->pending_dropped > 1 ? plugin->pending_dropped - 1 : 0;
        plugin->pending_dropped = 0;
        xSemaphoreGive(plugin->lock);
        if (more != 0) MTA_LOGW(TAG, "... and %lu more re-entrant events dropped", (unsigned long)more);
    }

    if (dropped != 0) {
        // Under the lock, as every other error of the plugin is raised.
        xSemaphoreTake(plugin->lock, portMAX_DELAY);
        mta_raise(
            plugin,
            MTA_RT_ERR_CYCLE_DETECTED,
            "events raised from handlers ran %d times in a row; dropped %d (first '%s')",
            MTA_PENDING_EVENTS_BUDGET,
            dropped,
            first_dropped
        );
        xSemaphoreGive(plugin->lock);
    }
}
#endif

// queued: an entry taken from the pending queue (drain_pending), which does not drain the queue
// itself. queued_strings / queued_string_mask: its copied strings (pending_restore_strings); NULL
// and 0 otherwise.
static int invoke_event(
    mta_plugin_t* plugin,
    const char* event,
    mta_arg_t* args,
    uint8_t arg_count,
    mta_scope_t* scope,
    struct mta_driver_instance* instance,
    mta_result_t* result,
    bool queued,
    const char* queued_strings,
    uint8_t queued_string_mask
) {
    int index = -1;

    if (plugin != NULL && event != NULL && scope != NULL) {
        bool permitted = true;

        for (uint16_t i = 0; i < _event_count; i++) {
            if (!strcmp(_events[i].name, event)) {
                permitted = mta_check_permission(plugin, _events[i].permission);
                break;
            }
        }

        if (permitted) index = find_event(plugin, event);
    }

    if (index < 0) {
        if (result != NULL) {
            result->type = MTA_ARG_INT;
            result->val.i = 0;
            result->status = -1;
        }

        return -1;
    }

#if MTA_HAS_RTOS
    if (plugin->lock != NULL) {
        // An event raised from inside a running handler (same task) is queued and dispatched
        // once the current handler has finished, instead of deadlocking or recursing.
        if (xSemaphoreGetMutexHolder(plugin->lock) == xTaskGetCurrentTaskHandle()) {
            // Only the lock holder (this task) adds entries, and makes the queue for the first.
            if (plugin->pending == NULL) {
                plugin->pending = calloc(MTA_PENDING_EVENTS_MAX, sizeof(mta_pending_event_t));
            }

            bool room = plugin->pending != NULL && plugin->pending_count < MTA_PENDING_EVENTS_MAX;

            // An entry for a driver instance holds a pin on it until the entry has run, so the
            // instance cannot be freed meanwhile; no pin (instance being destroyed), no entry.
            if (instance != NULL && room && !mta_driver_instance_pin(instance)) {
                if (result != NULL) {
                    result->type = MTA_ARG_INT;
                    result->val.i = 0;
                    result->status = -1;
                }

                return -1;
            }

            if (room) {
                mta_pending_event_t* pending = &plugin->pending[plugin->pending_count];
                uint8_t count =
                    arg_count < MTA_PENDING_EVENT_ARGS_MAX ? arg_count : MTA_PENDING_EVENT_ARGS_MAX;

                if (pending_set_args(plugin, pending, args, count)) {
                    strncpy(pending->name, event, sizeof(pending->name) - 1);
                    pending->name[sizeof(pending->name) - 1] = '\0';
                    pending->scope = scope;
                    pending->instance = instance;
                    plugin->pending_count++;
                } else {
                    // Rather no event than one with another string.
                    if (plugin->pending_dropped++ == 0) {
                        MTA_LOGW(TAG, "no memory to queue re-entrant event '%s', dropping it", event);
                    }
                    if (instance != NULL) mta_driver_instance_unpin(instance);
                }
            } else if (plugin->pending_dropped++ != 0) {
                // Logged once per drain (drain_pending): a handler raising events in a loop
                // would otherwise log one line for each, at 115200 baud.
            } else if (plugin->pending == NULL) {
                MTA_LOGW(TAG, "no memory for the event queue, dropping event '%s'", event);
            } else {
                MTA_LOGW(TAG, "pending event queue full, dropping re-entrant event '%s'", event);
            }

            if (result != NULL) {
                result->type = MTA_ARG_INT;
                result->val.i = 0;
                result->status = -1;
            }

            return 0;
        }

        xSemaphoreTake(plugin->lock, portMAX_DELAY);
    }

    if (queued_string_mask != 0) {
        pending_restore_strings(plugin, args, arg_count, queued_strings, queued_string_mask);
    }
#else
    (void)queued_strings;
    (void)queued_string_mask;
#endif

    mta_event_def_t* evt = &plugin->events[index];
    int ret = 0;
    _task_depth++;

    notify(plugin, MTA_ACTION_EVENT_ENTER, event, 0);
    mta_init_scope_from_local_vars(plugin, evt->locals, scope);

    if (evt->param_count != 0 &&
        mta_bind_positional_args(
            plugin, scope, evt->params, evt->param_count, args, arg_count, NULL, event
        ) != 0) {
        ret = -1;
    } else {
        for (uint16_t i = 0; i < evt->action_count; i++) {
            int r = mta_execute_action(plugin, &evt->actions[i], scope);
            if (r == 1) break;
            if (r != 0) {
                ret = r;
                break;
            }
        }
    }

    mta_capture_result(plugin, scope, result);

    // Strings interned during the handler are released below; drop references to them from the
    // persistent scope so they cannot dangle.
    for (uint8_t i = 0; i < scope->var_count; i++) {
        mta_arg_t* var = &scope->vars[i];
        if (var->type == MTA_ARG_STRING_REF && var->val.str >= plugin->base_string_count) {
            var->type = MTA_ARG_INT;
            var->val.i = 0;
        }
    }

    mta_string_pool_truncate(&plugin->strings, plugin->base_string_count);
    _task_depth--;

#if MTA_HAS_RTOS
    if (plugin->lock != NULL) {
        xSemaphoreGive(plugin->lock);
        if (!queued) drain_pending(plugin);
    }
#endif

    notify(plugin, MTA_ACTION_EVENT_EXIT, event, ret);
    // With no lock held: the outermost handler of this task (and its plugin's queued events)
    // has returned. A queued one returns into drain_pending(), whose caller comes here after.
    if (!queued) run_deferred(plugin);
    return ret;
}

void mta_result_free(mta_result_t* result) {
    if (result == NULL) return;

    if (result->type == MTA_ARG_STRING_REF && result->val.s != NULL) {
        free(result->val.s);
        result->val.s = NULL;
    }
}
