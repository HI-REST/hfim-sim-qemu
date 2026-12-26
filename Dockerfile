# SPDX-FileCopyrightText: 2026 HI-REST and the HFIM contributors
# SPDX-License-Identifier: MIT

# hfim-sim-qemu runtime image: QEMU 9.2 (riscv64, aarch64, arm softmmu) with
# plugins enabled, the FIM icount breakpoint plugin, gdb-multiarch and the
# bare-metal cross toolchains the qemu-bare SDK target needs.

# ---- Stage 1: QEMU from source (9.x for the plugin scoreboard API) --------
FROM debian:bookworm-slim AS qemu-builder
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential ninja-build meson pkg-config python3 python3-venv \
        libglib2.0-dev libpixman-1-dev libslirp-dev zlib1g-dev \
        git ca-certificates \
    && rm -rf /var/lib/apt/lists/*
ARG QEMU_VERSION=9.2.4
RUN git clone --depth 1 --branch v${QEMU_VERSION} \
        https://gitlab.com/qemu-project/qemu.git /tmp/qemu
WORKDIR /tmp/qemu
# Fixes this package carries on top of QEMU (see patches/README.md).
COPY patches/ /tmp/patches/
RUN for p in /tmp/patches/*.patch; do echo "applying $p"; git apply "$p"; done
RUN ./configure \
        --target-list=riscv64-softmmu,aarch64-softmmu,arm-softmmu \
        --enable-plugins --disable-docs \
        --disable-gtk --disable-sdl --disable-opengl --disable-virglrenderer \
        --disable-vnc --disable-spice --disable-curses \
        --disable-xen --disable-kvm \
        --prefix=/opt/qemu \
    && ninja -C build -j"$(nproc)" \
    && ninja -C build install

# ---- Stage 2: the icount plugin against that QEMU -------------------------
FROM qemu-builder AS plugin-builder
COPY plugins/ /tmp/plugins/
WORKDIR /tmp/plugins
RUN HEADER_DIR=$( \
        if [ -f /tmp/qemu/build/qemu-bundle/usr/local/include/qemu-plugin.h ]; then \
            echo /tmp/qemu/build; \
        elif [ -f /opt/qemu/include/qemu-plugin.h ]; then \
            echo /opt/qemu; \
        else \
            find /tmp/qemu/build -name qemu-plugin.h -printf '%h\n' -quit 2>/dev/null | head -1; \
        fi \
    ) && echo "Using QEMU headers from: $HEADER_DIR" \
    && make \
        QEMU_BUILD_DIR="$HEADER_DIR" \
        QEMU_CFLAGS="-I$HEADER_DIR/qemu-bundle/usr/local/include -I$HEADER_DIR/include -I/opt/qemu/include" \
        CC=gcc \
    && mkdir -p /opt/qemu/lib && cp libicount_breakpoint.so /opt/qemu/lib/

# ---- Stage 3: runtime -----------------------------------------------------
FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
        libglib2.0-0 libpixman-1-0 libslirp0 zlib1g \
        gdb-multiarch \
        gcc-riscv64-unknown-elf gcc-aarch64-linux-gnu \
        binutils-riscv64-unknown-elf binutils-aarch64-linux-gnu \
        make cmake python3 \
    && test -x /usr/bin/riscv64-unknown-elf-objdump \
    && test -x /usr/bin/aarch64-linux-gnu-objdump \
    && rm -rf /var/lib/apt/lists/*
COPY --from=plugin-builder /opt/qemu /opt/qemu
COPY manifest.yaml /opt/qemu/manifest.yaml
ENV PATH="/opt/qemu/bin:${PATH}"
LABEL org.hfim.simulator=hfim-sim-qemu
