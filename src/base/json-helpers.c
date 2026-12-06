/* Thin compiled helpers over json-c (json-helpers.h, glibc builds with CONFIG_JSONC). */
#ifdef CONFIG_JSONC
#include <limits.h>
#include <string.h>

#include "base.h"
#include "json-helpers.h"

struct json_object *jobj_parse_strict(const char *text, size_t length, int depth, int exact)
{
    if (!text || length > (size_t)INT_MAX) return NULL;
    struct json_tokener *tok = json_tokener_new_ex(depth);
    if (!tok) return NULL;
    json_tokener_set_flags(tok, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    struct json_object *o = json_tokener_parse_ex(tok, text, (int)length);
    int ok = o && json_tokener_get_error(tok) == json_tokener_success &&
             json_object_is_type(o, json_type_object) &&
             (!exact || json_tokener_get_parse_end(tok) == length);
    json_tokener_free(tok);
    if (ok) return o;
    json_object_put(o);
    return NULL;
}

struct json_object *jobj_get(struct json_object *obj, const char *key)
{
    struct json_object *val = NULL;
    if (!obj || !key || !json_object_is_type(obj, json_type_object)) return NULL;
    return json_object_object_get_ex(obj, key, &val) ? val : NULL;
}

const char *jobj_str(struct json_object *obj, const char *key, const char *def)
{
    struct json_object *v = jobj_get(obj, key);
    const char *s = v && json_object_is_type(v, json_type_string) ? json_object_get_string(v) : NULL;
    return s ? s : def;
}

int64_t jobj_int64(struct json_object *obj, const char *key, int64_t def)
{
    struct json_object *v = jobj_get(obj, key);
    return v && json_object_is_type(v, json_type_int) ? json_object_get_int64(v) : def;
}

struct json_object *jobj_obj(struct json_object *obj, const char *key)
{
    struct json_object *v = jobj_get(obj, key);
    return v && json_object_is_type(v, json_type_object) ? v : NULL;
}

struct json_object *jobj_arr(struct json_object *obj, const char *key)
{
    struct json_object *v = jobj_get(obj, key);
    return v && json_object_is_type(v, json_type_array) ? v : NULL;
}

int jobj_decode_fields(struct json_object *obj, const struct json_field *fields, size_t n)
{
    if (!obj || !json_object_is_type(obj, json_type_object) || (n && !fields)) return -1;
    for (size_t i = 0; i < n; i++) {
        const struct json_field *f = &fields[i];
        int req = !!(f->flags & JSON_F_REQUIRED), strict = req || (f->flags & JSON_F_STRICT);
        struct json_object *v = jobj_get(obj, f->key);
        if (!v) { if (req) return -1; continue; }
        if (!f->ptr) return -1;
        switch (f->type) {
        case JSON_F_STR: {
            if (!json_object_is_type(v, json_type_string)) { if (strict) return -1; break; }
            const char *s = json_object_get_string(v);
            int slen = json_object_get_string_len(v);
            if (!s || slen < 0) return -1;
            size_t len = (size_t)slen;
            if (strict && (!f->size || len >= f->size || strlen(s) != len)) return -1;
            base_copy_z(f->ptr, f->size, s);
            break;
        }
        case JSON_F_INT:
        case JSON_F_I64: {
            if (!json_object_is_type(v, json_type_int)) { if (strict) return -1; break; }
            int64_t val = json_object_get_int64(v);
            if (f->type == JSON_F_I64) { *(int64_t *)f->ptr = val; break; }
            if (val < INT_MIN || val > INT_MAX) { if (strict) return -1; break; }
            *(int *)f->ptr = (int)val;
            break;
        }
        case JSON_F_BOOL:
            if (!json_object_is_type(v, json_type_boolean)) { if (strict) return -1; break; }
            *(int *)f->ptr = json_object_get_boolean(v) ? 1 : 0;
            break;
        case JSON_F_DOUBLE:
            if (!json_object_is_type(v, json_type_double) && !json_object_is_type(v, json_type_int)) {
                if (strict) return -1;
                break;
            }
            *(double *)f->ptr = json_object_get_double(v);
            break;
        default: return -1;
        }
    }
    return 0;
}
#else
typedef int base_json_unused;
#endif
