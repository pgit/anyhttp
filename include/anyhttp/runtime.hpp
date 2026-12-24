#pragma once

//
// The I/O runtime anyhttp is built on, capy's coroutines on corosio's event loop or on any other
// that an io_backend brings, and the vocabulary the rest of the code reaches it through. The
// protocol backends are written against these names. corosio/runtime.hpp declares them in these
// sections and documents each:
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
//                 strands. That is a bound_io_backend, see anyhttp/io_backend.hpp, and it is in
//                 corosio/timer.hpp, with Timer, as those two build on the rest.
//
// The buffers of the API are capy's, so that a public header includes nothing of Boost.Asio
// (test_public_headers.cpp). The generic and protocol code is written in Asio's buffers, which
// net.hpp brings, and the API converts at its boundary.
//

#include "anyhttp/config.hpp"
#include "anyhttp/corosio/runtime.hpp"

#include "anyhttp/io_backend.hpp"

#include "anyhttp/corosio/timer.hpp"
