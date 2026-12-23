/*
 * number.c - Number methods (integers and floats)
 *
 * Integers are tagged values: (v & 3) == 1, value in upper bits.
 * Floats are tagged values: (v & 3) == 3, IEEE 754 bits in upper word.
 * These methods are registered on the Number prototype and
 * dispatched when clay_send detects a tagged int/float receiver.
 * The "self" pointer is a wrapper clone with _value slot for tagged dispatch.
 */
#include "clay.h"
#include <math.h>

/* Float constructor — returns tagged float (no heap allocation) */
ClayObject *clay_float_new(float v) {
    /* Legacy API returns ClayObject*, but we cast the tagged value.
     * Callers typically wrap with CLAY_VAL() anyway. */
    return (ClayObject *)(uintptr_t)clay_float_tag(v);
}

/* Format a float as the shortest decimal that reads back as the same 32-bit
 * value (at most 9 significant digits), in %g style: 0.1 → "0.1",
 * 1000000.125 → "1000000.1", 16777216 → "16777216", 3.0 → "3". */
void clay_format_float(float f, char *buf, size_t sz) {
    if (f != f) { snprintf(buf, sz, "nan"); return; }
    if (f > 3.4028235e38f) { snprintf(buf, sz, "inf"); return; }
    if (f < -3.4028235e38f) { snprintf(buf, sz, "-inf"); return; }
    int prec = 1;
    for (; prec <= 9; prec++) {
        snprintf(buf, sz, "%.*g", prec, (double)f);
        if (strtof(buf, NULL) == f) break;
    }
    if (prec > 9) prec = 9;
    /* %g switches to exponent form once the decimal exponent reaches the
     * precision (50 at precision 1 is "5e+01"); for values below 1e9 widen the
     * precision so they print in plain notation instead ("50", "1000000"). */
    if (f != 0.0f) {
        float a = f < 0 ? -f : f;
        int exp10 = (int)floor(log10((double)a));
        if (exp10 >= prec && exp10 < 9) {
            prec = exp10 + 1;
            snprintf(buf, sz, "%.*g", prec, (double)f);
        }
    }
}

float clay_to_float(ClayValue v) {
    if (CLAY_IS_TAGGED_FLOAT(v)) return clay_float_untag(v);
    if (CLAY_IS_INT(v)) return (float)clay_to_int(v);
    if (CLAY_IS_PTR(v) && !CLAY_IS_NIL(v) && CLAY_OBJ(v)->type == CLAY_TYPE_FLOAT)
        return CLAY_OBJ(v)->as.number_float.value;
    return 0.0f;
}

/* For tagged int dispatch, self->parent is Number prototype.
 * We store the actual int value in a slot named "_value". */

static intptr_t self_int_value(ClayObject *self) {
    if (self->type == CLAY_TYPE_FLOAT) return clay_float_to_int(self->as.number_float.value);
    ClayValue v = clay_get_slot(self, "_value");
    if (CLAY_IS_TAGGED_FLOAT(v)) return clay_float_to_int(clay_float_untag(v));
    return clay_to_int(v);
}

static float self_float_value(ClayObject *self) {
    if (self->type == CLAY_TYPE_FLOAT) return self->as.number_float.value;
    ClayValue v = clay_get_slot(self, "_value");
    if (CLAY_IS_TAGGED_FLOAT(v)) return clay_float_untag(v);
    return (float)clay_to_int(v);
}

static int is_float_arg(ClayObject *self, int argc, ClayValue *argv) {
    if (self->type == CLAY_TYPE_FLOAT) return 1;
    /* Check _value slot for tagged float */
    ClayValue sv = clay_get_slot(self, "_value");
    if (CLAY_IS_TAGGED_FLOAT(sv)) return 1;
    if (argc > 0 && CLAY_IS_FLOAT(argv[0])) return 1;
    return 0;
}

static float arg_float_value(int argc, ClayValue *argv) {
    if (argc < 1) return 0.0f;
    return clay_to_float(argv[0]);
}

/* Unwrap a numeric argument (tagged int/float, boxed float, or a tagged-dispatch
 * wrapper carrying _value) to an integer. Returns 0 if v is not a number. */
static int arg_int(ClayValue v, intptr_t *out) {
    if (CLAY_IS_INT(v)) { *out = clay_to_int(v); return 1; }
    if (CLAY_IS_TAGGED_FLOAT(v)) { *out = clay_float_to_int(clay_float_untag(v)); return 1; }
    if (!CLAY_IS_OBJ(v)) return 0;
    ClayObject *o = CLAY_OBJ(v);
    if (o->type == CLAY_TYPE_FLOAT) { *out = clay_float_to_int(o->as.number_float.value); return 1; }
    if (o->parent != clay_Number && o != clay_Number) return 0;
    ClayValue inner = clay_get_slot(o, "_value");
    if (CLAY_IS_INT(inner)) { *out = clay_to_int(inner); return 1; }
    if (CLAY_IS_TAGGED_FLOAT(inner)) { *out = clay_float_to_int(clay_float_untag(inner)); return 1; }
    return 0;
}

/* Float argument for arithmetic/ordering: raises TypeError for non-numbers */
static float arg_float_or_raise(ClayValue v, const char *op) {
    intptr_t ignored;
    if (!arg_int(v, &ignored)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Number %s: argument is not a Number", op);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    return clay_to_float(v);
}

/* Integer argument for arithmetic/ordering: raises TypeError for non-numbers */
static intptr_t arg_int_or_raise(ClayValue v, const char *op) {
    intptr_t n = 0;
    if (!arg_int(v, &n)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Number %s: argument is not a Number", op);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    return n;
}

static ClayValue number_add(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return clay_int(self_int_value(self));
    if (is_float_arg(self, argc, argv)) {
        return clay_float_tag(self_float_value(self) + arg_float_or_raise(argv[0], "+"));
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], "+");
    return clay_int(a + b);
}

static ClayValue number_sub(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return clay_int(-self_int_value(self));
    if (is_float_arg(self, argc, argv)) {
        return clay_float_tag(self_float_value(self) - arg_float_or_raise(argv[0], "-"));
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], "-");
    return clay_int(a - b);
}

static ClayValue number_mul(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return clay_int(0);
    if (is_float_arg(self, argc, argv)) {
        return clay_float_tag(self_float_value(self) * arg_float_or_raise(argv[0], "*"));
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], "*");
    return clay_int(clay_int_mul(a, b));
}

static ClayValue number_div(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return clay_int(0);
    if (is_float_arg(self, argc, argv)) {
        float b = arg_float_or_raise(argv[0], "/");
        /* Float division follows IEEE 754 (x / 0.0 is inf or nan); only
         * integer division by zero raises DivisionByZero */
        return clay_float_tag(self_float_value(self) / b);
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], "/");
    if (b == 0) {
        clay_raise(CLAY_VAL(clay_error_new("division by zero", "DivisionByZero")));
    }
    return clay_int(a / b);
}

static ClayValue number_mod(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return clay_int(0);
    if (is_float_arg(self, argc, argv)) {
        float b = arg_float_or_raise(argv[0], "%");
        /* IEEE 754, like float division: fmodf(x, 0) is nan */
        return clay_float_tag(fmodf(self_float_value(self), b));
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], "%");
    if (b == 0) {
        clay_raise(CLAY_VAL(clay_error_new("modulo by zero", "DivisionByZero")));
    }
    return clay_int(a % b);
}

/* --- Bitwise operators (integers only; floats raise TypeError) --- */

static void bit_operands(ClayObject *self, int argc, ClayValue *argv, const char *op,
                         intptr_t *a, intptr_t *b) {
    if (argc < 1 || is_float_arg(self, argc, argv)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Number %s: operands must be integers", op);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    *a = self_int_value(self);
    *b = arg_int_or_raise(argv[0], op);
}

static ClayValue number_bitand(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t a, b;
    bit_operands(self, argc, argv, "&", &a, &b);
    return clay_int(a & b);
}

static ClayValue number_bitor(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t a, b;
    bit_operands(self, argc, argv, "|", &a, &b);
    return clay_int(a | b);
}

static ClayValue number_bitxor(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t a, b;
    bit_operands(self, argc, argv, "^", &a, &b);
    return clay_int(a ^ b);
}

static ClayValue number_bitnot(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (is_float_arg(self, 0, NULL)) {
        clay_raise(CLAY_VAL(clay_error_new("Number bitNot: receiver must be an integer", "TypeError")));
    }
    return clay_int(~self_int_value(self));
}

/* a << n: raises OverflowError if the result leaves the 62-bit range */
static ClayValue number_shl(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t a, n;
    bit_operands(self, argc, argv, "<<", &a, &n);
    if (n < 0) clay_raise(CLAY_VAL(clay_error_new("negative shift count", "RuntimeError")));
    if (a == 0) return clay_int(0);
    if (n >= 62) clay_raise_overflow();
    /* multiply instead of shifting a negative value (undefined in C99); the
     * checked product raises OverflowError past 62 bits */
    return clay_int(clay_int_mul(a, (intptr_t)1 << n));
}

/* a >> n: arithmetic (sign-propagating) shift */
static ClayValue number_shr(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t a, n;
    bit_operands(self, argc, argv, ">>", &a, &n);
    if (n < 0) clay_raise(CLAY_VAL(clay_error_new("negative shift count", "RuntimeError")));
    if (n >= 62) return clay_int(a < 0 ? -1 : 0);
    return clay_int(a < 0 ? ~(~a >> n) : a >> n);
}

static ClayValue number_lt(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_FALSE;
    if (is_float_arg(self, argc, argv)) {
        return CLAY_BOOL(self_float_value(self) < arg_float_or_raise(argv[0], "<"));
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], "<");
    return CLAY_BOOL(a < b);
}

static ClayValue number_gt(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_FALSE;
    if (is_float_arg(self, argc, argv)) {
        return CLAY_BOOL(self_float_value(self) > arg_float_or_raise(argv[0], ">"));
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], ">");
    return CLAY_BOOL(a > b);
}

static ClayValue number_eq(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_FALSE;
    intptr_t b;
    if (!arg_int(argv[0], &b)) return CLAY_FALSE;  /* not a number: never equal */
    if (is_float_arg(self, argc, argv)) {
        return CLAY_BOOL(self_float_value(self) == arg_float_value(argc, argv));
    }
    intptr_t a = self_int_value(self);
    return CLAY_BOOL(a == b);
}

static ClayValue number_lte(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_FALSE;
    if (is_float_arg(self, argc, argv)) {
        return CLAY_BOOL(self_float_value(self) <= arg_float_or_raise(argv[0], "<="));
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], "<=");
    return CLAY_BOOL(a <= b);
}

static ClayValue number_gte(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_FALSE;
    if (is_float_arg(self, argc, argv)) {
        return CLAY_BOOL(self_float_value(self) >= arg_float_or_raise(argv[0], ">="));
    }
    intptr_t a = self_int_value(self);
    intptr_t b = arg_int_or_raise(argv[0], ">=");
    return CLAY_BOOL(a >= b);
}

static ClayValue number_neq(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_TRUE;
    intptr_t b;
    if (!arg_int(argv[0], &b)) return CLAY_TRUE;  /* not a number: never equal */
    if (is_float_arg(self, argc, argv)) {
        return CLAY_BOOL(self_float_value(self) != arg_float_value(argc, argv));
    }
    intptr_t a = self_int_value(self);
    return CLAY_BOOL(a != b);
}

/* toString / toString(base): an integer in base 2..36 (lower-case digits, a
 * leading '-' when negative); a float only in base 10 */
static ClayValue number_toString(ClayObject *self, int argc, ClayValue *argv) {
    char buf[80];
    intptr_t base = 10;
    if (argc > 0 && !CLAY_IS_NIL(argv[0])) {
        base = clay_arg_integer(argc, argv, 0, "Number toString");
        if (base < 2 || base > 36) clay_raise_argument_error("Number toString", "the base must be 2 to 36");
        if (base != 10 && is_float_arg(self, 0, NULL))
            clay_raise_argument_error("Number toString", "only an integer can be shown in another base");
    }
    if (base != 10) {
        long long v = (long long)self_int_value(self);
        unsigned long long u = v < 0 ? 0ULL - (unsigned long long)v : (unsigned long long)v;
        char *p = buf + sizeof(buf) - 1;
        *p = '\0';
        do { *--p = "0123456789abcdefghijklmnopqrstuvwxyz"[u % (unsigned long long)base]; u /= (unsigned long long)base; } while (u);
        if (v < 0) *--p = '-';
        return CLAY_VAL(clay_string_new(p));
    }
    if (is_float_arg(self, 0, NULL)) {
        clay_format_float(self_float_value(self), buf, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "%lld", (long long)self_int_value(self));
    }
    return CLAY_VAL(clay_string_new(buf));
}

static ClayValue number_println(ClayObject *self, int argc, ClayValue *argv) {
    (void)argv;
    if (argc > 0) clay_raise_argument_error("println",
        "takes no arguments — it prints the receiver (to print a value, use Console println(value))");

    char buf[64];
    if (is_float_arg(self, 0, NULL)) {
        clay_format_float(self_float_value(self), buf, sizeof(buf) - 1);
        strcat(buf, "\n");
    } else {
        snprintf(buf, sizeof(buf), "%lld\n", (long long)self_int_value(self));
    }
    if (clay_output_fn) {
        clay_output_fn(buf);
    } else {
        fputs(buf, stdout);
    }
    return CLAY_VAL(self);
}

static ClayValue number_toFloat(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_float_tag(self_float_value(self));
}

static ClayValue number_toInt(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_int(self_int_value(self));
}

static ClayValue number_abs(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (is_float_arg(self, 0, NULL)) {
        float v = self_float_value(self);
        return clay_float_tag(v < 0 ? -v : v);
    }
    intptr_t v = self_int_value(self);
    return clay_int(v < 0 ? -v : v);
}

/* The receiver as a plain number value (tagged int or tagged float) */
static ClayValue self_number(ClayObject *self) {
    if (is_float_arg(self, 0, NULL)) return clay_float_tag(self_float_value(self));
    return clay_int(self_int_value(self));
}

ClayValue clay_math_clamp(ClayValue n, ClayValue lo, ClayValue hi, const char *who);
ClayValue clay_math_lerp(ClayValue a, ClayValue b, ClayValue t);
ClayValue clay_math_sign(ClayValue n);

/* 15 clamp(0, 10) → 10 */
static ClayValue number_clamp(ClayObject *self, int argc, ClayValue *argv) {
    clay_arg_float(argc, argv, 0, "Number clamp");
    clay_arg_float(argc, argv, 1, "Number clamp");
    ClayValue n = self_number(self);
    ClayValue r = clay_math_clamp(n, argv[0], argv[1], "Number clamp");
    return r;
}

/* 0 lerp(10, 0.25) → 2.5 */
static ClayValue number_lerp(ClayObject *self, int argc, ClayValue *argv) {
    clay_arg_float(argc, argv, 0, "Number lerp");
    clay_arg_float(argc, argv, 1, "Number lerp");
    return clay_math_lerp(self_number(self), argv[0], argv[1]);
}

/* -3 sign → -1 */
static ClayValue number_sign(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_math_sign(self_number(self));
}

/* 5 negated → -5 (the VM inlines this; native code calls it) */
static ClayValue number_negated(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (is_float_arg(self, 0, NULL)) return clay_float_tag(-self_float_value(self));
    return clay_int(-self_int_value(self));
}

ClayValue clay_negate(ClayValue v) {
    if (CLAY_IS_INT(v)) return clay_int(-clay_to_int(v));     /* raises past 62 bits */
    if (CLAY_IS_TAGGED_FLOAT(v)) return clay_float_tag(-clay_float_untag(v));
    return clay_send_owned(v, "negated", 0, NULL);
}

static ClayValue number_times(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;
    intptr_t n = self_int_value(self);
    ClayValue result = CLAY_NIL;
    int uw = clay_uw_mark();
    clay_uw_var(&result);       /* released if the block raises or returns */
    for (intptr_t i = 0; i < n; i++) {
        ClayValue arg = clay_int(i);
        ClayTryFrame _tf;
        if (clay_try_push(&_tf) == 0) {
            ClayValue new_result = clay_send(CLAY_OBJ(argv[0]), "value", 1, &arg);
            clay_release_val(result);
            result = new_result;
            clay_try_pop();
        } else {
            ClayValue err = clay_error_stack.current_error;
            int sig = clay_loop_signal(err);
            if (sig == CLAY_SIGNAL_BREAK) { clay_uw_reset(uw); return result; }
            if (sig == CLAY_SIGNAL_CONTINUE) continue;
            clay_raise(err);
        }
    }
    clay_uw_reset(uw);
    return result;
}

intptr_t clay_times_count(ClayValue recv) {
    if (CLAY_IS_INT(recv)) return clay_to_int(recv);
    if (CLAY_IS_TAGGED_FLOAT(recv)) return clay_float_to_int(clay_float_untag(recv));
    ClayMethod *m = (CLAY_IS_OBJ(recv) && recv != CLAY_TRUE && recv != CLAY_FALSE)
                    ? clay_cached_lookup(CLAY_OBJ(recv), "times") : NULL;
    if (m && m->func == number_times) return self_int_value(CLAY_OBJ(recv));
    if (!m) {
        ClayValue none = CLAY_NIL;
        clay_send_val(recv, "times", 1, &none);   /* raises "does not understand" */
    }
    clay_raise(CLAY_VAL(clay_error_new("times with a block literal needs a number "
                                       "(the block is run in place, not sent)", "TypeError")));
    return 0;
}

/* --- Rounding, tests and formatting --- */

/* round / floor / ceil: an integer (an integer receiver is itself) */
static ClayValue number_round_with(ClayObject *self, float (*fn)(float)) {
    if (!is_float_arg(self, 0, NULL)) return clay_int(self_int_value(self));
    return clay_int(clay_float_to_int(fn(self_float_value(self))));
}

static ClayValue number_round(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return number_round_with(self, roundf);
}

static ClayValue number_floor(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return number_round_with(self, floorf);
}

static ClayValue number_ceil(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return number_round_with(self, ceilf);
}

static ClayValue number_sqrt(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_float_tag(sqrtf(self_float_value(self)));
}

/* isInteger / isFloat: which kind of number it is (2.0 is a float) */
static ClayValue number_isInteger(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(!is_float_arg(self, 0, NULL));
}

static ClayValue number_isFloat(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(is_float_arg(self, 0, NULL));
}

static intptr_t parity_value(ClayObject *self, const char *who) {
    if (is_float_arg(self, 0, NULL)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Number %s: only an integer is even or odd", who);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    return self_int_value(self);
}

static ClayValue number_isEven(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(parity_value(self, "isEven") % 2 == 0);
}

static ClayValue number_isOdd(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(parity_value(self, "isOdd") % 2 != 0);
}

/* between(lo, hi): lo <= self <= hi */
static ClayValue number_between(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2) clay_raise_argument_error("Number between", "takes two arguments: between(lo, hi)");
    ClayValue me = is_float_arg(self, 0, NULL) ? clay_float_tag(self_float_value(self))
                                               : clay_int(self_int_value(self));
    ClayValue lo = clay_send_val(me, ">=", 1, &argv[0]);
    if (lo != CLAY_TRUE) { clay_release_val(lo); return CLAY_FALSE; }
    ClayValue hi = clay_send_val(me, "<=", 1, &argv[1]);
    int r = hi == CLAY_TRUE;
    clay_release_val(hi);
    return CLAY_BOOL(r);
}

/* toFixed(n): the text with n digits after the point (0 to 20). A float is
 * rounded from its shortest text (1.005 toFixed(2) is "1.01", as it reads),
 * half away from zero; nan and inf are as toString shows them. */
static ClayValue number_toFixed(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t n = clay_arg_integer(argc, argv, 0, "Number toFixed");
    if (n < 0 || n > 20) clay_raise_argument_error("Number toFixed", "the number of digits must be 0 to 20");
    char out[128];
    if (!is_float_arg(self, 0, NULL)) {
        int k = snprintf(out, sizeof(out), "%lld", (long long)self_int_value(self));
        if (n > 0) { out[k++] = '.'; memset(out + k, '0', (size_t)n); k += (int)n; out[k] = '\0'; }
        return CLAY_VAL(clay_string_new(out));
    }
    float f = self_float_value(self);
    char s[64];
    clay_format_float(f, s, sizeof(s));
    if (f != f || strchr(s, 'i')) return CLAY_VAL(clay_string_new(s));      /* nan, inf */
    if (strchr(s, 'e')) {                    /* beyond 1e9: no short text to round */
        snprintf(out, sizeof(out), "%.*f", (int)n, (double)f);
        return CLAY_VAL(clay_string_new(out));
    }
    /* digits of the shortest text, the point after `whole` of them */
    const char *p = s;
    int neg = *p == '-';
    if (neg) p++;
    char digits[96];
    int nd = 0, whole = 0, seen_point = 0;
    for (; *p; p++) {
        if (*p == '.') { seen_point = 1; continue; }
        digits[nd++] = *p;
        if (!seen_point) whole++;
    }
    int keep = whole + (int)n;               /* digits that stay */
    while (nd < keep) digits[nd++] = '0';
    int up = nd > keep && digits[keep] >= '5';
    nd = keep;
    if (up) {                                /* add one at the last kept digit */
        int i = nd - 1;
        while (i >= 0 && digits[i] == '9') digits[i--] = '0';
        if (i >= 0) digits[i]++;
        else { memmove(digits + 1, digits, (size_t)nd); digits[0] = '1'; nd++; whole++; }
    }
    int zero = 1;
    for (int i = 0; i < nd; i++) if (digits[i] != '0') zero = 0;
    int k = 0;
    if (neg && !zero) out[k++] = '-';
    if (whole == 0) out[k++] = '0';
    for (int i = 0; i < nd; i++) {
        if (i == whole) out[k++] = '.';
        out[k++] = digits[i];
    }
    out[k] = '\0';
    return CLAY_VAL(clay_string_new(out));
}

void clay_number_init_methods(ClayObject *proto) {
    clay_set_method_n(proto, "round", number_round, 0);
    clay_set_method_n(proto, "floor", number_floor, 0);
    clay_set_method_n(proto, "ceil", number_ceil, 0);
    clay_set_method_n(proto, "sqrt", number_sqrt, 0);
    clay_set_method_n(proto, "isInteger", number_isInteger, 0);
    clay_set_method_n(proto, "isFloat", number_isFloat, 0);
    clay_set_method_n(proto, "isEven", number_isEven, 0);
    clay_set_method_n(proto, "isOdd", number_isOdd, 0);
    clay_set_method_n(proto, "between", number_between, 2);
    clay_set_method_n(proto, "toFixed", number_toFixed, 1);
    clay_set_method_n(proto, "+", number_add, 1);
    clay_set_method_n(proto, "-", number_sub, 1);
    clay_set_method_n(proto, "*", number_mul, 1);
    clay_set_method_n(proto, "/", number_div, 1);
    clay_set_method_n(proto, "%", number_mod, 1);
    clay_set_method_n(proto, "&", number_bitand, 1);
    clay_set_method_n(proto, "|", number_bitor, 1);
    clay_set_method_n(proto, "^", number_bitxor, 1);
    clay_set_method_n(proto, "<<", number_shl, 1);
    clay_set_method_n(proto, ">>", number_shr, 1);
    clay_set_method_n(proto, "bitNot", number_bitnot, 0);
    clay_set_method_n(proto, "<", number_lt, 1);
    clay_set_method_n(proto, ">", number_gt, 1);
    clay_set_method_n(proto, "<=", number_lte, 1);
    clay_set_method_n(proto, ">=", number_gte, 1);
    clay_set_method_n(proto, "==", number_eq, 1);
    clay_set_method_n(proto, "!=", number_neq, 1);
    clay_set_method_n(proto, "toString", number_toString, 1);
    clay_set_method_n(proto, "println", number_println, 1);
    clay_set_method_n(proto, "toFloat", number_toFloat, 0);
    clay_set_method_n(proto, "toInt", number_toInt, 0);
    clay_set_method_n(proto, "abs", number_abs, 0);
    clay_set_method_n(proto, "clamp", number_clamp, 2);
    clay_set_method_n(proto, "lerp", number_lerp, 2);
    clay_set_method_n(proto, "sign", number_sign, 0);
    clay_set_method_n(proto, "negated", number_negated, 0);
    clay_set_method_n(proto, "times", number_times, 1);
}
