// A small Horizon kernel: handles, threads, synchronization, memory, and the SVC dispatcher.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "kernel.h"
#ifdef _WIN32
#include "platform/windows_threads.h"
#endif

// ------------------------------------------------------------------ results
#undef R_OK
#define R_OK 0
#define R_TIMEOUT 0xEA01
#define R_CANCELLED 0xEC01
#define R_INVALID_HANDLE 0xE401
#define R_INVALID_STATE 0xFA01
#define R_INVALID_ADDRESS 0xCC01
#define R_NOT_FOUND 0xF201
#define R_INVALID_ENUM 0xF001
#define R_OUT_OF_RESOURCE 0xD001

#define PSEUDO_THREAD 0xFFFF8000u
#define PSEUDO_PROCESS 0xFFFF8001u
#define WAITERS_BIT 0x40000000u

pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static __thread KThread *t_cur;

// ------------------------------------------------------------------ handle table
#define MAX_HANDLES 4096
static KObject *handles[MAX_HANDLES];

static uint32_t handle_alloc(KObject *o) {
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (!handles[i]) {
            handles[i] = o;
            o->refs++;
            return 0x100 + i;
        }
    }
    FATAL("out of handles\n");
}

KObject *handle_get(uint32_t h) {
    if (h == PSEUDO_THREAD) return &t_cur->obj;
    if (h < 0x101 || h >= 0x100 + MAX_HANDLES) return NULL;
    return handles[h - 0x100];
}

uint32_t kernel_new_handle(KObject *o) {
    pthread_mutex_lock(&g_klock);
    uint32_t h = handle_alloc(o);
    pthread_mutex_unlock(&g_klock);
    return h;
}

static void handle_close(uint32_t h) {
    KObject *o = handle_get(h);
    if (!o || h == PSEUDO_THREAD) return;
    handles[h - 0x100] = NULL;
    o->refs--;
}

// Threads blocked in WaitSynchronization; object signals wake only these (caller holds g_klock).
static KThread *g_syncwaiters;

static void wake(KThread *t) { pthread_cond_signal(&t->cond); }

void kernel_signal(KObject *o) {
    // caller holds g_klock
    o->signaled = true;
    for (KThread *t = g_syncwaiters; t; t = t->snext) wake(t);
}

// ------------------------------------------------------------------ time

uint64_t rt_ticks(void) {
    // 19.2 MHz system tick
    uint64_t ns = plat_now_ns();
    static double scale = -1;
    if (scale < 0) scale = getenv("LARECOMP_TICK_SCALE") ? atof(getenv("LARECOMP_TICK_SCALE")) : 1.0;
    if (scale != 1.0) ns = (uint64_t)(ns * scale);
    return (uint64_t)((__uint128_t)ns * 192 / 10000);
}

static void deadline(struct timespec *ts, int64_t timeout_ns) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ns / 1000000000;
    ts->tv_nsec += timeout_ns % 1000000000;
    if (ts->tv_nsec >= 1000000000) { ts->tv_sec++; ts->tv_nsec -= 1000000000; }
}

// Sleep on the current thread's condition. Returns false on timeout. Caller holds g_klock.
static pthread_cond_t g_nothread_cond = PTHREAD_COND_INITIALIZER;
// Time this thread spent blocked in the kernel (waits, sleeps): idle, not work. Frame pacing (nvn/pace.c)
// takes the presenting thread's: a frame's busy time is its period minus this.
__thread uint64_t g_blocked_ns;

static bool kwait(int64_t timeout_ns, const struct timespec *ts) {
    pthread_cond_t *cv = t_cur ? &t_cur->cond : &g_nothread_cond;
    uint64_t t0 = plat_now_ns();
    bool r = true;
    if (timeout_ns < 0) pthread_cond_wait(cv, &g_klock);
    else r = pthread_cond_timedwait(cv, &g_klock, ts) == 0;
    g_blocked_ns += plat_now_ns() - t0;
    return r;
}

// ------------------------------------------------------------------ memory map
typedef struct { uint64_t addr, size; uint32_t type, perm; } Region;
static Region regions[1024];
static int nregions;
static pthread_mutex_t regions_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t heap_size;
static uint64_t process_program_id;
static uint32_t process_system_resource_size;
static uint64_t tls_next = TLS_BASE;

void kernel_set_process_metadata(uint64_t program_id, uint32_t system_resource_size) {
    process_program_id = program_id;
    process_system_resource_size = system_resource_size;
}
uint64_t kernel_heap_size(void) { return heap_size; }  // bytes from HEAP_BASE set by SetHeapSize
// Writable guest data regions (heap, mapped/physical memory, module .data): for debug/runtime memory scans.
int kernel_data_regions(uint64_t *addr, uint64_t *size, int max) {
    int n = 0;
    pthread_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions && n < max; i++)
        if ((regions[i].perm & 2) && regions[i].type != 0xB && regions[i].type != 0xC) {
            addr[n] = regions[i].addr; size[n] = regions[i].size; n++;
        }
    pthread_mutex_unlock(&regions_lock);
    return n;
}

static void region_insert(Region r) {
    if (nregions == (int)(sizeof regions / sizeof *regions)) FATAL("too many regions\n");
    int i = nregions++;
    while (i > 0 && regions[i - 1].addr > r.addr) { regions[i] = regions[i - 1]; i--; }
    regions[i] = r;
}

static void region_erase(int i) {
    memmove(&regions[i], &regions[i + 1], (nregions - i - 1) * sizeof(Region));
    nregions--;
}

static void region_add(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    if (!plat_commit(addr, size)) FATAL("failed to commit guest region %llx+%llx\n", addr, size);
    pthread_mutex_lock(&regions_lock);
    region_insert((Region){addr, size, type, perm});
    pthread_mutex_unlock(&regions_lock);
}

static void region_remove(uint64_t addr) {
    pthread_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions; i++) {
        if (regions[i].addr == addr) {
            region_erase(i);
            break;
        }
    }
    pthread_mutex_unlock(&regions_lock);
}

static bool physical_range(uint64_t addr, uint64_t size) {
    return size && !((addr | size) & 0xfff) && addr >= ALIAS_BASE &&
           addr < ALIAS_BASE + ALIAS_SIZE && size <= ALIAS_BASE + ALIAS_SIZE - addr;
}

static bool physical_region(const Region *r) {
    return r->type == 5 && physical_range(r->addr, r->size);
}

// MapPhysicalMemory can extend a previously mapped range. Committing more pages
// leaves resident data intact, including the allocator's header in the first page.
static uint32_t map_physical_memory(uint64_t addr, uint64_t size) {
    if (!physical_range(addr, size)) return R_INVALID_ADDRESS;
    uint64_t start = addr, end = addr + size;
    int first = -1, count = 0;
    uint32_t result = R_OK;
    pthread_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions && regions[i].addr <= end; i++) {
        const Region *r = &regions[i];
        uint64_t r_end = r->addr + r->size;
        if (r_end < start) continue;
        if (!physical_region(r)) {
            if (r->addr < end && r_end > start) { result = R_INVALID_STATE; break; }
            continue;
        }
        if (first < 0) first = i;
        count++;
        if (r->addr < start) start = r->addr;
        if (r_end > end) end = r_end;
    }
    if (!result && ((!count && nregions == (int)(sizeof regions / sizeof *regions)) || !plat_commit(addr, size)))
        result = R_OUT_OF_RESOURCE;
    if (!result) {
        for (int i = 0; i < count; i++) region_erase(first);
        region_insert((Region){start, end - start, 5, 3});
    }
    pthread_mutex_unlock(&regions_lock);
    return result;
}

static uint32_t unmap_physical_memory(uint64_t addr, uint64_t size) {
    if (!physical_range(addr, size)) return R_INVALID_ADDRESS;
    uint64_t end = addr + size;
    uint32_t result = R_OK;
    pthread_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions && regions[i].addr < end; i++) {
        const Region *r = &regions[i];
        uint64_t r_end = r->addr + r->size;
        if (r_end <= addr) continue;
        if (!physical_region(r)) { result = R_INVALID_STATE; break; }
        if (r->addr < addr && r_end > end && nregions == (int)(sizeof regions / sizeof *regions)) {
            result = R_OUT_OF_RESOURCE;
            break;
        }
    }
#ifdef _WIN32
    if (!result && !plat_reset_guest(addr, end)) result = R_OUT_OF_RESOURCE;
#endif
    for (int i = 0; !result && i < nregions && regions[i].addr < end;) {
        Region *r = &regions[i];
        uint64_t r_end = r->addr + r->size;
        if (r_end <= addr) { i++; continue; }
#ifndef _WIN32
        uint64_t discard_start = r->addr > addr ? r->addr : addr;
        uint64_t discard_end = r_end < end ? r_end : end;
        memset((void *)(uintptr_t)discard_start, 0, discard_end - discard_start);
#endif
        if (r->addr < addr) {
            r->size = addr - r->addr;
            if (r_end > end) region_insert((Region){end, r_end - end, r->type, r->perm});
        } else if (r_end > end) {
            r->addr = end;
            r->size = r_end - end;
        } else {
            region_erase(i);
            continue;
        }
        i++;
    }
    pthread_mutex_unlock(&regions_lock);
    return result;
}

static void query_memory(uint64_t addr, uint64_t out) {
    uint64_t prev_end = 0;
    uint64_t info[5] = {0};  // addr, size, type|attr<<32, perm|ipc<<32, device|pad<<32
    pthread_mutex_lock(&regions_lock);
    for (int i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        if (addr >= r->addr && addr < r->addr + r->size) {
            info[0] = r->addr;
            info[1] = r->size;
            info[2] = r->type;
            info[3] = r->perm;
            break;
        }
        if (addr < r->addr) {
            info[0] = prev_end;
            info[1] = r->addr - prev_end;
            break;
        }
        if (r->addr + r->size > prev_end) prev_end = r->addr + r->size;
    }
    if (!info[1]) {
        info[0] = prev_end;
        info[1] = (1ull << 39) - prev_end;
    }
    pthread_mutex_unlock(&regions_lock);
    memcpy((void *)out, info, 0x28);
}

// ------------------------------------------------------------------ threads
static uint64_t next_thread_id = 0x50;

// ------------------------------------------------------------------ in-place reboot
// Recompiled guest code can't be killed from outside, so a reboot (runtime/main.c) sets g_rt_unwind, wakes every
// waiting thread, and each guest thread longjmps back to thread_main at its next safe point: rt_svc (entry and
// exit), an HLE call (runtime/dispatch.c), or a kernel wait (which returns early while g_rt_unwind is set). The
// frames dropped are recompiled code (its state lives in guest memory, which is wiped next) and HLE functions;
// none of those hold a host lock across a call into the guest, so nothing stays locked. svcExitThread ends a
// thread the same way.
volatile int g_rt_unwind;
static KThread *g_threads;  // every thread of this boot (g_klock)
static pthread_cond_t activity_changed = PTHREAD_COND_INITIALIZER;

static void activity_pause_point(KThread *t) {
    bool had_core = kernel_core_leave();
    pthread_mutex_lock(&g_klock);
    t->activity_parked = true;
    pthread_cond_broadcast(&activity_changed);
    while (__atomic_load_n(&t->activity_paused, __ATOMIC_RELAXED) && !g_rt_unwind)
        pthread_cond_wait(&t->cond, &g_klock);
    t->activity_parked = false;
    pthread_mutex_unlock(&g_klock);
    if (!g_rt_unwind) kernel_core_enter(had_core);
}

void rt_unwind_point(void) {
    KThread *t = t_cur;
    if (!t) return;
    if (__builtin_expect(__atomic_load_n(&t->activity_paused, __ATOMIC_RELAXED), 0))
        activity_pause_point(t);
    if (__builtin_expect(g_rt_unwind, 0)) longjmp(t->unwind, 1);
}

// ---- core exclusion. On the Switch the threads of one core never run at the same time: Horizon switches between
// them when one waits, sleeps or yields, or when a higher priority thread of that core becomes ready. ARMS pins its
// threads to cores (SetThreadCoreMask) and its job code relies on it: with every thread running in parallel,
// intrusive lists were walked while another thread of the same core changed them (null node crashes, about one run
// in two).
// - A pinned thread (one core in its mask) runs guest code holding its core's lock; threads the game never pinned
//   (CreateThread with the default core) float, as Horizon moves them to idle cores: they take no lock.
// - The lock is given up for every kernel wait, sleep, yield and IPC request, and around long host waits in HLE
//   functions (kernel_core_leave / enter: present pacing, GPU fences).
// - Preemption: a thread waiting for its core sets its priority's bit in the core's wait mask; the holder checks the
//   mask at each HLE call and kernel call (kernel_core_preempt: memcpy / memset are HLE functions, so that is often)
//   and hands the core over to a higher priority waiter.
// - A thread that can't get its core for CORE_WAIT_MS runs anyway (a spin-wait on another thread of its core would be
//   preempted on the console; here it would wait forever).
// LARECOMP_CORES=0: off; LARECOMP_LOG_CORES=1: holds over 20 ms (who and where).
#define GUEST_CORES 4
#define CORE_WAIT_MS 250
static pthread_mutex_t g_core_mu[GUEST_CORES] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
                                                 PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER};
static _Atomic uint64_t g_core_waitmask[GUEST_CORES];  // bit p: a thread of priority p waits for the core
static _Atomic int g_core_nwait[GUEST_CORES][64];
static _Atomic int g_core_holder_prio[GUEST_CORES];  // (the holder's priority: a higher priority waiter waits less)
#define CORE_PREEMPT_MS 2
static __thread uint64_t t_core_since;
static int cores_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("LARECOMP_CORES") || atoi(getenv("LARECOMP_CORES")) != 0;
    return on;
}
static void wait_note(int c, int p, int d) {  // (a waiter of priority p arrives (+1) or leaves (-1))
    p &= 63;
    int n = atomic_fetch_add(&g_core_nwait[c][p], d) + d;
    if (n > 0) atomic_fetch_or(&g_core_waitmask[c], 1ull << p);
    else atomic_fetch_and(&g_core_waitmask[c], ~(1ull << p));
}
static void core_take(KThread *t) {  // (never with g_klock held)
    if (!t || !cores_on() || t->held_core >= 0 || !t->pinned) return;
    int c = (unsigned)t->core % GUEST_CORES;
    if (pthread_mutex_trylock(&g_core_mu[c]) != 0) {
        wait_note(c, t->prio, +1);
        // a higher priority than the holder's: on the console it would preempt the holder at once. The holder hands
        // the core over at its next HLE or kernel call; one in a long computation (decompression: no calls for tens
        // of ms) is run beside after CORE_PREEMPT_MS instead.
        bool higher = t->prio < atomic_load(&g_core_holder_prio[c]);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += (higher ? CORE_PREEMPT_MS : CORE_WAIT_MS) * 1000000L;
        while (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        int r = pthread_mutex_timedlock(&g_core_mu[c], &ts);
        wait_note(c, t->prio, -1);
        if (r != 0) {
            static int nlog;
            if (!higher && nlog++ < 16) LOG("[kernel] thread %x waited %d ms for core %d: runs without it\n", t->handle, CORE_WAIT_MS, c);
            return;
        }
    }
    atomic_store(&g_core_holder_prio[c], t->prio);
    t->held_core = c;
    t_core_since = plat_now_ns();
}

static void core_give(KThread *t) {
    if (!t || t->held_core < 0) return;
    int c = t->held_core;
    t->held_core = -1;
    static int log = -1;
    if (log < 0) log = getenv("LARECOMP_LOG_CORES") != NULL;
    if (log && t_core_since) {
        uint64_t d = plat_now_ns() - t_core_since;
        static int n;
        const Cpu *tc = t->active ? t->active : &t->cpu;
        if (d > 20000000 && n++ < 400)
            LOG("[cores] thread %x held core %d for %llu ms (pc %llx lr %llx)\n", t->handle, c,
                (unsigned long long)(d / 1000000), (unsigned long long)tc->pc, (unsigned long long)tc->x[30]);
    }
    pthread_mutex_unlock(&g_core_mu[c]);
}
// Around a long host wait inside an HLE function (present pacing, GPU fences): the core's other threads run
// meanwhile, as they would while the thread waits in Horizon's kernel.
bool kernel_core_leave(void) {
    KThread *t = t_cur;
    if (!t || t->held_core < 0) return false;
    core_give(t);
    return true;
}
void kernel_core_enter(bool had) {
    if (had) core_take(t_cur);
}
// After a kernel call or an HLE function that may have waited (block_current gave the core up); and the preemption
// point: a higher priority thread waiting for this core gets it first.
void kernel_core_resume(void) {
    KThread *t = t_cur;
    if (!t) return;
    if (t->core_pending) {
        t->core_pending = false;
        core_take(t);
        return;
    }
    if (t->held_core < 0) return;
    int c = t->held_core, p = t->prio & 63;
    if (!(atomic_load_explicit(&g_core_waitmask[c], memory_order_relaxed) & ((1ull << p) - 1))) return;
    core_give(t);
    for (int i = 0; i < 64 && (atomic_load(&g_core_waitmask[c]) & ((1ull << p) - 1)); i++) sched_yield();
    core_take(t);
}
// A thread's core from SetThreadCoreMask / CreateThread: pinned when the mask names one core
static void core_assign(KThread *t, int ideal, uint64_t mask) {
    int core = t->core;
    if (ideal >= 0 && ideal < 64 && ((mask >> ideal) & 1)) core = ideal;
    else if (mask & 0xF) core = __builtin_ctzll(mask & 0xF);
    bool pinned = mask && !(mask & (mask - 1));
    if (t == t_cur && (core != t->core || pinned != t->pinned)) {  // (moves now: its old core's lock for the new one's)
        bool had = t->held_core >= 0;
        core_give(t);
        t->core = core, t->pinned = pinned;
        if (had || pinned) core_take(t);
    } else {
        t->core = core, t->pinned = pinned;
    }
}

static void *thread_main(void *arg) {
    KThread *t = arg;
    t_cur = t;
    plat_thread_guest(t->prio);
    if (t->is_main) plat_thread_perf_core(PLAT_PERF_GAME);  // (the game's frame runs here)
    crash_handler_install();
    rt_set_fpcr(0);
    core_take(t);
    if (!setjmp(t->unwind)) {
        rt_unwind_point();
        guest_call(&t->cpu, t->entry);
    }
    core_give(t);
    pthread_mutex_lock(&g_klock);
    t->finished = true;
    pthread_cond_broadcast(&activity_changed);
    kernel_signal(&t->obj);
    pthread_mutex_unlock(&g_klock);
    t_cur = NULL;
    return NULL;
}

static KThread *thread_new(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    KThread *t = calloc(1, sizeof *t);
    pthread_cond_init(&t->cond, NULL);
    t->obj.type = KOBJ_THREAD;
    t->entry = entry;
    t->prio = prio;
    t->core = core < 0 ? 0 : core;  // (-2: the process's default core, 0 in ARMS's NPDM: floating, see core_assign)
    t->pinned = core >= 0;
    t->held_core = -1;
    t->cpu.x[0] = arg;
    t->cpu.sp = stack_top & ~15ull;
    t->cpu.excl_addr = ~0ull;
    t->cpu.thread = t;
    pthread_mutex_lock(&g_klock);  // (two guest threads may create threads at once: one id and TLS slot each)
    t->id = next_thread_id++;
    t->tlr = tls_next;
    tls_next += 0x200;
    t->cpu.tpidrro = t->tlr;
    t->anext = g_threads;
    g_threads = t;
    pthread_mutex_unlock(&g_klock);
    return t;
}

static void thread_start(KThread *t) {
#ifdef _WIN32
    t->host = guest_thread_create(thread_main, t, 256u << 20);
    if (!t->host) FATAL("Could not create a game thread.\n");
    t->started = true;
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256ull << 20);  // guest recursion runs on the host stack
    t->started = true;
    pthread_create(&t->host, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
#endif
}

KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio) {
    uint64_t stack = STACK_BASE + STACK_SIZE - ((stack_size + 0xFFFF) & ~0xFFFFull);
    region_add(stack, stack_size, 0xB, 3);
    KThread *t = thread_new(entry, 0, stack + stack_size, prio, 0);
    t->is_main = true;
    t->handle = kernel_new_handle(&t->obj);
    return t;
}

static KThread *g_main_thread;  // (g_klock) for hang_watch
static void *hang_watch(void *arg);

void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4) {
    t->cpu.x[0] = x0; t->cpu.x[1] = x1; t->cpu.x[2] = x2; t->cpu.x[3] = x3;
    t->cpu.x[4] = x4;
    thread_start(t);  // the host main thread goes on to run the window event loop
    pthread_mutex_lock(&g_klock);
    g_main_thread = t;
    pthread_mutex_unlock(&g_klock);
    static bool watching;
    const char *e = getenv("LARECOMP_HANG_DUMP");
    uint64_t s = e ? strtoull(e, NULL, 10) : 30;
    if (!watching && s) {
        watching = true;
        pthread_t w;
        if (!pthread_create(&w, NULL, hang_watch, (void *)(uintptr_t)s)) pthread_detach(w);
    }
}

uint32_t kernel_current_thread_handle(void) { return t_cur ? t_cur->handle : 0; }
Cpu *kernel_thread_cpu(void) { return t_cur ? &t_cur->cpu : NULL; }
Cpu *kernel_current_cpu(void) {  // (a fiber's own registers while one runs: runtime/hle/fiber.c)
    extern Cpu *fiber_current_cpu(void);
    Cpu *f = fiber_current_cpu();
    return f ? f : kernel_thread_cpu();
}
KThread *kernel_current_thread(void) { return t_cur; }
uint64_t kernel_current_thread_id(void) { return t_cur ? t_cur->id : 0; }

// ------------------------------------------------------------------ mutex / condvar (Horizon semantics)
// Mutex word: owner handle | WAITERS_BIT. Waiting threads sleep on the global cond and are handed ownership.

static uint32_t *u32p(uint64_t a) { return (uint32_t *)(uintptr_t)a; }

// Try to take mutex `m` for `tag`, or mark it contended. Returns true if acquired. Uses CAS so a
// concurrent user-space unlock (owner storing 0) is never overwritten.
static bool mutex_acquire_or_mark(uint64_t m, uint32_t tag) {
    for (;;) {
        uint32_t v = __atomic_load_n(u32p(m), __ATOMIC_SEQ_CST);
        if (v == 0) {
            if (__atomic_compare_exchange_n(u32p(m), &v, tag, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
        } else {
            if ((v & WAITERS_BIT) ||
                __atomic_compare_exchange_n(u32p(m), &v, v | WAITERS_BIT, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return false;
        }
    }
}

// Pick a thread waiting on mutex `addr` and give it ownership. Caller holds g_klock.
static void mutex_release(uint64_t addr) {
    KThread *next = NULL;
    int count = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext) {
        if (t->wait_kind == WAIT_MUTEX && t->wait_addr == addr) {
            if (!next || t->prio < next->prio) next = t;
            count++;
        }
    }
    if (!next) {
        __atomic_store_n(u32p(addr), 0, __ATOMIC_SEQ_CST);
        return;
    }
    __atomic_store_n(u32p(addr), next->handle | (count > 1 ? WAITERS_BIT : 0), __ATOMIC_SEQ_CST);
    next->wait_kind = WAIT_NONE;
    next->wait_result = R_OK;
    wake(next);
}

KThread *g_waitlist;

// At the end: the wakers take the most urgent waiter and, among equals, the first found - the longest waiting, as
// Horizon (first in, first out within a priority). Added at the head, the latest waiter won every tie.
static void waitlist_add(KThread *t) {
    KThread **p = &g_waitlist;
    while (*p) p = &(*p)->wnext;
    t->wnext = NULL;
    *p = t;
}
static void waitlist_remove(KThread *t) {
    for (KThread **p = &g_waitlist; *p; p = &(*p)->wnext)
        if (*p == t) { *p = t->wnext; return; }
}

// Block until wait_kind is cleared by a waker, timeout, or a reboot. Caller holds g_klock.
// CancelSynchronization doesn't end these waits (mutex, condition variable, address arbiter), as on Horizon: its flag
// is for the thread's next WaitSynchronization only. Ending them used the flag up there (a cancel meant to wake a
// thread out of a WaitSynchronization could be lost), and the SDK's untimed condition variable wait treats any
// result but success as fatal.
static uint32_t block_current(int64_t timeout_ns) {
    KThread *t = t_cur;
    struct timespec ts;
    if (timeout_ns >= 0) deadline(&ts, timeout_ns);
    t->wait_since = plat_now_ns();
    if (t->held_core >= 0) { core_give(t); t->core_pending = true; }  // (taken back once g_klock is released)
    waitlist_add(t);
    while (t->wait_kind != WAIT_NONE) {
        if (g_rt_unwind) {  // reboot: give up the wait (the thread unwinds when its svc returns)
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_CANCELLED;
            break;
        }
        if (!kwait(timeout_ns, &ts)) {
            if (t->wait_kind == WAIT_NONE) break;  // (woken just as the time ran out: the waker's result stands)
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_TIMEOUT;
            break;
        }
    }
    waitlist_remove(t);
    return t->wait_result;
}

// (diagnostics) the last KTRACE_N condition variable (untimed waits) / mutex kernel calls, lock-free, for the [hang] dump: what each
// thread did with which key / mutex word, and the words before and after. LARECOMP_KTRACE=0 turns it off.
enum { KT_WAIT, KT_WAIT_END, KT_SIGNAL, KT_LOCK, KT_LOCK_END, KT_UNLOCK };
#define KTRACE_N 256
typedef struct { uint64_t ns, tid, addr, addr2; uint32_t w0, w1, w2, arg, kind; } KTrace;
static KTrace ktrace[KTRACE_N];
static uint64_t ktrace_n;  // (__atomic builtins)
static int ktrace_on = -1;
static void kt(uint32_t kind, uint64_t addr, uint64_t addr2, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t arg) {
    if (ktrace_on < 0) ktrace_on = !getenv("LARECOMP_KTRACE") || atoi(getenv("LARECOMP_KTRACE")) != 0;
    if (!ktrace_on) return;
    KTrace *e = &ktrace[__atomic_fetch_add(&ktrace_n, 1, __ATOMIC_RELAXED) % KTRACE_N];
    *e = (KTrace){plat_now_ns(), t_cur ? t_cur->id : 0, addr, addr2, w0, w1, w2, arg, kind};
}
static uint32_t rdw(uint64_t a) { return a ? __atomic_load_n(u32p(a), __ATOMIC_SEQ_CST) : 0; }
// Keys used with timed waits (periodic pollers, e.g. a 1 ms timer thread) would fill the ring within a second: their
// waits and signals are left out (g_klock).
static uint64_t kt_timed[16];
static bool kt_timed_key(uint64_t key, bool add) {
    for (int i = 0; i < 16; i++) {
        if (kt_timed[i] == key) return true;
        if (!kt_timed[i] && add) { kt_timed[i] = key; return true; }
    }
    return false;
}

static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    pthread_mutex_lock(&g_klock);
    uint32_t v = __atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    kt(KT_LOCK, addr, 0, v, 0, owner, tag);
    if (v != (owner | WAITERS_BIT)) {
        pthread_mutex_unlock(&g_klock);
        return R_OK;
    }
    KThread *t = t_cur;
    t->wait_kind = WAIT_MUTEX;
    t->wait_addr = addr;
    t->wait_tag = tag;
    uint32_t r = block_current(-1);
    kt(KT_LOCK_END, addr, 0, rdw(addr), 0, 0, r);
    pthread_mutex_unlock(&g_klock);
    return r == R_CANCELLED ? R_OK : r;
}

static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    pthread_mutex_lock(&g_klock);
    uint32_t before = rdw(addr);
    mutex_release(addr);
    kt(KT_UNLOCK, addr, 0, before, rdw(addr), 0, 0);
    pthread_mutex_unlock(&g_klock);
    return R_OK;
}

static uint32_t svc_wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    static long late_us = -1;  // (test) LARECOMP_DEBUG_CV_LATE_WAIT=<us>: every condition variable wait starts that late
    if (late_us < 0) late_us = getenv("LARECOMP_DEBUG_CV_LATE_WAIT") ? atol(getenv("LARECOMP_DEBUG_CV_LATE_WAIT")) : 0;
    if (late_us > 0) usleep((useconds_t)late_us);  // (forces notify-before-wait races in the game's code: hle/delegate_null.c)
    pthread_mutex_lock(&g_klock);
    KThread *t = t_cur;
    uint32_t mbefore = rdw(mutex), kbefore = rdw(key);
    t->wait_kind = WAIT_CONDVAR;
    t->wait_addr = key;
    t->wait_mutex = mutex;
    t->wait_tag = tag;
    // Guest signalers may use the waiter flag to skip the syscall. Publish it
    // before giving another guest thread the mutex on the fast path.
    __atomic_store_n(u32p(key), 1, __ATOMIC_SEQ_CST);
    mutex_release(mutex);
    bool traced = !kt_timed_key(key, timeout >= 0);
    if (traced) kt(KT_WAIT, key, mutex, kbefore, mbefore, rdw(mutex), 0xffffffffu);
    // Timed out / cancelled: returns without the mutex, as Horizon does - nn::os takes it again itself (TimedWait on
    // 0xEA01 calls the critical section's Enter). Taking it here as well left the thread holding it when Enter ran:
    // Enter saw its own handle in the lock word and ArbitrateLock waited on itself forever (issue #19's thread dump: a
    // controller thread's timer-event wait).
    uint32_t r = block_current(timeout);
    if (traced) kt(KT_WAIT_END, key, mutex, rdw(key), rdw(mutex), 0, r);
    pthread_mutex_unlock(&g_klock);
    return r;
}

static void svc_signal_process_wide_key(uint64_t key, int32_t count) {
    pthread_mutex_lock(&g_klock);
    uint32_t kbefore = rdw(key);
    int woken = 0;
    bool any_left = false;
    for (;;) {
        if (count > 0 && woken >= count) break;
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        woken++;
        // the woken thread must reacquire its mutex
        uint64_t m = best->wait_mutex;
        best->wait_result = R_OK;
        if (mutex_acquire_or_mark(m, best->wait_tag)) {
            best->wait_kind = WAIT_NONE;
            wake(best);
        } else {
            best->wait_kind = WAIT_MUTEX;
            best->wait_addr = m;
        }
    }
    for (KThread *t = g_waitlist; t; t = t->wnext)
        if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key) any_left = true;
    if (!any_left) __atomic_store_n(u32p(key), 0, __ATOMIC_SEQ_CST);
    if (!kt_timed_key(key, false)) kt(KT_SIGNAL, key, 0, kbefore, rdw(key), (uint32_t)woken, (uint32_t)count);
    pthread_mutex_unlock(&g_klock);
}

// ------------------------------------------------------------------ address arbiter
enum { ARB_WAIT_LESS = 0, ARB_DEC_WAIT_LESS = 1, ARB_WAIT_EQ = 2 };
enum { ARB_SIGNAL = 0, ARB_SIGNAL_INC_EQ = 1, ARB_SIGNAL_MOD_EQ = 2 };

static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    bool wait;
    if (type == ARB_WAIT_LESS) wait = cur < value;
    else if (type == ARB_DEC_WAIT_LESS) {
        // Atomically, as Horizon: the game changes these words in user space (exclusive load / store, no kernel
        // lock), and a plain store of the value read before overwrote such a change - a lost signal.
        uint32_t v = (uint32_t)cur;
        while ((wait = (int32_t)v < value) &&
               !__atomic_compare_exchange_n(u32p(addr), &v, v - 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    } else if (type == ARB_WAIT_EQ) wait = cur == value;
    else { pthread_mutex_unlock(&g_klock); return R_INVALID_ENUM; }
    if (!wait) { pthread_mutex_unlock(&g_klock); return R_INVALID_STATE; }
    if (timeout == 0) { pthread_mutex_unlock(&g_klock); return R_TIMEOUT; }
    t_cur->wait_kind = WAIT_ARBITER;
    t_cur->wait_addr = addr;
    uint32_t r = block_current(timeout);
    pthread_mutex_unlock(&g_klock);
    return r;
}

static int arbiter_wake(uint64_t addr, int32_t count) {  // (the most urgent waiters first, as Horizon)
    int woken = 0;
    while (count <= 0 || woken < count) {
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        best->wait_kind = WAIT_NONE;
        best->wait_result = R_OK;
        wake(best);
        woken++;
    }
    return woken;
}

// The word at addr from `expected` to `desired` if it still holds `expected` (user space may change it any time).
static bool arbiter_update(uint64_t addr, int32_t expected, int32_t desired) {
    uint32_t e = (uint32_t)expected;
    return __atomic_compare_exchange_n(u32p(addr), &e, (uint32_t)desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    pthread_mutex_lock(&g_klock);
    uint32_t r = R_OK;
    if (type == ARB_SIGNAL) {
        arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_INC_EQ) {
        if (!arbiter_update(addr, value, value + 1)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_MOD_EQ) {
        int waiting = 0;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) waiting++;
        int32_t nv;
        if (count <= 0) nv = waiting > 0 ? value - 2 : value + 1;
        else nv = waiting == 0 ? value + 1 : (waiting <= count ? value - 1 : value);
        if (!arbiter_update(addr, value, nv)) r = R_INVALID_STATE;
        else arbiter_wake(addr, count);
    } else {
        r = R_INVALID_ENUM;
    }
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ wait synchronization

static uint32_t svc_wait_synchronization(uint64_t handles_ptr, int32_t count, int64_t timeout, int32_t *index) {
    pthread_mutex_lock(&g_klock);
    struct timespec ts;
    if (timeout > 0) deadline(&ts, timeout);
    KThread *t = t_cur;
    uint32_t *hs = (uint32_t *)(uintptr_t)handles_ptr;
    uint32_t r;
    if (ENV("LARECOMP_VSYNC_BT")) {  // (debug) who waits for the display's vsync event: the game's frame loop
        extern uint32_t vi_vsync_handle(void);
        static int shown;
        for (int i = 0; i < count && shown < 2; i++)
            if (hs[i] && hs[i] == vi_vsync_handle()) {
                shown++;
                LOG("[vsync-bt] wait on vsync (%d handles, timeout %lld) lr %llx:\n", count, (long long)timeout,
                    (unsigned long long)(t ? t->cpu.x[30] : 0));
                plat_print_backtrace();
            }
    }
    for (;;) {
        for (int i = 0; i < count; i++) {
            KObject *o = handle_get(hs[i]);
            if (!o) { r = R_INVALID_HANDLE; goto out; }
            if (o->signaled) { *index = i; r = R_OK; goto out; }
        }
        if (timeout == 0) { r = R_TIMEOUT; goto out; }  // (before the cancel: a poll leaves it for the next real wait)
        if (t->cancel) { t->cancel = false; r = R_CANCELLED; goto out; }
        if (g_rt_unwind) { r = R_CANCELLED; goto out; }
        t->in_sync_wait = true;
        t->wait_since = plat_now_ns();
        t->sync_handles = handles_ptr, t->sync_count = count;
        t->snext = g_syncwaiters;
        g_syncwaiters = t;
        bool ok = kwait(timeout < 0 ? -1 : timeout, &ts);
        for (KThread **p = &g_syncwaiters; *p; p = &(*p)->snext)
            if (*p == t) { *p = t->snext; break; }
        t->in_sync_wait = false;
        if (!ok) { r = R_TIMEOUT; goto out; }
    }
out:
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ debug output
static void debug_string(uint64_t p, uint64_t len) {
    fprintf(stderr, "[guest] %.*s", (int)len, (const char *)(uintptr_t)p);
    if (len && ((const char *)(uintptr_t)p)[len - 1] != '\n') fputc('\n', stderr);
}

// ------------------------------------------------------------------ SVC dispatch
static int trace_svc = -1;

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc);

static _Atomic uint64_t svc_wait_ns[32][0x80], svc_calls[32][0x80];
static int prof_svc = -1;

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc);
void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    if (t_cur) t_cur->activity_syscall_pc = pc;
    rt_unwind_point();
    svc_entry(c, imm, pc);
    rt_unwind_point();
    if (t_cur) t_cur->activity_syscall_pc = 0;
    kernel_core_resume();
    rt_unwind_point();
}

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc) {
    if (prof_svc < 0) prof_svc = ENV("LARECOMP_PROF_SVC") != NULL;
    if (prof_svc && imm < 0x80) {
        uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3], lr = c->x[30];
        uint32_t h0 = imm == 0x18 && a2 ? *(uint32_t *)(uintptr_t)a1 : 0;
        uint64_t t0 = plat_now_ns();
        svc_impl(c, imm, pc);
        uint64_t dt = plat_now_ns() - t0;
        static _Atomic int nslow;
        if (((t_cur && t_cur->id == 80 && (imm == 0x18 || imm == 0x34)) || (dt > 10000000 && imm != 0x0b && imm != 0x1c)) && nslow < 20000) {
            nslow++;
            LOG("[slow] t%llu svc%02x %llums a=%llx,%llx,%llx,%llx h0=%x lr=%llx\n", (unsigned long long)(t_cur ? t_cur->id : 0), imm,
                (unsigned long long)(dt / 1000000), (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, h0, (unsigned long long)lr);
        }
        unsigned tid = t_cur ? (unsigned)(t_cur->id & 31) : 31;
        svc_wait_ns[tid][imm] += dt;
        svc_calls[tid][imm]++;
        static _Atomic uint64_t last;
        uint64_t now = plat_now_ns();
        if (now - last > 2000000000ull) {
            last = now;
            for (int t = 0; t < 32; t++) {
                int any = 0;
                for (int i = 0; i < 0x80; i++)
                    if (svc_calls[t][i]) {
                        if (!any) { LOG("[svcprof] t%d", t); any = 1; }
                        LOG(" %02x:%llu/%llums", i, (unsigned long long)svc_calls[t][i], (unsigned long long)(svc_wait_ns[t][i] / 1000000));
                        svc_calls[t][i] = 0; svc_wait_ns[t][i] = 0;
                    }
                if (any) LOG("\n");
            }
        }
        return;
    }
    if (trace_svc < 0) trace_svc = getenv("LARECOMP_TRACE_SVC") != NULL;
    if (!trace_svc) return svc_impl(c, imm, pc);
    uint64_t in[4] = {c->x[0], c->x[1], c->x[2], c->x[3]}, t0 = plat_now_ns();
    svc_impl(c, imm, pc);
    LOG("[svc] %02x(%llx, %llx, %llx, %llx) -> %llx %llx %llx  @%llx thread %x %.2f ms (at %.1f)\n", imm, in[0], in[1], in[2],
        in[3], c->x[0], c->x[1], c->x[2], pc, t_cur ? t_cur->handle : 0, (plat_now_ns() - t0) / 1e6, t0 / 1e6);
}

static bool activity_waiting(const KThread *t) {
    return t->activity_sleeping || t->wait_kind != WAIT_NONE || t->in_sync_wait;
}

static void activity_wait_until_stopped(KThread *t) {
    while (__atomic_load_n(&t->activity_paused, __ATOMIC_RELAXED) &&
           t->started && !t->finished && !t->activity_parked &&
           !activity_waiting(t) && !g_rt_unwind) {
        struct timespec until;
        deadline(&until, 1000000);
        pthread_cond_timedwait(&activity_changed, &g_klock, &until);
    }
}

static uint32_t svc_set_thread_activity(uint32_t handle, uint32_t activity) {
    if (activity > 1) return R_INVALID_ENUM;
    bool had_core = kernel_core_leave();
    pthread_mutex_lock(&g_klock);
    KObject *object = handle_get(handle);
    uint32_t result = R_INVALID_HANDLE;
    if (object && object->type == KOBJ_THREAD) {
        KThread *t = (KThread *)object;
        result = R_INVALID_STATE;
        if (t != t_cur && !t->finished && !!activity != __atomic_load_n(&t->activity_paused, __ATOMIC_RELAXED)) {
            __atomic_store_n(&t->activity_paused, activity != 0, __ATOMIC_RELAXED);
            if (activity) activity_wait_until_stopped(t);
            else wake(t);
            if (ENV("ROSE_TRACE_THREAD_ACTIVITY"))
                LOG("[activity] %#x %s by %#x (parked %d, waiting %d)\n", handle, activity ? "paused" : "resumed",
                    kernel_current_thread_handle(), t->activity_parked, activity_waiting(t));
            result = R_OK;
        }
    }
    pthread_mutex_unlock(&g_klock);
    kernel_core_enter(had_core);
    return result;
}

static uint32_t svc_get_paused_context(uint64_t out, uint32_t handle) {
    struct {
        uint64_t gpr[29], fp, lr, sp, pc;
        uint32_t psr;
        __uint128_t vectors[32];
        uint32_t fpcr, fpsr;
        uint64_t tpidr;
    } context = {0};
    _Static_assert(sizeof context == 0x320, "AArch64 Horizon thread context");
    bool had_core = kernel_core_leave();
    pthread_mutex_lock(&g_klock);
    KObject *object = handle_get(handle);
    uint32_t result = R_INVALID_HANDLE;
    if (object && object->type == KOBJ_THREAD) {
        KThread *t = (KThread *)object;
        result = R_INVALID_STATE;
        activity_wait_until_stopped(t);
        if (__atomic_load_n(&t->activity_paused, __ATOMIC_RELAXED) &&
            (t->activity_parked || activity_waiting(t) || !t->started)) {
            const Cpu *cpu = t->active ? t->active : &t->cpu;
            const unsigned first = t->activity_syscall_pc ? 19 : 0;
            memcpy(context.gpr + first, cpu->x + first, (29 - first) * sizeof cpu->x[0]);
            context.fp = cpu->x[29];
            context.lr = cpu->x[30];
            context.sp = cpu->sp;
            context.pc = t->activity_syscall_pc ? t->activity_syscall_pc : cpu->x[30];
            context.psr = cpu->nzcv;
            memcpy(context.vectors, cpu->v, sizeof context.vectors);
            context.fpcr = cpu->fpcr;
            context.fpsr = cpu->fpsr;
            context.tpidr = cpu->tpidr;
            result = R_OK;
        }
    }
    pthread_mutex_unlock(&g_klock);
    kernel_core_enter(had_core);
    if (!result) memcpy((void *)(uintptr_t)out, &context, sizeof context);
    return result;
}

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc) {
    uint64_t *x = c->x;
    {   // (debug) LARECOMP_LOG_SLEEPS=1: sleeps and timed waits of 5 ms or more, once per caller (the frame limiter)
        static int on = -1;
        if (on < 0) on = getenv("LARECOMP_LOG_SLEEPS") != NULL;
        int64_t ns = imm == 0x0B ? (int64_t)x[0] : imm == 0x18 ? (int64_t)x[3] : imm == 0x1C || imm == 0x34 ? (int64_t)x[3] : 0;
        if (on && ns >= 5000000 && ns < 1000000000) {
            static uint64_t seen[64];
            static int n;
            bool known = false;
            for (int i = 0; i < n; i++) known |= seen[i] == c->x[30];
            if (!known && n < 64) {
                seen[n++] = c->x[30];
                LOG("[sleep] svc %#x %.2f ms from lr %llx thread %u\n", imm, ns / 1e6, (unsigned long long)c->x[30], t_cur ? t_cur->handle : 0);
            }
        }
    }
    switch (imm) {
    case 0x01: {  // SetHeapSize
        uint64_t size = x[1];
        if (ENV("ROSE_TRACE_MEMORY")) LOG("[kernel] SetHeapSize %#llx\n", size);
        if (size > HEAP_MAX) { x[0] = R_OUT_OF_RESOURCE; break; }
        heap_size = size;
        region_remove(HEAP_BASE);
        if (size) region_add(HEAP_BASE, size, 5, 3);
        x[0] = R_OK;
        x[1] = HEAP_BASE;
        break;
    }
    case 0x02: case 0x03: x[0] = R_OK; break;  // SetMemoryPermission / SetMemoryAttribute
    case 0x04:  // MapMemory(dst, src, size): src is inaccessible while mapped, so copying is equivalent
        memcpy((void *)x[0], (void *)x[1], x[2]);
        region_add(x[0], x[2], 0xB, 3);
        x[0] = R_OK;
        break;
    case 0x05:  // UnmapMemory(dst, src, size): copy back
        memcpy((void *)x[1], (void *)x[0], x[2]);
        region_remove(x[0]);
        x[0] = R_OK;
        break;
    case 0x06:  // QueryMemory(out_info, _, addr)
        query_memory(x[2], x[0]);
        x[0] = R_OK;
        x[1] = 0;
        break;
    case 0x07: LOG("ExitProcess\n"); exit(0);
    case 0x08: {  // CreateThread(_, entry, arg, stack_top, prio, core)
        KThread *t = thread_new(x[1], x[2], x[3], (int)x[4], (int)(int32_t)x[5]);
        t->handle = kernel_new_handle(&t->obj);
        LOG("[kernel] CreateThread entry=%llx stack=%llx prio=%d core=%d -> %x\n", x[1], x[3], (int)x[4], (int)(int32_t)x[5], t->handle);
        x[0] = R_OK;
        x[1] = t->handle;
        break;
    }
    case 0x09: {  // StartThread
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_THREAD) { x[0] = R_INVALID_HANDLE; break; }
        thread_start((KThread *)o);
        x[0] = R_OK;
        break;
    }
    case 0x0A: longjmp(t_cur->unwind, 1);  // ExitThread: back to thread_main, which signals the thread object
    case 0x0B: {  // SleepThread (in slices of at most 50 ms: a reboot doesn't wait out a long sleep)
        int64_t ns = (int64_t)x[0];
        extern bool game_frame_limiter_sleep(uint64_t lr);
        if (game_frame_limiter_sleep(c->x[30]) && getenv("LARECOMP_LOG_LIMITER")) {  // (debug) is x19 the frame object?
            static int n;
            if (n++ < 5) LOG("[limiter] sleep %.2f ms x19 %llx [+0x98] %f [+0x68] %llu\n", ns / 1e6, (unsigned long long)x[19],
                             (x[19] >> 32 == 0x72 || x[19] >> 32 == 0x70) ? *(float *)(uintptr_t)(x[19] + 0x98) : 0.0f,
                             (x[19] >> 32 == 0x72 || x[19] >> 32 == 0x70) ? (unsigned long long)*(uint64_t *)(uintptr_t)(x[19] + 0x68) : 0ull);
        }
        bool had_core = t_cur && t_cur->held_core >= 0;  // (sleeping and yielding let the core's other threads run)
        core_give(t_cur);
        if (ns <= 0) { sched_yield(); if (had_core) core_take(t_cur); break; }
        pthread_mutex_lock(&g_klock);
        t_cur->activity_sleeping = true;
        pthread_cond_broadcast(&activity_changed);
        pthread_mutex_unlock(&g_klock);
        for (uint64_t end = plat_now_ns() + (uint64_t)ns, now; !g_rt_unwind && (now = plat_now_ns()) < end;) {
            uint64_t d = end - now < 50000000 ? end - now : 50000000;
            struct timespec ts = {(time_t)(d / 1000000000), (long)(d % 1000000000)};
            nanosleep(&ts, NULL);
            g_blocked_ns += plat_now_ns() - now;
        }
        pthread_mutex_lock(&g_klock);
        t_cur->activity_sleeping = false;
        pthread_mutex_unlock(&g_klock);
        rt_unwind_point();
        if (had_core) core_take(t_cur);
        break;
    }
    case 0x0C: {  // GetThreadPriority(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->prio : 0;
        break;
    }
    case 0x0D: {  // SetThreadPriority
        KObject *o = handle_get((uint32_t)x[0]);
        if (o) ((KThread *)o)->prio = (int)x[1];
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        break;
    }
    case 0x0E: {  // GetThreadCoreMask(_, _, handle)
        KObject *o = handle_get((uint32_t)x[2]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->core : 0;
        x[2] = 0xF;
        break;
    }
    case 0x0F: {  // SetThreadCoreMask(handle, ideal core, mask) (core exclusion: kernel.c core_assign)
        uint32_t h = (uint32_t)x[0];
        KObject *o = h == 0xFFFF8000u ? (t_cur ? &t_cur->obj : NULL) : handle_get(h);
        if (!o || o->type != KOBJ_THREAD) { x[0] = R_INVALID_HANDLE; break; }
        core_assign((KThread *)o, (int)(int32_t)x[1], x[2]);
        static int n;
        if (n++ < 64) LOG("[kernel] SetThreadCoreMask %x ideal %d mask %#llx: core %d%s\n", h, (int)(int32_t)x[1],
                          (unsigned long long)x[2], ((KThread *)o)->core, ((KThread *)o)->pinned ? " (pinned)" : "");
        x[0] = R_OK;
        break;
    }
    case 0x10: x[0] = t_cur->core; break;  // GetCurrentProcessorNumber
    case 0x11: case 0x12: case 0x17: {  // SignalEvent / ClearEvent / ResetSignal
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o) x[0] = R_INVALID_HANDLE;
        else {
            KObject *ev = o->type == KOBJ_EVENT ? o : NULL;
            if (!ev) x[0] = R_INVALID_HANDLE;
            else {
                if (imm == 0x11) kernel_signal(ev);
                else if (imm == 0x17 && !ev->signaled) { x[0] = R_INVALID_STATE; pthread_mutex_unlock(&g_klock); break; }
                else ev->signaled = false;
                x[0] = R_OK;
            }
        }
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_SHMEM) { x[0] = R_INVALID_HANDLE; break; }
        KSharedMem *s = (KSharedMem *)o;
        memset((void *)x[1], 0, x[2]);
        s->guest_addr = x[1];  // HLE services write straight into the guest's mapping
        region_add(x[1], x[2], 6, 3);
        if (s->on_map) s->on_map(s);
        x[0] = R_OK;
        break;
    }
    case 0x14: region_remove(x[1]); x[0] = R_OK; break;  // UnmapSharedMemory
    case 0x15: {  // CreateTransferMemory(_, addr, size, perm)
        KTransferMem *t = calloc(1, sizeof *t);
        t->obj.type = KOBJ_TMEM;
        t->addr = x[1];
        t->size = x[2];
        x[0] = R_OK;
        x[1] = kernel_new_handle(&t->obj);
        break;
    }
    case 0x16:  // CloseHandle
        pthread_mutex_lock(&g_klock);
        handle_close((uint32_t)x[0]);
        pthread_mutex_unlock(&g_klock);
        x[0] = R_OK;
        break;
    case 0x18: {  // WaitSynchronization(_, handles, count, timeout)
        int32_t idx = -1;
        x[0] = svc_wait_synchronization(x[1], (int32_t)x[2], (int64_t)x[3], &idx);
        x[1] = (uint32_t)idx;
        break;
    }
    case 0x19: {  // CancelSynchronization
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (o && o->type == KOBJ_THREAD) {
            ((KThread *)o)->cancel = true;
            wake((KThread *)o);
            x[0] = R_OK;
        } else x[0] = R_INVALID_HANDLE;
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x1A: x[0] = svc_arbitrate_lock((uint32_t)x[0], x[1], (uint32_t)x[2]); break;
    case 0x1B: x[0] = svc_arbitrate_unlock(x[0]); break;
    case 0x1C: x[0] = svc_wait_process_wide_key(x[0], x[1], (uint32_t)x[2], (int64_t)x[3]); break;
    case 0x1D: svc_signal_process_wide_key(x[0], (int32_t)x[1]); x[0] = R_OK; break;
    case 0x1E: x[0] = rt_ticks(); break;
    case 0x1F: {  // ConnectToNamedPort(_, name)
        uint32_t h = ipc_connect_named_port((const char *)(uintptr_t)x[1]);
        x[0] = h ? R_OK : R_NOT_FOUND;
        x[1] = h;
        break;
    }
    case 0x21: {  // SendSyncRequest (the thread waits in the kernel for the service: its core is free meanwhile)
        bool core = kernel_core_leave();
        x[0] = ipc_handle_request(c, (uint32_t)x[0]);
        kernel_core_enter(core);
        break;
    }
    case 0x22: {  // SendSyncRequestWithUserBuffer(buf, size, handle)
        uint64_t saved = c->tpidrro;
        c->tpidrro = x[0];
        bool core = kernel_core_leave();
        x[0] = ipc_handle_request(c, (uint32_t)x[2]);
        kernel_core_enter(core);
        c->tpidrro = saved;
        break;
    }
    case 0x24: x[0] = R_OK; x[1] = 0x81; break;  // GetProcessId
    case 0x25: {  // GetThreadId(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? ((KThread *)o)->id : 0;
        break;
    }
    case 0x26:  // Break
        if (x[0] & 0x80000000u) { LOG("[kernel] Break notification %llx\n", x[0]); x[0] = R_OK; break; }
        if (x[2] == sizeof(uint32_t)) {
            for (int i = 0; i < nregions; i++) {
                const Region *r = &regions[i];
                if (!(r->perm & 1) || x[1] < r->addr || r->size < sizeof(uint32_t) ||
                    x[1] - r->addr > r->size - sizeof(uint32_t)) continue;
                uint32_t value;
                memcpy(&value, (const void *)(uintptr_t)x[1], sizeof value);
                LOG("[kernel] Break result %#x (module %u, description %u)\n", value, value & 0x1ff, value >> 9);
                break;
            }
        }
        FATAL("svcBreak(reason=%llx, info=%llx, size=%llx) at %llx\n", x[0], x[1], x[2], pc);
    case 0x27: debug_string(x[0], x[1]); x[0] = R_OK; break;
    case 0x29: {  // GetInfo(_, id0, handle, id1)
        uint32_t id0 = (uint32_t)x[1];
        uint64_t v = 0;
        uint32_t r = R_OK;
        switch (id0) {
        case 0: v = 0xF; break;
        case 1: v = 0xFFFFFFFFFFFFFFFFull; break;
        case 2: v = ALIAS_BASE; break;
        case 3: v = ALIAS_SIZE; break;
        case 4: v = HEAP_BASE; break;
        case 5: v = HEAP_MAX; break;
        case 6: case 21: v = 0xCD500000ull; break;  // application memory (3.2 GB, as on hardware)
        case 7: case 22: v = heap_size + 0x4000000; break;
        case 8: v = 0; break;
        case 9: v = 0; break;
        case 11: v = ((uint64_t)arc4random() << 32) | arc4random(); break;
        case 12: v = GUEST_LO; break;
        case 13: v = GUEST_HI - GUEST_LO; break;
        case 14: v = STACK_BASE; break;
        case 15: v = STACK_SIZE; break;
        case 16: v = process_system_resource_size; break;
        case 17: v = 0; break;
        case 18: v = process_program_id; break;
        case 20: v = 0; break;
        default: r = R_INVALID_ENUM; LOG("[kernel] GetInfo unknown id %u/%llu\n", id0, x[3]);
        }
        x[0] = r;
        x[1] = v;
        if (ENV("ROSE_TRACE_MEMORY")) LOG("[kernel] GetInfo %u -> %#llx (result %#x)\n", id0, v, r);
        break;
    }
    case 0x2C:  // MapPhysicalMemory(addr, size)
        if (ENV("ROSE_TRACE_MEMORY")) LOG("[kernel] MapPhysicalMemory %#llx size %#llx\n", x[0], x[1]);
        x[0] = map_physical_memory(x[0], x[1]);
        break;
    case 0x2D:  // UnmapPhysicalMemory
        if (ENV("ROSE_TRACE_MEMORY")) LOG("[kernel] UnmapPhysicalMemory %#llx size %#llx\n", x[0], x[1]);
        x[0] = unmap_physical_memory(x[0], x[1]);
        break;
    case 0x32: x[0] = svc_set_thread_activity((uint32_t)x[0], (uint32_t)x[1]); break;
    case 0x33: x[0] = svc_get_paused_context(x[0], (uint32_t)x[1]); break;
    case 0x34: x[0] = svc_wait_for_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int64_t)x[3]); break;
    case 0x35: x[0] = svc_signal_to_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int32_t)x[3]); break;
    case 0x45: {  // CreateEvent -> w1 writable, w2 readable
        KObject *ev = calloc(1, sizeof *ev);
        ev->type = KOBJ_EVENT;
        x[0] = R_OK;
        x[1] = kernel_new_handle(ev);
        x[2] = kernel_new_handle(ev);
        if (ENV("LARECOMP_PROF_SVC")) LOG("[evt] guest w=%llx r=%llx lr=%llx\n", (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[30]);
        break;
    }
    default:
        FATAL("unimplemented svc 0x%x at %llx (x0=%llx x1=%llx x2=%llx)\n", imm, pc, x[0], x[1], x[2]);
    }
}

// Reboot, step 1: stop every guest thread (see rt_unwind_point) and join it. `idle` keeps the window responsive.
void kernel_stop_threads(void (*idle)(void)) {
    g_rt_unwind = 1;
    uint64_t t0 = plat_now_ns(), logged = t0;
    for (;;) {
        int live = 0;
        pthread_mutex_lock(&g_klock);
        for (KThread *t = g_threads; t; t = t->anext)
            if (t->started && !t->finished) { live++; wake(t); }
        pthread_cond_broadcast(&g_nothread_cond);
        pthread_mutex_unlock(&g_klock);
        if (!live) break;
        uint64_t now = plat_now_ns();
        if (now - logged > 3000000000ull) {  // (a thread that never reaches a safe point: who and where)
            logged = now;
            LOG("[reboot] still waiting for %d guest threads after %llums:\n", live, (unsigned long long)((now - t0) / 1000000));
            for (KThread *t = g_threads; t; t = t->anext)
                if (t->started && !t->finished)
                    LOG("[reboot]   thread %llu (entry %llx) pc %llx lr %llx wait %d sync %d\n", (unsigned long long)t->id,
                        (unsigned long long)t->entry, (unsigned long long)t->cpu.pc, (unsigned long long)t->cpu.x[30],
                        t->wait_kind, t->in_sync_wait);
        }
        if (idle) idle();
        usleep(2000);
    }
    int n = 0;
    for (KThread *t = g_threads; t; t = t->anext)
        if (t->started) {
#ifdef _WIN32
            if (!guest_thread_join(t->host)) FATAL("Could not join a game thread.\n");
#else
            pthread_join(t->host, NULL);
#endif
            n++;
        }
    LOG("[reboot] %d guest threads stopped in %llums\n", n, (unsigned long long)((plat_now_ns() - t0) / 1000000));
}

// (diagnostics) every guest thread and what it waits on, with the guest frame chain (x29 / x30 pairs on the guest
// stack: the game function that waits). Doesn't wait for g_klock: a hang may hold it (then says so).
void kernel_dump_threads(const char *prefix) {
    bool locked = false;
    for (int i = 0; i < 100 && !(locked = pthread_mutex_trylock(&g_klock) == 0); i++) usleep(1000);
    if (!locked) LOG("%s g_klock held for 100+ ms: read without it\n", prefix);
    static const char *const kinds[] = {"-", "mutex", "condvar", "arbiter"};
    extern const char *hle_name_at(uint64_t pc);
    uint64_t now = plat_now_ns();
    for (KThread *t = g_threads; t; t = t->anext) {
        if (!t->started || t->finished) continue;
        bool waiting = t->wait_kind != WAIT_NONE || t->in_sync_wait;
        const Cpu *tc = t->active ? t->active : &t->cpu;  // (inside a fiber: the fiber's registers and stack)
        const char *hle = hle_name_at(tc->pc);  // (pc: the last call through dispatch; an HLE one: its name)
        LOG("%s thread %llu h %x prio %d core %d entry %llx pc %llx%s%s%s lr %llx wait %s addr %llx mutex %llx tag %x%s%s for %llu ms\n",
            prefix, (unsigned long long)t->id, t->handle, t->prio, t->core, (unsigned long long)t->entry,
            (unsigned long long)tc->pc, hle ? " (" : "", hle ? hle : "", hle ? ")" : "", (unsigned long long)tc->x[30],
            (unsigned)t->wait_kind < 4 ? kinds[t->wait_kind] : "?", (unsigned long long)t->wait_addr,
            (unsigned long long)t->wait_mutex, t->wait_tag,
            t->in_sync_wait ? " in WaitSynchronization" : "", t->cancel ? " (cancel pending)" : "",
            waiting ? (unsigned long long)((now - t->wait_since) / 1000000) : 0ull);
        if (t->wait_kind == WAIT_CONDVAR || t->wait_kind == WAIT_MUTEX) {
            uint64_t m = t->wait_kind == WAIT_CONDVAR ? t->wait_mutex : t->wait_addr;
            LOG("%s   mutex word %x%s\n", prefix, *(volatile uint32_t *)(uintptr_t)m,
                t->wait_kind == WAIT_CONDVAR ? "" : " (waiting to be handed it)");
        }
        for (int i = 0; t->in_sync_wait && i < t->sync_count && i < 8; i++) {
            uint32_t h = ((const uint32_t *)(uintptr_t)t->sync_handles)[i];
            KObject *o = h > 0x100 && h - 0x100 < MAX_HANDLES ? handles[h - 0x100] : NULL;
            LOG("%s   handle %x type %d%s\n", prefix, h, o ? (int)o->type : 0, o && o->signaled ? " signaled" : "");
        }
        uint64_t fp = tc->x[29];  // guest frames: [fp] = caller's fp, [fp + 8] = return address
        // (any guest memory: fiber stacks are the game's own, not the kernel's thread stacks)
        for (int i = 0; i < 12 && fp >= GUEST_LO && fp < GUEST_HI && !(fp & 15); i++) {
            LOG("%s   frame %d: lr %llx\n", prefix, i, (unsigned long long)*(uint64_t *)(uintptr_t)(fp + 8));
            uint64_t up = *(uint64_t *)(uintptr_t)fp;
            if (up <= fp) break;
            fp = up;
        }
    }
    {   // the kernel trace: oldest first
        static const char *const kn[] = {"cv-wait", "cv-wait-end", "cv-signal", "arb-lock", "arb-lock-end", "arb-unlock"};
        uint64_t n = __atomic_load_n(&ktrace_n, __ATOMIC_RELAXED), first = n > KTRACE_N ? n - KTRACE_N : 0;
        LOG("%s kernel trace, last %llu of %llu (ms before now; words before -> after):\n", prefix,
            (unsigned long long)(n - first), (unsigned long long)n);
        for (uint64_t i = first; i < n; i++) {
            const KTrace *e = &ktrace[i % KTRACE_N];
            long long ago = (long long)(now - e->ns) / 1000000;
            switch (e->kind) {
            case KT_WAIT: LOG("%s  -%lld t%llu cv-wait key %llx (%x) mutex %llx %x -> %x\n", prefix, ago,
                              (unsigned long long)e->tid, (unsigned long long)e->addr, e->w0, (unsigned long long)e->addr2,
                              e->w1, e->w2); break;
            case KT_WAIT_END: LOG("%s  -%lld t%llu cv-wait-end key %llx (%x) mutex %llx (%x) r %x\n", prefix, ago,
                                  (unsigned long long)e->tid, (unsigned long long)e->addr, e->w0, (unsigned long long)e->addr2,
                                  e->w1, e->arg); break;
            case KT_SIGNAL: LOG("%s  -%lld t%llu cv-signal key %llx %x -> %x count %d woke %u\n", prefix, ago,
                                (unsigned long long)e->tid, (unsigned long long)e->addr, e->w0, e->w1, (int)e->arg, e->w2); break;
            default: LOG("%s  -%lld t%llu %s mutex %llx %x -> %x owner %x tag/r %x\n", prefix, ago, (unsigned long long)e->tid,
                         kn[e->kind < 6 ? e->kind : 0], (unsigned long long)e->addr, e->w0, e->w1, e->w2, e->arg);
            }
        }
    }
    if (locked) pthread_mutex_unlock(&g_klock);
}

// The hang dump, one facility for the whole runtime. LARECOMP_HANG_DUMP=<s> (default 30, 0 off), checked every
// second from the main guest thread's start:
// - the main guest thread in one kernel wait that long (startup hangs on Windows with few cores leave no other trace)
// - the renderer's own checks (runtime/nvn/rqueue.c, kernel_hang_hooks): no frame presented twice that long after the
//   GPU device setup, presenting stopped that long, or one noted host wait (GPU fence, queue, nextDrawable /
//   vkAcquire...) that long
// -> "[hang]" lines: why, the renderer's state (render thread queue, what each noted thread waits on), every guest
// thread with its kernel wait and guest frames, and the kernel trace. At most 6 dumps per run.
static bool (*hang_check_fn)(uint64_t limit_ns, char *why, size_t n);
static void (*hang_state_fn)(const char *prefix);
void kernel_hang_hooks(bool (*check)(uint64_t limit_ns, char *why, size_t n), void (*state)(const char *prefix)) {
    __atomic_store_n(&hang_state_fn, state, __ATOMIC_RELEASE);
    __atomic_store_n(&hang_check_fn, check, __ATOMIC_RELEASE);
}
static void *hang_watch(void *arg) {
    uint64_t s = (uint64_t)(uintptr_t)arg, dumped_since = 0;
    for (int dumps = 0; dumps < 6;) {
        sleep(1);
        char why[256];
        int n = 0;
        pthread_mutex_lock(&g_klock);
        KThread *m = g_main_thread;  // (the current boot's: kernel_reset clears it)
        uint64_t since = m ? m->wait_since : 0, now = plat_now_ns();
        bool stuck = m && m->started && !m->finished && (m->wait_kind != WAIT_NONE || m->in_sync_wait) && since < now &&
                     now - since >= s * 1000000000ull && since != dumped_since;
        pthread_mutex_unlock(&g_klock);
        if (stuck) {
            n = snprintf(why, sizeof why, "main guest thread in one kernel wait for %llu s", (unsigned long long)s);
            dumped_since = since;
        }
        bool (*check)(uint64_t, char *, size_t) = __atomic_load_n(&hang_check_fn, __ATOMIC_ACQUIRE);  // (every second: it keeps its own "reported" state)
        if (check && check(s * 1000000000ull, why + n + (n ? 2 : 0), sizeof why - (size_t)n - 2)) {
            if (n) why[n] = ';', why[n + 1] = ' ';
            n = 1;
        }
        if (!n) continue;
        LOG("[hang] ===== %s =====\n", why);
        void (*state)(const char *) = __atomic_load_n(&hang_state_fn, __ATOMIC_ACQUIRE);
        if (state) state("[hang]");
        kernel_dump_threads("[hang]");
        LOG("[hang] =====\n");
        dumps++;
    }
    return NULL;
}

// Reboot, step 2 (threads stopped): a fresh kernel. Kernel objects are leaked rather than freed: host statics
// can still point at some (vi.c's vsync event, signalled by its host timer thread).
void kernel_reset(void) {
    pthread_mutex_lock(&g_klock);
    for (KThread *t = g_threads, *next; t; t = next) {
        next = t->anext;
        pthread_cond_destroy(&t->cond);
        free(t);
    }
    g_threads = NULL;
    g_main_thread = NULL;
    g_waitlist = NULL;
    g_syncwaiters = NULL;
    memset(handles, 0, sizeof handles);
    pthread_mutex_lock(&regions_lock);
    nregions = 0;
    pthread_mutex_unlock(&regions_lock);
    heap_size = 0;
    tls_next = TLS_BASE;
    next_thread_id = 0x50;
    g_rt_unwind = 0;
    pthread_mutex_unlock(&g_klock);
}

void kernel_init(void) {
    // Reserve the heap, alias, stack, and TLS regions.
    region_add(TLS_BASE, TLS_SIZE, 0xC, 3);
    for (int i = 0; i < g_nmodules; i++) {
        Module *m = &g_modules[i];
        region_add(m->base + m->text_off, m->ro_off - m->text_off, 3, 5);
        region_add(m->base + m->ro_off, m->data_off - m->ro_off, 3, 1);
        region_add(m->base + m->data_off, m->size - m->data_off, 4, 3);
    }
}

KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    KObject *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    *w = kernel_new_handle(ev);
    *r = kernel_new_handle(ev);
    if (ENV("LARECOMP_PROF_SVC")) { const char *s = plat_symbol((uint64_t)(uintptr_t)__builtin_return_address(0), NULL); LOG("[evt] hle w=%x r=%x from %s\n", *w, *r, s ? s : "?"); }
    return ev;
}

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) {
    KSharedMem *s = calloc(1, sizeof *s);
    s->obj.type = KOBJ_SHMEM;
    s->size = size;
    s->on_map = on_map;
    *handle = kernel_new_handle(&s->obj);
    return s;
}
