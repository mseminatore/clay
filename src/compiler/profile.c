/*
 * profile.c -- the sampling profiler behind `clay --profile`
 *
 * A timer thread asks for a sample every millisecond (clay_trace_enabled = 2); the program's own
 * thread then records its call trace, just before the next call, return or
 * unwind changes it (CLAY_PROFILE_POINT in clay.h). The trace can't have
 * changed since the timer fired, so the sample is exact, and nothing is read
 * from another thread or in a signal handler. A long built-in or a loop that
 * makes no calls is sampled when it ends, for all the milliseconds it took.
 *
 * Only the thread that starts the profile is sampled. Time is elapsed time:
 * sleeping and waiting count.
 *
 * The output is folded stacks, a line per distinct stack, oldest call first:
 *   main.clay;Parser parse;each {main.clay:12};split 34
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif
#include "clay.h"
#include "profile.h"

#define DEEP_FRAMES 960            /* recorded past CLAY_MAX_TRACE_DEPTH */
#define NAME_MAX_LEN 200

typedef struct Stack {
    struct Stack *next;
    unsigned hash;
    long count;
    char text[1];
} Stack;

static Stack **g_table;            /* by hash; a power of two long */
static size_t g_buckets, g_stacks;
static long g_total;
static char *g_text;               /* the stack being written */
static size_t g_len, g_cap;
static FILE *g_out;
static char *g_path, *g_program;
static long long g_start;          /* ms */
static volatile sig_atomic_t g_signal;
static volatile int *g_ask;        /* the profiled thread's clay_trace_enabled... */
static ClayCallTrace *g_trace;     /* ...and call trace: gone when it ends, so only
                                    * used with the lock held, while g_out is open */
static ClayTraceFrame *g_deep;

static void tick(int *waited);
#define PATIENCE 100               /* ticks from Ctrl-C to ending a blocked program */

#ifdef _WIN32
/* (not a CRITICAL_SECTION: clay_profile_stop locks it in programs that were
 * never profiled, so it must be ready without a call to set it up) */
static SRWLOCK g_lock = SRWLOCK_INIT;
#define LOCK() AcquireSRWLockExclusive(&g_lock)
#define UNLOCK() ReleaseSRWLockExclusive(&g_lock)
/* (not GetTickCount64, which moves in steps of about 16 ms: a call shorter
 * than that would get none of its time, or its neighbours') */
static long long now_ms(void) {
    LARGE_INTEGER now, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return now.QuadPart / freq.QuadPart * 1000 + now.QuadPart % freq.QuadPart * 1000 / freq.QuadPart;
}
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static DWORD WINAPI ticker(LPVOID arg) {
    (void)arg;
    int waited = 0;
    /* Sleep(1) takes about 16 ms too, unless the whole program's timers are
     * made finer, which would change the program. This timer (Windows 10 1803
     * and later) is fine by itself. */
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER ms;
    ms.QuadPart = -10000;          /* from now, in units of 100 ns */
    for (;;) {
        if (!timer || !SetWaitableTimer(timer, &ms, 0, NULL, NULL, FALSE) ||
            WaitForSingleObject(timer, INFINITE) != WAIT_OBJECT_0) Sleep(1);
        tick(&waited);
    }
}
static int start_ticker(void) {
    HANDLE t = CreateThread(NULL, 0, ticker, NULL, 0, NULL);
    if (!t) return -1;
    CloseHandle(t);
    return 0;
}
#else
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK() pthread_mutex_lock(&g_lock)
#define UNLOCK() pthread_mutex_unlock(&g_lock)
static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void *ticker(void *arg) {
    (void)arg;
    struct timespec ms = { 0, 1000000 };
    int waited = 0;
    for (;;) { nanosleep(&ms, NULL); tick(&waited); }
    return NULL;
}
static int start_ticker(void) {
    /* signals are for the program's threads */
    sigset_t all, old;
    pthread_t t;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int rc = pthread_create(&t, NULL, ticker, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc == 0) pthread_detach(t);
    return rc;
}
#endif

static void *grow(void *p, size_t size) {
    p = realloc(p, size);
    if (!p) { fprintf(stderr, "clay: out of memory\n"); _Exit(1); }
    return p;
}

/* Add a frame's name: ; separates frames and a newline ends a stack, so
 * neither can be in one */
static void add_name(const char *name) {
    size_t n = strlen(name);
    if (g_len + n + 2 > g_cap) g_text = (char *)grow(g_text, g_cap = (g_len + n + 2) * 2);
    if (g_len > 0) g_text[g_len++] = ';';
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        g_text[g_len++] = c == ';' ? ':' : (c == '\n' || c == '\r') ? ' ' : c;
    }
    g_text[g_len] = '\0';
}

static void add_frame(const ClayTraceFrame *f) {
    char name[NAME_MAX_LEN];
    if (clay_vm_frame_name(f, name, sizeof(name))) add_name(name);
    else add_name(f->selector ? f->selector : "?");
}

static void count_stack(long ticks) {
    unsigned h = 2166136261u;
    for (size_t i = 0; i < g_len; i++) h = (h ^ (unsigned char)g_text[i]) * 16777619u;
    for (Stack *s = g_buckets ? g_table[h & (g_buckets - 1)] : NULL; s; s = s->next)
        if (s->hash == h && strcmp(s->text, g_text) == 0) { s->count += ticks; return; }
    if (g_stacks >= g_buckets) {
        size_t n = g_buckets ? g_buckets * 2 : 256;
        Stack **t = (Stack **)grow(NULL, n * sizeof(Stack *));
        memset(t, 0, n * sizeof(Stack *));
        for (size_t b = 0; b < g_buckets; b++)
            for (Stack *s = g_table[b], *next; s; s = next) {
                next = s->next;
                s->next = t[s->hash & (n - 1)];
                t[s->hash & (n - 1)] = s;
            }
        free(g_table);
        g_table = t;
        g_buckets = n;
    }
    Stack *s = (Stack *)grow(NULL, sizeof(Stack) + g_len);
    memcpy(s->text, g_text, g_len + 1);
    s->hash = h;
    s->count = ticks;
    s->next = g_table[h & (g_buckets - 1)];
    g_table[h & (g_buckets - 1)] = s;
    g_stacks++;
}

/* Record the call trace, for every whole millisecond not yet counted (so the
 * samples add up to the time the program ran, however late the timer was) */
static void record(void) {
    long ticks = (long)(now_ms() - g_start) - g_total;
    if (ticks <= 0) return;
    g_total += ticks;
    g_len = 0;
    add_name(g_program);
    for (int i = 0; i < g_trace->depth; i++) add_frame(&g_trace->frames[i]);
    int over = g_trace->overflow;
    for (int i = 0; i < over && i < DEEP_FRAMES; i++) add_frame(&g_deep[i]);
    if (over > DEEP_FRAMES) add_name("(deeper calls)");
    count_stack(ticks);
}

/* Write the profile, once */
static void finish(void) {
    if (!g_out) return;
    record();
    *g_ask = 1;
    for (size_t b = 0; b < g_buckets; b++)
        for (Stack *s = g_table[b]; s; s = s->next) fprintf(g_out, "%s %ld\n", s->text, s->count);
    int bad = ferror(g_out);
    bad |= fclose(g_out);
    g_out = NULL;
    if (bad) fprintf(stderr, "clay: cannot write the profile to '%s'\n", g_path);
    else fprintf(stderr, "clay: profile of %ld ms (%ld samples) in %s\n", g_total, g_total, g_path);
}

void clay_profile_stop(void) {
    LOCK();
    finish();
    UNLOCK();
}

/* End as the signal would have, had it not been caught */
static void die(int sig) {
    signal(sig, SIG_DFL);
#ifdef _WIN32
    raise(sig);
#else
    kill(getpid(), sig);     /* (the timer's thread has signals blocked) */
#endif
}

static void sample(void) {
    LOCK();
    clay_trace_enabled = 1;
    if (g_out) {
        if (g_signal) {
            finish();
            die(g_signal);
        } else record();
    }
    UNLOCK();
}

static void tick(int *waited) {
    LOCK();
    if (g_out) {
        *g_ask = 2;
        /* Interrupted, and still no call or return: the program is waiting
         * (sleep, accept, a read) or in a loop that makes none. Its call trace
         * can't change without passing sample, which waits for the lock, so
         * read it from here. */
        if (g_signal && ++*waited == PATIENCE) {
            finish();
            die(g_signal);
        }
    }
    UNLOCK();
}

/* Ctrl-C (a server's usual end) still writes the profile, at the next call or
 * return; a second one ends the program at once */
static void on_signal(int sig) {
    signal(sig, SIG_DFL);
    g_signal = sig;
}

static void catch_signal(int sig) {
#ifdef _WIN32
    signal(sig, on_signal);
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);
#endif
}

int clay_profile_start(const char *path, const char *program) {
    g_out = fopen(path, "w");
    if (!g_out) {
        fprintf(stderr, "clay: cannot write '%s'\n", path);
        return 1;
    }
    for (const char *p = program; *p; p++)
        if (*p == '/' || *p == '\\') program = p + 1;
    g_path = (char *)grow(NULL, strlen(path) + 1);
    strcpy(g_path, path);
    g_program = (char *)grow(NULL, strlen(program) + 1);
    strcpy(g_program, program);
    g_deep = clay_trace_deep = (ClayTraceFrame *)grow(NULL, DEEP_FRAMES * sizeof(ClayTraceFrame));
    clay_trace_deep_cap = DEEP_FRAMES;
    clay_profile_hook = sample;
    g_trace = &clay_call_trace;
    g_ask = &clay_trace_enabled;
    g_start = now_ms();
    if (start_ticker() != 0) {
        fprintf(stderr, "clay: cannot start the profiler's timer\n");
        return 1;
    }
    catch_signal(SIGINT);
    catch_signal(SIGTERM);
    atexit(clay_profile_stop);           /* (System exit) */
    return 0;
}
