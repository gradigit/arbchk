# The one supported build environment: GCC 16 in C++26 mode with reflection.
# Everything is pinned by digest or SHA-256 so every build, local or CI, uses
# the same tools. Bump a version by changing its ARG pair together.
FROM gcc:16.2.0@sha256:e2338072078aed0635b9e06de17d9fe2692adbd6d86515523e9f7cb635dc2e34

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ccache clang-format pkg-config patch git jq python3 unzip ca-certificates \
      libcurl4-openssl-dev libgmp-dev libssl-dev zlib1g-dev \
 && rm -rf /var/lib/apt/lists/*

ARG CMAKE_VERSION=4.5.2
ARG CMAKE_SHA256=0a00a79ae6bf9f829d9b88a9b1a770db7a5d6fc188cc18cdec698916ec9c257a
ADD --checksum=sha256:${CMAKE_SHA256} \
    https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-x86_64.tar.gz \
    /tmp/cmake.tgz

ARG NINJA_VERSION=1.13.2
ARG NINJA_SHA256=5749cbc4e668273514150a80e387a957f933c6ed3f5f11e03fb30955e2bbead6
ADD --checksum=sha256:${NINJA_SHA256} \
    https://github.com/ninja-build/ninja/releases/download/v${NINJA_VERSION}/ninja-linux.zip \
    /tmp/ninja.zip

# Debian's mold 2.37 cannot read GCC 16's "INPUT ( AS_NEEDED ( ... ) )" scripts.
ARG MOLD_VERSION=3.0.0
ARG MOLD_SHA256=6c90d4a474c7c0409dfb575be03a5345878ac14fdba18de8b40fa58c60121189
ADD --checksum=sha256:${MOLD_SHA256} \
    https://github.com/rui314/mold/releases/download/v${MOLD_VERSION}/mold-${MOLD_VERSION}-x86_64-linux.tar.gz \
    /tmp/mold.tgz

RUN tar -xzf /tmp/cmake.tgz -C /usr/local --strip-components=1 \
 && unzip -q /tmp/ninja.zip -d /usr/local/bin \
 && tar -xzf /tmp/mold.tgz -C /usr/local --strip-components=1 \
 && rm -f /tmp/cmake.tgz /tmp/ninja.zip /tmp/mold.tgz

# /usr/bin/cc is Debian's alternative; make the GCC 16 drivers the default.
ENV CC=/usr/local/bin/gcc CXX=/usr/local/bin/g++
# Builds run as the invoking user, not root; give it a writable home.
ENV HOME=/tmp/home CCACHE_DIR=/ccache
RUN mkdir -p /tmp/home /ccache && chmod 1777 /tmp/home /ccache
