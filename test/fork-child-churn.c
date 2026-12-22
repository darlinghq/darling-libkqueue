/*
 * Copyright (c) 2026 Lubos Dolezel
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

/*
 * Guest regression: fork() while another thread adds, deletes and frees
 * registrations. The child must not inherit a kqueue in the middle of that.
 *
 * Build it against Darling's Darwin headers and run it inside Darling. It
 * prints "PASS: children survive registration churn" and exits with 0.
 * With the bug, some children crash in libkqueue before fork() returns in
 * them.
 */
#include <sys/event.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#ifdef NDEBUG
#error Assertions required
#endif

enum { NOTES = 64, FORKS = 2000 };

static void *churn(void *arg)
{
	int kq = *(int *)arg;
	struct kevent add[NOTES], del[NOTES], ev;
	struct timespec zero = { 0, 0 };

	for (int i = 0; i < NOTES; i++) {
		EV_SET(&add[i], i, EVFILT_USER, EV_ADD, 0, 0, NULL);
		EV_SET(&del[i], i, EVFILT_USER, EV_DELETE, 0, 0, NULL);
	}
	for (;;) {
		assert(kevent(kq, add, NOTES, NULL, 0, NULL) == 0);
		assert(kevent(kq, del, NOTES, NULL, 0, NULL) == 0);
		/* Deleted registrations are freed by a call that can return events. */
		assert(kevent(kq, NULL, 0, &ev, 1, &zero) == 0);
	}
	return NULL;
}

int main(void)
{
	pthread_t thread;
	int kq = kqueue(), died = 0;

	alarm(120);
	assert(kq >= 0);
	assert(pthread_create(&thread, NULL, churn, &kq) == 0);

	for (int i = 0; i < FORKS; i++) {
		int status;
		pid_t pid = fork();
		assert(pid >= 0);
		if (pid == 0) {
			alarm(10);
			_exit(0);
		}
		assert(waitpid(pid, &status, 0) == pid);
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
			died++;
	}

	printf("%s: children survive registration churn (%d of %d died)\n",
		died ? "FAIL" : "PASS", died, FORKS);
	return died != 0;
}
