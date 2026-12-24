#pragma once

//
// The runtime layer: capy's coroutines, capy::task and capy::any_executor, with std::stop_token
// for cancellation. See anyhttp/runtime.hpp for what this is.
//
// Threads: a server with Config::use_strand puts every connection on a capy strand of its own.
// corosio resumes a coroutine after I/O through the coroutine's executor, so one that runs on a
// strand stays there. An operation may only be cancelled from the strand its caller runs on: a stop
// callback runs on the thread that requests the stop.
//

#include <boost/capy/buffers.hpp>
#include <boost/capy/buffers/make_buffer.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/any_executor.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/run.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/strand.hpp>
#include <boost/capy/ex/this_coro.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/task.hpp>
#include <boost/capy/when_all.hpp>
#include <boost/capy/when_any.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ip_address.hpp>
#include <boost/corosio/wait_type.hpp>

#include <boost/http/error.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

#include <cerrno>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace anyhttp::inline corosio
{

/// \cond internal
/// The error code of what \p ptr holds, as thrown by the runtime.
inline std::error_code code(const std::exception_ptr& ptr)
{
   if (!ptr)
      return {};
   try
   {
      std::rethrow_exception(ptr);
   }
   catch (const std::system_error& ex)
   {
      return ex.code();
   }
   catch (const boost::system::system_error& ex)
   {
      return ex.code();
   }
}

namespace capy = boost::capy;
/// \endcond

// =================================================================================================

/// A coroutine, as the runtime runs it.
template <typename T = void>
using Task = capy::task<T>;

/// What sessions, streams and their readers and writers run on.
using Executor = capy::any_executor;

/// Corosio's IP address, which the API speaks, too.
using IpAddress = boost::corosio::ip_address;

/// Corosio's endpoint. It has one for TCP and UDP alike, so an overload set on TcpEndpoint and
/// UdpEndpoint is a redefinition.
using TcpEndpoint = boost::corosio::endpoint;

/// Corosio's endpoint, the same type as TcpEndpoint.
using UdpEndpoint = boost::corosio::endpoint;

/// \p address, or the IPv4 address an IPv4-mapped IPv6 one maps. Defined in net.cpp.
IpAddress normalize(IpAddress address);

/// What every operation reports its outcome with.
using std::error_code;

/**
 * What an operation yields: its error first, then what it has to report besides, which
 * `auto [ec, n] = co_await reader.read_some(buffer);` takes apart. Whether that is meaningful
 * when there is an error is up to the operation. It is capy's.
 */
using capy::results;

/**
 * An operation, as the coroutine that yields its \c results: `IoTask<size_t>` is
 * `Task<results<size_t>>`, `IoTask<>` one that reports only its error.
 */
template <typename... Ts>
using IoTask = Task<results<Ts...>>;

//
// The buffers are capy's, so that the public headers include nothing of Boost.Asio's. The generic
// and protocol code still speaks Asio's, and the API converts at its boundary.
//

/// A read-only buffer, as the API takes what it writes.
using ConstBuffer = capy::const_buffer;

/// A writable buffer, as the API takes where it reads to.
using MutableBuffer = capy::mutable_buffer;

/**
 * A #ConstBuffer or #MutableBuffer of what \p args name: a string, a vector, an array, a pointer
 * and a size, optionally clamped to a maximum size.
 */
template <typename... Args>
auto make_buffer(Args&&... args) noexcept
   -> decltype(capy::make_buffer(std::forward<Args>(args)...))
{
   return capy::make_buffer(std::forward<Args>(args)...);
}

// =================================================================================================

/**
 * Portable error conditions. `ec == errc::broken_pipe` compares by condition, so it matches
 * whatever category the error was reported in. `make_error_code(errc::broken_pipe)`, called
 * unqualified and found through ADL, makes a code of the generic category.
 */
using errc = std::errc;

/**
 * The error codes anyhttp reports that are not just an errc. Most of them are part of the API
 * contract (docs/end-of-body.rst and docs/concurrent-requests.rst). Every other error is made with
 * `make_error_code(errc::...)`.
 */
namespace errors
{
/// The end of an incoming body.
/// \hideinitializer
inline const error_code eof = capy::error::eof;

/// An incoming body that ended before it was complete: a reset stream, a lost connection.
/// \hideinitializer
inline const error_code partial_message = capy::error::stream_truncated;

/// An operation that was cancelled before it completed.
/// \hideinitializer
inline const error_code canceled = capy::error::canceled;

/// HTTP/1.1: a request or response that has to wait for an earlier one, see Session.
/// \hideinitializer
inline const error_code would_block = std::make_error_code(std::errc::operation_would_block);

/// A connection that can not carry any more requests or responses.
/// \hideinitializer
inline const error_code connection_aborted = std::make_error_code(std::errc::connection_aborted);

/// An operation on a Reader or Writer after its implementation has been released.
/// \hideinitializer
inline const error_code bad_descriptor = std::make_error_code(std::errc::bad_file_descriptor);

/// An operation that may be in progress only once at a time.
/// \hideinitializer
inline const error_code already_started =
   std::make_error_code(std::errc::connection_already_in_progress);

/// A header section larger than Config::max_header_size.
/// \hideinitializer
inline const error_code header_limit =
   boost::http::make_error_code(boost::http::error::headers_limit);

/// A connection that ended where a message could have begun: before a response, or between two.
/// \hideinitializer
inline const error_code end_of_stream =
   boost::http::make_error_code(boost::http::error::end_of_stream);
} // namespace errors

/// What the runtime throws an error_code as.
using system_error = std::system_error;

/// Throws \p ec, for code that reports errors as exceptions.
/// \param ec The error.
[[noreturn]] inline void throw_error(const error_code& ec) { throw std::system_error(ec); }

/// \cond internal
/// What `errno` holds, for code that calls the operating system itself.
inline error_code last_error() noexcept { return {errno, std::system_category()}; }

// =================================================================================================

namespace detail
{

/**
 * Where a parked operation leaves its result, and how its caller gets resumed. It is part of the
 * awaitable initiate() returns, which lives in the caller's coroutine frame for as long as the
 * operation is in progress.
 */
template <typename... Args>
struct CompletionState
{
   std::coroutine_handle<> handle;
   const capy::await_context* env = nullptr;
   std::optional<results<Args...>> result;
   std::optional<std::stop_callback<std::function<void()>>> on_stop;
   bool starting = false; // the operation is being started, see Initiation::await_suspend()

   /// Never resumes the caller inline: it is posted to the caller's executor, unless the operation
   /// completes while it is being started, in which case the caller resumes once that returns.
   ///
   /// The caller's chain is parked only here, when it is posted: a capy::coro_chain that is
   /// destroyed unconsumed unwinds the whole chain, which is not what an operation in progress
   /// should do to the frame it lives in.
   void complete(error_code ec, Args... args)
   {
      result.emplace(ec, std::move(args)...);
      on_stop.reset();
      if (!starting)
         env->executor.post(env->park(handle));
   }
};

template <typename Signature>
struct CompletionTraits;

template <typename... Args>
struct CompletionTraits<void(error_code, Args...)>
{
   using State = CompletionState<Args...>;
   using Result = results<Args...>;
};

} // namespace detail

template <typename Signature>
class Completion;

/**
 * An operation that has been started and not completed yet, waiting to be completed with a
 * \p Signature of <tt>void(error_code, ...)</tt>. The protocol backends park these and complete
 * them from their engines' callbacks.
 *
 * It refers to the state of the awaitable its caller waits on. Invoking it posts the caller's
 * resumption, it never resumes it inline -- except while the operation is still being started,
 * see Initiation::await_suspend(). That is why it may be invoked from inside an engine callback,
 * or from inside the initiating function.
 *
 * One that is destroyed without having been invoked completes as cancelled, so that nobody waits
 * for it forever.
 */
template <typename... Args>
class Completion<void(error_code, Args...)>
{
public:
   using State = detail::CompletionState<Args...>;

   Completion() noexcept = default;
   Completion(std::nullptr_t) noexcept {} // NOLINT(*-explicit-constructor)
   explicit Completion(State* state) noexcept : state_(state) {}
   Completion(Completion&& other) noexcept : state_(std::exchange(other.state_, nullptr)) {}
   Completion& operator=(Completion&& other) noexcept
   {
      if (this != &other)
      {
         abandon();
         state_ = std::exchange(other.state_, nullptr);
      }
      return *this;
   }
   Completion& operator=(std::nullptr_t) noexcept
   {
      abandon();
      return *this;
   }
   ~Completion() { abandon(); }

   explicit operator bool() const noexcept { return state_ != nullptr; }

   void operator()(error_code ec, Args... args) &&
   {
      std::exchange(state_, nullptr)->complete(ec, std::move(args)...);
   }

   State* state() const noexcept { return state_; }

private:
   void abandon() noexcept
   {
      if (state_)
         std::exchange(state_, nullptr)->complete(errors::canceled, Args{}...);
   }

   State* state_ = nullptr;
};

/**
 * Completes \p handler without doing any I/O. That is invoking it, as a Completion never resumes
 * its caller inline. A handler that is empty, as one that has been taken back, is dropped.
 */
template <typename Handler, typename... Args>
inline void complete_immediately(Handler&& handler, const Executor&, Args&&... args)
{
   if (handler)
      std::move(handler)(std::forward<Args>(args)...);
}

/**
 * Completes \p handler from an engine callback, or from a cancellation, which is invoking it as
 * well: its caller resumes from its executor's queue, after whatever is running now has returned,
 * so that it can not call back into the engine from inside it.
 */
template <typename Handler, typename... Args>
inline void complete(Handler&& handler, const Executor&, Args&&... args)
{
   if (handler)
      std::move(handler)(std::forward<Args>(args)...);
}

/**
 * Calls \p on_cancel when the caller's stop token is triggered. A stop requested before the
 * operation was started never gets here: initiate() completes such an operation as cancelled
 * right away.
 */
template <typename Signature, typename F>
inline void on_cancel(Completion<Signature>& handler, F&& on_cancel)
{
   auto* state = handler.state();
   if (!state || !state->env->stop_token.stop_possible())
      return;
   state->on_stop.emplace(state->env->stop_token,
                          std::function<void()>(std::forward<F>(on_cancel)));
}

// -------------------------------------------------------------------------------------------------

namespace detail
{

template <typename Signature, typename Init>
class Initiation
{
   using Traits = CompletionTraits<Signature>;

public:
   explicit Initiation(Init init) : init_(std::move(init)) {}

   //
   // ContextAwaitable wants the awaitable movable, and moving it is only ever done before it is
   // awaited, while its state is still empty: that has a stop_callback, which does not move.
   //
   Initiation(Initiation&& other) noexcept(std::is_nothrow_move_constructible_v<Init>)
      : init_(std::move(other.init_))
   {
   }

   bool await_ready() const noexcept { return false; }

   std::coroutine_handle<> await_suspend(std::coroutine_handle<> h, const capy::await_context* env)
   {
      state_.handle = h;
      state_.env = env;
      if (env->stop_token.stop_requested())
      {
         canceled(std::type_identity<typename Traits::Result>{});
         return h;
      }
      //
      // An operation that completes while it is being started resumes its caller right away, once
      // it has returned, as Asio's awaitables do: by then the stack is the caller's own again,
      // with no engine call on it. Posting instead lets what the operation itself posted run
      // first: HTTP/3's write pass after submit() would then send the response head on its own,
      // before the handler has had a chance to add the body.
      //
      state_.starting = true;
      init_(Completion<Signature>(&state_));
      state_.starting = false;
      if (state_.result)
         return h;
      return std::noop_coroutine();
   }

   Traits::Result await_resume() { return std::move(*state_.result); }

private:
   template <typename... Args>
   void canceled(std::type_identity<results<Args...>>)
   {
      state_.result.emplace(errors::canceled, Args{}...);
   }

   Init init_;
   Traits::State state_;
};

} // namespace detail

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
   return detail::Initiation<Signature, std::decay_t<Init>>(std::forward<Init>(init));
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

/// \cond internal
namespace detail
{
/**
 * The task \p function returns, with the function in the frame around it. capy::run_async() takes
 * only a task, where Asio's co_spawn() takes the function as well, and keeps it.
 *
 * Revisit when there is a fix for C++20 / https://github.com/cppalliance/corosio/issues/376
 *
 */
template <typename F>
Task<void> call_and_keep(F function)
{
   co_await function();
}
} // namespace detail
/// \endcond

/// Starts \p task on \p executor, detached: nobody waits for it, and what it throws is dropped.
/// \param executor What to run it on.
/// \param task What to run.
inline void launch(const Executor& executor, Task<void> task)
{
   capy::run_async(executor, []() noexcept {}, [](std::exception_ptr) noexcept {})(std::move(task));
}

/// Starts \p task on \p executor and calls \p on_done with what it threw, if anything, when it
/// is done: <tt>void(const std::exception_ptr&)</tt>.
/// \param executor What to run it on.
/// \param task What to run.
/// \param on_done What to call when it is done.
template <typename F>
inline void launch(const Executor& executor, Task<void> task, F&& on_done)
{
   auto done = std::make_shared<std::decay_t<F>>(std::forward<F>(on_done));
   capy::run_async(
      executor,
      [done]() noexcept { //
         (*done)(std::exception_ptr{});
      },
      [done](std::exception_ptr ep) noexcept { //
         (*done)(ep);
      })(std::move(task));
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
   launch(executor, detail::call_and_keep<std::decay_t<F>>(std::forward<F>(function)));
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
   launch(executor, detail::call_and_keep<std::decay_t<F>>(std::forward<F>(function)),
          std::forward<OnDone>(on_done));
}

/// \cond internal
/**
 * Runs \p task as the operation \p handler stands for. The caller's stop token becomes the task's,
 * so cancelling the caller cancels the task. A task that throws completes it with the error code
 * of what it threw.
 */
template <typename... T>
inline void launch(const Executor& executor, IoTask<T...> task,
                   Completion<void(error_code, T...)>&& handler)
{
   std::stop_token token;
   if (auto* state = handler.state())
      token = state->env->stop_token;

   auto shared = std::make_shared<Completion<void(error_code, T...)>>(std::move(handler));
   capy::run_async(
      executor, token,
      [shared](results<T...> result) noexcept { //
         std::apply(std::move(*shared), std::move(result));
      },
      [shared](std::exception_ptr ep) noexcept { //
         std::move (*shared)(code(ep), T{}...);
      })(std::move(task));
}

/// \endcond

// -------------------------------------------------------------------------------------------------

/// \cond internal
/// What yield_now() returns.
struct YieldNow
{
   bool await_ready() const noexcept { return false; }
   std::coroutine_handle<> await_suspend(std::coroutine_handle<> h, const capy::await_context* env)
   {
      env->executor.post(env->park(h));
      return std::noop_coroutine();
   }
   void await_resume() const noexcept {}
};

/// \endcond

/// Lets whatever else is ready to run on the caller's executor run first.
inline YieldNow yield_now() { return {}; }

/// Calls \p function from \p executor's queue, after whatever is running now has returned.
template <typename F>
inline void run_later(const Executor& executor, F&& function)
{
   launch(executor, [](std::decay_t<F> function) -> Task<void> {
      co_await yield_now();
      function();
   }(std::forward<F>(function)));
}

/**
 * Calls \p function on \p executor: right away if the caller runs on it already, later if not.
 * That is how capy starts a task, see launch(): it dispatches.
 */
template <typename F>
inline void dispatch_to(const Executor& executor, F&& function)
{
   launch(executor, [](std::decay_t<F> function) -> Task<void> {
      function();
      co_return;
   }(std::forward<F>(function)));
}

/// \cond internal
namespace detail
{
/**
 * A capy strand on a corosio io_context, forwarding to it. capy::any_executor does not take a
 * capy::strand itself (which keeps the constructors of a strand<any_executor> apart), but it
 * takes this.
 */
class Strand
{
public:
   explicit Strand(const boost::corosio::io_context::executor_type& executor) : strand_(executor) {}

   auto& context() const noexcept { return strand_.context(); }
   void on_work_started() const noexcept { strand_.on_work_started(); }
   void on_work_finished() const noexcept { strand_.on_work_finished(); }
   std::coroutine_handle<> dispatch(capy::coro_chain&& c) const
   {
      return strand_.dispatch(std::move(c));
   }
   void post(capy::work_item&& w) const { strand_.post(std::move(w)); }
   bool operator==(const Strand&) const noexcept = default;

private:
   capy::strand<boost::corosio::io_context::executor_type> strand_;
};
} // namespace detail

namespace detail
{
/// A new strand on the corosio::io_context \p executor belongs to, see new_strand() in timer.hpp.
inline Executor corosio_strand(const Executor& executor)
{
   auto& context = static_cast<boost::corosio::io_context&>(executor.context());
   return Executor(Strand(context.get_executor()));
}
} // namespace detail

namespace detail
{
/// What when_both() yields: as Asio's awaitable operator && does.
template <typename A, typename B>
using both_t = std::conditional_t<std::is_void_v<A>, B,
                                  std::conditional_t<std::is_void_v<B>, A, std::tuple<A, B>>>;

/// What a task returns, with \c std::monostate for nothing.
template <typename T>
using value_t = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

/**
 * \p task as what capy::when_all() and capy::when_any() take, an operation with a results tuple,
 * keeping its value. What it throws passes through.
 */
template <typename T>
capy::task<results<>> as_io(Task<T> task, std::optional<value_t<T>>& result)
{
   if constexpr (std::is_void_v<T>)
   {
      co_await std::move(task);
      result.emplace();
   }
   else
      result.emplace(co_await std::move(task));
   co_return results<>{};
}
} // namespace detail
/// \endcond

/**
 * Runs \p a and \p b concurrently, until both are done, and yields what they return: nothing,
 * the one value, or both as a tuple. If one of them throws, the other is requested to stop, and
 * the exception is rethrown once both are done.
 *
 * \param a One of the two.
 * \param b The other one.
 * \return What to await.
 */
template <typename A, typename B>
Task<detail::both_t<A, B>> when_both(Task<A> a, Task<B> b)
{
   std::optional<detail::value_t<A>> ra;
   std::optional<detail::value_t<B>> rb;
   std::ignore =
      co_await capy::when_all(detail::as_io(std::move(a), ra), detail::as_io(std::move(b), rb));
   if constexpr (std::is_void_v<A> && std::is_void_v<B>)
      co_return;
   else if constexpr (std::is_void_v<A>)
      co_return std::move(*rb);
   else if constexpr (std::is_void_v<B>)
      co_return std::move(*ra);
   else
      co_return std::tuple{std::move(*ra), std::move(*rb)};
}

/**
 * Runs \p a and \p b concurrently, until one of them succeeds, which requests the other to stop,
 * and yields what it returned as a variant, with \c std::monostate for nothing. That is what
 * capy::when_any() does: one that throws does not succeed, and only when both have thrown is
 * one of the exceptions rethrown. Waits for the other one to finish all the same.
 *
 * \param a One of the two.
 * \param b The other one.
 * \return What to await.
 */
template <typename A, typename B>
Task<std::variant<detail::value_t<A>, detail::value_t<B>>> when_either(Task<A> a, Task<B> b)
{
   std::optional<detail::value_t<A>> ra;
   std::optional<detail::value_t<B>> rb;
   auto winner =
      co_await capy::when_any(detail::as_io(std::move(a), ra), detail::as_io(std::move(b), rb));
   using result = std::variant<detail::value_t<A>, detail::value_t<B>>;
   switch (winner.index())
   {
   case 1:
      co_return result{std::in_place_index<0>, std::move(*ra)};
   case 2:
      co_return result{std::in_place_index<1>, std::move(*rb)};
   default:
      throw_error(std::get<0>(winner)); // as_io() never reports an error code
   }
}

// -------------------------------------------------------------------------------------------------

/**
 * Lets a coroutine that has been cancelled go on awaiting, to clean up after the cancellation. A
 * stop request can not be taken back, and nothing a coroutine awaits throws because of one, so
 * there is nothing to reset: what is awaited for the clean-up has to be shielded().
 *
 * \return What to await.
 */
inline Task<void> reset_cancellation() { co_return; }

/**
 * Awaits \p task although the caller has been cancelled already: the task runs with a stop token
 * of its own, as a stop request can not be taken back.
 *
 * \param task What to await.
 * \return What to await instead.
 */
template <typename T>
Task<T> shielded(Task<T> task)
{
   co_return co_await capy::run(std::stop_token{})(std::move(task));
}

// =================================================================================================

/// \cond internal

/**
 * Tells a coroutine later on whether it has been cancelled, once it has awaited this:
 * <tt>const auto cancellation = co_await this_cancellation;</tt>, then
 * <tt>if (cancelled(cancellation))</tt>, which needs nothing awaited. It is the coroutine's stop
 * token.
 */
inline constexpr auto& this_cancellation = capy::this_coro::stop_token;

/// Whether the coroutine that awaited \c this_cancellation for \p token has been cancelled.
inline bool cancelled(const std::stop_token& token) noexcept { return token.stop_requested(); }

// -------------------------------------------------------------------------------------------------

/**
 * Wakes up the coroutine that waits for it: capy's \c async_event. The event is latched: one that
 * is set while nobody waits is still set when the next \c wait() comes along, which then does not
 * wait at all. A loop that waits for more work clears it at its top, before it looks for work, so
 * that nothing set while it was looking gets lost.
 */
class Event
{
public:
   void set() { event_.set(); }
   void clear() noexcept { event_.clear(); }
   bool is_set() const noexcept { return event_.is_set(); }
   auto wait() { return event_.wait(); }

private:
   capy::async_event event_;
};

// -------------------------------------------------------------------------------------------------

/**
 * Counts the tasks it has launched, so that they can be joined: \c join() completes once every one
 * of them is through. A task that launch() starts on its own is detached, and nobody can tell when
 * it is over; a scope is what an object that starts work of its own uses to give its owner a point
 * at which all of it is over. It is the "counting scope" of P3149, for coroutines.
 *
 * The scope has a stop request of its own, a \c std::stop_source, whose token every task it runs
 * gets: \c request_stop() cancels each of them, as a cancelled caller would, and a task that comes
 * along after that is cancelled as it starts. Tasks that end by other means, because their owner
 * closes what they wait on, can be counted by a scope nobody stops.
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

   /// Starts \p task on \p executor, counted, and with the scope's stop token.
   void launch(const Executor& executor, Task<void> task)
   {
      launch(executor, std::move(task), [](const std::exception_ptr&) noexcept {});
   }

   /// The same, and calls \p on_done with what the task threw, if anything, before it is no
   /// longer counted.
   template <typename F>
   void launch(const Executor& executor, Task<void> task, F&& on_done)
   {
      state_->add();
      auto done = std::make_shared<std::decay_t<F>>(std::forward<F>(on_done));
      capy::run_async(
         executor, state_->stop.get_token(),
         [state = state_, done]() noexcept {
            Remove remove{state};
            (*done)(std::exception_ptr{});
         },
         [state = state_, done](std::exception_ptr ex) noexcept {
            Remove remove{state};
            (*done)(ex);
         })(std::move(task));
   }

   /**
    * Awaits \p task on the caller's executor, counted, and with the scope's stop token instead of
    * the caller's: for a task that is part of another one, but has to be stopped when the scope
    * is, as a request handler that a connection awaits. Rethrows what the task threw.
    */
   Task<void> run(Task<void> task) { return run(state_, std::move(task)); }

   /// Requests every task the scope runs to stop, and those it is going to run from now on.
   void request_stop() { state_->stop.request_stop(); }

   /**
    * Waits until no task is left, on the scope's executor. Only one coroutine may join at a time.
    *
    * The caller's stop request does not reach the wait: it waits for the end of what has to end,
    * and returning before that would defeat its purpose. Stopping the tasks is what
    * \c request_stop() is for.
    */
   Task<void> join() { return join({*this}); }

   /// Joins each of \p scopes in turn, as one wait that the caller's stop request does not reach.
   static Task<void> join(std::vector<Scope> scopes)
   {
      for (auto& scope : scopes)
      {
         auto executor = scope.state_->executor;
         co_await capy::run(std::move(executor), std::stop_token{})(wait(scope.state_));
      }
   }

private:
   /// Shared with the tasks' completion handlers, which may run after the last copy is gone.
   struct State : std::enable_shared_from_this<State>
   {
      explicit State(Executor executor) : executor(std::move(executor)) {}

      void add()
      {
         auto lock = std::lock_guard(mutex);
         ++count;
      }

      void remove()
      {
         {
            auto lock = std::lock_guard(mutex);
            if (--count)
               return;
         }
         dispatch_to(executor, [self = shared_from_this()] { self->done.set(); });
      }

      bool empty()
      {
         auto lock = std::lock_guard(mutex);
         return count == 0;
      }

      Executor executor;
      std::mutex mutex;
      size_t count = 0;
      std::stop_source stop;
      Event done; ///< on executor: set when the last task is gone
   };

   /// Uncounts a task once its completion handler is through, whatever that does.
   struct Remove
   {
      ~Remove() { state->remove(); }
      std::shared_ptr<State> state;
   };

   static Task<void> run(std::shared_ptr<State> state, Task<void> task)
   {
      state->add();
      Remove remove{state};
      co_await capy::run(state->stop.get_token())(std::move(task));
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

/// \endcond

// =================================================================================================

} // namespace anyhttp::inline corosio