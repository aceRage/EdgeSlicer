#ifndef slic3r_GUI_WindowAspect_hpp_
#define slic3r_GUI_WindowAspect_hpp_

// Sizing math for View > Window size (presets and the aspect-ratio lock).
// No wx or Windows types, so slic3rutils_tests can check it.
//
// "Capture" is the rectangle a window capture records: on Windows the client
// area (the whole visible window, see MainFrame::MSWWindowProc WM_NCCALCSIZE),
// elsewhere the frame. "Outer" is the window rect the OS sizes, which is the
// capture rect plus the insets (the invisible resize borders on Windows).
// Parentheses around min/max keep this MSVC-safe against windows.h.

#include <algorithm>
#include <cstdlib>
#include <numeric>

namespace Slic3r {
namespace GUI {

struct AspectRatio
{
    int w { 16 };
    int h { 9 };
};

struct Insets
{
    int left { 0 };
    int top { 0 };
    int right { 0 };
    int bottom { 0 };
    int horz() const { return left + right; }
    int vert() const { return top + bottom; }
};

struct SizeWH
{
    int w { 0 };
    int h { 0 };
};

// Matches WMSZ_LEFT .. WMSZ_BOTTOMRIGHT (1..8) of WM_SIZING.
enum class SizingEdge { Left = 1, Right, Top, TopLeft, TopRight, Bottom, BottomLeft, BottomRight };

inline AspectRatio reduce_ratio(int w, int h)
{
    if (w <= 0 || h <= 0)
        return { 16, 9 };
    const int g = std::gcd(w, h);
    return { w / g, h / g };
}

// The other dimension for a given one, rounded to the nearest pixel.
inline int height_for_width(int w, AspectRatio r)
{
    const long long num = 2LL * w * r.h + r.w;
    return int(num / (2LL * r.w));
}
inline int width_for_height(int h, AspectRatio r)
{
    const long long num = 2LL * h * r.w + r.h;
    return int(num / (2LL * r.h));
}

// A fixed preset is offered only when its outer rect fits the work area and is
// not under the minimum outer size.
inline bool preset_fits(SizeWH capture, SizeWH work_area, Insets insets, SizeWH min_outer)
{
    const int ow = capture.w + insets.horz();
    const int oh = capture.h + insets.vert();
    return ow <= work_area.w && oh <= work_area.h && ow >= min_outer.w && oh >= min_outer.h;
}

// Largest capture size with exactly `ratio` (a whole multiple of the reduced
// ratio, so the recording is never off by a rounding pixel) whose outer size
// fits the work area and is at least the minimum outer size. {0,0} when none.
inline SizeWH largest_fit(AspectRatio ratio, SizeWH work_area, Insets insets, SizeWH min_outer)
{
    const AspectRatio r = reduce_ratio(ratio.w, ratio.h);
    const int avail_w = work_area.w - insets.horz();
    const int avail_h = work_area.h - insets.vert();
    if (avail_w <= 0 || avail_h <= 0)
        return {};
    const int k = (std::min)(avail_w / r.w, avail_h / r.h);
    if (k <= 0)
        return {};
    const SizeWH cap { k * r.w, k * r.h };
    if (!preset_fits(cap, work_area, insets, min_outer))
        return {};
    return cap;
}

// Top-left that keeps an outer rect of this size inside the work area. A rect
// larger than the work area keeps its top-left on the work area.
inline void keep_in_work_area(int &x, int &y, SizeWH outer, int work_x, int work_y, SizeWH work_area)
{
    x = (std::max)(work_x, (std::min)(x, work_x + work_area.w - outer.w));
    y = (std::max)(work_y, (std::min)(y, work_y + work_area.h - outer.h));
}

// The ratio "Lock aspect ratio" locks to: the last preset's exact ratio while
// the capture size still has it (within 1 px), otherwise the current size.
inline AspectRatio lock_ratio(SizeWH capture, const AspectRatio *last_preset)
{
    if (last_preset != nullptr && last_preset->w > 0 && last_preset->h > 0 && capture.w > 0 &&
        std::abs(height_for_width(capture.w, *last_preset) - capture.h) <= 1)
        return reduce_ratio(last_preset->w, last_preset->h);
    return reduce_ratio(capture.w, capture.h);
}

// WM_SIZING with the lock on: adjust the proposed outer rect in place so the
// capture rect keeps `ratio`. Side edges drive the width (height grows down),
// top/bottom edges drive the height (width grows right), corners follow the
// width and keep the opposite corner fixed. Both dimensions stop together at
// the minimum and maximum outer size. A max of 0 means no maximum.
inline void constrain_sizing_rect(SizingEdge edge, int &left, int &top, int &right, int &bottom, AspectRatio ratio, Insets insets,
                                  SizeWH min_outer, SizeWH max_outer)
{
    const AspectRatio r = reduce_ratio(ratio.w, ratio.h);
    const int min_cw = (std::max)(1, min_outer.w - insets.horz());
    const int min_ch = (std::max)(1, min_outer.h - insets.vert());
    const int max_cw = max_outer.w > 0 ? (std::max)(1, max_outer.w - insets.horz()) : (1 << 24);
    const int max_ch = max_outer.h > 0 ? (std::max)(1, max_outer.h - insets.vert()) : (1 << 24);

    const bool width_driven = !(edge == SizingEdge::Top || edge == SizingEdge::Bottom);
    int cw, ch;
    if (width_driven) {
        // ceil(min_ch * w / h) keeps the derived height at or above its minimum.
        const int lo = (std::max)(min_cw, int((1LL * min_ch * r.w + r.h - 1) / r.h));
        const int hi = (std::min)(max_cw, int((1LL * max_ch * r.w) / r.h));
        cw = (right - left) - insets.horz();
        cw = (std::max)(lo, (std::min)(cw, (std::max)(lo, hi)));
        ch = height_for_width(cw, r);
    } else {
        const int lo = (std::max)(min_ch, int((1LL * min_cw * r.h + r.w - 1) / r.w));
        const int hi = (std::min)(max_ch, int((1LL * max_cw * r.h) / r.w));
        ch = (bottom - top) - insets.vert();
        ch = (std::max)(lo, (std::min)(ch, (std::max)(lo, hi)));
        cw = width_for_height(ch, r);
    }
    const int ow = cw + insets.horz();
    const int oh = ch + insets.vert();

    const bool moves_left = edge == SizingEdge::Left || edge == SizingEdge::TopLeft || edge == SizingEdge::BottomLeft;
    const bool moves_top  = edge == SizingEdge::Top || edge == SizingEdge::TopLeft || edge == SizingEdge::TopRight;
    if (moves_left)
        left = right - ow;
    else
        right = left + ow;
    if (moves_top)
        top = bottom - oh;
    else
        bottom = top + oh;
}

} // namespace GUI
} // namespace Slic3r

#endif
