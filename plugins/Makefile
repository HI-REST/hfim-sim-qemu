# SPDX-FileCopyrightText: 2026 HI-REST and the HFIM contributors
# SPDX-License-Identifier: MIT

# Makefile for QEMU icount_breakpoint plugin
#
# This plugin must be built on the remote machine where QEMU is installed.
# Build with: make -C fim/plugins/
#
# Requirements:
#   - QEMU development headers (qemu-plugin.h)
#   - GLib development headers
#   - pkg-config

# Plugin name
PLUGIN_NAME = icount_breakpoint
PLUGIN_SO = lib$(PLUGIN_NAME).so

# Source files
SRCS = $(PLUGIN_NAME).c
OBJS = $(SRCS:.c=.o)

# Compiler and flags
CC = gcc
CFLAGS = -Wall -Wextra -O2 -fPIC
LDFLAGS = -shared

# Detect QEMU plugin path (QEMU 5.0+)
# If QEMU is installed in a custom location, set QEMU_PLUGIN_DIR environment variable
QEMU_PLUGIN_DIR ?= $(shell pkg-config --variable=plugindir qemu-system-riscv64 2>/dev/null || echo /usr/lib/qemu)

# QEMU plugin header path
# Set QEMU_BUILD_DIR to your QEMU build directory if not using system-installed QEMU
QEMU_BUILD_DIR ?= $(HOME)/xuantie/qemu/build
QEMU_CFLAGS = -I$(QEMU_BUILD_DIR)/qemu-bundle/usr/local/include

# GLib flags (required by QEMU plugin API)
GLIB_CFLAGS = $(shell pkg-config --cflags glib-2.0 2>/dev/null || echo -I/usr/include/glib-2.0 -I/usr/lib/x86_64-linux-gnu/glib-2.0/include)
GLIB_LIBS = $(shell pkg-config --libs glib-2.0 2>/dev/null || echo -lglib-2.0)

# Combine all flags
ALL_CFLAGS = $(CFLAGS) $(QEMU_CFLAGS) $(GLIB_CFLAGS)
ALL_LDFLAGS = $(LDFLAGS) $(GLIB_LIBS)

# Build targets
.PHONY: all clean install help test

all: $(PLUGIN_SO)

$(PLUGIN_SO): $(OBJS)
	@echo "  LD      $@"
	@$(CC) $(ALL_LDFLAGS) -o $@ $^
	@echo "Successfully built $@"

%.o: %.c
	@echo "  CC      $@"
	@$(CC) $(ALL_CFLAGS) -c -o $@ $<

# Unit tests of the plugin source (the stop witness), linked against stubs
# of QEMU's plugin API that the tests never reach.
test: tests/test_witness.c $(SRCS)
	@$(CC) $(ALL_CFLAGS) -Wno-unused-function -o tests/test_witness \
		tests/test_witness.c $(GLIB_LIBS)
	@./tests/test_witness

clean:
	@echo "Cleaning plugin build artifacts..."
	@rm -f $(OBJS) $(PLUGIN_SO) tests/test_witness
	@echo "Clean complete."

install: $(PLUGIN_SO)
	@echo "Installing plugin to $(QEMU_PLUGIN_DIR)/"
	@mkdir -p $(QEMU_PLUGIN_DIR)
	@cp $(PLUGIN_SO) $(QEMU_PLUGIN_DIR)/
	@echo "Install complete."

help:
	@echo "QEMU icount_breakpoint plugin build system"
	@echo ""
	@echo "Targets:"
	@echo "  all      - Build the plugin (default)"
	@echo "  clean    - Remove build artifacts"
	@echo "  install  - Install plugin to QEMU plugin directory"
	@echo "  test     - Build and run the plugin's unit tests"
	@echo "  help     - Show this help message"
	@echo ""
	@echo "Usage:"
	@echo "  make -C fim/plugins/              # Build plugin"
	@echo "  make -C fim/plugins/ clean        # Clean build"
	@echo "  make -C fim/plugins/ install      # Install to system"
	@echo ""
	@echo "Environment variables:"
	@echo "  QEMU_PLUGIN_DIR  - Override QEMU plugin install directory"
	@echo "  CC               - Override C compiler (default: gcc)"
	@echo ""
	@echo "Testing the plugin:"
	@echo "  qemu-system-riscv64 -plugin ./$(PLUGIN_SO),output=/tmp/icount.json,fim_init_addr=0x80000608 \\"
	@echo "    -M virt -cpu c906fdv -m 256M -nographic -kernel build/benchmark.elf"
	@echo ""
	@echo "  Then verify: cat /tmp/icount.json"
