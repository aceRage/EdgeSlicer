#ifndef slic3r_Utils_ProfileDescription_hpp_
#define slic3r_Utils_ProfileDescription_hpp_

#include <string>
#include <wx/string.h>
#include "slic3r/GUI/I18N.hpp"

namespace Slic3r { namespace ProfileDescription {

// The "description" texts of the stock process presets (resources/profiles/<vendor>/process), here only so that
// xgettext finds them. A text is translated only when it is letter for letter the profile's, so the profiles'
// wording is copied as it is, clumsy or not: profile syncs bring it back anyway. To word a sentence better in
// one language, English included, change its .po file. scripts/orca_extra_profile_check.py reports a stock
// description that is missing here or in the translation files.
inline constexpr const char* const PROCESS_DESCRIPTIONS[] = {
    L("It has a small layer height, and results in almost negligible layer lines and high printing quality. It is suitable for most general printing cases."),
    L("Compared with the default profile of a 0.2 mm nozzle, it has lower speeds and acceleration, and the sparse infill pattern is Cross Hatch. So, it results in much higher printing quality, but a much longer printing time."),
    L("Compared with the default profile of a 0.2 mm nozzle, it has a slightly bigger layer height, and results in almost negligible layer lines, and slightly shorter printing time."),
    L("Compared with the default profile of a 0.2 mm nozzle, it has a bigger layer height, and results in slightly visible layer lines, but shorter printing time."),
    L("Compared with the default profile of a 0.2 mm nozzle, it has a smaller layer height, and results in almost invisible layer lines and higher printing quality, but shorter printing time."),
    L("Compared with the default profile of a 0.2 mm nozzle, it has a smaller layer lines, lower speeds and acceleration, and the sparse infill pattern is Cross Hatch. So, it results in almost invisible layer lines and much higher printing quality, but much longer printing time."),
    L("Compared with the default profile of 0.2 mm nozzle, it has a smaller layer height, and results in minimal layer lines and higher printing quality, but shorter printing time."),
    L("Compared with the default profile of a 0.2 mm nozzle, it has a smaller layer lines, lower speeds and acceleration, and the sparse infill pattern is Cross Hatch. So, it results in minimal layer lines and much higher printing quality, but much longer printing time."),
    L("It has a general layer height, and results in general layer lines and printing quality. It is suitable for most general printing cases."),
    L("Compared with the default profile of a 0.4 mm nozzle, it has more wall loops and a higher sparse infill density. So, it results in higher strength of the prints, but more filament consumption and longer printing time."),
    L("Compared with the default profile of a 0.4 mm nozzle, it has a bigger layer height, and results in more apparent layer lines and lower printing quality, but slightly shorter printing time."),
    L("Compared with the default profile of a 0.4 mm nozzle, it has a bigger layer height, and results in more apparent layer lines and lower printing quality, but shorter printing time."),
    L("Compared with the default profile of a 0.4 mm nozzle, it has a smaller layer height, and results in less apparent layer lines and higher printing quality, but longer printing time."),
    L("Compared with the default profile of a 0.4 mm nozzle, it has a smaller layer height, lower speeds and acceleration, and the sparse infill pattern is Cross Hatch. So, it results in less apparent layer lines and much higher printing quality, but much longer printing time."),
    L("Compared with the default profile of a 0.4 mm nozzle, it has a smaller layer height, and results in almost negligible layer lines and higher printing quality, but longer printing time."),
    L("Compared with the default profile of a 0.4 mm nozzle, it has a smaller layer height, lower speeds and acceleration, and the sparse infill pattern is Cross Hatch. So, it results in almost negligible layer lines and much higher printing quality, but much longer printing time."),
    L("Compared with the default profile of a 0.4 mm nozzle, it has a smaller layer height, and results in almost negligible layer lines and longer printing time."),
    L("It has a big layer height, and results in apparent layer lines and ordinary printing quality and printing time."),
    L("Compared with the default profile of a 0.6 mm nozzle, it has more wall loops and a higher sparse infill density. So, it results in higher strength of the prints, but more filament consumption and longer printing time."),
    L("Compared with the default profile of a 0.6 mm nozzle, it has a bigger layer height, and results in more apparent layer lines and lower printing quality, but shorter printing time in some printing cases."),
    L("Compared with the default profile of a 0.6 mm nozzle, it has a bigger layer height, and results in much more apparent layer lines and much lower printing quality, but shorter printing time in some printing cases."),
    L("Compared with the default profile of a 0.6 mm nozzle, it has a smaller layer height, and results in less apparent layer lines and slight higher printing quality, but longer printing time."),
    L("Compared with the default profile of a 0.6 mm nozzle, it has a smaller layer height, and results in less apparent layer lines and higher printing quality, but longer printing time."),
    L("It has a very big layer height, and results in very apparent layer lines, low printing quality and general printing time."),
    L("Compared with the default profile of a 0.8 mm nozzle, it has a bigger layer height, and results in very apparent layer lines and much lower printing quality, but shorter printing time in some printing cases."),
    L("Compared with the default profile of a 0.8 mm nozzle, it has a much bigger layer height, and results in extremely apparent layer lines and much lower printing quality, but much shorter printing time in some printing cases."),
    L("Compared with the default profile of a 0.8 mm nozzle, it has a slightly smaller layer height, and results in slightly less but still apparent layer lines and slightly higher printing quality, but longer printing time in some printing cases."),
    L("Compared with the default profile of a 0.8 mm nozzle, it has a smaller layer height, and results in less but still apparent layer lines and slightly higher printing quality, but longer printing time in some printing cases."),
    L("Compared with the default profile of a 0.2 mm nozzle, it has a smaller layer height, and results in almost invisible layer lines and higher printing quality, but longer printing time."),
    L("High quality profile for 0.2mm nozzle, prioritizing print quality."),
    L("High quality profile for 0.16mm layer height, prioritizing print quality and strength."),
    L("Standard profile for 0.16mm layer height, prioritizing speed."),
    L("High quality profile for 0.2mm layer height, prioritizing strength and print quality."),
    L("Standard profile for 0.4mm nozzle, prioritizing speed."),
    L("High quality profile for 0.6mm nozzle, prioritizing print quality and strength."),
    L("Strength profile for 0.6mm nozzle, prioritizing strength."),
    L("Standard profile for 0.6mm nozzle, prioritizing speed."),
    L("High quality profile for 0.8mm nozzle, prioritizing print quality."),
    L("Strength profile for 0.8mm nozzle, prioritizing strength."),
    L("Standard profile for 0.8mm nozzle, prioritizing speed."),
    L("Lower-acceleration profile for the 0.4mm nozzle. Use it when the printer sits on a wobbly desk or shelf"),
    L("It has a smaller layer height and results in smoother surface and higher printing quality."),
    L("It has a balanced layer height for good quality and reasonable printing time."),
    L("It has a bigger layer height for faster printing but with more visible layer lines."),
    L("It has the biggest layer height for fastest printing but with very visible layer lines."),
    L("It has a big layer height with optimized settings for stronger parts."),
    L("Using a smaller layer height than the default 0.4 mm nozzle profile produces smoother color transitions. Print time will increase."),
    L("Standard profile for the Snapmaker U1 mixed-nozzle configuration (T0/T1 = 0.4 mm, T2/T3 = 0.6 mm). Line widths are percentages of the nozzle diameter so each tool prints at its own width. Use T0/T1 for detail and outer walls, T2/T3 for fast infill or large structural features. The prime tower is off by default."),
};

// What a preset's description reads as in the user's language. Only a stock preset's is translated; a preset of
// the user's own, or one that came in a project, is shown as it was written.
inline wxString shown(const std::string& description, bool is_system)
{
    const wxString text = wxString::FromUTF8(description.c_str());
    return is_system && !text.empty() ? _(text) : text;
}

}} // namespace Slic3r::ProfileDescription

#endif // slic3r_Utils_ProfileDescription_hpp_
