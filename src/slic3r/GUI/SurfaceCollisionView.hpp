#ifndef slic3r_GUI_SurfaceCollisionView_hpp_
#define slic3r_GUI_SurfaceCollisionView_hpp_

// "Surface Collision" view option (EdgeSlicer, 2026-12-11): lines where two parts' surfaces touch
// (cyan) or cross (red), 2.5 px wide on screen, in the family of the bed's sinking contour.
// The geometry is libslic3r/SurfaceCollision; it runs on one background thread and is only drawn
// when it matches the scene of the current frame.

#include "GLModel.hpp"

#include <cstddef>
#include <memory>

namespace Slic3r {

class CoalescingWorker;
class GLVolumeCollection;
class Model;
namespace SurfaceCollision { struct Result; }

namespace GUI {

struct Camera;

class SurfaceCollisionView
{
public:
    SurfaceCollisionView();
    ~SurfaceCollisionView();

    SurfaceCollisionView(const SurfaceCollisionView &) = delete;
    SurfaceCollisionView &operator=(const SurfaceCollisionView &) = delete;

    // Called once per frame of the 3D view. With active false everything held is freed and nothing
    // is computed. Returns true while a result for the current scene is still being computed: the
    // caller then asks for another frame a little later.
    bool render(const GLVolumeCollection &volumes, const Model &model, bool active);

private:
    struct Shared;

    void release();
    void build_models(const SurfaceCollision::Result &result);
    // The lines are a fixed width on screen: rebuilt in eye space when the camera changes.
    void build_lines(const Camera &camera);

    std::shared_ptr<Shared>           m_shared;
    std::unique_ptr<CoalescingWorker> m_worker;
    size_t                            m_submitted_sig = 0;
    size_t                            m_built_sig     = 0;
    size_t                            m_camera_key    = 0;
    std::shared_ptr<const SurfaceCollision::Result> m_result;
    bool                              m_holding       = false;
    GLModel                           m_touch;
    GLModel                           m_cross;
    GLModel                           m_fill;
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_SurfaceCollisionView_hpp_
