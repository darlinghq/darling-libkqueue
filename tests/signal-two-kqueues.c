/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * EVFILT_SIGNAL: every kqueue which watches a signal reports it, not only the
 * first one which looks. Runs on Darwin and Darling. Without arguments it runs
 * each case in a process of its own.
 */

#include <dispatch/dispatch.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void handler(int sig)
{
	(void)sig;
}

static int watch(int sig, int flags)
{
	int kq = kqueue();
	struct kevent ch;
	EV_SET(&ch, sig, EVFILT_SIGNAL, EV_ADD | flags, 0, 0, NULL);
	if (kq < 0 || kevent(kq, &ch, 1, NULL, 0, NULL) != 0) {
		perror("kqueue");
		exit(2);
	}
	return kq;
}

static void change(int kq, int sig, int flags)
{
	struct kevent ch;
	EV_SET(&ch, sig, EVFILT_SIGNAL, flags, 0, 0, NULL);
	if (kevent(kq, &ch, 1, NULL, 0, NULL) != 0) {
		perror("kevent");
		exit(2);
	}
}

/* The count the kqueue reports within the timeout, 0 for no event. */
static long count(int kq, int ms)
{
	struct kevent ev;
	struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
	int n;
	do
		n = kevent(kq, NULL, 0, &ev, 1, &t);
	while (n < 0 && errno == EINTR);
	return n == 1 ? (long)ev.data : n;
}

static void expect(const char *what, long got, long wanted)
{
	printf("  %s: %ld%s\n", what, got, got == wanted ? "" : "  FAIL");
	failures += got != wanted;
}

static void send_signals(int sig, int n)
{
	for (int i = 0; i < n; i++) {
		kill(getpid(), sig);
		usleep(50000);
	}
}

static void disposition(const char *name, int sig)
{
	if (!strcmp(name, "ignored"))
		signal(sig, SIG_IGN);
	else if (!strcmp(name, "handled"))
		signal(sig, handler);
	else if (!strcmp(name, "blocked")) {
		sigset_t set;
		signal(sig, handler);
		sigemptyset(&set);
		sigaddset(&set, sig);
		sigprocmask(SIG_BLOCK, &set, NULL);
	}
}

static void run(const char *name)
{
	int sig = SIGTERM;

	if (!strcmp(name, "ignored") || !strcmp(name, "blocked") || !strcmp(name, "handled") || !strcmp(name, "default")) {
		if (!strcmp(name, "default"))
			sig = SIGWINCH;
		disposition(name, sig);
		int a = watch(sig, 0), b = watch(sig, EV_CLEAR);
		send_signals(sig, 1);
		expect("first kqueue", count(a, 2000), 1);
		expect("second kqueue", count(b, 2000), 1);
		expect("first kqueue again", count(a, 100), 0);
		expect("second kqueue again", count(b, 100), 0);
	} else if (!strcmp(name, "disabled")) {
		signal(sig, SIG_IGN);
		int a = watch(sig, 0), b = watch(sig, 0);
		change(b, sig, EV_DISABLE);
		send_signals(sig, 1);
		expect("enabled kqueue", count(a, 2000), 1);
		expect("disabled kqueue", count(b, 100), 0);
		change(b, sig, EV_ENABLE);
		expect("enabled again", count(b, 2000), 1);
	} else if (!strcmp(name, "late")) {
		/* a new registration does not take the signal from an older one */
		signal(sig, SIG_IGN);
		int a = watch(sig, 0);
		send_signals(sig, 1);
		int b = watch(sig, 0);
		expect("older kqueue", count(a, 2000), 1);
		expect("newer kqueue", count(b, 100), 0);
	} else if (!strcmp(name, "dispatch")) {
		signal(sig, SIG_IGN);
		dispatch_semaphore_t fired = dispatch_semaphore_create(0);
		int a = watch(sig, 0);
		dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, sig, 0,
				dispatch_get_global_queue(0, 0));
		dispatch_source_set_event_handler(s, ^{ dispatch_semaphore_signal(fired); });
		dispatch_resume(s);
		usleep(200000);
		for (int i = 0; i < 5; i++) {
			send_signals(sig, 1);
			expect("plain kqueue", count(a, 2000), 1);
			expect("dispatch source fired", dispatch_semaphore_wait(fired,
					dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0, 1);
		}
	} else if (!strcmp(name, "other-process")) {
		signal(sig, SIG_IGN);
		int a = watch(sig, 0), b = watch(sig, 0);
		pid_t pid = fork();
		if (pid == 0) {
			kill(getppid(), sig);
			_exit(0);
		}
		waitpid(pid, NULL, 0);
		expect("first kqueue", count(a, 2000), 1);
		expect("second kqueue", count(b, 2000), 1);
	} else if (!strcmp(name, "fork")) {
		signal(sig, SIG_IGN);
		int a = watch(sig, 0), b = watch(sig, 0);
		pid_t pid = fork();
		if (pid == 0) {
			/* the child has no kqueues of its parent; its own work as usual */
			int c = watch(sig, 0), d = watch(sig, 0);
			send_signals(sig, 1);
			expect("child, first kqueue", count(c, 2000), 1);
			expect("child, second kqueue", count(d, 2000), 1);
			fflush(stdout);
			_exit(failures != 0);
		}
		int status = 0;
		waitpid(pid, &status, 0);
		expect("child failed", status != 0, 0);
		expect("parent, first kqueue", count(a, 200), 0);
		expect("parent, second kqueue", count(b, 200), 0);
	}
}

int main(int argc, char **argv)
{
	static const char *cases[] = {"ignored", "blocked", "handled", "default", "disabled", "late",
		"dispatch", "other-process", "fork"};

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1) {
		alarm(30);
		run(argv[1]);
		return failures != 0;
	}
	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
		int status = 0;
		printf("%s:\n", cases[i]);
		fflush(stdout);
		pid_t pid = fork();
		if (pid == 0) {
			execl(argv[0], argv[0], cases[i], (char *)NULL);
			_exit(127);
		}
		waitpid(pid, &status, 0);
		if (status != 0) {
			printf("  case failed (status 0x%x)\n", status);
			failures++;
		}
	}
	printf("%d case(s) failed\n", failures);
	return failures != 0;
}
