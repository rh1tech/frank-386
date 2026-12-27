/*
 * ne_exec.c - 386 Win16 execution under native WINN.
 *
 * The native WINN thread owns the emulator.  This prepares a staged NE
 * with a DATA stack, enters PE in guest code, yields on API OUT, returns
 * from the guest FAR procedure, exits PE and returns to WINN.  The code is
 * not checked beforehand: whatever it does wrong ends in the private IDT,
 * which takes the CPU back to Real Mode and DOS (the emulated CPU checks
 * no segment limits, so its stores are not kept inside its segments). WINN runs the guest's instructions
 * itself, in bursts of CPU steps; a guest that has run its time slice
 * without calling the API is made to take the IDT's yield vector, which
 * calls the gateway as an API call does: other tasks run, and it goes on
 * (or ends, when its task is told to quit). For that one step the CPU's
 * interrupt controller callback answers with the vector, much as the
 * bridge borrows the OUT callback.
 *
 * The program runs in ring 3 (IOPL 0): what it calls reaches WINN's code
 * in ring 0 through call gates and interrupt gates, and every exception it
 * makes goes to the stack in the ring 0 area its TSS names, so a program
 * with a broken stack still ends in the fault stub, and one that tries to
 * leave protected mode, CLI or OUT faults instead.
 *
 * Several NE tasks can run: a native API (a modal MessageBox) switches WINN
 * tasks with the CPU in the DOS context, and another task may start or
 * resume its guest meanwhile. Each guest's state while it waits is the Real
 * Mode gateway's, which the public CPU interface captures completely: its
 * registers in invoke_native's frame on that task's stack, its ring 0 and
 * ring 3 stacks, its TSS and descriptor tables in its own image (TR is no
 * part of that state: each entry to protected mode loads it).
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "ne_exec.h"

#if defined(__arm__) || defined(__thumb__) || defined(WINN_NE_HOST)
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "dos-api.h"
#include "dos_guest_ptr.h"
#include "ne_guest.h"
#include "ne_guest_api.h"
#include "ne_boot.h"

/* CPU_ext_accessors segment indices, matching native int386x(). */
enum { WIN_ES, WIN_CS, WIN_SS, WIN_DS, WIN_FS, WIN_GS, WIN_SEG_COUNT };

typedef struct {
    gprx_t gpr[8];
    uint16_t seg[WIN_SEG_COUNT];
    uint32_t flags, ip, next_ip;
    int excno;
    uint32_t excerr;
} win_cpu_snapshot;

static void save_cpu(CPU *cpu, win_cpu_snapshot *s)
{
    const CPU_ext_accessors_t *e = cpu->ext_accessors;
    for (unsigned i = 0; i < 8; i++) s->gpr[i] = cpu->gprx[i];
    for (unsigned i = 0; i < WIN_SEG_COUNT; i++)
        s->seg[i] = e->get_seg16(cpu, (uint8_t)i);
    /* Flush 386 lazy flags before the transient Win16 execution. */
    s->flags = e->get_flags(cpu, 0xffffffffu);
    s->ip = cpu->ip;
    s->next_ip = cpu->next_ip;
    s->excno = cpu->excno;
    s->excerr = cpu->excerr;
}

static void restore_cpu(CPU *cpu, const win_cpu_snapshot *s)
{
    CPU_ext_accessors_t *e = cpu->ext_accessors;
    /* Both EXIT and recoverable FAULT switch to RM and restore the original
     * GDTR/IDTR before OUT. Segment setters therefore run in Real Mode. */
    for (unsigned i = 0; i < WIN_SEG_COUNT; i++)
        e->set_seg16(cpu, (uint8_t)i, s->seg[i]);
    for (unsigned i = 0; i < 8; i++) cpu->gprx[i] = s->gpr[i];
    e->set_flags(cpu, s->flags, ~s->flags);
    cpu->ip = s->ip;
    cpu->next_ip = s->next_ip;
    cpu->prefetch_base = (uint32_t)-1; /* stale prefetch cannot be retained */
    cpu->excno = s->excno;
    cpu->excerr = s->excerr;
}

/* Service other WINN tasks and native PCM while a Win16 program is doing
 * long computations without API calls (e.g. synthesizing an entire WAVEHDR).
 * 8 bursts of 4096 rather than 64 keep the service interval bounded. */
#define WIN_NE_EXEC_SLICE 8u

/* What a guest must not have when it enters ring 3: IF (it gets no DOS
 * interrupt in protected mode), IOPL (it may not CLI, OUT or set IF
 * itself), NT (its IRET is no task switch) */
#define WIN_NE_RING3_CLEAR 0x7200u

/* The layout the trampoline expects: code and a writable DATA segment that
 * holds the stack. */
static int valid_entry(const win_ne_guest_image *g)
{
    if (g->info.module_flags & WIN_NE_SELF_LOADING)   /* its loader's segment: the rest later */
        return g->info.cs_index && g->info.ss_index && g->info.segment_count >= 2 &&
               g->segments[1].linear && g->segments[1].size >= 40u &&
               !(g->segments[1].flags & 1u);
    return g->info.cs_index && g->info.ss_index &&
           g->info.cs_index != g->info.ss_index &&
           g->info.segment_count >= 2 &&
           g->cs && g->ss && g->sp >= 68 &&
           (g->segments[g->info.ss_index].flags & 1u) == 1u &&
           (g->segments[g->info.cs_index].flags & 1u) == 0u &&
           g->sp <= g->segments[g->info.ss_index].size &&
           g->ip < g->segments[g->info.cs_index].size;
}

typedef struct {
    const win_cpu_snapshot *dos_context;
    win_ne_guest_api_context *api;
    uint32_t scratch_linear;
    uint32_t ring0_linear;      /* the TSS, then the ring 0 stack */
    uint32_t tss_access_linear; /* access byte of the private TSS descriptor */
    uint16_t rm_segment;
    uint16_t ring0_selector;
    void *pe;                   /* a Win32 program's: its pe_run */
    unsigned api_calls;         /* calls since the last safe scheduler yield */
} win_ne_native_gate;

/* Each protected-mode entry reloads TR. LTR marks the descriptor busy,
 * and leaving protected mode does not clear that bit. */
static void make_tss_available(const win_ne_native_gate *gate)
{
    uint8_t *access = dos_guest_linear_ptr(gate->tss_access_linear);
    *access &= (uint8_t)~0x02u;
}

/* A broken bridge is not a CPU divide exception. Record the actual
 * execution address while the transient guest CPU state still exists. */
static void context_fault(win_ne_fault *f, CPU *cpu, int flat)
{
    memset(f, 0, sizeof(*f));
    f->vector = -2;
    f->cs = cpu->ext_accessors->get_seg16(cpu, WIN_CS);
    f->ip = (uint16_t)cpu->ip;
    f->eip = cpu->ip;
    f->flat = flat;
}

const char *win_ne_dll_dir(void);       /* ne_guest.c, profile.c */

/* Win32 programs' (below; WINN_NE_EXEC_NO_PE: not, a test's) */
#ifndef WINN_NE_EXEC_NO_PE
static int invoke_pe(win_ne_native_gate *gate, CPU *cpu, uint16_t service);
#endif

void (*win_ne_trace_enter)(uint16_t service);
void (*win_ne_trace_call)(uint16_t service, uint16_t cs, uint16_t ip, uint32_t result);
void (*win_ne_trace_turn)(uint16_t cs, uint16_t ip);
int (*win_ne_busy)(void);

/* after a call, in the DOS context: time for the other tasks' turn */
static int turn_due(win_ne_native_gate *gate)
{
    int busy = win_ne_busy && win_ne_busy();
    if (++gate->api_calls < 64u && !busy)
        return 0;
    gate->api_calls = 0;
    return 1;
}

static void guest_put16(uint32_t linear, uint16_t v)
{
    uint8_t *p = (uint8_t *)dos_guest_linear_ptr(linear);
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint16_t guest_get16(uint32_t linear)
{
    const uint8_t *p = (const uint8_t *)dos_guest_linear_ptr(linear);
    return (uint16_t)(p[0] | p[1] << 8);
}

/* The ring 0 stack at the gateway's entry (CALL_SP): its return address,
 * then what called it. Through a call gate, from ring 3 (a thunk): the
 * caller's SP, SS (the CPU's stack switch); the caller's far return
 * address and its arguments are on that stack. From a DOS or the yield
 * stub (ring 0, in an interrupt from ring 3): the guest's AX, the
 * interrupt's IP, CS, FLAGS, SP, SS; from a BIOS one the vector is above
 * AX, from an exception's DX and the error code. Gives the ring 3 SS:SP, 0
 * if there is none (a frame not of these). */
enum { GW_CS = 2, GW_SP3 = 4, GW_SS3 = 6, GW_INT_CS = 8, GW_BIOS_CS = 10, GW_FAULT_CS = 12,
       GW_INT_SP3 = 4, GW_INT_SS3 = 6, GW_INT_END = 8 /* from the CS */ };
#define WIN_NE_RING0_FLOOR (WIN_NE_TSS_BYTES + 64u)

static uint16_t gateway_entry(const win_ne_native_gate *gate, uint16_t *ss3, uint16_t *sp3)
{
    uint16_t call_sp = guest_get16(gate->scratch_linear + WIN_NE_BOOT_CALL_SP_OFFSET);
    const uint32_t at = gate->ring0_linear + call_sp;
    *ss3 = *sp3 = 0;
    if (call_sp < WIN_NE_RING0_FLOOR || call_sp > WIN_NE_RING0_BYTES - GW_SS3 - 2u)
        return 0;
    const uint16_t service = gate->api ? gate->api->service : 0;
    const uint16_t cs = service == WIN_NE_SERVICE_BIOS ? GW_BIOS_CS :
                        service == WIN_NE_SERVICE_NP || service == WIN_NE_SERVICE_GP ?
                        GW_FAULT_CS : GW_INT_CS;
    if ((guest_get16(at + GW_CS) & 3u) == 3u) {
        *sp3 = guest_get16(at + GW_SP3);
        *ss3 = guest_get16(at + GW_SS3);
    } else if (call_sp <= WIN_NE_RING0_BYTES - GW_INT_END - cs &&
               (guest_get16(at + cs) & 3u) == 3u) {
        *sp3 = guest_get16(at + cs + GW_INT_SP3);
        *ss3 = guest_get16(at + cs + GW_INT_SS3);
    }
    return call_sp;
}

/* what a callback into the running program needs (win_ne_guest_api_context
 * exec) */
typedef struct {
    win_ne_native_gate gate;
    const win_ne_guest_image *g;
} ne_run;

/* OUT is now issued by guest code after switching to RM and restoring
 * the original GDTR. Save the transient RM continuation, expose the caller's
 * Win16 stack to the argument marshaller, and run native USER under the
 * original DOS CPU registers. Native modal loops may call int386() or yield.
 * Restore the transient RM gateway before returning to the interpreter. */
static int invoke_native(void *opaque, CPU *cpu, uint16_t service)
{
    win_ne_native_gate *gate = (win_ne_native_gate *)opaque;
#ifndef WINN_NE_EXEC_NO_PE
    if (gate && gate->pe)
        return invoke_pe(gate, cpu, service);
#endif
    if (!gate || !gate->api || !gate->dos_context ||
        cpu->ext_accessors->get_seg16(cpu, WIN_CS) != gate->rm_segment)
        return 0;
    if (service == WIN_NE_SERVICE_PARK && gate->api->host)
        return WINX86_SERVICE_EXIT;     /* win_ne_host_open's: there it stays */

    /* the API marshaller sees the Win16 caller's far return address at
     * SS:SP of its ring 3 stack, followed by the arguments; the gateway's
     * registers and an interrupt's frame on the ring 0 stack */
    win_ne_regs guest;
    memcpy(guest.gprx, cpu->gprx, sizeof(guest.gprx));
    const uint16_t outer = gate->api->service;          /* a callback's: that call's */
    gate->api->service = service;
    uint16_t call_sp = gateway_entry(gate, &guest.ss, &guest.gprx[regsp].r16);
    if (!call_sp) {
        gate->api->service = outer;
        return 0;
    }
    guest.frame = gate->ring0_linear + call_sp + 4u;
    guest.ds = guest_get16(guest.frame - 22u);          /* as the gateway saved it */

    win_cpu_snapshot transient;
    save_cpu(cpu, &transient);
    restore_cpu(cpu, gate->dos_context);
    int bad_before = gate->api->invalid_args;
    uint16_t from_cs = 0, from_ip = 0;
    if (win_ne_trace_call)
        win_ne_guest_caller(gate->api, &guest, &from_cs, &from_ip);
    win_trace_event("api-enter", service, ((uint32_t)from_cs << 16) | from_ip);
    if (win_ne_trace_enter)
        win_ne_trace_enter(service);
    int handled = win_ne_guest_api(gate->api, &guest, service);
    win_trace_event("api-leave", service, (uint32_t)handled);
    if (win_ne_trace_call)
        win_ne_trace_call(service, from_cs, from_ip,
                          (uint32_t)guest.gprx[regdx].r16 << 16 | guest.gprx[regax].r16);
    if (gate->api->invalid_args && !bad_before && !gate->api->invalid_call)
        gate->api->invalid_call = service;
    /* Yield only while the shared CPU is in its original DOS context. */
    if (handled == 1 && !gate->api->dead && !gate->api->exited && !gate->api->stopped &&
        turn_due(gate)) {
        if (gate->api->yield && gate->api->yield())
            gate->api->stopped = 1;
    }
    /* the segments its ring 0 code loads on the way back in memory, after
     * the other tasks' turn (their memory may have discarded them) */
    if (handled == 1)
        win_ne_vm_return(gate->api, &guest, service);
    /* a fault or an exit in a callback this call made ends the program */
    if (handled == 1 && (gate->api->dead || gate->api->exited || gate->api->stopped))
        handled = WINX86_SERVICE_EXIT;
    gate->api->service = outer;
    restore_cpu(cpu, &transient);
    cpu->gprx[regax].r16 = guest.gprx[regax].r16;
    cpu->gprx[regdx].r16 = guest.gprx[regdx].r16;
    return handled;
}

static int resume_native(void *opaque, CPU *cpu, uint16_t service)
{
    int handled = invoke_native(opaque, cpu, service);
    if (handled == 1)
        make_tss_available(opaque);
    return handled;
}

static int read_guest(void *opaque, uint32_t linear, void *dst, uint32_t bytes)
{
    (void)opaque;
    if (!dst || !win_ne_guest_mapped(linear, bytes))
        return 0;
    memcpy(dst, dos_guest_linear_ptr(linear), bytes);
    return 1;
}

/* A run that ended in the trampoline's Real Mode code after its OUT: the
 * DOS descriptor tables are back, the snapshot can be restored. A guest
 * cannot get there by an OUT of its own: it cannot load that CS. */
static int back_in_rm(CPU *cpu, const win_ne_native_gate *gate, int rc)
{
    return (rc == WINX86_OK || rc == WINX86_FAULT || rc == WINX86_BAD_SERVICE) &&
           cpu->ext_accessors->get_seg16(cpu, WIN_CS) == gate->rm_segment;
}

/* The interrupt controller's answer for the one step that takes the yield
 * vector: it puts the real callback back at once (the guest may call the
 * API in the same run, and DOS must see its own interrupts), and keeps an
 * interrupt that was pending for DOS. */
static CPU *yield_cpu;
static int yield_vector;
static int (*yield_saved)(void *);
static bool yield_pending;

static int yield_irq(void *pic)
{
    (void)pic;
    yield_cpu->cb.pic_read_irq = yield_saved;
    yield_cpu->intr = yield_pending;
    return yield_vector;
}

/* The guest has run its slice without calling the API: in its own code it
 * is in protected mode with the private IDT and takes the yield vector,
 * whose stub calls the gateway as an API call does (other tasks run, then
 * it goes on where it was). The trampoline switches modes and tables, so a
 * guest found there runs on out of it first. Returns how the run that
 * follows ends. */
static void raise_vector(CPU *cpu, int vector)
{
    yield_cpu = cpu;
    yield_vector = vector;
    yield_saved = cpu->cb.pic_read_irq;
    yield_pending = cpu->intr;
    cpu->cb.pic_read_irq = yield_irq;
    cpu->intr = true;
    cpu->ext_accessors->set_flags(cpu, 0x200u, 0); /* the stub's frame clears it */
}

static void raise_done(CPU *cpu)
{
    if (cpu->cb.pic_read_irq == yield_irq) {    /* not taken (cannot be) */
        cpu->cb.pic_read_irq = yield_saved;
        cpu->intr = yield_pending;
    }
}

static int preempt(CPU *cpu, win_ne_native_gate *gate)
{
    /* only the program's code is ring 3: WINN's own (the trampoline, the
     * stubs, the gateway) runs on to a point where it can be */
    uint16_t cs = cpu->ext_accessors->get_seg16(cpu, WIN_CS);
    if (cs == gate->rm_segment || (cs & 3u) != 3u)
        return winx86_run(cpu, resume_native, gate, 1u);
    if (win_ne_trace_turn)
        win_ne_trace_turn(cs, (uint16_t)cpu->ip);
    raise_vector(cpu, (int)WIN_NE_YIELD_VECTOR);
    int rc = winx86_run(cpu, resume_native, gate, WIN_NE_EXEC_SLICE);
    raise_done(cpu);
    return rc;
}

static int is_error_code_vector(int v)
{
    return v == 8 || (v >= 10 && v <= 14) || v == 17;
}

/* CS:IP from the exception frame at SI:DI (see win_ne_fault_make): on the
 * ring 0 stack, where the CPU puts it for a fault in ring 3 (and in ring 0) */
static void fault_where(const win_ne_guest_image *g, const win_ne_native_gate *gate,
                        CPU *cpu, win_ne_fault *f)
{
    f->vector = cpu->gprx[regbx].r16;
    f->cs = f->ip = f->segment = 0;
    f->module[0] = 0;
    f->frame_ss = cpu->gprx[regsi].r16;
    f->frame_sp = cpu->gprx[regdi].r16;
    f->frame_ring0_ss = gate->ring0_selector;
    f->frame_valid = 0;
    uint32_t sp = (uint32_t)f->frame_sp + (is_error_code_vector(f->vector) ? 2u : 0u);
    uint8_t fr[4];
    if ((f->frame_ss & ~3u) != gate->ring0_selector || sp + 4u > WIN_NE_RING0_BYTES ||
        !read_guest(NULL, gate->ring0_linear + sp, fr, 4))
        return;
    f->frame_valid = 1;
    f->ip = (uint16_t)(fr[0] | fr[1] << 8);
    f->cs = (uint16_t)(fr[2] | fr[3] << 8);
    if (is_error_code_vector(f->vector))
        win_trace_event("ne-fault-error", f->vector,
                        guest_get16(gate->ring0_linear + f->frame_sp));
    win_ne_fault_segment(g, f);
}

/* Run the guest until it ends where its CPU state can be given back: its
 * exit, its entry's or a callback's return, a fault, a call WINN has not;
 * turns for the other tasks in between. An OUT of its own in protected
 * mode ends nothing. */
static int run_guest(CPU *cpu, win_ne_native_gate *gate)
{
    make_tss_available(gate);
    uint16_t cs0 = cpu->ext_accessors->get_seg16(cpu, WIN_CS);
    win_trace_event("guest-enter", cs0, (uint16_t)cpu->ip);
    int rc = winx86_run(cpu, resume_native, gate, WIN_NE_EXEC_SLICE);
    unsigned privileged_steps = 0;
    while (!back_in_rm(cpu, gate, rc) && rc != WINX86_BAD_CONTEXT) {
        uint16_t cs = cpu->ext_accessors->get_seg16(cpu, WIN_CS);
        if (cs == gate->rm_segment || (cs & 3u) != 3u) {
            /* A guest stuck in the gateway must not monopolize core 0.
             * This path cannot yield to the WINN task scheduler. */
            if (++privileged_steps >= 65536u)
                return WINX86_BAD_CONTEXT;
        } else {
            privileged_steps = 0;
        }
        rc = preempt(cpu, gate);
    }
    return rc;
}

/* EXIT, RETURN, the private-IDT FAULT trap and a refused API call are all
 * in Real Mode with the DOS GDTR/IDTR back (TR is not: Real Mode has no use
 * for it, and every entry to protected mode loads it again). run_guest
 * ends elsewhere only when the bridge refuses the CPU, which it cannot do
 * for one it has run; and the program, in ring 3, cannot leave protected
 * mode, load tables, halt the CPU or forge the bridge's OUT itself (each a
 * #GP that ends it through the fault stub). Were the CPU anywhere else, in
 * a mode and with tables the public CPU interface cannot restore, DOS
 * could not run again. */
static int take_back(CPU *cpu, const win_ne_native_gate *gate, int rc)
{
    /* The CPU is emulated: callers restore its saved snapshot even when
     * guest code failed to return through the real-mode gateway. */
    return back_in_rm(cpu, gate, rc) ? rc : WINX86_BAD_CONTEXT;
}

/* USER calls the program's window procedure (selector:offset proc) while
 * the program waits in the gateway, in an API call or its turn's end: the
 * arguments and the return address (the callback-return stub) go below
 * the ring 3 stack it waits on, the callback entry runs it in ring 3, the
 * result comes back in Real Mode. Its calls (through the gates, ring 0)
 * go on the ring 0 stack below the gateway's frame: the TSS's SP0 and the
 * gateway's scratch words are kept around it. A fault in it ends the
 * program (dead, at its next return). */
/* the ring 3 stack the program waits on (in its innermost call) */
static const win_ne_guest_segment *guest_stack(const ne_run *run, uint16_t *ss, uint16_t *sp)
{
    const win_ne_guest_image *g = run->g;
    if (!gateway_entry(&run->gate, ss, sp))
        return NULL;
    for (uint16_t i = 1; i <= g->info.segment_count; i++)
        if ((g->segments[i].flags & 1u) && g->segments[i].linear &&
            (g->segments[i].selector & ~3u) == (*ss & ~3u))
            return &g->segments[i];
    for (unsigned i = 0; i < WIN_NE_GUEST_GLOBALS; i++)   /* a stack of its own (a loader's) */
        if (g->globals[i].linear && (g->globals[i].flags & 1u) &&
            !(g->globals[i].flags & WIN_NE_GUEST_ALIAS) &&
            (g->globals[i].selector & ~3u) == (*ss & ~3u))
            return &g->globals[i];
    return NULL;
}

uint32_t win_ne_blob_far(win_ne_guest_api_context *ctx, uint16_t len)
{
    ne_run *run = ctx ? (ne_run *)ctx->exec : NULL;
    uint16_t ss, sp;
    if (!run || !guest_stack(run, &ss, &sp))
        return 0;
    return (uint32_t)ss << 16 | (uint16_t)((sp - len) & ~1u);
}

uint32_t win_ne_callback(win_ne_guest_api_context *ctx, uint32_t proc, uint16_t hwnd,
                         uint16_t msg, uint16_t wp, uint32_t lp)
{
    const uint16_t words[5] = { hwnd, msg, wp, (uint16_t)(lp >> 16), (uint16_t)lp };
    return win_ne_call(ctx, proc, words, 5, NULL, 0);
}

static uint32_t call_with(win_ne_guest_api_context *ctx, uint32_t proc, const uint16_t *words,
                          int n, void *blob, uint16_t len, uint16_t ds, uint16_t di, uint16_t cx);

uint32_t win_ne_call(win_ne_guest_api_context *ctx, uint32_t proc, const uint16_t *words,
                     int n, void *blob, uint16_t len)
{
    return call_with(ctx, proc, words, n, blob, len, 0, 0, 0);
}

uint32_t win_ne_call_ds(win_ne_guest_api_context *ctx, uint32_t proc, const uint16_t *words,
                        int n, uint16_t ds)
{
    return call_with(ctx, proc, words, n, NULL, 0, ds, 0, 0);
}

/* The DLLs loaded and not yet started: their entries (LibEntry: DS its
 * DGROUP, DI its instance, CX its local heap's size), those they need
 * first. One that refuses (AX 0) stays loaded, as nothing undoes it. */
void win_ne_dll_init(win_ne_guest_api_context *ctx)
{
    win_ne_guest_image *g = ctx ? (win_ne_guest_image *)ctx->image : NULL;
    for (unsigned round = 0; g && round < WIN_NE_GUEST_DLLS; round++) {
        int next = -1;
        for (int i = 0; i < g->dll_count; i++)
            if (g->dlls[i].count && !g->dlls[i].initialized &&
                (next < 0 || g->dlls[i].order < g->dlls[next].order))
                next = i;
        if (next < 0)
            return;
        win_ne_guest_dll *d = &g->dlls[next];
        d->initialized = 1;
        uint16_t inst = win_ne_guest_dll_instance(g, next);
        if (d->cs)
            call_with(ctx, (uint32_t)d->cs << 16 | d->ip, NULL, 0, NULL, 0, inst, inst,
                      d->heap_size);
    }
}

static uint32_t call_with(win_ne_guest_api_context *ctx, uint32_t proc, const uint16_t *words,
                          int n, void *blob, uint16_t len, uint16_t ds, uint16_t di, uint16_t cx)
{
    PC *pc = get_PC();
    ne_run *run = ctx ? (ne_run *)ctx->exec : NULL;
    /* a procedure of selector 0 (CallWindowProc(NULL, ...)): none to call */
    if (!pc || !pc->cpu || !run || ctx->dead || ctx->exited || ctx->stopped || n < 0 || n > 16 ||
        !(proc >> 16))
        return 0;
    CPU *cpu = pc->cpu;
    const win_ne_guest_image *g = run->g;
    const uint32_t boot = run->gate.scratch_linear;
    const uint32_t thunks = g->thunk_linear;
    const uint32_t tss = run->gate.ring0_linear;
    uint16_t ss, top;
    const win_ne_guest_segment *stack = guest_stack(run, &ss, &top);
    uint16_t at = (uint16_t)((top - len) & ~1u), args = (uint16_t)(at - 2u * (unsigned)n);
    uint16_t sp = (uint16_t)(args - 4u);
    /* the ring 0 stack below the gateway's frame: room for the procedure's
     * calls (a gate's and an interrupt's frame, the gateway's registers,
     * an exception's) and theirs */
    uint16_t r0sp = guest_get16(boot + WIN_NE_BOOT_PM_SP_OFFSET);
    if (!stack || sp < 64u || sp > args || at > top || top > stack->size ||
        r0sp < WIN_NE_RING0_FLOOR + 64u || r0sp > WIN_NE_RING0_BYTES)
        return 0;
    /* the procedure's segment in memory: ring 0 code goes there (a far
     * return to ring 3), where a #NP could not be taken */
    win_ne_guest_present((win_ne_guest_image *)g, (uint16_t)(proc >> 16));
    uint8_t scratch[WIN_NE_BOOT_SCRATCH_BYTES];
    memcpy(scratch, dos_guest_linear_ptr(boot + WIN_NE_BOOT_SCRATCH_OFFSET), sizeof(scratch));
    const uint16_t sp0 = guest_get16(tss + 2u);
    /* the blob above the arguments, PASCAL: the first word pushed highest;
     * below them the return address, the callback-return stub */
    if (len)
        memcpy(dos_guest_linear_ptr(stack->linear + at), blob, len);
    for (int i = 0; i < n; i++)
        guest_put16(stack->linear + args + 2u * (unsigned)(n - 1 - i), words[i]);
    guest_put16(stack->linear + sp, (uint16_t)WIN_NE_CBRET_STUB_OFFSET);
    guest_put16(stack->linear + sp + 2u, g->thunk3_selector);
    guest_put16(thunks + WIN_NE_CB_PROC_OFFSET, (uint16_t)proc);
    guest_put16(thunks + WIN_NE_CB_PROC_OFFSET + 2, (uint16_t)(proc >> 16));
    guest_put16(thunks + WIN_NE_CB_SS_OFFSET, ss);
    guest_put16(thunks + WIN_NE_CB_SP_OFFSET, sp);
    guest_put16(thunks + WIN_NE_CB_DS_OFFSET, ds ? ds :
                g->segments[g->info.auto_data ? g->info.auto_data : g->info.ss_index].selector);
    guest_put16(thunks + WIN_NE_CB_DI_OFFSET, di);
    guest_put16(thunks + WIN_NE_CB_CX_OFFSET, cx);
    guest_put16(thunks + WIN_NE_CB_R0SP_OFFSET, r0sp);
    guest_put16(tss + 2u, r0sp);

    win_trace_event("callback-start", proc, (uint16_t)n);
    win_cpu_snapshot here;
    save_cpu(cpu, &here);
    win_ne_native_gate gate = run->gate;
    gate.dos_context = &here;
    cpu->ext_accessors->set_flags(cpu, 0, WIN_NE_RING3_CLEAR);
    cpu->ext_accessors->set_seg16(cpu, WIN_FS, 0);  /* (the gateway keeps them) */
    cpu->ext_accessors->set_seg16(cpu, WIN_GS, 0);
    cpu->ext_accessors->set_seg16(cpu, WIN_CS, run->gate.rm_segment);
    cpu->ip = cpu->next_ip = WIN_NE_CALLBACK_OFFSET - WIN_NE_BOOT_OFFSET;
    cpu->prefetch_base = (uint32_t)-1;
    int rc = take_back(cpu, &gate, run_guest(cpu, &gate));
    uint32_t result = 0;
    if (rc == WINX86_BAD_CONTEXT) {
        ctx->dead = 1;
        context_fault(&ctx->fault, cpu, 0);
    } else if (rc == WINX86_FAULT) {
        fault_where(g, &gate, cpu, &ctx->fault);
        ctx->dead = 1;
    } else if (rc == WINX86_OK && !ctx->exited && !ctx->stopped) {
        result = ((uint32_t)cpu->gprx[regcx].r16 << 16) | cpu->gprx[regbx].r16;
    } else if (rc == WINX86_BAD_SERVICE) {
        ctx->dead = 1;                  /* a call WINN has not, in the procedure */
        ctx->dead_call = 1;
    }
    win_trace_event("callback-end", proc, (uint32_t)rc);
    restore_cpu(cpu, &here);
    guest_put16(tss + 2u, sp0);
    memcpy(dos_guest_linear_ptr(boot + WIN_NE_BOOT_SCRATCH_OFFSET), scratch, sizeof(scratch));
    if (len)                            /* what the procedure left in it */
        memcpy(blob, dos_guest_linear_ptr(stack->linear + at), len);
    return result;
}

/* The PSP: INT 20h at 0 as in DOS, the command line at 81h, its length
 * at 80h, ending with a NUL (Windows) */
static int write_psp(const win_ne_guest_image *g, const char *cmdline)
{
    uint8_t psp[WIN_NE_GUEST_PSP_BYTES];
    memset(psp, 0, sizeof(psp));
    psp[0] = 0xcd;
    psp[1] = 0x20;
    size_t n = cmdline ? strlen(cmdline) : 0;
    if (n > 125)
        n = 125;
    psp[0x80] = (uint8_t)n;
    if (n)
        memcpy(psp + 0x81, cmdline, n);
    return g->io.write(g->opaque, g->psp.linear, psp, sizeof(psp));
}

/* the emulated CPU, one that can run Win16 programs (a 386, stepped from
 * here); NULL: none */
static CPU *guest_cpu(void)
{
    PC *pc = get_PC();
    CPU *cpu = pc ? pc->cpu : NULL;
    if (!cpu || cpu->gen < 3 || !cpu->ext_accessors ||
        !cpu->ext_accessors->step || !cpu->ext_accessors->get_seg16 ||
        !cpu->ext_accessors->set_seg16 || !cpu->ext_accessors->get_flags ||
        !cpu->ext_accessors->set_flags)
        return NULL;
    /* The coprocessor (GetWinFlags says there is one; WIN87EM's programs
     * use its instructions): the emulator's own, on from now on if the
     * configuration had it off */
    if (!cpu->fpu && cpu->ext_accessors->enable_fpu)
        cpu->ext_accessors->enable_fpu(cpu);
    return cpu;
}

/* What the image needs to run, into its thunk segment and its PSP: the TSS,
 * the trampoline, the stubs, the IDT; the entry's return address on its
 * stack (the exit stub). self: a self-loading program's entry. 0: failed */
static int stage(const win_ne_guest_image *g, const win_ne_boot_args *args,
                 const win_ne_guest_segment *stack, const char *cmdline, int self)
{
    typedef struct {
        uint8_t boot[WIN_NE_BOOT_CAPACITY], tss[WIN_NE_TSS_BYTES], idt[WIN_NE_FAULT_IDT_BYTES],
                code[WIN_NE_FAULT_CODE_BYTES], dos[WIN_NE_DOS_STUB_BYTES];
    } stage_buffers;                    /* (not on the task's stack: what opens a codec has
                                         * its caller's frames there) */
    stage_buffers *b = (stage_buffers *)calloc(1, sizeof(*b));
    if (!b)
        return 0;
    /* the TSS: ring 0's stack (SS0:SP0) the CPU switches to, the whole
     * ring 0 area; nothing else of it is used (no task switch) */
    b->tss[2] = (uint8_t)WIN_NE_RING0_BYTES;
    b->tss[3] = (uint8_t)(WIN_NE_RING0_BYTES >> 8);
    b->tss[4] = (uint8_t)g->ring0_selector;
    b->tss[5] = (uint8_t)(g->ring0_selector >> 8);
    const uint8_t exit_ret[4] = {
        (uint8_t)WIN_NE_EXIT_STUB_OFFSET, (uint8_t)(WIN_NE_EXIT_STUB_OFFSET >> 8),
        (uint8_t)g->thunk3_selector, (uint8_t)(g->thunk3_selector >> 8)
    };
    const struct { uint32_t linear; const void *data; uint32_t bytes; } part[] = {
        { g->thunk_linear + WIN_NE_RING0_OFFSET, b->tss, sizeof(b->tss) },
        { stack->linear + args->ne_sp, exit_ret, sizeof(exit_ret) },
        { g->thunk_linear + WIN_NE_BOOT_OFFSET, b->boot, sizeof(b->boot) },
        { g->thunk_linear + WIN_NE_DOS_STUB_OFFSET, b->dos, sizeof(b->dos) },
        { g->thunk_linear + WIN_NE_FAULT_IDT_OFFSET, b->idt, sizeof(b->idt) },
        { g->thunk_linear + WIN_NE_FAULT_CODE_OFFSET, b->code, sizeof(b->code) },
    };
    int ok = win_ne_boot_make(b->boot, sizeof(b->boot), args) &&
             win_ne_fault_make(b->idt, b->code, args) && win_ne_dos_make(b->dos, args) &&
             (!self || win_ne_selfload_make(b->dos, g->api_gate)) && write_psp(g, cmdline);
    for (unsigned i = 0; ok && i < sizeof(part) / sizeof(part[0]); i++)
        ok = g->io.write(g->opaque, part[i].linear, part[i].data, part[i].bytes);
    free(b);
    if (ok && g->io.code)
        g->io.code(g->opaque);
    return ok;
}

/* its gateway's state, and the CPU at its start (Real Mode, the
 * trampoline): the DOS context, kept in old, is the caller's to restore */
static ne_run enter(CPU *cpu, const win_ne_guest_image *g, const win_ne_boot_args *args,
                    win_ne_guest_api_context *api, win_cpu_snapshot *old)
{
    save_cpu(cpu, old);
    /* No device ticks are needed during this tiny guest transaction.
     * Interrupts must not enter the PM guest without a protected-mode IDT. */
    cpu->ext_accessors->set_flags(cpu, 0, WIN_NE_RING3_CLEAR);
    cpu->ext_accessors->set_seg16(cpu, WIN_FS, 0);  /* (the gateway keeps them) */
    cpu->ext_accessors->set_seg16(cpu, WIN_GS, 0);
    cpu->ext_accessors->set_seg16(cpu, WIN_CS, args->rm_segment);
    cpu->ip = cpu->next_ip = 0;
    cpu->prefetch_base = (uint32_t)-1;
    memset(api, 0, sizeof(*api));
    api->virtual_if = 1;  /* new Win16 task starts with virtual IRQs enabled */
    api->image = g;
    api->read = read_guest;
    ne_run run = {
        .gate = { .dos_context = old, .api = api,
                  .scratch_linear = g->thunk_linear + WIN_NE_BOOT_OFFSET,
                  .ring0_linear = g->thunk_linear + WIN_NE_RING0_OFFSET,
                  .tss_access_linear = g->gdt_linear + g->tss_selector + 5u,
                  .rm_segment = args->rm_segment,
                  .ring0_selector = g->ring0_selector },
        .g = g
    };
    return run;
}

/* the program run, its image (large: not on the task's stack) given */
static int execute(win_ne_guest_image *gp, const char *path, const char *cmdline, int show,
                   int (*yield)(void), win_ne_result *r)
{
    win_ne_result none;
    if (!r)
        r = &none;
    memset(r, 0, sizeof(*r));
    CPU *cpu = guest_cpu();
    if (!cpu)
        return WIN_NE_EXEC_BAD_CPU;

    int rc = win_ne_guest_load(path, gp, win_ne_guest_dos_io(), NULL);
    if (rc)
        return rc;
    if (!valid_entry(gp)) {
        rc = WIN_NE_EXEC_BAD_ENTRY;
        goto done;
    }

    /* the entry's return address on its stack: the exit stub (ring 3); a
     * self-loading program's entry the stub calling its loader, on a
     * stack of its own (64K less 256 bytes, as Windows gives it) */
    const int self = !!(gp->info.module_flags & WIN_NE_SELF_LOADING);
    if (self && !(gp->loader_stack = win_ne_guest_global_alloc(gp, 0xff00u))) {
        rc = WIN_NE_NO_MEMORY;
        goto done;
    }
    const uint16_t sp = (uint16_t)((self ? 0xff00u : gp->sp) - 4u);
    win_ne_boot_args args = {
        .rm_segment = (uint16_t)((gp->thunk_linear + WIN_NE_BOOT_OFFSET) >> 4),
        .pm_segment = gp->thunk_selector,
        .ne_cs = self ? gp->thunk3_selector : gp->cs,
        .ne_ip = self ? (uint16_t)WIN_NE_SELFLOAD_OFFSET : gp->ip,
        .ne_ss = self ? gp->loader_stack : gp->ss, .ne_sp = sp,
        .gdt_limit = gp->gdt_limit, .gdt_linear = gp->gdt_linear,
        .tss = gp->tss_selector, .ring0 = gp->ring0_selector,
        .exit_gate = gp->exit_gate, .cbret_gate = gp->cbret_gate
    };
    if (!stage(gp, &args, self ? win_ne_guest_global(gp, gp->loader_stack) :
                                 &gp->segments[gp->info.ss_index], cmdline, self)) {
        rc = WIN_NE_EXEC_BAD_BOOT;
        goto done;
    }

    win_cpu_snapshot old;
    win_ne_guest_api_context api;
    ne_run run = enter(cpu, gp, &args, &api, &old);
    api.path = path;
    api.show = show;
    api.yield = yield;
    api.exec = &run;
    win_ne_user_start(&api);
    rc = take_back(cpu, &run.gate, run_guest(cpu, &run.gate));
    if (rc == WINX86_BAD_CONTEXT) {
        api.dead = 1;
        context_fault(&api.fault, cpu, 0);
    }

    const uint32_t result = ((uint32_t)cpu->gprx[regcx].r16 << 16) |
                             cpu->gprx[regbx].r16;
    /* a call WINN has not (or refused) in a procedure it called: as one
     * of the program's own, not a fault */
    if (rc != WINX86_FAULT && api.dead_call)
        rc = WINX86_BAD_SERVICE;
    int guest_fault = rc == WINX86_FAULT || (api.dead && !api.dead_call);
    if (rc == WINX86_FAULT)
        fault_where(gp, &run.gate, cpu, &r->fault);
    else if (api.dead)
        r->fault = api.fault;           /* in a callback */
    restore_cpu(cpu, &old);
    win_ne_user_end(&api);
    r->exited = api.exited;
    r->stopped = api.stopped;
    r->value = api.exited ? api.exit_code : guest_fault ? 0 : result;
    r->unsupported = api.unsupported;
    memcpy(r->undefined, api.undefined, sizeof(r->undefined));
    r->invalid_call = api.invalid_call;
    rc = guest_fault ? WIN_NE_EXEC_FAULT :
         rc == WINX86_BAD_SERVICE && api.unsupported ? WIN_NE_EXEC_UNSUPPORTED :
         rc == WINX86_BAD_SERVICE || api.invalid_args ? WIN_NE_EXEC_BAD_ARGS : WIN_NE_OK;
done:
    win_ne_guest_release(gp);
    return rc;
}

int win_ne_execute(const char *path, const char *cmdline, int show, int (*yield)(void),
                   win_ne_result *r)
{
    win_ne_guest_image *g = (win_ne_guest_image *)malloc(sizeof(*g));
    if (!g)
        return WIN_NE_NO_MEMORY;
    int rc = execute(g, path, cmdline, show, yield, r);
    free(g);
    return rc;
}

/* A guest without a program: its entry a thunk of WIN_NE_SERVICE_PARK, a
 * call it does not come back from; it is then as a program that waits in an
 * API call, so procedures in its memory (a DLL's) can be called, from any
 * task's native code (call_with keeps the CPU's DOS context itself). It has
 * no turns of its own (yield NULL): what it runs ends first. */
typedef struct {
    win_ne_guest_api_context api;       /* first: the handle */
    win_ne_guest_image g;
    ne_run run;
    char path[128];
} ne_host;

win_ne_guest_api_context *win_ne_host_open(void)
{
    CPU *cpu = guest_cpu();
    ne_host *h = cpu ? (ne_host *)calloc(1, sizeof(*h)) : NULL;
    if (!h)
        return NULL;
    win_ne_guest_image *g = &h->g;
    if (win_ne_guest_load(NULL, g, win_ne_guest_dos_io(), NULL)) {
        free(h);
        return NULL;
    }
    /* its "program's" directory, where its DLLs are looked for: Windows' */
    const char *dir = win_ne_dll_dir();
    size_t n = dir ? strlen(dir) : 0;
    if (n && n + 10 < sizeof(h->path)) {
        memcpy(h->path, dir, n);
        if (dir[n - 1] != '\\' && dir[n - 1] != '/')
            h->path[n++] = strchr(dir, '/') ? '/' : '\\';
    } else {
        n = 0;
    }
    memcpy(h->path + n, "WINN.EXE", 9);
    memcpy(g->path, h->path, n + 9);
    const uint32_t entry = win_ne_guest_thunk(g, WIN_NE_SERVICE_PARK);
    win_ne_boot_args args = {
        .rm_segment = (uint16_t)((g->thunk_linear + WIN_NE_BOOT_OFFSET) >> 4),
        .pm_segment = g->thunk_selector,
        .ne_cs = (uint16_t)(entry >> 16), .ne_ip = (uint16_t)entry,
        .ne_ss = g->ss, .ne_sp = (uint16_t)(g->sp - 4u),
        .gdt_limit = g->gdt_limit, .gdt_linear = g->gdt_linear,
        .tss = g->tss_selector, .ring0 = g->ring0_selector,
        .exit_gate = g->exit_gate, .cbret_gate = g->cbret_gate
    };
    if (entry && stage(g, &args, &g->segments[g->info.ss_index], "", 0)) {
        win_cpu_snapshot old;
        h->run = enter(cpu, g, &args, &h->api, &old);
        h->api.path = h->path;
        h->api.host = 1;
        h->api.exec = &h->run;
        win_ne_user_start(&h->api);
        int rc = take_back(cpu, &h->run.gate, run_guest(cpu, &h->run.gate));
        restore_cpu(cpu, &old);
        h->run.gate.dos_context = NULL;     /* each call's own from now on */
        if (rc == WINX86_OK && h->api.user)
            return &h->api;
        win_ne_user_end(&h->api);
    }
    win_ne_guest_release(g);
    free(h);
    return NULL;
}

void win_ne_host_close(win_ne_guest_api_context *ctx)
{
    ne_host *h = (ne_host *)ctx;
    if (!h)
        return;
    win_ne_user_end(ctx);
    win_ne_guest_release(&h->g);
    free(h);
}
#endif

/* ---------------------------------------------------------------- Win32 */

#if (defined(__arm__) || defined(__thumb__) || defined(WINN_NE_HOST)) && !defined(WINN_NE_EXEC_NO_PE)
#include "pe_int.h"

/* a Win32 program running: its gateway, image, state */
typedef struct {
    win_ne_native_gate gate;
    win_pe_image *img;
    win_pe_ctx *ctx;
} pe_run;

static uint32_t guest_get32(uint32_t linear)
{
    return guest_get16(linear) | (uint32_t)guest_get16(linear + 2u) << 16;
}

static void guest_put32(uint32_t linear, uint32_t v)
{
    guest_put16(linear, (uint16_t)v);
    guest_put16(linear + 2u, (uint16_t)(v >> 16));
}

/* The ring 0 stack at the gateway's entry, 32-bit: its return address
 * (EIP, CS), then through a 386 call gate from ring 3 (a thunk) the
 * caller's ESP, SS; from the yield stub (ring 0) the guest's EAX, the
 * interrupt's EIP, CS, EFLAGS, ESP, SS. Gives the ring 3 ESP, the place
 * of EFLAGS (0: a call), 0 if neither. */
enum { G32_CS = 4, G32_ESP3 = 8, G32_INT_CS = 16, G32_INT_FLAGS = 20, G32_INT_ESP3 = 24,
       G32_INT_END = 32 };

static uint16_t gateway_entry32(const win_ne_native_gate *gate, uint32_t *esp3, uint32_t *flags)
{
    uint16_t call_sp = guest_get16(gate->scratch_linear + WIN_NE_BOOT_CALL_SP_OFFSET);
    const uint32_t at = gate->ring0_linear + call_sp;
    *esp3 = 0;
    if (flags)
        *flags = 0;
    if (call_sp < WIN_NE_RING0_FLOOR || call_sp > WIN_NE_RING0_BYTES - G32_ESP3 - 8u)
        return 0;
    if ((guest_get16(at + G32_CS) & 3u) == 3u) {
        *esp3 = guest_get32(at + G32_ESP3);
    } else if (call_sp <= WIN_NE_RING0_BYTES - G32_INT_END &&
               (guest_get16(at + G32_INT_CS) & 3u) == 3u) {
        *esp3 = guest_get32(at + G32_INT_ESP3);
        if (flags)
            *flags = at + G32_INT_FLAGS;
    } else {
        return 0;
    }
    return call_sp;
}

/* the thread's registers at the gateway's entry (the guest's but EAX, the
 * low word of EDX: the gateway's PUSHA has them, ring 0 SP's) */
static void pe_regs(const win_ne_native_gate *gate, CPU *cpu, win_pe_regs *r)
{
    uint16_t pm_sp = guest_get16(gate->scratch_linear + WIN_NE_BOOT_PM_SP_OFFSET);
    r->ebx = cpu->gprx[regbx].r32;
    r->ecx = cpu->gprx[regcx].r32;
    r->esi = cpu->gprx[regsi].r32;
    r->edi = cpu->gprx[regdi].r32;
    r->ebp = cpu->gprx[regbp].r32;
    /* GS, FS, FLAGS, ES, DS, then PUSHA's DI SI BP SP BX DX CX AX */
    r->edx = (cpu->gprx[regdx].r32 & 0xffff0000u) |
             guest_get16(gate->ring0_linear + pm_sp + 20u);
}

/* an exception of the program's (the fault stubs' service): its handlers
 * get it, the frame IRETD's to its dispatcher (one dword up, see
 * win_ne_fault_make); 0 not a ring 3 one */
static int pe_exception(pe_run *run, CPU *cpu)
{
    win_ne_native_gate *gate = &run->gate;
    uint16_t call_sp = guest_get16(gate->scratch_linear + WIN_NE_BOOT_CALL_SP_OFFSET);
    /* the gateway's return, EAX, the vector, (the error code,) the frame */
    if (call_sp < WIN_NE_RING0_FLOOR || call_sp > WIN_NE_RING0_BYTES - 36u)
        return 0;
    const uint32_t at = gate->ring0_linear + call_sp;
    int vector = (int)guest_get32(at + 12u);
    const unsigned err = is_error_code_vector(vector) ? 4u : 0u;
    const uint32_t f = at + 16u + err;
    if (call_sp + 36u + err > WIN_NE_RING0_BYTES || (guest_get16(f + 4u) & 3u) != 3u)
        return 0;
    win_pe_regs r;
    pe_regs(gate, cpu, &r);
    r.eax = guest_get32(at + 8u);
    r.eip = guest_get32(f);
    r.eflags = guest_get32(f + 8u);
    r.esp = guest_get32(f + 12u);
    const uint32_t cs = guest_get32(f + 4u), ss = guest_get32(f + 16u);
    const uint8_t *op = vector == 3 ? (const uint8_t *)win_pe_ptr(run->img, r.eip - 1u, 1) : NULL;
    if (op && *op == 0xcc)
        r.eip--;                            /* INT 3 (a trap): its own address, as NT has it */
    win_trace_event("pe-exception", (uint32_t)vector, r.eip);
    win_cpu_snapshot transient;
    save_cpu(cpu, &transient);
    restore_cpu(cpu, gate->dos_context);
    uint32_t params[2], n, eip, esp;
    uint32_t code = win_pe_fault_code(run->ctx, vector, r.eip, params, &n);
    int rc = win_pe_exception(run->ctx, &r, vector, code, 0, n, params, &eip, &esp);
    restore_cpu(cpu, &transient);
    if (rc != 1)
        return rc;
    guest_put32(at + 16u, eip);
    guest_put32(at + 20u, cs);
    guest_put32(at + 24u, r.eflags & ~0x100u);
    guest_put32(at + 28u, esp);
    guest_put32(at + 32u, ss);
    return 1;
}

/* RaiseException(code, flags, n, arguments): as an exception where its
 * call returns to; its return the dispatcher's start */
static int pe_raise(pe_run *run, CPU *cpu, uint32_t esp3)
{
    win_ne_native_gate *gate = &run->gate;
    uint16_t call_sp = guest_get16(gate->scratch_linear + WIN_NE_BOOT_CALL_SP_OFFSET);
    const uint32_t at = gate->ring0_linear + call_sp;
    win_pe_ctx *ctx = run->ctx;
    const uint8_t *s = (const uint8_t *)win_pe_ptr(run->img, esp3, 20);
    if (!s)
        return 0;
    win_pe_regs r;
    pe_regs(gate, cpu, &r);
    r.eax = 0;
    r.eip = pe_rd32(s);
    r.eflags = 0x202u;
    r.esp = esp3 + 20u;
    uint32_t params[15], n = pe_rd32(s + 12);
    if (n > 15)
        n = 15;
    const uint8_t *p = n ? (const uint8_t *)win_pe_ptr(run->img, pe_rd32(s + 16), 4u * n) : NULL;
    for (uint32_t i = 0; i < n; i++)
        params[i] = p ? pe_rd32(p + 4 * i) : 0;
    win_trace_event("pe-raise", pe_rd32(s + 4), r.eip);
    win_cpu_snapshot transient;
    save_cpu(cpu, &transient);
    restore_cpu(cpu, gate->dos_context);
    uint32_t eip, esp;
    int rc = win_pe_exception(ctx, &r, -1, pe_rd32(s + 4), pe_rd32(s + 8) & 1u, n, params, &eip,
                              &esp);
    restore_cpu(cpu, &transient);
    if (rc != 1)
        return rc;
    guest_put32(at, eip);                   /* the gate's o32 RETF: EIP, CS, ESP, SS */
    guest_put32(at + G32_ESP3, esp);
    return 1;
}

static int invoke_pe(win_ne_native_gate *gate, CPU *cpu, uint16_t service)
{
    pe_run *run = (pe_run *)gate->pe;
    if (!gate->dos_context || cpu->ext_accessors->get_seg16(cpu, WIN_CS) != gate->rm_segment)
        return 0;
    win_pe_ctx *ctx = run->ctx;
    if (service == WIN_PE_SERVICE_EXCEPTION) {
        int rc = pe_exception(run, cpu);
        return rc == 1 && (ctx->dead || ctx->exited || ctx->stopped) ? WINX86_SERVICE_EXIT : rc;
    }
    uint32_t esp3, flags;
    if (!gateway_entry32(gate, &esp3, &flags))
        return 0;
    if (service == PEF_RaiseException && !flags) {
        int rc = pe_raise(run, cpu, esp3);
        return rc == 1 && (ctx->dead || ctx->exited || ctx->stopped) ? WINX86_SERVICE_EXIT : rc;
    }
    if (service == WIN_PE_SERVICE_YIELD) {
        /* the yield vector: the interrupt's EFLAGS without IF (set to take
         * it); EAX the stub keeps */
        if (!flags)
            return 0;
        guest_put16(flags, (uint16_t)(guest_get16(flags) & ~0x200u));
        win_cpu_snapshot transient;
        save_cpu(cpu, &transient);
        restore_cpu(cpu, gate->dos_context);
        int stop = ctx->yield && ctx->yield();
        restore_cpu(cpu, &transient);
        if (stop) {
            ctx->stopped = 1;
            return WINX86_SERVICE_EXIT;
        }
        return 1;
    }
    if (flags)
        return 0;                       /* a call is no interrupt */
    win_cpu_snapshot transient;
    save_cpu(cpu, &transient);
    restore_cpu(cpu, gate->dos_context);
    uint32_t eax = 0;
    int bad_before = ctx->invalid_args;
    int handled = win_pe_api(ctx, esp3, service, &eax);
    if (win_ne_trace_call) {
        const uint8_t *ret = (const uint8_t *)win_pe_ptr(run->img, esp3, 4);
        win_ne_trace_call(service, run->img->code_selector, ret ? pe_rd16(ret) : 0, eax);
    }
    if (ctx->invalid_args && !bad_before && !ctx->invalid_call)
        ctx->invalid_call = service;
    if (handled == 1 && !ctx->dead && !ctx->exited && !ctx->stopped &&
        turn_due(gate)) {
        if (ctx->yield && ctx->yield())
            ctx->stopped = 1;
    }
    if (handled == 1 && (ctx->dead || ctx->exited || ctx->stopped))
        handled = WINX86_SERVICE_EXIT;
    restore_cpu(cpu, &transient);
    cpu->gprx[regax].r16 = (uint16_t)eax;
    cpu->gprx[regdx].r16 = (uint16_t)(eax >> 16);
    return handled;
}

/* CS:EIP of a fault in a Win32 program: the 386 exception frame at SI:DI
 * (its error code first for those with one) */
static void pe_fault_where(const pe_run *run, CPU *cpu, win_ne_fault *f)
{
    f->vector = cpu->gprx[regbx].r16;
    f->cs = f->ip = f->segment = 0;
    f->eip = 0;
    f->module[0] = 0;
    uint32_t sp = cpu->gprx[regdi].r16 + (is_error_code_vector(f->vector) ? 4u : 0u);
    uint8_t fr[8];
    if ((cpu->gprx[regsi].r16 & ~3u) != run->gate.ring0_selector || sp + 8u > WIN_NE_RING0_BYTES ||
        !read_guest(NULL, run->gate.ring0_linear + sp, fr, 8))
        return;
    f->eip = pe_rd32(fr);
    f->cs = pe_rd16(fr + 4);
    f->ip = (uint16_t)f->eip;
    f->flat = 1;
    int m = win_pe_module_of(run->img, f->eip);
    if (m >= 0) {
        memcpy(f->module, run->img->mod[m].name, sizeof(f->module));
        f->eip -= run->img->mod[m].base;
        f->segment = (uint16_t)(m + 1);
    }
}

uint32_t win_pe_blob(win_pe_ctx *ctx, uint32_t len)
{
    pe_run *run = ctx ? (pe_run *)ctx->exec : NULL;
    uint32_t top;
    if (!run || !gateway_entry32(&run->gate, &top, NULL))
        return 0;
    return (top - len) & ~3u;
}

uint32_t win_pe_call(win_pe_ctx *ctx, uint32_t proc, const uint32_t *args, int n, void *blob,
                     uint32_t len, uint32_t *blob_at)
{
    PC *pc = get_PC();
    pe_run *run = ctx ? (pe_run *)ctx->exec : NULL;
    if (!pc || !pc->cpu || !run || ctx->dead || ctx->exited || ctx->stopped || n < 0 || n > 16 ||
        len > 0x8000u)
        return 0;
    CPU *cpu = pc->cpu;
    win_pe_image *img = run->img;
    const uint32_t boot = run->gate.scratch_linear;
    const uint32_t thunks = img->thunk_linear;
    const uint32_t tss = run->gate.ring0_linear;
    uint32_t top;
    if (!gateway_entry32(&run->gate, &top, NULL))
        return 0;
    uint32_t at = (top - len) & ~3u, argp = at - 4u * (uint32_t)n, esp = argp - 4u;
    uint16_t r0sp = guest_get16(boot + WIN_NE_BOOT_PM_SP_OFFSET);
    uint8_t *stack = (uint8_t *)win_pe_ptr(img, esp, top - esp);
    if (!stack || esp < img->stack_lo + 256u || top > img->stack_top ||
        r0sp < WIN_NE_RING0_FLOOR + 96u || r0sp > WIN_NE_RING0_BYTES)
        return 0;
    if (blob_at)
        *blob_at = at;
    uint8_t scratch[WIN_NE_BOOT_SCRATCH_BYTES];
    memcpy(scratch, dos_guest_linear_ptr(boot + WIN_NE_BOOT_SCRATCH_OFFSET), sizeof(scratch));
    const uint16_t sp0 = guest_get16(tss + 2u);
    if (len)
        memcpy(stack + (at - esp), blob, len);
    for (int i = 0; i < n; i++)             /* stdcall: the first lowest */
        pe_wr32(stack + 4 + 4 * i, args[i]);
    pe_wr32(stack, thunks + WIN_NE_CBRET_STUB_OFFSET - img->flat);
    uint8_t *words = (uint8_t *)dos_guest_linear_ptr(thunks);
    pe_wr32(words + WIN_NE_CB_PROC_OFFSET, proc);
    pe_wr32(words + WIN_NE_CB_ESP_OFFSET, esp);
    pe_wr16(words + WIN_NE_CB_R0SP_OFFSET, r0sp);
    guest_put16(tss + 2u, r0sp);

    win_cpu_snapshot here;
    save_cpu(cpu, &here);
    pe_run inner = *run;
    inner.gate.dos_context = &here;
    inner.gate.pe = &inner;
    cpu->ext_accessors->set_flags(cpu, 0, WIN_NE_RING3_CLEAR);
    cpu->ext_accessors->set_seg16(cpu, WIN_FS, 0);  /* (the gateway keeps them) */
    cpu->ext_accessors->set_seg16(cpu, WIN_GS, 0);
    cpu->ext_accessors->set_seg16(cpu, WIN_CS, run->gate.rm_segment);
    cpu->ip = cpu->next_ip = WIN_NE_CALLBACK_OFFSET - WIN_NE_BOOT_OFFSET;
    cpu->prefetch_base = (uint32_t)-1;
    int rc = take_back(cpu, &inner.gate, run_guest(cpu, &inner.gate));
    uint32_t result = 0;
    if (rc == WINX86_BAD_CONTEXT) {
        ctx->dead = 1;
        context_fault(&ctx->fault, cpu, 1);
    } else if (rc == WINX86_FAULT) {
        pe_fault_where(&inner, cpu, &ctx->fault);
        ctx->dead = 1;
    } else if (rc == WINX86_OK && !ctx->exited && !ctx->stopped) {
        result = cpu->gprx[regbx].r32;
    } else if (rc == WINX86_BAD_SERVICE) {
        ctx->dead = 1;
        ctx->dead_call = 1;
    }
    restore_cpu(cpu, &here);
    guest_put16(tss + 2u, sp0);
    memcpy(dos_guest_linear_ptr(boot + WIN_NE_BOOT_SCRATCH_OFFSET), scratch, sizeof(scratch));
    if (len)
        memcpy(blob, win_pe_ptr(img, at, len), len);
    return result;
}

static int pe_execute(win_pe_image *img, const char *path, const char *cmdline, int show,
                      int (*yield)(void), win_ne_result *r)
{
    PC *pc = get_PC();
    CPU *cpu = pc ? pc->cpu : NULL;
    if (!cpu || cpu->gen < 3 || !cpu->ext_accessors || !cpu->ext_accessors->step ||
        !cpu->ext_accessors->get_seg16 || !cpu->ext_accessors->set_seg16 ||
        !cpu->ext_accessors->get_flags || !cpu->ext_accessors->set_flags)
        return WIN_NE_EXEC_BAD_CPU;
    if (!cpu->fpu && cpu->ext_accessors->enable_fpu)
        cpu->ext_accessors->enable_fpu(cpu);
    int rc = win_pe_load(path, img, win_ne_guest_dos_io(), NULL);
    if (rc) {
        if (img->unresolved[0])
            pe_fmt(r->undefined, sizeof(r->undefined), "%s", img->unresolved);
        return rc == WIN_NE_UNSUPPORTED && img->unresolved[0] ? WIN_NE_UNRESOLVED : rc;
    }
    const uint32_t linear = img->thunk_linear + WIN_NE_BOOT_OFFSET;
    const uint32_t ring0 = img->thunk_linear + WIN_NE_RING0_OFFSET;
    const uint32_t to_program = (uint32_t)0 - img->flat;
    /* the start: the service that starts the DLLs and gives the entry,
     * then to it (jmp eax); its return address the exit stub */
    const uint32_t start = img->thunk_linear + to_program;
    uint8_t stub[16] = { 0xb8 };
    pe_wr32(stub + 1, WIN_PE_SERVICE_START);
    stub[5] = 0x9a;
    pe_wr16(stub + 10, img->api_gate);
    stub[12] = 0xff;
    stub[13] = 0xe0;
    const uint32_t esp = img->stack_top - 4u;
    uint8_t exit_ret[4];
    pe_wr32(exit_ret, img->thunk_linear + WIN_NE_EXIT_STUB_OFFSET + to_program);
    win_ne_boot_args args = {
        .rm_segment = (uint16_t)(linear >> 4),
        .pm_segment = img->thunk_selector,
        .ne_cs = img->code_selector, .ne_ss = img->data_selector,
        .gdt_limit = img->gdt_limit, .gdt_linear = img->gdt_linear,
        .tss = img->tss_selector, .ring0 = img->ring0_selector,
        .exit_gate = img->exit_gate, .cbret_gate = img->cbret_gate,
        .flat = 1, .fs = img->fs_selector, .flat_ip = start, .flat_sp = esp
    };
    uint8_t tss[WIN_NE_TSS_BYTES];
    memset(tss, 0, sizeof(tss));
    pe_wr16(tss + 2, (uint16_t)WIN_NE_RING0_BYTES);
    pe_wr16(tss + 4, img->ring0_selector);
    uint8_t boot[WIN_NE_BOOT_CAPACITY];
    uint8_t fault_idt[WIN_NE_FAULT_IDT_BYTES];
    uint8_t fault_code[WIN_NE_FAULT_CODE_BYTES];
    uint8_t dos[WIN_NE_DOS_STUB_BYTES];
    uint8_t *stack = (uint8_t *)win_pe_ptr(img, esp, 4);
    if (!stack || !win_ne_boot_make(boot, sizeof(boot), &args) ||
        !win_ne_fault_make(fault_idt, fault_code, &args) || !win_ne_dos_make(dos, &args)) {
        win_pe_release(img);
        return WIN_NE_EXEC_BAD_BOOT;
    }
    memcpy(stack, exit_ret, 4);
    uint8_t *seg = (uint8_t *)dos_guest_linear_ptr(img->thunk_linear);
    memcpy(seg, stub, sizeof(stub));
    memcpy(seg + WIN_NE_RING0_OFFSET, tss, sizeof(tss));
    memcpy(seg + WIN_NE_BOOT_OFFSET, boot, sizeof(boot));
    memcpy(seg + WIN_NE_DOS_STUB_OFFSET, dos, sizeof(dos));
    memcpy(seg + WIN_NE_FAULT_IDT_OFFSET, fault_idt, sizeof(fault_idt));
    memcpy(seg + WIN_NE_FAULT_CODE_OFFSET, fault_code, sizeof(fault_code));
    (void)ring0;
    if (img->io.code)
        img->io.code(img->opaque);

    win_cpu_snapshot old;
    save_cpu(cpu, &old);
    cpu->ext_accessors->set_flags(cpu, 0, WIN_NE_RING3_CLEAR);
    cpu->ext_accessors->set_seg16(cpu, WIN_FS, 0);  /* (the gateway keeps them) */
    cpu->ext_accessors->set_seg16(cpu, WIN_GS, 0);
    cpu->ext_accessors->set_seg16(cpu, WIN_CS, args.rm_segment);
    cpu->ip = cpu->next_ip = 0;
    cpu->prefetch_base = (uint32_t)-1;
    win_pe_ctx *ctx = (win_pe_ctx *)calloc(1, sizeof(win_pe_ctx));
    if (!ctx) {
        restore_cpu(cpu, &old);
        win_pe_release(img);
        return WIN_NE_NO_MEMORY;
    }
    ctx->img = img;
    ctx->path = path;
    ctx->show = show;
    ctx->yield = yield;
    ctx->task = GetCurrentTask();
    pe_run run = {
        .gate = { .dos_context = &old, .scratch_linear = linear, .ring0_linear = ring0,
                  .tss_access_linear = img->gdt_linear + img->tss_selector + 5u,
                  .rm_segment = args.rm_segment, .ring0_selector = img->ring0_selector },
        .img = img, .ctx = ctx
    };
    run.gate.pe = &run;
    ctx->exec = &run;
    win_pe_start(ctx, cmdline);
    rc = take_back(cpu, &run.gate, run_guest(cpu, &run.gate));
    if (rc == WINX86_BAD_CONTEXT) {
        ctx->dead = 1;
        context_fault(&ctx->fault, cpu, 1);
    }
    const uint32_t result = cpu->gprx[regbx].r32;
    if (rc != WINX86_FAULT && ctx->dead_call)
        rc = WINX86_BAD_SERVICE;
    int guest_fault = rc == WINX86_FAULT || (ctx->dead && !ctx->dead_call);
    if (rc == WINX86_FAULT)
        pe_fault_where(&run, cpu, &r->fault);
    else if (ctx->dead)
        r->fault = ctx->fault;
    restore_cpu(cpu, &old);
    win_pe_end(ctx);
    r->exited = ctx->exited;
    r->stopped = ctx->stopped;
    r->value = ctx->exited ? ctx->exit_code : guest_fault ? 0 : result;
    r->unsupported = ctx->unsupported;
    memcpy(r->undefined, ctx->undefined, sizeof(r->undefined));
    r->invalid_call = ctx->invalid_call;
    r->flat = 1;
    rc = guest_fault ? WIN_NE_EXEC_FAULT :
         rc == WINX86_BAD_SERVICE && ctx->unsupported ? WIN_NE_EXEC_UNSUPPORTED :
         rc == WINX86_BAD_SERVICE || ctx->invalid_args ? WIN_NE_EXEC_BAD_ARGS : WIN_NE_OK;
    free(ctx);
    win_pe_release(img);
    return rc;
}

int win_pe_execute(const char *path, const char *cmdline, int show, int (*yield)(void),
                   win_ne_result *r)
{
    win_ne_result none;
    if (!r)
        r = &none;
    memset(r, 0, sizeof(*r));
    win_pe_image *img = (win_pe_image *)malloc(sizeof(*img));
    if (!img)
        return WIN_NE_NO_MEMORY;
    int rc = pe_execute(img, path, cmdline, show, yield, r);
    free(img);
    return rc;
}
#endif
