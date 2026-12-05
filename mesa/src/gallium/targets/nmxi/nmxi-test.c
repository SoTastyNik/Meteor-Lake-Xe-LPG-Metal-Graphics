/*
 * NullMoth / MateBook 14 (option B1), stage 1 check: iris opens the GPU, clears 2880x1920 on it and reads it back.
 *   ./nmxi-test [/dev/dri/renderD128]
 * Exit 0 and "PASS" when the read-back pixel is the colour asked for.
 * SPDX-License-Identifier: MIT
 */
#include <dirent.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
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

/* stage 3: every SPIR-V module the Metal plugin cached (<sha>.<stage>.<tag>.c3.spv) through iris */
static int
spv_dirs(struct nmxi *n, int count, char **dirs)
{
   static const char *const kStage[3] = { ".vertex.", ".fragment.", ".kernel." };
   unsigned ok[3] = { 0 }, failed[3] = { 0 }, skipped = 0;
   for (int d = 0; d < count; d++) {
      DIR *dh = opendir(dirs[d]);
      if (!dh) {
         printf("cannot open %s\n", dirs[d]);
         continue;
      }
      printf("== %s\n", dirs[d]);
      struct dirent *e;
      while ((e = readdir(dh))) {
         const size_t len = strlen(e->d_name);
         if (len < 5 || strcmp(e->d_name + len - 4, ".spv"))
            continue;
         int which = -1;
         for (int s = 0; s < 3; s++)
            if (strstr(e->d_name, kStage[s]))
               which = s;
         if (which < 0) {
            skipped++;
            continue;
         }
         char path[2048];
         snprintf(path, sizeof path, "%s/%s", dirs[d], e->d_name);
         FILE *f = fopen(path, "rb");
         if (!f)
            continue;
         fseek(f, 0, SEEK_END);
         const long size = ftell(f);
         fseek(f, 0, SEEK_SET);
         uint32_t *words = size > 0 && size % 4 == 0 ? malloc((size_t)size) : NULL;
         const bool read = words && fread(words, 1, (size_t)size, f) == (size_t)size;
         fclose(f);
         if (!read) {
            free(words);
            skipped++;
            continue;
         }
         char info[512];
         const int rc = nmxi_compile_spirv(n, words, (size_t)size / 4, which, info, sizeof info);
         free(words);
         printf("%s %-8s %.16s: %s%s\n", rc ? "FAIL" : "ok  ", kStage[which] + 1, e->d_name, info,
                rc ? "" : "");
         if (rc) {
            printf("      rc %d\n", rc);
            failed[which]++;
         } else {
            ok[which]++;
         }
      }
      closedir(dh);
   }
   printf("SPIR-V through iris: vertex %u ok / %u failed, fragment %u ok / %u failed, kernel %u ok / %u failed, %u other files\n",
          ok[0], failed[0], ok[1], failed[1], ok[2], failed[2], skipped);
   return failed[0] + failed[1] + failed[2] || ok[0] + ok[1] + ok[2] == 0;
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   setvbuf(stderr, NULL, _IONBF, 0);
   signal(SIGSEGV, on_crash); signal(SIGBUS, on_crash); signal(SIGABRT, on_crash); signal(SIGILL, on_crash);
   signal(SIGFPE, on_crash); signal(SIGTRAP, on_crash);
   if (argc > 2 && !strcmp(argv[1], "--spv")) {
      int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
      struct nmxi *n = fd >= 0 ? nmxi_open(fd) : NULL;
      if (!n) {
         fprintf(stderr, "FAIL: iris did not open the GPU\n");
         return 1;
      }
      printf("iris: %s\n", nmxi_device_name(n));
      const int bad = spv_dirs(n, argc - 2, argv + 2);
      nmxi_close(n);
      close(fd);
      printf("%s\n", bad ? "FAIL" : "PASS");
      return bad;
   }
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
