//
// Joining what the library runs in the background: Server::join(), Session::join() and
// quic::Connection::join() wait until every coroutine the object has started is over, see #73.
//
#include "test_fixtures.hpp"

#include "anyhttp/quic.hpp"
#include "anyhttp/request_handlers.hpp"

#include <chrono>
#include <optional>
#include <string>

using namespace testing;
using namespace std::chrono_literals;

// =================================================================================================

namespace
{

/// Awaits \p task with a stop requested after \p timeout, which reaches the task, not the caller.
Task<void> stopped_after(std::chrono::milliseconds timeout, Task<void> task)
{
#if ANYHTTP_ASIO
   auto executor = co_await boost::asio::this_coro::executor;
   co_await boost::asio::co_spawn(executor, std::move(task),
                                  boost::asio::cancel_after(timeout, boost::asio::use_awaitable));
#else
   co_await stop_after(timeout, std::move(task));
#endif
}

/// Waits until \p condition holds.
template <typename F>
Task<void> until(F condition)
{
   while (!condition())
      co_await delay(1ms);
}

} // namespace

// =================================================================================================

class Join : public TestWithParam<Protocol>
{
protected:
   void SetUp() override { setup_logging(); }

   server::Server make_server()
   {
      return server::Server(context.get_executor(),
                            server::Config{.listen_address = "127.0.0.2", .port = 0});
   }

   client::Client make_client(const server::Server& server)
   {
      url.set_port_number(server.local_endpoint().port());
      return client::Client(
         context.get_executor(),
         client::Config{.url = url, .protocol = GetParam(), .tls_ca_file = "pki/out/root.pem"});
   }

   /**
    * Runs \p task until it is over, and not a step further: whatever is still queued once it is
    * over runs, but nothing that is waiting for something to happen. So the context has stopped
    * afterwards only if nothing of the task was left behind.
    */
   void run_until_done(Task<void> task)
   {
      bool done = false;
      launch(context.get_executor(), std::move(task), [&](const std::exception_ptr& ex) {
         EXPECT_FALSE(ex) << what(ex);
         done = true;
      });
      while (!done && context.run_one())
         ;
      ASSERT_TRUE(done);
      context.poll();
   }

   IoContext context;
   boost::urls::url url{"http://127.0.0.2/"};
};

INSTANTIATE_TEST_SUITE_P(Join, Join, ValuesIn(protocols()), NameGenerator);

// -------------------------------------------------------------------------------------------------

TEST_P(Join, WHEN_session_and_server_are_joined_THEN_nothing_of_them_is_left)
{
   run_until_done([&]() -> Task<void> {
      auto server = make_server();
      server.on_request(echo);
      auto client = make_client(server);

      auto session = check(co_await client.connect());
      auto message = check(co_await session.get(url));
      EXPECT_EQ(message.status_int(), 200);

      co_await session.join();
      EXPECT_FALSE(session);
      co_await server.join();
   }());

   EXPECT_TRUE(context.stopped()) << "the context has work left";
}

// -------------------------------------------------------------------------------------------------

//
// The handler would wait for ten seconds. Joining the server stops it, and every protocol does
// that -- HTTP/1.1, which awaits its handler inline, too.
//
TEST_P(Join, WHEN_server_is_joined_THEN_request_handler_is_stopped)
{
   bool started = false;
   std::optional<error_code> waited;

   run_until_done([&]() -> Task<void> {
      auto server = make_server();
      server.on_request([&](server::Request, server::Response) -> Task<void> {
         started = true;
         waited = co_await delay(10s);
      });
      auto client = make_client(server);

      auto session = check(co_await client.connect());
      auto request = check(co_await session.submit(url));
      check(co_await request.write_eof());
      co_await until([&] { return started; });

      const auto start = std::chrono::steady_clock::now();
      co_await server.join();
      EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);

      co_await session.join();
   }());

   ASSERT_TRUE(waited);
   EXPECT_EQ(*waited, errc::operation_canceled);
   EXPECT_TRUE(context.stopped()) << "the context has work left";
}

// -------------------------------------------------------------------------------------------------

//
// A join waits for the end of what it has stopped: a stop requested of the caller does not cut it
// short. The handler here takes its time to end, ignoring the join's stop request.
//
TEST_P(Join, WHEN_join_is_stopped_THEN_it_waits_all_the_same)
{
   bool started = false;
   bool finished = false;

   run_until_done([&]() -> Task<void> {
      auto server = make_server();
      server.on_request([&](server::Request, server::Response) -> Task<void> {
         started = true;
         const auto deadline = std::chrono::steady_clock::now() + 200ms;
         for (auto now = std::chrono::steady_clock::now(); now < deadline;
              now = std::chrono::steady_clock::now())
         {
            co_await reset_cancellation();
            co_await shielded(delay(deadline - now));
         }
         finished = true;
      });
      auto client = make_client(server);

      auto session = check(co_await client.connect());
      auto request = check(co_await session.submit(url));
      check(co_await request.write_eof());
      co_await until([&] { return started; });

      co_await stopped_after(10ms, server.join());
      EXPECT_TRUE(finished) << "the join returned before the handler was over";

      co_await session.join();
   }());

   EXPECT_TRUE(finished);
   EXPECT_TRUE(context.stopped()) << "the context has work left";
}

// =================================================================================================

//
// Plain QUIC: the connection handler on the server's side is joined with the server -- ended by the
// connection's close, or by the stop request, whichever comes first -- the client's connection is
// joined on its own.
//
TEST(QuicJoin, WHEN_connection_and_server_are_joined_THEN_nothing_of_them_is_left)
{
   setup_logging();
   IoContext context;
   constexpr std::string_view alpn = "anyhttp-test";

   bool started = false;
   std::optional<error_code> accepted;
   bool done = false;
   launch(
      context.get_executor(),
      [&]() -> Task<void> {
         server::Server server(context.get_executor(),
                               server::Config{.listen_address = "127.0.0.2", .port = 0});
         server.on_quic({.alpn = std::string(alpn)},
                        [&](quic::Connection connection) -> Task<void> {
                           started = true;
                           auto [ec, stream] = co_await connection.accept_stream();
                           accepted = ec;
                        });

         auto [ec, connection] = co_await quic::connect(
            context.get_executor(), "127.0.0.2", std::to_string(server.local_endpoint().port()),
            {.alpn = std::string(alpn), .tls_ca_file = "pki/out/root.pem"});
         EXPECT_FALSE(ec) << ec.message();
         co_await until([&] { return started; });

         co_await server.join();
         co_await connection.join();
         EXPECT_FALSE(connection);
      },
      [&](const std::exception_ptr& ex) {
         EXPECT_FALSE(ex) << what(ex);
         done = true;
      });

   while (!done && context.run_one())
      ;
   ASSERT_TRUE(done);
   context.poll();

   ASSERT_TRUE(accepted) << "the connection handler never got to accept";
   EXPECT_TRUE(*accepted) << "accepted a stream that was never opened";
   EXPECT_TRUE(context.stopped()) << "the context has work left";
}

// =================================================================================================
