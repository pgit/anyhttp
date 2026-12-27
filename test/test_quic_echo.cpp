#include "test_fixtures.hpp"

#include "../src/apps/quic_echo.hpp"

#include "anyhttp/quic.hpp"

#include <array>
#include <optional>
#include <string>
#include <tuple>

using namespace testing;

// =================================================================================================

//
// The "echo" protocol, as the server program serves it, with a client of plain QUIC streams.
//
class QuicEcho : public testing::Test
{
protected:
   void SetUp() override
   {
      setup_logging();
      server.emplace(context.get_executor(),
                     server::Config{.listen_address = "127.0.0.2", .port = 0});
      quic_echo::serve(*server);
   }

   /// Runs \p client on a connection of its own, then stops the server.
   void run(std::function<Task<void>(quic::Connection&)> client)
   {
      launch(
         context.get_executor(),
         [this, client = std::move(client)]() -> Task<void> {
            auto [ec, connection] = co_await quic::connect(
               context.get_executor(), "127.0.0.2", std::to_string(server->local_endpoint().port()),
               {.alpn = "echo", .tls_ca_file = "pki/out/root.pem"});
            if (ec)
               throw_error(ec);
            co_await client(connection);
         },
         [this](const std::exception_ptr& ep) {
            if (ep)
               ADD_FAILURE() << what(ep);
            server.reset();
         });
      ::run(context);
   }

   /// Reads \p size bytes, or less if the stream ends or fails before that.
   static IoTask<std::string> read_n(Reader& reader, size_t size)
   {
      std::string data;
      std::array<char, 4096> buffer;
      while (data.size() < size)
      {
         auto [ec, n] = co_await reader.read_some(make_buffer(buffer));
         data.append(buffer.data(), n);
         if (ec)
            co_return std::tuple{ec, std::move(data)};
      }
      co_return std::tuple{error_code{}, std::move(data)};
   }

   IoContext context;
   std::optional<server::Server> server;
};

// -------------------------------------------------------------------------------------------------

TEST_F(QuicEcho, WHEN_data_is_sent_THEN_it_comes_back_before_the_end)
{
   run([](quic::Connection& connection) -> Task<void> {
      auto [ec, stream] = co_await connection.open_stream();
      EXPECT_FALSE(ec) << ec.message();

      for (std::string part : {std::string("one"), std::string("two"), std::string(100'000, 'x')})
      {
         auto [write_ec, written] = co_await stream.write(make_buffer(part));
         EXPECT_FALSE(write_ec) << write_ec.message();
         auto [read_ec, echoed] = co_await read_n(stream, part.size());
         EXPECT_FALSE(read_ec) << read_ec.message();
         EXPECT_TRUE(echoed == part);
      }

      std::ignore = co_await stream.write_eof();
      auto [end_ec, rest] = co_await read_n(stream, 1);
      EXPECT_EQ(end_ec, errors::eof);
      EXPECT_EQ(rest, "");
   });
}

TEST_F(QuicEcho, WHEN_stream_is_reset_THEN_echo_is_reset_and_connection_lives_on)
{
   run([](quic::Connection& connection) -> Task<void> {
      auto [ec, stream] = co_await connection.open_stream();
      EXPECT_FALSE(ec) << ec.message();
      const std::string data = "data";
      std::ignore = co_await stream.write(make_buffer(data));
      std::ignore = co_await read_n(stream, data.size());
      stream.reset_stream(1);
      auto [reset_ec, rest] = co_await read_n(stream, 1);
      EXPECT_EQ(reset_ec, errors::partial_message);

      auto [next_ec, next] = co_await connection.open_stream();
      EXPECT_FALSE(next_ec) << next_ec.message();
      std::ignore = co_await next.write_eof(make_buffer(data));
      auto [read_ec, echoed] = co_await read_n(next, data.size());
      EXPECT_FALSE(read_ec) << read_ec.message();
      EXPECT_EQ(echoed, data);
   });
}

// =================================================================================================
