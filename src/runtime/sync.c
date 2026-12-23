/*
 * sync.c - Mutex and Atomic: what threads use for a read followed by a write
 * (the runtime makes each single read or change whole, not a sequence).
 *
 *   m = Mutex new
 *   m lock { total = total + x }    // one thread at a time; unlocked again on
 *                                   // an error, break or return out of the block
 *   n = Atomic new(0)
 *   n add(1)                        // the new value
 *   n get / n set(v) / n compareAndSet(old, new) / n update { |v| v * 2 }
 *
 * Without -DCLAY_THREAD_SAFE there is one thread: `lock` just runs its block,
 * and Atomic is a plain box, so a program runs the same in both builds.
 *
 * A Mutex is reentrant (the thread holding it can lock it again). Its OS lock
 * is the object's plugin data, made on first use. An Atomic keeps its value in
 * its own `_value` slot (so the collector and dealloc need nothing new); every
 * change is a compare-and-set on that slot (clay_slot_cas), and add/update
 * retry when another thread changed the value while they computed.
 */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "clay.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

ClayObject *clay_Mutex  = NULL;
ClayObject *clay_Atomic = NULL;

/* ---------------------------------------------------------------- Mutex */

#ifdef CLAY_THREAD_SAFE
#ifdef _WIN32
#include <windows.h>
typedef CRITICAL_SECTION SyncLock;   /* (reentrant) */
static void sync_init(SyncLock *l)    { InitializeCriticalSection(l); }
static void sync_destroy(SyncLock *l) { DeleteCriticalSection(l); }
static void sync_acquire(SyncLock *l) { EnterCriticalSection(l); }
static void sync_release(SyncLock *l) { LeaveCriticalSection(l); }
#else
#include <pthread.h>
typedef pthread_mutex_t SyncLock;
static void sync_init(SyncLock *l) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(l, &a);
    pthread_mutexattr_destroy(&a);
}
static void sync_destroy(SyncLock *l) { pthread_mutex_destroy(l); }
static void sync_acquire(SyncLock *l) { pthread_mutex_lock(l); }
static void sync_release(SyncLock *l) { pthread_mutex_unlock(l); }
#endif

static void mutex_free(void *data) {
    sync_destroy((SyncLock *)data);
    free(data);
}

/* self's OS lock, made on first use (under self's lock: two threads may be
 * first at once) */
static SyncLock *mutex_of(ClayObject *self) {
    clay_obj_lock(self);
    SyncLock *l = (SyncLock *)self->as.plugin.data;
    if (!l) {
        l = (SyncLock *)malloc(sizeof(SyncLock));
        if (!l) { clay_obj_unlock(self); fprintf(stderr, "clay: out of memory\n"); exit(1); }
        sync_init(l);
        self->as.plugin.data = l;
    }
    clay_obj_unlock(self);
    return l;
}
#endif

/* lock { ... }: the block's value, run while holding the mutex */
static ClayValue mutex_lock(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_BLOCK))
        clay_raise_argument_error("Mutex lock", "expects a block");
    if (self->type != CLAY_TYPE_PLUGIN)
        clay_raise(CLAY_VAL(clay_error_new("lock: not a Mutex", "TypeError")));
#ifdef CLAY_THREAD_SAFE
    SyncLock *l = mutex_of(self);
    sync_acquire(l);
    ClayTryFrame tf;
    if (clay_try_push(&tf) == 0) {
        ClayValue r = clay_send(CLAY_OBJ(argv[0]), "value", 0, NULL);
        clay_try_pop();
        sync_release(l);
        return r;
    }
    /* an error, break, continue or return leaving the block: unlocked first */
    ClayValue err = clay_error_stack.current_error;
    sync_release(l);
    clay_raise(err);
    return CLAY_NIL;
#else
    return clay_send(CLAY_OBJ(argv[0]), "value", 0, NULL);
#endif
}

/* ---------------------------------------------------------------- Atomic */

static ClayValue atomic_init(ClayObject *self, int argc, ClayValue *argv) {
    clay_set_slot(self, "_value", argc > 0 ? argv[0] : CLAY_NIL);
    return CLAY_VAL(self);
}

static ClayValue atomic_get(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    return clay_own_slot_owned(self, "_value");
}

static ClayValue atomic_set(ClayObject *self, int argc, ClayValue *argv) {
    ClayValue v = argc > 0 ? argv[0] : CLAY_NIL;
    clay_set_slot(self, "_value", v);
    return v;   /* (an argument: borrowed) */
}

static ClayValue atomic_cas(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 2) clay_raise_argument_error("Atomic compareAndSet", "expects (expected, new)");
    return CLAY_BOOL(clay_slot_cas(self, "_value", argv[0], argv[1]));
}

static int held(ClayValue v) {
    return CLAY_IS_PTR(v) && !CLAY_IS_NIL(v) && v != CLAY_TRUE && v != CLAY_FALSE;
}

/* The value made from the current one by f (Clay code, run without any lock),
 * stored if the value is still the one f saw; otherwise again from the new one */
static ClayValue atomic_change(ClayObject *self, ClayValue (*f)(ClayValue cur, ClayValue arg),
                               ClayValue arg) {
    for (;;) {
        ClayValue cur = clay_own_slot_owned(self, "_value");
        if (held(cur)) clay_unwind_push(CLAY_OBJ(cur));   /* (released if f raises) */
        ClayValue next = f(cur, arg);
        if (held(cur)) clay_unwind_pop();
        int stored = clay_slot_cas(self, "_value", cur, next);
        clay_release_val(cur);
        if (stored) return next;   /* (owned: the caller's) */
        clay_release_val(next);
    }
}

static ClayValue plus(ClayValue cur, ClayValue n) {
    return clay_send_owned(cur, "+", 1, &n);
}

static ClayValue apply(ClayValue cur, ClayValue blk) {
    return clay_send_owned(blk, "value", 1, &cur);
}

/* add(n): the new value (n defaults to 1) */
static ClayValue atomic_add(ClayObject *self, int argc, ClayValue *argv) {
    return atomic_change(self, plus, argc > 0 ? argv[0] : clay_int(1));
}

/* update { |v| ... }: the new value; the block may run more than once, when
 * another thread changes the value first */
static ClayValue atomic_update(ClayObject *self, int argc, ClayValue *argv) {
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_BLOCK))
        clay_raise_argument_error("Atomic update", "expects a block");
    return atomic_change(self, apply, argv[0]);
}

static ClayValue atomic_to_string(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    ClayValue v = clay_own_slot_owned(self, "_value");
    if (held(v)) clay_unwind_push(CLAY_OBJ(v));
    ClayValue s = clay_send_owned(v, "toString", 0, NULL);
    if (held(v)) clay_unwind_pop();
    clay_release_val(v);
    const char *text = CLAY_IS_TYPE(s, CLAY_TYPE_STRING) ? clay_string_data(CLAY_OBJ(s)) : "?";
    size_t n = strlen(text) + 9;
    char *buf = (char *)malloc(n);
    snprintf(buf, n, "Atomic(%s)", text);
    clay_release_val(s);
    ClayObject *r = clay_string_new(buf);
    free(buf);
    return CLAY_VAL(r);
}

void clay_sync_init(void) {
    clay_Mutex = clay_object_new();
    clay_Mutex->parent = clay_Object;
    clay_Mutex->type = CLAY_TYPE_PLUGIN;   /* clones get the OS lock's free_fn */
#ifdef CLAY_THREAD_SAFE
    clay_Mutex->as.plugin.free_fn = mutex_free;
#endif
    clay_Mutex->refcount = CLAY_REFCOUNT_IMMORTAL;
    clay_set_slot_take(clay_Mutex, "_name", CLAY_VAL(clay_string_new("Mutex")));
    clay_set_method_n(clay_Mutex, "lock", mutex_lock, 1);

    clay_Atomic = clay_object_new();
    clay_Atomic->parent = clay_Object;
    clay_Atomic->refcount = CLAY_REFCOUNT_IMMORTAL;
    clay_set_slot_take(clay_Atomic, "_name", CLAY_VAL(clay_string_new("Atomic")));
    clay_set_method_n(clay_Atomic, "init", atomic_init, 1);
    clay_set_method_n(clay_Atomic, "get", atomic_get, 0);
    clay_set_method_n(clay_Atomic, "set", atomic_set, 1);
    clay_set_method_n(clay_Atomic, "compareAndSet", atomic_cas, 2);
    clay_set_method_n(clay_Atomic, "add", atomic_add, 1);
    clay_set_method_n(clay_Atomic, "update", atomic_update, 1);
    clay_set_method_n(clay_Atomic, "toString", atomic_to_string, 0);
}
