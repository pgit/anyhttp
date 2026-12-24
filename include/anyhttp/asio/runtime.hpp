#pragma once

//
// The runtime layer for Boost.Asio: completion tokens, boost::asio::awaitable, any_io_executor. See
// anyhttp/runtime.hpp for what this is, and corosio/runtime.hpp for the other runtime, which
// defines the same names.
//

#include <boost/asio/any_completion_handler.hpp>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/associated_cancellation_slot.hpp>
#include <boost/asio/associated_immediate_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/bind_executor.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/deferred.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/immediate.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/multiple_exceptions.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/errc.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

#include <boost/http/error.hpp>

#include <cassert>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace anyhttp::inline asio
{

/// \cond internal
/// The error code of what \p ptr holds, as thrown by the runtime.
inline boost::system::error_code code(const std::exception_ptr& ptr)
{
   if (!ptr)
      return {};
   try
   {
      std::rethrow_exception(ptr);
   }
   catch (boost::asio::multiple_exceptions& mex)
   {
      return code(mex.first_exception());
   }
   catch (boost::system::system_error& ex)
   {
      return ex.code();
   }
}

/// \endcond

// The reference declares the types from here to errc in docs/reference.rst, with what each is on
// both runtimes: from here, Breathe would show the ASIO one only.

/// A coroutine, as the runtime runs it.
template <typename T = void>
using Task = boost::asio::awaitable<T>;

/// What sessions, streams and their readers and writers run on.
using Executor = boost::asio::any_io_executor;

/// The runtime's own IP address, which the API speaks, too.
using IpAddress = boost::asio::ip::address;

/// The runtime's own TCP endpoint.
using TcpEndpoint = boost::asio::ip::tcp::endpoint;

/// The runtime's own UDP endpoint.
using UdpEndpoint = boost::asio::ip::udp::endpoint;

/// \p address, or the IPv4 address an IPv4-mapped IPv6 one maps. Defined in net.cpp.
IpAddress normalize(IpAddress address);

/// What every operation reports its outcome with.
using error_code = boost::system::error_code;

/**
 * What an operation yields: its error first, then what it has to report besides, which
 * `auto [ec, n] = co_await reader.read_some(buffer);` takes apart. Whether that is meaningful
 * when there is an error is up to the operation. Capy's `capy::results` with the runtime's
 * #error_code, so that on COROSIO the two are the same type.
 */
template <typename... Ts>
using results = std::tuple<error_code, Ts...>;

/**
 * An operation, as the coroutine that yields its #results: `IoTask<size_t>` is
 * `Task<results<size_t>>`, `IoTask<>` one that reports only its error.
 */
template <typename... Ts>
using IoTask = Task<results<Ts...>>;

/// A read-only buffer, as the API takes what it writes.
using ConstBuffer = boost::asio::const_buffer;

/// A writable buffer, as the API takes where it reads to.
using MutableBuffer = boost::asio::mutable_buffer;

/**
 * A #ConstBuffer or #MutableBuffer of what \p args name: a string, a vector, an array, a pointer
 * and a size, optionally clamped to a maximum size. Code that has to compile on both runtimes
 * makes its buffers with this.
 * \runtimes{boost::asio::buffer(),boost::capy::make_buffer()}
 */
template <typename... Args>
auto make_buffer(Args&&... args) noexcept
   -> decltype(boost::asio::buffer(std::forward<Args>(args)...))
{
   return boost::asio::buffer(std::forward<Args>(args)...);
}

// =================================================================================================

/**
 * Portable error conditions. `ec == errc::broken_pipe` compares by condition, so it matches
 * whatever category the runtime reported the error in. `make_error_code(errc::broken_pipe)`,
 * called unqualified and found through ADL, makes a code of the generic category.
 */
namespace errc = boost::system::errc;

/**
 * The error codes anyhttp reports where the two runtimes spell them differently. Most of them
 * are part of the API contract (docs/end-of-body.rst and docs/concurrent-requests.rst). Every
 * other error is made with `make_error_code(errc::...)`.
 */
namespace errors
{
/// The end of an incoming body.
/// \runtimes{boost::asio::error::eof,capy::error::eof}
/// \hideinitializer
inline const error_code eof = boost::asio::error::eof;

/// An incoming body that ended before it was complete: a reset stream, a lost connection.
/// \runtimes{boost::http::error::incomplete,capy::error::stream_truncated}
/// \hideinitializer
inline const error_code partial_message =
   boost::http::make_error_code(boost::http::error::incomplete);

/// An operation that was cancelled before it completed.
/// \runtimes{errc::operation_canceled,capy::error::canceled}
/// \hideinitializer
inline const error_code canceled = make_error_code(errc::operation_canceled);

/// HTTP/1.1: a request or response that has to wait for an earlier one, see Session.
/// \runtimes{boost::asio::error::would_block,errc::operation_would_block}
/// \hideinitializer
inline const error_code would_block = boost::asio::error::would_block;

/// A connection that can not carry any more requests or responses.
/// \runtimes{boost::asio::error::connection_aborted,errc::connection_aborted}
/// \hideinitializer
inline const error_code connection_aborted = boost::asio::error::connection_aborted;

/// An operation on a Reader or Writer after its implementation has been released.
/// \runtimes{boost::asio::error::bad_descriptor,errc::bad_file_descriptor}
/// \hideinitializer
inline const error_code bad_descriptor = boost::asio::error::bad_descriptor;

/// An operation that may be in progress only once at a time.
/// \runtimes{boost::asio::error::already_started,errc::connection_already_in_progress}
/// \hideinitializer
inline const error_code already_started = boost::asio::error::already_started;

/// A header section larger than Config::max_header_size.
/// \runtimes{boost::http::error::headers_limit,boost::http::error::headers_limit}
/// \hideinitializer
inline const error_code header_limit =
   boost::http::make_error_code(boost::http::error::headers_limit);

/// A connection that ended where a message could have begun: before a response, or between two.
/// \runtimes{boost::http::error::end_of_stream,boost::http::error::end_of_stream}
/// \hideinitializer
inline const error_code end_of_stream =
   boost::http::make_error_code(boost::http::error::end_of_stream);
} // namespace errors

/// What the runtime throws an error_code as.
using system_error = boost::system::system_error;

/// Throws \p ec, for code that reports errors as exceptions, as the runtime's own does.
/// \param ec The error.
[[noreturn]] inline void throw_error(const error_code& ec) { throw system_error(ec); }

/// \cond internal
/// What `errno` holds, for code that calls the operating system itself.
inline error_code last_error() noexcept { return {errno, boost::system::system_category()}; }

// =================================================================================================

/**
 * An operation that has been started and not completed yet, waiting to be completed with a
 * \p Signature of <tt>void(error_code, ...)</tt>. The protocol backends park these and complete
 * them from their engines' callbacks.
 */
template <typename Signature>
using Completion = boost::asio::any_completion_handler<Signature>;

//
// Completing a parked operation. Invoking a Completion directly resumes its caller right there,
// inside whatever called us, which is fine from a loop of our own, but not from an engine
// callback or from inside the initiating function. The two functions below are for those cases.
//

/**
 * Completes \p handler without doing any I/O, through its associated immediate executor (with
 * \p fallback standing in when the handler has none). This is the one way an operation that has
 * nothing asynchronous left to do may finish: invoking the handler straight from the initiating
 * function would surprise callers that rely on the ASIO guarantee of not being re-entered.
 *
 * A handler that is empty (an \c any_completion_handler detached by cancellation) is quietly
 * dropped -- there is nobody left to tell.
 */
template <typename Handler, typename... Args>
inline void complete_immediately(Handler&& handler, const Executor& fallback, Args&&... args)
{
   if (!handler)
      return;

   //
   // Not async_immediate(): it asks the handler it is given for its immediate executor, and that is
   // the lambda here, which has none -- the one bound to \p handler is never fetched, so the caller
   // could not choose to be completed inline. Both post to \p fallback for a handler without one.
   // See experiments/immediate_binding.cpp.
   //
#if 0
   asio::async_immediate(fallback, [handler = std::forward<Handler>(handler),
                                    ... args = std::forward<Args>(args)]() mutable { //
      std::move(handler)(std::move(args)...);
   });
#else
   boost::asio::any_completion_executor ex =
      boost::asio::get_associated_immediate_executor(handler, fallback);
   ex.execute([handler = std::forward<Handler>(handler),
               ... args = std::forward<Args>(args)]() mutable { //
      std::move(handler)(std::move(args)...);
   });
#endif
}

/**
 * Completes \p handler from \p executor's queue, after whatever is running now has returned. This
 * is how an engine callback (or a cancellation handler) completes an operation: resuming the
 * application inside nghttp2 or ngtcp2 would let it call back into the engine from inside it.
 */
template <typename Handler, typename... Args>
inline void complete(Handler&& handler, const Executor& executor, Args&&... args)
{
   boost::asio::post(executor, [handler = std::forward<Handler>(handler),
                                ... args = std::forward<Args>(args)]() mutable { //
      std::move(handler)(std::move(args)...);
   });
}

/**
 * Calls \p on_cancel when the caller of the operation \p handler stands for cancels it. The
 * callback runs on the caller's side, which may be another thread with a strand, so all it may do
 * is take the parked handler back and complete it with \ref complete. Does nothing if the
 * caller has no way of cancelling.
 *
 * Only a request with the \c terminal bit counts: that is the one kind of cancellation there is,
 * the same as a stop request on COROSIO, and it completes right away, whatever it leaves behind. A
 * request for \c partial or \c total alone promises a state that is not always there to keep, so it
 * is ignored, which is what Asio asks of an operation that does not support a type. Asio's own
 * coroutines filter the same way by default, \c cancel_after sends \c terminal and \c || sends all
 * three.
 */
template <typename Signature, typename F>
inline void on_cancel(Completion<Signature>& handler, F&& on_cancel)
{
   auto slot = boost::asio::get_associated_cancellation_slot(handler);
   if (slot.is_connected() && !slot.has_handler())
      slot.assign([on_cancel = std::forward<F>(on_cancel)](
                     boost::asio::cancellation_type_t type) mutable { //
         if ((type & boost::asio::cancellation_type::terminal) !=
             boost::asio::cancellation_type::none)
            on_cancel();
      });
}

// -------------------------------------------------------------------------------------------------

/**
 * Starts an operation that completes a <tt>Completion<Signature></tt>, and waits for it, yielding
 * the completion's arguments as a tuple:
 *
 * \code
 * auto [ec, n] = co_await initiate<ReadSome>([&](Completion<ReadSome> handler) {
 *    impl.async_read_some(buffer, std::move(handler));
 * });
 * \endcode
 *
 * The initiating function runs when the operation is awaited, so it may capture by reference.
 */
template <typename Signature, typename Init>
auto initiate(Init&& init)
{
   return boost::asio::async_initiate<const boost::asio::as_tuple_t<boost::asio::deferred_t>&,
                                      Signature>(
      [init = std::forward<Init>(init)](Completion<Signature> handler) mutable {
         init(std::move(handler));
      },
      boost::asio::as_tuple(boost::asio::deferred));
}

/// \endcond

/**
 * A function that returns a `Task<void>`, which launch() takes in place of the task itself: usually
 * a lambda that is a coroutine and captures something.
 */
template <typename F>
concept TaskFunction = requires(std::decay_t<F>& function) {
   { function() } -> std::same_as<Task<void>>;
};

/// Starts \p task on \p executor, detached: nobody waits for it, and what it throws is dropped.
/// \param executor What to run it on.
/// \param task What to run.
inline void launch(const Executor& executor, Task<void> task)
{
   boost::asio::co_spawn(executor, std::move(task), boost::asio::detached);
}

/// Starts \p task on \p executor and calls \p on_done with what it threw, if anything, when it
/// is done: <tt>void(const std::exception_ptr&)</tt>.
/// \param executor What to run it on.
/// \param task What to run.
/// \param on_done What to call when it is done.
template <typename F>
inline void launch(const Executor& executor, Task<void> task, F&& on_done)
{
   boost::asio::co_spawn(executor, std::move(task), std::forward<F>(on_done));
}

/**
 * Calls \p function on \p executor and runs the task it returns, detached. The function is kept
 * until that task is done, so that a lambda may be a coroutine and have captures:
 *
 * \code
 * launch(executor, [client]() -> Task<void> { ... });
 * \endcode
 *
 * Mind that the lambda is passed, not called. A coroutine's frame does not hold the captures of the
 * lambda it was made from, only refers to them: with <tt>[client]() -> Task<void> { ... }()</tt>,
 * they are gone once launch() has returned, while the task still runs.
 *
 * \param executor What to run it on.
 * \param function What to call, and to keep.
 */
template <TaskFunction F>
inline void launch(const Executor& executor, F&& function)
{
   boost::asio::co_spawn(executor, std::forward<F>(function), boost::asio::detached);
}

/// Calls \p function on \p executor, runs the task it returns, keeping the function until that is
/// done, and then calls \p on_done with what either threw, if anything:
/// <tt>void(const std::exception_ptr&)</tt>.
/// \param executor What to run it on.
/// \param function What to call, and to keep.
/// \param on_done What to call when it is done.
template <TaskFunction F, typename OnDone>
inline void launch(const Executor& executor, F&& function, OnDone&& on_done)
{
   boost::asio::co_spawn(executor, std::forward<F>(function), std::forward<OnDone>(on_done));
}

/// \cond internal
/**
 * Runs \p task on \p executor as the operation \p handler stands for: the task's result
 * completes that operation, and cancelling it cancels the task. A task that throws completes it
 * with the error code of what it threw.
 *
 * This is how an operation that is a coroutine inside is offered with a completion token. The
 * other runtime has no tokens, and returns such a task's result directly.
 */
template <typename... T>
inline void launch(const Executor& executor, IoTask<T...> task,
                   Completion<void(error_code, T...)>&& handler)
{
   auto slot = boost::asio::get_associated_cancellation_slot(handler);
   auto handler_executor = boost::asio::get_associated_executor(handler, executor);

   //
   // co_spawn() gives the task a cancellation slot of its own, so binding the caller's to it is
   // what makes cancelling the operation reach whatever the task is waiting for.
   //
   boost::asio::co_spawn(
      executor, std::move(task),
      boost::asio::bind_cancellation_slot(
         slot, boost::asio::bind_executor(
                  handler_executor, [handler = std::move(handler)](const std::exception_ptr& ep,
                                                                   results<T...> result) mutable {
                     if (ep)
                        std::move(handler)(code(ep), T{}...);
                     else
                        std::apply(std::move(handler), std::move(result));
                  })));
}

// -------------------------------------------------------------------------------------------------

/// Lets whatever else is ready to run on the caller's executor run first.
inline auto yield_now() { return boost::asio::post(boost::asio::deferred); }

/// Calls \p function from \p executor's queue, after whatever is running now has returned.
template <typename F>
inline void run_later(const Executor& executor, F&& function)
{
   boost::asio::post(executor, std::forward<F>(function));
}

/// Calls \p function on \p executor: right away if the caller runs on it already, later if not.
template <typename F>
inline void dispatch_to(const Executor& executor, F&& function)
{
   boost::asio::dispatch(executor, std::forward<F>(function));
}

/// A new strand on \p executor, for a connection that has to be serialized against itself
/// while the io_context runs on several threads (\c server::Config::use_strand).
inline Executor new_strand(const Executor& executor) { return boost::asio::make_strand(executor); }

/// What makes the sockets, the timers and the strands: an executor is all that takes on ASIO. On
/// COROSIO, it is the io_backend, see anyhttp/io_backend.hpp.
using IoBackend = Executor;

/// The backend for a client or a server that has been given an executor.
inline IoBackend backend_of(Executor executor) { return executor; }

/// The executor that everything runs on that does not say otherwise.
inline Executor executor_of(const IoBackend& backend) { return backend; }

/// \endcond

/// Waits for \p duration to pass. Cancelling the wait completes it early, with the error code
/// the runtime's timers report for that.
/// \param duration How long to wait.
/// \return The error, if the wait has been cancelled.
inline Task<error_code> delay(std::chrono::steady_clock::duration duration)
{
   boost::asio::steady_timer timer(co_await boost::asio::this_coro::executor);
   timer.expires_after(duration);
   auto [ec] = co_await timer.async_wait(boost::asio::as_tuple);
   co_return ec;
}

/**
 * Runs \p a and \p b concurrently, until both are done, and yields what they return: nothing,
 * the one value, or both as a tuple. If one of them throws, the other is cancelled, and the
 * exception is rethrown once both are done.
 *
 * \param a One of the two.
 * \param b The other one.
 * \return What to await.
 */
template <typename A, typename B>
auto when_both(Task<A> a, Task<B> b)
{
   using namespace boost::asio::experimental::awaitable_operators;
   return std::move(a) && std::move(b);
}

/**
 * Runs \p a and \p b concurrently, until one of them succeeds, which cancels the other, and yields
 * what it returned as a variant, with \c std::monostate for nothing. One that throws does not
 * succeed: only when both have thrown is one of the exceptions rethrown (wrapped in ASIO's
 * multiple_exceptions). Waits for the other one to finish all the same.
 *
 * \param a One of the two.
 * \param b The other one.
 * \return What to await.
 */
template <typename A, typename B>
auto when_either(Task<A> a, Task<B> b)
{
   using namespace boost::asio::experimental::awaitable_operators;
   return std::move(a) || std::move(b);
}

// -------------------------------------------------------------------------------------------------

/**
 * Lets a coroutine that has been cancelled go on awaiting, to clean up after the cancellation:
 * ASIO throws from everything it awaits after that otherwise -- a nested coroutine included, which
 * is why this has to be awaited in the cancelled coroutine itself. In COROSIO, there is nothing to
 * reset, see shielded().
 *
 * \return What to await.
 */
inline auto reset_cancellation() { return boost::asio::this_coro::reset_cancellation_state(); }

/**
 * Awaits \p task although the caller has been cancelled already, once reset_cancellation() has
 * been awaited. With ASIO, that is all it takes. A stop request in COROSIO can not be taken back,
 * and there, the task runs with a stop token of its own instead.
 *
 * \param task What to await.
 * \return What to await instead.
 */
template <typename T>
Task<T> shielded(Task<T> task)
{
   return task;
}

// =================================================================================================

/// \cond internal

/**
 * Tells a coroutine later on whether it has been cancelled, once it has awaited this:
 * <tt>const auto cancellation = co_await this_cancellation;</tt>, then
 * <tt>if (cancelled(cancellation))</tt>, which needs nothing awaited. That is what ASIO needs: from
 * a cancelled coroutine, everything awaited throws, unless reset_cancellation() has been awaited.
 * So the coroutine looks before it awaits the next step, and returns instead.
 */
inline constexpr auto& this_cancellation = boost::asio::this_coro::cancellation_state;

/// Whether the coroutine that awaited \c this_cancellation for \p state has been cancelled.
inline bool cancelled(const boost::asio::cancellation_state& state) noexcept
{
   return state.cancelled() != boost::asio::cancellation_type::none;
}

// -------------------------------------------------------------------------------------------------

/**
 * Wakes up the coroutine that waits for it, as capy's \c async_event does. The event is latched:
 * one that is set while nobody waits is still set when the next \c wait() comes along, which then
 * does not wait at all. A loop that waits for more work clears it at its top, before it looks for
 * work, so that nothing set while it was looking gets lost.
 *
 * \c set() never resumes the waiting coroutine itself, but posts that to the coroutine's
 * executor: it is called from inside engine callbacks. Only one coroutine may wait at a time, and
 * all calls come from the strand that coroutine runs on.
 */
class Event
{
public:
   Event() = default;
   Event(const Event&) = delete;
   Event& operator=(const Event&) = delete;
   ~Event()
   {
      if (waiter_)
         wake(errors::canceled);
   }

   void set()
   {
      set_ = true;
      if (waiter_)
         wake(error_code{});
   }

   void clear() noexcept { set_ = false; }
   bool is_set() const noexcept { return set_; }

   /**
    * Waits for the event to be set: <tt>auto [ec] = co_await event.wait();</tt>. The wait can be
    * cancelled, and then completes with \c errors::canceled.
    */
   IoTask<> wait()
   {
      if (set_)
         co_return error_code{};

      executor_ = co_await boost::asio::this_coro::executor;
      co_return co_await boost::asio::async_initiate<
         const boost::asio::as_tuple_t<boost::asio::deferred_t>&, void(error_code)>(
         [this](Completion<void(error_code)> waiter) {
            assert(!waiter_);
            waiter_ = std::move(waiter);
            on_cancel(waiter_, [this] {
               if (waiter_)
                  wake(errors::canceled);
            });
         },
         boost::asio::as_tuple(boost::asio::deferred));
   }

private:
   void wake(error_code ec) { complete(std::move(waiter_), executor_, ec); }

   bool set_ = false;
   Completion<void(error_code)> waiter_;
   Executor executor_; // of the coroutine waiting in waiter_
};

// -------------------------------------------------------------------------------------------------

/**
 * A timer that calls back when it expires, which is what an engine with timeouts of its own
 * (ngtcp2) needs: it tells when, and wants to be called then. Arming the timer again replaces
 * both the expiry and the callback. Callbacks run on the timer's executor.
 *
 * Arming it again, cancel() and the destructor stop a wait that is still pending, but no
 * asynchronous operation can be taken back once it has completed: when the delay has expired
 * already, the callback is on its way, and it still runs, once, soon after. So a callback holds
 * what it uses rather than refer to it -- a `weak_ptr` to its session, not `this` -- and a call
 * that is late does no harm.
 */
class Timer
{
public:
   explicit Timer(const Executor& executor) : timer_(executor) {}
   /// Calls back on \p executor, and waits on the event loop of \p backend: that is the same one.
   Timer(const IoBackend&, const Executor& executor) : timer_(executor) {}

   template <typename Rep, typename Period, typename F>
   void arm(std::chrono::duration<Rep, Period> delay, F&& on_expiry)
   {
      timer_.expires_after(delay);
      timer_.async_wait([on_expiry = std::forward<F>(on_expiry)](const error_code& ec) mutable {
         if (!ec)
            on_expiry();
      });
   }

   void cancel() { timer_.cancel(); }

private:
   boost::asio::steady_timer timer_;
};

// -------------------------------------------------------------------------------------------------

/**
 * Counts the tasks it has launched, so that they can be joined: \c join() completes once every one
 * of them is through. A task that launch() starts on its own is detached, and nobody can tell when
 * it is over; a scope is what an object that starts work of its own uses to give its owner a point
 * at which all of it is over. It is the "counting scope" of P3149, for coroutines.
 *
 * The scope has a stop request of its own, which every task it runs gets: \c request_stop()
 * cancels each of them, with the terminal kind of cancellation, as a cancelled caller would, and a
 * task that comes along after that is cancelled as it starts. Tasks that end by other means,
 * because their owner closes what they wait on, can be counted by a scope nobody stops.
 *
 * A copy is the same scope: it counts, stops and joins the same tasks. The tasks may run on any
 * executor, and end on any thread, but each of them on a strand when the context runs on several,
 * as the cancellation is delivered there. \c join() waits on the scope's own executor, which is to
 * be a strand then, too. Destroying the last copy while tasks are still running leaves them
 * running, detached.
 */
class Scope
{
public:
   /// A scope that joins on \p executor. Only an Executor itself, not what converts to one: that
   /// would be a scope, too, while it is being copied.
   template <std::same_as<Executor> E>
   explicit Scope(E executor) : state_(std::make_shared<State>(std::move(executor)))
   {
   }

   /// Starts \p task on \p executor, counted, and with the scope's stop request.
   void launch(const Executor& executor, Task<void> task)
   {
      launch(executor, std::move(task), [](const std::exception_ptr&) noexcept {});
   }

   /// The same, and calls \p on_done with what the task threw, if anything, before it is no
   /// longer counted.
   template <typename F>
   void launch(const Executor& executor, Task<void> task, F&& on_done)
   {
      auto child = state_->add(executor);
      boost::asio::co_spawn(
         executor, std::move(task),
         boost::asio::bind_cancellation_slot(
            child->signal.slot(), [state = state_, child, on_done = std::forward<F>(on_done)](
                                     const std::exception_ptr& ex) mutable {
               child->done = true;
               Remove remove{state, child};
               on_done(ex);
            }));
      state_->stop_if_requested(child);
   }

   /**
    * Awaits \p task on the caller's executor, counted, and with the scope's stop request instead
    * of the caller's: for a task that is part of another one, but has to be stopped when the scope
    * is, as a request handler that a connection awaits. Rethrows what the task threw.
    */
   Task<void> run(Task<void> task) { return run(state_, std::move(task)); }

   /// Requests every task the scope runs to stop, and those it is going to run from now on.
   void request_stop() { state_->request_stop(); }

   /**
    * Waits until no task is left, on the scope's executor. Only one coroutine may join at a time.
    *
    * The caller's cancellation does not reach the wait: it waits for the end of what has to end,
    * and returning before that would defeat its purpose. Stopping the tasks is what
    * \c request_stop() is for. A coroutine that has been cancelled already resets its cancellation
    * first (reset_cancellation()), as with everything it awaits.
    */
   Task<void> join() { return join({*this}); }

   /**
    * Joins each of \p scopes in turn, as one wait that the caller's cancellation does not reach:
    * awaiting one join after the other would not do in ASIO, where a coroutine that has been
    * cancelled during the first one throws from the second.
    */
   static Task<void> join(std::vector<Scope> scopes)
   {
      assert(!scopes.empty());
      auto executor = scopes.front().state_->executor;
      return boost::asio::co_spawn(
         std::move(executor), wait_all(std::move(scopes)),
         boost::asio::bind_cancellation_slot(boost::asio::cancellation_slot(),
                                             boost::asio::use_awaitable));
   }

private:
   /// A task of the scope, with what cancels it.
   struct Child
   {
      explicit Child(Executor executor) : executor(std::move(executor)) {}

      Executor executor;
      boost::asio::cancellation_signal signal;
      bool done = false; ///< on executor: the signal has nobody to reach any more
   };

   /// Shared with the tasks' completion handlers, which may run after the last copy is gone.
   struct State : std::enable_shared_from_this<State>
   {
      explicit State(Executor executor) : executor(std::move(executor)) {}

      std::shared_ptr<Child> add(const Executor& executor)
      {
         auto child = std::make_shared<Child>(executor);
         auto lock = std::lock_guard(mutex);
         children.insert(child);
         return child;
      }

      void remove(const std::shared_ptr<Child>& child)
      {
         {
            auto lock = std::lock_guard(mutex);
            children.erase(child);
            if (!children.empty())
               return;
         }
         dispatch_to(executor, [self = shared_from_this()] { self->done.set(); });
      }

      bool empty()
      {
         auto lock = std::lock_guard(mutex);
         return children.empty();
      }

      void request_stop()
      {
         std::vector<std::shared_ptr<Child>> stopping;
         {
            auto lock = std::lock_guard(mutex);
            stopped = true;
            stopping.assign(children.begin(), children.end());
         }
         for (auto& child : stopping)
            stop(child);
      }

      void stop_if_requested(const std::shared_ptr<Child>& child)
      {
         auto lock = std::unique_lock(mutex);
         if (!stopped)
            return;
         lock.unlock();
         stop(child);
      }

      //
      // Posted, never dispatched: the task may be about to start the operation the cancellation is
      // for, see run(), and a signal reaches only what has been started. A task that is through
      // has left nothing in its slot that could take the signal.
      //
      static void stop(const std::shared_ptr<Child>& child)
      {
         run_later(child->executor, [child] {
            if (!child->done)
               child->signal.emit(boost::asio::cancellation_type::terminal);
         });
      }

      Executor executor;
      std::mutex mutex;
      std::set<std::shared_ptr<Child>> children;
      bool stopped = false;
      Event done; ///< on executor: set when the last child is gone
   };

   /// Removes a child once its completion handler is through, whatever that does.
   struct Remove
   {
      ~Remove() { state->remove(child); }
      std::shared_ptr<State> state;
      std::shared_ptr<Child> child;
   };

   static Task<void> run(std::shared_ptr<State> state, Task<void> task)
   {
      const Executor executor = co_await boost::asio::this_coro::executor;
      auto child = state->add(executor);
      Remove remove{state, child};
      state->stop_if_requested(child);
      std::exception_ptr ex;
      try
      {
         co_await boost::asio::co_spawn(
            executor, std::move(task),
            boost::asio::bind_cancellation_slot(child->signal.slot(), boost::asio::use_awaitable));
      }
      catch (...)
      {
         ex = std::current_exception();
      }
      child->done = true;
      if (ex)
         std::rethrow_exception(ex);
   }

   static Task<void> wait_all(std::vector<Scope> scopes)
   {
      for (auto& scope : scopes)
      {
         auto executor = scope.state_->executor;
         co_await boost::asio::co_spawn(std::move(executor), wait(scope.state_),
                                        boost::asio::use_awaitable);
      }
   }

   static Task<void> wait(std::shared_ptr<State> state)
   {
      for (;;)
      {
         state->done.clear();
         if (state->empty())
            co_return;
         auto [ec] = co_await state->done.wait();
         std::ignore = ec;
      }
   }

   std::shared_ptr<State> state_;
};

// =================================================================================================

/// \endcond

} // namespace anyhttp::inline asio
