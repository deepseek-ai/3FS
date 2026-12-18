#include <algorithm>
#include <atomic>  // fio includes <atomic> from arch/arch.h inside extern "C".
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

#include "hf3fs_fuse_io.h"

extern "C" {
#include "fio.h"
#include "optgroup.h"
}

struct hf3fs_usrbio_options {
  int dummy;
  char *mountpoint;
  int ior_depth;
  int ior_timeout;
  int ior_batch;
};

static struct fio_option options[] = {
    {
        .name = "mountpoint",
        .lname = "hf3fs mount point",
        .type = FIO_OPT_STR_STORE,
        .off1 = offsetof(struct hf3fs_usrbio_options, mountpoint),
        .help = "Mount point (e.g. /hf3fs/mount/point)",
        .def = "",
        .category = FIO_OPT_C_ENGINE,
        .group = FIO_OPT_G_NETIO,
    },
    {
        .name = "ior_depth",
        .lname = "hf3fs ior depth",
        .type = FIO_OPT_INT,
        .off1 = offsetof(struct hf3fs_usrbio_options, ior_depth),
        .help = "Ior depth",
        .def = "0",
        .category = FIO_OPT_C_ENGINE,
        .group = FIO_OPT_G_NETIO,
    },
    {
        .name = "ior_timeout",
        .lname = "hf3fs ior timeout (in ms)",
        .type = FIO_OPT_INT,
        .off1 = offsetof(struct hf3fs_usrbio_options, ior_timeout),
        .help = "Ior timeout",
        .def = "1",
        .category = FIO_OPT_C_ENGINE,
        .group = FIO_OPT_G_NETIO,
    },
    {
        .name = "ior_batch",
        .lname = "hf3fs ior in batch mode",
        .type = FIO_OPT_BOOL,
        .off1 = offsetof(struct hf3fs_usrbio_options, ior_batch),
        .help = "Ior in batch mode",
        .def = "0",
        .category = FIO_OPT_C_ENGINE,
        .group = FIO_OPT_G_NETIO,
    },
    {
        .name = NULL,
    },
};

struct hf3fs_usrbio_data {
  struct hf3fs_iov iov;
  struct hf3fs_ior ior_r;
  struct hf3fs_ior ior_w;
  std::vector<struct io_u *> io_us;
  int queued;
  unsigned int events;
  enum fio_ddir last_ddir;
};

static int hf3fs_usrbio_init(struct thread_data *td) {
  auto *data = new hf3fs_usrbio_data{};
  td->io_ops_data = data;
  auto *options = static_cast<hf3fs_usrbio_options *>(td->eo);

  auto &ior_r = data->ior_r;
  int res = 0;
  if (options->ior_batch) {
    res = hf3fs_iorcreate5(&ior_r, options->mountpoint, td->o.iodepth, true, -1, 0);
  } else {
    res = hf3fs_iorcreate3(&ior_r,
                           options->mountpoint,
                           td->o.iodepth,
                           true,
                           options->ior_depth,
                           0,
                           options->ior_timeout,
                           -1);
  }
  if (res < 0) {
    td_verror(td, -res, "create USRBIO read ring");
    return -res;
  }

  auto &ior_w = data->ior_w;
  if (options->ior_batch) {
    res = hf3fs_iorcreate5(&ior_w, options->mountpoint, td->o.iodepth, false, -1, 0);
  } else {
    res = hf3fs_iorcreate(&ior_w, options->mountpoint, td->o.iodepth, false, options->ior_depth, -1);
  }
  if (res < 0) {
    td_verror(td, -res, "create USRBIO write ring");
    return -res;
  }

  data->io_us.resize(td->o.iodepth);

  return 0;
}

static enum fio_q_status hf3fs_usrbio_queue(struct thread_data *td, struct io_u *io_u) {
  auto *sd = static_cast<hf3fs_usrbio_data *>(td->io_ops_data);
  if (io_u->ddir != DDIR_READ && io_u->ddir != DDIR_WRITE) {
    io_u->error = EOPNOTSUPP;
    return FIO_Q_COMPLETED;
  }

  // A batch uses one ring. Keep its slots intact until fio reaps every event.
  if (sd->events || sd->queued == td->o.iodepth || (sd->queued && io_u->ddir != sd->last_ddir)) {
    return FIO_Q_BUSY;
  }
  sd->last_ddir = io_u->ddir;
  sd->io_us[sd->queued++] = io_u;
  return FIO_Q_QUEUED;
}

static int hf3fs_usrbio_commit(struct thread_data *td) {
  auto *sd = static_cast<hf3fs_usrbio_data *>(td->io_ops_data);
  auto &vec = sd->io_us;

  if (sd->queued == 0) {
    return 0;
  }

  io_u_mark_submit(td, sd->queued);

  int res = 0;
  bool read = (sd->last_ddir == DDIR_READ);
  auto &ior = read ? sd->ior_r : sd->ior_w;
  for (int i = 0; i < sd->queued; i++) {
    res = hf3fs_prep_io(&ior,
                        &sd->iov,
                        read,
                        vec[i]->xfer_buf,
                        vec[i]->file->fd,
                        vec[i]->offset,
                        vec[i]->xfer_buflen,
                        reinterpret_cast<void *>(static_cast<uintptr_t>(i + 1)));
    if (res < 0) {
      return res;
    }
  }
  res = hf3fs_submit_ios(&ior);
  if (res < 0) {
    return res;
  }

  std::vector<struct hf3fs_cqe> cqe(sd->queued);
  int completed = 0;
  while (completed < sd->queued) {
    int remaining = sd->queued - completed;
    res = hf3fs_wait_for_ios(&ior, cqe.data() + completed, remaining, remaining, nullptr);
    if (res <= 0 || res > remaining) {
      return res < 0 ? res : -EIO;
    }
    completed += res;
  }

  // CQEs may arrive out of order. Tag requests with stable 1-based slots,
  // and reject missing, duplicate, failed or short completions. Never let
  // fio count the requested length when storage transferred fewer bytes.
  std::vector<bool> seen(sd->queued, false);
  for (const auto &event : cqe) {
    uintptr_t slot = reinterpret_cast<uintptr_t>(event.userdata);
    if (slot == 0 || slot > static_cast<uintptr_t>(sd->queued) || seen[slot - 1]) {
      return -EIO;
    }
    seen[slot - 1] = true;
    auto *io = vec[slot - 1];
    if (event.result < 0) {
      io->error = -event.result;
      return -io->error;
    }
    if (static_cast<uint64_t>(event.result) != io->xfer_buflen) {
      io->error = EIO;
      return -EIO;
    }
  }

  sd->events = sd->queued;
  sd->queued = 0;

  return 0;
}

static int hf3fs_usrbio_getevents(struct thread_data *td,
                                  unsigned int,
                                  unsigned int max,
                                  const struct timespec fio_unused *t) {
  auto *sd = static_cast<hf3fs_usrbio_data *>(td->io_ops_data);
  const auto count = std::min<unsigned int>(max, sd->events);
  sd->events -= count;
  return count;
}

static struct io_u *hf3fs_usrbio_event(struct thread_data *td, int event) {
  auto *sd = static_cast<hf3fs_usrbio_data *>(td->io_ops_data);
  // getevents hands out the last 'count' slots, leaving earlier ones pending.
  return sd->io_us[sd->events + event];
}

static void hf3fs_usrbio_cleanup(struct thread_data *td) {
  auto *sd = static_cast<hf3fs_usrbio_data *>(td->io_ops_data);
  if (sd) {
    if (sd->ior_w.iorh) {
      hf3fs_iordestroy(&sd->ior_w);
    }
    if (sd->ior_r.iorh) {
      hf3fs_iordestroy(&sd->ior_r);
    }
    delete sd;
  }
}

static int hf3fs_usrbio_open(struct thread_data *td, struct fio_file *f) {
  const int flags = read_only || !td_write(td) ? O_RDONLY : O_RDWR;
  f->fd = open(f->file_name, flags);
  if (f->fd < 0) {
    int error = errno;
    td_verror(td, error, "open");
    return error;
  }
  // fio keeps this fd open until close_file; no internal duplicate is needed.
  // Unlike other USRBIO APIs, registration returns <= 0 on success, errno on failure.
  int result = hf3fs_reg_fd(f->fd, HF3FS_REG_FD_NO_DUPFD);
  if (result > 0) {
    close(f->fd);
    f->fd = -1;
    td_verror(td, result, "hf3fs_reg_fd");
    return result;
  }
  return 0;
}

static int hf3fs_usrbio_close(struct thread_data *td, struct fio_file *f) {
  hf3fs_dereg_fd(f->fd);
  close(f->fd);
  f->fd = -1;
  return 0;
}

static int hf3fs_usrbio_alloc(struct thread_data *td, size_t total_mem) {
  auto *options = static_cast<hf3fs_usrbio_options *>(td->eo);

  auto &iov = static_cast<hf3fs_usrbio_data *>(td->io_ops_data)->iov;
  auto res = hf3fs_iovcreate(&iov, options->mountpoint, total_mem, 0, -1);
  if (res < 0) {
    return res;
  }

  td->orig_buffer = reinterpret_cast<char *>(iov.base);
  return 0;
}

static void hf3fs_usrbio_free(struct thread_data *td) {
  auto *sd = static_cast<hf3fs_usrbio_data *>(td->io_ops_data);
  if (sd && sd->iov.iovh) {
    hf3fs_iovdestroy(&sd->iov);
  }
}

static int hf3fs_invalidate(struct thread_data *td, struct fio_file *f) { return 0; }

extern "C" {

static struct ioengine_ops ioengine;
void get_ioengine(struct ioengine_ops **ioengine_ptr) {
  *ioengine_ptr = &ioengine;

  ioengine.name = "hf3fs_usrbio";
  ioengine.version = FIO_IOOPS_VERSION;
  ioengine.flags = FIO_NODISKUTIL;
  ioengine.init = hf3fs_usrbio_init;
  ioengine.queue = hf3fs_usrbio_queue;
  ioengine.commit = hf3fs_usrbio_commit;
  ioengine.getevents = hf3fs_usrbio_getevents;
  ioengine.event = hf3fs_usrbio_event;
  ioengine.cleanup = hf3fs_usrbio_cleanup;
  ioengine.open_file = hf3fs_usrbio_open;
  ioengine.close_file = hf3fs_usrbio_close;
  ioengine.invalidate = hf3fs_invalidate;
  ioengine.get_file_size = generic_get_file_size;
  ioengine.iomem_alloc = hf3fs_usrbio_alloc;
  ioengine.iomem_free = hf3fs_usrbio_free;
  ioengine.option_struct_size = sizeof(struct hf3fs_usrbio_options);
  ioengine.options = options;
}
}
