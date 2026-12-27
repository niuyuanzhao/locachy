/* Thin compiled helpers over json-c (json-helpers.h, glibc builds with CONFIG_JSONC). */
#ifdef CONFIG_JSONC
#include <errno.h>
#include <limits.h>
#include <string.h>

#include "base.h"
#include "exec.h"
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

struct json_object *jobj_parse_object(const char *text)
{
    if (!text) return NULL;
    size_t len = strlen(text);
    while (len && (text[len - 1] == ' ' || text[len - 1] == '\t' || text[len - 1] == '\r' || text[len - 1] == '\n'))
        len--;
    return jobj_parse_strict(text, len, JSON_TOKENER_DEFAULT_DEPTH, 1);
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

const char *jobj_str_strict(struct json_object *obj, const char *key)
{
    struct json_object *v = key ? jobj_get(obj, key) : obj;
    if (!v || !json_object_is_type(v, json_type_string)) return NULL;
    const char *s = json_object_get_string(v);
    return s && strlen(s) == (size_t)json_object_get_string_len(v) ? s : NULL;
}

int jobj_int_range(struct json_object *obj, const char *key, int64_t min, int64_t max, int64_t *out)
{
    struct json_object *v = jobj_get(obj, key);
    if (!v || !json_object_is_type(v, json_type_int)) return -1;
    errno = 0;
    int64_t x = json_object_get_int64(v);
    if (errno || x < min || x > max) return -1;
    if (out) *out = x;
    return 0;
}

void jobj_cleanse_keys(struct json_object *obj, const char *const *keys, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        struct json_object *v = jobj_get(obj, keys[i]);
        if (json_object_is_type(v, json_type_string))
            explicit_bzero((void *)json_object_get_string(v), (size_t)json_object_get_string_len(v));
    }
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

int jobj_arr_len(struct json_object *arr)
{
    if (!arr || !json_object_is_type(arr, json_type_array)) return 0;
    size_t n = json_object_array_length(arr);
    return n > INT_MAX ? INT_MAX : (int)n;
}

const char *jobj_arr_str(struct json_object *arr, int i)
{
    const char *s = i >= 0 && i < jobj_arr_len(arr) ?
        jobj_str_strict(json_object_array_get_idx(arr, (size_t)i), NULL) : NULL;
    return s ? s : "";
}

int jobj_arr_has(struct json_object *arr, const char *text)
{
    for (int i = 0, n = jobj_arr_len(arr); text && i < n; i++) {
        const char *s = jobj_arr_str(arr, i);
        if (*s && strcmp(s, text) == 0) return 1;
    }
    return 0;
}

int jobj_arr_copy_strs(struct json_object *arr, void *rows, size_t stride, int max,
                       int words_only, const char *const *fallback)
{
    int n = 0;
    for (int i = 0, len = jobj_arr_len(arr); i < len && n < max; i++) {
        const char *s = jobj_arr_str(arr, i);
        if (*s && (!words_only || (strlen(s) < stride && !strpbrk(s, " \t\r\n"))))
            base_copy_z((char *)rows + (size_t)n++ * stride, stride, s);
    }
    if (!n && fallback)
        for (; n < max && fallback[n]; n++)
            base_copy_z((char *)rows + (size_t)n * stride, stride, fallback[n]);
    return n;
}

struct json_object *base_run_json(char *const argv[], char *buf, size_t size, int timeout_ms)
{
    if (!buf || !size || base_run_capture(argv, buf, size, NULL, 0, timeout_ms) != 0) return NULL;
    return jobj_parse_object(buf);
}

int jobj_decode_fields(struct json_object *obj, const struct json_field *fields, size_t n)
{
    if (!obj || !json_object_is_type(obj, json_type_object) || (n && !fields)) return -1;
    for (size_t i = 0; i < n; i++) {
        const struct json_field *f = &fields[i];
        int req = !!(f->flags & JSON_F_REQUIRED), strict = req || (f->flags & (JSON_F_STRICT | JSON_F_NO_CTRL));
        struct json_object *v = NULL;
        if (!f->key || !json_object_object_get_ex(obj, f->key, &v) || !v) { if (req) return -1; continue; }
        if (!f->ptr) return -1;
        switch (f->type) {
        case JSON_F_STR: {
            if (!json_object_is_type(v, json_type_string)) { if (strict) return -1; break; }
            const char *s = strict ? jobj_str_strict(v, NULL) : json_object_get_string(v);
            if (!s || (strict && strlen(s) >= f->size)) return -1;
            if (f->flags & JSON_F_NO_CTRL)
                for (const unsigned char *p = (const unsigned char *)s; *p; p++)
                    if (*p < 32 || *p == 127) return -1;
            base_copy_z(f->ptr, f->size, s);
            break;
        }
        case JSON_F_INT:
        case JSON_F_I64:
        case JSON_F_U64: {
            if (!json_object_is_type(v, json_type_int)) { if (strict) return -1; break; }
            int64_t val = json_object_get_int64(v);
            if (f->type == JSON_F_U64) {
                if (val < 0) { if (strict) return -1; break; }
                *(uint64_t *)f->ptr = json_object_get_uint64(v);
                break;
            }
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
