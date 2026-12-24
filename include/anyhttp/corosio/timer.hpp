#pragma once

//
// The last part of the runtime layer, apart from corosio/runtime.hpp as it waits through an
// io_backend, which needs what is in there.
//

#include "anyhttp/corosio/runtime.hpp"
#include "anyhttp/io_backend.hpp"

#include <chrono>
#include <exception>
#include <functional>
#include <optional>
#include <stop_token>
#include <utility>

namespace anyhttp::inline corosio
{

// =================================================================================================

/// What makes the sockets, the timers and the strands: the io_backend, see anyhttp/io_backend.hpp.
using IoBackend = bound_io_backend;

/// The executor that everything runs on that does not say otherwise.
inline Executor executor_of(const IoBackend& backend) { return backend.get_executor(); }

/// A new strand on the event loop of \p backend, see the one that takes an executor.
inline Executor new_strand(const IoBackend& backend) { return backend.make_strand(); }

/**
 * A new strand on the event loop \p executor belongs to, for a connection that has to be
 * serialized against itself while the context runs on several threads. It wraps the context's own
 * executor, not \p executor, which may be a strand itself.
 */
inline Executor new_strand(const Executor& executor) { return backend_of(executor).make_strand(); }

/// Waits for \p duration to pass, or until cancelled (errors::canceled), on the event loop of the
/// caller.
inline Task<error_code> delay(std::chrono::steady_clock::duration duration)
{
   const auto deadline = std::chrono::steady_clock::now() + duration;
   const Executor executor = co_await capy::this_coro::executor;
   const IoBackend backend = backend_of(executor);
   auto [ec] = co_await backend.delay(deadline);
   co_return ec;
}

// -------------------------------------------------------------------------------------------------

/// \cond internal
/**
 * A timer that calls back when it expires, which is what an engine with timeouts of its own
 * (ngtcp2) needs: it tells when, and wants to be called then. Arming the timer again replaces
 * both the expiry and the callback. Callbacks run on the timer's executor. Each arm() starts a wait
 * of its own, which the next arm() or cancel() stops.
 *
 * A wait whose delay has expired may still be queued, behind the strand, when it is stopped: it
 * looks at its stop token again once it runs, so that a callback that has been replaced or
 * cancelled is never called.
 */
class Timer
{
public:
   /// Calls back on \p executor, and waits on the event loop of \p backend.
   Timer(IoBackend backend, Executor executor)
      : backend_(std::move(backend)), executor_(std::move(executor))
   {
   }
   /// The same on the event loop \p executor belongs to.
   explicit Timer(const Executor& executor) : Timer(backend_of(executor), executor) {}
   Timer(const Timer&) = delete;
   Timer& operator=(const Timer&) = delete;
   ~Timer() { cancel(); }

   template <typename Rep, typename Period, typename F>
   void arm(std::chrono::duration<Rep, Period> delay, F&& on_expiry)
   {
      cancel();
      stop_.emplace();
      auto wait = [](IoBackend backend, std::chrono::steady_clock::time_point deadline,
                     std::function<void()> on_expiry) -> Task<void> {
         auto [ec] = co_await backend.delay(deadline);
         // Hoisted out of the condition: GCC cannot parse a co_await inside a member call.
         const std::stop_token token = co_await capy::this_coro::stop_token;
         if (!ec && !token.stop_requested())
            on_expiry();
      };
      capy::run_async(
         executor_, stop_->get_token(), []() noexcept {},
         [](const std::exception_ptr&) noexcept {})(
         wait(backend_,
              std::chrono::steady_clock::now() +
                 std::chrono::duration_cast<std::chrono::steady_clock::duration>(delay),
              std::function<void()>(std::forward<F>(on_expiry))));
   }

   void cancel()
   {
      if (stop_)
         stop_->request_stop();
      stop_.reset();
   }

private:
   IoBackend backend_;
   Executor executor_;
   std::optional<std::stop_source> stop_;
};
/// \endcond

// =================================================================================================

} // namespace anyhttp::inline corosio
