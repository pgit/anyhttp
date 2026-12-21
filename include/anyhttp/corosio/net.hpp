#pragma once

//
// The network half of the runtime layer, see anyhttp/net.hpp.
//
// The sessions are templates over the stream they run on, and there are two of those: a plain
// TCP socket and a TLS stream on top of one. Beyond reading and writing, a session needs two more
// things from its stream: the underlying socket, to shut it down or close it, and whether it is
// encrypted (which tells h2 from h2c). They are reached through stream_traits. Ending the stream
// itself, which only TLS has to do, is async and comes as a free function, async_teardown().
//
// The sockets are those of an io_backend, type-erased, see anyhttp/io_backend.hpp. So nothing in
// here knows corosio's event loop, and what can be done on the native handle is done there. What is
// corosio's is TLS, which runs on any stream.
//

#include "anyhttp/common.hpp"
#include "anyhttp/io_backend.hpp"
#include "anyhttp/runtime.hpp"

#include <boost/capy/buffers.hpp>
#include <boost/capy/buffers/asio.hpp>
#include <boost/capy/ex/async_waker.hpp>
#include <boost/capy/io/write.hpp>

#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/ip_address.hpp>
#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/tls_context.hpp>

// the buffer vocabulary of the generic and protocol code stays Boost.Asio's
#include <boost/asio/buffer.hpp>

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <sys/socket.h>

namespace anyhttp::inline corosio
{

// =================================================================================================

using TcpSocket = any_transport;
using TcpAcceptor = any_acceptor;
using TlsContext = boost::corosio::tls_context;
using UdpSocket = any_datagram_socket;

/**
 * TLS over a TCP socket. corosio's TLS stream erases the type of what it runs on, so it can not
 * hand the socket back for a shutdown or for its peer's address. This keeps the socket next to
 * it, on the heap, so that it stays where the TLS stream points to when this is moved.
 *
 * It is a transport itself, a secure one: all of that but reading, writing and teardown() is the
 * socket's. Sessions run on it directly, see ANYHTTP_SERVER_STREAMS.
 */
class TlsStream
{
public:
   TlsStream(TcpSocket&& socket, const TlsContext& context)
      : socket_(std::make_unique<TcpSocket>(std::move(socket))), tls_(socket_.get(), context)
   {
   }

   template <typename MutableBufferSequence>
   auto read_some(const MutableBufferSequence& buffers)
   {
      return tls_.read_some(buffers);
   }

   /**
    * corosio's TLS stream encrypts only the first buffer of a sequence, into a record of its own
    * that it sends right away. A response head is a dozen small buffers, and would go out as as
    * many records and send() calls. This copies small buffers into one first, as Boost.Asio's TLS
    * stream does: a single buffer, or a first one that would fill the copy, goes out as it is.
    *
    * The copy is a member, not on the stack as with Asio: corosio retries the encryption from it
    * after it has waited for the socket.
    */
   template <typename ConstBufferSequence>
   auto write_some(const ConstBufferSequence& buffers)
   {
      return tls_.write_some(linearize(buffers));
   }

   /// Sends the "close_notify" and waits for the peer's.
   IoTask<> teardown() { co_return co_await tls_.shutdown(); }

   IoTask<> connect(const TcpEndpoint& remote, const std::optional<TcpEndpoint>& local)
   {
      return socket_->connect(remote, local);
   }
   IoTask<> wait_readable() { return socket_->wait_readable(); }
   int native_handle() const noexcept { return socket_->native_handle(); }
   void cancel() { socket_->cancel(); }
   void close() { socket_->close(); }

   TcpSocket& socket() noexcept { return *socket_; }
   boost::corosio::openssl_stream& tls() noexcept { return tls_; }

private:
   /// The most a TLS record holds: anything that does not fill one is worth a copy.
   static constexpr size_t linearize_size = 16384;

   template <typename ConstBufferSequence>
   capy::const_buffer linearize(const ConstBufferSequence& buffers)
   {
      size_t used = 0;
      for (auto it = capy::buffer_sequence_begin(buffers), end = capy::buffer_sequence_end(buffers);
           it != end && used < linearize_size;)
      {
         capy::const_buffer buffer = *it++;
         if (buffer.size() == 0)
            continue;
         if (used == 0 && (it == end || buffer.size() >= linearize_size))
            return buffer;
         if (!linearized_)
            linearized_ = std::make_unique<std::byte[]>(linearize_size);
         const auto n = std::min(buffer.size(), linearize_size - used);
         std::memcpy(linearized_.get() + used, buffer.data(), n);
         used += n;
      }
      return {linearized_.get(), used};
   }

   std::unique_ptr<TcpSocket> socket_;
   boost::corosio::openssl_stream tls_;
   std::unique_ptr<std::byte[]> linearized_;
};

static_assert(secure_transport<TlsStream>);

/// A session over TLS runs on the TlsStream itself, not on a TcpSocket around it: that would be
/// one more type-erased call on every read and write, below the session and above openssl_stream.
#define ANYHTTP_SERVER_STREAMS(X) X(::anyhttp::TcpSocket) X(::anyhttp::TlsStream)
#define ANYHTTP_CLIENT_STREAMS(X) X(::anyhttp::TcpSocket) X(::anyhttp::TlsStream)

// -------------------------------------------------------------------------------------------------

//
// I/O on the streams the sessions run on, yielding a tuple:
//
//    auto [ec, n] = co_await io::read_some(stream, buffer);
//
// The sessions speak Asio's buffers, which these take, and convert to capy's.
//
namespace io
{

template <typename Stream>
auto read_some(Stream& stream, boost::asio::mutable_buffer buffer)
{
   return stream.read_some(capy::mutable_buffer(buffer.data(), buffer.size()));
}

/// Writes all of \p buffers, unless an error comes first: <tt>(error_code, size_t)</tt>.
template <typename Stream, typename ConstBufferSequence>
auto write(Stream& stream, const ConstBufferSequence& buffers)
{
   return capy::write(stream, capy::from_asio(buffers));
}

/// Peeks at what has arrived on \p socket, without taking it, on the native handle.
template <typename Socket>
IoTask<size_t> peek(Socket& socket, boost::asio::mutable_buffer buffer)
{
   for (;;)
   {
      if (auto [ec] = co_await socket.wait_readable(); ec)
         co_return std::tuple{ec, size_t{0}};

      auto n = ::recv(socket.native_handle(), buffer.data(), buffer.size(), MSG_PEEK);
      if (n > 0)
         co_return std::tuple{error_code{}, static_cast<size_t>(n)};
      if (n == 0)
         co_return std::tuple{errors::eof, size_t{0}};
      if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
         co_return std::tuple{last_error(), size_t{0}};
   }
}

/// Receives a datagram into \p buffer, on a connected datagram socket. One may be empty.
template <typename Socket>
IoTask<size_t> receive(Socket& socket, boost::asio::mutable_buffer buffer)
{
   for (;;)
   {
      if (auto [ec] = co_await socket.wait_readable(); ec)
         co_return std::tuple{ec, size_t{0}};

      auto n = ::recv(socket.native_handle(), buffer.data(), buffer.size(), MSG_DONTWAIT);
      if (n >= 0)
         co_return std::tuple{error_code{}, static_cast<size_t>(n)};
      if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
         co_return std::tuple{last_error(), size_t{0}};
   }
}

/// Waits until \p socket has something to read, for a caller that reads it by hand.
template <typename Socket>
IoTask<> wait_readable(Socket& socket)
{
   return socket.wait_readable();
}

} // namespace io

// -------------------------------------------------------------------------------------------------

template <typename Stream>
struct stream_traits;

template <>
struct stream_traits<TcpSocket>
{
   static TcpSocket& get_socket(TcpSocket& stream) noexcept { return stream; }
   /// Whether \p stream is encrypted, which is what tells "h2" from "h2c".
   static bool is_tls(const TcpSocket& stream) noexcept { return stream.is_secure(); }
};

template <>
struct stream_traits<TlsStream>
{
   static TcpSocket& get_socket(TlsStream& stream) noexcept { return stream.socket(); }
   static bool is_tls(const TlsStream&) noexcept { return true; }
};

/// A stream tells no executor: it does not know the strand it is used on. The session factories
/// are given theirs.
template <typename Stream>
concept SocketStream = requires(Stream& stream) {
   { stream_traits<Stream>::get_socket(stream) } -> std::same_as<TcpSocket&>;
   { stream_traits<Stream>::is_tls(stream) } -> std::convertible_to<bool>;
};

template <SocketStream Stream>
TcpSocket& get_socket(Stream& stream) noexcept
{
   return stream_traits<Stream>::get_socket(stream);
}

template <SocketStream Stream>
bool is_tls(const Stream& stream) noexcept
{
   return stream_traits<Stream>::is_tls(stream);
}

// -------------------------------------------------------------------------------------------------

namespace io
{

enum class Shutdown
{
   receive,
   send,
   both
};

/// Shuts down one or both directions of the connection beneath \p stream.
template <SocketStream Stream>
error_code shutdown(Stream& stream, Shutdown what) noexcept
{
   if (::shutdown(get_socket(stream).native_handle(), what == Shutdown::receive ? SHUT_RD
                                                      : what == Shutdown::send  ? SHUT_WR
                                                                                : SHUT_RDWR))
      return last_error();
   return {};
}

template <SocketStream Stream>
error_code cancel(Stream& stream) noexcept
{
   get_socket(stream).cancel();
   return {};
}

template <SocketStream Stream>
error_code close(Stream& stream) noexcept
{
   get_socket(stream).close();
   return {};
}

/// The peer of the socket \p handle, if it is connected.
std::optional<TcpEndpoint> remote_endpoint(int handle) noexcept;

/// The peer of \p stream, if it is connected.
template <SocketStream Stream>
std::optional<TcpEndpoint> remote_endpoint(Stream& stream) noexcept
{
   return io::remote_endpoint(get_socket(stream).native_handle());
}

/// What a session runs on, with \p stream in it: the stream itself.
template <SocketStream Stream>
Stream session_stream(Stream&& stream)
{
   return std::move(stream);
}

} // namespace io

// -------------------------------------------------------------------------------------------------

namespace detail
{
/// What \p stream ends with as a value, so that when_any() takes an error for an end as well.
template <typename Stream>
IoTask<error_code> teardown(Stream& stream)
{
   auto [ec] = co_await stream.teardown();
   co_return std::tuple{error_code{}, ec};
}
} // namespace detail

/// Sends the TLS "close_notify", waiting for the peer's for two seconds at most, on the timers of
/// \p backend.
template <SocketStream Stream>
Task<error_code> async_teardown(Stream& stream, IoBackend backend)
{
   if (!is_tls(stream))
      co_return error_code{};

   const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
   auto result = co_await capy::when_any(detail::teardown(stream), backend.delay(deadline));
   switch (result.index())
   {
   case 0:
      co_return std::get<0>(result);
   case 1:
      co_return std::get<1>(result);
   default:
      co_return capy::error::timeout;
   }
}

/// The same on the event loop the caller runs on.
template <SocketStream Stream>
Task<error_code> async_teardown(Stream& stream)
{
   const Executor executor = co_await capy::this_coro::executor;
   /**
    * Ends \p stream as far as the stream itself is concerned, which is something only TLS has: a
    * "close_notify", which tells the peer that the end of the data is the end of the data and not a
    * connection that was cut. Without it, everything the peer reads after the last response fails
    * as a truncated stream instead of ending cleanly. Streams that have nothing of their own to end
    * complete right away, and the FIN that the caller sends afterwards is the whole of it.
    *
    * The peer answers a "close_notify" with one of its own, and one that never does must not keep
    * the session around for good, so the wait for it is bounded: the connection is going away
    * either way. The timer for that is one of \p backend's.
    */
   co_return co_await async_teardown(stream, backend_of(executor));
}

static_assert(SocketStream<TcpSocket>);
static_assert(SocketStream<TlsStream>);

// -------------------------------------------------------------------------------------------------

/**
 * The server's TLS context, from the certificate chain and private key in the PEM files given.
 * ALPN offers \p protocols, and our order of preference wins over the client's, see
 * \c server::Config::tls_protocols; throws what server_alpn() does. It has no keylog, as corosio
 * does not expose its TLS library: a \p keylog_file is ignored, with a warning.
 */
TlsContext make_server_tls_context(const std::string& certificate_chain,
                                   const std::string& private_key,
                                   std::span<const Protocol> protocols,
                                   const std::string& keylog_file = {});

/**
 * A client's TLS context: TLS 1.2 and up, the server's certificate verified against \p ca_file as
 * \c client::Config::tls_ca_file describes -- or not at all, without \p verify. ALPN offers
 * "http/1.1", preceded by "h2" if that is what \p protocol asks for. Without a keylog, as the
 * server's. Throws if the CA certificates cannot be loaded.
 */
TlsContext make_client_tls_context(const std::string& ca_file, Protocol protocol,
                                   const std::string& keylog_file = {}, bool verify = true);

namespace io
{

inline TcpSocket make_socket(const IoBackend& backend) { return backend.make_transport(); }
inline TcpAcceptor make_acceptor(const IoBackend& backend) { return backend.make_acceptor(); }

/// On the event loop \p executor belongs to.
inline TcpSocket make_socket(const Executor& executor)
{
   return io::make_socket(backend_of(executor));
}
inline TcpAcceptor make_acceptor(const Executor& executor)
{
   return io::make_acceptor(backend_of(executor));
}

/**
 * Opens \p acceptor on \p endpoint and starts listening: with SO_REUSEADDR (and SO_REUSEPORT
 * if \p reuse_port), and on an IPv6 endpoint for IPv6 clients only, or with \p dual_stack for
 * IPv4 clients, too (if the system allows either). Throws what fails.
 */
inline void listen(TcpAcceptor& acceptor, const TcpEndpoint& endpoint, bool reuse_port = false,
                   bool dual_stack = false)
{
   acceptor.listen(endpoint, {.reuse_port = reuse_port, .dual_stack = dual_stack});
}

TcpEndpoint local_endpoint(const TcpAcceptor& acceptor);

inline void close(TcpAcceptor& acceptor) noexcept { acceptor.close(); }
inline void cancel(TcpAcceptor& acceptor) noexcept { acceptor.cancel(); }

/// A transport does not know what executor it is used on, see SocketStream.
inline IoTask<TcpSocket> accept(TcpAcceptor& acceptor, const Executor&)
{
   return acceptor.accept();
}

/// Accepts the next connection into \p socket: <tt>(error_code)</tt>.
inline IoTask<> accept(TcpAcceptor& acceptor, TcpSocket& socket)
{
   auto [ec, accepted] = co_await acceptor.accept();
   if (!ec)
      socket = std::move(accepted);
   co_return std::tuple{ec};
}

/// Turns off Nagle's algorithm, without which HTTP/2 is very slow (and the TLS handshake slower).
void no_delay(TcpSocket& socket);

/// The kernel's send and receive buffer sizes of \p socket, for the log.
std::pair<int, int> buffer_sizes(TcpSocket& socket);

/// Pins the send and receive buffer of \p socket, in bytes; either zero leaves that one alone.
/// A size set this way turns the kernel's autotuning off for that direction, which is the point:
/// it bounds how much a write can hand over before it has to wait for the peer. Not worth an
/// error -- the caller logs what it got with buffer_sizes() afterwards.
void set_buffer_sizes(TcpSocket& socket, int send, int receive);

/// Resolves \p host and \p port (a number): <tt>(error_code, endpoints)</tt>.
inline IoTask<std::vector<TcpEndpoint>> resolve(const IoBackend& backend, std::string host,
                                                std::string port)
{
   return backend.resolve(std::move(host), std::move(port));
}

/**
 * Connects \p socket to the first of \p endpoints that takes it: <tt>(error_code, endpoint)</tt>.
 * From \p local, as io::parse_address() has it, and \p port: with either, the socket is bound
 * before each attempt, to io::bind_address() and \p port, with SO_REUSEADDR for a port. Only the
 * endpoints of \p local's family are tried -- if none is, this fails with
 * \c errc::address_family_not_supported. A cancelled attempt is the last one.
 */
IoTask<TcpEndpoint> connect(TcpSocket& socket, std::vector<TcpEndpoint> endpoints,
                            std::optional<IpAddress> local = {}, uint16_t port = 0);

inline TlsStream make_tls_stream(TcpSocket&& socket, TlsContext& context)
{
   return TlsStream(std::move(socket), context);
}

/// corosio treats an address the way tls_set_peer_name() does.
inline void set_peer_name(TlsStream& stream, const std::string& host)
{
   stream.tls().set_hostname(host);
}

/// The TLS handshake, in the role given: <tt>(error_code)</tt>.
inline auto handshake(TlsStream& stream, Role role)
{
   return stream.tls().handshake(role == Role::server ? boost::corosio::tls_role::server
                                                      : boost::corosio::tls_role::client);
}

/// The protocol ALPN has agreed on, empty for none.
inline std::string_view alpn(TlsStream& stream) { return stream.tls().alpn_protocol(); }

/// What the TLS connection runs on, for the log. corosio exposes no SSL*, so that is not much.
std::string tls_info(TlsStream& stream);

/// Whether a read has failed because the TLS connection ended without a "close_notify".
inline bool is_truncated(const error_code& ec) { return ec == capy::error::stream_truncated; }

/// A UDP socket, not open yet.
inline UdpSocket make_udp_socket(const IoBackend& backend)
{
   return backend.make_datagram_socket();
}
/// On the event loop \p executor belongs to.
inline UdpSocket make_udp_socket(const Executor& executor)
{
   return io::make_udp_socket(backend_of(executor));
}

/// Opens \p socket for the address family of \p endpoint, non-blocking.
inline error_code open(UdpSocket& socket, const UdpEndpoint& endpoint)
{
   return socket.open(endpoint);
}

inline void cancel(UdpSocket& socket) noexcept { socket.cancel(); }
inline void close(UdpSocket& socket) noexcept { socket.close(); }

} // namespace io

// -------------------------------------------------------------------------------------------------

/**
 * capy's async_waker: notify() may come from any thread, and wakes up the waiter or is kept for
 * the next wait(), several of them as one. The waiter has to run on a strand, or on a context run
 * by one thread only.
 */
class Signal
{
public:
   explicit Signal(const Executor&) {}

   void notify() { waker_.wake(); }

   /// <tt>auto [ec] = co_await signal.wait();</tt>
   IoTask<> wait()
   {
      auto [ec] = co_await waker_.wait();
      co_return std::tuple{ec};
   }

private:
   capy::async_waker waker_;
};

// =================================================================================================

} // namespace anyhttp::inline corosio
