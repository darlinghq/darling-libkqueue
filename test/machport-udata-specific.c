/*
 * Copyright (C) 2026 Lubos Dolezel
 * SPDX-License-Identifier: ISC
 *
 * Run this probe on Darwin or in a Darling guest with a running darlingserver.
 */

#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

static const struct timespec wait_for_event = { .tv_nsec = 500000000 };
static const struct timespec poll_events = { 0 };

struct message_buffer {
	mach_msg_header_t header;
	char trailer[256];
};

static void check(int ok, const char* step)
{
	if (!ok) {
		fprintf(stderr, "FAIL %s (errno=%d)\n", step, errno);
		exit(1);
	}
}

static void change(int kq, mach_port_t port, uint64_t tag, uint16_t flags,
                   struct message_buffer* buffer)
{
	struct kevent64_s event = {
		.ident = port,
		.filter = EVFILT_MACHPORT,
		.flags = flags | EV_UDATA_SPECIFIC,
		.fflags = buffer ? MACH_RCV_MSG : 0,
		.udata = tag,
		.ext = { (uintptr_t)buffer, buffer ? sizeof(*buffer) : 0 },
	};
	check(kevent64(kq, &event, 1, NULL, 0, 0, NULL) == 0, "change Mach knote");
}

static void send_message(mach_port_t port, mach_msg_id_t id)
{
	mach_msg_header_t message = {
		.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
		.msgh_size = sizeof(message),
		.msgh_remote_port = port,
		.msgh_id = id,
	};
	check(mach_msg(&message, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
	               sizeof(message), 0, MACH_PORT_NULL, 100, MACH_PORT_NULL)
	          == MACH_MSG_SUCCESS, "send Mach message");
}

static mach_msg_return_t receive_message(mach_port_t port, struct message_buffer* buffer)
{
	return mach_msg(&buffer->header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
	                0, sizeof(*buffer), port, 0, MACH_PORT_NULL);
}

static void check_readiness(int kq, mach_port_t port, unsigned expected)
{
	unsigned seen = 0;
	for (int attempt = 0; attempt < 4 && seen != expected; ++attempt) {
		struct kevent64_s events[4];
		int count = kevent64(kq, NULL, 0, events, 4, 0, &wait_for_event);
		check(count >= 0, "wait for Mach readiness");
		for (int i = 0; i < count; ++i) {
			const struct kevent64_s* event = &events[i];
			check(event->ident == port && event->filter == EVFILT_MACHPORT &&
			      !(event->flags & (EV_ERROR | EV_EOF)), "Mach readiness event");
			check(event->udata == 1 || event->udata == 2, "Mach readiness tag");
			seen |= 1U << (event->udata - 1);
		}
		check((seen & ~expected) == 0, "deleted Mach knote stayed detached");
	}
	printf("readiness tags: seen=%u expected=%u\n", seen, expected);
	check(seen == expected, "independent Mach readiness registrations");
}

int main(void)
{
	mach_port_t port;
	mach_port_t task = mach_task_self();
	check(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port) == KERN_SUCCESS &&
	      mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS,
	      "create Mach receive port");
	int kq = kqueue();
	check(kq >= 0, "create kqueue");
	change(kq, port, 1, EV_ADD | EV_CLEAR, NULL);
	change(kq, port, 2, EV_ADD | EV_CLEAR, NULL);

	pid_t child = fork();
	check(child >= 0, "fork");
	if (child == 0) {
		struct kevent64_s event;
		_exit(kevent64(kq, NULL, 0, &event, 1, 0, &poll_events) == -1 && errno == EBADF ? 0 : 1);
	}
	int status;
	check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
	      "child did not inherit the kqueue");

	struct message_buffer manual;
	send_message(port, 101);
	check_readiness(kq, port, 3);
	check(receive_message(port, &manual) == MACH_MSG_SUCCESS && manual.header.msgh_id == 101,
	      "readiness left the message in the port");
	change(kq, port, 1, EV_DELETE, NULL);
	send_message(port, 102);
	check_readiness(kq, port, 2);
	check(receive_message(port, &manual) == MACH_MSG_SUCCESS && manual.header.msgh_id == 102,
	      "remaining knote left the message in the port");
	change(kq, port, 2, EV_DELETE, NULL);

	struct message_buffer received[2] = { 0 };
	change(kq, port, 1, EV_ADD | EV_CLEAR, &received[0]);
	change(kq, port, 2, EV_ADD | EV_CLEAR, &received[1]);
	send_message(port, 103);
	struct kevent64_s events[2];
	int count = kevent64(kq, NULL, 0, events, 2, 0, &wait_for_event);
	check(count == 1 && (events[0].udata == 1 || events[0].udata == 2) &&
	      events[0].fflags == MACH_MSG_SUCCESS, "one knote received the message");
	size_t index = events[0].udata - 1;
	check(received[index].header.msgh_id == 103 && received[1 - index].header.msgh_id == 0,
	      "only the selected receive buffer was written");
	check(kevent64(kq, NULL, 0, events, 2, 0, &poll_events) == 0 &&
	      receive_message(port, &manual) == MACH_RCV_TIMED_OUT, "message was consumed only once");
	check(close(kq) == 0 && mach_port_destroy(task, port) == KERN_SUCCESS, "close and destroy");
	puts("PASS independent EVFILT_MACHPORT registrations and one message receive");
	return 0;
}
