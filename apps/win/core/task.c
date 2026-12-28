/*
 * task.c - tasks and cooperative scheduling (Win16 model).
 *
 * Every application runs as a task with its own stack. A task gives up the
 * CPU only inside GetMessage/WaitMessage (when it has nothing to do),
 * PeekMessage with nothing found, Yield and WinExec; the scheduler then
 * runs the next task that has work. The kernel task (the program's own
 * stack) starts the shell, reaps finished tasks and idles.
 *
 * On RP2350 the firmware guards the native stack with MSPLIM, so a switch
 * moves SP and MSPLIM together with interrupts masked. The code is built
 * for ARMv6-M (Thumb-1), so the two MSPLIM instructions are emitted as
 * raw encodings. The host build uses ucontext.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdio.h>
#include <string.h>
#include "wincore.h"
#if defined(__arm__) || defined(__thumb__) || defined(WINN_NE_HOST)
#define TASK_NE 1                   /* Win16 programs on the 386 core */
#include "dos-api.h"
#include "ne.h"
#include "ne_exec.h"
#include "ne_boot.h"
#include "ne_guest.h"
#include "ne_guest_api.h"
#endif

#if !(defined(__arm__) || defined(__thumb__))
#define TASK_HOST 1
#include <ucontext.h>
#endif

/* a task's stack, unless its module names one. AddressSanitizer's frames
 * (redzones, its "fake" stack) are several times what they are compiled
 * without: a program's callbacks nested three deep (a dialog's procedure
 * from its class's window procedure, a control's notification from that)
 * take more than 32 KB under it, on the host; WINWEB asks for 256 KB (STACK of
 * winapp.cmake), the sanitizer makes four times as much of it */
#if defined(TASK_HOST) && defined(__SANITIZE_ADDRESS__)
#define TASK_STACK 1048576u
#define NE_STACK   TASK_STACK
#else
#define TASK_STACK 32768u
/* a Win16 or Win32 program's: some 2 KB of it for each of its procedures in
 * another's call (WinBench 96's classes have sixteen: 35 KB) */
#define NE_STACK   49152u
#endif

struct wtask_ctx {
#ifdef TASK_HOST
    ucontext_t uc;
#else
    uintptr_t sp;
#endif
    uintptr_t limit;            /* MSPLIM value while the task runs */
};

static wtask kernel_task;
static wtask *tasks = &kernel_task;   /* list, kernel first */
static wtask *cur = &kernel_task;
static HTASK shell_task;

/* The physical stack remains the sender's during synchronous SendMessage.
 * The owner is task-local, so task_yield() cannot leak it to another task. */
wtask *task_current(void) { return cur->dispatch_owner ? cur->dispatch_owner : cur; }
int task_in_send_message(void) { return cur->dispatch_owner != NULL; }
wtask *task_set_dispatch_owner(wtask *owner)
{
    wtask *previous = cur->dispatch_owner;
    cur->dispatch_owner = owner;
    return previous;
}
/* The owner's procedure is about to run here (n 1), or has returned (-1).
 * Not when the owner is the task running, in a call back to it (the
 * procedure it has sent a message to sends it one): that is on its own
 * stack, and were it to wait there, nothing would ever let it go on. */
void task_lend(wtask *owner, int n)
{
    if (owner != cur)
        owner->lent += n;
}
wtask *task_kernel(void) { return &kernel_task; }
wtask *task_from_handle(HTASK h)
{
    if (!h)
        return NULL;
    if (h == kernel_task.h)
        return &kernel_task;
    return (wtask *)win_handle_get(h, WOBJ_TASK);
}

HTASK WINAPI GetCurrentTask(void) { return task_current()->h; }

BOOL WINAPI IsTask(HTASK h)
{
    wtask *t = task_from_handle(h);
    return t && t->state != WTASK_DEAD;
}

UINT WINAPI GetNumTasks(void)
{
    UINT n = 0;
    for (wtask *t = tasks; t; t = t->next)
        if (t != &kernel_task && t->state != WTASK_DEAD)
            n++;
    return n;
}

/* the task after h in the list (0: the first), the kernel's left out */
HTASK task_next(HTASK h)
{
    wtask *t = tasks;
    if (h) {
        while (t && t->h != h)
            t = t->next;
        t = t ? t->next : NULL;
    }
    for (; t; t = t->next)
        if (t != &kernel_task && t->state != WTASK_DEAD)
            return t->h;
    return 0;
}

HTASK task_of_module(LPCSTR name)
{
    char base[16];
    for (LPCSTR p = name; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            name = p + 1;
    lstrcpyn(base, name, sizeof(base));
    char *dot = strchr(base, '.');
    if (dot)
        *dot = 0;
    if (base[0])
        for (wtask *t = tasks; t; t = t->next)
            if (t != &kernel_task && t->state != WTASK_DEAD &&
                (!lstrcmpi(t->name, base) || !lstrcmpi(t->module_name, base)))
                return t->h;
    return 0;
}

/* ---------------------------------------------------------------- switching */

#ifdef TASK_HOST

static void task_start(void);

static void switch_to(wtask *t)
{
    wtask *from = cur;
    if (t == from)
        return;
    cur = t;
    swapcontext(&from->ctx->uc, &t->ctx->uc);
}

static void prepare(wtask *t)
{
    getcontext(&t->ctx->uc);
    t->ctx->uc.uc_stack.ss_sp = t->stack;
    t->ctx->uc.uc_stack.ss_size = t->stack_size;
    t->ctx->uc.uc_link = NULL;
    makecontext(&t->ctx->uc, task_start, 0);
}

static uintptr_t msplim_get(void) { return 0; }

#else

/* save the callee-saved registers on the old stack, switch SP and MSPLIM,
 * restore from the new one; a new task's stack is prepared to "return"
 * into task_start */
static void __attribute__((naked, noinline))
task_swap(uintptr_t *save_sp, uintptr_t new_sp, uintptr_t new_limit)
{
    __asm volatile (
        "push {r4-r7, lr}\n"
        "mov  r4, r8\n"
        "mov  r5, r9\n"
        "mov  r6, r10\n"
        "mov  r7, r11\n"
        "push {r4-r7}\n"
        "mrs  r3, primask\n"
        "cpsid i\n"
        "mov  r4, sp\n"
        "str  r4, [r0]\n"
        ".inst.w 0xF382880A\n"          /* msr msplim, r2 */
        "mov  sp, r1\n"
        "msr  primask, r3\n"
        "pop  {r4-r7}\n"
        "mov  r8, r4\n"
        "mov  r9, r5\n"
        "mov  r10, r6\n"
        "mov  r11, r7\n"
        "pop  {r4-r7, pc}\n");
}

static uintptr_t __attribute__((naked, noinline)) msplim_get(void)
{
    __asm volatile (
        ".inst.w 0xF3EF800A\n"          /* mrs r0, msplim */
        "bx   lr\n");
}

static void task_start(void);

static void switch_to(wtask *t)
{
    wtask *from = cur;
    if (t == from)
        return;
    cur = t;
    task_swap(&from->ctx->sp, t->ctx->sp, t->ctx->limit);
}

static void prepare(wtask *t)
{
    uintptr_t top = ((uintptr_t)t->stack + t->stack_size) & ~(uintptr_t)7;
    uint32_t *f = (uint32_t *)(top - 36);
    memset(f, 0, 36);
    f[8] = (uint32_t)(uintptr_t)task_start;     /* popped into pc (Thumb bit set) */
    t->ctx->sp = (uintptr_t)f;
}

#endif

static struct wtask_ctx kernel_ctx;

#ifdef TASK_HOST
win_app_entry win_host_app(const char *prog) __attribute__((weak));
win_app_entry win_host_app(const char *prog) { (void)prog; return NULL; }
const winapp_info *win_host_app_info(const char *prog) __attribute__((weak));
const winapp_info *win_host_app_info(const char *prog) { (void)prog; return NULL; }
#endif

/* The name and icons of an application file, win_alloc'd (the host test's
 * are built in). */
winapp_info *win_app_info(const char *path)
{
#ifdef TASK_HOST
    const winapp_info *i = win_host_app_info(path);
    winapp_info *out = i ? (winapp_info *)win_alloc(i->size) : NULL;
    if (out) {
        memcpy(out, i, i->size);
        return out;
    }
#else
    winapp_info *out = win_ez_read_info(path);
    if (out)
        return out;
#endif
    /* a Win16 program: its icon resources, its description */
    char full[260];
    win_path(path, full, sizeof(full));
    return win_ne_app_info(full);
}

#ifdef TASK_NE
static void busy_reading(void) { (void)win_busy(); }
#endif

void task_init(void)
{
    memset(&kernel_task, 0, sizeof(kernel_task));
    kernel_task.ctx = &kernel_ctx;
    kernel_task.ctx->limit = msplim_get();
    kernel_task.state = WTASK_RUNNING;
    kernel_task.h = win_handle_alloc(WOBJ_TASK, &kernel_task);
    lstrcpy(kernel_task.name, "KERNEL");
    tasks = &kernel_task;
    cur = &kernel_task;
    win_file_task_init(&kernel_task, NULL);
#ifdef TASK_NE
    win_ne_busy = win_busy;             /* a program's long run of calls */
    win_ne_reading = busy_reading;      /* its file read as it loads */
#endif
}

/* ---------------------------------------------------------------- life cycle */

static void finish_startup(wtask *t)
{
    t->starting = 0;
    if (t->launch_waiter) {
        *t->launch_waiter = NULL;
        t->launch_waiter = NULL;
    }
}

void task_started(wtask *t)
{
    if (t && t->starting) {
        finish_startup(t);
        /* its own cursor now: what it set meanwhile (an hourglass while it
         * started, as Taipei) is no longer what the mouse is over */
        if (cursor_wait_end())
            user_cursor_refresh();
    }
}

static void task_start(void)
{
    wtask *t = cur;
    t->state = WTASK_RUNNING;
    t->exit_code = t->run(t);
    if (t->starting) {                  /* it ended without waiting once: */
        finish_startup(t);
        cursor_wait_end();
    }
    /* Final window/file teardown may block on SD or driver operations. */
    cursor_wait_begin();
    user_task_ended(t->h);
    win_files_task_ended(t->h);
    win_dll_task_end(t->h);             /* what DLLs kept for it, its uses of them */
    t->state = WTASK_DEAD;
    cursor_wait_end();
    switch_to(&kernel_task);
    for (;;)
        ;                       /* never resumed */
}

wtask *task_create(const char *name, int (*run)(wtask *), uint32_t stack_size)
{
    wtask *t = (wtask *)win_alloc(sizeof(wtask) + sizeof(struct wtask_ctx));
    if (!t)
        return NULL;
    t->ctx = (struct wtask_ctx *)(t + 1);
    t->events = 1;                      /* Windows' to start it: InitTask, WaitEvent */
    if (stack_size < 8192)
        stack_size = 8192;
    t->stack_size = stack_size;
    t->stack = (uint8_t *)win_alloc(stack_size);
    t->h = t->stack ? win_handle_alloc(WOBJ_TASK, t) : 0;
    if (!t->h) {
        win_free(t->stack);
        win_free(t);
        return NULL;
    }
    if (!win_file_task_init(t, task_current())) {
        win_handle_free(t->h);
        win_free(t->stack);
        win_free(t);
        return NULL;
    }
    lstrcpyn(t->name, name ? name : "", sizeof(t->name));
    t->run = run;
    t->state = WTASK_NEW;
    t->ctx->limit = (uintptr_t)t->stack + 64;
    prepare(t);
    /* append: round robin follows creation order */
    wtask **pp = &tasks;
    while (*pp)
        pp = &(*pp)->next;
    *pp = t;
    if (!shell_task)
        shell_task = t->h;
    return t;
}

/* A task that gave the CPU away in the middle of something (WinExec,
 * Yield, PeekMessage) continues as soon as possible; one waiting for
 * messages runs when it has some. The kernel waits while its loop runs. */
static int has_work(wtask *t)
{
    /* Another task runs a window procedure of its (SendMessage): its own
     * stack and its program's (a Win16 one's: the callback's frames below
     * where it waits) are in use until that returns. Were it to run on, it
     * would return from its wait into frames the callback is still using
     * (a callback that yields: PeekMessage, a modal loop). */
    if (t->state == WTASK_DEAD || t->lent)
        return 0;
    if (t->state == WTASK_NEW || !t->waiting ||
        (t->waiting == WTASK_WAIT_EVENT && t->events > 0))
        return 1;
    /* The kernel task normally runs its scheduler without fetching GUI
     * messages. But it may itself own a modal dialog (e.g. an error from
     * WINN's startup code). Wake it for its queued messages in that case. */
    if (t == &kernel_task && t->waiting != WTASK_WAIT_MESSAGE)
        return 0;
    return user_task_has_work(t->h);
}

/* Run another task that has something to do; 1 if one ran. */
int task_yield(void)
{
    wtask *start = cur->next ? cur->next : tasks;
    wtask *t = start;
    do {
        if (t != cur && has_work(t)) {
            switch_to(t);
            return 1;
        }
        t = t->next ? t->next : tasks;
    } while (t != start);
    return 0;
}

void task_run_now(wtask *t)
{
    if (t && t->state != WTASK_DEAD)
        switch_to(t);
}

static void reap(void)
{
    for (wtask **pp = &tasks; *pp;) {
        wtask *t = *pp;
        if (t->state == WTASK_DEAD && t != cur) {
            *pp = t->next;
            win_handle_free(t->h);
            win_free(t->stack);
            win_free(t->module);
            win_file_task_end(t);
            for (int i = 0; i < WINAPP_MAX_ICONS; i++)
                if (t->icons[i])
                    DestroyIcon(t->icons[i]);
            win_free(t->info);
            win_free(t);
            continue;
        }
        pp = &t->next;
    }
}

/* Nothing to run: the spooler's queue to its ports (some of it), then the
 * driver's idle time */
void task_idle(void)
{
    print_spool_idle();
    if (win_sys.input)
        win_sys.input->idle();
}

/* The kernel task: runs the others until the shell (the first task) ends,
 * then ends the rest. */
void task_kernel_loop(void)
{
    kernel_task.waiting = WTASK_WAIT_IDLE;
    for (;;) {
        reap();
        if (!IsTask(shell_task))
            break;
        user_poll_input();
        if (!task_yield()) {
            win_logo_end();             /* the shell has painted behind the logo */
            task_idle();
        }
    }
    /* the shell is gone: Windows ends, every task gets WM_QUIT */
    for (int round = 0; round < 1000 && GetNumTasks(); round++) {
        for (wtask *t = tasks; t; t = t->next)
            if (t != &kernel_task && t->state != WTASK_DEAD)
                t->quit = 1, t->waiting = 0;
        task_yield();
        reap();
    }
    kernel_task.waiting = WTASK_WAIT_NONE;
}

HTASK task_shell(void) { return shell_task; }

static struct {
    int how, code;
    char exe[128], params[128];
} ending;

void win_end_set(int how, const char *exe, const char *params, int code)
{
    ending.how = how;
    ending.code = code;
    lstrcpyn(ending.exe, exe ? exe : "", sizeof(ending.exe));
    lstrcpyn(ending.params, params ? params : "", sizeof(ending.params));
}

int win_end_get(char *exe, char *params, int *code)
{
    lstrcpyn(exe, ending.exe, 128);
    lstrcpyn(params, ending.params, 128);
    *code = ending.code;
    return ending.how;
}

void task_quit_all(void)
{
    for (wtask *t = tasks; t; t = t->next)
        if (t != &kernel_task && t->state != WTASK_DEAD) {
            t->quit = 1;
            t->waiting = 0;
        }
}

/* ---------------------------------------------------------------- applications */

static int run_app(wtask *t)
{
    win_app_host *h = &t->app;
    h->magic = WINAPP_MAGIC;
    h->version = WINAPP_VERSION;
    h->size = sizeof(*h);
    h->modules = win_export_tables;
    h->hinstance = t->h;
    h->cmdline = t->cmdline;
    h->show = t->show;
#ifdef TASK_NE
    win_ne_notify(WIN_NE_NFY_STARTTASK, 0);
    const int code = t->entry(h);
    win_ne_notify(WIN_NE_NFY_EXITTASK, (uint8_t)code);
    return code;
#else
    return t->entry(h);
#endif
}

#ifdef TASK_NE
/* A program's time slice is over: the other tasks' turn; it ends when its
 * task is to quit (Windows ends) */
static int ne_yield(void)
{
    Yield();
    return task_current()->quit;
}

/* A program that faults ends with the Windows 3.1 "Application Error"
 * message. */
int win_ne_report(const char *name, const char *path, int rc, const win_ne_result *r)
{
    const int pe = r->flat;
    char msg[160];
    const char *file = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            file = p + 1;
    if (rc == WIN_NE_EXEC_FAULT) {
        const win_ne_fault f = r->fault;
        char where[40];
        if (f.vector == -2 && f.flat)
            wsprintf(where, "%04X:%08lX", f.cs, (unsigned long)f.eip);
        else if (f.vector == -2)
            wsprintf(where, "%04X:%04X", f.cs, f.ip);
        else if (f.flat && f.module[0])
            wsprintf(where, "%s+%08lX", f.module, (unsigned long)f.eip);
        else if (f.flat)
            wsprintf(where, "%08lX", (unsigned long)f.eip);
        else if (!f.frame_valid)
            wsprintf(where, "frame %04X:%04X, ring0 %04X", f.frame_ss, f.frame_sp,
                     f.frame_ring0_ss);
        else if (f.segment)
            wsprintf(where, "%04X:%04X", f.segment, f.ip);
        else
            wsprintf(where, "%04X:%04X (selector)", f.cs, f.ip);
        if (f.segment && f.module[0] && !f.flat)
            file = f.module;            /* in a DLL of its */
        const char *what = f.vector == -1 ? "an exception it did not handle" :
                           f.vector == 0 ? "a Divide by Zero" :
                           f.vector == 6 ? "an Invalid Instruction" :
                           f.vector == 12 ? "a Stack Fault" :
                           f.vector == 13 ? "a General Protection Fault" : NULL;
        if (f.vector == -2)
            wsprintf(msg, "%s lost its x86 execution context in module %s at %s.",
                     name, file, where);
        else if (what)
            wsprintf(msg, "%s caused %s in module %s at %s.", name, what, file, where);
        else
            wsprintf(msg, "%s caused exception %d in module %s at %s.",
                     name, f.vector, file, where);
        win_trace_event("ne-fault", (uint32_t)f.vector, (uint32_t)f.cs << 16 | f.ip);
        win_trace_dump();               /* (SYSTEM.INI [debug] trace=1) before the box */
        win_logo_end();
        MessageBox(0, msg, "Application Error", MB_OK | MB_ICONSTOP);
        return 1;
    }
    if (!rc && r->exited) {          /* it ended as a program does */
        win_trace_event("ne-exit", (uint32_t)r->value, 0);
        win_trace_dump();          /* once at exit, not on every guest API call */
        return (int)r->value;
    }
    if (!rc && r->stopped)           /* Windows ends */
        return 0;
    win_ne_unresolved u;
    char fn[64];
    if (pe && rc == WIN_NE_EXEC_UNSUPPORTED && r->undefined[0])
        wsprintf(msg, "%s called %s, which WINN does not have yet.", file, r->undefined);
    else if (pe && rc == WIN_NE_UNRESOLVED)
        wsprintf(msg, "%s needs %s, which WINN does not have.", file, r->undefined);
    else if (pe && rc == WIN_NE_EXEC_BAD_ARGS && r->invalid_call &&
             win_pe_service_name(r->invalid_call, fn, sizeof(fn)))
        wsprintf(msg, "%s called %s with a pointer outside its memory; WINN refused "
                 "that call.", file, fn);
    else if (pe && rc)
        wsprintf(msg, "Win32 program %s: unsupported or failed (%d)", name, rc);
    else if (rc == WIN_NE_EXEC_UNSUPPORTED && r->unsupported >= WIN_NE_SERVICE_UNDEFINED)
        wsprintf(msg, "%s called %s, which WINN does not have yet.", file, r->undefined);
    else if (rc == WIN_NE_EXEC_UNSUPPORTED && r->unsupported >= WIN_NE_SERVICE_DLL &&
             win_ne_native_name(r->unsupported, fn, sizeof(fn)))
        wsprintf(msg, "%s called %s, which WINN does not have yet.", file, fn);
    else if (rc == WIN_NE_EXEC_UNSUPPORTED && r->unsupported >= WIN_NE_SERVICE_INT21 &&
             r->unsupported < WIN_NE_SERVICE_INT21 + 0x100u)
        wsprintf(msg, "%s uses INT 21h function %02Xh, which WINN does not have yet.",
                 file, r->unsupported - WIN_NE_SERVICE_INT21);
    else if (rc == WIN_NE_UNRESOLVED && win_ne_guest_unresolved(path, &u)) {
        if (u.ordinal)
            wsprintf(msg, "%s needs %s.%u, which WINN does not have yet.", file, u.module,
                     u.ordinal);
        else
            wsprintf(msg, "%s needs %s.%s, which WINN does not have yet.", file, u.module,
                     u.name);
    } else if (rc == WIN_NE_EXEC_BAD_ARGS && r->invalid_call &&
               win_ne_service_name(r->invalid_call)) {
        wsprintf(msg, "%s called %s with a pointer outside its memory; WINN refused "
                 "that call.", file, win_ne_service_name(r->invalid_call));
    } else if (rc)
        wsprintf(msg, "NE program %s: unsupported or failed (%d)", name, rc);
    else                            /* an entry that returned (the probes) */
        wsprintf(msg, "NE program %s completed. DX:AX=%08lx", name,
                 (unsigned long)r->value);
    win_trace_event("ne-end", (uint32_t)rc, (uint32_t)r->value);
    win_trace_dump();                   /* (SYSTEM.INI [debug] trace=1) before the box */
    win_logo_end();
    MessageBox(0, msg, pe ? "WINN Win32" : "WINN Win16",
               MB_OK | (rc ? MB_ICONSTOP : MB_ICONINFORMATION));
    return rc ? 1 : 0;
}

/* Run the NE program on its task's stack. */
static int run_ne_app(wtask *t)
{
    win_ne_result r;
    const char *path = (const char *)t->module;
    int pe = win_pe_is(path);           /* a Win32 program (PE) */
    int rc = pe ? win_pe_execute(path, t->cmdline, t->show, ne_yield, &r)
                : win_ne_execute(path, t->cmdline, t->show, ne_yield, &r);
    r.flat = pe;
    return win_ne_report(t->name, path, rc, &r);
}
#endif

/* A running Win16/Win32 module must stay on disk: the NE resource loader
 * reopens its file for FindResource/LoadResource, even after WinExec has
 * finished its initial staging. The caller may try to delete a temporary
 * installer immediately after starting it. */
BOOL task_ne_image_in_use(LPCSTR path)
{
#ifdef TASK_NE
    if (!path)
        return FALSE;
    for (wtask *t = tasks; t; t = t->next)
        if (t->state != WTASK_DEAD && t->run == run_ne_app && t->module &&
            !lstrcmpi((LPCSTR)t->module, path))
            return TRUE;
#else
    (void)path;
#endif
    return FALSE;
}

/* "PROG.EXE args" -> program file and argument text */
static void split_cmd(LPCSTR cmd, char *prog, int psize, const char **args)
{
    while (*cmd == ' ')
        cmd++;
    int n = 0;
    while (*cmd && *cmd != ' ' && n < psize - 1)
        prog[n++] = *cmd++;
    prog[n] = 0;
    while (*cmd == ' ')
        cmd++;
    *args = cmd;
}

static int executable_file(const char *path)
{
    int attr = win_file_attr(path, 0, 0);
    return attr >= 0 && !(attr & 0x10);
}

static int resolve_exec_path(const char *prog, char *path, int size)
{
    /* Bare names search the task's directory before the Windows directory. */
    if (!strchr(prog, '\\') && !strchr(prog, '/') && !strchr(prog, ':') &&
        win_file_resolve(prog, path, size) && executable_file(path))
        return 1;
    win_path(prog, path, size);
    return executable_file(path);
}

int win_exec_keep_dir;

UINT WINAPI WinExec(LPCSTR cmd, UINT show)
{
    BOOL use_exe_dir = !win_exec_keep_dir;
    win_exec_keep_dir = 0;
    char prog[80], path[128];
    const char *args;
    split_cmd(cmd ? cmd : "", prog, sizeof(prog), &args);
    if (!prog[0])
        return 2;
    int dot = 0;
    for (const char *p = prog; *p; p++)
        if (*p == '.')
            dot = 1;
        else if (*p == '\\' || *p == '/' || *p == ':')
            dot = 0;
    int len = lstrlen(prog);
    if (!dot && len + 4 < (int)sizeof(prog)) {
        lstrcpy(prog + len, ".EXE");
        if (!resolve_exec_path(prog, path, sizeof(path))) {
            char com_path[sizeof(path)];
            lstrcpy(prog + len, ".COM");
            if (resolve_exec_path(prog, com_path, sizeof(com_path)))
                lstrcpy(path, com_path);
            else
                lstrcpy(prog + len, ".EXE");
        }
    } else
        resolve_exec_path(prog, path, sizeof(path));
    /* The NE loader uses fopen on this filename, not the virtual file APIs
     * (the host tests': their own file names, drive C: their directory) */
    char image_path[sizeof(path)];
    if (win_file_native(path, image_path, sizeof(image_path)))
        lstrcpyn(path, image_path, sizeof(path));
    cursor_wait_begin();

#ifdef TASK_NE
    if (task_current()->run == run_ne_app)
        use_exe_dir = FALSE;
#endif
    win_ez_image img;
    int ne_guest = 0;
#ifdef TASK_HOST
    /* the host test has its applications built in */
    memset(&img, 0, sizeof(img));
    img.entry = (void *)win_host_app(prog);
    int rc = 0;
    if (!img.entry) {               /* a file that is not one of them: a DOS program */
        FILE *f = fopen(path, "rb");
        rc = f ? -2 : -1;
        if (f)
            fclose(f);
#ifdef TASK_NE
        /* or a Win16 program, on the emulator's 386 core built in */
        if (rc == -2 && (win_ne_classify_launch(path, 3) == WIN_NE_LAUNCH_READY ||
                         win_pe_is(path))) {
            ne_guest = 1;
            rc = 0;
        }
#endif
    }
#else
    if (win_dos_is_ez(path)) {
        cursor_wait_end();
        return win_dos_exec(path, args, use_exe_dir);
    }
    int rc = win_ez_load(path, &img);
    if (!rc && !win_ez_entry_is_app(&img)) {
        win_free(img.raw);          /* a DOS program or a driver */
        rc = -2;
    }
    if (rc == -2) {
        /* Recognize Win16 NE even on a 286: its format is valid although
         * the guest executor requires the 386 protected-mode core. */
        PC *pc = get_PC();
        unsigned gen = pc && pc->cpu ? pc->cpu->gen : 0;
        win_ne_launch_status st = win_ne_classify_launch(path, gen);
        if (st == WIN_NE_LAUNCH_OTHER && win_pe_is(path))       /* Win32 */
            st = gen < 3 ? WIN_NE_LAUNCH_REQUIRES_386 : WIN_NE_LAUNCH_READY;
        switch (st) {
        case WIN_NE_LAUNCH_REQUIRES_386:
            cursor_wait_end();
            return WIN_EXEC_NE_REQUIRES_386;
        case WIN_NE_LAUNCH_UNSUPPORTED:
            cursor_wait_end();
            return WIN_EXEC_NE_UNSUPPORTED;
        case WIN_NE_LAUNCH_READY:
            ne_guest = 1;
            memset(&img, 0, sizeof(img));
            rc = 0;
            break;
        default:
            if (win_dos_is_image(path)) {
                cursor_wait_end();
                return win_dos_exec(path, args, use_exe_dir);
            }
            break;
        }
    }
#endif
    if (rc == -1) {
        cursor_wait_end();
        return 2;                   /* file not found */
    }
    if (rc) {
        cursor_wait_end();
        return 11;                  /* invalid executable */
    }
    /* the module name is the file name without directory and extension */
    const char *base = prog;
    for (const char *p = prog; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            base = p + 1;
    char name[16];
    int k = 0;
    while (base[k] && base[k] != '.' && k < 15) {
        char c = base[k];               /* upper case, as Windows' module names */
        name[k] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
        k++;
    }
    name[k] = 0;
    int (*runner)(wtask *) = run_app;
    void *ne_path = NULL;
#ifdef TASK_NE
    if (ne_guest) {
        ne_path = win_strdup(path);  /* freed by the ordinary task reaper */
        if (!ne_path) {
            cursor_wait_end();
            return 8;
        }
        runner = run_ne_app;
    }
#endif
    wtask *t = task_create(name, runner, img.stack_size ? img.stack_size :
                                         ne_guest ? NE_STACK : TASK_STACK);
    if (!t) {
        win_free(ne_path);
        win_free(img.raw);
        cursor_wait_end();
        return 8;                   /* out of memory */
    }
    t->module = ne_guest ? ne_path : img.raw;
#ifdef TASK_NE
    if (ne_guest)
        win_ne_module_name(path, t->module_name, sizeof(t->module_name));
#endif
    t->entry = ne_guest ? NULL : (int (*)(const win_app_host *))img.entry;
    t->info = win_app_info(path);
    lstrcpyn(t->cmdline, args, sizeof(t->cmdline));
    t->show = (int)show;
    t->parent = task_current() != &kernel_task ? task_current()->h : 0;
    /* task_create() already gave the child a private copy of the caller's
     * drive and working directories.  Win16 WinExec must preserve that copy:
     * a setup stub run from A:\ can launch A:\BIN\INSTALL.EXE while the
     * child still opens files relative to A:\ (e.g. its setup INF).
     * For a native shell's launch, keep WINN's default working directory
     * of the program file (as for a Program Manager item). */
    if (use_exe_dir)
        win_file_task_workdir(t, path);
    /* written for Windows 4.0 or WINN's own: the 95 look's wider frames */
    t->edges = 1;
#ifdef TASK_NE
    if (ne_guest)
        t->edges = win_pe_is(path) >= 4;
#endif
    /* The hourglass stays while it starts (a Win16 program loads in its
     * own task), until it reaches its message loop, waits for input
     * or ends. */
    t->starting = 1;
    /* WinExec waits for the child to reach its message loop or time out.
     * The first scheduler turn can end during application initialization.
     * The child clears pending before it can exit and be reaped. */
    UINT result = t->h < 32 ? 33 : t->h;
    wtask *pending = t;
    t->launch_waiter = &pending;
    DWORD start = GetTickCount();
    do {
        task_run_now(pending);
    } while (pending && GetTickCount() - start < 2000 && has_work(pending));
    if (pending)
        pending->launch_waiter = NULL;
    return result;
}

/* ---------------------------------------------------------------- the rest of 3.1's */

static HTASK locked;                /* LockCurrentTask's */

int WINAPI SetPriority(HTASK task, int delta)
{
    wtask *t = task ? task_from_handle(task) : task_current();
    if (!t)
        return 0;
    int p = t->priority + delta;
    t->priority = p < -32 ? -32 : p > 15 ? 15 : p;
    return t->priority;
}

HTASK WINAPI LockCurrentTask(BOOL lock)
{
    locked = lock ? task_current()->h : 0;
    return locked;
}

HTASK WINAPI IsTaskLocked(void) { return locked && IsTask(locked) ? locked : 0; }

HANDLE WINAPI GetTaskQueue(HTASK task)
{
    wtask *t = task ? task_from_handle(task) : task_current();
    return t ? (t->queue ? t->queue : t->h) : 0;
}

HANDLE WINAPI SetTaskQueue(HTASK task, HANDLE queue)
{
    wtask *t = task ? task_from_handle(task) : task_current();
    if (!t)
        return 0;
    HANDLE old = t->queue ? t->queue : t->h;
    t->queue = queue;
    return old;
}

/* an event for the task (0: this one), which its WaitEvent takes */
void WINAPI PostEvent(HTASK task)
{
    wtask *t = task ? task_from_handle(task) : task_current();
    if (t)
        t->events++;
}
BOOL WINAPI IsWinOldApTask(HTASK task) { (void)task; return FALSE; }

/* ---------------------------------------------------------------- Windows 3.1's own */

/* the last error of each task (Windows 95's SetLastError) */
static struct { HTASK task; DWORD err; } last_error[8];

void WINAPI SetLastError(DWORD err)
{
    HTASK t = GetCurrentTask();
    int free_slot = -1;
    for (int i = 0; i < 8; i++) {
        if (last_error[i].task == t) {
            last_error[i].err = err;
            return;
        }
        if (free_slot < 0 && (!last_error[i].task || !IsTask(last_error[i].task)))
            free_slot = i;
    }
    if (free_slot >= 0) {
        last_error[free_slot].task = t;
        last_error[free_slot].err = err;
    }
}

DWORD WINAPI GetLastError(void)
{
    HTASK t = GetCurrentTask();
    for (int i = 0; i < 8; i++)
        if (last_error[i].task == t)
            return last_error[i].err;
    return 0;
}

void WINAPI OldYield(void) { Yield(); }
