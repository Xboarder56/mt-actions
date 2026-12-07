/**
 * The part-by-part loader against the whole-tree loader: mta_load_plugin_stream() must give the
 * plugin that cJSON_ParseWithLength() + mta_load_plugin() give, for any text, and must leave
 * nothing allocated when it gives none.
 *
 * For each plugin file:
 *   same      the two loaders' plugins are the same (every field, string id and text)
 *   cut       the file cut short at every length
 *   damage    the file with bytes changed, removed, doubled or added (seeded, repeatable)
 *   shapes    texts cJSON reads in ways of its own (duplicate and odd-case names, escapes in
 *             names, a byte order mark, text after the object, values of the wrong kind)
 *   memory    every allocation of a part-by-part load failing in turn
 *   reads     every read of a part-by-part load failing in turn
 *   depth     the nesting limit
 *
 * build: make -C test streamtest [streamtest-arena]
 * run:   test/build/streamtest [-n damage-rounds] plugin.json...
 */
#include "cJSON.h"
#include "mt_actions_internal.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern long st_live, st_calls, st_fail_in;

static int _fails = 0, _checks = 0;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        _checks++;                                                                                 \
        if (!(cond)) {                                                                             \
            _fails++;                                                                              \
            if (_fails <= 40) {                                                                    \
                printf("  FAIL %s:%d: ", __FILE__, __LINE__);                                      \
                printf(__VA_ARGS__);                                                               \
                printf("\n");                                                                      \
            }                                                                                      \
        }                                                                                          \
    } while (0)

// ---- a plugin written out in full ---------------------------------------------------------------

typedef struct {
    char* text;
    size_t size, room;
} dump_t;

/**
 * Room for `more` bytes and a NUL after the text. The test's own allocations go through the
 * counting allocator too, so the one made to fail (memory_and_reads) can be this one: the text
 * is then kept as it is, without what was to be added. Such a text is one the test throws away
 * (an error reported while allocations fail), or one that differs from what it is compared with.
 */
static bool room_for(dump_t* d, size_t more) {
    if (d->size + more + 1 <= d->room) return true;
    size_t room = (d->room + more + 1) * 2;
    char* text = realloc(d->text, room);
    if (text == NULL) return false;
    d->text = text;
    d->room = room;
    return true;
}

static void put(dump_t* d, const char* fmt, ...) {
    va_list ap;
    char line[512];
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(line)) n = sizeof(line) - 1;
    if (!room_for(d, n)) return;
    memcpy(d->text + d->size, line, n + 1);
    d->size += n;
}

static void put_text(dump_t* d, const char* label, const char* text) {
    put(d, "%s=", label);
    if (text == NULL) {
        put(d, "(null)\n");
        return;
    }
    // Any length: not through put()'s line.
    size_t n = strlen(text);
    if (!room_for(d, n + 1)) return;
    memcpy(d->text + d->size, text, n);
    d->size += n;
    d->text[d->size++] = '\n';
    d->text[d->size] = '\0';
}

static void put_json(dump_t* d, const char* label, const cJSON* json) {
    if (json == NULL) {
        put(d, "%s=(none)\n", label);
        return;
    }
    char* text = cJSON_PrintUnformatted(json);
    put_text(d, label, text);
    put_text(d, " named", json->string);
    cJSON_free(text);
}

static void put_vars(dump_t* d, const char* label, const mta_var_def_t* var) {
    for (; var != NULL; var = var->next) {
        put(d, "%s %s type=%d str=%d bits=%08x\n", label, var->name, var->type, var->str,
            (unsigned)var->value.i);
    }
}

static void put_actions(dump_t* d, int indent, const char* label, const mta_action_t* a, int n);

static void put_condition(dump_t* d, int indent, const mta_condition_t* c) {
    put(d, "%*scond type=%d counts=%d,%d,%d,%d,%d\n", indent, "", c->type, c->all_count,
        c->any_count, c->none_count, c->then_count, c->else_count);
    put_actions(d, indent + 1, "all", c->all, c->all_count);
    put_actions(d, indent + 1, "any", c->any, c->any_count);
    put_actions(d, indent + 1, "none", c->none, c->none_count);
    put_actions(d, indent + 1, "then", c->then_actions, c->then_count);
    put_actions(d, indent + 1, "else", c->else_actions, c->else_count);
}

static void put_actions(dump_t* d, int indent, const char* label, const mta_action_t* a, int n) {
    if (a == NULL) {
        if (n != 0) put(d, "%*s%s: NULL with count %d\n", indent, "", label, n);
        return;
    }
    for (int i = 0; i < n; i++) {
        put(d, "%*s%s[%d] fn=%d capture=%d args=%d:", indent, "", label, i, a[i].function,
            a[i].capture, a[i].arg_count);
        for (int k = 0; k < a[i].arg_count; k++) {
            const mta_arg_t* arg = &a[i].args[k];
            if (arg->type == MTA_ARG_INT || arg->type == MTA_ARG_FLOAT) {
                put(d, " %d/%d/%08x", arg->name, arg->type, (unsigned)arg->val.i);
            } else {
                put(d, " %d/%d/s%d", arg->name, arg->type, arg->val.str);
            }
        }
        put(d, "\n");
        if (a[i].condition != NULL) put_condition(d, indent + 1, a[i].condition);
    }
}

static void put_params(dump_t* d, const uint16_t* params, int n) {
    put(d, " params=%d:", n);
    for (int i = 0; i < n; i++) put(d, " %d", params[i]);
    put(d, "\n");
}

static char* dump_plugin(mta_plugin_t* p) {
    dump_t d = { 0 };
    put_text(&d, "name", p->name);
    put_text(&d, "type", p->type);
    put_text(&d, "description", p->description);
    put(&d, "display_name=%d\n", p->display_name);
    put_text(&d, "display_name_str", p->display_name_str);
    put(&d, "strings=%d base=%d fixed=%d failed=%d load_failed=%d\n", p->strings.count,
        p->base_string_count, p->strings.fixed, p->strings.failed, p->load_failed);
    for (int i = 0; i < p->strings.count; i++) {
        put(&d, "s%d", i);
        put_text(&d, "", p->strings.strings[i]);
    }
    put_json(&d, "permissions", p->permissions);
    put_json(&d, "config", p->config);

    if (p->config_schema == NULL) {
        put(&d, "schema=(none)\n");
    } else {
        const mta_config_schema_t* s = p->config_schema;
        put(&d, "schema fields=%u has_member=%d\n", (unsigned)s->field_count, s->has_member);
        for (uint32_t i = 0; i < s->field_count; i++) {
            const mta_config_field_t* f = &s->fields[i];
            put(&d, "field[%u] type=%d def_kind=%d flags=%d min=%d max=%d\n", (unsigned)i, f->type,
                f->def_kind, f->flags, (int)f->min, (int)f->max);
            put_text(&d, " key", f->key);
            put_text(&d, " label", f->label);
            put_text(&d, " description", f->description);
            if (f->def_kind == MTA_CONFIG_DEFAULT_STRING) put_text(&d, " default", f->def.s);
            else if (f->def_kind == MTA_CONFIG_DEFAULT_JSON) put_json(&d, " default", f->def.json);
            else put(&d, " default=%d\n", (int)f->def.i);
        }
    }

    if (p->match == NULL) {
        put(&d, "match=(none)\n");
    } else {
        const mta_match_t* m = p->match;
        put(&d, "match vid=%d pid=%d serial=%d ble_name=%d ble_name_prefix=%d\n", m->vid, m->pid,
            m->serial, m->ble_name, m->ble_name_prefix);
        put_text(&d, " ble_name_str", m->ble_name_str);
        put_text(&d, " ble_name_prefix_str", m->ble_name_prefix_str);
    }

    put_vars(&d, "global", p->globals);
    put(&d, "functions=%d/%d\n", p->function_count, p->function_capacity);
    for (int i = 0; i < p->function_count; i++) {
        const mta_function_def_t* f = &p->functions[i];
        put(&d, "function[%d] name=%d reserved=%u actions=%d", i, f->name, (unsigned)f->reserved,
            f->action_count);
        put_params(&d, f->params, f->param_count);
        put_vars(&d, " local", f->locals);
        put_actions(&d, 1, "a", f->actions, f->action_count);
    }
    put(&d, "events=%d/%d\n", p->event_count, p->event_capacity);
    for (int i = 0; i < p->event_count; i++) {
        const mta_event_def_t* e = &p->events[i];
        put(&d, "event[%d] name=%d actions=%d", i, e->name, e->action_count);
        put_params(&d, e->params, e->param_count);
        put_text(&d, " name_str", e->name_str);
        put_vars(&d, " local", e->locals);
        put_actions(&d, 1, "a", e->actions, e->action_count);
    }
    if (d.text == NULL) put(&d, "\n");
    return d.text;
}

// What the loaders report while loading (a bare-string action, a local that hides a global).
static dump_t _raised;

static void on_error(mta_plugin_t* plugin, const char* msg, int kind, void* user_data) {
    (void)plugin;
    (void)user_data;
    put(&_raised, "raised %d: ", kind);
    put_text(&_raised, "", msg);
}

static char* take_raised(void) {
    char* text = _raised.text;
    _raised = (dump_t){ 0 };
    return text;
}

// ---- the two loaders ----------------------------------------------------------------------------

typedef struct {
    const char* text;
    size_t size;
    long reads;
    long fail_read; // fail this read (0: the first); -1: none
    size_t asked_past;
} memory_t;

static size_t memory_read(void* user, size_t offset, void* buffer, size_t size) {
    memory_t* m = user;
    if (offset > m->size || size > m->size - offset) {
        m->asked_past++;
        return 0;
    }
    if (m->reads++ == m->fail_read) {
        // Some of it, as a card that goes away mid-read.
        memcpy(buffer, m->text + offset, size / 2);
        return size / 2;
    }
    memcpy(buffer, m->text + offset, size);
    return size;
}

/** The whole-tree loader's plugin as text, or NULL if it gives none. */
static char* load_whole(const char* text, size_t size, char** raised) {
    cJSON* root = cJSON_ParseWithLength(text, size);
    mta_plugin_t* plugin = NULL;
    take_raised();
    if (root != NULL) mta_load_plugin(&plugin, root);
    cJSON_Delete(root);
    *raised = take_raised();
    if (plugin == NULL) return NULL;
    char* dump = dump_plugin(plugin);
    mta_plugin_free(plugin);
    free(plugin);
    return dump;
}

static mta_load_result_t load_parts(
    const char* text, size_t size, int max_depth, char** dump, char** raised, memory_t* memory
) {
    memory_t local = { 0 };
    if (memory == NULL) {
        memory = &local;
        memory->fail_read = -1;
    }
    memory->text = text;
    memory->size = size;
    mta_source_t source = { memory_read, memory, size, (uint16_t)max_depth };
    mta_plugin_t* plugin = (mta_plugin_t*)&local; // must be set to NULL when none is given
    take_raised();
    mta_load_result_t result = mta_load_plugin_stream(&plugin, &source);
    *raised = take_raised();
    *dump = NULL;
    CHECK((result == MTA_LOAD_OK) == (plugin != NULL), "result %d with plugin %p", result, (void*)plugin);
    CHECK(memory->asked_past == 0, "read past the end of the text");
    if (result == MTA_LOAD_OK && plugin != NULL) {
        *dump = dump_plugin(plugin);
        mta_plugin_free(plugin);
        free(plugin);
    }
    return result;
}

static bool same_text(const char* a, const char* b) {
    if (a == NULL || b == NULL) return a == b;
    return strcmp(a, b) == 0;
}

typedef struct {
    long texts, both, neither, whole_only, parts_not_loaded, over_part_max;
} tally_t;

// ---- the parts of a text, as the part-by-part loader reads them -----------------------------------

static size_t skip_blank(const char* t, size_t i, size_t n) {
    while (i < n && (unsigned char)t[i] <= 32) i++;
    return i;
}

static size_t skip_string_at(const char* t, size_t i, size_t n) {
    for (i++; i < n && t[i] != '"'; i++) {
        if (t[i] == '\\') i++;
    }
    return i + 1;
}

static size_t skip_value_at(const char* t, size_t i, size_t n) {
    if (t[i] == '"') return skip_string_at(t, i, n);
    if (t[i] == '{' || t[i] == '[') {
        int open = 0;
        while (i < n) {
            char c = t[i];
            if (c == '"') {
                i = skip_string_at(t, i, n);
                continue;
            }
            i++;
            if (c == '{' || c == '[') open++;
            else if ((c == '}' || c == ']') && --open == 0) return i;
        }
        return n;
    }
    while (i < n && (unsigned char)t[i] > 32 && t[i] != ',' && t[i] != '}' && t[i] != ']') i++;
    return i;
}

/**
 * The largest part of a text cJSON parses as an object: a top-level member, or a member of the
 * first "functions" and the first "events" object (names decoded by cJSON, case ignored), from
 * its key's opening quote to the end of its value. As the loader and the firmware's
 * plugin_largest_part() count it.
 */
static size_t largest_part(const char* t, size_t n) {
    size_t i = (n >= 5 && !memcmp(t, "\xEF\xBB\xBF", 3)) ? 3 : 0;
    i = skip_blank(t, i, n);
    if (i >= n || t[i] != '{') return 0;
    bool seen[2] = { false, false };
    size_t largest = 0;
    int depth = 1; // 1: members of the top-level object; 2: of a "functions" or "events" object
    size_t inner_end = 0;
    i++;

    for (;;) {
        i = skip_blank(t, i, n);
        if (i >= n) return largest;
        if (t[i] == ',') i = skip_blank(t, i + 1, n);
        if (t[i] == '}') {
            if (depth == 1) return largest;
            depth = 1;
            i = inner_end;
            continue;
        }
        size_t key = i;
        i = skip_string_at(t, i, n);
        size_t key_end = i;
        i = skip_blank(t, skip_blank(t, i, n) + 1, n); // past ':'
        size_t value = i;
        i = skip_value_at(t, i, n);

        if (depth == 1) {
            cJSON* name = cJSON_ParseWithLength(t + key, key_end - key);
            int section = -1;
            if (name != NULL && cJSON_IsString(name)) {
                if (!strcasecmp(name->valuestring, "functions")) section = 0;
                if (!strcasecmp(name->valuestring, "events")) section = 1;
            }
            cJSON_Delete(name);
            if (section >= 0 && !seen[section]) {
                seen[section] = true;
                if (t[value] == '{') {
                    depth = 2;
                    inner_end = i;
                    i = value + 1;
                    continue;
                }
            }
        }
        if (i - key > largest) largest = i - key;
    }
}

/**
 * Loads `text` both ways and checks the part-by-part loader against the other. `needs_whole`:
 * this text is one the part-by-part loader is known to leave to the other (not an object).
 */
static void compare(const char* what, const char* text, size_t size, tally_t* tally, bool needs_whole) {
    long live = st_live;
    char *whole_raised, *parts_raised, *parts;
    char* whole = load_whole(text, size, &whole_raised);
    mta_load_result_t result = load_parts(text, size, 0, &parts, &parts_raised, NULL);
    tally->texts++;

    CHECK(result != MTA_LOAD_READ_FAILED, "%s: a read failed", what);

    if (result == MTA_LOAD_OK) {
        tally->both++;
        CHECK(whole != NULL, "%s: loaded part by part, refused whole", what);
        CHECK(same_text(whole, parts), "%s: the two plugins differ", what);
        CHECK(same_text(whole_raised, parts_raised), "%s: the loaders reported different errors", what);
        if (whole != NULL && parts != NULL && strcmp(whole, parts) != 0 && _fails <= 3) {
            size_t i = 0;
            while (whole[i] != '\0' && whole[i] == parts[i]) i++;
            size_t from = i > 200 ? i - 200 : 0;
            printf("    whole: ...%.400s\n    parts: ...%.400s\n", whole + from, parts + from);
        }
        CHECK(whole == NULL || largest_part(text, size) <= MTA_STREAM_PART_MAX,
              "%s: loaded part by part with a part over MTA_STREAM_PART_MAX", what);
    } else if (result == MTA_LOAD_NOT_LOADED) {
        // The one place the loaders may differ: a part larger than the part-by-part loader reads
        // at once (MTA_STREAM_PART_MAX), which the other loads with the memory it takes.
        if (whole != NULL && largest_part(text, size) > MTA_STREAM_PART_MAX) {
            tally->over_part_max++;
        } else {
            tally->parts_not_loaded++;
            CHECK(whole == NULL, "%s: over a limit part by part, loaded whole", what);
        }
    } else if (whole == NULL) {
        tally->neither++;
    } else {
        tally->whole_only++;
        CHECK(needs_whole, "%s: loaded whole, not taken part by part", what);
    }

    free(whole);
    free(parts);
    free(whole_raised);
    free(parts_raised);
    CHECK(st_live == live, "%s: %ld blocks left allocated", what, st_live - live);
}

static char* slurp(const char* path, size_t* size) {
    FILE* f = fopen(path, "rb");
    if (f == NULL) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char* text = malloc(n + 1);
    if (fread(text, 1, n, f) != (size_t)n) {
        fclose(f);
        free(text);
        return NULL;
    }
    fclose(f);
    text[n] = '\0';
    *size = n;
    return text;
}

// ---- the damage ---------------------------------------------------------------------------------

static uint32_t _seed = 1;

static uint32_t rnd(uint32_t below) {
    _seed ^= _seed << 13;
    _seed ^= _seed >> 17;
    _seed ^= _seed << 5;
    return below != 0 ? _seed % below : 0;
}

static const char INTERESTING[] = "{}[]\",:\\ \n\t0-1.eE+tfn\0\xEF\xBB\xBFu$";

static void damage(const char* name, const char* text, size_t size, long rounds, tally_t* tally) {
    char* work = malloc(size * 2 + 64);
    char what[160];

    for (long round = 0; round < rounds; round++) {
        size_t n = size;
        memcpy(work, text, size);
        int kind = rnd(6);
        size_t at = rnd(n);
        size_t span = 1 + rnd(rnd(4) == 0 ? 400 : 6);
        if (span > n - at) span = n - at;

        if (kind == 0) { // one byte becomes a byte that means something to JSON
            work[at] = INTERESTING[rnd(sizeof(INTERESTING) - 1)];
        } else if (kind == 1) { // any byte
            work[at] = (char)rnd(256);
        } else if (kind == 2) { // a stretch removed
            memmove(work + at, work + at + span, n - at - span);
            n -= span;
        } else if (kind == 3) { // a stretch doubled
            memmove(work + at + span, work + at, n - at);
            n += span;
        } else if (kind == 4) { // a byte added
            memmove(work + at + 1, work + at, n - at);
            work[at] = INTERESTING[rnd(sizeof(INTERESTING) - 1)];
            n += 1;
        } else { // two bytes changed
            work[at] = INTERESTING[rnd(sizeof(INTERESTING) - 1)];
            work[rnd(n)] = INTERESTING[rnd(sizeof(INTERESTING) - 1)];
        }

        snprintf(what, sizeof(what), "%s damage %ld (kind %d at %u)", name, round, kind, (unsigned)at);
        // A changed first byte can make the text an array or a string: cJSON reads those, and
        // mta_load_plugin() makes an empty plugin of them.
        size_t first = 0;
        if (n >= 5 && !memcmp(work, "\xEF\xBB\xBF", 3)) first = 3;
        while (first < n && (unsigned char)work[first] <= 32) first++;
        compare(what, work, n, tally, first >= n || work[first] != '{');
    }

    free(work);
}

static void cut(const char* name, const char* text, size_t size, tally_t* tally) {
    char what[160];
    for (size_t n = 0; n < size; n++) {
        snprintf(what, sizeof(what), "%s cut to %u", name, (unsigned)n);
        size_t first = 0;
        while (first < n && (unsigned char)text[first] <= 32) first++;
        compare(what, text, n, tally, first >= n || text[first] != '{');
    }
}

// ---- shapes -------------------------------------------------------------------------------------

static const struct {
    const char* text;
    bool needs_whole;
} SHAPES[] = {
    { "{}", false },
    { " \n\t{ } ", false },
    { "\xEF\xBB\xBF{\"name\":\"bom\"}", false },
    { "\xEF\xBB\xBF{}", false }, // 5 bytes: the shortest text cJSON skips the mark in
    { "\xEF\xBB\xBF{", false },
    { "{\"a\":\xEF\xBB\xBF" "1234}", false }, // a mark where a value starts is not skipped
    { "{\"a\": \xEF\xBB\xBF[1,2,3]}", false },
    { "[]", true },
    { "[{\"name\":\"x\"}]", true },
    { "\"name\"", true },
    { "12", true },
    { "null", true },
    { "", false },
    { "   ", false },
    { "{\"name\":\"a\"} trailing {{{{ text", false },
    { "{\"name\":\"a\"}{\"name\":\"b\"}", false },
    { "{\"name\":\"first\",\"name\":\"second\",\"NAME\":\"third\"}", false },
    { "{\"Name\":\"upper\",\"name\":\"lower\",\"DISPLAY_NAME\":\"D\",\"Type\":\"ble_driver\"}", false },
    { "{\"n\\u0061me\":\"escaped\",\"name\":\"plain\"}", false },
    { "{\"name\\u0000x\":\"cut at the NUL\",\"name\":\"plain\"}", false },
    { "{\"name\":\"a\\u0000b\",\"display_name\":\"\\ud83d\\ude00 \\\"q\\\" \\\\\"}", false },
    { "{\"name\":\"bad escape \\x\"}", false },
    { "{\"name\":\"half pair \\ud83d\"}", false },
    { "{\"name\" :\t\"spaced\"\n,\n\"type\"\n:\n\"x\"\n}", false },
    { "{\"name\":\"a\",}", false },
    { "{,\"name\":\"a\"}", false },
    { "{\"name\":\"a\" \"type\":\"b\"}", false },
    { "{\"name\"\"a\"}", false },
    { "{name:\"a\"}", false },
    { "{'name':'a'}", false },
    { "{\"name\":\"a\"]", false },
    { "{\"name\":[1,2}}", false },
    { "{\"name\":{\"a\":1]}", false },
    { "{\"name\":tru}", false },
    { "{\"name\":truex}", false },
    { "{\"name\":true false}", false },
    { "{\"name\":nul,\"type\":\"x\"}", false },
    { "{\"version\":1-2}", false },
    { "{\"version\":1e5,\"x\":-0,\"y\":0.5e-3,\"z\":-}", false },
    { "{\"version\":0123,\"w\":1.,\"v\":.5}", false },
    { "{\"version\":1.}", false },
    { "{\"version\":+1}", false },
    { "{\"version\":0x10}", false },
    { "{\"version\":1234567890123456789012345678901234567890123456789012345678901234567890}", false },
    { "{\"version\":NaN}", false },
    { "{\"unused\":{\"deep\":[[[[{\"a\":[1,2,{\"b\":null}]}]]]]},\"name\":\"n\"}", false },
    { "{\"unused\":[1,2,],\"name\":\"n\"}", false },
    { "{\"name\":\"n\",\"unused\":{\"a\":}}", false },
    { "{\"name\":7,\"type\":[\"x\"],\"description\":{\"a\":1},\"display_name\":null}", false },
    { "{\"permissions\":\"all\",\"config\":[1],\"match\":3,\"variables\":7}", false },
    { "{\"permissions\":[\"ble:write\",{\"a\":[1]},3],\"Permissions\":[\"second\"]}", false },
    { "{\"match\":{\"vid\":1,\"pid\":2,\"serial\":3,\"ble_name\":\"N\",\"ble_name_prefix\":\"P\"}}", false },
    { "{\"match\":[1,2],\"type\":\"ble_driver\"}", false },
    { "{\"functions\":[],\"events\":\"none\"}", false },
    { "{\"functions\":{},\"events\":{}}", false },
    { "{\"functions\":{ },\"events\":{\n}}", false },
    { "{\"functions\":{\"f\":[]},\"events\":{\"e\":{}}}", false },
    { "{\"functions\":{\"f\":7,\"g\":\"s\",\"h\":null,\"f\":[{\"set\":[\"$a\",1]}]}}", false },
    { "{\"functions\":{\"f\":[{\"add\":[1,2],\"to\":\"$r\"}],},\"events\":{}}", false },
    { "{\"functions\":{\"f\":[{\"add\":[1,2]}] \"g\":[]}}", false },
    { "{\"functions\":{\"f\":[{\"add\":[1,2]}],\"g\":[1,}}", false },
    { "{\"functions\":{\"f\":[\"bare\",{\"x\":[]}]},\"events\":{\"e\":[\"bare2\"]}}", false },
    { "{\"functions\":{\"f\":{\"args\":[\"$a\",\"b\",3],\"vars\":{\"l\":1,\"m\":1.5,\"n\":\"s\"},"
      "\"actions\":[{\"if\":{\"eq\":[\"$a\",1],\"then\":[{\"return\":[2]}],\"else\":{\"log\":\"x\"}}}]}},"
      "\"variables\":{\"l\":3,\"buf[4]\":0,\"t\":\"text\"},"
      "\"events\":{\"tick\":{\"vars\":[\"q\"],\"actions\":[{\"f\":[1,\"b\",2.5],\"to\":\"$q\"},"
      "{\"while\":{\"all\":[{\"lt\":[\"$q\",3]}],\"any\":[{\"gt\":[1,2]}],\"then\":[{\"add\":[\"$q\",1],\"to\":\"q\"}]}},"
      "{\"unless\":{\"none\":[{\"eq\":[1,1]}],\"then\":[]}}]}}}", false },
    { "{\"events\":{\"a\":[{\"x\":[]}]},\"functions\":{\"f\":[{\"y\":[]}]},\"variables\":[\"v\",\"w\"],"
      "\"config\":{\"k\":{\"type\":\"int\",\"default\":3,\"min\":1,\"max\":9,\"label\":\"L\"}},"
      "\"type\":\"t\",\"name\":\"reversed\",\"display_name\":\"Reversed\"}", false },
    { "{\"config\":{\"b\":{\"type\":\"bool\",\"default\":true},\"s\":{\"type\":\"string\",\"default\":\"d\","
      "\"description\":\"D\"},\"j\":{\"type\":\"int\",\"default\":1.5},\"n\":{\"type\":\"weird\",\"default\":null},"
      "\"u\":{\"default\":[1,2]},\"B\":{\"type\":\"bool\"}},\"name\":\"cfg\"}", false },
    { "{\"events\":{\"e\":[{\"log\":[\"x\"]}]},\"events\":{\"second\":[]},\"Events\":7}", false },
    { "{\"functions\":{\"f\":[]},\"FUNCTIONS\":{\"g\":[1,}}", false },
    { "{\"name\":\"n\",\"events\":{\"e\":[{\"log\":[\"unterminated]}]}}", false },
    { "{\"name\":\"n\",\"events\":{\"e\":[{\"log\":[\"a\\\"]\"]}]}}", false },
    { "{\"name\":\"n\",\"events\":{\"e\\\"}\":[{\"log\":[\"}{\"]}]}}", false },
};

static void shapes(tally_t* tally) {
    char what[64];
    for (size_t i = 0; i < sizeof(SHAPES) / sizeof(SHAPES[0]); i++) {
        snprintf(what, sizeof(what), "shape %u", (unsigned)i);
        compare(what, SHAPES[i].text, strlen(SHAPES[i].text), tally, SHAPES[i].needs_whole);
    }
    // A NUL byte is whitespace to cJSON between values, and a byte like any other in a string.
    static const char nul_between[] = "{\"name\":\0\"n\"\0,\0\"type\":\"t\"}";
    compare("NUL between", nul_between, sizeof(nul_between) - 1, tally, false);
    static const char nul_inside[] = "{\"name\":\"a\0b\",\"ty\0pe\":\"t\"}";
    compare("NUL inside", nul_inside, sizeof(nul_inside) - 1, tally, false);
}

// ---- no memory, no card -------------------------------------------------------------------------

static void memory_and_reads(const char* name, const char* text, size_t size, const char* whole) {
    char *dump, *raised;
    long live = st_live;

    // How many allocations and reads one load makes.
    memory_t counted = { .text = text, .size = size, .fail_read = -1 };
    mta_source_t whole_source = { memory_read, &counted, size, 0 };
    mta_plugin_t* loaded = NULL;
    long before = st_calls;
    mta_load_result_t result = mta_load_plugin_stream(&loaded, &whole_source);
    long allocations = st_calls - before;
    CHECK(result == MTA_LOAD_OK, "%s: not loaded (%d)", name, result);
    free(take_raised());
    if (loaded != NULL) {
        mta_plugin_free(loaded);
        free(loaded);
    }

    // Each allocation failing in turn: no plugin, or the whole plugin (a failure cJSON or the
    // loader makes up for), never part of one; nothing left allocated.
    long gave = 0;
    for (long n = 0; n < allocations; n++) {
        st_fail_in = n;
        memory_t memory = { .fail_read = -1 };
        memory.text = text;
        memory.size = size;
        mta_source_t source = { memory_read, &memory, size, 0 };
        mta_plugin_t* plugin = NULL;
        result = mta_load_plugin_stream(&plugin, &source);
        st_fail_in = -1;
        free(take_raised());

        if (plugin != NULL) {
            gave++;
            if (getenv("STREAMTEST_VERBOSE")) printf("    allocation %ld failing was made up for\n", n);
            char* got = dump_plugin(plugin);
            CHECK(same_text(got, whole), "%s: allocation %ld failing gave another plugin", name, n);
            free(got);
            mta_plugin_free(plugin);
            free(plugin);
        } else {
            CHECK(result == MTA_LOAD_NOT_LOADED || result == MTA_LOAD_NOT_STREAMED,
                "%s: allocation %ld failing gave result %d", name, n, result);
        }
        CHECK(st_live == live, "%s: allocation %ld failing left %ld blocks", name, n, st_live - live);
        if (st_live != live) live = st_live;
    }

    // Each read failing in turn: no plugin, the failure reported, nothing left allocated.
    for (long n = 0; n < counted.reads; n++) {
        memory_t memory = { .fail_read = n };
        result = load_parts(text, size, 0, &dump, &raised, &memory);
        CHECK(result == MTA_LOAD_READ_FAILED, "%s: read %ld failing gave result %d", name, n, result);
        free(dump);
        free(raised);
        CHECK(st_live == live, "%s: read %ld failing left %ld blocks", name, n, st_live - live);
        if (st_live != live) live = st_live;
    }

    printf("  %-28s %5ld allocations failing in turn (%ld made up for), %4ld reads failing in turn\n",
        name, allocations, gave, counted.reads);
}

// ---- depth --------------------------------------------------------------------------------------

static int depth_of(const char* text, size_t size) { // as the firmware's json_scan_depth()
    int depth = 0, deepest = 0;
    bool in_string = false, escaped = false;
    for (size_t i = 0; i < size; i++) {
        char c = text[i];
        if (in_string) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_string = false;
        } else if (c == '"') in_string = true;
        else if (c == '{' || c == '[') { if (++depth > deepest) deepest = depth; }
        else if (c == '}' || c == ']') { if (depth > 0) depth--; }
    }
    return deepest;
}

static void depth(const char* name, const char* text, size_t size) {
    char *dump, *raised;
    int deepest = depth_of(text, size);
    mta_load_result_t at = load_parts(text, size, deepest, &dump, &raised, NULL);
    free(dump);
    free(raised);
    mta_load_result_t under = load_parts(text, size, deepest - 1, &dump, &raised, NULL);
    free(dump);
    free(raised);
    CHECK(at == MTA_LOAD_OK, "%s: refused at its own depth %d (%d)", name, deepest, at);
    CHECK(under == MTA_LOAD_NOT_STREAMED, "%s: taken with a limit under its depth %d (%d)", name, deepest, under);
}

// ---- the largest part --------------------------------------------------------------------------

/**
 * A plugin whose `member` (a top-level member, or one in "functions") is exactly `part` bytes
 * from its key's opening quote to the end of its value: `member` has "%s" where the filler goes.
 */
static char* with_part(const char* head, const char* member, const char* tail, size_t part) {
    size_t fixed = strlen(member) - 2;
    if (part < fixed) abort();
    size_t fill = part - fixed;
    char* filler = malloc(fill + 1);
    if (filler == NULL) abort();
    memset(filler, 'x', fill);
    filler[fill] = '\0';
    size_t size = strlen(head) + part + strlen(tail) + 1;
    char* text = malloc(size);
    if (text == NULL) abort();
    int n = snprintf(text, size, "%s", head);
    n += snprintf(text + n, size - n, member, filler);
    snprintf(text + n, size - n, "%s", tail);
    free(filler);
    return text;
}

static void part_limit(void) {
    static const struct {
        const char *what, *head, *member, *tail;
    } CASES[] = {
        { "function", "{\"name\":\"big\",\"functions\":{\"g\":[],", "\"f\":[{\"log\":\"%s\"}]",
          "},\"events\":{\"tick\":[{\"f\":[]}]}}" },
        { "event", "{\"name\":\"big\",\"events\":{", "\"tick\":[{\"log\":\"%s\"}]", "}}" },
        { "top-level member", "{\"name\":\"big\",", "\"description\":\"%s\"", ",\"events\":{}}" },
        { "unused member", "{\"name\":\"big\",", "\"notes\":\"%s\"", "}" },
    };

    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        for (size_t part = MTA_STREAM_PART_MAX; part <= MTA_STREAM_PART_MAX + 1; part++) {
            long live = st_live;
            char* text = with_part(CASES[i].head, CASES[i].member, CASES[i].tail, part);
            size_t size = strlen(text);
            char *whole_raised, *parts_raised, *parts;
            char* whole = load_whole(text, size, &whole_raised);
            mta_load_result_t result = load_parts(text, size, 0, &parts, &parts_raised, NULL);
            CHECK(whole != NULL, "%s of %u bytes: loaded whole", CASES[i].what, (unsigned)part);

            if (part <= MTA_STREAM_PART_MAX) {
                CHECK(result == MTA_LOAD_OK && same_text(whole, parts),
                      "%s of %u bytes: loaded part by part, the same (%d)", CASES[i].what,
                      (unsigned)part, result);
            } else {
                // The one place the loaders differ: the whole-text loader takes it, with more
                // memory, and the caller must not fall back to it (not MTA_LOAD_NOT_STREAMED).
                CHECK(result == MTA_LOAD_NOT_LOADED && parts == NULL,
                      "%s of %u bytes: refused part by part (%d)", CASES[i].what, (unsigned)part,
                      result);
            }

            free(whole);
            free(parts);
            free(whole_raised);
            free(parts_raised);
            free(text);
            CHECK(st_live == live, "%s of %u bytes: %ld blocks left allocated", CASES[i].what,
                  (unsigned)part, st_live - live);
        }
    }
    printf("part limit: parts of %u and %u bytes tried\n", (unsigned)MTA_STREAM_PART_MAX,
           (unsigned)MTA_STREAM_PART_MAX + 1);
}

int main(int argc, char** argv) {
    long rounds = 20000;
    int first = 1;
    if (argc > 2 && !strcmp(argv[1], "-n")) {
        rounds = atol(argv[2]);
        first = 3;
    }

    mta_init_builtins();
    mta_set_error_reporter(on_error, NULL);

    tally_t tally = { 0 };
    shapes(&tally);
    printf("shapes: %ld texts, %ld loaded both ways and the same, %ld refused both ways, "
           "%ld left to the whole-tree loader\n", tally.texts, tally.both, tally.neither + tally.parts_not_loaded, tally.whole_only);

    // Nesting inside a text that is not a plugin's: the limit counts as the firmware counts.
    static const char nested[] = "{\"a\":[[{\"b\":[{\"c\":[1]}]}]],\"functions\":{\"f\":[{\"if\":{\"eq\":[1,[2]]}}]}}";
    depth("nested", nested, sizeof(nested) - 1);
    part_limit();

    for (int i = first; i < argc; i++) {
        size_t size = 0;
        char* text = slurp(argv[i], &size);
        const char* name = argv[i];
        // The folder names tell the plugins apart: .../<plugin>/dist/plugin.json
        const char* tail = strstr(name, "/dist/plugin.json");
        if (tail != NULL) {
            while (tail > name && tail[-1] != '/') tail--;
            name = tail;
        }
        if (text == NULL) {
            CHECK(false, "cannot read %s", argv[i]);
            continue;
        }

        tally_t same = { 0 }, cuts = { 0 }, damaged = { 0 };
        char* raised;
        char* whole = load_whole(text, size, &raised);
        free(raised);
        CHECK(whole != NULL, "%s: not loaded by the whole-tree loader", name);
        compare(name, text, size, &same, false);
        CHECK(same.both == 1, "%s: not loaded part by part", name);
        depth(name, text, size);
        memory_and_reads(name, text, size, whole);
        cut(name, text, size, &cuts);
        _seed = 0x9E3779B9u ^ (uint32_t)size;
        damage(name, text, size, rounds, &damaged);
        printf("  %-28s %6u bytes: same plugin %s; cut at every length: %ld refused both ways, %ld loaded both ways; "
               "damaged %ld times: %ld loaded both ways and the same, %ld refused both ways, %ld left to the whole-tree loader, "
               "%ld with a part over the limit\n",
            name, (unsigned)size, same.both == 1 ? "yes" : "NO", cuts.neither + cuts.parts_not_loaded, cuts.both,
            damaged.texts, damaged.both, damaged.neither + damaged.parts_not_loaded, damaged.whole_only + cuts.whole_only,
            damaged.over_part_max + cuts.over_part_max);
        free(whole);
        free(text);
    }

    printf("%d checks, %d failed\n", _checks, _fails);
    return _fails ? 1 : 0;
}
