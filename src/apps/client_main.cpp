//
// Sends one request, and writes the body of the response to its standard output. With --quic, sends
// its standard input over a plain QUIC stream instead, and writes what comes back. See --help for
// the options.
//
#include "anyhttp/client.hpp"
#include "anyhttp/quic.hpp"
#include "anyhttp/session.hpp"

#include <boost/corosio/io_context.hpp>
#include <boost/program_options.hpp>
#include <boost/url/parse.hpp>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <print>
#include <string>
#include <string_view>
#include <vector>

using namespace anyhttp;
namespace po = boost::program_options;

using IoContext = boost::corosio::io_context;

namespace
{

struct Config
{
   size_t verbose = 0;
   client::Config client;

   // HTTP
   std::string method;
   Fields fields;
   std::string body;
   bool include = false; // the response's status and header fields go to the output, too
   bool fail = false; // for a status of 400 and up

   std::string quic; // the ALPN of plain QUIC streams, or empty for HTTP
   std::string output; // the file to write to, or empty for stdout
};

/// Where a response goes: a file, or stdout.
using Output = std::unique_ptr<FILE, void (*)(FILE*)>;

} // namespace

// -------------------------------------------------------------------------------------------------

/// Writes \p body and its end. A failure is not the end: the server may have answered without
/// reading all of it, and if the connection is gone, waiting for the response says so as well.
static Task<void> send(Writer& writer, std::string_view body)
{
   if (auto [ec, written] = co_await writer.write_eof(make_buffer(body)); ec)
      logw("send: {}", ec.message());
}

/// Copies \p reader to \p output until its end, or throws.
static Task<void> receive(Reader& reader, FILE* output)
{
   std::array<char, 16 * 1024> buffer;
   for (;;)
   {
      auto [ec, n] = co_await reader.read_some(make_buffer(buffer));
      if (std::fwrite(buffer.data(), 1, n, output) != n)
         throw_error(make_error_code(errc::io_error));
      if (ec == errors::eof)
         break;
      if (ec)
         throw_error(ec);
   }
   if (std::fflush(output) != 0)
      throw_error(make_error_code(errc::io_error));
}

// -------------------------------------------------------------------------------------------------

/// The status line and the header fields, in the format of HTTP/1.1 whatever the protocol.
static void print_header(FILE* output, Protocol protocol, const client::Response& response)
{
   const std::string_view version = protocol == Protocol::h1   ? "1.1"
                                    : protocol == Protocol::h2 ? "2"
                                                               : "3";
   const auto status = response.status_code();
   std::print(output, "HTTP/{} {} {}\r\n", version, status, reason_phrase(status));
   for (const auto& field : response.fields())
      std::print(output, "{}: {}\r\n", std::string_view(field.name), std::string_view(field.value));
   std::print(output, "\r\n");
}

static Task<int> get_response(client::Request& request, Protocol protocol, const Config& config,
                              FILE* output)
{
   auto [ec, response] = co_await request.get_response();
   if (ec)
      throw_error(ec);

   logi("status {}", response.status_code());
   if (config.include)
      print_header(output, protocol, response);
   co_await receive(response, output);
   co_return response.status_code();
}

static Task<void> do_http(Executor executor, const Config& config, FILE* output, int& result)
{
   client::Client client(executor, config.client);
   auto [ec, session] = co_await client.connect();
   if (ec)
   {
      std::println(stderr, "connect: {}", ec.message());
      co_return;
   }

   auto [submit_ec, request] =
      co_await session.submit(config.method, config.client.url, config.fields);
   if (submit_ec)
   {
      std::println(stderr, "request: {}", submit_ec.message());
      co_return;
   }

   const int status = co_await when_both(send(request, config.body),
                                         get_response(request, session.protocol(), config, output));

   if (auto [shutdown_ec] = co_await session.shutdown(); shutdown_ec)
      logw("shutdown: {}", shutdown_ec.message());

   if (config.fail && status >= 400)
      std::println(stderr, "status {} {}", status, reason_phrase(status));
   else
      result = 0;
}

/// Sends the body and the FIN on a stream of its own, and writes what comes back to \p output,
/// until the server ends the stream as well.
static Task<void> do_quic(Executor executor, const Config& config, FILE* output, int& result)
{
   auto [ec, connection] =
      co_await quic::connect(executor, config.client.url.host_address(), config.client.url.port(),
                             {.alpn = config.quic,
                              .tls_ca_file = config.client.tls_ca_file,
                              .tls_keylog_file = config.client.tls_keylog_file,
                              .tls_verify = config.client.tls_verify});
   if (ec)
   {
      std::println(stderr, "connect: {}", ec.message());
      co_return;
   }

   auto [open_ec, stream] = co_await connection.open_stream();
   if (open_ec)
   {
      std::println(stderr, "open stream: {}", open_ec.message());
      co_return;
   }

   // Both at once: a server that echoes stops reading when nobody reads what it sends.
   co_await when_both(send(stream, config.body), receive(stream, output));
   result = 0;
}

// =================================================================================================

static std::string read_all(std::istream& stream)
{
   return {std::istreambuf_iterator<char>(stream), {}};
}

/// The body that --data asks for: what it says, or with an '@', the file of that name.
static std::string read_data(const std::string& data)
{
   if (!data.starts_with('@'))
      return data;
   if (data == "@-")
      return read_all(std::cin);

   std::ifstream file(data.substr(1), std::ios::binary);
   std::string body = read_all(file);
   if (!file.is_open() || file.bad())
      throw po::error(std::format("--data: cannot read '{}'", data.substr(1)));
   return body;
}

static void add_field(Fields& fields, std::string_view header)
{
   const auto colon = header.find(':');
   if (colon == 0 || colon == header.npos)
      throw po::error(std::format("--header: '{}' is not a 'NAME: VALUE'", header));
   auto value = header.substr(colon + 1);
   value.remove_prefix(std::min(value.find_first_not_of(" \t"), value.size()));

   boost::system::error_code ec;
   fields.append(header.substr(0, colon), value, ec);
   if (ec)
      throw po::error(std::format("--header: '{}': {}", header, ec.message()));
}

static std::expected<Config, int> parse_config(int argc, char* argv[])
{
   Config config;
   std::string url, version, data;
   std::vector<std::string> headers;
   bool insecure = false;

   po::options_description general("General options");
   auto opts = general.add_options();
   opts("help,h", "produce help message");
   opts("verbose,v", po::value<std::vector<std::string>>()->zero_tokens()->composing(),
        "enable verbose logging, to standard error (repeat for trace level)");
   opts("url", po::value(&url)->required(),
        "what to request, or with --quic, the HOST:PORT to connect to");
   opts("output,o", po::value(&config.output)->value_name("FILE"),
        "write what is received to this file instead of standard output");
   opts("cafile", po::value(&config.client.tls_ca_file)->value_name("FILE"),
        "PEM file with the CA certificates to verify the server with (default: the system's)");
   opts("insecure,k", po::bool_switch(&insecure), "take any certificate the server has");
   // Where curl and the browsers log their TLS secrets to, for Wireshark.
   if (const char* keylog = std::getenv("SSLKEYLOGFILE"))
      config.client.tls_keylog_file = keylog;
   opts("keylog", po::value(&config.client.tls_keylog_file)->value_name("FILE"),
        "file to append the TLS secrets of every handshake to, for Wireshark (default: "
        "$SSLKEYLOGFILE)");
   opts("quic", po::value(&config.quic)->value_name("ALPN"),
        "speak no HTTP, but send standard input over a plain QUIC stream of this protocol, such as "
        "'echo'");

   po::options_description http("HTTP options");
   opts = http.add_options();
   opts("http", po::value(&version)->value_name("VERSION"),
        "the version to speak: '1.1', '2' or '3' (default: 2). With https, '2' offers 1.1 as well "
        "and takes what the server picks; with http, the server has to know that it is HTTP/2");
   opts("method,X", po::value(&config.method),
        "the request method (default: GET, or POST with --data)");
   opts("header,H", po::value(&headers)->value_name("NAME: VALUE")->composing(),
        "a request header field (repeat for more)");
   opts("data,d", po::value(&data)->value_name("DATA"),
        "the request body, or with '@FILE', what is in that file ('@-' is standard input)");
   opts("include,i", po::bool_switch(&config.include),
        "write the status and the header fields of the response as well");
   opts("fail,f", po::bool_switch(&config.fail), "exit with 1 for a status of 400 and up");

   po::options_description desc;
   desc.add(general).add(http);
   po::positional_options_description positional;
   positional.add("url", 1).add("method", 1).add("cafile", 1);

   try
   {
      auto parsed = po::command_line_parser(argc, argv).options(desc).positional(positional).run();
      po::variables_map vm;
      po::store(parsed, vm);
      if (vm.count("help"))
      {
         std::cout << "Usage: " << argv[0] << " [options] URL [METHOD [CAFILE]]\n"
                   << "       " << argv[0] << " [options] --quic ALPN HOST:PORT\n"
                   << desc;
         return std::unexpected(0);
      }
      po::notify(vm);
      config.client.tls_verify = !insecure;

      // 'verbose' takes no argument, so its parsed value is always empty -- count occurrences
      config.verbose = std::ranges::count_if(
         parsed.options, [](const po::option& option) { return option.string_key == "verbose"; });

      if (vm.count("quic"))
      {
         for (const auto& option : http.options())
            if (const auto& name = option->long_name(); vm.count(name) && !vm[name].defaulted())
               throw po::error(std::format("--quic: there is no --{} without HTTP", name));

         auto authority = boost::urls::parse_authority(url);
         if (config.quic.empty() || config.quic.size() > 255)
            throw po::error("--quic: the ALPN has to be of 1 to 255 bytes");
         if (!authority || authority->host_address().empty() || authority->port_number() == 0)
            throw po::error(std::format("--quic: '{}' is not a HOST:PORT", url));
         config.client.url.set_encoded_authority(authority->buffer());
         config.body = read_all(std::cin); // before connecting, which would idle meanwhile
         return config;
      }

      auto parsed_url = boost::urls::parse_uri(url);
      if (!parsed_url || (parsed_url->scheme() != "http" && parsed_url->scheme() != "https") ||
          parsed_url->host().empty())
         throw po::error(std::format("'{}' is not an http:// or https:// URL", url));
      config.client.url = *parsed_url;
      if (config.client.url.encoded_path().empty())
         config.client.url.set_encoded_path("/");

      if (version == "1.1")
         config.client.protocol = Protocol::h1;
      else if (version == "2" || version.empty())
         config.client.protocol = Protocol::h2;
      else if (version == "3")
         config.client.protocol = Protocol::h3;
      else
         throw po::error(std::format("--http: '{}' is none of '1.1', '2' and '3'", version));

      if (config.method.empty())
         config.method = vm.count("data") ? "POST" : "GET";
      for (const auto& header : headers)
         add_field(config.fields, header);
      config.body = read_data(data);

      // unless the header says how the body is framed, for testing
      using boost::http::field;
      if (!config.fields.count(field::content_length) &&
          !config.fields.count(field::transfer_encoding))
         config.fields.set(field::content_length, std::to_string(config.body.size()));
   }
   catch (const po::error& error)
   {
      std::println(stderr, "{}", error.what());
      return std::unexpected(2);
   }
   return config;
}

int main(int argc, char* argv[])
{
   const auto config = parse_config(argc, argv);
   if (!config)
      return config.error();

   // stdout is for what is received, and what goes wrong gets a message of its own
   spdlog::set_default_logger(spdlog::stderr_color_mt("client"));
   spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");
   spdlog::set_level(config->verbose >= 2 ? spdlog::level::trace
                     : config->verbose    ? spdlog::level::debug
                                          : spdlog::level::err);

   Output output(stdout, [](FILE*) {});
   if (!config->output.empty())
   {
      output = Output(std::fopen(config->output.c_str(), "wb"), [](FILE* f) { std::fclose(f); });
      if (!output)
      {
         std::println(stderr, "cannot write '{}': {}", config->output, last_error().message());
         return 1;
      }
   }

   IoContext context;
   const auto executor = context.get_executor();
   int result = 1;
   launch(executor,
          config->quic.empty() ? do_http(executor, *config, output.get(), result)
                               : do_quic(executor, *config, output.get(), result),
          [&result](const std::exception_ptr& ex) {
             if (!ex)
                return;
             result = 1;
             std::println(stderr, "{}", what(ex));
          });
   context.run();
   return result;
}
