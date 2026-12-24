/*
 * vm_bridge.c - Runtime side of the Clay bytecode VM
 *
 * Wraps Clay runtime objects in CLAYVM_VAL_OBJECT values and implements every
 * Clay-specific operation (send, clone, blocks, methods, try/catch, ...) as a
 * VM native function. Bytecode comes from the C bytecode compiler
 * (src/compiler/bc_compiler.c) or, through the VM prototype at the end of
 * this file, from Clay programs (the self-hosted compiler in selfhost/).
 */
#include "vm_bridge.h"
#include "clay.h"
#include "range.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifdef _MSC_VER
#define strdup _strdup
#endif

/* --- Global state for trampoline access --- */

static CLAY_THREAD_LOCAL BcCompiler *g_bc = NULL;  /* current compiler (for trampoline) */
static CLAY_THREAD_LOCAL clayvm_vm_t *g_vm = NULL; /* current VM (for trampoline) */
static CLAY_THREAD_LOCAL ClayObject *g_super_proto = NULL; /* defining prototype for super dispatch */
static CLAY_THREAD_LOCAL ClayObject *g_method_self = NULL; /* cached self for fast method access */

/* The self of the method or block the VM is running now, or NULL at top level
 * (the debugger shows its slots and resolves bare names against them) */
ClayObject *clay_vm_method_self(void) { return g_method_self; }

/* What the debugger needs to know about each VM frame (one is pushed for each running
 * method or block body; the main code has none): the chunk, its self, and where the
 * code that called it resumes. Indexed like g_vm->frames, and swapped with them by
 * fibers. Written at every push; only entries below frame_count are meaningful. */
typedef struct {
    BcChunk    *chunk;
    ClayObject *self;
    size_t      caller_ip;
} VmFrameInfo;

static CLAY_THREAD_LOCAL VmFrameInfo *g_frame_info = NULL;
static CLAY_THREAD_LOCAL int g_frame_info_cap = 0;

/* VM note_location hook: method and block bodies run in the threaded
 * dispatch loop, which doesn't set the source line per instruction, so this
 * sets clay_source_line and clay_source_file from the running body's line map
 * where errors and stack traces start (CALL_NATIVE, the arithmetic
 * fallback). The body is the top frame's chunk; the main code (no frame) is
 * handled by native_send_fn. */
static void vm_note_location(clayvm_vm_t *vm);
static void vm_run_body(BcChunk *chunk);

static void vm_frame_info_set(int idx, BcChunk *chunk, ClayObject *self, size_t caller_ip) {
    if (idx >= g_frame_info_cap) {
        int cap = g_frame_info_cap ? g_frame_info_cap * 2 : 64;
        while (cap <= idx) cap *= 2;
        VmFrameInfo *grown = (VmFrameInfo *)realloc(g_frame_info, (size_t)cap * sizeof(VmFrameInfo));
        if (!grown) return;
        g_frame_info = grown;
        g_frame_info_cap = cap;
    }
    g_frame_info[idx].chunk = chunk;
    g_frame_info[idx].self = self;
    g_frame_info[idx].caller_ip = caller_ip;
}

int clay_vm_frame_info(int idx, BcChunk **chunk, ClayObject **self, size_t *caller_ip) {
    if (idx < 0 || idx >= g_frame_info_cap) return 0;
    *chunk = g_frame_info[idx].chunk;
    *self = g_frame_info[idx].self;
    *caller_ip = g_frame_info[idx].caller_ip;
    return 1;
}

/* Forward declarations for retain/release helpers */
static void vm_retain_val(clayvm_value_t v);
static void vm_release_val(clayvm_value_t v);

/* Dispatch table from vm.c for direct chunk execution */
extern int (*clayvm_dispatch_table[])(clayvm_vm_t *vm);

/* --- Block trampoline ---
 * When a block's value() method is called, this trampoline:
 * 1. Reads chunk_id from self->as.block.env[0]
 * 2. Stores block params as temporary globals
 * 3. Runs the bytecode chunk on the VM
 * 4. Restores old global values
 * 5. Returns the result
 */
static ClayValue bc_block_trampoline(ClayObject *self, int argc, ClayValue *argv) {
    if (!g_bc || !g_vm) return CLAY_NIL;
    CLAY_STACK_CHECK();      /* every Clay call that recurses comes through here */

    /* Read chunk_id from env[0] */
    int chunk_id = (int)clay_to_int(self->as.block.env[0]);
    if (chunk_id < 0 || chunk_id >= g_bc->chunk_count) return CLAY_NIL;

    BcChunk *chunk = g_bc->chunks[chunk_id];
    clay_trace_enter_code(CLAY_FRAME_BLOCK, chunk);

    /* 'self' in the block: the receiver when it is invoked as a slot-method,
     * else the self of the method that made it (lexical, as in compiled
     * code), not the self of whoever runs it. Restored when the block ends. */
    ClayObject *slot_method_self = clay_slot_method_self;
    ClayObject *saved_method_self = g_method_self;
    if (slot_method_self) {
        clay_slot_method_self = NULL;
        g_method_self = slot_method_self;
    } else {
        g_method_self = self->as.block.outer_self;
    }

    /* Save VM state for re-entrant execution */
    const uint8_t *saved_code = g_vm->code;
    size_t saved_code_len = g_vm->code_len;
    size_t saved_ip = g_vm->ip;
    size_t saved_sp = g_vm->sp;
    int saved_running = g_vm->running;
    int saved_frame_count = g_vm->frame_count;

    /* Set up the chunk's code — keep sp where it is to avoid clobbering
     * the caller's stack.  Push a call frame with base_sp = current sp
     * so GET_LOCAL/SET_LOCAL address our locals correctly. */
    g_vm->code = chunk->code;
    g_vm->code_len = chunk->len;
    g_vm->ip = 0;
    g_vm->running = 1;

    size_t base = g_vm->sp;   /* locals start here */

    if (g_vm->frame_count >= g_vm->frame_capacity) {
        g_vm->frame_capacity *= 2;
        g_vm->frames = (clayvm_frame_t *)realloc(g_vm->frames,
            (size_t)g_vm->frame_capacity * sizeof(clayvm_frame_t));
    }
    g_vm->frames[g_vm->frame_count].return_ip = 0;
    g_vm->frames[g_vm->frame_count].base_sp = (int)base;
    g_vm->frames[g_vm->frame_count].func_index = 0;
    vm_frame_info_set(g_vm->frame_count, chunk, g_method_self, saved_ip);
    g_vm->frame_count++;

    /* Push params as stack locals (slots 0, 1, ...).
     * Params are borrowed from argv — retain for stack ownership. */
    for (int i = 0; i < chunk->param_count && i < BC_MAX_PARAMS; i++) {
        ClayValue val = (i < argc) ? argv[i] : CLAY_NIL;
        clayvm_value_t vm_val = clay_to_vm(val);
        vm_retain_val(vm_val);
        clayvm_vm_push(g_vm, vm_val);
    }

    /* Push captured values as additional locals (slots param_count, param_count+1, ...).
     * Captures are borrowed from block env — retain for stack ownership. */
    int capture_count = chunk->capture_count;
    for (int i = 0; i < capture_count; i++) {
        ClayValue cv = (1 + i < self->as.block.env_size) ?
                        self->as.block.env[1 + i] : CLAY_NIL;
        clayvm_value_t vm_val;
        if (self->as.block.env_are_cells && CLAY_IS_PTR(cv) && !CLAY_IS_NIL(cv)) {
            vm_val = CLAYVM_CELL((void*)(uintptr_t)cv);
        } else {
            vm_val = clay_to_vm(cv);
        }
        vm_retain_val(vm_val);
        clayvm_vm_push(g_vm, vm_val);
    }

    /* Reserve stack space for block-created locals beyond params and captures */
    int reserved = chunk->param_count + capture_count;
    for (int i = reserved; i < chunk->local_count; i++) {
        clayvm_vm_push(g_vm, CLAYVM_NIL_VAL);
    }

    /* Run the dispatch loop manually (can't use vm_run — it resets sp).
     * Wrap in clay_try_push so that exceptions (break/continue/errors)
     * raised from nested calls still get VM state restored before the
     * longjmp propagates to the caller's try handler. */
    ClayValue raised_err = CLAY_NIL;
    int had_exception = 0;
    int continued = 0;
    int break_id = 0;      /* re-raise as the break that ends this block's call */

    ClayTryFrame _tf;
    if (clay_try_push(&_tf) == 0) {
        vm_run_body(chunk);
        clay_try_pop();
    } else {
        /* Exception caught — save it, restore VM state, then re-raise */
        raised_err = clay_error_stack.current_error;
        had_exception = 1;
        /* In a block passed to a message, a continue (raised here, or in a
         * try block, say) ends this run of it, with nil; a plain break
         * becomes the one that ends the call it was passed to */
        if (chunk->loop_owner && clay_take_signal(raised_err, CLAY_SIGNAL_CONTINUE)) {
            had_exception = 0;
            continued = 1;
        } else if (self->as.block.break_id && clay_take_signal(raised_err, CLAY_SIGNAL_BREAK)) {
            break_id = (int)self->as.block.break_id;
        }
    }

    /* Write back captured values from locals to env (by-reference semantics) */
    for (int i = 0; i < capture_count; i++) {
        size_t slot = base + (size_t)chunk->param_count + (size_t)i;
        if (g_vm->sp > 0 && slot < (size_t)g_vm->sp && (1 + i) < self->as.block.env_size) {
            /* (only a changed one: threads running the block in parallelMap
             * share its env, and its captures are almost always unchanged) */
            ClayValue nv = vm_to_clay(g_vm->stack[slot]);
            if (self->as.block.env[1 + i] != nv) self->as.block.env[1 + i] = nv;
        }
    }

    /* Get return value (last value on stack) */
    ClayValue retval = CLAY_NIL;
    clayvm_value_t retval_vm = CLAYVM_NIL_VAL;
    if (!had_exception && !continued && g_vm->sp > (int)base) {
        retval_vm = g_vm->stack[g_vm->sp - 1];
        retval = vm_to_clay(retval_vm);
        vm_retain_val(retval_vm); /* keep retval alive through cleanup */
    }

    /* Release all stack slots in this frame (params, captures, locals, temps).
     * Every slot owns a reference (retained on push/SET_LOCAL). */
    for (size_t i = base; i < (size_t)g_vm->sp; i++) {
        vm_release_val(g_vm->stack[i]);
    }

    /* Restore full VM state */
    g_vm->code = saved_code;
    g_vm->code_len = saved_code_len;
    g_vm->ip = saved_ip;
    g_vm->sp = (int)saved_sp;
    g_vm->running = saved_running;
    g_vm->frame_count = saved_frame_count;

    /* Restore the caller's 'self' */
    g_method_self = saved_method_self;

    /* Re-raise after VM state is safely restored */
    if (break_id) clay_raise_break(break_id);
    if (had_exception) {
        clay_raise(raised_err);
        return CLAY_NIL; /* unreachable */
    }

    return retval;
}

/* --- Fiber (coroutine) support ---
 * Fibers themselves (C-stack switching, yield from any depth) live in
 * src/runtime/fiber.c. The VM additionally gives each fiber its own VM stack
 * and frame array, swapped in and out through these hooks, so a fiber's
 * bytecode never interferes with the caller's VM data.
 */

typedef struct {
    /* Fiber's own VM stack and frames (swapped into g_vm while it runs) */
    clayvm_value_t *vm_stack;
    int vm_stack_capacity;
    clayvm_frame_t *vm_frames;
    int vm_frame_capacity;

    /* Fiber's saved VM execution state (for resume after yield) */
    int vm_sp;
    int vm_frame_count;
    const uint8_t *vm_code;
    size_t vm_code_len;
    size_t vm_ip;
    int vm_exception_count;

    /* Caller's VM state, saved by enter and restored by leave */
    clayvm_value_t *caller_stack;
    int caller_stack_cap;
    int caller_sp;
    clayvm_frame_t *caller_frames;
    int caller_frame_cap;
    int caller_fc;
    const uint8_t *caller_code;
    size_t caller_code_len;
    size_t caller_ip;
    int caller_running;
    int caller_exc;

    /* the debugger's per-frame info (VmFrameInfo), swapped with the frames */
    VmFrameInfo *info;
    int info_cap;
    VmFrameInfo *caller_info;
    int caller_info_cap;
} VmFiberState;

static void *vm_fiber_create(void) {
    VmFiberState *st = (VmFiberState *)calloc(1, sizeof(VmFiberState));
    st->vm_stack_capacity = 4096;
    st->vm_stack = (clayvm_value_t *)calloc((size_t)st->vm_stack_capacity, sizeof(clayvm_value_t));
    st->vm_frame_capacity = 64;
    st->vm_frames = (clayvm_frame_t *)calloc((size_t)st->vm_frame_capacity, sizeof(clayvm_frame_t));
    return st;
}

static void vm_fiber_enter(void *state, int first) {
    VmFiberState *st = (VmFiberState *)state;
    if (!g_vm || !st) return;
    /* Save caller's full VM state */
    st->caller_stack     = g_vm->stack;
    st->caller_stack_cap = g_vm->stack_capacity;
    st->caller_sp        = g_vm->sp;
    st->caller_frames    = g_vm->frames;
    st->caller_frame_cap = g_vm->frame_capacity;
    st->caller_fc        = g_vm->frame_count;
    st->caller_code      = g_vm->code;
    st->caller_code_len  = g_vm->code_len;
    st->caller_ip        = g_vm->ip;
    st->caller_running   = g_vm->running;
    st->caller_exc       = g_vm->exception_count;
    st->caller_info      = g_frame_info;
    st->caller_info_cap  = g_frame_info_cap;
    g_frame_info         = st->info;
    g_frame_info_cap     = st->info_cap;

    /* Swap in the fiber's VM stack and frames */
    g_vm->stack          = st->vm_stack;
    g_vm->stack_capacity = st->vm_stack_capacity;
    g_vm->frames         = st->vm_frames;
    g_vm->frame_capacity = st->vm_frame_capacity;
    if (first) {
        /* First resume: fresh state — the block trampoline sets up code/ip */
        g_vm->sp              = 0;
        g_vm->frame_count     = 0;
        g_vm->running         = 1;
        g_vm->exception_count = 0;
    } else {
        g_vm->sp              = st->vm_sp;
        g_vm->frame_count     = st->vm_frame_count;
        g_vm->code            = st->vm_code;
        g_vm->code_len        = st->vm_code_len;
        g_vm->ip              = st->vm_ip;
        g_vm->running         = 1;
        g_vm->exception_count = st->vm_exception_count;
    }
}

static void vm_fiber_leave(void *state, int done) {
    VmFiberState *st = (VmFiberState *)state;
    if (!g_vm || !st) return;
    /* Save the fiber's VM state (stack/frames may have been reallocated) */
    st->vm_stack           = g_vm->stack;
    st->vm_stack_capacity  = g_vm->stack_capacity;
    st->vm_sp              = g_vm->sp;
    st->vm_frames          = g_vm->frames;
    st->vm_frame_capacity  = g_vm->frame_capacity;
    st->vm_frame_count     = g_vm->frame_count;
    st->vm_code            = g_vm->code;
    st->vm_code_len        = g_vm->code_len;
    st->vm_ip              = g_vm->ip;
    st->vm_exception_count = g_vm->exception_count;
    st->info     = g_frame_info;   /* may have grown */
    st->info_cap = g_frame_info_cap;
    g_frame_info     = st->caller_info;
    g_frame_info_cap = st->caller_info_cap;
    if (done) {
        free(st->vm_stack);  st->vm_stack = NULL;
        free(st->vm_frames); st->vm_frames = NULL;
        free(st->info);      st->info = NULL; st->info_cap = 0;
    }
    /* Restore the caller's VM state */
    g_vm->stack           = st->caller_stack;
    g_vm->stack_capacity  = st->caller_stack_cap;
    g_vm->sp              = st->caller_sp;
    g_vm->frames          = st->caller_frames;
    g_vm->frame_capacity  = st->caller_frame_cap;
    g_vm->frame_count     = st->caller_fc;
    g_vm->code            = st->caller_code;
    g_vm->code_len        = st->caller_code_len;
    g_vm->ip              = st->caller_ip;
    g_vm->running         = st->caller_running;
    g_vm->exception_count = st->caller_exc;
}

static void vm_fiber_destroy(void *state) {
    VmFiberState *st = (VmFiberState *)state;
    if (!st) return;
    free(st->vm_stack);
    free(st->vm_frames);
    free(st->info);
    free(st);
}

/* --- Try-frame hooks: VM state restored when an error unwinds to a frame ---
 * Any C code that catches an error (try/catch, loops catching break/continue,
 * method non-local return) resumes with the VM exactly as it was when the try
 * frame was pushed — not with whatever chunk the error was raised from. */
/* Return id handed from bc_method_dispatch to the method prologue (see
 * native_method_return_id_fn) */
static CLAY_THREAD_LOCAL ClayValue g_pending_return_id = 0;

typedef struct {
    clayvm_vm_t *vm;
    clayvm_value_t *stack;
    const uint8_t *code;
    size_t code_len;
    size_t ip;
    int sp;
    int running;
    int frame_count;
    int exception_count;
    ClayObject *method_self;
    ClayObject *super_proto;
} VmTryState;

typedef char vm_try_state_fits[(sizeof(VmTryState) <= CLAY_TRY_ENGINE_STATE_SIZE) ? 1 : -1];

static void vm_try_save(void *buf) {
    VmTryState *st = (VmTryState *)buf;
    st->vm = g_vm;
    st->method_self = g_method_self;
    st->super_proto = g_super_proto;
    if (!g_vm) return;
    st->stack = g_vm->stack;
    st->code = g_vm->code;
    st->code_len = g_vm->code_len;
    st->ip = g_vm->ip;
    st->sp = g_vm->sp;
    st->running = g_vm->running;
    st->frame_count = g_vm->frame_count;
    st->exception_count = g_vm->exception_count;
}

static void vm_try_restore(void *buf) {
    VmTryState *st = (VmTryState *)buf;
    g_method_self = st->method_self;
    g_super_proto = st->super_proto;
    if (!st->vm || st->vm != g_vm) return;
    g_vm->code = st->code;
    g_vm->code_len = st->code_len;
    g_vm->ip = st->ip;
    /* Values the unwound code left on the stack above the frame's mark are
     * abandoned: release them. (Each VM call in between already released its
     * own frame before re-raising; a fiber switch swaps stacks, so only on
     * the same stack.) */
    if (g_vm->stack == st->stack) {
        while (g_vm->sp > st->sp) vm_release_val(g_vm->stack[--g_vm->sp]);
    }
    g_vm->sp = st->sp;
    g_vm->running = st->running;
    g_vm->frame_count = st->frame_count;
    g_vm->exception_count = st->exception_count;
}

static const ClayTryHooks bc_try_hooks = { vm_try_save, vm_try_restore };

static const ClayFiberHooks bc_fiber_hooks = {
    vm_fiber_create, vm_fiber_enter, vm_fiber_leave, vm_fiber_destroy
};

/* --- Method dispatch via context ---
 * Instead of generating unique trampoline functions per method, we use a
 * single dispatch function. The per-method data (chunk_id, param_count,
 * defining_obj) is stored as a heap-allocated MethodSlot passed via the
 * ClayMethod context pointer (set by dispatch.c before calling).
 */

typedef struct {
    int chunk_id;
    int param_count;
    ClayObject *defining_obj; /* prototype where this method was defined */
    char *name;               /* selector, for error messages */
} MethodSlot;

/* Dynamic array of method slots (heap-allocated, grows as needed) */
static MethodSlot **g_method_slots = NULL;
static int g_method_slot_count = 0;
static int g_method_slot_capacity = 0;

static int alloc_method_slot(void) {
    if (g_method_slot_count >= g_method_slot_capacity) {
        int new_cap = g_method_slot_capacity == 0 ? 64 : g_method_slot_capacity * 2;
        g_method_slots = (MethodSlot **)realloc(g_method_slots, sizeof(MethodSlot *) * (size_t)new_cap);
        g_method_slot_capacity = new_cap;
    }
    MethodSlot *ms = (MethodSlot *)malloc(sizeof(MethodSlot));
    ms->chunk_id = -1;
    ms->param_count = 0;
    ms->defining_obj = NULL;
    ms->name = NULL;
    g_method_slots[g_method_slot_count] = ms;
    return g_method_slot_count++;
}

int bc_method_slot_new(int chunk_id, int param_count, const char *name) {
    int idx = alloc_method_slot();
    g_method_slots[idx]->chunk_id = chunk_id;
    g_method_slots[idx]->param_count = param_count;
    g_method_slots[idx]->name = name ? strdup(name) : NULL;
    return idx;
}

int bc_method_slot_count(void) { return g_method_slot_count; }

const char *bc_method_slot_info(int idx, int *chunk_id, int *param_count) {
    MethodSlot *ms = g_method_slots[idx];
    *chunk_id = ms->chunk_id;
    *param_count = ms->param_count;
    return ms->name;
}

int clay_vm_frame_name(const ClayTraceFrame *f, char *buf, size_t cap) {
    if (!f->code) return 0;
    const char *sel = f->selector ? f->selector : "?";
    const BcChunk *chunk;
    if (f->kind == CLAY_FRAME_METHOD) {
        const MethodSlot *ms = (const MethodSlot *)f->code;
        const char *proto = ms->defining_obj ? clay_type_name(ms->defining_obj) : "Object";
        /* an object with no name of its own is told by where the method is */
        if (strcmp(proto, "Object") != 0 || ms->defining_obj == clay_Object || !g_bc ||
            ms->chunk_id < 0 || ms->chunk_id >= g_bc->chunk_count) {
            snprintf(buf, cap, "%s %s", proto, sel);
            return 1;
        }
        chunk = g_bc->chunks[ms->chunk_id];
    } else {
        chunk = (const BcChunk *)f->code;
    }
    const char *file = chunk->file ? chunk->file : clay_source_file ? clay_source_file : "?";
    for (const char *p = file; *p; p++)
        if (*p == '/' || *p == '\\') file = p + 1;
    snprintf(buf, cap, f->kind == CLAY_FRAME_METHOD ? "%s (%s:%d)" : "%s {%s:%d}", sel, file,
             chunk->line_map && chunk->len > 0 ? chunk->line_map[0] : 0);
    return 1;
}

/* Single dispatch function for all BC-compiled methods.
 * Reads the MethodSlot from clay_method_context (set by dispatch.c). */
static ClayValue bc_method_dispatch(ClayObject *self, int argc, ClayValue *argv) {
    MethodSlot *ms = (MethodSlot *)clay_method_context;
    if (!g_bc || !g_vm || !ms) return CLAY_NIL;
    if (ms->chunk_id < 0 || ms->chunk_id >= g_bc->chunk_count) return CLAY_NIL;

    BcChunk *chunk = g_bc->chunks[ms->chunk_id];

    CLAY_STACK_CHECK();      /* before any VM state changes: runaway recursion raises */
    clay_trace_enter_code(CLAY_FRAME_METHOD, ms);

    /* Too many arguments for a method written in Clay (before any VM state
     * changes, so raising leaves the VM consistent). Fewer is fine: missing
     * parameters are nil or take their defaults. */
    if (argc > ms->param_count)
        clay_raise_arity(ms->name ? ms->name : "method", ms->param_count, argc);

    /* Non-local return: catch the ReturnSignal a block raises for this
     * activation. The try frame is pushed before any VM state changes, so the
     * try hooks restore the caller's VM state, self and super on the way out. */
    ClayTryFrame nl_frame;
    ClayValue nl_id = CLAY_NIL;
    if (chunk->has_block_return) {
        nl_id = clay_return_id_next();
        if (clay_try_push(&nl_frame) != 0) {
            ClayValue err = clay_error_stack.current_error;
            ClayValue value;
            if (clay_return_matches(err, nl_id, &value))
                return clay_return_value(value, CLAY_VAL(self), argc, argv);
            clay_raise(err);
        }
        nl_frame.return_id = nl_id;
        g_pending_return_id = nl_id;
    }

    /* Save and set super prototype context */
    ClayObject *saved_super_proto = g_super_proto;
    g_super_proto = ms->defining_obj;

    /* Save and set self via fast-access global */
    ClayObject *saved_method_self = g_method_self;
    g_method_self = self;

    /* Save full VM state */
    const uint8_t *saved_code = g_vm->code;
    size_t saved_code_len = g_vm->code_len;
    size_t saved_ip = g_vm->ip;
    size_t saved_sp = g_vm->sp;
    int saved_running = g_vm->running;
    int saved_frame_count = g_vm->frame_count;

    /* Set up chunk's code — keep sp to avoid clobbering caller's stack */
    g_vm->code = chunk->code;
    g_vm->code_len = chunk->len;
    g_vm->ip = 0;
    g_vm->running = 1;

    size_t base = g_vm->sp;

    if (g_vm->frame_count >= g_vm->frame_capacity) {
        g_vm->frame_capacity *= 2;
        g_vm->frames = (clayvm_frame_t *)realloc(g_vm->frames,
            (size_t)g_vm->frame_capacity * sizeof(clayvm_frame_t));
    }
    g_vm->frames[g_vm->frame_count].return_ip = 0;
    g_vm->frames[g_vm->frame_count].base_sp = (int)base;
    g_vm->frames[g_vm->frame_count].func_index = 0;
    vm_frame_info_set(g_vm->frame_count, chunk, g_method_self, saved_ip);
    g_vm->frame_count++;

    /* Push params as stack locals (slots 0, 1, ...).
     * Params are borrowed from argv — retain for stack ownership. */
    for (int i = 0; i < chunk->param_count && i < BC_MAX_PARAMS; i++) {
        ClayValue val = (i < argc) ? argv[i] : CLAY_NIL;
        clayvm_value_t vm_val = clay_to_vm(val);
        vm_retain_val(vm_val);
        clayvm_vm_push(g_vm, vm_val);
    }

    /* Reserve stack space for method-created locals beyond params */
    for (int i = chunk->param_count; i < chunk->local_count; i++) {
        clayvm_vm_push(g_vm, CLAYVM_NIL_VAL);
    }

    /* Run the body */
    vm_run_body(chunk);

    /* Get return value */
    ClayValue retval = CLAY_NIL;
    if (g_vm->sp > (int)base) {
        clayvm_value_t retval_vm = g_vm->stack[g_vm->sp - 1];
        retval = vm_to_clay(retval_vm);
        vm_retain_val(retval_vm); /* keep retval alive through cleanup */
    }

    /* Release all stack slots in this frame */
    for (size_t i = base; i < (size_t)g_vm->sp; i++) {
        vm_release_val(g_vm->stack[i]);
    }

    /* Restore full VM state */
    g_vm->code = saved_code;
    g_vm->code_len = saved_code_len;
    g_vm->ip = saved_ip;
    g_vm->sp = (int)saved_sp;
    g_vm->running = saved_running;
    g_vm->frame_count = saved_frame_count;

    /* Restore self */
    g_method_self = saved_method_self;

    /* Restore super prototype context */
    g_super_proto = saved_super_proto;

    if (chunk->has_block_return) clay_try_pop();
    /* Like every method: a result that is self or an argument is borrowed */
    return clay_return_value(retval, CLAY_VAL(self), argc, argv);
}

/* --- Conversion helpers --- */

ClayValue vm_to_clay(clayvm_value_t v) {
    switch (v.type) {
        case CLAYVM_VAL_INT64:  return clay_int((intptr_t)v.as.i64);
        case CLAYVM_VAL_BOOL:   return v.as.boolean ? CLAY_TRUE : CLAY_FALSE;
        case CLAYVM_VAL_NIL:    return CLAY_NIL;
        case CLAYVM_VAL_OBJECT: return CLAY_VAL(v.as.obj);
        case CLAYVM_VAL_CELL:   return CLAY_VAL(v.as.obj);
        case CLAYVM_VAL_DOUBLE: return clay_float_tag((float)v.as.f64);
        default: break;
    }
    return CLAY_NIL;
}

clayvm_value_t clay_to_vm(ClayValue cv) {
    if (CLAY_IS_NIL(cv))   return CLAYVM_NIL_VAL;
    if (CLAY_IS_INT(cv))   return CLAYVM_INT64(clay_to_int(cv));
    if (CLAY_IS_TAGGED_FLOAT(cv)) return CLAYVM_DOUBLE((double)clay_float_untag(cv));
    if (cv == CLAY_TRUE)   return CLAYVM_BOOL(1);
    if (cv == CLAY_FALSE)  return CLAYVM_BOOL(0);
    return CLAYVM_OBJ((void*)(uintptr_t)cv);
}

/* --- Native bridge functions --- */

/* VM retain/release callbacks for stack ownership semantics */
static void vm_retain_cb(clayvm_value_t v) {
    if (v.type == CLAYVM_VAL_OBJECT && v.as.obj) {
        clay_retain((ClayObject *)v.as.obj);
    } else if (v.type == CLAYVM_VAL_CELL && v.as.obj) {
        clay_cell_retain((ClayCell *)v.as.obj);
    }
}

static void vm_release_cb(clayvm_value_t v) {
    if (v.type == CLAYVM_VAL_OBJECT && v.as.obj) {
        clay_release((ClayObject *)v.as.obj);
    } else if (v.type == CLAYVM_VAL_CELL && v.as.obj) {
        clay_cell_release((ClayCell *)v.as.obj);
    }
}

/* Gated helpers — no-op when retain/release not wired */
static void vm_retain_val(clayvm_value_t v) {
    if (g_vm && g_vm->retain_fn) g_vm->retain_fn(v);
}

static void vm_release_val(clayvm_value_t v) {
    if (g_vm && g_vm->release_fn) g_vm->release_fn(v);
}

/* Release a ClayValue if it's a heap object (not tagged int/float/nil/bool) */
static void release_clay_val(ClayValue v) {
    if (CLAY_IS_PTR(v) && !CLAY_IS_NIL(v) &&
        v != CLAY_TRUE && v != CLAY_FALSE) {
        clay_release(CLAY_OBJ(v));
    }
}

/* Map VM opcode to Clay operator string */
static const char *opcode_to_selector(int opcode) {
    switch (opcode) {
        case CLAYVM_OP_ADD: return "+";
        case CLAYVM_OP_SUB: return "-";
        case CLAYVM_OP_MUL: return "*";
        case CLAYVM_OP_DIV: return "/";
        case CLAYVM_OP_MOD: return "%";
        case CLAYVM_OP_EQ:  return "==";
        case CLAYVM_OP_NEQ: return "!=";
        case CLAYVM_OP_LT:  return "<";
        case CLAYVM_OP_GT:  return ">";
        case CLAYVM_OP_LTE: return "<=";
        case CLAYVM_OP_GTE: return ">=";
        default: return "+";
    }
}

/* Fallback for binary ops on non-numeric types (e.g., string + string), and
 * NEGATE on a non-number.
 * Converts VM values to Clay values, dispatches via clay_send_val. */
static void vm_note_location(clayvm_vm_t *vm) {
    int fc = vm->frame_count;
    if (fc <= 0 || fc > g_frame_info_cap || !g_frame_info || vm->ip == 0) return;
    BcChunk *chunk = g_frame_info[fc - 1].chunk;
    if (!chunk || vm->code != chunk->code) return;
    size_t at = vm->ip - 1;        /* the instruction running (its last byte) */
    if (chunk->line_map && at < chunk->len) {
        clay_source_line = chunk->line_map[at];
        if (chunk->file) clay_source_file = chunk->file;
    }
}

/* Run the body set up in g_vm until it ends: the threaded loop, or with a
 * debugger attached (step callback) one instruction at a time, setting the
 * source line before each as stepping needs. Unoptimized builds (Debug,
 * ASan) always step: there the threaded loop's frame is kilobytes (every
 * opcode's locals get their own slots), which would cut the recursion depth
 * that fits in the stack by more than half. */
static void vm_run_body(BcChunk *chunk) {
#if defined(__OPTIMIZE__)
    if (!g_vm->step_callback) {
        if (chunk->line_map && chunk->len > 0) {
            clay_source_line = chunk->line_map[0];
            if (chunk->file) clay_source_file = chunk->file;
        }
        clayvm_vm_resume(g_vm);
        return;
    }
#endif
    while (g_vm->running && g_vm->ip < g_vm->code_len) {
        if (chunk->line_map && g_vm->ip < chunk->len) {
            clay_source_line = chunk->line_map[g_vm->ip];
            if (chunk->file) clay_source_file = chunk->file;
        }
        uint8_t opcode = g_vm->code[g_vm->ip++];
        if (opcode >= CLAYVM_OP_COUNT) { g_vm->running = 0; break; }
        if (g_vm->step_callback) g_vm->step_callback(g_vm, g_vm->ip - 1);
        int rc = clayvm_dispatch_table[opcode](g_vm);
        if (rc != 0) break;
    }
}

static void arith_fallback_fn(clayvm_vm_t *vm, clayvm_value_t a,
                               clayvm_value_t b, int opcode) {
    vm_note_location(vm);
    /* Update source line for error messages (main code; bodies above) */
    if (g_bc && vm->code == g_bc->code && vm->ip < (size_t)g_bc->len) {
        clay_source_line = g_bc->line_map[vm->ip];
        const char *f = bc_file_at(g_bc, vm->ip);
        if (f) clay_source_file = f;
    }
    ClayValue receiver = vm_to_clay(a);
    ClayValue arg = vm_to_clay(b);
    /* NEGATE (-x) sends negated, with no argument */
    ClayValue result = opcode == CLAYVM_OP_NEGATE
        ? clay_send_val(receiver, "negated", 0, NULL)
        : clay_send_val(receiver, opcode_to_selector(opcode), 1, &arg);

    /* Alias check: if result is same as an operand, retain before releasing */
    int aliased = 0;
    if (CLAY_IS_PTR(result) && !CLAY_IS_NIL(result) &&
        result != CLAY_TRUE && result != CLAY_FALSE) {
        if (result == receiver || result == arg) aliased = 1;
        if (aliased) clay_retain(CLAY_OBJ(result));
    }

    /* Release consumed operands (they were popped from stack by the caller) */
    vm_release_val(a);
    vm_release_val(b);

    clayvm_vm_push(vm, clay_to_vm(result));
}

/* --- Per-callsite inline cache --- */
#define IC_TABLE_SIZE 4096   /* 2^12: the index is the top 12 bits of a hash */
#define IC_TABLE_MASK (IC_TABLE_SIZE - 1)

typedef struct {
    size_t      callsite_ip;  /* the send's address in its chunk's code */
    HashTable  *methods_key;
    const char *selector;
    ClayMethod *method;
    long        epoch;       /* clay_dispatch_epoch when filled, -1 if the selector
                              * was shadowed then (see cached_lookup_method) */
} InlineCacheEntry;

static CLAY_THREAD_LOCAL InlineCacheEntry g_ic_table[IC_TABLE_SIZE];

/* Separate IC table for slot reads — avoids evicting method IC entries */
typedef struct {
    size_t      callsite_ip;
    HashTable  *methods_key;
    const char *selector;
    long        epoch;       /* as in InlineCacheEntry */
} SlotICEntry;

static CLAY_THREAD_LOCAL SlotICEntry g_slot_ic[IC_TABLE_SIZE];


/* native_send(receiver, selector_str, arg1, arg2, ...) */
/* Whether `at` and `size` sent to this Array may skip dispatch: it is a
 * plain Array (no methods of its own, Array its prototype), and Array's at
 * and size are still the built-in ones, with no slot of those names
 * anywhere (checked again whenever methods or slots change the dispatch
 * epoch) */
static int vm_array_fast(ClayObject *a) {
    /* (per thread: the two go together) */
    static CLAY_THREAD_LOCAL long epoch = -2;
    static CLAY_THREAD_LOCAL int ok = 0;
    if (a->type != CLAY_TYPE_ARRAY || a->methods || a->parent != clay_Array) return 0;
    long now = CLAY_ATOMIC_LOAD_ACQUIRE(&clay_dispatch_epoch);
    if (epoch != now) {
        /* (the epoch read first: a change while checking is seen next time) */
        ClayMethod *at = clay_cached_lookup(clay_Array, "at");
        ClayMethod *size = clay_cached_lookup(clay_Array, "size");
        ok = at && at->func == clay_builtin_array_at && size && size->func == clay_builtin_array_size &&
             !clay_selector_shadowed("at") && !clay_selector_shadowed("size");
        epoch = now;
    }
    return ok;
}

static int native_send_fn(clayvm_vm_t *vm, int argc) {
    if (argc < 2) { clayvm_vm_push(vm, CLAYVM_NIL_VAL); return 0; }

    /* Update source line for error messages (only for main code, not chunks) */
    if (g_bc && vm->code == g_bc->code && vm->ip < (size_t)g_bc->len) {
        clay_source_line = g_bc->line_map[vm->ip];
        const char *f = bc_file_at(g_bc, vm->ip);
        if (f) clay_source_file = f;
    }

    /* The operands stay in the stack array after popping; during the call
     * sp is raised over them again so an error unwinding past this send
     * releases them (vm_try_restore), and lowered afterwards. */
    int send_top = vm->sp, send_bottom = vm->sp - argc;

    /* Pop args in reverse: first popped = last arg */
    int msg_argc = argc - 2;
    ClayValue stack_args[8];
    ClayValue *args = NULL;
    if (msg_argc > 0) {
        args = (msg_argc <= 8) ? stack_args :
               (ClayValue *)malloc(sizeof(ClayValue) * (size_t)msg_argc);
        for (int i = msg_argc - 1; i >= 0; i--)
            args[i] = vm_to_clay(clayvm_vm_pop(vm));
    }

    clayvm_value_t sel_val = clayvm_vm_pop(vm);
    clayvm_value_t recv_val = clayvm_vm_pop(vm);

    ClayValue receiver = vm_to_clay(recv_val);
    const char *selector = clay_string_data((ClayObject *)sel_val.as.obj);
    ClayValue result;

    /* Fast-path: an Array's at(int) and size, what Array's own methods give
     * (an int index can't raise), without dispatch */
    if (selector[0] && CLAY_IS_PTR(receiver) && !CLAY_IS_NIL(receiver) &&
        ((msg_argc == 1 && selector[0] == 'a' && selector[1] == 't' && selector[2] == '\0' &&
          CLAY_IS_INT(args[0])) ||
         (msg_argc == 0 && selector[0] == 's' && strcmp(selector, "size") == 0)) &&
        vm_array_fast(CLAY_OBJ(receiver))) {
        ClayObject *arr = CLAY_OBJ(receiver);
        if (msg_argc == 0) {
            result = clay_int((intptr_t)clay_array_size(arr));
        } else {
            intptr_t idx = clay_to_int(args[0]);
            /* (retained under the array's lock: other threads may change it) */
            result = idx < 0 ? CLAY_NIL : clay_array_at_owned(arr, (size_t)idx);
        }
        goto send_done;
    }

    /* Fast-path: tagged number arithmetic — avoids wrapper clone entirely.
     * Guard: receiver is tagged number, 1 arg that's also tagged, short selector. */
    if ((CLAY_IS_INT(receiver) || CLAY_IS_TAGGED_FLOAT(receiver)) &&
        msg_argc == 1 && (CLAY_IS_INT(args[0]) || CLAY_IS_TAGGED_FLOAT(args[0])) &&
        selector[0] != '\0' && selector[1] <= '=') {
        ClayValue arg = args[0];
        char c0 = selector[0], c1 = selector[1];
        int both_int = CLAY_IS_INT(receiver) && CLAY_IS_INT(arg);
        ClayValue fast_result = CLAY_NIL;
        int handled = 0;
        if (both_int) {
            intptr_t a = clay_to_int(receiver), b = clay_to_int(arg);
            if      (c0 == '+' && c1 == '\0') { fast_result = clay_int(a + b); handled = 1; }
            else if (c0 == '-' && c1 == '\0') { fast_result = clay_int(a - b); handled = 1; }
            else if (c0 == '*' && c1 == '\0') { fast_result = clay_int(clay_int_mul(a, b)); handled = 1; }
            else if (c0 == '/' && c1 == '\0' && b != 0) { fast_result = clay_int(a / b); handled = 1; }
            else if (c0 == '%' && c1 == '\0' && b != 0) { fast_result = clay_int(a % b); handled = 1; }
            else if (c0 == '<' && c1 == '\0') { fast_result = CLAY_BOOL(a < b); handled = 1; }
            else if (c0 == '>' && c1 == '\0') { fast_result = CLAY_BOOL(a > b); handled = 1; }
            else if (c0 == '<' && c1 == '=')  { fast_result = CLAY_BOOL(a <= b); handled = 1; }
            else if (c0 == '>' && c1 == '=')  { fast_result = CLAY_BOOL(a >= b); handled = 1; }
            else if (c0 == '=' && c1 == '=')  { fast_result = CLAY_BOOL(a == b); handled = 1; }
            else if (c0 == '!' && c1 == '=')  { fast_result = CLAY_BOOL(a != b); handled = 1; }
        }
        if (!handled) {
            float fa = CLAY_IS_TAGGED_FLOAT(receiver) ? clay_float_untag(receiver) : (float)clay_to_int(receiver);
            float fb = CLAY_IS_TAGGED_FLOAT(arg) ? clay_float_untag(arg) : (float)clay_to_int(arg);
            if      (c0 == '+' && c1 == '\0') { fast_result = clay_float_tag(fa + fb); handled = 1; }
            else if (c0 == '-' && c1 == '\0') { fast_result = clay_float_tag(fa - fb); handled = 1; }
            else if (c0 == '*' && c1 == '\0') { fast_result = clay_float_tag(fa * fb); handled = 1; }
            else if (c0 == '/' && c1 == '\0') { fast_result = clay_float_tag(fa / fb); handled = 1; }  /* IEEE: x/0.0 → inf */
            else if (c0 == '<' && c1 == '\0') { fast_result = CLAY_BOOL(fa < fb); handled = 1; }
            else if (c0 == '>' && c1 == '\0') { fast_result = CLAY_BOOL(fa > fb); handled = 1; }
            else if (c0 == '<' && c1 == '=')  { fast_result = CLAY_BOOL(fa <= fb); handled = 1; }
            else if (c0 == '>' && c1 == '=')  { fast_result = CLAY_BOOL(fa >= fb); handled = 1; }
            else if (c0 == '=' && c1 == '=')  { fast_result = CLAY_BOOL(fa == fb); handled = 1; }
            else if (c0 == '!' && c1 == '=')  { fast_result = CLAY_BOOL(fa != fb); handled = 1; }
        }
        if (handled) {
            vm_release_val(sel_val);
            if (args && args != stack_args) free(args);
            clayvm_vm_push(vm, clay_to_vm(fast_result));
            return 0;
        }
    }

    /* Fast-path: unary number operations (0-arg sends on tagged numbers) */
    if ((CLAY_IS_INT(receiver) || CLAY_IS_TAGGED_FLOAT(receiver)) && msg_argc == 0) {
        ClayValue fast_result = CLAY_NIL;
        int handled = 0;
        if (strcmp(selector, "negated") == 0) {
            if (CLAY_IS_INT(receiver)) fast_result = clay_int(-clay_to_int(receiver));
            else fast_result = clay_float_tag(-clay_float_untag(receiver));
            handled = 1;
        } else if (strcmp(selector, "abs") == 0) {
            if (CLAY_IS_INT(receiver)) {
                intptr_t v = clay_to_int(receiver);
                fast_result = clay_int(v < 0 ? -v : v);
            } else {
                float v = clay_float_untag(receiver);
                fast_result = clay_float_tag(v < 0.0f ? -v : v);
            }
            handled = 1;
        } else if (strcmp(selector, "toFloat") == 0) {
            if (CLAY_IS_INT(receiver)) fast_result = clay_float_tag((float)clay_to_int(receiver));
            else fast_result = receiver;
            handled = 1;
        } else if (strcmp(selector, "toInt") == 0) {
            if (CLAY_IS_TAGGED_FLOAT(receiver)) fast_result = clay_int(clay_float_to_int(clay_float_untag(receiver)));
            else fast_result = receiver;
            handled = 1;
        }
        if (handled) {
            vm_release_val(sel_val);
            if (args && args != stack_args) free(args);
            clayvm_vm_push(vm, clay_to_vm(fast_result));
            return 0;
        }
    }

    /* Fast-path: Vec3 operations — inline vec3 arithmetic without full dispatch */
    if (CLAY_IS_PTR(receiver) && !CLAY_IS_NIL(receiver) &&
        receiver != CLAY_TRUE && receiver != CLAY_FALSE) {
        ClayObject *rv = CLAY_OBJ(receiver);
        if (rv->type == CLAY_TYPE_VEC3) {
            ClayValue fast_result = CLAY_NIL;
            int handled = 0;
            char c0 = selector[0], c1 = selector[1];

            if (msg_argc == 1) {
                ClayValue arg = args[0];
                /* Vec3 + Vec3, Vec3 - Vec3 */
                if (CLAY_IS_PTR(arg) && !CLAY_IS_NIL(arg) &&
                    arg != CLAY_TRUE && arg != CLAY_FALSE &&
                    CLAY_OBJ(arg)->type == CLAY_TYPE_VEC3) {
                    ClayObject *av = CLAY_OBJ(arg);
                    if (c0 == '+' && c1 == '\0') {
                        fast_result = CLAY_VAL(clay_vec3_new(
                            rv->as.vec3.x + av->as.vec3.x,
                            rv->as.vec3.y + av->as.vec3.y,
                            rv->as.vec3.z + av->as.vec3.z));
                        handled = 1;
                    } else if (c0 == '-' && c1 == '\0') {
                        fast_result = CLAY_VAL(clay_vec3_new(
                            rv->as.vec3.x - av->as.vec3.x,
                            rv->as.vec3.y - av->as.vec3.y,
                            rv->as.vec3.z - av->as.vec3.z));
                        handled = 1;
                    } else if (c0 == 'd' && strcmp(selector, "dot") == 0) {
                        fast_result = clay_float_tag(
                            rv->as.vec3.x * av->as.vec3.x +
                            rv->as.vec3.y * av->as.vec3.y +
                            rv->as.vec3.z * av->as.vec3.z);
                        handled = 1;
                    } else if (c0 == 'c' && strcmp(selector, "cross") == 0) {
                        fast_result = CLAY_VAL(clay_vec3_new(
                            rv->as.vec3.y * av->as.vec3.z - rv->as.vec3.z * av->as.vec3.y,
                            rv->as.vec3.z * av->as.vec3.x - rv->as.vec3.x * av->as.vec3.z,
                            rv->as.vec3.x * av->as.vec3.y - rv->as.vec3.y * av->as.vec3.x));
                        handled = 1;
                    } else if (c0 == 'm' && strcmp(selector, "mul") == 0) {
                        fast_result = CLAY_VAL(clay_vec3_new(
                            rv->as.vec3.x * av->as.vec3.x,
                            rv->as.vec3.y * av->as.vec3.y,
                            rv->as.vec3.z * av->as.vec3.z));
                        handled = 1;
                    } else if (c0 == 'r' && strcmp(selector, "reflect") == 0) {
                        float d = rv->as.vec3.x * av->as.vec3.x +
                                  rv->as.vec3.y * av->as.vec3.y +
                                  rv->as.vec3.z * av->as.vec3.z;
                        float t = 2.0f * d;
                        fast_result = CLAY_VAL(clay_vec3_new(
                            rv->as.vec3.x - av->as.vec3.x * t,
                            rv->as.vec3.y - av->as.vec3.y * t,
                            rv->as.vec3.z - av->as.vec3.z * t));
                        handled = 1;
                    }
                }
                /* Vec3 * scalar, Vec3 / scalar */
                if (!handled && (CLAY_IS_INT(arg) || CLAY_IS_TAGGED_FLOAT(arg))) {
                    float s = CLAY_IS_TAGGED_FLOAT(arg) ? clay_float_untag(arg) : (float)clay_to_int(arg);
                    if (c0 == '*' && c1 == '\0') {
                        fast_result = CLAY_VAL(clay_vec3_new(
                            rv->as.vec3.x * s, rv->as.vec3.y * s, rv->as.vec3.z * s));
                        handled = 1;
                    } else if (c0 == '/' && c1 == '\0' && s != 0.0f) {
                        float inv = 1.0f / s;
                        fast_result = CLAY_VAL(clay_vec3_new(
                            rv->as.vec3.x * inv, rv->as.vec3.y * inv, rv->as.vec3.z * inv));
                        handled = 1;
                    }
                }
            } else if (msg_argc == 0) {
                /* Unary Vec3 operations */
                if (c0 == 'x' && c1 == '\0') {
                    fast_result = clay_float_tag(rv->as.vec3.x); handled = 1;
                } else if (c0 == 'y' && c1 == '\0') {
                    fast_result = clay_float_tag(rv->as.vec3.y); handled = 1;
                } else if (c0 == 'z' && c1 == '\0') {
                    fast_result = clay_float_tag(rv->as.vec3.z); handled = 1;
                } else if (c0 == 'l' && strcmp(selector, "length") == 0) {
                    float x = rv->as.vec3.x, y = rv->as.vec3.y, z = rv->as.vec3.z;
                    fast_result = clay_float_tag(sqrtf(x*x + y*y + z*z));
                    handled = 1;
                } else if (c0 == 'l' && strcmp(selector, "lengthSquared") == 0) {
                    float x = rv->as.vec3.x, y = rv->as.vec3.y, z = rv->as.vec3.z;
                    fast_result = clay_float_tag(x*x + y*y + z*z);
                    handled = 1;
                } else if (c0 == 'n' && strcmp(selector, "normalize") == 0) {
                    float x = rv->as.vec3.x, y = rv->as.vec3.y, z = rv->as.vec3.z;
                    float len = sqrtf(x*x + y*y + z*z);
                    if (len > 0.0f) {
                        float inv = 1.0f / len;
                        fast_result = CLAY_VAL(clay_vec3_new(x*inv, y*inv, z*inv));
                    } else {
                        fast_result = CLAY_VAL(clay_vec3_new(0, 0, 0));
                    }
                    handled = 1;
                } else if (c0 == 'n' && strcmp(selector, "negated") == 0) {
                    fast_result = CLAY_VAL(clay_vec3_new(-rv->as.vec3.x, -rv->as.vec3.y, -rv->as.vec3.z));
                    handled = 1;
                } else if (c0 == 'n' && strcmp(selector, "nearZero") == 0) {
                    float s = 0.00001f;
                    fast_result = CLAY_BOOL(fabsf(rv->as.vec3.x) < s &&
                                            fabsf(rv->as.vec3.y) < s &&
                                            fabsf(rv->as.vec3.z) < s);
                    handled = 1;
                }
            }
            if (handled) {
                vm_release_val(sel_val);
                release_clay_val(receiver);
                for (int i = 0; i < msg_argc; i++)
                    release_clay_val(args[i]);
                if (args && args != stack_args) free(args);
                clayvm_vm_push(vm, clay_to_vm(fast_result));
                return 0;
            }
        }
    }

    /* Determine receiver object for IC keying */
    ClayObject *target_obj = NULL;
    HashTable *target_methods = NULL;

    if (CLAY_IS_INT(receiver) || CLAY_IS_TAGGED_FLOAT(receiver)) {
        target_obj = clay_Number;
        target_methods = clay_Number->methods;
    } else if (!CLAY_IS_NIL(receiver)) {
        target_obj = CLAY_OBJ(receiver);
        /* Keyed by the nearest methods table (clay_methods_key): instances
         * without methods of their own share their prototype's entries. It
         * used to stop at the parent, and two receivers with no table there
         * (both NULL) matched each other's entries: the wrong method ran. */
        target_methods = clay_methods_key(target_obj);
    }
    if (!target_methods) target_obj = NULL;   /* (not cacheable: full dispatch) */

    vm->sp = send_top;

    /* Per-callsite inline cache check */
    /* Keyed by the call site's address: an offset alone repeats in every
     * chunk, and sites at the same offset kept evicting each other */
    size_t site_ip = (size_t)(uintptr_t)(vm->code + vm->ip);
    unsigned int ic_idx = (unsigned int)(((uint64_t)site_ip * 0x9E3779B97F4A7C15ull) >> 52) & IC_TABLE_MASK;
    InlineCacheEntry *ic = &g_ic_table[ic_idx];
    int ic_handled = 0;

    if (target_obj &&
        ic->callsite_ip == site_ip &&
        ic->methods_key == target_methods &&
        ic->selector == selector &&
        ic->epoch == CLAY_ATOMIC_LOAD_ACQUIRE(&clay_dispatch_epoch)) {
        /* Method IC hit — invoke directly, skip dispatch (but keep the call in
         * stack traces, as clay_send_val does) */
        clay_trace_push(clay_source_file, clay_source_line, selector);
        if (CLAY_IS_INT(receiver) || CLAY_IS_TAGGED_FLOAT(receiver)) {
            ClayObject *wrapper = clay_clone(clay_Number);
            clay_set_slot(wrapper, "_value", receiver);
            clay_unwind_push(wrapper);
            result = clay_invoke(ic->method, wrapper, msg_argc, args);
            clay_unwind_pop();
            if (result == CLAY_VAL(wrapper)) {
                clay_release(wrapper);
                result = receiver;
            } else {
                clay_release(wrapper);
            }
        } else {
            result = clay_invoke(ic->method, target_obj, msg_argc, args);
        }
        clay_trace_pop();
        ic_handled = 1;
    }

    /* Slot-read IC check (separate table, only for 0-arg sends on objects) */
    if (!ic_handled && msg_argc == 0 && target_obj &&
        !CLAY_IS_INT(receiver) && !CLAY_IS_TAGGED_FLOAT(receiver)) {
        SlotICEntry *sic = &g_slot_ic[ic_idx];
        if (sic->callsite_ip == site_ip &&
            sic->methods_key == target_methods &&
            sic->selector == selector &&
            sic->epoch == CLAY_ATOMIC_LOAD_ACQUIRE(&clay_dispatch_epoch)) {
            /* (retained as it is read: another thread may store into the slot) */
            ClayValue slot_val = clay_get_slot_owned(target_obj, selector);
            if (!CLAY_IS_NIL(slot_val) && CLAY_IS_PTR(slot_val) &&
                slot_val != CLAY_TRUE && slot_val != CLAY_FALSE) {
                ClayObject *slot_obj = CLAY_OBJ(slot_val);
                if (slot_obj->type == CLAY_TYPE_BLOCK && slot_obj->as.block.func) {
                    /* Block slot — needs invocation, fall through to full dispatch */
                    clay_release(slot_obj);
                } else {
                    /* (owned; the object itself is borrowed, as a method's
                     * result: the alias check below retains it) */
                    result = clay_return_value(slot_val, receiver, 0, NULL);
                    ic_handled = 1;
                }
            } else {
                result = slot_val;
                ic_handled = 1;
            }
        }
    }

    if (!ic_handled) {
        /* IC miss — full dispatch */
        result = clay_send_val(receiver, selector, msg_argc, args);
        /* Update method IC or slot IC */
        if (target_obj) {
            long epoch = CLAY_ATOMIC_LOAD_ACQUIRE(&clay_dispatch_epoch);
            if (clay_selector_shadowed(selector)) epoch = -1;
            ClayMethod *m = clay_cached_lookup(target_obj, selector);
            if (m) {
                ic->callsite_ip = site_ip;
                ic->methods_key = target_methods;
                ic->selector = selector;
                ic->method = m;
                ic->epoch = epoch;
            } else if (msg_argc == 0 &&
                       !CLAY_IS_INT(receiver) && !CLAY_IS_TAGGED_FLOAT(receiver) &&
                       !CLAY_IS_NIL(receiver) && clay_has_slot(target_obj, selector)) {
                SlotICEntry *sic = &g_slot_ic[ic_idx];
                sic->callsite_ip = site_ip;
                sic->methods_key = target_methods;
                sic->selector = selector;
                sic->epoch = epoch;
            }
        }
    }

send_done:
    vm->sp = send_bottom;

    /* Alias check: if result is same as an input, retain before releasing */
    int aliased = 0;
    if (CLAY_IS_PTR(result) && !CLAY_IS_NIL(result) &&
        result != CLAY_TRUE && result != CLAY_FALSE) {
        if (result == receiver) aliased = 1;
        for (int i = 0; i < msg_argc && !aliased; i++) {
            if (result == args[i]) aliased = 1;
        }
        if (aliased) clay_retain(CLAY_OBJ(result));
    }

    /* Release consumed values */
    vm_release_val(recv_val);
    vm_release_val(sel_val);
    for (int i = 0; i < msg_argc; i++)
        release_clay_val(args[i]);

    if (args && args != stack_args) free(args);
    clayvm_vm_push(vm, clay_to_vm(result));
    return 0;
}

/* native_super_send(receiver, selector_str, arg1, arg2, ...) */
static int native_super_send_fn(clayvm_vm_t *vm, int argc) {
    if (argc < 2) { clayvm_vm_push(vm, CLAYVM_NIL_VAL); return 0; }

    int msg_argc = argc - 2;
    ClayValue stack_args[8];
    ClayValue *args = NULL;
    if (msg_argc > 0) {
        args = (msg_argc <= 8) ? stack_args :
               (ClayValue *)malloc(sizeof(ClayValue) * (size_t)msg_argc);
        for (int i = msg_argc - 1; i >= 0; i--)
            args[i] = vm_to_clay(clayvm_vm_pop(vm));
    }

    clayvm_value_t sel_val = clayvm_vm_pop(vm);
    clayvm_value_t recv_val = clayvm_vm_pop(vm);

    ClayValue receiver = vm_to_clay(recv_val);
    const char *selector = clay_string_data((ClayObject *)sel_val.as.obj);

    ClayValue result = clay_send_super(receiver, g_super_proto, selector, msg_argc, args);

    /* Alias check */
    int aliased = 0;
    if (CLAY_IS_PTR(result) && !CLAY_IS_NIL(result) &&
        result != CLAY_TRUE && result != CLAY_FALSE) {
        if (result == receiver) aliased = 1;
        for (int i = 0; i < msg_argc && !aliased; i++) {
            if (result == args[i]) aliased = 1;
        }
        if (aliased) clay_retain(CLAY_OBJ(result));
    }

    /* Release consumed values */
    vm_release_val(recv_val);
    vm_release_val(sel_val);
    for (int i = 0; i < msg_argc; i++)
        release_clay_val(args[i]);

    if (args && args != stack_args) free(args);

    clayvm_vm_push(vm, clay_to_vm(result));
    return 0;
}

/* native_clone(proto) -> cloned object */
static int native_clone_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t proto_val = clayvm_vm_pop(vm);
    ClayValue proto = vm_to_clay(proto_val);
    ClayObject *obj = clay_clone(CLAY_OBJ(proto));
    vm_release_val(proto_val);
    clayvm_vm_push(vm, CLAYVM_OBJ(obj));
    return 0;
}

/* native_set_slot(obj, name_str, value) */
static int native_set_slot_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t val_vm = clayvm_vm_pop(vm);
    clayvm_value_t name_val = clayvm_vm_pop(vm);
    clayvm_value_t obj_val = clayvm_vm_pop(vm);
    ClayValue val = vm_to_clay(val_vm);
    ClayValue obj = vm_to_clay(obj_val);
    const char *name = clay_string_data((ClayObject *)name_val.as.obj);
    clay_set_slot(CLAY_OBJ(obj), name, val);
    vm_release_val(name_val);
    vm_release_val(obj_val);
    clayvm_vm_push(vm, val_vm); /* return assigned value — transfer pop's ownership */
    return 0;
}

/* native_println(value) */
static int native_println_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t val = clayvm_vm_pop(vm);
    ClayValue cv = vm_to_clay(val);
    char buf[256];
    if (CLAY_IS_INT(cv)) {
        snprintf(buf, sizeof(buf), "%lld\n", (long long)clay_to_int(cv));
    } else if (CLAY_IS_TAGGED_FLOAT(cv)) {
        clay_format_float(clay_float_untag(cv), buf, sizeof(buf) - 1);
        strcat(buf, "\n");
    } else if (CLAY_IS_NIL(cv)) {
        snprintf(buf, sizeof(buf), "nil\n");
    } else if (cv == CLAY_TRUE) {
        snprintf(buf, sizeof(buf), "true\n");
    } else if (cv == CLAY_FALSE) {
        snprintf(buf, sizeof(buf), "false\n");
    } else {
        ClayValue sv = clay_send_owned(cv, "toString", 0, NULL);
        snprintf(buf, sizeof(buf), "%s\n", clay_string_data(CLAY_OBJ(sv)));
        clay_release(CLAY_OBJ(sv));
    }
    vm_release_val(val);
    if (clay_output_fn) {
        clay_output_fn(buf);
    } else {
        fputs(buf, stdout);
    }
    clayvm_vm_push(vm, CLAYVM_NIL_VAL);
    return 0;
}

/* A new block remembers the self of the method making it (retained), so it
 * keeps that self wherever it runs. A block made at top level has none. */
static void bc_block_keep_self(ClayObject *block) {
    block->as.block.outer_self = g_method_self;
    if (g_method_self) clay_retain(g_method_self);
}

/* native_make_block(chunk_id, param_count, capture0, ..., captureN, capture_count) */
static int native_make_block_fn(clayvm_vm_t *vm, int argc) {
    /* Pop capture_count (last arg) */
    clayvm_value_t cc_val = clayvm_vm_pop(vm);
    int capture_count = (int)cc_val.as.i64;

    /* Pop captured values in reverse order */
    clayvm_value_t captured[BC_MAX_CAPTURES];
    if (capture_count > BC_MAX_CAPTURES) capture_count = BC_MAX_CAPTURES;  /* compiler rejects more */
    for (int i = capture_count - 1; i >= 0; i--) {
        captured[i] = clayvm_vm_pop(vm);
    }

    /* Pop param_count and chunk_id */
    clayvm_value_t pc_val = clayvm_vm_pop(vm);
    clayvm_value_t id_val = clayvm_vm_pop(vm);
    int chunk_id = (int)id_val.as.i64;

    (void)pc_val;
    (void)argc;

    if (capture_count > 0) {
        /* Captures are cells — bypass clay_block_new's retain (which uses
         * clay_retain and can't handle ClayCell pointers). Set up env manually. */
        ClayObject *block = clay_block_new(bc_block_trampoline, NULL, 0);
        int env_size = 1 + capture_count;
        block->as.block.env = (ClayValue *)malloc(sizeof(ClayValue) * (size_t)env_size);
        block->as.block.env_size = env_size;
        block->as.block.env[0] = clay_int(chunk_id);
        for (int i = 0; i < capture_count; i++) {
            block->as.block.env[1 + i] = vm_to_clay(captured[i]);
            ClayValue cv = block->as.block.env[1 + i];
            if (CLAY_IS_PTR(cv) && !CLAY_IS_NIL(cv) &&
                cv != CLAY_TRUE && cv != CLAY_FALSE) {
                clay_cell_retain((ClayCell *)CLAY_OBJ(cv));
            }
        }
        block->as.block.env_are_cells = 1;
        /* Release popped captured values (env took its own ref via cell_retain) */
        for (int i = 0; i < capture_count; i++)
            vm_release_val(captured[i]);
        bc_block_keep_self(block);
        clayvm_vm_push(vm, CLAYVM_OBJ(block));
    } else {
        /* No captures — use standard clay_block_new path.
         * clay_block_new copies the env array, so we free ours after. */
        ClayValue env_chunk = clay_int(chunk_id);
        ClayObject *block = clay_block_new(bc_block_trampoline, &env_chunk, 1);
        bc_block_keep_self(block);
        clayvm_vm_push(vm, CLAYVM_OBJ(block));
    }
    return 0;
}

/* native_cell_new(value) — create a ClayCell wrapping value */
static int native_cell_new_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t val_vm = clayvm_vm_pop(vm);
    ClayValue val = vm_to_clay(val_vm);
    ClayCell *cell = clay_cell_new(val);
    vm_release_val(val_vm);
    clayvm_vm_push(vm, CLAYVM_CELL(cell));
    return 0;
}

/* native_cell_get(cell) — read value from cell */
static int native_cell_get_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t cv = clayvm_vm_pop(vm);
    if (cv.type != CLAYVM_VAL_CELL || cv.as.obj == NULL) {
        fprintf(stderr, "cell_get: expected cell object, got type %d\n", cv.type);
        clayvm_vm_push(vm, CLAYVM_NIL_VAL);
        return 0;
    }
    /* (retained for the stack, under the cell's lock: threads may set it) */
    clayvm_value_t result = clay_to_vm(clay_cell_get((ClayCell *)cv.as.obj));
    vm_release_val(cv);
    clayvm_vm_push(vm, result);
    return 0;
}

/* native_cell_set(cell, value) — write value to cell, return value */
static int native_cell_set_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t new_vm = clayvm_vm_pop(vm);
    clayvm_value_t cell_vm = clayvm_vm_pop(vm);
    ClayValue new_val = vm_to_clay(new_vm);
    clay_cell_set((ClayCell *)cell_vm.as.obj, new_val);   /* retains it, releases the old */
    vm_release_val(cell_vm); /* release cell (CELL type) */
    clayvm_vm_push(vm, new_vm); /* transfer pop's ownership */
    return 0;
}

/* native_is_truthy(val) — push 1 or 0 (for JUMP_IF_FALSE) */
static int native_is_truthy_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t v = clayvm_vm_pop(vm);
    ClayValue cv = vm_to_clay(v);
    clayvm_vm_push(vm, CLAYVM_INT64(CLAY_IS_TRUTHY(cv) ? 1 : 0));
    vm_release_val(v);
    return 0;
}

/* native_to_bool(val) — push CLAY_TRUE or CLAY_FALSE */
static int native_to_bool_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t v = clayvm_vm_pop(vm);
    ClayValue cv = vm_to_clay(v);
    clayvm_vm_push(vm, clay_to_vm(CLAY_IS_TRUTHY(cv) ? CLAY_TRUE : CLAY_FALSE));
    vm_release_val(v);
    return 0;
}

/* native_is_nil(val) — push 1 if nil, 0 otherwise (for JUMP_IF_FALSE) */
static int native_is_nil_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t v = clayvm_vm_pop(vm);
    ClayValue cv = vm_to_clay(v);
    clayvm_vm_push(vm, CLAYVM_INT64(cv == CLAY_NIL ? 1 : 0));
    vm_release_val(v);
    return 0;
}

/* --- Inlined ifTrue/ifFalse (bc_compiler.c bc_emit_inline_if) ---
 * The operands are read in place and popped only after the runtime call, so
 * an error it raises leaves them on the stack for the frame to release. */
static int native_if_test(clayvm_vm_t *vm, int want_true, int chain) {
    clayvm_value_t v = vm->stack[vm->sp - 1];
    int run = clay_cond_test(vm_to_clay(v), want_true, chain);
    vm->sp--;
    vm_release_val(v);
    clayvm_vm_push(vm, CLAYVM_INT64(run));
    return 0;
}

static int native_if_true_fn(clayvm_vm_t *vm, int argc) {
    (void)argc; return native_if_test(vm, 1, 0);
}
static int native_if_false_fn(clayvm_vm_t *vm, int argc) {
    (void)argc; return native_if_test(vm, 0, 0);
}
static int native_chain_true_fn(clayvm_vm_t *vm, int argc) {
    (void)argc; return native_if_test(vm, 1, 1);
}
static int native_chain_false_fn(clayvm_vm_t *vm, int argc) {
    (void)argc; return native_if_test(vm, 0, 1);
}

/* if_ran(c, v): the inlined expression's value when its block gave v */
static int native_if_ran_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t v = clayvm_vm_pop(vm);
    clayvm_value_t c = clayvm_vm_pop(vm);
    ClayValue result = clay_cond_ran(vm_to_clay(c), vm_to_clay(v));
    vm_release_val(v);
    vm_release_val(c);
    clayvm_vm_push(vm, clay_to_vm(result));
    return 0;
}

/* if_skipped(c): its value when the block didn't run */
static int native_if_skipped_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t c = clayvm_vm_pop(vm);
    ClayValue result = clay_cond_skipped(vm_to_clay(c));
    vm_release_val(c);
    clayvm_vm_push(vm, clay_to_vm(result));
    return 0;
}

/* native_stop_vm() — stop the dispatch loop (for early return).
 * The top-of-stack value is preserved as the return value. */
static int native_stop_vm_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    vm->running = 0;
    return 1; /* non-zero also breaks the dispatch loop */
}

/* VM registers saved around a try: a longjmp from raise() bypasses the
 * trampolines' own restore */
typedef struct {
    const uint8_t *code;
    size_t code_len, ip, sp;
    int running, frame_count;
} VmTryRegs;

static void vm_regs_save(clayvm_vm_t *vm, VmTryRegs *st) {
    st->code = vm->code;
    st->code_len = vm->code_len;
    st->ip = vm->ip;
    st->sp = vm->sp;
    st->running = vm->running;
    st->frame_count = vm->frame_count;
}

static void vm_regs_restore(clayvm_vm_t *vm, const VmTryRegs *st) {
    vm->code = st->code;
    vm->code_len = st->code_len;
    vm->ip = st->ip;
    vm->sp = (int)st->sp;
    vm->running = st->running;
    vm->frame_count = st->frame_count;
}

/* send_break / super_send_break: a send whose block literal has a break
 * (ast_send_catches_break). A break ending the call gives nil. On that path
 * the try hooks put sp back over the operands (as the send left them during
 * the call), which are released here. */
typedef struct {
    clayvm_vm_t *vm;
    int argc;
    int super;
} VmBreakSend;


static void vm_break_send(void *p) {
    VmBreakSend *s = (VmBreakSend *)p;
    if (s->super) native_super_send_fn(s->vm, s->argc);
    else native_send_fn(s->vm, s->argc);
}

static int vm_send_catching_break(clayvm_vm_t *vm, int argc, int super) {
    int bottom = vm->sp - argc;
    int id = clay_break_id_next();
    for (int i = bottom + 2; i < vm->sp; i++) {   /* the arguments */
        ClayValue a = vm_to_clay(vm->stack[i]);
        clay_tag_blocks(id, 1, &a);
    }
    VmBreakSend s = { vm, argc, super };
    if (clay_catch_break(vm_break_send, &s, id)) {
        while (vm->sp > bottom) vm_release_val(vm->stack[--vm->sp]);
        clayvm_vm_push(vm, CLAYVM_NIL_VAL);
    }
    return 0;
}

static int native_send_break_fn(clayvm_vm_t *vm, int argc) {
    return vm_send_catching_break(vm, argc, 0);
}

static int native_super_send_break_fn(clayvm_vm_t *vm, int argc) {
    return vm_send_catching_break(vm, argc, 1);
}

/* native_try_catch(try_block, catch_block, finally_block) — either of the
 * last two may be nil. finally always runs: after the try block, after the
 * catch block, and before an error leaves (an error with no catch, an error
 * raised by the catch block, or break / continue / non-local return). */
static int native_try_catch_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t finally_vm = clayvm_vm_pop(vm);
    clayvm_value_t catch_vm = clayvm_vm_pop(vm);
    clayvm_value_t try_vm = clayvm_vm_pop(vm);
    ClayValue try_block = vm_to_clay(try_vm);
    ClayValue catch_block = vm_to_clay(catch_vm);
    ClayValue finally_block = vm_to_clay(finally_vm);

    /* the try's line, so the trace frame for the try block has one (main
     * code doesn't track lines per instruction; chunks do). ip is past
     * this CALL_NATIVE; its last byte carries the try's line. */
    if (g_bc && vm->code == g_bc->code && vm->ip > 0 && vm->ip <= (size_t)g_bc->len) {
        clay_source_line = g_bc->line_map[vm->ip - 1];
        const char *f = bc_file_at(g_bc, vm->ip - 1);
        if (f) clay_source_file = f;
    }

    VmTryRegs st;
    vm_regs_save(vm, &st);

    ClayValue result = CLAY_NIL;
    ClayValue escaping = CLAY_NIL;   /* an error to re-raise after finally (owned) */
    ClayTryFrame _tf;
    if (clay_try_push(&_tf) == 0) {
        result = clay_send_val(try_block, "value", 0, NULL);
        clay_try_pop();
        vm_regs_restore(vm, &st);
    } else {
        vm_regs_restore(vm, &st);
        ClayValue error = clay_error_stack.current_error;   /* we own it */
        if (clay_is_control_signal(error) || CLAY_IS_NIL(catch_block)) {
            /* not ours to handle: run finally, then pass it on */
            escaping = error;
        } else {
            ClayTryFrame _cf;
            if (clay_try_push(&_cf) == 0) {
                result = clay_send_val(catch_block, "value", 1, &error);
                clay_try_pop();
                vm_regs_restore(vm, &st);
            } else {
                vm_regs_restore(vm, &st);
                escaping = clay_error_stack.current_error;   /* the catch block raised */
            }
            clay_release_val(error);   /* handled (or replaced) */
        }
    }

    if (!CLAY_IS_NIL(finally_block)) {
        /* if finally raises, its error replaces the result or the error leaving */
        ClayTryFrame _ff;
        if (clay_try_push(&_ff) == 0) {
            clay_release_val(clay_send_val(finally_block, "value", 0, NULL));
            clay_try_pop();
        } else {
            vm_regs_restore(vm, &st);
            ClayValue raised = clay_error_stack.current_error;
            vm_release_val(try_vm);
            vm_release_val(catch_vm);
            vm_release_val(finally_vm);
            clay_release_val(result);
            clay_release_val(escaping);
            clay_raise(raised);
        }
    }
    vm_release_val(try_vm);
    vm_release_val(catch_vm);
    vm_release_val(finally_vm);
    if (!CLAY_IS_NIL(escaping)) {
        clay_release_val(result);
        clay_raise(escaping);
    }
    clayvm_vm_push(vm, clay_to_vm(result));
    return 0;
}

/* native_raise(value) — raise an exception via longjmp */
static int native_raise_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    /* Update source line for error messages (only for main code, not chunks) */
    if (g_bc && vm->code == g_bc->code && vm->ip < (size_t)g_bc->len) {
        clay_source_line = g_bc->line_map[vm->ip];
        const char *f = bc_file_at(g_bc, vm->ip);
        if (f) clay_source_file = f;
    }
    clayvm_value_t val_vm = clayvm_vm_pop(vm);
    ClayValue val = vm_to_clay(val_vm);
    if (CLAY_IS_PTR(val) && !CLAY_IS_NIL(val) &&
        CLAY_OBJ(val)->type == CLAY_TYPE_STRING) {
        /* Create error from string — must copy data before releasing */
        ClayValue err = CLAY_VAL(clay_error_new(clay_string_data(CLAY_OBJ(val)), "RuntimeError"));
        vm_release_val(val_vm);
        val = err;
    }
    /* Don't release non-string error objects — they survive through longjmp */
    clay_raise(val);
    /* clay_raise never returns (longjmp) */
    return 0;
}

/* native_make_range(start, end) — create a Range object */
static int native_make_range_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    ClayValue end = vm_to_clay(clayvm_vm_pop(vm));
    ClayValue start = vm_to_clay(clayvm_vm_pop(vm));
    /* the operands are popped but stay owned until released here */
    intptr_t s = 0, e = 0;
    if (CLAY_IS_INT(start) && CLAY_IS_INT(end)) {
        s = clay_to_int(start);
        e = clay_to_int(end);
    } else {
        vm->sp += 2;   /* an error unwinding releases them */
        s = clay_range_bound(start);
        e = clay_range_bound(end);
        vm->sp -= 2;
    }
    ClayObject *range = clay_range_new(s, e, 1);
    clayvm_vm_push(vm, clay_to_vm(CLAY_VAL(range)));
    return 0;
}

/* times_count(n) / range_bound(v): an inlined counting loop's bounds. The
 * operand stays on the stack while it is checked, so an error unwinding
 * releases it. */
static int native_times_count_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    intptr_t n = clay_times_count(vm_to_clay(vm->stack[vm->sp - 1]));
    vm_release_val(clayvm_vm_pop(vm));
    clayvm_vm_push(vm, clay_to_vm(clay_int(n)));
    return 0;
}

static int native_range_bound_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    intptr_t n = clay_range_bound(vm_to_clay(vm->stack[vm->sp - 1]));
    vm_release_val(clayvm_vm_pop(vm));
    clayvm_vm_push(vm, clay_to_vm(clay_int(n)));
    return 0;
}

/* native_make_array() — create empty array */
static int native_make_array_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    ClayObject *arr = clay_array_new();
    clayvm_vm_push(vm, CLAYVM_OBJ(arr));
    return 0;
}

/* native_make_dict() — create empty Dict */
static int native_make_dict_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    ClayObject *dict = clay_dict_new();
    clayvm_vm_push(vm, CLAYVM_OBJ(dict));
    return 0;
}


/* native_set_method(obj, name_str, method_slot_index) */
static int native_set_method_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t slot_val = clayvm_vm_pop(vm);
    clayvm_value_t name_val = clayvm_vm_pop(vm);
    clayvm_value_t obj_val = clayvm_vm_pop(vm);

    int slot_idx = (int)slot_val.as.i64;
    const char *name = clay_string_data((ClayObject *)name_val.as.obj);
    ClayObject *obj = (ClayObject *)obj_val.as.obj;

    if (slot_idx >= 0 && slot_idx < g_method_slot_count) {
        MethodSlot *ms = g_method_slots[slot_idx];
        ms->defining_obj = obj;
        clay_set_method_ctx(obj, name, bc_method_dispatch, ms);
    } else {
        fprintf(stderr, "clay: invalid method slot index (%d/%d)\n",
                slot_idx, g_method_slot_count);
    }

    vm_release_val(name_val);
    clayvm_vm_push(vm, obj_val); /* transfer pop's ownership to push */
    return 0;
}

/* native_load_self() — fast self access via cached global, no hash lookup */
/* self_has_slot(name) — 1 if the current method's self (or its prototype
 * chain) has a slot `name`, else 0. Used at method entry for the
 * implicit-slot fallback: a bare assignment in a method writes an existing
 * slot instead of creating a local. */
static int native_self_has_slot_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t name_val = clayvm_vm_pop(vm);
    int has = 0;
    if (g_method_self && name_val.type == CLAYVM_VAL_OBJECT && name_val.as.obj)
        has = clay_has_slot(g_method_self, clay_string_data((ClayObject *)name_val.as.obj));
    vm_release_val(name_val);
    clayvm_vm_push(vm, CLAYVM_INT64(has));
    return 0;
}

/* Non-local return. bc_method_dispatch gives each activation of a method that
 * contains `return` inside a block an id (and catches the ReturnSignal);
 * the method's prologue reads it into its hidden "?ret" local, which nested
 * blocks capture and pass to raise_return. */

static int native_method_return_id_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_vm_push(vm, clay_to_vm(g_pending_return_id));
    return 0;
}

static int native_raise_return_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t id_vm = clayvm_vm_pop(vm);
    clayvm_value_t val_vm = clayvm_vm_pop(vm);
    ClayValue val = vm_to_clay(val_vm);
    ClayValue id = vm_to_clay(id_vm);
    clay_raise_return(val, id);     /* takes pop's reference to val */
    return 0;
}

/* set_self_slot(value, name) — self.name = value; leaves value on the stack */
static int native_set_self_slot_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t name_val = clayvm_vm_pop(vm);
    clayvm_value_t val_vm = clayvm_vm_pop(vm);
    if (g_method_self && name_val.type == CLAYVM_VAL_OBJECT && name_val.as.obj) {
        const char *name = clay_string_data((ClayObject *)name_val.as.obj);
        clay_set_slot(g_method_self, name, vm_to_clay(val_vm));
    }
    vm_release_val(name_val);
    clayvm_vm_push(vm, val_vm); /* transfer pop's ownership */
    return 0;
}

/* GET_LOCAL_FLAGGED / SET_LOCAL_FLAGGED, when the flag is set or either
 * local is a captured cell. The flag set: the local is self's slot `name`
 * (a string constant in the pool). */
static int native_load_self_fn(clayvm_vm_t *vm, int argc);
static int native_cell_set_rev_fn(clayvm_vm_t *vm, int argc);

static int vm_flag_is_set(clayvm_vm_t *vm, uint32_t base, uint16_t flag) {
    clayvm_value_t f = vm->stack[base + flag];
    if (f.type == CLAYVM_VAL_CELL) f = clay_to_vm(((ClayCell *)f.as.obj)->value);
    return !(f.type == CLAYVM_VAL_NIL || f.as.i64 == 0);
}

static void vm_flagged_get(clayvm_vm_t *vm, uint32_t base, uint16_t slot,
                           uint16_t flag, uint16_t name) {
    if (vm_flag_is_set(vm, base, flag)) {
        native_load_self_fn(vm, 0);
        clayvm_value_t nm = vm->constants.values[name];
        vm_retain_val(nm);
        clayvm_vm_push(vm, nm);
        native_send_fn(vm, 2);
        return;
    }
    clayvm_value_t v = vm->stack[base + slot];
    vm_retain_val(v);
    clayvm_vm_push(vm, v);
    if (v.type == CLAYVM_VAL_CELL) native_cell_get_fn(vm, 1);
}

static void vm_flagged_set(clayvm_vm_t *vm, uint32_t base, uint16_t slot,
                           uint16_t flag, uint16_t name) {
    if (vm_flag_is_set(vm, base, flag)) {
        clayvm_value_t nm = vm->constants.values[name];
        vm_retain_val(nm);
        clayvm_vm_push(vm, nm);
        native_set_self_slot_fn(vm, 2);
        return;
    }
    clayvm_value_t old = vm->stack[base + slot];
    if (old.type == CLAYVM_VAL_CELL) {
        vm_retain_val(old);
        clayvm_vm_push(vm, old);
        native_cell_set_rev_fn(vm, 2);
        return;
    }
    clayvm_value_t nv = vm->stack[vm->sp - 1];
    vm_retain_val(nv);
    vm->stack[base + slot] = nv;
    vm_release_val(old);
}

/* cell_set_rev(value, cell) — cell_set with the operands swapped */
static int native_cell_set_rev_fn(clayvm_vm_t *vm, int argc) {
    clayvm_value_t cell_vm = clayvm_vm_pop(vm);
    clayvm_value_t new_vm = clayvm_vm_pop(vm);
    clayvm_vm_push(vm, cell_vm);
    clayvm_vm_push(vm, new_vm);
    return native_cell_set_fn(vm, argc);
}

static int native_load_self_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    if (g_method_self) {
        clayvm_vm_push(vm, CLAYVM_OBJ(g_method_self));
        clay_retain(g_method_self);
    } else {
        clayvm_vm_push(vm, CLAYVM_NIL_VAL);
    }
    return 0;
}

/* The VM's globals table: workers read and add to the main VM's (defined
 * below, after the worker VM) */
static HashTable *vm_globals(clayvm_vm_t *vm);
static clayvm_value_t *vm_globals_add(clayvm_vm_t *vm, const char *name, clayvm_value_t val);

/* native_load_global(name_str) */
static int native_load_global_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t name_val = clayvm_vm_pop(vm);
    const char *name = clay_string_data((ClayObject *)name_val.as.obj);

    /* Look up in globals hash table */
    HashTable *globals = vm_globals(vm);
    if (globals) {
        ht_value_t found = ht_find(globals, (ht_key_t)name);
        if (found) {
            /* (retained for the stack, under the global's lock: threads may
             * store into it) */
            clayvm_value_t *stored = (clayvm_value_t *)found;
            clay_stripe_lock(stored);
            clayvm_value_t v = *stored;
            vm_retain_val(v);
            clay_stripe_unlock(stored);
            vm_release_val(name_val);
            clayvm_vm_push(vm, v);
            return 0;
        }
    }
    vm_release_val(name_val);
    clayvm_vm_push(vm, CLAYVM_NIL_VAL);
    return 0;
}

/* native_store_global(name_str, value) */
static int native_store_global_fn(clayvm_vm_t *vm, int argc) {
    (void)argc;
    clayvm_value_t val = clayvm_vm_pop(vm);
    clayvm_value_t name_val = clayvm_vm_pop(vm);
    const char *name = clay_string_data((ClayObject *)name_val.as.obj);

    HashTable *globals = vm_globals(vm);
    if (!globals) {
        vm_release_val(name_val);
        vm_release_val(val);
        clayvm_vm_push(vm, CLAYVM_NIL_VAL);
        return 0;
    }

    /* Retain new object value for the global table */
    if (val.type == CLAYVM_VAL_OBJECT && val.as.obj) {
        clay_retain((ClayObject *)val.as.obj);
    }

    /* Update in-place if the global already exists (avoids heap churn) */
    ht_value_t old = ht_find(globals, (ht_key_t)name);
    /* (a new name: added, unless another thread added it first, which gives
     * its value cell to store into) */
    if (!old) old = (ht_value_t)vm_globals_add(vm, name, val);
    if (old) {
        /* swap under the global's lock; release the old value after it */
        clayvm_value_t *existing = (clayvm_value_t *)old;
        clay_stripe_lock(existing);
        clayvm_value_t prev = *existing;
        *existing = val;
        clay_stripe_unlock(existing);
        if (prev.type == CLAYVM_VAL_OBJECT && prev.as.obj) {
            clay_release((ClayObject *)prev.as.obj);
        }
    }

    vm_release_val(name_val);
    clayvm_vm_push(vm, val); /* transfer pop's ownership to push */
    return 0;
}

/* --- Compiler init --- */

static int globals_str_compare(ht_key_t a, ht_key_t b) {
    return strcmp((const char *)a, (const char *)b) == 0;
}

/* Initialize a worker thread's VM context (called via clay_thread_set_vm_init callback) */
static BcCompiler *g_main_bc = NULL;  /* shared: main thread's compiler (set once) */

static CLAY_THREAD_LOCAL BcCompiler worker_bc;
static CLAY_THREAD_LOCAL clayvm_vm_t worker_vm;

void bc_worker_thread_init(void) {
    clayvm_vm_init(&worker_vm);

    /* Share the main thread's constants and globals (user globals, builtins,
     * closures): set before bc_compiler_init, which then adds no builtins
     * (it would rewrite the shared table while other threads read it) */
    if (g_main_bc) {
        free(worker_vm.constants.values);
        worker_vm.constants = g_main_bc->vm->constants;   /* immutable after compilation */
        worker_vm.globals = bc_vm_globals(g_main_bc->vm);   /* (only marks it shared: vm_globals reads the main VM's) */
    }
    bc_compiler_init(&worker_bc, &worker_vm);

    /* ... and its chunks */
    if (g_main_bc) {
        free(worker_bc.chunks);
        worker_bc.chunks = g_main_bc->chunks;
        worker_bc.chunk_count = g_main_bc->chunk_count;
        worker_bc.chunk_capacity = g_main_bc->chunk_capacity;
    }
}

/* --- The globals table and threads ---
 * Every VM global read searches the table (prototype names included), so
 * readers take no lock: a table other threads may be reading never changes
 * shape. A name added while threads run makes a new table with it, published
 * with a release store (an acquire load sees it complete); the old one is
 * kept until a name is added with no thread running. Entries are pointers to
 * value cells, shared by both tables, so stores into existing globals (under
 * the cell's stripe lock) are unaffected. Workers use the main VM's table:
 * their own VM's copy of the pointer would go stale. */
#ifdef CLAY_THREAD_SAFE
  #if defined(_MSC_VER)
    #define GLOBALS_LOAD(p)     (*(void * volatile *)(p))
    #define GLOBALS_STORE(p, v) _InterlockedExchangePointer((void * volatile *)(p), (v))
  #else
    #define GLOBALS_LOAD(p)     __atomic_load_n((void **)(p), __ATOMIC_ACQUIRE)
    #define GLOBALS_STORE(p, v) __atomic_store_n((void **)(p), (v), __ATOMIC_RELEASE)
  #endif
static int globals_lock;                 /* adding a name (any thread) */
static HashTable **globals_retired;      /* tables replaced while threads ran */
static int globals_retired_count, globals_retired_cap;
#else
  #define GLOBALS_LOAD(p)     (*(p))
  #define GLOBALS_STORE(p, v) (*(p) = (v))
#endif

static clayvm_vm_t *vm_globals_owner(clayvm_vm_t *vm) {
#ifdef CLAY_THREAD_SAFE
    if (vm == &worker_vm && g_main_bc) return g_main_bc->vm;
#endif
    return vm;
}

static HashTable *vm_globals(clayvm_vm_t *vm) {
    return (HashTable *)GLOBALS_LOAD(&vm_globals_owner(vm)->globals);
}

HashTable *bc_vm_globals(clayvm_vm_t *vm) {
    return vm_globals(vm);
}

/* Add global `name` holding `val` (not retained here: the caller stores it).
 * Returns NULL when added, or the value cell of a global by that name that
 * exists already (another thread added it first): the caller stores into it */
static clayvm_value_t *vm_globals_add(clayvm_vm_t *vm, const char *name, clayvm_value_t val) {
    vm = vm_globals_owner(vm);
#ifdef CLAY_THREAD_SAFE
    clay_stripe_lock(&globals_lock);
#endif
    HashTable *g = (HashTable *)vm->globals;
    clayvm_value_t *existing = (clayvm_value_t *)ht_find(g, (ht_key_t)name);
    if (!existing) {
        clayvm_value_t *stored = (clayvm_value_t *)malloc(sizeof(clayvm_value_t));
        *stored = val;
        char *key = strdup(name);
#ifdef CLAY_THREAD_SAFE
        if (CLAY_ATOMIC_LOAD_ACQUIRE(&clay_gc_threads_running) == 0) {
            /* no other thread reads it: change it in place, and free the
             * tables replaced while threads ran */
            ht_add(g, (ht_key_t)key, (ht_value_t)stored);
            for (int i = 0; i < globals_retired_count; i++) {
                ht_clear(globals_retired[i]);
                ht_free(globals_retired[i]);
            }
            globals_retired_count = 0;
        } else {
            HashTable *copy = ht_create();
            ht_set_hash_func(copy, HT_HASH_STRING);
            ht_set_compare_func(copy, globals_str_compare);
            size_t pos = 0;
            ht_key_t k;
            ht_value_t v;
            while (ht_next(g, &pos, &k, &v) == HT_OK) ht_add(copy, k, v);
            ht_add(copy, (ht_key_t)key, (ht_value_t)stored);
            if (globals_retired_count == globals_retired_cap) {
                int cap = globals_retired_cap ? globals_retired_cap * 2 : 8;
                globals_retired = (HashTable **)realloc(globals_retired, sizeof(HashTable *) * (size_t)cap);
                globals_retired_cap = cap;
            }
            globals_retired[globals_retired_count++] = g;
            GLOBALS_STORE(&vm->globals, copy);
        }
#else
        ht_add(g, (ht_key_t)key, (ht_value_t)stored);
#endif
    }
#ifdef CLAY_THREAD_SAFE
    clay_stripe_unlock(&globals_lock);
#endif
    return existing;
}

/* Free what bc_worker_thread_init made (not the shared parts), as the
 * worker thread ends */
void bc_worker_thread_fini(void) {
    free(worker_bc.code);
    free(worker_bc.line_map);
    free(worker_bc.file_map);
    clayvm_native_table_free(&worker_vm.natives);
    free(worker_vm.stack);
    free(worker_vm.frames);
    if (!g_main_bc) {   /* (nothing was shared) */
        free(worker_vm.constants.values);
        free(worker_bc.chunks);
    }
    memset(&worker_bc, 0, sizeof(worker_bc));
    memset(&worker_vm, 0, sizeof(worker_vm));
    g_bc = NULL;
    g_vm = NULL;
    free(g_frame_info);
    g_frame_info = NULL;
    g_frame_info_cap = 0;
}

/* The main thread's compiler, whose chunks, constants and globals each
 * Thread worker's VM shares (and the worker VM's setup and teardown) */
void bc_set_main_compiler(BcCompiler *bc) {
    g_main_bc = bc;
    clay_thread_set_vm_init(bc_worker_thread_init);
    clay_thread_set_vm_fini(bc_worker_thread_fini);
}

uint16_t bc_file_index(BcCompiler *bc, const char *path) {
    if (!path) return 0;
    const char *f = clay_intern_file(path);
    for (int i = 0; i < bc->file_count; i++)
        if (bc->files[i] == f) return (uint16_t)(i + 1);
    if (bc->file_count >= 65535) return 0;
    if (bc->file_count == bc->file_capacity) {
        int cap = bc->file_capacity ? bc->file_capacity * 2 : 8;
        const char **grown = (const char **)realloc((void *)bc->files, sizeof(char *) * (size_t)cap);
        if (!grown) return 0;
        bc->files = grown;
        bc->file_capacity = cap;
    }
    bc->files[bc->file_count++] = f;
    return (uint16_t)bc->file_count;
}

const char *bc_file_at(BcCompiler *bc, size_t ip) {
    if (!bc->file_map || ip >= BC_MAX_CODE) return NULL;
    uint16_t i = bc->file_map[ip];
    return (i > 0 && i <= bc->file_count) ? bc->files[i - 1] : NULL;
}

void bc_compiler_init(BcCompiler *bc, clayvm_vm_t *vm) {
    memset(bc, 0, sizeof(*bc));
    bc->vm = vm;
    /* not zeroed: a page of these costs memory only once code is written to it */
    bc->code = (uint8_t *)malloc(BC_MAX_CODE);
    bc->line_map = (int *)malloc(BC_MAX_CODE * sizeof(int));
    if (!bc->code || !bc->line_map) {
        fprintf(stderr, "clay: out of memory\n");
        exit(1);
    }

    /* Allocate dynamic chunks array */
    bc->chunk_capacity = BC_INITIAL_CHUNKS;
    bc->chunks = (BcChunk **)calloc((size_t)bc->chunk_capacity, sizeof(BcChunk *));

    /* Set global pointers for trampoline access */
    g_bc = bc;
    g_vm = vm;

    /* Set up globals hash table (a worker's VM shares the main one's,
     * which has the builtins already) */
    int new_globals = !vm->globals;
    if (new_globals) {
        HashTable *g = ht_create();
        ht_set_hash_func(g, HT_HASH_STRING);
        ht_set_compare_func(g, globals_str_compare);
        vm->globals = g;
    }

    /* Register native functions */
    vm->arith_fallback = arith_fallback_fn;
    /* process-wide: set by the main thread before any worker starts, so a
     * worker (bc_worker_thread_init) only reads them */
    if (clay_fiber_hooks != &bc_fiber_hooks) clay_fiber_hooks = &bc_fiber_hooks;
    if (clay_try_hooks != &bc_try_hooks) clay_try_hooks = &bc_try_hooks;
    vm->retain_fn = vm_retain_cb;
    vm->release_fn = vm_release_cb;
    vm->flagged_get = vm_flagged_get;
    vm->flagged_set = vm_flagged_set;
    vm->note_location = vm_note_location;
    bc->native_send = clayvm_native_register(&vm->natives, "send", native_send_fn, -1);
    bc->native_super_send = clayvm_native_register(&vm->natives, "super_send", native_super_send_fn, -1);
    bc->native_clone = clayvm_native_register(&vm->natives, "clone", native_clone_fn, 1);
    bc->native_set_slot = clayvm_native_register(&vm->natives, "set_slot", native_set_slot_fn, 3);
    bc->native_set_method = clayvm_native_register(&vm->natives, "set_method", native_set_method_fn, 3);
    bc->native_println = clayvm_native_register(&vm->natives, "println", native_println_fn, 1);
    bc->native_make_block = clayvm_native_register(&vm->natives, "make_block", native_make_block_fn, 2);
    bc->native_make_array = clayvm_native_register(&vm->natives, "make_array", native_make_array_fn, 0);
    bc->native_make_dict = clayvm_native_register(&vm->natives, "make_dict", native_make_dict_fn, 0);
    bc->native_load_global = clayvm_native_register(&vm->natives, "load_global", native_load_global_fn, 1);
    bc->native_load_self = clayvm_native_register(&vm->natives, "load_self", native_load_self_fn, 0);
    bc->native_store_global = clayvm_native_register(&vm->natives, "store_global", native_store_global_fn, 2);
    bc->native_cell_new = clayvm_native_register(&vm->natives, "cell_new", native_cell_new_fn, 1);
    bc->native_cell_get = clayvm_native_register(&vm->natives, "cell_get", native_cell_get_fn, 1);
    bc->native_cell_set = clayvm_native_register(&vm->natives, "cell_set", native_cell_set_fn, 2);
    bc->native_is_truthy = clayvm_native_register(&vm->natives, "is_truthy", native_is_truthy_fn, 1);
    bc->native_to_bool = clayvm_native_register(&vm->natives, "to_bool", native_to_bool_fn, 1);
    bc->native_is_nil = clayvm_native_register(&vm->natives, "is_nil", native_is_nil_fn, 1);
    bc->native_self_has_slot = clayvm_native_register(&vm->natives, "self_has_slot", native_self_has_slot_fn, 1);
    bc->native_set_self_slot = clayvm_native_register(&vm->natives, "set_self_slot", native_set_self_slot_fn, 2);
    bc->native_cell_set_rev = clayvm_native_register(&vm->natives, "cell_set_rev", native_cell_set_rev_fn, 2);
    bc->native_method_return_id = clayvm_native_register(&vm->natives, "method_return_id", native_method_return_id_fn, 0);
    bc->native_raise_return = clayvm_native_register(&vm->natives, "raise_return", native_raise_return_fn, 2);
    bc->native_stop_vm = clayvm_native_register(&vm->natives, "stop_vm", native_stop_vm_fn, 0);
    bc->native_try_catch = clayvm_native_register(&vm->natives, "try_catch", native_try_catch_fn, 3);
    bc->native_raise = clayvm_native_register(&vm->natives, "raise", native_raise_fn, 1);
    bc->native_make_range = clayvm_native_register(&vm->natives, "make_range", native_make_range_fn, 2);
    bc->native_if_true = clayvm_native_register(&vm->natives, "if_true", native_if_true_fn, 1);
    bc->native_if_false = clayvm_native_register(&vm->natives, "if_false", native_if_false_fn, 1);
    bc->native_chain_true = clayvm_native_register(&vm->natives, "chain_true", native_chain_true_fn, 1);
    bc->native_chain_false = clayvm_native_register(&vm->natives, "chain_false", native_chain_false_fn, 1);
    bc->native_if_ran = clayvm_native_register(&vm->natives, "if_ran", native_if_ran_fn, 2);
    bc->native_if_skipped = clayvm_native_register(&vm->natives, "if_skipped", native_if_skipped_fn, 1);
    bc->native_send_break = clayvm_native_register(&vm->natives, "send_break", native_send_break_fn, -1);
    bc->native_super_send_break = clayvm_native_register(&vm->natives, "super_send_break", native_super_send_break_fn, -1);
    bc->native_times_count = clayvm_native_register(&vm->natives, "times_count", native_times_count_fn, 1);
    bc->native_range_bound = clayvm_native_register(&vm->natives, "range_bound", native_range_bound_fn, 1);

    if (!new_globals) return;

    /* Pre-register Clay builtin prototypes as globals */
    struct { const char *name; ClayObject *obj; } builtins[] = {
        {"Object", clay_Object}, {"Number", clay_Number}, {"String", clay_String},
        {"Array", clay_Array}, {"Block", clay_Block}, {"Nil", clay_Nil},
        {"Boolean", clay_Boolean}, {"Error", clay_Error}, {"Dict", clay_Dict},
        {"Math", clay_Math}, {"Console", clay_Console}, {"File", clay_File},
        {"System", clay_System},
        {"FFI", clay_FFI},
        {"Date", clay_Date},
        {"Http", clay_Http},
        {"Regex", clay_Regex},
        {"Crypto", clay_Crypto},
        {"Process", clay_Process},
        {"Range", clay_Range},
        {"Fiber", clay_Fiber},
        {"Db", clay_Db},
        {"Graphics", clay_Graphics},
        {"Vec3", clay_Vec3},
        {"Thread", clay_Thread},
        {"Mutex", clay_Mutex},
        {"Atomic", clay_Atomic},
        {"Socket", clay_Socket},
        {"BreakSignal", clay_BreakSignal},
        {"ContinueSignal", clay_ContinueSignal},
        {"VM", clay_VM},
        {NULL, NULL}
    };

    HashTable *g = (HashTable *)vm->globals;
    for (int i = 0; builtins[i].name; i++) {
        clayvm_value_t *stored = (clayvm_value_t *)malloc(sizeof(clayvm_value_t));
        *stored = CLAYVM_OBJ(builtins[i].obj);
        char *key = strdup(builtins[i].name);
        ht_add(g, (ht_key_t)key, (ht_value_t)stored);
    }

    /* Also store true/false/nil */
    clayvm_value_t *tv = (clayvm_value_t *)malloc(sizeof(clayvm_value_t));
    *tv = CLAYVM_BOOL(1);
    ht_add(g, (ht_key_t)strdup("true"), (ht_value_t)tv);

    clayvm_value_t *fv = (clayvm_value_t *)malloc(sizeof(clayvm_value_t));
    *fv = CLAYVM_BOOL(0);
    ht_add(g, (ht_key_t)strdup("false"), (ht_value_t)fv);

    clayvm_value_t *nv = (clayvm_value_t *)malloc(sizeof(clayvm_value_t));
    *nv = CLAYVM_NIL_VAL;
    ht_add(g, (ht_key_t)strdup("nil"), (ht_value_t)nv);

    bc_vm_add_plugin_globals(vm);
}

/* Make every loaded plugin's prototypes VM globals (again after plugins
 * load later, e.g. a native brick's when its import is parsed); names the
 * VM already has are left alone */
void bc_vm_add_plugin_globals(clayvm_vm_t *vm) {
    extern int clay_plugin_global_count(void);
    extern const char *clay_plugin_global_name(int idx);
    extern ClayObject *clay_plugin_global_object(int idx);
    HashTable *g = vm_globals(vm);
    for (int i = 0; i < clay_plugin_global_count(); i++) {
        const char *pname = clay_plugin_global_name(i);
        ClayObject *pobj = clay_plugin_global_object(i);
        if (!pname || !pobj || ht_find(g, (ht_key_t)pname)) continue;
        vm_globals_add(vm, pname, CLAYVM_OBJ(pobj));
    }
}


/* --- The VM prototype: bytecode compiled by Clay programs ---
 *
 * The self-hosted bytecode compiler (selfhost/clay-bytecode) mirrors the C
 * compiler's state — constant pool, chunks, method slots, known globals — and
 * hands each compiled program to `VM run(unit)`, which appends its new
 * constants, chunks and methods to the VM and runs its top-level code. One VM
 * per process: it is created on first use and keeps its globals, so a REPL
 * runs one input after another in it. Inside `clay` (whose own VM is already
 * running the program) the prototype is unavailable.
 */

static clayvm_vm_t *g_host_vm = NULL;
static BcCompiler *g_host_bc = NULL;

static void vm_host_check(void) {
    if (g_host_vm) return;
    if (g_bc)
        clay_raise(CLAY_VAL(clay_error_new(
            "VM is not available to programs running in the VM (build the program "
            "with clay --compile)", "RuntimeError")));
    g_host_vm = (clayvm_vm_t *)calloc(1, sizeof(clayvm_vm_t));
    g_host_bc = (BcCompiler *)malloc(sizeof(BcCompiler));
    clayvm_vm_init(g_host_vm);
    bc_compiler_init(g_host_bc, g_host_vm);
    bc_set_main_compiler(g_host_bc);
}

static ClayObject *vm_arg_array(ClayValue v, const char *what) {
    if (!CLAY_IS_TYPE(v, CLAY_TYPE_ARRAY)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "VM run: %s must be an Array", what);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    return CLAY_OBJ(v);
}

static int vm_arg_int(ClayValue v, const char *what) {
    if (!CLAY_IS_INT(v)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "VM run: %s must be an integer", what);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    return (int)clay_to_int(v);
}

static char *vm_arg_strdup(ClayValue v, const char *what) {
    if (!CLAY_IS_TYPE(v, CLAY_TYPE_STRING)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "VM run: %s must be a String", what);
        clay_raise(CLAY_VAL(clay_error_new(msg, "TypeError")));
    }
    return strdup(clay_string_data(CLAY_OBJ(v)));
}

/* Bytes and line numbers from Arrays of integers (malloc'd) */
static uint8_t *vm_arg_code(ClayValue v, size_t *len) {
    ClayObject *a = vm_arg_array(v, "code");
    size_t n = clay_array_size(a);
    uint8_t *code = (uint8_t *)malloc(n ? n : 1);
    for (size_t i = 0; i < n; i++) code[i] = (uint8_t)vm_arg_int(clay_array_at(a, i), "a code byte");
    *len = n;
    return code;
}

static int *vm_arg_lines(ClayValue v, size_t len) {
    ClayObject *a = vm_arg_array(v, "lines");
    if (clay_array_size(a) != len)
        clay_raise(CLAY_VAL(clay_error_new("VM run: lines and code differ in length", "ArgumentError")));
    int *lines = (int *)malloc((len ? len : 1) * sizeof(int));
    for (size_t i = 0; i < len; i++) lines[i] = vm_arg_int(clay_array_at(a, i), "a line");
    return lines;
}

static void vm_check_base(int base, int have, const char *what) {
    if (base != have) {
        char msg[160];
        snprintf(msg, sizeof(msg), "VM run: the program was compiled for %d %s, the VM has %d",
                 base, what, have);
        clay_raise(CLAY_VAL(clay_error_new(msg, "RuntimeError")));
    }
}

/* [code, lines, paramNames, captureNames, captureSlots, localCount, hasBlockReturn, file,
 *  loopOwner] (file, the body's source path, and loopOwner are optional) */
static BcChunk *vm_load_chunk(ClayValue v) {
    ClayObject *a = vm_arg_array(v, "a chunk");
    if (clay_array_size(a) < 7)
        clay_raise(CLAY_VAL(clay_error_new("VM run: a chunk has 7 fields", "ArgumentError")));
    BcChunk *chunk = (BcChunk *)calloc(1, sizeof(BcChunk));
    chunk->code = vm_arg_code(clay_array_at(a, 0), &chunk->len);
    chunk->line_map = vm_arg_lines(clay_array_at(a, 1), chunk->len);
    ClayObject *params = vm_arg_array(clay_array_at(a, 2), "paramNames");
    chunk->param_count = (int)clay_array_size(params);
    if (chunk->param_count > BC_MAX_PARAMS) {
        free(chunk->code);
        free(chunk->line_map);
        free(chunk);
        clay_raise(CLAY_VAL(clay_error_new("VM run: a chunk has at most 16 parameters", "ArgumentError")));
    }
    for (int i = 0; i < chunk->param_count; i++)
        chunk->param_names[i] = vm_arg_strdup(clay_array_at(params, (size_t)i), "a parameter name");
    ClayObject *cnames = vm_arg_array(clay_array_at(a, 3), "captureNames");
    ClayObject *cslots = vm_arg_array(clay_array_at(a, 4), "captureSlots");
    chunk->capture_count = (int)clay_array_size(cnames);
    if (chunk->capture_count > BC_MAX_CAPTURES) chunk->capture_count = BC_MAX_CAPTURES;
    for (int i = 0; i < chunk->capture_count; i++) {
        chunk->capture_names[i] = vm_arg_strdup(clay_array_at(cnames, (size_t)i), "a capture name");
        chunk->capture_slots[i] = vm_arg_int(clay_array_at(cslots, (size_t)i), "a capture slot");
    }
    chunk->local_count = vm_arg_int(clay_array_at(a, 5), "localCount");
    chunk->has_block_return = clay_array_at(a, 6) == CLAY_TRUE;
    if (clay_array_size(a) > 7 && CLAY_IS_TYPE(clay_array_at(a, 7), CLAY_TYPE_STRING))
        chunk->file = clay_intern_file(clay_string_data(CLAY_OBJ(clay_array_at(a, 7))));
    chunk->loop_owner = clay_array_size(a) > 8 && clay_array_at(a, 8) == CLAY_TRUE;
    return chunk;
}

/* VM run(unit) / run(unit, args) — load a compiled program and run its
 * top-level code; returns the value of its last expression. args (an Array of
 * Strings) become the program's System args from then on. unit is
 *   [constBase, constants, chunkBase, chunks, methodBase, methods, code, lines, file, files]
 * where the bases are the VM's counts the program was compiled against and
 * constants/chunks/methods are the ones it adds. files (optional) maps the
 * top-level code to source files: [[offset, path], ...], each path running
 * from its offset to the next one's. Errors propagate. */
static ClayValue vm_run(ClayObject *self, int argc, ClayValue *argv) {
    (void)self;
    vm_host_check();
    if (argc < 1) clay_raise(CLAY_VAL(clay_error_new("VM run requires a compiled unit", "ArgumentError")));
    ClayObject *unit = vm_arg_array(argv[0], "the unit");
    if (clay_array_size(unit) < 9)
        clay_raise(CLAY_VAL(clay_error_new("VM run: a unit has 9 fields", "ArgumentError")));
    clayvm_vm_t *vm = g_host_vm;
    BcCompiler *bc = g_host_bc;

    /* Check everything before changing the VM */
    vm_check_base(vm_arg_int(clay_array_at(unit, 0), "constBase"), vm->constants.count, "constants");
    vm_check_base(vm_arg_int(clay_array_at(unit, 2), "chunkBase"), bc->chunk_count, "chunks");
    vm_check_base(vm_arg_int(clay_array_at(unit, 4), "methodBase"), g_method_slot_count, "methods");
    ClayObject *consts = vm_arg_array(clay_array_at(unit, 1), "constants");
    ClayObject *chunks = vm_arg_array(clay_array_at(unit, 3), "chunks");
    ClayObject *methods = vm_arg_array(clay_array_at(unit, 5), "methods");
    size_t code_len;
    uint8_t *code = vm_arg_code(clay_array_at(unit, 6), &code_len);
    if (code_len > BC_MAX_CODE) {
        free(code);
        clay_raise(CLAY_VAL(clay_error_new("VM run: top-level code too long", "ArgumentError")));
    }
    /* constant operands are u16 (bc_compiler.c BC_MAX_CONSTANTS) */
    if ((size_t)vm->constants.count + clay_array_size(consts) > 65536) {
        free(code);
        clay_raise(CLAY_VAL(clay_error_new("VM run: too many constants", "ArgumentError")));
    }
    int *lines = vm_arg_lines(clay_array_at(unit, 7), code_len);
    ClayValue file = clay_array_at(unit, 8);
    if (argc > 1 && !CLAY_IS_NIL(argv[1])) {
        ClayObject *args = vm_arg_array(argv[1], "args");
        int n = (int)clay_array_size(args);
        char **v = (char **)malloc(sizeof(char *) * (size_t)(n + 1));   /* kept: System args */
        for (int i = 0; i < n; i++) v[i] = vm_arg_strdup(clay_array_at(args, (size_t)i), "an argument");
        v[n] = NULL;
        clay_set_args(n, v);
    }

    for (size_t i = 0; i < clay_array_size(consts); i++) {
        ClayValue c = clay_array_at(consts, i);
        clayvm_value_t v = clay_to_vm(c);
        if (v.type == CLAYVM_VAL_OBJECT) clay_retain((ClayObject *)v.as.obj);
        clayvm_vm_add_constant(vm, v);
    }
    for (size_t i = 0; i < clay_array_size(chunks); i++) {
        BcChunk *chunk = vm_load_chunk(clay_array_at(chunks, i));
        if (bc->chunk_count >= bc->chunk_capacity) {
            bc->chunk_capacity *= 2;
            bc->chunks = (BcChunk **)realloc(bc->chunks, (size_t)bc->chunk_capacity * sizeof(BcChunk *));
        }
        bc->chunks[bc->chunk_count++] = chunk;
    }
    for (size_t i = 0; i < clay_array_size(methods); i++) {
        ClayObject *m = vm_arg_array(clay_array_at(methods, i), "a method");
        char *name = vm_arg_strdup(clay_array_at(m, 2), "a method name");
        bc_method_slot_new(vm_arg_int(clay_array_at(m, 0), "a method chunk"),
                           vm_arg_int(clay_array_at(m, 1), "a method's parameter count"), name);
        free(name);
    }

    memcpy(bc->code, code, code_len);
    memcpy(bc->line_map, lines, code_len * sizeof(int));
    bc->len = code_len;
    if (!bc->file_map) bc->file_map = (uint16_t *)calloc(BC_MAX_CODE, sizeof(uint16_t));
    if (bc->file_map) {
        memset(bc->file_map, 0, code_len * sizeof(uint16_t));
        ClayValue fm = clay_array_size(unit) > 9 ? clay_array_at(unit, 9) : CLAY_NIL;
        if (CLAY_IS_TYPE(fm, CLAY_TYPE_ARRAY)) {
            ClayObject *marks = CLAY_OBJ(fm);
            size_t n = clay_array_size(marks);
            for (size_t m = 0; m < n; m++) {
                ClayObject *mark = vm_arg_array(clay_array_at(marks, m), "a file mark");
                if (clay_array_size(mark) < 2) continue;
                int from = vm_arg_int(clay_array_at(mark, 0), "a file mark's offset");
                ClayValue path = clay_array_at(mark, 1);
                size_t to = code_len;
                if (m + 1 < n) {
                    ClayObject *next = vm_arg_array(clay_array_at(marks, m + 1), "a file mark");
                    if (clay_array_size(next) > 0) to = (size_t)vm_arg_int(clay_array_at(next, 0), "a file mark's offset");
                }
                if (from < 0 || !CLAY_IS_TYPE(path, CLAY_TYPE_STRING)) continue;
                uint16_t idx = bc_file_index(bc, clay_string_data(CLAY_OBJ(path)));
                for (size_t i = (size_t)from; i < to && i < code_len; i++) bc->file_map[i] = idx;
            }
        }
    }
    free(code);
    free(lines);

    /* Run with the program's file name for error locations, and a call trace
     * of its own: stack traces show the program, not the host calling VM run */
    const char *saved_file = clay_source_file;
    int saved_line = clay_source_line;
    ClayCallTrace *saved_trace = (ClayCallTrace *)malloc(sizeof(ClayCallTrace));
    CLAY_PROFILE_POINT();
    *saved_trace = clay_call_trace;
    clay_call_trace.depth = 0;
    clay_call_trace.overflow = 0;
    clay_source_line = 0;
    static char file_buf[1024];
    if (CLAY_IS_TYPE(file, CLAY_TYPE_STRING)) {
        snprintf(file_buf, sizeof(file_buf), "%s", clay_string_data(CLAY_OBJ(file)));
        clay_source_file = file_buf;
        bc->source_file = file_buf;
    }
    ClayTryFrame tf;
    if (clay_try_push(&tf) != 0) {
        ClayValue err = clay_error_stack.current_error;
        clay_source_file = saved_file;
        clay_source_line = saved_line;
        CLAY_PROFILE_POINT();
        clay_call_trace = *saved_trace;
        free(saved_trace);
        clay_raise(err);
    }
    int rc = clayvm_vm_run(vm, bc->code, bc->len);
    clay_try_pop();
    clay_source_file = saved_file;
    clay_source_line = saved_line;
    CLAY_PROFILE_POINT();
    clay_call_trace = *saved_trace;
    free(saved_trace);

    /* The value of the last expression (owned); release the rest */
    ClayValue result = CLAY_NIL;
    if (rc == 0 && vm->sp > 0) {
        clayvm_value_t top = vm->stack[vm->sp - 1];
        vm_retain_val(top);
        result = vm_to_clay(top);
    }
    for (int i = 0; i < vm->sp; i++) vm_release_val(vm->stack[i]);
    vm->sp = 0;
    if (rc != 0)
        clay_raise(CLAY_VAL(clay_error_new("VM run: the bytecode failed", "RuntimeError")));
    return result;
}

/* VM hasGlobal(name) — is name a global of the VM (a builtin, plugin
 * prototype or variable a program has set)? */
/* VM setLibDir(dir): where the bundled bricks live, so errors show their
 * files relative to it (clayc passes its lib/) */
static ClayValue vm_setLibDir(ClayObject *self, int argc, ClayValue *argv) {
    (void)self;
    if (argc >= 1 && CLAY_IS_TYPE(argv[0], CLAY_TYPE_STRING))
        clay_set_lib_dir(clay_string_data(CLAY_OBJ(argv[0])));
    else
        clay_set_lib_dir(NULL);
    return CLAY_NIL;
}

static ClayValue vm_hasGlobal(ClayObject *self, int argc, ClayValue *argv) {
    (void)self;
    vm_host_check();
    if (argc < 1 || !CLAY_IS_TYPE(argv[0], CLAY_TYPE_STRING)) return CLAY_FALSE;
    HashTable *globals = vm_globals(g_host_vm);
    return CLAY_BOOL(ht_find(globals, (ht_key_t)clay_string_data(CLAY_OBJ(argv[0]))) != NULL);
}

/* VM counts — [constants, chunks, methods] the VM holds (the bases of the
 * next program it runs) */
static ClayValue vm_counts(ClayObject *self, int argc, ClayValue *argv) {
    (void)self; (void)argc; (void)argv;
    vm_host_check();
    ClayObject *a = clay_array_new();
    clay_array_append(a, clay_int(g_host_vm->constants.count));
    clay_array_append(a, clay_int(g_host_bc->chunk_count));
    clay_array_append(a, clay_int(g_method_slot_count));
    return CLAY_VAL(a);
}

void clay_vm_init_methods(ClayObject *proto) {
    clay_set_method_n(proto, "run", vm_run, 2);
    clay_set_method_n(proto, "hasGlobal", vm_hasGlobal, 1);
    clay_set_method_n(proto, "setLibDir", vm_setLibDir, 1);
    clay_set_method_n(proto, "counts", vm_counts, 0);
}
