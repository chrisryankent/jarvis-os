/*
 * =============================================================================
 * JARVIS AI OS — Linux compatibility layer (kernel/linux.c)
 * Language: C17
 *
 * Runs unmodified Linux x86-64 programs, the way WSL1 does on Windows: the
 * program's system calls are carried out by the JARVIS kernel.
 *
 *   loader      ELF64 position-independent programs (PIE) and static-PIE;
 *               dynamically linked programs get their interpreter
 *               (ld-linux-x86-64.so.2), which then loads the shared
 *               libraries with mmap. The initial stack carries argv, envp
 *               and the auxiliary vector exactly as Linux lays it out.
 *   files       a Linux root at /kryzen/linux (/lib, /usr, /etc, /tmp ...);
 *               paths under /kryzen are the JARVIS files themselves;
 *               /dev/null, /dev/zero, /dev/urandom, /dev/tty, /proc/self/exe
 *   memory      mmap (anonymous and file), munmap, mprotect, brk, with
 *               demand paging; arch_prctl sets the FS base for thread-local
 *               storage (switched per process by the scheduler)
 *   system calls about 90 of the x86-64 Linux calls (see linux_syscall);
 *               anything else returns ENOSYS and is reported once in the log
 *
 * Not supported yet: fork/clone/execve (one process per program),
 * threads, sockets, signals being delivered (handlers are accepted),
 * programs linked at a fixed low address (non-PIE executables).
 * =============================================================================
 */

#include "kernel.h"
#include "crypto.h"
#include <string.h>
#include <stdio.h>

void usermode_enter(uint64_t entry, uint64_t user_stack);
void usermode_resume(const void *frame);                   /* kernel/syscall_entry.S */
extern uint64_t syscall_kernel_rsp;                        /* top of the current kernel stack */
void proc_set_fs_base(uint64_t v);
uint64_t proc_get_fs_base(void);

#define LX_ROOT        "/kryzen/linux"
#define LX_MAX         64         /* Linux programs at once (Firefox alone runs about ten processes) */
#define LX_FDS         1024       /* open files per program (tor and browsers want about a thousand) */
#define LX_MAIN_BASE   0x0000555555554000ULL
#define LX_INTERP_BASE 0x00007FFE00000000ULL
#define LX_MMAP_TOP    0x00007FF000000000ULL
#define LX_STACK_TOP   0x00007FFFFFFFF000ULL
#define LX_STACK_PAGES 2048                 /* 8 MB, demand paged */
#define LX_BRK_PAGES   262144               /* 1 GB of address space for brk */
#define LX_LOW_BRK_BASE 0x0000010000000000ULL  /* heap of a fixed-address (non-PIE) program */

#define EPERM 1
#define ENOENT 2
#define EBADF 9
#define EAGAIN 11
#define ENOMEM 12
#define EIO 5
#define EACCES 13
#define EFAULT 14
#define EEXIST 17
#define ENOTDIR 20
#define EISDIR 21
#define EINVAL 22
#define EMFILE 24
#define ENFILE 23
#define ENOEXEC 8
#define EINTR 4
#define ENOTTY 25
#define ESPIPE 29
#define ERANGE 34
#define ENOSYS 38
#define ENOTEMPTY 39
#define ECHILD 10
#define EAFNOSUPPORT 97
#ifndef ECONNREFUSED
#define ECONNREFUSED 111
#endif
#define ENOTCONN 107
#define ECONNRESET 104
#define EPIPE_ 32
#define ENETUNREACH 101
#define EOPNOTSUPP 95
#define EDESTADDRREQ 89
#define ETIMEDOUT_ 110
#define EISCONN_ 106
#define ESRCH_ 3
#define EPROTONOSUPPORT_ 93
#define ENAMETOOLONG_ 36
#define ETOOMANYREFS_ 109
#define ENODEV_ 19
#define ENOSPC_ 28
#define EOPNOTSUPP_ 95
#define E2BIG_ 7
#define EADDRINUSE_ 98
#define EMSGSIZE_ 90

enum { FD_FREE = 0, FD_STDIN, FD_STDOUT, FD_FILE, FD_FATFILE, FD_DIR, FD_NULL, FD_ZERO, FD_RANDOM, FD_PIPE, FD_SOCK, FD_SPAIR, FD_SHM,
       FD_EVENT, FD_EPOLL, FD_TIMER, FD_SIGNAL, FD_INOTIFY,
       FD_LINK };                   /* FD_LINK: O_PATH|O_NOFOLLOW on a symbolic link: the link itself (path = its Linux path) */

typedef struct {
    int      type;
    int      vfd;                   /* FD_FILE: VFS descriptor */
    int      flags;                 /* open flags */
    int      cloexec;
    uint64_t off;
    int      dirpos;                /* FD_DIR: next entry */
    int      pipe;                  /* FD_PIPE: pipe index, else -1 */
    int      pipe_wr;               /* FD_PIPE: 1 = write end, 0 = read end */
    int      pipe2;                 /* FD_SPAIR: the pipe this end writes to (it reads `pipe`) */
    int      sock;                  /* FD_SOCK: kernel socket (tcp_* / udp_*), -1 = not connected yet */
    int      sock_dgram;            /* FD_SOCK: 1 = UDP, 0 = TCP */
    uint32_t sock_ip;               /* FD_SOCK: peer address (host order) and port */
    uint16_t sock_port;
    uint16_t bound_port;            /* FD_SOCK: bind(); FD_SPAIR from a local connection: its own port */
    int      listener;              /* FD_SOCK: listen() -> index in g_lsn + 1, 0 = not listening */
    int      shm;                   /* FD_SHM: index in g_shm + 1 */
    int      unix_s;                /* FD_SOCK / FD_SPAIR: AF_UNIX (path in `path`: "/x/y" or "@abstract") */
    int      obj;                   /* FD_EVENT / FD_EPOLL: index in g_evt / g_ep + 1 */
    char     path[256];             /* JARVIS path */
} lx_fd_t;

/* ---- pipes (Linux pipe/pipe2, and the | between programs) ------------------
 * A fixed pool of 64 KB ring buffers. Each pipe counts how many descriptors
 * hold its read end and its write end (across all processes, since fork and
 * dup share them); the buffer is freed when both reach zero. A read blocks
 * while the pipe is empty and a writer still exists, and returns 0 (end of
 * file) once the last writer closes; a write blocks while the pipe is full,
 * and fails with EPIPE once the last reader closes. */
#define LX_PIPES    512
#define LX_PIPE_CAP 65536
typedef struct {
    int      used;
    int      readers, writers;
    uint32_t head, tail, count;
    uint8_t *buf;
    uint64_t wtotal, rtotal;        /* bytes ever written / read: where passed descriptors sit (SCM_RIGHTS) */
} lx_pipe_t;
static lx_pipe_t g_pipe[LX_PIPES];

/* The caller's user registers at a system call, laid out exactly as
 * usermode_resume (kernel/syscall_entry.S) reads them, so a fork() child can
 * resume with the parent's full register set and rax = 0. */
typedef struct __attribute__((aligned(16))) {
    uint8_t  fx[512];
    uint64_t pad;                                           /* offset 512 */
    uint64_t r15, r14, r13, r12, rbp, rbx, r9, r8, r10, rdx, rsi, rdi, r11, rcx, rsp;
} lx_uframe_t;

#define LX_ENV_MAX 256             /* environment variables a program starts with (execve) */
#define LX_ARGV_MAX 2048           /* arguments (package scripts pass dozens: update-alternatives --slave ...) */
#define LX_ARGS_BYTES 32768        /* their text */
#define LX_ENV_BYTES 32768

typedef struct {
    uint32_t pid;
    int      space;
    lx_fd_t *fd;                    /* LX_FDS entries: this slot's table (lx_fdtab), shared by its threads */
    char     cwd[256];              /* JARVIS path */
    char     exe[256];              /* JARVIS path */
    uint64_t brk_start, brk_cur;
    uint64_t mmap_top;
    char     args[LX_ARGS_BYTES];   /* argv strings, NUL-separated */
    int      argc;
    char     env[8192];             /* extra environment ("K=V\0K=V\0"): replaces defaults of the same name */
    int      envc;
    uint32_t warned[8];             /* unsupported calls already reported */
    int      nwarned;
    int      trace;                 /* log every system call (/kryzen/linux/.trace exists) */
    uint32_t uid, gid;              /* who it runs as: root, or the desktop's owner (linux_exec_as) */
    uint32_t umask;                 /* file mode creation mask: 022 to begin with */
    int      forked;                /* started by fork: resume from uframe, not lx_main */
    uint64_t fs_base;              /* parent's TLS base, for a forked child */
    lx_uframe_t uframe;             /* parent's user registers at the fork call */
    /* threads (clone with CLONE_THREAD) share everything above; see g_lxt */
    int      nthreads;              /* threads besides the first one */
    volatile uint32_t lock_owner;   /* thread inside a system call (only once there are threads) */
    uint64_t clear_tid;             /* set_tid_address of the first thread */
    /* signals: handlers (rt_sigaction layout), pending and blocked sets, alternate stack, alarm */
    struct { uint64_t handler, flags, restorer, mask; } sigact[65];
    volatile uint64_t sigpending;
    uint64_t sigblocked;
    uint64_t altstack_sp, altstack_size;
    int      altstack_off;          /* SS_DISABLE */
    uint64_t alarm_at;              /* uptime tick of SIGALRM, 0 = none */
    uint64_t alarm_interval;        /* recurring ITIMER_REAL interval in 10 ms ticks */
} lx_proc_t;

typedef struct { int64_t sec, usec; } lx_timeval_t;
typedef struct { lx_timeval_t interval, value; } lx_itimerval_t;
typedef struct {
    uint32_t size;
    uint32_t policy;
    uint64_t flags;
    int32_t nice;
    uint32_t priority;
    uint64_t runtime, deadline, period;
    uint32_t util_min, util_max;
} lx_sched_attr_t;

static lx_proc_t g_lx[LX_MAX];
static int lx_signal_pending(lx_proc_t *L);

/* What exec needs while it builds a program's arguments: per program slot
 * (an exec that succeeds never returns, so nothing could free a per-call
 * copy), allocated the first time a slot runs a program. */
typedef struct {
    char     argbuf[LX_ARGS_BYTES], envbuf[LX_ENV_BYTES];
    char    *argptr[LX_ARGV_MAX + 1], *envptr[LX_ENV_MAX + 1];
    char    *nargv[2][LX_ARGV_MAX + 4];                 /* #! interpreters, by depth parity */
    uint64_t argv_p[LX_ARGV_MAX + 1], envp_p[LX_ENV_MAX + 1];
} lx_xbuf_t;
static lx_xbuf_t *g_xbuf[LX_MAX];
static lx_fd_t *g_fdtab[LX_MAX];

/* The descriptor table of a program slot (LX_FDS entries, made the first
 * time the slot is used and kept). */
static lx_fd_t *lx_fdtab(int slot)
{
    if (!g_fdtab[slot]) g_fdtab[slot] = (lx_fd_t *)kmalloc_large(sizeof(lx_fd_t) * LX_FDS);
    return g_fdtab[slot];
}

static lx_xbuf_t *lx_xbuf(lx_proc_t *L)
{
    int s = (int)(L - g_lx);
    if (!g_xbuf[s]) g_xbuf[s] = (lx_xbuf_t *)kmalloc_large(sizeof(lx_xbuf_t));
    return g_xbuf[s];
}

/* A free program slot, claimed at once (two programs starting together
 * must not get the same one). */
#define LX_PID_CLAIMED 0xFFFFFFFEu
static int lx_claim_slot(void)
{
    uint64_t f;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    int s = -1;
    for (int i = 0; i < LX_MAX && s < 0; i++)
        if (!g_lx[i].pid || (g_lx[i].pid != LX_PID_CLAIMED && !proc_exists(g_lx[i].pid))) { g_lx[i].pid = LX_PID_CLAIMED; s = i; }
    if (f & 0x200) __asm__ volatile ("sti" ::: "memory");
    return s;
}

/* ---- threads -------------------------------------------------------------------
 * A Linux program is one lx_proc_t (files, memory map, folder ...). Each
 * further thread is its own kernel process that shares that record and the
 * address space; what is the thread's own lives here. */
#define LX_THREADS 1024           /* threads of all Linux programs together (a browser runs hundreds) */
typedef struct {
    uint32_t tid;                   /* its kernel process; 0 = free */
    uint32_t leader;                /* pid of the program's first thread */
    int      group;                 /* index in g_lx */
    uint64_t tls, clear_tid;
    lx_uframe_t uframe;             /* where it starts: the clone() caller's registers, new stack */
    uint64_t alt_sp, alt_size;      /* its own sigaltstack (Go gives every thread one) */
    int      alt_off;
} lx_thread_t;
static lx_thread_t g_lxt[LX_THREADS];

static lx_thread_t *lx_thread_of(uint32_t tid);

/* The calling thread's signal stack: sigaltstack is per thread on Linux.
 * The first thread's lives in the program record. */
typedef struct { uint64_t *sp, *size; int *off; } lx_alt_t;
static lx_alt_t lx_alt(lx_proc_t *L)
{
    lx_thread_t *t = lx_thread_of(kthread_current_pid());
    if (t) return (lx_alt_t){ &t->alt_sp, &t->alt_size, &t->alt_off };
    return (lx_alt_t){ &L->altstack_sp, &L->altstack_size, &L->altstack_off };
}

static lx_thread_t *lx_thread_of(uint32_t tid)
{
    if (!tid) return NULL;
    for (int i = 0; i < LX_THREADS; i++) if (g_lxt[i].tid == tid) return &g_lxt[i];
    return NULL;
}

static lx_proc_t *lx_cur(void)
{
    uint32_t pid = kthread_current_pid();
    for (int i = 0; i < LX_MAX; i++) if (g_lx[i].pid == pid) return &g_lx[i];
    lx_thread_t *t = lx_thread_of(pid);
    if (t && g_lx[t->group].pid == t->leader) return &g_lx[t->group];
    return NULL;
}

/* The running Linux program with this pid, or the one a thread with this id
 * belongs to (/proc/<tid> works on Linux too); NULL if there is none. */
static lx_proc_t *proc_lx(uint32_t pid)
{
    if (!pid || pid == LX_PID_CLAIMED) return NULL;
    for (int i = 0; i < LX_MAX; i++) if (g_lx[i].pid == pid && proc_exists(pid)) return &g_lx[i];
    lx_thread_t *t = lx_thread_of(pid);
    if (t && g_lx[t->group].pid == t->leader && t->leader) return &g_lx[t->group];
    return NULL;
}

static uint64_t lx_cli(void) { uint64_t f; __asm__ volatile ("pushfq; pop %0; cli" : "=r"(f) :: "memory"); return f; }
static void lx_sti(uint64_t f) { if (f & 0x200) __asm__ volatile ("sti" ::: "memory"); }

/* One thread of a program in a system call at a time (system calls are
 * preemptible and the program's record is shared). Released while a thread
 * waits (sleep, futex, pipe, socket, child), so the others can go on. */
static void lx_lock(lx_proc_t *L)
{
    if (!L || !L->nthreads) return;
    uint32_t me = kthread_current_pid();
    for (;;) {
        uint64_t f = lx_cli();
        if (!L->lock_owner || L->lock_owner == me) { L->lock_owner = me; lx_sti(f); return; }
        lx_sti(f);
        kthread_yield();
    }
}

static void lx_unlock(lx_proc_t *L)
{
    if (L && L->lock_owner == kthread_current_pid()) L->lock_owner = 0;
}

/* Around anything that waits: returns whether the lock was held. */
static int lx_release(void)
{
    lx_proc_t *L = lx_cur();
    if (!L || L->lock_owner != kthread_current_pid()) return 0;
    L->lock_owner = 0;
    return 1;
}
static void lx_reacquire(int held) { if (held) lx_lock(lx_cur()); }

static void lx_sleep(uint32_t ticks)
{
    int held = lx_release();
    kthread_sleep(ticks);
    lx_reacquire(held);
}
#define LX_WAIT(expr) ({ int _h = lx_release(); __typeof__(expr) _r = (expr); lx_reacquire(_h); _r; })

int linux_is_current(void) { return lx_cur() != NULL; }

/* ---- local servers: listen/accept on 127.0.0.1 ----
 * A connection to a port a Linux program listens on (tor's SOCKS port,
 * a development server ...) never leaves the PC: it is two pipes, one each
 * way, the same as socketpair(). The network stack is not involved. */
#define LX_LISTENERS 32
#define LX_BACKLOG   16
typedef struct { int used, refs; uint16_t port; char upath[112]; int q_rd[LX_BACKLOG], q_wr[LX_BACKLOG]; uint16_t q_port[LX_BACKLOG]; int head, count; } lx_listener_t;
static lx_listener_t g_lsn[LX_LISTENERS];
static uint16_t g_lport_next = 40000;

static lx_listener_t *listener_on(uint16_t port)
{
    for (int i = 0; i < LX_LISTENERS; i++) if (g_lsn[i].used && !g_lsn[i].upath[0] && g_lsn[i].port == port) return &g_lsn[i];
    return NULL;
}

/* AF_UNIX servers, by path ("/tmp/.X11-unix/X1") or abstract name ("@name"). */
static lx_listener_t *listener_unix(const char *key)
{
    for (int i = 0; i < LX_LISTENERS; i++) if (g_lsn[i].used && g_lsn[i].upath[0] && !strcmp(g_lsn[i].upath, key)) return &g_lsn[i];
    return NULL;
}

/* ---- futex ---- */
#define LX_FUTEX_WAITERS 2048
static struct { uint32_t tid; int space; uint64_t addr; uint32_t bitset; volatile int woken; } g_fw[LX_FUTEX_WAITERS];

static int futex_wake(int space, uint64_t addr, int n, uint32_t bitset)
{
    int woke = 0;
    uint64_t f = lx_cli();
    for (int i = 0; i < LX_FUTEX_WAITERS && woke < n; i++) {
        if (!g_fw[i].tid || g_fw[i].woken || g_fw[i].space != space || g_fw[i].addr != addr || !(g_fw[i].bitset & bitset)) continue;
        g_fw[i].woken = 1;
        proc_wake_early(g_fw[i].tid);
        woke++;
    }
    lx_sti(f);
    return woke;
}

/* ---- paths ---------------------------------------------------------------------- */
static void lx_norm(char *p)
{
    char tmp[512], *parts[96];
    int np = 0;
    snprintf(tmp, sizeof(tmp), "%s", p);
    char *s = tmp;
    while (*s) {
        while (*s == '/') *s++ = 0;
        if (!*s) break;
        char *st = s;
        while (*s && *s != '/') s++;
        if (*s) *s++ = 0;
        if (!strcmp(st, ".")) continue;
        if (!strcmp(st, "..")) { if (np) np--; continue; }
        if (np < 96) parts[np++] = st;
    }
    size_t o = 0;
    for (int i = 0; i < np && o < 250; i++) o += (size_t)snprintf(p + o, 256 - o, "/%s", parts[i]);
    if (!o) { p[0] = '/'; p[1] = 0; }
}

/* ---- merged /usr and symbolic links --------------------------------------------
 * The Linux root follows current Debian: /bin, /sbin, /lib, /lib64 are
 * aliases of the folders under /usr. Symbolic links (from packages, or made
 * by programs with symlink()) are kept in a table saved at
 * /kryzen/linux/var/lib/dpkg/kryzen-symlinks; the JARVIS file system itself
 * has no links. Paths are resolved component by component, like Linux. */
#define LX_LINKS     16384                /* the built-in layers make ~4,900; room for apt installs */
#define LX_LINK_FILE LX_ROOT "/var/lib/dpkg/kryzen-symlinks"

typedef struct { char path[200]; char target[200]; int next; } lx_link_t;
static lx_link_t g_link[LX_LINKS];
static int g_link_bucket[8192], g_nlinks, g_links_loaded, g_links_dirty;

static const char *const g_usr_alias[] = { "bin", "sbin", "lib", "lib32", "lib64", "libx32" };

static uint32_t link_hash(const char *p)
{
    uint32_t h = 2166136261u;
    for (; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return h & 8191;
}

static void links_index(void)
{
    memset(g_link_bucket, 0, sizeof(g_link_bucket));
    for (int i = 0; i < g_nlinks; i++) {
        uint32_t b = link_hash(g_link[i].path);
        g_link[i].next = g_link_bucket[b];
        g_link_bucket[b] = i + 1;
    }
}

static void links_load(void)
{
    if (g_links_loaded) return;
    g_links_loaded = 1;
    g_nlinks = 0;
    long size = vfs_size(LX_LINK_FILE);
    if (size > 0) {
        char *buf = (char *)(size + 1 >= (long)LARGE_ALLOC_THRESHOLD ? kmalloc_large((size_t)size + 1) : kmalloc((size_t)size + 1));
        if (buf) {
            vfs_read_file(LX_LINK_FILE, buf, (size_t)size + 1);
            for (char *p = buf; *p && g_nlinks < LX_LINKS;) {
                char *eol = strchr(p, '\n');
                if (!eol) eol = p + strlen(p);
                char *tab = memchr(p, '\t', (size_t)(eol - p));
                if (tab && tab - p < 200 && eol - tab - 1 < 200 && p[0] == '/') {
                    lx_link_t *l = &g_link[g_nlinks++];
                    memcpy(l->path, p, (size_t)(tab - p)); l->path[tab - p] = 0;
                    memcpy(l->target, tab + 1, (size_t)(eol - tab - 1)); l->target[eol - tab - 1] = 0;
                }
                p = *eol ? eol + 1 : eol;
            }
            if (size + 1 >= (long)LARGE_ALLOC_THRESHOLD) kfree_large(buf, (size_t)size + 1); else kfree(buf);
        }
    }
    links_index();
}

/* Writes the table out if it changed. */
void linux_links_save(void)
{
    if (!g_links_dirty) return;
    size_t cap = (size_t)g_nlinks * 402 + 1;
    char *buf = (char *)(cap >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(cap) : kmalloc(cap));
    if (!buf) return;
    size_t o = 0;
    for (int i = 0; i < g_nlinks; i++) o += (size_t)snprintf(buf + o, cap - o, "%s\t%s\n", g_link[i].path, g_link[i].target);
    vfs_write_file(LX_LINK_FILE, buf, o);
    if (cap >= LARGE_ALLOC_THRESHOLD) kfree_large(buf, cap); else kfree(buf);
    g_links_dirty = 0;
}

static int link_find(const char *path)
{
    links_load();
    for (int i = g_link_bucket[link_hash(path)]; i; i = g_link[i - 1].next)
        if (!strcmp(g_link[i - 1].path, path)) return i - 1;
    return -1;
}

/* The target of a symbolic link (Linux path), or NULL. The merged-/usr
 * folders read as links to usr/... the way they do on Debian. */
const char *linux_link_get(const char *path)
{
    static char alias[16];
    for (size_t i = 0; i < sizeof(g_usr_alias) / sizeof(g_usr_alias[0]); i++)
        if (path[0] == '/' && !strcmp(path + 1, g_usr_alias[i])) { snprintf(alias, sizeof(alias), "usr/%s", g_usr_alias[i]); return alias; }
    int i = link_find(path);
    return i >= 0 ? g_link[i].target : NULL;
}

int linux_link_set(const char *path, const char *target)
{
    if (strlen(path) >= 200 || strlen(target) >= 200 || path[0] != '/') return -1;
    int i = link_find(path);
    if (i >= 0) { snprintf(g_link[i].target, sizeof(g_link[i].target), "%s", target); g_links_dirty = 1; return 0; }
    if (g_nlinks >= LX_LINKS) return -1;
    lx_link_t *l = &g_link[g_nlinks];
    snprintf(l->path, sizeof(l->path), "%s", path);
    snprintf(l->target, sizeof(l->target), "%s", target);
    uint32_t b = link_hash(path);
    l->next = g_link_bucket[b];
    g_link_bucket[b] = ++g_nlinks;
    g_links_dirty = 1;
    return 0;
}

int linux_link_remove(const char *path)
{
    int i = link_find(path);
    if (i < 0) return -1;
    g_link[i] = g_link[--g_nlinks];
    links_index();
    g_links_dirty = 1;
    return 0;
}

/* Calls fn for every link directly inside the Linux folder `dir`. */
void linux_links_in(const char *dir, void (*fn)(void *ctx, const char *name, const char *target), void *ctx)
{
    links_load();
    size_t dl = strcmp(dir, "/") ? strlen(dir) : 0;
    if (!dl)
        for (size_t i = 0; i < sizeof(g_usr_alias) / sizeof(g_usr_alias[0]); i++) {
            char t[16];
            snprintf(t, sizeof(t), "usr/%s", g_usr_alias[i]);
            char d[200];
            snprintf(d, sizeof(d), "%s/usr/%s", LX_ROOT, g_usr_alias[i]);
            if (vfs_is_dir(d)) fn(ctx, g_usr_alias[i], t);
        }
    for (int i = 0; i < g_nlinks; i++) {
        const char *p = g_link[i].path;
        if (!strncmp(p, dir, dl) && p[dl] == '/' && p[dl + 1] && !strchr(p + dl + 1, '/')) fn(ctx, p + dl + 1, g_link[i].target);
    }
}

/* Resolves a normalized absolute Linux path: merged /usr, then symbolic
 * links in every component (and the last one too, if follow_last). */
void linux_canon(const char *in, char *out, int follow_last)
{
    char cur[512];
    snprintf(cur, sizeof(cur), "%s", in);
    lx_norm(cur);
    for (int iter = 0; iter < 40; iter++) {
        /* /bin/... -> /usr/bin/... */
        for (size_t i = 0; i < sizeof(g_usr_alias) / sizeof(g_usr_alias[0]); i++) {
            size_t l = strlen(g_usr_alias[i]);
            if (cur[0] == '/' && !strncmp(cur + 1, g_usr_alias[i], l) && (cur[1 + l] == 0 || cur[1 + l] == '/')) {
                char t[512];
                snprintf(t, sizeof(t), "/usr%s", cur);
                snprintf(cur, sizeof(cur), "%s", t);
                break;
            }
        }
        if (!strncmp(cur, "/kryzen", 7) && (cur[7] == 0 || cur[7] == '/')) break;
        int changed = 0;
        size_t n = strlen(cur);
        for (size_t e = 1; e <= n && !changed; e++) {
            if (e < n && cur[e] != '/') continue;
            if (e == n && !follow_last) break;
            char prefix[512];
            memcpy(prefix, cur, e);
            prefix[e] = 0;
            int li = link_find(prefix);
            if (li < 0) continue;
            const char *t = g_link[li].target;
            char next[1024];
            if (t[0] == '/') snprintf(next, sizeof(next), "%s%s", t, cur + e);
            else {
                char *slash = strrchr(prefix, '/');
                *slash = 0;
                snprintf(next, sizeof(next), "%s/%s%s", prefix, t, cur + e);
            }
            snprintf(cur, sizeof(cur), "%.511s", next);
            lx_norm(cur);
            changed = 1;
        }
        if (!changed) break;
    }
    snprintf(out, 256, "%s", cur);
}

/* Absolute, normalized Linux path for a path a program passed in. */
static void lx_abs(lx_proc_t *L, int dirfd, const char *in, char *full)
{
    if (in[0] == '/') snprintf(full, 512, "%s", in);
    else {
        const char *base = L->cwd;
        if (dirfd >= 0 && dirfd < LX_FDS && L->fd[dirfd].type == FD_DIR) base = L->fd[dirfd].path;
        /* the base is a JARVIS path: turn it back into the Linux view */
        if (!strncmp(base, LX_ROOT, strlen(LX_ROOT))) {
            const char *rest = base + strlen(LX_ROOT);
            snprintf(full, 512, "%s/%s", *rest ? rest : "", in);
        } else snprintf(full, 512, "%s/%s", base, in);
    }
    lx_norm(full);
}

/* Linux path (as the program sees it) -> JARVIS path. Returns a special
 * file type, or 0 for an ordinary path. */
static int lx_path_f(lx_proc_t *L, int dirfd, const char *in, char *out, int follow)
{
    char full[512];
    lx_abs(L, dirfd, in, full);
    linux_canon(full, full, follow);
    if (!strcmp(full, "/dev/null")) { snprintf(out, 256, "%s", full); return FD_NULL; }
    if (!strcmp(full, "/dev/zero")) { snprintf(out, 256, "%s", full); return FD_ZERO; }
    if (!strcmp(full, "/dev/urandom") || !strcmp(full, "/dev/random")) { snprintf(out, 256, "%s", full); return FD_RANDOM; }
    if (!strcmp(full, "/dev/tty") || !strcmp(full, "/dev/stdout") || !strcmp(full, "/dev/stderr")) { snprintf(out, 256, "%s", full); return FD_STDOUT; }
    if (!strcmp(full, "/dev/stdin")) { snprintf(out, 256, "%s", full); return FD_STDIN; }
    if (!strcmp(full, "/proc/self/exe")) { snprintf(out, 256, "%s", L->exe); return 0; }
    /* /proc/<pid>/fd/N leads to the open file itself, as Linux's "magic"
     * links do: systemd changes a file's mode with chmod("/proc/self/fd/N")
     * (systemd-sysusers, so systemd's and polkitd's setup scripts need it),
     * and reopening a descriptor through it is common. Only for files and
     * folders; a pipe or socket there stays a /proc name. */
    if (follow && !strncmp(full, "/proc/", 6)) {
        const char *r = full + 6, *e;
        lx_proc_t *T = NULL;
        if (!strncmp(r, "self/", 5)) { T = L; r += 5; }
        else if (!strncmp(r, "thread-self/", 12)) { T = L; r += 12; }
        else {
            unsigned long pid = 0;
            for (e = r; *e >= '0' && *e <= '9' && pid < 0x100000000UL; e++) pid = pid * 10 + (unsigned long)(*e - '0');
            if (e != r && *e == '/') { T = pid == L->pid ? L : proc_lx((uint32_t)pid); r = e + 1; }
        }
        if (T && T->fd && !strncmp(r, "fd/", 3) && r[3] >= '0' && r[3] <= '9') {
            int fdn = 0;
            for (e = r + 3; *e >= '0' && *e <= '9' && fdn < LX_FDS; e++) fdn = fdn * 10 + (*e - '0');
            if (!*e && fdn < LX_FDS) {
                const lx_fd_t *f = &T->fd[fdn];
                if ((f->type == FD_FILE || f->type == FD_DIR || f->type == FD_FATFILE) && f->path[0]) {
                    snprintf(out, 256, "%s", f->path);
                    return 0;
                }
            }
        }
    }
    if (!strncmp(full, "/kryzen", 7) && (full[7] == 0 || full[7] == '/')) { snprintf(out, 256, "%s", full); return 0; }
    snprintf(out, 256, "%s%s", LX_ROOT, strcmp(full, "/") ? full : "");
    return 0;
}

static int lx_path(lx_proc_t *L, int dirfd, const char *in, char *out) { return lx_path_f(L, dirfd, in, out, 1); }

/* Is `in` (not followed) a symbolic link? Fills its Linux path. */
static const char *lx_is_link(lx_proc_t *L, int dirfd, const char *in, char *linux_path)
{
    char full[512];
    lx_abs(L, dirfd, in, full);
    if (full[0] == '/' && full[1] && !strchr(full + 1, '/') && linux_link_get(full)) {   /* /bin, /lib ... */
        snprintf(linux_path, 256, "%s", full);
        return linux_link_get(full);
    }
    /* resolve the folders, but not the last component */
    linux_canon(full, linux_path, 0);
    return linux_link_get(linux_path);
}

/* JARVIS path -> what the program should see */
static void lx_view(const char *jp, char *out, size_t n)
{
    size_t rl = strlen(LX_ROOT);
    if (!strncmp(jp, LX_ROOT, rl) && (jp[rl] == 0 || jp[rl] == '/')) snprintf(out, n, "%s", jp[rl] ? jp + rl : "/");
    else snprintf(out, n, "%s", jp);
}

/* ---- user memory --------------------------------------------------------------------- */
static int uok(uint64_t a, uint64_t len, int w) { return len == 0 || vm_user_range_ok(proc_current_space(), a, len, w); }

static int ustr(char *dst, size_t max, uint64_t src)
{
    for (size_t i = 0; i < max; i++) {
        if ((i == 0 || ((src + i) & 0xFFF) == 0) && !uok(src + i, 1, 0)) return -1;
        dst[i] = *(const char *)(src + i);
        if (!dst[i]) return 0;
    }
    return -1;
}

/* ---- pipes --------------------------------------------------------------------------- */
/* Creates a pipe; returns its index with both ends counted once, or -1. */
static int pipe_new(void)
{
    for (int i = 0; i < LX_PIPES; i++) {
        if (g_pipe[i].used) continue;
        uint8_t *b = (uint8_t *)kmalloc_large(LX_PIPE_CAP);
        if (!b) return -1;
        g_pipe[i] = (lx_pipe_t){ .used = 1, .readers = 1, .writers = 1, .buf = b };
        return i;
    }
    return -1;
}

/* One more descriptor now holds this fd's pipe end (dup, fork). */
static void pipe_ref(const lx_fd_t *f)
{
    if (f->type == FD_SPAIR) {                              /* socketpair end: reads one pipe, writes the other */
        if (f->pipe >= 0) g_pipe[f->pipe].readers++;
        if (f->pipe2 >= 0) g_pipe[f->pipe2].writers++;
        return;
    }
    if (f->type != FD_PIPE || f->pipe < 0) return;
    if (f->pipe_wr) g_pipe[f->pipe].writers++;
    else            g_pipe[f->pipe].readers++;
}

/* One fewer; the buffer is freed when no end is held any more. */
static void infl_release_pipe(int pipe);
static void pipe_unref_one(int pi, int writer)
{
    if (pi < 0) return;
    lx_pipe_t *p = &g_pipe[pi];
    if (writer) { if (p->writers) p->writers--; }
    else        { if (p->readers) p->readers--; }
    if (p->readers <= 0 && p->writers <= 0) {
        if (p->buf) kfree_large(p->buf, LX_PIPE_CAP);
        memset(p, 0, sizeof(*p));
        infl_release_pipe((int)(p - g_pipe));
    }
}

static void pipe_unref(const lx_fd_t *f)
{
    if (f->type == FD_SPAIR) { pipe_unref_one(f->pipe, 0); pipe_unref_one(f->pipe2, 1); return; }
    if (f->type != FD_PIPE || f->pipe < 0) return;
    lx_pipe_t *p = &g_pipe[f->pipe];
    if (f->pipe_wr) { if (p->writers) p->writers--; }
    else            { if (p->readers) p->readers--; }
    if (p->readers <= 0 && p->writers <= 0) {
        if (p->buf) kfree_large(p->buf, LX_PIPE_CAP);
        memset(p, 0, sizeof(*p));
        infl_release_pipe((int)(p - g_pipe));
    }
}

static int64_t pipe_read(lx_pipe_t *p, void *buf, size_t n, int nonblock)
{
    for (;;) {
        if (p->count) {
            size_t take = n < p->count ? n : p->count;
            for (size_t i = 0; i < take; i++) { ((uint8_t *)buf)[i] = p->buf[p->head]; p->head = (p->head + 1) % LX_PIPE_CAP; }
            p->count -= (uint32_t)take;
            p->rtotal += take;
            return (int64_t)take;
        }
        if (p->writers <= 0) return 0;                      /* every writer gone: end of file */
        if (nonblock) return -EAGAIN;
        { lx_proc_t *C = lx_cur(); if (C && lx_signal_pending(C)) return -EINTR; }
        lx_sleep(1);
    }
}

static int64_t pipe_write(lx_pipe_t *p, const void *buf, size_t n, int nonblock)
{
    size_t done = 0;
    while (done < n) {
        if (p->readers <= 0) return done ? (int64_t)done : -32;     /* EPIPE: no one will read */
        uint32_t room = LX_PIPE_CAP - p->count;
        if (!room) {
            if (nonblock) return done ? (int64_t)done : -EAGAIN;
            lx_sleep(1);
            continue;
        }
        size_t put = n - done < room ? n - done : room;
        for (size_t i = 0; i < put; i++) { p->buf[p->tail] = ((const uint8_t *)buf)[done + i]; p->tail = (p->tail + 1) % LX_PIPE_CAP; }
        p->count += (uint32_t)put;
        p->wtotal += put;
        done += put;
    }
    return (int64_t)done;
}

/* ---- kernel clients of local servers ----
 * Kernel code (the browser's web client) reaching a port a Linux program
 * listens on, such as tor's SOCKS port 9050: the same two pipes a Linux
 * connect() to 127.0.0.1 gets. net.c's tcp_* calls hand these over. */
#define LX_KLOCAL 16
static struct { int used, up, down; volatile int cancelled; } g_kloc[LX_KLOCAL];

int linux_listening(uint16_t port) { return listener_on(port) != NULL; }

int linux_local_connect(uint16_t port)
{
    uint64_t f = lx_cli();
    lx_listener_t *ls = listener_on(port);
    int h = -1;
    for (int i = 0; i < LX_KLOCAL; i++) if (!g_kloc[i].used) { h = i; break; }
    if (!ls || h < 0 || ls->count >= LX_BACKLOG) { lx_sti(f); return -1; }
    int up = pipe_new(), down = up >= 0 ? pipe_new() : -1;
    if (up < 0 || down < 0) {
        if (up >= 0) { pipe_unref_one(up, 0); pipe_unref_one(up, 1); }
        lx_sti(f);
        return -1;
    }
    uint16_t myport = g_lport_next++;
    if (g_lport_next < 40000) g_lport_next = 40000;
    int slot = (ls->head + ls->count) % LX_BACKLOG;
    ls->q_rd[slot] = up; ls->q_wr[slot] = down; ls->q_port[slot] = myport;
    ls->count++;
    g_kloc[h].used = 1; g_kloc[h].up = up; g_kloc[h].down = down; g_kloc[h].cancelled = 0;
    lx_sti(f);
    return h;
}

int linux_local_send(int h, const void *data, size_t len)
{
    if (h < 0 || h >= LX_KLOCAL || !g_kloc[h].used) return -1;
    size_t done = 0;
    while (done < len) {
        if (g_kloc[h].cancelled) return -1;
        uint64_t f = lx_cli();
        int64_t n = pipe_write(&g_pipe[g_kloc[h].up], (const uint8_t *)data + done, len - done, 1);
        lx_sti(f);
        if (n == -EAGAIN) { kthread_sleep(1); continue; }
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

/* tcp_recv's rules: the count, 0 once the server closed, -1 on timeout. */
int linux_local_recv(int h, void *buf, size_t max, int timeout_ms)
{
    if (h < 0 || h >= LX_KLOCAL || !g_kloc[h].used) return -1;
    uint64_t deadline = g_kstate.uptime_ticks + (uint64_t)timeout_ms / 10;
    for (;;) {
        if (g_kloc[h].cancelled) return -1;
        uint64_t f = lx_cli();
        int64_t n = pipe_read(&g_pipe[g_kloc[h].down], buf, max, 1);
        lx_sti(f);
        if (n >= 0) return (int)n;
        if (g_kstate.uptime_ticks >= deadline) return -1;
        kthread_sleep(1);
    }
}

/* tcp_pending's bits: 1 data, 2 the server closed. */
int linux_local_pending(int h)
{
    if (h < 0 || h >= LX_KLOCAL || !g_kloc[h].used) return 4;
    lx_pipe_t *p = &g_pipe[g_kloc[h].down];
    return (p->count ? 1 : 0) | (p->writers <= 0 ? 2 : 0);
}

void linux_local_close(int h)
{
    if (h < 0 || h >= LX_KLOCAL || !g_kloc[h].used) return;
    uint64_t f = lx_cli();
    pipe_unref_one(g_kloc[h].up, 1);
    pipe_unref_one(g_kloc[h].down, 0);
    g_kloc[h].used = 0;
    lx_sti(f);
}

void linux_local_cancel(int h)
{
    if (h < 0 || h >= LX_KLOCAL || !g_kloc[h].used) return;
    uint64_t f = lx_cli();
    g_kloc[h].cancelled = 1;
    lx_sti(f);
}

/* ---- files ---------------------------------------------------------------------------- */
static int fd_alloc(lx_proc_t *L, int from)
{
    for (int i = from; i < LX_FDS; i++) if (L->fd[i].type == FD_FREE) return i;
    return -EMFILE;
}

/* How many Linux descriptors, in every process, use each VFS file. dup()
 * and fork() share one VFS file; it is closed when the last user closes it.
 * (Before this, a fork child that closed its copy, e.g. close-on-exec at
 * execve, closed the parent's file: dash then failed reading its own script
 * with "Bad file descriptor" after running a command.) */
#define LX_VFD_MAX 1024
static uint16_t g_vfd_refs[LX_VFD_MAX];
/* The same for sockets: [0..31] TCP, [32..63] UDP (kernel socket ids). */
static uint16_t g_sock_refs[64];
static int sock_slot(const lx_fd_t *f) { return f->sock < 0 ? -1 : (f->sock_dgram ? 32 : 0) + (f->sock & 31); }

/* ---- shared memory: memfd_create, /dev/shm (shm_open), MAP_SHARED ----------
 * An object is a list of physical pages. Its descriptors count as owners of
 * the object; a mapping maps the very same pages into the program (each
 * mapped page has one more owner, pmm_ref_frame), so it lives on after the
 * descriptor is closed, and fork gives the child the same pages (kernel/vmm.c
 * PTE_SHARED). Browsers pass these between their processes. */
#define LX_SHM_MAX 512
typedef struct { int used, refs, named; uint64_t size; uint32_t npages, cap; uint64_t *frames; char name[64]; } lx_shm_t;
static lx_shm_t g_shm[LX_SHM_MAX];

static int shm_new(const char *name)
{
    uint64_t f = lx_cli();
    int s = -1;
    for (int i = 0; i < LX_SHM_MAX && s < 0; i++) if (!g_shm[i].used) { memset(&g_shm[i], 0, sizeof(g_shm[i])); g_shm[i].used = 1; s = i; }
    lx_sti(f);
    if (s >= 0) {
        g_shm[s].refs = 1;
        if (name) { snprintf(g_shm[s].name, sizeof(g_shm[s].name), "%s", name); g_shm[s].named = 1; }
    }
    return s;
}

static int shm_find(const char *name)
{
    for (int i = 0; i < LX_SHM_MAX; i++) if (g_shm[i].used && g_shm[i].named && !strcmp(g_shm[i].name, name)) return i;
    return -1;
}

static void shm_free_pages(lx_shm_t *o, uint32_t from)
{
    for (uint32_t i = from; i < o->npages; i++) if (o->frames[i]) pmm_free_frame(o->frames[i]);   /* mapped: one owner fewer */
    if (from < o->npages) o->npages = from;
}

/* New size: pages are added zeroed, or let go. */
static int shm_resize(int s, uint64_t size)
{
    lx_shm_t *o = &g_shm[s];
    uint32_t want = (uint32_t)((size + 4095) / 4096);
    if (size > (uint64_t)16 << 30) return -ENOMEM;
    if (want > o->cap) {
        uint32_t cap = o->cap ? o->cap : 16;
        while (cap < want) cap *= 2;
        uint64_t *nf = (uint64_t *)kmalloc_large((size_t)cap * 8);
        if (!nf) return -ENOMEM;
        memset(nf, 0, (size_t)cap * 8);
        if (o->frames) { memcpy(nf, o->frames, (size_t)o->npages * 8); kfree_large(o->frames, (size_t)o->cap * 8); }
        o->frames = nf;
        o->cap = cap;
    }
    while (o->npages < want) {
        uint64_t fr = pmm_alloc_frame();
        if (!fr) return -ENOMEM;
        memset((void *)fr, 0, 4096);
        o->frames[o->npages++] = fr;
    }
    if (want < o->npages) shm_free_pages(o, want);
    if (size < o->size && size % 4096) memset((uint8_t *)o->frames[size / 4096] + size % 4096, 0, 4096 - size % 4096);
    o->size = size;
    return 0;
}

static void shm_unref(int s)
{
    lx_shm_t *o = &g_shm[s];
    uint64_t irq = lx_cli();                        /* programs share the object: one count change at a time */
    if (--o->refs > 0 || o->named) { lx_sti(irq); return; }   /* a /dev/shm name keeps it until shm_unlink */
    shm_free_pages(o, 0);
    if (o->frames) kfree_large(o->frames, (size_t)o->cap * 8);
    memset(o, 0, sizeof(*o));
    lx_sti(irq);
}

/* Copies in or out at off; returns the bytes done. */
static int64_t shm_io(int s, uint64_t off, void *buf, size_t n, int write)
{
    lx_shm_t *o = &g_shm[s];
    if (write && off + n > o->size) { int e = shm_resize(s, off + n); if (e) return e; }
    if (off >= o->size) return 0;
    if (n > o->size - off) n = (size_t)(o->size - off);
    size_t done = 0;
    while (done < n) {
        uint64_t at = off + done;
        size_t k = 4096 - (size_t)(at % 4096);
        if (k > n - done) k = n - done;
        uint8_t *page = (uint8_t *)o->frames[at / 4096] + at % 4096;
        if (write) memcpy(page, (const uint8_t *)buf + done, k); else memcpy((uint8_t *)buf + done, page, k);
        done += k;
    }
    return (int64_t)done;
}

/* ---- eventfd: a counter that can be waited on ---- */
#define LX_EVT_MAX 512
static struct { int used, refs, sem; uint64_t count; } g_evt[LX_EVT_MAX];

/* ---- epoll: a list of descriptors to wait on (checked like poll) ---- */
#define LX_EP_MAX 256
#define LX_EP_FDS 256
/* fired: under EPOLLET, the events already reported and not seen to end since.
 * An edge is a change from not ready to ready; this layer sees one when a scan
 * finds the descriptor not ready, or when the program's own read or write on it
 * comes back EAGAIN, which is what an edge-triggered program waits for. */
typedef struct { int fd; uint32_t events; uint64_t data; uint32_t fired; } lx_epi_t;
static struct { int used, refs, n; lx_epi_t *items; } g_ep[LX_EP_MAX];

static int obj_new_evt(void)
{
    uint64_t f = lx_cli();
    int s = -1;
    for (int i = 0; i < LX_EVT_MAX && s < 0; i++) if (!g_evt[i].used) { memset(&g_evt[i], 0, sizeof(g_evt[i])); g_evt[i].used = g_evt[i].refs = 1; s = i; }
    lx_sti(f);
    return s;
}

static int obj_new_ep(void)
{
    lx_epi_t *items = (lx_epi_t *)kmalloc(sizeof(lx_epi_t) * LX_EP_FDS);
    if (!items) return -1;
    uint64_t f = lx_cli();
    int s = -1;
    for (int i = 0; i < LX_EP_MAX && s < 0; i++) if (!g_ep[i].used) { g_ep[i].used = g_ep[i].refs = 1; g_ep[i].n = 0; g_ep[i].items = items; s = i; }
    lx_sti(f);
    if (s < 0) kfree(items);
    return s;
}

/* A read (dir 1) or write (dir 4) on fd came back EAGAIN: the program has used
 * up what was there, so under EPOLLET the next time the descriptor is ready is a
 * new edge to report. */
static void ep_rearm(lx_proc_t *L, int fd, uint32_t dir);

/* ---- timerfd: a clock a program waits on like a file ------------------------
 * The timer counts in scheduler ticks (a hundred a second). Each time it
 * comes due its count goes up and the next due time moves on by the interval;
 * read() hands the count over and clears it. A CLOCK_REALTIME timer set to an
 * absolute time is turned into a tick when it is set. GLib's main loop, Qt and
 * libevent all use these for their timers. */
#define LX_TMR_MAX 512
static struct { int used, refs, clock; uint64_t due, interval, count; } g_tmr[LX_TMR_MAX];
static int64_t lx_now_cs(void);

static int obj_new_tmr(int clock)
{
    uint64_t f = lx_cli();
    int s = -1;
    for (int i = 0; i < LX_TMR_MAX && s < 0; i++) if (!g_tmr[i].used) { memset(&g_tmr[i], 0, sizeof(g_tmr[i])); g_tmr[i].used = g_tmr[i].refs = 1; g_tmr[i].clock = clock; s = i; }
    lx_sti(f);
    return s;
}

/* Brings a timer up to date: how many times it has come due since it was read. */
static void tmr_update(int i)
{
    if (i < 0 || i >= LX_TMR_MAX || !g_tmr[i].used || !g_tmr[i].due) return;
    uint64_t now = g_kstate.uptime_ticks;
    if (now < g_tmr[i].due) return;
    if (g_tmr[i].interval) {
        uint64_t times = (now - g_tmr[i].due) / g_tmr[i].interval + 1;
        g_tmr[i].count += times;
        g_tmr[i].due += times * g_tmr[i].interval;
    } else {
        g_tmr[i].count++;
        g_tmr[i].due = 0;                                   /* one shot: disarmed */
    }
}

/* ---- signalfd: signals read as bytes instead of run as handlers ------------
 * The program blocks the signals it names (sigprocmask) so they stay pending,
 * and reads them from this descriptor inside its own event loop. */
#define LX_SFD_MAX 256
static struct { int used, refs; uint64_t mask; } g_sfd[LX_SFD_MAX];

static int obj_new_sfd(uint64_t mask)
{
    uint64_t f = lx_cli();
    int s = -1;
    for (int i = 0; i < LX_SFD_MAX && s < 0; i++) if (!g_sfd[i].used) { g_sfd[i].used = g_sfd[i].refs = 1; g_sfd[i].mask = mask; s = i; }
    lx_sti(f);
    return s;
}

/* ---- inotify: told when files change ---------------------------------------
 * A watch on a folder (or one file) and a queue of what happened to it. The
 * events come from the Linux layer's own file calls (ino_event below), which
 * is every change a Linux program makes; changes Kryzen OS makes itself are
 * not reported. GLib's file monitors, fontconfig and dpkg triggers use this. */
#define LX_INO_MAX 64
#define LX_INO_WATCHES 128
#define LX_INO_QUEUE 8192
#define IN_ACCESS 0x1
#define IN_MODIFY 0x2
#define IN_ATTRIB 0x4
#define IN_CLOSE_WRITE 0x8
#define IN_CLOSE_NOWRITE 0x10
#define IN_OPEN 0x20
#define IN_MOVED_FROM 0x40
#define IN_MOVED_TO 0x80
#define IN_CREATE 0x100
#define IN_DELETE 0x200
#define IN_DELETE_SELF 0x400
#define IN_ISDIR 0x40000000
typedef struct { int wd; uint32_t mask; char path[200]; } lx_watch_t;
typedef struct {
    int      used, refs, next_wd, nw;
    uint32_t qlen;
    lx_watch_t w[LX_INO_WATCHES];
    uint8_t  q[LX_INO_QUEUE];
} lx_ino_t;
static lx_ino_t *g_ino[LX_INO_MAX];
static int g_ino_any;                                       /* nothing is watched: ino_event does no work */

static int obj_new_ino(void)
{
    for (int i = 0; i < LX_INO_MAX; i++) {
        uint64_t f = lx_cli();
        lx_ino_t *o = g_ino[i];
        if (o && !o->used) {
            memset(o, 0, sizeof(*o));
            o->used = o->refs = 1;
            lx_sti(f);
            return i;
        }
        lx_sti(f);
        if (o) continue;

        /* kmalloc_large returns uninitialised pages. Initialise a fresh
         * object before publishing it: reading o->used first could treat
         * leftover page contents as a live inotify instance. */
        lx_ino_t *fresh = (lx_ino_t *)kmalloc_large(sizeof(lx_ino_t));
        if (!fresh) continue;
        memset(fresh, 0, sizeof(*fresh));
        fresh->used = fresh->refs = 1;

        f = lx_cli();
        int slot = -1;
        if (!g_ino[i]) {
            g_ino[i] = fresh;
            fresh = NULL;
            slot = i;
        } else if (!g_ino[i]->used) {
            memset(g_ino[i], 0, sizeof(*g_ino[i]));
            g_ino[i]->used = g_ino[i]->refs = 1;
            slot = i;
        }
        lx_sti(f);
        if (fresh) kfree_large(fresh, sizeof(*fresh));
        if (slot >= 0) return slot;
    }
    return -1;
}

static lx_ino_t *ino_object(unsigned obj)
{
    return obj && obj <= LX_INO_MAX ? g_ino[obj - 1] : NULL;
}

static lx_ino_t *ino_for_fd(const lx_fd_t *f)
{
    return f && f->type == FD_INOTIFY ? ino_object((unsigned)f->obj) : NULL;
}

/* One event on the queue: struct inotify_event, its name padded to 4 bytes. */
static void ino_queue(lx_ino_t *o, int wd, uint32_t mask, const char *name)
{
    size_t nl = name && name[0] ? strlen(name) + 1 : 0;
    size_t pad = (nl + 3) & ~(size_t)3;
    if (o->qlen > LX_INO_QUEUE || 16 + pad > LX_INO_QUEUE - o->qlen) return; /* full: drop the event */
    uint8_t *e = o->q + o->qlen;
    memset(e, 0, 16 + pad);
    memcpy(e, &wd, 4);
    memcpy(e + 4, &mask, 4);
    uint32_t len = (uint32_t)pad;
    memcpy(e + 12, &len, 4);
    if (nl) memcpy(e + 16, name, nl - 1);
    o->qlen += (uint32_t)(16 + pad);
}

/* `jp` (a JARVIS path) changed: tell every watch on it and on its folder. */
static void ino_event(const char *jp, uint32_t mask)
{
    if (!g_ino_any || !jp || !jp[0]) return;
    char dir[256];
    snprintf(dir, sizeof(dir), "%s", jp);
    char *slash = strrchr(dir, '/');
    const char *name = slash ? slash + 1 : "";
    if (slash == dir) dir[1] = 0;
    else if (slash) *slash = 0;
    for (int i = 0; i < LX_INO_MAX; i++) {
        lx_ino_t *o = g_ino[i];
        if (!o || !o->used || !o->nw) continue;
        if (o->nw < 0 || o->nw > LX_INO_WATCHES || o->qlen > LX_INO_QUEUE) {   /* something wrote over it: report, never walk it */
            static int told;
            if (told++ < 4) {
                const uint64_t *w = (const uint64_t *)o;
                terminal_printf("[LINUX] inotify instance %d at %p is damaged (nw %d, qlen %u): %llx %llx %llx %llx %llx %llx\n",
                                i, (void *)o, o->nw, o->qlen, (unsigned long long)w[0], (unsigned long long)w[1],
                                (unsigned long long)w[2], (unsigned long long)w[3], (unsigned long long)w[4], (unsigned long long)w[5]);
            }
            continue;
        }
        for (int k = 0; k < o->nw; k++) {
            if (!o->w[k].wd || !(o->w[k].mask & mask)) continue;
            int on_dir = !strcmp(o->w[k].path, dir), on_self = !strcmp(o->w[k].path, jp);
            if (on_dir) ino_queue(o, o->w[k].wd, mask, name);
            else if (on_self) ino_queue(o, o->w[k].wd, mask, "");
        }
    }
}

/* ---- SysV shared memory (shmget / shmat): the X server's MIT-SHM ----
 * A segment is a shared-memory object found by key or id. Attaching maps
 * its pages (they live on while mapped); IPC_RMID removes it once nothing
 * is attached, as on Linux. */
#define LX_SYSV_MAX 256
static struct { int used, shm, rmid, nattach; int32_t key; uint32_t mode; } g_sysv[LX_SYSV_MAX];
static struct { int used, space, seg; uint64_t addr, len; } g_sysv_at[1024];

static void sysv_drop(int i)
{
    if (!g_sysv[i].used || !g_sysv[i].rmid || g_sysv[i].nattach > 0) return;
    shm_unref(g_sysv[i].shm);
    memset(&g_sysv[i], 0, sizeof(g_sysv[i]));
}

/* ---- MAP_SHARED of ordinary files ----
 * Every writable shared mapping of a file maps one memory object kept for
 * that file (SQLite's -shm index: several connections must see each other's
 * writes). It is filled from the file, follows ftruncate, is dropped when the
 * file is deleted, and msync writes it back. */
#define LX_FMAP_MAX 64
static struct { int used, shm; uint32_t gen; char path[256]; } g_fmap[LX_FMAP_MAX];
static uint32_t g_fmap_gen;

/* The mappings now in place: which address space holds which file's object
 * where. munmap, msync, exit and execve write the object back to its file
 * (Go's linker, for one, writes the whole program it builds this way); when a
 * file's last mapping goes, its object goes too, so a later mapping reads
 * the file afresh. */
#define LX_FMM_MAX 512
static struct { int used, fmap, space; uint32_t gen; uint64_t addr, size; } g_fmm[LX_FMM_MAX];

static void pc_forget(const char *path);                    /* the file page cache: below, with mmap */
static void pc_usage(uint64_t *pages, uint64_t *only);

static int fmap_find(const char *path)
{
    for (int i = 0; i < LX_FMAP_MAX; i++) if (g_fmap[i].used && !strcmp(g_fmap[i].path, path)) return i;
    return -1;
}

static void fmap_drop(int i)
{
    if (i < 0 || !g_fmap[i].used) return;
    g_fmap[i].used = 0;
    shm_unref(g_fmap[i].shm);
    for (int k = 0; k < LX_FMM_MAX; k++) if (g_fmm[k].used && g_fmm[k].fmap == i) g_fmm[k].used = 0;
}

static void fmap_forget(const char *path) { fmap_drop(fmap_find(path)); }

/* The object for this file, holding at least `end` bytes (new ones read from the file). */
static int fmap_object(const char *path, uint64_t end)
{
    int i = fmap_find(path);
    if (i < 0) {
        for (int k = 0; k < LX_FMAP_MAX && i < 0; k++) if (!g_fmap[k].used) i = k;
        if (i < 0) return -1;
        int s = shm_new(NULL);
        if (s < 0) return -1;
        g_fmap[i].used = 1;
        g_fmap[i].shm = s;
        g_fmap[i].gen = ++g_fmap_gen;
        snprintf(g_fmap[i].path, sizeof(g_fmap[i].path), "%s", path);
    }
    int s = g_fmap[i].shm;
    uint64_t have = g_shm[s].size;
    long fsize = vfs_size(path);
    uint64_t want = end > (uint64_t)(fsize > 0 ? fsize : 0) ? end : (uint64_t)fsize;
    if (want > have) {
        if (shm_resize(s, want) != 0) return -1;
        if (fsize > 0 && (uint64_t)fsize > have) {             /* the file's bytes past what was loaded */
            int fd = vfs_open(path, VFS_FLAG_READ);
            if (fd >= 0) {
                uint8_t *chunk = (uint8_t *)kmalloc_large(65536);
                for (uint64_t at = have; chunk && at < (uint64_t)fsize;) {
                    int n = vfs_pread(fd, chunk, (size_t)((uint64_t)fsize - at < 65536 ? (uint64_t)fsize - at : 65536), at);
                    if (n <= 0) break;
                    shm_io(s, at, chunk, (size_t)n, 1);
                    at += (uint64_t)n;
                }
                if (chunk) kfree_large(chunk, 65536);
                vfs_close(fd);
            }
        }
    }
    return s;
}

/* The object's bytes back into the file, up to the file's own length (a
 * mapping never makes a file longer). */
static void fmap_write_obj(int i)
{
    if (i < 0 || !g_fmap[i].used) return;
    lx_shm_t *o = &g_shm[g_fmap[i].shm];
    long fsize = vfs_size(g_fmap[i].path);
    if (fsize <= 0) return;
    int fd = vfs_open(g_fmap[i].path, VFS_FLAG_WRITE);
    if (fd < 0) return;
    for (uint64_t at = 0; at < (uint64_t)fsize && at < o->size; at += 4096) {
        size_t k = (size_t)((uint64_t)fsize - at < 4096 ? (uint64_t)fsize - at : 4096);
        vfs_pwrite(fd, (const void *)o->frames[at / 4096], k, at);
    }
    vfs_close(fd);
}

/* msync: the object's bytes back into the file. */
static void fmap_writeback(const char *path) { fmap_write_obj(fmap_find(path)); }

static void fmm_add(int space, int fmap, uint64_t addr, uint64_t size)
{
    if (fmap < 0) return;
    for (int k = 0; k < LX_FMM_MAX; k++)
        if (!g_fmm[k].used) {
            g_fmm[k].used = 1; g_fmm[k].fmap = fmap; g_fmm[k].gen = g_fmap[fmap].gen;
            g_fmm[k].space = space; g_fmm[k].addr = addr; g_fmm[k].size = size;
            return;
        }
}

/* Mappings of [addr, addr+size) in `space` (all of the space when size is 0)
 * are going: each file's object is written back, and dropped once nothing
 * maps it any more. write_back is 0 where the disk cannot be used (a program
 * killed from outside, interrupts off). */
static void fmm_unmapped(int space, uint64_t addr, uint64_t size, int write_back)
{
    for (int k = 0; k < LX_FMM_MAX; k++) {
        if (!g_fmm[k].used || g_fmm[k].space != space) continue;
        uint64_t a = g_fmm[k].addr, e = a + g_fmm[k].size;
        if (size && (e <= addr || a >= addr + size)) continue;
        int i = g_fmm[k].fmap;
        int live = g_fmap[i].used && g_fmap[i].gen == g_fmm[k].gen;
        if (live && write_back) fmap_write_obj(i);
        if (size && (a < addr || e > addr + size)) continue;     /* only part of it went: the rest stays mapped */
        g_fmm[k].used = 0;
        if (!live) continue;
        int still = 0;
        for (int m = 0; m < LX_FMM_MAX && !still; m++) still = g_fmm[m].used && g_fmm[m].fmap == i && g_fmm[m].gen == g_fmap[i].gen;
        if (!still) fmap_drop(i);
    }
}

/* fork: the child's copy of the space maps the same objects. */
static void fmm_cloned(int from, int to)
{
    for (int k = 0; k < LX_FMM_MAX; k++)
        if (g_fmm[k].used && g_fmm[k].space == from) {
            int f = g_fmm[k].fmap; uint64_t a = g_fmm[k].addr, z = g_fmm[k].size; uint32_t g = g_fmm[k].gen;
            for (int m = 0; m < LX_FMM_MAX; m++)
                if (!g_fmm[m].used) { g_fmm[m].used = 1; g_fmm[m].fmap = f; g_fmm[m].gen = g; g_fmm[m].space = to; g_fmm[m].addr = a; g_fmm[m].size = z; break; }
        }
}

static void vfd_ref(const lx_fd_t *f)
{
    if (f->type == FD_EVENT && f->obj > 0) g_evt[f->obj - 1].refs++;
    if (f->type == FD_EPOLL && f->obj > 0) g_ep[f->obj - 1].refs++;
    if (f->type == FD_TIMER && f->obj > 0) g_tmr[f->obj - 1].refs++;
    if (f->type == FD_SIGNAL && f->obj > 0) g_sfd[f->obj - 1].refs++;
    if (f->type == FD_INOTIFY) { lx_ino_t *o = ino_for_fd(f); if (o) o->refs++; }
    if (f->type == FD_SHM && f->shm > 0) g_shm[f->shm - 1].refs++;
    if (f->type == FD_FILE && f->vfd >= 0 && f->vfd < LX_VFD_MAX) g_vfd_refs[f->vfd]++;
    if (f->type == FD_SOCK && sock_slot(f) >= 0) g_sock_refs[sock_slot(f)]++;
    if (f->type == FD_SOCK && f->listener > 0) g_lsn[f->listener - 1].refs++;
}

static void fd_drop(lx_fd_t *f);
static void fd_close(lx_proc_t *L, int fd) { fd_drop(&L->fd[fd]); }

/* Lets go of what a descriptor holds (a file, pipe ends, a socket, shared memory). */
/* Closes that may wait (the disk, the network) run after fd_drop's counting,
 * with interrupts back on: queued here, drained by the outermost fd_drop. */
#define LX_DCLOSE (LX_FDS + 128)                           /* a whole program's table fits (lx_drop_fds_dead) */
static struct { int vfd, sock, dgram; } g_dclose[LX_DCLOSE];
static int g_dclose_n, g_drop_depth;

static void fd_defer_close(int vfd, int sock, int dgram)
{
    if (g_dclose_n < LX_DCLOSE) { g_dclose[g_dclose_n].vfd = vfd; g_dclose[g_dclose_n].sock = sock; g_dclose[g_dclose_n++].dgram = dgram; return; }
    if (vfd >= 0) vfs_close(vfd);                           /* the queue is full: at once, as before */
    if (sock >= 0) { if (dgram) udp_close(sock); else tcp_close(sock); }
}

static void fd_drop_counted(lx_fd_t *f);
static void fd_drain_closes(void);

/* Lets go of a descriptor. Its objects are shared by every program holding a
 * copy (fork, dup, SCM_RIGHTS), and the counts are changed with interrupts
 * off: a count lost to preemption freed a pipe buffer another program was
 * still writing into. */
static void fd_drop(lx_fd_t *f)
{
    uint64_t irq = lx_cli();
    g_drop_depth++;
    fd_drop_counted(f);
    int outer = --g_drop_depth == 0;
    lx_sti(irq);
    if (outer) fd_drain_closes();
}

/* Runs the queued disk and network closes (none while a drop is under way). */
static void fd_drain_closes(void)
{
    for (;;) {
        uint64_t irq = lx_cli();
        if (!g_dclose_n || g_drop_depth) { lx_sti(irq); break; }
        int k = --g_dclose_n, vfd = g_dclose[k].vfd, sock = g_dclose[k].sock, dgram = g_dclose[k].dgram;
        lx_sti(irq);
        if (vfd >= 0) vfs_close(vfd);
        if (sock >= 0) { if (dgram) udp_close(sock); else tcp_close(sock); }
    }
}

/* A program that ended without closing its files (killed, crashed, ended
 * for memory) lets go of them here, so what it was connected to sees the
 * other end close: the X server drops its windows, its parent's pipes reach
 * end of file. Interrupts are off when this runs: closes that wait for the
 * disk or the network are queued for the next fd_drop or memory check. */
static void lx_drop_fds_dead(lx_proc_t *L)
{
    if (!L->fd) return;
    uint64_t irq = lx_cli();
    g_drop_depth++;
    for (int i = 0; i < LX_FDS; i++) if (L->fd[i].type) fd_drop_counted(&L->fd[i]);
    g_drop_depth--;
    lx_sti(irq);
}

static void fd_drop_counted(lx_fd_t *f)
{
    if (f->type == FD_FILE && f->vfd >= 0) {
        if (f->vfd >= LX_VFD_MAX) fd_defer_close(f->vfd, -1, 0);
        else if (g_vfd_refs[f->vfd] <= 1) { g_vfd_refs[f->vfd] = 0; fd_defer_close(f->vfd, -1, 0); }
        else g_vfd_refs[f->vfd]--;
    }
    if (f->type == FD_SOCK && f->listener > 0 && g_lsn[f->listener - 1].refs > 1)
        g_lsn[f->listener - 1].refs--;                      /* another descriptor (dup, fork) still listens */
    else if (f->type == FD_SOCK && f->listener > 0) {
        lx_listener_t *ls = &g_lsn[f->listener - 1];
        while (ls->count) {                                  /* connections nobody accepted */
            int h = ls->head;
            pipe_unref_one(ls->q_rd[h], 0);
            pipe_unref_one(ls->q_wr[h], 1);
            ls->head = (h + 1) % LX_BACKLOG;
            ls->count--;
        }
        memset(ls, 0, sizeof(*ls));
    }
    if (f->type == FD_SOCK && sock_slot(f) >= 0) {
        int k = sock_slot(f);
        if (g_sock_refs[k] <= 1) {
            g_sock_refs[k] = 0;
            fd_defer_close(-1, f->sock, f->sock_dgram);
        } else g_sock_refs[k]--;
    }
    if (f->type == FD_SHM && f->shm > 0) shm_unref(f->shm - 1);
    if (f->type == FD_EVENT && f->obj > 0 && --g_evt[f->obj - 1].refs <= 0) g_evt[f->obj - 1].used = 0;
    if (f->type == FD_EPOLL && f->obj > 0 && --g_ep[f->obj - 1].refs <= 0) {
        kfree(g_ep[f->obj - 1].items);
        memset(&g_ep[f->obj - 1], 0, sizeof(g_ep[0]));
    }
    if (f->type == FD_TIMER && f->obj > 0 && --g_tmr[f->obj - 1].refs <= 0) g_tmr[f->obj - 1].used = 0;
    if (f->type == FD_SIGNAL && f->obj > 0 && --g_sfd[f->obj - 1].refs <= 0) g_sfd[f->obj - 1].used = 0;
    if (f->type == FD_INOTIFY) {
        lx_ino_t *o = ino_for_fd(f);
        if (o && --o->refs <= 0) o->used = 0;
        int any = 0;
        for (int i = 0; i < LX_INO_MAX; i++)
            if (g_ino[i] && g_ino[i]->used && g_ino[i]->nw > 0 && g_ino[i]->nw <= LX_INO_WATCHES) any = 1;
        g_ino_any = any;
    }
    if (f->type == FD_FILE && (f->flags & 3)) ino_event(f->path, IN_CLOSE_WRITE);
    pipe_unref(f);
    memset(f, 0, sizeof(*f));
}

/* Makes dst a second descriptor for the same thing as src (dup, dup2, fcntl
 * F_DUPFD): a shared pipe end or VFS file is counted again so it is not
 * freed too early. */
static void fd_copy(lx_fd_t *dst, const lx_fd_t *src)
{
    uint64_t irq = lx_cli();
    *dst = *src;
    pipe_ref(src);
    vfd_ref(src);
    lx_sti(irq);
}

/* ---- descriptors passed between processes (sendmsg SCM_RIGHTS) ----------------
 * A passed descriptor travels with the bytes it was sent with: it waits here,
 * holding its own reference, tagged with the pipe and the byte position, and
 * the receiver's recvmsg installs it once that byte has been read. Browsers
 * hand their shared memory to their other processes this way. */
#define LX_INFLIGHT 512
static struct { int used, pipe; uint64_t pos; lx_fd_t fd; } g_infl[LX_INFLIGHT];

static void fd_drop(lx_fd_t *f);

/* A passed descriptor nobody received (its connection is gone). */
static void infl_release_pipe(int pipe)
{
    for (int i = 0; i < LX_INFLIGHT; i++) {
        if (!g_infl[i].used || g_infl[i].pipe != pipe) continue;
        lx_fd_t f = g_infl[i].fd;
        g_infl[i].used = 0;
        fd_drop(&f);
    }
}

/* ---- /proc: made when opened ------------------------------------------------------
 * Programs read their own memory map, the CPU, memory and kernel facts from
 * /proc. Each file's text is made when it is opened, into a read-only
 * memory object (FD_SHM), so read, lseek, fstat and mmap all work on it. */
static void cpuid4(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

/* rel: the path after "/proc/" with self/ already resolved to "<pid>/". -1: no such file. */
static int proc_gen(lx_proc_t *L, const char *rel, char *b, size_t cap)
{
    int n = 0;
#define P(...) do { if ((size_t)n < cap) n += snprintf(b + n, cap - (size_t)n, __VA_ARGS__); } while (0)
    const char *leaf = strrchr(L->exe, '/');
    leaf = leaf ? leaf + 1 : L->exe;
    uint64_t tf = 0, ff = 0;
    pmm_get_stats(&tf, &ff);
    if (!strcmp(rel, "cpuinfo")) {
        uint32_t r[4], v[4];
        char vendor[13], brand[49];
        cpuid4(0, 0, r);
        memcpy(vendor, &r[1], 4); memcpy(vendor + 4, &r[3], 4); memcpy(vendor + 8, &r[2], 4); vendor[12] = 0;
        memset(brand, 0, sizeof(brand));
        for (uint32_t k = 0; k < 3; k++) { cpuid4(0x80000002 + k, 0, v); memcpy(brand + 16 * k, v, 16); }
        cpuid4(1, 0, r);
        uint32_t e[4] = { 0 };
        cpuid4(7, 0, e);
        static const struct { int reg, bit; const char *name; } fl[] = {
            { 3, 0, "fpu" }, { 3, 4, "tsc" }, { 3, 8, "cx8" }, { 3, 15, "cmov" }, { 3, 23, "mmx" }, { 3, 24, "fxsr" },
            { 3, 25, "sse" }, { 3, 26, "sse2" }, { 2, 0, "pni" }, { 2, 1, "pclmulqdq" }, { 2, 9, "ssse3" }, { 2, 12, "fma" },
            { 2, 13, "cx16" }, { 2, 19, "sse4_1" }, { 2, 20, "sse4_2" }, { 2, 22, "movbe" }, { 2, 23, "popcnt" },
            { 2, 25, "aes" }, { 2, 26, "xsave" }, { 2, 28, "avx" }, { 2, 29, "f16c" }, { 2, 30, "rdrand" },
        };
        P("processor\t: 0\nvendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\nmodel name\t: %s\nstepping\t: %u\n",
          vendor, ((r[0] >> 8) & 15) + ((r[0] >> 20) & 255), ((r[0] >> 4) & 15) | (((r[0] >> 16) & 15) << 4), brand, r[0] & 15);
        P("cpu MHz\t\t: 2000.000\nphysical id\t: 0\nsiblings\t: 1\ncore id\t\t: 0\ncpu cores\t: 1\nfpu\t\t: yes\nflags\t\t:");
        for (size_t k = 0; k < sizeof(fl) / sizeof(fl[0]); k++) if (r[fl[k].reg] & (1u << fl[k].bit)) P(" %s", fl[k].name);
        if (e[1] & (1u << 5)) P(" avx2");
        if (e[1] & (1u << 3)) P(" bmi1");
        if (e[1] & (1u << 8)) P(" bmi2");
        if (e[1] & (1u << 16)) P(" avx512f");
        P("\n\n");
    } else if (!strcmp(rel, "meminfo")) {
        /* Available counts what the caches would give back: Firefox reads it
         * to unload tabs before memory runs out */
        uint64_t pc_pages = 0, pc_only = 0, vfs_kb = vfs_cache_bytes() >> 10;
        pc_usage(&pc_pages, &pc_only);
        P("MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\nBuffers:               0 kB\n"
          "Cached:         %8llu kB\nSwapCached:            0 kB\nSwapTotal:             0 kB\nSwapFree:              0 kB\n",
          (unsigned long long)(tf * 4), (unsigned long long)(ff * 4), (unsigned long long)(ff * 4 + pc_only * 4 + vfs_kb),
          (unsigned long long)(pc_pages * 4 + vfs_kb));
    } else if (!strcmp(rel, "uptime")) {
        uint64_t t = g_kstate.uptime_ticks;
        P("%llu.%02llu %llu.%02llu\n", (unsigned long long)(t / 100), (unsigned long long)(t % 100), (unsigned long long)(t / 100), (unsigned long long)(t % 100));
    } else if (!strcmp(rel, "loadavg")) P("0.10 0.10 0.10 1/100 %u\n", L->pid);
    else if (!strcmp(rel, "version")) P("Linux version 6.1.0-jarvis (Kryzen OS Linux compatibility layer) #1 SMP\n");
    else if (!strcmp(rel, "mounts"))
        P("rootfs / rootfs rw 0 0\nproc /proc proc rw,nosuid,nodev,noexec 0 0\ntmpfs /dev/shm tmpfs rw,nosuid,nodev 0 0\n");
    else if (!strcmp(rel, "filesystems")) P("nodev\tproc\nnodev\ttmpfs\n\text4\n\tvfat\n");
    else if (!strcmp(rel, "sys/kernel/osrelease")) P("6.1.0-jarvis\n");
    else if (!strcmp(rel, "sys/kernel/ostype")) P("Linux\n");
    else if (!strcmp(rel, "sys/kernel/hostname")) { char h[64]; setting_get("device_name", h, sizeof(h)); P("%s\n", h[0] ? h : "Kryzen-PC"); }
    else if (!strcmp(rel, "sys/kernel/pid_max")) P("4194304\n");
    else if (!strcmp(rel, "sys/kernel/threads-max")) P("%d\n", LX_THREADS);
    else if (!strcmp(rel, "sys/kernel/yama/ptrace_scope")) P("1\n");
    else if (!strcmp(rel, "sys/vm/overcommit_memory")) P("0\n");
    else if (!strcmp(rel, "sys/fs/file-max")) P("%d\n", LX_FDS * LX_MAX);
    else if (!strcmp(rel, "sys/kernel/random/uuid") || !strcmp(rel, "sys/kernel/random/boot_id")) {
        uint8_t u[16];
        static uint8_t boot[16];
        static int have;
        if (rel[18] == 'b') { if (!have) { crypto_random(boot, 16); have = 1; } memcpy(u, boot, 16); } else crypto_random(u, 16);
        u[6] = (uint8_t)((u[6] & 0x0F) | 0x40); u[8] = (uint8_t)((u[8] & 0x3F) | 0x80);
        P("%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n", u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
          u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    } else {
        /* <pid>/...: any running Linux program (ps, pgrep, pkill and top read these) */
        char *e;
        unsigned long pid = 0;
        for (e = (char *)rel; *e >= '0' && *e <= '9' && pid < 0x100000000UL; e++) pid = pid * 10 + (unsigned long)(*e - '0');
        if (e == rel || *e != '/') return -1;
        if (pid != L->pid) {
            lx_proc_t *T = proc_lx((uint32_t)pid);
            if (!T) return -1;
            L = T;
            leaf = strrchr(L->exe, '/');
            leaf = leaf ? leaf + 1 : L->exe;
        }
        const char *what = e + 1;
        if (!strcmp(what, "maps")) {
            static vm_region_info_t rg[1024];
            int nr = vm_region_list(L->space, rg, 1024);
            for (int i = 0; i < nr && (size_t)n < cap - 128; i++) {
                const char *nm = !strcmp(rg[i].name, "stack") ? "[stack]" : !strcmp(rg[i].name, "brk") ? "[heap]" : "";
                P("%012llx-%012llx r%c%cp 00000000 00:00 0                          %s\n", (unsigned long long)rg[i].start,
                  (unsigned long long)(rg[i].start + rg[i].len), rg[i].flags & VM_WRITE ? 'w' : '-', rg[i].flags & VM_EXEC ? 'x' : '-', nm);
            }
        } else if (!strcmp(what, "status")) {
            P("Name:\t%.15s\nUmask:\t%04o\nState:\tR (running)\nTgid:\t%u\nNgid:\t0\nPid:\t%u\nPPid:\t%u\nTracerPid:\t0\n"
              "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nFDSize:\t%d\nVmRSS:\t   10240 kB\nThreads:\t%d\n",
              leaf, L->umask, L->pid, L->pid, proc_parent(L->pid), L->uid, L->uid, L->uid, L->uid, L->gid, L->gid, L->gid, L->gid,
              LX_FDS, L->nthreads + 1);
        } else if (!strcmp(what, "stat")) {
            P("%u (%.15s) R %u %u %u 0 -1 4194560 0 0 0 0 0 0 0 0 20 0 %d 0 %llu 104857600 2560 18446744073709551615"
              " 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
              L->pid, leaf, proc_parent(L->pid), L->pid, L->pid, L->nthreads + 1, (unsigned long long)g_kstate.uptime_ticks);
        } else if (!strcmp(what, "comm")) P("%.15s\n", leaf);
        else if (!strcmp(what, "cmdline")) {
            const char *a = L->args;
            for (int i = 0; i < L->argc && (size_t)n < cap; i++, a += strlen(a) + 1) {
                size_t l = strlen(a) + 1;
                if ((size_t)n + l > cap) break;
                memcpy(b + n, a, l);
                n += (int)l;
            }
        } else if (!strcmp(what, "environ") || !strcmp(what, "oom_score_adj") || !strcmp(what, "setgroups")) { if (what[0] == 'o') P("0\n"); }
        else if (!strcmp(what, "mounts")) P("rootfs / rootfs rw 0 0\nproc /proc proc rw 0 0\ntmpfs /dev/shm tmpfs rw 0 0\n");
        else if (!strcmp(what, "mountinfo"))   /* libmount (mountpoint, findmnt, df): the devices match what stat reports */
            P("1 0 8:1 / / rw,relatime - ext4 /dev/sda1 rw\n"
              "2 1 0:22 / /proc rw,nosuid,nodev,noexec,relatime - proc proc rw\n"
              "3 1 0:25 / /dev/shm rw,nosuid,nodev - tmpfs tmpfs rw\n");
        else return -1;
    }
#undef P
    return n > (int)cap ? (int)cap : n;
}

/* What a /proc name is, without making it: 1 a file, 2 a folder, 0 nothing. */
static const char *const g_proc_files[] = { "cpuinfo", "meminfo", "uptime", "loadavg", "version", "mounts", "filesystems",
    "sys/kernel/osrelease", "sys/kernel/ostype", "sys/kernel/hostname", "sys/kernel/pid_max", "sys/kernel/threads-max",
    "sys/kernel/yama/ptrace_scope", "sys/vm/overcommit_memory", "sys/fs/file-max", "sys/kernel/random/uuid",
    "sys/kernel/random/boot_id" };
static const char *const g_proc_dirs[] = { "", "sys", "sys/kernel", "sys/vm", "sys/fs", "sys/kernel/random", "sys/kernel/yama" };
static const char *const g_proc_per[] = { "maps", "status", "stat", "comm", "cmdline", "environ", "oom_score_adj", "setgroups",
                                          "mounts", "mountinfo" };

static int proc_kind(const char *rel)
{
    const char *const *files = g_proc_files, *const *dirs = g_proc_dirs, *const *per = g_proc_per;
    for (size_t i = 0; i < sizeof(g_proc_files) / sizeof(g_proc_files[0]); i++) if (!strcmp(rel, files[i])) return 1;
    for (size_t i = 0; i < sizeof(g_proc_dirs) / sizeof(g_proc_dirs[0]); i++) if (!strcmp(rel, dirs[i])) return 2;
    const char *e = rel;
    unsigned long pid = 0;
    while (*e >= '0' && *e <= '9' && pid < 0x100000000UL) pid = pid * 10 + (unsigned long)(*e++ - '0');
    if (e == rel) return 0;
    if (!proc_lx((uint32_t)pid)) return 0;              /* no such program (kill -0 and ps agree) */
    if (!*e) return 2;                                  /* <pid> */
    if (*e != '/') return 0;
    if (!strcmp(e + 1, "fd")) return 2;
    for (size_t i = 0; i < sizeof(g_proc_per) / sizeof(g_proc_per[0]); i++) if (!strcmp(e + 1, per[i])) return 1;
    return 0;
}

/* "self/x", "thread-self/x" -> "<pid>/x" */
static void proc_rel(lx_proc_t *L, const char *in, char *out, size_t n)
{
    if (!strcmp(in, "self") || !strcmp(in, "thread-self")) snprintf(out, n, "%u", L->pid);
    else if (!strncmp(in, "self/", 5)) snprintf(out, n, "%u/%s", L->pid, in + 5);
    else if (!strncmp(in, "thread-self/", 12)) snprintf(out, n, "%u/%s", L->pid, in + 12);
    else snprintf(out, n, "%s", in);
}

static void perm_created(const lx_proc_t *L, const char *jp, uint32_t mode, int dir);   /* below, with stat */

static int64_t lx_open(lx_proc_t *L, int dirfd, uint64_t upath, int flags, uint32_t mode)
{
    char lp[256], jp[256];
    if (ustr(lp, sizeof(lp), upath)) return -EFAULT;
    if (!lp[0]) return -ENOENT;
    if ((flags & 0x220000) == 0x220000 && lx_is_link(L, dirfd, lp, jp)) {   /* O_PATH|O_NOFOLLOW on a link */
        /* A descriptor for the link itself: fstat says "link", fchownat
         * (AT_EMPTY_PATH) works, read and write do not. systemd-tmpfiles
         * checks every link it makes this way. */
        int lfd = fd_alloc(L, 0);
        if (lfd < 0) return lfd;
        lx_fd_t *lf = &L->fd[lfd];
        memset(lf, 0, sizeof(*lf));
        lf->type = FD_LINK;
        lf->flags = flags;
        lf->cloexec = (flags & 0x80000) != 0;
        lf->pipe = lf->pipe2 = lf->sock = lf->vfd = -1;
        snprintf(lf->path, sizeof(lf->path), "%s", jp);
        return lfd;
    }
    int special = lx_path(L, dirfd, lp, jp);
    if (vfs_is_private(jp)) return -EACCES;
    int fd = fd_alloc(L, 0);
    if (fd < 0) return fd;
    lx_fd_t *f = &L->fd[fd];
    memset(f, 0, sizeof(*f));
    f->flags = flags;
    f->cloexec = (flags & 0x80000) != 0;
    snprintf(f->path, sizeof(f->path), "%s", jp);
    if (special) { f->type = special; return fd; }
    int acc = flags & 3, creat = flags & 0x40, excl = flags & 0x80, trunc = flags & 0x200, append = flags & 0x400, dir = flags & 0x10000;
    if (!strncmp(jp, LX_ROOT "/proc/", strlen(LX_ROOT "/proc/"))) {          /* made now (see proc_gen) */
        char rel[200];
        proc_rel(L, jp + strlen(LX_ROOT "/proc/"), rel, sizeof(rel));
        char *text = (char *)kmalloc_large(131072);         /* per call: other programs open /proc too */
        if (!text) { memset(f, 0, sizeof(*f)); return -ENOMEM; }
        int kind = proc_kind(rel);
        if (kind == 2) {                                    /* a folder: /proc/<pid>, /proc/<pid>/fd, /proc/sys ... */
            kfree_large(text, 131072);
            if (acc != 0) { memset(f, 0, sizeof(*f)); return -EISDIR; }
            f->type = FD_DIR;
            return fd;
        }
        int len = proc_gen(L, rel, text, 131072);
        if (len < 0) { kfree_large(text, 131072); memset(f, 0, sizeof(*f)); return -ENOENT; }
        int s = shm_new(NULL);
        int ok = s >= 0 && (!len || shm_io(s, 0, text, (size_t)len, 1) == len);
        kfree_large(text, 131072);
        if (!ok) { if (s >= 0) shm_unref(s); memset(f, 0, sizeof(*f)); return -ENOMEM; }
        f->type = FD_SHM;
        f->shm = s + 1;
        return fd;
    }
    if (!strncmp(jp, LX_ROOT "/dev/shm/", strlen(LX_ROOT "/dev/shm/"))) {     /* shm_open: shared memory, not a file */
        const char *name = jp + strlen(LX_ROOT "/dev/shm/");
        int s = shm_find(name);
        if (s >= 0 && creat && excl) { memset(f, 0, sizeof(*f)); return -EEXIST; }
        if (s < 0 && !creat) { memset(f, 0, sizeof(*f)); return -ENOENT; }
        if (s < 0) { s = shm_new(name); if (s < 0) { memset(f, 0, sizeof(*f)); return -ENFILE; } }
        else g_shm[s].refs++;
        if (trunc && acc) shm_resize(s, 0);
        f->type = FD_SHM;
        f->shm = s + 1;
        return fd;
    }
    int exists = vfs_exists(jp) || vfs_is_dir(jp);
    if (!strcmp(jp, LX_ROOT) || vfs_is_dir(jp)) {
        if (acc != 0) { memset(f, 0, sizeof(*f)); return -EISDIR; }
        f->type = FD_DIR;
        return fd;
    }
    if (dir) { memset(f, 0, sizeof(*f)); return exists ? -ENOTDIR : -ENOENT; }
    if (exists && creat && excl) { memset(f, 0, sizeof(*f)); return -EEXIST; }
    if (!exists && !creat) { memset(f, 0, sizeof(*f)); return -ENOENT; }
    if (fatfs_owns(jp)) {
        if (!exists || trunc) fatfs_write_file(jp, "", 0);
        f->type = FD_FATFILE;
        f->off = append ? (uint64_t)vfs_size(jp) : 0;
        return fd;
    }
    uint32_t vf = (acc == 0 ? 0x01 : acc == 1 ? 0x02 : 0x03) | (creat ? 0x04 : 0) | (append ? 0x08 : 0) | (trunc && acc ? 0x10 : 0);
    int v = vfs_open(jp, vf | 0x01);
    if (v < 0) { memset(f, 0, sizeof(*f)); return creat ? -EACCES : -ENOENT; }
    if (trunc && acc) pc_forget(jp);                        /* emptied: its cached pages are gone */
    if (!exists && creat) perm_created(L, jp, (mode & 07777) & ~L->umask, 0);
    ino_event(jp, !exists && creat ? IN_CREATE : IN_OPEN);
    f->type = FD_FILE;
    f->vfd = v;
    if (v < LX_VFD_MAX) g_vfd_refs[v] = 1;
    if (append) vfs_lseek(v, 0, 2);
    return fd;
}

/* ---- sockets: IPv4 TCP clients and UDP, over the kernel network stack ---- */
static int64_t sock_recv(lx_fd_t *f, void *buf, size_t n, uint32_t *ip, uint16_t *port)
{
    int nonblock = (f->flags & 0x800) != 0;
    if (f->sock < 0) return -ENOTCONN;
    if (f->sock_dgram) {
        for (;;) {
            int r = LX_WAIT(udp_recvfrom(f->sock, buf, n, nonblock ? 0 : 1000, ip, port));
            if (r >= 0) return r;
            if (nonblock) return -EAGAIN;
        }
    }
    if (ip) *ip = f->sock_ip;
    if (port) *port = f->sock_port;
    for (;;) {
        int st = tcp_pending(f->sock);
        if (!(st & 1)) {
            if (st & 4) return -ECONNRESET;
            if (st & 2) return 0;                           /* the peer closed: end of data */
            if (nonblock) return -EAGAIN;
        }
        int r = LX_WAIT(tcp_recv(f->sock, buf, n, 1000));
        if (r >= 0) return r;
    }
}

static int64_t sock_send(lx_fd_t *f, const void *buf, size_t n, uint32_t ip, uint16_t port)
{
    if (f->sock_dgram) {
        if (!ip) { ip = f->sock_ip; port = f->sock_port; }
        if (!ip) return -EDESTADDRREQ;
        return udp_sendto(f->sock, ip, port, buf, n) < 0 ? -ENETUNREACH : (int64_t)n;
    }
    if (f->sock < 0) return -ENOTCONN;
    return LX_WAIT(tcp_send(f->sock, buf, n)) == 0 ? (int64_t)n : -EPIPE_;
}

/* sockaddr_in <-> address and port (host order) */
static int sa_in(uint64_t ua, uint64_t len, uint32_t *ip, uint16_t *port)
{
    if (!ua || len < 8 || !uok(ua, 8, 0)) return -EFAULT;
    const uint8_t *b = (const uint8_t *)ua;
    if ((b[0] | (b[1] << 8)) != 2) return -EAFNOSUPPORT;   /* AF_INET only */
    *port = (uint16_t)((b[2] << 8) | b[3]);
    *ip = ((uint32_t)b[4] << 24) | ((uint32_t)b[5] << 16) | ((uint32_t)b[6] << 8) | b[7];
    return 0;
}

static void sa_out(uint64_t ua, uint64_t ulen, uint32_t ip, uint16_t port)
{
    if (!ua || !ulen || !uok(ulen, 4, 1) || *(uint32_t *)ulen < 16 || !uok(ua, 16, 1)) return;
    uint8_t *b = (uint8_t *)ua;
    memset(b, 0, 16);
    b[0] = 2;
    b[2] = (uint8_t)(port >> 8); b[3] = (uint8_t)port;
    b[4] = (uint8_t)(ip >> 24); b[5] = (uint8_t)(ip >> 16); b[6] = (uint8_t)(ip >> 8); b[7] = (uint8_t)ip;
    *(uint32_t *)ulen = 16;
}

/* sockaddr_un -> key: an absolute Linux path, or "@name" for the abstract namespace. */
static int sa_un(lx_proc_t *L, uint64_t ua, uint64_t len, char *key, size_t kn)
{
    if (!ua || len < 3 || len > 110 || !uok(ua, len, 0)) return -EINVAL;
    const uint8_t *b = (const uint8_t *)ua;
    if ((b[0] | (b[1] << 8)) != 1) return -EAFNOSUPPORT;
    const char *p = (const char *)b + 2;
    size_t pl = len - 2;
    if (p[0] == 0) {                                        /* abstract: the bytes after the 0, as given */
        snprintf(key, kn, "@%.*s", (int)(pl - 1), p + 1);
        return 0;
    }
    char rel[112], full[512];
    snprintf(rel, sizeof(rel), "%.*s", (int)pl, p);
    lx_abs(L, -100, rel, full);
    linux_canon(full, full, 1);
    snprintf(key, kn, "%s", full);
    return 0;
}

static void sa_out_un(uint64_t ua, uint64_t ulen, const char *key)
{
    if (!ua || !ulen || !uok(ulen, 4, 1) || !uok(ua, 2, 1)) return;
    uint32_t room = *(uint32_t *)ulen;
    uint8_t out[110] = { 1, 0 };
    size_t n = 2;
    if (key && key[0] == '@') { out[2] = 0; n = 3 + (size_t)snprintf((char *)out + 3, sizeof(out) - 3, "%s", key + 1); }
    else if (key && key[0]) n = 2 + (size_t)snprintf((char *)out + 2, sizeof(out) - 2, "%s", key) + 1;
    if (n > sizeof(out)) n = sizeof(out);
    if (uok(ua, room < n ? room : n, 1)) memcpy((void *)ua, out, room < n ? room : n);
    *(uint32_t *)ulen = (uint32_t)n;
}

static int64_t fd_read(lx_proc_t *L, int fd, void *buf, size_t n, int64_t at)
{
    if (fd < 0 || fd >= LX_FDS) return -EBADF;
    lx_fd_t *f = &L->fd[fd];
    switch (f->type) {
    case FD_STDIN: { int r = LX_WAIT(user_stdin_read((char *)buf, n)); return r < 0 ? 0 : r; }
    case FD_SOCK: return sock_recv(f, buf, n, NULL, NULL);
    case FD_SPAIR: return f->pipe < 0 ? -EBADF : pipe_read(&g_pipe[f->pipe], buf, n, f->flags & 0x800);
    case FD_PIPE: if (f->pipe_wr || f->pipe < 0) return -EBADF; return pipe_read(&g_pipe[f->pipe], buf, n, f->flags & 0x800);
    case FD_NULL: return 0;
    case FD_ZERO: memset(buf, 0, n); return (int64_t)n;
    case FD_RANDOM: crypto_random(buf, n); return (int64_t)n;
    case FD_FILE: {
        int r = at >= 0 ? vfs_pread(f->vfd, buf, n, (uint64_t)at) : vfs_read(f->vfd, buf, n);
        return r < 0 ? -EBADF : r;
    }
    case FD_FATFILE: {
        uint64_t o = at >= 0 ? (uint64_t)at : f->off;
        int r = fatfs_read(f->path, o, buf, n);
        if (r < 0) return -EBADF;
        if (at < 0) f->off += (uint64_t)r;
        return r;
    }
    case FD_SHM: {
        int64_t r = shm_io(f->shm - 1, at >= 0 ? (uint64_t)at : f->off, buf, n, 0);
        if (r > 0 && at < 0) f->off += (uint64_t)r;
        return r;
    }
    case FD_EVENT: {                                        /* the count (semaphore: 1), then less of it */
        if (n < 8) return -EINVAL;
        for (;;) {
            uint64_t fl = lx_cli();
            uint64_t c = g_evt[f->obj - 1].count;
            if (c) {
                uint64_t give = g_evt[f->obj - 1].sem ? 1 : c;
                g_evt[f->obj - 1].count = c - give;
                lx_sti(fl);
                memcpy(buf, &give, 8);
                return 8;
            }
            lx_sti(fl);
            if (f->flags & 0x800) return -EAGAIN;
            lx_sleep(1);
            if (f->type != FD_EVENT) return -EBADF;
        }
    }
    case FD_TIMER: {                                        /* how many times it came due, then zero */
        if (n < 8) return -EINVAL;
        for (;;) {
            uint64_t fl = lx_cli();
            tmr_update(f->obj - 1);
            uint64_t c = g_tmr[f->obj - 1].count;
            if (c) {
                g_tmr[f->obj - 1].count = 0;
                lx_sti(fl);
                memcpy(buf, &c, 8);
                return 8;
            }
            lx_sti(fl);
            if (f->flags & 0x800) return -EAGAIN;
            if (lx_signal_pending(L)) return -EINTR;
            lx_sleep(1);
            if (f->type != FD_TIMER) return -EBADF;
        }
    }
    case FD_SIGNAL: {                                       /* struct signalfd_siginfo per signal */
        if (n < 128) return -EINVAL;
        for (;;) {
            uint64_t want = L->sigpending & g_sfd[f->obj - 1].mask;
            if (want) {
                int sig = __builtin_ctzll(want) + 1;
                L->sigpending &= ~(1ULL << (sig - 1));
                memset(buf, 0, 128);
                uint32_t *si = (uint32_t *)buf;
                si[0] = (uint32_t)sig;                      /* ssi_signo */
                si[4] = L->pid;                             /* ssi_pid */
                si[5] = L->uid;                             /* ssi_uid */
                return 128;
            }
            if (f->flags & 0x800) return -EAGAIN;
            if (lx_signal_pending(L)) return -EINTR;
            lx_sleep(1);
            if (f->type != FD_SIGNAL) return -EBADF;
        }
    }
    case FD_INOTIFY: {                                      /* whole events only, as Linux does */
        lx_ino_t *o = ino_for_fd(f);
        if (!o) return -EBADF;
        for (;;) {
            uint64_t fl = lx_cli();
            if (o->qlen) {
                if (o->qlen > LX_INO_QUEUE) { o->qlen = 0; lx_sti(fl); return -EIO; }
                uint32_t take = 0;
                while (take < o->qlen) {                    /* as many complete events as fit */
                    if (take + 16 > o->qlen) { o->qlen = 0; lx_sti(fl); return -EIO; }
                    uint32_t nl;
                    memcpy(&nl, o->q + take + 12, 4);
                    if (nl > LX_INO_QUEUE || take + 16 + nl > o->qlen) { o->qlen = 0; lx_sti(fl); return -EIO; }
                    if (take + 16 + nl > n) break;
                    take += 16 + nl;
                }
                if (!take) { lx_sti(fl); return -EINVAL; }
                memcpy(buf, o->q, take);
                memmove(o->q, o->q + take, o->qlen - take);
                o->qlen -= take;
                lx_sti(fl);
                return (int64_t)take;
            }
            lx_sti(fl);
            if (f->flags & 0x800) return -EAGAIN;
            if (lx_signal_pending(L)) return -EINTR;
            lx_sleep(1);
            if (f->type != FD_INOTIFY) return -EBADF;
        }
    }
    case FD_DIR: return -EISDIR;
    case FD_STDOUT: return 0;
    default: return -EBADF;
    }
}

static int64_t fd_write(lx_proc_t *L, int fd, const void *buf, size_t n, int64_t at)
{
    if (fd < 0 || fd >= LX_FDS) return -EBADF;
    lx_fd_t *f = &L->fd[fd];
    switch (f->type) {
    case FD_STDOUT: user_console_write((const char *)buf, n); return (int64_t)n;
    case FD_SOCK: return sock_send(f, buf, n, 0, 0);
    case FD_SPAIR: return f->pipe2 < 0 ? -EBADF : pipe_write(&g_pipe[f->pipe2], buf, n, f->flags & 0x800);
    case FD_PIPE: if (!f->pipe_wr || f->pipe < 0) return -EBADF; return pipe_write(&g_pipe[f->pipe], buf, n, f->flags & 0x800);
    case FD_NULL: case FD_ZERO: case FD_RANDOM: return (int64_t)n;
    case FD_SHM: {
        int64_t r = shm_io(f->shm - 1, at >= 0 ? (uint64_t)at : f->off, (void *)buf, n, 1);
        if (r > 0 && at < 0) f->off += (uint64_t)r;
        return r;
    }
    case FD_EVENT: {
        uint64_t v;
        if (n < 8) return -EINVAL;
        memcpy(&v, buf, 8);
        if (v == ~0ULL) return -EINVAL;
        uint64_t fl = lx_cli();
        uint64_t c = g_evt[f->obj - 1].count;
        int over = c + v < c || c + v == ~0ULL;
        if (!over) g_evt[f->obj - 1].count = c + v;
        lx_sti(fl);
        return over ? -EAGAIN : 8;
    }
    case FD_FILE: {
        int r = at >= 0 ? vfs_pwrite(f->vfd, buf, n, (uint64_t)at) : vfs_write(f->vfd, buf, n);
        if (r > 0) pc_forget(f->path);                      /* mappings made from now on see the new bytes */
        if (r >= 0) ino_event(f->path, IN_MODIFY);
        return r < 0 ? -EBADF : r;
    }
    case FD_FATFILE: {
        /* FAT files: append is native; writes elsewhere rewrite the file */
        uint64_t o = at >= 0 ? (uint64_t)at : f->off;
        long size = vfs_size(f->path);
        if (size >= 0 && o == (uint64_t)size) { if (fatfs_append(f->path, buf, n)) return -EBADF; }
        else {
            size_t nl = (size_t)(o + n > (uint64_t)size ? o + n : (uint64_t)size);
            uint8_t *tmp = (uint8_t *)(nl + 1 >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(nl + 1) : kmalloc(nl + 1));
            if (!tmp) return -ENOMEM;
            memset(tmp, 0, nl + 1);
            if (size > 0) fatfs_read(f->path, 0, tmp, (size_t)size);
            memcpy(tmp + o, buf, n);
            int rc = fatfs_write_file(f->path, tmp, nl);
            if (nl + 1 >= LARGE_ALLOC_THRESHOLD) kfree_large(tmp, nl + 1); else kfree(tmp);
            if (rc) return -EBADF;
        }
        if (at < 0) f->off = o + n;
        return (int64_t)n;
    }
    default: return -EBADF;
    }
}

/* struct stat (x86-64) */
typedef struct {
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad0;
    uint64_t rdev;
    int64_t  size, blksize, blocks;
    uint64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    int64_t  reserved[3];
} lx_stat_t;

static uint64_t path_ino(const char *p)
{
    uint64_t h = 1469598103934665603ULL;
    for (; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ULL;
    return h & 0x7FFFFFFFFFFFULL;
}

/* Hard links. KryzenFS has none, so link() copies the file, and this table
 * remembers which paths were linked so stat() reports st_nlink = 2. Debian's
 * shadow tools (groupadd, useradd, pwconv) lock /etc/passwd and /etc/group
 * by linking a temp file to <file>.lock and then checking that count. */
#define LX_HARDLINKS 64
static char g_hl[LX_HARDLINKS][2][160];

static void hardlink_forget(const char *jp)
{
    for (int i = 0; i < LX_HARDLINKS; i++)
        if (!strcmp(g_hl[i][0], jp) || !strcmp(g_hl[i][1], jp)) g_hl[i][0][0] = g_hl[i][1][0] = 0;
}

static void hardlink_add(const char *a, const char *b)
{
    if (strlen(a) >= 160 || strlen(b) >= 160) return;
    for (int i = 0; i < LX_HARDLINKS; i++) {
        if (g_hl[i][0][0] && (vfs_exists(g_hl[i][0]) || vfs_exists(g_hl[i][1]))) continue;    /* in use */
        snprintf(g_hl[i][0], 160, "%s", a);
        snprintf(g_hl[i][1], 160, "%s", b);
        return;
    }
}

static int hardlink_count(const char *jp)
{
    int n = 1;
    for (int i = 0; i < LX_HARDLINKS; i++) {
        if (!g_hl[i][0][0]) continue;
        if (!strcmp(g_hl[i][0], jp) && vfs_exists(g_hl[i][1])) n++;
        else if (!strcmp(g_hl[i][1], jp) && vfs_exists(g_hl[i][0])) n++;
    }
    return n;
}

/* ---- owners and permissions ------------------------------------------------------------
 * KryzenFS keeps no owner or mode bits. A file reads as root's, 0644 (0755 for programs
 * and scripts; folders 0755), except:
 *   - in the owner's places (/home/owner, /run/user/1000, /opt/tor-browser, and the JARVIS
 *     folders outside the Linux root) it is the owner's and private: 0600 (0700), folders 0700;
 *   - inside the shared temporary folders (/tmp, /var/tmp, /dev/shm) it belongs to whoever
 *     asks: one person uses this PC;
 *   - chmod and chown record the file in a table, as does making a file or folder with a
 *     private mode (0600, 0700, set-id bits) in root's places, or a folder in a temporary one.
 *     The table is saved to /var/lib/dpkg/kryzen-perms (temporary files are not saved).
 * tor refuses a DataDirectory that is not its own and 0700, ssh a key others can read,
 * tmux a socket folder others can open, git a repository someone else owns. */
#define LX_PERMS     4096
#define LX_PERM_FILE LX_ROOT "/var/lib/dpkg/kryzen-perms"

static int64_t stat_raw(const char *jp, int special, lx_stat_t *st);
typedef struct { char path[200]; uint16_t mode, has; uint32_t uid, gid; int next; } lx_perm_t;   /* has: 1 mode, 2 owner, 4 a socket */
static lx_perm_t g_perm[LX_PERMS];
static int g_perm_bucket[8192], g_nperms, g_perms_loaded, g_perms_dirty;
static int64_t g_perms_saved_cs;

static int perm_under(const char *jp, const char *dir)     /* jp is dir, or inside it */
{
    size_t n = strlen(dir);
    return !strncmp(jp, dir, n) && (!jp[n] || jp[n] == '/');
}

/* the folders everyone may write to, with the sticky bit: 1777 */
static int perm_sticky(const char *jp)
{
    return !strcmp(jp, LX_ROOT "/tmp") || !strcmp(jp, LX_ROOT "/var/tmp") || !strcmp(jp, LX_ROOT "/dev/shm") ||
           !strcmp(jp, LX_ROOT "/tmp/.X11-unix") || !strcmp(jp, LX_ROOT "/tmp/.ICE-unix");
}

/* Whose a file is when nothing was recorded: 1 the owner's, 2 whoever asks, 0 root's. */
static int perm_area(const char *jp)
{
    size_t rl = strlen(LX_ROOT);
    if (strncmp(jp, LX_ROOT, rl) || (jp[rl] && jp[rl] != '/')) return 1;             /* JARVIS folders */
    if (perm_under(jp, LX_ROOT "/home/owner") || perm_under(jp, LX_ROOT "/run/user/1000") ||
        perm_under(jp, LX_ROOT "/opt/tor-browser")) return 1;
    if (perm_sticky(jp)) return 0;
    if (perm_under(jp, LX_ROOT "/tmp") || perm_under(jp, LX_ROOT "/var/tmp") || perm_under(jp, LX_ROOT "/dev/shm")) return 2;
    return 0;
}

static void perm_default_owner(const lx_proc_t *L, const char *jp, uint32_t *uid, uint32_t *gid)
{
    int a = perm_area(jp);
    *uid = a == 1 ? LINUX_OWNER_UID : a == 2 && L ? L->uid : 0;
    *gid = a == 1 ? LINUX_OWNER_UID : a == 2 && L ? L->gid : 0;
}

static void perms_index(void)
{
    memset(g_perm_bucket, 0, sizeof(g_perm_bucket));
    for (int i = 0; i < g_nperms; i++) {
        uint32_t b = link_hash(g_perm[i].path);
        g_perm[i].next = g_perm_bucket[b];
        g_perm_bucket[b] = i + 1;
    }
}

static uint32_t perm_num(const char **p, int base)
{
    uint32_t v = 0;
    while (**p >= '0' && **p < '0' + base) v = v * (uint32_t)base + (uint32_t)(*(*p)++ - '0');
    if (**p == ' ') (*p)++;
    return v;
}

/* the saved table: "mode uid gid has path" per line, mode in octal */
static void perms_load(void)
{
    if (g_perms_loaded) return;
    g_perms_loaded = 1;
    g_nperms = 0;
    long size = vfs_size(LX_PERM_FILE);
    if (size > 0 && size < 2 * 1024 * 1024) {
        char *buf = (char *)(size + 1 >= (long)LARGE_ALLOC_THRESHOLD ? kmalloc_large((size_t)size + 1) : kmalloc((size_t)size + 1));
        if (buf) {
            long got = vfs_read_file(LX_PERM_FILE, buf, (size_t)size + 1);
            buf[got > 0 && got <= size ? got : 0] = 0;
            for (char *p = buf; *p && g_nperms < LX_PERMS;) {
                char *eol = strchr(p, '\n');
                if (!eol) eol = p + strlen(p);
                const char *q = p;
                lx_perm_t e;
                memset(&e, 0, sizeof(e));
                e.mode = (uint16_t)(perm_num(&q, 8) & 07777);
                e.uid = perm_num(&q, 10);
                e.gid = perm_num(&q, 10);
                e.has = (uint16_t)(perm_num(&q, 10) & 7);
                size_t pl = (size_t)(eol - q);
                if (e.has && q < eol && *q == '/' && pl < sizeof(e.path)) {
                    memcpy(e.path, q, pl);
                    g_perm[g_nperms++] = e;
                }
                p = *eol ? eol + 1 : eol;
            }
            if (size + 1 >= (long)LARGE_ALLOC_THRESHOLD) kfree_large(buf, (size_t)size + 1); else kfree(buf);
        }
    }
    perms_index();
}

static void perms_write(void)
{
    size_t cap = (size_t)g_nperms * 240 + 1;
    char *buf = (char *)(cap >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(cap) : kmalloc(cap));
    if (!buf) return;
    size_t o = 0;
    for (int i = 0; i < g_nperms; i++) {
        if (perm_area(g_perm[i].path) == 2) continue;        /* temporary: not kept across a restart */
        o += (size_t)snprintf(buf + o, cap - o, "%o %u %u %u %s\n", g_perm[i].mode, g_perm[i].uid, g_perm[i].gid,
                              g_perm[i].has, g_perm[i].path);
    }
    vfs_write_file(LX_PERM_FILE, buf, o);
    if (cap >= LARGE_ALLOC_THRESHOLD) kfree_large(buf, cap); else kfree(buf);
}

/* Saves the table if it changed: at once when forced (a program ends), else at most every
 * 3 seconds, so a program making many private files does not rewrite it each time. */
static void perms_flush(int force)
{
    if (!g_perms_dirty) return;
    int64_t now = lx_now_cs();
    if (!force && now - g_perms_saved_cs < 300) return;
    perms_write();
    g_perms_dirty = 0;
    g_perms_saved_cs = now;
}

static void perms_save(void)
{
    g_perms_dirty = 1;
    perms_flush(0);
}

static int perm_find(const char *jp)
{
    perms_load();
    if (!g_nperms) return -1;
    for (int i = g_perm_bucket[link_hash(jp)]; i; i = g_perm[i - 1].next)
        if (!strcmp(g_perm[i - 1].path, jp)) return i - 1;
    return -1;
}

static void perm_drop_at(int i)
{
    int saved = perm_area(g_perm[i].path) != 2;
    g_perm[i] = g_perm[--g_nperms];
    perms_index();
    if (saved) perms_save();
}

/* A file is gone (unlink, rmdir, or a new one made in its place): its record goes too. */
static void perm_forget(const char *jp)
{
    int i = perm_find(jp);
    if (i >= 0) perm_drop_at(i);
}

/* Records a mode (mode >= 0) and/or owner (uid or gid >= 0) for jp. A value equal to
 * what the file reads as anyway is not kept, so the table holds only exceptions. */
static void perm_set(const lx_proc_t *L, const char *jp, int mode, int64_t uid, int64_t gid)
{
    int i = perm_find(jp);
    lx_perm_t e;
    if (i >= 0) e = g_perm[i]; else { memset(&e, 0, sizeof(e)); snprintf(e.path, sizeof(e.path), "%s", jp); }
    if (strlen(jp) >= sizeof(e.path)) return;
    if (mode >= 0) {
        lx_stat_t base;
        stat_raw(jp, 0, &base);
        if ((uint32_t)mode == (base.mode & 07777)) e.has &= (uint16_t)~1u;
        else { e.mode = (uint16_t)mode; e.has |= 1; }
    }
    if (uid >= 0 || gid >= 0) {
        uint32_t du, dg;
        perm_default_owner(L, jp, &du, &dg);
        uint32_t cu = (e.has & 2) ? e.uid : du, cg = (e.has & 2) ? e.gid : dg;
        if (uid >= 0) cu = (uint32_t)uid;
        if (gid >= 0) cg = (uint32_t)gid;
        if (perm_area(jp) != 2 && cu == du && cg == dg) e.has &= (uint16_t)~2u;
        else { e.uid = cu; e.gid = cg; e.has |= 2; }
    }
    if (!e.has) { if (i >= 0) perm_drop_at(i); return; }
    if (i < 0) {
        if (g_nperms >= LX_PERMS) return;                     /* full: it reads as the default */
        i = g_nperms++;
        g_perm[i] = e;
        uint32_t b = link_hash(e.path);
        g_perm[i].next = g_perm_bucket[b];
        g_perm_bucket[b] = i + 1;
    } else {
        int next = g_perm[i].next;
        g_perm[i] = e;
        g_perm[i].next = next;
    }
    if (perm_area(jp) != 2) perms_save();
}

/* A file or folder was just made by L with the mode it asked for (umask applied).
 * The owner's places are private anyway; in temporary folders only folders are kept
 * (mkstemp files come and go by the thousand). */
static void perm_created(const lx_proc_t *L, const char *jp, uint32_t mode, int dir)
{
    perm_forget(jp);
    mode &= 07777;
    int area = perm_area(jp);
    if (area == 1 || (area == 2 && !dir)) return;
    int narrow = dir ? (mode & 055) != 055 : (mode & 044) != 044;
    if (narrow || (mode & 07000)) perm_set(L, jp, (int)mode, -1, -1);
}

/* rename: the record follows the file, and a folder's records follow its contents */
static void perm_moved(const char *from, const char *to)
{
    perms_load();
    if (!g_nperms) return;
    size_t fl = strlen(from), tl = strlen(to);
    int changed = 0;
    for (int i = 0; i < g_nperms; i++) {
        char *p = g_perm[i].path;
        if (strncmp(p, from, fl) || (p[fl] && p[fl] != '/')) continue;
        if (tl + strlen(p + fl) >= sizeof(g_perm[i].path)) { g_perm[i] = g_perm[--g_nperms]; i--; changed = 1; continue; }
        char np[200];
        snprintf(np, sizeof(np), "%s%s", to, p + fl);
        memcpy(p, np, sizeof(np));
        changed = 1;
    }
    if (changed) { perms_index(); perms_save(); }
}

/* A socket file (bind on a path): stat reports it as one, as Linux does, so
 * a program that finds the file of a server that is gone (it crashed, or
 * the computer was turned off) knows it may remove it and bind again
 * (LibreOffice's single-instance pipe, X servers, D-Bus). */
static void perm_mark_socket(const lx_proc_t *L, const char *jp)
{
    int i = perm_find(jp);
    lx_perm_t e;
    if (i >= 0) e = g_perm[i];
    else {
        if (strlen(jp) >= sizeof(e.path) || g_nperms >= LX_PERMS) return;
        memset(&e, 0, sizeof(e));
        snprintf(e.path, sizeof(e.path), "%s", jp);
    }
    uint32_t du, dg;
    perm_default_owner(L, jp, &du, &dg);
    if (!(e.has & 2)) { e.uid = L ? L->uid : du; e.gid = L ? L->gid : dg; e.has |= 2; }
    if (!(e.has & 1)) { e.mode = (uint16_t)(0777 & ~(L ? L->umask : 022)); e.has |= 1; }
    e.has |= 4;
    if (i >= 0) g_perm[i] = e; else g_perm[g_nperms++] = e;
    perms_index();
    if (perm_area(jp) != 2) perms_save();
}

/* ---- kernel servers: local sockets the kernel itself answers -----------------
 * Kryzen's display server (desktop/wayland.c) lives in the kernel, and Linux
 * programs reach it as they reach any Wayland compositor: connect() to
 * $XDG_RUNTIME_DIR/wayland-0. The listener has no Linux process behind it;
 * the kernel accepts the connections and reads and writes their two pipes,
 * with the descriptors that travel with the bytes (SCM_RIGHTS: the shared
 * memory windows are drawn in one way, the keyboard map the other). */
#define LX_KCONN 96
#define LX_KFD   512
static struct { int used, rd, wr; } g_kconn[LX_KCONN];
static struct { int used; lx_fd_t fd; } g_kfd[LX_KFD];

int linux_kserver_listen(const char *path)
{
    char jp[256];
    snprintf(jp, sizeof(jp), "%s%s", LX_ROOT, path);
    if (vfs_exists(jp)) vfs_delete(jp);                     /* left from the last session */
    perm_forget(jp);
    if (vfs_write_file(jp, "", 0) != 0) return -1;
    perm_mark_socket(NULL, jp);
    perm_set(NULL, jp, 0777, -1, -1);                       /* srwxrwxrwx: the folder above guards it */
    uint64_t f = lx_cli();
    int r = -1;
    for (int i = 0; i < LX_LISTENERS && r < 0; i++) {
        if (g_lsn[i].used) continue;
        memset(&g_lsn[i], 0, sizeof(g_lsn[i]));
        g_lsn[i].used = 1;
        g_lsn[i].refs = 1;                                  /* the kernel's: never let go */
        snprintf(g_lsn[i].upath, sizeof(g_lsn[i].upath), "%s", path);
        r = i;
    }
    lx_sti(f);
    return r;
}

/* A waiting connection, or -1 (none). */
int linux_kserver_accept(int ls)
{
    if (ls < 0 || ls >= LX_LISTENERS) return -1;
    uint64_t f = lx_cli();
    int c = -1;
    if (g_lsn[ls].used && g_lsn[ls].count) {
        for (int i = 0; i < LX_KCONN && c < 0; i++) if (!g_kconn[i].used) c = i;
        if (c >= 0) {
            int h = g_lsn[ls].head;
            g_kconn[c].used = 1;
            g_kconn[c].rd = g_lsn[ls].q_rd[h];              /* the client writes this one */
            g_kconn[c].wr = g_lsn[ls].q_wr[h];              /* and reads this one */
            g_lsn[ls].head = (h + 1) % LX_BACKLOG;
            g_lsn[ls].count--;
        }
    }
    lx_sti(f);
    return c;
}

static int kfd_put(const lx_fd_t *fd)
{
    for (int i = 0; i < LX_KFD; i++)
        if (!g_kfd[i].used) { g_kfd[i].used = 1; g_kfd[i].fd = *fd; return i; }
    return -1;
}

/* Bytes the client sent (non-blocking): >0 read, 0 the client is gone,
 * -EAGAIN nothing yet. Descriptors that came with them go to kfds[]
 * (handles for linux_kfd_*), in the order they were sent. */
int64_t linux_kconn_read(int c, void *buf, size_t n, int *kfds, int max, int *nk)
{
    *nk = 0;
    if (c < 0 || c >= LX_KCONN || !g_kconn[c].used) return 0;
    uint64_t f = lx_cli();
    lx_pipe_t *p = &g_pipe[g_kconn[c].rd];
    int64_t r = p->count ? pipe_read(p, buf, n, 1) : p->writers <= 0 ? 0 : -EAGAIN;
    if (r > 0) {
        for (;;) {                                          /* oldest first: the order they were sent */
            int best = -1;
            for (int q = 0; q < LX_INFLIGHT; q++)
                if (g_infl[q].used && g_infl[q].pipe == g_kconn[c].rd && g_infl[q].pos < p->rtotal &&
                    (best < 0 || g_infl[q].pos < g_infl[best].pos)) best = q;
            if (best < 0) break;
            lx_fd_t pf = g_infl[best].fd;
            g_infl[best].used = 0;
            int k = *nk < max ? kfd_put(&pf) : -1;
            if (k < 0) { lx_sti(f); fd_drop(&pf); f = lx_cli(); continue; }
            kfds[(*nk)++] = k;
        }
    }
    lx_sti(f);
    return r;
}

/* Sends a message whole, with descriptors (handles) attached to its first
 * byte. -EAGAIN when the client has not read enough to make room. */
int64_t linux_kconn_write(int c, const void *buf, size_t n, const int *kfds, int nk)
{
    if (c < 0 || c >= LX_KCONN || !g_kconn[c].used) return -32;
    uint64_t f = lx_cli();
    lx_pipe_t *p = &g_pipe[g_kconn[c].wr];
    if (p->readers <= 0) { lx_sti(f); return -32; }         /* EPIPE: the client is gone */
    if (LX_PIPE_CAP - p->count < n) { lx_sti(f); return -EAGAIN; }
    for (int i = 0; i < nk; i++) {
        int k = kfds[i], slot = -1;
        if (k < 0 || k >= LX_KFD || !g_kfd[k].used) continue;
        for (int q = 0; q < LX_INFLIGHT && slot < 0; q++) if (!g_infl[q].used) slot = q;
        if (slot < 0) break;
        g_infl[slot].used = 1;
        g_infl[slot].pipe = g_kconn[c].wr;
        g_infl[slot].pos = p->wtotal;
        g_infl[slot].fd = g_kfd[k].fd;                      /* its own reference while in flight */
        pipe_ref(&g_kfd[k].fd);
        vfd_ref(&g_kfd[k].fd);
        g_infl[slot].fd.cloexec = 0;
    }
    int64_t r = pipe_write(p, buf, n, 1);
    lx_sti(f);
    return r;
}

/* Bytes the client can still take: what linux_kconn_write accepts whole. */
size_t linux_kconn_room(int c)
{
    if (c < 0 || c >= LX_KCONN || !g_kconn[c].used) return 0;
    return LX_PIPE_CAP - g_pipe[g_kconn[c].wr].count;
}

void linux_kconn_close(int c)
{
    if (c < 0 || c >= LX_KCONN || !g_kconn[c].used) return;
    uint64_t f = lx_cli();
    int rd = g_kconn[c].rd, wr = g_kconn[c].wr;
    g_kconn[c].used = 0;
    pipe_unref_one(rd, 0);                                  /* our read end, our write end */
    pipe_unref_one(wr, 1);
    lx_sti(f);
}

/* Shared memory a client passed: its size, and the physical page holding
 * byte `off` (0 past the end, or when it is not shared memory). The pages
 * are looked up on every use: the client may grow the object. */
int64_t linux_kfd_size(int k)
{
    if (k < 0 || k >= LX_KFD || !g_kfd[k].used || g_kfd[k].fd.type != FD_SHM || g_kfd[k].fd.shm <= 0) return -1;
    return (int64_t)g_shm[g_kfd[k].fd.shm - 1].size;
}

uint64_t linux_kfd_page(int k, uint64_t off)
{
    if (k < 0 || k >= LX_KFD || !g_kfd[k].used || g_kfd[k].fd.type != FD_SHM || g_kfd[k].fd.shm <= 0) return 0;
    lx_shm_t *o = &g_shm[g_kfd[k].fd.shm - 1];
    uint64_t pg = off / 4096;
    return off < o->size && pg < o->npages ? o->frames[pg] : 0;
}

/* Copy from a Wayland client's shared pixel buffer.  Low frames are already
 * identity-mapped; high frames are mapped one page at a time through a
 * compositor-only scratch address so fragmented RAM works as well. */
int linux_kfd_copy(int k, uint64_t off, void *dst, size_t n)
{
    int64_t fdsize = linux_kfd_size(k);
    if (!dst || fdsize < 0 || off > (uint64_t)fdsize || n > (uint64_t)fdsize - off) return -1;
    static int map_lock = -1;
    if (map_lock < 0) map_lock = kmutex_create("wayland-shm-copy");
    if (map_lock < 0 || kmutex_lock(map_lock) != 0) return -1;
    const uint64_t scratch = 0xFFFFFF9F00000000ULL;
    size_t done = 0;
    int rc = 0;
    while (done < n) {
        uint64_t at = off + done;
        uint64_t phys = linux_kfd_page(k, at);
        if (!phys) { rc = -1; break; }
        size_t in_page = (size_t)(at & 4095);
        size_t take = 4096 - in_page;
        if (take > n - done) take = n - done;
        const void *src;
        if (phys < 0x100000000ULL) src = (const void *)(phys + in_page);
        else {
            uint64_t frame = phys & ~4095ULL;
            if (vmm_kernel_map_page(scratch, frame) != 0) { rc = -1; break; }
            src = (const void *)(scratch + in_page);
            memcpy((uint8_t *)dst + done, src, take);
            if (vmm_kernel_unmap_page(scratch) != frame) { rc = -1; break; }
            done += take;
            continue;
        }
        memcpy((uint8_t *)dst + done, src, take);
        done += take;
    }
    kmutex_unlock(map_lock);
    return rc;
}

/* A memory object holding `data` (read-only for the client): the keyboard map. */
int linux_kfd_new_shm(const void *data, size_t len)
{
    int s = shm_new(NULL);
    if (s < 0) return -1;
    if (shm_resize(s, len) != 0) { shm_unref(s); return -1; }
    for (size_t o = 0; o < len; o += 4096) {
        size_t l = len - o < 4096 ? len - o : 4096;
        memcpy((void *)g_shm[s].frames[o / 4096], (const uint8_t *)data + o, l);
    }
    lx_fd_t fd;
    memset(&fd, 0, sizeof(fd));
    fd.type = FD_SHM;
    fd.shm = s + 1;
    fd.vfd = -1; fd.pipe = -1; fd.pipe2 = -1; fd.sock = -1;
    snprintf(fd.path, sizeof(fd.path), "memfd:kryzen-keymap");
    uint64_t f = lx_cli();
    int k = kfd_put(&fd);
    lx_sti(f);
    if (k < 0) shm_unref(s);
    return k;
}

void linux_kfd_close(int k)
{
    if (k < 0 || k >= LX_KFD || !g_kfd[k].used) return;
    uint64_t f = lx_cli();
    lx_fd_t fd = g_kfd[k].fd;
    g_kfd[k].used = 0;
    lx_sti(f);
    fd_drop(&fd);
}

/* stat: the owner and mode a file reads as */
static void perm_apply(const lx_proc_t *L, const char *jp, lx_stat_t *st)
{
    uint32_t uid, gid;
    perm_default_owner(L, jp, &uid, &gid);
    int i = perm_find(jp);
    if (i >= 0) {
        if (g_perm[i].has & 1) st->mode = (st->mode & ~07777u) | g_perm[i].mode;
        if (g_perm[i].has & 2) { uid = g_perm[i].uid; gid = g_perm[i].gid; }
        if (g_perm[i].has & 4) { st->mode = 0140000 | (st->mode & 07777u); st->size = 0; st->blocks = 0; }   /* S_IFSOCK */
    }
    st->uid = uid;
    st->gid = gid;
}

static int64_t stat_raw(const char *jp, int special, lx_stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->dev = 0x801;
    st->nlink = 1;
    st->blksize = 4096;
    st->atime = st->mtime = st->ctime = (uint64_t)sys_utc_time();
    st->ino = path_ino(jp);
    if (!strncmp(jp, LX_ROOT "/proc", strlen(LX_ROOT "/proc")) && (jp[strlen(LX_ROOT "/proc")] == '/' || !jp[strlen(LX_ROOT "/proc")])) {
        const char *rel = jp[strlen(LX_ROOT "/proc")] ? jp + strlen(LX_ROOT "/proc/") : "";
        char r2[200];
        lx_proc_t *me = lx_cur();
        unsigned mypid = me ? me->pid : 1;
        if (!strcmp(rel, "self") || !strcmp(rel, "thread-self")) snprintf(r2, sizeof(r2), "%u", mypid);
        else if (!strncmp(rel, "self/", 5)) snprintf(r2, sizeof(r2), "%u/%s", mypid, rel + 5);
        else if (!strncmp(rel, "thread-self/", 12)) snprintf(r2, sizeof(r2), "%u/%s", mypid, rel + 12);
        else snprintf(r2, sizeof(r2), "%s", rel);
        int k = proc_kind(r2);
        if (!k) return -ENOENT;
        st->dev = 0x16;                                     /* its own file system (0:22), so `mountpoint /proc` holds */
        st->mode = k == 2 ? 040555 : 0100444;               /* /proc files report size 0, as on Linux */
        st->nlink = k == 2 ? 2 : 1;
        return 0;
    }
    if (special) {
        st->mode = 020666;                                  /* character device */
        st->rdev = special == FD_NULL ? 0x103 : special == FD_ZERO ? 0x105 : 0x109;
        return 0;
    }
    if (!strncmp(jp, LX_ROOT "/dev/shm", strlen(LX_ROOT "/dev/shm")) &&
        (!jp[strlen(LX_ROOT "/dev/shm")] || jp[strlen(LX_ROOT "/dev/shm")] == '/'))
        st->dev = 0x19;                                     /* tmpfs 0:25, as /proc/self/mountinfo says */
    if (!strcmp(jp, LX_ROOT) || vfs_is_dir(jp)) {
        st->mode = perm_sticky(jp) ? 041777 : perm_area(jp) == 1 ? 040700 : 040755; st->nlink = 2; st->size = 4096;
        st->atime = st->mtime = st->ctime = vfs_mtime(jp);
        return 0;
    }
    if (!vfs_exists(jp)) return -ENOENT;
    st->atime = st->mtime = st->ctime = vfs_mtime(jp);   /* kept per file: fontconfig, .pyc and make compare them */
    long sz = vfs_size(jp);
    st->size = sz < 0 ? 0 : sz;
    st->blocks = (st->size + 511) / 512;
    int exe = 0;
    if (strstr(jp, "/bin/") || strstr(jp, "/sbin/") || strstr(jp, "/libexec/") || strstr(jp, ".so")) exe = 1;
    else {   /* an ELF program, or a script (start-tor-browser, configure ...) */
        char h[8];
        int got = vfs_read_file(jp, h, sizeof(h));
        exe = (got >= 4 && h[0] == 0x7F && h[1] == 'E') || (got >= 2 && h[0] == '#' && h[1] == '!');
    }
    st->mode = perm_area(jp) == 1 ? (exe ? 0100700 : 0100600) : exe ? 0100755 : 0100644;
    st->nlink = (uint64_t)hardlink_count(jp);
    return 0;
}

/* stat of a path, with its owner and mode (see perm_area) */
static int64_t stat_path(const lx_proc_t *L, const char *jp, int special, lx_stat_t *st)
{
    int64_t r = stat_raw(jp, special, st);
    if (!r && !special && st->dev != 0x16) perm_apply(L, jp, st);
    return r;
}

static void stat_link(const char *lp, const char *target, lx_stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->dev = 0x801;
    st->nlink = 1;
    st->blksize = 4096;
    st->mode = 0120777;
    st->size = (int64_t)strlen(target);
    st->ino = path_ino(lp);
    st->atime = st->mtime = st->ctime = 1767225600;         /* links keep no time of their own: a fixed one */
}

static int64_t stat_fd(lx_proc_t *L, int fd, lx_stat_t *st)
{
    if (fd < 0 || fd >= LX_FDS || L->fd[fd].type == FD_FREE) return -EBADF;
    lx_fd_t *f = &L->fd[fd];
    if (f->type == FD_STDIN || f->type == FD_STDOUT) {
        memset(st, 0, sizeof(*st));
        st->mode = 020620; st->rdev = 0x8800; st->blksize = 1024; st->nlink = 1; st->ino = (uint64_t)fd + 1;
        return 0;
    }
    if (f->type == FD_EVENT || f->type == FD_EPOLL) {               /* anon_inode */
        memset(st, 0, sizeof(*st));
        st->mode = 0600; st->nlink = 1; st->blksize = 4096; st->ino = 0x6000000 + (uint64_t)f->obj;
        return 0;
    }
    if (f->type == FD_SHM) {
        memset(st, 0, sizeof(*st));
        st->mode = 0100600; st->nlink = 1; st->blksize = 4096; st->ino = 0x5000000 + (uint64_t)f->shm;
        st->size = (int64_t)g_shm[f->shm - 1].size;
        st->blocks = (st->size + 511) / 512;
        st->uid = L->uid; st->gid = L->gid;
        return 0;
    }
    if (f->type == FD_LINK) {
        const char *t = linux_link_get(f->path);
        stat_link(f->path, t ? t : "", st);
        return 0;
    }
    if (f->type == FD_PIPE) {
        memset(st, 0, sizeof(*st));
        st->mode = 010644;                                  /* S_IFIFO */
        st->blksize = LX_PIPE_CAP; st->nlink = 1; st->ino = (uint64_t)fd + 1;
        st->size = f->pipe >= 0 ? g_pipe[f->pipe].count : 0;
        return 0;
    }
    if (f->type >= FD_NULL) return stat_path(L, f->path, f->type, st);
    return stat_path(L, f->path, 0, st);
}

/* ---- directories --------------------------------------------------------------------- */
/* The entries of one folder, gathered for getdents64: name pool + types. */
typedef struct { char *pool; size_t used, cap; int n, max; uint32_t *off; uint8_t *type; } dents_t;

static void dents_add(dents_t *d, const char *name, size_t nl, int type)
{
    if (d->n >= d->max || d->used + nl + 1 > d->cap) return;
    for (int i = 0; i < d->n; i++)                          /* a link and a file of the same name */
        if (!strncmp(d->pool + d->off[i], name, nl) && d->pool[d->off[i] + nl] == 0) return;
    d->off[d->n] = (uint32_t)d->used;
    d->type[d->n++] = (uint8_t)type;
    memcpy(d->pool + d->used, name, nl);
    d->pool[d->used + nl] = 0;
    d->used += nl + 1;
}

static void dents_vfs(void *ctx, const char *name, size_t nl, int is_dir) { dents_add((dents_t *)ctx, name, nl, is_dir ? 4 : 8); }
static void dents_link(void *ctx, const char *name, const char *target) { (void)target; dents_add((dents_t *)ctx, name, strlen(name), 10); }

static int64_t lx_getdents64_locked(lx_proc_t *L, lx_fd_t *f, uint64_t ubuf, size_t count);
static int64_t lx_getdents64(lx_proc_t *L, int fd, uint64_t ubuf, size_t count)
{
    if (fd < 0 || fd >= LX_FDS || L->fd[fd].type != FD_DIR) return -ENOTDIR;
    if (!uok(ubuf, count, 1)) return -EFAULT;
    lx_fd_t *f = &L->fd[fd];
    /* big shared buffers: one listing at a time (listing may wait for a USB drive) */
    static int lock = -1;
    if (lock < 0) lock = kmutex_create("lx-getdents");
    int held = lx_release();
    kmutex_lock(lock);
    lx_reacquire(held);
    int64_t rc = lx_getdents64_locked(L, f, ubuf, count);
    kmutex_unlock(lock);
    return rc;
}

/* /proc's folders: its files, every running Linux program, a program's files and descriptors. */
static void proc_dents(lx_proc_t *L, const char *rel, dents_t *d)
{
    char nm[24];
    size_t rl = strlen(rel);
    for (size_t i = 0; i < sizeof(g_proc_files) / sizeof(g_proc_files[0]) + sizeof(g_proc_dirs) / sizeof(g_proc_dirs[0]); i++) {
        int is_dir = i >= sizeof(g_proc_files) / sizeof(g_proc_files[0]);
        const char *p = is_dir ? g_proc_dirs[i - sizeof(g_proc_files) / sizeof(g_proc_files[0])] : g_proc_files[i];
        if (!p[0]) continue;
        if (rl ? (strncmp(p, rel, rl) || p[rl] != '/') : 0) continue;   /* not in this folder */
        const char *name = rl ? p + rl + 1 : p;
        if (strchr(name, '/')) continue;                    /* deeper down */
        dents_add(d, name, strlen(name), is_dir ? 4 : 8);
    }
    if (!rl) {
        dents_add(d, "self", 4, 10);
        dents_add(d, "thread-self", 11, 10);
        for (int i = 0; i < LX_MAX; i++) {
            uint32_t pid = g_lx[i].pid;
            if (!pid || pid == LX_PID_CLAIMED || !proc_exists(pid)) continue;
            snprintf(nm, sizeof(nm), "%u", pid);
            dents_add(d, nm, strlen(nm), 4);
        }
        return;
    }
    unsigned long pid = 0;
    const char *e = rel;
    while (*e >= '0' && *e <= '9' && pid < 0x100000000UL) pid = pid * 10 + (unsigned long)(*e++ - '0');
    lx_proc_t *T = e > rel ? proc_lx((uint32_t)pid) : NULL;
    if (!T) return;
    if (!*e) {
        for (size_t i = 0; i < sizeof(g_proc_per) / sizeof(g_proc_per[0]); i++) dents_add(d, g_proc_per[i], strlen(g_proc_per[i]), 8);
        dents_add(d, "fd", 2, 4);
        dents_add(d, "exe", 3, 10);
        dents_add(d, "cwd", 3, 10);
    } else if (!strcmp(e, "/fd")) {
        for (int i = 0; i < LX_FDS; i++) {
            if (T->fd[i].type == FD_FREE) continue;
            snprintf(nm, sizeof(nm), "%d", i);
            dents_add(d, nm, strlen(nm), 10);
        }
    }
    (void)L;
}

static int64_t lx_getdents64_locked(lx_proc_t *L, lx_fd_t *f, uint64_t ubuf, size_t count)
{
    static char pool[262144];
    static uint32_t off[8192];
    static uint8_t type[8192];
    dents_t d = { pool, 0, sizeof(pool), 0, 8192, off, type };
    dents_add(&d, ".", 1, 4);
    dents_add(&d, "..", 2, 4);
    size_t prl = strlen(LX_ROOT "/proc");
    if (!strncmp(f->path, LX_ROOT "/proc", prl) && (!f->path[prl] || f->path[prl] == '/')) {
        char rel[200];
        proc_rel(L, f->path[prl] ? f->path + prl + 1 : "", rel, sizeof(rel));
        proc_dents(L, rel, &d);
    } else if (vfs_dir_entries(f->path, dents_vfs, &d) < 0) {
        /* a USB drive: its listing holds full paths, one per line */
        static char listing[32768];
        if (vfs_list(f->path, listing, sizeof(listing)) < 0) listing[0] = 0;
        size_t dl = strlen(f->path);
        for (const char *p = listing; *p;) {
            const char *eol = strchr(p, '\n');
            if (!eol) eol = p + strlen(p);
            const char *full = strchr(p, '/');
            if (full && full < eol && (size_t)(eol - full) > dl + 1 && !strncmp(full, f->path, dl) && full[dl] == '/' &&
                !memchr(full + dl + 1, '/', (size_t)(eol - full) - dl - 1))
                dents_add(&d, full + dl + 1, (size_t)(eol - full) - dl - 1, !strncmp(p, "[dir]", 5) ? 4 : 8);
            p = *eol ? eol + 1 : eol;
        }
    } else if (!strncmp(f->path, LX_ROOT, strlen(LX_ROOT))) {
        char lv[256];
        lx_view(f->path, lv, sizeof(lv));
        linux_links_in(lv, dents_link, &d);
    }
    /* hide the protected system folder */
    if (!strcmp(f->path, "/kryzen"))
        for (int i = 0; i < d.n; i++) if (!strcmp(pool + off[i], "system")) type[i] = 0;
    size_t o = 0;
    uint8_t *out = (uint8_t *)ubuf;
    for (int i = f->dirpos; i < d.n; i++) {
        f->dirpos = i;
        if (!type[i]) continue;
        const char *name = pool + off[i];
        size_t nl = strlen(name);
        size_t rl = (19 + nl + 1 + 7) & ~7ULL;
        if (o + rl > count) return o ? (int64_t)o : -EINVAL;
        char fp[512];
        snprintf(fp, sizeof(fp), "%s/%s", f->path, name);
        uint64_t ino = path_ino(fp);
        int64_t next = i + 1;
        uint16_t r16 = (uint16_t)rl;
        memcpy(out + o, &ino, 8);
        memcpy(out + o + 8, &next, 8);
        memcpy(out + o + 16, &r16, 2);
        out[o + 18] = type[i];
        memcpy(out + o + 19, name, nl + 1);
        o += rl;
    }
    f->dirpos = d.n;
    return (int64_t)o;
}

/* ---- memory ------------------------------------------------------------------------------- */
static uint32_t prot_flags(int prot)
{
    return VM_USER | ((prot & 2) ? VM_WRITE : 0) | ((prot & 4) ? VM_EXEC : 0);
}

/* ---- the file page cache ----
 * Private mappings of files (every library's code and data, Firefox's
 * omni.ja, the JVM's modules) take their pages from one copy of the file
 * kept here and shared by every program that maps it: Firefox's 170 MB
 * libxul.so is read once and held once, however many content processes it
 * starts. Pages are mapped copy-on-write, so a program that writes to one (a
 * library's data, relocations) gets its own copy first. An entry is checked
 * against the file's size and time, dropped when a program writes, renames,
 * truncates or deletes the file, and the least recently used go once the
 * cache holds more than a quarter of the memory.
 *
 * Programs use the cache at the same time, and filling it waits for the disk:
 * an entry being filled or mapped is pinned (pins), so another program can
 * neither evict it nor drop it for a write; a drop then only marks it dead,
 * and the last unpin lets it go. The table itself changes with interrupts off. */
#define LX_PC_MAX 128
static struct { int used, shm, pins, dead; uint32_t mtime; uint64_t size, last; char path[256]; } g_pc[LX_PC_MAX];
static uint64_t g_pc_tick;
static int g_pc_used;

static void pc_drop(int i)
{
    uint64_t irq = lx_cli();
    if (!g_pc[i].used) { lx_sti(irq); return; }
    if (g_pc[i].pins > 0) { g_pc[i].dead = 1; lx_sti(irq); return; }   /* in use: the last unpin lets it go */
    g_pc[i].used = g_pc[i].dead = 0;
    g_pc_used--;
    shm_unref(g_pc[i].shm);                                 /* pages still mapped stay with their programs */
    lx_sti(irq);
}

static void pc_unpin(int i)
{
    uint64_t irq = lx_cli();
    if (g_pc[i].pins > 0) g_pc[i].pins--;
    if (!g_pc[i].pins && g_pc[i].dead) pc_drop(i);
    lx_sti(irq);
}

static void pc_forget(const char *path)
{
    if (!g_pc_used) return;
    uint64_t irq = lx_cli();
    for (int i = 0; i < LX_PC_MAX; i++) if (g_pc[i].used && !g_pc[i].dead && !strcmp(g_pc[i].path, path)) pc_drop(i);
    lx_sti(irq);
}

/* With interrupts off: the live entry for this file, pinned, or -1. An entry
 * for an older version of the file is dropped on the way. */
static int pc_find_pin(const char *path, uint64_t size, uint32_t mt)
{
    for (int i = 0; i < LX_PC_MAX; i++) {
        if (!g_pc[i].used || g_pc[i].dead || strcmp(g_pc[i].path, path)) continue;
        if (g_pc[i].size == size && g_pc[i].mtime == mt) {
            g_pc[i].last = ++g_pc_tick;
            g_pc[i].pins++;
            return i;
        }
        pc_drop(i);                                         /* the file changed */
    }
    return -1;
}

/* The cache entry for this file (made empty if need be), pinned; or -1. */
static int pc_entry(const char *path)
{
    long size = vfs_size(path);
    if (size <= 0 || strlen(path) >= sizeof(g_pc[0].path)) return -1;
    uint32_t mt = vfs_mtime(path);
    uint64_t irq = lx_cli();
    int i = pc_find_pin(path, (uint64_t)size, mt);
    lx_sti(irq);
    if (i >= 0) return i;
    uint32_t np = (uint32_t)(((uint64_t)size + 4095) / 4096);
    uint64_t *frames = (uint64_t *)kmalloc_large((size_t)np * 8);
    if (!frames) return -1;
    memset(frames, 0, (size_t)np * 8);                      /* 0: not read in yet */
    irq = lx_cli();
    if ((i = pc_find_pin(path, (uint64_t)size, mt)) >= 0) {   /* another program made it meanwhile */
        lx_sti(irq);
        kfree_large(frames, (size_t)np * 8);
        return i;
    }
    int slot = -1;
    uint64_t total = 0;
    for (int k = 0; k < LX_PC_MAX; k++) {
        if (!g_pc[k].used) { if (slot < 0) slot = k; continue; }
        total += g_pc[k].size;
    }
    uint64_t frames_total = 0, frames_free = 0;
    pmm_get_stats(&frames_total, &frames_free);
    uint64_t budget = frames_total * 4096 / 4;
    while (slot < 0 || total + (uint64_t)size > budget) {   /* the least recently used make room */
        int lru = -1;
        for (int k = 0; k < LX_PC_MAX; k++)
            if (g_pc[k].used && !g_pc[k].pins && !g_pc[k].dead && (lru < 0 || g_pc[k].last < g_pc[lru].last)) lru = k;
        if (lru < 0) break;                                 /* the rest are in use */
        total -= g_pc[lru].size;
        pc_drop(lru);
        if (slot < 0) slot = lru;
    }
    int s = slot >= 0 ? shm_new(NULL) : -1;
    if (s < 0) { lx_sti(irq); kfree_large(frames, (size_t)np * 8); return -1; }
    lx_shm_t *o = &g_shm[s];
    o->frames = frames;
    o->cap = o->npages = np;
    o->size = (uint64_t)size;
    g_pc[slot].used = 1;
    g_pc[slot].dead = 0;
    g_pc[slot].pins = 1;
    g_pc[slot].shm = s;
    g_pc[slot].mtime = mt;
    g_pc[slot].size = (uint64_t)size;
    g_pc[slot].last = ++g_pc_tick;
    snprintf(g_pc[slot].path, sizeof(g_pc[slot].path), "%s", path);
    g_pc_used++;
    lx_sti(irq);
    return slot;
}

/* Reads the file's pages [first, first+n) into the pinned entry where not
 * there yet. 0, or -1 if memory or the file gave out. Two programs may fill
 * the same pages at once: the first frame stored wins. */
static int pc_fill(int i, uint32_t first, uint32_t n)
{
    lx_shm_t *o = &g_shm[g_pc[i].shm];
    if (first >= o->npages) return 0;
    if (n > o->npages - first) n = o->npages - first;
    int fd = -1, rc = 0;
    uint8_t *chunk = NULL;
    for (uint32_t p = first; p < first + n && !rc; p++) {
        if (o->frames[p]) continue;
        uint32_t run = 1;
        while (run < 16 && p + run < first + n && !o->frames[p + run]) run++;
        if (fd < 0) {
            fd = vfs_open(g_pc[i].path, VFS_FLAG_READ);
            chunk = fd >= 0 ? (uint8_t *)kmalloc_large(65536) : NULL;
            if (!chunk) { rc = -1; break; }
        }
        size_t want = (size_t)run * 4096, got = 0;
        while (got < want) {
            int r = vfs_pread(fd, chunk + got, want - got, (uint64_t)p * 4096 + got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        for (uint32_t k = 0; k < run; k++) {
            uint64_t fr = pmm_alloc_frame();
            if (!fr) { rc = -1; break; }
            memset((void *)fr, 0, 4096);
            size_t at = (size_t)k * 4096;
            if (at < got) memcpy((void *)fr, chunk + at, got - at < 4096 ? got - at : 4096);
            uint64_t irq = lx_cli();
            int mine = !o->frames[p + k];
            if (mine) o->frames[p + k] = fr;
            lx_sti(irq);
            if (!mine) pmm_free_frame(fr);
        }
        p += run - 1;
    }
    if (chunk) kfree_large(chunk, 65536);
    if (fd >= 0) vfs_close(fd);
    return rc;
}

/* Pages the cache holds, and how many of those only the cache holds (no
 * program has them mapped): those come back if the cache lets them go. */
static void pc_usage(uint64_t *pages, uint64_t *only)
{
    uint64_t n = 0, mine = 0;
    uint64_t irq = lx_cli();
    for (int i = 0; i < LX_PC_MAX; i++) {
        if (!g_pc[i].used || g_pc[i].dead) continue;
        lx_shm_t *o = &g_shm[g_pc[i].shm];
        for (uint32_t p = 0; o->frames && p < o->npages; p++)
            if (o->frames[p]) { n++; if (!pmm_frame_shared(o->frames[p])) mine++; }
    }
    lx_sti(irq);
    if (pages) *pages = n;
    if (only) *only = mine;
}

/* Memory is short: the least recently used files the cache holds go, until
 * want_pages frames came back or nothing more can go (an entry being filled
 * or mapped stays). Pages programs have mapped stay with them. */
static uint64_t pc_reclaim(uint64_t want_pages)
{
    uint64_t total = 0, start = 0, now = 0;
    pmm_get_stats(&total, &start);
    for (;;) {
        pmm_get_stats(&total, &now);
        if (now >= start + want_pages) break;
        uint64_t irq = lx_cli();
        int lru = -1;
        for (int k = 0; k < LX_PC_MAX; k++)
            if (g_pc[k].used && !g_pc[k].pins && !g_pc[k].dead && (lru < 0 || g_pc[k].last < g_pc[lru].last)) lru = k;
        if (lru >= 0) pc_drop(lru);
        lx_sti(irq);
        if (lru < 0) break;
    }
    return now > start ? now - start : 0;
}

/* Memory is short: cached file contents go, the file read cache first (its
 * files are read again from the disk), then the mapped-file cache. Returns
 * the frames that came back. Call only where no lock of the file system or
 * of this layer is held: a system call's entry, a fault from user mode, the
 * desktop's loop. */
uint64_t linux_reclaim(uint64_t want_pages)
{
    uint64_t total = 0, start = 0, now = 0;
    pmm_get_stats(&total, &start);
    vfs_reclaim(want_pages * 4096);
    pmm_get_stats(&total, &now);
    if (now < start + want_pages) pc_reclaim(start + want_pages - now);
    pmm_get_stats(&total, &now);
    return now > start ? now - start : 0;
}

/* Below a sixteenth of memory free, the caches give back enough to reach a
 * tenth. Programs then rarely meet an empty allocator in a page fault, where
 * the caches cannot be touched safely. A reclaim that found nothing to free
 * is not tried again for half a second: every system call passes here. */
void linux_memory_check(void)
{
    static uint64_t quiet_until;
    if (g_dclose_n) fd_drain_closes();                      /* files of programs that were ended */
    uint64_t total = 0, freef = 0;
    pmm_get_stats(&total, &freef);
    if (!total || freef >= total / 16 || g_kstate.uptime_ticks < quiet_until) return;
    uint64_t want = total / 10 - freef;
    if (linux_reclaim(want) < want)                         /* the caches are spent: rest a while */
        quiet_until = g_kstate.uptime_ticks + 50;
}

/* A program's page fault (in user mode, so nothing is locked) found no free
 * memory and nothing left to swap. First the caches give memory back; if
 * they have none, the program holding the most memory ends, as Linux's OOM
 * killer does, rather than whichever program happened to touch a new page
 * (a Python prompt died that way while the browser held the memory). The
 * faulting program then retries. 0: nothing could be freed, it ends itself. */
int linux_out_of_memory(void)
{
    uint64_t want = 256;                                    /* 1 MB: a burst of faults goes through */
    if (linux_reclaim(want) > 0) return 1;

    int mine = proc_current_space();
    int victim = -1;
    uint64_t most = 0;
    for (int i = 0; i < LX_MAX; i++) {
        if (!g_lx[i].pid || g_lx[i].space <= 0 || g_lx[i].space == mine || !proc_exists(g_lx[i].pid)) continue;
        uint64_t n = vm_space_pages(g_lx[i].space);
        if (n > most) { most = n; victim = i; }
    }
    uint64_t own = vm_space_pages(mine);
    if (victim < 0 || most <= own) return 0;                /* this program is the biggest: it goes */

    uint32_t pid = g_lx[victim].pid;
    const char *leaf = strrchr(g_lx[victim].exe, '/');
    terminal_printf("[MEMORY] Out of memory: ending %s (PID %u, %llu MB), the program using the most, so %s can go on\n",
                    leaf ? leaf + 1 : g_lx[victim].exe, pid, (unsigned long long)(most >> 8), proc_current_name());
    return proc_kill(pid) == 0;
}

/* The file's entry with pages [first, first+n) read in, pinned (pc_unpin when
 * mapped); -1 if the cache cannot have it. */
static int pc_get(const char *path, uint32_t first, uint32_t n)
{
    int pc = pc_entry(path);
    if (pc < 0) return -1;
    if (pc_fill(pc, first, n) != 0) { pc_unpin(pc); return -1; }
    return pc;
}

static int64_t lx_mmap_do(lx_proc_t *L, uint64_t addr, uint64_t len, int prot, int flags, int fd, int64_t off);

/* mmap, with a note in the log when memory runs out (programs often only say "out of memory"). */
static int64_t lx_mmap(lx_proc_t *L, uint64_t addr, uint64_t len, int prot, int flags, int fd, int64_t off)
{
    int64_t r = lx_mmap_do(L, addr, len, prot, flags, fd, off);
    if (r == -ENOMEM) {
        static uint32_t told;
        uint64_t total = 0, free_frames = 0;
        pmm_get_stats(&total, &free_frames);
        if (told++ < 16)
            terminal_printf("[LINUX] %s: mmap(0x%llx, %llu KB, prot %d, flags 0x%x, fd %d) ran out of memory (%llu MB free, %d regions)\n",
                            L->exe, (unsigned long long)addr, (unsigned long long)(len >> 10), prot, flags, fd,
                            (unsigned long long)(free_frames >> 8), vm_region_count(L->space));
    }
    return r;
}

static int64_t lx_mmap_do(lx_proc_t *L, uint64_t addr, uint64_t len, int prot, int flags, int fd, int64_t off)
{
    if (!len || (off & 0xFFF)) return -EINVAL;
    uint64_t size = (len + 0xFFF) & ~0xFFFULL;
    uint32_t pages = (uint32_t)(size >> 12);
    int fixed = (flags & 0x10) || (flags & 0x100000);       /* MAP_FIXED, MAP_FIXED_NOREPLACE */
    int anon = (flags & 0x20) != 0;
    if (!anon && (fd < 0 || fd >= LX_FDS || (L->fd[fd].type != FD_FILE && L->fd[fd].type != FD_FATFILE && L->fd[fd].type != FD_ZERO &&
                                             L->fd[fd].type != FD_SHM))) return -EBADF;
    int shared = (flags & 3) == 1;                           /* MAP_SHARED */
    int shm = -1, temp_shm = 0, pc = -1;
    if (shared && !anon && L->fd[fd].type == FD_SHM) shm = L->fd[fd].shm - 1;
    if (shared && !anon && L->fd[fd].type == FD_FILE && (prot & 2)) {     /* writable: one object per file */
        shm = fmap_object(L->fd[fd].path, (uint64_t)off + size);
        if (shm < 0) return -ENOMEM;
    }
    if (shared && anon) {                                    /* shared with children after fork */
        shm = shm_new(NULL);
        if (shm < 0) return -ENOMEM;
        if (shm_resize(shm, size) != 0) { shm_unref(shm); return -ENOMEM; }
        temp_shm = 1;
        off = 0;
    }
    if (fixed) {
        if (addr & 0xFFF) return -EINVAL;
        if ((flags & 0x100000) && vm_range_used(L->space, addr, size)) return -EEXIST;
        fmm_unmapped(L->space, addr, size, 1);
        vm_region_unmap(L->space, addr, pages);
    } else if (addr && !(addr & 0xFFF) && addr >= VM_USER_BASE && addr + size < LX_MMAP_TOP && !vm_range_used(L->space, addr, size)) {
        /* the hint is free: use it */
    } else {
        L->mmap_top -= size;
        while (vm_range_used(L->space, L->mmap_top, size)) L->mmap_top -= 0x100000;
        addr = L->mmap_top;
    }
    if (vm_region_add(L->space, addr, pages, VM_USER | VM_WRITE, shm >= 0 ? "shared" : anon ? "anon" : "file") != 0) {
        if (temp_shm) shm_unref(shm);
        static uint32_t told;
        if (told++ < 8) terminal_printf("[LINUX] %s: mmap of %llu KB at 0x%llx refused: %d memory regions in use\n", L->exe,
                                        (unsigned long long)(size >> 10), (unsigned long long)addr, vm_region_count(L->space));
        return -ENOMEM;
    }
    if (shm >= 0) {
        /* the object's own pages: what one process writes, the others see */
        lx_shm_t *o = &g_shm[shm];
        for (uint32_t i = 0; i < pages; i++) {
            uint64_t pi = (uint64_t)off / 4096 + i;
            if (pi >= o->npages) break;                     /* past its end: Linux would raise SIGBUS there */
            if (vm_map_shared_page(L->space, addr + (uint64_t)i * 4096, o->frames[pi], VM_USER | VM_WRITE) != 0) {
                vm_region_unmap(L->space, addr, pages);
                if (temp_shm) shm_unref(shm);
                return -ENOMEM;
            }
        }
        if (temp_shm) shm_unref(shm);                       /* the mapping keeps the pages */
        else if (L->fd[fd].type == FD_FILE) fmm_add(L->space, fmap_find(L->fd[fd].path), addr, size);
    } else if (!anon && L->fd[fd].type == FD_FILE && ((flags & 3) == 2 || ((flags & 3) == 1 && !(prot & 2))) && off >= 0 &&
               (pc = pc_get(L->fd[fd].path, (uint32_t)((uint64_t)off / 4096), pages)) >= 0) {
        /* the file's pages from the page cache, copy-on-write; past its end, zero pages as they are touched */
        lx_shm_t *o = &g_shm[g_pc[pc].shm];
        for (uint32_t i = 0; i < pages; i++) {
            uint64_t pi = (uint64_t)off / 4096 + i;
            if (pi >= o->npages || !o->frames[pi]) break;
            uint64_t va = addr + (uint64_t)i * 4096;
            if (vm_map_cow_page(L->space, va, o->frames[pi], VM_USER) != 0)
                memcpy((void *)va, (const void *)o->frames[pi], 4096);   /* no room to share: a private copy */
        }
        pc_unpin(pc);
    } else if (!anon && L->fd[fd].type != FD_ZERO) {
        /* copy the file's bytes in (private mappings: later writes stay in memory) */
        uint64_t done = 0;
        /* one buffer per call: reads may wait for the disk, and another
         * process mapping its own file meanwhile must not reuse it */
        uint8_t *chunk = (uint8_t *)kmalloc_large(65536);
        if (!chunk) { vm_region_unmap(L->space, addr, pages); return -ENOMEM; }
        while (done < len) {
            size_t k = len - done < 65536 ? (size_t)(len - done) : 65536;
            int64_t r = fd_read(L, fd, chunk, k, off + (int64_t)done);
            if (r <= 0) break;
            memcpy((void *)(addr + done), chunk, (size_t)r);
            done += (uint64_t)r;
            if ((size_t)r < k) break;
        }
        kfree_large(chunk, 65536);
    }
    vm_region_protect(L->space, addr, pages, prot_flags(prot));
    return (int64_t)addr;
}

/* ---- the program image ---------------------------------------------------------------------- */
typedef struct {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} ehdr_t;
typedef struct { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; } phdr_t;

static uint8_t *load_file(const char *jp, size_t *len)
{
    long size = vfs_size(jp);
    if (size <= 0 || vfs_is_dir(jp)) return NULL;
    size_t cap = (size_t)size + 1;
    uint8_t *b = (uint8_t *)(cap >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(cap) : kmalloc(cap));
    if (!b) return NULL;
    if (vfs_read_file(jp, (char *)b, cap) != size) { if (cap >= LARGE_ALLOC_THRESHOLD) kfree_large(b, cap); else kfree(b); return NULL; }
    *len = (size_t)size;
    return b;
}

static void free_file(uint8_t *b, size_t len)
{
    if (!b) return;
    if (len + 1 >= LARGE_ALLOC_THRESHOLD) kfree_large(b, len + 1); else kfree(b);
}

/* Maps an ELF image. Returns the load bias (0 for ET_EXEC), or -1. */
static int64_t map_elf(lx_proc_t *L, const uint8_t *img, size_t size, uint64_t want_base, uint64_t *end_out, const char **why)
{
    const ehdr_t *eh = (const ehdr_t *)img;
    if (size < sizeof(*eh) || memcmp(eh->ident, "\x7f" "ELF", 4) || eh->ident[4] != 2 || eh->machine != 0x3E) { *why = "not a 64-bit x86 program"; return -1; }
    if (eh->type != 2 && eh->type != 3) { *why = "not an executable"; return -1; }
    if (eh->phoff + (uint64_t)eh->phnum * sizeof(phdr_t) > size) { *why = "damaged program file"; return -1; }
    uint64_t bias = eh->type == 3 ? want_base : 0;
    uint64_t end = 0;
    for (int i = 0; i < eh->phnum; i++) {
        const phdr_t *ph = (const phdr_t *)(img + eh->phoff + (uint64_t)i * sizeof(phdr_t));
        if (ph->type != 1 || !ph->memsz) continue;
        uint64_t va = bias + ph->vaddr;
        if (va < VM_USER_BASE && (va < VM_LOW_USER_START || va + ph->memsz > VM_LOW_USER_END)) {
            *why = va < VM_LOW_USER_START ? "linked below 4 MB, which this system keeps for itself"
                                          : "linked at a fixed address larger than the 60 MB low program area";
            return -1;
        }
        if (ph->offset + ph->filesz > size || ph->filesz > ph->memsz) { *why = "damaged program file"; return -1; }
        uint64_t start = va & ~0xFFFULL;
        uint64_t stop = (va + ph->memsz + 0xFFF) & ~0xFFFULL;
        uint32_t pages = (uint32_t)((stop - start) >> 12);
        vm_region_unmap(L->space, start, pages);
        if (vm_region_add(L->space, start, pages, VM_USER | VM_WRITE, "elf") != 0) { *why = "out of memory"; return -1; }
        memcpy((void *)va, img + ph->offset, ph->filesz);
        int prot = ((ph->flags & 4) ? 1 : 0) | ((ph->flags & 2) ? 2 : 0) | ((ph->flags & 1) ? 4 : 0);
        vm_region_protect(L->space, start, pages, prot_flags(prot));
        if (stop > end) end = stop;
    }
    if (end_out) *end_out = end;
    return (int64_t)bias;
}

/* ---- process start ---------------------------------------------------------------------------- */
static uint64_t push_bytes(uint64_t *sp, const void *d, size_t n)
{
    *sp -= n;
    memcpy((void *)*sp, d, n);
    return *sp;
}

/* Loads L->exe with arguments L->args into a new address space and enters it
 * in user mode (never returns on success). old_space, if non-zero, is the
 * caller's current space: it is freed on success and restored on failure, so
 * a failed execve leaves the old program running. envv/envc give the child's
 * environment; envv NULL uses a default PATH/HOME/... set. On failure returns
 * a positive errno and sets *why_out to a human reason. */
static int lx_load_and_enter(lx_proc_t *L, int old_space, char *const *envv, int envc_in, const char **why_out)
{
    static char msg[300];
    const char *why = "could not be started";
    size_t mlen = 0, ilen = 0;
    uint8_t *img = load_file(L->exe, &mlen), *interp = NULL;
    uint64_t entry = 0, main_bias = 0, interp_bias = 0, end = 0, phdr = 0;
    const ehdr_t *eh = (const ehdr_t *)img;

    int newsp = vm_space_create(L->pid);
    L->space = newsp;
    if (!img) why = "file could not be read";
    else if (newsp < 0 || proc_use_space(newsp) != 0) why = "not enough memory for a new address space";
    else {
        int64_t b = map_elf(L, img, mlen, LX_MAIN_BASE, &end, &why);
        if (b >= 0) {
            main_bias = (uint64_t)b;
            entry = main_bias + eh->entry;
            /* program headers in memory, and the interpreter if any */
            char ipath[256] = "";
            for (int i = 0; i < eh->phnum; i++) {
                const phdr_t *ph = (const phdr_t *)(img + eh->phoff + (uint64_t)i * sizeof(phdr_t));
                if (ph->type == 6) phdr = main_bias + ph->vaddr;
                if (ph->type == 3 && ph->filesz < sizeof(ipath)) { memcpy(ipath, img + ph->offset, ph->filesz); ipath[ph->filesz] = 0; }
                if (ph->type == 1 && !phdr && ph->offset == 0) phdr = main_bias + ph->vaddr + eh->phoff;
            }
            if (ipath[0]) {
                char jp[256];
                lx_path(L, -100, ipath, jp);
                interp = load_file(jp, &ilen);
                if (!interp) {
                    snprintf(msg, sizeof(msg), "needs %s (the Linux loader); install the Linux runtime: apt install libc6", ipath);
                    why = msg;
                    entry = 0;
                } else {
                    int64_t ib = map_elf(L, interp, ilen, LX_INTERP_BASE, NULL, &why);
                    if (ib < 0) entry = 0;
                    else { interp_bias = (uint64_t)ib; entry = interp_bias + ((const ehdr_t *)interp)->entry; }
                }
            }
        }
    }
    /* the heap (brk) follows the program; a fixed-address program in the
     * small low window gets it in the big private area instead */
    uint64_t brk_at = end < VM_USER_BASE ? LX_LOW_BRK_BASE : (end + 0x10000 + 0xFFF) & ~0xFFFULL;
    if (entry &&
        (vm_region_add(L->space, LX_STACK_TOP - (uint64_t)LX_STACK_PAGES * 4096, LX_STACK_PAGES, VM_USER | VM_WRITE, "stack") != 0 ||
         vm_region_add(L->space, brk_at, LX_BRK_PAGES, VM_USER | VM_WRITE, "brk") != 0)) {
        why = "not enough memory";
        entry = 0;
    }
    if (!entry) {
        free_file(img, mlen);
        free_file(interp, ilen);
        vm_space_destroy(newsp);
        L->space = old_space;
        if (old_space > 0) proc_use_space(old_space);       /* a failed execve keeps the old image */
        if (why_out) *why_out = why;
        return ENOEXEC;
    }
    L->brk_start = L->brk_cur = brk_at;
    L->mmap_top = LX_MMAP_TOP;

    /* the initial stack: strings, random bytes, auxv, envp, argv, argc */
    uint64_t sp = LX_STACK_TOP;
    /* per program slot, not on the kernel stack: this never returns on success */
    lx_xbuf_t *xb = lx_xbuf(L);
    if (!xb) { if (why_out) *why_out = "not enough memory"; return ENOMEM; }
    uint64_t *argv_p = xb->argv_p, *envp_p = xb->envp_p;
    int argc = 0;
    for (const char *a = L->args; argc < L->argc && argc < LX_ARGV_MAX; a += strlen(a) + 1) argv_p[argc++] = push_bytes(&sp, a, strlen(a) + 1);
    char cwdv[256], pwd[300], host[64];
    lx_view(L->cwd, cwdv, sizeof(cwdv));
    snprintf(pwd, sizeof(pwd), "PWD=%s", cwdv);
    setting_get("device_name", host, sizeof(host));
    char hostenv[96];
    snprintf(hostenv, sizeof(hostenv), "HOSTNAME=%s", host[0] ? host : "Kryzen-PC");
    int owner = L->uid == LINUX_OWNER_UID;                  /* the desktop's owner, not root */
    const char *const envs[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", owner ? "HOME=/home/owner" : "HOME=/root",
                           owner ? "USER=owner" : "USER=root", owner ? "LOGNAME=owner" : "LOGNAME=root", "SHELL=/bin/sh", "TERM=dumb",
                           "LANG=C.UTF-8", "COLUMNS=100", "LINES=30", pwd, hostenv };
    int envc = 0;
    if (envv) {                                             /* execve passed an environment: use it as given */
        for (int i = 0; i < envc_in && envc < LX_ENV_MAX; i++) envp_p[envc++] = push_bytes(&sp, envv[i], strlen(envv[i]) + 1);
    } else {
        for (size_t i = 0; i < sizeof(envs) / sizeof(envs[0]) && envc < LX_ENV_MAX; i++) {
            /* a default the caller set itself (linux_exec_env) is left to the caller's value */
            size_t nl = (size_t)(strchr(envs[i], '=') - envs[i]) + 1;
            int overridden = 0;
            const char *x = L->env;
            for (int k = 0; k < L->envc && !overridden; k++, x += strlen(x) + 1) overridden = !strncmp(x, envs[i], nl);
            if (!overridden) envp_p[envc++] = push_bytes(&sp, envs[i], strlen(envs[i]) + 1);
        }
        const char *e = L->env;                             /* linux_exec_env(): e.g. dpkg's DPKG_* */
        for (int i = 0; i < L->envc && envc < LX_ENV_MAX; i++, e += strlen(e) + 1)
            envp_p[envc++] = push_bytes(&sp, e, strlen(e) + 1);
    }
    char execfn[256];
    lx_view(L->exe, execfn, sizeof(execfn));
    uint64_t execfn_p = push_bytes(&sp, execfn, strlen(execfn) + 1);
    uint64_t plat_p = push_bytes(&sp, "x86_64", 7);
    uint8_t rnd[16];
    crypto_random(rnd, 16);
    uint64_t rnd_p = push_bytes(&sp, rnd, 16);
    sp &= ~0xFULL;
    uint64_t aux[][2] = {
        { 3, phdr }, { 4, sizeof(phdr_t) }, { 5, eh->phnum }, { 6, 4096 }, { 7, interp_bias }, { 8, 0 },
        { 9, main_bias + eh->entry }, { 11, 0 }, { 12, 0 }, { 13, 0 }, { 14, 0 }, { 16, 0x078bfbff }, { 17, 100 },
        { 23, 0 }, { 25, rnd_p }, { 31, execfn_p }, { 15, plat_p }, { 0, 0 },
    };
    size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + sizeof(aux) / 8;
    if (words & 1) sp -= 8;                                 /* keep rsp 16-byte aligned at argc */
    sp -= sizeof(aux);
    memcpy((void *)sp, aux, sizeof(aux));
    sp -= 8; *(uint64_t *)sp = 0;
    for (int i = envc - 1; i >= 0; i--) { sp -= 8; *(uint64_t *)sp = envp_p[i]; }
    sp -= 8; *(uint64_t *)sp = 0;
    for (int i = argc - 1; i >= 0; i--) { sp -= 8; *(uint64_t *)sp = argv_p[i]; }
    sp -= 8; *(uint64_t *)sp = (uint64_t)argc;

    free_file(img, mlen);
    free_file(interp, ilen);
    if (old_space > 0 && old_space != newsp) {             /* committed: drop the old image */
        fmm_unmapped(old_space, 0, 0, 1);
        vm_space_destroy(old_space);
    }
    { const char *lf = strrchr(L->exe, '/'); proc_set_name(lf ? lf + 1 : L->exe); }
    proc_set_note("");
    proc_mark_user();
    if (proc_get_gs_base()) proc_set_gs_base(0);            /* a new program starts with no GS base */
    usermode_enter(entry, sp);
    return 0;                                               /* unreached */
}

static void lx_main(void)
{
    lx_proc_t *L = lx_cur();
    if (!L) return;
    const char *leaf = strrchr(L->exe, '/');
    leaf = leaf ? leaf + 1 : L->exe;
    const char *why = "could not be started";
    int e = lx_load_and_enter(L, 0, NULL, 0, &why);         /* returns only on failure */
    if (e) {
        char line[400];
        snprintf(line, sizeof(line), "%s: %s\n", leaf, why);
        user_console_write(line, strlen(line));
        L->pid = 0;
    }
}

/* Is this file a Linux program (rather than a native JARVIS one)? Native
 * programs are fixed-address ELF files linked inside JARVIS user memory. */
int linux_is_program(const char *path)
{
    uint8_t h[64];
    char b[65];
    if (vfs_read_file(path, b, sizeof(b)) < 64) return 0;
    memcpy(h, b, 64);
    const ehdr_t *eh = (const ehdr_t *)h;
    if (memcmp(eh->ident, "\x7f" "ELF", 4) || eh->ident[4] != 2) return 0;
    if (eh->type == 3) return 1;                            /* PIE / shared: Linux */
    if (eh->ident[7] == 3) return 1;                        /* ELFOSABI_LINUX */
    /* a fixed-address program below JARVIS user memory is a non-PIE Linux program */
    char fb[4097];
    int n = vfs_read_file(path, fb, sizeof(fb));
    if (n < 64) return 0;
    const uint8_t *full = (const uint8_t *)fb;
    for (int i = 0; i < eh->phnum && eh->phoff + (uint64_t)(i + 1) * sizeof(phdr_t) <= (uint64_t)n; i++) {
        const phdr_t *ph = (const phdr_t *)(full + eh->phoff + (uint64_t)i * sizeof(phdr_t));
        if (ph->type == 3) return 1;                        /* has an interpreter */
        if (ph->type == 1 && ph->vaddr < VM_USER_BASE) return 1;
    }
    return 0;
}

/* ---- finding programs: symbolic links, PATH, #! scripts --------------------------------------- */
/* Collapses "//", "/./" and "/../" in an absolute Linux path, in place. */
static void path_normalise(char *p)
{
    char out[512];
    size_t o = 0;
    for (const char *c = p; *c;) {
        while (*c == '/') c++;
        if (!*c) break;
        const char *e = c;
        while (*e && *e != '/') e++;
        size_t l = (size_t)(e - c);
        if (l == 1 && c[0] == '.') { c = e; continue; }
        if (l == 2 && c[0] == '.' && c[1] == '.') { while (o && out[o - 1] != '/') o--; if (o) o--; c = e; continue; }
        if (o + l + 2 >= sizeof(out)) break;
        out[o++] = '/';
        memcpy(out + o, c, l);
        o += l;
        c = e;
    }
    if (!o) out[o++] = '/';
    out[o] = 0;
    memcpy(p, out, o + 1);
}

/* A Linux path with every symbolic link in it followed (also in the middle:
 * /bin/python3 -> /usr/bin/python3 -> /usr/bin/python3.11). 0 when done. */
int linux_resolve_path(const char *in, char *out, size_t n)
{
    char cur[512];
    snprintf(cur, sizeof(cur), "%s", in);
    path_normalise(cur);
    for (int hops = 0; hops < 24; hops++) {
        int changed = 0;
        size_t len = strlen(cur);
        for (size_t i = 1; i <= len && !changed; i++) {
            if (cur[i] != '/' && cur[i] != 0) continue;
            char pre[512];
            memcpy(pre, cur, i);
            pre[i] = 0;
            const char *t = linux_link_get(pre);
            if (!t) continue;
            char next[512];
            if (t[0] == '/') snprintf(next, sizeof(next), "%s%s", t, cur + i);
            else {
                char dir[512];
                snprintf(dir, sizeof(dir), "%s", pre);
                char *sl = strrchr(dir, '/');
                if (sl) *sl = 0;
                snprintf(next, sizeof(next), "%s/%s%s", dir, t, cur + i);
            }
            path_normalise(next);
            snprintf(cur, sizeof(cur), "%s", next);
            changed = 1;
        }
        if (!changed) { snprintf(out, n, "%s", cur); return 0; }
    }
    return -1;                                              /* a loop of links */
}

/* The interpreter line of a script ("#!/usr/bin/python3 -u"): 1 if there is one. */
static int script_interp(const char *jp, char *interp, size_t in, char *arg, size_t an)
{
    char head[258];
    int r = vfs_read_file(jp, head, sizeof(head) - 1);
    if (r < 3 || head[0] != '#' || head[1] != '!') return 0;
    head[r] = 0;
    char *p = head + 2;
    while (*p == ' ' || *p == '\t') p++;
    char *e = p;
    while (*e && *e != ' ' && *e != '\t' && *e != '\n' && *e != '\r') e++;
    snprintf(interp, in, "%.*s", (int)(e - p), p);
    while (*e == ' ' || *e == '\t') e++;
    char *ae = e;
    while (*ae && *ae != '\n' && *ae != '\r') ae++;
    while (ae > e && (ae[-1] == ' ' || ae[-1] == '\t')) ae--;
    snprintf(arg, an, "%.*s", (int)(ae - e), e);
    return interp[0] != 0;
}

int linux_is_script(const char *jp)
{
    char i[128], a[128];
    return !vfs_is_dir(jp) && script_interp(jp, i, sizeof(i), a, sizeof(a));
}

/* A command name on the Linux PATH, or a Linux path, to the JARVIS path of
 * a program or script that can run. 1 if found. */
static const char *const g_lx_path_dirs[] = { "/usr/local/sbin", "/usr/local/bin", "/usr/sbin", "/usr/bin", "/sbin", "/bin" };
#define LX_PATH_DIRS (sizeof(g_lx_path_dirs) / sizeof(g_lx_path_dirs[0]))

int linux_find_command(const char *name, char *jp, size_t n)
{
    const char *const *dirs = g_lx_path_dirs;
    for (size_t d = 0; d < (name[0] == '/' ? 1 : LX_PATH_DIRS); d++) {
        char lp[512], rp[512];
        if (name[0] == '/') snprintf(lp, sizeof(lp), "%s", name);
        else snprintf(lp, sizeof(lp), "%s/%s", dirs[d], name);
        if (linux_resolve_path(lp, rp, sizeof(rp)) != 0) continue;
        snprintf(jp, n, "%s%s", LX_ROOT, rp);
        if (vfs_exists(jp) && !vfs_is_dir(jp) && (linux_is_program(jp) || linux_is_script(jp))) return 1;
    }
    return 0;
}

/* The path a script's interpreter is given, as Linux gives it: the one the
 * program was started by, symbolic links NOT followed. Some scripts look at
 * it: adduser is also "addgroup" (a link to itself) and only adds a group
 * when $0 says addgroup; given the followed path it added a user instead,
 * and openssh-client's setup script then found no _ssh group. `named` is
 * that path or a bare command name (searched on PATH); it is used only if
 * it really leads to jp, else jp's own Linux path. */
static void script_name_for(const char *named, const char *jp, char *out, size_t n)
{
    if (named && named[0] && (named[0] == '/' || !strchr(named, '/'))) {
        for (size_t d = 0; d < (named[0] == '/' ? 1 : LX_PATH_DIRS); d++) {
            char lp[512], rp[512], cand[600];
            if (named[0] == '/') snprintf(lp, sizeof(lp), "%s", named);
            else snprintf(lp, sizeof(lp), "%s/%s", g_lx_path_dirs[d], named);
            path_normalise(lp);
            if (linux_resolve_path(lp, rp, sizeof(rp)) != 0) continue;
            snprintf(cand, sizeof(cand), "%s%s", LX_ROOT, rp);
            if (!strcmp(cand, jp)) { snprintf(out, n, "%s", lp); return; }
        }
    }
    snprintf(out, n, "%s", !strncmp(jp, LX_ROOT "/", strlen(LX_ROOT) + 1) ? jp + strlen(LX_ROOT) : jp);
}

/* The next linux_exec() runs as this user (then root again). Programs the
 * owner opens from the desktop run as LINUX_OWNER_UID: some refuse root
 * (Tor Browser's launcher does). Files have no owners in KryzenFS, so this
 * changes what programs are told, not what they may open. */
static uint32_t g_next_uid, g_next_gid, g_next_owner;    /* g_next_*: only for the process inside linux_exec_as */

/* Extra environment for the next linux_exec() only ("K=V" strings). */
static char g_next_env[8192];
static int g_next_envc;

uint32_t linux_exec_env(const char *path, int argc, char **argv, const char *cwd, const char *const *env, int envc)
{
    return linux_exec_as(0, 0, path, argc, argv, cwd, env, envc);
}

/* Starts a program as this user with this extra environment. The settings
 * travel through globals to linux_exec(), so one start at a time. */
uint32_t linux_exec_as(uint32_t uid, uint32_t gid, const char *path, int argc, char **argv, const char *cwd,
                       const char *const *env, int envc)
{
    static int lock = -1;
    if (lock < 0) lock = kmutex_create("lx-exec");
    kmutex_lock(lock);
    g_next_uid = uid;
    g_next_gid = gid;
    g_next_owner = kthread_current_pid();
    size_t o = 0;
    g_next_envc = 0;
    for (int i = 0; i < envc; i++) {
        size_t l = strlen(env[i]);
        if (o + l + 1 >= sizeof(g_next_env)) break;
        memcpy(g_next_env + o, env[i], l + 1);
        o += l + 1;
        g_next_envc++;
    }
    uint32_t pid = linux_exec(path, argc, argv, cwd);
    g_next_envc = 0;
    g_next_uid = g_next_gid = g_next_owner = 0;
    kmutex_unlock(lock);
    return pid;
}

/* Starts a Linux program. argv[0] is the program name. Returns the PID. */
uint32_t linux_exec(const char *path, int argc, char **argv, const char *cwd)
{
    /* a script: run its interpreter with the script's Linux path */
    {
        char interp[128], arg[128];
        if (!linux_is_program(path) && script_interp(path, interp, sizeof(interp), arg, sizeof(arg))) {
            char ip[512];
            const char *want = interp;
            int use_arg = arg[0] != 0;
            const char *leaf = strrchr(interp, '/');
            if (leaf && !strcmp(leaf + 1, "env") && arg[0]) {      /* #!/usr/bin/env python3 */
                want = arg;
                use_arg = 0;
            }
            if (!linux_find_command(want, ip, sizeof(ip)) || !linux_is_program(ip)) {
                char line[300];
                snprintf(line, sizeof(line), "%s: its interpreter %s is not installed\n", argv[0], want);
                user_console_write(line, strlen(line));
                return 0;
            }
            char **nargv = (char **)kmalloc_large(sizeof(char *) * (LX_ARGV_MAX + 4));
            if (!nargv) return 0;
            char script_lp[512], iname[128], iarg[128];
            script_name_for(argc > 0 && argv ? argv[0] : NULL, path, script_lp, sizeof(script_lp));
            /* argv[0] is the interpreter as the #! line names it (Linux does
             * the same); a venv's python finds its pyvenv.cfg through it */
            const char *il = strrchr(want, '/');
            snprintf(iname, sizeof(iname), "%s", want[0] == '/' ? want : il ? il + 1 : want);
            snprintf(iarg, sizeof(iarg), "%s", arg);
            int k = 0;
            nargv[k++] = iname;
            if (use_arg) nargv[k++] = iarg;
            nargv[k++] = script_lp;
            for (int i = 1; i < argc && k < LX_ARGV_MAX + 2; i++) nargv[k++] = argv[i];
            nargv[k] = NULL;
            uint32_t pid = linux_exec(ip, k, nargv, cwd);
            kfree_large(nargv, sizeof(char *) * (LX_ARGV_MAX + 4));
            return pid;
        }
    }
    int s = lx_claim_slot();
    if (s < 0) return 0;
    lx_proc_t *L = &g_lx[s];
    memset(L, 0, sizeof(*L));
    L->pid = LX_PID_CLAIMED;                                /* still ours until it is running */
    L->fd = lx_fdtab(s);
    if (!L->fd) { L->pid = 0; return 0; }
    memset(L->fd, 0, sizeof(lx_fd_t) * LX_FDS);
    snprintf(L->exe, sizeof(L->exe), "%s", path);
    L->trace = vfs_exists(LX_ROOT "/.trace");
    int mine = g_next_owner == kthread_current_pid();       /* set by our own linux_exec_as */
    L->uid = mine ? g_next_uid : 0;
    L->gid = mine ? g_next_gid : 0;
    L->umask = 022;
    snprintf(L->cwd, sizeof(L->cwd), "%s", cwd && *cwd ? cwd : "/kryzen/data");
    size_t o = 0;
    for (int i = 0; i < argc && o < sizeof(L->args) - 2; i++) {
        size_t l = strlen(argv[i]);
        if (o + l + 1 >= sizeof(L->args)) break;
        memcpy(L->args + o, argv[i], l + 1);
        o += l + 1;
        L->argc++;
    }
    L->fd[0].type = FD_STDIN;
    L->fd[1].type = FD_STDOUT;
    L->fd[2].type = FD_STDOUT;
    if (mine) { memcpy(L->env, g_next_env, sizeof(L->env)); L->envc = g_next_envc; }
    const char *leaf = strrchr(path, '/');
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    uint32_t pid = proc_spawn(leaf ? leaf + 1 : path, lx_main, PRIO_USER, 0);
    L->pid = pid;
    if (irq & 0x200) __asm__ volatile ("sti");
    return pid;
}

/* ---- fork / exec / wait (Linux process creation) ------------------------------------------------ */

/* The calling program's user registers, read from the fixed layout the system
 * call stub leaves at the top of this process's kernel stack. */
static void capture_uframe(lx_uframe_t *f)
{
    uint64_t top = syscall_kernel_rsp;
    const uint64_t *k = (const uint64_t *)top;
    memcpy(f->fx, (const void *)(top - 640), 512);
    f->rsp = k[-1]; f->rcx = k[-2]; f->r11 = k[-3];
    f->rdi = k[-4]; f->rsi = k[-5]; f->rdx = k[-6];
    f->r10 = k[-7]; f->r8 = k[-8]; f->r9 = k[-9];
    f->rbx = k[-10]; f->rbp = k[-11]; f->r12 = k[-12];
    f->r13 = k[-13]; f->r14 = k[-14]; f->r15 = k[-15];
}

/* A forked child's first run: adopt the copied address space and TLS, then
 * return into user mode where the parent called fork, with rax = 0. */
static void lx_child_start(void)
{
    lx_proc_t *L = lx_cur();
    if (!L) return;
    if (proc_use_space(L->space) != 0) { L->pid = 0; return; }
    proc_mark_user();
    proc_set_fs_base(L->fs_base);
    proc_set_note("");
    usermode_resume(&L->uframe);
}

static int lx_free_slot(void) { return lx_claim_slot(); }

static void lx_thread_start(void)
{
    lx_thread_t *t = lx_thread_of(kthread_current_pid());
    if (!t) return;
    lx_proc_t *L = &g_lx[t->group];
    proc_set_shared_vm(1);                                  /* the program's space, not ours to free */
    if (L->pid != t->leader || proc_use_space(L->space) != 0) { t->tid = 0; return; }
    proc_mark_user();
    proc_set_fs_base(t->tls);
    proc_set_note("");
    usermode_resume(&t->uframe);
}

/* clone(CLONE_VM | CLONE_THREAD ...): a new thread of this program. */
static int64_t lx_clone_thread(lx_proc_t *L, uint64_t flags, uint64_t stack, uint64_t ptid, uint64_t ctid, uint64_t tls)
{
    if (!stack) return -EINVAL;
    lx_thread_t *t = NULL;
    for (int i = 0; i < LX_THREADS; i++) if (!g_lxt[i].tid || !proc_exists(g_lxt[i].tid)) { t = &g_lxt[i]; break; }
    if (!t) return -EAGAIN;
    memset(t, 0, sizeof(*t));
    t->group = (int)(L - g_lx);
    t->leader = L->pid;
    t->tls = (flags & 0x80000) ? tls : proc_get_fs_base();  /* CLONE_SETTLS */
    t->clear_tid = (flags & 0x200000) ? ctid : 0;           /* CLONE_CHILD_CLEARTID */
    t->alt_sp = t->alt_size = 0;                            /* a new thread has no signal stack yet */
    t->alt_off = 0;
    capture_uframe(&t->uframe);
    t->uframe.rsp = stack;
    const char *leaf = strrchr(L->exe, '/');
    uint64_t irq = lx_cli();
    uint32_t tid = proc_spawn(leaf ? leaf + 1 : L->exe, lx_thread_start, PRIO_USER, 0);
    if (!tid) { lx_sti(irq); return -EAGAIN; }
    t->tid = tid;
    if (!L->nthreads) L->lock_owner = kthread_current_pid();   /* from now on system calls take turns */
    L->nthreads++;
    if ((flags & 0x100000) && uok(ptid, 4, 1)) *(uint32_t *)ptid = tid;   /* CLONE_PARENT_SETTID */
    if ((flags & 0x1000000) && uok(ctid, 4, 1)) *(uint32_t *)ctid = tid;  /* CLONE_CHILD_SETTID */
    lx_sti(irq);
    return tid;
}

/* A thread's end: its clear_child_tid is zeroed and woken (pthread_join waits on it). */
static void lx_thread_exit(lx_proc_t *L, lx_thread_t *t, int code)
{
    if (t->clear_tid) {
        if (uok(t->clear_tid, 4, 1)) *(uint32_t *)t->clear_tid = 0;
        else terminal_printf("[LINUX] thread %u: its clear_child_tid 0x%llx is not writable at exit\n",
                             kthread_current_pid(), (unsigned long long)t->clear_tid);
        futex_wake(L->space, t->clear_tid, 1, ~0u);
    }
    t->tid = 0;
    if (L->nthreads > 0) L->nthreads--;
    lx_unlock(L);
    kthread_exit((uint64_t)code);
}

/* exit_group, a fatal signal, execve: every other thread ends. */
static void lx_kill_other_threads(lx_proc_t *L)
{
    uint32_t me = kthread_current_pid();
    for (int i = 0; i < LX_THREADS; i++) {
        if (!g_lxt[i].tid || g_lxt[i].leader != L->pid || g_lxt[i].tid == me) continue;
        uint32_t tid = g_lxt[i].tid;
        g_lxt[i].tid = 0;
        proc_kill(tid);
    }
}

/* The whole program ends with `code` (called by any of its threads). */
static void lx_group_exit(lx_proc_t *L, int code)
{
    lx_kill_other_threads(L);
    fmm_unmapped(L->space, 0, 0, 1);                        /* shared file mappings reach their files */
    for (int i = 0; i < LX_FDS; i++) if (L->fd[i].type) fd_close(L, i);
    perms_flush(1);                                         /* modes it set are kept */
    uint32_t leader = L->pid, me = kthread_current_pid();
    L->nthreads = 0;
    L->lock_owner = 0;
    if (me != leader) {                                     /* a thread ended it: the first thread goes too */
        lx_thread_t *t = lx_thread_of(me);
        if (t) t->tid = 0;
        L->pid = 0;
        proc_kill_code(leader, code);
        kthread_exit((uint64_t)code);
    }
    L->pid = 0;
    kthread_exit((uint64_t)code);
}

/* Linux fork: the child is a copy of this process with its own address space,
 * the same open files, and the parent's registers. Returns the child pid to
 * the parent and 0 to the child. */
static int64_t lx_fork_stack(lx_proc_t *L, uint64_t stack)
{
    int s = lx_free_slot();
    if (s < 0) return -EAGAIN;
    lx_proc_t *C = &g_lx[s];
    lx_fd_t *ct = lx_fdtab(s);
    if (!ct) { C->pid = 0; return -ENOMEM; }
    *C = *L;
    C->fd = ct;                                             /* its own table, a copy of the parent's */
    memcpy(C->fd, L->fd, sizeof(lx_fd_t) * LX_FDS);
    C->sigpending = 0;                                      /* handlers and mask are inherited, pending signals not */
    C->alarm_at = 0;
    C->nthreads = 0;                                        /* the child has one thread: the forking one */
    C->lock_owner = 0;
    C->clear_tid = 0;
    C->space = vm_space_clone(L->space, 0);
    if (C->space < 0) { C->pid = 0; return -ENOMEM; }
    fmm_cloned(L->space, C->space);
    capture_uframe(&C->uframe);
    if (stack) C->uframe.rsp = stack;                       /* clone(CLONE_VM, stack): runs on its own stack */
    C->fs_base = proc_get_fs_base();
    C->forked = 1;
    {
        uint64_t irq = lx_cli();
        for (int i = 0; i < LX_FDS; i++) { pipe_ref(&C->fd[i]); vfd_ref(&C->fd[i]); }   /* the child holds every pipe end and file too */
        lx_sti(irq);
    }

    const char *leaf = strrchr(C->exe, '/');
    uint64_t irq;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(irq) :: "memory");
    uint32_t pid = proc_spawn(leaf ? leaf + 1 : C->exe, lx_child_start, PRIO_USER, 0);
    if (!pid) {
        if (irq & 0x200) __asm__ volatile ("sti");
        for (int i = 0; i < LX_FDS; i++) {
            pipe_unref(&C->fd[i]);
            if (C->fd[i].type == FD_FILE && C->fd[i].vfd >= 0 && C->fd[i].vfd < LX_VFD_MAX && g_vfd_refs[C->fd[i].vfd]) g_vfd_refs[C->fd[i].vfd]--;
            if (C->fd[i].type == FD_SOCK && sock_slot(&C->fd[i]) >= 0 && g_sock_refs[sock_slot(&C->fd[i])]) g_sock_refs[sock_slot(&C->fd[i])]--;
        }
        vm_space_destroy(C->space);
        C->pid = 0;
        return -EAGAIN;
    }
    C->pid = pid;
    if (L->nthreads) proc_set_parent(pid, L->pid);          /* a thread's child is the program's: any thread may wait for it */
    if (irq & 0x200) __asm__ volatile ("sti");
    return pid;
}

static int64_t lx_fork(lx_proc_t *L) { return lx_fork_stack(L, 0); }

/* Reads a user argv/envp (a NULL-terminated array of string pointers) into a
 * kernel buffer. Returns the count, or -1 on a bad pointer. */
static int copy_user_strv(uint64_t uvec, char *buf, size_t bufsz, char **ptr, int maxn)
{
    int n = 0;
    size_t o = 0;
    if (!uvec) { ptr[0] = NULL; return 0; }
    for (n = 0; n < maxn - 1; n++) {
        if (!uok(uvec + (uint64_t)n * 8, 8, 0)) return -1;
        uint64_t s = ((const uint64_t *)uvec)[n];
        if (!s) break;
        if (o >= bufsz || ustr(buf + o, bufsz - o, s)) return -1;
        ptr[n] = buf + o;
        o += strlen(buf + o) + 1;
    }
    ptr[n] = NULL;
    return n;
}

/* Replaces this process's program with jp (following a #! line once). On
 * success it never returns; on failure it returns a positive errno. */
static int lx_exec_into(lx_proc_t *L, const char *jp, char **argv, int argc,
                        char *const *envv, int envc, int depth, const char **why, const char *named)
{
    char interp[128], sarg[128];
    if (depth <= 4 && !linux_is_program(jp) && script_interp(jp, interp, sizeof(interp), sarg, sizeof(sarg))) {
        const char *want = interp;
        int use_arg = sarg[0] != 0;
        const char *leaf = strrchr(interp, '/');
        if (leaf && !strcmp(leaf + 1, "env") && sarg[0]) { want = sarg; use_arg = 0; }
        char ip[512];
        if (!linux_find_command(want, ip, sizeof(ip)) || !linux_is_program(ip)) { *why = "its interpreter is not installed"; return ENOENT; }
        /* per slot and per depth (this argv may be the previous depth's) */
        lx_xbuf_t *xb = lx_xbuf(L);
        if (!xb) { *why = "not enough memory"; return ENOMEM; }
        char slp[512], iname[128], iarg[128], **nargv = xb->nargv[depth & 1];
        script_name_for(named, jp, slp, sizeof(slp));     /* the path it was started by, links not followed */
        const char *il = strrchr(want, '/');
        snprintf(iname, sizeof(iname), "%s", il ? il + 1 : want);
        snprintf(iarg, sizeof(iarg), "%s", sarg);
        int k = 0;
        nargv[k++] = iname;
        if (use_arg) nargv[k++] = iarg;
        nargv[k++] = slp;
        for (int i = 1; i < argc && k < LX_ARGV_MAX + 2; i++) nargv[k++] = argv[i];
        nargv[k] = NULL;
        return lx_exec_into(L, ip, nargv, k, envv, envc, depth + 1, why, want);
    }
    snprintf(L->exe, sizeof(L->exe), "%s", jp);
    for (int s = 1; s <= 64; s++)                           /* exec: handled signals go back to default, ignored stay */
        if (L->sigact[s].handler > 1) memset(&L->sigact[s], 0, sizeof(L->sigact[s]));
    L->altstack_sp = L->altstack_size = 0;
    size_t o = 0;
    L->argc = 0;
    for (int i = 0; i < argc; i++) {
        size_t l = strlen(argv[i]);
        if (o + l + 1 >= sizeof(L->args)) break;
        memcpy(L->args + o, argv[i], l + 1);
        o += l + 1;
        L->argc++;
    }
    for (int i = 0; i < LX_FDS; i++) if (L->fd[i].type && L->fd[i].cloexec) fd_close(L, i);
    return lx_load_and_enter(L, L->space, envv, envc, why);     /* noreturn on success */
}

static int64_t lx_execve(lx_proc_t *L, uint64_t upath, uint64_t uargv, uint64_t uenvp)
{
    char path[256];
    if (ustr(path, sizeof(path), upath)) return -EFAULT;
    if (!path[0]) return -ENOENT;
    if (path[0] != '/') {                                   /* "./configure", "bin/x": from the working folder, never PATH */
        char cwd[256], full[256];
        lx_view(L->cwd, cwd, sizeof(cwd));
        int k = snprintf(full, sizeof(full), "%s/%s", strcmp(cwd, "/") ? cwd : "", path);
        if (k < 0 || k >= (int)sizeof(full)) return -ENAMETOOLONG_;
        memcpy(path, full, sizeof(path));
    }
    char jp[512];
    if (!linux_find_command(path, jp, sizeof(jp))) return -ENOENT;

    /* per program slot: on success this never returns, so nothing could free a heap copy */
    lx_xbuf_t *xb = lx_xbuf(L);
    if (!xb) return -ENOMEM;
    char *argbuf = xb->argbuf, *envbuf = xb->envbuf, **argptr = xb->argptr, **envptr = xb->envptr;
    int argc = copy_user_strv(uargv, argbuf, LX_ARGS_BYTES, argptr, LX_ARGV_MAX + 1);
    int envc = copy_user_strv(uenvp, envbuf, LX_ENV_BYTES, envptr, LX_ENV_MAX + 1);
    if (argc >= LX_ARGV_MAX) return -E2BIG_;
    if (argc < 0 || envc < 0) return -EFAULT;

    const char *why = "exec failed";
    if (L->nthreads) {                                      /* Linux: the other threads end at execve */
        lx_kill_other_threads(L);
        L->nthreads = 0;
        L->lock_owner = 0;
    }
    int e = lx_exec_into(L, jp, argptr, argc, envptr, envc, 0, &why, path);
    return -e;                                              /* only reached on failure */
}

/* What a descriptor is ready for, as poll's revents (POLLIN 1, POLLOUT 4,
 * POLLERR 8, POLLHUP 0x10, POLLNVAL 0x20) for the asked events ev. */
static int fd_ready(lx_proc_t *L, int pfd, uint16_t ev, int depth)
{
    int rev = 0;
    if (pfd < 0 || pfd >= LX_FDS || L->fd[pfd].type == FD_FREE) return 0x20;
    lx_fd_t *f = &L->fd[pfd];
    if (f->type == FD_SOCK) {
        if (f->listener) { if (g_lsn[f->listener - 1].count) rev |= ev & 1; }
        else if (f->unix_s) rev |= 0x10;                                         /* not connected */
        else if (f->sock_dgram) { if (f->sock >= 0 && udp_pending(f->sock)) rev |= ev & 1; rev |= ev & 4; }
        else if (f->sock < 0) rev |= 0x10;                                       /* POLLHUP */
        else {
            int st = tcp_pending(f->sock);
            if (st & 3) rev |= ev & 1;
            if (st & 4) rev |= 0x10 | (ev & 1);
            else rev |= ev & 4;
        }
    } else if (f->type == FD_PIPE || f->type == FD_SPAIR) {
        int rd = f->type == FD_SPAIR || !f->pipe_wr;
        if (rd && f->pipe >= 0) {
            lx_pipe_t *pp = &g_pipe[f->pipe];
            if (pp->count) rev |= ev & 1;
            if (pp->writers <= 0) rev |= 0x10 | (ev & 1);                         /* POLLHUP */
        }
        if (f->type == FD_SPAIR || f->pipe_wr) {
            int wp = f->type == FD_SPAIR ? f->pipe2 : f->pipe;
            if (wp >= 0 && g_pipe[wp].readers <= 0) rev |= 0x8;                  /* POLLERR */
            else if (wp >= 0 && g_pipe[wp].count < LX_PIPE_CAP) rev |= ev & 4;
        }
    } else if (f->type == FD_EVENT) {
        if (g_evt[f->obj - 1].count) rev |= ev & 1;
        rev |= ev & 4;
    } else if (f->type == FD_TIMER) {
        tmr_update(f->obj - 1);
        if (g_tmr[f->obj - 1].count) rev |= ev & 1;
    } else if (f->type == FD_SIGNAL) {
        if (L->sigpending & g_sfd[f->obj - 1].mask) rev |= ev & 1;
    } else if (f->type == FD_INOTIFY) {
        lx_ino_t *o = ino_for_fd(f);
        if (o && o->qlen && o->qlen <= LX_INO_QUEUE) rev |= ev & 1;
    } else if (f->type == FD_EPOLL) {                                            /* readable: something in it is */
        if (depth < 3) {
            lx_epi_t *it = g_ep[f->obj - 1].items;
            for (int i = 0; i < g_ep[f->obj - 1].n && !(rev & 1); i++) {
                int r = fd_ready(L, it[i].fd, (uint16_t)(it[i].events & 0xFFFF), depth + 1) & (int)((it[i].events & 0xFFFF) | 0x18);
                if (it[i].events & (1u << 31)) r &= ~(int)it[i].fired;      /* EPOLLET: only what is new */
                if (r) rev |= ev & 1;
            }
        }
    } else rev = ev & 5;
    return rev;
}

static void ep_rearm(lx_proc_t *L, int fd, uint32_t dir)
{
    if (fd < 0 || fd >= LX_FDS) return;
    for (int p = 0; p < LX_FDS; p++) {
        if (L->fd[p].type != FD_EPOLL) continue;
        int e = L->fd[p].obj - 1;
        if (e < 0 || e >= LX_EP_MAX || !g_ep[e].used) continue;
        for (int i = 0; i < g_ep[e].n; i++) if (g_ep[e].items[i].fd == fd) g_ep[e].items[i].fired &= ~dir;
    }
}

/* ---- system calls ----------------------------------------------------------------------------- */
static int64_t unsupported(lx_proc_t *L, uint64_t nr)
{
    for (int i = 0; i < L->nwarned; i++) if (L->warned[i] == nr) return -ENOSYS;
    if (L->nwarned < 8) L->warned[L->nwarned++] = (uint32_t)nr;
    terminal_printf("[LINUX] %s: system call %u is not supported yet\n", L->exe, (unsigned)nr);
    return -ENOSYS;
}

static int64_t copy_out(uint64_t dst, const void *src, size_t n)
{
    if (!uok(dst, n, 1)) return -EFAULT;
    memcpy((void *)dst, src, n);
    return 0;
}

static int64_t lx_syscall(lx_proc_t *L, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);

/* Debugging aid: with /kryzen/linux/.trace present, every call a Linux
 * program makes is written to the kernel log (serial), like strace. */
static void lx_trace(lx_proc_t *L, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, int64_t r)
{
    const char *path = NULL;
    if ((nr == 2 || nr == 4 || nr == 6 || nr == 21 || nr == 89) && uok(a1, 1, 0)) path = (const char *)a1;
    if ((nr == 257 || nr == 262 || nr == 267 || nr == 269) && uok(a2, 1, 0)) path = (const char *)a2;
    if (path) terminal_printf("[LXT] %u/%u: %u(\"%.120s\", 0x%llx) = %lld\n", L->pid, kthread_current_pid(), (unsigned)nr, path,
                              (unsigned long long)(nr >= 257 ? a3 : a2), (long long)r);
    else terminal_printf("[LXT] %u/%u: %u(0x%llx, 0x%llx, 0x%llx, 0x%llx) = %lld (0x%llx)\n", L->pid, kthread_current_pid(), (unsigned)nr,
                         (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, (unsigned long long)a4,
                         (long long)r, (unsigned long long)r);
}

/* Wall-clock time for Linux programs, in 1/100 s: the timer, anchored to the
 * real-time clock. Whole RTC seconds plus the timer's fraction could step
 * back by up to a second, which tor reads as the clock jumping. Re-anchored
 * every minute, only if the two drift more than 2 s apart. */
static int64_t lx_now_cs(void)
{
    static int64_t base = 0;
    static uint64_t checked = 0;
    int64_t up = (int64_t)g_kstate.uptime_ticks;
    if (!checked || g_kstate.uptime_ticks - checked >= 6000) {
        checked = g_kstate.uptime_ticks ? g_kstate.uptime_ticks : 1;
        int64_t rtc = sys_utc_time() * 100 + 50;           /* the middle of the RTC's current second */
        if (!base || rtc - (base + up) > 200 || (base + up) - rtc > 200) base = rtc - up;
    }
    return base + up;
}

static int lx_timeval_to_ticks(const lx_timeval_t *tv, uint64_t *ticks)
{
    if (!tv || tv->sec < 0 || tv->usec < 0 || tv->usec >= 1000000) return -1;
    uint64_t sec = (uint64_t)tv->sec;
    if (sec > (UINT64_MAX - 100) / 100) return -1;
    uint64_t t = sec * 100 + ((uint64_t)tv->usec + 9999) / 10000;
    if (!t && (tv->sec || tv->usec)) t = 1;   /* never fire a nonzero timer early */
    *ticks = t;
    return 0;
}

static lx_timeval_t lx_ticks_to_timeval(uint64_t ticks)
{
    lx_timeval_t tv;
    tv.sec = (int64_t)(ticks / 100);
    tv.usec = (int64_t)(ticks % 100) * 10000;
    return tv;
}

/* ---- signals ---------------------------------------------------------------------
 * Delivered as Linux does, when a system call returns to the program: an
 * rt_sigframe (return address = the handler's restorer, ucontext with every
 * register and the FPU state, siginfo) goes on the user stack, the saved
 * registers the system call stub returns with are pointed at the handler,
 * and rt_sigreturn puts everything back. A call that was waiting returns
 * EINTR, or runs again when the handler was installed with SA_RESTART. */
#define SIG_BIT(s) (1ULL << ((s) - 1))
#define SA_SIGINFO_ 0x4
#define SA_ONSTACK_ 0x08000000
#define SA_RESTART_ 0x10000000
#define SA_NODEFER_ 0x40000000
#define SA_RESETHAND_ 0x80000000
#define LX_UNBLOCKABLE (SIG_BIT(9) | SIG_BIT(19))

/* Default action of a signal nobody handles: 0 ignore, 1 end the program. */
static int sig_default_kills(int sig)
{
    return !(sig == 17 || sig == 18 || sig == 23 || sig == 28 || sig == 19 || sig == 20 || sig == 21 || sig == 22 || sig >= 32);
}

/* Something for this program to act on now (and not blocked). */
static int lx_signal_pending(lx_proc_t *L)
{
    if (L->alarm_at && g_kstate.uptime_ticks >= L->alarm_at) {
        uint64_t now = g_kstate.uptime_ticks;
        L->alarm_at = L->alarm_interval
                    ? (L->alarm_interval > UINT64_MAX - now ? UINT64_MAX : now + L->alarm_interval)
                    : 0;
        L->sigpending |= SIG_BIT(14);
    }
    return (L->sigpending & ~(L->sigblocked & ~LX_UNBLOCKABLE)) != 0;
}

/* Sends sig to program T (from another program, the kernel, or itself).
 * Handled: pending. Ignored: dropped. Otherwise the default action. */
static void lx_send_signal(lx_proc_t *T, int sig)
{
    if (sig <= 0 || sig > 64 || !T->pid) return;
    uint64_t h = T->sigact[sig].handler;
    if (sig != 9 && sig != 19 && h == 1) return;                    /* SIG_IGN */
    if (sig != 9 && sig != 19 && (h > 1 || (T->sigblocked & SIG_BIT(sig)))) {
        /* a handler runs at its next system call return; a blocked signal
         * waits until it is unblocked, or is read from a signalfd */
        T->sigpending |= SIG_BIT(sig);
        proc_wake_early(T->pid);
        return;
    }
    if (!sig_default_kills(sig)) return;
    if (T == lx_cur()) lx_group_exit(T, 128 + sig);
    proc_kill_code(T->pid, 128 + sig);
}

/* Puts an rt_sigframe for sig on the program's stack. gr: the interrupted
 * registers in sigcontext order (r8 r9 r10 r11 r12 r13 r14 r15 rdi rsi rbp
 * rbx rdx rax rcx rsp rip eflags), fx: its FPU state (fxsave). Blocks what
 * the handler asked for. Returns the new stack pointer (the handler's
 * arguments in *info / *uc), or 0 when the stack has no room. */
static uint64_t lx_push_sigframe(lx_proc_t *L, int sig, const uint64_t gr[18], const void *fx,
                                 int code, uint64_t addr, uint64_t err, uint64_t trapno, uint64_t *info_out, uint64_t *uc_out)
{
    uint64_t fl = L->sigact[sig].flags, ursp = gr[15];
    uint64_t sp = ursp - 128;                                       /* below the red zone */
    lx_alt_t alt = lx_alt(L);
    if ((fl & SA_ONSTACK_) && !*alt.off && *alt.size && !(ursp >= *alt.sp && ursp < *alt.sp + *alt.size))
        sp = *alt.sp + *alt.size;
    sp = (sp - 512) & ~63ULL;                                       /* fxsave image, 64-aligned */
    uint64_t fpstate = sp;
    sp -= 128;                                                      /* siginfo */
    uint64_t info = sp;
    sp -= 8 + 8 + 24 + 256 + 8;                                     /* ucontext: flags, link, stack, mcontext, sigmask */
    sp &= ~15ULL;
    uint64_t uc = sp;
    sp -= 8;                                                        /* return address: the restorer */
    if (!uok(sp, (fpstate + 512) - sp, 1)) return 0;
    memset((void *)sp, 0, (size_t)((fpstate + 512) - sp));
    *(uint64_t *)sp = L->sigact[sig].restorer;
    memcpy((void *)fpstate, fx, 512);
    int *si = (int *)info;
    si[0] = sig; si[1] = 0; si[2] = code;
    if (code > 0) *(uint64_t *)(info + 16) = addr;                  /* a fault: si_addr */
    else { si[4] = (int)L->pid; si[5] = (int)L->uid; }              /* sent: si_pid, si_uid */
    uint64_t *u = (uint64_t *)uc;
    u[2] = *alt.sp; ((int *)&u[3])[0] = (*alt.off || !*alt.size) ? 2 : 0; u[4] = *alt.size;
    uint64_t *mc = &u[5];
    for (int r = 0; r < 18; r++) mc[r] = gr[r];
    ((uint16_t *)&mc[18])[0] = 0x2B;                                /* cs */
    mc[19] = err; mc[20] = trapno; mc[21] = L->sigblocked; mc[22] = code > 0 ? addr : 0;
    mc[23] = fpstate;
    u[5 + 32] = L->sigblocked;                                      /* uc_sigmask */
    L->sigblocked |= L->sigact[sig].mask | ((fl & SA_NODEFER_) ? 0 : SIG_BIT(sig));
    L->sigblocked &= ~LX_UNBLOCKABLE;
    if (fl & SA_RESETHAND_) L->sigact[sig].handler = 0;
    *info_out = info;
    *uc_out = uc;
    return sp;
}

/* Runs the first deliverable signal's handler on return from this call.
 * r is the call's result; returns what the program sees in rax now. */
static int64_t lx_deliver(lx_proc_t *L, uint64_t nr, int64_t r)
{
    if (!lx_signal_pending(L)) return r;
    uint64_t ready = L->sigpending & ~(L->sigblocked & ~LX_UNBLOCKABLE);
    int sig = __builtin_ctzll(ready) + 1;
    L->sigpending &= ~SIG_BIT(sig);
    uint64_t h = L->sigact[sig].handler, fl = L->sigact[sig].flags;
    if (h == 1) return r;                                           /* ignored meanwhile */
    if (h == 0) {                                                   /* default action */
        if (sig_default_kills(sig)) lx_group_exit(L, 128 + sig);
        return r;
    }
    /* the registers the system call stub will return with */
    uint64_t *k = (uint64_t *)syscall_kernel_rsp;
    uint64_t urip = k[-2], ursp = k[-1], urfl = k[-3];
    int restart = r == -EINTR && (fl & SA_RESTART_);
    uint64_t gr[18] = { k[-8], k[-9], k[-7], urfl, k[-12], k[-13], k[-14], k[-15], k[-4], k[-5], k[-11], k[-10], k[-6],
                        restart ? nr : (uint64_t)r,                 /* rax as the program continues */
                        urip, ursp, restart ? urip - 2 : urip,      /* restart: back onto the syscall instruction */
                        urfl };
    uint64_t info, uc;
    uint64_t sp = lx_push_sigframe(L, sig, gr, (const void *)(syscall_kernel_rsp - 640), 0, 0, 0, 0, &info, &uc);
    if (!sp) { lx_group_exit(L, 128 + 11); return r; }             /* no room: SIGSEGV */
    /* into the handler: rdi = sig, rsi = &info, rdx = &uc */
    k[-1] = sp;
    k[-2] = h;
    k[-4] = (uint64_t)sig; k[-5] = info; k[-6] = uc;
    return 0;                                                       /* rax in the handler */
}

/* rt_sigreturn: back to where the signal came, with every register as it
 * was (left through iretq: rcx and r11 too, which a fault may have held). */
extern uint64_t syscall_iret_rcx, syscall_iret_r11;
extern uint8_t syscall_iret_flag;
static int64_t lx_sigreturn(lx_proc_t *L)
{
    uint64_t *k = (uint64_t *)syscall_kernel_rsp;
    uint64_t uc = k[-1];                                            /* the restorer's ret popped the return address */
    if (!uok(uc, 8 * 5 + 256 + 8, 0)) { lx_group_exit(L, 128 + 11); return 0; }
    uint64_t *u = (uint64_t *)uc, *mc = &u[5];
    k[-8] = mc[0]; k[-9] = mc[1]; k[-7] = mc[2];
    k[-12] = mc[4]; k[-13] = mc[5]; k[-14] = mc[6]; k[-15] = mc[7];
    k[-4] = mc[8]; k[-5] = mc[9]; k[-11] = mc[10]; k[-10] = mc[11]; k[-6] = mc[12];
    k[-1] = mc[15];
    k[-2] = mc[16];
    k[-3] = (mc[17] & 0xCD5) | 0x202;                               /* user flags only, interrupts on */
    syscall_iret_rcx = mc[14];
    syscall_iret_r11 = mc[3];
    syscall_iret_flag = 1;
    if (mc[23] && uok(mc[23], 512, 0)) memcpy((void *)(syscall_kernel_rsp - 640), (const void *)mc[23], 512);
    L->sigblocked = u[5 + 32] & ~LX_UNBLOCKABLE;
    return (int64_t)mc[13];
}

/* A CPU exception in a Linux program (frame: r15 r14 r13 r12 r11 r10 r9 r8
 * rdi rsi rbp rdx rcx rbx rax vec err rip cs rfl rsp ss), or a timer tick
 * that interrupted one (vector 32) while a signal waits for it. When the
 * program has a handler, the frame is pointed at it and 1 is returned; 0:
 * no handler (the fault ends the program, as before). */
int linux_interrupt_signal(uint64_t vector, uint64_t error_code, uint64_t cr2, uint64_t *frame, const void *fx)
{
    lx_proc_t *L = lx_cur();
    if (!L || !frame || (frame[18] & 3) != 3) return 0;
    int sig, code = 0;
    uint64_t addr = 0;
    if (vector >= 32) {                                             /* a tick: a pending signal for a busy program */
        if (L->lock_owner || !lx_signal_pending(L)) return 0;
        uint64_t ready = L->sigpending & ~(L->sigblocked & ~LX_UNBLOCKABLE);
        sig = __builtin_ctzll(ready) + 1;
        if (L->sigact[sig].handler <= 1) return 0;                  /* defaults wait for the next system call */
        L->sigpending &= ~SIG_BIT(sig);
    } else {
        switch (vector) {
        case 0: case 16: case 19: sig = 8; code = 1; addr = frame[17]; break;          /* SIGFPE, FPE_INTDIV */
        case 6: sig = 4; code = 2; addr = frame[17]; break;                            /* SIGILL, ILL_ILLOPN */
        case 1: case 3: sig = 5; code = 1; addr = frame[17]; break;                    /* SIGTRAP */
        case 13: sig = 11; code = 0x80; break;                                         /* SIGSEGV, SI_KERNEL (GP) */
        case 14: sig = 11; code = (error_code & 1) ? 2 : 1; addr = cr2; break;         /* SEGV_ACCERR / SEGV_MAPERR */
        case 17: sig = 7; code = 1; addr = cr2; break;                                 /* SIGBUS, alignment */
        default: return 0;
        }
        if (L->sigact[sig].handler <= 1 || (L->sigblocked & SIG_BIT(sig))) return 0;  /* nobody handles it: the program ends */
    }
    uint64_t gr[18] = { frame[7], frame[6], frame[5], frame[4], frame[3], frame[2], frame[1], frame[0],
                        frame[8], frame[9], frame[10], frame[13], frame[11], frame[14], frame[12],
                        frame[20], frame[17], frame[19] };
    uint64_t info, uc;
    uint64_t sp = lx_push_sigframe(L, sig, gr, fx, code, addr, error_code, vector, &info, &uc);
    if (!sp) return 0;
    frame[17] = L->sigact[sig].handler;                             /* rip */
    frame[20] = sp;                                                 /* rsp */
    frame[8] = (uint64_t)sig; frame[9] = info; frame[11] = uc;      /* rdi, rsi, rdx */
    frame[14] = 0;                                                  /* rax */
    return 1;
}

int64_t linux_syscall(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    lx_proc_t *L = lx_cur();
    if (!L) {
        lx_thread_t *t = lx_thread_of(kthread_current_pid());
        if (t) { t->tid = 0; proc_set_shared_vm(1); kthread_exit(137); }   /* its program is gone */
        return -ENOSYS;
    }
    linux_memory_check();                                   /* nothing is locked yet: caches may go if memory is short */
    lx_lock(L);
    int64_t r = nr == 15 ? lx_sigreturn(L) : lx_syscall(L, nr, a1, a2, a3, a4, a5, a6);
    if (L->trace) lx_trace(L, nr, a1, a2, a3, a4, r);
    if (r == -EAGAIN) {
        if (nr == 0 || nr == 17 || nr == 19 || nr == 295 || nr == 43 || nr == 288 || nr == 45 || nr == 47 || nr == 299) ep_rearm(L, (int)a1, 1);
        else if (nr == 1 || nr == 18 || nr == 20 || nr == 296 || nr == 44 || nr == 46 || nr == 307) ep_rearm(L, (int)a1, 4);
    }
    if (r == -32 && (nr == 1 || nr == 20 || nr == 44 || nr == 46 || nr == 18 || nr == 296)) lx_send_signal(L, 13);   /* EPIPE: SIGPIPE too */
    if (nr != 15) r = lx_deliver(L, nr, r);
    lx_unlock(L);
    return r;
}

/* The kernel is about to free the address space of process `pid`: if it
 * was a program's first thread, its other threads end first. */
void linux_group_ending(uint32_t pid)
{
    uint32_t parent = proc_parent(pid);                     /* SIGCHLD: the parent is told its child is gone */
    if (parent)
        for (int i = 0; i < LX_MAX; i++)
            if (g_lx[i].pid == parent) { lx_send_signal(&g_lx[i], 17); break; }

    for (int i = 0; i < LX_THREADS; i++) {
        if (!g_lxt[i].tid || g_lxt[i].leader != pid || g_lxt[i].tid == kthread_current_pid()) continue;
        uint32_t tid = g_lxt[i].tid;
        g_lxt[i].tid = 0;
        proc_kill(tid);
    }
    for (int i = 0; i < LX_MAX; i++)
        if (g_lx[i].pid == pid) {
            g_lx[i].nthreads = 0; g_lx[i].lock_owner = 0;
            fmm_unmapped(g_lx[i].space, 0, 0, 0);           /* interrupts are off here: no disk writes */
            lx_drop_fds_dead(&g_lx[i]);                     /* (a normal exit closed them already) */
        }
}

static int64_t lx_syscall(lx_proc_t *L, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    char lp[256], jp[256], jp2[256];
    lx_stat_t st;
    switch (nr) {
    case 0: case 17: {                                      /* read, pread64 */
        if (!uok(a2, a3, 1)) return -EFAULT;
        return fd_read(L, (int)a1, (void *)a2, (size_t)a3, nr == 17 ? (int64_t)a4 : -1);
    }
    case 1: case 18: {                                      /* write, pwrite64 */
        if (!uok(a2, a3, 0)) return -EFAULT;
        return fd_write(L, (int)a1, (const void *)a2, (size_t)a3, nr == 18 ? (int64_t)a4 : -1);
    }
    case 19: case 20: case 295: case 296: case 327: case 328: {
        /* readv, writev; preadv, pwritev; preadv2, pwritev2 (the offset is
         * split in two arguments; -1 means the descriptor's own position) */
        int rd = nr == 19 || nr == 295 || nr == 327;
        int64_t at = -1;
        if (nr != 19 && nr != 20) {
            int64_t off = (int64_t)(a4 | (a5 << 32));
            if (off >= 0) at = off;
        }
        if (!uok(a2, a3 * 16, 0)) return -EFAULT;
        int64_t total = 0;
        for (uint64_t i = 0; i < a3; i++) {
            uint64_t base = ((uint64_t *)a2)[i * 2], len = ((uint64_t *)a2)[i * 2 + 1];
            if (!len) continue;
            if (!uok(base, len, rd)) return -EFAULT;
            int64_t r = rd ? fd_read(L, (int)a1, (void *)base, len, at < 0 ? -1 : at + total)
                           : fd_write(L, (int)a1, (const void *)base, len, at < 0 ? -1 : at + total);
            if (r < 0) return total ? total : r;
            total += r;
            if ((uint64_t)r < len) break;
        }
        return total;
    }
    case 2: return lx_open(L, -100, a1, (int)a2, (uint32_t)a3);         /* open */
    case 257: return lx_open(L, (int)a1, a2, (int)a3, (uint32_t)a4);    /* openat */
    case 85: return lx_open(L, -100, a1, 0x241, (uint32_t)a2);          /* creat */
    case 3:                                                 /* close */
        if (a1 >= LX_FDS || L->fd[a1].type == FD_FREE) return -EBADF;
        fd_close(L, (int)a1);
        return 0;
    case 4: case 6: {                                       /* stat, lstat */
        if (ustr(lp, sizeof(lp), a1)) return -EFAULT;
        if (!lp[0]) return -ENOENT;                         /* "" is no file (not the current folder) */
        const char *t;
        if (nr == 6 && (t = lx_is_link(L, -100, lp, jp2))) stat_link(jp2, t, &st);
        else { int sp = lx_path(L, -100, lp, jp); int64_t r = stat_path(L, jp, sp, &st); if (r) return r; }
        return copy_out(a2, &st, sizeof(st));
    }
    case 5:                                                 /* fstat */
        { int64_t r = stat_fd(L, (int)a1, &st); if (r) return r; }
        return copy_out(a2, &st, sizeof(st));
    case 262: {                                             /* newfstatat */
        if (ustr(lp, sizeof(lp), a2)) return -EFAULT;
        int64_t r;
        const char *t;
        if (!lp[0] && !(a4 & 0x1000)) return -ENOENT;
        if (!lp[0] && (a4 & 0x1000)) r = (int)a1 == -100 ? stat_path(L, L->cwd, 0, &st) : stat_fd(L, (int)a1, &st);
        else if ((a4 & 0x100) && (t = lx_is_link(L, (int)a1, lp, jp2))) { stat_link(jp2, t, &st); r = 0; }
        else { int sp = lx_path(L, (int)a1, lp, jp); r = stat_path(L, jp, sp, &st); }
        if (r) return r;
        return copy_out(a3, &st, sizeof(st));
    }
    case 8: {                                               /* lseek */
        if (a1 >= LX_FDS) return -EBADF;
        lx_fd_t *f = &L->fd[a1];
        if (f->type == FD_FILE) { int64_t r = vfs_lseek(f->vfd, (int64_t)a2, (int)a3); return r < 0 ? -EINVAL : r; }
        if (f->type == FD_FATFILE) {
            int64_t base = a3 == 1 ? (int64_t)f->off : a3 == 2 ? vfs_size(f->path) : 0;
            if (base + (int64_t)a2 < 0) return -EINVAL;
            f->off = (uint64_t)(base + (int64_t)a2);
            return (int64_t)f->off;
        }
        if (f->type == FD_SHM) {
            int64_t base = a3 == 1 ? (int64_t)f->off : a3 == 2 ? (int64_t)g_shm[f->shm - 1].size : 0;
            if (base + (int64_t)a2 < 0) return -EINVAL;
            f->off = (uint64_t)(base + (int64_t)a2);
            return (int64_t)f->off;
        }
        if (f->type == FD_DIR) { if (a2 == 0 && a3 == 0) { f->dirpos = 0; return 0; } return -EINVAL; }
        return f->type == FD_FREE ? -EBADF : -ESPIPE;
    }
    case 9: return lx_mmap(L, a1, a2, (int)a3, (int)a4, (int)a5, (int64_t)a6);
    case 10:                                                /* mprotect */
        if (a1 & 0xFFF) return -EINVAL;
        vm_region_protect(L->space, a1, (uint32_t)((a2 + 0xFFF) >> 12), prot_flags((int)a3));
        return 0;
    case 284: case 290: {                                   /* eventfd(initval), eventfd2(initval, flags) */
        int fl = nr == 290 ? (int)a2 : 0;
        int fd = fd_alloc(L, 0);
        if (fd < 0) return fd;
        int s = obj_new_evt();
        if (s < 0) return -ENFILE;
        g_evt[s].count = (uint32_t)a1;
        g_evt[s].sem = fl & 1;                              /* EFD_SEMAPHORE */
        lx_fd_t *f = &L->fd[fd];
        memset(f, 0, sizeof(*f));
        f->type = FD_EVENT;
        f->obj = s + 1;
        f->flags = (fl & 0x800) | 2;
        f->cloexec = (fl & 0x80000) != 0;
        return fd;
    }
    case 213: case 291: {                                   /* epoll_create(size), epoll_create1(flags) */
        int fd = fd_alloc(L, 0);
        if (fd < 0) return fd;
        int s = obj_new_ep();
        if (s < 0) return -ENOMEM;
        lx_fd_t *f = &L->fd[fd];
        memset(f, 0, sizeof(*f));
        f->type = FD_EPOLL;
        f->obj = s + 1;
        f->flags = 2;
        f->cloexec = nr == 291 && (a1 & 0x80000);
        return fd;
    }
    case 233: {                                             /* epoll_ctl(epfd, op, fd, *event) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_EPOLL) return -EBADF;
        if (a3 >= LX_FDS || L->fd[a3].type == FD_FREE) return -EBADF;
        if (a3 == a1) return -EINVAL;
        {                                                   /* files, folders and /dev/null cannot be waited on: EPERM, as */
            int t = L->fd[a3].type;                         /* on Linux, so Go and libuv read them the ordinary way */
            if (a2 != 2 && (t == FD_FILE || t == FD_FATFILE || t == FD_DIR || t == FD_NULL || t == FD_ZERO || t == FD_SHM)) return -EPERM;
        }
        int e = L->fd[a1].obj - 1;
        lx_epi_t *it = g_ep[e].items;
        int at = -1;
        for (int i = 0; i < g_ep[e].n; i++) if (it[i].fd == (int)a3) at = i;
        uint32_t events = 0; uint64_t data = 0;
        if (a2 != 2) {                                      /* ADD / MOD carry an event */
            if (!uok(a4, 12, 0)) return -EFAULT;
            memcpy(&events, (void *)a4, 4);
            memcpy(&data, (uint8_t *)a4 + 4, 8);
        }
        if (a2 == 1) {                                      /* EPOLL_CTL_ADD */
            if (at >= 0) return -EEXIST;
            if (g_ep[e].n >= LX_EP_FDS) return -ENOSPC_;
            it[g_ep[e].n++] = (lx_epi_t){ (int)a3, events, data, 0 };
            return 0;
        }
        if (at < 0) return -ENOENT;
        if (a2 == 2) { it[at] = it[--g_ep[e].n]; return 0; }      /* EPOLL_CTL_DEL */
        if (a2 == 3) { it[at].events = events; it[at].data = data; it[at].fired = 0; return 0; }   /* MOD: reported afresh */
        return -EINVAL;
    }
    case 232: case 281: case 441: {                         /* epoll_wait, epoll_pwait, epoll_pwait2 */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_EPOLL) return -EBADF;
        if ((int64_t)a3 <= 0 || !uok(a2, a3 * 12, 1)) return -EINVAL;
        int64_t ms;
        if (nr == 441) ms = a4 && uok(a4, 16, 0) ? ((int64_t *)a4)[0] * 1000 + ((int64_t *)a4)[1] / 1000000 : -1;
        else ms = (int64_t)(int32_t)a4;
        uint64_t start = g_kstate.uptime_ticks;
        int e = L->fd[a1].obj - 1;
        for (;;) {
            int got = 0;
            lx_epi_t *it = g_ep[e].items;
            for (int i = 0; i < g_ep[e].n && got < (int)a3; i++) {
                if (it[i].fd < 0 || it[i].fd >= LX_FDS || L->fd[it[i].fd].type == FD_FREE) {   /* closed: it leaves the set */
                    it[i] = it[--g_ep[e].n];
                    i--;
                    continue;
                }
                uint32_t want = it[i].events & 0xFFFF;
                if (!want && !(it[i].events & 0x18)) continue;               /* EPOLLONESHOT already fired */
                int r = fd_ready(L, it[i].fd, (uint16_t)want, 0) & (int)(want | 0x18);
                if (it[i].events & (1u << 31)) {            /* EPOLLET: only what became ready since it was last reported */
                    int fresh = r & ~(int)it[i].fired;
                    it[i].fired = (uint32_t)r;
                    r = fresh;
                }
                if (!r) continue;
                uint8_t *out = (uint8_t *)a2 + (uint64_t)got * 12;
                uint32_t rv = (uint32_t)r;
                memcpy(out, &rv, 4);
                memcpy(out + 4, &it[i].data, 8);
                if (it[i].events & (1u << 30)) it[i].events &= ~0xFFFFu;   /* EPOLLONESHOT */
                got++;
            }
            if (got || ms == 0) return got;
            if (ms > 0 && (int64_t)(g_kstate.uptime_ticks - start) * 10 >= ms) return 0;
            if (lx_signal_pending(L)) return -EINTR;
            lx_sleep(1);
            if (L->fd[a1].type != FD_EPOLL) return -EBADF;
        }
    }
    case 283: {                                             /* timerfd_create(clockid, flags) */
        int fd = fd_alloc(L, 0);
        if (fd < 0) return fd;
        int s = obj_new_tmr((int)a1);
        if (s < 0) return -ENFILE;
        lx_fd_t *f = &L->fd[fd];
        memset(f, 0, sizeof(*f));
        f->type = FD_TIMER;
        f->obj = s + 1;
        f->flags = (int)(a2 & 0x800) | 2;                   /* TFD_NONBLOCK */
        f->cloexec = (a2 & 0x80000) != 0;
        return fd;
    }
    case 286: case 287: {                                   /* timerfd_settime(fd, flags, new, old), timerfd_gettime(fd, cur) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_TIMER) return -EBADF;
        int t = L->fd[a1].obj - 1;
        uint64_t uold = nr == 286 ? a4 : a2;
        tmr_update(t);
        if (uold) {                                         /* struct itimerspec: the interval, then the time left */
            if (!uok(uold, 32, 1)) return -EFAULT;
            uint64_t now = g_kstate.uptime_ticks;
            uint64_t left = g_tmr[t].due > now ? g_tmr[t].due - now : 0;
            int64_t *o = (int64_t *)uold;
            o[0] = (int64_t)(g_tmr[t].interval / 100);
            o[1] = (int64_t)(g_tmr[t].interval % 100) * 10000000;
            o[2] = (int64_t)(left / 100);
            o[3] = (int64_t)(left % 100) * 10000000;
        }
        if (nr == 287) return 0;
        if (!a3 || !uok(a3, 32, 0)) return -EFAULT;
        const int64_t *in = (const int64_t *)a3;
        uint64_t fl = lx_cli();
        g_tmr[t].interval = (uint64_t)(in[0] * 100 + in[1] / 10000000);
        g_tmr[t].count = 0;
        if (!in[2] && !in[3]) g_tmr[t].due = 0;             /* both zero: switched off */
        else if (a2 & 1) {                                  /* TFD_TIMER_ABSTIME */
            int64_t want = in[2] * 100 + in[3] / 10000000;
            if (g_tmr[t].clock == 0) want -= lx_now_cs() - (int64_t)g_kstate.uptime_ticks;   /* wall clock -> ticks */
            g_tmr[t].due = want > (int64_t)g_kstate.uptime_ticks ? (uint64_t)want : g_kstate.uptime_ticks;
        } else {
            uint64_t d = (uint64_t)(in[2] * 100 + in[3] / 10000000);
            g_tmr[t].due = g_kstate.uptime_ticks + (d ? d : 1);
        }
        lx_sti(fl);
        return 0;
    }
    case 282: case 289: {                                   /* signalfd(fd, mask, size), signalfd4(fd, mask, size, flags) */
        if (!uok(a2, 8, 0)) return -EFAULT;
        uint64_t mask = *(const uint64_t *)a2;
        int32_t old = (int32_t)a1;                          /* an int: -1 arrives zero-extended */
        if (old >= 0) {                                     /* change the signals an existing one reports */
            if (old >= LX_FDS || L->fd[old].type != FD_SIGNAL) return -EBADF;
            g_sfd[L->fd[old].obj - 1].mask = mask;
            return old;
        }
        int fd = fd_alloc(L, 0);
        if (fd < 0) return fd;
        int s = obj_new_sfd(mask);
        if (s < 0) return -ENFILE;
        lx_fd_t *f = &L->fd[fd];
        memset(f, 0, sizeof(*f));
        f->type = FD_SIGNAL;
        f->obj = s + 1;
        f->flags = (int)(nr == 289 ? (a4 & 0x800) : 0);
        f->cloexec = nr == 289 && (a4 & 0x80000) != 0;
        return fd;
    }
    case 253: case 294: {                                   /* inotify_init, inotify_init1(flags) */
        int fd = fd_alloc(L, 0);
        if (fd < 0) return fd;
        int s = obj_new_ino();
        if (s < 0) return -ENFILE;
        lx_fd_t *f = &L->fd[fd];
        memset(f, 0, sizeof(*f));
        f->type = FD_INOTIFY;
        f->obj = s + 1;
        f->flags = (int)(nr == 294 ? (a1 & 0x800) : 0);
        f->cloexec = nr == 294 && (a1 & 0x80000) != 0;
        return fd;
    }
    case 254: {                                             /* inotify_add_watch(fd, path, mask) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_INOTIFY) return -EBADF;
        lx_ino_t *o = ino_for_fd(&L->fd[a1]);
        if (!o) return -EBADF;
        if (ustr(lp, sizeof(lp), a2)) return -EFAULT;
        lx_path(L, -100, lp, jp);
        if (!vfs_exists(jp) && !vfs_is_dir(jp)) return -ENOENT;
        for (int i = 0; i < o->nw; i++)
            if (o->w[i].wd && !strcmp(o->w[i].path, jp)) {  /* already watched: add to what it reports */
                o->w[i].mask = (a3 & 0x20000000) ? (o->w[i].mask | (uint32_t)a3) : (uint32_t)a3;   /* IN_MASK_ADD */
                return o->w[i].wd;
            }
        int at = -1;
        for (int i = 0; i < o->nw && at < 0; i++) if (!o->w[i].wd) at = i;
        if (at < 0 && o->nw < LX_INO_WATCHES) at = o->nw++;
        if (at < 0) return -ENOSPC_;
        o->w[at].wd = ++o->next_wd;
        o->w[at].mask = (uint32_t)a3;
        snprintf(o->w[at].path, sizeof(o->w[at].path), "%s", jp);
        g_ino_any = 1;
        return o->w[at].wd;
    }
    case 255: {                                             /* inotify_rm_watch(fd, wd) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_INOTIFY) return -EBADF;
        lx_ino_t *o = ino_for_fd(&L->fd[a1]);
        if (!o) return -EBADF;
        for (int i = 0; i < o->nw; i++)
            if (o->w[i].wd == (int)a2) { o->w[i].wd = 0; o->w[i].path[0] = 0; return 0; }
        return -EINVAL;
    }
    case 23: case 270: {                                    /* select, pselect6 */
        /* The same readiness as poll, asked for with bitmaps instead of a
         * list: one bit per descriptor in up to three sets. */
        if ((int64_t)a1 < 0 || a1 > LX_FDS) return -EINVAL;
        uint64_t n = a1;
        size_t words = (size_t)((n + 63) / 64);
        if (a2 && !uok(a2, words * 8, 1)) return -EFAULT;
        if (a3 && !uok(a3, words * 8, 1)) return -EFAULT;
        if (a4 && !uok(a4, words * 8, 1)) return -EFAULT;
        int64_t ms = -1;
        if (a5) {
            if (!uok(a5, 16, 0)) return -EFAULT;
            const int64_t *t = (const int64_t *)a5;
            ms = nr == 23 ? t[0] * 1000 + t[1] / 1000 : t[0] * 1000 + t[1] / 1000000;
            if (ms < 0) ms = 0;
        }
        uint64_t start = g_kstate.uptime_ticks;
        for (;;) {
            uint64_t rb[LX_FDS / 64], wb[LX_FDS / 64], eb[LX_FDS / 64];
            memset(rb, 0, words * 8); memset(wb, 0, words * 8); memset(eb, 0, words * 8);
            int64_t ready = 0;
            for (uint64_t i = 0; i < n; i++) {
                int want = 0;
                if (a2 && ((((const uint64_t *)a2)[i / 64] >> (i % 64)) & 1)) want |= 1;
                if (a3 && ((((const uint64_t *)a3)[i / 64] >> (i % 64)) & 1)) want |= 4;
                if (a4 && ((((const uint64_t *)a4)[i / 64] >> (i % 64)) & 1)) want |= 2;
                if (!want) continue;
                int rev = fd_ready(L, (int)i, (uint16_t)want, 0);
                if ((want & 1) && (rev & (1 | 0x10 | 0x20))) { rb[i / 64] |= 1ULL << (i % 64); ready++; }
                if ((want & 4) && (rev & (4 | 8 | 0x20))) { wb[i / 64] |= 1ULL << (i % 64); ready++; }
                if ((want & 2) && (rev & 8)) { eb[i / 64] |= 1ULL << (i % 64); ready++; }
            }
            if (ready || ms == 0 || (ms > 0 && (int64_t)(g_kstate.uptime_ticks - start) * 10 >= ms)) {
                if (a2) memcpy((void *)a2, rb, words * 8);
                if (a3) memcpy((void *)a3, wb, words * 8);
                if (a4) memcpy((void *)a4, eb, words * 8);
                return ready;
            }
            if (lx_signal_pending(L)) return -EINTR;
            lx_sleep(1);
        }
    }
    case 40: case 326: {
        /* sendfile(out, in, *offset, count) and copy_file_range(in, *off_in,
         * out, *off_out, len, flags): bytes from one descriptor to another
         * without the program seeing them. */
        int out_fd = nr == 40 ? (int)a1 : (int)a3, in_fd = nr == 40 ? (int)a2 : (int)a1;
        uint64_t uoff_in = nr == 40 ? a3 : a2, uoff_out = nr == 40 ? 0 : a4;
        uint64_t count = nr == 40 ? a4 : a5;
        if (out_fd < 0 || out_fd >= LX_FDS || in_fd < 0 || in_fd >= LX_FDS) return -EBADF;
        if (L->fd[out_fd].type == FD_FREE || L->fd[in_fd].type == FD_FREE) return -EBADF;
        int64_t in_at = -1, out_at = -1;
        if (uoff_in) { if (!uok(uoff_in, 8, 1)) return -EFAULT; in_at = *(int64_t *)uoff_in; }
        if (uoff_out) { if (!uok(uoff_out, 8, 1)) return -EFAULT; out_at = *(int64_t *)uoff_out; }
        uint8_t *buf = (uint8_t *)kmalloc_large(65536);
        if (!buf) return -ENOMEM;
        uint64_t done = 0;
        int64_t err = 0;
        while (done < count) {
            size_t k = count - done < 65536 ? (size_t)(count - done) : 65536;
            int64_t r = fd_read(L, in_fd, buf, k, in_at < 0 ? -1 : in_at + (int64_t)done);
            if (r <= 0) { if (r < 0 && !done) err = r; break; }
            int64_t w = fd_write(L, out_fd, buf, (size_t)r, out_at < 0 ? -1 : out_at + (int64_t)done);
            if (w <= 0) { if (w < 0 && !done) err = w; break; }
            done += (uint64_t)w;
            if (w < r) break;
        }
        kfree_large(buf, 65536);
        if (err) return err;
        if (uoff_in) *(int64_t *)uoff_in = in_at + (int64_t)done;
        if (uoff_out) *(int64_t *)uoff_out = out_at + (int64_t)done;
        return (int64_t)done;
    }
    case 98: {                                              /* getrusage(who, *usage) */
        if (!uok(a2, 144, 1)) return -EFAULT;
        memset((void *)a2, 0, 144);
        int64_t cs = (int64_t)g_kstate.uptime_ticks;        /* no per-process accounting yet: time since boot */
        int64_t *u = (int64_t *)a2;
        u[0] = cs / 100;
        u[1] = (cs % 100) * 10000;
        return 0;
    }
    case 309: {                                             /* getcpu(*cpu, *node, tcache) */
        uint32_t zero = 0;
        if (a1 && copy_out(a1, &zero, 4)) return -EFAULT;
        if (a2 && copy_out(a2, &zero, 4)) return -EFAULT;
        return 0;
    }
    case 129: case 297: {                                   /* rt_sigqueueinfo(pid, sig, *info), rt_tgsigqueueinfo(tgid, tid, sig, *info) */
        int32_t target = (int32_t)(nr == 129 ? a1 : a2);
        int sig = (int)(nr == 129 ? a2 : a3);
        if (sig < 0 || sig > 64) return -EINVAL;
        for (int i = 0; i < LX_MAX; i++)
            if (g_lx[i].pid && (int32_t)g_lx[i].pid == target) { if (sig) lx_send_signal(&g_lx[i], sig); return 0; }
        lx_thread_t *th = lx_thread_of((uint32_t)target);
        if (th) { if (sig) lx_send_signal(&g_lx[th->group], sig); return 0; }
        return -ESRCH_;
    }
    case 310: case 311: {                                   /* process_vm_readv / process_vm_writev */
        /* Only inside the program itself (what a crash reporter reads of its
         * own memory); another program's memory is not reachable from here. */
        uint32_t target = (uint32_t)a1;
        if (target != L->pid && !lx_thread_of(target)) return -ESRCH_;
        if (lx_thread_of(target) && lx_thread_of(target)->group != (int)(L - g_lx)) return -EPERM;
        if (!uok(a2, a3 * 16, 0) || !uok(a4, a5 * 16, 0)) return -EFAULT;
        int rd = nr == 310;
        uint64_t total = 0, li = 0, ri = 0, lo = 0, ro = 0;
        while (li < a3 && ri < a5) {
            uint64_t lb = ((uint64_t *)a2)[li * 2] + lo, ll = ((uint64_t *)a2)[li * 2 + 1] - lo;
            uint64_t rb = ((uint64_t *)a4)[ri * 2] + ro, rl = ((uint64_t *)a4)[ri * 2 + 1] - ro;
            if (!ll) { li++; lo = 0; continue; }
            if (!rl) { ri++; ro = 0; continue; }
            uint64_t k = ll < rl ? ll : rl;
            if (!uok(lb, k, rd) || !uok(rb, k, !rd)) return total ? (int64_t)total : -EFAULT;
            memmove((void *)(rd ? lb : rb), (const void *)(rd ? rb : lb), (size_t)k);
            total += k;
            lo += k;
            ro += k;
        }
        return (int64_t)total;
    }
    case 219: return -EINTR;                                /* restart_syscall: the call it would resume returns EINTR */
    case 437: {                                             /* openat2(dirfd, path, *how, size) */
        if (a4 < 24 || !uok(a3, 24, 0)) return -EINVAL;
        uint64_t flags = ((const uint64_t *)a3)[0], how_mode = ((const uint64_t *)a3)[1];
        return lx_open(L, (int)a1, a2, (int)flags, (uint32_t)how_mode);
    }
    case 29: {                                              /* shmget(key, size, flags) */
        int32_t key = (int32_t)a1;
        int seg = -1;
        if (key != 0)                                        /* IPC_PRIVATE is always new */
            for (int i = 0; i < LX_SYSV_MAX && seg < 0; i++) if (g_sysv[i].used && !g_sysv[i].rmid && g_sysv[i].key == key) seg = i;
        if (seg >= 0) {
            if ((a3 & 01000) && (a3 & 02000)) return -EEXIST;
            if (a2 > g_shm[g_sysv[seg].shm].size) return -EINVAL;
            return seg + 1;
        }
        if (key != 0 && !(a3 & 01000)) return -ENOENT;
        if (!a2 || a2 > ((uint64_t)4 << 30)) return -EINVAL;
        for (int i = 0; i < LX_SYSV_MAX && seg < 0; i++) if (!g_sysv[i].used) seg = i;
        if (seg < 0) return -ENOSPC_;
        int s = shm_new(NULL);
        if (s < 0) return -ENOMEM;
        if (shm_resize(s, a2) != 0) { shm_unref(s); return -ENOMEM; }
        g_sysv[seg] = (__typeof__(g_sysv[0])){ .used = 1, .shm = s, .key = key, .mode = (uint32_t)(a3 & 0777) };
        return seg + 1;
    }
    case 30: {                                              /* shmat(id, addr, flags) */
        int seg = (int)a1 - 1;
        if (seg < 0 || seg >= LX_SYSV_MAX || !g_sysv[seg].used) return -EINVAL;
        lx_shm_t *o = &g_shm[g_sysv[seg].shm];
        uint64_t size = ((uint64_t)o->npages) * 4096;
        uint32_t pages = o->npages;
        uint64_t addr = a2 & ~0xFFFULL;
        if (a2 && (a3 & 040000)) {                          /* SHM_REMAP */
            vm_region_unmap(L->space, addr, pages);
        } else if (a2) {
            if (vm_range_used(L->space, addr, size)) return -EINVAL;
        } else {
            L->mmap_top -= size;
            while (vm_range_used(L->space, L->mmap_top, size)) L->mmap_top -= 0x100000;
            addr = L->mmap_top;
        }
        int slot = -1;
        for (int i = 0; i < 1024 && slot < 0; i++) if (!g_sysv_at[i].used) slot = i;
        if (slot < 0 || vm_region_add(L->space, addr, pages, VM_USER | VM_WRITE, "sysv") != 0) return -ENOMEM;
        for (uint32_t i = 0; i < pages; i++)
            if (vm_map_shared_page(L->space, addr + (uint64_t)i * 4096, o->frames[i], VM_USER | VM_WRITE) != 0) {
                vm_region_unmap(L->space, addr, pages);
                return -ENOMEM;
            }
        if (a3 & 010000) vm_region_protect(L->space, addr, pages, VM_USER);   /* SHM_RDONLY */
        g_sysv_at[slot] = (__typeof__(g_sysv_at[0])){ 1, L->space, seg, addr, size };
        g_sysv[seg].nattach++;
        return (int64_t)addr;
    }
    case 67: {                                              /* shmdt(addr) */
        for (int i = 0; i < 1024; i++) {
            if (!g_sysv_at[i].used || g_sysv_at[i].space != L->space || g_sysv_at[i].addr != a1) continue;
            vm_region_unmap(L->space, a1, (uint32_t)(g_sysv_at[i].len / 4096));
            int seg = g_sysv_at[i].seg;
            g_sysv_at[i].used = 0;
            g_sysv[seg].nattach--;
            sysv_drop(seg);
            return 0;
        }
        return -EINVAL;
    }
    case 31: {                                              /* shmctl(id, cmd, buf) */
        int seg = (int)a1 - 1;
        int cmd = (int)(a2 & 0xFF);
        if (seg < 0 || seg >= LX_SYSV_MAX || !g_sysv[seg].used) return -EINVAL;
        if (cmd == 0) { g_sysv[seg].rmid = 1; sysv_drop(seg); return 0; }          /* IPC_RMID */
        if (cmd == 1) return 0;                                                       /* IPC_SET */
        if (cmd == 2 || cmd == 13) {                                                  /* IPC_STAT, SHM_STAT */
            if (!uok(a3, 112, 1)) return -EFAULT;
            uint8_t *b = (uint8_t *)a3;
            memset(b, 0, 112);
            *(int32_t *)b = g_sysv[seg].key;                                          /* shm_perm.__key */
            *(uint32_t *)(b + 4) = L->uid; *(uint32_t *)(b + 8) = L->gid;             /* uid, gid */
            *(uint32_t *)(b + 12) = L->uid; *(uint32_t *)(b + 16) = L->gid;           /* cuid, cgid */
            *(uint16_t *)(b + 20) = (uint16_t)(g_sysv[seg].mode | (g_sysv[seg].rmid ? 01000 : 0));
            *(uint64_t *)(b + 48) = g_shm[g_sysv[seg].shm].size;                      /* shm_segsz */
            *(uint64_t *)(b + 88) = (uint64_t)g_sysv[seg].nattach;                    /* shm_nattch */
            return 0;
        }
        return -EINVAL;
    }
    case 319: {                                             /* memfd_create(name, flags) */
        char nm[64];
        if (ustr(nm, sizeof(nm), a1)) return -EFAULT;
        int fd = fd_alloc(L, 0);
        if (fd < 0) return fd;
        int s = shm_new(NULL);
        if (s < 0) return -ENFILE;
        lx_fd_t *f = &L->fd[fd];
        memset(f, 0, sizeof(*f));
        f->type = FD_SHM;
        f->shm = s + 1;
        f->flags = 2;
        f->cloexec = (a2 & 1) != 0;                         /* MFD_CLOEXEC */
        snprintf(f->path, sizeof(f->path), "memfd:%s", nm);
        return fd;
    }
    case 285: {                                             /* fallocate(fd, mode, offset, len) */
        if (a1 >= LX_FDS || L->fd[a1].type == FD_FREE) return -EBADF;
        lx_fd_t *f = &L->fd[a1];
        uint64_t end = a3 + a4;
        if (a2 & ~1ULL) return -EOPNOTSUPP_;                /* only plain allocation (and KEEP_SIZE) */
        if (f->type == FD_SHM) return (a2 & 1) || end <= g_shm[f->shm - 1].size ? 0 : shm_resize(f->shm - 1, end);
        if (f->type != FD_FILE) return -ENODEV_;
        if (!(a2 & 1) && end > (uint64_t)vfs_size(f->path)) return vfs_truncate(f->path, end) == 0 ? 0 : -ENOSPC_;
        return 0;
    }
    case 11:                                                /* munmap */
        if (a1 & 0xFFF) return -EINVAL;
        if (a2) fmm_unmapped(L->space, a1, (a2 + 0xFFF) & ~0xFFFULL, 1);
        vm_region_unmap(L->space, a1, (uint32_t)((a2 + 0xFFF) >> 12));
        return 0;
    case 12:                                                /* brk */
        if (a1 >= L->brk_start && a1 < L->brk_start + (uint64_t)LX_BRK_PAGES * 4096) {
            /* shrinking: the memory given back must come back zeroed if
             * the heap grows again (glibc's calloc counts on it) */
            uint64_t keep = (a1 + 0xFFF) & ~0xFFFULL, had = (L->brk_cur + 0xFFF) & ~0xFFFULL;
            if (keep < had) vm_discard(L->space, keep, (uint32_t)((had - keep) >> 12));
            L->brk_cur = a1;
        }
        return (int64_t)L->brk_cur;
    case 25: return -ENOMEM;                                /* mremap: callers fall back to mmap+copy */
    case 26:                                                /* msync: shared file mappings back to their files */
        for (int i = 0; i < LX_FMAP_MAX; i++) if (g_fmap[i].used) fmap_writeback(g_fmap[i].path);
        return 0;
    case 28:                                                /* madvise */
        /* MADV_DONTNEED / MADV_FREE / MADV_REMOVE: private anonymous memory
         * reads back as zeros afterwards; glibc relies on that */
        if ((a3 == 4 || a3 == 8 || a3 == 9) && !(a1 & 0xFFF) && uok(a1, a2, 0))
            vm_discard(L->space, a1, (uint32_t)((a2 + 0xFFF) >> 12));
        return 0;
    case 13: {                                              /* rt_sigaction(sig, act, oact, size) */
        if (a1 < 1 || a1 > 64) return -EINVAL;
        if (a3) { if (!uok(a3, 32, 1)) return -EFAULT; memcpy((void *)a3, &L->sigact[a1], 32); }
        if (a2) {
            if (a1 == 9 || a1 == 19) return -EINVAL;
            if (!uok(a2, 32, 0)) return -EFAULT;
            memcpy(&L->sigact[a1], (void *)a2, 32);
            if (L->sigact[a1].handler == 1) L->sigpending &= ~SIG_BIT(a1);     /* ignoring drops it */
        }
        return 0;
    }
    case 14: {                                              /* rt_sigprocmask(how, set, oset, size) */
        uint64_t old = L->sigblocked;
        if (a2) {
            if (!uok(a2, 8, 0)) return -EFAULT;
            uint64_t s = *(uint64_t *)a2;
            if (a1 == 0) L->sigblocked |= s;
            else if (a1 == 1) L->sigblocked &= ~s;
            else if (a1 == 2) L->sigblocked = s;
            else return -EINVAL;
            L->sigblocked &= ~LX_UNBLOCKABLE;
        }
        if (a3) { if (!uok(a3, 8, 1)) return -EFAULT; *(uint64_t *)a3 = old; }
        return 0;
    }
    case 127: {                                             /* rt_sigpending */
        if (!uok(a1, 8, 1)) return -EFAULT;
        *(uint64_t *)a1 = L->sigpending & L->sigblocked;
        return 0;
    }
    case 131: {                                             /* sigaltstack(ss, old_ss): this thread's */
        lx_alt_t alt = lx_alt(L);
        if (a2) {
            if (!uok(a2, 24, 1)) return -EFAULT;
            uint64_t *o = (uint64_t *)a2;
            /* none set is SS_DISABLE, as on Linux: "enabled, size 0" made
             * Go (cgo builds such as the go command) record an empty
             * signal stack and die at the first SIGCHLD */
            o[0] = *alt.sp; o[1] = (*alt.off || !*alt.size) ? 2 : 0; o[2] = *alt.size;
        }
        if (a1) {
            if (!uok(a1, 24, 0)) return -EFAULT;
            const uint64_t *n = (const uint64_t *)a1;
            *alt.off = (int)(n[1] & 2);
            *alt.sp = n[0];
            *alt.size = n[2];
        }
        return 0;
    }
    case 34:                                                /* pause: until a signal */
        while (!lx_signal_pending(L)) lx_sleep(1);
        return -EINTR;
    case 130: {                                             /* rt_sigsuspend(mask): wait with this mask */
        if (!uok(a1, 8, 0)) return -EFAULT;
        uint64_t keep = L->sigblocked;
        L->sigblocked = *(uint64_t *)a1 & ~LX_UNBLOCKABLE;
        while (!lx_signal_pending(L)) lx_sleep(1);
        int64_t r = lx_deliver(L, nr, -EINTR);              /* the handler runs with the suspend mask ... */
        L->sigblocked = keep;                               /* ... and the old one comes back with sigreturn */
        if (r == 0) { uint64_t *k = (uint64_t *)syscall_kernel_rsp; uint64_t *u = (uint64_t *)k[-6]; u[5 + 32] = keep; }
        return r;
    }
    case 36: {                                              /* getitimer(ITIMER_REAL) */
        if (a1 != 0) return -EINVAL;                        /* only wall-clock timers are implemented */
        if (!uok(a2, sizeof(lx_itimerval_t), 1)) return -EFAULT;
        lx_itimerval_t value;
        value.interval = lx_ticks_to_timeval(L->alarm_interval);
        uint64_t now = g_kstate.uptime_ticks;
        value.value = lx_ticks_to_timeval(L->alarm_at > now ? L->alarm_at - now : 0);
        return copy_out(a2, &value, sizeof(value));
    }
    case 37: {                                              /* alarm(seconds) */
        uint64_t left = L->alarm_at > g_kstate.uptime_ticks ? (L->alarm_at - g_kstate.uptime_ticks + 99) / 100 : 0;
        uint64_t now = g_kstate.uptime_ticks;
        L->alarm_at = !a1 ? 0 : a1 > (UINT64_MAX - now) / 100 ? UINT64_MAX : now + a1 * 100;
        L->alarm_interval = 0;
        return (int64_t)left;
    }
    case 38: {                                              /* setitimer(ITIMER_REAL) */
        if (a1 != 0) return -EINVAL;
        if (!uok(a2, sizeof(lx_itimerval_t), 0)) return -EFAULT;
        lx_itimerval_t requested;
        memcpy(&requested, (const void *)a2, sizeof(requested));
        uint64_t expire, interval;
        if (lx_timeval_to_ticks(&requested.value, &expire) != 0 ||
            lx_timeval_to_ticks(&requested.interval, &interval) != 0)
            return -EINVAL;

        if (a3) {
            lx_itimerval_t old;
            uint64_t now = g_kstate.uptime_ticks;
            old.interval = lx_ticks_to_timeval(L->alarm_interval);
            old.value = lx_ticks_to_timeval(L->alarm_at > now ? L->alarm_at - now : 0);
            int64_t rc = copy_out(a3, &old, sizeof(old));
            if (rc) return rc;
        }

        L->alarm_interval = interval;
        if (!expire) L->alarm_at = 0;
        else {
            uint64_t now = g_kstate.uptime_ticks;
            L->alarm_at = expire > UINT64_MAX - now ? UINT64_MAX : now + expire;
        }
        return 0;
    }
    case 16: {                                              /* ioctl */
        if (a1 >= LX_FDS) return -EBADF;
        int t = L->fd[a1].type;
        if (a2 == 0x5421) {                                 /* FIONBIO: (non)blocking, any descriptor */
            if (!uok(a3, 4, 0)) return -EFAULT;
            if (*(int *)a3) L->fd[a1].flags |= 0x800; else L->fd[a1].flags &= ~0x800;
            return 0;
        }
        if (a2 == 0x541B && t == FD_SOCK) {                 /* FIONREAD on a socket */
            lx_fd_t *f = &L->fd[a1];
            int n = f->sock < 0 ? 0 : f->sock_dgram ? (udp_pending(f->sock) ? 1 : 0) : (tcp_pending(f->sock) & 1);
            return copy_out(a3, &n, 4);
        }
        if (a2 == 0x541B && (t == FD_PIPE || t == FD_SPAIR || t == FD_FILE)) {
            /* FIONREAD on a pipe, a local connection (127.0.0.1, AF_UNIX, socketpair) or a file:
             * the bytes waiting. Firefox's sockets ask it on every read (PR_Available); ENOTTY
             * made its connection to tor's control port fail at once. */
            lx_fd_t *f = &L->fd[a1];
            int64_t n = 0;
            if (t == FD_FILE) {
                int64_t pos = vfs_lseek(f->vfd, 0, 1), size = vfs_size(f->path);
                n = pos >= 0 && size > pos ? size - pos : 0;
            } else if (f->pipe >= 0) n = g_pipe[f->pipe].count;
            int v = n > 0x7FFFFFFF ? 0x7FFFFFFF : (int)n;
            return copy_out(a3, &v, 4);
        }
        if (a2 == 0x5411 && (t == FD_SOCK || t == FD_SPAIR || t == FD_PIPE)) { int v = 0; return copy_out(a3, &v, 4); }   /* TIOCOUTQ: all sent */
        if (t != FD_STDIN && t != FD_STDOUT) return -ENOTTY;
        if (a2 == 0x5401) {                                 /* TCGETS: struct termios (kernel layout, 36 bytes) */
            uint8_t tio[36] = { 0 };
            uint32_t iflag = 0x500, oflag = 0x5, cflag = 0xbf, lflag = 0x8a3b;
            memcpy(tio, &iflag, 4); memcpy(tio + 4, &oflag, 4); memcpy(tio + 8, &cflag, 4); memcpy(tio + 12, &lflag, 4);
            static const uint8_t cc[17] = { 3, 0x1c, 0x7f, 0x15, 4, 0, 1, 0, 0x11, 0x13, 0x1a, 0, 0x12, 0x0f, 0x17, 0x16, 0 };
            memcpy(tio + 17, cc, sizeof(cc));               /* c_line at 16, c_cc[19] from 17 */
            return copy_out(a3, tio, sizeof(tio));
        }
        if (a2 == 0x5413) {                                 /* TIOCGWINSZ */
            uint16_t ws[4] = { 30, 100, 0, 0 };
            return copy_out(a3, ws, sizeof(ws));
        }
        if (a2 == 0x540F) { uint32_t pg = kthread_current_pid(); return copy_out(a3, &pg, 4); }   /* TIOCGPGRP */
        if (a2 == 0x5402 || a2 == 0x5403 || a2 == 0x5404 || a2 == 0x5410) return 0;               /* TCSETS*, TIOCSPGRP */
        return -ENOTTY;
    }
    case 21: case 269: case 439: {                          /* access, faccessat, faccessat2 */
        uint64_t up = nr == 21 ? a1 : a2;
        if (ustr(lp, sizeof(lp), up)) return -EFAULT;
        if (!lp[0] && !(nr == 439 && (a4 & 0x1000))) return -ENOENT;   /* test -x "" is false */
        int sp = lx_path(L, nr == 21 ? -100 : (int)a1, lp, jp);
        if (sp) return 0;
        return (vfs_exists(jp) || vfs_is_dir(jp) || !strcmp(jp, LX_ROOT)) ? 0 : -ENOENT;
    }
    case 187: {                                             /* readahead: a hint; the layer reads files directly */
        if ((int64_t)a2 < 0) return -EINVAL;
        if (a1 >= LX_FDS || L->fd[a1].type == FD_FREE) return -EBADF;
        if (L->fd[a1].type != FD_FILE && L->fd[a1].type != FD_FATFILE) return -EINVAL;
        if ((L->fd[a1].flags & 3) == 1) return -EBADF;       /* not open for reading */
        return 0;                                           /* valid request, no separate page cache to warm */
    }
    case 149: case 150: case 325: {                        /* mlock, munlock, mlock2 */
        if (nr == 325 && (a3 & ~1ULL)) return -EINVAL;       /* MLOCK_ONFAULT */
        return vm_lock_range(L->space, a1, a2, nr != 150, nr == 325 && (a3 & 1)) == 0 ? 0 : -ENOMEM;
    }
    case 151: {                                             /* mlockall */
        if ((a1 & ~7ULL) || !(a1 & 3)) return -EINVAL;       /* MCL_CURRENT/FUTURE/ONFAULT */
        return vm_lock_all(L->space, (a1 & 1) != 0, (a1 & 2) != 0, (a1 & 4) != 0) == 0 ? 0 : -ENOMEM;
    }
    case 152: vm_unlock_all(L->space); return 0;             /* munlockall */
    case 239: {                                             /* get_mempolicy: this layer has one default NUMA node */
        if (a5 & ~4ULL) return -EINVAL;                     /* MPOL_F_MEMS_ALLOWED is the only supported flag */
        if (a1 && !uok(a1, sizeof(int), 1)) return -EFAULT;
        if (a3 > 65536) return -EINVAL;
        if (a2 && a3) {
            size_t bytes = ((size_t)a3 + 63) / 64 * sizeof(uint64_t);
            if (!uok(a2, bytes, 1)) return -EFAULT;
            memset((void *)a2, 0, bytes);
            if (a5 & 4) *(uint64_t *)a2 = 1;                 /* node 0 is the sole available node */
        }
        if (a1) *(int *)a1 = 0;                             /* MPOL_DEFAULT */
        return 0;
    }
    case 24: { int h = lx_release(); kthread_yield(); lx_reacquire(h); return 0; }   /* sched_yield */
    case 32: case 33: case 292: {                           /* dup, dup2, dup3 */
        if (a1 >= LX_FDS || L->fd[a1].type == FD_FREE) return -EBADF;
        int nfd;
        if (nr == 32) { nfd = fd_alloc(L, 0); if (nfd < 0) return nfd; }
        else { nfd = (int)a2; if (nfd < 0 || nfd >= LX_FDS) return -EBADF; if (nfd == (int)a1) return nfd; if (L->fd[nfd].type) fd_close(L, nfd); }
        fd_copy(&L->fd[nfd], &L->fd[a1]);
        L->fd[nfd].cloexec = nr == 292 && (a3 & 0x80000);
        return nfd;
    }
    case 72: {                                              /* fcntl */
        if (a1 >= LX_FDS || L->fd[a1].type == FD_FREE) return -EBADF;
        switch (a2) {
        case 0: case 1030: { int n = fd_alloc(L, (int)a3); if (n < 0) return n; fd_copy(&L->fd[n], &L->fd[a1]); L->fd[n].cloexec = a2 == 1030; return n; }
        case 1: return L->fd[a1].cloexec;
        case 2: L->fd[a1].cloexec = a3 & 1; return 0;
        case 3: {                                           /* F_GETFL, with the real access mode */
            const lx_fd_t *g = &L->fd[a1];
            int fl = g->flags & ~0x80000;
            /* glibc's fdopen(fd, "w") checks it: a pipe's write end said
             * O_RDONLY, so the X server's keymap pipe to xkbcomp failed */
            if (g->type == FD_PIPE) fl = (fl & ~3) | (g->pipe_wr ? 1 : 0);
            else if (g->type == FD_STDIN || g->type == FD_STDOUT) fl = (fl & ~3) | 2;    /* a terminal: O_RDWR */
            return fl;
        }
        case 5: case 36:                                    /* F_GETLK, F_OFD_GETLK: nothing else holds a lock */
            if (!uok(a3, 2, 1)) return -EFAULT;
            *(int16_t *)a3 = 2;                             /* l_type = F_UNLCK */
            return 0;
        case 6: case 7: case 37: case 38: return 0;         /* F_SETLK(W), F_OFD_SETLK(W): granted */
        case 1033: return L->fd[a1].type == FD_SHM ? 0 : -EINVAL;    /* F_ADD_SEALS: accepted (sizes are not enforced) */
        case 1034: return L->fd[a1].type == FD_SHM ? 0 : -EINVAL;    /* F_GET_SEALS: none */
        case 4:                                             /* F_SETFL: O_NONBLOCK (and O_APPEND) can change */
            L->fd[a1].flags = (L->fd[a1].flags & ~0xC00) | (int)(a3 & 0xC00);
            return 0;
        default: return -EINVAL;
        }
    }
    case 35: case 230: {                                    /* nanosleep, clock_nanosleep */
        uint64_t ts = nr == 35 ? a1 : a3;
        if (!uok(ts, 16, 0)) return -EFAULT;
        uint64_t ticks = ((uint64_t *)ts)[0] * 100 + ((uint64_t *)ts)[1] / 10000000ULL;
        if (nr == 230 && (a2 & 1)) {                        /* TIMER_ABSTIME: until that time */
            int64_t now = a1 == 1 || a1 == 4 || a1 == 7 ? (int64_t)g_kstate.uptime_ticks : lx_now_cs();
            int64_t want = (int64_t)ticks;
            ticks = want > now ? (uint64_t)(want - now) : 0;
        }
        uint64_t end = g_kstate.uptime_ticks + (ticks ? ticks : 1);
        while (g_kstate.uptime_ticks < end) {
            if (lx_signal_pending(L)) return -EINTR;
            uint64_t left = end - g_kstate.uptime_ticks;
            lx_sleep((uint32_t)(left > 10 ? 10 : left));
        }
        return 0;
    }
    case 39: return L->pid;                                 /* getpid: the program */
    case 186: return kthread_current_pid();                 /* gettid: this thread */
    case 110: { uint32_t pp = proc_parent(kthread_current_pid()); return pp ? pp : 1; }   /* getppid */
    case 111: case 121: case 124: return kthread_current_pid();   /* getpgrp, getpgid, getsid */
    case 109: case 112: return 0;                           /* setpgid, setsid */
    case 102: case 107: return L->uid;                      /* getuid, geteuid */
    case 104: case 108: return L->gid;                      /* getgid, getegid */
    case 105: case 113: case 117:                           /* setuid, setreuid, setresuid: root may become anyone */
    case 106: case 114: case 119: {                         /* setgid, setregid, setresgid */
        int is_gid = nr == 106 || nr == 114 || nr == 119;
        uint64_t want = nr == 105 || nr == 106 ? a1 : (int64_t)a2 != -1 ? a2 : a1;
        if ((int64_t)want == -1) return 0;
        if (L->uid != 0 && (uint32_t)want != (is_gid ? L->gid : L->uid)) return -EPERM;
        if (is_gid) L->gid = (uint32_t)want; else L->uid = (uint32_t)want;
        return 0;
    }
    case 118: case 120: {                                   /* getresuid/getresgid */
        uint32_t v = nr == 118 ? L->uid : L->gid;
        if (uok(a1, 4, 1)) *(uint32_t *)a1 = v;
        if (uok(a2, 4, 1)) *(uint32_t *)a2 = v;
        if (uok(a3, 4, 1)) *(uint32_t *)a3 = v;
        return 0;
    }
    case 115: return 0;                                     /* getgroups */
    case 95: { uint32_t was = L->umask; L->umask = (uint32_t)a1 & 0777; return was; }   /* umask */
    case 60: case 231: {                                    /* exit, exit_group */
        lx_thread_t *t = lx_thread_of(kthread_current_pid());
        if (nr == 60 && t) lx_thread_exit(L, t, (int)(a1 & 0xFF));   /* one thread ends */
        lx_group_exit(L, (int)(a1 & 0xFF));
        return 0;
    }
    case 62:                                                /* kill */
        if (a2 > 64) return -EINVAL;
        if (a1 == L->pid || a1 == kthread_current_pid() || a1 == 0) {
            if (a2 == 0) return 0;
            lx_send_signal(L, (int)a2);                     /* a handler runs as this call returns */
            return 0;
        }
        if ((int64_t)a1 > 0) {                              /* another program */
            int found = 0;
            for (int i = 0; i < LX_MAX; i++) if (g_lx[i].pid == (uint32_t)a1 && proc_exists(g_lx[i].pid)) found = 1;
            if (!found) return proc_exists((uint32_t)a1) ? -EPERM : -ESRCH_;    /* lock files name dead owners this way */
            if (a2 == 0) return 0;
            for (int i = 0; i < LX_MAX; i++) if (g_lx[i].pid == (uint32_t)a1) lx_send_signal(&g_lx[i], (int)a2);
            return 0;
        }
        return -EPERM;
    case 200: case 234: {                                   /* tkill, tgkill */
        uint64_t sig = nr == 200 ? a2 : a3, tid = nr == 200 ? a1 : a2;
        if (!sig) return (tid == L->pid || lx_thread_of((uint32_t)tid)) ? 0 : -ESRCH_;
        if (sig == 32 || sig == 33) return 0;               /* glibc's internal SIGCANCEL / SIGSETXID: nothing to do */
        lx_send_signal(L, (int)sig);                        /* abort(): SIGABRT, its handler or the end */
        return 0;
    }
    case 63: {                                              /* uname */
        char u[6 * 65];
        memset(u, 0, sizeof(u));
        char host[64];
        setting_get("device_name", host, sizeof(host));
        snprintf(u, 65, "Linux");
        snprintf(u + 65, 65, "%s", host[0] ? host : "Kryzen-PC");
        snprintf(u + 130, 65, "6.1.0-jarvis");
        snprintf(u + 195, 65, "#1 SMP Kryzen OS Linux compatibility layer");
        snprintf(u + 260, 65, "x86_64");
        snprintf(u + 325, 65, "(none)");
        return copy_out(a1, u, sizeof(u));
    }
    case 79: {                                              /* getcwd */
        char v[256];
        lx_view(L->cwd, v, sizeof(v));
        size_t l = strlen(v) + 1;
        if (l > a2) return -ERANGE;
        int64_t r = copy_out(a1, v, l);
        return r ? r : (int64_t)l;
    }
    case 80: case 81: {                                     /* chdir, fchdir */
        if (nr == 81) {
            if (a1 >= LX_FDS || L->fd[a1].type != FD_DIR) return -ENOTDIR;
            snprintf(L->cwd, sizeof(L->cwd), "%s", L->fd[a1].path);
            return 0;
        }
        if (ustr(lp, sizeof(lp), a1)) return -EFAULT;
        lx_path(L, -100, lp, jp);
        if (strcmp(jp, LX_ROOT) && !vfs_is_dir(jp)) return -ENOENT;
        snprintf(L->cwd, sizeof(L->cwd), "%s", jp);
        return 0;
    }
    case 217: return lx_getdents64(L, (int)a1, a2, (size_t)a3);
    case 82: case 264: case 316: {                          /* rename, renameat, renameat2 */
        uint64_t f1 = nr == 82 ? a1 : a2, f2 = nr == 82 ? a2 : a4;
        int d1 = nr == 82 ? -100 : (int)a1, d2 = nr == 82 ? -100 : (int)a3;
        if (ustr(lp, sizeof(lp), f1)) return -EFAULT;
        char from_link[256];
        const char *lt = lx_is_link(L, d1, lp, from_link);
        char ltarget[200];
        if (lt) snprintf(ltarget, sizeof(ltarget), "%s", lt);
        lx_path(L, d1, lp, jp);
        if (ustr(lp, sizeof(lp), f2)) return -EFAULT;
        if (lt) {                                           /* renaming a link moves its table entry */
            char to_link[256];
            lx_is_link(L, d2, lp, to_link);
            if (linux_link_remove(from_link)) return -EPERM;
            linux_link_remove(to_link);
            linux_link_set(to_link, ltarget);
            linux_links_save();
            return 0;
        }
        lx_path_f(L, d2, lp, jp2, 0);
        if (vfs_is_private(jp) || vfs_is_private(jp2)) return -EACCES;
        if (vfs_exists(jp2) && !vfs_is_dir(jp2)) { vfs_delete(jp2); perm_forget(jp2); }
        if (vfs_rename(jp, jp2) != 0) return -ENOENT;
        perm_moved(jp, jp2);
        fmap_forget(jp);                                    /* its shared mapping belongs to the old name */
        pc_forget(jp);
        pc_forget(jp2);
        ino_event(jp, IN_MOVED_FROM);
        ino_event(jp2, IN_MOVED_TO);
        return 0;
    }
    case 83: case 258:                                      /* mkdir, mkdirat */
        if (ustr(lp, sizeof(lp), nr == 83 ? a1 : a2)) return -EFAULT;
        lx_path(L, nr == 83 ? -100 : (int)a1, lp, jp);
        if (vfs_is_private(jp)) return -EACCES;
        if (vfs_exists(jp) || vfs_is_dir(jp)) return -EEXIST;
        if (vfs_mkdir(jp) != 0) return -ENOENT;
        perm_created(L, jp, ((uint32_t)(nr == 83 ? a2 : a3) & 07777) & ~L->umask, 1);
        ino_event(jp, IN_CREATE | IN_ISDIR);
        return 0;
    case 132: case 235: case 280: {                         /* utime, utimes, utimensat */
        /* KryzenFS keeps one time per file (the change time): this sets it
         * (touch, tar, cp -p, pip, dpkg). Access times are not kept. */
        uint64_t pa = nr == 280 ? a2 : a1, tp = nr == 280 ? a3 : a2;
        if (!pa) {                                          /* utimensat(fd, NULL, ...) = futimens */
            int fd = (int)a1;
            if (fd < 0 || fd >= LX_FDS || L->fd[fd].type != FD_FILE) return fd >= 0 && fd < LX_FDS && L->fd[fd].type != FD_FREE ? 0 : -EBADF;
            snprintf(jp, sizeof(jp), "%s", L->fd[fd].path);
        } else {
            if (ustr(lp, sizeof(lp), pa)) return -EFAULT;
            if (lx_is_link(L, nr == 280 ? (int)a1 : -100, lp, jp2) && nr == 280 && (a4 & 0x100)) return 0;   /* AT_SYMLINK_NOFOLLOW */
            lx_path(L, nr == 280 ? (int)a1 : -100, lp, jp);
            if (!vfs_exists(jp) && !vfs_is_dir(jp)) return -ENOENT;
        }
        int64_t t = -1;                                     /* -1: now, -2: leave it */
        if (tp) {
            int64_t v[4];
            if (nr == 132) { if (!uok(tp, 16, 0)) return -EFAULT; memcpy(v, (const void *)tp, 16); t = v[1]; }   /* utimbuf: actime, modtime */
            else {
                if (!uok(tp, 32, 0)) return -EFAULT;                                              /* timeval[2] / timespec[2] */
                memcpy(v, (const void *)tp, 32);
                t = v[2];
                if (nr == 280 && v[3] == ((1L << 30) - 1)) t = -1;                                /* UTIME_NOW */
                else if (nr == 280 && v[3] == ((1L << 30) - 2)) t = -2;                           /* UTIME_OMIT */
            }
        }
        if (t == -2) return 0;
        if (t == -1) t = lx_now_cs() / 100;
        if (t < 0) t = 0;
        if (t > 0xFFFFFFFFLL) t = 0xFFFFFFFFLL;
        vfs_set_mtime(jp, (uint32_t)t);
        return 0;
    }
    case 86: case 265: {                                    /* link, linkat: a copy (no hard links on KryzenFS) */
        if (ustr(lp, sizeof(lp), nr == 86 ? a1 : a2)) return -EFAULT;
        lx_path(L, nr == 86 ? -100 : (int)a1, lp, jp);
        if (ustr(lp, sizeof(lp), nr == 86 ? a2 : a4)) return -EFAULT;
        lx_path(L, nr == 86 ? -100 : (int)a3, lp, jp2);
        if (!vfs_exists(jp)) return -ENOENT;
        if (vfs_is_dir(jp)) return -EPERM;
        if (vfs_exists(jp2) || vfs_is_dir(jp2)) return -EEXIST;
        long size = vfs_size(jp);
        if (size < 0) return -ENOENT;
        size_t cap = (size_t)size + 1;
        char *buf = (char *)(cap >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(cap) : kmalloc(cap));
        if (!buf) return -ENOMEM;
        long got = vfs_read_file(jp, buf, cap);
        int rc = got == size && vfs_write_file(jp2, buf, (size_t)size) == 0 ? 0 : -EIO;
        if (cap >= LARGE_ALLOC_THRESHOLD) kfree_large(buf, cap); else kfree(buf);
        if (!rc) hardlink_add(jp, jp2);
        return rc;
    }
    case 88: case 266: {                                    /* symlink, symlinkat */
        char target[256];
        if (ustr(target, sizeof(target), a1)) return -EFAULT;
        if (ustr(lp, sizeof(lp), nr == 88 ? a2 : a3)) return -EFAULT;
        if (lx_is_link(L, nr == 88 ? -100 : (int)a2, lp, jp2)) return -EEXIST;
        lx_path_f(L, nr == 88 ? -100 : (int)a2, lp, jp, 0);
        if (vfs_exists(jp) || vfs_is_dir(jp)) return -EEXIST;
        if (strncmp(jp, LX_ROOT, strlen(LX_ROOT)) != 0) return -EPERM; /* JARVIS folders have no links */
        if (linux_link_set(jp2, target)) return -ENOMEM;
        linux_links_save();
        return 0;
    }
    case 84: case 87: case 263: {                           /* rmdir, unlink, unlinkat */
        if (ustr(lp, sizeof(lp), nr == 263 ? a2 : a1)) return -EFAULT;
        if (nr != 84 && !(nr == 263 && (a3 & 0x200)) && lx_is_link(L, nr == 263 ? (int)a1 : -100, lp, jp2)) {
            if (linux_link_remove(jp2)) return -EPERM;              /* /bin and friends */
            linux_links_save();
            return 0;
        }
        lx_path(L, nr == 263 ? (int)a1 : -100, lp, jp);
        if (!strncmp(jp, LX_ROOT "/dev/shm/", strlen(LX_ROOT "/dev/shm/"))) {   /* shm_unlink */
            int s = shm_find(jp + strlen(LX_ROOT "/dev/shm/"));
            if (s < 0) return -ENOENT;
            g_shm[s].named = 0;
            g_shm[s].refs++;                                /* drop the name's hold the usual way */
            shm_unref(s);
            return 0;
        }
        if (vfs_is_private(jp)) return -EACCES;
        int want_dir = nr == 84 || (nr == 263 && (a3 & 0x200));
        if (!vfs_exists(jp) && !vfs_is_dir(jp)) return -ENOENT;
        if (want_dir && !vfs_is_dir(jp)) return -ENOTDIR;
        if (!want_dir && vfs_is_dir(jp)) return -EISDIR;
        if (want_dir && vfs_count_children(jp) > 0) return -ENOTEMPTY;
        if (vfs_delete(jp) != 0) return -ENOENT;
        hardlink_forget(jp);
        perm_forget(jp);
        fmap_forget(jp);                                    /* a new file there starts afresh */
        pc_forget(jp);
        ino_event(jp, IN_DELETE | (want_dir ? IN_ISDIR : 0));
        ino_event(jp, IN_DELETE_SELF);
        return 0;
    }
    case 89: case 267: {                                    /* readlink, readlinkat */
        if (ustr(lp, sizeof(lp), nr == 89 ? a1 : a2)) return -EFAULT;
        uint64_t buf = nr == 89 ? a2 : a3, len = nr == 89 ? a3 : a4;
        char v[256];
        const char *t;
        if (!strcmp(lp, "/proc/self/exe")) lx_view(L->exe, v, sizeof(v));
        else if (!strcmp(lp, "/proc/self/cwd")) lx_view(L->cwd, v, sizeof(v));
        else if (!strncmp(lp, "/proc/self/fd/", 14)) {
            int pfd = 0;
            for (const char *q = lp + 14; *q >= '0' && *q <= '9'; q++) pfd = pfd * 10 + (*q - '0');
            if (pfd >= LX_FDS || L->fd[pfd].type == FD_FREE) return -ENOENT;
            lx_fd_t *pf = &L->fd[pfd];
            if (pf->type == FD_FILE || pf->type == FD_DIR || pf->type == FD_FATFILE) lx_view(pf->path, v, sizeof(v));
            else if (pf->type == FD_PIPE) snprintf(v, sizeof(v), "pipe:[%d]", 4000 + pf->pipe);
            else if (pf->type == FD_SOCK || pf->type == FD_SPAIR) snprintf(v, sizeof(v), "socket:[%d]", 5000 + pfd);
            else if (pf->type == FD_SHM) snprintf(v, sizeof(v), "/%s (deleted)", pf->path[0] ? pf->path : "memfd:");
            else if (pf->type == FD_STDIN || pf->type == FD_STDOUT) snprintf(v, sizeof(v), "/dev/pts/0");
            else if (pf->type == FD_NULL) snprintf(v, sizeof(v), "/dev/null");
            else if (pf->type == FD_LINK) snprintf(v, sizeof(v), "%s", pf->path);
            else snprintf(v, sizeof(v), "anon_inode:[%s]", pf->type == FD_EPOLL ? "eventpoll" : pf->type == FD_EVENT ? "eventfd" : "?");
        }
        else if ((t = lx_is_link(L, nr == 89 ? -100 : (int)a1, lp, jp2))) snprintf(v, sizeof(v), "%s", t);
        else { lx_path(L, nr == 89 ? -100 : (int)a1, lp, jp); return (vfs_exists(jp) || vfs_is_dir(jp)) ? -EINVAL : -ENOENT; }
        size_t l = strlen(v) < len ? strlen(v) : len;
        int64_t r = copy_out(buf, v, l);
        return r ? r : (int64_t)l;
    }
    case 90: case 91: case 268: case 452:                   /* chmod, fchmod, fchmodat, fchmodat2 */
    case 92: case 93: case 94: case 260: {                  /* chown, fchown, lchown, fchownat */
        int is_chmod = nr == 90 || nr == 91 || nr == 268 || nr == 452;
        int by_fd = nr == 91 || nr == 93;
        int path_arg = nr == 90 || nr == 92 || nr == 94 ? 1 : 2;           /* *at: dirfd first */
        int dirfd = path_arg == 2 ? (int)a1 : -100;
        uint64_t flags = nr == 452 ? a4 : nr == 260 ? a5 : nr == 94 ? 0x100 : 0;
        uint64_t v1 = path_arg == 1 || by_fd ? a2 : a3, v2 = path_arg == 1 || by_fd ? a3 : a4;
        if (!by_fd) {
            if (ustr(lp, sizeof(lp), path_arg == 1 ? a1 : a2)) return -EFAULT;
            if (!lp[0] && (flags & 0x1000)) by_fd = 1;      /* AT_EMPTY_PATH: the dirfd itself */
            else if (!lp[0]) return -ENOENT;
        }
        if (by_fd) {
            int fd = (int)a1;
            if (fd < 0 || fd >= LX_FDS || L->fd[fd].type == FD_FREE) return -EBADF;
            lx_fd_t *f = &L->fd[fd];
            if (f->type != FD_FILE && f->type != FD_DIR && f->type != FD_FATFILE) return 0;   /* pipes, sockets ... */
            snprintf(jp, sizeof(jp), "%s", f->path);
        } else {
            if ((flags & 0x100) && lx_is_link(L, dirfd, lp, jp2)) return is_chmod ? -EOPNOTSUPP : 0;   /* a link has no mode of its own */
            if (lx_path(L, dirfd, lp, jp)) return 0;        /* /dev/null and friends */
            if (strcmp(jp, LX_ROOT) && !vfs_exists(jp) && !vfs_is_dir(jp)) return -ENOENT;
        }
        if (vfs_is_private(jp)) return -EACCES;
        if (!strncmp(jp, LX_ROOT "/proc", strlen(LX_ROOT "/proc")) && (!jp[strlen(LX_ROOT "/proc")] || jp[strlen(LX_ROOT "/proc")] == '/'))
            return -EPERM;
        if (is_chmod) { perm_set(L, jp, (int)(v1 & 07777), -1, -1); return 0; }
        int64_t nu = (int32_t)(uint32_t)v1 == -1 ? -1 : (int64_t)(uint32_t)v1;
        int64_t ng = (int32_t)(uint32_t)v2 == -1 ? -1 : (int64_t)(uint32_t)v2;
        if (L->uid != 0 && ((nu >= 0 && (uint32_t)nu != L->uid) || (ng >= 0 && (uint32_t)ng != L->gid))) return -EPERM;   /* only root gives files away */
        if (nu >= 0 || ng >= 0) perm_set(L, jp, -1, nu, ng);
        return 0;
    }
    case 76: case 77: {                                     /* truncate, ftruncate */
        const char *p;
        if (nr == 76) { if (ustr(lp, sizeof(lp), a1)) return -EFAULT; lx_path(L, -100, lp, jp); p = jp; }
        else {
            if (a1 < LX_FDS && L->fd[a1].type == FD_SHM) return (int64_t)a2 < 0 ? -EINVAL : shm_resize(L->fd[a1].shm - 1, a2);
            if (a1 >= LX_FDS || (L->fd[a1].type != FD_FILE && L->fd[a1].type != FD_FATFILE)) return -EBADF;
            p = L->fd[a1].path;
        }
        if ((int64_t)a2 < 0) return -EINVAL;
        { int fm = fmap_find(p); if (fm >= 0) shm_resize(g_fmap[fm].shm, a2); }   /* its shared mapping follows */
        pc_forget(p);
        if (!fatfs_owns(p)) return vfs_truncate(p, a2) == 0 ? 0 : (vfs_exists(p) ? -EIO : -ENOENT);   /* any size */
        long size = vfs_size(p);
        if (size < 0) return -ENOENT;
        size_t nl = (size_t)a2;
        uint8_t *tmp = (uint8_t *)(nl + 1 >= LARGE_ALLOC_THRESHOLD ? kmalloc_large(nl + 1) : kmalloc(nl + 1));
        if (!tmp) return -ENOMEM;
        memset(tmp, 0, nl + 1);
        if (size > 0) { char *old = (char *)(size + 1 >= (long)LARGE_ALLOC_THRESHOLD ? kmalloc_large((size_t)size + 1) : kmalloc((size_t)size + 1));
            if (old) { vfs_read_file(p, old, (size_t)size + 1); memcpy(tmp, old, (size_t)size < nl ? (size_t)size : nl);
                       if (size + 1 >= (long)LARGE_ALLOC_THRESHOLD) kfree_large(old, (size_t)size + 1); else kfree(old); } }
        int rc = vfs_write_file(p, tmp, nl);
        if (nl + 1 >= LARGE_ALLOC_THRESHOLD) kfree_large(tmp, nl + 1); else kfree(tmp);
        return rc ? -EACCES : 0;
    }
    case 74: case 75: case 162: return 0;                   /* fsync, fdatasync, sync */
    case 96: {                                              /* gettimeofday */
        int64_t cs = lx_now_cs();
        uint64_t tv[2] = { (uint64_t)(cs / 100), (uint64_t)(cs % 100) * 10000 };
        return a1 ? copy_out(a1, tv, sizeof(tv)) : 0;
    }
    case 201: {                                             /* time */
        uint64_t t = (uint64_t)(lx_now_cs() / 100);
        if (a1) copy_out(a1, &t, 8);
        return (int64_t)t;
    }
    case 228: case 229: {                                   /* clock_gettime, clock_getres */
        uint64_t ts[2];
        if (nr == 229) { ts[0] = 0; ts[1] = 10000000; }
        else if (a1 == 0 || a1 == 5 || a1 == 8 || a1 == 11) { int64_t cs = lx_now_cs(); ts[0] = (uint64_t)(cs / 100); ts[1] = (uint64_t)(cs % 100) * 10000000ULL; }
        else { ts[0] = g_kstate.uptime_ticks / 100; ts[1] = (g_kstate.uptime_ticks % 100) * 10000000ULL; }
        return a2 ? copy_out(a2, ts, sizeof(ts)) : 0;
    }
    case 97: case 302: {                                    /* getrlimit, prlimit64 */
        uint64_t out = nr == 97 ? a2 : a4;
        int res = nr == 97 ? (int)a1 : (int)a2;
        uint64_t lim[2] = { ~0ULL, ~0ULL };
        if (res == 3) { lim[0] = 8 * 1024 * 1024; }         /* RLIMIT_STACK */
        if (res == 7) { lim[0] = LX_FDS; lim[1] = LX_FDS; } /* RLIMIT_NOFILE */
        if (out) return copy_out(out, lim, sizeof(lim));
        return 0;
    }
    case 160: return 0;                                     /* setrlimit */
    case 99: {                                              /* sysinfo */
        uint8_t si[112];
        memset(si, 0, sizeof(si));
        uint64_t total, freep;
        pmm_get_stats(&total, &freep);
        int64_t up = (int64_t)(g_kstate.uptime_ticks / 100);
        memcpy(si, &up, 8);
        uint64_t tr = total * 4096, fr = freep * 4096;
        memcpy(si + 32, &tr, 8);
        memcpy(si + 40, &fr, 8);
        uint16_t procs = 20;
        memcpy(si + 80, &procs, 2);
        uint32_t unit = 1;
        memcpy(si + 104, &unit, 4);
        return copy_out(a1, si, sizeof(si));
    }
    case 137: case 138: {                                   /* statfs, fstatfs */
        uint8_t s[120];
        memset(s, 0, sizeof(s));
        diskfs_stats_t ds;
        uint64_t type = 0xEF53, bsize = 4096, blocks = 0, bfree = 0;
        if (diskfs_get_stats(&ds) == 0) { blocks = ds.total_bytes / 4096; bfree = (ds.total_bytes - ds.used_bytes) / 4096; }
        {   /* the file system kind of the path: systemd checks /proc is proc */
            const char *where = NULL;
            if (nr == 137) {
                if (ustr(lp, sizeof(lp), a1)) return -EFAULT;
                lx_path(L, -100, lp, jp);
                where = jp;
            } else if ((int)a1 >= 0 && (int)a1 < LX_FDS && L->fd[(int)a1].type != FD_FREE) where = L->fd[(int)a1].path;
            else return -EBADF;
            size_t rl = strlen(LX_ROOT);
            if (where && !strncmp(where, LX_ROOT, rl)) {
                const char *r = where + rl;
                if (!strncmp(r, "/proc", 5) && (!r[5] || r[5] == '/')) type = 0x9FA0;                 /* PROC_SUPER_MAGIC */
                else if (!strncmp(r, "/sys", 4) && (!r[4] || r[4] == '/')) type = 0x62656572;         /* SYSFS_MAGIC */
                else if (!strncmp(r, "/dev", 4) && (!r[4] || r[4] == '/')) type = 0x01021994;         /* TMPFS_MAGIC (devtmpfs) */
            }
        }
        memcpy(s, &type, 8); memcpy(s + 8, &bsize, 8); memcpy(s + 16, &blocks, 8); memcpy(s + 24, &bfree, 8); memcpy(s + 32, &bfree, 8);
        uint64_t namelen = 255;
        memcpy(s + 64, &namelen, 8);
        return copy_out(a2, s, sizeof(s));
    }
    case 158:                                               /* arch_prctl */
        if (a1 == 0x1002) { proc_set_fs_base(a2); return 0; }             /* ARCH_SET_FS */
        if (a1 == 0x1003) { uint64_t v = proc_get_fs_base(); return copy_out(a2, &v, 8); }
        if (a1 == 0x1001) {                                 /* ARCH_SET_GS: Firefox's wasm sandboxes address their memory through GS */
            if (a2 >> 47) return -EPERM;                    /* only user addresses */
            proc_set_gs_base(a2);
            return 0;
        }
        if (a1 == 0x1004) { uint64_t v = proc_get_gs_base(); return copy_out(a2, &v, 8); }   /* ARCH_GET_GS */
        return -EINVAL;
    case 218: {                                             /* set_tid_address */
        lx_thread_t *t = lx_thread_of(kthread_current_pid());
        if (t) t->clear_tid = a1; else L->clear_tid = a1;
        return kthread_current_pid();
    }
    case 125: {                                             /* capget(header, data): root has every capability */
        if (!uok(a1, 8, 1)) return -EFAULT;
        uint32_t *hdr = (uint32_t *)a1;
        if (hdr[0] != 0x19980330 && hdr[0] != 0x20071026 && hdr[0] != 0x20080522) {
            hdr[0] = 0x20080522;                            /* _LINUX_CAPABILITY_VERSION_3 */
            return a2 ? -EINVAL : 0;
        }
        if (!a2) return 0;
        int words = hdr[0] == 0x19980330 ? 1 : 2;
        if (!uok(a2, (uint64_t)words * 12, 1)) return -EFAULT;
        uint32_t *d = (uint32_t *)a2;
        for (int i = 0; i < words; i++) {
            uint32_t all = L->uid == 0 ? (i ? 0x1FFu : 0xFFFFFFFFu) : 0;
            d[i * 3] = all; d[i * 3 + 1] = all; d[i * 3 + 2] = 0;
        }
        return 0;
    }
    case 126: return 0;                                     /* capset: accepted (nothing to drop here) */
    case 273: return 0;                                     /* set_robust_list */
    case 334: return -ENOSYS;                               /* rseq: optional */
    case 202: {                                             /* futex(uaddr, op, val, timeout, uaddr2, val3) */
        int op = (int)(a2 & 0x7F);                          /* without FUTEX_PRIVATE_FLAG / CLOCK_REALTIME */
        if (!uok(a1, 4, 0)) return -EFAULT;
        switch (op) {
        case 0: case 9: {                                   /* WAIT, WAIT_BITSET */
            uint32_t bits = op == 9 ? (uint32_t)a6 : ~0u;
            if (!bits) return -EINVAL;
            int64_t limit = -1;                             /* ticks to wait, -1 = no limit */
            if (a4) {
                if (!uok(a4, 16, 0)) return -EFAULT;
                int64_t sec = ((int64_t *)a4)[0], nsec = ((int64_t *)a4)[1];
                int64_t t = sec * 100 + nsec / 10000000;
                if (op == 9) {                              /* absolute: CLOCK_REALTIME or CLOCK_MONOTONIC */
                    int64_t now = (a2 & 256) ? lx_now_cs()
                                             : (int64_t)g_kstate.uptime_ticks;
                    t -= now;
                }
                limit = t < 0 ? 0 : t;
            }
            uint64_t f = lx_cli();
            if (*(volatile uint32_t *)a1 != (uint32_t)a3) { lx_sti(f); return -EAGAIN; }
            int w = -1;
            for (int i = 0; i < LX_FUTEX_WAITERS; i++) if (!g_fw[i].tid) { w = i; break; }
            if (w < 0) { lx_sti(f); return -ENOMEM; }
            g_fw[w].tid = kthread_current_pid(); g_fw[w].space = L->space; g_fw[w].addr = a1;
            g_fw[w].bitset = bits; g_fw[w].woken = 0;
            lx_sti(f);
            int held = lx_release();
            uint64_t start = g_kstate.uptime_ticks;
            int64_t r = 0;
            if (L->trace) terminal_printf("[LXT] %u/%u: futex wait 0x%llx for %u\n", L->pid, kthread_current_pid(),
                                          (unsigned long long)a1, (unsigned)a3);
            for (;;) {
                f = lx_cli();
                if (g_fw[w].woken) { lx_sti(f); break; }
                /* The word changed without a wake reaching us: return (a
                 * spurious wake, which Linux allows and glibc re-checks)
                 * rather than sleep for ever - pthread_join of a thread
                 * that has ended must not hang on a missed wake. */
                if (uok(a1, 4, 0) && *(volatile uint32_t *)a1 != (uint32_t)a3) { lx_sti(f); break; }
                int64_t left = limit < 0 ? 50 : limit - (int64_t)(g_kstate.uptime_ticks - start);
                if (left <= 0) { lx_sti(f); r = -ETIMEDOUT_; break; }
                if (lx_signal_pending(L)) { lx_sti(f); r = -EINTR; break; }
                kthread_sleep((uint32_t)(left > 50 ? 50 : left));   /* interrupts stay off until we sleep: no lost wake */
                lx_sti(f);
                if (!proc_exists(L->pid)) break;            /* the program ended under us */
            }
            g_fw[w].tid = 0;
            lx_reacquire(held);
            return r;
        }
        case 1: case 10:                                    /* WAKE, WAKE_BITSET */
            return futex_wake(L->space, a1, (int)a3, op == 10 ? (uint32_t)a6 : ~0u);
        case 3: case 4: {                                   /* REQUEUE, CMP_REQUEUE */
            if (op == 4 && *(volatile uint32_t *)a1 != (uint32_t)a6) return -EAGAIN;
            int woke = futex_wake(L->space, a1, (int)a3, ~0u);
            int moved = 0, max = (int)(uint32_t)a4;
            uint64_t f = lx_cli();
            for (int i = 0; i < LX_FUTEX_WAITERS && moved < max; i++)
                if (g_fw[i].tid && !g_fw[i].woken && g_fw[i].space == L->space && g_fw[i].addr == a1) { g_fw[i].addr = a5; moved++; }
            lx_sti(f);
            return woke + moved;
        }
        case 5: {                                           /* WAKE_OP */
            if (!uok(a5, 4, 1)) return -EFAULT;
            uint32_t v3 = (uint32_t)a6, opn = (v3 >> 28) & 7, cmp = (v3 >> 24) & 15;
            uint32_t oparg = (v3 >> 12) & 0xFFF, cmparg = v3 & 0xFFF;
            if (opn & 8) oparg = 1u << oparg;
            uint64_t f = lx_cli();
            uint32_t old = *(volatile uint32_t *)a5, nv = old;
            switch (opn & 7) { case 0: nv = oparg; break; case 1: nv = old + oparg; break; case 2: nv = old | oparg; break;
                               case 3: nv = old & ~oparg; break; case 4: nv = old ^ oparg; break; }
            *(volatile uint32_t *)a5 = nv;
            lx_sti(f);
            int woke = futex_wake(L->space, a1, (int)a3, ~0u);
            int c = 0;
            switch (cmp) { case 0: c = old == cmparg; break; case 1: c = old != cmparg; break; case 2: c = (int)old < (int)cmparg; break;
                           case 3: c = (int)old <= (int)cmparg; break; case 4: c = (int)old > (int)cmparg; break; case 5: c = (int)old >= (int)cmparg; break; }
            if (c) woke += futex_wake(L->space, a5, (int)(uint32_t)a4, ~0u);
            return woke;
        }
        default: return -ENOSYS;                            /* priority-inheritance locks */
        }
    }
    case 204: {                                             /* sched_getaffinity */
        uint64_t mask = 1;
        if (a2 < 8) return -EINVAL;
        int64_t r = copy_out(a3, &mask, 8);
        return r ? r : 8;
    }
    case 203: return 0;                                     /* sched_setaffinity */
    case 140: case 141: return 0;                           /* getpriority, setpriority */
    /* Scheduling policy: everything runs as SCHED_OTHER (0), at priority 0.
     * Firefox asks about its threads (sched_getparam, sched_getscheduler). */
    case 142: case 143:                                     /* sched_setparam, sched_getparam */
        if (!a2) return -EINVAL;
        if (!uok(a2, 4, nr == 143)) return -EFAULT;
        if (nr == 143) { *(int *)a2 = 0; return 0; }
        return *(const int *)a2 == 0 ? 0 : -EINVAL;
    case 144: {                                             /* sched_setscheduler */
        int pol = (int)a2 & ~0x40000000;                    /* SCHED_RESET_ON_FORK */
        if (pol == 0 || pol == 3 || pol == 5) return 0;     /* OTHER, BATCH, IDLE */
        return pol == 1 || pol == 2 ? -EPERM : -EINVAL;     /* FIFO, RR: real time is not offered */
    }
    case 145: return 0;                                     /* sched_getscheduler: SCHED_OTHER */
    case 314: {                                             /* sched_setattr(pid, attr, flags) */
        uint32_t pid = (uint32_t)a1;
        if (a3 != 0) return -EINVAL;
        if (pid && pid != L->pid) return proc_lx(pid) ? -EPERM : -ESRCH_;
        if (!uok(a2, 48, 0)) return -EFAULT;
        lx_sched_attr_t attr;
        memset(&attr, 0, sizeof(attr));
        memcpy(&attr, (const void *)a2, 48);
        if (attr.size < 48 || attr.size > sizeof(attr)) return -E2BIG_;
        if (attr.size > 48) {
            if (!uok(a2, attr.size, 0)) return -EFAULT;
            memcpy((uint8_t *)&attr + 48, (const uint8_t *)a2 + 48, attr.size - 48);
        }
        if (attr.policy != 0 && attr.policy != 3 && attr.policy != 5) return -EOPNOTSUPP;
        if ((attr.flags & ~1ULL) || attr.priority || attr.runtime || attr.deadline || attr.period)
            return -EOPNOTSUPP;
        return 0;                                           /* OTHER/BATCH/IDLE share the OS scheduler */
    }
    case 315: {                                             /* sched_getattr(pid, attr, size, flags) */
        uint32_t pid = (uint32_t)a1;
        if (a4 != 0) return -EINVAL;
        if (pid && pid != L->pid) return proc_lx(pid) ? -EPERM : -ESRCH_;
        if (a3 < 48) return -E2BIG_;
        if (a3 > 4096) return -E2BIG_;
        size_t copy = a3 < sizeof(lx_sched_attr_t) ? (size_t)a3 : sizeof(lx_sched_attr_t);
        if (!uok(a2, copy, 1)) return -EFAULT;
        lx_sched_attr_t attr;
        memset(&attr, 0, sizeof(attr));
        attr.size = sizeof(attr);
        return copy_out(a2, &attr, copy);
    }
    case 146: return (a1 == 1 || a1 == 2) ? 99 : (a1 == 0 || a1 == 3 || a1 == 5) ? 0 : -EINVAL;   /* sched_get_priority_max */
    case 147: return (a1 == 1 || a1 == 2) ? 1 : (a1 == 0 || a1 == 3 || a1 == 5) ? 0 : -EINVAL;    /* sched_get_priority_min */
    case 318: {                                             /* getrandom */
        if (!uok(a1, a2, 1)) return -EFAULT;
        crypto_random((void *)a1, (size_t)a2);
        return (int64_t)a2;
    }
    case 7: case 271: {                                     /* poll, ppoll */
        /* Files, pipes and the terminal are always ready; a socket is ready
         * to read when data (or the end of it) has arrived. Waits up to the
         * timeout for a socket, in 10 ms steps. */
        if (a2 > LX_FDS || !uok(a1, a2 * 8, 1)) return -EFAULT;
        int64_t ms = -1;
        if (nr == 7) ms = (int64_t)(int32_t)a3;
        else if (a3 && uok(a3, 16, 0)) ms = ((int64_t *)a3)[0] * 1000 + ((int64_t *)a3)[1] / 1000000;
        uint64_t start = g_kstate.uptime_ticks;
        for (;;) {
            int64_t ready = 0;
            for (uint64_t i = 0; i < a2; i++) {
                int32_t pfd = *(int32_t *)(a1 + i * 8);
                int16_t ev = *(int16_t *)(a1 + i * 8 + 4), rev = 0;
                if (pfd < 0) { *(int16_t *)(a1 + i * 8 + 6) = 0; continue; }
                rev = (int16_t)fd_ready(L, pfd, (uint16_t)ev, 0);
                *(int16_t *)(a1 + i * 8 + 6) = rev;
                if (rev) ready++;
            }
            if (ready || ms == 0) return ready;
            if (ms > 0 && (int64_t)(g_kstate.uptime_ticks - start) * 10 >= ms) return 0;
            if (lx_signal_pending(L)) return -EINTR;
            lx_sleep(1);
        }
    }
    case 61: case 247: {                                    /* wait4, waitid */
        /* wait4(pid, *status, options, *rusage); waitid(idtype, id, *info, options) */
        int32_t want = nr == 61 ? (int32_t)(int64_t)a1 : (a1 == 0 ? -1 : (int32_t)(int64_t)a2);
        int nohang = (int)(nr == 61 ? a3 : a4) & 1;
        if (nr == 247 && (a4 & 0x01000000)) nohang |= PROC_WAIT_PEEK;   /* WNOWAIT: Go waits so, then calls wait4 */
        uint32_t cpid = 0; int code = 0;
        int r = LX_WAIT(proc_wait_child(L->pid, want, nohang, &cpid, &code));
        if (r < 0 && L->nthreads)                           /* a child started by another thread */
            r = LX_WAIT(proc_wait_child(kthread_current_pid(), want, nohang, &cpid, &code));
        if (r < 0) return -ECHILD;
        if (r == 0) return 0;                               /* WNOHANG: nothing ready */
        int wstatus = (code >= 128 && code < 256) ? ((code - 128) & 0x7F)   /* killed by a signal */
                                                  : ((code & 0xFF) << 8);   /* exited(code) */
        if (nr == 61) { if (a2 && uok(a2, 4, 1)) *(int *)a2 = wstatus; return cpid; }
        if (a3 && uok(a3, 128, 1)) {                        /* waitid: siginfo_t */
            memset((void *)a3, 0, 128);
            ((int *)a3)[0] = 17;                            /* si_signo = SIGCHLD */
            ((int *)a3)[2] = (code >= 128 && code < 256) ? 2 : 1;   /* CLD_KILLED : CLD_EXITED */
            ((int *)a3)[4] = (int)cpid;                     /* si_pid */
            ((int *)a3)[6] = (code >= 128 && code < 256) ? (code - 128) & 0x7F : code & 0xFF;
        }
        return 0;
    }
    case 41: {                                              /* socket(domain, type, protocol) */
        int type = (int)(a2 & 0xF);
        if (a1 == 1) {                                      /* AF_UNIX: stream or seqpacket (as a stream) */
            if (type != 1 && type != 5) return -EPROTONOSUPPORT_;
            int fd = fd_alloc(L, 0);
            if (fd < 0) return fd;
            lx_fd_t *f = &L->fd[fd];
            memset(f, 0, sizeof(*f));
            f->type = FD_SOCK;
            f->unix_s = 1;
            f->pipe = f->pipe2 = -1;
            f->sock = -1;
            f->flags = (a2 & 0x800) ? 0x802 : 0x2;
            f->cloexec = (a2 & 0x80000) != 0;
            return fd;
        }
        if (a1 != 2 || (type != 1 && type != 2)) return -EAFNOSUPPORT;   /* IPv4 TCP / UDP (and AF_UNIX above) */
        int fd = fd_alloc(L, 0);
        if (fd < 0) return fd;
        lx_fd_t *f = &L->fd[fd];
        memset(f, 0, sizeof(*f));
        f->type = FD_SOCK;
        f->pipe = -1;
        f->sock = -1;
        f->sock_dgram = type == 2;
        f->flags = (a2 & 0x800) ? 0x802 : 0x2;              /* O_NONBLOCK, O_RDWR */
        f->cloexec = (a2 & 0x80000) != 0;
        if (f->sock_dgram) {
            f->sock = udp_open();
            if (f->sock < 0) { memset(f, 0, sizeof(*f)); return -ENOMEM; }
            g_sock_refs[sock_slot(f)] = 1;
        }
        return fd;
    }
    case 42: {                                              /* connect */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return -EBADF;
        lx_fd_t *f = &L->fd[a1];
        if (f->unix_s) {                                    /* a local server by path or abstract name */
            char key[112];
            int e = sa_un(L, a2, a3, key, sizeof(key));
            if (e) return e;
            lx_listener_t *ls = listener_unix(key);
            if (!ls) {
                if (key[0] == '@') return -ECONNREFUSED;
                char jk[256];
                lx_path(L, -100, key, jk);
                return vfs_exists(jk) ? -ECONNREFUSED : -ENOENT;
            }
            if (ls->count >= LX_BACKLOG) return -EAGAIN;
            int up = pipe_new(), down = up >= 0 ? pipe_new() : -1;
            if (up < 0 || down < 0) { if (up >= 0) { pipe_unref_one(up, 0); pipe_unref_one(up, 1); } return -ENFILE; }
            int slot = (ls->head + ls->count) % LX_BACKLOG;
            ls->q_rd[slot] = up; ls->q_wr[slot] = down; ls->q_port[slot] = 0;
            ls->count++;
            int flags = f->flags, clo = f->cloexec;
            *f = (lx_fd_t){ .type = FD_SPAIR, .pipe = down, .pipe2 = up, .flags = flags, .cloexec = clo, .sock = -1, .unix_s = 1 };
            snprintf(f->path, sizeof(f->path), "%s", key);  /* the peer, for getpeername */
            return 0;
        }
        uint32_t ip; uint16_t port;
        int e = sa_in(a2, a3, &ip, &port);
        if (e) return e;
        f->sock_ip = ip; f->sock_port = port;
        if (f->sock_dgram) return 0;                        /* UDP: just the default peer */
        if ((ip >> 24) == 127) {                            /* 127.x.x.x: a local server, or nobody */
            lx_listener_t *ls = listener_on(port);
            if (!ls) return -ECONNREFUSED;
            if (ls->count >= LX_BACKLOG) return -EAGAIN;
            int up = pipe_new(), down = up >= 0 ? pipe_new() : -1;    /* client->server, server->client */
            if (up < 0 || down < 0) { if (up >= 0) { pipe_unref_one(up, 0); pipe_unref_one(up, 1); } return -ENFILE; }
            uint16_t myport = g_lport_next++;
            if (g_lport_next < 40000) g_lport_next = 40000;
            int slot = (ls->head + ls->count) % LX_BACKLOG;
            ls->q_rd[slot] = up; ls->q_wr[slot] = down; ls->q_port[slot] = myport;
            ls->count++;
            int flags = f->flags, clo = f->cloexec;
            *f = (lx_fd_t){ .type = FD_SPAIR, .pipe = down, .pipe2 = up, .flags = flags, .cloexec = clo, .sock = -1,
                            .sock_ip = ip, .sock_port = port, .bound_port = myport };
            return 0;
        }
        if (f->sock >= 0) return -EISCONN_;
        if (net_is_offline()) return -ENETUNREACH;
        int id = LX_WAIT(tcp_connect(ip, port));
        if (id < 0) return -ECONNREFUSED;
        f->sock = id;
        g_sock_refs[sock_slot(f)] = 1;
        return 0;
    }
    case 44: {                                              /* sendto(fd, buf, len, flags, addr, alen) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return a1 < LX_FDS && L->fd[a1].type ? fd_write(L, (int)a1, (const void *)a2, a3, -1) : -EBADF;
        if (!uok(a2, a3, 0)) return -EFAULT;
        uint32_t ip = 0; uint16_t port = 0;
        if (a5) { int e = sa_in(a5, a6, &ip, &port); if (e) return e; }
        return sock_send(&L->fd[a1], (const void *)a2, a3, ip, port);
    }
    case 45: {                                              /* recvfrom(fd, buf, len, flags, addr, alen) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return a1 < LX_FDS && L->fd[a1].type ? fd_read(L, (int)a1, (void *)a2, a3, -1) : -EBADF;
        if (!uok(a2, a3, 1)) return -EFAULT;
        uint32_t ip = 0; uint16_t port = 0;
        lx_fd_t *f = &L->fd[a1];
        int saved = f->flags;
        if (a4 & 0x40) f->flags |= 0x800;                   /* MSG_DONTWAIT */
        int64_t r = sock_recv(f, (void *)a2, a3, &ip, &port);
        f->flags = saved;
        if (r >= 0) sa_out(a5, a6, ip, port);
        return r;
    }
    case 46: case 47: {                                     /* sendmsg, recvmsg: msghdr with an iovec */
        if (a1 < LX_FDS && L->fd[a1].type == FD_SPAIR) {    /* local connection / socketpair: like writev / readv */
            if (!uok(a2, 56, 1)) return -EFAULT;
            uint64_t *m = (uint64_t *)a2, iov = m[2], niov = m[3];
            if (niov > 1024 || !uok(iov, niov * 16, 0)) return -EFAULT;
            lx_fd_t *sf = &L->fd[a1];
            if (nr == 46 && m[4] && m[5] >= 16 && sf->pipe2 >= 0) {     /* SCM_RIGHTS: descriptors travel with this message */
                if (!uok(m[4], m[5], 0)) return -EFAULT;
                for (uint64_t o = 0; o + 16 <= m[5];) {
                    const uint8_t *c = (const uint8_t *)m[4] + o;
                    uint64_t clen = *(const uint64_t *)c;
                    int level = *(const int *)(c + 8), type = *(const int *)(c + 12);
                    if (clen < 16 || o + clen > m[5]) break;
                    if (level == 1 && type == 1) {
                        int nfd = (int)((clen - 16) / 4);
                        for (int k = 0; k < nfd; k++) {
                            int pfd = ((const int *)(c + 16))[k];
                            if (pfd < 0 || pfd >= LX_FDS || L->fd[pfd].type == FD_FREE) return -EBADF;
                        }
                        for (int k = 0; k < nfd; k++) {
                            int pfd = ((const int *)(c + 16))[k];
                            uint64_t fl = lx_cli();
                            int slot = -1;
                            for (int q = 0; q < LX_INFLIGHT && slot < 0; q++) if (!g_infl[q].used) slot = q;
                            if (slot >= 0) {
                                g_infl[slot].used = 1;
                                g_infl[slot].pipe = sf->pipe2;
                                g_infl[slot].pos = g_pipe[sf->pipe2].wtotal;
                                fd_copy(&g_infl[slot].fd, &L->fd[pfd]);     /* its own reference while in flight */
                                g_infl[slot].fd.cloexec = 0;
                            }
                            lx_sti(fl);
                            if (slot < 0) return -ETOOMANYREFS_;
                        }
                    }
                    o += (clen + 7) & ~7ULL;
                }
            }
            int64_t total = 0;
            for (uint64_t i = 0; i < niov; i++) {
                uint64_t b = ((uint64_t *)iov)[i * 2], l = ((uint64_t *)iov)[i * 2 + 1];
                if (!l) continue;
                if (!uok(b, l, nr == 47)) return -EFAULT;
                int64_t r = nr == 46 ? fd_write(L, (int)a1, (void *)b, l, -1) : fd_read(L, (int)a1, (void *)b, l, -1);
                if (r < 0) return total ? total : r;
                total += r;
                if (nr == 47 || (uint64_t)r < l) break;     /* one read is a full recvmsg */
            }
            if (nr == 47) {
                /* descriptors that came with the bytes read so far */
                uint64_t cap = m[4] && uok(m[4], m[5], 1) ? m[5] : 0, used = 0;
                uint32_t mflags = 0;
                int pipe = L->fd[a1].pipe;
                uint64_t upto = pipe >= 0 ? g_pipe[pipe].rtotal : 0;
                int nfd = 0;
                for (int q = 0; q < LX_INFLIGHT; q++) {
                    if (!g_infl[q].used || g_infl[q].pipe != pipe || g_infl[q].pos >= upto) continue;
                    lx_fd_t pf = g_infl[q].fd;
                    g_infl[q].used = 0;
                    int nf = 16 + (uint64_t)(nfd + 1) * 4 <= cap ? fd_alloc(L, 0) : -1;
                    if (nf < 0) { fd_drop(&pf); mflags |= 0x8; continue; }        /* MSG_CTRUNC: no room, it is closed */
                    L->fd[nf] = pf;
                    L->fd[nf].cloexec = (a3 & 0x40000000) != 0;                /* MSG_CMSG_CLOEXEC */
                    ((int *)((uint8_t *)m[4] + 16))[nfd++] = nf;
                }
                if (nfd) {
                    uint8_t *c = (uint8_t *)m[4];
                    *(uint64_t *)c = 16 + (uint64_t)nfd * 4;
                    *(int *)(c + 8) = 1;                    /* SOL_SOCKET */
                    *(int *)(c + 12) = 1;                   /* SCM_RIGHTS */
                    used = (16 + (uint64_t)nfd * 4 + 7) & ~7ULL;
                    if (used > cap) used = cap;
                }
                m[1] = 0; m[5] = used; ((uint32_t *)a2)[12] = mflags;
            }
            return total;
        }
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return -EBADF;
        if (!uok(a2, 56, 1)) return -EFAULT;
        uint64_t *m = (uint64_t *)a2;                       /* name, namelen, iov, iovlen, control, controllen, flags */
        uint64_t iov = m[2], niov = m[3];
        if (niov > 64 || !uok(iov, niov * 16, 0)) return -EFAULT;
        lx_fd_t *f = &L->fd[a1];
        if (nr == 46) {
            uint32_t ip = 0; uint16_t port = 0;
            if (m[0]) { int e = sa_in(m[0], (uint32_t)m[1], &ip, &port); if (e) return e; }
            /* a datagram must go out as one packet: gather the pieces first */
            uint8_t gather[1500];
            size_t total = 0;
            for (uint64_t i = 0; i < niov; i++) {
                uint64_t b = ((uint64_t *)iov)[i * 2], l = ((uint64_t *)iov)[i * 2 + 1];
                if (!l) continue;
                if (!uok(b, l, 0)) return -EFAULT;
                if (f->sock_dgram) { if (total + l > sizeof(gather)) return -EMSGSIZE_; memcpy(gather + total, (void *)b, l); total += l; }
                else { int64_t r = sock_send(f, (void *)b, l, 0, 0); if (r < 0) return total ? (int64_t)total : r; total += l; }
            }
            if (f->sock_dgram) return sock_send(f, gather, total, ip, port);
            return (int64_t)total;
        }
        /* recvmsg: one read into the first non-empty buffer is enough for the
         * programs that use it (resolvers, TLS libraries) */
        for (uint64_t i = 0; i < niov; i++) {
            uint64_t b = ((uint64_t *)iov)[i * 2], l = ((uint64_t *)iov)[i * 2 + 1];
            if (!l) continue;
            if (!uok(b, l, 1)) return -EFAULT;
            uint32_t ip = 0; uint16_t port = 0;
            int saved = f->flags;
            if (a3 & 0x40) f->flags |= 0x800;
            int64_t r = sock_recv(f, (void *)b, l, &ip, &port);
            f->flags = saved;
            if (r >= 0 && m[0]) { uint32_t nl = (uint32_t)m[1]; sa_out(m[0], (uint64_t)&nl, ip, port); m[1] = nl; }
            m[5] = 0;                                       /* no control data */
            ((uint32_t *)a2)[12] = 0;                       /* msg_flags */
            return r;
        }
        return 0;
    }
    case 307: {                                             /* sendmmsg(fd, msgvec, vlen, flags) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return -EBADF;
        if (a3 > 16 || !uok(a2, a3 * 64, 1)) return -EFAULT;
        int sent = 0;
        for (uint64_t k = 0; k < a3; k++) {
            int64_t r = lx_syscall(L, 46, a1, a2 + k * 64, a4, 0, 0, 0);
            if (r < 0) return sent ? sent : r;
            ((uint32_t *)(a2 + k * 64))[14] = (uint32_t)r;  /* msg_len */
            sent++;
        }
        return sent;
    }
    case 27: {                                              /* mincore: every mapped page counts as in memory */
        uint64_t pages = (a2 + 4095) / 4096;
        if (a1 & 0xFFF) return -EINVAL;
        /* unmapped -> ENOMEM, like Linux: grep's libsigsegv walks down from
         * the stack with mincore until it fails, forever if it never does */
        if (!pages || !vm_user_range_ok(proc_current_space(), a1, pages * 4096, 0)) return -ENOMEM;
        if (pages > (1u << 20) || !uok(a3, pages, 1)) return -EFAULT;
        memset((void *)a3, 1, pages);
        return 0;
    }
    case 73:                                                /* flock: advisory, always granted */
        return a1 < LX_FDS && L->fd[a1].type != FD_FREE ? 0 : -EBADF;
    case 53: {                                              /* socketpair(AF_UNIX, type, 0, sv[2]) */
        if (a1 != 1) return -EAFNOSUPPORT;
        if (!uok(a4, 8, 1)) return -EFAULT;
        int fa = fd_alloc(L, 0);
        if (fa < 0) return fa;
        L->fd[fa].type = FD_SPAIR;                          /* reserve the slot */
        int fb = fd_alloc(L, 0);
        if (fb < 0) { L->fd[fa].type = FD_FREE; return -EMFILE; }
        int p1 = pipe_new(), p2 = p1 >= 0 ? pipe_new() : -1;
        if (p1 < 0 || p2 < 0) {
            L->fd[fa].type = FD_FREE;
            if (p1 >= 0) { pipe_unref_one(p1, 0); pipe_unref_one(p1, 1); }
            return -ENFILE;
        }
        int nonblk = (a2 & 0x800) ? 0x800 : 0, clo = (a2 & 0x80000) ? 1 : 0;
        L->fd[fa] = (lx_fd_t){ .type = FD_SPAIR, .pipe = p1, .pipe2 = p2, .cloexec = clo, .flags = nonblk | 2, .sock = -1, .unix_s = 1 };
        L->fd[fb] = (lx_fd_t){ .type = FD_SPAIR, .pipe = p2, .pipe2 = p1, .cloexec = clo, .flags = nonblk | 2, .sock = -1, .unix_s = 1 };
        ((int *)a4)[0] = fa;
        ((int *)a4)[1] = fb;
        return 0;
    }
    case 48: return a1 < LX_FDS && (L->fd[a1].type == FD_SOCK || L->fd[a1].type == FD_SPAIR) ? 0 : -EBADF;    /* shutdown */
    case 49: {                                              /* bind(fd, addr, len) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return -EBADF;
        if (L->fd[a1].unix_s) {
            char key[112];
            int e = sa_un(L, a2, a3, key, sizeof(key));
            if (e) return e;
            if (listener_unix(key)) return -EADDRINUSE_;
            if (key[0] != '@') {                            /* a socket file shows at its path */
                char jk[256];
                lx_path(L, -100, key, jk);
                if (vfs_exists(jk) || vfs_is_dir(jk)) return -EADDRINUSE_;
                vfs_write_file(jk, "", 0);
                perm_mark_socket(L, jk);                    /* stat says S_IFSOCK: a server left behind is recognised and cleared */
            }
            snprintf(L->fd[a1].path, sizeof(L->fd[a1].path), "%s", key);
            return 0;
        }
        uint32_t ip; uint16_t port;
        int e = sa_in(a2, a3, &ip, &port);
        if (e) return e;
        if (!port) { port = g_lport_next++; if (g_lport_next < 40000) g_lport_next = 40000; }
        if (!L->fd[a1].sock_dgram && listener_on(port)) return -EADDRINUSE_;
        L->fd[a1].bound_port = port;
        return 0;
    }
    case 50: {                                              /* listen: local (127.0.0.1) connections */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK || L->fd[a1].sock_dgram) return -EBADF;
        lx_fd_t *f = &L->fd[a1];
        if (f->listener) return 0;
        if (f->unix_s) {
            if (!f->path[0]) snprintf(f->path, sizeof(f->path), "@kryzen-%u-%d", L->pid, (int)a1);   /* autobind */
            if (listener_unix(f->path)) return -EADDRINUSE_;
            for (int i = 0; i < LX_LISTENERS; i++) {
                if (g_lsn[i].used) continue;
                memset(&g_lsn[i], 0, sizeof(g_lsn[i]));
                g_lsn[i].used = 1;
                g_lsn[i].refs = 1;
                snprintf(g_lsn[i].upath, sizeof(g_lsn[i].upath), "%s", f->path);
                f->listener = i + 1;
                return 0;
            }
            return -ENOMEM;
        }
        if (!f->bound_port) { f->bound_port = g_lport_next++; if (g_lport_next < 40000) g_lport_next = 40000; }
        if (listener_on(f->bound_port)) return -EADDRINUSE_;
        for (int i = 0; i < LX_LISTENERS; i++) {
            if (g_lsn[i].used) continue;
            memset(&g_lsn[i], 0, sizeof(g_lsn[i]));
            g_lsn[i].used = 1;
            g_lsn[i].refs = 1;
            g_lsn[i].port = f->bound_port;
            f->listener = i + 1;
            return 0;
        }
        return -ENOMEM;
    }
    case 43: case 288: {                                    /* accept, accept4(fd, addr, len, flags) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return -EBADF;
        lx_fd_t *f = &L->fd[a1];
        if (!f->listener) return -EINVAL;
        lx_listener_t *ls = &g_lsn[f->listener - 1];
        while (!ls->count) {
            if (f->flags & 0x800) return -EAGAIN;
            if (lx_signal_pending(L)) return -EINTR;
            lx_sleep(1);
            if (L->fd[a1].type != FD_SOCK || !L->fd[a1].listener) return -EBADF;   /* closed meanwhile */
        }
        int nfd = fd_alloc(L, 0);
        if (nfd < 0) return nfd;
        int h = ls->head;
        int flags = nr == 288 ? (int)a4 : 0;
        L->fd[nfd] = (lx_fd_t){ .type = FD_SPAIR, .pipe = ls->q_rd[h], .pipe2 = ls->q_wr[h], .sock = -1,
                                .flags = (flags & 0x800) | 2, .cloexec = (flags & 0x80000) != 0,
                                .sock_ip = 0x7F000001, .sock_port = ls->q_port[h], .bound_port = ls->port,
                                .unix_s = ls->upath[0] != 0 };
        ls->head = (h + 1) % LX_BACKLOG;
        ls->count--;
        if (ls->upath[0]) sa_out_un(a2, a3, "");           /* AF_UNIX clients are unnamed */
        else sa_out(a2, a3, 0x7F000001, L->fd[nfd].sock_port);
        return nfd;
    }
    case 51: case 52: {                                     /* getsockname, getpeername */
        if (a1 < LX_FDS && L->fd[a1].unix_s && (L->fd[a1].type == FD_SPAIR || L->fd[a1].type == FD_SOCK)) {
            lx_fd_t *f = &L->fd[a1];
            /* a server's own name, or a client's peer; the other ends are unnamed */
            int named = f->type == FD_SOCK ? nr == 51 : nr == 52;
            sa_out_un(a2, a3, named ? f->path : "");
            return 0;
        }
        if (a1 < LX_FDS && L->fd[a1].type == FD_SPAIR) {    /* a local connection (or socketpair) */
            lx_fd_t *f = &L->fd[a1];
            if (nr == 51) sa_out(a2, a3, 0x7F000001, f->bound_port);
            else { if (!f->sock_ip) return -ENOTCONN; sa_out(a2, a3, f->sock_ip, f->sock_port); }
            return 0;
        }
        if (a1 < LX_FDS && L->fd[a1].type == FD_SOCK && nr == 51 && L->fd[a1].bound_port) {
            sa_out(a2, a3, L->fd[a1].listener ? 0x7F000001 : 0, L->fd[a1].bound_port);
            return 0;
        }
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return -EBADF;
        net_info_t ni;
        net_get_info(&ni);
        if (nr == 51) sa_out(a2, a3, ni.ip, 0);
        else { if (!L->fd[a1].sock_ip) return -ENOTCONN; sa_out(a2, a3, L->fd[a1].sock_ip, L->fd[a1].sock_port); }
        return 0;
    }
    case 54: return a1 < LX_FDS && (L->fd[a1].type == FD_SOCK || L->fd[a1].type == FD_SPAIR) ? 0 : -EBADF;    /* setsockopt: accepted */
    case 55: {                                              /* getsockopt(fd, level, name, val, len) */
        if (a1 >= LX_FDS || L->fd[a1].type != FD_SOCK) return -EBADF;
        if (!a4 || !a5 || !uok(a5, 4, 1) || !uok(a4, 4, 1)) return -EFAULT;
        int v = 0;
        if (a2 == 1 && a3 == 3) v = L->fd[a1].sock_dgram ? 2 : 1;            /* SO_TYPE */
        else if (a2 == 1 && (a3 == 7 || a3 == 8)) v = 65536;                  /* SO_SNDBUF / SO_RCVBUF */
        *(int *)a4 = v;                                     /* SO_ERROR and the rest: 0 */
        *(uint32_t *)a5 = 4;
        return 0;
    }
    case 57: return lx_fork(L);                             /* fork */
    case 58: return lx_fork(L);                             /* vfork: a full copy is a valid vfork */
    case 56:                                                /* clone(flags, stack, ptid, ctid, tls) */
        if ((a1 & 0x10100) == 0x10100) return lx_clone_thread(L, a1, a2, a3, a4, a5);   /* CLONE_VM|CLONE_THREAD */
        return lx_fork_stack(L, (a1 & 0x100) ? a2 : 0); /* fork, or vfork-style (posix_spawn): a full copy */
    case 435: return -ENOSYS;                               /* clone3: glibc falls back to clone */
    case 59: return lx_execve(L, a1, a2, a3);               /* execve */
    case 322: return lx_execve(L, a2, a3, a4);              /* execveat(dirfd, path, argv, envp, flags) */
    case 436: return 0;                                     /* close_range */
    case 332: {                                             /* statx(dirfd, path, flags, mask, buf) */
        if (ustr(lp, sizeof(lp), a2)) return -EFAULT;
        int64_t r;
        const char *t;
        if (!lp[0] && (a3 & 0x1000)) r = (int)a1 == -100 ? stat_path(L, L->cwd, 0, &st) : stat_fd(L, (int)a1, &st);
        else if ((a3 & 0x100) && (t = lx_is_link(L, (int)a1, lp, jp2))) { stat_link(jp2, t, &st); r = 0; }
        else { int sp = lx_path(L, (int)a1, lp, jp); r = stat_path(L, jp, sp, &st); }
        if (r) return r;
        uint8_t sx[256];
        memset(sx, 0, sizeof(sx));
        uint32_t mask = 0x7FF, blksize = (uint32_t)st.blksize, nlink = (uint32_t)st.nlink;   /* STATX_BASIC_STATS */
        uint16_t mode = (uint16_t)st.mode;
        memcpy(sx + 0, &mask, 4);
        memcpy(sx + 4, &blksize, 4);
        memcpy(sx + 16, &nlink, 4);
        uint32_t suid = st.uid, sgid = st.gid;
        memcpy(sx + 20, &suid, 4);
        memcpy(sx + 24, &sgid, 4);
        memcpy(sx + 28, &mode, 2);
        memcpy(sx + 32, &st.ino, 8);
        memcpy(sx + 40, &st.size, 8);
        memcpy(sx + 48, &st.blocks, 8);
        int64_t tm = (int64_t)st.mtime;
        memcpy(sx + 64, &tm, 8);                            /* atime */
        memcpy(sx + 96, &tm, 8);                            /* ctime */
        memcpy(sx + 112, &tm, 8);                           /* mtime */
        uint32_t rmaj = (uint32_t)(st.rdev >> 8), rmin = (uint32_t)(st.rdev & 0xFF), dmaj = 8, dmin = 1;
        memcpy(sx + 128, &rmaj, 4); memcpy(sx + 132, &rmin, 4);
        memcpy(sx + 136, &dmaj, 4); memcpy(sx + 140, &dmin, 4);
        return copy_out(a5, sx, sizeof(sx));
    }
    case 221: return 0;                                     /* fadvise64: advice only */
    case 191: case 192: case 193: return -95;               /* getxattr ...: EOPNOTSUPP (no extended attributes) */
    case 194: case 195: case 196: return 0;                 /* listxattr ...: none */
    case 188: case 189: case 190: return -95;               /* setxattr ... */
    case 324: return -ENOSYS;                               /* membarrier */
    case 157: return 0;                                     /* prctl */
    case 22: case 293: {                                    /* pipe, pipe2 */
        if (!uok(a1, 8, 1)) return -EFAULT;
        int flags = nr == 293 ? (int)a2 : 0;
        int rfd = fd_alloc(L, 0);
        if (rfd < 0) return rfd;
        L->fd[rfd].type = FD_PIPE;                           /* reserve it so the write end gets a different slot */
        int wfd = fd_alloc(L, 0);
        if (wfd < 0) { L->fd[rfd].type = FD_FREE; return -EMFILE; }
        int pi = pipe_new();
        if (pi < 0) { L->fd[rfd].type = FD_FREE; return -ENFILE; }
        int nonblk = flags & 0x800, clo = (flags & 0x80000) ? 1 : 0;
        L->fd[rfd] = (lx_fd_t){ .type = FD_PIPE, .pipe = pi, .pipe_wr = 0, .cloexec = clo, .flags = nonblk };
        L->fd[wfd] = (lx_fd_t){ .type = FD_PIPE, .pipe = pi, .pipe_wr = 1, .cloexec = clo, .flags = nonblk | 1 };   /* O_WRONLY */
        ((int *)a1)[0] = rfd;
        ((int *)a1)[1] = wfd;
        return 0;
    }
    default:
        return unsupported(L, nr);
    }
    (void)a5; (void)a6;
}

/* The Linux root: folders and the few /etc files programs read. */
/* Debian's standard users and groups (base-passwd), which package scripts
 * take for granted (tor's postinst: chown debian-tor:adm). Added to existing
 * Linux roots too, skipping any name or number already in use. */
static const char *const g_std_groups[] = {
    "root:x:0:", "daemon:x:1:", "bin:x:2:", "sys:x:3:", "adm:x:4:", "tty:x:5:", "disk:x:6:", "lp:x:7:", "mail:x:8:",
    "news:x:9:", "uucp:x:10:", "man:x:12:", "proxy:x:13:", "kmem:x:15:", "dialout:x:20:", "fax:x:21:", "voice:x:22:",
    "cdrom:x:24:", "floppy:x:25:", "tape:x:26:", "sudo:x:27:", "audio:x:29:", "dip:x:30:", "www-data:x:33:",
    "backup:x:34:", "operator:x:37:", "list:x:38:", "irc:x:39:", "src:x:40:", "shadow:x:42:", "utmp:x:43:",
    "video:x:44:", "sasl:x:45:", "plugdev:x:46:", "staff:x:50:", "games:x:60:", "users:x:100:", "crontab:x:105:", "owner:x:1000:", "nogroup:x:65534:",
};
static const char *const g_std_users[] = {
    "root:x:0:0:root:/root:/bin/sh", "daemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin", "bin:x:2:2:bin:/bin:/usr/sbin/nologin",
    "sys:x:3:3:sys:/dev:/usr/sbin/nologin", "sync:x:4:65534:sync:/bin:/bin/sync", "games:x:5:60:games:/usr/games:/usr/sbin/nologin",
    "man:x:6:12:man:/var/cache/man:/usr/sbin/nologin", "lp:x:7:7:lp:/var/spool/lpd:/usr/sbin/nologin",
    "mail:x:8:8:mail:/var/mail:/usr/sbin/nologin", "news:x:9:9:news:/var/spool/news:/usr/sbin/nologin",
    "uucp:x:10:10:uucp:/var/spool/uucp:/usr/sbin/nologin", "proxy:x:13:13:proxy:/bin:/usr/sbin/nologin",
    "www-data:x:33:33:www-data:/var/www:/usr/sbin/nologin", "backup:x:34:34:backup:/var/backups:/usr/sbin/nologin",
    "list:x:38:38:Mailing List Manager:/var/list:/usr/sbin/nologin", "irc:x:39:39:ircd:/run/ircd:/usr/sbin/nologin",
    "nobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin",
    "owner:x:1000:1000:Kryzen OS owner:/home/owner:/bin/bash",     /* LINUX_OWNER_UID: desktop apps */
};

/* Is there a line starting "name:" (field 0), or with this number in field 2? */
static int id_db_has(const char *db, const char *name, size_t nl, const char *num, size_t numl)
{
    for (const char *line = db; *line;) {
        const char *eol = strchr(line, '\n');
        size_t ll = eol ? (size_t)(eol - line) : strlen(line);
        if (ll > nl && !strncmp(line, name, nl) && line[nl] == ':') return 1;
        if (num) {
            const char *f = line;
            for (int k = 0; k < 2 && f; k++) { f = memchr(f, ':', ll - (size_t)(f - line)); if (f) f++; }
            if (f && (size_t)(line + ll - f) >= numl && !strncmp(f, num, numl) && (f[numl] == ':' || f + numl == line + ll)) return 1;
        }
        if (!eol) break;
        line = eol + 1;
    }
    return 0;
}

static void id_db_fill(const char *file, const char *const *std, size_t n, const char *shadow_file, const char *shadow_fmt)
{
    static char db[32768], sh[32768];
    char p[128], sp[128];
    snprintf(p, sizeof(p), "%s%s", LX_ROOT, file);
    snprintf(sp, sizeof(sp), "%s%s", LX_ROOT, shadow_file);
    int len = vfs_read_file(p, db, sizeof(db) - 1);
    if (len < 0 || len >= (int)sizeof(db) - 2048) return;
    db[len] = 0;
    int slen = vfs_exists(sp) ? vfs_read_file(sp, sh, sizeof(sh) - 1) : -1;
    if (slen >= (int)sizeof(sh) - 2048) slen = -1;
    if (slen >= 0) sh[slen] = 0;
    int changed = 0, schanged = 0;
    for (size_t i = 0; i < n; i++) {
        const char *c1 = strchr(std[i], ':'), *c3 = strchr(strchr(c1 + 1, ':') + 1, ':');
        const char *num = strchr(c1 + 1, ':') + 1;
        size_t nl = (size_t)(c1 - std[i]), numl = (size_t)((c3 ? c3 : num + strlen(num)) - num);
        if (id_db_has(db, std[i], nl, num, numl)) continue;
        if (len && db[len - 1] != '\n') db[len++] = '\n';
        len += snprintf(db + len, sizeof(db) - (size_t)len, "%s\n", std[i]);
        changed = 1;
        if (slen >= 0 && !id_db_has(sh, std[i], nl, NULL, 0)) {
            if (slen && sh[slen - 1] != '\n') sh[slen++] = '\n';
            slen += snprintf(sh + slen, sizeof(sh) - (size_t)slen, shadow_fmt, (int)nl, std[i]);
            schanged = 1;
        }
    }
    if (changed) vfs_write_file(p, db, (size_t)len);
    if (schanged) vfs_write_file(sp, sh, (size_t)slen);
}

void linux_install_root(void)
{
    /* merged /usr: older roots had real /bin, /lib ... folders; move them */
    for (size_t i = 0; i < sizeof(g_usr_alias) / sizeof(g_usr_alias[0]); i++) {
        char from[96], to[96];
        snprintf(from, sizeof(from), "%s/%s", LX_ROOT, g_usr_alias[i]);
        snprintf(to, sizeof(to), "%s/usr/%s", LX_ROOT, g_usr_alias[i]);
        if (!vfs_is_dir(from)) continue;
        if (!vfs_exists(to)) { vfs_rename(from, to); continue; }
        static char listing[16384];
        vfs_list(from, listing, sizeof(listing));
        for (char *p = listing; *p;) {
            char *eol = strchr(p, '\n');
            if (!eol) eol = p + strlen(p);
            char *full = strchr(p, '/');
            if (full && full < eol && !strncmp(p, "[file]", 6)) {
                char src[256], dst[256];
                snprintf(src, sizeof(src), "%.*s", (int)(eol - full), full);
                snprintf(dst, sizeof(dst), "%s%s", to, src + strlen(from));
                if (!vfs_exists(dst)) vfs_rename(src, dst);
            }
            p = *eol ? eol + 1 : eol;
        }
        vfs_delete(from);
    }
    /* /tmp starts empty at every start, as it does on Linux (a tmpfs, or
     * cleaned at boot): what programs left there is from a session that is
     * over, and some of it misleads the next one (the lock and socket of an
     * X server, LibreOffice's single-instance pipe, half-written files). */
    if (vfs_is_dir(LX_ROOT "/tmp") && vfs_count_children(LX_ROOT "/tmp") > 0) {
        vfs_delete(LX_ROOT "/tmp");
        terminal_puts("[LINUX] /tmp emptied for the new session\n");
    }
    static const char *const dirs[] = { "", "/usr", "/usr/bin", "/usr/sbin", "/usr/lib", "/usr/lib64", "/usr/lib/x86_64-linux-gnu",
                                        "/usr/share", "/usr/local", "/usr/local/bin", "/usr/local/sbin", "/etc", "/etc/apt", "/etc/dpkg", "/etc/dpkg/dpkg.cfg.d",
                                        "/tmp", "/var", "/var/lib", "/var/lib/dpkg", "/var/lib/dpkg/info", "/var/cache", "/var/cache/apt",
                                        "/var/cache/apt/archives", "/var/lib/apt", "/var/lib/apt/lists", "/var/log", "/root", "/home", "/home/owner", "/opt",
                                        "/dev", "/dev/shm", "/proc" };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        char p[128];
        snprintf(p, sizeof(p), "%s%s", LX_ROOT, dirs[i]);
        if (!vfs_is_dir(p)) vfs_mkdir(p);
    }
    char host[64], hostfile[80];
    setting_get("device_name", host, sizeof(host));
    snprintf(hostfile, sizeof(hostfile), "%s\n", host[0] ? host : "Kryzen-PC");
    struct { const char *path, *text; } files[] = {
        { "/etc/passwd", "root:x:0:0:root:/root:/bin/sh\nnobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n" },
        { "/etc/group", "root:x:0:\nnogroup:x:65534:\n" },
        { "/etc/os-release", "PRETTY_NAME=\"Kryzen OS 2026 (Linux compatibility, Debian 12 packages)\"\n"
                             "NAME=\"Kryzen OS\"\nID=kryzen\nVERSION_ID=\"2026\"\nID_LIKE=debian\n"
                             "VERSION_CODENAME=bookworm\n" },
        { "/etc/debian_version", "12.0\n" },
        { "/etc/hostname", hostfile },
        { "/etc/hosts", "127.0.0.1 localhost\n" },
        { "/etc/resolv.conf", "nameserver 10.0.2.3\n" },
        { "/etc/nsswitch.conf", "passwd: files\ngroup: files\nhosts: files dns\n" },
        { "/etc/ld.so.conf", "/usr/local/lib\n/usr/lib/x86_64-linux-gnu\n" },
        /* like Debian's minimal images: no manuals, translations or docs */
        { "/etc/dpkg/dpkg.cfg.d/excludes", "# files dpkg does not unpack (remove a line to keep them)\n"
                                           "path-exclude=/usr/share/man/*\npath-exclude=/usr/share/info/*\n"
                                           "path-exclude=/usr/share/locale/*\npath-exclude=/usr/share/doc/*\n"
                                           "path-include=/usr/share/doc/*/copyright\npath-exclude=/usr/share/lintian/*\n"
                                           "path-exclude=/usr/share/groff/*\npath-exclude=/usr/share/linda/*\n" },
        { "/var/lib/dpkg/status", "" },
        /* no service manager here: packages must not start daemons on install
         * (Debian's container convention); tor is started by the browser */
        { "/usr/sbin/policy-rc.d", "#!/bin/sh\n# Kryzen OS: package services are not started automatically\nexit 101\n" },
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char p[128];
        snprintf(p, sizeof(p), "%s%s", LX_ROOT, files[i].path);
        if (!vfs_exists(p)) vfs_write_file(p, files[i].text, strlen(files[i].text));
    }
    {   /* kept current: rewritten at every start */
        static const char tb[] =
    "#!/bin/sh\n"
    "# Kryzen OS: downloads the official Tor Browser from torproject.org, checks\n"
    "# the Tor Project's signature against their signing key's fingerprint, and\n"
    "# unpacks it into /opt/tor-browser. Progress goes to /var/log/kryzen-tor-browser.log.\n"
    "LOG=/var/log/kryzen-tor-browser.log\n"
    "PROG=/var/log/kryzen-tor-progress\n"
    "FPR=EF6E286DDA85EA2A4BA7DE684E2C6E8793298290    # Tor Browser Developers (signing key)\n"
    "DIR=/var/cache/tor-browser\n"
    "say() { echo \"$*\"; echo \"$*\" >> \"$LOG\"; : > \"$PROG\"; }\n"
    "# the one line the Tor Browser window shows while a long download runs\n"
    "progress() { echo \"$*\" > \"$PROG\"; }\n"
    "fail() { say \"ERROR: $*\"; exit 1; }\n"
    "mkdir -p \"$DIR\" /opt /var/log\n"
    "cd \"$DIR\" || fail \"cannot use $DIR\"\n"
    "say \"Finding the newest Tor Browser at torproject.org\"\n"
    "curl -fsSL --retry 5 -o downloads.json https://aus1.torproject.org/torbrowser/update_3/release/downloads.json || fail \"torproject.org did not answer\"\n"
    "URL=$(grep -o 'https://[^\"]*/tor-browser-linux-x86_64-[0-9.]*\\.tar\\.xz' downloads.json | head -n 1)\n"
    "[ -n \"$URL\" ] || fail \"no Linux download listed by torproject.org\"\n"
    "FILE=${URL##*/}\n"
    "for f in tor-browser-linux-x86_64-*.tar.xz*; do case \"$f\" in \"$FILE\"*) ;; *) rm -f \"$f\" ;; esac; done\n"
    "if [ ! -s \"$FILE\" ]; then\n"
    "    say \"Downloading $FILE (about 150 MB)\"\n"
    "    TOTAL=$(curl -fsSLI \"$URL\" | tr -d '\\r' | sed -n 's/^[Cc]ontent-[Ll]ength: *//p' | tail -n 1)\n"
    "    case \"$TOTAL\" in ''|*[!0-9]*) TOTAL=0 ;; esac\n"
    "    rm -f dl.done\n"
    "    # the download runs on its own so its progress can be reported; -C - resumes a part file\n"
    "    ( curl -fL --retry 20 --retry-delay 3 -C - -o \"$FILE.part\" \"$URL\"; echo $? > dl.done ) &\n"
    "    while [ ! -f dl.done ]; do\n"
    "        HAVE=$(wc -c < \"$FILE.part\" 2>/dev/null) || HAVE=0\n"
    "        case \"$HAVE\" in ''|*[!0-9]*) HAVE=0 ;; esac\n"
    "        if [ \"$TOTAL\" -gt 0 ]; then\n"
    "            progress \"Downloading Tor Browser: $((HAVE/1048576)) MB of $((TOTAL/1048576)) MB ($((HAVE*100/TOTAL))%)\"\n"
    "        else\n"
    "            progress \"Downloading Tor Browser: $((HAVE/1048576)) MB so far\"\n"
    "        fi\n"
    "        sleep 5\n"
    "    done\n"
    "    RC=$(cat dl.done)\n"
    "    rm -f dl.done\n"
    "    [ \"$RC\" = 0 ] || fail \"the download stopped (curl $RC); start the install again and it carries on where it left off\"\n"
    "    mv \"$FILE.part\" \"$FILE\"\n"
    "fi\n"
    "say \"Checking the Tor Project's signature\"\n"
    "curl -fsSL --retry 5 -o \"$FILE.asc\" \"$URL.asc\" || fail \"could not download the signature\"\n"
    "curl -fsSL --retry 5 -o key.asc \"https://keys.openpgp.org/vks/v1/by-fingerprint/$FPR\" || fail \"could not download the Tor Project's signing key\"\n"
    "sed -e '/^-----/d' -e '/^[A-Za-z][A-Za-z-]*: /d' -e '/^=/d' -e '/^ *$/d' key.asc | base64 -d > key.gpg || fail \"the signing key is damaged\"\n"
    "gpgv --status-fd 1 --keyring ./key.gpg \"$FILE.asc\" \"$FILE\" > verify.txt 2>&1\n"
    "grep -q \"VALIDSIG .* $FPR\\$\" verify.txt || { rm -f \"$FILE\"; fail \"the signature does not match: the download was deleted, nothing was installed\"; }\n"
    "say \"Signature good (Tor Browser Developers, $FPR)\"\n"
    "say \"Unpacking into /opt/tor-browser (this takes a few minutes)\"\n"
    "rm -rf /opt/tor-browser.new\n"
    "mkdir -p /opt/tor-browser.new\n"
    "tar -xJf \"$FILE\" -C /opt/tor-browser.new || fail \"unpacking failed\"\n"
    "rm -rf /opt/tor-browser\n"
    "mv /opt/tor-browser.new/tor-browser /opt/tor-browser || fail \"unexpected archive layout\"\n"
    "rm -rf /opt/tor-browser.new\n"
    "echo \"$FILE\" > /opt/tor-browser/.kryzen-version\n"
    "rm -f \"$FILE\"\n"
    "say \"DONE: $FILE installed in /opt/tor-browser\"\n"
    "";
        vfs_write_file(LX_ROOT "/usr/local/sbin/kryzen-get-tor-browser", tb, sizeof(tb) - 1);
    }
    {   /* Debian's repositories: all of them unless the owner changed them
         * (an untouched file from before is brought up to date) */
        static const char old_default[] = "# Debian packages for the Kryzen OS Linux layer (apt update reads this)\n"
                                          "deb https://deb.debian.org/debian bookworm main\n";
        char cur[sizeof(old_default) + 8];
        int n = vfs_read_file(LX_ROOT "/etc/apt/sources.list", cur, sizeof(cur));
        if (n < 0 || !strcmp(cur, old_default)) apt_sources_set(APT_SRC_DEFAULT);
        vfs_mkdir(LX_ROOT "/etc/apt/sources.list.d");
        vfs_mkdir(LX_ROOT "/etc/apt/apt.conf.d");
    }
    windows_install_scripts();                          /* the Windows layer's own script (kernel/windows.c) */
    id_db_fill("/etc/group", g_std_groups, sizeof(g_std_groups) / sizeof(g_std_groups[0]), "/etc/gshadow", "%.*s:*::\n");
    id_db_fill("/etc/passwd", g_std_users, sizeof(g_std_users) / sizeof(g_std_users[0]), "/etc/shadow", "%.*s:*:19000:0:99999:7:::\n");
}
