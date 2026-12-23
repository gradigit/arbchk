# The one supported build environment: GCC 16 in C++26 mode with reflection.
# Everything is pinned by digest or SHA-256 so every build, local or CI, uses
# the same tools. Bump a version by changing its ARG pair together.
FROM gcc:16.2.0@sha256:e2338072078aed0635b9e06de17d9fe2692adbd6d86515523e9f7cb635dc2e34

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ccache clang-format pkg-config patch git jq python3 unzip ca-certificates \
      libssl-dev zlib1g-dev libnghttp2-dev \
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

# A static libcurl with only what the HTTP client uses: HTTPS over HTTP/1.1
# and HTTP/2 with gzip. Everything else is left out so the executable links
# it, OpenSSL, zlib and nghttp2 statically and needs only libc at run time.
# No certificate path is baked in: OpenSSL's defaults and SSL_CERT_FILE apply.
ARG CURL_VERSION=8.24.0
ARG CURL_TAG=curl-8_24_0
ARG CURL_SHA256=fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
ADD --checksum=sha256:${CURL_SHA256} \
    https://github.com/curl/curl/releases/download/${CURL_TAG}/curl-${CURL_VERSION}.tar.xz \
    /tmp/curl.tar.xz
RUN mkdir /tmp/curl && tar -xJf /tmp/curl.tar.xz -C /tmp/curl --strip-components=1 \
 && cd /tmp/curl \
 && ./configure --prefix=/opt/arbchk --disable-shared --enable-static --with-pic \
      --with-openssl --with-zlib --with-nghttp2 \
      --without-ca-bundle --without-ca-path --with-ca-fallback \
      --without-brotli --without-zstd --without-libpsl --without-libidn2 --without-librtmp \
      --without-libssh2 --without-nghttp3 --without-ngtcp2 --without-libgsasl \
      --disable-ldap --disable-ldaps --disable-rtsp --disable-dict --disable-telnet --disable-tftp \
      --disable-pop3 --disable-imap --disable-smb --disable-smtp --disable-gopher --disable-mqtt \
      --disable-ftp --disable-file --disable-ipfs --disable-websockets \
      --disable-ntlm --disable-kerberos-auth --disable-negotiate-auth --disable-aws \
      --disable-manual --disable-docs --disable-libcurl-option \
      CFLAGS="-O2 -g0" \
 && make -j"$(nproc)" -C lib install && make -C include install && make install-pkgconfigDATA \
 && cd / && rm -rf /tmp/curl /tmp/curl.tar.xz
ENV PKG_CONFIG_PATH=/opt/arbchk/lib/pkgconfig CMAKE_PREFIX_PATH=/opt/arbchk
# Builds run as the invoking user, not root; give it a writable home.
ENV HOME=/tmp/home CCACHE_DIR=/ccache
RUN mkdir -p /tmp/home /ccache && chmod 1777 /tmp/home /ccache

# liburing, built as a static archive beside the other bundled libraries: the
# daemon's event loop is written against io_uring.
ARG LIBURING_VERSION=2.15
ARG LIBURING_SHA256=8d052f2622dcb3678cbaee5ff582a87572672a6c0a56533cdda5b65cb636120a
ADD --checksum=sha256:${LIBURING_SHA256} \
    https://github.com/axboe/liburing/archive/refs/tags/liburing-${LIBURING_VERSION}.tar.gz \
    /tmp/liburing.tar.gz
RUN mkdir /tmp/liburing && tar -xzf /tmp/liburing.tar.gz -C /tmp/liburing --strip-components=1 \
 && cd /tmp/liburing \
 && ./configure --prefix=/opt/arbchk \
 && make -j"$(nproc)" -C src ENABLE_SHARED=0 CFLAGS="-O2 -g0 -fPIC" install \
 && cd / && rm -rf /tmp/liburing /tmp/liburing.tar.gz
