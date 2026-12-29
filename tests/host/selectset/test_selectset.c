/* Copyright (c) 2026 Andrew Youll.  See run.sh.  */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#define DEV_SOCKET 3
struct dev { int type; void *handle; };
struct fd { struct dev *devicehandle; };
static struct dev devs[1024];
static struct fd fds[1024];
#define getfd(n) (&fds[n])
#define int32 int
static fd_set __socket_fd_set;
#pragma GCC diagnostic ignored "-Wpointer-to-int-cast"
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#include "part.c"
int main (void)
{
  int bad = 0, cases = 0;
  srand (1);
  for (int nfds = 1; nfds <= 256; nfds++)
    for (int round = 0; round < 40; round++, cases++)
      {
	/* some fds are sockets (another number underneath), some not */
	fd_set in, sock, ready, out;
	int max = 0;
	FD_ZERO (&__socket_fd_set); FD_ZERO (&in); FD_ZERO (&ready);
	for (int i = 0; i < 256; i++)
	  {
	    devs[i].type = rand () % 3 ? DEV_SOCKET : 1;
	    devs[i].handle = (void *) (long) (255 - i);
	    fds[i].devicehandle = &devs[i];
	    if (devs[i].type == DEV_SOCKET) FD_SET (i, &__socket_fd_set);
	    if (i < nfds && rand () % 2) FD_SET (i, &in);
	    if (rand () % 4 == 0) FD_SET (i, &ready);
	  }
	__convert_fd_set (nfds, &in, &sock, &max);
	for (int i = 0; i < 256; i++)
	  {
	    int want = i < nfds && FD_ISSET (i, &in) && devs[i].type == DEV_SOCKET;
	    if (!!FD_ISSET (255 - i, &sock) != want) { if (bad++ < 5) printf ("nfds %d: fd %d asked for wrongly\n", nfds, i); }
	    if (want && max < 256 - i) bad++;
	  }
	out = in;
	__return_fd_set (nfds, &out, &ready);
	for (int i = 0; i < 256; i++)
	  {
	    int want = FD_ISSET (i, &in) && (devs[i].type != DEV_SOCKET || FD_ISSET (255 - i, &ready));
	    if (!!FD_ISSET (i, &out) != !!want) { if (bad++ < 5) printf ("nfds %d: fd %d given as %d\n", nfds, i, !!FD_ISSET (i, &out)); }
	  }
      }
  printf ("%d cases, %d wrong\n", cases, bad);
  return bad != 0;
}
