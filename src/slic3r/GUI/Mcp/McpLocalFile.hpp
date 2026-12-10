#pragma once

#include "McpFileRules.hpp"

#include <boost/filesystem/path.hpp>

#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// Edge, the MCP port: is a file the project commands are asked to read on this machine's own storage? Not in
// OrcaSlicer (#17819). McpFileRules.hpp judges the text of a path; this file asks the system, and keeps what it asks
// apart from how the answer is judged so the judging is tested on every platform.
//
// Which mounts count as another machine's:
//  - Windows: the drive type of the path's root (a mapped drive is DRIVE_REMOTE). A \\server\share path never gets
//    here: the text rule refuses it.
//  - macOS: a mount without the MNT_LOCAL flag, which is the system's own answer and covers smbfs, nfs, afpfs,
//    webdav, autofs and macFUSE mounts without a name list; the names below are checked as well.
//  - Linux: the mount's type in /proc/self/mountinfo, by name. A FUSE mount is judged by its subtype
//    ("fuse.sshfs"), never by FUSE alone: an AppImage's own files and an NTFS or exFAT disk are FUSE mounts too.
//    Left as local on purpose: 9p, drvfs, virtiofs, vboxsf and vmhgfs (a virtual machine's view of its host's disk,
//    which is where WSL keeps C:).
// An automount point (autofs) counts as remote: looking inside it is what makes the system mount the share.

struct MountEntry
{
    std::string dir;            // where it is mounted, UTF-8, no trailing separator ("/" for the root)
    std::string type;           // the file system's type as the system names it ("apfs", "nfs4", "fuse.sshfs")
    bool        remote = false; // judged when the table is read
};

// True for the type names of file systems kept on another machine, upper or lower case.
bool is_network_fs_name(const std::string& type);

// True for the statfs f_type numbers of the Linux network file systems (NFS, SMB, CIFS, SMB2, Coda, NCP, AFS,
// Ceph). FUSE has one number for every kind, so it is not here: the mount table's name decides.
bool is_network_fs_magic(unsigned long long magic);

// The mounts of a Linux /proc/self/mountinfo text, in its order, `remote` set by the type's name. A line that does
// not parse is left out.
std::vector<MountEntry> parse_mountinfo(const std::string& text);

// The mount `path` (absolute, UTF-8, '/' separators) is on: the longest `dir` that is the path or a folder above it,
// the later one of two that are the same. nullptr when none is. `fold_case` compares ASCII letters without case, for
// macOS, whose volumes mostly do.
const MountEntry* mount_of(const std::vector<MountEntry>& mounts, const std::string& path, bool fold_case);

// What the reading commands ask about a path. Both answer true when they cannot tell.
struct RemoteProbe
{
    // Is this path, by its name alone, on another machine's storage? Asked before the path is touched, so it must
    // not contact anything: the drive type on Windows, the mount table elsewhere.
    std::function<bool(const boost::filesystem::path&)> by_name;
    // Is this existing file, which no link leads through any more, on another machine's storage? The system is
    // asked about the file itself (statfs), which catches a mount the name missed (another spelling of its folder).
    std::function<bool(const boost::filesystem::path&)> by_file;
};

// The probe of this system. It reads the mount table once, when made: make one for each call.
RemoteProbe system_remote_probe();

}}} // namespace Slic3r::GUI::Mcp
