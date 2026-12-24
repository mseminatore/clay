#ifndef CLAY_H
#define CLAY_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "clay_hash_config.h"   /* before hash.h: it sets the HashTable layout */
#include "hash.h"

#ifdef _MSC_VER
#ifndef strdup
#define strdup _strdup
#endif
#endif

/* ------------------------------------------------------------------ */
/*  Thread-safety support (opt-in via -DCLAY_THREAD_SAFE)              */
/* ------------------------------------------------------------------ */

#ifdef CLAY_THREAD_SAFE
  /* Atomic refcount operations */
  #ifdef _MSC_VER
    #include <intrin.h>
    #define CLAY_ATOMIC_INC(p) _InterlockedIncrement((volatile long *)(p))
    #define CLAY_ATOMIC_DEC(p) _InterlockedDecrement((volatile long *)(p))
    #define CLAY_ATOMIC_LOAD(p) (*(volatile long *)(p))   /* aligned: atomic on MSVC */
    /* (volatile reads are acquire loads under MSVC's default /volatile:ms) */
    #define CLAY_ATOMIC_LOAD_ACQUIRE(p) (*(volatile long *)(p))
    #define CLAY_ATOMIC_FENCE() do { volatile long clay_fence_ = 0; _InterlockedOr(&clay_fence_, 0); } while (0)
    /* if *p == old, set it to new; either way the value *p had (a long) */
    #define CLAY_ATOMIC_CAS(p, old, new) _InterlockedCompareExchange((volatile long *)(p), (new), (old))
  #else
    #define CLAY_ATOMIC_INC(p) (__atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST))
    #define CLAY_ATOMIC_DEC(p) (__atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST))
    #define CLAY_ATOMIC_LOAD(p) (__atomic_load_n((p), __ATOMIC_RELAXED))
    #define CLAY_ATOMIC_LOAD_ACQUIRE(p) (__atomic_load_n((p), __ATOMIC_ACQUIRE))
    #define CLAY_ATOMIC_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
    #define CLAY_ATOMIC_CAS(p, old, new) (__sync_val_compare_and_swap((p), (old), (new)))
  #endif

  /* Thread-local storage */
  #ifdef _MSC_VER
    #define CLAY_THREAD_LOCAL __declspec(thread)
  #else
    #define CLAY_THREAD_LOCAL __thread
  #endif
#else
  /* No threading: plain increment/decrement, no TLS */
  #define CLAY_ATOMIC_INC(p) (++(*(p)))
  #define CLAY_ATOMIC_DEC(p) (--(*(p)))
  #define CLAY_ATOMIC_LOAD(p) (*(p))
  #define CLAY_ATOMIC_LOAD_ACQUIRE(p) (*(p))
  #define CLAY_ATOMIC_FENCE() ((void)0)
  #define CLAY_ATOMIC_CAS(p, old, new) (*(p) == (old) ? (*(p) = (new), (old)) : *(p))
  #define CLAY_THREAD_LOCAL   /* nothing */
#endif

/* Striped locks for one-value locations threads share (a global's value, a
 * cell's): reading and retaining, and swapping in a new value, each happen
 * under the lock for the location's address, so a reader can't retain a
 * value a writer is releasing. Held only for those few instructions (never
 * across a release, which can run Clay code). No-ops without threads. */
#ifdef CLAY_THREAD_SAFE
  typedef struct { volatile long held; char pad[64 - sizeof(long)]; } ClayStripe;
  #define CLAY_STRIPES 64
  extern ClayStripe clay_stripes[CLAY_STRIPES];
  void clay_stripe_wait(volatile long *held);   /* contended: spin, then yield */
  static inline volatile long *clay_stripe_for(const void *p) {
      uintptr_t a = (uintptr_t)p;
      return &clay_stripes[(a >> 4 ^ a >> 10) & (CLAY_STRIPES - 1)].held;
  }
  static inline void clay_stripe_lock(const void *p) {
      volatile long *l = clay_stripe_for(p);
      if (CLAY_ATOMIC_CAS(l, 0, 1) != 0) clay_stripe_wait(l);
  }
  static inline void clay_stripe_unlock(const void *p) {
    #ifdef _MSC_VER
      _InterlockedExchange(clay_stripe_for(p), 0);
    #else
      __atomic_store_n(clay_stripe_for(p), 0, __ATOMIC_RELEASE);
    #endif
  }
#else
  #define clay_stripe_lock(p)   ((void)0)
  #define clay_stripe_unlock(p) ((void)0)
#endif

/*
 * ClayValue - tagged union type
 *
 * Low bit of pointer == 1 means small integer (value >> 1).
 * Otherwise it's a pointer to a ClayObject.
 * Special singletons: clay_nil, clay_true, clay_false.
 */
typedef uintptr_t ClayValue;

/* Tag checks — 2-bit tagging scheme:
 *   (v & 3) == 0  →  pointer or nil
 *   (v & 3) == 1  →  tagged integer
 *   (v & 3) == 3  →  tagged float (32-bit IEEE 754 bits in upper word)
 */
#define CLAY_TAG_INT    1
#define CLAY_TAG_FLOAT  3
#define CLAY_IS_INT(v)  (((v) & 3) == CLAY_TAG_INT)
#define CLAY_IS_PTR(v)  (((v) & 1) == 0)
#define CLAY_IS_TAGGED_FLOAT(v) (((v) & 3) == CLAY_TAG_FLOAT)

/* Integer tagging */
#define CLAY_INT_MAX  (INTPTR_MAX >> 2)
#define CLAY_INT_MIN  (INTPTR_MIN >> 2)

ClayValue clay_int(intptr_t n);          /* raises OverflowError outside the range */
void      clay_format_float(float f, char *buf, size_t sz);  /* shortest round-trip text */
intptr_t  clay_int_mul(intptr_t a, intptr_t b);   /* product; raises on overflow */
intptr_t  clay_float_to_int(float f);  /* truncate; raises OverflowError if out of range */
void      clay_raise_overflow(void);

/* C stack guard: the lowest address a call may reach before the stack is too
 * full to go on (NULL: unknown, no check). Set per thread and per fiber, so a
 * runaway recursion raises a RuntimeError instead of crashing. */
extern CLAY_THREAD_LOCAL char *clay_stack_limit;
void      clay_stack_init(void);        /* the current thread's limit (bootstrap, thread start) */
/* Run fn(argc, argv) on a thread with a big stack (CLAY_STACK_MB megabytes, default
 * 256; 0 = the main thread's own) and return its result. Both `clay` and compiled
 * programs start through this. */
int       clay_run_with_stack(int (*fn)(int, char **), int argc, char **argv);
size_t    clay_stack_bytes(void);       /* the size that would be used */
void      clay_stack_overflow(void);    /* raises RuntimeError; does not return */
#if defined(_MSC_VER)
#include <intrin.h>
#define CLAY_STACK_POINTER() ((char *)_AddressOfReturnAddress())
#else
/* (not the address of a local: AddressSanitizer puts locals on a fake stack) */
#define CLAY_STACK_POINTER() ((char *)__builtin_frame_address(0))
#endif
/* Cycle collector (memory.c). Reference counting frees everything but
 * objects in reference cycles; the collector finds those among objects whose
 * count went down without reaching zero (trial deletion, Bacon & Rajan 2001)
 * and frees them. It runs at a safe point, the start of a method or block
 * (CLAY_STACK_CHECK), once enough candidates have built up, or when asked
 * (System collect). Safe there because every holder of a reference holds a
 * count: the collector never looks at stacks or globals, it only takes the
 * counts that objects hold on each other away and sees what is left. */
extern volatile int clay_gc_pending;
void      clay_gc_safepoint(void);
long      clay_gc_collect(void);        /* runs it now; the number of objects freed */
void      clay_gc_init(void);           /* bootstrap: this thread runs the program */
extern volatile long clay_gc_threads_running;   /* worker threads (no collection while > 0) */
void      clay_gc_thread_exit(void);    /* a worker's end: hands its held entries over */
void      clay_gc_threads_done(void);   /* threads finished (parallelMap, await): collect soon */

/* The start of every generated or VM method and block: the C stack guard and
 * the collector's safe point */
#define CLAY_STACK_CHECK() \
    do { if (clay_stack_limit && CLAY_STACK_POINTER() < clay_stack_limit) clay_stack_overflow(); \
         if (clay_gc_pending) clay_gc_safepoint(); } while (0)

/* Argument helpers for native methods: return argv[i] converted, or raise —
 * ArgumentError if the argument is missing, TypeError if it has the wrong
 * type. `who` names the method in the message, e.g. "Math sqrt". */
float       clay_arg_float(int argc, ClayValue *argv, int i, const char *who);
intptr_t    clay_arg_integer(int argc, ClayValue *argv, int i, const char *who); /* floats truncate */
const char *clay_arg_string(int argc, ClayValue *argv, int i, const char *who);
void        clay_raise_argument_error(const char *who, const char *problem);
/* A method written in Clay was called with more arguments than it declares */
void        clay_raise_arity(const char *method, int expected, int got);
/* A hint to append to "does not understand" for a likely precedence slip
 * (ifTrue / whileTrue sent to a non-Boolean), or "" */
const char *clay_dnu_hint(const char *selector);
intptr_t  clay_to_int(ClayValue v);
int       clay_is_int(ClayValue v);

/* Forward declaration */
/* Objects alive for the whole program (the core prototypes, true, false):
 * retain/release ignore them */
#define CLAY_REFCOUNT_IMMORTAL 0x40000000

typedef struct ClayObject ClayObject;

/* Float helpers (CLAY_IS_FLOAT macro defined after struct ClayObject) */
ClayObject *clay_float_new(float v);
float      clay_to_float(ClayValue v);
ClayValue  clay_float_tag(float v);
float      clay_float_untag(ClayValue v);

/* Method function signature: receiver, argc, argv -> return value */
typedef ClayValue (*ClayMethodFunc)(ClayObject *self, int argc, ClayValue *argv);

/* Method entry stored in the methods table */
typedef struct {
    ClayMethodFunc func;
    void *context;       /* optional data for the method (used by BC compiler) */
    int max_args;        /* more arguments raise ArgumentError; -1: any (see clay_set_method_n) */
    const char *name;    /* (its methods-table key: for that error) */
} ClayMethod;

/*
 * ClayObject - the core object structure
 *
 * Every object has:
 *   - parent: prototype chain (NULL for root Object)
 *   - slots: hash table of named ClayValue slots
 *   - methods: hash table of named ClayMethod entries
 *   - refcount: reference counting for memory management
 *   - type: internal type tag for special objects (string, array, block)
 */
typedef enum {
    CLAY_TYPE_OBJECT = 0,
    CLAY_TYPE_STRING,
    CLAY_TYPE_ARRAY,
    CLAY_TYPE_BLOCK,
    CLAY_TYPE_DICT,
    CLAY_TYPE_FLOAT,
    CLAY_TYPE_PLUGIN,
    CLAY_TYPE_VEC3,
    CLAY_TYPE_COND      /* what ifTrue/ifFalse return (bootstrap.c) */
} ClayType;

/* gc_flags bit: the object has a _ctx (fiber) or _sock (socket) slot whose
 * resource clay_dealloc frees; other objects skip looking for them */
#define CLAY_OBJ_RESOURCE 0x80

struct ClayObject {
    ClayObject *parent;
    HashTable  *slots;
    HashTable  *methods;
    int         refcount;
    uint8_t     type;       /* a ClayType */
    uint8_t     gc_color;   /* cycle collector state (memory.c) */
    uint8_t     gc_flags;   /* the collector's flags, and CLAY_OBJ_RESOURCE */
    uint8_t     lock;       /* clay_obj_lock (thread-safe build; in the padding) */

    /* Type-specific data */
    union {
        struct {
            char  *data;
            size_t length;
        } string;

        struct {
            ClayValue *items;
            size_t     size;
            size_t     capacity;
        } array;

        struct {
            ClayMethodFunc func;
            ClayValue     *env;
            int            env_size;
            unsigned       env_are_cells : 1; /* 1 = env entries are ClayCell pointers */
            unsigned       break_id : 31;     /* nonzero: its break ends the call with
                                               * this id (clay_tag_blocks) */
            ClayObject    *outer_self;    /* VM blocks: self of the method that made
                                           * them (retained; NULL at top level) */
        } block;

        struct {
            HashTable *map;
            struct ClayDictOrder *order;   /* keys in insertion order (clay_dict.c) */
        } dict;

        struct {
            float value;
        } number_float;

        struct {
            void *data;
            void (*free_fn)(void *data);
            uint32_t size;    /* ClayPluginType.data_size, inherited by clones */
            uint8_t  owned;   /* 1 = data is Clay's zeroed buffer of size bytes,
                               * which clay_dealloc frees after free_fn */
        } plugin;

        struct {
            float x, y, z;
        } vec3;

        struct {
            ClayValue value;   /* the block's result (retained) */
            int       matched; /* 1 = a block ran: a chained ifTrue/ifFalse gives value */
        } cond;
    } as;
};

/* Convert between ClayValue and ClayObject* */
#define CLAY_OBJ(v)     ((ClayObject*)(v))
#define CLAY_VAL(obj)   ((ClayValue)(uintptr_t)(obj))

/* Nil value (clay_plugin.h defines the same value for plugins) */
#ifndef CLAY_NIL
#define CLAY_NIL        ((ClayValue)0)
#endif
#define CLAY_IS_NIL(v)  ((v) == CLAY_NIL)

/* True only for a real heap object (not nil, not a tagged int/float) — check
 * this before dereferencing CLAY_OBJ(v) on an argument of unknown type. */
#define CLAY_IS_OBJ(v)      (CLAY_IS_PTR(v) && !CLAY_IS_NIL(v))
#define CLAY_IS_TYPE(v, t)  (CLAY_IS_OBJ(v) && CLAY_OBJ(v)->type == (t))

/* Float type check: tagged float OR boxed float object */
#define CLAY_IS_FLOAT(v) (CLAY_IS_TAGGED_FLOAT(v) || \
    (CLAY_IS_PTR(v) && !CLAY_IS_NIL(v) && CLAY_OBJ(v)->type == CLAY_TYPE_FLOAT))

/* Boolean singletons */
extern ClayObject clay_true_obj;
extern ClayObject clay_false_obj;
#define CLAY_TRUE   CLAY_VAL(&clay_true_obj)
#define CLAY_FALSE  CLAY_VAL(&clay_false_obj)
#define CLAY_BOOL(c) ((c) ? CLAY_TRUE : CLAY_FALSE)
#define CLAY_IS_TRUE(v) ((v) == CLAY_TRUE)
#define CLAY_IS_FALSE(v) ((v) == CLAY_FALSE)

/* Truthy: everything except nil, false, integer 0, and float 0.0 */
#define CLAY_IS_TRUTHY(v) ((v) != CLAY_NIL && (v) != CLAY_FALSE && (v) != clay_int(0) && (v) != CLAY_TAG_FLOAT)

/* --- Object model --- */
ClayObject *clay_object_new(void);
void        clay_object_pool_return(ClayObject *obj); /* Return to free-list pool */
void        clay_object_pool_drain(void);   /* free this thread's pool (thread exit) */
ClayObject *clay_clone(ClayObject *proto);
void        clay_set_slot(ClayObject *obj, const char *name, ClayValue value);
/* clay_set_slot for a name that comes from data (setSlot, a plugin, a copied
 * object): it isn't interned (only names in code are; object.c) */
void        clay_set_slot_data(ClayObject *obj, const char *name, ClayValue value);
void        clay_slot_key_free(const char *key);      /* a slots table key (clay_dealloc) */
/* Slots shadowing inherited methods: the nearest definition (slot or method)
 * along the prototype chain wins. Only selectors some object actually shadows
 * take the careful lookup; see object.c. */
extern volatile long clay_shadow_count;
int         clay_selector_shadowed_slow(const char *selector);
/* Array's built-in at and size (array.c) */
extern ClayMethodFunc clay_builtin_array_at;
extern ClayMethodFunc clay_builtin_array_size;
static inline int clay_selector_shadowed(const char *selector) {
    return CLAY_ATOMIC_LOAD(&clay_shadow_count) != 0 && clay_selector_shadowed_slow(selector);
}
/* Goes up whenever a lookup's answer may change: a method is defined anywhere
 * or a selector becomes shadowed. Method caches (dispatch.c, the VM's inline
 * caches) record it and only use an entry while it is unchanged. */
extern volatile long clay_dispatch_epoch;
/* clay_set_slot for a value the caller owns: the slot takes that reference
 * (use for fresh objects, e.g. clay_set_slot_take(o, "k", CLAY_VAL(clay_string_new(s)))) */
void        clay_set_slot_take(ClayObject *obj, const char *name, ClayValue value);
ClayValue   clay_get_slot(ClayObject *obj, const char *name);
ClayValue   clay_get_slot_owned(ClayObject *obj, const char *name);   /* retained */
int         clay_find_slot_owned(ClayObject *obj, const char *name, ClayValue *out);   /* *out retained */
int         clay_has_slot(ClayObject *obj, const char *name);
/* Both at once: 1 and the value in *out if obj or a prototype has the slot,
 * else 0 and nil */
int         clay_find_slot(ClayObject *obj, const char *name, ClayValue *out);
void        clay_set_method(ClayObject *obj, const char *name, ClayMethodFunc func);
void        clay_set_method_ctx(ClayObject *obj, const char *name, ClayMethodFunc func, void *context);
/* A native method taking at most max_args arguments: dispatch raises
 * ArgumentError for more (clay_set_method: any number, the method checks) */
void        clay_set_method_n(ClayObject *obj, const char *name, ClayMethodFunc func, int max_args);
void        clay_set_method_full(ClayObject *obj, const char *name, ClayMethodFunc func,
                                 void *context, int max_args);
void        clay_raise_too_many(const char *method, int max_args, int got);
ClayMethodFunc clay_lookup_method(ClayObject *obj, const char *name);

/* The key method caches use for obj: the nearest methods table on its chain
 * (obj's own, else its parent's, ...). Objects without methods of their own
 * answer every lookup as that ancestor does (defining a method starts a new
 * epoch, and parents never change), so they share its entries. NULL only for
 * a chain without methods: not cacheable. */
static inline HashTable *clay_methods_key(ClayObject *obj) {
    for (; obj; obj = obj->parent)
        if (obj->methods) return obj->methods;
    return NULL;
}

/* setMethod methods hold a reference to their block (bootstrap.c) */
ClayObject *clay_method_block(const ClayMethod *m);   /* that block, or NULL */
void        clay_method_free(ClayMethod *m);          /* free(m) + release its block */

/* Full method lookup (returns ClayMethod* with context, uses global cache) */
ClayMethod *clay_cached_lookup(ClayObject *obj, const char *selector);
ClayMethod *clay_lookup_nearest(ClayObject *obj, const char *name);   /* NULL if a slot is nearer */

/* Inlined `c ifTrue { ... }` / `c ifFalse { ... }` (bootstrap.c): does the
 * block run, and the expression's value (owned) when it did or didn't */
int         clay_cond_test(ClayValue recv, int want_true, int chain);
ClayValue   clay_cond_ran(ClayValue recv, ClayValue val);
ClayValue   clay_cond_skipped(ClayValue recv);

/* Inlined counting loops: how many times `n times { ... }` runs (number.c;
 * like the method, a float is truncated; anything else raises), and a range
 * bound (range.c: an integer, else a TypeError) */
intptr_t    clay_times_count(ClayValue recv);
intptr_t    clay_range_bound(ClayValue v);

/* Invoke a method, setting context before call */
ClayValue clay_invoke(ClayMethod *m, ClayObject *obj, int argc, ClayValue *argv);

/* Context pointer set by dispatch before calling a method (for BC compiler) */
extern CLAY_THREAD_LOCAL void *clay_method_context;

/* When non-NULL, block trampolines bind this as 'self' (for slot-as-method dispatch) */
extern CLAY_THREAD_LOCAL ClayObject *clay_slot_method_self;

/* --- String interning --- */
const char *clay_intern(const char *name);

/* --- Method cache --- */
void clay_method_cache_clear(void);

/* --- Per-object lock (thread-safe build) ---
 * Guards an object's own containers (slots table, Array items, Dict map)
 * while one is read or changed. Held for a few instructions: never across
 * Clay code, a release (which can run Clay code), or another object's lock.
 * No-ops without threads. */
#ifdef CLAY_THREAD_SAFE
void clay_obj_lock_wait(ClayObject *o);   /* contended: spin, then yield */
static inline void clay_obj_lock(ClayObject *o) {
  #ifdef _MSC_VER
    if (_InterlockedExchange8((volatile char *)&o->lock, 1)) clay_obj_lock_wait(o);
  #else
    if (__atomic_exchange_n(&o->lock, 1, __ATOMIC_ACQUIRE)) clay_obj_lock_wait(o);
  #endif
}
static inline void clay_obj_unlock(ClayObject *o) {
  #ifdef _MSC_VER
    _InterlockedExchange8((volatile char *)&o->lock, 0);
  #else
    __atomic_store_n(&o->lock, 0, __ATOMIC_RELEASE);
  #endif
}
#else
  #define clay_obj_lock(o)   ((void)0)
  #define clay_obj_unlock(o) ((void)0)
#endif

/* --- Memory management --- */
ClayObject *clay_retain(ClayObject *obj);
void        clay_release(ClayObject *obj);

/* Retain a ClayValue if it's a heap-allocated object (safe no-op for ints, floats, nil, booleans) */
static inline void clay_retain_val(ClayValue v) {
    if (CLAY_IS_PTR(v) && !CLAY_IS_NIL(v) && v != CLAY_TRUE && v != CLAY_FALSE) {
        clay_retain(CLAY_OBJ(v));
    }
}

/* Release a ClayValue if it's a heap-allocated object (safe no-op for ints, floats, nil, booleans) */
static inline void clay_release_val(ClayValue v) {
    if (CLAY_IS_PTR(v) && !CLAY_IS_NIL(v) && v != CLAY_TRUE && v != CLAY_FALSE) {
        clay_release(CLAY_OBJ(v));
    }
}

/* Memory diagnostics counters (volatile long for atomic increment in MT builds) */
extern volatile long clay_alloc_count;
extern volatile long clay_dealloc_count;

/* --- Message dispatch --- */
ClayValue   clay_send_val(ClayValue receiver, const char *selector, int argc, ClayValue *argv);
ClayValue   clay_send_super(ClayValue receiver, ClayObject *defining_obj,
                            const char *selector, int argc, ClayValue *argv);

/* Legacy API - still works for object pointers */
#define clay_send(recv, sel, ac, av) clay_send_val(CLAY_VAL(recv), sel, ac, av)

/* Ownership-normalizing sends, used by generated C (and matching the VM's
 * native_send). A method's result is a new reference unless it *is* the
 * receiver or one of the arguments (e.g. `println` returns self), in which case
 * it is borrowed. These retain such aliased results, so the caller always owns
 * exactly one reference to the returned value. */
ClayValue   clay_send_owned(ClayValue receiver, const char *selector, int argc, ClayValue *argv);
/* -x (an owned result): numbers directly, anything else is sent negated
 * (generated C; the VM's NEGATE does the same) */
ClayValue   clay_negate(ClayValue v);
ClayValue   clay_self_get(ClayValue self, const char *name);  /* bare `name` in a method, owned */
ClayValue   clay_send_super_owned(ClayValue receiver, ClayObject *defining_obj,
                                  const char *selector, int argc, ClayValue *argv);
/* The same, for a send whose block literal has a break: nil if one ends it */
ClayValue   clay_send_owned_catch_break(ClayValue receiver, const char *selector,
                                        int argc, ClayValue *argv);
ClayValue   clay_send_super_owned_catch_break(ClayValue receiver, ClayObject *defining_obj,
                                              const char *selector, int argc, ClayValue *argv);

/* Used by generated functions on return: `rv` holds a reference owned by the
 * function; if it is the receiver (or, for methods, an argument), give that
 * reference up so the result is borrowed — the convention above. Blocks pass
 * argc = 0: callers of blocks (each, map, ifTrue, ...) always own the result. */
ClayValue   clay_return_value(ClayValue rv, ClayValue self, int argc, ClayValue *argv);

/* --- Bootstrap / core prototypes --- */
extern ClayObject *clay_Object;
extern ClayObject *clay_Number;
extern ClayObject *clay_String;
extern ClayObject *clay_Array;
extern ClayObject *clay_Block;
extern ClayObject *clay_Nil;
extern ClayObject *clay_Boolean;
extern ClayObject *clay_Error;
extern ClayObject *clay_Dict;
extern ClayObject *clay_Math;
extern ClayObject *clay_Console;
extern ClayObject *clay_File;
extern ClayObject *clay_System;
extern ClayObject *clay_FFI;
extern ClayObject *clay_Date;
extern ClayObject *clay_Http;
extern ClayObject *clay_Regex;
extern ClayObject *clay_Crypto;
extern ClayObject *clay_Process;
extern ClayObject *clay_Fiber;

/* Fiber engine hooks: the bytecode VM gives each fiber its own VM stack and
 * frames and swaps them on resume/yield. NULL for natively compiled programs. */
typedef struct {
    void *(*create)(void);                  /* per-fiber engine state */
    void  (*enter)(void *state, int first); /* save caller's state, switch to the fiber's */
    void  (*leave)(void *state, int done);  /* save the fiber's state, restore the caller's */
    void  (*destroy)(void *state);
} ClayFiberHooks;
extern const ClayFiberHooks *clay_fiber_hooks;
extern ClayObject *clay_Db;
extern ClayObject *clay_Range;

extern ClayObject *clay_Graphics;

extern ClayObject *clay_Vec3;

extern ClayObject *clay_Thread;
extern ClayObject *clay_Mutex;    /* sync.c */
extern ClayObject *clay_Atomic;
void clay_sync_init(void);
extern ClayObject *clay_Socket;
void clay_socket_free(intptr_t fd);   /* closes a socket descriptor (memory.c, when its object is freed) */
extern ClayObject *clay_VM;

/* Thread VM initialization callback (set by compiler) */
void clay_thread_set_vm_init(void (*fn)(void));
void clay_thread_set_vm_fini(void (*fn)(void));   /* frees what vm_init made */

/* Loop control signal singletons(Error clones used by break/continue) */
extern ClayObject *clay_BreakSignal;
extern ClayObject *clay_ContinueSignal;
extern ClayObject *clay_ReturnSignal;   /* internal: prototype of non-local return signals */

/* Fiber context cleanup (called from memory.c when fiber objects are freed) */
void clay_fiber_context_free(intptr_t ctx_ptr);

/* Regex search — public API for String convenience methods */
int clay_regex_search(const char *pat, const char *text, int *match_start, int *match_len);

/* Run argv (NULL-terminated; argv[0] searched on PATH) with no shell, stdin
 * and stderr inherited. Its stdout is copied to ours; or, with out given, its
 * first out_sz - 1 bytes are kept there (NUL-terminated) and its stderr is
 * dropped. Returns the exit code, or -1 if it could not be started (why, if
 * given, says why). process.c; Clay code uses Process run / stream. */
int clay_process_call(const char *const *argv, char *out, size_t out_sz,
                      char *why, size_t why_sz);

/* Delete a file, or a directory and everything in it, without following
 * symbolic links (or Windows junctions): 1 if it was removed, 0 if nothing
 * was there, -1 if something could not be removed. file.c (File deleteTree). */
int clay_file_remove_tree(const char *path);

void clay_bootstrap(void);
void clay_shutdown(void);
void clay_set_args(int argc, char **argv);

/* --- Plugin system --- */
/* Check if a name is a plugin-registered global */
int clay_plugin_is_global(const char *name);
extern const char *clay_executable_path;   /* set by the clay CLI (System executable) */
/* Get a plugin-registered prototype by name (or NULL) */
ClayObject *clay_plugin_get_global(const char *name);
void        clay_plugin_auto_load(const char *exe_path);   /* load every plugin in <exe dir>/plugins */

/* --- String helpers --- */
ClayObject *clay_string_new(const char *str);
ClayObject *clay_string_new_len(const char *str, size_t len);
const char *clay_string_data(ClayObject *obj);

/* --- Array helpers --- */
ClayObject *clay_array_new(void);
void        clay_array_append(ClayObject *arr, ClayValue val);
ClayValue   clay_array_at(ClayObject *arr, size_t index);
int         clay_slot_cas(ClayObject *obj, const char *name, ClayValue expect, ClayValue value);
ClayValue   clay_own_slot_owned(ClayObject *obj, const char *name);   /* own slot only, retained */
ClayValue   clay_array_at_owned(ClayObject *arr, size_t index);   /* retained (nil past the end) */
size_t      clay_array_size(ClayObject *arr);

/* --- Block helpers --- */
ClayObject *clay_block_new(ClayMethodFunc func, ClayValue *env, int env_size);
ClayObject *clay_block_new_cells(ClayMethodFunc func, ClayValue *env, int env_size);
void        clay_block_keep_self(ClayObject *block, ClayObject *self);   /* outer_self, retained */

/* --- Dict helpers --- */
ClayObject *clay_dict_new(void);
void        clay_dict_set(ClayObject *dict, const char *key, ClayValue val);
ClayValue   clay_dict_get(ClayObject *dict, const char *key);
int         clay_dict_has(ClayObject *dict, const char *key);
void        clay_dict_remove(ClayObject *dict, const char *key);
size_t      clay_dict_size(ClayObject *dict);
/* Entries in insertion order: pos starts at 0; returns 0 at the end */
int         clay_dict_next(ClayObject *dict, size_t *pos, const char **key, ClayValue *val);
void        clay_dict_copy_into(ClayObject *dst, ClayObject *src);  /* clone */
void        clay_dict_free_contents(ClayObject *dict);              /* dealloc */

/* --- Vec3 helpers --- */
ClayObject *clay_vec3_new(float x, float y, float z);
void        clay_vec3_init_methods(ClayObject *proto);

/* --- Debug --- */
void        clay_inspect(ClayObject *obj);

/* --- Error handling (setjmp/longjmp) --- */
#include <setjmp.h>
#if defined(__APPLE__)
/* setjmp/longjmp there save and restore the signal mask: two system calls
 * per try frame. Clay doesn't change signal masks, so skip that. */
int  _setjmp(jmp_buf env);
void _longjmp(jmp_buf env, int val) __attribute__((noreturn));
#define CLAY_SETJMP(env)       _setjmp(env)
#define CLAY_LONGJMP(env, val) _longjmp(env, val)
#else
#define CLAY_SETJMP(env)       setjmp(env)
#define CLAY_LONGJMP(env, val) longjmp(env, val)
#endif

/* Try/catch frames — linked list on the C stack (no fixed limit) */
/* Execution-engine state saved with each try frame (see ClayTryHooks) */
#define CLAY_TRY_ENGINE_STATE_SIZE 128

/* What a C function owns only while a call it makes is running: objects
 * (the temporary Number wrapper dispatch creates for an int receiver, say),
 * and in generated code the addresses of the variables, temporaries and cells
 * holding a reference. An error, break, continue or non-local return
 * unwinding past that call releases them: each try frame records the depth
 * and restoring it releases what is above (an address's value, set to nil).
 * One list per fiber. Entries are tagged pointers (CLAY_UW_*). */
typedef struct ClayUnwindList {
    uintptr_t *items;
    int count;
    int capacity;
} ClayUnwindList;
#define CLAY_UW_OBJECT 0     /* a ClayObject * */
#define CLAY_UW_TEMP   1     /* a ClayValue * holding a statement's temporary */
#define CLAY_UW_VAR    2     /* a ClayValue * holding a variable, parameter or __rv */
#define CLAY_UW_CELL   3     /* a ClayCell ** */
extern CLAY_THREAD_LOCAL ClayUnwindList *clay_unwind_list;   /* NULL: the thread's own */
void clay_unwind_push(ClayObject *obj);
void clay_unwind_pop(void);              /* normal path: the caller releases it */
void clay_unwind_list_free(ClayUnwindList *list);   /* releases what remains */
/* Generated code (codegen.c) registers what it owns as it goes, and drops the
 * entries without releasing them on the normal path. Inline: a generated
 * function does this for every temporary. */
ClayUnwindList *clay_uw_thread_list(void);           /* the thread's own, made current */
void clay_uw_thread_free(void);                      /* free it (thread exit) */
void clay_uw_grow(ClayUnwindList *l);
void clay_uw_drop_slow(ClayUnwindList *l, int n);
static inline ClayUnwindList *clay_uw_list(void) {
    ClayUnwindList *l = clay_unwind_list;
    return l ? l : clay_uw_thread_list();
}
static inline void clay_uw_add(uintptr_t entry) {
    ClayUnwindList *l = clay_uw_list();
    if (l->count == l->capacity) clay_uw_grow(l);
    l->items[l->count++] = entry;
}
static inline int  clay_uw_mark(void) { return clay_uw_list()->count; }
static inline void clay_uw_reset(int mark) { clay_uw_list()->count = mark; }   /* drop all above */
static inline void clay_uw_temp(ClayValue *slot) { clay_uw_add((uintptr_t)slot | CLAY_UW_TEMP); }
static inline void clay_uw_var(ClayValue *slot) { clay_uw_add((uintptr_t)slot | CLAY_UW_VAR); }
/* drop the n most recent temporaries (usually the top n entries) */
static inline void clay_uw_drop(int n) {
    ClayUnwindList *l = clay_uw_list();
    for (int i = 1; i <= n; i++)
        if ((l->items[l->count - i] & 3) != CLAY_UW_TEMP) { clay_uw_drop_slow(l, n); return; }
    l->count -= n;
}

/* Variables threads can share, in generated C (codegen.c): top-level
 * variables and cells. A read is CLAY_VAR_GET(&x) then CLAY_VAR_HELD(t), and
 * the statement's cleanup CLAY_VAR_DONE(t); a write is clay_var_set(&x, v),
 * which takes v's reference. With threads the read retains the value under
 * the location's stripe lock (a store on another thread can't free it while
 * the statement uses it), and unwinding releases it; without threads they are
 * a plain read and nothing. CLAY_TS counts those unwind entries in
 * clay_uw_drop. */
#ifdef CLAY_THREAD_SAFE
  #define CLAY_TS 1
  static inline ClayValue clay_var_get(ClayValue *p) {
      clay_stripe_lock(p);
      ClayValue v = *p;
      clay_retain_val(v);
      clay_stripe_unlock(p);
      return v;
  }
  static inline ClayValue clay_var_keep(ClayValue v) { clay_retain_val(v); return v; }
  #define CLAY_VAR_GET(p)   clay_var_get(p)
  #define CLAY_VAR_KEEP(v)  clay_var_keep(v)       /* the same reference for another read */
  #define CLAY_VAR_HELD(t)  clay_uw_temp(&(t))
  #define CLAY_VAR_DONE(t)  clay_release_val(t)
#else
  #define CLAY_TS 0
  #define CLAY_VAR_GET(p)   (*(p))
  #define CLAY_VAR_KEEP(v)  (v)
  #define CLAY_VAR_HELD(t)  ((void)0)
  #define CLAY_VAR_DONE(t)  ((void)0)
#endif
static inline void clay_var_set(ClayValue *p, ClayValue v) {
    clay_stripe_lock(p);
    ClayValue old = *p;
    *p = v;
    clay_stripe_unlock(p);
    clay_release_val(old);
}

typedef struct ClayTryFrame {
    jmp_buf buf;
    struct ClayTryFrame *prev;
    /* Snapshot taken by clay_try_push and restored by clay_raise before it
     * jumps here: a longjmp skips the code that would normally restore these */
    ClayObject *slot_method_self;
    int trace_depth;
    int trace_overflow;
    ClayValue return_id;    /* nonzero: catches non-local returns for this method call */
    int break_id;           /* nonzero: catches the break of blocks tagged with it */
    int thread_boundary;    /* a thread's outermost frame (thread.c): a break or
                               return raised on the thread is taken here and
                               raised again on the thread that started it */
    int unwind_depth;       /* clay_unwind_list count when pushed */
    /* the engine's own struct (ClayTryHooks): words, so it is aligned for pointers */
    uintptr_t engine_state[CLAY_TRY_ENGINE_STATE_SIZE / sizeof(uintptr_t)];
} ClayTryFrame;

/* Hooks for an execution engine (the bytecode VM) to save and restore its own
 * state — code pointer, ip, stack depth, current self — with each try frame.
 * NULL for natively compiled programs. */
typedef struct {
    void (*save)(void *state);      /* at clay_try_push */
    void (*restore)(void *state);   /* in clay_raise, before jumping */
} ClayTryHooks;
extern const ClayTryHooks *clay_try_hooks;

void clay_try_save_state(ClayTryFrame *frame);

typedef struct {
    ClayTryFrame *head;          /* linked list of active try frames */
    ClayValue current_error;     /* the error being raised */
} ClayErrorStack;

extern CLAY_THREAD_LOCAL ClayErrorStack clay_error_stack;

/* Push/pop try frames — caller must declare a local ClayTryFrame variable */
#define clay_try_push(frame) \
    ((frame)->prev = clay_error_stack.head, \
     clay_error_stack.head = (frame), \
     clay_try_save_state(frame), \
     CLAY_SETJMP((frame)->buf))
#define clay_try_pop() \
    (clay_error_stack.head = clay_error_stack.head->prev)

/* Raise an error — longjmps to nearest try frame, or aborts */
void clay_raise(ClayValue error);

/* On the thread that started work on another thread (parallelMap), for an
 * error that work raised: a break or non-local return whose call or method is
 * no longer running here becomes the RuntimeError it would be on one thread.
 * Takes the error's reference; gives back the one to raise. */
ClayValue clay_signal_from_thread(ClayValue error);

/* break / continue / non-local return travel as errors; user try/catch lets
 * them through (running finally) instead of catching them */
int  clay_is_control_signal(ClayValue error);
/* Loop methods (each, times, whileTrue, ...): classify a caught error. For
 * break/continue the signal is consumed (released); otherwise the caller
 * re-raises it. */
#define CLAY_SIGNAL_BREAK    1
#define CLAY_SIGNAL_CONTINUE 2
int  clay_loop_signal(ClayValue error);
/* Is error the given plain signal (CLAY_SIGNAL_BREAK or _CONTINUE; not a
 * break tagged with an id)? If so it is consumed; otherwise the caller
 * re-raises it. */
int  clay_take_signal(ClayValue error, int which);
/* A break in a block literal passed to a message ends that call, with nil.
 * The send gets a new id (clay_break_id_next), tags the blocks it passes
 * that have none (clay_tag_blocks), and runs in a frame that catches the
 * break carrying its id (clay_catch_break: 1 if one ended fn(ctx), 0 if it
 * returned; other errors pass through). The block raises it with
 * clay_raise_break(its break_id); with no id that is the plain signal (a
 * whileTrue body's, which Block's whileTrue catches). Loop methods catch
 * only plain ones (clay_loop_signal). */
int  clay_break_id_next(void);
void clay_tag_blocks(int id, int argc, ClayValue *argv);
int  clay_catch_break(void (*fn)(void *), void *ctx, int id);
void clay_raise_break(int id);   /* does not return */

/* Non-local return: `return v` inside a block returns from the method the
 * block was written in. Each such method activation gets an id; the block
 * raises a ReturnSignal carrying (value, id) and the method catches it. */
ClayValue clay_return_id_next(void);
void      clay_raise_return(ClayValue value, ClayValue id);   /* takes a reference to value; does not return */
int       clay_return_matches(ClayValue error, ClayValue id, ClayValue *value_out); /* consumes a matched signal */

/* Source location tracking for error messages */
extern CLAY_THREAD_LOCAL int clay_source_line;
extern CLAY_THREAD_LOCAL const char *clay_source_file;

/* A permanent copy of a source path, the same pointer for equal paths: what
 * clay_source_file, trace frames and compiled code point at, since they
 * outlive the parser's strings. */
const char *clay_intern_file(const char *path);
/* Bundled-brick files shown relative to lib/ in errors and tracebacks */
void clay_set_lib_dir(const char *dir);
const char *clay_display_file(const char *path);
const char *clay_path_under(const char *dir, const char *path);

/* Output hook — when set, all println/print calls route through this
 * instead of writing to stdout. Used by DAP to send output events. */
extern void (*clay_output_fn)(const char *text);

/* HTTP GET for C callers (http.c): the body as a new string, or NULL on failure */
char *clay_http_get_text(const char *url, int *status);

/* Create an Error object with message and type */
ClayObject *clay_error_new(const char *message, const char *type);

/* What `type` says about an object: "String", "Array", ..., a prototype's _name, else "Object".
 * Valid while the object is alive. Used to say what did not understand a message. */
const char *clay_type_name(ClayObject *obj);

/* The traceback printed when an error ends a program: an Error's stack trace
 * with repeats counted and long ones cut in the middle. Both return a
 * malloc'd string of whole lines, or NULL. */
char *clay_traceback_format(const char *trace);
char *clay_error_traceback(ClayValue err);
/* What an uncaught error's report calls it: its type ("RuntimeError",
 * "MethodNotFound", ...), or "Error". Valid while err is alive. */
const char *clay_error_kind(ClayValue err);

/* --- Call trace (shadow call stack for stack traces) --- */
#define CLAY_MAX_TRACE_DEPTH 64

/* A frame is a call: where it was made and the message sent. kind says what
 * the call ran, so a traceback can name the code each line is in: a method
 * or block body marks the frame that called it when it starts. */
#define CLAY_FRAME_CALL   0   /* a built-in (or not entered): no Clay code */
#define CLAY_FRAME_METHOD 1   /* a method written in Clay */
#define CLAY_FRAME_BLOCK  2   /* a block (value, each, ifTrue, ...) */

typedef struct {
    const char *file;
    const char *selector;
    const void *code;   /* what a VM method or block runs (clay_vm_frame_name), or NULL */
    int line;
    int kind;           /* CLAY_FRAME_* */
} ClayTraceFrame;

typedef struct {
    ClayTraceFrame frames[CLAY_MAX_TRACE_DEPTH];
    int depth;
    int overflow;   /* pushes beyond CLAY_MAX_TRACE_DEPTH (not recorded) */
} ClayCallTrace;

extern CLAY_THREAD_LOCAL ClayCallTrace clay_call_trace;
/* 0 = skip tracing for performance, 1 = trace, 2 = trace, and the profiler
 * wants a sample (its timer, another thread, sets that) */
extern CLAY_THREAD_LOCAL volatile int clay_trace_enabled;

/* Frames past CLAY_MAX_TRACE_DEPTH, kept only for a thread being profiled
 * (clay --profile): the overflow-th goes at clay_trace_deep[overflow - 1] */
extern CLAY_THREAD_LOCAL ClayTraceFrame *clay_trace_deep;
extern CLAY_THREAD_LOCAL int clay_trace_deep_cap;

/* The profiler (src/compiler/profile.c) asks for a sample from a timer; the
 * next change to the call trace calls the hook first, while the trace is still
 * what it was when the timer fired. So anything that changes the trace must
 * pass a CLAY_PROFILE_POINT before it does. (Pushes and pops, the hot ones,
 * test for it along with tracing being on.) */
extern void (*clay_profile_hook)(void);
#define CLAY_PROFILE_POINT() do { if (clay_trace_enabled == 2) clay_profile_hook(); } while (0)
static inline int clay_trace_on(void) {
    int on = clay_trace_enabled;
    if (on == 1) return 1;
    if (on == 2) clay_profile_hook();
    return on;
}

static inline void clay_trace_push(const char *file, int line, const char *sel) {
    if (!clay_trace_on()) return;
    ClayTraceFrame *f;
    if (clay_call_trace.depth < CLAY_MAX_TRACE_DEPTH) {
        f = &clay_call_trace.frames[clay_call_trace.depth++];
    } else {
        int over = clay_call_trace.overflow++;   /* keep pushes and pops balanced */
        if (over >= clay_trace_deep_cap) return;
        f = &clay_trace_deep[over];
    }
    f->file = file;
    f->line = line;
    f->selector = sel;
    f->code = NULL;
    f->kind = CLAY_FRAME_CALL;
}

/* A method or block body starting: mark the call that ran it. A block only
 * marks a call nothing has claimed, so a block run directly by its method
 * (no call of its own) leaves the method's frame a method. */
static inline void clay_trace_enter_code(int kind, const void *code) {
    if (!clay_trace_enabled || clay_call_trace.depth == 0) return;
    ClayTraceFrame *f;
    if (clay_call_trace.overflow == 0) f = &clay_call_trace.frames[clay_call_trace.depth - 1];
    else if (clay_call_trace.overflow <= clay_trace_deep_cap) f = &clay_trace_deep[clay_call_trace.overflow - 1];
    else return;
    if (kind == CLAY_FRAME_METHOD || f->kind != CLAY_FRAME_METHOD) {
        f->kind = kind;
        f->code = code;   /* (of several blocks one call runs, the latest) */
    }
}

static inline void clay_trace_enter(int kind) { clay_trace_enter_code(kind, NULL); }

static inline void clay_trace_pop(void) {
    if (!clay_trace_on()) return;
    if (clay_call_trace.overflow > 0) clay_call_trace.overflow--;
    else if (clay_call_trace.depth > 0) clay_call_trace.depth--;
}

/* The newest count frames, taken off the trace (a fiber that yields takes its
 * frames with it) and put back on top of whatever is there when it resumes */
typedef struct {
    ClayTraceFrame *frames;   /* the recorded ones, oldest first */
    int recorded;
    int count;                /* all of them, recorded or only counted */
    int kind;                 /* what the frame under them ran */
    const void *code;
} ClayTraceSegment;
int  clay_trace_size(void);   /* frames now, counting those not recorded */
void clay_trace_take(ClayTraceSegment *seg, int base);   /* those after the first base */
void clay_trace_put(ClayTraceSegment *seg);

/* A VM method or block frame's name for a profile ("Point norm", "each
 * {main.clay:12}") in buf; 0 if the frame has no VM code (vm_bridge.c) */
int clay_vm_frame_name(const ClayTraceFrame *f, char *buf, size_t cap);

/* --- Cell (heap-allocated box for by-reference capture in C codegen) --- */
typedef struct {
    int       refcount;
    uint8_t   gc_color;     /* cycle collector state, as in ClayObject */
    uint8_t   gc_flags;
    ClayValue value;
} ClayCell;

ClayCell   *clay_cell_new(ClayValue initial);
void        clay_cell_retain(ClayCell *cell);
void        clay_cell_release(ClayCell *cell);
ClayValue   clay_cell_get(ClayCell *cell);           /* its value, retained (thread-safe) */
void        clay_cell_set(ClayCell *cell, ClayValue v);   /* v borrowed (retained) */
static inline void clay_uw_cell(ClayCell **slot) { clay_uw_add((uintptr_t)slot | CLAY_UW_CELL); }

#ifdef __cplusplus
}
#endif

#endif /* CLAY_H */
