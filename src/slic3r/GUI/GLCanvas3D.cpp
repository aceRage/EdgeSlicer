#include "libslic3r/ConsistentLayerTime.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/Airbrush/AirbrushBake.hpp"
#include "GLCanvas3D.hpp"
#include "Widgets/TextSize.hpp"
#include "CanvasInput.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "SelectionHighlightStyle.hpp"
#include "RightUpSelect.hpp"
#include "SequentialPrintClearance.hpp"
#include "slic3r/Utils/ToolbarScaleLogic.hpp"

#include <igl/unproject.h>

#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/LifecycleFire.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PrintMode.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"
#include "libslic3r/AutoDrop.hpp"
#include "libslic3r/LayOnFace.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Technologies.hpp"
#include "libslic3r/Tesselate.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "3DScene.hpp"
#include "BackgroundSlicingProcess.hpp"
#include "GLShader.hpp"
#include "GUI.hpp"
#include "Tab.hpp"
#include "GUI_Preview.hpp"
#include "OpenGLManager.hpp"
#include "GLModel.hpp"
#include "libslic3r/ConnectedBodies.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "Plater.hpp"
#include "MainFrame.hpp"
#include "GUI_App.hpp"
#include "MixedSublayerUi.hpp"
#include "SurfaceCollisionView.hpp"
#include "Theme.hpp"
#include "GUI_ObjectList.hpp"
#include "ParamsPanel.hpp"
#include "GUI_Colors.hpp"
#include "Mouse3DController.hpp"
#include "I18N.hpp"
#include "NotificationManager.hpp"
#include "format.hpp"
#include "DailyTips.hpp"
#include "PlateFocusHide.hpp"
#include "FrameProfiler.hpp"
#include "CameraUtils.hpp"
#include "EmbossPicking.hpp"
#include "Showcase/ShowcaseRenderer.hpp"

#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"
#include "slic3r/GUI/Gizmos/GizmoRectangleSelection.hpp"
#include "slic3r/Utils/UndoRedo.hpp"
#include "slic3r/Utils/MacDarkMode.hpp"

#include <slic3r/GUI/GUI_Utils.hpp>

#if ENABLE_RETINA_GL
#include "slic3r/Utils/RetinaHelper.hpp"
#endif

#include <glad/gl.h>

#include <wx/glcanvas.h>
#include <wx/bitmap.h>
#include <wx/dcmemory.h>
#include <wx/image.h>
#include <wx/settings.h>
#include <wx/tooltip.h>
#include <wx/debug.h>
#include <wx/fontutil.h>
// Print now includes tbb, and tbb includes Windows. This breaks compilation of wxWidgets if included before wx.
#include "libslic3r/Print.hpp"
#include "libslic3r/SLAPrint.hpp"

#include "wxExtensions.hpp"

#include <tbb/parallel_for.h>
#include <tbb/spin_mutex.h>

#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/algorithm/string/predicate.hpp>

#include <cstring>
#include <iostream>
#include <float.h>
#include <algorithm>
#include <array>
#include <cmath>

#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <imgui/imgui_internal.h>

#include <imguizmo/ImGuizmo.h>

static constexpr const float TRACKBALLSIZE = 0.8f;

static Slic3r::ColorRGBA DEFAULT_BG_LIGHT_COLOR      = { 0.906f, 0.906f, 0.906f, 1.0f };
static Slic3r::ColorRGBA DEFAULT_BG_LIGHT_COLOR_DARK = { 0.329f, 0.329f, 0.353f, 1.0f };
static Slic3r::ColorRGBA ERROR_BG_LIGHT_COLOR        = { 0.753f, 0.192f, 0.039f, 1.0f };
static Slic3r::ColorRGBA ERROR_BG_LIGHT_COLOR_DARK   = { 0.753f, 0.192f, 0.039f, 1.0f };

void GLCanvas3D::update_render_colors()
{
    DEFAULT_BG_LIGHT_COLOR = ImGuiWrapper::from_ImVec4(RenderColor::colors[RenderCol_3D_Background]);
}

void GLCanvas3D::load_render_colors()
{
    RenderColor::colors[RenderCol_3D_Background] = ImGuiWrapper::to_ImVec4(DEFAULT_BG_LIGHT_COLOR);
}

//static constexpr const float AXES_COLOR[3][3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };


namespace Slic3r {
namespace GUI {

namespace {

// Mask resolution relative to the framebuffer at 100 % display scaling. It is divided by the
// DPI scale (see GetSelectionMaskScale()), so every width below measured in mask texels keeps
// the same on-screen size on HiDPI displays instead of shrinking to half.
constexpr float SELECTION_MASK_SCALE = 0.5f;
constexpr float SELECTION_MASK_MIN_SCALE = 0.125f;
constexpr float SELECTION_GLOW_SCALE = 0.5f;
constexpr float SELECTION_EDGE_THICKNESS = 1.0f;
constexpr float SELECTION_EDGE_STRENGTH = 3.0f;
// Glow blur radius in glow-texture texels (a quarter of the framebuffer at 100 %). It was 4
// (sigma about 8 px, the halo reached about 16 px past the silhouette); 2 keeps it hugging the edge.
constexpr float SELECTION_GLOW_BLUR_RADIUS = 2.0f;
// Additive Glow intensity at "selection_glow_strength" = 100 %. It was 3.0 * 0.8 = 2.4, which
// saturated to a wide white halo on light backgrounds.
constexpr float SELECTION_GLOW_INTENSITY = 1.0f;
constexpr float SELECTION_GLOW_STRENGTH_MAX_PERCENT = 200.0f;
// Darkening fill over the selected silhouette (mix toward 40 % grey).
constexpr float SELECTION_FILL_ALPHA_GLOW = 0.4f;
constexpr float SELECTION_FILL_ALPHA_THIN = 0.25f;
// "No outline": only this faint fill marks the selection, light enough not to hide colour views.
constexpr float SELECTION_FILL_ALPHA_NONE = 0.2f;
// Thin style: outline and dark rim widths in logical pixels (multiplied by the DPI scale).
constexpr float SELECTION_THIN_OUTLINE_WIDTH = 1.5f;
constexpr float SELECTION_THIN_RIM_WIDTH = 1.0f;
constexpr float SELECTION_THIN_RIM_ALPHA = 0.3f;
constexpr int GAUSSIAN_LOGICAL_TAP_COUNT = 4;
constexpr float GAUSSIAN_MAX_RADIUS = 4.0f; // Larger radii use the original nine-fetch kernel.
constexpr float GAUSSIAN_EPSILON = 1.0e-6f;
// Normalized weights for offset_i = radius * i / 4 and sigma = radius * 0.5.
constexpr std::array<float, GAUSSIAN_LOGICAL_TAP_COUNT + 1> GAUSSIAN_LOGICAL_WEIGHTS{
    0.20416369f,
    0.18017382f,
    0.12383154f,
    0.06628225f,
    0.02763055f
};
constexpr double STENCIL_OUTLINE_SCALE = 1.02;
const ColorRGB SELECTION_OUTLINE_COLOR = ColorRGB::WHITE();
const ColorRGB ASSEMBLE_VIEW_SELECTION_OUTLINE_COLOR{ 0.76f, 0.76f, 0.16f };

/** @brief Persistent OpenGL states changed by the selection Mask Pass. */
struct MaskRenderState
{
    OpenGLManager::EFramebufferType framebufferType{ OpenGLManager::EFramebufferType::Unknown };
    GLboolean blendEnabled{ GL_FALSE };
    GLboolean cullFaceEnabled{ GL_FALSE };
    std::array<GLboolean, 4> colorWriteMask{ GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    std::array<GLfloat, 4> clearColor{ 0.0f, 0.0f, 0.0f, 0.0f };
    GLint frontFace{ GL_CCW };
    GLint cullFaceMode{ GL_BACK };
    GLint activeTexture{ GL_TEXTURE0 };
    GLint texture0Binding2D{ 0 };
    GLint currentProgram{ 0 };
    GLint drawFramebuffer{ 0 };
    std::array<GLint, 4> viewport{ 0, 0, 0, 0 };
};

/**
 * @brief Captures the persistent OpenGL states changed by the selection Mask Pass.
 * @param framebufferType Framebuffer API used by the current OpenGL context.
 * @return Captured state used by RestoreMaskRenderState().
 */
MaskRenderState SaveMaskRenderState(OpenGLManager::EFramebufferType framebufferType)
{
    MaskRenderState state;
    state.framebufferType = framebufferType;
    state.blendEnabled = glIsEnabled(GL_BLEND);
    state.cullFaceEnabled = glIsEnabled(GL_CULL_FACE);
    glsafe(::glGetBooleanv(GL_COLOR_WRITEMASK, state.colorWriteMask.data()));
    glsafe(::glGetFloatv(GL_COLOR_CLEAR_VALUE, state.clearColor.data()));
    glsafe(::glGetIntegerv(GL_FRONT_FACE, &state.frontFace));
    glsafe(::glGetIntegerv(GL_CULL_FACE_MODE, &state.cullFaceMode));
    glsafe(::glGetIntegerv(GL_ACTIVE_TEXTURE, &state.activeTexture));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &state.texture0Binding2D));
    glsafe(::glActiveTexture(static_cast<GLenum>(state.activeTexture)));
    glsafe(::glGetIntegerv(GL_CURRENT_PROGRAM, &state.currentProgram));
    glsafe(::glGetIntegerv(GL_VIEWPORT, state.viewport.data()));

    if (framebufferType == OpenGLManager::EFramebufferType::Arb)
        glsafe(::glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &state.drawFramebuffer));
    else if (framebufferType == OpenGLManager::EFramebufferType::Ext)
        glsafe(::glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &state.drawFramebuffer));

    return state;
}

/**
 * @brief Restores a state captured by SaveMaskRenderState().
 * @param state Previously captured OpenGL state.
 */
void RestoreMaskRenderState(const MaskRenderState& state)
{
    if (state.blendEnabled == GL_TRUE)
        glsafe(::glEnable(GL_BLEND));
    else
        glsafe(::glDisable(GL_BLEND));

    if (state.cullFaceEnabled == GL_TRUE)
        glsafe(::glEnable(GL_CULL_FACE));
    else
        glsafe(::glDisable(GL_CULL_FACE));

    glsafe(::glColorMask(state.colorWriteMask[0], state.colorWriteMask[1],
                         state.colorWriteMask[2], state.colorWriteMask[3]));
    glsafe(::glClearColor(state.clearColor[0], state.clearColor[1], state.clearColor[2], state.clearColor[3]));
    glsafe(::glFrontFace(static_cast<GLenum>(state.frontFace)));
    glsafe(::glCullFace(static_cast<GLenum>(state.cullFaceMode)));
    glsafe(::glUseProgram(static_cast<GLuint>(state.currentProgram)));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(state.texture0Binding2D)));
    glsafe(::glActiveTexture(static_cast<GLenum>(state.activeTexture)));

    if (state.framebufferType == OpenGLManager::EFramebufferType::Arb)
        glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(state.drawFramebuffer)));
    else if (state.framebufferType == OpenGLManager::EFramebufferType::Ext)
        glsafe(::glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, static_cast<GLuint>(state.drawFramebuffer)));

    glsafe(::glViewport(state.viewport[0], state.viewport[1], state.viewport[2], state.viewport[3]));
}

/** @brief Persistent OpenGL states changed by the selection Composite Pass. */
struct CompositeRenderState
{
    GLboolean depthTestEnabled{ GL_FALSE };
    GLboolean blendEnabled{ GL_FALSE };
    GLboolean cullFaceEnabled{ GL_FALSE };
    GLint blendSourceRgb{ GL_ONE };
    GLint blendDestinationRgb{ GL_ZERO };
    GLint blendSourceAlpha{ GL_ONE };
    GLint blendDestinationAlpha{ GL_ZERO };
    GLint activeTexture{ GL_TEXTURE0 };
    GLint texture0Binding2D{ 0 };
    GLint texture1Binding2D{ 0 };
    GLint texture2Binding2D{ 0 };
    GLint texture3Binding2D{ 0 };
    GLint currentProgram{ 0 };
};

/**
 * @brief Captures the persistent OpenGL states changed by the selection Composite Pass.
 * @return Captured state used by RestoreCompositeRenderState().
 */
CompositeRenderState SaveCompositeRenderState()
{
    CompositeRenderState state;
    state.depthTestEnabled = glIsEnabled(GL_DEPTH_TEST);
    state.blendEnabled = glIsEnabled(GL_BLEND);
    state.cullFaceEnabled = glIsEnabled(GL_CULL_FACE);
    glsafe(::glGetIntegerv(GL_BLEND_SRC_RGB, &state.blendSourceRgb));
    glsafe(::glGetIntegerv(GL_BLEND_DST_RGB, &state.blendDestinationRgb));
    glsafe(::glGetIntegerv(GL_BLEND_SRC_ALPHA, &state.blendSourceAlpha));
    glsafe(::glGetIntegerv(GL_BLEND_DST_ALPHA, &state.blendDestinationAlpha));
    glsafe(::glGetIntegerv(GL_ACTIVE_TEXTURE, &state.activeTexture));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &state.texture0Binding2D));
    glsafe(::glActiveTexture(GL_TEXTURE1));
    glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &state.texture1Binding2D));
    glsafe(::glActiveTexture(GL_TEXTURE2));
    glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &state.texture2Binding2D));
    glsafe(::glActiveTexture(GL_TEXTURE3));
    glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &state.texture3Binding2D));
    glsafe(::glActiveTexture(static_cast<GLenum>(state.activeTexture)));
    glsafe(::glGetIntegerv(GL_CURRENT_PROGRAM, &state.currentProgram));
    return state;
}

/**
 * @brief Restores a state captured by SaveCompositeRenderState().
 * @param state Previously captured OpenGL state.
 */
void RestoreCompositeRenderState(const CompositeRenderState& state)
{
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(state.texture0Binding2D)));
    glsafe(::glActiveTexture(GL_TEXTURE1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(state.texture1Binding2D)));
    glsafe(::glActiveTexture(GL_TEXTURE2));
    glsafe(::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(state.texture2Binding2D)));
    glsafe(::glActiveTexture(GL_TEXTURE3));
    glsafe(::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(state.texture3Binding2D)));
    glsafe(::glActiveTexture(static_cast<GLenum>(state.activeTexture)));
    glsafe(::glBlendFuncSeparate(static_cast<GLenum>(state.blendSourceRgb),
                                 static_cast<GLenum>(state.blendDestinationRgb),
                                 static_cast<GLenum>(state.blendSourceAlpha),
                                 static_cast<GLenum>(state.blendDestinationAlpha)));
    glsafe(::glUseProgram(static_cast<GLuint>(state.currentProgram)));

    if (state.depthTestEnabled == GL_TRUE)
        glsafe(::glEnable(GL_DEPTH_TEST));
    else
        glsafe(::glDisable(GL_DEPTH_TEST));

    if (state.blendEnabled == GL_TRUE)
        glsafe(::glEnable(GL_BLEND));
    else
        glsafe(::glDisable(GL_BLEND));

    if (state.cullFaceEnabled == GL_TRUE)
        glsafe(::glEnable(GL_CULL_FACE));
    else
        glsafe(::glDisable(GL_CULL_FACE));
}

/**
 * @brief Binds a framebuffer as the active selection-highlight draw target.
 * @param framebufferType Available framebuffer API implementation.
 * @param framebuffer Target framebuffer object.
 */
void BindSelectionHighlightDrawFramebuffer(OpenGLManager::EFramebufferType framebufferType, unsigned int framebuffer)
{
    if (framebufferType == OpenGLManager::EFramebufferType::Arb)
        glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer));
    else if (framebufferType == OpenGLManager::EFramebufferType::Ext)
        glsafe(::glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffer));
}

/**
 * @brief Creates a texture-backed framebuffer used by the selection highlight.
 * @param framebufferType Available framebuffer API implementation.
 * @param width Target texture width in pixels.
 * @param height Target texture height in pixels.
 * @param framebuffer Destination framebuffer object.
 * @param texture Destination color texture object.
 * @return true when the framebuffer is complete.
 */
bool CreateSelectionHighlightFramebuffer(OpenGLManager::EFramebufferType framebufferType, unsigned int width,
                                         unsigned int height, unsigned int& framebuffer, unsigned int& texture)
{
    if (width == 0 || height == 0 || framebuffer != 0 || texture != 0 ||
        framebufferType == OpenGLManager::EFramebufferType::Unknown)
        return false;

    if (framebufferType == OpenGLManager::EFramebufferType::Arb)
    {
        glsafe(::glGenFramebuffers(1, &framebuffer));
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, framebuffer));
    }
    else
    {
        glsafe(::glGenFramebuffersEXT(1, &framebuffer));
        glsafe(::glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffer));
    }

    glsafe(::glGenTextures(1, &texture));
    glsafe(::glBindTexture(GL_TEXTURE_2D, texture));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, nullptr));

    if (framebufferType == OpenGLManager::EFramebufferType::Arb)
    {
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0));
        return ::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }

    glsafe(::glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, texture, 0));
    return ::glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT;
}

/** @brief Persistent OpenGL states changed by the selection Stencil Fallback. */
struct StencilFallbackRenderState
{
    GLboolean stencilTestEnabled{ GL_FALSE };
    GLboolean depthTestEnabled{ GL_FALSE };
    GLboolean depthWriteEnabled{ GL_TRUE };
    GLboolean blendEnabled{ GL_FALSE };
    GLboolean cullFaceEnabled{ GL_FALSE };
    std::array<GLboolean, 4> colorWriteMask{ GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLint stencilFunction{ GL_ALWAYS };
    GLint stencilReference{ 0 };
    GLint stencilValueMask{ -1 };
    GLint stencilWriteMask{ -1 };
    GLint stencilFail{ GL_KEEP };
    GLint stencilDepthFail{ GL_KEEP };
    GLint stencilDepthPass{ GL_KEEP };
    GLint stencilBackFunction{ GL_ALWAYS };
    GLint stencilBackReference{ 0 };
    GLint stencilBackValueMask{ -1 };
    GLint stencilBackWriteMask{ -1 };
    GLint stencilBackFail{ GL_KEEP };
    GLint stencilBackDepthFail{ GL_KEEP };
    GLint stencilBackDepthPass{ GL_KEEP };
    GLint clearStencilValue{ 0 };
    GLint frontFace{ GL_CCW };
    GLint cullFaceMode{ GL_BACK };
    GLint currentProgram{ 0 };
};

/**
 * @brief Captures the persistent OpenGL states changed by the selection Stencil Fallback.
 * @return Captured state used by RestoreStencilFallbackRenderState().
 */
StencilFallbackRenderState SaveStencilFallbackRenderState()
{
    StencilFallbackRenderState state;
    state.stencilTestEnabled = glIsEnabled(GL_STENCIL_TEST);
    state.depthTestEnabled = glIsEnabled(GL_DEPTH_TEST);
    state.blendEnabled = glIsEnabled(GL_BLEND);
    state.cullFaceEnabled = glIsEnabled(GL_CULL_FACE);
    glsafe(::glGetBooleanv(GL_DEPTH_WRITEMASK, &state.depthWriteEnabled));
    glsafe(::glGetBooleanv(GL_COLOR_WRITEMASK, state.colorWriteMask.data()));
    glsafe(::glGetIntegerv(GL_STENCIL_FUNC, &state.stencilFunction));
    glsafe(::glGetIntegerv(GL_STENCIL_REF, &state.stencilReference));
    glsafe(::glGetIntegerv(GL_STENCIL_VALUE_MASK, &state.stencilValueMask));
    glsafe(::glGetIntegerv(GL_STENCIL_WRITEMASK, &state.stencilWriteMask));
    glsafe(::glGetIntegerv(GL_STENCIL_FAIL, &state.stencilFail));
    glsafe(::glGetIntegerv(GL_STENCIL_PASS_DEPTH_FAIL, &state.stencilDepthFail));
    glsafe(::glGetIntegerv(GL_STENCIL_PASS_DEPTH_PASS, &state.stencilDepthPass));
    glsafe(::glGetIntegerv(GL_STENCIL_BACK_FUNC, &state.stencilBackFunction));
    glsafe(::glGetIntegerv(GL_STENCIL_BACK_REF, &state.stencilBackReference));
    glsafe(::glGetIntegerv(GL_STENCIL_BACK_VALUE_MASK, &state.stencilBackValueMask));
    glsafe(::glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &state.stencilBackWriteMask));
    glsafe(::glGetIntegerv(GL_STENCIL_BACK_FAIL, &state.stencilBackFail));
    glsafe(::glGetIntegerv(GL_STENCIL_BACK_PASS_DEPTH_FAIL, &state.stencilBackDepthFail));
    glsafe(::glGetIntegerv(GL_STENCIL_BACK_PASS_DEPTH_PASS, &state.stencilBackDepthPass));
    glsafe(::glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &state.clearStencilValue));
    glsafe(::glGetIntegerv(GL_FRONT_FACE, &state.frontFace));
    glsafe(::glGetIntegerv(GL_CULL_FACE_MODE, &state.cullFaceMode));
    glsafe(::glGetIntegerv(GL_CURRENT_PROGRAM, &state.currentProgram));
    return state;
}

/**
 * @brief Restores a state captured by SaveStencilFallbackRenderState().
 * @param state Previously captured OpenGL state.
 */
void RestoreStencilFallbackRenderState(const StencilFallbackRenderState& state)
{
    glsafe(::glStencilFuncSeparate(GL_FRONT, static_cast<GLenum>(state.stencilFunction), state.stencilReference,
                                   static_cast<GLuint>(state.stencilValueMask)));
    glsafe(::glStencilFuncSeparate(GL_BACK, static_cast<GLenum>(state.stencilBackFunction), state.stencilBackReference,
                                   static_cast<GLuint>(state.stencilBackValueMask)));
    glsafe(::glStencilMaskSeparate(GL_FRONT, static_cast<GLuint>(state.stencilWriteMask)));
    glsafe(::glStencilMaskSeparate(GL_BACK, static_cast<GLuint>(state.stencilBackWriteMask)));
    glsafe(::glStencilOpSeparate(GL_FRONT, static_cast<GLenum>(state.stencilFail),
                                 static_cast<GLenum>(state.stencilDepthFail),
                                 static_cast<GLenum>(state.stencilDepthPass)));
    glsafe(::glStencilOpSeparate(GL_BACK, static_cast<GLenum>(state.stencilBackFail),
                                 static_cast<GLenum>(state.stencilBackDepthFail),
                                 static_cast<GLenum>(state.stencilBackDepthPass)));
    glsafe(::glClearStencil(state.clearStencilValue));
    glsafe(::glColorMask(state.colorWriteMask[0], state.colorWriteMask[1],
                         state.colorWriteMask[2], state.colorWriteMask[3]));
    glsafe(::glDepthMask(state.depthWriteEnabled));
    glsafe(::glFrontFace(static_cast<GLenum>(state.frontFace)));
    glsafe(::glCullFace(static_cast<GLenum>(state.cullFaceMode)));
    glsafe(::glUseProgram(static_cast<GLuint>(state.currentProgram)));

    if (state.stencilTestEnabled == GL_TRUE)
        glsafe(::glEnable(GL_STENCIL_TEST));
    else
        glsafe(::glDisable(GL_STENCIL_TEST));

    if (state.depthTestEnabled == GL_TRUE)
        glsafe(::glEnable(GL_DEPTH_TEST));
    else
        glsafe(::glDisable(GL_DEPTH_TEST));

    if (state.blendEnabled == GL_TRUE)
        glsafe(::glEnable(GL_BLEND));
    else
        glsafe(::glDisable(GL_BLEND));

    if (state.cullFaceEnabled == GL_TRUE)
        glsafe(::glEnable(GL_CULL_FACE));
    else
        glsafe(::glDisable(GL_CULL_FACE));
}

} // namespace


#ifdef __WXGTK3__
// wxGTK3 seems to simulate OSX behavior in regard to HiDPI scaling support.
RetinaHelper::RetinaHelper(wxWindow* window) : m_window(window), m_self(nullptr) {}
RetinaHelper::~RetinaHelper() {}
float RetinaHelper::get_scale_factor() { return float(m_window->GetContentScaleFactor()); }
#endif // __WXGTK3__

// Fixed the collision between BuildVolume_Type::Convex and macro Convex defined inside /usr/include/X11/X.h that is included by WxWidgets 3.0.
#if defined(__linux__) && defined(Convex)
#undef Convex
#endif

static std::vector<unsigned int> get_ui_ordered_filament_ids(Plater *plater, size_t total_filaments)
{
    std::vector<unsigned int> ordered_ids;
    if (plater != nullptr)
        ordered_ids = plater->sidebar().get_ui_ordered_filament_ids();

    std::vector<unsigned int> sanitized_ids;
    sanitized_ids.reserve(total_filaments);
    std::vector<bool> used(total_filaments + 1, false);
    for (const unsigned int filament_id : ordered_ids) {
        if (filament_id == 0 || filament_id > total_filaments || used[filament_id])
            continue;
        used[filament_id] = true;
        sanitized_ids.emplace_back(filament_id);
    }

    for (unsigned int filament_id = 1; filament_id <= total_filaments; ++filament_id) {
        if (!used[filament_id])
            sanitized_ids.emplace_back(filament_id);
    }

    return sanitized_ids;
}

GLCanvas3D::LayersEditing::~LayersEditing()
{
    if (m_z_texture_id != 0) {
        glsafe(::glDeleteTextures(1, &m_z_texture_id));
        m_z_texture_id = 0;
    }
    delete m_slicing_parameters;
}

const float GLCanvas3D::LayersEditing::THICKNESS_BAR_WIDTH = 70.0f;

void GLCanvas3D::LayersEditing::init()
{
    glsafe(::glGenTextures(1, (GLuint*)&m_z_texture_id));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_z_texture_id));
    // GL_CLAMP is gone from core profiles (GL_INVALID_ENUM); upstream uses GL_CLAMP_TO_EDGE as well.
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST));
    glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
}

void GLCanvas3D::LayersEditing::set_config(const DynamicPrintConfig* config)
{
    m_config = config;
    delete m_slicing_parameters;
    m_slicing_parameters = nullptr;
    m_layers_texture.valid = false;
    m_layer_height_profile.clear();
}

void GLCanvas3D::LayersEditing::select_object(const Model& model, int object_id)
{
    const ModelObject* model_object_new = (object_id >= 0) ? model.objects[object_id] : nullptr;
    // Maximum height of an object changes when the object gets rotated or scaled.
    // Changing maximum height of an object will invalidate the layer heigth editing profile.
    // m_model_object->bounding_box() is cached, therefore it is cheap even if this method is called frequently.
    const float new_max_z = (model_object_new == nullptr) ? 0.0f : static_cast<float>(model_object_new->max_z());

    if (m_model_object != model_object_new || this->last_object_id != object_id || m_object_max_z != new_max_z ||
        (model_object_new != nullptr && m_model_object->id() != model_object_new->id())) {
        m_layer_height_profile.clear();
        delete m_slicing_parameters;
        m_slicing_parameters = nullptr;
        m_layers_texture.valid = false;
        this->last_object_id = object_id;
        m_model_object = model_object_new;
        m_object_max_z = new_max_z;
    }
}

bool GLCanvas3D::LayersEditing::is_allowed() const
{
    return wxGetApp().get_shader("variable_layer_height") != nullptr && m_z_texture_id > 0;
}

bool GLCanvas3D::LayersEditing::is_enabled() const
{
    return m_enabled;
}

void GLCanvas3D::LayersEditing::set_enabled(bool enabled)
{
    m_enabled = is_allowed() && enabled;
}

float GLCanvas3D::LayersEditing::s_overlay_window_width;

void GLCanvas3D::LayersEditing::show_tooltip_information(const GLCanvas3D& canvas, std::map<wxString, wxString> captions_texts, float x, float y)
{
    ImTextureID normal_id = canvas.get_gizmos_manager().get_icon_texture_id(GLGizmosManager::MENU_ICON_NAME::IC_TOOLBAR_TOOLTIP);
    ImTextureID hover_id = canvas.get_gizmos_manager().get_icon_texture_id(GLGizmosManager::MENU_ICON_NAME::IC_TOOLBAR_TOOLTIP_HOVER);

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    float caption_max = 0.f;
    for (auto caption_text : captions_texts) {
        caption_max = std::max(imgui.calc_text_size(caption_text.first).x, caption_max);
    }
    caption_max += GImGui->Style.WindowPadding.x + imgui.scaled(1);

	float  scale       = canvas.get_scale();
    ImVec2 button_size = ImVec2(25 * scale, 25 * scale); // ORCA: Use exact resolution will prevent blur on icon
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0, 0}); // ORCA: Dont add padding
    ImGui::ImageButton3(normal_id, hover_id, button_size);

    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip2(ImVec2(x, y));
        auto draw_text_with_caption = [this, &caption_max, &imgui](const wxString& caption, const wxString& text) {
            imgui.text_colored(ImGuiWrapper::COL_ACTIVE, caption);
            ImGui::SameLine(caption_max);
            imgui.text_colored(ImGuiWrapper::COL_WINDOW_BG, text);
        };

        for (const auto& caption_text : captions_texts) draw_text_with_caption(caption_text.first, caption_text.second);

        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar(2);
}

void GLCanvas3D::LayersEditing::render_variable_layer_height_dialog(const GLCanvas3D& canvas) {
    if (!m_enabled)
        return;

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    const Size& cnv_size = canvas.get_canvas_size();
    float left_pos = canvas.m_main_toolbar.get_item("layersediting")->render_left_pos;
    const float x = (1 + left_pos) * cnv_size.get_width() / 2;
    imgui.set_next_window_pos(x, canvas.get_toolbars_top() + canvas.m_main_toolbar.get_height(), ImGuiCond_Always, 0.0f, 0.0f);

    imgui.push_toolbar_style(canvas.get_scale());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * canvas.get_scale(), 4.0f * canvas.get_scale()));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * canvas.get_scale(), 10.0f * canvas.get_scale()));
    imgui.begin(_L("Variable layer height"), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
    const float sliders_width = imgui.scaled(7.0f);
    const float input_box_width = 1.5 * imgui.get_slider_icon_size().x;

    if (imgui.button(_L("Adaptive")))
        wxPostEvent((wxEvtHandler*)canvas.get_wxglcanvas(), Event<float>(EVT_GLCANVAS_ADAPTIVE_LAYER_HEIGHT_PROFILE, m_adaptive_quality));
    ImGui::SameLine();
    static float text_align = ImGui::GetCursorPosX();
    ImGui::AlignTextToFramePadding();
    text_align = std::max(text_align, ImGui::GetCursorPosX());
    ImGui::SetCursorPosX(text_align);
    imgui.text(_L("Quality / Speed"));
    if (ImGui::IsItemHovered()) {
        //ImGui::BeginTooltip();
        //ImGui::TextUnformatted(_L("Higher print quality versus higher print speed.").ToUTF8());
        //ImGui::EndTooltip();
    }
    ImGui::SameLine();
    static float slider_align = ImGui::GetCursorPosX();
    ImGui::PushItemWidth(sliders_width);
    m_adaptive_quality = std::clamp(m_adaptive_quality, 0.0f, 1.f);
    slider_align = std::max(slider_align, ImGui::GetCursorPosX());
    ImGui::SetCursorPosX(slider_align);
    imgui.bbl_slider_float_style("##adaptive_slider", &m_adaptive_quality, 0.0f, 1.f, "%.2f");
    ImGui::SameLine();
    static float input_align = ImGui::GetCursorPosX();
    ImGui::PushItemWidth(input_box_width);
    input_align = std::max(input_align, ImGui::GetCursorPosX());
    ImGui::SetCursorPosX(input_align);
    ImGui::BBLDragFloat("##adaptive_input", &m_adaptive_quality, 0.05f, 0.0f, 0.0f, "%.2f");

    if (imgui.button(_L("Smooth")))
        wxPostEvent((wxEvtHandler*)canvas.get_wxglcanvas(), HeightProfileSmoothEvent(EVT_GLCANVAS_SMOOTH_LAYER_HEIGHT_PROFILE, m_smooth_params));
    ImGui::SameLine();
    text_align = std::max(text_align, ImGui::GetCursorPosX());
    ImGui::SetCursorPosX(text_align);
    ImGui::AlignTextToFramePadding();
    imgui.text(_L("Radius"));
    ImGui::SameLine();
    slider_align = std::max(slider_align, ImGui::GetCursorPosX());
    ImGui::SetCursorPosX(slider_align);
    ImGui::PushItemWidth(sliders_width);
    int radius = (int)m_smooth_params.radius;
    int v_min = 1, v_max = 10;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(238 / 255.0f, 238 / 255.0f, 238 / 255.0f, 0.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(238 / 255.0f, 238 / 255.0f, 238 / 255.0f, 0.00f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.81f, 0.81f, 0.81f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.00f, 0.59f, 0.53f, 1.00f));
    if(ImGui::BBLSliderScalar("##radius_slider", ImGuiDataType_S32, &radius, &v_min, &v_max)){
        radius = std::clamp(radius, 1, 10);
        m_smooth_params.radius = (unsigned int)radius;
    }
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar();
    ImGui::SameLine();
    input_align = std::max(input_align, ImGui::GetCursorPosX());
    ImGui::SetCursorPosX(input_align);
    ImGui::PushItemWidth(input_box_width);
    ImGui::PushStyleColor(ImGuiCol_BorderActive, ImVec4(0.00f, 0.59f, 0.53f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.00f, 0.59f, 0.53f, 0.00f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.00f, 0.59f, 0.53f, 0.00f));
    ImGui::BBLDragScalar("##radius_input", ImGuiDataType_S32, &radius, 1, &v_min, &v_max);
    ImGui::PopStyleColor(3);

    imgui.bbl_checkbox("##keep_min", m_smooth_params.keep_min);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    imgui.text(_L("Keep min"));

    ImGui::Separator();

    float get_cur_y = ImGui::GetContentRegionMax().y + ImGui::GetFrameHeight() + canvas.get_toolbars_top() + canvas.m_main_toolbar.get_height();
    std::map<wxString, wxString> captions_texts = {
        {_L("Left mouse button") + ":" , _L("Add detail")},
        {_L("Right mouse button") + ":", _L("Remove detail")},
        {_L("Shift+") + _L("Left mouse button") + ":", _L("Reset to base")},
        {_L("Shift+") + _L("Right mouse button") + ":", _L("Smoothing")},
        {_L("Mouse wheel:"), _L("Increase/decrease edit area")}
    };
    show_tooltip_information(canvas, captions_texts, x, get_cur_y);
    ImGui::SameLine();
    if (imgui.button(_L("Reset")))
        wxPostEvent((wxEvtHandler*)canvas.get_wxglcanvas(), SimpleEvent(EVT_GLCANVAS_RESET_LAYER_HEIGHT_PROFILE));

    // Mixed color sublayer P2 (Bambu Studio GLCanvas3D.cpp:484): an object with mixed color sublayers (Ratio rows)
    // splits each of its variable layers by the mix, so very thin layers give very thin passes.
    if (m_model_object != nullptr && wxGetApp().preset_bundle != nullptr) {
        const PresetBundle &bundle = *wxGetApp().preset_bundle;
        if (MixedSublayerUi::object_uses_ratio_rows(*m_model_object, bundle.mixed_filaments, bundle.filament_presets.size(),
                                                    MixedSublayerUi::process_defaults(bundle))) {
            ImGui::Separator();
            const float wrap = std::max(ImGui::GetWindowContentRegionMax().x - ImGui::GetCursorPosX(), imgui.scaled(10.f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImGuiWrapper::COL_ORANGE_LIGHT);
            imgui.text_wrapped(_L("Mixed color sublayer is on for this object. With variable layer height each pass is a share of "
                                  "a thinner or thicker layer, which may affect print quality."),
                               wrap);
            ImGui::PopStyleColor();
        }
    }

    GLCanvas3D::LayersEditing::s_overlay_window_width = ImGui::GetWindowSize().x;
    imgui.end();
    ImGui::PopStyleVar(2);
    imgui.pop_toolbar_style();
}

void GLCanvas3D::LayersEditing::render_overlay(const GLCanvas3D& canvas)
{
    render_variable_layer_height_dialog(canvas);
    render_active_object_annotations(canvas);
    render_profile(canvas);
}

float GLCanvas3D::LayersEditing::get_cursor_z_relative(const GLCanvas3D& canvas)
{
    const Vec2d mouse_pos = canvas.get_local_mouse_position();
    const Rect& rect = get_bar_rect_screen(canvas);
    float x = (float)mouse_pos.x();
    float y = (float)mouse_pos.y();
    float t = rect.get_top();
    float b = rect.get_bottom();

    return (rect.get_left() <= x && x <= rect.get_right() && t <= y && y <= b) ?
        // Inside the bar.
        (b - y - 1.0f) / (b - t - 1.0f) :
        // Outside the bar.
        -1000.0f;
}

bool GLCanvas3D::LayersEditing::bar_rect_contains(const GLCanvas3D& canvas, float x, float y)
{
    const Rect& rect = get_bar_rect_screen(canvas);
    return rect.get_left() <= x && x <= rect.get_right() && rect.get_top() <= y && y <= rect.get_bottom();
}

Rect GLCanvas3D::LayersEditing::get_bar_rect_screen(const GLCanvas3D& canvas)
{
    const Size& cnv_size = canvas.get_canvas_size();
    float w = canvas.get_free_right();
    float h = (float)cnv_size.get_height();

    return { w - thickness_bar_width(canvas), 0.0f, w, h };
}

bool GLCanvas3D::LayersEditing::is_initialized() const
{
    return wxGetApp().get_shader("variable_layer_height") != nullptr;
}

std::string GLCanvas3D::LayersEditing::get_tooltip(const GLCanvas3D& canvas) const
{
    std::string ret;
    if (m_enabled && m_layer_height_profile.size() >= 4) {
        float z = get_cursor_z_relative(canvas);
        if (z != -1000.0f) {
            z *= m_object_max_z;

            float h = 0.0f;
            for (size_t i = m_layer_height_profile.size() - 2; i >= 2; i -= 2) {
                const float zi = static_cast<float>(m_layer_height_profile[i]);
                const float zi_1 = static_cast<float>(m_layer_height_profile[i - 2]);
                if (zi_1 <= z && z <= zi) {
                    float dz = zi - zi_1;
                    h = (dz != 0.0f) ? static_cast<float>(lerp(m_layer_height_profile[i - 1], m_layer_height_profile[i + 1], (z - zi_1) / dz)) :
                        static_cast<float>(m_layer_height_profile[i + 1]);
                    break;
                }
            }
            if (h > 0.0f)
                ret = wxString::Format("%.3f",h).ToStdString();
        }
    }
    return ret;
}

// The bar is drawn at the view's right end, and moved from there to where get_bar_rect_screen() has it.
static Transform3d bar_shift(const GLCanvas3D& canvas)
{
    const float width = float(canvas.get_canvas_size().get_width());
    return Geometry::translation_transform(2. * double(canvas.get_free_right() - width) / double(width) * Vec3d::UnitX());
}

void GLCanvas3D::LayersEditing::render_active_object_annotations(const GLCanvas3D& canvas)
{
    if (!m_enabled)
        return;

    const Size cnv_size = canvas.get_canvas_size();
    const float cnv_width  = (float)cnv_size.get_width();
    const float cnv_height = (float)cnv_size.get_height();
    if (cnv_width == 0.0f || cnv_height == 0.0f)
        return;

    const float cnv_inv_width = 1.0f / cnv_width;

    GLShaderProgram* shader = wxGetApp().get_shader("variable_layer_height");
    if (shader == nullptr)
        return;

    shader->start_using();

    shader->set_uniform("z_to_texture_row", float(m_layers_texture.cells - 1) / (float(m_layers_texture.width) * m_object_max_z));
    shader->set_uniform("z_texture_row_to_normalized", 1.0f / (float)m_layers_texture.height);
    shader->set_uniform("z_cursor", m_object_max_z * this->get_cursor_z_relative(canvas));
    shader->set_uniform("z_cursor_band_width", band_width);
    shader->set_uniform("object_max_z", m_object_max_z);
    shader->set_uniform("view_model_matrix", bar_shift(canvas));
    shader->set_uniform("projection_matrix", Transform3d::Identity());
    shader->set_uniform("view_normal_matrix", (Matrix3d)Matrix3d::Identity());

    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_z_texture_id));

    // Render the color bar
    if (!m_profile.background.is_initialized() || m_profile.old_canvas_width != cnv_width) {
        m_profile.old_canvas_width = cnv_width;
        m_profile.background.reset();

        GLModel::Geometry init_data;
        init_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3N3T2 };
        init_data.reserve_vertices(4);
        init_data.reserve_indices(6);

        // vertices
        const float l = 1.0f - 2.0f * THICKNESS_BAR_WIDTH * cnv_inv_width;
        const float r = 1.0f;
        const float t = 1.0f;
        const float b = -1.0f;
        init_data.add_vertex(Vec3f(l, b, 0.0f), Vec3f::UnitZ(), Vec2f(0.0f, 0.0f));
        init_data.add_vertex(Vec3f(r, b, 0.0f), Vec3f::UnitZ(), Vec2f(1.0f, 0.0f));
        init_data.add_vertex(Vec3f(r, t, 0.0f), Vec3f::UnitZ(), Vec2f(1.0f, 1.0f));
        init_data.add_vertex(Vec3f(l, t, 0.0f), Vec3f::UnitZ(), Vec2f(0.0f, 1.0f));

        // indices
        init_data.add_triangle(0, 1, 2);
        init_data.add_triangle(2, 3, 0);

        m_profile.background.init_from(std::move(init_data));
    }

    m_profile.background.render();

    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));

    shader->stop_using();
}

void GLCanvas3D::LayersEditing::render_profile(const GLCanvas3D& canvas)
{
    if (!m_enabled)
        return;

    //FIXME show some kind of legend.

    if (!m_slicing_parameters)
        return;

    const Size cnv_size = canvas.get_canvas_size();
    const float cnv_width  = (float)cnv_size.get_width();
    const float cnv_height = (float)cnv_size.get_height();
    if (cnv_width == 0.0f || cnv_height == 0.0f)
        return;

    // Make the vertical bar a bit wider so the layer height curve does not touch the edge of the bar region.
    const float scale_x = THICKNESS_BAR_WIDTH / float(1.12 * m_slicing_parameters->max_layer_height);
    const float scale_y = cnv_height / m_object_max_z;

    const float cnv_inv_width  = 1.0f / cnv_width;
    const float cnv_inv_height = 1.0f / cnv_height;

    // Baseline
    if (!m_profile.baseline.is_initialized() || m_profile.old_layer_height_profile != m_layer_height_profile) {
        m_profile.baseline.reset();

        GLModel::Geometry init_data;
        init_data.format = { GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P2};
        init_data.color = ColorRGBA::BLACK();
        init_data.reserve_vertices(2);
        init_data.reserve_indices(2);

        // vertices
        const float axis_x = 2.0f * ((cnv_width - THICKNESS_BAR_WIDTH + float(m_slicing_parameters->layer_height) * scale_x) * cnv_inv_width - 0.5f);
        init_data.add_vertex(Vec2f(axis_x, -1.0f));
        init_data.add_vertex(Vec2f(axis_x, 1.0f));

        // indices
        init_data.add_line(0, 1);

        m_profile.baseline.init_from(std::move(init_data));
    }

    if (!m_profile.profile.is_initialized() || m_profile.old_layer_height_profile != m_layer_height_profile) {
        m_profile.old_layer_height_profile = m_layer_height_profile;
        m_profile.profile.reset();

        GLModel::Geometry init_data;
        init_data.format = { GLModel::Geometry::EPrimitiveType::LineStrip, GLModel::Geometry::EVertexLayout::P2 };
        init_data.color = ColorRGBA::BLUE();
        init_data.reserve_vertices(m_layer_height_profile.size() / 2);
        init_data.reserve_indices(m_layer_height_profile.size() / 2);

        // vertices + indices
        for (unsigned int i = 0; i < (unsigned int)m_layer_height_profile.size(); i += 2) {
            init_data.add_vertex(Vec2f(2.0f * ((cnv_width - THICKNESS_BAR_WIDTH + float(m_layer_height_profile[i + 1]) * scale_x) * cnv_inv_width - 0.5f),
                                       2.0f * (float(m_layer_height_profile[i]) * scale_y * cnv_inv_height - 0.5)));
            init_data.add_index(i / 2);
        }

        m_profile.profile.init_from(std::move(init_data));
    }

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader != nullptr) {
        shader->start_using();
        shader->set_uniform("view_model_matrix", bar_shift(canvas));
        shader->set_uniform("projection_matrix", Transform3d::Identity());
        m_profile.baseline.render();
        m_profile.profile.render();
        shader->stop_using();
    }
}

void GLCanvas3D::LayersEditing::render_volumes(const GLCanvas3D& canvas, const GLVolumeCollection& volumes)
{
    assert(this->is_allowed());
    assert(this->last_object_id != -1);

    GLShaderProgram* current_shader = wxGetApp().get_current_shader();
    ScopeGuard guard([current_shader]() { if (current_shader != nullptr) current_shader->start_using(); });
    if (current_shader != nullptr)
        current_shader->stop_using();

    GLShaderProgram* shader = wxGetApp().get_shader("variable_layer_height");
    if (shader == nullptr)
        return;

    shader->start_using();

    generate_layer_height_texture();

    // Uniforms were resolved, go ahead using the layer editing shader.
    shader->set_uniform("z_to_texture_row", float(m_layers_texture.cells - 1) / (float(m_layers_texture.width) * float(m_object_max_z)));
    shader->set_uniform("z_texture_row_to_normalized", 1.0f / float(m_layers_texture.height));
    shader->set_uniform("z_cursor", float(m_object_max_z) * float(this->get_cursor_z_relative(canvas)));
    shader->set_uniform("z_cursor_band_width", float(this->band_width));

    const Camera& camera = wxGetApp().plater()->get_camera();
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());

    // Initialize the layer height texture mapping.
    const GLsizei w = (GLsizei)m_layers_texture.width;
    const GLsizei h = (GLsizei)m_layers_texture.height;
    const GLsizei half_w = w / 2;
    const GLsizei half_h = h / 2;
    glsafe(::glPixelStorei(GL_UNPACK_ALIGNMENT, 1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_z_texture_id));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0));
    glsafe(::glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, half_w, half_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0));
    glsafe(::glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, m_layers_texture.data.data()));
    glsafe(::glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, half_w, half_h, GL_RGBA, GL_UNSIGNED_BYTE, m_layers_texture.data.data() + m_layers_texture.width * m_layers_texture.height * 4));
    for (GLVolume* glvolume : volumes.volumes) {
        // Render the object using the layer editing shader and texture.
        if (!glvolume->is_active || glvolume->composite_id.object_id != this->last_object_id || glvolume->is_modifier)
            continue;

        shader->set_uniform("volume_world_matrix", glvolume->world_matrix());
        shader->set_uniform("object_max_z", 0.0f);
        const Transform3d& view_matrix = camera.get_view_matrix();
        const Transform3d model_matrix = glvolume->world_matrix();
        shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
        const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) * model_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
        shader->set_uniform("view_normal_matrix", view_normal_matrix);

        glvolume->render();
    }
    // Revert back to the previous shader.
    glBindTexture(GL_TEXTURE_2D, 0);
}

void GLCanvas3D::LayersEditing::adjust_layer_height_profile()
{
    this->update_slicing_parameters();
    PrintObject::update_layer_height_profile(*m_model_object, *m_slicing_parameters, m_layer_height_profile);
    Slic3r::adjust_layer_height_profile(*m_model_object, *m_slicing_parameters, m_layer_height_profile, this->last_z, this->strength, this->band_width, this->last_action);
    m_layers_texture.valid = false;
}

void GLCanvas3D::LayersEditing::reset_layer_height_profile(GLCanvas3D & canvas)
{
    const_cast<ModelObject*>(m_model_object)->layer_height_profile.clear();
    m_layer_height_profile.clear();
    m_layers_texture.valid = false;
    canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    wxGetApp().obj_list()->update_info_items(last_object_id);
}

void GLCanvas3D::LayersEditing::adaptive_layer_height_profile(GLCanvas3D & canvas, float quality_factor)
{
    this->update_slicing_parameters();
    m_layer_height_profile = layer_height_profile_adaptive(*m_slicing_parameters, *m_model_object, quality_factor);
    const_cast<ModelObject*>(m_model_object)->layer_height_profile.set(m_layer_height_profile);
    m_layers_texture.valid = false;
    canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    wxGetApp().obj_list()->update_info_items(last_object_id);
}

void GLCanvas3D::LayersEditing::smooth_layer_height_profile(GLCanvas3D & canvas, const HeightProfileSmoothingParams & smoothing_params)
{
    this->update_slicing_parameters();
    m_layer_height_profile = smooth_height_profile(m_layer_height_profile, *m_slicing_parameters, smoothing_params);
    const_cast<ModelObject*>(m_model_object)->layer_height_profile.set(m_layer_height_profile);
    m_layers_texture.valid = false;
    canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    wxGetApp().obj_list()->update_info_items(last_object_id);
}

void GLCanvas3D::LayersEditing::generate_layer_height_texture()
{
    this->update_slicing_parameters();
    // Always try to update the layer height profile.
    bool update = !m_layers_texture.valid;
    if (PrintObject::update_layer_height_profile(*m_model_object, *m_slicing_parameters, m_layer_height_profile)) {
        // Initialized to the default value.
        update = true;
    }
    // Update if the layer height profile was changed, or when the texture is not valid.
    if (!update && !m_layers_texture.data.empty() && m_layers_texture.cells > 0)
        // Texture is valid, don't update.
        return;

    if (m_layers_texture.data.empty()) {
        m_layers_texture.width = 1024;
        m_layers_texture.height = 1024;
        m_layers_texture.levels = 2;
        m_layers_texture.data.assign(m_layers_texture.width * m_layers_texture.height * 5, 0);
    }

    bool level_of_detail_2nd_level = true;
    m_layers_texture.cells = Slic3r::generate_layer_height_texture(
        *m_slicing_parameters,
        Slic3r::generate_object_layers(*m_slicing_parameters, m_layer_height_profile, false),
        m_layers_texture.data.data(), m_layers_texture.height, m_layers_texture.width, level_of_detail_2nd_level);
    m_layers_texture.valid = true;
}

void GLCanvas3D::LayersEditing::accept_changes(GLCanvas3D & canvas)
{
    if (last_object_id >= 0) {
        wxGetApp().plater()->take_snapshot("Variable layer height - Manual edit");
        const_cast<ModelObject*>(m_model_object)->layer_height_profile.set(m_layer_height_profile);
        canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
        wxGetApp().obj_list()->update_info_items(last_object_id);
    }
}

void GLCanvas3D::LayersEditing::update_slicing_parameters()
{
    if (m_slicing_parameters == nullptr) {
        m_slicing_parameters = new SlicingParameters();
        *m_slicing_parameters = PrintObject::slicing_parameters(*m_config, *m_model_object, m_object_max_z, m_shrinkage_compensation);
    }

}

float GLCanvas3D::LayersEditing::thickness_bar_width(const GLCanvas3D & canvas)
{
    return
#if ENABLE_RETINA_GL
        canvas.get_canvas_size().get_scale_factor()
#else
        canvas.get_wxglcanvas()->GetContentScaleFactor()
#endif
        * THICKNESS_BAR_WIDTH;
}

const Point GLCanvas3D::Mouse::Drag::Invalid_2D_Point(INT_MAX, INT_MAX);
const Vec3d GLCanvas3D::Mouse::Drag::Invalid_3D_Point(DBL_MAX, DBL_MAX, DBL_MAX);
const int GLCanvas3D::Mouse::Drag::MoveThresholdPx = 5;

GLCanvas3D::Mouse::Drag::Drag()
    : start_position_2D(Invalid_2D_Point)
    , start_position_3D(Invalid_3D_Point)
    , move_volume_idx(-1)
    , move_requires_threshold(false)
    , move_start_threshold_position_2D(Invalid_2D_Point)
{
}

GLCanvas3D::Mouse::Mouse()
    : dragging(false)
    , position(DBL_MAX, DBL_MAX)
    , ignore_left_up(false)
    , ignore_right_up(false)
{
}

void GLCanvas3D::Labels::render(const std::vector<const ModelInstance*>& sorted_instances) const
{
    if (!m_enabled || !is_shown() || m_canvas.get_gizmos_manager().is_running())
        return;

    const Camera& camera = wxGetApp().plater()->get_camera();
    const Model* model = m_canvas.get_model();
    if (model == nullptr)
        return;

    Transform3d world_to_eye = camera.get_view_matrix();
    Transform3d world_to_screen = camera.get_projection_matrix() * world_to_eye;
    const std::array<int, 4>& viewport = camera.get_viewport();

    struct Owner
    {
        int obj_idx;
        int inst_idx;
        size_t model_instance_id;
        BoundingBoxf3 world_box;
        double eye_center_z;
        std::string title;
        std::string label;
        std::string print_order;
        bool selected;
    };

    // collect owners world bounding boxes and data from volumes
    std::vector<Owner> owners;
    const GLVolumeCollection& volumes = m_canvas.get_volumes();
    PartPlate* cur_plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    for (const GLVolume* volume : volumes.volumes) {
        int obj_idx = volume->object_idx();
        if (0 <= obj_idx && obj_idx < (int)model->objects.size()) {
            int inst_idx = volume->instance_idx();
            //only show current plate's label
            if (!cur_plate->contain_instance(obj_idx, inst_idx))
                continue;
            std::vector<Owner>::iterator it = std::find_if(owners.begin(), owners.end(), [obj_idx, inst_idx](const Owner& owner) {
                return (owner.obj_idx == obj_idx) && (owner.inst_idx == inst_idx);
                });
            if (it != owners.end()) {
                it->world_box.merge(volume->transformed_bounding_box());
                it->selected &= volume->selected;
            } else {
                const ModelObject* model_object = model->objects[obj_idx];
                Owner owner;
                owner.obj_idx = obj_idx;
                owner.inst_idx = inst_idx;
                owner.model_instance_id = model_object->instances[inst_idx]->id().id;
                owner.world_box = volume->transformed_bounding_box();
                owner.title = "object" + std::to_string(obj_idx) + "_inst##" + std::to_string(inst_idx);
                owner.label = model_object->name;
                if (model_object->instances.size() > 1)
                    owner.label += " (" + std::to_string(inst_idx + 1) + ")";
                owner.selected = volume->selected;
                owners.emplace_back(owner);
            }
        }
    }

    // updates print order strings
    if (sorted_instances.size() > 0) {
        for (size_t i = 0; i < sorted_instances.size(); ++i) {
            size_t id = sorted_instances[i]->id().id;
            std::vector<Owner>::iterator it = std::find_if(owners.begin(), owners.end(), [id](const Owner& owner) {
                return owner.model_instance_id == id;
                });
            if (it != owners.end())
                //it->print_order = std::string((_(L("Sequence"))).ToUTF8()) + "#: " + std::to_string(i + 1);
                it->print_order = std::string((_(L("Sequence"))).ToUTF8()) + "#: " + std::to_string(sorted_instances[i]->arrange_order);
        }
    }

    // calculate eye bounding boxes center zs
    for (Owner& owner : owners) {
        owner.eye_center_z = (world_to_eye * owner.world_box.center())(2);
    }

    // sort owners by center eye zs and selection
    std::sort(owners.begin(), owners.end(), [](const Owner& owner1, const Owner& owner2) {
        if (!owner1.selected && owner2.selected)
            return true;
        else if (owner1.selected && !owner2.selected)
            return false;
        else
            return (owner1.eye_center_z < owner2.eye_center_z);
        });

    ImGuiWrapper& imgui = *wxGetApp().imgui();

    // render info windows
    for (const Owner& owner : owners) {
        Vec3d screen_box_center = world_to_screen * owner.world_box.center();
        float x = 0.0f;
        float y = 0.0f;
        if (camera.get_type() == Camera::EType::Perspective) {
            // world_to_screen is an affine transform and leaves out the division by w, which in perspective is
            // how far in front of the eye the point is. 0.001 stood in for it: right for a point 1000 in front
            // of the eye, where the camera's target is by default, and for no other, so a label slid off its
            // object the nearer or further the object was than the target.
            const double w = -owner.eye_center_z;
            if (w <= 0.0)
                continue; // behind the eye
            x = (0.5f + 0.5f * (float)(screen_box_center(0) / w)) * viewport[2];
            y = (0.5f - 0.5f * (float)(screen_box_center(1) / w)) * viewport[3];
        } else {
            x = (0.5f + 0.5f * (float)screen_box_center(0)) * viewport[2];
            y = (0.5f - 0.5f * (float)screen_box_center(1)) * viewport[3];
        }

        if (x < 0.0f || viewport[2] < x || y < 0.0f || viewport[3] < y)
            continue;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, owner.selected ? 3.0f : 1.5f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_Border, owner.selected ? ImVec4(0.757f, 0.404f, 0.216f, 1.0f) : ImVec4(0.75f, 0.75f, 0.75f, 1.0f));
        imgui.set_next_window_pos(x, y, ImGuiCond_Always, 0.5f, 0.5f);
        imgui.begin(owner.title, ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        float win_w = ImGui::GetWindowWidth();
        ImGui::AlignTextToFramePadding();
        imgui.text(owner.label);

        if (!owner.print_order.empty()) {
            ImGui::Separator();
            float po_len = imgui.calc_text_size(owner.print_order).x;
            ImGui::SetCursorPosX(0.5f * (win_w - po_len));
            ImGui::AlignTextToFramePadding();
            imgui.text(owner.print_order);
        }

        // force re-render while the windows gets to its final size (it takes several frames)
        if (ImGui::GetWindowContentRegionWidth() + 2.0f * ImGui::GetStyle().WindowPadding.x != ImGui::CalcWindowNextAutoFitSize(ImGui::GetCurrentWindow()).x)
            imgui.set_requires_extra_frame();

        imgui.end();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }
}

// Orca #16291: center of mass markers -------------------------------------------------------------

// The sums a solid adds to a marker.
static GCodeProcessorResult::ObjectMass::Sum mass_sum(const MassProperties& solid)
{
    return { solid.mass, solid.volume, solid.mass * solid.center,
             solid.mass * (solid.spread.diagonal() + solid.center.cwiseProduct(solid.center)) };
}

// On screen, of the plates, the objects, the supports and the bodies, each smaller than the one before, so that markers at
// one place still show.
static constexpr std::array<double, 4> marker_radii{ 9., 7., 6., 5. };

// As the canvas toolbar scales for the display's DPI.
static double marker_scale(const GLCanvas3D& canvas)
{
    double scale = canvas.get_scale();
#ifdef WIN32
    scale *= double(get_dpi_for_window(wxGetApp().GetTopWindow())) / double(DPI_DEFAULT);
#endif // WIN32
    return scale;
}

GLCanvas3D::CenterOfMass::Markers GLCanvas3D::CenterOfMass::model_markers(const GLCanvas3D& canvas)
{
    Markers markers;
    if (canvas.get_model() == nullptr)
        return markers;

    struct Instance
    {
        Transform3d                   trafo;
        std::vector<const GLVolume*> volumes;
    };
    std::map<int, std::map<int, Instance>> objects;
    const ModelObjectPtrs&                 model_objects = canvas.get_model()->objects;
    for (const GLVolume* volume : canvas.get_volumes().volumes) {
        const int obj_idx = volume->object_idx();
        const int vol_idx = volume->volume_idx();
        // Edge: objects hidden through the per-object view mode (inactive volumes) get no marker either.
        if (!volume->is_active || volume->is_wipe_tower || obj_idx < 0 || obj_idx >= int(model_objects.size()) || vol_idx < 0 ||
            vol_idx >= int(model_objects[obj_idx]->volumes.size()))
            continue;
        Instance& instance = objects[obj_idx][volume->instance_idx()];
        instance.trafo     = volume->get_instance_transformation().get_matrix();
        instance.volumes.emplace_back(volume);
    }

    // From the filament presets, as the plater config holds the values of the last filament edited only.
    const PresetBundle& preset_bundle = *wxGetApp().preset_bundle;
    std::vector<double> filament_densities;
    for (const std::string& name : preset_bundle.filament_presets) {
        const Preset* preset = preset_bundle.filaments.find_preset(name, true);
        filament_densities.emplace_back(preset != nullptr ? preset->config.opt_float("filament_density", 0) : 0.);
    }
    const auto density = [&filament_densities](const ModelVolume& volume) {
        const size_t filament = size_t(std::max(1, volume.extruder_id()));
        const double density  = filament <= filament_densities.size() ? filament_densities[filament - 1] : 0.;
        return density > 0. ? density : double(DEFAULT_FILAMENT_DENSITY);
    };

    // One per plate, of the instances on it.
    PartPlateList&                   plate_list = wxGetApp().plater()->get_partplate_list();
    std::map<int, Marker>            plates;
    std::map<size_t, MassProperties> meshes;
    std::map<size_t, Bodies>         bodies;
    for (const auto& [obj_idx, instances] : objects) {
        const ModelObject& object = *model_objects[obj_idx];
        // An assembly is sliced, so that its overlapping parts are united and its negative volumes cut away, in the
        // order of its volumes, as the later one prints where two overlap.
        std::vector<const GLVolume*> volumes = instances.begin()->second.volumes;
        std::sort(volumes.begin(), volumes.end(), [](const GLVolume* l, const GLVolume* r) { return l->volume_idx() < r->volume_idx(); });
        std::vector<MeshInPlace>    solids;
        std::vector<double>         densities;
        std::vector<MeshInPlace>    negatives;
        std::vector<Bodies::Volume> sliced;
        for (const GLVolume* volume : volumes) {
            const ModelVolume& model_volume = *object.volumes[volume->volume_idx()];
            if (!model_volume.is_model_part() && !model_volume.is_negative_volume())
                continue;
            const Transform3d trafo = volume->get_volume_transformation().get_matrix();
            if (model_volume.is_model_part()) {
                solids.emplace_back(&model_volume.mesh().its, trafo);
                densities.emplace_back(density(model_volume));
            } else
                negatives.emplace_back(&model_volume.mesh().its, trafo);
            sliced.push_back({ model_volume.id().id, model_volume.is_negative_volume(), model_volume.is_model_part() ? densities.back() : 0., trafo });
        }
        const std::vector<SolidBody>* assembly = nullptr;
        if (solids.size() > 1 || (!solids.empty() && !negatives.empty())) {
            // Coarser while a part is dragged.
            const size_t slabs  = canvas.is_dragging() ? 100 : 500;
            const auto   cached = m_bodies.find(object.id().id);
            const bool   valid  = cached != m_bodies.end() && cached->second.slabs >= slabs && cached->second.volumes == sliced;
            Bodies&      entry  = bodies[object.id().id];
            entry               = valid ? std::move(cached->second) : Bodies{ std::move(sliced), slabs, solid_bodies(solids, densities, negatives, slabs) };
            assembly            = &entry.bodies;
        }

        for (const auto& [inst_idx, instance] : instances) {
            // The box of its parts, which the object's size shows.
            Marker object_marker;
            object_marker.assembly = assembly != nullptr;
            for (const GLVolume* volume : instance.volumes)
                if (object.volumes[volume->volume_idx()]->is_model_part())
                    object_marker.box.merge(volume->transformed_convex_hull_bounding_box());
            if (assembly != nullptr) {
                std::vector<Marker> parts;
                for (const SolidBody& body : *assembly)
                    if (body.mass > 0.) {
                        parts.push_back({ mass_sum(body.transformed(instance.trafo)), body.bounding_box(instance.trafo) });
                        object_marker.sum.add(parts.back().sum);
                    }
                if (parts.size() > 1)
                    append(markers[mkBody], std::move(parts));
            } else
                for (const GLVolume* volume : instance.volumes) {
                    // The parts the object info's volume sums.
                    const ModelVolume& model_volume = *object.volumes[volume->volume_idx()];
                    if (!model_volume.is_model_part())
                        continue;
                    const auto [it, inserted] = meshes.try_emplace(model_volume.id().id);
                    if (inserted) {
                        const auto cached = m_meshes.find(it->first);
                        it->second        = cached != m_meshes.end() ? cached->second : its_mass_properties(model_volume.mesh().its);
                    }
                    MassProperties part = it->second.transformed(volume->world_matrix());
                    part.mass *= density(model_volume);
                    object_marker.sum.add(mass_sum(part));
                }
            if (object_marker.sum.mass > 0.) {
                if (const int plate = plate_list.find_instance(obj_idx, inst_idx); plate >= 0) {
                    plates[plate].sum.add(object_marker.sum);
                    plates[plate].box.merge(object_marker.box);
                }
                markers[mkObject].emplace_back(std::move(object_marker));
            }
        }
    }
    m_meshes = std::move(meshes);
    m_bodies = std::move(bodies);
    for (auto& [plate, marker] : plates)
        markers[mkPlate].emplace_back(std::move(marker));
    return markers;
}

void GLCanvas3D::CenterOfMass::render(GLCanvas3D& canvas)
{
    m_drawn = {};
    const bool preview = canvas.m_canvas_type == ECanvasType::CanvasPreview;
    // The other gizmos work on the surface the marker would cover.
    const GLGizmosManager::EType gizmo = canvas.get_gizmos_manager().get_current_type();
    if (!wxGetApp().show_center_of_mass() ||
        !(canvas.m_canvas_type == ECanvasType::CanvasView3D || (preview && canvas.m_render_preview)) ||
        (gizmo != GLGizmosManager::Undefined && gizmo != GLGizmosManager::Move && gizmo != GLGizmosManager::Rotate &&
         gizmo != GLGizmosManager::Scale && gizmo != GLGizmosManager::Flatten))
        return;
    GLShaderProgram* shader = wxGetApp().get_shader("gouraud_light");
    if (shader == nullptr)
        return;

    // Preview adds markers for what is printed up to the top layer shown.
    if (preview) {
        GCodeViewer& gcode_viewer = canvas.get_gcode_viewer();
        m_top_layer               = size_t(gcode_viewer.get_layers_z_range()[1]);
        const auto add = [this](const GCodeProcessorResult::ObjectMass& mass, MarkerKind kind) {
            if (const Sum total = mass.total(); total.mass > 0.)
                m_drawn[0][kind].push_back({ total, mass.box, mass.assembly });
            if (!mass.printed_up_to_layer.empty())
                if (const Sum& sum = mass.printed_up_to_layer[std::min(m_top_layer, mass.printed_up_to_layer.size() - 1)]; sum.mass > 0.)
                    m_drawn[1][kind].push_back({ sum, mass.box, mass.assembly });
        };
        add(gcode_viewer.get_plate_mass(), mkPlate);
        for (const GCodeProcessorResult::ObjectMass& object : gcode_viewer.get_object_masses())
            add(object, mkObject);
        for (const GCodeProcessorResult::ObjectMass& body : gcode_viewer.get_body_masses())
            add(body, mkBody);
        for (const GCodeProcessorResult::ObjectMass& support : gcode_viewer.get_support_masses())
            add(support, mkSupport);
    } else
        m_drawn[0] = model_markers(canvas);
    if (std::all_of(m_drawn.begin(), m_drawn.end(),
                    [](const Markers& markers) { return std::all_of(markers.begin(), markers.end(), [](const auto& kind) { return kind.empty(); }); }))
        return;

    if (!m_octants[0].is_initialized()) {
        // A resolution divisible by 4 puts every triangle within one octant.
        const GLModel::Geometry          sphere = smooth_sphere(32, 1.f);
        std::array<GLModel::Geometry, 2> octants;
        for (size_t i = 0; i + 2 < sphere.indices_count(); i += 3) {
            const std::array<unsigned int, 3> ids = { sphere.extract_index(i), sphere.extract_index(i + 1), sphere.extract_index(i + 2) };
            const Vec3f c = sphere.extract_position_3(ids[0]) + sphere.extract_position_3(ids[1]) + sphere.extract_position_3(ids[2]);
            GLModel::Geometry& octant = octants[c.x() * c.y() * c.z() > 0.f ? 0 : 1];
            for (const unsigned int id : ids)
                octant.add_vertex(sphere.extract_position_3(id), sphere.extract_normal_3(id));
            const auto n = (unsigned int)octant.vertices_count();
            octant.add_triangle(n - 3, n - 2, n - 1);
        }
        for (size_t i = 0; i < octants.size(); ++i)
            m_octants[i].init_from(std::move(octants[i]));
    }

    const Camera&      camera      = wxGetApp().plater()->get_camera();
    const Transform3d& view_matrix = camera.get_view_matrix();
    const double       scale       = marker_scale(canvas) * camera.get_inv_zoom();

    // Seen through the object it lies in; culling keeps the sphere's far half behind its near one.
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_CULL_FACE));
    shader->start_using();
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    shader->set_uniform("view_normal_matrix", (Matrix3d)view_matrix.matrix().block(0, 0, 3, 3));
    shader->set_uniform("emission_factor", 0.1f);
    const std::array<std::array<ColorRGBA, 2>, mkCount> colors = { {
        { ColorRGBA(0.1f, 0.1f, 0.1f, 1.f), ColorRGBA::WHITE() },
        { ColorRGBA(0x5A / 255.f, 0x9B / 255.f, 0xD4 / 255.f, 1.f), ColorRGBA::WHITE() },
        { ColorRGBA(0.f, 0.6f, 0.f, 1.f), ColorRGBA(0.1f, 0.1f, 0.1f, 1.f) },
        { ColorRGBA(0.7f, 0.f, 0.f, 1.f), ColorRGBA::YELLOW() },
    } };
    const auto draw = [&](const Markers& markers, float alpha) {
        for (size_t kind = 0; kind < mkCount; ++kind)
            for (const Marker& marker : markers[kind]) {
                shader->set_uniform("view_model_matrix", view_matrix * Geometry::translation_transform(marker.center()) *
                                                             Geometry::scale_transform(marker_radii[kind] * scale));
                for (size_t i = 0; i < m_octants.size(); ++i) {
                    ColorRGBA color = colors[kind][i];
                    color.a(alpha);
                    m_octants[i].set_color(color);
                    m_octants[i].render();
                }
            }
    };
    // Preview fades the finished parts' markers under those of what is printed so far.
    // Edge: blending switched on for that fade (and put back after), rather than relying on the state left by earlier passes.
    const bool blend_was_enabled = ::glIsEnabled(GL_BLEND) == GL_TRUE;
    if (preview && !blend_was_enabled) {
        glsafe(::glEnable(GL_BLEND));
        glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
    }
    draw(m_drawn[0], preview ? 0.4f : 1.f);
    draw(m_drawn[1], 1.f);
    shader->stop_using();
    if (preview && !blend_was_enabled)
        glsafe(::glDisable(GL_BLEND));
    glsafe(::glEnable(GL_DEPTH_TEST));
}

bool GLCanvas3D::CenterOfMass::on_left_down(GLCanvas3D& canvas, const Vec2d& mouse)
{
    const bool    shown  = m_picked.has_value();
    const Camera& camera = wxGetApp().plater()->get_camera();
    const double  scale  = marker_scale(canvas) * camera.get_inv_zoom();
    m_picked.reset();
    // In the order they cover each other: what is printed so far over the finished print, smaller kinds over larger ones.
    for (size_t set = m_drawn.size(); set-- > 0 && !m_picked;)
        for (size_t kind = mkCount; kind-- > 0 && !m_picked;)
            for (size_t index = 0; index < m_drawn[set][kind].size(); ++index) {
                const Vec3d              center = m_drawn[set][kind][index].center();
                const std::vector<Vec3d> ends   = { center, center + marker_radii[kind] * scale * camera.get_dir_right() };
                const Points             screen = CameraUtils::project(camera, ends);
                if ((screen[0].cast<double>() - mouse).norm() <= (screen[1] - screen[0]).cast<double>().norm()) {
                    m_picked = Pick{ set, kind, index, m_drawn[set][kind].size() };
                    break;
                }
            }
    if (shown || m_picked) {
        canvas.set_as_dirty();
        canvas.request_extra_frame();
    }
    return m_picked.has_value();
}

void GLCanvas3D::CenterOfMass::render_details(GLCanvas3D& canvas)
{
    if (!m_picked)
        return;
    const Pick&                pick    = *m_picked;
    const std::vector<Marker>& markers = m_drawn[pick.set][pick.kind];
    // Gone with the markers, or with what it stood for.
    if (markers.size() != pick.count) {
        m_picked.reset();
        return;
    }
    const Marker& marker = markers[pick.index];
    const Sum&    sum    = marker.sum;
    const Vec3d   center = marker.center();
    // About the axes through the center, from how far the mass spreads along the two others.
    const Vec3d spread  = (sum.second / sum.mass - center.cwiseProduct(center)).cwiseMax(0.);
    const Vec3d inertia = sum.mass * Vec3d(spread.y() + spread.z(), spread.x() + spread.z(), spread.x() + spread.y());

    // Beside the marker.
    const Point   screen = CameraUtils::project(wxGetApp().plater()->get_camera(), center);
    ImGuiWrapper& imgui  = *wxGetApp().imgui();
    imgui.set_next_window_pos(float(screen.x() + 2. * marker_radii[pick.kind] * marker_scale(canvas)), float(screen.y()), ImGuiCond_Always, 0.f, 0.5f);
    const std::string title = pick.kind == mkPlate   ? _u8L("Plate center of mass") :
                              pick.kind == mkBody    ? _u8L("Part center of mass") :
                              pick.kind == mkSupport ? _u8L("Support center of mass") :
                              marker.assembly        ? _u8L("Assembly center of mass") :
                                                       _u8L("Object center of mass");
    bool open = true;
    imgui.begin(title + "###center_of_mass", &open,
                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    if (ImGui::IsWindowAppearing())
        imgui.set_requires_extra_frame();
    if (canvas.get_canvas_type() == ECanvasType::CanvasPreview)
        imgui.text(pick.set == 0 ? _u8L("Finished print") : (boost::format(_u8L("Printed up to layer %1%")) % (m_top_layer + 1)).str());
    // Masses are in mg, volumes in mm3.
    const auto xyz = [](const Vec3d& v, const char* format, const std::string& unit) {
        return (boost::format(format) % v.x() % v.y() % v.z()).str() + " " + unit;
    };
    if (ImGui::BeginTable("##center_of_mass_details", 2)) {
        const auto row = [](const std::string& label, const std::string& value) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            // Edge: the grey caption colour of the object manipulation panel (Orca's COL_ORCA is not in EdgeSlicer).
            ImGuiWrapper::text_colored(ImGuiWrapper::COL_ACTIVE, label);
            ImGui::TableSetColumnIndex(1);
            ImGuiWrapper::text(value);
        };
        row(_u8L("Weight"), (boost::format("%.2f g") % (sum.mass / 1000.)).str());
        row(_u8L("Volume"), (boost::format(u8"%.2f cm³") % (sum.volume / 1000.)).str());
        if (marker.box.defined) {
            row(_u8L("Center in bounding box"), xyz(center - marker.box.min, "X: %.2f, Y: %.2f, Z: %.2f", _u8L("mm")));
            row(_u8L("Bounding box size"), xyz(marker.box.size(), "X: %.2f, Y: %.2f, Z: %.2f", _u8L("mm")));
        }
        row(_u8L("Moment of inertia"), xyz(inertia / 1000., "X: %.0f, Y: %.0f, Z: %.0f", u8"g·mm²"));
        ImGui::EndTable();
    }
    imgui.end();
    if (!open) {
        m_picked.reset();
        canvas.set_as_dirty();
        canvas.request_extra_frame();
    }
}

void GLCanvas3D::Tooltip::set_text(const std::string& text)
{
    // If the mouse is inside an ImGUI dialog, then the tooltip is suppressed.
    m_text = m_in_imgui ? std::string() : text;
}

void GLCanvas3D::Tooltip::render(const Vec2d& mouse_position, GLCanvas3D& canvas)
{
    static ImVec2 size(0.0f, 0.0f);

    auto validate_position = [](const Vec2d& position, const GLCanvas3D& canvas, const ImVec2& wnd_size) {
        const Size cnv_size = canvas.get_canvas_size();
        const float x = std::clamp((float)position.x(), 0.0f, (float)cnv_size.get_width() - wnd_size.x);
        const float y = std::clamp((float)position.y() + 16.0f, 0.0f, (float)cnv_size.get_height() - wnd_size.y);
        return Vec2f(x, y);
    };

    if (m_text.empty()) {
        m_start_time = std::chrono::steady_clock::now();
        return;
    }

    // draw the tooltip as hidden until the delay is expired
    // use a value of alpha slightly different from 0.0f because newer imgui does not calculate properly the window size if alpha == 0.0f
    const float alpha = (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_start_time).count() < 500) ? 0.01f : 1.0f;

    const Vec2f position = validate_position(mouse_position, canvas, size);

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    imgui.set_next_window_pos(position.x(), position.y(), ImGuiCond_Always, 0.0f, 0.0f);

    imgui.begin(wxString("canvas_tooltip"), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::TextUnformatted(m_text.c_str());

    // force re-render while the windows gets to its final size (it may take several frames) or while hidden
#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    if (alpha < 1.0f || ImGui::GetWindowContentRegionWidth() + 2.0f * ImGui::GetStyle().WindowPadding.x != ImGui::CalcWindowNextAutoFitSize(ImGui::GetCurrentWindow()).x)
        imgui.set_requires_extra_frame();
#else
    if (alpha < 1.0f || ImGui::GetWindowContentRegionWidth() + 2.0f * ImGui::GetStyle().WindowPadding.x != ImGui::CalcWindowNextAutoFitSize(ImGui::GetCurrentWindow()).x)
        canvas.request_extra_frame();
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT

    size = ImGui::GetWindowSize();

    imgui.end();
    ImGui::PopStyleVar(2);
}

//BBS: add height limit logic
void GLCanvas3D::SequentialPrintClearance::set_polygons(const Polygons& polygons, const std::vector<std::pair<Polygon, float>>& height_polygons)
{
    //BBS: add height limit logic
    m_height_limit.reset();
    m_perimeter.reset();
    m_fill.reset();
    if (!polygons.empty()) {
        if (m_render_fill) {
            GLModel::Geometry fill_data;
            fill_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };
            fill_data.color  = { 0.8f, 0.8f, 1.0f, 0.5f };

            // vertices + indices
            const ExPolygons polygons_union = union_ex(polygons);
            unsigned int vertices_counter = 0;
            for (const ExPolygon& poly : polygons_union) {
                const std::vector<Vec3d> triangulation = triangulate_expolygon_3d(poly);
                fill_data.reserve_vertices(fill_data.vertices_count() + triangulation.size());
                fill_data.reserve_indices(fill_data.indices_count() + triangulation.size());
                for (const Vec3d& v : triangulation) {
                    fill_data.add_vertex((Vec3f)(v.cast<float>() + 0.0125f * Vec3f::UnitZ())); // add a small positive z to avoid z-fighting
                    ++vertices_counter;
                    if (vertices_counter % 3 == 0)
                        fill_data.add_triangle(vertices_counter - 3, vertices_counter - 2, vertices_counter - 1);
                }
            }

            m_fill.init_from(std::move(fill_data));
        }

        m_perimeter.init_from(polygons, 0.025f); // add a small positive z to avoid z-fighting
    }

    //BBS: add the height limit compute logic
    if (!height_polygons.empty()) {
        GLModel::Geometry height_fill_data;
        height_fill_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };
        height_fill_data.color  = {0.8f, 0.8f, 1.0f, 0.5f};

        // vertices + indices
        unsigned int vertices_counter = 0;
        for (const auto &poly : height_polygons) {
            ExPolygon                ex_poly(poly.first);
            const std::vector<Vec3d> height_triangulation = triangulate_expolygon_3d(ex_poly);
            for (const Vec3d &v : height_triangulation) {
                Vec3f point{(float) v.x(), (float) v.y(), poly.second};
                height_fill_data.add_vertex(point);
                ++vertices_counter;
                if (vertices_counter % 3 == 0)
                    height_fill_data.add_triangle(vertices_counter - 3, vertices_counter - 2, vertices_counter - 1);
            }
        }

        m_height_limit.init_from(std::move(height_fill_data));
    }
}

void GLCanvas3D::SequentialPrintClearance::render()
{
    const ColorRGBA FILL_COLOR = { 0.7f, 0.7f, 1.0f, 0.5f };
    const ColorRGBA NO_FILL_COLOR = { 0.75f, 0.75f, 0.75f, 0.75f };

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return;

    shader->start_using();

    const Camera& camera = wxGetApp().plater()->get_camera();
    shader->set_uniform("view_model_matrix", camera.get_view_matrix());
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    m_perimeter.set_color(m_render_fill ? FILL_COLOR : NO_FILL_COLOR);
    m_perimeter.render();
    m_fill.render();
    //BBS: add height limit
    m_height_limit.set_color(m_render_fill ? FILL_COLOR : NO_FILL_COLOR);
    m_height_limit.render();

    glsafe(::glDisable(GL_BLEND));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glDisable(GL_DEPTH_TEST));

    shader->stop_using();
}

wxDEFINE_EVENT(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_OBJECT_SELECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_PLATE_NAME_CHANGE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_PLATE_SELECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RIGHT_CLICK, RBtnEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_PLATE_RIGHT_CLICK, RBtnPlateEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_REMOVE_OBJECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ARRANGE, SimpleEvent);
//BBS: add arrange and orient event
wxDEFINE_EVENT(EVT_GLCANVAS_ARRANGE_PARTPLATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ORIENT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ORIENT_PARTPLATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_SELECT_CURR_PLATE_ALL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_SELECT_ALL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_QUESTION_MARK, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_INCREASE_INSTANCES, Event<int>);
wxDEFINE_EVENT(EVT_GLCANVAS_INSTANCE_MOVED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_INSTANCE_ROTATED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_INSTANCE_SCALED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_FORCE_UPDATE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ENABLE_ACTION_BUTTONS, Event<bool>);
wxDEFINE_EVENT(EVT_GLCANVAS_UPDATE_GEOMETRY, Vec3dsEvent<2>);
wxDEFINE_EVENT(EVT_GLCANVAS_MOUSE_DRAGGING_STARTED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_UPDATE_BED_SHAPE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_TAB, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RESETGIZMOS, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_MOVE_SLIDERS, wxKeyEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_EDIT_COLOR_CHANGE, wxKeyEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_JUMP_TO, wxKeyEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_UNDO, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_REDO, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_SWITCH_TO_OBJECT, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_SWITCH_TO_GLOBAL, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_COLLAPSE_SIDEBAR, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RELOAD_FROM_DISK, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RENDER_TIMER, wxTimerEvent/*RenderTimerEvent*/);
wxDEFINE_EVENT(EVT_GLCANVAS_TOOLBAR_HIGHLIGHTER_TIMER, wxTimerEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_GIZMO_HIGHLIGHTER_TIMER, wxTimerEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_UPDATE, SimpleEvent);
wxDEFINE_EVENT(EVT_CUSTOMEVT_TICKSCHANGED, wxCommandEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_RESET_LAYER_HEIGHT_PROFILE, SimpleEvent);
wxDEFINE_EVENT(EVT_GLCANVAS_ADAPTIVE_LAYER_HEIGHT_PROFILE, Event<float>);
wxDEFINE_EVENT(EVT_GLCANVAS_SMOOTH_LAYER_HEIGHT_PROFILE, HeightProfileSmoothEvent);

const double GLCanvas3D::DefaultCameraZoomToBoxMarginFactor = 1.25;
const double GLCanvas3D::DefaultCameraZoomToBedMarginFactor = 2.00;
const double GLCanvas3D::DefaultCameraZoomToPlateMarginFactor = 1.25;
// Main-thread only: _render_frame never runs off it, so no atomic is needed.
int GLCanvas3D::s_frames_in_progress = 0;

void GLCanvas3D::load_arrange_settings()
{
    // Orca #15425: each key must match what _render_arrange_menu writes, which appends a per-mode
    // postfix to the base name. The sequential-print keys used to be read as
    // "min_object_distance_seq_print_fff" / "enable_rotation_seq_print", which nothing writes.
    auto load_float = [](const char *key, float &out) {
        // The menu writes these with float_to_string_decimal_point, so parse them back
        // the same way rather than with anything locale-dependent.
        std::string value  = wxGetApp().app_config->get("arrange", key);
        size_t      parsed = 0;
        double      number = string_to_double_decimal_point(value, &parsed);
        if (parsed > 0)
            out = float(number);
    };
    auto load_bool = [](const char *key, bool &out) {
        std::string value = wxGetApp().app_config->get("arrange", key);
        if (!value.empty())
            out = (value == "1" || value == "true");
    };

    load_float("min_object_distance_fff",           m_arrange_settings_fff.distance);
    load_float("min_object_distance_fff_seq_print", m_arrange_settings_fff_seq_print.distance);
    load_float("min_object_distance_sla",           m_arrange_settings_sla.distance);

    load_bool("enable_rotation_fff",           m_arrange_settings_fff.enable_rotation);
    load_bool("enable_rotation_fff_seq_print", m_arrange_settings_fff_seq_print.enable_rotation);
    load_bool("enable_rotation_sla",           m_arrange_settings_sla.enable_rotation);

    // These two keys carry no postfix, so the one stored value covers both FFF modes.
    load_bool("allow_multi_materials_on_same_plate", m_arrange_settings_fff.allow_multi_materials_on_same_plate);
    load_bool("allow_multi_materials_on_same_plate", m_arrange_settings_fff_seq_print.allow_multi_materials_on_same_plate);
    load_bool("avoid_extrusion_cali_region",         m_arrange_settings_fff.avoid_extrusion_cali_region);
    load_bool("avoid_extrusion_cali_region",         m_arrange_settings_fff_seq_print.avoid_extrusion_cali_region);
    load_bool("avoid_nozzle_reach_zones",            m_arrange_settings_fff.avoid_nozzle_reach_zones);
    load_bool("avoid_nozzle_reach_zones",            m_arrange_settings_fff_seq_print.avoid_nozzle_reach_zones);

    //BBS: add specific arrange settings
    m_arrange_settings_fff_seq_print.is_seq_print = true;
}

GLCanvas3D::ArrangeSettings& GLCanvas3D::get_arrange_settings()
{
    PrinterTechnology ptech = current_printer_technology();

    auto* ptr = &m_arrange_settings_fff;

    if (ptech == ptSLA) {
        ptr = &m_arrange_settings_sla;
    }
    else if (ptech == ptFFF) {
        if (wxGetApp().global_print_sequence() == PrintSequence::ByObject)
            ptr = &m_arrange_settings_fff_seq_print;
        else
            ptr = &m_arrange_settings_fff;
    }

    return *ptr;
}

std::string GLCanvas3D::align_to_y_axis_key(bool by_object) const
{
    const char *mode = current_printer_technology() == ptSLA ? "_sla" : by_object ? "_fff_seq_print" : "_fff";
    return arrangement::align_to_y_config_key(arrangement::is_bed_slinger(wxGetApp().preset_bundle->printers.get_edited_preset().config), mode);
}

arrangement::AlignToY GLCanvas3D::align_to_y_axis(bool by_object, bool auto_rotate) const
{
    std::optional<bool> choice;
    const std::string   stored = wxGetApp().app_config->get("arrange", align_to_y_axis_key(by_object));
    if (!stored.empty())
        choice = stored == "1" || stored == "true";
    return arrangement::resolve_align_to_y(choice, arrangement::is_bed_slinger(wxGetApp().preset_bundle->printers.get_edited_preset().config),
                                           by_object, auto_rotate);
}

int GLCanvas3D::GetHoverId()
{
    if (m_hover_plate_idxs.size() == 0) {
        return -1; }
    return m_hover_plate_idxs.front();

}

PrinterTechnology GLCanvas3D::current_printer_technology() const {
    return m_process->current_printer_technology();
}

GLCanvas3D::GLCanvas3D(wxGLCanvas* canvas, Bed3D &bed)
    : m_canvas(canvas)
    , m_context(nullptr)
    , m_bed(bed)
#if ENABLE_RETINA_GL
    , m_retina_helper(nullptr)
#endif
    , m_in_render(false)
    , m_main_toolbar(GLToolbar::Normal, "Main")
    , m_separator_toolbar(GLToolbar::Normal, "Separator")
    , m_assemble_view_toolbar(GLToolbar::Normal, "Assembly_View")
    , m_return_toolbar()
    , m_canvas_type(ECanvasType::CanvasView3D)
    , m_gizmos(*this)
    , m_use_clipping_planes(false)
    , m_sidebar_field("")
    , m_extra_frame_requested(false)
    , m_config(nullptr)
    , m_process(nullptr)
    , m_model(nullptr)
    , m_dirty(true)
    , m_initialized(false)
    , m_apply_zoom_to_volumes_filter(false)
    , m_picking_enabled(false)
    , m_moving_enabled(false)
    , m_dynamic_background_enabled(false)
    , m_multisample_allowed(false)
    , m_moving(false)
    , m_tab_down(false)
    , m_camera_movement(false)
    , m_cursor_type(Standard)
    , m_color_by("volume")
    , m_reload_delayed(false)
    , m_render_sla_auxiliaries(true)
    , m_labels(*this)
    , m_slope(m_volumes)
{
    if (m_canvas != nullptr) {
        m_timer.SetOwner(m_canvas);
        m_render_timer.SetOwner(m_canvas);
#if ENABLE_RETINA_GL
        m_retina_helper.reset(new RetinaHelper(canvas));
#endif // ENABLE_RETINA_GL
    }
    m_timer_set_color.Bind(wxEVT_TIMER, &GLCanvas3D::on_set_color_timer, this);
    load_arrange_settings();

    m_selection.set_volumes(&m_volumes.volumes);

    m_frame_profiler = std::make_unique<FrameProfiler>();

    m_assembly_view_desc["object_selection_caption"] = _L("Left mouse button");
    m_assembly_view_desc["object_selection"]         = _L("object selection");
    // FIXME: maybe should be using GUI::shortkey_alt_prefix() or equivalent?
    m_assembly_view_desc["part_selection_caption"]   = _L("Alt+") + _L("Left mouse button");
    m_assembly_view_desc["part_selection"]           = _L("part selection");
    m_assembly_view_desc["number_key_caption"]       = "1~16 " + _L("number keys");
    m_assembly_view_desc["number_key"]       = _L("number keys can quickly change the color of objects");
}

GLCanvas3D::~GLCanvas3D()
{
    const bool hasSelectionHighlightResources =
        m_selectionHighlightResources.fullResolutionMaskFramebuffer != 0 ||
        m_selectionHighlightResources.fullResolutionMaskTexture != 0 ||
        m_selectionHighlightResources.maskFramebuffer != 0 ||
        m_selectionHighlightResources.maskTexture != 0 ||
        m_selectionHighlightResources.edgeBlurPingPongFramebuffer != 0 ||
        m_selectionHighlightResources.edgeBlurPingPongTexture != 0 ||
        m_selectionHighlightResources.edgeFramebuffer != 0 ||
        m_selectionHighlightResources.edgeTexture != 0 ||
        m_selectionHighlightResources.glowBlurPingPongFramebuffer != 0 ||
        m_selectionHighlightResources.glowBlurPingPongTexture != 0 ||
        m_selectionHighlightResources.glowFramebuffer != 0 ||
        m_selectionHighlightResources.glowTexture != 0;
    if ((hasSelectionHighlightResources || m_frame_profiler) && m_canvas != nullptr && _set_current()) {
        if (hasSelectionHighlightResources)
            ReleaseSelectionHighlightResources();
        if (m_frame_profiler)
            m_frame_profiler->reset();
    }
    if ((m_fxaa_texture_id != 0 || m_ssao_color_texture_id != 0 || m_ssao_depth_texture_id != 0 || m_plate_shadow_mask.is_initialized() ||
         m_shadow_map_texture_id != 0 || m_shadow_map_fbo != 0) &&
        m_canvas != nullptr && _set_current()) {
        if (m_fxaa_texture_id != 0) {
            glsafe(::glDeleteTextures(1, &m_fxaa_texture_id));
            m_fxaa_texture_id = 0;
        }
        // Orca #13704
        if (m_ssao_color_texture_id != 0) {
            glsafe(::glDeleteTextures(1, &m_ssao_color_texture_id));
            m_ssao_color_texture_id = 0;
        }
        if (m_ssao_depth_texture_id != 0) {
            glsafe(::glDeleteTextures(1, &m_ssao_depth_texture_id));
            m_ssao_depth_texture_id = 0;
        }
        m_plate_shadow_mask.reset();
        // Orca #14702
        if (m_shadow_map_texture_id != 0) {
            glsafe(::glDeleteTextures(1, &m_shadow_map_texture_id));
            m_shadow_map_texture_id = 0;
        }
        if (m_shadow_map_fbo != 0) {
            glsafe(::glDeleteFramebuffers(1, &m_shadow_map_fbo));
            m_shadow_map_fbo = 0;
        }
    }
    m_plate_shadow_mask_key.clear();

    reset_volumes(ResetVolumesMode::CanvasDestruction);

    m_sel_plate_toolbar.del_all_item();
    m_sel_plate_toolbar.del_stats_item();
}

void GLCanvas3D::post_event(wxEvent &&event)
{
    event.SetEventObject(m_canvas);
    wxPostEvent(m_canvas, event);
}

bool GLCanvas3D::init()
{
    if (m_initialized)
        return true;

    if (m_canvas == nullptr || m_context == nullptr)
        return false;

    // init dark mode status
    on_change_color_mode(wxGetApp().dark_mode(), false);

    BOOST_LOG_TRIVIAL(info) <<__FUNCTION__<< " enter";
    glsafe(::glClearColor(1.0f, 1.0f, 1.0f, 1.0f));
    glsafe(::glClearDepth(1.0f));

    glsafe(::glDepthFunc(GL_LESS));

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    if (m_multisample_allowed)
        glsafe(::glEnable(GL_MULTISAMPLE));

    m_selectionFramebufferAvailable = OpenGLManager::are_framebuffers_supported();

    if (!m_selectionFramebufferAvailable)
    {
        BOOST_LOG_TRIVIAL(info) << "Selection highlight framebuffer path is unavailable";
    }

    GLint stencilBits = 0;
    if (OpenGLManager::get_gl_info().is_core_profile())
        // GL_STENCIL_BITS is gone from core profiles; ask the default framebuffer instead.
        glsafe(::glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_STENCIL, GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE, &stencilBits));
    else
        glsafe(::glGetIntegerv(GL_STENCIL_BITS, &stencilBits));
    m_stencilFallbackAvailable = stencilBits > 0;
    if (stencilBits < 8)
    {
        BOOST_LOG_TRIVIAL(warning) << "Default framebuffer provides " << stencilBits
                                   << " stencil bits; 8 bits were requested";
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": before m_layers_editing init";
    if (m_main_toolbar.is_enabled())
        m_layers_editing.init();

    BOOST_LOG_TRIVIAL(info) <<__FUNCTION__<< ": before gizmo init";
    if (m_gizmos.is_enabled() && !m_gizmos.init())
        std::cout << "Unable to initialize gizmos: please, check that all the required textures are available" << std::endl;

    BOOST_LOG_TRIVIAL(info) <<__FUNCTION__<< ": before _init_toolbars";
    if (!_init_toolbars())
        return false;

    BOOST_LOG_TRIVIAL(info) <<__FUNCTION__<< ": finish _init_toolbars";
    if (m_selection.is_enabled() && !m_selection.init())
        return false;

    BOOST_LOG_TRIVIAL(info) <<__FUNCTION__<< ": finish m_selection";

#if ENABLE_IMGUI_STYLE_EDITOR
    //BBS load render color for style editor
    GLVolume::load_render_colors();
    PartPlate::load_render_colors();
    GLGizmoBase::load_render_colors();
    GLCanvas3D::load_render_colors();
    Bed3D::load_render_colors();
#endif
    //if (!wxGetApp().is_gl_version_greater_or_equal_to(3, 0))
    //    wxGetApp().plater()->enable_wireframe(false);
    m_initialized = true;

    return true;
}

float GLCanvas3D::GetSelectionHighlightPixelScale() const
{
    // Framebuffer pixels per logical pixel. display_em_unit() is 10 at 100 % display scaling on
    // Windows/Linux; on macOS the Retina factor carries the scaling instead.
    float scale = static_cast<float>(wxGetApp().display_em_unit()) / 10.0f;
#if ENABLE_RETINA_GL
    if (m_retina_helper != nullptr)
        scale = std::max(scale, m_retina_helper->get_scale_factor());
#endif
    if (!std::isfinite(scale))
        scale = 1.0f;
    return std::clamp(scale, 1.0f, 4.0f);
}

float GLCanvas3D::GetSelectionMaskScale() const
{
    return std::max(SELECTION_MASK_MIN_SCALE, SELECTION_MASK_SCALE / GetSelectionHighlightPixelScale());
}

GLCanvas3D::SelectionHighlightStyle GLCanvas3D::ReadSelectionHighlightStyle() const
{
    SelectionHighlightStyle style;
    style.pixelScale = GetSelectionHighlightPixelScale();
    const AppConfig* config = wxGetApp().app_config;
    if (config == nullptr)
        return style;

    const SelectionHighlightKind kind = parse_selection_highlight_kind(config->get("selection_highlight_style"));
    style.thin = kind == SelectionHighlightKind::Thin;
    style.none = kind == SelectionHighlightKind::None;
    float strengthPercent = 100.0f;
    const std::string strength = config->get("selection_glow_strength");
    if (!strength.empty())
    {
        try
        {
            strengthPercent = std::stof(strength);
        }
        catch (...)
        {
            strengthPercent = 100.0f;
        }
    }
    if (!std::isfinite(strengthPercent))
        strengthPercent = 100.0f;
    strengthPercent = std::clamp(strengthPercent, 0.0f, SELECTION_GLOW_STRENGTH_MAX_PERCENT);
    style.glowIntensity = (style.thin || style.none) ? 0.0f : SELECTION_GLOW_INTENSITY * strengthPercent / 100.0f;
    return style;
}

GLCanvas3D::ESelectionHighlightMode GLCanvas3D::ResolveSelectionHighlightMode()
{
    const bool highlightEnabled = m_picking_enabled && !m_selection.is_empty();
    if (!highlightEnabled)
        return ESelectionHighlightMode::Disabled;

    // Read once per frame: the Mask and Composite passes below must agree on the style.
    m_selectionHighlightStyle = ReadSelectionHighlightStyle();

    GLShaderProgram* const maskShader = wxGetApp().get_shader("selection_mask");
    GLShaderProgram* const compositeShader = wxGetApp().get_shader("selection_composite");
    GLShaderProgram* const edgeShader = wxGetApp().get_shader("selection_edge");
    GLShaderProgram* const downsampleShader = wxGetApp().get_shader("selection_area_downsample");
    GLShaderProgram* const gaussianShader = wxGetApp().get_shader("selection_gaussian");
    if (m_selectionFramebufferAvailable && maskShader != nullptr && compositeShader != nullptr && edgeShader != nullptr &&
        downsampleShader != nullptr && gaussianShader != nullptr && RenderSelectionHighlightMask())
    {
        return ESelectionHighlightMode::UnifiedFramebuffer;
    }

    // The stencil fallback only draws an outline, so "No outline" has nothing to draw there.
    if (maskShader != nullptr && m_stencilFallbackAvailable && !m_selectionHighlightStyle.none)
        return ESelectionHighlightMode::StencilFallback;

    return ESelectionHighlightMode::Disabled;
}

bool GLCanvas3D::EnsureSelectionHighlightResources(const Size& canvasSize)
{
    if (canvasSize.get_width() <= 0 || canvasSize.get_height() <= 0)
        return false;

    if (!m_selectionFramebufferAvailable)
        return false;

    const unsigned int canvasWidth = static_cast<unsigned int>(canvasSize.get_width());
    const unsigned int canvasHeight = static_cast<unsigned int>(canvasSize.get_height());
    const float maskScale = GetSelectionMaskScale();
    const unsigned int width = std::max(1U, static_cast<unsigned int>(std::ceil(canvasWidth * maskScale)));
    const unsigned int height = std::max(1U, static_cast<unsigned int>(std::ceil(canvasHeight * maskScale)));
    const unsigned int glowWidth = std::max(1U, static_cast<unsigned int>(std::ceil(width * SELECTION_GLOW_SCALE)));
    const unsigned int glowHeight = std::max(1U, static_cast<unsigned int>(std::ceil(height * SELECTION_GLOW_SCALE)));
    const SelectionHighlightResources& resources = m_selectionHighlightResources;
    const bool resourcesReady = resources.fullResolutionMaskFramebuffer != 0 &&
                                resources.fullResolutionMaskTexture != 0 &&
                                resources.maskFramebuffer != 0 && resources.maskTexture != 0 &&
                                resources.edgeBlurPingPongFramebuffer != 0 && resources.edgeBlurPingPongTexture != 0 &&
                                resources.edgeFramebuffer != 0 && resources.edgeTexture != 0 &&
                                resources.glowBlurPingPongFramebuffer != 0 && resources.glowBlurPingPongTexture != 0 &&
                                resources.glowFramebuffer != 0 && resources.glowTexture != 0;
    if (resourcesReady && resources.fullResolutionWidth == canvasWidth &&
        resources.fullResolutionHeight == canvasHeight && resources.width == width && resources.height == height)
        return true;

    const OpenGLManager::EFramebufferType framebufferType = OpenGLManager::get_framebuffers_type();
    GLint previousDrawFramebuffer = 0;
    GLint previousReadFramebuffer = 0;
    GLint previousExtFramebuffer = 0;
    GLint previousTexture = 0;
    glsafe(::glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture));
    if (framebufferType == OpenGLManager::EFramebufferType::Arb)
    {
        glsafe(::glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer));
        glsafe(::glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer));
    }
    else if (framebufferType == OpenGLManager::EFramebufferType::Ext)
        glsafe(::glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &previousExtFramebuffer));
    else
    {
        m_selectionFramebufferAvailable = false;
        return false;
    }

    ReleaseSelectionHighlightResources();

    const bool framebufferComplete =
        CreateSelectionHighlightFramebuffer(framebufferType, canvasWidth, canvasHeight,
                                            m_selectionHighlightResources.fullResolutionMaskFramebuffer,
                                            m_selectionHighlightResources.fullResolutionMaskTexture) &&
        CreateSelectionHighlightFramebuffer(framebufferType, width, height,
                                            m_selectionHighlightResources.maskFramebuffer,
                                            m_selectionHighlightResources.maskTexture) &&
        CreateSelectionHighlightFramebuffer(framebufferType, width, height,
                                            m_selectionHighlightResources.edgeBlurPingPongFramebuffer,
                                            m_selectionHighlightResources.edgeBlurPingPongTexture) &&
        CreateSelectionHighlightFramebuffer(framebufferType, width, height,
                                            m_selectionHighlightResources.edgeFramebuffer,
                                            m_selectionHighlightResources.edgeTexture) &&
        CreateSelectionHighlightFramebuffer(framebufferType, glowWidth, glowHeight,
                                            m_selectionHighlightResources.glowBlurPingPongFramebuffer,
                                            m_selectionHighlightResources.glowBlurPingPongTexture) &&
        CreateSelectionHighlightFramebuffer(framebufferType, glowWidth, glowHeight,
                                            m_selectionHighlightResources.glowFramebuffer,
                                            m_selectionHighlightResources.glowTexture);

    glsafe(::glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTexture)));
    if (framebufferType == OpenGLManager::EFramebufferType::Arb)
    {
        glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previousDrawFramebuffer)));
        glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previousReadFramebuffer)));
    }
    else
        glsafe(::glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, static_cast<GLuint>(previousExtFramebuffer)));

    if (!framebufferComplete)
    {
        ReleaseSelectionHighlightResources();
        m_selectionFramebufferAvailable = false;
        BOOST_LOG_TRIVIAL(warning) << "Unable to create complete selection highlight framebuffers";
        return false;
    }

    m_selectionHighlightResources.fullResolutionWidth = canvasWidth;
    m_selectionHighlightResources.fullResolutionHeight = canvasHeight;
    m_selectionHighlightResources.width = width;
    m_selectionHighlightResources.height = height;
    return true;
}

bool GLCanvas3D::RenderSelectionHighlightMask()
{
    const Size canvasSize = get_canvas_size();
    if (!EnsureSelectionHighlightResources(canvasSize))
        return false;

    GLShaderProgram* const shader = wxGetApp().get_shader("selection_mask");
    GLShaderProgram* const downsampleShader = wxGetApp().get_shader("selection_area_downsample");
    if (shader == nullptr || downsampleShader == nullptr || !m_background.is_initialized())
        return false;

    const OpenGLManager::EFramebufferType framebufferType = OpenGLManager::get_framebuffers_type();
    if (framebufferType == OpenGLManager::EFramebufferType::Unknown)
        return false;

    const MaskRenderState previousState = SaveMaskRenderState(framebufferType);
    ScopeGuard stateGuard([&previousState]()
    {
        RestoreMaskRenderState(previousState);
    });

    BindSelectionHighlightDrawFramebuffer(framebufferType, m_selectionHighlightResources.fullResolutionMaskFramebuffer);
    glsafe(::glViewport(0, 0, static_cast<GLsizei>(m_selectionHighlightResources.fullResolutionWidth),
                        static_cast<GLsizei>(m_selectionHighlightResources.fullResolutionHeight)));
    glsafe(::glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glClearColor(0.0f, 0.0f, 0.0f, 0.0f));
    glsafe(::glClear(GL_COLOR_BUFFER_BIT));

    shader->start_using();
    shader->set_uniform("output_color", ColorRGB::WHITE());

    const Camera& camera = wxGetApp().plater()->get_camera();
    const Transform3d& viewMatrix = camera.get_view_matrix();
    const Transform3d& projectionMatrix = camera.get_projection_matrix();
    shader->set_uniform("projection_matrix", projectionMatrix);

    const Selection::IndicesList& volumeIndices = m_selection.get_volume_idxs();

    // Neighbour coverage (red channel): every visible unselected object or part, so the Glow can
    // be kept off them - adjacent parts of an assembly stay readable, the halo only lights the
    // background. Only needed while a Glow is drawn.
    if (!m_selectionHighlightStyle.thin && !m_selectionHighlightStyle.none && m_selectionHighlightStyle.glowIntensity > 0.0f)
    {
        glsafe(::glColorMask(GL_TRUE, GL_FALSE, GL_FALSE, GL_FALSE));
        for (unsigned int volumeIdx = 0; volumeIdx < static_cast<unsigned int>(m_volumes.volumes.size()); ++volumeIdx)
        {
            GLVolume* const volume = m_volumes.volumes[volumeIdx];
            if (volume == nullptr || volumeIndices.count(volumeIdx) != 0 || !volume->is_active ||
                volume->plate_focus_hidden || volume->is_modifier)
                continue;

            if (m_canvas_type == ECanvasType::CanvasAssembleView ? volume->is_wipe_tower :
                                                                     (!m_render_sla_auxiliaries && volume->composite_id.volume_id < 0))
                continue;

            if (!camera.GetFrustum().Intersects(volume->transformed_bounding_box()))
                continue;

            shader->set_uniform("view_model_matrix", viewMatrix * volume->world_matrix());
            volume->render();
        }
    }

    // Selection coverage (alpha). Red is left alone so it only ever holds neighbours.
    glsafe(::glColorMask(GL_FALSE, GL_TRUE, GL_TRUE, GL_TRUE));
    for (unsigned int volumeIdx : volumeIndices)
    {
        GLVolume* const volume = m_selection.get_volume(volumeIdx);
        if (volume == nullptr)
            continue;

        if (!m_render_sla_auxiliaries && volume->composite_id.volume_id < 0)
            continue;

        if (!camera.GetFrustum().Intersects(volume->transformed_bounding_box()))
            continue;

        shader->set_uniform("view_model_matrix", viewMatrix * volume->world_matrix());
        volume->render();
    }
    glsafe(::glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
    shader->stop_using();

    BindSelectionHighlightDrawFramebuffer(framebufferType, m_selectionHighlightResources.maskFramebuffer);
    glsafe(::glViewport(0, 0, static_cast<GLsizei>(m_selectionHighlightResources.width),
                        static_cast<GLsizei>(m_selectionHighlightResources.height)));

    downsampleShader->start_using();
    downsampleShader->set_uniform("source_texture", 0);
    const bool sampleHorizontally = m_selectionHighlightResources.fullResolutionWidth != 2U * m_selectionHighlightResources.width;
    const bool sampleVertically = m_selectionHighlightResources.fullResolutionHeight != 2U * m_selectionHighlightResources.height;
    downsampleShader->set_uniform("sample_horizontal", sampleHorizontally);
    downsampleShader->set_uniform("sample_vertical", sampleVertically);
    downsampleShader->set_uniform("sample_offset_uv", Vec2f(0.25f / static_cast<float>(m_selectionHighlightResources.width),
                                                    0.25f / static_cast<float>(m_selectionHighlightResources.height)));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_selectionHighlightResources.fullResolutionMaskTexture));
    m_background.render();
    downsampleShader->stop_using();

    return true;
}

bool GLCanvas3D::BuildGaussianSampleKernel(float blurRadius, unsigned int sourceExtent,
                                           unsigned int targetExtent, GaussianSampleKernel& outputKernel)
{
    outputKernel = GaussianSampleKernel{};
    if (!std::isfinite(blurRadius) || blurRadius < 0.0f || sourceExtent == 0 || targetExtent == 0)
        return false;

    if (blurRadius <= GAUSSIAN_EPSILON)
        return true;

    const auto buildOriginalKernel = [&outputKernel, blurRadius, sourceExtent, targetExtent]() -> bool
    {
        outputKernel = GaussianSampleKernel{};
        outputKernel.centerWeight = GAUSSIAN_LOGICAL_WEIGHTS[0];
        const float sourceTexelsPerTargetPixel = static_cast<float>(sourceExtent) / static_cast<float>(targetExtent);
        for (int tap = 1; tap <= GAUSSIAN_LOGICAL_TAP_COUNT; ++tap)
        {
            const size_t index = static_cast<size_t>(tap - 1);
            const float sampleOffset = blurRadius * static_cast<float>(tap) /
                                    static_cast<float>(GAUSSIAN_LOGICAL_TAP_COUNT) * sourceTexelsPerTargetPixel;
            if (!std::isfinite(sampleOffset))
                return false;

            outputKernel.sampleOffsets[index] = sampleOffset;
            outputKernel.sampleWeights[index] = GAUSSIAN_LOGICAL_WEIGHTS[static_cast<size_t>(tap)];
        }
        outputKernel.symmetricSampleCount = GAUSSIAN_LOGICAL_TAP_COUNT;
        return true;
    };

    if (blurRadius > GAUSSIAN_MAX_RADIUS)
    {
        static bool radiusFallbackWarningLogged = false;
        if (!radiusFallbackWarningLogged)
        {
            BOOST_LOG_TRIVIAL(warning) << "Gaussian blur radius " << blurRadius
                                       << " exceeds the optimized radius " << GAUSSIAN_MAX_RADIUS
                                       << "; using the original nine-fetch kernel";
            radiusFallbackWarningLogged = true;
        }
        return buildOriginalKernel();
    }

    if (sourceExtent != targetExtent)
        return buildOriginalKernel();

    std::array<float, GAUSSIAN_LOGICAL_TAP_COUNT + 1> texelWeights{};
    texelWeights[0] = GAUSSIAN_LOGICAL_WEIGHTS[0];
    for (int tap = 1; tap <= GAUSSIAN_LOGICAL_TAP_COUNT; ++tap)
    {
        const float offset = blurRadius * static_cast<float>(tap) / static_cast<float>(GAUSSIAN_LOGICAL_TAP_COUNT);
        int baseTexel = static_cast<int>(std::floor(offset));
        float fraction = offset - static_cast<float>(baseTexel);
        if (fraction <= GAUSSIAN_EPSILON)
            fraction = 0.0f;
        else if (1.0f - fraction <= GAUSSIAN_EPSILON)
        {
            ++baseTexel;
            fraction = 0.0f;
        }

        const bool exceedsOptimizedRange = baseTexel < 0 || baseTexel > GAUSSIAN_LOGICAL_TAP_COUNT ||
                                            (fraction > 0.0f && baseTexel + 1 > GAUSSIAN_LOGICAL_TAP_COUNT);
        if (exceedsOptimizedRange)
            return buildOriginalKernel();

        const float weight = GAUSSIAN_LOGICAL_WEIGHTS[static_cast<size_t>(tap)];
        if (baseTexel == 0)
        {
            texelWeights[0] += 2.0f * weight * (1.0f - fraction);
            if (fraction > 0.0f)
                texelWeights[1] += weight * fraction;
        }
        else
        {
            texelWeights[static_cast<size_t>(baseTexel)] += weight * (1.0f - fraction);
            if (fraction > 0.0f)
                texelWeights[static_cast<size_t>(baseTexel + 1)] += weight * fraction;
        }
    }

    outputKernel.centerWeight = texelWeights[0];
    const auto appendSymmetricSample = [&outputKernel](int firstTexel, float firstWeight,
                                                       int secondTexel, float secondWeight) -> bool
    {
        const float combinedWeight = firstWeight + secondWeight;
        if (combinedWeight <= GAUSSIAN_EPSILON)
            return true;

        if (outputKernel.symmetricSampleCount >= static_cast<int>(outputKernel.sampleOffsets.size()))
            return false;

        const size_t index = static_cast<size_t>(outputKernel.symmetricSampleCount);
        outputKernel.sampleOffsets[index] = (static_cast<float>(firstTexel) * firstWeight +
                                            static_cast<float>(secondTexel) * secondWeight) / combinedWeight;
        outputKernel.sampleWeights[index] = combinedWeight;
        ++outputKernel.symmetricSampleCount;
        return true;
    };

    if (!appendSymmetricSample(1, texelWeights[1], 2, texelWeights[2]) ||
        !appendSymmetricSample(3, texelWeights[3], 4, texelWeights[4]))
    {
        return buildOriginalKernel();
    }

    return true;
}

bool GLCanvas3D::RenderSelectionGaussianPass(unsigned int targetFramebuffer, unsigned int sourceTexture,
                                             const Size& renderSize, const Vec2f& sampleStepUv,
                                             const GaussianSampleKernel& kernel)
{
    if (targetFramebuffer == 0 || sourceTexture == 0 || renderSize.get_width() <= 0 ||
        renderSize.get_height() <= 0 || !sampleStepUv.allFinite() || kernel.symmetricSampleCount < 0 ||
        kernel.symmetricSampleCount > static_cast<int>(kernel.sampleOffsets.size()) ||
        !std::isfinite(kernel.centerWeight) || kernel.centerWeight < 0.0f || !m_background.is_initialized())
    {
        return false;
    }

    for (int index = 0; index < kernel.symmetricSampleCount; ++index)
    {
        const size_t sampleIndex = static_cast<size_t>(index);
        if (!std::isfinite(kernel.sampleOffsets[sampleIndex]) || kernel.sampleOffsets[sampleIndex] < 0.0f ||
            !std::isfinite(kernel.sampleWeights[sampleIndex]) || kernel.sampleWeights[sampleIndex] < 0.0f)
        {
            return false;
        }
    }

    const OpenGLManager::EFramebufferType framebufferType = OpenGLManager::get_framebuffers_type();
    GLShaderProgram* const shader = wxGetApp().get_current_shader();
    if (framebufferType == OpenGLManager::EFramebufferType::Unknown || shader == nullptr)
        return false;

    BindSelectionHighlightDrawFramebuffer(framebufferType, targetFramebuffer);
    glsafe(::glViewport(0, 0, static_cast<GLsizei>(renderSize.get_width()),
                        static_cast<GLsizei>(renderSize.get_height())));
    shader->set_uniform("source_texture", 0);
    shader->set_uniform("sample_step_uv", sampleStepUv);
    shader->set_uniform("center_weight", kernel.centerWeight);
    shader->set_uniform("sample_offsets", kernel.sampleOffsets);
    shader->set_uniform("sample_weights", kernel.sampleWeights);
    shader->set_uniform("symmetric_sample_count", kernel.symmetricSampleCount);
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, sourceTexture));
    m_background.render();
    return true;
}

bool GLCanvas3D::RenderSelectionOutlineTextures()
{
    GLShaderProgram* const edgeShader = wxGetApp().get_shader("selection_edge");
    GLShaderProgram* const gaussianShader = wxGetApp().get_shader("selection_gaussian");
    if (edgeShader == nullptr || gaussianShader == nullptr ||
        m_selectionHighlightResources.maskTexture == 0 ||
        m_selectionHighlightResources.edgeBlurPingPongFramebuffer == 0 ||
        m_selectionHighlightResources.edgeBlurPingPongTexture == 0 ||
        m_selectionHighlightResources.edgeFramebuffer == 0 ||
        m_selectionHighlightResources.edgeTexture == 0 ||
        m_selectionHighlightResources.glowBlurPingPongFramebuffer == 0 ||
        m_selectionHighlightResources.glowBlurPingPongTexture == 0 ||
        m_selectionHighlightResources.glowFramebuffer == 0 ||
        m_selectionHighlightResources.glowTexture == 0)
    {
        return false;
    }

    const OpenGLManager::EFramebufferType framebufferType = OpenGLManager::get_framebuffers_type();
    if (framebufferType == OpenGLManager::EFramebufferType::Unknown)
        return false;

    GLint previousFramebuffer = 0;
    std::array<GLint, 4> previousViewport{ 0, 0, 0, 0 };
    glsafe(::glGetIntegerv(GL_VIEWPORT, previousViewport.data()));
    if (framebufferType == OpenGLManager::EFramebufferType::Arb)
        glsafe(::glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousFramebuffer));
    else
        glsafe(::glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &previousFramebuffer));
    ScopeGuard stateGuard([framebufferType, previousFramebuffer, previousViewport]()
    {
        if (framebufferType == OpenGLManager::EFramebufferType::Arb)
            glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer)));
        else
            glsafe(::glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, static_cast<GLuint>(previousFramebuffer)));

        glsafe(::glViewport(previousViewport[0], previousViewport[1],
                            previousViewport[2], previousViewport[3]));
    });

    glsafe(::glViewport(0, 0, static_cast<GLsizei>(m_selectionHighlightResources.width),
                        static_cast<GLsizei>(m_selectionHighlightResources.height)));
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDisable(GL_CULL_FACE));

    BindSelectionHighlightDrawFramebuffer(framebufferType, m_selectionHighlightResources.edgeFramebuffer);
    edgeShader->start_using();
    edgeShader->set_uniform("mask_texture", 0);
    edgeShader->set_uniform("inverse_texture_size",
                            Vec2f(1.0f / static_cast<float>(m_selectionHighlightResources.width),
                                  1.0f / static_cast<float>(m_selectionHighlightResources.height)));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_selectionHighlightResources.maskTexture));
    m_background.render();
    edgeShader->stop_using();

    const Size edgeSize(static_cast<int>(m_selectionHighlightResources.width), static_cast<int>(m_selectionHighlightResources.height));
    const unsigned int glowWidth = std::max(1U, static_cast<unsigned int>(
        std::ceil(m_selectionHighlightResources.width * SELECTION_GLOW_SCALE)));
    const unsigned int glowHeight = std::max(1U, static_cast<unsigned int>(
        std::ceil(m_selectionHighlightResources.height * SELECTION_GLOW_SCALE)));
    const Size glowSize(static_cast<int>(glowWidth), static_cast<int>(glowHeight));

    GaussianSampleKernel edgeKernel;
    GaussianSampleKernel horizontalGlowKernel;
    GaussianSampleKernel verticalGlowKernel;
    if (!BuildGaussianSampleKernel(SELECTION_EDGE_THICKNESS, m_selectionHighlightResources.width, m_selectionHighlightResources.width, edgeKernel) ||
        !BuildGaussianSampleKernel(SELECTION_GLOW_BLUR_RADIUS, m_selectionHighlightResources.width, glowWidth, horizontalGlowKernel) ||
        !BuildGaussianSampleKernel(SELECTION_GLOW_BLUR_RADIUS, glowHeight, glowHeight, verticalGlowKernel))
    {
        return false;
    }

    const Vec2f edgeHorizontalStepUv(1.0f / static_cast<float>(m_selectionHighlightResources.width), 0.0f);
    const Vec2f edgeVerticalStepUv(0.0f, 1.0f / static_cast<float>(m_selectionHighlightResources.height));
    const Vec2f glowHorizontalStepUv(1.0f / static_cast<float>(m_selectionHighlightResources.width), 0.0f);
    const Vec2f glowVerticalStepUv(0.0f, 1.0f / static_cast<float>(glowHeight));

    gaussianShader->start_using();
    ScopeGuard gaussianShaderGuard([gaussianShader]()
    {
        gaussianShader->stop_using();
    });

    const bool edgeReady = RenderSelectionGaussianPass(m_selectionHighlightResources.edgeBlurPingPongFramebuffer,
                                                       m_selectionHighlightResources.edgeTexture, edgeSize,
                                                       edgeHorizontalStepUv, edgeKernel) &&
                           RenderSelectionGaussianPass(m_selectionHighlightResources.edgeFramebuffer,
                                                       m_selectionHighlightResources.edgeBlurPingPongTexture, edgeSize,
                                                       edgeVerticalStepUv, edgeKernel);
    // Glow strength 0 %: the composite never samples the Glow texture, skip its two passes.
    if (!edgeReady || m_selectionHighlightStyle.glowIntensity <= 0.0f)
        return edgeReady;

    return RenderSelectionGaussianPass(m_selectionHighlightResources.glowBlurPingPongFramebuffer,
                                       m_selectionHighlightResources.edgeTexture, glowSize,
                                       glowHorizontalStepUv, horizontalGlowKernel) &&
           RenderSelectionGaussianPass(m_selectionHighlightResources.glowFramebuffer,
                                       m_selectionHighlightResources.glowBlurPingPongTexture, glowSize,
                                       glowVerticalStepUv, verticalGlowKernel);
}

void GLCanvas3D::CompositeSelectionHighlight()
{
    const Size canvasSize = get_canvas_size();
    if (canvasSize.get_width() <= 0 || canvasSize.get_height() <= 0)
        return;

    const unsigned int canvasWidth = static_cast<unsigned int>(canvasSize.get_width());
    const unsigned int canvasHeight = static_cast<unsigned int>(canvasSize.get_height());
    const float maskScale = GetSelectionMaskScale();
    const unsigned int maskWidth = std::max(1U, static_cast<unsigned int>(std::ceil(canvasWidth * maskScale)));
    const unsigned int maskHeight = std::max(1U, static_cast<unsigned int>(std::ceil(canvasHeight * maskScale)));
    if (m_selectionHighlightResources.maskTexture == 0 ||
        m_selectionHighlightResources.fullResolutionMaskTexture == 0 ||
        m_selectionHighlightResources.edgeTexture == 0 ||
        m_selectionHighlightResources.glowTexture == 0 ||
        m_selectionHighlightResources.width != maskWidth ||
        m_selectionHighlightResources.height != maskHeight ||
        m_selectionHighlightResources.fullResolutionWidth != canvasWidth ||
        m_selectionHighlightResources.fullResolutionHeight != canvasHeight || !m_background.is_initialized())
    {
        return;
    }

    GLShaderProgram* const shader = wxGetApp().get_shader("selection_composite");
    if (shader == nullptr)
        return;

    const CompositeRenderState previousState = SaveCompositeRenderState();
    ScopeGuard stateGuard([&previousState]()
    {
        RestoreCompositeRenderState(previousState);
    });

    // Thin draws its outline straight from the full-resolution mask: no Edge or Glow passes. None
    // draws no outline or halo at all (edge and glow strength are 0 below), only the grey fill.
    const SelectionHighlightStyle& style = m_selectionHighlightStyle;
    if (!style.thin && !style.none && !RenderSelectionOutlineTextures())
        return;

    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA));
    glsafe(::glDisable(GL_CULL_FACE));

    shader->start_using();
    shader->set_uniform("mask_texture", 0);
    shader->set_uniform("edge_texture", 1);
    shader->set_uniform("glow_texture", 2);
    shader->set_uniform("full_mask_texture", 3);
    const ColorRGB outlineColor = m_canvas_type == ECanvasType::CanvasAssembleView ?
                                      ASSEMBLE_VIEW_SELECTION_OUTLINE_COLOR : SELECTION_OUTLINE_COLOR;
    shader->set_uniform("outline_color", outlineColor);
    shader->set_uniform("fill_alpha", style.none ? SELECTION_FILL_ALPHA_NONE :
                                      (style.thin ? SELECTION_FILL_ALPHA_THIN : SELECTION_FILL_ALPHA_GLOW));
    shader->set_uniform("edge_strength", style.none ? 0.0f : SELECTION_EDGE_STRENGTH);
    shader->set_uniform("glow_strength", (style.thin || style.none) ? 0.0f : style.glowIntensity);
    shader->set_uniform("thin_outline_width", style.thin ? SELECTION_THIN_OUTLINE_WIDTH * style.pixelScale : 0.0f);
    shader->set_uniform("thin_rim_width", SELECTION_THIN_RIM_WIDTH * style.pixelScale);
    shader->set_uniform("thin_rim_alpha", SELECTION_THIN_RIM_ALPHA);
    shader->set_uniform("full_texel_size", Vec2f(1.0f / static_cast<float>(canvasWidth), 1.0f / static_cast<float>(canvasHeight)));

    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_selectionHighlightResources.maskTexture));
    glsafe(::glActiveTexture(GL_TEXTURE1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_selectionHighlightResources.edgeTexture));
    glsafe(::glActiveTexture(GL_TEXTURE2));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_selectionHighlightResources.glowTexture));
    glsafe(::glActiveTexture(GL_TEXTURE3));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_selectionHighlightResources.fullResolutionMaskTexture));

    m_background.render();
    shader->stop_using();
}

void GLCanvas3D::RenderSelectionStencilFallback()
{
    if (!m_stencilFallbackAvailable)
        return;

    GLShaderProgram* const shader = wxGetApp().get_shader("selection_mask");
    if (shader == nullptr)
        return;

    const StencilFallbackRenderState previousState = SaveStencilFallbackRenderState();
    ScopeGuard stateGuard([&previousState]()
    {
        RestoreStencilFallbackRenderState(previousState);
    });

    glsafe(::glEnable(GL_STENCIL_TEST));
    glsafe(::glClearStencil(0));
    glsafe(::glStencilMask(0xFFU));
    glsafe(::glClear(GL_STENCIL_BUFFER_BIT));
    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDisable(GL_CULL_FACE));

    shader->start_using();
    const ColorRGB outlineColor = m_canvas_type == ECanvasType::CanvasAssembleView ?
                                      ASSEMBLE_VIEW_SELECTION_OUTLINE_COLOR : SELECTION_OUTLINE_COLOR;
    shader->set_uniform("output_color", outlineColor);

    const Camera& camera = wxGetApp().plater()->get_camera();
    const Transform3d& viewMatrix = camera.get_view_matrix();
    const Transform3d& projectionMatrix = camera.get_projection_matrix();
    shader->set_uniform("projection_matrix", projectionMatrix);

    const Selection::IndicesList& volumeIndices = m_selection.get_volume_idxs();

    // Pass 1 writes the complete selected projection into a shared stencil union.
    glsafe(::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE));
    glsafe(::glStencilFunc(GL_ALWAYS, 1, 0xFFU));
    glsafe(::glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE));
    for (unsigned int volumeIdx : volumeIndices)
    {
        GLVolume* const volume = m_selection.get_volume(volumeIdx);
        if (volume == nullptr)
            continue;

        if (!m_render_sla_auxiliaries && volume->composite_id.volume_id < 0)
            continue;

        shader->set_uniform("view_model_matrix", viewMatrix * volume->world_matrix());
        volume->render();
    }

    // Pass 2 draws only the scaled geometry outside the original stencil union.
    glsafe(::glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE));
    glsafe(::glStencilMask(0x00U));
    glsafe(::glStencilFunc(GL_NOTEQUAL, 1, 0xFFU));
    glsafe(::glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP));
    for (unsigned int volumeIdx : volumeIndices)
    {
        GLVolume* const volume = m_selection.get_volume(volumeIdx);
        if (volume == nullptr)
            continue;

        if (!m_render_sla_auxiliaries && volume->composite_id.volume_id < 0)
            continue;

        Transform3d outlineMatrix = volume->world_matrix();
        outlineMatrix.scale(STENCIL_OUTLINE_SCALE);
        shader->set_uniform("view_model_matrix", viewMatrix * outlineMatrix);
        volume->render();
    }

    shader->stop_using();
}

void GLCanvas3D::ReleaseSelectionHighlightResources()
{
    const OpenGLManager::EFramebufferType framebufferType = OpenGLManager::get_framebuffers_type();
    if (framebufferType == OpenGLManager::EFramebufferType::Arb)
    {
        if (m_selectionHighlightResources.fullResolutionMaskFramebuffer != 0)
            glsafe(::glDeleteFramebuffers(1, &m_selectionHighlightResources.fullResolutionMaskFramebuffer));
        if (m_selectionHighlightResources.maskFramebuffer != 0)
            glsafe(::glDeleteFramebuffers(1, &m_selectionHighlightResources.maskFramebuffer));
        if (m_selectionHighlightResources.edgeBlurPingPongFramebuffer != 0)
            glsafe(::glDeleteFramebuffers(1, &m_selectionHighlightResources.edgeBlurPingPongFramebuffer));
        if (m_selectionHighlightResources.edgeFramebuffer != 0)
            glsafe(::glDeleteFramebuffers(1, &m_selectionHighlightResources.edgeFramebuffer));
        if (m_selectionHighlightResources.glowBlurPingPongFramebuffer != 0)
            glsafe(::glDeleteFramebuffers(1, &m_selectionHighlightResources.glowBlurPingPongFramebuffer));
        if (m_selectionHighlightResources.glowFramebuffer != 0)
            glsafe(::glDeleteFramebuffers(1, &m_selectionHighlightResources.glowFramebuffer));
    }
    else if (framebufferType == OpenGLManager::EFramebufferType::Ext)
    {
        if (m_selectionHighlightResources.fullResolutionMaskFramebuffer != 0)
            glsafe(::glDeleteFramebuffersEXT(1, &m_selectionHighlightResources.fullResolutionMaskFramebuffer));
        if (m_selectionHighlightResources.maskFramebuffer != 0)
            glsafe(::glDeleteFramebuffersEXT(1, &m_selectionHighlightResources.maskFramebuffer));
        if (m_selectionHighlightResources.edgeBlurPingPongFramebuffer != 0)
            glsafe(::glDeleteFramebuffersEXT(1, &m_selectionHighlightResources.edgeBlurPingPongFramebuffer));
        if (m_selectionHighlightResources.edgeFramebuffer != 0)
            glsafe(::glDeleteFramebuffersEXT(1, &m_selectionHighlightResources.edgeFramebuffer));
        if (m_selectionHighlightResources.glowBlurPingPongFramebuffer != 0)
            glsafe(::glDeleteFramebuffersEXT(1, &m_selectionHighlightResources.glowBlurPingPongFramebuffer));
        if (m_selectionHighlightResources.glowFramebuffer != 0)
            glsafe(::glDeleteFramebuffersEXT(1, &m_selectionHighlightResources.glowFramebuffer));
    }

    if (m_selectionHighlightResources.fullResolutionMaskTexture != 0)
        glsafe(::glDeleteTextures(1, &m_selectionHighlightResources.fullResolutionMaskTexture));
    if (m_selectionHighlightResources.maskTexture != 0)
        glsafe(::glDeleteTextures(1, &m_selectionHighlightResources.maskTexture));
    if (m_selectionHighlightResources.edgeBlurPingPongTexture != 0)
        glsafe(::glDeleteTextures(1, &m_selectionHighlightResources.edgeBlurPingPongTexture));
    if (m_selectionHighlightResources.edgeTexture != 0)
        glsafe(::glDeleteTextures(1, &m_selectionHighlightResources.edgeTexture));
    if (m_selectionHighlightResources.glowBlurPingPongTexture != 0)
        glsafe(::glDeleteTextures(1, &m_selectionHighlightResources.glowBlurPingPongTexture));
    if (m_selectionHighlightResources.glowTexture != 0)
        glsafe(::glDeleteTextures(1, &m_selectionHighlightResources.glowTexture));

    m_selectionHighlightResources = SelectionHighlightResources{};
}

void GLCanvas3D::on_change_color_mode(bool is_dark, bool reinit) {
    m_is_dark = is_dark;
    // colors of the color set for this mode
    set_ui_dark_mode(is_dark);
    set_ui_color_set(wxGetApp().app_config->get("ui_color_set"));
    sync_ui_color_legacy();
    // Bed color
    m_bed.on_change_color_mode(is_dark);
    // GcodeViewer color
    m_gcode_viewer.on_change_color_mode(is_dark);
    m_gcode_viewer.update_ranges_colors();
    // ImGui Style
    wxGetApp().imgui()->on_change_color_mode(is_dark);
    // Notification
    wxGetApp().plater()->get_notification_manager()->on_change_color_mode(is_dark);
    // DailyTips Window
    wxGetApp().plater()->get_dailytips()->on_change_color_mode(is_dark);
    // Preview Slider
    IMSlider* m_layers_slider = get_gcode_viewer().get_layers_slider();
    IMSlider* m_moves_slider = get_gcode_viewer().get_moves_slider();
    m_layers_slider->on_change_color_mode(is_dark);
    m_moves_slider->on_change_color_mode(is_dark);
    // Partplate
    wxGetApp().plater()->get_partplate_list().on_change_color_mode(is_dark);
    // Plates toolbar - Reload All Stats button images
    // EDGE: only once it exists. init() calls this before _init_toolbars(), which makes it: the item
    // was built twice per canvas (8 textures, the first set leaked) at each canvas's first frame.
    if (m_sel_plate_toolbar.m_all_plates_stats_item != nullptr)
        _init_select_plate_toolbar();

    // Toolbar
    if (m_canvas_type == CanvasView3D) {
        m_gizmos.on_change_color_mode(is_dark);
        if (reinit) {
            // reset svg
            _switch_toolbars_icon_filename();
            m_gizmos.switch_gizmos_icon_filename();
            // set dirty to re-generate icon texture
            m_separator_toolbar.set_icon_dirty();
            m_main_toolbar.set_icon_dirty();
            wxGetApp().plater()->get_collapse_toolbar().set_icon_dirty();
            m_assemble_view_toolbar.set_icon_dirty();
            m_gizmos.set_icon_dirty();
        }
    }
    if (m_canvas_type == CanvasAssembleView) {
        m_gizmos.on_change_color_mode(is_dark);
        if (reinit) {
            // reset svg
            m_gizmos.switch_gizmos_icon_filename();
            // set dirty to re-generate icon texture
            m_gizmos.set_icon_dirty();
        }
    }
}

void GLCanvas3D::set_as_dirty()
{
    m_dirty = true;
}

const float GLCanvas3D::get_scale() const
{
#if ENABLE_RETINA_GL
    return m_retina_helper->get_scale_factor();
#else
    return 1.0f;
#endif
}

unsigned int GLCanvas3D::get_volumes_count() const
{
    return (unsigned int)m_volumes.volumes.size();
}

void GLCanvas3D::reset_volumes(ResetVolumesMode mode)
{
    if (!m_initialized)
        return;

    if (m_volumes.empty())
        return;

    _set_current();

    if (mode == ResetVolumesMode::Normal)
        m_selection.clear();
    m_volumes.clear();
    m_dirty = true;

    if (mode == ResetVolumesMode::CanvasDestruction)
        return;

    auto pLater = wxGetApp().plater();
    if (pLater) {
        auto* notification_mgr = pLater->get_notification_manager();
        if (notification_mgr) {
            // Only update notification if we can safely access Plater's current canvas
            // This ensures Plater::priv structure is still valid
            auto* canvas = pLater->get_current_canvas3D();
            if (canvas) {
                _set_warning_notification(EWarning::ObjectOutside, false);
            }
        }
    }
}

//BBS: get current plater's bounding box
BoundingBoxf3 GLCanvas3D::_get_current_partplate_print_volume()
{
    BoundingBoxf3 test_volume;
    if (m_process && m_config)
    {
        BoundingBoxf3 plate_bb = m_process->get_current_plate()->get_bounding_box(false);
        BoundingBoxf3 print_volume({ plate_bb.min(0), plate_bb.min(1), 0.0 }, { plate_bb.max(0), plate_bb.max(1), m_config->opt_float("printable_height") });
        // Allow the objects to protrude below the print bed
        print_volume.min(2) = -1e10;
        print_volume.min(0) -= Slic3r::BuildVolume::BedEpsilon;
        print_volume.min(1) -= Slic3r::BuildVolume::BedEpsilon;
        print_volume.max(0) += Slic3r::BuildVolume::BedEpsilon;
        print_volume.max(1) += Slic3r::BuildVolume::BedEpsilon;
        test_volume = print_volume;
    }
    else
        test_volume = BoundingBoxf3();

    return test_volume;
}

ModelInstanceEPrintVolumeState GLCanvas3D::check_volumes_outside_state() const
{
    //BBS: if not initialized, return inside directly insteadof assert
    if (!m_initialized) {
        return ModelInstancePVS_Inside;
    }
    //assert(m_initialized);

    ModelInstanceEPrintVolumeState state;
    m_volumes.check_outside_state(m_bed.build_volume(), &state);
    return state;
}

void GLCanvas3D::toggle_selected_volume_visibility(bool selected_visible)
{
    m_render_sla_auxiliaries = !selected_visible;
    if (selected_visible) {
        const Selection::IndicesList &idxs = m_selection.get_volume_idxs();
        if (idxs.size() > 0) {
            for (GLVolume *vol : m_volumes.volumes) {
                if (is_object_tower_volume_id(vol->composite_id.object_id) ||
                    (vol->composite_id.object_id >= 1000 && vol->composite_id.object_id < 1000 + wxGetApp().plater()->get_partplate_list().get_plate_count()))
                    continue; // the wipe tower
                if (vol->composite_id.volume_id >= 0) {
                    vol->is_active = false;
                }
            }
            for (unsigned int idx : idxs) {
                GLVolume *v  = const_cast<GLVolume *>(m_selection.get_volume(idx));
                v->is_active = true;
            }
        }
    } else { // show all
        for (GLVolume *vol : m_volumes.volumes) {
            if (is_object_tower_volume_id(vol->composite_id.object_id) ||
                    (vol->composite_id.object_id >= 1000 && vol->composite_id.object_id < 1000 + wxGetApp().plater()->get_partplate_list().get_plate_count()))
                continue; // the wipe tower
            if (vol->composite_id.volume_id >= 0) {
                vol->is_active = true;
            }
        }
    }
    // The Measure/Assembly gizmo hides everything but the selection while it is open and shows
    // everything again when it closes. Both halves used to write GLVolume::is_active only, leaving
    // the picking raycasters behind: reload_scene() re-registers every raycaster with
    // set_active(v->is_active), so any reload that happened while the gizmo had the scene hidden
    // baked "inactive" into the raycasters, and the show-all pass never undid it. The volumes then
    // rendered normally but SceneRaycaster::hit() skipped them, so clicking an object in the 3D
    // view selected nothing until the next full reload_scene(). Keep the two in step here, the way
    // toggle_model_objects_visibility()/toggle_sla_auxiliaries_visibility() already do.
    sync_volume_raycasters_state();
}

// Bring the Volume picking raycasters back in step with GLVolume::is_active. Any code that flips
// is_active without touching the raycasters (and any reload_scene() that ran while such a flip was
// in force) leaves the two out of sync, which shows up as objects that render but cannot be picked.
void GLCanvas3D::sync_volume_raycasters_state()
{
    std::vector<std::shared_ptr<SceneRaycasterItem>>* raycasters = get_raycasters_for_picking(SceneRaycaster::EType::Volume);
    if (raycasters == nullptr)
        return;
    for (const GLVolume* vol : m_volumes.volumes) {
        auto it = std::find_if(raycasters->begin(), raycasters->end(),
                               [vol](std::shared_ptr<SceneRaycasterItem> item) { return item->get_raycaster() == vol->mesh_raycaster.get(); });
        if (it != raycasters->end())
            // Ultra: a volume hidden by "Hide other plates while moving" must not be pickable
            // either, or a click would reach an object through the empty space left behind.
            (*it)->set_active(vol->is_active && !vol->plate_focus_hidden);
    }
}

void GLCanvas3D::toggle_sla_auxiliaries_visibility(bool visible, const ModelObject *mo, int instance_idx)
{
    if (current_printer_technology() != ptSLA)
        return;

    m_render_sla_auxiliaries = visible;

    std::vector<std::shared_ptr<SceneRaycasterItem>>* raycasters = get_raycasters_for_picking(SceneRaycaster::EType::Volume);

    for (GLVolume* vol : m_volumes.volumes) {
        if (is_object_tower_volume_id(vol->composite_id.object_id) || (vol->composite_id.object_id >= 1000 &&
            vol->composite_id.object_id < 1000 + wxGetApp().plater()->get_partplate_list().get_plate_count()))
            continue; // the wipe tower
      if ((mo == nullptr || m_model->objects[vol->composite_id.object_id] == mo)
            && (instance_idx == -1 || vol->composite_id.instance_id == instance_idx)
            && vol->composite_id.volume_id < 0) {
            vol->is_active = visible;
            auto it = std::find_if(raycasters->begin(), raycasters->end(), [vol](std::shared_ptr<SceneRaycasterItem> item) { return item->get_raycaster() == vol->mesh_raycaster.get(); });
            if (it != raycasters->end())
                (*it)->set_active(vol->is_active);
        }
    }
}

// Ultra: per-object Normal/Ghost/Hidden view modes -------------------------------------

void GLCanvas3D::set_object_view_mode(size_t object_id, ObjectViewMode mode)
{
    if (mode == ObjectViewMode::Normal)
        m_object_view_modes.erase(object_id);
    else
        m_object_view_modes[object_id] = mode;
    // Reset affected volumes so a downgrade (Hidden -> Ghost/Normal) takes effect.
    // The id may name a whole ModelObject or a single ModelVolume (shared id space).
    if (m_model != nullptr) {
        for (GLVolume* v : m_volumes.volumes) {
            const int oi = v->object_idx();
            if (oi < 0 || oi >= (int) m_model->objects.size())
                continue;
            const ModelObject* mo = m_model->objects[oi];
            const int vi = v->volume_idx();
            const bool match = mo->id().id == object_id ||
                               (vi >= 0 && vi < (int) mo->volumes.size() && mo->volumes[vi]->id().id == object_id);
            if (match) {
                v->is_active = true;
                v->ghost     = false;
            }
        }
    }
    apply_object_view_modes();
    m_dirty = true;
    request_extra_frame();
}

GLCanvas3D::ObjectViewMode GLCanvas3D::get_object_view_mode(size_t object_id) const
{
    auto it = m_object_view_modes.find(object_id);
    return it == m_object_view_modes.end() ? ObjectViewMode::Normal : it->second;
}

void GLCanvas3D::clear_object_view_modes()
{
    for (GLVolume* v : m_volumes.volumes) {
        v->is_active = true;
        v->ghost     = false;
    }
    m_object_view_modes.clear();
    sync_volume_raycasters_state();
    m_dirty = true;
    request_extra_frame();
}

void GLCanvas3D::apply_object_view_modes()
{
    if (m_object_view_modes.empty() || m_model == nullptr)
        return;
    // Drop entries whose objects/volumes no longer exist.
    for (auto it = m_object_view_modes.begin(); it != m_object_view_modes.end();) {
        bool live = false;
        for (const ModelObject* mo : m_model->objects) {
            if (mo->id().id == it->first) { live = true; break; }
            for (const ModelVolume* mv : mo->volumes)
                if (mv->id().id == it->first) { live = true; break; }
            if (live) break;
        }
        it = live ? std::next(it) : m_object_view_modes.erase(it);
    }
    for (GLVolume* v : m_volumes.volumes) {
        const int oi = v->object_idx();
        if (oi < 0 || oi >= (int) m_model->objects.size())
            continue;
        const ModelObject* mo = m_model->objects[oi];
        // A volume-specific entry wins over the object-level one.
        auto it = m_object_view_modes.end();
        const int vi = v->volume_idx();
        if (vi >= 0 && vi < (int) mo->volumes.size())
            it = m_object_view_modes.find(mo->volumes[vi]->id().id);
        if (it == m_object_view_modes.end())
            it = m_object_view_modes.find(mo->id().id);
        if (it == m_object_view_modes.end()) {
            v->ghost = false; // never force is_active here: gizmos own scope-hiding
            continue;
        }
        if (it->second == ObjectViewMode::Hidden) {
            v->is_active = false;
            v->ghost     = false;
        } else if (it->second == ObjectViewMode::Ghost) {
            v->ghost = true;
        }
    }
    // Hidden flips is_active, so the picking raycasters have to follow it.
    sync_volume_raycasters_state();
    m_dirty = true;
}

bool GLCanvas3D::apply_plate_focus_hide()
{
    // Ultra: "Hide other plates while moving" (design section 3.2/3.4).
    //
    // Pure render state, recomputed from scratch every frame: nothing is written to the model,
    // no printable flags are touched, the object list is untouched, and nothing lands on the undo
    // stack. Because it is recomputed per frame, switching the active plate while the gizmo is
    // open re-targets the hide by itself (3.6), and a drag that lands an object on another plate
    // shows that plate on the very next frame after do_move() has run notify_instance_update() -
    // mid-drag the hidden plates stay hidden, which is the accepted 3.1 limitation.
    if (m_canvas_type != ECanvasType::CanvasView3D)
        return false;
    if (m_gizmos.get_current_type() != GLGizmosManager::Move)
        return false;
    if (wxGetApp().app_config == nullptr || !wxGetApp().app_config->get_bool("hide_other_plates_on_move"))
        return false;
    if (m_model == nullptr)
        return false;

    Plater *plater = wxGetApp().plater();
    if (plater == nullptr)
        return false;
    PartPlateList &plate_list = plater->get_partplate_list();
    const int plate_count = plate_list.get_plate_count();
    if (plate_count <= 1)
        return false;
    const int current_plate = plate_list.get_curr_plate_index();

    // Which (object, instance) pair does each plate own? Ask the plate itself rather than testing
    // bounding boxes: an instance mid-drag can overlap a neighbouring plate's box while still
    // belonging to its own plate.
    auto owner_plate_of = [&plate_list, plate_count](int object_idx, int instance_idx) {
        for (int i = 0; i < plate_count; ++i) {
            PartPlate *plate = plate_list.get_plate(i);
            if (plate != nullptr && plate->contain_instance(object_idx, instance_idx))
                return i;
        }
        return -1;
    };

    // 3.4: a selection spanning more than one plate is never hidden - every plate holding a
    // selected instance stays visible, not just the current one.
    std::set<int> selected_plates;
    for (unsigned int vol_idx : m_selection.get_volume_idxs()) {
        const GLVolume *v = m_volumes.volumes[vol_idx];
        if (v == nullptr || v->is_wipe_tower)
            continue;
        const int owner = owner_plate_of(v->object_idx(), v->instance_idx());
        if (owner >= 0)
            selected_plates.insert(owner);
    }

    // The flag is written for every volume, not just the hidden ones, so the previous frame's
    // decision never lingers: clear_plate_focus_hide() below handles the gizmo-closed case, and
    // here each volume is re-decided from scratch.
    bool any_changed = false;
    for (GLVolume *v : m_volumes.volumes) {
        if (v == nullptr)
            continue;
        // The wipe tower carries a synthetic per-plate object id rather than a model object, so
        // resolve its plate from that id instead of from the instance sets.
        int owner = -1;
        if (is_object_tower_volume_id(v->composite_id.object_id))
            owner = tower_volume_plate(v->composite_id.object_id);
        else if (v->composite_id.object_id >= 1000 && v->composite_id.object_id < 1000 + plate_count)
            owner = v->composite_id.object_id - 1000;
        else
            owner = owner_plate_of(v->object_idx(), v->instance_idx());
        const bool hide = plate_focus_should_hide_instance(owner, current_plate, selected_plates);
        if (v->plate_focus_hidden != hide) {
            v->plate_focus_hidden = hide;
            any_changed = true;
        }
    }

    // Hidden volumes must stop being pickable too - otherwise a click into the empty space where
    // a hidden plate used to be would still select the objects standing there.
    if (any_changed)
        sync_volume_raycasters_state();

    // Published for _render_platelist so the beds/logos/names follow the same exemption rule.
    m_plate_focus_visible_plates = plate_focus_exempt_plates(current_plate, selected_plates);
    return true;
}

void GLCanvas3D::clear_plate_focus_hide()
{
    m_plate_focus_visible_plates.clear();
    // Counterpart of apply_plate_focus_hide(): everything comes back the moment the Move gizmo
    // closes, the option is switched off, or the view changes.
    bool any_changed = false;
    for (GLVolume *v : m_volumes.volumes) {
        if (v != nullptr && v->plate_focus_hidden) {
            v->plate_focus_hidden = false;
            any_changed = true;
        }
    }
    if (any_changed)
        sync_volume_raycasters_state();
}

void GLCanvas3D::toggle_model_objects_visibility(bool visible, const ModelObject* mo, int instance_idx, const ModelVolume* mv)
{
    std::vector<std::shared_ptr<SceneRaycasterItem>>* raycasters = get_raycasters_for_picking(SceneRaycaster::EType::Volume);
    for (GLVolume* vol : m_volumes.volumes) {
        // BBS: add partplate logic
        if (is_object_tower_volume_id(vol->composite_id.object_id) || (vol->composite_id.object_id >= 1000 &&
            vol->composite_id.object_id < 1000 + wxGetApp().plater()->get_partplate_list().get_plate_count())) { // wipe tower
            vol->is_active = (visible && mo == nullptr);
        }
        else {
            if ((mo == nullptr || m_model->objects[vol->composite_id.object_id] == mo)
            && (instance_idx == -1 || vol->composite_id.instance_id == instance_idx)
            && (mv == nullptr || m_model->objects[vol->composite_id.object_id]->volumes[vol->composite_id.volume_id] == mv)) {
                vol->is_active = visible;
                if (!vol->is_modifier)
                    vol->color.a(1.f);

                if (instance_idx == -1) {
                    vol->force_native_color = false;
                    vol->force_neutral_color = false;
                } else {
                    const GLGizmosManager& gm = get_gizmos_manager();
                    auto gizmo_type = gm.get_current_type();
                    if (  (gizmo_type == GLGizmosManager::FdmSupports
                        || gizmo_type == GLGizmosManager::Seam
                        || gizmo_type == GLGizmosManager::Cut
                        || gizmo_type == GLGizmosManager::FuzzySkin
                        || gizmo_type == GLGizmosManager::Inset
                        || gizmo_type == GLGizmosManager::NoTopLayers)
                        && !vol->is_modifier) {
                        vol->force_neutral_color = true;
                    }
                    else if (gizmo_type == GLGizmosManager::BrimEars)
                        vol->force_neutral_color = false;
                    else if (gizmo_type == GLGizmosManager::MmSegmentation || gizmo_type == GLGizmosManager::PaintSplit)
                        vol->is_active = false;
                    else if (gizmo_type == GLGizmosManager::TextureDisplacement) {
                        vol->force_native_color = true;
                        if (vol->is_modifier) // GLVolume::is_modifier == any non-model-part volume
                            vol->is_active = false;
                    }
                    else
                        vol->force_native_color = true;
                }
            }
        }

        auto it = std::find_if(raycasters->begin(), raycasters->end(), [vol](std::shared_ptr<SceneRaycasterItem> item) { return item->get_raycaster() == vol->mesh_raycaster.get(); });
        if (it != raycasters->end())
            (*it)->set_active(vol->is_active);
    }

    if (visible && !mo)
        toggle_sla_auxiliaries_visibility(true, mo, instance_idx);

    if (!mo && !visible && !m_model->objects.empty() && (m_model->objects.size() > 1 || m_model->objects.front()->instances.size() > 1))
        _set_warning_notification(EWarning::SomethingNotShown, true);

    if (!mo && visible)
        _set_warning_notification(EWarning::SomethingNotShown, false);

    // Ultra: re-assert Ghost/Hidden view modes after gizmo scope-hiding changes.
    apply_object_view_modes();
}

void GLCanvas3D::update_instance_printable_state_for_object(const size_t obj_idx)
{
    ModelObject* model_object = m_model->objects[obj_idx];
    for (int inst_idx = 0; inst_idx < (int)model_object->instances.size(); ++inst_idx) {
        ModelInstance* instance = model_object->instances[inst_idx];

        for (GLVolume* volume : m_volumes.volumes) {
            if ((volume->object_idx() == (int)obj_idx) && (volume->instance_idx() == inst_idx))
                volume->printable = instance->printable;
                if (!volume->printable) {
                    volume->render_color = GLVolume::UNPRINTABLE_COLOR;
                }
        }
    }
}

void GLCanvas3D::update_instance_printable_state_for_objects(const std::vector<size_t>& object_idxs)
{
    for (size_t obj_idx : object_idxs)
        update_instance_printable_state_for_object(obj_idx);
}

void GLCanvas3D::set_config(const DynamicPrintConfig* config)
{
    m_config = config;
    m_layers_editing.set_config(config);

    // Orca: Filament shrinkage compensation
    const Print *print = fff_print();
    if (print != nullptr)
        m_layers_editing.set_shrinkage_compensation(print->shrinkage_compensation());
}

void GLCanvas3D::set_process(BackgroundSlicingProcess *process)
{
    m_process = process;
}

void GLCanvas3D::set_model(Model* model)
{
    m_model = model;
    m_selection.set_model(m_model);
}

void GLCanvas3D::bed_shape_changed()
{
    refresh_camera_scene_box();
    wxGetApp().plater()->get_camera().requires_zoom_to_bed = true;
    m_dirty = true;
}

void GLCanvas3D::plates_count_changed()
{
    refresh_camera_scene_box();
    m_dirty = true;
}

Camera& GLCanvas3D::get_camera()
{
    return camera;
}

void GLCanvas3D::set_color_by(const std::string& value)
{
    m_color_by = value;
}

void GLCanvas3D::refresh_camera_scene_box()
{
    wxGetApp().plater()->get_camera().set_scene_box(scene_bounding_box());
}

BoundingBoxf3 GLCanvas3D::volumes_bounding_box(bool current_plate_only) const
{
    BoundingBoxf3 bb;
    BoundingBoxf3 expand_part_plate_list_box;
    bool          is_limit = m_canvas_type != ECanvasType::CanvasAssembleView;
    if (is_limit) {
        if (current_plate_only) {
            expand_part_plate_list_box = wxGetApp().plater()->get_partplate_list().get_curr_plate()->get_bounding_box();
        } else {
            auto        plate_list_box = wxGetApp().plater()->get_partplate_list().get_bounding_box();
            auto        horizontal_radius = 0.5 * sqrt(std::pow(plate_list_box.min[0] - plate_list_box.max[0], 2) + std::pow(plate_list_box.min[1] - plate_list_box.max[1], 2));
            const float scale             = 2;
            expand_part_plate_list_box.merge(plate_list_box.min - scale * Vec3d(horizontal_radius, horizontal_radius, 0));
            expand_part_plate_list_box.merge(plate_list_box.max + scale * Vec3d(horizontal_radius, horizontal_radius, 0));
        }
    }
    for (const GLVolume *volume : m_volumes.volumes) {
        if (!m_apply_zoom_to_volumes_filter || ((volume != nullptr) && volume->zoom_to_volumes)) {
            const auto v_bb     = volume->transformed_bounding_box();
            // A broken transformation must not blow the box up and blank the view; 1e8 mm is 100 km.
            if (!v_bb.min.allFinite() || !v_bb.max.allFinite() || v_bb.min.cwiseAbs().maxCoeff() > 1e8 || v_bb.max.cwiseAbs().maxCoeff() > 1e8)
                continue;
            if (is_limit && !expand_part_plate_list_box.overlap(v_bb))
                continue;
            bb.merge(v_bb);
        }
    }
    return bb;
}

BoundingBoxf3 GLCanvas3D::scene_bounding_box() const
{
    BoundingBoxf3 bb = volumes_bounding_box();
    bb.merge(m_bed.extended_bounding_box());
    double h = m_bed.build_volume().printable_height();
    //FIXME why -h?
    bb.min.z() = std::min(bb.min.z(), -h);
    bb.max.z() = std::max(bb.max.z(), h);

    //BBS merge plate scene bounding box
    if (m_canvas_type == ECanvasType::CanvasView3D) {
        PartPlateList& plate = wxGetApp().plater()->get_partplate_list();
        bb.merge(plate.get_bounding_box());
    }

    return bb;
}

BoundingBoxf3 GLCanvas3D::plate_scene_bounding_box(int plate_idx) const
{
    PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(plate_idx);

    BoundingBoxf3 bb = plate->get_bounding_box(true);
    if (m_config != nullptr) {
        double h = m_config->opt_float("printable_height");
        bb.min(2) = std::min(bb.min(2), -h);
        bb.max(2) = std::max(bb.max(2), h);
    }

    return bb;
}

bool GLCanvas3D::is_layers_editing_enabled() const
{
    return m_layers_editing.is_enabled();
}

bool GLCanvas3D::is_layers_editing_allowed() const
{
    return m_layers_editing.is_allowed();
}

void GLCanvas3D::reset_layer_height_profile()
{
    wxGetApp().plater()->take_snapshot("Variable layer height - Reset");
    m_layers_editing.reset_layer_height_profile(*this);
    m_layers_editing.state = LayersEditing::Completed;
    m_dirty = true;
}

void GLCanvas3D::adaptive_layer_height_profile(float quality_factor)
{
    wxGetApp().plater()->take_snapshot("Variable layer height - Adaptive");
    m_layers_editing.adaptive_layer_height_profile(*this, quality_factor);
    m_layers_editing.state = LayersEditing::Completed;
    m_dirty = true;
}

void GLCanvas3D::smooth_layer_height_profile(const HeightProfileSmoothingParams& smoothing_params)
{
    wxGetApp().plater()->take_snapshot("Variable layer height - Smooth all");
    m_layers_editing.smooth_layer_height_profile(*this, smoothing_params);
    m_layers_editing.state = LayersEditing::Completed;
    m_dirty = true;
}

bool GLCanvas3D::is_reload_delayed() const
{
    return m_reload_delayed;
}

void GLCanvas3D::enable_layers_editing(bool enable)
{
    m_layers_editing.set_enabled(enable);
    set_as_dirty();
}

void GLCanvas3D::enable_legend_texture(bool enable)
{
    m_gcode_viewer.enable_legend(enable);
}

void GLCanvas3D::enable_picking(bool enable)
{
    m_picking_enabled = enable;

    // Orca: invalidate hover state when dragging is toggled, otherwise if we turned off dragging
    // while hovering above a volume, the hovering state won't update even if mouse has moved away.
    // Fixes https://github.com/SoftFever/OrcaSlicer/pull/9979#issuecomment-3065575889
    m_hover_volume_idxs.clear();
}

void GLCanvas3D::enable_moving(bool enable)
{
    m_moving_enabled = enable;
}

void GLCanvas3D::enable_gizmos(bool enable)
{
    m_gizmos.set_enabled(enable);
}

void GLCanvas3D::enable_selection(bool enable)
{
    m_selection.set_enabled(enable);
}

void GLCanvas3D::enable_main_toolbar(bool enable)
{
    m_main_toolbar.set_enabled(enable);
}

void GLCanvas3D::reset_select_plate_toolbar_selection() {
    if (m_sel_plate_toolbar.m_all_plates_stats_item)
        m_sel_plate_toolbar.m_all_plates_stats_item->selected = false;
    if (wxGetApp().mainframe)
        wxGetApp().mainframe->update_slice_print_status(MainFrame::eEventSliceUpdate, true, true);
}

void GLCanvas3D::enable_select_plate_toolbar(bool enable)
{
    m_sel_plate_toolbar.set_enabled(enable);
}

void GLCanvas3D::enable_assemble_view_toolbar(bool enable)
{
    m_assemble_view_toolbar.set_enabled(enable);
}

void GLCanvas3D::enable_return_toolbar(bool enable)
{
    m_return_toolbar.set_enabled(enable);
}

void GLCanvas3D::enable_separator_toolbar(bool enable)
{
    m_separator_toolbar.set_enabled(enable);
}

void GLCanvas3D::enable_dynamic_background(bool enable)
{
    m_dynamic_background_enabled = enable;
}

void GLCanvas3D::allow_multisample(bool allow)
{
    m_multisample_allowed = allow;
}

bool GLCanvas3D::has_mouse_capture() const {
    return m_canvas != nullptr && m_canvas->HasCapture();
}

void GLCanvas3D::zoom_to_bed()
{
    BoundingBoxf3 box = m_bed.build_volume().bounding_volume();
    box.min.z() = 0.0;
    box.max.z() = 0.0;
    _zoom_to_box(box, DefaultCameraZoomToBedMarginFactor);
}

void GLCanvas3D::zoom_to_volumes()
{
    m_apply_zoom_to_volumes_filter = true;
    _zoom_to_box(volumes_bounding_box());
    m_apply_zoom_to_volumes_filter = false;
}

void GLCanvas3D::zoom_to_selection()
{
    if (!m_selection.is_empty())
        _zoom_to_box(m_selection.get_bounding_box());
}

void GLCanvas3D::zoom_to_gcode()
{
    _zoom_to_box(m_gcode_viewer.get_paths_bounding_box(), 1.05);
}

void GLCanvas3D::zoom_to_plate(int plate_idx)
{
    BoundingBoxf3 box;
    if (plate_idx == REQUIRES_ZOOM_TO_ALL_PLATE) {
        box = wxGetApp().plater()->get_partplate_list().get_bounding_box();
        box.min.z() = 0.0;
        box.max.z() = 0.0;
        _zoom_to_box(box, DefaultCameraZoomToPlateMarginFactor);
    } else {
        PartPlate* plate = nullptr;
        if (plate_idx == REQUIRES_ZOOM_TO_CUR_PLATE) {
            plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
        }else {
            assert(plate_idx >= 0 && plate_idx < wxGetApp().plater()->get_partplate_list().get_plate_count());
            plate = wxGetApp().plater()->get_partplate_list().get_plate(plate_idx);
        }
        box = plate->get_bounding_box(true);
        box.min.z() = 0.0;
        box.max.z() = 0.0;
        _zoom_to_box(box, DefaultCameraZoomToPlateMarginFactor);
    }
}

void GLCanvas3D::ZoomToFit()
{
    select_view("plate");

    if (!m_selection.is_empty())
    {
        zoom_to_selection();
        return;
    }

    if (m_canvas_type == ECanvasType::CanvasAssembleView)
    {
        zoom_to_volumes();
        return;
    }

    zoom_to_bed();
}

void GLCanvas3D::select_view(const std::string& direction)
{
    wxGetApp().plater()->get_camera().select_view(direction);
    if (m_canvas != nullptr)
        m_canvas->Refresh();
}

void GLCanvas3D::select_plate()
{
    wxGetApp().plater()->get_partplate_list().select_plate_view();
    if (m_canvas != nullptr)
        m_canvas->Refresh();
}

void GLCanvas3D::update_volumes_colors_by_extruder()
{
    if (m_config != nullptr)
        m_volumes.update_colors_by_extruder(m_config);
}

bool GLCanvas3D::is_collapse_toolbar_on_left() const
{
    auto state = wxGetApp().plater()->get_sidebar_docking_state();
    return state == Sidebar::Left;
}

float GLCanvas3D::get_collapse_toolbar_width() const
{
    GLToolbar& collapse_toolbar = wxGetApp().plater()->get_collapse_toolbar();
    const auto state            = wxGetApp().plater()->get_sidebar_docking_state();

    return state != Sidebar::None ? collapse_toolbar.get_width() : 0;
}

float GLCanvas3D::get_collapse_toolbar_height() const
{
    GLToolbar& collapse_toolbar = wxGetApp().plater()->get_collapse_toolbar();
    const auto state            = wxGetApp().plater()->get_sidebar_docking_state();

    return state != Sidebar::None ? collapse_toolbar.get_height() : 0;
}

bool GLCanvas3D::make_current_for_postinit() {
    return _set_current();
}

bool GLCanvas3D::ensure_gl_ready()
{
    if (m_canvas == nullptr || m_context == nullptr)
        return false;
    // Prefer the visible canvas's context: on GTK, SetCurrent on a hidden/unrealized canvas
    // fails (blank 3MF / phone / U1 thumbnails). Canvases share one wxGLContext (OpenGLManager).
    // Fall back to this canvas, which is fine on MSW even if never shown (wxGLCanvasBase::SetCurrent).
    if (!_set_shown_canvas_current())
        return false;
    // glewInit + framebuffer-type detection + shader compilation; must follow the make-current and
    // precede ANY GLEW-dispatched call.
    if (!wxGetApp().init_opengl())
        return false;
    if (!m_initialized) {
        // ImGui::NewFrame() asserts on the default DisplaySize of (-1,-1) and a never-laid-out canvas
        // is tiny: publish something usable once (the offscreen paths never call new_frame()).
        const Size cnv = get_canvas_size();
        wxGetApp().imgui()->set_display_size(std::max(10.0f, float(cnv.get_width())), std::max(10.0f, float(cnv.get_height())));
        // EDGE (core profile): this first initialisation runs outside any frame (thumbnails, the G-code
        // preview's first load at the first slice): drain what came before, then name what it leaves.
        report_frame_gl_errors("off-screen first initialisation (errors from before it)");
        if (!init())
            return false;
        // init() flips m_initialized and on_idle() then runs update_notifications(), which measures
        // text with ImGui; on the desktop render() has always called imgui->new_frame() (font atlas
        // + texture) before that could happen. Establish the font the same way: one empty frame.
        ImGuiWrapper* imgui = wxGetApp().imgui();
        imgui->set_frame_owner(this);
        imgui->new_frame();
        imgui->render();
        report_frame_gl_errors("off-screen first initialisation");
    }
    return true;
}

void GLCanvas3D::reset_gcode_toolpaths()
{
    // GCodeViewer::reset() -> glDeleteBuffers; deleting against the wrong or no context leaks VRAM.
    // Prefer the shown canvas: it shares this context, and a hidden canvas's SetCurrent fails on GTK
    // (Preview hidden on Prepare, or both canvases hidden on Stream).
    _set_shown_canvas_current();
    m_gcode_viewer.reset();
}

void GLCanvas3D::render(bool only_init)
{
    if (m_in_render) {
        // if called recursively, return
        m_dirty = true;
        return;
    }

    m_in_render = true;
    ++s_frames_in_progress;
    Slic3r::ScopeGuard in_render_guard([this]() { m_in_render = false; --s_frames_in_progress; });
    (void)in_render_guard;

    if (m_canvas == nullptr)
        return;

    //BBS: add enable_render
    if (!m_enable_render)
        return;
    // Project strip P4 (owner crash 2026-11-07, two Recent projects back to back): a Plater is built with no app Plater
    // set (MainFrame::create_project_plater, as at startup), and its constructor's update() renders the Assemble canvas.
    // At startup GL is not ready yet so that render returned early; with GL up it reached init() ->
    // on_change_color_mode() -> wxGetApp().plater()->get_notification_manager() on null. Nothing renders until a Plater
    // is the app's (the canvas initialises at its first render once shown).
    if (wxGetApp().plater() == nullptr)
        return;

    // ensures this canvas is current and initialized
    if (!_is_shown_on_screen())
        return;
    if (!_set_current()) {
        wxGetApp().get_opengl_manager().report_make_current_failure(*m_canvas, m_context);
        return;
    }
    if (!wxGetApp().init_opengl())
        return;

    if (!is_initialized() && !init())
        return;
    if (m_canvas_type == ECanvasType::CanvasView3D  && m_gizmos.get_current_type() == GLGizmosManager::Undefined) {
        enable_return_toolbar(false);
    }
    if (!m_main_toolbar.is_enabled())
        m_gcode_viewer.init(wxGetApp().get_mode(), wxGetApp().preset_bundle);
    // EDGE (core profile): render(true) returns below without a frame, so report what the
    // initialisation left here rather than in whatever drains next (a thumbnail, at the first slice).
    if (only_init)
        report_frame_gl_errors("initialisation (render only_init)");

    if (! m_bed.build_volume().valid()) {
        // this happens at startup when no data is still saved under <>\AppData\Roaming\Slic3rPE
        post_event(SimpleEvent(EVT_GLCANVAS_UPDATE_BED_SHAPE));
        return;
    }

    if (only_init)
        return;

    // Showcase: its own frame (backdrop, floor, world-fixed light, safe frame). None of the editing
    // passes below run on this canvas.
    if (m_canvas_type == ECanvasType::CanvasShowcase) {
        if (m_showcase_renderer != nullptr)
            m_showcase_renderer->render_frame();
        return;
    }

    // Edge, MCP port: render_and_capture()'s frame goes to a framebuffer object, not to the window.
    if (m_frame_capture != nullptr && !_begin_frame_capture())
        return;

    const Size& cnv_size = get_canvas_size();
    // Probably due to different order of events on Linux/GTK2, when one switched from 3D scene
    // to preview, this was called before canvas had its final size. It reported zero width
    // and the viewport was set incorrectly, leading to tripping glAsserts further down
    // the road (in apply_projection). That's why the minimum size is forced to 10.
    Camera& camera = wxGetApp().plater()->get_camera();
    camera.set_viewport(0, 0, std::max(10u, (unsigned int)cnv_size.get_width()), std::max(10u, (unsigned int)cnv_size.get_height()));
    camera.apply_viewport();

    if (camera.requires_zoom_to_bed) {
        zoom_to_bed();
        _resize((unsigned int)cnv_size.get_width(), (unsigned int)cnv_size.get_height());
        camera.requires_zoom_to_bed = false;
    }

    if (camera.requires_zoom_to_plate > REQUIRES_ZOOM_TO_PLATE_IDLE) {
        zoom_to_plate(camera.requires_zoom_to_plate);
        _resize((unsigned int)cnv_size.get_width(), (unsigned int)cnv_size.get_height());
        camera.requires_zoom_to_plate = REQUIRES_ZOOM_TO_PLATE_IDLE;
    }

    if (camera.requires_zoom_to_volumes) {
        zoom_to_volumes();
        _resize((unsigned int)cnv_size.get_width(), (unsigned int)cnv_size.get_height());
        camera.requires_zoom_to_volumes = false;
    }

    camera.apply_projection(_max_bounding_box(true, true, true));
    camera.UpdateFrustum();
    wxGetApp().imgui()->set_frame_owner(this);
    wxGetApp().imgui()->new_frame();
    if (m_canvas_type == ECanvasType::CanvasPreview)
        _place_preview_panels();
    _place_page_tabs();

    // Edge, MCP port: no picking in a captured frame. It reads single pixels back, which a multisampled
    // framebuffer object does not allow, and a capture must not change what is hovered.
    if (m_picking_enabled && m_frame_capture == nullptr) {
        if (m_rectangle_selection.is_dragging())
            // picking pass using rectangle selection
            _rectangular_selection_picking_pass();
        //BBS: enable picking when no volumes for partplate logic
        //else if (!m_volumes.empty())
        else {
            // regular picking pass
            _picking_pass();

#if ENABLE_RAYCAST_PICKING_DEBUG
            ImGuiWrapper& imgui = *wxGetApp().imgui();
            imgui.begin(std::string("Hit result"), ImGuiWindowFlags_AlwaysAutoResize);
            imgui.text("Picking disabled");
            imgui.end();
#endif // ENABLE_RAYCAST_PICKING_DEBUG
        }
    }

    const ESelectionHighlightMode highlightMode = ResolveSelectionHighlightMode();

    // Per-pass timings live in the existing Render statistics window (D2).
    // Hidden (the default) is a bool check + no-op Scope ctors — no queries, no glFlush.
    const bool show_render_stats = wxGetApp().plater()->is_render_statistic_dialog_visible();
    if (m_frame_profiler_armed && !show_render_stats) {
        m_frame_profiler->reset();
        m_frame_profiler_armed = false;
    }
    if (show_render_stats) {
        m_frame_profiler_armed = true;
        m_frame_profiler->begin_frame();
    }

    // draw scene
    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    // Orca #14702: invalidate the shadow map each frame; only the View3D path below rebuilds it, so the
    // Preview / Assemble canvases never sample a stale map with an outdated light matrix.
    m_shadow_map_valid = false;
    _render_background();

    //BBS add partplater rendering logic
    bool only_current = false, only_body = false, show_axes = true, no_partplate = false;
    bool show_grid = true;
    GLGizmosManager::EType gizmo_type = m_gizmos.get_current_type();
    if (!m_main_toolbar.is_enabled()) {
        //only_body = true;
        only_current = true;
    }
    else if ((gizmo_type == GLGizmosManager::FdmSupports) || (gizmo_type == GLGizmosManager::Seam) || (gizmo_type == GLGizmosManager::MmSegmentation) || (gizmo_type == GLGizmosManager::FuzzySkin)
             || (gizmo_type == GLGizmosManager::PaintSplit) || (gizmo_type == GLGizmosManager::Inset) || (gizmo_type == GLGizmosManager::NoTopLayers) || _is_below_plate_view_active())
        no_partplate = true;
    else if (gizmo_type == GLGizmosManager::BrimEars && !camera.is_looking_downward())
        show_grid = false;

    // Ultra: "Hide other plates while moving" (design option A). Recomputed from scratch every
    // frame - it is render state only, so switching the active plate or finishing a drag onto
    // another plate re-targets the hide on the next frame with no extra call sites. It ORs into
    // the existing only_current trigger rather than replacing it.
    if (apply_plate_focus_hide())
        only_current = true;
    else
        clear_plate_focus_hide();

    /* view3D render*/
    int hover_id = (m_hover_plate_idxs.size() > 0)?m_hover_plate_idxs.front():-1;
    if (m_canvas_type == ECanvasType::CanvasView3D) {
        // Orca #13704: with the realistic view's shadows on, the bed and plates are drawn first, the
        // shadows are cast onto them, and the objects follow. Without them the order is unchanged.
        // No plate (a painting gizmo hides it), no shadow on it.
        const bool plate_first = !no_partplate && _is_realistic_shadows_enabled();
        const auto render_opaque = [&]() {
            //BBS: add outline logic
            {
                FrameProfiler::Scope scope(*m_frame_profiler, "objects");
                _render_objects(GLVolumeCollection::ERenderType::Opaque, !m_gizmos.is_running());
                _render_below_plate_volumes();
            }
            _render_sla_slices();
            _render_selection();
        };
        if (!plate_first)
            render_opaque();
        {
            FrameProfiler::Scope scope(*m_frame_profiler, "bed");
            if (!no_partplate)
                _render_bed(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), show_axes);
            // Orca #16681: the painting gizmos hide the bed mesh on purpose and draw the plate instead, so the
            // plate list is the only bed reference in the scene while the below-plate view is active.
            if (!no_partplate || _is_below_plate_view_active()) //BBS: add outline logic
                _render_platelist(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), only_current, only_body, hover_id, true, show_grid, m_plate_focus_visible_plates);
        }
        if (plate_first) {
            {
                FrameProfiler::Scope scope(*m_frame_profiler, "shadows");
                // Orca #14702: depth pass for object-on-object and self shadows (sampled by the object
                // shaders below), and the shadow on the plate.
                _render_shadows(camera.get_view_matrix(), camera.get_projection_matrix());
            }
            render_opaque();
        }
        {
            FrameProfiler::Scope scope(*m_frame_profiler, "transparent");
            _render_objects(GLVolumeCollection::ERenderType::Transparent, !m_gizmos.is_running());
        }
    }
    /* preview render */
    else if (m_canvas_type == ECanvasType::CanvasPreview && m_render_preview) {
        {
            FrameProfiler::Scope scope(*m_frame_profiler, "objects");
            _render_objects(GLVolumeCollection::ERenderType::Opaque, !m_gizmos.is_running());
            _render_sla_slices();
            _render_selection();
        }
        {
            FrameProfiler::Scope scope(*m_frame_profiler, "bed");
            _render_bed(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), show_axes);
            _render_platelist(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), only_current, true, hover_id);
        }
        {
            FrameProfiler::Scope scope(*m_frame_profiler, "gcode");
            // BBS: GUI refactor: add canvas size as parameters
            _render_gcode(cnv_size.get_width(), cnv_size.get_height());
        }
    }
    /* assemble render*/
    else if (m_canvas_type == ECanvasType::CanvasAssembleView) {
        //BBS: add outline logic
        if (m_show_world_axes) {
            m_axes.render();
        }
        {
            FrameProfiler::Scope scope(*m_frame_profiler, "objects");
            _render_objects(GLVolumeCollection::ERenderType::Opaque, !m_gizmos.is_running());
            _render_selection();
        }
        {
            FrameProfiler::Scope scope(*m_frame_profiler, "bed");
            //_render_bed(camera.get_view_matrix(), camera.get_projection_matrix(), !camera.is_looking_downward(), show_axes);
            _render_plane();
        }
        //BBS: add outline logic insteadof selection under assemble view
        //_render_selection();
        // BBS: add outline logic
        {
            FrameProfiler::Scope scope(*m_frame_profiler, "transparent");
            _render_objects(GLVolumeCollection::ERenderType::Transparent, !m_gizmos.is_running());
        }
    }

    if (highlightMode == ESelectionHighlightMode::UnifiedFramebuffer)
    {
        CompositeSelectionHighlight();
    }
    else if (highlightMode == ESelectionHighlightMode::StencilFallback)
    {
        RenderSelectionStencilFallback();
    }

    _render_sequential_clearance();
    _render_surface_collision();
    _render_color_pattern_overlay();
#if ENABLE_RENDER_SELECTION_CENTER
    _render_selection_center();
#endif // ENABLE_RENDER_SELECTION_CENTER

    // sidebar hints need to be rendered before the gizmos because the depth buffer
    // could be invalidated by the following gizmo render methods
    _render_selection_sidebar_hints();
    {
        FrameProfiler::Scope scope(*m_frame_profiler, "gizmos");
        _render_current_gizmo();
    }

#if ENABLE_RAYCAST_PICKING_DEBUG
    if (m_picking_enabled && !m_mouse.dragging && !m_gizmos.is_dragging() && !m_rectangle_selection.is_dragging())
        m_scene_raycaster.render_hit(camera);
#endif // ENABLE_RAYCAST_PICKING_DEBUG

#if ENABLE_SHOW_CAMERA_TARGET
    _render_camera_target();
#endif // ENABLE_SHOW_CAMERA_TARGET

    if (m_picking_enabled && m_rectangle_selection.is_dragging())
        m_rectangle_selection.render(*this);

    // Orca #13704: ambient occlusion of the realistic view, before the markers and the anti-aliasing.
    if (_is_ssao_enabled()) {
        FrameProfiler::Scope scope(*m_frame_profiler, "ssao");
        _render_ssao_pass(static_cast<unsigned int>(cnv_size.get_width()), static_cast<unsigned int>(cnv_size.get_height()));
    }

    // Orca #16291: center of mass markers, over the scene and under the anti-aliasing and the overlays.
    m_center_of_mass.render(*this);

    // Orca #13538: screen-space anti-aliasing of the 3D scene, before the ImGui overlays.
    if (_is_fxaa_enabled()) {
        FrameProfiler::Scope scope(*m_frame_profiler, "fxaa");
        _render_fxaa_pass(static_cast<unsigned int>(cnv_size.get_width()), static_cast<unsigned int>(cnv_size.get_height()));
    }

    // draw overlays
    {
        FrameProfiler::Scope scope(*m_frame_profiler, "overlays");
        _render_overlays();
    }

    // Orca #13538: the counter is read once per frame and shared by the overlay and the statistics dialog.
    const int current_fps = m_render_stats.get_fps_and_reset_if_needed();
    if (_is_fps_overlay_enabled())
        _render_fps_overlay(current_fps);

    if (show_render_stats) {
        ImGui::ShowMetricsWindow();

        ImGuiWrapper& imgui = *wxGetApp().imgui();
        imgui.begin(std::string("Render statistics"), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
        imgui.text("FPS (SwapBuffers() calls per second):");
        ImGui::SameLine();
        imgui.text(std::to_string(current_fps));
        ImGui::Separator();
        imgui.text("Compressed textures:");
        ImGui::SameLine();
        imgui.text(OpenGLManager::are_compressed_textures_supported() ? "supported" : "not supported");
        imgui.text("Max texture size:");
        ImGui::SameLine();
        imgui.text(std::to_string(OpenGLManager::get_gl_info().get_max_tex_size()));
        ImGui::Separator();
        imgui.text("Per-pass timings (smoothed):");
        imgui.text(std::string("GPU timer queries: ") + m_frame_profiler->gpu_timer_mode_label());
        const std::vector<FrameTimingSection> &passes = m_frame_profiler->sections();
        if (passes.empty()) {
            imgui.text("Collecting...");
        } else {
            const bool show_gpu = m_frame_profiler->gpu_queries_active();
            double     cpu_total = 0.0;
            double     gpu_total = 0.0;
            for (const FrameTimingSection &pass : passes) {
                cpu_total += pass.cpu_ms;
                gpu_total += pass.gpu_ms;
                if (show_gpu)
                    imgui.text((boost::format("%-12s  CPU %6.2f ms  GPU %6.2f ms") % pass.name % pass.cpu_ms % pass.gpu_ms).str());
                else
                    imgui.text((boost::format("%-12s  CPU %6.2f ms") % pass.name % pass.cpu_ms).str());
            }
            if (show_gpu)
                imgui.text((boost::format("%-12s  CPU %6.2f ms  GPU %6.2f ms") % "total" % cpu_total % gpu_total).str());
            else
                imgui.text((boost::format("%-12s  CPU %6.2f ms") % "total" % cpu_total).str());
        }
        imgui.end();
    }

#if ENABLE_PROJECT_DIRTY_STATE_DEBUG_WINDOW
    if (wxGetApp().is_editor() && wxGetApp().plater()->is_view3D_shown())
        wxGetApp().plater()->render_project_state_debug_window();
#endif // ENABLE_PROJECT_DIRTY_STATE_DEBUG_WINDOW

#if ENABLE_CAMERA_STATISTICS
    camera.debug_render();
#endif // ENABLE_CAMERA_STATISTICS

#if ENABLE_IMGUI_STYLE_EDITOR
    if (wxGetApp().get_mode() == ConfigOptionMode::comDevelop)
        _render_style_editor();
#endif


    std::string tooltip;

	// Negative coordinate means out of the window, likely because the window was deactivated.
	// In that case the tooltip should be hidden.
    if (m_mouse.position.x() >= 0. && m_mouse.position.y() >= 0. || has_mouse_capture()) { // ORCA continue to capture mouse pos mid drag
        if (tooltip.empty())
            tooltip = m_layers_editing.get_tooltip(*this);

	    if (tooltip.empty())
	        tooltip = m_gizmos.get_tooltip();

	    if (tooltip.empty())
	        tooltip = m_main_toolbar.get_tooltip();

        //BBS: GUI refactor: GLToolbar
        if (tooltip.empty())
            tooltip = m_assemble_view_toolbar.get_tooltip();

	    if (tooltip.empty())
            tooltip = wxGetApp().plater()->get_collapse_toolbar().get_tooltip();

        // BBS
#if 0
	    if (tooltip.empty())
            tooltip = wxGetApp().plater()->get_view_toolbar().get_tooltip();
#endif
    }

    set_tooltip(tooltip);

    if (m_tooltip_enabled)
        m_tooltip.render(m_mouse.position, *this);

    wxGetApp().plater()->get_mouse3d_controller().render_settings_dialog(*this);

    if (m_canvas_type != ECanvasType::CanvasAssembleView) {
        float right_margin = SLIDER_DEFAULT_RIGHT_MARGIN;
        float bottom_margin = SLIDER_DEFAULT_BOTTOM_MARGIN;
        if (m_canvas_type == ECanvasType::CanvasPreview) {
            float scale_factor = get_scale();
#ifdef WIN32
            int dpi = get_dpi_for_window(wxGetApp().GetTopWindow());
            scale_factor *= (float) dpi / (float) DPI_DEFAULT;
#endif // WIN32
            right_margin = SLIDER_RIGHT_MARGIN * scale_factor * GCODE_VIEWER_SLIDER_SCALE;
            bottom_margin = SLIDER_BOTTOM_MARGIN * scale_factor * GCODE_VIEWER_SLIDER_SCALE;
        }
        // From the bottom up: a column of the sidebar that ends in the upper half is not in the way; one at the bottom, and the
        // view cube beside it, are passed above when there is no room for a notice beside them.
        const bool  preview  = m_canvas_type == ECanvasType::CanvasPreview;
        const float canvas_w = float(get_canvas_size().get_width()), canvas_h = float(get_canvas_size().get_height());
        const float bottom   = get_panels_bottom(), middle = 0.5f * bottom;
        float       low      = bottom;
        // In Preview beside the layers slider, and beside the columns next to or below it.
        const auto  preview_right = [&](float low) {
            if (_preview_panels_beside())
                return canvas_w - get_panels_right() + right_margin;
            const float beside_columns = get_covered_right(middle, low) + SLIDER_DEFAULT_RIGHT_MARGIN;
            return m_page_tabs.inset(SettingsPageTabs::Side::Right) + (m_preview_panels.left ? beside_columns : std::max(right_margin, beside_columns));
        };
        if (get_covered_left(middle, bottom) + get_covered_right(middle, bottom) > 0.f) {
            float cube = wxGetApp().show_3d_navigator() ? 128.f * get_scale() : 0.f;
#ifdef WIN32
            cube *= float(get_dpi_for_window(wxGetApp().GetTopWindow())) / float(DPI_DEFAULT);
#endif // WIN32
            const float     button  = 2.5f * ImGui::GetFontSize(), gap = cube / 16.f;
            const CubePlace place   = _cube_place(cube, button, gap);
            const bool      beside  = place.buttons_x > place.left + cube;
            const float     top     = beside ? place.bottom - cube : place.buttons_y;
            const float     corner  = place.left + cube + (beside ? 3.f * (button + gap) : 0.f);
            const float     slider  = preview && m_preview_panels.left ? _layers_slider_right() : 0.f;
            const auto      room    = [&](float low) {
                return canvas_w - std::max(get_covered_left(middle, low), low > top ? corner : slider) - (preview ? preview_right(low) : get_covered_right(middle, low));
            };
            while (low > middle && room(low) < 26.f * ImGui::GetFontSize())
                low -= 10.f * get_scale();
            if (low <= middle)
                low = bottom;
        }
        bottom_margin += canvas_h - low;
        right_margin = preview ? preview_right(low) : right_margin + canvas_w - (get_free_right() + get_covered_right() - get_covered_right(middle, low));
        wxGetApp().plater()->get_notification_manager()->render_notifications(*this, get_overlay_window_width(), bottom_margin, right_margin);
        wxGetApp().plater()->get_dailytips()->render();
    }

    {
        FrameProfiler::Scope scope(*m_frame_profiler, "imgui");
        wxGetApp().imgui()->render();
    }

    // EDGE (core profile): release builds do not check GL calls (glsafe is a no-op), so read the
    // error flag once per frame and log what a frame left behind, with the canvas and the open
    // gizmo, within OpenGLManager's per-session budget. The first clean frame of each canvas is
    // logged too, so a user log shows the renderer came up without errors.
    report_frame_gl_errors("frame");

    // Edge, MCP port: a captured frame is read back and never presented.
    if (m_frame_capture != nullptr) {
        _end_frame_capture();
        report_frame_gl_errors("frame capture");
        if (show_render_stats)
            m_frame_profiler->end_frame();
        return;
    }

    // Code run from inside this frame - a modal dialog a gizmo opened from its ImGui panel, a
    // synchronous paint of another canvas - may have made a different surface current. Bind this one
    // again before presenting, so the swap is not issued against a window the context no longer
    // belongs to: on Mesa/X11 that is a fatal BadMatch, not the no-op it is on other platforms. Draws
    // already issued before this point cannot be redirected - only this swap is protected.
    if (_set_current()) {
        m_canvas->SwapBuffers();
        if (show_render_stats)
            m_frame_profiler->end_frame();
        m_render_stats.increment_fps_counter();
    } else {
        // Logged once: if the rebind fails it does so every frame, and a warning per frame would
        // bury everything else.
        static bool rebind_failure_logged = false;
        if (!rebind_failure_logged) {
            rebind_failure_logged = true;
            BOOST_LOG_TRIVIAL(warning) << "GLCanvas3D: could not rebind the GL context to this canvas before "
                                          "SwapBuffers(); the frame is not presented";
        }
        if (show_render_stats)
            m_frame_profiler->end_frame();
    }
}

bool GLCanvas3D::render_and_capture(std::vector<unsigned char>& rgb, int& width, int& height, std::string& err)
{
    rgb.clear();
    width = height = 0;
    if (m_in_render) {
        err = "The 3D view is in the middle of drawing a frame (a dialog was opened from it); capture the window instead";
        return false;
    }
    if (m_canvas == nullptr || !_is_shown_on_screen()) {
        err = "The 3D view is not shown; switch to its tab first";
        return false;
    }
    if (m_canvas_type == ECanvasType::CanvasShowcase) {
        err = "The Showcase view draws its own frame, which is not captured yet";
        return false;
    }
    // A change that takes more than one frame to show (an ImGui window sizing itself to new content, a camera
    // that was asked to zoom) is drawn by the idle loop's next frames. A capture is often the first frame after
    // the change, so two ordinary frames go to the window first.
    render();
    render();
    FrameCapture capture;
    capture.rgb     = &rgb;
    m_frame_capture = &capture;
    Slic3r::ScopeGuard reset([this, &capture]() {
        m_frame_capture = nullptr;
        // A frame that threw between _begin_frame_capture() and _end_frame_capture() left the capture's buffer
        // bound: the frames after it would be drawn into it and never reach the window.
        if (capture.fbo != 0) {
            ::glBindFramebuffer(GL_FRAMEBUFFER, 0);
            ::glDeleteRenderbuffers(1, &capture.color);
            ::glDeleteRenderbuffers(1, &capture.depth);
            ::glDeleteFramebuffers(1, &capture.fbo);
            capture.fbo = capture.color = capture.depth = 0;
        }
    });
    render();
    if (!capture.done) {
        err = capture.error.empty() ? "The 3D view did not draw a frame" : capture.error;
        rgb.clear();
        return false;
    }
    width  = capture.width;
    height = capture.height;
    return true;
}

bool GLCanvas3D::_begin_frame_capture()
{
    FrameCapture& c = *m_frame_capture;
    if (OpenGLManager::get_framebuffers_type() != OpenGLManager::EFramebufferType::Arb) {
        c.error = "This OpenGL has no framebuffer objects; the 3D view cannot be captured";
        return false;
    }
    const Size size = get_canvas_size();
    c.width  = size.get_width();
    c.height = size.get_height();
    if (c.width < 10 || c.height < 10) {
        c.error = "The 3D view has no size yet";
        return false;
    }
    c.multisample = OpenGLManager::can_multisample();
    GLint max_samples = 0;
    glsafe(::glGetIntegerv(GL_MAX_SAMPLES, &max_samples));
    const GLsizei samples = std::max<GLint>(1, std::min<GLint>(max_samples, 4));

    GLuint fbo = 0, color = 0, depth = 0;
    glsafe(::glGenFramebuffers(1, &fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, fbo));
    glsafe(::glGenRenderbuffers(1, &color));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, color));
    if (c.multisample)
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, c.width, c.height));
    else
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, c.width, c.height));
    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color));
    glsafe(::glGenRenderbuffers(1, &depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, depth));
    if (c.multisample)
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, c.width, c.height));
    else
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, c.width, c.height));
    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, 0));
    c.fbo   = fbo;
    c.color = color;
    c.depth = depth;
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        c.error = "The framebuffer for the capture is not complete";
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
        glsafe(::glDeleteRenderbuffers(1, &color));
        glsafe(::glDeleteRenderbuffers(1, &depth));
        glsafe(::glDeleteFramebuffers(1, &fbo));
        c.fbo = c.color = c.depth = 0;
        return false;
    }
    return true;
}

void GLCanvas3D::_end_frame_capture()
{
    FrameCapture& c = *m_frame_capture;
    const int     w = c.width, h = c.height;
    std::vector<unsigned char> pixels(size_t(w) * size_t(h) * 4);
    GLuint fbo = c.fbo, color = c.color, depth = c.depth;
    bool   read = false;
    if (c.multisample) {
        // A multisampled buffer is not read directly: resolve it into a plain one first.
        GLuint resolve_fbo = 0, resolve_color = 0;
        glsafe(::glGenFramebuffers(1, &resolve_fbo));
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, resolve_fbo));
        glsafe(::glGenRenderbuffers(1, &resolve_color));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, resolve_color));
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h));
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, resolve_color));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, 0));
        if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
            glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo));
            glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo));
            glsafe(::glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST));
            glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo));
            glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*)pixels.data()));
            read = true;
        } else
            c.error = "The framebuffer for the capture's resolve is not complete";
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
        glsafe(::glDeleteRenderbuffers(1, &resolve_color));
        glsafe(::glDeleteFramebuffers(1, &resolve_fbo));
    } else {
        // Read from the capture's buffer whatever the frame left bound for reading.
        glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo));
        glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*)pixels.data()));
        read = true;
    }
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
    glsafe(::glDeleteRenderbuffers(1, &color));
    glsafe(::glDeleteRenderbuffers(1, &depth));
    glsafe(::glDeleteFramebuffers(1, &fbo));
    c.fbo = c.color = c.depth = 0;
    if (!read)
        return;
    // OpenGL rows run bottom-up.
    c.rgb->resize(size_t(w) * size_t(h) * 3);
    unsigned char* rgb = c.rgb->data();
    for (int y = 0; y < h; ++y) {
        const unsigned char* src = pixels.data() + size_t(h - 1 - y) * size_t(w) * 4;
        for (int x = 0; x < w; ++x, src += 4, rgb += 3) {
            rgb[0] = src[0];
            rgb[1] = src[1];
            rgb[2] = src[2];
        }
    }
    c.done = true;
}

static const char* gl_canvas_type_name(GLCanvas3D::ECanvasType type)
{
    switch (type) {
    case GLCanvas3D::ECanvasType::CanvasView3D:       return "Prepare (3D)";
    case GLCanvas3D::ECanvasType::CanvasPreview:      return "Preview";
    case GLCanvas3D::ECanvasType::CanvasAssembleView: return "Assemble";
    case GLCanvas3D::ECanvasType::CanvasShowcase:     return "Showcase";
    default:                                          return "unknown canvas";
    }
}

void GLCanvas3D::report_frame_gl_errors(const char* pass)
{
    const GLenum first_error = ::glGetError();
    if (first_error == GL_NO_ERROR) {
        if (!m_gl_clean_frame_logged && std::strcmp(pass, "frame") == 0) {
            m_gl_clean_frame_logged = true;
            BOOST_LOG_TRIVIAL(warning) << "OpenGL: first " << gl_canvas_type_name(m_canvas_type) << " frame rendered without GL errors ("
                                       << (OpenGLManager::get_gl_info().is_core_profile() ? "core" : "compatibility/legacy") << " profile)";
        }
        return;
    }
    std::string where = std::string("in a ") + gl_canvas_type_name(m_canvas_type) + " " + pass;
    if (const GLGizmoBase* gizmo = m_gizmos.get_current(); gizmo != nullptr)
        where += " with gizmo " + gizmo->get_icon_filename();
    OpenGLManager::report_gl_errors(where, first_error);
}

void GLCanvas3D::report_thumbnail_entry_gl_errors(unsigned int w, unsigned int h, bool for_picking)
{
    const GLenum first_error = ::glGetError();
    if (first_error == GL_NO_ERROR)
        return;
    OpenGLManager::report_gl_errors(std::string("before a thumbnail (") + std::to_string(w) + "x" + std::to_string(h) +
                                        (for_picking ? ", picking" : "") + "; raised outside any frame since the last check)",
                                    first_error);
}

void GLCanvas3D::render_thumbnail(ThumbnailData &         thumbnail_data,
                                  unsigned int            w,
                                  unsigned int            h,
                                  const ThumbnailsParams &thumbnail_params,
                                  Camera::EType           camera_type,
                                  bool                    use_top_view,
                                  bool                    for_picking,
                                  bool                    ban_light)
{
    render_thumbnail(thumbnail_data, w, h, thumbnail_params, m_volumes, camera_type, use_top_view, for_picking, ban_light);
}

void GLCanvas3D::render_thumbnail(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
                                  const GLVolumeCollection &volumes,
                                  Camera::EType             camera_type,
                                  bool                      use_top_view,
                                  bool                      for_picking,
                                  bool                      ban_light)
{
    std::vector<ColorRGBA> colors = ::get_extruders_colors();
    render_thumbnail(thumbnail_data, w, h, thumbnail_params, volumes, colors, camera_type, use_top_view, for_picking, ban_light);
}

void GLCanvas3D::render_thumbnail(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
                                  const GLVolumeCollection &volumes,
                                  std::vector<ColorRGBA>&   extruder_colors,
                                  Camera::EType             camera_type,
                                  bool                      use_top_view,
                                  bool                      for_picking,
                                  bool                      ban_light)
{
    // Ultra: reached from Plater::update_all_plate_thumbnails and the phone API with no render pass
    // around it; on a never-shown window nothing else makes a context current or inits OpenGL.
    if (!ensure_gl_ready())
        return;
    GLShaderProgram* shader = nullptr;
    if (for_picking)
        shader = wxGetApp().get_shader("flat");
    else
        shader = wxGetApp().get_shader("thumbnail");
    ModelObjectPtrs& model_objects = GUI::wxGetApp().model().objects;
    switch (OpenGLManager::get_framebuffers_type())
    {
    case OpenGLManager::EFramebufferType::Arb:
        { render_thumbnail_framebuffer(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects, volumes, extruder_colors, shader, camera_type,
                                     use_top_view, for_picking, ban_light);
        break;
    }
    case OpenGLManager::EFramebufferType::Ext:
        { render_thumbnail_framebuffer_ext(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects, volumes, extruder_colors, shader, camera_type,
                                         use_top_view, for_picking, ban_light);
        break;
    }
    default:
        { render_thumbnail_legacy(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects, volumes, extruder_colors, shader, camera_type);
        break;
    }
    }
    // EDGE (core profile): thumbnails render off-screen, outside any frame; check them on their own.
    report_frame_gl_errors(for_picking ? "thumbnail (picking)" : "thumbnail");
}

// New named-viewpoint overload (pure addition). Mirrors the overload above but threads a
// ThumbnailView through to the framebuffer helpers instead of the bool use_top_view.
// use_top_view is forced false here; render_thumbnail_internal maps view==Iso back to the
// legacy iso branch, so the only behavioral difference from the overload above is the
// ability to select TopFront/Left/Right/Top/Bottom/Front/Rear. Legacy GL path ignores view
// (consistent with legacy ignoring use_top_view today).
void GLCanvas3D::render_thumbnail(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
                                  const GLVolumeCollection &volumes,
                                  std::vector<ColorRGBA>&   extruder_colors,
                                  Camera::EType             camera_type,
                                  ThumbnailView             view,
                                  bool                      for_picking,
                                  bool                      ban_light)
{
    // Ultra: reached from Plater::update_all_plate_thumbnails and the phone API with no render pass
    // around it; on a never-shown window nothing else makes a context current or inits OpenGL.
    if (!ensure_gl_ready())
        return;
    GLShaderProgram* shader = nullptr;
    if (for_picking)
        shader = wxGetApp().get_shader("flat");
    else
        shader = wxGetApp().get_shader("thumbnail");
    ModelObjectPtrs& model_objects = GUI::wxGetApp().model().objects;
    switch (OpenGLManager::get_framebuffers_type())
    {
    case OpenGLManager::EFramebufferType::Arb:
        { render_thumbnail_framebuffer(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects, volumes, extruder_colors, shader, camera_type,
                                     /*use_top_view=*/false, for_picking, ban_light, view);
        break;
    }
    case OpenGLManager::EFramebufferType::Ext:
        { render_thumbnail_framebuffer_ext(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects, volumes, extruder_colors, shader, camera_type,
                                         /*use_top_view=*/false, for_picking, ban_light, view);
        break;
    }
    default:
        { render_thumbnail_legacy(thumbnail_data, w, h, thumbnail_params, wxGetApp().plater()->get_partplate_list(), model_objects, volumes, extruder_colors, shader, camera_type);
        break;
    }
    }
    report_frame_gl_errors(for_picking ? "thumbnail (picking)" : "thumbnail");
}

//BBS
void GLCanvas3D::select_curr_plate_all()
{
    m_selection.add_curr_plate();
    m_dirty = true;
}

void GLCanvas3D::select_object_from_idx(std::vector<int>& object_idxs) {
    m_selection.add_object_from_idx(object_idxs);
    m_dirty = true;
}

//BBS
void GLCanvas3D::remove_curr_plate_all()
{
    m_selection.remove_curr_plate();
    m_dirty = true;
}

void GLCanvas3D::update_plate_thumbnails()
{
    // Edge: the pictures are new, so the buttons are out of date even when the toolbar has drawn them already. During a
    // frame they stay for the next idle event: the toolbar itself calls Plater::update(), which ends here, from its buttons.
    m_sel_plate_toolbar.needs_rebuild = true;
    _update_imgui_select_plate_toolbar();
}

void GLCanvas3D::select_all()
{
    if (!m_gizmos.is_allow_select_all()) {
        return;
    }
    m_selection.add_all();
    m_dirty = true;
}

void GLCanvas3D::deselect_all()
{
    m_selection.remove_all();
    // BBS
    //wxGetApp().obj_manipul()->set_dirty();
    m_gizmos.reset_all_states();
    m_gizmos.update_data();
    post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
}

void GLCanvas3D::exit_gizmo() {
    if (m_gizmos.get_current_type() != GLGizmosManager::Undefined) {
        m_gizmos.reset_all_states();
        m_gizmos.update_data();
    }
}

void GLCanvas3D::set_selected_visible(bool visible)
{
    for (unsigned int i : m_selection.get_volume_idxs()) {
        GLVolume* volume = const_cast<GLVolume*>(m_selection.get_volume(i));
        volume->visible = visible;
        volume->color.a(visible ? 1.f : GLVolume::MODEL_HIDDEN_COL.a());
        volume->render_color.a(volume->color.a());
        volume->force_native_color = !visible;
    }
}

void GLCanvas3D::delete_selected()
{
    m_selection.erase();
}

void GLCanvas3D::ensure_on_bed(unsigned int object_idx, bool allow_negative_z)
{
    //BBS if asseble view canvas
    if (m_canvas_type == ECanvasType::CanvasAssembleView) {
        return;
    }

    if (allow_negative_z)
        return;

    typedef std::map<std::pair<int, int>, double> InstancesToZMap;
    InstancesToZMap instances_min_z;

    // Orca #11801 / #15465: deleting a part of an object with Auto-Drop off does not move the object.
    if (m_model != nullptr && object_idx < m_model->objects.size() && !m_model->objects[object_idx]->auto_drop)
        return;

    for (GLVolume* volume : m_volumes.volumes) {
        if (volume->object_idx() == (int)object_idx && !volume->is_modifier) {
            double min_z = volume->transformed_convex_hull_bounding_box().min.z();
            std::pair<int, int> instance = std::make_pair(volume->object_idx(), volume->instance_idx());
            InstancesToZMap::iterator it = instances_min_z.find(instance);
            if (it == instances_min_z.end())
                it = instances_min_z.insert(InstancesToZMap::value_type(instance, DBL_MAX)).first;

            it->second = std::min(it->second, min_z);
        }
    }

    for (GLVolume* volume : m_volumes.volumes) {
        std::pair<int, int> instance = std::make_pair(volume->object_idx(), volume->instance_idx());
        InstancesToZMap::iterator it = instances_min_z.find(instance);
        if (it != instances_min_z.end())
            volume->set_instance_offset(Z, volume->get_instance_offset(Z) - it->second);
    }
}


std::vector<double> GLCanvas3D::get_volumes_print_zs(bool active_only) const
{
    return m_volumes.get_current_print_zs(active_only);
}

void GLCanvas3D::set_volumes_z_range(const std::array<double, 2>& range)
{
    m_volumes.set_range(range[0] - 1e-6, range[1] + 1e-6);
}

std::vector<int> GLCanvas3D::load_object(const ModelObject& model_object, int obj_idx, std::vector<int> instance_idxs)
{
    if (instance_idxs.empty()) {
        for (unsigned int i = 0; i < model_object.instances.size(); ++i) {
            instance_idxs.emplace_back(i);
        }
    }
    return m_volumes.load_object(&model_object, obj_idx, instance_idxs, m_color_by, m_initialized);
}

std::vector<int> GLCanvas3D::load_object(const Model& model, int obj_idx)
{
    if (0 <= obj_idx && obj_idx < (int)model.objects.size()) {
        const ModelObject* model_object = model.objects[obj_idx];
        if (model_object != nullptr)
            return load_object(*model_object, obj_idx, std::vector<int>());
    }

    return std::vector<int>();
}

void GLCanvas3D::mirror_selection(Axis axis)
{
    TransformationType transformation_type;
    //transformation_type.set_world();
    transformation_type.set_relative();
    m_selection.setup_cache();
    m_selection.mirror(axis, transformation_type);
    do_mirror(L("Mirror Object"));
    // BBS
    //wxGetApp().obj_manipul()->set_dirty();
}

// The ModelVolume behind a GLVolume, or nullptr (wipe towers, SLA supports and pads, stale indices).
static const ModelVolume* picking_model_volume(const GLVolume& v, const Model* model)
{
    if (model == nullptr)
        return nullptr;
    const int object_idx = v.object_idx();
    const int volume_idx = v.volume_idx();
    if (object_idx < 0 || object_idx >= (int)model->objects.size() || volume_idx < 0)
        return nullptr;
    const ModelObject* object = model->objects[object_idx];
    if (object == nullptr || volume_idx >= (int)object->volumes.size())
        return nullptr;
    return object->volumes[volume_idx];
}

static bool is_text_or_svg_volume(const ModelVolume& mv)
{
    return mv.is_text() || mv.emboss_shape.has_value();
}

// Depth tolerance [mm] for a text or SVG part (its emboss depth in world units), -1 for other volumes.
static double emboss_prefer_tolerance(const GLVolume& v, const ModelVolume& mv)
{
    if (!is_text_or_svg_volume(mv))
        return -1.;
    double depth = mv.emboss_shape.has_value() ? mv.emboss_shape->projection.depth : 1.;
    // The depth runs along the volume's local Z; follow any scale of the volume and its instance.
    depth *= (v.world_matrix().linear() * Vec3d::UnitZ()).norm();
    return EmbossPicking::prefer_tolerance_from_depth(depth);
}

// Reload the 3D scene of
// 1) Model / ModelObjects / ModelInstances / ModelVolumes
// 2) Print bed
// 3) SLA support meshes for their respective ModelObjects / ModelInstances
// 4) Wipe tower preview
// 5) Out of bed collision status & message overlay (texture)
void GLCanvas3D::reload_scene(bool refresh_immediately, bool force_full_scene_refresh)
{
    if (m_canvas == nullptr || m_config == nullptr || m_model == nullptr)
        return;

    if (!m_initialized)
        return;

    _set_current();

    m_hover_volume_idxs.clear();

    struct ModelVolumeState {
        ModelVolumeState(const GLVolume* volume) :
            model_volume(nullptr), geometry_id(volume->geometry_id), volume_idx(-1) {}
        ModelVolumeState(const ModelVolume* model_volume, const ObjectID& instance_id, const GLVolume::CompositeID& composite_id) :
            model_volume(model_volume), geometry_id(std::make_pair(model_volume->id().id, instance_id.id)), composite_id(composite_id), volume_idx(-1) {}
        ModelVolumeState(const ObjectID& volume_id, const ObjectID& instance_id) :
            model_volume(nullptr), geometry_id(std::make_pair(volume_id.id, instance_id.id)), volume_idx(-1) {}
        bool new_geometry() const { return this->volume_idx == size_t(-1); }
        const ModelVolume* model_volume;
        // ObjectID of ModelVolume + ObjectID of ModelInstance
        // or timestamp of an SLAPrintObjectStep + ObjectID of ModelInstance
        std::pair<size_t, size_t>   geometry_id;
        GLVolume::CompositeID       composite_id;
        // Volume index in the new GLVolume vector.
        size_t                      volume_idx;
    };
    std::vector<ModelVolumeState> model_volume_state;
    std::vector<ModelVolumeState> aux_volume_state;

    struct GLVolumeState {
        GLVolumeState() :
            volume_idx(size_t(-1)) {}
        GLVolumeState(const GLVolume* volume, unsigned int volume_idx) :
            composite_id(volume->composite_id), volume_idx(volume_idx) {}
        GLVolumeState(const GLVolume::CompositeID &composite_id) :
            composite_id(composite_id), volume_idx(size_t(-1)) {}

        GLVolume::CompositeID       composite_id;
        // Volume index in the old GLVolume vector.
        size_t                      volume_idx;
    };

    // SLA steps to pull the preview meshes for.
	typedef std::array<SLAPrintObjectStep, 3> SLASteps;
    SLASteps sla_steps = { slaposDrillHoles, slaposSupportTree, slaposPad };
    struct SLASupportState {
        std::array<PrintStateBase::StateWithTimeStamp, std::tuple_size<SLASteps>::value> step;
    };
    // State of the sla_steps for all SLAPrintObjects.
    std::vector<SLASupportState>   sla_support_state;

    std::vector<size_t> instance_ids_selected;
    std::vector<size_t> map_glvolume_old_to_new(m_volumes.volumes.size(), size_t(-1));
    std::vector<GLVolumeState> deleted_volumes;
    // BBS
    std::vector<GLVolumeState> deleted_wipe_towers;
    std::vector<GLVolume*> glvolumes_new;
    glvolumes_new.reserve(m_volumes.volumes.size());
    auto model_volume_state_lower = [](const ModelVolumeState& m1, const ModelVolumeState& m2) { return m1.geometry_id < m2.geometry_id; };

    m_reload_delayed = !m_canvas->IsShown() && !refresh_immediately && !force_full_scene_refresh;

    PrinterTechnology printer_technology = current_printer_technology();

    // BBS: support wipe tower for multi-plates
    PartPlateList& ppl = wxGetApp().plater()->get_partplate_list();
    int n_plates = ppl.get_plate_count();
    std::vector<int> volume_idxs_wipe_tower_old(n_plates, -1);

    // Release invalidated volumes to conserve GPU memory in case of delayed refresh (see m_reload_delayed).
    // First initialize model_volumes_new_sorted & model_instances_new_sorted.
    for (int object_idx = 0; object_idx < (int)m_model->objects.size(); ++object_idx) {
        const ModelObject* model_object = m_model->objects[object_idx];
        for (int instance_idx = 0; instance_idx < (int)model_object->instances.size(); ++instance_idx) {
            const ModelInstance* model_instance = model_object->instances[instance_idx];
            for (int volume_idx = 0; volume_idx < (int)model_object->volumes.size(); ++volume_idx) {
                const ModelVolume* model_volume = model_object->volumes[volume_idx];
                if (m_canvas_type == ECanvasType::CanvasAssembleView) {
                    if (model_volume->is_model_part())
                        model_volume_state.emplace_back(model_volume, model_instance->id(), GLVolume::CompositeID(object_idx, volume_idx, instance_idx));
                }
                else {
                    model_volume_state.emplace_back(model_volume, model_instance->id(), GLVolume::CompositeID(object_idx, volume_idx, instance_idx));
                }
            }
        }
    }
    if (printer_technology == ptSLA) {
        const SLAPrint* sla_print = this->sla_print();
#ifndef NDEBUG
        // Verify that the SLAPrint object is synchronized with m_model.
        check_model_ids_equal(*m_model, sla_print->model());
#endif /* NDEBUG */
        sla_support_state.reserve(sla_print->objects().size());
        for (const SLAPrintObject* print_object : sla_print->objects()) {
            SLASupportState state;
            for (size_t istep = 0; istep < sla_steps.size(); ++istep) {
                state.step[istep] = print_object->step_state_with_timestamp(sla_steps[istep]);
                if (state.step[istep].state == PrintStateBase::DONE) {
                    if (!print_object->has_mesh(sla_steps[istep]))
                        // Consider the DONE step without a valid mesh as invalid for the purpose
                        // of mesh visualization.
                        state.step[istep].state = PrintStateBase::INVALID;
                    else if (sla_steps[istep] != slaposDrillHoles)
                        for (const ModelInstance* model_instance : print_object->model_object()->instances)
                            // Only the instances, which are currently printable, will have the SLA support structures kept.
                            // The instances outside the print bed will have the GLVolumes of their support structures released.
                            if (model_instance->is_printable())
                                aux_volume_state.emplace_back(state.step[istep].timestamp, model_instance->id());
                }
            }
            sla_support_state.emplace_back(state);
        }
    }
    std::sort(model_volume_state.begin(), model_volume_state.end(), model_volume_state_lower);
    std::sort(aux_volume_state.begin(), aux_volume_state.end(), model_volume_state_lower);

    // Mixed/physical filament ID normalization is handled in
    // Plater::on_filaments_change() with explicit old->new remap.
    // Mutating MMU painted states here during scene refresh may run before
    // remap and corrupt virtual mixed IDs.

    // Release all ModelVolume based GLVolumes not found in the current Model. Find the GLVolume of a hollowed mesh.
    for (size_t volume_id = 0; volume_id < m_volumes.volumes.size(); ++volume_id) {
        GLVolume* volume = m_volumes.volumes[volume_id];
        ModelVolumeState  key(volume);
        ModelVolumeState* mvs = nullptr;
        if (volume->volume_idx() < 0) {
            auto it = std::lower_bound(aux_volume_state.begin(), aux_volume_state.end(), key, model_volume_state_lower);
            if (it != aux_volume_state.end() && it->geometry_id == key.geometry_id)
                // This can be an SLA support structure that should not be rendered (in case someone used undo
                // to revert to before it was generated). We only reuse the volume if that's not the case.
                if (m_model->objects[volume->composite_id.object_id]->sla_points_status != sla::PointsStatus::NoPoints)
                    mvs = &(*it);
        }
        else {
            auto it = std::lower_bound(model_volume_state.begin(), model_volume_state.end(), key, model_volume_state_lower);
            if (it != model_volume_state.end() && it->geometry_id == key.geometry_id)
                mvs = &(*it);
        }
        // Emplace instance ID of the volume. Both the aux volumes and model volumes share the same instance ID.
        // The wipe tower has its own wipe_tower_instance_id().
        if (m_selection.contains_volume(volume_id)) {
            if (m_canvas_type == ECanvasType::CanvasAssembleView) {
                if (!volume->is_modifier)
                    instance_ids_selected.emplace_back(volume->geometry_id.second);
            }
            else {
                instance_ids_selected.emplace_back(volume->geometry_id.second);
            }
        }
        if (mvs == nullptr || force_full_scene_refresh) {
            // This GLVolume will be released.
            if (volume->is_wipe_tower) {
                // There is only one wipe tower.
                //assert(volume_idx_wipe_tower_old == -1);
                int plate_id = volume->composite_id.object_id - 1000;
                if (plate_id < n_plates)
                    volume_idxs_wipe_tower_old[plate_id] = (int)volume_id;
            }
            if (!m_reload_delayed) {
                deleted_volumes.emplace_back(volume, volume_id);
                // BBS
                if (volume->is_wipe_tower)
                    deleted_wipe_towers.emplace_back(volume, volume_id);
                delete volume;
            }
        }
        else {
            // This GLVolume will be reused.
            volume->set_sla_shift_z(0.0);
            map_glvolume_old_to_new[volume_id] = glvolumes_new.size();
            mvs->volume_idx = glvolumes_new.size();
            glvolumes_new.emplace_back(volume);
            // Update color of the volume based on the current extruder.
            if (mvs->model_volume != nullptr) {
                int extruder_id = mvs->model_volume->extruder_id();
                if (extruder_id != -1)
                    volume->extruder_id = extruder_id;

                volume->is_modifier = !mvs->model_volume->is_model_part();
                volume->set_color(color_from_model_volume(*mvs->model_volume));

                const ModelInstance& instance = *mvs->model_volume->get_object()->instances[mvs->composite_id.instance_id];
                // Follow the instance's printable flag on every reload; the assemble view never shows it.
                if (m_canvas_type != ECanvasType::CanvasAssembleView)
                    volume->printable = instance.printable;

                // updates volumes transformations
                if (m_canvas_type != ECanvasType::CanvasAssembleView) {
                    volume->set_instance_transformation(instance.get_transformation());
                    volume->set_volume_transformation(mvs->model_volume->get_transformation());
                    // updates volumes convex hull
                    if (mvs->model_volume->is_model_part() && ! volume->convex_hull())
                        // Model volume was likely changed from modifier or support blocker / enforcer to a model part.
                        // Only model parts require convex hulls.
                        volume->set_convex_hull(mvs->model_volume->get_convex_hull_shared_ptr());
                    volume->set_offset_to_assembly(Vec3d(0, 0, 0));
                }
                else {
                    volume->set_instance_transformation(instance.get_assemble_transformation());
                    volume->set_volume_transformation(mvs->model_volume->get_transformation());
                    // updates volumes convex hull
                    if (mvs->model_volume->is_model_part() && ! volume->convex_hull())
                        // Model volume was likely changed from modifier or support blocker / enforcer to a model part.
                        // Only model parts require convex hulls.
                        volume->set_convex_hull(mvs->model_volume->get_convex_hull_shared_ptr());
                    volume->set_offset_to_assembly(instance.get_offset_to_assembly());
                }
            }
        }
    }
    sort_remove_duplicates(instance_ids_selected);
    auto deleted_volumes_lower = [](const GLVolumeState &v1, const GLVolumeState &v2) { return v1.composite_id < v2.composite_id; };
    std::sort(deleted_volumes.begin(), deleted_volumes.end(), deleted_volumes_lower);

    //BBS clean hover_volume_idxs
    m_hover_volume_idxs.clear();

    if (m_reload_delayed)
        return;

    // BBS: do not check wipe tower changes
    bool update_object_list = false;
    if (deleted_volumes.size() != deleted_wipe_towers.size())
        update_object_list = true;

    if (m_volumes.volumes != glvolumes_new && !update_object_list) {
        int vol_idx = 0;
        for (; vol_idx < std::min(m_volumes.volumes.size(), glvolumes_new.size()); vol_idx++) {
            if (m_volumes.volumes[vol_idx] != glvolumes_new[vol_idx]) {
                update_object_list = true;
                break;
            }
        }
        for (int temp_idx = vol_idx; temp_idx < m_volumes.volumes.size() && !update_object_list; temp_idx++) {
            // Volumes in m_volumes might not exist anymore, so we cannot
            // directly check if they are is_wipe_towers, for which we do
            // not want to update the object list.  Instead, we do a kind of
            // slow thing of seeing if they were in the deleted list, and if
            // so, if they were a wipe tower.
            bool was_deleted_wipe_tower = false;
            for (int del_idx = 0; del_idx < deleted_wipe_towers.size(); del_idx++) {
                if (deleted_wipe_towers[del_idx].volume_idx == temp_idx) {
                    was_deleted_wipe_tower = true;
                    break;
                }
            }
            if (!was_deleted_wipe_tower) {
                update_object_list = true;
            }
        }
        for (int temp_idx = vol_idx; temp_idx < glvolumes_new.size() && !update_object_list; temp_idx++) {
            if (!glvolumes_new[temp_idx]->is_wipe_tower)
                update_object_list = true;
        }
    }
    m_volumes.volumes = std::move(glvolumes_new);
    for (unsigned int obj_idx = 0; obj_idx < (unsigned int)m_model->objects.size(); ++ obj_idx) {
        const ModelObject &model_object = *m_model->objects[obj_idx];
        for (int volume_idx = 0; volume_idx < (int)model_object.volumes.size(); ++ volume_idx) {
			const ModelVolume &model_volume = *model_object.volumes[volume_idx];
            if (m_canvas_type == ECanvasType::CanvasAssembleView && !model_volume.is_model_part())
                continue;
            for (int instance_idx = 0; instance_idx < (int)model_object.instances.size(); ++ instance_idx) {
				const ModelInstance &model_instance = *model_object.instances[instance_idx];
				ModelVolumeState key(model_volume.id(), model_instance.id());
				auto it = std::lower_bound(model_volume_state.begin(), model_volume_state.end(), key, model_volume_state_lower);
				assert(it != model_volume_state.end() && it->geometry_id == key.geometry_id);
                if (it->new_geometry()) {
                    // New volume.
                    auto it_old_volume = std::lower_bound(deleted_volumes.begin(), deleted_volumes.end(), GLVolumeState(it->composite_id), deleted_volumes_lower);
                    if (it_old_volume != deleted_volumes.end() && it_old_volume->composite_id == it->composite_id)
                        // If a volume changed its ObjectID, but it reuses a GLVolume's CompositeID, maintain its selection.
                        map_glvolume_old_to_new[it_old_volume->volume_idx] = m_volumes.volumes.size();
                    // Note the index of the loaded volume, so that we can reload the main model GLVolume with the hollowed mesh
                    // later in this function.
                    it->volume_idx = m_volumes.volumes.size();
                    m_volumes.load_object_volume(&model_object, obj_idx, volume_idx, instance_idx, m_color_by, m_initialized, m_canvas_type == ECanvasType::CanvasAssembleView);
                    m_volumes.volumes.back()->geometry_id = key.geometry_id;
                    if (m_canvas_type != ECanvasType::CanvasAssembleView)
                        m_volumes.volumes.back()->printable = model_instance.printable;
                    update_object_list = true;
                } else {
					// Recycling an old GLVolume.
					GLVolume &existing_volume = *m_volumes.volumes[it->volume_idx];
                    assert(existing_volume.geometry_id == key.geometry_id);
					// Update the Object/Volume/Instance indices into the current Model.
					if (existing_volume.composite_id != it->composite_id) {
						existing_volume.composite_id = it->composite_id;
						update_object_list = true;
					}
                }
            }
        }
    }
    if (printer_technology == ptSLA) {
        size_t idx = 0;
        const SLAPrint *sla_print = this->sla_print();
		std::vector<double> shift_zs(m_model->objects.size(), 0);
        double relative_correction_z = sla_print->relative_correction().z();
        if (relative_correction_z <= EPSILON)
            relative_correction_z = 1.;
		for (const SLAPrintObject *print_object : sla_print->objects()) {
            SLASupportState   &state        = sla_support_state[idx ++];
            const ModelObject *model_object = print_object->model_object();
            // Find an index of the ModelObject
            int object_idx;
            // There may be new SLA volumes added to the scene for this print_object.
            // Find the object index of this print_object in the Model::objects list.
            auto it = std::find(sla_print->model().objects.begin(), sla_print->model().objects.end(), model_object);
            assert(it != sla_print->model().objects.end());
			object_idx = it - sla_print->model().objects.begin();
			// Cache the Z offset to be applied to all volumes with this object_idx.
			shift_zs[object_idx] = print_object->get_current_elevation() / relative_correction_z;
            // Collect indices of this print_object's instances, for which the SLA support meshes are to be added to the scene.
            // pairs of <instance_idx, print_instance_idx>
			std::vector<std::pair<size_t, size_t>> instances[std::tuple_size<SLASteps>::value];
            for (size_t print_instance_idx = 0; print_instance_idx < print_object->instances().size(); ++ print_instance_idx) {
                const SLAPrintObject::Instance &instance = print_object->instances()[print_instance_idx];
                // Find index of ModelInstance corresponding to this SLAPrintObject::Instance.
				auto it = std::find_if(model_object->instances.begin(), model_object->instances.end(),
                    [&instance](const ModelInstance *mi) { return mi->id() == instance.instance_id; });
                assert(it != model_object->instances.end());
                int instance_idx = it - model_object->instances.begin();
                for (size_t istep = 0; istep < sla_steps.size(); ++ istep)
                    if (sla_steps[istep] == slaposDrillHoles) {
                    	// Hollowing is a special case, where the mesh from the backend is being loaded into the 1st volume of an instance,
                    	// not into its own GLVolume.
                        // There shall always be such a GLVolume allocated.
                        ModelVolumeState key(model_object->volumes.front()->id(), instance.instance_id);
                        auto it = std::lower_bound(model_volume_state.begin(), model_volume_state.end(), key, model_volume_state_lower);
                        assert(it != model_volume_state.end() && it->geometry_id == key.geometry_id);
                        assert(!it->new_geometry());
                        GLVolume &volume = *m_volumes.volumes[it->volume_idx];
                        if (! volume.offsets.empty() && state.step[istep].timestamp != volume.offsets.front()) {
                        	// The backend either produced a new hollowed mesh, or it invalidated the one that the front end has seen.
                            volume.model.reset();
                            if (state.step[istep].state == PrintStateBase::DONE) {
                                TriangleMesh mesh = print_object->get_mesh(slaposDrillHoles);
	                            assert(! mesh.empty());
                                mesh.transform(sla_print->sla_trafo(*m_model->objects[volume.object_idx()]).inverse());
                                volume.model.init_from(mesh);
                                volume.mesh_raycaster = std::make_unique<GUI::MeshRaycaster>(std::make_shared<TriangleMesh>(mesh));
                            }
                            else {
	                        	// Reload the original volume.
                                const TriangleMesh& new_mesh = m_model->objects[volume.object_idx()]->volumes[volume.volume_idx()]->mesh();
                                volume.model.init_from(new_mesh);
                                volume.mesh_raycaster = std::make_unique<GUI::MeshRaycaster>(std::make_shared<TriangleMesh>(new_mesh));
                            }
	                    }
                    	//FIXME it is an ugly hack to write the timestamp into the "offsets" field to not have to add another member variable
                    	// to the GLVolume. We should refactor GLVolume significantly, so that the GLVolume will not contain member variables
                    	// of various concenrs (model vs. 3D print path).
                    	volume.offsets = { state.step[istep].timestamp };
                    }
                    else if (state.step[istep].state == PrintStateBase::DONE) {
                        // Check whether there is an existing auxiliary volume to be updated, or a new auxiliary volume to be created.
						ModelVolumeState key(state.step[istep].timestamp, instance.instance_id.id);
						auto it = std::lower_bound(aux_volume_state.begin(), aux_volume_state.end(), key, model_volume_state_lower);
						assert(it != aux_volume_state.end() && it->geometry_id == key.geometry_id);
                    	if (it->new_geometry()) {
                            // This can be an SLA support structure that should not be rendered (in case someone used undo
                            // to revert to before it was generated). If that's the case, we should not generate anything.
                            if (model_object->sla_points_status != sla::PointsStatus::NoPoints)
                                instances[istep].emplace_back(std::pair<size_t, size_t>(instance_idx, print_instance_idx));
                            else
                                shift_zs[object_idx] = 0.;
                        }
                        else {
                            // Recycling an old GLVolume. Update the Object/Instance indices into the current Model.
                            m_volumes.volumes[it->volume_idx]->composite_id = GLVolume::CompositeID(object_idx, m_volumes.volumes[it->volume_idx]->volume_idx(), instance_idx);
                            m_volumes.volumes[it->volume_idx]->set_instance_transformation(model_object->instances[instance_idx]->get_transformation());
                        }
                    }
            }

            for (size_t istep = 0; istep < sla_steps.size(); ++istep)
                if (!instances[istep].empty())
                    m_volumes.load_object_auxiliary(print_object, object_idx, instances[istep], sla_steps[istep], state.step[istep].timestamp);
        }

		// Shift-up all volumes of the object so that it has the right elevation with respect to the print bed
		for (GLVolume* volume : m_volumes.volumes)
			if (volume->object_idx() < (int)m_model->objects.size() && m_model->objects[volume->object_idx()]->instances[volume->instance_idx()]->is_printable())
				volume->set_sla_shift_z(shift_zs[volume->object_idx()]);
    }

    // BBS
    if (printer_technology == ptFFF && m_config->has("filament_colour") && (m_canvas_type != ECanvasType::CanvasAssembleView)) {
        // Should the wipe tower be visualized ?
        unsigned int filaments_count = (unsigned int)dynamic_cast<const ConfigOptionStrings*>(m_config->option("filament_colour"))->values.size();

        bool wt = dynamic_cast<const ConfigOptionBool*>(m_config->option("enable_prime_tower"))->value;
        // EdgeSlicer print modes: Single, Copy and Mirror print with one filament and no tower (Print::apply).
        if (wt && resolve_print_mode(*m_config).forced())
            wt = false;
        auto co = dynamic_cast<const ConfigOptionEnum<PrintSequence>*>(m_config->option<ConfigOptionEnum<PrintSequence>>("print_sequence"));

        const DynamicPrintConfig &dconfig           = wxGetApp().preset_bundle->prints.get_edited_preset().config;
        auto timelapse_type = dconfig.option<ConfigOptionEnum<TimelapseType>>("timelapse_type");
        bool timelapse_enabled = timelapse_type ? (timelapse_type->value == TimelapseType::tlSmooth) : false;
        // Edge (consistent layer time PR 4): the single-filament time tower (either tower type), by the slicer's rule.
        if (wt && !timelapse_enabled && filaments_count <= 1 && consistent_layer_time_tower_requested(dconfig)) {
            const DynamicPrintConfig full = wxGetApp().preset_bundle->full_config();
            timelapse_enabled = consistent_layer_time_tower_possible(full, 1);
        }

        if (wt && (timelapse_enabled || filaments_count > 1)) {
            // The tower size estimate reads printer- and filament-scope keys, which the print preset
            // does not carry; built once here rather than per plate.
            const DynamicPrintConfig full_config = wxGetApp().preset_bundle->full_config();
            for (int plate_id = 0; plate_id < n_plates; plate_id++) {
                // If print ByObject and there is only one object in the plate, the wipe tower is allowed to be generated.
                PartPlate* part_plate = ppl.get_plate(plate_id);
                if (part_plate->get_print_seq() == PrintSequence::ByObject ||
                    (part_plate->get_print_seq() == PrintSequence::ByDefault && co != nullptr && co->value == PrintSequence::ByObject)) {
                    if (ppl.get_plate(plate_id)->printable_instance_size() != 1)
                        continue;
                }

                DynamicPrintConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
                float x = dynamic_cast<const ConfigOptionFloats*>(proj_cfg.option("wipe_tower_x"))->get_at(plate_id);
                float y = dynamic_cast<const ConfigOptionFloats*>(proj_cfg.option("wipe_tower_y"))->get_at(plate_id);
                // 0 where the tower cannot turn (Bambu Lab Type1), matching Print::apply and the clamp below.
                float a = float(gui_wipe_tower_rotation_deg(full_config));
                Vec3d plate_origin = ppl.get_plate(plate_id)->get_origin();

                if (part_plate->get_objects_on_this_plate().empty()) continue;

                // Body and brim from this plate's own estimate: m_process->fff_print() is the
                // selected plate's, so an auto brim drew every tower with that plate's brim.
                const WipeTowerFootprint footprint = part_plate->estimate_wipe_tower_footprint(full_config);
                // The estimate is also the answer to whether this plate prints a tower;
                // deciding it here as well only gave the two room to drift.
                if (footprint.depth <= 0.) continue;
                float brim_width = float(footprint.brim_width);
                Vec3d wipe_tower_size(footprint.width, footprint.depth, footprint.height);

                // set_default_wipe_tower_pos_for_plate doesn't rerun when painting changes the
                // filament count, so the position is checked again here on every reload.
                if (ppl.settle_wipe_tower(plate_id, full_config)) {
                    x = dynamic_cast<const ConfigOptionFloats*>(proj_cfg.option("wipe_tower_x"))->get_at(plate_id);
                    y = dynamic_cast<const ConfigOptionFloats*>(proj_cfg.option("wipe_tower_y"))->get_at(plate_id);
                }

                int volume_idx_wipe_tower_new = m_volumes.load_wipe_tower_preview(
                    1000 + plate_id, x + plate_origin(0), y + plate_origin(1),
                    (float)wipe_tower_size(0), (float)wipe_tower_size(1), (float)wipe_tower_size(2), a,
                    /*!print->is_step_done(psWipeTower)*/ true, brim_width);
                int volume_idx_wipe_tower_old = volume_idxs_wipe_tower_old[plate_id];
                if (volume_idx_wipe_tower_old != -1)
                    map_glvolume_old_to_new[volume_idx_wipe_tower_old] = volume_idx_wipe_tower_new;
            }
        }
    }

    // Per-object prime towers (PR 5 of tests/design_per_object_prime_towers.md): every tower the plate's Print planned,
    // beside its copy (see PartPlate::update_object_tower_previews), moved along with a copy that moved since.
    m_object_tower_loaded_pos.clear();
    if (printer_technology == ptFFF && m_canvas_type != ECanvasType::CanvasAssembleView) {
        // Turned as the plan and the generator turn them: wipe_tower_rotation_angle on a Type 2 tower (PR 4), 0 on Type 1.
        std::optional<float> tower_angle;
        for (int plate_id = 0; plate_id < n_plates; ++plate_id) {
            PartPlate *part_plate = ppl.get_plate(plate_id);
            if (part_plate == nullptr)
                continue;
            const std::vector<ObjectTowerPreview> &previews = part_plate->object_tower_previews();
            const Vec3d plate_origin = part_plate->get_origin();
            for (size_t slot = 0; slot < previews.size() && slot < size_t(OBJECT_TOWER_SLOTS); ++slot) {
                const ObjectTowerPreview &p = previews[slot];
                if (!p.placed && !p.rejected)
                    continue;
                // The copy, if it is still on this plate.
                const ModelInstance *instance = nullptr;
                for (int obj_idx = 0; obj_idx < int(m_model->objects.size()) && instance == nullptr; ++obj_idx)
                    for (int inst_idx = 0; inst_idx < int(m_model->objects[obj_idx]->instances.size()); ++inst_idx)
                        if (m_model->objects[obj_idx]->instances[inst_idx]->id() == p.instance_id) {
                            if (part_plate->contain_instance(obj_idx, inst_idx))
                                instance = m_model->objects[obj_idx]->instances[inst_idx];
                            break;
                        }
                if (instance == nullptr)
                    continue;
                const Vec3d moved = instance->get_offset() - p.instance_offset;
                const Vec2d pos   = (p.rejected ? p.requested_pos : p.pos) + Vec2d(moved.x(), moved.y());
                const int   id    = object_tower_volume_id(plate_id, int(slot));
                if (!tower_angle)
                    tower_angle = float(gui_wipe_tower_rotation_deg(wxGetApp().preset_bundle->full_config()));
                m_volumes.load_wipe_tower_preview(id, float(pos.x() + plate_origin.x()), float(pos.y() + plate_origin.y()), float(p.width),
                                                  float(p.depth), float(p.height), *tower_angle, true, float(p.brim_width), p.rejected);
                m_object_tower_loaded_pos[id] = pos;
            }
        }
    }

    update_volumes_colors_by_extruder();
	// Update selection indices based on the old/new GLVolumeCollection.
    if (m_selection.get_mode() == Selection::Instance)
        m_selection.instances_changed(instance_ids_selected);
    else
        m_selection.volumes_changed(map_glvolume_old_to_new);

    // @Enrico suggest this solution to preven accessing pointer on caster without data
    m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::Bed);
    m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::Volume);
    m_gizmos.update_data();
    m_gizmos.update_assemble_view_data();
    m_gizmos.refresh_on_off_state();

    // Update the toolbar
    //BBS: notify the PartPlateList to reload all objects
    if (update_object_list)
        post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));

    //BBS:exclude the assmble view
    // Showcase: the same objects as Prepare; it leaves the warnings to Prepare's canvas.
    if (m_canvas_type != ECanvasType::CanvasAssembleView && m_canvas_type != ECanvasType::CanvasShowcase) {
        _set_warning_notification_if_needed(EWarning::GCodeConflict);
        // checks for geometry outside the print volume to render it accordingly
        if (!m_volumes.empty()) {
            ModelInstanceEPrintVolumeState state;
            const bool contained_min_one = m_volumes.check_outside_state(m_bed.build_volume(), &state);
            const bool partlyOut = (state == ModelInstanceEPrintVolumeState::ModelInstancePVS_Partly_Outside);
            const bool fullyOut = (state == ModelInstanceEPrintVolumeState::ModelInstancePVS_Fully_Outside);

            _set_warning_notification(EWarning::ObjectClashed, partlyOut);
            //BBS: turn off the warning when fully outside
            //_set_warning_notification(EWarning::ObjectOutside, fullyOut);
            if (printer_technology != ptSLA || !contained_min_one)
                _set_warning_notification(EWarning::SlaSupportsOutside, false);

            // Snapmaker: 螺旋抬升边界警告 - 无论模型是否超出边界都检测
            if (contained_min_one) {
                _set_warning_notification(EWarning::SpiralLiftNearBoundary, _is_any_volume_near_boundary_for_spiral_lift());
            } else {
                _set_warning_notification(EWarning::SpiralLiftNearBoundary, false);
            }

            post_event(Event<bool>(EVT_GLCANVAS_ENABLE_ACTION_BUTTONS,
                contained_min_one && !m_model->objects.empty() && !partlyOut));
        }
        else {
            _set_warning_notification(EWarning::ObjectOutside, false);
            _set_warning_notification(EWarning::ObjectClashed, false);
            _set_warning_notification(EWarning::SlaSupportsOutside, false);
            _set_warning_notification(EWarning::SpiralLiftNearBoundary, false);  // Snapmaker: 清空警告
            post_event(Event<bool>(EVT_GLCANVAS_ENABLE_ACTION_BUTTONS, false));
        }
    }

    refresh_camera_scene_box();

    if (m_selection.is_empty()) {
        // If no object is selected, deactivate the active gizmo, if any
        // Otherwise it may be shown after cleaning the scene (if it was active while the objects were deleted)
        m_gizmos.reset_all_states();
        // BBS
#if 0
        // If no object is selected, reset the objects manipulator on the sidebar
        // to force a reset of its cache
        auto manip = wxGetApp().obj_manipul();
        if (manip != nullptr)
            manip->set_dirty();
#endif
    }

    // refresh bed raycasters for picking
    if (m_canvas_type == ECanvasType::CanvasView3D) {
        wxGetApp().plater()->get_partplate_list().register_raycasters_for_picking(*this);
    }

    // refresh volume raycasters for picking
    for (size_t i = 0; i < m_volumes.volumes.size(); ++i) {
        const GLVolume* v = m_volumes.volumes[i];
        assert(v->mesh_raycaster != nullptr);
        std::shared_ptr<SceneRaycasterItem> raycaster = add_raycaster_for_picking(SceneRaycaster::EType::Volume, i, *v->mesh_raycaster, v->world_matrix());
        raycaster->set_active(v->is_active);
        // Text and SVG parts win near-ties against the rest of their own object (EmbossPicking.hpp).
        const ModelVolume* mv = picking_model_volume(*v, m_model);
        raycaster->set_pick_owner(v->object_idx(), v->instance_idx(),
                                  mv != nullptr ? emboss_prefer_tolerance(*v, *mv) : -1.);
    }

    // refresh gizmo elements raycasters for picking
    GLGizmoBase* curr_gizmo = m_gizmos.get_current();
    if (curr_gizmo != nullptr)
        curr_gizmo->unregister_raycasters_for_picking();
    m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::Gizmo);
    m_scene_raycaster.remove_raycasters(SceneRaycaster::EType::FallbackGizmo);
    if (curr_gizmo != nullptr && !m_selection.is_empty())
        curr_gizmo->register_raycasters_for_picking();

    // Ultra: volumes were rebuilt; re-apply Ghost/Hidden view modes.
    apply_object_view_modes();

    // and force this canvas to be redrawn.
    m_dirty = true;
}

void GLCanvas3D::load_shells(const Print& print, bool force_previewing)
{
    if (m_initialized)
    {
        // Continue even if make-current fails: skipping would leave stale shell buffers,
        // matching today's behaviour (D-w1-07a). Do not bail like ensure_gl_ready().
        _set_shown_canvas_current();
        m_gcode_viewer.load_shells(print, m_initialized, force_previewing);
        m_gcode_viewer.update_shells_color_by_extruder(m_config);
        report_frame_gl_errors("preview shells load");
    }
}

void GLCanvas3D::set_shell_transparence(float alpha){
    m_gcode_viewer.set_shell_transparency(alpha);

}
//BBS: add only gcode mode
void GLCanvas3D::load_gcode_preview(const GCodeProcessorResult& gcode_result, const std::vector<std::string>& str_tool_colors,
    const std::vector<std::string>& str_color_print_colors, bool only_gcode, bool skip_toolpaths)
{
    // GCodeViewer::init()/load() create GL buffers and textures directly, and this is called from
    // Preview::load_print_as_fff outside any render pass (a hidden instance never renders).
    // OrcaSlicer #17441: without a current context the OpenGL functions were never loaded.
    // Edge's ensure_gl_ready() already make-currents and calls init_opengl().
    if (!ensure_gl_ready())
        return;
    PartPlateList& partplate_list = wxGetApp().plater()->get_partplate_list();
    PartPlate* plate = partplate_list.get_curr_plate();
    const std::vector<BoundingBoxf3>& exclude_bounding_box = plate->get_exclude_areas();

    //BBS: init is called in GLCanvas3D.render()
    //when load gcode directly, it is too late
    m_gcode_viewer.init(wxGetApp().get_mode(), wxGetApp().preset_bundle);
    m_gcode_viewer.enable_legend(true);
    m_gcode_viewer.load_as_gcode(gcode_result, *this->fff_print(), str_tool_colors, str_color_print_colors, wxGetApp().plater()->build_volume(),
        exclude_bounding_box, wxGetApp().get_mode(), only_gcode, skip_toolpaths);
    m_gcode_layers_times_cache = m_gcode_viewer.get_layers_times();
    m_gcode_viewer.get_moves_slider()->SetHigherValue(m_gcode_viewer.get_moves_slider()->GetMaxValue());

    if (wxGetApp().is_editor()) {
        //BBS: always load shell at preview, do this in load_shells
        //m_gcode_viewer.update_shells_color_by_extruder(m_config);
        _set_warning_notification_if_needed(EWarning::ToolHeightOutside);
        _set_warning_notification_if_needed(EWarning::ToolpathOutside);
        _set_warning_notification_if_needed(EWarning::GCodeConflict);
    }

    // EDGE (core profile): outside any frame too (Preview::load_print_as_fff).
    report_frame_gl_errors("G-code preview load");
    set_as_dirty();
    request_extra_frame();
}

void GLCanvas3D::load_sla_preview()
{
    const SLAPrint* print = sla_print();
    if (m_canvas != nullptr && print != nullptr) {
        _set_current();
	    // Release OpenGL data before generating new data.
	    reset_volumes();
        _load_sla_shells();
        _update_sla_shells_outside_state();
        _set_warning_notification_if_needed(EWarning::SlaSupportsOutside);
    }
}

/*void GLCanvas3D::load_preview(const std::vector<std::string>& str_tool_colors, const std::vector<CustomGCode::Item>& color_print_values)
{
    const Print *print = this->fff_print();
    if (print == nullptr)
        return;

    _set_current();

    // Release OpenGL data before generating new data.
    this->reset_volumes();

    const BuildVolume &build_volume = m_bed.build_volume();
    // (libvgcode stage 3: the sliced-not-exported preview is libvgcode::convert(Print, ...))

    _set_warning_notification_if_needed(EWarning::ToolpathOutside);
}*/

static void ctrl_key_released();

void GLCanvas3D::bind_event_handlers()
{
    if (m_canvas != nullptr) {
        m_canvas->Bind(wxEVT_SIZE, &GLCanvas3D::on_size, this);
        m_canvas->Bind(wxEVT_IDLE, &GLCanvas3D::on_idle, this);
        m_canvas->Bind(wxEVT_CHAR, &GLCanvas3D::on_char, this);
        m_canvas->Bind(wxEVT_KEY_DOWN, &GLCanvas3D::on_key, this);
        m_canvas->Bind(wxEVT_KEY_UP, &GLCanvas3D::on_key, this);
        m_canvas->Bind(wxEVT_MOUSEWHEEL, &GLCanvas3D::on_mouse_wheel, this);
        m_canvas->Bind(wxEVT_TIMER, &GLCanvas3D::on_timer, this);
        m_canvas->Bind(EVT_GLCANVAS_RENDER_TIMER, &GLCanvas3D::on_render_timer, this);
        m_toolbar_highlighter.set_timer_owner(m_canvas, 0);
        m_canvas->Bind(EVT_GLCANVAS_TOOLBAR_HIGHLIGHTER_TIMER, [this](wxTimerEvent&) { m_toolbar_highlighter.blink(); });
        m_gizmo_highlighter.set_timer_owner(m_canvas, 0);
        m_canvas->Bind(EVT_GLCANVAS_GIZMO_HIGHLIGHTER_TIMER, [this](wxTimerEvent&) { m_gizmo_highlighter.blink(); });
        m_canvas->Bind(wxEVT_LEFT_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_LEFT_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_MIDDLE_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_MIDDLE_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_RIGHT_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_RIGHT_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_MOTION, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_ENTER_WINDOW, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_LEAVE_WINDOW, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_LEFT_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_MIDDLE_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_RIGHT_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Bind(wxEVT_PAINT, &GLCanvas3D::on_paint, this);
        m_canvas->Bind(wxEVT_SET_FOCUS, &GLCanvas3D::on_set_focus, this);
        m_canvas->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& evt) {
                ImGui::SetWindowFocus(nullptr);
                // KEY_UP may never arrive after Alt+Tab; do not treat the next Ctrl press as a repeat.
                ctrl_key_released();
                render();
                evt.Skip();
            });
        // ORCA If the mouse capture is lost while a button is held (Alt+Tab, dialog, lock screen), the button-up
        // never arrives and ImGui keeps the widget active. Cancel the interaction: clear the active widget
        // before releasing the buttons so the release is not taken as a click.
        m_canvas->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) {
                if (GImGui != nullptr) {
                    ImGui::ClearActiveID();
                    ImGuiIO& io = ImGui::GetIO();
                    for (bool& down : io.MouseDown)
                        down = false;
                }
                m_navigator_dragging = false;
                m_mouse.down_on_toolbar = false;
                render();
            });
        m_event_handlers_bound = true;

        m_canvas->Bind(wxEVT_GESTURE_PAN, &GLCanvas3D::on_gesture, this);
        m_canvas->Bind(wxEVT_GESTURE_ZOOM, &GLCanvas3D::on_gesture, this);
        m_canvas->Bind(wxEVT_GESTURE_ROTATE, &GLCanvas3D::on_gesture, this);
        m_canvas->EnableTouchEvents(wxTOUCH_ZOOM_GESTURE | wxTOUCH_ROTATE_GESTURE);
#if __WXOSX__
        initGestures(m_canvas->GetHandle(), m_canvas); // for UIPanGestureRecognizer allowedScrollTypesMask
#endif
    }
}

void GLCanvas3D::unbind_event_handlers()
{
    if (m_canvas != nullptr && m_event_handlers_bound) {
        m_canvas->Unbind(wxEVT_SIZE, &GLCanvas3D::on_size, this);
        m_canvas->Unbind(wxEVT_IDLE, &GLCanvas3D::on_idle, this);
        m_canvas->Unbind(wxEVT_CHAR, &GLCanvas3D::on_char, this);
        m_canvas->Unbind(wxEVT_KEY_DOWN, &GLCanvas3D::on_key, this);
        m_canvas->Unbind(wxEVT_KEY_UP, &GLCanvas3D::on_key, this);
        m_canvas->Unbind(wxEVT_MOUSEWHEEL, &GLCanvas3D::on_mouse_wheel, this);
        m_canvas->Unbind(wxEVT_TIMER, &GLCanvas3D::on_timer, this);
        m_canvas->Unbind(EVT_GLCANVAS_RENDER_TIMER, &GLCanvas3D::on_render_timer, this);
        m_canvas->Unbind(wxEVT_LEFT_DOWN, &GLCanvas3D::on_mouse, this);
		m_canvas->Unbind(wxEVT_LEFT_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_MIDDLE_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_MIDDLE_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_RIGHT_DOWN, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_RIGHT_UP, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_MOTION, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_ENTER_WINDOW, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_LEAVE_WINDOW, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_LEFT_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_MIDDLE_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_RIGHT_DCLICK, &GLCanvas3D::on_mouse, this);
        m_canvas->Unbind(wxEVT_PAINT, &GLCanvas3D::on_paint, this);
        m_canvas->Unbind(wxEVT_SET_FOCUS, &GLCanvas3D::on_set_focus, this);
        m_event_handlers_bound = false;

        m_canvas->Unbind(wxEVT_GESTURE_PAN, &GLCanvas3D::on_gesture, this);
        m_canvas->Unbind(wxEVT_GESTURE_ZOOM, &GLCanvas3D::on_gesture, this);
        m_canvas->Unbind(wxEVT_GESTURE_ROTATE, &GLCanvas3D::on_gesture, this);
    }
}

void GLCanvas3D::on_size(wxSizeEvent& evt)
{
    m_dirty = true;
}

void GLCanvas3D::on_idle(wxIdleEvent& evt)
{
    if (!m_initialized)
        return;

    m_dirty |= m_main_toolbar.update_items_state();
    //BBS: GUI refactor: GLToolbar
    m_dirty |= m_assemble_view_toolbar.update_items_state();
    // BBS
    //m_dirty |= wxGetApp().plater()->get_view_toolbar().update_items_state();
    m_dirty |= wxGetApp().plater()->get_collapse_toolbar().update_items_state();
    _update_imgui_select_plate_toolbar();
    bool mouse3d_controller_applied = wxGetApp().plater()->get_mouse3d_controller().apply(wxGetApp().plater()->get_camera());
    m_dirty |= mouse3d_controller_applied;
    m_dirty |= wxGetApp().plater()->get_notification_manager()->update_notifications(*this);
    auto gizmo = wxGetApp().plater()->get_view3D_canvas3D()->get_gizmos_manager().get_current();
    if (gizmo != nullptr) m_dirty |= gizmo->update_items_state();
#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    // ImGuiWrapper::m_requires_extra_frame may have been set by a render made outside of the OnIdle mechanism
    bool imgui_requires_extra_frame = wxGetApp().imgui()->requires_extra_frame();
    m_dirty |= imgui_requires_extra_frame;
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT

    if (!m_dirty)
        return;

#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    // this needs to be done here.
    // during the render launched by the refresh the value may be set again
    wxGetApp().imgui()->reset_requires_extra_frame();
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT

    // Orca #13538: FPS cap. Too early for the next frame: keep m_dirty and let the render timer bring
    // the next idle event. Edge: no evt.RequestMore() here (Orca has one), which would spin the idle
    // loop at full CPU until the frame time is up.
    if (const int fps_cap = _get_effective_fps_cap(); fps_cap > 0) {
        const auto now            = std::chrono::steady_clock::now();
        const auto min_frame_time = std::chrono::duration<double>(1.0 / static_cast<double>(fps_cap));
        const auto elapsed        = now - m_last_frame_start_time;
        if (elapsed < min_frame_time) {
            const int wait_ms = std::max(1, static_cast<int>(std::ceil(std::chrono::duration<double, std::milli>(min_frame_time - elapsed).count())));
            schedule_extra_frame(wait_ms);
            return;
        }
        // Pace by frame-start interval so rendering time is part of the target budget.
        m_last_frame_start_time = now;
    }

    _refresh_if_shown_on_screen();

#if ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
    if (m_extra_frame_requested || mouse3d_controller_applied || imgui_requires_extra_frame || wxGetApp().imgui()->requires_extra_frame()) {
#else
    if (m_extra_frame_requested || mouse3d_controller_applied) {
        m_dirty = true;
#endif // ENABLE_ENHANCED_IMGUI_SLIDER_FLOAT
        m_extra_frame_requested = false;
        evt.RequestMore();
    }
    else
        m_dirty = false;
}

void GLCanvas3D::on_char(wxKeyEvent& evt)
{
    if (!m_initialized)
        return;

    // see include/wx/defs.h enum wxKeyCode
    int keyCode = evt.GetKeyCode();
    int ctrlMask = wxMOD_CONTROL;
    int shiftMask = wxMOD_SHIFT;

    auto imgui = wxGetApp().imgui();
    if (imgui->update_key_data(evt)) {
        render();
        return;
    }

    // Showcase never edits the model: the editing shortcuts (filament keys, arrange, delete, ...)
    // must not reach it. Ctrl+0..6 pick a view, I/O zoom.
    if (m_canvas_type == ECanvasType::CanvasShowcase) {
        if ((evt.GetModifiers() & ctrlMask) != 0) {
            switch (keyCode) {
            case '0': select_view("plate"); break;
            case '1': select_view("top"); break;
            case '2': select_view("bottom"); break;
            case '3': select_view("front"); break;
            case '4': select_view("rear"); break;
            case '5': select_view("left"); break;
            case '6': select_view("right"); break;
            default: evt.Skip(); break;
            }
        } else if (keyCode == 'I' || keyCode == 'i')
            _update_camera_zoom(1.0);
        else if (keyCode == 'O' || keyCode == 'o')
            _update_camera_zoom(-1.0);
        else
            evt.Skip();
        m_dirty = true;
        return;
    }

    bool is_in_painting_mode = false;
    GLGizmoPainterBase *current_gizmo_painter = dynamic_cast<GLGizmoPainterBase *>(get_gizmos_manager().get_current());
    if (current_gizmo_painter != nullptr) {
        is_in_painting_mode = true;
    }

    //BBS: add orient deactivate logic
    if (keyCode == WXK_ESCAPE
        && (_deactivate_arrange_menu() || _deactivate_orient_menu()))
        return;

    // Edge: Esc closes the quick view options flyout first.
    if (keyCode == WXK_ESCAPE && m_view_options_open) {
        m_view_options_open = false;
        set_as_dirty();
        request_extra_frame();
        return;
    }

    if (m_gizmos.on_char(evt))
        return;

    if ((evt.GetModifiers() & ctrlMask) != 0) {
        // CTRL is pressed
        switch (keyCode) {
#ifdef __APPLE__
        case 'a':
        case 'A':
#else /* __APPLE__ */
        case WXK_CONTROL_A:
#endif /* __APPLE__ */
            if (!is_in_painting_mode && !m_layers_editing.is_enabled())
                post_event(SimpleEvent(EVT_GLCANVAS_SELECT_ALL));
        break;
#ifdef __APPLE__
        case 'c':
        case 'C':
#else /* __APPLE__ */
        case WXK_CONTROL_C:
#endif /* __APPLE__ */
            if (!is_in_painting_mode)
                post_event(SimpleEvent(EVT_GLTOOLBAR_COPY));
        break;
#ifdef __APPLE__
        case 'm':
        case 'M':
#else /* __APPLE__ */
        case WXK_CONTROL_M:
#endif /* __APPLE__ */
        {
#ifdef _WIN32
            if (wxGetApp().app_config->get("use_legacy_3DConnexion") == "true") {
#endif //_WIN32
#ifdef __APPLE__
            // On OSX use Cmd+Shift+M to "Show/Hide 3Dconnexion devices settings dialog"
            if ((evt.GetModifiers() & shiftMask) != 0) {
#endif // __APPLE__
                Mouse3DController& controller = wxGetApp().plater()->get_mouse3d_controller();
                controller.show_settings_dialog(!controller.is_settings_dialog_shown());
                m_dirty = true;
#ifdef __APPLE__
            }
            else
            // and Cmd+M to minimize application
                wxGetApp().mainframe->Iconize();
#endif // __APPLE__
#ifdef _WIN32
            }
#endif //_WIN32
            break;
        }
#ifdef __APPLE__
        case 'v':
        case 'V':
#else /* __APPLE__ */
        case WXK_CONTROL_V:
#endif /* __APPLE__ */
            if (!is_in_painting_mode)
                post_event(SimpleEvent(EVT_GLTOOLBAR_PASTE));
        break;

#ifdef __APPLE__
        case 'x':
        case 'X':
#else /* __APPLE__ */
        case WXK_CONTROL_X:
#endif /* __APPLE__ */
            if (!is_in_painting_mode)
                post_event(SimpleEvent(EVT_GLTOOLBAR_CUT));
        break;

#ifdef __APPLE__
        case 'f':
        case 'F':
#else /* __APPLE__ */
        case WXK_CONTROL_F:
#endif /* __APPLE__ */
            break;


#ifdef __APPLE__
        case 'y':
        case 'Y':
#else /* __APPLE__ */
        case WXK_CONTROL_Y:
#endif /* __APPLE__ */
            if (m_canvas_type == CanvasView3D || m_canvas_type == CanvasAssembleView) {
                post_event(SimpleEvent(EVT_GLCANVAS_REDO));
            }
        break;
#ifdef __APPLE__
        case 'z':
        case 'Z':
#else /* __APPLE__ */
        case WXK_CONTROL_Z:
#endif /* __APPLE__ */
            // only support redu/undo in CanvasView3D
            if (m_canvas_type == CanvasView3D || m_canvas_type == CanvasAssembleView) {
                post_event(SimpleEvent(EVT_GLCANVAS_UNDO));
            }
        break;

        // BBS
#ifdef __APPLE__
        case 'E':
        case 'e':
#else /* __APPLE__ */
        case WXK_CONTROL_E:
#endif /* __APPLE__ */
        { m_labels.show(!m_labels.is_shown()); m_dirty = true; break; }
        case '0': {
            select_view("plate");
            zoom_to_bed();
            break; }
        case '1': { select_view("top"); break; }
        case '2': { select_view("bottom"); break; }
        case '3': { select_view("front"); break; }
        case '4': { select_view("rear"); break; }
        case '5': { select_view("left"); break; }
        case '6': { select_view("right"); break; }
        case '7': { select_plate(); break; }

        //case WXK_BACK:
        //case WXK_DELETE:
#ifdef __APPLE__
        case 'd':
        case 'D':
#else /* __APPLE__ */
        case WXK_CONTROL_D:
#endif /* __APPLE__ */
            post_event(SimpleEvent(EVT_GLTOOLBAR_DELETE_ALL));
            break;
#ifdef __APPLE__
        case 'k':
        case 'K':
#else /* __APPLE__ */
        case WXK_CONTROL_K:
#endif /* __APPLE__ */
            post_event(SimpleEvent(EVT_GLTOOLBAR_CLONE));
            break;
        default:            evt.Skip();
        }
    } else {
        auto obj_list = wxGetApp().obj_list();
        switch (keyCode)
        {
        //case WXK_BACK:
        case WXK_DELETE: { post_event(SimpleEvent(EVT_GLTOOLBAR_DELETE)); break; }
        // BBS
#ifdef __APPLE__
        case WXK_BACK: { post_event(SimpleEvent(EVT_GLTOOLBAR_DELETE)); break; }
#endif
        case WXK_ESCAPE: { deselect_all(); break; }
        case WXK_F5: {
            if (wxGetApp().mainframe->is_printer_view())
                wxGetApp().mainframe->load_printer_url();

            //if ((wxGetApp().is_editor() && !wxGetApp().plater()->model().objects.empty()) ||
            //    (wxGetApp().is_gcode_viewer() && !wxGetApp().plater()->get_last_loaded_gcode().empty()))
            //    post_event(SimpleEvent(EVT_GLCANVAS_RELOAD_FROM_DISK));
            break;
        }

        // BBS: use keypad to change extruder
        case '1': {
            if (!m_timer_set_color.IsRunning()) {
                m_timer_set_color.StartOnce(500);
                break;
            }
        }
        case '0':   //Color logic for material 10
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '7':
        case '8':
        case '9': {
            if (m_timer_set_color.IsRunning()) {
                if (keyCode < '7')  keyCode += 10;
                m_timer_set_color.Stop();
            }
            if (m_gizmos.get_current_type() != GLGizmosManager::MmSegmentation) {
                const int display_filament_id = keyCode - '0';
                const size_t total_filaments = wxGetApp().plater()->get_extruder_colors_from_plater_config().size();
                const std::vector<unsigned int> ordered_filament_ids =
                    get_ui_ordered_filament_ids(wxGetApp().plater(), total_filaments);
                if (display_filament_id >= 1 && size_t(display_filament_id) <= ordered_filament_ids.size())
                    obj_list->set_extruder_for_selected_items(int(ordered_filament_ids[size_t(display_filament_id - 1)]));
                else
                    obj_list->set_extruder_for_selected_items(display_filament_id);
            }
            break;
        }

        //case '+': {
        //    if (dynamic_cast<Preview*>(m_canvas->GetParent()) != nullptr)
        //        post_event(wxKeyEvent(EVT_GLCANVAS_EDIT_COLOR_CHANGE, evt));
        //    else
        //        post_event(Event<int>(EVT_GLCANVAS_INCREASE_INSTANCES, +1));
        //    break;
        //}
        //case '-': {
        //    if (dynamic_cast<Preview*>(m_canvas->GetParent()) != nullptr)
        //        post_event(wxKeyEvent(EVT_GLCANVAS_EDIT_COLOR_CHANGE, evt));
        //    else
        //        post_event(Event<int>(EVT_GLCANVAS_INCREASE_INSTANCES, -1));
        //    break;
        //}
        case '?': { post_event(SimpleEvent(EVT_GLCANVAS_QUESTION_MARK)); break; }
        case 'A':
        case 'a':
            {
                if ((evt.GetModifiers() & shiftMask) != 0)
                    post_event(SimpleEvent(EVT_GLCANVAS_ARRANGE_PARTPLATE));
                else
                    post_event(SimpleEvent(EVT_GLCANVAS_ARRANGE));
                break;
            }
        //case 'B':
        //case 'b': { zoom_to_bed(); break; }
        case 'C':
        case 'c': { wxGetApp().toggle_show_gcode_window(); m_dirty = true; request_extra_frame(); break; }
        //case 'G':
        //case 'g': {
        //    if ((evt.GetModifiers() & shiftMask) != 0) {
        //        if (dynamic_cast<Preview*>(m_canvas->GetParent()) != nullptr)
        //            post_event(wxKeyEvent(EVT_GLCANVAS_JUMP_TO, evt));
        //    }
        //    break;
        //}
        case 'I':
        case 'i': { _update_camera_zoom(1.0); break; }
        //case 'K':
        //case 'k': { wxGetApp().plater()->get_camera().select_next_type(); m_dirty = true; break; }
        //case 'L':
        //case 'l': {
            //if (!m_main_toolbar.is_enabled()) {
            //    m_gcode_viewer.enable_legend(!m_gcode_viewer.is_legend_enabled());
            //    m_dirty = true;
            //    wxGetApp().plater()->update_preview_bottom_toolbar();
            //}
            //break;
        //}
        case 'O':
        case 'o': { _update_camera_zoom(-1.0); break; }
        case 'q':
        case 'Q':
            {
                if ((evt.GetModifiers() & shiftMask) != 0)
                    post_event(SimpleEvent(EVT_GLCANVAS_ORIENT_PARTPLATE));
                else
                    post_event(SimpleEvent(EVT_GLCANVAS_ORIENT));
                break;
            }
        //case 'Z':
        //case 'z': {
        //    if (!m_selection.is_empty())
        //        zoom_to_selection();
        //    else {
        //        if (!m_volumes.empty())
        //            zoom_to_volumes();
        //        else
        //            _zoom_to_box(m_gcode_viewer.get_paths_bounding_box());
        //    }
        //    break;
        //}
        default:  { evt.Skip(); break; }
        }
    }
}

class TranslationProcessor
{
    using UpAction = std::function<void(void)>;
    using DownAction = std::function<void(const Vec3d&, bool, bool)>;

    UpAction m_up_action{ nullptr };
    DownAction m_down_action{ nullptr };

    bool m_running{ false };
    Vec3d m_direction{ Vec3d::UnitX() };

public:
    TranslationProcessor(UpAction up_action, DownAction down_action)
        : m_up_action(up_action), m_down_action(down_action)
    {
    }

    void process(wxKeyEvent& evt)
    {
        const int keyCode = evt.GetKeyCode();
        wxEventType type = evt.GetEventType();
        if (type == wxEVT_KEY_UP) {
            switch (keyCode)
            {
            case WXK_NUMPAD_LEFT:  case WXK_LEFT:
            case WXK_NUMPAD_RIGHT: case WXK_RIGHT:
            case WXK_NUMPAD_UP:    case WXK_UP:
            case WXK_NUMPAD_DOWN:  case WXK_DOWN:
            {
                m_running = false;
                m_up_action();
                break;
            }
            default: { break; }
            }
        }
        else if (type == wxEVT_KEY_DOWN) {
            bool apply = false;

            switch (keyCode)
            {
            case WXK_SHIFT:
            {
                if (m_running)
                    apply = true;

                break;
            }
            case WXK_NUMPAD_LEFT:
            case WXK_LEFT:
            {
                m_direction = -Vec3d::UnitX();
                apply = true;
                break;
            }
            case WXK_NUMPAD_RIGHT:
            case WXK_RIGHT:
            {
                m_direction = Vec3d::UnitX();
                apply = true;
                break;
            }
            case WXK_NUMPAD_UP:
            case WXK_UP:
            {
                m_direction = Vec3d::UnitY();
                apply = true;
                break;
            }
            case WXK_NUMPAD_DOWN:
            case WXK_DOWN:
            {
                m_direction = -Vec3d::UnitY();
                apply = true;
                break;
            }
            default: { break; }
            }

            if (apply) {
                m_running = true;
                m_down_action(m_direction, evt.ShiftDown(), evt.CmdDown());
            }
        }
    }
};

// wxGTK does not report IsAutoRepeat(), and Linux may still use wx 3.0, so track
// Ctrl KEY_DOWN ourselves. Windows repeats that event while Ctrl is held.
static bool s_ctrl_key_held = false;

static bool ctrl_key_down_is_repeat()
{
    const bool repeat = s_ctrl_key_held;
    s_ctrl_key_held = true;
    return repeat;
}

static void ctrl_key_released()
{
    s_ctrl_key_held = false;
}

void GLCanvas3D::on_key(wxKeyEvent& evt)
{
    static GLCanvas3D const * thiz = nullptr;
    static TranslationProcessor translationProcessor(nullptr, nullptr);
    if (thiz != this) {
        thiz = this;
        translationProcessor = TranslationProcessor(
        [this]() {
            do_move(L("Tool Move"));
            m_gizmos.update_data();

            // BBS
            //wxGetApp().obj_manipul()->set_dirty();
            // Let the plater know that the dragging finished, so a delayed refresh
            // of the scene with the background processing data should be performed.
            post_event(SimpleEvent(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED));
            // updates camera target constraints
            refresh_camera_scene_box();
            m_dirty = true;
        },
        [this](const Vec3d& direction, bool slow, bool camera_space) {
            m_selection.setup_cache();
            double multiplier = slow ? 1.0 : 10.0;

            Vec3d displacement;
            if (camera_space) {
                Eigen::Matrix<double, 3, 3, Eigen::DontAlign> inv_view_3x3 = wxGetApp().plater()->get_camera().get_view_matrix().inverse().matrix().block(0, 0, 3, 3);
                displacement = multiplier * (inv_view_3x3 * direction);
                displacement.z() = 0.0;
            }
            else
                displacement = multiplier * direction;

            TransformationType trafo_type;
            trafo_type.set_relative();
            m_selection.translate(displacement, trafo_type);
            m_dirty = true;
        }
    );}

    const int keyCode = evt.GetKeyCode();

    auto imgui = wxGetApp().imgui();
    // Showcase: no selection to move, no gizmos; keys only feed ImGui (see on_char()).
    if (m_canvas_type == ECanvasType::CanvasShowcase) {
        if (imgui->update_key_data(evt))
            render();
        else
            evt.Skip();
        return;
    }
    if (imgui->update_key_data(evt)) {
        render();
    }
    else
    {
        if (!m_gizmos.on_key(evt)) {
            if (evt.GetEventType() == wxEVT_KEY_UP) {
                if (evt.ShiftDown() && evt.ControlDown() && keyCode == WXK_SPACE) {
#if !BBL_RELEASE_TO_PUBLIC
                    wxGetApp().plater()->toggle_render_statistic_dialog();
                    m_dirty = true;
#endif
                } else if ((evt.ShiftDown() && evt.ControlDown() && keyCode == WXK_RETURN) ||
                    (evt.ShiftDown() && evt.AltDown() && keyCode == WXK_RETURN)) {
                    wxGetApp().plater()->toggle_show_wireframe();
                    m_dirty = true;
                }
                else if (m_tab_down && keyCode == WXK_TAB && !evt.HasAnyModifiers()) {
                    // Enable switching between 3D and Preview with Tab
                    // m_canvas->HandleAsNavigationKey(evt);   // XXX: Doesn't work in some cases / on Linux
                    post_event(SimpleEvent(EVT_GLCANVAS_TAB));
                }
                else if (keyCode == WXK_TAB && evt.ShiftDown() && !evt.ControlDown() && ! wxGetApp().is_gcode_viewer()) {
                    // Collapse side-panel with Shift+Tab
                    post_event(SimpleEvent(EVT_GLCANVAS_COLLAPSE_SIDEBAR));
                }
                else if (keyCode == WXK_SHIFT) {
                    translationProcessor.process(evt);

                    if (m_picking_enabled && m_rectangle_selection.is_dragging()) {
                        _update_selection_from_hover();
                        m_rectangle_selection.stop_dragging();
                        m_mouse.ignore_left_up = true;
                        m_dirty = true;
                    }
//                    set_cursor(Standard);
                }
                else if (keyCode == WXK_ALT) {
                    if (m_picking_enabled && m_rectangle_selection.is_dragging()) {
                        _update_selection_from_hover();
                        m_rectangle_selection.stop_dragging();
                        m_mouse.ignore_left_up = true;
                        m_dirty = true;
                    }
//                    set_cursor(Standard);
#ifdef __WXMSW__
                    if (m_camera_movement && m_is_touchpad_navigation) {
                        m_camera_movement = false;
                        m_mouse.set_start_position_3D_as_invalid();
                    }
#endif
                }
                else if (keyCode == WXK_CONTROL) {
                    ctrl_key_released();
                    m_dirty = true;
                }
                else if (m_gizmos.is_enabled() && !m_selection.is_empty() && m_canvas_type != CanvasAssembleView) {
                    translationProcessor.process(evt);

                    switch (keyCode)
                    {
                    case WXK_NUMPAD_PAGEUP:   case WXK_PAGEUP:
                    case WXK_NUMPAD_PAGEDOWN: case WXK_PAGEDOWN:
                    {
                        do_rotate(L("Tool Rotate"));
                        m_gizmos.update_data();

                        // BBS
                        //wxGetApp().obj_manipul()->set_dirty();
                        // Let the plater know that the dragging finished, so a delayed refresh
                        // of the scene with the background processing data should be performed.
                        post_event(SimpleEvent(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED));
                        // updates camera target constraints
                        refresh_camera_scene_box();
                        m_dirty = true;

                        break;
                    }
                    default: { break; }
                    }
                }

                // BBS: add select view logic
                if (evt.ControlDown()) {
                    switch (keyCode) {
                        case '0':
                        case WXK_NUMPAD0: //0 on numpad
                            { select_view("plate");
                              zoom_to_bed();
                            break;
                        }
                        case '1':
                        case WXK_NUMPAD1: //1 on numpad
                            { select_view("top"); break; }
                        case '2':
                        case WXK_NUMPAD2: //2 on numpad
                            { select_view("bottom"); break; }
                        case '3':
                        case WXK_NUMPAD3: //3 on numpad
                            { select_view("front"); break; }
                        case '4':
                        case WXK_NUMPAD4: //4 on numpad
                            { select_view("rear"); break; }
                        case '5':
                        case WXK_NUMPAD5: //5 on numpad
                            { select_view("left"); break; }
                        case '6':
                        case WXK_NUMPAD6: //6 on numpad
                            { select_view("right"); break; }
                        case '7':
                        case WXK_NUMPAD7: //7 on numpad
                            { select_plate(); break; }
                        default: break;
                    }
                }
            }
            else if (evt.GetEventType() == wxEVT_KEY_DOWN) {
                m_tab_down = keyCode == WXK_TAB && !evt.HasAnyModifiers();
                if (keyCode == WXK_SHIFT) {
                    translationProcessor.process(evt);

                    if (m_picking_enabled /*&& (m_gizmos.get_current_type() != GLGizmosManager::SlaSupports)*/)
                    {
                        m_mouse.ignore_left_up = false;
//                        set_cursor(Cross);
                    }
                }
                else if (keyCode == WXK_ALT) {
                    if (m_picking_enabled /*&& (m_gizmos.get_current_type() != GLGizmosManager::SlaSupports)*/)
                    {
                        m_mouse.ignore_left_up = false;
//                        set_cursor(Cross);
                    }
                }
                else if (keyCode == WXK_CONTROL && !ctrl_key_down_is_repeat())
                    m_dirty = true;
                else if (m_gizmos.is_enabled() && !m_selection.is_empty() && m_canvas_type != CanvasAssembleView) {
                    auto _do_rotate = [this](double angle_z_rad) {
                        // A Bambu Lab (Type1) prime tower never turns: keep the keys inert on it.
                        if (m_selection.is_wipe_tower() && !wipe_tower_rotation_supported())
                            return;
                        m_selection.setup_cache();
                        m_selection.rotate(Vec3d(0.0, 0.0, angle_z_rad), TransformationType(TransformationType::World_Relative_Joint));
                        m_dirty = true;
//                        wxGetApp().obj_manipul()->set_dirty();
                    };

                    translationProcessor.process(evt);

                    switch (keyCode)
                    {
                    case WXK_NUMPAD_PAGEUP:   case WXK_PAGEUP:   { _do_rotate(0.25 * M_PI); break; }
                    case WXK_NUMPAD_PAGEDOWN: case WXK_PAGEDOWN: { _do_rotate(-0.25 * M_PI); break; }
                    default: { break; }
                    }
                } else if (!m_gizmos.is_enabled()) {
                    // DoubleSlider navigation in Preview
                    if (m_canvas_type == CanvasPreview) {
                        IMSlider *m_layers_slider = get_gcode_viewer().get_layers_slider();
                        IMSlider *m_moves_slider  = get_gcode_viewer().get_moves_slider();
                        int increment = (evt.CmdDown() || evt.ShiftDown()) ? 5 : 1;
                        if ((evt.CmdDown() || evt.ShiftDown()) && evt.GetKeyCode() == 'G') {
                            m_layers_slider->show_go_to_layer(true);
                        }
                        else if (keyCode == WXK_UP || keyCode == WXK_DOWN) {
                            int new_pos;
                            if (m_layers_slider->GetSelection() == ssHigher) {
                                new_pos = keyCode == WXK_UP ? m_layers_slider->GetHigherValue() + increment : m_layers_slider->GetHigherValue() - increment;
                                m_layers_slider->SetHigherValue(new_pos);
                                m_moves_slider->SetHigherValue(m_moves_slider->GetMaxValue());
                            }
                            else if (m_layers_slider->GetSelection() == ssLower) {
                                new_pos = keyCode == WXK_UP ? m_layers_slider->GetLowerValue() + increment : m_layers_slider->GetLowerValue() - increment;
                                m_layers_slider->SetLowerValue(new_pos);
                            }
                        } else if (keyCode == WXK_LEFT) {
                            if (m_moves_slider->GetHigherValue() == m_moves_slider->GetMinValue() && (m_layers_slider->GetHigherValue() > m_layers_slider->GetMinValue())) {
                                m_layers_slider->SetHigherValue(m_layers_slider->GetHigherValue() - 1);
                                m_moves_slider->SetHigherValue(m_moves_slider->GetMaxValue());
                            } else {
                                m_moves_slider->SetHigherValue(m_moves_slider->GetHigherValue() - increment);
                            }
                        } else if (keyCode == WXK_RIGHT) {
                            if (m_moves_slider->GetHigherValue() == m_moves_slider->GetMaxValue() && (m_layers_slider->GetHigherValue() < m_layers_slider->GetMaxValue())) {
                                m_layers_slider->SetHigherValue(m_layers_slider->GetHigherValue() + 1);
                                m_moves_slider->SetHigherValue(m_moves_slider->GetMinValue());
                            } else {
                                m_moves_slider->SetHigherValue(m_moves_slider->GetHigherValue() + increment);
                            }
                        } else if (keyCode == WXK_HOME || keyCode == WXK_END) {
                            const int new_pos = keyCode == WXK_HOME ? m_moves_slider->GetMinValue() : m_moves_slider->GetMaxValue();
                            m_moves_slider->SetHigherValue(new_pos);
                            m_moves_slider->set_as_dirty();
                        }

                        if (m_layers_slider->is_dirty() && m_layers_slider->is_one_layer())
                            m_layers_slider->SetLowerValue(m_layers_slider->GetHigherValue());

                        m_dirty = true;
                    }
                }
            }
        }
        else return;
    }

    if (keyCode != WXK_TAB
        && keyCode != WXK_LEFT
        && keyCode != WXK_UP
        && keyCode != WXK_RIGHT
        && keyCode != WXK_DOWN) {
        evt.Skip();   // Needed to have EVT_CHAR generated as well
    }
}

void GLCanvas3D::on_mouse_wheel(wxMouseEvent& evt)
{
#ifdef WIN32
    // Try to filter out spurious mouse wheel events comming from 3D mouse.
    if (wxGetApp().plater()->get_mouse3d_controller().process_mouse_wheel())
        return;
#endif

    if (!m_initialized)
        return;

    // Ignore the wheel events if the middle button is pressed.
    if (evt.MiddleIsDown())
        return;

#if ENABLE_RETINA_GL
    const float scale = m_retina_helper->get_scale_factor();
    evt.SetX(evt.GetX() * scale);
    evt.SetY(evt.GetY() * scale);
#endif

    if (wxGetApp().imgui()->update_mouse_data(evt)) {
        if (m_canvas_type == CanvasPreview) {
            IMSlider* m_layers_slider = get_gcode_viewer().get_layers_slider();
            IMSlider* m_moves_slider = get_gcode_viewer().get_moves_slider();
            m_layers_slider->on_mouse_wheel(evt);
            m_moves_slider->on_mouse_wheel(evt);
        }
        render();
        m_dirty = true;
        return;
    }

#ifdef __WXMSW__
	// For some reason the Idle event is not being generated after the mouse scroll event in case of scrolling with the two fingers on the touch pad,
	// if the event is not allowed to be passed further.
    // evt.Skip() used to trigger the needed screen refresh, but it does no more. wxWakeUpIdle() seem to work now.
    wxWakeUpIdle();
#endif /* __WXMSW__ */

    // Performs layers editing updates, if enabled
    if (is_layers_editing_enabled()) {
        int object_idx_selected = m_selection.get_object_idx();
        if (object_idx_selected != -1) {
            // A volume is selected. Test, whether hovering over a layer thickness bar.
            if (m_layers_editing.bar_rect_contains(*this, (float)evt.GetX(), (float)evt.GetY())) {
                // Adjust the width of the selection.
                m_layers_editing.band_width = std::max(std::min(m_layers_editing.band_width * (1.0f + 0.1f * (float)evt.GetWheelRotation() / (float)evt.GetWheelDelta()), 10.0f), 1.5f);
                if (m_canvas != nullptr)
                    m_canvas->Refresh();

                return;
            }
        }
    }

    // Inform gizmos about the event so they have the opportunity to react.
    if (m_gizmos.on_mouse_wheel(evt))
        return;

    if (m_canvas_type == CanvasAssembleView && (evt.AltDown() || evt.CmdDown()) && m_gizmos.m_assemble_view_data != nullptr) {
        float rotation = (float)evt.GetWheelRotation() / (float)evt.GetWheelDelta();
        if (evt.AltDown()) {
            auto clp_dist = m_gizmos.m_assemble_view_data->model_objects_clipper()->get_position();
            clp_dist = rotation < 0.f
                ? std::max(0., clp_dist - 0.01)
                : std::min(1., clp_dist + 0.01);
            m_gizmos.m_assemble_view_data->model_objects_clipper()->set_position(clp_dist, true);
        }
        else if (evt.CmdDown()) {
            m_explosion_ratio = rotation < 0.f
                ? std::max(1., m_explosion_ratio - 0.01)
                : std::min(3., m_explosion_ratio + 0.01);
            if (m_explosion_ratio != GLVolume::explosion_ratio) {
                for (GLVolume* volume : m_volumes.volumes) {
                    volume->set_bounding_boxes_as_dirty();
                }
                GLVolume::explosion_ratio = m_explosion_ratio;
            }
        }
        return;
    }
    // Calculate the zoom delta and apply it to the current zoom factor
    double direction_factor = wxGetApp().app_config->get_bool("reverse_mouse_wheel_zoom") ? -1.0 : 1.0;
    auto delta = direction_factor * (double)evt.GetWheelRotation() / (double)evt.GetWheelDelta();
    bool zoom_to_mouse = wxGetApp().app_config->get("zoom_to_mouse") == "true";
    if (!zoom_to_mouse) {// zoom to center
        _update_camera_zoom(delta);
    }
    else {
        auto cnv_size = get_canvas_size();
        float z{0.f};
        auto screen_center_3d_pos = _mouse_to_3d({ cnv_size.get_width() * 0.5, cnv_size.get_height() * 0.5 }, &z);
        auto mouse_3d_pos = _mouse_to_3d({evt.GetX(), evt.GetY()}, &z);
        Vec3d displacement = mouse_3d_pos - screen_center_3d_pos;

        wxGetApp().plater()->get_camera().translate(displacement);
        auto origin_zoom = wxGetApp().plater()->get_camera().get_zoom();
        _update_camera_zoom(delta);
        auto new_zoom = wxGetApp().plater()->get_camera().get_zoom();
        wxGetApp().plater()->get_camera().translate((-displacement) / (new_zoom / origin_zoom));
    }
}

void GLCanvas3D::on_timer(wxTimerEvent& evt)
{
    if (m_layers_editing.state == LayersEditing::Editing)
        _perform_layer_editing_action();
}

void GLCanvas3D::on_render_timer(wxTimerEvent& evt)
{
    // no need to wake up idle
    // right after this event, idle event is fired
    // m_dirty = true;
    // wxWakeUpIdle();
}

void GLCanvas3D::on_set_color_timer(wxTimerEvent& evt)
{
    auto obj_list = wxGetApp().obj_list();
    if (m_gizmos.get_current_type() != GLGizmosManager::MmSegmentation) {
        const std::vector<unsigned int> ordered_filament_ids =
            get_ui_ordered_filament_ids(wxGetApp().plater(), wxGetApp().plater()->get_extruder_colors_from_plater_config().size());
        obj_list->set_extruder_for_selected_items(ordered_filament_ids.empty() ? 1 : int(ordered_filament_ids.front()));
    }
    m_timer_set_color.Stop();
}


void GLCanvas3D::schedule_extra_frame(int miliseconds)
{
    // Schedule idle event right now
    if (miliseconds == 0)
    {
        // We want to wakeup idle evnt but most likely this is call inside render cycle so we need to wait
        if (m_in_render)
            miliseconds = 33;
        else {
            m_dirty = true;
            wxWakeUpIdle();
            return;
        }
    }
    int remaining_time = m_render_timer.GetInterval();
    // Timer is not running
    if (!m_render_timer.IsRunning()) {
        m_render_timer.StartOnce(miliseconds);
    // Timer is running - restart only if new period is shorter than remaning period
    } else {
        if (miliseconds + 20 < remaining_time) {
            m_render_timer.Stop();
            m_render_timer.StartOnce(miliseconds);
        }
    }
}

#ifndef NDEBUG
// #define SLIC3R_DEBUG_MOUSE_EVENTS
#endif

#ifdef SLIC3R_DEBUG_MOUSE_EVENTS
std::string format_mouse_event_debug_message(const wxMouseEvent &evt)
{
	static int idx = 0;
	char buf[2048];
	std::string out;
	sprintf(buf, "Mouse Event %d - ", idx ++);
	out = buf;

	if (evt.Entering())
		out += "Entering ";
	if (evt.Leaving())
		out += "Leaving ";
	if (evt.Dragging())
		out += "Dragging ";
	if (evt.Moving())
		out += "Moving ";
	if (evt.Magnify())
		out += "Magnify ";
	if (evt.LeftDown())
		out += "LeftDown ";
	if (evt.LeftUp())
		out += "LeftUp ";
	if (evt.LeftDClick())
		out += "LeftDClick ";
	if (evt.MiddleDown())
		out += "MiddleDown ";
	if (evt.MiddleUp())
		out += "MiddleUp ";
	if (evt.MiddleDClick())
		out += "MiddleDClick ";
	if (evt.RightDown())
		out += "RightDown ";
	if (evt.RightUp())
		out += "RightUp ";
	if (evt.RightDClick())
		out += "RightDClick ";
    if (evt.AltDown())
        out += "AltDown ";
    if (evt.ShiftDown())
        out += "ShiftDown ";
    if (evt.ControlDown())
        out += "ControlDown ";

	sprintf(buf, "(%d, %d)", evt.GetX(), evt.GetY());
	out += buf;
	return out;
}
#endif /* SLIC3R_DEBUG_MOUSE_EVENTS */

void GLCanvas3D::on_gesture(wxGestureEvent &evt)
{
    if (!m_initialized || !_set_current())
        return;

    auto & camera = wxGetApp().plater()->get_camera();
    if (evt.GetEventType() == wxEVT_GESTURE_PAN) {
        auto p = evt.GetPosition();
        auto d = static_cast<wxPanGestureEvent&>(evt).GetDelta();
        float z = 0;
        const Vec3d &p2 = _mouse_to_3d({p.x, p.y}, &z);
        const Vec3d &p1 = _mouse_to_3d({p.x - d.x, p.y - d.y}, &z);
        camera.set_target(camera.get_target() + p1 - p2);
    } else if (evt.GetEventType() == wxEVT_GESTURE_ZOOM) {
        static float zoom_start = 1;
        if (evt.IsGestureStart())
            zoom_start = camera.get_zoom();
        camera.set_zoom(zoom_start * static_cast<wxZoomGestureEvent&>(evt).GetZoomFactor());
    } else if (evt.GetEventType() == wxEVT_GESTURE_ROTATE) {
        PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
        bool rotate_limit = current_printer_technology() != ptSLA;
        static double last_rotate = 0;
        if (evt.IsGestureStart())
            last_rotate = 0;
        auto rotate = static_cast<wxRotateGestureEvent&>(evt).GetRotationAngle() - last_rotate;
        last_rotate += rotate;
        if (plate)
            camera.rotate_on_sphere_with_target(-rotate, 0, rotate_limit, plate->get_bounding_box().center());
        else
            camera.rotate_on_sphere(-rotate, 0, rotate_limit);
        camera.auto_type(Camera::EType::Perspective);
    }
    m_dirty = true;
}

// ORCA true when the pressed button is the only one held, so no other drag is in progress
static bool is_only_one_button_down(const wxMouseEvent& evt)
{
    return int(evt.LeftIsDown()) + int(evt.MiddleIsDown()) + int(evt.RightIsDown()) + int(evt.Aux1IsDown()) + int(evt.Aux2IsDown()) == 1;
}

void GLCanvas3D::on_mouse(wxMouseEvent& evt)
{
    if (!m_initialized || !_set_current())
        return;

    // Edge: a person's own click in the view of a test copy takes the pointer back from the canvas commands.
    if (!m_agent_sending && evt.ButtonDown())
        AgentPointer::let_go();

    // BBS: single snapshot
    Plater::SingleSnapshot single(wxGetApp().plater());

#ifdef __WXMAC__
    // On macOS, the mouse key state is only present for mouse btn related events such as wxEVT_LEFT_DOWN.
    // For other events, all buttons are reported as non-pressed, such as window leaving event. This causes
    // imgui stopped responding if cursor moved out of window, such as
    // https://github.com/OrcaSlicer/OrcaSlicer/pull/14999#issuecomment-5151344759
    // We solve this by correcting the state of the event from the actual mouse state querying with `wxGetMouseState()`
    // so it works like on other platforms.
    // Only fill in state the event does not carry, to preserve wx's synthetic right button for Ctrl+left.
    if (!evt.ButtonIsDown(wxMOUSE_BTN_ANY)) {
        const auto state = wxGetMouseState();
        evt.SetLeftDown(state.LeftIsDown());
        evt.SetMiddleDown(state.MiddleIsDown());
        evt.SetRightDown(state.RightIsDown());
        evt.SetAux1Down(state.Aux1IsDown());
        evt.SetAux2Down(state.Aux2IsDown());
    }
#endif

#if ENABLE_RETINA_GL
    const float scale = m_retina_helper->get_scale_factor();
    evt.SetX(evt.GetX() * scale);
    evt.SetY(evt.GetY() * scale);
#endif

    Point pos(evt.GetX(), evt.GetY());

    // Showcase (S3): dragging, editing or picking a filament callout takes the event before the camera.
    if (m_canvas_type == ECanvasType::CanvasShowcase && m_showcase_renderer != nullptr && m_showcase_renderer->on_mouse(evt)) {
        m_mouse.position = evt.Leaving() ? Vec2d(-1.0, -1.0) : pos.cast<double>();
        return;
    }

    ImGuiWrapper* imgui = wxGetApp().imgui();
    if (m_tooltip.is_in_imgui() && evt.LeftUp())
        // ignore left up events coming from imgui windows and not processed by them
        m_mouse.ignore_left_up = true;
    m_tooltip.set_in_imgui(false);

    // while a non-ImGui drag is already in progress (gizmo grabber, object move, rectangle selection, layer editing),
    // don't let ImGui/ImGuizmo claim the event just because the cursor is hovering something like the navigator cube
    // that incorrectly suppresses the active drag's tooltip and can interrupt its processing. The active drag always takes priority.
    const bool other_drag_active = m_gizmos.is_dragging() || m_mouse.dragging || m_rectangle_selection.is_dragging() || m_layers_editing.state == LayersEditing::Editing;

    if (imgui->update_mouse_data(evt) && !other_drag_active) {
        if ((evt.LeftDown() || (evt.Moving() && (evt.AltDown() || evt.ShiftDown()))) && m_canvas != nullptr)
            m_canvas->SetFocus();
        m_mouse.position = evt.Leaving() ? Vec2d(-1.0, -1.0) : pos.cast<double>();
        m_tooltip.set_in_imgui(true);

        // ORCA keep tracking mouse position while drag active and cursor not in window bounds
        const bool imgui_dragging_active = (GImGui != nullptr && ImGui::GetIO().MouseDown[0] && GImGui->ActiveId != 0) || m_navigator_dragging;
        if (!has_mouse_capture() && imgui_dragging_active)
            m_canvas->CaptureMouse();

        // release capture as soon as the button goes up
        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();

        render();
#ifdef SLIC3R_DEBUG_MOUSE_EVENTS
        printf((format_mouse_event_debug_message(evt) + " - Consumed by ImGUI\n").c_str());
#endif /* SLIC3R_DEBUG_MOUSE_EVENTS */
        m_dirty = true;
        // do not return if dragging or tooltip not empty to allow for tooltip update
        // also, do not return if the mouse is moving and also is inside MM gizmo to allow update seed fill selection
        if (!m_mouse.dragging && m_tooltip.is_empty() && (m_gizmos.get_current_type() != GLGizmosManager::MmSegmentation || !evt.Moving()))
            return;
    }

#ifdef __WXMSW__
	bool on_enter_workaround = false;
    if (! evt.Entering() && ! evt.Leaving() && m_mouse.position.x() == -1.0) {
        // Workaround for SPE-832: There seems to be a mouse event sent to the window before evt.Entering()
        m_mouse.position = pos.cast<double>();
        render();
#ifdef SLIC3R_DEBUG_MOUSE_EVENTS
		printf((format_mouse_event_debug_message(evt) + " - OnEnter workaround\n").c_str());
#endif /* SLIC3R_DEBUG_MOUSE_EVENTS */
		on_enter_workaround = true;
    } else
#endif /* __WXMSW__ */
    {
#ifdef SLIC3R_DEBUG_MOUSE_EVENTS
		printf((format_mouse_event_debug_message(evt) + " - other\n").c_str());
#endif /* SLIC3R_DEBUG_MOUSE_EVENTS */
    }
    const int selected_object_idx      = m_selection.get_object_idx();
    const int layer_editing_object_idx = is_layers_editing_enabled() ? selected_object_idx : -1;
    const bool mouse_in_layer_editing  = layer_editing_object_idx != -1 && m_layers_editing.bar_rect_contains(*this, pos(0), pos(1));

    if (!mouse_in_layer_editing && m_main_toolbar.on_mouse(evt, *this)) {
        if (m_main_toolbar.is_any_item_pressed())
            m_gizmos.reset_all_states();
        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();
        m_mouse.set_start_position_3D_as_invalid();
        return;
    }

    //BBS: GUI refactor: GLToolbar
    if (!mouse_in_layer_editing && m_assemble_view_toolbar.on_mouse(evt, *this)) {
        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();
        m_mouse.set_start_position_3D_as_invalid();
        return;
    }

    if (!mouse_in_layer_editing && wxGetApp().plater()->get_collapse_toolbar().on_mouse(evt, *this)) {
        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();
        m_mouse.set_start_position_3D_as_invalid();
        return;
    }

    // BBS
#if 0
    if (wxGetApp().plater()->get_view_toolbar().on_mouse(evt, *this)) {
        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();
        m_mouse.set_start_position_3D_as_invalid();
        return;
    }
#endif

    for (GLVolume* volume : m_volumes.volumes) {
        volume->force_sinking_contours = false;
    }

    auto show_sinking_contours = [this]() {
        const Selection::IndicesList& idxs = m_selection.get_volume_idxs();
        for (unsigned int idx : idxs) {
            m_volumes.volumes[idx]->force_sinking_contours = true;
        }
        m_dirty = true;
    };

    // ORCA a press on toolbar empty areas must not reach the 3D scene (selection, camera, painting...).
    // Swallow it with the drags and the release that follow, wherever the mouse goes.
    if (m_mouse.down_on_toolbar) {
        const bool button_event = evt.ButtonDown() || evt.ButtonUp() || evt.ButtonDClick();
        // all buttons released, also covers a release that never reached this handler. Clears down_on_toolbar
        if (!evt.ButtonIsDown(wxMOUSE_BTN_ANY) && !evt.ButtonDown() && !evt.ButtonDClick())
            mouse_up_cleanup();
        if (button_event || evt.Dragging())
            return;
    }
    else if (!mouse_in_layer_editing && (evt.ButtonDown() || evt.ButtonDClick()) && is_only_one_button_down(evt) &&
             !m_gizmos.is_mouse_over_toolbar_icon(pos.cast<double>()) && _is_mouse_over_top_toolbar(pos.cast<double>())) {
        m_mouse.down_on_toolbar = true;
        m_mouse.set_start_position_2D_as_invalid();
        m_mouse.set_start_position_3D_as_invalid();
        if (!has_mouse_capture()) // keep getting the release when it happens outside the canvas
            m_canvas->CaptureMouse();
        return;
    }

    if (!mouse_in_layer_editing && m_gizmos.on_mouse(evt)) {
        if (m_gizmos.is_running()) {
            _deactivate_arrange_menu();
            _deactivate_orient_menu();
            _deactivate_layersediting_menu();
        }
        if (wxWindow::FindFocus() != m_canvas)
            // Grab keyboard focus for input in gizmo dialogs.
            m_canvas->SetFocus();

        if (evt.LeftDown()) {
            // Clear hover state in main toolbar
            wxMouseEvent evt2 = evt;
            evt2.SetEventType(wxEVT_MOTION);
            evt2.SetLeftDown(false);
            m_main_toolbar.on_mouse(evt2, *this);
        }

        // ORCA keep tracking mouse position while drag active and cursor not in window bounds
        if (!has_mouse_capture() && evt.LeftIsDown() && m_gizmos.is_dragging())
            m_canvas->CaptureMouse();

        if (evt.LeftUp() || evt.MiddleUp() || evt.RightUp())
            mouse_up_cleanup();

        m_mouse.set_start_position_3D_as_invalid();
        m_mouse.position = pos.cast<double>();

        // It should be detection of volume change
        // Not only detection of some modifiers !!!
        if (evt.Dragging()) {
            GLGizmosManager::EType c = m_gizmos.get_current_type();
            if (current_printer_technology() == ptFFF &&
                (fff_print()->config().print_sequence == PrintSequence::ByObject)) {
                if (can_sequential_clearance_show_in_gizmo())
                    update_sequential_clearance();
            } else {
                // Orca: by-layer counterpart, for a prime tower compacted by "No sparse layers".
                if (current_printer_technology() == ptFFF && can_sequential_clearance_show_in_gizmo())
                    update_compacted_wipe_tower_clearance();
                if (c == GLGizmosManager::EType::Move ||
                    c == GLGizmosManager::EType::Scale ||
                    c == GLGizmosManager::EType::Rotate)
                    show_sinking_contours();
            }
        }
        else if (evt.LeftUp() &&
            m_gizmos.get_current_type() == GLGizmosManager::EType::Scale &&
            m_gizmos.get_current()->get_state() == GLGizmoBase::EState::On) {
            wxGetApp().obj_list()->selection_changed();
        }

        return;
    }

    // Orca #16291: a click on a center of mass marker shows its details instead of selecting.
    if (evt.LeftDown() && !mouse_in_layer_editing && m_center_of_mass.on_left_down(*this, pos.cast<double>())) {
        m_mouse.ignore_left_up = true;
        return;
    }

    bool any_gizmo_active = m_gizmos.get_current() != nullptr;
    bool swap_mouse_buttons = wxGetApp().app_config->get_bool("swap_mouse_buttons");

    if (m_mouse.drag.move_requires_threshold && m_mouse.is_move_start_threshold_position_2D_defined() && m_mouse.is_move_threshold_met(pos)) {
        m_mouse.drag.move_requires_threshold = false;
        m_mouse.set_move_start_threshold_position_2D_as_invalid();
    }

    if (evt.ButtonDown() && wxWindow::FindFocus() != m_canvas)
        // Grab keyboard focus on any mouse click event.
        m_canvas->SetFocus();

    if (evt.Entering()) {
//#if defined(__WXMSW__) || defined(__linux__)
//        // On Windows and Linux needs focus in order to catch key events
        // Set focus in order to remove it from sidebar fields
        if (m_canvas != nullptr) {
            // Only set focus, if the top level window of this canvas is active.
            auto p = dynamic_cast<wxWindow*>(evt.GetEventObject());
            while (p->GetParent())
                p = p->GetParent();
            auto *top_level_wnd = dynamic_cast<wxTopLevelWindow*>(p);
            m_mouse.position = pos.cast<double>();
            m_tooltip_enabled = false;
            // 1) forces a frame render to ensure that m_hover_volume_idxs is updated even when the user right clicks while
            // the context menu is shown, ensuring it to disappear if the mouse is outside any volume and to
            // change the volume hover state if any is under the mouse
            // 2) when switching between 3d view and preview the size of the canvas changes if the side panels are visible,
            // so forces a resize to avoid multiple renders with different sizes (seen as flickering)
            _refresh_if_shown_on_screen();
            m_tooltip_enabled = true;
        }
        m_mouse.set_start_position_2D_as_invalid();
//#endif
    }
    else if (evt.Leaving()) {
        // to remove hover on objects when the mouse goes out of this canvas
        m_mouse.position = Vec2d(-1.0, -1.0);
        m_dirty = true;
    }
    else if (evt.LeftDClick()) {
        // switch to object panel if double click on object, otherwise switch to global panel if double click on background
        if (selected_object_idx >= 0)
            post_event(SimpleEvent(EVT_GLCANVAS_SWITCH_TO_OBJECT));
        else
            post_event(SimpleEvent(EVT_GLCANVAS_SWITCH_TO_GLOBAL));
    }
    else if (evt.LeftDown() || evt.RightDown() || evt.MiddleDown()) {
        //BBS: add orient deactivate logic
        if (!m_gizmos.on_mouse(evt)) {
            if (_deactivate_arrange_menu() || _deactivate_orient_menu())
                return;
        }

        // If user pressed left or right button we first check whether this happened on a volume or not.
        m_layers_editing.state = LayersEditing::Unknown;
        if (mouse_in_layer_editing) {
            // A volume is selected and the mouse is inside the layer thickness bar.
            // Start editing the layer height.
            m_layers_editing.state = LayersEditing::Editing;
            _perform_layer_editing_action(&evt);

            if (!has_mouse_capture()) // ORCA keep tracking mouse position while drag active and cursor not in window bounds
                m_canvas->CaptureMouse();
        }

        else {
            // BBS: define Alt key to enable volume selection mode
            m_selection.set_volume_selection_mode(evt.AltDown() ? Selection::Volume : Selection::Instance);
            // Alt+Shift+click on a volume adds/removes to/from the selection; don't let Shift start a rectangle selection in that case
            const bool alt_shift_volume_click = evt.AltDown() && evt.ShiftDown() && !m_hover_volume_idxs.empty();
            if (evt.LeftDown() && evt.ShiftDown() && !alt_shift_volume_click && m_picking_enabled &&
                m_layers_editing.state != LayersEditing::Editing) {
                if (gizmo_allows_shift_rectangle_selection<GLGizmosManager>(m_gizmos.get_current_type())) {
                    m_rectangle_selection.start_dragging(m_mouse.position, evt.ShiftDown() ? GLSelectionRectangle::Select : GLSelectionRectangle::Deselect);

                    if (!has_mouse_capture())  // ORCA keep tracking mouse position while drag active and cursor not in window bounds
                        m_canvas->CaptureMouse();

                    m_dirty = true;
                }
            }
            else {
                // Select volume in this 3D canvas.
                // Don't deselect a volume if layer editing is enabled or any gizmo is active. We want the object to stay selected
                // during the scene manipulation.

                if (m_picking_enabled && (!any_gizmo_active || !evt.CmdDown()) && (!m_hover_volume_idxs.empty())) {
                    if (evt.LeftDown() && !m_hover_volume_idxs.empty()) {
                        int volume_idx = get_first_hover_volume_idx();
                        bool already_selected = m_selection.contains_volume(volume_idx);
                        bool ctrl_down = evt.CmdDown();
                        bool alt_down  = evt.AltDown();
                        Selection::IndicesList curr_idxs = m_selection.get_volume_idxs();

                        if (already_selected && ctrl_down)
                            m_selection.remove(volume_idx);
                        else if (alt_down && evt.ShiftDown()) {
                            // Alt+Shift toggles the clicked volume in the current volume selection.
                            // Limited to a single object instance. Start a new selection if the
                            // clicked volume belongs to another object/instance.
                            Selection::EMode mode   = Selection::Volume;
                            const GLVolume  *volume = m_volumes.volumes[volume_idx];
                            // Don't require Volume mode: update_type() switches to Instance mode as soon as
                            // all parts of the instance are selected, which would wrongly reset the selection.
                            const bool can_extend = !m_selection.is_empty() && !volume->is_wipe_tower &&
                                                    m_selection.get_object_idx() == volume->object_idx() &&
                                                    m_selection.get_instance_idx() == volume->instance_idx();
                            if (already_selected && can_extend)
                                m_selection.remove_volumes(mode, {(unsigned int) volume_idx});
                            else
                                m_selection.add_volumes(mode, {(unsigned int) volume_idx}, !can_extend);
                        }
                        else if (alt_down) {
                            Selection::EMode mode = Selection::Volume;
                            if (already_selected) {
                                std::vector<unsigned int> volume_idxs;
                                for (auto idx : curr_idxs) { volume_idxs.emplace_back(idx); }
                                m_selection.remove_volumes(mode, volume_idxs);
                            }
                            std::vector<unsigned int> add_volume_idxs;
                            add_volume_idxs.emplace_back(volume_idx);
                            m_selection.add_volumes(mode, add_volume_idxs, true);
                        }
                        else {
                            m_selection.add(volume_idx, !ctrl_down, true);
                            m_mouse.drag.move_requires_threshold = !already_selected;
                            if (already_selected)
                                m_mouse.set_move_start_threshold_position_2D_as_invalid();
                            else
                                m_mouse.drag.move_start_threshold_position_2D = pos;
                        }

                        // propagate event through callback
                        if (curr_idxs != m_selection.get_volume_idxs()) {
                            if (m_selection.is_empty())
                                m_gizmos.reset_all_states();
                            else
                                m_gizmos.refresh_on_off_state();

                            m_gizmos.update_data();
                            post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
                            m_dirty = true;
                        }
                    }
                }

                if (!m_hover_volume_idxs.empty()) {
                    if (evt.LeftDown() && m_moving_enabled && m_mouse.drag.move_volume_idx == -1) {
                        // Only accept the initial position, if it is inside the volume bounding box.
                        int volume_idx = get_first_hover_volume_idx();
                        BoundingBoxf3 volume_bbox = m_volumes.volumes[volume_idx]->transformed_bounding_box();
                        volume_bbox.offset(1.0);
                        const bool is_cut_connector_selected = m_selection.is_any_connector();
                        const Vec3d scene_position = _mouse_to_3d(pos);
                        if ((!any_gizmo_active || !evt.CmdDown()) && volume_bbox.contains(scene_position) && !is_cut_connector_selected) {
                            m_volumes.volumes[volume_idx]->hover = GLVolume::HS_None;
                            // The dragging operation is initiated.
                            m_mouse.drag.move_volume_idx = volume_idx;
                            m_selection.setup_cache();
                            m_mouse.drag.start_position_3D = scene_position;
                            m_sequential_print_clearance_first_displacement = true;
                            m_moving = true;

                            if (!has_mouse_capture()) // ORCA keep tracking mouse position while drag active and cursor not in window bounds
                                m_canvas->CaptureMouse();
                        }
                    }
                }
            }
        }
    }
    else if (evt.Dragging() && evt.LeftIsDown() && m_mouse.drag.move_volume_idx != -1 && m_layers_editing.state == LayersEditing::Unknown) {
        if (m_canvas_type != ECanvasType::CanvasAssembleView) {

            if (!has_mouse_capture()) // ORCA keep tracking mouse position while drag active and cursor not in window bounds
                m_canvas->CaptureMouse();

            if (!m_mouse.drag.move_requires_threshold) {
                m_mouse.dragging = true;
                Vec3d cur_pos = m_mouse.drag.start_position_3D;
                // we do not want to translate objects if the user just clicked on an object while pressing shift to remove it from the selection and then drag
                if (m_selection.contains_volume(get_first_hover_volume_idx())) {
                    const Camera& camera = wxGetApp().plater()->get_camera();
                    if (std::abs(camera.get_dir_forward()(2)) < EPSILON) {
                        // side view -> move selected volumes orthogonally to camera view direction
                        Linef3 ray = mouse_ray(pos);
                        Vec3d dir = ray.unit_vector();
                        // finds the intersection of the mouse ray with the plane parallel to the camera viewport and passing throught the starting position
                        // use ray-plane intersection see i.e. https://en.wikipedia.org/wiki/Line%E2%80%93plane_intersection algebric form
                        // in our case plane normal and ray direction are the same (orthogonal view)
                        // when moving to perspective camera the negative z unit axis of the camera needs to be transformed in world space and used as plane normal
                        Vec3d inters = ray.a + (m_mouse.drag.start_position_3D - ray.a).dot(dir) / dir.squaredNorm() * dir;
                        // vector from the starting position to the found intersection
                        Vec3d inters_vec = inters - m_mouse.drag.start_position_3D;

                        Vec3d camera_right = camera.get_dir_right();
                        Vec3d camera_up = camera.get_dir_up();

                        // finds projection of the vector along the camera axes
                        double projection_x = inters_vec.dot(camera_right);
                        double projection_z = inters_vec.dot(camera_up);

                        // apply offset
                        cur_pos = m_mouse.drag.start_position_3D + projection_x * camera_right + projection_z * camera_up;
                    }
                    else {
                        // Generic view
                        // Get new position at the same Z of the initial click point.
                        float z0 = 0.0f;
                        float z1 = 1.0f;
                        cur_pos = Linef3(_mouse_to_3d(pos, &z0), _mouse_to_3d(pos, &z1)).intersect_plane(m_mouse.drag.start_position_3D(2));
                    }
                }

                TransformationType trafo_type;
                trafo_type.set_relative();
                m_selection.translate(cur_pos - m_mouse.drag.start_position_3D, trafo_type);
                if (current_printer_technology() == ptFFF) {
                    if (fff_print()->config().print_sequence == PrintSequence::ByObject)
                        update_sequential_clearance();
                    else
                        update_compacted_wipe_tower_clearance();
                }
                // BBS
                //wxGetApp().obj_manipul()->set_dirty();
                m_dirty = true;
            }
        }
    }
    else if (evt.Dragging() && evt.LeftIsDown() && m_picking_enabled && m_rectangle_selection.is_dragging()) {
        //BBS not in assemble view
        if (m_canvas_type != ECanvasType::CanvasAssembleView) {

            if (!has_mouse_capture()) // ORCA keep tracking mouse position while drag active and cursor not in window bounds
                m_canvas->CaptureMouse();

            m_rectangle_selection.dragging(pos.cast<double>());
            m_dirty = true;
        }
    }
    else if (evt.Dragging() || is_camera_rotate(evt, swap_mouse_buttons) || is_camera_pan(evt, swap_mouse_buttons)) {
        m_mouse.dragging = true;

        if (m_layers_editing.state != LayersEditing::Unknown && layer_editing_object_idx != -1) {
            if (m_layers_editing.state == LayersEditing::Editing) {
                if (!has_mouse_capture()) // ORCA keep tracking mouse position while drag active and cursor not in window bounds
                    m_canvas->CaptureMouse();

                _perform_layer_editing_action(&evt);
                m_mouse.position = pos.cast<double>();
            }
        }
        // do not process the dragging if the left mouse was set down in another canvas
        else if (is_camera_rotate(evt, swap_mouse_buttons)) {

            if (!has_mouse_capture()) // ORCA keep tracking mouse position while drag active and cursor not in window bounds
                m_canvas->CaptureMouse();

            // Orca: Sphere rotation for painting view
            // if dragging over blank area with left button or button functions swapped then rotate
            if ((any_gizmo_active || swap_mouse_buttons || m_hover_volume_idxs.empty()) && m_mouse.is_start_position_3D_defined()) {
                Camera& camera = wxGetApp().plater()->get_camera();
                auto mult_pref = wxGetApp().app_config->get("camera_orbit_mult");
                // Preferences stores this with FromCDouble (always '.'). std::stod follows
                // LC_NUMERIC, so under de_DE/fr_FR "1.5" becomes 1. Parse with the same
                // locale-independent helper used for arrange distances above.
                const double mult = mult_pref.empty() ? 1.0 : string_to_double_decimal_point(mult_pref);
                const Vec3d rot = (Vec3d(pos.x(), pos.y(), 0.) - m_mouse.drag.start_position_3D) * (PI * TRACKBALLSIZE / 180.) * mult;
                if (this->m_canvas_type == ECanvasType::CanvasAssembleView || m_gizmos.get_current_type() == GLGizmosManager::FdmSupports ||
                    m_gizmos.get_current_type() == GLGizmosManager::Seam || m_gizmos.get_current_type() == GLGizmosManager::MmSegmentation ||
                    m_gizmos.get_current_type() == GLGizmosManager::FuzzySkin || m_gizmos.get_current_type() == GLGizmosManager::PaintSplit ||
                    m_gizmos.get_current_type() == GLGizmosManager::Inset || m_gizmos.get_current_type() == GLGizmosManager::NoTopLayers) {
                    Vec3d rotate_target = Vec3d::Zero();
                    if (!m_selection.is_empty())
                        rotate_target = m_selection.get_bounding_box().center();
                    else
                        rotate_target = volumes_bounding_box().center();
                    camera.rotate_on_sphere_with_target(rot.x(), rot.y(), false, rotate_target);
                }
                else {
                    if (wxGetApp().app_config->get_bool("use_free_camera"))
                        // Virtual track ball (similar to the 3DConnexion mouse).
                        camera.rotate_local_around_target(Vec3d(rot.y(), rot.x(), 0.));
                    else {
                        // Forces camera right vector to be parallel to XY plane in case it has been misaligned using the 3D mouse free rotation.
                        // It is cheaper to call this function right away instead of testing wxGetApp().plater()->get_mouse3d_controller().connected(),
                        // which checks an atomics (flushes CPU caches).
                        // See GH issue #3816.
                        bool rotate_limit = current_printer_technology() != ptSLA;

                        camera.recover_from_free_camera();
                        if (evt.ControlDown() || evt.CmdDown()) {
                            if ((m_rotation_center.x() == 0.f) && (m_rotation_center.y() == 0.f) && (m_rotation_center.z() == 0.f)) {
                                auto canvas_w = float(get_canvas_size().get_width());
                                auto canvas_h = float(get_canvas_size().get_height());
                                Point screen_center(canvas_w/2, canvas_h/2);
                                m_rotation_center = _mouse_to_3d(screen_center);
                                m_rotation_center(2) = 0.f;
                            }
                            camera.rotate_on_sphere_with_target(rot.x(), rot.y(), rotate_limit, m_rotation_center);
                        } else {
                            Vec3d rotate_target = Vec3d::Zero();
                            if (m_canvas_type == ECanvasType::CanvasPreview) {
                                PartPlate *plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
                                if (plate)
                                    rotate_target = plate->get_bounding_box().center();
                            }
                            else {
                                if (!m_selection.is_empty())
                                    rotate_target = m_selection.get_bounding_box().center();
                                else {
                                    // Rotate around the center of objects on current plate
                                    auto bbox = volumes_bounding_box(true);
                                    if (!bbox.defined) {
                                        // Rotate around current plate center if current plate is empty
                                        bbox = wxGetApp().plater()->get_partplate_list().get_curr_plate()->get_bounding_box();
                                    }
                                    rotate_target = bbox.center();
                                }
                            }

                            if (!rotate_target.isZero())
                                camera.rotate_on_sphere_with_target(rot.x(), rot.y(), rotate_limit, rotate_target);
                            else
                                camera.rotate_on_sphere(rot.x(), rot.y(), rotate_limit);
                        }
                    }
                }

                camera.auto_type(Camera::EType::Perspective);
                m_dirty = true;
                m_mouse.ignore_right_up = true;  // will be reset on button up event even if not right button is pressed
            }

            m_camera_movement = true;
            m_mouse.drag.start_position_3D = Vec3d((double)pos(0), (double)pos(1), 0.0);
        }
        else if (is_camera_pan(evt, swap_mouse_buttons)) {

            if (!has_mouse_capture()) // ORCA keep tracking mouse position while drag active and cursor not in window bounds
                m_canvas->CaptureMouse();

            // if dragging with right button or if button functions swapped and dragging with left button over blank area then pan
            if (m_mouse.is_start_position_2D_defined()) {
                // get point in model space at Z = 0
                float z = 0.0f;
                const Vec3d& cur_pos = _mouse_to_3d(pos, &z);
                Vec3d orig = _mouse_to_3d(m_mouse.drag.start_position_2D, &z);
                Camera& camera = wxGetApp().plater()->get_camera();
                if (this->m_canvas_type != ECanvasType::CanvasAssembleView) {
                    // Orca: Use a constrained camera when navigating the 3D scene with a regular mouse, if the free camera is not selected
                    if (!wxGetApp().app_config->get_bool("use_free_camera"))
                        // Forces camera right vector to be parallel to XY plane in case it has been misaligned using the 3D mouse free rotation.
                        // It is cheaper to call this function right away instead of testing wxGetApp().plater()->get_mouse3d_controller().connected(),
                        // which checks an atomics (flushes CPU caches).
                        // See GH issue #3816.
                        camera.recover_from_free_camera();
                }

                camera.set_target(camera.get_target() + orig - cur_pos);
                m_dirty = true;
                m_mouse.ignore_right_up = true;  // will be reset on button up event even if not right button is pressed
            }

            m_camera_movement = true;
            m_mouse.drag.start_position_2D = pos;
        }
    }
    else if ((evt.LeftUp() || evt.MiddleUp() || evt.RightUp()) ||
               (m_camera_movement && !is_camera_rotate(evt, swap_mouse_buttons) && !is_camera_pan(evt, swap_mouse_buttons))) {
        m_mouse.position = pos.cast<double>();

        if (swap_mouse_buttons ? evt.RightUp() : evt.LeftUp()) {
            m_rotation_center(0) = m_rotation_center(1) = m_rotation_center(2) = 0.f;
        }

        if (m_layers_editing.state != LayersEditing::Unknown) {
            m_layers_editing.state = LayersEditing::Unknown;
            _stop_timer();
            m_layers_editing.accept_changes(*this);
        }
        else if (m_mouse.drag.move_volume_idx != -1 && m_mouse.dragging) {
            do_move(L("Move Object"));
            // BBS
            //wxGetApp().obj_manipul()->set_dirty();
            // Let the plater know that the dragging finished, so a delayed refresh
            // of the scene with the background processing data should be performed.
            post_event(SimpleEvent(EVT_GLCANVAS_MOUSE_DRAGGING_FINISHED));
        }
        else if (evt.LeftUp() && m_picking_enabled && m_rectangle_selection.is_dragging() && m_layers_editing.state != LayersEditing::Editing) {
            //BBS: don't use alt as de-select
            //if (evt.ShiftDown() || evt.AltDown())
            if (evt.ShiftDown())
                _update_selection_from_hover();

            m_rectangle_selection.stop_dragging();
        }
        else if (evt.LeftUp() && !m_mouse.ignore_left_up && !m_mouse.dragging && m_hover_volume_idxs.empty() && m_hover_plate_idxs.empty() && !is_layers_editing_enabled()) {
            // deselect and propagate event through callback
            if (!evt.ShiftDown() && (!any_gizmo_active || !evt.CmdDown()) && m_picking_enabled)
                deselect_all();
        }
        //BBS Select plate in this 3D canvas.
        // The left up may come from an ImGui window (e.g. a drag started on the gizmo floating window and released over the bed),
        // in which case it must not be treated as a click on the plate, otherwise the gizmo would be closed (see deselect_all below).
        else if (evt.LeftUp() && !m_mouse.ignore_left_up && !m_mouse.dragging && m_picking_enabled && !m_hover_plate_idxs.empty() && (m_canvas_type == CanvasView3D) && !is_layers_editing_enabled())
        {
                int hover_idx = m_hover_plate_idxs.front();
                wxGetApp().plater()->select_plate_by_hover_id(hover_idx);
                //wxGetApp().plater()->get_partplate_list().select_plate_view();
                //deselect all the objects
                if (m_gizmos.get_current_type() != GLGizmosManager::MeshBoolean && m_hover_volume_idxs.empty())
                    deselect_all();
        }
        else if (evt.RightUp() && !is_layers_editing_enabled()) {
            // forces a frame render to ensure that m_hover_volume_idxs is updated even when the user right clicks while
            // the context menu is already shown
            render();
            // Orca: do not select the hovered volume when ending a camera pan/rotation
            if (should_select_hovered_volume_on_right_up(m_mouse.ignore_right_up, m_hover_volume_idxs.empty())) {
                // if right clicking on volume, propagate event through callback (shows context menu)
                int volume_idx = get_first_hover_volume_idx();
                if (!m_volumes.volumes[volume_idx]->is_wipe_tower // no context menu for the wipe tower
                    /*&& m_gizmos.get_current_type() != GLGizmosManager::SlaSupports*/)  // disable context menu when the gizmo is open
                {
                    // forces the selection of the volume
                    /* m_selection.add(volume_idx); // #et_FIXME_if_needed
                     * To avoid extra "Add-Selection" snapshots,
                     * call add() with check_for_already_contained=true
                     * */
                    m_selection.add(volume_idx, true, true);
                    m_gizmos.refresh_on_off_state();
                    post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
                    m_gizmos.update_data();
                    // BBS
                    //wxGetApp().obj_manipul()->set_dirty();
                    // forces a frame render to update the view before the context menu is shown
                    render();
                }
            }

            //BBS change plate selection
            if (!m_hover_plate_idxs.empty() && (m_canvas_type == CanvasView3D) && !m_mouse.dragging) {
                int hover_idx = m_hover_plate_idxs.front();
                wxGetApp().plater()->select_plate_by_hover_id(hover_idx, true);
                if (m_hover_volume_idxs.empty())
                    deselect_all();
                render();
            }

            //ORCA allow right click on empty space while an object selected
            if (m_hover_plate_idxs.empty() && m_hover_volume_idxs.empty() && (m_canvas_type == CanvasView3D) && !m_mouse.dragging) {
                deselect_all();
                render();
            }

            Vec2d logical_pos = pos.cast<double>();
#if ENABLE_RETINA_GL
            const float factor = m_retina_helper->get_scale_factor();
            logical_pos = logical_pos.cwiseQuotient(Vec2d(factor, factor));
#endif // ENABLE_RETINA_GL

            if (!m_mouse.ignore_right_up && m_gizmos.get_current_type() == GLGizmosManager::EType::Undefined) {
                //BBS post right click event
                if (!m_hover_plate_idxs.empty()) {
                    post_event(RBtnPlateEvent(EVT_GLCANVAS_PLATE_RIGHT_CLICK, { logical_pos, m_hover_plate_idxs.front() }));
                }
                else {
                    // do not post the event if the user is panning the scene
                    // or if right click was done over the wipe tower
                    bool post_right_click_event = m_hover_volume_idxs.empty() || !m_volumes.volumes[get_first_hover_volume_idx()]->is_wipe_tower;
                    if (post_right_click_event)
                        post_event(RBtnEvent(EVT_GLCANVAS_RIGHT_CLICK, { logical_pos, m_hover_volume_idxs.empty() }));
                }
            }
        }

        mouse_up_cleanup();
    }
    else if (evt.Moving()) {
        m_mouse.position = pos.cast<double>();

        // updates gizmos overlay
        if (m_selection.is_empty())
            m_gizmos.reset_all_states();

        m_dirty = true;
    }
    else
        evt.Skip();

    // Detection of doubleclick on text to open emboss edit window
    auto type = m_gizmos.get_current_type();
    if (evt.LeftDClick() && !m_hover_volume_idxs.empty() &&
        (type == GLGizmosManager::EType::Undefined ||
         type == GLGizmosManager::EType::Move ||
         type == GLGizmosManager::EType::Rotate ||
         type == GLGizmosManager::EType::Scale ||
         type == GLGizmosManager::EType::Emboss ||
         type == GLGizmosManager::EType::Svg) ) {
        for (int hover_volume_id : m_hover_volume_idxs) {
            const GLVolume &hover_gl_volume = *m_volumes.volumes[hover_volume_id];
            int object_idx = hover_gl_volume.object_idx();
            if (object_idx < 0 || static_cast<size_t>(object_idx) >= m_model->objects.size()) continue;
            const ModelObject* hover_object = m_model->objects[object_idx];
            int hover_volume_idx = hover_gl_volume.volume_idx();
            if (hover_volume_idx < 0 || static_cast<size_t>(hover_volume_idx) >= hover_object->volumes.size()) continue;
            const ModelVolume* hover_volume = hover_object->volumes[hover_volume_idx];

            if (hover_volume->text_configuration.has_value()) {
                m_selection.add_volumes(Selection::EMode::Volume, {(unsigned) hover_volume_id});
                if (type != GLGizmosManager::EType::Emboss)
                    m_gizmos.open_gizmo(GLGizmosManager::EType::Emboss);
                wxGetApp().obj_list()->update_selections();
                return;
            } else if (hover_volume->emboss_shape.has_value()) {
                m_selection.add_volumes(Selection::EMode::Volume, {(unsigned) hover_volume_id});
                if (type != GLGizmosManager::EType::Svg)
                    m_gizmos.open_gizmo(GLGizmosManager::EType::Svg);
                wxGetApp().obj_list()->update_selections();
                return;
            }
        }

        // BBS-style double click: select the individual part under the cursor (switching
        // to volume selection mode inside multi-part objects) and bring up the object list.
        if (m_hover_volume_idxs.size() == 1 && m_canvas_type == ECanvasType::CanvasView3D) {
            const int hover_volume_id = get_first_hover_volume_idx();
            if (hover_volume_id >= 0 && static_cast<size_t>(hover_volume_id) < m_volumes.volumes.size()) {
                const GLVolume &hover_gl_volume = *m_volumes.volumes[hover_volume_id];
                const int       object_idx      = hover_gl_volume.object_idx();
                if (object_idx >= 0 && static_cast<size_t>(object_idx) < m_model->objects.size()) {
                    const ModelObject *hover_object     = m_model->objects[object_idx];
                    const int          hover_volume_idx = hover_gl_volume.volume_idx();
                    if (hover_volume_idx >= 0 && static_cast<size_t>(hover_volume_idx) < hover_object->volumes.size()) {
                        const size_t part_count = hover_object->volumes.size();
                        if (!(part_count == 1 && m_selection.is_single_full_object())) {
                            m_selection.add_volumes(Selection::EMode::Volume, {(unsigned) hover_volume_id});
                            if (part_count >= 2) {
                                m_selection.unlock_volume_selection_mode();
                                m_selection.set_volume_selection_mode(Selection::Volume);
                            }
                            m_gizmos.refresh_on_off_state();
                            m_gizmos.update_data();
                            post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
                            wxGetApp().obj_list()->update_selections();
                            wxGetApp().params_panel()->switch_to_object();
                            m_dirty = true;
                            return;
                        }
                    }
                }
            }
        }
    }

    if (m_moving)
        show_sinking_contours();

#ifdef __WXMSW__
	if (on_enter_workaround)
		m_mouse.position = Vec2d(-1., -1.);
#endif /* __WXMSW__ */
}

void GLCanvas3D::on_paint(wxPaintEvent& evt)
{
    if (m_initialized)
        m_dirty = true;
    else
        // Call render directly, so it gets initialized immediately, not from On Idle handler.
        this->render();
}

void GLCanvas3D::force_set_focus() {
    m_canvas->SetFocus();
};

void GLCanvas3D::on_set_focus(wxFocusEvent& evt)
{
    if (!canvas_key_down(WXK_CONTROL))
        ctrl_key_released();
    m_tooltip_enabled = false;
    if (m_canvas_type == ECanvasType::CanvasPreview) {
        // update thumbnails and update plate toolbar
        wxGetApp().plater()->update_all_plate_thumbnails();
        _update_imgui_select_plate_toolbar();
    }
    _refresh_if_shown_on_screen();
    m_tooltip_enabled = true;
    m_is_touchpad_navigation = wxGetApp().app_config->get_bool("camera_navigation_style");
}

bool GLCanvas3D::is_camera_rotate(const wxMouseEvent& evt, const bool buttonsSwapped) const
{
    if (m_is_touchpad_navigation) {
        return evt.Moving() && evt.AltDown() && !evt.ShiftDown();
    } else {
        return evt.Dragging() && (buttonsSwapped ? evt.RightIsDown() : evt.LeftIsDown());
    }
}

bool GLCanvas3D::is_camera_pan(const wxMouseEvent& evt, const bool buttonsSwapped) const
{
    if (m_is_touchpad_navigation) {
        return evt.Moving() && evt.ShiftDown() && !evt.AltDown();
    } else {
        return evt.Dragging() && (evt.MiddleIsDown() || (buttonsSwapped ? evt.LeftIsDown() : evt.RightIsDown()));
    }
}

Size GLCanvas3D::get_canvas_size() const
{
    int w = 0;
    int h = 0;

    if (m_canvas != nullptr)
        m_canvas->GetSize(&w, &h);

#if ENABLE_RETINA_GL
    const float factor = m_retina_helper->get_scale_factor();
    w *= factor;
    h *= factor;
#else
    const float factor = 1.0f;
#endif

    return Size(w, h, factor);
}

Vec2d GLCanvas3D::get_local_mouse_position() const
{
    if (m_canvas == nullptr)
		return Vec2d::Zero();

    // Edge: agent test mode, the pointer the canvas commands move (AgentPointer.hpp).
    if (AgentPointer::engaged()) {
        const AgentPointer::State& s = AgentPointer::state();
        return s.canvas == m_canvas && s.inside ? Vec2d(s.x, s.y) : Vec2d(-1.0, -1.0);
    }

    wxPoint mouse_pos = m_canvas->ScreenToClient(wxGetMousePosition());
    const double factor =
#if ENABLE_RETINA_GL
        m_retina_helper->get_scale_factor();
#else
        1.0;
#endif
    return Vec2d(factor * mouse_pos.x, factor * mouse_pos.y);
}

void GLCanvas3D::set_tooltip(const std::string& tooltip)
{
    if (m_canvas != nullptr)
        m_tooltip.set_text(tooltip);
}

bool GLCanvas3D::move_changes_nothing() const
{
    if (m_model == nullptr || m_canvas_type == ECanvasType::CanvasAssembleView || m_selection.get_mode() != Selection::Instance)
        return false;

    const int object_count = static_cast<int>(m_model->objects.size());
    // A prime tower is not an object: do_move() writes where it went into the settings.
    for (unsigned int i : m_selection.get_volume_idxs()) {
        const int object_idx = m_volumes.volumes[i]->object_idx();
        if (object_idx < 0 || object_idx >= object_count)
            return false;
    }

    AutoDropRule rule;
    rule.sla = current_printer_technology() == ptSLA;
    // Every instance, not only the selected ones: do_move() drops whichever of them floats.
    std::set<std::pair<int, int>> done;
    for (const GLVolume* v : m_volumes.volumes) {
        const int object_idx = v->object_idx();
        if (v->volume_idx() < 0 || object_idx < 0 || object_idx >= object_count || !done.emplace(object_idx, v->instance_idx()).second)
            continue;
        if (!auto_drop_undoes_move(*m_model->objects[object_idx], size_t(v->instance_idx()), v->get_instance_transformation().get_matrix(), rule))
            return false;
    }
    return true;
}

void GLCanvas3D::do_move(const std::string& snapshot_type, bool force_volume_move, bool fix_flying_instances)
{
    if (m_model == nullptr)
        return;

    if (!snapshot_type.empty())
        wxGetApp().plater()->take_snapshot(snapshot_type);

    std::set<std::pair<int, int>> done;  // keeps track of modified instances
    bool object_moved = false;

    // BBS: support wipe-tower for multi-plates
    int n_plates = wxGetApp().plater()->get_partplate_list().get_plate_count();
    std::vector<Vec3d> wipe_tower_origins(n_plates, Vec3d::Zero());
    // Per-object prime towers dragged: volume id, new position (plate coordinates).
    std::vector<std::pair<int, Vec2d>> object_towers_moved;

    Selection::EMode selection_mode = m_selection.get_mode();

    for (const GLVolume* v : m_volumes.volumes) {
        int object_idx = v->object_idx();
        int instance_idx = v->instance_idx();
        int volume_idx = v->volume_idx();

        if (volume_idx < 0)
            continue;

        std::pair<int, int> done_id(object_idx, instance_idx);

        if (0 <= object_idx && object_idx < (int)m_model->objects.size()) {
            done.insert(done_id);

            // Move instances/volumes
            ModelObject* model_object = m_model->objects[object_idx];
            if (model_object != nullptr) {
                if (selection_mode == Selection::Instance && !force_volume_move) {
                    if (m_canvas_type == GLCanvas3D::ECanvasType::CanvasAssembleView) {
                        if ((model_object->instances[instance_idx]->get_assemble_offset() - v->get_instance_offset()).norm() > 1e-2) {
                            model_object->instances[instance_idx]->set_assemble_transformation(v->get_instance_transformation());
                        }
                    } else {
                        model_object->instances[instance_idx]->set_transformation(v->get_instance_transformation());
                    }
                }
                else if (selection_mode == Selection::Volume || force_volume_move) {
                    auto cur_mv = model_object->volumes[volume_idx];
                    if (cur_mv->get_transformation() != v->get_volume_transformation()) {
                        cur_mv->set_transformation(v->get_volume_transformation());
                        // BBS: backup
                        Slic3r::save_object_mesh(*model_object);
                    }
                }

                object_moved = true;
                model_object->invalidate_bounding_box();
            }
        }
        else if (object_idx >= 1000 && object_idx < 1000 + n_plates) {
            // Move a wipe tower proxy.
            wipe_tower_origins[object_idx - 1000] = v->get_volume_offset();
        }
        else if (is_object_tower_volume_id(object_idx) && m_canvas_type != ECanvasType::CanvasAssembleView) {
            // Per-object prime tower: only one that was dragged (every tower preview passes here).
            const int   plate_id = tower_volume_plate(object_idx);
            const auto  loaded   = m_object_tower_loaded_pos.find(object_idx);
            if (plate_id < 0 || plate_id >= n_plates || loaded == m_object_tower_loaded_pos.end())
                continue;
            const Vec3d plate_origin = wxGetApp().plater()->get_partplate_list().get_plate(plate_id)->get_origin();
            const Vec2d pos          = Vec2d(v->get_volume_offset().x() - plate_origin.x(), v->get_volume_offset().y() - plate_origin.y());
            if ((pos - loaded->second).norm() > 0.01)
                object_towers_moved.emplace_back(object_idx, pos);
        }
    }

    // Per-object prime towers (PR 5, design 2.5): a dragged tower is stored on its object as an offset from the copy's
    // bounding-box centre (prime_tower_offset_x/y), so it moves with the object; the slicer checks it is clear.
    for (const auto &[volume_id, pos] : object_towers_moved) {
        PartPlate *plate = wxGetApp().plater()->get_partplate_list().get_plate(tower_volume_plate(volume_id));
        const int  slot  = object_tower_slot(volume_id);
        if (plate == nullptr || slot >= int(plate->object_tower_previews().size()))
            continue;
        ObjectTowerPreview &preview = plate->object_tower_previews()[size_t(slot)];
        for (ModelObject *model_object : m_model->objects)
            for (const ModelInstance *instance : model_object->instances) {
                if (instance->id() != preview.instance_id)
                    continue;
                const Vec3d moved  = instance->get_offset() - preview.instance_offset;
                const Vec2d offset = pos - (preview.copy_center + Vec2d(moved.x(), moved.y()));
                model_object->config.set_key_value("prime_tower_offset_x", new ConfigOptionFloat(offset.x()));
                model_object->config.set_key_value("prime_tower_offset_y", new ConfigOptionFloat(offset.y()));
                // Drawn where it was dropped until the background apply plans it again.
                preview.pos      = pos - Vec2d(moved.x(), moved.y());
                preview.placed   = true;
                preview.rejected = false;
                object_moved     = true;
            }
    }

    //BBS: notify instance updates to part plater list
    // Orca #15613: only what moved - the selected instances, or every instance of an object one of
    // whose parts moved. Notifying a plate about an instance that stayed put invalidates its slice
    // result, and notifying instance 0 alone left a moved copy unregistered on its new plate.
    {
        const bool whole_object = selection_mode == Selection::Volume || force_volume_move;
        std::set<std::pair<int, int>> notified;
        for (unsigned int i : m_selection.get_volume_idxs()) {
            const GLVolume* v          = m_volumes.volumes[i];
            const int       object_idx = v->object_idx();
            if (object_idx < 0 || object_idx >= static_cast<int>(m_model->objects.size()))
                continue;
            const std::pair<int, int> key(object_idx, whole_object ? -1 : v->instance_idx());
            if (notified.insert(key).second)
                m_selection.notify_instance_update(key.first, key.second);
        }
    }

    // Fixes flying instances (skipped when the caller wants an instance to stay where it was put, and for objects with
    // Auto-Drop off: Orca #11801 / #15465, the rule in libslic3r/AutoDrop.hpp)
    for (const std::pair<int, int>& i : done) {
        ModelObject* m = m_model->objects[i.first];
        AutoDropRule rule;
        rule.sla = current_printer_technology() == ptSLA;
        //BBS: don't call translate if the z is zero
        if (const double shift_z = fix_flying_instances ? auto_drop_shift(*m, size_t(i.second), rule) : 0.; shift_z != 0.) {
            const Vec3d shift(0.0, 0.0, shift_z);
            m_selection.translate(i.first, i.second, shift);
            m->translate_instance(i.second, shift);
            //BBS: notify instance updates to part plater list
            m_selection.notify_instance_update(i.first, i.second);
        }
        wxGetApp().obj_list()->update_info_items(static_cast<size_t>(i.first));
    }
    //BBS: nofity object list to update
    wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();

    EDGE_LIFECYCLE_FIRE_IF(object_moved, LifecycleEvent::ObjectTransformed,
        ctx.code = LifecycleEvtCode::Ok;
        ctx.msg  = "moved";
        if (done.size() == 1)
            ctx.name = m_model->objects[done.begin()->first]->name;);
    if (object_moved)
        post_event(SimpleEvent(EVT_GLCANVAS_INSTANCE_MOVED));

    // BBS: support wipe-tower for multi-plates
    for (int plate_id = 0; plate_id < wipe_tower_origins.size(); plate_id++) {
        Vec3d& wipe_tower_origin = wipe_tower_origins[plate_id];
        if (wipe_tower_origin == Vec3d::Zero())
            continue;

        PartPlateList& ppl = wxGetApp().plater()->get_partplate_list();
        DynamicConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
        Vec3d plate_origin = ppl.get_plate(plate_id)->get_origin();
        ConfigOptionFloat wipe_tower_x(wipe_tower_origin(0) - plate_origin(0));
        ConfigOptionFloat wipe_tower_y(wipe_tower_origin(1) - plate_origin(1));

        ConfigOptionFloats* wipe_tower_x_opt = proj_cfg.option<ConfigOptionFloats>("wipe_tower_x", true);
        ConfigOptionFloats* wipe_tower_y_opt = proj_cfg.option<ConfigOptionFloats>("wipe_tower_y", true);
        wipe_tower_x_opt->set_at(&wipe_tower_x, plate_id, 0);
        wipe_tower_y_opt->set_at(&wipe_tower_y, plate_id, 0);
    }

    reset_sequential_print_clearance();

    wxGetApp().plater()->notify_filament_usage_changed();

    m_dirty = true;
}

void GLCanvas3D::do_rotate(const std::string& snapshot_type)
{
    if (m_model == nullptr)
        return;

    if (!snapshot_type.empty())
        wxGetApp().plater()->take_snapshot(snapshot_type);

    // stores current min_z of instances
    std::map<std::pair<int, int>, double> min_zs;
    for (int i = 0; i < static_cast<int>(m_model->objects.size()); ++i) {
        const ModelObject* obj = m_model->objects[i];
        for (int j = 0; j < static_cast<int>(obj->instances.size()); ++j) {
            if (snapshot_type == L("Gizmo-Place on Face") && m_selection.get_object_idx() == i) {
                // This means we are flattening this object. In that case pretend
                // that it is not sinking (even if it is), so it is placed on bed
                // later on (whatever is sinking will be left sinking).
                min_zs[{ i, j }] = SINKING_Z_THRESHOLD;
            }
            else
                min_zs[{ i, j }] = obj->instance_bounding_box(j).min.z();

        }
    }

    std::set<std::pair<int, int>> done;  // keeps track of modified instances

    Selection::EMode selection_mode = m_selection.get_mode();

    for (const GLVolume* v : m_volumes.volumes) {
        const int object_idx = v->object_idx();
        if (object_idx < 0 || (int)m_model->objects.size() <= object_idx)
            continue;

        const int instance_idx = v->instance_idx();
        const int volume_idx = v->volume_idx();

        if (volume_idx < 0)
            continue;

        done.insert(std::pair<int, int>(object_idx, instance_idx));

        // Rotate instances/volumes.
        ModelObject* model_object = m_model->objects[object_idx];
        if (model_object != nullptr) {
            if (selection_mode == Selection::Instance) {
                if (m_canvas_type == GLCanvas3D::ECanvasType::CanvasAssembleView) {
                    model_object->instances[instance_idx]->set_assemble_from_transform(v->get_instance_transformation().get_matrix());
                } else {
                    model_object->instances[instance_idx]->set_transformation(v->get_instance_transformation());
                }
            }
            else if (selection_mode == Selection::Volume) {
                auto cur_mv = model_object->volumes[volume_idx];
                if (cur_mv->get_transformation() != v->get_volume_transformation()) {
                    cur_mv->set_transformation(v->get_volume_transformation());
                    // BBS: backup
                    Slic3r::save_object_mesh(*model_object);
                }
            }
            model_object->invalidate_bounding_box();
        }
    }

    // Prime tower (WipeTower2 only): the Rotate tool turns its proxy about Z around its centre,
    // which moves the anchor corner. Write the corner back per plate like do_move() does, and the
    // angle - one print setting shared by every plate's tower - into the Process tab.
    std::optional<double> wipe_tower_angle_deg;
    if (m_selection.is_wipe_tower() && m_canvas_type != CanvasAssembleView && wipe_tower_rotation_supported()) {
        PartPlateList& ppl      = wxGetApp().plater()->get_partplate_list();
        const int      n_plates = ppl.get_plate_count();
        for (unsigned int idx : m_selection.get_volume_idxs()) {
            const GLVolume* v        = m_volumes.volumes[idx];
            const int       plate_id = v->object_idx() - 1000;
            if (!v->is_wipe_tower || plate_id < 0 || plate_id >= n_plates)
                continue;
            DynamicConfig&    proj_cfg     = wxGetApp().preset_bundle->project_config;
            const Vec3d       plate_origin = ppl.get_plate(plate_id)->get_origin();
            const Vec3d       offset       = v->get_volume_offset();
            ConfigOptionFloat wipe_tower_x(offset.x() - plate_origin.x());
            ConfigOptionFloat wipe_tower_y(offset.y() - plate_origin.y());
            proj_cfg.option<ConfigOptionFloats>("wipe_tower_x", true)->set_at(&wipe_tower_x, plate_id, 0);
            proj_cfg.option<ConfigOptionFloats>("wipe_tower_y", true)->set_at(&wipe_tower_y, plate_id, 0);
            wipe_tower_angle_deg = Geometry::rad2deg(v->get_volume_rotation().z());
        }
    }

    //BBS: notify instance updates to part plater list
    m_selection.notify_instance_update(-1, -1);
    if (m_canvas_type != CanvasAssembleView) {
        // Fixes sinking/flying instances. Objects with Auto-Drop off keep their Z (Orca #11801 / #15465), except when
        // laid on a face, an explicit drop (D10).
        const bool lay_on_face = snapshot_type == L("Gizmo-Place on Face");
        for (const std::pair<int, int> &i : done) {
            ModelObject *m = m_model->objects[i.first];

            AutoDropRule rule;
            if (const auto it = min_zs.find({ i.first, i.second }); it != min_zs.end())
                rule.min_z_before = it->second;
            rule.force = lay_on_face && m_selection.get_object_idx() == i.first;
            // BBS: don't call translate if the z is zero; leave sinking instances as sinking
            if (const double shift_z = auto_drop_shift(*m, size_t(i.second), rule); shift_z != 0.) {
                const Vec3d shift(0.0, 0.0, shift_z);
                m_selection.translate(i.first, i.second, shift);
                m->translate_instance(i.second, shift);
                // BBS: notify instance updates to part plater list
                m_selection.notify_instance_update(i.first, i.second);
            }

            wxGetApp().obj_list()->update_info_items(static_cast<size_t>(i.first));
        }

        // Lay on face of a single part: whatever the drop above made of the convex hulls, the object's lowest point
        // has to end up on the bed, as it does when the whole object is laid on a face. The object's instances all
        // share the part, so every one of them is dropped.
        if (snapshot_type == L("Gizmo-Place on Face") && m_selection.is_single_volume()) {
            const int object_idx = m_selection.get_object_idx();
            if (object_idx >= 0 && object_idx < static_cast<int>(m_model->objects.size())) {
                ModelObject* m = m_model->objects[object_idx];
                m->invalidate_bounding_box();
                for (int j = 0; j < static_cast<int>(m->instances.size()); ++j) {
                    const double z_shift = bed_drop_shift(*m, static_cast<size_t>(j));
                    if (z_shift == 0.0)
                        continue;
                    const Vec3d shift(0.0, 0.0, z_shift);
                    m_selection.translate(object_idx, j, shift);
                    m->translate_instance(j, shift);
                    m_selection.notify_instance_update(object_idx, j);
                }
                wxGetApp().obj_list()->update_info_items(static_cast<size_t>(object_idx));
            }
        }
    }
    //BBS: nofity object list to update
    wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();

    EDGE_LIFECYCLE_FIRE_IF(!done.empty(), LifecycleEvent::ObjectTransformed,
        ctx.code = LifecycleEvtCode::Ok;
        ctx.msg  = "rotated";
        if (done.size() == 1)
            ctx.name = m_model->objects[done.begin()->first]->name;);
    if (!done.empty())
        post_event(SimpleEvent(EVT_GLCANVAS_INSTANCE_ROTATED));

    // After the plates were told: this reloads the scene, which re-clamps the turned tower
    // onto the bed (PartPlate::estimate_wipe_tower_polygon) and re-slices.
    if (wipe_tower_angle_deg)
        wxGetApp().plater()->set_wipe_tower_rotation_angle(*wipe_tower_angle_deg);

    m_dirty = true;
}

void GLCanvas3D::do_scale(const std::string& snapshot_type)
{
    if (m_model == nullptr)
        return;

    if (!snapshot_type.empty())
        wxGetApp().plater()->take_snapshot(snapshot_type);

    // stores current min_z of instances
    std::map<std::pair<int, int>, double> min_zs;
    if (!snapshot_type.empty()) {
        for (int i = 0; i < static_cast<int>(m_model->objects.size()); ++i) {
            const ModelObject* obj = m_model->objects[i];
            for (int j = 0; j < static_cast<int>(obj->instances.size()); ++j) {
                min_zs[{ i, j }] = obj->instance_bounding_box(j).min.z();
            }
        }
    }

    std::set<std::pair<int, int>> done;  // keeps track of modified instances

    Selection::EMode selection_mode = m_selection.get_mode();

    for (const GLVolume* v : m_volumes.volumes) {
        const int object_idx = v->object_idx();
        if (object_idx < 0 || (int)m_model->objects.size() <= object_idx)
            continue;

        const int instance_idx = v->instance_idx();
        const int volume_idx = v->volume_idx();

        if (volume_idx < 0)
            continue;

        done.insert(std::pair<int, int>(object_idx, instance_idx));

        // Rotate instances/volumes
        ModelObject* model_object = m_model->objects[object_idx];
        if (model_object != nullptr) {
            if (selection_mode == Selection::Instance) {
                ModelInstance* instance = model_object->instances[instance_idx];
                // ORCA: Apply the same change of scale to the pose in the assembly view.
                // Done here, after the snapshot is taken, so that undo reverts it.
                const Transform3d change = instance->get_transformation().get_matrix_no_offset().inverse() *
                                           v->get_instance_transformation().get_matrix_no_offset();
                // Edge: only on the plate canvas, where the GLVolume holds the plate pose. The assembly view has no scale
                // tool today; if it ever calls do_scale(), its GLVolumes hold the assembly pose and this would apply twice.
                if (m_canvas_type != ECanvasType::CanvasAssembleView && instance->is_assemble_initialized() &&
                    !change.isApprox(Transform3d::Identity()))
                    instance->set_assemble_from_transform(instance->get_assemble_transformation().get_matrix() * change);
                instance->set_transformation(v->get_instance_transformation());
            }
            else if (selection_mode == Selection::Volume) {
                auto cur_mv = model_object->volumes[volume_idx];
                if (cur_mv->get_transformation() != v->get_volume_transformation()) {
                    model_object->instances[instance_idx]->set_transformation(v->get_instance_transformation());
                    cur_mv->set_transformation(v->get_volume_transformation());
                    // BBS: backup
                    Slic3r::save_object_mesh(*model_object);
                }
            }
            model_object->invalidate_bounding_box();
        }
    }

    //BBS: notify instance updates to part plater list
    m_selection.notify_instance_update(-1, -1);

    // Edge (Airbrush P3, A4): grain is a printed size, so an airbrushed part re-bakes at its new scale.
    {
        std::set<int> objects_done;
        for (const std::pair<int, int>& i : done)
            if (objects_done.insert(i.first).second)
                for (ModelVolume* mv : m_model->objects[i.first]->volumes)
                    if (mv->airbrush_field && Airbrush::airbrush_rebake_after_scale(*mv))
                        BOOST_LOG_TRIVIAL(info) << "Airbrush: re-baked '" << mv->name << "' at its new scale";
    }

    // Fixes sinking/flying instances; objects with Auto-Drop off keep their Z (Orca #11801 / #15465)
    for (const std::pair<int, int>& i : done) {
        ModelObject* m = m_model->objects[i.first];

        AutoDropRule rule;
        const auto   it = min_zs.find({ i.first, i.second });
        rule.min_z_before = it != min_zs.end() ? it->second : 0.;
        //BBS: don't call translate if the z is zero; leave sinking instances as sinking
        if (const double shift_z = auto_drop_shift(*m, size_t(i.second), rule); shift_z != 0.) {
            Vec3d shift(0.0, 0.0, shift_z);
            m_selection.translate(i.first, i.second, shift);
            m->translate_instance(i.second, shift);
            //BBS: notify instance updates to part plater list
            m_selection.notify_instance_update(i.first, i.second);
        }
        wxGetApp().obj_list()->update_info_items(static_cast<size_t>(i.first));
    }
    //BBS: nofity object list to update
    wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();
    //BBS: notify object info update
    wxGetApp().plater()->show_object_info();

    EDGE_LIFECYCLE_FIRE_IF(!done.empty(), LifecycleEvent::ObjectTransformed,
        ctx.code = LifecycleEvtCode::Ok;
        ctx.msg  = "scaled";
        if (done.size() == 1)
            ctx.name = m_model->objects[done.begin()->first]->name;);
    if (!done.empty())
        post_event(SimpleEvent(EVT_GLCANVAS_INSTANCE_SCALED));

    m_dirty = true;
}

void GLCanvas3D::do_center()
{
    if (m_model == nullptr)
        return;

    m_selection.center();
}

void GLCanvas3D::do_drop()
{
    if (m_model == nullptr)
        return;

    m_selection.drop();
}

void GLCanvas3D::do_center_plate(const int plate_idx) {
    if (m_model == nullptr)
        return;

    m_selection.center_plate(plate_idx);
}

void GLCanvas3D::do_mirror(const std::string& snapshot_type)
{
    if (m_model == nullptr)
        return;

    if (!snapshot_type.empty())
        wxGetApp().plater()->take_snapshot(snapshot_type);

    // stores current min_z of instances
    std::map<std::pair<int, int>, double> min_zs;
    if (!snapshot_type.empty()) {
        for (int i = 0; i < static_cast<int>(m_model->objects.size()); ++i) {
            const ModelObject* obj = m_model->objects[i];
            for (int j = 0; j < static_cast<int>(obj->instances.size()); ++j) {
                min_zs[{ i, j }] = obj->instance_bounding_box(j).min.z();
            }
        }
    }

    std::set<std::pair<int, int>> done;  // keeps track of modified instances

    Selection::EMode selection_mode = m_selection.get_mode();

    for (const GLVolume* v : m_volumes.volumes) {
        int object_idx = v->object_idx();
        if (object_idx < 0 || (int)m_model->objects.size() <= object_idx)
            continue;

        int instance_idx = v->instance_idx();
        int volume_idx = v->volume_idx();

        done.insert(std::pair<int, int>(object_idx, instance_idx));

        // Mirror instances/volumes
        ModelObject* model_object = m_model->objects[object_idx];
        if (model_object != nullptr) {
            if (selection_mode == Selection::Instance)
                model_object->instances[instance_idx]->set_transformation(v->get_instance_transformation());
            else if (selection_mode == Selection::Volume) {
                if (model_object->volumes[volume_idx]->get_transformation() != v->get_volume_transformation()) {
                    model_object->volumes[volume_idx]->set_transformation(v->get_volume_transformation());
                    // BBS: backup
                    Slic3r::save_object_mesh(*model_object);
                }
            }

            model_object->invalidate_bounding_box();
        }
    }

    //BBS: notify instance updates to part plater list
    m_selection.notify_instance_update(-1, -1);

    // Fixes sinking/flying instances; objects with Auto-Drop off keep their Z (Orca #11801 / #15465)
    for (const std::pair<int, int>& i : done) {
        ModelObject* m = m_model->objects[i.first];

        AutoDropRule rule;
        const auto   it = min_zs.find({ i.first, i.second });
        rule.min_z_before = it != min_zs.end() ? it->second : 0.;
        //BBS: don't call translate if the z is zero; leave sinking instances as sinking
        if (const double shift_z = auto_drop_shift(*m, size_t(i.second), rule); shift_z != 0.) {
            Vec3d shift(0.0, 0.0, shift_z);
            m_selection.translate(i.first, i.second, shift);
            m->translate_instance(i.second, shift);
            //BBS: notify instance updates to part plater list
            m_selection.notify_instance_update(i.first, i.second);
        }
        wxGetApp().obj_list()->update_info_items(static_cast<size_t>(i.first));

        //BBS: notify instance updates to part plater list
        PartPlateList &plate_list = wxGetApp().plater()->get_partplate_list();
        plate_list.notify_instance_update(i.first, i.second);

        //BBS: nofity object list to update
        wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();
    }
    //BBS: nofity object list to update
    wxGetApp().plater()->sidebar().obj_list()->update_plate_values_for_items();

    post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));

    m_dirty = true;
}

void GLCanvas3D::update_gizmos_on_off_state()
{
    set_as_dirty();
    m_gizmos.update_data();
    m_gizmos.refresh_on_off_state();
}

void GLCanvas3D::handle_sidebar_focus_event(const std::string& opt_key, bool focus_on)
{
    m_sidebar_field = focus_on ? opt_key : "";

    //BBS: this event was sent from gizmo now, no need to clear gizmo
    //if (!m_sidebar_field.empty())
    //    m_gizmos.reset_all_states();

    m_dirty = true;
}

void GLCanvas3D::handle_layers_data_focus_event(const t_layer_height_range range, const EditorType type)
{
    std::string field = "layer_" + std::to_string(type) + "_" + std::to_string(range.first) + "_" + std::to_string(range.second);
    m_gizmos.reset_all_states();
    handle_sidebar_focus_event(field, true);
}

void GLCanvas3D::update_ui_from_settings()
{
    m_dirty = true;

#if __APPLE__
    // Update OpenGL scaling on OSX after the user toggled the "use_retina_opengl" settings in Preferences dialog.
    const float orig_scaling = m_retina_helper->get_scale_factor();

    const bool use_retina = true;
    BOOST_LOG_TRIVIAL(debug) << "GLCanvas3D: Use Retina OpenGL: " << use_retina;
    m_retina_helper->set_use_retina(use_retina);
    const float new_scaling = m_retina_helper->get_scale_factor();

    if (new_scaling != orig_scaling) {
        BOOST_LOG_TRIVIAL(debug) << "GLCanvas3D: Scaling factor: " << new_scaling;

        Camera& camera = wxGetApp().plater()->get_camera();
        camera.set_zoom(camera.get_zoom() * new_scaling / orig_scaling);
        _refresh_if_shown_on_screen();
    }
#endif // ENABLE_RETINA_GL
}

// BBS: add partplate logic
GLCanvas3D::WipeTowerInfo GLCanvas3D::get_wipe_tower_info(int plate_idx) const
{
    WipeTowerInfo wti;

    for (const GLVolume* vol : m_volumes.volumes) {
        if (vol->is_wipe_tower && vol->object_idx() - 1000 == plate_idx) {
            DynamicPrintConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
            wti.m_pos = Vec2d(proj_cfg.opt<ConfigOptionFloats>("wipe_tower_x")->get_at(plate_idx),
                              proj_cfg.opt<ConfigOptionFloats>("wipe_tower_y")->get_at(plate_idx));
            // BBS: don't support rotation
            //wti.m_rotation = (M_PI/180.) * proj_cfg->opt_float("wipe_tower_rotation_angle");

            auto& preset = wxGetApp().preset_bundle->prints.get_edited_preset();
            float wt_brim_width = preset.config.opt_float("prime_tower_brim_width");

            const BoundingBoxf3& bb = vol->bounding_box();
            wti.m_bb = BoundingBoxf{to_2d(bb.min), to_2d(bb.max)};
            wti.m_bb.offset(wt_brim_width);

            float brim_width = wxGetApp().preset_bundle->prints.get_edited_preset().config.opt_float("prime_tower_brim_width");
            wti.m_bb.offset((brim_width));

            // BBS: the wipe tower pos might be outside bed
            PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(plate_idx);
            Vec2d plate_size = plate->get_size();
            wti.m_pos.x() = std::clamp(wti.m_pos.x(), 0.0, plate_size(0) - wti.m_bb.size().x());
            wti.m_pos.y() = std::clamp(wti.m_pos.y(), 0.0, plate_size(1) - wti.m_bb.size().y());

            // BBS: add partplate logic
            wti.m_plate_idx = plate_idx;
            break;
        }
    }

    return wti;
}

Linef3 GLCanvas3D::mouse_ray(const Point& mouse_pos)
{
    float z0 = 0.0f;
    float z1 = 1.0f;
    return Linef3(_mouse_to_3d(mouse_pos, &z0), _mouse_to_3d(mouse_pos, &z1));
}

double GLCanvas3D::get_size_proportional_to_max_bed_size(double factor) const
{
    const BoundingBoxf& bbox = m_bed.build_volume().bounding_volume2d();
    return factor * std::max(bbox.size()[0], bbox.size()[1]);
}

//BBS
std::vector<Vec2f> GLCanvas3D::get_empty_cells(const Vec2f start_point, const Vec2f step)
{
    PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    BoundingBoxf3 build_volume = plate->get_build_volume();
    Vec2d vmin(build_volume.min.x(), build_volume.min.y()), vmax(build_volume.max.x(), build_volume.max.y());
    BoundingBoxf bbox(vmin, vmax);
    std::vector<Vec2f> cells;
    std::vector<Vec2f> cells_ret;
    auto min_x = start_point.x() - step(0) * int((start_point.x() - bbox.min.x()) / step(0));
    auto min_y = start_point.y() - step(1) * int((start_point.y() - bbox.min.y()) / step(1));
    cells.reserve(((bbox.max.x() - min_x) / step(0)) * ((bbox.max.y() - min_y) / step(1)));
    cells_ret.reserve(cells.size());
    for (float x = min_x; x < bbox.max.x() - step(0) / 2; x += step(0))
        for (float y = min_y; y < bbox.max.y() - step(1) / 2; y += step(1))
        {
            cells.emplace_back(x, y);
        }
    // Every instance's footprint. Edge (hub PR G): a cell is empty only when no instance covers it -
    // the check used to keep a cell that any one instance left free, so with two objects on the plate
    // the first one's own spot counted as empty and every paste after the first (Clone x2, the phone's
    // Duplicate) landed on top of it.
    std::vector<Polygon> footprints;
    for (size_t i = 0; i < m_model->objects.size(); ++i) {
        ModelObject* model_object = m_model->objects[i];
        ModelInstance* model_instance0 = model_object->instances.front();
        Polygon hull_2d = model_object->convex_hull_2d(Geometry::assemble_transform({ 0.0, 0.0, model_instance0->get_offset().z() }, model_instance0->get_rotation(),
            model_instance0->get_scaling_factor(), model_instance0->get_mirror()));
        if (hull_2d.empty())
            continue;

        const auto& instances = model_object->instances;
        double rotation_z0 = instances.front()->get_rotation().z();
        for (const auto& instance : instances) {
            Geometry::Transformation transformation;
            const Vec3d& offset = instance->get_offset();
            transformation.set_offset({ scale_(offset.x()), scale_(offset.y()), 0.0 });
            transformation.set_rotation(Z, instance->get_rotation().z() - rotation_z0);
            footprints.push_back(hull_2d.transform(transformation.get_matrix()));
        }
    }
    for (const Vec2f& cell : cells) {
        const Point p(scale_(cell.x()), scale_(cell.y()));
        if (std::none_of(footprints.begin(), footprints.end(), [&p](const Polygon& f) { return f.contains(p); }))
            cells_ret.push_back(cell);
    }

    Vec2f start = start_point;
    if (start_point(0) < 0 && start_point(1) < 0) {
        start(0) = bbox.center()(0);
        start(1) = bbox.center()(1);
    }
    std::sort(cells_ret.begin(), cells_ret.end(), [start](const Vec2f& cell1, const Vec2f& cell2) {return (cell1 - start).norm() < (cell2 - start).norm(); });
    return cells_ret;
}

Vec2f GLCanvas3D::get_nearest_empty_cell(const Vec2f start_point, const Vec2f step)
{
    std::vector<Vec2f> empty_cells = get_empty_cells(start_point, step);
    if (!empty_cells.empty())
        return empty_cells.front();
    else {
        double offset = get_size_proportional_to_max_bed_size(0.05);
        return { start_point(0) + offset, start_point(1) + offset };
    }
}

void GLCanvas3D::set_cursor(ECursorType type)
{
    if ((m_canvas != nullptr) && (m_cursor_type != type))
    {
        switch (type)
        {
        case Standard: { m_canvas->SetCursor(*wxSTANDARD_CURSOR); break; }
        case Cross: { m_canvas->SetCursor(*wxCROSS_CURSOR); break; }
        }

        m_cursor_type = type;
    }
}

void GLCanvas3D::msw_rescale()
{
}

bool GLCanvas3D::has_toolpaths_to_export() const
{
    return m_gcode_viewer.can_export_toolpaths();
}

void GLCanvas3D::export_toolpaths_to_obj(const char* filename) const
{
    m_gcode_viewer.export_toolpaths_to_obj(filename);
}

// Edge: agent test mode, what the canvas commands send (Mcp/Tools/CanvasTools.cpp). The event goes to the canvas window
// as one from wx does, so on_mouse() and everything it calls take it as they take a hand's.
bool GLCanvas3D::agent_send_mouse(wxEventType type, const AgentPointer::State& state)
{
    if (!AgentTestMode::enabled() || m_canvas == nullptr || !AgentPointer::set(state))
        return false;
    const bool   double_click = type == wxEVT_LEFT_DCLICK || type == wxEVT_MIDDLE_DCLICK || type == wxEVT_RIGHT_DCLICK;
    wxMouseEvent evt(type);
    evt.SetEventObject(m_canvas);
    evt.SetId(m_canvas->GetId());
    evt.SetX(int(std::lround(state.x)));
    evt.SetY(int(std::lround(state.y)));
    evt.SetLeftDown(state.left);
    evt.SetMiddleDown(state.middle);
    evt.SetRightDown(state.right);
    evt.SetShiftDown(state.shift);
    evt.SetControlDown(state.ctrl);
    evt.SetAltDown(state.alt);
    evt.m_clickCount = double_click ? 2 : evt.IsButton() ? 1 : 0;

    const bool outer = !m_agent_sending;
    m_agent_sending  = true;
    ScopeGuard sending_guard([this, outer]() { if (outer) m_agent_sending = false; });
    m_canvas->HandleWindowEvent(evt);
    return true;
}

bool GLCanvas3D::agent_send_wheel(int notch, const AgentPointer::State& state)
{
    if (!AgentTestMode::enabled() || m_canvas == nullptr || notch == 0 || !AgentPointer::set(state))
        return false;
    wxMouseEvent evt(wxEVT_MOUSEWHEEL);
    evt.SetEventObject(m_canvas);
    evt.SetId(m_canvas->GetId());
    evt.SetX(int(std::lround(state.x)));
    evt.SetY(int(std::lround(state.y)));
    evt.SetShiftDown(state.shift);
    evt.SetControlDown(state.ctrl);
    evt.SetAltDown(state.alt);
    evt.m_wheelAxis      = wxMOUSE_WHEEL_VERTICAL;
    evt.m_wheelDelta     = 120;
    evt.m_wheelRotation  = notch > 0 ? 120 : -120;
    evt.m_linesPerAction = 3;
    m_canvas->HandleWindowEvent(evt);
    return true;
}

static wxKeyEvent agent_key_event(wxEventType type, wxGLCanvas& canvas, int key, const AgentPointer::State& state)
{
    wxKeyEvent evt(type);
    evt.SetEventObject(&canvas);
    evt.SetId(canvas.GetId());
    evt.m_keyCode = key;
    evt.SetShiftDown(state.shift);
    evt.SetControlDown(state.ctrl);
    evt.SetAltDown(state.alt);
    return evt;
}

bool GLCanvas3D::agent_send_key(int key, bool down, const AgentPointer::State& state, bool* taken)
{
    if (!AgentTestMode::enabled() || m_canvas == nullptr || !AgentPointer::set(state))
        return false;
    wxKeyEvent evt  = agent_key_event(down ? wxEVT_KEY_DOWN : wxEVT_KEY_UP, *m_canvas, key, state);
    const bool kept = m_canvas->HandleWindowEvent(evt);
    if (taken != nullptr)
        *taken = kept;
    return true;
}

bool GLCanvas3D::agent_send_char(int key, int unicode, const AgentPointer::State& state)
{
    if (!AgentTestMode::enabled() || m_canvas == nullptr || !AgentPointer::set(state))
        return false;
    wxKeyEvent evt = agent_key_event(wxEVT_CHAR, *m_canvas, key, state);
    evt.m_uniChar  = wxChar(unicode);
    m_canvas->HandleWindowEvent(evt);
    return true;
}

bool GLCanvas3D::agent_leave_focus()
{
    if (!AgentTestMode::enabled() || m_canvas == nullptr)
        return false;
    wxFocusEvent evt(wxEVT_KILL_FOCUS, m_canvas->GetId());
    evt.SetEventObject(m_canvas);
    m_canvas->HandleWindowEvent(evt);
    return true;
}

GLCanvas3D::AgentProbe GLCanvas3D::agent_probe(const Vec2d& pos) const
{
    AgentProbe out;

    const auto toolbar_item = [this, &pos, &out](const char* bar, const GLToolbar& toolbar) {
        const int id = toolbar.item_at(pos, *this);
        if (id == -1 || !out.toolbar.empty())
            return;
        out.toolbar = bar;
        out.button  = toolbar.item_name(id);
    };
    toolbar_item("main", m_main_toolbar);
    toolbar_item("assemble", m_assemble_view_toolbar);
    toolbar_item("collapse", wxGetApp().plater()->get_collapse_toolbar());
    if (const GLGizmosManager::EType icon = m_gizmos.gizmo_at(pos); icon != GLGizmosManager::Undefined) {
        out.toolbar = "gizmos";
        out.gizmo   = int(icon);
    } else if (out.toolbar.empty() && _is_mouse_over_top_toolbar(pos))
        out.toolbar = "main";
    if (!out.toolbar.empty())
        return out;

    const Camera& camera        = wxGetApp().plater()->get_camera();
    GLGizmoBase*  current_gizmo = m_gizmos.get_current();
    // The part a painting tool works on: the tool finds the surface by its own ray over the selected instance's parts
    // (GLGizmoPainterBase::update_raycast_cache()), and the scene's picking leaves them out.
    if (m_gizmos.is_paint_gizmo()) {
        const ClippingPlane          clip = m_gizmos.get_clipping_plane().inverted_normal();
        double                       best = DBL_MAX;
        const Selection::IndicesList selected = m_selection.get_volume_idxs();
        const int                    object   = m_selection.get_object_idx();
        const int                    instance = m_selection.get_instance_idx();
        for (int i = 0; i < int(m_volumes.volumes.size()); ++i) {
            const GLVolume& v = *m_volumes.volumes[i];
            if (selected.empty() || v.object_idx() != object || v.instance_idx() != instance || v.is_modifier || v.volume_idx() < 0 || !v.mesh_raycaster)
                continue;
            const Transform3d world = v.world_matrix();
            Vec3f             hit, normal;
            size_t            facet = 0;
            if (!v.mesh_raycaster->unproject_on_mesh(pos, world, camera, hit, normal, &clip, &facet, m_canvas_type != ECanvasType::CanvasAssembleView))
                continue;
            const Vec3d  position = world * hit.cast<double>();
            const double depth    = (position - camera.get_position()).squaredNorm();
            if (depth >= best)
                continue;
            best         = depth;
            out.type     = SceneRaycaster::EType::Volume;
            out.id       = i;
            out.position = position;
            out.normal   = (world.linear().inverse().transpose() * normal.cast<double>()).normalized();
        }
        if (out.id >= 0)
            return out;
    }

    // As _picking_pass() asks.
    const ClippingPlane clip = ((!current_gizmo || current_gizmo->apply_clipping_plane()) ? m_gizmos.get_clipping_plane() :
                                                                                            ClippingPlane::ClipsNothing()).inverted_normal();
    const SceneRaycaster::HitResult hit = m_scene_raycaster.hit(pos, camera, &clip);
    if (hit.is_valid()) {
        out.type     = hit.type;
        out.id       = hit.raycaster_id;
        out.position = hit.position.cast<double>();
        out.normal   = hit.normal.cast<double>();
    }
    return out;
}

void GLCanvas3D::mouse_up_cleanup()
{
    m_moving = false;
    m_camera_movement = false;
    m_mouse.drag.move_volume_idx = -1;
    m_mouse.set_start_position_3D_as_invalid();
    m_mouse.set_start_position_2D_as_invalid();
    m_mouse.dragging = false;
    m_mouse.ignore_left_up = false;
    m_mouse.ignore_right_up = false;
    m_mouse.down_on_toolbar = false;
    m_dirty = true;

    if (m_canvas->HasCapture())
        m_canvas->ReleaseMouse();
}

bool GLCanvas3D::can_sequential_clearance_show_in_gizmo() {
    switch (m_gizmos.get_current_type()) {
    case GLGizmosManager::EType::Move:
    case GLGizmosManager::EType::Scale:
    case GLGizmosManager::EType::Rotate: {
        return true;
    }
    }
    return false;
}

// Live preview of the compacted prime tower clearance, the by-layer counterpart of
// update_sequential_clearance(). Called while the user drags a volume / gizmo; idle visibility
// matches sequential print (hidden when valid, filled when Print::validate reports a collision).
// Print::compacted_wipe_tower_clearance_valid() answers the same question authoritatively, but it
// reads the tower position from the config, which only catches up once do_move() writes it back on
// mouse release. Recomputing from the volumes here is what makes the keep-out zone follow the tower
// while it is still under the cursor.
void GLCanvas3D::update_compacted_wipe_tower_clearance()
{
    if (current_printer_technology() != ptFFF)
        return;
    const Print *print = fff_print();
    if (print == nullptr)
        return;
    const PrintConfig &config = print->config();
    if (config.print_sequence != PrintSequence::ByLayer || ! wipe_tower_sparse_layers_skipped(config) || ! print->has_wipe_tower())
        return;

    PartPlateList &plate_list = wxGetApp().plater()->get_partplate_list();
    PartPlate     *plate      = plate_list.get_curr_plate();
    if (plate == nullptr)
        return;
    const int plate_id = plate_list.get_curr_plate_index();

    // Once the tower has been generated the scene shows its real mesh with the brim merged in,
    // otherwise it is a bare estimated cube with no brim at all. Only the latter needs the brim added
    // here, and the width comes from WipeTowerData, the same source the preview box is sized from, so
    // the zone cannot be padded against a brim the preview was not built with.
    const bool   preview_carries_brim = print->is_step_done(psWipeTower) && print->wipe_tower_data().wipe_tower_mesh_data.has_value();
    const double brim                 = preview_carries_brim ? 0. : double(print->wipe_tower_data(print->extruders().size()).brim_width);
    const double padding              = compacted_tower_footprint_padding(config, brim);

    // Tower footprint straight from the volume the user sees, so that dragging either the tower or an
    // object updates the zone on the very next frame.
    Polygon tower_footprint;
    for (const GLVolume *v : m_volumes.volumes) {
        if (! v->is_wipe_tower || v->object_idx() - 1000 != plate_id)
            continue;
        const BoundingBoxf3 bbox = v->transformed_convex_hull_bounding_box();
        tower_footprint = Polygon({ Point(scale_(bbox.min.x() - padding), scale_(bbox.min.y() - padding)),
                                    Point(scale_(bbox.max.x() + padding), scale_(bbox.min.y() - padding)),
                                    Point(scale_(bbox.max.x() + padding), scale_(bbox.max.y() + padding)),
                                    Point(scale_(bbox.min.x() - padding), scale_(bbox.max.y() + padding)) });
        break;
    }

    const CompactedTowerZone zone = compacted_wipe_tower_zone(config, tower_footprint);
    if (zone.empty()) {
        reset_sequential_print_clearance();
        return;
    }

    // While dragging, outline every on-plate instance next to the tower ring, the way sequential print
    // outlines every object. Both carry half of the clearance, so the two outlines meeting is precisely
    // the moment that object goes over its limit - which is what makes the pair worth drawing at all.
    // The tier is per object, so a short object gets the narrow nozzle outline rather than the wide
    // body one it is not subject to; without that, a 3 mm object parked beside the tower would be drawn
    // deep inside the keep-out ring while passing the check. Only the instances that already exceed
    // allowed_rise also get a height limit plane.
    Polygons                               outlines;
    std::vector<std::pair<Polygon, float>> height_polygons;
    bool                                   body_tier_used = false;
    const BoundingBox                      plate_bb       = plate->get_bounding_box_crd();
    for (const ModelObject *model_object : m_model->objects) {
        for (size_t i = 0; i < model_object->instances.size(); ++i) {
            Geometry::Transformation trafo(model_object->instances[i]->get_transformation());
            const Vec3d              offset = trafo.get_offset();
            trafo.set_offset(Vec3d(offset.x(), offset.y(), 0.0));
            const Polygon inst_hull = model_object->convex_hull_2d(trafo.get_matrix());
            if (inst_hull.points.empty() || ! plate_bb.overlap(inst_hull.bounding_box()))
                continue;

            // Same tiers and the same rise measured from the plate as
            // Print::compacted_wipe_tower_clearance_valid(), so that the preview and the validation
            // that follows it never contradict each other.
            const double                  object_top = model_object->get_instance_max_z(i);
            const CompactedTowerClearance clearance  = compacted_wipe_tower_clearance(config, zone, inst_hull, object_top);
            body_tier_used                           = body_tier_used || compacted_tower_body_tier(clearance);

            const Polygon outline = compacted_wipe_tower_offender_outline(inst_hull, clearance.body_clearance);
            outlines.emplace_back(outline);
            if (object_top <= clearance.allowed_rise + EPSILON)
                continue;
            height_polygons.emplace_back(outline, float(clearance.allowed_rise));
        }
    }

    Polygons polygons = compacted_wipe_tower_rings(zone, body_tier_used);
    append(polygons, outlines);

    set_sequential_print_clearance_visible(true);
    set_sequential_print_clearance_render_fill(false);
    set_sequential_print_clearance_polygons(polygons, height_polygons);
}

void GLCanvas3D::update_sequential_clearance()
{
    if (current_printer_technology() != ptFFF || (fff_print()->config().print_sequence == PrintSequence::ByLayer))
        return;

    if (m_gizmos.is_dragging())
        return;

    // collects instance transformations from volumes
    // first define temporary cache
    unsigned int instances_count = 0;
    std::vector<std::vector<std::optional<Geometry::Transformation>>> instance_transforms;
    for (size_t obj = 0; obj < m_model->objects.size(); ++obj) {
        instance_transforms.emplace_back(std::vector<std::optional<Geometry::Transformation>>());
        const ModelObject* model_object = m_model->objects[obj];
        for (size_t i = 0; i < model_object->instances.size(); ++i) {
            instance_transforms[obj].emplace_back(std::optional<Geometry::Transformation>());
            ++instances_count;
        }
    }

    //if (instances_count == 1)
    //    return;

    // second fill temporary cache with data from volumes
    for (const GLVolume* v : m_volumes.volumes) {
        if (v->is_modifier || v->is_wipe_tower)
            continue;

        auto& transform = instance_transforms[v->object_idx()][v->instance_idx()];
        if (!transform.has_value())
            transform = v->get_instance_transformation();
    }

    // calculates objects 2d hulls (see also: Print::sequential_print_horizontal_clearance_valid())
    // this is done only the first time this method is called while moving the mouse,
    // the results are then cached for following displacements
    if (m_sequential_print_clearance_first_displacement) {
        m_sequential_print_clearance.m_hull_2d_cache.clear();
        auto [object_skirt_offset, _] = fff_print()->object_skirt_offset();
        float shrink_factor;
        if (fff_print()->is_all_objects_are_short())
            shrink_factor = scale_(std::max(0.5f * MAX_OUTER_NOZZLE_DIAMETER, object_skirt_offset) - 0.1);
        else
            shrink_factor = static_cast<float>(scale_(0.5 * sequential_clearance_radius(fff_print()->config()) + object_skirt_offset - 0.1));

        double mitter_limit = scale_(0.1);
        m_sequential_print_clearance.m_hull_2d_cache.reserve(m_model->objects.size());
        for (size_t i = 0; i < m_model->objects.size(); ++i) {
            ModelObject* model_object = m_model->objects[i];
            ModelInstance* model_instance0 = model_object->instances.front();
            Polygon hull_no_offset = model_object->convex_hull_2d(Geometry::assemble_transform({ 0.0, 0.0, model_instance0->get_offset().z() }, model_instance0->get_rotation(),
                model_instance0->get_scaling_factor(), model_instance0->get_mirror()));
            auto tmp = offset(hull_no_offset,
                // Shrink the extruder_clearance_radius a tiny bit, so that if the object arrangement algorithm placed the objects
                // exactly by satisfying the extruder_clearance_radius, this test will not trigger collision.
                shrink_factor,
                jtRound, mitter_limit);
            Polygon hull_2d = !tmp.empty() ? tmp.front() : hull_no_offset;// tmp may be empty due to clipper's bug, see STUDIO-2452

            Pointf3s& cache_hull_2d = m_sequential_print_clearance.m_hull_2d_cache.emplace_back(Pointf3s());
            cache_hull_2d.reserve(hull_2d.points.size());
            for (const Point& p : hull_2d.points) {
                cache_hull_2d.emplace_back(unscale<double>(p.x()), unscale<double>(p.y()), 0.0);
            }
        }
        m_sequential_print_clearance_first_displacement = false;
    }

    // calculates instances 2d hulls (see also: Print::sequential_print_horizontal_clearance_valid())
    //BBS: add the height logic
    PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    Polygons polygons;
    polygons.reserve(instances_count);
    std::vector<SequentialClearanceInstance> convex_and_bounding_boxes;
    convex_and_bounding_boxes.reserve(instances_count);
    std::map<ObjectID, int> print_order;
    for (const PrintObject* print_object : fff_print()->objects())
        for (const PrintInstance& instance : print_object->instances())
            print_order.emplace(instance.model_instance->id(), instance.model_instance->arrange_order);

    for (size_t i = 0; i < instance_transforms.size(); ++i) {
        const size_t first_instance = convex_and_bounding_boxes.size();
        const auto& instances = instance_transforms[i];
        double rotation_z0 = instances.front()->get_rotation().z();
        int index = 0;
        for (const auto& instance : instances) {
            Geometry::Transformation transformation;
            const Vec3d& offset = instance->get_offset();
            transformation.set_offset({ offset.x(), offset.y(), 0.0 });
            transformation.set_rotation(Z, instance->get_rotation().z() - rotation_z0);
            const Transform3d& trafo = transformation.get_matrix();
            const Pointf3s& hull_2d = m_sequential_print_clearance.m_hull_2d_cache[i];
            Points inst_pts;
            inst_pts.reserve(hull_2d.size());
            for (size_t j = 0; j < hull_2d.size(); ++j) {
                const Vec3d p = trafo * hull_2d[j];
                inst_pts.emplace_back(scaled<double>(p.x()), scaled<double>(p.y()));
            }
            Polygon convex_hull(std::move(inst_pts));
            BoundingBox bouding_box = convex_hull.bounding_box();
            BoundingBox plate_bb = plate->get_bounding_box_crd();
            const ObjectID instance_id = m_model->objects[i]->instances[index]->id();
            double instance_height = m_model->objects[i]->get_instance_max_z(index++);
            //skip the object for not current plate
            if (!plate_bb.overlap(bouding_box))
                continue;
            convex_and_bounding_boxes.push_back({instance_height, bouding_box, convex_hull, instance_id});
            polygons.emplace_back(std::move(convex_hull));
        }
        sort_sequential_clearance_instances(convex_and_bounding_boxes.begin() + first_instance, convex_and_bounding_boxes.end(), print_order);
    }

    const auto& config = fff_print()->config();
    const auto height_polygons = sequential_clearance_height_polygons(convex_and_bounding_boxes, config.printable_height,
        config.extruder_clearance_height_to_lid, config.extruder_clearance_height_to_rod);

    // sends instances 2d hulls to be rendered
    set_sequential_print_clearance_visible(true);
    set_sequential_print_clearance_render_fill(false);
    set_sequential_print_clearance_polygons(polygons, height_polygons);
}

bool GLCanvas3D::is_object_sinking(int object_idx) const
{
    for (const GLVolume* v : m_volumes.volumes) {
        if (v->object_idx() == object_idx && (v->is_sinking() || (!v->is_modifier && v->is_below_printbed())))
            return true;
    }
    return false;
}

void GLCanvas3D::apply_retina_scale(Vec2d &screen_coordinate) const
{
#if ENABLE_RETINA_GL
    double scale = static_cast<double>(m_retina_helper->get_scale_factor());
    screen_coordinate *= scale;
#endif // ENABLE_RETINA_GL
}

bool GLCanvas3D::_is_shown_on_screen() const
{
    return (m_canvas != nullptr) ? m_canvas->IsShownOnScreen() : false;
}

// Getter for the const char*[]
static bool string_getter(const bool is_undo, int idx, const char** out_text)
{
    return wxGetApp().plater()->undo_redo_string_getter(is_undo, idx, out_text);
}

// Getter for the const char*[] for the search list
static bool search_string_getter(int idx, const char** label, const char** tooltip)
{
    return wxGetApp().plater()->search_string_getter(idx, label, tooltip);
}

//BBS: GUI refactor: adjust main toolbar position
bool GLCanvas3D::_render_orient_menu(float left, float right, float bottom, float top)
{
    ImGuiWrapper* imgui = wxGetApp().imgui();

    auto canvas_w = float(get_canvas_size().get_width());
    auto canvas_h = float(get_canvas_size().get_height());
    //BBS: GUI refactor: move main toolbar to the right
    //original use center as {0.0}, and top is (canvas_h/2), bottom is (-canvas_h/2), also plus inv_camera
    //now change to left_up as {0,0}, and top is 0, bottom is canvas_h
#if BBS_TOOLBAR_ON_TOP
    const float x = (1 + left) * canvas_w / 2;
    ImGuiWrapper::push_toolbar_style(get_scale());
    imgui->set_next_window_pos(x, m_toolbars_top + m_main_toolbar.get_height(), ImGuiCond_Always, 0.5f, 0.0f);
#else
    const float x = canvas_w - m_main_toolbar.get_width();
    const float y = 0.5f * canvas_h - top * float(wxGetApp().plater()->get_camera().get_zoom());
    imgui->set_next_window_pos(x, y, ImGuiCond_Always, 1.0f, 0.0f);
#endif

    imgui->begin(_L("Auto Orientation options"), ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse);

    OrientSettings settings = get_orient_settings();
    OrientSettings& settings_out = get_orient_settings();

    auto& appcfg = wxGetApp().app_config;
    PrinterTechnology ptech = current_printer_technology();

    bool settings_changed = false;
    float angle_min = 45.f;
    std::string angle_key = "overhang_angle", rot_key = "enable_rotation";
    std::string key_min_area = "min_area";
    std::string postfix = "_fff";

    if (ptech == ptSLA) {
        angle_min = 45.f;
        postfix = "_sla";
    }


    angle_key += postfix;
    rot_key += postfix;

    //if (imgui->slider_float(_L("Overhang Angle"), &settings.overhang_angle, angle_min, 90.0f, "%5.2f") || angle_min > settings.overhang_angle) {
    //    settings.overhang_angle = std::max(angle_min, settings.overhang_angle);
    //    settings_out.overhang_angle = settings.overhang_angle;
    //    appcfg->set("orient", angle_key, std::to_string(settings_out.overhang_angle));
    //    settings_changed = true;
    //}

    if (imgui->checkbox(_L("Enable rotation"), settings.enable_rotation)) {
        settings_out.enable_rotation = settings.enable_rotation;
        appcfg->set("orient", rot_key, settings_out.enable_rotation ? "1" : "0");
        settings_changed = true;
    }

    if (imgui->checkbox(_L("Optimize support interface area"), settings.min_area)) {
        settings_out.min_area = settings.min_area;
        appcfg->set("orient", key_min_area, settings_out.min_area ? "1" : "0");
        settings_changed = true;
    }

    ImGui::Separator();

    if (imgui->button(_L("Orient"))) {
        wxGetApp().plater()->set_prepare_state(Job::PREPARE_STATE_DEFAULT);
        wxGetApp().plater()->orient();
    }

    ImGui::SameLine();

    if (imgui->button(_L("Reset"))) {
        settings_out = OrientSettings{};
        settings_out.overhang_angle = 60.f;
        appcfg->set("orient", angle_key, std::to_string(settings_out.overhang_angle));
        appcfg->set("orient", rot_key, settings_out.enable_rotation ? "1" : "0");
        appcfg->set("orient", key_min_area, settings_out.min_area? "1" : "0");
        settings_changed = true;
    }

    imgui->end();
    ImGuiWrapper::pop_toolbar_style();
    return settings_changed;
}

//BBS: GUI refactor: adjust main toolbar position
void GLCanvas3D::_render_arrange_menu(float left, float right, float bottom, float top)
{
    ImGuiWrapper *imgui = wxGetApp().imgui();

    auto canvas_w = float(get_canvas_size().get_width());
    auto canvas_h = float(get_canvas_size().get_height());
    //BBS: GUI refactor: move main toolbar to the right
    //original use center as {0.0}, and top is (canvas_h/2), bottom is (-canvas_h/2), also plus inv_camera
    //now change to left_up as {0,0}, and top is 0, bottom is canvas_h
#if BBS_TOOLBAR_ON_TOP
    float left_pos = m_main_toolbar.get_item("arrange")->render_left_pos;
    const float x = (1 + left_pos) * canvas_w / 2;
    imgui->set_next_window_pos(x, m_toolbars_top + m_main_toolbar.get_height(), ImGuiCond_Always, 0.0f, 0.0f);

#else
    const float x = canvas_w - m_main_toolbar.get_width();
    const float y = 0.5f * canvas_h - top * float(wxGetApp().plater()->get_camera().get_zoom());
    imgui->set_next_window_pos(x, y, ImGuiCond_Always, 1.0f, 0.0f);
#endif

    //BBS
    ImGuiWrapper::push_toolbar_style(get_scale());

    imgui->begin(_L("Arrange options"), ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar);

    // Orca #15425: edit the live settings directly. The old code edited a copy and compared its
    // address with m_arrange_settings_fff_seq_print, which never matched, so sequential-print
    // settings were written under the layered keys.
    ArrangeSettings &settings_out = get_arrange_settings();
    const float slider_icon_width = imgui->get_slider_icon_size().x;
    const float cursor_slider_left = imgui->calc_text_size(_L("Spacing")).x + imgui->scaled(1.5f);
    const float minimal_slider_width = imgui->scaled(4.f);
    float window_width  = minimal_slider_width + 2 * slider_icon_width;
    auto &appcfg = wxGetApp().app_config;
    PrinterTechnology ptech = current_printer_technology();

    std::string dist_key = "min_object_distance", rot_key = "enable_rotation";
    std::string multi_material_key = "allow_multi_materials_on_same_plate";
    std::string avoid_extrusion_key = "avoid_extrusion_cali_region";
    std::string postfix;
    //BBS:
    bool seq_print = false;

    if (ptech == ptSLA) {
        postfix      = "_sla";
    } else if (ptech == ptFFF) {
        seq_print    = wxGetApp().global_print_sequence() == PrintSequence::ByObject;
        postfix      = seq_print ? "_fff_seq_print" : "_fff";
    }

    dist_key += postfix;
    rot_key  += postfix;

    ImGui::AlignTextToFramePadding();
    imgui->text(_L("Spacing"));
    ImGui::SameLine(1.2 * cursor_slider_left);
    ImGui::PushItemWidth(window_width - slider_icon_width);
    bool b_Spacing = imgui->bbl_slider_float_style("##Spacing", &settings_out.distance, 0.f, 100.0f, "%5.2f", 1.0f, /*clamp=*/false);
    ImGui::SameLine(window_width - slider_icon_width + 1.3 * cursor_slider_left);
    ImGui::PushItemWidth(1.5 * slider_icon_width);
    bool b_spacing_input = ImGui::BBLDragFloat("##spacing_input", &settings_out.distance, 0.05f, 0.0f, 0.0f, "%.2f");
    if (b_Spacing || b_spacing_input) {
        settings_out.distance = std::max(0.f, settings_out.distance);
        appcfg->set("arrange", dist_key.c_str(), float_to_string_decimal_point(settings_out.distance));
    }
    imgui->text(_L("0 means auto spacing."));

    ImGui::Separator();
    if (imgui->bbl_checkbox(_L("Auto rotate for arrangement"), settings_out.enable_rotation))
        appcfg->set("arrange", rot_key.c_str(), settings_out.enable_rotation);

    if (imgui->bbl_checkbox(_L("Allow multiple materials on same plate"), settings_out.allow_multi_materials_on_same_plate))
        appcfg->set("arrange", multi_material_key.c_str(), settings_out.allow_multi_materials_on_same_plate);

    // only show this option if the printer has micro Lidar and can do first layer scan
    DynamicPrintConfig &current_config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    const bool has_lidar = wxGetApp().preset_bundle->is_bbl_vendor();
    auto                op             = current_config.option("scan_first_layer");
    if (has_lidar && op && op->getBool()) {
        if (imgui->bbl_checkbox(_L("Avoid extrusion calibration region"), settings_out.avoid_extrusion_cali_region))
            appcfg->set("arrange", avoid_extrusion_key.c_str(), settings_out.avoid_extrusion_cali_region);
    } else {
        settings_out.avoid_extrusion_cali_region = false;
    }

    // EdgeSlicer: only on printers with strips of the bed one nozzle alone reaches (H2D, H2C, X2D).
    // Not cleared elsewhere: the stored choice comes back with such a printer, and arrange reads
    // it only when the printer has the strips.
    if (ptech == ptFFF) {
        const ExtruderAreas &reach_areas = wxGetApp().plater()->get_partplate_list().get_extruder_areas();
        if (reach_areas.multi() && reach_areas.has_exclusive_regions()) {
            if (imgui->bbl_checkbox(_L("Avoid nozzle reach zones"), settings_out.avoid_nozzle_reach_zones)) {
                appcfg->set("arrange", "avoid_nozzle_reach_zones", settings_out.avoid_nozzle_reach_zones);
                // One stored value for both FFF modes, like the calibration-region option.
                m_arrange_settings_fff.avoid_nozzle_reach_zones          = settings_out.avoid_nozzle_reach_zones;
                m_arrange_settings_fff_seq_print.avoid_nozzle_reach_zones = settings_out.avoid_nozzle_reach_zones;
            }
            if (ImGui::IsItemHovered())
                imgui->tooltip(_L("Keep arranged objects out of the hatched strips that only one nozzle can reach, "
                                  "so every object can be printed with either nozzle."),
                               imgui->scaled(20.f));
        }
    }

    // Align to Y axis. Only enable this option when auto rotation not enabled
    {
        const bool auto_rotate = settings_out.enable_rotation;
        bool       align       = align_to_y_axis(seq_print, auto_rotate) != arrangement::AlignToY::Off;
        if (auto_rotate)
            imgui->disabled_begin(true);

        // Remembered for this kind of printer (bed-slinger or not) and this print sequence.
        if (imgui->bbl_checkbox(_L("Align to Y axis"), align) && !auto_rotate)
            appcfg->set("arrange", align_to_y_axis_key(seq_print), align);
        if (ImGui::IsItemHovered())
            imgui->tooltip(_L("Turn long objects so their long side runs along the Y axis, if they fit that way. "
                              "Until you set this yourself, it is on only for bed-slingers printing by layer, "
                              "and then turns an object only where that packs better."),
                           imgui->scaled(20.f));

        if (auto_rotate)
            imgui->disabled_end();
    }

    ImGui::Separator();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(15.0f, 10.0f));
    if (imgui->button(_L("Arrange"))) {
        wxGetApp().plater()->set_prepare_state(Job::PREPARE_STATE_DEFAULT);
        wxGetApp().plater()->arrange();
    }

    ImGui::SameLine();

    if (imgui->button(_L("Reset"))) {
        settings_out = ArrangeSettings{};
        //BBS: add specific arrange settings
        if (seq_print) settings_out.is_seq_print = true;

        appcfg->erase("arrange", align_to_y_axis_key(seq_print));
        appcfg->erase("arrange", dist_key);
        appcfg->erase("arrange", rot_key);
        appcfg->erase("arrange", multi_material_key);
        appcfg->erase("arrange", avoid_extrusion_key);
        appcfg->erase("arrange", "avoid_nozzle_reach_zones");
        m_arrange_settings_fff.avoid_nozzle_reach_zones          = false;
        m_arrange_settings_fff_seq_print.avoid_nozzle_reach_zones = false;
    }
    ImGui::PopStyleVar(1);
    imgui->end();

    //BBS
    ImGuiWrapper::pop_toolbar_style();
}

static const float cameraProjection[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};

// A translated name can be longer than ImGuizmo's fixed label buffer. Cut it there, but not inside a UTF-8 character.
template<size_t N> static void copy_face_label(char (&label)[N], const std::string& text)
{
    size_t len = std::min(text.size(), N - 1);
    while (len > 0 && len < text.size() && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80)
        --len;
    memcpy(label, text.data(), len);
    label[len] = '\0';
}

GLCanvas3D::CubePlace GLCanvas3D::_cube_place(float size, float button_size, float gap) const
{
    const float   sc      = get_scale();
    const ImVec2  display = ImGui::GetIO().DisplaySize;
    const wxSize  view(int(display.x / sc), int(display.y / sc));
    const Plater *plater  = wxGetApp().plater();
    const int     below   = plater != nullptr ? view.y - plater->get_view_panels_bottom(view, view.y / 2, int(size / sc)) : 0;
    const float   bottom  = display.y - std::max(m_panels_below, float(below) * sc);
    const float   left    = get_covered_left(bottom - size, bottom);
    const float   right   = get_covered_right(bottom - size, bottom);
    if (right > 0.f && left + size + gap + 3.f * (button_size + gap) > display.x - right)
        return {left, bottom, left + gap, bottom - size - button_size};
    return {left, bottom, left + size + gap, bottom - button_size - 20.0f / 128.0f * size};
}

void GLCanvas3D::_render_3d_navigator()
{
    if (!wxGetApp().show_3d_navigator()) {
        m_navigator_dragging = false;
        return;
    }

    // Fix stealing capture event from other drag events
    const bool other_drag_active = !m_navigator_dragging && (m_moving || m_rectangle_selection.is_dragging() || m_gizmos.is_dragging() || m_layers_editing.state == LayersEditing::Editing);

    ImGuiIO& io = ImGui::GetIO();
    const bool saved_mouse_down0 = io.MouseDown[0];
    if (other_drag_active)
        io.MouseDown[0] = false;

    ImGuizmo::BeginFrame();

    auto& style                                = ImGuizmo::GetStyle();
    style.Colors[ImGuizmo::COLOR::DIRECTION_X] = ImGuiWrapper::to_ImVec4(ui_colors().axes[Y]);
    style.Colors[ImGuizmo::COLOR::DIRECTION_Y] = ImGuiWrapper::to_ImVec4(ui_colors().axes[Z]);
    style.Colors[ImGuizmo::COLOR::DIRECTION_Z] = ImGuiWrapper::to_ImVec4(ui_colors().axes[X]);
    style.Colors[ImGuizmo::COLOR::TEXT] = m_is_dark ? ImVec4(224 / 255.f, 224 / 255.f, 224 / 255.f, 1.f) : ImVec4(.2f, .2f, .2f, 1.0f);
    style.Colors[ImGuizmo::COLOR::FACE]        = m_is_dark ? ImVec4(0.23f, 0.23f, 0.23f, 1.f) : ImVec4(0.77f, 0.77f, 0.77f, 1);
    strcpy(style.AxisLabels[ImGuizmo::Axis::Axis_X], "Y"); // ORCA use uppercase to match text on tranform widgets
    strcpy(style.AxisLabels[ImGuizmo::Axis::Axis_Y], "Z"); // ORCA use uppercase to match text on tranform widgets
    strcpy(style.AxisLabels[ImGuizmo::Axis::Axis_Z], "X"); // ORCA use uppercase to match text on tranform widgets
    copy_face_label(style.FaceLabels[ImGuizmo::FACES::FACE_FRONT], _utf8("Front"));
    copy_face_label(style.FaceLabels[ImGuizmo::FACES::FACE_BACK], _utf8("Back"));
    copy_face_label(style.FaceLabels[ImGuizmo::FACES::FACE_TOP], _utf8("Top"));
    copy_face_label(style.FaceLabels[ImGuizmo::FACES::FACE_BOTTOM], _utf8("Bottom"));
    copy_face_label(style.FaceLabels[ImGuizmo::FACES::FACE_LEFT], _utf8("Left"));
    copy_face_label(style.FaceLabels[ImGuizmo::FACES::FACE_RIGHT], _utf8("Right"));

    float sc = get_scale();
#ifdef WIN32
    const int dpi = get_dpi_for_window(wxGetApp().GetTopWindow());
    sc *= (float) dpi / (float) DPI_DEFAULT;
#endif // WIN32

    const float     fitButtonSize      = ImGui::GetFontSize() * 2.5f;
    const CubePlace place              = _cube_place(128 * sc, fitButtonSize, 8.0f * sc);
    const float     viewManipulateTop  = place.bottom;
    const float     viewManipulateLeft = place.left;
    const float camDistance        = 8.f;

    Camera&     camera           = wxGetApp().plater()->get_camera();
    Transform3d m                = Transform3d::Identity();
    m.matrix().block(0, 0, 3, 3) = camera.get_view_rotation().toRotationMatrix();
    // Rotate along X and Z axis for 90 degrees to have Y-up
    const auto coord_mapping_transform = Geometry::rotation_transform(Vec3d(0.5 * PI, 0, 0.5 * PI));
    m = m * coord_mapping_transform;
    float cameraView[16];
    for (unsigned int c = 0; c < 4; ++c) {
        for (unsigned int r = 0; r < 4; ++r) {
            cameraView[c * 4 + r] = m(r, c);
        }
    }

    const float size  = 128 * sc;
    const auto result = ImGuizmo::ViewManipulate(cameraView, cameraProjection, ImGuizmo::OPERATION::ROTATE, ImGuizmo::MODE::WORLD, nullptr,
                                                 camDistance, ImVec2(viewManipulateLeft, viewManipulateTop - size), ImVec2(size, size),
                                                 0x00101010);

    // Restore the real mouse-down state
    if (other_drag_active)
        io.MouseDown[0] = saved_mouse_down0;

    if (result.changed) {
        for (unsigned int c = 0; c < 4; ++c) {
            for (unsigned int r = 0; r < 4; ++r) {
                m(r, c) = cameraView[c * 4 + r];
            }
        }
        // Rotate back
        m = m * (coord_mapping_transform.inverse());
        camera.set_rotation(m);

        if (result.dragging) {
            // Switch back to perspective view when normal dragging
            camera.auto_type(Camera::EType::Perspective);
        } else if (result.clicked_box >= 0) {
            switch (result.clicked_box) {
            case 4: // back
            case 10: // top
            case 12: // right
            case 14: // left
            case 16: // bottom
            case 22: // front
                // Automatically switch to orthographic view when click the center face of the navigator
                camera.auto_type(Camera::EType::Ortho); break;
            default:
                // Otherwise switch back to perspective view
                camera.auto_type(Camera::EType::Perspective); break;
            }
        }

        request_extra_frame();
    }

    m_navigator_dragging = result.dragging;

    RenderFitCameraButton(place.buttons_x, place.buttons_y, fitButtonSize);
}

// Edge: quick view options --------------------------------------------------------------------------
// The round eye button next to the view cube's "Fit in all view" button, and its flyout of toggles.
// Each item reads and flips the very state the View menu and Preferences use (no copy kept here), so
// the menu checkmarks, the flyout, the saved config and any shortcut always agree.

std::vector<GLCanvas3D::ViewOption> GLCanvas3D::_view_options() const
{
    Plater* plater = wxGetApp().plater();
    std::vector<ViewOption> options;
    // To add one (e.g. Smooth normals, Shadows), append it here: untranslated name, label, tooltip, shortcut (empty for
    // none), and the getters / toggle of the setting the View menu or Preferences already own.
    options.push_back({ "X-Ray", _L("X-Ray"),
                        _L("Show every object as a translucent, edge-weighted surface to see inside and behind parts. Prepare only."),
                        std::string(),
                        [plater]() { return plater->is_show_xray(); },
                        [this]() { return m_canvas_type != ECanvasType::CanvasPreview; },
                        [plater]() { plater->toggle_show_xray(); } });
    options.push_back({ "Realistic View", _L("Realistic View"),
                        _L("Render objects with Phong shading, and optionally ambient occlusion and cast shadows (Preferences > Graphics)."),
                        std::string(),
                        []() { return wxGetApp().app_config->get_bool(SETTING_OPENGL_REALISTIC_MODE); },
                        []() { return true; },
                        []() {
                            AppConfig* cfg = wxGetApp().app_config;
                            cfg->set_bool(SETTING_OPENGL_REALISTIC_MODE, !cfg->get_bool(SETTING_OPENGL_REALISTIC_MODE));
                        } });
    options.push_back({ "Center of Mass", _L("Center of Mass"),
                        _L("Show the center of mass of each plate, object, separate part and support in Prepare and Preview. Click a marker for its weight, volume and moment of inertia."),
                        std::string(),
                        []() { return wxGetApp().show_center_of_mass(); },
                        []() { return true; },
                        []() { wxGetApp().toggle_show_center_of_mass(); } });
    options.push_back({ "Surface Collision", _L("Surface Collision"),
                        _L("Show where the surfaces of two parts touch (blue) or cross into each other (red), like the outline drawn where an object meets the bed. Prepare only."),
                        std::string(),
                        []() { return wxGetApp().show_surface_collision(); },
                        [this]() { return m_canvas_type != ECanvasType::CanvasPreview; },
                        []() { wxGetApp().toggle_show_surface_collision(); } });
    return options;
}

float GLCanvas3D::get_covered_left(float from, float to) const
{
    const Plater *plater = wxGetApp().plater();
    const float   sc     = get_scale();
    return plater != nullptr ? float(plater->get_view_covered(false, int(from / sc + 0.01f), int(to / sc))) * sc : 0.f;
}

float GLCanvas3D::get_covered_right(float from, float to) const
{
    const Plater *plater = wxGetApp().plater();
    const float   sc     = get_scale();
    return plater != nullptr ? float(plater->get_view_covered(true, int(from / sc + 0.01f), int(to / sc))) * sc : 0.f;
}

void GLCanvas3D::_place_page_tabs()
{
    m_page_tabs.hide();
    ParamsPanel* params = wxGetApp().params_panel();
    if (params == nullptr || this != wxGetApp().plater()->get_current_canvas3D())
        return;
    TabRailLayout::Content content = params->page_icons();
    if (content.pages.empty() || content.side == TabRailLayout::Side::None)
        return;
    float sc = get_scale();
    // The page's place on the screen in this canvas' pixels, which differ from the screen's as the mouse's do.
    content.top = (content.top - float(m_canvas->GetScreenPosition().y)) * sc;
#ifdef WIN32
    sc *= float(get_dpi_for_window(wxGetApp().GetTopWindow())) / float(DPI_DEFAULT);
#endif // WIN32
    const Size& cnv_size = get_canvas_size();
    TabRailLayout::Room room;
    room.width  = float(cnv_size.get_width());
    room.height = float(cnv_size.get_height());
    // Under the toolbars at the top, and over the view cube in the lower left corner.
    room.top    = m_toolbars_top + std::max(get_collapse_toolbar_height(), m_canvas_type == ECanvasType::CanvasPreview ? 0.f : get_top_toolbar_height()) + 8.f * sc;
    room.bottom = get_panels_bottom() - (content.side == TabRailLayout::Side::Left && wxGetApp().show_3d_navigator() ? 128.f : 8.f) * sc;
    m_page_tabs.place(std::move(content), room, sc);
}

void GLCanvas3D::_render_page_tabs()
{
    const wxColour& changed = wxGetApp().get_label_clr_modified();
    if (const int page = m_page_tabs.render(*wxGetApp().imgui(), m_is_dark, ImVec4(changed.Red() / 255.f, changed.Green() / 255.f, changed.Blue() / 255.f, 1.f)); page >= 0)
        if (ParamsPanel* params = wxGetApp().params_panel(); params != nullptr)
            params->select_page(page);
    if (const int page = m_page_tabs.right_clicked(); page >= 0)
        if (ParamsPanel* params = wxGetApp().params_panel(); params != nullptr)
            params->show_page_menu(page, m_canvas);
}

void GLCanvas3D::_render_view_options()
{
    // Prepare and Preview only; not while a painting gizmo, whose settings these are not, owns the view.
    if ((m_canvas_type != ECanvasType::CanvasView3D && m_canvas_type != ECanvasType::CanvasPreview) ||
        (m_canvas_type == ECanvasType::CanvasPreview && !m_render_preview) ||
        dynamic_cast<const GLGizmoPainterBase*>(m_gizmos.get_current()) != nullptr) {
        m_view_options_open = false;
        return;
    }
    if (!m_gizmos.init_icon_textures())
        return;
    const ImTextureID normal_id = m_gizmos.get_icon_texture_id(m_is_dark ? GLGizmosManager::IC_VIEW_OPTIONS_DARK : GLGizmosManager::IC_VIEW_OPTIONS);
    const ImTextureID hover_id  = m_gizmos.get_icon_texture_id(m_is_dark ? GLGizmosManager::IC_VIEW_OPTIONS_DARK_HOVER : GLGizmosManager::IC_VIEW_OPTIONS_HOVER);
    if (normal_id == nullptr || hover_id == nullptr)
        return;

    // Same scale, size and baseline as the view cube and its "Fit in all view" button
    // (_render_3d_navigator()).
    float sc = get_scale();
#ifdef WIN32
    sc *= float(get_dpi_for_window(wxGetApp().GetTopWindow())) / float(DPI_DEFAULT);
#endif // WIN32
    const float  button_size = ImGui::GetFontSize() * 2.5f;
    const float  gap         = 8.0f * sc;
    const float  cube_size   = 128.0f * sc;
    const CubePlace place = _cube_place(cube_size, button_size, gap);
    // Right of the fit button; where the fit button would be when the view cube is hidden (the cube's
    // column is kept free either way: Preview's plate list runs down the left edge when it is hidden).
    const float  cube_right  = place.left + cube_size;
    float left = place.buttons_x + (wxGetApp().show_3d_navigator() ? button_size + gap : 0.0f);
    float top  = place.buttons_y;
    const float bottom_row_top = top;
    // Edge: the streamer mode button sits right of the eye.
    float streamer_left = left + button_size + gap;
    float streamer_top  = top;
    // Preview: if the moves slider along the bottom would reach it, stack it above the fit button.
    if (m_canvas_type == ECanvasType::CanvasPreview && m_gcode_viewer.has_data() && place.buttons_x > cube_right) {
        const IMSlider* moves = m_gcode_viewer.get_moves_slider();
        const float slider_left = moves != nullptr ? moves->horizontal_slider_left(_moves_slider_right()) : get_panels_right();
        if (moves != nullptr && left + button_size + gap > slider_left) {
            left = cube_right + gap;
            if (wxGetApp().show_3d_navigator())
                top -= button_size + gap;
        }
        streamer_left = left + button_size + gap;
        streamer_top  = top;
        // No room right of the eye either (only when the eye still sits on the bottom row): above the eye.
        if (moves != nullptr && top == bottom_row_top &&
            streamer_left + button_size + gap > slider_left) {
            streamer_left = left;
            streamer_top  = top - button_size - gap;
        }
    }

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    const int window_flags = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoSavedSettings;

    // The collapsed button.
    bool button_hovered = false;
    imgui.set_next_window_pos(left, top, ImGuiCond_Always, 0.0f, 0.0f);
    imgui.set_next_window_size(button_size, button_size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    imgui.begin(std::string("ViewOptionsButtonWindow"), window_flags);
    imgui.name_window("View options");
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
    // Open, it keeps its hover look, the way a pressed toggle would.
    const bool view_options_clicked = ImGui::ImageButton3(m_view_options_open ? hover_id : normal_id, hover_id, ImVec2(button_size, button_size));
    // Checked while its flyout is open, which is what a click toggles.
    imgui.record_named_item("View options", "button", m_view_options_open ? 1 : 0);
    if (view_options_clicked) {
        m_view_options_open = !m_view_options_open;
        set_as_dirty();
        request_extra_frame();
    }
    button_hovered = ImGui::IsItemHovered();
    if (button_hovered && !m_view_options_open)
        imgui.tooltip(_L("View options"), ImGui::GetFontSize() * 20.0f);
    ImGui::PopStyleVar(2);
    imgui.end();
    ImGui::PopStyleVar();

    _render_streamer_mode_button(streamer_left, streamer_top, button_size);

    if (!m_view_options_open)
        return;

    // The flyout, above the button (and above the streamer button when that one is stacked over the eye),
    // styled like the gizmo panels.
    const float scale = get_scale();
    bool flyout_hovered = false;
    bool changed        = false;
    const float flyout_bottom = (streamer_left == left ? std::min(top, streamer_top) : top) - gap;
    imgui.set_next_window_pos(left, flyout_bottom, ImGuiCond_Always, 0.0f, 1.0f);
    ImGuiWrapper::push_toolbar_style(scale);
    imgui.begin(std::string("ViewOptionsFlyout"), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar |
                                                  ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
    imgui.name_window("View options menu");
    for (const ViewOption& option : _view_options()) {
        bool value = option.active();
        const bool enabled = option.enabled();
        if (!enabled) {
            ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.5f);
        }
        const bool toggled = imgui.bbl_checkbox(option.label, value);
        // The checkbox already reports its eye and its translated label; the untranslated name keeps
        // widget_list's name the same in every UI language.
        imgui.record_named_item(option.name, "checkbox", value ? 1 : 0);
        if (toggled && enabled) {
            option.toggle();
            changed = true;
        }
        if (!enabled) {
            ImGui::PopStyleVar();
            ImGui::PopItemFlag();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            wxString tip = option.tooltip;
            if (!option.shortcut.empty())
                tip += "\n" + _L("Shortcut") + ": " + from_u8(option.shortcut);
            imgui.tooltip(tip, ImGui::GetFontSize() * 20.0f);
        }
    }
    flyout_hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    imgui.end();
    ImGuiWrapper::pop_toolbar_style();

    // Closes on a click anywhere else, and on Esc (also caught in on_char, for when the canvas has the keys).
    if ((ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !button_hovered && !flyout_hovered) ||
        ImGui::IsKeyPressed(ImGui::GetKeyIndex(ImGuiKey_Escape), false)) {
        m_view_options_open = false;
        changed             = true;
    }
    if (changed) {
        // Both canvases read these settings; the other one redraws when it is shown.
        wxGetApp().plater()->set_current_canvas_as_dirty();
        set_as_dirty();
        request_extra_frame();
    }
}

// Edge: streamer mode. A plain toggle: while on, the notification manager does not draw the
// notifications that do not stop the user (see NotificationManager::streamer_mode_shows), so a screen
// recording of the slicer stays clean. The flag lives on the plater's notification manager, which both
// Prepare and Preview share, and in memory only: every launch starts with it off.
void GLCanvas3D::_render_streamer_mode_button(float left, float top, float button_size)
{
    NotificationManager* nm = wxGetApp().plater() != nullptr ? wxGetApp().plater()->get_notification_manager() : nullptr;
    if (nm == nullptr)
        return;
    const bool on = nm->is_streamer_mode();
    using IC = GLGizmosManager::MENU_ICON_NAME;
    const IC normal_icon = on ? (m_is_dark ? IC::IC_STREAMER_MODE_DARK_ON : IC::IC_STREAMER_MODE_ON) :
                                (m_is_dark ? IC::IC_STREAMER_MODE_DARK : IC::IC_STREAMER_MODE);
    const IC hover_icon  = on ? normal_icon : (m_is_dark ? IC::IC_STREAMER_MODE_DARK_HOVER : IC::IC_STREAMER_MODE_HOVER);
    const ImTextureID normal_id = m_gizmos.get_icon_texture_id(normal_icon);
    const ImTextureID hover_id  = m_gizmos.get_icon_texture_id(hover_icon);
    if (normal_id == nullptr || hover_id == nullptr)
        return;

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    imgui.set_next_window_pos(left, top, ImGuiCond_Always, 0.0f, 0.0f);
    imgui.set_next_window_size(button_size, button_size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    imgui.begin(std::string("StreamerModeButtonWindow"), ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                                                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                                                         ImGuiWindowFlags_NoSavedSettings);
    imgui.name_window("Streamer mode");
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
    const bool streamer_clicked = ImGui::ImageButton3(normal_id, hover_id, ImVec2(button_size, button_size));
    imgui.record_named_item("Streamer mode", "button", on ? 1 : 0);
    if (streamer_clicked) {
        nm->set_streamer_mode(!on);
        // Both canvases draw the notifications; the other one redraws when it is shown.
        wxGetApp().plater()->set_current_canvas_as_dirty();
        set_as_dirty();
        request_extra_frame();
    }
    if (ImGui::IsItemHovered()) {
        wxString tip = _L("Streamer mode: hide non-blocking notifications");
        if (on)
            tip += "\n" + _L("On: warnings, tips and info popups are hidden. Errors that stop slicing or export still show.");
        imgui.tooltip(tip, ImGui::GetFontSize() * 20.0f);
    }
    ImGui::PopStyleVar(2);
    imgui.end();
    ImGui::PopStyleVar();
}

void GLCanvas3D::RenderFitCameraButton(float left, float top, float buttonSize)
{
    if (buttonSize <= 0.0f)
    {
        return;
    }

    const GLGizmosManager::MENU_ICON_NAME normalIcon = m_is_dark ?
        GLGizmosManager::IC_FIT_CAMERA_DARK : GLGizmosManager::IC_FIT_CAMERA;
    const GLGizmosManager::MENU_ICON_NAME hoverIcon = m_is_dark ?
        GLGizmosManager::IC_FIT_CAMERA_DARK_HOVER : GLGizmosManager::IC_FIT_CAMERA_HOVER;

    if (!m_gizmos.init_icon_textures())
    {
        return;
    }

    const ImTextureID normalId = m_gizmos.get_icon_texture_id(normalIcon);
    const ImTextureID hoverId = m_gizmos.get_icon_texture_id(hoverIcon);
    if (normalId == nullptr || hoverId == nullptr)
    {
        return;
    }

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    imgui.set_next_window_pos(left, top, ImGuiCond_Always, 0.0f, 0.0f);
    imgui.set_next_window_size(buttonSize, buttonSize, ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    imgui.begin(std::string("FitCameraButtonWindow"), ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBackground |
                                                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoMove |
                                                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                                                      ImGuiWindowFlags_NoSavedSettings);
    imgui.name_window("Fit in all view");

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
    const bool fit_clicked = ImGui::ImageButton3(normalId, hoverId, ImVec2(buttonSize, buttonSize));
    imgui.record_named_item("Fit in all view");
    if (fit_clicked)
    {
        ZoomToFit();
    }

    if (ImGui::IsItemHovered())
    {
        imgui.tooltip(_L("Fit in all view"), ImGui::GetFontSize() * 20.0f);
    }

    ImGui::PopStyleVar(2);
    imgui.end();
    ImGui::PopStyleVar();
}

#define ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT 0
#if ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
static void debug_output_thumbnail(const ThumbnailData& thumbnail_data)
{
    // debug export of generated image
    wxImage image(thumbnail_data.width, thumbnail_data.height);
    image.InitAlpha();

    for (unsigned int r = 0; r < thumbnail_data.height; ++r)
    {
        unsigned int rr = (thumbnail_data.height - 1 - r) * thumbnail_data.width;
        for (unsigned int c = 0; c < thumbnail_data.width; ++c)
        {
            unsigned char* px = (unsigned char*)thumbnail_data.pixels.data() + 4 * (rr + c);
            image.SetRGB((int)c, (int)r, px[0], px[1], px[2]);
            image.SetAlpha((int)c, (int)r, px[3]);
        }
    }

    image.SaveFile("C:/bambu/test/test.png", wxBITMAP_TYPE_PNG);
}
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT

void GLCanvas3D::render_thumbnail_internal(ThumbnailData& thumbnail_data, const ThumbnailsParams& thumbnail_params,
    PartPlateList& partplate_list, ModelObjectPtrs& model_objects, const GLVolumeCollection& volumes, std::vector<ColorRGBA>& extruder_colors,
    GLShaderProgram* shader, Camera::EType camera_type, bool use_top_view, bool for_picking, bool ban_light, ThumbnailView view)
{
    //BBS modify visible calc function
    int plate_idx = thumbnail_params.plate_id;
    PartPlate* plate = partplate_list.get_plate(plate_idx);
    BoundingBoxf3 plate_build_volume = plate->get_build_volume();
    plate_build_volume.min(0) -= Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.min(1) -= Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.min(2) -= Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.max(0) += Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.max(1) += Slic3r::BuildVolume::SceneEpsilon;
    plate_build_volume.max(2) += Slic3r::BuildVolume::SceneEpsilon;
    /*if (m_config != nullptr) {
        double h = m_config->opt_float("printable_height");
        plate_build_volume.min(2) = std::min(plate_build_volume.min(2), -h);
        plate_build_volume.max(2) = std::max(plate_build_volume.max(2), h);
    }*/

    auto is_visible = [plate_idx, plate_build_volume](const GLVolume& v) {
        bool ret = v.printable;
        if (plate_idx >= 0) {
            bool contained = false;
            BoundingBoxf3 plate_bbox = plate_build_volume;
            plate_bbox.min(2) = -1e10;
            const BoundingBoxf3& volume_bbox = v.transformed_convex_hull_bounding_box();
            if (plate_bbox.contains(volume_bbox) && (volume_bbox.max(2) > 0)) {
                contained = true;
            }
            ret &= contained;
        }
        else {
            ret &= (!v.shader_outside_printer_detection_enabled || !v.is_outside);
        }
        return ret;
    };

    static ColorRGBA curr_color;

    GLVolumePtrs visible_volumes;

    for (GLVolume* vol : volumes.volumes) {
        if (!vol->is_modifier && !vol->is_wipe_tower && (!thumbnail_params.parts_only || vol->composite_id.volume_id >= 0)) {
            if (is_visible(*vol)) {
                visible_volumes.emplace_back(vol);
            }
        }
    }

    BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail: plate_idx %1% volumes size %2%, shader %3%, use_top_view=%4%, for_picking=%5%") % plate_idx % visible_volumes.size() %shader %use_top_view %for_picking;
    //BoundingBoxf3 volumes_box = plate_build_volume;
    BoundingBoxf3 volumes_box;
    volumes_box.min.z() = 0;
    volumes_box.max.z() = 0;
    if (!visible_volumes.empty()) {
        for (const GLVolume* vol : visible_volumes) {
            volumes_box.merge(vol->transformed_bounding_box());
        }
    }
    volumes_box.min.z() = -Slic3r::BuildVolume::SceneEpsilon;
    double width = volumes_box.max.x() - volumes_box.min.x();
    double depth = volumes_box.max.y() - volumes_box.min.y();
    double height = volumes_box.max.z() - volumes_box.min.z();
    volumes_box.max.x() = volumes_box.max.x() + width * 0.01f;
    volumes_box.min.x() = volumes_box.min.x() - width * 0.01f;
    volumes_box.max.y() = volumes_box.max.y() + depth * 0.01f;
    volumes_box.min.y() = volumes_box.min.y() - depth * 0.01f;
    volumes_box.max.z() = volumes_box.max.z() + height * 0.01f;
    volumes_box.min.z() = volumes_box.min.z() - height * 0.01f;

    Camera camera;
    camera.set_type(camera_type);
    //BBS modify scene box to plate scene bounding box
    //plate_build_volume.min(2) = - plate_build_volume.max(2);
    camera.set_scene_box(plate_build_volume);
    camera.set_viewport(0, 0, thumbnail_data.width, thumbnail_data.height);
    camera.apply_viewport();

    //BoundingBoxf3 plate_box = plate->get_bounding_box(false);
    //plate_box.min.z() = 0.0;
    //plate_box.max.z() = 0.0;

    if (use_top_view) {
        float center_x = (plate_build_volume.max(0) + plate_build_volume.min(0))/2;
        float center_y = (plate_build_volume.max(1) + plate_build_volume.min(1))/2;
        float distance_z = plate_build_volume.max(2) - plate_build_volume.min(2);
        Vec3d center(center_x, center_y, 0.f);
        double zoom_ratio, scale_x, scale_y;

        scale_x = ((double)thumbnail_data.width)/(plate_build_volume.max(0) - plate_build_volume.min(0));
        scale_y = ((double)thumbnail_data.height)/(plate_build_volume.max(1) - plate_build_volume.min(1));
        zoom_ratio = (scale_x <= scale_y)?scale_x:scale_y;
        camera.look_at(center + distance_z * Vec3d::UnitZ(), center, Vec3d::UnitY());
        camera.set_zoom(zoom_ratio);
        //camera.select_view("top");
    }
    else if (view != ThumbnailView::Iso) {
        // New named viewpoints (TopFront/Left/Right/Top/Bottom/Front/Rear). Reuses
        // Camera::select_view for orientation, then zoom_to_box recenters on the volumes
        // bbox (it calls set_target(box.center())) and computes the ortho zoom.
        // set_type re-locks the caller's projection (Ortho): select_view("topfront") would
        // otherwise try to flip to Perspective via auto_type, but the fresh camera's
        // m_prevent_auto_type guard plus this explicit set_type guarantee Ortho stays.
        //
        // Note on view==Top: it routes HERE, not to the use_top_view branch above. The
        // two algorithms differ — this one centers on volumes_box and uses zoom_to_box;
        // the legacy branch above centers on plate_build_volume and uses a pixel/mm
        // scale ratio. The new render_thumbnail overload forces use_top_view=false, so
        // only callers of that overload reach this branch with view==Top; existing
        // use_top_view=true callers (e.g. Plater's top_thumbnail_data) still hit the
        // branch above unchanged.
        static constexpr const char* kViewDir[] = {
            /*Iso*/nullptr, /*TopFront*/"topfront", /*Left*/"left", /*Right*/"right",
            /*Top*/"top", /*Bottom*/"bottom", /*Front*/"front", /*Rear*/"rear"
        };
        const size_t vi = static_cast<size_t>(view);
        const char* dir = (vi < sizeof(kViewDir) / sizeof(kViewDir[0])) ? kViewDir[vi] : nullptr;
        if (dir) {
            camera.select_view(dir);
            camera.zoom_to_box(volumes_box);
            camera.set_type(camera_type);
        }
    }
    else {
        camera.select_view("iso");
        camera.zoom_to_box(volumes_box);
    }

    const Transform3d &view_matrix = camera.get_view_matrix();

    camera.apply_projection(plate_build_volume);

    //GLShaderProgram* shader = wxGetApp().get_shader("gouraud_light");
    if (!for_picking && (shader == nullptr)) {
        BOOST_LOG_TRIVIAL(info) <<  boost::format("render_thumbnail with no picking: shader is null, return directly");
        return;
    }

    //if (thumbnail_params.transparent_background)
    glsafe(::glClearColor(0.f, 0.f, 0.f, 0.f));


    glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
    glsafe(::glEnable(GL_DEPTH_TEST));
    if (ban_light) {
        glsafe(::glDisable(GL_BLEND));
    }
    const Transform3d &projection_matrix = camera.get_projection_matrix();

    if (for_picking) {
        //if (OpenGLManager::can_multisample())
              // This flag is often ignored by NVIDIA drivers if rendering into a screen buffer.
        //    glsafe(::glDisable(GL_MULTISAMPLE));
        shader->start_using();

        glsafe(::glDisable(GL_BLEND));

        static const GLfloat INV_255 = 1.0f / 255.0f;

        // do not cull backfaces to show broken geometry, if any
        glsafe(::glDisable(GL_CULL_FACE));

        for (GLVolume* vol : visible_volumes) {
            // Object picking mode. Render the object with a color encoding the object index.
            // we reserve color = (0,0,0) for occluders (as the printbed)
            // so we shift volumes' id by 1 to get the proper color
            //BBS: remove the bed picking logic
            unsigned int id = vol->model_object_ID;
            //unsigned int id = 1 + volume.second.first;
            unsigned int r = (id & (0x000000FF << 0)) >> 0;
            unsigned int g = (id & (0x000000FF << 8)) >> 8;
            unsigned int b = (id & (0x000000FF << 16)) >> 16;
            unsigned int a = 0xFF;
            vol->model.set_color({(GLfloat)r * INV_255, (GLfloat)g * INV_255, (GLfloat)b * INV_255, (GLfloat)a * INV_255});
            /*curr_color[0] = (GLfloat)r * INV_255;
            curr_color[1] = (GLfloat)g * INV_255;
            curr_color[2] = (GLfloat)b * INV_255;
            curr_color[3] = (GLfloat)a * INV_255;
            shader->set_uniform("uniform_color", curr_color);*/

            const bool is_active = vol->is_active;
            vol->is_active = true;
            const Transform3d model_matrix = vol->world_matrix();
            shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
            shader->set_uniform("projection_matrix", projection_matrix);
            vol->simple_render(shader, model_objects, extruder_colors);
            vol->is_active = is_active;
        }

        //glsafe(::glDisableClientState(GL_NORMAL_ARRAY));
        //glsafe(::glDisableClientState(GL_VERTEX_ARRAY));

        glsafe(::glEnable(GL_CULL_FACE));

        //if (OpenGLManager::can_multisample())
        //    glsafe(::glEnable(GL_MULTISAMPLE));
    }
    else {
        shader->start_using();
        shader->set_uniform("emission_factor", 0.1f);
        shader->set_uniform("ban_light", ban_light);
        for (GLVolume* vol : visible_volumes) {
            //BBS set render color for thumbnails
            curr_color = vol->color;

            ColorRGBA new_color = adjust_color_for_rendering(curr_color);
            if (ban_light) {
                new_color[3] =(255 - (vol->extruder_id -1))/255.0f;
            }
            vol->model.set_color(new_color);
            shader->set_uniform("volume_world_matrix", vol->world_matrix());
            //BBS set all volume to orange
            //shader->set_uniform("uniform_color", orange);
            /*if (plate_idx > 0) {
                shader->set_uniform("uniform_color", orange);
            }
            else {
                shader->set_uniform("uniform_color", (vol->printable && !vol->is_outside) ? orange : gray);
            }*/
            // the volume may have been deactivated by an active gizmo
            const bool is_active = vol->is_active;
            vol->is_active = true;
            const Transform3d model_matrix = vol->world_matrix();
            shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
            shader->set_uniform("projection_matrix", projection_matrix);
            const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) * model_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
            shader->set_uniform("view_normal_matrix", view_normal_matrix);
            // ORCA simple_render() brightens the painted colors of a selected volume
            // A thumbnail shows the filament colors, so the selection highlight must stay out of it
            const bool is_selected = vol->selected;
            vol->selected = false;
            vol->simple_render(shader,  model_objects, extruder_colors, ban_light);
            vol->selected = is_selected;
            vol->is_active = is_active;
        }
        shader->stop_using();
    }

    glsafe(::glDisable(GL_DEPTH_TEST));

    //don't render plate in thumbnail
    //plate->render( false, true, true);

    // restore background color
    //if (thumbnail_params.transparent_background)
    //    glsafe(::glClearColor(1.0f, 1.0f, 1.0f, 1.0f));
    BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail: finished");
}

void GLCanvas3D::render_thumbnail_framebuffer(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
    PartPlateList& partplate_list, ModelObjectPtrs& model_objects, const GLVolumeCollection& volumes, std::vector<ColorRGBA>& extruder_colors,
    GLShaderProgram* shader, Camera::EType camera_type, bool use_top_view, bool for_picking, bool ban_light, ThumbnailView view)
{
    // EDGE (core profile): anything already in the GL error flag came from before this thumbnail (the
    // slice-start path, a G-code preview load, ...), not from its framebuffer set-up below.
    report_thumbnail_entry_gl_errors(w, h, for_picking);
    thumbnail_data.set(w, h);
    if (!thumbnail_data.is_valid())
        return;

    bool multisample = OpenGLManager::can_multisample();
    if (for_picking)
        multisample = false;
    //if (!multisample)
    //    glsafe(::glEnable(GL_MULTISAMPLE));

    GLint max_samples;
    glsafe(::glGetIntegerv(GL_MAX_SAMPLES, &max_samples));
    GLsizei num_samples = max_samples / 2;

    GLuint render_fbo;
    glsafe(::glGenFramebuffers(1, &render_fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));

    BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail prepare: w %1%, h %2%, max_samples  %3%, render_fbo %4%") %w %h %max_samples % render_fbo;
    GLuint render_tex = 0;
    GLuint render_tex_buffer = 0;
    if (multisample) {
        // use renderbuffer instead of texture to avoid the need to use glTexImage2DMultisample which is available only since OpenGL 3.2
        glsafe(::glGenRenderbuffers(1, &render_tex_buffer));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_tex_buffer));
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_RGBA8, w, h));
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, render_tex_buffer));
    }
    else {
        glsafe(::glGenTextures(1, &render_tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, render_tex));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
    }

    GLuint render_depth;
    glsafe(::glGenRenderbuffers(1, &render_depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
    if (multisample)
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_DEPTH_COMPONENT24, w, h));
    else
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h));

    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));

    GLenum drawBufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glDrawBuffers(1, drawBufs));
    // EDGE (core profile): name the stage of a thumbnail GL error (the frame report only says "thumbnail").
    // The depth buffer used to be an unsized GL_DEPTH_COMPONENT renderbuffer, which macOS core rejects.
    OpenGLManager::report_gl_errors("in a thumbnail's framebuffer set-up");

    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        render_thumbnail_internal(thumbnail_data, thumbnail_params, partplate_list, model_objects, volumes, extruder_colors, shader,
                                  camera_type, use_top_view, for_picking,ban_light, view);
        OpenGLManager::report_gl_errors("in a thumbnail's draw");

        if (multisample) {
            GLuint resolve_fbo;
            glsafe(::glGenFramebuffers(1, &resolve_fbo));
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, resolve_fbo));

            GLuint resolve_tex;
            glsafe(::glGenTextures(1, &resolve_tex));
            glsafe(::glBindTexture(GL_TEXTURE_2D, resolve_tex));
            glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
            glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, resolve_tex, 0));

            glsafe(::glDrawBuffers(1, drawBufs));

            if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, render_fbo));
                glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo));
                glsafe(::glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_LINEAR));

                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo));
                glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*)thumbnail_data.pixels.data()));
            }

            glsafe(::glDeleteTextures(1, &resolve_tex));
            glsafe(::glDeleteFramebuffers(1, &resolve_fbo));
        }
        else
            glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*)thumbnail_data.pixels.data()));

#if ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
        debug_output_thumbnail(thumbnail_data);
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
    }
    else {
        BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail prepare: GL_FRAMEBUFFER not complete");
    }

    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
    glsafe(::glDeleteRenderbuffers(1, &render_depth));
    if (render_tex_buffer != 0)
        glsafe(::glDeleteRenderbuffers(1, &render_tex_buffer));
    if (render_tex != 0)
        glsafe(::glDeleteTextures(1, &render_tex));
    glsafe(::glDeleteFramebuffers(1, &render_fbo));

    //if (!multisample)
    //    glsafe(::glDisable(GL_MULTISAMPLE));
    BOOST_LOG_TRIVIAL(info) << boost::format("render_thumbnail prepare: finished");
}

void GLCanvas3D::render_thumbnail_framebuffer_ext(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params,
    PartPlateList& partplate_list, ModelObjectPtrs& model_objects, const GLVolumeCollection& volumes, std::vector<ColorRGBA>& extruder_colors,
    GLShaderProgram* shader, Camera::EType camera_type, bool use_top_view, bool for_picking, bool ban_light, ThumbnailView view)
{
    // EDGE (core profile): anything already in the GL error flag came from before this thumbnail (the
    // slice-start path, a G-code preview load, ...), not from its framebuffer set-up below.
    report_thumbnail_entry_gl_errors(w, h, for_picking);
    thumbnail_data.set(w, h);
    if (!thumbnail_data.is_valid())
        return;

    bool multisample = OpenGLManager::can_multisample();
    if (for_picking)
        multisample = false;
    //if (!multisample)
    //    glsafe(::glEnable(GL_MULTISAMPLE));

    GLint max_samples;
    glsafe(::glGetIntegerv(GL_MAX_SAMPLES, &max_samples));
    GLsizei num_samples = max_samples / 2;

    GLuint render_fbo;
    glsafe(::glGenFramebuffers(1, &render_fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));

    GLuint render_tex = 0;
    GLuint render_tex_buffer = 0;
    if (multisample) {
        // use renderbuffer instead of texture to avoid the need to use glTexImage2DMultisample which is available only since OpenGL 3.2
        glsafe(::glGenRenderbuffers(1, &render_tex_buffer));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_tex_buffer));
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_RGBA8, w, h));
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, render_tex_buffer));
    }
    else {
        glsafe(::glGenTextures(1, &render_tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, render_tex));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
    }

    GLuint render_depth;
    glsafe(::glGenRenderbuffers(1, &render_depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
    if (multisample)
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_DEPTH_COMPONENT24, w, h));
    else
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h));

    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));

    GLenum drawBufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glDrawBuffers(1, drawBufs));

    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        render_thumbnail_internal(thumbnail_data, thumbnail_params, partplate_list, model_objects, volumes, extruder_colors, shader, camera_type, use_top_view, for_picking,
                                  ban_light, view);

        if (multisample) {
            GLuint resolve_fbo;
            glsafe(::glGenFramebuffers(1, &resolve_fbo));
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, resolve_fbo));

            GLuint resolve_tex;
            glsafe(::glGenTextures(1, &resolve_tex));
            glsafe(::glBindTexture(GL_TEXTURE_2D, resolve_tex));
            glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
            glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, resolve_tex, 0));

            glsafe(::glDrawBuffers(1, drawBufs));

            if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, render_fbo));
                glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo));
                glsafe(::glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_LINEAR));

                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo));
                glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*)thumbnail_data.pixels.data()));
            }

            glsafe(::glDeleteTextures(1, &resolve_tex));
            glsafe(::glDeleteFramebuffers(1, &resolve_fbo));
        }
        else
            glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*)thumbnail_data.pixels.data()));

#if ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
        debug_output_thumbnail(thumbnail_data);
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
    }

    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
    glsafe(::glDeleteRenderbuffers(1, &render_depth));
    if (render_tex_buffer != 0)
        glsafe(::glDeleteRenderbuffers(1, &render_tex_buffer));
    if (render_tex != 0)
        glsafe(::glDeleteTextures(1, &render_tex));
    glsafe(::glDeleteFramebuffers(1, &render_fbo));

    //if (!multisample)
    //    glsafe(::glDisable(GL_MULTISAMPLE));
}

// Snapmaker-Ultra phone preview: the loaded toolpaths (current layer range) from a named view into
// an RGBA image with a transparent background. Same framebuffer recipe as the plate thumbnails.
void GLCanvas3D::render_gcode_preview_image(ThumbnailData& data, unsigned int w, unsigned int h, const std::string& view, const BoundingBoxf3& box, const BoundingBoxf3& bed,
                                            double zoom, double cx, double cy, double* effective_zoom)
{
    if (effective_zoom != nullptr)
        *effective_zoom = 1.0;
    data.set(w, h);
    if (!data.is_valid())
        return;
    if (!ensure_gl_ready()) {
        data.reset();
        return;
    }

    const bool multisample = OpenGLManager::can_multisample();
    GLint max_samples = 0;
    glsafe(::glGetIntegerv(GL_MAX_SAMPLES, &max_samples));
    const GLsizei num_samples = std::max(1, max_samples / 2);

    GLuint render_fbo = 0;
    glsafe(::glGenFramebuffers(1, &render_fbo));
    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));
    GLuint render_tex = 0, render_tex_buffer = 0;
    if (multisample) {
        glsafe(::glGenRenderbuffers(1, &render_tex_buffer));
        glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_tex_buffer));
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_RGBA8, w, h));
        glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, render_tex_buffer));
    } else {
        glsafe(::glGenTextures(1, &render_tex));
        glsafe(::glBindTexture(GL_TEXTURE_2D, render_tex));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
    }
    GLuint render_depth = 0;
    glsafe(::glGenRenderbuffers(1, &render_depth));
    glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
    if (multisample)
        glsafe(::glRenderbufferStorageMultisample(GL_RENDERBUFFER, num_samples, GL_DEPTH_COMPONENT24, w, h));
    else
        glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h));
    glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));
    const GLenum draw_bufs[] = { GL_COLOR_ATTACHMENT0 };
    glsafe(::glDrawBuffers(1, draw_bufs));

    bool rendered = false;
    if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        // The toolpath shaders read the Plater's camera, so ours is swapped in for the draw.
        BoundingBoxf3 scene = box;
        scene.merge(bed);
        Camera&      live  = wxGetApp().plater()->get_camera();
        const Camera saved = live;
        Camera       cam;
        cam.set_type(Camera::EType::Ortho);
        cam.set_scene_box(scene);
        cam.set_viewport(0, 0, w, h);
        cam.apply_viewport();
        cam.select_view(view);
        cam.zoom_to_box(box, 1.1);
        cam.set_type(Camera::EType::Ortho);
        // Zoom / pan relative to that fit: at the fitted zoom the image spans w / fit_zoom mm.
        const double fit_zoom = cam.get_zoom();
        if (fit_zoom > 0.0 && (zoom != 1.0 || cx != 0.5 || cy != 0.5)) {
            const double dx = (cx - 0.5) * (double) w / fit_zoom;
            const double dy = (0.5 - cy) * (double) h / fit_zoom;
            cam.set_target(cam.get_target() + dx * cam.get_dir_right() + dy * cam.get_dir_up());
            cam.set_zoom(fit_zoom * std::max(zoom, 0.1));
        }
        if (effective_zoom != nullptr && fit_zoom > 0.0)
            *effective_zoom = cam.get_zoom() / fit_zoom;
        cam.apply_projection(scene);
        live = cam;

        glsafe(::glClearColor(0.0f, 0.0f, 0.0f, 0.0f));
        glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));
        glsafe(::glEnable(GL_DEPTH_TEST));

        // A 1 mm slab under the plate: side views then show where the bed is.
        if (bed.defined && bed.size().x() > 0.0 && bed.size().y() > 0.0) {
            if (GLShaderProgram* flat = wxGetApp().get_shader("flat"); flat != nullptr) {
                GLModel slab;
                slab.init_from(its_make_cube(bed.size().x(), bed.size().y(), 1.0));
                slab.set_color(ColorRGBA(0.30f, 0.30f, 0.33f, 1.0f));
                Transform3d model = Transform3d::Identity();
                model.translate(Vec3d(bed.min.x(), bed.min.y(), -1.0));
                flat->start_using();
                flat->set_uniform("view_model_matrix", cam.get_view_matrix() * model);
                flat->set_uniform("projection_matrix", cam.get_projection_matrix());
                slab.render();
                flat->stop_using();
            }
        }
        m_gcode_viewer.render_toolpaths_for_capture();
        live = saved;

        if (multisample) {
            GLuint resolve_fbo = 0;
            glsafe(::glGenFramebuffers(1, &resolve_fbo));
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, resolve_fbo));
            GLuint resolve_tex = 0;
            glsafe(::glGenTextures(1, &resolve_tex));
            glsafe(::glBindTexture(GL_TEXTURE_2D, resolve_tex));
            glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
            glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, resolve_tex, 0));
            glsafe(::glDrawBuffers(1, draw_bufs));
            if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, render_fbo));
                glsafe(::glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resolve_fbo));
                glsafe(::glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_LINEAR));
                glsafe(::glBindFramebuffer(GL_READ_FRAMEBUFFER, resolve_fbo));
                glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*) data.pixels.data()));
                rendered = true;
            }
            glsafe(::glDeleteTextures(1, &resolve_tex));
            glsafe(::glDeleteFramebuffers(1, &resolve_fbo));
        } else {
            glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*) data.pixels.data()));
            rendered = true;
        }
    }

    glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
    glsafe(::glDeleteRenderbuffers(1, &render_depth));
    if (render_tex_buffer != 0)
        glsafe(::glDeleteRenderbuffers(1, &render_tex_buffer));
    if (render_tex != 0)
        glsafe(::glDeleteTextures(1, &render_tex));
    glsafe(::glDeleteFramebuffers(1, &render_fbo));
    if (!rendered)
        data.reset();
    else
        set_as_dirty(); // the live canvas repaints with its own viewport and camera
}

std::string GLCanvas3D::bench_preview_multicolour(int frames, int rounds, unsigned int w, unsigned int h)
{
    BoundingBoxf3 box = m_gcode_viewer.get_paths_bounding_box();
    if (!box.defined)
        return "no toolpaths to draw";
    box.min.z() = std::min(box.min.z(), -1.0);
    const BoundingBoxf3& pb = wxGetApp().plater()->get_partplate_list().get_curr_plate()->get_bounding_box();
    const BoundingBoxf3  bed(Vec3d(pb.min.x(), pb.min.y(), -1.0), Vec3d(pb.max.x(), pb.max.y(), 0.0));
    ThumbnailData        data;
    // Warm-up, and the first draw builds the coextruded-colour program, which is not what is timed.
    auto run = [&](bool on, int n, double &ms) {
        m_gcode_viewer.bench_preview_multicolour(on);
        for (int i = 0; i < 3; ++i)
            render_gcode_preview_image(data, w, h, "iso", box, bed);
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < n; ++i)
            render_gcode_preview_image(data, w, h, "iso", box, bed);
        ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / double(n);
    };
    std::string out = "segments " + std::to_string(m_gcode_viewer.bench_vertices_count()) + ", " + std::to_string(w) + "x" + std::to_string(h) + ", " +
                      std::to_string(frames) + " frames per run\n";
    double off_sum = 0., on_sum = 0.;
    for (int r = 0; r < rounds; ++r) {
        double off = 0., on = 0.;
        run(false, frames, off);
        run(true, frames, on);
        out += "round " + std::to_string(r + 1) + ": off " + std::to_string(off) + " ms, on " + std::to_string(on) + " ms" +
               (m_gcode_viewer.bench_multicolour_active() ? "" : " (the toggle was NOT active: no split slot?)") + "\n";
        off_sum += off;
        on_sum += on;
    }
    m_gcode_viewer.bench_preview_multicolour(false);
    out += "mean: off " + std::to_string(off_sum / rounds) + " ms, on " + std::to_string(on_sum / rounds) + " ms, on/off " +
           std::to_string(on_sum / std::max(off_sum, 1e-9)) + "\n";
    BOOST_LOG_TRIVIAL(warning) << "preview multicolour bench:\n" << out;
    return out;
}

void GLCanvas3D::render_thumbnail_legacy(ThumbnailData& thumbnail_data, unsigned int w, unsigned int h, const ThumbnailsParams& thumbnail_params, PartPlateList &partplate_list, ModelObjectPtrs& model_objects, const GLVolumeCollection& volumes, std::vector<ColorRGBA>& extruder_colors, GLShaderProgram* shader, Camera::EType camera_type)
{
    report_thumbnail_entry_gl_errors(w, h, false);
    // check that thumbnail size does not exceed the default framebuffer size
    const Size& cnv_size = get_canvas_size();
    unsigned int cnv_w = (unsigned int)cnv_size.get_width();
    unsigned int cnv_h = (unsigned int)cnv_size.get_height();
    if (w > cnv_w || h > cnv_h) {
        float ratio = std::min((float)cnv_w / (float)w, (float)cnv_h / (float)h);
        w = (unsigned int)(ratio * (float)w);
        h = (unsigned int)(ratio * (float)h);
    }

    thumbnail_data.set(w, h);
    if (!thumbnail_data.is_valid())
        return;

    render_thumbnail_internal(thumbnail_data, thumbnail_params, partplate_list,  model_objects, volumes, extruder_colors, shader, camera_type);

    glsafe(::glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, (void*)thumbnail_data.pixels.data()));
#if ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT
    debug_output_thumbnail(thumbnail_data);
#endif // ENABLE_THUMBNAIL_GENERATOR_DEBUG_OUTPUT

    // restore the default framebuffer size to avoid flickering on the 3D scene
    //wxGetApp().plater()->get_camera().apply_viewport();
}

//BBS: GUI refractor

void GLCanvas3D::_switch_toolbars_icon_filename()
{
    BackgroundTexture::Metadata background_data;
    background_data.filename = m_is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
    background_data.left = 16;
    background_data.top = 16;
    background_data.right = 16;
    background_data.bottom = 16;
    m_main_toolbar.init(background_data);
    m_assemble_view_toolbar.init(background_data);
    m_separator_toolbar.init(background_data);
    wxGetApp().plater()->get_collapse_toolbar().init(background_data);

    // main toolbar
    {
        GLToolbarItem* item;
        item = m_main_toolbar.get_item("add");
        item->set_icon_filename(m_is_dark ? "toolbar_open_dark.svg" : "toolbar_open.svg");

        item = m_main_toolbar.get_item("addplate");
        item->set_icon_filename(m_is_dark ? "toolbar_add_plate_dark.svg" : "toolbar_add_plate.svg");

        item = m_main_toolbar.get_item("orient");
        item->set_icon_filename(m_is_dark ? "toolbar_orient_dark.svg" : "toolbar_orient.svg");

        item = m_main_toolbar.get_item("addplate");
        item->set_icon_filename(m_is_dark ? "toolbar_add_plate_dark.svg" : "toolbar_add_plate.svg");

        item = m_main_toolbar.get_item("arrange");
        item->set_icon_filename(m_is_dark ? "toolbar_arrange_dark.svg" : "toolbar_arrange.svg");

        item = m_main_toolbar.get_item("splitobjects");
        item->set_icon_filename(m_is_dark ? "split_objects_dark.svg" : "split_objects.svg");

        item = m_main_toolbar.get_item("splitvolumes");
        item->set_icon_filename(m_is_dark ? "split_parts_dark.svg" : "split_parts.svg");

        item = m_main_toolbar.get_item("layersediting");
        item->set_icon_filename(m_is_dark ? "toolbar_variable_layer_height_dark.svg" : "toolbar_variable_layer_height.svg");
    }

    // assemble view toolbar
    {
        GLToolbarItem* item;
        item = m_assemble_view_toolbar.get_item("assembly_view");
        item->set_icon_filename(m_is_dark ? "toolbar_assemble_dark.svg" : "toolbar_assemble.svg");
    }
}
bool GLCanvas3D::_init_toolbars()
{
    if (!_init_main_toolbar())
        return false;

    //BBS: GUI refractor
    if (!_init_assemble_view_toolbar())
        return false;

    if (!_init_return_toolbar())
        return false;

    if (!_init_separator_toolbar())
        return false;

    if (!_init_select_plate_toolbar())
        return false;

#if 0
    if (!_init_view_toolbar())
        return false;
#endif

    if (!_init_collapse_toolbar())
        return false;

    return true;
}

//BBS: GUI refactor: GLToolbar
bool GLCanvas3D::_init_main_toolbar()
{
    if (!m_main_toolbar.is_enabled())
        return true;

    BackgroundTexture::Metadata background_data;
    background_data.filename = m_is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
    background_data.left = 16;
    background_data.top = 16;
    background_data.right = 16;
    background_data.bottom = 16;

    if (!m_main_toolbar.init(background_data))
    {
        // unable to init the toolbar texture, disable it
        m_main_toolbar.set_enabled(false);
        return true;
    }
    // init arrow
    if (!m_main_toolbar.init_arrow("toolbar_arrow.svg"))
        BOOST_LOG_TRIVIAL(error) << "Main toolbar failed to load arrow texture.";

    // m_gizmos is created at constructor, thus we can init arrow here.
    if (!m_gizmos.init_arrow("toolbar_arrow.svg"))
        BOOST_LOG_TRIVIAL(error) << "Gizmos manager failed to load arrow texture.";

    m_main_toolbar.set_layout_type(GLToolbar::Layout::Horizontal);
    //BBS: main toolbar is at the top and left, we don't need the rounded-corner effect at the right side and the top side
    m_main_toolbar.set_horizontal_orientation(GLToolbar::Layout::HO_Right);
    m_main_toolbar.set_vertical_orientation(GLToolbar::Layout::VO_Top);
    m_main_toolbar.set_border(4.0f);
    m_main_toolbar.set_separator_size(4);
    m_main_toolbar.set_gap_size(4);

    m_main_toolbar.del_all_item();

    GLToolbarItem::Data item;

    item.name = "add";
    item.icon_filename = m_is_dark ? "toolbar_open_dark.svg" : "toolbar_open.svg";
    item.tooltip = _utf8(L("Add")) + " [" + GUI::shortkey_ctrl_prefix() + "I]";
    item.sprite_id = 0;
    item.left.action_callback = [this]() { if (m_canvas != nullptr) wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_ADD)); };
    item.enabling_callback = []()->bool {return wxGetApp().plater()->can_add_model(); };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.name = "addplate";
    item.icon_filename = m_is_dark ? "toolbar_add_plate_dark.svg" : "toolbar_add_plate.svg";
    item.tooltip = _utf8(L("Add plate"));
    item.sprite_id++;
    item.left.action_callback = [this]() { if (m_canvas != nullptr) wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_ADD_PLATE)); };
    item.enabling_callback = []()->bool {return wxGetApp().plater()->can_add_plate(); };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.name = "orient";
    item.icon_filename = m_is_dark ? "toolbar_orient_dark.svg" : "toolbar_orient.svg";
    item.tooltip = _utf8(L("Auto orient all/selected objects")) + " [Q]\n" + _utf8(L("Auto orient all objects on current plate")) + " [" + _utf8(L("Shift+")) + "Q]";
    item.sprite_id++;
    item.left.render_callback = nullptr;
    item.enabling_callback = []()->bool { return wxGetApp().plater()->can_arrange(); };
    item.left.toggable = false;  // allow right mouse click
    //BBS: GUI refactor: adjust the main toolbar position
    item.left.action_callback = [this]() {
        if (m_canvas != nullptr)
        {
            wxGetApp().plater()->set_prepare_state(Job::PREPARE_STATE_DEFAULT);
            wxGetApp().plater()->orient();
            //BBS do not show orient menu
            //_render_orient_menu(left, right, bottom, top);
            NetworkAgent* agent = GUI::wxGetApp().getAgent();
            if (agent) agent->track_update_property("auto_orient", std::to_string(++auto_orient_count));
        }
    };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.name = "arrange";
    item.icon_filename = m_is_dark ? "toolbar_arrange_dark.svg" : "toolbar_arrange.svg";
    item.tooltip = _utf8(L("Arrange all objects")) + " [A]\n" + _utf8(L("Arrange objects on selected plates")) + " [" + _utf8(L("Shift+")) + "A]";
    item.sprite_id++;
    item.left.action_callback = []() {};
    item.enabling_callback = []()->bool { return wxGetApp().plater()->can_arrange(); };
    item.left.toggable = true;
    //BBS: GUI refactor: adjust the main toolbar position
    item.left.render_callback = [this](float left, float right, float bottom, float top) {
        if (m_canvas != nullptr)
        {
            _render_arrange_menu(left, right, bottom, top);
            //_render_arrange_menu(0.5f * (left + right));
        }
    };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.right.toggable = false;
    item.right.render_callback = GLToolbarItem::Default_Render_Callback;

    if (!m_main_toolbar.add_separator())
        return false;

    item.name = "splitobjects";
    item.icon_filename = m_is_dark ? "split_objects_dark.svg" : "split_objects.svg";
    item.tooltip = _utf8(L("Split to objects"));
    item.sprite_id++;
    item.left.render_callback = nullptr;
    item.left.action_callback = [this]() { if (m_canvas != nullptr) wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_SPLIT_OBJECTS)); };
    item.visibility_callback = GLToolbarItem::Default_Visibility_Callback;
    item.left.toggable = false;
    item.enabling_callback = []()->bool { return wxGetApp().plater()->can_split_to_objects(); };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.name = "splitvolumes";
    item.icon_filename = m_is_dark ? "split_parts_dark.svg" : "split_parts.svg";
    item.tooltip = _utf8(L("Split to parts"));
    item.sprite_id++;
    item.left.action_callback = [this]() { if (m_canvas != nullptr) wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_SPLIT_VOLUMES)); };
    item.visibility_callback = GLToolbarItem::Default_Visibility_Callback;
    item.enabling_callback = []()->bool { return wxGetApp().plater()->can_split_to_volumes(); };
    if (!m_main_toolbar.add_item(item))
        return false;

    item.name = "layersediting";
    item.icon_filename = m_is_dark ? "toolbar_variable_layer_height_dark.svg" : "toolbar_variable_layer_height.svg";
    item.tooltip = _utf8(L("Variable layer height"));
    item.sprite_id++;
    item.left.toggable = true; // ORCA Closes popup if other toolbar icon clicked and it allows closing popup when clicked its button
    item.left.action_callback = [this]() { if (m_canvas != nullptr) wxPostEvent(m_canvas, SimpleEvent(EVT_GLTOOLBAR_LAYERSEDITING)); };
    item.visibility_callback = [this]()->bool {
        bool res = current_printer_technology() == ptFFF;
        // turns off if changing printer technology
        if (!res && m_main_toolbar.is_item_visible("layersediting") && m_main_toolbar.is_item_pressed("layersediting"))
            force_main_toolbar_left_action(get_main_toolbar_item_id("layersediting"));

        return res;
    };
    item.enabling_callback = []()->bool { return wxGetApp().plater()->can_layers_editing(); };
    if (!m_main_toolbar.add_item(item))
        return false;

    return true;
}

//BBS: GUI refactor: GLToolbar
bool GLCanvas3D::_init_select_plate_toolbar()
{
    std::string path = resources_dir() + "/images/";
    IMToolbarItem* item = new IMToolbarItem();
    // ORCA add dark mode support and load images with 2x resolution to prevent blurry image on hi-dpi screens
    std::string    ext  = m_is_dark ? "_dark.svg" : ".svg";
    // EDGE: replacing the item (a colour mode change) frees the old one and its textures, and keeps
    // its selection.
    if (IMToolbarItem* old = m_sel_plate_toolbar.m_all_plates_stats_item; old != nullptr) {
        item->selected = old->selected;
        delete old;
        m_sel_plate_toolbar.m_all_plates_stats_item = nullptr;
    }
    bool result      = item->image_stats.load_from_svg_file(   path + "im_all_plates_stats"   + ext, false, false, false, 200);
    result = result && item->image_idle.load_from_svg_file(    path + "im_all_plates_idle"    + ext, false, false, false, 200);
    result = result && item->image_slicing.load_from_svg_file( path + "im_all_plates_slicing" + ext, false, false, false, 200);
    result = result && item->image_failed.load_from_svg_file(  path + "im_all_plates_failed"  + ext, false, false, false, 200);
    m_sel_plate_toolbar.m_all_plates_stats_item = item;

    return result;
}

void GLCanvas3D::_update_select_plate_toolbar_stats_item(bool force_selected) {
    PartPlateList& plate_list = wxGetApp().plater()->get_partplate_list();
    if (plate_list.get_nonempty_plate_list().size() > 1)
        m_sel_plate_toolbar.show_stats_item = true;
    else
        m_sel_plate_toolbar.show_stats_item = false;

    if (force_selected && m_sel_plate_toolbar.show_stats_item && m_sel_plate_toolbar.m_all_plates_stats_item)
        m_sel_plate_toolbar.m_all_plates_stats_item->selected = true;
}

bool GLCanvas3D::_update_imgui_select_plate_toolbar()
{
    bool result = true;
    if (!m_sel_plate_toolbar.is_enabled()) return false;
    // Edge: never while a frame is drawn (a dialog opened from a toolbar button runs the idle events there): the frame
    // still holds the items and their textures.
    if (is_frame_in_progress()) return false;

    PartPlateList& plate_list = wxGetApp().plater()->get_partplate_list();
    std::vector<PlateButtons::Button> plates;
    for (int i = 0; i < plate_list.get_plate_count(); i++) {
        const PartPlate* plate = plate_list.get_plate(i);
        plates.push_back({plate != nullptr ? plate->id().id : 0, plate != nullptr && plate->thumbnail_data.is_valid()});
    }
    // Edge: is_render_finish alone kept the list of the first frame until the Preview was left, so a plate that was added
    // or removed with the Preview open got no button, and the drawing met a list that was not the plates'.
    if (m_sel_plate_toolbar.is_render_finish && !m_sel_plate_toolbar.needs_rebuild && !PlateButtons::is_stale(m_sel_plate_toolbar.m_item_plates, plates))
        return false;
    // del_all_item() -> glDeleteTextures and generate_texture() -> glGenTextures; reached from
    // on_idle() and update_plate_thumbnails(), i.e. outside any render pass.
    if (!ensure_gl_ready()) return false;

    _update_select_plate_toolbar_stats_item();

    m_sel_plate_toolbar.del_all_item();
    m_sel_plate_toolbar.needs_rebuild = false;
    if (m_sel_plate_toolbar.is_render_finish)
        m_dirty = true;

    for (int i = 0; i < plate_list.get_plate_count(); i++) {
        IMToolbarItem* item = new IMToolbarItem();
        PartPlate* plate = plate_list.get_plate(i);
        if (plate && plate->thumbnail_data.is_valid()) {
            PartPlate* plate = plate_list.get_plate(i);
            item->image_data = plate->thumbnail_data.pixels;
            item->image_width = plate->thumbnail_data.width;
            item->image_height = plate->thumbnail_data.height;
            result = item->generate_texture();
        }
        m_sel_plate_toolbar.m_items.push_back(item);
    }
    m_sel_plate_toolbar.m_item_plates = std::move(plates);

    m_sel_plate_toolbar.is_display_scrollbar = false;
    return result;
}

//BBS: GUI refactor
//init the assemble view toolbar on the top
bool GLCanvas3D::_init_assemble_view_toolbar()
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": enter,  m_assemble_view_toolbar.is_enabled=" << m_assemble_view_toolbar.is_enabled() << "\n";
    if (!m_assemble_view_toolbar.is_enabled())
        return true;

    BackgroundTexture::Metadata background_data;
    background_data.filename = m_is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
    background_data.left = 16;
    background_data.top = 16;
    background_data.right = 16;
    background_data.bottom = 16;

    if (!m_assemble_view_toolbar.init(background_data))
    {
        // unable to init the toolbar texture, disable it
        m_assemble_view_toolbar.set_enabled(false);
        return true;
    }

    m_assemble_view_toolbar.set_layout_type(GLToolbar::Layout::Horizontal);
    //BBS: assemble toolbar is at the top and right, we don't need the rounded-corner effect at the left side and the top side
    m_assemble_view_toolbar.set_horizontal_orientation(GLToolbar::Layout::HO_Left);
    m_assemble_view_toolbar.set_vertical_orientation(GLToolbar::Layout::VO_Top);
    m_assemble_view_toolbar.set_border(4.0f);
    m_assemble_view_toolbar.set_separator_size(10);
    m_assemble_view_toolbar.set_gap_size(4);

    m_assemble_view_toolbar.del_all_item();

    GLToolbarItem::Data item;
    item.name = "assembly_view";
    item.icon_filename = m_is_dark ? "toolbar_assemble_dark.svg" : "toolbar_assemble.svg";
    item.tooltip = _utf8(L("Assembly View"));
    item.sprite_id = 1;
    item.left.toggable = false;
    item.left.action_callback = [this]() { if (m_canvas != nullptr) wxPostEvent(m_canvas, SimpleEvent(EVT_GLVIEWTOOLBAR_ASSEMBLE)); };
    item.left.render_callback = GLToolbarItem::Default_Render_Callback;
    item.visible = true;
    item.visibility_callback = []()->bool { return true; };
    item.enabling_callback = []()->bool {
        return wxGetApp().plater()->has_assmeble_view();
    };
    if (!m_assemble_view_toolbar.add_item(item))
        return false;

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": Finished Successfully\n";
    return true;
}

bool GLCanvas3D::_init_return_toolbar()
{
    if (!m_return_toolbar.is_enabled())
        return true;

    return m_return_toolbar.init();
}

bool GLCanvas3D::_init_separator_toolbar()
{
    if (!m_separator_toolbar.is_enabled())
        return true;

    BackgroundTexture::Metadata background_data;
    background_data.filename = m_is_dark ? "toolbar_background_dark.png" : "toolbar_background.png";
    background_data.left = 0;
    background_data.top = 0;
    background_data.right = 0;
    background_data.bottom = 0;

    if (!m_separator_toolbar.init(background_data))
    {
        // unable to init the toolbar texture, disable it
        m_separator_toolbar.set_enabled(false);
        return true;
    }

    m_separator_toolbar.set_layout_type(GLToolbar::Layout::Horizontal);
    //BBS: assemble toolbar is at the top and right, we don't need the rounded-corner effect at the left side and the top side
    m_separator_toolbar.set_horizontal_orientation(GLToolbar::Layout::HO_Left);
    m_separator_toolbar.set_vertical_orientation(GLToolbar::Layout::VO_Top);
    m_separator_toolbar.set_border(4.0f);

    m_separator_toolbar.del_all_item();

    GLToolbarItem::Data sperate_item;
    sperate_item.name = "start_seperator";
    sperate_item.icon_filename = "seperator.svg";
    sperate_item.sprite_id = 0;
    sperate_item.left.action_callback = []() {};
    sperate_item.visibility_callback = []()->bool { return true; };
    sperate_item.enabling_callback = []()->bool { return false; };
    if (!m_separator_toolbar.add_item(sperate_item))
        return false;

     return true;
}


// BBS
#if 0
bool GLCanvas3D::_init_view_toolbar()
{
    return wxGetApp().plater()->init_view_toolbar();
}
#endif

bool GLCanvas3D::_init_collapse_toolbar()
{
    return wxGetApp().plater()->init_collapse_toolbar();
}

bool GLCanvas3D::_set_current()
{
    return m_context != nullptr && m_canvas->SetCurrent(*m_context);
}

bool GLCanvas3D::_set_shown_canvas_current()
{
    // Called before GL work outside render(), where another library's GL context (e.g. WebKitGTK's)
    // can be current. Prefer the on-screen canvas so GTK hidden/unrealized SetCurrent does not fail,
    // and so a frame already in render() does not switch drawables. Canvases share one wxGLContext.
    // Fall back to this canvas (CLI / unit / shown-canvas SetCurrent failed).
    // Project strip P4: the Plater on screen (MainFrame's); wxGetApp().plater() may be a hidden project rendering its
    // slice thumbnails.
    Plater* plater = wxGetApp().mainframe != nullptr && wxGetApp().mainframe->plater() != nullptr ? wxGetApp().mainframe->plater() : wxGetApp().plater();
    if (plater != nullptr) {
        GLCanvas3D* shown = plater->get_current_canvas3D();
        if (shown != nullptr && shown != this && shown->_set_current())
            return true;
    }
    return _set_current();
}

void GLCanvas3D::_resize(unsigned int w, unsigned int h)
{
    if (m_canvas == nullptr && m_context == nullptr)
        return;

    const std::array<unsigned int, 2> new_size = { w, h };
    if (m_old_size == new_size)
        return;

    m_old_size = new_size;

    auto* imgui = wxGetApp().imgui();
    imgui->set_display_size(static_cast<float>(w), static_cast<float>(h));

    //BBS reduce render
    if (m_last_w == w && m_last_h == h) {
        return;
    }

    m_last_w = w;
    m_last_h = h;

    apply_imgui_scaling();

    this->request_extra_frame();

    // ensures that this canvas is current
    _set_current();
}

void GLCanvas3D::apply_imgui_scaling()
{
    if (m_canvas == nullptr)
        return;

    float font_size = wxGetApp().display_em_unit();

#ifdef _WIN32
    // On Windows, if manually scaled here, rendering issues can occur when the system's Display
    // scaling is greater than 300% as the font's size gets to be to large. So, use imgui font
    // scaling instead (see: ImGuiWrapper::init_font() and issue #3401)
    font_size *= (font_size > 30.0f) ? 1.0f : 1.5f;
#else
    font_size *= 1.5f;
#endif
    font_size = TextSize::imgui_font(font_size, TextSize::percent()); // Preferences > General > Text size

    auto* imgui = wxGetApp().imgui();
#if ENABLE_RETINA_GL
    imgui->set_scaling(font_size, 1.0f, m_retina_helper->get_scale_factor());
#else
    imgui->set_scaling(font_size, m_canvas->GetContentScaleFactor(), 1.0f);
#endif
}

BoundingBoxf3 GLCanvas3D::_max_bounding_box(bool include_gizmos, bool include_bed_model, bool include_plates) const
{
    BoundingBoxf3 bb = volumes_bounding_box();

    // The following is a workaround for gizmos not being taken in account when calculating the tight camera frustrum
    // A better solution would ask the gizmo manager for the bounding box of the current active gizmo, if any
    if (include_gizmos && m_gizmos.is_running())
    {
        BoundingBoxf3 sel_bb = m_selection.get_bounding_box();
        Vec3d sel_bb_center = sel_bb.center();
        Vec3d extend_by = sel_bb.max_size() * Vec3d::Ones();
        bb.merge(BoundingBoxf3(sel_bb_center - extend_by, sel_bb_center + extend_by));
    }

    bb.merge(include_bed_model ? m_bed.extended_bounding_box() : m_bed.build_volume().bounding_volume());
    if (include_plates) {
        bb.merge(wxGetApp().plater()->get_partplate_list().get_bounding_box());
    }

    if (!m_main_toolbar.is_enabled()) {
        const BoundingBoxf3& toolpath_bb = m_gcode_viewer.get_max_bounding_box();
        if (toolpath_bb.max_size() > 0.f)
            bb.merge(toolpath_bb);
        else
            bb.merge(m_gcode_viewer.get_shell_bounding_box());
    }

    if ((m_canvas_type == CanvasView3D) && (fff_print()->config().print_sequence == PrintSequence::ByObject)) {
        float height_to_lid, height_to_rod;
        wxGetApp().plater()->get_partplate_list().get_height_limits(height_to_lid, height_to_rod);
        bb.max.z() = std::max(bb.max.z(), (double)height_to_lid);
    }

    return bb;
}

void GLCanvas3D::_zoom_to_box(const BoundingBoxf3& box, double margin_factor)
{
    wxGetApp().plater()->get_camera().zoom_to_box(box, margin_factor);
    m_dirty = true;
}

void GLCanvas3D::_update_camera_zoom(double zoom)
{
    wxGetApp().plater()->get_camera().update_zoom(zoom);
    m_dirty = true;
}

void GLCanvas3D::_refresh_if_shown_on_screen()
{
    if (_is_shown_on_screen()) {
        const Size& cnv_size = get_canvas_size();
        _resize((unsigned int)cnv_size.get_width(), (unsigned int)cnv_size.get_height());

        // Because of performance problems on macOS, where PaintEvents are not delivered
        // frequently enough, we call render() here directly when we can.
        render();
    }
}

void GLCanvas3D::_apply_emboss_footprint_hover(bool gizmo_element_hovered)
{
    using namespace EmbossPicking;

    const GLGizmosManager::EType gizmo_type = m_gizmos.get_current_type();
    if (gizmo_type != GLGizmosManager::EType::Emboss && gizmo_type != GLGizmosManager::EType::Svg)
        return;
    // The tool's own grabbers (the rotation ring) keep the hover.
    if (gizmo_element_hovered)
        return;
    // Same rule as the hover itself: CTRL with a tool open hovers no volume.
    if (canvas_key_down(WXK_CONTROL))
        return;

    const Selection::IndicesList& selected = m_selection.get_volume_idxs();
    if (selected.size() != 1)
        return;
    const int edited_idx = (int)*selected.begin();
    if (edited_idx < 0 || edited_idx >= (int)m_volumes.volumes.size())
        return;
    const GLVolume* edited = m_volumes.volumes[edited_idx];
    if (edited == nullptr || !edited->is_active || edited->disabled)
        return;
    const ModelVolume* edited_mv = picking_model_volume(*edited, m_model);
    if (edited_mv == nullptr || !is_text_or_svg_volume(*edited_mv))
        return;
    // A lone text / SVG object moves with the ordinary object drag, which needs a press on the mesh
    // itself; only a part on an object gets the surface drag that the footprint starts.
    if (edited_mv->is_the_only_one_part())
        return;

    HoverOwner owner = HoverOwner::Nothing;
    const int hovered_idx = get_first_hover_volume_idx();
    if (hovered_idx == edited_idx)
        owner = HoverOwner::EditedVolume;
    else if (hovered_idx >= 0 && hovered_idx < (int)m_volumes.volumes.size()) {
        const GLVolume*    hovered    = m_volumes.volumes[hovered_idx];
        const ModelVolume* hovered_mv = picking_model_volume(*hovered, m_model);
        if (hovered->object_idx() != edited->object_idx() || hovered->instance_idx() != edited->instance_idx())
            owner = HoverOwner::OtherObject;
        else if (hovered_mv != nullptr && is_text_or_svg_volume(*hovered_mv))
            owner = HoverOwner::OtherTextOrSvg;
        else
            owner = HoverOwner::SameObjectPart;
    }
    if (owner == HoverOwner::EditedVolume || !footprint_takes_over(owner))
        return;

    // Screen footprint: the projected convex hull of the volume (its bounding box when it has no hull).
    std::vector<Vec3d> vertices;
    if (const TriangleMesh* hull = edited->convex_hull(); hull != nullptr && !hull->its.vertices.empty()) {
        vertices.reserve(hull->its.vertices.size());
        for (const Vec3f& vertex : hull->its.vertices)
            vertices.emplace_back(vertex.cast<double>());
    } else {
        const BoundingBoxf3& bb = edited->bounding_box();
        if (!bb.defined)
            return;
        for (int corner = 0; corner < 8; ++corner)
            vertices.emplace_back((corner & 1) ? bb.max.x() : bb.min.x(),
                                  (corner & 2) ? bb.max.y() : bb.min.y(),
                                  (corner & 4) ? bb.max.z() : bb.min.z());
    }

    const Camera&     camera          = wxGetApp().plater()->get_camera();
    const Transform3d world           = edited->world_matrix();
    const Vec3d       camera_position = camera.get_position();
    const Vec3d       camera_forward  = camera.get_dir_forward();
    for (Vec3d& vertex : vertices) {
        vertex = world * vertex;
        // A vertex behind a perspective camera folds the projection over; leave such views alone.
        if (camera.get_type() == Camera::EType::Perspective && (vertex - camera_position).dot(camera_forward) <= 0.)
            return;
    }
    const Polygon footprint = Geometry::convex_hull(CameraUtils::project(camera, vertices));
    const double  padding   = FOOTPRINT_PADDING_PX * get_canvas_size().get_scale_factor();
    if (!footprint_contains(footprint, m_mouse.position, padding))
        return;

    m_hover_volume_idxs.assign(1, edited_idx);
    if (!m_hover_plate_idxs.empty()) {
        m_hover_plate_idxs.clear();
        wxGetApp().plater()->get_partplate_list().reset_hover_id();
    }
}

void GLCanvas3D::_picking_pass()
{
    if (!m_picking_enabled || m_mouse.dragging || m_mouse.position == Vec2d(DBL_MAX, DBL_MAX) || m_gizmos.is_dragging()) {
#if ENABLE_RAYCAST_PICKING_DEBUG
        ImGuiWrapper& imgui = *wxGetApp().imgui();
        imgui.begin(std::string("Hit result"), ImGuiWindowFlags_AlwaysAutoResize);
        imgui.text("Picking disabled");
        imgui.end();
#endif // ENABLE_RAYCAST_PICKING_DEBUG
        return;
    }

    m_hover_volume_idxs.clear();
    m_hover_plate_idxs.clear();

    // Orca: ignore clipping plane if not applying
    GLGizmoBase *current_gizmo  = m_gizmos.get_current();
    const ClippingPlane clipping_plane = ((!current_gizmo || current_gizmo->apply_clipping_plane()) ? m_gizmos.get_clipping_plane() :
                                                                                                      ClippingPlane::ClipsNothing())
                                             .inverted_normal();
    const SceneRaycaster::HitResult hit = m_scene_raycaster.hit(m_mouse.position, wxGetApp().plater()->get_camera(), &clipping_plane);
    if (hit.is_valid()) {
        switch (hit.type)
        {
        case SceneRaycaster::EType::Volume:
        {
            if (0 <= hit.raycaster_id && hit.raycaster_id < (int)m_volumes.volumes.size()) {
                const GLVolume* volume = m_volumes.volumes[hit.raycaster_id];
                if (volume->is_active && !volume->disabled && (volume->composite_id.volume_id >= 0 || m_render_sla_auxiliaries)) {
                    // do not add the volume id if any gizmo is active and CTRL is pressed
                    if (m_gizmos.get_current_type() == GLGizmosManager::EType::Undefined || !canvas_key_down(WXK_CONTROL))
                        m_hover_volume_idxs.emplace_back(hit.raycaster_id);
                    m_gizmos.set_hover_id(-1);
                }
            }
            else
                assert(false);

            break;
        }
        case SceneRaycaster::EType::Gizmo:
        case SceneRaycaster::EType::FallbackGizmo:
        {
            const Size& cnv_size = get_canvas_size();
            const bool inside = 0 <= m_mouse.position.x() && m_mouse.position.x() < cnv_size.get_width() &&
                0 <= m_mouse.position.y() && m_mouse.position.y() < cnv_size.get_height();
            m_gizmos.set_hover_id(inside ? hit.raycaster_id : -1);
            break;
        }
        case SceneRaycaster::EType::Bed:
        {
            // BBS: add plate picking logic
            int plate_hover_id = hit.raycaster_id;
            if (plate_hover_id >= 0 && plate_hover_id < PartPlateList::MAX_PLATES_COUNT * PartPlate::GRABBER_COUNT) {
                wxGetApp().plater()->get_partplate_list().set_hover_id(plate_hover_id);
                m_hover_plate_idxs.emplace_back(plate_hover_id);
            } else {
                wxGetApp().plater()->get_partplate_list().reset_hover_id();
            }
            m_gizmos.set_hover_id(-1);
            break;
        }
        default:
        {
            assert(false);
            break;
        }
        }
    }
    else
        m_gizmos.set_hover_id(-1);

    _apply_emboss_footprint_hover(hit.is_valid() &&
        (hit.type == SceneRaycaster::EType::Gizmo || hit.type == SceneRaycaster::EType::FallbackGizmo));

    _update_volumes_hover_state();

#if ENABLE_RAYCAST_PICKING_DEBUG
    ImGuiWrapper& imgui = *wxGetApp().imgui();
    imgui.begin(std::string("Hit result"), ImGuiWindowFlags_AlwaysAutoResize);
    std::string object_type = "None";
    switch (hit.type)
    {
    case SceneRaycaster::EType::Bed:   { object_type = "Bed"; break; }
    case SceneRaycaster::EType::Gizmo: { object_type = "Gizmo element"; break; }
    case SceneRaycaster::EType::FallbackGizmo: { object_type = "Gizmo2 element"; break; }
    case SceneRaycaster::EType::Volume:
    {
        if (m_volumes.volumes[hit.raycaster_id]->is_wipe_tower)
            object_type = "Volume (Wipe tower)";
        else if (m_volumes.volumes[hit.raycaster_id]->volume_idx() == -int(slaposPad))
            object_type = "Volume (SLA pad)";
        else if (m_volumes.volumes[hit.raycaster_id]->volume_idx() == -int(slaposSupportTree))
            object_type = "Volume (SLA supports)";
        else if (m_volumes.volumes[hit.raycaster_id]->is_modifier)
            object_type = "Volume (Modifier)";
        else
            object_type = "Volume (Part)";
        break;
    }
    default: { break; }
    }

    auto add_strings_row_to_table = [&imgui](const std::string& col_1, const ImVec4& col_1_color, const std::string& col_2, const ImVec4& col_2_color,
        const std::string& col_3 = "", const ImVec4& col_3_color = ImGui::GetStyleColorVec4(ImGuiCol_Text)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        imgui.text_colored(col_1_color, col_1.c_str());
        ImGui::TableSetColumnIndex(1);
        imgui.text_colored(col_2_color, col_2.c_str());
        if (!col_3.empty()) {
            ImGui::TableSetColumnIndex(2);
            imgui.text_colored(col_3_color, col_3.c_str());
        }
    };

    char buf[1024];
    if (hit.type != SceneRaycaster::EType::None) {
        if (ImGui::BeginTable("Hit", 2)) {
            add_strings_row_to_table("Object ID", ImGuiWrapper::COL_ORANGE_LIGHT, std::to_string(hit.raycaster_id), ImGui::GetStyleColorVec4(ImGuiCol_Text));
            add_strings_row_to_table("Type", ImGuiWrapper::COL_ORANGE_LIGHT, object_type, ImGui::GetStyleColorVec4(ImGuiCol_Text));
            sprintf(buf, "%.3f, %.3f, %.3f", hit.position.x(), hit.position.y(), hit.position.z());
            add_strings_row_to_table("Position", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
            sprintf(buf, "%.3f, %.3f, %.3f", hit.normal.x(), hit.normal.y(), hit.normal.z());
            add_strings_row_to_table("Normal", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
            ImGui::EndTable();
        }
    }
    else
        imgui.text("NO HIT");

    ImGui::Separator();
    imgui.text("Registered for picking:");
    if (ImGui::BeginTable("Raycasters", 2)) {
        sprintf(buf, "%d (%d)", (int)m_scene_raycaster.beds_count(), (int)m_scene_raycaster.active_beds_count());
        add_strings_row_to_table("Beds", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
        sprintf(buf, "%d (%d)", (int)m_scene_raycaster.volumes_count(), (int)m_scene_raycaster.active_volumes_count());
        add_strings_row_to_table("Volumes", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
        sprintf(buf, "%d (%d)", (int)m_scene_raycaster.gizmos_count(), (int)m_scene_raycaster.active_gizmos_count());
        add_strings_row_to_table("Gizmo elements", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
        sprintf(buf, "%d (%d)", (int)m_scene_raycaster.fallback_gizmos_count(), (int)m_scene_raycaster.active_fallback_gizmos_count());
        add_strings_row_to_table("Gizmo2 elements", ImGuiWrapper::COL_ORANGE_LIGHT, std::string(buf), ImGui::GetStyleColorVec4(ImGuiCol_Text));
        ImGui::EndTable();
    }

    std::vector<std::shared_ptr<SceneRaycasterItem>>* gizmo_raycasters = m_scene_raycaster.get_raycasters(SceneRaycaster::EType::Gizmo);
    if (gizmo_raycasters != nullptr && !gizmo_raycasters->empty()) {
        ImGui::Separator();
        imgui.text("Gizmo raycasters IDs:");
        if (ImGui::BeginTable("GizmoRaycasters", 3)) {
            for (size_t i = 0; i < gizmo_raycasters->size(); ++i) {
                add_strings_row_to_table(std::to_string(i), ImGuiWrapper::COL_ORANGE_LIGHT,
                    std::to_string(SceneRaycaster::decode_id(SceneRaycaster::EType::Gizmo, (*gizmo_raycasters)[i]->get_id())), ImGui::GetStyleColorVec4(ImGuiCol_Text),
                    to_string(Geometry::Transformation((*gizmo_raycasters)[i]->get_transform()).get_offset()), ImGui::GetStyleColorVec4(ImGuiCol_Text));
            }
            ImGui::EndTable();
        }
    }

    std::vector<std::shared_ptr<SceneRaycasterItem>>* gizmo2_raycasters = m_scene_raycaster.get_raycasters(SceneRaycaster::EType::FallbackGizmo);
    if (gizmo2_raycasters != nullptr && !gizmo2_raycasters->empty()) {
        ImGui::Separator();
        imgui.text("Gizmo2 raycasters IDs:");
        if (ImGui::BeginTable("Gizmo2Raycasters", 3)) {
            for (size_t i = 0; i < gizmo2_raycasters->size(); ++i) {
                add_strings_row_to_table(std::to_string(i), ImGuiWrapper::COL_ORANGE_LIGHT,
                    std::to_string(SceneRaycaster::decode_id(SceneRaycaster::EType::FallbackGizmo, (*gizmo2_raycasters)[i]->get_id())), ImGui::GetStyleColorVec4(ImGuiCol_Text),
                    to_string(Geometry::Transformation((*gizmo2_raycasters)[i]->get_transform()).get_offset()), ImGui::GetStyleColorVec4(ImGuiCol_Text));
            }
            ImGui::EndTable();
        }
    }

    imgui.end();
#endif // ENABLE_RAYCAST_PICKING_DEBUG
}

void GLCanvas3D::_rectangular_selection_picking_pass()
{
    m_gizmos.set_hover_id(-1);

    std::set<int> idxs;

    if (m_picking_enabled) {
        const size_t width  = std::max<size_t>(m_rectangle_selection.get_width(), 1);
        const size_t height = std::max<size_t>(m_rectangle_selection.get_height(), 1);

        const OpenGLManager::EFramebufferType framebuffers_type = OpenGLManager::get_framebuffers_type();
        bool use_framebuffer = framebuffers_type != OpenGLManager::EFramebufferType::Unknown;

        GLuint render_fbo = 0;
        GLuint render_tex = 0;
        GLuint render_depth = 0;
        if (use_framebuffer) {
            // setup a framebuffer which covers only the selection rectangle
            if (framebuffers_type == OpenGLManager::EFramebufferType::Arb) {
                glsafe(::glGenFramebuffers(1, &render_fbo));
                glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));
            }
            else {
                glsafe(::glGenFramebuffers(1, &render_fbo));
                glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, render_fbo));
            }
            glsafe(::glGenTextures(1, &render_tex));
            glsafe(::glBindTexture(GL_TEXTURE_2D, render_tex));
            glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
            if (framebuffers_type == OpenGLManager::EFramebufferType::Arb) {
                glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
                glsafe(::glGenRenderbuffers(1, &render_depth));
                glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
                glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height));
                glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));
            }
            else {
                glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, render_tex, 0));
                glsafe(::glGenRenderbuffers(1, &render_depth));
                glsafe(::glBindRenderbuffer(GL_RENDERBUFFER, render_depth));
                glsafe(::glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height));
                glsafe(::glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, render_depth));
            }
            const GLenum drawBufs[] = { GL_COLOR_ATTACHMENT0 };
            glsafe(::glDrawBuffers(1, drawBufs));
            if (framebuffers_type == OpenGLManager::EFramebufferType::Arb) {
                if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    use_framebuffer = false;
            }
            else {
                if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    use_framebuffer = false;
            }
        }

        if (m_multisample_allowed)
        	// This flag is often ignored by NVIDIA drivers if rendering into a screen buffer.
            glsafe(::glDisable(GL_MULTISAMPLE));

        glsafe(::glDisable(GL_BLEND));
        glsafe(::glEnable(GL_DEPTH_TEST));

        glsafe(::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT));

        Camera& main_camera = wxGetApp().plater()->get_camera();
        Camera framebuffer_camera;
        Camera* camera = &main_camera;
        if (use_framebuffer) {
            // setup a camera which covers only the selection rectangle
            const std::array<int, 4>& viewport = camera->get_viewport();
            const double near_left   = camera->get_near_left();
            const double near_bottom = camera->get_near_bottom();
            const double near_width  = camera->get_near_width();
            const double near_height = camera->get_near_height();

            const double ratio_x = near_width / double(viewport[2]);
            const double ratio_y = near_height / double(viewport[3]);

            const double rect_near_left   = near_left + double(m_rectangle_selection.get_left()) * ratio_x;
            const double rect_near_bottom = near_bottom + (double(viewport[3]) - double(m_rectangle_selection.get_bottom())) * ratio_y;
            double rect_near_right = near_left + double(m_rectangle_selection.get_right()) * ratio_x;
            double rect_near_top   = near_bottom + (double(viewport[3]) - double(m_rectangle_selection.get_top())) * ratio_y;

            if (rect_near_left == rect_near_right)
                rect_near_right = rect_near_left + ratio_x;
            if (rect_near_bottom == rect_near_top)
                rect_near_top = rect_near_bottom + ratio_y;

            framebuffer_camera.look_at(camera->get_position(), camera->get_target(), camera->get_dir_up());
            framebuffer_camera.set_type(camera->get_type());
            framebuffer_camera.apply_projection(rect_near_left, rect_near_right, rect_near_bottom, rect_near_top, camera->get_near_z(), camera->get_far_z());
            framebuffer_camera.set_viewport(0, 0, width, height);
            framebuffer_camera.apply_viewport();
            camera = &framebuffer_camera;
        }

        _render_volumes_for_picking(*camera);
        //BBS: remove the bed picking logic
        //_render_bed_for_picking(!wxGetApp().plater()->get_camera().is_looking_downward());

        if (m_multisample_allowed)
            glsafe(::glEnable(GL_MULTISAMPLE));

        const size_t px_count = width * height;

        const size_t left = use_framebuffer ? 0 : (size_t)m_rectangle_selection.get_left();
        const size_t top  = use_framebuffer ? 0 : (size_t)get_canvas_size().get_height() - (size_t)m_rectangle_selection.get_top();
#define USE_PARALLEL 1
#if USE_PARALLEL
            struct Pixel
            {
                std::array<GLubyte, 4> data;
            	// Only non-interpolated colors are valid, those have their lowest three bits zeroed.
                bool valid() const { return picking_checksum_alpha_channel(data[0], data[1], data[2]) == data[3]; }
                // we reserve color = (0,0,0) for occluders (as the printbed)
                // volumes' id are shifted by 1
                // see: _render_volumes_for_picking()
                //BBS: remove the bed picking logic
                int id() const { return data[0] + (data[1] << 8) + (data[2] << 16); }
                //int id() const { return data[0] + (data[1] << 8) + (data[2] << 16) - 1; }
            };

            std::vector<Pixel> frame(px_count);
            glsafe(::glReadPixels(left, top, width, height, GL_RGBA, GL_UNSIGNED_BYTE, (void*)frame.data()));

            tbb::spin_mutex mutex;
            tbb::parallel_for(tbb::blocked_range<size_t>(0, frame.size(), (size_t)width),
                [this, &frame, &idxs, &mutex](const tbb::blocked_range<size_t>& range) {
                for (size_t i = range.begin(); i < range.end(); ++i)
                	if (frame[i].valid()) {
                    	int volume_id = frame[i].id();
                    	if (0 <= volume_id && volume_id < (int)m_volumes.volumes.size()) {
                        	mutex.lock();
                        	idxs.insert(volume_id);
                        	mutex.unlock();
                    	}
                	}
            });
#else
            std::vector<GLubyte> frame(4 * px_count);
            glsafe(::glReadPixels(left, top, width, height, GL_RGBA, GL_UNSIGNED_BYTE, (void*)frame.data()));

            for (int i = 0; i < px_count; ++i)
            {
                int px_id = 4 * i;
                int volume_id = frame[px_id] + (frame[px_id + 1] << 8) + (frame[px_id + 2] << 16);
                if (0 <= volume_id && volume_id < (int)m_volumes.volumes.size())
                    idxs.insert(volume_id);
            }
#endif // USE_PARALLEL
            if (camera != &main_camera)
                main_camera.apply_viewport();

            if (framebuffers_type == OpenGLManager::EFramebufferType::Arb) {
                glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
                if (render_depth != 0)
                    glsafe(::glDeleteRenderbuffers(1, &render_depth));
                if (render_fbo != 0)
                    glsafe(::glDeleteFramebuffers(1, &render_fbo));
            }
            else if (framebuffers_type == OpenGLManager::EFramebufferType::Ext) {
                glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, 0));
                if (render_depth != 0)
                    glsafe(::glDeleteRenderbuffers(1, &render_depth));
                if (render_fbo != 0)
                    glsafe(::glDeleteFramebuffers(1, &render_fbo));
            }

            if (render_tex != 0)
                glsafe(::glDeleteTextures(1, &render_tex));
    }

    m_hover_volume_idxs.assign(idxs.begin(), idxs.end());
    _update_volumes_hover_state();
}

// Orca #13704: realistic view --------------------------------------------------------------------

// Orca #14702 uses unit 4 for the shadow map; here 3 and 4 hold the cut gizmo's curved sheet and
// drawn field, and two sampler types on one unit invalidate the program on macOS. Parked on 5 in
// GLShadersManager::init for gouraud and phong.
static constexpr int SHADOW_MAP_TEXTURE_UNIT = 5;
// Realistic view environment map. Units 3 and 4 are the cut gizmo, 5 the shadow map.
static constexpr int REALISTIC_ENV_MAP_TEXTURE_UNIT = 6;

RealisticRenderSettings GLCanvas3D::_render_settings() const
{
    if (m_render_settings_override)
        return *m_render_settings_override;
    const AppConfig* cfg = wxGetApp().app_config;
    return cfg != nullptr ? RealisticRenderSettings::from_app_config(*cfg) : RealisticRenderSettings();
}

bool GLCanvas3D::_is_realistic_view_enabled() const
{
    // Orca #17317: the realistic view stays on while the seam, support or fuzzy skin painting gizmo
    // is open. (Orca used to switch it off in the app config for the duration; Edge only skipped it
    // in this check, so the setting was never rewritten. Neither is done any more.)
    return _render_settings().realistic;
}

bool GLCanvas3D::_is_realistic_shadows_enabled() const
{
    return (m_canvas_type == ECanvasType::CanvasView3D || m_canvas_type == ECanvasType::CanvasShowcase) && _is_realistic_view_enabled() &&
           _render_settings().shadows && !m_volumes.empty();
}

void GLCanvas3D::_set_key_light_uniforms(GLShaderProgram& shader, const RealisticRenderSettings& settings, const Transform3d& view_matrix)
{
    shader.set_uniform("use_custom_key_light", settings.world_light);
    if (!settings.world_light)
        return;
    Vec3d dir(settings.world_light_dir[0], settings.world_light_dir[1], settings.world_light_dir[2]);
    if (dir.squaredNorm() < 1e-12)
        dir = Vec3d::UnitZ();
    const Vec3d eye_dir = (view_matrix.matrix().block<3, 3>(0, 0) * dir.normalized()).normalized();
    shader.set_uniform("custom_key_light_dir", eye_dir);
}

bool GLCanvas3D::_is_ssao_enabled() const
{
    return _is_realistic_view_enabled() && _render_settings().ssao;
}

// Copies the finished scene's colour and depth out of the bound framebuffer (the back buffer, or the
// Showcase export's resolved, single-sample one) and draws the colour back
// darkened where the depth says a surface sits in a crease. Shader and normals as Orca #15809 has
// them (see ssao.fs); the full-screen quad is m_background with background.vs, as for FXAA.
void GLCanvas3D::_render_ssao_pass(unsigned int width, unsigned int height)
{
    if (width == 0 || height == 0 || !m_background.is_initialized())
        return;

    GLShaderProgram* shader = wxGetApp().get_shader("ssao");
    if (shader == nullptr)
        return;

    if (m_ssao_color_texture_id == 0) {
        glsafe(::glGenTextures(1, &m_ssao_color_texture_id));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_ssao_color_texture_id));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        m_ssao_texture_size = { { 0, 0 } };
    }
    if (m_ssao_depth_texture_id == 0) {
        glsafe(::glGenTextures(1, &m_ssao_depth_texture_id));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_ssao_depth_texture_id));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        m_ssao_texture_size = { { 0, 0 } };
    }

    glsafe(::glActiveTexture(GL_TEXTURE0));
    if (m_ssao_texture_size[0] != width || m_ssao_texture_size[1] != height) {
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_ssao_color_texture_id));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_ssao_depth_texture_id));
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, width, height, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr));
        m_ssao_texture_size = { { width, height } };
    }

    glsafe(::glBindTexture(GL_TEXTURE_2D, m_ssao_color_texture_id));
    glsafe(::glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_ssao_depth_texture_id));
    glsafe(::glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));

    const Camera& camera = wxGetApp().plater()->get_camera();

    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDisable(GL_BLEND));

    shader->start_using();
    shader->set_uniform("color_texture", 0);
    shader->set_uniform("depth_texture", 1);
    shader->set_uniform("inv_tex_size", Vec2f(1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height)));
    shader->set_uniform("z_far", static_cast<float>(camera.get_far_z()));
    // The shader reconstructs the surface normal from the depth buffer, there being no normal
    // target to read: it unprojects a pixel back into view space, then measures the result
    // against world +Z expressed in view space to tell a top surface from a wall.
    const Matrix4d inv_projection_matrix = camera.get_projection_matrix().matrix().inverse();
    shader->set_uniform("inv_projection_matrix", inv_projection_matrix);
    const Vec3d up_view = (camera.get_view_matrix().matrix().block<3, 3>(0, 0) * Vec3d::UnitZ()).normalized();
    shader->set_uniform("up_view", up_view);
    // Showcase: a supersampled export widens the kernel, a transparent one keeps its alpha. The
    // preferences give 1 and false, which is what the shader did before these existed.
    const RealisticRenderSettings render_settings = _render_settings();
    shader->set_uniform("radius_scale", render_settings.ssao_radius_scale);
    shader->set_uniform("keep_alpha", render_settings.ssao_keep_alpha);

    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_ssao_color_texture_id));
    glsafe(::glActiveTexture(GL_TEXTURE1));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_ssao_depth_texture_id));
    m_background.render();
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
    shader->stop_using();

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
}

// Orca #14702: builds the light-space depth shadow map (object-on-object and self shadows, sampled
// by gouraud and phong) and casts it onto the build plate. Realistic view with shadows only.
void GLCanvas3D::_render_shadows(const Transform3d& view_matrix, const Transform3d& projection_matrix)
{
    if (!_is_realistic_shadows_enabled())
        return;

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return;

    const RealisticRenderSettings render_settings = _render_settings();

    if (OpenGLManager::get_framebuffers_type() == OpenGLManager::EFramebufferType::Arb) {

        // Light direction (same as used in shading and plate shading): the camera's headlight, or
        // a light fixed in the world (Showcase, D14), which keeps the shadows still while orbiting.
        Vec3d dir_to_light;
        if (render_settings.world_light) {
            dir_to_light = Vec3d(render_settings.world_light_dir[0], render_settings.world_light_dir[1], render_settings.world_light_dir[2]);
            if (dir_to_light.squaredNorm() < 1e-12)
                dir_to_light = Vec3d::UnitZ();
            dir_to_light.normalize();
        } else {
            const Vec3d light_dir_eye = Vec3d(-0.4574957, 0.4574957, 0.7624929).normalized();
            const Matrix3d view_rot = view_matrix.matrix().block<3, 3>(0, 0);
            dir_to_light = (view_rot.transpose() * light_dir_eye).normalized();
        }

        // Bounding box of the printable objects (the shadow casters).
        BoundingBoxf3 obj_bb;
        for (const GLVolume* volume : m_volumes.volumes) {
            if (volume == nullptr || !volume->is_active || !volume->printable || volume->is_modifier || volume->is_wipe_tower)
                continue;
            obj_bb.merge(volume->transformed_bounding_box());
        }
        if (!obj_bb.defined)
            return; // no objects to cast shadows

        // Orthographic light-space basis (z points toward the light).
        const Vec3d up     = (std::abs(dir_to_light.z()) > 0.99) ? Vec3d::UnitY() : Vec3d::UnitZ();
        const Vec3d z_axis = dir_to_light;
        const Vec3d x_axis = up.cross(z_axis).normalized();
        const Vec3d y_axis = z_axis.cross(x_axis).normalized();

        // Fit the frustum to the object AABB *and* the object's shadow projected onto the plate
        // (clamped to the plate footprint). This keeps the map tight/high-res for short shadows
        // while still covering long shadows at grazing light angles.
        const Vec3d ray_dir = -dir_to_light; // direction the shadow travels
        // The Showcase floor replaces the plate as the area shadows are clamped to.
        const BoundingBoxf3 plate_bb = render_settings.has_fit_box() ?
            BoundingBoxf3(Vec3d(render_settings.fit_min[0], render_settings.fit_min[1], render_settings.fit_min[2]),
                          Vec3d(render_settings.fit_max[0], render_settings.fit_max[1], render_settings.fit_max[2])) :
            (m_bed.build_volume().valid() ? m_bed.build_volume().bounding_volume() : obj_bb);

        Vec3d lmin(DBL_MAX, DBL_MAX, DBL_MAX);
        Vec3d lmax(-DBL_MAX, -DBL_MAX, -DBL_MAX);
        auto enclose = [&](const Vec3d& p) {
            const Vec3d lp(x_axis.dot(p), y_axis.dot(p), z_axis.dot(p));
            lmin = lmin.cwiseMin(lp);
            lmax = lmax.cwiseMax(lp);
        };
        for (int i = 0; i < 8; ++i) {
            const Vec3d corner((i & 1) ? obj_bb.max.x() : obj_bb.min.x(),
                               (i & 2) ? obj_bb.max.y() : obj_bb.min.y(),
                               (i & 4) ? obj_bb.max.z() : obj_bb.min.z());
            enclose(corner);
            // Where this corner's shadow lands on z = 0, clamped to the plate so a grazing angle
            // (t -> infinity) stays bounded.
            if (ray_dir.z() < -1e-6) {
                const double t = -corner.z() / ray_dir.z();
                Vec3d s = corner + t * ray_dir;
                s.x() = std::min(std::max(s.x(), plate_bb.min.x()), plate_bb.max.x());
                s.y() = std::min(std::max(s.y(), plate_bb.min.y()), plate_bb.max.y());
                s.z() = 0.0;
                enclose(s);
            }
        }

        // Light "camera" placed just past the nearest enclosed point, looking toward the scene.
        const double range  = lmax.z() - lmin.z();
        const double margin = std::max(1.0, 0.05 * range);
        const double cx     = 0.5 * (lmin.x() + lmax.x());
        const double cy     = 0.5 * (lmin.y() + lmax.y());
        const Vec3d  eye    = x_axis * cx + y_axis * cy + z_axis * (lmax.z() + margin);

        Matrix4d light_view = Matrix4d::Identity();
        light_view.block<1, 3>(0, 0) = x_axis.transpose();
        light_view.block<1, 3>(1, 0) = y_axis.transpose();
        light_view.block<1, 3>(2, 0) = z_axis.transpose();
        light_view(0, 3) = -x_axis.dot(eye);
        light_view(1, 3) = -y_axis.dot(eye);
        light_view(2, 3) = -z_axis.dot(eye);

        // Ortho fit to the light-space extent (symmetric in X/Y around cx,cy; +2% edge padding).
        const double halfx  = std::max(0.5 * (lmax.x() - lmin.x()), 1.0) * 1.02;
        const double halfy  = std::max(0.5 * (lmax.y() - lmin.y()), 1.0) * 1.02;
        const double near_z = margin * 0.5;
        const double far_z  = range + margin * 1.5;
        Matrix4d light_proj = Matrix4d::Identity();
        light_proj(0, 0) = 1.0 / halfx;
        light_proj(1, 1) = 1.0 / halfy;
        light_proj(2, 2) = -2.0 / (far_z - near_z);
        light_proj(2, 3) = -(far_z + near_z) / (far_z - near_z);

        m_shadow_light_vp = Transform3d(light_proj * light_view);

        // Create / resize the depth texture and FBO (2048 for the editing views, larger for exports)
        const unsigned int size = std::max(256u, render_settings.shadow_map_size);
        if (m_shadow_map_texture_id == 0) {
            glsafe(::glGenTextures(1, &m_shadow_map_texture_id));
            glsafe(::glBindTexture(GL_TEXTURE_2D, m_shadow_map_texture_id));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER));
            glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER));
            const float border[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            glsafe(::glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border));
            m_shadow_map_size = 0;
        }
        if (m_shadow_map_size != size) {
            glsafe(::glBindTexture(GL_TEXTURE_2D, m_shadow_map_texture_id));
            glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, size, size, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr));
            m_shadow_map_size = size;
        }
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        if (m_shadow_map_fbo == 0)
            glsafe(::glGenFramebuffers(1, &m_shadow_map_fbo));

        // Save OpenGL state that we will modify
        GLint prev_viewport[4] = { 0, 0, 0, 0 };
        glsafe(::glGetIntegerv(GL_VIEWPORT, prev_viewport));
        GLint prev_fbo = 0;
        glsafe(::glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo));
        GLboolean prev_color_mask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
        glsafe(::glGetBooleanv(GL_COLOR_WRITEMASK, prev_color_mask));
        const GLboolean prev_cull = ::glIsEnabled(GL_CULL_FACE);
        GLint prev_depth_func = GL_LESS;
        glsafe(::glGetIntegerv(GL_DEPTH_FUNC, &prev_depth_func));
        GLboolean prev_depth_mask = GL_TRUE;
        glsafe(::glGetBooleanv(GL_DEPTH_WRITEMASK, &prev_depth_mask));
        glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, m_shadow_map_fbo));
        glsafe(::glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, m_shadow_map_texture_id, 0));
        glsafe(::glDrawBuffer(GL_NONE));
        glsafe(::glReadBuffer(GL_NONE));

        if (::glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo)));
            m_shadow_map_valid = false;
        } else {
            glsafe(::glViewport(0, 0, size, size));
            glsafe(::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE));
            glsafe(::glEnable(GL_DEPTH_TEST));
            glsafe(::glDepthMask(GL_TRUE));
            glsafe(::glDepthFunc(GL_LESS));
            glsafe(::glClear(GL_DEPTH_BUFFER_BIT));
            glsafe(::glEnable(GL_POLYGON_OFFSET_FILL));
            glsafe(::glPolygonOffset(4.0f, 4.0f));
            glsafe(::glDisable(GL_CULL_FACE));

            // Showcase S5: during a layer build-up only what is laid casts a shadow.
            GLShaderProgram* caster = shader;
            bool             caster_clipped = false;
            if (render_settings.has_clip_top()) {
                if (GLShaderProgram* clip = wxGetApp().get_shader("showcase_shadow_clip"); clip != nullptr)
                    caster = clip;
            }
            // Orca #16942: clipped as _render_objects() clips the volumes, so a part cut away by
            // the cut gizmo (or outside the SLA z range) casts no shadow.
            if (caster == shader) {
                if (GLShaderProgram* clip = wxGetApp().get_shader("flat_clip"); clip != nullptr) {
                    caster         = clip;
                    caster_clipped = true;
                }
            }
            caster->start_using();
            caster->set_uniform("projection_matrix", Transform3d(light_proj));
            if (caster_clipped) {
                GLGizmoBase* current_gizmo = m_gizmos.get_current();
                const ClippingPlane clipping_plane = (!current_gizmo || current_gizmo->apply_clipping_plane()) ? m_gizmos.get_clipping_plane() :
                                                                                                                 ClippingPlane::ClipsNothing();
                caster->set_uniform("clipping_plane", clipping_plane.get_data());
                if (m_use_clipping_planes)
                    caster->set_uniform("z_range", std::array<float, 2>{ float(-m_clipping_planes[0].get_data()[3]), float(m_clipping_planes[1].get_data()[3]) });
                else
                    caster->set_uniform("z_range", std::array<float, 2>{ -FLT_MAX, FLT_MAX });
            } else if (caster != shader)
                caster->set_uniform("clip_z", float(render_settings.clip_top));
            for (GLVolume* volume : m_volumes.volumes) {
                if (volume == nullptr || !volume->is_active || !volume->printable || volume->is_modifier || volume->is_wipe_tower)
                    continue;
                caster->set_uniform("view_model_matrix", Transform3d(Transform3d(light_view) * volume->world_matrix()));
                if (caster != shader) {
                    caster->set_uniform("volume_world_matrix", volume->world_matrix());
                    if (!caster_clipped)
                        caster->set_uniform("world_normal_matrix", Matrix3d(Matrix3d::Identity()));
                }
                volume->model.render();
            }
            caster->stop_using();

            // Restore state
            glsafe(::glDisable(GL_POLYGON_OFFSET_FILL));
            glsafe(::glColorMask(prev_color_mask[0], prev_color_mask[1], prev_color_mask[2], prev_color_mask[3]));
            if (prev_cull)
                glsafe(::glEnable(GL_CULL_FACE));
            else
                glsafe(::glDisable(GL_CULL_FACE));
            glsafe(::glDepthFunc(prev_depth_func));
            glsafe(::glDepthMask(prev_depth_mask));
            glsafe(::glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo)));
            glsafe(::glViewport(prev_viewport[0], prev_viewport[1], prev_viewport[2], prev_viewport[3]));

            m_shadow_map_valid = true;
        }
    } else {
        m_shadow_map_valid = false;
    }

    // Unified plate shadow: draw the build-plate footprint and darken it wherever the same depth
    // shadow map (built above) says the light is occluded. This replaces #13704's planar stencil
    // projection so plate, object and self shadows all come from one technique.
    if (!m_shadow_map_valid || !render_settings.plate_shadow)
        return;

    GLShaderProgram* plate_shader = wxGetApp().get_shader("printbed_shadow");
    if (plate_shader == nullptr)
        return;

    if (const BuildVolume& build_volume = m_bed.build_volume(); build_volume.valid()) {
        const std::string mask_key = build_volume.type() == BuildVolume_Type::Rectangle
            ? (boost::format("rect|%1$.5f|%2$.5f|%3$.5f|%4$.5f")
                % build_volume.bounding_volume().min.x()
                % build_volume.bounding_volume().min.y()
                % build_volume.bounding_volume().max.x()
                % build_volume.bounding_volume().max.y()).str()
            : (build_volume.type() == BuildVolume_Type::Circle
                ? (boost::format("circle|%1$.5f|%2$.5f|%3$.5f")
                    % unscaled<double>(build_volume.circle().center.x())
                    % unscaled<double>(build_volume.circle().center.y())
                    % unscaled<double>(build_volume.circle().radius)).str()
                : std::string("invalid"));

        if (mask_key != m_plate_shadow_mask_key) {
            m_plate_shadow_mask.reset();
            m_plate_shadow_mask_key = mask_key;

            GLModel::Geometry mask;
            mask.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };

            if (build_volume.type() == BuildVolume_Type::Rectangle) {
                const BoundingBox3Base<Vec3d> bb = build_volume.bounding_volume();
                mask.reserve_vertices(4);
                mask.reserve_indices(6);
                mask.add_vertex(Vec3f((float)bb.min.x(), (float)bb.min.y(), 0.0f));
                mask.add_vertex(Vec3f((float)bb.max.x(), (float)bb.min.y(), 0.0f));
                mask.add_vertex(Vec3f((float)bb.max.x(), (float)bb.max.y(), 0.0f));
                mask.add_vertex(Vec3f((float)bb.min.x(), (float)bb.max.y(), 0.0f));
                mask.add_triangle(0, 1, 2);
                mask.add_triangle(0, 2, 3);
            }
            else if (build_volume.type() == BuildVolume_Type::Circle) {
                const Vec2f c = Vec2f(unscaled<float>(build_volume.circle().center.x()), unscaled<float>(build_volume.circle().center.y()));
                const float r = unscaled<float>(build_volume.circle().radius);
                const int segments = 64;
                mask.reserve_vertices(segments + 1);
                mask.reserve_indices(segments * 3);
                mask.add_vertex(Vec3f(c.x(), c.y(), 0.0f));
                for (int i = 0; i < segments; ++i) {
                    const float a = (2.0f * float(PI) * float(i)) / float(segments);
                    mask.add_vertex(Vec3f(c.x() + r * std::cos(a), c.y() + r * std::sin(a), 0.0f));
                }
                for (int i = 0; i < segments; ++i) {
                    const unsigned int i1 = 1 + i;
                    const unsigned int i2 = 1 + ((i + 1) % segments);
                    mask.add_triangle(0, i1, i2);
                }
            }

            if (mask.vertices_count() > 0 && mask.indices_count() > 0)
                m_plate_shadow_mask.init_from(std::move(mask));
        }

        if (m_plate_shadow_mask.is_initialized()) {
            // Blend the shadow over the already-drawn plate. Depth test keeps it behind anything
            // already in front; depth writes are off, and a small negative polygon offset lifts it
            // just above the bed to avoid z-fighting.
            GLboolean prev_depth_mask = GL_TRUE;
            glsafe(::glGetBooleanv(GL_DEPTH_WRITEMASK, &prev_depth_mask));
            GLint prev_depth_func = GL_LESS;
            glsafe(::glGetIntegerv(GL_DEPTH_FUNC, &prev_depth_func));

            glsafe(::glEnable(GL_DEPTH_TEST));
            glsafe(::glDepthMask(GL_FALSE));
            glsafe(::glDepthFunc(GL_LEQUAL));
            glsafe(::glEnable(GL_BLEND));
            glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
            glsafe(::glEnable(GL_POLYGON_OFFSET_FILL));
            glsafe(::glPolygonOffset(-1.0f, -1.0f));

            glsafe(::glActiveTexture(GL_TEXTURE0 + SHADOW_MAP_TEXTURE_UNIT));
            glsafe(::glBindTexture(GL_TEXTURE_2D, m_shadow_map_texture_id));
            glsafe(::glActiveTexture(GL_TEXTURE0));

            plate_shader->start_using();
            plate_shader->set_uniform("view_model_matrix", view_matrix);
            plate_shader->set_uniform("projection_matrix", projection_matrix);
            plate_shader->set_uniform("shadow_map", SHADOW_MAP_TEXTURE_UNIT);
            plate_shader->set_uniform("shadow_light_vp", m_shadow_light_vp);
            plate_shader->set_uniform("shadow_intensity", render_settings.shadow_intensity);
            plate_shader->set_uniform("shadow_map_texel", 1.0f / static_cast<float>(m_shadow_map_size));
            m_plate_shadow_mask.render();
            plate_shader->stop_using();

            glsafe(::glActiveTexture(GL_TEXTURE0 + SHADOW_MAP_TEXTURE_UNIT));
            glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
            glsafe(::glActiveTexture(GL_TEXTURE0));

            glsafe(::glDisable(GL_POLYGON_OFFSET_FILL));
            glsafe(::glDisable(GL_BLEND));
            glsafe(::glDepthFunc(prev_depth_func));
            glsafe(::glDepthMask(prev_depth_mask));
        }
    }
}

bool GLCanvas3D::_is_fxaa_enabled() const
{
    return wxGetApp().app_config != nullptr && wxGetApp().app_config->get_bool(SETTING_OPENGL_FXAA_ENABLED);
}

int GLCanvas3D::_get_effective_fps_cap() const
{
    if (wxGetApp().app_config == nullptr)
        return 0;

    int fps_cap = 0;
    try {
        fps_cap = std::stoi(wxGetApp().app_config->get(SETTING_OPENGL_FPS_CAP));
    }
    catch (...) {
        fps_cap = 0;
    }
    return std::max(0, std::min(fps_cap, 240));
}

bool GLCanvas3D::_is_fps_overlay_enabled() const
{
    return wxGetApp().app_config != nullptr && wxGetApp().app_config->get_bool(SETTING_OPENGL_SHOW_FPS_OVERLAY);
}

void GLCanvas3D::_render_fps_overlay(int fps) const
{
    if (fps < 0)
        return;

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    const float margin = 10.0f * get_scale();
    const float right  = m_canvas_type == ECanvasType::CanvasPreview ? get_free_right(m_toolbars_top, m_toolbars_top + 5.0f * margin) : get_panels_right();
    ImGui::SetNextWindowPos(ImVec2(right - margin, m_toolbars_top + margin), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.35f);
    imgui.begin(
        std::string("###fps_overlay"),
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoInputs);
    imgui.text(std::string("FPS: ") + std::to_string(fps));
    imgui.end();
}

void GLCanvas3D::_render_fxaa_pass(unsigned int width, unsigned int height)
{
    if (width == 0 || height == 0 || !m_background.is_initialized())
        return;

    GLShaderProgram* shader = wxGetApp().get_shader("fxaa");
    if (shader == nullptr)
        return;

    if (m_fxaa_texture_id == 0) {
        glsafe(::glGenTextures(1, &m_fxaa_texture_id));
        glsafe(::glBindTexture(GL_TEXTURE_2D, m_fxaa_texture_id));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE));
        glsafe(::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE));
        glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
        m_fxaa_texture_size = { 0, 0 };
    }

    glsafe(::glActiveTexture(GL_TEXTURE0));
    glsafe(::glBindTexture(GL_TEXTURE_2D, m_fxaa_texture_id));
    if (m_fxaa_texture_size[0] != width || m_fxaa_texture_size[1] != height) {
        glsafe(::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr));
        m_fxaa_texture_size = { width, height };
    }

    // Copy the finished scene out of the back buffer, then draw it back through the FXAA filter.
    glsafe(::glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height));

    glsafe(::glDisable(GL_DEPTH_TEST));
    glsafe(::glDisable(GL_BLEND));

    // Edge: the full-screen quad is m_background (P2, the vertex shader derives the texture
    // coordinates from the position, as the selection highlight passes do), so the program is
    // background.vs + fxaa.fs rather than Orca's fxaa.vs, which needs a P2T2 quad.
    shader->start_using();
    shader->set_uniform("uniform_texture", 0);
    shader->set_uniform("inv_tex_size", Vec2f(1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height)));
    m_background.render();
    shader->stop_using();
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));

    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));
}

void GLCanvas3D::_render_background()
{
    bool use_error_color = false;
    if (wxGetApp().is_editor()) {
        use_error_color = m_dynamic_background_enabled &&
        (current_printer_technology() != ptSLA || !m_volumes.empty());

        if (!m_volumes.empty())
            use_error_color &= _is_any_volume_outside();
        else {
            //BBS: use current plater's bounding box
            //BoundingBoxf3 test_volume = (m_config != nullptr) ? print_volume(*m_config) : BoundingBoxf3();
            BoundingBoxf3 test_volume = (const_cast<GLCanvas3D*>(this))->_get_current_partplate_print_volume();
            const BoundingBoxf3& path_bounding_box = m_gcode_viewer.get_paths_bounding_box();
            if (empty(path_bounding_box))
                use_error_color = false;
            else
                //BBS: use previous result
                use_error_color = (test_volume.radius() > 0.0) ? m_toolpath_outside : false;
            //use_error_color &= (test_volume.radius() > 0.0) ? !test_volume.contains(path_bounding_box) : false;
        }
    }

    // Draws a bottom to top gradient over the complete screen.
    glsafe(::glDisable(GL_DEPTH_TEST));

    ColorRGBA background_color = m_is_dark ? DEFAULT_BG_LIGHT_COLOR_DARK : DEFAULT_BG_LIGHT_COLOR;
    ColorRGBA error_background_color = m_is_dark ? ERROR_BG_LIGHT_COLOR_DARK : ERROR_BG_LIGHT_COLOR;
    // The UI theme's 3D view background (docs/themes.md): one colour, or a gradient up to canvas_bg_top.
    // The red "outside the plate" warning keeps its colour.
    ColorRGBA themed_top = background_color;
    if (Theme::active()) {
        const auto& palette = Theme::spec().palette;
        if (auto it = palette.find("canvas_bg"); it != palette.end())
            decode_color(it->second, background_color);
        themed_top = background_color;
        if (auto it = palette.find("canvas_bg_top"); it != palette.end())
            decode_color(it->second, themed_top);
    }
    const ColorRGBA bottom_color = use_error_color ? error_background_color : background_color;
    const ColorRGBA top_color    = use_error_color ? error_background_color : themed_top;

    if (!m_background.is_initialized()) {
        m_background.reset();

        GLModel::Geometry init_data;
        init_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P2 };
        init_data.reserve_vertices(4);
        init_data.reserve_indices(6);

        // vertices
        init_data.add_vertex(Vec2f(-1.0f, -1.0f));
        init_data.add_vertex(Vec2f(1.0f, -1.0f));
        init_data.add_vertex(Vec2f(1.0f, 1.0f));
        init_data.add_vertex(Vec2f(-1.0f, 1.0f));

        // indices
        init_data.add_triangle(0, 1, 2);
        init_data.add_triangle(2, 3, 0);

        m_background.init_from(std::move(init_data));
    }

    GLShaderProgram* shader = wxGetApp().get_shader("background");
    if (shader != nullptr) {
        shader->start_using();
        shader->set_uniform("top_color", top_color);
        shader->set_uniform("bottom_color", bottom_color);
        m_background.render();
        shader->stop_using();
    }

    glsafe(::glEnable(GL_DEPTH_TEST));
}

void GLCanvas3D::_render_bed(const Transform3d& view_matrix, const Transform3d& projection_matrix, bool bottom, bool show_axes)
{
    float scale_factor = 1.0;
#if ENABLE_RETINA_GL
    scale_factor = m_retina_helper->get_scale_factor();
#endif // ENABLE_RETINA_GL

    /*
    bool show_texture = ! bottom ||
            (m_gizmos.get_current_type() != GLGizmosManager::FdmSupports
          && m_gizmos.get_current_type() != GLGizmosManager::SlaSupports
          && m_gizmos.get_current_type() != GLGizmosManager::Hollow
          && m_gizmos.get_current_type() != GLGizmosManager::Seam
          && m_gizmos.get_current_type() != GLGizmosManager::MmSegmentation
          && m_gizmos.get_current_type() != GLGizmosManager::FuzzySkin);
    */
    //bool show_texture = true;
    //BBS set axes mode
    m_bed.set_axes_mode(m_main_toolbar.is_enabled());
    m_bed.render(*this, view_matrix, projection_matrix, bottom, scale_factor, show_axes);
}

void GLCanvas3D::_render_platelist(const Transform3d& view_matrix, const Transform3d& projection_matrix, bool bottom, bool only_current, bool only_body, int hover_id, bool render_cali, bool show_grid, const std::set<int>& visible_plates)
{
    wxGetApp().plater()->get_partplate_list().render(view_matrix, projection_matrix, bottom, only_current, only_body, hover_id, render_cali, show_grid, visible_plates);
}

void GLCanvas3D::_render_plane() const
{
    ;//TODO render assemble plane
}

//BBS: add outline drawing logic
void GLCanvas3D::_render_objects(GLVolumeCollection::ERenderType type, bool with_outline)
{
    (void)with_outline;
    if (m_volumes.empty())
        return;

    glsafe(::glEnable(GL_DEPTH_TEST));

    m_camera_clipping_plane = m_gizmos.get_clipping_plane();

    if (m_picking_enabled)
        // Update the layer editing selection to the first object selected, update the current object maximum Z.
        m_layers_editing.select_object(*m_model, this->is_layers_editing_enabled() ? m_selection.get_object_idx() : -1);

    if (const BuildVolume &build_volume = m_bed.build_volume(); build_volume.valid()) {
        switch (build_volume.type()) {
        case BuildVolume_Type::Rectangle: {
            const BoundingBox3Base<Vec3d> bed_bb = build_volume.bounding_volume().inflated(BuildVolume::SceneEpsilon);
            m_volumes.set_print_volume({ 0, // Rectangle
                { float(bed_bb.min.x()), float(bed_bb.min.y()), float(bed_bb.max.x()), float(bed_bb.max.y()) },
                { 0.0f, float(build_volume.printable_height()) } });
            break;
        }
        case BuildVolume_Type::Circle: {
            m_volumes.set_print_volume({ 1, // Circle
                { unscaled<float>(build_volume.circle().center.x()), unscaled<float>(build_volume.circle().center.y()), unscaled<float>(build_volume.circle().radius + BuildVolume::SceneEpsilon), 0.0f },
                { 0.0f, float(build_volume.printable_height() + BuildVolume::SceneEpsilon) } });
            break;
        }
        default:
        case BuildVolume_Type::Convex:
        case BuildVolume_Type::Custom: {
            // -1: neither a rectangle (0) nor a circle (1), so the shader tests nothing against it. `type` was
            // passed here, which in this function is the render pass (opaque 0, transparent 1, all 2), not the
            // build volume's type: on a bed of another shape the transparent pass tested against a circle of
            // radius FLT_MAX about (-FLT_MAX, -FLT_MAX) and darkened every volume that is partly off the bed.
            m_volumes.set_print_volume({ -1,
                { -FLT_MAX, -FLT_MAX, FLT_MAX, FLT_MAX },
                { -FLT_MAX, FLT_MAX } }
            );
        }
        }
        if (m_requires_check_outside_state) {
            m_volumes.check_outside_state(build_volume, nullptr);
            m_requires_check_outside_state = false;
        }
    }

    if (m_use_clipping_planes)
        m_volumes.set_z_range(-m_clipping_planes[0].get_data()[3], m_clipping_planes[1].get_data()[3]);
    else
        m_volumes.set_z_range(-FLT_MAX, FLT_MAX);

    GLGizmosManager& gm = get_gizmos_manager();
    GLGizmoBase* current_gizmo = gm.get_current();
    if (m_canvas_type == CanvasAssembleView) {
        m_volumes.set_clipping_plane(m_gizmos.get_assemble_view_clipping_plane().get_data());
    }
    else if (current_gizmo && !current_gizmo->apply_clipping_plane()) {
        m_volumes.set_clipping_plane(ClippingPlane::ClipsNothing().get_data());
    }
    else {
        m_volumes.set_clipping_plane(m_camera_clipping_plane.get_data());
    }
    if (m_canvas_type == CanvasAssembleView)
        m_volumes.set_show_sinking_contours(false);
    else
        m_volumes.set_show_sinking_contours(!m_gizmos.is_hiding_instances());

    // Orca #15770: X-Ray replaces both shaded passes with a single one and reuses the volume state
    // (print volume, z range, clipping plane) set up above.
    // Edge: driven from the transparent call rather than Orca's opaque one. X-Ray writes no depth, so
    // drawn first the bed and plates (rendered between the two calls) would paint over the objects;
    // drawn last it composites over them like any other translucent geometry.
    if (_is_xray_view_active()) {
        if (type == GLVolumeCollection::ERenderType::Transparent)
            _render_xray_volumes();
        m_camera_clipping_plane = ClippingPlane::ClipsNothing();
        return;
    }

    // Orca #13704: Phong in the realistic view, falling back to gouraud.
    const RealisticRenderSettings render_settings = _render_settings();
    const bool realistic_phong = _is_realistic_view_enabled() && render_settings.phong;
    GLShaderProgram* shader = realistic_phong ? wxGetApp().get_shader("phong") : nullptr;
    if (shader == nullptr)
        shader = wxGetApp().get_shader("gouraud");
    ECanvasType canvas_type = this->m_canvas_type;
    bool                 partly_inside_enable = canvas_type == ECanvasType::CanvasAssembleView ? false : true;
    if (shader != nullptr) {
        shader->start_using();

        // Orca #14702: object-on-object and self shadows, from the depth map built in _render_shadows().
        // shadow_intensity == 0 disables the effect entirely (unchanged behaviour when off / unsupported).
        const bool sample_shadows = m_shadow_map_valid && m_shadow_map_texture_id != 0;
        if (sample_shadows) {
            glsafe(::glActiveTexture(GL_TEXTURE0 + SHADOW_MAP_TEXTURE_UNIT));
            glsafe(::glBindTexture(GL_TEXTURE_2D, m_shadow_map_texture_id));
            glsafe(::glActiveTexture(GL_TEXTURE0));
            shader->set_uniform("shadow_map", SHADOW_MAP_TEXTURE_UNIT);
            shader->set_uniform("shadow_light_vp", m_shadow_light_vp);
            shader->set_uniform("shadow_map_texel", 1.0f / static_cast<float>(m_shadow_map_size));
            shader->set_uniform("shadow_intensity", render_settings.shadow_intensity);
        }
        else
            shader->set_uniform("shadow_intensity", 0.0f);
        m_volumes.set_shadow_map_texture(sample_shadows ? m_shadow_map_texture_id : 0);
        // Showcase (D14): the key light fixed in the world, handed to phong in eye space. Always set,
        // so the editing views get the built-in headlight whatever drew last.
        _set_key_light_uniforms(*shader, render_settings, wxGetApp().plater()->get_camera().get_view_matrix());

        // Realistic view's environment map, reflected in world space so it stays fixed in the scene.
        // Set on every use, as the program is shared. Preview toolpaths and gouraud leave it off.
        const bool env_canvas = m_canvas_type == ECanvasType::CanvasView3D || m_canvas_type == ECanvasType::CanvasAssembleView;
        const unsigned int env_map_id = (realistic_phong && env_canvas && shader->get_name() == "phong") ?
                                            wxGetApp().plater()->get_realistic_env_map_id() : 0;
        if (shader->get_name() == "phong")
            shader->set_uniform("use_env_map", env_map_id != 0);
        if (env_map_id != 0) {
            glsafe(::glActiveTexture(GL_TEXTURE0 + REALISTIC_ENV_MAP_TEXTURE_UNIT));
            glsafe(::glBindTexture(GL_TEXTURE_2D, env_map_id));
            glsafe(::glActiveTexture(GL_TEXTURE0));
            shader->set_uniform("env_map", REALISTIC_ENV_MAP_TEXTURE_UNIT);
            const Camera & camera   = wxGetApp().plater()->get_camera();
            const Matrix3d view_rot = camera.get_view_matrix().matrix().block<3, 3>(0, 0);
            shader->set_uniform("env_view_to_world", Matrix3d(view_rot.transpose()));
            shader->set_uniform("env_ortho", camera.get_type() == Camera::EType::Ortho);
        }
        // GLVolumeCollection::render() restarts the shader per volume, which binds the parked units' fallback
        // textures again; it binds the map again after that, as it does the shadow map.
        m_volumes.set_env_map_texture(env_map_id);

        const Size&   cvn_size = get_canvas_size();
        switch (type)
        {
        default:
        case GLVolumeCollection::ERenderType::Opaque:
        {
            GLGizmosManager& gm = get_gizmos_manager();
            if (dynamic_cast<GLGizmoPainterBase*>(gm.get_current()) == nullptr)
            {
                if (m_picking_enabled && m_layers_editing.is_enabled() && (m_layers_editing.last_object_id != -1) && (m_layers_editing.object_max_z() > 0.0f)) {
                    int object_id = m_layers_editing.last_object_id;
                const Camera& camera = wxGetApp().plater()->get_camera();
                m_volumes.render(type, false, camera, cvn_size, [object_id](const GLVolume& volume) {
                    // Which volume to paint without the layer height profile shader?
                    return volume.is_active && (volume.is_modifier || volume.composite_id.object_id != object_id);
                    });
                    m_layers_editing.render_volumes(*this, m_volumes);
                }
                else {
                    /*if (wxGetApp().plater()->is_wireframe_enabled()) {
                        if (wxGetApp().plater()->is_show_wireframe())
                            shader->set_uniform("show_wireframe", true);
                        else
                            shader->set_uniform("show_wireframe", false);
                    }*/
                    //BBS:add assemble view related logic
                    // do not cull backfaces to show broken geometry, if any
                const Camera& camera = wxGetApp().plater()->get_camera();
                    m_volumes.render(type, m_picking_enabled, camera, cvn_size, [this, canvas_type](const GLVolume& volume) {
                        if (canvas_type == ECanvasType::CanvasAssembleView) {
                            return !volume.is_modifier && !volume.is_wipe_tower;
                        }
                        else {
                            return (m_render_sla_auxiliaries || volume.composite_id.volume_id >= 0);
                        }
                        },
                        partly_inside_enable);
                }
            }
            else {
                // In case a painting gizmo is open, it should render the painted triangles
                // before transparent objects are rendered. Otherwise they would not be
                // visible when inside modifier meshes etc.
//                GLGizmosManager::EType type = gm.get_current_type();
                if (dynamic_cast<GLGizmoPainterBase*>(gm.get_current())) {
                    shader->stop_using();
                    gm.render_painter_gizmo();
                    shader->start_using();
                }
            }

            break;
        }
        case GLVolumeCollection::ERenderType::Transparent:
        {
            /*if (wxGetApp().plater()->is_wireframe_enabled()) {
                if (wxGetApp().plater()->is_show_wireframe())
                    shader->set_uniform("show_wireframe", true);
                else
                    shader->set_uniform("show_wireframe", false);
            }*/
            const Camera& camera = wxGetApp().plater()->get_camera();
            //BBS:add assemble view related logic
            m_volumes.render(type, false, camera, cvn_size, [canvas_type](const GLVolume& volume) {
                if (canvas_type == ECanvasType::CanvasAssembleView) {
                    return !volume.is_modifier;
                }
                else {
                    return true;
                }
                },
                partly_inside_enable);
            if (m_canvas_type == CanvasAssembleView && m_gizmos.m_assemble_view_data != nullptr && m_gizmos.m_assemble_view_data->model_objects_clipper()->get_position() > 0) {
                const GLGizmosManager& gm = get_gizmos_manager();
                shader->stop_using();
                gm.render_painter_assemble_view();
                shader->start_using();
            }
            break;
        }
        }

        /*if (wxGetApp().plater()->is_wireframe_enabled()) {
            shader->set_uniform("show_wireframe", false);
        }*/

        if (sample_shadows) {
            glsafe(::glActiveTexture(GL_TEXTURE0 + SHADOW_MAP_TEXTURE_UNIT));
            glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
            glsafe(::glActiveTexture(GL_TEXTURE0));
            // Edge: gouraud is used elsewhere too (gizmos, painters); leave it with shadows off.
            shader->set_uniform("shadow_intensity", 0.0f);
            m_volumes.set_shadow_map_texture(0);
        }
        if (render_settings.world_light)
            shader->set_uniform("use_custom_key_light", false);
        if (env_map_id != 0) {
            glsafe(::glActiveTexture(GL_TEXTURE0 + REALISTIC_ENV_MAP_TEXTURE_UNIT));
            glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
            glsafe(::glActiveTexture(GL_TEXTURE0));
            m_volumes.set_env_map_texture(0);
        }
        if (shader->get_name() == "phong")
            shader->set_uniform("use_env_map", false);

        shader->stop_using();
    }

    m_camera_clipping_plane = ClippingPlane::ClipsNothing();
}

bool GLCanvas3D::_is_xray_view_active() const
{
    if (m_canvas_type == ECanvasType::CanvasPreview || !wxGetApp().plater()->is_show_xray())
        return false;
    if (wxGetApp().get_shader("xray") == nullptr)
        return false;

    // A painting gizmo and the layer height editor draw the object through their own shaders, and
    // would lose what they draw if X-Ray took the pass over.
    if (dynamic_cast<const GLGizmoPainterBase*>(m_gizmos.get_current()) != nullptr)
        return false;
    // Edge: the cut gizmo colours, ghosts or hides each half through the gouraud shader's colour clip
    // (flat, curved and drawn cuts), which the X-Ray shader does not know about.
    if (m_gizmos.get_current_type() == GLGizmosManager::Cut)
        return false;
    return !(m_picking_enabled && m_layers_editing.is_enabled() && m_layers_editing.last_object_id != -1 &&
             m_layers_editing.object_max_z() > 0.0f);
}

bool GLCanvas3D::_is_below_plate_view_active() const
{
    return dynamic_cast<const GLGizmoPainterBase*>(m_gizmos.get_current()) != nullptr && m_gizmos.is_hiding_instances();
}

// The painting gizmo clips the selected object at the plate, so the part under the plate is not drawn.
// This pass draws that part of the selected instance again at 50% opacity, depth writes off.
void GLCanvas3D::_render_below_plate_volumes()
{
    if (!_is_below_plate_view_active() || m_volumes.empty())
        return;

    GLShaderProgram* shader = wxGetApp().get_shader("gouraud");
    if (shader == nullptr)
        return;

    const Camera& camera = wxGetApp().plater()->get_camera();
    const Transform3d& view_matrix = camera.get_view_matrix();
    const Transform3d& proj_matrix = camera.get_projection_matrix();
    const int object_idx = m_selection.get_object_idx();
    const int instance_idx = m_selection.get_instance_idx();

    // Depth test stays on so whatever is already in the depth buffer hides the ghost; depth writes
    // are off and back faces are culled, so each pixel blends only the near surface once.
    const GLboolean cull_face = ::glIsEnabled(GL_CULL_FACE);
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glCullFace(GL_BACK));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    shader->start_using();
    // Keep z <= SINKING_Z_THRESHOLD, the complement of the clip the painting gizmo applies.
    shader->set_uniform("z_range", std::array<float, 2>{ -FLT_MAX, float(SINKING_Z_THRESHOLD) });
    shader->set_uniform("clipping_plane", m_volumes.get_clipping_plane());
    shader->set_uniform("use_color_clip_plane", false);
    shader->set_uniform("is_outline", false);
    shader->set_uniform("slope.actived", false);
    shader->set_uniform("print_volume.type", -1);
    shader->set_uniform("extruder_printable_heights", std::array<float, 3>{ 0.0f, 0.0f, 0.0f });
    shader->set_uniform("shadow_intensity", 0.0f);

    // simple_render() needs these to reach the plain surface; with ban_color_volume it ignores both.
    ModelObjectPtrs&       model_objects   = wxGetApp().model().objects;
    std::vector<ColorRGBA> extruder_colors = get_extruders_colors();

    for (GLVolume* volume : m_volumes.volumes) {
        // is_active cannot gate this pass: the color painter marks the whole instance inactive and
        // draws it in its own gizmo pass. The instance and print-part checks below are what pick
        // this ghost out of the scene.
        if (volume->object_idx() != object_idx || volume->instance_idx() != instance_idx ||
            volume->is_modifier || volume->is_wipe_tower || volume->volume_idx() < 0)
            continue;

        volume->set_render_color();
        ColorRGBA color = volume->render_color;
        color.a(0.5f);
        volume->model.set_color(color);

        const Transform3d model_matrix = volume->world_matrix();
        shader->set_uniform("view_model_matrix", view_matrix * model_matrix);
        shader->set_uniform("projection_matrix", proj_matrix);
        shader->set_uniform("volume_world_matrix", model_matrix);
        const Matrix3d view_normal_matrix = view_matrix.matrix().block(0, 0, 3, 3) * model_matrix.matrix().block(0, 0, 3, 3).inverse().transpose();
        shader->set_uniform("view_normal_matrix", view_normal_matrix);
        // Painted facets would send render() through the MMU segmentation sub-models, which carry
        // their own opaque filament colours; the ghost draws the plain surface so the alpha holds.
        volume->simple_render(shader, model_objects, extruder_colors, false, true);
    }
    shader->stop_using();

    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDepthMask(GL_TRUE));
    if (cull_face == GL_FALSE)
        glsafe(::glDisable(GL_CULL_FACE));
}

void GLCanvas3D::_render_xray_volumes()
{
    if (m_volumes.empty())
        return;

    GLShaderProgram* shader = wxGetApp().get_shader("xray");
    if (shader == nullptr)
        return;

    const Camera&     camera      = wxGetApp().plater()->get_camera();
    const ECanvasType canvas_type = m_canvas_type;

    // Depth writes off so every surface along a view ray composites, not just the nearest one, and
    // back faces kept for the far wall of a hollow part. The low, near-uniform coverage the shader
    // emits saturates towards the volume color whatever the order, so the volumes are not sorted.
    // Per-object view modes still apply: Hidden volumes are inactive and skipped, Ghost ones carry
    // their reduced alpha into the coverage and read fainter.
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    shader->start_using();
    m_volumes.render(GLVolumeCollection::ERenderType::All, true, camera, get_canvas_size(),
        [this, canvas_type](const GLVolume& volume) {
            if (canvas_type == ECanvasType::CanvasAssembleView)
                return !volume.is_modifier && !volume.is_wipe_tower;
            return m_render_sla_auxiliaries || volume.composite_id.volume_id >= 0;
        });
    shader->stop_using();

    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDepthMask(GL_TRUE));
}

//BBS: GUI refactor: add canvas size as parameters
void GLCanvas3D::_render_gcode(int canvas_width, int canvas_height)
{
    // What the columns at the bottom take of the moves slider's place.
    const float slider_bottom = get_panels_bottom(), slider_top = slider_bottom - m_gcode_viewer.get_moves_slider()->horizontal_slider_height();
    const float         sc         = get_scale();
    const bool          to_the_end = m_preview_panels.span.bottom >= int(canvas_height / sc);
    GCodeViewer::Panels panels;
    panels.left          = m_preview_panels.left;
    panels.slider_right  = int(_layers_slider_right());
    panels.top           = float(m_preview_panels.span.top) * sc;
    panels.bottom        = to_the_end ? float(canvas_height) : float(m_preview_panels.span.bottom) * sc;
    panels.low           = !_preview_panels_beside() && (m_preview_panels.span.top > 0 || !to_the_end);
    panels.moves_right   = int(_moves_slider_right());
    panels.moves_below   = int(m_panels_below);
    panels.moves_covered = {get_covered_left(slider_top, slider_bottom), get_covered_right(slider_top, slider_bottom)};
    m_gcode_viewer.render(canvas_width, canvas_height, SLIDER_RIGHT_MARGIN * GCODE_VIEWER_SLIDER_SCALE, panels);
    IMSlider *layers_slider = m_gcode_viewer.get_layers_slider();
    IMSlider *moves_slider  = m_gcode_viewer.get_moves_slider();

    if (layers_slider->is_need_post_tick_event()) {
        auto evt = new wxCommandEvent(EVT_CUSTOMEVT_TICKSCHANGED, m_canvas->GetId());
        evt->SetInt((int)layers_slider->get_post_tick_event_type());
        wxPostEvent(m_canvas, *evt);
        layers_slider->reset_post_tick_event();
    }

    if (layers_slider->is_dirty()) {
        set_volumes_z_range({layers_slider->GetLowerValueD(), layers_slider->GetHigherValueD()});
        if (m_gcode_viewer.has_data()) {
            m_gcode_viewer.set_layers_z_range({static_cast<unsigned int>(layers_slider->GetLowerValue()), static_cast<unsigned int>(layers_slider->GetHigherValue())});
        }
        layers_slider->set_as_dirty(false);
        post_event(SimpleEvent(EVT_GLCANVAS_UPDATE));
    }

    if (moves_slider->is_dirty()) {
        moves_slider->set_as_dirty(false);
        m_gcode_viewer.update_sequential_view_current((moves_slider->GetLowerValueD() - 1.0), static_cast<unsigned int>(moves_slider->GetHigherValueD() - 1.0));
        post_event(SimpleEvent(EVT_GLCANVAS_UPDATE));
    }
}

void GLCanvas3D::_render_selection()
{
    float scale_factor = 1.0;
#if ENABLE_RETINA_GL
    scale_factor = m_retina_helper->get_scale_factor();
#endif // ENABLE_RETINA_GL

    if (!m_gizmos.is_running())
        m_selection.render(scale_factor);
}

void GLCanvas3D::set_color_pattern_overlay(int object_idx, std::vector<ColorPatternSlab> slabs)
{
    m_color_pattern_overlay.object_idx = object_idx;
    m_color_pattern_overlay.slabs      = std::move(slabs);
    set_as_dirty();
}

void GLCanvas3D::clear_color_pattern_overlay()
{
    if (m_color_pattern_overlay.object_idx < 0 && m_color_pattern_overlay.slabs.empty())
        return;
    m_color_pattern_overlay.object_idx = -1;
    m_color_pattern_overlay.slabs.clear();
    set_as_dirty();
}

// Translucent bands in the filament colours over the object's bounding box, at the snapped Z values.
// They are drawn after the objects with depth test on and depth write off, so the object shows
// through and the bands do not hide each other. Light and dark themes use the same colours: the
// filament colours are the information, and the alpha keeps them readable on either background.
void GLCanvas3D::_render_color_pattern_overlay()
{
    ColorPatternOverlay& ov = m_color_pattern_overlay;
    if (ov.object_idx < 0 || ov.slabs.empty() || m_model == nullptr || ov.object_idx >= int(m_model->objects.size()))
        return;
    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader == nullptr)
        return;

    if (!ov.box.is_initialized()) {
        GLModel::Geometry g;
        g.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };
        g.color  = { 1.0f, 1.0f, 1.0f, 0.4f };
        const Vec3f corners[8] = { { 0, 0, 0 }, { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 1, 0, 1 }, { 1, 1, 1 }, { 0, 1, 1 } };
        for (const Vec3f& c : corners)
            g.add_vertex(c);
        const unsigned int tris[12][3] = { { 0, 2, 1 }, { 0, 3, 2 }, { 4, 5, 6 }, { 4, 6, 7 }, { 0, 1, 5 }, { 0, 5, 4 },
                                           { 1, 2, 6 }, { 1, 6, 5 }, { 2, 3, 7 }, { 2, 7, 6 }, { 3, 0, 4 }, { 3, 4, 7 } };
        for (const auto& t : tris)
            g.add_triangle(t[0], t[1], t[2]);
        ov.box.init_from(std::move(g));
    }

    const ModelObject* mo = m_model->objects[size_t(ov.object_idx)];
    const Camera& camera  = wxGetApp().plater()->get_camera();

    shader->start_using();
    shader->set_uniform("projection_matrix", camera.get_projection_matrix());
    glsafe(::glEnable(GL_DEPTH_TEST));
    glsafe(::glDepthMask(GL_FALSE));
    glsafe(::glDisable(GL_CULL_FACE));
    glsafe(::glEnable(GL_BLEND));
    glsafe(::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA));

    constexpr double grow = 0.3;   // mm, so the band is seen all round the object
    for (size_t inst = 0; inst < mo->instances.size(); ++inst) {
        const BoundingBoxf3 bb = mo->instance_bounding_box(inst);
        if (!bb.defined)
            continue;
        for (const ColorPatternSlab& s : ov.slabs) {
            if (!(s.hi > s.lo))
                continue;
            const Vec3d size(bb.size().x() + 2. * grow, bb.size().y() + 2. * grow, s.hi - s.lo);
            const Vec3d origin(bb.min.x() - grow, bb.min.y() - grow, bb.min.z() + s.lo);
            Transform3d model = Transform3d::Identity();
            model.translate(origin);
            model.scale(size);
            shader->set_uniform("view_model_matrix", camera.get_view_matrix() * model);
            ov.box.set_color(s.color);
            ov.box.render();
        }
    }

    glsafe(::glDisable(GL_BLEND));
    glsafe(::glDepthMask(GL_TRUE));
    glsafe(::glEnable(GL_CULL_FACE));
    glsafe(::glDisable(GL_DEPTH_TEST));
    shader->stop_using();
}

void GLCanvas3D::_render_sequential_clearance()
{
    if (m_gizmos.is_dragging())
        return;
    auto type = m_gizmos.get_current_type();
    if (type == GLGizmosManager::EType::Undefined
        || can_sequential_clearance_show_in_gizmo()) {
        m_sequential_print_clearance.render();
    }
}

// Edge: Surface Collision. Prepare only: Preview shows the sliced result, and the Assembly view
// explodes parts apart, so its contacts are not the real ones. Not while a gizmo that hides or
// cuts the objects is open (the same list as the center of mass markers).
void GLCanvas3D::_render_surface_collision()
{
    const GLGizmosManager::EType gizmo = m_gizmos.get_current_type();
    const bool active = m_canvas_type == ECanvasType::CanvasView3D && m_model != nullptr && wxGetApp().show_surface_collision() &&
                        !m_gizmos.is_hiding_instances() &&
                        (gizmo == GLGizmosManager::Undefined || gizmo == GLGizmosManager::Move || gizmo == GLGizmosManager::Rotate ||
                         gizmo == GLGizmosManager::Scale || gizmo == GLGizmosManager::Flatten);
    if (!active && !m_surface_collision)
        return;
    if (!m_surface_collision)
        m_surface_collision = std::make_unique<SurfaceCollisionView>();
    if (m_surface_collision->render(m_volumes, *m_model, active))
        // A result for this scene is still being computed: look again shortly.
        schedule_extra_frame(50);
}

#if ENABLE_RENDER_SELECTION_CENTER
void GLCanvas3D::_render_selection_center()
{
    m_selection.render_center(m_gizmos.is_dragging());
}
#endif // ENABLE_RENDER_SELECTION_CENTER

void GLCanvas3D::_place_toolbars(float enough, float height)
{
#ifdef __APPLE__
    const float display = 1.f;
#else
    const float display = 0.1f * wxGetApp().display_em_unit();
#endif
    const Plater* plater = wxGetApp().plater();
    const float   sc     = get_scale();
    const Size    size   = get_canvas_size();
    const wxSize  view(int(size.get_width() / sc), int(size.get_height() / sc));
    m_toolbars_top = float(plater->get_view_toolbars_top(view, int(height / sc), int(enough * display))) * sc;
    if (m_canvas_type == ECanvasType::CanvasPreview)
        m_panels_below = float(view.y - plater->get_view_panels_bottom(view, int(m_toolbars_top / sc + 0.01f), int(enough * display))) * sc;
}

void GLCanvas3D::_place_preview_panels()
{
#ifdef __APPLE__
    const float display = 1.f;
#else
    const float display = 0.1f * wxGetApp().display_em_unit();
#endif
    const Plater *plater = wxGetApp().plater();
    const float   sc     = get_scale();
    const Size    size   = get_canvas_size();
    const wxSize  view(int(size.get_width() / sc), int(size.get_height() / sc));
    const auto    px     = [display](float length) { return int(length * display); };
    // The plate list, the legend and the slider beside each other. And what is useful: at 260 the slider's track is about 90 long, above
    // it and below it come the labels, and then two round buttons; the legend shows its selector and some six lines, and scrolls. Columns
    // of the shipped width with Printer and Filaments leave 300 in a window of 1280x720.
    const int enough = px(560.f), need = px(260.f), slack = px(30.f);

    // With the legend and the slider at an edge only small things are left at the top, and the view cube and the moves slider below.
    // The plate list needs the room that the legend leaves, so it begins below a column at the left that takes too much of it.
    const float collapse  = get_collapse_toolbar_height();
    const bool  list_fits = view.x - int(get_covered_left(0.f, collapse) / sc) >= enough;
    m_toolbars_top = float(plater->get_view_toolbars_top(view, int(collapse / sc), list_fits ? px(240.f) : enough)) * sc;
    m_panels_below = float(view.y - plater->get_view_panels_bottom(view, view.y - px(128.f), enough)) * sc;

    float cube = 128.f * sc;
#ifdef WIN32
    cube *= float(get_dpi_for_window(wxGetApp().GetTopWindow())) / float(DPI_DEFAULT);
#endif // WIN32
    const int above_cube = int((_cube_place(cube, 0.f, 0.f).bottom - cube) / sc) - 5;
    m_preview_panels     = plater->get_preview_panels(view.x, above_cube, view.y, enough, need, slack, m_preview_panels);
    if (_preview_panels_beside()) {
        // Down to the lower edge, or to the columns at the bottom when it is too narrow beside them.
        _place_toolbars(560.f, float(size.get_height()));
        m_preview_panels.span = {int(m_toolbars_top / sc + 0.01f), int(get_panels_bottom() / sc + 0.01f)};
    }
}

float GLCanvas3D::_layers_slider_right() const
{
    const float sc = get_scale();
    if (m_preview_panels.left)
        return m_plate_list_right + IMSlider::vertical_slider_window_width() * m_gcode_viewer.get_layers_slider()->m_scale;
    return _preview_panels_beside() ? get_panels_right() : get_free_right(float(m_preview_panels.span.top) * sc, float(m_preview_panels.span.bottom) * sc);
}

float GLCanvas3D::_moves_slider_right() const
{
    const float bottom = get_panels_bottom();
    return _preview_panels_beside() ? get_panels_right() : get_free_right(bottom - m_gcode_viewer.get_moves_slider()->horizontal_slider_height(), bottom);
}

void GLCanvas3D::_check_and_update_toolbar_icon_scale()
{
    // Update collapse toolbar
    GLToolbar& collapse_toolbar = wxGetApp().plater()->get_collapse_toolbar();
    collapse_toolbar.set_enabled(wxGetApp().plater()->get_sidebar_docking_state() != Sidebar::None);

    // Don't update a toolbar scale, when we are on a Preview
    if (wxGetApp().plater()->is_preview_shown()) {
        IMSlider   *m_layers_slider = get_gcode_viewer().get_layers_slider();
        IMSlider   *m_moves_slider  = get_gcode_viewer().get_moves_slider();
        float sc              = get_scale();
#ifdef WIN32
        int dpi = get_dpi_for_window(wxGetApp().GetTopWindow());
        sc *= (float) dpi / (float) DPI_DEFAULT;
#endif // WIN32

        m_layers_slider->set_scale(sc * GCODE_VIEWER_SLIDER_SCALE);
        m_moves_slider->set_scale(sc * GCODE_VIEWER_SLIDER_SCALE);
        m_gcode_viewer.set_scale(sc);

        auto *m_notification = wxGetApp().plater()->get_notification_manager();
        m_notification->set_scale(sc);
        return;
    }

    // The stored (logical) scale, and the same in framebuffer pixels: Retina (and GTK3 HiDPI)
    // canvases are get_scale() framebuffer pixels per point. Windows has get_scale() == 1.
    const float stored_scale = wxGetApp().toolbar_icon_scale();
    float scale = stored_scale * get_scale();
    Size cnv_size = get_canvas_size();

    //BBS: GUI refactor: GLToolbar
    int size_i = int(GLToolbar::Default_Icons_Size * scale);
    // force even size
    if (size_i % 2 != 0)
        size_i -= 1;
    float size   = size_i;

    // Set current size for all top toolbars. It will be used for next calculations
    //BBS: GUI refactor: GLToolbar
    m_main_toolbar.set_icons_size(size);
    m_assemble_view_toolbar.set_icons_size(size);
    m_separator_toolbar.set_icons_size(size);
    collapse_toolbar.set_icons_size(size / 2.0);
    m_gizmos.set_overlay_icon_size(size);

    //BBS: GUI refactor: GLToolbar
#if BBS_TOOLBAR_ON_TOP
    float collapse_toolbar_width = collapse_toolbar.is_enabled() ? collapse_toolbar.get_width() : 0;

    float top_tb_width = m_main_toolbar.get_width() + m_gizmos.get_scaled_total_width() + m_assemble_view_toolbar.get_width() + m_separator_toolbar.get_width() + collapse_toolbar_width * 2;
    int   items_cnt = m_main_toolbar.get_visible_items_cnt() + m_gizmos.get_selectable_icons_cnt() + m_assemble_view_toolbar.get_visible_items_cnt() + m_separator_toolbar.get_visible_items_cnt() + collapse_toolbar.get_visible_items_cnt();
    float noitems_width = top_tb_width - size * items_cnt; // width of separators and borders in top toolbars

    // Edge: below the sidebar's columns rather than with icons of less than half the size beside them; 15 % for the separators.
    _place_toolbars(items_cnt * GLToolbar::Default_Icons_Size * 0.5f * 1.15f, std::max(get_top_toolbar_height(), get_collapse_toolbar_height()));

    // calculate scale needed for items in all top toolbars
    float new_h_scale = (cnv_size.get_width() - get_covered_left(m_toolbars_top, get_toolbars_bottom()) -
                         get_covered_right(m_toolbars_top, get_toolbars_bottom()) - noitems_width) / (items_cnt * GLToolbar::Default_Icons_Size);

    //for protect
    if (new_h_scale <= 0) {
        new_h_scale = 1;
    }

    //use the same value as horizon
    float new_v_scale = new_h_scale;
#else
    float top_tb_width = = collapse_toolbar.get_width();
    int   items_cnt = collapse_toolbar.get_visible_items_cnt();
    float noitems_width = top_tb_width - size * items_cnt; // width of separators and borders in top toolbars

    // calculate scale needed for items in all top toolbars
    float new_h_scale = (cnv_size.get_width() - noitems_width) / (items_cnt * GLToolbar::Default_Icons_Size);

    //items_cnt = m_main_toolbar.get_visible_items_cnt() + m_gizmos.get_selectable_icons_cnt() + 3; // +3 means a place for top and view toolbars and separators in gizmos toolbar

    // calculate scale needed for items in the gizmos toolbar
    items_cnt = m_main_toolbar.get_visible_items_cnt() + m_gizmos.get_selectable_icons_cnt() + m_assemble_view_toolbar.get_visible_items_cnt();
    float new_v_scale = cnv_size.get_height() / (items_cnt * GLGizmosManager::Default_Icons_Size);
#endif

    // set minimum scale as a auto scale for the toolbars
    float new_scale = std::min(new_h_scale, new_v_scale);
    new_scale /= get_scale();
    // Compare logical with logical. This used to test the logical new_scale against the
    // framebuffer `scale` (stored * get_scale()), so on a Retina screen a stored scale of half
    // the fitting one read as "unchanged" and stuck: one frame laid out at a narrower canvas
    // (startup, a tab or sidebar change) left the 3D toolbar at about half size for good, and
    // toolkit_size kept it there across launches. It also rewrote toolkit_size every frame.
    if (ToolbarScale::auto_scale_changed(stored_scale, new_scale))
        wxGetApp().set_auto_toolbar_icon_scale(new_scale);
}

void GLCanvas3D::_render_overlays()
{
    glsafe(::glDisable(GL_DEPTH_TEST));

    _check_and_update_toolbar_icon_scale();

    _render_assemble_control();
    _render_assemble_info();

    _render_separator_toolbar_right();
    _render_separator_toolbar_left();
    _render_main_toolbar();
    _render_collapse_toolbar();
    _render_assemble_view_toolbar();
    //BBS: GUI refactor: GLToolbar
    _render_imgui_select_plate_toolbar();
    _render_return_toolbar();
    // BBS
    //_render_view_toolbar();
    _render_paint_toolbar();

    //BBS: GUI refactor: GLToolbar
    //move gizmos behind of main
    _render_gizmos_overlay();

    if (m_layers_editing.last_object_id >= 0 && m_layers_editing.object_max_z() > 0.0f)
        m_layers_editing.render_overlay(*this);

	auto curr_plate = wxGetApp().plater()->get_partplate_list().get_curr_plate();
    auto curr_print_seq = curr_plate->get_real_print_seq();
    const Print* print = fff_print();
    bool sequential_print = (curr_print_seq == PrintSequence::ByObject) || print->config().print_order == PrintOrder::AsObjectList;
    std::vector<const ModelInstance*> sorted_instances;
    if (sequential_print) {
        if (print) {
            for (const PrintObject *print_object : print->objects())
            {
                for (const PrintInstance &instance : print_object->instances())
                {
                    sorted_instances.emplace_back(instance.model_instance);
                }
            }
        }
        /*for (ModelObject* model_object : m_model->objects)
            for (ModelInstance* model_instance : model_object->instances) {
                sorted_instances.emplace_back(model_instance);
            }*/
    }
    m_labels.render(sorted_instances);
    m_center_of_mass.render_details(*this);

    _render_3d_navigator();
    _render_view_options();
    _render_page_tabs();
}

void GLCanvas3D::_render_style_editor()
{
    bool show_style_editor = true;
    ImGui::Begin("ImGui Style Editor", &show_style_editor);
    // You can pass in a reference ImGuiStyle structure to compare to, revert to and save to
    // (without a reference style pointer, we will use one compared locally as a reference)

    ImGui::PushItemWidth(ImGui::GetWindowWidth() * 0.50f);
    ImGui::ShowFontSelector("Fonts##Selector");
    ImGui::Separator();

    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_None))
    {
        if (ImGui::BeginTabItem("Colors"))
        {
            static int output_dest = 0;
            static bool output_only_modified = false;
            if (ImGui::Button("Export"))
            {
                if (output_dest == 0)
                    ImGui::LogToClipboard();
                else
                    ImGui::LogToTTY();

                ImGui::LogText("RenderColors:" IM_NEWLINE);
                for (int i = 0; i < RenderCol_Count; i++)
                {
                    const ImVec4& col = RenderColor::colors[i];
                    const char* name = GetRenderColName(i);
                    if (!output_only_modified || memcmp(&col, &RenderColor::colors[i], sizeof(ImVec4)) != 0)
                        ImGui::LogText("RenderColor::colors[%s]%*s= ImVec4(%.2ff, %.2ff, %.2ff, %.2ff);" IM_NEWLINE,
                            name, 23 - (int)strlen(name), "", col.x, col.y, col.z, col.w);
                }
                ImGui::LogFinish();
            }
            ImGui::SameLine(); ImGui::SetNextItemWidth(120); ImGui::Combo("##output_type", &output_dest, "To Clipboard\0To TTY\0");
            ImGui::SameLine(); ImGui::Checkbox("Only Modified Colors", &output_only_modified);

            static ImGuiTextFilter filter;
            filter.Draw("Filter colors", ImGui::GetFontSize() * 16);

            static ImGuiColorEditFlags alpha_flags = 0;
            if (ImGui::RadioButton("Opaque", alpha_flags == ImGuiColorEditFlags_None)) { alpha_flags = ImGuiColorEditFlags_None; } ImGui::SameLine();
            if (ImGui::RadioButton("Alpha", alpha_flags == ImGuiColorEditFlags_AlphaPreview)) { alpha_flags = ImGuiColorEditFlags_AlphaPreview; } ImGui::SameLine();
            if (ImGui::RadioButton("Both", alpha_flags == ImGuiColorEditFlags_AlphaPreviewHalf)) { alpha_flags = ImGuiColorEditFlags_AlphaPreviewHalf; } ImGui::SameLine();
            ImGui::TextDisabled("(?)");
            if (ImGui::IsItemHovered())
            {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
                ImGui::TextUnformatted("In the color list:\n"
                "Left-click on color square to open color picker,\n"
                    "Right-click to open edit options menu.");
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::BeginChild("##colors", ImVec2(0, 0), true, ImGuiWindowFlags_AlwaysVerticalScrollbar | ImGuiWindowFlags_AlwaysHorizontalScrollbar | ImGuiWindowFlags_NavFlattened);
            ImGui::PushItemWidth(-160);
            for (int i = 0; i < RenderCol_Count; i++)
            {
                const char* name = GetRenderColName(i);
                if (!filter.PassFilter(name))
                    continue;
                ImGui::PushID(i);
                ImGui::ColorEdit4("##color", (float*)&RenderColor::colors[i], ImGuiColorEditFlags_AlphaBar | alpha_flags);
                // Tips: in a real user application, you may want to merge and use an icon font into the main font,
                // so instead of "Save"/"Revert" you'd use icons!
                // Read the FAQ and docs/FONTS.md about using icon fonts. It's really easy and super convenient!
                ImGui::SameLine(0.0f, 3.0f);
                if (ImGui::Button("Set")) {
                    GLVolume::update_render_colors();
                    PartPlate::update_render_colors();
                    GLGizmoBase::update_render_colors();
                    GLCanvas3D::update_render_colors();
                    Bed3D::update_render_colors();
                }
                ImGui::SameLine(0.0f, 3.0f);
                ImGui::TextUnformatted(name);
                ImGui::PopID();
            }
            ImGui::PopItemWidth();
            ImGui::EndChild();

            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }

    ImGui::PopItemWidth();
    ImGui::End();
}

void GLCanvas3D::_render_volumes_for_picking(const Camera& camera) const
{
    GLShaderProgram* shader = wxGetApp().get_shader("flat_clip");
    if (shader == nullptr)
        return;

    // do not cull backfaces to show broken geometry, if any
    glsafe(::glDisable(GL_CULL_FACE));

    const Transform3d& view_matrix = camera.get_view_matrix();
    for (size_t type = 0; type < 2; ++ type) {
        GLVolumeWithIdAndZList to_render = volumes_to_render(m_volumes.volumes, (type == 0) ? GLVolumeCollection::ERenderType::Opaque : GLVolumeCollection::ERenderType::Transparent, view_matrix);
        for (const GLVolumeWithIdAndZ& volume : to_render)
	        if (!volume.first->disabled && !volume.first->ghost && (volume.first->composite_id.volume_id >= 0 || m_render_sla_auxiliaries)) {
		        // Object picking mode. Render the object with a color encoding the object index.
                // we reserve color = (0,0,0) for occluders (as the printbed)
                // so we shift volumes' id by 1 to get the proper color
                //BBS: remove the bed picking logic
                const unsigned int id = volume.second.first;
                //const unsigned int id = 1 + volume.second.first;
                volume.first->model.set_color(picking_decode(id));
                shader->start_using();
                shader->set_uniform("view_model_matrix", view_matrix * volume.first->world_matrix());
                shader->set_uniform("projection_matrix", camera.get_projection_matrix());
                shader->set_uniform("volume_world_matrix", volume.first->world_matrix());
                shader->set_uniform("z_range", m_volumes.get_z_range());
                shader->set_uniform("clipping_plane", m_volumes.get_clipping_plane());
                volume.first->picking = true;
                volume.first->render();
                volume.first->picking = false;
                shader->stop_using();
	        }
	}

    glsafe(::glEnable(GL_CULL_FACE));
}

void GLCanvas3D::_render_current_gizmo() const
{
    //BBS update inv_zoom
    GLGizmoBase::INV_ZOOM = (float)wxGetApp().plater()->get_camera().get_inv_zoom();
    m_gizmos.render_current_gizmo();
}

//BBS: GUI refactor: GLToolbar adjust
//move the size calc to GLCanvas
void GLCanvas3D::_render_gizmos_overlay()
{
/*#if ENABLE_RETINA_GL
//     m_gizmos.set_overlay_scale(m_retina_helper->get_scale_factor());
    const float scale = m_retina_helper->get_scale_factor()*wxGetApp().toolbar_icon_scale();
    m_gizmos.set_overlay_scale(scale); //! #ys_FIXME_experiment
#else
//     m_gizmos.set_overlay_scale(m_canvas->GetContentScaleFactor());
//     m_gizmos.set_overlay_scale(wxGetApp().em_unit()*0.1f);
    const float size = int(GLGizmosManager::Default_Icons_Size * wxGetApp().toolbar_icon_scale());
    m_gizmos.set_overlay_icon_size(size); //! #ys_FIXME_experiment
#endif */ /* __WXMSW__ */
    m_gizmos.render_overlay();

    if (m_gizmo_highlighter.m_render_arrow)
    {
        m_gizmos.render_arrow(*this, m_gizmo_highlighter.m_gizmo_type);
    }
}

float GLCanvas3D::get_top_toolbar_width() const
{
    return m_main_toolbar.get_width() + m_separator_toolbar.get_width() + m_gizmos.get_scaled_total_width() + m_assemble_view_toolbar.get_width();
}

float GLCanvas3D::get_top_toolbar_height() const
{
    return std::max({ (float)m_main_toolbar.get_height(), m_gizmos.get_scaled_total_height(), (float)m_assemble_view_toolbar.get_height() });
}

int GLCanvas3D::get_main_toolbar_offset() const
{
    const float covered_left           = get_covered_left(m_toolbars_top, get_toolbars_bottom());
    const float cnv_width              = float(get_canvas_size().get_width()) - covered_left - get_covered_right(m_toolbars_top, get_toolbars_bottom());
    const float collapse_toolbar_width = get_collapse_toolbar_width() * 2;
    const float toolbar_total_width    = get_top_toolbar_width() + collapse_toolbar_width;

    if (cnv_width < toolbar_total_width) {
        return covered_left + (is_collapse_toolbar_on_left() ? collapse_toolbar_width : 0);
    } else {
        const float offset = (cnv_width - toolbar_total_width) / 2;
        return covered_left + (is_collapse_toolbar_on_left() ? offset + collapse_toolbar_width : offset);
    }
}

//BBS: GUI refactor: GLToolbar adjust
//when rendering, {0, 0} is at the center, left-up is -0.5, 0.5, right-up is 0.5, -0.5
void GLCanvas3D::_render_main_toolbar()
{
    if (!m_main_toolbar.is_enabled())
        return;

    const Size cnv_size = get_canvas_size();
    const float top = 0.5f * (float)cnv_size.get_height() - m_toolbars_top;

    const float left = -0.5f * cnv_size.get_width() + get_main_toolbar_offset();
    m_main_toolbar.set_position(top, left);
    m_main_toolbar.render(*this);
    if (m_toolbar_highlighter.m_render_arrow)
        m_main_toolbar.render_arrow(*this, m_toolbar_highlighter.m_toolbar_item);
}

//BBS: GUI refactor: GLToolbar adjust
//when rendering, {0, 0} is at the center, {-0.5, 0.5} at the left-up
void GLCanvas3D::_render_imgui_select_plate_toolbar()
{
    const float list_right = m_plate_list_right;
    m_plate_list_right     = 0.f;
    if (!m_sel_plate_toolbar.is_enabled()) {
        if (!m_render_preview)
            m_render_preview = true;
        return;
    }

    IMToolbarItem* all_plates_stats_item = m_sel_plate_toolbar.m_all_plates_stats_item;

    PartPlateList& plate_list = wxGetApp().plater()->get_partplate_list();
    size_t         sliced_plates_cnt = 0; // ORCA make it accesable for other conditions

    // Edge: the states are the plates' own, not the buttons': the plates can have changed since the buttons were made
    // (_update_imgui_select_plate_toolbar() makes them anew at the next idle event).
    std::vector<PlateButtons::PlateState> plate_states;
    for (int i = 0; i < plate_list.get_plate_count(); i++) {
        PartPlate* plate = plate_list.get_plate(i);
        const bool valid = plate->is_slice_result_valid();
        // is_plate_sliceable() is not free: asked only for a plate without a result.
        plate_states.push_back(PlateButtons::plate_state(valid, plate->is_slice_result_ready_for_print(),
                                                         valid || wxGetApp().plater()->is_plate_sliceable(i), plate->get_slicing_percent()));
    }
    const int button_count = int(std::min(m_sel_plate_toolbar.m_items.size(), plate_states.size()));
    for (int i = 0; i < button_count; i++) {
        IMToolbarItem* item = m_sel_plate_toolbar.m_items[i];
        item->selected      = i == plate_list.get_curr_plate_index() && !all_plates_stats_item->selected;
        item->percent       = plate_states[i].percent;
        item->slice_state   = plate_states[i].state;
    }
    if (m_sel_plate_toolbar.show_stats_item) {
        all_plates_stats_item->percent = 0.0f;
        const std::vector<PartPlate*> nonempty_plate_list = plate_list.get_nonempty_plate_list();
        const std::vector<const GCodeProcessorResult*> nonempty_plate_results = plate_list.get_nonempty_plates_slice_results();

        for (PartPlate* plate : nonempty_plate_list) {
            if (plate->is_slice_result_valid() && plate->is_slice_result_ready_for_print())
                sliced_plates_cnt++;
        }
        if (!nonempty_plate_list.empty())
            all_plates_stats_item->percent = static_cast<float>(sliced_plates_cnt) / static_cast<float>(nonempty_plate_list.size()) * 100.0f;

        if (all_plates_stats_item->percent == 0.0f)
            all_plates_stats_item->slice_state = IMToolbarItem::SliceState::UNSLICED;
        else if (sliced_plates_cnt == nonempty_plate_list.size())
            all_plates_stats_item->slice_state = IMToolbarItem::SliceState::SLICED;
        else if (all_plates_stats_item->percent < 100.0f)
            all_plates_stats_item->slice_state = IMToolbarItem::SliceState::SLICING;

        for (const PlateButtons::PlateState& plate_state : plate_states) {
            if (plate_state.state == IMToolbarItem::SliceState::SLICE_FAILED) {
                all_plates_stats_item->slice_state = IMToolbarItem::SliceState::SLICE_FAILED;
                all_plates_stats_item->selected = false;
                break;
            }
        }

        // Changing parameters does not invalid all plates, need extra logic to validate
        bool gcode_result_valid = true;
        for (const GCodeProcessorResult* gcode_result : nonempty_plate_results) {
            if (gcode_result == nullptr || !gcode_result->has_slice_moves()) {
                gcode_result_valid = false;
                break;
            }
        }
        if (all_plates_stats_item->selected && all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICED && gcode_result_valid) {
            m_gcode_viewer.render_all_plates_stats(nonempty_plate_results);
            m_render_preview = false;
        }
        else{
            m_gcode_viewer.render_all_plates_stats(nonempty_plate_results, false);
            m_render_preview = true;
        }
    }else
        m_render_preview = true;

    // places the toolbar on the top_left corner of the 3d scene
    float f_scale = get_scale();
    #ifdef WIN32
        const int dpi = get_dpi_for_window(wxGetApp().GetTopWindow());
        f_scale *= (float) dpi / (float) DPI_DEFAULT;
    #endif // WIN32
    Size cnv_size = get_canvas_size();
    auto canvas_w = float(cnv_size.get_width());
    auto canvas_h = float(cnv_size.get_height());

    bool is_hovered = false;

    m_sel_plate_toolbar.set_icon_size(100.0f * f_scale, 100.0f * f_scale);

    float button_width = m_sel_plate_toolbar.icon_width;
    float button_height = m_sel_plate_toolbar.icon_height;

    float frame_padding = 1.0f * f_scale;
    float margin_size = 4.0f * f_scale;
    float button_margin = frame_padding;

    const float y_offset = m_toolbars_top + (is_collapse_toolbar_on_left() ? get_collapse_toolbar_height() + 5 : 0);
    // Make sure the window does not overlap the 3d navigator
    auto window_height_max = get_panels_bottom() - y_offset;
    if (wxGetApp().show_3d_navigator()) {
        window_height_max -= (128 * f_scale + 5);
    }

    // ORCA simplify and correct window size and margin calculations and get values from style
    ImGuiWrapper& imgui = *wxGetApp().imgui();

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 8.0f) * f_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,   ImVec2(4.0f, 4.0f) * f_scale);

    int item_count           = button_count + (m_sel_plate_toolbar.show_stats_item ? 1 : 0);
    float window_height_calc = (item_count * (button_height + (margin_size + button_margin) * 2.0f) + (item_count - 1) * ImGui::GetStyle().ItemSpacing.y + ImGui::GetStyle().WindowPadding.y * 2.0f);
    bool  show_scroll        = m_sel_plate_toolbar.is_display_scrollbar && (window_height_calc > window_height_max);
    float scrollbar_size     = 10.0f * f_scale ;
    float window_height      = std::min(window_height_calc, window_height_max);
    float window_width       = button_width + (margin_size + button_margin + ImGui::GetStyle().WindowPadding.x) * 2 + (show_scroll ? scrollbar_size : 0);

    ImVec4 window_bg     = m_is_dark ? ImVec4(.13f, .13f, .15f, .5f) : ImVec4(1.f, 1.f, 1.f, .7f);
    ImVec4 button_active = ImGuiWrapper::COL_ORCA; // ORCA: Use orca color for selected sliced plate border
    ImVec4 button_hover  = ImVec4(0.67f, 0.67f, 0.67, m_is_dark ? .6f : 1.0f);
    ImVec4 scroll_col    = ImVec4(0.77f, 0.77f, 0.77f, m_is_dark ? .6f : 1.0f);
    ImU32  plate_bg      = m_is_dark ? IM_COL32(255, 255, 255, 10) : IM_COL32(0, 0, 0, 10);
    ImU32  plate_dim     = m_is_dark ? IM_COL32(30, 30, 30, 100) : IM_COL32(0, 0, 0, 50);
    float  button_radius = 1.0f * f_scale;
    //ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.f, 0.f, 0.f, 1.0f));
    //use white text as the background switch to black
    ImGui::PushStyleColor(ImGuiCol_Text, m_is_dark ? ImVec4(.9f, .9f, .9f, 1) : ImVec4(.3f, .3f, .3f, 1)); // ORCA Plate number text > Add support for dark mode
    ImGui::PushStyleColor(ImGuiCol_WindowBg, window_bg);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.f, 0.f, 0.f, 0.f)); // ORCA using background color with opacity creates a second color. This prevents secondary color
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, scroll_col);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, scroll_col);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, scroll_col);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, button_active);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, button_hover);

    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, scrollbar_size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, show_scroll ? (4.0f * f_scale) : (button_radius + margin_size + frame_padding + ImGui::GetStyle().WindowPadding.x));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, button_radius + margin_size);

    const float covered_left = m_page_tabs.inset(SettingsPageTabs::Side::Left) + get_covered_left(y_offset, y_offset + window_height);
    imgui.set_next_window_pos(covered_left + 5.0f * f_scale, canvas_h * 0 + y_offset, ImGuiCond_Always, 0, 0); // ORCA Add slight gap on left edge so toolbar looks like floating and it creates separation with sidebar
    imgui.set_next_window_size(window_width, window_height, ImGuiCond_Always);
    m_plate_list_right = covered_left + 5.0f * f_scale + window_width;
    if (m_plate_list_right != list_right && m_preview_panels.left)
        request_extra_frame();

    if (show_scroll)
        imgui.begin(_L("Select Plate"), ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);
    else
        imgui.begin(_L("Select Plate"), ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);
    ImGui::SetWindowFontScale(1.2f);

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f * f_scale);

    ImVec2 size = ImVec2(button_width, button_height); // Size of the image we want to make visible
    ImVec4 bg_col = ImVec4(128.0f, 128.0f, 128.0f, 0.0f);
    ImVec4 tint_col = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);               // No tint
    ImVec2 margin = ImVec2(margin_size, margin_size);

    if(m_sel_plate_toolbar.show_stats_item)
    {
        // draw image
        ImVec2 button_start_pos = ImGui::GetCursorScreenPos();

        if (all_plates_stats_item->selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, button_active);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, button_active);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, button_active);
        }
        else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(128.0f, 128.0f, 128.0f, 0.0f));
            if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_Button));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::GetStyleColorVec4(ImGuiCol_Button));
            }
            else {
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, button_hover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, button_hover);
            }
        }

        ImVec4 text_clr = m_is_dark ? ImVec4(.9f, .9f, .9f, 1) : ImVec4(.3f, .3f, .3f, 1);;
        ImTextureID btn_texture_id;
        if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::UNSLICED || all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICING){
            btn_texture_id = (ImTextureID)(intptr_t)(m_process->running() ? all_plates_stats_item->image_slicing.get_id() : all_plates_stats_item->image_idle.get_id());
        } else if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
            btn_texture_id = (ImTextureID)(intptr_t)(all_plates_stats_item->image_failed.get_id());
        } else {
            btn_texture_id = (ImTextureID)(intptr_t)(all_plates_stats_item->image_stats.get_id());
        }

        if (ImGui::ImageButton2(btn_texture_id, size, {0,0}, {1,1}, frame_padding, bg_col, tint_col, margin)) {
            if (all_plates_stats_item->slice_state != IMToolbarItem::SliceState::SLICE_FAILED) {
                if (m_process && !m_process->running()) {
                    for (int i = 0; i < m_sel_plate_toolbar.m_items.size(); i++) {
                        m_sel_plate_toolbar.m_items[i]->selected = false;
                    }
                    all_plates_stats_item->selected = true;
                    wxGetApp().plater()->update(true, true);
                    wxCommandEvent evt = wxCommandEvent(EVT_GLTOOLBAR_SLICE_ALL);
                    wxPostEvent(wxGetApp().plater(), evt);
                }
            }
        }

        ImGui::PopStyleColor(3);

        ImVec2 start_pos = ImVec2(button_start_pos.x + frame_padding + margin.x, button_start_pos.y + frame_padding + margin.y);

        // ORCA add more useful information about slicing process and use progress bar on stats button
        std::string text_top;
        std::string text_bottom;
        ImVec2 bar_size         = ImVec2(size.x - margin.x * 2, 5.0f * f_scale);
        ImVec2 bar_bg_bgn       = start_pos + ImVec2(margin.x, size.y - bar_size.y - margin.y);
        ImVec2 bar_bg_end       = bar_bg_bgn + bar_size;
        int    total_plates_cnt = plate_list.get_nonempty_plate_list().size();
        ImGui::GetWindowDrawList()->AddRectFilled(start_pos, start_pos + size, plate_bg, button_radius); // Button background

        if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::UNSLICED || all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICING) {
            float bar_current_perc_pos  = 0;
            float bar_total_perc_pos    = all_plates_stats_item->percent * (bar_size.x / 100.0f);
            if (m_process->running()) {
                // Edge: looked up among all plates. This went over the first total_plates_cnt buttons, the number of plates
                // with objects: past the end of a list that lacked a new plate, and short of a plate behind an empty one.
                const PlateButtons::SlicingPlate slicing = PlateButtons::slicing_plate(plate_states, plate_list.get_curr_plate_index());
                if (total_plates_cnt > 0)
                    bar_current_perc_pos = slicing.percent * (bar_size.x / total_plates_cnt / 100.0f);
                text_top = _u8L("Slicing") + ": " + std::to_string(slicing.plate + 1);
            } else {
                text_top = _u8L("Slice all");
            }
            text_bottom = std::to_string(sliced_plates_cnt) + " / " + std::to_string(total_plates_cnt);
            ImVec2 bar_fg_end = ImVec2(bar_bg_bgn.x + bar_total_perc_pos + bar_current_perc_pos, bar_bg_end.y);
            ImGui::GetWindowDrawList()->AddRectFilled(bar_bg_bgn, bar_bg_end, IM_COL32(128, 128, 128, 255), bar_size.y); // BAR BACKGROUND
            ImGui::GetWindowDrawList()->AddRectFilled(bar_bg_bgn, bar_fg_end, IM_COL32(0, 150, 136, 255),   bar_size.y); // BAR PROGRESS
        }
        else if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
            text_top    = _u8L("Failed");
            text_bottom = std::to_string(sliced_plates_cnt) + " / " + std::to_string(total_plates_cnt);
            ImGui::GetWindowDrawList()->AddRectFilled(bar_bg_bgn, bar_bg_end, IM_COL32(225, 74, 74, 255),   bar_size.y);
        }
        else if (all_plates_stats_item->slice_state == IMToolbarItem::SliceState::SLICED) {
            text_top    = _u8L("All Plates");
            text_bottom = _u8L("Stats");
        }

        // draw text
        GImGui->FontSize = 15.0f * f_scale;
        ImGui::PushStyleColor(ImGuiCol_Text, text_clr);
        ImVec2 text_size = ImGui::CalcTextSize(text_top.c_str());
        ImVec2 text_start_pos = ImVec2(start_pos.x + (button_width - text_size.x) / 2, start_pos.y + 3.0f * button_height / 5.0f);
        ImGui::RenderText(text_start_pos, text_top.c_str());
        text_size = ImGui::CalcTextSize(text_bottom.c_str());
        text_start_pos = ImVec2(start_pos.x + (button_width - text_size.x) / 2, text_start_pos.y + ImGui::GetTextLineHeight());
        ImGui::RenderText(text_start_pos, text_bottom.c_str());
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(1.2f);
    }

    for (int i = 0; i < button_count; i++) {
        IMToolbarItem* item = m_sel_plate_toolbar.m_items[i];

        // draw image
        ImVec2 button_start_pos = ImGui::GetCursorScreenPos();
        ImGui::PushID(i);
        ImVec2 uv0 = ImVec2(0.0f, 1.0f);    // UV coordinates for lower-left
        ImVec2 uv1 = ImVec2(1.0f, 0.0f);    // UV coordinates in our texture

        auto button_pos = ImGui::GetCursorPos();
        ImGui::SetCursorPos(button_pos + margin);

        ImGui::Image(item->texture_id, size, uv0, uv1, tint_col);

        ImGui::SetCursorPos(button_pos);

        // invisible button
        auto button_size = size + margin + margin + ImVec2(2 * frame_padding, 2 * frame_padding);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f * f_scale);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.0f, .0f, .0f, .0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(.0f, .0f, .0f, .0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(.0f, .0f, .0f, .0f));
        if (item->selected) {
            ImGui::PushStyleColor(ImGuiCol_Border, button_active);
        }
        else {
            // Translate window pos to abs pos, also account for the window scrolling
            auto hover_rect = button_pos + ImGui::GetWindowPos() - ImGui::GetCurrentWindow()->Scroll;
            if (ImGui::IsMouseHoveringRect(hover_rect, hover_rect + button_size)) {
                ImGui::PushStyleColor(ImGuiCol_Border, button_hover);
            }
            else {
                ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(.0f, .0f, .0f, .0f));
            }
        }
        if(ImGui::Button("##invisible_button", button_size)){
            if (m_process && !m_process->running()) {
                all_plates_stats_item->selected = false;
                item->selected = true;
                // begin to slicing plate
                if (item->slice_state != IMToolbarItem::SliceState::SLICED)
                    wxGetApp().plater()->update(true, true);
                wxCommandEvent* evt = new wxCommandEvent(EVT_GLTOOLBAR_SELECT_SLICED_PLATE);
                evt->SetInt(i);
                wxQueueEvent(wxGetApp().plater(), evt);
            }
        }
        ImGui::PopStyleColor(4);
        ImGui::PopStyleVar();

        ImVec2 start_pos = ImVec2(button_start_pos.x + frame_padding + margin.x, button_start_pos.y + frame_padding + margin.y);
        if (item->slice_state == IMToolbarItem::SliceState::UNSLICED) {
            ImVec2 size = ImVec2(button_width, button_height);
            ImVec2 end_pos = ImVec2(start_pos.x + size.x, start_pos.y + size.y);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, end_pos, plate_dim, button_radius);
        } else if (item->slice_state == IMToolbarItem::SliceState::SLICING) {
            ImVec2 size = ImVec2(button_width, button_height * item->percent / 100.0f);
            ImVec2 rect_start_pos = ImVec2(start_pos.x, start_pos.y + size.y);
            ImVec2 rect_end_pos = ImVec2(start_pos.x + button_width, start_pos.y + button_height);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, rect_end_pos, plate_bg, button_radius);
            ImGui::GetWindowDrawList()->AddRectFilled(rect_start_pos, rect_end_pos, plate_dim, button_radius);
        } else if (item->slice_state == IMToolbarItem::SliceState::SLICE_FAILED) {
            // Draw exclamation mark that matches with icon
            ImVec2 end_pos = ImVec2(start_pos.x + button_width, start_pos.y + button_height);
            ImVec2 center  = ImVec2(start_pos.x + button_width/2, start_pos.y + button_height/2);
            auto draw_list =ImGui::GetWindowDrawList();
            auto clr = m_is_dark ? IM_COL32(60, 44, 48, 255) : IM_COL32(202, 186, 186, 255);
            draw_list->AddRectFilled(start_pos, end_pos, IM_COL32(64, 1, 1, 64), button_radius);
            draw_list->AddCircleFilled(center, 14.f * f_scale,IM_COL32(225, 74, 74, 255));
            draw_list->AddRectFilled(center - ImVec2(2.f, 10.f) * f_scale, center + ImVec2(2.f, 4.f) * f_scale, clr, 2.f * f_scale);
            draw_list->AddCircleFilled(center + ImVec2(0, 8.f * f_scale),2.f * f_scale, clr);
        } else if (item->slice_state == IMToolbarItem::SliceState::SLICED) {
            ImVec2 size = ImVec2(button_width, button_height);
            ImVec2 end_pos = ImVec2(start_pos.x + size.x, start_pos.y + size.y);
            ImGui::GetWindowDrawList()->AddRectFilled(start_pos, end_pos, plate_bg, button_radius);
        }

        // draw text
        GImGui->FontSize = 18.0f * f_scale; // ORCA fix font scaling
        ImVec2 text_start_pos = ImVec2(start_pos.x + 4.0f * f_scale, start_pos.y + 2.0f * f_scale); // ORCA move close to corner to prevent overlapping with preview
        ImGui::RenderText(text_start_pos, std::to_string(i + 1).c_str());
        ImGui::SetWindowFontScale(1.2f); // ORCA fix font scaling

        ImGui::PopID();
    }
    ImGui::SetWindowFontScale(1.0f);
    ImGui::PopStyleColor(8);
    ImGui::PopStyleVar(7);

    // Also keep the scrollbar visible while it is being dragged (the mouse is captured, so it may leave the window)
    const bool is_scrollbar_active_drag = GImGui != nullptr && ImGui::GetIO().MouseDown[0] && GImGui->ActiveId != 0 && GImGui->ActiveIdWindow == ImGui::GetCurrentWindow();

    if (ImGui::IsWindowHovered() || is_hovered || is_scrollbar_active_drag) {
        m_sel_plate_toolbar.is_display_scrollbar = true;
    } else {
        m_sel_plate_toolbar.is_display_scrollbar = false;
    }

    imgui.end();
    m_sel_plate_toolbar.is_render_finish = true;
}

//BBS: GUI refactor: GLToolbar adjust
//when rendering, {0, 0} is at the center, {-0.5, 0.5} at the left-up
void GLCanvas3D::_render_assemble_view_toolbar() const
{
    if (!m_assemble_view_toolbar.is_enabled())
        return;

    const Size cnv_size = get_canvas_size();
    const float gizmo_width = m_gizmos.get_scaled_total_width();
    const float separator_width = m_separator_toolbar.get_width();
    const float top = 0.5f * (float)cnv_size.get_height() - m_toolbars_top;
    const float main_toolbar_left = -0.5f * cnv_size.get_width() + get_main_toolbar_offset();
    const float left = main_toolbar_left + (m_main_toolbar.get_width() + gizmo_width + separator_width);

    m_assemble_view_toolbar.set_position(top, left);
    m_assemble_view_toolbar.render(*this);
}

void GLCanvas3D::_render_return_toolbar() const
{
    if (!m_return_toolbar.is_enabled())
        return;

    float font_size = ImGui::GetFontSize();
    ImVec2 real_size = ImVec2(font_size * 4, font_size * 1.7);
    ImVec2 button_icon_size = ImVec2(font_size * .55, font_size * 1.1); // ORCA

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    Size cnv_size = get_canvas_size();
    auto canvas_w = float(cnv_size.get_width());
    auto canvas_h = float(cnv_size.get_height());
    float window_width = real_size.x + button_icon_size.x + imgui.scaled(2.0f);
    float window_height = button_icon_size.y + imgui.scaled(2.0f);
    float window_pos_x = get_covered_left(m_toolbars_top, get_toolbars_bottom()) + 30.0f + (is_collapse_toolbar_on_left() ? (get_collapse_toolbar_width() + 5.f) : 0);
    float window_pos_y = m_toolbars_top + 14.0f;

    imgui.set_next_window_pos(window_pos_x, window_pos_y, ImGuiCond_Always, 0, 0);
#ifdef __WINDOWS__
    imgui.set_next_window_size(window_width, window_height, ImGuiCond_Always);
#endif

    ImVec4 fg_color = m_is_dark ? ImVec4(1.f, 1.f, 1.f, 0.88f) : ImVec4(50 / 255.f, 58 / 255.f, 61 / 255.f, 1.f);
    ImVec4 bg_color = m_is_dark ? ImGuiWrapper::COL_TOOLBAR_BG_DARK : ImGuiWrapper::COL_TOOLBAR_BG;
    ImVec4 bg_color_hover = bg_color +  (m_is_dark ? ImVec4(.03f, .03f, .03f, 0) : ImVec4(-.02f, -.02f, -.02f, 0));

    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 18.0f);
    ImGui::PushStyleColor(ImGuiCol_Button,        bg_color); // ORCA Toolbar color
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bg_color_hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  bg_color);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, fg_color);

    imgui.begin(_L("Assembly Return"), ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground
        | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);

    float button_width = 20;
    float button_height = 20;
    ImVec2 size = ImVec2(button_width, button_height); // Size of the image we want to make visible
    ImVec2 uv0 = ImVec2(0.0f, 0.0f);
    ImVec2 uv1 = ImVec2(1.0f, 1.0f);

    ImVec4 bg_col = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    ImVec4 tint_col = fg_color; // icon color
    ImVec2 margin = ImVec2(10.0f, 5.0f);

    if (ImGui::ImageTextButton(real_size,_utf8(L("Return")).c_str(), m_return_toolbar.get_return_texture_id(), button_icon_size, uv0, uv1, -1, bg_col, tint_col, margin)) {
        const_cast<GLGizmosManager*>(&m_gizmos)->reset_all_states();
        // Orca #13091: switching the view from inside the assembly canvas' own render/ImGui callback
        // tore the canvas down mid-frame. Defer the view switch + 3D reload to after the event returns.
        if (m_canvas != nullptr && !wxGetApp().is_closing()) {
            m_canvas->CallAfter([]() {
                auto& app = wxGetApp();
                if (app.is_closing())
                    return;

                auto* plater = app.plater();
                if (plater == nullptr)
                    return;

                plater->select_view_3D("3D");

                auto* view3d_canvas = plater->get_view3D_canvas3D();
                if (view3d_canvas == nullptr)
                    return;

                view3d_canvas->get_gizmos_manager().reset_all_states();
                view3d_canvas->reload_scene(true);
            });
        }
    }
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(1);

    imgui.end();
}

void GLCanvas3D::_render_separator_toolbar_right() const
{
    if (!m_separator_toolbar.is_enabled())
        return;

    const Size cnv_size = get_canvas_size();
    const float gizmo_width = m_gizmos.get_scaled_total_width();
    const float separator_width = m_separator_toolbar.get_width();
    const float top = 0.5f * (float)cnv_size.get_height() - m_toolbars_top;
    const float main_toolbar_left = -0.5f * cnv_size.get_width() + get_main_toolbar_offset();
    const float left = main_toolbar_left + (m_main_toolbar.get_width() + gizmo_width + separator_width / 2);

    m_separator_toolbar.set_position(top, left);
    m_separator_toolbar.render(*this,GLToolbarItem::SeparatorLine);
}

void GLCanvas3D::_render_separator_toolbar_left() const
{
    if (!m_separator_toolbar.is_enabled())
        return;

    const Size cnv_size = get_canvas_size();
    const float top = 0.5f * (float)cnv_size.get_height() - m_toolbars_top;
    const float main_toolbar_left = -0.5f * cnv_size.get_width() + get_main_toolbar_offset();
    const float left = main_toolbar_left + (m_main_toolbar.get_width());

    m_separator_toolbar.set_position(top, left);
    m_separator_toolbar.render(*this,GLToolbarItem::SeparatorLine);
}

// ORCA is mouse over the top toolbar area
bool GLCanvas3D::_is_mouse_over_top_toolbar(const Vec2d& mouse_pos) const
{
    float left, width, height;
    if (m_canvas_type == ECanvasType::CanvasAssembleView) {
        if (!m_gizmos.is_enabled() || m_gizmos.get_selectable_icons_cnt() == 0)
            return false;
        // same as GLGizmosManager::do_render_overlay()
        left   = m_paint_toolbar_right;
        width  = m_gizmos.get_scaled_total_width();
        height = m_gizmos.get_scaled_total_height();
    } else {
        if (!m_main_toolbar.is_enabled())
            return false;
        left   = (float)get_main_toolbar_offset();
        width  = get_top_toolbar_width();
        height = get_top_toolbar_height();
    }

    return left <= (float)mouse_pos.x() && (float)mouse_pos.x() <= left + width &&
           m_toolbars_top <= (float)mouse_pos.y() && (float)mouse_pos.y() <= m_toolbars_top + height;
}

void GLCanvas3D::_render_collapse_toolbar() const
{
    auto&      plater              = *wxGetApp().plater();
    const auto sidebar_docking_dir = plater.get_sidebar_docking_state();
    if (sidebar_docking_dir == Sidebar::None) {
        return;
    }

    GLToolbar& collapse_toolbar = plater.get_collapse_toolbar();

    const Size cnv_size = get_canvas_size();
    const float top  = 0.5f * (float)cnv_size.get_height() - m_toolbars_top;
    const float left = sidebar_docking_dir == Sidebar::Right ? 0.5f * (float) cnv_size.get_width() - get_covered_right(m_toolbars_top, get_toolbars_bottom()) - (float) collapse_toolbar.get_width() :
                                                               -0.5f * (float) cnv_size.get_width() + get_covered_left(m_toolbars_top, get_toolbars_bottom());

    collapse_toolbar.set_position(top, left);
    collapse_toolbar.render(*this);
}

//BBS reander assemble toolbar
void GLCanvas3D::_render_paint_toolbar() const
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView)
        return;
#if ENABLE_RETINA_GL
    float f_scale = m_retina_helper->get_scale_factor();
#else
    float f_scale = 1.0f;
#endif
    int em_unit = wxGetApp().display_em_unit() / 10;

    const std::vector<std::string> actual_colors = wxGetApp().plater()->get_extruder_colors_from_plater_config();
    const std::vector<unsigned int> display_filament_ids =
        get_ui_ordered_filament_ids(wxGetApp().plater(), actual_colors.size());
    std::vector<std::string> colors;
    colors.reserve(display_filament_ids.size());
    for (const unsigned int filament_id : display_filament_ids) {
        if (filament_id >= 1 && filament_id <= actual_colors.size())
            colors.emplace_back(actual_colors[filament_id - 1]);
    }

    const int extruder_num = int(colors.size());
    std::vector<std::string> filament_text_first_line;
    std::vector<std::string> filament_text_second_line;
    {
        auto preset_bundle = wxGetApp().preset_bundle;
        const size_t physical_count = preset_bundle ? preset_bundle->filament_presets.size() : 0;
        filament_text_first_line.reserve(colors.size());
        filament_text_second_line.reserve(colors.size());
        for (size_t display_idx = 0; display_idx < display_filament_ids.size(); ++display_idx) {
            const unsigned int actual_filament_id = display_filament_ids[display_idx];
            bool label_found = false;
            if (preset_bundle != nullptr && actual_filament_id >= 1 && actual_filament_id <= physical_count) {
                const std::string &filament_name = preset_bundle->filament_presets[size_t(actual_filament_id - 1)];
                for (auto iter = preset_bundle->filaments.lbegin(); iter != preset_bundle->filaments.end(); ++iter) {
                    if (filament_name.compare(iter->name) != 0)
                        continue;

                    std::string display_filament_type;
                    iter->config.get_filament_type(display_filament_type);
                    auto pos = display_filament_type.find(' ');
                    if (pos != std::string::npos) {
                        filament_text_first_line.push_back(display_filament_type.substr(0, pos));
                        filament_text_second_line.push_back(display_filament_type.substr(pos + 1));
                    } else {
                        filament_text_first_line.push_back(display_filament_type);
                        filament_text_second_line.push_back("");
                    }
                    label_found = true;
                    break;
                }
            }

            if (!label_found) {
                filament_text_first_line.push_back("Mixed");
                filament_text_second_line.push_back("Filament");
            }
        }
    }

    ImGuiWrapper& imgui = *wxGetApp().imgui();
    const float canvas_w = float(get_canvas_size().get_width());
    const ImVec2 button_size = ImVec2(64.0f, 48.0f) * f_scale * em_unit;
    const float spacing = 4.0f * em_unit * f_scale;
    float       return_button_margin = 130.0f * em_unit * f_scale;
    // Edge: between the sidebar's columns, with the gizmos on its right.
    const float covered_left = get_covered_left(m_toolbars_top, get_toolbars_bottom()), covered_right = get_covered_right(m_toolbars_top, get_toolbars_bottom());
    const float center       = 0.5f * (canvas_w + covered_left - covered_right);
    if (covered_left + covered_right > 0.f)
        return_button_margin = std::max(return_button_margin, m_gizmos.get_scaled_total_width() + 30.0f * em_unit * f_scale);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(spacing, spacing));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(spacing, 0));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, m_is_dark ? ImGuiWrapper::COL_TOOLBAR_BG_DARK : ImGuiWrapper::COL_TOOLBAR_BG); // ORCA Toolbar color

    imgui.set_next_window_pos(center, m_toolbars_top, ImGuiCond_Always, 0.5f, 0.0f);
    float constraint_window_width = std::max(canvas_w - covered_left - covered_right - 2 * return_button_margin, button_size.x + 2 * spacing);
    ImGui::SetNextWindowSizeConstraints({ 0, 0 }, { constraint_window_width, FLT_MAX });
    imgui.begin(_L("Paint Toolbar"), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const float cursor_y = ImGui::GetCursorPosY();
    const ImVec2 arrow_button_size = ImVec2(0.375f * button_size.x, ImGui::GetWindowHeight());
    const ImRect left_arrow_button = ImRect(ImGui::GetCurrentWindow()->Pos, ImGui::GetCurrentWindow()->Pos + arrow_button_size);
    const ImRect right_arrow_button = ImRect(ImGui::GetCurrentWindow()->Pos + ImGui::GetWindowSize() - arrow_button_size, ImGui::GetCurrentWindow()->Pos + ImGui::GetWindowSize());
    ImU32 left_arrow_button_color = IM_COL32(0, 0, 0, 0.4f * 255);
    ImU32 right_arrow_button_color = IM_COL32(0, 0, 0, 0.4f * 255);
    ImU32 arrow_color = IM_COL32(255, 255, 255, 255);
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    ImGuiContext& context = *GImGui;
    bool disabled = !wxGetApp().plater()->can_fillcolor();
    ColorRGBA rgba;

    for (int i = 0; i < extruder_num; i++) {
        if (i > 0)
            ImGui::SameLine();
        decode_color(colors[i], rgba);
        ImGui::PushStyleColor(ImGuiCol_Button, ImGuiWrapper::to_ImVec4(rgba));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGuiWrapper::to_ImVec4(rgba));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGuiWrapper::to_ImVec4(rgba));
        if (disabled)
            ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
        if (ImGui::Button(("##filament_button" + std::to_string(i)).c_str(), button_size)) {
            if (!ImGui::IsMouseHoveringRect(left_arrow_button.Min, left_arrow_button.Max) && !ImGui::IsMouseHoveringRect(right_arrow_button.Min, right_arrow_button.Max)) {
                const int actual_filament_id =
                    i < int(display_filament_ids.size()) ? int(display_filament_ids[size_t(i)]) : i + 1;
                wxPostEvent(m_canvas, IntEvent(EVT_GLTOOLBAR_FILLCOLOR, actual_filament_id));
            }
        }
        if (ImGui::IsItemHovered() && i < 9) {
            if (!ImGui::IsMouseHoveringRect(left_arrow_button.Min, left_arrow_button.Max) && !ImGui::IsMouseHoveringRect(right_arrow_button.Min, right_arrow_button.Max)) {
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 20.0f * f_scale, 10.0f * f_scale });
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 3.0f * f_scale);
                imgui.tooltip(_L("Shortcut Key ") + std::to_string(i + 1), ImGui::GetFontSize() * 20.0f);
                ImGui::PopStyleVar(2);
            }
        }
        ImGui::PopStyleColor(3);
        if (disabled)
            ImGui::PopItemFlag();
    }

    const float text_offset_y = 4.0f * em_unit * f_scale;
    for (int i = 0; i < extruder_num; i++) {
        decode_color(colors[i], rgba);
        float  gray       = 0.299 * rgba.r_uchar() + 0.587 * rgba.g_uchar() + 0.114 * rgba.b_uchar();
        ImVec4 text_color = gray < 80 ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : ImVec4(0, 0, 0, 1.0f);

        imgui.push_bold_font();
        ImVec2 number_label_size = ImGui::CalcTextSize(std::to_string(i + 1).c_str());
        ImGui::SetCursorPosY(cursor_y + text_offset_y);
        ImGui::SetCursorPosX(spacing + i * (spacing + button_size.x) + (button_size.x - number_label_size.x) / 2);
        ImGui::TextColored(text_color, "%s", std::to_string(i + 1).c_str());
        imgui.pop_bold_font();

        ImVec2 filament_first_line_label_size = ImGui::CalcTextSize(filament_text_first_line[i].c_str());
        ImGui::SetCursorPosY(cursor_y + text_offset_y + number_label_size.y);
        ImGui::SetCursorPosX(spacing + i * (spacing + button_size.x) + (button_size.x - filament_first_line_label_size.x) / 2);
        ImGui::TextColored(text_color, "%s", filament_text_first_line[i].c_str());

        ImVec2 filament_second_line_label_size = ImGui::CalcTextSize(filament_text_second_line[i].c_str());
        ImGui::SetCursorPosY(cursor_y + text_offset_y + number_label_size.y + filament_first_line_label_size.y);
        ImGui::SetCursorPosX(spacing + i * (spacing + button_size.x) + (button_size.x - filament_second_line_label_size.x) / 2);
        ImGui::TextColored(text_color, "%s", filament_text_second_line[i].c_str());
    }

    if (ImGui::GetWindowWidth() == constraint_window_width) {
        if (ImGui::IsMouseHoveringRect(left_arrow_button.Min, left_arrow_button.Max)) {
            left_arrow_button_color = IM_COL32(0, 0, 0, 0.64f * 255);
            if (context.IO.MouseClicked[ImGuiMouseButton_Left]) {
                ImGui::SetScrollX(ImGui::GetScrollX() - button_size.x);
                imgui.set_requires_extra_frame();
            }
        }
        draw_list->AddRectFilled(left_arrow_button.Min, left_arrow_button.Max, left_arrow_button_color);
        ImGui::BBLRenderArrow(draw_list, left_arrow_button.GetCenter() - ImVec2(draw_list->_Data->FontSize, draw_list->_Data->FontSize) * 0.5f, arrow_color, ImGuiDir_Left, 2.0f);

        if (ImGui::IsMouseHoveringRect(right_arrow_button.Min, right_arrow_button.Max)) {
            right_arrow_button_color = IM_COL32(0, 0, 0, 0.64f * 255);
            if (context.IO.MouseClicked[ImGuiMouseButton_Left]) {
                ImGui::SetScrollX(ImGui::GetScrollX() + button_size.x);
                imgui.set_requires_extra_frame();
            }
        }
        draw_list->AddRectFilled(right_arrow_button.Min, right_arrow_button.Max, right_arrow_button_color);
        ImGui::BBLRenderArrow(draw_list, right_arrow_button.GetCenter() - ImVec2(draw_list->_Data->FontSize, draw_list->_Data->FontSize) * 0.5f, arrow_color, ImGuiDir_Right, 2.0f);
    }

    m_paint_toolbar_right = center + 0.5f * (ImGui::GetWindowWidth() + 50.0f * em_unit * f_scale);
    imgui.end();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

float GLCanvas3D::_show_assembly_tooltip_information(float caption_max, float x, float y) const
{
    ImGuiWrapper *imgui     = wxGetApp().imgui();
    ImTextureID normal_id = m_gizmos.get_icon_texture_id(GLGizmosManager::MENU_ICON_NAME::IC_TOOLBAR_TOOLTIP);
    ImTextureID hover_id  = m_gizmos.get_icon_texture_id(GLGizmosManager::MENU_ICON_NAME::IC_TOOLBAR_TOOLTIP_HOVER);

    caption_max += imgui->calc_text_size(": "sv).x + 35.f;

    float  scale       = get_scale();
    ImVec2 button_size = ImVec2(25 * scale, 25 * scale); // ORCA: Use exact resolution will prevent blur on icon

    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0, ImGui::GetStyle().FramePadding.y});
    ImGui::ImageButton3(normal_id, hover_id, button_size);

    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip2(ImVec2(x, y));
        auto draw_text_with_caption = [&imgui, & caption_max](const wxString &caption, const wxString &text) {
            imgui->text_colored(ImGuiWrapper::COL_ACTIVE, caption);
            ImGui::SameLine(caption_max);
            imgui->text_colored(ImGuiWrapper::COL_WINDOW_BG, text);
        };

        for (const auto &t : std::array<std::string, 3>{"object_selection", "part_selection", "number_key"}) {
            draw_text_with_caption(m_assembly_view_desc.at(t + "_caption") + ": ", m_assembly_view_desc.at(t));
        }
        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar(2);
    auto same_line_size = button_size.x * 1.8;//with an space size
    ImGui::SameLine(same_line_size);
    same_line_size = imgui->calc_text_size("|"sv).x + same_line_size + imgui->calc_text_size("  "sv).x;
    imgui->text_colored(ImGuiWrapper::COL_ACTIVE, "|");
    ImGui::SameLine(same_line_size);
    return same_line_size;
}

//BBS
void GLCanvas3D::_render_assemble_control()
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView) {
        GLVolume::explosion_ratio = m_explosion_ratio = 1.0;
        return;
    }
    // Orca #13413: the assemble view data is gone while the assembly view is being torn down
    if (m_gizmos.m_assemble_view_data == nullptr)
        return;
    if (m_gizmos.get_current_type() == GLGizmosManager::EType::MmSegmentation) {
        m_gizmos.m_assemble_view_data->model_objects_clipper()->set_position(0.0, true);
        return;
    }

    ImGuiWrapper* imgui = wxGetApp().imgui();

    ImGuiWrapper::push_toolbar_style(get_scale());

    auto canvas_w = float(get_canvas_size().get_width());
    auto canvas_h = float(get_canvas_size().get_height());

    const float text_padding = 7.0f;
    const float text_size_x = std::max(imgui->calc_text_size(_L("Reset direction")).x + 2 * ImGui::GetStyle().FramePadding.x,
        std::max(imgui->calc_text_size(_L("Explosion Ratio")).x, imgui->calc_text_size(_L("Section View")).x));
    const float slider_width = 60.0f;
    const float value_size = imgui->calc_text_size("3.00"sv).x + text_padding * 2;
    const float item_spacing = imgui->get_item_spacing().x;
    ImVec2 window_padding = ImGui::GetStyle().WindowPadding;

    float center = canvas_w / 2, bottom = canvas_h - 10.0f * get_scale();
    // Edge: with columns of the sidebar over the view, the lowest place that is wide enough between them and beside the view cube.
    if (get_covered_left(0.5f * canvas_h) + get_covered_right(0.5f * canvas_h) > 0.f) {
        const Vec4f &last = m_assemble_control;
        float        cube = 128.0f * get_scale();
#ifdef WIN32
        cube *= float(get_dpi_for_window(wxGetApp().GetTopWindow())) / float(DPI_DEFAULT);
#endif // WIN32
        const float cube_bottom = _cube_place(cube, 2.5f * ImGui::GetFontSize(), 0.f).bottom;
        cube += 3.5f * ImGui::GetFontSize(); // its "Fit in all view" button
        const auto room_at = [&](float low) {
            const float left = get_covered_left(low - (last[3] - last[1]), low) + (low > cube_bottom - cube ? cube : 0.f);
            return std::pair<float, float>(left, canvas_w - get_covered_right(low - (last[3] - last[1]), low));
        };
        float low = bottom;
        while (low > 0.5f * canvas_h && room_at(low).second - room_at(low).first < last[2] - last[0])
            low -= 10.0f * get_scale();
        if (low > 0.5f * canvas_h)
            bottom = low;
        const auto [left, right] = room_at(bottom);
        center = 0.5f * (left + right);
    }
    imgui->set_next_window_pos(center, bottom, ImGuiCond_Always, 0.5f, 1.0f);
    imgui->begin(_L("Assemble Control"), ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar);
    const ImVec2 control_pos = ImGui::GetWindowPos(), control_size = ImGui::GetWindowSize();
    m_assemble_control = Vec4f(control_pos.x, control_pos.y, control_pos.x + control_size.x, control_pos.y + control_size.y);

    ImGui::AlignTextToFramePadding();
    float tip_icon_size;
    {
        float caption_max = 0.f;
        for (const auto &t : std::array<std::string, 3>{"object_selection", "part_selection", "number_key"}) {
            caption_max = std::max(caption_max, imgui->calc_text_size(m_assembly_view_desc.at(t + "_caption")).x);
        }
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float text_y =imgui->calc_text_size(_L("part selection")).y;
        float get_cur_x = pos.x;
        float get_cur_y = pos.y - ImGui::GetFrameHeight() - 4 * text_y;
        tip_icon_size =_show_assembly_tooltip_information(caption_max, get_cur_x, get_cur_y);
    }
    float same_line_width = tip_icon_size;
    {
        float clp_dist = m_gizmos.m_assemble_view_data->model_objects_clipper()->get_position();
        if (clp_dist == 0.f) {
            ImGui::AlignTextToFramePadding();
            imgui->text(_L("Section View"));
        }
        else {
            if (imgui->button(_L("Reset direction"))) {
                wxGetApp().CallAfter([this]() {
                    m_gizmos.m_assemble_view_data->model_objects_clipper()->set_position(-1., false);
                    });
            }
        }
        same_line_width += (text_size_x + item_spacing);
        ImGui::SameLine(same_line_width);
        ImGui::PushItemWidth(slider_width);
        bool view_slider_changed = imgui->bbl_slider_float_style("##clp_dist", &clp_dist, 0.f, 1.f, "%.2f", 1.0f, true);

        same_line_width += (slider_width + item_spacing);
        ImGui::SameLine(same_line_width);
        ImGui::PushItemWidth(value_size);
        bool view_input_changed = ImGui::BBLDragFloat("##clp_dist_input", &clp_dist, 0.05f, 0.0f, 0.0f, "%.2f");

        if (view_slider_changed || view_input_changed)
            m_gizmos.m_assemble_view_data->model_objects_clipper()->set_position(clp_dist, true);

        same_line_width += (value_size + item_spacing * 2);
    }
    {
        auto temp_x = imgui->calc_text_size(_L("Explosion Ratio")).x;
        ImGui::SameLine(same_line_width);
        ImGui::PushItemWidth(temp_x);
        imgui->text(_L("Explosion Ratio"));

        same_line_width +=   (temp_x + item_spacing);
        ImGui::SameLine(same_line_width);
        ImGui::PushItemWidth(slider_width);
        bool explosion_slider_changed = imgui->bbl_slider_float_style("##ratio_slider", &m_explosion_ratio, 1.0f, 3.0f, "%1.2f");

        same_line_width +=  (slider_width + item_spacing);
        ImGui::SameLine(same_line_width);
        ImGui::PushItemWidth(value_size);
        bool explosion_input_changed = ImGui::BBLDragFloat("##ratio_input", &m_explosion_ratio, 0.1f, 1.0f, 3.0f, "%1.2f");
        same_line_width    +=   (value_size + item_spacing*2);
    }
    {
        ImGui::SameLine(same_line_width);
        // input
        std::vector<std::string> modes = {_u8L("Object"), _u8L("Part")};
        int selection_idx = m_selection.get_volume_selection_mode() == Selection::Instance ? 0 : 1;
        auto label         = _u8L("Selection Mode") + ":" ;
        auto label_width   = imgui->calc_text_size(label).x ;
        auto item_width    = imgui->calc_text_size(_u8L("Object")).x * 2.5 + imgui->calc_text_size("xx"sv).x+ item_spacing;
        //render imgui
        ImGui::AlignTextToFramePadding();
        ImGui::PushItemWidth(label_width);
        imgui->text(label);
        same_line_width += (label_width + item_spacing);
        ImGui::SameLine(same_line_width);
        ImGui::PushItemWidth(item_width);
        size_t selection_out = selection_idx;
        const char *selected_str = (selection_idx >= 0 && selection_idx < int(modes.size())) ? modes[selection_idx].c_str() : "";
        ImGuiWrapper::push_combo_style(get_scale());
        if (ImGui::BBLBeginCombo(("##" + label).c_str(), selected_str, 0)) {
            for (size_t line_idx = 0; line_idx < modes.size(); ++line_idx) {
                ImGui::PushID(int(line_idx));
                if (ImGui::Selectable("", line_idx == selection_idx))
                    selection_out = line_idx;

                ImGui::SameLine();
                ImGui::Text("%s", modes[line_idx].c_str());
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGuiWrapper::pop_combo_style();
        if (selection_idx != selection_out) {//do
            if (selection_out == 0) { m_selection.unlock_volume_selection_mode(); }
            m_selection.set_volume_selection_mode(selection_out == 1 ? Selection::Volume : Selection::Instance);
            if (selection_out == 1) { m_selection.lock_volume_selection_mode(); }
        }
        same_line_width += (label_width + item_width);
    }
    imgui->end();

    ImGuiWrapper::pop_toolbar_style();

    //BBS check ratio changed
    if (m_explosion_ratio != GLVolume::explosion_ratio) {
        for (GLVolume* volume : m_volumes.volumes) {
            volume->set_bounding_boxes_as_dirty();
        }
        GLVolume::explosion_ratio = m_explosion_ratio;
    }
}
void GLCanvas3D::_render_assemble_info() const
{
    if (m_canvas_type != ECanvasType::CanvasAssembleView) {
        return;
    }

    if (m_selection.is_empty()) {
        return;
    }

    ImGuiWrapper* imgui = wxGetApp().imgui();
    auto canvas_w = float(get_canvas_size().get_width());
    auto canvas_h = float(get_canvas_size().get_height());
    float space_size = imgui->get_style_scaling() * 8.0f;
    float caption_max = imgui->calc_text_size(_L("Total Volume:")).x + 3 * space_size;

    ImGuiIO& io = ImGui::GetIO();
    ImFont* font = io.Fonts->Fonts[0];
    float origScale = font->Scale;
    font->Scale = 1.2;
    ImGui::PushFont(font);
    ImGui::PopFont();
    float margin = 10.0f * get_scale();
    const float right = get_free_right(0.5f * canvas_h) - margin;
    // Edge: above "Assemble Control" where that reaches below it.
    const bool above = m_assemble_control[2] > right - caption_max - imgui->calc_text_size("0000.00 x 0000.00 x 0000.00"sv).x;
    imgui->set_next_window_pos(right, above ? m_assemble_control[1] - margin : canvas_h - margin, ImGuiCond_Always, 1.0f, 1.0f);
    ImGuiWrapper::push_common_window_style(get_scale()); // ORCA use window style for popups with title
    imgui->begin(_L("Assembly Info"), ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
    font->Scale = origScale;
    ImGui::PushFont(font);
    ImGui::PopFont();

    double size0 = m_selection.get_bounding_box().size()(0);
    double size1 = m_selection.get_bounding_box().size()(1);
    double size2 = m_selection.get_bounding_box().size()(2);
    if (!m_selection.is_empty()) {
        ImGui::Text("%s", _L("Volume:").ToUTF8().data()); ImGui::SameLine(caption_max);
        ImGui::Text("%.2f", size0 * size1 * size2);
        ImGui::Text("%s", _L("Size:").ToUTF8().data()); ImGui::SameLine(caption_max);
        ImGui::Text("%.2f x %.2f x %.2f", size0, size1, size2);
    }
    imgui->end();
    ImGuiWrapper::pop_common_window_style();
}

#if ENABLE_SHOW_CAMERA_TARGET
void GLCanvas3D::_render_camera_target()
{
    static const float half_length = 5.0f;

    glsafe(::glDisable(GL_DEPTH_TEST));
    OpenGLManager::set_line_width(2.0f);
    const Vec3f& target = wxGetApp().plater()->get_camera().get_target().cast<float>();
    bool target_changed = !m_camera_target.target.isApprox(target.cast<double>());
    m_camera_target.target = target.cast<double>();

    for (int i = 0; i < 3; ++i) {
        if (!m_camera_target.axis[i].is_initialized() || target_changed) {
            m_camera_target.axis[i].reset();

            GLModel::Geometry init_data;
            init_data.format = { GLModel::Geometry::EPrimitiveType::Lines, GLModel::Geometry::EVertexLayout::P3, GLModel::Geometry::EIndexType::USHORT };
            init_data.color = ui_colors().axes[i];
            init_data.reserve_vertices(2);
            init_data.reserve_indices(2);

            // vertices
            if (i == X) {
                init_data.add_vertex(Vec3f(target.x() - half_length, target.y(), target.z()));
                init_data.add_vertex(Vec3f(target.x() + half_length, target.y(), target.z()));
            }
            else if (i == Y) {
                init_data.add_vertex(Vec3f(target.x(), target.y() - half_length, target.z()));
                init_data.add_vertex(Vec3f(target.x(), target.y() + half_length, target.z()));
            }
            else {
                init_data.add_vertex(Vec3f(target.x(), target.y(), target.z() - half_length));
                init_data.add_vertex(Vec3f(target.x(), target.y(), target.z() + half_length));
            }

            // indices
            init_data.add_line(0, 1);

            m_camera_target.axis[i].init_from(std::move(init_data));
        }
    }

    GLShaderProgram* shader = wxGetApp().get_shader("flat");
    if (shader != nullptr) {
        shader->start_using();
        const Camera& camera = wxGetApp().plater()->get_camera();
        shader->set_uniform("view_model_matrix", camera.get_view_matrix());
        shader->set_uniform("projection_matrix", camera.get_projection_matrix());
        for (int i = 0; i < 3; ++i) {
            m_camera_target.axis[i].render();
        }
        shader->stop_using();
    }
}
#endif // ENABLE_SHOW_CAMERA_TARGET

void GLCanvas3D::_render_sla_slices()
{
    if (!m_use_clipping_planes || current_printer_technology() != ptSLA)
        return;

    const SLAPrint* print = this->sla_print();
    const PrintObjects& print_objects = print->objects();
    if (print_objects.empty())
        // nothing to render, return
        return;

    double clip_min_z = -m_clipping_planes[0].get_data()[3];
    double clip_max_z = m_clipping_planes[1].get_data()[3];
    for (unsigned int i = 0; i < (unsigned int)print_objects.size(); ++i) {
        const SLAPrintObject* obj = print_objects[i];

        if (!obj->is_step_done(slaposSliceSupports))
            continue;

        SlaCap::ObjectIdToModelsMap::iterator it_caps_bottom = m_sla_caps[0].triangles.find(i);
        SlaCap::ObjectIdToModelsMap::iterator it_caps_top = m_sla_caps[1].triangles.find(i);
        {
            if (it_caps_bottom == m_sla_caps[0].triangles.end())
                it_caps_bottom = m_sla_caps[0].triangles.emplace(i, SlaCap::Triangles()).first;
            if (!m_sla_caps[0].matches(clip_min_z)) {
                m_sla_caps[0].z = clip_min_z;
                it_caps_bottom->second.object.reset();
                it_caps_bottom->second.supports.reset();
            }
            if (it_caps_top == m_sla_caps[1].triangles.end())
                it_caps_top = m_sla_caps[1].triangles.emplace(i, SlaCap::Triangles()).first;
            if (!m_sla_caps[1].matches(clip_max_z)) {
                m_sla_caps[1].z = clip_max_z;
                it_caps_top->second.object.reset();
                it_caps_top->second.supports.reset();
            }
        }
        GLModel& bottom_obj_triangles = it_caps_bottom->second.object;
        GLModel& bottom_sup_triangles = it_caps_bottom->second.supports;
        GLModel& top_obj_triangles = it_caps_top->second.object;
        GLModel& top_sup_triangles = it_caps_top->second.supports;

        auto init_model = [](GLModel& model, const Pointf3s& triangles, const ColorRGBA& color) {
            GLModel::Geometry init_data;
            init_data.format = { GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3 };
            init_data.reserve_vertices(triangles.size());
            init_data.reserve_indices(triangles.size() / 3);
            init_data.color = color;

            unsigned int vertices_count = 0;
            for (const Vec3d& v : triangles) {
                init_data.add_vertex((Vec3f)v.cast<float>());
                ++vertices_count;
                if (vertices_count % 3 == 0) {
                    init_data.add_triangle(vertices_count - 3, vertices_count - 2, vertices_count - 1);
                }
            }

            if (!init_data.is_empty())
                model.init_from(std::move(init_data));
        };

        if ((!bottom_obj_triangles.is_initialized() || !bottom_sup_triangles.is_initialized() ||
            !top_obj_triangles.is_initialized() || !top_sup_triangles.is_initialized()) && !obj->get_slice_index().empty()) {
            double layer_height         = print->default_object_config().layer_height.value;
            double initial_layer_height = print->material_config().initial_layer_height.value;
            bool   left_handed          = obj->is_left_handed();

            coord_t key_zero = obj->get_slice_index().front().print_level();
            // Slice at the center of the slab starting at clip_min_z will be rendered for the lower plane.
            coord_t key_low  = coord_t((clip_min_z - initial_layer_height + layer_height) / SCALING_FACTOR) + key_zero;
            // Slice at the center of the slab ending at clip_max_z will be rendered for the upper plane.
            coord_t key_high = coord_t((clip_max_z - initial_layer_height) / SCALING_FACTOR) + key_zero;

            const SliceRecord& slice_low  = obj->closest_slice_to_print_level(key_low, coord_t(SCALED_EPSILON));
            const SliceRecord& slice_high = obj->closest_slice_to_print_level(key_high, coord_t(SCALED_EPSILON));

            // Offset to avoid OpenGL Z fighting between the object's horizontal surfaces and the triangluated surfaces of the cuts.
            double plane_shift_z = 0.002;

            if (slice_low.is_valid()) {
                const ExPolygons& obj_bottom = slice_low.get_slice(soModel);
                const ExPolygons& sup_bottom = slice_low.get_slice(soSupport);
                // calculate model bottom cap
                // calculate model bottom cap
                if (!bottom_obj_triangles.is_initialized() && !obj_bottom.empty())
                    init_model(bottom_obj_triangles, triangulate_expolygons_3d(obj_bottom, clip_min_z - plane_shift_z, !left_handed), { 1.0f, 0.37f, 0.0f, 1.0f });
                // calculate support bottom cap
                if (!bottom_sup_triangles.is_initialized() && !sup_bottom.empty())
                    init_model(bottom_sup_triangles, triangulate_expolygons_3d(sup_bottom, clip_min_z - plane_shift_z, !left_handed), { 1.0f, 0.0f, 0.37f, 1.0f });
            }

            if (slice_high.is_valid()) {
                const ExPolygons& obj_top = slice_high.get_slice(soModel);
                const ExPolygons& sup_top = slice_high.get_slice(soSupport);
                // calculate model top cap
                // calculate model top cap
                if (!top_obj_triangles.is_initialized() && !obj_top.empty())
                    init_model(top_obj_triangles, triangulate_expolygons_3d(obj_top, clip_max_z + plane_shift_z, left_handed), { 1.0f, 0.37f, 0.0f, 1.0f });
                // calculate support top cap
                if (!top_sup_triangles.is_initialized() && !sup_top.empty())
                    init_model(top_sup_triangles, triangulate_expolygons_3d(sup_top, clip_max_z + plane_shift_z, left_handed), { 1.0f, 0.0f, 0.37f, 1.0f });
            }
        }

        GLShaderProgram* shader = wxGetApp().get_shader("flat");
        if (shader != nullptr) {
            shader->start_using();

            for (const SLAPrintObject::Instance& inst : obj->instances()) {
                const Camera& camera = wxGetApp().plater()->get_camera();
                const Transform3d view_model_matrix = camera.get_view_matrix() *
                    Geometry::assemble_transform(Vec3d(unscale<double>(inst.shift.x()), unscale<double>(inst.shift.y()), 0.0),
                        inst.rotation * Vec3d::UnitZ(), Vec3d::Ones(),
                        obj->is_left_handed() ? Vec3d(-1.0f, 1.0f, 1.0f) : Vec3d::Ones());

                shader->set_uniform("view_model_matrix", view_model_matrix);
                shader->set_uniform("projection_matrix", camera.get_projection_matrix());

                bottom_obj_triangles.render();
                top_obj_triangles.render();
                bottom_sup_triangles.render();
                top_sup_triangles.render();

            }

            shader->stop_using();
        }
    }
}

void GLCanvas3D::_render_selection_sidebar_hints()
{
    m_selection.render_sidebar_hints(m_sidebar_field, m_gizmos.get_uniform_scaling());
}

void GLCanvas3D::_update_volumes_hover_state()
{
    for (GLVolume* v : m_volumes.volumes) {
        v->hover = GLVolume::HS_None;
    }

    if (m_hover_volume_idxs.empty())
        return;

    bool ctrl_pressed = canvas_key_down(WXK_CONTROL); // additive select/deselect
    bool shift_pressed = canvas_key_down(WXK_SHIFT);  // select by rectangle
    bool alt_pressed = canvas_key_down(WXK_ALT);      // deselect by rectangle

    // Alt+Shift clicking on a volume adds/removes that single volume to/from the selection
    if (alt_pressed && shift_pressed && !ctrl_pressed && !m_rectangle_selection.is_dragging()) {
        for (int i : m_hover_volume_idxs) {
            GLVolume &volume = *m_volumes.volumes[i];
            volume.hover     = volume.selected ? GLVolume::HS_Deselect : GLVolume::HS_Select;
        }
        return;
    }

    if (alt_pressed && (shift_pressed || ctrl_pressed)) {
        // illegal combinations of keys
        m_hover_volume_idxs.clear();
        return;
    }

    bool selection_modifiers_only = m_selection.is_empty() || m_selection.is_any_modifier();

    bool hover_modifiers_only = true;
    for (int i : m_hover_volume_idxs) {
        if (!m_volumes.volumes[i]->is_modifier) {
            hover_modifiers_only = false;
            break;
        }
    }

    std::set<std::pair<int, int>> hover_instances;
    for (int i : m_hover_volume_idxs) {
        const GLVolume& v = *m_volumes.volumes[i];
        hover_instances.insert(std::make_pair(v.object_idx(), v.instance_idx()));
    }

    bool hover_from_single_instance = hover_instances.size() == 1;

    if (hover_modifiers_only && !hover_from_single_instance) {
        // do not allow to select volumes from different instances
        m_hover_volume_idxs.clear();
        return;
    }

    for (int i : m_hover_volume_idxs) {
        GLVolume& volume = *m_volumes.volumes[i];
        if (volume.hover != GLVolume::HS_None)
            continue;

        bool deselect = volume.selected && ((ctrl_pressed && !shift_pressed) || alt_pressed);
        // (volume->is_modifier && !selection_modifiers_only && !is_ctrl_pressed) -> allows hovering on selected modifiers belonging to selection of type Instance
        bool select = (!volume.selected || (volume.is_modifier && !selection_modifiers_only && !ctrl_pressed)) && !alt_pressed;

        if (select || deselect) {
            bool as_volume =
                volume.is_modifier && hover_from_single_instance && !ctrl_pressed &&
                (
                (!deselect) ||
                (deselect && !m_selection.is_single_full_instance() && (volume.object_idx() == m_selection.get_object_idx()) && (volume.instance_idx() == m_selection.get_instance_idx()))
                );

            if (as_volume)
                volume.hover = deselect ? GLVolume::HS_Deselect : GLVolume::HS_Select;
            else {
                int object_idx = volume.object_idx();
                int instance_idx = volume.instance_idx();

                for (GLVolume* v : m_volumes.volumes) {
                    if (v->object_idx() == object_idx && v->instance_idx() == instance_idx)
                        v->hover = deselect ? GLVolume::HS_Deselect : GLVolume::HS_Select;
                }
            }
        }
        else if (volume.selected)
            volume.hover = GLVolume::HS_Hover;
    }
}

void GLCanvas3D::_perform_layer_editing_action(wxMouseEvent* evt)
{
    int object_idx_selected = m_layers_editing.last_object_id;
    if (object_idx_selected == -1)
        return;

    // A volume is selected. Test, whether hovering over a layer thickness bar.
    if (evt != nullptr) {
        const Rect& rect = LayersEditing::get_bar_rect_screen(*this);
        float b = rect.get_bottom();
        m_layers_editing.last_z = m_layers_editing.object_max_z() * (b - evt->GetY() - 1.0f) / (b - rect.get_top());
        m_layers_editing.last_action =
            evt->ShiftDown() ? (evt->RightIsDown() ? LAYER_HEIGHT_EDIT_ACTION_SMOOTH : LAYER_HEIGHT_EDIT_ACTION_REDUCE) :
            (evt->RightIsDown() ? LAYER_HEIGHT_EDIT_ACTION_INCREASE : LAYER_HEIGHT_EDIT_ACTION_DECREASE);
    }

    m_layers_editing.adjust_layer_height_profile();
    _refresh_if_shown_on_screen();

    // Automatic action on mouse down with the same coordinate.
    _start_timer();
}

Vec3d GLCanvas3D::_mouse_to_3d(const Point& mouse_pos, float* z)
{
    if (m_canvas == nullptr)
        return Vec3d(DBL_MAX, DBL_MAX, DBL_MAX);

    if (z == nullptr) {
        const SceneRaycaster::HitResult hit = m_scene_raycaster.hit(mouse_pos.cast<double>(), wxGetApp().plater()->get_camera(), nullptr);
        return hit.is_valid() ? hit.position.cast<double>() : _mouse_to_bed_3d(mouse_pos);
    }
    else {
        const Camera& camera = wxGetApp().plater()->get_camera();
        const Vec4i32 viewport(camera.get_viewport().data());
        Vec3d out;
        igl::unproject(Vec3d(mouse_pos.x(), viewport[3] - mouse_pos.y(), *z), camera.get_view_matrix().matrix(), camera.get_projection_matrix().matrix(), viewport, out);
        return out;
    }
}

Vec3d GLCanvas3D::_mouse_to_bed_3d(const Point& mouse_pos)
{
    return mouse_ray(mouse_pos).intersect_plane(0.0);
}

void GLCanvas3D::_start_timer()
{
    m_timer.Start(100, wxTIMER_CONTINUOUS);
}

void GLCanvas3D::_stop_timer()
{
    m_timer.Stop();
}

void GLCanvas3D::_load_sla_shells()
{
    const SLAPrint* print = this->sla_print();
    if (print->objects().empty())
        // nothing to render, return
        return;

    auto add_volume = [this](const SLAPrintObject &object, int volume_id, const SLAPrintObject::Instance& instance,
        const TriangleMesh& mesh, const ColorRGBA& color, bool outside_printer_detection_enabled) {
        m_volumes.volumes.emplace_back(new GLVolume(color));
        GLVolume& v = *m_volumes.volumes.back();
        v.model.init_from(mesh);
        v.shader_outside_printer_detection_enabled = outside_printer_detection_enabled;
        v.composite_id.volume_id = volume_id;
        v.set_instance_offset(unscale(instance.shift.x(), instance.shift.y(), 0.0));
        v.set_instance_rotation({ 0.0, 0.0, (double)instance.rotation });
        v.set_instance_mirror(X, object.is_left_handed() ? -1. : 1.);
        v.set_convex_hull(mesh.convex_hull_3d());
    };

    // adds objects' volumes
    for (const SLAPrintObject* obj : print->objects())
        if (obj->is_step_done(slaposSliceSupports)) {
            unsigned int initial_volumes_count = (unsigned int)m_volumes.volumes.size();
            for (const SLAPrintObject::Instance& instance : obj->instances()) {
                add_volume(*obj, 0, instance, obj->get_mesh_to_print(), GLVolume::MODEL_COLOR[0], true);
                // Set the extruder_id and volume_id to achieve the same color as in the 3D scene when
                // through the update_volumes_colors_by_extruder() call.
                m_volumes.volumes.back()->extruder_id = obj->model_object()->volumes.front()->extruder_id();
                if (obj->is_step_done(slaposSupportTree) && obj->has_mesh(slaposSupportTree))
                    add_volume(*obj, -int(slaposSupportTree), instance, obj->support_mesh(), GLVolume::SLA_SUPPORT_COLOR, true);
                if (obj->is_step_done(slaposPad) && obj->has_mesh(slaposPad))
                    add_volume(*obj, -int(slaposPad), instance, obj->pad_mesh(), GLVolume::SLA_PAD_COLOR, false);
            }
            double shift_z = obj->get_current_elevation();
            for (unsigned int i = initial_volumes_count; i < m_volumes.volumes.size(); ++ i) {
                // apply shift z
                m_volumes.volumes[i]->set_sla_shift_z(shift_z);
            }
        }

    update_volumes_colors_by_extruder();
}

void GLCanvas3D::_update_sla_shells_outside_state()
{
    check_volumes_outside_state();
}

void GLCanvas3D::_set_warning_notification_if_needed(EWarning warning)
{
    _set_current();
    bool show = false;
    if (!m_volumes.empty()) {
        show = _is_any_volume_outside();
        show &= m_gcode_viewer.has_data() && m_gcode_viewer.is_contained_in_bed() && m_gcode_viewer.m_conflict_result.has_value();
    } else {
        if (wxGetApp().is_editor()) {
            if (current_printer_technology() != ptSLA) {
                unsigned int max_z_layer = m_gcode_viewer.get_layers_z_range().back();
                if (warning == EWarning::ToolHeightOutside)  // check if max z_layer height exceed max print height
                    show = m_gcode_viewer.has_data() && (m_gcode_viewer.get_layers_zs()[max_z_layer] - m_gcode_viewer.get_max_print_height() >= 1e-6);
                else if (warning == EWarning::ToolpathOutside) { // check if max x,y coords exceed bed area
                    show = m_gcode_viewer.has_data() && !m_gcode_viewer.is_contained_in_bed() &&
                           (m_gcode_viewer.get_max_print_height() -m_gcode_viewer.get_layers_zs()[max_z_layer] >= 1e-6);
                }
                else if (warning == EWarning::GCodeConflict)
                    show = m_gcode_viewer.has_data() && m_gcode_viewer.is_contained_in_bed() && m_gcode_viewer.m_conflict_result.has_value();
            }
        }
    }

    _set_warning_notification(warning, show);
}

void GLCanvas3D::_set_warning_notification(EWarning warning, bool state)
{
    // Orca #14588: skip on shutdown. Plater's pImpl is already freed, so
    // get_notification_manager() would use-after-free (GLCanvas3D dtor -> reset_volumes()).
    if (wxGetApp().is_closing())
        return;
    enum ErrorType{
        PLATER_WARNING,
        PLATER_ERROR,
        SLICING_SERIOUS_WARNING,
        SLICING_ERROR
    };
    std::string text;
    ErrorType error = ErrorType::PLATER_WARNING;
    const ModelObject* conflictObj=nullptr;
    const ModelInstance* conflictInst=nullptr;
    switch (warning) {
    case EWarning::GCodeConflict: {
        static std::string prevConflictText;
        text  = prevConflictText;
        error = ErrorType::SLICING_SERIOUS_WARNING;
        if (!m_gcode_viewer.m_conflict_result) { break; }
        std::string objName1 = m_gcode_viewer.m_conflict_result.value()._objName1;
        std::string objName2 = m_gcode_viewer.m_conflict_result.value()._objName2;
        double      height   = m_gcode_viewer.m_conflict_result.value()._height;
        int         layer    = m_gcode_viewer.m_conflict_result.value().layer;
        text = (boost::format(_u8L("Conflicts of G-code paths have been found at layer %d, z = %.2lf mm. Please separate the conflicted objects farther (%s <-> %s).")) % layer %
                height % objName1 % objName2)
                   .str();
        prevConflictText        = text;
        // ORCA #12122: the conflict names the PrintInstance, so the jump selects that instance.
        const PrintInstance *inst2 = reinterpret_cast<const PrintInstance *>(m_gcode_viewer.m_conflict_result.value()._obj2);
        if (inst2) {
            if (inst2->model_instance) conflictInst = inst2->model_instance;
            else if (inst2->print_object) conflictObj = inst2->print_object->model_object();
        }
        break;
    }
    case EWarning::ObjectOutside:      text = _u8L("An object is laid over the plate boundaries."); break;
    case EWarning::ToolHeightOutside:  text = _u8L("A G-code path goes beyond the max print height."); error = ErrorType::SLICING_ERROR; break;
    case EWarning::ToolpathOutside:    text = _u8L("A G-code path goes beyond the plate boundaries."); error = ErrorType::SLICING_ERROR; break;
    // BBS: remove _u8L() for SLA
    case EWarning::SlaSupportsOutside: text = ("SLA supports outside the print area were detected."); error = ErrorType::PLATER_ERROR; break;
    case EWarning::SomethingNotShown:  text = _u8L("Only the object being edited is visible."); break;
    case EWarning::ObjectClashed:
        text = _u8L("An object is laid over the plate boundaries or exceeds the height limit.\n"
            "Please solve the problem by moving it totally on or off the plate, and confirming that the height is within the build volume.");
        error = ErrorType::PLATER_ERROR;
        break;
    // Snapmaker: 螺旋抬升靠近边界警告
    case EWarning::SpiralLiftNearBoundary:
         text = _u8L("Model too close to bed boundary. Disable spiral lifting or keep at least 3.5mm gap to avoid collision.");
        error = ErrorType::SLICING_SERIOUS_WARNING;
        break;
    }
    //BBS: this may happened when exit the app, plater is null
    if (!wxGetApp().plater())
        return;
    NotificationManager* notification_managerEx = wxGetApp().plater()->get_notification_manager();
    auto& notification_manager = *wxGetApp().plater()->get_notification_manager();

    if (!notification_managerEx)
    {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format("notification_manager is null");
        return;
    }

    switch (error)
    {
    case PLATER_WARNING:
        if (state)
            notification_manager.push_plater_warning_notification(text);
        else
            notification_manager.close_plater_warning_notification(text);
        break;
    case PLATER_ERROR:
        if (state)
            notification_manager.push_plater_error_notification(text);
        else
            notification_manager.close_plater_error_notification(text);
        break;
    case SLICING_SERIOUS_WARNING:
        if (state) {
            if (conflictInst)
                notification_manager.push_slicing_serious_warning_notification(text, std::vector<ModelInstance const*>{conflictInst});
            else
                notification_manager.push_slicing_serious_warning_notification(text, conflictObj ? std::vector<ModelObject const*>{conflictObj} : std::vector<ModelObject const*>{});
        }
        else
            notification_manager.close_slicing_serious_warning_notification(text);
        break;
    case SLICING_ERROR:
        if (state)
            notification_manager.push_slicing_error_notification(text, conflictObj ? std::vector<ModelObject const*>{conflictObj} : std::vector<ModelObject const*>{});
        else
            notification_manager.close_slicing_error_notification(text);
        break;
    default:
        break;
    }
}

bool GLCanvas3D::_is_any_volume_outside() const
{
    for (const GLVolume* volume : m_volumes.volumes) {
        if (volume != nullptr && volume->is_outside)
            return true;
    }

    return false;
}

// Snapmaker: 检查是否有任何 volume 靠近边界（螺旋抬升风险）
bool GLCanvas3D::_is_any_volume_near_boundary_for_spiral_lift() const
{
    return m_volumes.is_any_volume_near_boundary_for_spiral_lift();
}

void GLCanvas3D::_update_selection_from_hover()
{
    bool ctrl_pressed = canvas_key_down(WXK_CONTROL);

    if (m_hover_volume_idxs.empty()) {
        // As below for a rectangle that leaves nothing selected: close the gizmos and update the object list.
        if (!ctrl_pressed && (m_rectangle_selection.get_state() == GLSelectionRectangle::Select))
            deselect_all();

        return;
    }

    GLSelectionRectangle::EState state = m_rectangle_selection.get_state();

    bool hover_modifiers_only = true;
    for (int i : m_hover_volume_idxs) {
        if (!m_volumes.volumes[i]->is_modifier) {
            hover_modifiers_only = false;
            break;
        }
    }

    bool selection_changed = false;
    if (state == GLSelectionRectangle::Select) {
        bool contains_all = true;
        for (int i : m_hover_volume_idxs) {
            if (!m_selection.contains_volume((unsigned int)i)) {
                contains_all = false;
                break;
            }
        }

        // the selection is going to be modified (Add)
        if (!contains_all) {
            wxGetApp().plater()->take_snapshot(std::string("Select by rectangle"), UndoRedo::SnapshotType::Selection);
            selection_changed = true;
        }
    }
    else {
        bool contains_any = false;
        for (int i : m_hover_volume_idxs) {
            if (m_selection.contains_volume((unsigned int)i)) {
                contains_any = true;
                break;
            }
        }

        // the selection is going to be modified (Remove)
        if (contains_any) {
            wxGetApp().plater()->take_snapshot(std::string("Unselect by rectangle"), UndoRedo::SnapshotType::Selection);
            selection_changed = true;
        }
    }

    if (!selection_changed)
        return;

    Plater::SuppressSnapshots suppress(wxGetApp().plater());

    if ((state == GLSelectionRectangle::Select) && !ctrl_pressed)
        m_selection.clear();

    for (int i : m_hover_volume_idxs) {
        if (state == GLSelectionRectangle::Select) {
            if (hover_modifiers_only) {
                const GLVolume& v = *m_volumes.volumes[i];
                m_selection.add_volume(v.object_idx(), v.volume_idx(), v.instance_idx(), false);
            }
            else
                m_selection.add(i, false);
        }
        else
            m_selection.remove(i);
    }

    if (m_selection.is_empty())
        m_gizmos.reset_all_states();
    else
        m_gizmos.refresh_on_off_state();

    m_gizmos.update_data();
    post_event(SimpleEvent(EVT_GLCANVAS_OBJECT_SELECT));
    m_dirty = true;
}

bool GLCanvas3D::_deactivate_arrange_menu()
{
    if (m_main_toolbar.is_item_pressed("arrange")) {
        m_main_toolbar.force_right_action(m_main_toolbar.get_item_id("arrange"), *this);
        return true;
    }

    return false;
}

//BBS: add deactivate orient menu
bool GLCanvas3D::_deactivate_orient_menu()
{
    if (m_main_toolbar.is_item_pressed("orient")) {
        m_main_toolbar.force_right_action(m_main_toolbar.get_item_id("orient"), *this);
        return true;
    }

    return false;
}

//BBS: add deactivate layersediting menu
bool GLCanvas3D::_deactivate_layersediting_menu()
{
    if (m_main_toolbar.is_item_pressed("layersediting")) {
        m_main_toolbar.force_left_action(m_main_toolbar.get_item_id("layersediting"), *this);
        return true;
    }

    return false;
}

bool GLCanvas3D::_deactivate_collapse_toolbar_items()
{
    GLToolbar& collapse_toolbar = wxGetApp().plater()->get_collapse_toolbar();
    if (collapse_toolbar.is_item_pressed("print")) {
        collapse_toolbar.force_left_action(collapse_toolbar.get_item_id("print"), *this);
        return true;
    }

    return false;
}

void GLCanvas3D::highlight_toolbar_item(const std::string& item_name)
{
    GLToolbarItem* item = m_main_toolbar.get_item(item_name);
    if (!item || !item->is_visible())
        return;
    m_toolbar_highlighter.init(item, this);
}

void GLCanvas3D::highlight_gizmo(const std::string& gizmo_name)
{
    GLGizmosManager::EType gizmo = m_gizmos.get_gizmo_from_name(gizmo_name);
    if(gizmo == GLGizmosManager::EType::Undefined)
        return;
    m_gizmo_highlighter.init(&m_gizmos, gizmo, this);
}

const Print* GLCanvas3D::fff_print() const
{
    return (m_process == nullptr) ? nullptr : m_process->fff_print();
}

const SLAPrint* GLCanvas3D::sla_print() const
{
    return (m_process == nullptr) ? nullptr : m_process->sla_print();
}

void GLCanvas3D::WipeTowerInfo::apply_wipe_tower() const
{
    // BBS: add partplate logic
    DynamicConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
    Vec3d plate_origin = wxGetApp().plater()->get_partplate_list().get_plate(m_plate_idx)->get_origin();
    ConfigOptionFloat wipe_tower_x(m_pos(X) - plate_origin(0));
    ConfigOptionFloat wipe_tower_y(m_pos(Y) - plate_origin(1));

    ConfigOptionFloats* wipe_tower_x_opt = proj_cfg.option<ConfigOptionFloats>("wipe_tower_x", true);
    ConfigOptionFloats* wipe_tower_y_opt = proj_cfg.option<ConfigOptionFloats>("wipe_tower_y", true);
    wipe_tower_x_opt->set_at(&wipe_tower_x, m_plate_idx, 0);
    wipe_tower_y_opt->set_at(&wipe_tower_y, m_plate_idx, 0);

    //q->update();
}

void GLCanvas3D::RenderTimer::Notify()
{
    wxPostEvent((wxEvtHandler*)GetOwner(), RenderTimerEvent( EVT_GLCANVAS_RENDER_TIMER, *this));
}

void GLCanvas3D::ToolbarHighlighterTimer::Notify()
{
    wxPostEvent((wxEvtHandler*)GetOwner(), ToolbarHighlighterTimerEvent(EVT_GLCANVAS_TOOLBAR_HIGHLIGHTER_TIMER, *this));
}

void GLCanvas3D::GizmoHighlighterTimer::Notify()
{
    wxPostEvent((wxEvtHandler*)GetOwner(), GizmoHighlighterTimerEvent(EVT_GLCANVAS_GIZMO_HIGHLIGHTER_TIMER, *this));
}

void GLCanvas3D::ToolbarHighlighter::set_timer_owner(wxEvtHandler* owner, int timerid/* = wxID_ANY*/)
{
    m_timer.SetOwner(owner, timerid);
}

void GLCanvas3D::ToolbarHighlighter::init(GLToolbarItem* toolbar_item, GLCanvas3D* canvas)
{
    if (m_timer.IsRunning())
        invalidate();
    if (!toolbar_item || !canvas)
        return;

    m_timer.Start(300, false);

    m_toolbar_item = toolbar_item;
    m_canvas       = canvas;
}

void GLCanvas3D::ToolbarHighlighter::invalidate()
{
    m_timer.Stop();

    if (m_toolbar_item) {
        m_toolbar_item->set_highlight(GLToolbarItem::EHighlightState::NotHighlighted);
    }
    m_toolbar_item = nullptr;
    m_blink_counter = 0;
    m_render_arrow = false;
}

void GLCanvas3D::ToolbarHighlighter::blink()
{
    if (m_toolbar_item) {
        char state = m_toolbar_item->get_highlight();
        if (state != (char)GLToolbarItem::EHighlightState::HighlightedShown)
            m_toolbar_item->set_highlight(GLToolbarItem::EHighlightState::HighlightedShown);
        else
            m_toolbar_item->set_highlight(GLToolbarItem::EHighlightState::HighlightedHidden);

        m_render_arrow = !m_render_arrow;
        m_canvas->set_as_dirty();
    }
    else
        invalidate();

    if ((++m_blink_counter) >= 11)
        invalidate();
}

void GLCanvas3D::GizmoHighlighter::set_timer_owner(wxEvtHandler* owner, int timerid/* = wxID_ANY*/)
{
    m_timer.SetOwner(owner, timerid);
}

void GLCanvas3D::GizmoHighlighter::init(GLGizmosManager* manager, GLGizmosManager::EType gizmo, GLCanvas3D* canvas)
{
    if (m_timer.IsRunning())
        invalidate();
    if (!gizmo || !canvas)
        return;

    m_timer.Start(300, false);

    m_gizmo_manager = manager;
    m_gizmo_type    = gizmo;
    m_canvas        = canvas;
}

void GLCanvas3D::GizmoHighlighter::invalidate()
{
    m_timer.Stop();

    if (m_gizmo_manager) {
        m_gizmo_manager->set_highlight(GLGizmosManager::EType::Undefined, false);
    }
    m_gizmo_manager = nullptr;
    m_gizmo_type = GLGizmosManager::EType::Undefined;
    m_blink_counter = 0;
    m_render_arrow = false;
}

void GLCanvas3D::GizmoHighlighter::blink()
{
    if (m_gizmo_manager) {
        if (m_blink_counter % 2 == 0)
            m_gizmo_manager->set_highlight(m_gizmo_type, true);
        else
            m_gizmo_manager->set_highlight(m_gizmo_type, false);

        m_render_arrow = !m_render_arrow;
        m_canvas->set_as_dirty();
    }
    else
        invalidate();

    if ((++m_blink_counter) >= 11)
        invalidate();
}

const ModelVolume *get_model_volume(const GLVolume &v, const Model &model)
{
    const ModelVolume * ret = nullptr;

    if (v.object_idx() < (int)model.objects.size()) {
        const ModelObject *obj = model.objects[v.object_idx()];
        if (v.volume_idx() < (int)obj->volumes.size())
            ret = obj->volumes[v.volume_idx()];
    }

    return ret;
}

ModelVolume *get_model_volume(const ObjectID &volume_id, const ModelObjectPtrs &objects)
{
    for (const ModelObject *obj : objects)
        for (ModelVolume *vol : obj->volumes)
            if (vol->id() == volume_id)
                return vol;
    return nullptr;
}

ModelVolume *get_model_volume(const GLVolume &v, const ModelObject& object) {
    if (v.volume_idx() < 0)
        return nullptr;

    size_t volume_idx = static_cast<size_t>(v.volume_idx());
    if (volume_idx >= object.volumes.size())
        return nullptr;

    return object.volumes[volume_idx];
}

ModelVolume *get_model_volume(const GLVolume &v, const ModelObjectPtrs &objects)
{
    if (v.object_idx() < 0)
        return nullptr;
    size_t objext_idx = static_cast<size_t>(v.object_idx());
    if (objext_idx >= objects.size())
        return nullptr;
    if (objects[objext_idx] == nullptr)
        return nullptr;
    return get_model_volume(v, *objects[objext_idx]);
}

GLVolume *get_first_hovered_gl_volume(const GLCanvas3D &canvas) {
    int hovered_id_signed = canvas.get_first_hover_volume_idx();
    if (hovered_id_signed < 0)
        return nullptr;

    size_t hovered_id = static_cast<size_t>(hovered_id_signed);
    const GLVolumePtrs &volumes = canvas.get_volumes().volumes;
    if (hovered_id >= volumes.size())
        return nullptr;

    return volumes[hovered_id];
}

GLVolume *get_selected_gl_volume(const GLCanvas3D &canvas) {
    const GLVolume *gl_volume = get_selected_gl_volume(canvas.get_selection());
    if (gl_volume == nullptr)
        return nullptr;

    const GLVolumePtrs &gl_volumes = canvas.get_volumes().volumes;
    for (GLVolume *v : gl_volumes)
        if (v->composite_id == gl_volume->composite_id)
            return v;
    return nullptr;
}

ModelObject *get_model_object(const GLVolume &gl_volume, const Model &model) {
    return get_model_object(gl_volume, model.objects);
}

ModelObject *get_model_object(const GLVolume &gl_volume, const ModelObjectPtrs &objects) {
    if (gl_volume.object_idx() < 0)
        return nullptr;
    size_t objext_idx = static_cast<size_t>(gl_volume.object_idx());
    if (objext_idx >= objects.size())
        return nullptr;
    return objects[objext_idx];
}

ModelInstance *get_model_instance(const GLVolume &gl_volume, const Model& model) {
    return get_model_instance(gl_volume, model.objects);
}

ModelInstance *get_model_instance(const GLVolume &gl_volume, const ModelObjectPtrs &objects) {
    if (gl_volume.instance_idx() < 0)
        return nullptr;
    ModelObject *object = get_model_object(gl_volume, objects);
    return get_model_instance(gl_volume, *object);
}

ModelInstance *get_model_instance(const GLVolume &gl_volume, const ModelObject &object) {
    if (gl_volume.instance_idx() < 0)
        return nullptr;
    size_t instance_idx = static_cast<size_t>(gl_volume.instance_idx());
    if (instance_idx >= object.instances.size())
        return nullptr;
    return object.instances[instance_idx];
}

} // namespace GUI
} // namespace Slic3r
