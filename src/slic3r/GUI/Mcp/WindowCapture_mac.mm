// Edge, the MCP port: window pictures on macOS. See WindowCapture.hpp.
//
// The window's frame view (title bar included) draws itself into a bitmap of this process with
// -[NSView cacheDisplayInRect:toBitmapImageRep:]. That is the view hierarchy drawing, as it does for printing: it
// reads nothing from the screen, needs no screen-recording permission, and works for a window that is
// see-through, covered or not on screen at all (a test copy's windows are all see-through, Mcp/MacAgentApp.mm).
// The 3D canvas comes out blank that way, as it does with PrintWindow on Windows, so its own framebuffer capture
// is pasted in where it sits.

// AppKit first: the app's headers bring in names that clash with the old Carbon headers AppKit pulls in after them.
#import <AppKit/AppKit.h>

#include "WindowCapture.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"

#include <wx/glcanvas.h>
#include <wx/toplevel.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

void add_note(WindowCapture& out, const std::string& text)
{
    out.approximate = true;
    out.note += (out.note.empty() ? "" : "; ") + text;
}

// The drawn bitmap as packed RGB over white (the frame's rounded corners are transparent), rows top to bottom.
bool to_rgb(NSBitmapImageRep* rep, RgbImage& image)
{
    CGImageRef drawn = [rep CGImage];
    if (drawn == nullptr)
        return false;
    const std::size_t width = CGImageGetWidth(drawn), height = CGImageGetHeight(drawn);
    if (width < 1 || height < 1)
        return false;
    std::vector<unsigned char> rgba(width * height * 4);
    CGColorSpaceRef space   = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef    context = CGBitmapContextCreate(rgba.data(), width, height, 8, width * 4, space,
                                                    kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (context == nullptr)
        return false;
    CGContextSetRGBFillColor(context, 1, 1, 1, 1);
    CGContextFillRect(context, CGRectMake(0, 0, width, height));
    CGContextDrawImage(context, CGRectMake(0, 0, width, height), drawn);
    CGContextRelease(context);
    image.width  = int(width);
    image.height = int(height);
    image.rgb.resize(width * height * 3);
    for (std::size_t i = 0; i < width * height; ++i)
        std::memcpy(image.rgb.data() + i * 3, rgba.data() + i * 4, 3);
    return true;
}

} // namespace

bool window_capture_supported() { return true; }

bool capture_window(wxNonOwnedWindow& window, WindowCapture& out, std::string& err, std::string& code)
{
    out        = WindowCapture();
    out.source = "cache_display";
    @autoreleasepool {
        // The window of a wx window of ours: nothing here can name another program's window.
        NSWindow* ns = (NSWindow*) window.GetWXWindow();
        if (ns == nil) {
            err  = "The window has no native window of its own";
            code = "capture_failed";
            return false;
        }
        const auto* tlw = dynamic_cast<wxTopLevelWindow*>(&window);
        if (!window.IsShown() || (tlw != nullptr && tlw->IsIconized()) || [ns isMiniaturized]) {
            err  = "The window is minimized or hidden";
            code = "not_shown";
            return false;
        }
        NSView* frame_view = [[ns contentView] superview] ?: [ns contentView];
        const NSRect bounds = frame_view != nil ? [frame_view bounds] : NSZeroRect;
        if (bounds.size.width < 1 || bounds.size.height < 1) {
            err  = "The window has no size";
            code = "capture_failed";
            return false;
        }
        NSBitmapImageRep* rep = [frame_view bitmapImageRepForCachingDisplayInRect:bounds];
        if (rep == nil || [rep pixelsWide] > ImageLimits::kMaxSourceEdge || [rep pixelsHigh] > ImageLimits::kMaxSourceEdge) {
            err  = rep == nil ? "The window gave no picture" : "The window is too large to picture";
            code = "capture_failed";
            return false;
        }
        [frame_view cacheDisplayInRect:bounds toBitmapImageRep:rep];
        // The bitmap's own pixel size: twice the window's points on a Retina display.
        if (!to_rgb(rep, out.image) || !out.image.valid()) {
            err  = "The window gave no picture";
            code = "capture_failed";
            return false;
        }

        // The 3D canvas: the view drawing leaves its area blank, so its own frame goes in where it sits.
        if (GLCanvas3D* canvas = shown_canvas(); canvas != nullptr && wxGetTopLevelParent(canvas->get_wxglcanvas()) == &window) {
            NSView* gl = (NSView*) canvas->get_wxglcanvas()->GetHandle();
            if (gl != nil && [gl window] == ns) {
                const NSRect area  = [gl convertRect:[gl bounds] toView:frame_view];
                const double sx    = double(out.image.width) / bounds.size.width;
                const double sy    = double(out.image.height) / bounds.size.height;
                const double left  = area.origin.x - bounds.origin.x;
                const double top   = [frame_view isFlipped] ? area.origin.y - bounds.origin.y : NSMaxY(bounds) - NSMaxY(area);
                // The views that lie over it (a compact column of the sidebar).
                std::vector<ImageRect> covered;
                for (NSView* level = gl; level != nil && level != frame_view && [level superview] != nil; level = [level superview]) {
                    NSArray<NSView*>* siblings = [[level superview] subviews];
                    for (NSUInteger i = [siblings indexOfObjectIdenticalTo:level] + 1; i < [siblings count]; ++i) {
                        NSView* above = [siblings objectAtIndex:i];
                        if ([above isHidden])
                            continue;
                        const NSRect rect  = [above convertRect:[above bounds] toView:frame_view];
                        const double above_top = [frame_view isFlipped] ? rect.origin.y - bounds.origin.y : NSMaxY(bounds) - NSMaxY(rect);
                        covered.push_back({int(std::lround((rect.origin.x - bounds.origin.x) * sx)), int(std::lround(above_top * sy)),
                                           int(std::lround(rect.size.width * sx)), int(std::lround(rect.size.height * sy))});
                    }
                }
                WindowCapture view;
                std::string   view_err, view_code;
                if (capture_canvas(*canvas, view, view_err, view_code)) {
                    const int want_w = int(std::lround(area.size.width * sx)), want_h = int(std::lround(area.size.height * sy));
                    if (std::abs(view.image.width - want_w) > 2 || std::abs(view.image.height - want_h) > 2)
                        add_note(out, "the 3D view's frame (" + std::to_string(view.image.width) + "x" + std::to_string(view.image.height) +
                                          ") is pasted at its own size into an area of " + std::to_string(want_w) + "x" + std::to_string(want_h));
                    paste(out.image, view.image, int(std::lround(left * sx)), int(std::lround(top * sy)), covered);
                } else
                    add_note(out, "the 3D view's area is not drawn: " + view_err);
            }
        }
    }
    return true;
}

}}} // namespace Slic3r::GUI::Mcp
