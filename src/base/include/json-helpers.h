/* Thin typed accessors over json-c (only for programs that already link json-c). */
#ifndef LOCACHY_JSON_HELPERS_H
#define LOCACHY_JSON_HELPERS_H

#include <json-c/json.h>
#include <stdint.h>

static inline struct json_object *jobj_get(struct json_object *obj, const char *key)
{
    struct json_object *val = NULL;
    if (!obj || !key || !json_object_is_type(obj, json_type_object)) return NULL;
    return json_object_object_get_ex(obj, key, &val) ? val : NULL;
}

static inline const char *jobj_str(struct json_object *obj, const char *key, const char *def)
{
    struct json_object *v = jobj_get(obj, key);
    if (!v || !json_object_is_type(v, json_type_string)) return def;
    const char *s = json_object_get_string(v);
    return s ? s : def;
}

static inline int64_t jobj_int64(struct json_object *obj, const char *key, int64_t def)
{
    struct json_object *v = jobj_get(obj, key);
    if (!v || !json_object_is_type(v, json_type_int)) return def;
    return json_object_get_int64(v);
}

static inline struct json_object *jobj_obj(struct json_object *obj, const char *key)
{
    struct json_object *v = jobj_get(obj, key);
    return (v && json_object_is_type(v, json_type_object)) ? v : NULL;
}

static inline struct json_object *jobj_arr(struct json_object *obj, const char *key)
{
    struct json_object *v = jobj_get(obj, key);
    return (v && json_object_is_type(v, json_type_array)) ? v : NULL;
}

#endif
