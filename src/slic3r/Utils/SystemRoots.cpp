#include "SystemRoots.hpp"

// On its own: wincrypt.h and the OpenSSL headers do not go into one file.

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>

#include <cstring>

#pragma comment(lib, "crypt32.lib")

namespace Slic3r {

static bool for_servers(PCCERT_CONTEXT cert)
{
    DWORD size = 0;
    if (!CertGetEnhancedKeyUsage(cert, 0, nullptr, &size) || size < sizeof(CERT_ENHKEY_USAGE))
        return false;
    std::vector<unsigned char> buffer(size);
    auto*                      usage = reinterpret_cast<PCERT_ENHKEY_USAGE>(buffer.data());
    SetLastError(0);
    if (!CertGetEnhancedKeyUsage(cert, 0, usage, &size))
        return false;
    if (usage->cUsageIdentifier == 0)
        return GetLastError() == DWORD(CRYPT_E_NOT_FOUND); // for everything; otherwise for nothing
    for (DWORD i = 0; i < usage->cUsageIdentifier; ++i)
        if (std::strcmp(usage->rgpszUsageIdentifier[i], szOID_PKIX_KP_SERVER_AUTH) == 0)
            return true;
    return false;
}

std::vector<std::string> windows_root_certificates()
{
    std::vector<std::string> out;
    HCERTSTORE               roots = CertOpenSystemStoreW(0, L"ROOT");
    if (roots == nullptr)
        return out;
    HCERTSTORE     distrusted = CertOpenSystemStoreW(0, L"Disallowed");
    PCCERT_CONTEXT cert       = nullptr;
    while ((cert = CertEnumCertificatesInStore(roots, cert)) != nullptr) {
        if (distrusted != nullptr) {
            PCCERT_CONTEXT same = CertFindCertificateInStore(distrusted, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_EXISTING, cert, nullptr);
            if (same != nullptr) {
                CertFreeCertificateContext(same);
                continue;
            }
        }
        if (for_servers(cert))
            out.emplace_back(reinterpret_cast<const char*>(cert->pbCertEncoded), cert->cbCertEncoded);
    }
    if (distrusted != nullptr)
        CertCloseStore(distrusted, 0);
    CertCloseStore(roots, 0);
    return out;
}

} // namespace Slic3r

#endif
