#include "libslic3r/AsciiCtype.hpp"
#include "McpToken.hpp"
#include "McpPaths.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <random>
#include <sstream>
#include <string>

#include <map>
#include <mutex>
#include <set>

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Slic3r { namespace GUI { namespace Mcp {

namespace fs = boost::filesystem;

namespace {

// Folders mcp_dir() could not make private, with the reason, and the folders it has seen. Both under private_mutex().
std::map<fs::path, std::string>& private_errors()
{
    static std::map<fs::path, std::string> errors;
    return errors;
}

std::mutex& private_mutex()
{
    static std::mutex mutex;
    return mutex;
}

bool is_token(const std::string& s)
{
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}

int current_pid()
{
#ifdef _WIN32
    return int(GetCurrentProcessId());
#else
    return int(getpid());
#endif
}

// A process that exists but belongs to another user still counts: the question is whether the pid is taken.
bool process_running(int pid)
{
    if (pid <= 0)
        return false;
#ifdef _WIN32
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (process == nullptr)
        return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD      code    = 0;
    const bool running = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return running;
#else
    return ::kill(pid_t(pid), 0) == 0 || errno == EPERM;
#endif
}

} // namespace

std::string random_token()
{
    std::random_device rd;
    std::string        out;
    out.reserve(64);
    static const char* hex = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        const unsigned v = rd() & 0xFFu;
        out.push_back(hex[v >> 4]);
        out.push_back(hex[v & 0xF]);
    }
    return out;
}

bool restrict_to_owner(const fs::path& dir, std::string& err)
{
#ifdef _WIN32
    // One entry, for the user this process runs as, inherited by everything inside; and "protected", so nothing is
    // inherited from the folder above. The data folder of a test copy is wherever --datadir points, where the
    // folder above may be readable by every user of the computer.
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        err = "cannot read this process's user";
        return false;
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::string buffer(size, '\0');
    LPWSTR      sid = nullptr;
    const bool  got = size != 0 && GetTokenInformation(token, TokenUser, &buffer[0], size, &size) &&
                     ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(&buffer[0])->User.Sid, &sid);
    CloseHandle(token);
    if (!got) {
        err = "cannot read this process's user";
        return false;
    }
    const std::wstring sddl = std::wstring(L"D:PAI(A;OICI;FA;;;") + sid + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
        err = "cannot build the access list";
        return false;
    }
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl    = nullptr;
    DWORD result = ERROR_INVALID_ACL;
    if (GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted) && present && dacl != nullptr) {
        std::wstring name = dir.wstring();
        result = SetNamedSecurityInfoW(&name[0], SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                                       nullptr, dacl, nullptr);
    }
    LocalFree(descriptor);
    if (result != ERROR_SUCCESS) {
        // A drive without access lists (FAT, some network shares) ends here.
        err = "cannot make " + path_to_utf8(dir) + " private to this user (error " + std::to_string(result) + ")";
        return false;
    }
    return true;
#else
    if (::chmod(dir.string().c_str(), 0700) != 0) {
        err = "cannot make " + path_to_utf8(dir) + " private to this user";
        return false;
    }
    return true;
#endif
}

fs::path mcp_dir(const fs::path& datadir)
{
    const fs::path dir = datadir / "mcp";
    boost::system::error_code ec;
    if (!fs::exists(dir, ec))
        fs::create_directories(dir, ec);
    // Once per folder and process, also for a folder an earlier version made without it. A failure is left to
    // mcp_dir_private_error(): the endpoint reports it and goes on, since the folder is still the caller's scratch one.
    static std::set<fs::path>   done;
    std::lock_guard<std::mutex> lock(private_mutex());
    if (done.insert(dir).second) {
        std::string err;
        if (!restrict_to_owner(dir, err))
            private_errors()[dir] = err;
    }
    return dir;
}

std::string mcp_dir_private_error(const fs::path& datadir)
{
    const fs::path dir = mcp_dir(datadir);
    std::lock_guard<std::mutex> lock(private_mutex());
    const auto                  it = private_errors().find(dir);
    return it == private_errors().end() ? std::string() : it->second;
}

bool write_private_file(const fs::path& path, const std::string& content, std::string& err)
{
    fs::path tmp = path;
    tmp += ".tmp-" + random_token().substr(0, 8);
#ifndef _WIN32
    const int fd = ::open(tmp.string().c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        err = "cannot create " + path_to_utf8(tmp);
        return false;
    }
    const char* data = content.data();
    std::size_t left = content.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, data, left);
        if (n <= 0) {
            ::close(fd);
            ::unlink(tmp.string().c_str());
            err = "cannot write " + path_to_utf8(tmp);
            return false;
        }
        data += n;
        left -= std::size_t(n);
    }
    ::close(fd);
#else
    // The file inherits the folder's access list, which mcp_dir() makes this user's alone. A file written elsewhere
    // gets whatever its folder gives it.
    {
        boost::nowide::ofstream out(path_to_utf8(tmp).c_str(), std::ios::binary | std::ios::trunc);
        if (!out) {
            err = "cannot create " + path_to_utf8(tmp);
            return false;
        }
        out << content;
    }
#endif
    boost::system::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        err = "cannot replace " + path_to_utf8(path);
        return false;
    }
    return true;
}

std::string load_or_create_token(const fs::path& datadir, std::string& err)
{
    const fs::path file = mcp_dir(datadir) / "token";
    boost::system::error_code ec;
    if (fs::exists(file, ec)) {
        boost::nowide::ifstream in(path_to_utf8(file).c_str());
        std::string             token;
        std::getline(in, token);
        token.erase(std::remove_if(token.begin(), token.end(), [](unsigned char c) { return Slic3r::is_ascii_space(c); }), token.end());
        if (is_token(token))
            return token;
    }
    return regenerate_token(datadir, err);
}

std::string regenerate_token(const fs::path& datadir, std::string& err)
{
    const std::string token = random_token();
    if (!write_private_file(mcp_dir(datadir) / "token", token + "\n", err))
        return {};
    return token;
}

fs::path discovery_path(const fs::path& datadir, const std::string& instance)
{
    const fs::path dir = datadir / "mcp";
    // The prefix keeps a name such as "nul" from being a device's, and an instance's folder from being mcp/in or mcp/out.
    return (instance.empty() ? dir : dir / ("instance-" + instance)) / "server.json";
}

bool write_discovery(const fs::path& datadir, const nlohmann::json& info, std::string& err, const std::string& instance)
{
    mcp_dir(datadir); // private to this user, and so is what is made inside it
    const fs::path file = discovery_path(datadir, instance);
    boost::system::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    return write_private_file(file, info.dump(2) + "\n", err);
}

nlohmann::json load_discovery(const fs::path& datadir, const std::string& instance)
{
    boost::nowide::ifstream in(path_to_utf8(discovery_path(datadir, instance)).c_str());
    if (!in)
        return nullptr;
    nlohmann::json info = nlohmann::json::parse(in, nullptr, false);
    return info.is_object() ? info : nlohmann::json();
}

void remove_discovery(const fs::path& datadir, const std::string& instance)
{
    // A file that does not parse names no owner and is removed.
    const nlohmann::json info = load_discovery(datadir, instance);
    if (info.is_object() && info.value("pid", 0) != current_pid())
        return;
    boost::system::error_code ec;
    fs::remove(discovery_path(datadir, instance), ec);
}

bool discovery_held_by_other(const fs::path& datadir, int port)
{
    const nlohmann::json info = load_discovery(datadir);
    if (!info.is_object() || info.value("port", 0) != port)
        return false;
    const int pid = info.value("pid", 0);
    return pid != current_pid() && process_running(pid);
}

}}} // namespace Slic3r::GUI::Mcp
