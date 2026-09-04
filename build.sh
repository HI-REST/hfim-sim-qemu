#!/usr/bin/env bash
# Build the runtime image hfim-sim-qemu:<version>.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
VERSION=$(grep -E '^version:' "$ROOT/manifest.yaml" | awk '{print $2}')
docker build ${DOCKER_BUILD_ARGS:-} --build-arg QEMU_VERSION="$VERSION" -t "hfim-sim-qemu:$VERSION" -t hfim-sim-qemu:latest "$ROOT"
echo "built hfim-sim-qemu:$VERSION"
