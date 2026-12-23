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

// What a link (a symbolic link, or a junction on Windows) says it leads to, judged as text before anything follows
// it: a target on another machine or a device (\\server\share, //server/share, \??\...), one with a control
// character, an empty one, and on Windows one that names a drive without a folder ("D:x") are refused. Codes:
// network_path, unresolved_link.
FileRefusal check_link_target(const std::string& target, bool windows = kWindowsPaths);

struct LocalFile
{
    boost::filesystem::path path;    // the file with every link followed; empty when refused
    FileRefusal             refusal; // why not
};

// The caller's path as an existing local file. The text is judged first (check_read_path). Then the path is walked
// one name at a time from its root, and nothing follows a link before the link's target is judged: each name is
// asked about with `probe.by_name`, then looked at without following it; a link is read, its target judged as text
// (check_link_target) and walked in its place. So a link, a junction or a mapped drive that leads to another machine
// is refused before that machine is contacted, and a path that cannot be resolved is refused, not opened. The file
// the walk ends at is judged again as a path (its own name decides the type, not the link's) and asked about with
// `probe.by_file`. Codes, besides check_read_path's: network_path, no_such_file, unresolved_link (a link that cannot
// be read, more than 40 links, a target that is refused).
// Not covered: a link changed between this walk and the read that follows it; whoever can do that has the user's
// own files already.
LocalFile resolve_local_file(const std::string& given, FileUse use, const RemoteProbe& probe, bool windows = kWindowsPaths);

}}} // namespace Slic3r::GUI::Mcp
