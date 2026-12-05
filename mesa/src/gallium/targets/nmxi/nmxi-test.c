/*
 * NullMoth / MateBook 14 (option B1), stage 1 check: iris opens the GPU, clears 2880x1920 on it and reads it back.
 *   ./nmxi-test [/dev/dri/renderD128]
 * Exit 0 and "PASS" when the read-back pixel is the colour asked for.
 * SPDX-License-Identifier: MIT
 */
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nmxi.h"

/* a crash prints its signal and stack to stderr before dying, so it reaches result.txt */
static void
on_crash(int sig)
{
   char msg[64];
   int len = snprintf(msg, sizeof msg, "CRASH: signal %d (%s)\n", sig, strsignal(sig));
   write(2, msg, len > 0 ? (size_t)len : 0);
   void *frames[64];
   backtrace_symbols_fd(frames, backtrace(frames, 64), 2);
   signal(sig, SIG_DFL);
   raise(sig);
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   setvbuf(stderr, NULL, _IONBF, 0);
   signal(SIGSEGV, on_crash); signal(SIGBUS, on_crash); signal(SIGABRT, on_crash); signal(SIGILL, on_crash);
   signal(SIGFPE, on_crash); signal(SIGTRAP, on_crash);
   const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
   int fd = open(node, O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      perror(node);
      return 2;
   }
   struct nmxi *n = nmxi_open(fd);
   if (!n) {
      fprintf(stderr, "FAIL: iris did not open %s\n", node);
      close(fd);
      return 1;
   }
   printf("iris: %s\n", nmxi_device_name(n));
   const float rgba[4] = { 0.25f, 0.5f, 0.75f, 1.0f };   /* expect 0xFF4080BF */
   int bad = 0;
   for (int i = 0; i < 5; i++) {
      uint32_t px = 0;
      uint64_t ns = 0;
      int rc = nmxi_clear_test(n, 2880, 1920, rgba, &px, &ns);
      printf("clear 2880x1920 #%d: rc %d, pixel 0x%08X, flush to signal %.3f ms\n", i, rc, px, ns / 1e6);
      bad |= rc != 0 || px != 0xFF4080BFu;
   }
   /* stage 2: the draw path (vertex buffer, shaders compiled through NIR by brw, sampler, render target) */
   for (int i = 0; i < 3; i++) {
      unsigned badpx = ~0u;
      uint64_t ns = 0;
      int rc = nmxi_draw_test(n, 256, 256, &badpx, &ns);
      printf("draw textured quad 256x256 #%d: rc %d, wrong pixels %u of %u, flush to signal %.3f ms\n", i, rc, badpx,
             256u * 254u, ns / 1e6);
      bad |= rc != 0 || badpx != 0;
   }
   nmxi_close(n);
   close(fd);
   printf("%s\n", bad ? "FAIL" : "PASS");
   return bad;
}
