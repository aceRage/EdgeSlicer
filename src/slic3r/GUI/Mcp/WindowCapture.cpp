// Edge, the MCP port: see WindowCapture.hpp.

#include "WindowCapture.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <wx/glcanvas.h>
#include <wx/toplevel.h>

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

namespace Slic3r { namespace GUI { namespace Mcp {

GLCanvas3D* shown_canvas()
{
    MainFrame* frame  = wxGetApp().mainframe;
    Plater*    plater = frame != nullptr && frame->plater() != nullptr ? frame->plater() : wxGetApp().plater();
    if (plater == nullptr)
        return nullptr;
    GLCanvas3D* canvas = plater->get_current_canvas3D();
    if (canvas == nullptr || canvas->get_wxglcanvas() == nullptr || !canvas->get_wxglcanvas()->IsShownOnScreen())
        return nullptr;
    return canvas;
}

bool capture_canvas(GLCanvas3D& canvas, WindowCapture& out, std::string& err, std::string& code)
{
    out        = WindowCapture();
    out.source = "framebuffer";
    if (canvas.get_wxglcanvas() == nullptr || !canvas.get_wxglcanvas()->IsShownOnScreen()) {
        err  = "The 3D view is not shown; switch to its tab first";
        code = "not_shown";
        return false;
    }
    if (!canvas.render_and_capture(out.image.rgb, out.image.width, out.image.height, err) || !out.image.valid()) {
        if (err.empty())
            err = "The 3D view gave no picture";
        code = "capture_failed";
        return false;
    }
    return true;
}

#ifdef _WIN32

namespace {

// PW_RENDERFULLCONTENT: the window's content as the compositor holds it, which a web view's page needs. Older
// SDK headers do not name it.
constexpr UINT kRenderFullContent = 0x00000002;

// The window's visible frame in screen pixels: its rectangle less the unseen resize border Windows 10 and 11
// keep around it. The window rectangle where the compositor does not say.
RECT visible_frame(HWND hwnd, const RECT& window_rect)
{
    using Fn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
    static const Fn get_attribute = [] {
        HMODULE dwm = ::LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return dwm != nullptr ? reinterpret_cast<Fn>(::GetProcAddress(dwm, "DwmGetWindowAttribute")) : nullptr;
    }();
    RECT frame = window_rect;
    // 9: DWMWA_EXTENDED_FRAME_BOUNDS
    if (get_attribute == nullptr || FAILED(get_attribute(hwnd, 9, &frame, sizeof(frame))))
        return window_rect;
    RECT out;
    if (!::IntersectRect(&out, &frame, &window_rect))
        return window_rect;
    return out;
}

// Whether every pixel of the 32-bit rows has the colour of the first.
bool one_colour(const unsigned char* bgra, std::size_t pixels)
{
    for (std::size_t i = 1; i < pixels; ++i)
        if (std::memcmp(bgra, bgra + i * 4, 3) != 0)
            return false;
    return true;
}

// The window prints itself into a memory bitmap of its own size. `flags` as PrintWindow takes them.
bool print_window(HWND hwnd, int width, int height, UINT flags, std::vector<unsigned char>& bgra)
{
    BITMAPINFO info{};
    info.bmiHeader.biSize        = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth       = width;
    info.bmiHeader.biHeight      = -height; // rows top to bottom
    info.bmiHeader.biPlanes      = 1;
    info.bmiHeader.biBitCount    = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits   = nullptr;
    HDC   memory = ::CreateCompatibleDC(nullptr); // a memory DC: it is no screen and holds no pixels of one
    if (memory == nullptr)
        return false;
    HBITMAP bitmap = ::CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        ::DeleteDC(memory);
        return false;
    }
    const std::size_t bytes = std::size_t(width) * std::size_t(height) * 4;
    std::memset(bits, 0xFF, bytes);
    HGDIOBJ    previous = ::SelectObject(memory, bitmap);
    const bool ok       = ::PrintWindow(hwnd, memory, flags) != 0;
    ::GdiFlush();
    if (ok) {
        bgra.resize(bytes);
        std::memcpy(bgra.data(), bits, bytes);
    }
    ::SelectObject(memory, previous);
    ::DeleteObject(bitmap);
    ::DeleteDC(memory);
    return ok;
}

// The windows that lie over `child` in `top` (a compact column of the sidebar over the 3D view), in pixels from `frame`. As
// Windows clips what is drawn: a window above counts where the one below it has WS_CLIPSIBLINGS.
std::vector<ImageRect> windows_over(HWND child, HWND top, const RECT& frame)
{
    std::vector<ImageRect> out;
    for (HWND level = child; level != nullptr && level != top; level = ::GetAncestor(level, GA_PARENT)) {
        if ((::GetWindowLongPtr(level, GWL_STYLE) & WS_CLIPSIBLINGS) == 0)
            continue;
        for (HWND above = ::GetWindow(level, GW_HWNDPREV); above != nullptr; above = ::GetWindow(above, GW_HWNDPREV)) {
            RECT rect;
            if (::IsWindowVisible(above) && ::GetWindowRect(above, &rect))
                out.push_back({int(rect.left - frame.left), int(rect.top - frame.top), int(rect.right - rect.left), int(rect.bottom - rect.top)});
        }
    }
    return out;
}

void add_note(WindowCapture& out, const std::string& text)
{
    out.approximate = true;
    out.note += (out.note.empty() ? "" : "; ") + text;
}

} // namespace

bool window_capture_supported() { return true; }

bool capture_window(wxNonOwnedWindow& window, WindowCapture& out, std::string& err, std::string& code)
{
    out        = WindowCapture();
    out.source = "print_window";
    HWND hwnd  = static_cast<HWND>(window.GetHWND());
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        err  = "The window has no handle of its own";
        code = "capture_failed";
        return false;
    }
    // Only a window this process made. The handle came from a wx window of ours, so this cannot fail; it is
    // checked because the rule is that no other program's window is ever pictured.
    DWORD owner = 0;
    ::GetWindowThreadProcessId(hwnd, &owner);
    if (owner != ::GetCurrentProcessId()) {
        err  = "The window does not belong to this app";
        code = "not_own_window";
        return false;
    }
    const auto* tlw = dynamic_cast<wxTopLevelWindow*>(&window);
    if (!window.IsShown() || (tlw != nullptr && tlw->IsIconized()) || !::IsWindowVisible(hwnd)) {
        err  = "The window is minimized or hidden";
        code = "not_shown";
        return false;
    }
    RECT rect{};
    if (!::GetWindowRect(hwnd, &rect) || rect.right - rect.left < 1 || rect.bottom - rect.top < 1) {
        err  = "The window has no size";
        code = "capture_failed";
        return false;
    }
    const int width = rect.right - rect.left, height = rect.bottom - rect.top;
    if (width > ImageLimits::kMaxSourceEdge || height > ImageLimits::kMaxSourceEdge) {
        err  = "The window is too large to picture";
        code = "capture_failed";
        return false;
    }
    // Pending paints of the window and its children are done first, so the picture is not one behind.
    ::RedrawWindow(hwnd, nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN);

    std::vector<unsigned char> bgra;
    bool ok = print_window(hwnd, width, height, kRenderFullContent, bgra) && !one_colour(bgra.data(), std::size_t(width) * std::size_t(height));
    if (!ok) {
        // The compositor gave nothing: have the window's controls draw themselves (WM_PRINT). A web view's page
        // and the 3D canvas do not draw that way.
        ok = print_window(hwnd, width, height, 0, bgra) && !one_colour(bgra.data(), std::size_t(width) * std::size_t(height));
        if (ok)
            add_note(out, "drawn by the window's controls (WM_PRINT): a web page in it is not shown");
    }
    if (!ok) {
        err  = "The window gave no picture";
        code = "capture_failed";
        return false;
    }

    const RECT frame = visible_frame(hwnd, rect);
    const int  fx = frame.left - rect.left, fy = frame.top - rect.top;
    out.image.width  = frame.right - frame.left;
    out.image.height = frame.bottom - frame.top;
    out.image.rgb.resize(std::size_t(out.image.width) * std::size_t(out.image.height) * 3);
    for (int y = 0; y < out.image.height; ++y) {
        const unsigned char* src = bgra.data() + (std::size_t(y + fy) * std::size_t(width) + std::size_t(fx)) * 4;
        unsigned char*       dst = out.image.rgb.data() + std::size_t(y) * std::size_t(out.image.width) * 3;
        for (int x = 0; x < out.image.width; ++x, src += 4, dst += 3) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
        }
    }

    // The 3D canvas: PrintWindow leaves its area blank, so its own frame goes in where it sits.
    if (GLCanvas3D* canvas = shown_canvas(); canvas != nullptr && wxGetTopLevelParent(canvas->get_wxglcanvas()) == &window) {
        HWND  canvas_hwnd = static_cast<HWND>(canvas->get_wxglcanvas()->GetHWND());
        POINT origin{0, 0};
        if (canvas_hwnd != nullptr && ::ClientToScreen(canvas_hwnd, &origin)) {
            WindowCapture view;
            std::string   view_err, view_code;
            if (capture_canvas(*canvas, view, view_err, view_code))
                paste(out.image, view.image, origin.x - frame.left, origin.y - frame.top, windows_over(canvas_hwnd, hwnd, frame));
            else
                add_note(out, "the 3D view's area is not drawn: " + view_err);
        }
    }
    return true;
}

#elif !defined(__APPLE__) // macOS: WindowCapture_mac.mm

bool window_capture_supported() { return false; }

bool capture_window(wxNonOwnedWindow&, WindowCapture& out, std::string& err, std::string& code)
{
    out  = WindowCapture();
    err  = "Window pictures are made on Windows and macOS only in this build; target \"canvas\" gives the 3D view everywhere";
    code = "unsupported";
    return false;
}

#endif

}}} // namespace Slic3r::GUI::Mcp
