#pragma once

//
// The runtime layer for capy/corosio: coroutines only, capy::task, capy::any_executor,
// std::stop_token for cancellation. See anyhttp/runtime.hpp for what this is.
// asio/runtime.hpp defines the same names for Boost.Asio and has their documentation; what
// is said here is what differs.
//
// Threads work as with ASIO: a server with Config::use_strand puts every connection on a capy
// strand of its own. corosio resumes a coroutine after I/O through the coroutine's executor, so
// one that runs on a strand stays there. Like ASIO's, an operation may only be cancelled from the
// strand its caller runs on: a stop callback runs on the thread that requests the stop.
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
#include <boost/corosio/delay.hpp>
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

// =================================================================================================

template <typename T = void>
using Task = capy::task<T>;

using Executor = capy::any_executor;

/// corosio has one endpoint type for TCP and UDP alike: an overload set on TcpEndpoint and
/// UdpEndpoint, which compiles with ASIO, is a redefinition here.
using IpAddress = boost::corosio::ip_address;
using TcpEndpoint = boost::corosio::endpoint;
using UdpEndpoint = boost::corosio::endpoint;

/// \p address, or the IPv4 address an IPv4-mapped IPv6 one maps. Defined in net.cpp.
IpAddress normalize(IpAddress address);

using std::error_code;

using capy::results;

template <typename... Ts>
using IoTask = Task<results<Ts...>>;

/// capy's buffers: the public headers include nothing of Boost.Asio's on COROSIO. The generic and
/// protocol code still speaks Asio's, and the API converts at its boundary.
using ConstBuffer = capy::const_buffer;
using MutableBuffer = capy::mutable_buffer;

template <typename... Args>
auto make_buffer(Args&&... args) noexcept
   -> decltype(capy::make_buffer(std::forward<Args>(args)...))
{
   return capy::make_buffer(std::forward<Args>(args)...);
}

// =================================================================================================

/// Portable error conditions, see asio/runtime.hpp.
using errc = std::errc;

namespace errors
{
inline const error_code eof = capy::error::eof;
inline const error_code partial_message = capy::error::stream_truncated;
inline const error_code canceled = capy::error::canceled;
inline const error_code would_block = std::make_error_code(std::errc::operation_would_block);
inline const error_code connection_aborted = std::make_error_code(std::errc::connection_aborted);
inline const error_code bad_descriptor = std::make_error_code(std::errc::bad_file_descriptor);
inline const error_code already_started =
   std::make_error_code(std::errc::connection_already_in_progress);
inline const error_code header_limit =
   boost::http::make_error_code(boost::http::error::headers_limit);
inline const error_code end_of_stream =
   boost::http::make_error_code(boost::http::error::end_of_stream);
} // namespace errors

/// What the runtime throws an error_code as.
using system_error = std::system_error;

[[noreturn]] inline void throw_error(const error_code& ec) { throw std::system_error(ec); }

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
 * An operation that has been started and not completed yet, see asio/runtime.hpp. Here,
 * it refers to the state of the awaitable its caller waits on. Invoking it posts the caller's
 * resumption, it never resumes it inline -- except while the operation is still being started,
 * see Initiation::await_suspend().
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

template <typename Handler, typename... Args>
inline void complete_immediately(Handler&& handler, const Executor&, Args&&... args)
{
   if (handler)
      std::move(handler)(std::forward<Args>(args)...);
}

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
      // it has returned, as ASIO's awaitables do: by then the stack is the caller's own again,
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

/// Starts an operation that completes a \c Completion, and waits for it.
template <typename Signature, typename Init>
auto initiate(Init&& init)
{
   return detail::Initiation<Signature, std::decay_t<Init>>(std::forward<Init>(init));
}

/// A function that returns a `Task<void>`, see asio/runtime.hpp.
template <typename F>
concept TaskFunction = requires(std::decay_t<F>& function) {
   { function() } -> std::same_as<Task<void>>;
};

namespace detail
{
/**
 * The task \p function returns, with the function in the frame around it. capy::run_async() takes
 * only a task, where ASIO's co_spawn() takes the function as well, and keeps it.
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

/// Starts \p task on \p executor, detached: nobody waits for it, and what it throws is dropped.
inline void launch(const Executor& executor, Task<void> task)
{
   capy::run_async(executor, []() noexcept {}, [](std::exception_ptr) noexcept {})(std::move(task));
}

/// Starts \p task on \p executor and calls \p on_done with what it threw, if anything.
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

/// Calls \p function on \p executor and runs the task it returns, detached. The function is kept
/// until that task is done, so a lambda may have captures, see asio/runtime.hpp.
template <TaskFunction F>
inline void launch(const Executor& executor, F&& function)
{
   launch(executor, detail::call_and_keep<std::decay_t<F>>(std::forward<F>(function)));
}

/// The same, and calls \p on_done with what the function or its task threw, if anything.
template <TaskFunction F, typename OnDone>
inline void launch(const Executor& executor, F&& function, OnDone&& on_done)
{
   launch(executor, detail::call_and_keep<std::decay_t<F>>(std::forward<F>(function)),
          std::forward<OnDone>(on_done));
}

/**
 * Runs \p task as the operation \p handler stands for. The caller's stop token becomes the task's,
 * so cancelling the caller cancels the task.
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

// -------------------------------------------------------------------------------------------------

/// Lets whatever else is ready to run on the caller's executor run first.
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

/**
 * A new strand on the io_context \p executor belongs to, for a connection that has to be
 * serialized against itself while the context runs on several threads. The strand wraps the
 * context's own executor, not \p executor, which may be a strand itself.
 */
inline Executor new_strand(const Executor& executor)
{
   auto& context = static_cast<boost::corosio::io_context&>(executor.context());
   return Executor(detail::Strand(context.get_executor()));
}

/// Waits for \p duration to pass, or until cancelled (errors::canceled).
inline Task<error_code> delay(std::chrono::steady_clock::duration duration)
{
   auto [ec] = co_await boost::corosio::delay(duration);
   co_return ec;
}

namespace detail
{
/// What when_both() yields: as ASIO's awaitable operator && does.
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

/// Runs \p a and \p b concurrently, until both are done, see asio/runtime.hpp.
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
 * Runs \p a and \p b concurrently, until one of them succeeds, see asio/runtime.hpp. That
 * is what capy::when_any() does: a child that throws does not win, and when none has won, it
 * rethrows what one of them threw.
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

/// A stop request can not be taken back: nothing to reset, see asio/runtime.hpp.
inline Task<void> reset_cancellation() { co_return; }

/// Awaits \p task with a stop token of its own, see asio/runtime.hpp.
template <typename T>
Task<T> shielded(Task<T> task)
{
   co_return co_await capy::run(std::stop_token{})(std::move(task));
}

// =================================================================================================

/// The stop token, which tells whether the coroutine has been cancelled, see asio/runtime.hpp.
inline constexpr auto& this_cancellation = capy::this_coro::stop_token;

/// Whether the coroutine that awaited \c this_cancellation for \p token has been cancelled.
inline bool cancelled(const std::stop_token& token) noexcept { return token.stop_requested(); }

// -------------------------------------------------------------------------------------------------

/// capy's async_event, see asio/runtime.hpp.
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
 * A timer that calls back when it expires, see asio/runtime.hpp. Each arm() starts a wait
 * of its own, which the next arm() or cancel() stops.
 *
 * A wait whose delay has expired may still be queued, behind the strand, when it is stopped: it
 * looks at its stop token again once it runs, so that a callback that has been replaced or
 * cancelled is never called.
 */
class Timer
{
public:
   explicit Timer(const Executor& executor) : executor_(executor) {}
   Timer(const Timer&) = delete;
   Timer& operator=(const Timer&) = delete;
   ~Timer() { cancel(); }

   template <typename Rep, typename Period, typename F>
   void arm(std::chrono::duration<Rep, Period> delay, F&& on_expiry)
   {
      cancel();
      stop_.emplace();
      auto wait = [](std::chrono::steady_clock::duration delay,
                     std::function<void()> on_expiry) -> Task<void> {
         auto [ec] = co_await boost::corosio::delay(delay);
         // Hoisted out of the condition: GCC cannot parse a co_await inside a member call.
         const std::stop_token token = co_await capy::this_coro::stop_token;
         if (!ec && !token.stop_requested())
            on_expiry();
      };
      capy::run_async(
         executor_, stop_->get_token(), []() noexcept {},
         [](const std::exception_ptr&) noexcept {})(
         wait(std::chrono::duration_cast<std::chrono::steady_clock::duration>(delay),
              std::function<void()>(std::forward<F>(on_expiry))));
   }

   void cancel()
   {
      if (stop_)
         stop_->request_stop();
      stop_.reset();
   }

private:
   Executor executor_;
   std::optional<std::stop_source> stop_;
};

// -------------------------------------------------------------------------------------------------

/**
 * Counts the tasks it has launched, so that they can be joined, see asio/runtime.hpp. The scope's
 * stop request is a \c std::stop_source, whose token every task it runs gets.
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

   /// Awaits \p task on the caller's executor, counted, and with the scope's stop token instead of
   /// the caller's, see asio/runtime.hpp. Rethrows what the task threw.
   Task<void> run(Task<void> task) { return run(state_, std::move(task)); }

   /// Requests every task the scope runs to stop, and those it is going to run from now on.
   void request_stop() { state_->stop.request_stop(); }

   /// Waits until no task is left, on the scope's executor and with no stop token, see
   /// asio/runtime.hpp. Only one coroutine may join at a time.
   Task<void> join() { return join({*this}); }

   /// Joins each of \p scopes in turn, see asio/runtime.hpp.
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

// =================================================================================================

} // namespace anyhttp::inline corosio