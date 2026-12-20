.. cpp:namespace:: anyhttp

I/O runtimes: Asio and Corosio
==============================

A build of the library is on one of two I/O runtimes, chosen when it is configured:

* **ASIO**, on `Asio <https://www.boost.org/doc/libs/release/doc/html/boost_asio.html>`__: every
  operation is an asynchronous operation of Asio, and takes any completion token. It is also there
  as a coroutine.
* **COROSIO**, on `Corosio <https://github.com/cppalliance/corosio>`__: coroutines only.

Each brings the sockets, timers and TLS, on top of an async runtime: the executors, coroutines and
cancellation. Asio is both in one. Corosio is the I/O only, on top of `Capy
<https://github.com/cppalliance/capy>`__, which is the async runtime.

Both build the same library and protocol sources. Only a thin runtime layer differs,
``anyhttp/runtime.hpp`` and ``anyhttp/net.hpp`` with what they include from ``asio/`` or ``corosio/``.
:src:`docs/corosio-port-plan.md` has how that came about.

That layer is the inline namespace ``anyhttp::asio`` or ``anyhttp::corosio``. Its names are
anyhttp's, :cpp:type:`Task` or :cpp:var:`errors::eof`, and a library of one runtime does not link
with code compiled for the other. Because ``asio`` and ``corosio`` are names in ``anyhttp``, code
that says ``using namespace anyhttp`` writes Boost's namespaces in full, as in
``boost::asio::io_context``: a namespace alias ``asio`` of its own would be ambiguous.

.. _io-runtimes-vocabulary:

What the names stand for
------------------------

.. list-table::
   :header-rows: 1
   :stub-columns: 1

   * -
     - ASIO
     - COROSIO
   * - CMake
     - ``-DANYHTTP_API=ASIO`` (default)
     - ``-DANYHTTP_API=COROSIO -DTLS_LIBRARY=OpenSSL``
   * - :cpp:type:`Task\<T\> <Task>`
     - ``boost::asio::awaitable<T>``
     - ``boost::capy::task<T>``
   * - :cpp:type:`Executor`
     - ``boost::asio::any_io_executor``
     - ``boost::capy::any_executor``
   * - :cpp:type:`error_code`
     - ``boost::system::error_code``
     - ``std::error_code``
   * - :cpp:type:`results\<Ts...\> <results>`
     - ``std::tuple<error_code, Ts...>``
     - ``boost::capy::results<Ts...>``
   * - :cpp:type:`IoTask\<Ts...\> <IoTask>`
     - ``boost::asio::awaitable<results<Ts...>>``
     - ``boost::capy::task<results<Ts...>>``
   * - :cpp:type:`TcpEndpoint`, :cpp:type:`UdpEndpoint`
     - ``boost::asio::ip::tcp::endpoint``, ``boost::asio::ip::udp::endpoint``
     - ``boost::corosio::endpoint``
   * - :cpp:type:`ConstBuffer`, :cpp:type:`MutableBuffer`
     - ``boost::asio::const_buffer``, ``boost::asio::mutable_buffer``
     - ``boost::capy::const_buffer``, ``boost::capy::mutable_buffer``
   * - :cpp:func:`make_buffer`
     - ``boost::asio::buffer()``
     - ``boost::capy::make_buffer()``
   * - Operations
     - ``async_x(..., token)`` and ``x()``
     - ``x()``
   * - TLS
     - AWS-LC (default) or OpenSSL 3.5+
     - OpenSSL 3.5+
   * - Programs
     - ``server``, ``client``
     - ``server``

Headers are Boost.HTTP's :cpp:type:`Fields` on both, URLs Boost.URL's.

The buffers are the runtime's own, so that a program on COROSIO compiles nothing of Asio: none of
the public headers includes any of it there. Code that has to build with either makes its buffers
with :cpp:func:`make_buffer`, as the guide does. Capy's buffers have no ``operator+``, so where the
guide speaks of ``buffer + n``, the part of a buffer after its first ``n`` bytes, code for both
writes ``buffer += n``, which Asio's buffers have as well.

The reference shows what the headers have for ASIO, as Doxygen is told to read them that way. So the
reference has the operations with completion tokens that a COROSIO build does not have, and the types
as they are in the table. ``corosio/runtime.hpp`` has the same names as ``asio/runtime.hpp``, in the
same order.

.. _io-runtimes-backend:

The event loop on COROSIO
-------------------------

On COROSIO, nothing but a backend knows the event loop. The sockets, the resolver, the timers and the
strands come from an ``io_backend``, type-erased as a ``bound_io_backend``, which a
:cpp:class:`client::Client` and a :cpp:class:`server::Server` are made with, and their sessions use.
The constructors that take an executor use ``backend_of()``, the backend of the executor's context:
corosio's for a ``corosio::io_context``, and Asio's for one of Asio's, see below. TLS is corosio's on
any of them, as it runs on any stream.

It is the ``io_backend`` of `nativepg <https://github.com/anarthal/nativepg/pull/157>`__, with the
same parts under the same names, ``transport``, ``any_transport``, ``io_backend`` and
``bound_io_backend``, and what HTTP needs on top of them: an acceptor, a UDP socket for QUIC, name
resolution, strands. ``anyhttp/io_backend.hpp`` has all of it, and
``anyhttp/corosio/io_backend.hpp`` the backend for corosio. A connection is an ``any_transport``,
and a ``TlsStream`` over one when it is encrypted. Sessions are made for both, as one around the
other would add a type-erased call to every read and write (see ``docs/benchmark.md``).

Asio's event loop
~~~~~~~~~~~~~~~~~

``anyhttp/ext/asio/`` is the bridge to Asio, as nativepg has it: header-only, on top of the COROSIO
build.

``executor.hpp``
   ``asio_executor``, an executor of Asio's as one of capy's, which the client, the server and
   their coroutines run on. Making one registers the backend for Asio on its context, a service
   that ``backend_of()`` finds: ``Client(asio_executor(io_context.get_executor()), config)`` runs
   on Asio with no event loop of corosio's.
``io_backend.hpp``
   ``asio_io_backend``, with Asio's sockets, resolver, timers and strands, and
   ``make_asio_backend()`` to make one explicitly.
``use_capy.hpp``
   A completion token that makes an awaitable of capy's of an operation of Asio's. A stop request
   cancels the operation, and the errors come out as corosio's would have.
``capy_spawn.hpp``
   ``capy_spawn(executor)(task, token)`` runs a task of anyhttp's as an operation of Asio's, with
   any completion token: ``co_await capy_spawn(executor)(session.get(url), asio::use_awaitable)``.

``-DANYHTTP_TEST_ASIO_LOOP=ON`` (the preset ``build-corosio-on-asio``) runs every test on an
io_context of Asio's, and CI does that with ASAN, and with TSAN on all cores. ASIO, as a runtime of
its own, has no backend: there, the executor makes the sockets.

.. _io-runtimes-operations:

The shape of an operation
-------------------------

On ASIO, an operation comes in two shapes. The asynchronous operation of Asio is named ``async_...``
and takes a completion token last, which decides what it returns, and the coroutine of the plain name
wraps it. On COROSIO, the coroutine is all there is. Taking :cpp:func:`Reader::read_some` for an
example, with the types of the library:

.. code-block:: cpp

   // ASIO: the operation, which completes a handler of the signature void(error_code, size_t) ...
   template <typename CompletionToken = DefaultCompletionToken>
   auto async_read_some(MutableBuffer buffer, CompletionToken&& token = CompletionToken());

   // ... and the coroutine around it.
   IoTask<size_t> read_some(MutableBuffer buffer);

   // COROSIO: the coroutine.
   IoTask<size_t> read_some(MutableBuffer buffer);

The coroutine has the same declaration on both, so code that uses only coroutines builds with
either, which is what the guide does. It yields :cpp:type:`results`, a tuple with the error first,
and reports what goes wrong instead of throwing it; :cpp:type:`IoTask\<size_t\> <IoTask>` is short
for ``Task<results<size_t>>``. Every operation has it: ``read_some``, ``write``, ``write_eof``,
``submit``, ``get_response``, ``connect``, ``get``, and the others. What it does not have is a
completion token, so an ASIO build that wants one, for a callback, for ``cancel_after`` or to have
errors thrown, uses the ``async_...`` shape, see :ref:`completion-tokens` in the guide.

With the types spelled out, the same piece of code on ASIO, using both shapes:

.. literalinclude:: snippets.cpp
   :language: cpp
   :start-after: // [shape-asio]
   :end-before: // [shape-asio-end]

And on COROSIO:

.. literalinclude:: snippets.cpp
   :language: cpp
   :start-after: // [shape-corosio]
   :end-before: // [shape-corosio-end]

On ASIO, the implementation of each operation is hidden behind `any_completion_handler
<https://www.boost.org/doc/libs/release/doc/html/boost_asio/reference/any_completion_handler.html>`__,
so that it can be compiled separately. On COROSIO, they are coroutines of `Capy
<https://github.com/cppalliance/capy>`__, Corosio's base, cancelled through the awaiting chain's
``std::stop_token``. :cpp:class:`Reader` and :cpp:class:`Writer` model ``boost::capy::ReadStream`` and
``boost::capy::WriteStream``.

.. _io-runtimes-errors:

What the errors are
-------------------

Where the two runtimes spell an error differently, the namespace ``anyhttp::errors`` names it:

.. list-table::
   :header-rows: 1
   :stub-columns: 1

   * -
     - ASIO
     - COROSIO
   * - :cpp:var:`errors::eof`
     - ``boost::asio::error::eof``
     - ``boost::capy::error::eof``
   * - :cpp:var:`errors::partial_message`
     - ``boost::http::error::incomplete``
     - ``boost::capy::error::stream_truncated``
   * - :cpp:var:`errors::canceled`
     - ``errc::operation_canceled``
     - ``boost::capy::error::canceled``
   * - :cpp:var:`errors::would_block`
     - ``boost::asio::error::would_block``
     - ``errc::operation_would_block``
   * - :cpp:var:`errors::connection_aborted`
     - ``boost::asio::error::connection_aborted``
     - ``errc::connection_aborted``
   * - :cpp:var:`errors::header_limit`
     - ``boost::http::error::headers_limit``
     - the same
   * - :cpp:var:`errors::end_of_stream`
     - ``boost::http::error::end_of_stream``
     - the same

Anything else compares against ``errc::`` (``boost::system::errc`` or ``std::errc``), with one
exception: a host that does not resolve is ``netdb_errors::host_not_found`` on ASIO and
``errc::no_such_device_or_address`` on COROSIO.
