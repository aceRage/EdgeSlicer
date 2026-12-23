#include <catch2/catch.hpp>

// Edge, the MCP port: is a file the project commands read on this machine's own storage (McpLocalFile.hpp)? The
// judging is tested with tables written here, on every platform; one case asks this system about its temp folder.
// The walk that follows links is tested with real links in a temp folder and a probe that calls one of its folders
// another machine's: no test names a real share.

#include "automation_test_utils.hpp"
#include "slic3r/GUI/Mcp/McpLocalFile.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using namespace Slic3r::GUI::Mcp;
namespace fs = boost::filesystem;

TEST_CASE("the file systems of another machine are known by name", "[McpLocalFile]")
{
    for (const char* remote : {"nfs", "nfs4", "NFS", "smbfs", "cifs", "smb3", "afpfs", "webdav", "davfs", "ftp", "ceph", "autofs", "fuse.sshfs",
                               "fuse.rclone", "fuse.davfs2", "fuse.s3fs", "fuse.gvfsd-fuse", "fuse.kio-fuse", "fuse.curlftpfs", "fuse.smbnetfs",
                               "fuse.glusterfs", "FUSE.SSHFS"}) {
        INFO(remote);
        CHECK(is_network_fs_name(remote));
    }
    // FUSE alone says nothing: an AppImage's own files, an NTFS disk and a union of local folders are FUSE too.
    for (const char* local : {"apfs", "hfs", "ext4", "btrfs", "xfs", "tmpfs", "vfat", "exfat", "msdos", "ntfs", "overlay", "squashfs", "devfs",
                              "fuse", "fuseblk", "fuse.EdgeSlicer.AppImage", "fuse.unionfs", "fuse.mergerfs", "fuse.portal", "fuse.ntfs-3g",
                              "9p", "drvfs", "virtiofs", "vboxsf", ""}) {
        INFO(local);
        CHECK_FALSE(is_network_fs_name(local));
    }

    CHECK(is_network_fs_magic(0x6969));
    CHECK(is_network_fs_magic(0xFF534D42ULL));
    CHECK(is_network_fs_magic(0xFE534D42ULL));
    CHECK_FALSE(is_network_fs_magic(0xEF53));     // ext4
    CHECK_FALSE(is_network_fs_magic(0x65735546)); // FUSE: the name decides
    CHECK_FALSE(is_network_fs_magic(0x01021994)); // tmpfs
}

TEST_CASE("a Linux mount table is read for where each mount is and what it is", "[McpLocalFile]")
{
    const std::string text = "22 1 8:2 / / rw,relatime shared:1 - ext4 /dev/sda2 rw\n"
                             "23 22 0:21 / /proc rw,nosuid - proc proc rw\n"
                             "40 22 0:40 / /mnt/nas rw,relatime shared:5 - nfs4 nas:/export rw,vers=4.2\n"
                             "41 22 0:41 / /mnt/my\\040share rw - cifs //box/share rw\n"
                             "42 22 0:42 / /home/me/remote rw,nosuid,nodev shared:9 master:2 - fuse.sshfs me@host: rw,user_id=1000\n"
                             "43 22 0:43 / /tmp/.mount_EdgeSl rw,nosuid,nodev - fuse.EdgeSlicer.AppImage EdgeSlicer.AppImage rw\n"
                             "44 22 0:44 / /net rw - autofs -hosts rw\n"
                             "45 22 8:17 / /media/usb/ rw - vfat /dev/sdb1 rw\n"
                             "this line is not a mount\n"
                             "46 22 0:46 / /broken rw\n";
    const std::vector<MountEntry> mounts = parse_mountinfo(text);
    REQUIRE(mounts.size() == 8);
    CHECK(mounts[0].dir == "/");
    CHECK_FALSE(mounts[0].remote);
    CHECK(mounts[2].dir == "/mnt/nas");
    CHECK(mounts[2].type == "nfs4");
    CHECK(mounts[2].remote);
    CHECK(mounts[3].dir == "/mnt/my share");
    CHECK(mounts[3].remote);
    CHECK(mounts[4].type == "fuse.sshfs");
    CHECK(mounts[4].remote);
    CHECK_FALSE(mounts[5].remote);
    CHECK(mounts[6].remote);
    CHECK(mounts[7].dir == "/media/usb");
    CHECK_FALSE(mounts[7].remote);

    const auto remote = [&mounts](const char* path) {
        const MountEntry* mount = mount_of(mounts, path, false);
        REQUIRE(mount != nullptr);
        return mount->remote;
    };
    CHECK_FALSE(remote("/home/me/cube.3mf"));
    CHECK(remote("/mnt/nas/cube.3mf"));
    CHECK(remote("/mnt/nas"));
    CHECK(remote("/mnt/nas/"));
    CHECK(remote("/mnt/my share/a/cube.3mf"));
    CHECK(remote("/home/me/remote/cube.3mf"));
    CHECK(remote("/net/somehost/share/cube.3mf"));
    CHECK_FALSE(remote("/tmp/.mount_EdgeSl/resources/cube.3mf"));
    CHECK_FALSE(remote("/media/usb/cube.3mf"));
    // A folder whose name only starts like a mount's is not on it.
    CHECK_FALSE(remote("/mnt/nas2/cube.3mf"));
    CHECK_FALSE(remote("/mnt/nasty.3mf"));
    // Case counts on Linux.
    CHECK_FALSE(remote("/MNT/NAS/cube.3mf"));
    CHECK(mount_of(mounts, "relative/cube.3mf", false) == nullptr);
    CHECK(mount_of({}, "/cube.3mf", false) == nullptr);
}

TEST_CASE("a mount is found whatever the case where the volumes ignore it, and the later of two wins", "[McpLocalFile]")
{
    const std::vector<MountEntry> mounts{{"/", "apfs", false},
                                         {"/Volumes/Share", "smbfs", true},
                                         {"/Volumes/Stick", "msdos", false},
                                         {"/Volumes/Over", "apfs", false},
                                         {"/Volumes/Over", "nfs", true}};
    CHECK(mount_of(mounts, "/volumes/share/Cube.3mf", true)->remote);
    CHECK_FALSE(mount_of(mounts, "/volumes/share/Cube.3mf", false)->remote);
    CHECK_FALSE(mount_of(mounts, "/Volumes/Stick/cube.3mf", true)->remote);
    CHECK(mount_of(mounts, "/Volumes/Over/cube.3mf", true)->remote);
    CHECK(mount_of(mounts, "/Volumes/Over/cube.3mf", true)->type == "nfs");
}

TEST_CASE("this system calls its own temp folder local", "[McpLocalFile]")
{
    // A probe that could not read the system's table would call everything remote, and no file would open.
    ScopedTemporaryDir dir("edge-local");
    const fs::path     file = dir.path() / "cube.3mf";
    {
        fs::ofstream out(file);
        out << "x";
    }
    const RemoteProbe probe = system_remote_probe();
    REQUIRE(probe.by_name);
    REQUIRE(probe.by_file);
    CHECK_FALSE(probe.by_name(dir.path()));
    CHECK_FALSE(probe.by_name(file));
    CHECK_FALSE(probe.by_file(file));
#if defined(__APPLE__) || defined(__linux__)
    // A file that is not there cannot be asked about: remote, the safe answer.
    CHECK(probe.by_file(dir.path() / "missing.3mf"));
#endif
}

// ---- links: nothing follows one before its target is judged (resolve_local_file) ----

namespace {

void write_file(const fs::path& file)
{
    fs::ofstream out(file);
    out << "x";
}

// A link to a folder that needs no privilege: a junction on Windows, a symbolic link elsewhere.
bool link_folder(const fs::path& link, const fs::path& target)
{
#ifdef _WIN32
    const std::string command = "cmd /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul 2>&1";
    return std::system(command.c_str()) == 0;
#else
    boost::system::error_code ec;
    fs::create_directory_symlink(target, link, ec);
    return !ec;
#endif
}

// A symbolic link to a file. On Windows it needs a privilege or developer mode: false there without it.
bool link_file(const fs::path& link, const fs::path& target)
{
    boost::system::error_code ec;
    fs::create_symlink(target, link, ec);
    return !ec;
}

void unlink_all(const std::vector<fs::path>& links)
{
    boost::system::error_code ec;
    for (const fs::path& link : links)
        fs::remove(link, ec);
}

// A probe that calls one folder, and all in it, another machine's. It notes what it was asked by name.
struct FakeProbe
{
    fs::path                               remote_dir;
    std::shared_ptr<std::vector<fs::path>> asked = std::make_shared<std::vector<fs::path>>();

    RemoteProbe probe() const
    {
        // By name, as the real one answers: a link to the folder is not the folder until it has been read and
        // walked. The folder is known as the test wrote it and as the system resolves it (the temp folder can sit
        // behind a link).
        boost::system::error_code ec;
        const std::string         given = remote_dir.empty() ? std::string() : path_compare_key(remote_dir);
        const fs::path            real  = remote_dir.empty() ? fs::path() : fs::canonical(remote_dir, ec);
        const std::string         full  = ec || real.empty() ? given : path_compare_key(real);
        const auto                under = [given, full](const fs::path& path) {
            if (given.empty())
                return false;
            for (fs::path at = path; !at.empty() && at != at.root_path(); at = at.parent_path()) {
                const std::string key = path_compare_key(at);
                if (key == given || key == full)
                    return true;
            }
            return false;
        };
        RemoteProbe out;
        const auto  log = asked;
        out.by_name     = [under, log](const fs::path& path) {
            log->push_back(path);
            return under(path);
        };
        out.by_file = under;
        return out;
    }
};

std::string utf8(const fs::path& path) { return path_to_utf8(path); }

bool same_file(const fs::path& a, const fs::path& b)
{
    boost::system::error_code ec;
    return fs::equivalent(a, b, ec) && !ec;
}

bool goes_through(const fs::path& path, const std::string& name)
{
    for (const fs::path& part : path)
        if (part == fs::path(name))
            return true;
    return false;
}

} // namespace

TEST_CASE("a link's target is judged as text before anything follows it", "[McpLocalFile]")
{
    CHECK(check_link_target("C:\\models", true).code == "");
    CHECK(check_link_target("..\\models\\cube.3mf", true).code == "");
    CHECK(check_link_target("\\models", true).code == "");
    CHECK(check_link_target("/home/me/models", false).code == "");
    CHECK(check_link_target("../models/cube.3mf", false).code == "");
    for (bool windows : {true, false}) {
        CHECK(check_link_target("\\\\server\\share\\models", windows).code == "network_path");
        CHECK(check_link_target("//server/share/models", windows).code == "network_path");
        CHECK(check_link_target("\\??\\UNC\\server\\share", windows).code == "network_path");
        CHECK(check_link_target("\\\\?\\Volume{0}\\models", windows).code == "network_path");
        CHECK(check_link_target("", windows).code == "unresolved_link");
        CHECK(check_link_target(std::string("a\nb"), windows).code == "unresolved_link");
        CHECK(check_link_target(std::string(5000, 'a'), windows).code == "unresolved_link");
    }
    CHECK(check_link_target("D:models", true).code == "unresolved_link");
    CHECK(check_link_target("D:", true).code == "unresolved_link");
}

TEST_CASE("a plain local file resolves to itself, and what is missing or not a file is refused", "[McpLocalFile]")
{
    ScopedTemporaryDir dir("edge-walk");
    fs::create_directories(dir.path() / "models" / "folder.3mf");
    const fs::path file = dir.path() / "models" / "cube.3mf";
    write_file(file);
    FakeProbe fake;

    const LocalFile found = resolve_local_file(utf8(file), FileUse::OpenProject, fake.probe());
    CHECK(found.refusal.code == "");
    CHECK(same_file(found.path, file));
    // Each name on the way was asked about, the root first.
    REQUIRE(fake.asked->size() >= 3);
    CHECK(fake.asked->front() == file.root_path());

    // ".." and "." are walked as names, not handed to the system.
    const LocalFile dotted = resolve_local_file(utf8(dir.path() / "models" / "folder.3mf" / ".." / "." / "cube.3mf"), FileUse::OpenProject, fake.probe());
    CHECK(dotted.refusal.code == "");
    CHECK(same_file(dotted.path, file));
    CHECK_FALSE(goes_through(dotted.path, ".."));

    CHECK(resolve_local_file(utf8(dir.path() / "models" / "none.3mf"), FileUse::OpenProject, fake.probe()).refusal.code == "no_such_file");
    CHECK(resolve_local_file(utf8(dir.path() / "nowhere" / "cube.3mf"), FileUse::OpenProject, fake.probe()).refusal.code == "no_such_file");
    CHECK(resolve_local_file(utf8(dir.path() / "models" / "folder.3mf"), FileUse::OpenProject, fake.probe()).refusal.code == "no_such_file");
    // The text rules come first.
    CHECK(resolve_local_file("//server/share/cube.3mf", FileUse::OpenProject, fake.probe()).refusal.code == "network_path");
    CHECK(resolve_local_file(utf8(dir.path() / "models" / "cube.stl"), FileUse::OpenProject, fake.probe()).refusal.code == "unsupported_type");
    CHECK(resolve_local_file(utf8(file), FileUse::OpenProject, fake.probe()).path == found.path);

    // A folder the probe calls another machine's: refused, whatever is in it.
    FakeProbe remote;
    remote.remote_dir = dir.path() / "models";
    const LocalFile refused = resolve_local_file(utf8(file), FileUse::OpenProject, remote.probe());
    CHECK(refused.refusal.code == "network_path");
    CHECK(refused.path.empty());
}

TEST_CASE("a folder link is followed only to a local place", "[McpLocalFile]")
{
    ScopedTemporaryDir dir("edge-link");
    const fs::path     real  = dir.path() / "real";
    const fs::path     share = dir.path() / "share";
    fs::create_directories(real);
    fs::create_directories(share);
    write_file(real / "cube.3mf");
    write_file(share / "cube.3mf");
    const fs::path to_real    = dir.path() / "to_real";
    const fs::path to_share   = dir.path() / "to_share";
    const fs::path to_nothing = dir.path() / "to_nothing";
    const fs::path chain      = dir.path() / "chain";
    if (!link_folder(to_real, real) || !link_folder(to_share, share) || !link_folder(chain, to_real)) {
        unlink_all({to_real, to_share, chain});
        WARN("no folder link could be made here: the link cases did not run");
        return;
    }
    FakeProbe fake;
    fake.remote_dir = share;

    // Through a link to a local folder: the file it leads to, by its own path.
    const LocalFile found = resolve_local_file(utf8(to_real / "cube.3mf"), FileUse::OpenProject, fake.probe());
    CHECK(found.refusal.code == "");
    CHECK(same_file(found.path, real / "cube.3mf"));
    CHECK_FALSE(goes_through(found.path, "to_real"));

    // A link to a link.
    const LocalFile chained = resolve_local_file(utf8(chain / "cube.3mf"), FileUse::OpenProject, fake.probe());
    CHECK(chained.refusal.code == "");
    CHECK(same_file(chained.path, real / "cube.3mf"));
    CHECK_FALSE(goes_through(chained.path, "chain"));

    // Through a link to the folder the probe calls another machine's: refused, and the probe was asked about the
    // place the link leads to (not only about the link).
    fake.asked->clear();
    const LocalFile refused = resolve_local_file(utf8(to_share / "cube.3mf"), FileUse::OpenProject, fake.probe());
    CHECK(refused.refusal.code == "network_path");
    CHECK(refused.path.empty());
    bool asked_about_target = false;
    for (const fs::path& path : *fake.asked)
        asked_about_target = asked_about_target || (!goes_through(path, "to_share") && goes_through(path, "share"));
    CHECK(asked_about_target);

    // A link whose target is gone: refused, not opened.
    if (link_folder(to_nothing, dir.path() / "gone")) {
        // (mklink makes a junction to a folder that is not there; a POSIX link needs no target either.)
        CHECK(resolve_local_file(utf8(to_nothing / "cube.3mf"), FileUse::OpenProject, fake.probe()).refusal.code == "no_such_file");
    }
    unlink_all({to_real, to_share, to_nothing, chain});
}

TEST_CASE("a file link is judged by what it leads to", "[McpLocalFile]")
{
    ScopedTemporaryDir dir("edge-flink");
    fs::create_directories(dir.path() / "real");
    write_file(dir.path() / "real" / "cube.3mf");
    write_file(dir.path() / "real" / "print.gcode");
    const fs::path good     = dir.path() / "good.3mf";
    const fs::path relative = dir.path() / "relative.3mf";
    const fs::path sliced   = dir.path() / "sliced.3mf";
    const fs::path loop_a   = dir.path() / "a.3mf";
    const fs::path loop_b   = dir.path() / "b.3mf";
    const fs::path unc      = dir.path() / "unc.3mf";
    if (!link_file(good, dir.path() / "real" / "cube.3mf")) {
        WARN("no file link could be made here (Windows without the privilege): the file link cases did not run");
        return;
    }
    FakeProbe fake;
    const LocalFile found = resolve_local_file(utf8(good), FileUse::OpenProject, fake.probe());
    CHECK(found.refusal.code == "");
    CHECK(same_file(found.path, dir.path() / "real" / "cube.3mf"));
    CHECK(found.path.filename() == fs::path("cube.3mf"));

    // A target given from the link's own folder.
    REQUIRE(link_file(relative, fs::path("real") / "cube.3mf"));
    const LocalFile rel = resolve_local_file(utf8(relative), FileUse::OpenProject, fake.probe());
    CHECK(rel.refusal.code == "");
    CHECK(same_file(rel.path, dir.path() / "real" / "cube.3mf"));

    // The name of the file reached decides the type, not the link's.
    REQUIRE(link_file(sliced, dir.path() / "real" / "print.gcode"));
    CHECK(resolve_local_file(utf8(sliced), FileUse::OpenProject, fake.probe()).refusal.code == "unsupported_type");

    // Two links that lead to each other.
    REQUIRE(link_file(loop_a, loop_b));
    REQUIRE(link_file(loop_b, loop_a));
    CHECK(resolve_local_file(utf8(loop_a), FileUse::OpenProject, fake.probe()).refusal.code == "unresolved_link");

#ifndef _WIN32
    // A target that names another machine is refused as text. (Here "//server" is only a local folder name, so the
    // link is safe to make; on Windows such a link is not made, and check_link_target's own case covers the text.)
    REQUIRE(link_file(unc, "//server.invalid/share/cube.3mf"));
    CHECK(resolve_local_file(utf8(unc), FileUse::OpenProject, fake.probe()).refusal.code == "network_path");
#endif
    unlink_all({good, relative, sliced, loop_a, loop_b, unc});
}
