/*
 * object.c - Core object model: create, clone, slots, methods
 */
#include "clay.h"

/* String comparison function for hash tables */
static int clay_str_compare(ht_key_t a, ht_key_t b) {
    return strcmp((const char *)a, (const char *)b) == 0;
}

/* Create a new HashTable configured for string keys */
static HashTable *clay_ht_create(void) {
    HashTable *ht = ht_create();
    ht_set_hash_func(ht, HT_HASH_STRING);
    ht_set_compare_func(ht, clay_str_compare);
    return ht;
}

/* --- Object free-list pool ---
 * Recycles ClayObject structs to avoid repeated calloc/free. One pool per
 * thread (no lock: allocation is the hottest path); a worker thread drains
 * its pool as it ends (clay_object_pool_drain). */
#define OBJECT_POOL_MAX 256
static CLAY_THREAD_LOCAL ClayObject *object_pool[OBJECT_POOL_MAX];
static CLAY_THREAD_LOCAL int object_pool_count = 0;

/* --- Locks for the process-wide name tables ---
 * Statically initialized (a lock set up on first use is itself a race):
 * name_lock for the slot/method name filters and the shadowed list,
 * intern_lock for the slot-name intern table. */
#ifdef CLAY_THREAD_SAFE
  #ifdef _WIN32
    /* Minimal Windows API declarations to avoid including windows.h */
    typedef struct { void *Ptr; } CLAY_LOCK;   /* SRWLOCK: zero is unlocked */
    __declspec(dllimport) void __stdcall AcquireSRWLockExclusive(CLAY_LOCK *);
    __declspec(dllimport) void __stdcall ReleaseSRWLockExclusive(CLAY_LOCK *);
    #define CLAY_LOCK_INIT {0}
    static void lock_take(CLAY_LOCK *l) { AcquireSRWLockExclusive(l); }
    static void lock_give(CLAY_LOCK *l) { ReleaseSRWLockExclusive(l); }
  #else
    #include <pthread.h>
    typedef pthread_mutex_t CLAY_LOCK;
    #define CLAY_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
    static void lock_take(CLAY_LOCK *l) { pthread_mutex_lock(l); }
    static void lock_give(CLAY_LOCK *l) { pthread_mutex_unlock(l); }
  #endif
  static CLAY_LOCK name_lock = CLAY_LOCK_INIT;
  static CLAY_LOCK intern_lock = CLAY_LOCK_INIT;
  #define LOCK(l)   lock_take(&(l))
  #define UNLOCK(l) lock_give(&(l))
#else
  #define LOCK(l)   ((void)0)
  #define UNLOCK(l) ((void)0)
#endif

/* --- Slots that shadow inherited methods ---
 * Lookup rule: walking the prototype chain from the receiver, the nearest
 * definition wins -- a slot on an object hides a method inherited from
 * further up (on the same object a method wins). Checking slots on every
 * send would slow all dispatch, so only "shadowed" selectors -- names some
 * object has as a slot while a method of that name exists above it -- take
 * the careful walk (clay_lookup_nearest); everything else uses the method
 * caches as before.
 *
 * Two small Bloom filters of slot and method names pre-filter the checks
 * (false positives only cost speed). Shadowed selectors are an append-only
 * list read without locks; the count is published after the entry. */
#define NAME_BLOOM_BITS 8192
static volatile unsigned char g_slot_bloom[NAME_BLOOM_BITS / 8];
static volatile unsigned char g_method_bloom[NAME_BLOOM_BITS / 8];

#define SHADOW_MAX 128
static const char *g_shadowed[SHADOW_MAX];
volatile long clay_shadow_count = 0;
volatile long clay_dispatch_epoch = 1;   /* 0 never matches: caches start zeroed */

static void name_hashes(const char *s, unsigned *h1, unsigned *h2) {
    unsigned h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    *h1 = h & (NAME_BLOOM_BITS - 1);
    *h2 = (h >> 13) & (NAME_BLOOM_BITS - 1);
}

/* Filter bytes are read without a lock while other threads set bits. The
 * check in note_new_slot / note_new_method is a store-then-load pair from
 * two sides (slot bit then method filter, method bit then slot filter): the
 * fence between them makes sure at least one side sees the other. */
#if defined(CLAY_THREAD_SAFE) && !defined(_MSC_VER)
  #define BLOOM_GET(b, i)     __atomic_load_n(&(b)[i], __ATOMIC_RELAXED)
  #define BLOOM_SET(b, i, m)  __atomic_fetch_or(&(b)[i], (unsigned char)(m), __ATOMIC_RELAXED)
#else
  #define BLOOM_GET(b, i)     ((b)[i])
  #define BLOOM_SET(b, i, m)  ((b)[i] |= (unsigned char)(m))
#endif

static int bloom_has_h(volatile unsigned char *b, unsigned h1, unsigned h2) {
    return (BLOOM_GET(b, h1 >> 3) & (1u << (h1 & 7))) && (BLOOM_GET(b, h2 >> 3) & (1u << (h2 & 7)));
}

static int bloom_has(volatile unsigned char *b, const char *name) {
    unsigned h1, h2;
    name_hashes(name, &h1, &h2);
    return bloom_has_h(b, h1, h2);
}

static void bloom_add_h(volatile unsigned char *b, unsigned h1, unsigned h2) {
    if (bloom_has_h(b, h1, h2)) return;
    LOCK(name_lock);
    BLOOM_SET(b, h1 >> 3, 1u << (h1 & 7));
    BLOOM_SET(b, h2 >> 3, 1u << (h2 & 7));
    UNLOCK(name_lock);
}

static volatile unsigned char g_shadow_bloom[NAME_BLOOM_BITS / 8];   /* names in g_shadowed */

int clay_selector_shadowed_slow(const char *selector) {
    /* (acquire: the count is published after its entries) */
    long n = CLAY_ATOMIC_LOAD_ACQUIRE(&clay_shadow_count);
    if (n > SHADOW_MAX) return 1;   /* overflowed */
    if (!bloom_has(g_shadow_bloom, selector)) return 0;
    for (long i = 0; i < n; i++)
        if (strcmp(g_shadowed[i], selector) == 0) return 1;
    return 0;
}

static void shadow_add(const char *name) {
    if (clay_selector_shadowed_slow(name)) return;
    LOCK(name_lock);
    if (!clay_selector_shadowed_slow(name)) {
        if (clay_shadow_count < SHADOW_MAX) {
            g_shadowed[clay_shadow_count] = strdup(name);
            unsigned h1, h2;
            name_hashes(name, &h1, &h2);
            BLOOM_SET(g_shadow_bloom, h1 >> 3, 1u << (h1 & 7));
            BLOOM_SET(g_shadow_bloom, h2 >> 3, 1u << (h2 & 7));
            CLAY_ATOMIC_INC(&clay_shadow_count);
            CLAY_ATOMIC_INC(&clay_dispatch_epoch);
        } else {
            /* too many: SHADOW_MAX + 1 means every selector is shadowed */
            CLAY_ATOMIC_INC(&clay_shadow_count);
            CLAY_ATOMIC_INC(&clay_dispatch_epoch);
        }
    }
    UNLOCK(name_lock);
}

/* A new slot `name` on obj: does it hide a method inherited by obj? */
static void note_new_slot(ClayObject *obj, const char *name) {
    unsigned h1, h2;
    name_hashes(name, &h1, &h2);
    bloom_add_h(g_slot_bloom, h1, h2);
    CLAY_ATOMIC_FENCE();
    if (!bloom_has_h(g_method_bloom, h1, h2)) return;
    if (clay_selector_shadowed(name)) return;            /* already known */
    ht_value_t v;
    clay_obj_lock(obj);
    int own = obj->methods && ht_lookup(obj->methods, name, &v);
    clay_obj_unlock(obj);
    if (own) return;   /* own method wins */
    /* (cached: many objects get the same slots) */
    if (obj->parent && clay_cached_lookup(obj->parent, name)) shadow_add(name);
}

/* A new method `name`: an existing slot of that name below it may now hide it */
static void note_new_method(const char *name) {
    unsigned h1, h2;
    name_hashes(name, &h1, &h2);
    bloom_add_h(g_method_bloom, h1, h2);
    CLAY_ATOMIC_FENCE();
    if (bloom_has_h(g_slot_bloom, h1, h2)) shadow_add(name);
}

/* Method lookup by the nearest-definition rule (see above): NULL when a slot
 * named `name` is found first, or nothing is found */
ClayMethod *clay_lookup_nearest(ClayObject *obj, const char *name) {
    for (ClayObject *cur = obj; cur; cur = cur->parent) {
        ht_value_t val;
        int m = 0, sl = 0;
        clay_obj_lock(cur);
        if (cur->methods && ht_lookup(cur->methods, name, &val)) m = 1;
        else if (cur->slots && ht_lookup(cur->slots, name, &val)) sl = 1;
        clay_obj_unlock(cur);
        if (m) return (ClayMethod *)val;
        if (sl) return NULL;
    }
    return NULL;
}

/* Return an object to the pool (called from clay_dealloc after cleanup).
 * Its slots and methods tables are already freed. */
void clay_object_pool_return(ClayObject *obj) {
    if (object_pool_count < OBJECT_POOL_MAX) {
        obj->parent = NULL;
        obj->methods = NULL;
        obj->refcount = 0;
        obj->type = CLAY_TYPE_OBJECT;
        memset(&obj->as, 0, sizeof(obj->as));
        object_pool[object_pool_count++] = obj;
    } else {
        if (obj->slots) ht_free(obj->slots);
        free(obj);
    }
}

/* Free this thread's pooled objects (a worker thread, as it ends) */
void clay_object_pool_drain(void) {
    while (object_pool_count > 0) {
        ClayObject *obj = object_pool[--object_pool_count];
        if (obj->slots) ht_free(obj->slots);
        free(obj);
    }
}

ClayObject *clay_object_new(void) {
    ClayObject *obj;

    if (object_pool_count > 0) {
        obj = object_pool[--object_pool_count];
        /* no slots table: clay_set_slot makes one when needed */
    } else {
        obj = (ClayObject *)calloc(1, sizeof(ClayObject));
        if (!obj) {
            fprintf(stderr, "clay: out of memory\n");
            exit(1);
        }
        /* slots stays NULL until the first one is set (clay_set_slot): most
         * objects (strings, arrays, blocks, ...) never get one, and a table
         * costs more memory than the object */
    }

    obj->parent   = NULL;
    obj->methods  = NULL; /* lazy: created on demand by clay_set_method_ctx */
    obj->refcount = 1;
    obj->type     = CLAY_TYPE_OBJECT;
    CLAY_ATOMIC_INC(&clay_alloc_count);
    return obj;
}

ClayObject *clay_clone(ClayObject *proto) {
    ClayObject *obj = clay_object_new();
    obj->parent = proto;
    if (proto) {
        clay_retain(proto);
        obj->type = proto->type;
    }

    /* Type-specific init for clones */
    if (proto && proto->type == CLAY_TYPE_DICT) {
        /* copy the prototype's entries, in the same order */
        clay_dict_copy_into(obj, proto);
    } else if (proto && proto->type == CLAY_TYPE_ARRAY) {
        clay_obj_lock(proto);   /* (other threads may change the prototype) */
        int cap = proto->as.array.capacity > 8 ? (int)proto->as.array.capacity : 8;
        obj->as.array.items = (ClayValue *)malloc(sizeof(ClayValue) * (size_t)cap);
        obj->as.array.size = proto->as.array.size;
        obj->as.array.capacity = cap;
        for (size_t i = 0; i < proto->as.array.size; i++) {
            obj->as.array.items[i] = proto->as.array.items[i];
            clay_retain_val(proto->as.array.items[i]);
        }
        clay_obj_unlock(proto);
    } else if (proto && proto->type == CLAY_TYPE_PLUGIN) {
        /* Inherit free_fn and data_size from prototype; data starts NULL
         * (api->clone gives a plugin's own clones their buffer) */
        obj->as.plugin.data = NULL;
        obj->as.plugin.free_fn = proto->as.plugin.free_fn;
        obj->as.plugin.size = proto->as.plugin.size;
        obj->as.plugin.owned = 0;
    } else if (proto && proto->type == CLAY_TYPE_VEC3) {
        obj->as.vec3.x = proto->as.vec3.x;
        obj->as.vec3.y = proto->as.vec3.y;
        obj->as.vec3.z = proto->as.vec3.z;
    } else if (proto && proto->type == CLAY_TYPE_COND) {
        clay_retain_val(proto->as.cond.value);
        obj->as.cond.value = proto->as.cond.value;
        obj->as.cond.matched = proto->as.cond.matched;
    }

    /* Copy slots from prototype — DISABLED for copy-on-write optimization.
     * clay_get_slot() walks the parent chain, so reads still work.
     * clay_set_slot() writes to local slots, creating them on first write. */
#if 0
    if (proto && proto->slots) {
        size_t pos = 0;
        ht_key_t key;
        ht_value_t val;
        while (ht_next(proto->slots, &pos, &key, &val)) {
            char *key_copy = strdup((const char *)key);
            ClayValue cv = (ClayValue)(uintptr_t)val;
            /* Retain object-valued slots */
            if (CLAY_IS_PTR(cv) && !CLAY_IS_NIL(cv) && cv != CLAY_TRUE && cv != CLAY_FALSE) {
                clay_retain(CLAY_OBJ(cv));
            }
            ht_insert(obj->slots, key_copy, val);
        }
    }
#endif

    return obj;
}

/* --- Slot names ---
 * Every key in a slots table has a one-byte header just before the name:
 * SLOT_KEY_INTERNED for a name in the intern table (one shared copy per
 * name, never freed), SLOT_KEY_OWNED for a copy that slot owns (freed with
 * it, clay_slot_key_free). Names from code (the VM, generated C, the runtime)
 * are interned: there are only as many as the program has, and interning
 * saves an allocation and a free per slot of every object. Names from data
 * (setSlot, plugins) reuse an interned name if there is one, but are never
 * added: a program using objects as dictionaries would grow the table without
 * bound. Past INTERN_MAX names, names are copied as well. */
#define SLOT_KEY_OWNED    0
#define SLOT_KEY_INTERNED 1
#define INTERN_MAX        65536

static HashTable *g_intern;       /* name -> its interned key (under intern_lock) */
static size_t g_intern_count;

/* A per-thread cache in front of the table: indexed by the address of the
 * name text (a VM constant's or a C literal's, the same at every write), and
 * confirmed with strcmp, so an address reused for other text only misses.
 * Most writes hit it, and skip hashing the name and taking the lock. */
#define INTERN_CACHE_SIZE 256
typedef struct { const char *src; const char *key; } InternCacheEntry;
static CLAY_THREAD_LOCAL InternCacheEntry intern_cache[INTERN_CACHE_SIZE];

static char *slot_key_new(const char *name, char kind) {
    size_t len = strlen(name);
    char *p = (char *)malloc(len + 2);
    if (!p) { fprintf(stderr, "clay: out of memory\n"); exit(1); }
    p[0] = kind;
    memcpy(p + 1, name, len + 1);
    return p + 1;
}

/* The interned key for name, or NULL if it has none: with add, it gets one
 * (unless the table is full) */
static const char *intern_find(const char *name, int add) {
    InternCacheEntry *c = &intern_cache[((uintptr_t)name >> 3 ^ (uintptr_t)name >> 11) & (INTERN_CACHE_SIZE - 1)];
    if (c->src == name && strcmp(c->key, name) == 0) return c->key;
    const char *key = NULL;
    LOCK(intern_lock);
    if (!g_intern) g_intern = clay_ht_create();
    ht_value_t v;
    if (ht_lookup(g_intern, (ht_key_t)name, &v)) {
        key = (const char *)v;
    } else if (add && g_intern_count < INTERN_MAX) {
        char *k = slot_key_new(name, SLOT_KEY_INTERNED);
        ht_insert(g_intern, k, (ht_value_t)k);
        g_intern_count++;
        key = k;
    }
    UNLOCK(intern_lock);
    if (key) { c->src = name; c->key = key; }
    return key;
}

/* Free a slots table's key (clay_dealloc): an interned one stays */
void clay_slot_key_free(const char *key) {
    if (key[-1] == SLOT_KEY_OWNED) free((void *)(key - 1));
}

/* Store value into obj's own slot `name`. With expect, only if the slot
 * holds *expect now (the same value; a missing slot holds nil), checked under
 * the lock: returns whether it stored. */
static int set_slot(ClayObject *obj, const char *name, ClayValue value, int from_code,
                    const ClayValue *expect) {
    /* `x foo = v` on nil or a number: raise instead of dereferencing */
    if (!obj) {
        char msg[192];
        snprintf(msg, sizeof(msg), "cannot set slot '%s' on nil", name);
        clay_raise(CLAY_VAL(clay_error_new(msg, "NilError")));
        return 0;
    }
    if (((uintptr_t)obj & 3) != 0) {
        char msg[192];
        snprintf(msg, sizeof(msg), "cannot set slot '%s' on a number", name);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
        return 0;
    }
    /* the slot's reference, taken first (value may be the old value, whose
     * only reference the slot holds) */
    clay_retain_val(value);

    clay_obj_lock(obj);
    if (!obj->slots) obj->slots = clay_ht_create();
    /* Check if key already exists — update in-place to avoid remove+insert+strdup */
    ht_value_t old;
    int has = ht_lookup(obj->slots, (ht_key_t)name, &old);
    if (expect && *expect != (has ? (ClayValue)(uintptr_t)old : CLAY_NIL)) {
        clay_obj_unlock(obj);
        clay_release_val(value);   /* (not stored: the reference back) */
        return 0;
    }
    if (has) {
        /* Update value in-place (ht_add replaces existing) */
        ht_add(obj->slots, (ht_key_t)name, (ht_value_t)(uintptr_t)value);
        clay_obj_unlock(obj);
        clay_release_val((ClayValue)(uintptr_t)old);   /* (can run Clay code: unlocked) */
        return 1;
    }

    const char *key = intern_find(name, from_code);
    if (!key) key = slot_key_new(name, SLOT_KEY_OWNED);
    ht_insert(obj->slots, (ht_key_t)key, (ht_value_t)(uintptr_t)value);
    clay_obj_unlock(obj);
    note_new_slot(obj, name);
    return 1;
}

/* Compare-and-set obj's own slot `name` (a name from code): stores value
 * only if the slot holds expect now (the same value: numbers by value,
 * objects by identity; a missing slot holds nil). Returns whether it did. */
int clay_slot_cas(ClayObject *obj, const char *name, ClayValue expect, ClayValue value) {
    return set_slot(obj, name, value, 1, &expect);
}

/* obj's own slot `name`, retained (nil if obj has none: the chain isn't read) */
ClayValue clay_own_slot_owned(ClayObject *obj, const char *name) {
    ht_value_t v = NULL;
    clay_obj_lock(obj);
    int has = obj->slots && ht_lookup(obj->slots, (ht_key_t)name, &v);
    ClayValue r = has ? (ClayValue)(uintptr_t)v : CLAY_NIL;
    clay_retain_val(r);
    clay_obj_unlock(obj);
    return r;
}

/* Set a slot named in code (interned) */
void clay_set_slot(ClayObject *obj, const char *name, ClayValue value) {
    set_slot(obj, name, value, 1, NULL);
}

/* Set a slot whose name comes from data (setSlot, plugins, copy) */
void clay_set_slot_data(ClayObject *obj, const char *name, ClayValue value) {
    set_slot(obj, name, value, 0, NULL);
}

void clay_set_slot_take(ClayObject *obj, const char *name, ClayValue value) {
    clay_set_slot(obj, name, value);
    clay_release_val(value);
}

/* Look up in this object first, then walk the parent chain; with keep,
 * the value found is retained (under the object's lock, so a store on
 * another thread can't free it first) */
static int find_slot(ClayObject *obj, const char *name, ClayValue *out, int keep) {
    for (ClayObject *cur = obj; cur; cur = cur->parent) {
        ht_value_t val;
        clay_obj_lock(cur);
        if (cur->slots && ht_lookup(cur->slots, name, &val)) {
            *out = (ClayValue)(uintptr_t)val;
            if (keep) clay_retain_val(*out);
            clay_obj_unlock(cur);
            return 1;
        }
        clay_obj_unlock(cur);
    }
    *out = CLAY_NIL;
    return 0;
}

/* (borrowed: another thread storing into the slot can free the value; use
 * clay_get_slot_owned for slots threads may change) */
int clay_find_slot(ClayObject *obj, const char *name, ClayValue *out) {
    return find_slot(obj, name, out, 0);
}

int clay_find_slot_owned(ClayObject *obj, const char *name, ClayValue *out) {
    return find_slot(obj, name, out, 1);
}

/* The slot's value, retained (nil if none) */
ClayValue clay_get_slot_owned(ClayObject *obj, const char *name) {
    ClayValue v;
    find_slot(obj, name, &v, 1);
    return v;
}

ClayValue clay_get_slot(ClayObject *obj, const char *name) {
    ClayValue v;
    clay_find_slot(obj, name, &v);
    return v;
}

int clay_has_slot(ClayObject *obj, const char *name) {
    ClayValue v;
    return clay_find_slot(obj, name, &v);
}

void clay_set_method(ClayObject *obj, const char *name, ClayMethodFunc func) {
    clay_set_method_full(obj, name, func, NULL, -1);
}

void clay_set_method_n(ClayObject *obj, const char *name, ClayMethodFunc func, int max_args) {
    clay_set_method_full(obj, name, func, NULL, max_args);
}

void clay_set_method_ctx(ClayObject *obj, const char *name, ClayMethodFunc func, void *context) {
    clay_set_method_full(obj, name, func, context, -1);
}

/* A replaced ClayMethod can still be in use on another thread (taken from a
 * cache just before the new epoch, about to be called), so while threads run
 * it is kept on this list; the list is freed by the next definition made with
 * no threads running (and so no other thread holding one). */
#ifdef CLAY_THREAD_SAFE
typedef struct RetiredMethod { struct RetiredMethod *next; ClayMethod *m; } RetiredMethod;
static RetiredMethod *retired_methods;

static void method_retire(ClayMethod *old) {
    RetiredMethod *drop = NULL;
    int alone = CLAY_ATOMIC_LOAD_ACQUIRE(&clay_gc_threads_running) == 0;
    LOCK(name_lock);
    if (alone) {
        drop = retired_methods;
        retired_methods = NULL;
    } else if (old) {
        RetiredMethod *r = (RetiredMethod *)malloc(sizeof(RetiredMethod));
        r->m = old;
        r->next = retired_methods;
        retired_methods = r;
        old = NULL;
    }
    UNLOCK(name_lock);
    if (old) clay_method_free(old);
    while (drop) { RetiredMethod *n = drop->next; clay_method_free(drop->m); free(drop); drop = n; }
}
#else
static void method_retire(ClayMethod *old) {
    if (old) clay_method_free(old);
}
#endif

void clay_set_method_full(ClayObject *obj, const char *name, ClayMethodFunc func,
                          void *context, int max_args) {
    /* Allocate a ClayMethod struct to store the function pointer */
    ClayMethod *m = (ClayMethod *)malloc(sizeof(ClayMethod));
    m->func = func;
    m->context = context;
    m->max_args = max_args;
    char *key_copy = strdup(name);

    clay_obj_lock(obj);
    /* Lazy-create methods hash table on first use */
    if (!obj->methods) {
        obj->methods = clay_ht_create();
    }
    /* Replace in place (ht_add keeps the existing key), so a lookup on
     * another thread never finds the name missing */
    ht_value_t old = NULL;
    if (ht_lookup(obj->methods, name, &old)) {
        /* (the table keeps its key: the old method's name) */
        m->name = ((ClayMethod *)old)->name;
        ht_add(obj->methods, (ht_key_t)name, (ht_value_t)m);
    } else {
        old = NULL;
        m->name = key_copy;
        ht_insert(obj->methods, key_copy, (ht_value_t)m);
        key_copy = NULL;
    }
    clay_obj_unlock(obj);
    free(key_copy);
    note_new_method(name);

    /* Every cached lookup may be out of date now (in every thread) */
    CLAY_ATOMIC_INC(&clay_dispatch_epoch);
    method_retire((ClayMethod *)old);
}

ClayMethodFunc clay_lookup_method(ClayObject *obj, const char *name) {
    for (ClayObject *cur = obj; cur; cur = cur->parent) {
        ht_value_t val;
        clay_obj_lock(cur);
        int found = cur->methods && ht_lookup(cur->methods, name, &val);
        clay_obj_unlock(cur);
        if (found) return ((ClayMethod *)val)->func;
    }
    return NULL;
}
