#pragma once

#include "anyhttp/common.hpp" // IWYU pragma: keep

#include "anyhttp/client_impl.hpp"
#include "anyhttp/server_impl.hpp"
#include "anyhttp/session_impl.hpp"

#include <boost/asio/buffer.hpp>

#include <boost/http/request_parser.hpp>
#include <boost/http/response_parser.hpp>
#include <boost/http/serializer.hpp>

#include <utility>
#include <vector>

namespace anyhttp::h1
{

// =================================================================================================

/**
 * What is going on on the stream of a session. Shared with the operations themselves, as a reader
 * or writer may be left with a pending one when it is detached from its session.
 */
struct StreamOps
{
   size_t pending = 0;
   size_t writes = 0; ///< the writes among those
   Event idle; ///< set when the last one is over
};

/// One read or write on the stream of a session, while it is in progress.
class StreamOp
{
public:
   StreamOp(std::shared_ptr<StreamOps> ops, bool write) : ops_(std::move(ops)), write_(write)
   {
      ++ops_->pending;
      ops_->writes += write_;
   }
   StreamOp(const StreamOp&) = delete;
   StreamOp& operator=(const StreamOp&) = delete;
   ~StreamOp()
   {
      ops_->writes -= write_;
      if (--ops_->pending == 0)
         ops_->idle.set();
   }

private:
   std::shared_ptr<StreamOps> ops_;
   bool write_;
};

// =================================================================================================

/**
 * What the server and client sessions have in common: the stream, and what goes on and comes off
 * it. That is one message at a time in each direction, so a session has one parser (in the role's
 * own session) and one serializer, which the readers and writers use in turn: each of them
 * allocates all the memory it will ever need when it is made, and keeps it for every message.
 */
template <typename Stream>
class H1Session : public ::anyhttp::Session::Impl
{
protected:
   H1Session(std::string_view log_prefix, IoBackend backend, Executor executor, Stream&& stream);

public:
   ~H1Session() override;

   std::string_view log_prefix() const { return log_prefix_; }

   // ----------------------------------------------------------------------------------------------

   void destroy() noexcept override;

   Executor get_executor() const noexcept override { return executor_; }
   Protocol protocol() const noexcept override { return Protocol::h1; }

   // ----------------------------------------------------------------------------------------------

   //
   // Readers and writers refer back to their session, and may outlive it. So each of them
   // registers here for as long as it exists, to be detach()ed when the session goes away first.
   // With pipelining, a client session may have more than one of each at a time.
   //
   void attach(Reader::Impl& reader) { readers_.push_back(&reader); }
   void attach(Writer::Impl& writer) { writers_.push_back(&writer); }
   void release(Reader::Impl& reader) { std::erase(readers_, &reader); }
   void release(Writer::Impl& writer) { std::erase(writers_, &writer); }

   void detach_readers()
   {
      for (auto* reader : std::exchange(readers_, {}))
         reader->detach();
   }

   void detach_writers()
   {
      for (auto* writer : std::exchange(writers_, {}))
         writer->detach();
   }

   StreamOp read_op() { return {stream_ops_, false}; }
   StreamOp write_op() { return {stream_ops_, true}; }

   /// Called once by each reader when it is done with the stream: either because its message has
   /// been read completely (\p complete), or because it is going away before that.
   virtual void reader_finished(bool complete) {}

   // ----------------------------------------------------------------------------------------------

protected:
   /**
    * Ends the connection in order, with nothing on the stream any more: over TLS a "close_notify",
    * unless \p notify says that a write has been interrupted and left the stream in a state for
    * which that would be garbage, then a FIN. Returns once the peer has ended its side as well, or
    * has had its time, with \c stream_closed_ set.
    *
    * A cancelled shutdown() stops in the middle of it, with \c stream_closed_ not set, and goes on
    * from there when called again: each step looks at the cancellation before it starts, and is
    * not repeated once it is done.
    */
   Task<void> end_connection(bool notify = true);

public:
   std::string log_prefix_;
   IoBackend backend_;
   Executor executor_;
   Stream stream_;

   /// What the session started with, see do_session(), on its way into the parser.
   Buffer pending_;

   boost::http::serializer serializer_;

   bool closed_ = false;
   bool stream_closed_ = false; ///< set by end_connection(), with nothing left for destroy() to do
   bool torn_down_ = false; ///< set by end_connection() once the stream itself has ended
   bool fin_sent_ = false; ///< set by end_connection() once the FIN has gone out
   std::shared_ptr<StreamOps> stream_ops_ = std::make_shared<StreamOps>();

private:
   /// Non-owning pointers to the attached readers, see attach().
   std::vector<Reader::Impl*> readers_;

   /// Non-owning pointers to the attached writers, see attach().
   std::vector<Writer::Impl*> writers_;
};

// =================================================================================================

class ServerSessionBase
{
public:
   explicit ServerSessionBase(server::Server::Impl& parent) : server_(&parent) {}
   server::Server::Impl& server()
   {
      assert(server_);
      return *server_;
   }

private:
   server::Server::Impl* server_ = nullptr;
};

template <typename Stream>
class ServerSession : public ServerSessionBase, public H1Session<Stream>
{
   using super = H1Session<Stream>;

   // FIXME: maybe use CRTP or something similar to avoid this?
   using super::closed_;
   using super::detach_readers;
   using super::detach_writers;
   using super::log_prefix;
   using super::pending_;
   using super::serializer_;
   using super::stream_;

public:
   ServerSession(server::Server::Impl& parent, Executor executor, Stream&& stream);

   void destroy() noexcept override;
   void async_submit(SubmitHandler&& handler, std::string_view method, boost::urls::url url,
                     const Fields& headers) override;
   Task<void> do_session(Buffer&& data) override;

   /// The requests, one after the other.
   boost::http::request_parser parser_;

private:
   /// Takes over the stream after an upgrade to h2c, see do_session().
   std::shared_ptr<Session::Impl> upgraded_;
};

// -------------------------------------------------------------------------------------------------

class ClientSessionBase
{
public:
   explicit ClientSessionBase(client::Client::Impl& parent) : client_(&parent) {}
   client::Client::Impl& client()
   {
      assert(client_);
      return *client_;
   }

private:
   client::Client::Impl* client_ = nullptr;
};

template <typename Stream>
class RequestWriter;

/**
 * HTTP/1.1 client session.
 *
 * HTTP/1.1 is treated as a protocol with "max concurrent streams = 1", in the sense that there is
 * only a single connection to write requests to and read responses from, without any means to
 * interleave them. Pipelining is supported: requests can be written before the responses to the
 * earlier ones have been read. But everything that goes onto the connection, or comes off it, has
 * to be done one after the other, and completely. See docs/concurrent-requests.rst for the
 * reasoning behind this.
 *
 * A request is \e complete when all of it has been written to the connection, header and body:
 *
 * - A request that has no body is complete when async_submit() has succeeded. Whether a request
 *   has a body is a matter of its framing only (RFC 9112, section 6.3), not of its method: it has
 *   none without 'Transfer-Encoding' and with a 'Content-Length' of zero or none. As a request
 *   without 'Content-Length' is always sent chunked, that means "Content-Length: 0".
 * - Any other request is complete when async_write_eof() has succeeded -- even if all of a
 *   'Content-Length' has been written before.
 *
 * A response is \e complete when it has been read to its end.
 *
 * Operations that would have to wait for an earlier request or response don't. Waiting would
 * deadlock as soon as the earlier one is taken care of by the same code, after the operation that
 * waits for it. Instead, they fail immediately with \c boost::asio::error::would_block, so they can
 * be retried later:
 *
 * - async_submit(), while the previous request is not complete yet, and
 * - async_get_response(), while the responses to earlier requests have not been read completely.
 *
 * When a request can not be completed -- a write fails, or the request goes away without being
 * complete -- nothing can be sent after it any more: later calls to async_submit() fail with
 * \c boost::asio::error::connection_aborted. Likewise, when a response can not be read completely
 * -- a read fails, the response goes away before it has been read, or a request goes away without
 * asking for its response -- getting any later response fails.
 */
template <typename Stream>
class ClientSession : public ClientSessionBase, public H1Session<Stream>
{
   using super = H1Session<Stream>;

   // FIXME: maybe use CRTP or something similar to avoid this?
   using super::detach_readers;
   using super::detach_writers;
   using super::log_prefix;
   using super::pending_;
   using super::stream_;
   using super::stream_ops_;

public:
   ClientSession(client::Client::Impl& parent, Executor executor, Stream&& stream);

   void async_submit(SubmitHandler&& handler, std::string_view method, boost::urls::url url,
                     const Fields& headers) override;
   IoTask<client::Request> submit(std::string method, boost::urls::url url,
                                  Fields headers) override;
   Task<void> do_session(Buffer&& data) override;
   IoTask<> shutdown() override;

   // ----------------------------------------------------------------------------------------------

   /// Called by the request that is being sent when it is complete.
   void request_complete(RequestWriter<Stream>& request);

   /// Called by the request that is being sent when it can't be completed any more.
   void request_failed(RequestWriter<Stream>& request);

   /// Called by every request that goes away while the session is still there.
   void request_released(RequestWriter<Stream>& request);

   void reader_finished(bool complete) override;

   // ----------------------------------------------------------------------------------------------

   /// The request that is not complete yet, if any. There can be only one.
   RequestWriter<Stream>* sending_ = nullptr;

   size_t requests_sent_ = 0; ///< number of requests submitted
   size_t responses_read_ = 0; ///< number of responses that have been read completely
   bool send_failed_ = false; ///< set when a request could not be completed
   bool receive_failed_ = false; ///< set when a response could not be read completely
   bool shutting_down_ = false; ///< set by shutdown()
   bool shutdown_running_ = false; ///< while a shutdown() is in progress
   bool intact_ = true; ///< whether the first shutdown() found the connection fit to end in order

   /// The responses, one after the other.
   boost::http::response_parser parser_;

   /// Whether the parser has been started on the response that is read next. A read of a header
   /// that was cancelled before anything arrived leaves it started, see get_response().
   bool parser_started_ = false;
};

// =================================================================================================

} // namespace anyhttp::h1