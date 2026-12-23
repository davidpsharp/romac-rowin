# Dockerfile
# Part of RoMac and RoWin, RISC OS on macOS and Windows: https://davidsharp.com/romac-rowin
# Copyright (c) 2026, David Sharp. BSD 2-Clause licence, see LICENSE.
#
# rol-clean: the build and test container for Runway (AArch64 Linux).
FROM debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake ninja-build gdb strace python3 file binutils \
      ca-certificates git less xxd \
      gcc-arm-linux-gnueabihf libc6-dev-armhf-cross && \
    rm -rf /var/lib/apt/lists/*
WORKDIR /work
