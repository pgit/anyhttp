#include "anyhttp/server_impl.hpp"

#include "anyhttp/detail/detect.hpp"
#include "anyhttp/formatter.hpp" // IWYU pragma: keep
#include "anyhttp/h1/backend.hpp"
#include "anyhttp/h2/backend.hpp"
#include "anyhttp/h3/backend.hpp"
#include "anyhttp/quic/backend.hpp"

#include <spdlog/logger.h>
#include <spdlog/spdlog.h>

#include <span>
#include <string_view>

using namespace std::chrono_literals;

namespace anyhttp::server
{

// =================================================================================================

#if 0
Request::Impl::Impl() noexcept { logd("\x1b[1;35mServer::Request: ctor\x1b[0m"); }
Request::Impl::~Impl() { logd("\x1b[35mServer::Request: dtor\x1b[0m"); }

Response::Impl::Impl() noexcept { logd("\x1b[1;35mServer::Response: ctor\x1b[0m"); }
Response::Impl::~Impl() { logd("\x1b[35mServer::Response: dtor\x1b[0m"); }
#else
Request::Impl::Impl() noexcept = default;
Request::Impl::~Impl() = default;

Response::Impl::Impl() noexcept = default;
Response::Impl::~Impl() = default;
#endif

// =================================================================================================

/**
 * Destroys \p session on its own executor. With Config::use_strand, that is a strand that may be
 * in the middle of something on another thread right now: closing the socket, say, or upgrading
 * to h2c. Right away if the caller is on it already.
 */
static void destroy_on_its_executor(const std::shared_ptr<Session::Impl>& session)
{
   dispatch_to(session->get_executor(), [session] { session->destroy(); });
}

// =================================================================================================

/// How many ports the server tries for TCP and UDP both, with Config::port 0, see Server::Impl().
static constexpr int max_udp_attempts = 10;

Server::Impl::Impl(IoBackend backend, Config config)
   : config_(std::move(config)), backend_(std::move(backend)), executor_(executor_of(backend_)),
     tls_context_(make_server_tls_context(config_.tls_certificate_chain, config_.tls_private_key,
                                          config_.tls_protocols, config_.tls_keylog_file)),
     accept_executor_(config_.use_strand ? new_strand(backend_) : executor_),
     acceptor_(io::make_acceptor(backend_)), loops_(accept_executor_), handlers_(accept_executor_)
{
   mlogi("ctor");

   //
   // HTTP/3 shares the endpoint the TCP acceptor is listening on, so it has to be set up after
   // listen_tcp(): with port=0 the actual port is only known once the acceptor is bound. The kernel
   // picks one that is free of TCP sockets, not of UDP ones, and a UDP socket on that port holds it
   // against us -- on any address, when we listen on a wildcard one. So take another port then, as
   // long as it is ours to pick.
   //
   TcpEndpoint tcp_ep;
   for (int attempt = 1;; ++attempt)
   {
      const bool dual_stack = listen_tcp();
      tcp_ep = io::local_endpoint(acceptor_);
      try
      {
         quic_ =
            quic::make_quic_server(*this, UdpEndpoint{tcp_ep.address(), tcp_ep.port()}, dual_stack);
         break;
      }
      catch (const system_error& ex)
      {
         if (config_.port != 0 || ex.code() != errc::address_in_use || attempt == max_udp_attempts)
            throw;
         mlogw("UDP port {} is taken, trying another one", tcp_ep.port());
         io::close(acceptor_);
      }
   }
   quic_->add_application("h3", h3::make_http3_application(*this));

   //
   // Advertise that endpoint to HTTP/1.1 and HTTP/2 clients, see Config::alt_svc_max_age. The
   // alt-authority carries the port alone: an empty host in one means the host of the origin
   // itself, which is exactly where HTTP/3 is, one transport over.
   //
   if (quic_ && config_.alt_svc_max_age > 0s)
   {
      alt_svc_ = std::format("h3=\":{}\"; ma={}", tcp_ep.port(), config_.alt_svc_max_age.count());
      mlogi("advertising '{}'", alt_svc_);
   }
}

void Server::Impl::on_quic(quic::Config config, quic::ConnectionHandler handler)
{
   if (config.alpn.empty() || config.alpn.size() > 255)
      throw std::invalid_argument(std::format("on_quic: invalid ALPN '{}'", config.alpn));
   mlogi("serving plain QUIC streams for ALPN '{}'", config.alpn);
   auto alpn = config.alpn;
   quic_->add_application(std::move(alpn), quic::make_stream_application(
                                              std::move(config), std::move(handler), handlers_));
}

// -------------------------------------------------------------------------------------------------

/**
 * A shared pointer is captured in the completion handler of the spawned tasks. This way, we
 * make sure it stays around long enough, even if the user has already deleted it.
 *
 * Most of the cleanup is done at the end of listen_loop(), which collects all the shared pointers.
 */
void Server::Impl::start()
{
   //
   // On the acceptor's executor, see accept_executor_. With several threads, the loop would need a
   // strand of its own anyway: it waits for the sessions to finish on a Signal, which COROSIO's
   // capy primitives allow only on an executor that never runs the waiter concurrently with itself.
   //
   loops_.launch(accept_executor_, tcp_accept_loop(),
                 [self = shared_from_this()](const std::exception_ptr& ex) {
                    if (ex)
                       logw("[{}] TCP accept loop: {}", self->log_prefix(), what(ex));
                    else
                       logi("[{}] TCP accept loop: done", self->log_prefix());
                 });

   if (quic_)
      quic_->start();
}

// -------------------------------------------------------------------------------------------------

void Server::Impl::destroy()
{
   mlogi("destroy");

   //
   // Stop tcp_accept_loop(), which closes the acceptor once its last accept has returned. Not from
   // here: with several threads, the loop may be starting an accept on its strand right now, and
   // one started on an acceptor that another thread has just closed never completes, so the loop
   // would never end, nor the context run dry. And not even on the strand: an accept that is
   // completing in the reactor, on whatever thread, still reads the acceptor, which closing it
   // would race with. Cancelling an accept is what the reactor takes from any thread.
   //
   dispatch_to(accept_executor_, [self = shared_from_this()] {
      self->accept_stopped_ = true;
      io::cancel(self->acceptor_);
   });

   //
   // Destroy all active sessions (TCP and QUIC) so their timers and async operations are
   // cancelled, allowing the io_context to drain. QUIC sessions send a final CONNECTION_CLOSE
   // as part of destroy() -- through their own dup()ed fd, so closing the shared UDP socket
   // below doesn't race with it. Setting destroyed_ under the same lock is what keeps
   // process_quic_batch(), running on some session strand, from registering a new session
   // after this loop has run: it re-checks the flag under the lock before inserting.
   //
   {
      auto lock = std::lock_guard(session_mutex_);
      destroyed_ = true;
      for (auto& session : sessions_)
         destroy_on_its_executor(session);
   }

   if (quic_)
      quic_->destroy();
}

// -------------------------------------------------------------------------------------------------

/**
 * The stop is requested at the call, not once the wait is awaited: an ASIO coroutine that has been
 * cancelled throws from the co_await before the wait ever starts, and the server has to have been
 * destroyed all the same.
 *
 * The loops are joined first: they wait for their connections, which are what launch request
 * handlers, so once they are over, no new handler can come along to be missed by the second join.
 * An HTTP/1.1 connection awaits its handler, which is why the handlers are stopped before.
 */
Task<void> Server::Impl::join(std::shared_ptr<Impl> self)
{
   if (self)
   {
      self->destroy();
      self->handlers_.request_stop();
   }
   return joined(std::move(self));
}

Task<void> Server::Impl::joined(std::shared_ptr<Impl> self)
{
   if (!self)
      co_return;
   co_await Scope::join({self->loops_, self->handlers_});
   logi("[{}] joined", self->log_prefix());
}

// -------------------------------------------------------------------------------------------------

Server::Impl::~Impl()
{
   mlogi("dtor");
   assert(destroyed_);
}

// -------------------------------------------------------------------------------------------------

bool Server::Impl::add_session(std::shared_ptr<Session::Impl> session)
{
   auto lock = std::lock_guard(session_mutex_);
   if (destroyed_)
      return false;
   sessions_.emplace(std::move(session));
   return true;
}

void Server::Impl::remove_session(const std::shared_ptr<Session::Impl>& session)
{
   auto lock = std::lock_guard(session_mutex_);
   sessions_.erase(session);
}

// =================================================================================================

//
// Listens on Config::listen_address, and returns whether that is either family: "*" is "::", with
// the IPv6 socket taking IPv4 clients, too.
//
bool Server::Impl::listen_tcp()
{
   error_code ec;
   const auto address = io::parse_address(config().listen_address, ec);
   if (ec)
      throw std::system_error(ec, std::format("listen_address '{}'", config().listen_address));

   const bool dual_stack = !address;
   io::listen(acceptor_, TcpEndpoint(address ? *address : io::make_address("::"), config().port),
              config().reuse_port, dual_stack);
   mlogi("TCP listening on {}{}", io::local_endpoint(acceptor_), dual_stack ? ", dual-stack" : "");
   return dual_stack;
}

// =================================================================================================

//
// The TLS context every TCP connection is served from is created once, when the server is
// constructed, and not per connection: building it reads the PEM files from disk, and a context
// built per connection would also pick up a certificate that was rotated underneath a running
// server -- unlike HTTP/3, which holds its context for the lifetime of the server. That
// difference made a regenerated test PKI fail over HTTP/3 while HTTP/2 silently kept working.
//

// -------------------------------------------------------------------------------------------------

Task<void> Server::Impl::handle_connection(Executor executor, TcpSocket socket)
{
   const auto prefix = anyhttp::log_prefix(Role::server, "tcp", io::remote_endpoint(socket));

   io::no_delay(socket);

   //
   // Pinning the buffers is of no use in production -- 8 KiB of receive buffer makes the
   // 'PostRange' testcases very slow, for example -- so both default to zero, which leaves the
   // kernel's autotuning alone. A test that needs a write to block sets them, see
   // Config::socket_send_buffer_size. What the kernel made of it is in the line below.
   //
   io::set_buffer_sizes(socket, config().socket_send_buffer_size,
                        config().socket_receive_buffer_size);

   auto [send_buffer_size, receive_buffer_size] = io::buffer_sizes(socket);
   logd("[{}] accepted, socket buffer sizes: send={} receive={}", prefix, send_buffer_size,
        receive_buffer_size);

   //
   // The "new connection" line is logged once it is known what the connection speaks, so that
   // there is one line per connection, whatever the protocol. One that fails before that gets
   // the line telling why instead.
   //
   auto buffer = Buffer();
   auto [ec, detected] = co_await detail::detect(socket, buffer);
   if (ec)
   {
      logi("[{}] detecting protocol: {}", prefix, ec.message());
      co_return;
   }

   std::shared_ptr<Session::Impl> session;
   if (detected == detail::Detected::tls)
   {
      auto tls = io::make_tls_stream(std::move(socket), tls_context_);
      if (auto [ec] = co_await io::handshake(tls, Role::server); ec)
      {
         logi("[{}] TLS handshake: {}", prefix, ec.message());
         co_return;
      }

      const auto alpn = io::alpn(tls);
      logi("[{}] new connection, {} over TLS ({})", prefix, alpn == "h2" ? "h2" : "h1",
           io::tls_info(tls));

      //
      // Everything that is not "h2" is served as HTTP/1.1, including the empty ALPN of a client
      // that offered none at all (curl --no-alpn): HTTP/1.1 is what a connection without a
      // negotiated protocol speaks. One that offered only protocols we do not speak has been
      // refused by the handshake, see server::Config::tls_protocols.
      //
      if (alpn == "h2")
         session = h2::make_server_session(*this, executor, io::session_stream(std::move(tls)));
      else
         session = h1::make_server_session(*this, executor, io::session_stream(std::move(tls)));
   }

   else if (detected == detail::Detected::h2c)
   {
      logi("[{}] new connection, h2c (prior knowledge, {} bytes buffered)", prefix, buffer.size());
      session = h2::make_server_session(*this, executor, std::move(socket));
   }

   //
   // fallback to HTTP/1.1
   //
   else
   {
      logi("[{}] new connection, h1 (no HTTP/2 client preface)", prefix);
      session = h1::make_server_session(*this, executor, std::move(socket));
   }

   //
   // Registration fails only if the server is already being destroyed, in which case this
   // session has to go away right here: nothing else knows about it any more.
   //
   if (!add_session(session))
   {
      logi("[{}] server is shutting down, dropping connection", prefix);
      session->destroy();
      co_return;
   }

   co_await session->do_session(std::move(buffer));
   remove_session(session);

   logd("[{}] session finished", prefix);
}

// -------------------------------------------------------------------------------------------------

/**
 * Typically, an accept loop "spawns" a new thread of execution for each connection it accepts.
 * Doing that in a "detached" fashion violates the principles of structured concurrency, as we
 * don't have a clear way of cancelling those threads.
 *
 * To solve this, we always use spawn with a callback and use that to wait for pending tasks.
 *
 * https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2024/p3149r5.html#listener-loop-in-an-http-server
 *
 */
Task<void> Server::Impl::tcp_accept_loop()
{

   //
   // FIXME: sessionCounter and sessions_ are not thread safe, yet
   //
   // The main problem with sessions_ is that the new session is emplaced within
   // handle_connection(), which is already outside this coroutines strand.
   //
   // Maybe the simplest solution is to put a mutex around it...
   //
   size_t sessionCounter = 0;

   //
   // Sessions run on their own executors and finish on whatever thread happens to be running
   // them, so the "one more is gone" signal has to cross threads: a Signal, not an Event. It is
   // only a nudge -- sessionCounter, read under the mutex, is the actual condition -- so a
   // notify() that finds one pending already may be dropped: whenever the waiter is about to
   // block, none is pending, and every session still counted has its own notify() ahead of it.
   //
   Signal sessionDone{executor_};

   while (!accept_stopped_) // an accept that completed as destroy() cancelled it comes back here
   {
      //
      // Put each connection on a strand if needed. The socket is accepted onto that executor,
      // so that everything layered on top of it stays there, too: the session takes its executor
      // from the stream it is given, see the make_*_session() factories.
      //
      // NOTE: This is slow. Consider multiple IO contexts instead,
      //       or explicit thread pools where really needed.
      //
      auto connection_executor = config().use_strand ? new_strand(backend_) : executor_;
      auto [ec, socket] = co_await io::accept(acceptor_, connection_executor);
      if (ec)
      {
         // operation_canceled: by destroy()
         if (ec == errc::operation_canceled || ec == errc::bad_file_descriptor)
            mlogi("TCP accept: {}", ec.message());
         else
            mlogw("TCP accept: {}", ec.message());
         break;
      }

      auto prefix = anyhttp::log_prefix(Role::server, "tcp", io::remote_endpoint(socket));

      //
      // Without something like a "nursery" or "async_scope", spawning a task detaches it from
      // the owning class without any means to join it. Here, we use a simple session counter to
      // track their lifetime.
      //
      {
         auto lock = std::lock_guard(session_mutex_);
         ++sessionCounter;
      }

      launch(connection_executor, handle_connection(connection_executor, std::move(socket)),
             [&, prefix](const std::exception_ptr& ex) mutable {
                auto lock = std::lock_guard(session_mutex_);
                --sessionCounter;
                sessionDone.notify();
                if (ex)
                   logw("[{}] {}", prefix, what(ex));
                else if (sessionCounter)
                   logd("[{}] session finished, {} sessions left", prefix, sessionCounter);
                else
                   logi("[{}] all sessions finished", prefix);
             });
   }

   io::close(acceptor_); // with no accept in progress any more, see destroy()

   //
   // Wait for the sessions spawned above, sweeping the registry on every wake-up: a connection
   // that was already in flight when the acceptor closed may still register itself after the
   // first sweep, and destroying it is what makes it finish.
   //
   auto lock = std::unique_lock(session_mutex_);
   const auto waitingFor = sessionCounter;
   mlogi("accept terminated, waiting for {} sessions...", waitingFor);

   size_t i = 0;
   for (; sessionCounter; ++i)
   {
      for (auto& session : sessions_)
         destroy_on_its_executor(session);
      sessions_.clear();

      lock.unlock();
      std::ignore = co_await sessionDone.wait();
      lock.lock();
   }

   mlogi("accept terminated, waiting for {} sessions... done, {} iterations", waitingFor, i);
}

// =================================================================================================

} // namespace anyhttp::server
