#include "test_fixtures.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace testing;

namespace http = boost::http;

// =================================================================================================

//
// The default fixture listens on 127.0.0.2, so everything else runs over IPv4. These put the
// server on an IPv6 socket: for HTTP/3 that means IPV6_RECVPKTINFO and the AF_INET6 branch of
// msghdr_get_local_addr(), which the reply path depends on to send from the right address.
//
class IPv6 : public ClientAsync
{
protected:
   IPv6() { url = boost::urls::url{"http://[::1]/custom"}; }

   void configure_server(server::Config& config) override { config.listen_address = "::1"; }

   void respond_with(std::string body)
   {
      // The authority has to arrive intact: an IPv6 literal without its brackets is invalid, and
      // the server only logs and ignores it.
      requestHandler = [host = std::string(url.encoded_host()), body = std::move(body)](
                          server::Request request, server::Response response) -> Task<void> {
         EXPECT_EQ(request.url().encoded_host(), host);
         co_await drain(request);
         check(co_await response.submit(200, fields({{"Content-Length", body.size()}})));
         check(co_await response.write_eof(make_buffer(body)));
      };
   }
};

INSTANTIATE_TEST_SUITE_P(IPv6, IPv6, ValuesIn(protocols()), NameGenerator);

TEST_P(IPv6, WHEN_server_listens_on_ipv6_loopback_THEN_get_succeeds)
{
   respond_with("Hello, IPv6!");
   clientSession = [this](Session session) -> Task<void> {
      auto message = check(co_await session.get(url));
      EXPECT_EQ(message.status(), http::status::ok);
      EXPECT_EQ(message.body(), "Hello, IPv6!");
   };
}

// -------------------------------------------------------------------------------------------------

//
// A dual-stack listener on "*", which is "::" for IPv4 clients, too, reached over IPv4. The socket
// is AF_INET6 but the peer is not: the kernel reports the local address as v4-mapped
// (::ffff:127.0.0.1) through IPV6_PKTINFO, and the response has to go back out from that.
//
class DualStack : public IPv6
{
protected:
   DualStack() { url = boost::urls::url{"http://127.0.0.1/custom"}; }

   void configure_server(server::Config& config) override { config.listen_address = "*"; }
};

INSTANTIATE_TEST_SUITE_P(DualStack, DualStack, ValuesIn(protocols()), NameGenerator);

TEST_P(DualStack, WHEN_ipv6_server_is_reached_over_ipv4_THEN_get_succeeds)
{
   respond_with("Hello, IPv4!");
   clientSession = [this](Session session) -> Task<void> {
      auto message = check(co_await session.get(url));
      EXPECT_EQ(message.status(), http::status::ok);
      EXPECT_EQ(message.body(), "Hello, IPv4!");
   };
}

// -------------------------------------------------------------------------------------------------

//
// Like DualStack, but over 127.0.0.2, which is not the address the kernel picks as the source for
// a reply to a loopback peer (127.0.0.1). A reply has to go out from the address the request was
// sent to, or a client with a connected socket (like ours) never sees it.
//
class DualStackSecondaryAddress : public IPv6
{
protected:
   DualStackSecondaryAddress() { url = boost::urls::url{"http://127.0.0.2/custom"}; }

   void configure_server(server::Config& config) override { config.listen_address = "*"; }
};

INSTANTIATE_TEST_SUITE_P(DualStackSecondaryAddress, DualStackSecondaryAddress,
                         ValuesIn(protocols()), NameGenerator);

TEST_P(DualStackSecondaryAddress, WHEN_server_is_reached_on_a_secondary_address_THEN_get_succeeds)
{
   respond_with("Hello, 127.0.0.2!");
   clientSession = [this](Session session) -> Task<void> {
      auto message = check(co_await session.get(url));
      EXPECT_EQ(message.status(), http::status::ok);
      EXPECT_EQ(message.body(), "Hello, 127.0.0.2!");
   };
}

// =================================================================================================

//
// A listener of one family: "::" turns IPv4 clients away, and "0.0.0.0" IPv6 ones, over TCP and
// QUIC alike -- nothing is listening for them.
//
class ListenOneFamily : public Client
{
protected:
   error_code connect()
   {
      error_code result;
      auto connect = [](ListenOneFamily* self, error_code& result) -> Task<void> {
         auto [ec, session] = co_await self->client->connect();
         result = ec;
         self->server.reset();
      };
      launch(client->get_executor(), connect(this, result));
      run();
      return result;
   }
};

class IPv6Only : public ListenOneFamily
{
protected:
   IPv6Only() { url = boost::urls::url{"http://127.0.0.1/custom"}; }

   void configure_server(server::Config& config) override { config.listen_address = "::"; }
};

INSTANTIATE_TEST_SUITE_P(IPv6Only, IPv6Only, ValuesIn(protocols()), NameGenerator);

TEST_P(IPv6Only, WHEN_ipv6_only_server_is_reached_over_ipv4_THEN_connect_is_refused)
{
   const auto ec = connect();
   EXPECT_EQ(ec, errc::connection_refused) << ec.message();
}

class IPv4Only : public ListenOneFamily
{
protected:
   IPv4Only() { url = boost::urls::url{"http://[::1]/custom"}; }

   void configure_server(server::Config& config) override { config.listen_address = "0.0.0.0"; }
};

INSTANTIATE_TEST_SUITE_P(IPv4Only, IPv4Only, ValuesIn(protocols()), NameGenerator);

TEST_P(IPv4Only, WHEN_ipv4_only_server_is_reached_over_ipv6_THEN_connect_is_refused)
{
   const auto ec = connect();
   EXPECT_EQ(ec, errc::connection_refused) << ec.message();
}

TEST(ListenAddress, WHEN_it_is_not_an_address_THEN_constructor_throws)
{
   IoContext context;
   EXPECT_ANY_THROW(server::Server(context.get_executor(),
                                   server::Config{.listen_address = "localhost", .port = 0}));
}

//
// With port 0, a server whose TCP port is taken over UDP takes another one for both, but a port
// that was asked for is not the server's to change: that is an error, as it is for TCP.
//
TEST(ListenPort, WHEN_udp_port_is_taken_THEN_constructor_throws)
{
   const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
   ASSERT_GE(fd, 0);
   sockaddr_in sin{
      .sin_family = AF_INET, .sin_port = 0, .sin_addr = {htonl(0x7f000002)}, .sin_zero = {}};
   ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&sin), sizeof(sin)), 0);
   socklen_t len = sizeof(sin);
   ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&sin), &len), 0);
   const uint16_t port = ntohs(sin.sin_port);

   IoContext context;
   error_code ec;
   try
   {
      server::Server(context.get_executor(),
                     server::Config{.listen_address = "127.0.0.2", .port = port});
   }
   catch (const system_error& ex)
   {
      ec = ex.code();
   }
   ::close(fd);
   EXPECT_EQ(ec, errc::address_in_use) << ec.message();
}

// -------------------------------------------------------------------------------------------------
