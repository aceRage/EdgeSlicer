// Edge, the MCP port on macOS: see MacAgentApp.hpp.

#include "MacAgentApp.hpp"

#include <wx/app.h>
#include <wx/event.h>
#include <wx/eventfilter.h>
#include <wx/window.h>

#include <boost/log/trivial.hpp>

#import <AppKit/AppKit.h>
#import <objc/runtime.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

void hide_ns_window(NSWindow* window)
{
    if (window == nil)
        return;
    [window setAnimationBehavior:NSWindowAnimationBehaviorNone]; // an alert's fade-in would set its alpha back to 1
    [window setAlphaValue:0.0];
    [window setIgnoresMouseEvents:YES];
    [window setHasShadow:NO];
}

// wx's own windows (wxNSWindow, wxNSPanel): an alert the system draws is neither.
bool is_wx_window(NSWindow* window)
{
    for (NSString* name : {@"wxNSWindow", @"wxNSPanel"})
        if (Class cls = NSClassFromString(name); cls != nil && [window isKindOfClass:cls])
            return true;
    return false;
}

// The app's open system message box: the modal window when it is not one of wx's.
NSWindow* open_alert()
{
    NSWindow* window = [NSApp modalWindow];
    return window != nil && !is_wx_window(window) ? window : nil;
}

NSButton* find_button(NSView* view, NSString* title)
{
    if ([view isKindOfClass:[NSButton class]] && [[[(NSButton*) view title]
            stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]] isEqualToString:title])
        return (NSButton*) view;
    for (NSView* child in [view subviews])
        if (NSButton* found = find_button(child, title))
            return found;
    return nil;
}

// Hides each top-level window as wx shows it: wxWindowMac::Show() sends wxEVT_SHOW before the window is ordered on
// screen (wxNonOwnedWindow::Show), so it is never drawn visible.
class HideOnShow final : public wxEventFilter
{
public:
    int FilterEvent(wxEvent& event) override
    {
        if (event.GetEventType() == wxEVT_SHOW && static_cast<wxShowEvent&>(event).IsShown())
            if (auto* window = wxDynamicCast(event.GetEventObject(), wxWindow); window != nullptr && window->IsTopLevel())
                mac_agent_hide_window(*window);
        return Event_Skip;
    }
};

// A window the system draws for the app (a message box, NSAlert) is no wx window and sends no wxEVT_SHOW, and an
// alert fades in as it comes up: so every window of the process is also hidden as it is ordered on screen, the
// moment before it is. -[NSWindow orderWindow:relativeTo:] is where orderFront:, makeKeyAndOrderFront: and a
// modal session's ordering all end.
IMP g_order_window = nullptr;

void order_window_hidden(id self, SEL cmd, NSWindowOrderingMode place, NSInteger other)
{
    if (place != NSWindowOut)
        hide_ns_window((NSWindow*) self);
    reinterpret_cast<void (*)(id, SEL, NSWindowOrderingMode, NSInteger)>(g_order_window)(self, cmd, place, other);
}

} // namespace

void mac_agent_app_start()
{
    static bool started = false;
    if (started)
        return;
    started = true;
    // NSApp does not exist yet (wx makes it, as its own subclass, in wxApp::DoInitGui), so the policy is set as it
    // finishes launching: before the Dock or the menu bar have taken the app in. A process can always lower its
    // own policy; nothing needs a permission.
    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationWillFinishLaunchingNotification
                                                      object:nil
                                                       queue:nil
                                                  usingBlock:^(NSNotification* note) {
                                                      (void) note;
                                                      [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
                                                      BOOST_LOG_TRIVIAL(info) << "agent test mode (macOS): activation policy "
                                                                              << long([NSApp activationPolicy]) << " (2: prohibited)";
                                                  }];
    // Never deleted: it filters until the process ends.
    wxEvtHandler::AddFilter(new HideOnShow());
    if (Method order = class_getInstanceMethod([NSWindow class], @selector(orderWindow:relativeTo:)); order != nullptr)
        g_order_window = method_setImplementation(order, (IMP) order_window_hidden);
}

void mac_agent_hide_window(wxWindow& window)
{
    hide_ns_window((NSWindow*) window.MacGetTopLevelWindowRef());
}

void mac_agent_run_pending_in_alert()
{
    dispatch_async(dispatch_get_main_queue(), ^{
        if (wxTheApp != nullptr && open_alert() != nil)
            wxTheApp->ProcessPendingEvents();
    });
}

bool mac_agent_press_alert_button(const std::string& label, int timeout_ms)
{
    struct Press
    {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    done = false, pressed = false, abandoned = false;
    };
    auto              press = std::make_shared<Press>();
    const std::string text  = label;
    dispatch_async(dispatch_get_main_queue(), ^{
        // Held to the end, so the caller learns of every click it asked for and none comes after it gave up.
        std::lock_guard<std::mutex> lock(press->mutex);
        if (press->abandoned)
            return; // the caller has given up: no late click
        bool pressed = false;
        @autoreleasepool {
            NSString* want = [[NSString stringWithUTF8String:text.c_str()]
                stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            NSWindow* alert  = open_alert();
            NSButton* button = alert != nil && want != nil ? find_button([alert contentView], want) : nil;
            if (button != nil && [button isEnabled]) {
                [button performClick:nil]; // the button's own click: the alert ends its modal loop with its code
                pressed = true;
            }
        }
        press->pressed = pressed;
        press->done    = true;
        press->cv.notify_all();
    });
    std::unique_lock<std::mutex> lock(press->mutex);
    if (!press->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return press->done; }))
        press->abandoned = true; // not run yet (the main thread is busy): it will do nothing when it does
    return press->done && press->pressed;
}

}}} // namespace Slic3r::GUI::Mcp
