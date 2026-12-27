#pragma once

//
// "echo": plain QUIC streams, each of which gets back what it sends, as it comes in. The end of a
// stream is echoed as well, FIN for FIN, and one that is cut short is reset.
//

#include "anyhttp/quic.hpp"
#include "anyhttp/server.hpp"

#include <array>
#include <cstdint>
#include <exception>
#include <tuple>
#include <utility>

namespace quic_echo
{

using namespace anyhttp;

/// Echoes \p stream until its end. Leaving early drops the stream, which resets it.
inline Task<void> serve_stream(quic::Stream stream)
{
   std::array<uint8_t, 16 * 1024> buffer;
   for (;;)
   {
      auto [ec, n] = co_await stream.read_some(make_buffer(buffer));
      if (ec == errors::eof)
         break;
      if (ec)
         co_return;

      if (auto [write_ec, written] = co_await stream.write(make_buffer(buffer, n)); write_ec)
         co_return;
   }
   std::ignore = co_await stream.write_eof();
}

/// Serves "echo" on the server's UDP port, next to HTTP/3.
inline void serve(server::Server& server)
{
   server.on_quic({.alpn = "echo"}, [](quic::Connection connection) -> Task<void> {
      for (;;)
      {
         auto [ec, stream] = co_await connection.accept_stream();
         if (ec)
            co_return; // the connection is over
         launch(connection.get_executor(), serve_stream(std::move(stream)),
                [prefix = connection.log_prefix()](const std::exception_ptr& ex) {
                   if (ex)
                      logw("[{}] echo: {}", prefix, what(ex));
                });
      }
   });
}

} // namespace quic_echo
