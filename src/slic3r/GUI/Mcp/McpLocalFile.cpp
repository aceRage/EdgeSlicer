#include "libslic3r/AsciiCtype.hpp"
#include "McpLocalFile.hpp"
#include "McpPaths.hpp"

#include <boost/filesystem/operations.hpp>

#include <algorithm>
#include <deque>
#include <memory>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#elif defined(__linux__)
#include <fstream>
#include <sstream>
#include <sys/vfs.h>
#endif

namespace Slic3r { namespace GUI { namespace Mcp {

namespace fs = boost::filesystem;

namespace {

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
    return s;
}

// "\040" and the like in a mountinfo field: three octal digits for a space, tab, newline or backslash.
std::string unescape_mount_field(const std::string& field)
{
    std::string out;
    for (size_t i = 0; i < field.size(); ++i) {
        const auto octal = [&field](size_t at) { return at < field.size() && field[at] >= '0' && field[at] <= '7'; };
        if (field[i] == '\\' && octal(i + 1) && octal(i + 2) && octal(i + 3)) {
            out += char((field[i + 1] - '0') * 64 + (field[i + 2] - '0') * 8 + (field[i + 3] - '0'));
            i += 3;
        } else
            out += field[i];
    }
    return out;
}

std::string without_trailing_separators(std::string path)
{
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    return path;
}

std::vector<std::string> split_spaces(const std::string& line)
{
    std::vector<std::string> out;
    size_t                   at = 0;
    while (at < line.size()) {
        const size_t end = line.find(' ', at);
        if (end != at)
            out.push_back(line.substr(at, end == std::string::npos ? std::string::npos : end - at));
        if (end == std::string::npos)
            break;
        at = end + 1;
    }
    return out;
}

#if defined(__APPLE__) || defined(__linux__)
// The answer by name from a table read once.
bool remote_by_table(const std::vector<MountEntry>& mounts, const fs::path& path, bool fold_case)
{
    const MountEntry* mount = mount_of(mounts, path_to_utf8(path), fold_case);
    return mount == nullptr || mount->remote;
}
#endif

#if defined(__APPLE__)
bool mac_mount_is_remote(const struct statfs& info) { return (info.f_flags & MNT_LOCAL) == 0 || is_network_fs_name(info.f_fstypename); }

std::vector<MountEntry> read_mounts()
{
    std::vector<MountEntry> out;
    // MNT_NOWAIT: what the system already knows, no mount is asked anything.
    int count = ::getfsstat(nullptr, 0, MNT_NOWAIT);
    if (count <= 0)
        return out;
    std::vector<struct statfs> list(size_t(count) + 8);
    count = ::getfsstat(list.data(), int(list.size() * sizeof(struct statfs)), MNT_NOWAIT);
    for (int i = 0; i < count; ++i)
        out.push_back({without_trailing_separators(list[size_t(i)].f_mntonname), list[size_t(i)].f_fstypename, mac_mount_is_remote(list[size_t(i)])});
    return out;
}
#elif defined(__linux__)
std::vector<MountEntry> read_mounts()
{
    std::ifstream     file("/proc/self/mountinfo");
    std::stringstream text;
    text << file.rdbuf();
    return parse_mountinfo(text.str());
}
#endif

} // namespace

bool is_network_fs_name(const std::string& type)
{
    const std::string name = lower(type);
    static const char* const whole[] = {"nfs", "nfs3", "nfs4", "smbfs", "smb", "smb2", "smb3", "cifs", "afpfs", "afp", "webdav", "davfs", "davfs2",
                                        "ftp", "ncpfs", "ncp", "afs", "coda", "ceph", "glusterfs", "lustre", "autofs"};
    for (const char* w : whole)
        if (name == w)
            return true;
    // A FUSE mount says what it is in its subtype.
    if (name.compare(0, 5, "fuse.") != 0)
        return false;
    const std::string        sub     = name.substr(5);
    // By how the subtype starts, not by what it holds: "unionfs" holds "nfs" and is local.
    static const char* const starts[] = {"sshfs", "rclone", "davfs", "webdav", "s3fs", "gcsfuse", "goofys", "blobfuse", "curlftpfs", "ftp",
                                         "smb", "cifs", "nfs", "gluster", "ceph", "gvfsd", "kio", "afp", "juicefs", "seaweedfs"};
    for (const char* s : starts)
        if (sub.compare(0, std::char_traits<char>::length(s), s) == 0)
            return true;
    return false;
}

bool is_network_fs_magic(unsigned long long magic)
{
    switch (magic) {
    case 0x6969ULL:     // NFS
    case 0x517BULL:     // SMB
    case 0xFF534D42ULL: // CIFS
    case 0xFE534D42ULL: // SMB2
    case 0x73757245ULL: // Coda
    case 0x564CULL:     // NCP
    case 0x5346414FULL: // AFS
    case 0x00C36400ULL: // Ceph
        return true;
    default: return false;
    }
}

std::vector<MountEntry> parse_mountinfo(const std::string& text)
{
    // "36 35 98:0 /root /mount/point options [optional fields] - type source super-options"
    std::vector<MountEntry> out;
    size_t                  at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        const std::vector<std::string> fields = split_spaces(text.substr(at, end - at));
        at                                    = end + 1;
        const auto dash = std::find(fields.begin(), fields.end(), "-");
        if (fields.size() < 7 || dash == fields.end() || dash - fields.begin() < 6 || dash + 1 == fields.end())
            continue;
        const std::string dir = without_trailing_separators(unescape_mount_field(fields[4]));
        if (dir.empty() || dir[0] != '/')
            continue;
        const std::string type = *(dash + 1);
        out.push_back({dir, type, is_network_fs_name(type)});
    }
    return out;
}

const MountEntry* mount_of(const std::vector<MountEntry>& mounts, const std::string& path, bool fold_case)
{
    const auto        key   = [fold_case](const std::string& s) { return fold_case ? lower(s) : s; };
    const std::string asked = key(without_trailing_separators(path));
    const MountEntry* best  = nullptr;
    for (const MountEntry& mount : mounts) {
        const std::string dir   = key(mount.dir);
        const bool        above = dir == "/" ? !asked.empty() && asked[0] == '/' :
                                               asked.compare(0, dir.size(), dir) == 0 && (asked.size() == dir.size() || asked[dir.size()] == '/');
        if (above && (best == nullptr || mount.dir.size() >= best->dir.size()))
            best = &mount;
    }
    return best;
}

FileRefusal check_link_target(const std::string& target, bool windows)
{
    const auto sep = [](char c) { return c == '/' || c == '\\'; };
    if (target.empty())
        return FileRefusal{"unresolved_link", "A link on the way to that file leads nowhere"};
    if (target.size() > 4096)
        return FileRefusal{"unresolved_link", "A link on the way to that file has a target that is too long"};
    for (unsigned char c : target)
        if (c < 0x20 || c == 0x7f)
            return FileRefusal{"unresolved_link", "A link on the way to that file has a control character in its target"};
    if ((target.size() >= 2 && sep(target[0]) && sep(target[1])) || target.compare(0, 4, "\\??\\") == 0)
        return FileRefusal{"network_path", "A link on the way to that file leads to another machine or a device: copy the file to a local folder first"};
    if (windows && target.size() >= 2 && target[1] == ':' && (target.size() == 2 || !sep(target[2])))
        return FileRefusal{"unresolved_link", "A link on the way to that file names a drive without a folder"};
    return {};
}

LocalFile resolve_local_file(const std::string& given, FileUse use, const RemoteProbe& probe, bool windows)
{
    const auto refused = [](FileRefusal refusal) { return LocalFile{fs::path(), std::move(refusal)}; };
    const auto remote  = [&refused] {
        return refused(FileRefusal{"network_path", "That path is on another machine, or leads to one: copy the file to a local folder first"});
    };
    const auto missing = [&refused, &given](const char* what) { return refused(FileRefusal{"no_such_file", std::string(what) + given}); };

    if (FileRefusal refusal = check_read_path(given, use, windows))
        return refused(std::move(refusal));
    const fs::path asked = path_from_utf8(given);

    const fs::path dot("."), dotdot("..");
    // The names still to walk, and the link-free path walked so far.
    std::deque<fs::path> rest;
    const auto           push_front = [&rest, &dot](const fs::path& relative) {
        std::vector<fs::path> names;
        for (const fs::path& name : relative)
            if (!name.empty() && name != dot && name != fs::path("/") && name != fs::path("\\"))
                names.push_back(name);
        rest.insert(rest.begin(), names.begin(), names.end());
    };
    fs::path walked = asked.root_path();
    if (walked.empty() || !asked.has_root_directory())
        return refused(FileRefusal{"relative_path", "Give the file's full path"});
    push_front(asked.relative_path());
    if (probe.by_name(walked))
        return remote();

    boost::system::error_code ec;
    fs::file_status           last;
    int                       links = 0;
    while (!rest.empty()) {
        const fs::path name = rest.front();
        rest.pop_front();
        if (name == dotdot) {
            if (walked != walked.root_path())
                walked = walked.parent_path();
            continue;
        }
        const fs::path next = walked / name;
        if (probe.by_name(next))
            return remote();
        last = fs::symlink_status(next, ec);
        if (ec || last.type() == fs::file_not_found || last.type() == fs::status_error)
            return missing("No such file: ");
        if (last.type() != fs::symlink_file) {
            walked = next;
            continue;
        }
        if (++links > 40)
            return refused(FileRefusal{"unresolved_link", "Too many links on the way to that file"});
        const fs::path target = fs::read_symlink(next, ec);
        if (ec)
            return refused(FileRefusal{"unresolved_link", "A link on the way to that file could not be read, so it is not followed"});
        if (FileRefusal refusal = check_link_target(path_to_utf8(target), windows))
            return refused(std::move(refusal));
        if (target.has_root_directory()) {
            // "\folder" on Windows is on the drive the link is on.
            walked = target.has_root_name() ? target.root_path() : walked.root_path();
            if (probe.by_name(walked))
                return remote();
        }
        push_front(target.relative_path());
    }

    if (FileRefusal refusal = check_read_path(path_to_utf8(walked), use, windows))
        return refused(std::move(refusal));
    if (probe.by_name(walked) || probe.by_file(walked))
        return remote();
    // A file kept by a sync client can be a reparse point that is not a link: it is read like any file.
    last = fs::status(walked, ec);
    if (ec || !(fs::is_regular_file(last) || last.type() == fs::reparse_file))
        return missing("Not a file: ");
    return LocalFile{walked, {}};
}

RemoteProbe system_remote_probe()
{
    RemoteProbe probe;
#if defined(_WIN32)
    // The drive type is kept by the system for each drive letter: asking does not contact a mapped drive's machine.
    probe.by_name = [](const fs::path& path) {
        const std::wstring root = path.root_path().wstring();
        if (root.empty())
            return true;
        const UINT type = ::GetDriveTypeW(root.c_str());
        return type == DRIVE_REMOTE || type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN;
    };
    probe.by_file = probe.by_name;
#elif defined(__APPLE__)
    const auto mounts = std::make_shared<const std::vector<MountEntry>>(read_mounts());
    probe.by_name     = [mounts](const fs::path& path) { return remote_by_table(*mounts, path, true); };
    probe.by_file     = [](const fs::path& path) {
        struct statfs info;
        return ::statfs(path.c_str(), &info) != 0 || mac_mount_is_remote(info);
    };
#elif defined(__linux__)
    const auto mounts = std::make_shared<const std::vector<MountEntry>>(read_mounts());
    probe.by_name     = [mounts](const fs::path& path) { return remote_by_table(*mounts, path, false); };
    probe.by_file     = [mounts](const fs::path& path) {
        struct statfs info;
        return ::statfs(path.c_str(), &info) != 0 || is_network_fs_magic(static_cast<unsigned long long>(info.f_type) & 0xFFFFFFFFULL) ||
               remote_by_table(*mounts, path, false);
    };
#else
    // No way to ask here: nothing is called remote, as before.
    probe.by_name = [](const fs::path&) { return false; };
    probe.by_file = probe.by_name;
#endif
    return probe;
}

}}} // namespace Slic3r::GUI::Mcp
