#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 HI-REST and the HFIM contributors
# SPDX-License-Identifier: MIT
# Build the runtime image hfim-sim-qemu:<version> and register the package
# so hfim-core can find it. A build with no registration is only half the
# job: hfim doctor and resolve_simulator() read ~/.hfim/simulators/, never
# the image tag, so without this step doctor keeps reporting "not
# installed" no matter how many times the image gets built.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
VERSION=$(grep -E '^version:' "$ROOT/manifest.yaml" | awk '{print $2}')
docker build ${DOCKER_BUILD_ARGS:-} --build-arg QEMU_VERSION="$VERSION" -t "hfim-sim-qemu:$VERSION" -t hfim-sim-qemu:latest "$ROOT"
echo "built hfim-sim-qemu:$VERSION"

REGISTRY="${HFIM_HOME:-$HOME/.hfim}/simulators/hfim-sim-qemu/$VERSION"
mkdir -p "$REGISTRY"
cp "$ROOT/manifest.yaml" "$REGISTRY/manifest.yaml"
echo "registered hfim-sim-qemu@$VERSION at $REGISTRY"
