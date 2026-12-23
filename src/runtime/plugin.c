/*
 * plugin.c — Plugin registration engine for Clay
 *
 * Implements the ClayPluginAPI vtable and plugin loading.
 * Plugins register types and methods that appear as natural Clay objects.
 */
#include "clay.h"
#include "clay_plugin.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef _MSC_VER
#define strdup _strdup
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef HMODULE lib_handle_t;
#define LIB_OPEN(path) LoadLibraryA(path)
#define LIB_SYM(h, name) ((void *)GetProcAddress(h, name))
#define LIB_CLOSE(h) FreeLibrary(h)
#define LIB_ERROR() "LoadLibrary failed"
#else
#include <dlfcn.h>
#include <dirent.h>
typedef void *lib_handle_t;
#define LIB_OPEN(path) dlopen(path, RTLD_NOW)
#define LIB_SYM(h, name) dlsym(h, name)
#define LIB_CLOSE(h) dlclose(h)
#define LIB_ERROR() dlerror()
#endif

/* ------------------------------------------------------------------ */
/*  Plugin global registry                                             */
/* ------------------------------------------------------------------ */

/* The registries below grow as needed (no fixed limit) */
static void *grow_array(void *items, int *cap, int need, size_t elem) {
    if (need <= *cap) return items;
    int n = *cap ? *cap * 2 : 16;
    while (n < need) n *= 2;
    void *p = realloc(items, (size_t)n * elem);
    if (!p) {
        fprintf(stderr, "clay: out of memory registering a plugin\n");
        exit(1);
    }
    *cap = n;
    return p;
}

typedef struct {
    const char  *name;
    ClayObject  *proto;
} PluginGlobal;
static PluginGlobal *g_plugin_globals = NULL;
static int g_plugin_global_count = 0, g_plugin_global_cap = 0;

/* Loaded plugin handles for cleanup, and the prototype each one registered
 * last (returned by `System plugin(name)`, including on repeat loads) */
typedef struct {
    lib_handle_t handle;
    ClayObject  *proto;
} PluginLib;
static PluginLib *g_plugin_libs = NULL;
static int g_plugin_lib_count = 0, g_plugin_lib_cap = 0;

/* The prototype register_type made last: what `System plugin` returns */
static ClayObject *g_last_registered = NULL;

/* Library suffixes to try, most specific first. CMake builds MODULE libraries
 * as .so on macOS, so accept both there. */
static const char *const g_plugin_exts[] = {
#ifdef _WIN32
    ".dll",
#elif defined(__APPLE__)
    ".dylib", ".so",
#else
    ".so",
#endif
    NULL
};

/* Init functions of plugins linked in statically (native bricks) */
static ClayPluginInitFunc *g_static_inits = NULL;
static int g_static_init_count = 0, g_static_init_cap = 0;

/* Directory holding the clay executable's plugins/ folder ("" = unknown) */
static char g_exe_dir[512] = "";

int clay_plugin_is_global(const char *name) {
    for (int i = 0; i < g_plugin_global_count; i++) {
        if (strcmp(g_plugin_globals[i].name, name) == 0)
            return 1;
    }
    return 0;
}

ClayObject *clay_plugin_get_global(const char *name) {
    for (int i = 0; i < g_plugin_global_count; i++) {
        if (strcmp(g_plugin_globals[i].name, name) == 0)
            return g_plugin_globals[i].proto;
    }
    return NULL;
}

int clay_plugin_global_count(void) {
    return g_plugin_global_count;
}

const char *clay_plugin_global_name(int idx) {
    if (idx < 0 || idx >= g_plugin_global_count) return NULL;
    return g_plugin_globals[idx].name;
}

ClayObject *clay_plugin_global_object(int idx) {
    if (idx < 0 || idx >= g_plugin_global_count) return NULL;
    return g_plugin_globals[idx].proto;
}

static void register_plugin_global(const char *name, ClayObject *proto) {
    g_plugin_globals = grow_array(g_plugin_globals, &g_plugin_global_cap,
                                  g_plugin_global_count + 1, sizeof(PluginGlobal));
    g_plugin_globals[g_plugin_global_count].name = strdup(name);
    g_plugin_globals[g_plugin_global_count].proto = proto;
    g_plugin_global_count++;
}

/* ------------------------------------------------------------------ */
/*  API implementation functions                                       */
/* ------------------------------------------------------------------ */

/* Adapter: ClayPluginMethodFunc -> ClayMethodFunc
 * Plugin methods use (ClayPluginObject self, ...) which is (void* self, ...)
 * Clay methods use (ClayObject *self, ...). These are compatible since
 * ClayPluginObject is void* and ClayObject* is also a pointer. */

static ClayPluginObject api_register_type(const ClayPluginType *def) {
    ClayObject *proto = clay_object_new();
    proto->parent = clay_Object;
    proto->refcount = CLAY_REFCOUNT_IMMORTAL; /* singleton */
    clay_set_slot_take(proto, "_name", CLAY_VAL(clay_string_new(def->name)));

    /* Register methods */
    if (def->methods) {
        for (int i = 0; def->methods[i].name != NULL; i++) {
            clay_set_method(proto, def->methods[i].name,
                (ClayMethodFunc)def->methods[i].func);
        }
    }

    /* Store free_fn and data_size on the prototype for use by clones */
    if (def->free_fn || def->data_size > 0) {
        if (def->data_size > UINT32_MAX) {
            fprintf(stderr, "clay: plugin type %s: data_size too large\n", def->name);
            exit(1);
        }
        proto->type = CLAY_TYPE_PLUGIN;
        proto->as.plugin.data = NULL;
        proto->as.plugin.free_fn = def->free_fn;
        proto->as.plugin.size = (uint32_t)def->data_size;
        proto->as.plugin.owned = 0;
    }

    /* Register as a global */
    register_plugin_global(def->name, proto);
    g_last_registered = proto;

    return (ClayPluginObject)proto;
}

static void api_register_methods(ClayPluginObject obj, const ClayPluginMethod *methods) {
    ClayObject *proto = (ClayObject *)obj;
    for (int i = 0; methods[i].name != NULL; i++) {
        clay_set_method(proto, methods[i].name,
            (ClayMethodFunc)methods[i].func);
    }
}

static ClayPluginValue api_make_int(intptr_t n) {
    return (ClayPluginValue)clay_int(n);
}

static ClayPluginValue api_make_float(float f) {
    return (ClayPluginValue)clay_float_tag(f);
}

static ClayPluginValue api_make_string(const char *s) {
    return (ClayPluginValue)CLAY_VAL(clay_string_new(s));
}

static ClayPluginValue api_make_bool(int truthy) {
    return truthy ? (ClayPluginValue)CLAY_TRUE : (ClayPluginValue)CLAY_FALSE;
}

static ClayPluginValue api_make_nil(void) {
    return (ClayPluginValue)CLAY_NIL;
}

/* An Integer's value, a Float truncated toward zero (OverflowError when it
 * is out of range or NaN), 0 for anything else -- like to_float */
static intptr_t api_to_int(ClayPluginValue v) {
    ClayValue cv = (ClayValue)v;
    if (CLAY_IS_INT(cv)) return clay_to_int(cv);
    if (CLAY_IS_TAGGED_FLOAT(cv)) return clay_float_to_int(clay_float_untag(cv));
    if (CLAY_IS_TYPE(cv, CLAY_TYPE_FLOAT)) return clay_float_to_int(CLAY_OBJ(cv)->as.number_float.value);
    return 0;
}

static float api_to_float(ClayPluginValue v) {
    return clay_to_float((ClayValue)v);
}

static const char *api_to_string(ClayPluginValue v) {
    ClayValue cv = (ClayValue)v;
    if (CLAY_IS_PTR(cv) && !CLAY_IS_NIL(cv))
        return clay_string_data(CLAY_OBJ(cv));
    return "";
}

static int api_is_int(ClayPluginValue v) {
    return CLAY_IS_INT((ClayValue)v);
}

static int api_is_float(ClayPluginValue v) {
    return CLAY_IS_FLOAT((ClayValue)v);
}

static int api_is_string(ClayPluginValue v) {
    ClayValue cv = (ClayValue)v;
    return CLAY_IS_PTR(cv) && !CLAY_IS_NIL(cv) && CLAY_OBJ(cv)->type == CLAY_TYPE_STRING;
}

static int api_is_nil(ClayPluginValue v) {
    return CLAY_IS_NIL((ClayValue)v);
}

static ClayPluginObject api_clone(ClayPluginObject proto) {
    ClayObject *p = (ClayObject *)proto;
    ClayObject *obj = clay_clone(p);

    /* A type registered with a data_size: the clone gets its own zeroed
     * buffer, which Clay frees (after free_fn) with the object. Clones made
     * by Clay's `clone` message don't get one: get_data is NULL there. */
    if (obj->type == CLAY_TYPE_PLUGIN && obj->as.plugin.size > 0) {
        void *buf = calloc(1, obj->as.plugin.size);
        if (!buf) {
            clay_release(obj);
            clay_raise(CLAY_VAL(clay_error_new("out of memory", "RuntimeError")));
            return NULL;
        }
        obj->as.plugin.data = buf;
        obj->as.plugin.owned = 1;
    }

    return (ClayPluginObject)obj;
}

static ClayPluginValue api_send(ClayPluginValue recv, const char *sel,
                                int argc, ClayPluginValue *argv) {
    /* a new reference, as documented, even when the method returns its
     * receiver or an argument (which methods return borrowed) */
    return (ClayPluginValue)clay_send_owned((ClayValue)recv, sel, argc, (ClayValue *)argv);
}

static void api_set_data(ClayPluginObject obj, void *data) {
    ClayObject *o = (ClayObject *)obj;
    if (o->type != CLAY_TYPE_PLUGIN) {
        /* a plain object becomes a plugin object: no cleanup, no buffer
         * (its union held something else until now) */
        o->as.plugin.free_fn = NULL;
        o->as.plugin.size = 0;
        o->as.plugin.owned = 0;
    } else if (o->as.plugin.owned && o->as.plugin.data != data) {
        /* replacing Clay's data_size buffer (a plugin written before
         * data_size worked sets its own struct right after clone) */
        free(o->as.plugin.data);
        o->as.plugin.owned = 0;
    }
    o->type = CLAY_TYPE_PLUGIN;
    o->as.plugin.data = data;
}

static void *api_get_data(ClayPluginObject obj) {
    ClayObject *o = (ClayObject *)obj;
    if (o->type == CLAY_TYPE_PLUGIN)
        return o->as.plugin.data;
    return NULL;
}

static void api_raise(const char *msg, const char *error_type) {
    clay_raise(CLAY_VAL(clay_error_new(msg, error_type)));
}

static void api_set_slot(ClayPluginObject obj, const char *name, ClayPluginValue val) {
    clay_set_slot_data((ClayObject *)obj, name, (ClayValue)val);
}

static ClayPluginValue api_get_slot(ClayPluginObject obj, const char *name) {
    return (ClayPluginValue)clay_get_slot((ClayObject *)obj, name);
}

/* --- version 2 --- */

/* Output for plugins: stdout, or the debugger's output hook when one is set */
static void api_write_output(const char *text) {
    if (!text) return;
    if (clay_output_fn) clay_output_fn(text);
    else { fputs(text, stdout); }
}

static void api_retain(ClayPluginValue v) { clay_retain_val((ClayValue)v); }
static void api_release(ClayPluginValue v) { clay_release_val((ClayValue)v); }

static int api_is_array(ClayPluginValue v) {
    return CLAY_IS_TYPE((ClayValue)v, CLAY_TYPE_ARRAY);
}

static ClayPluginValue api_array_new(void) {
    return (ClayPluginValue)CLAY_VAL(clay_array_new());
}

static size_t api_array_size(ClayPluginValue arr) {
    return api_is_array(arr) ? clay_array_size(CLAY_OBJ((ClayValue)arr)) : 0;
}

static ClayPluginValue api_array_get(ClayPluginValue arr, size_t i) {
    if (!api_is_array(arr) || i >= clay_array_size(CLAY_OBJ((ClayValue)arr)))
        return (ClayPluginValue)CLAY_NIL;
    return (ClayPluginValue)clay_array_at(CLAY_OBJ((ClayValue)arr), i);
}

static void api_array_push(ClayPluginValue arr, ClayPluginValue v) {
    if (api_is_array(arr)) clay_array_append(CLAY_OBJ((ClayValue)arr), (ClayValue)v);
}

/* Count (and copy, up to max) the numbers in v, flattening nested arrays */
static size_t floats_walk(ClayValue v, float *out, size_t max, size_t n) {
    if (CLAY_IS_TYPE(v, CLAY_TYPE_ARRAY)) {
        ClayObject *a = CLAY_OBJ(v);
        size_t len = clay_array_size(a);
        for (size_t i = 0; i < len; i++) n = floats_walk(clay_array_at(a, i), out, max, n);
        return n;
    }
    if (!CLAY_IS_INT(v) && !CLAY_IS_FLOAT(v)) {
        clay_raise(CLAY_VAL(clay_error_new("expected an Array of numbers", "TypeError")));
        return n;
    }
    if (out && n < max) out[n] = clay_to_float(v);
    return n + 1;
}

static size_t api_to_floats(ClayPluginValue arr, float *out, size_t max) {
    return floats_walk((ClayValue)arr, out, max, 0);
}

static ClayPluginValue api_from_floats(const float *data, size_t n, size_t cols) {
    ClayObject *arr = clay_array_new();
    if (cols == 0) {
        for (size_t i = 0; i < n; i++) clay_array_append(arr, clay_float_tag(data[i]));
        return (ClayPluginValue)CLAY_VAL(arr);
    }
    for (size_t r = 0; r + cols <= n; r += cols) {
        ClayObject *row = clay_array_new();
        for (size_t c = 0; c < cols; c++) clay_array_append(row, clay_float_tag(data[r + c]));
        clay_array_append(arr, CLAY_VAL(row));
        clay_release(row);
    }
    return (ClayPluginValue)CLAY_VAL(arr);
}

static ClayPluginValue api_make_bytes(const void *data, size_t len) {
    return (ClayPluginValue)CLAY_VAL(clay_string_new_len((const char *)data, len));
}

static const char *api_to_bytes(ClayPluginValue v, size_t *len) {
    ClayValue cv = (ClayValue)v;
    if (CLAY_IS_TYPE(cv, CLAY_TYPE_STRING)) {
        ClayObject *s = CLAY_OBJ(cv);
        if (len) *len = s->as.string.length;
        return s->as.string.data;
    }
    if (len) *len = 0;
    return NULL;
}

/* --- version 5 --- */

static int api_is_dict(ClayPluginValue v) {
    return CLAY_IS_TYPE((ClayValue)v, CLAY_TYPE_DICT);
}

static ClayPluginValue api_dict_new(void) {
    return (ClayPluginValue)CLAY_VAL(clay_dict_new());
}

static void api_dict_set(ClayPluginValue d, const char *key, ClayPluginValue v) {
    if (api_is_dict(d) && key) clay_dict_set(CLAY_OBJ((ClayValue)d), key, (ClayValue)v);
}

static ClayPluginValue api_dict_get(ClayPluginValue d, const char *key) {
    if (!api_is_dict(d) || !key) return (ClayPluginValue)CLAY_NIL;
    return (ClayPluginValue)clay_dict_get(CLAY_OBJ((ClayValue)d), key);
}

static int api_dict_has(ClayPluginValue d, const char *key) {
    return api_is_dict(d) && key && clay_dict_has(CLAY_OBJ((ClayValue)d), key);
}

static size_t api_dict_size(ClayPluginValue d) {
    return api_is_dict(d) ? clay_dict_size(CLAY_OBJ((ClayValue)d)) : 0;
}

static int api_dict_next(ClayPluginValue d, size_t *pos, const char **key, ClayPluginValue *v) {
    if (!api_is_dict(d) || !pos) return 0;
    const char *k = NULL;
    ClayValue cv = CLAY_NIL;
    if (!clay_dict_next(CLAY_OBJ((ClayValue)d), pos, &k, &cv)) return 0;
    if (key) *key = k;
    if (v) *v = (ClayPluginValue)cv;
    return 1;
}

/* --- version 6 --- */

/* Send a message, catching what it raises: 1 and the result, or 0 and the
 * raised value (both new references) */
static int api_try_send(ClayPluginValue recv, const char *sel, int argc,
                        ClayPluginValue *argv, ClayPluginValue *out) {
    ClayTryFrame tf;
    if (clay_try_push(&tf) == 0) {
        ClayValue r = clay_send_owned((ClayValue)recv, sel, argc, (ClayValue *)argv);
        clay_try_pop();
        if (out) *out = (ClayPluginValue)r;
        else clay_release_val(r);
        return 1;
    }
    ClayValue err = clay_error_stack.current_error;
    if (out) *out = (ClayPluginValue)err;
    else clay_release_val(err);
    return 0;
}

/* Raise a value again (an error, or what try_send caught); takes v's reference */
static void api_raise_value(ClayPluginValue v) {
    clay_raise((ClayValue)v);
}

/* An error, as opposed to a break / continue / non-local return in flight */
static int api_is_error(ClayPluginValue v) {
    ClayValue cv = (ClayValue)v;
    return CLAY_IS_OBJ(cv) && !clay_is_control_signal(cv);
}

/* The global API vtable — single instance */
static const ClayPluginAPI g_plugin_api = {
    .register_type    = api_register_type,
    .register_methods = api_register_methods,
    .make_int         = api_make_int,
    .make_float       = api_make_float,
    .make_string      = api_make_string,
    .make_bool        = api_make_bool,
    .make_nil         = api_make_nil,
    .to_int           = api_to_int,
    .to_float         = api_to_float,
    .to_string        = api_to_string,
    .is_int           = api_is_int,
    .is_float         = api_is_float,
    .is_string        = api_is_string,
    .is_nil           = api_is_nil,
    .clone            = api_clone,
    .send             = api_send,
    .set_data         = api_set_data,
    .get_data         = api_get_data,
    .raise            = api_raise,
    .set_slot         = api_set_slot,
    .get_slot         = api_get_slot,
    .api_version      = CLAY_PLUGIN_API_VERSION,
    .retain           = api_retain,
    .release          = api_release,
    .is_array         = api_is_array,
    .array_new        = api_array_new,
    .array_size       = api_array_size,
    .array_get        = api_array_get,
    .array_push       = api_array_push,
    .to_floats        = api_to_floats,
    .from_floats      = api_from_floats,
    .write_output     = api_write_output,
    .make_bytes       = api_make_bytes,
    .to_bytes         = api_to_bytes,
    .is_dict          = api_is_dict,
    .dict_new         = api_dict_new,
    .dict_set         = api_dict_set,
    .dict_get         = api_dict_get,
    .dict_has         = api_dict_has,
    .dict_size        = api_dict_size,
    .dict_next        = api_dict_next,
    .try_send         = api_try_send,
    .raise_value      = api_raise_value,
    .is_error         = api_is_error,
};

/* ------------------------------------------------------------------ */
/*  Plugin loading                                                     */
/* ------------------------------------------------------------------ */

/* Load a plugin shared library and call its init function */
/* Load a plugin library. Returns 1 on success (or if it was already loaded,
 * in which case its init is not run again), 0 if it cannot be loaded. If
 * proto_out is set, it receives the plugin's last registered prototype. */
static int load_plugin_lib_ex(const char *path, ClayObject **proto_out) {
    lib_handle_t handle = LIB_OPEN(path);
    if (!handle) return 0;

    /* Already loaded (dlopen/LoadLibrary return the same handle): drop the
     * extra reference and don't re-run init, which would re-register types */
    for (int i = 0; i < g_plugin_lib_count; i++) {
        if (g_plugin_libs[i].handle == handle) {
            LIB_CLOSE(handle);
            if (proto_out) *proto_out = g_plugin_libs[i].proto;
            return 1;
        }
    }

    /* <name>_plugin_init (name = the file name without its extension), or
     * the older clay_plugin_init */
    ClayPluginInitFunc init_fn = NULL;
    {
        const char *base = path;
        for (const char *c = path; *c; c++) if (*c == '/' || *c == '\\') base = c + 1;
        char sym[256];
        size_t n = 0;
        while (base[n] && base[n] != '.' && n < sizeof(sym) - 16) { sym[n] = base[n]; n++; }
        snprintf(sym + n, sizeof(sym) - n, "_plugin_init");
        init_fn = (ClayPluginInitFunc)LIB_SYM(handle, sym);
    }
    if (!init_fn) init_fn = (ClayPluginInitFunc)LIB_SYM(handle, "clay_plugin_init");
    if (!init_fn) {
        LIB_CLOSE(handle);
        return 0;
    }

    /* Call plugin init — this registers types and methods */
    g_last_registered = NULL;
    init_fn(&g_plugin_api);
    ClayObject *proto = g_last_registered;

    /* Store handle for cleanup */
    g_plugin_libs = grow_array(g_plugin_libs, &g_plugin_lib_cap,
                               g_plugin_lib_count + 1, sizeof(PluginLib));
    g_plugin_libs[g_plugin_lib_count].handle = handle;
    g_plugin_libs[g_plugin_lib_count].proto = proto;
    g_plugin_lib_count++;
    if (proto_out) *proto_out = proto;
    return 1;
}

static int load_plugin_lib(const char *path) {
    return load_plugin_lib_ex(path, NULL);
}

/* Load the plugin library at `path` (a native brick's): 1 on success */
int clay_plugin_load_file(const char *path) {
    return load_plugin_lib_ex(path, NULL);
}

/* Register a plugin linked into this executable (a native brick in a
 * `clay --compile` program): runs its init once */
void clay_plugin_register_static(ClayPluginInitFunc init_fn) {
    for (int i = 0; i < g_static_init_count; i++)
        if (g_static_inits[i] == init_fn) return;
    g_static_inits = grow_array(g_static_inits, &g_static_init_cap,
                                g_static_init_count + 1, sizeof(ClayPluginInitFunc));
    g_static_inits[g_static_init_count++] = init_fn;
    init_fn(&g_plugin_api);
}

/* Copy the directory part of `path` (including the trailing separator) */
static void dir_of(const char *path, char *out, size_t sz) {
    out[0] = '\0';
    if (!path) return;
    const char *last_sep = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') last_sep = p;
    if (!last_sep) return;
    size_t len = (size_t)(last_sep - path + 1);
    if (len >= sz) len = sz - 1;
    memcpy(out, path, len);
    out[len] = '\0';
}

/* System plugin(name) — load a plugin by name from plugins/ directory */
static ClayValue system_plugin(ClayObject *self, int argc, ClayValue *argv) {
    (void)self;
    if (argc < 1 || CLAY_IS_NIL(argv[0])) {
        clay_raise(CLAY_VAL(clay_error_new(
            "System plugin requires a plugin name", "ArgumentError")));
        return CLAY_NIL;
    }

    const char *name = clay_string_data(CLAY_OBJ(argv[0]));

    /* Search plugins/ in: the current directory, the running script's
     * directory, then the directory of the clay executable. */
    char script_dir[512];
    dir_of(clay_source_file, script_dir, sizeof(script_dir));
    const char *dirs[] = { "", script_dir, g_exe_dir, NULL };

    char path[1024];
    for (int d = 0; dirs[d]; d++) {
        if (d > 0 && dirs[d][0] == '\0') continue;       /* unknown dir */
        for (int i = 0; g_plugin_exts[i]; i++) {
            snprintf(path, sizeof(path), "%splugins/%s%s", dirs[d], name, g_plugin_exts[i]);
            ClayObject *proto = NULL;
            if (load_plugin_lib_ex(path, &proto))
                return proto ? CLAY_VAL(proto) : CLAY_TRUE;
        }
    }

    /* Try loading as an absolute/relative path */
    {
        ClayObject *proto = NULL;
        if (load_plugin_lib_ex(name, &proto))
            return proto ? CLAY_VAL(proto) : CLAY_TRUE;
    }

    char buf[512];
    snprintf(buf, sizeof(buf), "Plugin '%s' not found", name);
    clay_raise(CLAY_VAL(clay_error_new(buf, "PluginError")));
    return CLAY_NIL;
}

/* Get the plugin API (for internal use, e.g., testing) */
const ClayPluginAPI *clay_get_plugin_api(void) {
    return &g_plugin_api;
}

/* System pluginGlobals → names of the prototypes loaded plugins registered */
static ClayValue system_plugin_globals(ClayObject *self, int argc, ClayValue *argv) {
    (void)self; (void)argc; (void)argv;
    ClayObject *arr = clay_array_new();
    for (int i = 0; i < clay_plugin_global_count(); i++) {
        ClayObject *s = clay_string_new(clay_plugin_global_name(i));
        clay_array_append(arr, CLAY_VAL(s));
        clay_release(s);
    }
    return CLAY_VAL(arr);
}

/* Path of the clay executable (set by the clay CLI), or NULL */
const char *clay_executable_path = NULL;

/* System executable → that path, or nil (e.g. in a native program) */
static ClayValue system_executable(ClayObject *self, int argc, ClayValue *argv) {
    (void)self; (void)argc; (void)argv;
    if (!clay_executable_path || !clay_executable_path[0]) return CLAY_NIL;
    return CLAY_VAL(clay_string_new(clay_executable_path));
}

/* Register System plugin() method — called from bootstrap */
void clay_plugin_init_system(ClayObject *system_proto) {
    clay_set_method_n(system_proto, "plugin", system_plugin, 1);
    clay_set_method_n(system_proto, "pluginGlobals", system_plugin_globals, 0);
    clay_set_method_n(system_proto, "executable", system_executable, 0);
}

/* True if `fname` ends with one of the plugin library suffixes */
static int has_plugin_ext(const char *fname) {
    size_t nlen = strlen(fname);
    for (int i = 0; g_plugin_exts[i]; i++) {
        size_t elen = strlen(g_plugin_exts[i]);
        if (nlen > elen && strcmp(fname + nlen - elen, g_plugin_exts[i]) == 0) return 1;
    }
    return 0;
}

/* Auto-discover and load plugins from directory next to executable */
void clay_plugin_auto_load(const char *exe_path) {
    dir_of(exe_path, g_exe_dir, sizeof(g_exe_dir));

    char plugins_dir[600];
    snprintf(plugins_dir, sizeof(plugins_dir), "%splugins", g_exe_dir);

    /* Try to enumerate files in plugins_dir */
#ifdef _WIN32
    {
        char pattern[700];
        snprintf(pattern, sizeof(pattern), "%s\\*.dll", plugins_dir);
        WIN32_FIND_DATAA fd;
        HANDLE hFind = FindFirstFileA(pattern, &fd);
        if (hFind == INVALID_HANDLE_VALUE) return;
        do {
            char path[1024];
            snprintf(path, sizeof(path), "%s\\%s", plugins_dir, fd.cFileName);
            load_plugin_lib(path);
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);
    }
#else
    {
        DIR *dp = opendir(plugins_dir);
        if (!dp) return;
        struct dirent *ent;
        while ((ent = readdir(dp))) {
            if (has_plugin_ext(ent->d_name)) {
                char path[1024];
                int n = snprintf(path, sizeof(path), "%s/%s", plugins_dir, ent->d_name);
                if (n > 0 && (size_t)n < sizeof(path)) load_plugin_lib(path);
            }
        }
        closedir(dp);
    }
#endif
}

/* Cleanup all loaded plugins */
void clay_plugin_shutdown(void) {
    for (int i = 0; i < g_plugin_lib_count; i++) {
        if (g_plugin_libs[i].handle)
            LIB_CLOSE(g_plugin_libs[i].handle);
    }
    free(g_plugin_libs);
    g_plugin_libs = NULL;
    g_plugin_lib_count = g_plugin_lib_cap = 0;

    /* The prototypes are immortal and live until exit; the table stays (with
     * its count reset) so they remain reachable for leak checkers */
    for (int i = 0; i < g_plugin_global_count; i++) {
        free((void *)g_plugin_globals[i].name);
        g_plugin_globals[i].name = NULL;
    }
    g_plugin_global_count = 0;
    g_last_registered = NULL;
}
