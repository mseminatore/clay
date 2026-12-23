/*
 * dispatch.c - Message sending and method dispatch
 */
#include "clay.h"

/* Global method context pointer — set before calling a method function.
 * Used by the BC compiler's generic dispatch to retrieve per-method data. */
CLAY_THREAD_LOCAL void *clay_method_context = NULL;

/* When non-NULL, block trampolines bind this as 'self' (slot-as-method dispatch) */
CLAY_THREAD_LOCAL ClayObject *clay_slot_method_self = NULL;

/* --- Global method cache --- */
#define METHOD_CACHE_SIZE 1024  /* must be power of 2 */
#define METHOD_CACHE_MASK (METHOD_CACHE_SIZE - 1)

typedef struct {
    HashTable      *methods;   /* methods table pointer (cache key part 1) */
    const char     *selector;  /* selector string (cache key part 2) */
    ClayMethod     *method;    /* cached method struct */
    long            epoch;     /* clay_dispatch_epoch when the entry was made (the
                                * selector wasn't shadowed then); the entry is
                                * used only while that is still the epoch */
} MethodCacheEntry;

static CLAY_THREAD_LOCAL MethodCacheEntry method_cache[METHOD_CACHE_SIZE];

void clay_method_cache_clear(void) {
    memset(method_cache, 0, sizeof(method_cache));
}

/* Lookup returning full ClayMethod* (walks prototype chain).
   If 'defining_out' is non-NULL, stores the prototype where the method was found. */
static ClayMethod *lookup_method_full(ClayObject *obj, const char *name,
                                      HashTable **defining_out) {
    for (ClayObject *cur = obj; cur; cur = cur->parent) {
        ht_value_t val;
        clay_obj_lock(cur);   /* (other threads may define methods on it) */
        int found = cur->methods && ht_lookup(cur->methods, name, &val);
        clay_obj_unlock(cur);
        if (found) {
            if (defining_out) *defining_out = cur->methods;
            return (ClayMethod *)val;
        }
    }
    if (defining_out) *defining_out = NULL;
    return NULL;
}

/* Hash helper — uses object identity (methods ptr or obj ptr) for cache index */
static inline unsigned int cache_hash(uintptr_t key1, uintptr_t key2) {
    uintptr_t h = (key1 >> 3) ^ (key2 >> 1);
    h *= 0x9E3779B9u;
    return (unsigned int)(h >> 16) & METHOD_CACHE_MASK;
}

/* Cached method lookup — checks cache first, falls back to chain walk.
   Two-level cache: first checks receiver's own methods table, then
   checks the defining prototype's table (shared across siblings). */
static ClayMethod *cached_lookup_method(ClayObject *obj, const char *selector) {
    /* For objects with own methods, key by their methods table pointer.
     * For objects without (lazy methods), key by parent's methods table.
     * This groups all instances of the same prototype together (better cache
     * utilization) and avoids stale entries after objects are freed. */
    uintptr_t recv_key = (uintptr_t)clay_methods_key(obj);   /* (0: skip the cache) */

    unsigned int idx = cache_hash(recv_key, (uintptr_t)selector);
    MethodCacheEntry *entry = &method_cache[idx];

    /* An entry made in this epoch still holds: no method was defined and no
     * selector became shadowed since */
    long epoch = CLAY_ATOMIC_LOAD_ACQUIRE(&clay_dispatch_epoch);
    if (recv_key && entry->methods == (HashTable *)recv_key && entry->selector == selector &&
        entry->epoch == epoch) {
        return entry->method;
    }

    /* A selector some object has as a slot shadowing a method: the nearest
     * definition wins, which the caches (keyed by methods tables) can't tell */
    if (clay_selector_shadowed(selector)) return clay_lookup_nearest(obj, selector);

    /* Full prototype chain walk */
    HashTable *defining = NULL;
    ClayMethod *m = lookup_method_full(obj, selector, &defining);
    if (recv_key) {
        /* Cache under receiver's key — also when nothing was found (a slot read
         * sent as a message), so the next one doesn't walk the chain again;
         * defining a method anywhere starts a new epoch */
        entry->methods  = (HashTable *)recv_key;
        entry->selector = selector;
        entry->method   = m;
        entry->epoch = epoch;

        /* Also cache under defining prototype's key (shared by siblings) */
        if (m && defining && defining != (HashTable *)recv_key) {
            unsigned int didx = cache_hash((uintptr_t)defining, (uintptr_t)selector);
            MethodCacheEntry *dentry = &method_cache[didx];
            dentry->methods  = defining;
            dentry->selector = selector;
            dentry->method   = m;
            dentry->epoch = epoch;
        }
    }
    return m;
}

/* Helper: invoke method, setting context before call.
 *
 * Many native methods read argv[0..2] without checking argc (e.g. a missing
 * argument in `Date now format()`), which would read past the caller's array.
 * Guarantee at least CLAY_ARGV_PAD readable slots, padding with nil, so a
 * missing argument behaves like an explicit nil. argc is passed unchanged. */
#define CLAY_ARGV_PAD 4
static inline ClayValue invoke_method(ClayMethod *m, ClayObject *obj, int argc, ClayValue *argv) {
    /* (one compare: -1, any number, is the largest unsigned) */
    if ((unsigned)argc > (unsigned)m->max_args) {
        clay_raise_too_many(m->name ? m->name : "method", m->max_args, argc);
        return CLAY_NIL;
    }
    clay_method_context = m->context;
    if (argc < CLAY_ARGV_PAD) {
        ClayValue padded[CLAY_ARGV_PAD] = { CLAY_NIL, CLAY_NIL, CLAY_NIL, CLAY_NIL };
        for (int i = 0; i < argc; i++) padded[i] = argv[i];
        return m->func(obj, argc, padded);
    }
    return m->func(obj, argc, argv);
}

/* Public API: cached method lookup (returns full ClayMethod*) */
ClayMethod *clay_cached_lookup(ClayObject *obj, const char *selector) {
    return cached_lookup_method(obj, selector);
}

/* Public API: invoke method with context setup */
ClayValue clay_invoke(ClayMethod *m, ClayObject *obj, int argc, ClayValue *argv) {
    return invoke_method(m, obj, argc, argv);
}

/* A hint for the classic precedence slip: a message binds tighter than an
 * operator, so `x == 5 ifTrue { }` sends ifTrue to 5, and `i < 3 whileTrue`
 * sends whileTrue to 3. "" for other selectors. */
const char *clay_dnu_hint(const char *selector) {
    if (strcmp(selector, "ifTrue") == 0 || strcmp(selector, "ifFalse") == 0)
        return " (a message binds tighter than an operator: write (a == b) ifTrue { ... })";
    if (strcmp(selector, "whileTrue") == 0 || strcmp(selector, "whileFalse") == 0)
        return " (whileTrue is sent to a block: write { i < 3 } whileTrue { ... })";
    return "";
}

ClayValue clay_send_val(ClayValue receiver, const char *selector, int argc, ClayValue *argv) {
    /* Push trace frame for stack traces */
    clay_trace_push(clay_source_file, clay_source_line, selector);

    /* Handle tagged integer receivers — skip clone, lookup directly on Number */
    if (CLAY_IS_INT(receiver)) {
        ClayMethod *m = cached_lookup_method(clay_Number, selector);
        if (m) {
            /* Create wrapper only for the call (method needs self with _value) */
            ClayObject *wrapper = clay_clone(clay_Number);
            clay_set_slot(wrapper, "_value", receiver);
            clay_unwind_push(wrapper);
            ClayValue result = invoke_method(m, wrapper, argc, argv);
            clay_unwind_pop();
            /* If method returned self (the wrapper), return the original integer */
            if (result == CLAY_VAL(wrapper)) {
                clay_release(wrapper);
                clay_trace_pop();
                return receiver;
            }
            /* Retain result before releasing wrapper (result may reference wrapper) */
            if (!CLAY_IS_NIL(result) && CLAY_IS_PTR(result) &&
                result != CLAY_TRUE && result != CLAY_FALSE) {
                clay_retain(CLAY_OBJ(result));
                clay_release(wrapper);
                clay_release(CLAY_OBJ(result));
            } else {
                clay_release(wrapper);
            }
            clay_trace_pop();
            return result;
        }
        char buf[256];
        snprintf(buf, sizeof(buf), "integer does not understand '%s'%s", selector, clay_dnu_hint(selector));
        clay_raise(CLAY_VAL(clay_error_new(buf, "MethodNotFound")));
        clay_trace_pop();
        return CLAY_NIL;
    }

    /* Handle tagged float receivers — same wrapper approach as ints */
    if (CLAY_IS_TAGGED_FLOAT(receiver)) {
        ClayMethod *m = cached_lookup_method(clay_Number, selector);
        if (m) {
            ClayObject *wrapper = clay_clone(clay_Number);
            clay_set_slot(wrapper, "_value", receiver);
            clay_unwind_push(wrapper);
            ClayValue result = invoke_method(m, wrapper, argc, argv);
            clay_unwind_pop();
            if (result == CLAY_VAL(wrapper)) {
                clay_release(wrapper);
                clay_trace_pop();
                return receiver;
            }
            if (!CLAY_IS_NIL(result) && CLAY_IS_PTR(result) &&
                result != CLAY_TRUE && result != CLAY_FALSE) {
                clay_retain(CLAY_OBJ(result));
                clay_release(wrapper);
                clay_release(CLAY_OBJ(result));
            } else {
                clay_release(wrapper);
            }
            clay_trace_pop();
            return result;
        }
        char buf[256];
        snprintf(buf, sizeof(buf), "float does not understand '%s'%s", selector, clay_dnu_hint(selector));
        clay_raise(CLAY_VAL(clay_error_new(buf, "MethodNotFound")));
        clay_trace_pop();
        return CLAY_NIL;
    }

    /* Handle nil */
    if (CLAY_IS_NIL(receiver)) {
        if (clay_Nil) {
            ClayMethod *m = cached_lookup_method(clay_Nil, selector);
            if (m) {
                ClayValue result = invoke_method(m, clay_Nil, argc, argv);
                clay_trace_pop();
                return result;
            }
        }
        char buf[256];
        snprintf(buf, sizeof(buf), "message '%s' sent to nil%s", selector, clay_dnu_hint(selector));
        clay_raise(CLAY_VAL(clay_error_new(buf, "NilError")));
        clay_trace_pop();
        return CLAY_NIL;
    }

    /* Handle boolean singletons and regular objects */
    ClayObject *obj = CLAY_OBJ(receiver);

    ClayMethod *m = cached_lookup_method(obj, selector);
    if (m) {
        ClayValue result = invoke_method(m, obj, argc, argv);
        clay_trace_pop();
        return result;
    }

    /* Slot access fallback: if a slot exists with this name, check its value.
     * If it's a Block, invoke it (Io-style: block slots act as methods).
     * Use getSlot("name") to retrieve a block without invoking it.
     * Otherwise return the slot value (only for zero-arg sends). */
    ClayValue slot_val;
    /* (retained as it is found: another thread may store into the slot) */
    if (clay_find_slot_owned(obj, selector, &slot_val)) {
        if (!CLAY_IS_NIL(slot_val) && CLAY_IS_PTR(slot_val) &&
            slot_val != CLAY_TRUE && slot_val != CLAY_FALSE) {
            ClayObject *slot_obj = CLAY_OBJ(slot_val);
            if (slot_obj && slot_obj->type == CLAY_TYPE_BLOCK && slot_obj->as.block.func) {
                ClayObject *prev_self = clay_slot_method_self;  /* restore: may nest */
                clay_slot_method_self = obj;
                clay_unwind_push(slot_obj);   /* (released by an unwind if it raises) */
                ClayValue result = slot_obj->as.block.func(slot_obj, argc, argv);
                clay_unwind_pop();
                clay_release(slot_obj);
                clay_slot_method_self = prev_self;
                clay_trace_pop();
                /* (owned, but as a method's result self or an argument is
                 * borrowed: callers retain that one, and it used to leak) */
                return clay_return_value(result, CLAY_VAL(obj), argc, argv);
            }
        }
        if (argc == 0) {
            /* owned, as a method's result (the VM's stack ownership model),
             * except a slot holding the object itself, borrowed as above */
            clay_trace_pop();
            return clay_return_value(slot_val, CLAY_VAL(obj), 0, NULL);
        }
        clay_release_val(slot_val);
    }

    /* Try doesNotUnderstand */
    ClayMethod *dnu = lookup_method_full(obj, "doesNotUnderstand", NULL);
    if (dnu) {
        ClayObject *sel_str = clay_string_new(selector);
        ClayObject *args_arr = clay_array_new();
        for (int i = 0; i < argc; i++) {
            clay_array_append(args_arr, argv[i]);
        }
        ClayValue dnu_argv[2] = { CLAY_VAL(sel_str), CLAY_VAL(args_arr) };
        /* released by an unwind if doesNotUnderstand raises (the default one does) */
        clay_unwind_push(sel_str);
        clay_unwind_push(args_arr);
        ClayValue result = invoke_method(dnu, obj, 2, dnu_argv);
        clay_unwind_pop();
        clay_unwind_pop();
        clay_release(sel_str);
        clay_release(args_arr);
        clay_trace_pop();
        return result;
    }

    char buf[256];
    snprintf(buf, sizeof(buf), "%s does not understand '%s'%s", obj ? clay_type_name(obj) : "Object",
             selector, clay_dnu_hint(selector));
    clay_raise(CLAY_VAL(clay_error_new(buf, "MethodNotFound")));
    clay_trace_pop();
    return CLAY_NIL;
}

ClayValue clay_send_super(ClayValue receiver, ClayObject *defining_obj,
                          const char *selector, int argc, ClayValue *argv) {
    clay_trace_push(clay_source_file, clay_source_line, selector);

    /* Start method lookup from the parent of the defining prototype */
    ClayObject *start = defining_obj ? defining_obj->parent : NULL;
    if (start) {
        ClayMethod *m = lookup_method_full(start, selector, NULL);
        if (m) {
            ClayObject *self = CLAY_OBJ(receiver);
            ClayValue result = invoke_method(m, self, argc, argv);
            clay_trace_pop();
            return result;
        }
    }
    char buf[128];
    snprintf(buf, sizeof(buf), "super does not understand '%s'", selector);
    clay_raise(CLAY_VAL(clay_error_new(buf, "MethodNotFound")));
    clay_trace_pop();
    return CLAY_NIL;
}

/* Retain `result` if it aliases the receiver or an argument (see clay.h) */
static ClayValue own_result(ClayValue result, ClayValue receiver, int argc, ClayValue *argv) {
    if (!CLAY_IS_OBJ(result) || result == CLAY_TRUE || result == CLAY_FALSE) return result;
    int aliased = (result == receiver);
    for (int i = 0; i < argc && !aliased; i++)
        if (result == argv[i]) aliased = 1;
    if (aliased) clay_retain(CLAY_OBJ(result));
    return result;
}

ClayValue clay_send_owned(ClayValue receiver, const char *selector, int argc, ClayValue *argv) {
    return own_result(clay_send_val(receiver, selector, argc, argv), receiver, argc, argv);
}

/* A bare name inside a method that resolves to self (generated C): the
 * result of `self name`, owned. One walk by the nearest-definition rule
 * (clay_lookup_nearest): a plain slot found first is returned directly; a
 * method, a block slot (which runs) or a missing name takes the send. */
ClayValue clay_self_get(ClayValue self, const char *name) {
    if (CLAY_IS_OBJ(self) && self != CLAY_TRUE && self != CLAY_FALSE) {
        for (ClayObject *cur = CLAY_OBJ(self); cur; cur = cur->parent) {
            ht_value_t val;
            clay_obj_lock(cur);   /* (retained under it: threads may store into the slot) */
            if (cur->methods && ht_lookup(cur->methods, name, &val)) { clay_obj_unlock(cur); break; }
            if (!cur->slots || !ht_lookup(cur->slots, name, &val)) { clay_obj_unlock(cur); continue; }
            ClayValue v = (ClayValue)(uintptr_t)val;
            if (CLAY_IS_OBJ(v) && v != CLAY_TRUE && v != CLAY_FALSE &&
                CLAY_OBJ(v)->type == CLAY_TYPE_BLOCK) { clay_obj_unlock(cur); break; }
            clay_retain_val(v);
            clay_obj_unlock(cur);
            return v;
        }
    }
    return clay_send_owned(self, name, 0, NULL);
}

ClayValue clay_send_super_owned(ClayValue receiver, ClayObject *defining_obj,
                                const char *selector, int argc, ClayValue *argv) {
    return own_result(clay_send_super(receiver, defining_obj, selector, argc, argv),
                      receiver, argc, argv);
}

typedef struct {
    ClayValue receiver;
    ClayObject *defining_obj;   /* super send: lookup starts above it */
    const char *selector;
    int argc;
    ClayValue *argv;
    ClayValue result;
} BreakSend;

static void break_send(void *p) {
    BreakSend *s = (BreakSend *)p;
    s->result = s->defining_obj
        ? clay_send_super_owned(s->receiver, s->defining_obj, s->selector, s->argc, s->argv)
        : clay_send_owned(s->receiver, s->selector, s->argc, s->argv);
}

static ClayValue send_catching_break(BreakSend *s) {
    int id = clay_break_id_next();
    clay_tag_blocks(id, s->argc, s->argv);
    return clay_catch_break(break_send, s, id) ? CLAY_NIL : s->result;
}

ClayValue clay_send_owned_catch_break(ClayValue receiver, const char *selector,
                                      int argc, ClayValue *argv) {
    BreakSend s = { receiver, NULL, selector, argc, argv, CLAY_NIL };
    return send_catching_break(&s);
}

ClayValue clay_send_super_owned_catch_break(ClayValue receiver, ClayObject *defining_obj,
                                            const char *selector, int argc, ClayValue *argv) {
    BreakSend s = { receiver, defining_obj, selector, argc, argv, CLAY_NIL };
    return send_catching_break(&s);
}

ClayValue clay_return_value(ClayValue rv, ClayValue self, int argc, ClayValue *argv) {
    if (!CLAY_IS_OBJ(rv) || rv == CLAY_TRUE || rv == CLAY_FALSE) return rv;
    int aliased = (rv == self);
    for (int i = 0; i < argc && !aliased; i++)
        if (rv == argv[i]) aliased = 1;
    if (aliased) clay_release(CLAY_OBJ(rv));   /* caller still holds self/args */
    return rv;
}
