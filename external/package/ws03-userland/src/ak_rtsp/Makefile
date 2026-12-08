CC      ?= arm-openipc-linux-musleabi-gcc -mcpu=arm926ej-s
CFLAGS  = -std=gnu99 -mfloat-abi=soft -O2 -Wall \
          -I. \
          -I../smolrtsp/include \
          -I../smolrtsp/build/_deps/slice99-src \
          -I../smolrtsp/build/_deps/datatype99-src \
          -I../smolrtsp/build/_deps/interface99-src \
          -I../smolrtsp/build/_deps/metalang99-src/include \
          -DSMOLRTSP_WITH_H264
# Keep build-host paths out of the binary (__FILE__ in assert() of the deps):
# absolute source paths are rewritten to short relative names.
CFLAGS += -ffile-prefix-map=$(CURDIR)=ak_rtsp \
          -ffile-prefix-map=$(abspath ../smolrtsp)=smolrtsp
# Stage 6d: link dynamically.  The old -static baked libc into a ~350 KB
# binary whose pages all had to be resident; the OpenIPC target already ships
# /lib/ld-musl-arm.so.1 (checked in upstream/src/firmware/output/target/lib),
# so the libc pages can be reclaimed under memory pressure and the binary on
# flash is smaller.  A RAM boot uses the same target tree, so nothing else
# changes.
LDFLAGS = -pthread

TARGET  = ak_rtsp
.DEFAULT_GOAL := $(TARGET)

FORCE:
.PHONY: FORCE all clean

# GCC libgcc provides __sync_* via kernel __kuser_cmpxchg on ARMv5 (arm_atomics.S was for zig cc only)
ASM_SRCS =
SRCS    = main.c \
          isp.c \
          vi.c \
          venc.c \
          audio.c \
          g711.c \
          jpeg_enc.c \
          rtsp.c \
          rtsp_auth.c \
          nal_split.c \
          ircut.c \
          ae.c \
          night_engine.c \
          night.c \
          control.c \
          version.c \
          $(wildcard ../smolrtsp/src/*.c) \
          $(wildcard ../smolrtsp/src/types/*.c) \
          $(wildcard ../smolrtsp/src/writer/*.c) \
          $(wildcard ../smolrtsp/src/transport/*.c) \
          ../smolrtsp/src/nal/h264.c
OBJS    = $(SRCS:.c=.o) $(ASM_SRCS:.S=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

%.o: %.S
	$(CC) $(CFLAGS) -c -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

version.o: version.c FORCE
	printf '#pragma once\n#define BUILD_NUMBER 2\n#define BUILD_TIMESTAMP "%s"\n#define GIT_HASH "%s"\n' "$$(date -u +%F\ %T)" "$${AK_VER_TAG:-ws03-v2}" > version_info.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f *.o ../smolrtsp/src/*.o ../smolrtsp/src/*/*.o $(TARGET) version_info.h
