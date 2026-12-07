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
#include <sys/wait.h>
#include <poll.h>
#include <time.h>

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

/* stage 3: every SPIR-V module the Metal plugin cached (<sha>.<stage>.<tag>.c3.spv) through iris.
 * Each module compiles in a child process of its own: the first run on the Mac crashed inside brw (the post-RA
 * scheduler) on the very first fragment shader, which ended the whole census. A crash or a failure now costs that one
 * module; the first crash of each stage is run once more with INTEL_DEBUG for that stage, its log and the module
 * itself saved next to this program for analysis. */
static const char *const kStage[3] = { "vertex", "fragment", "kernel" };
/* a module that has not answered by then is reported as hung, and killed */
static const int kHangSeconds = 60;

/* The cache keeps more than the plain per-stage entries (<sha>.vertex.<tag>): function-constant specialisations
 * (fc1), sampler variants (sampler1, variant1) and linked functions (lk1) - most of WindowServer's shaders - and
 * reflection (refl1), which is not SPIR-V. The stage comes from the module's first OpEntryPoint: 0 vertex,
 * 1 fragment, 2 kernel; -1 SPIR-V with no such entry point, -2 not SPIR-V. */
static int
spv_stage(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return -2;
   uint32_t w[4096];
   const size_t n = fread(w, 4, sizeof w / 4, f);
   fclose(f);
   if (n < 5 || w[0] != 0x07230203u)
      return -2;
   for (size_t i = 5; i < n;) {
      const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
      if (!len)
         break;
      if (op == 15 /* OpEntryPoint */ && i + 1 < n)
         return w[i + 1] == 0 ? 0 : w[i + 1] == 4 ? 1 : w[i + 1] == 5 ? 2 : -1;
      if (op == 54 /* OpFunction: past the entry points */)
         break;
      i += len;
   }
   return -1;
}

/* the cache entry's kind: the name's second field (vertex, fragment, fc1, lk1 ...) */
static void
spv_kind(const char *name, char *kind, size_t cap)
{
   const char *a = strchr(name, '.');
   const char *z = a ? strchr(a + 1, '.') : NULL;
   const size_t l = a && z ? (size_t)(z - a - 1) : 0;
   snprintf(kind, cap, "%.*s", (int)(l < cap ? l : cap - 1), l ? a + 1 : "?");
}

static int
spv_child(const char *path, int which, const char *err_path, const char *intel_debug)
{
   if (intel_debug)
      setenv("INTEL_DEBUG", intel_debug, 1);
   setenv("NMXI_QUIET", "1", 1);
   if (err_path && !freopen(err_path, "w", stderr))
      return 2;
   setvbuf(stderr, NULL, _IONBF, 0);
   FILE *f = fopen(path, "rb");
   if (!f)
      return 3;
   fseek(f, 0, SEEK_END);
   const long size = ftell(f);
   fseek(f, 0, SEEK_SET);
   uint32_t *words = size > 0 && size % 4 == 0 ? malloc((size_t)size) : NULL;
   const bool read_all = words && fread(words, 1, (size_t)size, f) == (size_t)size;
   fclose(f);
   if (!read_all)
      return 3;
   int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   struct nmxi *n = fd >= 0 ? nmxi_open(fd) : NULL;
   if (!n)
      return 1;
   char info[512];
   const int rc = nmxi_compile_spirv(n, words, (size_t)size / 4, which, info, sizeof info);
   printf("%s", info);
   fflush(stdout);
   nmxi_close(n);
   close(fd);
   return rc ? 10 - rc : 0;   /* -1 -> 11, -2 -> 12 ... */
}

/* the child's stderr: the lines that are not the skeleton's own step trace, at most max */
static void
print_err(const char *err_path, int max)
{
   FILE *f = fopen(err_path, "r");
   if (!f)
      return;
   char line[512];
   while (max > 0 && fgets(line, sizeof line, f)) {
      if (!strncmp(line, "nmxi: ", 6))
         continue;
      printf("      | %s", line);
      max--;
   }
   fclose(f);
}

/* a hung child's stderr: its last max lines, the skeleton's step trace included (which step it is stuck in) */
static void
print_err_steps(const char *err_path, int max)
{
   FILE *f = fopen(err_path, "r");
   if (!f)
      return;
   char ring[8][512];
   int n = 0;
   while (fgets(ring[n % 8], sizeof ring[0], f))
      n++;
   fclose(f);
   if (max > 8)
      max = 8;
   for (int i = n > max ? n - max : 0; i < n; i++)
      printf("      | %s", ring[i % 8]);
}

static void
copy_file(const char *from, const char *to)
{
   FILE *in = fopen(from, "rb"), *out = fopen(to, "wb");
   if (in && out) {
      char buf[65536];
      size_t k;
      while ((k = fread(buf, 1, sizeof buf, in)) > 0)
         fwrite(buf, 1, k, out);
   }
   if (in)
      fclose(in);
   if (out)
      fclose(out);
}

/* the module once more with the compiler's own trace (INTEL_DEBUG for its stage) into log, killed after kHangSeconds */
static void
spv_traced(const char *path, int which, const char *log)
{
   const pid_t pid = fork();
   if (pid == 0) {
      int devnull = open("/dev/null", O_WRONLY);
      dup2(devnull, 1);
      _exit(spv_child(path, which, log, which == 0 ? "vs" : which == 1 ? "fs" : "cs"));
   }
   if (pid < 0)
      return;
   int status = 0;
   for (int waited_ms = 0; waitpid(pid, &status, WNOHANG) == 0; waited_ms += 100) {
      if (waited_ms >= kHangSeconds * 1000) {
         kill(pid, SIGKILL);
         waitpid(pid, &status, 0);
         return;
      }
      usleep(100 * 1000);
   }
}

static int
spv_dirs(const char *self_dir, int count, char **dirs)
{
   unsigned ok[3] = { 0 }, failed[3] = { 0 }, crashed[3] = { 0 }, not_spirv = 0, no_entry = 0;
   unsigned hangs[3] = { 0 };
   bool analysed[3] = { false }, hang_traced[3] = { false }, hang_logged[3] = { false };
   const char *err_path = "/tmp/nmxi-child.err";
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
         char path[2048], kind[16];
         snprintf(path, sizeof path, "%s/%s", dirs[d], e->d_name);
         spv_kind(e->d_name, kind, sizeof kind);
         const int which = spv_stage(path);
         if (which == -2) {
            not_spirv++;
            continue;
         }
         if (which < 0) {
            no_entry++;
            printf("skip  %-8s %.16s %-9s: no vertex, fragment or kernel entry point\n", "?", e->d_name, kind);
            continue;
         }
         int pipefd[2];
         if (pipe(pipefd))
            continue;
         const pid_t pid = fork();
         if (pid == 0) {
            close(pipefd[0]);
            dup2(pipefd[1], 1);
            _exit(spv_child(path, which, err_path, NULL));
         }
         close(pipefd[1]);
         /* the child's report, within kHangSeconds: the census on the Mac stopped for good after 130 modules */
         char info[600] = "";
         ssize_t got = 0, r = 0;
         const time_t deadline = time(NULL) + kHangSeconds;
         bool hung = false;
         for (;;) {
            struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
            const int left = (int)(deadline - time(NULL));
            if (left <= 0 || poll(&pfd, 1, left * 1000) == 0) {
               hung = true;
               break;
            }
            r = read(pipefd[0], info + got, sizeof info - 1 - (size_t)got);
            if (r <= 0)
               break;
            got += r;
         }
         info[got > 0 ? got : 0] = 0;
         close(pipefd[0]);
         int status = 0;
         if (hung) {
            hangs[which]++;
            printf("HANG  %-8s %.16s %-9s: no answer in %d s %s\n", kStage[which], e->d_name, kind, kHangSeconds, info);
            if (!hang_traced[which]) {
               /* the first hang of each stage: where the child is (sample), and a copy of the module */
               hang_traced[which] = true;
               char cmd[4096], copy[2048];
               snprintf(cmd, sizeof cmd, "/usr/bin/sample %d 3 -file '%s/hang-%s-sample.txt' >/dev/null 2>&1",
                        (int)pid, self_dir, kStage[which]);
               system(cmd);
               snprintf(copy, sizeof copy, "%s/hang-%s-%s", self_dir, kStage[which], e->d_name);
               copy_file(path, copy);
               printf("      first %s hang: stacks in %s/hang-%s-sample.txt, module copied to %s\n", kStage[which],
                      self_dir, kStage[which], copy);
            }
            print_err_steps(err_path, 4);
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            if (hang_traced[which] && !hang_logged[which]) {
               /* and its NIR as the compiler got it: INTEL_DEBUG prints the final form before code generation */
               hang_logged[which] = true;
               char log[2048];
               snprintf(log, sizeof log, "%s/hang-%s-intel-debug.log", self_dir, kStage[which]);
               spv_traced(path, which, log);
               printf("      first %s hang: compiler trace in %s\n", kStage[which], log);
            }
            continue;
         }
         waitpid(pid, &status, 0);
         if (WIFSIGNALED(status)) {
            crashed[which]++;
            printf("CRASH %-8s %.16s %-9s: signal %d %s\n", kStage[which], e->d_name, kind, WTERMSIG(status), info);
            print_err(err_path, 6);
            if (!analysed[which]) {
               /* the first crash of each stage: the same module again with the compiler's own trace, and a copy */
               analysed[which] = true;
               char log[2048], copy[2048];
               snprintf(log, sizeof log, "%s/crash-%s-intel-debug.log", self_dir, kStage[which]);
               snprintf(copy, sizeof copy, "%s/crash-%s-%s", self_dir, kStage[which], e->d_name);
               spv_traced(path, which, log);
               copy_file(path, copy);
               printf("      first %s crash: compiler trace in %s, module copied to %s\n", kStage[which], log, copy);
            }
         } else if (WEXITSTATUS(status)) {
            failed[which]++;
            printf("FAIL  %-8s %.16s %-9s: exit %d %s\n", kStage[which], e->d_name, kind, WEXITSTATUS(status), info);
            print_err(err_path, 8);
         } else {
            ok[which]++;
            printf("ok    %-8s %.16s %-9s: %s\n", kStage[which], e->d_name, kind, info);
         }
      }
      closedir(dh);
   }
   unlink(err_path);
   printf("SPIR-V through iris: vertex %u ok / %u failed / %u crashed, fragment %u ok / %u failed / %u crashed, "
          "kernel %u ok / %u failed / %u crashed; hung: vertex %u, fragment %u, kernel %u; "
          "%u without a usable entry point, %u other files (not SPIR-V)\n",
          ok[0], failed[0], crashed[0], ok[1], failed[1], crashed[1], ok[2], failed[2], crashed[2],
          hangs[0], hangs[1], hangs[2], no_entry, not_spirv);
   return failed[0] + failed[1] + failed[2] + crashed[0] + crashed[1] + crashed[2] + hangs[0] + hangs[1] + hangs[2] ||
          ok[0] + ok[1] + ok[2] == 0;
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   setvbuf(stderr, NULL, _IONBF, 0);
   signal(SIGSEGV, on_crash); signal(SIGBUS, on_crash); signal(SIGABRT, on_crash); signal(SIGILL, on_crash);
   signal(SIGFPE, on_crash); signal(SIGTRAP, on_crash);
   if (argc > 2 && !strcmp(argv[1], "--spv")) {
      /* the modules compile in child processes: the crash handler stays out of their way */
      signal(SIGSEGV, SIG_DFL); signal(SIGBUS, SIG_DFL); signal(SIGABRT, SIG_DFL); signal(SIGILL, SIG_DFL);
      signal(SIGFPE, SIG_DFL); signal(SIGTRAP, SIG_DFL);
      char self_dir[1024];
      snprintf(self_dir, sizeof self_dir, "%s", argv[0]);
      char *slash = strrchr(self_dir, '/');
      if (slash)
         *slash = 0;
      else
         snprintf(self_dir, sizeof self_dir, ".");
      const int bad = spv_dirs(self_dir, argc - 2, argv + 2);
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
