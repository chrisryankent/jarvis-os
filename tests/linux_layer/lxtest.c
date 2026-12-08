/*
 * Linux-layer conformance test (kernel/linux.c).
 *
 * Exercises what browsers, language runtimes and servers need from the Linux
 * compatibility layer and prints one PASS/FAIL line per feature, then a
 * summary. Build it statically on any Linux host (so it needs no libraries in
 * the guest), check it passes there, then run it inside Kryzen OS:
 *
 *   gcc -static -O1 -o lxtest tests/linux_layer/lxtest.c && ./lxtest
 *   (guest) wget http://10.0.2.2:PORT/lxtest -O /kryzen/linux/usr/local/bin/lxtest
 *   (guest) /usr/local/bin/lxtest
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/sendfile.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("%s %s\n", ok_ ? "PASS" : "FAIL", name); if (!ok_) fails++; fflush(stdout); } while (0)
/* Not this layer's doing (a host that has run out of inotify watches, say). */
#define SKIP(name, why) do { printf("SKIP %s (%s)\n", name, why); fflush(stdout); } while (0)

static volatile int got_usr1, got_alrm, got_chld;
static void on_chld(int s) { (void)s; got_chld++; }
static void on_usr1(int s) { (void)s; got_usr1++; }
static void on_alrm(int s) { (void)s; got_alrm++; }

static sigjmp_buf jb;
static volatile int fault_sig;
static volatile uintptr_t fault_addr;
static void on_fault(int s, siginfo_t *si, void *uc) { (void)uc; fault_sig = s; fault_addr = (uintptr_t)si->si_addr; siglongjmp(jb, 1); }

static int send_fd(int sock, int fd)
{
    char b = 'x';
    struct iovec io = { &b, 1 };
    char c[CMSG_SPACE(sizeof(int))];
    memset(c, 0, sizeof(c));
    struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = c, .msg_controllen = sizeof(c) };
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &fd, sizeof(int));
    return sendmsg(sock, &m, 0) == 1 ? 0 : -1;
}

static int recv_fd(int sock)
{
    char b;
    struct iovec io = { &b, 1 };
    char c[CMSG_SPACE(sizeof(int))];
    struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = c, .msg_controllen = sizeof(c) };
    if (recvmsg(sock, &m, 0) != 1) return -1;
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    if (!h || h->cmsg_type != SCM_RIGHTS) return -2;
    int fd;
    memcpy(&fd, CMSG_DATA(h), sizeof(int));
    return fd;
}

int main(void)
{
    /* 1. signal handler, register state kept across it */
    struct sigaction sa = { 0 };
    sa.sa_handler = on_usr1; sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    volatile double keep = 3.25;
    kill(getpid(), SIGUSR1);
    CHECK("signal handler runs (kill self)", got_usr1 == 1);
    CHECK("registers and FPU survive the handler", keep * 2 == 6.5);
    raise(SIGUSR1);
    CHECK("raise() reaches the handler", got_usr1 == 2);

    /* 2. alarm interrupts pause */
    sa.sa_handler = on_alrm; sa.sa_flags = 0;
    sigaction(SIGALRM, &sa, NULL);
    alarm(1);
    int pr = pause();
    CHECK("alarm + pause (EINTR)", got_alrm == 1 && pr == -1 && errno == EINTR);

    /* 3. blocked signal stays pending until unblocked */
    sigset_t set; sigemptyset(&set); sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    kill(getpid(), SIGUSR1);
    int before = got_usr1;
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    getpid();
    CHECK("blocked signal delivered after unblock", before == 2 && got_usr1 == 3);

    /* 4. memfd + MAP_SHARED across fork */
    int mfd = memfd_create("t", MFD_CLOEXEC);
    CHECK("memfd_create", mfd >= 0);
    CHECK("ftruncate memfd", ftruncate(mfd, 8192) == 0);
    char *shm = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    CHECK("mmap MAP_SHARED memfd", shm != MAP_FAILED);
    pid_t c = fork();
    if (c == 0) { strcpy(shm + 4096, "from child"); _exit(0); }
    waitpid(c, NULL, 0);
    CHECK("child's write seen by parent (memfd)", !strcmp(shm + 4096, "from child"));
    char rb[16] = { 0 };
    pread(mfd, rb, 10, 4096);
    CHECK("read() sees the mapped write", !strcmp(rb, "from child"));

    /* 5. anonymous shared mapping */
    int *cnt = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    *cnt = 1;
    c = fork();
    if (c == 0) { *cnt = 42; _exit(0); }
    waitpid(c, NULL, 0);
    CHECK("MAP_SHARED|MAP_ANONYMOUS across fork", *cnt == 42);

    /* 6. SCM_RIGHTS: a memfd handed to a child */
    int sp[2];
    CHECK("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
    int m2 = memfd_create("pass", 0);
    ftruncate(m2, 4096);
    c = fork();
    if (c == 0) {
        close(sp[0]);
        int got = recv_fd(sp[1]);
        if (got < 0) _exit(2);
        char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, got, 0);
        if (p == MAP_FAILED) _exit(3);
        strcpy(p, "passed fd works");
        _exit(0);
    }
    close(sp[1]);
    int st = -1;
    send_fd(sp[0], m2);
    waitpid(c, &st, 0);
    char pb[32] = { 0 };
    pread(m2, pb, 15, 0);
    CHECK("SCM_RIGHTS fd passing + shared write", WIFEXITED(st) && WEXITSTATUS(st) == 0 && !strcmp(pb, "passed fd works"));

    /* 7. eventfd */
    int ev = eventfd(0, EFD_NONBLOCK);
    uint64_t v = 5, r = 0;
    write(ev, &v, 8); write(ev, &v, 8);
    CHECK("eventfd counts", read(ev, &r, 8) == 8 && r == 10 && read(ev, &r, 8) == -1 && errno == EAGAIN);

    /* 8. epoll on a pipe */
    int pp[2];
    pipe(pp);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event e = { .events = EPOLLIN, .data.u64 = 77 }, out[4];
    epoll_ctl(ep, EPOLL_CTL_ADD, pp[0], &e);
    int n0 = epoll_wait(ep, out, 4, 0);
    write(pp[1], "z", 1);
    int n1 = epoll_wait(ep, out, 4, 1000);
    CHECK("epoll waits for a pipe", n0 == 0 && n1 == 1 && out[0].data.u64 == 77 && (out[0].events & EPOLLIN));

    /* 9. AF_UNIX server by path */
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un ad = { .sun_family = AF_UNIX };
    strcpy(ad.sun_path, "/tmp/lxtest.sock");
    unlink(ad.sun_path);
    int b = bind(srv, (struct sockaddr *)&ad, sizeof(ad)), l = listen(srv, 4);
    c = fork();
    if (c == 0) {
        int cl = socket(AF_UNIX, SOCK_STREAM, 0);
        if (connect(cl, (struct sockaddr *)&ad, sizeof(ad))) _exit(1);
        write(cl, "hello unix", 10);
        _exit(0);
    }
    int a = accept(srv, NULL, NULL);
    char ub[16] = { 0 };
    read(a, ub, 10);
    waitpid(c, NULL, 0);
    CHECK("AF_UNIX bind/listen/connect/accept", b == 0 && l == 0 && a >= 0 && !strcmp(ub, "hello unix"));

    /* 10. /proc */
    char buf[4096];
    int pf = open("/proc/self/maps", O_RDONLY);
    int pn = pf >= 0 ? (int)read(pf, buf, sizeof(buf) - 1) : -1;
    if (pn > 0) buf[pn] = 0;
    CHECK("/proc/self/maps", pn > 20 && strstr(buf, "[stack]"));
    pf = open("/proc/cpuinfo", O_RDONLY);
    pn = pf >= 0 ? (int)read(pf, buf, sizeof(buf) - 1) : -1;
    if (pn > 0) buf[pn] = 0;
    CHECK("/proc/cpuinfo", pn > 20 && strstr(buf, "flags"));
    struct stat sst;
    CHECK("stat /proc/meminfo", stat("/proc/meminfo", &sst) == 0 && S_ISREG(sst.st_mode));

    /* 11. many open files */
    int opened = 0;
    for (int i = 0; i < 600; i++) { if (dup(0) < 0) break; opened++; }
    CHECK("600 open descriptors", opened == 600);

    /* 12. SIGPIPE ignored -> EPIPE */
    signal(SIGPIPE, SIG_IGN);
    int q[2];
    pipe(q);
    close(q[0]);
    CHECK("EPIPE on a closed pipe (SIGPIPE ignored)", write(q[1], "x", 1) == -1 && errno == EPIPE);

    /* 13. two shared mappings of one file (SQLite's -shm) */
    int ff = open("/tmp/lxtest.shm", O_RDWR | O_CREAT | O_TRUNC, 0600);
    ftruncate(ff, 8192);
    char *m1 = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, ff, 0);
    char *m2b = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, ff, 0);
    strcpy(m1 + 100, "same pages");
    CHECK("two MAP_SHARED mappings of a file agree", m2b != MAP_FAILED && !strcmp(m2b + 100, "same pages"));
    msync(m1, 8192, MS_SYNC);
    char fb2[16] = { 0 };
    pread(ff, fb2, 10, 100);
    CHECK("msync writes the mapping to the file", !strcmp(fb2, "same pages"));

    /* 14. SysV shared memory (the X server's MIT-SHM) */
    int sid = shmget(IPC_PRIVATE, 65536, IPC_CREAT | 0600);
    char *sa1 = sid >= 0 ? shmat(sid, NULL, 0) : (char *)-1;
    c = fork();
    if (c == 0) { char *sa2 = shmat(sid, NULL, 0); if (sa2 == (char *)-1) _exit(1); strcpy(sa2 + 60000, "sysv ok"); shmdt(sa2); _exit(0); }
    waitpid(c, NULL, 0);
    CHECK("shmget/shmat shared with a child", sid >= 0 && sa1 != (char *)-1 && !strcmp(sa1 + 60000, "sysv ok"));
    CHECK("shmctl IPC_RMID and shmdt", shmctl(sid, IPC_RMID, NULL) == 0 && shmdt(sa1) == 0);

    /* 15. a fault goes to the program's SIGSEGV handler (JVMs, JS engines) */
    struct sigaction fa = { 0 };
    fa.sa_sigaction = on_fault; fa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &fa, NULL);
    sigaction(SIGFPE, &fa, NULL);
    if (!sigsetjmp(jb, 1)) { *(volatile int *)16 = 1; fault_sig = -1; }
    CHECK("SIGSEGV handler recovers a bad write (si_addr)", fault_sig == SIGSEGV && fault_addr == 16);
    fault_sig = 0;
    volatile int zero = 0;
    if (!sigsetjmp(jb, 1)) { volatile int x = 7 / zero; (void)x; fault_sig = -1; }
    CHECK("SIGFPE handler catches a division by zero", fault_sig == SIGFPE);

    /* 16. a busy program (no system calls) still gets its signal */
    got_alrm = 0;
    alarm(1);
    volatile unsigned long spins = 0;
    while (!got_alrm && spins < 4000000000UL) spins++;
    CHECK("signal reaches a program in a busy loop", got_alrm == 1);


    /* 17. timers, signals and file changes read as descriptors; select;
     *     bytes moved between descriptors by the kernel */
    int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    struct itimerspec its = { .it_value = { 0, 120000000 } };            /* 120 ms, once */
    int tset = tfd >= 0 && timerfd_settime(tfd, 0, &its, NULL) == 0;
    struct pollfd tp = { .fd = tfd, .events = POLLIN };
    uint64_t ticks = 0;
    int tpoll = poll(&tp, 1, 3000);
    CHECK("timerfd becomes readable when it is due", tset && tpoll == 1 && read(tfd, &ticks, 8) == 8 && ticks == 1);
    struct itimerspec iv = { .it_interval = { 0, 50000000 }, .it_value = { 0, 50000000 } };
    timerfd_settime(tfd, 0, &iv, NULL);
    poll(&tp, 1, 3000);
    ticks = 0;
    CHECK("timerfd repeats on its interval", read(tfd, &ticks, 8) == 8 && ticks >= 1);
    struct itimerspec left = { { 0, 0 }, { 0, 0 } };
    CHECK("timerfd_gettime reports the interval", timerfd_gettime(tfd, &left) == 0 && left.it_interval.tv_nsec > 0);
    close(tfd);

    sigset_t sm;
    sigemptyset(&sm);
    sigaddset(&sm, SIGUSR2);
    sigprocmask(SIG_BLOCK, &sm, NULL);
    int sfd = signalfd(-1, &sm, 0);
    kill(getpid(), SIGUSR2);
    struct signalfd_siginfo ssi;
    memset(&ssi, 0, sizeof(ssi));
    CHECK("signalfd reads a blocked signal", sfd >= 0 && read(sfd, &ssi, sizeof(ssi)) == (int)sizeof(ssi) && ssi.ssi_signo == SIGUSR2);
    close(sfd);
    sigprocmask(SIG_UNBLOCK, &sm, NULL);

    mkdir("/tmp/lxwatch", 0700);
    int ifd = inotify_init1(IN_NONBLOCK);
    errno = 0;
    int wd = ifd >= 0 ? inotify_add_watch(ifd, "/tmp/lxwatch", IN_CREATE | IN_MODIFY | IN_DELETE) : -1;
    int wderr = errno;
    int nf = open("/tmp/lxwatch/new.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (nf >= 0) { write(nf, "hello", 5); close(nf); }
    char ibuf[1024];
    int in = (int)read(ifd, ibuf, sizeof(ibuf));
    int saw_create = 0;
    for (int off = 0; off >= 0 && off + (int)sizeof(struct inotify_event) <= in;) {
        struct inotify_event *e = (struct inotify_event *)(ibuf + off);
        if ((e->mask & IN_CREATE) && !strcmp(e->name, "new.txt")) saw_create = 1;
        off += (int)sizeof(struct inotify_event) + (int)e->len;
    }
    if (wd < 0 && wderr == ENOSPC) {                                     /* the host's watch limit, not this layer */
        SKIP("inotify reports a new file in a watched folder", "no inotify watches left on this host");
        SKIP("inotify_rm_watch", "no inotify watches left on this host");
    } else {
        CHECK("inotify reports a new file in a watched folder", wd > 0 && in > 0 && saw_create);
        CHECK("inotify_rm_watch", ifd >= 0 && inotify_rm_watch(ifd, wd) == 0);
    }
    close(ifd);
    unlink("/tmp/lxwatch/new.txt");
    rmdir("/tmp/lxwatch");

    int sp2[2];
    pipe(sp2);
    write(sp2[1], "ready", 5);
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(sp2[0], &rs);
    struct timeval tv = { 1, 0 };
    int sr = select(sp2[0] + 1, &rs, NULL, NULL, &tv);
    CHECK("select sees a pipe with data", sr == 1 && FD_ISSET(sp2[0], &rs));
    FD_ZERO(&rs);
    FD_SET(sp2[0], &rs);
    read(sp2[0], ibuf, 5);
    tv.tv_sec = 0; tv.tv_usec = 50000;
    CHECK("select times out on an empty pipe", select(sp2[0] + 1, &rs, NULL, NULL, &tv) == 0);
    close(sp2[0]);
    close(sp2[1]);

    int src = open("/tmp/lxtest.src", O_RDWR | O_CREAT | O_TRUNC, 0600);
    write(src, "0123456789abcdef", 16);
    lseek(src, 0, SEEK_SET);
    int dst = open("/tmp/lxtest.dst", O_RDWR | O_CREAT | O_TRUNC, 0600);
    off_t soff = 4;
    ssize_t sent = sendfile(dst, src, &soff, 8);
    char cb[32] = { 0 };
    pread(dst, cb, 8, 0);
    CHECK("sendfile copies from an offset", sent == 8 && soff == 12 && !strcmp(cb, "456789ab"));
    off_t ci = 0, co = 0;
    ftruncate(dst, 0);
    ssize_t cfr = copy_file_range(src, &ci, dst, &co, 16, 0);
    memset(cb, 0, sizeof(cb));
    pread(dst, cb, 16, 0);
    CHECK("copy_file_range copies a whole file", cfr == 16 && !strcmp(cb, "0123456789abcdef"));

    struct iovec pv[2];
    char va[5] = { 0 }, vb[6] = { 0 };
    pv[0].iov_base = va; pv[0].iov_len = 4;
    pv[1].iov_base = vb; pv[1].iov_len = 5;
    ssize_t vr = preadv(src, pv, 2, 2);
    CHECK("preadv reads scattered at an offset", vr == 9 && !memcmp(va, "2345", 4) && !memcmp(vb, "6789a", 5));
    struct iovec wv[2] = { { (void *)"XY", 2 }, { (void *)"Z", 1 } };
    CHECK("pwritev writes scattered at an offset", pwritev(src, wv, 2, 1) == 3 &&
          pread(src, cb, 5, 0) == 5 && !memcmp(cb, "0XYZ4", 5));
    close(src);
    close(dst);
    unlink("/tmp/lxtest.src");
    unlink("/tmp/lxtest.dst");

    struct rusage ru;
    CHECK("getrusage answers", getrusage(RUSAGE_SELF, &ru) == 0);

    signal(SIGCHLD, on_chld);
    got_chld = 0;
    c = fork();
    if (c == 0) _exit(3);
    int st2 = 0;
    waitpid(c, &st2, 0);
    for (int i = 0; i < 200 && !got_chld; i++) usleep(10000);
    CHECK("SIGCHLD reaches the parent when a child ends", WIFEXITED(st2) && WEXITSTATUS(st2) == 3 && got_chld >= 1);
    signal(SIGCHLD, SIG_DFL);

    printf("SUMMARY %d failed\n", fails);
    return fails != 0;
}
