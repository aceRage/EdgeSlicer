#include "AdaptiveFlowTable.hpp"

#include "LocalesUtils.hpp"
#include "PrintConfig.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>

namespace Slic3r {

namespace {

double round_to(double value, double step) { return std::round(value / step) * step; }

// Without trailing zeros: "0.2", "12", "4.5".
std::string number_text(double value, int precision)
{
    std::string text = float_to_string_decimal_point(value, precision);
    if (text.find('.') != std::string::npos) {
        text.erase(text.find_last_not_of('0') + 1);
        if (text.back() == '.')
            text.pop_back();
    }
    return text;
}

bool read_number(const std::string &text, double &value)
{
    // Digits and a point only: no signs, exponents, "inf" or "nan".
    if (text.empty() || text.find_first_not_of("0123456789.") != std::string::npos)
        return false;
    size_t used = 0;
    value       = string_to_double_decimal_point(text, &used);
    return used == text.size() && std::isfinite(value);
}

} // namespace

double AdaptiveFlowTable::max_flow_at(double layer_height) const
{
    if (rows.empty())
        return 0.;
    auto next = std::lower_bound(rows.begin(), rows.end(), layer_height, [](const Row &row, double h) { return row.layer_height < h; });
    if (next == rows.begin())
        return next->max_flow;
    if (next == rows.end())
        return rows.back().max_flow;
    const Row   &prev = *(next - 1);
    const double t    = (layer_height - prev.layer_height) / (next->layer_height - prev.layer_height);
    return prev.max_flow + t * (next->max_flow - prev.max_flow);
}

int AdaptiveFlowTable::find(double layer_height) const
{
    for (size_t i = 0; i < rows.size(); ++i)
        if (std::abs(rows[i].layer_height - layer_height) < 0.0005)
            return int(i);
    return -1;
}

bool AdaptiveFlowTable::set_row(double layer_height, double max_flow)
{
    // The stored precision, so what is in use is what is saved.
    layer_height = round_to(layer_height, 0.001);
    max_flow     = round_to(max_flow, 0.0001);
    if (!(layer_height >= 0.001) || layer_height > MAX_LAYER_HEIGHT || !(max_flow >= 0.0001) || max_flow > MAX_FLOW)
        return false;
    if (const int i = this->find(layer_height); i >= 0)
        rows[size_t(i)].max_flow = max_flow;
    else {
        const Row row{ layer_height, max_flow };
        rows.insert(std::upper_bound(rows.begin(), rows.end(), row, [](const Row &a, const Row &b) { return a.layer_height < b.layer_height; }), row);
    }
    return true;
}

std::string AdaptiveFlowTable::serialize() const
{
    std::string out;
    for (const Row &row : rows)
        out += (out.empty() ? "" : " ") + number_text(row.layer_height, 3) + "=" + number_text(row.max_flow, 4);
    return out;
}

AdaptiveFlowTable AdaptiveFlowTable::parse(const std::string &text)
{
    AdaptiveFlowTable  table;
    std::istringstream in(text);
    std::string        token;
    while (in >> token) {
        const size_t eq = token.find('=');
        double       layer_height = 0., max_flow = 0.;
        if (eq == std::string::npos || !read_number(token.substr(0, eq), layer_height) || !read_number(token.substr(eq + 1), max_flow) ||
            table.find(layer_height) >= 0 || !table.set_row(layer_height, max_flow))
            return {};
    }
    return table;
}

double extrusion_line_area(double line_width, double layer_height)
{
    if (!(line_width > 0.) || !(layer_height > 0.))
        return 0.;
    // A flat line with round sides, as Flow::mm3_per_mm(); a line no wider than high is taken as an ellipse.
    return line_width > layer_height ? layer_height * (line_width - layer_height * (1. - 0.25 * M_PI)) : 0.25 * M_PI * line_width * layer_height;
}

AdaptiveFlowTable default_adaptive_flow_rows(const std::string &coefficients, double max_volumetric_speed, double layer_height,
                                             double line_width, double nozzle_diameter)
{
    AdaptiveFlowTable table;
    if (const VolumetricSpeedFit fit = parse_volumetric_speed_coefficients(coefficients); fit.valid)
        // 0.08, 0.12, 0.16, 0.2, 0.24 and 0.28 mm for a 0.4 nozzle.
        for (int tenths = 2; tenths <= 7; ++tenths) {
            const double height = 0.1 * tenths * nozzle_diameter;
            table.set_row(height, fit.max_volumetric_speed(height, line_width));
        }
    if (table.empty())
        // A flow limit of 0 is none at all: some row has to be there to start from.
        table.set_row(layer_height > 0. ? layer_height : 0.2, max_volumetric_speed > 0. ? max_volumetric_speed : AdaptiveFlowTable::MAX_FLOW);
    return table;
}

bool set_adaptive_flow_row(DynamicPrintConfig &filament_config, size_t variant_index, double layer_height, double max_flow)
{
    auto             *tables = filament_config.option<ConfigOptionStrings>("filament_adaptive_flow_table", true);
    AdaptiveFlowTable table  = AdaptiveFlowTable::parse(variant_index < tables->values.size() ? tables->values[variant_index] : std::string());
    if (!table.set_row(layer_height, max_flow))
        return false;
    if (tables->values.size() <= variant_index)
        tables->values.resize(variant_index + 1);
    tables->values[variant_index] = table.serialize();
    auto *adaptive = filament_config.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed", true);
    if (adaptive->values.size() <= variant_index)
        adaptive->values.resize(variant_index + 1, 0);
    adaptive->values[variant_index] = 1;
    return true;
}

bool read_layer_height_tag(const std::string &line, float &layer_height)
{
    for (const std::string_view tag : { std::string_view(";HEIGHT:"), std::string_view("; LAYER_HEIGHT: ") })
        if (line.compare(0, tag.size(), tag) == 0) {
            size_t       used  = 0;
            const double value = string_to_double_decimal_point(std::string_view(line).substr(tag.size()), &used);
            if (used == 0 || !(value > 0.))
                return false;
            layer_height = float(value);
            return true;
        }
    return false;
}

} // namespace Slic3r
