#ifndef slic3r_calib_dlg_hpp_
#define slic3r_calib_dlg_hpp_

#include "wxExtensions.hpp"
#include "GUI_Utils.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/RoundedRectangle.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/TextInput.hpp"
#include "Widgets/LabeledStaticBox.hpp"
#include "Widgets/RadioGroup.hpp"
#include "GUI_App.hpp"
#include "wx/hyperlink.h"
#include <wx/radiobox.h>
#include "libslic3r/calib.hpp"
#include "libslic3r/FirstLayerTest.hpp"
#include "libslic3r/MaxFlowTest.hpp"

#include <array>
#include <vector>

namespace Slic3r { namespace GUI {

class PA_Calibration_Dlg : public DPIDialog
{
public:
    PA_Calibration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater);
    ~PA_Calibration_Dlg();
    void on_dpi_changed(const wxRect& suggested_rect) override;
	void on_show(wxShowEvent& event);
protected:
    void reset_params();
	virtual void on_start(wxCommandEvent& event);
	virtual void on_extruder_type_changed(wxCommandEvent& event);
	virtual void on_method_changed(wxCommandEvent& event);

protected:
	bool m_bDDE;
	Calib_Params m_params;


	RadioGroup* m_rbExtruderType;
	RadioGroup* m_rbMethod;
	TextInput* m_tiStartPA;
	TextInput* m_tiEndPA;
	TextInput* m_tiPAStep;
	CheckBox* m_cbPrintNum;
	TextInput* m_tiBMAccels;
	TextInput* m_tiBMSpeeds;

};

class Temp_Calibration_Dlg : public DPIDialog
{
public:
    Temp_Calibration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater);
    ~Temp_Calibration_Dlg();
    void on_dpi_changed(const wxRect& suggested_rect) override;

protected:
    
    virtual void on_start(wxCommandEvent& event);
    virtual void on_filament_type_changed(wxCommandEvent& event);
    Calib_Params m_params;

    RadioGroup* m_rbFilamentType;
    TextInput* m_tiStart;
    TextInput* m_tiEnd;
    TextInput* m_tiStep;
};

class MaxVolumetricSpeed_Test_Dlg : public DPIDialog
{
public:
    MaxVolumetricSpeed_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater);
    ~MaxVolumetricSpeed_Test_Dlg();
    void on_dpi_changed(const wxRect& suggested_rect) override;
    bool Show(bool show = true) override;

private:
    // Edge: the layer height, and what the printer reaches with it.
    bool        read_layer_height(double& layer_height) const;
    MaxFlowTest plan(double start, double end, double step, double layer_height) const;
    void        update_reach();
    double      m_nozzle{ 0. };
    double      m_min_layer_height{ 0. };
    TextInput*  m_tiLayerHeight{ nullptr };
    Label*      m_reach{ nullptr };

protected:

    virtual void on_start(wxCommandEvent& event);
    Calib_Params m_params;

    TextInput* m_tiStart;
    TextInput* m_tiEnd;
    TextInput* m_tiStep;
};

class VFA_Test_Dlg : public DPIDialog {
public:
    VFA_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater);
    ~VFA_Test_Dlg();
    void on_dpi_changed(const wxRect& suggested_rect) override;

protected:
    virtual void on_start(wxCommandEvent& event);
    Calib_Params m_params;

    TextInput* m_tiStart;
    TextInput* m_tiEnd;
    TextInput* m_tiStep;
    CheckBox*  m_cbAutoAdjust; // Orca #14759
    CheckBox*  m_cbResize;     // Orca #14759
};


class Retraction_Test_Dlg : public DPIDialog
{
public:
    Retraction_Test_Dlg (wxWindow* parent, wxWindowID id, Plater* plater);
    ~Retraction_Test_Dlg ();
    void on_dpi_changed(const wxRect& suggested_rect) override;

protected:

    virtual void on_start(wxCommandEvent& event);
    Calib_Params m_params;

    TextInput* m_tiStart;
    TextInput* m_tiEnd;
    TextInput* m_tiStep;
};

class TempRetract_Calibration_Dlg : public DPIDialog
{
public:
    TempRetract_Calibration_Dlg(wxWindow *parent, wxWindowID id, Plater *plater);
    ~TempRetract_Calibration_Dlg();
    int  ShowModal() override;
    void on_dpi_changed(const wxRect &suggested_rect) override;

protected:
    virtual void on_start(wxCommandEvent &event);
    void         update_summary();
    void         reset_to_defaults();
    static bool  filament_default_params(Calib_Params &params);
    static const DynamicPrintConfig *slot1_filament_config();
    bool         read_params(Calib_Params &params, wxString *error) const;
    double       bed_width() const;

    Calib_Params m_params;

    TextInput *m_tiStartTemp;
    TextInput *m_tiEndTemp;
    TextInput *m_tiTempStep;
    TextInput *m_tiBandHeight;
    TextInput *m_tiRetractStart;
    TextInput *m_tiRetractEnd;
    TextInput *m_tiRetractStep;
    TextInput *m_tiFilletRadius;
    CheckBox  *m_cbLabels;
    CheckBox  *m_cbWaitTemp;
    CheckBox  *m_cbFillet;
    CheckBox  *m_cbNoZHop;
    wxStaticText *m_stSummary;
    wxStaticText *m_stRangeNote;
};

class Input_Shaping_Freq_Test_Dlg : public DPIDialog
{
public:
    Input_Shaping_Freq_Test_Dlg (wxWindow* parent, wxWindowID id, Plater* plater);
    ~Input_Shaping_Freq_Test_Dlg ();
    void on_dpi_changed(const wxRect& suggested_rect) override;
    
protected:

    virtual void on_start(wxCommandEvent& event);
    Calib_Params m_params;

    RadioGroup* m_rbModel;
    RadioGroup* m_rbType;
    TextInput* m_tiFreqStartX;
    TextInput* m_tiFreqEndX;
    TextInput* m_tiFreqStartY;
    TextInput* m_tiFreqEndY;
    TextInput* m_tiDampingFactor;
};

class Input_Shaping_Damp_Test_Dlg : public DPIDialog
{
public:
    Input_Shaping_Damp_Test_Dlg (wxWindow* parent, wxWindowID id, Plater* plater);
    ~Input_Shaping_Damp_Test_Dlg ();
    void on_dpi_changed(const wxRect& suggested_rect) override;
    
protected:

    virtual void on_start(wxCommandEvent& event);
    Calib_Params m_params;

    RadioGroup* m_rbModel;
    RadioGroup* m_rbType;
    TextInput* m_tiFreqX;
    TextInput* m_tiFreqY;
    TextInput* m_tiDampingFactorStart;
    TextInput* m_tiDampingFactorEnd;
};

class Cornering_Test_Dlg : public DPIDialog
{
public:
    Cornering_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater);
    ~Cornering_Test_Dlg();
    void on_dpi_changed(const wxRect& suggested_rect) override;
    
protected:
    virtual void on_start(wxCommandEvent& event);
    Calib_Params m_params;

    RadioGroup* m_rbModel;
    TextInput* m_tiJDStart;
    TextInput* m_tiJDEnd;
};

class IroningFlow_Test_Dlg : public DPIDialog
{
public:
    IroningFlow_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater);
    ~IroningFlow_Test_Dlg();
    void on_dpi_changed(const wxRect& suggested_rect) override;

protected:
    virtual void on_start(wxCommandEvent& event);
    Calib_Params m_params;

    TextInput* m_tiStart;
    TextInput* m_tiEnd;
    TextInput* m_tiLength;
};

// Edge: Calibration > First layer > Start test. A value past the safety limits snaps back to the limit when its field is left
// or OK is pressed, and a line says which rule it was.
class FirstLayer_Calibration_Dlg : public DPIDialog
{
public:
    FirstLayer_Calibration_Dlg(wxWindow* parent);
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    struct Range
    {
        TextInput* from{ nullptr };
        TextInput* to{ nullptr };
        TextInput* step{ nullptr };

        std::array<TextInput*, 3> fields() const { return { from, to, step }; }
        bool read(FirstLayerTestRange& range) const;
        void write(const FirstLayerTestRange& range) const;
    };

    int                       filament_slot() const; // from 0
    const DynamicPrintConfig& filament_config() const;
    FirstLayerTestSetup       setup() const;
    bool                      snap(); // true when a value changed
    void                      update();
    void                      on_start();

    std::vector<InfillPattern> m_patterns; // rows of m_pattern
    wxString                   m_snapped;  // what snap() changed, until the next edit
    FirstLayerTest             m_test;     // what the fields say; not valid while they are wrong

    Range         m_z, m_flow;
    ComboBox*     m_pattern{ nullptr };
    ComboBox*     m_filament{ nullptr }; // with more than one slot
    ::Label*      m_error{ nullptr };
    ::Label*      m_info{ nullptr };
    Button*       m_ok{ nullptr };
};
}} // namespace Slic3r::GUI
#endif
