// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Peter Eisenlohr
// SPDX-License-Identifier: BSL-1.0

//
// An executor of Asio's, as one of Capy's: what runs a Capy task on an Asio context. After
// nativepg's asio_executor.hpp, https://github.com/anarthal/nativepg/pull/157.
//
#pragma once

// The bridge is for the COROSIO build, whose runtime it adapts Asio to: on ASIO, this is empty.
#include "anyhttp/config.hpp"

#if ANYHTTP_COROSIO

#include "anyhttp/runtime.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/execution/context.hpp>
#include <boost/asio/execution/outstanding_work.hpp>
#include <boost/asio/execution_context.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/prefer.hpp>
#include <boost/asio/query.hpp>
#include <boost/asio/strand.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/capy/ex/work.hpp>

#include <coroutine>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>

namespace anyhttp::inline corosio
{

namespace detail
{

//
// The Capy side of an Asio context, which is there once for each: a service of Asio's, and so shut
// down and destroyed along with the context.
//
// It counts work, too. Capy has on_work_started() and on_work_finished(), where an any_io_executor
// has only an executor whose copies are the work. So there is one of those while the count is not
// zero. Which of the context's executors it is made from makes no difference: all that it does is
// keep the context from running out of work.
//
class asio_context_service final : public boost::asio::execution_context::service,
                                   public boost::capy::execution_context
{
public:
   static inline boost::asio::execution_context::id id{};

   explicit asio_context_service(boost::asio::execution_context& context)
      : boost::asio::execution_context::service(context), boost::capy::execution_context(this)
   {
   }

   asio_context_service(const asio_context_service&) = delete;
   asio_context_service& operator=(const asio_context_service&) = delete;

   /**
    * Registers the backend for Asio on this context, for backend_of() to find, with the context's
    * own executor that \p executor runs on. Defined in io_backend.hpp, as is the backend.
    */
   void provide_backend(const boost::asio::any_io_executor& executor);

   /// The context's own executor, once provide_backend() has been called.
   boost::asio::any_io_executor io_executor() const
   {
      const std::lock_guard lock(mutex_);
      return io_executor_.value();
   }

   void work_started(const boost::asio::any_io_executor& executor)
   {
      const std::lock_guard lock(mutex_);
      if (count_++ == 0 && !shut_down_)
         work_.emplace(
            boost::asio::prefer(executor, boost::asio::execution::outstanding_work.tracked));
   }

   void work_finished() noexcept
   {
      std::optional<boost::asio::any_io_executor> released; // without holding the lock
      const std::lock_guard lock(mutex_);
      if (--count_ == 0)
         released.swap(work_);
   }

private:
   //
   // The scheduler, which the work refers to, is there until every service is shut down, but not
   // necessarily until this one is destroyed.
   //
   void shutdown() override
   {
      boost::capy::execution_context::shutdown();

      std::optional<boost::asio::any_io_executor> released;
      const std::lock_guard lock(mutex_);
      shut_down_ = true;
      released.swap(work_);
   }

   mutable std::mutex mutex_;
   std::size_t count_ = 0;
   bool shut_down_ = false;
   std::optional<boost::asio::any_io_executor> work_;
   std::optional<boost::asio::any_io_executor> io_executor_;
};

} // namespace detail

/** An executor of Asio's that Capy can run its tasks on.

    It takes whatever `boost::asio::any_io_executor` does, strands among
    them. The context has to be there for as long as it is used.
 */
class asio_executor
{
public:
   explicit asio_executor(boost::asio::any_io_executor executor)
      : executor_(std::move(executor)),
        context_(&boost::asio::use_service<detail::asio_context_service>(
           boost::asio::query(executor_, boost::asio::execution::context)))
   {
      context_->provide_backend(executor_);
   }

   /** The executor that this was made from. */
   const boost::asio::any_io_executor& inner() const noexcept { return executor_; }

   bool operator==(const asio_executor& other) const noexcept
   {
      return executor_ == other.executor_;
   }

   boost::capy::execution_context& context() const noexcept { return *context_; }

   void on_work_started() const noexcept { context_->work_started(executor_); }
   void on_work_finished() const noexcept { context_->work_finished(); }

   //
   // Resumes right away where that is the place for it, as capy's own executors and strands do:
   // anyhttp relies on it, as it launches a session and then uses it, expecting it to have started.
   // any_io_executor cannot say whether it is running in this thread, but the executor of an
   // io_context and a strand of Asio's on either can, which covers the backend's strands. On any
   // other, it goes through the queue.
   //
   std::coroutine_handle<> dispatch(boost::capy::coro_chain&& chain) const
   {
      if (running_in_this_thread())
         return chain.release_handle();

      post(std::move(chain));
      return std::noop_coroutine();
   }

   //
   // Capy takes an exception to mean that 'work' is still the caller's. Where Asio has taken it and
   // failed after that, it is gone, and has unwound whatever was waiting for it.
   //
   void post(boost::capy::work_item&& work) const
   {
      try
      {
         boost::asio::post(executor_, std::move(work));
      }
      catch (...)
      {
         if (work)
            throw;
      }
   }

private:
   bool running_in_this_thread() const noexcept
   {
      using io_executor = boost::asio::io_context::executor_type;
      if (const auto* executor = executor_.target<io_executor>())
         return executor->running_in_this_thread();
      if (const auto* strand = executor_.target<boost::asio::strand<io_executor>>())
         return strand->running_in_this_thread();
      if (const auto* strand =
             executor_.target<boost::asio::strand<boost::asio::any_io_executor>>())
         return strand->running_in_this_thread();
      return false;
   }

   boost::asio::any_io_executor executor_;
   detail::asio_context_service* context_;
};

} // namespace anyhttp::inline corosio

//
// An executor of Asio's comes with the backend of its context, which backend_of() finds there: the
// constructor of asio_executor registers it, with asio_context_service::provide_backend().
//
#include "anyhttp/ext/asio/io_backend.hpp" // IWYU pragma: export

#endif // ANYHTTP_COROSIO
