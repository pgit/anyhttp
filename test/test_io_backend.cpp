//
// The io_backend, see anyhttp/io_backend.hpp: what a client and a server make their sockets, timers
// and strands with on COROSIO. A backend that counts what it is asked for, and has that of the
// event loop do it (corosio's, or Asio's with ANYHTTP_TEST_ASIO_LOOP), shows that nothing goes
// around it.
//
#include "test_fixtures.hpp"

#if ANYHTTP_COROSIO

#include "anyhttp/io_backend.hpp"
#include "anyhttp/request_handlers.hpp"

#include <atomic>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace testing;

// =================================================================================================

namespace
{

struct Counts
{
   std::atomic<int> strands = 0, transports = 0, acceptors = 0, datagram_sockets = 0, resolves = 0,
                    delays = 0;
};

/// The backend of the event loop the tests run on, counting what it does.
struct counting_backend
{
   struct context_arg
   {
      bound_io_backend base;
      std::shared_ptr<Counts> counts;
   };

   static Executor get_executor(const context_arg& arg) { return arg.base.get_executor(); }
   static Executor make_strand(const context_arg& arg)
   {
      ++arg.counts->strands;
      return arg.base.make_strand();
   }
   static any_transport make_transport(const context_arg& arg)
   {
      ++arg.counts->transports;
      return arg.base.make_transport();
   }
   static any_acceptor make_acceptor(const context_arg& arg)
   {
      ++arg.counts->acceptors;
      return arg.base.make_acceptor();
   }
   static any_datagram_socket make_datagram_socket(const context_arg& arg)
   {
      ++arg.counts->datagram_sockets;
      return arg.base.make_datagram_socket();
   }
   static IoTask<std::vector<TcpEndpoint>> resolve(const context_arg& arg, std::string host,
                                                   std::string port)
   {
      ++arg.counts->resolves;
      return arg.base.resolve(std::move(host), std::move(port));
   }
   static IoTask<> delay(const context_arg& arg, std::chrono::steady_clock::time_point deadline)
   {
      ++arg.counts->delays;
      return arg.base.delay(deadline);
   }
};

static_assert(io_backend<counting_backend>);

} // namespace

// =================================================================================================

/**
 * The server makes its acceptor and its UDP socket with its backend, and the client its connection,
 * and asks it what the host of the URL resolves to. Both wait on its timers: QUIC for ngtcp2 all
 * the time, TCP only when the end of a connection takes a while, see io::drain() and
 * async_teardown().
 */
class Backend : public TestWithParam<std::tuple<Protocol, std::string_view>>
{
protected:
   void SetUp() override { setup_logging(); }

   Protocol protocol() const { return std::get<0>(GetParam()); }

   bound_io_backend make_backend(std::shared_ptr<Counts> counts)
   {
      return bound_io_backend(counting_backend{},
                              {backend_of(context.get_executor()), std::move(counts)});
   }

   IoContext context;
   std::shared_ptr<Counts> server_counts = std::make_shared<Counts>();
   std::shared_ptr<Counts> client_counts = std::make_shared<Counts>();
};

INSTANTIATE_TEST_SUITE_P(Backend, Backend, Combine(ValuesIn(protocols()), Values("http", "https")),
                         [](const auto& info) {
                            return std::format("{}_{}",
                                               NameGenerator(TestParamInfo<Protocol>(
                                                  std::get<0>(info.param), info.index)),
                                               std::get<1>(info.param));
                         });

TEST_P(Backend, WHEN_client_and_server_have_one_THEN_everything_comes_from_it)
{
   int status = 0;
   launch(context.get_executor(), [&]() -> Task<void> {
      server::Server server(make_backend(server_counts),
                            server::Config{.listen_address = "127.0.0.2", .port = 0});
      server.on_request(echo);

      boost::urls::url url(std::format("{}://127.0.0.2:{}/", std::get<1>(GetParam()),
                                       server.local_endpoint().port()));
      client::Client client(
         make_backend(client_counts),
         client::Config{.url = url, .protocol = protocol(), .tls_ca_file = "pki/out/root.pem"});
      auto session = check(co_await client.connect());
      auto message = check(co_await session.get(url));
      status = message.status_int();
      co_await session.join();
      co_await server.join();
   });
   context.run();
   EXPECT_EQ(status, 200);

   EXPECT_EQ(server_counts->acceptors, 1);
   EXPECT_EQ(server_counts->datagram_sockets, 1); // HTTP/3, whatever the client speaks
   EXPECT_EQ(server_counts->strands, 0); // without Config::use_strand
   EXPECT_EQ(client_counts->resolves, 1);
   EXPECT_EQ(client_counts->transports, protocol() == Protocol::h3 ? 0 : 1);
   EXPECT_EQ(client_counts->datagram_sockets, protocol() == Protocol::h3 ? 1 : 0);
   if (protocol() == Protocol::h3) // and with TCP whenever a connection ends by a timeout
   {
      EXPECT_GT(server_counts->delays, 0);
      EXPECT_GT(client_counts->delays, 0);
   }
}

// =================================================================================================

#endif // ANYHTTP_COROSIO
