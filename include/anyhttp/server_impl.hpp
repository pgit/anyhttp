#pragma once
#include "reader_impl.hpp"
#include "server.hpp"
#include "session.hpp"
#include "writer_impl.hpp"

#include "net.hpp"

#include <memory>
#include <set>

namespace anyhttp
{
class Session;
}

//
// The QUIC half of the server, behind anyhttp/quic/backend.hpp: it owns the UDP socket and
// everything QUIC, so that nothing of ngtcp2/nghttp3 reaches this header.
//
namespace anyhttp::quic
{
class QuicServer;
}

namespace anyhttp::server
{

// =================================================================================================

class Request::Impl : public Reader::Impl
{
public:
   Impl() noexcept;
   virtual ~Impl();

   //
   // The request line, as it arrived. A request has no status code -- that is the other half of
   // the exchange, on client::Response::Impl.
   //
   virtual std::string_view method() const noexcept = 0;
   virtual boost::url_view url() const = 0;
   virtual const Fields& fields() const = 0;
};

// -------------------------------------------------------------------------------------------------

class Response::Impl : public Writer::Impl
{
public:
   Impl() noexcept;
   virtual ~Impl();

   virtual void async_submit(StatusHandler&& handler, unsigned int status_code,
                             const Fields& fields) = 0;

   /// async_submit() as a coroutine, see Reader::Impl::read_some().
   virtual IoTask<> submit(unsigned int status_code, Fields fields)
   {
      co_return co_await initiate<Status>([&](StatusHandler handler) { //
         async_submit(std::move(handler), status_code, fields);
      });
   }
};

// =================================================================================================

class Server::Impl : public std::enable_shared_from_this<Server::Impl>
{
public:
   Impl(IoBackend backend, Config config);
   ~Impl();

   /// For log lines that belong to no connection, see anyhttp::log_prefix().
   std::string log_prefix() const { return anyhttp::log_prefix(Role::server); }

   void start();
   void destroy();

   /// Destroys \p self and stops the request handlers right away, and returns what waits until
   /// all of it is over, see Server::join(). Nothing to wait for without a server.
   static Task<void> join(std::shared_ptr<Impl> self);

   /// What the server runs that ends when it is destroyed: the accept and receive loops, which
   /// wait for their connections, and the QUIC sessions.
   Scope& loops() noexcept { return loops_; }

   /// The request handlers and QUIC connection handlers, which join() stops.
   Scope& handlers() noexcept { return handlers_; }

   bool listen_tcp();

   const Config& config() const { return config_; }
   Executor get_executor() const noexcept { return executor_; }

   /// What makes the sockets, timers and strands of the server and its sessions.
   const IoBackend& backend() const noexcept { return backend_; }

   //
   // The TLS context used for every TCP connection, see make_tls_server_context().
   //
   TlsContext& tls_context() noexcept { return tls_context_; }

   //
   // The "Alt-Svc" field value pointing at this server's HTTP/3 endpoint, put into every response
   // sent over HTTP/1.1 and HTTP/2, see Config::alt_svc_max_age. Empty when there is nothing to
   // advertise, which is also what HTTP/3 sessions see -- they are already there.
   //
   const std::string& alt_svc() const noexcept { return alt_svc_; }

   Task<void> tcp_accept_loop();
   /// Serves \p socket on \p executor, which is the connection's strand with Config::use_strand.
   Task<void> handle_connection(Executor executor, TcpSocket socket);

   TcpEndpoint local_endpoint() const { return io::local_endpoint(acceptor_); }

   void on_request(RequestHandler&& handler) noexcept { request_handler_ = std::move(handler); }

   /// Registers plain QUIC streams for an ALPN, see Server::on_quic().
   void on_quic(quic::Config config, quic::ConnectionHandler handler);
   const RequestHandler& request_handler() const noexcept { return request_handler_; }

   //
   // Session registry, shared by all three protocols: every session is destroyed from here when
   // the server goes away. Adding fails once destroy() has swept the registry -- a session
   // registered after that sweep would never be torn down -- and the caller has to destroy the
   // session itself.
   //
   [[nodiscard]] bool add_session(std::shared_ptr<Session::Impl> session);
   void remove_session(const std::shared_ptr<Session::Impl>& session);

private:
   static Task<void> joined(std::shared_ptr<Impl> self);

   Config config_;

   IoBackend backend_;
   Executor executor_;
   TlsContext tls_context_;

   //
   // The acceptor gets its own executor, a strand with Config::use_strand: tcp_accept_loop() runs
   // on it, and destroy() stops the loop through it, so the two never touch the acceptor
   // concurrently. The loop closes the acceptor itself, see destroy().
   //
   Executor accept_executor_;
   TcpAcceptor acceptor_;
   bool accept_stopped_ = false; ///< set by destroy(), on accept_executor_

   //
   // Every coroutine the server starts is counted in one of these, so that join() can wait for
   // them: they join on accept_executor_, which is a strand where one is needed.
   //
   Scope loops_;
   Scope handlers_;
   std::string alt_svc_;

   std::mutex session_mutex_;
   std::set<std::shared_ptr<Session::Impl>> sessions_;

   std::shared_ptr<quic::QuicServer> quic_;

   RequestHandler request_handler_;
   bool destroyed_ = false;
};

// =================================================================================================

} // namespace anyhttp::server