#include "test_fixtures.hpp"

#include "../src/apps/hq_interop.hpp"

#include "anyhttp/file_handler.hpp"
#include "anyhttp/net.hpp"
#include "anyhttp/quic.hpp"
#include "anyhttp/request_handlers.hpp"

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

using namespace testing;

// =================================================================================================

namespace
{

Task<void> handle(server::Request request, server::Response response)
{
   const std::string path = request.url().path();
   if (path == "/echo")
      co_await echo(std::move(request), std::move(response));
   else if (path.starts_with("/test/"))
      co_await serve_file(std::move(request), std::move(response), "test", "/test");
   else if (path == "/")
      co_await hello_world(std::move(response));
   else if (auto [ec] = co_await response.submit(404, {}); !ec)
      std::ignore = co_await response.write_eof(make_buffer(std::string_view("no such page")));
}

/// Reads \p reader to its end, or to the first error: what it had, and how it ended (success
/// for a clean end).
IoTask<std::string> read_all(Reader& reader)
{
   std::string body;
   std::array<char, 4096> buffer;
   for (;;)
   {
      auto [ec, n] = co_await reader.read_some(make_buffer(buffer));
      body.append(buffer.data(), n);
      if (ec)
         co_return std::tuple{ec == errors::eof ? error_code{} : ec, std::move(body)};
   }
}

} // namespace

// =================================================================================================

//
// HTTP/0.9 over QUIC, as the server program serves it, with a client of plain QUIC streams.
//
class HqInterop : public testing::Test
{
protected:
   void SetUp() override
   {
      setup_logging();
      server.emplace(context.get_executor(),
                     server::Config{.listen_address = "127.0.0.2", .port = 0});
      hq::serve(*server, handle);
   }

   /// Runs \p client on a connection of its own, then stops the server.
   void run(std::function<Task<void>(quic::Connection&)> client)
   {
      launch(
         context.get_executor(),
         [this, client = std::move(client)]() -> Task<void> {
            auto [ec, connection] = co_await quic::connect(
               context.get_executor(), "127.0.0.2", std::to_string(server->local_endpoint().port()),
               {.alpn = "hq-interop", .tls_ca_file = "pki/out/root.pem"});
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

   /// Sends \p request, all of it and the FIN, on a stream of its own, and reads the response.
   static IoTask<std::string> exchange(quic::Connection& connection, std::string request)
   {
      auto [ec, stream] = co_await connection.open_stream();
      if (ec)
         co_return std::tuple{ec, std::string{}};
      std::ignore = co_await stream.write_eof(make_buffer(request));
      auto [read_ec, body] = co_await read_all(stream);
      co_return std::tuple{read_ec, std::move(body)};
   }

   IoContext context;
   std::optional<server::Server> server;
};

// -------------------------------------------------------------------------------------------------

TEST_F(HqInterop, WHEN_page_is_requested_THEN_response_is_the_bare_body)
{
   run([](quic::Connection& connection) -> Task<void> {
      for (std::string request : {"GET /\r\n", "GET /\n", "GET /"})
      {
         auto [ec, body] = co_await exchange(connection, request);
         EXPECT_FALSE(ec) << ec.message();
         EXPECT_EQ(body, "Hello, World!\n");
      }
   });
}

//
// A client that takes its input from a terminal or a pipe sends the FIN when that ends, not with
// the request line. The file has to come before that.
//
TEST_F(HqInterop, WHEN_fin_is_held_back_THEN_file_is_served_anyway)
{
   run([](quic::Connection& connection) -> Task<void> {
      auto [ec, stream] = co_await connection.open_stream();
      EXPECT_FALSE(ec) << ec.message();
      const std::string request = "GET /test/data/64k\r\n";
      std::ignore = co_await stream.write(make_buffer(request));

      auto [read_ec, body] = co_await read_all(stream);
      EXPECT_FALSE(read_ec) << read_ec.message();
      EXPECT_EQ(body.size(), std::filesystem::file_size("test/data/64k"));
      std::ignore = co_await stream.write_eof();
   });
}

TEST_F(HqInterop, WHEN_status_is_an_error_THEN_stream_is_reset)
{
   run([](quic::Connection& connection) -> Task<void> {
      auto [ec, body] = co_await exchange(connection, "GET /nope\r\n");
      EXPECT_EQ(ec, errors::partial_message);
      EXPECT_EQ(body, "");
   });
}

TEST_F(HqInterop, WHEN_request_line_is_invalid_THEN_only_that_stream_is_reset)
{
   run([](quic::Connection& connection) -> Task<void> {
      for (std::string request :
           {std::string("POST / HTTP/1.1\r\n"), std::string("GET nowhere\r\n"), std::string(),
            "GET /" + std::string(5000, 'x') + "\r\n"})
      {
         auto [ec, body] = co_await exchange(connection, request);
         EXPECT_EQ(ec, errors::partial_message) << request.substr(0, 20);
      }
      auto [ec, body] = co_await exchange(connection, "GET /\r\n");
      EXPECT_FALSE(ec) << ec.message();
      EXPECT_EQ(body, "Hello, World!\n");
   });
}

TEST_F(HqInterop, WHEN_data_follows_the_request_line_THEN_echo_streams_it)
{
   run([](quic::Connection& connection) -> Task<void> {
      auto [ec, stream] = co_await connection.open_stream();
      EXPECT_FALSE(ec) << ec.message();

      // each part comes back before the next one is sent, the first with the request line
      std::string line = "GET /echo\r\n";
      for (std::string part : {"one", "two", "three"})
      {
         const std::string data = line + part;
         std::ignore = co_await stream.write(make_buffer(data));
         line.clear();
         std::string echoed;
         while (echoed.size() < part.size())
         {
            std::array<char, 64> buffer;
            auto [read_ec, n] = co_await stream.read_some(make_buffer(buffer));
            EXPECT_FALSE(read_ec) << read_ec.message();
            if (read_ec)
               co_return;
            echoed.append(buffer.data(), n);
         }
         EXPECT_EQ(echoed, part);
      }

      std::ignore = co_await stream.write_eof();
      auto [end_ec, rest] = co_await read_all(stream);
      EXPECT_FALSE(end_ec) << end_ec.message();
      EXPECT_EQ(rest, "");
   });
}

// =================================================================================================
