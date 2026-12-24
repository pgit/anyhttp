#pragma once

//
// "hq-interop": HTTP/0.9 over QUIC, as the QUIC interop tests speak it. Every request is a stream
// of its own: "GET /path\r\n" and FIN one way, the bare body and FIN the other. There is no status
// and there are no fields, so this is not something the HTTP/1.1 backend could parse or generate.
// Instead, a plain QUIC stream is dressed up as a Request and a Response here, for the same
// RequestHandler that serves the real HTTP versions.
//
// All it takes is Server::on_quic() and the interfaces a protocol backend implements.
//

#include "anyhttp/quic.hpp"
#include "anyhttp/server.hpp"
#include "anyhttp/server_impl.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/system/result.hpp>
#include <boost/url/parse.hpp>
#include <boost/url/url.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace hq
{

using namespace anyhttp;

//
// The incoming half: what follows the request line, up to the FIN, is the body. HTTP/0.9 has none,
// but the stream does not mind, and that is what makes /echo work. It starts with what has been
// read along with the request line already.
//
class RequestImpl : public server::Request::Impl
{
public:
   RequestImpl(Reader reader, boost::urls::url url, std::string body)
      : reader_(std::move(reader)), url_(std::move(url)), body_(std::move(body))
   {
   }

   Executor get_executor() const noexcept override { return reader_.get_executor(); }
   std::string log_prefix() const override { return reader_.log_prefix(); }
   std::optional<size_t> content_length() const noexcept override { return std::nullopt; }
   std::string_view method() const noexcept override { return "GET"; }
   boost::url_view url() const override { return url_; }
   const Fields& fields() const override { return fields_; }
   void detach() override {}

   IoTask<size_t> read_some(boost::asio::mutable_buffer buffer) override
   {
      if (buffer.size() == 0)
         co_return std::tuple{error_code{}, size_t{0}};
      if (!body_.empty())
      {
         const size_t n = boost::asio::buffer_copy(buffer, boost::asio::buffer(body_));
         body_.erase(0, n);
         co_return std::tuple{error_code{}, n};
      }
      auto [ec, n] = co_await reader_.read_some(MutableBuffer{buffer.data(), buffer.size()});
      co_return std::tuple{ec, n};
   }
   void async_read_some(boost::asio::mutable_buffer buffer, ReadSomeHandler&& handler) override
   {
      launch(get_executor(), read_some(buffer), std::move(handler));
   }

private:
   Reader reader_;
   boost::urls::url url_;
   Fields fields_;
   std::string body_; // what is left of what came with the request line
};

/// The outgoing half: the body goes out as it is, status and fields are dropped.
class ResponseImpl : public server::Response::Impl
{
public:
   explicit ResponseImpl(quic::Stream stream) : stream_(std::move(stream)) {}

   Executor get_executor() const noexcept override { return stream_.get_executor(); }
   std::string log_prefix() const override { return stream_.log_prefix(); }
   void content_length(std::optional<size_t>) override {}
   void detach() override {}

   void async_submit(StatusHandler&& handler, unsigned int status, const Fields&) override
   {
      //
      // Without a status, an error would look like a file that happens to be empty. Resetting the
      // stream is the only way to tell, and leaves no place for the body of the error.
      //
      logd("[{}] {}", log_prefix(), status);
      if (status >= 400)
      {
         failed_ = true;
         stream_.reset_stream(status);
      }
      std::move(handler)(error_code{});
   }

   IoTask<size_t> write(boost::asio::const_buffer buffer, bool eof) override
   {
      if (failed_)
         co_return std::tuple{error_code{}, buffer.size()};
      const ConstBuffer data{buffer.data(), buffer.size()};
      auto [ec, n] = co_await (eof ? stream_.write_eof(data) : stream_.write(data));
      co_return std::tuple{ec, n};
   }
   void async_write(WriteHandler&& handler, boost::asio::const_buffer buffer, bool eof) override
   {
      launch(get_executor(), write(buffer, eof), std::move(handler));
   }

private:
   quic::Stream stream_; // its Reader has moved to the RequestImpl
   bool failed_ = false; // reset for an error status, what is written is dropped
};

/// Reads the request line, up to the end of the line or of the stream. What has been read of the
/// body along with it goes to \p rest.
inline IoTask<std::string> read_request_line(Reader& reader, std::string& rest)
{
   constexpr size_t max_size = 4096;

   std::string line;
   std::array<char, 4096> buffer;
   for (;;)
   {
      auto [ec, n] = co_await reader.read_some(make_buffer(buffer));
      line.append(buffer.data(), n);
      const auto end = line.find('\n');
      if (std::min(end, line.size()) > max_size)
         co_return std::tuple{errors::header_limit, std::string{}};
      if (end != line.npos)
      {
         rest = line.substr(end + 1);
         line.resize(end);
      }
      else if (ec && ec != errors::eof)
         co_return std::tuple{ec, std::string{}};
      else if (!ec)
         continue;

      if (line.ends_with('\r'))
         line.pop_back();
      co_return std::tuple{error_code{}, std::move(line)};
   }
}

/// The target of a request line, which is all there is to it.
inline boost::system::result<boost::urls::url> parse_request_line(std::string_view line)
{
   constexpr std::string_view get = "GET ";
   if (!line.starts_with(get))
      return make_error_code(errc::invalid_argument);
   return boost::urls::parse_origin_form(line.substr(get.size()));
}

/// Serves the one request of \p stream with \p handler.
inline Task<void> serve_stream(quic::Stream stream, server::RequestHandler handler)
{
   constexpr uint64_t bad_request = 400;

   std::string body;
   auto [ec, line] = co_await read_request_line(stream, body);
   if (ec)
   {
      logw("[{}] reading the request line: {}", stream.log_prefix(), ec.message());
      stream.reset_stream(bad_request);
      co_return;
   }

   logd("[{}] {:?}", stream.log_prefix(), line);
   auto url = parse_request_line(line);
   if (!url)
   {
      logw("[{}] malformed request line: {:?}", stream.log_prefix(), line);
      stream.reset_stream(bad_request);
      co_return;
   }

   Reader reader{std::move(static_cast<Reader&>(stream))};
   server::Request request{
      std::make_shared<RequestImpl>(std::move(reader), std::move(*url), std::move(body))};
   server::Response response{std::make_shared<ResponseImpl>(std::move(stream))};
   co_await handler(std::move(request), std::move(response));
}

/// Serves "hq-interop" on the server's UDP port, next to HTTP/3, with \p handler.
inline void serve(server::Server& server, server::RequestHandler handler)
{
   server.on_quic({.alpn = "hq-interop"}, [handler](quic::Connection connection) -> Task<void> {
      for (;;)
      {
         auto [ec, stream] = co_await connection.accept_stream();
         if (ec)
            co_return; // the connection is over
         launch(connection.get_executor(), serve_stream(std::move(stream), handler),
                [prefix = connection.log_prefix()](const std::exception_ptr& ex) {
                   if (ex)
                      logw("[{}] request handler: {}", prefix, what(ex));
                });
      }
   });
}

} // namespace hq
