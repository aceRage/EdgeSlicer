#include "ElegooLink.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include <algorithm>
#include <sstream>
#include <exception>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>
#include <cctype>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <curl/curl.h>

#include <wx/progdlg.h>

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/format.hpp"
#include "Http.hpp"
#include "libslic3r/AppConfig.hpp"
#include "Bonjour.hpp"
#include "ElegooStartPrint.hpp"
#include "ElegooCanvas.hpp"
#include "ElegooCc2.hpp"
#include "ElegooSdcpMonitor.hpp"
#include "slic3r/GUI/BonjourDialog.hpp"

namespace fs = boost::filesystem;
namespace pt = boost::property_tree;
#define MAX_UPLOAD_PACKAGE_LENGTH 1048576 //(1024*1024)

namespace Slic3r {

    enum ElegooLinkCommand {
        //get status
        ELEGOO_GET_STATUS = 0,
        //get properties
        ELEGOO_GET_PROPERTIES = 1,
        //start print
        ELEGOO_START_PRINT = 128,
    };

    typedef enum
    {
        SDCP_PRINT_CTRL_ACK_OK = 0,  // OK
        SDCP_PRINT_CTRL_ACK_BUSY = 1 , // 设备忙 device is busy
        SDCP_PRINT_CTRL_ACK_NOT_FOUND = 2,  // 未找到目标文件 file not found
        SDCP_PRINT_CTRL_ACK_MD5_FAILED = 3,  // MD5校验失败 MD5 check failed
        SDCP_PRINT_CTRL_ACK_FILEIO_FAILED = 4,  // 文件读取失败  file I/O error
        SDCP_PRINT_CTRL_ACK_INVLAID_RESOLUTION = 5, // 文件分辨率不匹配 file resolution is invalid
        SDCP_PRINT_CTRL_ACK_UNKNOW_FORMAT = 6,  // 无法识别的文件格式 file format is invalid
        SDCP_PRINT_CTRL_ACK_UNKNOW_MODEL = 7, // 文件机型不匹配 file model is invalid
    } ElegooLinkStartPrintAck;


    namespace {

        std::string get_host_from_url(const std::string& url_in)
        {
            std::string url = url_in;
            // add http:// if there is no scheme
            size_t double_slash = url.find("//");
            if (double_slash == std::string::npos)
                url = "http://" + url;
            std::string out = url;
            CURLU* hurl = curl_url();
            if (hurl) {
                // Parse the input URL.
                CURLUcode rc = curl_url_set(hurl, CURLUPART_URL, url.c_str(), 0);
                if (rc == CURLUE_OK) {
                    // Replace the address.
                    char* host;
                    rc = curl_url_get(hurl, CURLUPART_HOST, &host, 0);
                    if (rc == CURLUE_OK) {
                        char* port;
                        rc = curl_url_get(hurl, CURLUPART_PORT, &port, 0);
                        if (rc == CURLUE_OK && port != nullptr) {
                            out = std::string(host) + ":" + port;
                            curl_free(port);
                        } else {
                            out = host;
                            curl_free(host);
                        }
                    }
                    else
                        BOOST_LOG_TRIVIAL(error) << "ElegooLink get_host_from_url: failed to get host form URL " << Http::url_without_userinfo(url);
                }
                else
                    BOOST_LOG_TRIVIAL(error) << "ElegooLink get_host_from_url: failed to parse URL " << Http::url_without_userinfo(url);
                curl_url_cleanup(hurl);
            }
            else
                BOOST_LOG_TRIVIAL(error) << "ElegooLink get_host_from_url: failed to allocate curl_url";
            return out;
        }
    
        std::string get_host_from_url_no_port(const std::string& url_in)
        {
            std::string url = url_in;
            // add http:// if there is no scheme
            size_t double_slash = url.find("//");
            if (double_slash == std::string::npos)
                url = "http://" + url;
            std::string out = url;
            CURLU* hurl = curl_url();
            if (hurl) {
                // Parse the input URL.
                CURLUcode rc = curl_url_set(hurl, CURLUPART_URL, url.c_str(), 0);
                if (rc == CURLUE_OK) {
                    // Replace the address.
                    char* host;
                    rc = curl_url_get(hurl, CURLUPART_HOST, &host, 0);
                    if (rc == CURLUE_OK) {
                        out = host;
                        curl_free(host);
                    }
                    else
                        BOOST_LOG_TRIVIAL(error) << "ElegooLink get_host_from_url: failed to get host form URL " << Http::url_without_userinfo(url);
                }
                else
                    BOOST_LOG_TRIVIAL(error) << "ElegooLink get_host_from_url: failed to parse URL " << Http::url_without_userinfo(url);
                curl_url_cleanup(hurl);
            }
            else
                BOOST_LOG_TRIVIAL(error) << "ElegooLink get_host_from_url: failed to allocate curl_url";
            return out;
        }

        #ifdef WIN32
            // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
        std::string substitute_host(const std::string& orig_addr, std::string sub_addr)
        {
            // put ipv6 into [] brackets 
            if (sub_addr.find(':') != std::string::npos && sub_addr.at(0) != '[')
                sub_addr = "[" + sub_addr + "]";

        #if 0
            //URI = scheme ":"["//"[userinfo "@"] host [":" port]] path["?" query]["#" fragment]
            std::string final_addr = orig_addr;
            //  http
            size_t double_dash = orig_addr.find("//");
            size_t host_start = (double_dash == std::string::npos ? 0 : double_dash + 2);
            // userinfo
            size_t at = orig_addr.find("@");
            host_start = (at != std::string::npos && at > host_start ? at + 1 : host_start);
            // end of host, could be port(:), subpath(/) (could be query(?) or fragment(#)?)
            // or it will be ']' if address is ipv6 )
            size_t potencial_host_end = orig_addr.find_first_of(":/", host_start); 
            // if there are more ':' it must be ipv6
            if (potencial_host_end != std::string::npos && orig_addr[potencial_host_end] == ':' && orig_addr.rfind(':') != potencial_host_end) {
                size_t ipv6_end = orig_addr.find(']', host_start);
                // DK: Uncomment and replace orig_addr.length() if we want to allow subpath after ipv6 without [] parentheses.
                potencial_host_end = (ipv6_end != std::string::npos ? ipv6_end + 1 : orig_addr.length()); //orig_addr.find('/', host_start));
            }
            size_t host_end = (potencial_host_end != std::string::npos ? potencial_host_end : orig_addr.length());
            // now host_start and host_end should mark where to put resolved addr
            // check host_start. if its nonsense, lets just use original addr (or  resolved addr?)
            if (host_start >= orig_addr.length()) {
                return final_addr;
            }
            final_addr.replace(host_start, host_end - host_start, sub_addr);
            return final_addr;
        #else
            // Using the new CURL API for handling URL. https://everything.curl.dev/libcurl/url
            // If anything fails, return the input unchanged.
            std::string out = orig_addr;
            CURLU *hurl = curl_url();
            if (hurl) {
                // Parse the input URL.
                CURLUcode rc = curl_url_set(hurl, CURLUPART_URL, orig_addr.c_str(), 0);
                if (rc == CURLUE_OK) {
                    // Replace the address.
                    rc = curl_url_set(hurl, CURLUPART_HOST, sub_addr.c_str(), 0);
                    if (rc == CURLUE_OK) {
                        // Extract a string fromt the CURL URL handle.
                        char *url;
                        rc = curl_url_get(hurl, CURLUPART_URL, &url, 0);
                        if (rc == CURLUE_OK) {
                            out = url;
                            curl_free(url);
                        } else
                            BOOST_LOG_TRIVIAL(error) << "ElegooLink substitute_host: failed to extract the URL after substitution";
                    } else
                        BOOST_LOG_TRIVIAL(error) << "ElegooLink substitute_host: failed to substitute host " << sub_addr << " in URL " << Http::url_without_userinfo(orig_addr);
                } else
                    BOOST_LOG_TRIVIAL(error) << "ElegooLink substitute_host: failed to parse URL " << Http::url_without_userinfo(orig_addr);
                curl_url_cleanup(hurl);
            } else
                BOOST_LOG_TRIVIAL(error) << "ElegooLink substitute_host: failed to allocate curl_url";
            return out;
        #endif
        }
        #endif // WIN32
        std::string escape_string(const std::string& unescaped)
        {
            std::string ret_val;
            CURL* curl = curl_easy_init();
            if (curl) {
                char* decoded = curl_easy_escape(curl, unescaped.c_str(), unescaped.size());
                if (decoded) {
                    ret_val = std::string(decoded);
                    curl_free(decoded);
                }
                curl_easy_cleanup(curl);
            }
            return ret_val;
        }
        std::string escape_path_by_element(const boost::filesystem::path& path)
        {
            std::string ret_val = escape_string(path.filename().string());
            boost::filesystem::path parent(path.parent_path());
            while (!parent.empty() && parent.string() != "/") // "/" check is for case "/file.gcode" was inserted. Then boost takes "/" as parent_path.
            {
                ret_val = escape_string(parent.filename().string()) + "/" + ret_val;
                parent = parent.parent_path();
            }
            return ret_val;
        }

        // A Centauri Carbon 2 / Centauri 2 speaks ElegooCc2.hpp's protocol. The preset's printer_model
        // decides; a physical printer's own config has none, so its preset names do there.
        bool config_is_cc2(const DynamicPrintConfig* config)
        {
            if (config == nullptr)
                return false;
            if (const auto* model = config->option<ConfigOptionString>("printer_model"); model != nullptr && !model->value.empty())
                return ElegooCc2::is_cc2_model(model->value);
            auto named_cc2 = [](const std::string& name) {
                const std::string n = boost::algorithm::to_lower_copy(name);
                return n.find("centauri carbon 2") != std::string::npos || n.find("centauri 2") != std::string::npos;
            };
            if (const auto* p = config->option<ConfigOptionString>("preset_name"); p != nullptr && named_cc2(p->value))
                return true;
            if (const auto* ps = config->option<ConfigOptionStrings>("preset_names"))
                for (const std::string& n : ps->values)
                    if (named_cc2(n))
                        return true;
            return false;
        }

    // Plain-English text for a failed Centauri Carbon 2 connection test.
    wxString cc2_failure_message(ElegooCc2::ConnectFailure failure, const wxString& address)
    {
        switch (failure) {
        case ElegooCc2::ConnectFailure::Unreachable:
            return GUI::format_wxstr(_L("The Centauri Carbon 2 did not answer at %1%. Check that it is on, on the same network as this PC, and that LAN Only mode is on in its settings. If it is printing, try again when it is idle, or restart the printer."), address);
        case ElegooCc2::ConnectFailure::HostNotFound:
            return GUI::format_wxstr(_L("Could not find %1% on the network. Check the printer's IP address."), address);
        case ElegooCc2::ConnectFailure::WrongCode:
            return _L("The Centauri Carbon 2 refused the access code. Check the code on the printer's screen.");
        default:
            return _L("The Centauri Carbon 2 answered, but not as expected. Its firmware may be newer than this version of EdgeSlicer supports.");
        }
    }

        // SDCP error -4 only means "unknown error", but a printer that is not idle can reply with it to an upload.
        bool is_unknown_sdcp_upload_error(const std::string& body)
        {
            try {
                pt::ptree          root;
                std::istringstream is(body);
                pt::read_json(is, root);
                for (const auto& message : root.get_child("messages"))
                    if (message.second.get<std::string>("field") == "common_field" && message.second.get<std::string>("message") == "-4")
                        return true;
            } catch (const std::exception&) {
                // Not an SDCP reply.
            }
            return false;
        }

    } //namespace


    ElegooLink::ElegooLink(DynamicPrintConfig *config):
    OctoPrint(config), m_cc2(config_is_cc2(config)) {

    }

    // The CC2 answers GET /system/info with its serial number when the access code (the preset's API
    // key, else the factory "123456") is right. No OctoPrint probe first: it has no such API.
    bool ElegooLink::cc2_test(wxString& msg) const
    {
        std::string serial, error;
        ElegooCc2::ConnectFailure failure = ElegooCc2::ConnectFailure::None;
        if (ElegooCc2::fetch_serial(m_host, ElegooCc2::token_or_default(m_apikey), serial, error, 5, &failure)) {
            msg.Clear();
            return true;
        }
        // The technical text stays in the log; the user gets a message they can act on.
        BOOST_LOG_TRIVIAL(error) << get_name() << ": Centauri Carbon 2 test failed: " << error;
        msg = cc2_failure_message(failure, wxString::FromUTF8(ElegooCc2::host_of(m_host)));
        return false;
    }

    const char* ElegooLink::get_name() const { return "ElegooLink"; }

    bool ElegooLink::elegoo_test(wxString& msg) const{

    const char *name = get_name();
    bool res = true;
    auto url = make_url("");
    // Here we do not have to add custom "Host" header - the url contains host filled by user and libCurl will set the header by itself.
    auto http = Http::get(std::move(url));
    apply_tls(http); // not verified unless the printer has a CA file (printhost_cafile)
    set_auth(http);
    http.on_error([&](std::string body, std::string error, unsigned status) {
            BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error getting version: %2%, HTTP %3%, body: `%4%`") % name % error % status % body;
            res = false;
            msg = format_error(body, error, status);
        })
        .on_complete([&, this](std::string body, unsigned) {
            BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Got version: %2%") % name % body;
            // Check if the response contains "ELEGOO" in any case.
            // This is a simple check to see if the response is from an ElegooLink server.
            std::regex re("ELEGOO", std::regex::icase);
            std::smatch match;
            if (std::regex_search(body, match, re)) {
                res = true;
            } else {
                msg = format_error(body, "ElegooLink not detected", 0);
                res = false;
            }
        })
#ifdef WIN32
            .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
            .on_ip_resolve([&](std::string address) {
            // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
            // Remember resolved address to be reused at successive REST API call.
            msg = GUI::from_u8(address);
        })
#endif // WIN32
        .perform_sync();
        return res;
    }
    bool ElegooLink::test(wxString &curl_msg) const{
        if (m_cc2)
            return cc2_test(curl_msg);
        if(OctoPrint::test(curl_msg)){
            return true;
        }
        curl_msg="";
        return elegoo_test(curl_msg);
    }

#ifdef WIN32
    bool ElegooLink::elegoo_test_with_resolved_ip(wxString& msg) const
    {
        // Since the request is performed synchronously here,
        // it is ok to refer to `msg` from within the closure
        const char* name = get_name();
        bool        res  = true;
        // Msg contains ip string.
        auto url = substitute_host(make_url(""), GUI::into_u8(msg));
        msg.Clear();
        std::string host = get_host_from_url(m_host);
        auto        http = Http::get(url); // std::move(url));
        apply_tls(http); // not verified unless the printer has a CA file (printhost_cafile)
        // "Host" header is necessary here. We have resolved IP address and subsituted it into "url" variable.
        // And when creating Http object above, libcurl automatically includes "Host" header from address it got.
        // Thus "Host" is set to the resolved IP instead of host filled by user. We need to change it back.
        // Not changing the host would work on the most cases (where there is 1 service on 1 hostname) but would break when f.e. reverse
        // proxy is used (issue #9734). Also when allow_ip_resolve = 0, this is not needed, but it should not break anything if it stays.
        // https://www.rfc-editor.org/rfc/rfc7230#section-5.4
        http.header("Host", host);
        set_auth(http);
        http.on_error([&](std::string body, std::string error, unsigned status) {
                BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error getting version at %2% : %3%, HTTP %4%, body: `%5%`") % name % Http::url_without_userinfo(url) %
                                                error % status % body;
                res = false;
                msg = format_error(body, error, status);
            })
            .on_complete([&, this](std::string body, unsigned) {
                // Check if the response contains "ELEGOO" in any case.
                // This is a simple check to see if the response is from an ElegooLink server.
                std::regex  re("ELEGOO", std::regex::icase);
                std::smatch match;
                if (std::regex_search(body, match, re)) {
                    res = true;
                } else {
                    msg = format_error(body, "ElegooLink not detected", 0);
                    res = false;
                }
            })
            .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
            .perform_sync();

        return res;
    }
    bool ElegooLink::test_with_resolved_ip(wxString& msg) const
    {
        if (m_cc2)
            return cc2_test(msg);
        // Elegoo supports both otcoprint and Elegoo link
        if (OctoPrint::test_with_resolved_ip(msg)) {
            return true;
        }
        msg = "";
        return elegoo_test_with_resolved_ip(msg);
    }
#endif // WIN32


    wxString ElegooLink::get_test_ok_msg() const
    {
        return _L("Connection to ElegooLink is working correctly.");
    }

    wxString ElegooLink::get_test_failed_msg(wxString& msg) const
    {
        return GUI::format_wxstr("%s: %s", _L("Could not connect to ElegooLink"), msg);
    }

    #ifdef WIN32
    bool ElegooLink::upload_inner_with_resolved_ip(PrintHostUpload upload_data, ProgressFn prorgess_fn, ErrorFn error_fn, InfoFn info_fn, const boost::asio::ip::address& resolved_addr) const
    {
        wxString test_msg_or_host_ip = "";

        info_fn(L"resolve", boost::nowide::widen(resolved_addr.to_string()));
        // If test fails, test_msg_or_host_ip contains the error message.
        // Otherwise on Windows it contains the resolved IP address of the host.
        // Test_msg already contains resolved ip and will be cleared on start of test().
        test_msg_or_host_ip          = GUI::from_u8(resolved_addr.to_string());
        //Elegoo supports both otcoprint and Elegoo link
        if(OctoPrint::test_with_resolved_ip(test_msg_or_host_ip)){
            return OctoPrint::upload_inner_with_host(upload_data, prorgess_fn, error_fn, info_fn);
        }

        test_msg_or_host_ip = GUI::from_u8(resolved_addr.to_string());
        if(!elegoo_test_with_resolved_ip(test_msg_or_host_ip)){
            error_fn(std::move(test_msg_or_host_ip));
            return false;
        }


        std::string url = substitute_host(make_url("uploadFile/upload"), resolved_addr.to_string());
        info_fn(L"resolve", boost::nowide::widen(url));

        bool res = loopUpload(url, upload_data, prorgess_fn, error_fn, info_fn);
        return res;
    }
    #endif //WIN32

    bool ElegooLink::upload_inner_with_host(PrintHostUpload upload_data, ProgressFn prorgess_fn, ErrorFn error_fn, InfoFn info_fn) const
    {
        // If test fails, test_msg_or_host_ip contains the error message.
        // Otherwise on Windows it contains the resolved IP address of the host.
        wxString test_msg_or_host_ip;
        //Elegoo supports both otcoprint and Elegoo link
        if(OctoPrint::test(test_msg_or_host_ip)){
            return OctoPrint::upload_inner_with_host(upload_data, prorgess_fn, error_fn, info_fn);
        }
        test_msg_or_host_ip="";
        if(!elegoo_test(test_msg_or_host_ip)){
            error_fn(std::move(test_msg_or_host_ip));
            return false;
        }

        std::string url;
    #ifdef WIN32
        // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
        if (m_host.find("https://") == 0 || test_msg_or_host_ip.empty() || !GUI::get_app_config()->get_bool("allow_ip_resolve"))
    #endif // _WIN32
        {
            // If https is entered we assume signed ceritificate is being used
            // IP resolving will not happen - it could resolve into address not being specified in cert
            url = make_url("uploadFile/upload");
        }
    #ifdef WIN32
        else {
            // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
            // Curl uses easy_getinfo to get ip address of last successful transaction.
            // If it got the address use it instead of the stored in "host" variable.
            // This new address returns in "test_msg_or_host_ip" variable.
            // Solves troubles of uploades failing with name address.
            // in original address (m_host) replace host for resolved ip 
            info_fn(L"resolve", test_msg_or_host_ip);
            url = substitute_host(make_url("uploadFile/upload"), GUI::into_u8(test_msg_or_host_ip));
            BOOST_LOG_TRIVIAL(info) << "Upload address after ip resolve: " << Http::url_without_userinfo(url);
        }
    #endif // _WIN32

        bool res = loopUpload(url, upload_data, prorgess_fn, error_fn, info_fn);
        return res;
    }

    bool ElegooLink::validate_version_text(const boost::optional<std::string> &version_text) const
    {
        return  true;
    }
    bool ElegooLink::uploadPart(Http &http,std::string md5,std::string uuid,std::string path,
                                std::string filename,size_t filesize,size_t offset,size_t length,
                                ProgressFn  prorgess_fn,ErrorFn error_fn,InfoFn info_fn)const
    {
        const char* name   = get_name();
        bool        result = false;
        http.form_clear();
        http.form_add("Check", "1")
            .form_add("S-File-MD5", md5)
            .form_add("Offset", std::to_string(offset))
            .form_add("Uuid", uuid)
            .form_add("TotalSize", std::to_string(filesize))
            .form_add_file("File", path, filename, offset, length)
            .on_complete([&](std::string body, unsigned status) {
                BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: File uploaded: HTTP %2%: %3%") % name % status % body;
                if (status == 200) {
                    try {
                        pt::ptree          root;
                        std::istringstream is(body);
                        pt::read_json(is, root);
                        std::string code = root.get<std::string>("code");
                        if (code == "000000") {
                            // info_fn(L"complete", wxString());
                            result = true;
                        } else {
                            // get error messages
                            pt::ptree   messages      = root.get_child("messages");
                            std::string error_message = "ErrorCode : " + code + "\n";
                            for (pt::ptree::value_type& message : messages) {
                                std::string field = message.second.get<std::string>("field");
                                std::string msg   = message.second.get<std::string>("message");
                                error_message += field + ":" + msg + "\n";
                            }
                            error_fn(wxString::FromUTF8(error_message));
                        }
                    } catch (...) {
                        BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error parsing response: %2%") % name % body;
                        error_fn(wxString::FromUTF8("Error parsing response"));
                    }
                } else {
                    error_fn(format_error(body, "upload failed", status));
                }
            })
            .on_error([&](std::string body, std::string error, unsigned status) {
                BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error uploading file: %2%, HTTP %3%, body: `%4%`") % name % error % status %
                                                body;
                wxString message = format_error(body, error, status);
                if (is_unknown_sdcp_upload_error(body))
                    message = _L("The printer refused the file. Make sure that the printer is idle and that its screen shows no open prompt, then try again.") + "\n" + message;
                error_fn(message);
            })
            .on_progress([&](Http::Progress progress, bool& cancel) {
                // If upload is finished, do not call progress_fn
                // on_complete will be called after some time, so we do not need to call it here
                // Because some devices will call on_complete after the upload progress reaches 100%,
                // so we need to process it here, based on on_complete
                if (progress.ultotal == progress.ulnow) {
                    // Upload is finished
                    return;
                }
                prorgess_fn(std::move(progress), cancel);
                if (cancel) {
                    // Upload was canceled
                    BOOST_LOG_TRIVIAL(info) << name << ": Upload canceled";
                }
            })
#ifdef WIN32
            .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
#endif
            .perform_sync();
        return result;
    }

    bool ElegooLink::loopUpload(std::string url, PrintHostUpload upload_data, ProgressFn progress_fn, ErrorFn error_fn, InfoFn info_fn) const
    {
        const char* name               = get_name();
        const auto  upload_filename = upload_data.upload_path.filename().string();
        std::string source_path        = upload_data.source_path.string();

        // calc file size
        std::ifstream   file(source_path, std::ios::binary | std::ios::ate);
        std::streamsize size = file.tellg();
        file.close();
        const std::string fileSize = std::to_string(size);

        // generate uuid
        boost::uuids::random_generator generator;
        boost::uuids::uuid             uuid        = generator();
        std::string                    uuid_string = to_string(uuid);

        std::string md5;
        if (!bbl_calc_md5(source_path, md5)) {
            BOOST_LOG_TRIVIAL(error) << name << ": Failed to calculate upload file MD5: " << source_path;
            error_fn(_L("Failed to calculate the upload file checksum."));
            return false;
        }

        auto        http   = Http::post(url);
        apply_tls(http); // not verified unless the printer has a CA file (printhost_cafile)
#ifdef WIN32
        // "Host" header is necessary here. In the workaround above (two mDNS..) we have got IP address from test connection and subsituted
        // it into "url" variable. And when creating Http object above, libcurl automatically includes "Host" header from address it got.
        // Thus "Host" is set to the resolved IP instead of host filled by user. We need to change it back. Not changing the host would work
        // on the most cases (where there is 1 service on 1 hostname) but would break when f.e. reverse proxy is used (issue #9734). Also
        // when allow_ip_resolve = 0, this is not needed, but it should not break anything if it stays.
        // https://www.rfc-editor.org/rfc/rfc7230#section-5.4
        std::string host = get_host_from_url(m_host);
        http.header("Host", host);
        http.header("Accept", "application/json, text/plain, */*");
#endif // _WIN32
        set_auth(http);

        bool      res          = false;
        const int packageCount = (size + MAX_UPLOAD_PACKAGE_LENGTH - 1) / MAX_UPLOAD_PACKAGE_LENGTH;

        for (size_t i = 0; i < packageCount; i++) {
            BOOST_LOG_TRIVIAL(info) << boost::format("%1%: Uploading file %2%/%3%") % name % (i + 1) % packageCount;
            const size_t offset = MAX_UPLOAD_PACKAGE_LENGTH * i;
            size_t       length = MAX_UPLOAD_PACKAGE_LENGTH;
            // if it is the last package, the length is the remainder of the file size divided by MAX_UPLOAD_PACKAGE_LENGTH
            if ((i == packageCount - 1) && (size % MAX_UPLOAD_PACKAGE_LENGTH > 0)) {
                length = size % MAX_UPLOAD_PACKAGE_LENGTH;
            }
            res = uploadPart(
                http, md5, uuid_string, source_path, upload_filename, size, offset, length,
                [size, i, progress_fn](Http::Progress progress, bool& cancel) {
                    Http::Progress p(0, 0, size, i * MAX_UPLOAD_PACKAGE_LENGTH + progress.ulnow, progress.buffer);
                    progress_fn(p, cancel);
                },
                error_fn, info_fn);
            if (!res) {
                break;
            }
        }

        if (res) {
            if (upload_data.post_action == PrintHostPostUploadAction::StartPrint) {
                // connect to websocket, since the upload is successful, the file will be printed
                std::string     wsUrl = get_host_from_url_no_port(m_host);
                WebSocketClient client;
                try {
                    client.connect(wsUrl, "3030", "/websocket");
                } catch (std::exception& e) {
                    const auto errorString = std::string(e.what());
                    if (errorString.find("The WebSocket handshake was declined by the remote peer") != std::string::npos) {
                        // error_fn(
                        //     _L("The number of printer connections has exceeded the limit. Please disconnect other connections, restart the "
                        //        "printer and slicer, and then try again."));
                        error_fn(_L("The file has been transferred, but some unknown errors occurred. Please check the device page for the file and try to start printing again."));
                    } else {
                        error_fn(std::string("\n") + wxString::FromUTF8(e.what()));
                    }
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
                if (checkResult(client, error_fn)) {
                    // send print command
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    res = print(client, upload_data.extended_info, upload_filename, error_fn);
                }else{
                    res = false;
                }
            }
        }
        return res;
    }

    // The Centauri Carbon 2: PUT /upload in 1 MiB chunks (Content-Range, X-File-Name, X-File-MD5 in
    // lower-case hex, X-Token), each answered {"error_code":0}; then, for Upload and Print, the MQTT
    // start command (ElegooCc2::start_print) with the dialog's options and CANVAS slot_map.
    // The chunked PUT follows upstream OrcaSlicer's ElegooLink (loopUploadCC2) and ElegooSlicer's LAN web
    // client (AGPL-3.0, ELEGOO-3D/ElegooSlicer 2d507e39a9, resources/web/elegoolink/lan_service_web): the
    // X-File-Name header is encodeURIComponent'd and a failed chunk is retried.
    bool ElegooLink::cc2_upload(const std::string& url, PrintHostUpload upload_data, ProgressFn progress_fn, ErrorFn error_fn, InfoFn info_fn) const
    {
        const char*       name            = get_name();
        const std::string upload_filename = upload_data.upload_path.filename().string();
        const std::string source_path     = upload_data.source_path.string();
        const std::string token           = ElegooCc2::token_or_default(m_apikey);

        std::string md5;
        if (!bbl_calc_md5(source_path, md5) || md5.empty()) {
            BOOST_LOG_TRIVIAL(error) << name << ": Failed to calculate upload file MD5: " << source_path;
            error_fn(_L("Failed to calculate the upload file checksum."));
            return false;
        }
        std::transform(md5.begin(), md5.end(), md5.begin(), [](unsigned char c) { return static_cast<char>(Slic3r::ascii_tolower(c)); });

        boost::nowide::ifstream file(source_path, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            error_fn(_L("Failed to open file for upload."));
            return false;
        }
        const std::streamsize size = file.tellg();
        if (size <= 0) {
            error_fn(_L("The file is empty or could not be read."));
            return false;
        }

        const size_t total        = static_cast<size_t>(size);
        const size_t packageCount = (total + MAX_UPLOAD_PACKAGE_LENGTH - 1) / MAX_UPLOAD_PACKAGE_LENGTH;
        bool         res          = false;
        // X-File-Name is percent-encoded as ElegooSlicer's LAN web client does (encodeURIComponent): a name
        // with spaces or "+" arrives as typed, and the printer's checksum of the stored file can match.
        const std::string encoded_name = ElegooCc2::encode_file_name_header(upload_filename);
        auto              http         = Http::put2(url);
        http.timeout_connect(30).timeout_max(180);
        for (size_t i = 0; i < packageCount; ++i) {
            const size_t offset = MAX_UPLOAD_PACKAGE_LENGTH * i;
            const size_t length = std::min<size_t>(MAX_UPLOAD_PACKAGE_LENGTH, total - offset);
            std::string  chunk(length, '\0');
            file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
            file.read(&chunk[0], static_cast<std::streamsize>(length));
            if (static_cast<size_t>(file.gcount()) != length) {
                error_fn(_L("Failed to read file chunk for upload."));
                return false;
            }
            BOOST_LOG_TRIVIAL(info) << boost::format("%1%: Uploading file %2%/%3% (Centauri Carbon 2)") % name % (i + 1) % packageCount;

            // One handle for every chunk, as ElegooSlicer's LAN web client and upstream's loopUploadCC2 do:
            // libcurl keeps the connection to the printer open between the chunks. A chunk that fails is
            // sent again after 200 ms, up to 3 more times (the web client's retry); the error is shown
            // only when they all fail.
            wxString     last_error;
            bool        cancelled   = false;
            int         last_status = 0, retry_after = 0;
            std::string response_headers;
            res = false;
            // A 429 (the printer's web server limiting requests) gets a longer back-off and more tries.
            for (int attempt = 0; attempt <= ElegooCc2::upload_retries_for(last_status) && !res && !cancelled; ++attempt) {
                if (attempt > 0) {
                    const int wait_ms = ElegooCc2::upload_retry_delay_ms(attempt - 1, last_status, retry_after);
                    BOOST_LOG_TRIVIAL(warning) << boost::format("%1%: CC2 chunk %2%/%3% failed (HTTP %4%), sending it again in %5% ms (%6%/%7%)") % name % (i + 1) % packageCount %
                                                      last_status % wait_ms % attempt % ElegooCc2::upload_retries_for(last_status);
                    std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
                }
                bool retryable = true;
                last_status    = 0;
                retry_after    = 0;
                http.clear_headers();
                http.header("Accept", "application/json")
                    .header("Content-Type", "application/octet-stream")
                    .header("Content-Length", std::to_string(length))
                    .header("Content-Range", ElegooCc2::content_range(offset, length, total))
                    .header("X-File-Name", encoded_name)
                    .header("X-File-MD5", md5)
                    .header("X-Token", token)
                    .set_post_body(chunk)
                    .on_complete([&](std::string body, unsigned status) {
                        std::string why;
                        BOOST_LOG_TRIVIAL(info) << boost::format("%1%: CC2 chunk %2%/%3% Content-Range `%4%`, file %5% bytes, md5 %6%: HTTP %7%, answer `%8%`") %
                                                       name % (i + 1) % packageCount % ElegooCc2::content_range(offset, length, total) % total % md5 % status % body;
                        if (ElegooCc2::parse_upload_reply(body, why)) {
                            res = true;
                        } else {
                            const std::string detail = ElegooCc2::describe_upload_failure(body, md5, total);
                            last_status              = static_cast<int>(status);
                            last_error               = format_error(body, detail.empty() ? why : detail, status);
                            retryable                = ElegooCc2::upload_error_retryable(static_cast<int>(status), body);
                        }
                    })
                    .on_error([&](std::string body, std::string error, unsigned status) {
                        BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error uploading CC2 chunk: %2%, HTTP %3%, body: `%4%`") % name % error % status % body;
                        retryable   = ElegooCc2::upload_error_retryable(static_cast<int>(status), body);
                        last_status = static_cast<int>(status);
                        retry_after = ElegooCc2::retry_after_seconds(response_headers);
                        // The 429 body is the web server's HTML page: say what it means instead.
                        last_error  = (status == 401 || status == 403) ? format_error(body, "the printer refused the access code", status) :
                                      status == 429                    ? wxString::FromUTF8(ElegooCc2::too_many_requests_text()) :
                                                                         format_error(body, error, status);
                    })
                    .on_header_callback([&](std::string headers) { response_headers = std::move(headers); })
                    .on_progress([&](Http::Progress progress, bool& cancel) {
                        if (progress.ultotal == progress.ulnow)
                            return;
                        Http::Progress merged(0, 0, total, std::min(total, offset + progress.ulnow), progress.buffer);
                        progress_fn(merged, cancel);
                        if (cancel)
                            cancelled = true;
                    })
#ifdef WIN32
                    .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
#endif
                    .perform_sync();
                if (!res && !retryable)
                    break;
            }
            if (!res) {
                if (!cancelled)
                    error_fn(last_error);
                return false;
            }
        }

        if (upload_data.post_action != PrintHostPostUploadAction::StartPrint)
            return true;

        const ElegooCc2::StartResult started = ElegooCc2::start_print(m_host, token, upload_data.extended_info,
                                                                      static_cast<int>(BedType::btPC), upload_filename);
        BOOST_LOG_TRIVIAL(info) << name << ": Centauri Carbon 2 start print, params: " << started.payload << " -> "
                                << (started.ok ? std::string("started") : started.error)
                                << (started.auto_refill_set < 0 ? std::string() :
                                                                  std::string(", CANVAS auto-refill ") + (started.auto_refill_set == 1 ? "on" : "off"));
        if (!started.ok) {
            error_fn(GUI::format_wxstr(_L("The file has been transferred, but the print did not start: %1%"),
                                       wxString::FromUTF8(started.error)));
            return false;
        }
        (void) info_fn;
        return true;
    }

    bool ElegooLink::upload(PrintHostUpload upload_data, ProgressFn prorgess_fn, ErrorFn error_fn, InfoFn info_fn) const
    {
        if (m_cc2) {
            // No SDCP hub connection for this model (it has no :3030), and no OctoPrint probe.
            wxString msg;
            if (!cc2_test(msg)) {
                error_fn(std::move(msg));
                return false;
            }
            return cc2_upload(make_url("upload"), std::move(upload_data), prorgess_fn, error_fn, info_fn);
        }
        // An upload (and the start-print after it) is a request for the hub's connection to this
        // printer: it opens now, so the phone and the Printers tab see the print begin.
        SdcpMonitor::demand(sdcp_host_of(m_host));
    #ifndef WIN32
        return upload_inner_with_host(std::move(upload_data), prorgess_fn, error_fn, info_fn);
    #else
        std::string host = get_host_from_url(m_host);

        // decide what to do based on m_host - resolve hostname or upload to ip
        std::vector<boost::asio::ip::address> resolved_addr;
        boost::system::error_code ec;
        boost::asio::ip::address host_ip = boost::asio::ip::make_address(host, ec);
        if (!ec) {
            resolved_addr.push_back(host_ip);
        } else if ( GUI::get_app_config()->get_bool("allow_ip_resolve") && boost::algorithm::ends_with(host, ".local")){
            Bonjour("octoprint")
                .set_hostname(host)
                .set_retries(5) // number of rounds of queries send
                .set_timeout(1) // after each timeout, if there is any answer, the resolving will stop
                .on_resolve([&ra = resolved_addr](const std::vector<BonjourReply>& replies) {
                    for (const auto & rpl : replies) {
                        boost::asio::ip::address ip(rpl.ip);
                        ra.emplace_back(ip);
                        BOOST_LOG_TRIVIAL(info) << "Resolved IP address: " << rpl.ip;
                    }
                })
                .resolve_sync();
        }
        if (resolved_addr.empty()) {
            // no resolved addresses - try system resolving
            BOOST_LOG_TRIVIAL(error) << "ElegooLink failed to resolve hostname " << Http::url_without_userinfo(m_host) << " into the IP address. Starting upload with system resolving.";
            return upload_inner_with_host(std::move(upload_data), prorgess_fn, error_fn, info_fn);
        } else if (resolved_addr.size() == 1) {
            // one address resolved - upload there
            return upload_inner_with_resolved_ip(std::move(upload_data), prorgess_fn, error_fn, info_fn, resolved_addr.front());
        }  else if (resolved_addr.size() == 2 && resolved_addr[0].is_v4() != resolved_addr[1].is_v4()) {
            // there are just 2 addresses and 1 is ip_v4 and other is ip_v6
            // try sending to both. (Then if both fail, show both error msg after second try)
            wxString error_message;
            if (!upload_inner_with_resolved_ip(std::move(upload_data), prorgess_fn
                , [&msg = error_message, resolved_addr](wxString error) { msg = GUI::format_wxstr("%1%: %2%", resolved_addr.front(), error); }
                , info_fn, resolved_addr.front())
                &&
                !upload_inner_with_resolved_ip(std::move(upload_data), prorgess_fn
                , [&msg = error_message, resolved_addr](wxString error) { msg += GUI::format_wxstr("\n%1%: %2%", resolved_addr.back(), error); }
                , info_fn, resolved_addr.back())
                ) {

                error_fn(error_message);
                return false;
            }
            return true;
        } else {
            // There are multiple addresses - user needs to choose which to use.
            size_t selected_index = resolved_addr.size(); 
            IPListDialog dialog(nullptr, boost::nowide::widen(m_host), resolved_addr, selected_index);
            if (dialog.ShowModal() == wxID_OK && selected_index < resolved_addr.size()) {    
                return upload_inner_with_resolved_ip(std::move(upload_data), prorgess_fn, error_fn, info_fn, resolved_addr[selected_index]);
            }
        }
        return false;
    #endif // WIN32
    }

    bool ElegooLink::print(WebSocketClient&                            client,
                           const std::map<std::string, std::string>& extended_info,
                           const std::string                         filename,
                           ErrorFn                                   error_fn) const
    {
        bool res = false;
        // create a random UUID generator
        boost::uuids::random_generator generator;
        // generate a UUID
        boost::uuids::uuid uuid = generator();
        std::string uuid_string = to_string(uuid);
        try {
            std::string requestID = uuid_string; 
            auto now = std::chrono::system_clock::now();
            auto duration = now.time_since_epoch();
            auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
            // Built by the JSON writer, so an option the dialog did not supply is 0 and the text is
            // always valid JSON (see ElegooStartPrint.hpp). 0 is the PTE plate, 1 the PC plate.
            const std::string jsonString = ElegooStartPrint::build_payload(extended_info, static_cast<int>(BedType::btPC), filename,
                                                                           requestID, milliseconds,
                                                                           ElegooLinkCommand::ELEGOO_START_PRINT);
                    BOOST_LOG_TRIVIAL(info) << "start print, param: " << jsonString;
                    client.send(jsonString);
                    // wait 30s
                    auto start_time = std::chrono::steady_clock::now();
                    // receive() gives up at the end of the 30 s rather than wait for a frame forever:
                    // a printer that goes quiet used to hang the send for good.
                    client.set_deadline(start_time + std::chrono::seconds(30));
                    bool answered = false;
                    do{
                        std::string response = client.receive();
                        // Never the frame as it came: it carries the printer's MainboardID (and its topic).
                        BOOST_LOG_TRIVIAL(info) << "Received: " << canvas_redact_frame(response);

                        //sample response
                        // {"Id":"979d4C788A4a78bC777A870F1A02867A","Data":{"Cmd":128,"Data":{"Ack":1},"RequestID":"5223de52cc7642ae8d7924f9dd46f6ad","MainboardID":"1c7319d30105041800009c0000000000","TimeStamp":1735032553},"Topic":"sdcp/response/1c7319d30105041800009c0000000000"}  
                        pt::ptree root;
                        std::istringstream is(response);
                        pt::read_json(is, root);

                        auto data = root.get_child_optional("Data");
                        if(!data){
                            BOOST_LOG_TRIVIAL(info) << "wait for start print response";
                            continue;
                        }
                        auto cmd = data->get_optional<int>("Cmd");
                        if(!cmd){
                            BOOST_LOG_TRIVIAL(info) << "wait for start print response";
                            continue;
                        }
                        if(*cmd == ElegooLinkCommand::ELEGOO_START_PRINT){
                            answered = true;
                            auto _ack = data->get_optional<int>("Data.Ack");
                            if(!_ack){
                                BOOST_LOG_TRIVIAL(error) << "start print failed, ack not found";
                                error_fn(_L("Error code not found"));
                                break;
                            }
                            auto ack = static_cast<ElegooLinkStartPrintAck>(*_ack);
                            if(ack == ElegooLinkStartPrintAck::SDCP_PRINT_CTRL_ACK_OK){
                                res = true;
                            }else{
                                res = false;
                                BOOST_LOG_TRIVIAL(error) << "start print failed: ack: " << ack;
                                wxString error_message = "";
                                switch(ack){
                                    case ElegooLinkStartPrintAck::SDCP_PRINT_CTRL_ACK_BUSY:
                                    {   
                                        error_message =_L("The printer is busy, Please check the device page for the file and try to start printing again.");
                                        break;
                                    }
                                    case ElegooLinkStartPrintAck::SDCP_PRINT_CTRL_ACK_NOT_FOUND:
                                    {
                                        error_message =_(L("The file is lost, please check and try again."));
                                        break;
                                    }
                                    case ElegooLinkStartPrintAck::SDCP_PRINT_CTRL_ACK_MD5_FAILED:
                                    {
                                        error_message =_(L("The file is corrupted, please check and try again."));
                                        break;
                                    }
                                    case ElegooLinkStartPrintAck::SDCP_PRINT_CTRL_ACK_FILEIO_FAILED:
                                    case ElegooLinkStartPrintAck::SDCP_PRINT_CTRL_ACK_INVLAID_RESOLUTION:
                                    case ElegooLinkStartPrintAck::SDCP_PRINT_CTRL_ACK_UNKNOW_FORMAT:
                                    {
                                        error_message =_(L("Transmission abnormality, please check and try again."));
                                        break;
                                    }
                                    case ElegooLinkStartPrintAck::SDCP_PRINT_CTRL_ACK_UNKNOW_MODEL:
                                    {
                                        error_message =_(L("The file does not match the printer, please check and try again."));
                                        break;
                                    }
                                    default:
                                    {
                                        error_message =_L("Unknown error");
                                        break;
                                    }
                                }

                                error_message += " " + wxString::Format(_L("Error code: %d"),ack);
                                error_fn(error_message);
                            }
                            break;
                        }
                    } while (std::chrono::steady_clock::now() - start_time < std::chrono::seconds(30));
                    if (wait_timed_out(answered, std::chrono::steady_clock::now() - start_time, std::chrono::seconds(30))) {
                        res = false;
                        error_fn(_L("Start print timeout"));
                    }
            } catch (const WebSocketClient::Timeout&) {
                BOOST_LOG_TRIVIAL(error) << "start print: the printer did not answer within 30 s";
                error_fn(_L("Start print timeout"));
                res = false;
            } catch (const std::exception& e) {
                std::cerr << "Error: " << e.what() << std::endl;
                BOOST_LOG_TRIVIAL(error) << "start print error: " << e.what();
                error_fn(_L("Start print failed") +"\n" +GUI::from_u8(e.what()));
                res=false;
            }
        return res;
    }

    bool ElegooLink::checkResult(WebSocketClient& client, ErrorFn error_fn) const
    {
        bool res = true;
        // create a random UUID generator
        boost::uuids::random_generator generator;
        // generate a UUID
        boost::uuids::uuid uuid        = generator();
        std::string        uuid_string = to_string(uuid);
        try {
            std::string requestID    = uuid_string;
            auto        now          = std::chrono::system_clock::now();
            auto        duration     = now.time_since_epoch();
            auto        milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
            std::string timestamp    = std::to_string(milliseconds);
            std::string jsonString   = R"({
                                        "Id":"",
                                        "Data":{
                                            "Cmd":)" +
                                     std::to_string(ElegooLinkCommand::ELEGOO_GET_STATUS) + R"(,
                                            "Data":{},
                                            "RequestID":")" +
                                     uuid_string + R"(",
                                            "MainboardID":"",
                                            "TimeStamp":)" +
                                     timestamp + R"(,
                                            "From":1
                                        }
                                    })";
            BOOST_LOG_TRIVIAL(info) << "start print, param: " << jsonString;
            bool needWrite = true;
            // wait 60s
            auto start_time = std::chrono::steady_clock::now();
            // As in print(): receive() gives up when the 60 s are over.
            client.set_deadline(start_time + std::chrono::seconds(60));
            bool answered = false;
            do {
                if (needWrite) {
                    client.send(jsonString);
                    needWrite = false;
                }
                std::string response = client.receive();
                // Never the frame as it came: it carries the printer's MainboardID (and its topic).
                BOOST_LOG_TRIVIAL(info) << "Received: " << canvas_redact_frame(response);
                pt::ptree          root;
                std::istringstream is(response);
                pt::read_json(is, root);
                auto status = root.get_child_optional("Status");
                if (status) {
                    auto currentStatus = status->get_child_optional("CurrentStatus");
                    if (currentStatus) {
                        std::vector<int> status;
                        for (auto& item : *currentStatus) {
                            status.push_back(item.second.get_value<int>());
                        }
                        if (std::find(status.begin(), status.end(), 8) != status.end()) {
                            // 8 is check file status, need to wait
                            needWrite = true;
                            // sleep 1s
                            std::this_thread::sleep_for(std::chrono::seconds(1));
                        } else {
                            answered = true;
                            break;
                        }
                    } else {
                        answered = true;
                        break;
                    }
                }
            } while (std::chrono::steady_clock::now() - start_time < std::chrono::seconds(60));
            if (wait_timed_out(answered, std::chrono::steady_clock::now() - start_time, std::chrono::seconds(60))) {
                res = false;
                error_fn(_L("Start print timeout"));
            }
        } catch (const WebSocketClient::Timeout&) {
            BOOST_LOG_TRIVIAL(error) << "start print: the printer did not report its state within 60 s";
            error_fn(_L("Start print timeout"));
            res = false;
        } catch (const std::exception& e) {
            std::cerr << "Error: " << e.what() << std::endl;
            BOOST_LOG_TRIVIAL(error) << "start print error: " << e.what();
            error_fn(_L("Start print failed") + "\n" + GUI::from_u8(e.what()));
            res = false;
        }
        return res;
    }
    }
