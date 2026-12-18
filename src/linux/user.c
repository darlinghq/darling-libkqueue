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

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <string.h>
#include <unistd.h>

#include "sys/event.h"
#include "private.h"

/* NOTE: copy+pasted from linux_eventfd_raise() */
static int
eventfd_raise(int evfd)
{
    uint64_t counter;
    int rv = 0;

    dbg_puts("raising event level");
    counter = 1;
    if (write(evfd, &counter, sizeof(counter)) < 0) {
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

/*
 * Resets the counter of the (nonblocking) eventfd. Returns 1 if it was
 * raised, 0 if it was not, and -1 on error.
 */
static int
eventfd_lower(int evfd)
{
    uint64_t cur;
    ssize_t n;

    dbg_puts("lowering event level");
    do {
        n = read(evfd, &cur, sizeof(cur));
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        if (errno == EAGAIN)
            return (0);
        dbg_printf("read(2): %s", strerror(errno));
        return (-1);
    }
    if (n != sizeof(cur)) {
        dbg_puts("short read");
        return (-1);
    }
    return (1);
}

int
linux_evfilt_user_copyout(struct kevent64_s *dst, struct knote *src, void *ptr UNUSED)
{
    kevent_int_to_64(&src->kev, dst);
    dst->fflags &= ~NOTE_FFCTRLMASK;     //FIXME: Not sure if needed
    dst->fflags &= ~NOTE_TRIGGER;
    if (src->kev.flags & EV_ADD) {
        /* NOTE: True on FreeBSD but not consistent behavior with
           other filters. */
        dst->flags &= ~EV_ADD;
    }

    /*
     * A delivery consumes the trigger only for EV_CLEAR, EV_DISPATCH and
     * EV_ONESHOT. Any other user event stays triggered (level), and its
     * eventfd stays raised: it is reported on every wait until it is
     * disabled or deleted.
     *
     * Lower the eventfd first and clear NOTE_TRIGGER only once that has
     * worked, so that the flag never says "not triggered" while the
     * eventfd is still raised.
     */
    if (src->kev.flags & (EV_DISPATCH | EV_CLEAR | EV_ONESHOT)) {
        int rv = eventfd_lower(src->kdata.kn_eventfd);

        if (rv < 0)
            return (-1);
        if (rv == 0) {
            /*
             * Another thread waiting on this kqueue saw the same trigger
             * and has delivered it already. Report nothing, and do not
             * wait for the eventfd with the kqueue locked.
             */
            dst->filter = EVFILT_DROP;
            return (0);
        }
        src->kev.fflags &= ~NOTE_TRIGGER;
    }

    return (0);
}

int
linux_evfilt_user_knote_create(struct filter *filt, struct knote *kn)
{
    struct epoll_event ev;
    int evfd;

    /* Create an eventfd; copyout must never block on it */
    evfd = kq_internal_fd(eventfd(0, EFD_NONBLOCK));
    if (evfd < 0) {
        dbg_perror("eventfd");
        goto errout;
    }

    /* Add the eventfd to the epoll set */
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = kn;
    if (epoll_ctl(filter_epfd(filt), EPOLL_CTL_ADD, evfd, &ev) < 0) {
        dbg_perror("epoll_ctl(2)");
        goto errout;
    }

    kn->kdata.kn_eventfd = evfd;

    if (kn->kev.fflags & NOTE_TRIGGER) {
        eventfd_raise(evfd);
    }

    return (0);

errout:
    (void) __close_for_kqueue(evfd);
    kn->kdata.kn_eventfd = -1;
    return (-1);
}

int
linux_evfilt_user_knote_modify(struct filter *filt UNUSED, struct knote *kn, 
        const struct kevent64_s *kev)
{
    unsigned int ffctrl;
    unsigned int fflags;

    /* Excerpted from sys/kern/kern_event.c in FreeBSD HEAD */
    ffctrl = kev->fflags & NOTE_FFCTRLMASK;
    fflags = kev->fflags & NOTE_FFLAGSMASK;
    switch (ffctrl) {
        case NOTE_FFNOP:
            break;

        case NOTE_FFAND:
            kn->kev.fflags &= fflags;
            break;

        case NOTE_FFOR:
            kn->kev.fflags |= fflags;
            break;

        case NOTE_FFCOPY:
            kn->kev.fflags = fflags;
            break;

        default:
            /* NOTE_FFCTRLMASK is two bits, so all four values are
             * handled above; be defensive about out-of-range input. */
            errno = EINVAL;
            return (-1);
    }

    if ((!(kn->kev.flags & EV_DISABLE)) && kev->fflags & NOTE_TRIGGER) {
        kn->kev.fflags |= NOTE_TRIGGER;
        if (eventfd_raise(kn->kdata.kn_eventfd) < 0)
            return (-1);
    }

    return (0);
}

int
linux_evfilt_user_knote_delete(struct filter *filt, struct knote *kn)
{
    if (epoll_ctl(filter_epfd(filt), EPOLL_CTL_DEL, 
                kn->kdata.kn_eventfd, NULL) < 0) {
        dbg_perror("epoll_ctl(2)");
        return (-1);
    }
    if (__close_for_kqueue(kn->kdata.kn_eventfd) < 0) {
        dbg_perror("close(2)");
        return (-1);
    }
    dbg_printf("removed eventfd %d from the epollfd", kn->kdata.kn_eventfd); 
    kn->kdata.kn_eventfd = -1;

    return (0);
}

int
linux_evfilt_user_knote_enable(struct filter *filt, struct knote *kn)
{
    /* A registration that is still triggered fires again once enabled;
       knote_create() raises the eventfd for NOTE_TRIGGER. */
    return linux_evfilt_user_knote_create(filt, kn);
}

int
linux_evfilt_user_knote_disable(struct filter *filt, struct knote *kn)
{
    return linux_evfilt_user_knote_delete(filt, kn);
}

const struct filter evfilt_user = {
    EVFILT_USER,
    NULL,
    NULL,
    linux_evfilt_user_copyout,
    linux_evfilt_user_knote_create,
    linux_evfilt_user_knote_modify,
    linux_evfilt_user_knote_delete,
    linux_evfilt_user_knote_enable,
    linux_evfilt_user_knote_disable,   
};
