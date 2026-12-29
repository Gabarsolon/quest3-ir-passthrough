// hdump <pid> <size> <outdir> [repeat] [interval_ms]
// Copies every dma-buf of exactly <size> bytes held by <pid> (pidfd_getfd + mmap) into
// <outdir>/h<fd>_<n>.bin and prints a sampled brightness summary. Read-only on the target.
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

struct dma_buf_sync { uint64_t flags; };
#define DMA_BUF_IOCTL_SYNC _IOW('b', 0, struct dma_buf_sync)

int main(int argc, char **argv) {
  if (argc < 4) { fprintf(stderr, "usage: hdump <pid> <size> <outdir> [repeat] [interval_ms]\n"); return 2; }
  int pid = atoi(argv[1]);
  size_t want = strtoull(argv[2], NULL, 10);
  const char *outdir = argv[3];
  int repeat = argc > 4 ? atoi(argv[4]) : 1;
  int ival = argc > 5 ? atoi(argv[5]) : 100;
  int pidfd = (int)syscall(434 /* pidfd_open */, pid, 0);
  if (pidfd < 0) { perror("pidfd_open"); return 3; }
  int fds[64], nf = 0;
  char path[128], line[256];
  snprintf(path, sizeof path, "/proc/%d/fdinfo", pid);
  DIR *d = opendir(path);
  if (!d) { perror("opendir"); return 3; }
  struct dirent *e;
  while ((e = readdir(d)) && nf < 64) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    snprintf(path, sizeof path, "/proc/%d/fdinfo/%s", pid, e->d_name);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    size_t sz = 0;
    while (fgets(line, sizeof line, f)) if (!strncmp(line, "size:", 5)) sz = strtoull(line + 5, NULL, 10);
    fclose(f);
    if (sz == want) fds[nf++] = atoi(e->d_name);
  }
  closedir(d);
  printf("pid %d: %d dma-bufs of %zu bytes\n", pid, nf, want);
  unsigned char *maps[64];
  int lfd[64];
  for (int i = 0; i < nf; i++) {
    lfd[i] = (int)syscall(438 /* pidfd_getfd */, pidfd, fds[i], 0);
    maps[i] = lfd[i] < 0 ? NULL : mmap(NULL, want, PROT_READ, MAP_SHARED, lfd[i], 0);
    if (maps[i] == MAP_FAILED) maps[i] = NULL;
  }
  for (int r = 0; r < repeat; r++) {
    for (int i = 0; i < nf; i++) {
      if (!maps[i]) { printf("  fd %d: not mapped\n", fds[i]); continue; }
      struct dma_buf_sync s = {1 /* READ */ | 0 /* START */};
      ioctl(lfd[i], DMA_BUF_IOCTL_SYNC, &s);
      unsigned long sum = 0, nz = 0, n = 0;
      for (size_t k = 0; k < want; k += 61) { sum += maps[i][k]; nz += maps[i][k] != 0; n++; }
      char out[256];
      snprintf(out, sizeof out, "%s/h%d_%d.bin", outdir, fds[i], r);
      int o = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (o >= 0) { size_t w = 0; while (w < want) { ssize_t k = write(o, maps[i] + w, want - w); if (k <= 0) break; w += k; } close(o); }
      s.flags = 1 | 4 /* END */;
      ioctl(lfd[i], DMA_BUF_IOCTL_SYNC, &s);
      printf("  [%d] fd %d nonzero %lu/%lu mean %.1f -> %s\n", r, fds[i], nz, n, (double)sum / n, out);
    }
    if (r + 1 < repeat) usleep(ival * 1000);
  }
  return 0;
}
