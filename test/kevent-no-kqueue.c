// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Lubos Dolezel
//
// Guest test: kevent() on a bad descriptor fails with EBADF, also before the process has opened its first kqueue.
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <errno.h>
#include <stdio.h>

static int fails(int descriptor)
{
	struct kevent event;
	struct timespec now = {0, 0};
	errno = 0;
	return kevent(descriptor, NULL, 0, &event, 1, &now) == -1 && errno == EBADF;
}

int main(void)
{
	int before = fails(77) && fails(-1);
	int queue = kqueue();
	int after = queue >= 0 && fails(77) && fails(-1);
	printf("%s\n", before && after ? "PASS" : "FAIL");
	return before && after ? 0 : 1;
}
