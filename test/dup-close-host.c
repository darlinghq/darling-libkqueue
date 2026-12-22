/*
 * close(2), dup(2): closing one number of a duplicated kqueue releases that number only, the others keep the
 * kqueue, and the descriptor a waiter waits on never changes. Knotes that are deleted or refused leave no
 * descriptor behind. Built by run-dup-close-host.sh around the production functions.
 */
#define _GNU_SOURCE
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
#include <sys/mman.h>
#include <sys/queue.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tree.h"

#define dbg_printf(...) ((void)0)
#define dbg_perror(...) ((void)0)
#define dbg_puts(...) ((void)0)
#define slowpath(x) (x)
#define atomic_ptr_cas(p, o, n) __sync_val_compare_and_swap(p, o, n)
#define atomic_dec(p) __sync_sub_and_fetch((p), 1)
#define EVFILT_SYSCOUNT 2

#define EV_DISABLE 0x8
#define KNFL_REGULAR_FILE 0x1
#define EV_ONESHOT 0x10
#define EV_CLEAR 0x20
#define EV_DISPATCH 0x80
struct filter;
struct knote {
    int kn_epollfd;
    int kn_flags;
    struct kqueue *kn_kq;
    struct { unsigned short flags; uintptr_t ident; unsigned int fflags; uint64_t ext[2]; } kev;
    struct { uint32_t events; } data;
    struct { int kn_dupfd, kn_eventfd, kn_inotifyfd; } kdata;
    RB_ENTRY(knote) kn_entries;
};
static int knote_cmp(struct knote *a, struct knote *b) { return a < b ? -1 : a > b; }
struct filter {
    RB_HEAD(knt, knote) kf_knote;
};
RB_GENERATE(knt, knote, kn_entries, knote_cmp)
struct kqueue {
    int kq_id;
    int kq_internal, kq_mp_wakefd, kq_mp_wake_raised;
    LIST_HEAD(, knote) kq_machports, kq_mp_waiters;
    volatile uint32_t kq_ref;
    struct filter kq_filt[EVFILT_SYSCOUNT];
};

#include "map.inc"

static struct map *kqmap;
static pthread_mutex_t kq_mtx = PTHREAD_MUTEX_INITIALIZER;
static int frees;

#define kqueue_lock(kq) ((void)(kq))
#define kqueue_unlock(kq) ((void)(kq))
static struct kqueue *kqueue_lookup(int fd) { return map_lookup(kqmap, fd); }
static void kqueue_addref(struct kqueue *kq) { kq->kq_ref++; }
static int __close_for_kqueue(int fd) { return close(fd); }
static int _dup_4libkqueue(int fd) { return dup(fd); }
static int kq_internal_fd(int fd)
{
    int high = fcntl(fd, F_DUPFD_CLOEXEC, 500);

    if (high < 0)
        return fd;
    close(fd);
    return high;
}
static bool __darling_kqueue_get_listen_status(int fd) { return false; }
static void __darling_kqueue_register_listen(int fd) {}
static pthread_once_t epevt_once = PTHREAD_ONCE_INIT;
static void tls_setup(void) {}
static int register_result;
static int filter_register_all(struct kqueue *kq) { return register_result; }
static int instance_gone = -1; /* an epoll instance with nothing registered: EPOLL_CTL_DEL fails on it */
#define filter_epfd(filt) instance_gone
static int linux_get_descriptor_type(struct knote *kn) { return 0; }
static void kqueue_free(struct kqueue *kq)
{
    if (kq->kq_id >= 0)
        close(kq->kq_id);
    frees++;
}
void kqueue_delref(struct kqueue *);

/* what the proc filter takes from Darwin and darlingserver */
#define EV_ADD 0x1
#define EV_ENABLE 0x4
#define EV_EOF 0x8000
#define EVFILT_PROC (-5)
#define EVFILT_DROP (-100)
#define EVFILT_DROP_POSTPROCESS (-101)
#define NOTE_EXIT 0x80000000u
#define NOTE_FORK 0x40000000u
#define NOTE_TRACK 0x1
#define NOTE_TRACKERR 0x2
#define THREAD_ID 0
struct kevent64_s {
    uint64_t ident;
    short filter;
    unsigned short flags;
    unsigned int fflags;
    int64_t data;
    uint64_t udata, ext[2];
};
enum { dserver_kqchan_msgnum_notification = 1, dserver_kqchan_msgnum_proc_read };
struct header { int number, code, pid, tid; };
typedef struct { struct header header; } dserver_kqchan_call_notification_t, dserver_kqchan_call_proc_read_t;
typedef struct { struct header header; unsigned int fflags; int64_t data; } dserver_kqchan_reply_proc_read_t;
#define epoll_event_dump(ev) ((void)(ev))
static void kevent_int_to_64(const void *from, struct kevent64_s *to) { memset(to, 0, sizeof(*to)); }
static int _dserver_rpc_kqchan_proc_open_4libkqueue(uintptr_t pid, unsigned int fflags, int *fd)
{
    *fd = dup(0);
    return 0;
}
/* how the registration of a forked child goes: refused, a new knote, or a knote it had already */
static enum { REFUSED, ADDED, EXISTING } registration;
static struct knote child;
static int kevent_copyin_one(struct kqueue *kq, const struct kevent64_s *change)
{
    child.kdata.kn_dupfd = registration == ADDED ? (int)change->ext[0] : -1;
    return registration == REFUSED ? -1 : 0;
}
static int filter_lookup(struct filter **filt, struct kqueue *kq, short id)
{
    *filt = NULL;
    return 0;
}
static struct knote *knote_lookup(struct filter *filt, const struct kevent64_s *change)
{
    return registration == REFUSED ? NULL : &child;
}

#include "init.inc"
#include "close.inc"
#include "dup.inc"
#include "delete.inc"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static struct kqueue kq;
static struct knote kn;
static int event;

static bool is_open(int fd) { return fcntl(fd, F_GETFD) >= 0; }

/* the epoll instance still reports the descriptor registered in it */
static bool delivers(int epfd)
{
    struct epoll_event e;

    return epoll_wait(epfd, &e, 1, 0) == 1;
}

/* kqueue() up to the map, as kqueue_create() does it: the number handed out, or -1 */
static int open_kqueue(int internal)
{
    int rc;

    kq = (struct kqueue){ .kq_ref = 1, .kq_internal = internal };
    rc = linux_kqueue_init(&kq);
    if (rc < 0)
        return -1;
    if (rc == 0) /* a tree where the number is kq_id */
        rc = kq.kq_id;
    map_insert(kqmap, rc, &kq);
    frees = 0;
    return rc;
}

/* a kqueue with one knote and a pending event */
static int create(void)
{
    struct epoll_event e = { .events = EPOLLIN };
    int fd;

    event = eventfd(1, 0);
    fd = open_kqueue(0);
    if (fd < 0 || event < 0 || epoll_ctl(kq.kq_id, EPOLL_CTL_ADD, event, &e) != 0) {
        perror("setup");
        exit(2);
    }
    kn.kn_epollfd = kq.kq_id;
    RB_INSERT(knt, &kq.kq_filt[1].kf_knote, &kn);
    return fd;
}

/* the number the next open() gets */
static int lowest(void)
{
    int fd = dup(0);

    close(fd);
    return fd;
}

static int duplicate(int fd)
{
    int d = dup(fd);

    kqueue_dup(fd, d);
    return d;
}

/* dup2() of an ordinary file onto `fd`, as the emulation does it */
static ino_t replace(int fd)
{
    int file = memfd_create("other", 0);
    struct stat st;

    if (file == fd) { /* close() gave the number up and it is the lowest free one: dup2() needs another */
        file = fcntl(fd, F_DUPFD, fd + 1);
        close(fd);
    }

    if (file < 0 || fstat(file, &st) != 0 || dup2(file, fd) != fd) {
        perror("replace");
        exit(2);
    }
    kqueue_dup(file, fd);
    close(file);
    return st.st_ino;
}

static bool holds(int fd, ino_t ino)
{
    struct stat st;

    return fstat(fd, &st) == 0 && st.st_ino == ino;
}

/* a knote whose epoll instance is gone is deleted: its descriptor is closed all the same */
static void delete_case(int (*knote_delete)(struct filter *, struct knote *))
{
    struct knote k = { .kn_epollfd = instance_gone };
    int fd = dup(event);

    k.kdata.kn_dupfd = k.kdata.kn_eventfd = k.kdata.kn_inotifyfd = fd;
    knote_delete(NULL, &k);
    CHECK(!is_open(fd));
}

static int open_fds(void)
{
    int fd, n = 0;

    for (fd = 0; fd < 1024; fd++)
        n += is_open(fd);
    return n;
}

/* a registration that epoll refuses (two kqueues watching each other: ELOOP) leaves no descriptor */
static void refused_case(int (*knote_create)(struct filter *, struct knote *), int flags)
{
    struct knote k = { .kn_flags = flags, .kev.ident = event };
    int before = open_fds(), instance = instance_gone;

    instance_gone = -1;
    CHECK(knote_create(NULL, &k) == -1);
    CHECK(open_fds() == before);
    instance_gone = instance;
}

/* a refused registration of a descriptor that was passed in leaves it to its owner */
static void passed_case(void)
{
    struct knote k = { .kev.fflags = NOTE_PASSINGFD };
    int fd = dup(event), instance = instance_gone;

    k.kev.ext[0] = fd;
    instance_gone = -1;
    CHECK(evfilt_proc_knote_create(NULL, &k) == -1);
    CHECK(is_open(fd));
    instance_gone = instance;
    close(fd);
}

/* the descriptor darlingserver sends with NOTE_FORK is kept by a new knote only */
static void fork_case(int how, int kept)
{
    struct knote k = { .kev.fflags = NOTE_TRACK | NOTE_FORK };
    dserver_kqchan_call_notification_t notification = { .header.number = dserver_kqchan_msgnum_notification };
    dserver_kqchan_reply_proc_read_t reply = { .header.number = dserver_kqchan_msgnum_proc_read,
        .fflags = NOTE_FORK };
    union { struct cmsghdr header; char space[CMSG_SPACE(sizeof(int))]; } control;
    struct iovec data = { &reply, sizeof(reply) };
    struct msghdr message = { .msg_iov = &data, .msg_iovlen = 1, .msg_control = &control,
        .msg_controllen = sizeof(control) };
    struct kevent64_s event_out;
    struct epoll_event e = { 0 };
    int channel[2], before;

    control.header = (struct cmsghdr){ CMSG_LEN(sizeof(int)), SOL_SOCKET, SCM_RIGHTS };
    memcpy(CMSG_DATA(&control.header), &event, sizeof(int));
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel) != 0 ||
            send(channel[1], &notification, sizeof(notification), 0) < 0 || sendmsg(channel[1], &message, 0) < 0) {
        perror("channel");
        exit(2);
    }
    k.kdata.kn_dupfd = channel[0];
    registration = how;
    before = open_fds();
    CHECK(evfilt_proc_copyout(&event_out, &k, &e) == 0);
    CHECK(open_fds() == before + kept);
    CHECK(!!(event_out.fflags & NOTE_TRACKERR) == (how == REFUSED));
    if (how == ADDED) {
        CHECK(is_open(child.kdata.kn_dupfd));
        close(child.kdata.kn_dupfd);
    }
    close(channel[0]);
    close(channel[1]);
}

/* a kevent() reads kq_id, then the program duplicates the kqueue and closes the number it had */
static void close_original(void)
{
    int a = create(), waited = kq.kq_id, b = duplicate(a), other;

    CHECK(waited != a && waited != b && (fcntl(waited, F_GETFD) & FD_CLOEXEC));
    CHECK(kqueue_close(a) == 1);
    CHECK(!is_open(a) && kqueue_lookup(a) == NULL);
    other = epoll_create1(0); /* takes the number that was closed */
    CHECK(other == a);
    CHECK(kq.kq_id == waited && delivers(waited) && delivers(b));
    close(other);
    CHECK(kqueue_close(b) == 1 && frees == 1 && !is_open(b) && !is_open(waited));
    close(event);
}

int main(void)
{
    struct rlimit limit, low;
    int a, b, c, free_fd;
    ino_t ino;

    signal(SIGPIPE, SIG_IGN);
    kqmap = map_new(1024);
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0) {
        perror("getrlimit");
        return 2;
    }

    /* kqueue() hands out the lowest number; the descriptor the kqueue waits on is its own */
    free_fd = lowest();
    a = open_kqueue(0);
    CHECK(a == free_fd && kq.kq_id >= 500);
    CHECK((fcntl(a, F_GETFD) & FD_CLOEXEC) && (fcntl(kq.kq_id, F_GETFD) & FD_CLOEXEC));
    CHECK(kqueue_close(a) == 1 && frees == 1 && !is_open(a) && !is_open(kq.kq_id));
    a = open_kqueue(1); /* the system's own takes no low number */
    CHECK(a >= 500 && lowest() == free_fd);
    CHECK(kqueue_close(a) == 1 && frees == 1);
    register_result = -1;
    CHECK(open_kqueue(0) == -1 && lowest() == free_fd);
    register_result = 0;

    /* closing a duplicate */
    a = create();
    b = duplicate(a);
    c = duplicate(b);
    CHECK(kqueue_close(b) == 1);
    CHECK(!is_open(b) && kqueue_lookup(b) == NULL);
    CHECK(kqueue_close(b) == 0);
    CHECK(frees == 0 && kqueue_lookup(a) == &kq && delivers(a) && delivers(c));
    CHECK(kqueue_close(a) == 1 && kqueue_close(c) == 1 && frees == 1);
    CHECK(!is_open(a) && !is_open(c) && !is_open(kq.kq_id));
    close(event);

    close_original();

    low = limit;
    low.rlim_cur = 100; /* below the internal range: the kqueue's own descriptor takes a low number */
    CHECK(setrlimit(RLIMIT_NOFILE, &low) == 0);
    close_original();

    /* a table with room for the number only: no kqueue, and nothing left behind */
    free_fd = lowest();
    low.rlim_cur = free_fd + 1;
    CHECK(setrlimit(RLIMIT_NOFILE, &low) == 0);
    errno = 0;
    CHECK(open_kqueue(0) == -1 && errno == EMFILE && lowest() == free_fd);
    CHECK(setrlimit(RLIMIT_NOFILE, &limit) == 0);

    /* close() while a kevent() holds the kqueue gives the number up: dup2() onto it is another file's */
    a = create();
    kqueue_addref(&kq);
    CHECK(kqueue_close(a) == 1);
    CHECK(!is_open(a) && kqueue_lookup(a) == NULL && kqueue_close(a) == 0 && delivers(kq.kq_id));
    ino = replace(a);
    CHECK(kq.kq_ref == 1 && frees == 0 && holds(a, ino));
    kqueue_delref(&kq);
    CHECK(frees == 1 && !is_open(kq.kq_id) && holds(a, ino));
    close(a);
    close(event);

    /* a fork child gives up the parent's numbers (kq_id: linux_kqueue_atfork()) */
    a = create();
    b = duplicate(a);
    map_foreach(kqmap, kqueue_atfork_number_cb, &kq);
    CHECK(!is_open(a) && !is_open(b) && is_open(kq.kq_id));
    kqueue_delref(&kq);
    kqueue_delref(&kq);
    CHECK(frees == 1);
    map_delete(kqmap, a);
    map_delete(kqmap, b);
    close(event);

    /* dup2() over one number of a duplicated kqueue */
    a = create();
    b = duplicate(a);
    ino = replace(a);
    CHECK(kqueue_lookup(a) == NULL && kqueue_lookup(b) == &kq && frees == 0 && delivers(b));
    CHECK(kqueue_close(b) == 1 && frees == 1 && holds(a, ino));
    close(a);
    close(event);

    /* dup2() over the only number */
    a = create();
    c = kq.kq_id;
    ino = replace(a);
    CHECK(kqueue_lookup(a) == NULL && frees == 1 && holds(a, ino) && kqueue_close(a) == 0);
    CHECK(!is_open(c));
    close(a);
    close(event);

    /* dup2() of a duplicate onto the number it was duplicated from changes nothing */
    a = create();
    b = duplicate(a);
    CHECK(dup2(b, a) == a);
    kqueue_dup(b, a);
    CHECK(kqueue_lookup(a) == &kq && kq.kq_ref == 2);
    CHECK(kqueue_close(a) == 1 && kqueue_close(b) == 1 && frees == 1);
    close(event);

    event = eventfd(0, 0);
    instance_gone = epoll_create1(0);
    delete_case(evfilt_read_knote_delete);
    delete_case(evfilt_socket_knote_delete);
    delete_case(delete_watch);
    delete_case(linux_evfilt_user_knote_delete);
    refused_case(evfilt_read_knote_create, 0);
    refused_case(evfilt_read_knote_create, KNFL_REGULAR_FILE);
    refused_case(evfilt_socket_knote_create, 0);
    refused_case(evfilt_socket_knote_create, KNFL_REGULAR_FILE);
    delete_case(evfilt_fs_knote_delete);
    refused_case(evfilt_fs_knote_create, 0);
    refused_case(evfilt_proc_knote_create, 0);
    passed_case();
    fork_case(REFUSED, 0);
    fork_case(EXISTING, 0);
    fork_case(ADDED, 1);

    printf("%s dup-close\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
