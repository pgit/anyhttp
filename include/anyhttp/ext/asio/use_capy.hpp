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
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/results.hpp>
#include <boost/system/error_code.hpp>

#include <atomic>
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
// A stop request, as a cancellation of Asio's. It may come on any thread, at any time: before the
// operation has a handler to cancel, it is kept, and emitted once the operation has started.
// Emitting after the operation is complete does nothing, as Asio's operations look themselves up
// under a lock to cancel them.
//
class asio_cancellation
{
public:
   explicit asio_cancellation(const std::stop_token& token) : on_stop_(token, on_stop{*this}) {}

   boost::asio::cancellation_slot slot() { return signal_.slot(); }

   /// The operation has its handler: a stop that came before reaches it now.
   void started()
   {
      auto expected = starting;
      if (!state_.compare_exchange_strong(expected, running, std::memory_order_acq_rel))
         emit();
   }

private:
   enum state : unsigned char
   {
      starting,
      running,
      stopping
   };

   struct on_stop
   {
      asio_cancellation& self;
      void operator()() const noexcept
      {
         auto expected = starting;
         if (!self.state_.compare_exchange_strong(expected, stopping, std::memory_order_acq_rel))
            self.emit();
      }
   };

   void emit() noexcept { signal_.emit(boost::asio::cancellation_type::terminal); }

   std::atomic<state> state_{starting};
   boost::asio::cancellation_signal signal_;
   std::stop_callback<on_stop> on_stop_; // the last, so that it goes before what it uses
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
      // Posted to the executor of the coroutine, as the handler runs on that of the I/O object, by
      // the handler or by what is left of this function, whichever comes last: until then, this
      // is still in use. A handler that Asio destroys without running it, as the context does when
      // it goes, unwinds the coroutine.
      //
      auto handler = [this, executor = env->executor,
                      chain = env->park(h)](boost::system::error_code ec, Ts... values) mutable {
         result_.emplace(from_asio(ec), std::move(values)...);
         chain_ = std::move(chain);
         if (done_.exchange(true, std::memory_order_acq_rel))
            executor.post(std::move(chain_));
      };

      try
      {
         std::move(op_)(
            boost::asio::bind_cancellation_slot(cancellation_->slot(), std::move(handler)));
      }
      catch (...)
      {
         // The handler is gone, and has the coroutine unwound: there is nobody to tell.
         return std::noop_coroutine();
      }

      cancellation_->started();
      if (done_.exchange(true, std::memory_order_acq_rel))
         env->executor.post(std::move(chain_));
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
   // Whether the handler, or await_suspend() after starting the operation, has finished: the
   // second one resumes the coroutine, with the chain the handler leaves here.
   std::atomic<bool> done_{false};
   boost::capy::coro_chain chain_;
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
