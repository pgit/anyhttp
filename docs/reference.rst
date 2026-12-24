API reference
=============

Made from the comments in the public headers. :doc:`programmers-guide` is the place to start, and
says how these go together.

Everything is in the namespace ``anyhttp``, with what is for one side in ``anyhttp::client``,
``anyhttp::server`` and ``anyhttp::quic``.

Client
------

.. code-block:: cpp

   #include <anyhttp/client.hpp>

.. doxygenclass:: anyhttp::client::Client
   :members:

.. doxygenstruct:: anyhttp::client::Config
   :members:

.. doxygenclass:: anyhttp::client::Request
   :members:

.. doxygenclass:: anyhttp::client::Response
   :members:

.. doxygenclass:: anyhttp::client::Message
   :members:

Session
-------

.. code-block:: cpp

   #include <anyhttp/session.hpp>

.. doxygenclass:: anyhttp::Session
   :members:

Server
------

.. code-block:: cpp

   #include <anyhttp/server.hpp>

.. doxygenclass:: anyhttp::server::Server
   :members:

.. doxygenstruct:: anyhttp::server::Config
   :members:

.. doxygentypedef:: anyhttp::server::RequestHandler

.. doxygenclass:: anyhttp::server::Request
   :members:

.. doxygenclass:: anyhttp::server::Response
   :members:

Reading and writing
-------------------

.. code-block:: cpp

   #include <anyhttp/reader.hpp>
   #include <anyhttp/writer.hpp>

.. doxygenclass:: anyhttp::Reader
   :members:

.. doxygenclass:: anyhttp::Writer
   :members:

Headers and protocols
---------------------

.. code-block:: cpp

   #include <anyhttp/common.hpp>

.. doxygenenum:: anyhttp::Protocol

.. doxygenfunction:: anyhttp::to_string

.. doxygentypedef:: anyhttp::Fields

.. doxygenfunction:: anyhttp::fields

.. doxygenfunction:: anyhttp::reason_phrase

.. doxygenclass:: anyhttp::FieldValue
   :members:

.. doxygenvariable:: anyhttp::default_max_header_size

.. doxygenfunction:: anyhttp::header_field_size

Plain QUIC streams
------------------

.. code-block:: cpp

   #include <anyhttp/quic.hpp>

.. doxygenfunction:: anyhttp::quic::connect(Executor executor, std::string host, std::string port, Config config)

.. doxygenfunction:: anyhttp::quic::connect(Executor executor, std::vector<TcpEndpoint> endpoints, std::string host, Config config)

.. doxygenstruct:: anyhttp::quic::Config
   :members:

.. doxygenclass:: anyhttp::quic::Connection
   :members:

.. doxygenclass:: anyhttp::quic::Stream
   :members:

.. doxygentypedef:: anyhttp::quic::ConnectionHandler

Alternative services
--------------------

.. code-block:: cpp

   #include <anyhttp/alt_svc.hpp>

.. doxygenfunction:: anyhttp::parse_alt_svc

.. doxygenstruct:: anyhttp::AltSvc
   :members:

.. doxygenstruct:: anyhttp::AltService
   :members:

The runtime
-----------

.. code-block:: cpp

   #include <anyhttp/runtime.hpp>

What the interface is written in: Capy's coroutines and buffers, Corosio's addresses, and
``std::error_code``. :doc:`io-runtimes` says how they run on an event loop of Asio's as well.

Types
^^^^^

.. doxygentypedef:: anyhttp::Task

.. doxygentypedef:: anyhttp::IoTask

.. cpp:type:: template <typename... Ts> anyhttp::results

   What an operation yields: its error first, then what it has to report besides, which
   ``auto [ec, n] = co_await reader.read_some(buffer);`` takes apart. Whether that is meaningful
   when there is an error is up to the operation. It is ``boost::capy::results<Ts...>``, which is
   ``std::tuple<std::error_code, Ts...>``.

.. cpp:type:: anyhttp::error_code

   What every operation reports its outcome with: ``std::error_code``.

.. doxygentypedef:: anyhttp::system_error

.. doxygentypedef:: anyhttp::Executor

.. doxygentypedef:: anyhttp::IpAddress

.. doxygentypedef:: anyhttp::TcpEndpoint

.. doxygentypedef:: anyhttp::UdpEndpoint

.. doxygentypedef:: anyhttp::ConstBuffer

.. doxygentypedef:: anyhttp::MutableBuffer

.. doxygenfunction:: anyhttp::make_buffer

.. doxygenfunction:: anyhttp::throw_error

Errors
^^^^^^

The codes anyhttp reports that are not just an ``errc::``. Anything else compares against
``errc::``, which is ``std::errc``.

.. doxygenvariable:: anyhttp::errors::eof

.. doxygenvariable:: anyhttp::errors::partial_message

.. doxygenvariable:: anyhttp::errors::canceled

.. doxygenvariable:: anyhttp::errors::would_block

.. doxygenvariable:: anyhttp::errors::connection_aborted

.. doxygenvariable:: anyhttp::errors::bad_descriptor

.. doxygenvariable:: anyhttp::errors::already_started

.. doxygenvariable:: anyhttp::errors::header_limit

.. doxygenvariable:: anyhttp::errors::end_of_stream

Coroutines
^^^^^^^^^^

.. doxygenfunction:: anyhttp::launch(const Executor &executor, Task<void> task)

.. doxygenfunction:: anyhttp::launch(const Executor &executor, Task<void> task, F &&on_done)

.. doxygenfunction:: anyhttp::launch(const Executor &executor, F &&function)

.. doxygenfunction:: anyhttp::launch(const Executor &executor, F &&function, OnDone &&on_done)

.. cpp:concept:: template <typename F> anyhttp::TaskFunction

   A function that returns a ``Task<void>``, which ``launch()`` takes in place of the task itself:
   usually a lambda that is a coroutine and captures something.

.. doxygenfunction:: anyhttp::delay

.. doxygenfunction:: anyhttp::when_both

.. doxygenfunction:: anyhttp::when_either

.. doxygenfunction:: anyhttp::reset_cancellation

.. doxygenfunction:: anyhttp::shielded
