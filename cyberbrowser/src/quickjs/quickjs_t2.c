/*
 * quickjs_t2.c - the optimizer, T2 (JS_PERF_DESIGN.md section 6).
 *
 * A function is built into a graph of nodes, block by block in bytecode
 * order, then emitted as an ordinary Win64 function of the interpreter's
 * frame state (section 6.7).  Stack shuffles, local and argument moves,
 * constants and branches are modelled; so is arithmetic, speculated on
 * int32s or float64s (step 5c) behind guards that leave for the
 * interpreter at the instruction's start when they fail.  Every other
 * instruction calls its helper (jsop_<op>), the code the interpreter itself
 * runs.  Before a helper, and at the end of every block, the slots the
 * graph holds are stored to the frame (boxed), so a helper and every block
 * start see the interpreter's own frame.
 */
#include "quickjs_gc_unified.h"
#include "quickjs.h"
#include "quickjs-internal.h"
#include "quickjs_jit.h"
#include "quickjs_t2.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && defined(__x86_64__) && defined(QJS_VALUE8)
#define T2_SUPPORTED 1
#else
#define T2_SUPPORTED 0
#endif

#if T2_SUPPORTED

#include "quickjs_t2_x64.h"

/* --- Opcodes ------------------------------------------------------------- */

enum {
#define FMT(f) T2_FMT_##f,
#define DEF(id, size, n_pop, n_push, f)
#include "quickjs-opcode.h"
#undef FMT
#undef DEF
};

/* The opcodes, numbered as quickjs.c's OPCodeEnum (which is private to it). */
enum {
#define FMT(f)
#define DEF(id, size, n_pop, n_push, f) OP_##id,
#define def(id, size, n_pop, n_push, f)
#include "quickjs-opcode.h"
#undef FMT
#undef DEF
#undef def
    T2_OP_COUNT
};

typedef struct T2OpInfo {
    uint8_t size, n_pop, n_push, fmt;
} T2OpInfo;

static const T2OpInfo t2_op_info[256] = {
#define FMT(f)
#define DEF(id, size, n_pop, n_push, f) [OP_##id] = { size, n_pop, n_push, T2_FMT_##f },
#define def(id, size, n_pop, n_push, f)
#include "quickjs-opcode.h"
#undef FMT
#undef DEF
#undef def
};

static const char *const t2_op_name[256] = {
#define FMT(f)
#define DEF(id, size, n_pop, n_push, f) [OP_##id] = #id,
#define def(id, size, n_pop, n_push, f)
#include "quickjs-opcode.h"
#undef FMT
#undef DEF
#undef def
};

static inline uint32_t t2_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint16_t t2_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

static inline uint64_t t2_bits(GCValue v)
{
    uint64_t b;
    _Static_assert(sizeof(GCValue) == 8, "T2 needs 8-byte values");
    memcpy(&b, &v, 8);
    return b;
}

/* --- Stack depths and blocks -------------------------------------------- */

/* The operand-stack depth before each instruction (-1: not reached from
 * the function's start), as compute_stack_size works it out, and where
 * blocks start.  0 when the bytecode cannot be compiled. */
typedef struct T2Shape {
    int16_t *depth;
    uint8_t *block_start;
} T2Shape;

static int t2_npop(const uint8_t *bc, uint32_t pos)
{
    const T2OpInfo *oi = &t2_op_info[bc[pos]];
    int n = oi->n_pop;
    if (oi->fmt == T2_FMT_npop || oi->fmt == T2_FMT_npop_u16)
        n += t2_u16(bc + pos + 1);
    return n;
}

/* The static target of a jump, or -1. */
static int t2_jump_target(const uint8_t *bc, uint32_t pos)
{
    switch (bc[pos]) {
    case OP_goto: case OP_if_true: case OP_if_false: case OP_catch: case OP_gosub:
        return (int)(pos + 1 + (int32_t)t2_u32(bc + pos + 1));
    default:
        return -1;
    }
}

static int t2_ends_block(int op)
{
    switch (op) {
    case OP_goto: case OP_if_true: case OP_if_false:
    case OP_return: case OP_return_undef: case OP_throw: case OP_throw_error:
    case OP_tail_call: case OP_tail_call_method:
        return 1;
    default:
        return 0;
    }
}

static int t2_shape(const T2Source *src, T2Shape *S)
{
    const uint8_t *bc = src->bc;
    uint32_t len = src->len, *work, nwork = 0;
    /* by position: the innermost catch offset's instruction (catch, for_of_start), -1 none, as
     * compute_stack_size tracks it: nip_catch drops down to it, whatever lies between (a finally's
     * return position, a for-of's values) */
    int32_t *cpos = malloc(sizeof(int32_t) * (len + 1));
    S->depth = malloc(sizeof(int16_t) * (len + 1));
    S->block_start = calloc(len + 1, 1);
    work = malloc(sizeof(uint32_t) * (len + 1));
    if (!S->depth || !S->block_start || !work || !cpos) goto fail;
    for (uint32_t i = 0; i <= len; i++) S->depth[i] = -1;
#define T2_REACH(p, d, c) do {                                               \
        uint32_t p_ = (p); int d_ = (d); int32_t c_ = (c);                   \
        if (p_ >= len || d_ < 0 || d_ > src->stack_size) goto fail;          \
        if (S->depth[p_] < 0) { S->depth[p_] = (int16_t)d_; cpos[p_] = c_; work[nwork++] = p_; } \
        else if (S->depth[p_] != d_ || cpos[p_] != c_) goto fail;            \
    } while (0)
    S->block_start[0] = 1;
    T2_REACH(0, 0, -1);
    while (nwork) {
        uint32_t pos = work[--nwork];
        int op = bc[pos], d = S->depth[pos];
        int32_t cp = cpos[pos], cp2 = cp;
        const T2OpInfo *oi = &t2_op_info[op];
        if (!oi->size || pos + oi->size > len) goto fail;
        int npop = t2_npop(bc, pos);
        if (d < npop) goto fail;
        int d2 = d - npop + oi->n_push;
        int target = t2_jump_target(bc, pos);
        int catch_level = -1;
        switch (op) {
        case OP_catch: case OP_for_of_start: case OP_for_await_of_start:
            cp2 = (int32_t)pos;
            break;
        case OP_drop: catch_level = d2; break;
        case OP_nip: case OP_nip1: catch_level = d2 - 1; break;
        case OP_iterator_close: catch_level = d2 + 2; break;
        case OP_nip_catch:
            if (cp < 0) goto fail;
            d2 = S->depth[cp] + (bc[cp] != OP_catch) + 1;
            cp2 = cpos[cp];
            break;
        default:
            break;
        }
        if (catch_level >= 0 && cp >= 0 && catch_level == S->depth[cp] + (bc[cp] != OP_catch))
            cp2 = cpos[cp];
        if (target >= 0) {
            /* catch: the handler, entered with the catch's offset still
               pushed (compute_stack_size) */
            int dt = op == OP_gosub ? d + 1 : d2;
            T2_REACH((uint32_t)target, dt, cp);
            S->block_start[target] = 1;
        }
        if (t2_ends_block(op) || op == OP_catch || op == OP_gosub) {
            if (pos + oi->size < len)
                S->block_start[pos + oi->size] = 1;
        }
        if (op == OP_goto || op == OP_return || op == OP_return_undef || op == OP_throw ||
            op == OP_throw_error || op == OP_tail_call || op == OP_tail_call_method || op == OP_ret)
            continue;
        T2_REACH(pos + oi->size, d2, cp2);
    }
#undef T2_REACH
    free(work);
    free(cpos);
    return 1;
 fail:
    free(work);
    free(cpos);
    free(S->depth);
    free(S->block_start);
    S->depth = NULL;
    S->block_start = NULL;
    return 0;
}

/* --- The graph ----------------------------------------------------------- */

enum {
    T2N_CONST,      /* imm: the value (raw bits in its representation) */
    T2N_LOAD,       /* slot's frame cell */
    T2N_STORE,      /* slot's frame cell = a (boxed) */
    T2N_GENERIC,    /* the helper of the instruction at pc, stack depth `depth` */
    T2N_TRUTH,      /* JS_ToBool(a), a tagged */
    T2N_BRANCH,     /* to block t if a (bool or int32) is not 0, else to block e */
    T2N_JUMP,       /* to block t */
    T2N_POLL,       /* JS_POLL_POINT for the jump at pc */
    T2N_RETURN,     /* return a (the instruction at pc) */
    /* Speculation (5c): a node with an exit leaves through it when its
       guard fails. */
    T2N_UNBOX_I32,  /* tagged a, an int32 */
    T2N_UNBOX_F64,  /* tagged a, a number */
    T2N_I32_TO_F64,
    T2N_I32_ADD, T2N_I32_SUB, T2N_I32_MUL,  /* exit on overflow (mul: and -0) */
    T2N_I32_AND, T2N_I32_OR, T2N_I32_XOR,
    T2N_I32_SHL, T2N_I32_SAR, T2N_I32_SHR,  /* shr: exit when the result is not an int32 */
    T2N_I32_NEG,    /* exit on 0 (-0) and INT32_MIN */
    T2N_I32_CMP,    /* bool: a cc b */
    T2N_F64_ADD, T2N_F64_SUB, T2N_F64_MUL, T2N_F64_DIV,
    T2N_F64_NEG,
    T2N_F64_CMP,    /* bool: a cc b (false when unordered, but !=) */
    T2N_BOOL_NOT,
    /* Objects (5d): a guarded object a, from the site's inline cache
       (ic: B->ics) */
    T2N_GET_FIELD,  /* a.atom */
    T2N_PUT_FIELD,  /* a.atom = b (an own writable property) */
    T2N_GET_ELEM,   /* a[b], a a fast array, b an int32 in bounds */
    T2N_PUT_ELEM,   /* a[b] = c */
    /* Calls (5e) */
    T2N_CALL,       /* imm: the opcode; depth before; argc; kind (JIT_CALL_*) */
    T2N_THIS,       /* push_this */
    T2N_CHECK_INIT, /* exit if a is uninitialized (let/const before their declaration) */
    T2N_TAGGED_EQ,  /* bool: a == b (imm 1) or a === b by identity (t2_eq), cc EQ or NE */
    T2N_STRICT_EQ,  /* bool: a === b of any values, cc EQ or NE; imm 1: by their bits */
    T2N_TYPEOF,     /* typeof a (t2_typeof) */
    T2N_CCALL,      /* imm: a T2CCall, of a, b, c (-1: none); throws through its exit */
    /* Variables (closure and global: t2_var_get, t2_var_put) */
    T2N_VAR_GET,    /* imm: the index; kind: T2_VAR_* */
    T2N_VAR_PUT,    /* a: the value */
    /* Inlining (t2_inline_call) */
    T2N_GUARD_IS,   /* exit unless a (boxed) has the bits imm */
    T2N_SELECT,     /* a (a bool) ? b : c; boxed unless both are bools */
    T2N_PCALL,      /* imm(F, a, b): a read with no effect; exit when it gives the uninitialized value */
    /* finally blocks (gosub / ret) */
    T2N_RET,        /* to the block after the gosub whose return position a (an int32, boxed) is */
};

/* A value's representation. */
enum { T2R_TAGGED, T2R_I32, T2R_BOOL, T2R_F64, T2R_NONE };

/* Comparisons (T2N_I32_CMP, T2N_F64_CMP). */
enum { T2C_LT, T2C_LE, T2C_GT, T2C_GE, T2C_EQ, T2C_NE };

typedef struct T2Node {
    uint8_t op;
    uint8_t rep;        /* of its result */
    uint8_t cc;         /* comparisons */
    int32_t a, b, c;    /* inputs */
    int32_t ic;         /* GET_FIELD, PUT_FIELD: its ways (B->ics) */
    int32_t argc, kind; /* CALL */
    uint8_t home;       /* LOAD, STORE: the slot's home (a carried slot), not its frame cell */
    int32_t homed_n;    /* GENERIC, CALL, POLL: carried slots homed here (B->homed prefix) */
    JSAtom atom;        /* GET_FIELD, PUT_FIELD */
    int32_t slot;       /* LOAD, STORE */
    uint32_t pc;        /* the instruction's offset */
    int32_t depth;      /* stack depth before it (GENERIC, POLL, RETURN) */
    int32_t t, e;       /* block targets (offsets) */
    int32_t exit;       /* its exit (T2Exit), -1: none */
    int32_t i32_of, f64_of;     /* its unboxed copies in this block, -1: none */
    uint64_t imm;
    int32_t last_use;   /* the last node reading it (codegen) */
    int32_t spill;      /* its native stack slot (codegen), -1: none */
    int8_t reg;         /* or the register holding it (codegen), -1: none */
    uint8_t fused;      /* a comparison its branch emits (codegen) */
    /* GET_FIELD, PUT_FIELD: how the receiver is tested (T2A_*), and the way
       (ic) a known or checked shape takes */
    uint8_t access;
    int8_t way;
    /* A value: the shape it is known to have, while B->shape_epoch is
       known_epoch (0: none) */
    uint32_t known_shape;
    int32_t known_epoch;
} T2Node;

/* How a property access tests its receiver: its ways, then the miss path
 * (which may run JavaScript); one shape, exiting otherwise; or not at all,
 * an earlier access in the block having proved the shape. */
enum { T2A_WAYS, T2A_CHECKED, T2A_KNOWN };

/* What a slot holds while a block is built. */
enum { T2S_FRAME, T2S_ALIAS, T2S_VAL };
typedef struct T2Slot {
    uint8_t kind;
    int32_t n;          /* ALIAS: the slot; VAL: the node */
} T2Slot;

/* Where a failed guard leaves: the instruction it belongs to, run again by
 * the interpreter.  The frame then needs the slots the graph held there
 * (entries: slot and value, boxed when stored), and the instruction's
 * operands tell t2_deopt what the site saw. */
typedef struct T2Exit {
    uint32_t pc;
    int32_t depth;
    int32_t first, n;           /* its entries */
    uint8_t *state;             /* the site's arithmetic state */
    int32_t opnd[2];            /* operand slots, -1: none */
    int32_t homed_n;            /* carried slots homed here (B->homed prefix) */
    int label;                  /* codegen */
    int throw_label;            /* codegen: the same frame state, then JSOP_EXCEPTION */
} T2Exit;

typedef struct T2Entry {
    int32_t slot, node;
} T2Entry;

typedef struct T2Builder {
    const T2Source *src;
    T2Shape shape;
    T2Node *nodes;
    int n_nodes, cap_nodes;
    T2Exit *exits;
    int n_exits, cap_exits;
    T2Entry *entries;
    int n_entries, cap_entries;
    T2Slot *slots;      /* args, then locals, then the operand stack */
    int n_slots;
    int depth;          /* the operand stack's current depth */
    int oom;
    const char *why;    /* why it cannot be compiled */
    int why_op;         /* ... the instruction, or -1 */
    int cur_exit;       /* the exit of the instruction being built, -1: none yet */
    uint32_t cur_pc;
    JitIC *ics;         /* the inline caches compiled inline, as they were */
    int n_ics, cap_ics;
    /* Carried slots (5f): arguments and locals that no helper can see (no
       closure captures them, no instruction T2 leaves to a helper names
       them), kept between instructions in a home in the native frame
       instead of the interpreter's frame cell, in one representation at
       every block boundary.  In the entry block a slot is homed the first
       time it is stored; until then its frame cell holds it (its initial
       value).  Every later block starts with all of them homed. */
    uint8_t *carried;   /* by slot */
    uint8_t *crep;      /* by slot: its representation in its home */
    uint8_t *crep_seen; /* by slot: the widest representation stored to its home */
    int *home_of;       /* by slot: its home's index */
    int n_carried;
    uint8_t *is_homed;  /* by slot */
    int *homed;         /* slots in the order they were homed */
    int n_homed;
    /* Arguments and locals JavaScript the function calls could read or
       write (a closure captures them; all of them with eval, with, an
       arguments object or references to locals): stored to their frame
       cells before a property access that may run a getter or a setter,
       and read from there again after it (t2_expose). */
    uint8_t *observable;
    int n_observable;
    /* Shapes known (T2Node.known_shape) hold while this is unchanged: it
       moves on at every block and at anything that may run JavaScript or
       change shapes. */
    int32_t shape_epoch;
} T2Builder;

#define T2_ARG(B, i) (i)
#define T2_LOC(B, i) ((B)->src->arg_count + (i))
#define T2_STK(B, i) ((B)->src->arg_count + (B)->src->var_count + (i))

/* Whether instruction op has a state byte in the feedback vector (the
 * arithmetic sites of js_feedback_op_site_kind, and array accesses). */
static int t2_has_state(int op)
{
    switch (op) {
    case OP_add: case OP_sub: case OP_mul: case OP_div:
    case OP_lt: case OP_lte: case OP_gt: case OP_gte:
    case OP_eq: case OP_neq: case OP_strict_eq: case OP_strict_neq:
    case OP_and: case OP_or: case OP_xor: case OP_shl: case OP_sar: case OP_shr:
    case OP_inc: case OP_dec: case OP_neg: case OP_post_inc: case OP_post_dec:
    case OP_inc_loc: case OP_dec_loc: case OP_add_loc:
    case OP_get_array_el: case OP_get_array_el2: case OP_put_array_el:
    case OP_get_var: case OP_get_var_undef: case OP_put_var: case OP_put_var_init:
    case OP_get_var_ref: case OP_put_var_ref: case OP_set_var_ref:
    case OP_get_var_ref_check: case OP_put_var_ref_check:
        return 1;
    default:
        return 0;
    }
}

static int t2_grow(T2Builder *B, void **p, int *cap, int n, size_t elem)
{
    if (n < *cap) return 1;
    int c = *cap ? 2 * *cap : 256;
    void *q = realloc(*p, (size_t)c * elem);
    if (!q) { B->oom = 1; return 0; }
    *p = q;
    *cap = c;
    return 1;
}

static int t2_node(T2Builder *B, int op, int rep)
{
    if (!t2_grow(B, (void **)&B->nodes, &B->cap_nodes, B->n_nodes, sizeof(T2Node))) return 0;
    T2Node *n = &B->nodes[B->n_nodes];
    memset(n, 0, sizeof(*n));
    n->op = (uint8_t)op;
    n->rep = (uint8_t)rep;
    n->a = n->b = n->c = n->ic = n->slot = n->t = n->e = n->exit = n->i32_of = n->f64_of = -1;
    n->spill = -1;
    n->reg = -1;
    return B->n_nodes++;
}

static int t2_node2(T2Builder *B, int op, int rep, int a, int b)
{
    int n = t2_node(B, op, rep);
    if (!B->oom) { B->nodes[n].a = a; B->nodes[n].b = b; }
    return n;
}

static int t2_const_raw(T2Builder *B, int rep, uint64_t bits)
{
    int n = t2_node(B, T2N_CONST, rep);
    if (!B->oom) B->nodes[n].imm = bits;
    return n;
}

static int t2_const(T2Builder *B, GCValue v)
{
    return t2_const_raw(B, T2R_TAGGED, t2_bits(v));
}

static int t2_load(T2Builder *B, int slot)
{
    int home = B->carried && B->carried[slot] && B->is_homed[slot];
    int n = t2_node(B, T2N_LOAD, home ? B->crep[slot] : T2R_TAGGED);
    if (!B->oom) {
        B->nodes[n].slot = slot;
        B->nodes[n].home = (uint8_t)home;
    }
    return n;
}

/* The representations a carried slot can have, widest last. */
static int t2_rep_meet(int a, int b)
{
    if (a == T2R_NONE) return b;
    if (b == T2R_NONE) return a;
    if (a == b) return a;
    if ((a == T2R_I32 || a == T2R_F64) && (b == T2R_I32 || b == T2R_F64)) return T2R_F64;
    return T2R_TAGGED;
}

static void t2_mark_homed(T2Builder *B, int s)
{
    if (B->is_homed[s]) return;
    B->is_homed[s] = 1;
    B->homed[B->n_homed++] = s;
}

/* Store node v to slot k: its home if it is carried (noting the
 * representation for the next build), else its frame cell. */
static void t2_store_slot(T2Builder *B, int k, int v, int to_home)
{
    if (to_home && B->nodes[v].op == T2N_CONST && B->nodes[v].rep == T2R_TAGGED) {
        /* a number constant is stored as one (var i = 0) */
        GCValue c;
        memcpy(&c, &B->nodes[v].imm, 8);
        if (GC_VALUE_GET_TAG(c) == JS_TAG_INT) {
            v = t2_const_raw(B, T2R_I32, (uint32_t)GC_VALUE_GET_INT(c));
        } else if (GC_IS_FLOAT64(c)) {
            double d = GC_VALUE_GET_FLOAT64(c);
            uint64_t bits;
            memcpy(&bits, &d, 8);
            v = t2_const_raw(B, T2R_F64, bits);
        }
        if (B->oom) return;
    }
    int n = t2_node(B, T2N_STORE, T2R_NONE);
    if (B->oom) return;
    B->nodes[n].slot = k;
    B->nodes[n].a = v;
    B->nodes[n].home = (uint8_t)to_home;
    if (to_home) {
        B->crep_seen[k] = (uint8_t)t2_rep_meet(B->crep_seen[k], B->nodes[v].rep);
        t2_mark_homed(B, k);
    }
}

/* The node holding slot s's value (loading it if the frame holds it). */
static int t2_value(T2Builder *B, int s)
{
    T2Slot *e = &B->slots[s];
    if (e->kind == T2S_VAL) return e->n;
    int n = t2_load(B, e->kind == T2S_ALIAS ? e->n : s);
    if (!B->oom) { e->kind = T2S_VAL; e->n = n; }
    return n;
}

/* Slot s is about to change: the slots aliasing its frame cell take its
 * current value first. */
static void t2_unalias(T2Builder *B, int s)
{
    int live = T2_STK(B, B->depth);
    for (int k = 0; k < live; k++)
        if (B->slots[k].kind == T2S_ALIAS && B->slots[k].n == s)
            t2_value(B, k);
}

/* Slot dst takes what slot src holds. */
static void t2_copy(T2Builder *B, int dst, int src)
{
    T2Slot v = B->slots[src];
    if (dst == src) return;
    t2_unalias(B, dst);
    if (v.kind == T2S_FRAME) { v.kind = T2S_ALIAS; v.n = src; }
    else if (v.kind == T2S_ALIAS && v.n == dst) v.kind = T2S_FRAME;
    B->slots[dst] = v;
}

static void t2_set_val(T2Builder *B, int s, int n)
{
    t2_unalias(B, s);
    B->slots[s].kind = T2S_VAL;
    B->slots[s].n = n;
}

static inline void t2_push_val(T2Builder *B, int n)
{
    t2_set_val(B, T2_STK(B, B->depth), n);
    B->depth++;
}

static inline void t2_push_copy(T2Builder *B, int src)
{
    t2_copy(B, T2_STK(B, B->depth), src);
    B->depth++;
}

/* Store every slot the graph holds (args, locals, the stack below depth)
 * to its frame cell: loads first, so an alias reads its cell before any
 * store overwrites it.  Afterwards the frame holds every slot. */
static void t2_sync_at(T2Builder *B, int block_end)
{
    int live = T2_STK(B, B->depth);
    for (int k = 0; k < live; k++)
        if (B->slots[k].kind == T2S_ALIAS)
            t2_value(B, k);
    for (int k = 0; k < live; k++) {
        int carried = B->carried && B->carried[k];
        if (B->slots[k].kind == T2S_VAL) {
            t2_store_slot(B, k, B->slots[k].n, carried);
        } else if (carried && block_end && !B->is_homed[k]) {
            /* leaving the entry block with its initial value: home it */
            t2_store_slot(B, k, t2_load(B, k), 1);
        }
        if (B->oom) return;
    }
    for (int k = 0; k < B->n_slots; k++)
        B->slots[k].kind = T2S_FRAME;
}

static inline void t2_sync(T2Builder *B)
{
    t2_sync_at(B, 0);
}

/* The exit of the instruction being built, made the first time a guard
 * needs it: the frame state before the instruction.  Aliases are resolved
 * first, so the exit only stores values. */
static int t2_exit(T2Builder *B, int opnd0, int opnd1)
{
    if (B->cur_exit >= 0) return B->cur_exit;
    int live = T2_STK(B, B->depth);
    for (int k = 0; k < live; k++)
        if (B->slots[k].kind == T2S_ALIAS)
            t2_value(B, k);
    if (!t2_grow(B, (void **)&B->exits, &B->cap_exits, B->n_exits, sizeof(T2Exit))) return -1;
    T2Exit *x = &B->exits[B->n_exits];
    x->pc = B->cur_pc;
    x->depth = B->depth;
    x->first = B->n_entries;
    x->n = 0;
    x->state = NULL;
    if (t2_has_state(B->src->bc[B->cur_pc]) && B->src->site_of && B->src->arith &&
        B->src->site_of[B->cur_pc] != 0xffff)
        x->state = &B->src->arith[B->src->site_of[B->cur_pc]];
    x->opnd[0] = opnd0;
    x->opnd[1] = opnd1;
    x->homed_n = B->n_homed;
    x->label = -1;
    x->throw_label = -1;
    for (int k = 0; k < live; k++) {
        if (B->slots[k].kind != T2S_VAL) continue;
        if (!t2_grow(B, (void **)&B->entries, &B->cap_entries, B->n_entries, sizeof(T2Entry))) return -1;
        B->entries[B->n_entries].slot = k;
        B->entries[B->n_entries].node = B->slots[k].n;
        B->n_entries++;
        x->n++;
    }
    B->cur_exit = B->n_exits++;
    return B->cur_exit;
}

/* The arithmetic state of the instruction being built (0: nothing has made
 * speculation fail yet, or no feedback); array accesses have one too. */
static int t2_arith_state(T2Builder *B)
{
    const T2Source *src = B->src;
    if (!src->site_of || !src->arith || src->site_of[B->cur_pc] == 0xffff)
        return T2_ARITH_OTHER;      /* no state to record a failure in */
    return src->arith[src->site_of[B->cur_pc]];
}

/* Node n as an int32 (guarded through the instruction's exit when it is
 * tagged), or -1 when it cannot be one. */
static int t2_as_i32(T2Builder *B, int n, int opnd0, int opnd1)
{
    T2Node *N = &B->nodes[n];
    if (N->rep == T2R_I32) return n;
    if (N->rep != T2R_TAGGED) return -1;
    if (N->op == T2N_CONST) {
        GCValue v;
        memcpy(&v, &N->imm, 8);
        if (GC_VALUE_GET_TAG(v) != JS_TAG_INT) return -1;
        return t2_const_raw(B, T2R_I32, (uint32_t)GC_VALUE_GET_INT(v));
    }
    if (N->i32_of >= 0) return N->i32_of;
    int x = t2_exit(B, opnd0, opnd1);
    if (x < 0) return -1;
    int u = t2_node2(B, T2N_UNBOX_I32, T2R_I32, n, -1);
    if (B->oom) return -1;
    B->nodes[u].exit = x;
    B->nodes[n].i32_of = u;
    return u;
}

/* Node n as a float64, or -1 when it cannot be one. */
static int t2_as_f64(T2Builder *B, int n, int opnd0, int opnd1)
{
    T2Node *N = &B->nodes[n];
    if (N->rep == T2R_F64) return n;
    if (N->rep == T2R_I32) {
        if (N->f64_of >= 0) return N->f64_of;
        int c = t2_node2(B, T2N_I32_TO_F64, T2R_F64, n, -1);
        if (!B->oom) B->nodes[n].f64_of = c;
        return B->oom ? -1 : c;
    }
    if (N->rep != T2R_TAGGED) return -1;
    if (N->op == T2N_CONST) {
        GCValue v;
        double d;
        uint64_t bits;
        memcpy(&v, &N->imm, 8);
        if (GC_VALUE_GET_TAG(v) == JS_TAG_INT) d = GC_VALUE_GET_INT(v);
        else if (GC_IS_FLOAT64(v)) d = GC_VALUE_GET_FLOAT64(v);
        else return -1;
        memcpy(&bits, &d, 8);
        return t2_const_raw(B, T2R_F64, bits);
    }
    if (N->f64_of >= 0) return N->f64_of;
    int x = t2_exit(B, opnd0, opnd1);
    if (x < 0) return -1;
    int u = t2_node2(B, T2N_UNBOX_F64, T2R_F64, n, -1);
    if (B->oom) return -1;
    B->nodes[u].exit = x;
    B->nodes[n].f64_of = u;
    return u;
}

/* Whether node n is a constant that is not a number: speculating on it
 * would only fail. */
static int t2_const_not_number(T2Builder *B, int n)
{
    T2Node *N = &B->nodes[n];
    GCValue v;
    if (N->op != T2N_CONST || N->rep != T2R_TAGGED) return 0;
    memcpy(&v, &N->imm, 8);
    return GC_VALUE_GET_TAG(v) != JS_TAG_INT && !GC_IS_FLOAT64(v);
}

/* Whether node n is a constant compared by identity (object, symbol, null,
 * undefined, boolean). */
static int t2_const_identity(T2Builder *B, int n)
{
    T2Node *N = &B->nodes[n];
    GCValue v;
    if (N->op != T2N_CONST || N->rep != T2R_TAGGED) return 0;
    memcpy(&v, &N->imm, 8);
    int t = GC_VALUE_GET_TAG(v);
    return t == JS_TAG_OBJECT || t == JS_TAG_SYMBOL || t == JS_TAG_NULL ||
           t == JS_TAG_UNDEFINED || t == JS_TAG_BOOL;
}

/* An equality by identity (t2_eq), exiting when it compares values. */
static int t2_tagged_eq(T2Builder *B, int op, int sa, int sb, int na, int nb, int cc)
{
    int x = t2_exit(B, sa, sb);
    int r = t2_node2(B, T2N_TAGGED_EQ, T2R_BOOL, na, nb);
    if (B->oom || x < 0) return 0;
    B->nodes[r].exit = x;
    B->nodes[r].cc = (uint8_t)cc;
    B->nodes[r].imm = op == OP_eq || op == OP_neq;
    B->depth -= 2;
    t2_push_val(B, r);
    return 1;
}

/* A strict equality of any two values (T2N_STRICT_EQ): by their bits when
 * one is a constant compared by identity, else through t2_strict_eq. */
static int t2_build_strict_eq(T2Builder *B, int na, int nb, int cc)
{
    int r = t2_node2(B, T2N_STRICT_EQ, T2R_BOOL, na, nb);
    if (B->oom) return 0;
    B->nodes[r].cc = (uint8_t)cc;
    B->nodes[r].imm = t2_const_identity(B, na) || t2_const_identity(B, nb);
    B->depth -= 2;
    t2_push_val(B, r);
    return 1;
}

/* A binary arithmetic or comparison instruction on the two stack tops,
 * speculated on int32s or float64s as the site's state says: 1 when built,
 * 0 for the helper. */
static int t2_binary(T2Builder *B, int op)
{
    int sa = T2_STK(B, B->depth - 2), sb = T2_STK(B, B->depth - 1);
    int state = t2_arith_state(B);
    int i32op = -1, f64op = -1, cc = -1, r = -1;
    switch (op) {
    case OP_add: i32op = T2N_I32_ADD; f64op = T2N_F64_ADD; break;
    case OP_sub: i32op = T2N_I32_SUB; f64op = T2N_F64_SUB; break;
    case OP_mul: i32op = T2N_I32_MUL; f64op = T2N_F64_MUL; break;
    case OP_div: f64op = T2N_F64_DIV; break;
    case OP_and: i32op = T2N_I32_AND; break;
    case OP_or: i32op = T2N_I32_OR; break;
    case OP_xor: i32op = T2N_I32_XOR; break;
    case OP_shl: i32op = T2N_I32_SHL; break;
    case OP_sar: i32op = T2N_I32_SAR; break;
    case OP_shr: i32op = T2N_I32_SHR; break;
    case OP_lt: cc = T2C_LT; break;
    case OP_lte: cc = T2C_LE; break;
    case OP_gt: cc = T2C_GT; break;
    case OP_gte: cc = T2C_GE; break;
    case OP_eq: case OP_strict_eq: cc = T2C_EQ; break;
    case OP_neq: case OP_strict_neq: cc = T2C_NE; break;
    default: return 0;
    }
    if (cc >= 0) { i32op = T2N_I32_CMP; f64op = T2N_F64_CMP; }
    int is_eq = cc == T2C_EQ || cc == T2C_NE;
    int is_strict = op == OP_strict_eq || op == OP_strict_neq;
    /* numbers and other values at one equality: no speculation */
    if (is_eq && (state & (T2_ARITH_OTHER | T2_ARITH_DOUBLE)) == (T2_ARITH_OTHER | T2_ARITH_DOUBLE))
        state |= T2_ARITH_GENERIC;
    if (state & (is_eq ? T2_ARITH_GENERIC : T2_ARITH_OTHER) && !is_strict) return 0;
    int na = t2_value(B, sa), nb = t2_value(B, sb);
    if (B->oom) return 0;
    /* a strict equality on anything but numbers never needs to exit */
    if (is_strict && (state & (T2_ARITH_OTHER | T2_ARITH_GENERIC) ||
                      t2_const_identity(B, na) || t2_const_identity(B, nb)))
        return t2_build_strict_eq(B, na, nb, cc);
    if (is_eq && (state & T2_ARITH_OTHER || t2_const_identity(B, na) || t2_const_identity(B, nb)))
        return t2_tagged_eq(B, op, sa, sb, na, nb, cc);
    if (t2_const_not_number(B, na) || t2_const_not_number(B, nb)) return 0;
    int ra = B->nodes[na].rep, rb = B->nodes[nb].rep;
    if (ra == T2R_BOOL || rb == T2R_BOOL) return 0;
    /* an operand already a float64: the float64 path, if there is one */
    if (ra == T2R_F64 || rb == T2R_F64) {
        if (f64op < 0) return 0;
        state |= T2_ARITH_DOUBLE;
    }
    if (!(state & T2_ARITH_DOUBLE) && i32op >= 0) {
        int ia = t2_as_i32(B, na, sa, sb), ib = ia < 0 ? -1 : t2_as_i32(B, nb, sa, sb);
        if (ia < 0 || ib < 0) return 0;
        /* the exit before its guard: making it may load slots */
        int x = i32op == T2N_I32_ADD || i32op == T2N_I32_SUB || i32op == T2N_I32_MUL ||
                i32op == T2N_I32_SHR ? t2_exit(B, sa, sb) : -1;
        r = t2_node2(B, i32op, cc >= 0 ? T2R_BOOL : T2R_I32, ia, ib);
        if (B->oom) return 0;
        B->nodes[r].exit = x;
    } else if (f64op >= 0 && (state & T2_ARITH_DOUBLE || i32op < 0)) {
        int fa = t2_as_f64(B, na, sa, sb), fb = fa < 0 ? -1 : t2_as_f64(B, nb, sa, sb);
        if (fa < 0 || fb < 0) return 0;
        r = t2_node2(B, f64op, cc >= 0 ? T2R_BOOL : T2R_F64, fa, fb);
    } else {
        return 0;
    }
    if (B->oom) return 0;
    B->nodes[r].cc = (uint8_t)(cc < 0 ? 0 : cc);
    B->depth -= 2;
    t2_push_val(B, r);
    return 1;
}

/* x + delta (inc, dec, post_inc, post_dec, inc_loc, dec_loc) on slot s's
 * value: the result node, or -1 for the helper. */
static int t2_add_const(T2Builder *B, int s, int delta)
{
    int state = t2_arith_state(B), n = t2_value(B, s), r;
    if (B->oom || state & T2_ARITH_OTHER) return -1;
    if (!(state & T2_ARITH_DOUBLE)) {
        int ia = t2_as_i32(B, n, s, -1);
        if (ia < 0) return -1;
        int x = t2_exit(B, s, -1), c = t2_const_raw(B, T2R_I32, (uint32_t)delta);
        r = t2_node2(B, T2N_I32_ADD, T2R_I32, ia, c);
        if (B->oom) return -1;
        B->nodes[r].exit = x;
    } else {
        double d = delta;
        uint64_t bits;
        int fa = t2_as_f64(B, n, s, -1);
        if (fa < 0) return -1;
        memcpy(&bits, &d, 8);
        r = t2_node2(B, T2N_F64_ADD, T2R_F64, fa, t2_const_raw(B, T2R_F64, bits));
    }
    return B->oom ? -1 : r;
}

/* The ways of the property site at the instruction being built that
 * compile inline, from its cache: own data properties, and for gets also
 * prototype data properties and absent properties; for puts own writable
 * ones and adds.  Every other receiver takes the miss path (getters,
 * setters, other shapes, a megamorphic site, one with no cache yet).  The
 * shapes and holders of the ways kept are retained: the code names them by
 * handle.  The ways' index in B->ics, or -1 (out of memory). */
static int t2_inline_ic(T2Builder *B, int is_put)
{
    const T2Source *src = B->src;
    JitIC *c;
    if (!t2_grow(B, (void **)&B->ics, &B->cap_ics, B->n_ics, sizeof(JitIC))) return -1;
    c = &B->ics[B->n_ics];
    memset(c, 0, sizeof(*c));
    if (src->ics && src->site_of && src->site_of[B->cur_pc] != 0xffff) {
        const JitIC *ic = &src->ics[src->site_of[B->cur_pc]];
        /* prototype (and add) ways already stale: only the own ones */
        int stale = ic->epoch != t2_proto_epoch(t2_u32(src->bc + B->cur_pc + 1));
        c->epoch = ic->epoch;
        for (int k = 0; !ic->mega && k < ic->n && k < JIT_IC_WAYS; k++) {
            uint32_t slot = ic->slot[k];
            if (is_put ? slot != JIT_IC_ABSENT - 1 && (ic->holder[k] != GC_HANDLE_NULL || slot >= 0x7fffffffu)
                       : slot != JIT_IC_ABSENT && (slot & 0x80000000u))
                continue;   /* a setter, read-only, or a getter */
            if (stale && ic->holder[k] != GC_HANDLE_NULL) continue;
            if (!t2_retain(ic->shape[k])) continue;
            if (ic->holder[k] != GC_HANDLE_NULL && slot != JIT_IC_ABSENT && slot != JIT_IC_ABSENT - 1 &&
                !t2_retain(ic->holder[k]))
                continue;
            c->shape[c->n] = ic->shape[k];
            c->holder[c->n] = ic->holder[k];
            c->slot[c->n] = slot;
            c->n++;
        }
    }
    return B->n_ics++;
}

/* Before an instruction that may run JavaScript without a full sync (a
 * property access's getter or setter): the slots JavaScript could see go to
 * their frame cells, and the slots aliasing them take their values first. */
static void t2_expose(T2Builder *B)
{
    int nv = B->src->arg_count + B->src->var_count;
    if (!B->n_observable) return;
    for (int k = 0; k < nv && !B->oom; k++) {
        if (!B->observable[k]) continue;
        t2_unalias(B, k);
        if (B->slots[k].kind == T2S_VAL) t2_store_slot(B, k, B->slots[k].n, 0);
    }
}

/* After it: they may have changed; read them from the frame again. */
static void t2_unexpose(T2Builder *B)
{
    int nv = B->src->arg_count + B->src->var_count;
    for (int k = 0; k < nv && B->n_observable; k++)
        if (B->observable[k]) B->slots[k].kind = T2S_FRAME;
}

/* get_field / get_field2 / put_field inline from the site's cache: 1 when
 * built, 0 for the helper. */
static int t2_field(T2Builder *B, int op, JSAtom atom)
{
    int is_put = op == OP_put_field;
    int so = T2_STK(B, B->depth - (is_put ? 2 : 1));
    int ic = t2_inline_ic(B, is_put);
    if (ic < 0) return 0;
    int no = t2_value(B, so);
    if (B->oom) return 0;
    int nv = -1;
    if (is_put) {
        nv = t2_value(B, T2_STK(B, B->depth - 1));
        if (B->oom) return 0;
    }
    int x = t2_exit(B, -1, -1);
    /* Check removal: a shape an earlier access in the block proved, with
       an own data way for it, needs no test; a site that has seen one
       shape tests just it and exits otherwise (unless the function's code
       was dropped before), so the shape stays known after it. */
    const JitIC *c = &B->ics[ic];
    const T2Node *O = &B->nodes[no];
    int access = T2A_WAYS, way = -1;
    if (O->known_shape && O->known_epoch == B->shape_epoch) {
        for (int k = 0; k < c->n; k++)
            if (c->shape[k] == O->known_shape && c->holder[k] == GC_HANDLE_NULL &&
                c->slot[k] != JIT_IC_ABSENT - 1)
                way = k;
        if (way >= 0) access = T2A_KNOWN;
    }
    if (access == T2A_WAYS && !B->src->deopts && c->n == 1 && c->holder[0] == GC_HANDLE_NULL &&
        c->slot[0] != JIT_IC_ABSENT - 1) {
        const JitIC *live = &B->src->ics[B->src->site_of[B->cur_pc]];
        if (live->n == 1 && !live->mega) {
            access = T2A_CHECKED;
            way = 0;
        }
    }
    if (access == T2A_WAYS) t2_expose(B);
    int r = t2_node2(B, is_put ? T2N_PUT_FIELD : T2N_GET_FIELD, is_put ? T2R_NONE : T2R_TAGGED, no, nv);
    if (B->oom || x < 0) return 0;
    B->nodes[r].exit = x;
    B->nodes[r].ic = ic;
    B->nodes[r].atom = atom;
    B->nodes[r].access = (uint8_t)access;
    B->nodes[r].way = (int8_t)way;
    if (access == T2A_WAYS) {
        B->shape_epoch++;   /* the miss path may run anything */
    } else {
        B->nodes[no].known_shape = c->shape[way];
        B->nodes[no].known_epoch = B->shape_epoch;
    }
    /* the interpreter's cache, which the miss path looks up and fills */
    B->nodes[r].imm = B->src->ics && B->src->site_of && B->src->site_of[B->cur_pc] != 0xffff ?
        (uint64_t)(uintptr_t)&B->src->ics[B->src->site_of[B->cur_pc]] : 0;
    B->nodes[r].pc = B->cur_pc;
    B->nodes[r].depth = B->depth;
    if (access == T2A_WAYS) t2_unexpose(B);
    if (is_put) {
        B->depth -= 2;
    } else if (op == OP_get_field) {
        B->depth--;
        t2_push_val(B, r);
    } else {
        t2_push_val(B, r);  /* get_field2: obj obj.f */
    }
    return 1;
}

/* get_array_el / get_array_el2 / put_array_el on a fast array: 1 when
 * built, 0 for the helper. */
static int t2_elem(T2Builder *B, int op)
{
    int is_put = op == OP_put_array_el;
    int d = B->depth, so = T2_STK(B, d - (is_put ? 3 : 2)), si = T2_STK(B, d - (is_put ? 2 : 1));
    if (t2_arith_state(B) & T2_ARITH_OTHER) return 0;
    int no = t2_value(B, so), ni = t2_value(B, si), nv = -1;
    if (is_put) nv = t2_value(B, T2_STK(B, d - 1));
    if (B->oom || B->nodes[no].rep != T2R_TAGGED || t2_const_not_number(B, ni)) return 0;
    int ii = t2_as_i32(B, ni, -1, -1);
    if (ii < 0) return 0;
    int x = t2_exit(B, -1, -1);
    int r = t2_node2(B, is_put ? T2N_PUT_ELEM : T2N_GET_ELEM, is_put ? T2R_NONE : T2R_TAGGED, no, ii);
    if (B->oom || x < 0) return 0;
    B->nodes[r].c = nv;
    B->nodes[r].exit = x;
    if (is_put) {
        B->depth -= 3;
    } else if (op == OP_get_array_el) {
        B->depth -= 2;
        t2_push_val(B, r);
    } else {
        B->depth--;         /* get_array_el2: obj prop -> obj value */
        t2_push_val(B, r);
    }
    return 1;
}

/* Choose the carried slots (T2Builder.carried): none in a function whose
 * frame something can observe (eval, with, references to locals, an
 * arguments object) or whose entry is also a jump target; else every
 * argument and local no closure captures and no instruction T2 leaves to
 * a helper names.  0 when out of memory. */
static int t2_choose_carried(T2Builder *B)
{
    const T2Source *src = B->src;
    const uint8_t *bc = src->bc;
    int nv = src->arg_count + src->var_count;
    uint8_t *bad;
    static int no_carry = -1;
    if (no_carry < 0) no_carry = getenv("QJS_T2_NO_CARRY") != NULL;
    if (nv == 0 || !src->captured || no_carry) return 1;
    bad = calloc(nv, 1);
    if (!bad) return 0;
    for (uint32_t off = 0; off < src->len; off += t2_op_info[bc[off]].size) {
        int op = bc[off], fmt = t2_op_info[op].fmt, idx = -1;
        switch (op) {
        case OP_eval: case OP_apply_eval: case OP_special_object:
        case OP_make_loc_ref: case OP_make_arg_ref: case OP_make_var_ref_ref: case OP_make_var_ref:
        case OP_with_get_var: case OP_with_put_var: case OP_with_delete_var:
        case OP_with_make_ref: case OP_with_get_ref:
            free(bad);
            return 1;
        default:
            break;
        }
        if (t2_jump_target(bc, off) == 0) { free(bad); return 1; }
        if (fmt == T2_FMT_loc8) idx = T2_LOC(B, bc[off + 1]);
        else if (fmt == T2_FMT_loc) idx = T2_LOC(B, t2_u16(bc + off + 1));
        else if (fmt == T2_FMT_arg) idx = T2_ARG(B, t2_u16(bc + off + 1));
        if (idx < 0 || idx >= nv) continue;
        switch (op) {
        case OP_get_loc: case OP_put_loc: case OP_set_loc:
        case OP_get_arg: case OP_put_arg: case OP_set_arg:
        case OP_get_loc_check: case OP_put_loc_check: case OP_set_loc_check:
        case OP_inc_loc: case OP_dec_loc: case OP_add_loc:
            break;          /* modelled (or written to the frame around their helper) */
        default:
            bad[idx] = 1;   /* a helper reads or writes it */
            break;
        }
    }
    B->carried = calloc(B->n_slots, 1);
    B->crep = malloc(B->n_slots);
    B->crep_seen = malloc(B->n_slots);
    B->home_of = malloc(sizeof(int) * B->n_slots);
    B->is_homed = calloc(B->n_slots, 1);
    B->homed = malloc(sizeof(int) * B->n_slots);
    if (!B->carried || !B->crep || !B->crep_seen || !B->home_of || !B->is_homed || !B->homed) {
        free(bad);
        return 0;
    }
    for (int k = 0; k < nv; k++) {
        B->carried[k] = !src->captured[k] && !bad[k];
        B->crep[k] = T2R_I32;           /* optimistic; widened by the builds */
        B->home_of[k] = B->carried[k] ? B->n_carried++ : -1;
    }
    free(bad);
    if (B->n_carried == 0) {
        free(B->carried);
        B->carried = NULL;
    }
    return 1;
}

/* Choose the observable slots (T2Builder.observable): the captured
 * arguments and locals, or all of them in a function whose frame something
 * else can reach (eval, with, references to locals, an arguments object).
 * 0 when out of memory. */
static int t2_choose_observable(T2Builder *B)
{
    const T2Source *src = B->src;
    const uint8_t *bc = src->bc;
    int nv = src->arg_count + src->var_count, all = 0;
    if (nv == 0) return 1;
    B->observable = calloc(B->n_slots, 1);
    if (!B->observable) return 0;
    for (uint32_t off = 0; off < src->len; off += t2_op_info[bc[off]].size) {
        switch (bc[off]) {
        case OP_eval: case OP_apply_eval: case OP_special_object:
        case OP_make_loc_ref: case OP_make_arg_ref: case OP_make_var_ref_ref: case OP_make_var_ref:
        case OP_with_get_var: case OP_with_put_var: case OP_with_delete_var:
        case OP_with_make_ref: case OP_with_get_ref:
            all = 1;
            break;
        default:
            break;
        }
    }
    for (int k = 0; k < nv; k++) {
        B->observable[k] = (uint8_t)(all || !src->captured || src->captured[k]);
        B->n_observable += B->observable[k];
    }
    return 1;
}

/* The instruction being built as a direct call to the C function fn of its
 * n_in operands (the top of the stack, deepest first), which may run
 * JavaScript (js: the observable slots are stored around it).  The stack
 * then holds the first keep operands, then its result when it has one. */
static int t2_ccall(T2Builder *B, T2CCall *fn, int n_in, int keep, int has_result, int js)
{
    int in[3] = { -1, -1, -1 };
    for (int k = 0; k < n_in; k++) {
        in[k] = t2_value(B, T2_STK(B, B->depth - n_in + k));
        if (B->oom) return 0;
    }
    int x = t2_exit(B, -1, -1);
    if (js) t2_expose(B);
    int r = t2_node(B, T2N_CCALL, T2R_TAGGED);
    if (B->oom || x < 0) return 0;
    T2Node *N = &B->nodes[r];
    N->a = in[0]; N->b = in[1]; N->c = in[2];
    N->imm = (uint64_t)(uintptr_t)fn;
    N->exit = x;
    N->pc = B->cur_pc;
    N->depth = B->depth;
    if (js) {
        t2_unexpose(B);
        B->shape_epoch++;
    }
    B->depth -= n_in;
    for (int k = 0; k < keep; k++) t2_push_val(B, in[k]);
    if (has_result) t2_push_val(B, r);
    return 1;
}

/* A stack shuffle: the top n_in slots (deepest first) become n_out slots,
 * the k-th of them the map[k]-th of those. */
static void t2_shuffle(T2Builder *B, int n_in, int n_out, const uint8_t *map)
{
    int v[8];
    for (int k = 0; k < n_in; k++) v[k] = t2_value(B, T2_STK(B, B->depth - n_in + k));
    if (B->oom) return;
    B->depth -= n_in;
    for (int k = 0; k < n_out; k++) t2_push_val(B, v[map[k]]);
}

/* Generic: the instruction at pos through its helper. */
static int t2_generic(T2Builder *B, uint32_t pos)
{
    const uint8_t *bc = B->src->bc;
    int op = bc[pos], fmt = t2_op_info[op].fmt, touched = -1;
    /* the local a helper reads or writes (inc_loc, dec_loc, add_loc when
       they are not speculated) */
    if (fmt == T2_FMT_loc8) touched = T2_LOC(B, bc[pos + 1]);
    else if (fmt == T2_FMT_loc) touched = T2_LOC(B, t2_u16(bc + pos + 1));
    else if (fmt == T2_FMT_arg) touched = T2_ARG(B, t2_u16(bc + pos + 1));
    if (touched >= 0 && !(B->carried && B->carried[touched])) touched = -1;
    t2_sync(B);
    if (touched >= 0 && B->is_homed[touched])
        t2_store_slot(B, touched, t2_value(B, touched), 0);     /* to its frame cell */
    for (int k = 0; k < B->n_slots; k++)
        B->slots[k].kind = T2S_FRAME;
    int n = t2_node(B, T2N_GENERIC, T2R_NONE);
    if (B->oom) return 0;
    B->shape_epoch++;
    B->nodes[n].pc = pos;
    B->nodes[n].depth = B->depth;
    B->nodes[n].imm = op;
    B->nodes[n].homed_n = B->n_homed;
    B->depth = B->depth - t2_npop(bc, pos) + t2_op_info[op].n_push;
    if (op == OP_nip_catch)     /* down to its catch offset (t2_shape) */
        B->depth = B->shape.depth[pos + t2_op_info[op].size];
    if (touched >= 0 && B->is_homed[touched]) {
        /* the helper changed its frame cell: the slot takes it from there */
        int v = t2_node(B, T2N_LOAD, T2R_TAGGED);
        if (B->oom) return 0;
        B->nodes[v].slot = touched;
        B->slots[touched].kind = T2S_VAL;
        B->slots[touched].n = v;
    }
    return 1;
}

/* Build the block starting at pos; 0 when the function cannot be
 * compiled. */
/* --- Inlining ------------------------------------------------------------
 * A call site that has seen one callee, a small function that only reads
 * (arguments, locals, own data properties its caches name, constants,
 * comparisons, forward branches, return), runs inline: a guard that the
 * callee is that function, then its body as nodes.  Nothing in such a body
 * has an effect, so every guard in it leaves through the exit of the call
 * instruction itself, the frame as before the call: the interpreter just
 * makes the call.  Branches are not blocks: both sides are built, and where
 * they meet each value is a select on the condition of the side it came
 * from (YouTube's signal and flag helpers are one or two branches each).
 * QJS_T2_INLINE=0 off. */
#define T2I_MAX_LEN 96
#define T2I_MAX_STK 12
#define T2I_MAX_VARS 8
#define T2I_MAX_RET 8
typedef struct T2IState {
    int live, pred;     /* pred: a bool node, -1 when always */
    int sp;
    int stk[T2I_MAX_STK];
    int var[T2I_MAX_VARS];  /* arguments, then locals */
} T2IState;

static int g_t2_inline = -1;
uint64_t g_t2_inlined;      /* call sites inlined */

static int t2i_bool(T2Builder *B, int v)
{
    return t2_const_raw(B, T2R_BOOL, (uint64_t)(v != 0));
}

/* c ? x : y; 0x7fffffff when the representations do not mix. */
static int t2i_select(T2Builder *B, int c, int x, int y)
{
    int rx, ry, n;
    if (x == y) return x;
    rx = B->nodes[x].rep; ry = B->nodes[y].rep;
    if (rx == T2R_F64 || ry == T2R_F64 || rx == T2R_NONE || ry == T2R_NONE) return 0x7fffffff;
    n = t2_node(B, T2N_SELECT, rx == T2R_BOOL && ry == T2R_BOOL ? T2R_BOOL : T2R_TAGGED);
    if (B->oom) return 0x7fffffff;
    B->nodes[n].a = c; B->nodes[n].b = x; B->nodes[n].c = y;
    return n;
}

/* p && c, as a predicate (-1: always). */
static int t2i_and(T2Builder *B, int p, int c)
{
    if (p < 0) return c;
    return t2i_select(B, p, c, t2i_bool(B, 0));
}

static int t2i_truth(T2Builder *B, int v)
{
    if (B->nodes[v].rep == T2R_BOOL) return v;
    return t2_node2(B, T2N_TRUTH, T2R_BOOL, v, -1);
}

/* Merge state s into the state at a join, d. */
static int t2i_merge(T2Builder *B, T2IState *d, const T2IState *s, int n_vars)
{
    if (!s->live) return 1;
    if (!d->live) { *d = *s; return 1; }
    if (d->sp != s->sp) return 0;
    for (int k = 0; k < s->sp; k++) {
        int v = s->pred < 0 ? s->stk[k] : t2i_select(B, s->pred, s->stk[k], d->stk[k]);
        if (v == 0x7fffffff) return 0;
        d->stk[k] = v;
    }
    for (int k = 0; k < n_vars; k++) {
        int v = s->pred < 0 ? s->var[k] : t2i_select(B, s->pred, s->var[k], d->var[k]);
        if (v == 0x7fffffff) return 0;
        d->var[k] = v;
    }
    if (d->pred >= 0 && s->pred >= 0) {
        d->pred = t2i_select(B, s->pred, t2i_bool(B, 1), d->pred);
        if (d->pred == 0x7fffffff) return 0;
    } else {
        d->pred = -1;
    }
    return 1;
}

/* An own data property way of a callee's get_field site, copied into B->ics; -1 when there is none. */
static int t2i_field_ic(T2Builder *B, const T2Callee *c, uint32_t pos)
{
    const JitIC *ic;
    JitIC *n;
    if (!c->ics || !c->site_of || c->site_of[pos] == 0xffff) return -1;
    ic = &c->ics[c->site_of[pos]];
    if (ic->mega || ic->n != 1 || ic->holder[0] != GC_HANDLE_NULL ||
        ic->slot[0] == JIT_IC_ABSENT || ic->slot[0] == JIT_IC_ABSENT - 1 || (ic->slot[0] & 0x80000000u))
        return -1;
    if (!t2_retain(ic->shape[0])) return -1;
    if (!t2_grow(B, (void **)&B->ics, &B->cap_ics, B->n_ics, sizeof(JitIC))) return -1;
    n = &B->ics[B->n_ics];
    memset(n, 0, sizeof(*n));
    n->shape[0] = ic->shape[0];
    n->holder[0] = GC_HANDLE_NULL;
    n->slot[0] = ic->slot[0];
    n->epoch = ic->epoch;
    n->n = 1;
    return B->n_ics++;
}

static int t2i_pcall(T2Builder *B, int x, GCValue (*fn)(JSInterpFrame *, GCValue, GCValue), int a, int b)
{
    int r = t2_node2(B, T2N_PCALL, T2R_TAGGED, a, b);
    if (B->oom) return -1;
    B->nodes[r].exit = x;
    B->nodes[r].imm = (uint64_t)(uintptr_t)fn;
    return r;
}

static GCValue t2i_this1(JSInterpFrame *F, GCValue v, GCValue u) { (void)u; return t2_pure_this(F, v); }
static GCValue t2i_vref1(JSInterpFrame *F, GCValue h, GCValue u) { (void)u; return t2_pure_vref(F, h); }

static int t2i_body(T2Builder *B, const T2Callee *c, int x, const int *args, int argc, int this_n, int *result)
{
    const uint8_t *bc = c->bc;
    int n_vars = c->arg_count + c->var_count, n_ret = 0;
    int ret_pred[T2I_MAX_RET], ret_val[T2I_MAX_RET];
    T2IState *pend = calloc(c->len + 1, sizeof(T2IState));
    T2IState cur;
    int ok = 0;
    uint32_t last_pos = 0;
    if (!pend) return 0;
    memset(&cur, 0, sizeof(cur));
    cur.live = 1;
    cur.pred = -1;
    for (int k = 0; k < n_vars; k++)
        cur.var[k] = k < c->arg_count && k < argc ? args[k] : t2_const(B, JS_UNDEFINED);
    for (uint32_t pos = 0; pos < c->len; ) {
        int op = bc[pos], v, w;
        const T2OpInfo *oi = &t2_op_info[op];
        uint32_t next = pos + oi->size;
        last_pos = pos;
        if (oi->size == 0 || B->oom) goto done;
        if (pend[pos].live) {
            if (!t2i_merge(B, &pend[pos], &cur, n_vars)) goto done;
            cur = pend[pos];
        }
        if (!cur.live) { pos = next; continue; }
        if (cur.sp - oi->n_pop < 0 || cur.sp - oi->n_pop + oi->n_push > T2I_MAX_STK) goto done;
        switch (op) {
        case OP_get_arg: case OP_get_loc:
            v = t2_u16(bc + pos + 1) + (op == OP_get_loc ? c->arg_count : 0);
            if (v >= n_vars) goto done;
            cur.stk[cur.sp++] = cur.var[v];
            break;
        case OP_put_arg: case OP_put_loc: case OP_set_arg: case OP_set_loc:
            v = t2_u16(bc + pos + 1) + (op == OP_put_loc || op == OP_set_loc ? c->arg_count : 0);
            if (v >= n_vars) goto done;
            cur.var[v] = cur.stk[cur.sp - 1];
            if (op == OP_put_arg || op == OP_put_loc) cur.sp--;
            break;
        case OP_push_i32:
            cur.stk[cur.sp++] = t2_const(B, JS_MKVAL(JS_TAG_INT, (int32_t)t2_u32(bc + pos + 1)));
            break;
        case OP_push_const:
            cur.stk[cur.sp++] = t2_const(B, c->cpool[t2_u32(bc + pos + 1)]);
            break;
        case OP_push_atom_value: {
            GCValue av;
            if (!B->src->ctx || !jit_atom_value(B->src->ctx, t2_u32(bc + pos + 1), &av)) goto done;
            cur.stk[cur.sp++] = t2_const(B, av);
            break;
        }
        case OP_undefined: cur.stk[cur.sp++] = t2_const(B, JS_UNDEFINED); break;
        case OP_null: cur.stk[cur.sp++] = t2_const(B, JS_NULL); break;
        case OP_push_true: cur.stk[cur.sp++] = t2_const(B, JS_TRUE); break;
        case OP_push_false: cur.stk[cur.sp++] = t2_const(B, JS_FALSE); break;
        case OP_dup: cur.stk[cur.sp] = cur.stk[cur.sp - 1]; cur.sp++; break;
        case OP_drop: cur.sp--; break;
        case OP_nip: cur.stk[cur.sp - 2] = cur.stk[cur.sp - 1]; cur.sp--; break;
        case OP_swap: v = cur.stk[cur.sp - 1]; cur.stk[cur.sp - 1] = cur.stk[cur.sp - 2]; cur.stk[cur.sp - 2] = v; break;
        case OP_get_field:
        case OP_get_field2: {
            int ic = t2i_field_ic(B, c, pos), o = cur.stk[cur.sp - 1], r;
            if (ic < 0 || B->nodes[o].rep != T2R_TAGGED) goto done;
            r = t2_node2(B, T2N_GET_FIELD, T2R_TAGGED, o, -1);
            if (B->oom) goto done;
            B->nodes[r].exit = x;
            B->nodes[r].ic = ic;
            B->nodes[r].atom = t2_u32(bc + pos + 1);
            B->nodes[r].access = T2A_CHECKED;
            B->nodes[r].way = 0;
            B->nodes[r].pc = B->cur_pc;
            B->nodes[r].depth = B->depth;
            if (op == OP_get_field) cur.stk[cur.sp - 1] = r;
            else cur.stk[cur.sp++] = r;
            break;
        }
        case OP_push_this:
            /* a method call's receiver (an object, for a sloppy callee); a strict callee's plain call: undefined */
            if (this_n < 0) {
                if (!c->strict) goto done;
                cur.stk[cur.sp++] = t2_const(B, JS_UNDEFINED);
            } else if (c->strict) {
                cur.stk[cur.sp++] = this_n;
            } else {
                v = t2i_pcall(B, x, t2i_this1, this_n, -1);
                if (v < 0) goto done;
                cur.stk[cur.sp++] = v;
            }
            break;
        case OP_get_var_ref: case OP_get_var_ref_check:
            v = t2_u16(bc + pos + 1);
            if (v >= c->n_vref || c->vref[v] == GC_HANDLE_NULL) goto done;
            w = t2i_pcall(B, x, t2i_vref1, t2_const(B, JS_MKVAL(JS_TAG_INT, (int32_t)c->vref[v])), -1);
            if (w < 0) goto done;
            cur.stk[cur.sp++] = w;
            break;
        case OP_get_array_el:
            v = t2i_pcall(B, x, t2_pure_elem, cur.stk[cur.sp - 2], cur.stk[cur.sp - 1]);
            if (v < 0) goto done;
            cur.sp -= 2;
            cur.stk[cur.sp++] = v;
            break;

        case OP_strict_eq: case OP_strict_neq: {
            int a2 = cur.stk[cur.sp - 2], b2 = cur.stk[cur.sp - 1], r;
            cur.sp -= 2;
            r = t2_node2(B, T2N_STRICT_EQ, T2R_BOOL, a2, b2);
            if (B->oom) goto done;
            B->nodes[r].cc = op == OP_strict_neq ? T2C_NE : T2C_EQ;
            B->nodes[r].imm = t2_const_identity(B, a2) || t2_const_identity(B, b2);
            cur.stk[cur.sp++] = r;
            break;
        }
        case OP_lnot:
            v = t2i_truth(B, cur.stk[cur.sp - 1]);
            w = t2_node2(B, T2N_BOOL_NOT, T2R_BOOL, v, -1);
            cur.stk[cur.sp - 1] = w;
            break;
        case OP_if_true: case OP_if_false: case OP_goto: {
            int tgt = t2_jump_target(bc, pos);
            T2IState taken;
            if (tgt <= (int)pos || tgt >= (int)c->len) goto done;
            taken = cur;
            if (op != OP_goto) {
                int cond = t2i_truth(B, cur.stk[--cur.sp]), ncond;
                if (B->oom) goto done;
                ncond = t2_node2(B, T2N_BOOL_NOT, T2R_BOOL, cond, -1);
                taken.sp = cur.sp;
                taken.pred = t2i_and(B, cur.pred, op == OP_if_true ? cond : ncond);
                cur.pred = t2i_and(B, cur.pred, op == OP_if_true ? ncond : cond);
                if (taken.pred == 0x7fffffff || cur.pred == 0x7fffffff) goto done;
            } else {
                cur.live = 0;
            }
            if (!t2i_merge(B, &pend[tgt], &taken, n_vars)) goto done;
            break;
        }
        case OP_return: case OP_return_undef:
            if (n_ret == T2I_MAX_RET) goto done;
            ret_pred[n_ret] = cur.pred;
            ret_val[n_ret] = op == OP_return ? cur.stk[--cur.sp] : t2_const(B, JS_UNDEFINED);
            n_ret++;
            cur.live = 0;
            break;
        default:
            goto done;
        }
        pos = next;
    }
    if (n_ret == 0 || cur.live) goto done;
    {
        /* the paths are exclusive: the last return is the one left when no other's condition holds */
        int r = ret_val[n_ret - 1];
        for (int k = n_ret - 2; k >= 0; k--) {
            r = ret_pred[k] < 0 ? ret_val[k] : t2i_select(B, ret_pred[k], ret_val[k], r);
            if (r == 0x7fffffff) goto done;
        }
        *result = r;
    }
    ok = !B->oom;
 done:
    if (!ok && t2_logging())
        fprintf(stderr, "[t2] not inlined: %u bytes, stopped near op %s\n", c->len, t2_op_name[bc[last_pos]] ? t2_op_name[bc[last_pos]] : "?");
    free(pend);
    return ok;
}

/* call / call_method at pos, inline: 1 when built (the stack then holds the result), 0 when it stays a call
 * (nothing changed). */
static int t2_inline_call(T2Builder *B, uint32_t pos, int op)
{
    const T2Source *src = B->src;
    const JitIC *site;
    T2Callee c;
    int argc = t2_u16(src->bc + pos + 1), below = op == OP_call_method || op == OP_tail_call_method ? 2 : 1;
    int args[T2I_MAX_VARS], fv, x, g, res = -1, this_n = -1;
    int s_nodes = B->n_nodes, s_exits = B->n_exits, s_entries = B->n_entries, s_ics = B->n_ics;
    T2Slot *saved;
    if (g_t2_inline < 0) {
        const char *e = getenv("QJS_T2_INLINE");
        g_t2_inline = !(e && e[0] == '0');
    }
    if (!g_t2_inline || src->deopts || !src->ics || !src->site_of || src->site_of[pos] == 0xffff)
        return 0;
    site = &src->ics[src->site_of[pos]];
    if (site->mega || site->n != 1 || !src->ctx || !t2_callee(site->shape[0], src->ctx, &c)) {
        if (t2_logging()) fprintf(stderr, "[t2] not inlined at %u: site n=%d mega=%d\n", pos, site->n, site->mega);
        return 0;
    }
    if (c.len > T2I_MAX_LEN || c.arg_count + c.var_count > T2I_MAX_VARS || argc > T2I_MAX_VARS ||
        B->depth < argc + below)
        return 0;
    saved = malloc(sizeof(T2Slot) * B->n_slots);
    if (!saved) return 0;
    memcpy(saved, B->slots, sizeof(T2Slot) * B->n_slots);
    fv = t2_value(B, T2_STK(B, B->depth - argc - 1));
    for (int k = 0; k < argc; k++)
        args[k] = t2_value(B, T2_STK(B, B->depth - argc + k));
    if (below == 2)
        this_n = t2_value(B, T2_STK(B, B->depth - argc - 2));
    x = t2_exit(B, -1, -1);
    if (B->oom || x < 0 || !t2_retain(site->shape[0])) goto fail;
    g = t2_node2(B, T2N_GUARD_IS, T2R_NONE, fv, -1);
    if (B->oom) goto fail;
    B->nodes[g].exit = x;
    B->nodes[g].imm = t2_bits(c.func);
    if (!t2i_body(B, &c, x, args, argc, this_n, &res) || res < 0) goto fail;
    free(saved);
    g_t2_inlined++;
    if (t2_logging())
        fprintf(stderr, "[t2] inline %s at %u: %u bytes\n", src->name ? src->name : "?", pos, c.len);
    B->depth -= argc + below;
    t2_push_val(B, res);
    return !B->oom;
 fail:
    B->n_nodes = s_nodes; B->n_exits = s_exits; B->n_entries = s_entries; B->n_ics = s_ics;
    memcpy(B->slots, saved, sizeof(T2Slot) * B->n_slots);
    free(saved);
    B->cur_exit = -1;
    B->shape_epoch++;
    return 0;
}

static int t2_build_block(T2Builder *B, uint32_t pos)
{
    const T2Source *src = B->src;
    const uint8_t *bc = src->bc;
    for (int k = 0; k < B->n_slots; k++)
        B->slots[k].kind = T2S_FRAME;
    B->shape_epoch++;
    B->depth = B->shape.depth[pos];
    if (B->carried && pos != 0)
        for (int k = 0; k < B->n_slots; k++)
            if (B->carried[k]) t2_mark_homed(B, k);
    for (;;) {
        int op = bc[pos], n;
        const T2OpInfo *oi = &t2_op_info[op];
        uint32_t next = pos + oi->size;
        if (B->oom) return 0;
        B->cur_exit = -1;
        B->cur_pc = pos;
        switch (op) {
        case OP_push_i32:
            t2_push_val(B, t2_const(B, JS_MKVAL(JS_TAG_INT, (int32_t)t2_u32(bc + pos + 1))));
            break;
        case OP_push_const:
            t2_push_val(B, t2_const(B, src->cpool[t2_u32(bc + pos + 1)]));
            break;
        case OP_push_atom_value: {
            /* the atom's string: alive as long as the function */
            GCValue v;
            if (src->ctx && jit_atom_value(src->ctx, t2_u32(bc + pos + 1), &v)) {
                t2_push_val(B, t2_const(B, v));
            } else if (!t2_generic(B, pos)) {
                return 0;
            }
            break;
        }
        case OP_insert2: { static const uint8_t m[] = { 1, 0, 1 }; t2_shuffle(B, 2, 3, m); break; }
        case OP_insert3: { static const uint8_t m[] = { 2, 0, 1, 2 }; t2_shuffle(B, 3, 4, m); break; }
        case OP_insert4: { static const uint8_t m[] = { 3, 0, 1, 2, 3 }; t2_shuffle(B, 4, 5, m); break; }
        case OP_perm3: { static const uint8_t m[] = { 1, 0, 2 }; t2_shuffle(B, 3, 3, m); break; }
        case OP_perm4: { static const uint8_t m[] = { 2, 0, 1, 3 }; t2_shuffle(B, 4, 4, m); break; }
        case OP_perm5: { static const uint8_t m[] = { 3, 0, 1, 2, 4 }; t2_shuffle(B, 5, 5, m); break; }
        case OP_rot3l: { static const uint8_t m[] = { 1, 2, 0 }; t2_shuffle(B, 3, 3, m); break; }
        case OP_rot3r: { static const uint8_t m[] = { 2, 0, 1 }; t2_shuffle(B, 3, 3, m); break; }
        case OP_rot4l: { static const uint8_t m[] = { 1, 2, 3, 0 }; t2_shuffle(B, 4, 4, m); break; }
        case OP_rot5l: { static const uint8_t m[] = { 1, 2, 3, 4, 0 }; t2_shuffle(B, 5, 5, m); break; }
        case OP_swap2: { static const uint8_t m[] = { 2, 3, 0, 1 }; t2_shuffle(B, 4, 4, m); break; }
        case OP_nip1: { static const uint8_t m[] = { 1, 2 }; t2_shuffle(B, 3, 2, m); break; }
        case OP_dup1: { static const uint8_t m[] = { 0, 0, 1 }; t2_shuffle(B, 2, 3, m); break; }
        case OP_dup3: { static const uint8_t m[] = { 0, 1, 2, 0, 1, 2 }; t2_shuffle(B, 3, 6, m); break; }
        case OP_object:
            if (!t2_ccall(B, t2_op_object, 0, 0, 1, 0)) return 0;
            break;
        case OP_fclosure:
            if (!t2_ccall(B, t2_op_fclosure, 0, 0, 1, 0)) return 0;
            break;
        case OP_define_field:   /* obj val -> obj */
            if (!t2_ccall(B, t2_op_define_field, 2, 0, 1, 1)) return 0;
            break;
        case OP_in:
            if (!t2_ccall(B, t2_op_in, 2, 0, 1, 1)) return 0;
            break;
        case OP_instanceof:
            if (!t2_ccall(B, t2_op_instanceof, 2, 0, 1, 1)) return 0;
            break;
        case OP_typeof: {
            int v = t2_value(B, T2_STK(B, B->depth - 1));
            n = t2_node2(B, T2N_TYPEOF, T2R_TAGGED, v, -1);
            if (B->oom) return 0;
            B->depth--;
            t2_push_val(B, n);
            break;
        }
        case OP_undefined: t2_push_val(B, t2_const(B, JS_UNDEFINED)); break;
        case OP_null: t2_push_val(B, t2_const(B, JS_NULL)); break;
        case OP_push_true: t2_push_val(B, t2_const(B, JS_TRUE)); break;
        case OP_push_false: t2_push_val(B, t2_const(B, JS_FALSE)); break;
        case OP_get_loc: t2_push_copy(B, T2_LOC(B, t2_u16(bc + pos + 1))); break;
        case OP_get_arg: t2_push_copy(B, T2_ARG(B, t2_u16(bc + pos + 1))); break;
        case OP_put_loc:
        case OP_put_arg: {
            int s = op == OP_put_loc ? T2_LOC(B, t2_u16(bc + pos + 1)) : T2_ARG(B, t2_u16(bc + pos + 1));
            t2_copy(B, s, T2_STK(B, B->depth - 1));
            B->depth--;
            break;
        }
        case OP_set_loc:
        case OP_set_arg: {
            int s = op == OP_set_loc ? T2_LOC(B, t2_u16(bc + pos + 1)) : T2_ARG(B, t2_u16(bc + pos + 1));
            t2_copy(B, s, T2_STK(B, B->depth - 1));
            break;
        }
        case OP_drop:
            B->depth--;
            break;
        case OP_nip:        /* a b -> b */
            t2_copy(B, T2_STK(B, B->depth - 2), T2_STK(B, B->depth - 1));
            B->depth--;
            break;
        case OP_dup:
            t2_push_copy(B, T2_STK(B, B->depth - 1));
            break;
        case OP_dup2:       /* a b -> a b a b */
            t2_push_copy(B, T2_STK(B, B->depth - 2));
            t2_push_copy(B, T2_STK(B, B->depth - 2));
            break;
        case OP_swap: {     /* a b -> b a */
            int x = T2_STK(B, B->depth - 2), y = T2_STK(B, B->depth - 1);
            int vx = t2_value(B, x), vy = t2_value(B, y);
            t2_set_val(B, x, vy);
            t2_set_val(B, y, vx);
            break;
        }
        case OP_add: case OP_sub: case OP_mul: case OP_div:
        case OP_and: case OP_or: case OP_xor: case OP_shl: case OP_sar: case OP_shr:
        case OP_lt: case OP_lte: case OP_gt: case OP_gte:
        case OP_eq: case OP_neq: case OP_strict_eq: case OP_strict_neq:
            if (t2_binary(B, op)) break;
            if (B->oom) return 0;
            /* not speculated: the add and the loose equalities call C
               directly, the rest their helpers */
            if (op == OP_add ? !t2_ccall(B, t2_op_add, 2, 0, 1, 1) :
                op == OP_eq ? !t2_ccall(B, t2_op_eq, 2, 0, 1, 1) :
                op == OP_neq ? !t2_ccall(B, t2_op_neq, 2, 0, 1, 1) :
                !t2_generic(B, pos))
                return 0;
            break;
        case OP_get_field:
        case OP_get_field2:
        case OP_put_field:
            if (!t2_field(B, op, t2_u32(bc + pos + 1)) && !t2_generic(B, pos))
                return 0;
            break;
        case OP_call:
        case OP_call_method:
        case OP_call_constructor:
        case OP_tail_call:
        case OP_tail_call_method: {
            if (op != OP_call_constructor && t2_inline_call(B, pos, op)) {
                if (op == OP_tail_call || op == OP_tail_call_method) {
                    /* the result returned, as OP_return */
                    int v = t2_value(B, T2_STK(B, B->depth - 1));
                    B->depth--;
                    t2_sync(B);
                    n = t2_node(B, T2N_RETURN, T2R_NONE);
                    if (B->oom) return 0;
                    B->nodes[n].a = v;
                    B->nodes[n].pc = pos;
                    B->nodes[n].depth = B->depth;
                    return 1;
                }
                break;
            }
            if (B->oom) return 0;
            t2_sync(B);
            n = t2_node(B, T2N_CALL, T2R_NONE);
            if (B->oom) return 0;
            B->shape_epoch++;
            B->nodes[n].homed_n = B->n_homed;
            B->nodes[n].pc = pos;
            B->nodes[n].depth = B->depth;
            B->nodes[n].imm = op;
            B->nodes[n].argc = t2_u16(bc + pos + 1);
            B->nodes[n].kind = op == OP_call || op == OP_tail_call ? JIT_CALL_PLAIN :
                               op == OP_call_constructor ? JIT_CALL_CONSTRUCTOR : JIT_CALL_METHOD;
            B->depth = B->depth - t2_npop(bc, pos) + oi->n_push;
            if (op == OP_tail_call || op == OP_tail_call_method)
                return 1;
            break;
        }
        case OP_get_var:
        case OP_get_var_undef:
        case OP_get_var_ref:
        case OP_get_var_ref_check:
        case OP_put_var:
        case OP_put_var_init:
        case OP_put_var_ref:
        case OP_set_var_ref:
        case OP_put_var_ref_check: {
            int is_get = op == OP_get_var || op == OP_get_var_undef || op == OP_get_var_ref ||
                         op == OP_get_var_ref_check;
            int mode = op == OP_get_var_ref_check || op == OP_put_var_ref_check ? T2_VAR_CHECK :
                       op == OP_put_var_ref || op == OP_set_var_ref ? T2_VAR_PLAIN : T2_VAR_GLOBAL;
            if (t2_arith_state(B) & T2_ARITH_OTHER) {
                if (!t2_generic(B, pos)) return 0;
                break;
            }
            int v = is_get ? -1 : t2_value(B, T2_STK(B, B->depth - 1));
            int x = t2_exit(B, -1, -1);
            n = t2_node2(B, is_get ? T2N_VAR_GET : T2N_VAR_PUT, is_get ? T2R_TAGGED : T2R_NONE, v, -1);
            if (B->oom || x < 0) return 0;
            B->nodes[n].exit = x;
            B->nodes[n].imm = t2_u16(bc + pos + 1);
            B->nodes[n].kind = mode;
            if (is_get) t2_push_val(B, n);
            else if (op != OP_set_var_ref) B->depth--;
            break;
        }
        case OP_push_this:
            n = t2_node(B, T2N_THIS, T2R_TAGGED);
            if (B->oom) return 0;
            t2_push_val(B, n);
            break;
        case OP_get_loc_check:
        case OP_put_loc_check:
        case OP_set_loc_check: {
            int s = T2_LOC(B, t2_u16(bc + pos + 1));
            int v = t2_value(B, s);
            int x = t2_exit(B, -1, -1);
            n = t2_node2(B, T2N_CHECK_INIT, T2R_NONE, v, -1);
            if (B->oom || x < 0) return 0;
            B->nodes[n].exit = x;
            if (op == OP_get_loc_check) {
                t2_push_copy(B, s);
            } else {
                t2_copy(B, s, T2_STK(B, B->depth - 1));
                if (op == OP_put_loc_check) B->depth--;
            }
            break;
        }
        case OP_get_array_el:
        case OP_get_array_el2:
        case OP_put_array_el:
            if (t2_elem(B, op)) break;
            if (B->oom) return 0;
            /* not a fast array, or not an int32 index: the whole access */
            if (op == OP_put_array_el ? !t2_ccall(B, t2_op_put_elem, 3, 0, 0, 1) :
                !t2_ccall(B, t2_op_get_elem, 2, op == OP_get_array_el2, 1, 1))
                return 0;
            break;
        case OP_inc:
        case OP_dec: {
            int r = t2_add_const(B, T2_STK(B, B->depth - 1), op == OP_inc ? 1 : -1);
            if (r < 0) { if (!t2_generic(B, pos)) return 0; break; }
            B->depth--;
            t2_push_val(B, r);
            break;
        }
        case OP_post_inc:
        case OP_post_dec: { /* a -> a a+1: a stays as it is when it is a number */
            int r = t2_add_const(B, T2_STK(B, B->depth - 1), op == OP_post_inc ? 1 : -1);
            if (r < 0) { if (!t2_generic(B, pos)) return 0; break; }
            t2_push_val(B, r);
            break;
        }
        case OP_inc_loc:
        case OP_dec_loc: {
            int s = T2_LOC(B, bc[pos + 1]);
            int r = t2_add_const(B, s, op == OP_inc_loc ? 1 : -1);
            if (r < 0) { if (!t2_generic(B, pos)) return 0; break; }
            t2_set_val(B, s, r);
            break;
        }
        case OP_add_loc: {  /* loc += pop */
            int s = T2_LOC(B, bc[pos + 1]), sb = T2_STK(B, B->depth - 1);
            int state = t2_arith_state(B), r = -1;
            if (!(state & T2_ARITH_OTHER)) {
                int na = t2_value(B, s), nb = t2_value(B, sb);
                if (!t2_const_not_number(B, nb)) {
                    if (!(state & T2_ARITH_DOUBLE)) {
                        int ia = t2_as_i32(B, na, s, sb), ib = ia < 0 ? -1 : t2_as_i32(B, nb, s, sb);
                        if (ia >= 0 && ib >= 0) {
                            int x = t2_exit(B, s, sb);
                            r = t2_node2(B, T2N_I32_ADD, T2R_I32, ia, ib);
                            if (!B->oom) B->nodes[r].exit = x;
                        }
                    } else {
                        int fa = t2_as_f64(B, na, s, sb), fb = fa < 0 ? -1 : t2_as_f64(B, nb, s, sb);
                        if (fa >= 0 && fb >= 0)
                            r = t2_node2(B, T2N_F64_ADD, T2R_F64, fa, fb);
                    }
                }
            }
            if (B->oom) return 0;
            if (r < 0) { if (!t2_generic(B, pos)) return 0; break; }
            B->depth--;
            t2_set_val(B, s, r);
            break;
        }
        case OP_neg: {
            int s = T2_STK(B, B->depth - 1), state = t2_arith_state(B), r = -1;
            if (!(state & T2_ARITH_OTHER)) {
                int na = t2_value(B, s);
                if (!(state & T2_ARITH_DOUBLE)) {
                    int ia = t2_as_i32(B, na, s, -1);
                    if (ia >= 0) {
                        int x = t2_exit(B, s, -1);
                        r = t2_node2(B, T2N_I32_NEG, T2R_I32, ia, -1);
                        if (!B->oom) B->nodes[r].exit = x;
                    }
                } else {
                    int fa = t2_as_f64(B, na, s, -1);
                    if (fa >= 0) r = t2_node2(B, T2N_F64_NEG, T2R_F64, fa, -1);
                }
            }
            if (B->oom) return 0;
            if (r < 0) { if (!t2_generic(B, pos)) return 0; break; }
            B->depth--;
            t2_push_val(B, r);
            break;
        }
        case OP_lnot: {     /* not of its truthiness (which runs no JavaScript) */
            int v = t2_value(B, T2_STK(B, B->depth - 1)), t = v;
            if (B->oom) return 0;
            if (B->nodes[v].rep != T2R_BOOL) {
                t = t2_node2(B, T2N_TRUTH, T2R_BOOL, v, -1);
                if (B->oom) return 0;
                B->nodes[t].pc = pos;
            }
            int r = t2_node2(B, T2N_BOOL_NOT, T2R_BOOL, t, -1);
            if (B->oom) return 0;
            B->depth--;
            t2_push_val(B, r);
            break;
        }
        case OP_goto:
        case OP_if_true:
        case OP_if_false: {
            int target = t2_jump_target(bc, pos), cond = -1;
            if (op != OP_goto) {
                cond = t2_value(B, T2_STK(B, B->depth - 1));
                B->depth--;
            }
            t2_sync_at(B, 1);
            if ((uint32_t)target <= pos) {
                n = t2_node(B, T2N_POLL, T2R_NONE);
                if (B->oom) return 0;
                B->nodes[n].homed_n = B->n_homed;
                B->nodes[n].pc = pos;
                B->nodes[n].depth = B->depth + (op != OP_goto);
            }
            if (op == OP_goto) {
                n = t2_node(B, T2N_JUMP, T2R_NONE);
                if (B->oom) return 0;
                B->nodes[n].t = target;
            } else {
                int t = cond;
                if (B->nodes[cond].rep != T2R_BOOL && B->nodes[cond].rep != T2R_I32) {
                    t = t2_node2(B, T2N_TRUTH, T2R_BOOL, cond, -1);
                    if (B->oom) return 0;
                    B->nodes[t].pc = pos;
                }
                n = t2_node(B, T2N_BRANCH, T2R_NONE);
                if (B->oom) return 0;
                B->nodes[n].a = t;
                B->nodes[n].t = op == OP_if_true ? target : (int)next;
                B->nodes[n].e = op == OP_if_true ? (int)next : target;
            }
            return 1;
        }
        case OP_gosub: {
            /* a finally block, entered with where it returns to pushed (the instruction after this one,
             * a block of its own: t2_shape), as the interpreter's gosub.  QJS_T2_FINALLY=0: not compiled */
            static int fin = -1;
            if (fin < 0) { const char *e = getenv("QJS_T2_FINALLY"); fin = !(e && e[0] == '0'); }
            int target = t2_jump_target(bc, pos);
            if (!fin || target <= (int)pos) {
                B->why = "an instruction T2 does not compile";
                B->why_op = op;
                return 0;
            }
            t2_push_val(B, t2_const(B, JS_MKVAL(JS_TAG_INT, (int32_t)next)));
            t2_sync_at(B, 1);
            n = t2_node(B, T2N_JUMP, T2R_NONE);
            if (B->oom) return 0;
            B->nodes[n].t = target;
            return 1;
        }
        case OP_ret: {
            /* back to the gosub's next instruction: one of the function's gosubs' (T2N_RET) */
            static int fin = -1;
            if (fin < 0) { const char *e = getenv("QJS_T2_FINALLY"); fin = !(e && e[0] == '0'); }
            if (!fin) {
                B->why = "an instruction T2 does not compile";
                B->why_op = op;
                return 0;
            }
            int v = t2_value(B, T2_STK(B, B->depth - 1));
            B->depth--;
            t2_sync_at(B, 1);
            n = t2_node(B, T2N_RET, T2R_NONE);
            if (B->oom) return 0;
            B->nodes[n].a = v;
            return 1;
        }
        case OP_return:
        case OP_return_undef: {
            int v = op == OP_return ? t2_value(B, T2_STK(B, B->depth - 1)) : t2_const(B, JS_UNDEFINED);
            if (op == OP_return) B->depth--;
            /* the interpreter's return path reads the frame (closing
               captured variables) */
            t2_sync(B);
            n = t2_node(B, T2N_RETURN, T2R_NONE);
            if (B->oom) return 0;
            B->nodes[n].a = v;
            B->nodes[n].pc = pos;
            B->nodes[n].depth = B->depth;
            return 1;
        }
        default:
            if (src->jumps[op] || op == OP_invalid || src->helpers[op] == src->helpers[OP_invalid]) {
                B->why = "an instruction T2 does not compile";
                B->why_op = op;
                return 0;
            }
            if (!t2_generic(B, pos))
                return 0;
            if (t2_ends_block(op))
                return 1;   /* throw, tail calls: the helper never continues here */
            break;
        }
        pos = next;
        if (pos >= src->len) {
            B->why = "falls off the end";
            return 0;
        }
        if (B->shape.block_start[pos]) {
            t2_sync_at(B, 1);
            n = t2_node(B, T2N_JUMP, T2R_NONE);
            if (B->oom) return 0;
            B->nodes[n].t = pos;
            return 1;
        }
    }
}

/* --- Code generation ----------------------------------------------------- */

/* rbx: F; r12, r13, r14: arg_buf, var_buf, stack_buf. */
#define T2_F    X_RBX
#define T2_ARGS X_R12
#define T2_VARS X_R13
#define T2_STKR X_R14
#define T2_HEAP X_R15   /* g_gc.heap_base: a handle's object is at heap + h*16 + 16 */
static const int t2_saved[] = { X_RBX, X_RSI, X_RDI, X_RBP, X_R12, X_R13, X_R14, X_R15 };
#define T2_N_SAVED ((int)(sizeof(t2_saved) / sizeof(t2_saved[0])))
#define T2_MAX_FRAME 3072   /* stays below a page: no stack probe */
#define T2_F64_ADDEND ((uint64_t)GC_FLOAT64_TAG_ADDEND << 32)

typedef struct T2Gen {
    T2Builder *B;
    XAsm a;
    int8_t *home_reg;       /* by slot: the register a carried slot's home is, -1: memory */
    uint32_t n_spills;      /* homes follow the spills */
    int *flush_label;       /* by homed prefix length: store the homes, then the epilogue */
    int *block_label;       /* by bytecode offset; -1: none */
    int epilogue;           /* label: eax holds the result */
    uint32_t frame;         /* bytes below the saved registers */
    uint32_t prolog_len;
    int saved[T2_N_SAVED], n_saved;     /* the callee-saved registers it uses, in push order */
    int exit_stub;          /* label: the shared exit (compact exits), -1: none yet */
    int32_t save_disp;      /* [rsp + save_disp]: where the shared exit saves the registers */
    uint8_t prolog_at[T2_N_SAVED + 1];  /* offset after each push, then after sub */
} T2Gen;

static void t2_slot_addr(T2Builder *B, int slot, int *base, int32_t *disp)
{
    const T2Source *src = B->src;
    if (slot < src->arg_count) { *base = T2_ARGS; *disp = slot * 8; }
    else if (slot < src->arg_count + src->var_count) { *base = T2_VARS; *disp = (slot - src->arg_count) * 8; }
    else { *base = T2_STKR; *disp = (slot - src->arg_count - src->var_count) * 8; }
}

/* Node n's raw bits (its representation's) into register r. */
static void t2_get(T2Gen *G, int r, int n)
{
    T2Node *N = &G->B->nodes[n];
    if (N->op == T2N_CONST)
        x_mov_ri(&G->a, r, N->imm);
    else if (N->reg >= 0) {
        if (N->reg != r) x_mov_rr(&G->a, r, N->reg);
    } else
        x_load(&G->a, r, X_RSP, 32 + N->spill * 8);
}

/* A carried slot's home in memory, as [rsp + disp]. */
static int32_t t2_home_disp(T2Gen *G, int slot)
{
    return (int32_t)(32 + (G->n_spills + (uint32_t)G->B->home_of[slot]) * 8);
}

static void t2_home_load(T2Gen *G, int r, int slot)
{
    if (G->home_reg[slot] >= 0) x_mov_rr(&G->a, r, G->home_reg[slot]);
    else x_load(&G->a, r, X_RSP, t2_home_disp(G, slot));
}

static void t2_home_store(T2Gen *G, int slot, int r)
{
    if (G->home_reg[slot] >= 0) x_mov_rr(&G->a, G->home_reg[slot], r);
    else x_store(&G->a, X_RSP, t2_home_disp(G, slot), r);
}

static void t2_put(T2Gen *G, int n, int r)
{
    T2Node *N = &G->B->nodes[n];
    if (N->reg >= 0) {
        if (N->reg != r) x_mov_rr(&G->a, N->reg, r);
    } else if (N->spill >= 0) {
        x_store(&G->a, X_RSP, 32 + N->spill * 8, r);
    }
}

/* rax: a double's bits; make it a tagged value: an int32 when it is one
 * (not -0), as the interpreter's fast paths want, else the double with its
 * NaNs canonical.  Clobbers rcx, rdx, xmm0, xmm1. */
static void t2_box_f64_rax(T2Gen *G)
{
    XAsm *a = &G->a;
    int not_int = x_new_label(a), is_int = x_new_label(a), ok = x_new_label(a), done = x_new_label(a);
    x_movq_xr(a, 0, X_RAX);
    x_cvttsd2si32(a, X_RCX, 0);
    x_cvtsi2sd32(a, 1, X_RCX);
    x_ucomisd(a, 0, 1);
    x_jcc(a, X_CC_NE, not_int);
    x_jcc(a, 0xa /* P: NaN */, not_int);
    x_test32(a, X_RCX, X_RCX);
    x_jcc(a, X_CC_NE, is_int);
    x_test64(a, X_RAX, X_RAX);
    x_jcc(a, 8 /* S: -0 */, not_int);
    x_bind(a, is_int);
    x_byte(a, 0x89); x_byte(a, 0xc8);       /* mov eax, ecx */
    x_jmp(a, done);
    x_bind(a, not_int);
    x_mov_rr(a, X_RCX, X_RAX);
    x_bt64_i(a, 6, X_RCX, 63);              /* btr: |bits| */
    x_mov_ri(a, X_RDX, 0x7ff0000000000000ull);
    x_cmp_rr(a, X_RCX, X_RDX);
    x_jcc(a, X_CC_BE, ok);
    x_mov_ri(a, X_RAX, 0x7ff8000000000000ull);
    x_bind(a, ok);
    x_mov_ri(a, X_RCX, T2_F64_ADDEND);
    x_alu_rr64(a, X_SUB, X_RAX, X_RCX);
    x_bind(a, done);
}

/* Node n's value as a tagged GCValue into rax (clobbers rcx, rdx). */
static void t2_get_boxed(T2Gen *G, int n)
{
    XAsm *a = &G->a;
    T2Node *N = &G->B->nodes[n];
    if (N->op == T2N_CONST) {
        GCValue v;
        if (N->rep == T2R_I32) v = JS_MKVAL(JS_TAG_INT, (int32_t)(uint32_t)N->imm);
        else if (N->rep == T2R_BOOL) v = JS_MKVAL(JS_TAG_BOOL, N->imm != 0);
        else if (N->rep == T2R_F64) { double d; memcpy(&d, &N->imm, 8); v = GC_NewFloat64(d); }
        else memcpy(&v, &N->imm, 8);
        x_mov_ri(a, X_RAX, t2_bits(v));
        return;
    }
    t2_get(G, X_RAX, n);
    switch (N->rep) {
    case T2R_I32:       /* an int32's value is its zero-extended bits */
        x_byte(a, 0x89); x_byte(a, 0xc0);   /* mov eax, eax */
        break;
    case T2R_BOOL:
        x_byte(a, 0x89); x_byte(a, 0xc0);   /* mov eax, eax */
        x_mov_ri(a, X_RCX, (uint64_t)(uint32_t)JS_TAG_BOOL << 32);
        x_alu_rr64(a, X_OR, X_RAX, X_RCX);
        break;
    case T2R_F64:
        t2_box_f64_rax(G);
        break;
    default:
        break;
    }
}

/* rax: raw bits in representation rep; make it a tagged value (clobbers
 * rcx, rdx). */
static void t2_box_rax(T2Gen *G, int rep)
{
    XAsm *a = &G->a;
    switch (rep) {
    case T2R_I32:
        x_byte(a, 0x89); x_byte(a, 0xc0);   /* mov eax, eax */
        break;
    case T2R_BOOL:
        x_byte(a, 0x89); x_byte(a, 0xc0);
        x_mov_ri(a, X_RCX, (uint64_t)(uint32_t)JS_TAG_BOOL << 32);
        x_alu_rr64(a, X_OR, X_RAX, X_RCX);
        break;
    case T2R_F64:
        t2_box_f64_rax(G);
        break;
    default:
        break;
    }
}

/* Store the homes of the first n homed slots to their frame cells (for the
 * interpreter, at an exit or an exception); clobbers rax, rcx, rdx. */
static void t2_emit_flush(T2Gen *G, int n)
{
    T2Builder *B = G->B;
    for (int k = 0; k < n; k++) {
        int s = B->homed[k], base;
        int32_t disp;
        t2_home_load(G, X_RAX, s);
        t2_box_rax(G, B->crep[s]);
        t2_slot_addr(B, s, &base, &disp);
        x_store(&G->a, base, disp, X_RAX);
    }
}

/* Where code leaves T2 with eax set and n slots homed: through a stub that
 * stores the homes first. */
static int t2_leave_label(T2Gen *G, int n)
{
    if (n <= 0) return G->epilogue;
    if (G->flush_label[n] < 0) G->flush_label[n] = x_new_label(&G->a);
    return G->flush_label[n];
}

/* F->sp (stack depth d) and F->pc for the instruction at pc: just past its
 * opcode, as a helper runs it (at > 0), or at its start, where the
 * interpreter continues after an exit (at = 0). */
static void t2_set_frame_at(T2Gen *G, uint32_t pc, int d, int at)
{
    x_lea(&G->a, X_RAX, T2_STKR, d * 8);
    x_store(&G->a, T2_F, offsetof(JSInterpFrame, sp), X_RAX);
    x_mov_ri(&G->a, X_RAX, (uint64_t)(uintptr_t)(G->B->src->bc + pc + at));
    x_store(&G->a, T2_F, offsetof(JSInterpFrame, pc), X_RAX);
}

static inline void t2_set_frame_pc(T2Gen *G, uint32_t pc, int d)
{
    t2_set_frame_at(G, pc, d, 1);
}

static int t2_has_result(int op)
{
    return op != T2N_CONST && op != T2N_STORE && op != T2N_GENERIC && op != T2N_BRANCH &&
           op != T2N_JUMP && op != T2N_POLL && op != T2N_RETURN && op != T2N_PUT_FIELD && op != T2N_RET &&
           op != T2N_PUT_ELEM && op != T2N_CALL && op != T2N_CHECK_INIT && op != T2N_VAR_PUT &&
           op != T2N_GUARD_IS;
}

/* Fuse a comparison into the branch that is its only use: the branch
 * compares and jumps on the flags (an int32 comparison, or a float64 one
 * other than equality, which needs two flags).  Its inputs then live until
 * the branch, past the stores between them. */
static void t2_fuse_branches(T2Builder *B)
{
    int *uses = calloc(B->n_nodes + 1, sizeof(int));
    if (!uses) return;
    for (int i = 0; i < B->n_nodes; i++) {
        T2Node *N = &B->nodes[i];
        if (N->a >= 0) uses[N->a]++;
        if (N->b >= 0) uses[N->b]++;
        if (N->c >= 0) uses[N->c]++;
    }
    for (int x = 0; x < B->n_exits; x++)
        for (int k = 0; k < B->exits[x].n; k++)
            uses[B->entries[B->exits[x].first + k].node]++;
    for (int i = 0; i < B->n_nodes; i++) {
        T2Node *N = &B->nodes[i];
        if (N->op != T2N_BRANCH || N->a < 0 || uses[N->a] != 1) continue;
        T2Node *C = &B->nodes[N->a];
        if (C->op == T2N_I32_CMP || (C->op == T2N_F64_CMP && C->cc != T2C_EQ && C->cc != T2C_NE))
            C->fused = 1;
    }
    free(uses);
}

/* Where each value lives, from its definition to its last use (in a block,
 * or at an exit that stores it): one of the free callee-saved registers
 * (pool, n_pool) while one is free, else a native stack slot.  Values do
 * not cross blocks (carried slots have homes), so first come first served
 * is close to what a linear scan would do. */
static int t2_assign_spills(T2Builder *B, uint32_t *n_spills, const int *pool, int n_pool)
{
    int *free_list, n_free = 0, top = 0, free_regs[4], n_free_regs = 0;
    for (int k = 0; k < n_pool; k++) free_regs[n_free_regs++] = pool[k];
    for (int i = 0; i < B->n_nodes; i++) B->nodes[i].last_use = -1;
    for (int i = 0; i < B->n_nodes; i++) {
        T2Node *N = &B->nodes[i];
        if (N->a >= 0) B->nodes[N->a].last_use = i;
        if (N->b >= 0) B->nodes[N->b].last_use = i;
        if (N->c >= 0) B->nodes[N->c].last_use = i;
        if (N->exit >= 0) {
            T2Exit *x = &B->exits[N->exit];
            for (int k = 0; k < x->n; k++)
                B->nodes[B->entries[x->first + k].node].last_use = i;
        }
        /* a fused comparison is computed at its branch */
        if (N->op == T2N_BRANCH && N->a >= 0 && B->nodes[N->a].fused) {
            T2Node *C = &B->nodes[N->a];
            if (C->a >= 0) B->nodes[C->a].last_use = i;
            if (C->b >= 0) B->nodes[C->b].last_use = i;
        }
    }
    free_list = malloc(sizeof(int) * (B->n_nodes + 1));
    if (!free_list) return 0;
#define T2_GIVE_BACK(M) do {                                                 \
        if ((M)->reg >= 0) free_regs[n_free_regs++] = (M)->reg;              \
        else if ((M)->spill >= 0) free_list[n_free++] = (M)->spill;          \
        (M)->last_use = -2;     /* given back */                             \
    } while (0)
    for (int i = 0; i < B->n_nodes; i++) {
        T2Node *N = &B->nodes[i];
        int ins[3] = { N->a, N->b, N->c };
        if (N->op == T2N_BRANCH && N->a >= 0 && B->nodes[N->a].fused) {
            ins[0] = B->nodes[N->a].a;
            ins[1] = B->nodes[N->a].b;
        }
        for (int k = 0; k < 3; k++) {
            int m = ins[k];
            if (m >= 0 && B->nodes[m].last_use == i)
                T2_GIVE_BACK(&B->nodes[m]);
        }
        if (t2_has_result(N->op) && N->last_use >= 0 && !N->fused) {
            if (n_free_regs) N->reg = (int8_t)free_regs[--n_free_regs];
            else N->spill = n_free ? free_list[--n_free] : top++;
        }
        /* values only an exit read die here too */
        if (N->exit >= 0) {
            T2Exit *x = &B->exits[N->exit];
            for (int k = 0; k < x->n; k++) {
                T2Node *M = &B->nodes[B->entries[x->first + k].node];
                if (M->last_use == i)
                    T2_GIVE_BACK(M);
            }
        }
    }
#undef T2_GIVE_BACK
    free(free_list);
    *n_spills = (uint32_t)top;
    return 1;
}

static int t2_exit_label(T2Gen *G, int x)
{
    T2Exit *E = &G->B->exits[x];
    if (E->label < 0) E->label = x_new_label(&G->a);
    return E->label;
}

/* Where the instruction of exit x leaves when what it called threw: the
 * exit's frame state, F->pc past the opcode, JSOP_EXCEPTION (the code is
 * kept: nothing failed to hold). */
static int t2_throw_label(T2Gen *G, int x)
{
    T2Exit *E = &G->B->exits[x];
    if (E->throw_label < 0) E->throw_label = x_new_label(&G->a);
    return E->throw_label;
}

/* Compare a comparison's operands and return the condition under which
 * it is true (a fused branch jumps on it). */
static int t2_emit_cmp_flags(T2Gen *G, T2Node *N)
{
    XAsm *a = &G->a;
    static const uint8_t ccs[] = { X_CC_L, X_CC_LE, X_CC_G, X_CC_GE, X_CC_E, X_CC_NE };
    if (N->op == T2N_I32_CMP) {
        t2_get(G, X_RAX, N->a);
        t2_get(G, X_RCX, N->b);
        x_alu_rr32(a, X_CMP, X_RAX, X_RCX);
        return ccs[N->cc];
    }
    t2_get(G, X_RAX, N->a);
    x_movq_xr(a, 0, X_RAX);
    t2_get(G, X_RAX, N->b);
    x_movq_xr(a, 1, X_RAX);
    switch (N->cc) {
    case T2C_LT: x_ucomisd(a, 1, 0); return X_CC_A;    /* b > a */
    case T2C_LE: x_ucomisd(a, 1, 0); return X_CC_AE;
    case T2C_GT: x_ucomisd(a, 0, 1); return X_CC_A;
    default:     x_ucomisd(a, 0, 1); return X_CC_AE;   /* T2C_GE */
    }
}

/* Set al from the flags of a comparison (int: signed cc; f64: after
 * ucomisd with the operands ordered for the cc). */
static void t2_emit_cmp(T2Gen *G, T2Node *N, int is_f64)
{
    XAsm *a = &G->a;
    if (!is_f64) {
        static const uint8_t ccs[] = { X_CC_L, X_CC_LE, X_CC_G, X_CC_GE, X_CC_E, X_CC_NE };
        t2_get(G, X_RAX, N->a);
        t2_get(G, X_RCX, N->b);
        x_alu_rr32(a, X_CMP, X_RAX, X_RCX);
        x_setcc_eax(a, ccs[N->cc]);
        return;
    }
    /* xmm0 = a, xmm1 = b */
    t2_get(G, X_RAX, N->a);
    x_movq_xr(a, 0, X_RAX);
    t2_get(G, X_RAX, N->b);
    x_movq_xr(a, 1, X_RAX);
    switch (N->cc) {
    case T2C_LT: x_ucomisd(a, 1, 0); x_setcc_eax(a, X_CC_A); break;    /* b > a */
    case T2C_LE: x_ucomisd(a, 1, 0); x_setcc_eax(a, X_CC_AE); break;
    case T2C_GT: x_ucomisd(a, 0, 1); x_setcc_eax(a, X_CC_A); break;
    case T2C_GE: x_ucomisd(a, 0, 1); x_setcc_eax(a, X_CC_AE); break;
    case T2C_EQ:    /* ZF and not PF */
        x_ucomisd(a, 0, 1);
        x_setcc_eax(a, X_CC_E);
        x_setcc_r8(a, 0xb, X_RCX);          /* setnp cl */
        x_alu_rr32(a, X_AND, X_RAX, X_RCX);
        break;
    case T2C_NE:    /* not ZF, or PF */
        x_ucomisd(a, 0, 1);
        x_setcc_eax(a, X_CC_NE);
        x_setcc_r8(a, 0xa, X_RCX);          /* setp cl */
        x_alu_rr32(a, X_OR, X_RAX, X_RCX);
        x_alu_ri32(a, 4, X_RAX, 1);         /* and eax, 1 */
        break;
    }
}

/* --- Objects -------------------------------------------------------------- */

/* Where JSObject's flag bits are (bitfields: found once, by setting each). */
static struct {
    int ready;
    int32_t exotic_off, fast_array_off, watched_off, extensible_off, htmldda_off;  /* their bytes */
    uint8_t exotic, fast_array, watched, extensible, htmldda;                     /* their bits */
} t2_obj;

static int t2_find_bit(const uint8_t *b, size_t n, uint8_t *mask)
{
    for (size_t k = 0; k < n; k++)
        if (b[k]) { *mask = b[k]; return (int)k; }
    return -1;
}

static void t2_obj_layout(void)
{
    JSObject o;
    if (t2_obj.ready) return;
    memset(&o, 0, sizeof(o)); o.is_exotic = 1;
    t2_obj.exotic_off = t2_find_bit((const uint8_t *)&o, sizeof(o), &t2_obj.exotic);
    memset(&o, 0, sizeof(o)); o.fast_array = 1;
    t2_obj.fast_array_off = t2_find_bit((const uint8_t *)&o, sizeof(o), &t2_obj.fast_array);
    memset(&o, 0, sizeof(o)); o.is_watched = 1;
    t2_obj.watched_off = t2_find_bit((const uint8_t *)&o, sizeof(o), &t2_obj.watched);
    memset(&o, 0, sizeof(o)); o.extensible = 1;
    t2_obj.extensible_off = t2_find_bit((const uint8_t *)&o, sizeof(o), &t2_obj.extensible);
    memset(&o, 0, sizeof(o)); o.is_HTMLDDA = 1;
    t2_obj.htmldda_off = t2_find_bit((const uint8_t *)&o, sizeof(o), &t2_obj.htmldda);
    t2_obj.ready = 1;
}

#define T2_OBJ(field) ((int32_t)(2 * GC_HEADER_SIZE + offsetof(JSObject, field)))
#define T2_OBJ_BYTE(off) ((int32_t)(2 * GC_HEADER_SIZE) + (off))
#define T2_OBJ_INLINE_PROPS ((int32_t)(2 * GC_HEADER_SIZE + ((sizeof(JSObject) + 7) & ~(size_t)7)))

/* rax: a tagged value; exit unless it is an object.  Then rdx: its handle's
 * base (heap + h*16; the object's fields at T2_OBJ offsets). */
static void t2_emit_object(T2Gen *G, int exit_label)
{
    XAsm *a = &G->a;
    x_mov_rr(a, X_RCX, X_RAX);
    x_shr64_i(a, X_RCX, 32);
    x_cmp32_i(a, X_RCX, (uint32_t)JS_TAG_OBJECT);
    x_jcc(a, X_CC_NE, exit_label);
    x_byte(a, 0x89); x_byte(a, 0xc2);       /* mov edx, eax */
    x_shl64_i(a, X_RDX, 4);
    x_alu_rr64(a, X_ADD, X_RDX, T2_HEAP);
}

/* r8: the property array of the object at base reg (its own array, or its
 * inline slots). */
static void t2_emit_props(T2Gen *G, int reg)
{
    XAsm *a = &G->a;
    int in_obj = x_new_label(a), have = x_new_label(a);
    x_load32(a, X_R8, reg, T2_OBJ(prop_handle));
    x_test32(a, X_R8, X_R8);
    x_jcc(a, X_CC_E, in_obj);
    x_shl64_i(a, X_R8, 4);
    x_alu_rr64(a, X_ADD, X_R8, T2_HEAP);
    x_alu_ri(a, 0, X_R8, 2 * GC_HEADER_SIZE);
    x_jmp(a, have);
    x_bind(a, in_obj);
    x_lea(a, X_R8, reg, T2_OBJ_INLINE_PROPS);
    x_bind(a, have);
}

/* The prototype epoch of atom still the one the ways were filled with
 * (jit_proto_epoch); exit if not.  Clobbers r9, r10. */
static void t2_emit_epoch_check(T2Gen *G, JSAtom atom, uint32_t epoch, int exit_label)
{
    XAsm *a = &G->a;
    x_mov_ri(a, X_R9, (uint64_t)(uintptr_t)t2_proto_epoch_addr());
    x_load32(a, X_R10, X_R9, 0);
    x_mov_ri(a, X_R9, (uint64_t)(uintptr_t)t2_atom_epoch_addr(atom));
    x_rex(a, 0, X_R10, 0, X_R9); x_byte(a, 0x03); x_mem(a, X_R10, X_R9, 0);   /* add r10d, [r9] */
    x_cmp32_i(a, X_R10, epoch);
    x_jcc(a, X_CC_NE, exit_label);
}

/* Mark the card of the heap slot at address reg (gc_dirty_slot); clobbers
 * rax, rcx. */
static void t2_emit_card(T2Gen *G, int reg)
{
    XAsm *a = &G->a;
#if GC_SOFTWARE_DIRTY
    x_mov_rr(a, X_RAX, reg);
    x_alu_rr64(a, X_SUB, X_RAX, T2_HEAP);
    x_shr64_i(a, X_RAX, GC_CARD_SHIFT);
    x_mov_ri(a, X_RCX, (uint64_t)(uintptr_t)&g_gc.cards);
    x_load(a, X_RCX, X_RCX, 0);
    x_store8_idx_i(a, X_RCX, X_RAX, 1);
#else
    (void)a; (void)reg;
#endif
}

/* A get or put whose shape is known or checked (T2A_KNOWN, T2A_CHECKED):
 * r8 the address of its way's slot.  rax: the receiver. */
static void t2_emit_field_slot(T2Gen *G, T2Node *N, int ex)
{
    XAsm *a = &G->a;
    const JitIC *ic = &G->B->ics[N->ic];
    if (N->access == T2A_KNOWN) {
        x_byte(a, 0x89); x_byte(a, 0xc2);   /* mov edx, eax: an object, as proved */
        x_shl64_i(a, X_RDX, 4);
        x_alu_rr64(a, X_ADD, X_RDX, T2_HEAP);
    } else {
        t2_emit_object(G, ex);
        x_load32(a, X_RCX, X_RDX, T2_OBJ(shape_handle));
        x_cmp32_i(a, X_RCX, ic->shape[N->way]);
        x_jcc(a, X_CC_NE, ex);
    }
    t2_emit_props(G, X_RDX);
    x_lea(a, X_R8, X_R8, (int32_t)ic->slot[N->way] * 8);
}

static void t2_emit_get_field(T2Gen *G, int i)
{
    T2Builder *B = G->B;
    T2Node *N = &B->nodes[i];
    const JitIC *ic = &B->ics[N->ic];
    XAsm *a = &G->a;
    if (N->access != T2A_WAYS) {
        t2_get(G, X_RAX, N->a);
        t2_emit_field_slot(G, N, t2_exit_label(G, N->exit));
        x_load(a, X_RAX, X_R8, 0);
        t2_put(G, i, X_RAX);
        return;
    }
    int ex = t2_exit_label(G, N->exit), done = x_new_label(a), way[JIT_IC_WAYS], miss = x_new_label(a);
    t2_get_boxed(G, N->a);
    t2_emit_object(G, miss);
    x_load32(a, X_RCX, X_RDX, T2_OBJ(shape_handle));
    for (int k = 0; k < ic->n; k++) {
        way[k] = x_new_label(a);
        x_cmp32_i(a, X_RCX, ic->shape[k]);
        x_jcc(a, X_CC_E, way[k]);
    }
    /* another shape, or a primitive: the whole get (t2_get_field_miss,
       through the interpreter's cache), getters included; it throws
       through the exit's frame state, and null and undefined go to the
       interpreter to throw there */
    x_bind(a, miss);
    x_mov_rr(a, X_RDX, X_RAX);
    t2_set_frame_pc(G, N->pc, N->depth);    /* the site (clobbers rax) */
    x_mov_rr(a, X_RCX, T2_F);
    x_mov_ri(a, X_R8, N->imm);
    x_mov_ri(a, X_R9, N->atom);
    x_call_abs(a, (const void *)t2_get_field_miss);
    x_mov_ri(a, X_RCX, t2_bits(JS_UNINITIALIZED));
    x_cmp_rr(a, X_RAX, X_RCX);
    x_jcc(a, X_CC_E, ex);
    x_mov_ri(a, X_RCX, t2_bits(JS_EXCEPTION));
    x_cmp_rr(a, X_RAX, X_RCX);
    x_jcc(a, X_CC_E, t2_throw_label(G, N->exit));
    x_jmp(a, done);
    for (int k = 0; k < ic->n; k++) {
        x_bind(a, way[k]);
        if (ic->holder[k] == GC_HANDLE_NULL) {
            t2_emit_props(G, X_RDX);
            x_load(a, X_RAX, X_R8, (int32_t)ic->slot[k] * 8);
        } else {
            /* on a prototype (or on none): an exotic receiver looks first,
               and the prototypes must be as they were (else the miss path
               looks again) */
            x_test_mem8_i(a, X_RDX, T2_OBJ_BYTE(t2_obj.exotic_off), t2_obj.exotic);
            x_jcc(a, X_CC_NE, miss);
            t2_emit_epoch_check(G, N->atom, ic->epoch, miss);
            if (ic->slot[k] == JIT_IC_ABSENT) {
                x_mov_ri(a, X_RAX, t2_bits(JS_UNDEFINED));
            } else {
                x_mov_ri(a, X_R9, ic->holder[k]);
                x_shl64_i(a, X_R9, 4);
                x_alu_rr64(a, X_ADD, X_R9, T2_HEAP);
                t2_emit_props(G, X_R9);
                x_load(a, X_RAX, X_R8, (int32_t)ic->slot[k] * 8);
            }
        }
        x_jmp(a, done);
    }
    x_bind(a, done);
    t2_put(G, i, X_RAX);
}

static void t2_emit_put_field(T2Gen *G, int i)
{
    T2Builder *B = G->B;
    T2Node *N = &B->nodes[i];
    const JitIC *ic = &B->ics[N->ic];
    XAsm *a = &G->a;
    if (N->access != T2A_WAYS) {
        int ex = t2_exit_label(G, N->exit);
        t2_get_boxed(G, N->b);
        x_mov_rr(a, X_R11, X_RAX);          /* the value */
        t2_get(G, X_RAX, N->a);
        t2_emit_field_slot(G, N, ex);
        x_test_mem8_i(a, X_RDX, T2_OBJ_BYTE(t2_obj.watched_off), t2_obj.watched);
        x_jcc(a, X_CC_NE, ex);
        x_store(a, X_R8, 0, X_R11);
        t2_emit_card(G, X_R8);
        return;
    }
    int ex = t2_exit_label(G, N->exit), done = x_new_label(a), way[JIT_IC_WAYS], miss = x_new_label(a);
    t2_get_boxed(G, N->b);
    x_mov_rr(a, X_R11, X_RAX);              /* the value */
    t2_get_boxed(G, N->a);
    t2_emit_object(G, miss);
    x_test_mem8_i(a, X_RDX, T2_OBJ_BYTE(t2_obj.watched_off), t2_obj.watched);
    x_jcc(a, X_CC_NE, miss);
    x_load32(a, X_RCX, X_RDX, T2_OBJ(shape_handle));
    for (int k = 0; k < ic->n; k++) {
        way[k] = x_new_label(a);
        x_cmp32_i(a, X_RCX, ic->shape[k]);
        x_jcc(a, X_CC_E, way[k]);
    }
    /* another shape, a primitive or a watched object: the whole put
       (t2_put_field_miss, through the interpreter's cache), setters
       included: 1 done, -1 thrown, 0 for the interpreter (null and
       undefined throw there).  (rax: the object, r11: the value) */
    x_bind(a, miss);
    x_mov_rr(a, X_RDX, X_RAX);
    t2_set_frame_pc(G, N->pc, N->depth);    /* the site (clobbers rax) */
    x_mov_rr(a, X_RCX, T2_F);
    x_mov_ri(a, X_R8, N->imm);
    x_mov_rr(a, X_R9, X_R11);
    x_call_abs(a, (const void *)t2_put_field_miss);
    x_test32(a, X_RAX, X_RAX);
    x_jcc(a, X_CC_E, ex);
    x_jcc(a, 8 /* S */, t2_throw_label(G, N->exit));
    x_jmp(a, done);
    for (int k = 0; k < ic->n; k++) {
        x_bind(a, way[k]);
        if (ic->slot[k] == JIT_IC_ABSENT - 1) {
            /* an add: an ordinary extensible receiver, the prototypes as
               they were (no setter or read-only property appeared) */
            x_test_mem8_i(a, X_RDX, T2_OBJ_BYTE(t2_obj.exotic_off), t2_obj.exotic);
            x_jcc(a, X_CC_NE, miss);
            x_test_mem8_i(a, X_RDX, T2_OBJ_BYTE(t2_obj.extensible_off), t2_obj.extensible);
            x_jcc(a, X_CC_E, miss);
            t2_emit_epoch_check(G, N->atom, ic->epoch, miss);
            x_mov_rr(a, X_RDX, X_RAX);          /* the object */
            x_mov_rr(a, X_RCX, T2_F);
            x_mov_ri(a, X_R8, N->atom);
            x_mov_rr(a, X_R9, X_R11);           /* the value */
            x_call_abs(a, (const void *)t2_add_field);
            x_test32(a, X_RAX, X_RAX);
            x_jcc(a, X_CC_NE, t2_throw_label(G, N->exit));     /* out of memory, thrown */
            x_jmp(a, done);
            continue;
        }
        t2_emit_props(G, X_RDX);
        x_lea(a, X_R8, X_R8, (int32_t)ic->slot[k] * 8);
        x_store(a, X_R8, 0, X_R11);
        t2_emit_card(G, X_R8);
        x_jmp(a, done);
    }
    x_bind(a, done);
}

/* a[b] of a fast array (a[b] = c): r8 the element's address, after the
 * guards. */
static void t2_emit_elem_addr(T2Gen *G, T2Node *N, int ex)
{
    XAsm *a = &G->a;
    t2_get(G, X_RAX, N->a);
    t2_emit_object(G, ex);
    x_load16(a, X_RCX, X_RDX, T2_OBJ(class_id));
    x_cmp32_i(a, X_RCX, t2_class_array);
    x_jcc(a, X_CC_NE, ex);
    x_test_mem8_i(a, X_RDX, T2_OBJ_BYTE(t2_obj.fast_array_off), t2_obj.fast_array);
    x_jcc(a, X_CC_E, ex);
    t2_get(G, X_RCX, N->b);
    x_cmp32_mem(a, X_RCX, X_RDX, T2_OBJ(u.array.count));
    x_jcc(a, X_CC_AE, ex);                  /* unsigned: a negative index too */
    x_byte(a, 0x89); x_byte(a, 0xc9);       /* mov ecx, ecx */
    x_load32(a, X_R8, X_RDX, T2_OBJ(u.array.u.values_handle));
    x_shl64_i(a, X_R8, 4);
    x_alu_rr64(a, X_ADD, X_R8, T2_HEAP);
    x_lea(a, X_R8, X_R8, 2 * GC_HEADER_SIZE);
    x_rex(a, 1, X_R8, X_RCX, X_R8); x_byte(a, 0x8d); x_mem_sib(a, X_R8, X_R8, X_RCX, 8, 0); /* lea r8, [r8+rcx*8] */
}

int t2_logging(void)
{
    static int on = -1;
    if (on < 0) on = getenv("QJS_T2_LOG") != NULL;
    return on;
}

/* QJS_T2_COUNT=1: how often compiled code runs each kind of node and each
 * instruction's helper (reported with QJS_T2_LOG's statistics). */
static int g_t2_count = -1;
uint64_t g_t2_dyn_node[64], g_t2_dyn_helper[256], g_t2_dyn_entries;
uint64_t g_t2_dyn_calls[4];     /* t2_call: T2 code, a C function, the helper, threw */
#define T2_COUNT_FNS 65536
static uint64_t g_t2_fn_entries[T2_COUNT_FNS];  /* by compilation */
static uint32_t g_t2_fn_bytes[T2_COUNT_FNS];
static uint32_t g_t2_n_fns;

static void t2_emit_count(T2Gen *G, uint64_t *counter)
{
    x_mov_ri(&G->a, X_R11, (uint64_t)(uintptr_t)counter);
    x_byte(&G->a, 0x49); x_byte(&G->a, 0xff); x_byte(&G->a, 0x03);     /* inc qword [r11] */
}

static void t2_emit_node(T2Gen *G, int i)
{
    T2Builder *B = G->B;
    T2Node *N = &B->nodes[i];
    XAsm *a = &G->a;
    int base;
    int32_t disp;
    if (g_t2_count > 0 && N->op != T2N_CONST && N->op != T2N_LOAD && N->op != T2N_STORE && N->op < 64) {
        t2_emit_count(G, &g_t2_dyn_node[N->op]);
        if (N->op == T2N_GENERIC) t2_emit_count(G, &g_t2_dyn_helper[N->imm & 255]);
        if (N->op == T2N_CALL) t2_emit_count(G, &g_t2_dyn_helper[N->imm & 255]);
    }
    switch (N->op) {
    case T2N_CONST:
        break;
    case T2N_LOAD:
        if (N->spill < 0 && N->reg < 0) break;   /* never used */
        if (N->home) {
            t2_home_load(G, X_RAX, N->slot);
        } else {
            t2_slot_addr(B, N->slot, &base, &disp);
            x_load(a, X_RAX, base, disp);
        }
        t2_put(G, i, X_RAX);
        break;
    case T2N_STORE:
        if (N->home) {
            /* into the home's representation: the same, int32 to float64,
               or boxed */
            int from = B->nodes[N->a].rep, to = B->crep[N->slot];
            if (from == to) {
                t2_get(G, X_RAX, N->a);
            } else if (from == T2R_I32 && to == T2R_F64) {
                t2_get(G, X_RAX, N->a);
                x_cvtsi2sd32(a, 0, X_RAX);
                x_movq_rx(a, X_RAX, 0);
            } else {
                t2_get_boxed(G, N->a);  /* to == T2R_TAGGED */
            }
            t2_home_store(G, N->slot, X_RAX);
            break;
        }
        t2_get_boxed(G, N->a);
        t2_slot_addr(B, N->slot, &base, &disp);
        x_store(a, base, disp, X_RAX);
        break;
    case T2N_GENERIC: {
        int ok = x_new_label(a);
        t2_set_frame_pc(G, N->pc, N->depth);
        x_mov_rr(a, X_RCX, T2_F);
        x_call_abs(a, (const void *)B->src->helpers[N->imm]);
        x_test32(a, X_RAX, X_RAX);
        x_jcc(a, X_CC_E, ok);
        x_jmp(a, t2_leave_label(G, N->homed_n));   /* exception, done: the helper set F */
        x_bind(a, ok);
        break;
    }
    case T2N_TRUTH: {
        /* an int32, boolean, null or undefined: its low word; an object:
           true (but document.all); else t2_to_bool */
        int not_small = x_new_label(a), slow = x_new_label(a), done = x_new_label(a);
        t2_get_boxed(G, N->a);
        x_mov_rr(a, X_RCX, X_RAX);
        x_shr64_i(a, X_RCX, 32);
        x_cmp32_i(a, X_RCX, (uint32_t)JS_TAG_UNDEFINED);
        x_jcc(a, X_CC_A, not_small);
        x_test32(a, X_RAX, X_RAX);
        x_setcc_eax(a, X_CC_NE);
        x_jmp(a, done);
        x_bind(a, not_small);
        x_cmp32_i(a, X_RCX, (uint32_t)JS_TAG_OBJECT);
        x_jcc(a, X_CC_NE, slow);
        x_byte(a, 0x89); x_byte(a, 0xc2);       /* mov edx, eax */
        x_shl64_i(a, X_RDX, 4);
        x_alu_rr64(a, X_ADD, X_RDX, T2_HEAP);
        x_test_mem8_i(a, X_RDX, T2_OBJ_BYTE(t2_obj.htmldda_off), t2_obj.htmldda);
        x_jcc(a, X_CC_NE, slow);
        x_mov_ri(a, X_RAX, 1);
        x_jmp(a, done);
        x_bind(a, slow);
        x_mov_rr(a, X_RDX, X_RAX);
        x_mov_rr(a, X_RCX, T2_F);
        x_call_abs(a, (const void *)t2_to_bool);
        x_bind(a, done);
        t2_put(G, i, X_RAX);
        break;
    }
    case T2N_BRANCH:
        if (B->nodes[N->a].fused) {
            x_jcc(a, t2_emit_cmp_flags(G, &B->nodes[N->a]), G->block_label[N->t]);
            x_jmp(a, G->block_label[N->e]);
            break;
        }
        t2_get(G, X_RAX, N->a);
        x_test32(a, X_RAX, X_RAX);
        x_jcc(a, X_CC_NE, G->block_label[N->t]);
        x_jmp(a, G->block_label[N->e]);
        break;
    case T2N_JUMP:
        x_jmp(a, G->block_label[N->t]);
        break;
    case T2N_RET: {
        /* the return position's low half against each gosub's next instruction; the last one when none
         * matches (the bytecode's own: a ret only ever gets a gosub's) */
        const T2Source *src_ = B->src;
        int last = -1;
        t2_get_boxed(G, N->a);
        for (uint32_t off = 0; off < src_->len; off += t2_op_info[src_->bc[off]].size) {
            if (src_->bc[off] != OP_gosub) continue;
            uint32_t r = off + t2_op_info[OP_gosub].size;
            if (r >= src_->len || G->block_label[r] < 0) continue;
            if (last >= 0) {
                x_cmp32_i(a, X_RAX, (uint32_t)last);
                x_jcc(a, X_CC_E, G->block_label[last]);
            }
            last = (int)r;
        }
        if (last >= 0) x_jmp(a, G->block_label[last]);
        break;
    }
    case T2N_POLL: {
        int ok = x_new_label(a);
        t2_set_frame_pc(G, N->pc, N->depth);
        x_mov_rr(a, X_RCX, T2_F);
        x_call_abs(a, (const void *)t2_poll);
        x_test32(a, X_RAX, X_RAX);
        x_jcc(a, X_CC_E, ok);
        x_mov_ri(a, X_RAX, JSOP_EXCEPTION);
        x_jmp(a, t2_leave_label(G, N->homed_n));
        x_bind(a, ok);
        break;
    }
    case T2N_RETURN:
        /* (the caller's done path reads neither F->sp nor F->pc) */
        t2_get_boxed(G, N->a);
        x_store(a, T2_F, offsetof(JSInterpFrame, ret_val), X_RAX);
        x_mov_ri(a, X_RAX, JSOP_DONE);
        x_jmp(a, G->epilogue);
        break;
    case T2N_UNBOX_I32:     /* an int32 is its zero-extended bits */
        t2_get(G, X_RAX, N->a);
        x_mov_ri(a, X_RCX, 0xffffffffu);
        x_cmp_rr(a, X_RAX, X_RCX);
        x_jcc(a, X_CC_A, t2_exit_label(G, N->exit));
        t2_put(G, i, X_RAX);
        break;
    case T2N_UNBOX_F64: {
        int is_int = x_new_label(a), done = x_new_label(a);
        t2_get(G, X_RAX, N->a);
        x_mov_rr(a, X_RCX, X_RAX);
        x_shr64_i(a, X_RCX, 32);
        x_test32(a, X_RCX, X_RCX);
        x_jcc(a, X_CC_E, is_int);
        x_alu_ri32(a, 0, X_RCX, (int8_t)-JS_TAG_FIRST);          /* tag - JS_TAG_FIRST */
        x_alu_ri32(a, 7, X_RCX, (int8_t)(JS_TAG_FLOAT64 - JS_TAG_FIRST));
        x_jcc(a, X_CC_B, t2_exit_label(G, N->exit));            /* a tag: not a double */
        x_mov_ri(a, X_RCX, T2_F64_ADDEND);
        x_alu_rr64(a, X_ADD, X_RAX, X_RCX);
        x_jmp(a, done);
        x_bind(a, is_int);
        x_cvtsi2sd32(a, 0, X_RAX);
        x_movq_rx(a, X_RAX, 0);
        x_bind(a, done);
        t2_put(G, i, X_RAX);
        break;
    }
    case T2N_I32_TO_F64:
        t2_get(G, X_RAX, N->a);
        x_cvtsi2sd32(a, 0, X_RAX);
        x_movq_rx(a, X_RAX, 0);
        t2_put(G, i, X_RAX);
        break;
    case T2N_I32_ADD:
    case T2N_I32_SUB:
        t2_get(G, X_RAX, N->a);
        t2_get(G, X_RCX, N->b);
        x_alu_rr32(a, N->op == T2N_I32_ADD ? X_ADD : X_SUB, X_RAX, X_RCX);
        x_jcc(a, X_CC_O, t2_exit_label(G, N->exit));
        t2_put(G, i, X_RAX);
        break;
    case T2N_I32_MUL: {
        int ok = x_new_label(a);
        t2_get(G, X_RAX, N->a);
        t2_get(G, X_RCX, N->b);
        x_mov_rr(a, X_RDX, X_RAX);
        x_imul32(a, X_RAX, X_RCX);
        x_jcc(a, X_CC_O, t2_exit_label(G, N->exit));
        x_test32(a, X_RAX, X_RAX);
        x_jcc(a, X_CC_NE, ok);
        x_alu_rr32(a, X_OR, X_RDX, X_RCX);      /* 0 from a negative operand: -0 */
        x_jcc(a, 8 /* S */, t2_exit_label(G, N->exit));
        x_bind(a, ok);
        t2_put(G, i, X_RAX);
        break;
    }
    case T2N_I32_AND:
    case T2N_I32_OR:
    case T2N_I32_XOR:
        t2_get(G, X_RAX, N->a);
        t2_get(G, X_RCX, N->b);
        x_alu_rr32(a, N->op == T2N_I32_AND ? X_AND : N->op == T2N_I32_OR ? X_OR : X_XOR, X_RAX, X_RCX);
        x_byte(a, 0x89); x_byte(a, 0xc0);       /* mov eax, eax */
        t2_put(G, i, X_RAX);
        break;
    case T2N_I32_SHL:
    case T2N_I32_SAR:
    case T2N_I32_SHR:
        t2_get(G, X_RAX, N->a);
        t2_get(G, X_RCX, N->b);
        x_shift_cl32(a, N->op == T2N_I32_SHL ? 4 : N->op == T2N_I32_SAR ? 7 : 5, X_RAX);
        if (N->op == T2N_I32_SHR) {
            x_test32(a, X_RAX, X_RAX);
            x_jcc(a, 8 /* S */, t2_exit_label(G, N->exit));   /* above INT32_MAX */
        }
        t2_put(G, i, X_RAX);
        break;
    case T2N_I32_NEG:
        t2_get(G, X_RAX, N->a);
        x_test32_i(a, X_RAX, 0x7fffffffu);      /* 0 (-0) or INT32_MIN */
        x_jcc(a, X_CC_E, t2_exit_label(G, N->exit));
        x_neg32(a, X_RAX);
        x_byte(a, 0x89); x_byte(a, 0xc0);       /* mov eax, eax */
        t2_put(G, i, X_RAX);
        break;
    case T2N_I32_CMP:
        if (N->fused) break;    /* its branch compares */
        t2_emit_cmp(G, N, 0);
        t2_put(G, i, X_RAX);
        break;
    case T2N_F64_ADD:
    case T2N_F64_SUB:
    case T2N_F64_MUL:
    case T2N_F64_DIV: {
        static const uint8_t ops[] = { X_ADDSD, X_SUBSD, X_MULSD, X_DIVSD };
        t2_get(G, X_RAX, N->a);
        x_movq_xr(a, 0, X_RAX);
        t2_get(G, X_RAX, N->b);
        x_movq_xr(a, 1, X_RAX);
        x_sse_sd(a, ops[N->op - T2N_F64_ADD], 0, 1);
        x_movq_rx(a, X_RAX, 0);
        t2_put(G, i, X_RAX);
        break;
    }
    case T2N_F64_NEG:
        t2_get(G, X_RAX, N->a);
        x_bt64_i(a, 7, X_RAX, 63);              /* btc: flip the sign */
        t2_put(G, i, X_RAX);
        break;
    case T2N_F64_CMP:
        if (N->fused) break;
        t2_emit_cmp(G, N, 1);
        t2_put(G, i, X_RAX);
        break;
    case T2N_GET_FIELD:
        t2_emit_get_field(G, i);
        break;
    case T2N_PUT_FIELD:
        t2_emit_put_field(G, i);
        break;
    case T2N_GET_ELEM:
        t2_emit_elem_addr(G, N, t2_exit_label(G, N->exit));
        x_load(a, X_RAX, X_R8, 0);
        t2_put(G, i, X_RAX);
        break;
    case T2N_PUT_ELEM:
        t2_get_boxed(G, N->c);
        x_mov_rr(a, X_R11, X_RAX);
        t2_emit_elem_addr(G, N, t2_exit_label(G, N->exit));
        x_store(a, X_R8, 0, X_R11);
        t2_emit_card(G, X_R8);
        break;
    case T2N_CALL: {
        /* direct (t2_call), else the helper; F->sp past the arguments */
        int ok = x_new_label(a), helper = x_new_label(a);
        int op = (int)N->imm, tail = op == OP_tail_call || op == OP_tail_call_method;
        t2_set_frame_at(G, N->pc, N->depth, 3);     /* pc past the operands */
        x_mov_rr(a, X_RCX, T2_F);
        x_mov_ri(a, X_RDX, (uint32_t)N->argc);
        x_mov_ri(a, X_R8, (uint32_t)N->kind);
        x_call_abs(a, (const void *)t2_call);
        x_cmp32_i(a, X_RAX, 0xffffffffu);
        x_jcc(a, X_CC_E, helper);
        x_test32(a, X_RAX, X_RAX);
        x_jcc(a, X_CC_E, ok);
        x_jmp(a, t2_leave_label(G, N->homed_n));    /* JSOP_EXCEPTION */
        x_bind(a, helper);
        t2_set_frame_pc(G, N->pc, N->depth);
        x_mov_rr(a, X_RCX, T2_F);
        x_call_abs(a, (const void *)B->src->helpers[op]);
        x_test32(a, X_RAX, X_RAX);
        x_jcc(a, X_CC_E, ok);
        x_jmp(a, t2_leave_label(G, N->homed_n));    /* exception, or a tail call done */
        x_bind(a, ok);
        if (tail) {
            /* the result, pushed on the stack: return it */
            x_load(a, X_RAX, T2_F, offsetof(JSInterpFrame, sp));
            x_load(a, X_RCX, X_RAX, -8);
            x_store(a, T2_F, offsetof(JSInterpFrame, ret_val), X_RCX);
            x_alu_ri(a, 5, X_RAX, 8);
            x_store(a, T2_F, offsetof(JSInterpFrame, sp), X_RAX);
            x_mov_ri(a, X_RAX, JSOP_DONE);
            x_jmp(a, G->epilogue);
        }
        break;
    }
    case T2N_VAR_GET: {
        /* a detached variable (its function returned: a closure's usual case) read here, from the var ref's
         * own value; the rest by t2_var_get.  QJS_T2_VAR_INLINE=0: always t2_var_get */
        static int vin = -1;
        int slow = x_new_label(a), done = x_new_label(a);
        if (vin < 0) { const char *e = getenv("QJS_T2_VAR_INLINE"); vin = !(e && e[0] == '0'); }
        if (vin) {
            x_load(a, X_RAX, T2_F, offsetof(JSInterpFrame, var_refs));
            x_load32(a, X_RAX, X_RAX, (int32_t)(N->imm * sizeof(GCHandle)));
            x_test32(a, X_RAX, X_RAX);
            x_jcc(a, X_CC_E, slow);
            x_shl64_i(a, X_RAX, 4);
            x_alu_rr64(a, X_ADD, X_RAX, T2_HEAP);
            x_test_mem8_i(a, X_RAX, (int32_t)(2 * GC_HEADER_SIZE + offsetof(JSVarRef, is_detached)), 0xff);
            x_jcc(a, X_CC_E, slow);
            x_load(a, X_RAX, X_RAX, (int32_t)(2 * GC_HEADER_SIZE + offsetof(JSVarRef, frame_ref.value)));
            x_mov_ri(a, X_RCX, t2_bits(JS_UNINITIALIZED));
            x_cmp_rr(a, X_RAX, X_RCX);
            x_jcc(a, X_CC_NE, done);
        }
        x_bind(a, slow);
        x_mov_rr(a, X_RCX, T2_F);
        x_mov_ri(a, X_RDX, N->imm);
        x_mov_ri(a, X_R8, (uint32_t)N->kind);
        x_call_abs(a, (const void *)t2_var_get);
        x_bind(a, done);
        x_mov_ri(a, X_RCX, t2_bits(JS_UNINITIALIZED));
        x_cmp_rr(a, X_RAX, X_RCX);
        x_jcc(a, X_CC_E, t2_exit_label(G, N->exit));
        t2_put(G, i, X_RAX);
        break;
    }
    case T2N_VAR_PUT:
        t2_get_boxed(G, N->a);
        x_mov_rr(a, X_R9, X_RAX);
        x_mov_rr(a, X_RCX, T2_F);
        x_mov_ri(a, X_RDX, N->imm);
        x_mov_ri(a, X_R8, (uint32_t)N->kind);
        x_call_abs(a, (const void *)t2_var_put);
        x_test32(a, X_RAX, X_RAX);
        x_jcc(a, X_CC_NE, t2_exit_label(G, N->exit));
        break;
    case T2N_THIS:
        if (B->src->strict) {
            x_load(a, X_RAX, T2_F, offsetof(JSInterpFrame, this_obj));
        } else {
            x_mov_rr(a, X_RCX, T2_F);
            x_call_abs(a, (const void *)t2_this);
        }
        t2_put(G, i, X_RAX);
        break;
    case T2N_CHECK_INIT:
        t2_get(G, X_RAX, N->a);
        x_shr64_i(a, X_RAX, 32);
        x_cmp32_i(a, X_RAX, JS_TAG_UNINITIALIZED);
        x_jcc(a, X_CC_E, t2_exit_label(G, N->exit));
        break;
    case T2N_TAGGED_EQ:
        t2_get_boxed(G, N->b);
        x_mov_rr(a, X_R11, X_RAX);
        t2_get_boxed(G, N->a);
        x_mov_rr(a, X_RCX, X_RAX);
        x_mov_rr(a, X_RDX, X_R11);
        x_mov_ri(a, X_R8, N->imm);
        x_call_abs(a, (const void *)t2_eq);
        x_cmp32_i(a, X_RAX, 0xffffffffu);
        x_jcc(a, X_CC_E, t2_exit_label(G, N->exit));
        if (N->cc == T2C_NE)
            x_alu_ri32(a, 6, X_RAX, 1);             /* xor eax, 1 */
        x_byte(a, 0x89); x_byte(a, 0xc0);           /* mov eax, eax */
        t2_put(G, i, X_RAX);
        break;
    case T2N_STRICT_EQ:
        t2_get_boxed(G, N->b);
        x_mov_rr(a, X_R11, X_RAX);
        t2_get_boxed(G, N->a);
        if (N->imm) {
            x_cmp_rr(a, X_RAX, X_R11);
            x_setcc_eax(a, N->cc == T2C_NE ? X_CC_NE : X_CC_E);
        } else {
            x_mov_rr(a, X_RDX, X_RAX);
            x_mov_rr(a, X_R8, X_R11);
            x_mov_rr(a, X_RCX, T2_F);
            x_call_abs(a, (const void *)t2_strict_eq);
            if (N->cc == T2C_NE)
                x_alu_ri32(a, 6, X_RAX, 1);         /* xor eax, 1 */
        }
        x_byte(a, 0x89); x_byte(a, 0xc0);           /* mov eax, eax */
        t2_put(G, i, X_RAX);
        break;
    case T2N_CCALL:
        t2_set_frame_pc(G, N->pc, N->depth);    /* clobbers rax */
        if (N->c >= 0) { t2_get_boxed(G, N->c); x_mov_rr(a, X_R10, X_RAX); }
        if (N->b >= 0) { t2_get_boxed(G, N->b); x_mov_rr(a, X_R11, X_RAX); }
        if (N->a >= 0) { t2_get_boxed(G, N->a); x_mov_rr(a, X_RDX, X_RAX); }
        if (N->b >= 0) x_mov_rr(a, X_R8, X_R11);
        if (N->c >= 0) x_mov_rr(a, X_R9, X_R10);
        x_mov_rr(a, X_RCX, T2_F);
        x_call_abs(a, (const void *)(uintptr_t)N->imm);
        x_mov_ri(a, X_RCX, t2_bits(JS_EXCEPTION));
        x_cmp_rr(a, X_RAX, X_RCX);
        x_jcc(a, X_CC_E, t2_throw_label(G, N->exit));
        t2_put(G, i, X_RAX);
        break;
    case T2N_TYPEOF:
        t2_get_boxed(G, N->a);
        x_mov_rr(a, X_RDX, X_RAX);
        x_mov_rr(a, X_RCX, T2_F);
        x_call_abs(a, (const void *)t2_typeof);
        t2_put(G, i, X_RAX);
        break;
    case T2N_BOOL_NOT:
        t2_get(G, X_RAX, N->a);
        x_alu_ri32(a, 6, X_RAX, 1);             /* xor eax, 1 */
        x_byte(a, 0x89); x_byte(a, 0xc0);       /* mov eax, eax */
        t2_put(G, i, X_RAX);
        break;
    case T2N_GUARD_IS:
        t2_get_boxed(G, N->a);
        x_mov_ri(a, X_RCX, N->imm);
        x_cmp_rr(a, X_RAX, X_RCX);
        x_jcc(a, X_CC_NE, t2_exit_label(G, N->exit));
        break;
    case T2N_PCALL:
        if (N->b >= 0) { t2_get_boxed(G, N->b); x_mov_rr(a, X_R11, X_RAX); }
        t2_get_boxed(G, N->a);
        x_mov_rr(a, X_RDX, X_RAX);
        if (N->b >= 0) x_mov_rr(a, X_R8, X_R11);
        x_mov_rr(a, X_RCX, T2_F);
        x_call_abs(a, (const void *)(uintptr_t)N->imm);
        x_mov_ri(a, X_RCX, t2_bits(JS_UNINITIALIZED));
        x_cmp_rr(a, X_RAX, X_RCX);
        x_jcc(a, X_CC_E, t2_exit_label(G, N->exit));
        t2_put(G, i, X_RAX);
        break;
    case T2N_SELECT:
        if (N->rep == T2R_BOOL) t2_get(G, X_RAX, N->c); else t2_get_boxed(G, N->c);
        x_mov_rr(a, X_R11, X_RAX);
        if (N->rep == T2R_BOOL) t2_get(G, X_RAX, N->b); else t2_get_boxed(G, N->b);
        t2_get(G, X_RCX, N->a);
        x_test32(a, X_RCX, X_RCX);
        x_byte(a, 0x49); x_byte(a, 0x0f); x_byte(a, 0x44); x_byte(a, 0xc3);    /* cmove rax, r11 */
        t2_put(G, i, X_RAX);
        break;
    }
}

/* The callee-saved registers the code uses, as a mask by register number
 * (conservative: decided before it is emitted). */
static unsigned t2_regs_used(T2Gen *G)
{
    T2Builder *B = G->B;
    const T2Source *src = B->src;
    int na = src->arg_count, nl = src->var_count, leaves = B->n_exits > 0;
    unsigned m = 1u << T2_F;
#define T2_SLOT_REG(s) ((s) < na ? T2_ARGS : (s) < na + nl ? T2_VARS : T2_STKR)
    for (int i = 0; i < B->n_nodes; i++) {
        T2Node *N = &B->nodes[i];
        switch (N->op) {
        case T2N_LOAD:
        case T2N_STORE:
            if (!N->home) m |= 1u << T2_SLOT_REG(N->slot);
            break;
        case T2N_GENERIC:
        case T2N_CALL:
        case T2N_POLL:
            m |= 1u << T2_STKR;
            leaves = 1;
            break;
        case T2N_CCALL:
            m |= 1u << T2_STKR;
            break;
        case T2N_PUT_FIELD:
            m |= 1u << T2_STKR | 1u << T2_HEAP;
            break;
        case T2N_GET_FIELD:
        case T2N_GET_ELEM:
        case T2N_PUT_ELEM:
        case T2N_TRUTH:
        case T2N_VAR_GET:
            m |= 1u << T2_HEAP;
            break;
        default:
            break;
        }
        if (N->reg >= 0) m |= 1u << N->reg;
    }
    if (B->n_exits) m |= 1u << T2_STKR;
    for (int x = 0; x < B->n_exits; x++)
        for (int k = 0; k < 2; k++)
            if (B->exits[x].opnd[k] >= 0) m |= 1u << T2_SLOT_REG(B->exits[x].opnd[k]);
    for (int k = 0; k < B->n_entries; k++)
        m |= 1u << T2_SLOT_REG(B->entries[k].slot);
    for (int k = 0; k < B->n_slots; k++) {
        if (G->home_reg[k] >= 0) m |= 1u << G->home_reg[k];
        /* a home is stored to its frame cell on the way out */
        if (leaves && B->carried && B->carried[k]) m |= 1u << T2_SLOT_REG(k);
    }
#undef T2_SLOT_REG
    return m;
}

/* The exits, out of line: store the slots the graph held, boxed, set
 * F->sp and F->pc to the instruction's start, tell t2_deopt what failed,
 * and continue in the interpreter. */
/* Compact exits.  An exit's code was its own: each value of its frame
 * state boxed and stored, then the frame's pc and sp set and t2_deopt
 * called, ~200 bytes an exit and 60% of all T2 code (13 MB for Gemini's
 * chat switch, more than the caches hold: the calls and loads of the code
 * around it missed).  Now an exit is a descriptor (where each value is:
 * a register, the native frame, a constant) and `mov rdx, desc; jmp stub`;
 * the function's one stub saves every register in its frame and calls
 * t2_exit_run, which does the same work from the descriptor.
 * QJS_T2_COMPACT_EXITS=0: the per-exit code. */
enum { T2L_CONST, T2L_REG, T2L_MEM };
typedef struct T2ExitLoc {
    int32_t slot;
    uint8_t kind, rep, reg;
    int32_t disp;           /* T2L_MEM: [rsp + disp] */
    uint64_t imm;           /* T2L_CONST: the tagged value's bits */
} T2ExitLoc;
typedef struct T2ExitDesc {
    const uint8_t *pc;
    uint8_t *state;
    int32_t depth, opnd[2];
    int32_t arg_count, var_count;
    uint32_t n;
    uint8_t is_throw;
    T2ExitLoc loc[];
} T2ExitDesc;

static int g_t2_compact = -1;
static int t2_compact_exits(void)
{
    if (g_t2_compact < 0) {
        const char *e = getenv("QJS_T2_COMPACT_EXITS");
        g_t2_compact = !(e && e[0] == '0');
    }
    return g_t2_compact;
}

/* A constant node's value, tagged (as t2_get_boxed makes it). */
static uint64_t t2_const_bits(const T2Node *N)
{
    GCValue v;
    if (N->rep == T2R_I32) v = JS_MKVAL(JS_TAG_INT, (int32_t)(uint32_t)N->imm);
    else if (N->rep == T2R_BOOL) v = JS_MKVAL(JS_TAG_BOOL, N->imm != 0);
    else if (N->rep == T2R_F64) { double d; memcpy(&d, &N->imm, 8); v = GC_NewFloat64(d); }
    else memcpy(&v, &N->imm, 8);
    return t2_bits(v);
}

/* Raw bits in representation rep, tagged as t2_box_rax makes them. */
static uint64_t t2_exit_box(uint64_t bits, int rep)
{
    switch (rep) {
    case T2R_I32:
        return (uint32_t)bits;
    case T2R_BOOL:
        return (uint32_t)bits | ((uint64_t)(uint32_t)JS_TAG_BOOL << 32);
    case T2R_F64: {
        double d;
        int32_t ci;
        memcpy(&d, &bits, 8);
        ci = d >= -2147483648.0 && d < 2147483648.0 ? (int32_t)d : INT32_MIN;
        if ((double)ci == d && (ci != 0 || !(bits >> 63)))
            return (uint32_t)ci;
        if ((bits & ~(1ull << 63)) > 0x7ff0000000000000ull)
            bits = 0x7ff8000000000000ull;
        return bits - T2_F64_ADDEND;
    }
    default:
        return bits;
    }
}

static GCValue *t2_exit_cell(JSInterpFrame *F, const T2ExitDesc *d, int slot)
{
    if (slot < d->arg_count) return &F->arg_buf[slot];
    if (slot < d->arg_count + d->var_count) return &F->var_buf[slot - d->arg_count];
    return &F->stack_buf[slot - d->arg_count - d->var_count];
}

/* The shared exit: regs[r] is register r as the exit found it, rsp the
 * function's. */
int t2_exit_run(JSInterpFrame *F, const T2ExitDesc *d, const uint64_t *regs, const uint8_t *rsp)
{
    for (uint32_t k = 0; k < d->n; k++) {
        const T2ExitLoc *L = &d->loc[k];
        uint64_t bits;
        if (L->kind == T2L_CONST) bits = L->imm;
        else if (L->kind == T2L_REG) bits = regs[L->reg];
        else memcpy(&bits, rsp + L->disp, 8);
        bits = t2_exit_box(bits, L->rep);
        memcpy(t2_exit_cell(F, d, L->slot), &bits, 8);
    }
    F->sp = F->stack_buf + d->depth;
    F->pc = (void *)d->pc;
    if (d->is_throw)
        return JSOP_EXCEPTION;
    t2_deopt(F, d->state, d->opnd[0] >= 0 ? t2_exit_cell(F, d, d->opnd[0]) : NULL,
             d->opnd[1] >= 0 ? t2_exit_cell(F, d, d->opnd[1]) : NULL);
    return JSOP_NEXT;
}

static T2ExitDesc *t2_exit_desc(T2Gen *G, const T2Exit *E, int is_throw)
{
    T2Builder *B = G->B;
    uint32_t n = (uint32_t)(E->homed_n > 0 ? E->homed_n : 0) + (uint32_t)E->n;
    T2ExitDesc *d = calloc(1, sizeof(T2ExitDesc) + n * sizeof(T2ExitLoc));
    T2ExitLoc *L;
    if (!d) return NULL;
    d->pc = B->src->bc + E->pc + (is_throw ? 1 : 0);
    d->state = E->state;
    d->depth = E->depth;
    d->opnd[0] = E->opnd[0];
    d->opnd[1] = E->opnd[1];
    d->arg_count = B->src->arg_count;
    d->var_count = B->src->var_count;
    d->n = n;
    d->is_throw = (uint8_t)is_throw;
    L = d->loc;
    for (int k = 0; k < E->homed_n; k++, L++) {     /* the homes first (t2_emit_flush) */
        int s = B->homed[k];
        L->slot = s;
        L->rep = B->crep[s];
        if (G->home_reg[s] >= 0) { L->kind = T2L_REG; L->reg = (uint8_t)G->home_reg[s]; }
        else { L->kind = T2L_MEM; L->disp = t2_home_disp(G, s); }
    }
    for (int k = 0; k < E->n; k++, L++) {           /* then the entries, which supersede them */
        const T2Entry *en = &B->entries[E->first + k];
        const T2Node *N = &B->nodes[en->node];
        L->slot = en->slot;
        if (N->op == T2N_CONST) { L->kind = T2L_CONST; L->rep = T2R_TAGGED; L->imm = t2_const_bits(N); }
        else if (N->reg >= 0) { L->kind = T2L_REG; L->reg = (uint8_t)N->reg; L->rep = N->rep; }
        else { L->kind = T2L_MEM; L->disp = 32 + N->spill * 8; L->rep = N->rep; }
    }
    return d;
}

/* `mov rdx, d; jmp stub` */
static void t2_emit_compact_exit(T2Gen *G, const T2ExitDesc *d)
{
    XAsm *a = &G->a;
    if (G->exit_stub < 0) G->exit_stub = x_new_label(a);
    x_mov_ri(a, X_RDX, (uint64_t)(uintptr_t)d);
    x_jmp(a, G->exit_stub);
}

static void t2_emit_exits(T2Gen *G)
{
    T2Builder *B = G->B;
    XAsm *a = &G->a;
    for (int x = 0; x < B->n_exits; x++) {
        T2Exit *E = &B->exits[x];
        int base;
        int32_t disp;
        if (t2_compact_exits()) {
            T2ExitDesc *dt = E->throw_label >= 0 ? t2_exit_desc(G, E, 1) : NULL;
            T2ExitDesc *dn = E->label >= 0 ? t2_exit_desc(G, E, 0) : NULL;
            if ((E->throw_label < 0 || dt) && (E->label < 0 || dn)) {
                if (dt) { x_bind(a, E->throw_label); t2_emit_compact_exit(G, dt); }
                if (dn) { x_bind(a, E->label); t2_emit_compact_exit(G, dn); }
                continue;
            }
            free(dt);
            free(dn);
        }
        if (E->throw_label >= 0) {
            x_bind(a, E->throw_label);
            t2_emit_flush(G, E->homed_n);
            for (int k = 0; k < E->n; k++) {
                T2Entry *en = &B->entries[E->first + k];
                t2_get_boxed(G, en->node);
                t2_slot_addr(B, en->slot, &base, &disp);
                x_store(a, base, disp, X_RAX);
            }
            t2_set_frame_at(G, E->pc, E->depth, 1);
            x_mov_ri(a, X_RAX, JSOP_EXCEPTION);
            x_jmp(a, G->epilogue);
        }
        if (E->label < 0) continue;     /* no guard uses it */
        x_bind(a, E->label);
        t2_emit_flush(G, E->homed_n);   /* the entries below supersede some */
        for (int k = 0; k < E->n; k++) {
            T2Entry *en = &B->entries[E->first + k];
            t2_get_boxed(G, en->node);
            t2_slot_addr(B, en->slot, &base, &disp);
            x_store(a, base, disp, X_RAX);
        }
        t2_set_frame_at(G, E->pc, E->depth, 0);
        x_mov_rr(a, X_RCX, T2_F);
        x_mov_ri(a, X_RDX, (uint64_t)(uintptr_t)E->state);
        if (E->opnd[0] >= 0) { t2_slot_addr(B, E->opnd[0], &base, &disp); x_lea(a, X_R8, base, disp); }
        else x_mov_ri(a, X_R8, 0);
        if (E->opnd[1] >= 0) { t2_slot_addr(B, E->opnd[1], &base, &disp); x_lea(a, X_R9, base, disp); }
        else x_mov_ri(a, X_R9, 0);
        x_call_abs(a, (const void *)t2_deopt);
        x_mov_ri(a, X_RAX, JSOP_NEXT);
        x_jmp(a, G->epilogue);
    }
    /* the flush stubs: eax kept in r10 */
    for (int k = 1; k <= B->n_carried; k++) {
        if (G->flush_label[k] < 0) continue;
        x_bind(a, G->flush_label[k]);
        x_mov_rr(a, X_R10, X_RAX);
        t2_emit_flush(G, k);
        x_mov_rr(a, X_RAX, X_R10);
        x_jmp(a, G->epilogue);
    }
    /* the shared exit (rdx: the descriptor): every register to the save
     * area, then t2_exit_run(F, d, regs, rsp), whose result is the code's */
    if (G->exit_stub >= 0) {
        x_bind(a, G->exit_stub);
        for (int r = 0; r < 16; r++)
            if (r != X_RSP) x_store(a, X_RSP, G->save_disp + 8 * r, r);
        x_mov_rr(a, X_RCX, T2_F);
        x_lea(a, X_R8, X_RSP, G->save_disp);
        x_mov_rr(a, X_R9, X_RSP);
        x_call_abs(a, (const void *)t2_exit_run);
        x_jmp(a, G->epilogue);
    }
}

/* UNWIND_INFO for the prologue: the pushes, then sub rsp. */
static uint32_t t2_unwind_info(T2Gen *G, uint8_t *out)
{
    uint8_t codes[2 * (T2_N_SAVED + 2)];
    int nc = 0;
    /* Codes in reverse order of the prologue. */
    if (G->frame <= 128) {
        codes[nc++] = G->prolog_at[G->n_saved];
        codes[nc++] = (uint8_t)(2 | (((G->frame - 8) / 8) << 4));     /* UWOP_ALLOC_SMALL */
    } else {
        /* UWOP_ALLOC_LARGE, size/8 in the next slot */
        codes[nc++] = G->prolog_at[G->n_saved];
        codes[nc++] = 1;
        codes[nc++] = (uint8_t)((G->frame / 8) & 0xff);
        codes[nc++] = (uint8_t)((G->frame / 8) >> 8);
    }
    for (int k = G->n_saved - 1; k >= 0; k--) {
        codes[nc++] = G->prolog_at[k];
        codes[nc++] = (uint8_t)(0 | ((G->saved[k] & 15) << 4));      /* UWOP_PUSH_NONVOL */
    }
    int slots = nc / 2;
    out[0] = 1;                         /* version 1, no flags */
    out[1] = (uint8_t)G->prolog_len;
    out[2] = (uint8_t)slots;
    out[3] = 0;                         /* no frame register */
    memcpy(out + 4, codes, nc);
    uint32_t size = 4 + 2 * (uint32_t)((slots + 1) & ~1);
    if (size > 4 + (uint32_t)nc) memset(out + 4 + nc, 0, size - 4 - nc);
    return size;
}

static struct {
    uint64_t compiled, failed, bytes;
    uint64_t inline_get, inline_put, inline_elem, inline_var, generic;     /* sites, in compiled code */
    uint64_t checked, known;    /* property sites testing one shape, and none */
} g_t2;

static void t2_free_builder(T2Builder *B, T2Gen *G)
{
    x_free(&G->a);
    free(B->nodes);
    free(B->exits);
    free(B->entries);
    free(B->ics);
    free(B->carried);
    free(B->crep);
    free(B->crep_seen);
    free(B->home_of);
    free(B->is_homed);
    free(B->homed);
    free(B->observable);
    free(G->flush_label);
    free(G->home_reg);
    free(B->slots);
    free(B->shape.depth);
    free(B->shape.block_start);
    free(G->block_label);
}

T2Code *t2_compile(const T2Source *src)
{
    T2Builder B = { 0 };
    T2Gen G = { 0 };
    T2Code *tc = NULL;
    uint32_t n_spills = 0;
    int *block_first = NULL;
    /* (debug, QJS_T2_BISECT=lo-hi: only the compilations numbered lo..hi-1 made; the rest refused) */
    {
        static long bis_lo = -2, bis_hi;
        static long bis_n;
        if (bis_lo == -2) {
            const char *e = getenv("QJS_T2_BISECT");
            bis_lo = -1;
            if (e) { char *end; bis_lo = strtol(e, &end, 10); bis_hi = *end == '-' ? strtol(end + 1, NULL, 10) : bis_lo + 1; }
        }
        if (bis_lo >= 0) {
            long k = bis_n++;
            if (k < bis_lo || k >= bis_hi) return NULL;
            if (getenv("QJS_T2_BISECT_LOG")) fprintf(stderr, "[t2-bisect] #%ld %s\n", k, src->name ? src->name : "?");
        }
    }
    t2_obj_layout();
    if (g_t2_count < 0) g_t2_count = getenv("QJS_T2_COUNT") != NULL;
    B.src = src;
    B.why_op = -1;
    G.B = &B;
    B.n_slots = src->arg_count + src->var_count + src->stack_size + 1;
    B.slots = calloc(B.n_slots, sizeof(T2Slot));
    G.block_label = malloc(sizeof(int) * (src->len + 1));
    if (!B.slots || !G.block_label || !t2_shape(src, &B.shape)) {
        B.why = "its stack depths";
        goto fail;
    }

    if (!t2_choose_carried(&B) || !t2_choose_observable(&B)) goto fail;
    {   /* QJS_T2_DUMP=<name>: the function's instructions (position, opcode, stack depth, block start) */
        const char *dn = getenv("QJS_T2_DUMP");
        if (dn && src->name && !strncmp(dn, src->name, strlen(dn)))
            for (uint32_t p = 0; p < src->len; p += t2_op_info[src->bc[p]].size ? t2_op_info[src->bc[p]].size : 1)
                fprintf(stderr, "[t2dump] %4u op %3d depth %2d%s\n", p, src->bc[p], B.shape.depth[p],
                        B.shape.block_start[p] ? " block" : "");
    }

    /* Build: blocks in bytecode order, each a run of nodes.  Again while a
     * carried slot's representation widens (int32, float64, tagged): the
     * stores to its home decide it. */
    block_first = malloc(sizeof(int) * (src->len + 1));
    if (!block_first) goto fail;
    for (int iter = 0;; iter++) {
        B.n_nodes = B.n_exits = B.n_entries = B.n_ics = B.n_homed = 0;
        if (B.carried) {
            memset(B.is_homed, 0, B.n_slots);
            memset(B.crep_seen, T2R_NONE, B.n_slots);
        }
        for (uint32_t p = 0; p <= src->len; p++) {
            block_first[p] = -1;
            G.block_label[p] = -1;
        }
        for (uint32_t p = 0; p < src->len; p++) {
            if (!B.shape.block_start[p] || B.shape.depth[p] < 0) continue;
            block_first[p] = B.n_nodes;
            if (!t2_build_block(&B, p)) goto fail;
        }
        if (!B.carried) break;
        int changed = 0;
        for (int k = 0; k < B.n_slots; k++) {
            if (!B.carried[k]) continue;
            int w = iter >= 4 ? T2R_TAGGED : t2_rep_meet(B.crep[k], B.crep_seen[k]);
            if (w != B.crep[k]) { B.crep[k] = (uint8_t)w; changed = 1; }
        }
        if (!changed) break;
    }
    /* An exit stores values computed before its guard, never after. */
    for (int i = 0; i < B.n_nodes; i++) {
        if (B.nodes[i].exit < 0) continue;
        T2Exit *x = &B.exits[B.nodes[i].exit];
        for (int k = 0; k < x->n; k++)
            if (B.entries[x->first + k].node >= i) { B.why = "an exit reads a later value (a T2 bug)"; goto fail; }
    }
    /* Registers: the two most used carried slots get rsi and rdi as homes;
     * the rest of rsi, rdi, rbp hold values (QJS_T2_NO_REGS=1: none). */
    G.home_reg = malloc(B.n_slots);
    if (!G.home_reg) goto fail;
    memset(G.home_reg, -1, B.n_slots);
    int pool[3], n_pool = 0;
    static int no_regs = -1;
    if (no_regs < 0) no_regs = getenv("QJS_T2_NO_REGS") != NULL;
    if (!no_regs) {
        static const int regs[3] = { X_RSI, X_RDI, X_RBP };
        int n_home_regs = 0;
        if (B.carried) {
            int *uses = calloc(B.n_slots, sizeof(int));
            if (!uses) goto fail;
            for (int i = 0; i < B.n_nodes; i++)
                if ((B.nodes[i].op == T2N_LOAD || B.nodes[i].op == T2N_STORE) && B.nodes[i].home)
                    uses[B.nodes[i].slot]++;
            for (; n_home_regs < 2; n_home_regs++) {
                int best = -1;
                for (int k = 0; k < B.n_slots; k++)
                    if (B.carried[k] && G.home_reg[k] < 0 && uses[k] > 0 && (best < 0 || uses[k] > uses[best]))
                        best = k;
                if (best < 0) break;
                G.home_reg[best] = (int8_t)regs[n_home_regs];
            }
            free(uses);
        }
        for (int k = n_home_regs; k < 3; k++) pool[n_pool++] = regs[k];
    }
    t2_fuse_branches(&B);
    if (!t2_assign_spills(&B, &n_spills, pool, n_pool)) goto fail;

    /* The callee-saved registers it uses: rbx (F) always; r12, r13, r14
     * and r15 (arg_buf, var_buf, stack_buf, the heap's base) when its code
     * reads them; rsi, rdi, rbp when they hold values. */
    {
        unsigned m = t2_regs_used(&G);
        G.n_saved = 0;
        for (int k = 0; k < T2_N_SAVED; k++)
            if (m & (1u << t2_saved[k])) G.saved[G.n_saved++] = t2_saved[k];
    }
    /* Frame: 32 bytes of shadow space, the spills and the homes, sized so
     * calls see a 16-byte aligned rsp: the return address and n pushes
     * leave rsp at 8 - 8n mod 16. */
    G.n_spills = n_spills;
    G.save_disp = (int32_t)(32 + (n_spills + (uint32_t)B.n_carried) * 8);
    G.exit_stub = -1;
    G.frame = (((uint32_t)G.save_disp + (t2_compact_exits() ? 16 * 8 : 0) + 15) & ~15u) + (G.n_saved % 2 ? 0 : 8);
    if (G.frame > T2_MAX_FRAME) { B.why = "too many values"; goto fail; }
    G.flush_label = malloc(sizeof(int) * (B.n_carried + 1));
    if (!G.flush_label) goto fail;
    for (int k = 0; k <= B.n_carried; k++) G.flush_label[k] = -1;

    XAsm *a = &G.a;
    G.epilogue = x_new_label(a);
    for (uint32_t p = 0; p < src->len; p++)
        if (block_first[p] >= 0) G.block_label[p] = x_new_label(a);

    /* Prologue. */
    for (int k = 0; k < G.n_saved; k++) {
        x_push(a, G.saved[k]);
        G.prolog_at[k] = (uint8_t)a->len;
    }
    x_byte(a, 0x48); x_byte(a, 0x81); x_byte(a, 0xec); x_u32(a, G.frame);    /* sub rsp, imm32 */
    G.prolog_at[G.n_saved] = (uint8_t)a->len;
    G.prolog_len = a->len;
    x_mov_rr(a, T2_F, X_RCX);
    for (int k = 0; k < G.n_saved; k++) {
        if (G.saved[k] == T2_ARGS) x_load(a, T2_ARGS, T2_F, offsetof(JSInterpFrame, arg_buf));
        if (G.saved[k] == T2_VARS) x_load(a, T2_VARS, T2_F, offsetof(JSInterpFrame, var_buf));
        if (G.saved[k] == T2_STKR) x_load(a, T2_STKR, T2_F, offsetof(JSInterpFrame, stack_buf));
        if (G.saved[k] == T2_HEAP) {
            x_mov_ri(a, T2_HEAP, (uint64_t)(uintptr_t)&g_gc.heap_base);
            x_load(a, T2_HEAP, T2_HEAP, 0);
        }
    }
    uint32_t fn_index = g_t2_n_fns;
    if (g_t2_count > 0) {
        t2_emit_count(&G, &g_t2_dyn_entries);
        if (fn_index < T2_COUNT_FNS) t2_emit_count(&G, &g_t2_fn_entries[fn_index]);
    }

    /* Blocks. */
    for (uint32_t p = 0; p < src->len; p++) {
        if (block_first[p] < 0) continue;
        x_bind(a, G.block_label[p]);
        int end = B.n_nodes;
        for (uint32_t q = p + 1; q < src->len; q++)
            if (block_first[q] >= 0) { end = block_first[q]; break; }
        for (int i = block_first[p]; i < end; i++)
            t2_emit_node(&G, i);
    }
    t2_emit_exits(&G);

    /* Epilogue: eax holds the result. */
    x_bind(a, G.epilogue);
    x_byte(a, 0x48); x_byte(a, 0x81); x_byte(a, 0xc4); x_u32(a, G.frame);    /* add rsp, imm32 */
    for (int k = G.n_saved - 1; k >= 0; k--)
        x_pop(a, G.saved[k]);
    x_ret(a);
    if (x_resolve(a)) { B.why = "assembling"; goto fail; }

    /* Install: code, then its unwind info. */
    {
        uint8_t xdata[64];
        uint32_t xsize = t2_unwind_info(&G, xdata);
        uint32_t code_len = (a->len + 3) & ~3u;
        uint32_t total = code_len + xsize;
        uint8_t *p = jit_code_alloc(total);
        tc = malloc(sizeof(T2Code));
        if (!p || !tc) { B.why = "code memory"; goto fail; }
        uint8_t *w = jit_code_rw(p);
        memcpy(w, a->buf, a->len);
        memset(w + a->len, 0xcc, code_len - a->len);
        memcpy(w + code_len, xdata, xsize);
        if (jit_code_publish(p, a->len, code_len, total, src->name)) { B.why = "unwind table"; goto fail; }
        tc->entry = (int (*)(JSInterpFrame *))(void *)p;
        tc->size = total;
        if (g_t2_count > 0 && fn_index < T2_COUNT_FNS) {
            g_t2_fn_bytes[fn_index] = src->len;
            g_t2_n_fns++;
        }
        g_t2.bytes += total;
    }
    g_t2.compiled++;
    for (int i = 0; i < B.n_nodes; i++) {
        int op = B.nodes[i].op;
        g_t2.inline_get += op == T2N_GET_FIELD;
        g_t2.inline_put += op == T2N_PUT_FIELD;
        g_t2.inline_elem += op == T2N_GET_ELEM || op == T2N_PUT_ELEM;
        g_t2.inline_var += op == T2N_VAR_GET || op == T2N_VAR_PUT;
        g_t2.generic += op == T2N_GENERIC;
        if (op == T2N_GET_FIELD || op == T2N_PUT_FIELD) {
            g_t2.checked += B.nodes[i].access == T2A_CHECKED;
            g_t2.known += B.nodes[i].access == T2A_KNOWN;
        }
    }
    if (t2_logging()) {
        int nr[4] = { 0 };
        for (int k = 0; B.carried && k < B.n_slots; k++)
            if (B.carried[k] && B.crep[k] < 4) nr[B.crep[k]]++;
        fprintf(stderr, "[t2] compiled %s: %u bytecode bytes, %d nodes, %d exits, %u bytes; "
                "carried %d int32, %d float64, %d tagged\n",
                src->name ? src->name : "?", src->len, B.n_nodes, B.n_exits, tc->size,
                nr[T2R_I32], nr[T2R_F64], nr[T2R_TAGGED] + nr[T2R_BOOL]);
    }
    free(block_first);
    t2_free_builder(&B, &G);
    return tc;

 fail:
    g_t2.failed++;
    if (t2_logging())
        fprintf(stderr, "[t2] not compiled %s: %s%s%s\n", src->name ? src->name : "?",
                B.oom ? "out of memory" : B.why ? B.why : "?",
                B.why_op >= 0 ? ": " : "", B.why_op >= 0 && t2_op_name[B.why_op] ? t2_op_name[B.why_op] : "");
    free(tc);
    free(block_first);
    t2_free_builder(&B, &G);
    return NULL;
}

int t2_available(void)
{
    return jit_code_alloc(0) != NULL || jit_available();
}

void t2_print_stats(void)
{
    fprintf(stderr, "[t2] %llu functions compiled (%llu bytes), %llu not compiled; "
            "inline sites: %llu gets, %llu puts, %llu array, %llu variables; %llu helper calls; %llu property sites test one shape, %llu none\n",
            (unsigned long long)g_t2.compiled, (unsigned long long)g_t2.bytes,
            (unsigned long long)g_t2.failed, (unsigned long long)g_t2.inline_get,
            (unsigned long long)g_t2.inline_put, (unsigned long long)g_t2.inline_elem,
            (unsigned long long)g_t2.inline_var, (unsigned long long)g_t2.generic,
            (unsigned long long)g_t2.checked, (unsigned long long)g_t2.known);
    if (g_t2_count > 0) {
        static const char *const node_name[] = {
            "const", "load", "store", "generic", "truth", "branch", "jump", "poll", "return",
            "unbox_i32", "unbox_f64", "i32_to_f64", "i32_add", "i32_sub", "i32_mul", "i32_and",
            "i32_or", "i32_xor", "i32_shl", "i32_sar", "i32_shr", "i32_neg", "i32_cmp", "f64_add",
            "f64_sub", "f64_mul", "f64_div", "f64_neg", "f64_cmp", "bool_not", "get_field",
            "put_field", "get_elem", "put_elem", "call", "this", "check_init", "tagged_eq",
            "strict_eq", "typeof", "ccall", "var_get", "var_put", "guard_is", "select", "pcall", "ret" };
        fprintf(stderr, "[t2] ran: %llu entries; calls: %llu to T2 code, %llu to C functions, "
                "%llu through the helper, %llu threw\n", (unsigned long long)g_t2_dyn_entries,
                (unsigned long long)g_t2_dyn_calls[0], (unsigned long long)g_t2_dyn_calls[1],
                (unsigned long long)g_t2_dyn_calls[2], (unsigned long long)g_t2_dyn_calls[3]);
        {
            /* compilations by how often their code was entered after */
            static const uint64_t lim[] = { 1, 10, 100, 1000, 10000, (uint64_t)-1 };
            uint64_t n[6] = { 0 }, bc[6] = { 0 };
            for (uint32_t k = 0; k < g_t2_n_fns && k < T2_COUNT_FNS; k++)
                for (int j = 0; j < 6; j++)
                    if (g_t2_fn_entries[k] < lim[j] || j == 5) { n[j]++; bc[j] += g_t2_fn_bytes[k]; break; }
            fprintf(stderr, "[t2] compilations entered <1: %llu (%llu bc bytes), <10: %llu (%llu), <100: %llu (%llu), "
                    "<1000: %llu (%llu), <10000: %llu (%llu), more: %llu (%llu)\n",
                    (unsigned long long)n[0], (unsigned long long)bc[0], (unsigned long long)n[1], (unsigned long long)bc[1],
                    (unsigned long long)n[2], (unsigned long long)bc[2], (unsigned long long)n[3], (unsigned long long)bc[3],
                    (unsigned long long)n[4], (unsigned long long)bc[4], (unsigned long long)n[5], (unsigned long long)bc[5]);
        }
        for (int k = 0; k < 64; k++)
            if (g_t2_dyn_node[k])
                fprintf(stderr, "[t2] ran node %-12s %10llu\n",
                        k < (int)(sizeof(node_name) / sizeof(node_name[0])) ? node_name[k] : "?",
                        (unsigned long long)g_t2_dyn_node[k]);
        for (int k = 0; k < 256; k++)
            if (g_t2_dyn_helper[k])
                fprintf(stderr, "[t2] ran helper %-22s %10llu\n", t2_op_name[k] ? t2_op_name[k] : "?",
                        (unsigned long long)g_t2_dyn_helper[k]);
    }
}

#else /* !T2_SUPPORTED */

T2Code *t2_compile(const T2Source *src) { (void)src; return NULL; }
int t2_available(void) { return 0; }
void t2_print_stats(void) {}

#endif
