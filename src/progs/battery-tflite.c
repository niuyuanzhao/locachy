/* Dependency-free pure-C TFLite FlatBuffer + ChromiumOS ExamplePreprocessor
 * inference engine for the Adaptive Charging model.
 *
 * Preprocessor semantics follow ChromiumOS platform2:
 *   ml/proto/example_preprocessor.proto
 *   ml/example_preprocessor/example_preprocessing.cc
 *   ml/example_preprocessor/ranker_example_util.cc
 *   ml/dbus_service/tf_model_graph_executor_util.cc
 *
 * TFLite FlatBuffer layout follows tensorflow/lite/schema/schema.fbs (v3).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "battery-tflite.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --------------------------------------------------------------------------
 * Constants and limits
 * -------------------------------------------------------------------------- */

#define TFL_MAX_TENSORS        1024u
#define TFL_MAX_OPS            1024u
#define TFL_MAX_BUFFERS        4096u
#define TFL_MAX_OPCODES        256u
#define TFL_MAX_TENSOR_ELEMS   (16u * 1024u * 1024u)
#define PB_MAX_ENTRIES         65536u   /* per preprocessor list or map */
#define PB_MAX_BOUNDARIES      4096u

/* TFLite schema.fbs enums */
enum {
    TFL_TENSOR_FLOAT32 = 0,
};

enum {
    TFL_OP_FULLY_CONNECTED = 9,
    TFL_OP_SOFTMAX = 25,
};

enum {
    TFL_ACT_NONE = 0,
    TFL_ACT_RELU = 1,
};

enum {
    TFL_OPTS_NONE = 0,
    TFL_OPTS_FULLY_CONNECTED = 8,
    TFL_OPTS_SOFTMAX = 9,
};

enum {
    TFL_FC_WEIGHTS_DEFAULT = 0,
};

/* --------------------------------------------------------------------------
 * Data structures
 * -------------------------------------------------------------------------- */

/* One element of a preprocessor list: a feature name and, for a map entry,
 * its value (feature_indices: index; normalizers: divisor; bucketizers:
 * boundaries). */
struct pb_entry {
    char *name;
    size_t seq; /* position in wire order: the last duplicate key wins */
    int32_t index;
    float divisor;
    float *boundaries;
    size_t count;
};

struct pb_list {
    struct pb_entry *v;
    size_t n, cap;
};

/* ExamplePreprocessorConfig's fields, by field number - 1. */
enum {
    PB_MISSING_FEATURES,  /* 1: repeated string */
    PB_BUCKETIZERS,       /* 2: map<string, Boundaries> */
    PB_FEATURE_INDICES,   /* 3: map<string, int32> */
    PB_NORMALIZERS,       /* 4: map<string, float> */
    PB_CONVERT_TO_STRING, /* 5: repeated string */
    PB_LISTS,
};

struct preproc_cfg {
    struct pb_list list[PB_LISTS];
    size_t vec_size;
};

struct tfl_tensor {
    int32_t dims[4];
    size_t ndims;
    size_t num_elems;
    float *const_data; /* non-NULL if initialized from a non-empty buffer */
};

enum tfl_op_kind {
    OP_FULLY_CONNECTED,
    OP_SOFTMAX,
};

struct tfl_op {
    enum tfl_op_kind kind;
    int32_t in_tensor;
    int32_t weights_tensor;
    int32_t bias_tensor; /* -1 if absent */
    int32_t out_tensor;
    int32_t in_dim;
    int32_t out_dim;
    int32_t batch_dim;
    int fused_act;
    float beta;
};

struct tfl_graph {
    struct tfl_tensor *tensors;
    size_t n_tensors;
    struct tfl_op *ops;
    size_t n_ops;
    int32_t input_tensor;
    int32_t output_tensor;
};

struct bat_model {
    struct tfl_graph graph;
    struct preproc_cfg preproc;
};

/* --------------------------------------------------------------------------
 * Safe little-endian readers
 * -------------------------------------------------------------------------- */

static uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int32_t read_i32_le(const uint8_t *p)
{
    uint32_t u = read_u32_le(p);
    int32_t s;
    memcpy(&s, &u, sizeof s);
    return s;
}

static float read_f32_le(const uint8_t *p)
{
    uint32_t u = read_u32_le(p);
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

static int mul_size_overflow(size_t a, size_t b, size_t *out)
{
    if (a != 0 && b > SIZE_MAX / a)
        return -1;
    *out = a * b;
    return 0;
}

/* --------------------------------------------------------------------------
 * Safe FlatBuffer reader
 * -------------------------------------------------------------------------- */

struct fb_buf {
    const uint8_t *data;
    size_t len;
};

struct fb_table {
    size_t pos;
    size_t vtable_pos;
    uint16_t vtable_len;
    uint16_t table_len;
};

static int fb_in_bounds(const struct fb_buf *fb, size_t off, size_t n)
{
    return off <= fb->len && n <= fb->len - off;
}

static int fb_read_u16(const struct fb_buf *fb, size_t off, uint16_t *out)
{
    if (!fb_in_bounds(fb, off, 2))
        return -1;
    *out = read_u16_le(fb->data + off);
    return 0;
}

static int fb_read_u32(const struct fb_buf *fb, size_t off, uint32_t *out)
{
    if (!fb_in_bounds(fb, off, 4))
        return -1;
    *out = read_u32_le(fb->data + off);
    return 0;
}

static int fb_read_i32(const struct fb_buf *fb, size_t off, int32_t *out)
{
    if (!fb_in_bounds(fb, off, 4))
        return -1;
    *out = read_i32_le(fb->data + off);
    return 0;
}

static int fb_read_table(const struct fb_buf *fb, size_t pos, struct fb_table *t)
{
    int32_t voff;
    uint16_t vlen, tlen;
    size_t vpos;

    if (fb_read_i32(fb, pos, &voff) < 0)
        return -1;
    if (voff >= 0) {
        if ((size_t)voff > pos)
            return -1;
        vpos = pos - (size_t)voff;
    } else {
        uint32_t neg = (uint32_t)(-(int64_t)voff);
        if ((size_t)neg > fb->len - pos)
            return -1;
        vpos = pos + (size_t)neg;
    }
    if (fb_read_u16(fb, vpos, &vlen) < 0 || fb_read_u16(fb, vpos + 2, &tlen) < 0)
        return -1;
    if (vlen < 4 || (vlen & 1u) != 0 || tlen < 4)
        return -1;
    if (!fb_in_bounds(fb, vpos, vlen))
        return -1;
    if (!fb_in_bounds(fb, pos, tlen))
        return -1;

    t->pos = pos;
    t->vtable_pos = vpos;
    t->vtable_len = vlen;
    t->table_len = tlen;
    return 0;
}

/* Returns 1 and writes field's absolute offset if present, 0 if absent/default,
 * -1 if out of bounds. */
static int fb_field_pos(const struct fb_buf *fb, const struct fb_table *t,
                        size_t field_idx, size_t field_size, size_t *out_pos)
{
    size_t vslot;
    uint16_t foff;

    if (field_idx > (SIZE_MAX - 4) / 2)
        return -1;
    vslot = 4 + 2 * field_idx;
    if (vslot + 2 > t->vtable_len)
        return 0;
    if (fb_read_u16(fb, t->vtable_pos + vslot, &foff) < 0)
        return -1;
    if (foff == 0)
        return 0;
    if (foff < 4)
        return -1;
    if ((size_t)foff > t->table_len || field_size > t->table_len - (size_t)foff)
        return -1;
    if (!fb_in_bounds(fb, t->pos + (size_t)foff, field_size))
        return -1;
    *out_pos = t->pos + (size_t)foff;
    return 1;
}

/* Dereference a uoffset32 stored at `slot_pos`. */
static int fb_follow_uoff(const struct fb_buf *fb, size_t slot_pos, size_t *target)
{
    uint32_t rel;
    if (fb_read_u32(fb, slot_pos, &rel) < 0)
        return -1;
    if (rel == 0 || (size_t)rel > fb->len - slot_pos)
        return -1;
    *target = slot_pos + (size_t)rel;
    return 0;
}

/* Read a vector field: returns 1 if present (setting data_pos and count),
 * 0 if absent, -1 if malformed/out of bounds. */
static int fb_field_vector(const struct fb_buf *fb, const struct fb_table *t,
                           size_t field_idx, size_t elem_size,
                           size_t *data_pos, uint32_t *count)
{
    size_t slot, vec_pos, total_bytes;
    uint32_t n;
    int r = fb_field_pos(fb, t, field_idx, 4, &slot);
    if (r <= 0)
        return r;
    if (fb_follow_uoff(fb, slot, &vec_pos) < 0)
        return -1;
    if (fb_read_u32(fb, vec_pos, &n) < 0)
        return -1;
    if (mul_size_overflow((size_t)n, elem_size, &total_bytes) < 0)
        return -1;
    if (!fb_in_bounds(fb, vec_pos + 4, total_bytes))
        return -1;
    *data_pos = vec_pos + 4;
    *count = n;
    return 1;
}

/* A vector field with min..max elements: 0 (setting data_pos and count);
 * -1 when absent, malformed or outside that range. */
static int fb_vec_n(const struct fb_buf *fb, const struct fb_table *t, size_t field_idx, size_t elem_size,
                    uint32_t min, uint32_t max, size_t *data_pos, uint32_t *count)
{
    return fb_field_vector(fb, t, field_idx, elem_size, data_pos, count) > 0 && *count >= min &&
                   *count <= max ? 0 : -1;
}

/* 1 when a vector field is absent or present and empty, 0 when it has
 * elements or is malformed. */
static int fb_vec_empty(const struct fb_buf *fb, const struct fb_table *t, size_t field_idx, size_t elem_size)
{
    size_t pos;
    uint32_t n = 0;
    int r = fb_field_vector(fb, t, field_idx, elem_size, &pos, &n);
    return r == 0 || (r > 0 && n == 0);
}

/* An unsigned integer field of field_size bytes (1 or 4); absent means 0,
 * the schema.fbs default of every field read this way. -1 if out of bounds. */
static int fb_field_uint(const struct fb_buf *fb, const struct fb_table *t,
                         size_t field_idx, size_t field_size, uint32_t *out)
{
    size_t pos;
    int r = fb_field_pos(fb, t, field_idx, field_size, &pos);
    if (r < 0)
        return -1;
    *out = !r ? 0 : field_size == 1 ? fb->data[pos] : read_u32_le(fb->data + pos);
    return 0;
}

/* Decode the table a uoffset32 at slot_pos refers to (a table field's slot,
 * or the i-th element of a table vector at data_pos + 4 * i). */
static int fb_table_at(const struct fb_buf *fb, size_t slot_pos, struct fb_table *out)
{
    size_t target;
    return fb_follow_uoff(fb, slot_pos, &target) == 0 && fb_read_table(fb, target, out) == 0 ? 0 : -1;
}

/* A table field: 1 if present (decoded into *out), 0 if absent, -1 if malformed. */
static int fb_field_table(const struct fb_buf *fb, const struct fb_table *t,
                          size_t field_idx, struct fb_table *out)
{
    size_t slot;
    int r = fb_field_pos(fb, t, field_idx, 4, &slot);
    return r <= 0 ? r : fb_table_at(fb, slot, out) < 0 ? -1 : 1;
}

/* The int32 tensor index stored at pos: 0 if it names one of g's tensors. */
static int fb_tensor_idx(const struct fb_buf *fb, const struct tfl_graph *g, size_t pos, int32_t *idx)
{
    return fb_read_i32(fb, pos, idx) == 0 && *idx >= 0 && (size_t)*idx < g->n_tensors ? 0 : -1;
}

/* --------------------------------------------------------------------------
 * TFLite graph parsing and validation
 * -------------------------------------------------------------------------- */

static void tfl_graph_free(struct tfl_graph *g)
{
    if (!g)
        return;
    if (g->tensors) {
        for (size_t i = 0; i < g->n_tensors; i++)
            free(g->tensors[i].const_data);
        free(g->tensors);
    }
    free(g->ops);
    memset(g, 0, sizeof *g);
}

struct raw_buffer_ref {
    size_t data_pos;
    uint32_t data_len;
};

static int parse_tflite(struct tfl_graph *g, const uint8_t *buf, size_t len)
{
    struct fb_buf fb = { buf, len };
    struct fb_table root, sg;
    uint32_t version, n_opcodes, n_bufs, n_sgs, n_tensors, n_io, n_ops;
    size_t opcodes_pos, bufs_pos, sgs_pos, tvec_pos, in_pos, out_pos, opvec_pos;
    int32_t *opcode_builtins = NULL, in_idx, out_idx;
    struct raw_buffer_ref *raw_bufs = NULL;
    uint8_t *tensor_written = NULL;
    int ret = -1;

    memset(g, 0, sizeof *g);
    g->input_tensor = -1;
    g->output_tensor = -1;

    /* File identifier "TFL3" at offset 4..7; the root table's uoffset32 at 0;
     * Model.version (field 0) must be 3. */
    if (!buf || len < 12 || memcmp(buf + 4, "TFL3", 4) != 0 || fb_table_at(&fb, 0, &root) < 0 ||
        fb_field_uint(&fb, &root, 0, 4, &version) < 0 || version != 3)
        return -1;

    /* Model.operator_codes (field 1) */
    if (fb_vec_n(&fb, &root, 1, 4, 1, TFL_MAX_OPCODES, &opcodes_pos, &n_opcodes) < 0 ||
        !(opcode_builtins = calloc(n_opcodes, sizeof *opcode_builtins)))
        goto fail;
    for (uint32_t i = 0; i < n_opcodes; i++) {
        struct fb_table oc;
        size_t custom_pos;
        uint32_t dep_code, ext_bits;
        int32_t ext_code;
        /* Reject custom ops (field 1: custom_code string); deprecated_builtin_code
         * is field 0 (a byte), builtin_code field 3 (int32). */
        if (fb_table_at(&fb, opcodes_pos + (size_t)i * 4, &oc) < 0 ||
            fb_field_pos(&fb, &oc, 1, 4, &custom_pos) != 0 ||
            fb_field_uint(&fb, &oc, 0, 1, &dep_code) < 0 || fb_field_uint(&fb, &oc, 3, 4, &ext_bits) < 0)
            goto fail;
        memcpy(&ext_code, &ext_bits, sizeof ext_code);
        /* Per TFLite schema.fbs: deprecated_builtin_code is used unless it is
         * 127 (PLACEHOLDER_FOR_GREATER_OP_CODES) or builtin_code is populated. */
        int32_t code = (ext_code != 0) ? ext_code : (int32_t)dep_code;
        if ((dep_code != 0 && ext_code != 0 && ext_code != (int32_t)dep_code) ||
            (code != TFL_OP_FULLY_CONNECTED && code != TFL_OP_SOFTMAX))
            goto fail;
        opcode_builtins[i] = code;
    }

    /* Model.buffers (field 4): reject external-offset buffers (fields 1/2:
     * offset/size); Buffer.data (field 0) may be absent or empty. */
    if (fb_vec_n(&fb, &root, 4, 4, 1, TFL_MAX_BUFFERS, &bufs_pos, &n_bufs) < 0 ||
        !(raw_bufs = calloc(n_bufs, sizeof *raw_bufs)))
        goto fail;
    for (uint32_t i = 0; i < n_bufs; i++) {
        struct fb_table bt;
        size_t unused;
        if (fb_table_at(&fb, bufs_pos + (size_t)i * 4, &bt) < 0 ||
            fb_field_pos(&fb, &bt, 1, 8, &unused) != 0 || fb_field_pos(&fb, &bt, 2, 8, &unused) != 0 ||
            fb_field_vector(&fb, &bt, 0, 1, &raw_bufs[i].data_pos, &raw_bufs[i].data_len) < 0)
            goto fail;
    }

    /* Model.subgraphs (field 2): require exactly one subgraph. */
    if (fb_vec_n(&fb, &root, 2, 4, 1, 1, &sgs_pos, &n_sgs) < 0 || fb_table_at(&fb, sgs_pos, &sg) < 0)
        goto fail;

    /* SubGraph.tensors (field 0) */
    if (fb_vec_n(&fb, &sg, 0, 4, 1, TFL_MAX_TENSORS, &tvec_pos, &n_tensors) < 0 ||
        !(g->tensors = calloc(n_tensors, sizeof *g->tensors)))
        goto fail;
    g->n_tensors = n_tensors;
    for (uint32_t i = 0; i < n_tensors; i++) {
        struct tfl_tensor *ten = &g->tensors[i];
        struct fb_table tt, qt;
        size_t shape_pos, elems = 1;
        uint32_t ttype, is_var, qdt, shape_n, buf_idx;
        /* Tensor.type (field 1): must be FLOAT32 (0). Tensor.is_variable
         * (field 5): unsupported. */
        if (fb_table_at(&fb, tvec_pos + (size_t)i * 4, &tt) < 0 ||
            fb_field_uint(&fb, &tt, 1, 1, &ttype) < 0 || ttype != TFL_TENSOR_FLOAT32 ||
            fb_field_uint(&fb, &tt, 5, 1, &is_var) < 0 || is_var != 0)
            goto fail;
        /* Tensor.quantization (field 4): allow absent or empty table, reject
         * non-empty scale/zero_point/details. */
        int rq = fb_field_table(&fb, &tt, 4, &qt);
        if (rq < 0 || (rq > 0 && (!fb_vec_empty(&fb, &qt, 2, 4) || !fb_vec_empty(&fb, &qt, 3, 8) ||
                                  fb_field_uint(&fb, &qt, 4, 1, &qdt) < 0 || qdt != 0)))
            goto fail;
        /* Tensor.shape (field 0): require 1..4 positive dims. */
        if (fb_vec_n(&fb, &tt, 0, 4, 1, 4, &shape_pos, &shape_n) < 0)
            goto fail;
        ten->ndims = shape_n;
        for (uint32_t d = 0; d < shape_n; d++) {
            if (fb_read_i32(&fb, shape_pos + (size_t)d * 4, &ten->dims[d]) < 0 || ten->dims[d] <= 0 ||
                mul_size_overflow(elems, (size_t)ten->dims[d], &elems) < 0 || elems > TFL_MAX_TENSOR_ELEMS)
                goto fail;
        }
        ten->num_elems = elems;
        /* Tensor.buffer (field 2): a non-empty buffer holds exactly the
         * tensor's elements, all finite. */
        if (fb_field_uint(&fb, &tt, 2, 4, &buf_idx) < 0 || buf_idx >= n_bufs)
            goto fail;
        const struct raw_buffer_ref *rb = &raw_bufs[buf_idx];
        if (rb->data_len == 0)
            continue;
        size_t expected_bytes;
        if (mul_size_overflow(elems, 4, &expected_bytes) < 0 || rb->data_len != expected_bytes ||
            !(ten->const_data = malloc(expected_bytes)))
            goto fail;
        for (size_t e = 0; e < elems; e++) {
            ten->const_data[e] = read_f32_le(buf + rb->data_pos + e * 4);
            if (!isfinite(ten->const_data[e]))
                goto fail;
        }
    }

    /* SubGraph.inputs (field 1) and outputs (field 2): require 1 input, 1 output,
     * neither a constant. */
    if (fb_vec_n(&fb, &sg, 1, 4, 1, 1, &in_pos, &n_io) < 0 || fb_vec_n(&fb, &sg, 2, 4, 1, 1, &out_pos, &n_io) < 0 ||
        fb_tensor_idx(&fb, g, in_pos, &in_idx) < 0 || fb_tensor_idx(&fb, g, out_pos, &out_idx) < 0 ||
        g->tensors[in_idx].const_data || g->tensors[out_idx].const_data)
        goto fail;
    /* Require output shape [1, BAT_ADAPTIVE_OUTPUTS] or [BAT_ADAPTIVE_OUTPUTS],
     * and input shape [1, N] or [N]. */
    const struct tfl_tensor *gout = &g->tensors[out_idx], *gin = &g->tensors[in_idx];
    if (!((gout->ndims == 2 && gout->dims[0] == 1 && gout->dims[1] == BAT_ADAPTIVE_OUTPUTS) ||
          (gout->ndims == 1 && gout->dims[0] == BAT_ADAPTIVE_OUTPUTS)) ||
        !((gin->ndims == 2 && gin->dims[0] == 1) || gin->ndims == 1))
        goto fail;
    g->input_tensor = in_idx;
    g->output_tensor = out_idx;

    /* A tensor is written once it is a constant, the input, or an earlier
     * operator's output; an operator may only read written tensors. */
    if (!(tensor_written = calloc(g->n_tensors, 1)))
        goto fail;
    for (size_t i = 0; i < g->n_tensors; i++)
        tensor_written[i] = g->tensors[i].const_data != NULL;
    tensor_written[g->input_tensor] = 1;

    /* SubGraph.operators (field 3) */
    if (fb_vec_n(&fb, &sg, 3, 4, 1, TFL_MAX_OPS, &opvec_pos, &n_ops) < 0 ||
        !(g->ops = calloc(n_ops, sizeof *g->ops)))
        goto fail;
    g->n_ops = n_ops;
    for (uint32_t i = 0; i < n_ops; i++) {
        size_t ins_pos, outs_pos;
        uint32_t n_ins, n_outs, oc_idx, opts_type, opts2_type;
        struct fb_table opt, bot;
        int32_t in_t, out_t;
        /* Operator.opcode_index (field 0), inputs (1), outputs (2: exactly one,
         * not a constant weight buffer), builtin_options_type (3) matching the
         * presence of builtin_options (4); reject custom_options (field 5) and
         * builtin_options_2 (field 11). */
        if (fb_table_at(&fb, opvec_pos + (size_t)i * 4, &opt) < 0 ||
            fb_field_uint(&fb, &opt, 0, 4, &oc_idx) < 0 || oc_idx >= n_opcodes ||
            fb_field_vector(&fb, &opt, 1, 4, &ins_pos, &n_ins) <= 0 ||
            fb_vec_n(&fb, &opt, 2, 4, 1, 1, &outs_pos, &n_outs) < 0 ||
            fb_tensor_idx(&fb, g, outs_pos, &out_t) < 0 || g->tensors[out_t].const_data ||
            fb_field_uint(&fb, &opt, 3, 1, &opts_type) < 0)
            goto fail;
        int has_opts = fb_field_table(&fb, &opt, 4, &bot);
        if (has_opts < 0 || (opts_type == TFL_OPTS_NONE) != (has_opts == 0) || !fb_vec_empty(&fb, &opt, 5, 1) ||
            fb_field_uint(&fb, &opt, 11, 1, &opts2_type) < 0 || opts2_type != 0)
            goto fail;

        /* operator_codes admits only FULLY_CONNECTED (inputs: input, weights,
         * optional bias) and SOFTMAX (one input). The input must already be
         * written and differ from the output. */
        int fc = opcode_builtins[oc_idx] == TFL_OP_FULLY_CONNECTED;
        if ((fc ? n_ins != 2 && n_ins != 3 : n_ins != 1) || fb_tensor_idx(&fb, g, ins_pos, &in_t) < 0 ||
            !tensor_written[in_t] || in_t == out_t)
            goto fail;
        const struct tfl_tensor *it = &g->tensors[in_t], *ot = &g->tensors[out_t];

        if (fc) {
            int32_t w_t, b_t = -1;
            uint32_t act = TFL_ACT_NONE, wfmt = TFL_FC_WEIGHTS_DEFAULT, asym = 0;
            if (fb_tensor_idx(&fb, g, ins_pos + 4, &w_t) < 0 || !g->tensors[w_t].const_data ||
                (n_ins == 3 && fb_read_i32(&fb, ins_pos + 8, &b_t) < 0) ||
                (b_t != -1 && (b_t < 0 || (size_t)b_t >= g->n_tensors || !g->tensors[b_t].const_data)))
                goto fail;
            /* FullyConnectedOptions: fused_activation_function (field 0) NONE or
             * RELU, weights_format (1) DEFAULT, asymmetric_quantize_inputs (3) false. */
            if ((has_opts && (opts_type != TFL_OPTS_FULLY_CONNECTED || fb_field_uint(&fb, &bot, 0, 1, &act) < 0 ||
                              fb_field_uint(&fb, &bot, 1, 1, &wfmt) < 0 ||
                              fb_field_uint(&fb, &bot, 3, 1, &asym) < 0)) ||
                (act != TFL_ACT_NONE && act != TFL_ACT_RELU) || wfmt != TFL_FC_WEIGHTS_DEFAULT || asym != 0)
                goto fail;

            /* Validate shapes: weights [out_dim, in_dim], input [batch, in_dim],
             * output [batch, out_dim], optional bias [out_dim]. */
            const struct tfl_tensor *wt = &g->tensors[w_t];
            if (wt->ndims != 2)
                goto fail;
            int32_t out_dim = wt->dims[0], in_dim = wt->dims[1];
            size_t batch = it->num_elems / (size_t)in_dim, expected_out;
            if (it->num_elems % (size_t)in_dim != 0 || batch == 0 || batch > INT32_MAX ||
                mul_size_overflow(batch, (size_t)out_dim, &expected_out) < 0 || ot->num_elems != expected_out ||
                (b_t != -1 && (g->tensors[b_t].ndims != 1 || g->tensors[b_t].dims[0] != out_dim)))
                goto fail;

            g->ops[i] = (struct tfl_op){
                .kind = OP_FULLY_CONNECTED, .in_tensor = in_t, .weights_tensor = w_t,
                .bias_tensor = b_t, .out_tensor = out_t, .in_dim = in_dim,
                .out_dim = out_dim, .batch_dim = (int32_t)batch, .fused_act = (int)act,
            };
        } else {
            uint32_t beta_bits;
            float beta;
            /* SoftmaxOptions required: beta (field 0) finite and positive. */
            if (!has_opts || opts_type != TFL_OPTS_SOFTMAX || fb_field_uint(&fb, &bot, 0, 4, &beta_bits) < 0)
                goto fail;
            memcpy(&beta, &beta_bits, sizeof beta);
            /* Input and output have the same shape; softmax runs over the last
             * dimension. */
            if (!isfinite(beta) || beta <= 0.0f || it->ndims != ot->ndims || it->num_elems != ot->num_elems ||
                memcmp(it->dims, ot->dims, it->ndims * sizeof it->dims[0]) != 0)
                goto fail;
            int32_t last_dim = it->dims[it->ndims - 1];
            size_t batch = it->num_elems / (size_t)last_dim;
            if (batch == 0 || batch > INT32_MAX)
                goto fail;

            g->ops[i] = (struct tfl_op){
                .kind = OP_SOFTMAX, .in_tensor = in_t, .weights_tensor = -1, .bias_tensor = -1,
                .out_tensor = out_t, .in_dim = last_dim, .out_dim = last_dim,
                .batch_dim = (int32_t)batch, .beta = beta,
            };
        }
        tensor_written[out_t] = 1;
    }

    if (!tensor_written[g->output_tensor])
        goto fail;

    ret = 0;

fail:
    free(tensor_written);
    free(raw_bufs);
    free(opcode_builtins);
    if (ret < 0)
        tfl_graph_free(g);
    return ret;
}

/* --------------------------------------------------------------------------
 * Safe Protobuf wire decoder for ExamplePreprocessorConfig
 * -------------------------------------------------------------------------- */

struct pb_slice {
    const uint8_t *data;
    size_t len;
    size_t pos;
};

static int pb_read_varint(struct pb_slice *s, uint64_t *out)
{
    uint64_t val = 0;
    unsigned shift = 0;
    while (s->pos < s->len) {
        uint8_t b = s->data[s->pos++];
        if (shift == 63 && b > 1)
            return -1;
        val |= (uint64_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) {
            *out = val;
            return 0;
        }
        shift += 7;
        if (shift > 63)
            return -1;
    }
    return -1;
}

/* The next field's number and wire type; -1 at a malformed tag or field
 * number 0. */
static int pb_next_tag(struct pb_slice *s, uint32_t *fn, uint32_t *wt)
{
    uint64_t tag;
    if (pb_read_varint(s, &tag) < 0)
        return -1;
    *fn = (uint32_t)(tag >> 3);
    *wt = (uint32_t)(tag & 7u);
    return *fn == 0 ? -1 : 0;
}

static int pb_read_bytes(struct pb_slice *s, struct pb_slice *sub)
{
    uint64_t n;
    if (pb_read_varint(s, &n) < 0)
        return -1;
    if (n > s->len - s->pos)
        return -1;
    sub->data = s->data + s->pos;
    sub->len = (size_t)n;
    sub->pos = 0;
    s->pos += (size_t)n;
    return 0;
}

static int pb_read_fixed32(struct pb_slice *s, float *out)
{
    if (s->len - s->pos < 4)
        return -1;
    *out = read_f32_le(s->data + s->pos);
    s->pos += 4;
    return 0;
}

static int pb_skip_field(struct pb_slice *s, uint32_t wire_type)
{
    uint64_t dummy;
    struct pb_slice sub;
    switch (wire_type) {
    case 0:
        return pb_read_varint(s, &dummy);
    case 1:
        if (s->len - s->pos < 8)
            return -1;
        s->pos += 8;
        return 0;
    case 2:
        return pb_read_bytes(s, &sub);
    case 5:
        if (s->len - s->pos < 4)
            return -1;
        s->pos += 4;
        return 0;
    default:
        return -1;
    }
}

static char *pb_dup_string(const struct pb_slice *sub)
{
    /* Reject embedded NUL bytes so C-string lookups stay exact. */
    if (memchr(sub->data, '\0', sub->len) != NULL)
        return NULL;
    char *p = malloc(sub->len + 1);
    if (!p)
        return NULL;
    if (sub->len > 0)
        memcpy(p, sub->data, sub->len);
    p[sub->len] = '\0';
    return p;
}

static void drop_entry(struct pb_entry *e)
{
    free(e->name);
    free(e->boundaries);
}

static void preproc_free(struct preproc_cfg *p)
{
    if (!p)
        return;
    for (size_t k = 0; k < PB_LISTS; k++) {
        for (size_t i = 0; i < p->list[k].n; i++)
            drop_entry(&p->list[k].v[i]);
        free(p->list[k].v);
    }
    memset(p, 0, sizeof *p);
}

static int grow_array(void **ptr, size_t *cap, size_t elem_size, size_t max_elems)
{
    size_t new_cap = (*cap == 0) ? 16 : (*cap * 2);
    if (new_cap > max_elems)
        new_cap = max_elems;
    if (new_cap <= *cap)
        return -1;
    size_t bytes;
    if (mul_size_overflow(new_cap, elem_size, &bytes) < 0)
        return -1;
    void *np = realloc(*ptr, bytes);
    if (!np)
        return -1;
    *ptr = np;
    *cap = new_cap;
    return 0;
}

static int cmp_entry(const void *a, const void *b)
{
    const struct pb_entry *ea = a, *eb = b;
    int c = strcmp(ea->name, eb->name);
    return c != 0 ? c : (ea->seq > eb->seq) - (ea->seq < eb->seq);
}

/* Sort a list by name for O(log N) lookup and keep one entry per name: the
 * last in wire order, as protobuf maps do. */
static void sort_dedup_entries(struct pb_list *l)
{
    size_t w = 0;
    if (l->n > 1)
        qsort(l->v, l->n, sizeof *l->v, cmp_entry);
    for (size_t i = 0; i < l->n; i++) {
        if (w > 0 && strcmp(l->v[w - 1].name, l->v[i].name) == 0)
            drop_entry(&l->v[w - 1]);
        else
            w++;
        l->v[w - 1] = l->v[i];
    }
    l->n = w;
}

/* Append the floats of one Boundaries message (field 1: repeated float,
 * packed or not, finite only) to *vals, at most PB_MAX_BOUNDARIES in all
 * (protobuf merges the repeated field when the submessage appears again). */
static int parse_boundaries(struct pb_slice s, float **vals, size_t *n, size_t *cap)
{
    uint32_t fn, wt;
    while (s.pos < s.len) {
        struct pb_slice floats;
        if (pb_next_tag(&s, &fn, &wt) < 0)
            return -1;
        if (fn == 1 && wt == 5) {
            if (s.len - s.pos < 4)
                return -1;
            floats = (struct pb_slice){ s.data + s.pos, 4, 0 };
            s.pos += 4;
        } else if (fn == 1 && wt == 2) {
            if (pb_read_bytes(&s, &floats) < 0 || (floats.len % 4) != 0)
                return -1;
        } else {
            if (pb_skip_field(&s, wt) < 0)
                return -1;
            continue;
        }
        while (floats.pos < floats.len) {
            float v;
            if (pb_read_fixed32(&floats, &v) < 0 || !isfinite(v) ||
                (*n == *cap && grow_array((void **)vals, cap, sizeof **vals, PB_MAX_BOUNDARIES) < 0))
                return -1;
            (*vals)[(*n)++] = v;
        }
    }
    return 0;
}

/* One protobuf map<string, V> entry into *out: field 1 is the key
 * (length-delimited, required), field 2 the value in wire type value_wt
 * (0: varint into index, low 32 bits kept; 5: fixed32 float into divisor,
 * finite only; 2: a Boundaries message appended to boundaries). Other fields
 * are skipped. On failure the caller frees *out. */
static int parse_map_entry(struct pb_slice s, uint32_t value_wt, struct pb_entry *out)
{
    size_t cap = 0;
    uint32_t fn, wt;
    while (s.pos < s.len) {
        struct pb_slice sub;
        uint64_t raw;
        if (pb_next_tag(&s, &fn, &wt) < 0)
            return -1;
        if (fn == 1 && wt == 2) {
            if (pb_read_bytes(&s, &sub) < 0)
                return -1;
            free(out->name);
            if (!(out->name = pb_dup_string(&sub)))
                return -1;
        } else if (fn != 2 || wt != value_wt) {
            if (pb_skip_field(&s, wt) < 0)
                return -1;
        } else if (wt == 0) {
            if (pb_read_varint(&s, &raw) < 0)
                return -1;
            uint32_t lo = (uint32_t)raw;
            memcpy(&out->index, &lo, sizeof out->index);
        } else if (wt == 5) {
            if (pb_read_fixed32(&s, &out->divisor) < 0 || !isfinite(out->divisor))
                return -1;
        } else if (pb_read_bytes(&s, &sub) < 0 ||
                   parse_boundaries(sub, &out->boundaries, &out->count, &cap) < 0) {
            return -1;
        }
    }
    return out->name ? 0 : -1;
}

static int parse_preproc(struct preproc_cfg *p, const uint8_t *buf, size_t len)
{
    /* Each field's element: a plain string (-1), or a map entry whose value
     * (field 2) has this wire type. */
    static const int8_t value_wt[PB_LISTS] = { -1, 2, 0, 5, -1 };
    struct pb_slice s = { buf, len, 0 };
    uint32_t fn, wt;

    memset(p, 0, sizeof *p);
    if (!buf || len == 0)
        return -1;

    while (s.pos < s.len) {
        struct pb_slice sub;
        struct pb_entry e = {0};
        /* Strict: reject unexpected field numbers or wrong wire types for
         * ExamplePreprocessorConfig so random/corrupt inputs fail cleanly. */
        if (pb_next_tag(&s, &fn, &wt) < 0 || fn > PB_LISTS || wt != 2 || pb_read_bytes(&s, &sub) < 0)
            goto fail;
        struct pb_list *l = &p->list[fn - 1];
        if ((value_wt[fn - 1] < 0 ? !(e.name = pb_dup_string(&sub))
                                  : parse_map_entry(sub, (uint32_t)value_wt[fn - 1], &e) < 0) ||
            (l->n == l->cap && grow_array((void **)&l->v, &l->cap, sizeof *l->v, PB_MAX_ENTRIES) < 0)) {
            drop_entry(&e);
            goto fail;
        }
        e.seq = l->n;
        l->v[l->n++] = e;
    }

    const struct pb_list *fi = &p->list[PB_FEATURE_INDICES];
    if (fi->n == 0)
        goto fail;

    /* Sort map/set tables for O(log N) lookup and deduplicate map keys
     * using protobuf map semantics (last entry in wire order wins); a
     * duplicate in the convert_to_string set changes no lookup. */
    for (size_t k = PB_BUCKETIZERS; k < PB_LISTS; k++)
        sort_dedup_entries(&p->list[k]);

    /* Upstream ExamplePreprocessor::Vectorization sizes the vector to
     * config.feature_indices().size() and writes at find_index->second; every
     * index must therefore lie in [0, n_feature_indices). */
    p->vec_size = fi->n;
    for (size_t i = 0; i < fi->n; i++) {
        if (fi->v[i].index < 0 || (size_t)fi->v[i].index >= p->vec_size)
            goto fail;
    }

    return 0;

fail:
    preproc_free(p);
    return -1;
}

/* --------------------------------------------------------------------------
 * Lookup helpers
 * -------------------------------------------------------------------------- */

/* Binary search of one of the name-sorted lists (PB_BUCKETIZERS onwards). */
static const struct pb_entry *find_entry(const struct preproc_cfg *p, int list, const char *key)
{
    const struct pb_list *l = &p->list[list];
    size_t lo = 0, hi = l->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(l->v[mid].name, key);
        if (c == 0)
            return &l->v[mid];
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * ExamplePreprocessor::Process execution
 * -------------------------------------------------------------------------- */

enum work_feat_kind {
    WF_INT32,
    WF_FLOAT,
    WF_STRING,
};

struct work_feat {
    const char *name;
    enum work_feat_kind kind;
    int32_t i32;
    float f32;
    char str[32];
};

/* The value of an int32 or float feature. */
static float wf_number(const struct work_feat *w)
{
    return w->kind == WF_INT32 ? (float)w->i32 : w->f32;
}

/* The index of the feature named name among wf[0..n), or n. */
static size_t wf_find(const struct work_feat *wf, size_t n, const char *name)
{
    size_t j = 0;
    while (j < n && strcmp(wf[j].name, name) != 0)
        j++;
    return j;
}

/* Set vec at the feature index of "prefix" or, with a non-empty suffix,
 * "prefix_suffix" (upstream FeatureFullname); a key with no index is ignored. */
static int set_vector_key(const struct preproc_cfg *p, float *vec,
                          const char *prefix, const char *suffix, float value)
{
    char *key = NULL;
    if (suffix && *suffix && asprintf(&key, "%s_%s", prefix, suffix) < 0)
        return -1;
    const struct pb_entry *e = find_entry(p, PB_FEATURE_INDICES, key ? key : prefix);
    if (e)
        vec[e->index] = value;
    free(key);
    return 0;
}

static int preprocess_features(const struct preproc_cfg *p,
                               const struct bat_feature *feats, size_t n,
                               float *vec)
{
    struct work_feat *wf = NULL;
    size_t n_wf = 0;
    int ret = -1;

    memset(vec, 0, p->vec_size * sizeof *vec);

    if (n > 0) {
        if (!feats)
            return -1;
        wf = calloc(n, sizeof *wf);
        if (!wf)
            return -1;
        /* Deduplicate input features by name (last write wins, matching
         * protobuf RankerExample map<string, Feature>). */
        for (size_t i = 0; i < n; i++) {
            const struct bat_feature *src = &feats[i];
            if (!src->name || !isfinite(src->value))
                goto out;
            if (src->kind == BAT_FEAT_INT32
                    ? src->value < (double)INT32_MIN || src->value > (double)INT32_MAX
                    : src->kind != BAT_FEAT_FLOAT || src->value < -(double)FLT_MAX ||
                          src->value > (double)FLT_MAX)
                goto out;
            size_t slot = wf_find(wf, n_wf, src->name);
            if (slot == n_wf)
                n_wf++;
            wf[slot] = src->kind == BAT_FEAT_INT32
                           ? (struct work_feat){ .name = src->name, .kind = WF_INT32, .i32 = (int32_t)src->value }
                           : (struct work_feat){ .name = src->name, .kind = WF_FLOAT, .f32 = (float)src->value };
        }
    }

    /* Step 1: AddMissingFeatures (example_preprocessing.cc lines 49-61).
     * For every name in config.missing_features not present in the example,
     * emit "_MissingFeature_<name>" = 1.0 if present in feature_indices. */
    const struct pb_list *missing = &p->list[PB_MISSING_FEATURES];
    for (size_t i = 0; i < missing->n; i++) {
        if (wf_find(wf, n_wf, missing->v[i].name) == n_wf &&
            set_vector_key(p, vec, "_MissingFeature", missing->v[i].name, 1.0f) < 0)
            goto out;
    }

    /* Step 2: NormalizeFeatures (example_preprocessing.cc lines 107-128).
     * Runs before AddBucketizedFeatures in upstream ExamplePreprocessor::Process
     * (lines 42-46). If present as int32 or float: divide by divisor (failing if
     * divisor == 0, matching AcceptablePreprocessResult rejecting kNormalizerIsZero),
     * clamp to [-1.0f, 1.0f], and replace the feature as float. */
    for (size_t j = 0; j < n_wf; j++) {
        const struct pb_entry *nr = find_entry(p, PB_NORMALIZERS, wf[j].name);
        if (!nr)
            continue;
        if (nr->divisor == 0.0f)
            goto out;
        float val = wf_number(&wf[j]) / nr->divisor;
        if (val < -1.0f)
            val = -1.0f;
        else if (val > 1.0f)
            val = 1.0f;
        wf[j].kind = WF_FLOAT;
        wf[j].f32 = val;
    }

    /* Step 3: AddBucketizedFeatures (example_preprocessing.cc lines 63-105).
     * For each present feature in config.bucketizers (int32 or float): find the
     * first index where value < boundaries[index] (or boundaries.size() if none)
     * and replace the feature with string(index). */
    for (size_t j = 0; j < n_wf; j++) {
        const struct pb_entry *b = find_entry(p, PB_BUCKETIZERS, wf[j].name);
        if (!b)
            continue;
        float val = wf_number(&wf[j]);
        size_t idx = 0;
        while (idx < b->count && !(val < b->boundaries[idx]))
            idx++;
        wf[j].kind = WF_STRING;
        snprintf(wf[j].str, sizeof wf[j].str, "%zu", idx);
    }

    /* Step 4: ConvertToStringFeatures (example_preprocessing.cc lines 130-156).
     * Int32 becomes decimal string; string stays string; float is rejected
     * (upstream sets kNonConvertibleToStringFeatureType, which
     * AcceptablePreprocessResult rejects). */
    for (size_t j = 0; j < n_wf; j++) {
        if (!find_entry(p, PB_CONVERT_TO_STRING, wf[j].name) || wf[j].kind == WF_STRING)
            continue;
        if (wf[j].kind != WF_INT32)
            goto out;
        wf[j].kind = WF_STRING;
        snprintf(wf[j].str, sizeof wf[j].str, "%d", wf[j].i32);
    }

    /* Step 5: Vectorization via ExampleFloatIterator semantics
     * (example_preprocessing.cc lines 158-231).
     * - int32/float -> key is feature_name, value is float(value)
     * - string      -> key is FeatureFullname(feature_name, string_value), value 1.0
     * Missing feature_indices entries are ignored (kNoFeatureIndexFound is
     * accepted by AcceptablePreprocessResult). */
    for (size_t j = 0; j < n_wf; j++) {
        int str = wf[j].kind == WF_STRING;
        if (set_vector_key(p, vec, wf[j].name, str ? wf[j].str : NULL, str ? 1.0f : wf_number(&wf[j])) < 0)
            goto out;
    }

    ret = 0;

out:
    free(wf);
    return ret;
}

/* --------------------------------------------------------------------------
 * Graph execution
 * -------------------------------------------------------------------------- */

static int run_graph(const struct tfl_graph *g, const float *input_vec,
                     double out[BAT_ADAPTIVE_OUTPUTS])
{
    float **slots = calloc(g->n_tensors, sizeof *slots);
    if (!slots)
        return -1;
    int ret = -1;

    for (size_t i = 0; i < g->n_tensors; i++) {
        if (g->tensors[i].const_data) {
            slots[i] = g->tensors[i].const_data;
        } else {
            slots[i] = calloc(g->tensors[i].num_elems, sizeof(float));
            if (!slots[i])
                goto out;
        }
    }

    memcpy(slots[g->input_tensor], input_vec,
           g->tensors[g->input_tensor].num_elems * sizeof(float));

    for (size_t i = 0; i < g->n_ops; i++) {
        const struct tfl_op *op = &g->ops[i];
        if (op->kind == OP_FULLY_CONNECTED) {
            const float *x = slots[op->in_tensor];
            const float *w = slots[op->weights_tensor];
            const float *b = (op->bias_tensor >= 0) ? slots[op->bias_tensor] : NULL;
            float *y = slots[op->out_tensor];
            size_t in_dim = (size_t)op->in_dim;
            size_t out_dim = (size_t)op->out_dim;
            size_t batch = (size_t)op->batch_dim;

            for (size_t n = 0; n < batch; n++) {
                const float *xn = x + n * in_dim;
                float *yn = y + n * out_dim;
                for (size_t r = 0; r < out_dim; r++) {
                    const float *wr = w + r * in_dim;
                    float acc = b ? b[r] : 0.0f;
                    for (size_t c = 0; c < in_dim; c++)
                        acc += wr[c] * xn[c];
                    if (op->fused_act == TFL_ACT_RELU && acc < 0.0f)
                        acc = 0.0f;
                    yn[r] = acc;
                }
            }
        } else if (op->kind == OP_SOFTMAX) {
            const float *x = slots[op->in_tensor];
            float *y = slots[op->out_tensor];
            size_t dim = (size_t)op->in_dim;
            size_t batch = (size_t)op->batch_dim;
            double beta = (double)op->beta;

            for (size_t n = 0; n < batch; n++) {
                const float *xn = x + n * dim;
                float *yn = y + n * dim;
                float max_val = xn[0];
                for (size_t c = 1; c < dim; c++) {
                    if (xn[c] > max_val)
                        max_val = xn[c];
                }
                double sum = 0.0;
                for (size_t c = 0; c < dim; c++) {
                    double e = exp(((double)xn[c] - (double)max_val) * beta);
                    sum += e;
                }
                if (!(sum > 0.0) || !isfinite(sum))
                    goto out;
                for (size_t c = 0; c < dim; c++) {
                    double e = exp(((double)xn[c] - (double)max_val) * beta);
                    yn[c] = (float)(e / sum);
                }
            }
        } else {
            goto out;
        }
    }

    const float *final_out = slots[g->output_tensor];
    for (size_t i = 0; i < BAT_ADAPTIVE_OUTPUTS; i++) {
        if (!isfinite(final_out[i]))
            goto out;
        out[i] = (double)final_out[i];
    }

    ret = 0;

out:
    for (size_t i = 0; i < g->n_tensors; i++) {
        if (slots[i] && slots[i] != g->tensors[i].const_data)
            free(slots[i]);
    }
    free(slots);
    return ret;
}

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */

int bat_model_load(struct bat_model **out, const void *tflite, size_t tflite_len,
                   const void *preproc, size_t preproc_len)
{
    if (!out)
        return -1;
    *out = NULL;
    if (!tflite || tflite_len == 0 || !preproc || preproc_len == 0)
        return -1;

    struct bat_model *m = calloc(1, sizeof *m);
    if (!m)
        return -1;

    if (parse_tflite(&m->graph, (const uint8_t *)tflite, tflite_len) < 0)
        goto fail;
    if (parse_preproc(&m->preproc, (const uint8_t *)preproc, preproc_len) < 0)
        goto fail;

    /* Preprocessor vector width must match the graph's input tensor size. */
    if (m->graph.tensors[m->graph.input_tensor].num_elems != m->preproc.vec_size)
        goto fail;

    *out = m;
    return 0;

fail:
    bat_model_free(m);
    return -1;
}

int bat_model_predict(const struct bat_model *m, const struct bat_feature *feats,
                      size_t n, double out[BAT_ADAPTIVE_OUTPUTS])
{
    if (!m || !out || (n > 0 && !feats))
        return -1;

    float *vec = calloc(m->preproc.vec_size, sizeof *vec);
    if (!vec)
        return -1;

    int ret = -1;
    if (preprocess_features(&m->preproc, feats, n, vec) == 0 &&
        run_graph(&m->graph, vec, out) == 0)
        ret = 0;

    free(vec);
    return ret;
}

void bat_model_free(struct bat_model *m)
{
    if (!m)
        return;
    tfl_graph_free(&m->graph);
    preproc_free(&m->preproc);
    free(m);
}
