// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Peter Eisenlohr
// SPDX-License-Identifier: BSL-1.0

//
// capy_spawn(), which runs a Capy task as an operation of Asio's: co_spawn(), for a Capy task.
// After nativepg's capy_spawn.hpp, https://github.com/anarthal/nativepg/pull/157, with the same
// interface.
//
#pragma once

// The bridge is for the COROSIO build, whose runtime it adapts Asio to: on ASIO, this is empty.
#include "anyhttp/config.hpp"

#if ANYHTTP_COROSIO

#include "anyhttp/ext/asio/executor.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/append.hpp>
#include <boost/asio/associated_cancellation_slot.hpp>
#include <boost/asio/associated_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/deferred.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>
#include <boost/capy/concept/context_awaitable.hpp>
#include <boost/capy/concept/context_runnable.hpp>
#include <boost/capy/ex/frame_allocator.hpp>
#include <boost/capy/ex/run_async.hpp>

#include <exception>
#include <memory_resource>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace anyhttp::inline corosio
{

namespace detail
{

template <typename T>
struct capy_spawn_signature
{
   using type = void(std::exception_ptr, T);
};

template <>
struct capy_spawn_signature<void>
{
   using type = void(std::exception_ptr);
};

template <typename Task>
using capy_spawn_result_t = std::decay_t<boost::capy::awaitable_result_t<Task>>;

template <typename Task>
using capy_spawn_signature_t = typename capy_spawn_signature<capy_spawn_result_t<Task>>::type;

//
// What run_async() calls with the result of the task, or with what it threw: hands it to the
// handler of the completion token. That is posted, as run_async() calls this from inside the task's
// own frames, where an exception of the handler's would end the program.
//
// It is posted to the executor of the task, and from there passed on to the one it is associated
// with, if it has one, which is what post() does with a handler. Posted to that one right away, a
// handler of use_future would complete on a thread of Asio's own: it is associated with an
// executor that runs it where it is, and on a thread pool where it may not do that.
//
template <typename Handler, typename T>
class capy_spawn_handler
{
   using executor_type = boost::asio::associated_executor_t<Handler, boost::asio::any_io_executor>;

public:
   capy_spawn_handler(Handler handler, const boost::asio::any_io_executor& executor)
      : handler_(std::move(handler)), executor_(executor),
        work_(boost::asio::get_associated_executor(handler_, executor))
   {
   }

   //
   // run_async() insists on noexcept, which the binders of Asio do not declare.
   //
   capy_spawn_handler(capy_spawn_handler&& other) noexcept
      : handler_(std::move(other.handler_)), executor_(std::move(other.executor_)),
        work_(std::move(other.work_))
   {
   }

   void operator()()
      requires std::is_void_v<T>
   {
      complete(std::exception_ptr());
   }

   template <typename U = T>
      requires(!std::is_void_v<U>)
   void operator()(U value)
   {
      complete(std::exception_ptr(), std::move(value));
   }

   void operator()(std::exception_ptr error)
   {
      if constexpr (std::is_void_v<T>)
         complete(std::move(error));
      else
         complete(std::move(error), T());
   }

private:
   template <typename... Args>
   void complete(Args... args)
   {
      boost::asio::post(executor_, boost::asio::append(std::move(handler_), std::move(args)...));
      work_.reset();
   }

   Handler handler_;
   boost::asio::any_io_executor executor_;
   boost::asio::executor_work_guard<executor_type> work_;
};

//
// Says which executor it runs on, as cancel_after() makes its timer on that.
//
class capy_spawn_initiation
{
public:
   using executor_type = boost::asio::any_io_executor;

   explicit capy_spawn_initiation(asio_executor executor) : executor_(std::move(executor)) {}

   executor_type get_executor() const noexcept { return executor_.inner(); }

   template <typename Handler, typename Task>
   void operator()(Handler handler, Task task) const
   {
      //
      // A cancellation of the terminal type, as a stop request. The slot has the stop source, as it
      // may be used for as long as the handler has not been called.
      //
      std::stop_token token;
      if (auto slot = boost::asio::get_associated_cancellation_slot(handler); slot.is_connected())
      {
         std::stop_source source;
         token = source.get_token();
         slot.assign([source](boost::asio::cancellation_type type) mutable {
            if ((type & boost::asio::cancellation_type::terminal) !=
                boost::asio::cancellation_type::none)
               source.request_stop();
         });
      }

      capy_spawn_handler<Handler, capy_spawn_result_t<Task>> done(std::move(handler),
                                                                  executor_.inner());
      boost::capy::run_async(executor_, std::move(token), std::move(done))(std::move(task));
   }

private:
   asio_executor executor_;
};

//
// What capy_spawn() returns. It is there while the task is made, and has the frame allocator of the
// context in place for it, as the launcher of capy::run_async() does.
//
class [[nodiscard]] capy_spawn_launcher
{
public:
   explicit capy_spawn_launcher(asio_executor executor)
      : executor_(std::move(executor)), saved_(boost::capy::get_current_frame_allocator())
   {
      boost::capy::set_current_frame_allocator(executor_.context().get_frame_allocator());
   }

   ~capy_spawn_launcher() { boost::capy::set_current_frame_allocator(saved_); }

   capy_spawn_launcher(const capy_spawn_launcher&) = delete;
   capy_spawn_launcher& operator=(const capy_spawn_launcher&) = delete;

   template <boost::capy::ContextRunnable Task,
             boost::asio::completion_token_for<capy_spawn_signature_t<Task>> CompletionToken =
                boost::asio::deferred_t>
   auto operator()(Task task, CompletionToken&& token = {}) &&
   {
      return boost::asio::async_initiate<CompletionToken, capy_spawn_signature_t<Task>>(
         capy_spawn_initiation(std::move(executor_)), token, std::move(task));
   }

private:
   asio_executor executor_;
   std::pmr::memory_resource* saved_;
};

} // namespace detail

/** Runs a Capy task on an executor of Asio's, as an operation that takes any
    completion token.

    @code
    // in a coroutine of Asio's
    auto [ec, endpoints] = co_await capy_spawn(executor)(resolver.resolve("example.com", "443"));

    // with a callback
    capy_spawn(executor)(resolver.resolve("example.com", "443"),
                         [](std::exception_ptr error, auto result) { ... });
    @endcode

    The task has to be made right there, in the second pair of parentheses:
    its frame comes from the allocator that the first one has put in place.

    @par Completion signature
    `void(std::exception_ptr, T)` for a task that yields a `T`, which is what
    it yielded, or a default constructed one next to what it threw. Without
    the `T`, where that is `void`. The handler is never called from inside
    this function.

    @par Cancellation
    A cancellation of the terminal type triggers the stop token of the task.
    Partial and total cancellation alone are ignored. It has to come from the
    strand of `executor`, where that is one.

    @param executor What the task runs on, and the handler as well where it has
    no executor of its own.

    @return What to call with the task, and with the completion token, which is
    `boost::asio::deferred` if there is none.
 */
inline detail::capy_spawn_launcher capy_spawn(boost::asio::any_io_executor executor)
{
   return detail::capy_spawn_launcher(asio_executor(std::move(executor)));
}

} // namespace anyhttp::inline corosio

#endif // ANYHTTP_COROSIO
