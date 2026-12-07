/**
 * Host tests for the firmware-only runtime paths (not present in the WASM build used by the
 * differential tests): registered host functions + permissions, missing-return detection,
 * "to" capture with host functions, event permissions, the per-plugin event lock with the
 * re-entrant pending-event queue, and driver instances (driven with the real Lovense plugin).
 *
 * Expected behavior is taken from the official v2.1.0-rc.1 firmware image.
 *
 * build: make -C test fwtest   run: test/build/fwtest <eom-plugins>/drivers/lovense/plugin.json
 */
#include "cJSON.h"
#include "mt_actions_internal.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int _fails = 0, _checks = 0;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        _checks++;                                                                                 \
        if (!(cond)) {                                                                             \
            _fails++;                                                                              \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                                          \
            printf(__VA_ARGS__);                                                                   \
            printf("\n");                                                                          \
        }                                                                                          \
    } while (0)

// ---- event log -----------------------------------------------------------------------------

static char _log[16384];
static pthread_mutex_t _log_lock = PTHREAD_MUTEX_INITIALIZER;

static void logf_(const char* fmt, ...) {
    va_list ap;
    char line[256];
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&_log_lock);
    size_t used = strlen(_log), n = strlen(line);
    if (used + n + 2 < sizeof(_log)) {
        memcpy(_log + used, line, n);
        _log[used + n] = '\n';
        _log[used + n + 1] = '\0';
    }
    pthread_mutex_unlock(&_log_lock);
}

static void reset_log(void) { _log[0] = '\0'; }

static const char* KINDS[] = { "enter", "exit", "evt-enter", "evt-exit", "fn-enter",
                               "fn-exit", "cond", "loop", "note", "error" };

static void observer(mta_plugin_t* p, mta_action_event_t k, const char* name, int v, void* ud) {
    logf_("%s %s %d", KINDS[k], name, v);
}

static void reporter(mta_plugin_t* p, const char* msg, int kind, void* ud) {
    logf_("ERROR %d %s", kind, msg);
}

// ---- helpers -------------------------------------------------------------------------------

static mta_plugin_t* load(const char* json) {
    cJSON* root = cJSON_Parse(json);
    mta_plugin_t* p = NULL;
    mta_load_plugin(&p, root);
    cJSON_Delete(root);
    return p;
}

static char* read_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char* b = malloc(n + 1);
    b[fread(b, 1, n, f)] = 0;
    fclose(f);
    return b;
}

static mta_scope_t* scope_for(mta_plugin_t* p) {
    mta_scope_t* s = mta_scope_create();
    mta_init_scope_from_plugin_vars(p, s);
    return s;
}

static int global_int(mta_plugin_t* p, mta_scope_t* s, const char* name) {
    mta_arg_t* v = mta_scope_get_var(s, mta_string_intern(&p->strings, name));
    return v ? v->val.i : -12345;
}

static int fire(mta_plugin_t* p, mta_scope_t* s, const char* evt, int arg, mta_result_t* r) {
    mta_arg_t a = { 0 };
    a.val.i = arg;
    return mta_event_invoke_with_args_scope(p, evt, &a, 1, s, r);
}

// ---- host functions ------------------------------------------------------------------------

static int h_notify(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    logf_("HOST notify(%s)", n ? mta_arg_get_string(p, s, a, 0) : "");
    return mta_return_void(p, s);
}

static int h_lock(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    logf_("HOST lock_controls");
    return mta_return_void(p, s);
}

static int h_no_return(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    logf_("HOST no_return");
    return 0; // forgot mta_return_*
}

static int h_answer(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    return mta_return_int(p, s, 42);
}

static int h_record(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    char buf[128] = "HOST record(";
    for (uint8_t i = 0; i < n; i++) {
        char t[16];
        snprintf(t, sizeof(t), "%s%d", i ? "," : "", mta_arg_get_int(p, s, a, i));
        strcat(buf, t);
    }
    logf_("%s) argc=%d", buf, n);
    return mta_return_void(p, s);
}

static int _reenter_count = 1;
static int _reenter_rets[8];
static int _reenter_status[8];

/** Raise "inner" events from inside a running handler (same task). */
static int h_reenter(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    for (int i = 0; i < _reenter_count; i++) {
        mta_arg_t args[6];
        for (int k = 0; k < 6; k++) {
            memset(&args[k], 0, sizeof(args[k]));
            args[k].val.i = (i + 1) * 10 + k;
        }
        mta_result_t r;
        _reenter_rets[i] = mta_event_invoke_with_args_scope(p, "inner", args, 6, s, &r);
        _reenter_status[i] = r.status;
        logf_("HOST reenter queued #%d ret=%d status=%d", i, _reenter_rets[i], r.status);
    }
    return mta_return_void(p, s);
}

static int _reenter_str_count = 1;

/**
 * Raise "inner_s" events from inside a running handler, each with a string made at run time (as
 * concat, to_string or a host function's string result make them) and the caller's literal.
 */
static int h_reenter_str(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    for (int i = 0; i < _reenter_str_count; i++) {
        char text[24];
        snprintf(text, sizeof(text), "runtime-%d", i + 1);

        mta_arg_t args[2];
        memset(args, 0, sizeof(args));
        args[0].type = MTA_ARG_STRING_REF;
        args[0].val.str = mta_string_intern(&p->strings, text);
        if (n) args[1] = a[0];

        mta_result_t r;
        int ret = mta_event_invoke_with_args_scope(p, "inner_s", args, 2, s, &r);
        logf_("HOST reenter_str queued #%d ret=%d status=%d", i, ret, r.status);
    }
    return mta_return_void(p, s);
}

/** A string made at run time by the queued handler itself. */
static int h_decoy(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    mta_string_intern(&p->strings, "decoy");
    return mta_return_void(p, s);
}

static int h_show(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    char buf[128] = "HOST show(";
    for (uint8_t i = 0; i < n; i++) {
        const char* str = mta_arg_get_string(p, s, a, i);
        if (i) strcat(buf, ",");
        strncat(buf, str ? str : "<none>", 40);
    }
    logf_("%s)", buf);
    return mta_return_void(p, s);
}

static int h_slow(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    logf_("HOST slow begin");
    usleep(200 * 1000);
    logf_("HOST slow end");
    return mta_return_void(p, s);
}

static char _ble_tx[512];
static int h_ble_write(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    uint8_t buf[64];
    int len = mta_arg_copy_bytes(p, s, a, 0, buf, sizeof(buf) - 1);
    if (len < 0) return mta_raise(p, MTA_RT_ERR_TYPE_MISMATCH, "ble_write: bad data");
    buf[len] = 0;
    void* ud = mta_scope_get_user_data(s);
    logf_("HOST ble_write(%s) ud=%s", buf, ud == (void*)0xB1E ? "ctx" : "other");
    if (strlen(_ble_tx) + len + 2 < sizeof(_ble_tx)) {
        strcat(_ble_tx, (char*)buf);
        strcat(_ble_tx, "|");
    }
    return mta_return_void(p, s);
}

static int h_log(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    logf_("HOST log(%s)", n ? mta_arg_get_string(p, s, a, 0) : "");
    return mta_return_void(p, s);
}

// ---- io backend ----------------------------------------------------------------------------

static int _closed = 0;
static void* _closed_device = NULL;
static int io_write(void* dev, const void* d, size_t l, bool w) { return 0; }
static void io_close(void* dev) {
    _closed++;
    _closed_device = dev;
}
static const mta_io_backend_t IO = { .write = io_write, .read = NULL, .close = io_close };

// ---- tests ---------------------------------------------------------------------------------

static void test_permissions(void) {
    printf("permissions / host dispatch\n");
    mta_plugin_t* p = load("{\"name\":\"perm\",\"permissions\":[\"ui:notify\"],"
                           "\"variables\":{\"x\":0},"
                           "\"events\":{"
                           " \"ok\":[{\"notify\":\"hi\"}],"
                           " \"denied\":[{\"lock_controls\":\"r\"},{\"notify\":\"after\"}],"
                           " \"noret\":[{\"no_return\":[]},{\"notify\":\"after\"}],"
                           " \"cap\":[{\"set\":7},{\"answer\":[],\"to\":\"$x\"}],"
                           " \"arousal_change\":[{\"notify\":\"arousal\"}]}}");
    mta_plugin_t* q = load("{\"name\":\"wild\",\"permissions\":[\"ui:*\",\"arousal:read\"],"
                           "\"events\":{\"denied\":[{\"lock_controls\":\"r\"}],"
                           " \"arousal_change\":[{\"notify\":\"arousal\"}]}}");
    mta_scope_t* s = scope_for(p);
    mta_scope_t* t = scope_for(q);
    mta_result_t r;

    reset_log();
    CHECK(fire(p, s, "ok", 0, &r) == 0, "ok event should succeed");
    CHECK(strstr(_log, "HOST notify(hi)"), "notify should run: %s", _log);

    // A permission failure returns -1 silently: no error report and no action-exit trace.
    reset_log();
    CHECK(fire(p, s, "denied", 0, &r) == -1, "denied event should fail");
    CHECK(!strstr(_log, "HOST lock_controls"), "lock_controls must not run");
    CHECK(!strstr(_log, "ERROR"), "permission denial raises no error: %s", _log);
    CHECK(strstr(_log, "enter lock_controls 0") && !strstr(_log, "exit lock_controls"),
          "enter without exit: %s", _log);
    CHECK(!strstr(_log, "notify(after)"), "event aborts after denial");

    reset_log();
    CHECK(fire(q, t, "denied", 0, &r) == 0, "ui:* grants ui:lock");
    CHECK(strstr(_log, "HOST lock_controls"), "lock_controls should run with ui:*");

    reset_log();
    CHECK(fire(p, s, "noret", 0, &r) == -1, "missing return fails the event");
    CHECK(strstr(_log, "ERROR 3 host function 'no_return' returned success without declaring a return value"),
          "missing-return error: %s", _log);
    CHECK(strstr(_log, "exit no_return -1"), "exit traced with -1");

    reset_log();
    CHECK(fire(p, s, "cap", 0, &r) == 0, "capture event");
    CHECK(global_int(p, s, "x") == 42, "x captured = %d", global_int(p, s, "x"));
    CHECK(r.type == MTA_ARG_INT && r.val.i == 7, "'_' restored after capture, got %d", r.val.i);

    // Event-level permission: arousal_change requires arousal:read.
    reset_log();
    CHECK(fire(p, s, "arousal_change", 50, &r) == -1 && r.status == -1, "event denied");
    CHECK(!strstr(_log, "arousal"), "handler must not run: %s", _log);
    CHECK(fire(q, t, "arousal_change", 50, &r) == 0 && strstr(_log, "notify(arousal)"),
          "permitted plugin receives event");

    mta_scope_destroy(s);
    mta_scope_destroy(t);
    mta_plugin_free(p);
    free(p);
    mta_plugin_free(q);
    free(q);
}

static void test_reentrant_queue(void) {
    printf("re-entrant event queue\n");
    mta_plugin_t* p = load("{\"name\":\"reent\",\"events\":{"
                           " \"outer\":[{\"reenter\":[]},{\"record\":[1]}],"
                           " \"inner\":{\"args\":[\"a\",\"b\",\"c\",\"d\",\"e\",\"f\"],"
                           "  \"actions\":[{\"record\":[\"$a\",\"$b\",\"$c\",\"$d\"]}]}}}");
    mta_scope_t* s = scope_for(p);
    mta_result_t r;

    // The queue is made for the first re-entrant event, not with the plugin.
    CHECK(p->pending == NULL && p->pending_count == 0, "no queue before the first queued event");
    CHECK(fire(p, s, "inner", 7, &r) == 0 && p->pending == NULL, "a plain event makes no queue");

    // One re-entrant event: queued (returns 0, status -1), runs after outer's actions but
    // before outer's event-exit, with at most 4 args.
    _reenter_count = 1;
    reset_log();
    CHECK(fire(p, s, "outer", 0, &r) == 0, "outer ok");
    CHECK(p->pending != NULL, "queue made");
    CHECK(_reenter_rets[0] == 0 && _reenter_status[0] == -1, "queued: ret 0, status -1");
    const char* rec_outer = strstr(_log, "HOST record(1)");
    const char* rec_inner = strstr(_log, "HOST record(10,11,12,13)");
    const char* outer_exit = strstr(_log, "evt-exit outer");
    CHECK(rec_outer && rec_inner && outer_exit, "all present: %s", _log);
    CHECK(rec_outer < rec_inner && rec_inner < outer_exit, "order outer -> inner -> outer-exit:\n%s", _log);
    CHECK(p->pending_count == 0, "queue drained");

    // Inner handler binds 6 params but only 4 args were queued: e/f unbound, 4 copied.
    // Five re-entrant events: 4 queued, the 5th dropped with a warning.
    _reenter_count = 5;
    reset_log();
    fire(p, s, "outer", 0, &r);
    int inner_runs = 0;
    for (const char* c = _log; (c = strstr(c, "evt-enter inner")); c++) inner_runs++;
    CHECK(inner_runs == 4, "4 queued events ran, got %d\n%s", inner_runs, _log);
    CHECK(strstr(_log, "HOST record(50,51,52,53)") == NULL, "5th event dropped");
    CHECK(strstr(_log, "HOST record(40,41,42,43)") != NULL, "4th event ran");
    for (int i = 0; i < 5; i++) CHECK(_reenter_rets[i] == 0, "re-entrant invoke %d returns 0", i);

    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);
}

/**
 * A queued event's string arguments. An argument names its string by pool id, and strings made
 * while a handler runs are released when that handler ends, which is before the events it queued
 * run. The queue has to carry such a string itself.
 */
static void test_queued_string_args(void) {
    printf("queued events with string arguments\n");
    mta_plugin_t* p = load("{\"name\":\"qstr\",\"events\":{"
                           " \"outer\":[{\"reenter_str\":[\"literal\"]},{\"record\":[1]}],"
                           " \"inner_s\":{\"args\":[\"a\",\"b\"],"
                           "  \"actions\":[{\"decoy\":[]},{\"show\":[\"$a\",\"$b\"]}]}}}");
    mta_scope_t* s = scope_for(p);
    mta_result_t r;
    uint16_t base = p->base_string_count;

    // One queued event: the run-time string and the plugin's own literal both arrive, although
    // the queued handler makes a string of its own first (which takes the freed id).
    _reenter_str_count = 1;
    reset_log();
    CHECK(fire(p, s, "outer", 0, &r) == 0, "outer ok");
    CHECK(strstr(_log, "HOST reenter_str queued #0 ret=0 status=-1") != NULL, "queued:\n%s", _log);
    CHECK(strstr(_log, "HOST show(runtime-1,literal)") != NULL, "string arrives:\n%s", _log);
    CHECK(p->pending_count == 0, "queue drained");
    CHECK(p->strings.count == base, "run-time strings released: %d of %d", p->strings.count, base);
    CHECK(p->base_string_count == base, "base unchanged");

    // Three queued at once: each keeps its own string, in order.
    _reenter_str_count = 3;
    reset_log();
    fire(p, s, "outer", 0, &r);
    const char* s1 = strstr(_log, "HOST show(runtime-1,literal)");
    const char* s2 = strstr(_log, "HOST show(runtime-2,literal)");
    const char* s3 = strstr(_log, "HOST show(runtime-3,literal)");
    CHECK(s1 && s2 && s3 && s1 < s2 && s2 < s3, "three strings, in order:\n%s", _log);
    CHECK(p->strings.count == base, "run-time strings released: %d of %d", p->strings.count, base);

    // Six: four queued, two dropped with nothing kept for them; and again afterwards.
    for (int round = 0; round < 2; round++) {
        _reenter_str_count = 6;
        reset_log();
        fire(p, s, "outer", 0, &r);
        int shown = 0;
        for (const char* c = _log; (c = strstr(c, "HOST show(runtime-")); c++) shown++;
        CHECK(shown == 4, "4 queued events ran, got %d\n%s", shown, _log);
        CHECK(strstr(_log, "HOST show(runtime-4,literal)") != NULL, "4th ran with its string");
        CHECK(strstr(_log, "runtime-5,") == NULL, "5th dropped");
        CHECK(p->pending_count == 0, "queue drained");
        CHECK(p->strings.count == base, "run-time strings released");
    }

    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);
}

struct thread_arg {
    mta_plugin_t* p;
    mta_scope_t* s;
    int ret;
};

static void* thread_fire(void* v) {
    struct thread_arg* t = v;
    mta_result_t r;
    usleep(50 * 1000); // start while the main thread is inside the handler
    logf_("T2 invoke");
    t->ret = fire(t->p, t->s, "slow", 0, &r);
    logf_("T2 done ret=%d status=%d", t->ret, r.status);
    return NULL;
}

// The settings schema ("config") is kept in a compact form, which must answer as the JSON did.
static char _fields[1024];

static void field_cb(const mta_config_field_info_t* f, void* ud) {
    char* out = _fields + strlen(_fields);
    size_t left = sizeof(_fields) - strlen(_fields);
    int n = snprintf(out, left, "%s/%d/%s/%s/", f->field_name, (int)f->type,
                     f->label ? f->label : "-", f->description ? f->description : "-");
    out += n;
    left -= n;
    if (f->has_min) n = snprintf(out, left, "%d..", f->min); else n = snprintf(out, left, "..");
    out += n;
    left -= n;
    if (f->has_max) n = snprintf(out, left, "%d/", f->max); else n = snprintf(out, left, "/");
    out += n;
    left -= n;

    if (f->type == MTA_CONFIG_TYPE_STRING) {
        const char* d = f->default_value.value.string_value;
        const char* c = f->current_value.value.string_value;
        snprintf(out, left, "%s/%s;", d ? d : "-", c ? c : "-");
    } else if (f->type == MTA_CONFIG_TYPE_BOOL) {
        snprintf(out, left, "%d/%d;", f->default_value.value.bool_value,
                 f->current_value.value.bool_value);
    } else {
        snprintf(out, left, "%d/%d;", f->default_value.value.int_value,
                 f->current_value.value.int_value);
    }
}

static char* config_text(mta_plugin_t* p) {
    cJSON* config = mta_plugin_serialize_config(p);
    char* text = config ? cJSON_PrintUnformatted(config) : strdup("none");
    cJSON_Delete(config);
    return text;
}

static void test_config_schema(void) {
    mta_plugin_t* p = load(
        "{\"name\":\"cfg\",\"type\":\"feature\",\"config\":{"
        "\"level\":{\"type\":\"int\",\"default\":5,\"min\":0,\"max\":10,\"label\":\"Level\","
        "\"description\":\"How much\"},"
        "\"on\":{\"type\":\"bool\",\"default\":true,\"label\":\"On\"},"
        "\"msg\":{\"type\":\"string\",\"default\":\"hi\"},"
        "\"ratio\":{\"type\":\"int\",\"default\":1.5,\"min\":2.9},"
        "\"bare\":{\"type\":\"int\"},"
        "\"odd\":{\"type\":\"float\",\"default\":[1,2]},"
        "\"untyped\":{\"default\":3},"
        "\"wrong\":{\"type\":\"string\",\"default\":7,\"label\":9},"
        "\"Level\":{\"type\":\"bool\",\"default\":false},"
        "\"flat\":5}}"
    );

    CHECK(mta_plugin_has_config_schema(p), "has a schema");

    // Defaults, as given: 1.5 stays 1.5, an unknown type keeps its default, an untyped field
    // and one that is no object have no value, and a second key of another case is its own.
    char* text = config_text(p);
    CHECK(!strcmp(text, "{\"level\":5,\"on\":true,\"msg\":\"hi\",\"ratio\":1.5,\"odd\":[1,2],"
                        "\"wrong\":7,\"Level\":false}"), "defaults: %s", text);
    free(text);

    _fields[0] = 0;
    mta_plugin_iterate_config_fields(p, field_cb, NULL);
    CHECK(!strcmp(_fields, "level/1/Level/How much/0..10/5/5;on/0/On/-/../1/1;msg/2/-/-/../hi/hi;"
                           "ratio/1/-/-/2../1/1;bare/1/-/-/../0/0;wrong/2/-/-/../-/-;"
                           "Level/0/-/-/../0/0;"), "fields: %s", _fields);

    // Values of the user: taken when of the field's type, else the default; unknown keys dropped.
    cJSON* user = cJSON_Parse("{\"level\":9,\"on\":3,\"msg\":\"yo\",\"bare\":2,\"odd\":1,"
                              "\"untyped\":1,\"extra\":1}");
    mta_plugin_set_config(p, user);
    cJSON_Delete(user);
    text = config_text(p);
    CHECK(!strcmp(text, "{\"level\":9,\"on\":true,\"msg\":\"yo\",\"ratio\":1.5,\"bare\":2,"
                        "\"odd\":[1,2],\"wrong\":7,\"Level\":false}"), "user values: %s", text);
    free(text);

    // A set value has to be of the type of the first field with that key, in any case.
    mta_config_value_t value = { .type = MTA_CONFIG_TYPE_BOOL, .value.bool_value = true };
    CHECK(!mta_plugin_set_config_value(p, "level", &value), "bool refused for the int field");
    CHECK(!mta_plugin_set_config_value(p, "LEVEL", &value), "the first 'level' field decides");
    CHECK(mta_plugin_set_config_value(p, "odd", &value), "an unknown type takes any value");
    CHECK(mta_plugin_set_config_value(p, "untyped", &value), "so does a field without a type");
    CHECK(mta_plugin_set_config_value(p, "nope", &value), "and a key that is no field");
    value.type = MTA_CONFIG_TYPE_INT;
    value.value.int_value = 4;
    CHECK(mta_plugin_set_config_value(p, "level", &value), "int accepted");
    CHECK(mta_plugin_set_config_value(p, "bare", &value), "int accepted, no twin key");
    CHECK(mta_plugin_get_config_value(p, "bare", &value) && value.value.int_value == 4, "and read");
    mta_plugin_free(p);
    free(p);

    // An empty schema is a schema: no fields, and an empty set of values rather than none.
    p = load("{\"name\":\"cfg\",\"type\":\"feature\",\"config\":{}}");
    text = config_text(p);
    CHECK(!mta_plugin_has_config_schema(p) && !strcmp(text, "{}"), "empty schema: %s", text);
    free(text);
    mta_plugin_free(p);
    free(p);

    // No schema: no values until some are set, and those are then taken as they are.
    p = load("{\"name\":\"cfg\",\"type\":\"feature\"}");
    text = config_text(p);
    CHECK(!mta_plugin_has_config_schema(p) && !strcmp(text, "none"), "no schema: %s", text);
    free(text);
    user = cJSON_Parse("{\"any\":[1]}");
    mta_plugin_set_config(p, user);
    cJSON_Delete(user);
    text = config_text(p);
    CHECK(!strcmp(text, "{\"any\":[1]}"), "verbatim: %s", text);
    free(text);
    mta_plugin_free(p);
    free(p);
}

// A plugin of many small parts: with the load arena, they come from a few chunks.
static void test_load_arena(void) {
    enum { EVENTS = 60 };
    size_t size = EVENTS * 200 + 256;
    char* json = malloc(size);
    char* at = json + snprintf(json, size, "{\"name\":\"big\",\"type\":\"feature\","
                                           "\"description\":\"d\",\"vars\":{\"total\":0},"
                                           "\"events\":{");

    for (int i = 0; i < EVENTS; i++) {
        at += snprintf(at, size - (at - json),
                       "%s\"ev%d\":{\"args\":[\"x\"],\"vars\":[\"local%d\"],\"actions\":["
                       "{\"if\":{\"gt\":[\"$x\",0],\"then\":[{\"record\":[%d,\"$x\"]},"
                       "{\"log\":\"text %d\"}],\"else\":[{\"record\":[-%d]}]}}]}",
                       i ? "," : "", i, i, i, i, i);
    }

    snprintf(at, size - (at - json), "}}");
    mta_plugin_t* p = load(json);
    free(json);
    CHECK(p != NULL, "large plugin loads");
    if (p == NULL) return;

    CHECK(!strcmp(mta_plugin_get_name(p), "big") && !strcmp(mta_plugin_get_type(p), "feature") &&
              !strcmp(mta_plugin_get_description(p), "d"), "name, type and description");
    CHECK(p->strings.arena == NULL, "strings made after the load are not kept with the plugin");

#if MTA_LOAD_ARENA
    int chunks = 0, own = 0;
    for (mta_arena_chunk_t* c = p->arena.chunks; c != NULL; c = c->next) {
        chunks++;
        if (c->size == 0) own++;
    }

    // The events array (60 entries) is larger than a chunk and has one of its own.
    CHECK(chunks > 10 && own == 1, "chunks: %d, of which %d for one large block", chunks, own);
    CHECK(p->strings.fixed == p->base_string_count && p->strings.fixed == p->strings.count,
          "every string of the load is in the arena (%u of %u)", p->strings.fixed, p->strings.count);
#endif

    // Every part is intact and its own: each event answers with its own numbers and text.
    mta_scope_t* s = scope_for(p);
    int wrong = 0;

    for (int i = 0; i < EVENTS; i++) {
        char name[16], expect[96];
        mta_result_t r;
        snprintf(name, sizeof(name), "ev%d", i);
        reset_log();
        if (fire(p, s, name, 7, &r) != 0) wrong++;
        snprintf(expect, sizeof(expect), "HOST record(%d,7) argc=2\n", i);
        if (strstr(_log, expect) == NULL || strstr(_log, "argc=1") != NULL) wrong++;
        snprintf(expect, sizeof(expect), "HOST log(text %d)\n", i);
        if (strstr(_log, expect) == NULL) wrong++;
        reset_log();
        if (fire(p, s, name, 0, &r) != 0) wrong++;
        snprintf(expect, sizeof(expect), "HOST record(%d) argc=1\n", -i);
        if (strstr(_log, expect) == NULL || strstr(_log, "HOST log") != NULL) wrong++;
    }

    CHECK(wrong == 0, "%d wrong answers from the events; last log:\n%s", wrong, _log);

    // Run-time strings come and go on the heap, and leave the strings of the load alone.
    CHECK(p->strings.count == p->base_string_count, "no run-time string left (%u)", p->strings.count);
    uint16_t id = mta_string_intern(&p->strings, "made at run time");
    CHECK(id == p->base_string_count, "a new string is after those of the load");
    mta_string_pool_truncate(&p->strings, p->base_string_count);
    CHECK(!strcmp(mta_string_get(&p->strings, p->display_name), "<untitled>") &&
              !strcmp(p->events[EVENTS - 1].name_str, "ev59"), "texts of the load still there");

    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);
}

static void test_cross_task_lock(void) {
    printf("cross-task serialization\n");
    mta_plugin_t* p = load("{\"name\":\"lock\",\"events\":{\"slow\":[{\"slow\":[]}]}}");
    mta_scope_t* s = scope_for(p);
    struct thread_arg t = { p, s, -99 };
    pthread_t th;
    mta_result_t r;

    reset_log();
    pthread_create(&th, NULL, thread_fire, &t);
    CHECK(fire(p, s, "slow", 0, &r) == 0, "main fire ok");
    pthread_join(th, NULL);

    // Another task blocks on the plugin lock (it is not queued) and runs afterwards.
    const char* end1 = strstr(_log, "HOST slow end");
    const char* begin2 = end1 ? strstr(end1, "HOST slow begin") : NULL;
    CHECK(t.ret == 0, "second task ran (ret %d)", t.ret);
    CHECK(end1 && begin2, "second handler starts after first ends:\n%s", _log);
    CHECK(strstr(_log, "T2 invoke") < end1, "T2 invoked while first was running");

    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);
}

static int count_cb_n;
static void count_cb(mta_driver_instance_t* i, void* arg) { count_cb_n++; }
// The instance list lock is recursive: a walk may dispatch to instances again on the same task.
static void nested_dispatch_cb(mta_driver_instance_t* i, void* arg) {
    count_cb_n += mta_driver_instance_dispatch_all("speed_change", 0);
}

static void test_driver_instances(const char* lovense_path) {
    printf("driver instances (Lovense plugin)\n");
    char* json = read_file(lovense_path);
    CHECK(json != NULL, "read %s", lovense_path);
    if (!json) return;
    mta_plugin_t* p = load(json);
    free(json);

    CHECK(p && !strcmp(mta_plugin_get_type(p), "ble_driver"), "ble_driver type");
    CHECK(!strcmp(mta_plugin_get_match_ble_name_prefix(p), "LVS-"), "ble_name_prefix");
    CHECK(mta_plugin_get_match_ble_name(p) == NULL, "no exact ble_name");
    CHECK(!strcmp(mta_plugin_get_display_name(p), "Lovense Driver"), "display name");

    void* device = (void*)0xD0;
    mta_driver_instance_t* inst = mta_driver_instance_create(p, device, &IO);
    CHECK(inst != NULL, "create");
    mta_scope_t* scope = mta_driver_instance_get_scope(inst);
    CHECK(mta_scope_get_user_data(scope) == inst, "scope user_data defaults to instance");
    CHECK(mta_driver_instance_get_device(inst) == device, "device");
    mta_scope_set_user_data(scope, (void*)0xB1E); // what plugin_driver.c does

    mta_driver_instance_add(inst);
    mta_driver_instance_add(inst);
    count_cb_n = 0;
    mta_driver_instance_foreach(count_cb, NULL);
    CHECK(count_cb_n == 1, "add is idempotent (%d)", count_cb_n);

    _ble_tx[0] = 0;
    reset_log();
    mta_result_t r;
    CHECK(mta_driver_instance_dispatch(inst, "connect", 0, NULL) == 0, "connect");
    CHECK(strstr(_log, "HOST log(lovense: connected)") && strstr(_log, "ud=ctx"), "connect handler:\n%s", _log);
    CHECK(mta_driver_instance_dispatch(inst, "speed_change", 255, &r) == 0, "speed 255");
    CHECK(r.type == MTA_ARG_STRING_REF && r.val.s && !strcmp(r.val.s, "Vibrate:20;"), "result '_' captured");
    mta_result_free(&r); // string results are owned by the caller
    CHECK(mta_driver_instance_dispatch(inst, "speed_change", 128, NULL) == 0, "speed 128");
    CHECK(mta_driver_instance_dispatch(inst, "speed_change", 0, NULL) == 0, "speed 0");
    CHECK(mta_driver_instance_dispatch_all("speed_change", 64) == 1, "dispatch_all handled by 1");
    CHECK(mta_driver_instance_dispatch_all("no_such_event", 1) == 0, "unhandled event");
    CHECK(mta_driver_instance_dispatch(inst, "no_such_event", 1, &r) == -1 && r.status == -1, "dispatch unhandled");
    // max_level default 20: round(speed * 20 / 255)
    CHECK(!strcmp(_ble_tx, "Battery;|Vibrate:20;|Vibrate:10;|Vibrate:0;|Vibrate:5;|"),
          "BLE TX sequence: %s", _ble_tx);

    // Config change takes effect: max_level 5 -> Vibrate:5 at full speed.
    cJSON* cfg = cJSON_Parse("{\"max_level\":5}");
    mta_plugin_set_config(p, cfg);
    cJSON_Delete(cfg);
    _ble_tx[0] = 0;
    mta_driver_instance_dispatch(inst, "speed_change", 255, NULL);
    CHECK(!strcmp(_ble_tx, "Vibrate:5;|"), "config applied: %s", _ble_tx);
    cJSON* ser = mta_plugin_serialize_config(p);
    char* sj = cJSON_PrintUnformatted(ser);
    CHECK(!strcmp(sj, "{\"max_level\":5}"), "serialize_config: %s", sj);
    free(sj);
    cJSON_Delete(ser);

    // String pool must not grow across events (runtime strings are truncated).
    uint16_t pool = p->strings.count;
    for (int i = 0; i < 200; i++) mta_driver_instance_dispatch(inst, "speed_change", i, NULL);
    CHECK(p->strings.count == pool, "string pool stable (%u -> %u)", pool, p->strings.count);

    // Texts read without the plugin lock do not go through the pool's pointer array, which grows
    // (realloc) when a handler interns strings.
    for (int i = 0; i < 64; i++) {
        char tmp[16];
        snprintf(tmp, sizeof(tmp), "grow%d", i);
        mta_string_intern(&p->strings, tmp);
    }
    CHECK(!strcmp(mta_plugin_get_match_ble_name_prefix(p), "LVS-") &&
              !strcmp(mta_plugin_get_display_name(p), "Lovense Driver") &&
              mta_event_has_handler(p, "speed_change"),
          "cached texts survive pool growth");
    mta_string_pool_truncate(&p->strings, p->base_string_count);

    count_cb_n = 0;
    mta_driver_instance_foreach(nested_dispatch_cb, NULL);
    CHECK(count_cb_n == 1, "dispatch_all nested in foreach (%d)", count_cb_n);

    mta_driver_instance_remove(inst);
    count_cb_n = 0;
    mta_driver_instance_foreach(count_cb, NULL);
    CHECK(count_cb_n == 0, "removed");
    CHECK(mta_driver_instance_dispatch_all("speed_change", 64) == 0, "no instances");

    reset_log();
    _closed = 0;
    mta_driver_instance_destroy(inst);
    CHECK(strstr(_log, "HOST log(lovense: disconnected)"), "disconnect fired on destroy:\n%s", _log);
    CHECK(_closed == 1 && _closed_device == device, "io close called once with device");

    mta_plugin_free(p);
    free(p);
}

// ---- instance lifetime: handlers do not hold the instance list -----------------------------

static int h_fan_out(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    // Same plugin, same task: queued for every instance of it, run after this handler.
    int handled = mta_driver_instance_dispatch_all("ping2", 0);
    logf_("HOST fan_out handled=%d", handled);
    return mta_return_void(p, s);
}

struct dispatch_arg {
    mta_driver_instance_t* inst;
    const char* event;
    int ret;
};

static void* thread_dispatch(void* v) {
    struct dispatch_arg* d = v;
    d->ret = mta_driver_instance_dispatch(d->inst, d->event, 0, NULL);
    logf_("T2 %s done", d->event);
    return NULL;
}

static const char* after(const char* hay, const char* needle) {
    const char* at = hay ? strstr(hay, needle) : NULL;
    return at ? at + strlen(needle) : NULL;
}

// Events queued by T1 are drained by T2: T1 pauses right after giving the plugin lock (shim hook),
// so T2, waiting for that lock, runs its own event and then T1's queue.
static pthread_t _t1;
static SemaphoreHandle_t _pause_lock;
static volatile int _pause_t1;

static void* thread_t1(void* v) {
    _t1 = pthread_self();
    return thread_dispatch(v);
}

static void pause_after_give(SemaphoreHandle_t s) {
    if (s == _pause_lock && _pause_t1 && pthread_equal(pthread_self(), _t1)) {
        _pause_t1 = 0;
        usleep(150 * 1000);
    }
}

static int h_who(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    mta_driver_instance_t* inst = (mta_driver_instance_t*)mta_scope_get_user_data(s);
    // A queued event's instance is pinned while it runs, however the queue is drained.
    logf_("HOST ping2 dev=%p on %s pinned=%d", mta_driver_instance_get_device(inst),
          pthread_equal(pthread_self(), _t1) ? "T1" : "other", inst->refs > 0);
    return mta_return_void(p, s);
}

static void test_cross_task_drain(mta_plugin_t* unused) {
    printf("queued events drained by another task\n");
    mta_plugin_t* q = load("{\"name\":\"drain\",\"type\":\"ble_driver\",\"events\":{"
                           "\"go\":[{\"fan_out\":[]},{\"slow\":[]}],"
                           "\"ping2\":[{\"who\":[]}],"
                           "\"other\":[{\"log\":[\"Q other\"]}],"
                           "\"disconnect\":[{\"log\":[\"Q disconnected\"]}]}}");
    mta_driver_instance_t* x = mta_driver_instance_create(q, (void*)0x11, &IO);
    mta_driver_instance_t* y = mta_driver_instance_create(q, (void*)0x22, &IO);
    mta_driver_instance_add(x);
    mta_driver_instance_add(y);

    struct dispatch_arg d1 = { x, "go", -99 }, d2 = { x, "other", -99 };
    pthread_t th1, th2;
    reset_log();
    _pause_lock = q->lock;
    _pause_t1 = 1;
    mta_shim_after_give = pause_after_give;
    pthread_create(&th1, NULL, thread_t1, &d1);
    usleep(50 * 1000); // T1 in "slow"; ping2 queued for x and y
    CHECK(q->pending_count == 2 && q->pending[0].instance != NULL && q->pending[1].instance != NULL,
          "queued entries carry their instance (%u)", q->pending_count);
    CHECK(x->refs == 2 && y->refs == 1, "entries pin x and y (x %u, y %u)", x->refs, y->refs);
    pthread_create(&th2, NULL, thread_dispatch, &d2); // waits for the plugin lock
    usleep(20 * 1000);
    mta_driver_instance_destroy(y); // must wait for y's queued event, run by T2
    logf_("MAIN destroy y done");
    pthread_join(th1, NULL);
    pthread_join(th2, NULL);
    mta_shim_after_give = NULL;

    char dev_y[64];
    snprintf(dev_y, sizeof(dev_y), "HOST ping2 dev=%p on other pinned=1", (void*)0x22);
    const char* ran_y = strstr(_log, dev_y);
    const char* gone = strstr(_log, "HOST log(Q disconnected)");
    CHECK(strstr(_log, "HOST fan_out handled=2"), "queued for both:\n%s", _log);
    CHECK(ran_y && gone && ran_y < gone, "T2 ran y's queued event before y was destroyed:\n%s", _log);
    CHECK(!strstr(_log, "on T1"), "T1 ran none of its queued events (paused):\n%s", _log);
    CHECK(x->refs == 0 && q->pending_count == 0, "all pins dropped (x %u, queue %u)", x->refs,
          q->pending_count);

    mta_driver_instance_destroy(x);
    mta_plugin_free(q);
    free(q);
}

static void test_instance_lifetime(void) {
    printf("instance lifetime (pins, destroy waits)\n");
    mta_plugin_t* a = load("{\"name\":\"slowdrv\",\"type\":\"ble_driver\",\"events\":{"
                           "\"slow_evt\":[{\"slow\":[]}]}}"); // no disconnect handler
    mta_plugin_t* b = load("{\"name\":\"fastdrv\",\"type\":\"ble_driver\",\"events\":{"
                           "\"ping\":[{\"log\":[\"B ping\"]}]}}");
    CHECK(a && b, "load");
    if (!a || !b) return;

    mta_driver_instance_t* ia = mta_driver_instance_create(a, (void*)0xA, &IO);
    mta_driver_instance_t* ib = mta_driver_instance_create(b, (void*)0xB, &IO);
    mta_driver_instance_add(ia);
    mta_driver_instance_add(ib);

    // While another task is inside a slow handler of A: events A does not handle, other drivers
    // and walks do not wait for it; destroying A waits until it has finished.
    struct dispatch_arg d = { ia, "slow_evt", -99 };
    pthread_t th;
    reset_log();
    _closed = 0;
    pthread_create(&th, NULL, thread_dispatch, &d);
    usleep(50 * 1000);
    CHECK(ia->refs == 1, "running handler pins its instance (%u)", ia->refs);
    CHECK(mta_driver_instance_dispatch_all("no_such_event", 0) == 0, "unhandled event");
    logf_("MAIN unhandled done");
    CHECK(mta_driver_instance_dispatch_all("ping", 0) == 1, "other driver handled");
    logf_("MAIN ping done");
    count_cb_n = 0;
    mta_driver_instance_foreach(count_cb, NULL);
    CHECK(count_cb_n == 2, "walk sees both (%d)", count_cb_n);
    logf_("MAIN walk done");
    mta_driver_instance_destroy(ia);
    logf_("MAIN destroy done");
    pthread_join(th, NULL);

    const char* slow_end = strstr(_log, "HOST slow end");
    CHECK(d.ret == 0, "slow handler ran (%d)", d.ret);
    CHECK(slow_end && strstr(_log, "MAIN walk done") < slow_end,
          "unhandled event, other driver and walk did not wait:\n%s", _log);
    CHECK(strstr(_log, "HOST log(B ping)") < slow_end, "B ping before slow end");
    // A has no disconnect handler, so only the pin keeps destroy from freeing it under T2.
    CHECK(after(slow_end, "MAIN destroy done") != NULL && _closed == 1,
          "destroy waited for the running handler:\n%s", _log);

    count_cb_n = 0;
    mta_driver_instance_foreach(count_cb, NULL);
    CHECK(count_cb_n == 1, "destroyed instance gone (%d)", count_cb_n);

    // A walk resumes after an instance destroyed meanwhile (by seq, not through its links).
    mta_driver_instance_destroy(ib);
    CHECK(mta_driver_instance_dispatch_all("ping", 0) == 0, "no instances left");

    // Re-entrant events queued for sibling instances keep them pinned until they have run.
    mta_plugin_t* p = load("{\"name\":\"fan\",\"type\":\"ble_driver\",\"events\":{"
                           "\"go\":[{\"fan_out\":[]},{\"slow\":[]}],"
                           "\"ping2\":[{\"log\":[\"P ping2\"]}],"
                           "\"disconnect\":[{\"log\":[\"P disconnected\"]}]}}");
    mta_driver_instance_t* x = mta_driver_instance_create(p, (void*)0x1, &IO);
    mta_driver_instance_t* y = mta_driver_instance_create(p, (void*)0x2, &IO);
    mta_driver_instance_add(x);
    mta_driver_instance_add(y);

    struct dispatch_arg dx = { x, "go", -99 };
    reset_log();
    pthread_create(&th, NULL, thread_dispatch, &dx);
    usleep(50 * 1000); // T2 is in "slow" with ping2 queued for x and y
    CHECK(y->refs == 1 && x->refs == 2, "queued events pin x and y (x %u, y %u)", x->refs, y->refs);
    mta_driver_instance_destroy(y);
    logf_("MAIN destroy y done");
    pthread_join(th, NULL);

    const char* p1 = strstr(_log, "HOST log(P ping2)");
    const char* p2 = p1 ? strstr(p1 + 1, "HOST log(P ping2)") : NULL;
    const char* gone = strstr(_log, "HOST log(P disconnected)");
    CHECK(strstr(_log, "HOST fan_out handled=2"), "queued for both instances:\n%s", _log);
    CHECK(p1 && p2 && gone && p2 < gone, "queued events ran before destroy:\n%s", _log);

    CHECK(x->refs == 0, "pins released after the queue ran (%u)", x->refs);
    mta_driver_instance_destroy(x);

    test_cross_task_drain(p);

    mta_plugin_free(a);
    free(a);
    mta_plugin_free(b);
    free(b);
    mta_plugin_free(p);
    free(p);
}

/**
 * A plugin freed with an entry still queued drops that entry's instance pin and its strings;
 * otherwise mta_driver_instance_destroy would wait for the pin forever.
 */
static void test_free_drops_queued_pins(void) {
    printf("plugin free drops queued instance pins\n");
    mta_plugin_t* p = load("{\"name\":\"qdrv\",\"type\":\"ble_driver\",\"events\":{"
                           "\"ping\":[{\"log\":[\"Q ping\"]}]}}");
    CHECK(p != NULL, "load");
    if (!p) return;

    mta_driver_instance_t* inst = mta_driver_instance_create(p, (void*)0xC, &IO);
    CHECK(inst != NULL, "create");
    if (!inst) return;

    // Leave one entry in the queue, as a re-entrant dispatch would: it holds a pin and a string
    // block. (Entries are normally drained before the handler returns.)
    p->pending = calloc(MTA_PENDING_EVENTS_MAX, sizeof(mta_pending_event_t));
    CHECK(p->pending != NULL && mta_driver_instance_pin(inst), "queue an entry with a pin");
    strcpy(p->pending[0].name, "ping");
    p->pending[0].scope = mta_driver_instance_get_scope(inst);
    p->pending[0].instance = inst;
    p->pending[0].strings = strdup("left-over");
    p->pending_count = 1;
    CHECK(inst->refs == 1, "entry pins the instance (%u)", inst->refs);

    mta_plugin_free(p);
    free(p);
    CHECK(inst->refs == 0, "free dropped the entry's pin (%u)", inst->refs);

    // The plugin is gone, so destroy must not call its disconnect handler.
    inst->plugin = NULL;
    mta_driver_instance_destroy(inst);
}

// A call with more arguments than arg_count (uint8_t) holds is refused with its plugin, not
// cut short or written past its allocation (the count used to wrap to count % 256).
static void test_too_many_args(void) {
    printf("too many args\n");
    for (int n = 255; n <= 300; n += 45) {
        char* json = malloc(64 + n * 4);
        char* at = json + sprintf(json, "{\"name\":\"x\",\"events\":{\"tick\":[{\"log\":[");
        for (int i = 0; i < n; i++) at += sprintf(at, i ? ",%d" : "%d", i % 10);
        sprintf(at, "]}]}}");
        mta_plugin_t* p = load(json);
        free(json);
        if (n <= 255) {
            CHECK(p != NULL && p->events[0].actions[0].arg_count == n, "%d args load", n);
        } else {
            CHECK(p == NULL, "%d args refused", n);
        }
        if (p != NULL) {
            mta_plugin_free(p);
            free(p);
        }
    }
}

// ---- nesting limit (MTA_EXEC_DEPTH_MAX) ----------------------------------------------------

static int _probes;

static int h_probe(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    return mta_return_int(p, s, ++_probes);
}

static int count_of(const char* hay, const char* needle) {
    int n = 0;
    for (const char* c = hay; (c = strstr(c, needle)) != NULL; c++) n++;
    return n;
}

/**
 * Fires "tick" of a plugin that nests too deep. It must fail with one error, run nothing more
 * of the plugin after the limit, and leave the plugin as it was: its next event runs.
 */
static void expect_too_deep(const char* what, const char* json, int max_probes) {
    mta_plugin_t* p = load(json);
    CHECK(p != NULL, "%s: loads", what);
    if (p == NULL) return;
    mta_scope_t* s = scope_for(p);
    mta_result_t r;

    for (int round = 0; round < 2; round++) {
        _probes = 0;
        reset_log();
        int ret = fire(p, s, "tick", 0, &r);
        CHECK(ret == -1, "%s: tick fails (%d)", what, ret);
        CHECK(count_of(_log, "ERROR") == 1 && strstr(_log, "nested deeper than"),
              "%s: one nesting error:\n%.600s", what, _log);
        CHECK(_probes <= max_probes, "%s: %d probes ran, at most %d expected", what, _probes, max_probes);
        CHECK(p->exec_depth == 0 && !p->exec_aborted, "%s: depth %u, aborted %d after the event", what,
              p->exec_depth, p->exec_aborted);
        _probes = 0;
        CHECK(fire(p, s, "ok", 0, &r) == 0 && _probes == 1, "%s: the next event runs", what);
    }

    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);
}

static void test_self_recursion(void) {
    // Stops by itself after 200 calls, so without the limit it fails a check, not the stack.
    expect_too_deep("self, bounded",
        "{\"name\":\"rec\",\"functions\":{\"f\":[{\"probe\":[],\"to\":\"$c\"},"
        "{\"if\":{\"lt\":[\"$c\",200],\"then\":[{\"f\":[]}]}}]},"
        "\"events\":{\"tick\":[{\"f\":[]}],\"ok\":[{\"probe\":[]}]}}", MTA_EXEC_DEPTH_MAX / 2);
    expect_too_deep("self",
        "{\"name\":\"rec\",\"functions\":{\"f\":[{\"f\":[]}]},"
        "\"events\":{\"tick\":[{\"f\":[]}],\"ok\":[{\"probe\":[]}]}}", 0);
}

static void test_mutual_recursion(void) {
    expect_too_deep("mutual, bounded",
        "{\"name\":\"rec\",\"functions\":{\"f\":[{\"probe\":[],\"to\":\"$c\"},"
        "{\"if\":{\"lt\":[\"$c\",200],\"then\":[{\"g\":[]}]}}],\"g\":[{\"@f\":[]}]},"
        "\"events\":{\"tick\":[{\"f\":[]}],\"ok\":[{\"probe\":[]}]}}", MTA_EXEC_DEPTH_MAX / 2);
    expect_too_deep("mutual",
        "{\"name\":\"rec\",\"functions\":{\"f\":[{\"g\":[]}],\"g\":[{\"f\":[]}]},"
        "\"events\":{\"tick\":[{\"f\":[]}],\"ok\":[{\"probe\":[]}]}}", 0);
}

// A failed action in an if test only fails the test: without the abort, each level would try
// all three calls, 3^MTA_EXEC_DEPTH_MAX of them, each raising an error.
static void test_recursion_in_tests(void) {
    expect_too_deep("in if tests",
        "{\"name\":\"rec\",\"functions\":{\"f\":[{\"probe\":[]},"
        "{\"if\":{\"any\":[{\"f\":[]},{\"f\":[]},{\"f\":[]}],\"else\":[{\"probe\":[]}]}}]},"
        "\"events\":{\"tick\":[{\"f\":[]}],\"ok\":[{\"probe\":[]}]}}", MTA_EXEC_DEPTH_MAX);
    expect_too_deep("in while tests",
        "{\"name\":\"rec\",\"functions\":{\"f\":[{\"while\":{\"none\":[{\"f\":[]}],\"then\":[{\"probe\":[]}]}},"
        "{\"f\":[]}]},"
        "\"events\":{\"tick\":[{\"f\":[]}],\"ok\":[{\"probe\":[]}]}}", 0);
}

/** A chain of `n` plugin functions, the last of which calls probe. */
static char* chain(int n) {
    size_t size = 128 + n * 32, used = 0;
    char* json = malloc(size);
    if (json == NULL) abort();
    used += snprintf(json, size, "{\"name\":\"chain\",\"functions\":{");
    for (int i = 1; i < n; i++) used += snprintf(json + used, size - used, "\"f%d\":[{\"f%d\":[]}],", i, i + 1);
    snprintf(json + used, size - used,
             "\"f%d\":[{\"probe\":[]}]},\"events\":{\"tick\":[{\"f1\":[]}],\"ok\":[{\"probe\":[]}]}}", n);
    return json;
}

// The limit counts levels exactly: tick's call of f1 is level 1, probe in fN level N + 1.
static void test_depth_limit_exact(void) {
    char* json = chain(MTA_EXEC_DEPTH_MAX - 1);
    mta_plugin_t* p = load(json);
    free(json);
    mta_scope_t* s = scope_for(p);
    mta_result_t r;
    _probes = 0;
    reset_log();
    CHECK(fire(p, s, "tick", 0, &r) == 0 && _probes == 1 && !strstr(_log, "ERROR"),
          "%d levels run:\n%.400s", MTA_EXEC_DEPTH_MAX, _log);
    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);

    json = chain(MTA_EXEC_DEPTH_MAX);
    expect_too_deep("one level more", json, 0);
    free(json);
}

// ---- a handler that raises its own event again -------------------------------------------

static int _reraises;
static uintptr_t _reraise_second, _reraise_lowest;

/**
 * As request_motor_control on the device: it sets the output mode, which sends EVT_MODE_SET, which
 * the firmware dispatches (same task, at once) to every plugin's "mode_set" handler, this one's
 * included. Stops after 300 calls, so that without a limit it fails a check, not the stack.
 */
static int h_reraise(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    // The frame, not a local: with ASan a local can live on a separate "fake" stack.
    uintptr_t at = (uintptr_t)__builtin_frame_address(0);
    if (++_reraises == 2) _reraise_second = at;
    if (_reraise_lowest == 0 || at < _reraise_lowest) _reraise_lowest = at;
    if (_reraises < 300) fire(p, s, "mode_set", _reraises, NULL);
    return mta_return_void(p, s);
}

static void test_event_ping_pong(void) {
    mta_plugin_t* p = load("{\"name\":\"pp\",\"events\":{\"mode_set\":[{\"reraise\":[]}],"
                           "\"ok\":[{\"probe\":[]}]}}");
    mta_scope_t* s = scope_for(p);
    mta_result_t r;

    for (int round = 0; round < 2; round++) {
        _reraises = 0;
        _reraise_second = _reraise_lowest = 0;
        reset_log();
        fire(p, s, "mode_set", 0, &r);
        // The first run, then MTA_PENDING_EVENTS_BUDGET queued ones, one after another.
        CHECK(_reraises == 1 + MTA_PENDING_EVENTS_BUDGET, "handler ran %d times, %d expected",
              _reraises, 1 + MTA_PENDING_EVENTS_BUDGET);
        CHECK(_reraise_second - _reraise_lowest < 1024,
              "queued handlers ran inside each other: %lu bytes of stack between the 2nd and the deepest",
              (unsigned long)(_reraise_second - _reraise_lowest));
        char expected[96];
        snprintf(expected, sizeof(expected), "ran %d times in a row; dropped 1 (first 'mode_set')",
                 MTA_PENDING_EVENTS_BUDGET);
        CHECK(count_of(_log, "ERROR") == 1 && strstr(_log, expected),
              "one error for the dropped entry, with the budget:\n%.300s",
              _log + (strlen(_log) > 300 ? strlen(_log) - 300 : 0));
        CHECK(p->pending_count == 0, "queue empty (%u)", p->pending_count);
        _probes = 0;
        CHECK(fire(p, s, "ok", 0, &r) == 0 && _probes == 1, "the next event runs");
    }

    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);
}

// Two handlers raising each other's events: the same, through the queue.
/** h_reraise without its stop: as the firmware's request_motor_control, it always raises mode_set. */
static int h_reraise_always(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    ++_reraises;
    fire(p, s, "mode_set", _reraises, NULL);
    return mta_return_void(p, s);
}

/**
 * The mode_set / request_motor_control ping-pong with nothing in the host to end it: the
 * dispatch must return by itself (the budget), not loop for ever on the calling task. Run in a
 * child (in_child) with an alarm, so an endless loop fails as SIGALRM instead of hanging.
 */
static void test_event_ping_pong_ends(void) {
    alarm(10);
    mta_plugin_t* p = load("{\"name\":\"pp\",\"events\":{\"mode_set\":[{\"reraise_always\":[]}]}}");
    mta_scope_t* s = scope_for(p);
    mta_result_t r;
    _reraises = 0;
    reset_log();
    fire(p, s, "mode_set", 0, &r);
    alarm(0);
    printf("  mode_set ping-pong ended after %d runs (budget %d)\n", _reraises,
           MTA_PENDING_EVENTS_BUDGET);
    CHECK(_reraises == 1 + MTA_PENDING_EVENTS_BUDGET, "handler ran %d times, %d expected", _reraises,
          1 + MTA_PENDING_EVENTS_BUDGET);
    char expected[64];
    snprintf(expected, sizeof(expected), "ran %d times in a row", MTA_PENDING_EVENTS_BUDGET);
    CHECK(count_of(_log, "ERROR") == 1 && strstr(_log, expected), "the budget is logged:\n%.300s",
          _log + (strlen(_log) > 300 ? strlen(_log) - 300 : 0));
    CHECK(p->pending_count == 0, "queue empty (%u)", p->pending_count);
    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);
}

static void test_event_ping_pong_pair(void) {
    mta_plugin_t* p = load("{\"name\":\"pp2\",\"events\":{\"a\":[{\"probe\":[]},{\"raise_b\":[]}],"
                           "\"b\":[{\"raise_a\":[]}]}}");
    mta_scope_t* s = scope_for(p);
    _probes = 0;
    reset_log();
    fire(p, s, "a", 0, NULL);
    // a, then 16 queued: b, a, b, ..., a (8 of them a); the 17th, b, dropped.
    CHECK(_probes == 1 + MTA_PENDING_EVENTS_BUDGET / 2, "a ran %d times", _probes);
    CHECK(count_of(_log, "ERROR") == 1 && strstr(_log, "(first 'b')"), "one error");
    CHECK(p->pending_count == 0, "queue empty");
    mta_scope_destroy(s);
    mta_plugin_free(p);
    free(p);
}

static int _pair_raises;

static int h_raise_a(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    if (++_pair_raises < 300) fire(p, s, "a", 0, NULL);
    return mta_return_void(p, s);
}

static int h_raise_b(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    if (++_pair_raises < 300) fire(p, s, "b", 0, NULL);
    return mta_return_void(p, s);
}

// ---- events the host sends to every plugin, raised from a handler ---------------------------

/*
 * As the firmware: action_manager_dispatch_event() sends an event to every plugin, on the task
 * that raised it. request_motor_control (h_rmc) sets the output mode, which sends mode_set that
 * way. Each plugin's handler then started every other plugin afresh: 2 plugins ran 612 handlers,
 * 4 about 2 million, the stack growing by each. x_dispatch defers as the firmware does now.
 * Stack depths are frame addresses (__builtin_frame_address): with ASan, locals can live on a
 * separate "fake" stack, where their addresses say nothing about the real one.
 */
#define XP_MAX 4
static mta_plugin_t* _xp[XP_MAX];
static mta_scope_t* _xs[XP_MAX];
static int _xn;
static long _xruns;
static uintptr_t _x_top, _x_lowest;
static int _x_runs_of[XP_MAX];
static int _x_done;          // the "go" handler has returned
static int _x_seen_done[XP_MAX]; // _x_done when each plugin's mode_set ran

static void x_dispatch(const char* event, int arg) {
    if (mta_defer_dispatch(x_dispatch, event, arg)) return;
    for (int i = 0; i < _xn; i++) fire(_xp[i], _xs[i], event, arg, NULL);
}

static int h_rmc(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    uintptr_t at = (uintptr_t)__builtin_frame_address(0);
    if (_x_lowest == 0 || at < _x_lowest) _x_lowest = at;
    // A stop far past any bound checked, so that without one a check fails, not the stack.
    if (++_xruns < 100000) x_dispatch("mode_set", 1);
    return mta_return_void(p, s);
}

static int h_xprobe(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    for (int i = 0; i < _xn; i++) {
        if (_xp[i] == p) {
            _x_runs_of[i]++;
            _x_seen_done[i] = _x_done;
        }
    }
    return mta_return_void(p, s);
}

static int h_xmark(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    _x_done = 1;
    return mta_return_void(p, s);
}

static void x_load(int n, const char* fmt) {
    char json[512];
    _xn = n;
    for (int i = 0; i < n; i++) {
        snprintf(json, sizeof(json), fmt, i);
        _xp[i] = load(json);
        _xs[i] = scope_for(_xp[i]);
    }
    _xruns = 0;
    _x_top = _x_lowest = 0;
    _x_done = 0;
    memset(_x_runs_of, 0, sizeof(_x_runs_of));
    memset(_x_seen_done, 0, sizeof(_x_seen_done));
}

static void x_free(void) {
    for (int i = 0; i < _xn; i++) {
        mta_scope_destroy(_xs[i]);
        mta_plugin_free(_xp[i]);
        free(_xp[i]);
    }
    _xn = 0;
}

/** stdout (where the shim's MTA_LOGW goes) of fn(), in `out`. */
static void capture_stdout(void (*fn)(void), char* out, size_t size) {
    fflush(stdout);
    FILE* cap = tmpfile();
    int saved = dup(1);
    dup2(fileno(cap), 1);
    fn();
    fflush(stdout);
    dup2(saved, 1);
    close(saved);
    rewind(cap);
    size_t n = fread(out, 1, size - 1, cap);
    out[n] = '\0';
    fclose(cap);
}

static void x_dispatch_first(void) {
    _x_top = (uintptr_t)__builtin_frame_address(0);
    x_dispatch("mode_set", 0);
}

/** Handler runs and stack used by n plugins answering each other's mode_set. */
static long cross_ping_pong(int n) {
    x_load(n, "{\"name\":\"x%d\",\"events\":{\"mode_set\":[{\"rmc\":[]}]}}");
    char out[8192];
    capture_stdout(x_dispatch_first, out, sizeof(out));
    long stack = (long)(_x_top - _x_lowest);
    printf("  %d plugins: %ld handler runs, %ld bytes of stack\n", n, _xruns, stack);
    // Each plugin's handler in the first dispatch: itself, then MTA_DEFERRED_BUDGET deferred
    // dispatches of n handlers each, made when it returns (before the next plugin's).
    long expected = (long)n * (1 + MTA_DEFERRED_BUDGET * n);
    CHECK(_xruns == expected, "%d plugins: %ld runs, %ld expected", n, _xruns, expected);
    // One warning per outermost handler that left calls over the budget, naming its plugin.
    char made[64];
    snprintf(made, sizeof(made), "after 'x0': made %d, dropped", MTA_DEFERRED_BUDGET);
    CHECK(count_of(out, "LOG W") == n && strstr(out, made) && strstr(out, "(first 'mode_set')"),
          "%d plugins: one warning per plugin:\n%.600s", n, out);
    x_free();

    // Nothing left over: the next dispatch from outside a handler runs at once, and once.
    _xruns = 0;
    x_load(n, "{\"name\":\"x%d\",\"events\":{\"mode_set\":[{\"xprobe\":[]}]}}");
    x_dispatch("mode_set", 0);
    for (int i = 0; i < n; i++) CHECK(_x_runs_of[i] == 1, "%d plugins: plugin %d ran %d times", n, i, _x_runs_of[i]);
    x_free();
    return stack;
}

static void test_cross_ping_pong(void) {
    alarm(20);
    long stack[XP_MAX + 1] = { 0 };
    for (int n = 1; n <= XP_MAX; n++) stack[n] = cross_ping_pong(n);
    alarm(0);
    // The deferred dispatches run one after another: the stack is the same whatever the number of
    // plugins (without the deferral: about 1 KB more per plugin on this host, 2.7 KB on the ESP32).
    CHECK(stack[XP_MAX] - stack[1] < 256, "stack grows with the plugins: %ld bytes for 1, %ld for %d",
          stack[1], stack[XP_MAX], XP_MAX);
}

/**
 * The host's loop over plugins: X's tick gives up the motor (mode_set raised, deferred), Y's tick
 * comes next in the same loop. Y must have had mode_set before its tick runs, as when the
 * dispatch was made at once; deferring it to the end of the loop let Y act on the old mode
 * (post-orgasm-torture taking the motor that smart-lock had just released).
 */
static int _y_mode_set_before_tick = -1;

static int h_ytick(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    _y_mode_set_before_tick = _x_runs_of[1];
    return mta_return_void(p, s);
}

static void test_fanout_order(void) {
    const char* json[2] = {
        "{\"name\":\"x\",\"events\":{\"tick\":[{\"rmc_once\":[]}],\"mode_set\":[{\"xprobe\":[]}]}}",
        "{\"name\":\"y\",\"events\":{\"tick\":[{\"ytick\":[]}],\"mode_set\":[{\"xprobe\":[]}]}}",
    };
    _xn = 2;
    for (int i = 0; i < 2; i++) {
        _xp[i] = load(json[i]);
        _xs[i] = scope_for(_xp[i]);
    }
    memset(_x_runs_of, 0, sizeof(_x_runs_of));
    _y_mode_set_before_tick = -1;
    x_dispatch("tick", 0);
    CHECK(_y_mode_set_before_tick == 1, "y's tick ran after %d mode_set, 1 expected", _y_mode_set_before_tick);
    CHECK(_x_runs_of[0] == 1 && _x_runs_of[1] == 1, "mode_set ran %d and %d times", _x_runs_of[0], _x_runs_of[1]);
    x_free();
}

/**
 * One handler raising it once (no ping-pong): every plugin, the raising one included, gets the
 * event exactly once, after the raising handler has returned; on the task that raised it, also
 * when that is not the main thread and the handler was not started by a dispatch.
 */
static void* x_go_thread(void* arg) {
    (void)arg;
    fire(_xp[0], _xs[0], "go", 0, NULL);
    return NULL;
}

static void test_deferred_once_after_handler(void) {
    _xn = 3;
    const char* json[3] = {
        ("{\"name\":\"x0\",\"events\":{\"go\":[{\"rmc_once\":[]},{\"xmark\":[]}],"
         "\"mode_set\":[{\"xprobe\":[]}]}}"),
        "{\"name\":\"x1\",\"events\":{\"mode_set\":[{\"xprobe\":[]}]}}",
        "{\"name\":\"x2\",\"events\":{\"mode_set\":[{\"xprobe\":[]}]}}",
    };
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < 3; i++) {
            _xp[i] = load(json[i]);
            _xs[i] = scope_for(_xp[i]);
        }
        _x_done = 0;
        memset(_x_runs_of, 0, sizeof(_x_runs_of));
        memset(_x_seen_done, 0, sizeof(_x_seen_done));

        if (round == 0) {
            fire(_xp[0], _xs[0], "go", 0, NULL);
        } else {
            pthread_t th;
            pthread_create(&th, NULL, x_go_thread, NULL);
            pthread_join(th, NULL);
        }

        for (int i = 0; i < 3; i++) {
            CHECK(_x_runs_of[i] == 1 && _x_seen_done[i] == 1,
                  "%s: plugin %d ran mode_set %d times, %s the raising handler returned",
                  round ? "other thread" : "main thread", i, _x_runs_of[i],
                  _x_seen_done[i] ? "after" : "before");
        }
        x_free();
        _xn = 3;
    }
    _xn = 0;
}

static int h_rmc_once(mta_plugin_t* p, mta_scope_t* s, mta_arg_t* a, uint8_t n) {
    x_dispatch("mode_set", 1);
    return mta_return_void(p, s);
}

/**
 * Runs `test` in a child process, so that a stack overflow (the runtime without its limits) is
 * one failed check, not the end of the run.
 */
static void in_child(const char* name, void (*test)(void)) {
    printf("%s\n", name);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        _fails = 0;
        test();
        fflush(stdout);
        _exit(_fails ? 1 : 0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    _checks++;
    if (WIFSIGNALED(status)) {
        _fails++;
        printf("  FAIL %s: killed by signal %d\n", name, WTERMSIG(status));
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        _fails++;
        printf("  FAIL %s: exit status %d\n", name, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <lovense plugin.json>\n", argv[0]);
        return 2;
    }

    // A test that kills its process (in_child) leaves the lines it printed.
    setvbuf(stdout, NULL, _IOLBF, 0);
    mta_init_builtins();
    mta_register_system_function("notify", h_notify, "ui:notify");
    mta_register_system_function("lock_controls", h_lock, "ui:lock");
    mta_register_system_function("no_return", h_no_return, NULL);
    mta_register_system_function("answer", h_answer, NULL);
    mta_register_system_function("record", h_record, NULL);
    mta_register_system_function("reenter", h_reenter, NULL);
    mta_register_system_function("slow", h_slow, NULL);
    mta_register_system_function("reenter_str", h_reenter_str, NULL);
    mta_register_system_function("decoy", h_decoy, NULL);
    mta_register_system_function("show", h_show, NULL);
    mta_register_system_function("fan_out", h_fan_out, NULL);
    mta_register_system_function("who", h_who, NULL);
    mta_register_system_function("ble_write", h_ble_write, "ble:write");
    mta_register_system_function("log", h_log, NULL);
    mta_register_system_function("probe", h_probe, NULL);
    mta_register_system_function("reraise", h_reraise, NULL);
    mta_register_system_function("reraise_always", h_reraise_always, NULL);
    mta_register_system_function("rmc", h_rmc, NULL);
    mta_register_system_function("rmc_once", h_rmc_once, NULL);
    mta_register_system_function("xprobe", h_xprobe, NULL);
    mta_register_system_function("xmark", h_xmark, NULL);
    mta_register_system_function("ytick", h_ytick, NULL);
    mta_register_system_function("raise_a", h_raise_a, NULL);
    mta_register_system_function("raise_b", h_raise_b, NULL);
    mta_register_event("arousal_change", "arousal:read");
    mta_register_event("connect", NULL);
    mta_set_action_observer(observer, NULL);
    mta_set_error_reporter(reporter, NULL);

    test_permissions();
    test_reentrant_queue();
    test_queued_string_args();
    test_config_schema();
    test_load_arena();
    test_cross_task_lock();
    test_driver_instances(argv[1]);
    test_instance_lifetime();
    test_free_drops_queued_pins();
    test_too_many_args();
    in_child("nesting limit: exact", test_depth_limit_exact);
    in_child("nesting limit: self recursion", test_self_recursion);
    in_child("nesting limit: mutual recursion", test_mutual_recursion);
    in_child("nesting limit: recursion in tests", test_recursion_in_tests);
    in_child("queued events: a handler raising its own event", test_event_ping_pong);
    in_child("queued events: two handlers raising each other's", test_event_ping_pong_pair);
    in_child("queued events: mode_set ping-pong ends by itself", test_event_ping_pong_ends);
    in_child("deferred dispatch: once to each plugin, after the raising handler", test_deferred_once_after_handler);
    in_child("deferred dispatch: 1 to 4 plugins answering each other", test_cross_ping_pong);
    in_child("deferred dispatch: the next plugin in the loop sees the event first", test_fanout_order);

    printf("%d/%d checks passed\n", _checks - _fails, _checks);
    return _fails ? 1 : 0;
}
