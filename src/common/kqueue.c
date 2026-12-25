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
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/types.h>
#include <string.h>

#include "private.h"

#ifdef DARLING
#include <darling/emulation/linux_premigration/ext/for-libkqueue.h>
#include "../darling/listenregistry.h"
#endif

int DEBUG_KQUEUE = 0;
char *KQUEUE_DEBUG_IDENT = "KQ";

#ifdef _WIN32
static LONG kq_init_begin = 0;
static int kq_init_complete = 0;
#else
pthread_mutex_t kq_mtx = PTHREAD_MUTEX_INITIALIZER;
pthread_once_t kq_is_initialized = PTHREAD_ONCE_INIT;
#endif

static unsigned int
get_fd_limit(void)
{
#ifdef _WIN32
    /* actually windows should be able to hold
       way more, as they use HANDLEs for everything.
       Still this number should still be sufficient for
       the provided number of kqueue fds.
       */
    return 65536;
#else
    struct rlimit rlim;
    
    if (getrlimit(RLIMIT_NOFILE, &rlim) < 0) {
        dbg_perror("getrlimit(2)");
        return (65536);
    } else {
        if (rlim.rlim_max > 65536)
            return (65536);
        return (rlim.rlim_max);
    }
#endif
}

static struct map *kqmap;

void
libkqueue_init(void)
{
#ifdef NDEBUG
    DEBUG_KQUEUE = 0;
#else
    char *s = getenv("KQUEUE_DEBUG");
    if (s != NULL && strlen(s) > 0) {
        DEBUG_KQUEUE = 1;

#ifdef _WIN32
    /* Initialize the Winsock library */
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2,2), &wsaData) != 0) 
        abort();
#endif

# if defined(_WIN32) && !defined(__GNUC__)
	/* Enable heap surveillance */
	{
		int tmpFlag = _CrtSetDbgFlag( _CRTDBG_REPORT_FLAG );
		tmpFlag |= _CRTDBG_CHECK_ALWAYS_DF;
		_CrtSetDbgFlag(tmpFlag);
	}
# endif /* _WIN32 */
    }
#endif

   kqmap = map_new(get_fd_limit()); // INT_MAX
   if (kqmap == NULL)
       abort(); 
   if (knote_init() < 0)
       abort();
   dbg_puts("library initialization complete");
#ifdef _WIN32
   kq_init_complete = 1;
#endif
}

#if DEADWOOD
static int
kqueue_cmp(struct kqueue *a, struct kqueue *b)
{
    return memcmp(&a->kq_id, &b->kq_id, sizeof(int)); 
}
#endif

/* Every kqueue not yet freed, whether a number still names it or not; protected by kq_mtx */
static LIST_HEAD(, kqueue) kq_live_list;

void kqueue_cleanup(struct kqueue* kq)
{
    struct knote *next, *tmp;

    /* A waiter may still hold a pointer to a knote on this list */
    if (kq->kq_waiters != 0)
        return;

    for (next = kq->kq_tofree.lh_first; next != NULL; next = tmp)
    {
        tmp = next->kn_entries2free.le_next;
        free(next);
    }
    LIST_INIT(&kq->kq_tofree);
}

static void kqueue_free_cb(int kqfd, void* kqptr, void* private) {
	if (kqptr == private) {
		map_delete(kqmap, kqfd);
	}
};

/* Must hold the kqtree_mtx when calling this */
void
kqueue_free(struct kqueue *kq)
{
	LIST_REMOVE(kq, kq_live);
	kqueue_cleanup(kq);
	// XXX: we should be doing this more efficiently (i.e. without walking through all open kqueues)
	map_foreach(kqmap, kqueue_free_cb, kq);
    filter_unregister_all(kq);
    kqueue_cleanup(kq);
    kqops.kqueue_free(kq);
    free(kq);
}

struct kqueue *
kqueue_lookup(int kq)
{
    return ((struct kqueue *) map_lookup(kqmap, kq));
}

int VISIBLE
kqueue_close(int kqfd)
{
	int result = 0;

    if (kqmap == NULL)
        return 0;

    pthread_mutex_lock(&kq_mtx);

    struct kqueue* kq = kqueue_lookup(kqfd);
	if (kq != NULL) {
		result = 1;
#ifdef DARLING
		/* only this number: duplicates keep the kqueue */
		map_delete(kqmap, kqfd);
		__close_for_kqueue(kqfd);
#endif
		kqueue_delref(kq);
	}
    pthread_mutex_unlock(&kq_mtx);

	return result;
}

#ifdef DARLING
bool VISIBLE
kqueue_has_notes(int kqfd)
{
    bool has_notes = false;

    pthread_mutex_lock(&kq_mtx);
    struct kqueue *kq = kqmap != NULL ? kqueue_lookup(kqfd) : NULL;
    if (kq != NULL)
        kqueue_addref(kq);
    pthread_mutex_unlock(&kq_mtx);
    if (kq == NULL)
        return false;

    kqueue_lock(kq);
    for (int i = 0; i < EVFILT_SYSCOUNT; ++i) {
        if (!RB_EMPTY(&kq->kq_filt[i].kf_knote)) {
            has_notes = true;
            break;
        }
    }
    kqueue_unlock(kq);

    pthread_mutex_lock(&kq_mtx);
    kqueue_delref(kq);
    pthread_mutex_unlock(&kq_mtx);
    return has_notes;
}

bool VISIBLE
kqueue_set_close_notify(int kqfd, int eventfd)
{
    pthread_mutex_lock(&kq_mtx);
    struct kqueue *kq = kqmap != NULL ? kqueue_lookup(kqfd) : NULL;
    if (kq != NULL)
        __atomic_store_n(&kq->kq_close_notify, eventfd, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&kq_mtx);
    return kq != NULL;
}
#endif

struct kqueue_close_context {
	// optimization to avoid allocations in most cases
	struct kqueue* kqs_to_check_buffer[32];
	struct kqueue** kqs_to_check;
	size_t buffer_size;
	size_t kq_count;
	bool dynamic_buffer;
};

static void kqueue_close_ref(struct kqueue* kq, struct kqueue_close_context* context) {
	if (context->kq_count >= context->buffer_size) {
		void* new_buffer = realloc(context->dynamic_buffer ? context->kqs_to_check : NULL, sizeof(*context->kqs_to_check) * (context->buffer_size * 2));

		if (!new_buffer) {
			// well, i guess we can't check this kqueue because we don't have space in the buffer for it :/
			return;
		}

		if (!context->dynamic_buffer) {
			memcpy(new_buffer, context->kqs_to_check, sizeof(*context->kqs_to_check) * context->kq_count);
		}

		context->kqs_to_check = new_buffer;
		context->dynamic_buffer = true;
		context->buffer_size *= 2;
	}

	context->kqs_to_check[context->kq_count] = kq;
	++context->kq_count;

	kqueue_addref(kq);
};

// this function is too expensive for how often it can be called (which is every time an FD is closed).
// if possible, this should be optimized or, better yet, we should just completely refactor libkqueue so that
// some of the things this function needs to do are no longer necessary (like walking through every single kqueue).
void VISIBLE
kqueue_closed_fd(int fd)
{
	if (kqmap == NULL)
		return;

	// it could be a fd inside a kqueue (a kqueue's own number too: kqueues can watch each
	// other; kqueue_close() handles the kqueue it names). Since we're creating duplicates of all fd's,
	// we now have to walk through all known kqueues and remove the fd from them.

	struct kqueue_close_context context;
	context.kqs_to_check = context.kqs_to_check_buffer;
	context.buffer_size = sizeof(context.kqs_to_check_buffer) / sizeof(*context.kqs_to_check_buffer);
	context.kq_count = 0;
	context.dynamic_buffer = false;

	// we first have to copy all current kqueues into a buffer so we can check them with the kq_mtx dropped.
	// this is necessary because some of the operations we perform should not be performed with the kq_mtx held.
    // (e.g. acquiring other locks like the individual kqueue locks)
	//
	// FIXME: this is a terrible solution. another (possible better) solution would be to keep a map that maps FDs
	//        to the kqueues they're in. then, each FD would hold a reference on the kqueues they're in and we can
	//        just access those kqueues without additional locks (only the individual kqueue lock).

	pthread_mutex_lock(&kq_mtx);
	struct kqueue* live;
	/* a kqueue whose numbers are all closed still watches while a kevent() is in it */
	LIST_FOREACH(live, &kq_live_list, kq_live)
		kqueue_close_ref(live, &context);
	pthread_mutex_unlock(&kq_mtx);

	for (size_t i = 0; i < context.kq_count; ++i) {
		struct kqueue* kq = context.kqs_to_check[i];

		struct filter* filt;
		bool removed = false;

		kqueue_lock(kq);
		// drop every registration of the fd, including udata-specific ones
		if (filter_lookup(&filt, kq, EVFILT_READ) == 0)
			removed |= knote_delete_ident(filt, fd);
		if (filter_lookup(&filt, kq, EVFILT_WRITE) == 0)
			removed |= knote_delete_ident(filt, fd);
		if (filter_lookup(&filt, kq, EVFILT_VNODE) == 0)
			removed |= knote_delete_ident(filt, fd);
		kqueue_unlock(kq);

#ifdef DARLING
		int notify = __atomic_load_n(&kq->kq_close_notify, __ATOMIC_RELAXED);
		if (removed && notify >= 0)
			eventfd_write(notify, 1);
#else
		(void)removed;
#endif
	}

	// now release the references we added
	pthread_mutex_lock(&kq_mtx);
	for (size_t i = 0; i < context.kq_count; ++i) {
		kqueue_delref(context.kqs_to_check[i]);
	}
	pthread_mutex_unlock(&kq_mtx);

	// and free the buffer (if we created one)
	if (context.dynamic_buffer) {
		free(context.kqs_to_check);
	}

#ifdef DARLING
    __darling_kqueue_unregister_listen(fd);
#endif
}

// FIXME: this can race with someone closing the old FD right after it's dup'ed but before we're informed.
//        we should add a reference on the old FD before trying to dup it, then dup it, and then assign the reference
//        to the new FD if the dup succeeded or delete the reference if the dup failed.
void VISIBLE
kqueue_dup(int oldfd, int newfd)
{
    if (kqmap == NULL)
        return;

    pthread_mutex_lock(&kq_mtx);

    struct kqueue* kq = kqueue_lookup(oldfd);
    struct kqueue* replaced = kqueue_lookup(newfd);
    /* dup2() put another file on a number of a kqueue: that number is gone */
    if (replaced != NULL && replaced != kq) {
        map_delete(kqmap, newfd);
        kqueue_delref(replaced);
    }
    if (kq != NULL && kq != replaced)
    {
        kqueue_addref(kq);
        map_insert(kqmap, newfd, kq);
    }

    pthread_mutex_unlock(&kq_mtx);

#ifdef DARLING
    if (__darling_kqueue_get_listen_status(oldfd))
        __darling_kqueue_register_listen(newfd);
#endif
}

/* The thread that holds the kqueues for a fork: libSystem takes them before it takes the locks of the allocator and the
 * C library, and fork() itself (libsystem_kernel) takes them again. A thread inside a kqueue may allocate or format,
 * so the kqueues have to be taken before those locks. The first postfork releases them: fork() does that as soon as
 * the process is copied, and the thread does not wait for a kqueue again before it has released the other locks.
 * Not a __thread variable: the first use of one allocates, and fork() may run with the allocator's locks held. */
static pthread_t fork_holder;

/* Holds every kqueue still across a fork, so that the child does not inherit
 * a list or tree that another thread was changing. A thread inside a kqueue may
 * allocate or format, so the kqueues have to be taken before the locks for that. */
void VISIBLE kqueue_prefork(void)
{
    struct kqueue *kq;

    /* Only this thread ever stores its own handle here, so reading it unlocked is enough. */
    if (pthread_equal(fork_holder, pthread_self()))
        return;
    pthread_mutex_lock(&kq_mtx);
    LIST_FOREACH(kq, &kq_live_list, kq_live)
        kqueue_lock(kq);
    fork_holder = pthread_self();
}

/* Must run in the child before it closes any descriptor: closing one takes
 * these locks. */
void VISIBLE kqueue_postfork(bool child)
{
    struct kqueue *kq;

    if (!pthread_equal(fork_holder, pthread_self()))
        return;
    fork_holder = 0;

    LIST_FOREACH(kq, &kq_live_list, kq_live) {
        if (child)
            tracing_mutex_init(&kq->kq_mtx, NULL);
        else
            kqueue_unlock(kq);
    }
    if (!child) {
        pthread_mutex_unlock(&kq_mtx);
        return;
    }
    pthread_mutex_init(&kq_mtx, NULL);
#ifdef DARLING
    __darling_kqueue_alloc_atfork();
    __darling_kqueue_listenregistry_atfork();
#endif
}

#ifdef DARLING
/* A kqueue is not inherited: besides kq_id, the child has the program's numbers. */
static void kqueue_atfork_number_cb(int fd, void *kqptr, void *private)
{
    if (kqptr == private)
        (void) __close_for_kqueue(fd);
}
#endif

static void kqueue_close_atfork(struct kqueue* kq)
{
    int i;

    // Mutexes are not valid after a fork, reset it to unlocked state
    tracing_mutex_init(&kq->kq_mtx, NULL);
    // The threads that were waiting on it do not exist in the child
    kq->kq_waiters = 0;

#ifdef DARLING
    map_foreach(kqmap, kqueue_atfork_number_cb, kq);
#endif

    // The kernel objects backing the kqueue are shared with the parent,
    // which keeps using them. Detach from them before the teardown below,
    // so that it releases only the child's copies.
    if (kqops.kqueue_atfork != NULL)
        kqops.kqueue_atfork(kq);

    /* Drop all kqmap slots pointing to this kqueue in the child, even when a
     * parent thread held an active kevent64_impl reference across fork(). */
    map_foreach(kqmap, kqueue_free_cb, kq);

    for (i = 0; i < EVFILT_SYSCOUNT; i++) {
        if (kq->kq_filt[i].kf_id == 0)
            continue;
        knote_free_all_atfork(&kq->kq_filt[i]);
    }
    memset(&kq->kq_filt[0], 0, sizeof(kq->kq_filt));

    kqueue_cleanup(kq);
    kqops.kqueue_free(kq);
    free(kq);
}

void VISIBLE kqueue_atfork(void)
{
    // Mutexes are not valid after a fork, reset it to unlocked state
    pthread_mutex_init(&kq_mtx, NULL);
#ifdef DARLING
    __darling_kqueue_alloc_atfork();
    __darling_kqueue_listenregistry_atfork();
#endif
    struct kqueue *kq, *next;

    /* no unlinking: without kqueue_prefork() the fork may have caught an insert or a removal half done */
    for (kq = LIST_FIRST(&kq_live_list); kq != NULL; kq = next) {
        next = LIST_NEXT(kq, kq_live);
        kqueue_close_atfork(kq);
    }
    LIST_INIT(&kq_live_list);
}

void kqueue_addref(struct kqueue *kq)
{
	atomic_inc(&kq->kq_ref);
}

void kqueue_delref(struct kqueue *kq)
{
	if (!atomic_dec(&kq->kq_ref)) {
		kqueue_free(kq);
	}
}

static int
kqueue_create(int internal)
{
	struct kqueue *kq;
    struct kqueue *tmp;
    int number;

#ifdef _WIN32
    if (InterlockedCompareExchange(&kq_init_begin, 0, 1) == 0) {
        libkqueue_init();
    } else {
        while (kq_init_complete == 0) {
            sleep(1);
        }
    }
#else
    /* pthread_once already serialises libkqueue_init. The outer kq_mtx
     * caused a lock-order inversion against libc's atfork-list lock:
     * libkqueue_init calls pthread_atfork, while fork() takes the same
     * libc lock before running our atfork handlers, which take kq_mtx. */
    (void) pthread_once(&kq_is_initialized, libkqueue_init);
#endif

    kq = calloc(1, sizeof(*kq));
    if (kq == NULL)
        return (-1);

    kq->kq_ref = 1;
#ifdef DARLING
    kq->kq_close_notify = -1;
    kq->kq_internal = internal;
#else
    (void) internal;
#endif
	tracing_mutex_init(&kq->kq_mtx, NULL);
    LIST_INIT(&kq->kq_tofree);

    number = kqops.kqueue_init(kq);
    if (number < 0) {
        free(kq);
        return (-1);
    }
#ifndef DARLING
    number = kq->kq_id;
#endif

    dbg_printf("created kqueue, fd=%d", number);

    pthread_mutex_lock(&kq_mtx);
    tmp = map_delete(kqmap, number);
#ifdef DARLING
    /* left by a close that went past kqueue_close(): its reference goes with it */
    if (tmp != NULL && tmp != (void *) -1)
        kqueue_delref(tmp);
#else
    if (tmp != NULL) {
        dbg_puts("FIXME -- memory leak here");
        // TODO: kqops.kqueue_free(tmp), or (better yet) decrease it's refcount
    }
#endif
    if (map_insert(kqmap, number, kq) < 0) {
        pthread_mutex_unlock(&kq_mtx);

        dbg_puts("map insertion failed");
#ifdef DARLING
        __close_for_kqueue(number);
#endif
        kqops.kqueue_free(kq);
        return (-1);
    }
    LIST_INSERT_HEAD(&kq_live_list, kq, kq_live);
    pthread_mutex_unlock(&kq_mtx);

    return (number);
}

int VISIBLE
kqueue_impl(void)
{
    return (kqueue_create(0));
}

#ifdef DARLING
/*
 * A kqueue for the system's own use (libdispatch's manager): on macOS that one is not a file descriptor, so its
 * descriptor lives in the internal range and leaves the numbers a program counts on free.
 */
int VISIBLE
__darling_kqueue_internal(void)
{
    return (kqueue_create(1));
}
#endif

static FILE* debug_file_actual_file = NULL;
static pthread_once_t debug_file_once_token = PTHREAD_ONCE_INIT;

static void init_debug_file(void) {
	if (getenv("KQUEUE_DEBUG_STDERR")) {
		debug_file_actual_file = stderr;
	} else {
		debug_file_actual_file = fopen("/tmp/kqueue-debug.log", "w");
	}
};

FILE* debug_file()
{
	pthread_once(&debug_file_once_token, init_debug_file);
	return debug_file_actual_file;
}
