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

/* --- Threads ---
 * An array's items are read and changed under its lock (clay_obj_lock), never
 * held across Clay code or a release. A method that runs Clay code (a block,
 * ==, toString, <) reads one element at a time with arr_item: in the
 * thread-safe build it retains the element and puts it on the unwind list
 * until ITEM_DONE (or ITEM_TAKE, which hands the reference to the caller);
 * without threads it is the plain read it always was, and they do nothing.
 * Appending to a new array while holding another's lock is fine: no other
 * thread can have the new one. Two arrays are locked in address order. */
static int item_held(ClayValue v) {
    return CLAY_IS_PTR(v) && !CLAY_IS_NIL(v) && v != CLAY_TRUE && v != CLAY_FALSE;
}

#ifdef CLAY_THREAD_SAFE
static int arr_item(ClayObject *a, size_t i, ClayValue *out) {
    clay_obj_lock(a);
    int ok = i < a->as.array.size;
    ClayValue v = ok ? a->as.array.items[i] : CLAY_NIL;
    if (ok) clay_retain_val(v);
    clay_obj_unlock(a);
    if (ok && item_held(v)) clay_unwind_push(CLAY_OBJ(v));
    *out = v;
    return ok;
}
static void item_done(ClayValue v) {
    if (item_held(v)) { clay_unwind_pop(); clay_release(CLAY_OBJ(v)); }
}
static void item_take(ClayValue v) {
    if (item_held(v)) clay_unwind_pop();
}
#define ITEM_DONE(v) item_done(v)
#define ITEM_TAKE(v) item_take(v)        /* the caller gets the reference */
static void arr_lock2(ClayObject *a, ClayObject *b) {
    if (a == b) { clay_obj_lock(a); return; }
    if ((uintptr_t)a < (uintptr_t)b) { clay_obj_lock(a); clay_obj_lock(b); }
    else { clay_obj_lock(b); clay_obj_lock(a); }
}
static void arr_unlock2(ClayObject *a, ClayObject *b) {
    clay_obj_unlock(a);
    if (a != b) clay_obj_unlock(b);
}
#else
static int arr_item(ClayObject *a, size_t i, ClayValue *out) {
    if (i >= a->as.array.size) return 0;
    *out = a->as.array.items[i];
    return 1;
}
#define ITEM_DONE(v) ((void)0)
#define ITEM_TAKE(v) clay_retain_val(v)
#define arr_lock2(a, b)   ((void)0)
#define arr_unlock2(a, b) ((void)0)
#endif

/* append under the lock (val already retained for the array) */
static void append_locked(ClayObject *arr, ClayValue val) {
    if (arr->as.array.size >= arr->as.array.capacity) {
        arr->as.array.capacity *= 2;
        arr->as.array.items = (ClayValue *)realloc(arr->as.array.items,
            sizeof(ClayValue) * arr->as.array.capacity);
    }
    arr->as.array.items[arr->as.array.size++] = val;
}

/* Append retains val; ownership shared with array until removal. */
void clay_array_append(ClayObject *arr, ClayValue val) {
    clay_retain_val(val);
    clay_obj_lock(arr);
    append_locked(arr, val);
    clay_obj_unlock(arr);
}

/* (borrowed: an array other threads change can free it; see arr_item) */
ClayValue clay_array_at(ClayObject *arr, size_t index) {
    clay_obj_lock(arr);
    ClayValue v = index < arr->as.array.size ? arr->as.array.items[index] : CLAY_NIL;
    clay_obj_unlock(arr);
    return v;
}

/* The element, retained (nil past the end) */
ClayValue clay_array_at_owned(ClayObject *arr, size_t index) {
    clay_obj_lock(arr);
    ClayValue v = index < arr->as.array.size ? arr->as.array.items[index] : CLAY_NIL;
    clay_retain_val(v);
    clay_obj_unlock(arr);
    return v;
}

size_t clay_array_size(ClayObject *arr) {
    clay_obj_lock(arr);
    size_t n = arr->as.array.size;
    clay_obj_unlock(arr);
    return n;
}

/* to's elements from[lo, hi) appended (to is a new array; from locked by the caller) */
static void copy_range_locked(ClayObject *to, ClayObject *from, size_t lo, size_t hi) {
    for (size_t i = lo; i < hi && i < from->as.array.size; i++) clay_array_append(to, from->as.array.items[i]);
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
            clay_obj_lock(self);
            intptr_t len = (intptr_t)self->as.array.size;
            if (start < 0) start = 0;
            if (start > len) start = len;
            if (end > len) end = len;
            if (start < end) copy_range_locked(result, self, (size_t)start, (size_t)end);
            clay_obj_unlock(self);
            return CLAY_VAL(result);
        }
    }

    /* Integer indexing (a non-number index is a TypeError, not nil) */
    intptr_t idx = clay_arg_integer(argc, argv, 0, "Array at");
    if (idx < 0) return CLAY_NIL;
    return clay_array_at_owned(self, (size_t)idx);
}

static ClayValue array_size(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_int((intptr_t)clay_array_size(self));
}

/* The built-in at and size, so the VM's send can tell they are still the
 * ones Array uses (vm_bridge.c vm_array_fast) */
ClayMethodFunc clay_builtin_array_at = array_at;
ClayMethodFunc clay_builtin_array_size = array_size;

static ClayValue array_isEmpty(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(clay_array_size(self) == 0);
}

static ClayValue array_each(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;

    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        ClayTryFrame _tf;
        if (clay_try_push(&_tf) == 0) {
            ClayValue ret = array_call_item(argv[0], item, i);
            clay_release_val(ret);
            clay_try_pop();
            ITEM_DONE(item);
        } else {
            ClayValue err = clay_error_stack.current_error;
            ITEM_DONE(item);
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

    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        if (i > 0) {
            buf[len++] = ',';
            buf[len++] = ' ';
        }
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
        ITEM_DONE(item);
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
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        ClayValue mapped = array_call_item(argv[0], item, i);
        ITEM_DONE(item);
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
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        ClayValue test = array_call_item(argv[0], item, i);
        if (CLAY_IS_TRUTHY(test)) {
            clay_array_append(result, item);
        }
        clay_release_val(test);
        ITEM_DONE(item);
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
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        ClayValue args[2] = { acc, item };
        ClayValue new_acc = clay_send(CLAY_OBJ(argv[1]), "value", 2, args);
        ITEM_DONE(item);
        clay_release_val(acc);
        acc = new_acc;
    }
    clay_uw_reset(uw);
    return acc;
}

static ClayValue array_find(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        ClayValue test = array_call_item(argv[0], item, i);
        int found = CLAY_IS_TRUTHY(test);
        clay_release_val(test);
        if (found) {
            ITEM_TAKE(item);   /* an element: the caller gets its own reference */
            return item;
        }
        ITEM_DONE(item);
    }
    return CLAY_NIL;
}

static ClayValue array_contains(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_FALSE;
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        int found = item == argv[0];
        if (!found && CLAY_IS_PTR(item) && !CLAY_IS_NIL(item) && CLAY_IS_PTR(argv[0]) && !CLAY_IS_NIL(argv[0])) {
            ClayValue eq = clay_send_val(item, "==", 1, &argv[0]);
            found = eq == CLAY_TRUE;
            clay_release_val(eq);
        }
        ITEM_DONE(item);
        if (found) return CLAY_TRUE;
    }
    return CLAY_FALSE;
}

static ClayValue array_indexOf(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return clay_int(-1);
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        int found = item == argv[0];
        if (!found && CLAY_IS_PTR(item) && !CLAY_IS_NIL(item) && CLAY_IS_PTR(argv[0]) && !CLAY_IS_NIL(argv[0])) {
            ClayValue eq = clay_send_val(item, "==", 1, &argv[0]);
            found = eq == CLAY_TRUE;
            clay_release_val(eq);
        }
        ITEM_DONE(item);
        if (found) return clay_int((intptr_t)i);
    }
    return clay_int(-1);
}

static ClayValue array_first(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_array_at_owned(self, 0);   /* (nil when empty) */
}

static ClayValue array_last(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    clay_obj_lock(self);
    ClayValue result = self->as.array.size ? self->as.array.items[self->as.array.size - 1] : CLAY_NIL;
    clay_retain_val(result);
    clay_obj_unlock(self);
    return result;
}

static ClayValue array_reverse(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = clay_array_new();
    clay_obj_lock(self);
    for (size_t i = self->as.array.size; i > 0; i--) {
        clay_array_append(result, self->as.array.items[i - 1]);
    }
    clay_obj_unlock(self);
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

    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        if (i > 0) {
            while (len + sep_len + 1 > cap) { cap *= 2; buf = (char *)realloc(buf, cap); }
            memcpy(buf + len, sep, sep_len);
            len += sep_len;
        }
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
        ITEM_DONE(item);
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
    if (CLAY_IS_NIL(blk)) return clay_compare_values(&x, &y) < 0;   /* sortBy: built-in order */
    ClayValue args[2] = { x, y };
    ClayValue r = clay_send_val(blk, "value", 2, args);
    int before;
    if (CLAY_IS_INT(r)) before = clay_to_int(r) < 0;
    else if (CLAY_IS_FLOAT(r)) before = clay_to_float(r) < 0;
    else before = CLAY_IS_TRUTHY(r);
    clay_release_val(r);
    return before;
}

/* Stable merge sort of items[0..n), ordered by keys[] (keys == items for
 * sort(block)) and sort_block_before(blk, ...) (blk nil: the built-in order,
 * for sortBy), with tmp/tmpk as scratch. The test may raise: values are only
 * ever moved, so every array stays a permutation of what it held. */
static void merge_sort(ClayValue *items, ClayValue *keys, ClayValue *tmp, ClayValue *tmpk,
                       size_t n, ClayValue blk) {
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n;
            size_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {     /* the right one only if strictly before */
                size_t from = sort_block_before(blk, keys[j], keys[i]) ? j++ : i++;
                tmp[k] = items[from];
                if (keys != items) tmpk[k] = keys[from];
                k++;
            }
            for (; i < mid; i++, k++) { tmp[k] = items[i]; if (keys != items) tmpk[k] = keys[i]; }
            for (; j < hi; j++, k++)  { tmp[k] = items[j]; if (keys != items) tmpk[k] = keys[j]; }
            memcpy(items + lo, tmp + lo, (hi - lo) * sizeof(ClayValue));
            if (keys != items) memcpy(keys + lo, tmpk + lo, (hi - lo) * sizeof(ClayValue));
        }
    }
}

/* scratch space for merge_sort: an empty array's buffer, so the unwind list
 * frees it if the sort raises (an empty array releases nothing) */
static ClayObject *sort_scratch(size_t n) {
    ClayObject *scratch = clay_array_new();
    scratch->as.array.items = (ClayValue *)realloc(scratch->as.array.items, n * sizeof(ClayValue));
    scratch->as.array.capacity = n;
    clay_unwind_push(scratch);
    return scratch;
}

static void sort_scratch_done(ClayObject *scratch) {
    clay_unwind_pop();
    clay_release(scratch);
}

/* sort: a new sorted array. With no argument (or nil) in the built-in order
 * (sort_rank); with a block, in the order it gives (stable). */
static ClayValue array_sort(ClayObject *self, int argc, ClayValue *argv) {
    ClayValue blk = argc > 0 ? argv[0] : CLAY_NIL;
    if (!CLAY_IS_NIL(blk) && !CLAY_IS_TYPE(blk, CLAY_TYPE_BLOCK))
        clay_raise(CLAY_VAL(clay_error_new("Array sort: the argument must be a block, as in sort { |a, b| a > b }",
                                           "TypeError")));
    ClayObject *result = clay_array_new();
    clay_obj_lock(self);
    copy_range_locked(result, self, 0, self->as.array.size);
    clay_obj_unlock(self);
    size_t n = result->as.array.size;   /* (result is this call's own: no lock) */
    if (n > 1 && CLAY_IS_NIL(blk)) {
        qsort(result->as.array.items, n, sizeof(ClayValue), clay_compare_values);
    } else if (n > 1) {
        clay_unwind_push(result);
        ClayObject *scratch = sort_scratch(n);
        merge_sort(result->as.array.items, result->as.array.items, scratch->as.array.items, NULL, n, blk);
        sort_scratch_done(scratch);
        clay_unwind_pop();
    }
    return CLAY_VAL(result);
}

/* --- More iteration: any, all, count, reject, flatMap, partition, sortBy,
 * minBy, maxBy. Blocks get the element and its index, as in each. --- */

/* the block argument of `who`: a Block or another object answering value */
static ClayValue block_arg(int argc, ClayValue *argv, const char *who) {
    if (argc < 1 || CLAY_IS_NIL(argv[0]) || !CLAY_IS_OBJ(argv[0]) ||
        argv[0] == CLAY_TRUE || argv[0] == CLAY_FALSE) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Array %s: the argument must be a block", who);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    return argv[0];
}

/* the block's answer for an element, as a truth value */
static int array_test_item(ClayValue blk, ClayValue item, size_t i) {
    ClayValue r = array_call_item(blk, item, i);
    int t = CLAY_IS_TRUTHY(r);
    clay_release_val(r);
    return t;
}

/* item == v, as contains and indexOf compare */
static int array_item_equals(ClayValue item, ClayValue v) {
    if (item == v) return 1;
    if (CLAY_IS_NIL(item) || CLAY_IS_NIL(v)) return 0;
    ClayValue eq = clay_send_val(item, "==", 1, &v);
    int r = eq == CLAY_TRUE;
    clay_release_val(eq);
    return r;
}

/* any / any(block): is the block true for some element (no block: is some element truthy)? */
static ClayValue array_any(ClayObject *self, int argc, ClayValue *argv) {
    int plain = argc < 1 || CLAY_IS_NIL(argv[0]);
    ClayValue blk = plain ? CLAY_NIL : block_arg(argc, argv, "any");
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        int t = plain ? CLAY_IS_TRUTHY(item) : array_test_item(blk, item, i);
        ITEM_DONE(item);
        if (t) return CLAY_TRUE;
    }
    return CLAY_FALSE;
}

/* all / all(block): is the block true for every element (true when empty)? */
static ClayValue array_all(ClayObject *self, int argc, ClayValue *argv) {
    int plain = argc < 1 || CLAY_IS_NIL(argv[0]);
    ClayValue blk = plain ? CLAY_NIL : block_arg(argc, argv, "all");
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        int t = plain ? CLAY_IS_TRUTHY(item) : array_test_item(blk, item, i);
        ITEM_DONE(item);
        if (!t) return CLAY_FALSE;
    }
    return CLAY_TRUE;
}

/* count: the size; count(block): how many the block is true for;
 * count(value): how many elements equal it */
static ClayValue array_count(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return clay_int((intptr_t)clay_array_size(self));
    int by_block = CLAY_IS_TYPE(argv[0], CLAY_TYPE_BLOCK);
    intptr_t n = 0;
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        if (by_block ? array_test_item(argv[0], item, i) : array_item_equals(item, argv[0])) n++;
        ITEM_DONE(item);
    }
    return clay_int(n);
}

/* reject(block): the elements the block is false for */
static ClayValue array_reject(ClayObject *self, int argc, ClayValue *argv) {
    ClayValue blk = block_arg(argc, argv, "reject");
    ClayObject *result = clay_array_new();
    clay_unwind_push(result);
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        if (!array_test_item(blk, item, i)) clay_array_append(result, item);
        ITEM_DONE(item);
    }
    clay_unwind_pop();
    return CLAY_VAL(result);
}

/* flatMap(block): map, then an Array result's elements are spliced in */
static ClayValue array_flatMap(ClayObject *self, int argc, ClayValue *argv) {
    ClayValue blk = block_arg(argc, argv, "flatMap");
    ClayObject *result = clay_array_new();
    clay_unwind_push(result);
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        ClayValue r = array_call_item(blk, item, i);
        ITEM_DONE(item);
        if (CLAY_IS_TYPE(r, CLAY_TYPE_ARRAY)) {
            ClayObject *inner = CLAY_OBJ(r);
            clay_obj_lock(inner);
            copy_range_locked(result, inner, 0, inner->as.array.size);
            clay_obj_unlock(inner);
        } else {
            clay_array_append(result, r);
        }
        clay_release_val(r);
    }
    clay_unwind_pop();
    return CLAY_VAL(result);
}

/* partition(block): [the elements it is true for, the rest] */
static ClayValue array_partition(ClayObject *self, int argc, ClayValue *argv) {
    ClayValue blk = block_arg(argc, argv, "partition");
    ClayObject *yes = clay_array_new(), *no = clay_array_new();
    clay_unwind_push(yes);
    clay_unwind_push(no);
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        clay_array_append(array_test_item(blk, item, i) ? yes : no, item);
        ITEM_DONE(item);
    }
    clay_unwind_pop();
    clay_unwind_pop();
    ClayObject *result = clay_array_new();
    clay_array_append(result, CLAY_VAL(yes));
    clay_array_append(result, CLAY_VAL(no));
    clay_release(yes);
    clay_release(no);
    return CLAY_VAL(result);
}

/* the block's value for every element (owned, in an array the unwind list holds) */
static ClayObject *array_keys_of(ClayObject *self, ClayValue blk) {
    ClayObject *keys = clay_array_new();
    clay_unwind_push(keys);
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        ClayValue k = array_call_item(blk, item, i);
        ITEM_DONE(item);
        clay_array_append(keys, k);
        clay_release_val(k);
    }
    return keys;
}

/* sortBy(block): a new array ordered by the block's value for each element,
 * in sort's built-in order (the block runs once per element; stable) */
static ClayValue array_sortBy(ClayObject *self, int argc, ClayValue *argv) {
    ClayValue blk = block_arg(argc, argv, "sortBy");
    ClayObject *keys = array_keys_of(self, blk);
    ClayObject *result = clay_array_new();
    clay_obj_lock(self);
    copy_range_locked(result, self, 0, keys->as.array.size);
    clay_obj_unlock(self);
    size_t n = result->as.array.size;
    if (n > 1) {
        clay_unwind_push(result);
        ClayObject *tmp = sort_scratch(n), *tmpk = sort_scratch(n);
        merge_sort(result->as.array.items, keys->as.array.items, tmp->as.array.items,
                   tmpk->as.array.items, n, CLAY_NIL);
        sort_scratch_done(tmpk);
        sort_scratch_done(tmp);
        clay_unwind_pop();
    }
    clay_unwind_pop();
    clay_release(keys);
    return CLAY_VAL(result);
}

/* minBy / maxBy(block): the element whose block value is least / greatest
 * (compared with < and >, as min and max do; the first one on a tie) */
static ClayValue array_extreme_by(ClayObject *self, int argc, ClayValue *argv, const char *who, const char *op) {
    ClayValue blk = block_arg(argc, argv, who);
    if (clay_array_size(self) == 0) return CLAY_NIL;
    ClayObject *keys = array_keys_of(self, blk);   /* (this call's own: no lock) */
    size_t n = keys->as.array.size;
    size_t best = 0;
    for (size_t i = 1; i < n; i++) {
        ClayValue r = clay_send_val(keys->as.array.items[i], op, 1, &keys->as.array.items[best]);
        if (r == CLAY_TRUE) best = i;
        clay_release_val(r);
    }
    ClayValue result = n ? clay_array_at_owned(self, best) : CLAY_NIL;   /* the caller's reference */
    clay_unwind_pop();
    clay_release(keys);
    return result;
}

static ClayValue array_minBy(ClayObject *self, int argc, ClayValue *argv) {
    return array_extreme_by(self, argc, argv, "minBy", "<");
}

static ClayValue array_maxBy(ClayObject *self, int argc, ClayValue *argv) {
    return array_extreme_by(self, argc, argv, "maxBy", ">");
}

/* --- Pieces and changes: take, drop, zip, remove, clear, copy --- */

/* take(n): the first n elements; drop(n): all but the first n (n < 0 is 0) */
static ClayValue array_take(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t n = clay_arg_integer(argc, argv, 0, "Array take");
    ClayObject *result = clay_array_new();
    clay_obj_lock(self);
    copy_range_locked(result, self, 0, n < 0 ? 0 : (size_t)n);
    clay_obj_unlock(self);
    return CLAY_VAL(result);
}

static ClayValue array_drop(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t n = clay_arg_integer(argc, argv, 0, "Array drop");
    ClayObject *result = clay_array_new();
    clay_obj_lock(self);
    copy_range_locked(result, self, n < 0 ? 0 : (size_t)n, self->as.array.size);
    clay_obj_unlock(self);
    return CLAY_VAL(result);
}

/* zip(other): [[a0, b0], [a1, b1], ...], as long as the shorter one */
static ClayValue array_zip(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_ARRAY))
        clay_raise(CLAY_VAL(clay_error_new("Array zip: argument is not an Array", "TypeError")));
    ClayObject *other = CLAY_OBJ(argv[0]);
    ClayObject *result = clay_array_new();
    arr_lock2(self, other);
    size_t n = self->as.array.size < other->as.array.size ? self->as.array.size : other->as.array.size;
    for (size_t i = 0; i < n; i++) {
        ClayObject *pair = clay_array_new();
        clay_array_append(pair, self->as.array.items[i]);
        clay_array_append(pair, other->as.array.items[i]);
        append_locked(result, CLAY_VAL(pair));   /* (takes pair's reference) */
    }
    arr_unlock2(self, other);
    return CLAY_VAL(result);
}

/* remove(value): takes out the first element equal to it (the array) */
static ClayValue array_remove(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) clay_raise_argument_error("Array remove", "missing argument");
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        int eq = array_item_equals(item, argv[0]);
        if (!eq) { ITEM_DONE(item); continue; }
        /* (== ran Clay code, and other threads may change the array: take it
         * out only if it is still there) */
        ClayValue removed = CLAY_NIL;
        int took = 0;
        clay_obj_lock(self);
        if (i < self->as.array.size && self->as.array.items[i] == item) {
            removed = self->as.array.items[i];
            memmove(&self->as.array.items[i], &self->as.array.items[i + 1],
                    (self->as.array.size - i - 1) * sizeof(ClayValue));
            self->as.array.size--;
            took = 1;
        }
        clay_obj_unlock(self);
        ITEM_DONE(item);   /* (held until here: the test above compares it) */
        if (took) clay_release_val(removed);
        break;
    }
    return CLAY_VAL(self);
}

/* clear: no elements (the array) */
static ClayValue array_clear(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    /* the old buffer is released after the array has a new one: a release may
     * run Clay code that uses the array */
    ClayValue *fresh = (ClayValue *)malloc(sizeof(ClayValue) * CLAY_ARRAY_INITIAL_CAP);
    clay_obj_lock(self);
    size_t n = self->as.array.size;
    ClayValue *old = self->as.array.items;
    self->as.array.items = fresh;
    self->as.array.capacity = CLAY_ARRAY_INITIAL_CAP;
    self->as.array.size = 0;
    clay_obj_unlock(self);
    for (size_t i = 0; i < n; i++) clay_release_val(old[i]);
    free(old);
    return CLAY_VAL(self);
}

/* Ownership of removed item transfers to caller (array's retain not released). */
static ClayValue array_removeAt(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_INT(argv[0])) return CLAY_NIL;
    intptr_t idx = clay_to_int(argv[0]);
    if (idx < 0) return CLAY_NIL;
    ClayValue removed = CLAY_NIL;
    clay_obj_lock(self);
    if ((size_t)idx < self->as.array.size) {
        removed = self->as.array.items[idx];
        memmove(&self->as.array.items[idx], &self->as.array.items[idx + 1],
                (self->as.array.size - (size_t)idx - 1) * sizeof(ClayValue));
        self->as.array.size--;
    }
    clay_obj_unlock(self);
    return removed;
}

static ClayValue array_equals(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_PTR(argv[0]) || CLAY_IS_NIL(argv[0])) return CLAY_FALSE;
    ClayObject *other = CLAY_OBJ(argv[0]);
    if (other->type != CLAY_TYPE_ARRAY) return CLAY_FALSE;
    if (self == other) return CLAY_TRUE;
    if (clay_array_size(self) != clay_array_size(other)) return CLAY_FALSE;
    ClayValue a, b;
    for (size_t i = 0; arr_item(self, i, &a); i++) {
        if (!arr_item(other, i, &b)) { ITEM_DONE(a); return CLAY_FALSE; }   /* (it changed) */
        ClayValue eq = clay_send_val(a, "==", 1, &b);
        int same = eq == CLAY_TRUE;
        clay_release_val(eq);
        ITEM_DONE(b);
        ITEM_DONE(a);
        if (!same) return CLAY_FALSE;
    }
    return CLAY_BOOL(clay_array_size(self) == clay_array_size(other));
}

static ClayValue array_neq(ClayObject *self, int argc, ClayValue *argv) {
    return array_equals(self, argc, argv) == CLAY_TRUE ? CLAY_FALSE : CLAY_TRUE;
}

static ClayValue array_flatten(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = clay_array_new();
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        if (CLAY_IS_PTR(item) && !CLAY_IS_NIL(item) &&
            CLAY_OBJ(item)->type == CLAY_TYPE_ARRAY) {
            ClayObject *inner = CLAY_OBJ(item);
            clay_obj_lock(inner);   /* (not self's: one lock at a time) */
            copy_range_locked(result, inner, 0, inner->as.array.size);
            clay_obj_unlock(inner);
        } else {
            clay_array_append(result, item);
        }
        ITEM_DONE(item);
    }
    return CLAY_VAL(result);
}

static ClayValue array_sum(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    int use_float = 0;
    intptr_t isum = 0;
    double fsum = 0.0;
    clay_obj_lock(self);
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
    clay_obj_unlock(self);
    if (use_float) return clay_float_tag((float)fsum);
    return clay_int(isum);
}

static ClayValue array_min(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    /* (the best one by index: `<` runs Clay code, so elements are read one
     * at a time) */
    size_t best_i = 0;
    ClayValue v, best;
    for (size_t i = 1; arr_item(self, i, &v); i++) {
        if (!arr_item(self, best_i, &best)) { ITEM_DONE(v); break; }
        ClayValue lt = clay_send_val(v, "<", 1, &best);
        if (lt == CLAY_TRUE) best_i = i;
        clay_release_val(lt);
        ITEM_DONE(best);
        ITEM_DONE(v);
    }
    return clay_array_at_owned(self, best_i);   /* the caller's reference (nil when empty) */
}

static ClayValue array_max(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    /* (the best one by index: `>` runs Clay code, so elements are read one
     * at a time) */
    size_t best_i = 0;
    ClayValue v, best;
    for (size_t i = 1; arr_item(self, i, &v); i++) {
        if (!arr_item(self, best_i, &best)) { ITEM_DONE(v); break; }
        ClayValue gt = clay_send_val(v, ">", 1, &best);
        if (gt == CLAY_TRUE) best_i = i;
        clay_release_val(gt);
        ITEM_DONE(best);
        ITEM_DONE(v);
    }
    return clay_array_at_owned(self, best_i);   /* the caller's reference (nil when empty) */
}

static ClayValue array_avg(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    double sum = 0.0;
    clay_obj_lock(self);
    size_t n = self->as.array.size;
    for (size_t i = 0; i < n; i++) {
        ClayValue v = self->as.array.items[i];
        if (CLAY_IS_INT(v)) sum += (double)clay_to_int(v);
        else if (CLAY_IS_FLOAT(v)) sum += (double)clay_to_float(v);
    }
    clay_obj_unlock(self);
    if (n == 0) return CLAY_NIL;
    return clay_float_tag((float)(sum / (double)n));
}

static ClayValue array_unique(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = clay_array_new();
    clay_unwind_push(result);   /* released if == raises */
    ClayValue item;
    for (size_t i = 0; arr_item(self, i, &item); i++) {
        int found = 0;
        for (size_t j = 0; j < result->as.array.size; j++) {   /* (this call's own) */
            ClayValue existing = result->as.array.items[j];
            ClayValue eq = clay_send_val(item, "==", 1, &existing);
            found = eq == CLAY_TRUE;
            clay_release_val(eq);
            if (found) break;
        }
        if (!found) clay_array_append(result, item);
        ITEM_DONE(item);
    }
    clay_unwind_pop();
    return CLAY_VAL(result);
}

static ClayValue array_pop(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    clay_obj_lock(self);
    ClayValue val = self->as.array.size ? self->as.array.items[--self->as.array.size] : CLAY_NIL;
    clay_obj_unlock(self);
    return val;   /* (the array's reference) */
}

static ClayValue array_shift(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayValue val = CLAY_NIL;
    clay_obj_lock(self);
    if (self->as.array.size) {
        val = self->as.array.items[0];
        memmove(&self->as.array.items[0], &self->as.array.items[1],
                (self->as.array.size - 1) * sizeof(ClayValue));
        self->as.array.size--;
    }
    clay_obj_unlock(self);
    return val;   /* (the array's reference) */
}

static ClayValue array_slice(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_VAL(clay_array_new());
    ClayObject *result = clay_array_new();
    clay_obj_lock(self);
    intptr_t len = (intptr_t)self->as.array.size;
    intptr_t start = CLAY_IS_INT(argv[0]) ? clay_to_int(argv[0]) : 0;
    intptr_t end = (argc > 1 && CLAY_IS_INT(argv[1])) ? clay_to_int(argv[1]) : len;
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (start < end) copy_range_locked(result, self, (size_t)start, (size_t)end);
    clay_obj_unlock(self);
    return CLAY_VAL(result);
}

/* a + b / a concat(b): a new array holding a's elements then b's */
static ClayValue array_concat(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_ARRAY)) {
        clay_raise(CLAY_VAL(clay_error_new("Array +: argument is not an Array", "TypeError")));
    }
    ClayObject *other = CLAY_OBJ(argv[0]);
    ClayObject *result = clay_array_new();
    arr_lock2(self, other);
    /* sizes read up front: other may be self */
    size_t n1 = self->as.array.size, n2 = other->as.array.size;
    copy_range_locked(result, self, 0, n1);
    copy_range_locked(result, other, 0, n2);
    arr_unlock2(self, other);
    return CLAY_VAL(result);
}

static ClayValue array_insert(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2 || !CLAY_IS_INT(argv[0])) return CLAY_VAL(self);
    intptr_t idx = clay_to_int(argv[0]);
    ClayValue val = argv[1];
    clay_retain_val(val);
    clay_obj_lock(self);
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
    self->as.array.items[idx] = val;
    self->as.array.size++;
    clay_obj_unlock(self);
    return CLAY_VAL(self);
}

static ClayValue array_setAt(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2 || !CLAY_IS_INT(argv[0])) return CLAY_VAL(self);
    intptr_t idx = clay_to_int(argv[0]);
    if (idx < 0) return CLAY_VAL(self);
    /* the new value is retained first, the old one released after (it may be
     * the same value, held only by this element) */
    ClayValue val = argv[1];
    clay_retain_val(val);
    ClayValue old = val;   /* (out of range: give the reference back) */
    clay_obj_lock(self);
    if ((size_t)idx < self->as.array.size) {
        old = self->as.array.items[idx];
        self->as.array.items[idx] = val;
    }
    clay_obj_unlock(self);
    clay_release_val(old);
    return CLAY_VAL(self);
}

/* parallelMap: uses clay_parallel_map from thread.c */
extern ClayValue clay_parallel_map(ClayObject *arr, ClayObject *block);

static ClayValue array_parallel_map(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0]) || CLAY_IS_NIL(argv[0]) ||
        argv[0] == CLAY_TRUE || argv[0] == CLAY_FALSE)
        clay_raise_argument_error("parallelMap", "expects a block");
    if (clay_array_size(self) == 0) return CLAY_VAL(clay_array_new());
    return clay_parallel_map(self, CLAY_OBJ(argv[0]));
}

void clay_array_init_methods(ClayObject *proto) {
    clay_set_method_n(proto, "append", array_append, 1);
    clay_set_method_n(proto, "push", array_append, 1);
    clay_set_method_n(proto, "at", array_at, 1);
    clay_set_method_n(proto, "size", array_size, 0);
    clay_set_method_n(proto, "length", array_size, 0);
    clay_set_method_n(proto, "isEmpty", array_isEmpty, 0);
    clay_set_method_n(proto, "each", array_each, 1);
    clay_set_method_n(proto, "map", array_map, 1);
    clay_set_method_n(proto, "filter", array_filter, 1);
    clay_set_method_n(proto, "reduce", array_reduce, 2);
    clay_set_method_n(proto, "find", array_find, 1);
    clay_set_method_n(proto, "contains", array_contains, 1);
    clay_set_method_n(proto, "indexOf", array_indexOf, 1);
    clay_set_method_n(proto, "first", array_first, 0);
    clay_set_method_n(proto, "last", array_last, 0);
    clay_set_method_n(proto, "reverse", array_reverse, 0);
    clay_set_method_n(proto, "sort", array_sort, 1);
    clay_set_method_n(proto, "join", array_join, 1);
    clay_set_method_n(proto, "removeAt", array_removeAt, 1);
    clay_set_method_n(proto, "toString", array_toString, 0);
    clay_set_method_n(proto, "==", array_equals, 1);
    clay_set_method_n(proto, "!=", array_neq, 1);
    clay_set_method_n(proto, "flatten", array_flatten, 0);
    clay_set_method_n(proto, "sum", array_sum, 0);
    clay_set_method_n(proto, "min", array_min, 0);
    clay_set_method_n(proto, "max", array_max, 0);
    clay_set_method_n(proto, "avg", array_avg, 0);
    clay_set_method_n(proto, "unique", array_unique, 0);
    clay_set_method_n(proto, "pop", array_pop, 0);
    clay_set_method_n(proto, "shift", array_shift, 0);
    clay_set_method_n(proto, "slice", array_slice, 2);
    clay_set_method_n(proto, "+", array_concat, 1);
    clay_set_method_n(proto, "concat", array_concat, 1);
    clay_set_method_n(proto, "insert", array_insert, 2);
    clay_set_method_n(proto, "setAt", array_setAt, 2);
    clay_set_method_n(proto, "parallelMap", array_parallel_map, 1);
    clay_set_method_n(proto, "any", array_any, 1);
    clay_set_method_n(proto, "all", array_all, 1);
    clay_set_method_n(proto, "count", array_count, 1);
    clay_set_method_n(proto, "reject", array_reject, 1);
    clay_set_method_n(proto, "flatMap", array_flatMap, 1);
    clay_set_method_n(proto, "partition", array_partition, 1);
    clay_set_method_n(proto, "sortBy", array_sortBy, 1);
    clay_set_method_n(proto, "minBy", array_minBy, 1);
    clay_set_method_n(proto, "maxBy", array_maxBy, 1);
    clay_set_method_n(proto, "take", array_take, 1);
    clay_set_method_n(proto, "drop", array_drop, 1);
    clay_set_method_n(proto, "zip", array_zip, 1);
    clay_set_method_n(proto, "remove", array_remove, 1);
    clay_set_method_n(proto, "clear", array_clear, 0);
}
