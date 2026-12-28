#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fmt/format.h>
#include <pybind11/chrono.h>
#include <pybind11/pybind11.h>
#include <pybind11/pytypes.h>
#include <pybind11/stl.h>
#include <stdexcept>

#include "common/utils/Uuid.h"
#include "lib/api/fuse.h"
#include "lib/api/hf3fs_fuse_io.h"

namespace py = pybind11;

struct OSException {
  int errcode;
};

struct Hf3fsIovWithRes : public hf3fs_iov {
  std::shared_ptr<Hf3fsIovWithRes> base_iov;
  ssize_t result = 0;
  // true only for a handle created by iovcreate(): it owns the shm and is the
  // only kind iovdestroy() accepts. wrapped/slice/shared handles leave it false.
  bool owned = false;
  // set on a handle returned by iovshare(): it owns no shm, so iovunshare() is
  // its only cleanup call.
  bool shared = false;
  py::object userdata;
};

struct Hf3fsIorWithIovs : public hf3fs_ior {
  std::vector<std::shared_ptr<Hf3fsIovWithRes>> iovs;
};

// Slices/shared handles keep the owner alive through base_iov, but an explicit
// iovdestroy() clears the owner's base; touching such a handle would be a
// use-after-free, so every Python-facing accessor checks it first.
static void requireLive(const Hf3fsIovWithRes &iov) {
  // an explicit iovdestroy() clears the owner's base; iovunshare() clears the
  // shared handle's own base while the owner is still alive, so check both.
  if (iov.base == nullptr) {
    throw std::runtime_error("the iovec has been destroyed");
  }
  if (iov.base_iov && iov.base_iov->base == nullptr) {
    throw std::runtime_error("the owner iovec has been destroyed");
  }
}

PYBIND11_MODULE(hf3fs_py_fuse_io, m) {
  py::register_exception_translator([](std::exception_ptr p) {
    try {
      if (p) std::rethrow_exception(p);
    } catch (const OSException &e) {
      errno = e.errcode;
      PyErr_SetFromErrno(PyExc_OSError);
    }
  });

  m.def(
       "extract_mount_point",
       [](const std::string &path) -> std::optional<std::string> {
         char mp[4096];
         auto res = hf3fs_extract_mount_point(mp, sizeof(mp), path.c_str());
         if (res < 0) {
           return std::nullopt;
         } else if (res > (int)sizeof(mp)) {
           throw OSException{ENAMETOOLONG};
         } else {
           return std::string(mp);
         }
       },
       py::arg("path"),
       R"(
         从文件路径中获取hf3fs的挂载点，用于iov和ior的创建

         Args:
           path: hf3fs上的文件路径
        )")
      .def(
          "register_fd",
          [](int fd, uint64_t flags) {
            auto res = hf3fs_reg_fd(fd, flags);
            if (res > 0) {
              throw OSException{res};
            }
          },
          py::arg("fd"),
          py::arg("flags") = HF3FS_REG_FD_NO_DUPFD,
          R"(
        注册文件描述符，使得后续 fuse io 接口可以从该 fd 读取
        同一个 fd 在取消注册前不可重复注册；注册期间须保持 fd 打开，关闭前先取消注册

        Args:
          fd: 文件描述符
          flags: 默认为 HF3FS_REG_FD_NO_DUPFD，只注册 fd 本身；HF3FS_REG_FD_DUPFD 为旧的 dup 模式
                 （库内部额外 dup 并持有一个 fd），仅为兼容保留，新代码不要使用
       )")
      .def("deregister_fd",
           &hf3fs_dereg_fd,
           py::arg("fd"),
           R"(
        取消注册文件描述符，使得后续 fuse io 接口不可从此 fd 读取
        文件如果已被注册，则在 close 前必须取消注册，否则可能导致后续其他文件读取错误

        Args:
          fd: 文件描述符
      )");

  // register_fd() defaults to the no-dup flag. it stays exposed so callers can pass
  // it explicitly: libraries older than that default register in dup mode without it.
  m.attr("HF3FS_REG_FD_NO_DUPFD") = HF3FS_REG_FD_NO_DUPFD;
  m.attr("HF3FS_REG_FD_DUPFD") = HF3FS_REG_FD_DUPFD;

  m.def(
      "force_fsync",
      [](int fd) {
        py::gil_scoped_release release;
        return ioctl(fd, hf3fs::lib::fuse::HF3FS_IOC_FSYNC);
      },
      py::arg("fd"),
      R"(
        强制刷新文件长度，使得下次 stat 操作返回正确的文件长度

        Args:
          fd: 文件描述符，要求可读
      )");
  m.def(
      "hardlink",
      [](const std::string &target, const std::string &link_name) {
        int ret = hf3fs_hardlink(target.c_str(), link_name.c_str());
        if (ret != 0) {
          throw OSException{errno};
        }
      },
      py::arg("target"),
      py::arg("link_name"));

  py::class_<Hf3fsIovWithRes, std::shared_ptr<struct Hf3fsIovWithRes>>(m,
                                                                       "iovec",
                                                                       py::buffer_protocol(),
                                                                       R"(
    用于 fuse io 读写的共享内存，支持从给定的 Python SharedMemory 对象构建，支持 buffer protocol，支持绑定 numa
  )")
      .def_buffer([](const Hf3fsIovWithRes &iov) -> py::buffer_info {
        requireLive(iov);
        return py::buffer_info(iov.base, 1, py::format_descriptor<uint8_t>::format(), 1, {iov.size}, {1});
      })
      .def(py::init([](py::buffer base,
                       std::string_view id,
                       const char *hf3fs_mount_point,
                       size_t block_size = 0,
                       int numa = -1) {
             auto iov = std::make_shared<struct Hf3fsIovWithRes>();
             hf3fs::Uuid uuid;

             auto idRes = hf3fs::Uuid::fromHexString(id);
             if (!idRes) {
               throw std::invalid_argument(fmt::format("id '{}' is not a valid UUID ", *idRes));
             }
             uuid = *idRes;

             auto bufInfo = base.request(true);
             auto size = bufInfo.itemsize * (uint64_t)bufInfo.size;
             auto ptr = (uint8_t *)bufInfo.ptr;

             auto res = hf3fs_iovwrap(iov.get(), ptr, uuid.data, hf3fs_mount_point, size, block_size, numa);
             if (res < 0) {
               throw OSException{-res};
             }

             return iov;
           }),
           py::arg("base"),
           py::arg("id"),
           py::arg("hf3fs_mount_point"),
           py::arg("block_size") = 0,
           py::arg("numa") = -1)
      .def(
          "slice_by",
          [](const std::shared_ptr<Hf3fsIovWithRes> &self, py::buffer buf) {
            requireLive(*self);
            auto bufInfo = buf.request(true);
            auto ptr = (uint8_t *)bufInfo.ptr;
            auto bs = bufInfo.itemsize * (uint64_t)bufInfo.size;

            if (ptr < self->base) {
              throw std::out_of_range("given buf is out of range");
            }
            size_t off = (uint8_t *)ptr - (uint8_t *)self->base;
            size_t bytes = bs;
            if (off + bytes > self->size) {
              throw std::out_of_range("given buf is out of range");
            }

            auto iov = std::make_shared<struct Hf3fsIovWithRes>();
            iov->base = ptr;
            iov->size = bs;
            iov->block_size = self->block_size;
            iov->numa = self->numa;

            memcpy(iov->id, self->id, sizeof(self->id));
            strcpy(iov->mount_point, self->mount_point);

            iov->base_iov = self->base_iov ? self->base_iov : self;

            return iov;
          },
          py::arg("buf"),
          R"(
            将 iovec 切片到 buf 对应的地址区间
            用户需保证 buf 为一段连续内存，且 buf 的地址区间完全在 iovec 内
            
            Args:
              buf: Python buffer 对象
           )")
      .def("__getitem__",
           [](const std::shared_ptr<Hf3fsIovWithRes> &self, const py::slice &slice) {
             requireLive(*self);
             size_t start = 0, stop = 0, step = 0, slicelength = 0;
             if (!slice.compute(self->size, &start, &stop, &step, &slicelength)) {
               throw py::error_already_set();
             } else if (step != 1) {
               throw std::invalid_argument("step not 1 when slicing iovec");
             }

             auto iov = std::make_shared<struct Hf3fsIovWithRes>();
             iov->base = self->base + start;
             iov->size = slicelength;
             iov->block_size = self->block_size;
             iov->numa = self->numa;

             memcpy(iov->id, self->id, sizeof(self->id));
             strcpy(iov->mount_point, self->mount_point);

             iov->base_iov = self->base_iov ? self->base_iov : self;

             // XLOGF(DBG,
             //       "self {} iov {} base {} base off {} size {}",
             //       (void *)self.get(),
             //       (void *)iov.get(),
             //       (void *)iov->base,
             //       iov->base_off,
             //       iov->size);

             return iov;
           })
      .def_readonly("result", &Hf3fsIovWithRes::result, R"(
        操作结果返回值，如结果为正代表实际读写的字节数，如结果为负代表 -errno
        如读取字节数小于请求字节数，可能是文件已到末尾，或者读到文件中间空洞，这两种情况需用户自行区分
      )")
      .def_property_readonly("base_off",
                             [](const std::shared_ptr<Hf3fsIovWithRes> &self) {
                               return self->base_iov ? self->base - self->base_iov->base : 0;
                             })
      .def_property_readonly(
          "id",
          [](const std::shared_ptr<Hf3fsIovWithRes> &self) {
            hf3fs::Uuid uuid;
            memcpy(uuid.data, self->id, sizeof(self->id));
            return uuid.toHexString();
          },
          R"(
        iovec 的 uuid（16 字节 id 的 hex 表示），与 block_size 一起可拼出该 iovec
        在 <mount>/3fs-virt/iovs 下的注册名
      )")
      .def_property_readonly(
          "userdata",
          [](const std::shared_ptr<Hf3fsIovWithRes> &self) { return self->userdata; },
          R"(
        操作对应的 userdata，由 prepare 函数指定
      )");

  m.def(
      "iovshare",
      [](const std::shared_ptr<Hf3fsIovWithRes> &src, const char *hf3fs_mount_point) {
        auto iov = std::make_shared<struct Hf3fsIovWithRes>();
        int res;
        {
          py::gil_scoped_release release;
          res = hf3fs_iovshare(iov.get(), src.get(), hf3fs_mount_point);
        }
        if (res < 0) {
          throw OSException{-res};
        }
        // a shared handle owns no shm: hold the owner through base_iov (prepare
        // and slicing already use that field) so the owner cannot be garbage
        // collected while the shared handle is alive. `owned` stays false, so
        // iovdestroy() rejects it and only iovunshare() cleans it up.
        iov->base_iov = src;
        iov->shared = true;
        return iov;
      },
      py::arg("src"),
      py::arg("hf3fs_mount_point"),
      R"(
        将已有 iovec 的共享内存注册到另一个 hf3fs 挂载点，返回可用于该挂载读写的新 iovec 句柄。
        共享 buffer 不拥有 shm；使用完毕后调用 iovunshare 注销（无需也不能 destroy）。
      )");
  m.def(
      "iovunshare",
      [](const std::shared_ptr<Hf3fsIovWithRes> &iov, const char *hf3fs_mount_point) {
        int res;
        {
          py::gil_scoped_release release;
          res = hf3fs_iovunshare(iov.get(), hf3fs_mount_point);
        }
        if (res < 0) {
          throw OSException{-res};
        }
      },
      py::arg("iov"),
      py::arg("hf3fs_mount_point"),
      R"(
        从 hf3fs 挂载点移除 iovshare 创建的共享内存注册；shm 本身保持不变，成功后句柄被清空。
      )");

  m.def(
      "iovcreate",
      [](const char *hf3fs_mount_point, size_t size, size_t block_size = 0, int numa = -1) {
        // iovcreate() returns an owner handle: it owns its shm and must be
        // destroyed with iovdestroy(). The deleter only destroys the shm while
        // `owned` is still set, so an explicit iovdestroy() (which clears the
        // flag) followed by garbage collection does not free the shm twice.
        auto iov = std::shared_ptr<Hf3fsIovWithRes>(new Hf3fsIovWithRes{}, [](Hf3fsIovWithRes *p) {
          if (p->owned && p->iovh) {
            hf3fs_iovdestroy(p);
          }
          delete p;
        });
        int res;
        {
          py::gil_scoped_release release;
          res = hf3fs_iovcreate2(iov.get(), hf3fs_mount_point, size, block_size, numa, nullptr);
        }
        if (res < 0) {
          throw OSException{-res};
        }
        iov->owned = true;
        return iov;
      },
      py::arg("hf3fs_mount_point"),
      py::arg("size"),
      py::arg("block_size") = 0,
      py::arg("numa") = -1,
      R"(
        创建一个 owner iovec（hf3fs_iovcreate2），返回的句柄销毁时会调用 hf3fs_iovdestroy()
      )");
  m.def(
      "iovdestroy",
      [](std::shared_ptr<Hf3fsIovWithRes> &iov) {
        if (iov) {
          if (!iov->owned) {
            throw std::invalid_argument("iovdestroy() only applies to an iovcreate handle");
          }
          hf3fs_iovdestroy(iov.get());
          // clear the handle even if Python still references it: otherwise a
          // later buffer-protocol access would dereference the unmapped buffer
          iov->base = nullptr;
          iov->size = 0;
          iov->block_size = 0;
          iov->iovh = nullptr;
          iov->owned = false;
          iov->shared = false;
        }
        iov.reset();
      },
      py::arg("iov"),
      R"(
        销毁 owner iovec，只接受 iovcreate() 返回的句柄；wrapped/shared 句柄会抛 ValueError
      )");

  py::class_<Hf3fsIorWithIovs, std::shared_ptr<Hf3fsIorWithIovs>>(m, "ioring", R"(
    用于提交 fuse io 读写任务的队列，负责与 fuse 进程的通信
  )")
      .def(py::init([](const char *hf3fs_mount_point,
                       int entries,
                       bool for_read = true,
                       int io_depth = 0,
                       std::optional<int> priority = std::nullopt,
                       std::optional<int> timeout = std::nullopt,
                       int numa = -1,
                       int flags = 0,
                       bool batch = false) {
             std::shared_ptr<Hf3fsIorWithIovs> ior(new Hf3fsIorWithIovs{}, [](auto p) {
               hf3fs_iordestroy(p);
               delete p;
             });

             (void)priority;
             int res = 0;
             if (!batch) {
               res = hf3fs_iorcreate4(ior.get(),
                                      hf3fs_mount_point,
                                      entries,
                                      for_read,
                                      io_depth,
                                      timeout.value_or(0),
                                      numa,
                                      flags);
             } else {
               res = hf3fs_iorcreate5(ior.get(), hf3fs_mount_point, entries, for_read, numa, flags);
             }
             if (res < 0) {
               throw OSException{-res};
             }

             ior->iovs.resize(hf3fs_io_entries(ior.get()));
             return ior;
           }),
           py::arg("hf3fs_mount_point"),
           py::arg("entries"),
           py::arg("for_read") = true,
           py::arg("io_depth") = 0,
           py::arg("priority") = std::nullopt,
           py::arg("timeout") = std::nullopt,
           py::arg("numa") = -1,
           py::arg("flags") = 0,
           py::arg("batch") = false)
      .def_static("size_for_entries", &hf3fs_ior_size)
      .def_property_readonly("entries",
                             [](const std::shared_ptr<Hf3fsIorWithIovs> &self) { return hf3fs_io_entries(self.get()); })
      .def(
          "prepare",
          [](const std::shared_ptr<Hf3fsIorWithIovs> &self,
             const std::shared_ptr<Hf3fsIovWithRes> &iov,
             bool read,
             int fd,
             size_t off,
             const py::object &userdata) {
            // XLOGF(DBG,
            //       "iov {} base {} base off {} size {}",
            //       (void *)iov.get(),
            //       (void *)iov->base,
            //       iov->base_off,
            //       iov->size);

            userdata.inc_ref();
            int res;
            {
              py::gil_scoped_release gr;
              res = hf3fs_prep_io(self.get(),
                                  (iov->base_iov ? iov->base_iov : iov).get(),
                                  read,
                                  iov->base,
                                  fd,
                                  off,
                                  iov->size,
                                  (void *)userdata.ptr());
            }
            if (res < 0) {
              userdata.dec_ref();
              throw OSException{-res};
            }

            self->iovs[res] = iov;
            return self;
          },
          py::arg("iov"),
          py::arg("read"),
          py::arg("fd"),
          py::arg("off"),
          py::arg("userdata") = py::none(),
          R"(
            通过 ioring 对象请求后台读写任务
            prepare 调用过后，该读写会加入 fuse io 的后台队列，并随时可能被执行

            Args:
              iov: 读写使用的 iov slice，其长度为实际操作文件的长度
              read: True / False，需与 ioring 的参数一致
              fd: 文件描述符
              off: 文件读取或写入偏移量
              userdata: 默认为 None，可以指定一个 Python object，用户需确保该 object 不会被垃圾回收
          )")
      .def(
          "submit",
          [](const std::shared_ptr<Hf3fsIorWithIovs> &self) {
            py::gil_scoped_release gr;
            auto res = hf3fs_submit_ios(self.get());
            if (res < 0) {
              throw OSException{-res};
            }

            return self;
          },
          R"(
            通知 ioring 后台队列有新的读写任务
           )")
      .def(
          "wait",
          [](const std::shared_ptr<Hf3fsIorWithIovs> &self,
             int max_results = 0,
             int min_results = 0,
             std::optional<std::chrono::microseconds> timeout = std::nullopt) {
            std::vector<std::shared_ptr<Hf3fsIovWithRes>> out;
            std::vector<void *> userdataList;
            {
              py::gil_scoped_release gr;

              if (max_results < min_results) {
                max_results = min_results;
              }

              struct timespec start, ts;
              struct timespec *tsp = nullptr;
              auto res = clock_gettime(CLOCK_REALTIME, &start);
              if (res < 0) {
                auto err = errno;
                throw OSException{-err};
              }

              if (timeout) {
                ts = start;

                XLOGF(DBG, "timeout {}us", timeout->count());

                ts.tv_sec += (uint64_t)timeout->count() / 1000000;
                ts.tv_nsec += (uint64_t)timeout->count() % 1000000 * 1000;
                ts.tv_sec += ts.tv_nsec / 1000000000;
                ts.tv_nsec %= 1000000000;

                tsp = &ts;
              }

              std::vector<struct hf3fs_cqe> cqes(max_results > 0 ? max_results : min_results > 0 ? min_results : 1);
              out.reserve(max_results > 0 ? max_results : min_results > 0 ? min_results : 1024);
              userdataList.reserve(max_results > 0 ? max_results : min_results > 0 ? min_results : 1024);

              do {
                XLOGF(DBG, "to wait for ios");

                // if we got enough results, wait without timeout
                auto res = hf3fs_wait_for_ios(self.get(),
                                              cqes.data(),
                                              cqes.size(),
                                              min_results - (int)out.size(),
                                              (int)out.size() < min_results ? tsp : &start);

                XLOGF(DBG, "waited for ios with res {}", res);

                if (res < 0) {
                  if (out.empty()) {
                    throw OSException{-res};
                  } else {
                    // so the fetched results won't be wasted
                    break;
                  }
                }

                for (int i = 0; i < res; ++i) {
                  auto idx = cqes[i].index;
                  XLOGF(DBG, "iov idx {}", idx);
                  auto &iov = self->iovs[idx];
                  if (!iov) {
                    XLOGF(FATAL, "same cqe {} fetched more than once", cqes[i].index);
                  }
                  iov->result = cqes[i].result;
                  out.emplace_back(std::move(iov));
                  userdataList.emplace_back(cqes[i].userdata);
                  iov.reset();
                }

                if (!res) {
                  break;
                }
              } while ((int)out.size() < max_results);
            }

            // GIL is held again; take over the reference added by prepare()
            for (size_t i = 0; i < out.size(); ++i) {
              out[i]->userdata = py::reinterpret_steal<py::object>((PyObject *)userdataList[i]);
            }

            return out;
          },
          py::kw_only(),
          py::arg("max_results") = 0,
          py::arg("min_results") = 0,
          py::arg("timeout") = std::nullopt,
          R"(
            等待 ioring 返回后台队列操作结果

            Args:
              max_results: 最大返回结果数
              min_results: 最小返回结果数
              timeout: 超时时间，默认为 None，代表无超时限制
          )")
      .def("destroy", [](const std::shared_ptr<Hf3fsIorWithIovs> &self) { hf3fs_iordestroy(self.get()); });

  m.def(
      "punch_hole",
      [](const std::string &filename, const std::vector<size_t> &start, const std::vector<size_t> &end, size_t flags) {
        if (start.size() != end.size() || start.size() > HF3FS_IOCTL_PUNCH_HOLE_MAX) {
          throw std::runtime_error("size not equal");
        }
        int fd = open(filename.c_str(), O_RDWR);
        auto res = hf3fs_punchhole(fd, start.size(), start.data(), end.data(), flags);
        close(fd);
        if (res != 0) {
          throw OSException{res};
        }
      },
      py::arg("filename"),
      py::arg("start"),
      py::arg("end"),
      py::arg("flags") = 0);

  m.def(
      "punch_hole",
      [](int fd, const std::vector<size_t> &start, const std::vector<size_t> &end, size_t flags) {
        if (start.size() != end.size() || start.size() > HF3FS_IOCTL_PUNCH_HOLE_MAX) {
          throw std::runtime_error("size not equal");
        }
        auto res = hf3fs_punchhole(fd, start.size(), start.data(), end.data(), flags);
        if (res != 0) {
          throw OSException{res};
        }
      },
      py::arg("fd"),
      py::arg("start"),
      py::arg("end"),
      py::arg("flags") = 0);
}
