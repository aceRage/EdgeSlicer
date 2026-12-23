// Paint Split Rust worker, P1 (tests/design_paint_split_rust_worker.md 4.2): the C++ client against the worker this
// tree built (edgeslicer-paint-split.exe; CMake passes its path as PAINT_SPLIT_WORKER_EXE, EDGESLICER_PAINT_SPLIT_WORKER
// overrides it). Apply and Show cut through the worker against the built-in engine (O1-O3, O8; parity is P2), and the
// failure paths of D3: a missing worker, a protocol mismatch, a crash, a hang, a kill mid-request and a broken result
// fall back to the built-in engine; a cancel stops the worker without one; an Unsupported request falls back.
// The worker faults come from its PSW_FAULT test switch.
#include <catch2/catch.hpp>

#include <libslic3r/PaintSplit.hpp>
#include <libslic3r/PaintSplitEngine.hpp>
#include <libslic3r/PaintSplitWorkerClient.hpp>
#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/TriangleSelector.hpp>

#include <boost/filesystem.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinRel;

namespace {

using PswClock = std::chrono::steady_clock;
double psw_secs(PswClock::time_point t) { return std::chrono::duration<double>(PswClock::now() - t).count(); }

std::string psw_exe()
{
    if (const char* e = std::getenv("EDGESLICER_PAINT_SPLIT_WORKER"); e != nullptr && *e != 0)
        return e;
#ifdef PAINT_SPLIT_WORKER_EXE
    return PAINT_SPLIT_WORKER_EXE;
#else
    return {};
#endif
}

// When this tree built the worker it must be there; otherwise (a build without cargo) the cases have nothing to run.
bool psw_available()
{
    const std::string exe = psw_exe();
#ifdef PAINT_SPLIT_WORKER_EXE
    INFO("worker: " << exe);
    REQUIRE(boost::filesystem::exists(exe));
    return true;
#else
    return !exe.empty() && boost::filesystem::exists(exe);
#endif
}

indexed_triangle_set psw_ring_cylinder(double r, double z0, double z1, int rings, int seg)
{
    const double         pi = 3.14159265358979323846;
    indexed_triangle_set its;
    for (int k = 0; k <= rings; ++k)
        for (int i = 0; i < seg; ++i) {
            const double a = 2. * pi * double(i) / double(seg);
            its.vertices.emplace_back(float(r * std::cos(a)), float(r * std::sin(a)), float(z0 + (z1 - z0) * double(k) / double(rings)));
        }
    auto V = [seg](int k, int i) { return k * seg + (i % seg); };
    for (int k = 0; k < rings; ++k)
        for (int i = 0; i < seg; ++i) {
            its.indices.emplace_back(V(k, i), V(k, i + 1), V(k + 1, i + 1));
            its.indices.emplace_back(V(k, i), V(k + 1, i + 1), V(k + 1, i));
        }
    const int bottom = int(its.vertices.size());
    its.vertices.emplace_back(0.f, 0.f, float(z0));
    const int top = int(its.vertices.size());
    its.vertices.emplace_back(0.f, 0.f, float(z1));
    for (int i = 0; i < seg; ++i) {
        its.indices.emplace_back(bottom, V(0, i + 1), V(0, i));
        its.indices.emplace_back(top, V(rings, i), V(rings, i + 1));
    }
    return its;
}

// A cylinder with a wavy band round its side and its top cap: two components, one pass.
struct PswFixture
{
    indexed_triangle_set mesh;
    PaintSplitRegion     region;
    std::vector<int>     comps;
    PaintSplitSkinParams skin;
};
PswFixture psw_fixture()
{
    PswFixture f;
    f.mesh = psw_ring_cylinder(8., 0., 24., 24, 32);
    TriangleMesh     tm(f.mesh);
    TriangleSelector sel(tm);
    for (int i = 0; i < int(f.mesh.indices.size()); ++i) {
        const auto& t  = f.mesh.indices[i];
        const Vec3d g  = (f.mesh.vertices[t[0]] + f.mesh.vertices[t[1]] + f.mesh.vertices[t[2]]).cast<double>() / 3.;
        const double th = std::atan2(g.y(), g.x());
        const bool  side = std::hypot(g.x(), g.y()) > 4.;
        if ((side && g.z() > 8. + 1.2 * std::sin(2. * th) && g.z() < 14.) || g.z() > 23.9)
            sel.set_facet(i, EnforcerBlockerType::ENFORCER);
    }
    f.region = paint_split_region(f.mesh, sel.serialize());
    for (size_t c = 0; c < f.region.num_components(); ++c)
        if (f.region.component_ok(int(c)))
            f.comps.push_back(int(c));
    f.skin.voxel = 0.8;
    return f;
}

PaintSplitWorkerOptions psw_options(const std::string& fault, const std::string& failed_dir)
{
    PaintSplitWorkerOptions o;
    o.exe            = psw_exe();
    o.client_version = "libslic3r_tests";
    o.failed_dir     = failed_dir;
    if (!fault.empty())
        o.env.emplace_back("PSW_FAULT", fault);
    return o;
}

std::string psw_failed_dir(const char* name)
{
    return (boost::filesystem::temp_directory_path() / ("edgeslicer_psw_test_failed_" + std::string(name))).string();
}

bool psw_closed(const indexed_triangle_set& its)
{
    std::map<uint64_t, int> use;
    for (const auto& t : its.indices) {
        if (t[0] == t[1] || t[1] == t[2] || t[0] == t[2])
            return false;
        for (int k = 0; k < 3; ++k) {
            uint32_t a = uint32_t(t[k]), b = uint32_t(t[(k + 1) % 3]);
            if (a > b)
                std::swap(a, b);
            ++use[(uint64_t(a) << 32) | b];
        }
    }
    for (const auto& [e, n] : use)
        if (n != 2)
            return false;
    return !its.indices.empty();
}

// O1-O3 and O8 of the design's oracle against the built-in engine's result.
void psw_check_like(const PaintSplitMultiPieces& w, const PaintSplitMultiPieces& c)
{
    REQUIRE(w.ok());
    REQUIRE(w.pieces.size() == c.pieces.size());                       // O1
    CHECK(w.loose.size() == c.loose.size());
    for (size_t k = 0; k < w.pieces.size(); ++k) {
        CAPTURE(k, w.piece_volume[k], c.piece_volume[k]);
        CHECK(std::abs(w.piece_volume[k] - c.piece_volume[k]) <= std::max(0.005 * c.piece_volume[k], 5.)); // O2
        CHECK(psw_closed(w.pieces[k]));                                // O8
        REQUIRE(w.pieces_from_source[k].size() == w.pieces[k].indices.size());
        size_t skin = 0;
        for (uint8_t s : w.pieces_from_source[k])
            skin += s;
        CHECK(skin > 0);                                               // skin and cut faces both present
        CHECK(skin < w.pieces[k].indices.size());
    }
    CHECK(std::abs(w.body_volume - c.body_volume) <= std::max(0.005 * c.body_volume, 5.));
    CHECK(psw_closed(w.body));
    double sum = w.body_volume + w.loose_volume;                       // O3
    for (double v : w.piece_volume)
        sum += v;
    CHECK_THAT(sum, WithinRel(w.source_volume, 1e-5));
    CHECK_THAT(w.source_volume, WithinRel(c.source_volume, 1e-6));
}

bool psw_starts_with(const std::string& s, const std::string& p) { return s.rfind(p, 0) == 0; }

} // namespace

TEST_CASE("Paint split worker: Apply and Show cut through the worker give the built-in engine's pieces", "[PaintSplitWorker]")
{
    if (!psw_available()) {
        SUCCEED("worker not built");
        return;
    }
    const PswFixture f = psw_fixture();
    REQUIRE(f.region.error == PaintSplitError::None);
    REQUIRE(f.comps.size() == 2);
    const auto                  t0 = PswClock::now();
    const PaintSplitMultiPieces c  = paint_split_assign_nearest_multi(f.mesh, f.region, f.comps, f.skin);
    const double                tc = psw_secs(t0);
    REQUIRE(c.ok());

    PaintSplitWorkerClient      client(psw_options("", psw_failed_dir("ok")));
    int                         progress = 0;
    PaintSplitEngineControl     ctl;
    ctl.progress = [&progress](const std::string&, double) { ++progress; };
    const auto                  t1 = PswClock::now();
    const PaintSplitMultiPieces w  = client.split(f.mesh, f.region, f.comps, f.skin, {}, ctl);
    const double                tw = psw_secs(t1);
    CHECK(client.last_engine() == "worker");
    CHECK(client.fallbacks() == 0);
    CHECK(!client.disabled());
    CHECK(client.worker_hello().find("\"protocol\":1") != std::string::npos);
    psw_check_like(w, c);

    // Show cut's claims through the worker, keyed, then reused by Apply: the same pieces again.
    const PaintSplitPart part = paint_split_prepare_part(f.mesh);
    REQUIRE(part.ok);
    std::vector<double>  secs;
    const auto           claims = client.claims(part, f.region, f.comps, f.skin, &secs);
    REQUIRE(claims.size() == 2);
    for (const auto& cl : claims) {
        REQUIRE(cl);
        CHECK(!cl->mesh.indices.empty());
        CHECK(cl->key != 0);
    }
    // A worker claim never passes for a built-in one: the built-in engine computes its own.
    const PaintSplitMultiPieces cb = paint_split_assign_nearest_multi(f.mesh, f.region, f.comps, f.skin, claims);
    CHECK(cb.claims_reused == 0);
    const PaintSplitMultiPieces wr = client.split(f.mesh, f.region, f.comps, f.skin, claims, {});
    CHECK(wr.claims_reused == 2);
    psw_check_like(wr, c);
    CHECK(wr.pieces[0].indices.size() == w.pieces[0].indices.size()); // the worker is deterministic (O9)
    WARN("built-in " << tc << " s, worker " << tw << " s (" << progress << " heartbeats), " << w.loose.size() << " rest piece(s)");
}

TEST_CASE("Paint split worker: a crash, a hang, a kill and a broken result fall back to the built-in engine", "[PaintSplitWorker][slow]")
{
    if (!psw_available()) {
        SUCCEED("worker not built");
        return;
    }
    const PswFixture f = psw_fixture();
    REQUIRE(f.region.error == PaintSplitError::None);
    const PaintSplitMultiPieces c = paint_split_assign_nearest_multi(f.mesh, f.region, f.comps, f.skin);
    REQUIRE(c.ok());

    SECTION("crash mid-request")
    {
        const std::string      dir = psw_failed_dir("crash");
        PaintSplitWorkerClient client(psw_options("crash", dir));
        const auto             w = client.split(f.mesh, f.region, f.comps, f.skin, {}, {});
        psw_check_like(w, c);
        CHECK(psw_starts_with(client.last_engine(), "built-in (worker failed"));
        CHECK(client.fallbacks() == 1);
        CHECK(!client.disabled()); // a crash is per request: the next one starts a new worker
        // The request is on disk, as a fixture `edgeslicer-paint-split run <dir>` replays.
        CHECK(client.last_failed_request() == dir);
        CHECK(boost::filesystem::exists(boost::filesystem::path(dir) / "manifest.json"));
        CHECK(boost::filesystem::exists(boost::filesystem::path(dir) / "part.psm"));
        CHECK(boost::filesystem::exists(boost::filesystem::path(dir) / "surface.psm"));
        boost::filesystem::remove_all(dir);
    }
    SECTION("hang: no heartbeat")
    {
        PaintSplitWorkerOptions o = psw_options("hang", psw_failed_dir("hang"));
        o.heartbeat_timeout_s     = 1.5;
        PaintSplitWorkerClient client(std::move(o));
        const auto             t0 = PswClock::now();
        const auto             w  = client.split(f.mesh, f.region, f.comps, f.skin, {}, {});
        psw_check_like(w, c);
        CHECK(psw_starts_with(client.last_engine(), "built-in (worker failed: no answer"));
        CHECK(psw_secs(t0) < 15.);
        CHECK(client.pid() == 0); // killed
        boost::filesystem::remove_all(psw_failed_dir("hang"));
    }
    SECTION("killed mid-request")
    {
        PaintSplitWorkerClient client(psw_options("slow=20", psw_failed_dir("kill")));
        std::atomic<bool>      killed{ false };
        std::thread            killer([&]() {
            // As the owner's Task Manager would: once the request is under way.
            const auto t0 = PswClock::now();
            while (psw_secs(t0) < 10.) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                if (const int pid = client.pid(); pid != 0 && psw_secs(t0) > 1.) {
#ifdef _WIN32
                    if (HANDLE h = ::OpenProcess(PROCESS_TERMINATE, FALSE, DWORD(pid)); h != nullptr) {
                        killed = ::TerminateProcess(h, 9) != 0;
                        ::CloseHandle(h);
                    }
#endif
                    return;
                }
            }
        });
        const auto w = client.split(f.mesh, f.region, f.comps, f.skin, {}, {});
        killer.join();
#ifdef _WIN32
        CHECK(killed.load());
#endif
        psw_check_like(w, c);
        CHECK(psw_starts_with(client.last_engine(), "built-in (worker failed: the worker exited"));
        boost::filesystem::remove_all(psw_failed_dir("kill"));
    }
    SECTION("a result that is not closed breaks the output contract")
    {
        PaintSplitWorkerClient client(psw_options("badout", psw_failed_dir("badout")));
        const auto             w = client.split(f.mesh, f.region, f.comps, f.skin, {}, {});
        psw_check_like(w, c);
        CHECK(psw_starts_with(client.last_engine(), "built-in (worker failed: output contract"));
        boost::filesystem::remove_all(psw_failed_dir("badout"));
    }
}

TEST_CASE("Paint split worker: missing, mismatched and unsupported fall back; cancel stops the worker", "[PaintSplitWorker][slow]")
{
    const PswFixture f = psw_fixture();
    REQUIRE(f.region.error == PaintSplitError::None);
    const PaintSplitMultiPieces c = paint_split_assign_nearest_multi(f.mesh, f.region, f.comps, f.skin);
    REQUIRE(c.ok());

    SECTION("missing worker: the session uses the built-in engine")
    {
        PaintSplitWorkerOptions o = psw_options("", psw_failed_dir("missing"));
        o.exe                     = (boost::filesystem::temp_directory_path() / "no_such_dir_psw" / paint_split_worker_exe_name()).string();
        PaintSplitWorkerClient client(std::move(o));
        const auto             w = client.split(f.mesh, f.region, f.comps, f.skin, {}, {});
        psw_check_like(w, c);
        CHECK(client.disabled());
        CHECK(psw_starts_with(client.last_engine(), "built-in (worker failed: not found"));
        // Show cut too, with built-in keys Apply's built-in engine accepts.
        const PaintSplitPart part   = paint_split_prepare_part(f.mesh);
        const auto           claims = client.claims(part, f.region, f.comps, f.skin);
        const auto           again  = client.split(f.mesh, f.region, f.comps, f.skin, claims, {});
        CHECK(again.claims_reused == int(f.comps.size()));
    }
    if (!psw_available()) {
        SUCCEED("worker not built");
        return;
    }
    SECTION("protocol mismatch: the session uses the built-in engine")
    {
        PaintSplitWorkerClient client(psw_options("protocol", psw_failed_dir("protocol")));
        const auto             w = client.split(f.mesh, f.region, f.comps, f.skin, {}, {});
        psw_check_like(w, c);
        CHECK(client.disabled());
        CHECK(psw_starts_with(client.last_engine(), "built-in (worker failed: protocol 999"));
    }
    SECTION("cancel: the worker stops, no fallback")
    {
        PaintSplitWorkerClient  client(psw_options("slow=20", psw_failed_dir("cancel")));
        const auto              t0 = PswClock::now();
        PaintSplitEngineControl ctl;
        ctl.canceled = [t0]() { return psw_secs(t0) > 1.; };
        const auto w = client.split(f.mesh, f.region, f.comps, f.skin, {}, ctl);
        CHECK(!w.ok());
        CHECK(psw_secs(t0) < 1. + 3.5);
        CHECK(client.last_engine() == "worker (canceled)");
        CHECK(client.fallbacks() == 0);
        // The session goes on: the next request is served by the worker (the slow fault only delays it).
    }
    SECTION("unsupported parameters go to the built-in engine")
    {
        PaintSplitWorkerClient client(psw_options("", psw_failed_dir("unsupported")));
        PaintSplitSkinParams   sk = f.skin;
        sk.cone_normal_mm         = 1.; // regional cone normals: not ported to the worker yet
        const auto w              = client.split(f.mesh, f.region, f.comps, sk, {}, {});
        REQUIRE(w.ok());
        CHECK(psw_starts_with(client.last_engine(), "built-in (worker failed: Unsupported"));
        CHECK(!client.disabled());
        boost::filesystem::remove_all(psw_failed_dir("unsupported"));
    }
}
