/*
 * SPDX-License-Identifier: MIT
 */
#ifndef AC_DARWIN_SLEEP_H
#define AC_DARWIN_SLEEP_H

#include <stdint.h>
#include <unistd.h>

#ifdef __APPLE__
#include <pthread.h>
#include <stdlib.h>
#include <sys/event.h>

struct acd_sleep_queue {
   int fd;
   pid_t owner; /* kqueues do not survive fork, and the child may reuse the number */
};

static pthread_key_t acd_sleep_key;
static pthread_once_t acd_sleep_once = PTHREAD_ONCE_INIT;

static void
acd_sleep_queue_free(void *p)
{
   struct acd_sleep_queue *q = (struct acd_sleep_queue *)p;
   if (q->fd >= 0 && q->owner == getpid())
      close(q->fd);
   free(q);
}

static void
acd_sleep_key_init(void)
{
   if (pthread_key_create(&acd_sleep_key, acd_sleep_queue_free))
      abort();
}

static inline int
acd_sleep_kqueue(void)
{
   pthread_once(&acd_sleep_once, acd_sleep_key_init);
   struct acd_sleep_queue *q = (struct acd_sleep_queue *)pthread_getspecific(acd_sleep_key);
   if (q && q->owner == getpid())
      return q->fd;
   if (!q) {
      q = (struct acd_sleep_queue *)malloc(sizeof(*q));
      if (!q)
         return -1;
      if (pthread_setspecific(acd_sleep_key, q)) {
         free(q);
         return -1;
      }
   }
   q->fd = kqueue();
   q->owner = getpid();
   return q->fd;
}
#endif

/* Sleeps between two looks at a GPU fence. macOS delays usleep() in background processes: 20 us became
 * 1.2 ms and 200 us became 12 ms. A critical timer keeps its deadline. Can return early on a signal. */
static inline void
acd_sleep_us(uint32_t us)
{
#ifdef __APPLE__
   const int fd = acd_sleep_kqueue();
   if (fd >= 0) {
      const struct kevent64_s timer = {
         .ident = 1,
         .filter = EVFILT_TIMER,
         .flags = EV_ADD | EV_ONESHOT,
         .fflags = NOTE_CRITICAL | NOTE_USECONDS,
         .data = us,
      };
      struct kevent64_s out;
      if (kevent64(fd, &timer, 1, &out, 1, 0, NULL) == 1 && !(out.flags & EV_ERROR))
         return;
   }
#endif
   usleep(us);
}

#endif
