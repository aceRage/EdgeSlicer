#include <unistd.h>
#include <sys/sysctl.h>
#import <wx/osx/cocoa/dataview.h>
#import <wx/textctrl.h>
#import "GUI_Utils.hpp"

namespace Slic3r {
namespace GUI {

void dataview_remove_insets(wxDataViewCtrl* dv) {
    NSScrollView* scrollview = (NSScrollView*) ((wxCocoaDataViewControl*)dv->GetDataViewPeer())->GetWXWidget();
    NSOutlineView* outlineview = scrollview.documentView;
    [outlineview setIntercellSpacing: NSMakeSize(0.0, 1.0)];
    if (@available(macOS 11, *)) {
        [outlineview setStyle:NSTableViewStylePlain];
    }
}

void staticbox_remove_margin(wxStaticBox* sb) {
    NSBox* nativeBox = (NSBox*)sb->GetHandle();
    [nativeBox setBoxType:NSBoxCustom];
    [nativeBox setBorderWidth:0];
}

// A multiline wxTextCtrl's peer is an NSTextView inside an NSScrollView, so GetHandle() returns
// the scroll view; a single-line control's handle is not one, so this returns nil.
static NSTextView* textctrl_text_view(wxTextCtrl* ctrl) {
    NSScrollView* scrollview = (NSScrollView*) ctrl->GetHandle();
    if (![scrollview isKindOfClass:[NSScrollView class]])
        return nil;
    NSView* document = scrollview.documentView;
    return [document isKindOfClass:[NSTextView class]] ? (NSTextView*) document : nil;
}

// Every property is set on every call, because TextCtrl::BUILD hands out controls from a pool
// shared by all multiline fields, so one last used for G-code reaches a prose field with a code
// field's settings still on it.
void textctrl_set_substitutions(wxTextCtrl* ctrl, bool is_code) {
    NSTextView* textview = textctrl_text_view(ctrl);
    [textview setAutomaticTextReplacementEnabled:NO];
    [textview setAutomaticQuoteSubstitutionEnabled:NO];
    [textview setAutomaticDashSubstitutionEnabled:NO];
    [textview setContinuousSpellCheckingEnabled:NO];
    [textview setAutomaticSpellingCorrectionEnabled:NO];
    [textview setSmartInsertDeleteEnabled:!is_code];
}

bool is_debugger_present()
// Returns true if the current process is being debugged (either
// running under the debugger or has a debugger attached post facto).
// https://stackoverflow.com/a/2200786/3289421
{
    int                 junk;
    int                 mib[4];
    struct kinfo_proc   info;
    size_t              size;

    // Initialize the flags so that, if sysctl fails for some bizarre
    // reason, we get a predictable result.

    info.kp_proc.p_flag = 0;

    // Initialize mib, which tells sysctl the info we want, in this case
    // we're looking for information about a specific process ID.

    mib[0] = CTL_KERN;
    mib[1] = KERN_PROC;
    mib[2] = KERN_PROC_PID;
    mib[3] = getpid();

    // Call sysctl.

    size = sizeof(info);
    junk = sysctl(mib, sizeof(mib) / sizeof(*mib), &info, &size, NULL, 0);
    assert(junk == 0);

    // We're being debugged if the P_TRACED flag is set.

    return ( (info.kp_proc.p_flag & P_TRACED) != 0 );
}

}
}

