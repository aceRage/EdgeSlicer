#include "PluginSandboxPriv.hpp"

#ifndef _WIN32

namespace Slic3r::plugin_ipc {

bool apply_win_child_sandbox(const SandboxSpec&, SandboxReport& report, std::string& error)
{
    error         = "AppContainer is Windows-only";
    report.kind   = k_sandbox_kind_none;
    report.detail = error;
    return false;
}

bool probe_win_sandbox(SandboxProbe& probe)
{
    probe.available = false;
    probe.reason    = "not Windows";
    return false;
}

bool  prepare_win_appcontainer(const SandboxSpec&, std::string&) { return true; }
void  close_win_appcontainer() {}
void  sweep_win_acl_journal() {}
void  delete_win_appcontainer_profile(const std::string&) {}
void  delete_win_test_created_appcontainer_profile(const std::string&) {}
void  set_test_only_plugin_keys_for_testing(bool) {}
void* win_security_capabilities() { return nullptr; }
void* win_pipe_security_attributes() { return nullptr; }
std::string   shared_runtime_capability_sid() { return {}; }
std::uint64_t shared_runtime_ace_writes_for_testing() { return 0; }

bool install_shared_runtime_acl(const std::string&, std::vector<std::string>& report)
{
    report.push_back("not Windows: the plugin sandbox needs no install-time permissions here");
    return true;
}
bool remove_shared_runtime_acl(const std::string&, std::vector<std::string>& report)
{
    report.push_back("not Windows: nothing to remove");
    return true;
}
int delete_all_plugin_appcontainer_profiles(std::vector<std::string>& report)
{
    report.push_back("not Windows: no AppContainer profiles");
    return 0;
}
bool volume_keeps_file_permissions(const std::string&, std::string*) { return true; }

} // namespace Slic3r::plugin_ipc

#else

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <userenv.h>
#ifndef SECURITY_APP_PACKAGE_BASE_RID
#define SECURITY_APP_PACKAGE_BASE_RID (0x00000002L)
#endif
#ifndef PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES
#define PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES ProcThreadAttributeValue(9, FALSE, TRUE, FALSE)
#endif

#include "PluginHostProcess.hpp"
#include "PluginIpcProtocol.hpp"

#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

#include <boost/filesystem.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/system/error_code.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Slic3r::plugin_ipc {
namespace {

using CreateAppContainerProfile_fn                 = HRESULT(WINAPI*)(PCWSTR, PCWSTR, PCWSTR, PSID_AND_ATTRIBUTES, DWORD, PSID*);
using DeriveAppContainerSidFromAppContainerName_fn = HRESULT(WINAPI*)(PCWSTR, PSID*);
using DeriveCapabilitySidsFromName_fn              = BOOL(WINAPI*)(LPCWSTR, PSID**, DWORD*, PSID**, DWORD*);
using DeleteAppContainerProfile_fn                 = HRESULT(WINAPI*)(PCWSTR);
using GetAppContainerFolderPath_fn                 = HRESULT(WINAPI*)(PCWSTR, PWSTR*);

CreateAppContainerProfile_fn                 p_CreateProfile = nullptr;
DeriveAppContainerSidFromAppContainerName_fn p_DeriveSid     = nullptr;
DeriveCapabilitySidsFromName_fn              p_DeriveCaps    = nullptr;
DeleteAppContainerProfile_fn                 p_DeleteProfile = nullptr;
GetAppContainerFolderPath_fn                 p_GetAcFolder   = nullptr;
bool                                         g_resolved      = false;
bool                                         g_apis_ok       = false;
std::atomic<bool>                            g_test_only_plugin_keys{false}; // test harness: honour test. → EdgeSlicer.t.*

void resolve_apis()
{
    if (g_resolved)
        return;
    g_resolved      = true;
    HMODULE userenv = ::LoadLibraryW(L"userenv.dll");
    HMODULE kernel  = ::GetModuleHandleW(L"kernel32.dll");
    if (userenv) {
        p_CreateProfile = reinterpret_cast<CreateAppContainerProfile_fn>(::GetProcAddress(userenv, "CreateAppContainerProfile"));
        p_DeriveSid     = reinterpret_cast<DeriveAppContainerSidFromAppContainerName_fn>(
            ::GetProcAddress(userenv, "DeriveAppContainerSidFromAppContainerName"));
        p_DeleteProfile = reinterpret_cast<DeleteAppContainerProfile_fn>(::GetProcAddress(userenv, "DeleteAppContainerProfile"));
        p_GetAcFolder   = reinterpret_cast<GetAppContainerFolderPath_fn>(::GetProcAddress(userenv, "GetAppContainerFolderPath"));
    }
    // DeriveCapabilitySidsFromName lives in KernelBase.dll (securitybaseapi.h); kernel32.dll does
    // not export it, so looking only there left every helper without its network capabilities.
    if (HMODULE kernelbase = ::GetModuleHandleW(L"kernelbase.dll"))
        p_DeriveCaps = reinterpret_cast<DeriveCapabilitySidsFromName_fn>(::GetProcAddress(kernelbase, "DeriveCapabilitySidsFromName"));
    if (!p_DeriveCaps && kernel)
        p_DeriveCaps = reinterpret_cast<DeriveCapabilitySidsFromName_fn>(::GetProcAddress(kernel, "DeriveCapabilitySidsFromName"));
    if (!p_DeriveCaps)
        BOOST_LOG_TRIVIAL(warning) << "AppContainer: DeriveCapabilitySidsFromName not found; plugin helpers get no network capability";
    g_apis_ok = p_CreateProfile && p_DeriveSid;
}

bool plugin_key_is_test_only(const std::string& plugin_key)
{
    // Production never sets this; a real plugin keyed test.* hashes to EdgeSlicer.ph.*.
    if (!g_test_only_plugin_keys.load(std::memory_order_acquire))
        return false;
    return plugin_key.size() >= 5 && plugin_key.compare(0, 5, "test.") == 0;
}

// Test-only keys (`test.…`, only when the test harness enables the hook) use a distinct moniker
// prefix so they cannot collide with a shipping `EdgeSlicer.ph.*` profile.
constexpr const wchar_t* k_profile_prefix      = L"EdgeSlicer.ph.";
constexpr const wchar_t* k_test_profile_prefix = L"EdgeSlicer.t.";

// Windows derives the AppContainer SID from the profile name, and every file grant goes to that SID:
// two plugins with one name would have each other's grants. So the name is a cryptographic digest of
// the plugin key. CreateAppContainerProfile allows 64 characters, of which the longer prefix takes 14;
// all 64 hex digits of SHA-256 do not fit. 48 digits (192 bits) do, and leave no practical way to find
// two keys with one name (about 2^96 tries).
constexpr size_t k_profile_digest_hex = 48;
// Names up to December 2026 were a 64-bit FNV-1a hash of the key: see legacy_profile_name().
constexpr size_t k_legacy_profile_digest_hex = 16;

const wchar_t* profile_prefix(const std::string& plugin_key)
{
    return plugin_key_is_test_only(plugin_key) ? k_test_profile_prefix : k_profile_prefix;
}

std::wstring win_path_key(const boost::filesystem::path& path);

// One spelling for one folder, whatever short name, letter case, link or drive substitution leads to it:
// the name Windows itself gives the open folder. The part that does not exist yet is added as written.
std::wstring folder_identity(const std::string& folder)
{
    namespace fs = boost::filesystem;
    if (folder.empty())
        return {};
    boost::system::error_code ec;
    fs::path                  existing = fs::absolute(fs::path(boost::nowide::widen(folder)), ec).lexically_normal();
    if (ec)
        return win_path_key(folder);
    fs::path missing;
    for (;;) {
        HANDLE h = ::CreateFileW(existing.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            std::wstring name(32768, L'\0');
            const DWORD  n = ::GetFinalPathNameByHandleW(h, name.data(), static_cast<DWORD>(name.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            ::CloseHandle(h);
            if (n == 0 || n >= name.size())
                break;
            name.resize(n);
            while (!name.empty() && name.back() == L'\\')
                name.pop_back();
            for (const fs::path& part : missing) {
                name += L'\\';
                name += part.wstring();
            }
            return name;
        }
        if (existing.relative_path().empty())
            break;
        const fs::path last = existing.filename();
        if (!last.empty() && last != ".")
            missing = missing.empty() ? last : last / missing;
        existing = existing.parent_path();
    }
    return win_path_key(folder);
}

// The profile of one plugin in one data folder. The package SID comes from this name alone, and what a
// SID may open is what its grants say, so each data folder has SIDs of its own: closing one EdgeSlicer
// cannot take back what another one uses, and a plugin's helper cannot read the storage that the same
// plugin (or one that claims its key) has in another data folder. `slot` tells apart EdgeSlicers that
// have the same data folder open at the same time: 0 for the first, 1 for the second (pick_profile).
// Empty when SHA-256 is not available: the caller must refuse, not fall back to anything weaker.
std::wstring profile_name(const std::string& plugin_key, const std::string& data_dir, unsigned slot = 0)
{
    // The length first, so no folder name and key together read as another folder name and key.
    const std::string folder = boost::nowide::narrow(folder_identity(data_dir));
    const std::string text   = "2|" + std::to_string(folder.size()) + "|" + folder + "|" + std::to_string(slot) + "|" + plugin_key;
    const std::string digest = plugin_trust::sha256_hex(reinterpret_cast<const unsigned char*>(text.data()), text.size());
    if (digest.size() < k_profile_digest_hex)
        return {};
    return profile_prefix(plugin_key) + boost::nowide::widen(digest.substr(0, k_profile_digest_hex));
}

// The name an earlier version gave this plugin's profile. For tests only: two keys with one FNV-1a hash
// are easy to make, so no helper may be started under such a name.
std::wstring legacy_profile_name(const std::string& plugin_key)
{
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : plugin_key) {
        hash ^= static_cast<std::uint64_t>(c);
        hash *= 1099511628211ull;
    }
    wchar_t digits[k_legacy_profile_digest_hex + 1];
    swprintf(digits, std::size(digits), L"%016llx", static_cast<unsigned long long>(hash));
    return std::wstring(profile_prefix(plugin_key)) + digits;
}

// Low IL (S-1-16-4096) + no-write-up. AppContainer hosts run at low integrity; a medium
// object with only a DACL still denies GENERIC_WRITE (ERROR_ACCESS_DENIED / no-write-up).
std::string win32_error_text(DWORD err)
{
    wchar_t*    buf = nullptr;
    const DWORD n   = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                       err, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::string text;
    if (n > 0 && buf != nullptr) {
        text = boost::nowide::narrow(buf);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
            text.pop_back();
        ::LocalFree(buf);
    }
    return text;
}

void log_win32_failure(const char* what, const std::string& path, DWORD rc)
{
    BOOST_LOG_TRIVIAL(error) << "AppContainer " << what << " failed for " << path << " (" << rc << " " << win32_error_text(rc) << ")";
}

bool label_low_integrity(const std::string& path)
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"S:(ML;;NW;;;LW)", SDDL_REVISION_1, &sd, nullptr) || sd == nullptr) {
        BOOST_LOG_TRIVIAL(error) << "AppContainer low-IL SDDL convert failed for " << path;
        return false;
    }
    BOOL  present = FALSE, defaulted = FALSE;
    PACL  sacl = nullptr;
    DWORD rc   = ERROR_INVALID_PARAMETER;
    if (::GetSecurityDescriptorSacl(sd, &present, &sacl, &defaulted) && present && sacl != nullptr) {
        const std::wstring wide = boost::nowide::widen(path);
        rc = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr,
                                     nullptr, sacl);
    }
    ::LocalFree(sd);
    if (rc != ERROR_SUCCESS)
        log_win32_failure("low-IL label", path, rc);
    return rc == ERROR_SUCCESS;
}

// Subfolder grants: inheritable GENERIC_READ|EXECUTE (plus write/delete when write=true).
// data_dir itself: non-inherited FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE so
// GetFileAttributes/status() on the folder succeeds without FILE_LIST_DIRECTORY.
constexpr DWORD k_acl_ro            = GENERIC_READ | GENERIC_EXECUTE;
constexpr DWORD k_acl_rw            = GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | DELETE;
constexpr DWORD k_acl_inherit       = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
constexpr DWORD k_data_dir_traverse = FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE;
// An ACL step at or over this is logged as a warning (the owner's log keeps warnings only).
constexpr long long k_slow_acl_step_ms = 250;

bool acl_target_already_gone(DWORD rc) { return rc == ERROR_FILE_NOT_FOUND || rc == ERROR_PATH_NOT_FOUND; }

// ---- One DACL edit at a time on this PC --------------------------------------------------------
// Every grant and revoke reads a DACL, changes it and writes it back, and the write of an inheritable
// ACE then rewrites every entry below the folder. The install folder, python, resources and folders
// the user granted are shared by every EdgeSlicer, whatever its data folder: without a lock one of them
// writes back a list (or walks the tree with one) that lacks the ACE another has just added, and that
// one's helper cannot start (0xC0000022). One name for all folders, because the trees nest: a grant on
// the install folder also rewrites python/ below it.
//
// Order: the journal lock (JournalFileLock), then this one. Nothing takes the journal lock while it
// holds this one. It is held for one edit (read, write and the walk), never for a whole session.
constexpr const wchar_t* k_acl_edit_mutex = L"Global\\EdgeSlicer.plugin_acl_edit";
// SYNCHRONIZE | MUTEX_MODIFY_STATE for signed-in users: the elevated installer, a normal user and a
// second Windows session share it. An AppContainer needs an ACE for its package, a capability or ALL
// APPLICATION PACKAGES as well, and there is none; the label also keeps other low-integrity code out.
constexpr const wchar_t* k_acl_edit_mutex_sddl = L"D:P(A;;0x100001;;;AU)(A;;0x1f0001;;;SY)(A;;0x1f0001;;;BA)S:(ML;;NWNRNX;;;ME)";

// How long one operation may wait for other EdgeSlicers in all, however many folders it edits (its own
// work on them does not count). A helper start that runs out of it is refused; a close or sweep leaves
// the rest to the journal. A sweep of its own may have hundreds of folders to do, so there the limit is
// for each wait: many short ones for a busy EdgeSlicer are fine, one that hangs still ends the sweep.
constexpr DWORD    k_acl_wait_start_ms     = 15000;
constexpr DWORD    k_acl_wait_close_ms     = 5000;
constexpr DWORD    k_acl_wait_installer_ms = 30000;
std::atomic<DWORD> g_acl_wait_for_testing_ms{0}; // 0 = the limits above

struct AclWaitBudget
{
    static thread_local AclWaitBudget* s_current;

    AclWaitBudget* const outer; // a budget inside another one (the sweep of a helper start) spends the outer one
    DWORD                limit_ms;
    const bool           each_wait; // the limit is for one wait, not for all of them together
    long long            waited_ms = 0;
    bool                 timed_out = false;

    explicit AclWaitBudget(DWORD ms, bool each = false) : outer(s_current), limit_ms(ms), each_wait(each)
    {
        if (const DWORD test_ms = g_acl_wait_for_testing_ms.load(std::memory_order_acquire))
            limit_ms = test_ms;
        if (outer == nullptr)
            s_current = this;
    }
    ~AclWaitBudget()
    {
        if (outer == nullptr)
            s_current = nullptr;
    }
    AclWaitBudget(const AclWaitBudget&)            = delete;
    AclWaitBudget& operator=(const AclWaitBudget&) = delete;

    DWORD left_ms() const { return waited_ms < limit_ms ? static_cast<DWORD>(limit_ms - waited_ms) : 0; }
};
thread_local AclWaitBudget* AclWaitBudget::s_current = nullptr;

bool acl_wait_timed_out() { return AclWaitBudget::s_current != nullptr && AclWaitBudget::s_current->timed_out; }

// Waits within the current budget. An abandoned lock (its owner died) is ours: every edit starts by
// reading the current DACL, and the journal lists what the dead one granted.
bool wait_for_acl_lock(HANDLE mutex, const char* what)
{
    AclWaitBudget  fallback(k_acl_wait_close_ms); // for an edit outside a start, close, sweep or install
    AclWaitBudget& budget = *AclWaitBudget::s_current;
    const auto     start  = std::chrono::steady_clock::now();
    const DWORD    wait   = ::WaitForSingleObject(mutex, budget.left_ms());
    const DWORD    err    = wait == WAIT_FAILED ? ::GetLastError() : ERROR_SUCCESS;
    const auto     ms     = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    budget.waited_ms += ms;
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
        if (wait == WAIT_ABANDONED)
            BOOST_LOG_TRIVIAL(warning) << "AppContainer " << what << " lock: the EdgeSlicer that held it ended without releasing it";
        if (ms >= k_slow_acl_step_ms)
            BOOST_LOG_TRIVIAL(warning) << "AppContainer " << what << " lock: waited " << ms << " ms for another EdgeSlicer";
        if (budget.each_wait)
            budget.waited_ms = 0;
        return true;
    }
    if (wait == WAIT_TIMEOUT) {
        if (!budget.timed_out) // once per operation
            BOOST_LOG_TRIVIAL(error) << "AppContainer " << what << " lock: another EdgeSlicer still holds it after " << budget.limit_ms << " ms";
        budget.timed_out = true;
    } else {
        BOOST_LOG_TRIVIAL(error) << "AppContainer " << what << " lock: wait failed (" << err << " " << win32_error_text(err) << ")";
    }
    return false;
}

std::mutex   g_acl_edit_mutex_guard;
std::wstring g_acl_edit_mutex_name = k_acl_edit_mutex; // changed by tests only

// Opened once and kept for the life of the process.
HANDLE acl_edit_mutex()
{
    static HANDLE               s_handle = nullptr;
    static std::wstring         s_name;
    std::lock_guard<std::mutex> lock(g_acl_edit_mutex_guard);
    if (s_handle != nullptr && s_name == g_acl_edit_mutex_name)
        return s_handle;
    if (s_handle != nullptr)
        ::CloseHandle(s_handle);
    s_handle = nullptr;
    s_name   = g_acl_edit_mutex_name;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(k_acl_edit_mutex_sddl, SDDL_REVISION_1, &sd, nullptr) || sd == nullptr) {
        log_win32_failure("edit lock security descriptor", "", ::GetLastError());
        return nullptr;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength              = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    s_handle                = ::CreateMutexExW(&sa, s_name.c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE);
    const DWORD err         = ::GetLastError();
    ::LocalFree(sd);
    if (s_handle == nullptr)
        log_win32_failure("edit lock", "all plugin folders", err);
    return s_handle;
}

struct AclEditLock
{
    HANDLE mutex  = nullptr;
    bool   locked = false;

    AclEditLock() : mutex(acl_edit_mutex()) { locked = mutex != nullptr && wait_for_acl_lock(mutex, "folder permission"); }
    ~AclEditLock()
    {
        if (locked)
            ::ReleaseMutex(mutex);
    }
    AclEditLock(const AclEditLock&)            = delete;
    AclEditLock& operator=(const AclEditLock&) = delete;

    bool ok() const { return locked; }
};

// How many EdgeSlicers can run one plugin from one data folder at the same time.
constexpr unsigned k_max_profile_slots = 8;

bool apply_dir_acl(PSID sid, const std::string& path, DWORD permissions, DWORD inheritance, ACCESS_MODE mode)
{
    if (path.empty() || sid == nullptr)
        return true;
    const std::wstring wide = boost::nowide::widen(path);
    EXPLICIT_ACCESSW   ea{};
    ea.grfAccessPermissions = permissions;
    ea.grfAccessMode        = mode;
    // One SetNamedSecurityInfoW. An inheritable ACE does propagate to existing
    // children (that is the grant). Do not SET then immediately REVOKE — that was
    // the redundant second walk. Grants live until close_win_appcontainer.
    // SetEntriesInAclW below appends this package-SID ACE onto the existing DACL.
    // Write grants also stamp an inheritable user/SYSTEM ACE (see apply_owner_aces)
    // without replacing existing explicit ACEs and without propagating to pre-grant
    // children. REVOKE_ACCESS uses the same Trustee / permissions / inheritance as SET
    // so only that ACE is removed.
    ea.grfInheritance      = inheritance;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName   = static_cast<LPWSTR>(sid);

    const AclEditLock lock;
    if (!lock.ok())
        return false;
    PACL                 prev = nullptr;
    PACL                 neu  = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    const DWORD get_rc = ::GetNamedSecurityInfoW(wide.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &prev, nullptr,
                                                 &sd);
    if (get_rc != ERROR_SUCCESS) {
        if (mode == REVOKE_ACCESS && acl_target_already_gone(get_rc))
            return true;
        log_win32_failure(mode == REVOKE_ACCESS ? "ACL read (revoke)" : "ACL read (grant)", path, get_rc);
        return false;
    }
    const DWORD acl_rc = ::SetEntriesInAclW(1, &ea, prev, &neu);
    if (acl_rc != ERROR_SUCCESS) {
        log_win32_failure(mode == REVOKE_ACCESS ? "ACL SetEntries (revoke)" : "ACL SetEntries (grant)", path, acl_rc);
        if (sd)
            ::LocalFree(sd);
        return false;
    }
    const DWORD rc = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                             neu, nullptr);
    ::LocalFree(neu);
    if (sd)
        ::LocalFree(sd);
    if (rc != ERROR_SUCCESS) {
        if (mode == REVOKE_ACCESS && acl_target_already_gone(rc))
            return true;
        log_win32_failure(mode == REVOKE_ACCESS ? "ACL revoke" : "ACL grant", path, rc);
        return false;
    }
    return true;
}

bool token_user_sid(std::vector<BYTE>& buf, PSID& sid)
{
    sid            = nullptr;
    HANDLE token   = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }
    buf.resize(needed);
    if (!::GetTokenInformation(token, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &needed)) {
        const DWORD err = ::GetLastError();
        ::CloseHandle(token);
        ::SetLastError(err);
        return false;
    }
    ::CloseHandle(token);
    sid = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
    return sid != nullptr;
}

// User + SYSTEM GENERIC_READ|WRITE|EXECUTE|DELETE. GRANT_ACCESS keeps an existing
// FILE_ALL_ACCESS ACE (WRITE_OWNER is required to Low-label a user fs_readwrite
// root). SetSecurityInfo so an inheritable stamp does not propagate to pre-grant
// children; new helper-created files still inherit from the parent.
bool apply_owner_aces(const std::string& path, DWORD inheritance)
{
    if (path.empty())
        return true;
    std::vector<BYTE> user_buf;
    PSID              user = nullptr;
    if (!token_user_sid(user_buf, user)) {
        log_win32_failure("owner ACE TokenUser", path, ::GetLastError());
        return false;
    }
    PSID system = nullptr;
    if (!::ConvertStringSidToSidW(L"S-1-5-18", &system) || system == nullptr) {
        log_win32_failure("owner ACE SYSTEM SID", path, ::GetLastError());
        return false;
    }
    // Inherit-only on write roots: a separate OI/CI ACE so GRANT_ACCESS cannot
    // merge with (and change) the folder's own FILE_ALL_ACCESS ACE.
    if ((inheritance & (CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE)) != 0)
        inheritance |= INHERIT_ONLY_ACE;
    EXPLICIT_ACCESSW ea[2]{};
    auto             fill = [&](DWORD i, PSID s, TRUSTEE_TYPE type) {
        ea[i].grfAccessPermissions = k_acl_rw;
        ea[i].grfAccessMode        = GRANT_ACCESS;
        ea[i].grfInheritance       = inheritance;
        ea[i].Trustee.TrusteeForm  = TRUSTEE_IS_SID;
        ea[i].Trustee.TrusteeType  = type;
        ea[i].Trustee.ptstrName    = static_cast<LPWSTR>(s);
    };
    fill(0, user, TRUSTEE_IS_USER);
    fill(1, system, TRUSTEE_IS_WELL_KNOWN_GROUP);

    const AclEditLock lock;
    if (!lock.ok()) {
        ::LocalFree(system);
        return false;
    }
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 prev = nullptr;
    PACL                 neu  = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    const DWORD get_rc = ::GetNamedSecurityInfoW(wide.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &prev, nullptr,
                                                 &sd);
    if (get_rc != ERROR_SUCCESS) {
        ::LocalFree(system);
        log_win32_failure("owner ACE read", path, get_rc);
        return false;
    }
    const DWORD acl_rc = ::SetEntriesInAclW(2, ea, prev, &neu);
    DWORD       rc     = acl_rc;
    if (acl_rc == ERROR_SUCCESS && neu != nullptr) {
        HANDLE h = ::CreateFileW(wide.c_str(), READ_CONTROL | WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            rc = ::GetLastError();
            log_win32_failure("owner ACE open", path, rc);
        } else {
            rc = ::SetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, neu, nullptr);
            ::CloseHandle(h);
            if (rc != ERROR_SUCCESS)
                log_win32_failure("owner ACE grant", path, rc);
        }
        ::LocalFree(neu);
    }
    if (sd)
        ::LocalFree(sd);
    ::LocalFree(system);
    return rc == ERROR_SUCCESS;
}

std::wstring capture_dacl_sddl(const std::string& path)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                nullptr, &sd) != ERROR_SUCCESS ||
        sd == nullptr)
        return {};
    LPWSTR sddl = nullptr;
    if (!::ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sddl, nullptr) ||
        sddl == nullptr) {
        ::LocalFree(sd);
        return {};
    }
    std::wstring out = sddl;
    ::LocalFree(sddl);
    ::LocalFree(sd);
    return out;
}

// Takes the inheritable owner entries (apply_owner_aces) off a folder again. Only those: whatever else
// changed in the permissions since `sddl` was taken stays, another EdgeSlicer's or program's entry too.
// They are the explicit inherit-only entries of the user and SYSTEM; the ones `sddl` had come back.
bool restore_dacl_sddl(const std::string& path, const std::wstring& sddl)
{
    if (path.empty() || sddl.empty())
        return true;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) || sd == nullptr) {
        BOOST_LOG_TRIVIAL(error) << "AppContainer DACL SDDL convert failed for " << path;
        return false;
    }
    BOOL  present = FALSE, defaulted = FALSE;
    PACL  dacl = nullptr;
    if (!::GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted)) {
        const DWORD err = ::GetLastError();
        ::LocalFree(sd);
        log_win32_failure("DACL restore GetSecurityDescriptorDacl", path, err);
        return false;
    }
    std::vector<BYTE> user_buf;
    PSID              user = nullptr;
    if (!token_user_sid(user_buf, user)) {
        const DWORD err = ::GetLastError();
        ::LocalFree(sd);
        log_win32_failure("DACL restore TokenUser", path, err);
        return false;
    }
    using Ace = std::vector<BYTE>;
    const auto aces_of = [](PACL acl) {
        std::vector<Ace>     out;
        ACL_SIZE_INFORMATION info{};
        if (acl != nullptr && ::GetAclInformation(acl, &info, sizeof(info), AclSizeInformation))
            for (DWORD i = 0; i < info.AceCount; ++i) {
                LPVOID ace = nullptr;
                if (::GetAce(acl, i, &ace) && ace != nullptr) {
                    const BYTE* bytes = static_cast<const BYTE*>(ace);
                    out.emplace_back(bytes, bytes + static_cast<const ACE_HEADER*>(ace)->AceSize);
                }
            }
        return out;
    };
    const auto is_owner_entry = [user](const Ace& ace) {
        const auto* header = reinterpret_cast<const ACE_HEADER*>(ace.data());
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE || (header->AceFlags & INHERITED_ACE) != 0 || (header->AceFlags & INHERIT_ONLY_ACE) == 0)
            return false;
        PSID sid = const_cast<DWORD*>(&reinterpret_cast<const ACCESS_ALLOWED_ACE*>(ace.data())->SidStart);
        return ::EqualSid(sid, user) || ::IsWellKnownSid(sid, WinLocalSystemSid);
    };

    const AclEditLock lock;
    if (!lock.ok()) {
        ::LocalFree(sd);
        return false;
    }
    const std::wstring wide = boost::nowide::widen(path);
    HANDLE h = ::CreateFileW(wide.c_str(), READ_CONTROL | WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    DWORD rc = ERROR_SUCCESS;
    if (h == INVALID_HANDLE_VALUE) {
        rc = ::GetLastError();
    } else {
        PACL                 next    = present ? dacl : nullptr; // no DACL before: as it was
        PACL                 current = nullptr;
        PSECURITY_DESCRIPTOR now     = nullptr;
        std::vector<BYTE>    merged;
        if (next != nullptr)
            rc = ::GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &current, nullptr, &now);
        if (rc == ERROR_SUCCESS && next != nullptr && current != nullptr) {
            std::vector<Ace> before = aces_of(dacl);
            std::vector<Ace> after  = aces_of(current);
            after.erase(std::remove_if(after.begin(), after.end(), is_owner_entry), after.end());
            const auto inherited = std::find_if(after.begin(), after.end(), [](const Ace& ace) {
                return (reinterpret_cast<const ACE_HEADER*>(ace.data())->AceFlags & INHERITED_ACE) != 0;
            });
            std::vector<Ace> own;
            std::copy_if(before.begin(), before.end(), std::back_inserter(own), is_owner_entry);
            after.insert(inherited, own.begin(), own.end());
            std::vector<Ace> a = before, b = after;
            std::sort(a.begin(), a.end());
            std::sort(b.begin(), b.end());
            if (a != b) { // the same entries: `sddl` itself, so their order is the old one too
                size_t size = sizeof(ACL);
                for (const Ace& ace : after)
                    size += ace.size();
                merged.resize((size + 3) & ~size_t(3));
                next = reinterpret_cast<PACL>(merged.data());
                const DWORD revision = current->AclRevision;
                if (size > 0xffff || !::InitializeAcl(next, static_cast<DWORD>(merged.size()), revision))
                    rc = ERROR_INVALID_ACL;
                for (size_t i = 0; rc == ERROR_SUCCESS && i < after.size(); ++i)
                    if (!::AddAce(next, revision, MAXDWORD, after[i].data(), static_cast<DWORD>(after[i].size())))
                        rc = ::GetLastError();
            }
        }
        // SetSecurityInfo does not propagate to children, so pre-grant DACLs stay put.
        // The protected bit is unchanged: grant/owner stamps never pass UNPROTECTED.
        if (rc == ERROR_SUCCESS)
            rc = ::SetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, next, nullptr);
        if (now)
            ::LocalFree(now);
        ::CloseHandle(h);
    }
    ::LocalFree(sd);
    if (rc != ERROR_SUCCESS) {
        if (acl_target_already_gone(rc))
            return true;
        log_win32_failure("DACL restore", path, rc);
        return false;
    }
    return true;
}

struct DirGrant
{
    std::string  path;
    DWORD        permissions = 0;
    DWORD        inheritance = 0;
    bool         write       = false;
    bool         low_label   = false;
    bool         existing    = false; // package-SID ACE already present; journaled so sweep can drop it
    std::wstring original_label;      // LABEL_SECURITY_INFORMATION SDDL; empty = no ML ACE
    bool         owner_inherit = false;
    std::wstring original_dacl; // DACL SDDL captured before the inheritable owner ACE
    // The plugin's own storage folder: its entries keep the Low label at revoke (SandboxPath::own_storage).
    bool         keep_low_children = false;
};

struct JournalSession
{
    std::string           package_sid;
    std::string           profile_name;
    std::string           data_dir;
    std::string           python_home;
    std::string           helper_dir;
    std::string           resources_dir;
    std::uint64_t         granted_at  = 0; // FILETIME 100ns; earliest stamp for this SID/session
    std::uint32_t         owner_pid   = 0;
    std::uint64_t         owner_start = 0; // FILETIME of the owning Edge process
    std::vector<DirGrant> grants;
};

struct WinState
{
    PSID                         sid     = nullptr;
    // Network capability SIDs (internetClient, privateNetworkClientServer), LocalFree'd on release.
    std::vector<PSID>               cap_sids;
    std::vector<SID_AND_ATTRIBUTES> cap_attrs;
    PSID                         folder_cap = nullptr; // data_folder_runtime_sid() of the session's data folder
    SECURITY_CAPABILITIES        caps{};
    LPPROC_THREAD_ATTRIBUTE_LIST attr_list = nullptr;
    SECURITY_ATTRIBUTES          pipe_sa{};
    PSECURITY_DESCRIPTOR         pipe_sd  = nullptr;
    PACL                         pipe_acl = nullptr;
    std::vector<DirGrant>        grants;
    std::wstring                 profile_name;
    boost::filesystem::path      journal_path; // pinned at grant time; never re-read from global data_dir()
    std::string                  session_data_dir;
    std::string                  session_python_home;
    std::string                  session_helper_dir;
    std::string                  session_resources_dir;
    std::uint64_t                granted_at  = 0;
    std::uint32_t                owner_pid   = 0;
    std::uint64_t                owner_start = 0;
    bool                         ready       = false;
};

std::vector<std::string>        g_known_journal_data_dirs;
// Plugin key -> profile names for which CreateAppContainerProfile succeeded (not ALREADY_EXISTS). The names,
// not the key alone: the current data folder may be another one by the time they are deleted.
std::unordered_map<std::string, std::vector<std::wstring>> g_created_profiles;
std::wstring                                               g_profile_in_use; // of the last session opened
std::mutex                                                 g_created_profiles_guard;
// Package SIDs whose close left grants in the journal. This process still runs, so a sweep would take
// their sessions for live ones; with this it finishes them.
std::unordered_set<std::string> g_unrevoked_sids;

// The profiles this process's running helpers have, each with a named event that exists as long as one of
// them runs. A parked helper has no grants, so no journal entry says that its profile is taken; other
// EdgeSlicers look for the event. The helper has a handle to it as well (one that allows nothing), so
// Windows removes the event when both processes are gone, whichever ends first.
struct HeldProfile
{
    HANDLE event   = nullptr;
    int    helpers = 0;
};
std::unordered_map<std::wstring, HeldProfile> g_held_profiles;
std::mutex                                    g_held_profiles_guard;

std::wstring held_profile_event_name(const std::wstring& profile) { return L"Global\\" + profile + L".held"; }

bool other_edgeslicer_holds(const std::wstring& profile)
{
    std::lock_guard<std::mutex> lock(g_held_profiles_guard);
    if (g_held_profiles.count(profile) != 0)
        return false;
    const std::wstring name  = held_profile_event_name(profile);
    const HANDLE       event = ::OpenEventW(SYNCHRONIZE, FALSE, name.c_str());
    if (event == nullptr)
        return ::GetLastError() != ERROR_FILE_NOT_FOUND; // it is there, only not open to this user
    ::CloseHandle(event);
    return true;
}

WinState     g_win;
// Folders the user granted for writing that this start could not open to the helper (sandbox_ungranted_folders).
std::vector<std::string> g_ungranted_folders;
std::wstring g_last_package_sid; // last prepare SID; not cleared on close (tests)
bool         g_low_label_used_copy_replace = false;

std::wstring win_path_key(const boost::filesystem::path& path);

// Parent-only journal. Sibling of the helper-writable {data_dir}/plugin_host log dir so
// AppContainer grants (inheritable RW on plugin_host) cannot reach it. The data_dir is
// spec.data_dir at grant time (fallback: Slic3r::data_dir()), then stored on the session.
boost::filesystem::path acl_journal_path_for(const std::string& data_dir)
{
    if (data_dir.empty())
        return {};
    return boost::filesystem::path(data_dir) / "plugin_host_acl" / "acl_journal.json";
}

std::string journal_data_dir_from_spec(const SandboxSpec& spec) { return !spec.data_dir.empty() ? spec.data_dir : Slic3r::data_dir(); }

void remember_journal_data_dir(const std::string& data_dir)
{
    if (data_dir.empty())
        return;
    const std::wstring key = win_path_key(data_dir);
    for (const std::string& existing : g_known_journal_data_dirs) {
        if (win_path_key(existing) == key)
            return;
    }
    g_known_journal_data_dirs.push_back(data_dir);
}

boost::filesystem::path helper_writable_legacy_journal_path_for(const std::string& data_dir)
{
    if (data_dir.empty())
        return {};
    return boost::filesystem::path(data_dir) / "plugin_host" / "acl_journal.json";
}

void delete_helper_writable_legacy_journal_for(const std::string& data_dir)
{
    const auto path = helper_writable_legacy_journal_path_for(data_dir);
    if (path.empty())
        return;
    boost::system::error_code ec;
    boost::filesystem::remove(path, ec);
}

std::string data_dir_from_journal_path(const boost::filesystem::path& journal)
{
    if (journal.empty() || journal.parent_path().empty())
        return {};
    return journal.parent_path().parent_path().string();
}

std::wstring sid_to_string(PSID sid)
{
    if (sid == nullptr || !::IsValidSid(sid))
        return {};
    LPWSTR str = nullptr;
    if (!::ConvertSidToStringSidW(sid, &str) || str == nullptr)
        return {};
    std::wstring out = str;
    ::LocalFree(str);
    return out;
}

bool process_is_appcontainer()
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD      is_ac = 0;
    DWORD      n     = sizeof(is_ac);
    const BOOL ok    = ::GetTokenInformation(token, TokenIsAppContainer, &is_ac, n, &n);
    ::CloseHandle(token);
    return ok && is_ac != 0;
}

// Journal / grant / sweep run only in the parent/broker. The helper links this TU via
// libslic3r_gui; these predicates keep that path from executing (and TokenIsAppContainer
// is a kernel fact a plugin cannot unset).
bool parent_acl_ops_allowed() { return !in_child_process() && !process_is_appcontainer(); }

std::wstring win_path_key(const boost::filesystem::path& path)
{
    boost::system::error_code ec;
    boost::filesystem::path   canon = boost::filesystem::weakly_canonical(path, ec);
    if (ec || canon.empty())
        canon = boost::filesystem::absolute(path, ec).lexically_normal();
    std::wstring out = canon.wstring();
    for (wchar_t& c : out) {
        if (c == L'/')
            c = L'\\';
        c = static_cast<wchar_t>(::towlower(c));
    }
    while (out.size() > 1 && out.back() == L'\\')
        out.pop_back();
    return out;
}

bool path_is_under_root(const boost::filesystem::path& candidate, const boost::filesystem::path& root)
{
    if (candidate.empty() || root.empty())
        return false;
    const std::wstring c = win_path_key(candidate);
    const std::wstring r = win_path_key(root);
    if (c.empty() || r.empty())
        return false;
    if (c == r)
        return true;
    return c.size() > r.size() && c.compare(0, r.size(), r) == 0 && c[r.size()] == L'\\';
}

std::vector<boost::filesystem::path> known_sandbox_roots()
{
    std::vector<boost::filesystem::path> roots;
    auto                                 add = [&](const std::string& path) {
        if (path.empty())
            return;
        const boost::filesystem::path p(path);
        for (const auto& existing : roots) {
            if (path_is_under_root(p, existing) && win_path_key(p) == win_path_key(existing))
                return;
        }
        roots.push_back(p);
    };
    for (const std::string& path : parent_sandbox_known_roots())
        add(path);
    for (const std::string& path : g_known_journal_data_dirs)
        add(path);
    wchar_t     tmp[MAX_PATH] = {};
    const DWORD n             = ::GetTempPathW(MAX_PATH, tmp);
    if (n > 0 && n < MAX_PATH)
        add(boost::nowide::narrow(tmp));
    boost::system::error_code ec;
    const auto                boost_tmp = boost::filesystem::temp_directory_path(ec);
    if (!ec)
        add(boost_tmp.string());
    return roots;
}

bool path_in_known_root(const std::string& path)
{
    if (path.empty())
        return false;
    const boost::filesystem::path candidate(path);
    for (const auto& root : known_sandbox_roots()) {
        if (path_is_under_root(candidate, root))
            return true;
    }
    return false;
}

bool path_is_acl_journal_tree(const std::string& path)
{
    if (path.empty())
        return false;
    auto under_journal = [&](const boost::filesystem::path& journal) {
        return !journal.empty() && path_is_under_root(path, journal.parent_path());
    };
    if (under_journal(g_win.journal_path))
        return true;
    if (under_journal(acl_journal_path_for(Slic3r::data_dir())))
        return true;
    for (const std::string& dir : g_known_journal_data_dirs) {
        if (under_journal(acl_journal_path_for(dir)))
            return true;
    }
    return false;
}

// Every AppContainer profile of this user has a key named after its SID here, with its name in "Moniker".
constexpr const wchar_t* k_appcontainer_mappings =
    L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppContainer\\Mappings";

// A name profile_name() or legacy_profile_name() could have made. The old form stays accepted, so that
// grants an earlier version left in the journal are still revoked and its profiles still deleted.
bool is_edgeslicer_profile_name(const std::wstring& name)
{
    auto matches = [&](const wchar_t* prefix) {
        const size_t prefix_n = std::wcslen(prefix);
        if (name.size() != prefix_n + k_profile_digest_hex && name.size() != prefix_n + k_legacy_profile_digest_hex)
            return false;
        if (::_wcsnicmp(name.c_str(), prefix, prefix_n) != 0)
            return false;
        for (size_t i = prefix_n; i < name.size(); ++i) {
            const wchar_t c   = name[i];
            const bool    hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
            if (!hex)
                return false;
        }
        return true;
    };
    return matches(k_profile_prefix) || matches(k_test_profile_prefix);
}

bool sid_is_well_known_appcontainer_group(const std::string& sid) { return sid == "S-1-15-2-1" || sid == "S-1-15-2-2"; }

bool session_sid_allowed(const JournalSession& session)
{
    if (session.package_sid.empty() || session.profile_name.empty() || sid_is_well_known_appcontainer_group(session.package_sid))
        return false;
    const std::wstring name = boost::nowide::widen(session.profile_name);
    if (!is_edgeslicer_profile_name(name) || p_DeriveSid == nullptr)
        return false;
    PSID derived = nullptr;
    if (FAILED(p_DeriveSid(name.c_str(), &derived)) || derived == nullptr)
        return false;
    const std::wstring got = sid_to_string(derived);
    ::FreeSid(derived);
    return ::_wcsicmp(got.c_str(), boost::nowide::widen(session.package_sid).c_str()) == 0;
}

bool set_parent_only_dacl(const std::string& path, PSID package_sid)
{
    if (path.empty())
        return false;
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        log_win32_failure("journal DACL OpenProcessToken", path, ::GetLastError());
        return false;
    }
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        log_win32_failure("journal DACL TokenUser", path, ::GetLastError());
        return false;
    }
    std::vector<BYTE> user_buf(needed);
    if (!::GetTokenInformation(token, TokenUser, user_buf.data(), static_cast<DWORD>(user_buf.size()), &needed)) {
        const DWORD err = ::GetLastError();
        ::CloseHandle(token);
        log_win32_failure("journal DACL TokenUser", path, err);
        return false;
    }
    ::CloseHandle(token);
    PSID user = reinterpret_cast<TOKEN_USER*>(user_buf.data())->User.Sid;

    PSID any            = nullptr;
    PSID all_restricted = nullptr;
    PSID system         = nullptr;
    if (!::ConvertStringSidToSidW(L"S-1-15-2-1", &any))
        any = nullptr;
    if (!::ConvertStringSidToSidW(L"S-1-15-2-2", &all_restricted))
        all_restricted = nullptr;
    if (!::ConvertStringSidToSidW(L"S-1-5-18", &system))
        system = nullptr;

    EXPLICIT_ACCESSW ea[5]{};
    DWORD            n   = 0;
    auto             add = [&](PSID s, ACCESS_MODE mode, TRUSTEE_TYPE type) {
        if (s == nullptr || n >= 5)
            return;
        ea[n].grfAccessPermissions = FILE_ALL_ACCESS;
        ea[n].grfAccessMode        = mode;
        ea[n].grfInheritance       = CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE;
        ea[n].Trustee.TrusteeForm  = TRUSTEE_IS_SID;
        ea[n].Trustee.TrusteeType  = type;
        ea[n].Trustee.ptstrName    = static_cast<LPWSTR>(s);
        ++n;
    };
    add(any, DENY_ACCESS, TRUSTEE_IS_WELL_KNOWN_GROUP);
    add(all_restricted, DENY_ACCESS, TRUSTEE_IS_WELL_KNOWN_GROUP);
    add(package_sid, DENY_ACCESS, TRUSTEE_IS_WELL_KNOWN_GROUP);
    add(user, SET_ACCESS, TRUSTEE_IS_USER);
    add(system, SET_ACCESS, TRUSTEE_IS_WELL_KNOWN_GROUP);

    PACL  neu    = nullptr;
    DWORD acl_rc = ::SetEntriesInAclW(n, ea, nullptr, &neu);
    DWORD rc     = acl_rc;
    if (acl_rc == ERROR_SUCCESS && neu != nullptr) {
        const std::wstring wide = boost::nowide::widen(path);
        rc                      = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT,
                                                          DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, neu, nullptr);
        ::LocalFree(neu);
    }
    if (any)
        ::LocalFree(any);
    if (all_restricted)
        ::LocalFree(all_restricted);
    if (system)
        ::LocalFree(system);
    if (rc != ERROR_SUCCESS) {
        log_win32_failure("journal parent-only DACL", path, rc);
        return false;
    }
    return true;
}

bool ensure_journal_dir_hardened(const boost::filesystem::path& dir, PSID package_sid)
{
    if (dir.empty())
        return false;
    boost::system::error_code ec;
    boost::filesystem::create_directories(dir, ec);
    if (ec) {
        BOOST_LOG_TRIVIAL(error) << "AppContainer ACL journal dir create failed for " << dir.string() << ": " << ec.message();
        return false;
    }
    return set_parent_only_dacl(dir.string(), package_sid);
}

std::wstring capture_label_sddl(const std::string& path)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 sacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr,
                                &sacl, &sd) != ERROR_SUCCESS ||
        sd == nullptr)
        return {};
    LPWSTR sddl = nullptr;
    if (!::ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, LABEL_SECURITY_INFORMATION, &sddl, nullptr) ||
        sddl == nullptr) {
        ::LocalFree(sd);
        return {};
    }
    std::wstring out = sddl;
    ::LocalFree(sddl);
    ::LocalFree(sd);
    return out;
}

bool path_has_low_integrity_label(const std::string& path);

bool is_regular_nonsymlink(const std::string& path)
{
    boost::system::error_code ec;
    const auto                st = boost::filesystem::symlink_status(path, ec);
    return !ec && boost::filesystem::is_regular_file(st);
}

bool path_is_host_log(const std::string& path)
{
    return boost::filesystem::path(path).filename() == "edge-plugin-host.log";
}

std::uint64_t filetime_to_u64(const FILETIME& ft)
{
    ULARGE_INTEGER u;
    u.LowPart  = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

std::uint64_t now_filetime_u64()
{
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    return filetime_to_u64(ft);
}

std::uint64_t process_start_filetime(HANDLE process)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (process == nullptr || !::GetProcessTimes(process, &created, &exited, &kernel, &user))
        return 0;
    return filetime_to_u64(created);
}

bool session_owner_alive(const JournalSession& session)
{
    if (session.owner_pid == 0 || session.owner_start == 0)
        return false;
    HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, session.owner_pid);
    if (process == nullptr)
        return false;
    DWORD exit_code = 0;
    const bool times_match = process_start_filetime(process) == session.owner_start;
    const bool queried     = ::GetExitCodeProcess(process, &exit_code) != 0;
    ::CloseHandle(process);
    return times_match && queried && exit_code == STILL_ACTIVE;
}

bool query_file_info(const std::wstring& wide, BY_HANDLE_FILE_INFORMATION& info)
{
    HANDLE h = ::CreateFileW(wide.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const BOOL  ok  = ::GetFileInformationByHandle(h, &info);
    const DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();
    ::CloseHandle(h);
    if (!ok)
        ::SetLastError(err);
    return ok != 0;
}

// Extra named streams besides the default ::$DATA (Zone.Identifier / MOTW, etc.).
// Unknown / unsupported volume: treat as extra so we do not rewrite the file.
// ACCESS_DENIED is not extra: an empty DACL makes FindFirstStreamW fail even when
// there are no ADS (owner implicit rights are only READ_CONTROL / WRITE_DAC).
bool file_has_extra_data_streams(const std::wstring& wide)
{
    WIN32_FIND_STREAM_DATA data{};
    HANDLE                 find = ::FindFirstStreamW(wide.c_str(), FindStreamInfoStandard, &data, 0);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_HANDLE_EOF || err == ERROR_INVALID_PARAMETER || err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_FUNCTION)
            return false;
        if (err == ERROR_ACCESS_DENIED) {
            BOOST_LOG_TRIVIAL(warning) << "AppContainer stream query access denied for " << boost::nowide::narrow(wide);
            return false;
        }
        return true;
    }
    bool extra = false;
    do {
        if (::wcscmp(data.cStreamName, L"::$DATA") != 0) {
            extra = true;
            break;
        }
    } while (::FindNextStreamW(find, &data));
    ::FindClose(find);
    return extra;
}

bool path_created_at_or_after_grant(const std::string& path, std::uint64_t granted_at)
{
    if (granted_at == 0)
        return false;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!query_file_info(boost::nowide::widen(path), info))
        return false;
    return filetime_to_u64(info.ftCreationTime) >= granted_at;
}

bool file_eligible_for_low_copy_replace(const std::string& path, std::uint64_t granted_at)
{
    const bool helper_log = path_is_host_log(path);
    if (!is_regular_nonsymlink(path) || (!helper_log && !path_created_at_or_after_grant(path, granted_at)))
        return false;
    const std::wstring            wide = boost::nowide::widen(path);
    BY_HANDLE_FILE_INFORMATION    info{};
    if (!query_file_info(wide, info)) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_ACCESS_DENIED)
            BOOST_LOG_TRIVIAL(warning) << "AppContainer link query access denied for " << path;
        return false;
    }
    if (info.nNumberOfLinks > 1)
        return false;
    if (file_has_extra_data_streams(wide))
        return false;
    return true;
}

// Modify allows delete/replace. WRITE_OWNER (needed by LABEL_SECURITY_INFORMATION) does not.
// Copy bytes into a new Medium-IL file in the same directory, then MoveFileEx replace.
// Never delete the original first: if the move fails (AV or the indexer holding the temp),
// the original stays and only the temp is removed. Do not use CopyFile/ReplaceFile:
// those copy the Low mandatory label with the security descriptor. Refuse hard links
// and extra ADS so MOTW / extra streams / sibling names are not destroyed.
bool copy_replace_file_as_user(const std::string& path)
{
    namespace fs = boost::filesystem;
    if (path_is_acl_journal_tree(path) || !is_regular_nonsymlink(path))
        return false;
    const std::wstring         srcw = boost::nowide::widen(path);
    BY_HANDLE_FILE_INFORMATION info{};
    HANDLE src = ::CreateFileW(srcw.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
    if (src == INVALID_HANDLE_VALUE)
        return false;
    if (!::GetFileInformationByHandle(src, &info)) {
        ::CloseHandle(src);
        return false;
    }
    if (info.nNumberOfLinks > 1 || file_has_extra_data_streams(srcw)) {
        BOOST_LOG_TRIVIAL(warning) << "AppContainer Low-IL copy-replace skipped (hard link or ADS) for " << path;
        ::CloseHandle(src);
        return false;
    }
    const fs::path     tmp  = fs::path(path).parent_path() /
        (fs::path(path).filename().string() + ".edge-ml-" + std::to_string(::GetCurrentProcessId()) + "-" +
         std::to_string(::GetTickCount64()) + ".tmp");
    const std::wstring tmpw = boost::nowide::widen(tmp.string());
    HANDLE             dst  = ::CreateFileW(tmpw.c_str(), GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0, nullptr, CREATE_NEW,
                                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dst == INVALID_HANDLE_VALUE) {
        ::CloseHandle(src);
        return false;
    }
    std::vector<char> buf(64 * 1024);
    DWORD             nread  = 0;
    bool              copied = true;
    for (;;) {
        if (!::ReadFile(src, buf.data(), static_cast<DWORD>(buf.size()), &nread, nullptr)) {
            copied = false;
            break;
        }
        if (nread == 0)
            break;
        DWORD nwritten = 0;
        if (!::WriteFile(dst, buf.data(), nread, &nwritten, nullptr) || nwritten != nread) {
            copied = false;
            break;
        }
    }
    ::SetFileTime(dst, &info.ftCreationTime, &info.ftLastAccessTime, &info.ftLastWriteTime);
    ::CloseHandle(src);
    ::CloseHandle(dst);
    if (!copied) {
        ::DeleteFileW(tmpw.c_str());
        return false;
    }
    // Temp inherits the parent's DACL. After the package ACE is revoked and the
    // parent original DACL restored, inherited-only ACEs are stripped. Stamp
    // explicit user+SYSTEM before the replace so the new file stays readable.
    if (!apply_owner_aces(tmp.string(), NO_INHERITANCE))
        BOOST_LOG_TRIVIAL(warning) << "AppContainer Low-IL copy-replace owner ACE skipped for " << tmp.string();
    ::SetFileAttributesW(tmpw.c_str(), info.dwFileAttributes & ~(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    if (!::MoveFileExW(tmpw.c_str(), srcw.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        log_win32_failure("Low-IL copy-replace move", path, ::GetLastError());
        ::DeleteFileW(tmpw.c_str());
        return false;
    }
    g_low_label_used_copy_replace = true;
    BOOST_LOG_TRIVIAL(warning) << "AppContainer Low-IL copy-replace succeeded for " << path;
    return true;
}

bool set_label_sddl(const std::string& path, const std::wstring& sddl)
{
    const std::wstring wide = boost::nowide::widen(path);
    DWORD              rc   = ERROR_INVALID_PARAMETER;
    if (sddl.empty()) {
        BYTE  buf[sizeof(ACL) + 16]{};
        auto* acl = reinterpret_cast<PACL>(buf);
        if (!::InitializeAcl(acl, sizeof(buf), ACL_REVISION)) {
            log_win32_failure("Low-IL InitializeAcl", path, ::GetLastError());
            return false;
        }
        rc = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr,
                                     nullptr, acl);
    } else {
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) || sd == nullptr) {
            BOOST_LOG_TRIVIAL(error) << "AppContainer Low-IL SDDL convert failed for " << path;
            return false;
        }
        BOOL present = FALSE, defaulted = FALSE;
        PACL sacl = nullptr;
        if (::GetSecurityDescriptorSacl(sd, &present, &sacl, &defaulted))
            rc = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr,
                                         nullptr, present ? sacl : nullptr);
        ::LocalFree(sd);
    }
    if (rc != ERROR_SUCCESS) {
        if (acl_target_already_gone(rc))
            return true;
        log_win32_failure("Low-IL label restore", path, rc);
        return false;
    }
    return true;
}

// The right to change the label (WRITE_OWNER) for as long as this lives. An owner does not get it by
// default, only the right to change the permissions: in a folder with "Modify" alone a label fails
// without this. One entry of its own, not inherited, for the user only, added after the "deny" entries
// (a folder that denies WRITE_OWNER stays closed) and taken out again. ok() is false when the user may
// not change the folder's permissions either.
class TemporaryWriteOwner
{
public:
    explicit TemporaryWriteOwner(const std::string& path) : m_path(path) { m_ok = token_user_sid(m_user_buf, m_user) && change(true); }
    ~TemporaryWriteOwner()
    {
        if (m_ok && !change(false))
            BOOST_LOG_TRIVIAL(warning) << "AppContainer: the temporary WRITE_OWNER entry is still on " << m_path;
    }
    TemporaryWriteOwner(const TemporaryWriteOwner&)            = delete;
    TemporaryWriteOwner& operator=(const TemporaryWriteOwner&) = delete;
    bool ok() const { return m_ok; }

private:
    static bool is_ours(const ACE_HEADER* ace, PSID user)
    {
        if (ace->AceType != ACCESS_ALLOWED_ACE_TYPE || ace->AceFlags != 0)
            return false;
        const auto* allowed = reinterpret_cast<const ACCESS_ALLOWED_ACE*>(ace);
        return allowed->Mask == WRITE_OWNER && ::EqualSid(reinterpret_cast<PSID>(const_cast<DWORD*>(&allowed->SidStart)), user);
    }

    bool change(bool add)
    {
        const AclEditLock lock;
        if (!lock.ok())
            return false;
        const std::wstring wide = boost::nowide::widen(m_path);
        HANDLE h = ::CreateFileW(wide.c_str(), READ_CONTROL | WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        PACL                 dacl = nullptr;
        PSECURITY_DESCRIPTOR sd   = nullptr;
        bool                 done = false;
        if (::GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) == ERROR_SUCCESS &&
            dacl != nullptr) {
            std::vector<BYTE> buf(dacl->AclSize + sizeof(ACCESS_ALLOWED_ACE) + ::GetLengthSid(m_user));
            PACL              neu = reinterpret_cast<PACL>(buf.data());
            bool              ok  = ::InitializeAcl(neu, static_cast<DWORD>(buf.size()), dacl->AclRevision) != FALSE;
            bool              put = !add;
            bool              cut = add;
            for (DWORD i = 0; ok && i < dacl->AceCount; ++i) {
                ACE_HEADER* ace = nullptr;
                if (!::GetAce(dacl, i, reinterpret_cast<void**>(&ace))) {
                    ok = false;
                    break;
                }
                if (!cut && is_ours(ace, m_user)) {
                    cut = true;
                    continue;
                }
                const bool explicit_deny = (ace->AceFlags & INHERITED_ACE) == 0 &&
                                           (ace->AceType == ACCESS_DENIED_ACE_TYPE || ace->AceType == ACCESS_DENIED_OBJECT_ACE_TYPE);
                if (!put && !explicit_deny) {
                    ok  = ::AddAccessAllowedAceEx(neu, dacl->AclRevision, 0, WRITE_OWNER, m_user) != FALSE;
                    put = true;
                }
                ok = ok && ::AddAce(neu, dacl->AclRevision, MAXDWORD, ace, ace->AceSize) != FALSE;
            }
            if (ok && !put)
                ok = ::AddAccessAllowedAceEx(neu, dacl->AclRevision, 0, WRITE_OWNER, m_user) != FALSE;
            done = ok && ::SetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, neu, nullptr) == ERROR_SUCCESS;
        }
        if (sd)
            ::LocalFree(sd);
        ::CloseHandle(h);
        return done;
    }

    std::string       m_path;
    std::vector<BYTE> m_user_buf;
    PSID              m_user = nullptr;
    bool              m_ok   = false;
};

bool restore_label_sddl(const std::string& path, const std::wstring& sddl, bool allow_copy_replace = true)
{
    const bool labelled = path_has_low_integrity_label(path);
    if (sddl.empty() && !labelled)
        return true;
    if (set_label_sddl(path, sddl) && (sddl.empty() ? !path_has_low_integrity_label(path) : true))
        return true;
    // A folder that got its label with the temporary right below needs it for the way back too.
    if (boost::system::error_code ec; !allow_copy_replace && boost::filesystem::is_directory(path, ec)) {
        const TemporaryWriteOwner right(path);
        if (right.ok() && set_label_sddl(path, sddl) && (sddl.empty() ? !path_has_low_integrity_label(path) : true))
            return true;
    }
    if (allow_copy_replace && sddl.empty() && labelled && copy_replace_file_as_user(path) && !path_has_low_integrity_label(path))
        return true;
    BOOST_LOG_TRIVIAL(error) << "AppContainer Low-IL label still present on " << path;
    return !path_has_low_integrity_label(path) && sddl.empty();
}

nlohmann::json grants_to_json(const std::vector<DirGrant>& grants)
{
    nlohmann::json arr = nlohmann::json::array();
    for (const DirGrant& g : grants) {
        arr.push_back({
            {"path", g.path},
            {"permissions", g.permissions},
            {"inheritance", g.inheritance},
            {"write", g.write},
            {"low_label", g.low_label},
            {"existing", g.existing},
            {"original_label", boost::nowide::narrow(g.original_label)},
            {"owner_inherit", g.owner_inherit},
            {"original_dacl", boost::nowide::narrow(g.original_dacl)},
            {"keep_low_children", g.keep_low_children},
        });
    }
    return arr;
}

nlohmann::json session_to_json(const JournalSession& session)
{
    return {{"package_sid", session.package_sid},
            {"profile_name", session.profile_name},
            {"data_dir", session.data_dir},
            {"python_home", session.python_home},
            {"helper_dir", session.helper_dir},
            {"resources_dir", session.resources_dir},
            {"granted_at", session.granted_at},
            {"owner_pid", session.owner_pid},
            {"owner_start", session.owner_start},
            {"grants", grants_to_json(session.grants)}};
}

DirGrant grant_from_json(const nlohmann::json& item)
{
    DirGrant grant;
    grant.path           = item.value("path", std::string());
    grant.permissions    = static_cast<DWORD>(item.value("permissions", 0u));
    grant.inheritance    = static_cast<DWORD>(item.value("inheritance", 0u));
    grant.write          = item.value("write", false);
    grant.low_label      = item.value("low_label", false);
    grant.existing       = item.value("existing", false);
    grant.original_label = boost::nowide::widen(item.value("original_label", std::string()));
    grant.owner_inherit  = item.value("owner_inherit", false);
    grant.original_dacl  = boost::nowide::widen(item.value("original_dacl", std::string()));
    grant.keep_low_children = item.value("keep_low_children", false);
    return grant;
}

JournalSession session_from_json_object(const nlohmann::json& json)
{
    JournalSession session;
    session.package_sid   = json.value("package_sid", std::string());
    session.profile_name  = json.value("profile_name", std::string());
    session.data_dir      = json.value("data_dir", std::string());
    session.python_home   = json.value("python_home", std::string());
    session.helper_dir    = json.value("helper_dir", std::string());
    session.resources_dir = json.value("resources_dir", std::string());
    session.granted_at    = json.value("granted_at", static_cast<std::uint64_t>(0));
    session.owner_pid     = json.value("owner_pid", 0u);
    session.owner_start   = json.value("owner_start", static_cast<std::uint64_t>(0));
    if (json.contains("grants") && json["grants"].is_array()) {
        for (const auto& item : json["grants"]) {
            if (!item.is_object() || !item.contains("path") || !item["path"].is_string())
                continue;
            session.grants.push_back(grant_from_json(item));
        }
    }
    return session;
}

void merge_session(std::vector<JournalSession>& sessions, JournalSession incoming)
{
    if (incoming.package_sid.empty() && incoming.grants.empty())
        return;
    for (JournalSession& existing : sessions) {
        if (existing.package_sid != incoming.package_sid)
            continue;
        for (DirGrant& g : incoming.grants) {
            bool found = false;
            for (DirGrant& e : existing.grants) {
                if (e.path == g.path) {
                    e     = g;
                    found = true;
                    break;
                }
            }
            if (!found)
                existing.grants.push_back(std::move(g));
        }
        if (existing.data_dir.empty())
            existing.data_dir = incoming.data_dir;
        if (existing.python_home.empty())
            existing.python_home = incoming.python_home;
        if (existing.helper_dir.empty())
            existing.helper_dir = incoming.helper_dir;
        if (existing.resources_dir.empty())
            existing.resources_dir = incoming.resources_dir;
        if (existing.granted_at == 0 || (incoming.granted_at != 0 && incoming.granted_at < existing.granted_at))
            existing.granted_at = incoming.granted_at;
        if (incoming.owner_pid != 0) {
            existing.owner_pid   = incoming.owner_pid;
            existing.owner_start = incoming.owner_start;
        }
        return;
    }
    sessions.push_back(std::move(incoming));
}

std::vector<JournalSession> read_journal_file(const boost::filesystem::path& path)
{
    std::vector<JournalSession> out;
    boost::system::error_code   ec;
    if (path.empty() || !boost::filesystem::exists(path, ec) || ec)
        return out;
    boost::nowide::ifstream in(path.string());
    if (!in) {
        BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL journal unreadable: " << path.string();
        return out;
    }
    const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const auto json = nlohmann::json::parse(body, nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
        BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL journal invalid: " << path.string();
        return out;
    }
    if (json.contains("sessions") && json["sessions"].is_array()) {
        for (const auto& item : json["sessions"]) {
            if (item.is_object())
                merge_session(out, session_from_json_object(item));
        }
        return out;
    }
    merge_session(out, session_from_json_object(json));
    return out;
}

std::vector<JournalSession> load_journal_sessions_at(const boost::filesystem::path& path)
{
    delete_helper_writable_legacy_journal_for(data_dir_from_journal_path(path));
    return read_journal_file(path);
}

std::vector<boost::filesystem::path> journal_paths_to_sweep()
{
    std::vector<boost::filesystem::path> paths;
    auto                                 add = [&](const boost::filesystem::path& path) {
        if (path.empty())
            return;
        const std::wstring key = win_path_key(path);
        for (const auto& existing : paths) {
            if (win_path_key(existing) == key)
                return;
        }
        paths.push_back(path);
    };
    add(acl_journal_path_for(Slic3r::data_dir()));
    for (const std::string& dir : g_known_journal_data_dirs)
        add(acl_journal_path_for(dir));
    if (!g_win.journal_path.empty())
        add(g_win.journal_path);
    return paths;
}

bool write_journal_file(const boost::filesystem::path& path, const std::vector<JournalSession>& sessions)
{
    if (path.empty())
        return true;
    boost::system::error_code ec;
    if (sessions.empty()) {
        boost::filesystem::remove(path, ec);
        return true;
    }
    if (!ensure_journal_dir_hardened(path.parent_path(), g_win.sid))
        return false;
    nlohmann::json arr = nlohmann::json::array();
    for (const JournalSession& session : sessions)
        arr.push_back(session_to_json(session));
    nlohmann::json body = {{"sessions", std::move(arr)}};
    std::string    err;
    if (!Slic3r::write_file_atomically(path.string(), body.dump(1, '\t') + "\n", &err)) {
        BOOST_LOG_TRIVIAL(error) << "AppContainer ACL journal write failed: " << path.string() << " " << err;
        return false;
    }
    if (!set_parent_only_dacl(path.string(), g_win.sid))
        return false;
    return true;
}

bool persist_sessions_at(const boost::filesystem::path& path, const std::vector<JournalSession>& sessions)
{
    if (!parent_acl_ops_allowed())
        return false;
    if (path.empty())
        return false;
    return write_journal_file(path, sessions);
}

std::wstring journal_mutex_name(const boost::filesystem::path& journal)
{
    const std::wstring key  = win_path_key(journal);
    std::uint64_t      hash = 14695981039346656037ull;
    for (wchar_t c : key) {
        hash ^= static_cast<unsigned char>(c & 0xff);
        hash *= 1099511628211ull;
        hash ^= static_cast<unsigned char>((static_cast<unsigned>(c) >> 8) & 0xff);
        hash *= 1099511628211ull;
    }
    wchar_t name[80];
    _snwprintf(name, 80, L"Local\\EdgeSlicer.acl_journal.%016llx", static_cast<unsigned long long>(hash));
    return name;
}

// One writer per journal path. Named so two Edge processes sharing a data_dir
// serialize load-modify-write. persist_sessions_at does not take this lock;
// callers that already hold it must not re-enter. It says nothing about the folders the journal
// lists: other data folders have other journals (AclEditLock).
struct JournalFileLock
{
    HANDLE mutex  = nullptr;
    bool   locked = false;

    explicit JournalFileLock(const boost::filesystem::path& journal)
    {
        if (journal.empty())
            return;
        mutex = ::CreateMutexW(nullptr, FALSE, journal_mutex_name(journal).c_str());
        if (mutex == nullptr)
            return;
        locked = wait_for_acl_lock(mutex, "ACL journal");
    }

    ~JournalFileLock()
    {
        if (mutex == nullptr)
            return;
        if (locked)
            ::ReleaseMutex(mutex);
        ::CloseHandle(mutex);
    }

    JournalFileLock(const JournalFileLock&)            = delete;
    JournalFileLock& operator=(const JournalFileLock&) = delete;

    bool ok() const { return locked; }
};

std::uint64_t journaled_granted_at(const boost::filesystem::path& journal_path, const std::string& package_sid)
{
    if (package_sid.empty() || journal_path.empty())
        return 0;
    const auto all = load_journal_sessions_at(journal_path);
    for (const JournalSession& session : all) {
        if (session.package_sid == package_sid)
            return session.granted_at;
    }
    return 0;
}

bool persist_acl_journal(PSID sid)
{
    if (!parent_acl_ops_allowed())
        return false;
    // Live persist uses the path pinned at grant time, never the current global data_dir().
    if (g_win.journal_path.empty())
        return false;
    JournalFileLock lock(g_win.journal_path);
    if (!lock.ok()) {
        BOOST_LOG_TRIVIAL(error) << "AppContainer ACL journal lock failed: " << g_win.journal_path.string();
        return false;
    }
    JournalSession current;
    current.package_sid   = boost::nowide::narrow(sid_to_string(sid));
    current.profile_name  = boost::nowide::narrow(g_win.profile_name);
    current.data_dir      = g_win.session_data_dir;
    current.python_home   = g_win.session_python_home;
    current.helper_dir    = g_win.session_helper_dir;
    current.resources_dir = g_win.session_resources_dir;
    current.granted_at    = g_win.granted_at;
    current.owner_pid     = g_win.owner_pid;
    current.owner_start   = g_win.owner_start;
    current.grants        = g_win.grants;
    auto all              = load_journal_sessions_at(g_win.journal_path);
    bool replaced         = false;
    for (JournalSession& session : all) {
        if (session.package_sid == current.package_sid) {
            if (session.granted_at != 0 && (current.granted_at == 0 || session.granted_at < current.granted_at))
                current.granted_at = session.granted_at;
            session          = current;
            g_win.granted_at = current.granted_at;
            replaced         = true;
            break;
        }
    }
    if (!replaced)
        all.push_back(std::move(current));
    return persist_sessions_at(g_win.journal_path, all);
}

bool remove_session_from_journals(const std::string& package_sid)
{
    if (!parent_acl_ops_allowed())
        return false;
    if (g_win.journal_path.empty())
        return false;
    JournalFileLock lock(g_win.journal_path);
    if (!lock.ok()) {
        BOOST_LOG_TRIVIAL(error) << "AppContainer ACL journal lock failed: " << g_win.journal_path.string();
        return false;
    }
    auto all = load_journal_sessions_at(g_win.journal_path);
    all.erase(std::remove_if(all.begin(), all.end(), [&](const JournalSession& session) { return session.package_sid == package_sid; }),
              all.end());
    return persist_sessions_at(g_win.journal_path, all);
}

// ---- Writable folders that more than one EdgeSlicer has granted -----------------------------------
// Two EdgeSlicers can have one folder granted for writing at the same time: a user folder, or the data
// folder's own work folders when it is open twice. Each has a package SID of its own there, but the Low
// label, the inheritable owner entries and the labels of the files inside serve them all. So a close
// takes back its own SID only while another plugin helper's SID is still on the folder, and the last one
// out puts the folder back as the first one found it. What that was is kept per user in the registry
// (medium integrity: no helper can write there) from the first grant to the last revoke, because the
// journals of two data folders do not know of each other. Read and written under the ACL lock.
struct FolderBaseline
{
    std::wstring  file_id;           // the folder itself; another one at the same path starts afresh
    bool          low_label = false; // EdgeSlicer added the Low label
    std::wstring  label;             // SDDL before that; empty = none
    std::wstring  dacl;              // SDDL before the inheritable owner entries; empty = not added
    std::uint64_t granted_at = 0;
};

constexpr const wchar_t* k_folder_baselines = L"Software\\EdgeSlicer\\PluginFolderAcl";

std::wstring folder_file_id(const std::string& path)
{
    BY_HANDLE_FILE_INFORMATION info{};
    if (!query_file_info(boost::nowide::widen(path), info))
        return {};
    wchar_t text[64];
    swprintf(text, std::size(text), L"%08lx-%08lx%08lx-%08lx%08lx", info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow,
             info.ftCreationTime.dwHighDateTime, info.ftCreationTime.dwLowDateTime);
    return text;
}

std::wstring folder_baseline_key(const std::string& path)
{
    const std::string id     = boost::nowide::narrow(folder_identity(path));
    const std::string digest = plugin_trust::sha256_hex(reinterpret_cast<const unsigned char*>(id.data()), id.size());
    return digest.size() < 32 ? std::wstring() : std::wstring(k_folder_baselines) + L"\\" + boost::nowide::widen(digest.substr(0, 32));
}

bool read_folder_baseline(const std::string& path, FolderBaseline& out)
{
    const std::wstring key = folder_baseline_key(path);
    if (key.empty())
        return false;
    const auto text = [&](const wchar_t* name, std::wstring& value) {
        DWORD bytes = 0;
        if (::RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes == 0)
            return false;
        value.assign(bytes / sizeof(wchar_t), L'\0');
        if (::RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_SZ, nullptr, value.data(), &bytes) != ERROR_SUCCESS)
            return false;
        value.resize(std::wcslen(value.c_str()));
        return true;
    };
    DWORD low = 0, low_n = sizeof(low), time_n = sizeof(out.granted_at);
    if (!text(L"file_id", out.file_id) || !text(L"label", out.label) || !text(L"dacl", out.dacl) ||
        ::RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"low_label", RRF_RT_REG_DWORD, nullptr, &low, &low_n) != ERROR_SUCCESS ||
        ::RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"granted_at", RRF_RT_REG_QWORD, nullptr, &out.granted_at, &time_n) != ERROR_SUCCESS)
        return false;
    out.low_label = low != 0;
    return !out.file_id.empty() && out.file_id == folder_file_id(path);
}

void delete_folder_baseline(const std::string& path)
{
    const std::wstring key = folder_baseline_key(path);
    if (!key.empty())
        ::RegDeleteKeyW(HKEY_CURRENT_USER, key.c_str());
}

bool write_folder_baseline(const std::string& path, const FolderBaseline& baseline)
{
    const std::wstring key = folder_baseline_key(path);
    if (key.empty() || baseline.file_id.empty())
        return false;
    const auto text = [&](const wchar_t* name, const std::wstring& value) {
        return ::RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, value.c_str(),
                                 static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    };
    const DWORD low = baseline.low_label ? 1 : 0;
    // "file_id" last: without it the rest does not count.
    const bool ok = text(L"path", boost::nowide::widen(path)) && text(L"label", baseline.label) && text(L"dacl", baseline.dacl) &&
                    ::RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"low_label", REG_DWORD, &low, sizeof(low)) == ERROR_SUCCESS &&
                    ::RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"granted_at", REG_QWORD, &baseline.granted_at,
                                      sizeof(baseline.granted_at)) == ERROR_SUCCESS &&
                    text(L"file_id", baseline.file_id);
    if (!ok) {
        BOOST_LOG_TRIVIAL(warning) << "AppContainer: could not note the original permissions of " << path;
        delete_folder_baseline(path);
    }
    return ok;
}

// The package SID of one of EdgeSlicer's own profiles (Windows keeps each profile's name under its SID).
bool sid_is_edgeslicer_package(PSID sid)
{
    if (sid == nullptr || !::IsValidSid(sid) || *::GetSidSubAuthorityCount(sid) < 8 || *::GetSidSubAuthority(sid, 0) != 2)
        return false;
    const SID_IDENTIFIER_AUTHORITY app_package = {0, 0, 0, 0, 0, 15};
    if (std::memcmp(::GetSidIdentifierAuthority(sid), &app_package, sizeof(app_package)) != 0)
        return false;
    const std::wstring key          = std::wstring(k_appcontainer_mappings) + L"\\" + sid_to_string(sid);
    wchar_t            moniker[256] = {};
    DWORD              bytes        = sizeof(moniker);
    return ::RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"Moniker", RRF_RT_REG_SZ, nullptr, moniker, &bytes) == ERROR_SUCCESS &&
           is_edgeslicer_profile_name(moniker);
}

// Another plugin helper may write here: an entry for the SID of another EdgeSlicer profile, on the path
// itself (`own_entries_only`) or also one it inherits.
bool other_helper_can_write(const std::string& path, PSID own_sid, bool own_entries_only)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                nullptr, &sd) != ERROR_SUCCESS)
        return false;
    bool                 found = false;
    ACL_SIZE_INFORMATION info{};
    if (dacl != nullptr && ::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
        GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
        for (DWORD i = 0; i < info.AceCount && !found; ++i) {
            LPVOID ace = nullptr;
            if (!::GetAce(dacl, i, &ace) || ace == nullptr)
                continue;
            auto* header = static_cast<ACE_HEADER*>(ace);
            if (header->AceType != ACCESS_ALLOWED_ACE_TYPE || (header->AceFlags & INHERIT_ONLY_ACE) != 0 ||
                (own_entries_only && (header->AceFlags & INHERITED_ACE) != 0))
                continue;
            auto*       allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
            PSID        sid     = reinterpret_cast<PSID>(&allowed->SidStart);
            ACCESS_MASK mask    = allowed->Mask;
            ::MapGenericMask(&mask, &mapping);
            found = (mask & FILE_WRITE_DATA) != 0 && (own_sid == nullptr || !::EqualSid(sid, own_sid)) && sid_is_edgeslicer_package(sid);
        }
    }
    if (sd)
        ::LocalFree(sd);
    return found;
}

// Explicit (non-inherited) user+SYSTEM ACE so restoring the grant root's original
// DACL cannot strip owner access from helper-created children. Same grant-time
// filter as copy-replace: pre-grant files keep their DACL. GRANT_ACCESS never
// downgrades an existing ACE. The leftover child ACE is the intended user DACL.
void ensure_owner_aces_in_tree(const std::string& root, std::uint64_t granted_at)
{
    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    const fs::path            path(root);
    if (root.empty() || !fs::exists(path, ec) || ec)
        return;
    auto stamp_one = [&](const fs::path& p) {
        const std::string s = p.string();
        if (path_is_acl_journal_tree(s) || s == root)
            return;
        if (!path_is_host_log(s) && !path_created_at_or_after_grant(s, granted_at))
            return;
        apply_owner_aces(s, NO_INHERITANCE);
    };
    if (!fs::is_directory(path, ec) || ec) {
        stamp_one(path);
        return;
    }
    constexpr int k_max_entries = 4096;
    int           n             = 0;
    for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        if (++n >= k_max_entries) {
            BOOST_LOG_TRIVIAL(warning) << "AppContainer owner ACE walk stopped after " << k_max_entries << " entries in " << root;
            break;
        }
        boost::system::error_code st_ec;
        const fs::file_status     st = it->symlink_status(st_ec);
        if (st_ec)
            continue;
        if (fs::is_symlink(st)) {
            it.disable_recursion_pending();
            continue;
        }
        stamp_one(it->path());
    }
}

// Files a Low-IL helper creates inherit a Low mandatory label even when the parent
// directory was not labelled (user fs_readwrite) or after the directory label is
// restored (Edge work dirs). Bounded walk: skip the grant root (restore_label_sddl
// handles a label this process added), skip symlinks, cap entries so a user
// folder cannot stall close/sweep. Creation >= grant time gates every label
// removal, not only copy-replace, so a pre-existing Low file or dir is left
// labelled. WRITE_OWNER is required to edit a mandatory label; when it is missing
// (Modify-only folders), copy-replace only files created at/after this session's
// grant time that are Low-labelled, have one link, and have no extra ADS.
// Pre-grant / hard-linked / ADS files are left labelled (policy skip, not a
// grant failure) so MOTW and sibling names survive.
bool strip_low_labels_in_tree(const std::string& root, std::uint64_t granted_at, PSID own_sid)
{
    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    const fs::path            path(root);
    if (root.empty() || !fs::exists(path, ec) || ec)
        return true;
    bool ok        = true;
    auto strip_one = [&](const fs::path& p) {
        const std::string s = p.string();
        if (path_is_acl_journal_tree(s))
            return;
        if (!path_has_low_integrity_label(s))
            return;
        // Inside a folder another EdgeSlicer granted (its grant is above or below this one's root).
        if (other_helper_can_write(s, own_sid, /*own_entries_only=*/false))
            return;
        // Helper fopen("a") of --host-log runs after granted_at is stamped, but the log's
        // NTFS creation time can still look earlier: the parent creates plugin_host before
        // prepare, fopen("a") on a leftover name tunnels ctime, and query_file_info failure
        // is treated as pre-grant. This file is Edge-owned; always strip its Low label.
        const bool helper_log = path_is_host_log(s);
        if (!helper_log && !path_created_at_or_after_grant(s, granted_at)) {
            BOOST_LOG_TRIVIAL(warning) << "AppContainer Low-IL strip skipped (pre-grant) for " << s;
            return;
        }
        if (set_label_sddl(s, {}) && !path_has_low_integrity_label(s))
            return;
        if (!path_has_low_integrity_label(s))
            return;
        if (!file_eligible_for_low_copy_replace(s, granted_at)) {
            BOOST_LOG_TRIVIAL(warning) << "AppContainer Low-IL copy-replace skipped for " << s;
            return;
        }
        if (!copy_replace_file_as_user(s) || path_has_low_integrity_label(s))
            ok = false;
    };
    // Never strip the grant root here. revoke_one_grant restores original_label
    // only when grant.low_label is set; a folder that was already Low stays Low.
    if (!fs::is_directory(path, ec) || ec)
        return ok;
    constexpr int k_max_entries = 4096;
    int           n             = 0;
    for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        if (++n >= k_max_entries) {
            BOOST_LOG_TRIVIAL(warning) << "AppContainer Low-IL strip stopped after " << k_max_entries << " entries in " << root;
            ok = false;
            break;
        }
        boost::system::error_code st_ec;
        const fs::file_status     st = it->symlink_status(st_ec);
        if (st_ec)
            continue;
        if (fs::is_symlink(st)) {
            it.disable_recursion_pending();
            continue;
        }
        strip_one(it->path());
    }
    return ok;
}

// Low label on one entry of the plugin's own storage folder. Setting a mandatory label needs
// WRITE_OWNER, which an owner does not get by default (only READ_CONTROL and WRITE_DAC): for an
// entry this user owns, add an explicit WRITE_OWNER ACE for the user (handle-based, so nothing
// propagates) and try again.
bool give_entry_low_label(const std::string& path)
{
    if (path_has_low_integrity_label(path))
        return true;
    auto try_label = [&]() -> DWORD {
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"S:(ML;;NW;;;LW)", SDDL_REVISION_1, &sd, nullptr) || sd == nullptr)
            return ERROR_INVALID_PARAMETER;
        BOOL  present = FALSE, defaulted = FALSE;
        PACL  sacl = nullptr;
        DWORD rc   = ERROR_INVALID_PARAMETER;
        if (::GetSecurityDescriptorSacl(sd, &present, &sacl, &defaulted) && present && sacl != nullptr) {
            const std::wstring wide = boost::nowide::widen(path);
            HANDLE h = ::CreateFileW(wide.c_str(), READ_CONTROL | WRITE_OWNER, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                rc = ::GetLastError();
            } else {
                rc = ::SetSecurityInfo(h, SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, sacl);
                ::CloseHandle(h);
            }
        }
        ::LocalFree(sd);
        return rc;
    };
    DWORD rc = try_label();
    if (rc == ERROR_SUCCESS)
        return true;
    if (rc == ERROR_ACCESS_DENIED) {
        std::vector<BYTE> user_buf;
        PSID              user = nullptr;
        if (token_user_sid(user_buf, user)) {
            const std::wstring wide = boost::nowide::widen(path);
            const AclEditLock  lock;
            HANDLE h = !lock.ok() ? INVALID_HANDLE_VALUE :
                                    ::CreateFileW(wide.c_str(), READ_CONTROL | WRITE_DAC,
                                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                PACL                 prev = nullptr;
                PACL                 neu  = nullptr;
                PSECURITY_DESCRIPTOR sd   = nullptr;
                if (::GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &prev, nullptr, &sd) == ERROR_SUCCESS) {
                    EXPLICIT_ACCESSW ea{};
                    ea.grfAccessPermissions = WRITE_OWNER;
                    ea.grfAccessMode        = GRANT_ACCESS;
                    ea.grfInheritance       = NO_INHERITANCE;
                    ea.Trustee.TrusteeForm  = TRUSTEE_IS_SID;
                    ea.Trustee.TrusteeType  = TRUSTEE_IS_USER;
                    ea.Trustee.ptstrName    = static_cast<LPWSTR>(user);
                    if (::SetEntriesInAclW(1, &ea, prev, &neu) == ERROR_SUCCESS && neu != nullptr)
                        (void) ::SetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, neu, nullptr);
                    if (neu)
                        ::LocalFree(neu);
                }
                if (sd)
                    ::LocalFree(sd);
                ::CloseHandle(h);
            }
            rc = try_label();
        }
    }
    if (rc != ERROR_SUCCESS) {
        log_win32_failure("plugin storage Low-IL label", path, rc);
        return false;
    }
    return true;
}

// Gives every entry already in the plugin's own storage folder the Low label, so the Low-IL
// helper can write what an earlier session (whose revoke stripped the label before this change),
// EdgeSlicer itself or an in-process run left there. Bounded walk; symlinks, junctions and the
// ACL journal tree are skipped. Returns the number of entries that could not be labelled.
int label_storage_tree_low(const std::string& root)
{
    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    const fs::path            path(root);
    if (root.empty() || !fs::is_directory(path, ec) || ec)
        return 0;
    constexpr int k_max_entries = 4096;
    int           n             = 0;
    int           failed        = 0;
    for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        if (++n >= k_max_entries) {
            BOOST_LOG_TRIVIAL(warning) << "AppContainer plugin storage Low-IL label stopped after " << k_max_entries << " entries in "
                                       << root;
            break;
        }
        const std::string  s     = it->path().string();
        const DWORD        attrs = ::GetFileAttributesW(boost::nowide::widen(s).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
            continue;
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 || path_is_acl_journal_tree(s)) {
            it.disable_recursion_pending();
            continue;
        }
        if (!give_entry_low_label(s))
            ++failed;
    }
    return failed;
}

enum class GrantActionSource { Live, Journal };

// Empty paths and the parent-only journal tree are never actionable. Every other
// recorded grant path is: ACE revoke of a derived EdgeSlicer.ph.*/t.* SID is safe
// on a path the parent journaled, including session python_home / helper /
// resources / data_dir outside this process's current roots, extra fs_readwrite
// paths, and legacy journals with no recorded roots. Copy-replace of Low-IL files
// is gated separately (known user-rw roots + grant time / ADS / hard-link checks).
bool grant_path_is_actionable(const DirGrant& grant, GrantActionSource source, const JournalSession* session = nullptr)
{
    (void)source;
    (void)session;
    return !grant.path.empty() && !path_is_acl_journal_tree(grant.path);
}

bool revoke_one_grant(PSID sid, const DirGrant& grant, GrantActionSource source, const JournalSession* session = nullptr)
{
    if (!grant_path_is_actionable(grant, source, session)) {
        if (source == GrantActionSource::Journal)
            BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL journal skipped empty or journal-tree path: " << grant.path;
        // Live: leave the grant. Journal: keep it so a later sweep can still revoke.
        return false;
    }
    bool ok = true;
    // From the look at who else uses the folder to the last change: no other EdgeSlicer grants it meanwhile.
    std::optional<AclEditLock> whole;
    FolderBaseline             baseline;
    bool                       has_baseline = false;
    if (grant.write) {
        whole.emplace();
        if (!whole->ok())
            return false;
        // Its label, owner entries and file labels are in use: only this session's own entry goes, and the
        // last one out does the rest.
        if (other_helper_can_write(grant.path, sid, /*own_entries_only=*/true))
            return sid == nullptr || apply_dir_acl(sid, grant.path, grant.permissions, grant.inheritance, REVOKE_ACCESS);
        has_baseline = read_folder_baseline(grant.path, baseline);
    }
    // Copy-replace rewrites file bytes; only user-rw roots of this process, not a
    // recorded python_home / helper / resources tree that may now be an install dir.
    const bool allow_copy_replace = source == GrantActionSource::Live || path_in_known_root(grant.path);
    // Stamp explicit owner ACEs and strip Low while the package ACE still exists
    // (and after the inheritable owner ACE at grant). Revoking first leaves an
    // empty DACL on helper-created files, and stream/link queries then fail with 5.
    // Copy-replace creates a new file; stamp again after the strip so that file
    // has explicit owner ACEs before the parent DACL is restored.
    std::uint64_t granted_at = session ? session->granted_at : g_win.granted_at;
    if (has_baseline && baseline.granted_at != 0 && baseline.granted_at < granted_at)
        granted_at = baseline.granted_at; // files of an EdgeSlicer that closed before this one count too
    if (grant.write && allow_copy_replace && grant.keep_low_children) {
        // The plugin's own storage folder: its files stay Low (the next helper must be able to
        // write them), only the owner ACEs are made explicit before the DACL is restored.
        ensure_owner_aces_in_tree(grant.path, granted_at);
    } else if (grant.write && allow_copy_replace) {
        ensure_owner_aces_in_tree(grant.path, granted_at);
        if (!strip_low_labels_in_tree(grant.path, granted_at, sid))
            ok = false;
        ensure_owner_aces_in_tree(grant.path, granted_at);
    } else if (grant.write && source == GrantActionSource::Journal && !allow_copy_replace)
        BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL journal skipped copy-replace outside known user-rw roots: " << grant.path;
    if (sid != nullptr && !apply_dir_acl(sid, grant.path, grant.permissions, grant.inheritance, REVOKE_ACCESS))
        ok = false;
    if (has_baseline ? baseline.low_label : grant.low_label) {
        // Restore only a label EdgeSlicer added (the original one captured at the first grant).
        // Never copy-replace the grant root itself to strip a user folder's label.
        if (!restore_label_sddl(grant.path, has_baseline ? baseline.label : grant.original_label, false))
            ok = false;
    }
    if (has_baseline ? !restore_dacl_sddl(grant.path, baseline.dacl) :
                       grant.owner_inherit && !restore_dacl_sddl(grant.path, grant.original_dacl))
        ok = false;
    if (ok && grant.write)
        delete_folder_baseline(grant.path);
    return ok;
}

void revoke_grants()
{
    // No SID: crash-simulation / already released. Leave journals for sweep.
    if (!g_win.sid) {
        g_win.grants.clear();
        return;
    }
    const std::string     sid_utf8 = boost::nowide::narrow(sid_to_string(g_win.sid));
    std::vector<DirGrant> leftover;
    leftover.reserve(g_win.grants.size());
    for (const auto& grant : g_win.grants) {
        const auto start = std::chrono::steady_clock::now();
        // Out of time once: do not start on the other folders either, the journal keeps them.
        if (acl_wait_timed_out() || !revoke_one_grant(g_win.sid, grant, GrantActionSource::Live))
            leftover.push_back(grant);
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (ms >= k_slow_acl_step_ms)
            BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL revoke took " << ms << " ms for " << grant.path;
    }
    g_win.grants = leftover;
    if (leftover.empty()) {
        g_unrevoked_sids.erase(sid_utf8);
        remove_session_from_journals(sid_utf8);
        return;
    }
    g_unrevoked_sids.insert(sid_utf8);
    if (!persist_acl_journal(g_win.sid))
        BOOST_LOG_TRIVIAL(error) << "AppContainer ACL journal kept leftover grants but could not rewrite the file";
}

void release_win_handles()
{
    if (g_win.attr_list) {
        ::DeleteProcThreadAttributeList(g_win.attr_list);
        ::HeapFree(::GetProcessHeap(), 0, g_win.attr_list);
        g_win.attr_list = nullptr;
    }
    if (g_win.sid) {
        ::FreeSid(g_win.sid);
        g_win.sid = nullptr;
    }
    for (PSID cap : g_win.cap_sids)
        if (cap)
            ::LocalFree(cap);
    g_win.cap_sids.clear();
    g_win.cap_attrs.clear();
    if (g_win.folder_cap) {
        ::LocalFree(g_win.folder_cap);
        g_win.folder_cap = nullptr;
    }
    if (g_win.pipe_acl) {
        ::LocalFree(g_win.pipe_acl);
        g_win.pipe_acl = nullptr;
    }
    if (g_win.pipe_sd) {
        ::LocalFree(g_win.pipe_sd);
        g_win.pipe_sd = nullptr;
    }
    g_win.caps    = {};
    g_win.pipe_sa = {};
    g_win.profile_name.clear();
    g_win.journal_path.clear();
    g_win.session_data_dir.clear();
    g_win.session_python_home.clear();
    g_win.session_helper_dir.clear();
    g_win.session_resources_dir.clear();
    g_win.granted_at  = 0;
    g_win.owner_pid   = 0;
    g_win.owner_start = 0;
    g_win.ready       = false;
}

void clear_win_state()
{
    revoke_grants();
    release_win_handles();
}

// AppContainer access is two checks: (1) user/groups and (2) the package SID plus
// ALL APPLICATION PACKAGES (S-1-15-2-1), which every AppContainer token includes as a
// group. A Users RX ACE is not enough — the package half would still fail. AccessCheck
// against a user token would therefore skip a needed grant. We walk the object's DACL
// (including inherited ACEs; skip INHERIT_ONLY) for ALLOW of FILE_GENERIC_READ|
// FILE_GENERIC_EXECUTE after MapGenericMask on this package SID or S-1-15-2-1. That is
// the package half of AccessCheck without synthesizing a token (SeCreateTokenPrivilege).
enum class PackageRxKind { None, AllApplicationPackages, ThisPackage };

PackageRxKind package_rx_kind(const std::string& path, PSID package_sid)
{
    PSID any_sid = nullptr;
    if (!::ConvertStringSidToSidW(L"S-1-15-2-1", &any_sid) || any_sid == nullptr)
        any_sid = nullptr;

    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    const DWORD rc = ::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                             &dacl, nullptr, &sd);
    bool        this_ok = false;
    bool        any_ok  = false;
    if (rc == ERROR_SUCCESS && dacl != nullptr) {
        ACL_SIZE_INFORMATION info{};
        if (::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
            GENERIC_MAPPING   mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
            const ACCESS_MASK need = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
            for (DWORD i = 0; i < info.AceCount; ++i) {
                LPVOID ace = nullptr;
                if (!::GetAce(dacl, i, &ace) || ace == nullptr)
                    continue;
                auto* header = static_cast<ACE_HEADER*>(ace);
                if ((header->AceFlags & INHERIT_ONLY_ACE) != 0)
                    continue;
                if (header->AceType != ACCESS_ALLOWED_ACE_TYPE && header->AceType != ACCESS_DENIED_ACE_TYPE)
                    continue;
                auto*      allowed_ace = static_cast<ACCESS_ALLOWED_ACE*>(ace);
                PSID       ace_sid     = reinterpret_cast<PSID>(&allowed_ace->SidStart);
                const bool is_this     = package_sid != nullptr && ::EqualSid(ace_sid, package_sid);
                const bool is_any      = any_sid != nullptr && ::EqualSid(ace_sid, any_sid);
                if (!is_this && !is_any)
                    continue;
                ACCESS_MASK mask = allowed_ace->Mask;
                ::MapGenericMask(&mask, &mapping);
                if (header->AceType == ACCESS_DENIED_ACE_TYPE && (mask & need) != 0) {
                    if (is_this)
                        this_ok = false;
                    if (is_any)
                        any_ok = false;
                    break;
                }
                if (header->AceType == ACCESS_ALLOWED_ACE_TYPE && (mask & need) == need) {
                    if (is_this)
                        this_ok = true;
                    if (is_any)
                        any_ok = true;
                }
            }
        }
    }
    if (sd)
        ::LocalFree(sd);
    if (any_sid)
        ::LocalFree(any_sid);
    if (this_ok)
        return PackageRxKind::ThisPackage;
    if (any_ok)
        return PackageRxKind::AllApplicationPackages;
    return PackageRxKind::None;
}

// True when an inherited ALLOW ACE for this package SID or ALL APPLICATION PACKAGES already gives
// the path read and execute (and no inherited or explicit DENY for them takes it away): the grant
// on a folder above it reaches it, so a grant of its own would only rewrite that tree once more.
// An explicit ACE (a leftover a crashed run journaled) does not count: the journal still owns it.
bool package_rx_inherited(const std::string& path, PSID package_sid)
{
    PSID any_sid = nullptr;
    if (!::ConvertStringSidToSidW(L"S-1-15-2-1", &any_sid) || any_sid == nullptr)
        any_sid = nullptr;
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    const DWORD rc = ::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                             &dacl, nullptr, &sd);
    bool inherited_ok = false;
    bool denied       = false;
    if (rc == ERROR_SUCCESS && dacl != nullptr) {
        ACL_SIZE_INFORMATION info{};
        if (::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
            GENERIC_MAPPING   mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
            const ACCESS_MASK need = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
            for (DWORD i = 0; i < info.AceCount; ++i) {
                LPVOID ace = nullptr;
                if (!::GetAce(dacl, i, &ace) || ace == nullptr)
                    continue;
                auto* header = static_cast<ACE_HEADER*>(ace);
                if ((header->AceFlags & INHERIT_ONLY_ACE) != 0)
                    continue;
                if (header->AceType != ACCESS_ALLOWED_ACE_TYPE && header->AceType != ACCESS_DENIED_ACE_TYPE)
                    continue;
                auto*      allowed_ace = static_cast<ACCESS_ALLOWED_ACE*>(ace);
                PSID       ace_sid     = reinterpret_cast<PSID>(&allowed_ace->SidStart);
                const bool ours        = (package_sid != nullptr && ::EqualSid(ace_sid, package_sid)) ||
                                  (any_sid != nullptr && ::EqualSid(ace_sid, any_sid));
                if (!ours)
                    continue;
                ACCESS_MASK mask = allowed_ace->Mask;
                ::MapGenericMask(&mask, &mapping);
                if (header->AceType == ACCESS_DENIED_ACE_TYPE && (mask & need) != 0) {
                    denied = true;
                    break;
                }
                if (header->AceType == ACCESS_ALLOWED_ACE_TYPE && (mask & need) == need && (header->AceFlags & INHERITED_ACE) != 0)
                    inherited_ok = true;
            }
        }
    }
    if (sd)
        ::LocalFree(sd);
    if (any_sid)
        ::LocalFree(any_sid);
    return inherited_ok && !denied;
}

// ---- Shared runtime ACEs (owner decision 2026-12-04, proposal C) --------------------------------
// The Chromium lpacChromeInstallFiles pattern: every plugin helper token carries one custom
// capability SID, and the shared read-only runtime trees (install folder, python, resources, shared
// packages) carry one permanent read-only, inheritable ACE for it. Written once (the first spawn
// after install or update walks each tree once), checked at every spawn by reading the root's DACL
// only, never journaled and never revoked at exit. Per-plugin grants stay on the per-plugin SIDs.
// Remove by hand with: icacls <folder> /remove:g *<shared_runtime_capability_sid()> /t /c
constexpr const wchar_t* k_shared_runtime_capability = L"edgeSlicerPluginRuntime";
std::atomic<std::uint64_t> g_shared_runtime_writes{0};

PSID derive_capability(const std::wstring& name) // LocalFree
{
    resolve_apis();
    if (!p_DeriveCaps)
        return nullptr;
    PSID  sid        = nullptr;
    PSID* group_sids = nullptr;
    DWORD group_n    = 0;
    PSID* cap_sids   = nullptr;
    DWORD cap_count  = 0;
    if (p_DeriveCaps(name.c_str(), &group_sids, &group_n, &cap_sids, &cap_count) && cap_count > 0) {
        sid = cap_sids[0];
        for (DWORD i = 1; i < cap_count; ++i)
            ::LocalFree(cap_sids[i]);
        ::LocalFree(cap_sids);
        for (DWORD i = 0; i < group_n; ++i)
            ::LocalFree(group_sids[i]);
        ::LocalFree(group_sids);
    }
    return sid;
}

PSID shared_runtime_sid()
{
    static PSID sid = derive_capability(k_shared_runtime_capability); // process lifetime, never freed
    return sid;
}

// The same for the runtime folders inside a data folder (shared packages, certificates). Each data folder
// has a capability of its own, so a plugin that runs from one cannot read the packages of another.
// The caller frees it (LocalFree); nullptr when it cannot be derived.
PSID data_folder_runtime_sid(const std::string& data_dir)
{
    const std::string folder = boost::nowide::narrow(folder_identity(data_dir));
    const std::string digest = plugin_trust::sha256_hex(reinterpret_cast<const unsigned char*>(folder.data()), folder.size());
    if (folder.empty() || digest.size() < k_profile_digest_hex)
        return nullptr;
    return derive_capability(L"edgeSlicerPluginData." + boost::nowide::widen(digest.substr(0, k_profile_digest_hex)));
}

enum class SharedAce { None, Inherited, Explicit };

// The shared capability's read+execute ALLOW on the path (an explicit one on a root, or one inherited
// from a root above it). Any ACE for it that allows writing counts as None, so it is rewritten
// read-only.
SharedAce shared_ace_state(const std::string& path, PSID sid)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    SharedAce            out  = SharedAce::None;
    bool                 bad  = false;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                nullptr, &sd) == ERROR_SUCCESS &&
        dacl != nullptr) {
        ACL_SIZE_INFORMATION info{};
        if (::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
            GENERIC_MAPPING   mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
            const ACCESS_MASK need  = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
            const ACCESS_MASK write = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC |
                                      WRITE_OWNER | FILE_DELETE_CHILD;
            for (DWORD i = 0; i < info.AceCount; ++i) {
                LPVOID ace = nullptr;
                if (!::GetAce(dacl, i, &ace) || ace == nullptr)
                    continue;
                auto* header = static_cast<ACE_HEADER*>(ace);
                if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
                    continue;
                auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
                if (!::EqualSid(reinterpret_cast<PSID>(&allowed->SidStart), sid))
                    continue;
                ACCESS_MASK mask = allowed->Mask;
                ::MapGenericMask(&mask, &mapping);
                if ((mask & write) != 0)
                    bad = true;
                if ((header->AceFlags & INHERIT_ONLY_ACE) != 0 || (mask & need) != need)
                    continue;
                if ((header->AceFlags & INHERITED_ACE) == 0)
                    out = SharedAce::Explicit;
                else if (out == SharedAce::None)
                    out = SharedAce::Inherited;
            }
        }
    }
    if (sd)
        ::LocalFree(sd);
    return bad ? SharedAce::None : out;
}

// True when every AppContainer helper can read the tree without a per-plugin grant: ALL APPLICATION
// PACKAGES already has read+execute (a Program Files install, which a non-admin process could not
// change anyway), or the shared capability ACE is there, or this call wrote it. False: the caller
// falls back to today's per-plugin grant for this tree (one warning line).
bool ensure_shared_runtime_grant(const std::string& path, PSID sid)
{
    if (path.empty())
        return true;
    if (package_rx_kind(path, nullptr) == PackageRxKind::AllApplicationPackages)
        return true;
    if (sid == nullptr) {
        BOOST_LOG_TRIVIAL(warning) << "AppContainer: plugin runtime capability unavailable; per-plugin grant for " << path;
        return false;
    }
    // Looked at under the lock: while another EdgeSlicer writes the ACE, the folder has it before the
    // files below it do. The one that waited finds it there and does not walk the tree again.
    const AclEditLock lock;
    if (!lock.ok())
        return false;
    if (shared_ace_state(path, sid) != SharedAce::None)
        return true;
    const auto start = std::chrono::steady_clock::now();
    // SET_ACCESS replaces any ACE this SID had (a wrong one with write bits included) with read-only.
    const bool ok = apply_dir_acl(sid, path, k_acl_ro, k_acl_inherit, SET_ACCESS);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (!ok) {
        BOOST_LOG_TRIVIAL(warning) << "AppContainer: could not add the shared read-only plugin runtime ACE; per-plugin grant for " << path;
        return false;
    }
    g_shared_runtime_writes.fetch_add(1, std::memory_order_relaxed);
    BOOST_LOG_TRIVIAL(warning) << "AppContainer: permanent read-only ACE for the plugin runtime capability "
                               << boost::nowide::narrow(sid_to_string(sid)) << " added to " << path << " in " << ms << " ms";
    return true;
}

// Drops the permanent ACE written on a shared root earlier: the root now reaches a secret store, or it is
// inside a data folder and an earlier version gave it the capability that every data folder's plugins
// have. False when it could not even look (the lock): the helper must not start then.
bool withdraw_shared_runtime_grant(const std::string& path, PSID sid, const char* why)
{
    if (path.empty() || sid == nullptr)
        return true;
    const AclEditLock lock;
    if (!lock.ok())
        return false;
    if (shared_ace_state(path, sid) != SharedAce::Explicit)
        return true;
    if (apply_dir_acl(sid, path, k_acl_ro, k_acl_inherit, REVOKE_ACCESS))
        BOOST_LOG_TRIVIAL(warning) << "AppContainer: plugin runtime ACE removed from " << path << " (" << why << ")";
    return true;
}

bool path_has_low_integrity_label(const std::string& path)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 sacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr,
                                &sacl, &sd) != ERROR_SUCCESS ||
        sacl == nullptr) {
        if (sd)
            ::LocalFree(sd);
        return false;
    }
    PSID low = nullptr;
    if (!::ConvertStringSidToSidW(L"S-1-16-4096", &low) || low == nullptr) {
        ::LocalFree(sd);
        return false;
    }
    bool                 found = false;
    ACL_SIZE_INFORMATION info{};
    if (::GetAclInformation(sacl, &info, sizeof(info), AclSizeInformation)) {
        for (DWORD i = 0; i < info.AceCount; ++i) {
            LPVOID ace = nullptr;
            if (!::GetAce(sacl, i, &ace) || ace == nullptr)
                continue;
            auto* header = static_cast<ACE_HEADER*>(ace);
            if (header->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE)
                continue;
            auto* ml = static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
            if (::EqualSid(reinterpret_cast<PSID>(&ml->SidStart), low)) {
                found = true;
                break;
            }
        }
    }
    ::LocalFree(low);
    ::LocalFree(sd);
    return found;
}

bool token_user_sid_string(HANDLE token, std::wstring& out, std::string& error)
{
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        error = "GetTokenInformation(TokenUser) failed";
        return false;
    }
    std::vector<BYTE> buf(needed);
    if (!::GetTokenInformation(token, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &needed)) {
        error = "GetTokenInformation(TokenUser) failed";
        return false;
    }
    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    if (tu == nullptr || tu->User.Sid == nullptr || !::IsValidSid(tu->User.Sid)) {
        error = "GetTokenInformation(TokenUser) failed";
        return false;
    }
    LPWSTR sid_str = nullptr;
    if (!::ConvertSidToStringSidW(tu->User.Sid, &sid_str) || sid_str == nullptr) {
        error = "ConvertSidToStringSid failed for TokenUser";
        return false;
    }
    out.assign(sid_str);
    ::LocalFree(sid_str);
    return true;
}

} // namespace

bool win_build_pipe_security_descriptor(void* container_sid, void** out_sd, std::string& error)
{
    if (container_sid == nullptr || out_sd == nullptr) {
        error = "AppContainer named-pipe security descriptor failed";
        return false;
    }
    auto* sid = static_cast<PSID>(container_sid);
    if (!::IsValidSid(sid)) {
        error = "ConvertSidToStringSid failed for AppContainer SID";
        return false;
    }
    LPWSTR package_str = nullptr;
    if (!::ConvertSidToStringSidW(sid, &package_str) || package_str == nullptr) {
        error = "ConvertSidToStringSid failed for AppContainer SID";
        return false;
    }
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        ::LocalFree(package_str);
        error = "OpenProcessToken failed for TokenUser";
        return false;
    }
    std::wstring user_str;
    const bool   got_user = token_user_sid_string(token, user_str, error);
    ::CloseHandle(token);
    if (!got_user) {
        ::LocalFree(package_str);
        return false;
    }
    // AppContainer must pass the access check for both its user/groups and its package SID.
    // A non-elevated token carries BA as deny-only, so (A;;GA;;;BA) fails the user check
    // (ERROR_ACCESS_DENIED, helper exit 1005). Grant TokenUser and SYSTEM instead.
    std::wstring sddl = L"D:(A;;GA;;;";
    sddl += package_str;
    sddl += L")(A;;GA;;;";
    sddl += user_str;
    sddl += L")(A;;GA;;;SY)S:(ML;;NW;;;LW)";
    ::LocalFree(package_str);

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) || sd == nullptr) {
        error = "AppContainer named-pipe security descriptor failed";
        return false;
    }
    *out_sd = sd;
    return true;
}

bool probe_win_sandbox(SandboxProbe& probe)
{
    resolve_apis();
    probe.appcontainer = g_apis_ok;
    probe.available    = g_apis_ok;
    probe.reason       = g_apis_ok ? "AppContainer APIs present" :
                                     "CreateAppContainerProfile / DeriveAppContainerSidFromAppContainerName missing";
    return g_apis_ok;
}

// One entry for one path: a start that takes over leftovers grants the same folders again.
static void add_session_grant(const DirGrant& grant)
{
    for (DirGrant& existing : g_win.grants)
        if (existing.path == grant.path) {
            existing = grant;
            return;
        }
    g_win.grants.push_back(grant);
}

// Another running EdgeSlicer has grants under this profile (`sessions`, from the journal), or a helper that
// runs without any at the moment. The caller holds the journal lock and read the journal before this: a start
// writes its session there first and holds the profile before the session can go.
static bool other_edgeslicer_uses(const std::vector<JournalSession>& sessions, const std::wstring& name)
{
    const std::string text = boost::nowide::narrow(name);
    return std::any_of(sessions.begin(), sessions.end(),
                       [&](const JournalSession& session) {
                           return session.profile_name == text && session.owner_pid != ::GetCurrentProcessId() && session_owner_alive(session);
                       }) ||
           other_edgeslicer_holds(name);
}

// The profile name for a new helper of this plugin: the first one that no other running EdgeSlicer uses. Two
// EdgeSlicers on one data folder so never share a SID, and each can close without a look at the other. A
// helper that runs keeps the one it has: its token does not change.
static std::wstring pick_profile(const std::string& plugin_key, const std::string& data_dir, std::string& error)
{
    const std::vector<JournalSession> sessions = load_journal_sessions_at(g_win.journal_path);
    for (unsigned slot = 0; slot < k_max_profile_slots; ++slot) {
        const std::wstring name = profile_name(plugin_key, data_dir, slot);
        if (name.empty()) {
            error = "cannot name the plugin's AppContainer: SHA-256 is not available";
            return {};
        }
        if (!other_edgeslicer_uses(sessions, name))
            return name;
    }
    error = "too many EdgeSlicers run this plugin from " + data_dir + " at the same time";
    return {};
}

static bool open_win_grant_session(const SandboxSpec& spec, std::string& error, const std::wstring& running_profile)
{
    resolve_apis();
    if (!parent_acl_ops_allowed()) {
        error = "AppContainer ACL journal is parent-only";
        return false;
    }
    // Drop this process's live grants first, then sweep leftover sessions (other SIDs)
    // from the parent-only journals we know. Sweep other SIDs even if we were ready.
    // Remember this SID's grant-time across the revoke; a later prepare must not restamp
    // it or helper-created files from the earlier spawn look pre-grant on close.
    const std::uint64_t prior_granted_at = g_win.granted_at;
    const std::wstring  prior_profile    = g_win.profile_name;
    const auto          prepare_start    = std::chrono::steady_clock::now();
    clear_win_state();
    sweep_win_acl_journal();
    // Out of time already: stop before this start writes the journal. What the sweep could not take back
    // may be this very plugin's, and a new session replaces the one with the same SID.
    if (acl_wait_timed_out()) {
        error = "AppContainer ACL lock timed out before the first grant";
        return false;
    }
    const long long revoke_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - prepare_start).count();
    struct PrepareTimer
    {
        std::chrono::steady_clock::time_point start;
        long long                             revoke_ms;
        const std::string&                    key;
        ~PrepareTimer()
        {
            const long long total = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            if (total >= k_slow_acl_step_ms)
                BOOST_LOG_TRIVIAL(warning) << "AppContainer grant session for " << key << ": " << total << " ms (previous grants off "
                                           << revoke_ms << " ms, new grants " << (total - revoke_ms) << " ms)";
        }
    } prepare_timer{prepare_start, revoke_ms, spec.plugin_key};
    if (!g_apis_ok) {
        error = "AppContainer APIs are not available; refusing to start the plugin host unsandboxed";
        return false;
    }
    g_ungranted_folders.clear();
    // FAT32 / exFAT keep no file permissions, so none of the grants below would confine the helper
    // there: the data folder (secret stores, other plugins' storage), the helper's own folder and the
    // bundled Python (code EdgeSlicer itself loads) would all be writable from inside the sandbox. A
    // portable copy on a USB stick is the likely case. Refuse to start (fail-closed).
    {
        const std::string python_home = !spec.python_home.empty() ? spec.python_home : PythonInterpreter::bundled_python_home();
        for (const std::string& path : {journal_data_dir_from_spec(spec), helper_path().parent_path().string(), python_home}) {
            std::string why;
            if (!volume_keeps_file_permissions(path, &why)) {
                error = "Plugin sandbox unavailable: " + why +
                        ", so Windows cannot keep plugins confined. Move EdgeSlicer and its data folder to an NTFS drive to run plugins.";
                BOOST_LOG_TRIVIAL(error) << error;
                return false;
            }
        }
    }

    // Pin the journal to spec.data_dir (fallback: global data_dir()) before the first ACE.
    // A missing plugin_host_acl folder is created; spawn fails only when no data dir exists.
    const std::string journal_root = journal_data_dir_from_spec(spec);
    g_win.journal_path             = acl_journal_path_for(journal_root);
    if (g_win.journal_path.empty()) {
        error = "AppContainer ACL journal failed (no data dir)";
        return false;
    }
    remember_journal_data_dir(journal_root);
    g_win.session_data_dir      = journal_root;
    g_win.session_python_home   = !spec.python_home.empty() ? spec.python_home : PythonInterpreter::bundled_python_home();
    g_win.session_helper_dir    = helper_path().parent_path().string();
    g_win.session_resources_dir = Slic3r::resources_dir();
    g_win.granted_at            = now_filetime_u64();
    g_win.owner_pid             = ::GetCurrentProcessId();
    g_win.owner_start           = process_start_filetime(::GetCurrentProcess());

    // From the choice of the name until the journal has this session under it.
    std::optional<JournalFileLock> naming(std::in_place, g_win.journal_path);
    if (!naming->ok()) {
        error = "AppContainer ACL journal lock failed";
        return false;
    }
    const std::wstring name = running_profile.empty() ? pick_profile(spec.plugin_key, journal_root, error) : running_profile;
    if (name.empty())
        return false;
    // Not expected while the helper holds it. Its restart then gets a profile of its own.
    if (!running_profile.empty() && other_edgeslicer_uses(load_journal_sessions_at(g_win.journal_path), name)) {
        error = "another EdgeSlicer uses the AppContainer profile of the running plugin helper";
        return false;
    }
    PSID    sid = nullptr;
    // A running helper's profile is there, unless its plugin was just removed: do not bring it back then.
    HRESULT hr  = running_profile.empty() ?
                      p_CreateProfile(name.c_str(), L"EdgeSlicer plugin host", L"OS sandbox for edge-plugin-host", nullptr, 0, &sid) :
                      HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
    if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
        hr = p_DeriveSid(name.c_str(), &sid);
    } else if (SUCCEEDED(hr) && sid != nullptr) {
        // Only profiles this process actually created. ERROR_ALREADY_EXISTS is a pre-existing
        // profile (previous run, another test, or a real plugin) and must not be torn down.
        std::lock_guard<std::mutex> lock(g_created_profiles_guard);
        g_created_profiles[spec.plugin_key].push_back(name);
    }
    if (FAILED(hr) || sid == nullptr) {
        error = "CreateAppContainerProfile failed";
        return false;
    }
    g_win.sid            = sid;
    g_win.profile_name   = name;
    g_last_package_sid   = sid_to_string(sid);
    {
        std::lock_guard<std::mutex> lock(g_created_profiles_guard);
        g_profile_in_use = name;
    }
    {
        std::uint64_t earliest = g_win.granted_at;
        if (prior_granted_at != 0 && prior_profile == name && prior_granted_at < earliest)
            earliest = prior_granted_at;
        const std::uint64_t journaled = journaled_granted_at(g_win.journal_path, boost::nowide::narrow(sid_to_string(sid)));
        if (journaled != 0 && journaled < earliest)
            earliest = journaled;
        g_win.granted_at = earliest;
    }
    // What a crash or a timed-out clean-up left under this name is this session's now: its close takes it
    // back with the rest. Writing the session without it would forget it.
    for (JournalSession& session : load_journal_sessions_at(g_win.journal_path))
        if (session.package_sid == boost::nowide::narrow(sid_to_string(sid)))
            g_win.grants = std::move(session.grants);
    // Journal exists before the first ACE is applied. Parent-only, AppContainer-unwritable.
    if (!persist_acl_journal(sid)) {
        error = "AppContainer ACL journal failed";
        clear_win_state();
        return false;
    }
    naming.reset();

    // Read-only grants inside another read-only folder grant of this spec are granted last, and only
    // when the outer grant's inherited ACE does not already reach them (nested_readonly_grants).
    const std::vector<std::string> nested_readonly = nested_readonly_grants(spec);
    // Shared runtime trees read through the plugin runtime capability need no per-plugin grant, so a
    // helper switch no longer rewrites them (owner decision 2026-12-04, proposal C).
    // Outer folders first: python and resources inside the install folder then inherit its ACE and
    // need no walk of their own.
    std::vector<std::string> shared_roots = spec.shared_runtime_paths;
    std::stable_sort(shared_roots.begin(), shared_roots.end(), [](const std::string& a, const std::string& b) { return a.size() < b.size(); });
    std::vector<std::string> shared_covered;
    g_win.folder_cap = data_folder_runtime_sid(journal_root);
    const auto withdraw = [&](const std::string& path, PSID capability, const char* why) {
        if (withdraw_shared_runtime_grant(path, capability, why))
            return true;
        error = "AppContainer ACL lock failed for " + path;
        return false;
    };
    for (const std::string& path : shared_roots) {
        const bool in_data_folder = path_is_under_root(path, journal_root);
        if (in_data_folder && !withdraw(path, shared_runtime_sid(), "each data folder has its own now")) {
            clear_win_state();
            return false;
        }
        if (ensure_shared_runtime_grant(path, in_data_folder ? g_win.folder_cap : shared_runtime_sid()))
            shared_covered.push_back(path);
    }
    for (const std::string& path : spec.shared_runtime_withdrawn)
        if (!withdraw(path, shared_runtime_sid(), "it now reaches a secret store") ||
            !withdraw(path, g_win.folder_cap, "it now reaches a secret store")) {
            clear_win_state();
            return false;
        }
    std::vector<std::string>       deferred_readonly;
    bool                           granting_deferred = false;
    auto grant_or_fail_inner = [&](const std::string& path, bool write, bool apply_low, bool fail_closed_low, bool own_storage) {
        if (path.empty())
            return true;
        if (!write && std::find(shared_covered.begin(), shared_covered.end(), path) != shared_covered.end())
            return true;
        if (!write && !granting_deferred &&
            std::find(nested_readonly.begin(), nested_readonly.end(), path) != nested_readonly.end()) {
            if (std::find(deferred_readonly.begin(), deferred_readonly.end(), path) == deferred_readonly.end())
                deferred_readonly.push_back(path);
            return true;
        }
        if (!write && granting_deferred && package_rx_inherited(path, sid)) {
            BOOST_LOG_TRIVIAL(info) << "AppContainer ACL grant skipped (inherited from a folder grant above it): " << path;
            return true;
        }
        const DWORD perms = write ? k_acl_rw : k_acl_ro;
        // Every read-only grant (helper dir, resources_dir, python_home, packages, plugin_root,
        // extras): skip applying when the package half of the AppContainer check already allows RX.
        // ALL APPLICATION PACKAGES (Program Files) is left alone. A leftover ACE for *this*
        // package SID is journaled so close/sweep can still remove it.
        if (!write) {
            const PackageRxKind rx = package_rx_kind(path, sid);
            if (rx == PackageRxKind::AllApplicationPackages) {
                BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL grant skipped (ALL APPLICATION PACKAGES already has RX): " << path;
                return true;
            }
            if (rx == PackageRxKind::ThisPackage) {
                BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL grant skipped (package SID ACE already present; journaled): " << path;
                DirGrant grant;
                grant.path        = path;
                grant.permissions = perms;
                grant.inheritance = k_acl_inherit;
                grant.write       = false;
                grant.existing    = true;
                add_session_grant(grant);
                if (!persist_acl_journal(sid)) {
                    error = "AppContainer ACL journal failed for " + path;
                    return false;
                }
                return true;
            }
        }
        DirGrant grant;
        grant.path        = path;
        grant.permissions = perms;
        grant.inheritance = k_acl_inherit;
        grant.write       = write;
        grant.keep_low_children = write && own_storage;
        // A folder granted for writing: one step for other EdgeSlicers, from the look at its label and
        // permissions to this session's entry on it. A close beside this one sees the entry and leaves the
        // label, or is through and this one starts from the folder as it was. The journal lock comes first.
        std::optional<JournalFileLock> journal_lock;
        std::optional<AclEditLock>     whole;
        FolderBaseline                 baseline;
        bool                           add_low = false;
        bool                           known   = false; // it had a baseline before this start
        bool                           changed = false; // something on the folder was changed
        if (write) {
            journal_lock.emplace(g_win.journal_path);
            if (journal_lock->ok())
                whole.emplace();
            if (!whole || !whole->ok()) {
                error = "AppContainer ACL lock failed for " + path;
                return false;
            }
            known              = read_folder_baseline(path, baseline);
            const bool is_low  = path_has_low_integrity_label(path);
            add_low            = apply_low && !is_low;
            if (!known) {
                baseline            = {};
                baseline.file_id    = folder_file_id(path);
                baseline.granted_at = g_win.granted_at;
                // A leftover of this name from before there were baselines: the folder is still changed.
                for (const DirGrant& left : g_win.grants)
                    if (left.path == path && left.write) {
                        baseline.low_label = left.low_label;
                        baseline.label     = left.low_label ? left.original_label : std::wstring();
                        baseline.dacl      = left.owner_inherit ? left.original_dacl : std::wstring();
                    }
            }
            // Only restore a Low label EdgeSlicer added. A folder that was already Low stays Low.
            if (add_low && !baseline.low_label) {
                baseline.low_label = true;
                baseline.label     = capture_label_sddl(path);
            }
            // Helper-created files inherit only inheritable ACEs. GRANT_ACCESS user+SYSTEM
            // (no child propagate) so a non-inheritable parent user ACE cannot leave
            // children with only the package SID, and an existing FILE_ALL_ACCESS ACE is
            // not replaced before the Low label.
            const bool owner_known = !baseline.dacl.empty();
            if (!owner_known)
                baseline.dacl = capture_dacl_sddl(path);
            grant.low_label      = baseline.low_label;
            grant.original_label = baseline.label;
            grant.original_dacl  = baseline.dacl;
            grant.owner_inherit  = !baseline.dacl.empty();
            write_folder_baseline(path, baseline); // before the first change
            add_session_grant(grant);
            if (!persist_acl_journal(sid)) {
                error = "AppContainer ACL journal failed for " + path;
                return false;
            }
            if (!grant.owner_inherit || !apply_owner_aces(path, k_acl_inherit)) {
                BOOST_LOG_TRIVIAL(warning) << "AppContainer inheritable owner ACE skipped for " << path;
                if (!owner_known) {
                    baseline.dacl.clear();
                    write_folder_baseline(path, baseline);
                }
            } else
                changed = true;
        } else {
            add_session_grant(grant);
            if (!persist_acl_journal(sid)) {
                error = "AppContainer ACL journal failed for " + path;
                return false;
            }
        }
        // A folder the user granted whose permissions this user may not change ("Modify" on a folder that
        // belongs to someone else): the helper starts without it, and no part of the grant stays behind.
        const auto without = [&]() {
            BOOST_LOG_TRIVIAL(warning) << "AppContainer: the plugin helper starts without the granted folder " << path
                                       << " (this user may not change its permissions)";
            if (changed) {
                if (add_low) { // the label was not set
                    grant.low_label = false;
                    if (!known) {
                        baseline.low_label = false;
                        write_folder_baseline(path, baseline);
                    }
                }
                whole.reset(); // revoke_one_grant takes it itself
                if (!revoke_one_grant(sid, grant, GrantActionSource::Live)) {
                    error = "AppContainer ACL grant failed for " + path + " and could not be taken back";
                    return false;
                }
            } else if (!known)
                delete_folder_baseline(path);
            g_win.grants.erase(std::remove_if(g_win.grants.begin(), g_win.grants.end(), [&](const DirGrant& g) { return g.path == path; }),
                               g_win.grants.end());
            if (!persist_acl_journal(sid)) {
                error = "AppContainer ACL journal failed for " + path;
                return false;
            }
            g_ungranted_folders.push_back(path);
            return true;
        };
        if (!apply_dir_acl(sid, path, perms, k_acl_inherit, SET_ACCESS)) {
            if (fail_closed_low)
                return without();
            error = "AppContainer ACL grant failed for " + path;
            return false;
        }
        changed = true;
        // Low IL is required for AppContainer writes (no-write-up). A user fs_readwrite folder without the
        // label would be read-only to the helper: it is left out instead. Setting a label needs WRITE_OWNER,
        // which "Modify" does not include; an owner may add it for the moment.
        // Edge work dirs warn and continue (r22). Do not copy-replace the folder to apply a label.
        const auto label = [&]() {
            if (label_low_integrity(path))
                return true;
            if (!fail_closed_low)
                return false;
            const TemporaryWriteOwner right(path);
            return right.ok() && label_low_integrity(path);
        };
        if (add_low && !label()) {
            if (fail_closed_low)
                return without();
            BOOST_LOG_TRIVIAL(warning) << "AppContainer low-IL label skipped for " << path;
            baseline.low_label = false;
            write_folder_baseline(path, baseline);
            grant.low_label = false;
            add_session_grant(grant);
            if (!persist_acl_journal(sid)) {
                error = "AppContainer ACL journal failed for " + path;
                return false;
            }
        }
        return true;
    };
    // An inheritable ACE on a folder rewrites every entry below it (about 2 s per 20,000 entries).
    auto grant_or_fail = [&](const std::string& path, bool write, bool apply_low, bool fail_closed_low = false, bool own_storage = false) {
        const auto      start = std::chrono::steady_clock::now();
        const bool      ok    = grant_or_fail_inner(path, write, apply_low, fail_closed_low, own_storage);
        const long long ms    = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (ms >= k_slow_acl_step_ms)
            BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL grant took " << ms << " ms for " << path;
        return ok;
    };
    if (!grant_or_fail(spec.python_home, false, false)) {
        clear_win_state();
        return false;
    }
    // Subfolder grants do not make data_dir itself GetFileAttributes-able. Without this
    // non-inherited (RA,X)+SYNCHRONIZE ACE, set_data_dir's status() is Access denied (5)
    // and the helper exits 10 before Py init. No FILE_LIST_DIRECTORY / FILE_READ_DATA.
    const std::string data_dir = spec.data_dir.empty() ? Slic3r::data_dir() : spec.data_dir;
    if (!data_dir.empty()) {
        boost::system::error_code ec;
        const bool                exists = boost::filesystem::exists(data_dir, ec) && !ec;
        if (!exists) {
            // Helper set_data_dir treats not-found as the create case. A missing data_dir
            // must not fail-close spawn; skip the traverse ACE with a warning.
            BOOST_LOG_TRIVIAL(warning) << "AppContainer data_dir ACE skipped (path missing): " << data_dir;
        } else {
            DirGrant grant;
            grant.path        = data_dir;
            grant.permissions = k_data_dir_traverse;
            grant.inheritance = NO_INHERITANCE;
            add_session_grant(grant);
            if (!persist_acl_journal(sid)) {
                error = "AppContainer ACL journal failed for " + data_dir;
                clear_win_state();
                return false;
            }
            if (!apply_dir_acl(sid, data_dir, k_data_dir_traverse, NO_INHERITANCE, SET_ACCESS)) {
                error = "AppContainer ACL grant failed for " + data_dir;
                clear_win_state();
                return false;
            }
        }
    }
    if (!spec.write_root.empty()) {
        boost::system::error_code ec;
        if (!boost::filesystem::exists(spec.write_root, ec) || ec) {
            ec.clear();
            boost::filesystem::create_directories(spec.write_root, ec);
            if (ec) {
                error = "AppContainer ACL grant failed for " + spec.write_root;
                clear_win_state();
                return false;
            }
        }
    }
    if (!grant_or_fail(spec.plugin_root, false, false) || !grant_or_fail(spec.write_root, true, true)) {
        clear_win_state();
        return false;
    }
    for (const SandboxPath& extra : spec.extra_paths) {
        if (extra.path.empty())
            continue;
        boost::system::error_code ec;
        const bool                exists = boost::filesystem::exists(extra.path, ec) && !ec;
        if (!exists) {
            if (extra.write) {
                ec.clear();
                boost::filesystem::create_directories(extra.path, ec);
                if (ec) {
                    error = "AppContainer ACL grant failed for " + extra.path;
                    clear_win_state();
                    return false;
                }
            } else {
                // Same skip-with-warning as python_home: a missing read-only grant (fresh
                // python/packages, absent trust.json) must not abort the spawn.
                BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL grant skipped for missing path: " << extra.path;
                continue;
            }
        }
        if (!grant_or_fail(extra.path, extra.write, extra.write && extra.low_label, extra.fail_closed_low, extra.own_storage)) {
            clear_win_state();
            return false;
        }
        // The plugin's own storage: files left at Medium (by an earlier session's revoke, by
        // EdgeSlicer, by an in-process run) are not writable to the Low-IL helper. Label them.
        if (extra.write && extra.own_storage) {
            const int failed = label_storage_tree_low(extra.path);
            if (failed > 0) {
                BOOST_LOG_TRIVIAL(warning) << "AppContainer: " << failed << " entr" << (failed == 1 ? "y" : "ies") << " in plugin storage "
                                           << extra.path << " stay read-only to the plugin helper (no Low label)";
            }
        }
    }
    granting_deferred = true;
    for (const std::string& path : deferred_readonly) {
        if (!grant_or_fail(path, false, false)) {
            clear_win_state();
            return false;
        }
    }

    // One capability SID per network grant: internetClient for a network grant, and
    // privateNetworkClientServer only when the user allowed this plugin on the local network.
    SID_AND_ATTRIBUTES* cap_ptr = nullptr;
    DWORD               cap_n   = 0;
    for (const std::string& cap_name : sandbox_network_capability_names(spec)) {
        if (!p_DeriveCaps)
            break;
        const std::wstring wide(cap_name.begin(), cap_name.end());
        PSID* group_sids = nullptr;
        DWORD group_n    = 0;
        PSID* cap_sids   = nullptr;
        DWORD cap_count  = 0;
        if (p_DeriveCaps(wide.c_str(), &group_sids, &group_n, &cap_sids, &cap_count) && cap_count > 0) {
            g_win.cap_sids.push_back(cap_sids[0]);
            for (DWORD i = 1; i < cap_count; ++i)
                ::LocalFree(cap_sids[i]);
            ::LocalFree(cap_sids);
            for (DWORD i = 0; i < group_n; ++i)
                ::LocalFree(group_sids[i]);
            ::LocalFree(group_sids);
        } else if (cap_name == "privateNetworkClientServer") {
            // Never hand out less than the user chose silently: log it (the helper still starts).
            BOOST_LOG_TRIVIAL(warning) << "AppContainer: could not derive the " << cap_name << " capability SID";
        }
    }
    for (PSID cap : g_win.cap_sids) {
        SID_AND_ATTRIBUTES attr{};
        attr.Sid        = cap;
        attr.Attributes = SE_GROUP_ENABLED;
        g_win.cap_attrs.push_back(attr);
    }
    // Every helper reads the shared runtime trees through this capability (never freed: it is the
    // process-lifetime shared_runtime_sid(), not one of cap_sids).
    if (PSID shared = shared_runtime_sid()) {
        SID_AND_ATTRIBUTES attr{};
        attr.Sid        = shared;
        attr.Attributes = SE_GROUP_ENABLED;
        g_win.cap_attrs.push_back(attr);
    }
    if (g_win.folder_cap != nullptr) {
        SID_AND_ATTRIBUTES attr{};
        attr.Sid        = g_win.folder_cap;
        attr.Attributes = SE_GROUP_ENABLED;
        g_win.cap_attrs.push_back(attr);
    }
    if (!g_win.cap_attrs.empty()) {
        cap_ptr = g_win.cap_attrs.data();
        cap_n   = DWORD(g_win.cap_attrs.size());
    }

    g_win.caps.AppContainerSid = sid;
    g_win.caps.Capabilities    = cap_ptr;
    g_win.caps.CapabilityCount = cap_n;
    g_win.caps.Reserved        = 0;

    SIZE_T attr_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    g_win.attr_list = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(::HeapAlloc(::GetProcessHeap(), 0, attr_size));
    if (!g_win.attr_list || !::InitializeProcThreadAttributeList(g_win.attr_list, 1, 0, &attr_size)) {
        error = "InitializeProcThreadAttributeList failed";
        clear_win_state();
        return false;
    }
    if (!::UpdateProcThreadAttribute(g_win.attr_list, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &g_win.caps, sizeof(g_win.caps),
                                     nullptr, nullptr)) {
        error = "UpdateProcThreadAttribute(SECURITY_CAPABILITIES) failed";
        clear_win_state();
        return false;
    }

    // Named pipe SD. DACL is package SID + current TokenUser + SYSTEM (no Everyone, no ALL
    // APPLICATION PACKAGES, no BA). SACL is Low IL + no-write-up so the host can CreateFile
    // GENERIC_WRITE. See win_build_pipe_security_descriptor for the user-plus-package rule.
    //
    // Other kernel objects shared with the host:
    //   * ConnectNamedPipe / Channel OVERLAPPED events are unnamed and parent-only.
    //   * The Job object is unnamed; the child is assigned by handle, not by name.
    //   * No file mappings. Writable grant directories are labelled Low above.
    // Filesystem grants append a package-SID ACE onto the existing DACL (apply_dir_acl),
    // which already allows the creating user.
    void* sd = nullptr;
    if (!win_build_pipe_security_descriptor(sid, &sd, error) || sd == nullptr) {
        clear_win_state();
        return false;
    }
    g_win.pipe_sd                      = static_cast<PSECURITY_DESCRIPTOR>(sd);
    g_win.pipe_acl                     = nullptr; // DACL/SACL live inside the self-relative SD
    g_win.pipe_sa.nLength              = sizeof(SECURITY_ATTRIBUTES);
    g_win.pipe_sa.lpSecurityDescriptor = g_win.pipe_sd;
    g_win.pipe_sa.bInheritHandle       = FALSE;
    g_win.ready                        = true;
    return true;
}

bool hold_win_appcontainer_profile(std::string& profile, std::string& error)
{
    if (!g_win.ready || g_win.profile_name.empty()) {
        error = "no AppContainer session to start the plugin helper in";
        return false;
    }
    std::lock_guard<std::mutex> lock(g_held_profiles_guard);
    const std::wstring          name = held_profile_event_name(g_win.profile_name);
    HeldProfile&                held = g_held_profiles[g_win.profile_name];
    if (held.event == nullptr)
        held.event = ::CreateEventW(nullptr, TRUE, FALSE, name.c_str());
    if (held.event == nullptr) {
        error = "cannot reserve the plugin's AppContainer profile (error " + std::to_string(::GetLastError()) + ")";
        g_held_profiles.erase(g_win.profile_name);
        return false;
    }
    ++held.helpers;
    profile = boost::nowide::narrow(g_win.profile_name);
    return true;
}

void share_win_appcontainer_profile_hold(const std::string& profile, void* helper_process)
{
    std::lock_guard<std::mutex> lock(g_held_profiles_guard);
    const auto                  held = g_held_profiles.find(boost::nowide::widen(profile));
    HANDLE                      copy = nullptr; // the helper's, closed when it ends
    if (held != g_held_profiles.end() &&
        !::DuplicateHandle(::GetCurrentProcess(), held->second.event, static_cast<HANDLE>(helper_process), &copy, 0, FALSE, 0))
        BOOST_LOG_TRIVIAL(warning) << "AppContainer: the plugin helper cannot hold its profile itself (error " << ::GetLastError() << ")";
}

void release_win_appcontainer_profile(const std::string& profile)
{
    std::lock_guard<std::mutex> lock(g_held_profiles_guard);
    const auto                  held = g_held_profiles.find(boost::nowide::widen(profile));
    if (held == g_held_profiles.end() || --held->second.helpers > 0)
        return;
    ::CloseHandle(held->second.event);
    g_held_profiles.erase(held);
}

bool prepare_win_appcontainer(const SandboxSpec& spec, std::string& error, const std::string& running_profile)
{
    AclWaitBudget budget(k_acl_wait_start_ms);
    if (open_win_grant_session(spec, error, boost::nowide::widen(running_profile)))
        return true;
    if (budget.timed_out)
        error = "Another EdgeSlicer is changing the folder permissions of plugins and did not finish within " +
                std::to_string(budget.limit_ms / 1000) +
                " seconds, so the plugin was not started. Try again; if it stays like this, close the other EdgeSlicer. (" + error + ")";
    return false;
}

void close_win_appcontainer()
{
    AclWaitBudget budget(k_acl_wait_close_ms);
    clear_win_state();
}

void sweep_win_acl_journal()
{
    if (!parent_acl_ops_allowed())
        return;
    resolve_apis();
    AclWaitBudget     budget(k_acl_wait_close_ms, /*each=*/true);
    const std::string live_sid = boost::nowide::narrow(sid_to_string(g_win.sid));
    for (const auto& path : journal_paths_to_sweep()) {
        JournalFileLock lock(path);
        if (!lock.ok()) {
            BOOST_LOG_TRIVIAL(error) << "AppContainer ACL journal lock failed: " << path.string();
            continue;
        }
        auto                        sessions = load_journal_sessions_at(path);
        std::vector<JournalSession> leftover;
        leftover.reserve(sessions.size());
        constexpr size_t k_max_sessions_per_sweep = 64;
        constexpr size_t k_max_grants_per_sweep   = 512;
        size_t           n_sessions               = 0;
        size_t           n_grants                 = 0;
        bool             truncated                = false;
        for (JournalSession& session : sessions) {
            if (g_win.ready && !live_sid.empty() && session.package_sid == live_sid) {
                leftover.push_back(std::move(session));
                continue;
            }
            const bool own_leftover = session.owner_pid == ::GetCurrentProcessId() && session.package_sid != live_sid &&
                                      g_unrevoked_sids.count(session.package_sid) != 0;
            if (!own_leftover && session_owner_alive(session)) {
                BOOST_LOG_TRIVIAL(info) << "AppContainer ACL journal skipped live owner pid " << session.owner_pid << " for "
                                        << session.package_sid;
                leftover.push_back(std::move(session));
                continue;
            }
            if (!session_sid_allowed(session)) {
                BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL journal dropped untrusted SID " << session.package_sid;
                continue;
            }
            if (n_sessions >= k_max_sessions_per_sweep) {
                truncated = true;
                leftover.push_back(std::move(session));
                continue;
            }
            ++n_sessions;
            PSID sid = nullptr;
            if (!session.package_sid.empty()) {
                const std::wstring wide = boost::nowide::widen(session.package_sid);
                if (!::ConvertStringSidToSidW(wide.c_str(), &sid))
                    sid = nullptr;
            }
            std::vector<DirGrant> keep;
            keep.reserve(session.grants.size());
            for (const DirGrant& grant : session.grants) {
                if (n_grants >= k_max_grants_per_sweep) {
                    truncated = true;
                    keep.push_back(grant);
                    continue;
                }
                if (acl_wait_timed_out()) {
                    keep.push_back(grant);
                    continue;
                }
                ++n_grants;
                if (!grant_path_is_actionable(grant, GrantActionSource::Journal, &session)) {
                    BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL journal skipped empty or journal-tree path: " << grant.path;
                    keep.push_back(grant);
                    continue;
                }
                if (sid) {
                    if (!revoke_one_grant(sid, grant, GrantActionSource::Journal, &session))
                        keep.push_back(grant);
                } else if (grant.low_label && grant.write) {
                    if (!restore_label_sddl(grant.path, grant.original_label, path_in_known_root(grant.path)))
                        keep.push_back(grant);
                }
            }
            if (sid)
                ::LocalFree(sid);
            if (!keep.empty()) {
                session.grants = std::move(keep);
                leftover.push_back(std::move(session));
            } else if (own_leftover) {
                g_unrevoked_sids.erase(session.package_sid);
            }
        }
        if (truncated)
            BOOST_LOG_TRIVIAL(warning) << "AppContainer ACL journal sweep truncated after " << n_sessions << " sessions / " << n_grants
                                       << " grants in " << path.string();
        persist_sessions_at(path, leftover);
    }
}

std::string shared_runtime_capability_sid()
{
    PSID sid = shared_runtime_sid();
    return sid ? boost::nowide::narrow(sid_to_string(sid)) : std::string();
}

std::uint64_t shared_runtime_ace_writes_for_testing() { return g_shared_runtime_writes.load(std::memory_order_acquire); }

// ---- Packaging -------------------------------------------------------------------------------------

bool volume_keeps_file_permissions(const std::string& path, std::string* why)
{
    namespace fs = boost::filesystem;
    if (path.empty())
        return true;
    // The nearest existing folder: a data dir that is not created yet sits on its parent's volume.
    fs::path                  probe(boost::nowide::widen(path));
    boost::system::error_code ec;
    while (!probe.empty() && !fs::exists(probe, ec))
        probe = probe.parent_path();
    if (probe.empty())
        return true;
    std::wstring volume(MAX_PATH + 1, L'\0');
    if (!::GetVolumePathNameW(probe.wstring().c_str(), volume.data(), static_cast<DWORD>(volume.size()))) {
        BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: cannot tell which drive holds " << path << " (" << ::GetLastError() << ")";
        return true;
    }
    volume.resize(std::wcslen(volume.c_str()));
    DWORD        flags = 0;
    std::wstring fs_name(MAX_PATH + 1, L'\0');
    if (!::GetVolumeInformationW(volume.c_str(), nullptr, 0, nullptr, nullptr, &flags, fs_name.data(), static_cast<DWORD>(fs_name.size()))) {
        BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: cannot read the file system of " << boost::nowide::narrow(volume) << " ("
                                   << ::GetLastError() << ")";
        return true;
    }
    if ((flags & FILE_PERSISTENT_ACLS) != 0)
        return true;
    fs_name.resize(std::wcslen(fs_name.c_str()));
    if (why)
        *why = path + " is on a " + (fs_name.empty() ? std::string("drive") : boost::nowide::narrow(fs_name) + " drive") +
               " that keeps no file permissions";
    return false;
}

namespace {

// The installed tree's roots the shared ACE belongs on, outer folder first so the inner two inherit it.
std::vector<std::string> install_tree_runtime_roots(const std::string& install_root)
{
    namespace fs = boost::filesystem;
    const fs::path root(boost::nowide::widen(install_root));
    std::vector<std::string> out;
    for (const fs::path& p : {root, root / L"python", root / L"resources"}) {
        boost::system::error_code ec;
        if (fs::is_directory(p, ec))
            out.push_back(boost::nowide::narrow(p.wstring()));
    }
    return out;
}

} // namespace

bool install_shared_runtime_acl(const std::string& install_root, std::vector<std::string>& report)
{
    resolve_apis();
    PSID sid = shared_runtime_sid();
    if (sid == nullptr) {
        report.push_back("this Windows version cannot derive the plugin runtime capability; plugins will not start from this install");
        return false;
    }
    report.push_back("plugin runtime capability " + boost::nowide::narrow(sid_to_string(sid)));
    const std::vector<std::string> roots = install_tree_runtime_roots(install_root);
    if (roots.empty()) {
        report.push_back("no such folder: " + install_root);
        return false;
    }
    AclWaitBudget budget(k_acl_wait_installer_ms);
    bool          ok = true;
    for (const std::string& path : roots) {
        std::string why;
        if (!volume_keeps_file_permissions(path, &why)) {
            report.push_back(why + ": plugins will not start from this install");
            ok = false;
            continue;
        }
        if (package_rx_kind(path, nullptr) == PackageRxKind::AllApplicationPackages) {
            report.push_back("readable by ALL APPLICATION PACKAGES already, nothing to add: " + path);
            continue;
        }
        const AclEditLock lock; // before looking: another EdgeSlicer may be half way through this tree
        if (!lock.ok()) {
            report.push_back("another EdgeSlicer is changing folder permissions, nothing done: " + path);
            ok = false;
            continue;
        }
        const SharedAce before = shared_ace_state(path, sid);
        if (before != SharedAce::None) {
            report.push_back(std::string(before == SharedAce::Explicit ? "read-only ACE already present: " : "read-only ACE inherited: ") + path);
            continue;
        }
        if (ensure_shared_runtime_grant(path, sid)) {
            report.push_back("read-only ACE added: " + path);
        } else {
            report.push_back("could not add the read-only ACE: " + path);
            ok = false;
        }
    }
    return ok;
}

bool remove_shared_runtime_acl(const std::string& install_root, std::vector<std::string>& report)
{
    resolve_apis();
    PSID sid = shared_runtime_sid();
    if (sid == nullptr) {
        report.push_back("plugin runtime capability unavailable on this Windows version: nothing to remove");
        return true;
    }
    AclWaitBudget budget(k_acl_wait_installer_ms);
    bool          ok = true;
    for (const std::string& path : install_tree_runtime_roots(install_root)) {
        const AclEditLock lock;
        if (!lock.ok()) {
            report.push_back("another EdgeSlicer is changing folder permissions, nothing done: " + path);
            ok = false;
            continue;
        }
        if (shared_ace_state(path, sid) != SharedAce::Explicit) {
            report.push_back("no explicit plugin runtime ACE: " + path);
            continue;
        }
        if (apply_dir_acl(sid, path, k_acl_ro, k_acl_inherit, REVOKE_ACCESS)) {
            report.push_back("plugin runtime ACE removed: " + path);
        } else {
            report.push_back("could not remove the plugin runtime ACE: " + path);
            ok = false;
        }
    }
    return ok;
}

int delete_all_plugin_appcontainer_profiles(std::vector<std::string>& report)
{
    resolve_apis();
    if (!p_DeleteProfile) {
        report.push_back("DeleteAppContainerProfile is not available: nothing deleted");
        return 0;
    }
    // Only EdgeSlicer.ph.* / EdgeSlicer.t.* (is_edgeslicer_profile_name) are ours.
    std::vector<std::wstring> names;
    HKEY                      key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, k_appcontainer_mappings, 0, KEY_READ, &key) == ERROR_SUCCESS) {
        for (DWORD i = 0;; ++i) {
            wchar_t sub[256];
            DWORD   sub_n = static_cast<DWORD>(std::size(sub));
            if (::RegEnumKeyExW(key, i, sub, &sub_n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            wchar_t moniker[256] = {};
            DWORD   bytes        = sizeof(moniker);
            if (::RegGetValueW(key, sub, L"Moniker", RRF_RT_REG_SZ, nullptr, moniker, &bytes) == ERROR_SUCCESS &&
                is_edgeslicer_profile_name(moniker))
                names.emplace_back(moniker);
        }
        ::RegCloseKey(key);
    }
    int deleted = 0;
    for (const std::wstring& name : names) {
        const HRESULT hr = p_DeleteProfile(name.c_str());
        if (SUCCEEDED(hr)) {
            ++deleted;
            report.push_back("deleted plugin sandbox profile " + boost::nowide::narrow(name));
        } else {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "0x%08lx", static_cast<unsigned long>(hr));
            report.push_back("could not delete plugin sandbox profile " + boost::nowide::narrow(name) + " (" + buf + ")");
        }
    }
    if (names.empty())
        report.push_back("no EdgeSlicer plugin sandbox profiles for this user");
    return deleted;
}

std::vector<std::string> win_granted_paths_for_testing()
{
    std::vector<std::string> out;
    out.reserve(g_win.grants.size());
    for (const DirGrant& g : g_win.grants)
        out.push_back(g.path);
    return out;
}

bool win_process_has_capability_for_testing(void* process, const std::string& capability_name, std::string* why)
{
    auto fail = [why](const std::string& text) {
        if (why)
            *why = text;
        return false;
    };
    resolve_apis();
    if (process == nullptr)
        return fail("no process handle");
    if (!p_DeriveCaps)
        return fail("DeriveCapabilitySidsFromName unavailable");
    const std::wstring wide(capability_name.begin(), capability_name.end());
    PSID* group_sids = nullptr;
    DWORD group_n    = 0;
    PSID* cap_sids   = nullptr;
    DWORD cap_count  = 0;
    if (!p_DeriveCaps(wide.c_str(), &group_sids, &group_n, &cap_sids, &cap_count) || cap_count == 0)
        return fail("cannot derive " + capability_name + " (error " + std::to_string(::GetLastError()) + ")");
    const std::wstring wanted = sid_to_string(cap_sids[0]);
    std::string        seen;
    bool               found = false;
    HANDLE             token = nullptr;
    if (!::OpenProcessToken(static_cast<HANDLE>(process), TOKEN_QUERY, &token)) {
        seen = "OpenProcessToken failed (error " + std::to_string(::GetLastError()) + ")";
    } else {
        DWORD size = 0;
        ::GetTokenInformation(token, TokenCapabilities, nullptr, 0, &size);
        if (size == 0) {
            seen = "TokenCapabilities size query failed (error " + std::to_string(::GetLastError()) + ")";
        } else {
            std::vector<unsigned char> buffer(size);
            if (!::GetTokenInformation(token, TokenCapabilities, buffer.data(), size, &size)) {
                seen = "TokenCapabilities failed (error " + std::to_string(::GetLastError()) + ")";
            } else {
                const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(buffer.data());
                seen               = std::to_string(groups->GroupCount) + " capabilities:";
                for (DWORD i = 0; i < groups->GroupCount; ++i) {
                    seen += " " + boost::nowide::narrow(sid_to_string(groups->Groups[i].Sid));
                    if (::EqualSid(groups->Groups[i].Sid, cap_sids[0]))
                        found = true;
                }
            }
        }
        ::CloseHandle(token);
    }
    for (DWORD i = 0; i < cap_count; ++i)
        ::LocalFree(cap_sids[i]);
    ::LocalFree(cap_sids);
    for (DWORD i = 0; i < group_n; ++i)
        ::LocalFree(group_sids[i]);
    ::LocalFree(group_sids);
    if (why)
        *why = "wanted " + boost::nowide::narrow(wanted) + "; token: " + seen;
    return found;
}

std::wstring win_current_package_sid_string_for_testing() { return sid_to_string(g_win.sid); }

std::wstring win_last_package_sid_string_for_testing() { return g_last_package_sid; }

void win_abandon_grants_for_testing()
{
    g_win.grants.clear();
    // Crash: the owner process is gone. This process is still alive in tests, so
    // clear owner fields on the journal or sweep would skip the leftover session.
    if (!g_win.journal_path.empty()) {
        JournalFileLock lock(g_win.journal_path);
        if (lock.ok()) {
            auto              all  = load_journal_sessions_at(g_win.journal_path);
            const std::string live = boost::nowide::narrow(sid_to_string(g_win.sid));
            for (JournalSession& session : all) {
                if (live.empty() || session.package_sid == live) {
                    session.owner_pid   = 0;
                    session.owner_start = 0;
                }
            }
            persist_sessions_at(g_win.journal_path, all);
        }
    }
    g_win.owner_pid   = 0;
    g_win.owner_start = 0;
    release_win_handles();
}

std::wstring win_acl_edit_mutex_name_for_testing()
{
    std::lock_guard<std::mutex> lock(g_acl_edit_mutex_guard);
    return g_acl_edit_mutex_name;
}

void win_set_acl_edit_mutex_name_for_testing(const std::wstring& name)
{
    std::lock_guard<std::mutex> lock(g_acl_edit_mutex_guard);
    g_acl_edit_mutex_name = name.empty() ? std::wstring(k_acl_edit_mutex) : name;
}

std::wstring win_acl_journal_mutex_name_for_testing(const std::string& journal) { return journal_mutex_name(journal); }

void win_set_acl_wait_for_testing(unsigned ms) { g_acl_wait_for_testing_ms.store(ms, std::memory_order_release); }

std::vector<std::string> sandbox_ungranted_folders() { return g_ungranted_folders; }

bool win_path_has_low_integrity_label(const std::string& path) { return path_has_low_integrity_label(path); }

bool win_apply_low_integrity_label_for_testing(const std::string& path) { return label_low_integrity(path); }

void win_clear_low_integrity_label(const std::string& path)
{
    g_low_label_used_copy_replace = false;
    restore_label_sddl(path, {});
}

std::string win_acl_journal_path_for_testing()
{
    if (!g_win.journal_path.empty())
        return g_win.journal_path.string();
    return acl_journal_path_for(Slic3r::data_dir()).string();
}

static void delete_profile_named(const std::wstring& name, const std::string& plugin_key)
{
    resolve_apis();
    if (!p_DeleteProfile || name.empty())
        return;
    const HRESULT hr = p_DeleteProfile(name.c_str());
    if (SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND) ||
        hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
        return;
    BOOST_LOG_TRIVIAL(warning) << "DeleteAppContainerProfile failed for " << plugin_key;
}

// Permanent uninstall of this exact plugin_key only. close/sweep/test teardown must not
// call this for a profile they did not create in this process.
void delete_win_appcontainer_profile(const std::string& plugin_key)
{
    if (plugin_key.empty())
        return;
    // Not the one an earlier version used for it: that name has no data folder in it, so it is the same for
    // every EdgeSlicer of this Windows user, and an older one does not say in any place this one can look
    // whether it runs the plugin. It holds no grant. The uninstaller takes it.
    // Not one another EdgeSlicer on this data folder runs the plugin under either: Windows does not refuse that
    // reliably, and folders its helper writes to are recognised by the profile. The uninstaller takes it.
    AclWaitBudget         budget(k_acl_wait_close_ms);
    const auto            journal_path = acl_journal_path_for(Slic3r::data_dir());
    const JournalFileLock lock(journal_path);
    if (!lock.ok() && !journal_path.empty()) {
        BOOST_LOG_TRIVIAL(warning) << "AppContainer profiles of " << plugin_key << " stay: the ACL journal is in use";
        return;
    }
    std::vector<JournalSession> sessions;
    if (!journal_path.empty())
        sessions = load_journal_sessions_at(journal_path);
    for (unsigned slot = 0; slot < k_max_profile_slots; ++slot) {
        const std::wstring name = profile_name(plugin_key, Slic3r::data_dir(), slot);
        if (!other_edgeslicer_uses(sessions, name))
            delete_profile_named(name, plugin_key);
    }
}

void delete_win_test_created_appcontainer_profile(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_created_profiles_guard);
    const auto                  created = g_created_profiles.find(plugin_key);
    if (created == g_created_profiles.end())
        return;
    for (const std::wstring& name : created->second)
        delete_profile_named(name, plugin_key);
    g_created_profiles.erase(created);
}

void delete_all_win_test_created_appcontainer_profiles(bool keep_last)
{
    std::lock_guard<std::mutex> lock(g_created_profiles_guard);
    for (auto it = g_created_profiles.begin(); it != g_created_profiles.end();) {
        std::vector<std::wstring>& names = it->second;
        names.erase(std::remove_if(names.begin(), names.end(),
                                   [&](const std::wstring& name) {
                                       if (keep_last && name == g_profile_in_use)
                                           return false;
                                       delete_profile_named(name, it->first);
                                       return true;
                                   }),
                    names.end());
        it = names.empty() ? g_created_profiles.erase(it) : std::next(it);
    }
}

void set_test_only_plugin_keys_for_testing(bool enable) { g_test_only_plugin_keys.store(enable, std::memory_order_release); }

bool win_create_appcontainer_profile_for_testing(const std::string& plugin_key, std::string& error)
{
    resolve_apis();
    if (!p_CreateProfile || plugin_key.empty()) {
        error = "CreateAppContainerProfile APIs are not available";
        return false;
    }
    const std::wstring name = profile_name(plugin_key, Slic3r::data_dir());
    if (name.empty()) {
        error = "SHA-256 is not available";
        return false;
    }
    PSID    sid = nullptr;
    HRESULT hr  = p_CreateProfile(name.c_str(), L"EdgeSlicer plugin host", L"OS sandbox for edge-plugin-host", nullptr, 0, &sid);
    if (sid != nullptr)
        ::FreeSid(sid);
    if (SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
        return true;
    error = "CreateAppContainerProfile failed";
    return false;
}

bool win_appcontainer_profile_exists_for_testing(const std::string& plugin_key)
{
    // Do not read the LOCALAPPDATA env var: REAPER (and other harnesses) redirect it, while
    // AppContainer profiles still live under the real known-folder LocalAppData.
    resolve_apis();
    if (plugin_key.empty())
        return false;
    const std::wstring name = profile_name(plugin_key, Slic3r::data_dir());
    if (name.empty())
        return false;
    namespace fs       = boost::filesystem;
    auto folder_exists = [](const fs::path& path) {
        boost::system::error_code ec;
        return fs::exists(path, ec) && !ec;
    };

    if (p_DeriveSid && p_GetAcFolder) {
        PSID sid = nullptr;
        if (SUCCEEDED(p_DeriveSid(name.c_str(), &sid)) && sid != nullptr) {
            const std::wstring sid_str = sid_to_string(sid);
            ::FreeSid(sid);
            PWSTR ac_path = nullptr;
            if (!sid_str.empty() && SUCCEEDED(p_GetAcFolder(sid_str.c_str(), &ac_path)) && ac_path != nullptr) {
                const bool exists = folder_exists(ac_path);
                ::CoTaskMemFree(ac_path);
                return exists;
            }
        } else if (sid != nullptr) {
            ::FreeSid(sid);
        }
    }

    PWSTR local = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) || local == nullptr)
        return false;
    const fs::path packages = fs::path(local) / L"Packages";
    ::CoTaskMemFree(local);
    boost::system::error_code ec;
    if (!fs::is_directory(packages, ec) || ec)
        return false;
    for (fs::directory_iterator it(packages, ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring folder = it->path().filename().wstring();
        if (folder.size() >= name.size() && ::_wcsnicmp(folder.c_str(), name.c_str(), name.size()) == 0)
            return true;
    }
    return false;
}

bool win_folder_baseline_exists_for_testing(const std::string& path)
{
    FolderBaseline baseline;
    return read_folder_baseline(path, baseline);
}

bool win_low_label_used_copy_replace_for_testing() { return g_low_label_used_copy_replace; }

std::wstring win_appcontainer_localappdata_path()
{
    resolve_apis();
    if (g_win.sid == nullptr || p_GetAcFolder == nullptr)
        return {};
    const std::wstring sid = sid_to_string(g_win.sid);
    if (sid.empty())
        return {};
    PWSTR path = nullptr;
    if (FAILED(p_GetAcFolder(sid.c_str(), &path)) || path == nullptr)
        return {};
    std::wstring out = path;
    ::CoTaskMemFree(path);
    return out;
}

std::wstring win_appcontainer_profile_name(const std::string& plugin_key, const std::string& data_dir, unsigned slot)
{
    return profile_name(plugin_key, data_dir, slot);
}

std::string data_folder_runtime_capability_sid(const std::string& data_dir)
{
    PSID              sid  = data_folder_runtime_sid(data_dir);
    const std::string text = sid ? boost::nowide::narrow(sid_to_string(sid)) : std::string();
    if (sid)
        ::LocalFree(sid);
    return text;
}

std::wstring win_legacy_appcontainer_profile_name_for_testing(const std::string& plugin_key) { return legacy_profile_name(plugin_key); }

bool win_is_plugin_profile_name_for_testing(const std::wstring& name) { return is_edgeslicer_profile_name(name); }

void* win_security_capabilities() { return g_win.ready ? g_win.attr_list : nullptr; }

void* win_pipe_security_attributes() { return g_win.ready ? &g_win.pipe_sa : nullptr; }

bool apply_win_child_sandbox(const SandboxSpec& spec, SandboxReport& report, std::string& error)
{
    report         = {};
    report.network = spec.allow_network;
    report.exec    = spec.allow_exec;
    HANDLE token   = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        error         = "OpenProcessToken failed";
        report.detail = error;
        return false;
    }
    DWORD      is_ac = 0;
    DWORD      n     = sizeof(is_ac);
    const BOOL ok    = ::GetTokenInformation(token, TokenIsAppContainer, &is_ac, n, &n);
    ::CloseHandle(token);
    if (!ok || !is_ac) {
        error         = "process is not in an AppContainer";
        report.kind   = k_sandbox_kind_none;
        report.detail = error;
        return false;
    }
    report.applied = true;
    report.kind    = k_sandbox_kind_appcontainer;
    report.detail  = "AppContainer";
    return true;
}

} // namespace Slic3r::plugin_ipc

#endif
