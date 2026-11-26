# Native host build; guest IPKs use onekvm-distro's layered Make entry.
ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
BUILD_DIR ?= $(ROOT)/.cache/host
PKG_CONFIG ?= pkg-config
FFMPEG_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags libavcodec libavutil)
FFMPEG_LIBS ?= $(shell $(PKG_CONFIG) --libs libavcodec libavutil)
LZ4_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags liblz4)
LZ4_LIBS ?= $(shell $(PKG_CONFIG) --libs liblz4)
CFLAGS ?= -O2 -g

.PHONY: all clean
all: $(BUILD_DIR)/onekvm-sim-vaapi-encoder

$(BUILD_DIR)/onekvm-sim-vaapi-encoder: $(ROOT)/src/host/vaapi-server.c $(ROOT)/src/common/encoder_wire.h
	mkdir -p $(BUILD_DIR)
	$(CC) -D_GNU_SOURCE -std=c11 -Wall -Wextra $(CFLAGS) $(FFMPEG_CFLAGS) $(LZ4_CFLAGS) \
		-I$(ROOT)/src/common $< -pthread $(FFMPEG_LIBS) $(LZ4_LIBS) -o $@

clean:
	rm -f $(BUILD_DIR)/onekvm-sim-vaapi-encoder
