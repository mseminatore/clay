/*
 * range.c - Range object implementation
 */
#include "clay.h"
#include "range.h"

ClayObject *clay_range_new(intptr_t start, intptr_t end, intptr_t step) {
    ClayObject *obj = clay_object_new();
    obj->parent = clay_Range;
    if (clay_Range) clay_retain(clay_Range);
    clay_set_slot(obj, "_start", clay_int(start));
    clay_set_slot(obj, "_end", clay_int(end));
    clay_set_slot(obj, "_step", clay_int(step));
    return obj;
}

intptr_t clay_range_bound(ClayValue v) {
    if (CLAY_IS_INT(v)) return clay_to_int(v);
    char msg[160];
    const char *what = CLAY_IS_NIL(v) ? "nil" : CLAY_IS_TAGGED_FLOAT(v) ? "Float"
                     : clay_type_name(CLAY_OBJ(v));
    snprintf(msg, sizeof(msg), "a range needs integer bounds, not %s", what);
    clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    return 0;
}

static void range_read_slots(ClayObject *self, intptr_t *start, intptr_t *end, intptr_t *step) {
    ClayValue sv = clay_get_slot(self, "_start");
    *start = CLAY_IS_INT(sv) ? clay_to_int(sv) : 0;
    ClayValue ev = clay_get_slot(self, "_end");
    *end = CLAY_IS_INT(ev) ? clay_to_int(ev) : 0;
    ClayValue tv = clay_get_slot(self, "_step");
    *step = CLAY_IS_INT(tv) ? clay_to_int(tv) : 1;
}

static ClayValue range_each(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    if (step == 0) return CLAY_VAL(self);

    for (intptr_t i = start; step > 0 ? i <= end : i >= end; i += step) {
        ClayValue arg = clay_int(i);
        ClayTryFrame _tf;
        if (clay_try_push(&_tf) == 0) {
            ClayValue ret = clay_send(CLAY_OBJ(argv[0]), "value", 1, &arg);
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

static ClayValue range_map(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    ClayObject *result = clay_array_new();
    if (step == 0) return CLAY_VAL(result);
    clay_unwind_push(result);   /* released if the block raises or returns */

    for (intptr_t i = start; step > 0 ? i <= end : i >= end; i += step) {
        ClayValue arg = clay_int(i);
        ClayValue mapped = clay_send(CLAY_OBJ(argv[0]), "value", 1, &arg);
        clay_array_append(result, mapped);
        clay_release_val(mapped);
    }
    clay_unwind_pop();
    return CLAY_VAL(result);
}

static ClayValue range_filter(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    ClayObject *result = clay_array_new();
    if (step == 0) return CLAY_VAL(result);
    clay_unwind_push(result);   /* released if the block raises or returns */

    for (intptr_t i = start; step > 0 ? i <= end : i >= end; i += step) {
        ClayValue arg = clay_int(i);
        ClayValue test = clay_send(CLAY_OBJ(argv[0]), "value", 1, &arg);
        if (CLAY_IS_TRUTHY(test)) {
            clay_array_append(result, arg);
        }
        clay_release_val(test);
    }
    clay_unwind_pop();
    return CLAY_VAL(result);
}

static ClayValue range_contains(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_INT(argv[0])) return CLAY_FALSE;
    intptr_t val = clay_to_int(argv[0]);
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    if (step == 0) return CLAY_FALSE;

    if (step > 0) {
        if (val < start || val > end) return CLAY_FALSE;
    } else {
        if (val > start || val < end) return CLAY_FALSE;
    }
    if ((val - start) % step != 0) return CLAY_FALSE;
    return CLAY_TRUE;
}

static ClayValue range_toArray(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    ClayObject *result = clay_array_new();
    if (step == 0) return CLAY_VAL(result);

    for (intptr_t i = start; step > 0 ? i <= end : i >= end; i += step) {
        clay_array_append(result, clay_int(i));
    }
    return CLAY_VAL(result);
}

static ClayValue range_size(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    if (step == 0) return clay_int(0);
    intptr_t diff = end - start;
    if ((step > 0 && diff < 0) || (step < 0 && diff > 0)) return clay_int(0);
    return clay_int(diff / step + 1);
}

static ClayValue range_toString(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    char buf[128];
    if (step == 1) {
        snprintf(buf, sizeof(buf), "%td..%td", start, end);
    } else {
        snprintf(buf, sizeof(buf), "%td..%td step %td", start, end, step);
    }
    return CLAY_VAL(clay_string_new(buf));
}

static ClayValue range_step(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t new_step = clay_arg_integer(argc, argv, 0, "Range step");
    if (new_step == 0) clay_raise_argument_error("Range step", "step must not be 0");
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    (void)step;
    return CLAY_VAL(clay_range_new(start, end, new_step));
}

static ClayValue range_reverse(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    intptr_t start, end, step;
    range_read_slots(self, &start, &end, &step);
    return CLAY_VAL(clay_range_new(end, start, -step));
}

static ClayValue range_start(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayValue sv = clay_get_slot(self, "_start");
    return CLAY_IS_INT(sv) ? sv : clay_int(0);
}

static ClayValue range_end(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayValue ev = clay_get_slot(self, "_end");
    return CLAY_IS_INT(ev) ? ev : clay_int(0);
}

void clay_range_init_methods(ClayObject *proto) {
    clay_set_method_n(proto, "each", range_each, 1);
    clay_set_method_n(proto, "map", range_map, 1);
    clay_set_method_n(proto, "filter", range_filter, 1);
    clay_set_method_n(proto, "contains", range_contains, 1);
    clay_set_method_n(proto, "toArray", range_toArray, 0);
    clay_set_method_n(proto, "size", range_size, 0);
    clay_set_method_n(proto, "toString", range_toString, 0);
    clay_set_method_n(proto, "step", range_step, 1);
    clay_set_method_n(proto, "reverse", range_reverse, 0);
    clay_set_method_n(proto, "start", range_start, 0);
    clay_set_method_n(proto, "end", range_end, 0);
}
