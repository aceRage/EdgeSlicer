#pragma once

// Announces the hub on the LAN over mDNS / DNS-SD (HubPairing::SERVICE_TYPE) with the operating
// system's own responder, so nothing of ours listens on UDP 5353:
//   Windows: DnsServiceRegister (dnsapi.dll, Windows 10 1809+), resolved at run time - an older
//            Windows simply gets no announcement (logged once);
//   macOS:   dns_sd (DNSServiceRegister, mDNSResponder);
//   Linux:   not yet (TODO: Avahi is not a dependency of this build; the app falls back to its
//            saved address and the QR code). Logged once.
//
// Not thread-safe: RemoteHub calls it from its loop thread only (and stop() from shutdown).

#include <string>
#include <utility>
#include <vector>

namespace Slic3r {
namespace HubAnnounce {

struct Service
{
    std::string label;   // the DNS-SD instance name (HubPairing::instance_label)
    int         port { 0 };
    std::string ipv4;    // the LAN address to publish (Windows needs one); "" = let the OS decide
    std::vector<std::pair<std::string, std::string>> txt; // HubPairing::txt_entries
    bool operator==(const Service& o) const { return label == o.label && port == o.port && ipv4 == o.ipv4 && txt == o.txt; }
    bool operator!=(const Service& o) const { return !(*this == o); }
};

// Registers `s` (replacing whatever was registered). False when this platform / OS cannot
// announce; the reason is logged once per process, never again.
bool start(const Service& s);
// Withdraws the announcement, waiting at most ~1.5 s for the OS to confirm. Safe to call when
// nothing is registered.
void stop();
bool active();

} // namespace HubAnnounce
} // namespace Slic3r
