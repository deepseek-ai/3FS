HF3FS_INCLUDE_DIR ?= ../../src/lib/api
HF3FS_LIB_DIR ?= ../../build/src/lib/api
CXXFLAGS ?= -O3

PLUGIN = hf3fs_usrbio.so

.PHONY: all clean
all: $(PLUGIN)

$(PLUGIN): hf3fs_usrbio.cpp Makefile $(HF3FS_INCLUDE_DIR)/hf3fs_fuse_io.h $(HF3FS_LIB_DIR)/libhf3fs_api_shared.so
	@test -n "$(FIO_SRC_DIR)" && test -f "$(FIO_SRC_DIR)/config-host.h" || \
		{ echo "Set FIO_SRC_DIR to the fio source tree used to build your fio binary." >&2; exit 1; }
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=gnu++20 -fPIC -shared \
		-I$(HF3FS_INCLUDE_DIR) -isystem "$(FIO_SRC_DIR)" -include config-host.h \
		$< -o $@ $(LDFLAGS) -L$(HF3FS_LIB_DIR) -lhf3fs_api_shared -Wl,-rpath,$(abspath $(HF3FS_LIB_DIR))

clean:
	$(RM) $(PLUGIN)
