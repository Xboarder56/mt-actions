/**
 * Plugin JSON loading: metadata, config schema, variables, functions, events and action lists.
 */
#include "mt_actions_internal.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char* TAG __attribute__((unused)) = "mt-actions:parse";

// What the loader takes from the arena needs no more than a pointer's alignment.
_Static_assert(_Alignof(mta_action_t) <= sizeof(void*), "mta_action_t alignment");
_Static_assert(_Alignof(mta_condition_t) <= sizeof(void*), "mta_condition_t alignment");
_Static_assert(_Alignof(mta_arg_t) <= sizeof(void*), "mta_arg_t alignment");
_Static_assert(_Alignof(mta_var_def_t) <= sizeof(void*), "mta_var_def_t alignment");
_Static_assert(_Alignof(mta_event_def_t) <= sizeof(void*), "mta_event_def_t alignment");
_Static_assert(_Alignof(mta_function_def_t) <= sizeof(void*), "mta_function_def_t alignment");
_Static_assert(_Alignof(mta_match_t) <= sizeof(void*), "mta_match_t alignment");

/** Zeroed memory that lives as long as the plugin: from its load arena, or the heap without. */
static void* load_alloc(mta_plugin_t* plugin, size_t size) {
#if MTA_LOAD_ARENA
    void* memory = mta_arena_alloc(&plugin->arena, size, sizeof(void*));
#else
    void* memory = calloc(1, size);
#endif

    if (memory == NULL) plugin->load_failed = true;
    return memory;
}

static char* load_strdup(mta_plugin_t* plugin, const char* text) {
#if MTA_LOAD_ARENA
    size_t size = strlen(text) + 1;
    char* copy = mta_arena_alloc(&plugin->arena, size, 1);
    if (copy != NULL) memcpy(copy, text, size);
#else
    char* copy = strdup(text);
#endif

    if (copy == NULL) plugin->load_failed = true;
    return copy;
}

/**
 * True if memory ran out while the plugin loaded. What is there then has parts missing, and a
 * string that could not be kept has the id of the next one, so that a name can mean another
 * function. The loader gives no plugin rather than that one.
 */
static bool load_incomplete(const mta_plugin_t* plugin) {
#if MTA_HAS_RTOS
    if (plugin->lock == NULL) return true;
#endif

    return plugin->load_failed || plugin->strings.failed;
}

/**
 * Append variable declarations to plugin->globals.
 *
 * Accepts either an array of names (initialized to 0) or an object of name: initial value.
 */
void mta_load_variables(mta_plugin_t* plugin, cJSON* vars) {
    if (plugin == NULL || vars == NULL) return;

    mta_var_def_t* tail = plugin->globals;
    while (tail != NULL && tail->next != NULL) tail = tail->next;

    if (cJSON_IsArray(vars)) {
        for (cJSON* item = vars->child; item != NULL; item = item->next) {
            if (!cJSON_IsString(item) || item->valuestring == NULL) continue;

            mta_var_def_t* var =
                load_alloc(plugin, sizeof(mta_var_def_t) + strlen(item->valuestring) + 1);
            if (var == NULL) return;

            strcpy(var->name, item->valuestring);
            var->next = NULL;
            var->type = MTA_ARG_INT;
            var->value.i = 0;
            var->str = 0;

            if (tail == NULL) {
                plugin->globals = var;
            } else {
                tail->next = var;
            }

            tail = var;
        }
    } else if (cJSON_IsObject(vars)) {
        for (cJSON* item = vars->child; item != NULL; item = item->next) {
            if (item->string == NULL) continue;

            mta_var_def_t* var =
                load_alloc(plugin, sizeof(mta_var_def_t) + strlen(item->string) + 1);
            if (var == NULL) return;

            strcpy(var->name, item->string);
            var->next = NULL;
            var->type = MTA_ARG_INT;
            var->value.i = 0;
            var->str = 0;

            if (cJSON_IsNumber(item)) {
                if (item->valuedouble != (double)item->valueint) {
                    var->type = MTA_ARG_FLOAT;
                    var->value.f = (float)item->valuedouble;
                } else {
                    var->type = MTA_ARG_INT;
                    var->value.i = item->valueint;
                }
            } else if (cJSON_IsString(item)) {
                var->type = MTA_ARG_STRING_REF;
                var->str = mta_string_intern(&plugin->strings, item->valuestring);
            }

            if (tail == NULL) {
                plugin->globals = var;
            } else {
                tail->next = var;
            }

            tail = var;
        }
    }
}

static mta_match_t* load_match(mta_plugin_t* plugin, cJSON* json) {
    mta_match_t* match = load_alloc(plugin, sizeof(mta_match_t));
    if (match == NULL) return NULL;

    cJSON* item = cJSON_GetObjectItem(json, "pid");
    if (item != NULL && cJSON_IsNumber(item)) match->pid = item->valueint;

    item = cJSON_GetObjectItem(json, "vid");
    if (item != NULL && cJSON_IsNumber(item)) match->vid = item->valueint;

    item = cJSON_GetObjectItem(json, "serial");
    if (item != NULL && cJSON_IsNumber(item)) match->serial = item->valueint;

    item = cJSON_GetObjectItem(json, "ble_name");
    if (item != NULL && cJSON_IsString(item) && item->valuestring != NULL) {
        match->ble_name = mta_string_intern(&plugin->strings, item->valuestring);
    }

    item = cJSON_GetObjectItem(json, "ble_name_prefix");
    if (item != NULL && cJSON_IsString(item) && item->valuestring != NULL) {
        match->ble_name_prefix = mta_string_intern(&plugin->strings, item->valuestring);
    }

    return match;
}

/**
 * Copy the base name of a "name[N]" declaration into buf. Returns NULL if it does not fit.
 */
static const char* var_base_name(const char* name, char* buf, size_t size) {
    const char* bracket = strchr(name, '[');
    if (bracket == NULL) return name;

    size_t len = bracket - name;
    if (len >= size) return NULL;

    memcpy(buf, name, len);
    buf[len] = '\0';
    return buf;
}

// The same bytes in both: comparing as numbers would call -0.0 and 0.0 the same.
static bool same_double(double a, double b) {
    return memcmp(&a, &b, sizeof(double)) == 0;
}

/**
 * Copies `text` to *at (if filling) and counts it. A text that would pass `end` is neither
 * copied nor counted, so the caller's count comes out short and the load is refused.
 */
static const char* schema_text(
    const char* text, bool fill, char** at, const char* end, size_t* size
) {
    size_t length = strlen(text) + 1;
    if (fill && (size_t)(end - *at) < length) return NULL;
    *size += length;
    if (!fill) return NULL;

    char* copy = *at;
    memcpy(copy, text, length);
    *at += length;
    return copy;
}

/**
 * Reads one member of the "config" object into `field`. Without `fill` nothing is kept: only
 * the size of its texts is added to *size. Sets *failed if a default could not be copied.
 */
static void load_config_field(
    mta_config_field_t* field,
    cJSON* json,
    bool fill,
    char** at,
    const char* end,
    size_t* size,
    bool* failed
) {
    memset(field, 0, sizeof(*field));
    field->key = schema_text(json->string, fill, at, end, size);

    cJSON* item = cJSON_GetObjectItem(json, "type");

    if (item != NULL && cJSON_IsString(item) && item->valuestring != NULL) {
        const char* type = item->valuestring;

        if (!strcmp(type, "bool")) {
            field->type = MTA_CONFIG_FIELD_BOOL;
        } else if (!strcmp(type, "int")) {
            field->type = MTA_CONFIG_FIELD_INT;
        } else if (!strcmp(type, "string")) {
            field->type = MTA_CONFIG_FIELD_STRING;
        } else {
            field->type = MTA_CONFIG_FIELD_OTHER;
        }
    }

    item = cJSON_GetObjectItem(json, "label");

    if (item != NULL && cJSON_IsString(item) && item->valuestring != NULL) {
        field->label = schema_text(item->valuestring, fill, at, end, size);
    }

    item = cJSON_GetObjectItem(json, "description");

    if (item != NULL && cJSON_IsString(item) && item->valuestring != NULL) {
        field->description = schema_text(item->valuestring, fill, at, end, size);
    }

    item = cJSON_GetObjectItem(json, "min");

    if (item != NULL && cJSON_IsNumber(item)) {
        field->flags |= MTA_CONFIG_FIELD_HAS_MIN;
        field->min = item->valueint;
    }

    item = cJSON_GetObjectItem(json, "max");

    if (item != NULL && cJSON_IsNumber(item)) {
        field->flags |= MTA_CONFIG_FIELD_HAS_MAX;
        field->max = item->valueint;
    }

    item = cJSON_GetObjectItem(json, "default");
    if (item == NULL) return;

    // The plain forms are kept as a value, and only when an item made from that value is the
    // same in every member as a copy of this one. All others are kept as the copy.
    bool plain = item->child == NULL;

    if (plain && (item->type == cJSON_True || item->type == cJSON_False) &&
        item->valuestring == NULL && same_double(item->valuedouble, 0.0)) {
        field->def_kind = MTA_CONFIG_DEFAULT_BOOL;
        field->def.i = item->valueint;
        if (item->type == cJSON_True) field->flags |= MTA_CONFIG_FIELD_DEFAULT_TRUE;
    } else if (plain && item->type == cJSON_Number && item->valuestring == NULL &&
               same_double(item->valuedouble, (double)item->valueint)) {
        field->def_kind = MTA_CONFIG_DEFAULT_INT;
        field->def.i = item->valueint;
    } else if (plain && item->type == cJSON_String && item->valuestring != NULL &&
               item->valueint == 0 && same_double(item->valuedouble, 0.0)) {
        field->def_kind = MTA_CONFIG_DEFAULT_STRING;
        field->def.s = schema_text(item->valuestring, fill, at, end, size);
    } else if (fill) {
        field->def.json = cJSON_Duplicate(item, 1);

        if (field->def.json != NULL) {
            field->def_kind = MTA_CONFIG_DEFAULT_JSON;
        } else {
            *failed = true;
        }
    }
}

static mta_config_schema_t* load_config_schema(cJSON* object, bool* failed) {
    uint32_t count = 0;
    size_t text_size = 0;
    mta_config_field_t scratch;

    for (cJSON* json = object->child; json != NULL; json = json->next) {
        if (json->string == NULL) continue;
        load_config_field(&scratch, json, false, NULL, NULL, &text_size, failed);
        count++;
    }

    size_t fields_size = sizeof(mta_config_schema_t) + (size_t)count * sizeof(mta_config_field_t);
    mta_config_schema_t* schema = malloc(fields_size + text_size);

    if (schema == NULL) {
        *failed = true;
        return NULL;
    }

    schema->field_count = count;
    schema->has_member = object->child != NULL;

    char* at = (char*)schema + fields_size;
    size_t filled = 0;
    uint32_t index = 0;

    const char* end = at + text_size;

    for (cJSON* json = object->child; json != NULL && index < count; json = json->next) {
        if (json->string == NULL) continue;
        load_config_field(&schema->fields[index++], json, true, &at, end, &filled, failed);
    }

    // Both passes read the same members, so they must agree; if not, the block is wrong and
    // the plugin is not loaded (the schema stays attached so mta_plugin_free releases it).
    if (index != count || filled != text_size) {
        MTA_LOGW(
            TAG,
            "config schema passes disagree (%u/%u fields, %u/%u text bytes)",
            (unsigned)index,
            (unsigned)count,
            (unsigned)filled,
            (unsigned)text_size
        );
        if (index < count) schema->field_count = index; // only these were set
        *failed = true;
    }

    return schema;
}

void mta_config_schema_free(mta_config_schema_t* schema) {
    if (schema == NULL) return;

    for (uint32_t i = 0; i < schema->field_count; i++) {
        mta_config_field_t* field = &schema->fields[i];
        if (field->def_kind == MTA_CONFIG_DEFAULT_JSON) cJSON_Delete(field->def.json);
    }

    free(schema);
}

/** A new item with the field's default, as a copy of the "default" member was. NULL if none. */
static cJSON* config_default_item(const mta_config_field_t* field) {
    cJSON* item = NULL;

    switch (field->def_kind) {
    case MTA_CONFIG_DEFAULT_BOOL:
        item = cJSON_CreateBool((field->flags & MTA_CONFIG_FIELD_DEFAULT_TRUE) != 0);
        if (item != NULL) item->valueint = field->def.i;
        break;

    case MTA_CONFIG_DEFAULT_INT:
        item = cJSON_CreateNumber((double)field->def.i);
        break;

    case MTA_CONFIG_DEFAULT_STRING:
        item = cJSON_CreateString(field->def.s);
        break;

    case MTA_CONFIG_DEFAULT_JSON:
        item = cJSON_Duplicate(field->def.json, 1);
        break;

    default:
        break;
    }

    return item;
}

/** False if the field has a default and it could not be added. */
static bool config_add_default(cJSON* config, const mta_config_field_t* field) {
    if (field->def_kind == MTA_CONFIG_DEFAULT_NONE) return true;

    cJSON* item = config_default_item(field);
    if (item == NULL) return false;
    if (cJSON_AddItemToObject(config, field->key, item)) return true;

    cJSON_Delete(item);
    return false;
}

// What the settings list shows as the default: the "default" member if it has the field's type.
static bool config_default_bool(const mta_config_field_t* field) {
    if (field->def_kind == MTA_CONFIG_DEFAULT_BOOL) {
        return (field->flags & MTA_CONFIG_FIELD_DEFAULT_TRUE) != 0;
    }

    if (field->def_kind != MTA_CONFIG_DEFAULT_JSON) return false;
    return cJSON_IsBool(field->def.json) && cJSON_IsTrue(field->def.json);
}

static int config_default_int(const mta_config_field_t* field) {
    if (field->def_kind == MTA_CONFIG_DEFAULT_INT) return field->def.i;
    if (field->def_kind != MTA_CONFIG_DEFAULT_JSON) return 0;
    return cJSON_IsNumber(field->def.json) ? field->def.json->valueint : 0;
}

static const char* config_default_string(const mta_config_field_t* field) {
    if (field->def_kind == MTA_CONFIG_DEFAULT_STRING) return field->def.s;
    if (field->def_kind != MTA_CONFIG_DEFAULT_JSON) return NULL;
    return cJSON_IsString(field->def.json) ? field->def.json->valuestring : NULL;
}

// As cJSON_GetObjectItem compares keys: without regard to case.
static bool same_key(const char* a, const char* b) {
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;

    for (; tolower(*x) == tolower(*y); x++, y++) {
        if (*x == '\0') return true;
    }

    return false;
}

/** The first field with this key, as cJSON_GetObjectItem found it in the object. */
static const mta_config_field_t* config_find_field(
    const mta_config_schema_t* schema, const char* key
) {
    if (schema == NULL || key == NULL) return NULL;

    for (uint32_t i = 0; i < schema->field_count; i++) {
        if (same_key(key, schema->fields[i].key)) return &schema->fields[i];
    }

    return NULL;
}

/**
 * Sets plugin->config: the user's values (may be NULL) on top of the schema's defaults. False if
 * memory ran out, in which case values are missing.
 */
static bool config_build(mta_plugin_t* plugin, cJSON* user_config) {
    if (plugin->config != NULL) {
        cJSON_Delete(plugin->config);
        plugin->config = NULL;
    }

    const mta_config_schema_t* schema = plugin->config_schema;
    cJSON* config = cJSON_CreateObject();
    if (config == NULL) return false;

    if (schema == NULL) {
        // No schema: take the user config verbatim.
        if (user_config != NULL) {
            cJSON_Delete(config);
            config = cJSON_Duplicate(user_config, 1);
        }

        plugin->config = config;
        return config != NULL;
    }

    bool complete = true;

    for (uint32_t i = 0; i < schema->field_count; i++) {
        const mta_config_field_t* field = &schema->fields[i];
        if (field->type == MTA_CONFIG_FIELD_UNTYPED) continue;

        const char* key = field->key;
        cJSON* value = user_config ? cJSON_GetObjectItem(user_config, key) : NULL;
        bool added;

        if (value == NULL) {
            added = config_add_default(config, field);
        } else if (field->type == MTA_CONFIG_FIELD_BOOL && cJSON_IsBool(value)) {
            added = cJSON_AddBoolToObject(config, key, cJSON_IsTrue(value)) != NULL;
        } else if (field->type == MTA_CONFIG_FIELD_INT && cJSON_IsNumber(value)) {
            added = cJSON_AddNumberToObject(config, key, (double)value->valueint) != NULL;
        } else if (field->type == MTA_CONFIG_FIELD_STRING && cJSON_IsString(value)) {
            added = cJSON_AddStringToObject(config, key, value->valuestring) != NULL;
        } else {
            added = config_add_default(config, field);
        }

        if (!added) complete = false;
    }

    plugin->config = config;
    return complete;
}

static void load_abandon(mta_plugin_t* plugin) {
    MTA_LOGW(
        TAG,
        "Plugin '%s' not loaded: out of memory or over a limit",
        plugin->name ? plugin->name : "?"
    );
    mta_plugin_free(plugin);
    free(plugin);
}

// The members of a plugin's top-level object that the loader reads, in the order it reads them.
// The order is part of the result: string ids are handed out as the texts are met.
const char* const MTA_LOAD_SECTION_KEYS[MTA_LOAD_SECTION_COUNT] = {
    [MTA_LOAD_DISPLAY_NAME] = "display_name", [MTA_LOAD_NAME] = "name",
    [MTA_LOAD_TYPE] = "type",                 [MTA_LOAD_DESCRIPTION] = "description",
    [MTA_LOAD_PERMISSIONS] = "permissions",   [MTA_LOAD_CONFIG] = "config",
    [MTA_LOAD_MATCH] = "match",               [MTA_LOAD_FUNCTIONS] = "functions",
    [MTA_LOAD_VARIABLES] = "variables",       [MTA_LOAD_EVENTS] = "events",
};

mta_plugin_t* mta_load_begin(void) {
    mta_plugin_t* plugin = calloc(1, sizeof(mta_plugin_t));
    if (plugin == NULL) return NULL;

    mta_plugin_init(plugin);

#if MTA_LOAD_ARENA
    // Until the load is done, the texts of new strings come from the arena.
    plugin->strings.arena = &plugin->arena;
#endif

    // String id 0 is always "", so a 0 id means "unset".
    mta_string_intern(&plugin->strings, "");
    return plugin;
}

void mta_load_section(mta_plugin_t* plugin, mta_load_section_t section, cJSON* item) {
    switch (section) {
    case MTA_LOAD_DISPLAY_NAME: {
        const char* display_name = "<untitled>";
        if (cJSON_IsString(item) && item->valuestring != NULL) display_name = item->valuestring;
        plugin->display_name = mta_string_intern(&plugin->strings, display_name);
        break;
    }

    case MTA_LOAD_NAME:
        if (item != NULL && cJSON_IsString(item)) {
            plugin->name = load_strdup(plugin, item->valuestring);
        }
        break;

    case MTA_LOAD_TYPE:
        if (item != NULL && cJSON_IsString(item)) {
            plugin->type = load_strdup(plugin, item->valuestring);
        }
        break;

    case MTA_LOAD_DESCRIPTION:
        if (item != NULL && cJSON_IsString(item)) {
            plugin->description = load_strdup(plugin, item->valuestring);
        }
        break;

    case MTA_LOAD_PERMISSIONS:
        if (item != NULL && cJSON_IsArray(item)) {
            plugin->permissions = cJSON_Duplicate(item, 1);
            if (plugin->permissions == NULL) plugin->load_failed = true;
        }
        break;

    case MTA_LOAD_CONFIG:
        if (item != NULL && cJSON_IsObject(item)) {
            plugin->config_schema = load_config_schema(item, &plugin->load_failed);
        }
        break;

    case MTA_LOAD_MATCH:
        if (item != NULL) {
            mta_match_t* match = load_match(plugin, item);
            if (match != NULL) plugin->match = match;
        }
        break;

    case MTA_LOAD_VARIABLES:
        if (item != NULL) mta_load_variables(plugin, item);
        break;

    default:
        // The functions and events go member by member: mta_load_callables_begin().
        break;
    }
}

bool mta_load_callables_begin(mta_plugin_t* plugin, mta_load_section_t section, size_t count) {
    bool functions = section == MTA_LOAD_FUNCTIONS;

    if (count > UINT16_MAX) {
        MTA_LOGW(
            TAG, "%u %s, at most %u", (unsigned)count, functions ? "functions" : "events", UINT16_MAX
        );
        plugin->load_failed = true;
        return false;
    }

    if (count == 0) return false;

    if (functions) {
        plugin->functions = load_alloc(plugin, count * sizeof(mta_function_def_t));

        if (plugin->functions == NULL) {
            plugin->function_count = 0;
            plugin->function_capacity = 0;
            return false;
        }

        plugin->function_count = count;
        plugin->function_capacity = count;
    } else {
        plugin->events = load_alloc(plugin, count * sizeof(mta_event_def_t));

        if (plugin->events == NULL) {
            plugin->event_count = 0;
            plugin->event_capacity = 0;
            return false;
        }

        plugin->event_count = count;
        plugin->event_capacity = count;
    }

    return true;
}

void mta_load_callable(
    mta_plugin_t* plugin, mta_load_section_t section, uint16_t index, cJSON* member
) {
    if (section == MTA_LOAD_FUNCTIONS) {
        mta_function_def_t* def = &plugin->functions[index];
        def->name = mta_string_intern(&plugin->strings, member->string);
        def->reserved = 0;
        mta_parse_callable_body(
            plugin,
            member,
            &def->actions,
            &def->action_count,
            &def->locals,
            &def->params,
            &def->param_count
        );
    } else {
        mta_event_def_t* def = &plugin->events[index];
        def->name = mta_string_intern(&plugin->strings, member->string);
        mta_parse_callable_body(
            plugin,
            member,
            &def->actions,
            &def->action_count,
            &def->locals,
            &def->params,
            &def->param_count
        );
    }
}

void mta_load_discard(mta_plugin_t* plugin) {
    plugin->strings.arena = NULL;
    mta_plugin_free(plugin);
    free(plugin);
}

mta_plugin_t* mta_load_finish(mta_plugin_t* plugin) {
    // Pre-intern names the runtime always needs so they live in the persistent part of the pool.
    mta_string_intern(&plugin->strings, MTA_RETURN_VAR);
    mta_string_intern(&plugin->strings, MTA_STATUS_VAR);
    mta_string_intern(&plugin->strings, "arg");

    char buf[128];

    for (mta_var_def_t* var = plugin->globals; var != NULL; var = var->next) {
        const char* name = var_base_name(var->name, buf, sizeof(buf));
        if (name != NULL) mta_string_intern(&plugin->strings, name);
    }

    plugin->base_string_count = plugin->strings.count;
    plugin->strings.arena = NULL;

    if (load_incomplete(plugin)) {
        load_abandon(plugin);
        return NULL;
    }

    // No more persistent strings. Their texts never move or get freed before the plugin, unlike
    // the pool's pointer array, which mta_string_intern can realloc while a handler runs. Lookups
    // made without the plugin lock (event names, BLE match, display name) use these texts.
    for (uint16_t i = 0; i < plugin->event_count; i++) {
        plugin->events[i].name_str = mta_string_get(&plugin->strings, plugin->events[i].name);
    }

    if (plugin->match != NULL) {
        mta_match_t* m = plugin->match;
        if (m->ble_name != 0) m->ble_name_str = mta_string_get(&plugin->strings, m->ble_name);
        if (m->ble_name_prefix != 0) {
            m->ble_name_prefix_str = mta_string_get(&plugin->strings, m->ble_name_prefix);
        }
    }

    plugin->display_name_str = mta_string_get(&plugin->strings, plugin->display_name);

    // Locals that shadow a plugin global would silently break global propagation.
    for (uint16_t i = 0; i < plugin->function_count; i++) {
        for (mta_var_def_t* local = plugin->functions[i].locals; local != NULL;
             local = local->next) {
            for (mta_var_def_t* global = plugin->globals; global != NULL; global = global->next) {
                const char* name = global->name;
                const char* bracket = strchr(name, '[');

                if (bracket != NULL && (size_t)(bracket - name) < sizeof(buf)) {
                    memcpy(buf, name, bracket - name);
                    buf[bracket - name] = '\0';
                    name = buf;
                }

                if (!strcmp(local->name, name)) {
                    const char* fn_name =
                        mta_string_get(&plugin->strings, plugin->functions[i].name);
                    mta_raise(
                        plugin,
                        MTA_RT_ERR_NONE,
                        "function '%s': var '$%s' shadows plugin-level global",
                        fn_name ? fn_name : "?",
                        local->name
                    );
                }
            }
        }
    }

    if (plugin->config_schema != NULL && !config_build(plugin, NULL)) {
        load_abandon(plugin);
        return NULL;
    }

    return plugin;
}

void mta_load_plugin(mta_plugin_t** out, cJSON* root) {
    if (out == NULL || root == NULL) return;

    *out = NULL;
    mta_plugin_t* plugin = mta_load_begin();
    if (plugin == NULL) return;

    for (int section = 0; section < MTA_LOAD_SECTION_COUNT; section++) {
        cJSON* item = cJSON_GetObjectItem(root, MTA_LOAD_SECTION_KEYS[section]);

        if (section != MTA_LOAD_FUNCTIONS && section != MTA_LOAD_EVENTS) {
            mta_load_section(plugin, section, item);
            continue;
        }

        if (item == NULL || !cJSON_IsObject(item)) continue;

        size_t count = 0;
        for (cJSON* member = item->child; member != NULL; member = member->next) count++;
        if (!mta_load_callables_begin(plugin, section, count)) continue;

        uint16_t i = 0;
        for (cJSON* member = item->child; member != NULL; member = member->next, i++) {
            mta_load_callable(plugin, section, i, member);
        }
    }

    *out = mta_load_finish(plugin);
}

/**
 * Parse a function / event body.
 *
 * A body is either an action list directly, or an object with "actions", optional "vars"
 * (locals) and optional "args" (positional parameter names).
 */
void mta_parse_callable_body(
    mta_plugin_t* plugin,
    cJSON* body,
    mta_action_t** actions,
    uint16_t* action_count,
    mta_var_def_t** locals,
    uint16_t** params,
    uint8_t* param_count
) {
    *actions = NULL;
    *action_count = 0;
    if (locals != NULL) *locals = NULL;
    if (params != NULL) *params = NULL;
    if (param_count != NULL) *param_count = 0;

    if (params != NULL && param_count != NULL) {
        cJSON* args = cJSON_GetObjectItem(body, "args");

        if (args != NULL && cJSON_IsArray(args)) {
            int count = cJSON_GetArraySize(args);

            if (count >= 1 && count <= 255) {
                uint16_t* names = load_alloc(plugin, count * sizeof(uint16_t));

                if (names != NULL) {
                    uint16_t* name = names;

                    for (cJSON* arg = args->child; arg != NULL; arg = arg->next, name++) {
                        if (!cJSON_IsString(arg) || arg->valuestring == NULL) {
                            *name = 0;
                            continue;
                        }

                        const char* str = arg->valuestring;
                        if (str[0] == '$') str++;
                        *name = mta_string_intern(&plugin->strings, str);
                    }

                    *params = names;
                    *param_count = count;
                }
            }
        }
    }

    cJSON* list = cJSON_GetObjectItem(body, "actions");

    if (list == NULL) {
        *action_count = mta_parse_action_list(plugin, actions, body);
        return;
    }

    *action_count = mta_parse_action_list(plugin, actions, list);

    if (locals == NULL) return;

    cJSON* vars = cJSON_GetObjectItem(body, "vars");
    if (vars == NULL) return;

    // Load locals through the globals list, then detach the newly appended tail.
    mta_var_def_t* tail = plugin->globals;
    while (tail != NULL && tail->next != NULL) tail = tail->next;

    mta_load_variables(plugin, vars);

    if (tail == NULL) {
        *locals = plugin->globals;
        plugin->globals = NULL;
    } else {
        *locals = tail->next;
        tail->next = NULL;
    }
}

void mta_plugin_set_config(mta_plugin_t* plugin, cJSON* user_config) {
    if (plugin == NULL) return;
    (void)config_build(plugin, user_config);
}

const char* mta_plugin_get_name(mta_plugin_t* plugin) {
    if (plugin == NULL) return NULL;
    return plugin->name;
}

const char* mta_plugin_get_display_name(mta_plugin_t* plugin) {
    if (plugin == NULL) return NULL;

    const char* name = plugin->display_name_str;
    if (name == NULL || name[0] == '\0') return plugin->name;
    return name;
}

const char* mta_plugin_get_type(mta_plugin_t* plugin) {
    if (plugin == NULL) return NULL;
    return plugin->type;
}

const char* mta_plugin_get_description(mta_plugin_t* plugin) {
    if (plugin == NULL) return NULL;
    return plugin->description;
}

cJSON* mta_plugin_get_permissions(mta_plugin_t* plugin) {
    if (plugin == NULL) return NULL;
    return plugin->permissions;
}

bool mta_plugin_has_config_schema(mta_plugin_t* plugin) {
    if (plugin == NULL || plugin->config_schema == NULL) return false;
    return plugin->config_schema->has_member;
}

bool mta_plugin_get_config_value(
    mta_plugin_t* plugin, const char* key, mta_config_value_t* out_value
) {
    if (plugin == NULL || key == NULL || out_value == NULL) return false;
    if (plugin->config == NULL) return false;

    cJSON* item = cJSON_GetObjectItem(plugin->config, key);
    if (item == NULL) return false;

    if (cJSON_IsBool(item)) {
        out_value->type = MTA_CONFIG_TYPE_BOOL;
        out_value->value.bool_value = cJSON_IsTrue(item) != 0;
        return true;
    }

    if (cJSON_IsNumber(item)) {
        out_value->type = MTA_CONFIG_TYPE_INT;
        out_value->value.int_value = item->valueint;
        return true;
    }

    if (cJSON_IsString(item)) {
        out_value->type = MTA_CONFIG_TYPE_STRING;
        out_value->value.string_value = item->valuestring;
        return true;
    }

    return false;
}

bool mta_plugin_set_config_value(
    mta_plugin_t* plugin, const char* key, const mta_config_value_t* value
) {
    if (plugin == NULL || key == NULL || value == NULL) return false;
    if (plugin->config == NULL) return false;

    // Enforce the schema type when the field is declared.
    const mta_config_field_t* field = config_find_field(plugin->config_schema, key);

    if (field != NULL) {
        mta_config_type_t given = value->type;
        if (field->type == MTA_CONFIG_FIELD_BOOL && given != MTA_CONFIG_TYPE_BOOL) return false;
        if (field->type == MTA_CONFIG_FIELD_INT && given != MTA_CONFIG_TYPE_INT) return false;
        if (field->type == MTA_CONFIG_FIELD_STRING && given != MTA_CONFIG_TYPE_STRING) return false;
    }

    cJSON_DeleteItemFromObject(plugin->config, key);

    switch (value->type) {
    case MTA_CONFIG_TYPE_BOOL:
        cJSON_AddBoolToObject(plugin->config, key, value->value.bool_value);
        return true;

    case MTA_CONFIG_TYPE_INT:
        cJSON_AddNumberToObject(plugin->config, key, (double)value->value.int_value);
        return true;

    case MTA_CONFIG_TYPE_STRING:
        if (value->value.string_value != NULL) {
            cJSON_AddStringToObject(plugin->config, key, value->value.string_value);
        }
        return true;
    }

    return false;
}

cJSON* mta_plugin_serialize_config(mta_plugin_t* plugin) {
    if (plugin == NULL || plugin->config == NULL) return NULL;
    return cJSON_Duplicate(plugin->config, 1);
}

const char* mta_plugin_get_match_ble_name(mta_plugin_t* plugin) {
    if (plugin == NULL || plugin->match == NULL) return NULL;
    return plugin->match->ble_name_str;
}

const char* mta_plugin_get_match_ble_name_prefix(mta_plugin_t* plugin) {
    if (plugin == NULL || plugin->match == NULL) return NULL;
    return plugin->match->ble_name_prefix_str;
}

void mta_plugin_iterate_config_fields(
    mta_plugin_t* plugin, mta_config_field_iterator_t iterator, void* user_data
) {
    if (plugin == NULL || iterator == NULL || plugin->config_schema == NULL) return;

    const mta_config_schema_t* schema = plugin->config_schema;
    cJSON* config = plugin->config;

    for (uint32_t i = 0; i < schema->field_count; i++) {
        const mta_config_field_t* field = &schema->fields[i];
        if (field->type == MTA_CONFIG_FIELD_UNTYPED) continue;

        mta_config_field_info_t info;
        memset(&info, 0, sizeof(info));
        info.field_name = field->key;
        info.label = field->label;
        info.description = field->description;

        info.has_min = (field->flags & MTA_CONFIG_FIELD_HAS_MIN) != 0;
        info.min = field->min;
        info.has_max = (field->flags & MTA_CONFIG_FIELD_HAS_MAX) != 0;
        info.max = field->max;

        cJSON* cur = config ? cJSON_GetObjectItem(config, field->key) : NULL;

        if (field->type == MTA_CONFIG_FIELD_BOOL) {
            bool d = config_default_bool(field);
            info.type = MTA_CONFIG_TYPE_BOOL;
            info.default_value.type = MTA_CONFIG_TYPE_BOOL;
            info.default_value.value.bool_value = d;
            info.current_value.type = MTA_CONFIG_TYPE_BOOL;
            info.current_value.value.bool_value =
                (cur != NULL && cJSON_IsBool(cur)) ? cJSON_IsTrue(cur) != 0 : d;
        } else if (field->type == MTA_CONFIG_FIELD_INT) {
            int d = config_default_int(field);
            info.type = MTA_CONFIG_TYPE_INT;
            info.default_value.type = MTA_CONFIG_TYPE_INT;
            info.default_value.value.int_value = d;
            info.current_value.type = MTA_CONFIG_TYPE_INT;
            info.current_value.value.int_value =
                (cur != NULL && cJSON_IsNumber(cur)) ? cur->valueint : d;
        } else if (field->type == MTA_CONFIG_FIELD_STRING) {
            const char* d = config_default_string(field);
            info.type = MTA_CONFIG_TYPE_STRING;
            info.default_value.type = MTA_CONFIG_TYPE_STRING;
            info.default_value.value.string_value = d;
            info.current_value.type = MTA_CONFIG_TYPE_STRING;
            info.current_value.value.string_value =
                (cur != NULL && cJSON_IsString(cur)) ? cur->valuestring : d;
        } else {
            continue;
        }

        iterator(&info, user_data);
    }
}

static mta_condition_type_t control_type(const char* name, bool* is_control) {
    *is_control = true;
    if (!strcmp(name, "if")) return MTA_CONDITION_IF;
    if (!strcmp(name, "while")) return MTA_CONDITION_WHILE;
    if (!strcmp(name, "unless")) return MTA_CONDITION_UNLESS;
    *is_control = false;
    return MTA_CONDITION_IF;
}

/**
 * Initialize one action from `name` and its argument / condition JSON, plus an optional
 * "to" capture taken from `container`.
 */
static void parse_action(
    mta_plugin_t* plugin, mta_action_t* action, const char* name, cJSON* value, cJSON* container
) {
    bool is_control;
    mta_condition_type_t type = control_type(name, &is_control);

    if (is_control) {
        action->condition = mta_parse_condition(plugin, value, type);
    } else {
        mta_parse_action_args(plugin, action, value);
    }

    cJSON* to = cJSON_GetObjectItem(container, "to");

    if (to != NULL && cJSON_IsString(to)) {
        const char* capture = to->valuestring;
        if (capture != NULL && capture[0] == '$') capture++;
        if (capture == NULL) capture = "";
        action->capture = mta_string_intern(&plugin->strings, capture);
    }
}

/**
 * Parse an action list. Accepts an array of single-key objects ([{"fn": args}, ...]) or an
 * object whose keys are called in order ({"fn": args, ...}).
 */
uint16_t mta_parse_action_list(mta_plugin_t* plugin, mta_action_t** out, cJSON* json) {
    size_t count = 0;

    if (plugin == NULL || json == NULL) goto empty;

    if (cJSON_IsArray(json) || cJSON_IsObject(json)) {
        for (cJSON* item = json->child; item != NULL; item = item->next) count++;
    } else {
        goto empty;
    }

    if (count == 0) goto empty;

    // The counts are uint16_t: a longer list is refused, with the plugin.
    if (count > UINT16_MAX) {
        MTA_LOGW(TAG, "%u actions in one list, at most %u", (unsigned)count, UINT16_MAX);
        plugin->load_failed = true;
        goto empty;
    }

    mta_action_t* actions = load_alloc(plugin, count * sizeof(mta_action_t));
    if (actions == NULL) goto empty;

    uint16_t index = 0;

    if (cJSON_IsArray(json)) {
        for (cJSON* item = json->child; item != NULL && index < count; item = item->next) {
            if (cJSON_IsString(item)) {
                mta_raise(
                    plugin,
                    MTA_RT_ERR_NONE,
                    "Bare-string action '%s' is not valid; use {\"%s\": []}",
                    item->valuestring,
                    item->valuestring
                );
                continue;
            }

            cJSON* call = cJSON_IsObject(item) ? item->child : NULL;

            if (call != NULL && call->string != NULL) {
                mta_action_t* action = &actions[index];
                action->function = mta_string_intern(&plugin->strings, call->string);
                action->args = NULL;
                action->arg_count = 0;
                action->condition = NULL;
                action->capture = 0;
                parse_action(plugin, action, call->string, call, item);
            }

            index++;
        }
    } else if (cJSON_IsObject(json)) {
        for (cJSON* item = json->child; item != NULL && index < count; item = item->next) {
            if (item->string == NULL) continue;

            mta_action_t* action = &actions[index];
            action->function = mta_string_intern(&plugin->strings, item->string);
            action->condition = NULL;
            action->capture = 0;
            parse_action(plugin, action, item->string, item, json);
            index++;
        }
    }

    *out = actions;
    return index;

empty:
    *out = NULL;
    return 0;
}

static const char* const COMPARISON_OPS[] = {
    "eq", "neq", "lt", "lte", "gt", "gte", "strcmp", NULL,
};

/**
 * Parse an if / unless / while block:
 *   { "all": [...], "any": [...], "none": [...], "then": [...], "else": [...] }
 * or the shorthand { "<op>": [a, b], "then": [...] } with a single comparison operator.
 */
mta_condition_t* mta_parse_condition(mta_plugin_t* plugin, cJSON* json, mta_condition_type_t type) {
    if (plugin == NULL || json == NULL) return NULL;

    mta_condition_t* cond = load_alloc(plugin, sizeof(mta_condition_t));
    if (cond == NULL) return NULL;

    cond->type = type;
    cond->all = NULL;
    cond->any = NULL;
    cond->none = NULL;
    cond->then_actions = NULL;
    cond->else_actions = NULL;
    cond->all_count = 0;
    cond->any_count = 0;
    cond->none_count = 0;
    cond->then_count = 0;
    cond->else_count = 0;

    cJSON* all = cJSON_GetObjectItem(json, "all");
    if (all != NULL) cond->all_count = mta_parse_action_list(plugin, &cond->all, all);

    cJSON* any = cJSON_GetObjectItem(json, "any");
    if (any != NULL) cond->any_count = mta_parse_action_list(plugin, &cond->any, any);

    cJSON* none = cJSON_GetObjectItem(json, "none");
    if (none != NULL) cond->none_count = mta_parse_action_list(plugin, &cond->none, none);

    if (all == NULL && any == NULL) {
        if (none == NULL) {
            const char* ops[sizeof(COMPARISON_OPS) / sizeof(COMPARISON_OPS[0])];
            cJSON* args = NULL;
            const char* op = NULL;
            int found = 0;

            memcpy(ops, COMPARISON_OPS, sizeof(ops));

            for (const char** p = ops; *p != NULL; p++) {
                cJSON* item = cJSON_GetObjectItem(json, *p);
                if (item != NULL) {
                    found++;
                    args = item;
                    op = *p;
                }
            }

            if (found > 1) {
                MTA_LOGW(TAG, "Multiple comparison operators in condition without explicit combinator");
            }

            if (args != NULL && op != NULL) {
                mta_action_t* action = load_alloc(plugin, sizeof(mta_action_t));
                cond->all = action;

                if (action != NULL) {
                    action->function = mta_string_intern(&plugin->strings, op);
                    action->condition = NULL;
                    action->capture = 0;
                    action->args = NULL;
                    action->arg_count = 0;
                    mta_parse_action_args(plugin, action, args);
                    cond->all_count = 1;
                }
            }
        }
    } else if (all != NULL && (any != NULL || none != NULL)) {
        MTA_LOGW(TAG, "Multiple combinators (all/any/none) at same level - using 'all' only");
    }

    cJSON* then_json = cJSON_GetObjectItem(json, "then");
    if (then_json != NULL) {
        cond->then_count = mta_parse_action_list(plugin, &cond->then_actions, then_json);
    }

    cJSON* else_json = cJSON_GetObjectItem(json, "else");
    if (else_json != NULL) {
        cond->else_count = mta_parse_action_list(plugin, &cond->else_actions, else_json);
    }

    return cond;
}

static void parse_literal(mta_plugin_t* plugin, mta_arg_t* arg, cJSON* json) {
    if (cJSON_IsNumber(json)) {
        if (json->valuedouble != (double)json->valueint) {
            arg->type = MTA_ARG_FLOAT;
            arg->val.f = (float)json->valuedouble;
        } else {
            arg->type = MTA_ARG_INT;
            arg->val.i = json->valueint;
        }
    } else if (cJSON_IsString(json)) {
        const char* str = json->valuestring;

        if (str != NULL && str[0] == '$') {
            arg->type = MTA_ARG_VAR_REF;
        } else {
            arg->type = MTA_ARG_STRING_REF;
            if (str == NULL) str = "";
        }

        arg->val.str = mta_string_intern(&plugin->strings, str);
    } else {
        arg->type = MTA_ARG_INT;
        arg->val.i = 0;
    }
}

/**
 * Parse call arguments: an array of literals, or a single literal. Objects yield no args.
 * Strings starting with '$' are variable references.
 */
void mta_parse_action_args(mta_plugin_t* plugin, mta_action_t* action, cJSON* json) {
    if (plugin == NULL || action == NULL || json == NULL) goto none;

    if (cJSON_IsArray(json)) {
        int count = cJSON_GetArraySize(json);
        if (count <= 0) goto none;

        // arg_count is a uint8_t: a longer list is not cut short but refused, with the plugin.
        if (count > UINT8_MAX) {
            MTA_LOGW(TAG, "%d arguments in one call, at most %d", count, UINT8_MAX);
            plugin->load_failed = true;
            goto none;
        }

        action->args = load_alloc(plugin, (size_t)count * sizeof(mta_arg_t));
        if (action->args == NULL) goto empty;
        action->arg_count = (uint8_t)count;

        int i = 0;
        for (cJSON* item = json->child; item != NULL && i < count; item = item->next, i++) {
            action->args[i].name = 0;
            parse_literal(plugin, &action->args[i], item);
        }

        return;
    }

    if (cJSON_IsObject(json)) goto none;

    action->args = load_alloc(plugin, sizeof(mta_arg_t));
    if (action->args == NULL) goto empty;

    action->args[0].name = 0;
    action->arg_count = 1;
    parse_literal(plugin, &action->args[0], json);
    return;

none:
    if (action != NULL) action->args = NULL;
empty:
    if (action != NULL) action->arg_count = 0;
}
