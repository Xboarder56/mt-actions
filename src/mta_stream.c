/**
 * Plugin loading a part at a time: mta_load_plugin_stream().
 *
 * mta_load_plugin() needs the whole file parsed: the text and then its cJSON tree, some four
 * times the file's size, to build a plugin that is smaller than the file. This loader walks the
 * top-level object itself and hands cJSON one member at a time (for "functions" and "events",
 * one function or event at a time), so cJSON still reads every byte of every value and key, and
 * the steps that build the plugin (mta_parse.c) get the items they would get from the whole tree.
 *
 * What makes the two loaders agree:
 *   - The walk between members mirrors cJSON's parse_object(): whitespace is any byte up to 32,
 *     a key starts with '"', then ':', a value, then ',' or '}'.
 *   - A part's extent is found without parsing (skip_value()), then cJSON must parse exactly
 *     that extent, no byte more or less. skip_value() is right for every text cJSON accepts; for
 *     one it does not, cJSON refuses the part or stops short of its end, and the load is refused.
 *   - A value must start as cJSON's parse_value() requires, so a part never starts with
 *     whitespace or a byte order mark, which cJSON would skip at the start of a text only.
 *   - The first member of each name counts, names compared as cJSON_GetObjectItem() does
 *     (escapes decoded by cJSON itself, letter case ignored); the sections are read in
 *     mta_load_plugin()'s order, not the file's.
 *   - Members the loader has no use for are parsed too, and thrown away: a file with a
 *     malformed one is refused, as it is when parsed whole.
 */
#include "mt_actions_internal.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char* TAG __attribute__((unused)) = "mt-actions:stream";

// Bytes of the text held while walking it.
#ifndef MTA_STREAM_WINDOW
#define MTA_STREAM_WINDOW 512
#endif

#define NO_OFFSET ((size_t)-1)

typedef struct {
    const mta_source_t* source;
    size_t window_at;
    size_t window_size;
    bool read_failed;
    bool too_deep;
    bool too_large; // a part was larger than MTA_STREAM_PART_MAX
    uint8_t window[MTA_STREAM_WINDOW];
} stream_t;

/** One member of an object: where its key (quotes included) and its value are. */
typedef struct {
    size_t key_at;
    size_t key_size;
    size_t value_at;
    size_t value_size;
} member_t;

/** Walks the members of the object that starts at `at`. */
typedef struct {
    size_t at;    // next byte to look at
    size_t end;   // the object lies before this
    int depth;    // nesting depth of the object itself (the top-level object: 1)
    bool started;
    bool done;    // the closing '}' was read; `at` is the byte after it
} walk_t;

/** The byte at `at`, or -1 past `end` or if the read failed. */
static int byte_at(stream_t* stream, size_t at, size_t end) {
    // A read that failed is not tried again: the load is over.
    if (at >= end || stream->read_failed) return -1;

    if (at < stream->window_at || at - stream->window_at >= stream->window_size) {
        size_t size = stream->source->size - at;
        if (size > sizeof(stream->window)) size = sizeof(stream->window);

        stream->window_at = at;
        stream->window_size = 0;

        if (stream->source->read(stream->source->user, at, stream->window, size) != size) {
            stream->read_failed = true;
            return -1;
        }

        stream->window_size = size;
    }

    return stream->window[at - stream->window_at];
}

static size_t skip_whitespace(stream_t* stream, size_t at, size_t end) {
    for (;;) {
        int c = byte_at(stream, at, end);
        if (c < 0 || c > 32) return at;
        at++;
    }
}

/** The offset after the string that starts at `at` (its opening quote). */
static size_t skip_string(stream_t* stream, size_t at, size_t end) {
    at++;

    for (;;) {
        int c = byte_at(stream, at, end);
        if (c < 0) return NO_OFFSET;
        at++;
        if (c == '"') return at;

        if (c == '\\') {
            if (byte_at(stream, at, end) < 0) return NO_OFFSET;
            at++;
        }
    }
}

/**
 * The offset after the value that starts at `at`, found by its brackets and quotes alone.
 * `depth` is the nesting depth the value would have if it is an object or array.
 */
static size_t skip_value(stream_t* stream, size_t at, size_t end, int depth) {
    int c = byte_at(stream, at, end);

    if (c == '"') return skip_string(stream, at, end);

    if (c == '{' || c == '[') {
        int open = 0;
        int max_depth = stream->source->max_depth;

        for (;;) {
            c = byte_at(stream, at, end);
            if (c < 0) return NO_OFFSET;

            if (c == '"') {
                at = skip_string(stream, at, end);
                if (at == NO_OFFSET) return NO_OFFSET;
                continue;
            }

            at++;

            if (c == '{' || c == '[') {
                open++;

                if (max_depth != 0 && depth + open - 1 > max_depth) {
                    stream->too_deep = true;
                    return NO_OFFSET;
                }
            } else if (c == '}' || c == ']') {
                if (--open == 0) return at;
            }
        }
    }

    // A number or true/false/null, as cJSON's parse_value() tells them by their first byte.
    if (c != '-' && !(c >= '0' && c <= '9') && c != 't' && c != 'f' && c != 'n') return NO_OFFSET;

    for (;;) {
        at++;
        c = byte_at(stream, at, end);
        if (c < 0) return stream->read_failed ? NO_OFFSET : at;
        if (c <= 32 || c == ',' || c == '}' || c == ']') return at;
    }
}

/** Starts a walk of the object at `at` (which must be its '{'). */
static bool walk_begin(stream_t* stream, walk_t* walk, size_t at, size_t end, int depth) {
    if (byte_at(stream, at, end) != '{') return false;

    if (stream->source->max_depth != 0 && depth > stream->source->max_depth) {
        stream->too_deep = true;
        return false;
    }

    walk->at = at + 1;
    walk->end = end;
    walk->depth = depth;
    walk->started = false;
    walk->done = false;
    return true;
}

/**
 * The next member of the object. 1: `member` is set. 0: there are no more (walk->done).
 * -1: the text is not an object as cJSON reads one, or could not be read.
 */
static int walk_next(stream_t* stream, walk_t* walk, member_t* member) {
    size_t at = skip_whitespace(stream, walk->at, walk->end);
    int c = byte_at(stream, at, walk->end);

    if (!walk->started) {
        walk->started = true;

        if (c == '}') {
            walk->at = at + 1;
            walk->done = true;
            return 0;
        }
    } else {
        if (c == '}') {
            walk->at = at + 1;
            walk->done = true;
            return 0;
        }

        if (c != ',') return -1;
        at = skip_whitespace(stream, at + 1, walk->end);
        c = byte_at(stream, at, walk->end);
    }

    if (c != '"') return -1;

    member->key_at = at;
    at = skip_string(stream, at, walk->end);
    if (at == NO_OFFSET) return -1;
    member->key_size = at - member->key_at;

    at = skip_whitespace(stream, at, walk->end);
    if (byte_at(stream, at, walk->end) != ':') return -1;
    at = skip_whitespace(stream, at + 1, walk->end);

    member->value_at = at;
    at = skip_value(stream, at, walk->end, walk->depth + 1);
    if (at == NO_OFFSET) return -1;
    member->value_size = at - member->value_at;

    walk->at = at;
    return 1;
}

/** Parses `size` bytes of `text` with cJSON, which must take all of them and no fewer. */
static cJSON* parse_exactly(const char* text, size_t size) {
    const char* parsed_to = NULL;
    cJSON* item = cJSON_ParseWithLengthOpts(text, size, &parsed_to, 0);

    if (item != NULL && parsed_to != text + size) {
        cJSON_Delete(item);
        item = NULL;
    }

    return item;
}

/**
 * `size` bytes of the text from `at` on, in a block for the caller to free. NULL if not, or if
 * that is more than one part may be (MTA_STREAM_PART_MAX).
 */
static char* read_text(stream_t* stream, size_t at, size_t size) {
    if (stream->read_failed) return NULL;

    if (size > MTA_STREAM_PART_MAX) {
        stream->too_large = true;
        return NULL;
    }

    char* text = malloc(size != 0 ? size : 1);
    if (text == NULL) return NULL;

    if (stream->source->read(stream->source->user, at, text, size) != size) {
        stream->read_failed = true;
        free(text);
        return NULL;
    }

    return text;
}

/** The member's name, as cJSON gives it: escapes decoded. For the caller to cJSON_free(). */
static char* read_key(stream_t* stream, const member_t* member) {
    char* text = read_text(stream, member->key_at, member->key_size);
    if (text == NULL) return NULL;

    cJSON* key = parse_exactly(text, member->key_size);
    free(text);

    char* name = NULL;

    if (key != NULL && cJSON_IsString(key)) {
        name = key->valuestring;
        key->valuestring = NULL;
    }

    cJSON_Delete(key);
    return name;
}

/**
 * The member as the item the whole text's tree would hold for it: the parsed value, named by
 * the key. For the caller to cJSON_Delete(). NULL if it cannot be read or parsed.
 */
static cJSON* read_member(stream_t* stream, const member_t* member) {
    // One read for the key and the value: they are next to each other.
    size_t value_from = member->value_at - member->key_at;
    char* text = read_text(stream, member->key_at, value_from + member->value_size);
    if (text == NULL) return NULL;

    cJSON* item = parse_exactly(text + value_from, member->value_size);
    cJSON* key = item != NULL ? parse_exactly(text, member->key_size) : NULL;
    free(text);

    if (key == NULL || !cJSON_IsString(key) || key->valuestring == NULL) {
        cJSON_Delete(key);
        cJSON_Delete(item);
        return NULL;
    }

    // The key's text becomes the item's name, which cJSON_Delete(item) frees.
    item->string = key->valuestring;
    key->valuestring = NULL;
    cJSON_Delete(key);
    return item;
}

/** As cJSON_GetObjectItem() compares a member's name to the one asked for. */
static bool same_name(const char* a, const char* b) {
    for (; tolower((unsigned char)*a) == tolower((unsigned char)*b); a++, b++) {
        if (*a == '\0') return true;
    }

    return false;
}

/**
 * Loads the functions or events from the object in `member`, a member of it at a time.
 * False if the object is not as cJSON reads one, or a member cannot be read or parsed.
 */
static bool load_callables(
    stream_t* stream, mta_plugin_t* plugin, mta_load_section_t section, const member_t* object
) {
    size_t end = object->value_at + object->value_size;
    walk_t walk;
    member_t member;
    size_t count = 0;
    int next;

    if (!walk_begin(stream, &walk, object->value_at, end, 2)) return false;
    while ((next = walk_next(stream, &walk, &member)) == 1) count++;
    if (next < 0 || walk.at != end) return false;

    bool load = mta_load_callables_begin(plugin, section, count);

    // Each member is parsed even if none is loaded (no memory for the table, or too many of
    // them: the load fails then), so that a malformed one refuses the text here as well.
    if (!walk_begin(stream, &walk, object->value_at, end, 2)) return false;
    size_t index = 0;

    while ((next = walk_next(stream, &walk, &member)) == 1) {
        cJSON* item = read_member(stream, &member);
        if (item == NULL) return false;
        if (load && index < count) mta_load_callable(plugin, section, (uint16_t)index, item);
        cJSON_Delete(item);
        index++;

        // Nothing more can come of it: the plugin is given up at the end.
        if (!load && plugin->load_failed) return true;
    }

    return next == 0 && index == count;
}

mta_load_result_t mta_load_plugin_stream(mta_plugin_t** out, const mta_source_t* source) {
    if (out == NULL) return MTA_LOAD_NOT_STREAMED;
    *out = NULL;
    if (source == NULL || source->read == NULL) return MTA_LOAD_NOT_STREAMED;

    stream_t* stream = calloc(1, sizeof(stream_t));
    if (stream == NULL) return MTA_LOAD_NOT_LOADED;
    stream->source = source;

    mta_plugin_t* plugin = NULL;
    mta_load_result_t result = MTA_LOAD_NOT_STREAMED;
    size_t end = source->size;

    // As cJSON starts a text: a byte order mark (in a text of 5 bytes or more), then whitespace.
    size_t at = 0;

    if (end >= 5 && byte_at(stream, 0, end) == 0xEF && byte_at(stream, 1, end) == 0xBB &&
        byte_at(stream, 2, end) == 0xBF) {
        at = 3;
    }

    at = skip_whitespace(stream, at, end);

    // First the whole top-level object: where the first member of each section's name is. The
    // members that are not are parsed and dropped here, while nothing else is held.
    member_t sections[MTA_LOAD_SECTION_COUNT];
    bool found[MTA_LOAD_SECTION_COUNT] = { false };
    walk_t walk;
    member_t member;
    int next;

    if (!walk_begin(stream, &walk, at, end, 1)) goto done;

    while ((next = walk_next(stream, &walk, &member)) == 1) {
        char* name = read_key(stream, &member);
        if (name == NULL) goto done;

        int section = -1;

        for (int i = 0; i < MTA_LOAD_SECTION_COUNT && section < 0; i++) {
            if (!found[i] && same_name(MTA_LOAD_SECTION_KEYS[i], name)) section = i;
        }

        cJSON_free(name);

        if (section >= 0) {
            found[section] = true;
            sections[section] = member;
            continue;
        }

        cJSON* unused = read_member(stream, &member);
        if (unused == NULL) goto done;
        cJSON_Delete(unused);
    }

    // What follows the object is not read: cJSON_ParseWithLength() does not look at it either.
    if (next < 0) goto done;

    plugin = mta_load_begin();

    if (plugin == NULL) {
        result = MTA_LOAD_NOT_LOADED;
        goto done;
    }

    for (int section = 0; section < MTA_LOAD_SECTION_COUNT; section++) {
        bool callables = section == MTA_LOAD_FUNCTIONS || section == MTA_LOAD_EVENTS;

        if (!found[section]) {
            mta_load_section(plugin, section, NULL);
            continue;
        }

        const member_t* from = &sections[section];

        if (callables && byte_at(stream, from->value_at, end) == '{') {
            if (!load_callables(stream, plugin, section, from)) goto done;
            continue;
        }

        cJSON* item = read_member(stream, from);
        if (item == NULL) goto done;
        mta_load_section(plugin, section, item);
        cJSON_Delete(item);
    }

    // A failed read ends every path above before this point.
    *out = mta_load_finish(plugin);
    plugin = NULL;
    result = *out != NULL ? MTA_LOAD_OK : MTA_LOAD_NOT_LOADED;

done:
    if (plugin != NULL) mta_load_discard(plugin);

    if (result != MTA_LOAD_OK) {
        if (stream->read_failed) {
            result = MTA_LOAD_READ_FAILED;
        } else if (stream->too_large) {
            // Not for the whole-text loader either, which would need more memory still.
            result = MTA_LOAD_NOT_LOADED;
            MTA_LOGW(TAG, "Plugin has a part larger than %u bytes", (unsigned)MTA_STREAM_PART_MAX);
        }

        if (stream->too_deep) {
            MTA_LOGW(TAG, "Plugin nested deeper than %u levels", (unsigned)source->max_depth);
        }
    }

    free(stream);
    return result;
}
