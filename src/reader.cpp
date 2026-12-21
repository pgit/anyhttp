#include "anyhttp/reader_impl.hpp"

#include <boost/asio/buffer.hpp>

namespace anyhttp
{

// =================================================================================================

Reader::Reader(std::shared_ptr<Reader::Impl> impl) noexcept : impl_(std::move(impl)) {}

Reader::Reader(Reader&&) noexcept = default;
Reader& Reader::operator=(Reader&&) noexcept = default;

Reader::~Reader() { reset(); }

void Reader::reset() noexcept
{
   if (impl_)
   {
      impl_->destroy();
      impl_.reset();
   }
}

// -------------------------------------------------------------------------------------------------

Reader::executor_type Reader::get_executor() const noexcept
{
   return impl_ ? impl_->get_executor() : executor_type{};
}

std::string Reader::log_prefix() const { return impl_ ? impl_->log_prefix() : std::string{}; }

std::optional<size_t> Reader::content_length() const noexcept
{
   return impl_ ? impl_->content_length() : std::nullopt;
}

static IoTask<size_t> no_reader() { co_return std::tuple{errors::bad_descriptor, size_t{0}}; }

//
// The API speaks capy's buffers, the backends Asio's.
//
IoTask<size_t> Reader::read_some(MutableBuffer buffer)
{
   return impl_ ? impl_->read_some(boost::asio::mutable_buffer(buffer.data(), buffer.size()))
                : no_reader();
}

// =================================================================================================

} // namespace anyhttp
