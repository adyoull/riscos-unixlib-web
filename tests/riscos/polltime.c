/* polltime: poll () on a thread on a worker core (MWC) keeps time, and an
   eventfd written from another thread ends it at once (web73: a 10 ms wait
   took 20 to 30, and a write was seen up to 10 ms late).  */
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

extern int __ul_mwc_aux_self (void);
extern int pthread_attr_setmwc_np (pthread_attr_t *, int);

static int efd;
static volatile int64_t written;
static volatile int stop;
static double worst[2], total[2], late_max, late_total;
static int aux, lates, bad;

static int64_t
us (void)
{
  struct timespec t;
  clock_gettime (CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000ll + t.tv_nsec / 1000;
}

static void *
waiter (void *arg)
{
  static const int ms[2] = { 1, 11 };
  struct pollfd p = { efd, POLLIN, 0 };
  aux = __ul_mwc_aux_self () != 0;
  for (int k = 0; k < 2; k++)
    for (int i = 0; i < 100; i++)
      {
	int64_t t = us ();
	if (poll (&p, 1, ms[k]) != 0)
	  bad++;
	double took = (us () - t) / 1000.0;
	if (took < ms[k] - 0.01)
	  bad++;
	total[k] += took;
	if (took > worst[k])
	  worst[k] = took;
      }
  stop = 1;
  for (int i = 0; i < 100; i++)
    {
      eventfd_t v;
      if (poll (&p, 1, -1) != 1)
	bad++;
      double late = (us () - written) / 1000.0;
      if (read (efd, &v, sizeof v) != sizeof v)
	bad++;
      late_total += late;
      if (late > late_max)
	late_max = late;
      lates++;
    }
  return NULL;
}

int
main (void)
{
  pthread_t t;
  pthread_attr_t a;
  efd = eventfd (0, EFD_NONBLOCK);
  pthread_attr_init (&a);
  pthread_attr_setmwc_np (&a, 1);
  if (pthread_create (&t, &a, waiter, NULL))
    return 1;
  while (!stop)
    usleep (20000);
  for (int i = 0; i < 100; i++)
    {
      usleep (37000);
      written = us ();
      eventfd_write (efd, 1);
      while (lates <= i)
	usleep (1000);
    }
  pthread_join (t, NULL);
  printf ("polltime: on a worker core: %s\n", aux ? "yes" : "no");
  printf ("poll 1 ms: %.2f on average, %.2f at worst\n", total[0] / 100, worst[0]);
  printf ("poll 11 ms: %.2f on average, %.2f at worst\n", total[1] / 100, worst[1]);
  printf ("an eventfd's write seen after %.2f ms on average, %.2f at worst\n", late_total / 100, late_max);
  printf ("polltime: %s (%d wrong)\n", bad || (aux && total[1] / 100 > 13) || (aux && late_total / 100 > 2) ? "FAIL" : "PASS", bad);
  return 0;
}
