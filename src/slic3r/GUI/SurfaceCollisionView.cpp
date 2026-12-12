#include <glad/gl.h>

#include "SurfaceCollisionView.hpp"

#include "3DScene.hpp"
#include "Camera.hpp"
#include "GLShader.hpp"
#include "GUI_App.hpp"
#include "Plater.hpp"

#include "libslic3r/CoalescingWorker.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/SurfaceCollision.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Slic3r {
namespace GUI {

namespace surface_collision_view_detail {

// Same band as the bed's sinking contour (GLVolume::SinkingContours::HalfWidth, 0.015 mm lift).
constexpr double HalfWidth = 0.25;
constexpr double Lift      = 0.015;

const ColorRGBA TOUCH_COLOR = { 0.0f, 0.75f, 1.0f, 1.0f };
const ColorRGBA CROSS_COLOR = { 1.0f, 0.2f, 0.1f, 1.0f };
const ColorRGBA FILL_COLOR  = { 0.0f, 0.75f, 1.0f, 0.45f };

using MeshPtr  = std::shared_ptr<const TriangleMesh>;
using Snapshot = std::vector<std::pair<MeshPtr, Transform3d>>;

void hash_combine(size_t &seed, size_t value) { seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2); }

size_t signature(const Snapshot &snapshot)
{
    size_t seed = 0x5c0111de;
    for (const auto &[mesh, trafo] : snapshot) {
        hash_combine(seed, std::hash<const void *>()(mesh.get()));
        const double *m = trafo.matrix().data();
        for (int i = 0; i < 16; ++i)
            hash_combine(seed, std::hash<double>()(m[i]));
    }
    // 0 means "nothing built / submitted".
    return seed == 0 ? 1 : seed;
}

void add_quad(GLModel::Geometry &g, const Vec3d &p0, const Vec3d &p1, const Vec3d &p2, const Vec3d &p3)
{
    const unsigned int base = unsigned(g.vertices_count());
    g.add_vertex(Vec3f(p0.cast<float>()));
    g.add_vertex(Vec3f(p1.cast<float>()));
    g.add_vertex(Vec3f(p2.cast<float>()));
    g.add_vertex(Vec3f(p3.cast<float>()));
    g.add_triangle(base, base + 1, base + 2);
    g.add_triangle(base, base + 2, base + 3);
}

// A band HalfWidth each side of the segment, in the plane of a face with outward normal n.
void add_band(GLModel::Geometry &g, const Vec3d &a, const Vec3d &b, const Vec3d &n)
{
    const Vec3d d = b - a;
    const double len = d.norm();
    if (len <= 0.)
        return;
    const Vec3d dir  = d / len;
    Vec3d       side = n.cross(dir);
    if (side.squaredNorm() < 1e-12)
        return;
    side = side.normalized() * HalfWidth;
    // Ends stretched by the half width, so consecutive pieces meet at corners.
    const Vec3d lift = n * Lift;
    const Vec3d a2   = a - dir * HalfWidth + lift;
    const Vec3d b2   = b + dir * HalfWidth + lift;
    add_quad(g, a2 - side, a2 + side, b2 + side, b2 - side);
}

GLModel::Geometry new_geometry(const ColorRGBA &color)
{
    GLModel::Geometry g;
    g.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };
    g.color  = color;
    return g;
}

} // namespace surface_collision_view_detail
using namespace surface_collision_view_detail;

struct SurfaceCollisionView::Shared
{
    std::mutex mutex;
    // Guarded by mutex. Trees per mesh, reused while the mesh lives in the scene.
    std::unordered_map<const TriangleMesh *, std::shared_ptr<const SurfaceCollision::MeshIndex>> cache;
    std::shared_ptr<const SurfaceCollision::Result> result;
    size_t                                          result_sig = 0;
    // The scene the canvas shows now; a job for an older scene gives up.
    std::atomic<size_t> wanted_sig{ 0 };
};

SurfaceCollisionView::SurfaceCollisionView() : m_shared(std::make_shared<Shared>()) {}

SurfaceCollisionView::~SurfaceCollisionView()
{
    if (m_worker)
        m_worker->shutdown();
}

void SurfaceCollisionView::release()
{
    if (!m_holding)
        return;
    m_shared->wanted_sig = 0;
    {
        std::lock_guard<std::mutex> lock(m_shared->mutex);
        m_shared->cache.clear();
        m_shared->result.reset();
        m_shared->result_sig = 0;
    }
    m_touch.reset();
    m_cross.reset();
    m_fill.reset();
    m_submitted_sig = 0;
    m_built_sig     = 0;
    m_holding       = false;
}

void SurfaceCollisionView::build_models(const SurfaceCollision::Result &result)
{
    m_touch.reset();
    m_cross.reset();
    m_fill.reset();

    GLModel::Geometry touch = new_geometry(TOUCH_COLOR);
    GLModel::Geometry cross = new_geometry(CROSS_COLOR);
    GLModel::Geometry fill  = new_geometry(FILL_COLOR);
    for (const SurfaceCollision::Segment &s : result.segments) {
        GLModel::Geometry &g = s.crossing ? cross : touch;
        add_band(g, s.a, s.b, s.normal_a);
        add_band(g, s.a, s.b, s.normal_b);
    }
    for (const SurfaceCollision::Patch &p : result.patches) {
        // On both faces: body_b's (p.normal) and body_a's (the other way).
        for (const double sign : { 1., -1. }) {
            const Vec3d        lift = p.normal * (sign * Lift);
            const unsigned int base = unsigned(fill.vertices_count());
            for (const Vec3d &v : p.polygon)
                fill.add_vertex(Vec3f((v + lift).cast<float>()));
            for (unsigned int k = 1; k + 1 < p.polygon.size(); ++k)
                fill.add_triangle(base, base + k, base + k + 1);
        }
    }
    if (touch.vertices_count() > 0)
        m_touch.init_from(std::move(touch));
    if (cross.vertices_count() > 0)
        m_cross.init_from(std::move(cross));
    if (fill.vertices_count() > 0)
        m_fill.init_from(std::move(fill));
}

bool SurfaceCollisionView::render(const GLVolumeCollection &volumes, const Model &model, bool active)
{
    if (!active) {
        release();
        return false;
    }
    m_holding = true;

    // Model parts only: modifiers, negative volumes and support blockers / enforcers are ignored.
    // One body per volume and instance.
    Snapshot snapshot;
    for (const GLVolume *v : volumes.volumes) {
        if (v == nullptr || !v->is_active || !v->visible || v->is_modifier || v->is_wipe_tower)
            continue;
        const int obj_idx = v->object_idx();
        const int vol_idx = v->volume_idx();
        if (obj_idx < 0 || vol_idx < 0 || obj_idx >= int(model.objects.size()))
            continue;
        const ModelObject *mo = model.objects[obj_idx];
        if (vol_idx >= int(mo->volumes.size()))
            continue;
        const ModelVolume *mv = mo->volumes[vol_idx];
        if (!mv->is_model_part() || !mv->mesh_ptr())
            continue;
        snapshot.emplace_back(mv->mesh_ptr(), v->world_matrix());
    }

    const size_t sig = signature(snapshot);
    if (snapshot.size() < 2) {
        // Nothing to pair.
        if (m_built_sig != sig) {
            m_touch.reset();
            m_cross.reset();
            m_fill.reset();
            m_built_sig = sig;
        }
        m_submitted_sig      = sig;
        m_shared->wanted_sig = sig;
        return false;
    }

    if (sig != m_submitted_sig) {
        if (!m_worker)
            m_worker = std::make_unique<CoalescingWorker>();
        m_shared->wanted_sig = sig;
        m_submitted_sig      = sig;
        std::shared_ptr<Shared> shared = m_shared;
        CoalescingWorker       *worker = m_worker.get();
        m_worker->submit(0, [shared, worker, sig, snapshot = std::move(snapshot)]() {
            const auto stale = [&]() { return worker->cancelled() || shared->wanted_sig.load() != sig; };
            if (stale())
                return;
            std::vector<SurfaceCollision::Body>  bodies;
            std::unordered_set<const TriangleMesh *> used;
            bodies.reserve(snapshot.size());
            for (const auto &[mesh, trafo] : snapshot) {
                std::shared_ptr<const SurfaceCollision::MeshIndex> index;
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    if (auto it = shared->cache.find(mesh.get()); it != shared->cache.end())
                        index = it->second;
                }
                if (!index) {
                    index = std::make_shared<const SurfaceCollision::MeshIndex>(mesh);
                    if (stale())
                        return;
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    // Not after release() (option turned off), which zeroes wanted_sig first.
                    if (shared->wanted_sig.load() == sig)
                        shared->cache[mesh.get()] = index;
                }
                used.insert(mesh.get());
                bodies.push_back({ index, trafo });
            }
            {
                // Drop trees of meshes no longer in the scene (the cache holds the mesh, so its
                // address cannot be reused while cached).
                std::lock_guard<std::mutex> lock(shared->mutex);
                for (auto it = shared->cache.begin(); it != shared->cache.end();)
                    it = used.count(it->first) ? std::next(it) : shared->cache.erase(it);
            }
            auto result = std::make_shared<const SurfaceCollision::Result>(
                SurfaceCollision::detect(bodies, SurfaceCollision::Params(), stale));
            if (result->cancelled)
                return;
            worker->run_unless_stopped([&]() {
                std::lock_guard<std::mutex> lock(shared->mutex);
                if (shared->wanted_sig.load() == sig) {
                    shared->result     = result;
                    shared->result_sig = sig;
                }
            });
        });
    }

    if (m_built_sig != sig) {
        std::shared_ptr<const SurfaceCollision::Result> result;
        {
            std::lock_guard<std::mutex> lock(m_shared->mutex);
            if (m_shared->result_sig == sig)
                result = m_shared->result;
        }
        if (result) {
            build_models(*result);
            m_built_sig = sig;
        }
    }
    // Only a result for the scene on screen is drawn: while a part is dragged the bands hide until
    // the worker catches up, so they are never drawn where the part was.
    if (m_built_sig != sig)
        return true;
    if (!m_touch.is_initialized() && !m_cross.is_initialized() && !m_fill.is_initialized())
        return false;

    GLShaderProgram *shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return false;
    const GLboolean depth_test = ::glIsEnabled(GL_DEPTH_TEST);
    const GLboolean cull_face  = ::glIsEnabled(GL_CULL_FACE);
    const GLboolean blend      = ::glIsEnabled(GL_BLEND);

    shader->start_using();
    const Camera &camera = wxGetApp().plater()->get_camera();
    shader->set_uniform("view_model_matrix", camera.get_view_matrix());
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDisable(GL_CULL_FACE));
    m_touch.render();
    m_cross.render();
    if (m_fill.is_initialized()) {
        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        glsafe(::glDepthMask(GL_FALSE));
        m_fill.render();
        glsafe(::glDepthMask(GL_TRUE));
    }
    shader->stop_using();

    if (!blend)
        glsafe(::glDisable(GL_BLEND));
    if (cull_face)
        glsafe(::glEnable(GL_CULL_FACE));
    if (!depth_test)
        glsafe(::glDisable(GL_DEPTH_TEST));
    return false;
}

} // namespace GUI
} // namespace Slic3r
