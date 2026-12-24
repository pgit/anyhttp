// Copyright (c) 2026 Peter Eisenlohr
// SPDX-License-Identifier: BSL-1.0

//
// The event loop of Asio, as an io_backend (anyhttp/io_backend.hpp): its sockets, its resolver, its
// timers and its strands, so that a client or a server runs on an Asio context with no other event
// loop. After nativepg's asio_io_backend.hpp, https://github.com/anarthal/nativepg/pull/157.
//
// TLS is corosio's here as well, which runs on any transport.
//
#pragma once

// The bridge is for the COROSIO build, whose runtime it adapts Asio to: on ASIO, this is empty.
#include "anyhttp/config.hpp"

#if ANYHTTP_COROSIO

#include "anyhttp/ext/asio/executor.hpp"
#include "anyhttp/ext/asio/use_capy.hpp"
#include "anyhttp/io_backend.hpp"
#include "anyhttp/runtime.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/detail/socket_option.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/execution/context.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <boost/asio/query.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/system/error_code.hpp>

#include <array>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <sys/socket.h>

namespace anyhttp::inline corosio
{

/// @cond
namespace detail
{

// =================================================================================================
// Addresses and buffers, from corosio's and capy's types to Asio's and back
// =================================================================================================

inline boost::asio::ip::address to_asio(const IpAddress& address)
{
   if (address.is_v4())
      return boost::asio::ip::address_v4(address.to_v4().to_bytes());
   const auto v6 = address.to_v6();
   return boost::asio::ip::address_v6(v6.to_bytes(), v6.scope_id());
}

template <typename Protocol>
boost::asio::ip::basic_endpoint<Protocol> to_asio(const TcpEndpoint& endpoint)
{
   return {to_asio(endpoint.address()), endpoint.port()};
}

template <typename Protocol>
TcpEndpoint from_asio(const boost::asio::ip::basic_endpoint<Protocol>& endpoint)
{
   const auto address = endpoint.address();
   if (address.is_v4())
      return {boost::corosio::ipv4_address(address.to_v4().to_bytes()), endpoint.port()};
   const auto v6 = address.to_v6();
   return {boost::corosio::ipv6_address(v6.to_bytes(), v6.scope_id()), endpoint.port()};
}

/**
 * A sequence of capy's buffers, as Asio's: the first 16 that are not empty, which is about what a
 * read or a write takes at a time anyway. It holds them, as the operation that it is given to
 * keeps a copy, and is awaited after read_some() or write_some() has returned.
 */
template <typename Buffer, typename CapyBuffer>
class asio_buffers
{
public:
   template <typename Buffers>
   explicit asio_buffers(const Buffers& buffers)
   {
      for (auto it = capy::buffer_sequence_begin(buffers), end = capy::buffer_sequence_end(buffers);
           it != end && size_ < buffers_.size(); ++it)
      {
         const CapyBuffer buffer = *it;
         if (buffer.size() != 0)
            buffers_[size_++] = Buffer(buffer.data(), buffer.size());
      }
   }

   const Buffer* begin() const noexcept { return buffers_.data(); }
   const Buffer* end() const noexcept { return buffers_.data() + size_; }

private:
   std::array<Buffer, 16> buffers_{};
   std::size_t size_ = 0;
};

/**
 * The executor of the context itself, for what \p executor runs on, which may be a strand on it:
 * that of an io_context or a thread_pool, unwrapping strands, or else \p executor. Asio's contexts
 * are not polymorphic, so it is told by the type of the executor.
 */
inline boost::asio::any_io_executor context_executor(const boost::asio::any_io_executor& executor)
{
   using io_executor = boost::asio::io_context::executor_type;
   using pool_executor = boost::asio::thread_pool::executor_type;
   if (const auto* inner = executor.target<io_executor>())
      return inner->context().get_executor();
   if (const auto* inner = executor.target<pool_executor>())
      return inner->context().get_executor();
   if (const auto* strand = executor.target<boost::asio::strand<io_executor>>())
      return context_executor(strand->get_inner_executor());
   if (const auto* strand = executor.target<boost::asio::strand<boost::asio::any_io_executor>>())
      return context_executor(strand->get_inner_executor());
   return executor;
}

/**
 * A read or a write of asio_transport that, once one in its direction has failed, fails at once
 * with the same error, for a stream socket does not recover. A cancellation is no failure, and is
 * not kept.
 *
 * This works around a bug of Asio before 1.40 (Boost 1.93): it has the socket that a read or a
 * write fails on as though it had nothing left to give in that direction, and the next operation
 * wait for epoll to say otherwise, which it never does for a socket that is closed: that operation
 * never completes. Asio 1.40's history has "Fixed a hang, when using epoll, in subsequent
 * operations on a stream socket after a send or receive fails or reaches end of file", see
 * https://www.boost.org/doc/libs/latest/doc/html/boost_asio/history.html. Remove this once anyhttp
 * needs Boost 1.93 or later.
 */
template <typename Awaitable>
class failed_once
{
public:
   failed_once(error_code& error, Awaitable awaitable) : error_(error)
   {
      if (!error_)
         awaitable_.emplace(std::move(awaitable));
   }

   bool await_ready() const noexcept { return !awaitable_; }

   std::coroutine_handle<> await_suspend(std::coroutine_handle<> h,
                                         const boost::capy::await_context* env)
   {
      return awaitable_->await_suspend(h, env);
   }

   results<std::size_t> await_resume()
   {
      if (!awaitable_)
         return {error_, 0};
      auto result = awaitable_->await_resume();
      if (const auto& ec = std::get<0>(result); ec && ec != errors::canceled)
         error_ = ec;
      return result;
   }

private:
   error_code& error_;
   std::optional<Awaitable> awaitable_;
};

} // namespace detail
/// @endcond

// =================================================================================================

/// A TCP socket of Asio's, as a transport. It is non-blocking, as corosio's are, for what anyhttp
/// does on the file descriptor itself.
class asio_transport
{
public:
   using socket_type = boost::asio::ip::tcp::socket;

   explicit asio_transport(const boost::asio::any_io_executor& executor) : socket_(executor) {}
   explicit asio_transport(socket_type socket) : socket_(std::move(socket)) {}

   template <capy::MutableBufferSequence Buffers>
   auto read_some(const Buffers& buffers)
   {
      return detail::failed_once(
         read_error_,
         socket_.async_read_some(
            detail::asio_buffers<boost::asio::mutable_buffer, capy::mutable_buffer>(buffers),
            detail::use_capy));
   }

   template <capy::ConstBufferSequence Buffers>
   auto write_some(const Buffers& buffers)
   {
      return detail::failed_once(
         write_error_,
         socket_.async_write_some(
            detail::asio_buffers<boost::asio::const_buffer, capy::const_buffer>(buffers),
            detail::use_capy));
   }

   IoTask<> connect(TcpEndpoint remote, std::optional<TcpEndpoint> local)
   {
      boost::system::error_code ec;
      socket_.close(ec);
      read_error_ = write_error_ = {};
      const auto endpoint = detail::to_asio<boost::asio::ip::tcp>(remote);
      if (socket_.open(endpoint.protocol(), ec); !ec)
         socket_.non_blocking(true, ec);
      if (!ec && local)
      {
         if (local->port() != 0)
            socket_.set_option(boost::asio::socket_base::reuse_address(true), ec);
         if (!ec)
            socket_.bind(detail::to_asio<boost::asio::ip::tcp>(*local), ec);
      }
      if (ec)
         co_return std::tuple{detail::from_asio(ec)};
      co_return co_await socket_.async_connect(endpoint, detail::use_capy);
   }

   IoTask<> wait_readable()
   {
      co_return co_await socket_.async_wait(socket_type::wait_read, detail::use_capy);
   }

   int native_handle() const noexcept { return const_cast<socket_type&>(socket_).native_handle(); }

   void cancel()
   {
      boost::system::error_code ignored;
      socket_.cancel(ignored);
   }

   void close()
   {
      boost::system::error_code ignored;
      socket_.close(ignored);
   }

private:
   socket_type socket_;
   // The error that a read or a write has failed with, which the next ones fail with as well.
   error_code read_error_, write_error_;
};

// -------------------------------------------------------------------------------------------------

class asio_acceptor
{
public:
   explicit asio_acceptor(const boost::asio::any_io_executor& executor)
      : executor_(executor), acceptor_(executor)
   {
   }

   void listen(const TcpEndpoint& endpoint, listen_options options)
   {
      using reuse_port = boost::asio::detail::socket_option::boolean<SOL_SOCKET, SO_REUSEPORT>;

      const auto local = detail::to_asio<boost::asio::ip::tcp>(endpoint);
      acceptor_.open(local.protocol());
      acceptor_.set_option(boost::asio::socket_base::reuse_address(true));
      if (options.reuse_port)
         acceptor_.set_option(reuse_port(true));

      // Accept IPv4 clients on an IPv6 listener, too, or not, see corosio's.
      if (local.protocol() == boost::asio::ip::tcp::v6())
      {
         boost::system::error_code ignored;
         acceptor_.set_option(boost::asio::ip::v6_only(!options.dual_stack), ignored);
      }

      acceptor_.bind(local);
      acceptor_.listen();
   }

   IoTask<any_transport> accept()
   {
      asio_transport::socket_type socket(executor_);
      auto [ec] = co_await acceptor_.async_accept(socket, detail::use_capy);
      if (!ec)
      {
         boost::system::error_code failed;
         socket.non_blocking(true, failed);
         ec = detail::from_asio(failed);
      }
      if (ec)
         co_return std::tuple{ec, any_transport{}};
      co_return std::tuple{ec, any_transport(asio_transport(std::move(socket)))};
   }

   int native_handle() const noexcept
   {
      return const_cast<boost::asio::ip::tcp::acceptor&>(acceptor_).native_handle();
   }

   void cancel()
   {
      boost::system::error_code ignored;
      acceptor_.cancel(ignored);
   }

   void close()
   {
      boost::system::error_code ignored;
      acceptor_.close(ignored);
   }

private:
   boost::asio::any_io_executor executor_;
   boost::asio::ip::tcp::acceptor acceptor_;
};

// -------------------------------------------------------------------------------------------------

/// A UDP socket of Asio's, for QUIC, which sends and receives on the file descriptor itself: it is
/// only opened here, and non-blocking.
class asio_datagram_socket
{
public:
   using socket_type = boost::asio::ip::udp::socket;

   explicit asio_datagram_socket(const boost::asio::any_io_executor& executor) : socket_(executor)
   {
   }

   error_code open(const UdpEndpoint& endpoint)
   {
      boost::system::error_code ec;
      if (socket_.open(detail::to_asio<boost::asio::ip::udp>(endpoint).protocol(), ec); !ec)
         socket_.non_blocking(true, ec);
      return detail::from_asio(ec);
   }

   IoTask<> wait_readable()
   {
      co_return co_await socket_.async_wait(socket_type::wait_read, detail::use_capy);
   }

   int native_handle() const noexcept { return const_cast<socket_type&>(socket_).native_handle(); }

   void cancel()
   {
      boost::system::error_code ignored;
      socket_.cancel(ignored);
   }

   void close()
   {
      boost::system::error_code ignored;
      socket_.close(ignored);
   }

private:
   socket_type socket_;
};

// -------------------------------------------------------------------------------------------------

struct asio_io_backend
{
   /**
    * Where coroutines run, as nativepg has it, and where the I/O objects are: the context's own
    * executor, which the strands are made on, too. The first may be a strand on the second.
    */
   struct context_arg
   {
      Executor executor;
      boost::asio::any_io_executor io_executor;
   };

   static Executor get_executor(const context_arg& arg) { return arg.executor; }

   static Executor make_strand(const context_arg& arg)
   {
      return Executor(asio_executor(boost::asio::make_strand(arg.io_executor)));
   }

   static asio_transport make_transport(const context_arg& arg)
   {
      return asio_transport(arg.io_executor);
   }
   static asio_acceptor make_acceptor(const context_arg& arg)
   {
      return asio_acceptor(arg.io_executor);
   }
   static asio_datagram_socket make_datagram_socket(const context_arg& arg)
   {
      return asio_datagram_socket(arg.io_executor);
   }

   /// The errors of getaddrinfo() map onto generic ones, as with corosio's resolver.
   static IoTask<std::vector<TcpEndpoint>> resolve(context_arg arg, std::string host,
                                                   std::string port)
   {
      boost::asio::ip::tcp::resolver resolver(arg.io_executor);
      auto [ec, results] = co_await resolver.async_resolve(
         host, port, boost::asio::ip::resolver_base::numeric_service, detail::use_capy);

      std::vector<TcpEndpoint> endpoints;
      for (const auto& entry : results)
         endpoints.push_back(detail::from_asio(entry.endpoint()));
      co_return std::tuple{ec, std::move(endpoints)};
   }

   static IoTask<> delay(context_arg arg, std::chrono::steady_clock::time_point deadline)
   {
      boost::asio::steady_timer timer(arg.io_executor, deadline);
      co_return co_await timer.async_wait(detail::use_capy);
   }
};

static_assert(transport<asio_transport> && !secure_transport<asio_transport>);
static_assert(acceptor<asio_acceptor>);
static_assert(datagram_socket<asio_datagram_socket>);
static_assert(io_backend<asio_io_backend>);

// -------------------------------------------------------------------------------------------------

/**
 * The backend for Asio. \p executor is what the client or server runs on: a strand, if the context
 * runs on several threads and the connections share one. The sockets, timers and new strands are
 * on the context it belongs to.
 *
 * This is for passing the backend along, as nativepg does. The context of an asio_executor has it
 * already, see backend_of(), so that a client or a server made with an asio_executor runs on Asio
 * as well.
 */
inline bound_io_backend make_asio_backend(boost::asio::any_io_executor executor)
{
   auto io_executor = detail::context_executor(executor);
   return bound_io_backend(asio_io_backend{},
                           {Executor(asio_executor(std::move(executor))), std::move(io_executor)});
}

/// @cond
namespace detail
{
/// What backend_of() finds on the context of an asio_executor.
class asio_backend_provider final : public io_backend_provider
{
public:
   explicit asio_backend_provider(capy::execution_context& context)
      : io_executor_(context.target<asio_context_service>()->io_executor())
   {
   }

   bound_io_backend bind(Executor executor) const override
   {
      return bound_io_backend(asio_io_backend{}, {std::move(executor), io_executor_});
   }

private:
   boost::asio::any_io_executor io_executor_;
};

inline void asio_context_service::provide_backend(const boost::asio::any_io_executor& executor)
{
   {
      const std::lock_guard lock(mutex_);
      if (io_executor_)
         return;
      io_executor_ = context_executor(executor);
   }
   use_service<asio_backend_provider>();
}
} // namespace detail
/// @endcond

} // namespace anyhttp::inline corosio

#endif // ANYHTTP_COROSIO
