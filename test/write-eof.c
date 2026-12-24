// CFLAGS:
/*
 * EVFILT_WRITE reports EV_EOF once nothing written can be read anymore: after
 * shutdown(SHUT_WR) of a stream socket and when a pipe's last reader is gone.
 * A peer that only stops writing is no reason. The values are those of macOS 15.
 */
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      printf("FAIL %s: line %d: %s (errno %d)\n", name, __LINE__, #x, errno);  \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static int watch(int fd, int flags) {
  struct kevent change;
  int queue = kqueue();
  EV_SET(&change, fd, EVFILT_WRITE, EV_ADD | flags, 0, 0, NULL);
  return kevent(queue, &change, 1, NULL, 0, NULL) == 0 ? queue : -1;
}

/* The flags of the next event, or -1 when none arrives. */
static int next(int queue, struct kevent *event) {
  struct timespec limit = {0, 200000000};
  return kevent(queue, NULL, 0, event, 1, &limit) == 1 ? event->flags : -1;
}

static void tcp_pair(const char *name, int fds[2]) {
  int listener = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in address = {.sin_len = sizeof(address), .sin_family = AF_INET};
  socklen_t size = sizeof(address);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(bind(listener, (struct sockaddr *)&address, size) == 0 && listen(listener, 1) == 0);
  CHECK(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
  fds[0] = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(connect(fds[0], (struct sockaddr *)&address, size) == 0);
  fds[1] = accept(listener, NULL, NULL);
  close(listener);
}

static void stream(const char *name, int tcp, int flags) {
  int fds[2], seen;
  char buffer[8];
  struct kevent event;

  if (tcp)
    tcp_pair(name, fds);
  else
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  int queue = watch(fds[0], flags);
  seen = next(queue, &event);
  CHECK(seen != -1 && !(seen & EV_EOF) && event.data > 0);
  /* Looking for the end sends nothing. */
  CHECK(recv(fds[1], buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);

  /* The peer stops writing: this side can still write. */
  CHECK(shutdown(fds[1], SHUT_WR) == 0);
  seen = next(queue, &event);
  CHECK(seen == -1 || !(seen & EV_EOF));
  CHECK(write(fds[0], "x", 1) == 1);
  CHECK(recv(fds[1], buffer, sizeof(buffer), 0) == 1);
  close(queue);
  close(fds[0]);
  close(fds[1]);

  if (tcp)
    tcp_pair(name, fds);
  else
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  queue = watch(fds[0], flags);
  next(queue, &event);
  CHECK(shutdown(fds[0], SHUT_WR) == 0);
  seen = next(queue, &event);
  CHECK(seen != -1 && (seen & EV_EOF) && !(seen & EV_ERROR) && event.fflags == 0);
  close(queue);
  close(fds[0]);
  close(fds[1]);
}

static void pipe_reader(const char *name, int flags) {
  int fds[2], seen;
  struct kevent event;
  CHECK(pipe(fds) == 0);
  int queue = watch(fds[1], flags);
  seen = next(queue, &event);
  CHECK(seen != -1 && !(seen & EV_EOF));
  close(fds[0]);
  seen = next(queue, &event);
  CHECK(seen != -1 && (seen & EV_EOF) && !(seen & EV_ERROR) && event.fflags == 0 && event.data == 0);
  close(queue);
  close(fds[1]);
}

static void datagram(const char *name) {
  int fds[2];
  char buffer[8];
  struct kevent event;
  CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
  int queue = watch(fds[0], 0);
  CHECK(next(queue, &event) != -1);
  /* No empty message may reach the peer. */
  CHECK(recv(fds[1], buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

int main(void) {
  stream("unix", 0, 0);
  stream("unix, EV_CLEAR", 0, EV_CLEAR);
  stream("tcp", 1, 0);
  stream("tcp, EV_CLEAR", 1, EV_CLEAR);
  pipe_reader("pipe", 0);
  pipe_reader("pipe, EV_CLEAR", EV_CLEAR);
  datagram("datagram");
  printf("%d failed\n", failures);
  return failures != 0;
}
