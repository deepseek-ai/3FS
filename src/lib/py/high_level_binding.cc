#include <pybind11/chrono.h>
#include <pybind11/gil.h>
#include <pybind11/pybind11.h>
#include <pybind11/pytypes.h>
#include <pybind11/stl.h>

#include "lib/api/HighLevelFuseIo.h"

namespace py = pybind11;

namespace hf3fs::high_level_fuse_io {

auto run_without_gil(auto &&f) {
  py::gil_scoped_release release;
  return f();
}

PYBIND11_MODULE(hf3fs_py_high_level, m) {
  py::class_<Config>(m, "HighLevelIoConfig")
      .def(py::init<>())
      .def_readwrite("hf3fs_mount_point", &Config::hf3fs_mount_point)
      .def_readwrite("num_threads", &Config::num_threads)
      .def_readwrite("queue_capacity", &Config::queue_capacity)
      .def_readwrite("iov_size", &Config::iov_size)
      .def_readwrite("ior_entries", &Config::ior_entries)
      .def_readwrite("numa", &Config::numa);
  py::class_<Iocb>(m, "HighLevelIocb", py::dynamic_attr())
      .def(py::init<>())
      .def_readwrite("offset", &Iocb::offset)
      .def_readwrite("fd", &Iocb::fd)
      .def("set_buffer", [](Iocb &self, py::buffer buf) {
        py::buffer_info info = buf.request(true);
        size_t total_bytes = info.size * info.itemsize;

        self.buf = info.ptr;
        self.nbytes = static_cast<uint64_t>(total_bytes);

        py::gil_scoped_acquire acquire;
        py::cast(self).attr("_buffer") = buf;
      });
  py::class_<Client>(m, "HighLevelClient")
      .def(py::init<>())
      .def("init", &Client::init)
      .def("read",
           [](Client &client, const std::vector<Iocb> &iocbs) {
             return run_without_gil([&] { return client.read(iocbs); });
           })
      .def("write",
           [](Client &client, const std::vector<Iocb> &iocbs) {
             return run_without_gil([&] { return client.write(iocbs); });
           })
      .def("reg_fd", &Client::reg_fd)
      .def("dereg_fd", &Client::dereg_fd);
}

}  // namespace hf3fs::high_level_fuse_io