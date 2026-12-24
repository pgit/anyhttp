#pragma once

//
// The last part of the runtime layer for capy/corosio, apart from corosio/runtime.hpp as it waits
// through an io_backend, which needs what is in there. asio/runtime.hpp has its counterpart.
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

/// What makes the sockets, the timers and the strands, see asio/runtime.hpp.
using IoBackend = bound_io_backend;

/// The backend for a client or a server that has been given an executor: corosio's, which the
/// executor has to be one of.
inline IoBackend backend_of(Executor executor) { return make_corosio_backend(std::move(executor)); }

/// The executor that everything runs on that does not say otherwise.
inline Executor executor_of(const IoBackend& backend) { return backend.get_executor(); }

/// A new strand on the event loop of \p backend, see the one that takes an executor.
inline Executor new_strand(const IoBackend& backend) { return backend.make_strand(); }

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
   /// Calls back on \p executor, and waits on the event loop of \p backend.
   Timer(IoBackend backend, Executor executor)
      : backend_(std::move(backend)), executor_(std::move(executor))
   {
   }
   /// The same on corosio's event loop, which \p executor has to be one of.
   explicit Timer(const Executor& executor) : Timer(make_corosio_backend(executor), executor) {}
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

// =================================================================================================

} // namespace anyhttp::inline corosio
