#pragma once

#include "session.hpp"

#include "anyhttp/detail/flat_buffer.hpp"

#include <memory>
#include <optional>

namespace anyhttp
{

/// What a session starts with: the bytes read from the connection before it took over.
using Buffer = detail::FlatBuffer;

// =================================================================================================

class Session::Impl : public std::enable_shared_from_this<Session::Impl>
{
public:
   virtual ~Impl() {}
   virtual Executor get_executor() const noexcept = 0;
   virtual Protocol protocol() const noexcept = 0;
   virtual void async_submit(SubmitHandler&& handler, std::string_view method, boost::urls::url url,
                             const Fields& headers) = 0;

   /// async_submit() as a coroutine, see Reader::Impl::read_some().
   virtual IoTask<client::Request> submit(std::string method, boost::urls::url url, Fields headers)
   {
      co_return co_await initiate<Submit>([&](SubmitHandler handler) {
         async_submit(std::move(handler), method, std::move(url), headers);
      });
   }
   /// See Session::async_shutdown(). Only a client's session has that, a server's ends by itself.
   virtual IoTask<> shutdown()
   {
      co_return std::tuple{make_error_code(errc::operation_not_supported)};
   }
   /// \p data by value: a client launches this, which may start it after the caller's temporary
   /// is gone, as a strand of Asio's does.
   virtual Task<void> do_session(Buffer data) = 0;
   virtual void destroy() noexcept = 0;

   /// What a client's session runs on its own, its do_session(), so that Session::join() can wait
   /// for it. Made on first use, on the session's executor, which is where it is to be used.
   Scope& background()
   {
      if (!background_)
         background_.emplace(get_executor());
      return *background_;
   }

private:
   std::optional<Scope> background_;
};

// =================================================================================================

} // namespace anyhttp
