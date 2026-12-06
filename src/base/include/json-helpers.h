/* Thin helpers over json-c (compiled in base/json-helpers.c under CONFIG_JSONC). */
#ifndef LOCACHY_JSON_HELPERS_H
#define LOCACHY_JSON_HELPERS_H

#include <json-c/json.h>
#include <stddef.h>
#include <stdint.h>

enum json_field_type { JSON_F_STR, JSON_F_INT, JSON_F_BOOL, JSON_F_I64, JSON_F_DOUBLE };
enum json_field_flags {
    JSON_F_REQUIRED = 1u << 0, /* fail if key is absent or wrong type */
    JSON_F_STRICT   = 1u << 1, /* fail on wrong type, embedded NUL, or str overflow */
};

struct json_field {
    const char *key;
    enum json_field_type type;
    void *ptr;
    size_t size;    /* buffer size for JSON_F_STR */
    unsigned flags;
};

/* Return an owned object or NULL. With exact, all length bytes must be consumed. */
struct json_object *jobj_parse_strict(const char *text, size_t length, int depth, int exact);
struct json_object *jobj_get(struct json_object *obj, const char *key);
const char *jobj_str(struct json_object *obj, const char *key, const char *def);
int64_t jobj_int64(struct json_object *obj, const char *key, int64_t def);
struct json_object *jobj_obj(struct json_object *obj, const char *key);
struct json_object *jobj_arr(struct json_object *obj, const char *key);

/* Decode fields from obj (missing optional fields keep caller's preset value).
 * Returns 0 on success, -1 on missing required key or strict type/range error. */
int jobj_decode_fields(struct json_object *obj, const struct json_field *fields, size_t n);

#endif
