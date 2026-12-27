#pragma once

//
// The client's end of QUIC, as seen from the protocols running on top: one coroutine that
// establishes a connection and hands back the session running it (src/quic/client.cpp).
//

#include "anyhttp/common.hpp"
#include "anyhttp/quic/backend.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace anyhttp::quic
{

// =================================================================================================

/// What a QUIC connection is made with, beyond where it goes.
struct ClientConfig
{
   /// The application protocol to negotiate, e.g. "h3".
   std::string alpn;

   /// The host the server's certificate has to be valid for: a name, sent as SNI, or an address.
   /// Empty checks the chain only, and sends no SNI.
   std::string host;

   /// The CA certificates to verify the server with, see client::Config::tls_ca_file.
   std::string tls_ca_file;

   /// Where to log the TLS secrets, see client::Config::tls_keylog_file.
   std::string tls_keylog_file{};

   /// Whether the server's certificate is verified at all, see Config::tls_verify.
   bool verify = true;

   /// How long the connection may be silent before it is considered dead.
   std::chrono::nanoseconds idle_timeout = std::chrono::seconds{30};

   /// Where to send from, see quic::Config::local_address and local_port.
   std::string local_address = "*";
   uint16_t local_port = 0;

   /// The network interface to send through, see quic::Config::device.
   std::string device{};
};

//
// Connects over QUIC to the first of `endpoints` that gets there, one after the other, with the
// application `factory` makes on top, and returns the session once that application is up
// (QuicApplication::on_ready()). With a local address of one family, only those of that family
// are tried.
//
// Throws if it doesn't get there: with what ended the wait if the caller cancelled it, which also
// closes the connection, and otherwise with what the last attempt failed with. That is what the
// system reported if the socket could not be set up (errc::address_not_available, say, for a
// local address that is not this host's). If it could, that is why the server's certificate was not
// accepted or the TLS alert that ended the handshake (see anyhttp/tls.hpp), errc::timed_out if there
// was no answer, and errc::connection_refused for anything else. Without an
// endpoint of the local address's family, it is errc::address_family_not_supported, and with
// a local address that is not an address at all, errc::invalid_argument.
//
Task<std::shared_ptr<QuicSession>> async_connect(IoBackend backend,
                                                 std::vector<TcpEndpoint> endpoints,
                                                 ClientConfig config, ApplicationFactory factory);

/// The same with what `host`:`port` resolves to.
Task<std::shared_ptr<QuicSession>> async_connect(IoBackend backend, std::string host,
                                                 std::string port, ClientConfig config,
                                                 ApplicationFactory factory);

// =================================================================================================

} // namespace anyhttp::quic
