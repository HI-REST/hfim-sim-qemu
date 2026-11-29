#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 HI-REST and the HFIM contributors
# SPDX-License-Identifier: MIT
# Native install: build QEMU from source with plugins into a prefix and the
# icount plugin against it. Requires QEMU's build dependencies (see the
# Dockerfile's first stage for the Debian package list).
#
# Usage: HFIM_SIM_QEMU=/opt/hfim-sim-qemu ./install.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
PREFIX="${HFIM_SIM_QEMU:-/opt/hfim-sim-qemu}"
VERSION=$(grep -E '^version:' "$ROOT/manifest.yaml" | awk '{print $2}')
SRC="${QEMU_SRC:-$ROOT/build/qemu}"
if [ ! -d "$SRC" ]; then
    git clone --depth 1 --branch "v$VERSION" https://gitlab.com/qemu-project/qemu.git "$SRC"
fi
cd "$SRC"
# Fixes this package carries on top of QEMU (see patches/README.md). A tree
# that already has one (a re-run on the same QEMU_SRC) is left as it is.
for p in "$ROOT"/patches/*.patch; do
    if git apply --reverse --check "$p" 2>/dev/null; then
        echo "already applied: $p"
    else
        git apply "$p"
        echo "applied: $p"
    fi
done
./configure --target-list=riscv64-softmmu,aarch64-softmmu,arm-softmmu \
    --enable-plugins --disable-docs --disable-gtk --disable-sdl --disable-opengl \
    --disable-virglrenderer --disable-vnc --disable-spice --disable-curses \
    --disable-xen --disable-kvm --prefix="$PREFIX"
ninja -C build -j"$(nproc)" && ninja -C build install
make -C "$ROOT/plugins" QEMU_BUILD_DIR="$PREFIX" QEMU_CFLAGS="-I$PREFIX/include" CC=gcc
mkdir -p "$PREFIX/lib" && cp "$ROOT/plugins/libicount_breakpoint.so" "$PREFIX/lib/"
cp "$ROOT/manifest.yaml" "$PREFIX/manifest.yaml"

REGISTRY="${HFIM_HOME:-$HOME/.hfim}/simulators/hfim-sim-qemu/$VERSION"
mkdir -p "$REGISTRY"
cp "$ROOT/manifest.yaml" "$REGISTRY/manifest.yaml"

echo "hfim-sim-qemu $VERSION installed under $PREFIX; export HFIM_SIM_QEMU=$PREFIX"
echo "registered at $REGISTRY"
