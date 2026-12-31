#include "HubAnnounce.hpp"
#include "HubPairing.hpp"
#include "libslic3r/AgentTestMode.hpp"

#include <boost/log/trivial.hpp>

#include <atomic>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
#include <boost/nowide/convert.hpp>
#elif defined(__APPLE__)
#include <arpa/inet.h>
#include <dns_sd.h>
#endif

namespace Slic3r {
namespace HubAnnounce {

namespace {

std::atomic<bool> s_unavailable_logged { false };

[[maybe_unused]] void log_unavailable_once(const char* why)
{
    if (!s_unavailable_logged.exchange(true))
        BOOST_LOG_TRIVIAL(info) << "HubAnnounce: not announcing the hub on the LAN (" << why
                                << "); the app falls back to its saved address and the QR code";
}

} // namespace

#ifdef _WIN32

// ------------------------------------------------------------- Windows ----
// windns.h declares these only for NTDDI_WIN10_RS5 and later, and a static import of a missing
// export would stop the whole executable loading on an older Windows, so the four functions are
// resolved from dnsapi.dll at run time and the two structures are mirrored here (layout as
// documented on learn.microsoft.com, windns.h).

namespace {

typedef void(WINAPI* RegisterCompleteFn)(DWORD status, PVOID context, PVOID instance);

struct RegisterRequest // DNS_SERVICE_REGISTER_REQUEST
{
    ULONG              Version;        // DNS_QUERY_REQUEST_VERSION1
    ULONG              InterfaceIndex; // 0 = every interface
    PVOID              pServiceInstance;
    RegisterCompleteFn pRegisterCompletionCallback;
    PVOID              pQueryContext;
    HANDLE             hCredentials;   // not used
    BOOL               unicastEnabled; // FALSE = mDNS
};

typedef PVOID(WINAPI* ConstructInstanceFn)(PCWSTR service, PCWSTR host, DWORD* ip4, PVOID ip6, WORD port, WORD priority, WORD weight,
                                           DWORD count, PCWSTR* keys, PCWSTR* values);
typedef DWORD(WINAPI* RegisterFn)(RegisterRequest* request, PVOID cancel);
typedef DWORD(WINAPI* DeRegisterFn)(RegisterRequest* request, PVOID cancel);
typedef void(WINAPI* FreeInstanceFn)(PVOID instance);

constexpr DWORD DNS_REQUEST_PENDING_ = 9506;

struct Api
{
    bool                loaded { false };
    ConstructInstanceFn construct { nullptr };
    RegisterFn          reg { nullptr };
    DeRegisterFn        dereg { nullptr };
    FreeInstanceFn      free_instance { nullptr };
};

Api& api()
{
    static Api a;
    static bool tried = false;
    if (!tried) {
        tried     = true;
        HMODULE m = ::LoadLibraryExW(L"dnsapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (m) {
            a.construct     = (ConstructInstanceFn) ::GetProcAddress(m, "DnsServiceConstructInstance");
            a.reg           = (RegisterFn) ::GetProcAddress(m, "DnsServiceRegister");
            a.dereg         = (DeRegisterFn) ::GetProcAddress(m, "DnsServiceDeRegister");
            a.free_instance = (FreeInstanceFn) ::GetProcAddress(m, "DnsServiceFreeInstance");
            a.loaded        = a.construct && a.reg && a.dereg && a.free_instance;
        }
    }
    return a;
}

// One registration. Heap-allocated and handed to the OS as the callback context; it is freed only
// once the OS has confirmed the deregistration, and leaked (on purpose) if that never comes, so a
// late callback can never touch freed memory.
struct Registration
{
    RegisterRequest   request {};
    PVOID             instance { nullptr }; // ours, from DnsServiceConstructInstance
    HANDLE            dereg_done { nullptr };
    std::atomic<bool> deregistering { false };
};

void WINAPI on_complete(DWORD status, PVOID context, PVOID instance)
{
    auto* r = static_cast<Registration*>(context);
    // The OS documents handing us a copy of the instance, ours to free. Never free our own
    // constructed one here, should it ever pass that pointer back: stop() frees that one.
    if (instance && api().free_instance && !(r && instance == r->instance)) api().free_instance(instance);
    if (!r) return;
    if (r->deregistering.load()) {
        if (r->dereg_done) ::SetEvent(r->dereg_done);
    } else if (status != ERROR_SUCCESS) {
        BOOST_LOG_TRIVIAL(warning) << "HubAnnounce: mDNS registration failed, status " << status;
    } else {
        BOOST_LOG_TRIVIAL(info) << "HubAnnounce: announced on the LAN";
    }
}

Registration* s_current = nullptr;

bool parse_ipv4(const std::string& s, DWORD& out)
{
    unsigned char b[4];
    int           part = 0, val = -1;
    for (size_t i = 0; i <= s.size(); ++i) {
        const char c = i < s.size() ? s[i] : '.';
        if (c >= '0' && c <= '9') {
            val = (val < 0 ? 0 : val) * 10 + (c - '0');
            if (val > 255) return false;
        } else if (c == '.') {
            if (val < 0 || part >= 4) return false;
            b[part++] = (unsigned char) val;
            val       = -1;
        } else
            return false;
    }
    if (part != 4) return false;
    std::memcpy(&out, b, 4); // IP4_ADDRESS is in network byte order
    return true;
}

std::wstring host_label()
{
    wchar_t buf[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD   n                                 = MAX_COMPUTERNAME_LENGTH + 1;
    if (!::GetComputerNameW(buf, &n) || n == 0) return L"edgeslicer-hub";
    return std::wstring(buf, n);
}

} // namespace

bool start(const Service& s)
{
    if (Slic3r::AgentTestMode::refuse("announcing a hub on the network")) return false;
    stop();
    Api& a = api();
    if (!a.loaded) { log_unavailable_once("DnsServiceRegister needs Windows 10 version 1809 or later"); return false; }
    if (s.port <= 0 || s.port > 65535) return false;

    const std::wstring service = boost::nowide::widen(s.label) + L"." + boost::nowide::widen(HubPairing::SERVICE_TYPE) + L".local";
    const std::wstring host    = host_label() + L".local";
    std::vector<std::wstring> keys, values;
    for (const auto& kv : s.txt) {
        keys.push_back(boost::nowide::widen(kv.first));
        values.push_back(boost::nowide::widen(kv.second));
    }
    std::vector<PCWSTR> kp, vp;
    for (size_t i = 0; i < keys.size(); ++i) {
        kp.push_back(keys[i].c_str());
        vp.push_back(values[i].c_str());
    }
    DWORD ip4     = 0;
    const bool have_ip = parse_ipv4(s.ipv4, ip4);

    auto* r     = new Registration();
    r->instance = a.construct(service.c_str(), host.c_str(), have_ip ? &ip4 : nullptr, nullptr, (WORD) s.port, 0, 0,
                              (DWORD) kp.size(), kp.empty() ? nullptr : kp.data(), vp.empty() ? nullptr : vp.data());
    if (!r->instance) {
        delete r;
        BOOST_LOG_TRIVIAL(warning) << "HubAnnounce: DnsServiceConstructInstance failed";
        return false;
    }
    r->dereg_done                           = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    r->request.Version                      = 1; // DNS_QUERY_REQUEST_VERSION1
    r->request.InterfaceIndex               = 0;
    r->request.pServiceInstance             = r->instance;
    r->request.pRegisterCompletionCallback  = &on_complete;
    r->request.pQueryContext                = r;
    r->request.hCredentials                 = nullptr;
    r->request.unicastEnabled               = FALSE;
    const DWORD st = a.reg(&r->request, nullptr);
    if (st != DNS_REQUEST_PENDING_) {
        BOOST_LOG_TRIVIAL(warning) << "HubAnnounce: DnsServiceRegister refused, status " << st;
        a.free_instance(r->instance);
        if (r->dereg_done) ::CloseHandle(r->dereg_done);
        delete r;
        return false;
    }
    s_current = r;
    BOOST_LOG_TRIVIAL(info) << "HubAnnounce: registering " << HubPairing::SERVICE_TYPE << " on port " << s.port;
    return true;
}

void stop()
{
    Registration* r = s_current;
    if (!r) return;
    s_current = nullptr;
    Api& a    = api();
    r->deregistering = true;
    const DWORD st   = a.dereg(&r->request, nullptr);
    const bool  done = st == DNS_REQUEST_PENDING_ && r->dereg_done && ::WaitForSingleObject(r->dereg_done, 1500) == WAIT_OBJECT_0;
    if (done) {
        a.free_instance(r->instance);
        ::CloseHandle(r->dereg_done);
        delete r;
        BOOST_LOG_TRIVIAL(info) << "HubAnnounce: announcement withdrawn";
    } else {
        // The OS may still call back with this context: leave it allocated (a few hundred bytes,
        // once). The registration also ends with the process.
        BOOST_LOG_TRIVIAL(warning) << "HubAnnounce: no confirmation of the withdrawal (status " << st << ")";
    }
}

bool active() { return s_current != nullptr; }

#elif defined(__APPLE__)

// --------------------------------------------------------------- macOS ----

namespace {
DNSServiceRef       s_ref      = nullptr;
DNSServiceErrorType s_last_err = kDNSServiceErr_NoError; // the last failure logged (the hub retries every 30 s)
}

bool start(const Service& s)
{
    stop();
    if (s.port <= 0 || s.port > 65535) return false;
    const std::string txt = HubPairing::txt_record_wire(s.txt);
    // No callback: mDNSResponder renames on a conflict by itself, and nothing here needs the result.
    const DNSServiceErrorType err = DNSServiceRegister(&s_ref, 0, kDNSServiceInterfaceIndexAny, s.label.c_str(), HubPairing::SERVICE_TYPE,
                                                       nullptr, nullptr, htons((uint16_t) s.port), (uint16_t) txt.size(), txt.data(),
                                                       nullptr, nullptr);
    if (err != kDNSServiceErr_NoError) {
        s_ref = nullptr;
        if (err == s_last_err) return false; // logged already: the hub retries every 30 s
        s_last_err = err;
        // kDNSServiceErr_NoAuth (-65555): macOS's Local Network privacy refused it. Either Local
        // Network access is not allowed for EdgeSlicer yet (System Settings > Privacy & Security >
        // Local Network; the hub retries, so allowing it is enough), or the service type is missing
        // from the app's Info.plist NSBonjourServices (cmake/modules/MacOSXBundleInfo.plist.in).
        BOOST_LOG_TRIVIAL(warning) << "HubAnnounce: DNSServiceRegister failed, error " << err
                                   << (err == kDNSServiceErr_NoAuth ? " (not allowed: Local Network access for EdgeSlicer is off, or the type "
                                                                      "is not in Info.plist NSBonjourServices)" : "");
        return false;
    }
    s_last_err = kDNSServiceErr_NoError;
    BOOST_LOG_TRIVIAL(info) << "HubAnnounce: announced " << HubPairing::SERVICE_TYPE << " on port " << s.port;
    return true;
}

void stop()
{
    if (!s_ref) return;
    DNSServiceRefDeallocate(s_ref); // withdraws the registration
    s_ref = nullptr;
    BOOST_LOG_TRIVIAL(info) << "HubAnnounce: announcement withdrawn";
}

bool active() { return s_ref != nullptr; }

#else

// --------------------------------------------------------------- Linux ----
// TODO(hub-lan-discovery): announce through Avahi (avahi-client) once it is a dependency of the
// Linux build; the protocol needs nothing else. Until then the hub is found by its saved address,
// its QR code, or by an app that scans the LAN for GET /discover/v1/id.

bool start(const Service&)
{
    log_unavailable_once("no mDNS responder integration on Linux yet (Avahi is not a dependency)");
    return false;
}
void stop() {}
bool active() { return false; }

#endif

} // namespace HubAnnounce
} // namespace Slic3r
