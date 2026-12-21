#pragma once

#include "common.hpp"

#include <boost/capy/concept/const_buffer_sequence.hpp>
#include <boost/capy/concept/write_stream.hpp>

#include <memory>
#include <optional>
#include <string>

namespace anyhttp
{

// =================================================================================================

/**
 * The writing half of a message, as a handle: what a \c server::Response and a \c client::Request
 * have in common, and all that an operation which only produces a body -- \c send() -- needs to
 * see of either.
 *
 * The counterpart of \c Reader, and owned the same way: \c server::Response and \c client::Request
 * derive from it and add no data members of their own, so moving one into a \c Writer hands off
 * the writing half with its ownership intact. See \c Reader for why the destructor is not virtual.
 */
class Writer
{
public:
   /// \cond internal
   /// The implementation, defined in \c writer_impl.hpp: what a protocol backend implements to
   /// be written to. Only code that implements or narrows one needs to see it.
   class Impl;

   explicit Writer(std::shared_ptr<Impl> impl) noexcept;
   Writer(Writer&&) noexcept;
   Writer& operator=(Writer&&) noexcept;
   ~Writer();
   /// \endcond

   /// The executor type, for what looks for one.
   using executor_type = Executor;

   /// Releases the implementation, as the destructor does. Writing afterwards fails.
   void reset() noexcept;

   /// \return Whether this handle has an implementation: not after \c reset(), or being moved from.
   explicit constexpr operator bool() const noexcept { return static_cast<bool>(impl_); }

   /// \return The executor of the session this message belongs to, or an empty one after
   /// \c reset(), with what that means for an operation started then, see
   /// \c Reader::get_executor().
   executor_type get_executor() const noexcept;

   /// \return The <tt>[proto:address:port.stream]</tt> tag the library's log lines carry for this
   /// message, without the brackets, or an empty string after \c reset().
   std::string log_prefix() const;

   /// Announces the length of the outgoing body, before its header is submitted.
   /// \param content_length The length, or nothing to take back what has been announced.
   void content_length(std::optional<size_t> content_length);

   /**
    * Writes \p buffer as part of the outgoing body, which stays open for more:
    * <tt>auto [ec, n] = co_await writer.write(buffer);</tt>
    *
    * An empty buffer writes nothing and is done at once -- use \c write_eof() to end the body.
    *
    * \param buffer What to write, which has to stay valid until the write is done.
    * \return The error, and how many bytes of \p buffer the writer has taken, see \c Write.
    */
   IoTask<size_t> write(ConstBuffer buffer);

   /**
    * Writes \p buffer, if any, as the last part of the outgoing body and ends it:
    * <tt>auto [ec, n] = co_await writer.write_eof();</tt>
    *
    * Both go out together, so ending a body that has a tail of data left costs no more than
    * writing that tail: no second, empty write and no extra round trip through the protocol
    * stack. Re-ending an already-ended body with an empty buffer is done at once and changes
    * nothing; with data attached it fails with \c errc::broken_pipe, just as writing that data
    * would -- there is no body left for it to belong to.
    *
    * \param buffer What to write, which has to stay valid until the write is done.
    * \return The error, and how many bytes of \p buffer the writer has taken, see \c Write.
    */
   IoTask<size_t> write_eof(ConstBuffer buffer = {});

   /**
    * Writes the first non-empty buffer of \p buffers as part of the body, and yields how much of
    * it the writer has taken: this is what makes a Writer a \c capy::WriteStream. The body stays
    * open, as with write().
    *
    * \param buffers What to write, which has to stay valid until the write is done.
    * \return The error, and how many bytes the writer has taken.
    */
   template <capy::ConstBufferSequence Buffers>
   IoTask<size_t> write_some(Buffers buffers)
   {
      for (auto it = capy::buffer_sequence_begin(buffers); it != capy::buffer_sequence_end(buffers);
           ++it)
         if (ConstBuffer buffer = *it; buffer.size() > 0)
            co_return co_await write(buffer);
      co_return std::tuple{error_code{}, size_t{0}};
   }

protected:
   /// \cond internal
   /// The implementation, for the derived handle to narrow to its own \c Impl. Never null.
   Impl& pimpl() const noexcept { return *impl_; }
   /// \endcond

private:
   std::shared_ptr<Impl> impl_;
};

static_assert(capy::WriteStream<Writer>);

// =================================================================================================

} // namespace anyhttp
