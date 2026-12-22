.. cpp:namespace:: anyhttp

The I/O runtime: Corosio, and Asio's event loop
===============================================

The library is written in the coroutines of `Capy <https://github.com/cppalliance/capy>`__, which
is the async runtime: the tasks, the executors and the cancellation. Its sockets, timers and TLS are
those of `Corosio <https://github.com/cppalliance/corosio>`__, which is built on Capy. They run on
Corosio's event loop, or on one of `Asio
<https://www.boost.org/doc/libs/release/doc/html/boost_asio.html>`__'s, through a bridge.

A build used to be on one of two I/O runtimes, chosen when it was configured: ASIO, whose every
operation was an asynchronous operation of Asio's and took any completion token, or COROSIO, which
this is. :src:`docs/corosio-port-plan.md` has how the second came about, and why the
first went: one runtime with Asio's event loop under it is less to keep in step than two.

The runtime layer is ``anyhttp/runtime.hpp`` and ``anyhttp/net.hpp``, with what they include from
``corosio/``. It is in the inline namespace ``anyhttp::corosio``, so that its names are anyhttp's,
:cpp:type:`Task` or :cpp:var:`errors::eof`, and a library of the old ASIO runtime does not link
with code compiled for this one. Because ``corosio`` is a name in ``anyhttp``, code that says
``using namespace anyhttp`` writes Boost's namespace in full, as in ``boost::corosio::io_context``:
a namespace alias ``corosio`` of its own would be ambiguous.

.. _io-runtimes-vocabulary:

What the names stand for
------------------------

.. list-table::
   :header-rows: 1
   :stub-columns: 1

   * -
     -
   * - :cpp:type:`Task\<T\> <Task>`
     - ``boost::capy::task<T>``
   * - :cpp:type:`Executor`
     - ``boost::capy::any_executor``
   * - :cpp:type:`error_code`
     - ``std::error_code``
   * - :cpp:type:`results\<Ts...\> <results>`
     - ``boost::capy::results<Ts...>``, which is ``std::tuple<std::error_code, Ts...>``
   * - :cpp:type:`IoTask\<Ts...\> <IoTask>`
     - ``boost::capy::task<results<Ts...>>``
   * - :cpp:type:`TcpEndpoint`, :cpp:type:`UdpEndpoint`
     - ``boost::corosio::endpoint``, both of them
   * - :cpp:type:`ConstBuffer`, :cpp:type:`MutableBuffer`
     - ``boost::capy::const_buffer``, ``boost::capy::mutable_buffer``
   * - :cpp:func:`make_buffer`
     - ``boost::capy::make_buffer()``
   * - TLS
     - OpenSSL 3.5+, which Corosio's TLS stream is written for

Headers are Boost.HTTP's :cpp:type:`Fields`, URLs Boost.URL's.

The buffers are Capy's, so that a program compiles nothing of Asio: none of the public headers
includes any of it. The library and its protocols still speak Asio's buffers inside, and convert at
the API. Capy's buffers have no ``operator+``, so where the guide speaks of ``buffer + n``, the part
of a buffer after its first ``n`` bytes, code writes ``buffer += n``.

.. _io-runtimes-backend:

The event loop
--------------

Nothing but a backend knows the event loop. The sockets, the resolver, the timers and the strands
come from an ``io_backend``, type-erased as a ``bound_io_backend``, which a
:cpp:class:`client::Client` and a :cpp:class:`server::Server` are made with, and their sessions use.
The constructors that take an executor use ``backend_of()``, the backend of the executor's context:
Corosio's for a ``corosio::io_context``, and Asio's for one of Asio's, see below. TLS is Corosio's
on any of them, as it runs on any stream.

It is the ``io_backend`` of `nativepg <https://github.com/anarthal/nativepg/pull/157>`__, with the
same parts under the same names, ``transport``, ``any_transport``, ``io_backend`` and
``bound_io_backend``, and what HTTP needs on top of them: an acceptor, a UDP socket for QUIC, name
resolution, strands. ``anyhttp/io_backend.hpp`` has all of it, and
``anyhttp/corosio/io_backend.hpp`` the backend for Corosio. A connection is an ``any_transport``,
and a ``TlsStream`` over one when it is encrypted. Sessions are made for both, as one around the
other would add a type-erased call to every read and write (see ``docs/benchmark.md``).

.. _io-runtimes-asio:

Asio's event loop
~~~~~~~~~~~~~~~~~

``anyhttp/ext/asio/`` is the bridge to Asio, as nativepg has it: header-only, and the only part of
the library that a program of Asio's includes Asio through.

``executor.hpp``
   ``asio_executor``, an executor of Asio's as one of Capy's, which the client, the server and
   their coroutines run on. Making one registers the backend for Asio on its context, a service
   that ``backend_of()`` finds: ``Client(asio_executor(io_context.get_executor()), config)`` runs
   on Asio with no event loop of Corosio's.
``io_backend.hpp``
   ``asio_io_backend``, with Asio's sockets, resolver, timers and strands, and
   ``make_asio_backend()`` to make one explicitly.
``use_capy.hpp``
   A completion token that makes an awaitable of Capy's of an operation of Asio's. A stop request
   cancels the operation, and the errors come out as Corosio's would have.
``capy_spawn.hpp``
   ``capy_spawn(executor)(task, token)`` runs a task of anyhttp's as an operation of Asio's, with
   any completion token: ``co_await capy_spawn(executor)(session.get(url), asio::use_awaitable)``.
   This is how a program of Asio's gets a callback, ``as_tuple``, ``cancel_after``, or an exception
   for an error.

``-DANYHTTP_TEST_ASIO_LOOP=ON`` (the preset ``build-on-asio``) runs every test on an io_context of
Asio's, and CI does that with ASAN, and with TSAN on all cores. The ``server`` program runs on one
with ``--loop asio``, which is how ``scripts/bench.sh`` compares the two event loops.

.. _io-runtimes-operations:

The shape of an operation
-------------------------

Every operation is a coroutine. Taking :cpp:func:`Reader::read_some` for an example, with the types
of the library:

.. code-block:: cpp

   IoTask<size_t> read_some(MutableBuffer buffer);

It yields :cpp:type:`results`, a tuple with the error first, and reports what goes wrong instead of
throwing it; :cpp:type:`IoTask\<size_t\> <IoTask>` is short for ``Task<results<size_t>>``. Every
operation is like that: ``read_some``, ``write``, ``write_eof``, ``submit``, ``get_response``,
``connect``, ``get``, and the others. What it does not take is a completion token, see
:ref:`completion-tokens` in the guide.

With the types spelled out:

.. literalinclude:: snippets.cpp
   :language: cpp
   :start-after: // [shape]
   :end-before: // [shape-end]

The operations are coroutines of Capy's, cancelled through the awaiting chain's ``std::stop_token``.
:cpp:class:`Reader` and :cpp:class:`Writer` model ``boost::capy::ReadStream`` and
``boost::capy::WriteStream``.

.. _io-runtimes-errors:

What the errors are
-------------------

The namespace ``anyhttp::errors`` names the codes that are part of the contract of an operation:

.. list-table::
   :header-rows: 1
   :stub-columns: 1

   * -
     -
   * - :cpp:var:`errors::eof`
     - ``boost::capy::error::eof``
   * - :cpp:var:`errors::partial_message`
     - ``boost::capy::error::stream_truncated``
   * - :cpp:var:`errors::canceled`
     - ``boost::capy::error::canceled``
   * - :cpp:var:`errors::would_block`
     - ``errc::operation_would_block``
   * - :cpp:var:`errors::connection_aborted`
     - ``errc::connection_aborted``
   * - :cpp:var:`errors::header_limit`
     - ``boost::http::error::headers_limit``
   * - :cpp:var:`errors::end_of_stream`
     - ``boost::http::error::end_of_stream``

Anything else compares against ``errc::``, which is ``std::errc``. A host that does not resolve is
``errc::no_such_device_or_address``, on Asio's event loop as well.
