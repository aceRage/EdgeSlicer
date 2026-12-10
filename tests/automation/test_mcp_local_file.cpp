#include <catch2/catch.hpp>

// Edge, the MCP port: is a file the project commands read on this machine's own storage (McpLocalFile.hpp)? The
// judging is tested with tables written here, on every platform; one case asks this system about its temp folder.

#include "automation_test_utils.hpp"
#include "slic3r/GUI/Mcp/McpLocalFile.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>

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
