#pragma once

//
// The I/O runtime anyhttp is built on, and the vocabulary the rest of the code reaches it through:
// Boost.Asio with completion tokens (ANYHTTP_ASIO=1), or capy/corosio with coroutines only
// (ANYHTTP_COROSIO=1). A build tree is one or the other, see docs/corosio-port-plan.md.
//
// Apart from the runtime layer (this header, anyhttp/net.hpp and what they include), only the
// public API front-ends and the test fixtures test ANYHTTP_ASIO or ANYHTTP_COROSIO: the protocol
// backends are written once, against these names. asio/runtime.hpp declares them in these
// sections and documents each, corosio/runtime.hpp follows it:
//
//    types        Task<T>, Executor, IpAddress, TcpEndpoint, UdpEndpoint, error_code,
//                 results<Ts...>, IoTask<Ts...>, ConstBuffer, MutableBuffer, make_buffer()
//    errors       errc, errors::, system_error, throw_error(), last_error(), and ::code() of an
//                 exception_ptr
//    completions  Completion<Signature>, complete_immediately(), complete(), on_cancel(),
//                 and to and from coroutines: initiate<Signature>(), launch()
//    scheduling   yield_now(), run_later(), dispatch_to(), new_strand(), delay(), when_both(),
//                 when_either(), reset_cancellation(), shielded()
//    engines      Event, Timer, Scope
//    backend      IoBackend, executor_of(), new_strand(): what makes the sockets, timers and
//    strands.
//                 On COROSIO, that is a bound_io_backend, see anyhttp/io_backend.hpp, and it is in
//                 corosio/timer.hpp, with Timer, as those two build on the rest.
//
// The buffers are the runtime's own, Asio's or capy's, so that a public header includes nothing of
// Boost.Asio on COROSIO (test_public_headers.cpp). The generic and protocol code is written in
// Asio's buffers on both, which net.hpp brings, and the API converts at its boundary.
//

#include "anyhttp/config.hpp"

#if ANYHTTP_ASIO == ANYHTTP_COROSIO
#error "exactly one of ANYHTTP_ASIO and ANYHTTP_COROSIO has to be 1"
#endif

#if ANYHTTP_COROSIO
#include "anyhttp/corosio/runtime.hpp"

#include "anyhttp/io_backend.hpp"

#include "anyhttp/corosio/timer.hpp"
#else
#include "anyhttp/asio/runtime.hpp"
#endif
