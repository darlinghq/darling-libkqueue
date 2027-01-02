/*
 * Copyright (c) 2009 Mark Heily <mark@heily.com>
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

#include <limits.h>
#ifdef DARLING
#include <poll.h>
#endif

#include "private.h"

#ifdef DARLING
#include <darling/emulation/linux_premigration/ext/for-libkqueue.h>
#endif

#if HAVE_SYS_SIGNALFD_H
# include <sys/signalfd.h>
#else
#define signalfd(a,b,c) syscall(SYS_signalfd, (a), (b), (c))
#define SFD_NONBLOCK 04000
struct signalfd_siginfo
{
  uint32_t ssi_signo;
  int32_t ssi_errno;
  int32_t ssi_code;
  uint32_t ssi_pid;
  uint32_t ssi_uid;
  int32_t ssi_fd;
  uint32_t ssi_tid;
  uint32_t ssi_band;
  uint32_t ssi_overrun;
  uint32_t ssi_trapno;
  int32_t ssi_status;
  int32_t ssi_int;
  uint64_t ssi_ptr;
  uint64_t ssi_utime;
  uint64_t ssi_stime;
  uint64_t ssi_addr;
  uint8_t __pad[48];
};
#endif

/* Discards the pending signals and returns how many there were. */
static int
signalfd_reset(int sigfd)
{
    struct signalfd_siginfo sig;
    ssize_t n;
    int count = 0;

    for (;;) {
        n = read(sigfd, &sig, sizeof(sig));
        if (n == sizeof(sig)) {
            count++;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EWOULDBLOCK)
            return (count);
        dbg_perror("read(2) from signalfd");
        abort();
    }
}

#ifdef DARLING
/* The syscall, which is all that libsystem_kernel has of sigaction(). */
extern int __sigaction(int signum, const void *act, struct sigaction *old);

/*
 * macOS discards an ignored signal also while every thread blocks it, so the
 * filter takes such a signal from the pending set. Linux would keep it there
 * and merge later ones into it, and they would not be counted.
 */
static bool
signal_ignored(int signum)
{
    struct sigaction old;

    return (__sigaction(signum, NULL, &old) == 0 && old.sa_handler == SIG_IGN);
}

/*
 * A signal filter records every attempt to deliver the signal to the
 * process, whatever its disposition, and only observes it: the signal is
 * delivered, or stays pending, as without the filter. A signal that a thread
 * takes (even to ignore it) is counted on this eventfd. One that stays
 * pending because every thread blocks it is seen on the signalfd, which is
 * only read for an ignored signal: otherwise that would take the signal from
 * the process.
 */
static int
sigeventfd_create(int epfd, void *ptr, int signum)
{
    struct epoll_event ev;
    int evfd;
    int rv;

    evfd = kq_internal_fd(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (evfd < 0) {
        dbg_perror("eventfd(2)");
        return (-1);
    }

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = ptr;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, evfd, &ev) < 0) {
        dbg_perror("epoll_ctl(2)");
        (void) __close_for_kqueue(evfd);
        return (-1);
    }

    rv = _signal_watch_4libkqueue(signum, evfd);
    if (rv < 0) {
        dbg_printf("cannot watch signal %d: %d", signum, rv);
        (void) epoll_ctl(epfd, EPOLL_CTL_DEL, evfd, NULL);
        (void) __close_for_kqueue(evfd);
        return (-1);
    }

    return (evfd);
}

static void
sigeventfd_delete(int epfd, int evfd, int signum)
{
    _signal_unwatch_4libkqueue(signum, evfd);
    if (epfd >= 0)
        (void) epoll_ctl(epfd, EPOLL_CTL_DEL, evfd, NULL);
    (void) __close_for_kqueue(evfd);
}

/* Returns how many signals were counted since the last call. */
static int
sigeventfd_reset(int evfd)
{
    uint64_t count;
    ssize_t n;

    do {
        n = read(evfd, &count, sizeof(count));
    } while (n < 0 && errno == EINTR);

    if (n != sizeof(count))
        return (0);
    return (count > INT_MAX) ? INT_MAX : (int) count;
}

static bool
signalfd_pending(int sigfd)
{
    struct pollfd pfd = { .fd = sigfd, .events = POLLIN };

    return (poll(&pfd, 1, 0) > 0);
}
#endif

static int
signalfd_add(int epfd, int sigfd, void *ptr)
{
    struct epoll_event ev;
    int rv;

    /* Add the signalfd to the kqueue's epoll descriptor set */
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
#ifdef DARLING
    /* It stays readable while the signal is pending: only wake up when one arrives. */
    ev.events |= EPOLLET;
#endif
    ev.data.ptr = ptr;
    rv = epoll_ctl(epfd, EPOLL_CTL_ADD, sigfd, &ev);
    if (rv < 0) {
        dbg_perror("epoll_ctl(2)");
        return (-1);
    }

    return (0);
}

static int
signalfd_create(int epfd, void *ptr, int signum)
{
    static int flags = SFD_NONBLOCK;
    sigset_t sigmask;
    int sigfd;

    /* Create a signalfd */
    sigemptyset(&sigmask);
    sigaddset(&sigmask, signum);
    sigfd = kq_internal_fd(signalfd(-1, &sigmask, flags));

    /* WORKAROUND: Flags are broken on kernels older than Linux 2.6.27 */
    if (sigfd < 0 && errno == EINVAL && flags != 0) {
        flags = 0;
        sigfd = kq_internal_fd(signalfd(-1, &sigmask, flags));
    }
    if (sigfd < 0) {
        dbg_perror("signalfd(2)");
        goto errout;
    }
    fcntl(sigfd, F_SETFD, FD_CLOEXEC);

#ifndef DARLING
    /* Block the signal handler from being invoked */
    if (sigprocmask(SIG_BLOCK, &sigmask, NULL) < 0) {
        dbg_perror("sigprocmask(2)");
        goto errout;
    }

    signalfd_reset(sigfd);
#endif

    if (signalfd_add(epfd, sigfd, ptr) < 0)
        goto errout;

    dbg_printf("added sigfd %d to epfd %d (signum=%d)", sigfd, epfd, signum);

    return (sigfd);

errout:
    (void) __close_for_kqueue(sigfd);
    return (-1);
}

int
evfilt_signal_copyout(struct kevent64_s *dst, struct knote *src, void *x UNUSED)
{
    int count;

#ifdef DARLING
    count = sigeventfd_reset(src->kn_sigeventfd);
    if (signal_ignored(src->kev.ident)) {
        int pending = signalfd_reset(src->kdata.kn_signalfd);

        /* The other kqueues which watch the signal no longer see it. */
        if (pending > 0)
            _signal_taken_4libkqueue(src->kev.ident, src->kn_sigeventfd, pending);
        count += pending;
        src->kn_sigreported = false;
    }
    /* Without a signal that was reported while it was pending, the count is complete. */
    else if (count == 0 || src->kn_sigreported) {
        if (count > 0) {
            /* This is the one that was reported. */
            count--;
            src->kn_sigreported = false;
        }
        if (!src->kn_sigreported && signalfd_pending(src->kdata.kn_signalfd)) {
            count++;
            src->kn_sigreported = true;
        }
    }
#else
    count = signalfd_reset(src->kdata.kn_signalfd);
#endif

    kevent_int_to_64(&src->kev, dst);
    if (count == 0) {
        /* Nothing new: every signal was counted before. */
        dst->filter = EVFILT_DROP;
        return (0);
    }
    /* The number of times the signal occurred since the last report. */
    dst->data = count;

    return (0);
}

int
evfilt_signal_knote_create(struct filter *filt, struct knote *kn)
{
    int fd;

    kn->kn_sigeventfd = -1;
    fd = signalfd_create(filter_epfd(filt), kn, kn->kev.ident);
    if (fd > 0) {
        kn->kev.flags |= EV_CLEAR;
        kn->kdata.kn_signalfd = fd;
#ifdef DARLING
        kn->kn_sigeventfd = sigeventfd_create(filter_epfd(filt), kn, kn->kev.ident);
        if (kn->kn_sigeventfd < 0) {
            (void) epoll_ctl(filter_epfd(filt), EPOLL_CTL_DEL, fd, NULL);
            (void) __close_for_kqueue(fd);
            kn->kdata.kn_signalfd = -1;
            return (-1);
        }
        /* The filter does not report a signal that was pending before it. */
        if (signal_ignored(kn->kev.ident)) {
            int pending = signalfd_reset(fd);

            if (pending > 0)
                _signal_taken_4libkqueue(kn->kev.ident, -1, pending);
            kn->kn_sigreported = false;
        } else {
            kn->kn_sigreported = signalfd_pending(fd);
        }
#endif
        return (0);
    } else {
        kn->kdata.kn_signalfd = -1;
        return (-1);
    }
}

int
evfilt_signal_knote_modify(struct filter *filt UNUSED, 
        struct knote *kn UNUSED, 
        const struct kevent64_s *kev UNUSED)
{
    /* Nothing to do since the signal number does not change. */

    return (0);
}

int
evfilt_signal_knote_delete(struct filter *filt, struct knote *kn)
{
    const int sigfd = kn->kdata.kn_signalfd;

    /* Needed so that delete() can be called twice */
    if (kn->kdata.kn_signalfd == -1)
        return (0);

#ifdef DARLING
    /* Stop counting first: after a fork, the epoll set below is gone. */
    if (kn->kn_sigeventfd >= 0) {
        sigeventfd_delete(filter_epfd(filt), kn->kn_sigeventfd, kn->kev.ident);
        kn->kn_sigeventfd = -1;
    }
#endif

    /* The descriptor is not in the epoll set while the knote is disabled. */
    if (epoll_ctl(filter_epfd(filt), EPOLL_CTL_DEL, sigfd, NULL) < 0 && errno != ENOENT) {
        dbg_perror("epoll_ctl(2)");
        return (-1);
    }

    if (__close_for_kqueue(sigfd) < 0) {
        dbg_perror("close(2)");
        return (-1);
    }

    /* NOTE: This does not call sigprocmask(3) to unblock the signal. */
    kn->kdata.kn_signalfd = -1;

    return (0);
}

/*
 * Disabling a signal knote only stops it from waking kevent(): the signal
 * keeps being recorded, as kqueue(2) describes ("the number of times the
 * signal occurred since the last call"), and is reported once the knote is
 * enabled again. An EV_DISPATCH knote is disabled while its event is being
 * handled, so signals that arrive then must not be lost.
 */
int
evfilt_signal_knote_disable(struct filter *filt, struct knote *kn)
{
    dbg_printf("disabling ident %u", (unsigned int) kn->kev.ident);

    if (kn->kdata.kn_signalfd == -1)
        return (0);
    (void) epoll_ctl(filter_epfd(filt), EPOLL_CTL_DEL, kn->kdata.kn_signalfd, NULL);
#ifdef DARLING
    if (kn->kn_sigeventfd >= 0)
        (void) epoll_ctl(filter_epfd(filt), EPOLL_CTL_DEL, kn->kn_sigeventfd, NULL);
#endif
    return (0);
}

int
evfilt_signal_knote_enable(struct filter *filt, struct knote *kn)
{
    dbg_printf("enabling ident %u", (unsigned int) kn->kev.ident);

    if (kn->kdata.kn_signalfd == -1)
        return evfilt_signal_knote_create(filt, kn);

    /* A descriptor with a pending count is reported right away. */
    if (signalfd_add(filter_epfd(filt), kn->kdata.kn_signalfd, kn) < 0 && errno != EEXIST)
        return (-1);
#ifdef DARLING
    if (kn->kn_sigeventfd >= 0) {
        struct epoll_event ev;

        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = kn;
        if (epoll_ctl(filter_epfd(filt), EPOLL_CTL_ADD, kn->kn_sigeventfd, &ev) < 0 && errno != EEXIST)
            return (-1);
    }
#endif
    return (0);
}


const struct filter evfilt_signal = {
    EVFILT_SIGNAL,
    NULL,
    NULL,
    evfilt_signal_copyout,
    evfilt_signal_knote_create,
    evfilt_signal_knote_modify,
    evfilt_signal_knote_delete,
    evfilt_signal_knote_enable,
    evfilt_signal_knote_disable,         
};
