//
// The bridge to Asio, include/anyhttp/ext/asio/: a server and a client on an io_context of Asio's,
// with no event loop of corosio's, and a coroutine of Asio's that awaits anyhttp's through
// capy_spawn(). ANYHTTP_TEST_ASIO_LOOP runs all the other tests that way, too.
//
#include "test_fixtures.hpp"

#if ANYHTTP_COROSIO

#include "anyhttp/ext/asio/capy_spawn.hpp"
#include "anyhttp/ext/asio/io_backend.hpp"
#include "anyhttp/request_handlers.hpp"

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/thread_pool.hpp>

#include <array>
#include <chrono>
#include <exception>
#include <format>
#include <future>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <tuple>
#include <vector>

using namespace testing;

// =================================================================================================

class AsioBridge : public TestWithParam<Protocol>
{
protected:
   void SetUp() override { setup_logging(); }
};

INSTANTIATE_TEST_SUITE_P(AsioBridge, AsioBridge, ValuesIn(protocols()), NameGenerator);

/// An executor of Asio's is all it takes: its context has the backend for Asio, see backend_of().
TEST_P(AsioBridge, WHEN_asio_coroutine_awaits_a_request_THEN_it_gets_the_response)
{
   boost::asio::io_context context;
   const auto executor = context.get_executor();

   server::Server server(Executor(asio_executor(executor)),
                         server::Config{.listen_address = "127.0.0.2", .port = 0});
   server.on_request(echo);

   const boost::urls::url url(std::format("http://127.0.0.2:{}/", server.local_endpoint().port()));
   client::Client client(
      Executor(asio_executor(executor)),
      client::Config{.url = url, .protocol = GetParam(), .tls_ca_file = "pki/out/root.pem"});

   auto get = [&]() -> Task<unsigned> {
      auto session = check(co_await client.connect());
      auto message = check(co_await session.get(url));
      co_await session.join();
      co_return message.status_int();
   };

   unsigned status = 0;
   std::exception_ptr error;
   boost::asio::co_spawn(
      executor,
      [&]() -> boost::asio::awaitable<void> {
         std::tie(error, status) =
            co_await capy_spawn(executor)(get(), boost::asio::as_tuple(boost::asio::use_awaitable));
         std::tie(std::ignore) = co_await capy_spawn(executor)(
            server.join(), boost::asio::as_tuple(boost::asio::use_awaitable));
      },
      boost::asio::detached);
   context.run();

   EXPECT_FALSE(error);
   EXPECT_EQ(status, 200);
}

//
// A stop may come from any thread, while the operation is being started, too: a server that goes
// stops its sessions, which run on strands of their own, as with MULTITHREADED. One that came
// before the operation had a handler was lost, and the session waited for good.
//
// The stop comes from this thread, a little later each time, while the coroutine starts the wait
// on the thread of the io_context.
//
TEST(AsioBridge, WHEN_stop_is_requested_on_another_thread_THEN_operation_is_canceled)
{
   boost::asio::io_context context;
   auto work = boost::asio::make_work_guard(context);
   std::jthread thread([&] { context.run(); });

   for (int i = 0; i < 2000; ++i)
   {
      boost::asio::steady_timer timer(context, std::chrono::hours(1));
      std::stop_source stop;
      std::promise<error_code> done;
      auto future = done.get_future();
      auto wait = [&]() -> Task<void> {
         auto [ec] = co_await timer.async_wait(detail::use_capy);
         done.set_value(ec);
      };
      boost::capy::run_async(asio_executor(context.get_executor()), stop.get_token())(wait());

      const auto later = std::chrono::steady_clock::now() + std::chrono::microseconds(i % 100);
      while (std::chrono::steady_clock::now() < later)
         ;
      stop.request_stop();

      if (future.wait_for(5s) != std::future_status::ready)
      {
         // The wait would go on for an hour: what is left of it, Asio destroys with the context.
         context.stop();
         thread.join();
         FAIL() << "the stop was lost in round " << i;
      }
      EXPECT_EQ(future.get(), errors::canceled);
   }

   work.reset();
}

//
// Once a write has failed, as it does when the peer resets the connection, the next one fails as
// well, and so does every read after the first that fails. Asio before 1.40 (Boost 1.93) has them
// wait for an event that a closed socket never gives: TLS writes what is left after a failed write
// when it reads next, and that waited forever. See detail::failed_once.
//
TEST(AsioBridge, WHEN_read_or_write_has_failed_THEN_next_one_fails_too)
{
   using boost::asio::ip::tcp;
   boost::asio::io_context context;
   tcp::acceptor acceptor(context, {boost::asio::ip::make_address("127.0.0.2"), 0});
   tcp::socket socket(context), peer(context);
   socket.connect(acceptor.local_endpoint());
   acceptor.accept(peer);
   asio_transport transport(std::move(socket));

   bool done = false;
   auto test = [&]() -> Task<void> {
      std::vector<char> data(1 << 20);
      std::array<char, 100> some;
      auto [ec, n] = co_await transport.write_some(capy::const_buffer(data.data(), data.size()));
      EXPECT_FALSE(ec);

      // What the peer leaves unread has it reset the connection when it closes.
      peer.read_some(boost::asio::buffer(some));
      peer.close();
      for (int i = 0; i < 100 && !ec; ++i)
         std::tie(ec, n) =
            co_await transport.write_some(capy::const_buffer(data.data(), data.size()));
      EXPECT_TRUE(ec);

      std::tie(ec, n) = co_await transport.write_some(capy::const_buffer(data.data(), data.size()));
      EXPECT_TRUE(ec) << "the write after the failed one";
      for (int i = 0; i < 2; ++i)
      {
         std::tie(ec, n) = co_await transport.read_some(capy::mutable_buffer(some.data(), 100));
         EXPECT_TRUE(ec) << "read " << i;
      }
      done = true;
   };
   boost::capy::run_async(asio_executor(context.get_executor()), std::stop_token())(test());

   context.run_for(10s);
   EXPECT_TRUE(done) << "an operation after a failed one did not complete";
}

/// A context that is neither corosio's nor Asio's has no backend to find.
TEST(AsioBridge, WHEN_context_has_no_backend_THEN_backend_of_throws)
{
   boost::capy::thread_pool pool(1);
   EXPECT_THROW(std::ignore = backend_of(pool.get_executor()), std::invalid_argument);
}

// =================================================================================================

#endif // ANYHTTP_COROSIO
