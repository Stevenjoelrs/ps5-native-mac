#!/bin/sh
# Installs everything difftest needs on a Debian/Ubuntu host (idempotent).
# The sandbox's system packages are not persistent, so re-run after a restart.
set -e
SUDO=""; [ "$(id -u)" = 0 ] || SUDO="sudo -n"
$SUDO apt-get update -q
$SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y -q gcc g++ make python3 qemu-user \
    binutils-x86-64-linux-gnu gcc-x86-64-linux-gnu libc6-dev-amd64-cross
if [ "$(uname -m)" = x86_64 ]; then
    # x86 host: arm64 side needs a cross compiler + qemu-aarch64
    $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y -q gcc-aarch64-linux-gnu libc6-dev-arm64-cross
fi
qemu-x86_64 --version | head -1
x86_64-linux-gnu-gcc --version | head -1
