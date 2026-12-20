# Lumen native core (roadmap 3.1), built on the phone with Termux clang.
#   make lib    liblumen.so + the bundled libc++_shared.so into $(LIBDIR), checked by check-elf.sh
#   make cli    lumen-cli (a Termux program on the same sources plus the burst tools) at $(CLI)
# build.sh runs `make lib` with LIBDIR inside build/. /storage is mounted noexec, so lumen-cli
# goes to Termux's TMPDIR by default.

PREFIX ?= /data/data/com.termux/files/usr
TMPDIR ?= $(PREFIX)/tmp
LIBDIR ?= ../build/native/lib/arm64-v8a
CLI ?= $(TMPDIR)/lumen-cli

CXX := clang++
TARGET := --target=aarch64-linux-android33
CXXFLAGS := $(TARGET) -std=c++17 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti \
	-ffunction-sections -fdata-sections -Iinclude
SRCS := src/core.cpp src/ae.cpp src/cl_loader.cpp src/pool.cpp src/merge.cpp src/merge_cl.cpp src/merge_job.cpp src/hot.cpp src/noise.cpp src/dng.cpp \
	src/photo.cpp src/lbf.cpp src/json.cpp
# lumen-cli only: development renders (zlib for PNG, Termux's libz).
CLI_SRCS := src/cli.cpp src/preview.cpp
# libjpeg-turbo, linked statically into both (Termux package libjpeg-turbo-static); liblumen.so
# keeps its symbols hidden.
JPEG := $(PREFIX)/lib/libjpeg.a
HDRS := include/lumen_core.h src/ae.h src/cl_loader.h src/lbf.h src/json.h src/preview.h src/merge.h src/merge_cl.h src/merge_job.h src/hot.h src/noise.h src/dng.h src/photo.h src/pool.h

.PHONY: lib cli clean
lib: $(LIBDIR)/liblumen.so $(LIBDIR)/libc++_shared.so
	sh check-elf.sh $(LIBDIR)/liblumen.so $(LIBDIR)/libc++_shared.so

# Termux clang always adds RUNPATH=$(PREFIX)/lib, which an app must not carry: patchelf drops it.
# 16 KB segment alignment keeps the library loadable on 16 KB-page devices.
$(LIBDIR)/liblumen.so: $(SRCS) src/jni.cpp $(HDRS)
	mkdir -p $(LIBDIR)
	$(CXX) $(CXXFLAGS) -fPIC -fvisibility=hidden -shared -o $@ $(SRCS) src/jni.cpp \
		-Wl,-soname,liblumen.so -Wl,--no-undefined -Wl,--gc-sections -Wl,-z,max-page-size=16384 \
		-Wl,--build-id=sha1 -Wl,--exclude-libs,ALL $(JPEG) -ldl
	patchelf --remove-rpath $@

$(LIBDIR)/libc++_shared.so: $(PREFIX)/lib/libc++_shared.so
	mkdir -p $(LIBDIR)
	cp $< $@
	chmod 644 $@
	patchelf --remove-rpath $@

# lumen-cli is a wrapper around lumen-cli.bin. Termux processes reach the vendor OpenCL only with
# /vendor/lib64 on LD_LIBRARY_PATH, and the vendor driver's dependencies must come from there, but
# /vendor/lib64 also holds an older libc++_shared.so: Termux's copy is preloaded to win.
cli: $(CLI)
$(CLI): $(CLI).bin
	printf '#!$(PREFIX)/bin/sh\nLD_PRELOAD=$(PREFIX)/lib/libc++_shared.so LD_LIBRARY_PATH=/vendor/lib64 exec %s "$$@"\n' '$(CLI).bin' > $@
	chmod 755 $@
$(CLI).bin: $(SRCS) $(CLI_SRCS) $(HDRS)
	$(CXX) $(CXXFLAGS) -fPIE -pie -o $@ $(SRCS) $(CLI_SRCS) $(JPEG) -ldl -lz

clean:
	rm -rf $(LIBDIR) $(CLI) $(CLI).bin
