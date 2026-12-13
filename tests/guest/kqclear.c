// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
  int s[2], q = kqueue();
  assert(q >= 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
  struct kevent change, event;
  struct timespec wait = {1, 0}, quiet = {0, 50000000};
  EV_SET(&change, s[0], EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, NULL);
  assert(kevent(q, &change, 1, &event, 1, &wait) == 1);
  assert(!(event.flags & EV_ERROR) && event.ident == s[0] && event.filter == EVFILT_WRITE);
  EV_SET(&change, s[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
  assert(kevent(q, &change, 1, &event, 1, &quiet) == 0);
  for (int i = 0; i < 2; ++i) {
    char c;
    assert(write(s[1], "x", 1) == 1);
    assert(kevent(q, NULL, 0, &event, 1, &wait) == 1);
    assert(!(event.flags & EV_ERROR) && event.ident == s[0] && event.filter == EVFILT_READ);
    assert(kevent(q, NULL, 0, &event, 1, &quiet) == 0);
    assert(read(s[0], &c, 1) == 1);
  }
  // Replace the read watch's private duplicate. The watch must keep working,
  // and closing the queue must leave the guest's replacement alone.
  assert(dup2(s[1], 901) == 901);
  assert(write(s[1], "y", 1) == 1);
  assert(kevent(q, NULL, 0, &event, 1, &wait) == 1);
  assert(!(event.flags & EV_ERROR) && event.ident == s[0] && event.filter == EVFILT_READ);
  assert(dup2(s[1], 900) == 900);
  close(q);
  assert(fcntl(900, F_GETFD) >= 0);
  assert(fcntl(901, F_GETFD) >= 0);
  close(900);
  close(901);
  close(s[0]);
  close(s[1]);
  puts("done");
}
