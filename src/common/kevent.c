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

/* To get asprintf(3) */
#define _GNU_SOURCE

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/types.h>
#include <string.h>
#include <time.h>

#include "private.h"

static const char *
kevent_filter_dump(const struct kevent64_s *kev)
{
    static __thread char buf[64];

    snprintf(&buf[0], sizeof(buf), "%d (%s)", 
            kev->filter, filter_name(kev->filter));
    return ((const char *) &buf[0]);
}

static const char *
kevent_fflags_dump(const struct kevent64_s *kev)
{
    static __thread char buf[1024];

#define KEVFFL_DUMP(attrib) \
    if (kev->fflags & attrib) \
    strncat((char *) &buf[0], #attrib" ", 64);

    snprintf(buf, sizeof(buf), "fflags=0x%04x (", kev->fflags);
    if (kev->filter == EVFILT_VNODE) {
        KEVFFL_DUMP(NOTE_DELETE);
        KEVFFL_DUMP(NOTE_WRITE);
        KEVFFL_DUMP(NOTE_EXTEND);
        KEVFFL_DUMP(NOTE_ATTRIB);
        KEVFFL_DUMP(NOTE_LINK);
        KEVFFL_DUMP(NOTE_RENAME);
    } else if (kev->filter == EVFILT_USER) {
        KEVFFL_DUMP(NOTE_FFNOP);
        KEVFFL_DUMP(NOTE_FFAND);
        KEVFFL_DUMP(NOTE_FFOR);
        KEVFFL_DUMP(NOTE_FFCOPY);
        KEVFFL_DUMP(NOTE_TRIGGER);
    }  else {
        strncat((char *) &buf[0], " ", 1);
    }
    buf[strlen(buf) - 1] = ')';

#undef KEVFFL_DUMP

    return ((const char *) &buf[0]);
}

static const char *
kevent_flags_dump(const struct kevent64_s *kev)
{
    static __thread char buf[1024];

#define KEVFL_DUMP(attrib) \
    if (kev->flags & attrib) \
	strncat((char *) &buf[0], #attrib" ", 64);

    snprintf(buf, sizeof(buf), "flags=0x%04x (", kev->flags);
    KEVFL_DUMP(EV_ADD);
    KEVFL_DUMP(EV_ENABLE);
    KEVFL_DUMP(EV_DISABLE);
    KEVFL_DUMP(EV_DELETE);
    KEVFL_DUMP(EV_ONESHOT);
    KEVFL_DUMP(EV_CLEAR);
    KEVFL_DUMP(EV_EOF);
    KEVFL_DUMP(EV_ERROR);
    KEVFL_DUMP(EV_DISPATCH);
    KEVFL_DUMP(EV_RECEIPT);
    buf[strlen(buf) - 1] = ')';

#undef KEVFL_DUMP

    return ((const char *) &buf[0]);
}

const char *
kevent_dump(const struct kevent64_s *kev)
{
    static __thread char buf[1024];

    snprintf((char *) &buf[0], sizeof(buf), 
            "{ ident=%d, filter=%s, %s, %s, data=%d, udata=%llx }",
            (u_int) kev->ident,
            kevent_filter_dump(kev),
            kevent_flags_dump(kev),
            kevent_fflags_dump(kev),
            (int) kev->data,
            kev->udata);

    return ((const char *) &buf[0]);
}

static int
kevent_copyin_one_qos(struct kqueue *kq, const struct kevent64_s *src, int32_t qos)
{
    struct knote  *kn = NULL;
    struct filter *filt;
    int rv = 0;

    if (filter_lookup(&filt, kq, src->filter) < 0) 
        return (-1);

    dbg_printf("src=%s", kevent_dump(src));

    kn = knote_lookup(filt, src);
    dbg_printf("knote_lookup: ident %d == %p", (int)src->ident, kn);
    if (kn == NULL) {
        if (src->flags & EV_ADD) {
            if ((kn = knote_new(filt)) == NULL) {
                errno = ENOENT;
                return (-1);
            }
            kevent_64_to_int(src, &kn->kev);
            kn->kev.qos = qos;
            kn->kev.flags &= ~EV_ENABLE;
            kn->kev.flags |= EV_ADD;//FIXME why?
			kn->kn_kq = kq;
            assert(filt->kn_create);

            // TODO: actually handle EV_VANISHED
            // this is necessary for now because if we pass back EV_VANISHED, it indicates
            // the source has vanished. we want to do that once we start properly handling it and checking for it,
            // but at the moment it just confuses clients
            kn->kev.flags &= ~EV_VANISHED;

            errno = 0;
            if (filt->kn_create(filt, kn) < 0) {
                // keep the filter's own reason (a process that does not exist is ESRCH, which callers expect)
                int create_errno = errno != 0 ? errno : EBADF;
                knote_release(kn);
                errno = create_errno;
                return (-1);
            } 
            knote_insert(filt, kn);
            dbg_printf("created kevent %s", kevent_dump(src));

/* XXX- FIXME Needs to be handled in kn_create() to prevent races */
            if (src->flags & EV_DISABLE) {
                kn->kev.flags |= EV_DISABLE;
                return (filt->kn_disable(filt, kn));
            }
            //........................................

            return (0);
        } else {
            dbg_printf("no entry found for ident=%u", (unsigned int)src->ident); 
            errno = ENOENT;
            return (-1);
        }
    }

    /*
     * EV_DELETE together with EV_DISPATCH2 on a disabled EV_DISPATCH2
     * knote (typically one that has just been delivered) defers the
     * deletion until the knote is enabled again, and reports EINPROGRESS
     * (see EV_DISPATCH2 in <sys/event.h>). The owner of the udata may only
     * reclaim it once the deletion has completed.
     */
    if ((src->flags & EV_DELETE) && !(src->flags & EV_ENABLE) &&
            (src->flags & EV_DISPATCH2) == EV_DISPATCH2 &&
            (kn->kev.flags & EV_DISPATCH2) == EV_DISPATCH2 &&
            (kn->kev.flags & EV_DISABLE)) {
        kn->kn_flags |= KNFL_DEFER_DELETE;
        errno = EINPROGRESS;
        return (-1);
    }

    if ((src->flags & EV_DELETE) || ((kn->kn_flags & KNFL_DEFER_DELETE) && (src->flags & EV_ENABLE))) {
        rv = knote_delete(filt, kn);
        dbg_printf("knote_delete returned %d", rv);
        /*
         * The filter may keep an event that already took a message off its source (a mach port event
         * the server processed while a thread waited). It is delivered after this deletion, so the
         * deletion is deferred like one of a disabled knote: EINPROGRESS now, and the event, flagged
         * EV_DELETE as in xnu, ends the knote. The owner of the udata reclaims it only then.
         * The knote is not freed before kqueue_cleanup(), so its flags can be read here.
         */
        if (rv == 0 && (src->flags & EV_DELETE) && !(src->flags & EV_ENABLE) &&
                (src->flags & EV_DISPATCH2) == EV_DISPATCH2 &&
                (kn->kev.flags & EV_DISPATCH2) == EV_DISPATCH2 &&
                (kn->kn_flags & KNFL_LATE_EVENT)) {
            kn->kn_flags |= KNFL_LATE_DELETE_ACK;
            errno = EINPROGRESS;
            return (-1);
        }
        return (rv);
    }

    int was_disabled = kn->kev.flags & EV_DISABLE;

    /* EV_ADD updates an existing registration, including when the caller
     * also enables or disables it. In particular, libdispatch rearms timers
     * with EV_ADD | EV_ENABLE; enabling the old registration alone leaves
     * its previous deadline and user data in place. */
    if (src->flags & EV_ADD) {
        kn->kev.udata = src->udata;
        rv = filt->kn_modify(filt, kn, src);
        dbg_printf("kn_modify returned %d", rv);
        if (rv < 0)
            return (rv);
        if (qos)
            kn->kev.qos = qos;
        /* Filter updates may copy flags. Preserve the actual registration
         * state until the transition below has reached the backend. */
        if (was_disabled)
            kn->kev.flags |= EV_DISABLE;
        else
            kn->kev.flags &= ~EV_DISABLE;
    }

    if (src->flags & EV_DISABLE) {
        kn->kev.flags |= EV_DISABLE;
        if (!was_disabled)
            rv = filt->kn_disable(filt, kn);
        dbg_printf("kn_disable returned %d", rv);
    } else if (src->flags & (EV_ENABLE | EV_ADD)) {
        kn->kev.flags &= ~EV_DISABLE;
        if (was_disabled)
            rv = filt->kn_enable(filt, kn);
        dbg_printf("kn_enable returned %d", rv);
    } else if (!(src->flags & EV_ADD) && (src->flags == 0 || src->flags & EV_RECEIPT)) {
        kn->kev.udata = src->udata;
        rv = filt->kn_modify(filt, kn, src);
        dbg_printf("kn_modify returned %d", rv);
    }

    return (rv);
}

int
kevent_copyin_one(struct kqueue *kq, const struct kevent64_s *src)
{
    return kevent_copyin_one_qos(kq, src, 0);
}

/** @return number of events added to the eventlist */
static int
kevent_copyin(struct kqueue *kq, const struct kevent64_s *src, int nchanges,
        struct kevent64_s *eventlist, int nevents,
        const struct kevent_qos_s *change_qos, struct kevent_qos_s *event_qos)
{
    int status, nret;

    dbg_printf("nchanges=%d nevents=%d", nchanges, nevents);

    /* TODO: refactor, this has become convoluted to support EV_RECEIPT */
    for (nret = 0; nchanges > 0; src++, nchanges--) {
        int32_t qos = 0;
#ifdef DARLING
        if (change_qos)
            qos = (change_qos++)->qos;
#endif

        if (kevent_copyin_one_qos(kq, src, qos) < 0) {
            dbg_printf("errno=%s",strerror(errno));
            status = errno;
            goto err_path;
        } else {
            if (src->flags & EV_RECEIPT) {
                status = 0;
                goto err_path;
            }
        }

        continue;

err_path:
        if (nevents > 0) {
            /* A caller may pass one array as both changelist and eventlist;
             * the copy would then be a self-memcpy. The kev is already in
             * place in that case, so only copy when the pointers differ. */
            if (eventlist != src)
                memcpy(eventlist, src, sizeof(*src));
            eventlist->data = status;
            /* Preserve the operation in its receipt so callers can tell
             * which change failed. System flags are supplied by kqueue. */
            eventlist->flags = (eventlist->flags & ~EV_SYSFLAGS) | EV_ERROR;
#ifdef DARLING
            if (event_qos) {
                event_qos[nret].qos = qos;
                event_qos[nret].ext[2] = event_qos[nret].ext[3] = 0;
            }
#endif
            nevents--;
            eventlist++;
            nret++;
        } else if (status != 0) {
            errno = status;
            return (-1);
        }
        /* A successful receipt needs output space only to report it. Keep
         * applying changes when the caller requests no more output events. */
    }

    return (nret);
}

static void
kevent_to_64(const struct kevent* ev, struct kevent64_s* ev64)
{
	ev64->ident = ev->ident;
	ev64->filter = ev->filter;
	ev64->flags = ev->flags;
	ev64->fflags = ev->fflags;
	ev64->data = ev->data;
	ev64->udata = (uint64_t)(uintptr_t) ev->udata;
	ev64->ext[0] = ev64->ext[1] = 0;
}

static void
kevent_from_64(struct kevent* ev, const struct kevent64_s* ev64)
{
	ev->ident = ev64->ident;
	ev->filter = ev64->filter;
	ev->flags = ev64->flags;
	ev->fflags = ev64->fflags;
	ev->data = ev64->data;
	ev->udata = (void*) ev64->udata;
}

void kevent_64_to_int(const struct kevent64_s* e64, struct kevent_internal_s* eint)
{
	eint->ident = e64->ident;
	eint->filter = e64->filter;
	eint->flags = e64->flags;
	eint->fflags = e64->fflags;
	eint->data = e64->data;
	eint->udata = e64->udata;
	eint->ext[0] = e64->ext[0];
	eint->ext[1] = e64->ext[1];
	eint->ext[2] = eint->ext[3] = 0;
}

void kevent_int_to_64(const struct kevent_internal_s* eint, struct kevent64_s* e64)
{
	e64->ident = eint->ident;
	e64->filter = eint->filter;
	e64->flags = eint->flags;
	e64->fflags = eint->fflags;
	e64->data = eint->data;
	e64->udata = eint->udata;
	e64->ext[0] = eint->ext[0];
	e64->ext[1] = eint->ext[1];
}

int VISIBLE
kevent_impl(int kqfd, const struct kevent *changelist, int nchanges,
        struct kevent *eventlist, int nevents,
        const struct timespec *timeout)
{
    struct kevent64_s* changelist64 = NULL;
    struct kevent64_s* eventlist64 = NULL;
    int rv;

    if (eventlist && nevents > 0)
        eventlist64 = (struct kevent64_s*) __builtin_alloca(nevents * sizeof(struct kevent64_s));

    if (changelist && nchanges > 0)
    {
        int i;

        changelist64 = (struct kevent64_s*) __builtin_alloca(nchanges * sizeof(struct kevent64_s));

        for (i = 0; i < nchanges; i++)
            kevent_to_64(&changelist[i], &changelist64[i]);
    }

    rv = kevent64(kqfd, changelist64, nchanges, eventlist64, nevents, 0, timeout);

    if (rv > 0)
    {
        int i;

        for (i = 0; i < rv; i++)
            kevent_from_64(&eventlist[i], &eventlist64[i]);
    }

    // Replaced malloc with alloca
    // free(changelist64);
    // free(eventlist64);
    return rv;
}

extern pthread_mutex_t kq_mtx;

/* Older backends only write the note priority into the QoS array. */
const int VISIBLE kevent64_qos_returns_message_priority = 1;
const int VISIBLE kevent64_qos_returns_mach_auxiliary = 1;

int VISIBLE
kevent64_qos_data_impl(int kqfd, const struct kevent64_s *changelist, int nchanges,
        struct kevent64_s *eventlist, int nevents,
        unsigned int flags,
        const struct timespec *timeout,
        const struct kevent_qos_s *change_qos, struct kevent_qos_s *event_qos,
        void *data_out, size_t *data_available)
{
    struct kevent_data_area data = {0};

    if (data_available != NULL) {
        data.base = (uintptr_t)data_out;
        data.remaining = *data_available;
#ifdef DARLING
        data.stack = (flags & KEVENT_FLAG_STACK_DATA) != 0;
#endif
        if (data.remaining > UINTPTR_MAX - data.base) {
            errno = EFAULT;
            return (-1);
        }
    }

    struct kqueue *kq;
    struct timespec timeout_zero = { 0, 0 };
    int rv = 0;
    int ret = 0;
#ifndef NDEBUG
    static unsigned int _kevent_counter = 0;
    unsigned int myid = 0;

    (void) myid;
#endif

    pthread_mutex_lock(&kq_mtx);

    /* Convert the descriptor into an object pointer */
    kq = kqueue_lookup(kqfd);
    if (kq == NULL) {
        pthread_mutex_unlock(&kq_mtx);
        errno = EBADF;
        return (-1);
    }

    kqueue_addref(kq);

    pthread_mutex_unlock(&kq_mtx);

#ifndef NDEBUG
    if (DEBUG_KQUEUE) {
        myid = atomic_inc(&_kevent_counter);
        dbg_printf("--- kevent %u --- (nchanges = %d, nevents = %d)", myid, nchanges, nevents);
    }
#endif

    /*
     * Process each kevent on the changelist.
     */
    if (nchanges > 0) {
        kqueue_lock(kq);
        rv = kevent_copyin(kq, changelist, nchanges, eventlist, nevents, change_qos, event_qos);
        kqueue_unlock(kq);
        dbg_printf("(%u) changelist: rv=%d", myid, rv);
        if (rv < 0)
            goto out;
        if (rv > 0) {
            eventlist += rv;
            nevents -= rv;
            ret += rv;

            // On macOS / BSD: if an error occurred while processing changelist,
            // kevent() returns immediately with the errors in eventlist without waiting.
            goto out;
        }
    }

    rv = 0;
    
    /*
     * Wait for events and copy them to the eventlist
     */
    if (nevents > MAX_KEVENT)
        nevents = MAX_KEVENT;
    if ((flags & KEVENT_FLAG_ERROR_EVENTS) == 0 && nevents > 0) {
        const struct timespec* ts = (flags & KEVENT_FLAG_IMMEDIATE) ? (&timeout_zero) : timeout;
        struct timespec deadline, remaining;

        /* a wakeup whose events are all dropped must not end a timed wait early */
        if (ts != NULL && (ts->tv_sec != 0 || ts->tv_nsec != 0)) {
            clock_gettime(CLOCK_MONOTONIC, &deadline);
            deadline.tv_sec += ts->tv_sec;
            deadline.tv_nsec += ts->tv_nsec;
            if (deadline.tv_nsec >= 1000000000) {
                deadline.tv_sec++;
                deadline.tv_nsec -= 1000000000;
            }
        }
again:
        /*
         * The events returned by kevent_wait() point at knotes. Another
         * thread may delete one of them before we copy it out, so knotes
         * queued for freeing are only reclaimed once no thread is waiting.
         */
        const struct timespec* wait_ts = ts;

        kqueue_lock(kq);
        kq->kq_waiters++;
        if (kqops.kevent_wait_enter != NULL && kqops.kevent_wait_enter(kq))
            wait_ts = &timeout_zero;
        kqueue_unlock(kq);

        rv = kqops.kevent_wait(kq, nevents, wait_ts);
        dbg_printf("kqops.kevent_wait returned %d", rv);

        kqueue_lock(kq);
        kq->kq_waiters--;
        if (kqops.kevent_wait_exit != NULL)
            rv = kqops.kevent_wait_exit(kq, rv, nevents);
        if (fastpath(rv > 0)) {
            if (event_qos && kqops.kevent_copyout_qos)
                rv = kqops.kevent_copyout_qos(kq, rv, eventlist, nevents, event_qos,
                        data_available ? &data : NULL);
            else
                rv = kqops.kevent_copyout(kq, rv, eventlist, nevents);
            ret += rv;
        }

        kqueue_cleanup(kq);
        kqueue_unlock(kq);

        if (rv == 0) {
            /* Timeout reached */
            /* Avoid returning 0 when waiting indefinitely in case of spurious wakeups */
            if (ts == NULL)
                goto again;
            if (ts->tv_sec != 0 || ts->tv_nsec != 0) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                remaining.tv_sec = deadline.tv_sec - now.tv_sec;
                remaining.tv_nsec = deadline.tv_nsec - now.tv_nsec;
                if (remaining.tv_nsec < 0) {
                    remaining.tv_sec--;
                    remaining.tv_nsec += 1000000000;
                }
                if (remaining.tv_sec > 0 || (remaining.tv_sec == 0 && remaining.tv_nsec > 0)) {
                    ts = &remaining;
                    goto again;
                }
            }
        } else {
            dbg_printf("(%u) kevent_wait failed", myid);
            goto out;
        }
    }

#ifndef NDEBUG
    if (DEBUG_KQUEUE) {
        int n;

        dbg_printf("(%u) returning %d events", myid, rv);
        for (n = 0; n < rv; n++) {
	    dbg_printf("(%u) eventlist[%d] = %s", myid, n, kevent_dump(&eventlist[n]));
        }
    }
#endif

out:
    dbg_printf("--- END kevent %u ret %d ---", myid, (rv < 0) ? rv : ret);

	// FIXME: optimize this; we shouldn't be grabbing the kq_mtx every time we delref a kqueue.
	//        this is just a quick-and-dirty fix because kqueue_delref can call kqueue_free,
    //        which needs the kq_mtx to be held.
    pthread_mutex_lock(&kq_mtx);
    kqueue_delref(kq);
    pthread_mutex_unlock(&kq_mtx);

    if (rv >= 0 && data_available != NULL)
        *data_available = data.remaining;
    return (rv < 0) ? rv : ret;
}

int VISIBLE
kevent64_qos_impl(int kqfd, const struct kevent64_s *changelist, int nchanges,
        struct kevent64_s *eventlist, int nevents,
        unsigned int flags,
        const struct timespec *timeout,
        const struct kevent_qos_s *change_qos, struct kevent_qos_s *event_qos)
{
    return kevent64_qos_data_impl(kqfd, changelist, nchanges, eventlist, nevents, flags,
            timeout, change_qos, event_qos, NULL, NULL);
}

int VISIBLE
kevent64_impl(int kqfd, const struct kevent64_s *changelist, int nchanges,
        struct kevent64_s *eventlist, int nevents,
        unsigned int flags, const struct timespec *timeout)
{
    return kevent64_qos_impl(kqfd, changelist, nchanges, eventlist, nevents, flags,
            timeout, NULL, NULL);
}
