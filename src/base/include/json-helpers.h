/* Thin helpers over json-c (compiled in base/json-helpers.c under CONFIG_JSONC). */
#ifndef LOCACHY_JSON_HELPERS_H
#define LOCACHY_JSON_HELPERS_H

#include <json-c/json.h>
#include <stddef.h>
#include <stdint.h>

/* Return an owned object or NULL. With exact, all length bytes must be consumed. */
struct json_object *jobj_parse_strict(const char *text, size_t length, int depth, int exact);
struct json_object *jobj_get(struct json_object *obj, const char *key);
const char *jobj_str(struct json_object *obj, const char *key, const char *def);
int64_t jobj_int64(struct json_object *obj, const char *key, int64_t def);
struct json_object *jobj_obj(struct json_object *obj, const char *key);
struct json_object *jobj_arr(struct json_object *obj, const char *key);

#endif
