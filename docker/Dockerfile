# Build environment for Mercury Engine CI (Linux / Vulkan backend).
#
# Everything `mercury setup` would install on Ubuntu is baked in here so CI jobs
# do not spend time on apt-get/go install. Keep this in sync with
# installApt() in cli/internal/setup/setup.go.
#
# The image is built and pushed to the GitLab container registry by the
# `build-image-job` in .gitlab-ci.yml whenever something under docker/ changes.
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
ARG LLVM_VERSION=20
ARG GO_VERSION=1.27.1

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl wget gnupg \
        build-essential cmake ninja-build ccache git perl python3 pkg-config \
        libvulkan-dev vulkan-validationlayers vulkan-tools spirv-tools \
        libglfw3-dev \
        libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev \
        libwayland-dev libxkbcommon-dev wayland-protocols \
        libwxgtk3.2-dev libcurl4-openssl-dev \
    && rm -rf /var/lib/apt/lists/*

# clang-format (the format job pins the LLVM 20 release from apt.llvm.org).
RUN wget -qO- https://apt.llvm.org/llvm-snapshot.gpg.key \
        | gpg --dearmor -o /usr/share/keyrings/apt.llvm.org.gpg \
    && echo "deb [signed-by=/usr/share/keyrings/apt.llvm.org.gpg] https://apt.llvm.org/noble/ llvm-toolchain-noble-${LLVM_VERSION} main" \
        > /etc/apt/sources.list.d/llvm.list \
    && apt-get update \
    && apt-get install -y --no-install-recommends clang-format-${LLVM_VERSION} \
    && ln -sf /usr/bin/clang-format-${LLVM_VERSION} /usr/local/bin/clang-format \
    && rm -rf /var/lib/apt/lists/*

# clang + libc++: Filament (third_party/filament) refuses to configure with GCC on
# Linux and must be built with clang and libc++ (see its BUILDING.md). Everything
# else is built with the same toolchain so the C++ standard library matches.
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        clang-${LLVM_VERSION} lld-${LLVM_VERSION} libc++-${LLVM_VERSION}-dev libc++abi-${LLVM_VERSION}-dev \
    && ln -sf /usr/bin/clang-${LLVM_VERSION} /usr/local/bin/clang \
    && ln -sf /usr/bin/clang++-${LLVM_VERSION} /usr/local/bin/clang++ \
    && ln -sf /usr/bin/ld.lld-${LLVM_VERSION} /usr/local/bin/ld.lld \
    && rm -rf /var/lib/apt/lists/*
ENV CC=clang \
    CXX=clang++ \
    CXXFLAGS=-stdlib=libc++

# Software Vulkan driver (Mesa lavapipe). CI runners have no GPU, and tests such as
# FilamentSmokeTest render through Filament's Vulkan backend; without an ICD they abort
# with "Unable to create Vulkan instance. error=-9" (VK_ERROR_INCOMPATIBLE_DRIVER).
RUN apt-get update \
    && apt-get install -y --no-install-recommends mesa-vulkan-drivers \
    && rm -rf /var/lib/apt/lists/*

# Go toolchain (editor gRPC c-archive + mercury CLI).
ENV PATH=/usr/local/go/bin:$PATH
RUN arch="$(dpkg --print-architecture)" \
    && curl --proto '=https' --tlsv1.2 -fsSL "https://go.dev/dl/go${GO_VERSION}.linux-${arch}.tar.gz" \
        -o /tmp/go.tar.gz \
    && tar -C /usr/local -xzf /tmp/go.tar.gz \
    && rm -f /tmp/go.tar.gz \
    && ln -sf /usr/local/go/bin/go /usr/local/bin/go \
    && ln -sf /usr/local/go/bin/gofmt /usr/local/bin/gofmt \
    && go version

# LLVM coverage tools (llvm-profdata + llvm-cov) and profile runtime for CI code coverage.
RUN apt-get update \
    && apt-get install -y --no-install-recommends -o Dpkg::Options::="--force-unsafe-io" \
        llvm-${LLVM_VERSION} libclang-rt-${LLVM_VERSION}-dev \
    && ln -sf /usr/bin/llvm-profdata-${LLVM_VERSION} /usr/local/bin/llvm-profdata \
    && ln -sf /usr/bin/llvm-cov-${LLVM_VERSION} /usr/local/bin/llvm-cov \
    && rm -rf /var/lib/apt/lists/*
