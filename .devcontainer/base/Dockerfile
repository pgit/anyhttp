#
# https://github.com/microsoft/vscode-dev-containers/tree/main/containers/debian
# https://github.com/pgit/cpp-devcontainer
#
FROM docker.io/psedoc/cpp-devcontainer:0.32

#
# GDB libc++ pretty printer (works for string, but not for map with llvm-18)
#
ARG USERNAME=vscode
RUN cd /home/${USERNAME} && \
    git clone https://github.com/koutheir/libcxx-pretty-printers.git && \
    chown -R $USERNAME libcxx-pretty-printers && \
    echo >>.gdbinit "python\nimport sys\nsys.path.insert(0, '/home/${USERNAME}/libcxx-pretty-printers/src')\nfrom libcxx.v1.printers import register_libcxx_printers\nregister_libcxx_printers(None)\nend" && \
    chown $USERNAME .gdbinit

#
# ASIO Debugger Extensions
#
# https://github.com/chriskohlhoff/asio-debugger-extensions.git
#
ARG USERNAME=vscode
RUN cd /home/${USERNAME} && \
    git clone https://github.com/chriskohlhoff/asio-debugger-extensions.git && \
    chown -R $USERNAME asio-debugger-extensions && \
    echo >>.gdbinit "source /home/${USERNAME}/asio-debugger-extensions/gdb/awaitable_backtrace.py" && \
    echo >>.gdbinit "source /home/${USERNAME}/asio-debugger-extensions/gdb/pretty_printer.py" && \
    chown $USERNAME .gdbinit


#
# install some more libs and tools, remove *-dev packages that might interfere with custom builds
#
RUN apt-get update && export DEBIAN_FRONTEND=noninteractive && \
    apt-get -y install libev-dev golang-cfssl && \
    apt-get -y remove libnghttp3-dev libnghttp2-dev && \
    apt-get -y autoremove && \
    apt-get clean && \
    rm -rf /var/lib/apt/lists/*

#
# spdlog
#
# https://github.com/gabime/spdlog
#
# RUN cd opt && \
#     git clone https://github.com/gabime/spdlog.git && \
#     cd spdlog && mkdir build && cd build && \
#     cmake .. && make -j$(nproc) && make install && \
#     cd ../.. && rm -rf spdlog

# --------------------------------------------------------------------------------------------------

#
# TODO: consider rpath
#
# RUN echo "/usr/local/lib" > /etc/ld.so.conf.d/local.conf && ldconfig
# ENV LD_LIBRARY_PATH=/usr/local/lib

#
# boringssl / nghttp3 / ngtcp2 (using boringssl) / urlparse
#
# NOTE: don't install BoringSSL to /usr/local, we don't want it to interfere with OpenSSL
# NOTE: actually, we are using aws-lc instead of boringssl, but to ngtcp2, this is the same
#
# With debian trixie, we now have OpenSSL 3 with QUIC support. Whether or not that is any good,
# seems to be up for debate: https://www.haproxy.com/blog/state-of-ssl-stacks
#
ARG AWS_LC_VERSION=v5.12.0
RUN git clone --depth 1 -b ${AWS_LC_VERSION} https://github.com/aws/aws-lc && \
    cd aws-lc && \
    cmake -B build \
      -DCMAKE_BUILD_TYPE=Release \
      -DDISABLE_GO=ON \
      -DBUILD_TESTING=OFF \
      -DBUILD_TOOL=OFF \
      --install-prefix=/opt/boringssl && \
    make -j$(nproc) -C build && \
    cmake --install build && \
    cd .. && \
    rm -rf aws-lc

ARG NGHTTP3_VERSION=v1.19.0
RUN git clone --recursive --depth 1 --branch ${NGHTTP3_VERSION} https://github.com/ngtcp2/nghttp3 && \
    cd nghttp3 && \
    autoreconf -i && \
    ./configure --prefix=/usr/local --enable-lib-only && \
    make -j$(nproc) check && make install && \
    cd .. && rm -rf nghttp3

#
# nghtcp2 is built with both 'boringssl' (actually, aws-lc) and 'ossl' support
#
# The example client/server are built as well. There is no --enable-examples switch: they are
# enabled implicitly by configure as long as we don't pass --enable-lib-only and nghttp3, libev
# and a C++23 compiler are present -- see the 'Examples:' line in the configure summary.
#
# They are noinst_PROGRAMS, so 'make install' ignores them and we have to install them by hand.
# 'osslclient'/'osslserver' are the OpenSSL variants, replacing the copy of the example sources
# that used to live in src/ngtcp2/ as 'ngtcp-client'/'ngtcp-server'.
#
# CXX is clang with libc++: since v1.26.0, the examples' unit tests print ranges with std::format,
# which libstdc++ supports only from GCC 15 on, and trixie has GCC 14. The libraries are C; only
# the examples and their tests are C++, so this changes nothing but which libc++ they link.
# munitxx.h uses std::ranges::equal_to & co. without including <functional>, which libstdc++
# brings along with <format> and libc++ does not, so we add the include.
#
# The OpenSSL backend is '--with-openssl' (there is no '--with-ossl'). It is on by default when
# OpenSSL is found; requesting it makes configure fail instead of silently leaving it out.
#
ARG NGTCP2_VERSION=v1.26.0
RUN git clone --recursive --depth 1 --branch ${NGTCP2_VERSION} https://github.com/ngtcp2/ngtcp2 && \
    cd ngtcp2 && \
    sed -i 's/^#include <span>$/&\n#include <functional>/' tests/munit/munitxx.h && \
    autoreconf -i && \
    ./configure --prefix=/usr/local \
       BORINGSSL_CFLAGS="-I/opt/boringssl/include" \
       BORINGSSL_LIBS="-L/opt/boringssl/lib -lssl -lcrypto" \
       --with-boringssl --with-openssl \
       CXX="clang++ -stdlib=libc++" && \
    make -j$(nproc) check && make install && \
    make -j$(nproc) -C examples osslclient osslserver && \
    install -m 755 -t /usr/local/bin examples/osslclient examples/osslserver && \
    cd third-party/urlparse && \
    autoreconf -i && \
    ./configure --prefix=/usr/local && \
    make -j$(nproc) && make install && \
    cd ../.. && \
    cd .. && rm -rf ngtcp2 && \
    ldconfig
  
# ==================================================================================================

ARG LIBBPF_VERSION=v1.8.0
RUN git clone --depth 1 -b ${LIBBPF_VERSION} https://github.com/libbpf/libbpf && \
    cd libbpf && \
    PREFIX=/usr/local LIBDIR=/usr/local/lib make -j$(nproc) -C src install && \
    cd .. && rm -rf libbpf

#
# nghttp2 with HTTP/3 support (based on OpenSSL)
#
# --enable-debug (very noisy)
#
# CC=clang: the eBPF program for --with-libbpf is compiled with '$(CC) -target bpf', which GCC
# does not understand.
#
ARG NGHTTP2_VERSION=v1.71.0
RUN git clone --recursive --depth 1 --branch ${NGHTTP2_VERSION} https://github.com/nghttp2/nghttp2.git && \
    cd nghttp2 && \
    autoreconf -i && \
    ./configure --prefix=/usr/local --enable-http3 --with-libbpf CC=clang && \
    make -j$(nproc) && make install && \
    cd .. && rm -rf nghttp2 && \
    ldconfig

#    ./configure --prefix=/usr/local --with-mruby --enable-http3 --with-libbpf \
#        LIBNGTCP2_CRYPTO_BORINGSSL_CFLAGS="-I/opt/boringssl/include" \
#        LIBNGTCP2_CRYPTO_BORINGSSL_LIBS="-L/opt/boringssl/lib -lssl -lcrypto" && \

#
# nghttp2 v2, the rewrite, installed next to v1
#
# It is a separate package all the way down -- <nghttp2v2/nghttp2.h>, libnghttp2v2.so,
# libnghttp2v2.pc -- so it coexists with v1 in /usr/local. The C symbols are still named
# nghttp2_*, though, and nine of them collide with v1 (nghttp2_strerror, nghttp2_http2_strerror,
# nghttp2_check_header_name/_value, nghttp2_check_authority and the four nghttp2_rcbuf_*), so the
# two cannot be linked into one binary: which one a build uses is a compile-time decision.
#
# 'make -C lib install', not 'make install': the latter also installs doc/'s nghttp.1, nghttpd.1,
# nghttpx.1 and h2load.1, overwriting v1's man pages. lib/ has the headers, the libraries and the
# .pc file. Of the programs, only nghttpd, as nghttpd-v2 next to v1's nghttpd: scripts/bench.sh -2
# runs it as the reference for the HTTP/2 rows over v2, as it does v1's for the others. No HTTP/3,
# which nghttpd does not serve. 'make -C tests check', not 'make check': with the applications
# enabled, the latter also builds nghttpx's unit tests, which GCC 14 cannot compile (they
# std::format a std::vector); tests/ is the library's suite, all that 'make check' ran before.
#
# Of the submodules, lib/sfparse is part of the library and tests/munit is what 'make check'
# needs; urlparse and neverbleed belong to the applications, mruby to nghttpx only.
#
ARG NGHTTP2_V2_VERSION=v0.2.0
RUN git clone --depth 1 --branch ${NGHTTP2_V2_VERSION} https://github.com/nghttp2/nghttp2-v2.git && \
    cd nghttp2-v2 && \
    git submodule update --init --recursive lib/sfparse tests/munit third-party/urlparse \
        third-party/neverbleed && \
    autoreconf -i && \
    ./configure --prefix=/usr/local --enable-app --program-suffix=-v2 CC=clang && \
    make -j$(nproc) -C lib && make -j$(nproc) -C tests check && make -C lib install && \
    make -j$(nproc) -C third-party && make -j$(nproc) -C src nghttpd && \
    make -C src install-binPROGRAMS bin_PROGRAMS=nghttpd && \
    cd .. && rm -rf nghttp2-v2 && \
    ldconfig

# ==================================================================================================

#
# https://curl.se/docs/http3.html
#

RUN cd opt && \
    git clone --depth 1 https://github.com/curl/curl.git && \
    cd curl && autoreconf -fi && \
    ./configure --with-openssl --without-libpsl --with-nghttp2 \
                --with-ngtcp2 --with-nghttp3 --enable-ssls-export \
                --prefix /usr/local && \
    make -j$(nproc) && make install && \
    cd .. && rm -rf curl && \
    ldconfig
RUN apt-get -y remove curl

# ==================================================================================================

# docker build -t psedoc/anyhttp:testing .
