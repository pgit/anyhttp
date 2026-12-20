#pragma once

//
// The event loop, as anyhttp sees it on COROSIO: what makes the sockets, the timers and the strands
// that a client or a server runs on. All of it is type-erased, so that the protocol code is
// compiled once, whatever the event loop is. The one for corosio is in corosio/io_backend.hpp.
//
// This is the io_backend of nativepg, https://github.com/anarthal/nativepg/pull/157, with the same
// parts under the same names: a transport and any_transport, an io_backend and bound_io_backend.
// What is here on top of that is what HTTP needs and a database client does not:
//
//    any_transport          connects to an endpoint, not to a host, as whoever connects picks among
//                           what a name resolves to, and from which address. It can be cancelled
//                           and waited on, and shows its native handle. And it may be secure, see
//                           there.
//    any_acceptor           for the server
//    any_datagram_socket    for QUIC
//    io_backend             names its executor, makes strands, and resolves names
//
// The rest of the runtime layer is in anyhttp/runtime.hpp, which includes this. ASIO, as a runtime
// of its own, has none of it: there, the executor does what the backend does here, see IoBackend.
//

#include "anyhttp/config.hpp"

#if ANYHTTP_COROSIO

#include "anyhttp/corosio/runtime.hpp"

#include <boost/capy/concept/read_stream.hpp>
#include <boost/capy/concept/write_stream.hpp>
#include <boost/capy/io/any_stream.hpp>

#include <chrono>
#include <concepts>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace anyhttp::inline corosio
{

// =================================================================================================

/**
 * A TCP connection, or what becomes one: a stream of capy's that can also
 *
 * - \c connect() to an endpoint, from the local one if there is one, closing what it was before,
 * - \c wait_readable(), until there is something to read or the end of it,
 * - \c cancel() what is pending, which then completes as cancelled, and \c close(),
 * - tell its \c native_handle(), which is -1 if it is not open.
 *
 * Everything else that is done with a connection is done on the native handle, see anyhttp/net.hpp.
 */
template <typename T>
concept transport =
   capy::ReadStream<T> && capy::WriteStream<T> &&
   requires(T& stream, const TcpEndpoint& remote, const std::optional<TcpEndpoint>& local) {
      { stream.connect(remote, local) } -> std::convertible_to<IoTask<>>;
      { stream.wait_readable() } -> std::convertible_to<IoTask<>>;
      { std::as_const(stream).native_handle() } -> std::convertible_to<int>;
      stream.cancel();
      stream.close();
   };

/**
 * A transport that encrypts. It has an end of its own to send before the one of the connection, the
 * "close_notify" of TLS, which is what \c teardown() does, waiting for the peer's as well.
 */
template <typename T>
concept secure_transport = transport<T> && requires(T& stream) {
   { stream.teardown() } -> std::convertible_to<IoTask<>>;
};

/**
 * A type-erased transport: \c capy::any_stream, plus the rest of a transport.
 *
 * As with \c any_stream, there are two ways to make one: it owns a transport that is passed by
 * value, and refers to one that is passed by pointer, which has to outlive it. Without either, or
 * moved from, it has no value, and only \c close(), \c cancel() and \c native_handle() may be
 * called.
 */
class any_transport : public capy::any_stream
{
   struct vtable
   {
      IoTask<> (*connect)(void* object, const TcpEndpoint& remote,
                          const std::optional<TcpEndpoint>& local);
      IoTask<> (*wait_readable)(void* object);
      IoTask<> (*teardown)(void* object); ///< null for one that is not secure
      int (*native_handle)(const void* object);
      void (*cancel)(void* object);
      void (*close)(void* object);
   };

   template <transport T>
   static constexpr auto teardown_for() noexcept
   {
      using function = IoTask<> (*)(void*);
      if constexpr (secure_transport<T>)
         return function([](void* object) -> IoTask<> { //
            return static_cast<T*>(object)->teardown();
         });
      else
         return function(nullptr);
   }

   template <transport T>
   struct vtable_for
   {
      static constexpr vtable value{
         .connect = [](void* object, const TcpEndpoint& remote,
                       const std::optional<TcpEndpoint>& local) -> IoTask<> {
            return static_cast<T*>(object)->connect(remote, local);
         },
         .wait_readable = [](void* object) -> IoTask<> {
            return static_cast<T*>(object)->wait_readable();
         },
         .teardown = teardown_for<T>(),
         .native_handle = [](const void* object) -> int {
            return static_cast<const T*>(object)->native_handle();
         },
         .cancel = [](void* object) { static_cast<T*>(object)->cancel(); },
         .close = [](void* object) { static_cast<T*>(object)->close(); },
      };
   };

   struct Object
   {
      void* pointer = nullptr;
      const vtable* functions = nullptr;
      void (*deleter)(void*) = nullptr; ///< null for one that is only referred to
   };

public:
   any_transport() = default;

   /// Takes ownership of \p object.
   template <typename T>
      requires(!std::same_as<std::remove_cvref_t<T>, any_transport> &&
               transport<std::remove_cvref_t<T>>)
   any_transport(T&& object) // NOLINT(*-explicit-constructor)
   {
      using type = std::remove_cvref_t<T>;
      auto owner = std::make_unique<type>(std::forward<T>(object));
      stream() = capy::any_stream(owner.get());
      object_ = {.pointer = owner.release(),
                 .functions = &vtable_for<type>::value,
                 .deleter = [](void* pointer) { delete static_cast<type*>(pointer); }};
   }

   /// Refers to \p object, which must outlive this.
   template <transport T>
   any_transport(T* object) // NOLINT(*-explicit-constructor)
      : capy::any_stream(object), object_{.pointer = object, .functions = &vtable_for<T>::value}
   {
   }

   any_transport(any_transport&& other) noexcept
      : capy::any_stream(std::move(other.stream())), object_(std::exchange(other.object_, Object{}))
   {
   }

   any_transport& operator=(any_transport&& other) noexcept
   {
      if (this != &other)
      {
         // this ends what is in progress, so that the object may go
         stream() = std::move(other.stream());
         destroy();
         object_ = std::exchange(other.object_, Object{});
      }
      return *this;
   }

   any_transport(const any_transport&) = delete;
   any_transport& operator=(const any_transport&) = delete;

   ~any_transport()
   {
      // what is in progress refers to the object, so it has to end before that goes
      stream() = capy::any_stream{};
      destroy();
   }

   /// Whether there is a transport at all.
   bool has_value() const noexcept { return object_.pointer != nullptr; }
   explicit operator bool() const noexcept { return has_value(); }

   IoTask<> connect(const TcpEndpoint& remote, const std::optional<TcpEndpoint>& local = {})
   {
      return object_.functions->connect(object_.pointer, remote, local);
   }

   IoTask<> wait_readable() { return object_.functions->wait_readable(object_.pointer); }

   /// Whether the transport encrypts, see secure_transport.
   bool is_secure() const noexcept { return has_value() && object_.functions->teardown; }

   /// Only with is_secure().
   IoTask<> teardown() { return object_.functions->teardown(object_.pointer); }

   int native_handle() const noexcept
   {
      return has_value() ? object_.functions->native_handle(object_.pointer) : -1;
   }

   void cancel()
   {
      if (has_value())
         object_.functions->cancel(object_.pointer);
   }

   void close()
   {
      if (has_value())
         object_.functions->close(object_.pointer);
   }

private:
   capy::any_stream& stream() noexcept { return *this; }

   void destroy() noexcept
   {
      if (object_.deleter)
         object_.deleter(object_.pointer);
   }

   Object object_;
};

// =================================================================================================

/// How an acceptor listens.
struct listen_options
{
   bool reuse_port = false; ///< SO_REUSEPORT: several acceptors may share the port
   bool dual_stack = false; ///< on an IPv6 endpoint, take IPv4 clients as well
};

/**
 * What accepts TCP connections. \c listen() opens it, binds it and throws what fails. A \c cancel()
 * completes a pending \c accept() as cancelled and leaves it open, and may come from any thread.
 */
template <typename T>
concept acceptor =
   std::movable<T> && requires(T& object, const TcpEndpoint& endpoint, listen_options options) {
      object.listen(endpoint, options);
      { object.accept() } -> std::convertible_to<IoTask<any_transport>>;
      { std::as_const(object).native_handle() } -> std::convertible_to<int>;
      object.cancel();
      object.close();
   };

/// A type-erased acceptor, which it owns.
class any_acceptor
{
   struct Base
   {
      virtual ~Base() = default;
      virtual void listen(const TcpEndpoint& endpoint, listen_options options) = 0;
      virtual IoTask<any_transport> accept() = 0;
      virtual int native_handle() const noexcept = 0;
      virtual void cancel() = 0;
      virtual void close() = 0;
   };

   template <acceptor T>
   struct Model final : Base
   {
      explicit Model(T object) : object_(std::move(object)) {}

      void listen(const TcpEndpoint& endpoint, listen_options options) override
      {
         object_.listen(endpoint, options);
      }
      IoTask<any_transport> accept() override { return object_.accept(); }
      int native_handle() const noexcept override { return object_.native_handle(); }
      void cancel() override { object_.cancel(); }
      void close() override { object_.close(); }

      T object_;
   };

public:
   template <typename T>
      requires(!std::same_as<T, any_acceptor> && acceptor<T>)
   any_acceptor(T object) // NOLINT(*-explicit-constructor)
      : object_(std::make_unique<Model<T>>(std::move(object)))
   {
   }

   void listen(const TcpEndpoint& endpoint, listen_options options = {})
   {
      object_->listen(endpoint, options);
   }
   IoTask<any_transport> accept() { return object_->accept(); }
   int native_handle() const noexcept { return object_->native_handle(); }
   void cancel() { object_->cancel(); }
   void close() { object_->close(); }

private:
   std::unique_ptr<Base> object_;
};

// =================================================================================================

/**
 * A UDP socket. All the event loop does with it is to tell when there is something to read: QUIC
 * sends and receives by itself, on the native handle, with sendmsg() and recvmsg().
 *
 * \c open() opens it, non-blocking, for the address family of an endpoint. Both \c cancel() and
 * \c close() complete a pending \c wait_readable() with an error.
 */
template <typename T>
concept datagram_socket = std::movable<T> && requires(T& object, const UdpEndpoint& endpoint) {
   { object.open(endpoint) } -> std::convertible_to<error_code>;
   { object.wait_readable() } -> std::convertible_to<IoTask<>>;
   { std::as_const(object).native_handle() } -> std::convertible_to<int>;
   object.cancel();
   object.close();
};

/// A type-erased UDP socket, which it owns.
class any_datagram_socket
{
   struct Base
   {
      virtual ~Base() = default;
      virtual error_code open(const UdpEndpoint& endpoint) = 0;
      virtual IoTask<> wait_readable() = 0;
      virtual int native_handle() const noexcept = 0;
      virtual void cancel() = 0;
      virtual void close() = 0;
   };

   template <datagram_socket T>
   struct Model final : Base
   {
      explicit Model(T object) : object_(std::move(object)) {}

      error_code open(const UdpEndpoint& endpoint) override { return object_.open(endpoint); }
      IoTask<> wait_readable() override { return object_.wait_readable(); }
      int native_handle() const noexcept override { return object_.native_handle(); }
      void cancel() override { object_.cancel(); }
      void close() override { object_.close(); }

      T object_;
   };

public:
   template <typename T>
      requires(!std::same_as<T, any_datagram_socket> && datagram_socket<T>)
   any_datagram_socket(T object) // NOLINT(*-explicit-constructor)
      : object_(std::make_unique<Model<T>>(std::move(object)))
   {
   }

   error_code open(const UdpEndpoint& endpoint) { return object_->open(endpoint); }
   IoTask<> wait_readable() { return object_->wait_readable(); }
   int native_handle() const noexcept { return object_->native_handle(); }
   void cancel() { object_->cancel(); }
   void close() { object_->close(); }

private:
   std::unique_ptr<Base> object_;
};

// =================================================================================================

/**
 * An event loop: static functions that each take a \c context_arg, which says what they run on --
 * an executor, or a reference to a context.
 *
 * \c delay() yields no error once \p deadline has passed, and \c errors::canceled when its stop
 * token is triggered before that.
 */
template <typename T>
concept io_backend = requires {
   typename T::context_arg;
   requires requires(const typename T::context_arg& arg, std::string text,
                     std::chrono::steady_clock::time_point deadline) {
      { T::get_executor(arg) } -> std::convertible_to<Executor>;
      { T::make_strand(arg) } -> std::convertible_to<Executor>;
      { T::make_transport(arg) } -> std::convertible_to<any_transport>;
      { T::make_acceptor(arg) } -> std::convertible_to<any_acceptor>;
      { T::make_datagram_socket(arg) } -> std::convertible_to<any_datagram_socket>;
      { T::resolve(arg, text, text) } -> std::convertible_to<IoTask<std::vector<TcpEndpoint>>>;
      { T::delay(arg, deadline) } -> std::convertible_to<IoTask<>>;
   };
};

/**
 * A type-erased \c io_backend, bound to the \c context_arg its functions take, which it holds. If
 * that is a reference, what it refers to must outlive this.
 *
 * It is cheap to copy, and copies share what they hold. That is what nativepg's is not, where the
 * pool owns it and the connections point to it: here, a session may outlive the client that made
 * it.
 */
class bound_io_backend
{
   struct Base
   {
      virtual ~Base() = default;
      virtual Executor get_executor() const = 0;
      virtual Executor make_strand() const = 0;
      virtual any_transport make_transport() const = 0;
      virtual any_acceptor make_acceptor() const = 0;
      virtual any_datagram_socket make_datagram_socket() const = 0;
      virtual IoTask<std::vector<TcpEndpoint>> resolve(std::string host,
                                                       std::string port) const = 0;
      virtual IoTask<> delay(std::chrono::steady_clock::time_point deadline) const = 0;
   };

   template <io_backend T>
   struct Model final : Base
   {
      explicit Model(typename T::context_arg arg) : arg_(std::move(arg)) {}

      Executor get_executor() const override { return T::get_executor(arg_); }
      Executor make_strand() const override { return T::make_strand(arg_); }
      any_transport make_transport() const override { return T::make_transport(arg_); }
      any_acceptor make_acceptor() const override { return T::make_acceptor(arg_); }
      any_datagram_socket make_datagram_socket() const override
      {
         return T::make_datagram_socket(arg_);
      }
      IoTask<std::vector<TcpEndpoint>> resolve(std::string host, std::string port) const override
      {
         return T::resolve(arg_, std::move(host), std::move(port));
      }
      IoTask<> delay(std::chrono::steady_clock::time_point deadline) const override
      {
         return T::delay(arg_, deadline);
      }

      T::context_arg arg_;
   };

public:
   /// The event loop \c T, on the context that \p arg says.
   template <io_backend T>
   bound_io_backend(T, typename T::context_arg arg)
      : object_(std::make_shared<const Model<T>>(std::move(arg)))
   {
   }

   /// What everything runs on that does not say otherwise.
   Executor get_executor() const { return object_->get_executor(); }

   /// A new strand on the event loop, not on get_executor(), which may be a strand itself.
   Executor make_strand() const { return object_->make_strand(); }

   any_transport make_transport() const { return object_->make_transport(); }
   any_acceptor make_acceptor() const { return object_->make_acceptor(); }
   any_datagram_socket make_datagram_socket() const { return object_->make_datagram_socket(); }

   /// What \p host and \p port, a number, resolve to.
   IoTask<std::vector<TcpEndpoint>> resolve(std::string host, std::string port) const
   {
      return object_->resolve(std::move(host), std::move(port));
   }

   IoTask<> delay(std::chrono::steady_clock::time_point deadline) const
   {
      return object_->delay(deadline);
   }

private:
   std::shared_ptr<const Base> object_;
};

/// The backend for corosio: \p executor is one of a \c corosio::io_context, or a strand on it.
bound_io_backend make_corosio_backend(Executor executor);

/**
 * The backend of the contexts that are not corosio's, as a service of theirs: the bridge to Asio
 * registers one on the capy::execution_context of an Asio context, see ext/asio/io_backend.hpp.
 * It is looked up under this type, which a provider names as its \c key_type.
 */
class io_backend_provider : public capy::execution_context::service
{
public:
   using key_type = io_backend_provider;

   /// The backend, bound to \p executor, which is one of this context's, or a strand on it.
   virtual bound_io_backend bind(Executor executor) const = 0;

protected:
   void shutdown() override {}
};

/**
 * The backend of the context that \p executor belongs to: what its \c io_backend_provider binds,
 * or corosio's for a \c corosio::io_context. This is what a client or a server that is given an
 * executor uses, and whatever waits or makes a strand without being given a backend.
 *
 * \throws std::invalid_argument for any other context.
 */
bound_io_backend backend_of(Executor executor);

// =================================================================================================

} // namespace anyhttp::inline corosio

#endif // ANYHTTP_COROSIO
