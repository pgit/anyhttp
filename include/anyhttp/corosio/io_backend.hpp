#pragma once

//
// The backend for corosio, see anyhttp/io_backend.hpp: its sockets, its resolver and its timers.
// After nativepg's corosio_io_backend.hpp.
//

#include "anyhttp/io_backend.hpp"

#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/udp_socket.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace anyhttp::inline corosio
{

// =================================================================================================

class corosio_transport
{
public:
   explicit corosio_transport(capy::execution_context& context) : socket_(context) {}
   explicit corosio_transport(boost::corosio::tcp_socket socket) : socket_(std::move(socket)) {}

   template <capy::MutableBufferSequence Buffers>
   auto read_some(const Buffers& buffers)
   {
      return socket_.read_some(buffers);
   }

   template <capy::ConstBufferSequence Buffers>
   auto write_some(const Buffers& buffers)
   {
      return socket_.write_some(buffers);
   }

   IoTask<> connect(TcpEndpoint remote, std::optional<TcpEndpoint> local);
   IoTask<> wait_readable();

   int native_handle() const noexcept { return socket_.native_handle(); }
   void cancel() { socket_.cancel(); }
   void close() { socket_.close(); }

private:
   boost::corosio::tcp_socket socket_;
};

// -------------------------------------------------------------------------------------------------

class corosio_acceptor
{
public:
   explicit corosio_acceptor(capy::execution_context& context)
      : context_(&context), acceptor_(context)
   {
   }

   void listen(const TcpEndpoint& endpoint, listen_options options);
   IoTask<any_transport> accept();

   int native_handle() const noexcept { return acceptor_.native_handle(); }
   void cancel() { acceptor_.cancel(); }
   void close() { acceptor_.close(); }

private:
   capy::execution_context* context_;
   boost::corosio::tcp_acceptor acceptor_;
};

// -------------------------------------------------------------------------------------------------

class corosio_datagram_socket
{
public:
   explicit corosio_datagram_socket(capy::execution_context& context) : socket_(context) {}

   error_code open(const UdpEndpoint& endpoint);
   IoTask<> wait_readable();

   int native_handle() const noexcept { return socket_.native_handle(); }
   void cancel() { socket_.cancel(); }
   void close() { socket_.close(); }

private:
   boost::corosio::udp_socket socket_;
};

// -------------------------------------------------------------------------------------------------

struct corosio_io_backend
{
   /// An executor rather than its context, as nativepg has it: anyhttp starts coroutines by itself,
   /// and they run where the client or the server has been told to, which may be a strand.
   using context_arg = Executor;

   static Executor get_executor(const Executor& executor) { return executor; }
   static Executor make_strand(const Executor& executor)
   {
      return detail::corosio_strand(executor);
   }

   static corosio_transport make_transport(const Executor& executor)
   {
      return corosio_transport(executor.context());
   }
   static corosio_acceptor make_acceptor(const Executor& executor)
   {
      return corosio_acceptor(executor.context());
   }
   static corosio_datagram_socket make_datagram_socket(const Executor& executor)
   {
      return corosio_datagram_socket(executor.context());
   }

   static IoTask<std::vector<TcpEndpoint>> resolve(Executor executor, std::string host,
                                                   std::string port);
   static IoTask<> delay(const Executor& executor, std::chrono::steady_clock::time_point deadline);
};

static_assert(transport<corosio_transport> && !secure_transport<corosio_transport>);
static_assert(io_backend<corosio_io_backend>);

// =================================================================================================

} // namespace anyhttp::inline corosio
