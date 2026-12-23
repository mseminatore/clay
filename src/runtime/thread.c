/*
 * thread.c - Thread spawn/await for Clay
 *
 * Thread spawn(block) → Future
 * future await() → result (blocks until done)
 *
 * Requires -DCLAY_THREAD_SAFE build for atomic refcounts.
 * Each worker thread gets its own VM context (thread-local g_bc, g_vm).
 */
/* The runtime builds with _POSIX_C_SOURCE, which on macOS hides
 * _SC_NPROCESSORS_ONLN (not POSIX); glibc declares it regardless */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "clay.h"
#include "thread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/* Callback to initialize a worker thread's VM context.
 * Set by the compiler (bc_compiler.c) at startup. */
static void (*g_thread_vm_init)(void) = NULL;

void clay_thread_set_vm_init(void (*fn)(void)) {
    g_thread_vm_init = fn;
}

static void (*g_thread_vm_fini)(void) = NULL;

void clay_thread_set_vm_fini(void (*fn)(void)) {
    g_thread_vm_fini = fn;
}

#ifdef CLAY_THREAD_SAFE

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#endif

/* An error a spawned thread's block raised, made fit for await to raise: a
 * break or a non-local return can't leave the block (what it would end may
 * be gone by then, or on another thread), so it becomes a RuntimeError */
static ClayValue thread_error(ClayValue err) {
    if (!clay_is_control_signal(err)) return err;
    clay_release_val(err);
    return CLAY_VAL(clay_error_new("break or return can't leave a block run by Thread spawn", "RuntimeError"));
}

/* ---- Future internal state ----
 * Shared by the future object and the worker thread running its block, each
 * holding one of `refs`: whichever lets go last frees it, so a future dropped
 * before its thread ends leaves the thread its data (and the block). */
typedef struct {
    ClayValue    result;  /* the block's value (owned), once done and not failed */
    ClayValue    error;   /* the error the block raised (owned), once failed */
    int          done;    /* under lock */
    int          failed;
    int          joined;  /* posix: joined or detached (once only: a second is undefined) */
    long         refs;    /* atomic */
#ifdef _WIN32
    HANDLE       thread_handle;
    CRITICAL_SECTION lock;
#else
    pthread_t    thread_id;
    pthread_mutex_t lock;
    pthread_cond_t  cond;
#endif
    ClayObject  *block;   /* retained: the block the thread runs */
} FutureData;

static void fd_lock(FutureData *fd) {
#ifdef _WIN32
    EnterCriticalSection(&fd->lock);
#else
    pthread_mutex_lock(&fd->lock);
#endif
}

static void fd_unlock(FutureData *fd) {
#ifdef _WIN32
    LeaveCriticalSection(&fd->lock);
#else
    pthread_mutex_unlock(&fd->lock);
#endif
}

/* Let go of one reference; the last frees the data */
static void fd_release(FutureData *fd) {
    if (CLAY_ATOMIC_DEC(&fd->refs) > 0) return;
    clay_release_val(fd->result);
    clay_release_val(fd->error);
    if (fd->block) clay_release(fd->block);
#ifdef _WIN32
    if (fd->thread_handle) CloseHandle(fd->thread_handle);
    DeleteCriticalSection(&fd->lock);
#else
    pthread_mutex_destroy(&fd->lock);
    pthread_cond_destroy(&fd->cond);
#endif
    free(fd);
}

/* The future object is freed (its plugin free_fn): a thread nobody joined is
 * detached, so it cleans up after itself when it ends */
static void future_data_free(void *data) {
    FutureData *fd = (FutureData *)data;
    if (!fd) return;
#ifndef _WIN32
    fd_lock(fd);
    int detach = !fd->joined;
    fd->joined = 1;
    fd_unlock(fd);
    if (detach) pthread_detach(fd->thread_id);
#endif
    fd_release(fd);
}

/* ---- Worker thread exit: free this thread's own runtime state ---- */
static void thread_exit_cleanup(void) {
    if (g_thread_vm_fini) g_thread_vm_fini();   /* its VM */
    clay_uw_thread_free();                      /* its unwind list */
    clay_gc_thread_exit();                      /* its held releases (to the collector) */
    clay_object_pool_drain();                   /* its pooled objects */
    ht_finished();                              /* its pooled hash tables */
}

/* ---- Worker thread entry ---- */
#ifdef _WIN32
static unsigned __stdcall thread_worker(void *arg) {
#else
static void *thread_worker(void *arg) {
#endif
    FutureData *fd = (FutureData *)arg;

    clay_stack_init();       /* this thread's own C stack */

    /* Each worker thread needs its own VM context */
    if (g_thread_vm_init) {
        g_thread_vm_init();
    }

    /* Run the block; an error it raises is kept for await to raise */
    ClayValue result = CLAY_NIL, error = CLAY_NIL;
    int failed = 0;
    ClayTryFrame tf;
    if (clay_try_push(&tf) == 0) {
        tf.thread_boundary = 1;
        result = clay_send_owned(CLAY_VAL(fd->block), "value", 0, NULL);
        clay_try_pop();
    } else {
        failed = 1;
        error = thread_error(clay_error_stack.current_error);
    }

    /* Store the outcome and signal completion */
    fd_lock(fd);
    fd->result = result;
    fd->error = error;
    fd->failed = failed;
    fd->done = 1;
#ifndef _WIN32
    pthread_cond_broadcast(&fd->cond);
#endif
    fd_unlock(fd);

    fd_release(fd);                              /* may free it: future already gone */
    thread_exit_cleanup();
    CLAY_ATOMIC_DEC(&clay_gc_threads_running);   /* done with Clay objects */

#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* ---- Thread methods ---- */

/* Thread spawn(block) → Future */
static ClayValue thread_spawn(ClayObject *self, int argc, ClayValue *argv) {
    (void)self;
    if (argc < 1 || !CLAY_IS_OBJ(argv[0]) || CLAY_IS_NIL(argv[0])) {
        clay_raise(CLAY_VAL(clay_error_new("Thread spawn requires a block", "TypeError")));
        return CLAY_NIL;
    }

    ClayObject *block = CLAY_OBJ(argv[0]);

    FutureData *fd = (FutureData *)calloc(1, sizeof(FutureData));
    if (!fd) { fprintf(stderr, "clay: out of memory\n"); exit(1); }
    clay_retain(block);
    fd->block = block;
    fd->result = CLAY_NIL;
    fd->error = CLAY_NIL;
    fd->refs = 2;            /* the future object and the worker */
#ifdef _WIN32
    InitializeCriticalSection(&fd->lock);
#else
    pthread_mutex_init(&fd->lock, NULL);
    pthread_cond_init(&fd->cond, NULL);
#endif

    /* Create Future as a plugin-like object with custom data */
    ClayObject *future = clay_clone(clay_Thread);
    future->type = CLAY_TYPE_PLUGIN;
    future->as.plugin.data = fd;
    future->as.plugin.free_fn = future_data_free;
    future->as.plugin.size = 0;
    future->as.plugin.owned = 0;

    /* Spawn the worker thread (no cycle collection while it runs) */
    CLAY_ATOMIC_INC(&clay_gc_threads_running);
#ifdef _WIN32
    fd->thread_handle = (HANDLE)_beginthreadex(NULL, 0, thread_worker, fd, 0, NULL);
    int started = fd->thread_handle != 0;
#else
    int started = pthread_create(&fd->thread_id, NULL, thread_worker, fd) == 0;
#endif
    if (!started) {
        CLAY_ATOMIC_DEC(&clay_gc_threads_running);
        fd->joined = 1;          /* nothing to join or detach */
        fd_release(fd);          /* the worker's reference */
        clay_release(future);    /* frees fd too */
        clay_raise(CLAY_VAL(clay_error_new("Thread spawn: failed to create a thread", "RuntimeError")));
        return CLAY_NIL;
    }

    return CLAY_VAL(future);
}

/* future await() → result; raises the error the thread's block raised */
static ClayValue thread_await(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->type != CLAY_TYPE_PLUGIN || !self->as.plugin.data) {
        clay_raise(CLAY_VAL(clay_error_new("await called on non-future", "TypeError")));
        return CLAY_NIL;
    }

    FutureData *fd = (FutureData *)self->as.plugin.data;

#ifdef _WIN32
    /* Wait for thread to finish (any number of times) */
    WaitForSingleObject(fd->thread_handle, INFINITE);
    fd_lock(fd);
#else
    /* every await waits; the first joins the thread to clean up its
     * resources (await may be called again, from any thread) */
    fd_lock(fd);
    while (!fd->done) {
        pthread_cond_wait(&fd->cond, &fd->lock);
    }
    int join = !fd->joined;
    fd->joined = 1;
#endif
    ClayValue out = fd->failed ? fd->error : fd->result;
    int failed = fd->failed;
    clay_retain_val(out);    /* the future keeps its own */
    fd_unlock(fd);
#ifndef _WIN32
    if (join) pthread_join(fd->thread_id, NULL);
#endif
    clay_gc_threads_done();

    if (failed) clay_raise(out);
    return out;
}

/* future done() → true/false */
static ClayValue thread_done(ClayObject *self, int argc, ClayValue *argv) {
    (void)argc; (void)argv;
    if (self->type != CLAY_TYPE_PLUGIN || !self->as.plugin.data) return CLAY_FALSE;
    FutureData *fd = (FutureData *)self->as.plugin.data;
    fd_lock(fd);
    int done = fd->done;
    fd_unlock(fd);
    return CLAY_BOOL(done);
}

static ClayValue thread_available(ClayObject *self, int argc, ClayValue *argv) {
    (void)self; (void)argc; (void)argv;
    return CLAY_TRUE;
}

void clay_thread_init(ClayObject *proto) {
    clay_set_method_n(proto, "spawn", thread_spawn, 1);
    clay_set_method_n(proto, "await", thread_await, 0);
    clay_set_method_n(proto, "done", thread_done, 0);
    clay_set_method_n(proto, "available", thread_available, 0);
}

/* ---- parallelMap: chunked worker ----
 * Each thread maps a contiguous range of the items. A block that raises ends
 * its range, and every thread skips the items after the earliest one that has
 * raised so far (`stop_at`), but still maps those before it: once every
 * thread is done, the error raised in the caller is the earliest item's, the
 * one a sequential map would raise.
 * A break or non-local return is raised there as it is: the caller is the
 * thread that started the map, so it ends the call (break gives nil) or the
 * method, as in the sequential map. */
typedef struct {
    ClayObject *block;    /* the mapper block (retained by clay_parallel_map) */
    ClayValue  *items;    /* the input elements (retained) */
    ClayValue  *results;  /* output elements (owned), nil where never mapped */
    long        stop_at;  /* atomic: the earliest item that raised (LONG_MAX: none) */
} PMapShared;

typedef struct {
    PMapShared *shared;
    size_t start;
    size_t end;
    int    failed;        /* the item at fail_index raised `error` (owned) */
    size_t fail_index;
    ClayValue error;
} PMapChunk;

static void pmap_run_chunk(PMapChunk *c) {
    PMapShared *sh = c->shared;
    volatile size_t i = c->start;   /* read after a longjmp */
    ClayTryFrame tf;
    if (clay_try_push(&tf) == 0) {
        tf.thread_boundary = 1;     /* (on the caller too: raised again below, the same) */
        for (; i < c->end; i++) {
            if ((long)i > CLAY_ATOMIC_LOAD(&sh->stop_at)) break;
            sh->results[i] = clay_send_owned(CLAY_VAL(sh->block), "value", 1, &sh->items[i]);
        }
        clay_try_pop();
    } else {
        c->failed = 1;
        c->fail_index = i;
        c->error = clay_error_stack.current_error;
        long cur = CLAY_ATOMIC_LOAD(&sh->stop_at);
        while ((long)i < cur) {                       /* stop_at = min(stop_at, i) */
            long seen = CLAY_ATOMIC_CAS(&sh->stop_at, cur, (long)i);
            if (seen == cur) break;
            cur = seen;
        }
    }
}

#ifdef _WIN32
static unsigned __stdcall pmap_chunk_worker(void *arg) {
#else
static void *pmap_chunk_worker(void *arg) {
#endif
    clay_stack_init();
    if (g_thread_vm_init) g_thread_vm_init();
    pmap_run_chunk((PMapChunk *)arg);
    thread_exit_cleanup();
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

ClayValue clay_parallel_map(ClayObject *arr, ClayObject *block) {
    size_t n = clay_array_size(arr);
    if (n == 0) return CLAY_VAL(clay_array_new());

    /* Cap thread count to avoid excessive OS thread creation.
     * Each thread processes a contiguous chunk of the array. */
    size_t max_threads = 8;  /* reasonable default for most machines */
#ifdef _WIN32
    {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        if (si.dwNumberOfProcessors > 1) max_threads = si.dwNumberOfProcessors;
    }
#else
    {
        long nproc = sysconf(_SC_NPROCESSORS_ONLN);
        if (nproc > 1) max_threads = (size_t)nproc;
    }
#endif
    size_t num_threads = n < max_threads ? n : max_threads;

    /* The items, retained: the block may change the array while it runs */
    PMapShared sh;
    sh.block = block;
    sh.items = (ClayValue *)calloc(n, sizeof(ClayValue));
    sh.results = (ClayValue *)calloc(n, sizeof(ClayValue));
    sh.stop_at = LONG_MAX;
    PMapChunk *chunks = (PMapChunk *)calloc(num_threads, sizeof(PMapChunk));
#ifdef _WIN32
    HANDLE *handles = (HANDLE *)calloc(num_threads, sizeof(HANDLE));
#else
    pthread_t *threads = (pthread_t *)calloc(num_threads, sizeof(pthread_t));
#endif
    char *running = (char *)calloc(num_threads, 1);
    if (!sh.items || !sh.results || !chunks || !running
#ifdef _WIN32
        || !handles
#else
        || !threads
#endif
        ) { fprintf(stderr, "clay: out of memory\n"); exit(1); }

    clay_retain(block);
    /* the elements as they are now (other threads may change the array:
     * under its lock, and no more than it has now) */
    clay_obj_lock(arr);
    if (arr->as.array.size < n) n = arr->as.array.size;
    for (size_t i = 0; i < n; i++) {
        sh.items[i] = arr->as.array.items[i];
        clay_retain_val(sh.items[i]);
    }
    clay_obj_unlock(arr);

    /* Assign work ranges to threads: each thread processes [start, end) */
    size_t items_per = n / num_threads;
    size_t extra = n % num_threads;
    size_t offset = 0;
    for (size_t t = 0; t < num_threads; t++) {
        chunks[t].shared = &sh;
        chunks[t].start = offset;
        chunks[t].end = offset + items_per + (t < extra ? 1 : 0);
        chunks[t].error = CLAY_NIL;
        offset = chunks[t].end;
    }

    /* Launch worker threads (no cycle collection while they run); a range
     * whose thread can't be created runs here, after the others start */
    CLAY_ATOMIC_INC(&clay_gc_threads_running);
    for (size_t t = 0; t < num_threads; t++) {
#ifdef _WIN32
        handles[t] = (HANDLE)_beginthreadex(NULL, 0, pmap_chunk_worker, &chunks[t], 0, NULL);
        running[t] = handles[t] != 0;
#else
        running[t] = pthread_create(&threads[t], NULL, pmap_chunk_worker, &chunks[t]) == 0;
#endif
    }
    for (size_t t = 0; t < num_threads; t++)
        if (!running[t]) pmap_run_chunk(&chunks[t]);

    /* Wait for all threads */
    for (size_t t = 0; t < num_threads; t++) {
        if (!running[t]) continue;
#ifdef _WIN32
        WaitForSingleObject(handles[t], INFINITE);
        CloseHandle(handles[t]);
#else
        pthread_join(threads[t], NULL);
#endif
    }
    CLAY_ATOMIC_DEC(&clay_gc_threads_running);
    clay_gc_threads_done();

    /* The earliest item that raised, if any */
    ClayValue error = CLAY_NIL;
    int failed = 0;
    size_t first = 0;
    for (size_t t = 0; t < num_threads; t++) {
        if (!chunks[t].failed) continue;
        if (!failed || chunks[t].fail_index < first) {
            clay_release_val(error);
            error = chunks[t].error;
            first = chunks[t].fail_index;
            failed = 1;
        } else {
            clay_release_val(chunks[t].error);
        }
    }

    ClayObject *result = failed ? NULL : clay_array_new();
    for (size_t i = 0; i < n; i++) {
        if (result) clay_array_append(result, sh.results[i]);
        clay_release_val(sh.results[i]);
        clay_release_val(sh.items[i]);
    }
    clay_release(block);
    free(sh.items);
    free(sh.results);
    free(chunks);
    free(running);
#ifdef _WIN32
    free(handles);
#else
    free(threads);
#endif

    if (failed) {
        clay_raise(clay_signal_from_thread(error));
        return CLAY_NIL;
    }
    return CLAY_VAL(result);
}

#else /* !CLAY_THREAD_SAFE */

/* Sequential fallback for parallelMap */
ClayValue clay_parallel_map(ClayObject *arr, ClayObject *block) {
    ClayObject *result = clay_array_new();
    clay_unwind_push(result);   /* released if the block raises or returns */
    for (size_t i = 0; i < arr->as.array.size; i++) {   /* (no threads: no lock) */
        ClayValue item = arr->as.array.items[i];
        ClayValue mapped = clay_send(block, "value", 1, &item);
        clay_array_append(result, mapped);
        clay_release_val(mapped);
    }
    clay_unwind_pop();
    return CLAY_VAL(result);
}

static ClayValue thread_not_available(ClayObject *self, int argc, ClayValue *argv) {
    (void)self; (void)argc; (void)argv;
    clay_raise(CLAY_VAL(clay_error_new(
        "Threads not available — rebuild with -DCLAY_THREAD_SAFE",
        "RuntimeError")));
    return CLAY_NIL;
}

static ClayValue thread_available_false(ClayObject *self, int argc, ClayValue *argv) {
    (void)self; (void)argc; (void)argv;
    return CLAY_FALSE;
}

void clay_thread_init(ClayObject *proto) {
    clay_set_method_n(proto, "spawn", thread_not_available, 1);
    clay_set_method_n(proto, "available", thread_available_false, 0);
}

#endif /* CLAY_THREAD_SAFE */
