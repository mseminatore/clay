/*
 * string.c - String object implementation
 */
#include "clay.h"
#include "range.h"
#include <ctype.h>
#include <errno.h>

ClayObject *clay_string_new(const char *str) {
    return clay_string_new_len(str, strlen(str));
}

ClayObject *clay_string_new_len(const char *str, size_t len) {
    ClayObject *obj = clay_object_new();
    obj->type = CLAY_TYPE_STRING;
    obj->parent = clay_String;
    if (clay_String) clay_retain(clay_String);
    obj->as.string.data = (char *)malloc(len + 1);
    memcpy(obj->as.string.data, str, len);
    obj->as.string.data[len] = '\0';
    obj->as.string.length = len;
    return obj;
}

/* Allocate a string object with an uninitialized buffer of given length.
 * Caller must fill data and NUL-terminate before use. */
static ClayObject *string_new_prealloc(size_t len) {
    ClayObject *obj = clay_object_new();
    obj->type = CLAY_TYPE_STRING;
    obj->parent = clay_String;
    if (clay_String) clay_retain(clay_String);
    obj->as.string.data = (char *)malloc(len + 1);
    obj->as.string.length = len;
    return obj;
}

const char *clay_string_data(ClayObject *obj) {
    /* Callers commonly pass CLAY_OBJ(argv[i]) straight through; if the
     * argument is a tagged int/float that "pointer" must not be dereferenced. */
    if (!CLAY_IS_PTR((ClayValue)(uintptr_t)obj)) {
        clay_raise(CLAY_VAL(clay_error_new("expected a String argument, got a Number",
                                           "TypeError")));
        return "";
    }
    if (obj && obj->type == CLAY_TYPE_STRING) {
        return obj->as.string.data;
    }
    return "";
}

/* --- String methods --- */

static ClayValue string_println(ClayObject *self, int argc, ClayValue *argv) {
    (void)argv;
    if (argc > 0) clay_raise_argument_error("println",
        "takes no arguments — it prints the receiver (to print a value, use Console println(value))");

    if (clay_output_fn) {
        /* Send the full string (no fixed buffer — long lines must not be cut) */
        clay_output_fn(self->as.string.data);
        clay_output_fn("\n");
    } else {
        printf("%s\n", self->as.string.data);
    }
    return CLAY_VAL(self);
}

static ClayValue string_print(ClayObject *self, int argc, ClayValue *argv) {
    (void)argv;
    if (argc > 0) clay_raise_argument_error("print",
        "takes no arguments — it prints the receiver (to print a value, use Console print(value))");

    if (clay_output_fn) {
        clay_output_fn(self->as.string.data);
    } else {
        printf("%s", self->as.string.data);
    }
    return CLAY_VAL(self);
}

static ClayValue string_length(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_int((intptr_t)self->as.string.length);
}

static ClayValue string_toString(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_VAL(self);   /* the receiver: borrowed */
}

static ClayValue string_concat(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_VAL(self);   /* the receiver: borrowed */

    /* Convert argument to string via toString */
    if (CLAY_IS_INT(argv[0])) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", (long long)clay_to_int(argv[0]));
        size_t buf_len = strlen(buf);
        size_t new_len = self->as.string.length + buf_len;
        ClayObject *result = string_new_prealloc(new_len);
        memcpy(result->as.string.data, self->as.string.data, self->as.string.length);
        memcpy(result->as.string.data + self->as.string.length, buf, buf_len);
        result->as.string.data[new_len] = '\0';
        return CLAY_VAL(result);
    }

    ClayObject *other;
    ClayValue other_val;
    if (CLAY_IS_PTR(argv[0]) && !CLAY_IS_NIL(argv[0])) {
        other_val = clay_send_owned(argv[0], "toString", 0, NULL);
        other = CLAY_OBJ(other_val);
    } else {
        other = clay_string_new("nil");
        other_val = CLAY_VAL(other);
    }

    size_t new_len = self->as.string.length + other->as.string.length;
    ClayObject *result = string_new_prealloc(new_len);
    memcpy(result->as.string.data, self->as.string.data, self->as.string.length);
    memcpy(result->as.string.data + self->as.string.length, other->as.string.data, other->as.string.length);
    result->as.string.data[new_len] = '\0';
    clay_release(CLAY_OBJ(other_val));
    return CLAY_VAL(result);
}

/* Same bytes, embedded NULs included */
static int string_same(ClayObject *a, ClayObject *b) {
    return a->as.string.length == b->as.string.length &&
           memcmp(a->as.string.data, b->as.string.data, a->as.string.length) == 0;
}

static ClayValue string_equals(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return CLAY_FALSE;
    ClayObject *other = CLAY_OBJ(argv[0]);
    if (other->type != CLAY_TYPE_STRING) return CLAY_FALSE;
    return CLAY_BOOL(string_same(self, other));
}

static ClayValue string_neq(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return CLAY_TRUE;
    ClayObject *other = CLAY_OBJ(argv[0]);
    if (other->type != CLAY_TYPE_STRING) return CLAY_TRUE;
    return CLAY_BOOL(!string_same(self, other));
}

/* Ordering: byte by byte (memcmp), and a string sorts before any longer string
 * it begins; the order Array sort gives strings (clay_compare_values) */
static int string_order(ClayObject *a, ClayObject *b) {
    size_t la = a->as.string.length, lb = b->as.string.length;
    int cmp = memcmp(a->as.string.data, b->as.string.data, la < lb ? la : lb);
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    return (la > lb) - (la < lb);
}

/* The other operand of an ordering: raises TypeError unless it is a String,
 * as Number's operators do for a non-number */
static ClayObject *string_order_arg(int argc, ClayValue *argv, const char *op) {
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_STRING)) {
        char msg[96];
        snprintf(msg, sizeof(msg), "String %s: argument is not a String", op);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    return CLAY_OBJ(argv[0]);
}

static ClayValue string_lt(ClayObject *self, int argc, ClayValue *argv) {
    return CLAY_BOOL(string_order(self, string_order_arg(argc, argv, "<")) < 0);
}

static ClayValue string_gt(ClayObject *self, int argc, ClayValue *argv) {
    return CLAY_BOOL(string_order(self, string_order_arg(argc, argv, ">")) > 0);
}

static ClayValue string_le(ClayObject *self, int argc, ClayValue *argv) {
    return CLAY_BOOL(string_order(self, string_order_arg(argc, argv, "<=")) <= 0);
}

static ClayValue string_ge(ClayObject *self, int argc, ClayValue *argv) {
    return CLAY_BOOL(string_order(self, string_order_arg(argc, argv, ">=")) >= 0);
}

static ClayValue string_at(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_NIL;

    /* Range-based slicing: "hello" at(1..3) → "el" */
    if (CLAY_IS_PTR(argv[0]) && !CLAY_IS_NIL(argv[0])) {
        ClayObject *arg = CLAY_OBJ(argv[0]);
        if (arg->parent == clay_Range || arg == clay_Range) {
            ClayValue start_v = clay_get_slot(arg, "_start");
            ClayValue end_v = clay_get_slot(arg, "_end");
            intptr_t start = CLAY_IS_INT(start_v) ? clay_to_int(start_v) : 0;
            intptr_t end = CLAY_IS_INT(end_v) ? clay_to_int(end_v) : 0;
            intptr_t len = (intptr_t)self->as.string.length;
            if (start < 0) start = 0;
            if (end > len) end = len;
            if (start >= end) return CLAY_VAL(clay_string_new(""));
            return CLAY_VAL(clay_string_new_len(self->as.string.data + start, (size_t)(end - start)));
        }
    }

    /* Original integer indexing */
    intptr_t idx;
    if (CLAY_IS_INT(argv[0])) idx = clay_to_int(argv[0]);
    else if (CLAY_IS_TAGGED_FLOAT(argv[0])) idx = clay_float_to_int(clay_float_untag(argv[0]));
    else {
        clay_raise(CLAY_VAL(clay_error_new("String at: index must be a Number or Range",
                                           "TypeError")));
        return CLAY_NIL;
    }
    if (idx < 0 || (size_t)idx >= self->as.string.length) return CLAY_NIL;
    return CLAY_VAL(clay_string_new_len(self->as.string.data + idx, 1));
}

/* The first place needle (nlen bytes) occurs in hay (hlen bytes), or NULL.
 * Strings are byte strings that may hold NUL bytes, so this is not strstr. */
static const char *mem_find(const char *hay, size_t hlen, const char *needle, size_t nlen) {
    if (nlen == 0) return hay;
    if (nlen > hlen) return NULL;
    const char *last = hay + (hlen - nlen);
    for (const char *p = hay; p <= last; p++) {
        p = (const char *)memchr(p, (unsigned char)needle[0], (size_t)(last - p) + 1);
        if (!p) return NULL;
        if (memcmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

static ClayValue string_contains(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return CLAY_FALSE;
    ClayObject *sub = CLAY_OBJ(argv[0]);
    if (sub->type != CLAY_TYPE_STRING) return CLAY_FALSE;
    return CLAY_BOOL(mem_find(self->as.string.data, self->as.string.length,
                              sub->as.string.data, sub->as.string.length) != NULL);
}

static ClayValue string_slice(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1) return CLAY_VAL(self);   /* the receiver: borrowed */
    intptr_t start = CLAY_IS_INT(argv[0]) ? clay_to_int(argv[0]) : 0;
    intptr_t end = (argc > 1 && CLAY_IS_INT(argv[1])) ? clay_to_int(argv[1])
                 : (intptr_t)self->as.string.length;
    intptr_t len = (intptr_t)self->as.string.length;
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (start >= end) return CLAY_VAL(clay_string_new(""));
    return CLAY_VAL(clay_string_new_len(self->as.string.data + start, (size_t)(end - start)));
}

static ClayValue string_split(ClayObject *self, int argc, ClayValue *argv) {
    /* No argument splits on spaces; anything else must be a String (checked
     * before the result exists: a raise would leak it) */
    const char *delim = " ";
    size_t delim_len = 1;
    if (argc > 0) {
        delim = clay_arg_string(argc, argv, 0, "String split");
        delim_len = CLAY_OBJ(argv[0])->as.string.length;     /* may hold NUL bytes */
    }
    ClayObject *arr = clay_array_new();
    if (delim_len == 0) {
        /* Split into individual characters */
        for (size_t i = 0; i < self->as.string.length; i++) {
            ClayObject *ch = clay_string_new_len(self->as.string.data + i, 1);
            clay_array_append(arr, CLAY_VAL(ch));
            clay_release(ch);
        }
        return CLAY_VAL(arr);
    }
    const char *p = self->as.string.data;
    const char *end = p + self->as.string.length;
    while (p <= end) {
        const char *found = mem_find(p, (size_t)(end - p), delim, delim_len);
        if (!found) found = end;
        ClayObject *s = clay_string_new_len(p, (size_t)(found - p));
        clay_array_append(arr, CLAY_VAL(s));
        clay_release(s);
        p = found + delim_len;
        if (found == end) break;
    }
    return CLAY_VAL(arr);
}

static ClayValue string_replace(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2 || !CLAY_IS_OBJ(argv[0])
                  || !CLAY_IS_OBJ(argv[1])) {
        return CLAY_VAL(self);   /* the receiver: borrowed */
    }
    ClayObject *old_str = CLAY_OBJ(argv[0]);
    ClayObject *new_str = CLAY_OBJ(argv[1]);
    if (old_str->type != CLAY_TYPE_STRING || new_str->type != CLAY_TYPE_STRING)
        return CLAY_VAL(self);   /* the receiver: borrowed */
    if (old_str->as.string.length == 0) return CLAY_VAL(self);   /* the receiver: borrowed */

    /* Count occurrences to pre-allocate */
    size_t count = 0;
    const char *p = self->as.string.data;
    const char *hay_end = self->as.string.data + self->as.string.length;
    while ((p = mem_find(p, (size_t)(hay_end - p), old_str->as.string.data,
                         old_str->as.string.length)) != NULL) {
        count++;
        p += old_str->as.string.length;
    }
    if (count == 0) return CLAY_VAL(self);   /* the receiver: borrowed */

    size_t new_len = self->as.string.length
                   + count * (new_str->as.string.length - old_str->as.string.length);
    char *buf = (char *)malloc(new_len + 1);
    char *out = buf;
    p = self->as.string.data;
    const char *end = self->as.string.data + self->as.string.length;
    while (1) {
        const char *found = mem_find(p, (size_t)(end - p), old_str->as.string.data,
                                     old_str->as.string.length);
        if (!found) {
            size_t tail = (size_t)(end - p);
            memcpy(out, p, tail);
            out += tail;
            break;
        }
        memcpy(out, p, (size_t)(found - p));
        out += found - p;
        memcpy(out, new_str->as.string.data, new_str->as.string.length);
        out += new_str->as.string.length;
        p = found + old_str->as.string.length;
    }

    ClayObject *result = clay_string_new_len(buf, new_len);
    free(buf);
    return CLAY_VAL(result);
}

static ClayValue string_toInt(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    char *end;
    /* strtoll, not strtol: `long` is 32-bit on Windows, which would clamp
     * anything above 2^31 to LONG_MAX instead of parsing or overflowing */
    errno = 0;
    long long val = strtoll(self->as.string.data, &end, 10);
    if (end == self->as.string.data) {
        clay_raise(CLAY_VAL(clay_error_new("invalid integer string", "TypeError")));
    }
    if (errno == ERANGE || val > (long long)CLAY_INT_MAX || val < (long long)CLAY_INT_MIN)
        clay_raise_overflow();
    return clay_int((intptr_t)val);
}

static ClayValue string_toFloat(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    char *end;
    float val = (float)strtod(self->as.string.data, &end);
    if (end == self->as.string.data) {
        clay_raise(CLAY_VAL(clay_error_new("invalid float string", "TypeError")));
    }
    return clay_float_tag(val);
}

/* The whitespace trim, trimLeft and trimRight remove */
static int is_trim_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* The receiver without whitespace at the start (left) and/or end (right) */
static ClayValue string_trim_ends(ClayObject *self, int left, int right) {
    const char *start = self->as.string.data;
    const char *end = start + self->as.string.length;
    if (left) while (start < end && is_trim_space(*start)) start++;
    if (right) while (end > start && is_trim_space(end[-1])) end--;
    return CLAY_VAL(clay_string_new_len(start, (size_t)(end - start)));
}

static ClayValue string_trim(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return string_trim_ends(self, 1, 1);
}

static ClayValue string_trimLeft(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return string_trim_ends(self, 1, 0);
}

static ClayValue string_trimRight(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return string_trim_ends(self, 0, 1);
}

static ClayValue string_upper(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = string_new_prealloc(self->as.string.length);
    for (size_t i = 0; i < self->as.string.length; i++) {
        result->as.string.data[i] = (char)toupper((unsigned char)self->as.string.data[i]);
    }
    result->as.string.data[self->as.string.length] = '\0';
    return CLAY_VAL(result);
}

static ClayValue string_lower(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = string_new_prealloc(self->as.string.length);
    for (size_t i = 0; i < self->as.string.length; i++) {
        result->as.string.data[i] = (char)tolower((unsigned char)self->as.string.data[i]);
    }
    result->as.string.data[self->as.string.length] = '\0';
    return CLAY_VAL(result);
}

/* A copy with the first byte in upper case; the rest is unchanged */
static ClayValue string_capitalize(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    size_t len = self->as.string.length;
    ClayObject *result = string_new_prealloc(len);
    memcpy(result->as.string.data, self->as.string.data, len);
    if (len > 0) result->as.string.data[0] = (char)toupper((unsigned char)result->as.string.data[0]);
    result->as.string.data[len] = '\0';
    return CLAY_VAL(result);
}

static ClayValue string_isEmpty(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(self->as.string.length == 0);
}

/* The lines of the text: split at "\n", a "\r" before it dropped, and no
 * empty last line for text that ends with a newline ("" has none) */
static ClayValue string_lines(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *arr = clay_array_new();
    const char *p = self->as.string.data;
    const char *end = p + self->as.string.length;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *stop = nl ? nl : end;
        const char *line_end = (nl && stop > p && stop[-1] == '\r') ? stop - 1 : stop;
        ClayObject *line = clay_string_new_len(p, (size_t)(line_end - p));
        clay_array_append(arr, CLAY_VAL(line));
        clay_release(line);
        p = nl ? nl + 1 : end;
    }
    return CLAY_VAL(arr);
}

/* Each character (byte, as at(i) gives them) as a one-character String */
static ClayValue string_chars(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *arr = clay_array_new();
    for (size_t i = 0; i < self->as.string.length; i++) {
        ClayObject *ch = clay_string_new_len(self->as.string.data + i, 1);
        clay_array_append(arr, CLAY_VAL(ch));
        clay_release(ch);
    }
    return CLAY_VAL(arr);
}

/* How many times sub occurs, not overlapping ("" occurs 0 times, as replace
 * leaves the text alone for it) */
static ClayValue string_count(ClayObject *self, int argc, ClayValue *argv) {
    clay_arg_string(argc, argv, 0, "String count");
    ClayObject *sub = CLAY_OBJ(argv[0]);
    size_t n = 0, sublen = sub->as.string.length;
    if (sublen == 0) return clay_int(0);
    const char *p = self->as.string.data;
    const char *end = p + self->as.string.length;
    while ((p = mem_find(p, (size_t)(end - p), sub->as.string.data, sublen)) != NULL) {
        n++;
        p += sublen;
    }
    return clay_int((intptr_t)n);
}

static ClayValue string_startsWith(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_STRING)) return CLAY_FALSE;
    ClayObject *prefix = CLAY_OBJ(argv[0]);
    if (prefix->as.string.length > self->as.string.length) return CLAY_FALSE;
    return CLAY_BOOL(memcmp(self->as.string.data, prefix->as.string.data, prefix->as.string.length) == 0);
}

static ClayValue string_endsWith(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_STRING)) return CLAY_FALSE;
    ClayObject *suffix = CLAY_OBJ(argv[0]);
    if (suffix->as.string.length > self->as.string.length) return CLAY_FALSE;
    size_t offset = self->as.string.length - suffix->as.string.length;
    return CLAY_BOOL(memcmp(self->as.string.data + offset, suffix->as.string.data, suffix->as.string.length) == 0);
}

static ClayValue string_reverse(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *result = string_new_prealloc(self->as.string.length);
    for (size_t i = 0; i < self->as.string.length; i++) {
        result->as.string.data[i] = self->as.string.data[self->as.string.length - 1 - i];
    }
    result->as.string.data[self->as.string.length] = '\0';
    return CLAY_VAL(result);
}

/* String match(pattern) — returns first regex match or nil */
static ClayValue string_match(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return CLAY_NIL;
    ClayObject *pat_obj = CLAY_OBJ(argv[0]);
    if (pat_obj->type != CLAY_TYPE_STRING) return CLAY_NIL;
    int start, len;
    if (clay_regex_search(pat_obj->as.string.data, self->as.string.data, &start, &len)) {
        return CLAY_VAL(clay_string_new_len(self->as.string.data + start, (size_t)len));
    }
    return CLAY_NIL;
}

/* String test(pattern) — returns true if regex matches */
static ClayValue string_test(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return CLAY_FALSE;
    ClayObject *pat_obj = CLAY_OBJ(argv[0]);
    if (pat_obj->type != CLAY_TYPE_STRING) return CLAY_FALSE;
    int start, len;
    return CLAY_BOOL(clay_regex_search(pat_obj->as.string.data, self->as.string.data, &start, &len));
}

static ClayValue string_indexOf(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return clay_int(-1);
    ClayObject *sub = CLAY_OBJ(argv[0]);
    if (sub->type != CLAY_TYPE_STRING) return clay_int(-1);
    const char *found = mem_find(self->as.string.data, self->as.string.length,
                                 sub->as.string.data, sub->as.string.length);
    if (!found) return clay_int(-1);
    return clay_int((intptr_t)(found - self->as.string.data));
}

static ClayValue string_lastIndexOf(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_OBJ(argv[0])) return clay_int(-1);
    ClayObject *sub = CLAY_OBJ(argv[0]);
    if (sub->type != CLAY_TYPE_STRING) return clay_int(-1);
    if (sub->as.string.length == 0) return clay_int((intptr_t)self->as.string.length);
    const char *last = NULL;
    const char *p = self->as.string.data;
    const char *hay_end = self->as.string.data + self->as.string.length;
    while ((p = mem_find(p, (size_t)(hay_end - p), sub->as.string.data, sub->as.string.length)) != NULL) {
        last = p;
        p += sub->as.string.length;
    }
    if (!last) return clay_int(-1);
    return clay_int((intptr_t)(last - self->as.string.data));
}

static ClayValue string_repeat(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t n = clay_arg_integer(argc, argv, 0, "String repeat");
    if (n <= 0) return CLAY_VAL(clay_string_new(""));
    size_t total = self->as.string.length * (size_t)n;
    ClayObject *result = string_new_prealloc(total);
    char *p = result->as.string.data;
    for (intptr_t i = 0; i < n; i++) {
        memcpy(p, self->as.string.data, self->as.string.length);
        p += self->as.string.length;
    }
    result->as.string.data[total] = '\0';
    return CLAY_VAL(result);
}

static ClayValue string_padLeft(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t width = clay_arg_integer(argc, argv, 0, "String padLeft");
    if (width < 0 || (size_t)width <= self->as.string.length) return CLAY_VAL(self);   /* the receiver: borrowed */
    char pad = ' ';
    if (argc > 1 && CLAY_IS_PTR(argv[1]) && !CLAY_IS_NIL(argv[1])) {
        ClayObject *ps = CLAY_OBJ(argv[1]);
        if (ps->type == CLAY_TYPE_STRING && ps->as.string.length > 0)
            pad = ps->as.string.data[0];
    }
    size_t pad_count = (size_t)width - self->as.string.length;
    ClayObject *result = string_new_prealloc((size_t)width);
    memset(result->as.string.data, pad, pad_count);
    memcpy(result->as.string.data + pad_count, self->as.string.data, self->as.string.length);
    result->as.string.data[width] = '\0';
    return CLAY_VAL(result);
}

static ClayValue string_padRight(ClayObject *self, int argc, ClayValue *argv) {
    intptr_t width = clay_arg_integer(argc, argv, 0, "String padRight");
    if (width < 0 || (size_t)width <= self->as.string.length) return CLAY_VAL(self);   /* the receiver: borrowed */
    char pad = ' ';
    if (argc > 1 && CLAY_IS_PTR(argv[1]) && !CLAY_IS_NIL(argv[1])) {
        ClayObject *ps = CLAY_OBJ(argv[1]);
        if (ps->type == CLAY_TYPE_STRING && ps->as.string.length > 0)
            pad = ps->as.string.data[0];
    }
    size_t pad_count = (size_t)width - self->as.string.length;
    ClayObject *result = string_new_prealloc((size_t)width);
    memcpy(result->as.string.data, self->as.string.data, self->as.string.length);
    memset(result->as.string.data + self->as.string.length, pad, pad_count);
    result->as.string.data[width] = '\0';
    return CLAY_VAL(result);
}

/* chr(code) — return a single-character string from an ASCII/Unicode code point */
/* "abc" byteAt(1) → 98: the byte at an index (0..255), or nil out of range */
/* String bytes -> an Array of the byte values (0..255) */
static ClayValue string_bytes(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayObject *arr = clay_array_new();
    for (size_t i = 0; i < self->as.string.length; i++)
        clay_array_append(arr, clay_int((unsigned char)self->as.string.data[i]));
    return CLAY_VAL(arr);
}

/* String fromBytes(array) -> a string of those byte values (each 0..255) */
static ClayValue string_fromBytes(ClayObject *self, int argc, ClayValue *argv) {
    (void)self;
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_ARRAY))
        clay_raise_argument_error("String fromBytes", "expects an Array of byte values");
    ClayObject *arr = CLAY_OBJ(argv[0]);
    size_t n = clay_array_size(arr);
    char *buf = (char *)malloc(n + 1);
    if (!buf) clay_raise(CLAY_VAL(clay_error_new("String fromBytes: out of memory", "RuntimeError")));
    for (size_t i = 0; i < n; i++) {
        ClayValue v = clay_array_at(arr, i);
        if (!CLAY_IS_INT(v) || clay_to_int(v) < 0 || clay_to_int(v) > 255) {
            free(buf);
            clay_raise_argument_error("String fromBytes", "every element must be an integer from 0 to 255");
        }
        buf[i] = (char)clay_to_int(v);
    }
    ClayObject *result = clay_string_new_len(buf, n);
    free(buf);
    return CLAY_VAL(result);
}

static ClayValue string_byteAt(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_INT(argv[0])) clay_raise_argument_error("byteAt", "expects an integer index");
    intptr_t i = clay_to_int(argv[0]);
    if (i < 0 || (size_t)i >= self->as.string.length) return CLAY_NIL;
    return clay_int((unsigned char)self->as.string.data[i]);
}

static ClayValue string_chr(ClayObject *self, int argc, ClayValue *argv) {
    (void)self;
    if (argc < 1) return CLAY_NIL;
    intptr_t code = clay_to_int(argv[0]);
    if (code < 0 || code > 255) return CLAY_NIL;   /* one byte */
    char buf[2] = { (char)code, '\0' };
    return CLAY_VAL(clay_string_new_len(buf, 1));   /* chr(0) is a real NUL */
}

/* --- Character classes (ASCII bytes): isDigit, isAlpha, isSpace need at
 * least one byte, all in the class; isBlank is true for "" too --- */

static int string_all_bytes(ClayObject *self, int (*cls)(int), int empty_ok) {
    if (self->as.string.length == 0) return empty_ok;
    for (size_t i = 0; i < self->as.string.length; i++)
        if (!cls((unsigned char)self->as.string.data[i])) return 0;
    return 1;
}

static int ascii_digit(int c) { return c >= '0' && c <= '9'; }
static int ascii_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int ascii_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

static ClayValue string_isDigit(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(string_all_bytes(self, ascii_digit, 0));
}

static ClayValue string_isAlpha(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(string_all_bytes(self, ascii_alpha, 0));
}

static ClayValue string_isSpace(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(string_all_bytes(self, ascii_space, 0));
}

static ClayValue string_isBlank(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return CLAY_BOOL(string_all_bytes(self, ascii_space, 1));
}

/* removePrefix(p) / removeSuffix(s): the string without it, or the string
 * itself when it doesn't start / end with it */
static ClayValue string_removePrefix(ClayObject *self, int argc, ClayValue *argv) {
    clay_arg_string(argc, argv, 0, "String removePrefix");
    ClayObject *p = CLAY_OBJ(argv[0]);
    size_t n = p->as.string.length;
    if (n > self->as.string.length || memcmp(self->as.string.data, p->as.string.data, n) != 0)
        return CLAY_VAL(self);
    return CLAY_VAL(clay_string_new_len(self->as.string.data + n, self->as.string.length - n));
}

static ClayValue string_removeSuffix(ClayObject *self, int argc, ClayValue *argv) {
    clay_arg_string(argc, argv, 0, "String removeSuffix");
    ClayObject *p = CLAY_OBJ(argv[0]);
    size_t n = p->as.string.length, len = self->as.string.length;
    if (n > len || memcmp(self->as.string.data + len - n, p->as.string.data, n) != 0)
        return CLAY_VAL(self);
    return CLAY_VAL(clay_string_new_len(self->as.string.data, len - n));
}

void clay_string_init_methods(ClayObject *proto) {
    clay_set_method_n(proto, "isDigit", string_isDigit, 0);
    clay_set_method_n(proto, "isAlpha", string_isAlpha, 0);
    clay_set_method_n(proto, "isSpace", string_isSpace, 0);
    clay_set_method_n(proto, "isBlank", string_isBlank, 0);
    clay_set_method_n(proto, "removePrefix", string_removePrefix, 1);
    clay_set_method_n(proto, "removeSuffix", string_removeSuffix, 1);
    clay_set_method_n(proto, "println", string_println, 1);
    clay_set_method_n(proto, "print", string_print, 1);
    clay_set_method_n(proto, "length", string_length, 0);
    clay_set_method_n(proto, "toString", string_toString, 0);
    clay_set_method_n(proto, "+", string_concat, 1);
    clay_set_method_n(proto, "==", string_equals, 1);
    clay_set_method_n(proto, "!=", string_neq, 1);
    clay_set_method_n(proto, "<", string_lt, 1);
    clay_set_method_n(proto, ">", string_gt, 1);
    clay_set_method_n(proto, "<=", string_le, 1);
    clay_set_method_n(proto, ">=", string_ge, 1);
    clay_set_method_n(proto, "at", string_at, 1);
    clay_set_method_n(proto, "contains", string_contains, 1);
    clay_set_method_n(proto, "slice", string_slice, 2);
    clay_set_method_n(proto, "split", string_split, 1);
    clay_set_method_n(proto, "replace", string_replace, 2);
    clay_set_method_n(proto, "toInt", string_toInt, 0);
    clay_set_method_n(proto, "toFloat", string_toFloat, 0);
    clay_set_method_n(proto, "trim", string_trim, 0);
    clay_set_method_n(proto, "trimLeft", string_trimLeft, 0);
    clay_set_method_n(proto, "trimRight", string_trimRight, 0);
    clay_set_method_n(proto, "upper", string_upper, 0);
    clay_set_method_n(proto, "lower", string_lower, 0);
    clay_set_method_n(proto, "capitalize", string_capitalize, 0);
    clay_set_method_n(proto, "isEmpty", string_isEmpty, 0);
    clay_set_method_n(proto, "lines", string_lines, 0);
    clay_set_method_n(proto, "chars", string_chars, 0);
    clay_set_method_n(proto, "count", string_count, 1);
    clay_set_method_n(proto, "startsWith", string_startsWith, 1);
    clay_set_method_n(proto, "endsWith", string_endsWith, 1);
    clay_set_method_n(proto, "reverse", string_reverse, 0);
    clay_set_method_n(proto, "match", string_match, 1);
    clay_set_method_n(proto, "test", string_test, 1);
    clay_set_method_n(proto, "indexOf", string_indexOf, 1);
    clay_set_method_n(proto, "lastIndexOf", string_lastIndexOf, 1);
    clay_set_method_n(proto, "repeat", string_repeat, 1);
    clay_set_method_n(proto, "padLeft", string_padLeft, 2);
    clay_set_method_n(proto, "padRight", string_padRight, 2);
    clay_set_method_n(proto, "chr", string_chr, 1);
    clay_set_method_n(proto, "byteAt", string_byteAt, 1);
    clay_set_method_n(proto, "bytes", string_bytes, 0);
    clay_set_method_n(proto, "fromBytes", string_fromBytes, 1);
}
