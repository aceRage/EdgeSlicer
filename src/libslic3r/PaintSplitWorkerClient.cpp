// Paint Split worker client (tests/design_paint_split_rust_worker.md P1): see PaintSplitWorkerClient.hpp.
#include "PaintSplitWorkerClient.hpp"

#include <boost/crc.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/process.hpp>
#ifdef _WIN32
#include <boost/process/windows.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace Slic3r {

namespace fs = boost::filesystem;
namespace bp = boost::process;
using json   = nlohmann::json;

const char* paint_split_worker_exe_name()
{
#ifdef _WIN32
    return "edgeslicer-paint-split.exe";
#else
    return "edgeslicer-paint-split";
#endif
}

namespace {

constexpr int      PSW_PROTOCOL = 1;
// Mixed into a worker-computed claim's key, so a built-in claim is never reused as a worker one, nor the reverse
// (design 1.4).
constexpr uint64_t PSW_KEY_SALT = 0x5753505750535731ull;

using Clock = std::chrono::steady_clock;
double secs_since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

uint64_t fnv(uint64_t h, const void* data, size_t n)
{
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
template<class T> uint64_t fnv_vec(uint64_t h, const std::vector<T>& v)
{
    const uint64_t n = v.size();
    h                = fnv(h, &n, sizeof(n));
    return v.empty() ? h : fnv(h, v.data(), v.size() * sizeof(T));
}

uint64_t mesh_hash(const indexed_triangle_set& its)
{
    uint64_t h = 1469598103934665603ull;
    h          = fnv_vec(h, its.vertices);
    return fnv_vec(h, its.indices);
}

uint64_t compute_region_hash(const PaintSplitRegion& r)
{
    uint64_t h = mesh_hash(r.surface);
    h          = fnv_vec(h, r.facet_comp);
    h          = fnv_vec(h, r.area);
    for (size_t c = 0; c < r.num_components(); ++c) {
        const int ok = int(r.component_ok(int(c)));
        h            = fnv(h, &ok, sizeof(ok));
    }
    return h;
}

std::string hex(uint64_t v)
{
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

// .psm (design 1.2): PSM1, u32 version 1, nv, nf, flags (bit 0: per-facet i32), nv x 3 f32, nf x 3 u32, [nf x i32], crc32.
bool write_psm(const fs::path& path, const indexed_triangle_set& its, const std::vector<int32_t>* attr)
{
    std::string b;
    b.reserve(24 + its.vertices.size() * 12 + its.indices.size() * 16);
    auto put = [&b](const void* p, size_t n) { b.append(static_cast<const char*>(p), n); };
    b.append("PSM1", 4);
    const uint32_t head[4] = { 1u, uint32_t(its.vertices.size()), uint32_t(its.indices.size()), attr != nullptr ? 1u : 0u };
    put(head, sizeof(head));
    static_assert(sizeof(Vec3f) == 12 && sizeof(stl_triangle_vertex_indices) == 12, "packed mesh");
    if (!its.vertices.empty())
        put(its.vertices.data(), its.vertices.size() * 12);
    if (!its.indices.empty())
        put(its.indices.data(), its.indices.size() * 12);
    if (attr != nullptr && !attr->empty())
        put(attr->data(), attr->size() * 4);
    boost::crc_32_type crc;
    crc.process_bytes(b.data(), b.size());
    const uint32_t c = crc.checksum();
    put(&c, 4);
    boost::nowide::ofstream f(path.string(), std::ios::binary | std::ios::trunc);
    f.write(b.data(), std::streamsize(b.size()));
    return bool(f);
}

bool read_psm(const fs::path& path, indexed_triangle_set& its, std::vector<int32_t>* attr, std::string& why)
{
    boost::nowide::ifstream f(path.string(), std::ios::binary);
    if (!f) {
        why = "cannot open " + path.filename().string();
        return false;
    }
    std::string b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (b.size() < 24 || b.compare(0, 4, "PSM1") != 0) {
        why = path.filename().string() + " is not a PSM1 file";
        return false;
    }
    uint32_t stored;
    std::memcpy(&stored, b.data() + b.size() - 4, 4);
    boost::crc_32_type crc;
    crc.process_bytes(b.data(), b.size() - 4);
    if (crc.checksum() != stored) {
        why = path.filename().string() + ": crc mismatch";
        return false;
    }
    uint32_t head[4];
    std::memcpy(head, b.data() + 4, sizeof(head));
    const size_t nv = head[1], nf = head[2];
    const bool   has_attr = (head[3] & 1u) != 0;
    if (head[0] != 1u || b.size() != 20 + nv * 12 + nf * 12 + (has_attr ? nf * 4 : 0) + 4) {
        why = path.filename().string() + ": bad size or version";
        return false;
    }
    its.vertices.resize(nv);
    its.indices.resize(nf);
    if (nv > 0)
        std::memcpy(its.vertices.data(), b.data() + 20, nv * 12);
    if (nf > 0)
        std::memcpy(its.indices.data(), b.data() + 20 + nv * 12, nf * 12);
    for (const stl_triangle_vertex_indices& t : its.indices)
        for (int k = 0; k < 3; ++k)
            if (t[k] < 0 || size_t(t[k]) >= nv) {
                why = path.filename().string() + ": index out of range";
                return false;
            }
    if (attr != nullptr) {
        attr->assign(has_attr ? nf : 0, 0);
        if (has_attr && nf > 0)
            std::memcpy(attr->data(), b.data() + 20 + nv * 12 + nf * 12, nf * 4);
    }
    return true;
}

// The output contract (design 1.3): every undirected edge used exactly twice, no face repeating an index.
bool closed_by_indices(const indexed_triangle_set& its)
{
    std::unordered_map<uint64_t, int> use;
    use.reserve(its.indices.size() * 2);
    for (const stl_triangle_vertex_indices& t : its.indices) {
        if (t[0] == t[1] || t[1] == t[2] || t[2] == t[0])
            return false;
        for (int i = 0; i < 3; ++i) {
            uint32_t a = uint32_t(t[i]), b = uint32_t(t[(i + 1) % 3]);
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

json skin_json(const PaintSplitSkinParams& p)
{
    return json{ { "depth", p.depth },
                 { "voxel", p.voxel },
                 { "smoothing", p.smoothing },
                 { "max_cells", uint64_t(p.max_cells) },
                 { "skin_refine", p.skin_refine },
                 { "root_iterations", p.root_iterations },
                 { "allow_complement", p.allow_complement },
                 { "simplify", p.simplify },
                 { "skin_smoothing", p.skin_smoothing },
                 { "skin_pin", p.skin_pin },
                 { "skin_ramp", p.skin_ramp },
                 { "skin_extra_passes", p.skin_extra_passes },
                 { "cone_deg", p.cone_deg },
                 { "cone_normal_mm", p.cone_normal_mm },
                 { "cone_ramp", p.cone_ramp },
                 { "dense", p.dense } };
}

// A refusal the worker may answer: the engine's own PaintSplitError (no fallback, D3).
bool refusal_from_name(const std::string& s, PaintSplitError& err)
{
    static const std::map<std::string, PaintSplitError> names = {
        { "NonManifold", PaintSplitError::NonManifold },   { "EmptyMask", PaintSplitError::EmptyMask },
        { "NoBoundary", PaintSplitError::NoBoundary },     { "BadComponent", PaintSplitError::BadComponent },
        { "BooleanFailed", PaintSplitError::BooleanFailed }, { "EmptyPiece", PaintSplitError::EmptyPiece },
        { "EmptyBody", PaintSplitError::EmptyBody },       { "RepairFailed", PaintSplitError::RepairFailed },
        { "VoxelFailed", PaintSplitError::VoxelFailed },
    };
    const auto it = names.find(s);
    if (it == names.end())
        return false;
    err = it->second;
    return true;
}

PaintSplitClaimStats stats_from_json(const json& j)
{
    PaintSplitClaimStats st;
    st.voxel           = j.value("voxel", 0.);
    st.near_skin_voxel = j.value("near_skin_voxel", 0.);
    st.complement      = j.value("complement", false);
    st.cells           = j.value("cells", size_t(0));
    st.samples         = j.value("samples", size_t(0));
    st.queries         = j.value("queries", size_t(0));
    st.triangles       = j.value("triangles", size_t(0));
    st.simplified      = j.value("simplified", size_t(0));
    st.setup_s         = j.value("setup_s", 0.);
    st.field_s         = j.value("field_s", 0.);
    st.mesh_s          = j.value("mesh_s", 0.);
    st.smooth_s        = j.value("smooth_s", 0.);
    st.closure         = j.value("closure", size_t(0));
    return st;
}

std::string file_tail(const fs::path& p, size_t n)
{
    boost::nowide::ifstream f(p.string(), std::ios::binary);
    if (!f)
        return {};
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return s.size() > n ? s.substr(s.size() - n) : s;
}

// Writes all of it to the pipe; false once the reader has gone (not bp::opstream: see ShowcaseEncoder.cpp).
bool pipe_write_all(bp::pipe& p, const std::string& s)
{
    try {
        const char* data = s.data();
        size_t      n    = s.size();
        while (n > 0) {
            const int w = p.write(data, int(std::min<size_t>(n, size_t(1) << 20)));
            if (w <= 0)
                return false;
            data += w;
            n -= size_t(w);
        }
        return true;
    } catch (...) {
        return false;
    }
}

// One worker process. The stdout reader is a detached thread that owns a share of this, so a pipe that never reports
// its end (a handle another child inherited) cannot block the client; death is seen through running() as well.
struct Proc
{
    bp::child               child;
    bp::pipe                in;
    bp::ipstream            out;
    std::mutex              mx;
    std::condition_variable cv;
    std::deque<std::string> lines;
    bool                    eof{ false };
#ifdef _WIN32
    HANDLE job{ nullptr };
#endif
    ~Proc()
    {
        std::error_code ec;
        if (child.valid() && child.running(ec))
            child.terminate(ec);
#ifdef _WIN32
        if (job != nullptr)
            ::CloseHandle(job);
#endif
    }
};

enum class ReplyKind { Ok, Refused, Canceled, Failed };
struct Reply
{
    ReplyKind       kind{ ReplyKind::Failed };
    json            msg;
    PaintSplitError error{ PaintSplitError::None };
    int             bad_index{ -1 };
    std::string     why;
    bool            unsupported{ false }; // Failed, but only because the worker cannot do this request yet
};

} // namespace

struct PaintSplitWorkerClient::Impl
{
    PaintSplitWorkerClient&  owner;
    PaintSplitWorkerOptions  opt;
    std::mutex               request;   // one request at a time (Show cut's thread and Apply's job share the worker)
    mutable std::mutex       state;     // the strings below
    std::shared_ptr<Proc>    proc;
    fs::path                 dir;       // the session directory
    uint64_t                 generation{ 0 };
    int                      failures{ 0 };
    std::string              hello;
    std::string              last_engine{ "worker" };
    std::string              last_failed;
    // What the worker has loaded, and the files it came from.
    uint64_t                 part_hash{ 0 }, region_hash{ 0 };
    bool                     loaded{ false };
    std::string              part_file, surface_file, part_id;
    // Show cut's claims the worker wrote: key -> file in the session directory. Only the newest set is kept on disk (a
    // fine claim set of the owner's figure is tens of MB).
    std::unordered_map<uint64_t, std::pair<std::string, bool>> claim_files;
    std::string              claims_dir;

    void drop_claims_dir(const std::string& name)
    {
        if (name.empty())
            return;
        boost::system::error_code ec;
        fs::remove_all(dir / name, ec);
        for (auto it = claim_files.begin(); it != claim_files.end();)
            it = it->second.first.rfind(name + "/", 0) == 0 ? claim_files.erase(it) : std::next(it);
    }

    Impl(PaintSplitWorkerClient& o, PaintSplitWorkerOptions&& options) : owner(o), opt(std::move(options)) {}

    void set_last_engine(const std::string& s)
    {
        std::lock_guard<std::mutex> lk(state);
        last_engine = s;
    }

    bool send(const json& j)
    {
        return proc && pipe_write_all(proc->in, j.dump() + "\n");
    }

    void kill()
    {
        if (!proc)
            return;
        std::error_code ec;
        if (proc->child.valid() && proc->child.running(ec)) {
            proc->child.terminate(ec);
            proc->child.wait(ec);
        }
        try {
            proc->in.close();
        } catch (...) {}
        proc.reset();
        owner.m_pid.store(0);
        loaded = false;
        claim_files.clear();
        claims_dir.clear();
    }

    // Waits for `want` (or an error) of `gen`; progress lines are the heartbeat.
    Reply wait_for(uint64_t gen, const std::string& want, const PaintSplitEngineControl& ctl, double silence_s)
    {
        Reply               r;
        const auto          t0          = Clock::now();
        auto                last        = t0;
        bool                cancel_sent = false;
        Clock::time_point   cancel_at;
        std::shared_ptr<Proc> p = proc;
        for (;;) {
            std::string line;
            bool        have = false, eof = false;
            {
                std::unique_lock<std::mutex> lk(p->mx);
                p->cv.wait_for(lk, std::chrono::milliseconds(100), [&p]() { return !p->lines.empty() || p->eof; });
                if (!p->lines.empty()) {
                    line = std::move(p->lines.front());
                    p->lines.pop_front();
                    have = true;
                }
                eof = p->eof;
            }
            if (have) {
                last = Clock::now();
                json m = json::parse(line, nullptr, false);
                if (m.is_discarded() || !m.is_object()) {
                    r.why = "the worker wrote something that is not JSON";
                    return r;
                }
                const std::string type = m.value("type", "");
                if (type == "progress") {
                    if (ctl.progress)
                        ctl.progress(m.value("stage", ""), m.value("fraction", 0.));
                    continue;
                }
                if (type == want && (gen == 0 || m.value("generation", uint64_t(0)) == gen)) {
                    r.kind = ReplyKind::Ok;
                    r.msg  = std::move(m);
                    return r;
                }
                if (type == "error" && (gen == 0 || m.value("generation", uint64_t(0)) == gen)) {
                    const std::string code = m.value("code", "");
                    r.bad_index            = m.value("bad_index", -1);
                    r.why                  = code + (m.value("detail", "").empty() ? "" : ": " + m.value("detail", ""));
                    if (code == "Canceled")
                        r.kind = ReplyKind::Canceled;
                    else if (refusal_from_name(code, r.error))
                        r.kind = ReplyKind::Refused;
                    else
                        r.unsupported = code == "Unsupported";
                    // else Unsupported, BadRequest, Busy, Internal: the built-in engine takes over
                    return r;
                }
                continue; // a stale answer of an earlier generation
            }
            std::error_code ec;
            if (eof || !p->child.running(ec)) {
                int code = -1;
                if (!p->child.running(ec))
                    code = p->child.exit_code();
                r.why = "the worker exited (code " + std::to_string(code) + ")";
                return r;
            }
            const bool cancel = ctl.canceled && ctl.canceled();
            if (cancel && !cancel_sent) {
                send(json{ { "type", "cancel" }, { "generation", gen } });
                cancel_sent = true;
                cancel_at   = Clock::now();
            }
            if (cancel_sent && secs_since(cancel_at) > opt.cancel_grace_s) {
                BOOST_LOG_TRIVIAL(warning) << "Paint split worker: no answer " << opt.cancel_grace_s << " s after cancel; killed";
                kill();
                r.kind = ReplyKind::Canceled;
                return r;
            }
            if (secs_since(last) > silence_s) {
                r.why = "no answer from the worker for " + std::to_string(int(silence_s)) + " s";
                return r;
            }
            if (secs_since(t0) > opt.total_timeout_s) {
                r.why = "the request took over " + std::to_string(int(opt.total_timeout_s)) + " s";
                return r;
            }
        }
    }

    // Starts the worker and shakes hands; false (with `why`) when it cannot.
    bool ensure_running(std::string& why)
    {
        if (owner.m_disabled.load()) {
            why = "disabled for this session";
            return false;
        }
        if (proc) {
            std::error_code ec;
            if (proc->child.running(ec))
                return true;
            kill();
        }
        boost::system::error_code bec;
        if (opt.exe.empty() || !fs::exists(fs::path(opt.exe), bec)) {
            why = "not found: " + opt.exe;
            owner.m_disabled.store(true);
            return false;
        }
        if (dir.empty()) {
            static std::atomic<int> counter{ 0 };
            unsigned long           self = 0;
#ifdef _WIN32
            self = ::GetCurrentProcessId();
#endif
            dir = fs::temp_directory_path(bec) / ("edgeslicer-paintsplit-" + std::to_string(self) + "-" + std::to_string(++counter));
            fs::create_directories(dir, bec);
        }
        auto p = std::make_shared<Proc>();
        try {
            bp::environment env = boost::this_process::environment();
            for (const auto& [k, v] : opt.env)
                env[k] = v;
            const std::vector<std::string> args = { "serve", "--dir", dir.string() };
            p->child = bp::child(bp::exe = opt.exe, bp::args = args, bp::std_in < p->in, bp::std_out > p->out,
                                 bp::std_err > (dir / "worker_stderr.log").string(), env
#ifdef _WIN32
                                 , bp::windows::create_no_window
#endif
            );
        } catch (const std::exception& e) {
            why = std::string("could not start: ") + e.what();
            owner.m_disabled.store(true);
            return false;
        }
#ifdef _WIN32
        // It dies with EdgeSlicer, even after a crash: the last handle to the job closes then.
        p->job = ::CreateJobObjectW(nullptr, nullptr);
        if (p->job != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!::SetInformationJobObject(p->job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli)) ||
                !::AssignProcessToJobObject(p->job, p->child.native_handle()))
                BOOST_LOG_TRIVIAL(warning) << "Paint split worker: not in a job object (error " << ::GetLastError() << ")";
        }
#endif
        std::thread([p]() {
            std::string l;
            while (std::getline(p->out, l)) {
                if (!l.empty() && l.back() == '\r')
                    l.pop_back();
                std::lock_guard<std::mutex> lk(p->mx);
                p->lines.push_back(std::move(l));
                p->cv.notify_all();
            }
            std::lock_guard<std::mutex> lk(p->mx);
            p->eof = true;
            p->cv.notify_all();
        }).detach();
        proc = p;
        owner.m_pid.store(int(p->child.id()));
        send(json{ { "type", "hello" }, { "protocol", PSW_PROTOCOL }, { "client_version", opt.client_version },
                   { "max_threads", opt.max_threads }, { "memory_mode", "normal" } });
        Reply r = wait_for(0, "hello", {}, opt.hello_timeout_s);
        if (r.kind != ReplyKind::Ok) {
            why = "no handshake: " + r.why;
            owner.m_disabled.store(true);
            kill();
            return false;
        }
        // Only the protocol must match: the engine version feeds the claim keys, not the handshake.
        if (r.msg.value("protocol", 0) != PSW_PROTOCOL) {
            why = "protocol " + std::to_string(r.msg.value("protocol", 0)) + ", this EdgeSlicer speaks " + std::to_string(PSW_PROTOCOL);
            owner.m_disabled.store(true);
            kill();
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(state);
            hello = r.msg.dump();
        }
        BOOST_LOG_TRIVIAL(info) << "Paint split worker started (pid " << owner.m_pid.load() << "): " << r.msg.dump();
        return true;
    }

    // The part and the region, written once and loaded (design 1.2: kept between requests).
    bool ensure_loaded(const indexed_triangle_set& mesh, uint64_t ph, const PaintSplitRegion& region, std::string& why)
    {
        const uint64_t rh = compute_region_hash(region);
        if (loaded && ph == part_hash && rh == region_hash)
            return true;
        boost::system::error_code ec;
        const std::string pf = "part_" + hex(ph) + ".psm";
        if (pf != part_file) {
            if (!part_file.empty())
                fs::remove(dir / part_file, ec);
            if (!write_psm(dir / pf, mesh, nullptr)) {
                why = "could not write the part";
                return false;
            }
            part_file = pf;
        }
        const std::string sf = "surface_" + hex(rh) + ".psm";
        if (sf != surface_file) {
            if (!surface_file.empty())
                fs::remove(dir / surface_file, ec);
            const std::vector<int32_t> fc(region.facet_comp.begin(), region.facet_comp.end());
            if (!write_psm(dir / sf, region.surface, &fc)) {
                why = "could not write the region";
                return false;
            }
            surface_file = sf;
        }
        json comps = json::array();
        for (size_t c = 0; c < region.num_components(); ++c)
            comps.push_back(json{ { "area", region.area[c] }, { "ok", region.component_ok(int(c)) } });
        const std::string id = hex(ph) + "-" + hex(rh);
        send(json{ { "type", "load_part" }, { "part_id", id }, { "mesh", part_file }, { "surface", surface_file }, { "components", comps } });
        Reply r = wait_for(0, "loaded", {}, opt.heartbeat_timeout_s);
        if (r.kind != ReplyKind::Ok) {
            why = "load_part: " + r.why;
            return false;
        }
        loaded      = true;
        part_hash   = ph;
        region_hash = rh;
        part_id     = id;
        return true;
    }

    // The last failing request, saved as a fixture `edgeslicer-paint-split run <dir>` replays (manifest.json, part.psm,
    // surface.psm), with the request and the worker's stderr.
    void save_failed(const json& request, const PaintSplitRegion& region, const std::string& why)
    {
        boost::system::error_code ec;
        fs::path out = opt.failed_dir.empty() ? fs::temp_directory_path(ec) / "edgeslicer-paintsplit-failed" : fs::path(opt.failed_dir);
        fs::remove_all(out, ec);
        fs::create_directories(out, ec);
        if (!part_file.empty())
            fs::copy_file(dir / part_file, out / "part.psm", fs::copy_options::overwrite_existing, ec);
        if (!surface_file.empty())
            fs::copy_file(dir / surface_file, out / "surface.psm", fs::copy_options::overwrite_existing, ec);
        fs::copy_file(dir / "worker_stderr.log", out / "worker_stderr.log", fs::copy_options::overwrite_existing, ec);
        json comps = json::array();
        for (size_t c = 0; c < region.num_components(); ++c)
            comps.push_back(json{ { "area", region.area[c] }, { "ok", region.component_ok(int(c)) } });
        const json manifest = { { "name", "failed request" }, { "note", why },        { "part", "part.psm" },
                                { "surface", "surface.psm" },  { "part_repaired", false }, { "comps", request.value("comps", json::array()) },
                                { "skin", request.value("skin", json::object()) }, { "components", comps }, { "request", request } };
        boost::nowide::ofstream((out / "manifest.json").string()) << manifest.dump(1);
        std::lock_guard<std::mutex> lk(state);
        last_failed = out.string();
    }

    // The worker is fine but cannot do this request (parameters it does not support yet): no kill, no failure.
    void declined(const std::string& what, const std::string& why)
    {
        owner.m_fallbacks.fetch_add(1);
        set_last_engine("built-in (worker failed: " + why + ")");
        BOOST_LOG_TRIVIAL(info) << "Paint split worker declined (" << why << "); using the built-in engine for " << what;
    }

    void fell_back(const std::string& what, const std::string& why, const json* request, const PaintSplitRegion* region)
    {
        owner.m_fallbacks.fetch_add(1);
        const std::string tail = dir.empty() ? std::string() : file_tail(dir / "worker_stderr.log", 2000);
        if (request != nullptr && region != nullptr && proc_started_once)
            save_failed(*request, *region, why);
        kill();
        if (++failures >= 3)
            owner.m_disabled.store(true);
        set_last_engine("built-in (worker failed: " + why + ")");
        BOOST_LOG_TRIVIAL(warning) << "Paint split worker unavailable (" << why << "); using the built-in engine for " << what
                                   << (last_failed_copy().empty() ? std::string() : "; request saved in " + last_failed_copy())
                                   << (tail.empty() ? std::string() : "; worker stderr: " + tail);
    }

    std::string last_failed_copy() const
    {
        std::lock_guard<std::mutex> lk(state);
        return last_failed;
    }

    bool proc_started_once{ false };
};

PaintSplitWorkerClient::PaintSplitWorkerClient(PaintSplitWorkerOptions options) : m(std::make_unique<Impl>(*this, std::move(options))) {}

PaintSplitWorkerClient::~PaintSplitWorkerClient()
{
    std::lock_guard<std::mutex> lk(m->request);
    if (m->proc) {
        m->send(json{ { "type", "bye" } });
        const auto      t0 = Clock::now();
        std::error_code ec;
        while (m->proc->child.running(ec) && secs_since(t0) < 1.)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        m->kill();
    }
    if (!m->dir.empty()) {
        boost::system::error_code ec;
        fs::remove_all(m->dir, ec);
    }
}

std::string PaintSplitWorkerClient::last_engine() const
{
    std::lock_guard<std::mutex> lk(m->state);
    return m->last_engine;
}

std::string PaintSplitWorkerClient::last_failed_request() const { return m->last_failed_copy(); }

std::string PaintSplitWorkerClient::worker_hello() const
{
    std::lock_guard<std::mutex> lk(m->state);
    return m->hello;
}

PaintSplitMultiPieces PaintSplitWorkerClient::split(const indexed_triangle_set& mesh, const PaintSplitRegion& region, const std::vector<int>& comps,
                                                    const PaintSplitSkinParams& skin, const std::vector<std::shared_ptr<const PaintSplitClaim>>& cached,
                                                    const PaintSplitEngineControl& ctl)
{
    PaintSplitMultiPieces out;
    // The engine's own refusals of its input, exactly as paint_split_assign_nearest_multi() gives them.
    if (region.error != PaintSplitError::None) {
        out.error = region.error;
        return out;
    }
    for (size_t k = 0; k < comps.size(); ++k)
        if (!region.component_ok(comps[k])) {
            out.error     = PaintSplitError::BadComponent;
            out.bad_index = int(k);
            return out;
        }
    if (comps.empty()) {
        out.error = PaintSplitError::EmptyMask;
        return out;
    }

    std::lock_guard<std::mutex> lk(m->request);
    std::string                 why;
    auto builtin = [&]() { return paint_split_builtin_engine()->split(mesh, region, comps, skin, cached, ctl); };
    if (!m->ensure_running(why)) {
        m->fell_back("this Apply", why, nullptr, nullptr);
        return builtin();
    }
    m->proc_started_once = true;
    const uint64_t ph    = mesh_hash(mesh);
    if (!m->ensure_loaded(mesh, ph, region, why)) {
        m->fell_back("this Apply", why, nullptr, nullptr);
        return builtin();
    }
    const size_t n   = comps.size();
    const uint64_t gen = ++m->generation;
    // Show cut's claims the worker computed and still has on disk, when their keys match this pass.
    json         given = json::array();
    PaintSplitPart key_part;
    key_part.hash = ph;
    for (size_t k = 0; k < n; ++k) {
        json g = nullptr;
        if (k < cached.size() && cached[k] && cached[k]->key != 0) {
            uint64_t want = paint_split_claim_key(key_part, region, comps[k], paint_split_pass_params(skin, comps, k)) ^ PSW_KEY_SALT;
            if (want == 0)
                want = 1;
            const auto it = m->claim_files.find(cached[k]->key);
            if (cached[k]->key == want && it != m->claim_files.end())
                g = json{ { "file", it->second.first }, { "complement", it->second.second } };
        }
        given.push_back(g);
    }
    const std::string out_name = "split_" + std::to_string(gen);
    const json req = { { "type", "split" }, { "generation", gen }, { "part_id", m->part_id }, { "comps", comps },
                       { "skin", skin_json(skin) }, { "out", out_name }, { "given", given } };
    if (!m->send(req)) {
        m->fell_back("this Apply", "the worker's input is closed", &req, &region);
        return builtin();
    }
    Reply r = m->wait_for(gen, "split_result", ctl, m->opt.heartbeat_timeout_s);
    if (r.kind == ReplyKind::Canceled) {
        m->set_last_engine("worker (canceled)");
        out.error = PaintSplitError::BooleanFailed; // the caller saw its own cancel and drops this
        return out;
    }
    if (r.kind == ReplyKind::Refused) {
        m->set_last_engine("worker");
        out.error     = r.error;
        out.bad_index = r.bad_index;
        BOOST_LOG_TRIVIAL(info) << "Paint split worker refused: " << r.why;
        return out;
    }
    if (r.kind == ReplyKind::Failed) {
        if (r.unsupported)
            m->declined("this Apply", r.why);
        else
            m->fell_back("this Apply", r.why, &req, &region);
        return builtin();
    }

    // The result, read straight into the pieces (the part is not held a second time).
    try {
        return read_split_result(r.msg, n, out_name, req, region, out) ? out : builtin();
    } catch (const std::exception& e) {
        m->fell_back("this Apply", std::string("unreadable result: ") + e.what(), &req, &region);
        return builtin();
    }
}

bool PaintSplitWorkerClient::read_split_result(const nlohmann::json& res, size_t n, const std::string& out_name, const nlohmann::json& req,
                                               const PaintSplitRegion& region, PaintSplitMultiPieces& out)
{
    std::string                 bad;
    std::vector<int32_t>        attr;
    auto read = [&](const std::string& name, indexed_triangle_set& its, std::vector<uint8_t>& from_source) {
        if (!bad.empty())
            return;
        std::string e;
        if (!read_psm(m->dir / name, its, &attr, e)) {
            bad = e;
            return;
        }
        if (!closed_by_indices(its)) {
            bad = "output contract: " + name + " is not closed by its indices";
            return;
        }
        from_source.resize(its.indices.size());
        for (size_t f = 0; f < its.indices.size(); ++f)
            from_source[f] = f < attr.size() && attr[f] >= 0 ? 1 : 0;
    };
    const json pieces = res.value("pieces", json::array());
    if (pieces.size() != n)
        bad = "the worker returned " + std::to_string(pieces.size()) + " pieces for " + std::to_string(n) + " regions";
    out.pieces.resize(n);
    out.pieces_from_source.resize(n);
    for (size_t k = 0; k < n && bad.empty(); ++k)
        read(pieces[k].get<std::string>(), out.pieces[k], out.pieces_from_source[k]);
    read(res.value("body", ""), out.body, out.body_from_source);
    const json loose = res.value("loose", json::array());
    out.loose.resize(loose.size());
    out.loose_from_source.resize(loose.size());
    for (size_t i = 0; i < loose.size() && bad.empty(); ++i)
        read(loose[i].get<std::string>(), out.loose[i], out.loose_from_source[i]);
    boost::system::error_code ec;
    if (!bad.empty()) {
        m->fell_back("this Apply", bad, &req, &region);
        fs::remove_all(m->dir / out_name, ec);
        return false;
    }
    fs::remove_all(m->dir / out_name, ec);

    out.piece_volume        = res.value("piece_volume", std::vector<double>());
    out.piece_volume.resize(n, 0.);
    out.body_volume         = res.value("body_volume", 0.);
    out.loose_volume        = res.value("loose_volume", 0.);
    out.source_volume       = res.value("source_volume", 0.);
    out.returned_components = res.value("returned_components", 0);
    out.claims_reused       = res.value("claims_reused", 0);
    for (const json& w : res.value("warnings", json::array())) {
        const std::string s = w.get<std::string>();
        if (s == "LoosePieces")
            out.warnings.push_back(PaintSplitWarning::LoosePieces);
        else if (s == "VolumeMismatch")
            out.warnings.push_back(PaintSplitWarning::VolumeMismatch);
        else if (s == "Repaired")
            out.warnings.push_back(PaintSplitWarning::Repaired);
    }
    const json times = res.value("times", json::array());
    out.times.resize(n);
    for (size_t k = 0; k < n && k < times.size(); ++k) {
        out.times[k].field  = times[k].value("field", 0.);
        out.times[k].mesh   = times[k].value("mesh", 0.);
        out.times[k].smooth = times[k].value("smooth", 0.);
        out.times[k].cut    = times[k].value("cut", 0.);
    }
    const json total = res.value("total", json::object());
    out.total.repair = total.value("repair", 0.);
    out.total.field  = total.value("field", 0.);
    out.total.mesh   = total.value("mesh", 0.);
    out.total.smooth = total.value("smooth", 0.);
    out.total.cut    = total.value("cut", 0.);
    const json cl = res.value("claims", json::array());
    out.claims.resize(n);
    for (size_t k = 0; k < n && k < cl.size(); ++k)
        out.claims[k] = stats_from_json(cl[k]);
    m->set_last_engine("worker");
    BOOST_LOG_TRIVIAL(info) << "Paint split worker: " << n << " region(s), worker peak " << res.value("peak_rss_mb", 0.) << " MB, "
                            << out.loose.size() << " rest piece(s), " << out.claims_reused << " claim(s) reused";
    return true;
}

std::vector<std::shared_ptr<const PaintSplitClaim>> PaintSplitWorkerClient::claims(const PaintSplitPart& part, const PaintSplitRegion& region,
                                                                                   const std::vector<int>& comps, const PaintSplitSkinParams& base,
                                                                                   std::vector<double>* seconds)
{
    const size_t n       = comps.size();
    auto         builtin = [&]() { return paint_split_builtin_engine()->claims(part, region, comps, base, seconds); };
    auto         empty   = [&]() {
        std::vector<std::shared_ptr<const PaintSplitClaim>> v(n);
        for (auto& c : v) {
            auto e            = std::make_shared<PaintSplitClaim>();
            e->stats.canceled = true;
            c                 = e;
        }
        if (seconds != nullptr)
            seconds->assign(n, 0.);
        return v;
    };
    if (n == 0 || !part.ok)
        return builtin();
    std::lock_guard<std::mutex> lk(m->request);
    std::string                 why;
    if (!m->ensure_running(why)) {
        m->fell_back("Show cut", why, nullptr, nullptr);
        return builtin();
    }
    m->proc_started_once = true;
    const uint64_t ph    = mesh_hash(part.mesh);
    if (!m->ensure_loaded(part.mesh, ph, region, why)) {
        m->fell_back("Show cut", why, nullptr, nullptr);
        return builtin();
    }
    const uint64_t    gen      = ++m->generation;
    const std::string out_name = "claims_" + std::to_string(gen);
    const json req = { { "type", "claims" }, { "generation", gen }, { "part_id", m->part_id }, { "comps", comps },
                       { "skin", skin_json(base) }, { "out", out_name } };
    if (!m->send(req)) {
        m->fell_back("Show cut", "the worker's input is closed", &req, &region);
        return builtin();
    }
    PaintSplitEngineControl ctl;
    const std::atomic<bool>* cancel = base.cancel;
    ctl.canceled                    = [cancel]() { return cancel != nullptr && cancel->load(); };
    Reply r = m->wait_for(gen, "claims_result", ctl, m->opt.heartbeat_timeout_s);
    if (r.kind == ReplyKind::Canceled) {
        m->drop_claims_dir(out_name);
        return empty();
    }
    if (r.kind == ReplyKind::Refused) {
        BOOST_LOG_TRIVIAL(info) << "Paint split worker refused Show cut: " << r.why;
        m->drop_claims_dir(out_name);
        return empty();
    }
    if (r.kind == ReplyKind::Failed) {
        if (r.unsupported)
            m->declined("Show cut", r.why);
        else
            m->fell_back("Show cut", r.why, &req, &region);
        return builtin();
    }
    const json list = r.msg.value("claims", json::array());
    if (list.size() != n) {
        m->fell_back("Show cut", "wrong number of claims", &req, &region);
        return builtin();
    }
    std::vector<std::shared_ptr<const PaintSplitClaim>> out(n);
    std::vector<double>                                 secs(n, 0.);
    PaintSplitPart                                      key_part;
    key_part.hash = ph;
    for (size_t k = 0; k < n; ++k) {
        auto        c    = std::make_shared<PaintSplitClaim>();
        std::string file = list[k].value("file", ""), e;
        if (!read_psm(m->dir / file, c->mesh, nullptr, e)) {
            m->fell_back("Show cut", e, &req, &region);
            return builtin();
        }
        c->complement = list[k].value("complement", false);
        c->stats      = stats_from_json(list[k].value("stats", json::object()));
        secs[k]       = c->stats.setup_s + c->stats.field_s + c->stats.mesh_s + c->stats.smooth_s;
        if (!c->mesh.indices.empty()) {
            c->key = paint_split_claim_key(key_part, region, comps[k], paint_split_pass_params(base, comps, k)) ^ PSW_KEY_SALT;
            if (c->key == 0)
                c->key = 1;
            m->claim_files[c->key] = { file, c->complement };
        }
        out[k] = c;
    }
    if (seconds != nullptr)
        *seconds = std::move(secs);
    if (m->claims_dir != out_name)
        m->drop_claims_dir(m->claims_dir);
    m->claims_dir = out_name;
    m->set_last_engine("worker");
    return out;
}

} // namespace Slic3r
