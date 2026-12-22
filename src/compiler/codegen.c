/*
 * codegen.c - Generate human-readable C from Clay AST
 *
 * Strategy:
 *   - Each Clay expression becomes a C expression returning ClayValue
 *   - Message sends become clay_send() calls
 *   - Binary ops become clay_send() calls
 *   - Methods become static C functions
 *   - Blocks become static C functions + clay_block_new()
 *   - #line directives map back to .clay source
 */
#include "codegen.h"
#include "parser.h"
#include "range.h"
#include <stdlib.h>
#include <string.h>

#ifdef _MSC_VER
#define strdup _strdup
#endif

/* --- Helpers --- */

static void emit_indent(CodeGen *cg) {
    for (int i = 0; i < cg->indent; i++) fprintf(cg->out, "    ");
}

/* Write a source path as a C string body (forward slashes, quotes escaped) */
static void emit_path(CodeGen *cg, const char *path) {
    for (const char *p = path; *p; p++) {
        if (*p == '\\') fputc('/', cg->out);
        else if (*p == '"') fputs("\\\"", cg->out);
        else fputc(*p, cg->out);
    }
}

static void emit_source_path(CodeGen *cg) { emit_path(cg, cg->source_file); }

/* Whether the program has a file from the bundled bricks (lib/): the one
 * clay_display_file shortens */
static int uses_lib_dir(CodeGen *cg) {
    const char *lib = parser_lib_dir();
    int found = 0;
    for (int i = 0; i < cg->file_count && !found; i++)
        found = clay_path_under(lib, cg->files[i]) != NULL;
    return found;
}

/* The index of path in cg->files, or -1 */
static int file_index(CodeGen *cg, const char *path) {
    for (int i = 0; path && i < cg->file_count; i++)
        if (cg->files[i] == path || strcmp(cg->files[i], path) == 0) return i;
    return -1;
}

static void emit_line(CodeGen *cg, AstNode *node) {
    /* #line maps the C debugger back to Clay source; clay_source_line (and,
     * in a program of several files, clay_source_file) give runtime errors
     * and stack traces the same file:line the VM reports. */
    const char *file = node->file ? node->file : cg->source_file;
    fprintf(cg->out, "#line %d \"", node->line);
    emit_path(cg, file);
    fprintf(cg->out, "\"\n");
    emit_indent(cg);
    fprintf(cg->out, "clay_source_line = %d;", node->line);
    int fi = cg->file_count > 1 ? file_index(cg, file) : -1;
    if (fi >= 0) fprintf(cg->out, " clay_source_file = clay_files[%d];", fi);
    fprintf(cg->out, "\n");
}

static char *temp_name(CodeGen *cg) {
    char *buf = (char *)malloc(32);
    snprintf(buf, 32, "_t%d", cg->temp_counter++);
    return buf;
}

static void push_owned_temp(CodeGen *cg, const char *name) {
    if (cg->owned_temp_count >= cg->owned_temp_capacity) {
        cg->owned_temp_capacity = cg->owned_temp_capacity == 0 ? 16 : cg->owned_temp_capacity * 2;
        cg->owned_temps = (char **)realloc(cg->owned_temps, sizeof(char *) * (size_t)cg->owned_temp_capacity);
    }
    cg->owned_temps[cg->owned_temp_count++] = strdup(name);
    /* an error or non-local return unwinding past this statement releases it */
    emit_indent(cg);
    fprintf(cg->out, "clay_uw_temp(&%s);\n", name);
}

/* A read of a variable threads can share (CLAY_VAR_GET, clay.h): a borrowed
 * temp as far as the code here is concerned, but with threads it holds a
 * reference until the statement's cleanup (CLAY_VAR_DONE) and is on the unwind
 * list (CLAY_VAR_HELD). Kept with the owned temps, marked with a '~' (so
 * is_owned_temp never matches it). */
static void push_var_temp(CodeGen *cg, const char *name) {
    if (cg->owned_temp_count >= cg->owned_temp_capacity) {
        cg->owned_temp_capacity = cg->owned_temp_capacity == 0 ? 16 : cg->owned_temp_capacity * 2;
        cg->owned_temps = (char **)realloc(cg->owned_temps, sizeof(char *) * (size_t)cg->owned_temp_capacity);
    }
    char *entry = (char *)malloc(strlen(name) + 2);
    entry[0] = '~';
    strcpy(entry + 1, name);
    cg->owned_temps[cg->owned_temp_count++] = entry;
}

/* Emit the release of owned temp entry i */
static void emit_temp_release(CodeGen *cg, int i) {
    const char *e = cg->owned_temps[i];
    emit_indent(cg);
    if (e[0] == '~') fprintf(cg->out, "CLAY_VAR_DONE(%s);\n", e + 1);
    else fprintf(cg->out, "clay_release_val(%s);\n", e);
}

/* Emit clay_release_val() for owned temps [from, count) except result_temp,
 * and drop them from the list. Every owned temp holds its own reference (sends
 * go through clay_send_owned, which retains aliased results), so an owned temp
 * that happens to alias the result is still released unconditionally. */
static void emit_temp_cleanup_from(CodeGen *cg, int from, const char *result_temp) {
    int owned = 0, vars = 0;
    for (int i = from; i < cg->owned_temp_count; i++) {
        if (cg->owned_temps[i][0] == '~') vars++;
        else owned++;
        if (result_temp && strcmp(cg->owned_temps[i], result_temp) == 0) {
            free(cg->owned_temps[i]);   /* ownership passes to the caller */
            continue;
        }
        emit_temp_release(cg, i);
        free(cg->owned_temps[i]);
    }
    if (vars > 0) {
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_drop(%d + %d * CLAY_TS);\n", owned, vars);
    } else if (owned > 0) {
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_drop(%d);\n", owned);
    }
    cg->owned_temp_count = from;
}

static void emit_temp_cleanup(CodeGen *cg, const char *result_temp) {
    emit_temp_cleanup_from(cg, cg->temp_base, result_temp);
}

static const char *c_safe_name(const char *name);

/* --- Reference ownership in generated functions ---
 * Every variable, cell and __rv owns one reference to its value. An owned
 * temp's reference can be handed to one holder; every other holder needs a
 * clay_retain_val. Retains are emitted *before* old values are released so
 * that `x = x` cannot free the value it is storing. */

static int is_owned_temp(CodeGen *cg, const char *name) {
    for (int i = 0; i < cg->owned_temp_count; i++)
        if (strcmp(cg->owned_temps[i], name) == 0) return 1;
    return 0;
}

static void name_list_push(char ***list, int *count, int *cap, const char *name) {
    if (*count >= *cap) {
        *cap = *cap == 0 ? 8 : *cap * 2;
        *list = (char **)realloc(*list, sizeof(char *) * (size_t)*cap);
    }
    (*list)[(*count)++] = strdup(name);
}

/* At least one level of indent (declarations at a function's start are
 * written before its body's indent is set) */
static void emit_fn_indent(CodeGen *cg) {
    if (cg->indent < 1) fprintf(cg->out, "    ");
    else emit_indent(cg);
}

/* Remember that C variable `name` holds a reference to release on return, and
 * register it for unwinding (an error, break or non-local return passing
 * through this function releases it) */
static void fn_track_var(CodeGen *cg, const char *name) {
    if (cg->in_function) {
        name_list_push(&cg->fn_vars, &cg->fn_var_count, &cg->fn_var_capacity, name);
        emit_fn_indent(cg);
        fprintf(cg->out, "clay_uw_var(&%s);\n", c_safe_name(name));
    }
}

/* Remember that `name_cell` was created in this function (release on return).
 * Only cells declared at function level are tracked — one declared inside a
 * nested C scope is not visible at the return. */
static void fn_track_cell(CodeGen *cg, const char *name) {
    if (cg->in_function && cg->indent <= 1) {
        name_list_push(&cg->fn_cells, &cg->fn_cell_count, &cg->fn_cell_capacity, name);
        emit_fn_indent(cg);
        fprintf(cg->out, "clay_uw_cell(&%s_cell);\n", c_safe_name(name));
    }
}

static void emit_retains(CodeGen *cg, const char *val, int n) {
    for (int i = 0; i < n; i++) {
        emit_indent(cg);
        fprintf(cg->out, "clay_retain_val(%s);\n", val);
    }
}

/* __rv takes a reference to val (the caller emits the needed retain) */
static void emit_rv_set(CodeGen *cg, const char *val) {
    emit_indent(cg);
    fprintf(cg->out, "clay_release_val(__rv); __rv = %s;\n", val);
}

/* Release the variables and cells this function owns (first taking them off
 * the unwind list: from here on this code releases them) */
static void emit_function_releases(CodeGen *cg) {
    emit_indent(cg);
    fprintf(cg->out, "clay_uw_reset(__uw);\n");
    for (int i = 0; i < cg->fn_var_count; i++) {
        emit_indent(cg);
        fprintf(cg->out, "clay_release_val(%s);\n", c_safe_name(cg->fn_vars[i]));
    }
    for (int i = 0; i < cg->fn_cell_count; i++) {
        emit_indent(cg);
        fprintf(cg->out, "clay_cell_release(%s_cell);\n", c_safe_name(cg->fn_cells[i]));
    }
}

/* Release everything this function owns, then return __rv */
static void emit_function_exit(CodeGen *cg) {
    emit_function_releases(cg);
    if (cg->fn_has_ret_frame) {
        emit_indent(cg);
        fprintf(cg->out, "clay_try_pop();\n");
    }
    emit_indent(cg);
    if (cg->fn_is_block)
        fprintf(cg->out, "return clay_return_value(__rv, CLAY_VAL(self), 0, NULL);\n");
    else
        fprintf(cg->out, "return clay_return_value(__rv, CLAY_VAL(self), argc, argv);\n");
}

/* Make a Clay name usable inside a C identifier: operator methods such as
 * `>=` or `+` become `_x3e_x3d` / `_x2b`. Alphanumerics and '_' pass through. */
static void mangle_c_ident(const char *in, char *out, size_t sz) {
    size_t o = 0;
    for (const unsigned char *c = (const unsigned char *)(in ? in : "anon"); *c && o + 5 < sz; c++) {
        if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
            (*c >= '0' && *c <= '9') || *c == '_') {
            out[o++] = (char)*c;
        } else {
            o += (size_t)snprintf(out + o, sz - o, "_x%02x", *c);
        }
    }
    out[o] = '\0';
}

static char *method_func_name(CodeGen *cg, const char *obj_name, const char *method_name) {
    char *buf = (char *)malloc(160);
    char obj_m[64], meth_m[64];
    mangle_c_ident(obj_name ? obj_name : "anon", obj_m, sizeof(obj_m));
    mangle_c_ident(method_name, meth_m, sizeof(meth_m));
    snprintf(buf, 160, "_clay_method_%s_%s_%d", obj_m, meth_m, cg->method_counter++);
    return buf;
}

static char *block_func_name(CodeGen *cg) {
    char *buf = (char *)malloc(64);
    snprintf(buf, 64, "_clay_block_%d", cg->method_counter++);
    return buf;
}

/* The length of the valid UTF-8 sequence of 2-4 bytes at p, or 0 (overlong
 * forms, surrogates and code points past U+10FFFF are not valid) */
static int utf8_seq_len(const unsigned char *p) {
    unsigned char c = p[0];
    int len;
    unsigned char lo = 0x80, hi = 0xBF;   /* the range of the second byte */
    if (c >= 0xC2 && c <= 0xDF) len = 2;
    else if (c >= 0xE0 && c <= 0xEF) {
        len = 3;
        if (c == 0xE0) lo = 0xA0;
        if (c == 0xED) hi = 0x9F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        len = 4;
        if (c == 0xF0) lo = 0x90;
        if (c == 0xF4) hi = 0x8F;
    } else return 0;
    if (p[1] < lo || p[1] > hi) return 0;
    for (int i = 2; i < len; i++)
        if (p[i] < 0x80 || p[i] > 0xBF) return 0;
    return len;
}

/* Escape a string for C output: valid UTF-8 is kept as it is, other bytes
 * above 0x7F are written in octal (a C compiler warns about invalid UTF-8) */
/* A C string literal of the first len bytes of s (a NUL is written \000) */
static void emit_c_string_len(CodeGen *cg, const char *s, size_t len) {
    const char *end = s + len;
    fputc('"', cg->out);
    for (; s < end; s++) {
        switch (*s) {
            case '"':  fprintf(cg->out, "\\\""); break;
            case '\\': fprintf(cg->out, "\\\\"); break;
            case '\n': fprintf(cg->out, "\\n"); break;
            case '\t': fprintf(cg->out, "\\t"); break;
            case '\r': fprintf(cg->out, "\\r"); break;
            case '?':  fprintf(cg->out, "\\?"); break;   /* no trigraphs ("??'" is '^') */
            default:
                if ((unsigned char)*s >= 0x80) {
                    int n = utf8_seq_len((const unsigned char *)s);
                    if (n > 0) {
                        fwrite(s, 1, (size_t)n, cg->out);
                        s += n - 1;
                    } else {
                        fprintf(cg->out, "\\%03o", (unsigned char)*s);
                    }
                } else if ((unsigned char)*s < 0x20 || (unsigned char)*s == 0x7f) {
                    /* octal: at most 3 digits, so a following digit can't join it */
                    fprintf(cg->out, "\\%03o", (unsigned char)*s);
                } else {
                    fputc(*s, cg->out);
                }
        }
    }
    fputc('"', cg->out);
}

static void emit_c_string(CodeGen *cg, const char *s) {
    emit_c_string_len(cg, s, strlen(s));
}

/* Check if an operator string is safe for C identifier use */
static const char *op_func_suffix(const char *op) {
    if (strcmp(op, "+") == 0) return "add";
    if (strcmp(op, "-") == 0) return "sub";
    if (strcmp(op, "*") == 0) return "mul";
    if (strcmp(op, "/") == 0) return "div";
    if (strcmp(op, "%") == 0) return "mod";
    if (strcmp(op, "==") == 0) return "eq";
    if (strcmp(op, "!=") == 0) return "neq";
    if (strcmp(op, "<") == 0) return "lt";
    if (strcmp(op, ">") == 0) return "gt";
    if (strcmp(op, "<=") == 0) return "le";
    if (strcmp(op, ">=") == 0) return "ge";
    return "op";
}

/* Sanitize Clay identifiers that clash with C keywords */
/* Names a Clay identifier can't use as-is in the generated C: C keywords,
 * library names the runtime headers (or the platform's) may declare or
 * #define -- a file-scope `static ClayValue log` clashes with log() under
 * MSVC, and `errno` / `EOF` are macros -- and the generated code's own names. */
static const char *c_reserved_names[] = {
    /* C keywords */
    "auto", "break", "case", "char", "const", "continue", "default", "do",
    "double", "else", "enum", "extern", "float", "for", "goto", "if", "int",
    "long", "register", "return", "short", "signed", "sizeof", "static",
    "struct", "switch", "typedef", "union", "unsigned", "void", "volatile",
    "while", "inline", "restrict", "_Bool", "_Complex", "_Imaginary",
    "bool", "true", "false", "asm", "near", "far", "min", "max",
    /* generated code */
    "self", "argc", "argv", "main",
    /* stdio.h */
    "printf", "fprintf", "sprintf", "snprintf", "vprintf", "vfprintf",
    "vsprintf", "vsnprintf", "scanf", "fscanf", "sscanf", "fopen", "fclose",
    "freopen", "fread", "fwrite", "fgets", "fputs", "fgetc", "fputc", "getc",
    "putc", "getchar", "putchar", "gets", "puts", "ungetc", "fflush", "fseek",
    "ftell", "rewind", "fgetpos", "fsetpos", "remove", "rename", "tmpfile",
    "tmpnam", "feof", "ferror", "clearerr", "perror", "setbuf", "setvbuf",
    "stdin", "stdout", "stderr", "EOF", "FILE", "BUFSIZ", "fpos_t",
    /* stdlib.h */
    "malloc", "calloc", "realloc", "free", "abort", "exit", "atexit",
    "_Exit", "getenv", "system", "atoi", "atol", "atoll", "atof", "strtol",
    "strtoll", "strtoul", "strtoull", "strtod", "strtof", "strtold", "rand",
    "srand", "qsort", "bsearch", "abs", "labs", "llabs", "div", "ldiv",
    "lldiv", "mblen", "mbtowc", "wctomb", "mbstowcs", "wcstombs", "RAND_MAX",
    "EXIT_SUCCESS", "EXIT_FAILURE", "NULL", "size_t", "wchar_t", "environ",
    /* string.h */
    "memcpy", "memmove", "memset", "memcmp", "memchr", "strcpy", "strncpy",
    "strcat", "strncat", "strcmp", "strncmp", "strcoll", "strxfrm", "strchr",
    "strrchr", "strstr", "strspn", "strcspn", "strpbrk", "strtok", "strlen",
    "strerror", "strdup", "index", "rindex",
    /* math.h */
    "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sinh", "cosh",
    "tanh", "exp", "exp2", "log", "log10", "log2", "pow", "sqrt", "ceil",
    "floor", "fabs", "fmod", "frexp", "ldexp", "modf", "round", "trunc",
    "fmin", "fmax", "hypot", "cbrt", "expm1", "log1p", "erf", "erfc",
    "lgamma", "tgamma", "gamma", "nan", "isnan", "isinf", "isfinite",
    "signbit", "copysign", "remainder", "INFINITY", "NAN", "HUGE_VAL", "j0",
    "j1", "jn", "y0", "y1", "yn",
    /* setjmp.h, stdint.h, stddef.h */
    "setjmp", "longjmp", "jmp_buf", "offsetof", "ptrdiff_t", "intptr_t",
    "uintptr_t", "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t",
    "uint16_t", "uint32_t", "uint64_t",
    /* ctype.h, time.h, errno.h, assert.h, signal.h, POSIX */
    "isalpha", "isdigit", "isalnum", "isspace", "isupper", "islower",
    "ispunct", "isprint", "toupper", "tolower", "time", "clock", "difftime",
    "mktime", "localtime", "gmtime", "strftime", "asctime", "ctime", "errno",
    "assert", "signal", "raise", "read", "write", "open", "close", "select",
    "sleep", "usleep", "fork", "kill", "pipe", "dup", "link", "unlink", "stat",
    "access", "getpid", "optarg",
    NULL
};

static int c_name_is_reserved(const char *name) {
    /* internal names the code generator itself emits */
    if (strcmp(name, "_method_self") == 0 || strcmp(name, "__ret_id") == 0 ||
        strncmp(name, "__isslot_", 9) == 0)
        return 0;
    for (int i = 0; c_reserved_names[i]; i++)
        if (strcmp(name, c_reserved_names[i]) == 0) return 1;
    size_t n = strlen(name);
    /* runtime / generated prefixes and suffixes: clay_*, CLAY_*, _cv_*, _clay_*,
     * temps (_t12, _t12_env), cells (x_cell), and C's reserved __x / _X */
    if (strncmp(name, "clay_", 5) == 0 || strncmp(name, "CLAY_", 5) == 0 ||
        strncmp(name, "_cv_", 4) == 0 || strncmp(name, "_clay_", 6) == 0)
        return 1;
    if (name[0] == '_' && name[1] == 't' && name[2] >= '0' && name[2] <= '9') return 1;
    if (n >= 5 && strcmp(name + n - 5, "_cell") == 0) return 1;
    if (name[0] == '_' && (name[1] == '_' || (name[1] >= 'A' && name[1] <= 'Z'))) return 1;
    return 0;
}

/* The C name for a Clay identifier: itself, or `_cv_<name>` if reserved.
 * Returns one of a few rotating static buffers so several calls can appear
 * in one printf. */
static const char *c_safe_name(const char *name) {
    if (!c_name_is_reserved(name)) return name;
    static char bufs[4][160];
    static int next = 0;
    char *buf = bufs[next];
    next = (next + 1) % 4;
    snprintf(buf, sizeof(bufs[0]), "_cv_%s", name);
    return buf;
}

/* --- Implicit-slot fallback (mirrors bc_compiler.c) ---
 * A bare assignment `x = v` in a method (or a block inside one) normally makes
 * `x` a local. If self (or its prototype chain) already has a slot `x` when the
 * method/block is entered, `x` refers to that slot instead. Each such local `x`
 * gets a companion ClayValue flag `__isslot_x` (CLAY_TRUE/CLAY_FALSE), set at
 * entry; reads and writes of `x` branch on it, and blocks that capture `x`
 * also capture the flag and _method_self. */

static int is_local(CodeGen *cg, const char *name);
static int is_boxed(CodeGen *cg, const char *name);

static void slot_flag_name(const char *name, char *out, size_t sz) {
    snprintf(out, sz, "__isslot_%s", name);
}

/* True if `name` has an implicit-slot flag in scope */
static int has_slot_flag(CodeGen *cg, const char *name) {
    char flag[160];
    slot_flag_name(name, flag, sizeof(flag));
    return is_local(cg, flag);
}

/* C expression reading the flag for `name` */
static void slot_flag_expr(CodeGen *cg, const char *name, char *out, size_t sz) {
    char flag[160];
    slot_flag_name(name, flag, sizeof(flag));
    if (is_boxed(cg, flag)) snprintf(out, sz, "%s_cell->value", flag);
    else snprintf(out, sz, "%s", flag);
}

/* C expression for the method's self as a ClayObject*. In a block: the
 * receiver when it runs as a method (setMethod, a block slot: `__recv`), else
 * the self it was made with (the enclosing method's, captured, or the one a
 * block made inside a block keeps: outer_self), as in the VM */
static const char *method_self_expr(CodeGen *cg) {
    if (cg->fn_is_block)
        return is_boxed(cg, "_method_self")
            ? "(__recv ? __recv : self->as.block.outer_self ? self->as.block.outer_self : CLAY_OBJ(_method_self_cell->value))"
            : "(__recv ? __recv : self->as.block.outer_self)";
    if (is_boxed(cg, "_method_self")) return "CLAY_OBJ(_method_self_cell->value)";
    return "self";
}

/* C expression reading local `name` (boxed or not) */
static void local_read_expr(CodeGen *cg, const char *name, char *out, size_t sz) {
    if (is_boxed(cg, name)) snprintf(out, sz, "%s_cell->value", c_safe_name(name));
    else snprintf(out, sz, "%s", c_safe_name(name));
}

/* --- Forward declarations for collecting methods/blocks --- */

/* Capture list for blocks (closure-captured variables) */
typedef struct {
    char **names;
    int count;
    int capacity;
} CaptureList;

static void capture_init(CaptureList *cl) {
    cl->names = NULL;
    cl->count = 0;
    cl->capacity = 0;
}

static int capture_has(CaptureList *cl, const char *name) {
    for (int i = 0; i < cl->count; i++) {
        if (strcmp(cl->names[i], name) == 0) return 1;
    }
    return 0;
}

static void capture_add(CaptureList *cl, const char *name) {
    if (capture_has(cl, name)) return;
    if (cl->count >= cl->capacity) {
        cl->capacity = cl->capacity == 0 ? 4 : cl->capacity * 2;
        cl->names = (char **)realloc(cl->names, sizeof(char *) * (size_t)cl->capacity);
    }
    cl->names[cl->count++] = strdup(name);
}

static void capture_free(CaptureList *cl) {
    for (int i = 0; i < cl->count; i++) free(cl->names[i]);
    free(cl->names);
    cl->names = NULL;
    cl->count = 0;
    cl->capacity = 0;
}

typedef struct MethodDef {
    char *func_name;
    char *obj_context; /* which object this method belongs to */
    AstNode *node;     /* NODE_METHOD_DEF or NODE_BLOCK */
    CaptureList captures; /* captured variables for blocks */
    const char **clone_slots; /* slot names from enclosing clone (Io-style assign) */
    int clone_slot_count;
    int clone_member_count;   /* clone_slots[clone_slot_count..]: its method names */
    int in_method_ctx;  /* a method, or a block created (transitively) inside one */
    int loop_owner;     /* a block literal passed to a message (CodeGen fn_loop_owner) */
    struct MethodDef *next;
} MethodDef;

static MethodDef *collected_methods = NULL;

/* Emitting a method body or a block created inside a method. There, as in
 * the VM, the program's top-level variables are globals: readable, but an
 * assignment makes a local (or writes self's slot) instead of changing them.
 * Top-level blocks share the program's variables. */
static int cur_method_ctx = 0;

static void collect_method(const char *func_name, const char *obj_ctx, AstNode *node) {
    MethodDef *m = (MethodDef *)malloc(sizeof(MethodDef));
    m->func_name = strdup(func_name);
    m->obj_context = obj_ctx ? strdup(obj_ctx) : NULL;
    m->node = node;
    m->in_method_ctx = 1;
    m->loop_owner = 0;
    capture_init(&m->captures);
    m->clone_slots = NULL;
    m->clone_slot_count = 0;
    m->clone_member_count = 0;
    m->next = collected_methods;
    collected_methods = m;
}

static void collect_method_with_captures(const char *func_name, const char *obj_ctx,
                                         AstNode *node, CaptureList *caps) {
    MethodDef *m = (MethodDef *)malloc(sizeof(MethodDef));
    m->func_name = strdup(func_name);
    m->obj_context = obj_ctx ? strdup(obj_ctx) : NULL;
    m->node = node;
    m->in_method_ctx = cur_method_ctx;
    m->loop_owner = 0;
    m->captures = *caps; /* take ownership */
    caps->names = NULL; caps->count = 0; caps->capacity = 0;
    m->clone_slots = NULL;
    m->clone_slot_count = 0;
    m->clone_member_count = 0;
    m->next = collected_methods;
    collected_methods = m;
}

/* --- Pre-assigned block/method names keyed by AST node pointer --- */

typedef struct NameEntry {
    AstNode *node;
    char *name;
    struct NameEntry *next;
} NameEntry;

static NameEntry *name_table = NULL;
static int name_counter = 0;
static int param_counter = 0;   /* renamed counting-loop parameters (rename_var) */

static void prewalk_assign_names(AstNode *node, const char *parent_name);

static const char *lookup_name(AstNode *node) {
    for (NameEntry *e = name_table; e; e = e->next) {
        if (e->node == node) return e->name;
    }
    return NULL;
}

static void register_name(AstNode *node, const char *name) {
    NameEntry *e = (NameEntry *)malloc(sizeof(NameEntry));
    e->node = node;
    e->name = strdup(name);
    e->next = name_table;
    name_table = e;
}

static void free_name_table(void) {
    NameEntry *e = name_table;
    while (e) {
        NameEntry *next = e->next;
        free(e->name);
        free(e);
        e = next;
    }
    name_table = NULL;
    name_counter = 0;
    param_counter = 0;
}

static int prewalk_fn_depth = 0;   /* inside a method or block body */

/* An inlined counting loop's parameter becomes a C local of its body. Names
 * are this function's variables, with no inner scopes, so it is renamed in
 * the body first (`i` → `__p3_i`, which no outer variable can be): the
 * references in the body and in blocks made there, except where a block's
 * own parameter or a method's body hides it. */
static void rename_var(AstNode *n, const char *from, const char *to);

static void rename_var_list(NodeList *l, const char *from, const char *to) {
    for (int i = 0; i < l->count; i++) rename_var(l->items[i], from, to);
}

static void rename_name(char **name, const char *from, const char *to) {
    if (*name && strcmp(*name, from) == 0) {
        free(*name);
        *name = strdup(to);
    }
}

static void rename_var(AstNode *n, const char *from, const char *to) {
    if (!n) return;
    switch (n->type) {
        case NODE_IDENT:  rename_name(&n->as.ident.name, from, to); break;
        case NODE_ASSIGN:
            rename_name(&n->as.assign.name, from, to);
            rename_var(n->as.assign.value, from, to);
            break;
        case NODE_BLOCK:
            for (int i = 0; i < n->as.block.params.count; i++) {
                AstNode *p = n->as.block.params.items[i];
                const char *pn = p->type == NODE_ASSIGN ? p->as.assign.name : p->as.ident.name;
                if (strcmp(pn, from) == 0) return;   /* its own parameter */
            }
            rename_var_list(&n->as.block.body, from, to);
            break;
        case NODE_SEND:
            rename_var(n->as.send.receiver, from, to);
            rename_var_list(&n->as.send.args, from, to);
            break;
        case NODE_BINARY:
            rename_var(n->as.binary.left, from, to);
            rename_var(n->as.binary.right, from, to);
            break;
        case NODE_SLOT_DEF:    rename_var(n->as.slot_def.value, from, to); break;
        case NODE_CLONE:
            rename_var(n->as.clone.proto, from, to);
            rename_var_list(&n->as.clone.members, from, to);   /* methods stop */
            break;
        case NODE_ARRAY_LIT:   rename_var_list(&n->as.array_lit.elements, from, to); break;
        case NODE_DICT_LIT:    rename_var_list(&n->as.dict_lit.values, from, to); break;
        case NODE_TRY_CATCH:
            rename_var(n->as.try_catch.try_block, from, to);
            rename_var(n->as.try_catch.catch_block, from, to);
            rename_var(n->as.try_catch.finally_block, from, to);
            break;
        case NODE_RAISE:       rename_var(n->as.raise.expr, from, to); break;
        case NODE_SLOT_ASSIGN:
            rename_var(n->as.slot_assign.receiver, from, to);
            rename_var(n->as.slot_assign.value, from, to);
            break;
        case NODE_RETURN:      rename_var(n->as.return_stmt.expr, from, to); break;
        case NODE_DESTRUCTURE:
            rename_var_list(&n->as.destructure.targets, from, to);
            rename_var(n->as.destructure.value, from, to);
            break;
        default: break;   /* literals, self, method bodies, ... */
    }
}

/* Recursively walk AST and assign function names to all blocks and methods
 * (not to blocks that are inlined: emit_inline_if) */
static void prewalk_assign_names(AstNode *node, const char *parent_name) {
    if (!node) return;
    switch (node->type) {
        case NODE_BLOCK: {
            char buf[64];
            snprintf(buf, sizeof(buf), "_clay_block_%d", name_counter++);
            register_name(node, buf);
            /* Walk body for nested blocks */
            prewalk_fn_depth++;
            for (int i = 0; i < node->as.block.body.count; i++)
                prewalk_assign_names(node->as.block.body.items[i], buf);
            prewalk_fn_depth--;
            break;
        }
        case NODE_METHOD_DEF: {
            char buf[160], obj_m[64], meth_m[64];
            mangle_c_ident(parent_name ? parent_name : "anon", obj_m, sizeof(obj_m));
            mangle_c_ident(node->as.method_def.name, meth_m, sizeof(meth_m));
            snprintf(buf, sizeof(buf), "_clay_method_%s_%s_%d",
                     obj_m, meth_m, name_counter++);
            register_name(node, buf);
            prewalk_fn_depth++;
            for (int i = 0; i < node->as.method_def.body.count; i++)
                prewalk_assign_names(node->as.method_def.body.items[i], buf);
            prewalk_fn_depth--;
            break;
        }
        case NODE_CLONE:
            prewalk_assign_names(node->as.clone.proto, parent_name);
            for (int i = 0; i < node->as.clone.members.count; i++)
                prewalk_assign_names(node->as.clone.members.items[i], parent_name);
            break;
        case NODE_ASSIGN:
            prewalk_assign_names(node->as.assign.value, node->as.assign.name);
            break;
        case NODE_SEND:
            if (prewalk_fn_depth > 0 && ast_inline_count_kind(node)) {
                AstNode *blk = node->as.send.args.items[0];
                const char *pname = ast_count_param(node);
                if (pname) {
                    char to[160];
                    snprintf(to, sizeof(to), "__p%d_%s", param_counter++, pname);
                    rename_var_list(&blk->as.block.body, pname, to);
                    rename_name(&blk->as.block.params.items[0]->as.ident.name, pname, to);
                }
                prewalk_assign_names(node->as.send.receiver, parent_name);
                for (int i = 0; i < blk->as.block.body.count; i++)
                    prewalk_assign_names(blk->as.block.body.items[i], parent_name);
                break;
            }
            if (prewalk_fn_depth > 0 && ast_is_inline_while(node)) {
                NodeList *cond = &node->as.send.receiver->as.block.body;
                NodeList *body = &node->as.send.args.items[0]->as.block.body;
                for (int i = 0; i < cond->count; i++)
                    prewalk_assign_names(cond->items[i], parent_name);
                for (int i = 0; i < body->count; i++)
                    prewalk_assign_names(body->items[i], parent_name);
                break;
            }
            prewalk_assign_names(node->as.send.receiver, parent_name);
            if (prewalk_fn_depth > 0 && ast_is_inline_if(node)) {
                NodeList *body = &node->as.send.args.items[0]->as.block.body;
                for (int i = 0; i < body->count; i++)
                    prewalk_assign_names(body->items[i], parent_name);
                break;
            }
            for (int i = 0; i < node->as.send.args.count; i++)
                prewalk_assign_names(node->as.send.args.items[i], parent_name);
            break;
        case NODE_BINARY:
            prewalk_assign_names(node->as.binary.left, parent_name);
            prewalk_assign_names(node->as.binary.right, parent_name);
            break;
        case NODE_ARRAY_LIT:
            for (int i = 0; i < node->as.array_lit.elements.count; i++)
                prewalk_assign_names(node->as.array_lit.elements.items[i], parent_name);
            break;
        case NODE_PROGRAM:
            for (int i = 0; i < node->as.program.stmts.count; i++)
                prewalk_assign_names(node->as.program.stmts.items[i], NULL);
            break;
        case NODE_SLOT_DEF:
            prewalk_assign_names(node->as.slot_def.value, parent_name);
            break;
        case NODE_TRY_CATCH:
            prewalk_assign_names(node->as.try_catch.try_block, parent_name);
            if (node->as.try_catch.catch_block)
                prewalk_assign_names(node->as.try_catch.catch_block, parent_name);
            if (node->as.try_catch.finally_block)
                prewalk_assign_names(node->as.try_catch.finally_block, parent_name);
            break;
        case NODE_RAISE:
            prewalk_assign_names(node->as.raise.expr, parent_name);
            break;
        case NODE_SLOT_ASSIGN:
            prewalk_assign_names(node->as.slot_assign.receiver, parent_name);
            prewalk_assign_names(node->as.slot_assign.value, parent_name);
            break;
        case NODE_RETURN:
            if (node->as.return_stmt.expr)
                prewalk_assign_names(node->as.return_stmt.expr, parent_name);
            break;
        case NODE_DICT_LIT:
            for (int i = 0; i < node->as.dict_lit.values.count; i++)
                prewalk_assign_names(node->as.dict_lit.values.items[i], parent_name);
            break;
        case NODE_DESTRUCTURE:
            prewalk_assign_names(node->as.destructure.value, parent_name);
            break;
        default:
            break;
    }
}

/* --- Expression emission (returns a temp var name holding the ClayValue) --- */

static char *emit_expr(CodeGen *cg, AstNode *node);

static char *emit_int_lit(CodeGen *cg, AstNode *node) {
    char *t = temp_name(cg);
    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s = clay_int((intptr_t)%lldLL);\n", t, node->as.int_lit.value);
    return t;
}

void clay_format_float(float f, char *buf, size_t sz);   /* runtime */

static char *emit_float_lit(CodeGen *cg, AstNode *node) {
    char *t = temp_name(cg);
    emit_indent(cg);
    /* Tagged float — no heap allocation, not an owned temp. The shortest text
     * that reads back as the same float (C parses `0.1f` to that float too);
     * always a decimal point or exponent. */
    char buf[48];
    clay_format_float(node->as.float_lit.value, buf, sizeof(buf));
    if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
        strcat(buf, ".0");
    }
    fprintf(cg->out, "ClayValue %s = clay_float_tag(%sf);\n", t, buf);
    return t;
}

static char *emit_string_lit(CodeGen *cg, AstNode *node) {
    char *t = temp_name(cg);
    emit_indent(cg);
    const char *v = node->as.string_lit.value;
    size_t len = (size_t)node->as.string_lit.length;
    if (strlen(v) == len) {
        fprintf(cg->out, "ClayValue %s = CLAY_VAL(clay_string_new(", t);
        emit_c_string_len(cg, v, len);
        fprintf(cg->out, "));\n");
    } else {
        /* a NUL inside: the length can't come from strlen */
        fprintf(cg->out, "ClayValue %s = CLAY_VAL(clay_string_new_len(", t);
        emit_c_string_len(cg, v, len);
        fprintf(cg->out, ", %zu));\n", len);
    }
    push_owned_temp(cg, t);
    return t;
}

static void push_local(CodeGen *cg, const char *name) {
    if (cg->local_count >= cg->local_capacity) {
        cg->local_capacity = cg->local_capacity == 0 ? 8 : cg->local_capacity * 2;
        cg->local_names = (char **)realloc(cg->local_names, sizeof(char *) * (size_t)cg->local_capacity);
    }
    cg->local_names[cg->local_count++] = strdup(name);
}

static int is_local(CodeGen *cg, const char *name) {
    for (int i = 0; i < cg->local_count; i++) {
        if (strcmp(cg->local_names[i], name) == 0) return 1;
    }
    return 0;
}

/* A top-level variable (a file-scope static) not shadowed by a nested local.
 * Blocks use the static directly instead of capturing it in a cell: it lives
 * for the whole program, and methods read the static, so a cell copy would
 * go stale. */
static int is_toplevel_var(CodeGen *cg, const char *name) {
    int found = 0;
    for (int i = 0; i < cg->local_count; i++) {
        if (strcmp(cg->local_names[i], name) == 0) {
            if (i >= cg->toplevel_local_count) return 0;
            found = 1;
        }
    }
    return found;
}

/* Is `name` assigned at the top level of `file`? A top-level block's
 * assignment writes a top-level variable only when its own file has it
 * (bc_is_file_global in bc_compiler.c). */
static int toplevel_in_file(CodeGen *cg, const char *name, const char *file) {
    NodeList *stmts = &cg->program->as.program.stmts;
    for (int i = 0; i < stmts->count; i++) {
        AstNode *stmt = stmts->items[i];
        if (stmt->type != NODE_ASSIGN || strcmp(stmt->as.assign.name, name) != 0) continue;
        if (stmt->file == file || (stmt->file && file && strcmp(stmt->file, file) == 0)) return 1;
    }
    return 0;
}

/* A local of the function being emitted, for assignment purposes: in method
 * context (see cur_method_ctx) the top-level variables don't count */
static int is_fn_local(CodeGen *cg, const char *name) {
    return is_local(cg, name) && !(cur_method_ctx && is_toplevel_var(cg, name));
}

/* A variable threads can share: a top-level variable (a file-scope static,
 * or one of another scope) or a cell; read with CLAY_VAR_GET, written with
 * clay_var_set */
static int is_shared_var(CodeGen *cg, const char *name) {
    return is_boxed(cg, name) || !is_local(cg, name) || is_toplevel_var(cg, name);
}

/* Check if name is a method/block-specific local (not inherited from outer scope) */
static int is_method_local(CodeGen *cg, const char *name) {
    for (int i = cg->method_local_base; i < cg->local_count; i++) {
        if (strcmp(cg->local_names[i], name) == 0) return 1;
    }
    return 0;
}

static void clear_locals(CodeGen *cg) {
    for (int i = 0; i < cg->local_count; i++) free(cg->local_names[i]);
    cg->local_count = 0;
}

static void push_boxed(CodeGen *cg, const char *name) {
    if (cg->boxed_count >= cg->boxed_capacity) {
        cg->boxed_capacity = cg->boxed_capacity == 0 ? 8 : cg->boxed_capacity * 2;
        cg->boxed_names = (char **)realloc(cg->boxed_names, sizeof(char *) * (size_t)cg->boxed_capacity);
    }
    cg->boxed_names[cg->boxed_count++] = strdup(name);
}

static int is_boxed(CodeGen *cg, const char *name) {
    for (int i = 0; i < cg->boxed_count; i++) {
        if (strcmp(cg->boxed_names[i], name) == 0) return 1;
    }
    return 0;
}

static void clear_boxed(CodeGen *cg) {
    for (int i = 0; i < cg->boxed_count; i++) free(cg->boxed_names[i]);
    cg->boxed_count = 0;
}

static int is_builtin_global(const char *name) {
    if (clay_plugin_is_global(name)) return 1;
    return strcmp(name, "Object") == 0 ||
           strcmp(name, "Number") == 0 ||
           strcmp(name, "String") == 0 ||
           strcmp(name, "Array") == 0 ||
           strcmp(name, "Block") == 0 ||
           strcmp(name, "Nil") == 0 ||
           strcmp(name, "Boolean") == 0 ||
           strcmp(name, "Error") == 0 ||
           strcmp(name, "Dict") == 0 ||
           strcmp(name, "Math") == 0 ||
           strcmp(name, "Console") == 0 ||
           strcmp(name, "File") == 0 ||
           strcmp(name, "System") == 0 ||
           strcmp(name, "FFI") == 0 ||
           strcmp(name, "Date") == 0 ||
           strcmp(name, "Http") == 0 ||
           strcmp(name, "Regex") == 0 ||
           strcmp(name, "Fiber") == 0 ||
           strcmp(name, "Db") == 0 ||
           strcmp(name, "Graphics") == 0 ||
           strcmp(name, "Range") == 0 ||
           strcmp(name, "Vec3") == 0 ||
           strcmp(name, "Thread") == 0 ||
           strcmp(name, "Mutex") == 0 ||
           strcmp(name, "Atomic") == 0 ||
           strcmp(name, "Socket") == 0 ||
           strcmp(name, "VM") == 0 ||
           strcmp(name, "Crypto") == 0 ||
           strcmp(name, "Process") == 0 ||
           strcmp(name, "true") == 0 ||
           strcmp(name, "false") == 0 ||
           strcmp(name, "nil") == 0;
}

static const char *builtin_c_expr(const char *name) {
    if (strcmp(name, "Object") == 0)  return "CLAY_VAL(clay_Object)";
    if (strcmp(name, "Number") == 0)  return "CLAY_VAL(clay_Number)";
    if (strcmp(name, "String") == 0)  return "CLAY_VAL(clay_String)";
    if (strcmp(name, "Array") == 0)   return "CLAY_VAL(clay_Array)";
    if (strcmp(name, "Block") == 0)   return "CLAY_VAL(clay_Block)";
    if (strcmp(name, "Nil") == 0)     return "CLAY_VAL(clay_Nil)";
    if (strcmp(name, "Boolean") == 0) return "CLAY_VAL(clay_Boolean)";
    if (strcmp(name, "Error") == 0)   return "CLAY_VAL(clay_Error)";
    if (strcmp(name, "Dict") == 0)    return "CLAY_VAL(clay_Dict)";
    if (strcmp(name, "Math") == 0)    return "CLAY_VAL(clay_Math)";
    if (strcmp(name, "Console") == 0) return "CLAY_VAL(clay_Console)";
    if (strcmp(name, "File") == 0)    return "CLAY_VAL(clay_File)";
    if (strcmp(name, "System") == 0)  return "CLAY_VAL(clay_System)";
    if (strcmp(name, "FFI") == 0)     return "CLAY_VAL(clay_FFI)";
    if (strcmp(name, "Date") == 0)    return "CLAY_VAL(clay_Date)";
    if (strcmp(name, "Http") == 0)    return "CLAY_VAL(clay_Http)";
    if (strcmp(name, "Regex") == 0)   return "CLAY_VAL(clay_Regex)";
    if (strcmp(name, "Fiber") == 0)   return "CLAY_VAL(clay_Fiber)";
    if (strcmp(name, "Db") == 0)      return "CLAY_VAL(clay_Db)";
    if (strcmp(name, "Graphics") == 0) return "CLAY_VAL(clay_Graphics)";
    if (strcmp(name, "Range") == 0)   return "CLAY_VAL(clay_Range)";
    if (strcmp(name, "Vec3") == 0)    return "CLAY_VAL(clay_Vec3)";
    if (strcmp(name, "Thread") == 0)  return "CLAY_VAL(clay_Thread)";
    if (strcmp(name, "Mutex") == 0)   return "CLAY_VAL(clay_Mutex)";
    if (strcmp(name, "Atomic") == 0)  return "CLAY_VAL(clay_Atomic)";
    if (strcmp(name, "Socket") == 0)  return "CLAY_VAL(clay_Socket)";
    if (strcmp(name, "VM") == 0)      return "CLAY_VAL(clay_VM)";
    if (strcmp(name, "Crypto") == 0)  return "CLAY_VAL(clay_Crypto)";
    if (strcmp(name, "Process") == 0) return "CLAY_VAL(clay_Process)";
    if (strcmp(name, "true") == 0)return "CLAY_TRUE";
    if (strcmp(name, "false") == 0)   return "CLAY_FALSE";
    if (strcmp(name, "nil") == 0)     return "CLAY_NIL";
    if (clay_plugin_is_global(name)) {
        /* Plugin prototype: resolved at run time (plugins are loaded on startup) */
        static char buf[192];
        snprintf(buf, sizeof(buf), "CLAY_VAL(clay_plugin_get_global(\"%s\"))", name);
        return buf;
    }
    return name;
}

/* --- Free-variable scanner for closure capture --- */

/* Helper: check if name is in a string array */
static int name_in_list(const char *name, char **list, int count) {
    for (int i = 0; i < count; i++) {
        if (strcmp(list[i], name) == 0) return 1;
    }
    return 0;
}

static void scan_free_vars(AstNode *node, char **block_params, int param_count,
                           CaptureList *caps, CodeGen *cg);
static int is_known_slot(CodeGen *cg, const char *name);
static int is_known_member(CodeGen *cg, const char *name);

/* When capturing a flagged name, also capture its flag and the method's self */
static void capture_slot_flag(CaptureList *caps, const char *name, CodeGen *cg) {
    if (!has_slot_flag(cg, name)) return;
    char flag[160];
    slot_flag_name(name, flag, sizeof(flag));
    if (!capture_has(caps, flag)) capture_add(caps, flag);
    if (is_local(cg, "_method_self") && !capture_has(caps, "_method_self"))
        capture_add(caps, "_method_self");
}

static void scan_free_vars_list(NodeList *list, char **block_params, int param_count,
                                CaptureList *caps, CodeGen *cg) {
    for (int i = 0; i < list->count; i++)
        scan_free_vars(list->items[i], block_params, param_count, caps, cg);
}

static void scan_free_vars(AstNode *node, char **block_params, int param_count,
                           CaptureList *caps, CodeGen *cg) {
    if (!node) return;
    switch (node->type) {
        case NODE_IDENT: {
            const char *name = node->as.ident.name;
            /* Skip builtins, block params, and captures already recorded */
            if (is_builtin_global(name)) break;
            if (name_in_list(name, block_params, param_count)) break;
            if (capture_has(caps, name)) break;
            /* A slot of the clone body is read from the method's self, even
             * when a top-level variable has the same name */
            if (is_known_member(cg, name) && is_local(cg, "_method_self") &&
                (!is_local(cg, name) || is_toplevel_var(cg, name))) {
                if (!capture_has(caps, "_method_self")) capture_add(caps, "_method_self");
                break;
            }
            /* If it's a local in the enclosing scope, it needs capture */
            if (is_toplevel_var(cg, name)) {
                /* uses the static */
            } else if (is_local(cg, name)) {
                capture_add(caps, name);
                capture_slot_flag(caps, name, cg);
            } else if (is_local(cg, "_method_self") && !capture_has(caps, "_method_self")) {
                /* Not a local — in a method context this will be a slot read
                 * from the method's self, so capture _method_self */
                capture_add(caps, "_method_self");
            }
            break;
        }
        case NODE_BLOCK:
            /* Scan INTO nested blocks to find transitive captures */
            {
                int nested_pc = node->as.block.params.count;
                int combined_count = param_count + nested_pc;
                char **combined = NULL;
                if (combined_count > 0) {
                    combined = (char **)malloc(sizeof(char *) * (size_t)combined_count);
                    for (int i = 0; i < param_count; i++)
                        combined[i] = block_params[i];
                    for (int i = 0; i < nested_pc; i++)
                        combined[param_count + i] = node->as.block.params.items[i]->as.ident.name;
                }
                scan_free_vars_list(&node->as.block.body,
                                    combined, combined_count, caps, cg);
                free(combined);
            }
            break;
        case NODE_INT_LIT:
        case NODE_FLOAT_LIT:
        case NODE_STRING_LIT:
            break;
        case NODE_SELF:
            /* When a block inside a method uses 'self', it needs to capture
             * the method's self (not the block's own self parameter).
             * Only capture if _method_self is a local (i.e., we're in a method). */
            if (is_local(cg, "_method_self") && !capture_has(caps, "_method_self")) {
                capture_add(caps, "_method_self");
            }
            break;
        case NODE_SEND:
            scan_free_vars(node->as.send.receiver, block_params, param_count, caps, cg);
            scan_free_vars_list(&node->as.send.args, block_params, param_count, caps, cg);
            break;
        case NODE_BINARY:
            scan_free_vars(node->as.binary.left, block_params, param_count, caps, cg);
            scan_free_vars(node->as.binary.right, block_params, param_count, caps, cg);
            break;
        case NODE_ASSIGN:
            scan_free_vars(node->as.assign.value, block_params, param_count, caps, cg);
            /* Assignment target may also need capture if it's from enclosing scope */
            {
                const char *aname = node->as.assign.name;
                if (!is_builtin_global(aname) &&
                    !name_in_list(aname, block_params, param_count) &&
                    !capture_has(caps, aname) &&
                    is_local(cg, aname) && !is_toplevel_var(cg, aname)) {
                    capture_add(caps, aname);
                    capture_slot_flag(caps, aname, cg);
                }
                /* A new bare assignment in a block inside a method may resolve to
                 * a slot of the method's self (implicit-slot fallback) */
                if (!is_builtin_global(aname) && !is_local(cg, aname) &&
                    !name_in_list(aname, block_params, param_count) &&
                    is_local(cg, "_method_self") &&
                    !capture_has(caps, "_method_self")) {
                    capture_add(caps, "_method_self");
                }
                /* Slot write in a block inside a method needs _method_self */
                if (is_known_slot(cg, aname) &&
                    is_local(cg, "_method_self") &&
                    !capture_has(caps, "_method_self")) {
                    capture_add(caps, "_method_self");
                }
            }
            break;
        case NODE_CLONE:
            scan_free_vars(node->as.clone.proto, block_params, param_count, caps, cg);
            scan_free_vars_list(&node->as.clone.members, block_params, param_count, caps, cg);
            break;
        case NODE_METHOD_DEF:
            scan_free_vars_list(&node->as.method_def.body, block_params, param_count, caps, cg);
            break;
        case NODE_SLOT_DEF:
            scan_free_vars(node->as.slot_def.value, block_params, param_count, caps, cg);
            break;
        case NODE_ARRAY_LIT:
            scan_free_vars_list(&node->as.array_lit.elements, block_params, param_count, caps, cg);
            break;
        case NODE_TRY_CATCH:
            scan_free_vars(node->as.try_catch.try_block, block_params, param_count, caps, cg);
            if (node->as.try_catch.catch_block)
                scan_free_vars(node->as.try_catch.catch_block, block_params, param_count, caps, cg);
            if (node->as.try_catch.finally_block)
                scan_free_vars(node->as.try_catch.finally_block, block_params, param_count, caps, cg);
            break;
        case NODE_RAISE:
            scan_free_vars(node->as.raise.expr, block_params, param_count, caps, cg);
            break;
        case NODE_SLOT_ASSIGN:
            scan_free_vars(node->as.slot_assign.receiver, block_params, param_count, caps, cg);
            scan_free_vars(node->as.slot_assign.value, block_params, param_count, caps, cg);
            break;
        case NODE_RETURN:
            /* A block's `return` returns from its method: capture the call id */
            if (is_local(cg, "__ret_id") && !capture_has(caps, "__ret_id"))
                capture_add(caps, "__ret_id");
            if (node->as.return_stmt.expr)
                scan_free_vars(node->as.return_stmt.expr, block_params, param_count, caps, cg);
            break;
        case NODE_DICT_LIT:
            scan_free_vars_list(&node->as.dict_lit.values, block_params, param_count, caps, cg);
            break;
        default:
            break;
    }
}

/* A slot or method declared in the enclosing clone body? */
static int is_known_member(CodeGen *cg, const char *name) {
    for (int i = 0; i < cg->known_member_count; i++) {
        if (strcmp(cg->known_slots[i], name) == 0) return 1;
    }
    return 0;
}

static int is_known_slot(CodeGen *cg, const char *name) {
    for (int i = 0; i < cg->known_slot_count; i++) {
        if (strcmp(cg->known_slots[i], name) == 0) return 1;
    }
    return 0;
}

/* A bare name that resolves to self: `self name`, a message send (a method
 * runs; a slot is read), as the VM's implicit self does. Inside a block within
 * a method, self is the captured method self. */
static void emit_self_send(CodeGen *cg, const char *t, const char *name) {
    if (is_boxed(cg, "_method_self"))
        fprintf(cg->out, "ClayValue %s = clay_self_get(_method_self_cell->value, \"%s\");\n",
                t, name);
    else
        fprintf(cg->out, "ClayValue %s = clay_self_get(CLAY_VAL(%s), \"%s\");\n",
                t, method_self_expr(cg), name);
    push_owned_temp(cg, t);
}

static char *emit_ident(CodeGen *cg, AstNode *node) {
    char *t = temp_name(cg);
    emit_indent(cg);
    if (has_slot_flag(cg, node->as.ident.name)) {
        char flag[200], local[200];
        slot_flag_expr(cg, node->as.ident.name, flag, sizeof(flag));
        local_read_expr(cg, node->as.ident.name, local, sizeof(local));
        if (is_boxed(cg, node->as.ident.name)) {
            fprintf(cg->out, "ClayValue %s = CLAY_IS_TRUTHY(%s) ? CLAY_VAR_KEEP(clay_get_slot(%s, \"%s\")) : CLAY_VAR_GET(&%s); CLAY_VAR_HELD(%s);\n",
                    t, flag, method_self_expr(cg), node->as.ident.name, local, t);
            push_var_temp(cg, t);
        } else {
            fprintf(cg->out, "ClayValue %s = CLAY_IS_TRUTHY(%s) ? clay_get_slot(%s, \"%s\") : %s;\n",
                    t, flag, method_self_expr(cg), node->as.ident.name, local);
        }
    } else if (cg->in_method && cur_method_ctx && is_known_member(cg, node->as.ident.name) &&
               !is_fn_local(cg, node->as.ident.name) && !is_boxed(cg, node->as.ident.name)) {
        /* A slot or method declared in the clone body wins over a top-level
         * variable of the same name (bc_compiler.c and clay-codegen do the
         * same). Sent like the VM does, so a method runs and a slot is read. */
        emit_self_send(cg, t, node->as.ident.name);
    } else if (is_boxed(cg, node->as.ident.name)) {
        fprintf(cg->out, "ClayValue %s = CLAY_VAR_GET(&%s_cell->value); CLAY_VAR_HELD(%s);\n",
                t, c_safe_name(node->as.ident.name), t);
        push_var_temp(cg, t);
    } else if (is_local(cg, node->as.ident.name) && !is_toplevel_var(cg, node->as.ident.name)) {
        fprintf(cg->out, "ClayValue %s = %s;\n", t, c_safe_name(node->as.ident.name));
    } else if (is_local(cg, node->as.ident.name)) {
        fprintf(cg->out, "ClayValue %s = CLAY_VAR_GET(&%s); CLAY_VAR_HELD(%s);\n",
                t, c_safe_name(node->as.ident.name), t);
        push_var_temp(cg, t);
    } else if (is_builtin_global(node->as.ident.name)) {
        fprintf(cg->out, "ClayValue %s = %s;\n", t, builtin_c_expr(node->as.ident.name));
    } else if (cg->in_method && !is_local(cg, node->as.ident.name)) {
        emit_self_send(cg, t, node->as.ident.name);
    } else {
        fprintf(cg->out, "ClayValue %s = CLAY_VAR_GET(&%s); CLAY_VAR_HELD(%s);\n",
                t, c_safe_name(node->as.ident.name), t);
        push_var_temp(cg, t);
    }
    return t;
}

static char *emit_self(CodeGen *cg, AstNode *node) {
    if (!cg->in_method) {
        fprintf(stderr, "codegen: 'self' used outside of method or block (line %d)\n", node->line);
        return NULL;
    }
    char *t = temp_name(cg);
    emit_indent(cg);
    if (cg->fn_is_block) {
        /* the receiver when run as a method, else the self it was made with */
        if (is_boxed(cg, "_method_self"))
            fprintf(cg->out, "ClayValue %s = __recv ? CLAY_VAL(__recv) : self->as.block.outer_self ? "
                    "CLAY_VAL(self->as.block.outer_self) : _method_self_cell->value;\n", t);
        else
            fprintf(cg->out, "ClayValue %s = __recv ? CLAY_VAL(__recv) : self->as.block.outer_self ? "
                    "CLAY_VAL(self->as.block.outer_self) : CLAY_NIL;\n", t);
    } else if (is_boxed(cg, "_method_self")) {
        fprintf(cg->out, "ClayValue %s = _method_self_cell->value;\n", t);
    } else {
        fprintf(cg->out, "ClayValue %s = CLAY_VAL(self);\n", t);
    }
    return t;
}

static char *emit_send(CodeGen *cg, AstNode *node) {
    /* Emit receiver */
    char *recv = emit_expr(cg, node->as.send.receiver);
    if (!recv) return NULL;

    /* Emit arguments (a block literal passed here owns its break/continue) */
    int argc = node->as.send.args.count;
    char **arg_temps = NULL;
    if (argc > 0) {
        arg_temps = (char **)malloc(sizeof(char *) * (size_t)argc);
        for (int i = 0; i < argc; i++) {
            AstNode *arg = node->as.send.args.items[i];
            cg->next_loop_owner = ast_block_is_loop_arg(node, arg);
            arg_temps[i] = emit_expr(cg, arg);
            cg->next_loop_owner = 0;
        }
    }
    /* a break in one of its blocks ends the call (nil) */
    const char *brk = ast_send_catches_break(node) ? "_catch_break" : "";

    char *t = temp_name(cg);
    emit_line(cg, node);
    emit_indent(cg);
    if (node->as.send.is_super && cg->super_proto) {
        /* super send: start lookup from defining prototype's parent */
        if (argc == 0) {
            fprintf(cg->out, "ClayValue %s = clay_send_super_owned%s(%s, CLAY_OBJ(%s), \"%s\", 0, NULL);\n",
                    t, brk, recv, cg->super_proto, node->as.send.message);
        } else {
            fprintf(cg->out, "ClayValue %s = clay_send_super_owned%s(%s, CLAY_OBJ(%s), \"%s\", %d, (ClayValue[]){",
                    t, brk, recv, cg->super_proto, node->as.send.message, argc);
            for (int i = 0; i < argc; i++) {
                if (i > 0) fprintf(cg->out, ", ");
                fprintf(cg->out, "%s", arg_temps[i]);
            }
            fprintf(cg->out, "});\n");
        }
    } else if (argc == 0 && strcmp(node->as.send.message, "negated") == 0) {
        /* -x: numbers directly, anything else is sent negated */
        fprintf(cg->out, "ClayValue %s = clay_negate(%s);\n", t, recv);
    } else if (argc == 0) {
        fprintf(cg->out, "ClayValue %s = clay_send_owned(%s, \"%s\", 0, NULL);\n",
                t, recv, node->as.send.message);
    } else {
        fprintf(cg->out, "ClayValue %s = clay_send_owned%s(%s, \"%s\", %d, (ClayValue[]){",
                t, brk, recv, node->as.send.message, argc);
        for (int i = 0; i < argc; i++) {
            if (i > 0) fprintf(cg->out, ", ");
            fprintf(cg->out, "%s", arg_temps[i]);
        }
        fprintf(cg->out, "});\n");
    }

    free(recv);
    if (arg_temps) {
        for (int i = 0; i < argc; i++) free(arg_temps[i]);
        free(arg_temps);
    }
    push_owned_temp(cg, t);
    return t;
}

/* Box a local in a cell here, unless it already is: from now on the function
 * reads and writes it through `<name>_cell`. */
static void box_local(CodeGen *cg, const char *name) {
    if (is_boxed(cg, name)) return;
    emit_indent(cg);
    if (strcmp(name, "_method_self") == 0) {
        /* Capture the method's self (ClayObject* → ClayValue) */
        fprintf(cg->out, "ClayCell *%s_cell = clay_cell_new(CLAY_VAL(self));\n", name);
    } else {
        fprintf(cg->out, "ClayCell *%s_cell = clay_cell_new(%s);\n", c_safe_name(name), c_safe_name(name));
    }
    push_boxed(cg, name);
    fn_track_cell(cg, name);
}

/* Box now the locals that blocks inside `node` capture. Cells are otherwise
 * made where a block is created, and stay in use for the rest of the
 * function; when that is inside a C branch (the right side of &&, || or ??)
 * the cell would go out of scope while the function still uses it, so the
 * branches box their right side's captures before opening. */
static void prebox_captures_list(CodeGen *cg, NodeList *list);

static void prebox_captures(CodeGen *cg, AstNode *node) {
    if (!node) return;
    switch (node->type) {
        case NODE_BLOCK: {
            int pc = node->as.block.params.count;
            char **params = NULL;
            if (pc > 0) {
                params = (char **)malloc(sizeof(char *) * (size_t)pc);
                for (int i = 0; i < pc; i++)
                    params[i] = node->as.block.params.items[i]->as.ident.name;
            }
            CaptureList caps;
            capture_init(&caps);
            scan_free_vars_list(&node->as.block.body, params, pc, &caps, cg);
            for (int i = 0; i < caps.count; i++) box_local(cg, caps.names[i]);
            capture_free(&caps);
            free(params);
            break;
        }
        case NODE_SEND:
            if (cg->in_function && ast_is_inline_while(node)) {
                prebox_captures_list(cg, &node->as.send.receiver->as.block.body);
                prebox_captures_list(cg, &node->as.send.args.items[0]->as.block.body);
                break;
            }
            if (cg->in_function && ast_inline_count_kind(node)) {
                prebox_captures(cg, node->as.send.receiver);
                prebox_captures_list(cg, &node->as.send.args.items[0]->as.block.body);
                break;
            }
            prebox_captures(cg, node->as.send.receiver);
            if (cg->in_function && ast_is_inline_if(node))
                /* an inlined block's statements run in this function */
                prebox_captures_list(cg, &node->as.send.args.items[0]->as.block.body);
            else
                prebox_captures_list(cg, &node->as.send.args);
            break;
        case NODE_BINARY:
            prebox_captures(cg, node->as.binary.left);
            prebox_captures(cg, node->as.binary.right);
            break;
        case NODE_ASSIGN:
            prebox_captures(cg, node->as.assign.value);
            break;
        case NODE_SLOT_ASSIGN:
            prebox_captures(cg, node->as.slot_assign.receiver);
            prebox_captures(cg, node->as.slot_assign.value);
            break;
        case NODE_ARRAY_LIT:
            prebox_captures_list(cg, &node->as.array_lit.elements);
            break;
        case NODE_DICT_LIT:
            prebox_captures_list(cg, &node->as.dict_lit.values);
            break;
        case NODE_CLONE:
            prebox_captures(cg, node->as.clone.proto);
            for (int i = 0; i < node->as.clone.members.count; i++) {
                AstNode *m = node->as.clone.members.items[i];
                if (m && m->type == NODE_SLOT_DEF) prebox_captures(cg, m->as.slot_def.value);
            }
            break;
        case NODE_TRY_CATCH:
            prebox_captures(cg, node->as.try_catch.try_block);
            prebox_captures(cg, node->as.try_catch.catch_block);
            prebox_captures(cg, node->as.try_catch.finally_block);
            break;
        case NODE_RAISE:
            prebox_captures(cg, node->as.raise.expr);
            break;
        case NODE_RETURN:
            prebox_captures(cg, node->as.return_stmt.expr);
            break;
        case NODE_DESTRUCTURE:
            prebox_captures(cg, node->as.destructure.value);
            break;
        default:
            break;
    }
}

static void prebox_captures_list(CodeGen *cg, NodeList *list) {
    for (int i = 0; i < list->count; i++) prebox_captures(cg, list->items[i]);
}

static char *emit_binary(CodeGen *cg, AstNode *node) {
    const char *op = node->as.binary.op;

    if (strcmp(op, "&&") == 0 || strcmp(op, "||") == 0 || strcmp(op, "??") == 0)
        prebox_captures(cg, node->as.binary.right);

    /* Short-circuit && and || */
    if (strcmp(op, "&&") == 0) {
        char *left = emit_expr(cg, node->as.binary.left);
        if (!left) return NULL;
        char *t = temp_name(cg);
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s;\n", t);
        emit_indent(cg);
        fprintf(cg->out, "if (CLAY_IS_TRUTHY(%s)) {\n", left);
        cg->indent++;
        int mark = cg->owned_temp_count;   /* right-side temps live in this branch */
        char *right = emit_expr(cg, node->as.binary.right);
        emit_indent(cg);
        fprintf(cg->out, "%s = CLAY_BOOL(CLAY_IS_TRUTHY(%s));\n", t, right);
        emit_temp_cleanup_from(cg, mark, NULL);
        free(right);
        cg->indent--;
        emit_indent(cg);
        fprintf(cg->out, "} else {\n");
        cg->indent++;
        emit_indent(cg);
        fprintf(cg->out, "%s = CLAY_FALSE;\n", t);
        cg->indent--;
        emit_indent(cg);
        fprintf(cg->out, "}\n");
        free(left);
        return t;
    }
    if (strcmp(op, "||") == 0) {
        char *left = emit_expr(cg, node->as.binary.left);
        if (!left) return NULL;
        char *t = temp_name(cg);
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s;\n", t);
        emit_indent(cg);
        fprintf(cg->out, "if (CLAY_IS_TRUTHY(%s)) {\n", left);
        cg->indent++;
        emit_indent(cg);
        fprintf(cg->out, "%s = CLAY_TRUE;\n", t);
        cg->indent--;
        emit_indent(cg);
        fprintf(cg->out, "} else {\n");
        cg->indent++;
        int mark = cg->owned_temp_count;   /* right-side temps live in this branch */
        char *right = emit_expr(cg, node->as.binary.right);
        emit_indent(cg);
        fprintf(cg->out, "%s = CLAY_BOOL(CLAY_IS_TRUTHY(%s));\n", t, right);
        emit_temp_cleanup_from(cg, mark, NULL);
        free(right);
        cg->indent--;
        emit_indent(cg);
        fprintf(cg->out, "}\n");
        free(left);
        return t;
    }
    /* Null-coalescing: lhs ?? rhs — returns lhs if non-nil, else rhs */
    if (strcmp(op, "??") == 0) {
        char *left = emit_expr(cg, node->as.binary.left);
        if (!left) return NULL;
        char *t = temp_name(cg);
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s;\n", t);
        emit_indent(cg);
        fprintf(cg->out, "if (%s != CLAY_NIL) {\n", left);
        cg->indent++;
        emit_indent(cg);
        fprintf(cg->out, "%s = %s; clay_retain_val(%s);\n", t, left, t);
        cg->indent--;
        emit_indent(cg);
        fprintf(cg->out, "} else {\n");
        cg->indent++;
        int mark = cg->owned_temp_count;   /* right-side temps live in this branch */
        char *right = emit_expr(cg, node->as.binary.right);
        emit_indent(cg);
        fprintf(cg->out, "%s = %s; clay_retain_val(%s);\n", t, right, t);
        emit_temp_cleanup_from(cg, mark, NULL);
        free(right);
        cg->indent--;
        emit_indent(cg);
        fprintf(cg->out, "}\n");
        free(left);
        push_owned_temp(cg, t);
        return t;
    }
    /* Range literal: lhs..rhs */
    if (strcmp(op, "..") == 0) {
        char *left = emit_expr(cg, node->as.binary.left);
        if (!left) return NULL;
        char *right = emit_expr(cg, node->as.binary.right);
        if (!right) { free(left); return NULL; }
        char *t = temp_name(cg);
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_VAL(clay_range_new(clay_range_bound(%s), clay_range_bound(%s), 1));\n",
                t, left, right);
        free(left);
        free(right);
        push_owned_temp(cg, t);
        return t;
    }

    char *left = emit_expr(cg, node->as.binary.left);
    char *right = emit_expr(cg, node->as.binary.right);
    if (!left || !right) return NULL;

    char *t = temp_name(cg);
    emit_line(cg, node);
    emit_indent(cg);

    /* For tagged ints, we can optimize common operations */
    fprintf(cg->out, "ClayValue %s;\n", t);
    emit_indent(cg);
    fprintf(cg->out, "if (CLAY_IS_INT(%s) && CLAY_IS_INT(%s)) {\n", left, right);
    cg->indent++;
    emit_indent(cg);

    /* Direct integer operations for common cases */
    if (strcmp(op, "+") == 0) {
        fprintf(cg->out, "%s = clay_int(clay_to_int(%s) + clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, "-") == 0) {
        fprintf(cg->out, "%s = clay_int(clay_to_int(%s) - clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, "*") == 0) {
        fprintf(cg->out, "%s = clay_int(clay_int_mul(clay_to_int(%s), clay_to_int(%s)));\n", t, left, right);
    } else if (strcmp(op, "/") == 0) {
        fprintf(cg->out, "if (clay_to_int(%s) == 0) clay_raise(CLAY_VAL(clay_error_new(\"division by zero\", \"DivisionByZero\")));\n", right);
        emit_indent(cg);
        fprintf(cg->out, "%s = clay_int(clay_to_int(%s) / clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, "%") == 0) {
        fprintf(cg->out, "if (clay_to_int(%s) == 0) clay_raise(CLAY_VAL(clay_error_new(\"modulo by zero\", \"DivisionByZero\")));\n", right);
        emit_indent(cg);
        fprintf(cg->out, "%s = clay_int(clay_to_int(%s) %% clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, "==") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_int(%s) == clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, "!=") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_int(%s) != clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, "<") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_int(%s) < clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, ">") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_int(%s) > clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, "<=") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_int(%s) <= clay_to_int(%s));\n", t, left, right);
    } else if (strcmp(op, ">=") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_int(%s) >= clay_to_int(%s));\n", t, left, right);
    } else {
        fprintf(cg->out, "%s = clay_send_owned(%s, \"%s\", 1, (ClayValue[]){%s});\n",
                t, left, op, right);
    }

    cg->indent--;
    emit_indent(cg);
    /* Float fast path only when *both* operands are numbers (one a float);
     * otherwise (e.g. Vec3 * 2.0) dispatch so operator overloads run */
    fprintf(cg->out, "} else if ((CLAY_IS_TAGGED_FLOAT(%s) || CLAY_IS_INT(%s)) && "
                     "(CLAY_IS_TAGGED_FLOAT(%s) || CLAY_IS_INT(%s))) {\n",
            left, left, right, right);
    cg->indent++;
    emit_indent(cg);

    /* Direct float operations for common cases */
    if (strcmp(op, "+") == 0) {
        fprintf(cg->out, "%s = clay_float_tag(clay_to_float(%s) + clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, "-") == 0) {
        fprintf(cg->out, "%s = clay_float_tag(clay_to_float(%s) - clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, "*") == 0) {
        fprintf(cg->out, "%s = clay_float_tag(clay_to_float(%s) * clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, "/") == 0) {
        /* Float division follows IEEE 754 (x / 0.0 → inf/nan), like the VM */
        fprintf(cg->out, "%s = clay_float_tag(clay_to_float(%s) / clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, "==") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_float(%s) == clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, "!=") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_float(%s) != clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, "<") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_float(%s) < clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, ">") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_float(%s) > clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, "<=") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_float(%s) <= clay_to_float(%s));\n", t, left, right);
    } else if (strcmp(op, ">=") == 0) {
        fprintf(cg->out, "%s = CLAY_BOOL(clay_to_float(%s) >= clay_to_float(%s));\n", t, left, right);
    } else {
        fprintf(cg->out, "%s = clay_send_owned(%s, \"%s\", 1, (ClayValue[]){%s});\n",
                t, left, op, right);
    }

    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "} else {\n");
    cg->indent++;
    emit_indent(cg);
    fprintf(cg->out, "%s = clay_send_owned(%s, \"%s\", 1, (ClayValue[]){%s});\n",
            t, left, op, right);
    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "}\n");

    free(left);
    free(right);
    push_owned_temp(cg, t);
    return t;
}

static char *emit_block(CodeGen *cg, AstNode *node) {
    int loop_owner = cg->next_loop_owner;
    cg->next_loop_owner = 0;
    const char *fname = lookup_name(node);
    if (!fname) {
        fprintf(stderr, "codegen: block has no pre-assigned name\n");
        return NULL;
    }

    /* Scan for captured variables from enclosing scope */
    char **param_names = NULL;
    int param_count = node->as.block.params.count;
    if (param_count > 0) {
        param_names = (char **)malloc(sizeof(char *) * (size_t)param_count);
        for (int i = 0; i < param_count; i++)
            param_names[i] = node->as.block.params.items[i]->as.ident.name;
    }

    CaptureList caps;
    capture_init(&caps);
    for (int i = 0; i < node->as.block.body.count; i++)
        scan_free_vars(node->as.block.body.items[i], param_names, param_count, &caps, cg);
    free(param_names);

    collect_method_with_captures(fname, NULL, node, &caps);
    collected_methods->loop_owner = loop_owner;
    /* Propagate known slots from enclosing method to block */
    if (cg->in_method && cg->known_slots) {  /* slots and/or methods */
        collected_methods->clone_slots = cg->known_slots;
        collected_methods->clone_slot_count = cg->known_slot_count;
        collected_methods->clone_member_count = cg->known_member_count;
    }

    char *t = temp_name(cg);

    /* Find the MethodDef we just added to get its captures */
    MethodDef *md = collected_methods; /* it's the most recent one */
    if (md->captures.count > 0) {
        /* Create cells for each captured variable (reuse existing cells) */
        for (int i = 0; i < md->captures.count; i++)
            box_local(cg, md->captures.names[i]);
        /* Build env array with cell pointers */
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s_env[] = {", t);
        for (int i = 0; i < md->captures.count; i++) {
            if (i > 0) fprintf(cg->out, ", ");
            fprintf(cg->out, "(ClayValue)(uintptr_t)%s_cell", c_safe_name(md->captures.names[i]));
        }
        fprintf(cg->out, "};\n");
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_VAL(clay_block_new_cells(%s, %s_env, %d));\n",
                t, fname, t, md->captures.count);
    } else {
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_VAL(clay_block_new(%s, NULL, 0));\n", t, fname);
    }
    /* made inside a block: it keeps this block's self (a setMethod block's
     * receiver, say), as VM blocks do: when it uses the method's self, or it
     * is outside any method (it may use self, with nothing to capture) */
    if (cg->fn_is_block && (capture_has(&md->captures, "_method_self") || !is_boxed(cg, "_method_self"))) {
        emit_indent(cg);
        fprintf(cg->out, "clay_block_keep_self(CLAY_OBJ(%s), %s);\n", t, method_self_expr(cg));
    }
    push_owned_temp(cg, t);
    return t;
}

static char *emit_array_lit(CodeGen *cg, AstNode *node) {
    char *t = temp_name(cg);
    emit_indent(cg);
    fprintf(cg->out, "ClayObject *%s_obj = clay_array_new();\n", t);

    for (int i = 0; i < node->as.array_lit.elements.count; i++) {
        char *elem = emit_expr(cg, node->as.array_lit.elements.items[i]);
        emit_indent(cg);
        fprintf(cg->out, "clay_array_append(%s_obj, %s);\n", t, elem);
        free(elem);
    }

    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s = CLAY_VAL(%s_obj);\n", t, t);
    push_owned_temp(cg, t);
    return t;
}

static char *emit_dict_lit(CodeGen *cg, AstNode *node) {
    char *t = temp_name(cg);
    emit_indent(cg);
    fprintf(cg->out, "ClayObject *%s_obj = clay_dict_new();\n", t);

    for (int i = 0; i < node->as.dict_lit.keys.count; i++) {
        AstNode *key_node = node->as.dict_lit.keys.items[i];
        const char *key_str = key_node->as.string_lit.value;
        char *val = emit_expr(cg, node->as.dict_lit.values.items[i]);
        emit_indent(cg);
        fprintf(cg->out, "clay_dict_set(%s_obj, ", t);
        emit_c_string(cg, key_str);
        fprintf(cg->out, ", %s);\n", val);
        free(val);
    }

    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s = CLAY_VAL(%s_obj);\n", t, t);
    push_owned_temp(cg, t);
    return t;
}

static char *emit_try_catch(CodeGen *cg, AstNode *node) {
    /* the try's own line: calling the try block records it in the trace
     * (a bare `try` statement otherwise keeps the previous statement's) */
    emit_line(cg, node);
    char *t = temp_name(cg);
    char *try_tmp = temp_name(cg);
    char *err_tmp = temp_name(cg);

    /* Declare result variable */
    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s;\n", t);

    /* Emit try block as a block object */
    char *try_block = emit_expr(cg, node->as.try_catch.try_block);

    /* Emit catch block if present */
    char *catch_block = NULL;
    if (node->as.try_catch.catch_block) {
        catch_block = emit_expr(cg, node->as.try_catch.catch_block);
    }

    /* Emit finally block if present */
    char *finally_block = NULL;
    if (node->as.try_catch.finally_block) {
        finally_block = emit_expr(cg, node->as.try_catch.finally_block);
    }

    /* Declare try frame and push error frame */
    emit_indent(cg);
    fprintf(cg->out, "ClayTryFrame _try_%s;\n", t);
    emit_indent(cg);
    fprintf(cg->out, "if (clay_try_push(&_try_%s) == 0) {\n", t);
    cg->indent++;

    /* Execute try block */
    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s = clay_send_val(%s, \"value\", 0, NULL);\n", try_tmp, try_block);
    emit_indent(cg);
    fprintf(cg->out, "clay_try_pop();\n");
    emit_indent(cg);
    fprintf(cg->out, "%s = %s;\n", t, try_tmp);

    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "} else {\n");
    cg->indent++;

    /* Error was raised — get the error value */
    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s = clay_error_stack.current_error; /* owned */\n", err_tmp);
    /* released by an unwind if the catch or finally block raises */
    emit_indent(cg);
    fprintf(cg->out, "clay_uw_temp(&%s);\n", err_tmp);

    /* break / continue / non-local return pass through: run finally, re-raise */
    emit_indent(cg);
    fprintf(cg->out, "if (clay_is_control_signal(%s)) {", err_tmp);
    if (finally_block)
        fprintf(cg->out, " clay_release_val(clay_send_val(%s, \"value\", 0, NULL));", finally_block);
    fprintf(cg->out, " clay_uw_drop(1); clay_raise(%s); }\n", err_tmp);

    if (!catch_block) {
        /* no catch: the error isn't handled — run finally, then re-raise */
        emit_indent(cg);
        if (finally_block)
            fprintf(cg->out, "clay_release_val(clay_send_val(%s, \"value\", 0, NULL));\n",
                    finally_block);
        else
            fprintf(cg->out, "%s = CLAY_NIL;\n", t);
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_drop(1);\n");
        emit_indent(cg);
        fprintf(cg->out, "clay_raise(%s);\n", err_tmp);
    } else if (finally_block) {
        /* finally must also run if the catch block raises */
        emit_indent(cg);
        fprintf(cg->out, "ClayTryFrame _catch_%s;\n", t);
        emit_indent(cg);
        fprintf(cg->out, "if (clay_try_push(&_catch_%s) == 0) {\n", t);
        cg->indent++;
        emit_indent(cg);
        fprintf(cg->out, "%s = clay_send_val(%s, \"value\", 1, (ClayValue[]){ %s });\n",
                t, catch_block, err_tmp);
        emit_indent(cg);
        fprintf(cg->out, "clay_try_pop();\n");
        cg->indent--;
        emit_indent(cg);
        fprintf(cg->out, "} else {\n");
        cg->indent++;
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s_raised = clay_error_stack.current_error;\n", t);
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_drop(1);\n");
        emit_indent(cg);
        fprintf(cg->out, "clay_release_val(%s);\n", err_tmp);
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_temp(&%s_raised);\n", t);
        emit_indent(cg);
        fprintf(cg->out, "clay_release_val(clay_send_val(%s, \"value\", 0, NULL));\n",
                finally_block);
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_drop(1);\n");
        emit_indent(cg);
        fprintf(cg->out, "clay_raise(%s_raised);\n", t);
        cg->indent--;
        emit_indent(cg);
        fprintf(cg->out, "}\n");
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_drop(1);\n");
        emit_indent(cg);
        fprintf(cg->out, "clay_release_val(%s);\n", err_tmp);
    } else {
        emit_indent(cg);
        fprintf(cg->out, "%s = clay_send_val(%s, \"value\", 1, (ClayValue[]){ %s });\n",
                t, catch_block, err_tmp);
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_drop(1);\n");
        emit_indent(cg);
        fprintf(cg->out, "clay_release_val(%s);\n", err_tmp);
    }

    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "}\n");

    /* Finally block — always executed; the result is released if it raises */
    if (finally_block) {
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_temp(&%s);\n", t);
        emit_indent(cg);
        fprintf(cg->out, "clay_release_val(clay_send_val(%s, \"value\", 0, NULL));\n", finally_block);
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_drop(1);\n");
        free(finally_block);
    }

    free(try_block);
    if (catch_block) free(catch_block);
    free(try_tmp);
    free(err_tmp);
    push_owned_temp(cg, t);
    return t;
}

static char *emit_raise(CodeGen *cg, AstNode *node) {
    char *val = emit_expr(cg, node->as.raise.expr);

    /* clay_raise takes a reference: own the value, and if it is a string,
     * wrap it in an Error object */
    char *t = temp_name(cg);
    int moved = is_owned_temp(cg, val);
    emit_retains(cg, val, 1 - moved);
    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s = %s;\n", t, val);
    if (moved) {
        /* the temp's reference is the error's now: not the unwinder's to release */
        emit_indent(cg);
        fprintf(cg->out, "%s = CLAY_NIL;\n", val);
    }
    emit_indent(cg);
    fprintf(cg->out, "if (CLAY_IS_PTR(%s) && !CLAY_IS_NIL(%s) && CLAY_OBJ(%s)->type == CLAY_TYPE_STRING) {\n",
            t, t, t);
    cg->indent++;
    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s_s = %s;\n", t, t);
    emit_indent(cg);
    fprintf(cg->out, "%s = CLAY_VAL(clay_error_new(clay_string_data(CLAY_OBJ(%s_s)), \"RuntimeError\"));\n", t, t);
    emit_indent(cg);
    fprintf(cg->out, "clay_release_val(%s_s);\n", t);
    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "}\n");
    emit_indent(cg);
    fprintf(cg->out, "clay_raise(%s);\n", t);

    free(val);
    return t;
}

/* foo(args): does foo resolve to a slot or method of self (emit_ident's
 * clay_get_slot branches) rather than a variable? Then the call is
 * `self foo(args)`; otherwise `foo value(args)`. bc_compiler.c's
 * bc_name_is_self_slot and clay-codegen agree. */
static int call_targets_self(CodeGen *cg, const char *name) {
    if (has_slot_flag(cg, name)) return 0;
    if (cg->in_method && cur_method_ctx && is_known_member(cg, name) &&
        !is_fn_local(cg, name) && !is_boxed(cg, name))
        return 1;
    if (is_boxed(cg, name) || is_local(cg, name) || is_builtin_global(name)) return 0;
    return cg->in_method;
}

static char *emit_inline_if(CodeGen *cg, AstNode *node, int want_value);
static char *emit_inline_while(CodeGen *cg, AstNode *node, int want_value);
static char *emit_inline_count(CodeGen *cg, AstNode *node, int want_value);

static char *emit_expr(CodeGen *cg, AstNode *node) {
    if (!node) return NULL;
    if (cg->in_function && ast_is_inline_if(node)) return emit_inline_if(cg, node, 1);
    if (cg->in_function && ast_is_inline_while(node)) return emit_inline_while(cg, node, 1);
    if (cg->in_function && ast_inline_count_kind(node)) return emit_inline_count(cg, node, 1);
    if (node->type == NODE_SEND && node->as.send.is_call &&
        call_targets_self(cg, node->as.send.receiver->as.ident.name)) {
        AstNode self_node = *node->as.send.receiver;
        self_node.type = NODE_SELF;
        self_node.as.int_lit.value = 0;
        AstNode send = *node;
        send.as.send.receiver = &self_node;
        send.as.send.message = node->as.send.receiver->as.ident.name;
        send.as.send.is_call = 0;
        return emit_send(cg, &send);
    }
    switch (node->type) {
        case NODE_INT_LIT:    return emit_int_lit(cg, node);
        case NODE_FLOAT_LIT:  return emit_float_lit(cg, node);
        case NODE_STRING_LIT: return emit_string_lit(cg, node);
        case NODE_IDENT:      return emit_ident(cg, node);
        case NODE_SELF:       return emit_self(cg, node);
        case NODE_SEND:       return emit_send(cg, node);
        case NODE_BINARY:     return emit_binary(cg, node);
        case NODE_BLOCK:      return emit_block(cg, node);
        case NODE_ARRAY_LIT:  return emit_array_lit(cg, node);
        case NODE_DICT_LIT:   return emit_dict_lit(cg, node);
        case NODE_TRY_CATCH:  return emit_try_catch(cg, node);
        case NODE_RAISE:      return emit_raise(cg, node);
        case NODE_CLONE: {
            /* Inline clone expression (e.g. Object clone {} inside methods) */
            char *proto = emit_expr(cg, node->as.clone.proto);
            if (!proto) return NULL;
            char *t = temp_name(cg);
            emit_indent(cg);
            fprintf(cg->out, "ClayValue %s = CLAY_VAL(clay_clone(CLAY_OBJ(%s)));\n", t, proto);
            free(proto);
            /* Emit slot/method members on the new clone */
            for (int i = 0; i < node->as.clone.members.count; i++) {
                AstNode *member = node->as.clone.members.items[i];
                if (member->type == NODE_SLOT_DEF) {
                    char *val = emit_expr(cg, member->as.slot_def.value);
                    if (val) {
                        emit_indent(cg);
                        fprintf(cg->out, "clay_set_slot(CLAY_OBJ(%s), \"%s\", %s);\n",
                                t, member->as.slot_def.name, val);
                        free(val);
                    }
                } else if (member->type == NODE_METHOD_DEF) {
                    const char *fname = lookup_name(member);
                    if (fname) {
                        collect_method(fname, NULL, member);
                        emit_indent(cg);
                        fprintf(cg->out, "clay_set_method(CLAY_OBJ(%s), \"%s\", %s);\n",
                                t, member->as.method_def.name, fname);
                    }
                }
            }
            push_owned_temp(cg, t);
            return t;
        }
        default:
            fprintf(stderr, "codegen: unhandled node type %d\n", node->type);
            return NULL;
    }
}

/* At method/block entry: declare each local created by a top-level bare
 * assignment, with its implicit-slot flag (does self already have the slot?) */
static void emit_slot_fallback_decls(CodeGen *cg, NodeList *body) {
    for (int i = 0; i < body->count; i++) {
        AstNode *stmt = body->items[i];
        if (!stmt || stmt->type != NODE_ASSIGN) continue;
        const char *name = stmt->as.assign.name;
        if (is_fn_local(cg, name) || is_known_slot(cg, name) || is_builtin_global(name))
            continue;
        char flag[160], cname[160];
        slot_flag_name(name, flag, sizeof(flag));
        snprintf(cname, sizeof(cname), "%s", c_safe_name(name));
        fprintf(cg->out, "    ClayValue %s = CLAY_NIL;\n", cname);
        fprintf(cg->out, "    ClayValue %s = clay_has_slot(%s, \"%s\") ? CLAY_TRUE : CLAY_FALSE;\n",
                flag, method_self_expr(cg), name);
        push_local(cg, name);
        push_local(cg, flag);
        fn_track_var(cg, name);
    }
}

/* At entry to a top-level block: an assignment to a name that is only another
 * file's top-level variable makes a local of the block, declared here so it
 * hides the file-scope static for the whole body (and for nested blocks,
 * which capture it) */
static void emit_shadow_decls(CodeGen *cg, NodeList *body) {
    for (int i = 0; i < body->count; i++) {
        AstNode *stmt = body->items[i];
        if (!stmt || stmt->type != NODE_ASSIGN) continue;
        const char *name = stmt->as.assign.name;
        if (!is_toplevel_var(cg, name) || is_builtin_global(name) ||
            toplevel_in_file(cg, name, stmt->file))
            continue;
        fprintf(cg->out, "    ClayValue %s = CLAY_NIL;\n", c_safe_name(name));
        push_local(cg, name);
        fn_track_var(cg, name);
    }
}

/* Store val into variable `name` (a C local or its cell), releasing the old
 * value. `extra` retains are emitted first (see the ownership notes). */
static void emit_var_store(CodeGen *cg, const char *name, const char *val, int extra) {
    emit_retains(cg, val, extra);
    emit_indent(cg);
    if (is_boxed(cg, name)) {
        fprintf(cg->out, "clay_var_set(&%s_cell->value, %s);\n", c_safe_name(name), val);
    } else if (is_shared_var(cg, name)) {
        fprintf(cg->out, "clay_var_set(&%s, %s);\n", c_safe_name(name), val);
    } else {
        char cname[160];
        snprintf(cname, sizeof(cname), "%s", c_safe_name(name));
        fprintf(cg->out, "clay_release_val(%s); %s = %s;\n", cname, cname, val);
    }
}

/* Emit a write of `val` to flagged name `name` (slot or local per its flag).
 * `own` is 1 if val is an owned temp; __rv will also take a reference. */
static void emit_flagged_write(CodeGen *cg, const char *name, const char *val, int own) {
    char flag[200];
    slot_flag_expr(cg, name, flag, sizeof(flag));
    emit_indent(cg);
    fprintf(cg->out, "if (CLAY_IS_TRUTHY(%s)) {\n", flag);
    cg->indent++;
    emit_retains(cg, val, 1 - own);            /* __rv; clay_set_slot retains itself */
    emit_indent(cg);
    fprintf(cg->out, "clay_set_slot(%s, \"%s\", %s);\n", method_self_expr(cg), name, val);
    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "} else {\n");
    cg->indent++;
    emit_var_store(cg, name, val, 2 - own);    /* variable + __rv */
    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "}\n");
}

/* A top-level `name = value` statement in a method (is_method = 1) or block
 * body, including __rv bookkeeping and temp cleanup. */
static void emit_fn_assign(CodeGen *cg, AstNode *stmt, int is_method) {
    const char *name = stmt->as.assign.name;
    emit_line(cg, stmt);
    char *val = emit_expr(cg, stmt->as.assign.value);
    if (!val) return;
    int own = is_owned_temp(cg, val);
    if (has_slot_flag(cg, name) && !is_known_slot(cg, name)) {
        emit_flagged_write(cg, name, val, own);
    } else if (is_known_slot(cg, name) && !is_fn_local(cg, name)) {
        /* Known slot from the enclosing clone → write to the method's self
         * (even if a top-level variable has the same name; a parameter or
         * local of the method still wins, in a block too, as in the VM) */
        emit_retains(cg, val, 1 - own);
        emit_indent(cg);
        fprintf(cg->out, "clay_set_slot(%s, \"%s\", %s);\n", method_self_expr(cg), name, val);
    } else if (is_boxed(cg, name) ||
               (is_method ? is_method_local(cg, name) : is_fn_local(cg, name))) {
        emit_var_store(cg, name, val, 2 - own);
    } else {
        /* New local variable */
        emit_retains(cg, val, 2 - own);
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = %s;\n", c_safe_name(name), val);
        push_local(cg, name);
        fn_track_var(cg, name);
    }
    emit_rv_set(cg, val);
    emit_temp_cleanup(cg, val);
    free(val);
}

/* An expression statement in a method/block body: its value becomes __rv */
static void emit_fn_expr_stmt(CodeGen *cg, AstNode *stmt) {
    emit_line(cg, stmt);
    char *val = emit_expr(cg, stmt);
    if (!val) return;
    emit_retains(cg, val, 1 - is_owned_temp(cg, val));
    emit_rv_set(cg, val);
    emit_temp_cleanup(cg, val);
    free(val);
}

/* Declare a parameter from argv[i], holding its own reference */
static void emit_param_decl(CodeGen *cg, const char *pname, int i, AstNode *default_expr) {
    char cname[160];
    snprintf(cname, sizeof(cname), "%s", c_safe_name(pname));
    if (!default_expr) {
        fprintf(cg->out, "    ClayValue %s = (argc > %d) ? argv[%d] : CLAY_NIL;\n", cname, i, i);
        fprintf(cg->out, "    clay_retain_val(%s);\n", cname);
    } else {
        fprintf(cg->out, "    ClayValue %s = CLAY_NIL;\n", cname);
        fprintf(cg->out, "    if (argc > %d) { %s = argv[%d]; clay_retain_val(%s); } else {\n",
                i, cname, i, cname);
        int saved = cg->indent;
        cg->indent = 2;
        int mark = cg->owned_temp_count;
        char *def = emit_expr(cg, default_expr);
        if (def) {
            emit_retains(cg, def, 1 - is_owned_temp(cg, def));
            emit_indent(cg);
            fprintf(cg->out, "%s = %s;\n", cname, def);
            emit_temp_cleanup_from(cg, mark, def);
            free(def);
        }
        cg->indent = saved;
        fprintf(cg->out, "    }\n");
    }
    push_local(cg, pname);
    fn_track_var(cg, pname);
}

/* --- Inlined ifTrue/ifFalse ---
 * In a method or block function, `c ifTrue { ... }` / `c ifFalse { ... }` with
 * a parameterless block literal (ast_is_inline_if) runs the block's
 * statements in a C `if`, as bc_compiler.c's bc_emit_inline_if does (see
 * there for the semantics). The block's own variables (the ones a block
 * function would declare) are C locals of the branch, nil and with their
 * implicit-slot flags set each time it runs, released when it ends; captured
 * ones get a fresh cell each run. Its value goes to `dest` (via __rv, which
 * the enclosing statement sets again afterwards). */
typedef struct InlineScope {
    struct InlineScope *outer;
    const char *dest;     /* receives the body's value (owned), or NULL */
    char **vars;          /* owned C variables declared for the body */
    int var_count;
    char **cells;         /* cells made for the body */
    int cell_count;
    char label[32];       /* end of the body (a top-level block's `return`) */
    int label_used;
} InlineScope;

static void emit_fn_body_stmt(CodeGen *cg, AstNode *stmt, int is_method, int want_value);
static void emit_stmt(CodeGen *cg, AstNode *node);

/* Release what the inlined bodies around a `return` that leaves the function
 * own: their variables and cells, and the enclosing statements' temps (left
 * on the lists for the code after the body) */
static void emit_inline_exit_releases(CodeGen *cg) {
    for (InlineScope *sc = (InlineScope *)cg->inline_scope; sc; sc = sc->outer) {
        for (int i = 0; i < sc->var_count; i++) {
            emit_indent(cg);
            fprintf(cg->out, "clay_release_val(%s);\n", c_safe_name(sc->vars[i]));
        }
        for (int i = 0; i < sc->cell_count; i++) {
            emit_indent(cg);
            fprintf(cg->out, "clay_cell_release(%s_cell);\n", c_safe_name(sc->cells[i]));
        }
    }
    for (int i = 0; i < cg->temp_base; i++) emit_temp_release(cg, i);
}

/* Would `name = v` in a block function make a new local of the block?
 * (emit_fn_assign's last case; another file's top-level variable also does
 * in a top-level block, see emit_shadow_decls) */
static int inline_new_local(CodeGen *cg, AstNode *stmt) {
    const char *name = stmt->as.assign.name;
    if (has_slot_flag(cg, name) || is_known_slot(cg, name) || is_boxed(cg, name)) return 0;
    if (!is_fn_local(cg, name)) return 1;
    return !cur_method_ctx && is_toplevel_var(cg, name) && !is_builtin_global(name) &&
           !toplevel_in_file(cg, name, stmt->file);
}

/* pname: a counting loop's parameter, a variable of the body set to pinit
 * (an int expression) each run; NULL for none */
static void emit_inline_body_p(CodeGen *cg, NodeList *body, const char *dest,
                               const char *pname, const char *pinit) {
    InlineScope sc;
    memset(&sc, 0, sizeof(sc));
    sc.outer = (InlineScope *)cg->inline_scope;
    sc.dest = dest;
    snprintf(sc.label, sizeof(sc.label), "__inl_end_%d", cg->temp_counter++);
    int saved_base = cg->temp_base;
    int saved_locals = cg->local_count;
    int saved_boxed = cg->boxed_count;
    int cap = 0;
    char mark[32];   /* the unwind list before the block's variables */
    snprintf(mark, sizeof(mark), "__uw_inl_%d", cg->temp_counter++);
    int marked = 0;

    if (pname) {
        emit_indent(cg);
        fprintf(cg->out, "int %s = clay_uw_mark();\n", mark);
        marked = 1;
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = clay_int(%s); clay_uw_var(&%s);\n",
                c_safe_name(pname), pinit, c_safe_name(pname));
        push_local(cg, pname);
        name_list_push(&sc.vars, &sc.var_count, &cap, pname);
    }

    /* the block's variables, nil (and their flags set) each time it runs */
    for (int i = 0; i < body->count; i++) {
        AstNode *stmt = body->items[i];
        if (!stmt || stmt->type != NODE_ASSIGN || !inline_new_local(cg, stmt)) continue;
        const char *name = stmt->as.assign.name;
        int is_new = 1;
        for (int k = saved_locals; k < cg->local_count; k++)
            if (strcmp(cg->local_names[k], name) == 0) is_new = 0;
        if (!is_new) continue;
        if (!marked) {
            emit_indent(cg);
            fprintf(cg->out, "int %s = clay_uw_mark();\n", mark);
            marked = 1;
        }
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_NIL; clay_uw_var(&%s);\n",
                c_safe_name(name), c_safe_name(name));
        push_local(cg, name);
        name_list_push(&sc.vars, &sc.var_count, &cap, name);
        if (is_local(cg, "_method_self") && !is_builtin_global(name)) {
            char flag[160];
            slot_flag_name(name, flag, sizeof(flag));
            emit_indent(cg);
            fprintf(cg->out, "ClayValue %s = clay_has_slot(%s, \"%s\") ? CLAY_TRUE : CLAY_FALSE;\n",
                    flag, method_self_expr(cg), name);
            push_local(cg, flag);
        }
    }
    /* the ones blocks made here capture: a fresh cell each run */
    int boxed_from = cg->boxed_count;
    prebox_captures_list(cg, body);
    cap = 0;
    if (!marked && cg->boxed_count > boxed_from) {
        /* (the cells are made above: they are the list's top entries) */
        emit_indent(cg);
        fprintf(cg->out, "int %s = clay_uw_mark();\n", mark);
        marked = 1;
    }
    for (int i = boxed_from; i < cg->boxed_count; i++) {
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_cell(&%s_cell);\n", c_safe_name(cg->boxed_names[i]));
        name_list_push(&sc.cells, &sc.cell_count, &cap, cg->boxed_names[i]);
    }

    cg->inline_scope = &sc;
    cg->temp_base = cg->owned_temp_count;
    for (int i = 0; i < body->count; i++)
        emit_fn_body_stmt(cg, body->items[i], 0, dest && i == body->count - 1);
    AstNode *last = body->count > 0 ? body->items[body->count - 1] : NULL;
    if (dest && last && last->type != NODE_RETURN && last->type != NODE_BREAK &&
        last->type != NODE_CONTINUE && last->type != NODE_DESTRUCTURE) {
        emit_indent(cg);
        fprintf(cg->out, "%s = __rv; clay_retain_val(%s);\n", dest, dest);
    }
    if (sc.label_used) {
        emit_indent(cg);
        fprintf(cg->out, "%s: ;\n", sc.label);
    }
    if (marked) {
        /* (clay_uw_drop only drops temporaries) */
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_reset(%s);\n", mark);
    }
    for (int i = 0; i < sc.var_count; i++) {
        emit_indent(cg);
        fprintf(cg->out, "clay_release_val(%s);\n", c_safe_name(sc.vars[i]));
        free(sc.vars[i]);
    }
    for (int i = 0; i < sc.cell_count; i++) {
        emit_indent(cg);
        fprintf(cg->out, "clay_cell_release(%s_cell);\n", c_safe_name(sc.cells[i]));
        free(sc.cells[i]);
    }
    free(sc.vars);
    free(sc.cells);
    cg->temp_base = saved_base;
    cg->inline_scope = sc.outer;
    while (cg->local_count > saved_locals) free(cg->local_names[--cg->local_count]);
    while (cg->boxed_count > saved_boxed) free(cg->boxed_names[--cg->boxed_count]);
}

static void emit_inline_body(CodeGen *cg, NodeList *body, const char *dest) {
    emit_inline_body_p(cg, body, dest, NULL, NULL);
}

static int is_compare_op(AstNode *n) {
    if (!n || n->type != NODE_BINARY) return 0;
    const char *op = n->as.binary.op;
    return strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 || strcmp(op, "<") == 0 ||
           strcmp(op, ">") == 0 || strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0;
}

/* Open `if (<cond sel matches>) {`. A comparison is tested directly; anything
 * else through clay_cond_test. Returns the receiver's temp (NULL for a
 * comparison, whose value is true or false). */
static char *emit_if_open(CodeGen *cg, AstNode *send, AstNode *cond, int want_true, int chain) {
    char *recv = NULL;
    if (is_compare_op(cond)) {
        char *b = emit_binary(cg, cond);
        emit_indent(cg);
        fprintf(cg->out, "if (%sCLAY_IS_TRUTHY(%s)) {\n", want_true ? "" : "!", b);
        free(b);
    } else {
        recv = emit_expr(cg, cond);
        emit_line(cg, send);
        emit_indent(cg);
        fprintf(cg->out, "if (clay_cond_test(%s, %d, %d)) {\n", recv, want_true, chain);
    }
    cg->indent++;
    return recv;
}

static void emit_if_else(CodeGen *cg) {
    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "} else {\n");
    cg->indent++;
}

static void emit_if_close(CodeGen *cg) {
    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "}\n");
}

static char *emit_inline_if(CodeGen *cg, AstNode *node, int want_value) {
    AstNode *recv = node->as.send.receiver;
    NodeList *body = &node->as.send.args.items[0]->as.block.body;
    int is_true = strcmp(node->as.send.message, "ifTrue") == 0;

    /* cells for what blocks inside capture outlive the branches */
    prebox_captures(cg, node);
    char *t = NULL;
    if (want_value) {
        t = temp_name(cg);
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_NIL;\n", t);
        push_owned_temp(cg, t);
    }

    if (ast_is_inline_if_pair(node)) {
        /* c s1 { a } s2 { b }: a when s1 matches c, else b */
        int first_true = strcmp(recv->as.send.message, "ifTrue") == 0;
        free(emit_if_open(cg, recv, recv->as.send.receiver, first_true, 1));
        emit_inline_body(cg, &recv->as.send.args.items[0]->as.block.body, t);
        emit_if_else(cg);
        emit_inline_body(cg, body, t);
        emit_if_close(cg);
        return t;
    }

    char *r = emit_if_open(cg, node, recv, is_true, 0);
    emit_inline_body(cg, body, t);
    if (want_value) {
        /* a lone ifTrue/ifFalse gives a condition result; a comparison's
         * receiver is true or false, so `true` stands in for it */
        const char *rv = r ? r : "CLAY_TRUE";
        emit_indent(cg);
        fprintf(cg->out, "{ ClayValue __v = %s; %s = clay_cond_ran(%s, __v); clay_release_val(__v); }\n",
                t, t, rv);
        emit_if_else(cg);
        emit_indent(cg);
        fprintf(cg->out, "%s = clay_cond_skipped(%s);\n", t, rv);
    }
    emit_if_close(cg);
    free(r);
    return t;
}

/* --- Inlined whileTrue/whileFalse ---
 * A loop whose breaks and continues can all be jumps (ast_is_inline_while)
 * is a C `for (;;)` running both blocks as inlined bodies, as
 * bc_emit_inline_while does. Each run starts from the unwind mark __lp_<id>;
 * a break or continue releases what the inlined bodies inside the loop and
 * their statements own, then jumps to __brk_<id> / __cont_<id>. The loop's
 * value (the body's last) is kept in its result temp. */
typedef struct InlineLoop {
    InlineScope *scope;   /* cg->inline_scope outside the loop */
    int temp_mark;        /* owned temps from here are the body's statements' */
    int id;
    int cont_used;
    int brk_used;
    const char *nil_res;  /* a break or continue sets this to nil (times' value) */
} InlineLoop;

/* break / continue of the inlined loop being emitted */
static void emit_loop_jump(CodeGen *cg, InlineLoop *lp, int is_break) {
    for (InlineScope *sc = (InlineScope *)cg->inline_scope; sc && sc != lp->scope; sc = sc->outer) {
        for (int i = 0; i < sc->var_count; i++) {
            emit_indent(cg);
            fprintf(cg->out, "clay_release_val(%s);\n", c_safe_name(sc->vars[i]));
        }
        for (int i = 0; i < sc->cell_count; i++) {
            emit_indent(cg);
            fprintf(cg->out, "clay_cell_release(%s_cell);\n", c_safe_name(sc->cells[i]));
        }
    }
    for (int i = lp->temp_mark; i < cg->temp_base; i++) emit_temp_release(cg, i);
    if (lp->nil_res) {
        emit_indent(cg);
        fprintf(cg->out, "clay_release_val(%s); %s = CLAY_NIL;\n", lp->nil_res, lp->nil_res);
    }
    emit_indent(cg);
    fprintf(cg->out, "clay_uw_reset(__lp_%d); goto __%s_%d;\n", lp->id,
            is_break ? "brk" : "cont", lp->id);
    if (!is_break) lp->cont_used = 1;
    else lp->brk_used = 1;
}

static char *emit_inline_while(CodeGen *cg, AstNode *node, int want_value) {
    NodeList *cond = &node->as.send.receiver->as.block.body;
    NodeList *body = &node->as.send.args.items[0]->as.block.body;
    int is_true = strcmp(node->as.send.message, "whileTrue") == 0;

    /* cells for what blocks inside capture outlive the loop */
    prebox_captures(cg, node);
    char *t = NULL;
    if (want_value) {
        t = temp_name(cg);
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_NIL;\n", t);
        push_owned_temp(cg, t);
    }
    InlineLoop lp;
    lp.scope = (InlineScope *)cg->inline_scope;
    lp.temp_mark = cg->owned_temp_count;
    lp.id = cg->temp_counter++;
    lp.cont_used = 0;
    lp.brk_used = 0;
    lp.nil_res = NULL;
    char c[32], b[32];
    snprintf(c, sizeof(c), "__c_%d", lp.id);
    snprintf(b, sizeof(b), "__b_%d", lp.id);

    emit_indent(cg);
    fprintf(cg->out, "for (;;) {\n");
    cg->indent++;
    emit_indent(cg);
    fprintf(cg->out, "int __lp_%d = clay_uw_mark();\n", lp.id);
    emit_indent(cg);
    fprintf(cg->out, "ClayValue %s = CLAY_NIL; clay_uw_temp(&%s);\n", c, c);
    void *outer = cg->inline_loop;
    cg->inline_loop = NULL;   /* a break in the condition is raised */
    emit_inline_body(cg, cond, c);
    emit_indent(cg);
    fprintf(cg->out, "if (%sCLAY_IS_TRUTHY(%s)) { clay_uw_reset(__lp_%d); clay_release_val(%s); goto __brk_%d; }\n",
            is_true ? "!" : "", c, lp.id, c, lp.id);
    emit_indent(cg);
    fprintf(cg->out, "clay_uw_reset(__lp_%d); clay_release_val(%s);\n", lp.id, c);
    if (want_value) {
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_NIL; clay_uw_temp(&%s);\n", b, b);
    }
    cg->inline_loop = &lp;
    emit_inline_body(cg, body, want_value ? b : NULL);
    cg->inline_loop = outer;
    if (want_value) {
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_reset(__lp_%d); clay_release_val(%s); %s = %s;\n", lp.id, t, t, b);
    }
    if (lp.cont_used) {
        emit_indent(cg);
        fprintf(cg->out, "__cont_%d: ;\n", lp.id);
    }
    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "}\n");
    emit_indent(cg);
    fprintf(cg->out, "__brk_%d: ;\n", lp.id);
    return t;
}

/* --- Inlined counting loops ---
 * `n times { |i| ... }` / `(a..b) each { |i| ... }` (ast_inline_count_kind),
 * as bc_emit_inline_count does: a C loop over intptr_t first..last (checked
 * by clay_times_count / clay_range_bound), tested before the first run and
 * after each. The parameter (renamed by the prewalk) is a variable of the
 * body, set from the counter each run. times' value is the body's last (nil
 * after a break or continue); each's the range (nil after a break). */
static char *emit_inline_count(CodeGen *cg, AstNode *node, int want_value) {
    int kind = ast_inline_count_kind(node);
    AstNode *recv = node->as.send.receiver;
    NodeList *body = &node->as.send.args.items[0]->as.block.body;
    int times_value = want_value && kind == AST_COUNT_TIMES;

    /* cells for what blocks inside capture outlive the loop */
    prebox_captures(cg, node);
    char *t = NULL;
    if (want_value) {
        t = temp_name(cg);
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_NIL;\n", t);
        push_owned_temp(cg, t);
    }
    InlineLoop lp;
    lp.scope = (InlineScope *)cg->inline_scope;
    lp.temp_mark = cg->owned_temp_count;
    lp.id = cg->temp_counter++;
    lp.cont_used = 0;
    lp.brk_used = 0;
    lp.nil_res = times_value ? t : NULL;
    if (kind == AST_COUNT_TIMES) {
        char *n = emit_expr(cg, recv);
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "intptr_t __k_%d = 0, __last_%d = clay_times_count(%s) - 1;\n",
                lp.id, lp.id, n ? n : "CLAY_NIL");
        free(n);
    } else {
        char *a = emit_expr(cg, recv->as.binary.left);
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "intptr_t __k_%d = clay_range_bound(%s);\n", lp.id, a ? a : "CLAY_NIL");
        char *b = emit_expr(cg, recv->as.binary.right);
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "intptr_t __last_%d = clay_range_bound(%s);\n", lp.id, b ? b : "CLAY_NIL");
        if (want_value) {
            emit_indent(cg);
            fprintf(cg->out, "intptr_t __first_%d = __k_%d;\n", lp.id, lp.id);
        }
        free(a);
        free(b);
    }
    char b[32], k[32];
    snprintf(b, sizeof(b), "__b_%d", lp.id);
    snprintf(k, sizeof(k), "__k_%d", lp.id);

    emit_indent(cg);
    fprintf(cg->out, "if (__k_%d <= __last_%d) for (;;) {\n", lp.id, lp.id);
    cg->indent++;
    emit_indent(cg);
    fprintf(cg->out, "int __lp_%d = clay_uw_mark(); (void)__lp_%d;\n", lp.id, lp.id);
    if (times_value) {
        emit_indent(cg);
        fprintf(cg->out, "ClayValue %s = CLAY_NIL; clay_uw_temp(&%s);\n", b, b);
    }
    void *outer = cg->inline_loop;
    cg->inline_loop = &lp;
    emit_inline_body_p(cg, body, times_value ? b : NULL, ast_count_param(node), k);
    cg->inline_loop = outer;
    if (times_value) {
        emit_indent(cg);
        fprintf(cg->out, "clay_uw_reset(__lp_%d); clay_release_val(%s); %s = %s;\n", lp.id, t, t, b);
    }
    if (lp.cont_used) {
        emit_indent(cg);
        fprintf(cg->out, "__cont_%d: ;\n", lp.id);
    }
    emit_indent(cg);
    fprintf(cg->out, "if (__k_%d >= __last_%d) break;\n", lp.id, lp.id);
    emit_indent(cg);
    fprintf(cg->out, "__k_%d++;\n", lp.id);
    cg->indent--;
    emit_indent(cg);
    fprintf(cg->out, "}\n");
    if (want_value && kind == AST_COUNT_RANGE) {
        emit_indent(cg);
        fprintf(cg->out, "%s = CLAY_VAL(clay_range_new(__first_%d, __last_%d, 1));\n", t, lp.id, lp.id);
    }
    if (lp.brk_used) {
        emit_indent(cg);
        fprintf(cg->out, "__brk_%d: ;\n", lp.id);
    }
    return t;
}

/* A statement of a method (is_method) or block body, or of an inlined body
 * (as a block's); its value becomes __rv. Without want_value an inlined
 * ifTrue/ifFalse statement gives none. */
static void emit_fn_body_stmt(CodeGen *cg, AstNode *stmt, int is_method, int want_value) {
    if (stmt->type == NODE_ASSIGN) {
        emit_fn_assign(cg, stmt, is_method);
    } else if (stmt->type == NODE_SLOT_ASSIGN || stmt->type == NODE_RETURN ||
               stmt->type == NODE_BREAK || stmt->type == NODE_CONTINUE ||
               stmt->type == NODE_DESTRUCTURE) {
        emit_stmt(cg, stmt);
    } else if (!want_value && ast_is_inline_if(stmt)) {
        emit_line(cg, stmt);
        emit_inline_if(cg, stmt, 0);
        emit_temp_cleanup(cg, NULL);
    } else if (!want_value && ast_is_inline_while(stmt)) {
        emit_line(cg, stmt);
        emit_inline_while(cg, stmt, 0);
        emit_temp_cleanup(cg, NULL);
    } else if (!want_value && ast_inline_count_kind(stmt)) {
        emit_line(cg, stmt);
        emit_inline_count(cg, stmt, 0);
        emit_temp_cleanup(cg, NULL);
    } else {
        emit_fn_expr_stmt(cg, stmt);
    }
}

/* --- Emit statements --- */

static void emit_stmt(CodeGen *cg, AstNode *node) {
    if (!node) return;

    if (node->type == NODE_ASSIGN) {
        emit_line(cg, node);
        char *val = emit_expr(cg, node->as.assign.value);
        if (!val) return;
        /* Auto-set _name on bare clone: X = Y clone, on the value before it
         * is stored (reading the variable back could get another thread's) */
        if (node->as.assign.value && node->as.assign.value->type == NODE_SEND &&
            strcmp(node->as.assign.value->as.send.message, "clone") == 0) {
            emit_indent(cg);
            fprintf(cg->out, "clay_set_slot_take(CLAY_OBJ(%s), \"_name\", CLAY_VAL(clay_string_new(\"%s\")));\n",
                    val, node->as.assign.name);
        }
        /* The variable takes a reference (an owned temp's, or a new one) */
        emit_var_store(cg, node->as.assign.name, val, 1 - is_owned_temp(cg, val));
        emit_temp_cleanup(cg, val);
        free(val);
        return;
    }

    /* Destructuring: [a, b, c] = expr */
    if (node->type == NODE_DESTRUCTURE) {
        emit_line(cg, node);
        char *src = emit_expr(cg, node->as.destructure.value);
        if (!src) return;
        /* Store source in a temp to avoid re-evaluation */
        emit_indent(cg);
        fprintf(cg->out, "ClayValue __destr_src = %s;\n", src);
        for (int i = 0; i < node->as.destructure.targets.count; i++) {
            const char *tname = node->as.destructure.targets.items[i]->as.ident.name;
            emit_indent(cg);
            fprintf(cg->out, "{ ClayValue __idx = CLAY_INT(%d); ", i);
            if (is_boxed(cg, tname)) {
                fprintf(cg->out, "%s_cell->value = clay_send_val(__destr_src, \"at\", 1, &__idx); }\n",
                        c_safe_name(tname));
            } else {
                fprintf(cg->out, "%s = clay_send_val(__destr_src, \"at\", 1, &__idx); }\n",
                        c_safe_name(tname));
            }
        }
        emit_temp_cleanup(cg, NULL);
        free(src);
        return;
    }

    /* Return: emit expression and early return from method/block */
    if (node->type == NODE_RETURN) {
        emit_line(cg, node);
        if (cg->fn_is_block && is_boxed(cg, "__ret_id")) {
            /* `return` in a block: return from the enclosing method by raising
             * a ReturnSignal (which takes our reference to the value) */
            char *val = node->as.return_stmt.expr ? emit_expr(cg, node->as.return_stmt.expr) : NULL;
            if (val) emit_retains(cg, val, 1 - is_owned_temp(cg, val));
            emit_indent(cg);
            fprintf(cg->out, "{ ClayValue __ret_v = %s;\n", val ? val : "CLAY_NIL");
            cg->indent++;
            emit_temp_cleanup(cg, val);
            emit_inline_exit_releases(cg);
            emit_function_releases(cg);
            emit_indent(cg);
            fprintf(cg->out, "clay_release_val(__rv);\n");
            emit_indent(cg);
            fprintf(cg->out, "clay_raise_return(__ret_v, __ret_id_cell->value); }\n");
            cg->indent--;
            free(val);
            return;
        }
        InlineScope *isc = (InlineScope *)cg->inline_scope;
        if (isc && cg->fn_is_block) {
            /* in a top-level block `return` ends just the inlined block */
            char *val = node->as.return_stmt.expr ? emit_expr(cg, node->as.return_stmt.expr) : NULL;
            if (val && isc->dest) {
                emit_retains(cg, val, 1 - is_owned_temp(cg, val));
                emit_indent(cg);
                fprintf(cg->out, "%s = %s;\n", isc->dest, val);
            }
            emit_temp_cleanup(cg, isc->dest ? val : NULL);
            emit_indent(cg);
            fprintf(cg->out, "goto %s;\n", isc->label);
            isc->label_used = 1;
            free(val);
            return;
        }
        if (node->as.return_stmt.expr) {
            char *val = emit_expr(cg, node->as.return_stmt.expr);
            if (val) {
                emit_retains(cg, val, 1 - is_owned_temp(cg, val));
                emit_rv_set(cg, val);
                emit_temp_cleanup(cg, val);
                free(val);
            }
        } else if (cg->in_function) {
            emit_rv_set(cg, "CLAY_NIL");   /* a bare `return` gives nil */
        }
        if (cg->in_function) {
            emit_inline_exit_releases(cg);
            emit_function_exit(cg);
        } else {
            emit_indent(cg);
            fprintf(cg->out, "return __rv;\n");
        }
        return;
    }

    /* In an inlined loop's body, break and continue jump */
    if ((node->type == NODE_BREAK || node->type == NODE_CONTINUE) && cg->inline_loop) {
        emit_line(cg, node);
        emit_loop_jump(cg, (InlineLoop *)cg->inline_loop, node->type == NODE_BREAK);
        return;
    }

    /* In a block passed to a message, break ends that call and continue
     * ends this run (nil) */
    if (node->type == NODE_BREAK && cg->fn_loop_owner) {
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "clay_raise_break((int)self->as.block.break_id);\n");
        return;
    }
    if (node->type == NODE_CONTINUE && cg->fn_loop_owner) {
        emit_line(cg, node);
        emit_rv_set(cg, "CLAY_NIL");
        emit_inline_exit_releases(cg);
        emit_function_exit(cg);
        return;
    }

    /* Break: raise BreakSignal */
    if (node->type == NODE_BREAK) {
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "clay_raise(CLAY_VAL(clay_BreakSignal));\n");
        return;
    }

    /* Continue: raise ContinueSignal */
    if (node->type == NODE_CONTINUE) {
        emit_line(cg, node);
        emit_indent(cg);
        fprintf(cg->out, "clay_raise(CLAY_VAL(clay_ContinueSignal));\n");
        return;
    }

    /* Slot assignment: receiver slot = value */
    if (node->type == NODE_SLOT_ASSIGN) {
        emit_line(cg, node);
        char *recv = emit_expr(cg, node->as.slot_assign.receiver);
        char *val = emit_expr(cg, node->as.slot_assign.value);
        if (recv && val) {
            emit_indent(cg);
            fprintf(cg->out, "clay_set_slot(CLAY_OBJ(%s), \"%s\", %s);\n",
                    recv, node->as.slot_assign.slot_name, val);
            /* In a method/block the assigned value is the statement's result */
            if (cg->in_function) {
                emit_retains(cg, val, 1);
                emit_rv_set(cg, val);
            }
        }
        /* clay_set_slot retains the value (and __rv took its own), so release all temps */
        emit_temp_cleanup(cg, NULL);
        free(recv);
        free(val);
        return;
    }

    /* Expression statement — emit and discard result */
    char *val = emit_expr(cg, node);
    emit_temp_cleanup(cg, NULL);
    free(val);
    fprintf(cg->out, "\n");
}

/* --- Emit clone --- */

static void emit_clone(CodeGen *cg, AstNode *node, const char *var_name) {
    /* Emit the prototype expression */
    char *proto = emit_expr(cg, node->as.clone.proto);
    if (!proto) return;
    /* the variable's C name (`_Foo` is reserved in C, so it becomes
     * `_cv__Foo`); copied because c_safe_name's buffers rotate */
    char *cvar = strdup(c_safe_name(var_name));

    emit_line(cg, node);
    emit_indent(cg);
    fprintf(cg->out, "/* %s = ... clone({ ... }) */\n", var_name);
    emit_indent(cg);
    fprintf(cg->out, "%s = CLAY_VAL(clay_clone(CLAY_OBJ(%s)));\n", cvar, proto);
    free(proto);

    /* Collect slot names for Io-style assignment in methods */
    int slot_name_count = 0;
    for (int i = 0; i < node->as.clone.members.count; i++) {
        if (node->as.clone.members.items[i]->type == NODE_SLOT_DEF)
            slot_name_count++;
    }
    /* slot names first, then method names (read from self by bare names) */
    int member_count = slot_name_count;
    for (int i = 0; i < node->as.clone.members.count; i++) {
        if (node->as.clone.members.items[i]->type == NODE_METHOD_DEF) member_count++;
    }
    const char **slot_names = NULL;
    if (member_count > 0) {
        slot_names = (const char **)malloc((size_t)member_count * sizeof(const char *));
        int si = 0;
        for (int i = 0; i < node->as.clone.members.count; i++) {
            if (node->as.clone.members.items[i]->type == NODE_SLOT_DEF)
                slot_names[si++] = node->as.clone.members.items[i]->as.slot_def.name;
        }
        for (int i = 0; i < node->as.clone.members.count; i++) {
            if (node->as.clone.members.items[i]->type == NODE_METHOD_DEF)
                slot_names[si++] = node->as.clone.members.items[i]->as.method_def.name;
        }
    }

    /* Emit slot assignments and method registrations */
    for (int i = 0; i < node->as.clone.members.count; i++) {
        AstNode *member = node->as.clone.members.items[i];

        if (member->type == NODE_SLOT_DEF) {
            char *val = emit_expr(cg, member->as.slot_def.value);
            if (!val) continue;
            emit_indent(cg);
            fprintf(cg->out, "clay_set_slot(CLAY_OBJ(%s), \"%s\", %s);\n",
                    cvar, member->as.slot_def.name, val);
            free(val);
        } else if (member->type == NODE_METHOD_DEF) {
            const char *fname = lookup_name(member);
            if (!fname) {
                fprintf(stderr, "codegen: method has no pre-assigned name\n");
                continue;
            }
            collect_method(fname, cvar, member);
            /* Attach clone slot names to the just-collected method */
            collected_methods->clone_slots = slot_names;
            collected_methods->clone_slot_count = slot_name_count;
            collected_methods->clone_member_count = member_count;
            emit_indent(cg);
            fprintf(cg->out, "clay_set_method(CLAY_OBJ(%s), \"%s\", %s);\n",
                    cvar, member->as.method_def.name, fname);
        }
    }

    /* slot_names is shared by all methods; freed when last MethodDef is freed */

    /* Auto-set _name slot to variable name */
    emit_indent(cg);
    fprintf(cg->out, "clay_set_slot_take(CLAY_OBJ(%s), \"_name\", CLAY_VAL(clay_string_new(\"%s\")));\n",
            cvar, var_name);
    /* Clean up any owned temps from slot value expressions */
    emit_temp_cleanup(cg, NULL);
    free(cvar);
}

/* --- Emit method/block function bodies --- */

static void emit_method_bodies(CodeGen *cg) {
    /* Process iteratively: emitting a method body may discover new nested blocks */
    while (collected_methods) {
        /* Reverse the current list */
        MethodDef *reversed = NULL;
        MethodDef *cur = collected_methods;
        while (cur) {
            MethodDef *next = cur->next;
            cur->next = reversed;
            reversed = cur;
            cur = next;
        }
        collected_methods = NULL; /* Clear so new blocks go into fresh list */

        cur = reversed;
        while (cur) {
        AstNode *node = cur->node;
        fprintf(cg->out, "\nstatic ClayValue %s(ClayObject *self, int argc, ClayValue *argv) {\n",
                cur->func_name);
        fprintf(cg->out, "    (void)self; (void)argc; (void)argv;\n");

        /* Enter method context */
        int saved_in_method = cg->in_method;
        int saved_local_count = cg->local_count;
        int saved_boxed_count = cg->boxed_count;
        int saved_method_local_base = cg->method_local_base;
        const char *saved_super_proto = cg->super_proto;
        const char **saved_known_slots = cg->known_slots;
        int saved_known_slot_count = cg->known_slot_count;
        int saved_known_member_count = cg->known_member_count;
        cg->method_local_base = cg->local_count;
        cg->in_method = 1;
        int saved_method_ctx = cur_method_ctx;
        cur_method_ctx = cur->in_method_ctx;
        /* Fresh ownership lists for this function */
        int saved_in_function = cg->in_function;
        cg->in_function = 1;
        cg->fn_var_count = 0;
        cg->fn_cell_count = 0;
        cg->super_proto = cur->obj_context;
        cg->known_slots = cur->clone_slots;
        cg->known_slot_count = cur->clone_slot_count;
        cg->known_member_count = cur->clone_member_count;

        if (node->type == NODE_METHOD_DEF) {
            /* runaway recursion raises instead of overflowing the C stack */
            fprintf(cg->out, "    CLAY_STACK_CHECK();\n");
            fprintf(cg->out, "    clay_trace_enter(CLAY_FRAME_METHOD);\n");
            fprintf(cg->out, "    int __uw = clay_uw_mark();\n");
            /* Too many arguments is an error (same as the VM); fewer is fine */
            fprintf(cg->out, "    if (argc > %d) clay_raise_arity(\"", node->as.method_def.params.count);
            for (const char *c = node->as.method_def.name; *c; c++) {
                if (*c == '"' || *c == '\\') fputc('\\', cg->out);
                fputc(*c, cg->out);
            }
            fprintf(cg->out, "\", %d, argc);\n", node->as.method_def.params.count);
            /* Non-local return: blocks in this method `return` from it by
             * raising a ReturnSignal tagged with this call's id; catch it here.
             * (The frame is pushed before any locals exist; on that path the
             * method's own locals are not released.) */
            if (ast_has_block_return_inlined(&node->as.method_def.body)) {
                fprintf(cg->out,
                    "    ClayValue __ret_id = clay_return_id_next();\n"
                    "    ClayTryFrame __ret_tf;\n"
                    "    if (clay_try_push(&__ret_tf) != 0) {\n"
                    "        ClayValue __ret_v, __ret_err = clay_error_stack.current_error;\n"
                    "        if (clay_return_matches(__ret_err, __ret_id, &__ret_v))\n"
                    "            return clay_return_value(__ret_v, CLAY_VAL(self), argc, argv);\n"
                    "        clay_raise(__ret_err);\n"
                    "    }\n"
                    "    __ret_tf.return_id = __ret_id;\n");
                push_local(cg, "__ret_id");
                cg->fn_has_ret_frame = 1;
            }
            /* Make method's self available for capture by nested blocks */
            push_local(cg, "_method_self");
            /* Register params as locals (each holds its own reference) */
            for (int i = 0; i < node->as.method_def.params.count; i++) {
                AstNode *param = node->as.method_def.params.items[i];
                if (param->type == NODE_ASSIGN)
                    emit_param_decl(cg, param->as.assign.name, i, param->as.assign.value);
                else
                    emit_param_decl(cg, param->as.ident.name, i, NULL);
            }
            fprintf(cg->out, "    ClayValue __rv = CLAY_NIL;\n");
            fprintf(cg->out, "    clay_uw_var(&__rv);\n");
            emit_slot_fallback_decls(cg, &node->as.method_def.body);
            int saved_indent = cg->indent;
            cg->indent = 1;
            NodeList *mbody = &node->as.method_def.body;
            for (int i = 0; i < mbody->count; i++)
                emit_fn_body_stmt(cg, mbody->items[i], 1, i == mbody->count - 1);
            emit_function_exit(cg);
            cg->indent = saved_indent;
            cg->fn_has_ret_frame = 0;
        } else if (node->type == NODE_BLOCK) {
            /* A block that doesn't capture an enclosing method's self is a
             * top-level block; if it is invoked as a method (setMethod or a
             * block-valued slot), its self is that receiver. */
            int saved_fn_is_block = cg->fn_is_block;
            int saved_fn_loop_owner = cg->fn_loop_owner;
            int saved_fn_has_ret_frame = cg->fn_has_ret_frame;
            cg->fn_is_block = 1;
            cg->fn_loop_owner = cur->loop_owner;
            cg->fn_has_ret_frame = 0;
            fprintf(cg->out, "    CLAY_STACK_CHECK();\n");
            fprintf(cg->out, "    clay_trace_enter(CLAY_FRAME_BLOCK);\n");
            fprintf(cg->out, "    int __uw = clay_uw_mark();\n");
            /* A block passed to a message: a continue raised in a block run
             * inside it (a try block, say) ends this run with nil, and a
             * plain break there becomes the one that ends its call. Pushed
             * before any locals exist (the unwind releases them). */
            if (cg->fn_loop_owner) {
                int sub_cont = ast_block_sub_raises(node, NODE_CONTINUE);
                int sub_brk = ast_block_sub_raises(node, NODE_BREAK);
                if (sub_cont || sub_brk) {
                    fprintf(cg->out, "    ClayTryFrame __sig_tf;\n");
                    fprintf(cg->out, "    if (clay_try_push(&__sig_tf) != 0) {\n");
                    fprintf(cg->out, "        ClayValue __sig = clay_error_stack.current_error;\n");
                    if (sub_cont)
                        fprintf(cg->out, "        if (clay_take_signal(__sig, CLAY_SIGNAL_CONTINUE)) return CLAY_NIL;\n");
                    if (sub_brk)
                        fprintf(cg->out, "        if (clay_take_signal(__sig, CLAY_SIGNAL_BREAK)) "
                                "clay_raise_break((int)self->as.block.break_id);\n");
                    fprintf(cg->out, "        clay_raise(__sig);\n");
                    fprintf(cg->out, "    }\n");
                    cg->fn_has_ret_frame = 1;   /* popped on the way out */
                }
            }
            /* the receiver if this run is as a method (setMethod, a block
             * slot); cleared so blocks this one runs don't take it as theirs
             * (the caller puts it back, and so does an unwind) */
            fprintf(cg->out, "    ClayObject *__recv = clay_slot_method_self; (void)__recv;\n");
            fprintf(cg->out, "    clay_slot_method_self = NULL;\n");
            /* Declare captured variables from env as cell pointers */
            int saved_boxed_count = cg->boxed_count;
            for (int i = 0; i < cur->captures.count; i++) {
                fprintf(cg->out, "    ClayCell *%s_cell = (ClayCell *)(uintptr_t)self->as.block.env[%d];\n",
                        c_safe_name(cur->captures.names[i]), i);
                push_local(cg, cur->captures.names[i]);
                push_boxed(cg, cur->captures.names[i]);
            }
            /* Register block params as locals (each holds its own reference) */
            for (int i = 0; i < node->as.block.params.count; i++) {
                AstNode *param = node->as.block.params.items[i];
                emit_param_decl(cg, param->as.ident.name, i, NULL);
            }
            fprintf(cg->out, "    ClayValue __rv = CLAY_NIL;\n");
            fprintf(cg->out, "    clay_uw_var(&__rv);\n");
            /* Inside a method: new bare assignments may resolve to self's slots */
            if (cg->in_method && is_boxed(cg, "_method_self"))
                emit_slot_fallback_decls(cg, &node->as.block.body);
            /* In a top-level block: other files' variables aren't assigned */
            if (!cur_method_ctx)
                emit_shadow_decls(cg, &node->as.block.body);
            int saved_indent = cg->indent;
            cg->indent = 1;
            NodeList *bbody = &node->as.block.body;
            for (int i = 0; i < bbody->count; i++)
                emit_fn_body_stmt(cg, bbody->items[i], 0, i == bbody->count - 1);
            emit_function_exit(cg);
            cg->indent = saved_indent;

            cg->fn_is_block = saved_fn_is_block;
            cg->fn_loop_owner = saved_fn_loop_owner;
            cg->fn_has_ret_frame = saved_fn_has_ret_frame;
            /* Clear boxed state for this block scope */
            while (cg->boxed_count > saved_boxed_count) {
                cg->boxed_count--;
                free(cg->boxed_names[cg->boxed_count]);
            }
        }

        /* Restore context */
        for (int i = 0; i < cg->fn_var_count; i++) free(cg->fn_vars[i]);
        for (int i = 0; i < cg->fn_cell_count; i++) free(cg->fn_cells[i]);
        cg->fn_var_count = 0;
        cg->fn_cell_count = 0;
        cg->in_function = saved_in_function;
        cg->in_method = saved_in_method;
        cur_method_ctx = saved_method_ctx;
        cg->super_proto = saved_super_proto;
        cg->method_local_base = saved_method_local_base;
        cg->known_slots = saved_known_slots;
        cg->known_slot_count = saved_known_slot_count;
        cg->known_member_count = saved_known_member_count;
        /* Clear locals added in this scope */
        while (cg->local_count > saved_local_count) {
            cg->local_count--;
            free(cg->local_names[cg->local_count]);
        }
        /* Clear boxed vars from this scope */
        while (cg->boxed_count > saved_boxed_count) {
            cg->boxed_count--;
            free(cg->boxed_names[cg->boxed_count]);
        }

        fprintf(cg->out, "}\n");

        MethodDef *next = cur->next;
        capture_free(&cur->captures);
        free(cur->func_name);
        free(cur->obj_context);
        free(cur);
        cur = next;
    }
    } /* end while (collected_methods) */
}

/* --- Main emission --- */

void codegen_init(CodeGen *cg, FILE *out, const char *source_file) {
    cg->out = out;
    cg->source_file = source_file;
    cg->files = NULL;
    cg->file_count = 0;
    cg->indent = 1;
    cg->temp_counter = 0;
    cg->method_counter = 0;
    cg->in_method = 0;
    cg->local_names = NULL;
    cg->local_count = 0;
    cg->local_capacity = 0;
    cg->method_local_base = 0;
    cg->toplevel_local_count = 0;
    cg->boxed_names = NULL;
    cg->boxed_count = 0;
    cg->boxed_capacity = 0;
    cg->known_slots = NULL;
    cg->known_slot_count = 0;
    cg->known_member_count = 0;
    cg->owned_temps = NULL;
    cg->owned_temp_count = 0;
    cg->owned_temp_capacity = 0;
    cg->temp_base = 0;
    cg->inline_scope = NULL;
    cg->inline_loop = NULL;
    cg->in_function = 0;
    cg->fn_is_block = 0;
    cg->fn_loop_owner = 0;
    cg->next_loop_owner = 0;
    cg->fn_has_ret_frame = 0;
    cg->plugin_exe_path = NULL;
    cg->native_plugins = NULL;
    cg->native_plugin_count = 0;
    cg->fn_vars = NULL;
    cg->fn_var_count = 0;
    cg->fn_var_capacity = 0;
    cg->fn_cells = NULL;
    cg->fn_cell_count = 0;
    cg->fn_cell_capacity = 0;
}

/* First pass: collect all variable names from assignments and emit as file-scoped statics.
 * This ensures module-level variables are accessible from static method functions
 * that capture them via closures. */
static void collect_vars(AstNode *program, FILE *out) {
    int cap = 64, decl_count = 0;
    const char **declared = (const char **)malloc(sizeof(const char *) * (size_t)cap);
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        AstNode *stmt = program->as.program.stmts.items[i];
        int n = 0;
        AstNode **targets = NULL;
        AstNode *single = NULL;
        if (stmt->type == NODE_ASSIGN) { single = stmt; n = 1; }
        else if (stmt->type == NODE_DESTRUCTURE) {
            targets = stmt->as.destructure.targets.items;
            n = stmt->as.destructure.targets.count;
        }
        for (int j = 0; j < n; j++) {
            const char *name = single ? single->as.assign.name : targets[j]->as.ident.name;
            int found = 0;
            for (int k = 0; k < decl_count; k++) {
                if (strcmp(declared[k], name) == 0) { found = 1; break; }
            }
            if (found) continue;
            if (decl_count == cap) {
                cap *= 2;
                declared = (const char **)realloc(declared, sizeof(const char *) * (size_t)cap);
            }
            declared[decl_count++] = name;
            fprintf(out, "static ClayValue %s = CLAY_NIL;\n", c_safe_name(name));
        }
    }
    free(declared);
}

void codegen_emit(CodeGen *cg, AstNode *program) {
    collected_methods = NULL;
    cg->program = program;

    /* Pre-walk: assign stable function names to all blocks and methods */
    free_name_table();
    prewalk_assign_names(program, NULL);

    /* Register top-level variable names as locals so blocks can capture them */
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        AstNode *stmt = program->as.program.stmts.items[i];
        if (stmt->type == NODE_ASSIGN && !is_local(cg, stmt->as.assign.name)) {
            push_local(cg, stmt->as.assign.name);
        } else if (stmt->type == NODE_DESTRUCTURE) {
            for (int j = 0; j < stmt->as.destructure.targets.count; j++) {
                const char *name = stmt->as.destructure.targets.items[j]->as.ident.name;
                if (!is_local(cg, name)) push_local(cg, name);
            }
        }
    }
    cg->toplevel_local_count = cg->local_count;

    /* The source files, in the order their statements come */
    free(cg->files);
    cg->files = NULL;
    cg->file_count = 0;
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        const char *f = program->as.program.stmts.items[i]->file;
        if (f && file_index(cg, f) < 0) {
            cg->files = (const char **)realloc((void *)cg->files, sizeof(char *) * (size_t)(cg->file_count + 1));
            cg->files[cg->file_count++] = f;
        }
    }

    /* Emit header */
    fprintf(cg->out, "/* Generated by Clay compiler */\n");
    fprintf(cg->out, "#include \"clay.h\"\n");
    fprintf(cg->out, "#include \"range.h\"\n\n");
    if (cg->native_plugin_count > 0) {
        /* native bricks: their C is linked in, registered from main() */
        fprintf(cg->out, "#include \"clay_plugin.h\"\n");
        for (int i = 0; i < cg->native_plugin_count; i++)
            fprintf(cg->out, "void %s_plugin_init(const ClayPluginAPI *api);\n", cg->native_plugins[i]);
        fprintf(cg->out, "\n");
    }
    if (cg->file_count > 1) {
        fprintf(cg->out, "static const char *const clay_files[] = {\n");
        for (int i = 0; i < cg->file_count; i++) {
            fprintf(cg->out, "    \"");
            emit_path(cg, cg->files[i]);
            fprintf(cg->out, "\",\n");
        }
        fprintf(cg->out, "};\n\n");
    }

    /* Buffer main code in a temp file so we can emit method bodies first */
    FILE *main_stream = tmpfile();
    if (!main_stream) {
        fprintf(stderr, "codegen: failed to create temp file\n");
        return;
    }

    FILE *saved_out = cg->out;
    cg->out = main_stream;

    /* Generate main code body */
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        AstNode *stmt = program->as.program.stmts.items[i];

        if (stmt->type == NODE_ASSIGN && stmt->as.assign.value &&
            stmt->as.assign.value->type == NODE_CLONE) {
            emit_clone(cg, stmt->as.assign.value, stmt->as.assign.name);
        } else {
            emit_stmt(cg, stmt);
        }
    }

    fflush(main_stream);

    /* Now switch back to real output and emit everything in order */
    cg->out = saved_out;

    /* Emit forward declarations for ALL pre-assigned function names */
    for (NameEntry *e = name_table; e; e = e->next) {
        fprintf(cg->out, "static ClayValue %s(ClayObject *self, int argc, ClayValue *argv);\n",
                e->name);
    }
    fprintf(cg->out, "\n");

    /* Emit file-scoped top-level variables (before method bodies so they're visible) */
    collect_vars(program, cg->out);
    fprintf(cg->out, "\n");

    /* Clear boxed state from main body emission before emitting method bodies.
     * Main body may have boxed variables (e.g., 'output', 'Cli') that should not
     * leak into unrelated method body scopes. */
    clear_boxed(cg);

    /* Emit method/block bodies */
    emit_method_bodies(cg);

    /* Emit main function */
    fprintf(cg->out, "\nstatic int clay_program_main(int argc, char **argv) {\n");
    fprintf(cg->out, "    clay_bootstrap();\n");
    fprintf(cg->out, "    clay_set_args(argc - 1, argv + 1);\n");
    fprintf(cg->out, "    clay_source_file = \"");
    emit_source_path(cg);
    fprintf(cg->out, "\";\n");
    if (uses_lib_dir(cg)) {
        /* tracebacks show bundled-brick files relative to lib/ */
        fprintf(cg->out, "    clay_set_lib_dir(\"");
        emit_path(cg, parser_lib_dir());
        fprintf(cg->out, "\");\n");
    }
    if (cg->plugin_exe_path && cg->plugin_exe_path[0]) {
        /* Load the same plugins/ folder as the clay that compiled this program */
        fprintf(cg->out, "    clay_plugin_auto_load(\"");
        for (const char *c = cg->plugin_exe_path; *c; c++) {
            if (*c == '\\') fputc('/', cg->out);
            else if (*c == '"') fputs("\\\"", cg->out);
            else fputc(*c, cg->out);
        }
        fprintf(cg->out, "\");\n");
    }
    for (int i = 0; i < cg->native_plugin_count; i++)
        fprintf(cg->out, "    clay_plugin_register_static(%s_plugin_init);\n", cg->native_plugins[i]);
    fprintf(cg->out, "\n");

    /* Read back the main code buffer from temp file */
    rewind(main_stream);
    {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), main_stream)) > 0) {
            fwrite(buf, 1, n, cg->out);
        }
        fclose(main_stream);
    }

    fprintf(cg->out, "\n    clay_shutdown();\n");
    fprintf(cg->out, "    return 0;\n");
    fprintf(cg->out, "}\n");
    /* the program runs on a thread with a big stack (CLAY_STACK_MB) */
    fprintf(cg->out, "\nint main(int argc, char **argv) {\n");
    fprintf(cg->out, "    return clay_run_with_stack(clay_program_main, argc, argv);\n");
    fprintf(cg->out, "}\n");

    free_name_table();
}
