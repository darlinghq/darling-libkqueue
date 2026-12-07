/*
 * EVFILT_MACHPORT: deleting a knote whose message was already taken.
 *
 * Needs a Mach port and a running darlingserver, so it is built and run in a Darling
 * guest (clang -arch ... machport-late-delete.c -lpthread), not by the host test suite.
 *
 * When a thread waits in kevent, darlingserver receives the message of a ready port for the knote
 * at once; the event is on its way to the caller before the caller has seen it. A thread that
 * deletes the knote with EV_DELETE | EV_DISPATCH2 (as libdispatch does when it cancels a mach
 * source or reply) at that moment must not report the deletion as complete: the event is still
 * delivered, and its udata may have been freed by then. On macOS the deletion of a knote with
 * an event in flight is deferred: kevent returns EINPROGRESS and the event follows, flagged
 * EV_DELETE | EV_ONESHOT.
 *
 * The test registers a port, sends it one message and deletes the knote right away, while another
 * thread waits in kevent. With a delay swept over the iterations, it checks for each knote:
 *   - a deletion that returned 0 is not followed by an event for that knote,
 *   - a deletion that returned EINPROGRESS is followed by an event flagged EV_DELETE (or, when the
 *     event was delivered before the deletion, completes when the knote is enabled again),
 *     and no event follows that one.
 */
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

#define MAX_EVENTS 8192

struct logged {
	uint64_t udata;
	uint16_t flags;
	uint64_t t_ns;
};

static int kq;
static struct logged events[MAX_EVENTS];
static atomic_int nevents;
static atomic_int stop;

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

static void *waiter(void *arg)
{
	struct kevent64_s out[8];
	struct timespec to = { 0, 5 * 1000 * 1000 };

	(void) arg;
	while (!atomic_load(&stop)) {
		int n = kevent64(kq, NULL, 0, out, 8, 0, &to);
		uint64_t t = now_ns();
		for (int i = 0; i < n; i++) {
			int slot = atomic_fetch_add(&nevents, 1);
			if (slot < MAX_EVENTS) {
				events[slot].udata = out[i].udata;
				events[slot].flags = out[i].flags;
				events[slot].t_ns = t;
			}
		}
	}
	return NULL;
}

enum outcome { DELETED_NOW, DEFERRED, FAILED };

struct iteration {
	uint64_t udata;
	enum outcome outcome;
	int err;
	uint64_t t_begin, t_end;
};

int main(int argc, char **argv)
{
	int iterations = argc > 1 ? atoi(argv[1]) : 300;
	struct iteration *its = iterations > 0 ? calloc(iterations, sizeof(*its)) : NULL;
	pthread_t th;
	int deleted_now = 0, deferred = 0, failed = 0, late = 0, overlap = 0, ack_missing = 0, acked = 0, after_ack = 0;

	kq = kqueue();
	if (kq < 0 || its == NULL || iterations > MAX_EVENTS / 2) {
		printf("FAIL: setup\n");
		return 1;
	}
	pthread_create(&th, NULL, waiter, NULL);

	for (int i = 0; i < iterations; i++) {
		struct iteration *it = &its[i];
		mach_port_t port;
		struct kevent64_s reg, del;
		mach_msg_header_t msg;
		void *buf = malloc(1024); /* the knote receives into it: kept until the process ends */

		if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS
				|| mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
			printf("FAIL: port setup\n");
			return 1;
		}
		it->udata = (uint64_t) (i + 1) << 8;

		memset(&reg, 0, sizeof(reg));
		reg.ident = port;
		reg.filter = EVFILT_MACHPORT;
		reg.flags = EV_ADD | EV_ENABLE | EV_DISPATCH | EV_UDATA_SPECIFIC;
		reg.fflags = MACH_RCV_MSG;
		reg.udata = it->udata;
		reg.ext[0] = (uint64_t) (uintptr_t) buf;
		reg.ext[1] = 1024;
		if (kevent64(kq, &reg, 1, NULL, 0, 0, NULL) < 0) {
			printf("FAIL: register: %s\n", strerror(errno));
			return 1;
		}
		usleep(1000); /* let the waiter arm the knote */

		memset(&msg, 0, sizeof(msg));
		msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		msg.msgh_size = sizeof(msg);
		msg.msgh_remote_port = port;
		msg.msgh_id = 1;
		if (mach_msg(&msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(msg), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) != MACH_MSG_SUCCESS) {
			printf("FAIL: send\n");
			return 1;
		}
		usleep((i % 10) * 30);

		memset(&del, 0, sizeof(del));
		del.ident = port;
		del.filter = EVFILT_MACHPORT;
		del.flags = EV_DELETE | EV_DISPATCH | EV_UDATA_SPECIFIC;
		del.udata = it->udata;
		it->t_begin = now_ns();
		if (kevent64(kq, &del, 1, NULL, 0, 0, NULL) == 0) {
			it->outcome = DELETED_NOW;
		} else {
			it->err = errno;
			it->outcome = errno == EINPROGRESS ? DEFERRED : FAILED;
		}
		it->t_end = now_ns();

		/* an event of a deferred deletion is the one that ends it; one delivered before is ended by enabling */
		if (it->outcome == DEFERRED) {
			int seen = 0;
			for (int w = 0; w < 100 && !seen; w++) {
				for (int e = 0; e < atomic_load(&nevents) && e < MAX_EVENTS; e++) {
					if (events[e].udata == it->udata && (events[e].flags & EV_DELETE))
						seen = 1;
				}
				if (!seen)
					usleep(1000);
			}
			if (!seen) {
				del.flags = EV_DELETE | EV_ENABLE | EV_DISPATCH | EV_UDATA_SPECIFIC;
				if (kevent64(kq, &del, 1, NULL, 0, 0, NULL) < 0)
					ack_missing++;
			}
		}
		mach_port_destroy(mach_task_self(), port);
	}

	usleep(200 * 1000);
	atomic_store(&stop, 1);
	pthread_join(th, NULL);

	for (int i = 0; i < iterations; i++) {
		struct iteration *it = &its[i];
		int acked_here = 0;
		for (int e = 0; e < atomic_load(&nevents) && e < MAX_EVENTS; e++) {
			if (events[e].udata != it->udata)
				continue;
			if (acked_here)
				after_ack++;
			if (it->outcome == DELETED_NOW && events[e].t_ns >= it->t_end)
				late++;
			else if (it->outcome == DELETED_NOW && events[e].t_ns >= it->t_begin)
				overlap++;
			if (events[e].flags & EV_DELETE)
				acked_here = 1;
		}
		acked += acked_here;
		deleted_now += it->outcome == DELETED_NOW;
		deferred += it->outcome == DEFERRED;
		failed += it->outcome == FAILED;
	}

	printf("iterations=%d deleted_now=%d deferred=%d failed=%d late_after_delete=%d overlap=%d acked=%d after_ack=%d ack_missing=%d\n",
			iterations, deleted_now, deferred, failed, late, overlap, acked, after_ack, ack_missing);
	if (late || failed || after_ack || ack_missing) {
		printf("FAIL\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}
