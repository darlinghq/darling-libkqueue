/*
 * NOTE_TRACK: the descriptor darlingserver sends for a forked child is kept by the child's knote or closed.
 * A notification which crosses a modify call does not lose its event.
 * Built by run-proc-track-host.sh around the production functions.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <unistd.h>
#include "tree.h"

#define dbg_printf(...) ((void)0)
#define dbg_puts(...) ((void)0)
#define dbg_perror(...) ((void)0)
#define atomic_dec(p) __sync_sub_and_fetch((p), 1)

#define EV_ADD 0x1
#define EV_DELETE 0x2
#define EV_ENABLE 0x4
#define EV_DISABLE 0x8
#define EV_ONESHOT 0x10
#define EV_RECEIPT 0x40
#define EV_DISPATCH 0x80
#define EV_UDATA_SPECIFIC 0x100
#define EV_DISPATCH2 (EV_DISPATCH | EV_UDATA_SPECIFIC)
#define EV_VANISHED 0x200
#define EV_EOF 0x8000
#define EVFILT_READ (-1)
#define EVFILT_WRITE (-2)
#define EVFILT_PROC (-5)
#define EVFILT_MACHPORT (-8)
#define EVFILT_MEMORYSTATUS (-14)
#define EVFILT_DROP (-100)
#define EVFILT_DROP_POSTPROCESS (-101)
#define NOTE_EXIT 0x80000000u
#define NOTE_FORK 0x40000000u
#define NOTE_TRACK 0x1
#define NOTE_TRACKERR 0x2
#define NOTE_PDATAMASK 0x000fffff
#define KNFL_DEFER_DELETE 0x04
#define KNFL_KNOTE_DELETED 0x10
#define KNFL_LATE_EVENT 0x20
#define KNFL_LATE_DELETE_ACK 0x40
#define THREAD_ID 0

struct kevent64_s {
    uint64_t ident;
    short filter;
    unsigned short flags;
    unsigned int fflags;
    int64_t data;
    uint64_t udata, ext[2];
};
struct kevent_internal_s {
    uint64_t ident;
    short filter;
    unsigned short flags;
    unsigned int fflags;
    int64_t data;
    uint64_t udata, ext[4];
    int32_t qos;
};
struct knote {
    struct kevent_internal_s kev;
    int kn_flags, kn_epollfd;
    struct { uint32_t events; } data;
    struct { int kn_dupfd; } kdata;
    struct kqueue *kn_kq;
    uint32_t kn_ref;
    RB_ENTRY(knote) kn_entries;
    LIST_ENTRY(knote) kn_entries2free;
};
struct filter {
    short kf_id;
    size_t kf_knote_buffer_size;
    int (*kn_create)(struct filter *, struct knote *);
    int (*kn_modify)(struct filter *, struct knote *, const struct kevent64_s *);
    int (*kn_delete)(struct filter *, struct knote *);
    int (*kn_enable)(struct filter *, struct knote *);
    int (*kn_disable)(struct filter *, struct knote *);
    pthread_rwlock_t kf_knote_mtx;
    RB_HEAD(knt, knote) kf_knote;
};
struct kqueue {
    struct filter kq_filt[1];
    LIST_HEAD(, knote) kq_tofree;
};

enum { dserver_kqchan_msgnum_notification = 1, dserver_kqchan_msgnum_proc_read, dserver_kqchan_msgnum_proc_modify };
struct header { int number, code, pid, tid; };
typedef struct { struct header header; } dserver_kqchan_call_notification_t, dserver_kqchan_call_proc_read_t;
typedef struct { struct header header; unsigned int flags; } dserver_kqchan_call_proc_modify_t;
typedef struct { struct header header; } dserver_kqchan_reply_proc_modify_t;
typedef struct { struct header header; unsigned int fflags; int64_t data; } dserver_kqchan_reply_proc_read_t;
static int _dserver_rpc_kqchan_proc_open_4libkqueue(uintptr_t pid, unsigned int fflags, int *fd);
int kevent_copyin_one(struct kqueue *kq, const struct kevent64_s *src);

#define epoll_event_dump(ev) ((void)(ev))
static const char *kevent_dump(const struct kevent64_s *kev) { return ""; }
static int __close_for_kqueue(int fd) { return close(fd); }
static int epfd;
#define filter_epfd(filt) epfd
static int filter_lookup(struct filter **filt, struct kqueue *kq, short id)
{
    *filt = &kq->kq_filt[0];
    return 0;
}

#include "knote.inc"
/* calls of the filter which a signal interrupts, each once */
static int interrupt_send, interrupt_recvmsg;
static ssize_t interrupted_send(int fd, const void *buf, size_t len, int flags)
{
    if (interrupt_send && interrupt_send--) {
        errno = EINTR;
        return -1;
    }
    return send(fd, buf, len, flags);
}
static ssize_t interrupted_recvmsg(int fd, struct msghdr *msg, int flags)
{
    if (interrupt_recvmsg && interrupt_recvmsg--) {
        errno = EINTR;
        return -1;
    }
    return recvmsg(fd, msg, flags);
}
#define send interrupted_send
#define recvmsg interrupted_recvmsg
#include "proc.inc"
#undef send
#undef recvmsg

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static struct kqueue kq;
static struct filter *proc;
/* darlingserver's end of the watched process' channel */
static int server;

static int _dserver_rpc_kqchan_proc_open_4libkqueue(uintptr_t pid, unsigned int fflags, int *fd)
{
    int channel[2];

    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel) != 0)
        return -errno;
    *fd = channel[0];
    server = channel[1];
    return 0;
}

static int open_fds(void)
{
    int fd, n = 0;

    for (fd = 0; fd < 1024; fd++)
        n += fcntl(fd, F_GETFD) >= 0;
    return n;
}

static int change(uint64_t pid, unsigned short flags, unsigned int fflags, uint64_t udata)
{
    struct kevent64_s kev = { .ident = pid, .filter = EVFILT_PROC, .flags = flags, .fflags = fflags, .udata = udata };

    return kevent_copyin_one(&kq, &kev);
}

static struct knote *find(uint64_t pid)
{
    struct kevent64_s kev = { .ident = pid };

    return knote_lookup(proc, &kev);
}

/* a fresh kqueue watching process 100 */
static struct knote *watch(unsigned int fflags)
{
    kq = (struct kqueue){ .kq_filt[0] = { .kf_id = EVFILT_PROC, .kn_create = evfilt_proc_knote_create,
        .kn_modify = evfilt_proc_knote_modify, .kn_delete = evfilt_proc_knote_delete,
        .kn_enable = evfilt_proc_knote_enable, .kn_disable = evfilt_proc_knote_disable } };
    proc = &kq.kq_filt[0];
    pthread_rwlock_init(&proc->kf_knote_mtx, NULL);
    epfd = epoll_create1(0);
    CHECK(change(100, EV_ADD | EV_ENABLE, fflags, 0x1234) == 0);
    return find(100);
}

static void unwatch(void)
{
    struct knote *kn;

    while ((kn = RB_ROOT(&proc->kf_knote)) != NULL)
        knote_delete(proc, kn);
    while ((kn = LIST_FIRST(&kq.kq_tofree)) != NULL) {
        LIST_REMOVE(kn, kn_entries2free);
        free(kn);
    }
    close(server);
    close(epfd);
}

/* a later EV_ADD on the watched process */
static void modify(unsigned int fflags)
{
    dserver_kqchan_reply_proc_modify_t reply = { { .number = dserver_kqchan_msgnum_proc_modify } };
    dserver_kqchan_call_proc_modify_t call;

    CHECK(send(server, &reply, sizeof(reply), 0) == sizeof(reply));
    CHECK(change(100, EV_ADD, fflags, 0x1234) == 0);
    CHECK(recv(server, &call, sizeof(call), MSG_DONTWAIT) == sizeof(call) && call.flags == fflags);
}

/* the event of the watched process: what darlingserver answers is queued ahead of the request */
static struct kevent64_s answer(struct knote *kn, unsigned int fflags, int64_t pid, bool passes, bool notify)
{
    dserver_kqchan_call_notification_t notification = { { .number = dserver_kqchan_msgnum_notification } };
    dserver_kqchan_reply_proc_read_t reply = { { .number = dserver_kqchan_msgnum_proc_read }, fflags, pid };
    dserver_kqchan_call_proc_read_t request;
    union { struct cmsghdr header; char space[CMSG_SPACE(sizeof(int))]; } control;
    struct iovec data = { &reply, sizeof(reply) };
    struct msghdr message = { .msg_iov = &data, .msg_iovlen = 1 };
    struct kevent64_s out = { 0 };
    struct epoll_event e = { 0 };
    int passed = -1;

    if (passes) {
        passed = eventfd(0, EFD_CLOEXEC);
        message.msg_control = &control;
        message.msg_controllen = sizeof(control);
        control.header = (struct cmsghdr){ CMSG_LEN(sizeof(int)), SOL_SOCKET, SCM_RIGHTS };
        memcpy(CMSG_DATA(&control.header), &passed, sizeof(int));
    }
    CHECK(!notify || send(server, &notification, sizeof(notification), 0) >= 0);
    CHECK(sendmsg(server, &message, 0) >= 0);
    if (passes)
        close(passed);
    CHECK(evfilt_proc_copyout(&out, kn, &e) == 0);
    CHECK(recv(server, &request, sizeof(request), MSG_DONTWAIT) == sizeof(request));
    return out;
}

static struct kevent64_s report(struct knote *kn, unsigned int fflags, int64_t pid, bool passes)
{
    return answer(kn, fflags, pid, passes, true);
}

/* the kqueue has the knote to copy out */
static bool ready(void)
{
    struct epoll_event e;

    return epoll_wait(epfd, &e, 1, 0) == 1;
}

/* darlingserver's notification is on its way when the program repeats its EV_ADD */
static void notify(void)
{
    dserver_kqchan_call_notification_t notification = { { .number = dserver_kqchan_msgnum_notification } };

    CHECK(send(server, &notification, sizeof(notification), 0) == sizeof(notification));
}

/* a fork reported with the child's channel: the descriptors it leaves open, after the child's knote is gone */
static int left_open(struct knote *kn, int *tracked, struct kevent64_s *out)
{
    int before = open_fds();

    *out = report(kn, NOTE_FORK, 200, true);
    *tracked = find(200) != NULL;
    if (*tracked)
        knote_delete(proc, find(200));
    return open_fds() - before;
}

int main(void)
{
    struct kevent64_s out;
    struct knote *kn;
    int tracked, existing, epoll;

    signal(SIGPIPE, SIG_IGN); /* a send to a closed end of darlingserver's */

    /* a tracked child gets a knote on the channel which was sent */
    kn = watch(NOTE_TRACK | NOTE_FORK);
    existing = open_fds();
    out = report(kn, NOTE_FORK, 200, true);
    CHECK(find(200) != NULL && open_fds() == existing + 1 && !(out.fflags & NOTE_TRACKERR));
    CHECK(fcntl(find(200)->kdata.kn_dupfd, F_GETFD) & FD_CLOEXEC);
    unwatch();

    /* the child's registration is refused */
    kn = watch(NOTE_TRACK | NOTE_FORK);
    epoll = epfd;
    epfd = -1;
    CHECK(left_open(kn, &tracked, &out) == 0 && !tracked && (out.fflags & NOTE_TRACKERR));
    epfd = epoll;
    unwatch();

    /* the program watches the child already */
    kn = watch(NOTE_TRACK | NOTE_FORK);
    {
        int channel = server;

        CHECK(change(200, EV_ADD, NOTE_EXIT, 0x99) == 0);
        close(server);
        server = channel;
    }
    existing = open_fds();
    out = report(kn, NOTE_FORK, 200, true);
    CHECK(open_fds() == existing && !(out.fflags & NOTE_TRACKERR));
    CHECK(find(200)->kev.udata == 0x99 && find(200)->kev.fflags == NOTE_EXIT);
    unwatch();

    /* the child's knote has the udata of its parent's */
    kn = watch(NOTE_TRACK | NOTE_FORK);
    report(kn, NOTE_FORK, 200, true);
    CHECK(find(200) != NULL && find(200)->kev.udata == 0x1234);
    unwatch();

    /* a pid wider than 16 bits */
    kn = watch(NOTE_TRACK | NOTE_FORK);
    report(kn, NOTE_FORK, 0x12345, true);
    CHECK(find(0x12345) != NULL && find(0x2345) == NULL);
    unwatch();

    /* darlingserver could not set the child up: no descriptor, and the error reaches the program,
     * also one which did not ask for NOTE_FORK */
    kn = watch(NOTE_TRACK | NOTE_FORK);
    out = report(kn, NOTE_FORK | NOTE_TRACKERR, 200, false);
    CHECK((out.fflags & NOTE_TRACKERR) && out.filter != EVFILT_DROP && find(200) == NULL);
    unwatch();
    kn = watch(NOTE_TRACK);
    out = report(kn, NOTE_FORK | NOTE_TRACKERR, 200, false);
    CHECK((out.fflags & NOTE_TRACKERR) && out.filter != EVFILT_DROP);
    unwatch();

    /* the descriptor did not arrive (a full descriptor table) */
    kn = watch(NOTE_TRACK | NOTE_FORK);
    out = report(kn, NOTE_FORK, 200, false);
    CHECK((out.fflags & NOTE_TRACKERR) && find(200) == NULL);
    unwatch();

    /* a channel which the knote did not ask for */
    kn = watch(NOTE_FORK);
    CHECK(left_open(kn, &tracked, &out) == 0 && !tracked);
    unwatch();

    /* NOTE_TRACK added by a later EV_ADD */
    kn = watch(NOTE_FORK);
    modify(NOTE_TRACK | NOTE_FORK);
    existing = open_fds();
    out = report(kn, NOTE_FORK, 200, true);
    CHECK(find(200) != NULL && open_fds() == existing + 1);
    unwatch();

    /* a modify which finds a notification ahead of its reply: the event is copied out afterwards */
    kn = watch(NOTE_FORK);
    notify();
    modify(NOTE_FORK | NOTE_EXIT);
    CHECK(kn->kev.fflags == (NOTE_FORK | NOTE_EXIT) && ready());
    modify(NOTE_FORK); /* again, before the event was taken */
    CHECK(ready());
    out = answer(kn, NOTE_FORK, 200, false, false);
    CHECK(out.fflags == NOTE_FORK && !(out.flags & EV_EOF) && !ready());
    out = report(kn, NOTE_FORK, 200, false); /* the next one comes as usual */
    CHECK(out.fflags == NOTE_FORK && !(out.flags & EV_EOF) && !ready());
    unwatch();

    /* the same on a disabled knote */
    kn = watch(NOTE_FORK);
    CHECK(change(100, EV_DISABLE, 0, 0x1234) == 0);
    notify();
    {
        dserver_kqchan_reply_proc_modify_t reply = { { .number = dserver_kqchan_msgnum_proc_modify } };

        CHECK(send(server, &reply, sizeof(reply), 0) == sizeof(reply));
        CHECK(change(100, EV_ADD | EV_DISABLE, NOTE_FORK, 0x1234) == 0);
        CHECK(recv(server, &reply, sizeof(reply), 0) > 0 && !ready());
    }
    CHECK(change(100, EV_ENABLE, 0, 0x1234) == 0 && ready());
    out = answer(kn, NOTE_FORK, 200, false, false);
    CHECK(out.fflags == NOTE_FORK && !ready());
    unwatch();

    /* a signal interrupts the calls of copyout and modify */
    kn = watch(NOTE_FORK);
    interrupt_send = 1;
    out = report(kn, NOTE_FORK, 200, false);
    CHECK(out.fflags == NOTE_FORK && !(out.flags & EV_EOF));
    unwatch();
    kn = watch(NOTE_FORK);
    interrupt_recvmsg = 1;
    out = report(kn, NOTE_FORK, 200, false);
    CHECK(out.fflags == NOTE_FORK && !(out.flags & EV_EOF));
    unwatch();
    watch(NOTE_FORK);
    interrupt_send = 1;
    modify(NOTE_FORK | NOTE_EXIT);
    unwatch();

    /* darlingserver closes the channel before it replies to a modify */
    watch(NOTE_FORK);
    CHECK(shutdown(server, SHUT_WR) == 0);
    errno = 0;
    CHECK(change(100, EV_ADD, NOTE_FORK, 0x1234) == -1 && errno == EPIPE);
    unwatch();

    printf("%s proc-track\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
