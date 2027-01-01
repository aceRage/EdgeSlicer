#include <glad/gl.h>

#include "ShowcaseRenderer.hpp"
#include "ShowcaseTextures.hpp"
#include "ShowcaseWatermark.hpp"   // showcase_decode_image

#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Showcase/MultiColourGlsl.hpp"
#include "libslic3r/Showcase/GlowFilament.hpp"
#include "libslic3r/Showcase/ShowcasePath.hpp"
#include "libslic3r/Showcase/ShowcaseMaterialGlsl.hpp"
#include "libslic3r/Showcase/ShowcaseSurfaceColours.hpp"

#include "../3DScene.hpp"
#include "../Camera.hpp"
#include "../GLCanvas3D.hpp"
#include "../GLModel.hpp"
#include "../GLShader.hpp"
#include "../GUI_App.hpp"
#include "../I18N.hpp"
#include "../ImGuiWrapper.hpp"
#include "../OpenGLManager.hpp"
#include "../PartPlate.hpp"
#include "../Plater.hpp"

#include <igl/per_corner_normals.h>
#include <imgui/imgui.h>

#include <wx/glcanvas.h>
#include <wx/image.h>
#include <wx/mstream.h>

#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>

namespace Slic3r {
namespace GUI {

// The shadow map's texture unit (GLCanvas3D parks phong's shadow_map sampler there).
static constexpr int SHOWCASE_SHADOW_MAP_UNIT = 5;
// S2: the environment cube map and the layer table of showcase_material (GLShadersManager parks
// the samplers there); the floor's picture, mirror and contact shadow.
static constexpr int SHOWCASE_ENV_UNIT        = 6;
static constexpr int SHOWCASE_LAYER_UNIT      = 7;
// 1b: the environment cube of the toolpaths' material program (libvgcode's segments program uses
// units 0-4 and 10).
static constexpr int SHOWCASE_TOOLPATH_ENV_UNIT = 11;
static constexpr int SHOWCASE_FLOOR_TEX_UNIT  = 0;
static constexpr int SHOWCASE_REFLECTION_UNIT = 1;
static constexpr int SHOWCASE_CONTACT_UNIT    = 2;
// The contact shadow's footprint texture.
static constexpr int SHOWCASE_CONTACT_SIZE    = 512;

// A multi-material painted volume as one model per painted state (state s = filament s, 0 = the
// volume's own), rebuilt when the painting changed. Edge: modifiers (and height ranges) that put
// another filament on the part colour it the same way (ShowcaseSurfaceColours.hpp), so a part is
// drawn in parts when it is painted or when such a modifier covers it. Returns whether it is.
static bool showcase_ensure_painted_parts(GLVolume &v, const ModelVolume &mv, const Transform3d &instance_matrix, size_t num_filaments)
{
    if (!v.printable || !mv.is_model_part())
        return false;
    const bool painted = !mv.mmu_segmentation_facets.empty();
    // The regions are only looked for on objects that have a modifier or a height range.
    const ModelObject *mo = mv.get_object();
    const bool may_colour = mo != nullptr && num_filaments >= 2 &&
                            (!mo->layer_config_ranges.empty() ||
                             std::any_of(mo->volumes.begin(), mo->volumes.end(), [](const ModelVolume *o) { return o->is_modifier(); }));
    if (!painted && !may_colour) {
        if (v.mmuseg_ts != 0) {
            v.mmuseg_models.clear();
            v.mmuseg_ts = 0;
        }
        return false;
    }
    // Key: the painting's timestamp alone (as before) when nothing else can colour the part.
    ObjectBase::Timestamp key = mv.mmu_segmentation_facets.timestamp();
    if (may_colour)
        key = ObjectBase::Timestamp(Showcase::colour_regions_key(mv, instance_matrix, num_filaments) ^ (uint64_t(key) * 0x9e3779b97f4a7c15ull));
    if (key == 0)
        key = 1;
    if (key == v.mmuseg_ts)
        return !v.mmuseg_models.empty();
    v.mmuseg_models.clear();
    v.mmuseg_ts = key;
    std::vector<indexed_triangle_set> its_per_color;
    const std::vector<Showcase::ColourRegion> regions = may_colour ? Showcase::colour_regions_for(mv, instance_matrix, num_filaments) :
                                                                     std::vector<Showcase::ColourRegion>();
    if (regions.empty()) {
        if (!painted)
            return false;
        mv.mmu_segmentation_facets.get_facets(mv, its_per_color);
    } else {
        const float edge = Showcase::surface_colour_edge_limit(instance_matrix * mv.get_matrix());
        Showcase::surface_colour_facets(mv.mesh(), painted ? &mv.mmu_segmentation_facets.get_data() : nullptr, regions, edge, its_per_color);
    }
    v.mmuseg_models.resize(its_per_color.size());
    for (size_t i = 0; i < its_per_color.size(); ++i)
        if (!its_per_color[i].indices.empty())
            v.mmuseg_models[i].init_from(its_per_color[i]);
    return !v.mmuseg_models.empty();
}

// The instance matrix of a volume (identity when it is gone).
static Transform3d showcase_instance_matrix(const GLVolume &v, const ModelObject *mo)
{
    if (mo != nullptr && v.instance_idx() >= 0 && size_t(v.instance_idx()) < mo->instances.size())
        return mo->instances[size_t(v.instance_idx())]->get_matrix();
    return Transform3d::Identity();
}

static ColorRGBA showcase_color(const std::string &hex, const ColorRGBA &fallback)
{
    std::array<float, 4> c;
    if (!Showcase::parse_hex_color(hex, c))
        return fallback;
    return ColorRGBA(c[0], c[1], c[2], c[3]);
}

// Off-screen render targets of one export, freed on scope exit (S4: or kept for a video's frames;
// realism 1a: or kept for the live view).
//
// Realism 1a (tests/design_showcase_realism.md 2.1) adds the objects' HDR layer: an RGBA16F colour
// buffer of the same size and sample count that shares the scene's depth buffer. The backdrop, the
// plate and the floor go into the RGBA8 scene buffer as before (display-referred: their blending, the
// shadow catcher's above all, stays exactly as it was); the lit objects go into the HDR layer as
// linear light, and the post pass tone-maps that layer and lays it over the scene buffer.
struct ShowcaseFramebuffers
{
    GLuint msaa_fbo = 0, msaa_color = 0, msaa_depth = 0;
    GLuint fbo = 0, color = 0, depth = 0;
    // 1a: the HDR layer; 0 without one (no float buffers: the objects tone-map in their shader).
    // With multisampling the HDR layer and the scene colour are multisample textures (not
    // renderbuffers), so the post pass can tone-map and composite each sample before averaging, in
    // the same order as when every shader tone-mapped its own samples.
    GLuint msaa_hdr_fbo = 0, msaa_hdr = 0;   // msaa_hdr: GL_TEXTURE_2D_MULTISAMPLE
    GLuint hdr_fbo = 0, hdr = 0;
    bool   msaa_color_is_texture = false;
    int    width = 0, height = 0, samples = 0;
    // S4: the plan the buffers were made for, when a video keeps them between frames.
    int    ssaa = 1;
    float  ssao_radius_scale = 1.f;

    ~ShowcaseFramebuffers() { release(); }
    void release()
    {
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
        if (msaa_hdr) glsafe(::glDeleteTextures(1, &msaa_hdr));
        if (msaa_hdr_fbo) glsafe(::glDeleteFramebuffers(1, &msaa_hdr_fbo));
        if (hdr) glsafe(::glDeleteTextures(1, &hdr));
        if (hdr_fbo) glsafe(::glDeleteFramebuffers(1, &hdr_fbo));
        if (msaa_color && msaa_color_is_texture) glsafe(::glDeleteTextures(1, &msaa_color));
        else if (msaa_color) glsafe(::glDeleteRenderbuffers(1, &msaa_color));
        if (msaa_depth) glsafe(::glDeleteRenderbuffers(1, &msaa_depth));
        if (msaa_fbo) glsafe(::glDeleteFramebuffers(1, &msaa_fbo));
        if (color) glsafe(::glDeleteTextures(1, &color));
        if (depth) glsafe(::glDeleteRenderbuffers(1, &depth));
        if (fbo) glsafe(::glDeleteFramebuffers(1, &fbo));
        msaa_hdr = msaa_hdr_fbo = hdr = hdr_fbo = 0;
        msaa_fbo = msaa_color = msaa_depth = fbo = color = depth = 0;
        width = height = samples = 0;
        msaa_color_is_texture = false;
    }

    bool   has_hdr() const { return hdr_fbo != 0; }
    // Where the scene is drawn (the multisampled buffers when there are some).
    GLuint draw_fbo() const { return msaa_fbo != 0 ? msaa_fbo : fbo; }
    GLuint draw_hdr_fbo() const { return msaa_hdr_fbo != 0 ? msaa_hdr_fbo : hdr_fbo; }

    // The multisampled scene into the single-sampled buffers: its colour and depth (SSAO reads both
    // and cannot read a multisampled buffer). The HDR layer is read per sample by the post pass.
    void resolve()
    {
        if (msaa_fbo == 0)
            return;
        glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, msaa_fbo));
        glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo));
        glsafe(::glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST));
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fbo));
    }

    // Sized formats only: macOS core rejects the unsized ones (see the thumbnail path). `with_hdr`
    // adds the HDR layer; false when anything (that layer included) cannot be made.
    bool create(int w, int h, int samples_, bool with_hdr)
    {
        if (!create_scene(w, h, samples_, with_hdr))
            return false;
        if (with_hdr && !create_hdr()) {
            release();
            return false;
        }
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, draw_fbo()));
        return true;
    }

private:
    static bool complete_and_allocated()
    {
        return ::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && ::glGetError() != GL_OUT_OF_MEMORY;
    }

    // RGBA16F is colour-renderable (and multisampled up to GL_MAX_SAMPLES) in core 3.0, so every
    // context Showcase runs on has it; a driver that still refuses it gets the old path.
    bool create_hdr()
    {
        const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
        glsafe(::glGenTextures(1, &hdr));
        glsafe(::glBindTexture(GL_TEXTURE_2D, hdr));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, width, height, 0, GL_RGBA, GL_HALF_FLOAT, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        glsafe(::glGenFramebuffers(1, &hdr_fbo));
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, hdr_fbo));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, hdr, 0));
        // Without multisampling the objects are drawn here, so it shares the scene's depth.
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth));
        glsafe(::glDrawBuffers(1, bufs));
        glsafe(::glReadBuffer(GL_COLOR_ATTACHMENT0));
        if (!complete_and_allocated())
            return false;
        if (samples > 1) {
            glsafe(::glGenFramebuffers(1, &msaa_hdr_fbo));
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, msaa_hdr_fbo));
            glsafe(::glGenTextures(1, &msaa_hdr));
            glsafe(::glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msaa_hdr));
            // Fixed sample locations: it shares the FBO with a renderbuffer (the depth).
            glsafe(::glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, samples, GL_RGBA16F, width, height, GL_TRUE));
            glsafe(::glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0));
            glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, msaa_hdr, 0));
            glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, msaa_depth));
            glsafe(::glDrawBuffers(1, bufs));
            glsafe(::glReadBuffer(GL_COLOR_ATTACHMENT0));
            glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, 0));
            // A driver that rounds the float buffer to another sample count than the depth makes
            // the pair incomplete (FRAMEBUFFER_INCOMPLETE_MULTISAMPLE): caught here.
            if (!complete_and_allocated())
                return false;
        }
        return true;
    }

    bool create_scene(int w, int h, int samples_, bool color_texture)
    {
        release();
        width   = w;
        height  = h;
        samples = samples_ > 1 ? samples_ : 0;
        // Drain errors left by earlier code, so an out-of-memory below is this allocation's.
        for (int i = 0; i < 16 && ::glGetError() != GL_NO_ERROR; ++i) {}
        glsafe(::glGenFramebuffers(1, &fbo));
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fbo));
        glsafe(::glGenTextures(1, &color));
        glsafe(::glBindTexture(GL_TEXTURE_2D, color));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0));
        glsafe(::glGenRenderbuffers(1, &depth));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, depth));
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h));
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth));
        const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
        glsafe(::glDrawBuffers(1, bufs));
        glsafe(::glReadBuffer(GL_COLOR_ATTACHMENT0));
        if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE || ::glGetError() == GL_OUT_OF_MEMORY) {
            release();
            return false;
        }
        if (samples > 1) {
            glsafe(::glGenFramebuffers(1, &msaa_fbo));
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, msaa_fbo));
            if (color_texture) {
                // 1a: read per sample by the post pass (see msaa_hdr).
                msaa_color_is_texture = true;
                glsafe(::glGenTextures(1, &msaa_color));
                glsafe(::glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msaa_color));
                glsafe(::glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, samples, GL_RGBA8, w, h, GL_TRUE));
                glsafe(::glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0));
                glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, msaa_color, 0));
            } else {
                glsafe(::glGenRenderbuffers(1, &msaa_color));
                glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, msaa_color));
                glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, w, h));
                glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msaa_color));
            }
            glsafe(::glGenRenderbuffers(1, &msaa_depth));
            glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, msaa_depth));
            glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, w, h));
            glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, msaa_depth));
            glsafe(::glDrawBuffers(1, bufs));
            glsafe(::glReadBuffer(GL_COLOR_ATTACHMENT0));
            if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE || ::glGetError() == GL_OUT_OF_MEMORY) {
                release();
                return false;
            }
        }
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, 0));
        return true;
    }
};

ShowcaseRenderer::ShowcaseRenderer(GLCanvas3D &canvas) : m_canvas(canvas)
{
    m_canvas.set_showcase_renderer(this);
}

ShowcaseRenderer::~ShowcaseRenderer()
{
    m_canvas.set_showcase_renderer(nullptr);
    // The GL objects go with the context when the canvas is destroyed during shutdown; release
    // them here only while the canvas can still be made current.
    const bool has_gl = m_bg_texture != 0 || m_wm_texture != 0 || (m_floor_model != nullptr && m_floor_model->is_initialized()) ||
                        m_env_texture != 0 || m_floor_texture != 0 || m_contact_fbo != 0 || m_refl_fbo != 0 || !m_layers.empty() ||
                        m_callout_texture != 0 || m_live_fb != nullptr || m_dof_copy_fbo != 0 || m_thick_fbo != 0 || m_transmit_fbo != 0 ||
                        m_seam_tex != 0 || !m_strings_models.empty() || m_lens_fbo != 0 || m_bloom_fbo != 0;
    if (has_gl && m_canvas.get_wxglcanvas() != nullptr && m_canvas._set_current())
        release_gl();
    for (std::unique_ptr<ShowcaseFramebuffers> *fb : { &m_batch_fb, &m_live_fb })
        if (*fb) {
            // A video was cut short by the shutdown, or the live buffers outlived the context:
            // without a context the buffers go with it.
            if (m_canvas.get_wxglcanvas() != nullptr && m_canvas._set_current())
                fb->reset();
            else
                (void) fb->release();
        }
    delete m_floor_model;
}

void ShowcaseRenderer::release_gl()
{
    if (m_bg_texture != 0) {
        glsafe(::glDeleteTextures(1, &m_bg_texture));
        m_bg_texture = 0;
    }
    if (m_wm_texture != 0) {
        glsafe(::glDeleteTextures(1, &m_wm_texture));
        m_wm_texture = 0;
    }
    if (m_callout_texture != 0) {
        glsafe(::glDeleteTextures(1, &m_callout_texture));
        m_callout_texture = 0;
    }
    m_callout_key = 0;
    if (m_floor_model != nullptr)
        m_floor_model->reset();
    m_bg_image_key.clear();
    m_wm_texture_version = 0;
    if (m_env_texture != 0) {
        glsafe(::glDeleteTextures(1, &m_env_texture));
        m_env_texture = 0;
    }
    if (m_env_fallback_texture != 0) {
        glsafe(::glDeleteTextures(1, &m_env_fallback_texture));
        m_env_fallback_texture = 0;
    }
    m_env_key.clear();
    m_env_is_hdri = false;
    if (m_hdri_backdrop != 0) {
        glsafe(::glDeleteTextures(1, &m_hdri_backdrop));
        m_hdri_backdrop = 0;
    }
    m_hdri_backdrop_id.clear();
    if (m_floor_texture != 0) {
        glsafe(::glDeleteTextures(1, &m_floor_texture));
        m_floor_texture = 0;
    }
    m_floor_key.clear();
    // Realism 1f.
    if (m_seam_tex != 0) {
        glsafe(::glDeleteTextures(1, &m_seam_tex));
        m_seam_tex = 0;
    }
    m_seam_count = m_seam_width = 0;
    m_slice_imp_key.clear();
    m_strings_models.clear();
    m_batch_fb.reset();
    m_live_fb.reset();
    m_live_fb_failed_w = m_live_fb_failed_h = 0;
    release_offscreen();
    release_layers();
}

void ShowcaseRenderer::release_offscreen()
{
    if (m_contact_fbo != 0) {
        glsafe(::glDeleteFramebuffers(1, &m_contact_fbo));
        m_contact_fbo = 0;
    }
    for (unsigned int &t : m_contact_tex)
        if (t != 0) {
            glsafe(::glDeleteTextures(1, &t));
            t = 0;
        }
    if (m_refl_fbo != 0) {
        glsafe(::glDeleteFramebuffers(1, &m_refl_fbo));
        m_refl_fbo = 0;
    }
    if (m_refl_tex != 0) {
        glsafe(::glDeleteTextures(1, &m_refl_tex));
        m_refl_tex = 0;
    }
    if (m_refl_depth != 0) {
        glsafe(::glDeleteRenderbuffers(1, &m_refl_depth));
        m_refl_depth = 0;
    }
    m_refl_w = m_refl_h = 0;
    m_contact_valid = m_refl_valid = false;
    // Realism 1d: the thickness pass (sized like the frame) and the coloured shadows' map.
    for (unsigned int *fbo : { &m_thick_fbo, &m_transmit_fbo })
        if (*fbo != 0) {
            glsafe(::glDeleteFramebuffers(1, fbo));
            *fbo = 0;
        }
    for (unsigned int *tex : { &m_thick_tex, &m_transmit_tex })
        if (*tex != 0) {
            glsafe(::glDeleteTextures(1, tex));
            *tex = 0;
        }
    if (m_thick_depth != 0) {
        glsafe(::glDeleteRenderbuffers(1, &m_thick_depth));
        m_thick_depth = 0;
    }
    m_thick_w = m_thick_h = 0;
    m_thick_valid = m_transmit_valid = false;
    release_dof();
    release_lens();
}

void ShowcaseRenderer::release_layers()
{
    for (auto &it : m_layers)
        if (it.second.texture != 0)
            glsafe(::glDeleteTextures(1, &it.second.texture));
    m_layers.clear();
    m_layers_valid = false;
    m_mc_smooth.clear();
}

GLModel *ShowcaseRenderer::mc_smooth_model(const ModelVolume &mv)
{
    const auto key = std::make_pair(size_t(mv.id().id), static_cast<const void *>(mv.mesh_ptr().get()));
    if (auto it = m_mc_smooth.find(key); it != m_mc_smooth.end())
        return it->second.get();
    std::shared_ptr<GLModel> &slot = m_mc_smooth[key];
    const indexed_triangle_set &its = mv.mesh().its;
    if (its.vertices.empty() || its.indices.empty())
        return nullptr;
    using MapVertices = Eigen::Map<const Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor | Eigen::DontAlign>>;
    using MapIndices  = Eigen::Map<const Eigen::Matrix<int, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor | Eigen::DontAlign>>;
    const Eigen::MatrixXd vertices = MapVertices(its.vertices.front().data(), Eigen::Index(its.vertices.size()), 3).cast<double>();
    const Eigen::MatrixXi indices  = MapIndices(its.indices.front().data(), Eigen::Index(its.indices.size()), 3);
    Eigen::MatrixXd       corner_normals;
    // 30 degrees: a cube keeps its sharp faces, a tessellated curve (a bunny, a cylinder) goes smooth.
    igl::per_corner_normals(vertices, indices, 30.0, corner_normals);

    GLModel::Geometry geo;
    geo.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3 };
    geo.reserve_vertices(3 * its.indices.size());
    geo.reserve_indices(3 * its.indices.size());
    unsigned int n = 0;
    for (size_t i = 0; i < its.indices.size(); ++i) {
        const stl_triangle_vertex_indices &face = its.indices[i];
        for (int j = 0; j < 3; ++j) {
            Vec3f normal = corner_normals.row(Eigen::Index(i * 3 + size_t(j))).cast<float>();
            if (!normal.allFinite() || normal.squaredNorm() < 1e-12f)
                normal = its_face_normal(its, int(i));
            geo.add_vertex(its.vertices[size_t(face[j])], normal);
        }
        geo.add_triangle(n, n + 1, n + 2);
        n += 3;
    }
    slot = std::make_shared<GLModel>();
    slot->init_from(std::move(geo));
    return slot.get();
}

bool ShowcaseRenderer::is_supported()
{
    return OpenGLManager::get_gl_info().is_version_greater_or_equal_to(3, 2) &&
           OpenGLManager::get_framebuffers_type() == OpenGLManager::EFramebufferType::Arb;
}

void ShowcaseRenderer::set_scene(const Showcase::Scene *scene, const Showcase::Project *project)
{
    if (scene == nullptr || m_scene == nullptr || scene->background.image != m_scene->background.image)
        m_bg_image_key.clear();
    m_scene   = scene;
    m_project = project;
    ++m_watermark_version;
}

// ------------------------------------------------------------------------------------------------
// The scene
// ------------------------------------------------------------------------------------------------

// Only the current plate's objects take part (D17), and its prime tower unless hidden. The
// Showcase canvas owns its GLVolumes, so is_active is free to use for this every frame.
void ShowcaseRenderer::update_visibility()
{
    Plater *plater = wxGetApp().plater();
    if (plater == nullptr)
        return;
    PartPlateList &plates    = plater->get_partplate_list();
    PartPlate     *plate     = plates.get_curr_plate();
    const int      plate_idx = plates.get_curr_plate_index();
    const bool     show_wt   = m_scene != nullptr && !m_scene->floor.hide_wipe_tower;
    for (GLVolume *v : m_canvas.m_volumes.volumes) {
        if (v == nullptr)
            continue;
        if (v->is_wipe_tower)
            v->is_active = show_wt && v->object_idx() - 1000 == plate_idx;
        else
            v->is_active = !v->is_modifier && v->composite_id.volume_id >= 0 && plate != nullptr &&
                           plate->contain_instance(v->object_idx(), v->instance_idx());
        v->hover    = GLVolume::HS_None;
        v->selected = false;
    }
}

BoundingBoxf3 ShowcaseRenderer::objects_box() const
{
    BoundingBoxf3 box;
    for (const GLVolume *v : m_canvas.m_volumes.volumes)
        if (v != nullptr && v->is_active)
            box.merge(v->transformed_bounding_box());
    return box;
}

bool ShowcaseRenderer::floor_drawn() const
{
    return m_scene != nullptr && m_scene->floor.hide_plate && m_scene->floor.type != Showcase::FloorType::None;
}

// A disc under the objects, large enough that its faded rim is well away from them.
void ShowcaseRenderer::floor_disc(Vec3d &center, double &radius) const
{
    BoundingBoxf3 box = objects_box();
    if (!box.defined) {
        if (Plater *plater = wxGetApp().plater())
            box = plater->get_partplate_list().get_curr_plate()->get_bounding_box();
    }
    if (!box.defined) {
        center = Vec3d::Zero();
        radius = 100.;
        return;
    }
    center = Vec3d(0.5 * (box.min.x() + box.max.x()), 0.5 * (box.min.y() + box.max.y()), 0.);
    const double half_diag = 0.5 * Vec2d(box.size().x(), box.size().y()).norm();
    radius = std::max(3.5 * std::max(half_diag, 0.5 * box.size().z()), 80.);
}

BoundingBoxf3 ShowcaseRenderer::scene_box() const
{
    BoundingBoxf3 box = objects_box();
    if (floor_drawn()) {
        Vec3d  c;
        double r;
        floor_disc(c, r);
        box.merge(BoundingBoxf3(Vec3d(c.x() - r, c.y() - r, -0.1), Vec3d(c.x() + r, c.y() + r, 0.1)));
    }
    if (m_scene == nullptr || !m_scene->floor.hide_plate) {
        if (Plater *plater = wxGetApp().plater())
            box.merge(plater->get_partplate_list().get_curr_plate()->get_bounding_box(true));
    }
    if (!box.defined)
        box = BoundingBoxf3(Vec3d(-50., -50., 0.), Vec3d(50., 50., 50.));
    return box;
}

RealisticRenderSettings ShowcaseRenderer::render_settings(const DrawTarget &t) const
{
    RealisticRenderSettings rs;
    rs.realistic = true;
    rs.phong     = true;
    if (m_scene == nullptr)
        return rs;
    const Showcase::Lighting &li = m_scene->lighting;
    rs.shadows           = li.shadows;
    rs.ssao              = li.ssao;
    rs.world_light       = li.world_fixed;
    rs.world_light_dir   = Showcase::light_direction(li.azimuth_deg, li.elevation_deg);
    {
        // 1h-1: the sun of an HDRI environment is the key light, so the shadow map agrees with the picture.
        float                sun_az, sun_el;
        std::array<float, 3> sun_color;
        if (sun_key(sun_az, sun_el, sun_color))
            rs.world_light_dir = Showcase::light_direction(sun_az, sun_el);
    }
    rs.shadow_intensity  = li.shadow_intensity;
    rs.shadow_map_size   = t.shadow_map_size;
    rs.ssao_radius_scale = t.ssao_radius_scale;
    rs.ssao_keep_alpha   = m_scene->background.type == Showcase::BackgroundType::Transparent && !t.live;
    rs.plate_shadow      = !m_scene->floor.hide_plate;
    rs.clip_top          = m_build_clip_z;
    if (floor_drawn()) {
        Vec3d  c;
        double r;
        floor_disc(c, r);
        rs.fit_min = { c.x() - r, c.y() - r, 0. };
        rs.fit_max = { c.x() + r, c.y() + r, 0. };
    }
    return rs;
}

// ------------------------------------------------------------------------------------------------
// S2: lights, layer heights, bundled assets
// ------------------------------------------------------------------------------------------------

std::vector<Showcase::LightSource> ShowcaseRenderer::scene_lights(const Camera &camera) const
{
    if (m_scene == nullptr)
        return {};
    Showcase::Lighting li = m_scene->lighting;
    if (!li.world_fixed) {
        // The editing views' headlight (phong's LIGHT_TOP_DIR, in eye space) taken to the world;
        // the fill and the rim keep their places around it.
        const Vec3d eye_dir = Vec3d(-0.4574957, 0.4574957, 0.7624929).normalized();
        const Vec3d w       = (camera.get_view_matrix().matrix().block<3, 3>(0, 0).transpose() * eye_dir).normalized();
        li.azimuth_deg   = float(std::atan2(w.y(), w.x()) * 180. / PI);
        li.elevation_deg = float(std::asin(std::clamp(w.z(), -1., 1.)) * 180. / PI);
    }
    // 1h-1: the sun of an HDRI environment replaces the key light's direction and colour (the fill
    // and the rim are placed around it as usual); key_intensity still scales it.
    float                sun_az, sun_el;
    std::array<float, 3> sun_color;
    const bool           sun = sun_key(sun_az, sun_el, sun_color);
    if (sun) {
        li.azimuth_deg   = sun_az;
        li.elevation_deg = sun_el;
    }
    std::vector<Showcase::LightSource> lights = Showcase::three_point_lights(li);
    if (sun && li.key_intensity > 0.f && !lights.empty())
        lights.front().color = { sun_color[0] * li.key_intensity, sun_color[1] * li.key_intensity, sun_color[2] * li.key_intensity };
    return lights;
}

// The object's layers as the slicer will make them (layer height, first layer, a variable layer
// height profile or height range modifiers), for the procedural layer lines (design 2.6.2).
// Cached until invalidate_layers(): Showcase never edits the model, so it changes only when the
// tab is entered again or the scene is reloaded.
const ShowcaseRenderer::LayerInfo *ShowcaseRenderer::layers_for(int object_idx)
{
    if (!m_layers_valid) {
        release_layers();
        m_layers_valid = true;
    }
    if (auto it = m_layers.find(object_idx); it != m_layers.end())
        return &it->second;
    LayerInfo &info = m_layers[object_idx];
    const Model &model = wxGetApp().model();
    if (object_idx < 0 || size_t(object_idx) >= model.objects.size() || wxGetApp().preset_bundle == nullptr)
        return &info;
    const ModelObject *mo = model.objects[size_t(object_idx)];
    std::vector<coordf_t> boundaries;
    try {
        const DynamicPrintConfig full = wxGetApp().preset_bundle->full_config();
        // 1c: which way the object's top and bottom skins run (its own settings over the plate's).
        DynamicPrintConfig object_config = full;
        object_config.apply(mo->config.get(), true);
        info.skin_top    = Showcase::skin_settings(object_config, true, 0.);
        info.skin_bottom = Showcase::skin_settings(object_config, false, 0.);
        info.skin        = true;
        // Multi-colour P4: what mesh mode needs to stand in for the toolpaths.
        {
            const ConfigOptionInt *e = object_config.option<ConfigOptionInt>("extruder");
            info.mc_skin = MultiColour::mesh_skin(object_config, e != nullptr && e->value > 0 ? e->value : 1);
            double volume = 0., area = 0.;
            if (!mo->instances.empty()) {
                const Transform3d instance_matrix = mo->instances.front()->get_matrix();
                const double      instance_det    = std::abs(instance_matrix.matrix().block<3, 3>(0, 0).determinant());
                for (const ModelVolume *mv : mo->volumes)
                    if (mv != nullptr && mv->is_model_part()) {
                        volume += std::abs(double(its_volume(mv->mesh().its))) * std::abs(mv->get_matrix().matrix().block<3, 3>(0, 0).determinant()) * instance_det;
                        // The surface in the plate's frame, for the shell share below.
                        const Transform3d m = instance_matrix * mv->get_matrix();
                        const indexed_triangle_set &its = mv->mesh().its;
                        for (const stl_triangle_vertex_indices &f : its.indices) {
                            const Vec3d a0 = m * its.vertices[size_t(f[0])].cast<double>();
                            const Vec3d a1 = m * its.vertices[size_t(f[1])].cast<double>();
                            const Vec3d a2 = m * its.vertices[size_t(f[2])].cast<double>();
                            area += 0.5 * (a1 - a0).cross(a2 - a0).norm();
                        }
                    }
                const double height = mo->instance_bounding_box(0).size().z();
                if (height > 1e-3 && std::isfinite(volume)) {
                    // What the printer extrudes is the shell (about the band of walls under the whole
                    // surface) plus the sparse infill inside it, not the solid mesh. A gradient's colour runs
                    // on that volume, so the solid volume would run it several times too fast.
                    double density = 0.15;
                    if (const auto *d = object_config.option<ConfigOptionPercent>("sparse_infill_density"))
                        density = std::clamp(d->value / 100., 0., 1.);
                    const double shell    = std::min(volume, area * double(info.mc_skin.wall_band));
                    const double extruded = shell + (volume - shell) * density;
                    info.volume_per_mm = float(extruded / height);
                }
            }
        }
        const SlicingParameters  sp   = PrintObject::slicing_parameters(full, *mo, float(mo->max_z()), Vec3d::Ones());
        std::vector<coordf_t>    profile;
        PrintObject::update_layer_height_profile(*mo, sp, profile);
        boundaries = generate_object_layers(sp, profile, false);
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(warning) << "Showcase: no layer lines for object " << object_idx << ": " << ex.what();
        return &info;
    }
    const Showcase::LayerTable table(boundaries);
    if (table.empty())
        return &info;
    if (table.uniform()) {
        info.mode   = 1;
        info.first  = table.first_layer_height();
        info.height = table.layer_height();
        return &info;
    }
    // Variable layer heights: the tops in an R32F texture, 1024 a row, binary searched in the shader.
    const int width = 1024;
    const int count = int(std::min<size_t>(table.size(), size_t(width) * size_t(width)));
    const int rows  = (count + width - 1) / width;
    std::vector<float> data(size_t(width) * size_t(rows), table.tops()[size_t(count - 1)]);
    std::copy_n(table.tops().begin(), size_t(count), data.begin());
    glsafe(::glGenTextures(1, &info.texture));
    glsafe(::glBindTexture(GL_TEXTURE_2D, info.texture));
    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 4));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, width, rows, 0, GL_RED, GL_FLOAT, data.data()));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    info.mode   = 2;
    info.count  = count;
    info.width  = width;
    info.first  = table.first_layer_height();
    info.height = table.layer_height();
    return &info;
}

const Showcase::EnvironmentInfo *ShowcaseRenderer::ensure_environment()
{
    if (m_scene == nullptr || m_scene->lighting.environment.empty()) {
        m_env_is_hdri = false;   // 1h-1: no environment, so no HDRI sun either
        return nullptr;
    }
    const Showcase::EnvironmentManifest &manifest = showcase_environments();
    const Showcase::EnvironmentInfo     *env      = manifest.find(m_scene->lighting.environment);
    if (env == nullptr) {
        // 1h-1: not a baked environment; an HDRI of the same id space?
        if (const Showcase::HdriInfo *hdri = showcase_hdris().find(m_scene->lighting.environment))
            return ensure_hdri(*hdri);
        m_env_is_hdri = false;
        return nullptr;
    }
    if (m_env_key == env->id)
        return m_env_texture != 0 ? env : nullptr;
    // One environment at a time is kept on the GPU.
    if (m_env_texture != 0) {
        glsafe(::glDeleteTextures(1, &m_env_texture));
        m_env_texture = 0;
    }
    m_env_is_hdri = false;
    m_env_key = env->id;   // a file that fails is not retried every frame
    ShowcaseImage atlas;
    if (!showcase_load_rgba_file(showcase_environment_path(*env), atlas)) {
        BOOST_LOG_TRIVIAL(warning) << "Showcase: the environment " << env->id << " could not be read";
        return nullptr;
    }
    m_env_texture = showcase_upload_environment(atlas, manifest.face_size, manifest.levels);
    return m_env_texture != 0 ? env : nullptr;
}

const Showcase::EnvironmentInfo *ShowcaseRenderer::ensure_hdri(const Showcase::HdriInfo &hdri)
{
    // The sun is taken out of the image-based light only when the key light stands in for it.
    const bool        remove_sun = m_scene->lighting.sun_from_env;
    // 1h-3: the list's generation too, so a re-added or deleted download / own HDRI of the same id is read again.
    const std::string generation = std::to_string(showcase_hdris_generation());
    const std::string key        = "hdri:" + generation + ":" + hdri.id + (remove_sun ? "+sun" : "");
    if (m_env_key == key) {
        m_env_is_hdri = m_env_texture != 0;
        return m_env_texture != 0 ? &m_hdri_info : nullptr;
    }
    if (m_env_texture != 0) {
        glsafe(::glDeleteTextures(1, &m_env_texture));
        m_env_texture = 0;
    }
    m_env_key     = key;   // a file that fails is not retried every frame
    m_env_is_hdri = true;
    m_hdri_sun    = Showcase::HdrSun();
    m_hdri_sun_removed = false;

    const auto t0 = std::chrono::steady_clock::now();
    Showcase::HdrImage image;
    std::string        error;
    bool               loaded = false;
    if (hdri.procedural) {
        image  = Showcase::make_procedural_hdr(hdri.kind, 2048);
        loaded = !image.empty();
    } else {
        loaded = Showcase::load_hdri_any(showcase_hdri_path(hdri), image, &error);   // 1h-3: .hdr or .exr
    }
    if (!loaded) {
        BOOST_LOG_TRIVIAL(warning) << "Showcase: the HDRI " << hdri.id << " could not be read (" << error
                                   << "); the scene falls back to its backdrop colours and plain lights";
        m_env_is_hdri = false;
        return nullptr;
    }
    Showcase::HdrBakeOptions options;
    options.remove_sun = remove_sun;
    options.face_size  = showcase_environments().face_size;
    options.levels     = showcase_environments().levels;
    Showcase::HdrEnvironment baked;
    if (!Showcase::bake_hdr_environment(image, options, baked)) {
        BOOST_LOG_TRIVIAL(warning) << "Showcase: the HDRI " << hdri.id << " has no usable light; falling back to the scene's backdrop colours";
        m_env_is_hdri = false;
        return nullptr;
    }
    ShowcaseImage atlas;
    atlas.width  = baked.atlas_width;
    atlas.height = baked.atlas_height;
    atlas.rgba   = std::move(baked.atlas_rgba);
    m_env_texture = showcase_upload_environment(atlas, baked.face_size, baked.levels);
    if (m_env_texture == 0) {
        m_env_is_hdri = false;
        return nullptr;
    }
    // The sharp panorama for the backdrop, once per HDRI (the sun toggle does not change it).
    if (m_hdri_backdrop_id != generation + ":" + hdri.id || m_hdri_backdrop == 0) {
        if (m_hdri_backdrop != 0) {
            glsafe(::glDeleteTextures(1, &m_hdri_backdrop));
            m_hdri_backdrop = 0;
        }
        m_hdri_backdrop    = showcase_upload_equirect(image, baked.scale);
        m_hdri_backdrop_id = generation + ":" + hdri.id;
        if (m_hdri_backdrop == 0)
            BOOST_LOG_TRIVIAL(warning) << "Showcase: the HDRI " << hdri.id << " could not be uploaded as a backdrop; its light is used, the backdrop stays blurred";
    }
    m_hdri_info          = Showcase::EnvironmentInfo();
    m_hdri_info.id       = hdri.id;
    m_hdri_info.name     = hdri.name;
    m_hdri_info.file     = hdri.file;
    m_hdri_info.sh       = baked.sh;
    m_hdri_info.has_sun  = baked.sun.found;
    m_hdri_info.sun_dir  = baked.sun.dir;
    m_hdri_info.source   = hdri.source;
    m_hdri_info.authors  = hdri.authors;
    m_hdri_info.licence  = hdri.licence;
    m_hdri_sun           = baked.sun;
    m_hdri_sun_removed   = remove_sun && baked.sun.found;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    // Warning level on purpose: this is the "HDR environment or the fallback" choice the Mac check asks about.
    std::ostringstream sun_text;
    if (baked.sun.found)
        sun_text << "sun found at " << baked.sun.dir[0] << "," << baked.sun.dir[1] << "," << baked.sun.dir[2] << " (share " << baked.sun.share << ")";
    else
        sun_text << "no dominant light";
    BOOST_LOG_TRIVIAL(warning) << "Showcase: HDRI environment " << hdri.id << (hdri.procedural ? " (generated) " : " (" + hdri.file + ") ")
                               << image.width << "x" << image.height << ", scale " << baked.scale << ", " << sun_text.str()
                               << (m_hdri_sun_removed ? ", sun used as the key light" : "") << "; prepared in " << int(ms) << " ms";
    return &m_hdri_info;
}

bool ShowcaseRenderer::sun_key(float &azimuth_deg, float &elevation_deg, std::array<float, 3> &color) const
{
    if (m_scene == nullptr || !m_scene->lighting.sun_from_env || !m_scene->lighting.world_fixed || !m_env_is_hdri || !m_hdri_sun_removed ||
        !m_hdri_sun.found)
        return false;
    const std::array<float, 3> &e = m_hdri_sun.dir;
    // The environment is turned by env_rotation about +Z, as the shaders do (they rotate a world
    // direction by -rotation to look the environment up), so the sun in the world is turned by +rotation.
    const double rot = double(m_scene->lighting.env_rotation_deg) * PI / 180.;
    const double wx  = std::cos(rot) * double(e[0]) - std::sin(rot) * double(e[1]);
    const double wy  = std::sin(rot) * double(e[0]) + std::cos(rot) * double(e[1]);
    azimuth_deg      = float(std::atan2(wy, wx) * 180. / PI);
    // A sun below the horizon still has to light and shadow something.
    elevation_deg    = std::max(3.f, float(std::asin(std::clamp(double(e[2]), -1., 1.)) * 180. / PI));
    color            = { m_hdri_sun.color[0] * m_hdri_sun.key_strength, m_hdri_sun.color[1] * m_hdri_sun.key_strength,
                         m_hdri_sun.color[2] * m_hdri_sun.key_strength };
    return true;
}

bool ShowcaseRenderer::ensure_floor_texture(float &tile_mm, float &roughness)
{
    if (m_scene == nullptr)
        return false;
    const Showcase::Floor &fl = m_scene->floor;
    std::string key;
    if (fl.type == Showcase::FloorType::Texture)
        key = "builtin:" + fl.texture;
    else if (fl.type == Showcase::FloorType::Image && !fl.image.empty())
        key = "image:" + fl.image;
    else
        return false;
    if (key != m_floor_key) {
        if (m_floor_texture != 0) {
            glsafe(::glDeleteTextures(1, &m_floor_texture));
            m_floor_texture = 0;
        }
        m_floor_key = key;
        ShowcaseImage image;
        bool          ok = false;
        if (fl.type == Showcase::FloorType::Texture) {
            if (const Showcase::FloorTextureInfo *info = showcase_floors().find(fl.texture)) {
                ok                = showcase_load_rgba_file(showcase_floor_path(*info), image);
                m_floor_tile_mm   = info->tile_mm;
                m_floor_roughness = info->roughness;
            }
        } else if (m_project != nullptr) {
            if (const Showcase::ImageBlob *blob = m_project->find_image(fl.image))
                ok = showcase_decode_image(blob->bytes, image);
            m_floor_roughness = 0.6f;
        }
        if (ok)
            m_floor_texture = showcase_upload_texture(image, true);
        else
            BOOST_LOG_TRIVIAL(warning) << "Showcase: the floor picture " << key << " could not be read";
    }
    if (m_floor_texture == 0)
        return false;
    tile_mm   = fl.type == Showcase::FloorType::Texture ? m_floor_tile_mm * fl.texture_scale : fl.texture_size;
    roughness = m_floor_roughness;
    return true;
}

// ------------------------------------------------------------------------------------------------
// Drawing
// ------------------------------------------------------------------------------------------------

void ShowcaseRenderer::ensure_fullscreen_quad()
{
    GLModel &quad = m_canvas.m_background;
    if (quad.is_initialized())
        return;
    quad.reset();
    GLModel::Geometry init_data;
    init_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P2 };
    init_data.reserve_vertices(4);
    init_data.reserve_indices(6);
    init_data.add_vertex(Vec2f(-1.0f, -1.0f));
    init_data.add_vertex(Vec2f(1.0f, -1.0f));
    init_data.add_vertex(Vec2f(1.0f, 1.0f));
    init_data.add_vertex(Vec2f(-1.0f, 1.0f));
    init_data.add_triangle(0, 1, 2);
    init_data.add_triangle(2, 3, 0);
    quad.init_from(std::move(init_data));
}

void ShowcaseRenderer::ensure_floor_model()
{
    if (m_floor_model == nullptr)
        m_floor_model = new GLModel();
    if (m_floor_model->is_initialized())
        return;
    const int segments = 96;
    GLModel::Geometry disc;
    disc.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };
    disc.reserve_vertices(segments + 1);
    disc.reserve_indices(segments * 3);
    disc.add_vertex(Vec3f(0.f, 0.f, 0.f));
    for (int i = 0; i < segments; ++i) {
        const float a = 2.f * float(PI) * float(i) / float(segments);
        disc.add_vertex(Vec3f(std::cos(a), std::sin(a), 0.f));
    }
    for (int i = 0; i < segments; ++i)
        disc.add_triangle(0, 1 + i, 1 + (i + 1) % segments);
    m_floor_model->init_from(std::move(disc));
}

bool ShowcaseRenderer::ensure_background_texture()
{
    if (m_scene == nullptr || m_project == nullptr || m_scene->background.image.empty())
        return false;
    // 1h-2b: a backplate's own turn and mirror are part of the picture uploaded.
    const Showcase::Background &bg = m_scene->background;
    const bool        plate = bg.type == Showcase::BackgroundType::Backplate;
    const int         turn  = plate ? Showcase::floor_rotation_snap(double(bg.plate_rotation)) : 0;
    const bool        flip  = plate && bg.plate_flip;
    const std::string key   = bg.image + (turn != 0 || flip ? "#" + std::to_string(turn) + (flip ? "f" : "") : std::string());
    if (m_bg_texture != 0 && m_bg_image_key == key)
        return true;
    const Showcase::ImageBlob *blob = m_project->find_image(bg.image);
    if (blob == nullptr || blob->bytes.empty())
        return false;
    // Decoded with the file's EXIF orientation applied (a phone photo stored sideways).
    ShowcaseImage decoded;
    if (!showcase_decode_image(blob->bytes, decoded)) {
        BOOST_LOG_TRIVIAL(warning) << "Showcase: the backdrop image could not be decoded";
        m_bg_image_key = key;   // do not retry every frame
        return false;
    }
    int w = decoded.width, h = decoded.height;
    std::vector<uint8_t> rgba = std::move(decoded.rgba);
    if (flip)
        Showcase::orient_rgba(rgba, w, h, 2);
    Showcase::orient_rgba(rgba, w, h, Showcase::rotation_orientation(turn));
    if (m_bg_texture == 0)
        glsafe(::glGenTextures(1, &m_bg_texture));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_bg_texture));
    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data()));
    // Mipmapped for the S2 blur; a sharp backdrop reads level 0 only, as in S1.
    glsafe(::glGenerateMipmap(GL_TEXTURE_2D));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    m_bg_image_w   = w;
    m_bg_image_h   = h;
    m_bg_image_key = key;
    return true;
}

void ShowcaseRenderer::draw_background(const DrawTarget &t)
{
    m_bg_ground = false;
    ensure_fullscreen_quad();
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_BLEND));

    const ColorRGBA white(1.f, 1.f, 1.f, 1.f);
    const ColorRGBA grey(0.85f, 0.86f, 0.88f, 1.f);
    Showcase::BackgroundType type = m_scene ? m_scene->background.type : Showcase::BackgroundType::VerticalGradient;
    ColorRGBA c1 = m_scene ? showcase_color(m_scene->background.color1, white) : white;
    ColorRGBA c2 = m_scene ? showcase_color(m_scene->background.color2, grey) : grey;

    if (type == Showcase::BackgroundType::Transparent && !t.live) {
        // An export with a transparent backdrop: leave the clear colour (alpha 0).
        glsafe(::glDepthMask(GL_TRUE));
        glsafe(::glEnable(GL_DEPTH_TEST));
        return;
    }

    GLShaderProgram *shader = wxGetApp().get_shader("showcase_background");
    if (shader == nullptr) {
        // Fallback: the editing views' two-colour gradient.
        shader = wxGetApp().get_shader("background");
        if (shader != nullptr) {
            shader->start_using();
            const bool solid = type == Showcase::BackgroundType::Solid;
            shader->set_uniform("top_color", c1);
            shader->set_uniform("bottom_color", solid ? c1 : c2);
            m_canvas.m_background.render();
            shader->stop_using();
        }
        glsafe(::glDepthMask(GL_TRUE));
        glsafe(::glEnable(GL_DEPTH_TEST));
        return;
    }

    int mode = 0;
    switch (type) {
    case Showcase::BackgroundType::Solid: mode = 0; break;
    case Showcase::BackgroundType::VerticalGradient: mode = 1; break;
    case Showcase::BackgroundType::RadialGradient: mode = 2; break;
    case Showcase::BackgroundType::Image: mode = ensure_background_texture() ? 3 : 1; break;
    case Showcase::BackgroundType::Transparent: mode = 4; break;
    case Showcase::BackgroundType::Environment: mode = 5; break;
    // 1h-2: the photo backplate is the picture filling the frame.
    case Showcase::BackgroundType::Backplate: mode = ensure_background_texture() ? 3 : 1; break;
    }
    // S2: the environment behind the model; without one, the scene's two colours as a gradient.
    const Showcase::EnvironmentInfo *env = mode == 5 ? ensure_environment() : nullptr;
    if (mode == 5 && env == nullptr)
        mode = 1;
    // 1h-1: an HDRI environment draws its sharp panorama (mode 6) instead of the blurred cube.
    if (mode == 5 && m_env_is_hdri && m_hdri_backdrop != 0)
        mode = 6;

    const float fw = std::max(1e-6f, (t.frame[2] - t.frame[0]) * float(t.width));
    const float fh = std::max(1e-6f, (t.frame[3] - t.frame[1]) * float(t.height));
    const float frame_aspect = fw / fh;

    shader->start_using();
    shader->set_uniform("mode", mode);
    shader->set_uniform("color1", c1);
    shader->set_uniform("color2", c2);
    shader->set_uniform("frame_rect", std::array<float, 4>{ t.frame[0], t.frame[1], t.frame[2], t.frame[3] });
    shader->set_uniform("frame_aspect", frame_aspect);
    shader->set_uniform("viewport_size", Vec2f(float(t.width), float(t.height)));
    const float blur = m_scene ? std::clamp(m_scene->background.blur, 0.f, 1.f) : 0.f;
    shader->set_uniform("blur", blur);
    shader->set_uniform("scene_dim", m_scene ? m_scene->materials.scene_dim() : 0.f);   // glow G1: lights off
    // Level 7 of a 4096 px picture is 32 px: very soft, still recognisable.
    shader->set_uniform("image_lod", blur * 7.f);
    if (mode == 5 || mode == 6) {
        const Camera &camera = wxGetApp().plater()->get_camera();
        const Matrix4d inv_vp = (camera.get_projection_matrix().matrix() * camera.get_view_matrix().matrix()).inverse();
        shader->set_uniform("inv_view_projection", inv_vp);
        shader->set_uniform("camera_position", camera.get_position());
        shader->set_uniform("env_max_lod", float(std::max(0, showcase_environments().levels - 1)));
        shader->set_uniform("env_rotation", float(m_scene->lighting.env_rotation_deg * PI / 180.));
        shader->set_uniform("env_exposure", m_scene->lighting.env_intensity * std::exp2(m_scene->lighting.exposure));
        shader->set_uniform("tone_curve", int(m_scene->lighting.tone));
        shader->set_uniform("env_map", SHOWCASE_ENV_UNIT);
        // 1h-2: projected onto the ground the model stands on, or an infinite panorama, maybe tilted.
        m_bg_ground = scene_ground_dome(m_bg_dome);
        shader->set_uniform("ground_on", m_bg_ground);
        shader->set_uniform("ortho_view", camera.get_type() == Camera::EType::Ortho);
        if (m_bg_ground) {
            shader->set_uniform("ground_center", Vec3d(m_bg_dome.center[0], m_bg_dome.center[1], m_bg_dome.center[2]));
            shader->set_uniform("ground_radius", float(m_bg_dome.radius));
            shader->set_uniform("ground_floor_radius", float(m_bg_dome.floor_radius()));
        }
        const float pitch = m_scene->background.backdrop_pitch;
        const bool  tilt  = !m_bg_ground && pitch != 0.f;
        shader->set_uniform("tilt_on", tilt);
        if (tilt) {
            const Vec3d                 fwd = camera.get_dir_forward();
            const std::array<double, 9> m   = Showcase::backdrop_pitch_matrix(double(pitch), { fwd.x(), fwd.y(), fwd.z() });
            Matrix3d                    tm;
            tm << m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8];
            shader->set_uniform("backdrop_tilt", tm);
        }
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_ENV_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_CUBE_MAP, m_env_texture));
        glsafe(::glActiveTexture(GL_TEXTURE0));
    }
    if (mode == 6) {
        shader->set_uniform("image_tex", 0);
        glsafe(::glActiveTexture(GL_TEXTURE0));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_hdri_backdrop));
    }
    if (mode == 3) {
        // Fill (cover), fit (contain, the rest in colour 1) or tile (three rows of the picture).
        const float ia = float(m_bg_image_w) / float(std::max(1, m_bg_image_h));
        float sx = 1.f, sy = 1.f;
        const Showcase::ImageFit fit = type == Showcase::BackgroundType::Backplate ? Showcase::ImageFit::Fill : m_scene->background.fit;
        if (type == Showcase::BackgroundType::Backplate) {
            // 1h-2b: the backplate's zoom and pan (zoom 1, no pan = the cover fit below).
            const Showcase::Background &b = m_scene->background;
            const Showcase::PlateMapping pm = Showcase::plate_mapping(double(ia), double(frame_aspect), double(b.plate_zoom),
                                                                      double(b.plate_offset_x), double(b.plate_offset_y));
            sx = float(pm.sx);
            sy = float(pm.sy);
        } else if (fit == Showcase::ImageFit::Tile) {
            sy = 3.f;
            sx = 3.f * frame_aspect / ia;
        } else {
            const bool wider = ia > frame_aspect;
            if ((fit == Showcase::ImageFit::Fill) == wider)
                sx = frame_aspect / ia;
            else
                sy = ia / frame_aspect;
        }
        float ox = fit == Showcase::ImageFit::Tile ? 0.f : 0.5f - 0.5f * sx;
        float oy = fit == Showcase::ImageFit::Tile ? 0.f : 0.5f - 0.5f * sy;
        if (type == Showcase::BackgroundType::Backplate) {
            ox = float(0.5 + 0.5 * std::clamp(double(m_scene->background.plate_offset_x), -1., 1.)) - 0.5f * sx;
            oy = float(0.5 + 0.5 * std::clamp(double(m_scene->background.plate_offset_y), -1., 1.)) - 0.5f * sy;
        }
        shader->set_uniform("uv_transform", std::array<float, 4>{ sx, sy, ox, oy });
        shader->set_uniform("tile", fit == Showcase::ImageFit::Tile);
        // 1h-2b: a backplate continues past the safe frame (the live view's margins show more photo, not
        // the backdrop colour); inside the frame it is the same.
        shader->set_uniform("extend", type == Showcase::BackgroundType::Backplate);
        shader->set_uniform("image_tex", 0);
        glsafe(::glActiveTexture(GL_TEXTURE0));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_bg_texture));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, fit == Showcase::ImageFit::Tile ? GL_REPEAT : GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, fit == Showcase::ImageFit::Tile ? GL_REPEAT : GL_CLAMP_TO_EDGE));
    }
    m_canvas.m_background.render();
    if (mode == 3 || mode == 6)
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    if (mode == 5 || mode == 6) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_ENV_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_CUBE_MAP, 0));
        glsafe(::glActiveTexture(GL_TEXTURE0));
    }
    shader->stop_using();

    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_DEPTH_TEST));
}

void ShowcaseRenderer::draw_floor(const DrawTarget &t)
{
    (void) t;
    if (!floor_drawn())
        return;
    const Camera &camera = wxGetApp().plater()->get_camera();
    // From below the floor there is nothing to see of it.
    if (camera.get_position().z() < 0.)
        return;
    GLShaderProgram *shader = wxGetApp().get_shader("showcase_floor");
    if (shader == nullptr)
        return;
    ensure_floor_model();

    Vec3d  center;
    double radius;
    floor_disc(center, radius);
    Transform3d model = Transform3d::Identity();
    model.translate(center);
    model.scale(Vec3d(radius, radius, 1.));

    const Showcase::Floor &fl = m_scene->floor;
    // 1h-2: over a ground-projected environment or a photo backplate the floor is a shadow catcher.
    const Showcase::FloorType ft = Showcase::effective_floor_type(*m_scene);
    int mode = 1;
    if (ft == Showcase::FloorType::Solid)
        mode = 2;
    else if (ft == Showcase::FloorType::Grid)
        mode = 3;
    // S2: a photo floor, plain colour while its picture is missing.
    float tile_mm = 500.f, roughness = 0.2f;
    if (ft == Showcase::FloorType::Texture || ft == Showcase::FloorType::Image)
        mode = ensure_floor_texture(tile_mm, roughness) ? 4 : 2;

    const bool shadows = m_canvas.m_shadow_map_valid && m_canvas.m_shadow_map_texture_id != 0;
    const std::vector<Showcase::LightSource> lights = scene_lights(camera);
    const Vec3f light = lights.empty() ? Vec3f(0.f, 0.f, 1.f) : Vec3f(lights[0].dir[0], lights[0].dir[1], lights[0].dir[2]);
    Vec3f tint(0.f, 0.f, 0.f);
    if (!lights.empty()) {
        const float m = std::max({ lights[0].color[0], lights[0].color[1], lights[0].color[2], 1e-6f });
        tint = Vec3f(lights[0].color[0] / m, lights[0].color[1] / m, lights[0].color[2] / m);
    }
    GLint vp[4] = { 0, 0, 1, 1 };
    glsafe(::glGetIntegerv(GL_VIEWPORT, vp));

    // The floor is under every object, so it can never hide one: no depth test or write. Objects
    // drawn afterwards cover it, and SSAO sees only the objects.
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glEnable(GL_BLEND));
    // Alpha accumulates as coverage, so a transparent export keeps the shadow as alpha.
    glsafe(::glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glDisable(GL_CULL_FACE));

    shader->start_using();
    if (shadows) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_SHADOW_MAP_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_canvas.m_shadow_map_texture_id));
    }
    if (mode == 4) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_FLOOR_TEX_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_floor_texture));
    }
    if (m_refl_valid) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_REFLECTION_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_refl_tex));
    }
    if (m_contact_valid) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_CONTACT_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_contact_tex[0]));
    }
    // Realism 1d: coloured, lighter shadows under translucent filaments (unit 3).
    const bool transmit = shadows && m_transmit_valid;
    if (transmit) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + 3));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_transmit_tex));
    }
    glsafe(::glActiveTexture(GL_TEXTURE0));
    shader->set_uniform("use_transmit", transmit);
    shader->set_uniform("transmit_map", 3);
    shader->set_uniform("view_model_matrix", camera.get_view_matrix() * model);
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    shader->set_uniform("model_matrix", model);
    shader->set_uniform("use_shadow", shadows);
    shader->set_uniform("shadow_map", SHOWCASE_SHADOW_MAP_UNIT);
    shader->set_uniform("shadow_light_vp", m_canvas.m_shadow_light_vp);
    shader->set_uniform("shadow_map_texel", 1.0f / float(std::max(1u, m_canvas.m_shadow_map_size)));
    shader->set_uniform("shadow_softness", m_scene->lighting.shadow_softness);
    shader->set_uniform("mode", mode);
    shader->set_uniform("scene_dim", m_scene->materials.scene_dim());   // glow G1: lights off
    shader->set_uniform("floor_color", showcase_color(fl.color, ColorRGBA(0.95f, 0.95f, 0.95f, 1.f)));
    shader->set_uniform("shadow_strength", fl.shadow_strength);
    shader->set_uniform("fade_start", 0.45f);
    shader->set_uniform("grid_spacing", fl.grid_spacing);
    shader->set_uniform("light_dir", light);
    shader->set_uniform("light_tint", tint);
    shader->set_uniform("floor_tex", SHOWCASE_FLOOR_TEX_UNIT);
    shader->set_uniform("tile_mm", tile_mm);
    shader->set_uniform("floor_uv", Showcase::floor_uv_matrix(fl.rotation, fl.flip));
    shader->set_uniform("contact_tex", SHOWCASE_CONTACT_UNIT);
    shader->set_uniform("use_contact", m_contact_valid);
    shader->set_uniform("contact_rect", std::array<float, 4>{ m_contact_rect[0], m_contact_rect[1], m_contact_rect[2], m_contact_rect[3] });
    shader->set_uniform("contact_strength", fl.contact_shadow);
    shader->set_uniform("reflection_tex", SHOWCASE_REFLECTION_UNIT);
    shader->set_uniform("use_reflection", m_refl_valid);
    shader->set_uniform("reflection_strength", fl.reflection);
    // Rougher floors blur the mirror image through its mips.
    shader->set_uniform("reflection_lod", 0.5f + 3.5f * std::clamp(roughness, 0.f, 1.f));
    shader->set_uniform("viewport_origin", Vec2f(float(vp[0]), float(vp[1])));
    shader->set_uniform("viewport_size", Vec2f(float(vp[2]), float(vp[3])));
    shader->set_uniform("camera_position", camera.get_position());
    m_floor_model->render();
    for (int unit : { SHOWCASE_SHADOW_MAP_UNIT, SHOWCASE_FLOOR_TEX_UNIT, SHOWCASE_REFLECTION_UNIT, SHOWCASE_CONTACT_UNIT, 3 }) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + unit));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    }
    glsafe(::glActiveTexture(GL_TEXTURE0));
    shader->stop_using();

    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_DEPTH_TEST));
}

void ShowcaseRenderer::draw_objects()
{
    GLVolumeCollection &volumes = m_canvas.m_volumes;
    if (volumes.empty())
        return;
    GLShaderProgram *shader = wxGetApp().get_shader("phong");
    if (shader == nullptr)
        shader = wxGetApp().get_shader("gouraud");
    if (shader == nullptr)
        return;

    const Camera                 &camera = wxGetApp().plater()->get_camera();
    const RealisticRenderSettings rs     = m_canvas._render_settings();

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_TRUE));
    // Every volume's colour, its own print volume test off (a presentation never darkens an object
    // that overhangs the plate), no clipping, no sinking contours.
    volumes.set_print_volume({ 3, { -FLT_MAX, -FLT_MAX, FLT_MAX, FLT_MAX }, { -FLT_MAX, FLT_MAX } });
    volumes.set_z_range(-FLT_MAX, m_build_clip_z < 1e9 ? float(m_build_clip_z) : FLT_MAX);
    volumes.set_clipping_plane(ClippingPlane::ClipsNothing().get_data());
    volumes.set_show_sinking_contours(false);

    shader->start_using();
    const bool sample_shadows = m_canvas.m_shadow_map_valid && m_canvas.m_shadow_map_texture_id != 0;
    if (sample_shadows) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_SHADOW_MAP_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_canvas.m_shadow_map_texture_id));
        glsafe(::glActiveTexture(GL_TEXTURE0));
        shader->set_uniform("shadow_map", SHOWCASE_SHADOW_MAP_UNIT);
        shader->set_uniform("shadow_light_vp", m_canvas.m_shadow_light_vp);
        shader->set_uniform("shadow_map_texel", 1.0f / static_cast<float>(m_canvas.m_shadow_map_size));
        shader->set_uniform("shadow_intensity", rs.shadow_intensity);
    } else
        shader->set_uniform("shadow_intensity", 0.0f);
    volumes.set_shadow_map_texture(sample_shadows ? m_canvas.m_shadow_map_texture_id : 0);
    GLCanvas3D::_set_key_light_uniforms(*shader, rs, camera.get_view_matrix());

    const Size cnv  = m_canvas.get_canvas_size();
    auto       keep = [](const GLVolume &v) { return v.is_active && (!v.is_modifier || v.is_wipe_tower); };
    volumes.render(GLVolumeCollection::ERenderType::Opaque, false, camera, cnv, keep, false);
    volumes.render(GLVolumeCollection::ERenderType::Transparent, false, camera, cnv, keep, false);

    if (sample_shadows) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_SHADOW_MAP_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        glsafe(::glActiveTexture(GL_TEXTURE0));
    }
    // gouraud and phong serve the editing views too: leave them as those expect.
    shader->set_uniform("shadow_intensity", 0.0f);
    shader->set_uniform("use_custom_key_light", false);
    volumes.set_shadow_map_texture(0);
    shader->stop_using();
}

// Multi-colour (coextruded) filaments: each slot's colours, split, rotation and twist from the
// project (the visual-only keys), as the shaders' uniform table (P3 toolpaths, P4 mesh).
static MultiColour::UniformTable showcase_multicolour_table(const std::vector<ShowcaseFilament> &filaments)
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return MultiColour::UniformTable();
    std::vector<float> diameters;
    for (size_t e = 0; e < size_t(MultiColour::GLSL_SLOTS) && e < filaments.size(); ++e) {
        float d = 1.75f;
        if (const Preset *p = bundle->filaments.find_preset(filaments[e].preset_name, false);
            p != nullptr && p->config.has("filament_diameter"))
            d = float(p->config.opt_float("filament_diameter", 0u));
        diameters.push_back(d);
    }
    // The same table the toolpath mode and Preview build (each slot's own settings from the project).
    return MultiColour::table_from_config(bundle->project_config, diameters);
}

// Glow-in-the-dark (G1): which slots glow and in what colour, from the project (the visual-only keys),
// and the project-wide intensity, as the shaders' table.
static Glow::UniformTable showcase_glow_table()
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return Glow::UniformTable();
    // Drawn twice a frame (the object pass and the floor's mirror pass), and on every entry into
    // Showcase: rebuilt only when a value it is made from changed.
    static std::string        cached_signature;
    static Glow::UniformTable cached_table;
    static bool               cached = false;
    std::string               signature = Glow::signature(*bundle);
    if (!cached || signature != cached_signature) {
        cached_table     = Glow::pack_uniforms(Glow::slots_from_bundle(*bundle), Glow::intensity_from_config(bundle->project_config));
        cached_signature = std::move(signature);
        cached           = true;
    }
    return cached_table;
}

static void showcase_set_multicolour_uniforms(GLShaderProgram &shader, const MultiColour::UniformTable &t)
{
    auto vec4s = [&shader](const char *name, const float *data, int count) {
        if (const int at = shader.get_uniform_location(name); at >= 0)
            glsafe(::glUniform4fv(at, count, data));
    };
    vec4s("mc_colors", t.colors.data(), int(t.colors.size() / 4));
    vec4s("mc_bounds", t.bounds.data(), int(t.bounds.size() / 4));
    vec4s("mc_params", t.params.data(), int(t.params.size() / 4));
    vec4s("mc_global", t.global.data(), 1);
    vec4s("mc_global2", t.global2.data(), 1);
    vec4s("mc_grad", t.grad.data(), int(t.grad.size() / 4));
}

// S2: the objects with the filament materials. Draws each visible volume itself (rather than through
// GLVolumeCollection::render) so every filament - also every painted colour of a multi-material
// volume - gets its own finish. Opaque first; translucent filaments after, sorted back to front per
// volume and drawn back faces then front faces (D15). `mirrored` draws them reflected in the floor
// (Z = 0) for the glossy floor.
bool ShowcaseRenderer::draw_objects_material(bool mirrored, bool hdr)
{
    if (m_scene == nullptr)
        return false;
    // Every filament's colour (painted and mixed ones too) and finish.
    const std::vector<ColorRGBA>        colors    = get_extruders_colors();
    const std::vector<ShowcaseFilament> filaments = showcase_filaments();

    // Multi-colour P4 (tests/design_multicolour_filament_view.md 7.3): coextruded slots without a
    // slice, through the material program built with the shared functions. With no such slot (or
    // the scene's "Coextruded colours" off) the plain program draws, exactly as before.
    MultiColour::UniformTable multicolour;
    GLShaderProgram          *shader = nullptr;
    if (m_scene->materials.coextruded_look) {
        multicolour = showcase_multicolour_table(filaments);
        if (multicolour.any_multi)
            shader = wxGetApp().get_shader("showcase_material_mc");
    }
    const bool mc = shader != nullptr;
    if (shader == nullptr)
        shader = wxGetApp().get_shader("showcase_material");
    if (shader == nullptr)
        return false;
    GLVolumeCollection &volumes = m_canvas.m_volumes;
    if (volumes.empty())
        return true;

    const Camera &camera = wxGetApp().plater()->get_camera();
    Transform3d   view   = camera.get_view_matrix();
    Vec3d         eye    = camera.get_position();
    if (mirrored) {
        Transform3d m = Transform3d::Identity();
        m.scale(Vec3d(1., 1., -1.));
        view = view * m;
        eye.z() = -eye.z();
    }
    const Transform3d &projection = camera.get_projection_matrix();
    const RealisticRenderSettings rs = m_canvas._render_settings();

    auto finish_of = [this, &filaments](int filament) {
        if (filament >= 1 && size_t(filament) <= filaments.size())
            return m_scene->materials.finish_for(filament, filaments[size_t(filament - 1)].preset_name, filaments[size_t(filament - 1)].type);
        const Showcase::Finish *f = m_scene->materials.override_for(filament);
        return f != nullptr ? *f : Showcase::Finish::Standard;
    };
    auto color_of = [&colors](int filament, const ColorRGBA &fallback) {
        return filament >= 1 && size_t(filament) <= colors.size() ? colors[size_t(filament - 1)] : fallback;
    };

    struct Item
    {
        GLVolume        *volume = nullptr;
        int              sub    = -1;   // painted part (GLVolume::mmuseg_models), -1 = the whole volume
        ColorRGBA        color;
        Showcase::Finish finish = Showcase::Finish::Standard;
        double           depth  = 0.;
        int              filament = 0;  // 1-based, 0 = none (the wipe tower)
        const ModelVolume *mv   = nullptr;  // P4: its mesh, for the smooth-normal copy
    };
    std::vector<Item> opaque, translucent;
    const ModelObjectPtrs &objects = wxGetApp().model().objects;
    for (GLVolume *v : volumes.volumes) {
        if (v == nullptr || !v->is_active || (v->is_modifier && !v->is_wipe_tower))
            continue;
        Item it;
        it.volume = v;
        it.depth  = v->transformed_bounding_box().transformed(view).max.z();
        if (v->is_wipe_tower) {
            it.color = v->color;
            opaque.push_back(it);
            continue;
        }
        const ModelObject *mo = v->object_idx() >= 0 && size_t(v->object_idx()) < objects.size() ? objects[size_t(v->object_idx())] : nullptr;
        const ModelVolume *mv = mo != nullptr && v->volume_idx() >= 0 && size_t(v->volume_idx()) < mo->volumes.size() ?
                                    mo->volumes[size_t(v->volume_idx())] : nullptr;
        int extruder = mv != nullptr ? mv->extruder_id() : v->extruder_id;
        it.mv        = mv;
        if (extruder <= 0)
            extruder = 1;
        auto push = [&](Item item, int filament) {
            item.color    = color_of(filament, v->color);
            item.finish   = finish_of(filament);
            item.filament = filament;
            (Showcase::material_params(item.finish).alpha < 1.f || item.color.a() < 1.f ? translucent : opaque).push_back(item);
        };
        if (mv != nullptr && showcase_ensure_painted_parts(*v, *mv, showcase_instance_matrix(*v, mo), colors.size())) {
            // Multi-material painting (and modifiers on a filament): one part per filament, as
            // GLVolume::simple_render keeps them.
            for (size_t i = 0; i < v->mmuseg_models.size(); ++i) {
                if (!v->mmuseg_models[i].is_initialized())
                    continue;
                Item part  = it;
                part.sub   = int(i);
                const int filament = i == 0 ? extruder : (i <= colors.size() ? int(i) : 1);
                push(part, filament);
            }
        } else
            push(it, extruder);
    }
    std::sort(translucent.begin(), translucent.end(), [](const Item &a, const Item &b) { return a.depth < b.depth; });

    // Realism 1d: how thick the plastic is, for the filaments that let light through (not in the
    // mirror: it takes a typical wall). Nothing is drawn when none does.
    const float translucency = m_scene->materials.translucency;
    m_thick_valid            = false;
    if (!mirrored) {
        std::vector<std::pair<GLVolume *, int>> thick_items;
        for (const std::vector<Item> *list : { &opaque, &translucent })
            for (const Item &it : *list)
                if (!it.volume->is_wipe_tower && Showcase::effective_translucency(it.finish, translucency).transmission > 0.f)
                    thick_items.emplace_back(it.volume, it.sub);
        if (!thick_items.empty())
            m_thick_valid = render_thickness(thick_items, view, projection, eye);
    }

    // Realism 1f: the imperfections; the seam and the strings come from the plate's slice.
    const Showcase::Imperfections imp = m_scene->materials.imperfections;
    const bool imp_on    = imp.wobble > 0.f || imp.seam > 0.f || imp.colour > 0.f;
    const bool slice_imp = (imp.seam > 0.f || imp.strings > 0.f) && ensure_slice_imperfections();

    // Frame uniforms.
    shader->start_using();
    shader->set_uniform("imp_wobble", imp.wobble);
    shader->set_uniform("imp_seam", slice_imp ? imp.seam : 0.f);
    shader->set_uniform("imp_colour", imp.colour);
    shader->set_uniform("seam_table", 9);
    shader->set_uniform("seam_count", slice_imp && imp.seam > 0.f ? m_seam_count : 0);
    shader->set_uniform("seam_table_width", std::max(1, m_seam_width));
    if (slice_imp && imp.seam > 0.f && m_seam_tex != 0) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + 9));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_seam_tex));
        glsafe(::glActiveTexture(GL_TEXTURE0));
    }
    shader->set_uniform("use_thickness", m_thick_valid);
    shader->set_uniform("thickness_map", 8);
    shader->set_uniform("thickness_viewport", std::array<float, 4>{ m_thick_viewport[0], m_thick_viewport[1], m_thick_viewport[2], m_thick_viewport[3] });
    if (m_thick_valid) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + 8));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_thick_tex));
        glsafe(::glActiveTexture(GL_TEXTURE0));
    }
    if (mc)
        showcase_set_multicolour_uniforms(*shader, multicolour);
    const bool sample_shadows = m_canvas.m_shadow_map_valid && m_canvas.m_shadow_map_texture_id != 0;
    if (sample_shadows) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_SHADOW_MAP_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_canvas.m_shadow_map_texture_id));
    }
    const Showcase::EnvironmentInfo *env = ensure_environment();
    if (env != nullptr) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_ENV_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_CUBE_MAP, m_env_texture));
    }
    glsafe(::glActiveTexture(GL_TEXTURE0));
    shader->set_uniform("shadow_map", SHOWCASE_SHADOW_MAP_UNIT);
    shader->set_uniform("shadow_light_vp", m_canvas.m_shadow_light_vp);
    shader->set_uniform("shadow_map_texel", 1.0f / float(std::max(1u, m_canvas.m_shadow_map_size)));
    shader->set_uniform("shadow_intensity", sample_shadows ? rs.shadow_intensity : 0.f);
    shader->set_uniform("shadow_softness", m_scene->lighting.shadow_softness);
    const std::vector<Showcase::LightSource> lights = scene_lights(camera);
    shader->set_uniform("light_count", int(std::min<size_t>(lights.size(), 3)));
    for (size_t i = 0; i < 3; ++i) {
        const Showcase::LightSource l = i < lights.size() ? lights[i] : Showcase::LightSource();
        const std::string           n = std::to_string(i);
        shader->set_uniform(("light_dir[" + n + "]").c_str(), Vec3f(l.dir[0], l.dir[1], l.dir[2]));
        shader->set_uniform(("light_color[" + n + "]").c_str(), Vec3f(l.color[0], l.color[1], l.color[2]));
    }
    shader->set_uniform("camera_position", eye);
    shader->set_uniform("exposure", std::exp2(m_scene->lighting.exposure));
    // Glow G1: the lights-off view takes the light away from everything and lets the glow slots shine.
    const float                glow_dim   = m_scene->materials.scene_dim();
    const Glow::UniformTable   glow_table = glow_dim > 0.f ? showcase_glow_table() : Glow::UniformTable();
    shader->set_uniform("scene_dim", glow_dim);
    shader->set_uniform("glow_intensity", glow_table.intensity);
    // 1a: linear light into the HDR layer (the post pass applies the exposure and the curve), or
    // tone-mapped sRGB (the floor's mirror, which the floor composites in display space).
    shader->set_uniform("hdr_output", hdr);
    shader->set_uniform("force_opaque", hdr);
    shader->set_uniform("tone_curve", int(m_scene->lighting.tone));
    shader->set_uniform("use_env", env != nullptr);
    shader->set_uniform("env_map", SHOWCASE_ENV_UNIT);
    shader->set_uniform("env_max_lod", float(std::max(0, showcase_environments().levels - 1)));
    shader->set_uniform("env_intensity", m_scene->lighting.env_intensity);
    shader->set_uniform("env_rotation", float(m_scene->lighting.env_rotation_deg * PI / 180.));
    for (size_t i = 0; i < 9; ++i) {
        const std::array<float, 3> c = env != nullptr ? env->sh[i] : std::array<float, 3>{ 0.f, 0.f, 0.f };
        shader->set_uniform(("env_sh[" + std::to_string(i) + "]").c_str(), Vec3f(c[0], c[1], c[2]));
    }
    const float line_depth = Showcase::layer_line_depth(m_scene->materials.layer_lines);
    shader->set_uniform("line_depth", line_depth);
    shader->set_uniform("layer_table", SHOWCASE_LAYER_UNIT);
    // Nothing below the floor: a sinking part would show through a floor that writes no depth.
    shader->set_uniform("clip_floor", mirrored || floor_drawn());
    // S5: the build-up's clip plane (the cut shows its inside as a cap: both sides drawn below).
    const bool build_clip = m_build_clip_z < 1e9;
    shader->set_uniform("build_clip_z", build_clip ? float(m_build_clip_z) : 1e30f);

    auto draw = [&](const Item &it) {
        GLVolume *v = it.volume;
        const Showcase::MaterialParams mp = Showcase::material_params(it.finish);
        shader->set_uniform("mat_roughness", mp.roughness);
        shader->set_uniform("mat_f0", mp.f0);
        shader->set_uniform("mat_metal_tint", mp.metal_tint);
        shader->set_uniform("mat_anisotropy", mp.anisotropy);
        shader->set_uniform("mat_clearcoat", mp.clearcoat);
        shader->set_uniform("mat_alpha", v->is_wipe_tower ? 1.f : mp.alpha);
        shader->set_uniform("mat_line_shade", mp.line_shade);
        shader->set_uniform("mat_fiber_noise", mp.fiber_noise);
        // Realism 1d / 1e (0 for the wipe tower and the older finishes: the plain material).
        {
            const Showcase::Translucency tr = v->is_wipe_tower ? Showcase::Translucency() : Showcase::effective_translucency(it.finish, translucency);
            shader->set_uniform("mat_transmission", tr.transmission);
            shader->set_uniform("mat_density", tr.density);
            shader->set_uniform("mat_sss", tr.sss);
            const bool wt = v->is_wipe_tower;
            shader->set_uniform("mat_sheen", wt ? 0.f : mp.sheen);
            shader->set_uniform("mat_sparkle", wt ? 0.f : mp.sparkle);
            shader->set_uniform("mat_speckle", wt ? 0.f : mp.speckle);
            shader->set_uniform("mat_speckle_kind", wt ? 0 : int(mp.speckle_kind));
        }
        // Glow G1: this slot's glow (none for the wipe tower and with the lights on).
        {
            std::array<float, 4> glow{ 0.f, 0.f, 0.f, 0.f };
            if (glow_dim > 0.f && !v->is_wipe_tower && it.filament >= 1 && it.filament <= MultiColour::GLSL_SLOTS)
                std::copy_n(glow_table.slot.begin() + size_t(it.filament - 1) * 4, 4, glow.begin());
            shader->set_uniform("glow_slot", glow);
        }

        // 1c: an anisotropic finish needs the layers too, for the skin's turn per layer.
        const bool       aniso  = mp.anisotropy > 0.f && !v->is_wipe_tower;
        // P4: so does a coextruded slot (its stripes follow the skin's lines).
        const int        mc_slot = mc && !v->is_wipe_tower && it.filament >= 1 && size_t(it.filament) <= filaments.size() &&
                                           it.filament <= MultiColour::GLSL_SLOTS &&
                                           MultiColour::slot_is_multi(multicolour, it.filament - 1) ?
                                       it.filament - 1 : -1;
        const LayerInfo *layers = (line_depth > 0.f || aniso || mc_slot >= 0 || imp_on) && !v->is_wipe_tower ? layers_for(v->object_idx()) : nullptr;
        const int        mode   = layers != nullptr ? layers->mode : 0;
        shader->set_uniform("layer_mode", mode);
        if (layers != nullptr) {
            shader->set_uniform("first_layer_height", layers->first);
            shader->set_uniform("layer_height", layers->height);
            shader->set_uniform("layer_count", layers->count);
            shader->set_uniform("layer_table_width", layers->width);
            if (mode == 2) {
                glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_LAYER_UNIT));
                glsafe(::glBindTexture(GL_TEXTURE_2D, layers->texture));
                glsafe(::glActiveTexture(GL_TEXTURE0));
            }
        }

        const Transform3d world = v->world_matrix();

        // 1c: the silk sheen's tangent on flat top and bottom faces (Showcase::skin_tangent_mode()).
        int   skin_mode[2]  = { 0, 0 };
        int   skin_count[2] = { 0, 0 };
        float skin_angles[16] = {};
        Vec2f skin_center     = Vec2f::Zero();
        bool  zigzag[2]       = { true, true };
        if ((aniso || mc_slot >= 0) && layers != nullptr && layers->skin) {
            const double rotation = std::atan2(world.matrix()(1, 0), world.matrix()(0, 0)) * 180. / PI;
            for (int s = 0; s < 2; ++s) {
                Showcase::SkinSettings settings = s == 0 ? layers->skin_top : layers->skin_bottom;
                settings.model_rotation_deg     = rotation;
                const Showcase::SkinTangent st  = Showcase::skin_tangent_mode(settings);
                skin_mode[s] = int(st.pattern);
                zigzag[s]    = st.zigzag;
                if (st.pattern == Showcase::SkinPattern::Lines) {
                    if (st.angles_deg.size() > 8)
                        skin_mode[s] = int(Showcase::SkinPattern::Isotropic);   // more than the shader holds
                    else {
                        skin_count[s] = int(st.angles_deg.size());
                        for (size_t i = 0; i < st.angles_deg.size(); ++i)
                            skin_angles[size_t(s) * 8 + i] = float(double(st.angles_deg[i]) * PI / 180.);
                    }
                }
            }
            const BoundingBoxf3 box = v->transformed_bounding_box();
            skin_center             = Vec2f(float(box.center().x()), float(box.center().y()));
        }
        shader->set_uniform("skin_mode_top", skin_mode[0]);
        shader->set_uniform("skin_mode_bottom", skin_mode[1]);
        shader->set_uniform("skin_count_top", skin_count[0]);
        shader->set_uniform("skin_count_bottom", skin_count[1]);
        if (const int at = shader->get_uniform_location("skin_angles"); at >= 0)
            glsafe(::glUniform1fv(at, 16, skin_angles));
        shader->set_uniform("skin_center", skin_center);
        if (mc) {
            // P4: the slot drawn (-1 = its plain colour) and how its toolpaths would run.
            const MultiColour::MeshSkin skin = layers != nullptr ? layers->mc_skin : MultiColour::MeshSkin();
            shader->set_uniform("mc_slot", mc_slot);
            // The slicer turns walls in the plate's frame, so a mirrored instance keeps the direction.
            shader->set_uniform("mc_wall_dir", skin.wall_dir);
            shader->set_uniform("mc_spacing_top", skin.top_spacing);
            shader->set_uniform("mc_spacing_bottom", skin.bottom_spacing);
            shader->set_uniform("mc_spacing_first", skin.first_spacing);
            shader->set_uniform("mc_zigzag_top", zigzag[0]);
            shader->set_uniform("mc_zigzag_bottom", zigzag[1]);
            shader->set_uniform("mc_volume_per_mm", layers != nullptr ? layers->volume_per_mm : 0.f);
            shader->set_uniform("mc_layer_height", skin.layer_height);
            shader->set_uniform("mc_wall_band", skin.wall_band);
        }

        shader->set_uniform("view_model_matrix", view * world);
        shader->set_uniform("projection_matrix", projection);
        shader->set_uniform("volume_world_matrix", world);
        shader->set_uniform("world_normal_matrix", Matrix3d(world.matrix().block<3, 3>(0, 0).inverse().transpose()));
        if (v->is_left_handed())
            glsafe(::glFrontFace(GL_CW));
        if (v->is_wipe_tower)
            v->render();
        else if (it.sub >= 0) {
            GLModel &m = v->mmuseg_models[size_t(it.sub)];
            m.set_color(it.color);
            m.render();
        } else {
            // P4: a coextruded volume with smooth normals, so its colours follow the surface.
            GLModel *smooth = mc_slot >= 0 && it.mv != nullptr ? mc_smooth_model(*it.mv) : nullptr;
            GLModel &model  = smooth != nullptr ? *smooth : v->model;
            model.set_color(it.color);
            model.render();
        }
        if (v->is_left_handed())
            glsafe(::glFrontFace(GL_CCW));
    };

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glDisable(GL_BLEND));
    // A mirror flips the winding: draw both sides there. So does the build-up's cut.
    if (mirrored || build_clip)
        glsafe(::glDisable(GL_CULL_FACE));
    else {
        glsafe(::glEnable(GL_CULL_FACE));
        glsafe(::glCullFace(GL_BACK));
    }
    for (const Item &it : opaque)
        draw(it);

    if (!translucent.empty()) {
        // 1a: in the HDR layer the same blending keeps the colour premultiplied by coverage, which
        // the post pass divides out before the curve: one translucent layer over the backdrop looks
        // as before, translucent over opaque now mixes in linear light.
        shader->set_uniform("force_opaque", false);
        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
        glsafe(::glDepthMask(GL_FALSE));
        glsafe(::glEnable(GL_CULL_FACE));
        for (const Item &it : translucent) {
            glsafe(::glCullFace(GL_FRONT));
            draw(it);
            glsafe(::glCullFace(GL_BACK));
            draw(it);
        }
        glsafe(::glDepthMask(GL_TRUE));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
        glsafe(::glDisable(GL_BLEND));
    }
    // Realism 1f: the faint strings, last (translucent, over everything they hang in front of).
    if (!mirrored && slice_imp && imp.strings > 0.f && !m_wisps.empty())
        draw_strings(*shader, view, projection, eye, colors);
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glCullFace(GL_BACK));

    for (int unit : { SHOWCASE_SHADOW_MAP_UNIT, SHOWCASE_LAYER_UNIT, 8, 9 }) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + unit));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    }
    glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_ENV_UNIT));
    glsafe(::glBindTexture(GL_TEXTURE_CUBE_MAP, 0));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    shader->stop_using();
    return true;
}

namespace {

// The bound framebuffer and viewport, put back when the off-screen passes are done.
struct ShowcaseTargetState
{
    GLint fbo = 0;
    GLint viewport[4] = { 0, 0, 0, 0 };
    ShowcaseTargetState()
    {
        glsafe(::glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo));
        glsafe(::glGetIntegerv(GL_VIEWPORT, viewport));
    }
    ~ShowcaseTargetState()
    {
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, GLuint(fbo)));
        glsafe(::glViewport(viewport[0], viewport[1], viewport[2], viewport[3]));
    }
};

GLuint showcase_render_texture(int w, int h, bool mipmapped)
{
    GLuint tex = 0;
    glsafe(::glGenTextures(1, &tex));
    glsafe(::glBindTexture(GL_TEXTURE_2D, tex));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
    if (mipmapped)
        glsafe(::glGenerateMipmap(GL_TEXTURE_2D));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mipmapped ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    return tex;
}

} // namespace

// Design 2.3: the objects seen from straight above, near-floor parts only, blurred. The floor reads
// it as the soft shade right under the model - which SSAO cannot give (the floor writes no depth),
// and which a transparent export keeps in its alpha.
void ShowcaseRenderer::render_contact_shadow()
{
    m_contact_valid = false;
    if (m_scene == nullptr || m_scene->floor.contact_shadow <= 0.f || !floor_drawn())
        return;
    GLShaderProgram *footprint = wxGetApp().get_shader("showcase_contact");
    GLShaderProgram *blur      = wxGetApp().get_shader("showcase_blur");
    if (footprint == nullptr || blur == nullptr)
        return;
    const BoundingBoxf3 box = objects_box();
    if (!box.defined)
        return;
    const double size   = std::max(box.size().x(), box.size().y());
    const double height = std::clamp(0.1 * std::max(size, box.size().z()), 1.5, 12.);
    const double margin = std::max(4. * height, 0.15 * size);
    m_contact_rect[0] = float(box.min.x() - margin);
    m_contact_rect[1] = float(box.min.y() - margin);
    m_contact_rect[2] = float(box.size().x() + 2. * margin);
    m_contact_rect[3] = float(box.size().y() + 2. * margin);

    const int n = SHOWCASE_CONTACT_SIZE;
    ShowcaseTargetState keep;
    if (m_contact_fbo == 0) {
        glsafe(::glGenFramebuffers(1, &m_contact_fbo));
        m_contact_tex[0] = showcase_render_texture(n, n, false);
        m_contact_tex[1] = showcase_render_texture(n, n, false);
    }
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_contact_fbo));
    glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_contact_tex[0], 0));
    const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glDrawBuffers(1, bufs));
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return;
    glsafe(::glViewport(0, 0, n, n));
    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT));
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendEquation(GL_MAX));
    glsafe(::glBlendFunc(GL_ONE, GL_ONE));

    // Orthographic from above over the rectangle; Z is kept whole (no depth test anyway).
    Matrix4d ortho = Matrix4d::Identity();
    ortho(0, 0) = 2. / m_contact_rect[2];
    ortho(1, 1) = 2. / m_contact_rect[3];
    ortho(2, 2) = -1e-4;
    ortho(0, 3) = -1. - 2. * m_contact_rect[0] / m_contact_rect[2];
    ortho(1, 3) = -1. - 2. * m_contact_rect[1] / m_contact_rect[3];
    footprint->start_using();
    footprint->set_uniform("projection_matrix", ortho);
    footprint->set_uniform("contact_height", float(height));
    footprint->set_uniform("clip_z", m_build_clip_z < 1e9 ? float(m_build_clip_z) : 1e30f);
    for (GLVolume *v : m_canvas.m_volumes.volumes) {
        if (v == nullptr || !v->is_active || (v->is_modifier && !v->is_wipe_tower))
            continue;
        const Transform3d world = v->world_matrix();
        footprint->set_uniform("view_model_matrix", world);
        footprint->set_uniform("volume_world_matrix", world);
        footprint->set_uniform("world_normal_matrix", Matrix3d(Matrix3d::Identity()));
        v->model.render();
    }
    footprint->stop_using();
    glsafe(::glBlendEquation(GL_FUNC_ADD));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glDisable(GL_BLEND));

    // Separable Gaussian, horizontally into the second texture, vertically back: about as wide as
    // the contact height.
    ensure_fullscreen_quad();
    const float spread = std::max(1.f, float(height / 4. / (double(m_contact_rect[2]) / n)));
    blur->start_using();
    blur->set_uniform("source", 0);
    glsafe(::glActiveTexture(GL_TEXTURE0));
    for (int pass = 0; pass < 2; ++pass) {
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_contact_tex[1 - pass], 0));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_contact_tex[pass]));
        blur->set_uniform("direction", pass == 0 ? Vec2f(spread / float(n), 0.f) : Vec2f(0.f, spread / float(n)));
        m_canvas.m_background.render();
    }
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    blur->stop_using();
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_CULL_FACE));
    m_contact_valid = true;
}

// The glossy floor (design 2.3): the scene's objects mirrored in Z = 0 at half the viewport's size,
// mipmapped so a rougher floor can read a blurrier level. Over transparent black, premultiplied.
void ShowcaseRenderer::render_reflection()
{
    m_refl_valid = false;
    if (m_scene == nullptr || m_scene->floor.reflection <= 0.f || !floor_drawn() || wxGetApp().get_shader("showcase_material") == nullptr)
        return;
    if (wxGetApp().plater()->get_camera().get_position().z() <= 0.)
        return;
    ShowcaseTargetState keep;
    const int w = std::max(1, keep.viewport[2] / 2);
    const int h = std::max(1, keep.viewport[3] / 2);
    if (m_refl_fbo == 0 || m_refl_w != w || m_refl_h != h) {
        if (m_refl_tex != 0)
            glsafe(::glDeleteTextures(1, &m_refl_tex));
        if (m_refl_depth != 0)
            glsafe(::glDeleteRenderbuffers(1, &m_refl_depth));
        if (m_refl_fbo == 0)
            glsafe(::glGenFramebuffers(1, &m_refl_fbo));
        m_refl_tex = showcase_render_texture(w, h, true);
        glsafe(::glGenRenderbuffers(1, &m_refl_depth));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, m_refl_depth));
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, 0));
        m_refl_w = w;
        m_refl_h = h;
    }
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_refl_fbo));
    glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_refl_tex, 0));
    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, m_refl_depth));
    const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glDrawBuffers(1, bufs));
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return;
    glsafe(::glViewport(0, 0, w, h));
    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    if (!draw_objects_material(true))
        return;
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_refl_tex));
    glsafe(::glGenerateMipmap(GL_TEXTURE_2D));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    m_refl_valid = true;
}

// ------------------------------------------------------------------------------------------------
// Realism 1d: thickness and coloured shadows
// ------------------------------------------------------------------------------------------------

Showcase::Finish ShowcaseRenderer::filament_finish(int filament, const std::vector<ShowcaseFilament> &filaments) const
{
    if (m_scene == nullptr)
        return Showcase::Finish::Standard;
    if (filament >= 1 && size_t(filament) <= filaments.size())
        return m_scene->materials.finish_for(filament, filaments[size_t(filament - 1)].preset_name, filaments[size_t(filament - 1)].type);
    const Showcase::Finish *f = m_scene->materials.override_for(filament);
    return f != nullptr ? *f : Showcase::Finish::Standard;
}

bool ShowcaseRenderer::render_thickness(const std::vector<std::pair<GLVolume *, int>> &items, const Transform3d &view,
                                        const Transform3d &projection, const Vec3d &eye)
{
    GLShaderProgram *shader = wxGetApp().get_shader("showcase_thickness");
    if (shader == nullptr || items.empty())
        return false;
    ShowcaseTargetState keep;
    m_thick_viewport[0] = float(keep.viewport[0]);
    m_thick_viewport[1] = float(keep.viewport[1]);
    m_thick_viewport[2] = float(std::max(1, keep.viewport[2]));
    m_thick_viewport[3] = float(std::max(1, keep.viewport[3]));
    // Half the frame: the thickness changes slowly across a wall, and it is read with linear filtering.
    const int w = std::max(1, keep.viewport[2] / 2);
    const int h = std::max(1, keep.viewport[3] / 2);
    if (m_thick_fbo == 0 || m_thick_w != w || m_thick_h != h) {
        for (int i = 0; i < 16 && ::glGetError() != GL_NO_ERROR; ++i) {}
        if (m_thick_tex != 0)
            glsafe(::glDeleteTextures(1, &m_thick_tex));
        if (m_thick_depth != 0)
            glsafe(::glDeleteRenderbuffers(1, &m_thick_depth));
        if (m_thick_fbo == 0)
            glsafe(::glGenFramebuffers(1, &m_thick_fbo));
        glsafe(::glGenTextures(1, &m_thick_tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_thick_tex));
        // R32F is colour-renderable in core 3.0 (macOS 4.1 too); sized format only.
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, w, h, 0, GL_RED, GL_FLOAT, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        glsafe(::glGenRenderbuffers(1, &m_thick_depth));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, m_thick_depth));
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, 0));
        m_thick_w = w;
        m_thick_h = h;
    }
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_thick_fbo));
    glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_thick_tex, 0));
    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, m_thick_depth));
    const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glDrawBuffers(1, bufs));
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        BOOST_LOG_TRIVIAL(warning) << "Showcase: no thickness buffer at " << w << "x" << h << "; translucent plastics take a typical wall";
        return false;
    }
    glsafe(::glViewport(0, 0, w, h));
    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    GLboolean blend = ::glIsEnabled(GL_BLEND);
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glCullFace(GL_FRONT));   // the back faces

    shader->start_using();
    shader->set_uniform("projection_matrix", projection);
    shader->set_uniform("camera_position", eye);
    shader->set_uniform("clip_floor", floor_drawn());
    shader->set_uniform("build_clip_z", m_build_clip_z < 1e9 ? float(m_build_clip_z) : 1e30f);
    for (const auto &[v, sub] : items) {
        const Transform3d world = v->world_matrix();
        shader->set_uniform("view_model_matrix", view * world);
        shader->set_uniform("volume_world_matrix", world);
        shader->set_uniform("world_normal_matrix", Matrix3d(world.matrix().block<3, 3>(0, 0).inverse().transpose()));
        // A mirrored instance turns its winding over.
        if (v->is_left_handed())
            glsafe(::glFrontFace(GL_CW));
        if (sub >= 0 && size_t(sub) < v->mmuseg_models.size())
            v->mmuseg_models[size_t(sub)].render();
        else
            v->model.render();
        if (v->is_left_handed())
            glsafe(::glFrontFace(GL_CCW));
    }
    shader->stop_using();
    glsafe(::glCullFace(GL_BACK));
    if (blend)
        glsafe(::glEnable(GL_BLEND));
    return true;
}

void ShowcaseRenderer::render_transmit_map()
{
    m_transmit_valid = false;
    if (m_scene == nullptr || !m_canvas.m_shadow_map_valid || m_canvas.m_shadow_map_texture_id == 0)
        return;
    GLShaderProgram *shader = wxGetApp().get_shader("showcase_transmit");
    if (shader == nullptr)
        return;
    const std::vector<ColorRGBA>        colors    = get_extruders_colors();
    const std::vector<ShowcaseFilament> filaments = showcase_filaments();
    const ModelObjectPtrs              &objects   = wxGetApp().model().objects;
    struct Caster
    {
        GLVolume *volume = nullptr;
        Vec3f     transmit{ 0.f, 0.f, 0.f };
    };
    std::vector<Caster> casters;
    bool                any_light = false;
    for (GLVolume *v : m_canvas.m_volumes.volumes) {
        if (v == nullptr || !v->is_active || (v->is_modifier && !v->is_wipe_tower))
            continue;
        Caster c;
        c.volume = v;
        if (!v->is_wipe_tower) {
            const ModelObject *mo = v->object_idx() >= 0 && size_t(v->object_idx()) < objects.size() ? objects[size_t(v->object_idx())] : nullptr;
            const ModelVolume *mv = mo != nullptr && v->volume_idx() >= 0 && size_t(v->volume_idx()) < mo->volumes.size() ?
                                        mo->volumes[size_t(v->volume_idx())] : nullptr;
            int extruder = mv != nullptr ? mv->extruder_id() : v->extruder_id;
            if (extruder <= 0)
                extruder = 1;
            const Showcase::Translucency tr = Showcase::effective_translucency(filament_finish(extruder, filaments), m_scene->materials.translucency);
            if (tr.transmission > 0.f) {
                const ColorRGBA col = extruder >= 1 && size_t(extruder) <= colors.size() ? colors[size_t(extruder - 1)] : v->color;
                auto lin = [](float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
                const std::array<float, 3> t = Showcase::shadow_transmittance({ lin(col.r()), lin(col.g()), lin(col.b()) }, tr.transmission);
                c.transmit = Vec3f(t[0], t[1], t[2]);
                any_light  = true;
            }
        }
        casters.push_back(c);
    }
    if (!any_light)
        return;

    const int n = 1024;
    ShowcaseTargetState keep;
    if (m_transmit_fbo == 0) {
        glsafe(::glGenFramebuffers(1, &m_transmit_fbo));
        m_transmit_tex = showcase_render_texture(n, n, false);
    }
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_transmit_fbo));
    glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_transmit_tex, 0));
    const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glDrawBuffers(1, bufs));
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return;
    glsafe(::glViewport(0, 0, n, n));
    glsafe(::glClearColor(1.f, 1.f, 1.f, 1.f));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT));
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glEnable(GL_BLEND));
    // The least light any caster lets through along the light's ray: each caster counts once, however
    // many of its faces the ray crosses (an opaque one lets none through).
    glsafe(::glBlendEquation(GL_MIN));
    glsafe(::glBlendFunc(GL_ONE, GL_ONE));
    shader->start_using();
    shader->set_uniform("projection_matrix", m_canvas.m_shadow_light_vp);
    for (const Caster &c : casters) {
        const Transform3d world = c.volume->world_matrix();
        shader->set_uniform("view_model_matrix", world);
        shader->set_uniform("volume_world_matrix", world);
        shader->set_uniform("world_normal_matrix", Matrix3d(Matrix3d::Identity()));
        shader->set_uniform("transmit", c.transmit);
        c.volume->model.render();
    }
    shader->stop_using();
    glsafe(::glBlendEquation(GL_FUNC_ADD));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_CULL_FACE));
    m_transmit_valid = true;
}

// ------------------------------------------------------------------------------------------------
// Realism 1f: the slice's seam and strings
// ------------------------------------------------------------------------------------------------

bool ShowcaseRenderer::ensure_slice_imperfections()
{
    if (m_scene == nullptr || !toolpaths_available())
        return false;
    PartPlate *plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    if (plate != nullptr)
        plate->reload_released_moves(); // Low RAM mode: a plate left earlier released its moves
    const GCodeProcessorResult *result = plate != nullptr ? plate->get_slice_result() : nullptr;
    if (result == nullptr || result->moves.empty())
        return false;
    const Vec3d origin  = plate->get_origin();
    const float strings = m_scene->materials.imperfections.strings;
    std::ostringstream key;
    key << static_cast<const void *>(result) << ':' << result->id << ':' << result->moves.size() << ':' << origin.x() << ',' << origin.y() << ':' << strings;
    if (key.str() == m_slice_imp_key)
        return m_seam_count > 0 || !m_wisps.empty();
    m_slice_imp_key = key.str();

    // The moves as the imperfections see them, in world coordinates (the plate's origin added).
    std::vector<Showcase::PathPoint> points;
    points.reserve(result->moves.size());
    for (const GCodeProcessorResult::MoveVertex &m : result->moves) {
        Showcase::PathPoint p;
        switch (m.type) {
        case EMoveType::Travel: p.kind = Showcase::PathKind::Travel; break;
        case EMoveType::Extrude: p.kind = Showcase::PathKind::Extrude; break;
        case EMoveType::Seam: p.kind = Showcase::PathKind::Seam; break;
        default: p.kind = Showcase::PathKind::Other; break;
        }
        p.x        = m.position.x() + float(origin.x());
        p.y        = m.position.y() + float(origin.y());
        p.z        = m.position.z() + float(origin.z());
        p.extruder = int(m.extruder_id);
        points.push_back(p);
    }
    const std::vector<Showcase::SeamPoint> seams = Showcase::seam_points(points);
    m_wisps = Showcase::string_wisps(points, strings);

    if (m_seam_tex != 0) {
        glsafe(::glDeleteTextures(1, &m_seam_tex));
        m_seam_tex = 0;
    }
    m_seam_count = 0;
    m_seam_width = 0;
    if (!seams.empty()) {
        const int width  = int(std::min<size_t>(seams.size(), 1024));
        const int height = int((seams.size() + size_t(width) - 1) / size_t(width));
        std::vector<float> texels(size_t(width) * size_t(height) * 4, 0.f);
        for (size_t i = 0; i < seams.size(); ++i) {
            texels[i * 4 + 0] = seams[i].x;
            texels[i * 4 + 1] = seams[i].y;
            texels[i * 4 + 2] = seams[i].z;
        }
        glsafe(::glGenTextures(1, &m_seam_tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_seam_tex));
        glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 4));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, width, height, 0, GL_RGBA, GL_FLOAT, texels.data()));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        m_seam_count = int(seams.size());
        m_seam_width = width;
    }
    BOOST_LOG_TRIVIAL(info) << "Showcase: imperfections from the slice: " << m_seam_count << " seam points, " << m_wisps.size() << " strings";
    return m_seam_count > 0 || !m_wisps.empty();
}

void ShowcaseRenderer::draw_strings(GLShaderProgram &shader, const Transform3d &view, const Transform3d &projection, const Vec3d &eye,
                                    const std::vector<ColorRGBA> &colors)
{
    // Ribbons facing the camera, about a pixel wide (thinner in mm when close), drawn faint so a sub-
    // pixel string still reads as a hairline.
    const Matrix4d &P   = projection.matrix();
    GLint           vp[4] = { 0, 0, 1, 1 };
    glsafe(::glGetIntegerv(GL_VIEWPORT, vp));
    const double px_scale = 2. / std::max(1e-6, P(1, 1) * double(std::max(1, vp[3])));   // mm per pixel per mm of distance
    const bool   ortho    = std::abs(P(3, 3) - 1.) < 1e-9;
    const double ortho_mm = ortho ? 2. / std::max(1e-9, P(1, 1) * double(std::max(1, vp[3]))) : 0.;
    std::map<int, GLModel::Geometry> by_extruder;
    const int segments = 12;
    for (const Showcase::StringWisp &w : m_wisps) {
        GLModel::Geometry &g = by_extruder[w.extruder];
        if (g.vertices.empty())
            g.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3 };
        const unsigned int base = unsigned(g.vertices_count());
        for (int s = 0; s <= segments; ++s) {
            const float                t  = float(s) / float(segments);
            const std::array<float, 3> p  = Showcase::wisp_point(w, t);
            const std::array<float, 3> p2 = Showcase::wisp_point(w, std::min(1.f, t + 0.02f));
            const std::array<float, 3> p1 = Showcase::wisp_point(w, std::max(0.f, t - 0.02f));
            const Vec3d pos(p[0], p[1], p[2]);
            const Vec3d dir = Vec3d(p2[0] - p1[0], p2[1] - p1[1], p2[2] - p1[2]).normalized();
            const Vec3d to_eye = (eye - pos).normalized();
            Vec3d side = dir.cross(to_eye);
            if (side.squaredNorm() < 1e-12)
                side = Vec3d::UnitZ();
            side.normalize();
            // Thinner at the ends, where the string leaves the part.
            const double taper = 0.35 + 0.65 * std::sin(PI * double(t));
            const double mm_px = ortho ? ortho_mm : (eye - pos).norm() * px_scale;
            const double half  = 0.5 * std::max(0.04, 0.9 * mm_px) * taper;
            const Vec3f  n     = to_eye.cast<float>();
            g.add_vertex(Vec3f((pos + side * half).cast<float>()), n);
            g.add_vertex(Vec3f((pos - side * half).cast<float>()), n);
        }
        for (int s = 0; s < segments; ++s) {
            const unsigned int i = base + unsigned(2 * s);
            g.add_triangle(i, i + 1, i + 2);
            g.add_triangle(i + 1, i + 3, i + 2);
        }
    }
    m_strings_models.clear();
    // A plain plastic: the standard finish, no translucency or effects, faint.
    const Showcase::MaterialParams mp = Showcase::material_params(Showcase::Finish::Standard);
    shader.set_uniform("mat_roughness", mp.roughness);
    shader.set_uniform("mat_f0", mp.f0);
    shader.set_uniform("mat_metal_tint", 0.f);
    shader.set_uniform("mat_anisotropy", 0.f);
    shader.set_uniform("mat_clearcoat", 0.f);
    shader.set_uniform("mat_alpha", 0.3f);
    shader.set_uniform("mat_line_shade", 0.f);
    shader.set_uniform("mat_fiber_noise", 0.f);
    for (const char *name : { "mat_transmission", "mat_density", "mat_sss", "mat_sheen", "mat_sparkle", "mat_speckle", "imp_wobble", "imp_seam", "imp_colour" })
        shader.set_uniform(name, 0.f);
    shader.set_uniform("mat_speckle_kind", 0);
    shader.set_uniform("layer_mode", 0);
    shader.set_uniform("skin_mode_top", 0);
    shader.set_uniform("skin_mode_bottom", 0);
    shader.set_uniform("glow_slot", std::array<float, 4>{ 0.f, 0.f, 0.f, 0.f });
    shader.set_uniform("force_opaque", false);
    if (shader.get_uniform_location("mc_slot") >= 0)
        shader.set_uniform("mc_slot", -1);
    shader.set_uniform("view_model_matrix", view);
    shader.set_uniform("projection_matrix", projection);
    shader.set_uniform("volume_world_matrix", Transform3d::Identity());
    shader.set_uniform("world_normal_matrix", Matrix3d(Matrix3d::Identity()));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_CULL_FACE));
    for (auto &[extruder, geometry] : by_extruder) {
        if (geometry.is_empty())
            continue;
        auto model = std::make_shared<GLModel>();
        model->init_from(std::move(geometry));
        const ColorRGBA c = extruder >= 0 && size_t(extruder) < colors.size() ? colors[size_t(extruder)] : ColorRGBA(0.8f, 0.8f, 0.8f, 1.f);
        model->set_color(ColorRGBA(c.r(), c.g(), c.b(), 1.f));
        model->render();
        m_strings_models.emplace_back(extruder, std::move(model));
    }
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glDisable(GL_BLEND));
}

void ShowcaseRenderer::draw_scene(const DrawTarget &t)
{
    Camera &camera = wxGetApp().plater()->get_camera();

    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    m_hdr_resolved = false;

    update_visibility();
    // 1h-1: an HDRI environment is loaded (and its sun found) before the render settings and the lights use it.
    ensure_environment();
    // S5: the layer build-up of this frame: the slice's layers, or the model cut by a plane.
    const bool toolpaths = use_toolpaths();
    m_build_clip_z       = 1e30;
    m_build_used.clear();
    if (m_build_fraction >= 0.) {
        if (toolpaths)
            m_build_used = "toolpaths";
        else {
            if (!m_model_tops_valid) {
                m_model_tops       = model_layer_tops();
                m_model_tops_valid = true;
            }
            const BoundingBoxf3 box = objects_box();
            const Showcase::BuildSchedule schedule(m_model_tops, box.defined ? box.max.z() : 0.);
            m_build_clip_z = m_build_fraction >= 1. ? 1e30 : schedule.at(m_build_fraction).z;
            m_build_used   = "clip";
        }
    }
    m_canvas.set_render_settings_override(render_settings(t));
    m_canvas.m_shadow_map_valid = false;

    // 1. The backdrop.
    draw_background(t);

    const Transform3d &view = camera.get_view_matrix();
    const Transform3d &proj = camera.get_projection_matrix();

    // 2. The printer's plate ("Build plate" look), or nothing: the floor follows the shadows.
    const bool show_plate = m_scene == nullptr || !m_scene->floor.hide_plate;
    if (show_plate) {
        m_canvas._render_bed(view, proj, !camera.is_looking_downward(), false);
        m_canvas._render_platelist(view, proj, !camera.is_looking_downward(), true, true, -1, false, true);
    }

    // 3. The shadow map, with the light where the scene puts it (and its shadow on the plate).
    if (m_canvas._is_realistic_shadows_enabled())
        m_canvas._render_shadows(view, proj);

    // 4. The floor, receiving those shadows, with S2's contact shadow and mirror image when on.
    m_contact_valid = m_refl_valid = m_transmit_valid = false;
    if (!show_plate) {
        render_contact_shadow();
        render_reflection();
        // Realism 1d: the light translucent casters let through onto the floor.
        render_transmit_map();
        draw_floor(t);
    }

    // 5. The objects: the filament materials (S2), or S1's phong when that shader is missing; S5: or
    // the plate's toolpaths (the toolpath source, or a build-up of the sliced plate).
    // 1a: the materials go into the HDR layer as linear light when the target has one. The phong
    // fallback stays in the scene buffer: PBR Neutral has no inverse for saturated highlights, so
    // display-referred colours cannot pass the curve unchanged.
    // 1b: the toolpaths are lit by the same material model and go into the HDR layer too. Without
    // the layer they tone-map themselves; without the material program (it did not build, or
    // EDGESLICER_SHOWCASE_CLASSIC_TOOLPATHS) they keep Preview's lighting in the scene buffer.
    m_hdr_drawn = false;
    m_toolpath_lighting.clear();
    bool toolpaths_drawn = false;
    if (toolpaths) {
        const bool material = toolpath_material_program() != 0;
        if (material && t.hdr_fbo != 0) {
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, GLuint(t.hdr_fbo)));
            glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));
            glsafe(::glClear(GL_COLOR_BUFFER_BIT));
            toolpaths_drawn = draw_toolpaths(true, true);
            m_hdr_drawn     = toolpaths_drawn;
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, GLuint(t.scene_fbo)));
            if (toolpaths_drawn)
                m_toolpath_lighting = "material, HDR layer";
        } else {
            toolpaths_drawn = draw_toolpaths(material, false);
            if (toolpaths_drawn)
                m_toolpath_lighting = material ? "material, tone-mapped in the shader" : "Preview lighting";
        }
    }
    if (!toolpaths_drawn) {
        bool drawn = false;
        if (t.hdr_fbo != 0) {
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, GLuint(t.hdr_fbo)));
            glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));
            glsafe(::glClear(GL_COLOR_BUFFER_BIT));
            drawn       = draw_objects_material(false, true);
            m_hdr_drawn = drawn;
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, GLuint(t.scene_fbo)));
        }
        if (!drawn && !draw_objects_material(false))
            draw_objects();
    }

    // 6. Ambient occlusion over the finished colour and depth.
    if (t.run_ssao && m_canvas._is_ssao_enabled()) {
        ensure_fullscreen_quad();
        m_canvas._render_ssao_pass(unsigned(t.width), unsigned(t.height));
    }
}

// ------------------------------------------------------------------------------------------------
// Realism 1a: the HDR layer's post pass
// ------------------------------------------------------------------------------------------------

std::string ShowcaseRenderer::export_path_line(bool hdr_drawn, bool has_hdr_layer, bool multisampled, bool wanted, bool refused)
{
    if (hdr_drawn)
        return multisampled ? "HDR (RGBA16F objects layer, multisampled post pass)" : "HDR (RGBA16F objects layer, post pass)";
    if (has_hdr_layer)
        return "fallback (the HDR layer was made, but the objects were drawn outside it: toolpaths or the phong shader)";
    if (refused)
        return "fallback (the driver refused the RGBA16F layer)";
    if (!wanted) {
        const char *v = std::getenv("EDGESLICER_SHOWCASE_NO_HDR");
        if (v != nullptr && *v != '\0' && *v != '0')
            return "fallback (EDGESLICER_SHOWCASE_NO_HDR is set)";
        return "fallback (the post-pass shaders are not loaded)";
    }
    return "fallback (no HDR layer)";
}

bool ShowcaseRenderer::want_hdr() const
{
    if (m_scene == nullptr)
        return false;
    // A way out for a driver that draws the float buffers wrongly (and for comparing the two paths).
    static const bool disabled = [] {
        const char *v = std::getenv("EDGESLICER_SHOWCASE_NO_HDR");
        return v != nullptr && *v != '\0' && *v != '0';
    }();
    return !disabled && wxGetApp().get_shader("showcase_post") != nullptr && wxGetApp().get_shader("showcase_post_ms") != nullptr &&
           wxGetApp().get_shader("showcase_material") != nullptr;
}

void ShowcaseRenderer::note_hdr_choice(const char *where, bool hdr, const std::string &why)
{
    std::string what = hdr ? "HDR objects layer (RGBA16F) + post pass" : "fallback, no HDR layer (objects tone-map in their shader)";
    if (!hdr && !why.empty())
        what += ": " + why;
    // The environment the frame is lit with belongs to the choice: an HDRI one is a different path.
    what += m_env_is_hdri ? "; lit by an HDRI environment" : "";
    std::string &last = m_hdr_choice_logged[where];
    if (last == what)
        return;
    last = what;
    BOOST_LOG_TRIVIAL(warning) << "Showcase: the " << where << " uses the " << what;
}

void ShowcaseRenderer::draw_post(const ShowcaseFramebuffers &fb)
{
    if (!fb.has_hdr() || m_scene == nullptr)
        return;
    ensure_fullscreen_quad();
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_CULL_FACE));
    if (fb.msaa_hdr != 0) {
        // Multisampled: per sample, from both layers' multisample textures, into the resolved buffer.
        GLShaderProgram *post_ms = wxGetApp().get_shader("showcase_post_ms");
        if (post_ms != nullptr) {
            glsafe(::glDisable(GL_BLEND));
            post_ms->start_using();
            post_ms->set_uniform("samples", fb.samples);
            post_ms->set_uniform("tone_curve", int(m_scene->lighting.tone));
            post_ms->set_uniform("exposure", std::exp2(m_scene->lighting.exposure));
            post_ms->set_uniform("scene_ms", 1);
            post_ms->set_uniform("hdr_ms", 2);
            glsafe(::glActiveTexture(GL_TEXTURE1));
            glsafe(::glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, fb.msaa_color));
            glsafe(::glActiveTexture(GL_TEXTURE2));
            glsafe(::glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, fb.msaa_hdr));
            m_canvas.m_background.render();
            glsafe(::glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0));
            glsafe(::glActiveTexture(GL_TEXTURE1));
            glsafe(::glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0));
            glsafe(::glActiveTexture(GL_TEXTURE0));
            post_ms->stop_using();
        }
        glsafe(::glEnable(GL_CULL_FACE));
        glsafe(::glDepthMask(GL_TRUE));
        glsafe(::glEnable(GL_DEPTH_TEST));
        return;
    }
    GLShaderProgram *post = wxGetApp().get_shader("showcase_post");
    if (post == nullptr) {
        glsafe(::glEnable(GL_CULL_FACE));
        glsafe(::glDepthMask(GL_TRUE));
        glsafe(::glEnable(GL_DEPTH_TEST));
        return;
    }
    // The objects' old blending, now once for the finished layer: rgb premultiplied by coverage over
    // the scene, alpha accumulating as coverage (a transparent export keeps it).
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
    post->start_using();
    post->set_uniform("mode", 0);
    post->set_uniform("tone_curve", int(m_scene->lighting.tone));
    post->set_uniform("exposure", std::exp2(m_scene->lighting.exposure));
    post->set_uniform("source", 0);
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, fb.hdr));
    m_canvas.m_background.render();
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    post->stop_using();
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_DEPTH_TEST));
}

void ShowcaseRenderer::present(unsigned int color_texture)
{
    GLShaderProgram *post = wxGetApp().get_shader("showcase_post");
    if (post == nullptr || color_texture == 0)
        return;
    ensure_fullscreen_quad();
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_BLEND));
    post->start_using();
    post->set_uniform("mode", 1);
    post->set_uniform("source", 0);
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, GLuint(color_texture)));
    m_canvas.m_background.render();
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    post->stop_using();
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_DEPTH_TEST));
}

// ------------------------------------------------------------------------------------------------
// Realism 1h-2: the ground-projected environment and depth of field
// ------------------------------------------------------------------------------------------------

bool ShowcaseRenderer::scene_ground_dome(Showcase::GroundDome &out) const
{
    if (m_scene == nullptr || !Showcase::ground_projection_active(*m_scene))
        return false;
    // The HDRI's own camera height and room size give the dome's shape; a baked environment has none.
    double hdri_h = 1600., hdri_r = 16000.;
    if (const Showcase::HdriInfo *h = showcase_hdris().find(m_scene->lighting.environment)) {
        hdri_h = h->ground_height_mm;
        hdri_r = h->ground_radius_mm;
    }
    BoundingBoxf3 box = objects_box();
    if (!box.defined)
        box = BoundingBoxf3(Vec3d(-50., -50., 0.), Vec3d(50., 50., 50.));
    out = Showcase::ground_dome(m_scene->background, hdri_h, hdri_r, { box.min.x(), box.min.y(), box.min.z() },
                                { box.max.x(), box.max.y(), box.max.z() });
    return out.height > 0. && out.radius > out.height;
}

void ShowcaseRenderer::release_dof()
{
    for (unsigned int *fbo : { &m_dof_copy_fbo, &m_dof_coc_fbo })
        if (*fbo != 0) {
            glsafe(::glDeleteFramebuffers(1, fbo));
            *fbo = 0;
        }
    for (unsigned int *tex : { &m_dof_color, &m_dof_depth, &m_dof_coc })
        if (*tex != 0) {
            glsafe(::glDeleteTextures(1, tex));
            *tex = 0;
        }
    m_dof_w = m_dof_h = 0;
}

bool ShowcaseRenderer::ensure_dof_buffers(int w, int h)
{
    if (m_dof_copy_fbo != 0 && m_dof_w == w && m_dof_h == h)
        return true;
    // The caller's framebuffer stays bound (making the buffers binds them).
    ShowcaseTargetState keep;
    release_dof();
    for (int i = 0; i < 16 && ::glGetError() != GL_NO_ERROR; ++i) {}
    auto texture = [](GLint internal, GLenum format, GLenum type, int tw, int th) {
        GLuint tex = 0;
        glsafe(::glGenTextures(1, &tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, tex));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, internal, tw, th, 0, format, type, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        return tex;
    };
    // Sized formats only (macOS core). The depth copy has the scene's format, so a blit can fill it.
    m_dof_color = texture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, w, h);
    m_dof_depth = texture(GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, w, h);
    m_dof_coc   = texture(GL_RG16F, GL_RG, GL_HALF_FLOAT, w, h);
    const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glGenFramebuffers(1, &m_dof_copy_fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_dof_copy_fbo));
    glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_dof_color, 0));
    glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, m_dof_depth, 0));
    glsafe(::glDrawBuffers(1, bufs));
    bool ok = ::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glsafe(::glGenFramebuffers(1, &m_dof_coc_fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_dof_coc_fbo));
    glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_dof_coc, 0));
    glsafe(::glDrawBuffers(1, bufs));
    ok = ok && ::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && ::glGetError() != GL_OUT_OF_MEMORY;
    if (!ok) {
        release_dof();
        if (!m_dof_failed_logged)
            BOOST_LOG_TRIVIAL(warning) << "Showcase: no buffers for the depth of field at " << w << "x" << h << "; the frame stays sharp";
        m_dof_failed_logged = true;
        return false;
    }
    m_dof_w = w;
    m_dof_h = h;
    return true;
}

bool ShowcaseRenderer::apply_dof(const ShowcaseFramebuffers &fb, const DrawTarget &t)
{
    m_dof_used.clear();
    if (m_scene == nullptr || !m_scene->dof.enabled || fb.fbo == 0)
        return false;
    GLShaderProgram *dof    = wxGetApp().get_shader("showcase_dof");
    const Camera    &camera = wxGetApp().plater()->get_camera();
    if (dof == nullptr) {
        m_dof_used = "off (the depth of field shader is not loaded)";
        return false;
    }
    if (camera.get_type() != Camera::EType::Perspective) {
        m_dof_used = "off (orthographic camera)";
        return false;
    }
    const int       w       = fb.width, h = fb.height;
    const double    frame_h = std::max(1., double(t.frame[3] - t.frame[1]) * double(h));
    const double    frame_w = std::max(1., double(t.frame[2] - t.frame[0]) * double(w));
    const Matrix4d &P       = camera.get_projection_matrix().matrix();
    // The frame's own lens: the projection spans the target, the frame a part of it.
    const double p11_frame = P(1, 1) * double(h) / frame_h;
    const Vec3d  eye       = camera.get_position();
    const Vec3d  fwd       = camera.get_dir_forward();
    double       focus     = double(m_scene->dof.focus_mm);
    if (m_scene->dof.focus_on_model) {
        const BoundingBoxf3 box = objects_box();
        if (box.defined)
            focus = (box.center() - eye).dot(fwd);
    }
    focus = std::max(focus, std::max(camera.get_near_z(), 1.));
    Showcase::DofSetup setup = Showcase::dof_setup(m_scene->dof, p11_frame, frame_w / frame_h, frame_h, focus);
    // 1h-2 (deferred part): the live view keeps to the draft quality on a weak GPU; exports never do.
    const bool draft_cap = t.live && weak_gpu();
    if (draft_cap)
        setup.taps = Showcase::live_dof_taps(setup.taps, true);
    if (!setup.active) {
        m_dof_used = "off (the circle of confusion is under a pixel)";
        return false;
    }
    // Before the buffers are made: the frame's framebuffer and viewport come back afterwards.
    ShowcaseTargetState keep;
    if (!ensure_dof_buffers(w, h)) {
        m_dof_used = "off (no buffers)";
        return false;
    }
    // The finished colour and the depth, copied so the pass can read them while it writes the frame.
    glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, fb.fbo));
    glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_dof_copy_fbo));
    glsafe(::glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, GL_NEAREST));

    ensure_fullscreen_quad();
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glViewport(0, 0, w, h));

    // Where nothing was drawn: the floor plane, the ground-projected dome, or far away.
    int bg_mode = 0;
    if (m_bg_ground)
        bg_mode = 2;
    else if (m_scene->background.type == Showcase::BackgroundType::Backplate)
        bg_mode = 3;   // the photo has its own focus
    else if (floor_drawn() && Showcase::effective_floor_type(*m_scene) != Showcase::FloorType::None)
        bg_mode = 1;
    const Matrix4d inv_vp = (P * camera.get_view_matrix().matrix()).inverse();

    dof->start_using();
    dof->set_uniform("viewport_size", Vec2f(float(w), float(h)));
    dof->set_uniform("near_z", float(camera.get_near_z()));
    dof->set_uniform("far_z", float(camera.get_far_z()));
    dof->set_uniform("ortho", false);
    dof->set_uniform("inv_view_projection", inv_vp);
    dof->set_uniform("camera_position", eye);
    dof->set_uniform("view_forward", fwd);
    dof->set_uniform("bg_mode", bg_mode);
    dof->set_uniform("ground_center", Vec3d(m_bg_dome.center[0], m_bg_dome.center[1], m_bg_dome.center[2]));
    dof->set_uniform("ground_radius", float(m_bg_dome.radius));
    dof->set_uniform("ground_floor_radius", float(m_bg_dome.floor_radius()));
    dof->set_uniform("focus", float(setup.focus));
    dof->set_uniform("k_px", float(setup.k_px));
    dof->set_uniform("max_px", float(setup.max_px));
    dof->set_uniform("taps", setup.taps);
    dof->set_uniform("depth_tex", 0);
    dof->set_uniform("color_tex", 1);
    dof->set_uniform("coc_tex", 2);
    // 1h-2 (deferred part): the foreground's spill and the highlights from the HDR layer.
    const GLuint hdr_tex   = m_scene->dof.highlights > 0.f ? resolved_hdr(fb) : 0;
    const float  highlight = hdr_tex != 0 ? m_scene->dof.highlights : 0.f;
    dof->set_uniform("near_bleed", m_scene->dof.near_bleed);
    dof->set_uniform("highlights", highlight);
    dof->set_uniform("exposure", std::exp2(m_scene->lighting.exposure));
    dof->set_uniform("hdr_tex", 3);
    // Unit 3 always holds a complete texture: without highlights the shader never reads it, but macOS
    // validates every sampler a program declares and logs an "unloadable" unit 3 otherwise. The
    // frame's colour copy is never drawn into by either pass, so it is safe there; the output is the
    // same.
    glsafe(::glActiveTexture(GL_TEXTURE3));
    glsafe(::glBindTexture(GL_TEXTURE_2D, hdr_tex != 0 ? hdr_tex : m_dof_color));
    glsafe(::glActiveTexture(GL_TEXTURE0));

    // 1. The circles of confusion.
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_dof_coc_fbo));
    dof->set_uniform("mode", 0);
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_dof_depth));
    m_canvas.m_background.render();
    // 2. The gather, back into the frame.
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fb.fbo));
    dof->set_uniform("mode", 1);
    glsafe(::glActiveTexture(GL_TEXTURE1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_dof_color));
    glsafe(::glActiveTexture(GL_TEXTURE2));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_dof_coc));
    m_canvas.m_background.render();
    for (int unit : { 3, 2, 1, 0 }) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + unit));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    }
    dof->stop_using();
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_DEPTH_TEST));

    std::ostringstream used;
    used << "f/" << m_scene->dof.f_number << " at " << int(std::lround(setup.focus)) << " mm, lens " << int(std::lround(setup.focal_mm))
         << " mm, far blur " << int(std::lround(std::min(setup.k_px, setup.max_px))) << " px, " << setup.taps << " taps"
         << (bg_mode == 3 ? ", photo kept sharp" : bg_mode == 2 ? ", ground dome" : bg_mode == 1 ? ", floor plane" : "")
         << (m_scene->dof.near_bleed ? ", foreground spill" : "") << (highlight > 0.f ? ", bokeh highlights" : "")
         << (draft_cap ? ", draft (weak GPU)" : "");
    m_dof_used = used.str();
    return true;
}

bool ShowcaseRenderer::weak_gpu()
{
    if (m_weak_gpu < 0) {
        const char *env = std::getenv("EDGESLICER_SHOWCASE_DRAFT_DOF");
        const GLubyte *r = ::glGetString(GL_RENDERER);
        const bool weak = (env != nullptr && *env != '\0' && *env != '0') ||
                          (r != nullptr && Showcase::weak_gpu_renderer(reinterpret_cast<const char *>(r)));
        m_weak_gpu = weak ? 1 : 0;
        if (weak)
            BOOST_LOG_TRIVIAL(info) << "Showcase: the live view's depth of field keeps to the draft quality on this GPU";
    }
    return m_weak_gpu == 1;
}

unsigned int ShowcaseRenderer::resolved_hdr(const ShowcaseFramebuffers &fb)
{
    if (!fb.has_hdr() || !m_hdr_drawn || fb.hdr == 0)
        return 0;
    if (fb.msaa_hdr_fbo != 0 && !m_hdr_resolved) {
        // The multisampled layer averaged into the single-sampled one (colour only).
        GLint read = 0, draw = 0;
        glsafe(::glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read));
        glsafe(::glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw));
        glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, fb.msaa_hdr_fbo));
        glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb.hdr_fbo));
        glsafe(::glBlitFramebuffer(0, 0, fb.width, fb.height, 0, 0, fb.width, fb.height, GL_COLOR_BUFFER_BIT, GL_NEAREST));
        glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(read)));
        glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(draw)));
    }
    m_hdr_resolved = true;
    return fb.hdr;
}

void ShowcaseRenderer::release_lens()
{
    for (unsigned int *fbo : { &m_lens_fbo, &m_bloom_fbo })
        if (*fbo != 0) {
            glsafe(::glDeleteFramebuffers(1, fbo));
            *fbo = 0;
        }
    for (unsigned int *tex : { &m_lens_copy, &m_bloom_tex[0], &m_bloom_tex[1] })
        if (*tex != 0) {
            glsafe(::glDeleteTextures(1, tex));
            *tex = 0;
        }
    m_lens_w = m_lens_h = m_bloom_w = m_bloom_h = 0;
}

bool ShowcaseRenderer::apply_lens(const ShowcaseFramebuffers &fb, const DrawTarget &t)
{
    m_lens_used.clear();
    if (m_scene == nullptr || !m_scene->lens.any() || fb.fbo == 0)
        return false;
    GLShaderProgram *lens = wxGetApp().get_shader("showcase_lens");
    GLShaderProgram *blur = wxGetApp().get_shader("showcase_blur");
    if (lens == nullptr) {
        m_lens_used = "off (the camera effects shader is not loaded)";
        return false;
    }
    const Showcase::LensEffects &le = m_scene->lens;
    const int w = fb.width, h = fb.height;
    ShowcaseTargetState keep;
    auto texture = [](GLint internal, GLenum format, GLenum type, int tw, int th) {
        GLuint tex = 0;
        glsafe(::glGenTextures(1, &tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, tex));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, internal, tw, th, 0, format, type, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        return tex;
    };
    const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
    if (m_lens_fbo == 0 || m_lens_w != w || m_lens_h != h) {
        if (m_lens_copy != 0)
            glsafe(::glDeleteTextures(1, &m_lens_copy));
        if (m_lens_fbo == 0)
            glsafe(::glGenFramebuffers(1, &m_lens_fbo));
        m_lens_copy = texture(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, w, h);
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_lens_fbo));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_lens_copy, 0));
        glsafe(::glDrawBuffers(1, bufs));
        if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            release_lens();
            m_lens_used = "off (no buffers)";
            return false;
        }
        m_lens_w = w;
        m_lens_h = h;
    }
    // The finished frame, copied so the pass can read it while it writes the frame.
    glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, fb.fbo));
    glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_lens_fbo));
    glsafe(::glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST));

    ensure_fullscreen_quad();
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDisable(GL_CULL_FACE));

    // The bloom: the HDR layer's brightest light at a quarter size, blurred wide (two rounds).
    bool bloom = false;
    if (le.bloom > 0.f && blur != nullptr) {
        const GLuint hdr = resolved_hdr(fb);
        if (hdr != 0) {
            const int bw = std::max(1, w / 4), bh = std::max(1, h / 4);
            if (m_bloom_fbo == 0 || m_bloom_w != bw || m_bloom_h != bh) {
                for (unsigned int &tex : m_bloom_tex)
                    if (tex != 0) {
                        glsafe(::glDeleteTextures(1, &tex));
                        tex = 0;
                    }
                if (m_bloom_fbo == 0)
                    glsafe(::glGenFramebuffers(1, &m_bloom_fbo));
                for (unsigned int &tex : m_bloom_tex)
                    tex = texture(GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, bw, bh);
                m_bloom_w = bw;
                m_bloom_h = bh;
            }
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_bloom_fbo));
            glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_bloom_tex[0], 0));
            glsafe(::glDrawBuffers(1, bufs));
            if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                glsafe(::glViewport(0, 0, bw, bh));
                lens->start_using();
                lens->set_uniform("mode", 1);
                lens->set_uniform("hdr_tex", 2);
                lens->set_uniform("viewport_size", Vec2f(float(bw), float(bh)));
                lens->set_uniform("exposure", std::exp2(m_scene->lighting.exposure));
                glsafe(::glActiveTexture(GL_TEXTURE2));
                glsafe(::glBindTexture(GL_TEXTURE_2D, hdr));
                m_canvas.m_background.render();
                glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
                glsafe(::glActiveTexture(GL_TEXTURE0));
                lens->stop_using();
                blur->start_using();
                blur->set_uniform("source", 0);
                // Wider with the output: the glow covers the same share of the frame at any size.
                const float base = std::max(1.f, float(bh) / 135.f);
                for (float spread : { 1.f * base, 3.f * base }) {
                    for (int pass = 0; pass < 2; ++pass) {
                        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_bloom_tex[1 - pass], 0));
                        glsafe(::glBindTexture(GL_TEXTURE_2D, m_bloom_tex[pass]));
                        blur->set_uniform("direction", pass == 0 ? Vec2f(spread / float(bw), 0.f) : Vec2f(0.f, spread / float(bh)));
                        m_canvas.m_background.render();
                    }
                }
                glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
                blur->stop_using();
                bloom = true;
            }
        }
    }

    // The frame through the lens.
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fb.fbo));
    glsafe(::glViewport(0, 0, w, h));
    const float fx = t.frame[0] * float(w), fy = t.frame[1] * float(h);
    const float fw = std::max(1.f, (t.frame[2] - t.frame[0]) * float(w)), fh = std::max(1.f, (t.frame[3] - t.frame[1]) * float(h));
    lens->start_using();
    lens->set_uniform("mode", 0);
    lens->set_uniform("color_tex", 0);
    lens->set_uniform("bloom_tex", 1);
    lens->set_uniform("viewport_size", Vec2f(float(w), float(h)));
    lens->set_uniform("frame_px", std::array<float, 4>{ fx, fy, fw, fh });
    lens->set_uniform("out_scale", float(std::max(1, t.out_scale)));
    lens->set_uniform("grain", le.grain);
    lens->set_uniform("vignette", le.vignette);
    lens->set_uniform("bloom", bloom ? le.bloom : 0.f);
    lens->set_uniform("chromatic", le.chromatic);
    lens->set_uniform("distortion", le.distortion);
    lens->set_uniform("seed", m_frame_seed);
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_lens_copy));
    if (bloom) {
        glsafe(::glActiveTexture(GL_TEXTURE1));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_bloom_tex[0]));
    }
    m_canvas.m_background.render();
    for (int unit : { 1, 0 }) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + unit));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    }
    lens->stop_using();
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_DEPTH_TEST));

    std::ostringstream used;
    used << "grain " << le.grain << ", vignette " << le.vignette << ", bloom " << (bloom ? le.bloom : 0.f)
         << (le.bloom > 0.f && !bloom ? " (no HDR layer)" : "") << ", fringes " << le.chromatic << ", distortion " << le.distortion
         << ", seed " << m_frame_seed;
    m_lens_used = used.str();
    return true;
}

void ShowcaseRenderer::ensure_watermark_texture(int frame_w, int frame_h)
{
    if (!m_watermark_provider || frame_w <= 0 || frame_h <= 0)
        return;
    if (m_wm_texture_version == m_watermark_version && m_wm_frame_w == frame_w && m_wm_frame_h == frame_h)
        return;
    m_wm_texture_version = m_watermark_version;
    m_wm_frame_w         = frame_w;
    m_wm_frame_h         = frame_h;
    ShowcaseImage mark;
    m_wm_rect = Showcase::RectI();
    if (!m_watermark_provider(frame_w, frame_h, mark, m_wm_rect) || mark.empty()) {
        m_wm_rect = Showcase::RectI();
        return;
    }
    if (m_wm_texture == 0)
        glsafe(::glGenTextures(1, &m_wm_texture));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_wm_texture));
    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, mark.width, mark.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, mark.rgba.data()));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
}

// S3: the callouts' picture for this frame size and camera, uploaded when anything in it changed.
void ShowcaseRenderer::ensure_callout_texture(int frame_w, int frame_h)
{
    if (!m_callout_provider || frame_w <= 0 || frame_h <= 0) {
        m_callout_shown = false;
        return;
    }
    // The camera moves the anchors: it is part of what the picture shows.
    const Camera &camera = wxGetApp().plater()->get_camera();
    uint64_t      key    = 1469598103934665603ull;
    auto mix = [&key](uint64_t v) { key = (key ^ v) * 1099511628211ull; };
    mix(m_callout_version ? m_callout_version() : 0);
    mix(uint64_t(frame_w));
    mix(uint64_t(frame_h));
    for (const Matrix4d *m : { &camera.get_view_matrix().matrix(), &camera.get_projection_matrix().matrix() })
        for (int i = 0; i < 16; ++i) {
            const double d = m->data()[i];
            uint64_t     bits;
            std::memcpy(&bits, &d, sizeof(bits));
            mix(bits);
        }
    if (key == m_callout_key)
        return;
    m_callout_key = key;
    ShowcaseImage image;
    m_callout_shown = m_callout_provider(frame_w, frame_h, image) && !image.empty();
    if (!m_callout_shown)
        return;
    if (m_callout_texture == 0)
        glsafe(::glGenTextures(1, &m_callout_texture));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_callout_texture));
    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width, image.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, image.rgba.data()));
    // The picture is the frame's size, so it is drawn one to one.
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
}

// The safe frame: everything outside the export's aspect is dimmed, with the export size in the
// corner, and the watermark preview inside it. ImGui coordinates are the canvas' pixels.
void ShowcaseRenderer::draw_overlay(int vp_w, int vp_h)
{
    const Showcase::RectI f = m_live_frame;
    if (f.empty())
        return;
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    if (dl == nullptr)
        return;
    const ImU32 dim  = IM_COL32(0, 0, 0, 110);
    const float x0 = float(f.x), y0 = float(f.y), x1 = float(f.x + f.w), y1 = float(f.y + f.h);
    if (y0 > 0.f)
        dl->AddRectFilled(ImVec2(0.f, 0.f), ImVec2(float(vp_w), y0), dim);
    if (y1 < float(vp_h))
        dl->AddRectFilled(ImVec2(0.f, y1), ImVec2(float(vp_w), float(vp_h)), dim);
    if (x0 > 0.f)
        dl->AddRectFilled(ImVec2(0.f, y0), ImVec2(x0, y1), dim);
    if (x1 < float(vp_w))
        dl->AddRectFilled(ImVec2(x1, y0), ImVec2(float(vp_w), y1), dim);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(255, 255, 255, 140), 0.f, 0, 1.f);

    if (m_scene != nullptr) {
        // S3: the callouts, under the watermark as in an export.
        ensure_callout_texture(f.w, f.h);
        if (m_callout_texture != 0 && m_callout_shown)
            dl->AddImage((ImTextureID) (intptr_t) m_callout_texture, ImVec2(x0, y0), ImVec2(x1, y1), ImVec2(0.f, 0.f), ImVec2(1.f, 1.f),
                         IM_COL32(255, 255, 255, 255));
        ensure_watermark_texture(f.w, f.h);
        if (m_wm_texture != 0 && !m_wm_rect.empty() && m_scene->export_settings.watermark.enabled) {
            const float op = std::clamp(m_scene->export_settings.watermark.opacity, 0.f, 1.f);
            dl->AddImage((ImTextureID) (intptr_t) m_wm_texture, ImVec2(x0 + float(m_wm_rect.x), y0 + float(m_wm_rect.y)),
                         ImVec2(x0 + float(m_wm_rect.x + m_wm_rect.w), y0 + float(m_wm_rect.y + m_wm_rect.h)), ImVec2(0.f, 0.f),
                         ImVec2(1.f, 1.f), IM_COL32(255, 255, 255, int(std::lround(op * 255.f))));
        }
        // 1h-2: a photo backplate's horizon (where the user put it) and the camera's own, to line them up.
        // The live view only: never in an export.
        if (m_scene->background.type == Showcase::BackgroundType::Backplate) {
            // The horizon is kept in the photo's coordinates: through the zoom and the pan to the frame.
            const double ia = background_aspect();
            const Showcase::PlateMapping pm = Showcase::plate_mapping(ia > 0. ? ia : double(f.w) / double(std::max(1, f.h)),
                                                                      double(f.w) / double(std::max(1, f.h)), double(m_scene->background.plate_zoom),
                                                                      double(m_scene->background.plate_offset_x), double(m_scene->background.plate_offset_y));
            const float hy = y0 + float(1. - pm.frame_y(double(m_scene->background.plate_horizon))) * (y1 - y0);
            dl->AddLine(ImVec2(x0, hy), ImVec2(x1, hy), IM_COL32(255, 196, 0, 210), 1.5f);
            dl->AddText(ImVec2(x0 + 6.f, hy - ImGui::GetTextLineHeight() - 2.f), IM_COL32(255, 196, 0, 230), _u8L("Photo horizon").c_str());
            const Camera &camera = wxGetApp().plater()->get_camera();
            if (camera.get_type() == Camera::EType::Perspective && f.h > 0) {
                const double p11   = camera.get_projection_matrix().matrix()(1, 1) * double(vp_h) / double(f.h);
                const double fov_y = 2. * std::atan(1. / std::max(p11, 1e-6));
                const double pitch = std::asin(std::clamp(-camera.get_dir_forward().z(), -1., 1.));
                const double h     = Showcase::horizon_for_pitch(pitch, fov_y);
                if (h > -0.05 && h < 1.05) {
                    const float cy = y0 + float(1. - h) * (y1 - y0);
                    for (float x = x0; x < x1; x += 14.f)
                        dl->AddLine(ImVec2(x, cy), ImVec2(std::min(x + 8.f, x1), cy), IM_COL32(90, 200, 255, 210), 1.5f);
                    dl->AddText(ImVec2(x1 - ImGui::CalcTextSize(_u8L("Camera horizon").c_str()).x - 6.f, cy + 2.f), IM_COL32(90, 200, 255, 230),
                                _u8L("Camera horizon").c_str());
                }
            }
        }
        const std::string label = (boost::format("%1% x %2%") % m_scene->export_settings.width % m_scene->export_settings.height).str();
        const ImVec2      size  = ImGui::CalcTextSize(label.c_str());
        const ImVec2      pos(x1 - size.x - 8.f, y1 + 4.f <= float(vp_h) - size.y ? y1 + 4.f : y1 - size.y - 6.f);
        dl->AddText(ImVec2(pos.x + 1.f, pos.y + 1.f), IM_COL32(0, 0, 0, 160), label.c_str());
        dl->AddText(pos, IM_COL32(255, 255, 255, 220), label.c_str());
    }
}

// ------------------------------------------------------------------------------------------------
// The live frame
// ------------------------------------------------------------------------------------------------

void ShowcaseRenderer::render_frame()
{
    const Size         cnv  = m_canvas.get_canvas_size();
    const unsigned int vp_w = std::max(10u, (unsigned int) cnv.get_width());
    const unsigned int vp_h = std::max(10u, (unsigned int) cnv.get_height());
    m_canvas._resize(vp_w, vp_h);

    Camera &camera = wxGetApp().plater()->get_camera();
    camera.set_viewport(0, 0, vp_w, vp_h);
    camera.apply_viewport();

    const int ex_w = m_scene ? m_scene->export_settings.width : 16;
    const int ex_h = m_scene ? m_scene->export_settings.height : 9;
    m_live_vp_w    = int(vp_w);
    m_live_vp_h    = int(vp_h);
    m_live_frame   = Showcase::fit_frame(int(vp_w), int(vp_h), ex_w, ex_h, int(std::lround(0.04 * double(std::min(vp_w, vp_h)))));

    update_visibility();
    camera.apply_projection(scene_box());
    camera.UpdateFrustum();
    // S3: the callouts' GL work (ID passes) for this camera, before the frame itself.
    if (m_before_frame)
        m_before_frame();
    // Its ImGui items are this canvas's, never the Prepare or Preview canvas's (widget_list).
    wxGetApp().imgui()->set_frame_owner(&m_canvas);
    wxGetApp().imgui()->new_frame();

    DrawTarget t;
    t.width  = int(vp_w);
    t.height = int(vp_h);
    t.live   = true;
    if (!m_live_frame.empty()) {
        t.frame[0] = float(m_live_frame.x) / float(vp_w);
        t.frame[2] = float(m_live_frame.x + m_live_frame.w) / float(vp_w);
        t.frame[1] = 1.f - float(m_live_frame.y + m_live_frame.h) / float(vp_h);
        t.frame[3] = 1.f - float(m_live_frame.y) / float(vp_h);
    }
    // 1a: off-screen at the window's size and sample count, so the objects get the HDR layer and
    // the post pass, then onto the window. Without float buffers, straight onto the window as before.
    bool  offscreen  = false;
    GLint window_fbo = 0;
    glsafe(::glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &window_fbo));
    if (want_hdr()) {
        GLint window_samples = 0;
        glsafe(::glGetIntegerv(GL_SAMPLES, &window_samples));
        const int samples = window_samples > 1 ? int(window_samples) : 0;
        if (!m_live_fb)
            m_live_fb = std::make_unique<ShowcaseFramebuffers>();
        ShowcaseFramebuffers &fb = *m_live_fb;
        bool ready = fb.has_hdr() && fb.width == int(vp_w) && fb.height == int(vp_h) && fb.samples == samples;
        if (!ready && !(m_live_fb_failed_w == int(vp_w) && m_live_fb_failed_h == int(vp_h))) {
            ready = fb.create(int(vp_w), int(vp_h), samples, true);
            if (!ready) {
                m_live_fb_failed_w = int(vp_w);
                m_live_fb_failed_h = int(vp_h);
                BOOST_LOG_TRIVIAL(warning) << "Showcase: no HDR buffers for the live view at " << vp_w << "x" << vp_h << " ("
                                           << samples << " samples); drawing without the post pass";
                note_hdr_choice("live view", false, "float buffers refused at " + std::to_string(vp_w) + "x" + std::to_string(vp_h));
            } else
                m_live_fb_failed_w = m_live_fb_failed_h = 0;
        }
        if (ready) {
            offscreen   = true;
            t.scene_fbo = fb.draw_fbo();
            t.hdr_fbo   = fb.draw_hdr_fbo();
            t.run_ssao  = false;
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fb.draw_fbo()));
            glsafe(::glViewport(0, 0, GLsizei(vp_w), GLsizei(vp_h)));
            draw_scene(t);
            fb.resolve();
            glsafe(::glViewport(0, 0, GLsizei(vp_w), GLsizei(vp_h)));
            if (m_hdr_drawn)
                draw_post(fb);
            // Ambient occlusion over the finished colour and depth, as before.
            if (m_canvas._is_ssao_enabled()) {
                ensure_fullscreen_quad();
                m_canvas._render_ssao_pass(vp_w, vp_h);
            }
            // 1h-2: depth of field over the finished frame.
            apply_dof(fb, t);
            // Realism 1g: the camera effects last.
            apply_lens(fb, t);
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, GLuint(window_fbo)));
            glsafe(::glViewport(0, 0, GLsizei(vp_w), GLsizei(vp_h)));
            glsafe(::glClear(GL_DEPTH_BUFFER_BIT));
            present(fb.color);
            note_hdr_choice("live view", m_hdr_drawn, m_hdr_drawn ? std::string() : "nothing was drawn into the HDR layer");
        } else if (fb.width != 0)
            fb.release();
    } else {
        note_hdr_choice("live view", false,
                        std::getenv("EDGESLICER_SHOWCASE_NO_HDR") != nullptr ? "EDGESLICER_SHOWCASE_NO_HDR is set or the post shaders are missing" : "the post shaders are missing");
    }
    if (!offscreen) {
        // The window's own framebuffer, as before (no HDR layer).
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, GLuint(window_fbo)));
        glsafe(::glViewport(0, 0, GLsizei(vp_w), GLsizei(vp_h)));
        t.scene_fbo = unsigned(window_fbo);
        draw_scene(t);
    }
    draw_overlay(int(vp_w), int(vp_h));

    wxGetApp().imgui()->render();
    m_canvas.report_frame_gl_errors("frame");
    if (m_canvas._set_current()) {
        m_canvas.m_canvas->SwapBuffers();
        m_canvas.m_render_stats.increment_fps_counter();
    }
}

// ------------------------------------------------------------------------------------------------
// Placing the camera
// ------------------------------------------------------------------------------------------------

void ShowcaseRenderer::frame_model()
{
    update_visibility();
    BoundingBoxf3 box = objects_box();
    if (!box.defined)
        box = wxGetApp().plater()->get_partplate_list().get_curr_plate()->get_bounding_box();
    if (!box.defined)
        return;
    Camera &camera = wxGetApp().plater()->get_camera();
    // Fit into the safe frame rather than the whole canvas: zoom_to_box() measures the viewport.
    const std::array<int, 4> viewport = camera.get_viewport();
    if (!m_live_frame.empty())
        camera.set_viewport(0, 0, unsigned(m_live_frame.w), unsigned(m_live_frame.h));
    camera.zoom_to_box(box, 1.15);
    camera.set_viewport(viewport[0], viewport[1], unsigned(std::max(1, viewport[2])), unsigned(std::max(1, viewport[3])));
    m_canvas.set_as_dirty();
}

void ShowcaseRenderer::place_default_camera()
{
    update_visibility();
    BoundingBoxf3 box = objects_box();
    if (!box.defined)
        box = wxGetApp().plater()->get_partplate_list().get_curr_plate()->get_bounding_box();
    if (!box.defined)
        return;
    Camera     &camera = wxGetApp().plater()->get_camera();
    const Vec3d target = box.center();
    // A three-quarter view from the front right, a little above: the usual product angle.
    const Vec3d dir      = Vec3d(0.55, -0.75, 0.45).normalized();
    const double distance = std::max(Camera::DefaultDistance, 4.0 * box.radius());
    camera.look_at(target + dir * distance, target, Vec3d::UnitZ());
    frame_model();
}

// ------------------------------------------------------------------------------------------------
// Export
// ------------------------------------------------------------------------------------------------

void ShowcaseRenderer::begin_batch()
{
    m_batch      = true;
    m_batch_path_logged = false;
    m_batch_w    = 0;
    m_batch_h    = 0;
    m_batch_msaa = -1;
}

void ShowcaseRenderer::end_batch()
{
    m_batch = false;
    if (m_batch_fb && m_canvas._set_current())
        m_batch_fb->release();
    m_batch_fb.reset();
    m_batch_w = m_batch_h = 0;
    m_batch_msaa = -1;
    if (m_canvas._set_current())
        release_offscreen();
    m_canvas.set_as_dirty();
}

void ShowcaseRenderer::prepare_live_camera()
{
    Camera &camera = wxGetApp().plater()->get_camera();
    update_visibility();
    if (m_live_vp_w > 0 && m_live_vp_h > 0)
        camera.set_viewport(0, 0, unsigned(m_live_vp_w), unsigned(m_live_vp_h));
    camera.apply_projection(scene_box());
    camera.UpdateFrustum();
}

bool ShowcaseRenderer::render_export(ShowcaseImage &out, std::string &report)
{
    std::ostringstream log;
    out = ShowcaseImage();
    if (m_scene == nullptr || !is_supported()) {
        report = "Showcase export: this OpenGL context cannot render off-screen.";
        return false;
    }
    if (!m_canvas._set_current()) {
        report = "Showcase export: the canvas' OpenGL context could not be made current.";
        return false;
    }

    GLint max_samples = 0, max_tex = 0, max_rb = 0;
    GLint max_vp[2]   = { 0, 0 };
    glsafe(::glGetIntegerv(GL_MAX_SAMPLES, &max_samples));
    glsafe(::glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex));
    glsafe(::glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &max_rb));
    glsafe(::glGetIntegerv(GL_MAX_VIEWPORT_DIMS, max_vp));
    int cap = std::max(64, max_tex);
    if (max_rb > 0) cap = std::min(cap, int(max_rb));
    if (max_vp[0] > 0) cap = std::min(cap, int(max_vp[0]));
    if (max_vp[1] > 0) cap = std::min(cap, int(max_vp[1]));

    const Showcase::ExportSettings &ex = m_scene->export_settings;
    const int  reference_h = !m_live_frame.empty() ? m_live_frame.h : 540;
    Showcase::ExportPlan plan = Showcase::plan_export(ex.width, ex.height, ex.quality, OpenGLManager::can_multisample() ? max_samples : 0,
                                                      reference_h, size_t(1) << 30, cap);
    log << "Showcase export " << plan.width << "x" << plan.height << ": " << plan.ssaa << "x supersampling ("
        << plan.internal_width << "x" << plan.internal_height << "), " << (plan.msaa > 1 ? std::to_string(plan.msaa) + "x MSAA" : "no MSAA")
        << ", SSAO radius x" << plan.ssao_radius_scale << (plan.degraded ? " (reduced to fit the size cap / memory budget)" : "");

    // Framebuffers, degrading on failure: MSAA first, then the supersampling. A video's frames (S4)
    // keep the first frame's buffers and its plan.
    ShowcaseFramebuffers  local_fb;
    const bool            reuse = m_batch && m_batch_fb && m_batch_w == plan.width && m_batch_h == plan.height && m_batch_msaa >= 0;
    if (reuse) {
        plan.ssaa              = m_batch_fb->ssaa;
        plan.msaa              = m_batch_msaa;
        plan.internal_width    = plan.width * plan.ssaa;
        plan.internal_height   = plan.height * plan.ssaa;
        plan.ssao_radius_scale = m_batch_fb->ssao_radius_scale;
    }
    ShowcaseFramebuffers &fb = m_batch ? (m_batch_fb ? *m_batch_fb : *(m_batch_fb = std::make_unique<ShowcaseFramebuffers>())) : local_fb;
    // 1a: the objects' HDR layer when the post pass can run; a driver that refuses the float
    // buffers gets the same plan without it (the objects then tone-map in their shader).
    const bool wanted_hdr = want_hdr();
    bool       hdr        = wanted_hdr;
    bool       hdr_refused = false;
    for (; !reuse;) {
        if (fb.create(plan.internal_width, plan.internal_height, plan.msaa, hdr))
            break;
        if (hdr) {
            hdr         = false;
            hdr_refused = true;
            log << "; the HDR layer (RGBA16F) was refused, rendering without the post pass";
        } else if (plan.msaa > 1) {
            plan.msaa = 0;
            log << "; framebuffer refused, retrying without MSAA";
        } else if (plan.ssaa > 1) {
            --plan.ssaa;
            plan.internal_width  = plan.width * plan.ssaa;
            plan.internal_height = plan.height * plan.ssaa;
            plan.ssao_radius_scale = std::max(1.f, float(plan.internal_height) / float(std::max(1, reference_h)));
            log << "; framebuffer refused, retrying at " << plan.ssaa << "x";
        } else {
            log << "; no framebuffer could be created";
            report = log.str();
            BOOST_LOG_TRIVIAL(error) << report;
            return false;
        }
    }

    Camera      &camera = wxGetApp().plater()->get_camera();
    const Camera saved  = camera;

    // The export sees exactly the safe frame of the live view: crop the live frustum to it.
    update_visibility();
    const BoundingBoxf3 box  = scene_box();
    const int           lvw  = m_live_vp_w > 0 ? m_live_vp_w : plan.width;
    const int           lvh  = m_live_vp_h > 0 ? m_live_vp_h : plan.height;
    const Showcase::RectI frame = !m_live_frame.empty() ? m_live_frame : Showcase::RectI{ 0, 0, lvw, lvh };
    camera.set_viewport(0, 0, unsigned(lvw), unsigned(lvh));
    camera.apply_projection(box);
    const Matrix4d &p    = camera.get_projection_matrix().matrix();
    const bool      ortho = camera.get_type() == Camera::EType::Ortho;
    const double    near_z = camera.get_near_z(), far_z = camera.get_far_z();
    const double    half_w = ortho ? 1.0 / p(0, 0) : near_z / p(0, 0);
    const double    half_h = ortho ? 1.0 / p(1, 1) : near_z / p(1, 1);
    const double    l = -half_w + 2. * half_w * double(frame.x) / double(lvw);
    const double    r = -half_w + 2. * half_w * double(frame.x + frame.w) / double(lvw);
    const double    t = half_h - 2. * half_h * double(frame.y) / double(lvh);
    const double    b = half_h - 2. * half_h * double(frame.y + frame.h) / double(lvh);
    camera.set_viewport(0, 0, unsigned(plan.internal_width), unsigned(plan.internal_height));
    camera.apply_viewport();
    camera.apply_projection(l, r, b, t, near_z, far_z);
    camera.UpdateFrustum();

    DrawTarget dt;
    dt.width             = plan.internal_width;
    dt.height            = plan.internal_height;
    dt.live              = false;
    dt.run_ssao          = false;
    dt.ssao_radius_scale = plan.ssao_radius_scale;
    dt.shadow_map_size   = plan.shadow_map_size;
    dt.out_scale         = plan.ssaa;
    dt.scene_fbo         = fb.draw_fbo();
    dt.hdr_fbo           = fb.has_hdr() ? fb.draw_hdr_fbo() : 0;
    log << (fb.has_hdr() ? ", HDR objects layer (RGBA16F) + post pass" : ", no HDR layer");

    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fb.draw_fbo()));
    glsafe(::glViewport(0, 0, plan.internal_width, plan.internal_height));
    draw_scene(dt);
    OpenGLManager::report_gl_errors("in a Showcase export's draw");
    // 1b: how the toolpaths were lit (the material in the HDR layer, or a fallback).
    if (!m_toolpath_lighting.empty())
        log << ", toolpaths: " << m_toolpath_lighting;

    // Resolve colour, depth and the HDR layer (SSAO and the post pass cannot read a multisampled
    // buffer); then the objects' layer over the scene (1a), then ambient occlusion over the finished
    // colour and depth, as before.
    fb.resolve();
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fb.fbo));
    glsafe(::glViewport(0, 0, plan.internal_width, plan.internal_height));
    if (m_hdr_drawn)
        draw_post(fb);
    if (m_canvas._is_ssao_enabled()) {
        ensure_fullscreen_quad();
        m_canvas._render_ssao_pass(unsigned(plan.internal_width), unsigned(plan.internal_height));
    }
    // 1h-2: depth of field over the finished frame, at the internal (supersampled) size.
    apply_dof(fb, dt);
    // Realism 1g: the camera effects (grain at the output's pixels).
    apply_lens(fb, dt);
    // Where the plate's objects are (the golden fixtures' cameras are written against it).
    if (const char *dbg = std::getenv("EDGESLICER_SHOWCASE_DEBUG"); dbg != nullptr && *dbg != '\0' && *dbg != '0') {
        const BoundingBoxf3 ob = objects_box();
        if (ob.defined)
            BOOST_LOG_TRIVIAL(warning) << "Showcase export debug: objects box " << ob.min.x() << "," << ob.min.y() << "," << ob.min.z() << " .. "
                                       << ob.max.x() << "," << ob.max.y() << "," << ob.max.z();
    }
    if (!m_dof_used.empty())
        log << ", depth of field " << m_dof_used;
    if (!m_lens_used.empty())
        log << ", camera effects " << m_lens_used;
    if (m_bg_ground)
        log << ", environment projected onto the ground (camera height " << int(std::lround(m_bg_dome.height)) << " mm, dome radius "
            << int(std::lround(m_bg_dome.radius)) << " mm)";
    // Which path the export took, at warning level so a release build's log keeps it (the report
    // above is info): one line a still, one a video rather than one a frame.
    if (!m_batch || !m_batch_path_logged) {
        m_batch_path_logged = m_batch;
        BOOST_LOG_TRIVIAL(warning) << "Showcase export path: "
                                   << export_path_line(m_hdr_drawn, fb.has_hdr(), fb.msaa_hdr != 0, wanted_hdr, hdr_refused);
    }

    std::vector<uint8_t> pixels(size_t(plan.internal_width) * size_t(plan.internal_height) * 4);
    glsafe(::glPixelStorei(GL_PACK_ALIGNMENT, 4));
    glsafe(::glReadBuffer(GL_COLOR_ATTACHMENT0));
    glsafe(::glReadPixels(0, 0, plan.internal_width, plan.internal_height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data()));
    OpenGLManager::report_gl_errors("in a Showcase export's read back");

    if (m_batch) {
        // Kept for the next frame of the video (S4); end_batch() frees them.
        fb.ssaa              = plan.ssaa;
        fb.ssao_radius_scale = plan.ssao_radius_scale;
        m_batch_w            = plan.width;
        m_batch_h            = plan.height;
        m_batch_msaa         = plan.msaa;
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
    } else {
        fb.release();
        // Design 6: no export-size buffers stay behind (the mirror was sized for the export).
        release_offscreen();
    }
    camera = saved;
    camera.apply_viewport();
    // The SSAO copies were sized for the export; the next live frame sizes them back.
    m_canvas.set_as_dirty();

    out.width  = plan.width;
    out.height = plan.height;
    out.rgba   = Showcase::downsample_rgba(pixels, plan.internal_width, plan.internal_height, plan.ssaa);
    pixels.clear();
    pixels.shrink_to_fit();
    Showcase::flip_rows_rgba(out.rgba, out.width, out.height);
    if (m_scene->background.type == Showcase::BackgroundType::Transparent)
        Showcase::unpremultiply_rgba(out.rgba);
    else
        for (size_t i = 3; i < out.rgba.size(); i += 4)
            out.rgba[i] = 255;

    report = log.str();
    BOOST_LOG_TRIVIAL(info) << report;
    return true;
}

// ------------------------------------------------------------------------------------------------
// S5: the off-screen view, the layer build-up and the toolpath source
// ------------------------------------------------------------------------------------------------

void ShowcaseRenderer::set_offscreen_view(int width, int height)
{
    m_live_vp_w  = std::max(1, width);
    m_live_vp_h  = std::max(1, height);
    m_live_frame = Showcase::RectI{ 0, 0, m_live_vp_w, m_live_vp_h };
}

void ShowcaseRenderer::set_build(double fraction, Showcase::BuildSource source, bool infill, bool supports)
{
    m_build_fraction = std::isfinite(fraction) ? std::min(fraction, 1.) : -1.;
    m_build_source   = source;
    m_build_infill   = infill;
    m_build_supports = supports;
}

double ShowcaseRenderer::build_height_at(double fraction, Showcase::BuildSource source)
{
    if (!std::isfinite(fraction) || fraction < 0. || fraction >= 1.)
        return 1e30;
    if (source != Showcase::BuildSource::Clip && toolpaths_available()) {
        const GCodeViewer        &gv = wxGetApp().plater()->get_preview_canvas3D()->get_gcode_viewer();
        const std::vector<double> zs = gv.get_layers_zs();
        return Showcase::BuildSchedule(zs, zs.empty() ? 0. : zs.back()).at(fraction).z;
    }
    if (!m_model_tops_valid) {
        m_model_tops       = model_layer_tops();
        m_model_tops_valid = true;
    }
    update_visibility();
    const BoundingBoxf3 box = objects_box();
    return Showcase::BuildSchedule(m_model_tops, box.defined ? box.max.z() : 0.).at(fraction).z;
}

bool ShowcaseRenderer::toolpaths_available()
{
    Plater *plater = wxGetApp().plater();
    if (plater == nullptr || plater->get_preview_canvas3D() == nullptr)
        return false;
    const GCodeViewer &gv = plater->get_preview_canvas3D()->get_gcode_viewer();
    return gv.has_data() && !gv.toolpaths_skipped() && gv.layers_count() > 0;
}

void ShowcaseRenderer::release_toolpaths()
{
    Plater *plater = wxGetApp().plater();
    if (plater != nullptr && plater->get_preview_canvas3D() != nullptr)
        plater->get_preview_canvas3D()->get_gcode_viewer().end_showcase();
}

bool ShowcaseRenderer::use_toolpaths() const
{
    if (m_scene == nullptr || !toolpaths_available())
        return false;
    if (m_build_fraction >= 0.)
        return m_build_source != Showcase::BuildSource::Clip;
    return m_scene->source == "toolpaths";
}

// The tops of the layers the plate's objects will be sliced into (as the layer lines use), in world
// heights: the build-up's steps when the plate has no slice.
std::vector<double> ShowcaseRenderer::model_layer_tops()
{
    std::vector<double> tops;
    const Model &model = wxGetApp().model();
    if (wxGetApp().preset_bundle == nullptr)
        return tops;
    std::set<int> done;
    DynamicPrintConfig full;
    try {
        full = wxGetApp().preset_bundle->full_config();
    } catch (const std::exception &) {
        return tops;
    }
    for (const GLVolume *v : m_canvas.m_volumes.volumes) {
        if (v == nullptr || !v->is_active || v->is_wipe_tower || v->object_idx() < 0 || size_t(v->object_idx()) >= model.objects.size())
            continue;
        const int key = v->object_idx() * 4096 + v->instance_idx();
        if (!done.insert(key).second)
            continue;
        const ModelObject *mo = model.objects[size_t(v->object_idx())];
        if (v->instance_idx() < 0 || size_t(v->instance_idx()) >= mo->instances.size())
            continue;
        try {
            const SlicingParameters sp = PrintObject::slicing_parameters(full, *mo, float(mo->max_z()), Vec3d::Ones());
            std::vector<coordf_t>   profile;
            PrintObject::update_layer_height_profile(*mo, sp, profile);
            const std::vector<coordf_t> boundaries = generate_object_layers(sp, profile, false);
            // The object's layers start where the instance sits (a sinking part starts below 0).
            const double bottom = mo->instance_bounding_box(size_t(v->instance_idx())).min.z();
            for (size_t i = 1; i < boundaries.size(); i += 2)
                tops.push_back(bottom + boundaries[i]);
        } catch (const std::exception &ex) {
            BOOST_LOG_TRIVIAL(warning) << "Showcase build-up: no layers for object " << v->object_idx() << ": " << ex.what();
        }
    }
    return tops;
}

unsigned int ShowcaseRenderer::toolpath_material_program()
{
    // A way back to S5's Preview-lit toolpaths (a driver that draws the material program wrongly,
    // or comparing the two).
    static const bool classic = [] {
        const char *v = std::getenv("EDGESLICER_SHOWCASE_CLASSIC_TOOLPATHS");
        return v != nullptr && *v != '\0' && *v != '0';
    }();
    if (classic)
        return 0;
    Plater *plater = wxGetApp().plater();
    if (plater == nullptr || plater->get_preview_canvas3D() == nullptr)
        return 0;
    if (!m_toolpath_prelude_read) {
        m_toolpath_prelude_read = true;
        auto read = [](const std::string &name) {
            const std::string       path = resources_dir() + "/shaders/140/" + name;
            boost::nowide::ifstream in(path, boost::nowide::ifstream::binary);
            std::stringstream       ss;
            if (in.good())
                ss << in.rdbuf();
            return ss.str();
        };
        std::string error;
        m_toolpath_prelude = Showcase::toolpath_prelude(read("showcase_material.fs"), read("showcase_toolpath.glsl"), &error);
        if (m_toolpath_prelude.empty())
            BOOST_LOG_TRIVIAL(warning) << "Showcase: the toolpaths keep Preview's lighting: " << error;
    }
    if (m_toolpath_prelude.empty())
        return 0;
    GCodeViewer &gv = plater->get_preview_canvas3D()->get_gcode_viewer();
    if (!gv.has_data() || gv.toolpaths_skipped())
        return 0;
    std::string        error;
    const unsigned int program = gv.showcase_material_program(m_toolpath_prelude, { { "env_map", SHOWCASE_TOOLPATH_ENV_UNIT } }, error);
    if (!error.empty() && !m_toolpath_prelude_logged) {
        m_toolpath_prelude_logged = true;
        BOOST_LOG_TRIVIAL(warning) << "Showcase: the toolpaths' material program did not build, they keep Preview's lighting: " << error;
    }
    return program;
}

bool ShowcaseRenderer::draw_toolpaths(bool material, bool hdr)
{
    Plater *plater = wxGetApp().plater();
    if (m_scene == nullptr || plater == nullptr || plater->get_preview_canvas3D() == nullptr)
        return false;
    GCodeViewer &gv = plater->get_preview_canvas3D()->get_gcode_viewer();
    if (!gv.has_data() || gv.toolpaths_skipped())
        return false;

    GCodeViewer::ShowcaseLook look;
    look.hide_wipe_tower = m_scene->floor.hide_wipe_tower;
    // S5b: during a build-up the video's own Infill / Supports switches decide what is laid. 1h-2b: the
    // scene's switches (Materials, under Show) are for stills and the live view; they no longer also
    // apply to a build-up (ANDed with the video's, a Materials > Infill left off made the video's
    // build-up hollow with its Infill on).
    const Showcase::ToolpathParts parts = Showcase::toolpath_parts(m_scene->materials, m_build_fraction >= 0., m_build_infill, m_build_supports);
    look.show_infill   = parts.infill;
    look.show_supports = parts.supports;
    look.show_skirt    = parts.skirt;
    if (m_build_fraction >= 0. && m_build_fraction < 1.) {
        // Every layer takes the same time, the top one laid move by move.
        const std::vector<double>     zs = gv.get_layers_zs();
        const Showcase::BuildSchedule schedule(zs, zs.empty() ? 0. : zs.back());
        const Showcase::BuildSchedule::Position pos = schedule.at(m_build_fraction);
        if (pos.layer < 0) {
            look.top_layer    = 0;
            look.top_progress = 0.;
        } else {
            look.top_layer    = std::min(pos.layer, int(gv.layers_count()) - 1);
            look.top_progress = pos.progress;
        }
    }
    // D13: the smooth look per extruder, from the scene's Smoothness (or each filament's finish).
    const std::vector<ShowcaseFilament> filaments = showcase_filaments();
    const float smoothness = m_scene->materials.toolpath_smoothness;
    bool        any_smooth = false;
    for (size_t e = 0; e < 16; ++e) {
        const int        filament = int(e) + 1;
        Showcase::Finish finish   = Showcase::Finish::Standard;
        if (size_t(filament) <= filaments.size())
            finish = m_scene->materials.finish_for(filament, filaments[e].preset_name, filaments[e].type);
        else if (const Showcase::Finish *f = m_scene->materials.override_for(filament))
            finish = *f;
        const Showcase::ToolpathLook l = Showcase::toolpath_look(finish, smoothness);
        const float v[8] = { l.smoothness, l.skin_overlap, l.skin_flatten, l.bulge, l.groove, l.ssao_skin, l.anisotropy, 0.f };
        std::copy(v, v + 8, look.looks.begin() + e * 8);
        any_smooth |= l.smoothness > 0.f;
    }
    look.smooth = any_smooth;

    // ---- Multi-colour (coextruded) filaments, P3 (tests/design_multicolour_filament_view.md 7.2) ----
    // Each slot's colours, split, rotation and twist from the project (the visual-only keys), into
    // the toolpath shader's uniform table. Drawn with the smooth look only. The scene's "Coextruded
    // colours" switch (P2) turns it off, as it does for the model (P4).
    look.multicolour     = showcase_multicolour_table(filaments);
    look.coextruded_look = m_scene->materials.coextruded_look;
    // Before the 1b material program below, so it is built with the coextruded-colour prelude.
    gv.apply_showcase_multicolour(look);
    // ---- end multi-colour ----

    // The key light where the scene puts it (D14), in eye space as libvgcode lights.
    const Camera &camera = plater->get_camera();
    const std::vector<Showcase::LightSource> lights = scene_lights(camera);
    if (!lights.empty()) {
        const Vec3d w   = Vec3d(lights[0].dir[0], lights[0].dir[1], lights[0].dir[2]).normalized();
        const Vec3d eye = (camera.get_view_matrix().matrix().block<3, 3>(0, 0) * w).normalized();
        look.set_light     = true;
        look.light_dir_eye = { float(eye.x()), float(eye.y()), float(eye.z()) };
    }
    look.exposure = std::exp2(m_scene->lighting.exposure);

    // 1b: the material model, as draw_objects_material() sets it up for the mesh.
    const unsigned int program = material ? toolpath_material_program() : 0;
    if (program != 0) {
        GLint previous = 0;
        glsafe(::glGetIntegerv(GL_CURRENT_PROGRAM, &previous));
        glsafe(::glUseProgram(program));
        auto at = [program](const std::string &name) { return ::glGetUniformLocation(program, name.c_str()); };
        glsafe(::glUniform1i(at("light_count"), int(std::min<size_t>(lights.size(), 3))));
        for (size_t i = 0; i < 3; ++i) {
            const Showcase::LightSource l = i < lights.size() ? lights[i] : Showcase::LightSource();
            const std::string           n = std::to_string(i);
            glsafe(::glUniform3f(at("light_dir[" + n + "]"), l.dir[0], l.dir[1], l.dir[2]));
            glsafe(::glUniform3f(at("light_color[" + n + "]"), l.color[0], l.color[1], l.color[2]));
        }
        glsafe(::glUniform1i(at("hdr_output"), hdr ? 1 : 0));
        glsafe(::glUniform1i(at("tone_curve"), int(m_scene->lighting.tone)));
        glsafe(::glUniform1f(at("sc_exposure"), std::exp2(m_scene->lighting.exposure)));
        // Glow G1: the lights-off view, per extruder as the smooth look reads them.
        {
            const float              dim   = m_scene->materials.scene_dim();
            const Glow::UniformTable glow  = dim > 0.f ? showcase_glow_table() : Glow::UniformTable();
            glsafe(::glUniform1f(at("scene_dim"), dim));
            glsafe(::glUniform1f(at("glow_intensity"), glow.intensity));
            glsafe(::glUniform4fv(at("sc_glow"), 16, glow.slot.data()));
        }
        const Showcase::EnvironmentInfo *env = ensure_environment();
        glsafe(::glUniform1i(at("use_env"), env != nullptr ? 1 : 0));
        glsafe(::glUniform1f(at("env_max_lod"), float(std::max(0, showcase_environments().levels - 1))));
        glsafe(::glUniform1f(at("env_intensity"), m_scene->lighting.env_intensity));
        glsafe(::glUniform1f(at("env_rotation"), float(m_scene->lighting.env_rotation_deg * PI / 180.)));
        for (size_t i = 0; i < 9; ++i) {
            const std::array<float, 3> c = env != nullptr ? env->sh[i] : std::array<float, 3>{ 0.f, 0.f, 0.f };
            glsafe(::glUniform3f(at("env_sh[" + std::to_string(i) + "]"), c[0], c[1], c[2]));
        }
        // Per extruder: the finish's MaterialParams (the same finish the smooth look above used).
        std::array<float, 64> mat_a{}, mat_b{};
        for (size_t e = 0; e < 16; ++e) {
            const int        filament = int(e) + 1;
            Showcase::Finish finish   = Showcase::Finish::Standard;
            if (size_t(filament) <= filaments.size())
                finish = m_scene->materials.finish_for(filament, filaments[e].preset_name, filaments[e].type);
            else if (const Showcase::Finish *f = m_scene->materials.override_for(filament))
                finish = *f;
            const Showcase::MaterialParams mp = Showcase::material_params(finish);
            const float a[4] = { mp.roughness, mp.f0, mp.metal_tint, mp.anisotropy };
            const float b[4] = { mp.clearcoat, mp.fiber_noise, 0.f, 0.f };
            std::copy(a, a + 4, mat_a.begin() + e * 4);
            std::copy(b, b + 4, mat_b.begin() + e * 4);
        }
        glsafe(::glUniform4fv(at("sc_mat_a"), 16, mat_a.data()));
        glsafe(::glUniform4fv(at("sc_mat_b"), 16, mat_b.data()));
        glsafe(::glUseProgram(GLuint(previous)));

        if (env == nullptr && m_env_fallback_texture == 0) {
            const unsigned char black[4] = { 0, 0, 0, 0 };
            glsafe(::glGenTextures(1, &m_env_fallback_texture));
            glsafe(::glBindTexture(GL_TEXTURE_CUBE_MAP, m_env_fallback_texture));
            for (int f = 0; f < 6; ++f)
                glsafe(::glTexImage2D(GLenum(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f), 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black));
            glsafe(::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
            glsafe(::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
            glsafe(::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, 0));
            glsafe(::glBindTexture(GL_TEXTURE_CUBE_MAP, 0));
        }
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_TOOLPATH_ENV_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_CUBE_MAP, env != nullptr ? m_env_texture : m_env_fallback_texture));
        glsafe(::glActiveTexture(GL_TEXTURE0));
        look.material = true;
    }

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glDisable(GL_BLEND));
    gv.render_for_showcase(look);
    glsafe(::glEnable(GL_CULL_FACE));
    if (program != 0) {
        glsafe(::glActiveTexture(GL_TEXTURE0 + SHOWCASE_TOOLPATH_ENV_UNIT));
        glsafe(::glBindTexture(GL_TEXTURE_CUBE_MAP, 0));
        glsafe(::glActiveTexture(GL_TEXTURE0));
    }
    return true;
}

// ------------------------------------------------------------------------------------------------
// S3: the ID pass
// ------------------------------------------------------------------------------------------------

const ShowcaseIdPass::Entry *ShowcaseIdPass::entry_at(int x, int y) const
{
    if (!valid() || x < 0 || y < 0 || x >= width || y >= height)
        return nullptr;
    const int id = ids[size_t(y) * size_t(width) + size_t(x)];
    return id >= 0 && size_t(id) < entries.size() ? &entries[size_t(id)] : nullptr;
}

bool ShowcaseIdPass::world_at(int x, int y, Vec3d &out) const
{
    if (entry_at(x, y) == nullptr)
        return false;
    const double d = double(depth[size_t(y) * size_t(width) + size_t(x)]);
    const Vec4d  ndc(2. * (double(x) + 0.5) / double(width) - 1., 1. - 2. * (double(y) + 0.5) / double(height), 2. * d - 1., 1.);
    const Vec4d  w = view_projection.inverse() * ndc;
    if (std::abs(w.w()) < 1e-12)
        return false;
    out = Vec3d(w.x(), w.y(), w.z()) / w.w();
    return true;
}

bool ShowcaseRenderer::frame_view_projection(Matrix4d &out) const
{
    if (m_live_frame.empty() || m_live_vp_w <= 0 || m_live_vp_h <= 0)
        return false;
    const Camera   &camera = wxGetApp().plater()->get_camera();
    const Matrix4d &p      = camera.get_projection_matrix().matrix();
    const bool      ortho  = camera.get_type() == Camera::EType::Ortho;
    const double    n = camera.get_near_z(), f = camera.get_far_z();
    if (p(0, 0) == 0. || p(1, 1) == 0. || f <= n)
        return false;
    // The same crop of the live frustum as render_export() makes.
    const Showcase::RectI &fr = m_live_frame;
    const double half_w = ortho ? 1.0 / p(0, 0) : n / p(0, 0);
    const double half_h = ortho ? 1.0 / p(1, 1) : n / p(1, 1);
    const double l = -half_w + 2. * half_w * double(fr.x) / double(m_live_vp_w);
    const double r = -half_w + 2. * half_w * double(fr.x + fr.w) / double(m_live_vp_w);
    const double t = half_h - 2. * half_h * double(fr.y) / double(m_live_vp_h);
    const double b = half_h - 2. * half_h * double(fr.y + fr.h) / double(m_live_vp_h);
    const double inv_dx = 1. / (r - l), inv_dy = 1. / (t - b), inv_dz = 1. / (f - n);
    Matrix4d     crop;
    if (ortho)
        crop << 2. * inv_dx, 0., 0., -(l + r) * inv_dx,
                0., 2. * inv_dy, 0., -(b + t) * inv_dy,
                0., 0., -2. * inv_dz, -(n + f) * inv_dz,
                0., 0., 0., 1.;
    else
        crop << 2. * n * inv_dx, 0., (l + r) * inv_dx, 0.,
                0., 2. * n * inv_dy, (b + t) * inv_dy, 0.,
                0., 0., -(n + f) * inv_dz, -2. * n * f * inv_dz,
                0., 0., -1., 0.;
    out = crop * camera.get_view_matrix().matrix();
    return true;
}

bool ShowcaseRenderer::render_id_pass(int long_side, ShowcaseIdPass &out)
{
    out = ShowcaseIdPass();
    if (!is_supported() || m_live_frame.empty() || long_side < 8)
        return false;
    GLShaderProgram *shader = wxGetApp().get_shader("flat");
    if (shader == nullptr || !frame_view_projection(out.view_projection))
        return false;
    const double aspect = double(m_live_frame.w) / double(std::max(1, m_live_frame.h));
    const int    w = aspect >= 1. ? long_side : std::max(8, int(std::lround(long_side * aspect)));
    const int    h = aspect >= 1. ? std::max(8, int(std::lround(long_side / aspect))) : long_side;

    ShowcaseTargetState keep;
    GLuint fbo = 0, color = 0, depth = 0;
    glsafe(::glGenFramebuffers(1, &fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fbo));
    glsafe(::glGenRenderbuffers(1, &color));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, color));
    glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h));
    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color));
    glsafe(::glGenRenderbuffers(1, &depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, depth));
    glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h));
    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, 0));
    const GLenum bufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glDrawBuffers(1, bufs));
    glsafe(::glReadBuffer(GL_COLOR_ATTACHMENT0));
    auto release = [&]() {
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
        glsafe(::glDeleteRenderbuffers(1, &color));
        glsafe(::glDeleteRenderbuffers(1, &depth));
        glsafe(::glDeleteFramebuffers(1, &fbo));
    };
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        release();
        return false;
    }

    glsafe(::glViewport(0, 0, w, h));
    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));
    glsafe(::glClearDepth(1.0));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDisable(GL_DITHER));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_TRUE));

    update_visibility();
    const Camera      &camera = wxGetApp().plater()->get_camera();
    const Transform3d &view   = camera.get_view_matrix();
    // The cropped projection on its own: view_model_matrix carries the view.
    const Matrix4d     proj   = out.view_projection * view.matrix().inverse();
    const ModelObjectPtrs &objects = wxGetApp().model().objects;
    // Colour = entry index + 1, one byte per channel: exact in RGBA8 with blending and dithering off.
    auto id_color = [](size_t id) {
        const uint32_t v = uint32_t(id + 1);
        return ColorRGBA(float(v & 0xFF) / 255.f, float((v >> 8) & 0xFF) / 255.f, float((v >> 16) & 0xFF) / 255.f, 1.f);
    };
    const size_t n_filaments = get_extruders_colors().size();
    shader->start_using();
    shader->set_uniform("projection_matrix", proj);
    for (GLVolume *v : m_canvas.m_volumes.volumes) {
        if (v == nullptr || !v->is_active || v->is_modifier || v->is_wipe_tower)
            continue;
        const int obj = v->object_idx(), vol = v->volume_idx();
        if (obj < 0 || size_t(obj) >= objects.size() || vol < 0 || size_t(vol) >= objects[size_t(obj)]->volumes.size())
            continue;
        const ModelObject *mo = objects[size_t(obj)];
        const ModelVolume *mv = mo->volumes[size_t(vol)];
        if (!mv->is_model_part())
            continue;
        const ConfigOption *own_opt = mv->config.option("extruder");
        const int           own     = own_opt != nullptr ? own_opt->getInt() : 0;
        int                 object_filament = mo->config.has("extruder") ? mo->config.opt_int("extruder") : 0;
        if (object_filament <= 0)
            object_filament = 1;
        ShowcaseIdPass::Entry e;
        e.object_idx          = obj;
        e.volume_idx          = vol;
        e.instance_idx        = v->instance_idx();
        e.base.filament       = own > 0 ? own : object_filament;
        e.base.object_default = own <= 0;
        e.base.source         = own > 0 ? Showcase::CalloutSource::Part : Showcase::CalloutSource::Object;
        shader->set_uniform("view_model_matrix", view * v->world_matrix());
        if (showcase_ensure_painted_parts(*v, *mv, showcase_instance_matrix(*v, mo), n_filaments)) {
            const bool painted = !mv->mmu_segmentation_facets.empty();
            for (size_t i = 0; i < v->mmuseg_models.size(); ++i) {
                if (!v->mmuseg_models[i].is_initialized())
                    continue;
                ShowcaseIdPass::Entry part = e;
                if (i > 0)
                    part.base = Showcase::BaseRegion{ int(i), false, painted ? Showcase::CalloutSource::Paint : Showcase::CalloutSource::Part };
                v->mmuseg_models[i].set_color(id_color(out.entries.size()));
                out.entries.push_back(part);
                v->mmuseg_models[i].render();
            }
        } else {
            v->model.set_color(id_color(out.entries.size()));
            out.entries.push_back(e);
            v->model.render();
        }
    }
    shader->stop_using();

    std::vector<uint8_t> rgba(size_t(w) * size_t(h) * 4);
    out.depth.assign(size_t(w) * size_t(h), 1.f);
    glsafe(::glPixelStorei(GL_PACK_ALIGNMENT, 1));
    glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data()));
    glsafe(::glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, out.depth.data()));
    glsafe(::glPixelStorei(GL_PACK_ALIGNMENT, 4));
    release();
    glsafe(::glEnable(GL_DITHER));
    glsafe(::glEnable(GL_CULL_FACE));
    OpenGLManager::report_gl_errors("in a Showcase ID pass");

    // Rows come bottom-up from GL.
    out.width  = w;
    out.height = h;
    out.ids.assign(size_t(w) * size_t(h), -1);
    std::vector<float> flipped(out.depth.size());
    for (int y = 0; y < h; ++y) {
        const int src = h - 1 - y;
        for (int x = 0; x < w; ++x) {
            const uint8_t *px = rgba.data() + (size_t(src) * size_t(w) + size_t(x)) * 4;
            const int      id = int(px[0]) | (int(px[1]) << 8) | (int(px[2]) << 16);
            out.ids[size_t(y) * size_t(w) + size_t(x)] = id > 0 && size_t(id) <= out.entries.size() ? id - 1 : -1;
            flipped[size_t(y) * size_t(w) + size_t(x)] = out.depth[size_t(src) * size_t(w) + size_t(x)];
        }
    }
    out.depth.swap(flipped);
    return true;
}

} // namespace GUI
} // namespace Slic3r
