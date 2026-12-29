#include "FirstLayerTest.hpp"

#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "LocalesUtils.hpp"
#include "Model.hpp"
#include "Polygon.hpp"
#include "Tesselate.hpp"
#include "Utils.hpp"
#include "calib.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <regex>
#include <sstream>

namespace Slic3r {

namespace {

constexpr double tolerance = 1e-6;

double hundredths(double v)
{
    const double r = std::round(v * 100.) / 100.;
    return r == 0. ? 0. : r; // no -0
}

} // namespace

// ---- limits -------------------------------------------------------------------------------------------------------------

bool   FirstLayerTestLimits::impossible() const { return this->lowest() > this->highest() + tolerance; }
bool   FirstLayerTestLimits::allows(double dz) const { return dz >= dz_min - tolerance && dz <= dz_max + tolerance; }
double FirstLayerTestLimits::lowest() const { return hundredths(std::ceil(dz_min * 100. - tolerance) / 100.); }
double FirstLayerTestLimits::highest() const { return hundredths(std::floor(dz_max * 100. + tolerance) / 100.); }

FirstLayerTestLimits first_layer_test_limits(double layer_height, double z_sum, double flow_max)
{
    using Rule = FirstLayerTestLimits::Rule;
    FirstLayerTestLimits limits;
    limits.dz_min = -first_layer_test_max_drop_share * layer_height;
    limits.rule   = Rule::LayerShare;
    auto raise = [&limits](double dz, Rule rule) {
        if (dz > limits.dz_min) {
            limits.dz_min = dz;
            limits.rule   = rule;
        }
    };
    raise(-first_layer_test_max_drop, Rule::Depth);
    raise(first_layer_test_min_z - (layer_height + z_sum), Rule::CommandedZ);
    raise(layer_height * flow_max / first_layer_test_max_over_fill - layer_height, Rule::OverFill);
    limits.dz_max = std::min(first_layer_test_max_rise_share * layer_height, first_layer_test_max_rise);
    return limits;
}

double first_layer_test_safe_z(double layer_height, double z_sum, double highest_dz, double z_hop)
{
    return layer_height + z_sum + std::max(0., highest_dz) + std::max(0.6, z_hop);
}

// ---- the presets ----------------------------------------------------------------------------------------------------------

FirstLayerTestSetup first_layer_test_setup(const ConfigBase &printer, const ConfigBase &process, const ConfigBase &filament)
{
    FirstLayerTestSetup setup;
    if (const auto *opt = process.option<ConfigOptionFloat>("initial_layer_print_height"))
        setup.layer_height = opt->value;
    if (const auto *opt = process.option<ConfigOptionFloat>("bottom_solid_infill_flow_ratio"))
        setup.flow = opt->value;
    if (const auto *opt = printer.option<ConfigOptionFloats>("nozzle_diameter"); opt != nullptr && !opt->values.empty())
        setup.nozzle_diameter = opt->values.front();
    if (const auto *opt = printer.option<ConfigOptionFloat>("z_offset"))
        setup.z_offset = opt->value;
    if (const auto *opt = filament.option<ConfigOptionFloats>("filament_z_offset"); opt != nullptr && !opt->values.empty())
        setup.filament_z_offset = opt->values.front();
    return setup;
}

Pointfs first_layer_test_printable(const ConfigBase &printer)
{
    const auto *bed = printer.option<ConfigOptionPoints>("printable_area");
    if (bed == nullptr || bed->values.size() < 3)
        return {};
    const auto *nozzles = printer.option<ConfigOptionPointsGroups>("extruder_printable_area");
    if (nozzles == nullptr || nozzles->values.empty())
        return bed->values;
    auto polygon = [](const Pointfs &points) {
        Polygon out;
        for (const Vec2d &p : points)
            out.points.emplace_back(Point::new_scale(p.x(), p.y()));
        out.make_counter_clockwise();
        return out;
    };
    Polygons area { polygon(bed->values) };
    for (const Vec2ds &points : nozzles->values)
        if (points.size() >= 3)
            area = intersection(area, Polygons { polygon(points) });
    if (area.empty())
        return {};
    Pointfs out;
    for (const Point &p : std::max_element(area.begin(), area.end(), [](const Polygon &a, const Polygon &b) { return a.area() < b.area(); })->points)
        out.emplace_back(unscale(p));
    return out;
}

bool start_gcode_moves_z(const std::string &start_gcode)
{
    static const std::regex command(R"((?:^|\n)[ \t]*(?:G29\.1|SET_GCODE_OFFSET)[^\n;]*?[ \t]Z(?:_ADJUST)?=?[ \t]*\{?[ \t]*[+-]?([0-9]*\.?[0-9]+))");
    for (std::sregex_iterator it(start_gcode.begin(), start_gcode.end(), command), end; it != end; ++it)
        if (string_to_double_decimal_point((*it)[1].str()) > tolerance)
            return true;
    return false;
}

// ---- plan ---------------------------------------------------------------------------------------------------------------

std::vector<double> first_layer_test_values(const FirstLayerTestRange &range)
{
    const long from = std::lround(range.from * 100.);
    const long to   = std::lround(range.to * 100.);
    const long step = std::lround(range.step * 100.);
    if (to < from || (to > from && step < 1))
        return {};
    std::vector<double> values;
    for (long v = from; v <= to; v += step) {
        if (int(values.size()) == first_layer_test_max_count)
            return {};
        values.push_back(double(v) / 100.);
        if (to == from)
            break;
    }
    return values;
}

FirstLayerTestRange first_layer_test_default_flows(const FirstLayerTestSetup &setup)
{
    const double center = hundredths(std::clamp(setup.flow, first_layer_test_min_flow, first_layer_test_max_flow));
    FirstLayerTestRange range { center, center, 0.05 };
    for (int i = 0; i < 2; ++i) {
        if (range.from - range.step >= first_layer_test_min_flow - tolerance)
            range.from = hundredths(range.from - range.step);
        if (range.to + range.step <= first_layer_test_max_flow + tolerance)
            range.to = hundredths(range.to + range.step);
    }
    return range;
}

FirstLayerTestRange first_layer_test_default_z_offsets(const FirstLayerTestSetup &setup, double flow_max)
{
    const FirstLayerTestLimits limits = first_layer_test_limits(setup.layer_height, setup.z_sum(), flow_max);
    const double               step   = 0.02;
    FirstLayerTestRange        range { std::max(-0.04, hundredths(step * std::ceil(limits.dz_min / step - tolerance))),
                                std::min(0.04, hundredths(step * std::floor(limits.dz_max / step + tolerance))), step };
    if (range.to < range.from)
        range.to = range.from;
    return range;
}

FirstLayerTest plan_first_layer_test(const FirstLayerTestSetup &setup, const FirstLayerTestRange &z_offsets,
                                     const FirstLayerTestRange &flows, InfillPattern pattern, int filament)
{
    FirstLayerTest test;
    test.nozzle_diameter = setup.nozzle_diameter;
    test.pattern         = pattern;
    test.filament        = std::max(1, filament);
    test.z_offsets       = first_layer_test_values(z_offsets);
    test.flows           = first_layer_test_values(flows);
    std::reverse(test.z_offsets.begin(), test.z_offsets.end());
    if (!(setup.layer_height > 0.) || test.z_offsets.empty() || test.flows.empty() ||
        test.flows.front() < first_layer_test_min_flow - tolerance || test.flows.back() > first_layer_test_max_flow + tolerance)
        return test;
    const FirstLayerTestLimits limits = first_layer_test_limits(setup.layer_height, setup.z_sum(), test.flows.back());
    if (limits.allows(test.z_offsets.front()) && limits.allows(test.z_offsets.back()))
        test.layer_height = setup.layer_height; // valid() from here on
    return test;
}

// ---- layout and meshes ----------------------------------------------------------------------------------------------------

namespace {

constexpr double strip_min_width   = 9.;
constexpr double strip_base_height = 0.4;
constexpr double label_height      = 0.6; // above the strip
constexpr double label_embed       = 0.2; // into the strip, so the two fuse

// 7-segment digits whose strokes are at least two lines of the nozzle wide.
struct Glyphs
{
    double stroke, width, height, gap;
    explicit Glyphs(double nozzle)
        : stroke(std::max(1., 2.2 * nozzle)), width(3. * stroke), height(5. * stroke), gap(std::max(0.4, nozzle))
    {}
    double text_width(const std::string &text) const { return text.empty() ? 0. : double(text.size()) * (width + gap) - gap; }
};

void merge_box(TriangleMesh &dst, double x, double y, double z, double sx, double sy, double sz)
{
    TriangleMesh box = make_cube(sx, sy, sz);
    box.translate(float(x), float(y), float(z));
    dst.merge(box);
}

// Every vertical stroke overlaps the horizontal ones it meets, so a digit slices as one shape.
void merge_glyph(TriangleMesh &dst, const Glyphs &g, char ch, double x, double y, double z, double t)
{
    // Bits: top, upper right, lower right, bottom, lower left, upper left, middle.
    static constexpr unsigned digits[10] = { 0b1111110, 0b0110000, 0b1101101, 0b1111001, 0b0110011,
                                             0b1011011, 0b1011111, 0b1110000, 0b1111111, 0b1111011 };
    const double s = g.stroke, w = g.width, h = g.height, bar = 0.5 * (h - s);
    if (ch == '-' || ch == '+') {
        merge_box(dst, x, y + bar, z, w, s, t);
        if (ch == '+')
            merge_box(dst, x + 0.5 * (w - s), y + 0.5 * (h - w), z, s, w, t);
        return;
    }
    if (ch < '0' || ch > '9')
        return;
    const unsigned bits = digits[ch - '0'];
    if (bits & 0b1000000) merge_box(dst, x, y + h - s, z, w, s, t);
    if (bits & 0b0100000) merge_box(dst, x + w - s, y + bar, z, s, h - bar, t);
    if (bits & 0b0010000) merge_box(dst, x + w - s, y, z, s, bar + s, t);
    if (bits & 0b0001000) merge_box(dst, x, y, z, w, s, t);
    if (bits & 0b0000100) merge_box(dst, x, y, z, s, bar + s, t);
    if (bits & 0b0000010) merge_box(dst, x, y + bar, z, s, h - bar, t);
    if (bits & 0b0000001) merge_box(dst, x, y + bar, z, w, s, t);
}

// The text centered on (cx, cy), raised from the strip.
void merge_label(TriangleMesh &dst, const Glyphs &g, const std::string &text, double cx, double cy)
{
    double x = cx - 0.5 * g.text_width(text);
    for (char ch : text) {
        merge_glyph(dst, g, ch, x, cy - 0.5 * g.height, strip_base_height - label_embed, label_height + label_embed);
        x += g.width + g.gap;
    }
}

TriangleMesh extrude_outline(const ExPolygon &outline, double height)
{
    indexed_triangle_set its;
    auto add = [&its](const Vec3d &a, const Vec3d &b, const Vec3d &c) {
        const int i = int(its.vertices.size());
        its.vertices.emplace_back(a.cast<float>());
        its.vertices.emplace_back(b.cast<float>());
        its.vertices.emplace_back(c.cast<float>());
        its.indices.emplace_back(i, i + 1, i + 2);
    };
    for (bool top : { false, true }) {
        const std::vector<Vec3d> triangles = triangulate_expolygon_3d(outline, top ? height : 0., !top);
        for (size_t i = 0; i + 2 < triangles.size(); i += 3)
            add(triangles[i], triangles[i + 1], triangles[i + 2]);
    }
    const Points &points = outline.contour.points; // counter-clockwise, no holes
    for (size_t i = 0; i < points.size(); ++i) {
        const Vec2d a = unscale(points[i]), b = unscale(points[(i + 1) % points.size()]);
        const Vec3d a0(a.x(), a.y(), 0.), b0(b.x(), b.y(), 0.), a1(a.x(), a.y(), height), b1(b.x(), b.y(), height);
        add(a0, b0, b1);
        add(a0, b1, a1);
    }
    its_merge_vertices(its);
    return TriangleMesh(std::move(its));
}

} // namespace

std::string first_layer_test_flow_label(double flow) { return std::to_string(std::lround(flow * 100.)); }

std::string first_layer_test_z_label(double dz)
{
    const long v = std::lround(dz * 100.);
    return (v > 0 ? "+" : "") + std::to_string(v);
}

Vec2d FirstLayerTestLayout::square_corner(int row, int column, int rows) const
{
    const double pitch = square + first_layer_test_gap;
    return origin + Vec2d(strip_x + first_layer_test_gap + column * pitch, (rows - 1 - row) * pitch);
}

FirstLayerTestLayout first_layer_test_layout(const FirstLayerTest &test, const Pointfs &printable)
{
    FirstLayerTestLayout layout;
    if (!test.valid() || printable.size() < 3)
        return layout;
    Polygon bed;
    for (const Vec2d &p : printable)
        bed.points.emplace_back(Point::new_scale(p.x(), p.y()));
    const Vec2d  center = unscale(bed.bounding_box().center());
    const Glyphs glyphs(test.nozzle_diameter);
    double       widest_z = 0., widest_flow = 0.;
    for (double dz : test.z_offsets)
        widest_z = std::max(widest_z, glyphs.text_width(first_layer_test_z_label(dz)));
    for (double flow : test.flows)
        widest_flow = std::max(widest_flow, glyphs.text_width(first_layer_test_flow_label(flow)));
    layout.strip_x = std::max(strip_min_width, widest_z + 2.);
    layout.strip_y = std::max(strip_min_width, glyphs.height + 4.);

    const double margin = 5.; // to the edge of the bed
    for (double square = std::max(18., 40. * test.nozzle_diameter); square >= std::max(first_layer_test_min_square, std::max(widest_flow, glyphs.height)) - tolerance; square -= 1.) {
        const double pitch = square + first_layer_test_gap;
        const Vec2d  size(layout.strip_x + test.columns() * pitch, layout.strip_y + test.rows() * pitch);
        const Vec2d  half = 0.5 * size + Vec2d(margin, margin);
        bool         inside = true;
        for (const Vec2d &corner : { Vec2d(-half.x(), -half.y()), Vec2d(half.x(), -half.y()), Vec2d(half.x(), half.y()), Vec2d(-half.x(), half.y()) })
            inside &= bed.contains(Point::new_scale(center.x() + corner.x(), center.y() + corner.y()));
        if (inside) {
            layout.square = square;
            layout.size   = size;
            layout.origin = center - 0.5 * size;
            break;
        }
    }
    return layout;
}

FirstLayerTestEstimate first_layer_test_estimate(const FirstLayerTest &test, const FirstLayerTestLayout &layout, double line_width,
                                                 double fill_speed, double acceleration, double density)
{
    FirstLayerTestEstimate out;
    if (!test.valid() || !layout.fits() || !(line_width > 0.) || !(fill_speed > 0.) || !(acceleration > 0.))
        return out;
    const double count   = double(test.rows()) * double(test.columns());
    const double area    = layout.square * layout.square;
    const double strips  = (layout.size.x() - layout.strip_x) * layout.strip_y + (layout.size.y() - layout.strip_y) * layout.strip_x;
    const double squares = count * area * test.layer_height;
    // The strips are solid to about their middle, and the numbers cover a fifth of them.
    const double volume  = squares + strips * (strip_base_height + 0.2 * label_height);
    out.grams            = volume * density / 1000.;
    // Every line starts and ends at rest. First layers accelerate slowly, so a short line never gets to its speed.
    const auto   line    = [fill_speed, acceleration](double length) {
        return length > fill_speed * fill_speed / acceleration ? length / fill_speed + fill_speed / acceleration : 2. * std::sqrt(length / acceleration);
    };
    const double strip_line = 1.4 * strip_min_width; // the fill runs at 45 degrees
    const double upper      = volume - squares - strips * test.layer_height;
    // Walls, lifts and the travel to the next square take about 9 s. Sliced for an X1C, H2C, A1 mini and U1 this is within a tenth.
    const double seconds = count * (layout.square / line_width * line(layout.square) + 9.) +
                           strips / line_width / strip_line * line(strip_line) +
                           std::max(0., upper) / (line_width * test.layer_height) / fill_speed;
    out.minutes          = seconds / 60.;
    return out;
}

std::string first_layer_test_square_name(int row, int column)
{
    char name[32];
    std::snprintf(name, sizeof(name), "FL_r%02d_c%02d", row, column);
    return name;
}

std::pair<int, int> first_layer_test_square_from_name(const std::string &name)
{
    int row = -1, column = -1, read = 0;
    if (std::sscanf(name.c_str(), "FL_r%2d_c%2d%n", &row, &column, &read) == 2 && read == int(name.size()) && row >= 0 && column >= 0)
        return { row, column };
    return { -1, -1 };
}

ExPolygon first_layer_test_square_outline(const FirstLayerTest &test, const FirstLayerTestLayout &layout, int row, int column)
{
    const double s = layout.square;
    // A notch, and the land between two of them, takes the two walls that go round it.
    const double pitch = std::min(2. * std::max(1., 2.5 * test.nozzle_diameter),
                                  (s - 1.) / double(std::max(test.rows(), test.columns()) + 1));
    const double start = pitch;
    const double notch = 0.5 * pitch;
    const double cut   = 3.;

    Pointfs outline { { 0., 0. } };
    for (int i = 0; i <= column; ++i) {
        const double x = start + i * pitch;
        outline.insert(outline.end(), { { x, 0. }, { x, notch }, { x + notch, notch }, { x + notch, 0. } });
    }
    outline.insert(outline.end(), { { s, 0. }, { s, s - cut }, { s - cut, s }, { 0., s } });
    for (int i = row; i >= 0; --i) {
        const double y = start + i * pitch;
        outline.insert(outline.end(), { { 0., y + notch }, { notch, y + notch }, { notch, y }, { 0., y } });
    }
    ExPolygon out;
    for (const Vec2d &p : outline)
        out.contour.points.emplace_back(Point::new_scale(p.x(), p.y()));
    return out;
}

TriangleMesh make_first_layer_test_square(const FirstLayerTest &test, const FirstLayerTestLayout &layout, int row, int column)
{
    return extrude_outline(first_layer_test_square_outline(test, layout, row, column), test.layer_height);
}

TriangleMesh make_first_layer_test_flow_strip(const FirstLayerTest &test, const FirstLayerTestLayout &layout)
{
    const double pitch = layout.square + first_layer_test_gap;
    const Glyphs glyphs(test.nozzle_diameter);
    TriangleMesh mesh;
    merge_box(mesh, 0., 0., 0., test.columns() * pitch - first_layer_test_gap, layout.strip_y, strip_base_height);
    for (int column = 0; column < test.columns(); ++column)
        merge_label(mesh, glyphs, first_layer_test_flow_label(test.flows[size_t(column)]), column * pitch + 0.5 * layout.square, 0.5 * layout.strip_y);
    return mesh;
}

TriangleMesh make_first_layer_test_z_strip(const FirstLayerTest &test, const FirstLayerTestLayout &layout)
{
    const double pitch = layout.square + first_layer_test_gap;
    const Glyphs glyphs(test.nozzle_diameter);
    TriangleMesh mesh;
    merge_box(mesh, 0., 0., 0., layout.strip_x, test.rows() * pitch - first_layer_test_gap, strip_base_height);
    for (int row = 0; row < test.rows(); ++row)
        merge_label(mesh, glyphs, first_layer_test_z_label(test.z_offsets[size_t(row)]), 0.5 * layout.strip_x,
                    (test.rows() - 1 - row) * pitch + 0.5 * layout.square);
    return mesh;
}

// ---- plate ----------------------------------------------------------------------------------------------------------------

void make_first_layer_test(Model &model, const FirstLayerTest &test, const FirstLayerTestLayout &layout)
{
    if (!test.valid() || !layout.fits())
        return;
    auto add = [&model, &test](const std::string &name, TriangleMesh mesh, const Vec2d &corner) -> ModelObject & {
        ModelObject *object = model.add_object();
        object->name        = name;
        object->add_volume(std::move(mesh), ModelVolumeType::MODEL_PART, false)->name = name;
        object->invalidate_bounding_box();
        object->add_instance()->set_offset(Vec3d(corner.x(), corner.y(), 0.));
        object->ensure_on_bed();
        // The whole test prints with one filament, whatever the process gives walls and infill.
        ModelConfigObject &config = object->config;
        config.set_key_value("extruder", new ConfigOptionInt(test.filament));
        for (const char *key : { "wall_filament", "sparse_infill_filament", "solid_infill_filament" })
            config.set_key_value(key, new ConfigOptionInt(test.filament));
        for (const char *key : { "outer_wall_filament", "top_surface_filament", "bottom_surface_filament" })
            config.set_key_value(key, new ConfigOptionInt(0));
        // Nothing around or under it, and nothing that changes the height inside a layer.
        config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btNoBrim));
        config.set_key_value("enable_support", new ConfigOptionBool(false));
        config.set_key_value("raft_layers", new ConfigOptionInt(0));
        config.set_key_value("ironing_type", new ConfigOptionEnum<IroningType>(IroningType::NoIroning));
        config.set_key_value("fuzzy_skin", new ConfigOptionEnum<FuzzySkinType>(FuzzySkinType::Disabled_fuzzy));
        config.set_key_value("zaa_enabled", new ConfigOptionBool(false));
        config.set_key_value("curved_tops_enabled", new ConfigOptionBool(false));
        return *object;
    };

    const double pitch = layout.square + first_layer_test_gap;
    add(first_layer_test_flow_strip_name, make_first_layer_test_flow_strip(test, layout),
        layout.origin + Vec2d(layout.strip_x + first_layer_test_gap, test.rows() * pitch));
    add(first_layer_test_z_strip_name, make_first_layer_test_z_strip(test, layout), layout.origin);
    for (int row = 0; row < test.rows(); ++row)
        for (int column = 0; column < test.columns(); ++column) {
            ModelConfigObject &config = add(first_layer_test_square_name(row, column), make_first_layer_test_square(test, layout, row, column),
                                            layout.square_corner(row, column, test.rows())).config;
            config.set_key_value("wall_loops", new ConfigOptionInt(1));
            config.set_key_value("bottom_shell_layers", new ConfigOptionInt(1));
            config.set_key_value("elefant_foot_compensation", new ConfigOptionFloat(0.));
            config.set_key_value("bottom_surface_pattern", new ConfigOptionEnum<InfillPattern>(test.pattern));
            config.set_key_value("bottom_solid_infill_flow_ratio", new ConfigOptionFloat(test.flows[size_t(column)]));
        }
}

void apply_first_layer_test_process(DynamicPrintConfig &process)
{
    process.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
    process.set_key_value("print_order", new ConfigOptionEnum<PrintOrder>(PrintOrder::AsObjectList));
    process.set_key_value("skirt_loops", new ConfigOptionInt(0));
    process.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
    process.set_key_value("raft_layers", new ConfigOptionInt(0));
    process.set_key_value("spiral_mode", new ConfigOptionBool(false));
}

Calib_Params first_layer_test_calib_params(const FirstLayerTest &test)
{
    Calib_Params params;
    params.mode                          = CalibMode::Calib_First_Layer;
    params.first_layer_test_height       = test.layer_height;
    params.first_layer_test_z_offsets    = test.z_offsets;
    return params;
}

// ---- records ------------------------------------------------------------------------------------------------------------

double first_layer_test_saved_z(double base, double dz)
{
    const double v = std::round((base + dz) * 10000.) / 10000.;
    return v == 0. ? 0. : v;
}

std::string first_layer_test_records_file() { return (boost::filesystem::path(data_dir()) / "first_layer_tests.json").string(); }

std::vector<FirstLayerTestRecord> parse_first_layer_test_records(const std::string &text)
{
    std::vector<FirstLayerTestRecord> records;
    const nlohmann::json              root = nlohmann::json::parse(text, nullptr, false);
    if (!root.is_object() || !root.contains("tests") || !root["tests"].is_array())
        return records;
    for (const nlohmann::json &j : root["tests"]) {
        FirstLayerTestRecord r;
        try {
            r.time                    = j.at("time").get<std::int64_t>();
            r.printer_preset          = j.at("printer").get<std::string>();
            r.process_preset          = j.at("process").get<std::string>();
            r.filament_preset         = j.at("filament").get<std::string>();
            r.setup.layer_height      = j.at("layer_height").get<double>();
            r.setup.nozzle_diameter   = j.at("nozzle").get<double>();
            r.setup.z_offset          = j.at("printer_z_offset").get<double>();
            r.setup.filament_z_offset = j.at("filament_z_offset").get<double>();
            r.setup.flow              = j.at("bottom_flow").get<double>();
            r.z_offsets               = j.at("z_offsets").get<std::vector<double>>();
            r.flows                   = j.at("flows").get<std::vector<double>>();
            r.pattern                 = j.value("pattern", std::string());
            r.plate                   = j.value("plate", std::string());
        } catch (const std::exception &) {
            continue;
        }
        if (!r.z_offsets.empty() && !r.flows.empty() && !r.filament_preset.empty())
            records.push_back(std::move(r));
    }
    return records;
}

std::string serialize_first_layer_test_records(const std::vector<FirstLayerTestRecord> &records)
{
    nlohmann::json tests = nlohmann::json::array();
    for (const FirstLayerTestRecord &r : records)
        tests.push_back({ { "time", r.time }, { "printer", r.printer_preset }, { "process", r.process_preset },
                          { "filament", r.filament_preset }, { "layer_height", r.setup.layer_height },
                          { "nozzle", r.setup.nozzle_diameter }, { "printer_z_offset", r.setup.z_offset },
                          { "filament_z_offset", r.setup.filament_z_offset }, { "bottom_flow", r.setup.flow },
                          { "z_offsets", r.z_offsets }, { "flows", r.flows }, { "pattern", r.pattern }, { "plate", r.plate } });
    return nlohmann::json({ { "version", 1 }, { "tests", tests } }).dump(1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::vector<FirstLayerTestRecord> load_first_layer_test_records(const std::string &file)
{
    boost::nowide::ifstream in(file);
    std::stringstream       text;
    if (!in)
        return {};
    text << in.rdbuf();
    return parse_first_layer_test_records(text.str());
}

bool add_first_layer_test_record(const std::string &file, const FirstLayerTestRecord &record)
{
    std::vector<FirstLayerTestRecord> records = load_first_layer_test_records(file);
    records.insert(records.begin(), record);
    if (records.size() > FIRST_LAYER_TEST_RECORDS)
        records.resize(FIRST_LAYER_TEST_RECORDS);
    const std::string temp = file + ".tmp";
    {
        boost::nowide::ofstream out(temp, std::ios::trunc);
        out << serialize_first_layer_test_records(records);
        out.close();
        if (!out) {
            BOOST_LOG_TRIVIAL(error) << "First layer test: the list of tests could not be written";
            return false;
        }
    }
    return !rename_file(temp, file);
}

} // namespace Slic3r
