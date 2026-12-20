// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Peter Eisenlohr
// SPDX-License-Identifier: BSL-1.0

//
// use_capy, a completion token that makes an awaitable of Capy's out of an operation of Asio's:
//
//    auto [ec] = co_await timer.async_wait(use_capy);
//
// After nativepg's use_capy.hpp, https://github.com/anarthal/nativepg/pull/157, which is after the
// example of Capy.
//
#pragma once

// The bridge is for the COROSIO build, whose runtime it adapts Asio to: on ASIO, this is empty.
#include "anyhttp/config.hpp"

#if ANYHTTP_COROSIO

#include "anyhttp/runtime.hpp"

#include <boost/asio/async_result.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/deferred.hpp>
#include <boost/asio/error.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/results.hpp>
#include <boost/system/error_code.hpp>

#include <cerrno>
#include <coroutine>
#include <optional>
#include <stop_token>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>

namespace anyhttp::inline corosio::detail
{

//
// An error of Asio's, as corosio would have reported it, which is what anyhttp compares against: an
// errno in std::system_category(), capy's error::canceled and error::eof, and the errors of
// getaddrinfo() as generic ones, as corosio's resolver has them.
//
inline error_code from_asio(const boost::system::error_code& ec)
{
   namespace error = boost::asio::error;
   if (!ec)
      return {};
   if (ec == error::operation_aborted)
      return errors::canceled;
   if (ec == error::eof)
      return errors::eof;
   if (ec == error::host_not_found)
      return std::make_error_code(std::errc::no_such_device_or_address);
   if (ec == error::host_not_found_try_again)
      return std::make_error_code(std::errc::resource_unavailable_try_again);
   if (ec == error::no_recovery)
      return std::make_error_code(std::errc::io_error);
   if (ec == error::service_not_found)
      return std::make_error_code(std::errc::invalid_argument);
   if (ec.category() == boost::system::system_category())
   {
      if (ec.value() == ENOTSUP)
         return std::make_error_code(std::errc::operation_not_supported);
      return {ec.value(), std::system_category()};
   }
   return ec;
}

//
// A stop request, as a cancellation of Asio's. A cancellation signal is for one thread at a time,
// and here that is the strand of the operation: whatever requests the stop has to be on it.
//
struct asio_cancellation
{
   struct emit
   {
      boost::asio::cancellation_signal& signal;
      void operator()() const noexcept { signal.emit(boost::asio::cancellation_type::terminal); }
   };

   explicit asio_cancellation(const std::stop_token& token) : on_stop(token, emit{signal}) {}

   boost::asio::cancellation_signal signal;
   std::stop_callback<emit> on_stop; // goes first, so that the signal is there while it runs
};

//
// The operation 'Op', which is a deferred one, with the completion signature
// void(boost::system::error_code, Ts...).
//
template <typename Op, typename... Ts>
class asio_awaitable
{
public:
   explicit asio_awaitable(Op op) : op_(std::move(op)) {}

   //
   // Only ever moved before it is awaited, when there is nothing but the operation.
   //
   asio_awaitable(asio_awaitable&& other) noexcept : op_(std::move(other.op_)) {}

   bool await_ready() const noexcept { return false; }

   std::coroutine_handle<> await_suspend(std::coroutine_handle<> h,
                                         const boost::capy::await_context* env)
   {
      //
      // A cancellation that comes before the operation is lost on Asio.
      //
      if (env->stop_token.stop_requested())
      {
         result_.emplace(errors::canceled, Ts{}...);
         return h;
      }

      cancellation_.emplace(env->stop_token);

      //
      // Posted to the executor of the coroutine, as the handler runs on that of the I/O object. A
      // handler that Asio destroys without running it, as the context does when it goes, unwinds
      // the coroutine.
      //
      auto handler = [this, executor = env->executor,
                      chain = env->park(h)](boost::system::error_code ec, Ts... values) mutable {
         result_.emplace(from_asio(ec), std::move(values)...);
         executor.post(std::move(chain));
      };

      try
      {
         std::move(op_)(
            boost::asio::bind_cancellation_slot(cancellation_->signal.slot(), std::move(handler)));
      }
      catch (...)
      {
         // The handler is gone, and has the coroutine unwound: there is nobody to tell.
      }
      return std::noop_coroutine();
   }

   results<Ts...> await_resume()
   {
      cancellation_.reset();
      return std::move(*result_);
   }

private:
   Op op_;
   // Empty until there is one: a value of the operation, such as an accepted socket, may have no
   // default constructor.
   std::optional<results<Ts...>> result_;
   std::optional<asio_cancellation> cancellation_;
};

struct use_capy_t
{
};

inline constexpr use_capy_t use_capy;

} // namespace anyhttp::inline corosio::detail

template <typename... Ts>
class boost::asio::async_result<anyhttp::corosio::detail::use_capy_t,
                                void(boost::system::error_code, Ts...)>
{
public:
   template <typename Initiation, typename... Args>
   static auto initiate(Initiation&& initiation, anyhttp::corosio::detail::use_capy_t,
                        Args&&... args)
   {
      auto op = async_initiate<const deferred_t&, void(boost::system::error_code, Ts...)>(
         std::forward<Initiation>(initiation), deferred, std::forward<Args>(args)...);
      return anyhttp::corosio::detail::asio_awaitable<decltype(op), std::decay_t<Ts>...>(
         std::move(op));
   }
};

#endif // ANYHTTP_COROSIO
