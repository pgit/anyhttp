#include "test_fixtures.hpp"

#include "anyhttp/file_handler.hpp"
#include "anyhttp/request_handlers.hpp"

#include <filesystem>
#include <fstream>

using namespace testing;

// =================================================================================================

//
// serve_file() mounted on "/custom", serving a directory tree created fresh for each testcase.
//
class FileHandler : public ClientAsync
{
public:
   void SetUp() override
   {
      base = std::filesystem::temp_directory_path() /
             std::format("anyhttp-file-handler-{}", ::getpid());
      root = base / "docroot";
      std::filesystem::remove_all(base);
      std::filesystem::create_directories(root / "sub");

      write(root / "hello.txt", "Hello, File!");
      write(root / "empty.txt", "");
      write(root / "sub" / "nested.txt", "Nested!");
      write(root / "large.bin", std::string(256_k, 'x'));
      write(root / "secret.txt", "no peeking");
      write(root / "er.txt", "leaked"); // what "/customer.txt" resolves to without a segment check
      std::filesystem::permissions(root / "secret.txt", std::filesystem::perms::none);
      std::filesystem::create_symlink(base / "outside.txt", root / "escape.txt");

      // just outside the root, reachable only by escaping it -- so a missing check shows up as
      // content served instead of a 404
      write(base / "outside.txt", "outside");

      ClientAsync::SetUp();

      requestHandler = [this](server::Request request, server::Response response) -> Task<void> {
         co_await serve_file(std::move(request), std::move(response), root, "/custom");
      };
   }

   void TearDown() override
   {
      ClientAsync::TearDown();
      std::filesystem::remove_all(base);
   }

   static void write(const std::filesystem::path& path, std::string_view content)
   {
      std::ofstream(path, std::ios::binary).write(content.data(), content.size());
   }

   /// Requests \p target and returns the whole response, body and all.
   Task<client::Message> get(Session& session, boost::urls::url target)
   {
      co_return check(co_await session.get(std::move(target)));
   }

   Task<client::Message> get(Session& session, std::string_view path)
   {
      co_return co_await get(session, boost::urls::url(url).set_path(path));
   }

   /// Target with a percent-encoded path, passed to the server as-is.
   boost::urls::url encoded(std::string_view path) const
   {
      auto target = boost::urls::url(url);
      target.set_encoded_path(path);
      return target;
   }

protected:
   std::filesystem::path base; ///< holds the docroot and the file just outside of it
   std::filesystem::path root; ///< what serve_file() is mounted on
};

// -------------------------------------------------------------------------------------------------

INSTANTIATE_TEST_SUITE_P(FileHandler, FileHandler, ValuesIn(protocols()), NameGenerator);

// =================================================================================================

TEST_P(FileHandler, WHEN_file_exists_THEN_serves_content)
{
   clientSession = [this](Session session) -> Task<void> {
      auto message = co_await get(session, "/custom/hello.txt");
      EXPECT_EQ(message.status_int(), 200);
      EXPECT_EQ(message.body(), "Hello, File!");
   };
}

TEST_P(FileHandler, WHEN_file_is_in_subdirectory_THEN_serves_content)
{
   clientSession = [this](Session session) -> Task<void> {
      auto message = co_await get(session, "/custom/sub/nested.txt");
      EXPECT_EQ(message.status_int(), 200);
      EXPECT_EQ(message.body(), "Nested!");
   };
}

//
// An empty file cannot be mmap()ed at all, and must not send the empty buffer that already means
// EOF twice.
//
TEST_P(FileHandler, WHEN_file_is_empty_THEN_serves_empty_body)
{
   clientSession = [this](Session session) -> Task<void> {
      auto message = co_await get(session, "/custom/empty.txt");
      EXPECT_EQ(message.status_int(), 200);
      EXPECT_THAT(message.body(), IsEmpty());
   };
}

//
// Large enough that a single async_write() spans many QUIC packets, so the HTTP/3 write path has
// to keep handing out the caller's buffer across several write_pkt() rounds.
//
TEST_P(FileHandler, WHEN_file_is_large_THEN_serves_all_of_it)
{
   clientSession = [this](Session session) -> Task<void> {
      auto message = co_await get(session, "/custom/large.bin");
      EXPECT_EQ(message.status_int(), 200);
      EXPECT_EQ(message.body(), std::string(256_k, 'x'));
   };
}

//
// The response must not wait for the end of the request, which this client sends only once it has
// seen all of the response. The session has to be good for another request after that.
//
TEST_P(FileHandler, WHEN_request_is_not_ended_THEN_responds_anyway)
{
   clientSession = [this](Session session) -> Task<void> {
      for (auto [path, status, content] : {std::tuple{"/custom/hello.txt", 200, "Hello, File!"},
                                           std::tuple{"/custom/nope.txt", 404, ""}})
      {
         auto target = boost::urls::url(url).set_path(path);
         auto request = check(co_await session.submit(target, {}));
         auto response = check(co_await request.get_response());
         EXPECT_EQ(response.status_code(), status);
         auto body = co_await read(response);
         EXPECT_EQ(body, content);
         check(co_await request.write_eof());
      }

      auto message = co_await get(session, "/custom/hello.txt");
      EXPECT_EQ(message.body(), "Hello, File!");
   };
}

//
// A body that nobody asked for is read all the same: over HTTP/1.1, what is left of it would cost
// the connection, and with it the second request.
//
TEST_P(FileHandler, WHEN_request_has_a_body_THEN_session_stays_usable)
{
   clientSession = [this](Session session) -> Task<void> {
      const std::string upload(64_k, 'u');
      auto target = boost::urls::url(url).set_path("/custom/large.bin");
      auto request = check(co_await session.submit(target, {}));
      check(co_await request.write_eof(make_buffer(upload)));
      auto response = check(co_await request.get_response());
      EXPECT_EQ(response.status_code(), 200);
      auto body = co_await read(response);
      EXPECT_EQ(body, std::string(256_k, 'x'));

      auto message = co_await get(session, "/custom/hello.txt");
      EXPECT_EQ(message.body(), "Hello, File!");
   };
}

TEST_P(FileHandler, WHEN_file_does_not_exist_THEN_error_404)
{
   clientSession = [this](Session session) -> Task<void> {
      auto message = co_await get(session, "/custom/missing.txt");
      EXPECT_EQ(message.status_int(), 404);
      EXPECT_THAT(message.body(), IsEmpty());
   };
}

//
// A directory can be open()ed but not mapped, and we do not serve listings.
//
TEST_P(FileHandler, WHEN_path_is_a_directory_THEN_error_404)
{
   clientSession = [this](Session session) -> Task<void> {
      EXPECT_EQ((co_await get(session, "/custom/sub")).status_int(), 404);
      EXPECT_EQ((co_await get(session, "/custom/")).status_int(), 404);
   };
}

TEST_P(FileHandler, WHEN_path_escapes_the_root_THEN_error_404)
{
   clientSession = [this](Session session) -> Task<void> {
      EXPECT_EQ((co_await get(session, "/custom/../outside.txt")).status_int(), 404);
      EXPECT_EQ((co_await get(session, "/custom/sub/../../outside.txt")).status_int(), 404);
      EXPECT_EQ((co_await get(session, encoded("/custom/%2e%2e/outside.txt"))).status_int(), 404);
   };
}

//
// weakly_canonical() resolves the link, so a link out of the root is caught like any other escape.
//
TEST_P(FileHandler, WHEN_symlink_points_outside_the_root_THEN_error_404)
{
   clientSession = [this](Session session) -> Task<void> {
      EXPECT_EQ((co_await get(session, "/custom/escape.txt")).status_int(), 404);
   };
}

//
// The mount prefix must match whole path segments, not just any leading characters: stripping
// "/custom" off "/customer.txt" would otherwise serve "er.txt" out of the docroot.
//
TEST_P(FileHandler, WHEN_prefix_matches_mid_segment_THEN_error_404)
{
   clientSession = [this](Session session) -> Task<void> {
      auto message = co_await get(session, "/customer.txt");
      EXPECT_EQ(message.status_int(), 404);
      EXPECT_THAT(message.body(), IsEmpty());
      EXPECT_EQ((co_await get(session, "/customer/hello.txt")).status_int(), 404);
   };
}

TEST_P(FileHandler, WHEN_file_is_not_readable_THEN_error_403)
{
   if (::geteuid() == 0)
      GTEST_SKIP() << "running as root, permissions do not apply";

   clientSession = [this](Session session) -> Task<void> {
      auto message = co_await get(session, "/custom/secret.txt");
      EXPECT_EQ(message.status_int(), 403);
      EXPECT_THAT(message.body(), IsEmpty());
   };
}

TEST_P(FileHandler, WHEN_same_file_is_requested_twice_THEN_serves_it_twice)
{
   clientSession = [this](Session session) -> Task<void> {
      EXPECT_EQ((co_await get(session, "/custom/hello.txt")).body(), "Hello, File!");
      EXPECT_EQ((co_await get(session, "/custom/hello.txt")).body(), "Hello, File!");
   };
}

// =================================================================================================
