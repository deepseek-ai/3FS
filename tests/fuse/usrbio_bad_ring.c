// Check that the fuse daemon survives a usrbio ring whose shared memory was
// changed by the client (bad sqe index, bad buffer range, bad head markers).
//
// Build:  cc -I<src>/src/lib/api usrbio_bad_ring.c -L<build>/src/lib/api -lhf3fs_api_shared -o usrbio_bad_ring
// Run:    usrbio_bad_ring <dir inside a 3fs mount> <none|write|wrap|sqe_index|buf_range|cqe_head|sqe_head>
// Prints PASS and exits 0 if the daemon rejected the bad entry and kept serving.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hf3fs_usrbio.h"

// Mirrors of the ring layout in src/fuse/IoRing.h.
struct ring_args {
  uint8_t buf_id[16];
  size_t buf_off;
  uint64_t file_iid;
  size_t file_off;
  uint64_t io_len;
  const void *userdata;
};
struct ring_sqe {
  int32_t index;
  const void *userdata;
};

#define MARKER 4 /* std::atomic_ref<int32_t>::required_alignment */
#define IO_LEN 4096

static int entries;
static volatile int32_t *sqe_head, *sqe_tail, *cqe_head, *cqe_tail;
static struct ring_args *ring_section;
static struct hf3fs_cqe *cqe_section;
static struct ring_sqe *sqe_section;

static void map_ring(const struct hf3fs_ior *ior) {
  uint8_t *base = ior->iov.base;
  entries = hf3fs_io_entries(ior) + 1;
  sqe_head = (int32_t *)base;
  sqe_tail = (int32_t *)(base + MARKER);
  cqe_head = (int32_t *)(base + MARKER * 2);
  cqe_tail = (int32_t *)(base + MARKER * 3);
  ring_section = (struct ring_args *)(base + MARKER * 4);
  cqe_section = (struct hf3fs_cqe *)(ring_section + entries);
  sqe_section = (struct ring_sqe *)(cqe_section + entries);
}

static int alive(const char *dir) {
  struct stat st;
  return stat(dir, &st) == 0;
}

// Collect up to n completions straight from the ring, for at most secs seconds.
static int collect(struct hf3fs_cqe *out, int n, int secs) {
  int got = 0;
  for (int t = 0; t < secs * 100 && got < n; t++) {
    while (got < n && *cqe_tail != *cqe_head) {
      out[got++] = cqe_section[*cqe_tail];
      *cqe_tail = (*cqe_tail + 1) % entries;
    }
    usleep(10000);
  }
  return got;
}

static int64_t result_of(struct hf3fs_cqe *c, int n, long ud) {
  for (int i = 0; i < n; i++) {
    if ((long)c[i].userdata == ud) {
      return c[i].result;
    }
  }
  return 1; /* missing */
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <dir in 3fs mount> <case>\n", argv[0]);
    return 2;
  }
  const char *dir = argv[1], *c = argv[2];
  char path[4096], mp[256];
  snprintf(path, sizeof(path), "%s/usrbio_bad_ring.dat", dir);
  if (hf3fs_extract_mount_point(mp, sizeof(mp), dir) <= 0) {
    fprintf(stderr, "not a 3fs path\n");
    return 2;
  }

  char data[4 * IO_LEN];
  memset(data, 'x', sizeof(data));
  int wfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (wfd < 0 || write(wfd, data, sizeof(data)) != sizeof(data) || fsync(wfd) || close(wfd)) {
    perror("write test file");
    return 2;
  }
  int fd = open(path, O_RDONLY);
  if (fd < 0 || hf3fs_reg_fd(fd, 0) > 0) {
    perror("open/reg_fd");
    return 2;
  }

  struct hf3fs_iov iov;
  struct hf3fs_ior ior;
  int depth = !strcmp(c, "buf_range") ? 3 : !strcmp(c, "sqe_head") ? 0 : 2;
  bool for_read = strcmp(c, "write") != 0;
  if (hf3fs_iovcreate(&iov, mp, 1 << 20, 0, -1) || hf3fs_iorcreate4(&ior, mp, 16, for_read, depth, 0, -1, 0)) {
    fprintf(stderr, "iov/ior create failed\n");
    return 2;
  }
  map_ring(&ior);

  int ok = 0;
  struct hf3fs_cqe cqes[8];
  if (!strcmp(c, "write")) {
    // Valid writes still land at the right offsets.
    int wfd2 = open(path, O_WRONLY);
    if (wfd2 < 0 || hf3fs_reg_fd(wfd2, 0) > 0) {
      perror("open/reg_fd for write");
      return 2;
    }
    memset(iov.base, 'y', 2 * IO_LEN);
    for (long i = 1; i <= 2; i++) {
      if (hf3fs_prep_io(&ior, &iov, false, iov.base + (i - 1) * IO_LEN, wfd2, i * IO_LEN, IO_LEN, (void *)i) < 0) {
        fprintf(stderr, "prep_io write failed\n");
        return 2;
      }
    }
    hf3fs_submit_ios(&ior);
    int got = collect(cqes, 2, 15);
    hf3fs_dereg_fd(wfd2);
    close(wfd2);
    char back[4 * IO_LEN];
    int rfd = open(path, O_RDONLY);
    ok = got == 2 && result_of(cqes, got, 1) == IO_LEN && result_of(cqes, got, 2) == IO_LEN && rfd >= 0 &&
         read(rfd, back, sizeof(back)) == sizeof(back) && back[0] == 'x' && back[IO_LEN] == 'y' &&
         back[3 * IO_LEN - 1] == 'y' && back[3 * IO_LEN] == 'x';
    close(rfd);
  } else if (!strcmp(c, "wrap")) {
    // Many batches, so sqe processing wraps around the end of the ring.
    ok = 1;
    for (long round = 0; round < 3 * entries && ok; round++) {
      for (long i = 1; i <= 2; i++) {
        if (hf3fs_prep_io(&ior, &iov, true, iov.base + (i - 1) * IO_LEN, fd, i * IO_LEN, IO_LEN, (void *)i) < 0) {
          fprintf(stderr, "prep_io failed in round %ld\n", round);
          return 2;
        }
      }
      hf3fs_submit_ios(&ior);
      // valid entries only, so the library's own wait (which frees the slots) is safe here
      struct timespec deadline;
      clock_gettime(CLOCK_REALTIME, &deadline);
      deadline.tv_sec += 15;
      int got = hf3fs_wait_for_ios(&ior, cqes, 2, 2, &deadline);
      ok = got == 2 && result_of(cqes, got, 1) == IO_LEN && result_of(cqes, got, 2) == IO_LEN;
    }
  } else if (!strcmp(c, "sqe_head")) {
    // A head marker outside [0, entries) must not be turned into a batch size.
    *sqe_head = -100;
    hf3fs_submit_ios(&ior);
    sleep(3);
    ok = 1;
  } else {
    int n = depth;
    for (long i = 1; i <= n; i++) {
      int idx = hf3fs_prep_io(&ior, &iov, true, iov.base + (i - 1) * IO_LEN, fd, 0, IO_LEN, (void *)i);
      if (idx < 0) {
        fprintf(stderr, "prep_io: %d\n", idx);
        return 2;
      }
      if (i == 1 && (*sqe_head != 1 || sqe_section[0].index != idx || ring_section[idx].io_len != IO_LEN)) {
        fprintf(stderr, "ring layout mismatch\n");
        return 2;
      }
      // Tamper before the last io is prepared: with io_depth == n the daemon
      // does not start the batch until all n ios are in the ring.
      if (i == 1 && !strcmp(c, "sqe_index")) {
        sqe_section[0].index = 0x7ffffff0;
      } else if (i == 2 && !strcmp(c, "buf_range")) {
        ring_section[idx].buf_off = (size_t)1 << 40;  // same buf id as io 1
      } else if (i == 1 && !strcmp(c, "cqe_head")) {
        *cqe_head = entries * 100000;  // ring looks empty, but the index is far outside the ring
      }
    }
    hf3fs_submit_ios(&ior);

    if (!strcmp(c, "cqe_head")) {
      sleep(3);
      ok = 1;
    } else {
      int got = collect(cqes, n, 15);
      for (int i = 0; i < got; i++) {
        printf("io %ld result %ld\n", (long)cqes[i].userdata, (long)cqes[i].result);
      }
      if (!strcmp(c, "none")) {
        ok = result_of(cqes, got, 1) == IO_LEN && result_of(cqes, got, 2) == IO_LEN;
      } else if (!strcmp(c, "sqe_index")) {
        ok = result_of(cqes, got, 1) == -EINVAL && result_of(cqes, got, 2) == IO_LEN;
      } else if (!strcmp(c, "buf_range")) {
        ok = result_of(cqes, got, 1) == IO_LEN && result_of(cqes, got, 2) == -EINVAL &&
             result_of(cqes, got, 3) == IO_LEN;
      }
    }
  }

  int up = alive(dir);
  printf("case %s: daemon %s\n", c, up ? "alive" : "GONE");
  ok = ok && up;
  printf("%s\n", ok ? "PASS" : "FAIL");
  return ok ? 0 : 1;
}
