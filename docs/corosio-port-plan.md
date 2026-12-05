# Porting anyhttp to capy/corosio, next to ASIO

The goal: one source tree that builds either as today, on Boost.Asio with completion tokens, or on
capy/corosio with a coroutine-only API. The choice is made at configure time. See
[capy-corosio-lessons.md](capy-corosio-lessons.md) for the recipes this builds on; this document
is about what is specific to keeping **both**.

---------------------------------------------------------------------------------------------------

## 0. Evidence so far (spike, 2026-09-30)

A standalone spike (capy `a372a6b`, corosio `6a3eed4`, both `develop`) established:

- capy and corosio build with this tree's toolchain: clang 23, libc++ and the Boost 1.92 in
  `/opt/libc++`. liburing 2.9 is present, so corosio enables its io_uring backend.
- Boost.Asio's buffer headers, Beast's sans-I/O `http::parser`/`http::serializer` and corosio's
  sockets coexist in one TU. An HTTP/1.1 request/response over `corosio::tcp_socket`, with Beast
  driven by `put()`/`next()`/`consume()`, works. This is the missing evidence for lessons §9.2,
  "HTTP/1.1 (Beast)".
- **corosio's `openssl_stream` does not compile against AWS-LC.** `src/openssl/src/detail/engine.cpp`
  uses `BIO_nwrite0`/`BIO_nwrite`, which BoringSSL and AWS-LC removed. It builds and links against
  the system OpenSSL 3.5.7.

---------------------------------------------------------------------------------------------------

## 1. Shape of the dual build

- **One switch per build tree**: `-DANYHTTP_API=ASIO|COROSIO` (default ASIO) defines
  `ANYHTTP_ASIO=1|0` and `ANYHTTP_COROSIO=0|1`. A binary is one or the other, never both. The COROSIO tree is `build-corosio/`.
- **COROSIO means corosio all the way down**: its reactor, sockets, timers and TLS; `capy::task`;
  results as `results` tuples. Boost.Asio *headers* stay, because Beast needs asio's buffer
  and error types (capy's `buffers/asio.hpp` bridges the buffers). No `io_context`, socket,
  handler or `awaitable` of ASIO's is used. (Since step 9, only inside the library: the public
  headers include none of Asio's.)
- **COROSIO requires `TLS_LIBRARY=OpenSSL`** (see §0). The "one TLS library per process" rule holds:
  corosio's `openssl_stream` and `ngtcp2_crypto_ossl` both use OpenSSL 3.5. This constraint goes
  away only if corosio's engine stops using the BIO pair's zero-copy API (a candidate upstream PR).
- **Single source for the protocol code.** The `#if`s are confined to three places, the way the
  TLS `#if`s are confined today:
  1. an internal runtime layer (§3),
  2. the public API front-ends (`reader.hpp`, `writer.hpp`, `session.hpp`, `client.hpp`,
     `server.hpp`),
  3. the test fixtures.

  The `h1_`/`h2_`/`h3_` backends compile unchanged in both modes. A second implementation of
  each backend would double the maintenance of the part with the most protocol knowledge in it.
- **Pin capy and corosio to commit SHAs** in FetchContent, never `develop` (lessons §2 and §6: the
  sibling project's history stopped building because of drift).

---------------------------------------------------------------------------------------------------

## 2. Where the mapping is hard

Ranked by how much each one threatens the approach, the most threatening first.

| # | Area | ASIO today | capy/corosio | Approach |
|---|---|---|---|---|
| 1 | **Parked operations and their cancellation** | Backends park an `any_completion_handler<Sig>` (read, write, get_response) and complete it from engine callbacks. Cancellation is per operation, through its cancellation slot (terminal/partial/total), and is what `cancel_after` drives. | A parked `coroutine_handle` plus the `await_context` from `await_suspend`. Cancellation comes from the *chain's* `std::stop_token`, which a `std::stop_callback` observes and which may fire on any thread. There is no per-operation slot: per-operation cancellation means `when_any` or `corosio::timeout` around the one operation. | A `Completion<Sig>` type: `any_completion_handler` in ASIO, a continuation + env + result slot + `stop_callback` in COROSIO. It offers `complete(...)`, `complete_immediately(...)` and `on_cancel(fn)`. The backends' `Reader::Impl`/`Writer::Impl` virtuals take it in place of today's handler aliases. Stop maps to *terminal* cancellation, which is what the README's `async_write_eof()` rules are written for. |
| 2 | **Completion resumes inline vs. posted** | `swap_and_invoke()` resumes the waiting coroutine inline, from inside nghttp2/nghttp3 callbacks. The recursion guards (`inside_call_read_handler_`) exist because of that. | Lessons §3.2: never resume application code inside an engine callback; `async_event::set()` posts. | In COROSIO, `Completion` posts to `env->executor`. The guards stay; they just never trigger there. Note that ASIO's `co_spawn` *also* starts inline (it `dispatch`es), so "spawn starts inline" (lessons §4.4) is not a new hazard. |
| 3 | **Error vocabulary** | `boost::system::error_code`. The README contract is `asio::error::eof`, `http::error::partial_message`, `asio::error::would_block`/`connection_aborted`, `errc::broken_pipe`. | `std::error_code`; `capy::error::eof`, `capy::error::stream_truncated`, compared through `capy::cond::*`. | An `anyhttp::error_code` alias plus named constants per mode (`errors::eof`, `errors::truncated`, ...). Beast's own codes (`header_limit`, parser errors) cross over through Boost.System's `std::error_code` interop. Needs a test that compares through the conversion. The README gets a per-mode table. |
| 4 | **HTTP/1.1** | `h1/session.cpp` (1.4k lines) uses `http::async_read`/`async_write`, which need an ASIO AsyncStream. | No AsyncStream exists. | Move **both** modes onto Beast's parser/serializer, driven by read/write loops on the runtime layer (spike-proven, §0). This is the one step that changes ASIO behavior-bearing code substantially, so it comes before any capy work, with the full suite green. |
| 5 | **TLS over TCP, detection** | `asio::ssl::stream`. `detect_ssl`/`detect_h2` sniff into a `flat_buffer`, which is handed to the SSL handshake or the session. | `openssl_stream` + `tls_context` (`set_alpn`, `alpn_protocol()`). Its handshake takes no pre-read bytes, and it does not build against AWS-LC. | Detection becomes a portable prefix sniff. In COROSIO, a `PrefixedStream<S>` replays the sniffed bytes beneath `openssl_stream` (lessons §9.2). Sessions already accept a pre-read `Buffer`. Spike the TLS-over-prefix stack first. |
| 6 | **Timers** | `steady_timer`, re-armed for ngtcp2's expiry and elsewhere. | Public API: `corosio::delay` and `corosio::timeout`. A re-armable `timer` exists, but only as `corosio::detail::timer`. | The runtime layer offers a `Timer` with `expires_at`, `wait` and `cancel`. Build the COROSIO one on `detail::timer`, with a regression test, or restructure the h3 expiry loop the way lessons §3.1 does (`timeout(event.wait(), deadline)`). Decide at the h3 step. |
| 7 | **Threads and strands** | `use_strand`, a per-connection strand, `server_main --threads`. Tests are single-threaded (`MULTITHREADED` is off). | `capy::strand` exists and corosio's `io_context` is thread-safe by default. But `async_event` is single-threaded by design, and nothing in the sibling project ran multi-threaded. | COROSIO started single-threaded. *Since 2026-10-03 it runs threaded too, see step 8:* `new_strand()` makes a `capy::strand`, and corosio resumes a coroutine after I/O through the coroutine's own executor, so a connection launched on its strand stays there. |
| 8 | **Composite operations** | `awaitable_operators` `&&`/`\|\|` (send_loop && recv_loop, and 33 uses in tests). `&&` cancels its sibling only on an exception. | `when_all`/`when_any`. `when_all` also requests stop on the first `results` *error*, and `corosio::timeout` loses the progress of a composite operation. | `when_both`/`when_either` helpers in the runtime layer. The loops return `task<void>`, so `when_all`'s error-stop never applies to them. |
| 9 | **Executors and lifetimes** | `any_io_executor` copies, kept even by detached readers and writers so they can still complete. `bind_executor` makes `cancel_after` find one. | `executor_ref` is non-owning; `capy::any_executor` owns. Destroying an `io_context` with a frame still suspended on it double-frees (lessons §4.2). | Store `any_executor`. COROSIO fixtures drain the context before destroying it; nothing may rely on "destroy the context and let it clean up". *Capy and corosio have unwound suspended coroutines at teardown since `8e1244f` and `232c79f`; the drain stays because of anyhttp's own cycles, see step 6.* |
| 10 | **Public types that leak ASIO** | `local_endpoint()` returns `asio::ip::tcp::endpoint`. Buffers are `asio::mutable_buffer`. `executor_type`. The `RequestHandler` returns `awaitable<void>`. | `corosio::endpoint`, capy buffer sequences, `task<void>`. | Per-mode aliases in `common.hpp`. `Fields` (Beast) and `boost::url` stay the same in both. |
| 11 | **Tests** | 5.5k lines written in ASIO idioms: 63 `as_tuple`, 20 `cancel_after`, 19 `co_spawn`, 33 awaitable operators. The `External` fixture drives Boost.Process on ASIO. | Different spelling everywhere. Boost.Process needs its own ASIO context and thread (lessons §4.5). | Decided in §5, done in step 6. |

Not problems, checked:

- The engines themselves: nghttp2, ngtcp2 and nghttp3 are sans-I/O.
- The UDP path: corosio's `udp_socket::wait(wait_type::read)` plus `native_handle()` is exactly
  how h3 already does GSO/GRO by hand. corosio's reactor is edge-triggered, but `wait()` polls
  first, so a receive pass that leaves datagrams queued is woken up again.
- Resolving: `corosio::resolver`.
- Logging, formatters, `alt_svc`, the file handler.
- The h2/h3 include boundary, which carries over unchanged. Add one rule next to it: only the
  runtime layer includes ASIO or corosio I/O headers.

---------------------------------------------------------------------------------------------------

## 3. The runtime layer (sketch)

`include/anyhttp/detail/runtime.hpp`, plus one implementation header per mode:

```cpp
namespace anyhttp::rt {
template <typename T = void> using Task = /* asio::awaitable<T> | capy::task<T> */;
using Executor   = /* asio::any_io_executor | capy::any_executor */;
using error_code = /* boost::system::error_code | std::error_code */;
namespace errors { /* eof, truncated, would_block, connection_aborted, broken_pipe, ... */ }

template <typename Sig> class Completion;   // §2 #1: complete / complete_immediately / on_cancel
void spawn(Executor, Task<void>);           // detached; logs what escapes

// I/O as awaitables yielding tuples in both modes: auto [ec, n] = co_await rt::read_some(s, b);
auto read_some(auto& stream, asio::mutable_buffer);
auto write(auto& stream, auto const& buffers);
auto wait_readable(auto& udp_socket);
class Timer;                                // §2 #6
Task<void> when_both(Task<void>, Task<void>);
}
```

In ASIO mode each helper is a one-line forward (`s.async_read_some(b, as_tuple(use_awaitable))`),
so it adds no coroutine frame, and ASIO behavior does not change. In COROSIO mode the public front
ends become awaitables whose `await_suspend` builds a `Completion` and calls the same `*_any`
entry point the token front ends call today. That is the pattern of the old `capy` branch, with
corosio underneath instead of ASIO.

---------------------------------------------------------------------------------------------------

## 4. Steps

Each step ends with the ASIO suite green, both serial and under `gtest-parallel`. Steps that touch
the h3 write path also run under ASAN. From step 5 on, COROSIO's own tests must pass as well.

1. **Build plumbing.** `ANYHTTP_API`, pinned FetchContent, the `build-corosio/` tree, and COROSIO
   requiring OpenSSL. `build-corosio` builds a smoke test only, and the ASIO build is untouched.
   *Done 2026-09-30.* `test/test_corosio.cpp` holds the spike's findings as tests: Beast's
   parser/serializer over corosio, and why each mode needs its own error constants.
2. **Runtime layer, ASIO half; move the internals onto it.**
   - 2a: vocabulary (`Task`, `Executor`, errors, `Completion`, `spawn`). This is mechanical.
   - 2b: h2 loops and streams.
   - 2c: h3.
   - 2d: `server_impl`, `client_impl`, `session`. *Done 2026-09-30 (`358855a`), except for the
     socket plumbing in `server_impl`/`client_impl`, which moved to step 4.* The handles now have a
     coroutine spelling shared by both runtimes (§5), and the library's handlers and `async_get()`
     use it.

   *2a–2c done 2026-09-30* (`fa8b4d5`..`63d0894`). `runtime.hpp` has `Task`, `Executor`,
   `error_code`, `Completion`, `errc`/`errors`, `complete_immediately`/`complete`,
   `on_cancel`, `run_later`, `dispatch_to`, `new_strand`, `launch`, `when_both`, `Event`, `Timer`,
   and `io::read_some`/`write`/`receive`/`wait_readable`. Two findings:
   - `Event::set()` posts in ASIO too, as capy's does, because h3 signals from inside ngtcp2.
     This made small h2 GETs 19% faster, since `start_write()`s now coalesce.
   - The h2 receive loop stopped only because `start_write()` used to drain the GOAWAY inline. The
     send loop now cancels the pending read when it ends.
3. **HTTP/1.1 on Beast's parser and serializer**, in ASIO mode. This has the largest
   behavioral risk: h2c upgrade, chunked bodies, 431, the "max concurrent streams = 1" rules.
   *Done 2026-09-30 (`8d11278`).* `h1/io.hpp` holds Beast's four composed operations as coroutines.
   The implementation interfaces have each operation in two shapes: handler (`async_*`) and
   coroutine (`read_some`, `write`, `submit`, `get_response`). A backend implements one and gets
   the other: via `initiate()` (cheap) or `launch()` (a spawn). The coroutine spelling of the API
   awaits the coroutine shape directly. That is the COROSIO-native interface already: COROSIO's front
   ends only have to await it. HTTP/1.1 is now slightly faster than with Beast's operations.
4. **Sockets, streams and TLS, portable.** The acceptor and accept loop, the resolver and connect,
   the UDP sockets and endpoints of h3, socket options, `stream_traits` (shutdown, cancel,
   teardown), prefix sniffing, `PrefixedStream`, a TLS stream alias. `any_async_stream` becomes
   ASIO-only or retires.
   *Done 2026-10-01 (`53e8274`..`5b4f632`).* `net.hpp` is the network half of the runtime layer.
   `PrefixedStream` turned out to be unnecessary: TLS is told from a *peeked* first byte, so the
   TLS stream reads the ClientHello from the socket itself. `any_async_stream` stays and is what
   ASIO serves cleartext over; the backends instantiate for the stream types of the
   `ANYHTTP_SERVER_STREAMS`/`ANYHTTP_CLIENT_STREAMS` X-macros. Spike `openssl_stream` over
   `PrefixedStream` first, including full duplex (corosio#330/#331).
   *Retired 2026-11-28:* `any_async_stream` and its type-erased buffers are gone, ASIO serves
   cleartext over the plain socket too.
5. **COROSIO half of the runtime layer, plus the public front ends.** Bring it up one protocol at a
   time, each with its slice of tests in `build-corosio`:
   - 5a: h2c with prior knowledge
   - 5b: HTTP/1.1 and h2c upgrade
   - 5c: TLS with ALPN
   - 5d: HTTP/3

   *5a and 5b done 2026-10-01 (`54b1873`..`8c54877`).* `corosio/runtime.hpp` and `corosio/net.hpp`
   exist, and the shared `test_coroutine_api.cpp` passes over corosio.
   *5c done 2026-10-01 (`325c5ad`):* the External tests (curl, h2load, nghttp, h2spec; cleartext
   and TLS with ALPN) pass in COROSIO and under ASAN, with child processes on an ASIO context of their
   own.
   *5d done 2026-10-01:* HTTP/3 runs in COROSIO too, so the whole library builds there; the shared
   tests run with all three protocols, and `curl_alt_svc` no longer skips. `net.hpp` has a
   `UdpSocket`, which each runtime opens, cancels and closes its own way. Binding, connecting,
   `getsockname()`, the socket options and the client's `send()` go to the native handle,
   identically in both. The server keeps its executor and its bound address instead of asking the
   socket for them, and the client resolves through `io::resolve()`. One trap: corosio's datagram
   operations keep a *pointer* to their buffer sequence, where its stream operations copy it. An
   awaitable returned from a wrapper that made the buffer a temporary reads into freed memory
   (`EFAULT` from `recv()`), so the COROSIO `io::receive()` is a coroutine.
6. **The test suite in both modes** (§5).
   *Done 2026-10-01 (`012e0a5`..`86ef515`).* Every test file builds on both runtimes, and so does
   every library source; the explicit COROSIO lists gave way to the globs. COROSIO runs 403 tests, ASIO
   396, with the same 23 skips. The tests use the coroutine spelling plus a few helpers:
   - `check()` unwraps a result and throws its error, as ASIO's default token does.
   - `caught()` yields what a task threw, where a coroutine used to be spawned with `as_tuple`.
   - `when_both()` and `when_either()` are the awaitable operators `&&` and `||`.
   - `stop_after()` (COROSIO fixture) is COROSIO's `cancel_after()`.
   What is about completion tokens stays ASIO-only, inside the shared test where possible:
   `cancel_after`, cancellation slots, `detached`, immediate executors. Raw peers moved onto
   `net.hpp` and `h1/io.hpp` (which got `h1::read()` and `h1::read_message()`).
   Running the shared tests on COROSIO found real bugs, most of them latent in ASIO too:
   - **h2 dropped unread body data.** A stream was erased as soon as it closed, together with the
     data it still held. ASIO's inline resumption usually kept the reader ahead; a reader that
     paused lost the rest of the body all the same. `5049570` keeps the stream until it is read.
   - **h1 closed with an RST.** Closing with unread input (a 431, an unread body) sends an RST,
     which may cost the client the last response. The server now closes in stages, as RFC 9112
     section 9.6 asks: FIN, then drain for 2 s at most (`d485ecd`).
   - **corosio drops data before an RST.** A parked read that gets an error event completes with
     the socket error without reading what arrived before it
     (`reactor_descriptor_state.hpp`: `if (err) rd->complete(err, 0); else rd->perform_io();`).
     ASIO reads first. Upstream issue to be filed; the staged close above avoids the RST.
   - **h1 reported Beast's `partial_message`** where COROSIO's contract is `errors::partial_message`
     (`b572112`).
   - **corosio's datagram operations point to their buffer sequence** (`buffer_param`), where its
     stream operations copy it: COROSIO's `io::receive()` is a coroutine for that (5d).
   - **Cancellation does not carry over one to one.** ASIO resets a coroutine's cancellation
     state to go on awaiting after one; a stop request can not be taken back, so COROSIO runs what
     follows with a stop token of its own: `reset_cancellation()` plus `shielded()`.
   - **A capy context has to run dry.** Destroying it with a coroutine suspended on it leaks the
     coroutine's stack (LeakSanitizer); `Http3IdleTimeout` runs its frozen client and its server
     to their end now.
     *No longer capy's doing, since capy `8e1244f` and corosio `232c79f`:* destroying a context
     unwinds what is suspended on it, once `Initiation` and `YieldNow` carry `env->owner`. The rule
     stays for a different reason, and for ASIO just the same: HTTP/2 and HTTP/3 leak without the
     drain on both runtimes, through cycles that only running can break (`do_session()` waiting on an
     event of the session its handler keeps alive, a frame holding the `Session` or `Request` whose
     `Completion` it waits on). HTTP/1.1 does not.
7. **README**: the two I/O runtimes, the per-mode error table, the constraints (OpenSSL). The error table includes the resolver: corosio reports a host that does not resolve
   as `no_such_device_or_address` (`EAI_NONAME` mapped onto a generic code), ASIO as
   `netdb_errors::host_not_found`.
8. Later: threads in COROSIO; `client_main` for COROSIO (*done 2026-11-06*, on `Task`,
   `launch()` and `when_both()` like the server); upstream issues for corosio
   (`openssl_stream` on AWS-LC, the read on an error event, the reactor's use-after-free with
   threads -- since fixed upstream, see below -- and a TLS read that flushes what an earlier write left behind and fails with what that
   fails with: over TLS, a response that has already arrived can not be read once a write has
   failed, `driver_read_some()` in corosio's `engine_driver.hpp`. An HTTP/1.1 client that is still
   uploading when the server responds and closes loses that response, which ASIO does not.
   `ClientAsync`'s 404 test and four of `ClientAsyncCancellation` fail for that reason with
   `ANYHTTP_TEST_SCHEME=https`, and CI leaves them out there).
   *`server_main` done 2026-10-01:* it builds on both runtimes and refuses `--threads` above 1 with
   COROSIO. The Debug `run()` wrapper steps a corosio context with `run_one()` too, and the COROSIO
   fixtures run through it. That reordering flipped an h2 test: a write issued after the stream
   closed reported `canceled`, one parked when it closed `connection_reset`; both report the
   latter now (`ccb30df`).

   *Threads in COROSIO done 2026-10-03.* `server --threads N` and `Config::use_strand` work on both
   runtimes. corosio resumes a coroutine after I/O through the executor in its `await_context` (capy's
   executor affinity), so a connection launched on a strand stays on it, and so does everything it
   awaits. What changed:
   - `new_strand()` returns a `capy::strand` on the context's executor, wrapped in a forwarding
     `detail::Strand`: `capy::any_executor` does not take a `capy::strand` itself, only to keep
     `strand<any_executor>`'s constructors apart. `dispatch_to()` dispatches for real, by
     launching a task, which capy starts through the executor's `dispatch()`.
   - The session factories take the connection's executor: a corosio socket knows its context, not
     its strand, so `stream_traits` has no `get_executor()` in COROSIO any more. A session's
     executor cannot come from `this_coro::executor` either: that is a non-owning `executor_ref`
     into the launching frame, and Readers and Writers keep the executor after they detach.
   - `Signal` is capy's `async_waker` (`notify()` from any thread). Its waiter must run on a
     strand, so the accept loop has one of its own with `use_strand`.
   - `Server::Impl` destroys each session on the session's executor (`dispatch_to()`), on both
     runtimes: `shutdown()` from the signal handler's thread raced the strand closing the socket.
     ASIO had the same race; it never ran threaded under TSAN.
   - `Timer` checks its stop token once its wait has resumed: an expired wait may still be queued
     behind the strand when the timer is re-armed or cancelled.
   - `Session::get()` runs on the session's executor through `capy::run()`, as ASIO's
     `async_get_any()` launches on it; called from another strand, it raced the h2 session.

   The fixtures take `MULTITHREADED` (also from the compiler's command line); `build-corosio-tsan/`
   is built with it. Findings:
   - **corosio's epoll reactor had a use-after-free with more than one thread in `run()`**
     (*fixed upstream*: gone at corosio `6c1c983`, 2026-12-04, where
     `corosio_issue_reactor_uaf` completes under ASAN and TSAN and the threaded suite in
     `build-corosio-tsan/` has no reports at all. Presumably since `8efad531`, 2026-10-16, which
     recycles socket implementations through pools instead of freeing them.)
     `epoll_scheduler::run_task()` dereferences each event's `reactor_descriptor_state*` after
     `epoll_wait()`, without the lock. `reactor_socket_service::destroy()` on another thread
     closes and frees the socket meanwhile; `close_socket()` pins the impl through `impl_ref_`
     only once `is_enqueued_` is set, which the reactor thread has not done yet. TSAN reports it
     as `heap-use-after-free` in `add_ready_events()`/`invoke_deferred_io()` and as data races on
     `operator delete`, almost all of the reports (still there in corosio `0a387cb`, 2026-10-14).
     The full suite under ASAN, threaded, stays clean: the window is narrow. Not filed yet.
   - TSAN also reports the `enabled` flag of a descriptor's mutex, written by
     `register_descriptor()` and read by the thread that gets its first event: ordered by
     `epoll_ctl()`/`epoll_wait()`, which TSAN cannot see. No longer reported at `6c1c983`.
   - `WHEN_server_session_is_gone_THEN_*` (HTTP/3) hang threaded: the client drops its session
     right after `write_eof()`, and ngtcp2 still holds the request back until the server's next
     packet, so the CONNECTION_CLOSE abandons it. Single-threaded, the server's packet happens to
     come first. `write_eof()` completing says the data is handed over, not sent -- unlike TCP,
     closing the connection then loses it. Open question whether the h3 client should flush
     first.
   - Tests that set up their own server or client on the bare context (`AltSvcFrame`,
     `DualStackSecondaryAddress`, `Server.StopAfterMove`), wait for a `Signal` there
     (`WHEN_server_session_is_gone_THEN_*`), share a `static` generator (`YieldFuzz`) or a log sink
     are not thread-aware.

   TLS, `scripts/bench.sh -c 32 -t N` (h2load threads as many), req/s, COROSIO vs ASIO on OpenSSL:

   | threads | h1 | h2 | h3 |
   |---|---|---|---|
   | 1 | 86k vs 74k | 251k vs 205k | 127k vs 119k |
   | 4 | 148k vs 102k | 792k vs 259k | 344k vs 180k |
   | 8 | 194k vs 104k | 1143k vs 385k | 534k vs 286k |

   With more than one thread and its budgets at their defaults, corosio posts every completion
   (no inline budget); these numbers are with that default.

9. **Source layout and the Asio boundary** (2026-10-05). The protocols live in `h1/`, `h2/` and
   `h3/`, and what belongs to one I/O runtime lives in `asio/` or `corosio/`, in both `include/anyhttp/`
   and `src/`. The runtime comes from the generated `anyhttp/config.hpp` (`ab7b236`). Generic and
   protocol code include nothing of Asio's but what Beast's parser, serializer and `Fields` bring
   (`boost/asio/buffer.hpp`), see CLAUDE.md for the check (`1c868ad`). Addresses and endpoints
   are the runtime's own: `IpAddress`, `TcpEndpoint` and `UdpEndpoint` are Boost.Asio's or
   corosio's, also in `Server::local_endpoint()`. Where the two differ, `io::make_address()`,
   `io::to_sockaddr()`, `io::from_sockaddr()` and `normalize()` are defined by each runtime.
   Until Beast gave way to Boost.HTTP (#46), a COROSIO build needed Boost.Asio's headers, but
   none of its I/O. After that, only anyhttp's own buffers brought them into a program, and they
   are the runtime's now (#39): `ConstBuffer` and `MutableBuffer` are capy's on COROSIO, and
   `make_buffer()` makes either. The library's sources still speak Asio's buffers,
   `<boost/asio/buffer.hpp>` alone, and `Reader`/`Writer` convert at the API; the stream helpers
   that take Asio's buffers, `io::read_some()` and the like, moved from `runtime.hpp` to `net.hpp`,
   which is not public. In a COROSIO tree, `test/CMakeLists.txt` compiles every public header on
   its own and fails if one of them brings Asio along.

Out of scope for the port, and kept as separate commits if wanted: what lessons §9.1 lists as
"what this project does better" in h3 (parking on `EAGAIN`, `write_aggregate_pkt`, and so on). A
port that also changes behavior cannot be verified against the old tests.

---------------------------------------------------------------------------------------------------

## 5. Decisions (2026-09-30)

- **Single source** (§1). The ASIO internals move onto the runtime layer, HTTP/1.1 onto Beast's
  parser/serializer, and all of it happens before any capy code runs.
- **The COROSIO API is capy-idiomatic**: `read_some`, `write`, `write_eof`, `submit`,
  `get_response`, `connect`, `get`. `Reader` and `Writer` model
  `capy::ReadStream`/`capy::WriteStream`.
- **Tests are shared, plus per mode.** Protocol-behavior tests are written once, against thin
  per-mode helpers in the fixtures. Token and `cancel_after` tests stay ASIO-only; `stop_token`
  and `timeout` tests are COROSIO-only. While the port is under way, `test/CMakeLists.txt` lists
  the files COROSIO builds explicitly. That list grows until it equals the glob.
- **Both runtimes share a coroutine spelling** (decided during 2d). The ASIO handles also have
  `read_some`, `write`, `write_eof`, `submit`, `get_response`, `connect` and `get`, yielding
  tuples and forwarding to `async_*(..., as_tuple)`. Shared code and shared tests use only these.
  A library coroutine that returns `Task<std::tuple<error_code, T>>` is
  `capy::task<capy::results<T>>` in COROSIO.
