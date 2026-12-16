/* Thin helpers over json-c (compiled in base/json-helpers.c under CONFIG_JSONC). */
#ifndef LOCACHY_JSON_HELPERS_H
#define LOCACHY_JSON_HELPERS_H

#include <json-c/json.h>
#include <stddef.h>
#include <stdint.h>

enum json_field_type { JSON_F_STR, JSON_F_INT, JSON_F_BOOL, JSON_F_I64, JSON_F_DOUBLE, JSON_F_U64 };
enum json_field_flags {
    JSON_F_REQUIRED = 1u << 0, /* fail if key is absent or wrong type */
    JSON_F_STRICT   = 1u << 1, /* fail on wrong type, embedded NUL, or str overflow */
    JSON_F_NO_CTRL  = 1u << 2, /* strict string with no ASCII C0 controls or DEL */
};

struct json_field {
    const char *key;
    enum json_field_type type;
    void *ptr;      /* JSON_F_U64 requires uint64_t * and a non-negative integer */
    size_t size;    /* buffer size for JSON_F_STR */
    unsigned flags;
};

/* Return an owned object or NULL. With exact, all length bytes must be consumed. */
struct json_object *jobj_parse_strict(const char *text, size_t length, int depth, int exact);
/* Parse a whole NUL-terminated JSON object at the default depth; free with json_object_put(). */
struct json_object *jobj_parse_object(const char *text);
struct json_object *jobj_get(struct json_object *obj, const char *key);
const char *jobj_str(struct json_object *obj, const char *key, const char *def);
/* Borrow a typed string without embedded NUL; NULL key validates obj itself. */
const char *jobj_str_strict(struct json_object *obj, const char *key);
/* Require an integer in [min, max], returning 0 and optionally storing it, or -1. */
int jobj_int_range(struct json_object *obj, const char *key, int64_t min, int64_t max, int64_t *out);
int64_t jobj_int64(struct json_object *obj, const char *key, int64_t def);
struct json_object *jobj_obj(struct json_object *obj, const char *key);
struct json_object *jobj_arr(struct json_object *obj, const char *key);

/* Decode fields from obj (missing optional fields keep caller's preset value).
 * Returns 0 on success, -1 on missing required key or strict type/range error. */
int jobj_decode_fields(struct json_object *obj, const struct json_field *fields, size_t n);

#endif
