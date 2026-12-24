---
applyTo: '**'
---
AnyHTTP is an experimental, low-level C++23 HTTP client and server library with a type-erasing
interface: one API for HTTP/1.1, HTTP/2 and HTTP/3 (QUIC), hence the *any* in the name -- plus
plain QUIC streams next to HTTP/3. None of the protocols are implemented from scratch; it wraps
Boost.HTTP (cppalliance/http: parser, serializer and header fields), nghttp2, and ngtcp2/nghttp3.

Everything is asynchronous and written with C++20 coroutines. Every operation is a coroutine
(`read_some`, `write`, `write_eof`, `submit`, `get_response`, `connect`, `get`) that yields a
tuple and reports errors instead of throwing.

The I/O runtime is [Corosio](https://github.com/cppalliance/corosio), on the coroutines of
[Capy](https://github.com/cppalliance/capy). It runs on Corosio's event loop, or on one of Asio's
through the header-only bridge in `include/anyhttp/ext/asio/`, whose `capy_spawn` also runs an
operation with any completion token of Asio's. Runtime code lives in `corosio/`, under both
`include/anyhttp/` and `src/`. Generic code reaches the runtime only through
`anyhttp/runtime.hpp`, `anyhttp/net.hpp` and `anyhttp/formatter.hpp`, and includes nothing else
from Boost.Asio but `<boost/asio/buffer.hpp>`. The public headers include nothing of Asio, but for
`ext/asio/`.

Each protocol has a directory of its own, again under both `include/anyhttp/` and `src/`: `h1/`
(Boost.HTTP), `h2/` (nghttp2), `quic/` (ngtcp2) and `h3/` (nghttp3, on top of `quic/`). Only files in
`h2/` include `<nghttp2/*>`, only `quic/` and `h3/` `<ngtcp2/*>`, only `h3/` `<nghttp3/*>`.
Generic code reaches a protocol through that protocol's `backend.hpp`. Keep these boundaries.

Conventions: clang-format is authoritative (3-space indent, 100 columns); types are `CamelCase`,
functions `snake_case`, members `foo_`. Commit subjects are prefixed `fix:`, `refactor:`, `docs:`,
`chore:`, `style:`, `test:`, or with the protocol (`h1:`, `h2:`, `h3:`).

Builds are out-of-source, one tree per configuration (`build/` Debug, `build-release/` Release,
`build-on-asio/` the tests on Asio's event loop, plus sanitizer trees); `scripts/configure.sh` sets
them up.
Run the tests from the repository root -- they load TLS material through relative paths -- and
prefer `gtest-parallel build/test/test_all`.

[docs/](../../docs/README.md) documents the API, the concurrency model and the reasoning behind it:
read it before changing anything about request/response semantics.
[CLAUDE.md](../../CLAUDE.md) covers working in the tree in detail -- the build trees and their
options, how to run and filter the tests, the sanitizer recipes, the source layout and the traps.

