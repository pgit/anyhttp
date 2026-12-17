#include "anyhttp/session.hpp"
#include "anyhttp/literals.hpp"
#include "anyhttp/session_impl.hpp"

#include <boost/asio/buffer.hpp>

#include <array>
#include <string>
#include <string_view>

using namespace boost::asio;

namespace anyhttp
{

// =================================================================================================

Session::Session(std::shared_ptr<Session::Impl> impl) : impl(std::move(impl))
{
   // logd("Session::ctor: use_count={}", impl_.use_count());
}

// -------------------------------------------------------------------------------------------------

Session::Session(Session&& other) noexcept : impl(std::move(other.impl))
{
   // logd("Session::move: use_count={}", impl_.use_count());
}

Session& Session::operator=(Session&& other) noexcept
{
   //
   // The session assigned over ends as a destroyed one does: dropping the handle alone would leave
   // its connection open, as do_session() holds on to it.
   //
   if (this != &other)
   {
      reset();
      impl = std::move(other.impl);
   }
   return *this;
}

void Session::reset() noexcept
{
   if (impl)
   {
      impl->destroy();
      impl.reset();
   }
}

Session::~Session() { reset(); }

namespace
{
Task<void> join_session(std::shared_ptr<Session::Impl> impl)
{
   if (impl)
      co_await impl->background().join();
}
} // namespace

//
// The connection is ended at the call, not once the wait is awaited, see Server::Impl::join().
//
Task<void> Session::join()
{
   if (impl)
      impl->destroy();
   return join_session(std::exchange(impl, nullptr));
}

// -------------------------------------------------------------------------------------------------

Executor Session::get_executor() const noexcept { return impl->get_executor(); }

Protocol Session::protocol() const noexcept { return impl->protocol(); }

// =================================================================================================

namespace
{

//
// GET and HEAD have no body as a rule, and saying so with a "Content-Length: 0" keeps HTTP/1.1 from
// framing one as chunked -- which would leave the request incomplete until its write_eof(), and the
// session unable to take another one until then.
//
Fields framed(std::string_view method, Fields headers)
{
   using boost::http::field;
   if ((method == "GET" || method == "HEAD") && !headers.count(field::content_length) &&
       !headers.count(field::transfer_encoding))
      headers.set(field::content_length, "0");
   return headers;
}

} // namespace

#if ANYHTTP_ASIO
void Session::async_submit_any(SubmitHandler&& handler, std::string_view method,
                               boost::urls::url url, const Fields& headers)
{
   impl->async_submit(std::move(handler), method, std::move(url), framed(method, headers));
}
#endif

// =================================================================================================

namespace
{

//
// The whole of async_get(), as the coroutine it reads best as: submit, end the empty request
// body, wait for the response, read all of it. Its result is what Session::get() yields, so every
// error is reported, not thrown.
//
// The implementation is held by shared_ptr: a Session released while the GET is still in flight
// must not pull the ground out from under the operations still running on it.
//
IoTask<client::Message> get_message(std::shared_ptr<Session::Impl> session, boost::urls::url url,
                                    Fields headers)
{
   //
   // What an error leaves behind: an empty message with a status of 0, rather than the 200 a
   // default-constructed response would claim.
   //
   auto failed = [](error_code ec) {
      client::Message message;
      message.set_start_line(0, "");
      return std::tuple{ec, std::move(message)};
   };

   auto [ec, request] =
      co_await session->submit("GET", std::move(url), framed("GET", std::move(headers)));
   if (ec)
      co_return failed(ec);

   if (auto [ec, n] = co_await request.write_eof(); ec)
      co_return failed(ec);

   auto [response_ec, response] = co_await request.get_response();
   if (response_ec)
      co_return failed(response_ec);

   client::Message message;
   const auto status_code = static_cast<unsigned short>(response.status_code());
   message.set_start_line(status_code, reason_phrase(status_code));
   for (auto&& field : response.fields())
      message.append(field.name, field.value); // append(), so repeated fields survive

   auto& body = message.body();
   std::array<char, 16_k> buffer;
   for (;;)
   {
      auto [ec, n] = co_await response.read_some(make_buffer(buffer));
      body.append(buffer.data(), n);

      if (ec == errors::eof)
         break;
      else if (ec)
         co_return failed(ec);
   }

   logd("async_get: {} {}, {} bytes", message.status_int(), message.reason(), body.size());
   co_return std::tuple{error_code{}, std::move(message)};
}

} // namespace

namespace
{

// The implementation is held by shared_ptr for the same reason as in get_message().
IoTask<> shutdown_session(std::shared_ptr<Session::Impl> session)
{
   co_return co_await session->shutdown();
}

} // namespace

IoTask<> Session::shutdown() { return shutdown_session(impl); }

#if ANYHTTP_ASIO
void Session::async_shutdown_any(SessionShutdownHandler&& handler)
{
   launch(impl->get_executor(), shutdown_session(impl), std::move(handler));
}
#endif

IoTask<client::Request> Session::submit(boost::urls::url target, Fields headers)
{
   return impl->submit("POST", std::move(target), std::move(headers));
}

IoTask<client::Request> Session::submit(std::string_view method, boost::urls::url target,
                                        Fields headers)
{
   return impl->submit(std::string(method), std::move(target), framed(method, std::move(headers)));
}

IoTask<client::Message> Session::get(boost::urls::url url, Fields headers)
{
#if ANYHTTP_COROSIO
   //
   // A task runs on its caller's executor. This one runs on the session's -- its strand, if it
   // has one -- as async_get_any() does with ASIO, and the caller resumes on its own afterwards.
   //
   co_return co_await capy::run(impl->get_executor())(
      get_message(impl, std::move(url), std::move(headers)));
#else
   return get_message(impl, std::move(url), std::move(headers));
#endif
}

#if ANYHTTP_ASIO
void Session::async_get_any(GetHandler&& handler, boost::urls::url url, const Fields& headers)
{
   launch(get_executor(), get_message(impl, std::move(url), headers), std::move(handler));
}
#endif

// =================================================================================================

} // namespace anyhttp
