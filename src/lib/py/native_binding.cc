// Python binding for the native 3FS client (FUSE-free).
//
// Exposes NativeClient to Python as a drop-in replacement for the
// USRBIO path — no FUSE mount, no privileged pod.
//
// ERROR-REPORTING CONTRACT (critical): in host processes that also
// load numpy, its bundled openblas+libgfortran break two-phase C++
// unwinding from this .so (libunwind.so.8 vs libgcc_s symbol
// interposition): ANY C++ throw —
// including pybind11's error_already_set — reaches std::terminate -> SIGABRT
// (exit -6, reproducible with `import numpy` before this module).
// Therefore no code path in this binding may throw a C++ exception.
// Errors are reported via PyErr_SetString (always with the GIL held) and
// error_already_set is re-thrown ONLY from the top of each method AFTER the
// GIL is held and the PyErr is set — pybind11's dispatcher then performs the
// Python-level propagation without C++ unwinding through our frames.
// Mirrors the USRBIO binding's errno-style error reporting philosophy.

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

#include <folly/experimental/coro/BlockingWait.h>

#include "common/utils/Result.h"
#include "lib/native_client/NativeClientFactory.h"

namespace py = pybind11;

namespace hf3fs::native {
namespace {

struct PyFileHandle {
  NativeClient::FileHandle fh;
};

struct PyNativeClient {
  std::unique_ptr<NativeClientFactory> factory;
  meta::UserInfo ui{meta::Uid(0), meta::Gid(0), ""};
};

std::string describe(const Status &st) {
  try {
    return st.describe();
  } catch (...) {
    return "(describe failed)";
  }
}

}  // namespace

PYBIND11_MODULE(hf3fs_native, m) {
  m.doc() = "Native 3FS client (FUSE-free, no mount/privileged)";

  py::class_<PyFileHandle, std::shared_ptr<PyFileHandle>>(m, "FileHandle")
      .def_property_readonly("size", [](const PyFileHandle &h) { return h.fh.size; });

  py::class_<PyNativeClient, std::shared_ptr<PyNativeClient>>(m, "NativeClient")
      .def(py::init([](const std::string &clusterId, const std::string &mgmtdAddr,
                       const std::string &userToken, bool forceTCP, uint64_t stagingBytes,
                       uint32_t ioTimeoutMs, uint32_t breakerCooldownMs) {
             // NativeClientFactory::create is noexcept-safe (no coroutines),
             // so a plain pybind11 exception translation is acceptable here:
             // no folly frames exist on this thread yet.
             auto c = std::make_shared<PyNativeClient>();
             auto res = NativeClientFactory::create(
                 {clusterId, mgmtdAddr, "", forceTCP, stagingBytes, ioTimeoutMs, breakerCooldownMs});
             if (!res) {
               PyErr_SetString(PyExc_RuntimeError,
                               ("create factory: " + describe(res.error())).c_str());
               throw py::error_already_set();
             }
             c->factory = std::move(*res);
             c->ui = meta::UserInfo{meta::Uid(0), meta::Gid(0), userToken};
             return c;
           }),
           py::arg("cluster_id"),
           py::arg("mgmtd_addr"),
           py::arg("user_token") = "",
           py::arg("force_tcp") = false,
           py::arg("staging_bytes") = 0,
           // Per-call storage retry bound + breaker cooldown (ms).
           py::arg("io_timeout_ms") = 5000,
           py::arg("breaker_cooldown_ms") = 30000)
      .def("start",
           [](PyNativeClient &self) {
             bool ok = false;
             std::string errmsg;
             {
               py::gil_scoped_release gr;
               // Fresh thread: this thread must not accumulate folly
               // AsyncStack frames (belt-and-braces alongside no-throw).
               std::thread t([&] {
                 auto res = self.factory->start();
                 ok = static_cast<bool>(res);
                 if (!ok) {
                   errmsg = "start: " + describe(res.error());
                   // Fully stop on failure: GC-destroy later races with
                   // mgmtd probe threads (SEGV in initMgmtds).
                   try {
                     self.factory->stop();
                   } catch (...) {
                     // swallow cleanup failures
                   }
                 }
               });
               t.join();
             }  // GIL reacquired
             if (!ok) {
               PyErr_SetString(PyExc_RuntimeError, errmsg.c_str());
               throw py::error_already_set();
             }
           })
      .def("stop",
           [](PyNativeClient &self) {
             py::gil_scoped_release gr;
             self.factory->stop();
           })
      .def("open",
           [](PyNativeClient &self, const std::string &path, uint64_t size) {
             Result<NativeClient::FileHandle> res = makeError(StatusCode::kUnknown, "uninit");
             {
               py::gil_scoped_release gr;
               res = folly::coro::blockingWait(
                   self.factory->client().open(self.ui, path, size));
             }
             if (!res) {
               PyErr_SetString(PyExc_RuntimeError,
                               ("open: " + describe(res.error())).c_str());
               throw py::error_already_set();
             }
             auto h = std::make_shared<PyFileHandle>();
             h->fh = std::move(*res);
             return h;
           },
           py::arg("path"),
           py::arg("size"))
      .def("read",
           [](PyNativeClient &self, std::shared_ptr<PyFileHandle> h, uint64_t off,
              py::buffer buf, size_t len) {
             auto info = buf.request(true);
             if ((size_t)info.size * info.itemsize < len) {
               PyErr_SetString(PyExc_ValueError, "buffer smaller than len");
               throw py::error_already_set();
             }
             Result<ssize_t> res = makeError(StatusCode::kUnknown, "uninit");
             {
               py::gil_scoped_release gr;
               res = folly::coro::blockingWait(
                   self.factory->client().read(self.ui, h->fh, off,
                                               (uint8_t *)info.ptr, len));
             }
             if (!res) {
               PyErr_SetString(PyExc_RuntimeError,
                               ("read: " + describe(res.error())).c_str());
               throw py::error_already_set();
             }
             return *res;
           },
           py::arg("fh"),
           py::arg("off"),
           py::arg("buf"),
           py::arg("len"))
      .def("write",
           [](PyNativeClient &self, std::shared_ptr<PyFileHandle> h, uint64_t off,
              py::buffer buf, size_t len) {
             auto info = buf.request(false);
             if ((size_t)info.size * info.itemsize < len) {
               PyErr_SetString(PyExc_ValueError, "buffer smaller than len");
               throw py::error_already_set();
             }
             Result<ssize_t> res = makeError(StatusCode::kUnknown, "uninit");
             {
               py::gil_scoped_release gr;
               res = folly::coro::blockingWait(
                   self.factory->client().write(self.ui, h->fh, off,
                                                (const uint8_t *)info.ptr, len));
             }
             if (!res) {
               PyErr_SetString(PyExc_RuntimeError,
                               ("write: " + describe(res.error())).c_str());
               throw py::error_already_set();
             }
             return *res;
           },
           py::arg("fh"),
           py::arg("off"),
           py::arg("buf"),
           py::arg("len"))
      .def("batch_read",
           [](PyNativeClient &self, std::shared_ptr<PyFileHandle> h,
              std::vector<uint64_t> offsets, py::list buffers) {
             // USRBIO-compatible entry: (offsets, tensors) -> List[int].
             // Gathers (buf, len) from each buffer and issues ONE C++ batch.
             std::vector<hf3fs::native::NativeClient::BatchIO> ios;
             ios.reserve(offsets.size());
             for (size_t i = 0; i < offsets.size(); ++i) {
               auto info = py::buffer(buffers[i]).request(true);
               ios.push_back({offsets[i], static_cast<uint8_t *>(info.ptr),
                              (size_t)info.size * info.itemsize});
             }
             std::vector<ssize_t> res;
             std::string errmsg;  // filled with GIL released; raised only after re-acquire
             {
               py::gil_scoped_release gr;
               auto r = folly::coro::blockingWait(
                   self.factory->client().batch_read(self.ui, h->fh, ios));
               if (!r) errmsg = "batch_read: " + describe(r.error());
               else res = std::move(*r);
             }
             if (!errmsg.empty()) {
               // GIL is held here (the release scope closed): PyErr + the
               // pybind boundary throw are safe (no-throw contract —
               // never touch the CPython API with the GIL released; the
               // in-scope version raced concurrent fail-fast error
               // paths and segfaulted the interpreter).
               PyErr_SetString(PyExc_RuntimeError, errmsg.c_str());
               throw py::error_already_set();
             }
             if (res.size() != ios.size()) {
               PyErr_SetString(PyExc_RuntimeError, "batch_read size mismatch");
               throw py::error_already_set();
             }
             return res;
           },
           py::arg("fh"),
           py::arg("offsets"),
           py::arg("buffers"))
      .def("batch_read_ptrs",
           [](PyNativeClient &self, std::shared_ptr<PyFileHandle> h,
              std::vector<uint64_t> offsets, std::vector<uint64_t> ptrs,
              std::vector<uint64_t> sizes) {
             // Zero-copy entry for callers that cannot use the buffer
             // protocol (e.g. torch.Tensor — no PEP 3118 support).
             // Caller guarantees each ptr stays valid for the call duration.
             if (ptrs.size() != offsets.size() || sizes.size() != offsets.size()) {
               PyErr_SetString(PyExc_ValueError, "batch_read_ptrs: length mismatch");
               throw py::error_already_set();
             }
             std::vector<hf3fs::native::NativeClient::BatchIO> ios;
             ios.reserve(offsets.size());
             for (size_t i = 0; i < offsets.size(); ++i) {
               ios.push_back({offsets[i], reinterpret_cast<uint8_t *>(ptrs[i]),
                              static_cast<size_t>(sizes[i])});
             }
             std::vector<ssize_t> res;
             std::string errmsg;  // filled with GIL released; raised only after re-acquire
             {
               py::gil_scoped_release gr;
               auto r = folly::coro::blockingWait(
                   self.factory->client().batch_read(self.ui, h->fh, ios));
               if (!r) errmsg = "batch_read_ptrs: " + describe(r.error());
               else res = std::move(*r);
             }
             if (!errmsg.empty()) {
               PyErr_SetString(PyExc_RuntimeError, errmsg.c_str());  // GIL held
               throw py::error_already_set();
             }
             if (res.size() != ios.size()) {
               PyErr_SetString(PyExc_RuntimeError, "batch_read_ptrs size mismatch");
               throw py::error_already_set();
             }
             return res;
           },
           py::arg("fh"),
           py::arg("offsets"),
           py::arg("ptrs"),
           py::arg("sizes"))
      .def("batch_write_ptrs",
           [](PyNativeClient &self, std::shared_ptr<PyFileHandle> h,
              std::vector<uint64_t> offsets, std::vector<uint64_t> ptrs,
              std::vector<uint64_t> sizes) {
             if (ptrs.size() != offsets.size() || sizes.size() != offsets.size()) {
               PyErr_SetString(PyExc_ValueError, "batch_write_ptrs: length mismatch");
               throw py::error_already_set();
             }
             std::vector<hf3fs::native::NativeClient::ConstBatchIO> ios;
             ios.reserve(offsets.size());
             for (size_t i = 0; i < offsets.size(); ++i) {
               ios.push_back({offsets[i], reinterpret_cast<const uint8_t *>(ptrs[i]),
                              static_cast<size_t>(sizes[i])});
             }
             std::vector<ssize_t> res;
             std::string errmsg;  // filled with GIL released; raised only after re-acquire
             {
               py::gil_scoped_release gr;
               auto r = folly::coro::blockingWait(
                   self.factory->client().batch_write(self.ui, h->fh, ios));
               if (!r) errmsg = "batch_write_ptrs: " + describe(r.error());
               else res = std::move(*r);
             }
             if (!errmsg.empty()) {
               PyErr_SetString(PyExc_RuntimeError, errmsg.c_str());  // GIL held
               throw py::error_already_set();
             }
             if (res.size() != ios.size()) {
               PyErr_SetString(PyExc_RuntimeError, "batch_write_ptrs size mismatch");
               throw py::error_already_set();
             }
             return res;
           },
           py::arg("fh"),
           py::arg("offsets"),
           py::arg("ptrs"),
           py::arg("sizes"))
      .def("batch_write",
           [](PyNativeClient &self, std::shared_ptr<PyFileHandle> h,
              std::vector<uint64_t> offsets, py::list buffers) {
             std::vector<hf3fs::native::NativeClient::ConstBatchIO> ios;
             ios.reserve(offsets.size());
             for (size_t i = 0; i < offsets.size(); ++i) {
               auto info = py::buffer(buffers[i]).request(false);
               ios.push_back({offsets[i], static_cast<const uint8_t *>(info.ptr),
                              (size_t)info.size * info.itemsize});
             }
             std::vector<ssize_t> res;
             std::string errmsg;  // filled with GIL released; raised only after re-acquire
             {
               py::gil_scoped_release gr;
               auto r = folly::coro::blockingWait(
                   self.factory->client().batch_write(self.ui, h->fh, ios));
               if (!r) errmsg = "batch_write: " + describe(r.error());
               else res = std::move(*r);
             }
             if (!errmsg.empty()) {
               PyErr_SetString(PyExc_RuntimeError, errmsg.c_str());  // GIL held
               throw py::error_already_set();
             }
             if (res.size() != ios.size()) {
               PyErr_SetString(PyExc_RuntimeError, "batch_write size mismatch");
               throw py::error_already_set();
             }
             return res;
           },
           py::arg("fh"),
           py::arg("offsets"),
           py::arg("buffers"))
      .def("sync",
           [](PyNativeClient &self, std::shared_ptr<PyFileHandle> h) {
             std::string errmsg;
             bool ok = false;
             {
               py::gil_scoped_release gr;
               auto res = folly::coro::blockingWait(
                   self.factory->client().sync(self.ui, h->fh));
               ok = static_cast<bool>(res);
               if (!ok) errmsg = "sync: " + describe(res.error());
             }
             if (!ok) {
               PyErr_SetString(PyExc_RuntimeError, errmsg.c_str());
               throw py::error_already_set();
             }
           },
           py::arg("fh"))
      .def("close",
           [](PyNativeClient &self, std::shared_ptr<PyFileHandle> h) {
             {
               py::gil_scoped_release gr;
               folly::coro::blockingWait(
                   self.factory->client().close(self.ui, h->fh));
             }
           },
           py::arg("fh"));
}

}  // namespace hf3fs::native
