// Texture path resolution for models that name external files (FBX / glTF texture references).
// A crafted model must not make us probe a network share or read a file outside its folder
// (review 2026-12-17, finding n).

#include <catch2/catch.hpp>

#include "libslic3r/Format/ResourcePathUtils.hpp"
#include "libslic3r/Format/OBJ.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <string>

namespace fs = boost::filesystem;
using Slic3r::resource_path::path_is_within;
using Slic3r::resource_path::resolve_external_resource_path;

namespace {

struct ResourceDirs
{
    fs::path root;
    fs::path model;   // the model file's folder
    fs::path outside; // a sibling folder the model must not reach

    ResourceDirs()
    {
        root    = fs::temp_directory_path() / fs::unique_path("edge_respath_%%%%-%%%%-%%%%");
        model   = root / "model";
        outside = root / "outside";
        fs::create_directories(model / "tex");
        fs::create_directories(outside);
        touch(model / "tex" / "albedo.png");
        touch(model / "next_to_model.png");
        touch(outside / "secret.png");
    }
    ~ResourceDirs()
    {
        boost::system::error_code ec;
        fs::remove_all(root, ec);
    }

    static void touch(const fs::path &p)
    {
        boost::nowide::ofstream f(p.string(), std::ios::binary);
        f << "png";
    }
};

bool same_file(const fs::path &a, const fs::path &b)
{
    boost::system::error_code ec;
    return !a.empty() && fs::equivalent(a, b, ec) && !ec;
}

} // namespace

TEST_CASE("Texture path: a relative path inside the model folder resolves", "[ResourcePath]")
{
    ResourceDirs d;
    const fs::path expected = d.model / "tex" / "albedo.png";
    CHECK(same_file(resolve_external_resource_path(d.model, "tex/albedo.png"), expected));
    CHECK(same_file(resolve_external_resource_path(d.model, "tex\\albedo.png"), expected));
    // A ".." that stays inside the folder is fine.
    CHECK(same_file(resolve_external_resource_path(d.model, "tex/../tex/albedo.png"), expected));
    // Percent-encoded, as in a glTF URI.
    CHECK(same_file(resolve_external_resource_path(d.model, "tex/albedo%2Epng"), expected));
}

TEST_CASE("Texture path: UNC, device and remote file URIs are refused", "[ResourcePath]")
{
    ResourceDirs d;
    // .invalid (RFC 2606) never resolves, so even a regression would not reach a real host.
    CHECK(resolve_external_resource_path(d.model, "\\\\edge-test.invalid\\share\\secret.png").empty());
    CHECK(resolve_external_resource_path(d.model, "//edge-test.invalid/share/secret.png").empty());
    CHECK(resolve_external_resource_path(d.model, "\\\\?\\UNC\\edge-test.invalid\\share\\secret.png").empty());
    CHECK(resolve_external_resource_path(d.model, "file://edge-test.invalid/share/secret.png").empty());

    // A UNC path still finds a texture of the same name saved next to the model (local only)...
    CHECK(same_file(resolve_external_resource_path(d.model, "\\\\edge-test.invalid\\share\\next_to_model.png"),
                    d.model / "next_to_model.png"));
    // ...but a remote file URI gets no fallback at all.
    CHECK(resolve_external_resource_path(d.model, "file://edge-test.invalid/share/next_to_model.png").empty());
}

TEST_CASE("Texture path: paths outside the model folder are refused", "[ResourcePath]")
{
    ResourceDirs d;
    CHECK(resolve_external_resource_path(d.model, "../outside/secret.png").empty());
    CHECK(resolve_external_resource_path(d.model, "..\\outside\\secret.png").empty());
    CHECK(resolve_external_resource_path(d.model, "tex/../../outside/secret.png").empty());
    const std::string absolute_outside = (d.outside / "secret.png").string();
    CHECK(resolve_external_resource_path(d.model, absolute_outside).empty());
    CHECK(resolve_external_resource_path(d.model, "file:///" + (d.outside / "secret.png").generic_string()).empty());

    // An artist's absolute path is the common FBX case: the texture sits next to the model under
    // the same name, and the basename fallback finds it there.
    CHECK(same_file(resolve_external_resource_path(d.model, "C:/Users/artist/textures/next_to_model.png"),
                    d.model / "next_to_model.png"));
    // An absolute path inside the model folder is still accepted as it is.
    CHECK(same_file(resolve_external_resource_path(d.model, (d.model / "tex" / "albedo.png").string()),
                    d.model / "tex" / "albedo.png"));
}

TEST_CASE("Texture path: lexical containment", "[ResourcePath]")
{
    const fs::path base = fs::absolute(fs::path("edge_base_dir")).lexically_normal();
    CHECK(path_is_within(base, (base / "a" / "b.png").lexically_normal()));
    CHECK(path_is_within(base, (base / "a" / ".." / "b.png").lexically_normal()));
    CHECK_FALSE(path_is_within(base, (base / ".." / "b.png").lexically_normal()));
    CHECK_FALSE(path_is_within(base, (base.parent_path() / "edge_base_dir_sibling" / "b.png").lexically_normal()));
}

namespace {

void write_text(const fs::path &p, const std::string &text)
{
    boost::nowide::ofstream f(p.string(), std::ios::binary);
    f << text;
}

// One triangle using material `mtl`, its material library named by `mtllib`.
Slic3r::ObjInfo load_obj_with_mtllib(const fs::path &obj, const std::string &mtllib)
{
    write_text(obj, "mtllib " + mtllib + "\nv 0 0 0\nv 10 0 0\nv 0 10 0\nusemtl red\nf 1 2 3\n");
    Slic3r::TriangleMesh mesh;
    Slic3r::ObjInfo      info;
    std::string          message;
    REQUIRE(Slic3r::load_obj(obj.string().c_str(), &mesh, info, message));
    return info;
}

} // namespace

// MCP 2026-12-19: project_import reads .obj now. Its mtllib line is taken only from the OBJ's folder: a UNC
// name is never probed (a .mtl of that file name next to the OBJ is used), and one outside the folder is not read.
TEST_CASE("OBJ mtllib is read only from the OBJ's folder", "[ResourcePath]")
{
    ResourceDirs d;
    write_text(d.model / "colors.mtl", "newmtl red\nKd 1 0 0\n");
    write_text(d.outside / "secret.mtl", "newmtl red\nKd 0 1 0\n");

    SECTION("relative name next to the OBJ") {
        const Slic3r::ObjInfo info = load_obj_with_mtllib(d.model / "a.obj", "colors.mtl");
        REQUIRE(info.face_colors.size() == 1);
        CHECK(info.face_colors.front()[0] == Approx(1.f));
    }
    SECTION("UNC name: never probed, the same file name next to the OBJ is used") {
        const Slic3r::ObjInfo info = load_obj_with_mtllib(d.model / "b.obj", "\\\\edge-test.invalid\\share\\colors.mtl");
        REQUIRE(info.face_colors.size() == 1);
        CHECK(info.face_colors.front()[0] == Approx(1.f));
    }
    SECTION("outside the folder: not read") {
        const Slic3r::ObjInfo relative = load_obj_with_mtllib(d.model / "c.obj", "../outside/secret.mtl");
        CHECK(relative.face_colors.empty());
        const Slic3r::ObjInfo absolute = load_obj_with_mtllib(d.model / "d.obj", (d.outside / "secret.mtl").string());
        CHECK(absolute.face_colors.empty());
    }
}
