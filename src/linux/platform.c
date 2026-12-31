/*
 * Copyright (c) 2011 Mark Heily <mark@heily.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

# define _GNU_SOURCE
# include <fcntl.h>
# include <poll.h>
#include <stdbool.h>
#include <pthread.h>
#include "../common/private.h"

#ifdef DARLING
#include "../darling/listenregistry.h"
#include <darling/emulation/conversion/errno.h>
#include <sys/param.h>
#endif

/*
 * Per-thread epoll event buffer used to ferry data between
 * kevent_wait() and kevent_copyout().
 */
//static __thread struct epoll_event epevt[MAX_KEVENT];
static pthread_key_t epevt_key;
static pthread_once_t epevt_once = PTHREAD_ONCE_INIT;

const struct kqueue_vtable kqops = {
    linux_kqueue_init,
    linux_kqueue_free,
	linux_kevent_wait,
	linux_kevent_copyout,
	NULL,
	NULL,
    linux_eventfd_init,
    linux_eventfd_close,
    linux_eventfd_raise,
    linux_eventfd_lower,
    linux_eventfd_descriptor,
    linux_kqueue_atfork,
    linux_machport_wait_enter,
    linux_machport_wait_exit,
    linux_kevent_copyout_qos,
};

static void tls_setup(void)
{
    pthread_key_create(&epevt_key, free);
}

int
linux_kqueue_init(struct kqueue *kq)
{
#ifdef DARLING
    int number;
#endif

    kq->kq_id = epoll_create(1);
    if (kq->kq_id < 0) {
        dbg_perror("epoll_create(2)");
        return (-1);
    }
#ifdef DARLING
    /*
     * That is the number kqueue() hands out. The kqueue waits on a descriptor of its own, which stays until
     * the kqueue is freed: a kevent() may read kq_id without a lock while the program closes its numbers.
     */
    number = kq->kq_id;
    kq->kq_id = kq_internal_fd(_dup_4libkqueue(number));
    if (kq->kq_id < 0) {
        __close_for_kqueue(number);
        errno = EMFILE;
        return (-1);
    }
    (void) fcntl(number, F_SETFD, FD_CLOEXEC);
    /* a kqueue of the system's own (libdispatch's): the descriptor is not one a program has on macOS */
    if (kq->kq_internal)
        number = kq_internal_fd(number);
#endif

    LIST_INIT(&kq->kq_machports);
    LIST_INIT(&kq->kq_mp_waiters);
    kq->kq_mp_wakefd = -1;
    kq->kq_mp_wake_raised = 0;
    (void) fcntl(kq->kq_id, F_SETFD, FD_CLOEXEC);

    if (filter_register_all(kq) < 0) {
#ifdef DARLING
        __close_for_kqueue(number);
#endif
        __close_for_kqueue(kq->kq_id);
        return (-1);
    }
    pthread_once(&epevt_once, tls_setup);

 #if DEADWOOD
    //might be useful in posix

    /* Add each filter's pollable descriptor to the epollset */
    for (i = 0; i < EVFILT_SYSCOUNT; i++) {
        filt = &kq->kq_filt[i];

        if (filt->kf_id == 0)
            continue;

        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = filt;

        if (epoll_ctl(kq->kq_id, EPOLL_CTL_ADD, filt->kf_pfd, &ev) < 0) {
            dbg_perror("epoll_ctl(2)");
            __close_for_kqueue(kq->kq_id);
            return (-1);
        }
    }
#endif

#ifdef DARLING
    return (number);
#else
    return (0);
#endif
}

void
linux_kqueue_free(struct kqueue *kq UNUSED)
{
    /* -1 after linux_kqueue_atfork() */
    if (kq->kq_id >= 0)
        __close_for_kqueue(kq->kq_id);
    if (kq->kq_mp_wakefd >= 0)
        __close_for_kqueue(kq->kq_mp_wakefd);
    // abort();//FIXME
}

void
linux_kqueue_atfork(struct kqueue *kq)
{
    /*
     * A forked child inherits the epoll descriptor, but it refers to the
     * same epoll instance as the parent's. Removing the knotes from it while
     * the child frees the kqueue would remove them from the parent's kqueue
     * too, and the parent would stop receiving their events. Drop the
     * child's reference to the instance instead; the deletes that follow
     * then leave it untouched.
     */
    (void) __close_for_kqueue(kq->kq_id);
    kq->kq_id = -1;

    /* the threads that waited in the parent do not exist in the child */
    LIST_INIT(&kq->kq_mp_waiters);
}

static int
linux_kevent_wait_hires(
        struct kqueue *kq, 
        const struct timespec *timeout)
{
    struct pollfd fds;
    int n;

    dbg_printf("waiting for events (timeout=%ld sec %ld nsec)",
            timeout->tv_sec, timeout->tv_nsec);
    fds.fd = kqueue_epfd(kq);
    fds.events = POLLIN;
    fds.revents = 0;

    /* not pselect(): the descriptor of the kqueue is in the internal range, whose numbers pass FD_SETSIZE */
#ifdef DARLING
    {
        /* Linux writes the time that is left into the timeout */
        struct timespec left = *timeout;
        long rv = LINUX_SYSCALL(__NR_ppoll, &fds, 1, &left, NULL, 0);

        n = rv < 0 ? -1 : (int) rv;
        if (rv < 0)
            errno = errno_linux_to_bsd((int) -rv);
    }
#else
    n = ppoll(&fds, 1, timeout, NULL);
#endif

    if (n < 0) {
        if (errno == EINTR) {
            dbg_puts("signal caught");
            return (0);
        }
        dbg_perror("ppoll(2)");
        return (-1);
    }
    return (n);
}

static struct epoll_event* epevt_get()
{
	struct epoll_event* epevt;

	epevt = pthread_getspecific(epevt_key);
	if (epevt == NULL)
	{
		epevt = malloc(MAX_KEVENT * sizeof(*epevt));
		pthread_setspecific(epevt_key, epevt);
	}

	return epevt;
}

struct epoll_event *
linux_kevent_epevt(void)
{
    return epevt_get();
}

int
linux_kevent_wait(
        struct kqueue *kq, 
        int nevents,
        const struct timespec *ts)
{
    int timeout, nret;
	struct epoll_event* epevt;

    /* Use a high-resolution syscall if the timeout value is less than one millisecond.  */
    if (ts != NULL && ts->tv_sec == 0 && ts->tv_nsec > 0 && ts->tv_nsec < 1000000) {
        nret = linux_kevent_wait_hires(kq, ts);
        if (nret <= 0)
            return (nret);

        /* epoll_wait() should have ready events */
        timeout = 0;
    } else {
        /* Convert timeout to the format used by epoll_wait() */
        if (ts == NULL) 
            timeout = -1;
        else
            timeout = (1000 * ts->tv_sec) + (ts->tv_nsec / 1000000);
    }

	epevt = epevt_get();
    dbg_puts("waiting for events");
    nret = epoll_wait(kqueue_epfd(kq), &epevt[0], nevents, timeout);
    if (nret < 0) {
        /* no events: the caller waits again, for what is left of its timeout */
        if (errno == EINTR)
            return (0);
        dbg_perror("epoll_wait");
        return (-1);
    }

    return (nret);
}

/*
 * Copy one knote's event into event. Returns 1 if an event was stored there,
 * 0 if it was dropped.
 */
static int
deliver_knote(struct kqueue *kq, struct knote *kn, struct epoll_event *ev,
        struct kevent64_s *event, struct kevent_qos_s *qos_out,
        struct kevent_data_area *data)
{
    struct filter *filt;
    int rv;

    filt = &kq->kq_filt[~(kn->kev.filter)];
#ifdef DARLING
    struct kevent_qos_s *qos = qos_out;
    if (qos)
        qos->ext[2] = qos->ext[3] = 0;
    if (qos && kn->kev.filter == EVFILT_MACHPORT)
        rv = linux_machport_copyout_qos(event, kn, ev, qos, data);
    else
#endif
    rv = filt->kf_copyout(event, kn, ev);
    if (slowpath(rv < 0)) {
        dbg_puts("knote_copyout failed");
        /* XXX-FIXME: hard to handle this without losing events */
        abort();
    }

    /* If an empty kevent structure is returned, the event is discarded. */
    /* TODO: add these semantics to windows + solaris platform.c */

    bool delivered = event->filter != EVFILT_DROP && event->filter != EVFILT_DROP_POSTPROCESS;
#ifdef DARLING
    if (delivered && qos)
        qos->qos = kn->kev.qos;
#endif

    if (kn->kn_flags & KNFL_KNOTE_DELETED) {
        /* the last event of a deleted knote; there is nothing to disable or delete */
        linux_machport_delivered(kn);
        return (delivered);
    }

    if (!fastpath(delivered)) {
        dbg_puts("spurious wakeup, discarding event");
        if (event->filter != EVFILT_DROP_POSTPROCESS) {
            return (0);
        }
    }

    /*
     * Certain flags cause the associated knote to be deleted
     * or disabled.
     */
    if (event->flags & EV_DISPATCH) 
        knote_disable(filt, kn); //FIXME: Error checking
    if (event->flags & EV_ONESHOT) {
        if ((kn->kev.flags & EV_DISPATCH2) == EV_DISPATCH2) {
            // defer deletion until the knote is re-enabled
            kn->kn_flags |= KNFL_DEFER_DELETE;
        } else {
            knote_delete(filt, kn); //FIXME: Error checking
        }
    }

    return (delivered);
}

int
linux_kevent_copyout_qos(struct kqueue *kq, int nready,
        struct kevent64_s *eventlist, int nevents, struct kevent_qos_s *event_qos,
        struct kevent_data_area *data)
{
    struct epoll_event *ev;
    struct filter *filt;
    struct knote *kn;
    int i, room, nret = 0;

#define QOS_SLOT(n) (event_qos ? &event_qos[n] : NULL)

    for (i = 0; i < nready; i++) {
        ev = &epevt_get()[i];

        if ((uintptr_t) ev->data.ptr & LINUX_EPOLL_FILTER_TAG) {
            /*
             * The descriptors that all the vnode knotes share: deliver as
             * many pending knotes as there is room for, keeping a slot for
             * each of the other ready descriptors. The rest stay pending
             * and keep the queue readable.
             */
            filt = (struct filter *) ((uintptr_t) ev->data.ptr & ~LINUX_EPOLL_FILTER_TAG);
            linux_vnode_collect(filt);
            room = nevents - nret - (nready - i - 1);
            while (room > 0 && (kn = linux_vnode_next_pending(filt)) != NULL) {
                if (deliver_knote(kq, kn, ev, &eventlist[nret], QOS_SLOT(nret), data)) {
                    nret++;
                    room--;
                }
            }
            linux_vnode_update_wake(filt);
            continue;
        }

        kn = (struct knote *) ev->data.ptr;
        /*
         * The knote may have been deleted or disabled by another thread
         * after epoll_wait() returned it. Such a knote must not be
         * delivered (the caller may already have freed its udata),
         * unless it has an event that was taken before (an EVFILT_MACHPORT
         * knote whose message was received before it was deleted).
         */
        if (((kn->kn_flags & KNFL_KNOTE_DELETED) || (kn->kev.flags & EV_DISABLE))
                && !linux_machport_deliverable(kn))
            continue;
        if (kn->kev.filter == 0) {
            dbg_puts("kevent copyout for zero filter, discarding!");
            continue;
        }
        if (deliver_knote(kq, kn, ev, &eventlist[nret], QOS_SLOT(nret), data))
            nret++;
    }

#undef QOS_SLOT

    linux_machport_after_copyout(kq);

    return (nret);
}

int
linux_kevent_copyout(struct kqueue *kq, int nready,
        struct kevent64_s *eventlist, int nevents)
{
    return linux_kevent_copyout_qos(kq, nready, eventlist, nevents, NULL, NULL);
}

int
linux_eventfd_init(struct eventfd *e)
{
    int evfd;

    evfd = kq_internal_fd(eventfd(0, 0));
    if (evfd < 0) {
        dbg_perror("eventfd");
        return (-1);
    }
    if (fcntl(evfd, F_SETFL, O_NONBLOCK) < 0) {
        dbg_perror("fcntl");
        __close_for_kqueue(evfd);
        return (-1);
    }
    e->ef_id = evfd;

    return (0);
}

void
linux_eventfd_close(struct eventfd *e)
{
    __close_for_kqueue(e->ef_id);
    e->ef_id = -1;
}

int
linux_eventfd_raise(struct eventfd *e)
{
    uint64_t counter;
    int rv = 0;

    dbg_puts("raising event level");
    counter = 1;
    if (write(e->ef_id, &counter, sizeof(counter)) < 0) {
        switch (errno) {
            case EAGAIN:    
                /* Not considered an error */
                break;

            case EINTR:
                rv = -EINTR;
                break;

            default:
                dbg_printf("write(2): %s", strerror(errno));
                rv = -1;
        }
    }
    return (rv);
}

int
linux_eventfd_lower(struct eventfd *e)
{
    uint64_t cur;
    ssize_t n;
    int rv = 0;

    /* Reset the counter */
    dbg_puts("lowering event level");
    n = read(e->ef_id, &cur, sizeof(cur));
    if (n < 0) {
        switch (errno) {
            case EAGAIN:    
                /* Not considered an error */
                break;

            case EINTR:
                rv = -EINTR;
                break;

            default:
                dbg_printf("read(2): %s", strerror(errno));
                rv = -1;
        }
    } else if (n != sizeof(cur)) {
        dbg_puts("short read");
        rv = -1;
    }

    return (rv);
}

int
linux_eventfd_descriptor(struct eventfd *e)
{
    return (e->ef_id);
}

int
linux_get_descriptor_type(struct knote *kn)
{
    socklen_t slen;
    struct stat sb;
    int i, lsock;

    /*
     * Test if the descriptor is a socket.
     */
    if (fstat(kn->kev.ident, &sb) < 0) {
        dbg_perror("fstat(2)");
        return (-1);
    }
    if (S_ISREG(sb.st_mode)) {
        kn->kn_flags |= KNFL_REGULAR_FILE;
        dbg_printf("fd %d is a regular file\n", (int)kn->kev.ident);
        return (0);
    }

    /*
     * Test if the socket is active or passive.
     */
    if (! S_ISSOCK(sb.st_mode))
        return (0);
    kn->kn_flags |= KNFL_SOCKET;

    slen = sizeof(lsock);
    lsock = 0;
    i = getsockopt(kn->kev.ident, SOL_SOCKET, SO_ACCEPTCONN, (char *) &lsock, &slen);
    if (i < 0) {
        switch (errno) {
            case ENOTSOCK:   /* same as lsock = 0 */
                return (0);
                break;
#ifdef DARLING
            /* Hack for WSL1 issue: https://github.com/microsoft/WSL/issues/8757 */
            case EINVAL:
                lsock = __darling_kqueue_get_listen_status(kn->kev.ident);
                break;
#endif
            default:
                dbg_perror("getsockopt(3)");
                return (-1);
        }
    }

    if (lsock)
        kn->kn_flags |= KNFL_PASSIVE_SOCKET;
    return (0);
}

char *
epoll_event_dump(struct epoll_event *evt)
{
    static __thread char buf[128];

    if (evt == NULL)
        return "(null)";

#define EPEVT_DUMP(attrib) \
    if (evt->events & attrib) \
       strcat(&buf[0], #attrib" ");

    snprintf(&buf[0], 128, " { data = %p, events = ", evt->data.ptr);
    EPEVT_DUMP(EPOLLIN);
    EPEVT_DUMP(EPOLLOUT);
#if defined(HAVE_EPOLLRDHUP)
    EPEVT_DUMP(EPOLLRDHUP);
#endif
    EPEVT_DUMP(EPOLLONESHOT);
    EPEVT_DUMP(EPOLLET);
    strcat(&buf[0], "}\n");

    return (&buf[0]);
#undef EPEVT_DUMP
}

int
epoll_update(int op, struct filter *filt, struct knote *kn, struct epoll_event *ev)
{
    dbg_printf("op=%d fd=%d events=%s", op, (int)kn->kev.ident, 
            epoll_event_dump(ev));
    if (epoll_ctl(filter_epfd(filt), op, kn->kev.ident, ev) < 0) {
        dbg_printf("epoll_ctl(2): %s", strerror(errno));
        return (-1);
    }

    return (0);
}

/*
 * Given a file descriptor, return the path to the file it refers to.
 */
int
linux_fd_to_path(char *buf, size_t bufsz, int fd)
{
#ifdef DARLING
    /*
     * The callers pass the path to inotify, whose wrapper takes a guest
     * path and translates it to the host path. readlink() on /proc/.../fd
     * would return the host path, which would then be translated a second
     * time. F_GETPATH returns the guest path.
     */
    char path[MAXPATHLEN];
    size_t len;

    if (fcntl(fd, F_GETPATH, path) < 0)
        return (-1);

    len = strlen(path);
    if (len >= bufsz) {
        errno = ENAMETOOLONG;
        return (-1);
    }

    memcpy(buf, path, len + 1);
    return ((int) len);
#else
    char path[1024];    //TODO: Maxpathlen, etc.

    if (snprintf(&path[0], sizeof(path), "/proc/%d/fd/%d", getpid(), fd) < 0)
        return (-1);

    memset(buf, 0, bufsz);
    return (readlink(path, buf, bufsz));
#endif
}

