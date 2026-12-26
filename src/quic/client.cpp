//
// anyhttp QUIC client.
//
// Almost all of it is shared with the server: `QuicClientSession` is a `quic::QuicSession` (see
// anyhttp/quic/session.hpp) that knows how packets reach it and how it is torn down. What runs on
// top is the QuicApplication the caller of async_connect() makes, HTTP/3 for one
// (src/h3/client.cpp).
//
// What is genuinely client-side here: the TLS client context, one `connect()`ed UDP socket per
// session -- there is exactly one peer, so no connection-ID demux table is needed, unlike the
// server's shared socket -- and the receive loop feeding it.
//
// Not yet implemented: 0-RTT, connection migration, GSO/ECN, retry tokens, graceful (multi-PTO)
// close.
//

#include "anyhttp/quic/client.hpp"
#include "anyhttp/client_impl.hpp" // IWYU pragma: keep
#include "anyhttp/formatter.hpp" // IWYU pragma: keep
#include "anyhttp/literals.hpp"
#include "anyhttp/net.hpp"
#include "anyhttp/quic/common.hpp"
#include "anyhttp/quic/session.hpp"
#include "anyhttp/session_impl.hpp"
#include "anyhttp/tls.hpp"

#include <boost/system/detail/errc.hpp>
#include <boost/system/detail/error_code.hpp>

#include <spdlog/logger.h>
#include <spdlog/spdlog.h>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>

#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <array>
#include <cstring>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace std::chrono_literals;
using namespace boost::asio;

using anyhttp::quic::format_hex;

namespace anyhttp::quic
{

// =================================================================================================
// Free-standing helpers
// =================================================================================================

namespace
{

//
// The client-role SSL_CTX for one outgoing QUIC connection. It is built per connection
// because the trust store and the ALPN come from the ClientConfig; SSL_new() takes a reference,
// so the context can go once the session's SSL exists.
//
struct TlsClientContext
{
   TlsClientContext()
   {
      ctx = SSL_CTX_new(TLS_client_method());
      if (!ctx)
         throw std::runtime_error("SSL_CTX_new");
   }

   // Delegating, so that the destructor frees the context if what follows throws.
   explicit TlsClientContext(const ClientConfig& config) : TlsClientContext()
   {
      QuicSession::configure_tls_context(ctx, false);

      if (config.alpn.empty() || config.alpn.size() > 255)
         throw std::invalid_argument(std::format("invalid ALPN '{}'", config.alpn));
      std::string alpn;
      alpn += static_cast<char>(config.alpn.size());
      alpn += config.alpn;
      SSL_CTX_set_alpn_protos(ctx, reinterpret_cast<const unsigned char*>(alpn.data()),
                              static_cast<unsigned int>(alpn.size()));

      if (config.verify)
      {
         tls_load_trusted_cas(ctx, config.tls_ca_file);
         SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
      }
      else
         SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
      tls_set_keylog_file(ctx, config.tls_keylog_file);
   }

   ~TlsClientContext()
   {
      if (ctx)
         SSL_CTX_free(ctx);
   }

   TlsClientContext(const TlsClientContext&) = delete;
   TlsClientContext& operator=(const TlsClientContext&) = delete;

   SSL_CTX* ctx = nullptr;
};

} // namespace

// =================================================================================================
// QuicClientSession: the client's end of the shared QUIC implementation.
// =================================================================================================

class QuicClientSession : public QuicSession
{
public:
   explicit QuicClientSession(const IoBackend& backend);
   ~QuicClientSession() override;

   //
   // Session::Impl
   //
   void async_submit(SubmitHandler&& handler, std::string_view method, boost::urls::url url,
                     const Fields& headers) override;
   Task<void> do_session(Buffer data) override;
   void destroy() noexcept override;
   IoTask<> shutdown() override;

   //
   // Connect-time setup, in two steps: the socket, which reports what the system made of it, and
   // the connection on it, with the application `factory` makes, which returns 0 on success.
   //
   error_code open(const UdpEndpoint& remote, const ClientConfig& config,
                   const std::optional<UdpEndpoint>& local);
   int init(const UdpEndpoint& remote, const ClientConfig& config,
            const ApplicationFactory& factory);

   //
   // Awaited by async_connect() before handing the session back to the caller. Fires once the
   // QUIC handshake has progressed far enough to bring up the application (see
   // start_application()), or once the connection has failed/closed before getting that far --
   // in which case `ready()` is still false and the caller should synthesize an error.
   //
   auto wait_ready() { return ready_.wait(); }
   bool ready() const noexcept { return application_ready(); }

   /// Why the connection ended before it was ready().
   error_code connect_error() const;

protected:
   int handle_error(int rv) override;
   int send_datagrams(const ngtcp2_path& path, std::span<const uint8_t> data,
                      size_t gso_size) override;
   void on_application_ready() override { signal_ready(); }

private:
   int on_read(std::span<const uint8_t> data);
   void close();
   void signal_ready();
   long verify_result() const;

private:
   UdpSocket socket_;
   Event ready_; // see wait_ready()
};

// =================================================================================================
// QuicClientSession implementation
// =================================================================================================

QuicClientSession::QuicClientSession(const IoBackend& backend)
   : QuicSession(backend, executor_of(backend)), socket_(io::make_udp_socket(backend))
{
}

QuicClientSession::~QuicClientSession()
{
   //
   // Tear the streams down while this object is still whole: destroying a stream fires pending
   // handlers, which reach back into the session.
   //
   clear_streams();
   mlogd("session deleted");
}

// -------------------------------------------------------------------------------------------------

//
// The device, if the config has one, and the \p local endpoint, if there is one to bind to, go
// before connect(), which would pick both by the routes otherwise.
//
error_code QuicClientSession::open(const UdpEndpoint& remote, const ClientConfig& config,
                                   const std::optional<UdpEndpoint>& local)
{
   if (auto ec = io::open(socket_, remote))
   {
      logw("QuicClientSession::open: {}: {}", remote, ec.message());
      return ec;
   }
   if (!config.device.empty())
      if (auto ec = io::bind_to_device(socket_, config.device))
      {
         logw("QuicClientSession::open: device '{}': {}", config.device, ec.message());
         return ec;
      }
   if (local)
      if (auto ec = io::bind(socket_, *local))
      {
         logw("QuicClientSession::open: bind to {}: {}", *local, ec.message());
         return ec;
      }
   if (auto ec = io::connect(socket_, remote))
   {
      logw("QuicClientSession::open: connect to {}: {}", remote, ec.message());
      return ec;
   }
   return {};
}

int QuicClientSession::init(const UdpEndpoint& remote, const ClientConfig& config,
                            const ApplicationFactory& factory)
{
   TlsClientContext tls{config}; // may throw

   auto local = io::to_sockaddr(io::local_endpoint(socket_)); // may throw
   auto peer = io::to_sockaddr(remote);

   log_prefix_ = quic::log_prefix(Role::client, config.alpn, peer.data(), peer.size);
   mlogd("session created");

   scid_.datalen = 17;
   if (RAND_bytes(scid_.data, static_cast<int>(scid_.datalen)) != 1)
   {
      mloge("init: RAND_bytes for SCID failed");
      return -1;
   }
   ngtcp2_cid dcid{};
   dcid.datalen = QUIC_SCIDLEN;
   if (RAND_bytes(dcid.data, static_cast<int>(dcid.datalen)) != 1)
   {
      mloge("init: RAND_bytes for DCID failed");
      return -1;
   }

   ngtcp2_callbacks callbacks{};
   fill_callbacks(callbacks);
   callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
   callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;

   ngtcp2_settings settings;
   ngtcp2_transport_params params;
   fill_settings(settings, params, config.idle_timeout);
   set_application(factory(*this));
   application_->fill_transport_params(params);

   ngtcp2_path path{
      {local.data(), local.size},
      {peer.data(), peer.size},
      nullptr,
   };

   if (auto rv = ngtcp2_conn_client_new(&conn_, &dcid, &scid_, &path, NGTCP2_PROTO_VER_V1,
                                        &callbacks, &settings, &params, nullptr, this);
       rv != 0)
   {
      mloge("ngtcp2_conn_client_new: {}", ngtcp2_strerror(rv));
      return -1;
   }

   if (setup_tls(tls.ctx, false /* client */) != 0)
      return -1;

   //
   // The certificate has to be valid for the origin, the host of the URL -- also when `remote` is
   // an alternative service it advertised (RFC 7838, section 2.1).
   //
   // An empty host leaves the chain to be checked, and nothing to send as SNI.
   //
   if (!config.host.empty() && !tls_set_peer_name(ssl_, config.host))
   {
      mloge("init: can't verify certificates for '{}'", config.host);
      return -1;
   }

   mlogd("connecting, scid={}", format_hex(scid_.data, scid_.datalen));
   return 0;
}

// -------------------------------------------------------------------------------------------------

Task<void> QuicClientSession::do_session(Buffer)
{
   if (flush_write() != 0)
   {
      signal_ready();
      co_return;
   }

   std::array<uint8_t, 64_k> buf;
   for (;;)
   {
      auto [ec, n] = co_await io::receive(socket_, boost::asio::buffer(buf));
      if (ec)
      {
         if (ec != errc::operation_canceled)
            mlogw("receive: {}", ec.message());
         break;
      }

      if (on_read({buf.data(), n}) != 0)
         break; // handle_error() already tore things down.

      //
      // close() may have run from inside on_read(): handing a response chunk or EOF to the
      // application resumes its coroutine, which may drop the last reference to the Session
      // right there. Its socket_.cancel() then found no receive pending -- we are between two
      // of them -- so nothing would stop us from arming a fresh one that no peer will ever
      // complete. The server, already draining because it got our CONNECTION_CLOSE, does not
      // even answer it.
      //
      if (closed())
         break;
   }

   //
   // The receive loop only ever ends because this connection is over: the socket errored out (ICMP
   // reporting the peer's port unreachable, say), close() cancelled it, or on_read() hit a protocol
   // error. Tear the session down in every case -- nothing else is running that could ever complete
   // the requests still waiting on it, so leaving them pending hangs them forever. close() is
   // idempotent, so the paths that already tore things down are unaffected, and it signals ready to
   // unblock a waiter whose handshake never finished.
   //
   close();
   co_return;
}

void QuicClientSession::destroy() noexcept { close(); }

IoTask<> QuicClientSession::shutdown()
{
   //
   // Nothing to wait for: CONNECTION_CLOSE is all there is to an orderly end, and no answer to it
   // is required, so this ends the connection no differently than destroy().
   //
   close();
   co_return std::tuple{error_code{}};
}

void QuicClientSession::close()
{
   if (std::exchange(closed_, true))
      return;

   //
   // The connection is going away (user-initiated destroy(), or a protocol/transport error via
   // handle_error()) -- fail every request that hasn't completed yet instead of leaving its
   // async_get_response()/async_read_some() hanging forever.
   //
   fail_streams(make_error_code(errc::connection_reset));

   //
   // An idle-timed-out (or dropped) connection is discarded silently: RFC 9000 has no
   // CONNECTION_CLOSE for it, and there is nobody left listening anyway -- writing one would
   // just put a packet on a path whose peer has been gone for a full idle period.
   //
   const bool silent = last_error_.type == NGTCP2_CCERR_TYPE_IDLE_CLOSE ||
                       last_error_.type == NGTCP2_CCERR_TYPE_DROP_CONN;

   if (conn_ && !silent && !ngtcp2_conn_in_closing_period(conn_) &&
       !ngtcp2_conn_in_draining_period(conn_))
   {
      std::array<uint8_t, NGTCP2_MAX_UDP_PAYLOAD_SIZE> closebuf;
      ngtcp2_path_storage ps;
      if (auto packet = write_connection_close(closebuf, ps); !packet.empty())
         send_datagrams(ps.path, packet, packet.size());
   }

   io::cancel(socket_);
   timer_.cancel();
   signal_ready();
}

void QuicClientSession::signal_ready() { ready_.set(); }

int QuicClientSession::handle_error(int /*rv*/)
{
   if (auto result = verify_result(); result != X509_V_OK)
      mlogw("{}", tls_verify_error(result).message());

   close();
   return -1;
}

/// What the certificate was refused for, or X509_V_OK if it wasn't.
long QuicClientSession::verify_result() const
{
   // X509_V_ERR_INVALID_CALL: the handshake never got as far as verifying anything. Without
   // verification there is a result all the same, but nothing was decided by it.
   if (!ssl_ || SSL_get_verify_mode(ssl_) == SSL_VERIFY_NONE)
      return X509_V_OK;
   const long result = SSL_get_verify_result(ssl_);
   return result == X509_V_ERR_INVALID_CALL ? X509_V_OK : result;
}

//
// The certificate comes first, as the alert we send for a bad one says less. Other than that, it is
// an alert of the server's (no_application_protocol, for an ALPN it does not know) or of our own.
// QUIC has them as the transport errors 0x100 to 0x1ff (RFC 9001, section 4.8).
//
error_code QuicClientSession::connect_error() const
{
   if (auto result = verify_result(); result != X509_V_OK)
      return tls_verify_error(result);

   if (last_error_.type == NGTCP2_CCERR_TYPE_IDLE_CLOSE)
      return make_error_code(errc::timed_out);

   const ngtcp2_ccerr* received = conn_ ? ngtcp2_conn_get_ccerr2(conn_) : nullptr;
   for (const auto* error : {received, &last_error_})
      if (error && error->type == NGTCP2_CCERR_TYPE_TRANSPORT &&
          (error->error_code & ~uint64_t{0xff}) == NGTCP2_CRYPTO_ERROR)
         return tls_alert_error(static_cast<uint8_t>(error->error_code));

   return make_error_code(errc::connection_refused);
}

// -------------------------------------------------------------------------------------------------

//
// The connected socket has exactly one peer, so the path is of no interest here. What
// ngtcp2_conn_write_aggregate_pkt2() produced may be several QUIC packets, all but the last
// exactly `gso_size` bytes long -- without UDP_SEGMENT (which the server uses on its shared,
// unconnected socket) they go out one send() at a time.
//
int QuicClientSession::send_datagrams(const ngtcp2_path& /*path*/, std::span<const uint8_t> data,
                                      size_t gso_size)
{
   while (!data.empty())
   {
      auto len = std::min(gso_size, data.size());
      auto ec = io::send(socket_, boost::asio::buffer(data.data(), len));

      //
      // ICMP reporting the peer's port unreachable, which the kernel tells whichever call comes
      // next on the connected socket, and only that one. It ends the connection if that is the
      // receive in do_session(), and sending again won't help here, either.
      //
      if (ec == errc::connection_refused)
      {
         mlogw("send: {}", ec.message());
         return handle_error(-1);
      }

      if (ec && ec != errc::operation_would_block && ec != errc::resource_unavailable_try_again)
      {
         mlogw("send: {}", ec.message());
         return 0; // best-effort; ngtcp2 will retransmit
      }
      data = data.subspan(len);
   }
   return 0;
}

int QuicClientSession::on_read(std::span<const uint8_t> data)
{
   ngtcp2_pkt_info pi{};
   auto* path = ngtcp2_conn_get_path(conn_);
   if (QuicSession::on_read(*path, pi, data) != 0)
      return -1;

   //
   // Unlike the server, which reads a whole batch of datagrams before answering it in one pass,
   // there is only ever one packet in flight here -- flush right away.
   //
   return flush_write();
}

// -------------------------------------------------------------------------------------------------

void QuicClientSession::async_submit(SubmitHandler&& handler, std::string_view method,
                                     boost::urls::url url, const Fields& headers)
{
   if (closed() || !ready())
   {
      mloge("async_submit: session not ready");
      complete_immediately(std::move(handler), get_executor(), errors::canceled,
                           client::Request{nullptr});
      return;
   }
   application_->async_submit(std::move(handler), method, std::move(url), headers);
}

// =================================================================================================

Task<std::shared_ptr<QuicSession>> async_connect(IoBackend backend,
                                                 std::vector<TcpEndpoint> endpoints,
                                                 ClientConfig config, ApplicationFactory factory)
{
   if (endpoints.empty())
      throw_error(make_error_code(errc::host_unreachable));

   error_code invalid;
   const auto local_address = io::parse_address(config.local_address, invalid);
   if (invalid)
      throw_error(invalid);

   //
   // What the last attempt failed with, see the declaration. Every endpoint that is tried sets it,
   // so it keeps this value only if none was.
   //
   auto failed = make_error_code(errc::address_family_not_supported);

   for (const auto& endpoint : endpoints)
   {
      const UdpEndpoint remote{endpoint.address(), endpoint.port()};
      const auto address = io::bind_address(local_address, remote.address());
      if (!address)
      {
         logd("not connecting to {}: not of the family of '{}'", remote, config.local_address);
         continue;
      }
      std::optional<UdpEndpoint> local;
      if (local_address || config.local_port != 0)
         local.emplace(*address, config.local_port);

      auto session = std::make_shared<QuicClientSession>(backend);
      if (auto ec = session->open(remote, config, local))
      {
         failed = ec;
         continue;
      }
      failed = make_error_code(errc::connection_refused);
      if (session->init(remote, config, factory) != 0)
         continue;

      std::shared_ptr<Session::Impl> impl = session;

      impl->background().launch(
         impl->get_executor(), impl->do_session(Buffer{}),
         [impl, prefix = session->log_prefix()](const std::exception_ptr& ex) mutable {
            if (ex)
               logw("[{}] client run: {}", prefix, what(ex));
            else
               logi("[{}] client run: done", prefix);
            impl.reset();
         });

      //
      // The wait ends when the handshake has gotten far enough, when the connection has failed or
      // closed before that, or when the caller cancels. Only ready() tells these apart.
      //
      auto [ec] = co_await session->wait_ready();
      if (session->ready())
         co_return session;

      //
      // Nobody is going to use this session any more, and nothing else would end it: left alone,
      // it goes on sending to the peer until the idle timeout, and keeps the context from running
      // dry until then. A connection that has failed by itself is closed already. Its do_session()
      // ends with it, and is waited for, so that nothing of a failed attempt is left running --
      // after a cancellation, too, which the join does not see.
      //
      session->destroy();
      co_await reset_cancellation();
      co_await session->background().join();
      if (ec)
         throw_error(ec);
      failed = session->connect_error();
      logi("[{}] connecting to {} failed: {}", session->log_prefix(), endpoint, failed.message());
   }

   throw_error(failed);
}

Task<std::shared_ptr<QuicSession>> async_connect(IoBackend backend, std::string host,
                                                 std::string port, ClientConfig config,
                                                 ApplicationFactory factory)
{
   auto [resolved, endpoints] = co_await io::resolve(backend, host, port);
   if (resolved)
      throw_error(resolved);

   co_return co_await async_connect(std::move(backend), std::move(endpoints), std::move(config),
                                    std::move(factory));
}

// =================================================================================================

} // namespace anyhttp::quic
