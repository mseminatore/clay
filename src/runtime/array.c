/*
 * array.c - Array object implementation
 */
#include "clay.h"
#include "range.h"

#define CLAY_ARRAY_INITIAL_CAP 8

ClayObject *clay_array_new(void) {
    ClayObject *obj = clay_object_new();
    obj->type = CLAY_TYPE_ARRAY;
    obj->parent = clay_Array;
    if (clay_Array) clay_retain(clay_Array);
    obj->as.array.items = (ClayValue *)malloc(sizeof(ClayValue) * CLAY_ARRAY_INITIAL_CAP);
    obj->as.array.size = 0;
    obj->as.array.capacity = CLAY_ARRAY_INITIAL_CAP;
    return obj;
}

/* Append retains val; ownership shared with array until removal. */
void clay_array_append(ClayObject *arr, ClayValue val) {
    if (arr->as.array.size >= arr->as.array.capacity) {
        arr->as.array.capacity *= 2;
        arr->as.array.items = (ClayValue *)realloc(arr->as.array.items,
            sizeof(ClayValue) * arr->as.array.capacity);
    }
    if (CLAY_IS_PTR(val) && !CLAY_IS_NIL(val) && val != CLAY_TRUE && val != CLAY_FALSE) {
        clay_retain(CLAY_OBJ(val));
    }
    arr->as.array.items[arr->as.array.size++] = val;
}

ClayValue clay_array_at(ClayObject *arr, size_t index) {
    if (index >= arr->as.array.size) return CLAY_NIL;
    return arr->as.array.items[index];
}

size_t clay_array_size(ClayObject *arr) {
    return arr->as.array.size;
}

/* --- Array methods --- */

/* Call an iteration block with an element and its index. A Block takes
 * whatever parameters it declares (extra arguments are dropped), so
 * `each { |x| ... }` and `each { |x, i| ... }` both work; any other object
 * that answers `value` gets only the element, as before. */
static ClayValue array_call_item(ClayValue blk, ClayValue item, size_t i) {
    if (CLAY_IS_TYPE(blk, CLAY_TYPE_BLOCK)) {
        ClayValue args[2] = { item, clay_int((intptr_t)i) };
        return clay_send(CLAY_OBJ(blk), "value", 2, args);
    }
    return clay_send_val(blk, "value", 1, &item);
}

static ClayValue array_append(ClayObject *self, int argc, ClayValue *argv) {
    if (argc >= 1) {
        clay_array_append(self, argv[0]);
    }
    return CLAY_VAL(self);
}

static ClayValue array_at(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) clay_raise_argument_error("Array at", "missing argument");

    /* Range-based slicing: arr at(1..4) → sub-array */
    if (CLAY_IS_PTR(argv[0]) && !CLAY_IS_NIL(argv[0])) {
        ClayObject *arg = CLAY_OBJ(argv[0]);
        if (arg->parent == clay_Range || arg == clay_Range) {
            ClayValue start_v = clay_get_slot(arg, "_start");
            ClayValue end_v = clay_get_slot(arg, "_end");
            intptr_t start = CLAY_IS_INT(start_v) ? clay_to_int(start_v) : 0;
            intptr_t end = CLAY_IS_INT(end_v) ? clay_to_int(end_v) : 0;
            ClayObject *result = clay_array_new();
            intptr_t len = (intptr_t)self->as.array.size;
            if (start < 0) start = 0;
            if (start > len) start = len;
            if (end > len) end = len;
            for (intptr_t i = start; i < end; i++) {
                ClayValue elem = clay_array_at(self, (size_t)i);
                clay_array_append(result, elem);
            }
            return CLAY_VAL(result);
        }
    }

    /* Integer indexing (a non-number index is a TypeError, not nil) */
    intptr_t idx = clay_arg_integer(argc, argv, 0, "Array at");
    if (idx < 0) return CLAY_NIL;
    ClayValue result = clay_array_at(self, (size_t)idx);
    clay_retain_val(result);
    return result;
}

static ClayValue array_size(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_int((intptr_t)self->as.array.size);
}

/* The built-in at and size, so the VM's send can tell they are still the
 * ones Array uses (vm_bridge.c vm_array_fast) */
ClayMethodFunc clay_builtin_array_at = array_at;
ClayMethodFunc clay_builtin_array_size = array_size;

static ClayValue array_isEmpty(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(self->as.array.size == 0);
}

static ClayValue array_each(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;

    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue item = self->as.array.items[i];
        ClayTryFrame _tf;
        if (clay_try_push(&_tf) == 0) {
            ClayValue ret = array_call_item(argv[0], item, i);
            clay_release_val(ret);
            clay_try_pop();
        } else {
            ClayValue err = clay_error_stack.current_error;
            int sig = clay_loop_signal(err);
            if (sig == CLAY_SIGNAL_BREAK) return CLAY_VAL(self);
            if (sig == CLAY_SIGNAL_CONTINUE) continue;
            clay_raise(err);
        }
    }
    return CLAY_VAL(self);
}

static ClayValue array_toString(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    /* Build "[item1, item2, ...]" */
    char *buf = (char *)malloc(256);
    size_t cap = 256, len = 0;
    buf[len++] = '[';

    for (size_t i = 0; i < self->as.array.size; i++) {
        if (i > 0) {
            buf[len++] = ',';
            buf[len++] = ' ';
        }
        ClayValue item = self->as.array.items[i];
        const char *s;
        char numbuf[32];
        ClayValue sv = CLAY_NIL;
        if (CLAY_IS_INT(item)) {
            snprintf(numbuf, sizeof(numbuf), "%lld", (long long)clay_to_int(item));
            s = numbuf;
        } else if (CLAY_IS_NIL(item)) {
            s = "nil";
        } else {
            sv = clay_send_owned(item, "toString", 0, NULL);
            s = clay_string_data(CLAY_OBJ(sv));
        }
        size_t slen = strlen(s);
        while (len + slen + 4 > cap) {
            cap *= 2;
            buf = (char *)realloc(buf, cap);
        }
        memcpy(buf + len, s, slen);
        len += slen;
        if (!CLAY_IS_NIL(sv)) clay_release(CLAY_OBJ(sv));
    }
    buf[len++] = ']';
    buf[len] = '\0';

    ClayObject *result = clay_string_new(buf);
    free(buf);
    return CLAY_VAL(result);
}

static ClayValue array_map(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    ClayObject *result = clay_array_new();
    clay_unwind_push(result);   /* released if the block raises or returns */
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue item = self->as.array.items[i];
        ClayValue mapped = array_call_item(argv[0], item, i);
        clay_array_append(result, mapped);
        clay_release_val(mapped);
    }
    clay_unwind_pop();
    return CLAY_VAL(result);
}

static ClayValue array_filter(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    ClayObject *result = clay_array_new();
    clay_unwind_push(result);   /* released if the block raises or returns */
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue item = self->as.array.items[i];
        ClayValue test = array_call_item(argv[0], item, i);
        if (CLAY_IS_TRUTHY(test)) {
            clay_array_append(result, item);
        }
        clay_release_val(test);
    }
    clay_unwind_pop();
    return CLAY_VAL(result);
}

static ClayValue array_reduce(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2) return CLAY_NIL;
    ClayValue acc = argv[0];
    clay_retain_val(acc);
    int uw = clay_uw_mark();
    clay_uw_var(&acc);          /* released if the block raises or returns */
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue args[2] = { acc, self->as.array.items[i] };
        ClayValue new_acc = clay_send(CLAY_OBJ(argv[1]), "value", 2, args);
        clay_release_val(acc);
        acc = new_acc;
    }
    clay_uw_reset(uw);
    return acc;
}

static ClayValue array_find(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue item = self->as.array.items[i];
        ClayValue test = array_call_item(argv[0], item, i);
        int found = CLAY_IS_TRUTHY(test);
        clay_release_val(test);
        if (found) {
            clay_retain_val(item);   /* an element: the caller gets its own reference */
            return item;
        }
    }
    return CLAY_NIL;
}

static ClayValue array_contains(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_FALSE;
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue item = self->as.array.items[i];
        if (item == argv[0]) return CLAY_TRUE;
        /* Compare by value for ints and strings */
        if (CLAY_IS_INT(item) && CLAY_IS_INT(argv[0]) && item == argv[0]) return CLAY_TRUE;
        if (CLAY_IS_PTR(item) && !CLAY_IS_NIL(item) && CLAY_IS_PTR(argv[0]) && !CLAY_IS_NIL(argv[0])) {
            ClayValue eq = clay_send_val(item, "==", 1, &argv[0]);
            if (eq == CLAY_TRUE) return CLAY_TRUE;
        }
    }
    return CLAY_FALSE;
}

static ClayValue array_indexOf(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return clay_int(-1);
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue item = self->as.array.items[i];
        if (item == argv[0]) return clay_int((intptr_t)i);
        if (CLAY_IS_PTR(item) && !CLAY_IS_NIL(item) && CLAY_IS_PTR(argv[0]) && !CLAY_IS_NIL(argv[0])) {
            ClayValue eq = clay_send_val(item, "==", 1, &argv[0]);
            if (eq == CLAY_TRUE) return clay_int((intptr_t)i);
        }
    }
    return clay_int(-1);
}

static ClayValue array_first(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->as.array.size == 0) return CLAY_NIL;
    ClayValue result = self->as.array.items[0];
    clay_retain_val(result);
    return result;
}

static ClayValue array_last(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->as.array.size == 0) return CLAY_NIL;
    ClayValue result = self->as.array.items[self->as.array.size - 1];
    clay_retain_val(result);
    return result;
}

static ClayValue array_reverse(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = clay_array_new();
    for (size_t i = self->as.array.size; i > 0; i--) {
        clay_array_append(result, self->as.array.items[i - 1]);
    }
    return CLAY_VAL(result);
}

static ClayValue array_join(ClayObject *self, int argc, ClayValue *argv) {
    /* No argument (or nil) joins with no separator; otherwise it must be a String.
     * Strings are bytes and may hold NULs, so lengths come from the objects. */
    const char *sep = "";
    size_t sep_len = 0;
    if (argc > 0 && !CLAY_IS_NIL(argv[0])) {
        sep = clay_arg_string(argc, argv, 0, "Array join");
        sep_len = CLAY_OBJ(argv[0])->as.string.length;
    }
    char *buf = (char *)malloc(256);
    size_t cap = 256, len = 0;

    for (size_t i = 0; i < self->as.array.size; i++) {
        if (i > 0) {
            while (len + sep_len + 1 > cap) { cap *= 2; buf = (char *)realloc(buf, cap); }
            memcpy(buf + len, sep, sep_len);
            len += sep_len;
        }
        ClayValue item = self->as.array.items[i];
        const char *s;
        size_t slen;
        char numbuf[32];
        ClayObject *str = NULL;   /* an owned toString result */
        if (CLAY_IS_INT(item)) {
            snprintf(numbuf, sizeof(numbuf), "%lld", (long long)clay_to_int(item));
            s = numbuf;
            slen = strlen(s);
        } else if (CLAY_IS_NIL(item)) {
            s = "nil";
            slen = 3;
        } else if (CLAY_IS_TYPE(item, CLAY_TYPE_STRING)) {
            s = CLAY_OBJ(item)->as.string.data;
            slen = CLAY_OBJ(item)->as.string.length;
        } else {
            ClayValue sv = clay_send_owned(item, "toString", 0, NULL);
            if (CLAY_IS_TYPE(sv, CLAY_TYPE_STRING)) {
                str = CLAY_OBJ(sv);
                s = str->as.string.data;
                slen = str->as.string.length;
            } else {
                if (CLAY_IS_OBJ(sv) && !CLAY_IS_NIL(sv)) clay_release(CLAY_OBJ(sv));
                s = "";
                slen = 0;
            }
        }
        while (len + slen + 1 > cap) { cap *= 2; buf = (char *)realloc(buf, cap); }
        memcpy(buf + len, s, slen);
        len += slen;
        if (str) clay_release(str);
    }
    buf[len] = '\0';
    ClayObject *result = clay_string_new_len(buf, len);
    free(buf);
    return CLAY_VAL(result);
}

/* sort's order: numbers by value (NaN last), then strings byte by byte, then
 * anything else by its toString text */
static int sort_rank(ClayValue v) {
    if (CLAY_IS_INT(v) || CLAY_IS_FLOAT(v)) return 0;
    if (CLAY_IS_TYPE(v, CLAY_TYPE_STRING)) return 1;
    return 2;
}

static int clay_compare_values(const void *a, const void *b) {
    ClayValue va = *(const ClayValue *)a;
    ClayValue vb = *(const ClayValue *)b;
    int ra = sort_rank(va), rb = sort_rank(vb);
    if (ra != rb) return (ra > rb) - (ra < rb);

    if (ra == 0) {
        if (CLAY_IS_INT(va) && CLAY_IS_INT(vb)) {
            intptr_t ia = clay_to_int(va), ib = clay_to_int(vb);
            return (ia > ib) - (ia < ib);
        }
        double da = CLAY_IS_INT(va) ? (double)clay_to_int(va) : (double)clay_to_float(va);
        double db = CLAY_IS_INT(vb) ? (double)clay_to_int(vb) : (double)clay_to_float(vb);
        int na = da != da, nb = db != db;
        if (na || nb) return na - nb;
        return (da > db) - (da < db);
    }

    if (ra == 1) {
        ClayObject *sa = CLAY_OBJ(va), *sb = CLAY_OBJ(vb);
        size_t la = sa->as.string.length, lb = sb->as.string.length;
        int cmp = memcmp(sa->as.string.data, sb->as.string.data, la < lb ? la : lb);
        if (cmp != 0) return cmp;
        return (la > lb) - (la < lb);
    }

    /* Anything else: compare as text */
    ClayValue sa = clay_send_owned(va, "toString", 0, NULL);
    ClayValue sb = clay_send_owned(vb, "toString", 0, NULL);
    int cmp = strcmp(clay_string_data(CLAY_OBJ(sa)), clay_string_data(CLAY_OBJ(sb)));
    clay_release(CLAY_OBJ(sa));
    clay_release(CLAY_OBJ(sb));
    return cmp;
}

/* sort(block)'s test: does x come before y? The block answers a Boolean
 * (`{ |a, b| a > b }` sorts descending) or a number, negative for "before"
 * (`{ |a, b| a - b }`, a three-way compare). */
static int sort_block_before(ClayValue blk, ClayValue x, ClayValue y) {
    ClayValue args[2] = { x, y };
    ClayValue r = clay_send_val(blk, "value", 2, args);
    int before;
    if (CLAY_IS_INT(r)) before = clay_to_int(r) < 0;
    else if (CLAY_IS_FLOAT(r)) before = clay_to_float(r) < 0;
    else before = CLAY_IS_TRUTHY(r);
    clay_release_val(r);
    return before;
}

/* Stable merge sort of items[0..n) by the block, with tmp as scratch. The
 * block may raise: the items are only ever moved, so both arrays stay valid. */
static void sort_by_block(ClayValue *items, ClayValue *tmp, size_t n, ClayValue blk) {
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n;
            size_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi)       /* the right one only if strictly before */
                tmp[k++] = sort_block_before(blk, items[j], items[i]) ? items[j++] : items[i++];
            while (i < mid) tmp[k++] = items[i++];
            while (j < hi) tmp[k++] = items[j++];
            memcpy(items + lo, tmp + lo, (hi - lo) * sizeof(ClayValue));
        }
    }
}

/* sort: a new sorted array. With no argument (or nil) in the built-in order
 * (sort_rank); with a block, in the order it gives (stable). */
static ClayValue array_sort(ClayObject *self, int argc, ClayValue *argv) {
    ClayValue blk = argc > 0 ? argv[0] : CLAY_NIL;
    if (!CLAY_IS_NIL(blk) && !CLAY_IS_TYPE(blk, CLAY_TYPE_BLOCK))
        clay_raise(CLAY_VAL(clay_error_new("Array sort: the argument must be a block, as in sort { |a, b| a > b }",
                                           "TypeError")));
    ClayObject *result = clay_array_new();
    for (size_t i = 0; i < self->as.array.size; i++) {
        clay_array_append(result, self->as.array.items[i]);
    }
    size_t n = result->as.array.size;
    if (n > 1 && CLAY_IS_NIL(blk)) {
        qsort(result->as.array.items, n, sizeof(ClayValue), clay_compare_values);
    } else if (n > 1) {
        /* the scratch is an empty array's buffer, so both are freed if the block raises */
        ClayObject *scratch = clay_array_new();
        scratch->as.array.items = (ClayValue *)realloc(scratch->as.array.items, n * sizeof(ClayValue));
        scratch->as.array.capacity = n;
        clay_unwind_push(result);
        clay_unwind_push(scratch);
        sort_by_block(result->as.array.items, scratch->as.array.items, n, blk);
        clay_unwind_pop();
        clay_unwind_pop();
        clay_release(scratch);
    }
    return CLAY_VAL(result);
}

/* Ownership of removed item transfers to caller (array's retain not released). */
static ClayValue array_removeAt(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_INT(argv[0])) return CLAY_NIL;
    intptr_t idx = clay_to_int(argv[0]);
    if (idx < 0 || (size_t)idx >= self->as.array.size) return CLAY_NIL;
    ClayValue removed = self->as.array.items[idx];
    memmove(&self->as.array.items[idx], &self->as.array.items[idx + 1],
            (self->as.array.size - (size_t)idx - 1) * sizeof(ClayValue));
    self->as.array.size--;
    return removed;
}

static ClayValue array_equals(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_PTR(argv[0]) || CLAY_IS_NIL(argv[0])) return CLAY_FALSE;
    ClayObject *other = CLAY_OBJ(argv[0]);
    if (other->type != CLAY_TYPE_ARRAY) return CLAY_FALSE;
    if (self == other) return CLAY_TRUE;
    if (self->as.array.size != other->as.array.size) return CLAY_FALSE;
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue a = self->as.array.items[i];
        ClayValue b = other->as.array.items[i];
        ClayValue eq = clay_send_val(a, "==", 1, &b);
        if (eq != CLAY_TRUE) return CLAY_FALSE;
    }
    return CLAY_TRUE;
}

static ClayValue array_neq(ClayObject *self, int argc, ClayValue *argv) {
    return array_equals(self, argc, argv) == CLAY_TRUE ? CLAY_FALSE : CLAY_TRUE;
}

static ClayValue array_flatten(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = clay_array_new();
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue item = self->as.array.items[i];
        if (CLAY_IS_PTR(item) && !CLAY_IS_NIL(item) &&
            CLAY_OBJ(item)->type == CLAY_TYPE_ARRAY) {
            ClayObject *inner = CLAY_OBJ(item);
            for (size_t j = 0; j < inner->as.array.size; j++) {
                clay_array_append(result, inner->as.array.items[j]);
            }
        } else {
            clay_array_append(result, item);
        }
    }
    return CLAY_VAL(result);
}

static ClayValue array_sum(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->as.array.size == 0) return clay_int(0);
    int use_float = 0;
    intptr_t isum = 0;
    double fsum = 0.0;
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue v = self->as.array.items[i];
        if (CLAY_IS_INT(v)) {
            if (use_float) fsum += (double)clay_to_int(v);
            else isum += clay_to_int(v);
        } else if (CLAY_IS_FLOAT(v)) {
            if (!use_float) { fsum = (double)isum; use_float = 1; }
            fsum += clay_to_float(v);
        }
    }
    if (use_float) return clay_float_tag((float)fsum);
    return clay_int(isum);
}

static ClayValue array_min(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->as.array.size == 0) return CLAY_NIL;
    ClayValue best = self->as.array.items[0];
    for (size_t i = 1; i < self->as.array.size; i++) {
        ClayValue v = self->as.array.items[i];
        ClayValue lt = clay_send_val(v, "<", 1, &best);
        if (lt == CLAY_TRUE) best = v;
        clay_release_val(lt);
    }
    clay_retain_val(best);   /* an element: the caller gets its own reference */
    return best;
}

static ClayValue array_max(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->as.array.size == 0) return CLAY_NIL;
    ClayValue best = self->as.array.items[0];
    for (size_t i = 1; i < self->as.array.size; i++) {
        ClayValue v = self->as.array.items[i];
        ClayValue gt = clay_send_val(v, ">", 1, &best);
        if (gt == CLAY_TRUE) best = v;
        clay_release_val(gt);
    }
    clay_retain_val(best);   /* an element: the caller gets its own reference */
    return best;
}

static ClayValue array_avg(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->as.array.size == 0) return CLAY_NIL;
    double sum = 0.0;
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue v = self->as.array.items[i];
        if (CLAY_IS_INT(v)) sum += (double)clay_to_int(v);
        else if (CLAY_IS_FLOAT(v)) sum += (double)clay_to_float(v);
    }
    return clay_float_tag((float)(sum / (double)self->as.array.size));
}

static ClayValue array_unique(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = clay_array_new();
    for (size_t i = 0; i < self->as.array.size; i++) {
        ClayValue item = self->as.array.items[i];
        int found = 0;
        for (size_t j = 0; j < result->as.array.size; j++) {
            ClayValue existing = result->as.array.items[j];
            ClayValue eq = clay_send_val(item, "==", 1, &existing);
            if (eq == CLAY_TRUE) { found = 1; break; }
        }
        if (!found) clay_array_append(result, item);
    }
    return CLAY_VAL(result);
}

static ClayValue array_pop(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->as.array.size == 0) return CLAY_NIL;
    ClayValue val = self->as.array.items[--self->as.array.size];
    return val;
}

static ClayValue array_shift(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->as.array.size == 0) return CLAY_NIL;
    ClayValue val = self->as.array.items[0];
    memmove(&self->as.array.items[0], &self->as.array.items[1],
            (self->as.array.size - 1) * sizeof(ClayValue));
    self->as.array.size--;
    return val;
}

static ClayValue array_slice(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_VAL(clay_array_new());
    intptr_t start = CLAY_IS_INT(argv[0]) ? clay_to_int(argv[0]) : 0;
    intptr_t end = (argc > 1 && CLAY_IS_INT(argv[1])) ? clay_to_int(argv[1])
                 : (intptr_t)self->as.array.size;
    intptr_t len = (intptr_t)self->as.array.size;
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (start >= end) return CLAY_VAL(clay_array_new());
    ClayObject *result = clay_array_new();
    for (intptr_t i = start; i < end; i++) {
        clay_array_append(result, self->as.array.items[i]);
    }
    return CLAY_VAL(result);
}

/* a + b / a concat(b): a new array holding a's elements then b's */
static ClayValue array_concat(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_ARRAY)) {
        clay_raise(CLAY_VAL(clay_error_new("Array +: argument is not an Array", "TypeError")));
    }
    ClayObject *other = CLAY_OBJ(argv[0]);
    ClayObject *result = clay_array_new();
    /* sizes read up front: other may be self */
    size_t n1 = self->as.array.size, n2 = other->as.array.size;
    for (size_t i = 0; i < n1; i++) clay_array_append(result, self->as.array.items[i]);
    for (size_t i = 0; i < n2; i++) clay_array_append(result, other->as.array.items[i]);
    return CLAY_VAL(result);
}

static ClayValue array_insert(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2 || !CLAY_IS_INT(argv[0])) return CLAY_VAL(self);
    intptr_t idx = clay_to_int(argv[0]);
    if (idx < 0) idx = 0;
    if ((size_t)idx > self->as.array.size) idx = (intptr_t)self->as.array.size;
    /* Ensure capacity */
    if (self->as.array.size >= self->as.array.capacity) {
        self->as.array.capacity *= 2;
        self->as.array.items = (ClayValue *)realloc(self->as.array.items,
            sizeof(ClayValue) * self->as.array.capacity);
    }
    /* Shift elements right */
    memmove(&self->as.array.items[idx + 1], &self->as.array.items[idx],
            (self->as.array.size - (size_t)idx) * sizeof(ClayValue));
    ClayValue val = argv[1];
    if (CLAY_IS_PTR(val) && !CLAY_IS_NIL(val) && val != CLAY_TRUE && val != CLAY_FALSE) {
        clay_retain(CLAY_OBJ(val));
    }
    self->as.array.items[idx] = val;
    self->as.array.size++;
    return CLAY_VAL(self);
}

static ClayValue array_setAt(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2 || !CLAY_IS_INT(argv[0])) return CLAY_VAL(self);
    intptr_t idx = clay_to_int(argv[0]);
    if (idx < 0 || (size_t)idx >= self->as.array.size) return CLAY_VAL(self);
    /* Release old value */
    ClayValue old = self->as.array.items[idx];
    if (CLAY_IS_PTR(old) && !CLAY_IS_NIL(old) && old != CLAY_TRUE && old != CLAY_FALSE) {
        clay_release(CLAY_OBJ(old));
    }
    ClayValue val = argv[1];
    if (CLAY_IS_PTR(val) && !CLAY_IS_NIL(val) && val != CLAY_TRUE && val != CLAY_FALSE) {
        clay_retain(CLAY_OBJ(val));
    }
    self->as.array.items[idx] = val;
    return CLAY_VAL(self);
}

/* parallelMap: uses clay_parallel_map from thread.c */
extern ClayValue clay_parallel_map(ClayObject *arr, ClayObject *block);

static ClayValue array_parallel_map(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    if (self->as.array.size == 0) return CLAY_VAL(clay_array_new());
    return clay_parallel_map(self, CLAY_OBJ(argv[0]));
}

void clay_array_init_methods(ClayObject *proto) {
    clay_set_method(proto, "append", array_append);
    clay_set_method(proto, "push", array_append);
    clay_set_method(proto, "at", array_at);
    clay_set_method(proto, "size", array_size);
    clay_set_method(proto, "length", array_size);
    clay_set_method(proto, "isEmpty", array_isEmpty);
    clay_set_method(proto, "each", array_each);
    clay_set_method(proto, "map", array_map);
    clay_set_method(proto, "filter", array_filter);
    clay_set_method(proto, "reduce", array_reduce);
    clay_set_method(proto, "find", array_find);
    clay_set_method(proto, "contains", array_contains);
    clay_set_method(proto, "indexOf", array_indexOf);
    clay_set_method(proto, "first", array_first);
    clay_set_method(proto, "last", array_last);
    clay_set_method(proto, "reverse", array_reverse);
    clay_set_method(proto, "sort", array_sort);
    clay_set_method(proto, "join", array_join);
    clay_set_method(proto, "removeAt", array_removeAt);
    clay_set_method(proto, "toString", array_toString);
    clay_set_method(proto, "==", array_equals);
    clay_set_method(proto, "!=", array_neq);
    clay_set_method(proto, "flatten", array_flatten);
    clay_set_method(proto, "sum", array_sum);
    clay_set_method(proto, "min", array_min);
    clay_set_method(proto, "max", array_max);
    clay_set_method(proto, "avg", array_avg);
    clay_set_method(proto, "unique", array_unique);
    clay_set_method(proto, "pop", array_pop);
    clay_set_method(proto, "shift", array_shift);
    clay_set_method(proto, "slice", array_slice);
    clay_set_method(proto, "+", array_concat);
    clay_set_method(proto, "concat", array_concat);
    clay_set_method(proto, "insert", array_insert);
    clay_set_method(proto, "setAt", array_setAt);
    clay_set_method(proto, "parallelMap", array_parallel_map);
}
