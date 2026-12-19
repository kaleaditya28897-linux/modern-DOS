#!/bin/sh
# Shared helpers: build the container image on demand and run a command in it.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${MD_IMAGE:-localhost/moderndos-build:latest}
ENGINE=${MD_ENGINE:-podman}

md_image() {
  if ! $ENGINE image exists "$IMAGE" 2>/dev/null; then
    $ENGINE build -t "$IMAGE" -f "$ROOT/build/Containerfile" "$ROOT/build"
  fi
}

# MD_KVM=1: QEMU runs the machines on the host's processor (tests/kvm). The
# container gets /dev/kvm and the user's groups (podman with crun).
md_run() {
  md_image
  if [ -n "${MD_KVM:-}" ]; then
    $ENGINE --runtime crun run --rm --userns=keep-id --device /dev/kvm --group-add keep-groups \
      -e ACCEL= -v "$ROOT":/src:Z -w /src "$IMAGE" sh -c 'PATH=/src/tests/kvm:$PATH; export PATH; exec "$@"' kvm "$@"
  else
    $ENGINE run --rm --userns=keep-id -v "$ROOT":/src:Z -w /src "$IMAGE" "$@"
  fi
}
