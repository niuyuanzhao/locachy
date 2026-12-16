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

/* Read 2 or 4 little-endian unsigned bytes from fb at off; -1 if out of bounds. */
static int fb_read_u(const struct fb_buf *fb, size_t off, size_t n, uint32_t *out)
{
    if (n > sizeof *out || off > fb->len || n > fb->len - off) return -1;
    uint32_t value = 0;
    for (size_t i = 0; i < n; i++) value |= (uint32_t)fb->data[off + i] << (8 * i);
    *out = value;
    return 0;
}

static int fb_field_pos(const struct fb_buf *fb, const struct fb_table *t,
                        size_t field_idx, size_t field_size, size_t *out_pos)
{
    uint32_t foff;
    if (field_idx > (SIZE_MAX - 4) / 2)
        return -1;
    size_t vslot = 4 + 2 * field_idx;
    if (vslot + 2 > t->vtable_len)
        return 0;
    if (fb_read_u(fb, t->vtable_pos + vslot, 2, &foff) < 0)
        return -1;
    if (foff == 0)
        return 0;
    if (foff < 4 || (size_t)foff > t->table_len || field_size > t->table_len - (size_t)foff ||
        t->pos + (size_t)foff > fb->len || field_size > fb->len - (t->pos + (size_t)foff))
        return -1;
    *out_pos = t->pos + (size_t)foff;
    return 1;
}

/* Read a vector field with min..max elements: 0 (setting data_pos and count);
 * -1 when absent (if min > 0), malformed, or outside [min, max]. */
static int fb_vec_n(const struct fb_buf *fb, const struct fb_table *t, size_t field_idx, size_t elem_size,
                    uint32_t min, uint32_t max, size_t *data_pos, uint32_t *count)
{
    size_t slot, total_bytes;
    uint32_t rel, n = 0;
    int r = fb_field_pos(fb, t, field_idx, 4, &slot);
    if (r < 0 || (!r && min > 0)) return -1;
    size_t pos = 0;
    if (r > 0) {
        if (fb_read_u(fb, slot, 4, &rel) < 0 || !rel || (size_t)rel > fb->len - slot) return -1;
        size_t vec_pos = slot + (size_t)rel;
        if (fb_read_u(fb, vec_pos, 4, &n) < 0 || n < min || n > max ||
            __builtin_mul_overflow((size_t)n, elem_size, &total_bytes) ||
            vec_pos + 4 > fb->len || total_bytes > fb->len - (vec_pos + 4))
            return -1;
        pos = vec_pos + 4;
    }
    if (data_pos) *data_pos = pos;
    if (count) *count = n;
    return 0;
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
    *out = 0;
    return r ? fb_read_u(fb, pos, field_size, out) : 0;
}

/* Decode the table a uoffset32 at slot_pos refers to (a table field's slot,
 * or the i-th element of a table vector at data_pos + 4 * i). */
static int fb_table_at(const struct fb_buf *fb, size_t slot_pos, struct fb_table *out)
{
    size_t pos, vpos;
    uint32_t voff_u, vlen, tlen;
    int32_t voff;
    uint32_t rel;
    if (fb_read_u(fb, slot_pos, 4, &rel) < 0 || !rel || (size_t)rel > fb->len - slot_pos)
        return -1;
    pos = slot_pos + (size_t)rel;
    if (fb_read_u(fb, pos, 4, &voff_u) < 0)
        return -1;
    memcpy(&voff, &voff_u, sizeof voff);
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
    if (fb_read_u(fb, vpos, 2, &vlen) < 0 || fb_read_u(fb, vpos + 2, 2, &tlen) < 0 ||
        vlen < 4 || (vlen & 1u) != 0 || tlen < 4 ||
        vpos > fb->len || (size_t)vlen > fb->len - vpos ||
        pos > fb->len || (size_t)tlen > fb->len - pos)
        return -1;
    *out = (struct fb_table){ pos, vpos, (uint16_t)vlen, (uint16_t)tlen };
    return 0;
}

/* The int32 tensor index stored at pos: 0 if it names one of g's tensors. */
static int fb_tensor_idx(const struct fb_buf *fb, const struct tfl_graph *g, size_t pos, int32_t *idx)
{
    uint32_t u;
    if (fb_read_u(fb, pos, 4, &u) < 0)
        return -1;
    memcpy(idx, &u, sizeof *idx);
    return *idx >= 0 && (size_t)*idx < g->n_tensors ? 0 : -1;
}

/* --------------------------------------------------------------------------
 * TFLite graph parsing and validation
 * -------------------------------------------------------------------------- */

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
            fb_vec_n(&fb, &bt, 0, 1, 0, UINT32_MAX, &raw_bufs[i].data_pos, &raw_bufs[i].data_len) < 0)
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
        size_t qslot;
        int rq = fb_field_pos(&fb, &tt, 4, 4, &qslot);
        if (rq > 0 && fb_table_at(&fb, qslot, &qt) < 0) goto fail;
        if (rq < 0 || (rq > 0 && (fb_vec_n(&fb, &qt, 2, 4, 0, 0, NULL, NULL) < 0 ||
                                  fb_vec_n(&fb, &qt, 3, 8, 0, 0, NULL, NULL) < 0 ||
                                  fb_field_uint(&fb, &qt, 4, 1, &qdt) < 0 || qdt != 0)))
            goto fail;
        /* Tensor.shape (field 0): require 1..4 positive dims. */
        if (fb_vec_n(&fb, &tt, 0, 4, 1, 4, &shape_pos, &shape_n) < 0)
            goto fail;
        ten->ndims = shape_n;
        for (uint32_t d = 0; d < shape_n; d++) {
            uint32_t dim_u;
            if (fb_read_u(&fb, shape_pos + (size_t)d * 4, 4, &dim_u) < 0)
                goto fail;
            memcpy(&ten->dims[d], &dim_u, sizeof ten->dims[d]);
            if (ten->dims[d] <= 0 ||
                __builtin_mul_overflow(elems, (size_t)ten->dims[d], &elems) || elems > TFL_MAX_TENSOR_ELEMS)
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
        if (__builtin_mul_overflow(elems, 4, &expected_bytes) || rb->data_len != expected_bytes ||
            !(ten->const_data = malloc(expected_bytes)))
            goto fail;
        for (size_t e = 0; e < elems; e++) {
            uint32_t bits;
            if (fb_read_u(&fb, rb->data_pos + e * 4, 4, &bits) < 0) goto fail;
            memcpy(&ten->const_data[e], &bits, sizeof bits);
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
            fb_vec_n(&fb, &opt, 1, 4, 1, UINT32_MAX, &ins_pos, &n_ins) < 0 ||
            fb_vec_n(&fb, &opt, 2, 4, 1, 1, &outs_pos, &n_outs) < 0 ||
            fb_tensor_idx(&fb, g, outs_pos, &out_t) < 0 || g->tensors[out_t].const_data ||
            fb_field_uint(&fb, &opt, 3, 1, &opts_type) < 0)
            goto fail;
        size_t oslot;
        int has_opts = fb_field_pos(&fb, &opt, 4, 4, &oslot);
        if (has_opts > 0 && fb_table_at(&fb, oslot, &bot) < 0) goto fail;
        if (has_opts < 0 || (opts_type == TFL_OPTS_NONE) != (has_opts == 0) ||
            fb_vec_n(&fb, &opt, 5, 1, 0, 0, NULL, NULL) < 0 ||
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
            uint32_t act = TFL_ACT_NONE, wfmt = TFL_FC_WEIGHTS_DEFAULT, asym = 0, b_u;
            if (fb_tensor_idx(&fb, g, ins_pos + 4, &w_t) < 0 || !g->tensors[w_t].const_data)
                goto fail;
            if (n_ins == 3) {
                if (fb_read_u(&fb, ins_pos + 8, 4, &b_u) < 0)
                    goto fail;
                memcpy(&b_t, &b_u, sizeof b_t);
            }
            if (b_t != -1 && (b_t < 0 || (size_t)b_t >= g->n_tensors || !g->tensors[b_t].const_data))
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
                __builtin_mul_overflow(batch, (size_t)out_dim, &expected_out) || ot->num_elems != expected_out ||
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
    if (pb_read_varint(s, &n) < 0 || n > s->len - s->pos)
        return -1;
    *sub = (struct pb_slice){ s->data + s->pos, (size_t)n, 0 };
    s->pos += (size_t)n;
    return 0;
}

static int pb_skip_field(struct pb_slice *s, uint32_t wire_type)
{
    uint64_t dummy;
    struct pb_slice sub;
    if (wire_type == 0) return pb_read_varint(s, &dummy);
    if (wire_type == 2) return pb_read_bytes(s, &sub);
    size_t skip = wire_type == 1 ? 8 : wire_type == 5 ? 4 : 0;
    if (!skip || s->len - s->pos < skip)
        return -1;
    s->pos += skip;
    return 0;
}

static int cmp_entry(const void *a, const void *b)
{
    const struct pb_entry *ea = a, *eb = b;
    int c = strcmp(ea->name, eb->name);
    return c != 0 ? c : (ea->seq > eb->seq) - (ea->seq < eb->seq);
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
            if (memchr(sub.data, '\0', sub.len)) return -1;
            char *name = strndup((const char *)sub.data, sub.len);
            if (!name) return -1;
            free(out->name);
            out->name = name;
        } else if (fn != 2 || wt != value_wt) {
            if (pb_skip_field(&s, wt) < 0)
                return -1;
        } else if (wt == 0) {
            if (pb_read_varint(&s, &raw) < 0)
                return -1;
            uint32_t lo = (uint32_t)raw;
            memcpy(&out->index, &lo, sizeof out->index);
        } else if (wt == 5) {
            uint32_t bits;
            const struct fb_buf view = { s.data, s.len };
            if (fb_read_u(&view, s.pos, 4, &bits) < 0) return -1;
            s.pos += 4;
            memcpy(&out->divisor, &bits, sizeof out->divisor);
            if (!isfinite(out->divisor)) return -1;
        } else {
            /* Boundaries message: field 1 is repeated float (packed or unpacked,
             * finite only), merged across repeated submessages up to PB_MAX_BOUNDARIES. */
            if (pb_read_bytes(&s, &sub) < 0)
                return -1;
            while (sub.pos < sub.len) {
                uint32_t bfn, bwt;
                struct pb_slice floats;
                if (pb_next_tag(&sub, &bfn, &bwt) < 0)
                    return -1;
                if (bfn == 1 && bwt == 5) {
                    if (sub.len - sub.pos < 4)
                        return -1;
                    floats = (struct pb_slice){ sub.data + sub.pos, 4, 0 };
                    sub.pos += 4;
                } else if (bfn == 1 && bwt == 2) {
                    if (pb_read_bytes(&sub, &floats) < 0 || (floats.len % 4) != 0)
                        return -1;
                } else {
                    if (pb_skip_field(&sub, bwt) < 0)
                        return -1;
                    continue;
                }
                size_t add = floats.len / 4;
                if (add > PB_MAX_BOUNDARIES - out->count) return -1;
                if (out->count + add > cap) {
                    size_t next = cap ? 2 * cap : 16;
                    if (next < out->count + add) next = out->count + add;
                    if (next > PB_MAX_BOUNDARIES) next = PB_MAX_BOUNDARIES;
                    float *nb = realloc(out->boundaries, next * sizeof *nb);
                    if (!nb) return -1;
                    out->boundaries = nb;
                    cap = next;
                }
                const struct fb_buf view = { floats.data, floats.len };
                for (size_t off = 0; off < floats.len; off += 4) {
                    uint32_t bits;
                    float v;
                    if (fb_read_u(&view, off, 4, &bits) < 0) return -1;
                    memcpy(&v, &bits, sizeof v);
                    if (!isfinite(v)) return -1;
                    out->boundaries[out->count++] = v;
                }
            }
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
            return -1;
        struct pb_list *l = &p->list[fn - 1];
        if (l->n == l->cap) {
            size_t next = l->cap ? (l->cap <= PB_MAX_ENTRIES / 2 ? l->cap * 2 : PB_MAX_ENTRIES) : 16;
            struct pb_entry *nv = next > l->cap ? realloc(l->v, next * sizeof *nv) : NULL;
            if (!nv) return -1;
            l->v = nv;
            l->cap = next;
        }
        if (value_wt[fn - 1] < 0 ? (memchr(sub.data, '\0', sub.len) || !(e.name = strndup((const char *)sub.data, sub.len)))
                                 : parse_map_entry(sub, (uint32_t)value_wt[fn - 1], &e) < 0) {
            free(e.name);
            free(e.boundaries);
            return -1;
        }
        e.seq = l->n;
        l->v[l->n++] = e;
    }

    const struct pb_list *fi = &p->list[PB_FEATURE_INDICES];
    if (fi->n == 0)
        return -1;

    /* Sort map/set tables for O(log N) lookup and deduplicate map keys
     * using protobuf map semantics (last entry in wire order wins); a
     * duplicate in the convert_to_string set changes no lookup. */
    for (size_t k = PB_BUCKETIZERS; k < PB_LISTS; k++) {
        struct pb_list *l = &p->list[k];
        if (l->n > 1)
            qsort(l->v, l->n, sizeof *l->v, cmp_entry);
        size_t w = 0;
        for (size_t i = 0; i < l->n; i++) {
            if (w > 0 && strcmp(l->v[w - 1].name, l->v[i].name) == 0) {
                free(l->v[w - 1].name);
                free(l->v[w - 1].boundaries);
            } else {
                w++;
            }
            l->v[w - 1] = l->v[i];
        }
        l->n = w;
    }

    /* Upstream ExamplePreprocessor::Vectorization sizes the vector to
     * config.feature_indices().size() and writes at find_index->second; every
     * index must therefore lie in [0, n_feature_indices). */
    p->vec_size = fi->n;
    for (size_t i = 0; i < fi->n; i++) {
        if (fi->v[i].index < 0 || (size_t)fi->v[i].index >= p->vec_size)
            return -1;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Lookup & ExamplePreprocessor::Process execution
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

static int preprocess_features(const struct preproc_cfg *p,
                               const struct bat_feature *feats, size_t n,
                               float *vec)
{
    struct work_feat *wf = NULL;
    size_t n_wf = 0;
    int ret = -1;

    memset(vec, 0, p->vec_size * sizeof *vec);
    if (n > 0) {
        if (!feats || !(wf = calloc(n, sizeof *wf)))
            return -1;
        /* Deduplicate input features by name (last write wins). */
        for (size_t i = 0; i < n; i++) {
            const struct bat_feature *src = &feats[i];
            if (!src->name || !isfinite(src->value)) goto out;
            if (src->kind == BAT_FEAT_INT32
                    ? src->value < (double)INT32_MIN || src->value > (double)INT32_MAX
                    : src->kind != BAT_FEAT_FLOAT || src->value < -(double)FLT_MAX ||
                          src->value > (double)FLT_MAX)
                goto out;
            size_t slot = 0;
            while (slot < n_wf && strcmp(wf[slot].name, src->name)) slot++;
            if (slot == n_wf) n_wf++;
            wf[slot] = src->kind == BAT_FEAT_INT32
                           ? (struct work_feat){ .name = src->name, .kind = WF_INT32, .i32 = (int32_t)src->value }
                           : (struct work_feat){ .name = src->name, .kind = WF_FLOAT, .f32 = (float)src->value };
        }
    }

    /* Missing features emit "_MissingFeature_<name>" = 1.0 when indexed. */
    const struct pb_list *missing = &p->list[PB_MISSING_FEATURES];
    for (size_t i = 0; i < missing->n; i++) {
        size_t j = 0;
        while (j < n_wf && strcmp(wf[j].name, missing->v[i].name)) j++;
        if (j < n_wf) continue;
        char *key = NULL;
        const char *name = missing->v[i].name;
        if (*name && asprintf(&key, "_MissingFeature_%s", name) < 0) goto out;
        const struct pb_entry *e = find_entry(p, PB_FEATURE_INDICES, key ? key : "_MissingFeature");
        if (e) vec[e->index] = 1.0f;
        free(key);
    }

    /* Upstream ExamplePreprocessor::Process order per feature:
     * Normalize -> Bucketize -> ConvertToString -> Vectorize. */
    for (size_t j = 0; j < n_wf; j++) {
        struct work_feat *f = &wf[j];
        const struct pb_entry *nr = find_entry(p, PB_NORMALIZERS, f->name);
        if (nr) {
            if (nr->divisor == 0.0f) goto out;
            float val = (f->kind == WF_INT32 ? (float)f->i32 : f->f32) / nr->divisor;
            f->kind = WF_FLOAT;
            f->f32 = val < -1.0f ? -1.0f : val > 1.0f ? 1.0f : val;
        }
        const struct pb_entry *b = find_entry(p, PB_BUCKETIZERS, f->name);
        if (b) {
            float val = f->kind == WF_INT32 ? (float)f->i32 : f->f32;
            size_t idx = 0;
            while (idx < b->count && !(val < b->boundaries[idx])) idx++;
            f->kind = WF_STRING;
            snprintf(f->str, sizeof f->str, "%zu", idx);
        }
        if (find_entry(p, PB_CONVERT_TO_STRING, f->name) && f->kind != WF_STRING) {
            if (f->kind != WF_INT32) goto out;
            f->kind = WF_STRING;
            snprintf(f->str, sizeof f->str, "%d", f->i32);
        }
        if (f->kind == WF_STRING) {
            char *key = NULL;
            if (asprintf(&key, "%s_%s", f->name, f->str) < 0) goto out;
            const struct pb_entry *e = find_entry(p, PB_FEATURE_INDICES, key);
            if (e) vec[e->index] = 1.0f;
            free(key);
        } else {
            const struct pb_entry *e = find_entry(p, PB_FEATURE_INDICES, f->name);
            if (e) vec[e->index] = f->kind == WF_INT32 ? (float)f->i32 : f->f32;
        }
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
    double *exp_values = NULL;
    size_t exp_cap = 0;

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
            if (dim > exp_cap) {
                double *grown = realloc(exp_values, dim * sizeof *grown);
                if (!grown) goto out;
                exp_values = grown;
                exp_cap = dim;
            }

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
                    exp_values[c] = e;
                    sum += e;
                }
                if (!(sum > 0.0) || !isfinite(sum)) goto out;
                for (size_t c = 0; c < dim; c++) yn[c] = (float)(exp_values[c] / sum);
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
    free(exp_values);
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

    if (parse_tflite(&m->graph, (const uint8_t *)tflite, tflite_len) < 0 ||
        parse_preproc(&m->preproc, (const uint8_t *)preproc, preproc_len) < 0 ||
        m->graph.tensors[m->graph.input_tensor].num_elems != m->preproc.vec_size) {
        bat_model_free(m);
        return -1;
    }

    *out = m;
    return 0;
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
    if (m->graph.tensors) {
        for (size_t i = 0; i < m->graph.n_tensors; i++)
            free(m->graph.tensors[i].const_data);
        free(m->graph.tensors);
    }
    free(m->graph.ops);
    for (size_t k = 0; k < PB_LISTS; k++) {
        for (size_t i = 0; i < m->preproc.list[k].n; i++) {
            free(m->preproc.list[k].v[i].name);
            free(m->preproc.list[k].v[i].boundaries);
        }
        free(m->preproc.list[k].v);
    }
    free(m);
}
