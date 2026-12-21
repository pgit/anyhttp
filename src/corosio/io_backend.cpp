//
// The backend for corosio, see anyhttp/corosio/io_backend.hpp.
//
#include "anyhttp/corosio/io_backend.hpp"

#include "anyhttp/common.hpp"
#include "anyhttp/formatter.hpp" // IWYU pragma: keep
#include "anyhttp/logging.hpp"

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/resolver.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/wait_type.hpp>

#include <stdexcept>
#include <system_error>
#include <tuple>

namespace anyhttp::inline corosio
{

// =================================================================================================

static boost::corosio::family family_of(const boost::corosio::endpoint& endpoint)
{
   return endpoint.address().is_v4() ? boost::corosio::family::v4 : boost::corosio::family::v6;
}

// -------------------------------------------------------------------------------------------------

IoTask<> corosio_transport::connect(TcpEndpoint remote, std::optional<TcpEndpoint> local)
{
   socket_.close();
   if (auto ec = socket_.open(family_of(remote)))
      co_return std::tuple{ec};
   if (local)
   {
      if (local->port() != 0)
         if (auto ec = socket_.set_option(boost::corosio::socket_option::reuse_address(true)))
            co_return std::tuple{ec};
      if (auto ec = socket_.bind(*local))
         co_return std::tuple{ec};
   }
   co_return co_await socket_.connect(remote);
}

IoTask<> corosio_transport::wait_readable()
{
   co_return co_await socket_.wait(boost::corosio::wait_type::read);
}

// -------------------------------------------------------------------------------------------------

void corosio_acceptor::listen(const TcpEndpoint& endpoint, listen_options options)
{
   const auto family = family_of(endpoint);
   if (auto ec = acceptor_.open(family))
      throw std::system_error(ec, "open");
   if (auto ec = acceptor_.set_option(boost::corosio::socket_option::reuse_address(true)))
      throw std::system_error(ec, "reuse_address");
   if (options.reuse_port)
   {
      if (auto ec = acceptor_.set_option(boost::corosio::socket_option::reuse_port(true)))
         throw std::system_error(ec, "reuse_port");
   }

   // Accept IPv4 clients on an IPv6 listener, too, or not, whatever the system's default is
   // (net.ipv6.bindv6only). This has to go after open() -- there is no socket to set it on before
   // that -- and before bind(), which is when it takes effect.
   if (family == boost::corosio::family::v6)
   {
      if (auto ec =
             acceptor_.set_option(boost::corosio::socket_option::v6_only(!options.dual_stack)))
         logw("[{}] error {} dual-stack on {}: {}", log_prefix(Role::server),
              options.dual_stack ? "enabling" : "disabling", endpoint, ec.message());
   }

   if (auto ec = acceptor_.bind(endpoint))
      throw std::system_error(ec, "bind");
   if (auto ec = acceptor_.listen())
      throw std::system_error(ec, "listen");
}

IoTask<any_transport> corosio_acceptor::accept()
{
   boost::corosio::tcp_socket socket(*context_);
   auto [ec] = co_await acceptor_.accept(socket);
   if (ec)
      co_return std::tuple{ec, any_transport{}};
   co_return std::tuple{ec, any_transport(corosio_transport(std::move(socket)))};
}

// -------------------------------------------------------------------------------------------------

// corosio opens every socket non-blocking.
error_code corosio_datagram_socket::open(const UdpEndpoint& endpoint)
{
   return socket_.open(family_of(endpoint));
}

IoTask<> corosio_datagram_socket::wait_readable()
{
   co_return co_await socket_.wait(boost::corosio::wait_type::read);
}

// -------------------------------------------------------------------------------------------------

IoTask<std::vector<TcpEndpoint>> corosio_io_backend::resolve(Executor executor, std::string host,
                                                             std::string port)
{
   boost::corosio::resolver resolver(executor.context());
   auto [ec, results] =
      co_await resolver.resolve(host, port, boost::corosio::resolve_flags::numeric_service);

   std::vector<TcpEndpoint> endpoints;
   for (auto&& entry : results)
      endpoints.push_back(entry);
   co_return std::tuple{ec, std::move(endpoints)};
}

IoTask<> corosio_io_backend::delay(const Executor&, std::chrono::steady_clock::time_point deadline)
{
   co_return co_await boost::corosio::delay(deadline);
}

// -------------------------------------------------------------------------------------------------

bound_io_backend make_corosio_backend(Executor executor)
{
   return bound_io_backend(corosio_io_backend{}, std::move(executor));
}

bound_io_backend backend_of(Executor executor)
{
   auto& context = executor.context();
   if (const auto* provider = context.find_service<io_backend_provider>())
      return provider->bind(std::move(executor));
   if (context.target<boost::corosio::io_context>())
      return make_corosio_backend(std::move(executor));
   throw std::invalid_argument("anyhttp: no io_backend for the context of this executor");
}

// =================================================================================================

} // namespace anyhttp::inline corosio
