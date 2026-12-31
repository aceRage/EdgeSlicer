// Port of OrcaSlicer #18691: an Elegoo CC1 upload refused with SDCP error -4 should tell the
// user to make sure the printer is idle, and keep the printer's raw reply below that text.
//
// Edge has no tests/slic3rutils/test_printhost.cpp. These cases live here and drive ElegooLink
// against a loopback HTTP server of the test's own.
//
// The public ElegooLink::upload() is not used: on Windows it asks the application config when the
// host carries a port, and a test has none. upload_inner_with_host is the path Linux and macOS
// take. On Windows that path reads the application config too, once the Elegoo probe has reported
// the address it connected to, so there the test takes upload_inner_with_resolved_ip with the
// loopback address, which reads no config.

#include <catch2/catch.hpp>

#include "slic3r/Utils/ElegooLink.hpp"
#include "slic3r/Utils/PrintHost.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;

namespace {

namespace beast = boost::beast;
namespace http  = beast::http;
namespace net   = boost::asio;
using tcp       = net::ip::tcp;

// Answers the OctoPrint / Elegoo probes so ElegooLink takes the SDCP upload path, then refuses
// POST /uploadFile/upload with HTTP 500 and the given body.
class ElegooUploadRefuseServer
{
public:
    explicit ElegooUploadRefuseServer(std::string upload_reply) : m_upload_reply(std::move(upload_reply))
    {
        m_thread = std::thread([this] {
            for (;;) {
                tcp::socket       socket{m_ioc};
                beast::error_code ec;
                m_acceptor.accept(socket, ec);
                if (ec || m_stopping)
                    return;
                beast::flat_buffer                      buffer;
                http::request_parser<http::string_body> parser;
                parser.body_limit(boost::none);
                http::read(socket, buffer, parser, ec);
                if (ec)
                    continue;
                const auto& request   = parser.get();
                const bool  is_upload = request.target() == "/uploadFile/upload";
                http::response<http::string_body> reply{is_upload ? http::status::internal_server_error : http::status::ok,
                                                        request.version()};
                reply.body() = is_upload ? m_upload_reply : "ELEGOO";
                reply.keep_alive(false);
                reply.prepare_payload();
                http::write(socket, reply, ec);
                socket.shutdown(tcp::socket::shutdown_both, ec);
            }
        });
    }
    ~ElegooUploadRefuseServer()
    {
        m_stopping = true;
        net::io_context   wake_ioc;
        tcp::socket       wake{wake_ioc};
        beast::error_code ec;
        wake.connect(m_acceptor.local_endpoint(), ec);
        if (m_thread.joinable())
            m_thread.join();
    }
    unsigned short port() const { return m_acceptor.local_endpoint().port(); }

private:
    std::string       m_upload_reply;
    net::io_context   m_ioc;
    tcp::acceptor     m_acceptor{m_ioc, {net::ip::make_address("127.0.0.1"), 0}};
    std::atomic<bool> m_stopping{false};
    std::thread       m_thread;
};

struct ElegooUploadPath : ElegooLink
{
    using ElegooLink::ElegooLink;
    bool via_host(PrintHostUpload upload_data, ProgressFn progress_fn, ErrorFn error_fn, InfoFn info_fn) const
    {
#ifdef WIN32
        return upload_inner_with_resolved_ip(std::move(upload_data), progress_fn, error_fn, info_fn,
                                             boost::asio::ip::make_address("127.0.0.1"));
#else
        return upload_inner_with_host(std::move(upload_data), progress_fn, error_fn, info_fn);
#endif
    }
};

boost::filesystem::path write_upload_file()
{
    const boost::filesystem::path file =
        boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("elegoo-upload-%%%%-%%%%.gcode");
    boost::nowide::ofstream out(file.string(), std::ios::binary | std::ios::trunc);
    out << "; test upload\n";
    return file;
}

// Uploads to a loopback Elegoo printer that answers the upload with HTTP 500 and the given body,
// and returns the errors shown.
std::vector<std::string> elegoo_upload_errors(const std::string& upload_reply)
{
    ElegooUploadRefuseServer server(upload_reply);

    DynamicPrintConfig config;
    config.set_key_value("print_host", new ConfigOptionString("http://127.0.0.1:" + std::to_string(server.port())));
    config.set_key_value("printhost_apikey", new ConfigOptionString(""));
    config.set_key_value("printhost_cafile", new ConfigOptionString(""));
    config.set_key_value("printhost_ssl_ignore_revoke", new ConfigOptionBool(false));
    config.set_key_value("printer_model", new ConfigOptionString("Elegoo Centauri Carbon"));

    const boost::filesystem::path file = write_upload_file();
    PrintHostUpload               data;
    data.source_path = file;
    data.upload_path = "job.gcode";

    std::vector<std::string> errors;
    ElegooUploadPath(&config).via_host(std::move(data), [](Http::Progress, bool&) {},
                                       [&](wxString error) { errors.push_back(error.ToStdString()); }, [](wxString, wxString) {});
    boost::filesystem::remove(file);
    return errors;
}

} // namespace

TEST_CASE("An Elegoo upload refused with an unknown error asks for an idle printer", "[PrintHost][ElegooLink][Regression]")
{
    const std::string body =
        R"({"code": "111111","messages": [{"field": "common_field","message": -4},{"field": "","message": "unknow error"}],"data": null,"success": false})";
    const std::vector<std::string> errors = elegoo_upload_errors(body);
    REQUIRE(errors.size() == 1);
    CHECK_THAT(errors.front(), Catch::Matchers::Contains("Make sure that the printer is idle"));
    CHECK_THAT(errors.front(), Catch::Matchers::EndsWith("\nHTTP 500: " + body));
}

TEST_CASE("Other Elegoo upload errors are shown as the printer sent them", "[PrintHost][ElegooLink]")
{
    const std::string body = GENERATE(as<std::string>{},
                                      R"({"code":"111111","messages":[{"field":"common_field","message":-3}],"data":null,"success":false})",
                                      R"({"code":"111111","messages":[{"field":"filename","message":"-4"}],"data":null,"success":false})",
                                      "<html>Internal Server Error</html>");
    CAPTURE(body);
    CHECK(elegoo_upload_errors(body) == std::vector<std::string>{"HTTP 500: " + body});
}
