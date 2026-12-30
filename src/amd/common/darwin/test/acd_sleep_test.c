/*
 * SPDX-License-Identifier: MIT
 *
 * acd_sleep_us() must keep short sleeps short when macOS runs the process in the background.
 * Build and run: cc -O2 -I.. acd_sleep_test.c -o acd_sleep_test && ./acd_sleep_test
 */

#include "ac_darwin_sleep.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>

static double
now_us(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

static int
compare(const void *a, const void *b)
{
   const double x = *(const double *)a, y = *(const double *)b;
   return (x > y) - (x < y);
}

static int
check(const char *name, uint32_t us)
{
   double v[101];
   for (int i = 0; i < 101; i++) {
      const double start = now_us();
      acd_sleep_us(us);
      v[i] = now_us() - start;
   }
   qsort(v, 101, sizeof(v[0]), compare);
   const int ok = v[50] >= us * 0.9 && v[50] < us + 200.0;
   printf("%s %s: %u us sleep, median %.0f us\n", ok ? "PASS" : "FAIL", name, us, v[50]);
   return !ok;
}

int
main(void)
{
   int failures = check("normal", 20u) + check("normal", 200u);
#ifdef __APPLE__
   if (setpriority(PRIO_DARWIN_PROCESS, 0, PRIO_DARWIN_BG)) {
      perror("setpriority");
      return 1;
   }
   failures += check("background", 20u) + check("background", 200u);
#endif
   fflush(stdout);
   const pid_t child = fork();
   if (child == 0) {
      const int bad = check("after fork", 20u);
      fflush(stdout);
      _exit(bad);
   }
   int status = 1;
   waitpid(child, &status, 0);
   failures += !WIFEXITED(status) || WEXITSTATUS(status) != 0;
   return failures ? 1 : 0;
}
