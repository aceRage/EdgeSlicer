#include "Extruder.hpp"
#include "PrintConfig.hpp"

#include <algorithm>

namespace Slic3r {

double Extruder::m_share_E = 0.;
std::vector<Extruder::SharedRetraction> Extruder::m_shared_retractions(1);

Extruder::Extruder(unsigned int id, GCodeConfig *config, bool share_extruder) :
    m_id(id),
    m_config(config),
    m_share_extruder(share_extruder)
{
    reset();
    
    // cache values that are going to be called often
    m_e_per_mm3 = this->filament_flow_ratio();
    m_e_per_mm3 /= this->filament_crossection();
}

void Extruder::set_shared_retraction(size_t slot)
{
    if (slot >= m_shared_retractions.size())
        m_shared_retractions.resize(slot + 1);
    m_shared_retraction = slot;
}

double Extruder::extrude(double dE)
{
    // BBS
    if (m_share_extruder) {
        if (m_config->use_relative_e_distances)
            m_share_E = 0.;
        m_share_E += dE;
        m_absolute_E += dE;
        if (dE < 0.)
            shared().retracted -= dE;
    } else {
        // in case of relative E distances we always reset to 0 before any output
        if (m_config->use_relative_e_distances)
            m_E = 0.;
        m_E          += dE;
        m_absolute_E += dE;
        if (dE < 0.)
            m_retracted -= dE;
    }
    return dE;
}

/* This method makes sure the extruder is retracted by the specified amount
   of filament and returns the amount of filament retracted.
   If the extruder is already retracted by the same or a greater amount, 
   this method is a no-op.
   The restart_extra argument sets the extra length to be used for
   unretraction. Unless the length is zero, any restart_extra value supplied
   will overwrite the previous one if any, but see store_restart_extra(). */
double Extruder::retract(double length, double restart_extra, bool toolchange)
{
    // BBS
    if (m_share_extruder) {
        if (m_config->use_relative_e_distances)
            m_share_E = 0.;
        double to_retract = std::max(0., length - shared().retracted);
        if (to_retract > 0.) {
            m_share_E             -= to_retract;
            m_absolute_E          -= to_retract;
            shared().retracted     += to_retract;
        }
        // Set even when nothing is left to retract: a wipe may have finished the retraction, and its
        // extra length must still be primed. A zero length retracts nothing, so it keeps the extra
        // length of the retraction still pending, if any. Keep both cases when syncing with PrusaSlicer
        // (sets it only inside `to_retract > 0`, losing the extra after a wipe) or BambuStudio (its
        // `length + EPSILON >= retracted` guard still primes the extra with a zero length).
        if (length > EPSILON)
            this->store_restart_extra(restart_extra, toolchange);
        return to_retract;
    } else {
        // in case of relative E distances we always reset to 0 before any output
        if (m_config->use_relative_e_distances)
            m_E = 0.;
        double to_retract = std::max(0., length - m_retracted);
        if (to_retract > 0.) {
            m_E             -= to_retract;
            m_absolute_E    -= to_retract;
            m_retracted     += to_retract;
        }
        if (length > EPSILON)
            this->store_restart_extra(restart_extra, toolchange);
        return to_retract;
    }
}

// The first travel after a tool change retracts like any other. The filament is already retracted by the tool change
// then, so that travel must not replace the tool change's extra length with its own before it was primed.
// (Bambu Studio keeps it when the later retraction is the shorter one, PrusaSlicer when nothing is left to retract.)
void Extruder::store_restart_extra(double restart_extra, bool toolchange)
{
    bool &pending = m_share_extruder ? shared().toolchange_extra_pending : m_toolchange_extra_pending;
    if (pending && !toolchange)
        return;
    (m_share_extruder ? shared().restart_extra : m_restart_extra) = restart_extra;
    // With no extra length for tool changes the travel's own one applies, as it always did.
    pending = toolchange && restart_extra != 0.;
}

double Extruder::unretract(double extra)
{
    // BBS
    if (m_share_extruder) {
        // The extra length goes with the retraction it was asked for: a tool change retracts with the old filament
        // and unretracts with the new one.
        double dE = shared().retracted + shared().restart_extra;
        if (dE != 0.)
            dE += extra;
        this->extrude(dE);
        shared().retracted     = 0.;
        shared().restart_extra = 0.;
        shared().toolchange_extra_pending = false;
        return dE;
    } else {
        double dE = m_retracted + m_restart_extra;
        if (dE != 0.)
            dE += extra;
        this->extrude(dE);
        m_retracted     = 0.;
        m_restart_extra = 0.;
        m_toolchange_extra_pending = false;
        return dE;
    }
}

// Setting the retract state from the script.
// Sets current retraction value & restart extra filament amount if retracted > 0.
void Extruder::set_retracted(double retracted, double restart_extra)
{
    if (retracted < - EPSILON)
        throw Slic3r::RuntimeError("Custom G-code reports negative z_retracted.");
    // The extra length still pending, handed back as it was, may be negative (retract_restart_extra_toolchange).
    double    &pending_extra = m_share_extruder ? shared().restart_extra : m_restart_extra;
    bool      &pending       = m_share_extruder ? shared().toolchange_extra_pending : m_toolchange_extra_pending;
    const bool same_extra    = std::abs(restart_extra - pending_extra) < EPSILON;
    if (restart_extra < - EPSILON && !same_extra)
        throw Slic3r::RuntimeError("Custom G-code reports negative z_restart_extra.");

    // Custom G-code writes e_retracted through this setter. On SEMM the live retract
    // length lives in the shared scalar, so keep R/W on the same storage retract() uses.
    double &retracted_state = m_share_extruder ? shared().retracted : m_retracted;
    if (retracted > EPSILON) {
        retracted_state = retracted;
        if (!same_extra) {
            pending_extra = restart_extra < EPSILON ? 0 : restart_extra;
            pending       = false;
        }
    } else {
        retracted_state = 0;
        pending_extra   = 0;
        pending         = false;
    }
}

// Used filament volume in mm^3.
double Extruder::extruded_volume() const
{
    // BBS
    if (m_share_extruder) {
        // FIXME: need to count m_retracted for share extruder machine
        return this->used_filament() * this->filament_crossection();
    } else {
        return this->used_filament() * this->filament_crossection();
    }
}

// Used filament length in mm.
double Extruder::used_filament() const
{
    // BBS
    if (m_share_extruder) {
        // FIXME: need to count retracted length for share-extruder machine
        return m_absolute_E;
    } else {
        return m_absolute_E + m_retracted;
    }
}

double Extruder::filament_diameter() const
{
    return m_config->filament_diameter.get_at(m_id);
}

double Extruder::filament_density() const
{
    return m_config->filament_density.get_at(m_id);
}

double Extruder::filament_cost() const
{
    return m_config->filament_cost.get_at(m_id);
}

double Extruder::filament_flow_ratio() const
{
    return get_value_at(*m_config, m_config->filament_flow_ratio, ConfigFlowDomain::Filament, m_id);
}

// Return a "retract_before_wipe" percentage as a factor clamped to <0, 1>
double Extruder::retract_before_wipe() const
{
    return std::clamp(m_config->retract_before_wipe.get_at(m_id) * 0.01, 0., 1.);
}

// Orca:
// Return a "retract_after_wipe" percentage as a factor clamped to <0, 1 - retract_before_wipe>
double Extruder::retract_after_wipe() const
{
    return std::min(std::clamp(m_config->retract_after_wipe.get_at(m_id) * 0.01, 0., 1.), 1. - retract_before_wipe());
}

double Extruder::retraction_length() const
{
    return m_config->retraction_length.get_at(m_id);
}

double Extruder::retract_lift() const
{
    return m_config->z_hop.get_at(m_id);
}

int Extruder::retract_speed() const
{
    return int(floor(m_config->retraction_speed.get_at(m_id)+0.5));
}

bool Extruder::use_firmware_retraction() const
{
    return m_config->use_firmware_retraction;
}

int Extruder::deretract_speed() const
{
    int speed = int(floor(m_config->deretraction_speed.get_at(m_id)+0.5));
    return (speed > 0) ? speed : this->retract_speed();
}

double Extruder::retract_restart_extra() const
{
    return m_config->retract_restart_extra.get_at(m_id);
}

double Extruder::retract_length_toolchange() const
{
    return m_config->retract_length_toolchange.get_at(m_id);
}

double Extruder::retract_restart_extra_toolchange() const
{
    return m_config->retract_restart_extra_toolchange.get_at(m_id);
}

double Extruder::travel_slope() const
{
    return m_config->travel_slope.get_at(m_id) * PI / 180;
}

}
