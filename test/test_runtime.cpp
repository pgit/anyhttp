//
// What anyhttp/runtime.hpp offers generic code.
//
#include "anyhttp/runtime.hpp"

#include <boost/capy/ex/run_async.hpp>
#include <boost/corosio/io_context.hpp>

#include <stop_token>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <exception>
#include <memory>
#include <optional>
#include <vector>

using namespace anyhttp;
using namespace std::chrono_literals;
using namespace testing;

namespace
{

using Clock = std::chrono::steady_clock;

/// Longer than any test here may take: a delay of this that is not cancelled fails the test.
constexpr auto forever = 10s;

using IoContext = boost::corosio::io_context;

/// Runs a task that is cancelled from outside: through the stop token it is run with.
class Cancellable
{
public:
   void start(const Executor& executor, Task<error_code> task, std::optional<error_code>& result)
   {
      auto run = [](Task<error_code> task, std::optional<error_code>& result) -> Task<void> {
         result = co_await std::move(task);
      };
      boost::capy::run_async(executor, stop_.get_token())(run(std::move(task), result));
   }

   void cancel() { stop_.request_stop(); }

private:
   std::stop_source stop_;
};

} // namespace

// =================================================================================================

//
// A coroutine's frame refers to the closure of the lambda it was made from, it does not hold it. So
// a lambda with captures is passed to launch(), which keeps it, rather than called in the argument:
// "[p]() -> Task<void> { ... }()" destroys the closure when launch() returns, before the task is
// done.
//
// The coroutines yield before they look at what they have captured: ASAN tells if it is gone.
//
TEST(Runtime, CapturingCoroutines)
{
   IoContext context;
   std::vector<int> seen;

   launch(context.get_executor(), [&seen, p = std::make_unique<int>(1)]() -> Task<void> {
      co_await yield_now();
      seen.push_back(*p);
   });

   // An lvalue is copied.
   {
      auto function = [&seen, p = std::make_shared<int>(2)]() -> Task<void> {
         co_await yield_now();
         seen.push_back(*p);
      };
      launch(context.get_executor(), function);
   }

   // This one may be called: an explicit object parameter by value puts the closure in the frame.
   launch(context.get_executor(), [&seen, p = std::make_unique<int>(3)](this auto) -> Task<void> {
      co_await yield_now();
      seen.push_back(*p);
   }());

   context.run();
   EXPECT_THAT(seen, UnorderedElementsAre(1, 2, 3));
}

TEST(Runtime, WHEN_a_launched_function_is_done_THEN_its_captures_are_released)
{
   IoContext context;
   auto captured = std::make_shared<int>(42);
   bool done = false;

   launch(
      context.get_executor(),
      [captured]() -> Task<void> {
         co_await yield_now();
         EXPECT_EQ(captured.use_count(), 2);
      },
      [&](const std::exception_ptr& ep) {
         EXPECT_FALSE(ep);
         done = true;
      });
   EXPECT_EQ(captured.use_count(), 2);
   context.run();

   EXPECT_TRUE(done);
   EXPECT_EQ(captured.use_count(), 1);
}

TEST(Runtime, WHEN_a_launched_function_throws_THEN_on_done_gets_the_exception)
{
   IoContext context;
   std::vector<error_code> errors;
   auto on_done = [&](const std::exception_ptr& ep) { errors.push_back(code(ep)); };

   // from the coroutine
   launch(
      context.get_executor(),
      [ec = make_error_code(errc::broken_pipe)]() -> Task<void> {
         co_await yield_now();
         throw_error(ec);
      },
      on_done);

   // from the function itself, which is no coroutine and never returns a task
   launch(
      context.get_executor(),
      [ec = make_error_code(errc::timed_out)]() -> Task<void> { throw_error(ec); }, on_done);

   context.run();
   EXPECT_THAT(errors, UnorderedElementsAre(errc::broken_pipe, errc::timed_out));
}

TEST(Runtime, WHEN_delay_is_cancelled_THEN_it_completes_right_away_with_canceled)
{
   IoContext context;
   Cancellable cancellable;
   std::optional<error_code> result;

   cancellable.start(context.get_executor(), delay(forever), result);
   run_later(context.get_executor(), [&] { cancellable.cancel(); }); // once the timer waits
   const auto start = Clock::now();
   context.run();

   EXPECT_LT(Clock::now() - start, 1s);
   ASSERT_TRUE(result);
   EXPECT_EQ(*result, errc::operation_canceled) << result->message();
}

TEST(Runtime, WHEN_delay_is_not_cancelled_THEN_it_completes_without_error_once_it_has_passed)
{
   IoContext context;
   Cancellable cancellable;
   std::optional<error_code> result;

   cancellable.start(context.get_executor(), delay(50ms), result);
   const auto start = Clock::now();
   context.run();

   EXPECT_GE(Clock::now() - start, 50ms);
   ASSERT_TRUE(result);
   EXPECT_FALSE(*result) << result->message();
}

TEST(Runtime, WHEN_the_other_task_of_when_either_finishes_first_THEN_delay_is_cancelled)
{
   IoContext context;
   std::optional<size_t> index;

   auto race = [](std::optional<size_t>& index) -> Task<void> {
      auto result = co_await when_either(delay(forever), delay(10ms));
      index = result.index();
   };
   launch(context.get_executor(), race(index));
   const auto start = Clock::now();
   context.run();

   EXPECT_LT(Clock::now() - start, 1s) << "when_either() waited for the delay it cancelled";
   ASSERT_TRUE(index);
   EXPECT_EQ(*index, 1);
}

// =================================================================================================

TEST(Runtime, WHEN_timer_is_rearmed_or_cancelled_THEN_only_the_last_callback_runs)
{
   IoContext context;
   Timer timer(context.get_executor());
   std::vector<int> fired;

   timer.arm(1ms, [&] { fired.push_back(1); });
   timer.arm(2ms, [&] { fired.push_back(2); });
   Timer other(context.get_executor());
   other.arm(1ms, [&] { fired.push_back(3); });
   other.cancel();
   context.run();
   EXPECT_THAT(fired, ElementsAre(2));
}
