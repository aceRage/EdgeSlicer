#include <catch2/catch.hpp>

#include "libslic3r/FilamentGroup.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/MixedFilamentCliGates.hpp"
#include "libslic3r/MultiNozzleUtils.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/ToolOrderUtils.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <vector>

using namespace Slic3r;

// flush_volumes_matrix holds, for N filaments, either ONE N x N matrix that every nozzle uses (as this fork's GUI
// and command line write two-extruder H2D / H2C projects) or one N x N matrix PER NOZZLE, nozzle after nozzle
// (2 x N x N, as Bambu Studio writes them). These cases pin how each reader takes both shapes.

namespace {

// matrix[block][from][to] = 1000 * (block + 1) + 10 * from + to + 1, so every entry is distinct and nonzero.
std::vector<double> numbered_blocks(size_t filaments, size_t blocks)
{
    std::vector<double> values;
    for (size_t b = 0; b < blocks; ++b)
        for (size_t from = 0; from < filaments; ++from)
            for (size_t to = 0; to < filaments; ++to)
                values.push_back(double(1000 * (b + 1) + 10 * from + to + 1));
    return values;
}

// The H2D shape: one nozzle per extruder.
std::vector<MultiNozzleUtils::NozzleInfo> two_nozzles()
{
    std::vector<MultiNozzleUtils::NozzleInfo> list;
    for (int nozzle = 0; nozzle < 2; ++nozzle) {
        MultiNozzleUtils::NozzleInfo info;
        info.diameter    = "0.4";
        info.volume_type = NozzleVolumeType::nvtStandard;
        info.extruder_id = nozzle;
        info.group_id    = nozzle;
        list.emplace_back(info);
    }
    return list;
}

std::vector<double> block_of(const std::vector<double> &values, size_t filaments, size_t block)
{
    return std::vector<double>(values.begin() + block * filaments * filaments, values.begin() + (block + 1) * filaments * filaments);
}

} // namespace

TEST_CASE("flush_matrix_layout tells one shared matrix from one matrix per nozzle", "[FlushMatrix]")
{
    SECTION("one N x N matrix on two nozzles is one block")
    {
        const FlushMatrixLayout layout = flush_matrix_layout(16, 2, 4);
        CHECK(layout.filaments == 4);
        CHECK(layout.blocks == 1);
        const FlushMatrixLayout by_size = flush_matrix_layout(16, 2);
        CHECK(by_size.filaments == 4);
        CHECK(by_size.blocks == 1);
    }
    SECTION("2 x N x N on two nozzles is one block per nozzle")
    {
        for (size_t n = 1; n <= 8; ++n) {
            INFO("filaments " << n);
            const FlushMatrixLayout layout = flush_matrix_layout(2 * n * n, 2, n);
            CHECK(layout.filaments == n);
            CHECK(layout.blocks == 2);
            const FlushMatrixLayout by_size = flush_matrix_layout(2 * n * n, 2);
            CHECK(by_size.filaments == n);
            CHECK(by_size.blocks == 2);
        }
    }
    SECTION("one nozzle, or a length that is neither, is the old floor(sqrt) square")
    {
        CHECK(flush_matrix_layout(32, 1).filaments == 5);
        CHECK(flush_matrix_layout(32, 1).blocks == 1);
        CHECK(flush_matrix_layout(10, 2, 3).filaments == 3);
        CHECK(flush_matrix_layout(10, 2, 3).blocks == 1);
        CHECK(flush_matrix_layout(0, 2).filaments == 0);
    }
    SECTION("four equal blocks on a four-tool printer stay one square without a filament count")
    {
        // 4 x 2 x 2 = 16 is a 4 x 4 square; a toolchanger's list is read as it always was.
        CHECK(flush_matrix_layout(16, 4).filaments == 4);
        CHECK(flush_matrix_layout(16, 4).blocks == 1);
    }
}

TEST_CASE("get_flush_volumes_matrix gives every nozzle the whole of a single matrix", "[FlushMatrix]")
{
    SECTION("N x N on two nozzles: the whole matrix for each")
    {
        const std::vector<double> single = numbered_blocks(3, 1);
        CHECK(get_flush_volumes_matrix(single, 0, 2, 3) == single);
        CHECK(get_flush_volumes_matrix(single, 1, 2, 3) == single);
    }
    SECTION("2 x N x N: each nozzle its own block")
    {
        const std::vector<double> per_nozzle = numbered_blocks(3, 2);
        CHECK(get_flush_volumes_matrix(per_nozzle, 0, 2, 3) == block_of(per_nozzle, 3, 0));
        CHECK(get_flush_volumes_matrix(per_nozzle, 1, 2, 3) == block_of(per_nozzle, 3, 1));
    }
    SECTION("one nozzle: unchanged")
    {
        const std::vector<double> single = numbered_blocks(3, 1);
        CHECK(get_flush_volumes_matrix(single, 0, 1, 3) == single);
        CHECK(get_flush_volumes_matrix(single, size_t(-1), 2, 3) == single);
        CHECK(get_flush_volumes_matrix(single) == single);
    }
    SECTION("the helper still cuts a too-short list in equal parts (the grouping no longer uses that cut, below)")
    {
        const std::vector<double> short_list = {1., 2., 3., 4., 5., 6.};
        CHECK(get_flush_volumes_matrix(short_list, 0, 2, 3) == std::vector<double>{1., 2., 3.});
        CHECK(get_flush_volumes_matrix(short_list, 1, 2, 3) == std::vector<double>{4., 5., 6.});
    }
}

TEST_CASE("The grouping reads a list of another length as the G-code writer does", "[FlushMatrix][FilamentGroup]")
{
    // The command line's 4 x 4 default with three filaments on two extruders: 16 values, neither 3 x 3 nor 2 x 3 x 3.
    // Both extruders read the top-left 3 x 3 of the 4 x 4 square, as the G-code writer's floor(sqrt) reading does;
    // cutting the 16 values in halves gave the second extruder rows out of place.
    const std::vector<double> four_by_four = numbered_blocks(4, 1);
    PrintConfig config;
    config.nozzle_diameter.values      = {0.4, 0.4};
    config.filament_colour.values      = {"#FFFFFF", "#000000", "#FF0000"};
    config.flush_volumes_matrix.values = four_by_four;
    config.flush_multiplier.value      = 1.;
    const std::vector<FlushMatrix> matrices = GroupReorder::prepare_flush_matrices(config);
    REQUIRE(matrices.size() == 2);
    for (size_t nozzle = 0; nozzle < 2; ++nozzle) {
        REQUIRE(matrices[nozzle].size() == 3);
        for (size_t from = 0; from < 3; ++from)
            for (size_t to = 0; to < 3; ++to) {
                INFO("nozzle " << nozzle << " from " << from << " to " << to);
                if (from == to) {
                    // A filament never flushes into itself: the grouping reads the diagonal as 0 (see below).
                    CHECK(matrices[nozzle][from][to] == 0.f);
                    continue;
                }
                CHECK(matrices[nozzle][from][to] == float(four_by_four[from * 4 + to]));
                CHECK(double(matrices[nozzle][from][to]) == flush_volume_for_change(four_by_four, 2, {1, 2, 1}, from, to));
            }
    }
}

TEST_CASE("The grouping reads every nozzle's flush matrix diagonal as 0", "[FlushMatrix][FilamentGroup]")
{
    // A project whose per-nozzle list was read as one square (design_h2c_rack_nozzle_grouping.md) carries a non-zero
    // diagonal. The grouping charged matrix[f][f] on every layer a filament had a nozzle to itself, so filaments shared
    // a rack nozzle. Off-diagonal values are kept as they are, times the flush multiplier.
    PrintConfig config;
    config.nozzle_diameter.values = {0.4, 0.4};
    config.filament_colour.values = {"#FFFFFF", "#000000", "#FF0000"};
    config.flush_multiplier.value = 1.5;
    SECTION("one N x N matrix on both nozzles")
    {
        const std::vector<double> single = numbered_blocks(3, 1);
        config.flush_volumes_matrix.values = single;
        const std::vector<FlushMatrix> matrices = GroupReorder::prepare_flush_matrices(config);
        REQUIRE(matrices.size() == 2);
        for (size_t nozzle = 0; nozzle < 2; ++nozzle)
            for (size_t from = 0; from < 3; ++from)
                for (size_t to = 0; to < 3; ++to) {
                    INFO("nozzle " << nozzle << " from " << from << " to " << to);
                    CHECK(matrices[nozzle][from][to] == (from == to ? 0.f : float(single[from * 3 + to] * 1.5)));
                }
    }
    SECTION("2 x N x N, one block per nozzle")
    {
        const std::vector<double> per_nozzle = numbered_blocks(3, 2);
        config.flush_volumes_matrix.values = per_nozzle;
        const std::vector<FlushMatrix> matrices = GroupReorder::prepare_flush_matrices(config);
        REQUIRE(matrices.size() == 2);
        for (size_t nozzle = 0; nozzle < 2; ++nozzle)
            for (size_t from = 0; from < 3; ++from)
                for (size_t to = 0; to < 3; ++to) {
                    INFO("nozzle " << nozzle << " from " << from << " to " << to);
                    CHECK(matrices[nozzle][from][to] == (from == to ? 0.f : float(per_nozzle[nozzle * 9 + from * 3 + to] * 1.5)));
                }
    }
}

TEST_CASE("A non-zero flush diagonal made rack filaments share a nozzle; the prepared matrices spread them", "[FlushMatrix][FilamentGroup][FlushDiagonal]")
{
    // The H2C shape: one left nozzle (extruder 0) and a rack of six on the right (extruder 1). Filaments 0-2 are set to
    // the right extruder by hand, filament 3 to the left one; every layer prints all four.
    // Diagonal 900, off-diagonal 100-133 mm3: read raw, a filament alone in its nozzle costs 900 per layer, so sharing
    // one nozzle is cheaper (the bug, still shown by the engine fed the raw matrix). prepare_flush_matrices reads the
    // diagonal as 0, and then one nozzle each costs nothing.
    std::vector<double> scrambled;
    for (size_t from = 0; from < 4; ++from)
        for (size_t to = 0; to < 4; ++to)
            scrambled.push_back(from == to ? 900. : 100. + 10. * double(from) + double(to));
    PrintConfig config;
    config.nozzle_diameter.values      = {0.4, 0.4};
    config.filament_colour.values      = {"#E01919", "#1943E0", "#19E043", "#E0D019"};
    config.flush_volumes_matrix.values = scrambled;
    config.flush_multiplier.value      = 1.;

    auto group = [](const std::vector<FlushMatrix> &flush) {
        FilamentGroupContext ctx{};
        ctx.model_info.flush_matrix = flush;
        ctx.model_info.layer_filaments.assign(10, std::vector<unsigned int>{0, 1, 2, 3});
        for (const char *colour : {"#E01919", "#1943E0", "#19E043", "#E0D019"}) {
            FilamentGroupUtils::FilamentInfo info;
            info.color      = FilamentGroupUtils::Color(std::string(colour));
            info.type       = "PLA";
            info.usage_type = FilamentUsageType::ModelOnly;
            ctx.model_info.filament_info.emplace_back(info);
        }
        ctx.model_info.filament_ids.resize(4);
        ctx.model_info.unprintable_filaments.assign(2, std::set<int>());
        ctx.group_info.total_filament_num  = 4;
        ctx.group_info.max_gap_threshold   = 0.01;
        ctx.group_info.mode                = FGMode::FlushMode;
        ctx.group_info.strategy            = FGStrategy::BestCost;
        ctx.group_info.filament_volume_map.assign(4, int(NozzleVolumeType::nvtHybrid));
        ctx.machine_info.max_group_size.assign(2, 4);
        ctx.machine_info.prefer_non_model_filament.assign(2, false);
        ctx.machine_info.master_extruder_id = 1;
        for (int nozzle = 0; nozzle < 7; ++nozzle) {
            MultiNozzleUtils::NozzleInfo info;
            info.diameter    = "0.4";
            info.volume_type = NozzleVolumeType::nvtStandard;
            info.extruder_id = nozzle == 0 ? 0 : 1;
            info.group_id    = nozzle;
            ctx.nozzle_info.nozzle_list.emplace_back(info);
            ctx.nozzle_info.extruder_nozzle_list[info.extruder_id].push_back(nozzle);
        }
        return calc_filament_group_for_manual_multi_nozzle({1, 1, 1, 0}, ctx);
    };
    auto spread = [](const std::vector<int> &nozzle) {
        return nozzle[0] != nozzle[1] && nozzle[0] != nozzle[2] && nozzle[1] != nozzle[2];
    };

    // The raw matrix, as prepare_flush_matrices returned it before: the right filaments share a rack nozzle.
    std::vector<FlushMatrix> raw;
    for (size_t nozzle = 0; nozzle < 2; ++nozzle) {
        FlushMatrix m(4, std::vector<float>(4));
        for (size_t i = 0; i < 16; ++i)
            m[i / 4][i % 4] = float(scrambled[i]);
        raw.emplace_back(m);
    }
    const std::vector<int> collapsed = group(raw);
    REQUIRE(collapsed.size() == 4);
    CHECK_FALSE(spread(collapsed));

    const std::vector<int> fixed = group(GroupReorder::prepare_flush_matrices(config));
    REQUIRE(fixed.size() == 4);
    INFO("nozzles " << fixed[0] << "," << fixed[1] << "," << fixed[2] << "," << fixed[3]);
    CHECK(spread(fixed));
    for (size_t f = 0; f < 3; ++f) {
        CHECK(fixed[f] >= 1);
        CHECK(fixed[f] <= 6);
    }
    CHECK(fixed[3] == 0);
}

TEST_CASE("The filament grouping reads a single matrix whole on both nozzles", "[FlushMatrix][FilamentGroup]")
{
    // Three filaments; 0 <-> 1 flushes 600 mm3 both ways, every pair with 2 only 50.
    const std::vector<double> single = {  0., 600., 50.,
                                        600.,   0., 50.,
                                         50.,  50.,  0. };
    PrintConfig config;
    config.nozzle_diameter.values      = {0.4, 0.4};
    config.filament_colour.values      = {"#FFFFFF", "#000000", "#FF0000"};
    config.flush_volumes_matrix.values = single;
    config.flush_multiplier.value      = 1.;

    const std::vector<FlushMatrix> matrices = GroupReorder::prepare_flush_matrices(config);
    REQUIRE(matrices.size() == 2);
    for (size_t nozzle = 0; nozzle < 2; ++nozzle) {
        INFO("nozzle " << nozzle);
        REQUIRE(matrices[nozzle].size() == 3);
        for (size_t from = 0; from < 3; ++from)
            for (size_t to = 0; to < 3; ++to)
                CHECK(matrices[nozzle][from][to] == float(single[from * 3 + to]));
    }

    // The grouping run on those matrices: four layers that each print all three filaments.
    auto group = [](const std::vector<FlushMatrix> &flush) {
        FilamentGroupContext ctx;
        ctx.model_info.flush_matrix = flush;
        ctx.model_info.layer_filaments.assign(4, std::vector<unsigned int>{0, 1, 2});
        for (const char *colour : {"#FFFFFF", "#000000", "#FF0000"}) {
            FilamentGroupUtils::FilamentInfo info;
            info.color      = FilamentGroupUtils::Color(std::string(colour));
            info.type       = "PLA";
            info.usage_type = FilamentUsageType::ModelOnly;
            ctx.model_info.filament_info.emplace_back(info);
        }
        ctx.model_info.filament_ids.resize(3);
        ctx.model_info.unprintable_filaments.assign(2, std::set<int>());
        ctx.group_info.total_filament_num  = 3;
        ctx.group_info.max_gap_threshold   = 0.01;
        ctx.group_info.mode                = FGMode::FlushMode;
        ctx.group_info.strategy            = FGStrategy::BestCost;
        ctx.group_info.filament_volume_map.assign(3, int(NozzleVolumeType::nvtHybrid));
        ctx.machine_info.max_group_size.assign(2, 3);
        ctx.machine_info.prefer_non_model_filament.assign(2, false);
        ctx.machine_info.master_extruder_id = 1;
        for (int nozzle = 0; nozzle < 2; ++nozzle) {
            MultiNozzleUtils::NozzleInfo info;
            info.diameter    = "0.4";
            info.volume_type = NozzleVolumeType::nvtStandard;
            info.extruder_id = nozzle;
            info.group_id    = nozzle;
            ctx.nozzle_info.nozzle_list.emplace_back(info);
            ctx.nozzle_info.extruder_nozzle_list[nozzle] = {nozzle};
        }
        return FilamentGroup(ctx).calc_filament_group();
    };

    const std::vector<int> map = group(matrices);
    REQUIRE(map.size() == 3);
    // Read whole, the 600 mm3 pair goes to different nozzles.
    CHECK(map[0] != map[1]);

    // The old reading cut the nine values in halves, one per nozzle, padded with zeros: it groups otherwise.
    std::vector<FlushMatrix> halved;
    for (size_t nozzle = 0; nozzle < 2; ++nozzle) {
        std::vector<double> part = get_flush_volumes_matrix(single, nozzle, 2);
        part.resize(9, 0.);
        FlushMatrix m(3, std::vector<float>(3));
        for (size_t i = 0; i < 9; ++i)
            m[i / 3][i % 3] = float(part[i]);
        halved.emplace_back(m);
    }
    CHECK(group(halved) != map);
}

TEST_CASE("The command line zeroes each nozzle's diagonal and mixed rows only", "[FlushMatrix][MixedFilamentCli]")
{
    const std::vector<std::string> colours = {"#FFFFFF", "#000000", "#FF0000", "#0000FF"};
    MixedFilamentManager           no_mixed;

    SECTION("2 x N x N, no mixed filament: only the true diagonals")
    {
        std::vector<double> values = numbered_blocks(4, 2);
        const std::vector<double> before = values;
        zero_mixed_flush_rows_and_cols_for_nozzles(values, 2, no_mixed, 4);
        for (size_t b = 0; b < 2; ++b)
            for (size_t from = 0; from < 4; ++from)
                for (size_t to = 0; to < 4; ++to) {
                    const size_t idx = b * 16 + from * 4 + to;
                    INFO("block " << b << " from " << from << " to " << to);
                    CHECK(values[idx] == (from == to ? 0. : before[idx]));
                }
    }
    SECTION("2 x N x N with a mixed slot: its row and column in both blocks")
    {
        MixedFilamentManager mgr;
        mgr.add_custom_filament(1, 2, 50, colours);
        REQUIRE(mgr.filament_id_from_mixed_index(0, 4) == 5);
        std::vector<double> values = numbered_blocks(5, 2);
        const std::vector<double> before = values;
        zero_mixed_flush_rows_and_cols_for_nozzles(values, 2, mgr, 4);
        for (size_t b = 0; b < 2; ++b)
            for (size_t from = 0; from < 5; ++from)
                for (size_t to = 0; to < 5; ++to) {
                    const size_t idx = b * 25 + from * 5 + to;
                    INFO("block " << b << " from " << from << " to " << to);
                    CHECK(values[idx] == ((from == to || from == 4 || to == 4) ? 0. : before[idx]));
                }
    }
    SECTION("one N x N matrix on two nozzles: as before")
    {
        std::vector<double> values = numbered_blocks(4, 1);
        std::vector<double> expected = values;
        zero_mixed_flush_rows_and_cols(expected, 4, no_mixed, 4);
        zero_mixed_flush_rows_and_cols_for_nozzles(values, 2, no_mixed, 4);
        CHECK(values == expected);
    }
    SECTION("one nozzle: as before")
    {
        std::vector<double> values = numbered_blocks(4, 2); // 32 values read as a 5 x 5 square, as always
        std::vector<double> expected = values;
        zero_mixed_flush_rows_and_cols(expected, 5, no_mixed, 4);
        zero_mixed_flush_rows_and_cols_for_nozzles(values, 1, no_mixed, 4);
        CHECK(values == expected);
    }
}

TEST_CASE("The layer order reads the matrix of the nozzle each change happens on", "[FlushMatrix][ToolOrdering]")
{
    // Filaments 0 and 1 on the left nozzle, 2 on the right; one 3 x 3 block per nozzle.
    const std::vector<double> per_nozzle = {  0., 290., 650.,
                                            740.,   0., 750.,
                                            650., 550.,   0.,
                                       /* right */
                                              0., 240., 340.,
                                            240.,   0., 710.,
                                            540.,  60.,   0. };
    const std::vector<int> filament_map = {1, 1, 2};

    const std::vector<std::vector<float>> table = flush_matrix_for_changes(per_nozzle, 2, filament_map);
    REQUIRE(table.size() == 3);
    for (size_t from = 0; from < 3; ++from)
        for (size_t to = 0; to < 3; ++to) {
            INFO("from " << from << " to " << to);
            const size_t block = size_t(filament_map[to] - 1);
            CHECK(table[from][to] == float(per_nozzle[block * 9 + from * 3 + to]));
            CHECK(flush_volume_for_change(per_nozzle, 2, filament_map, from, to) == table[from][to]);
        }

    // The flush the printer does for a layer printed in `order` after filament 2: each nozzle flushes from what
    // it last held, by its own matrix.
    auto true_flush = [&](const std::vector<unsigned int> &order) {
        int   held[2] = {-1, 2};
        float total   = 0.f;
        for (unsigned int b : order) {
            const int e = filament_map[b] - 1;
            if (held[e] >= 0 && held[e] != int(b))
                total += float(per_nozzle[size_t(e) * 9 + size_t(held[e]) * 3 + b]);
            held[e] = int(b);
        }
        return total;
    };

    // The layer order runs Bambu Studio's per-nozzle routine (reorder_filaments_for_multi_nozzle_extruder, what the
    // grouping scores maps with): layer 0 fixed at filament 2, then a layer of all three.
    std::vector<FlushMatrix> nozzle_flush(2, FlushMatrix(3, std::vector<float>(3)));
    for (size_t block = 0; block < 2; ++block)
        for (size_t i = 0; i < 9; ++i)
            nozzle_flush[block][i / 3][i % 3] = float(per_nozzle[block * 9 + i]);
    const std::optional<MultiNozzleUtils::LayeredNozzleGroupResult> grouping =
        MultiNozzleUtils::LayeredNozzleGroupResult::create({0, 0, 1}, two_nozzles(), {0, 1, 2});
    REQUIRE(grouping.has_value());
    const std::vector<std::vector<unsigned int>> layers = {{2}, {0, 1, 2}};
    auto first_layer_fixed = [](int layer, std::vector<int> &seq) {
        if (layer != 0)
            return false;
        seq = {3};
        return true;
    };
    std::vector<std::vector<unsigned int>> sequences;
    reorder_filaments_for_multi_nozzle_extruder({0, 1, 2}, *grouping, layers, nozzle_flush, first_layer_fixed, &sequences);
    REQUIRE(sequences.size() == 2);
    CHECK(sequences[0] == std::vector<unsigned int>{2});
    const std::vector<unsigned int> &order = sequences[1];
    CHECK(order == std::vector<unsigned int>{2, 0, 1});
    CHECK(true_flush(order) == 290.f);
    // No order of the layer flushes less.
    std::vector<unsigned int> permutation = {0, 1, 2};
    do {
        INFO(permutation[0] << permutation[1] << permutation[2]);
        CHECK(true_flush(order) <= true_flush(permutation));
    } while (std::next_permutation(permutation.begin(), permutation.end()));

    // The 18 values read as one 4 x 4 square, as before, order the layer 2, 1, 0: 740 mm3.
    std::vector<std::vector<float>> square(4, std::vector<float>(4));
    for (size_t i = 0; i < 16; ++i)
        square[i / 4][i % 4] = float(per_nozzle[i]);
    const std::vector<unsigned int> old_order = get_extruders_order(square, {0, 1, 2}, 2u);
    CHECK(old_order == std::vector<unsigned int>{2, 1, 0});
    CHECK(true_flush(old_order) == 740.f);
}

TEST_CASE("A single matrix reads the same in every per-change reader", "[FlushMatrix]")
{
    // One N x N block (the fork's own shape) and a too-short list keep exactly the floor(sqrt) square they had.
    for (const std::vector<double> &values : {numbered_blocks(3, 1), std::vector<double>{1., 2., 3., 4., 5., 6., 7.}}) {
        const size_t n = size_t(std::sqrt(double(values.size())));
        const std::vector<std::vector<float>> table = flush_matrix_for_changes(values, 2, {2, 1, 2});
        REQUIRE(table.size() == n);
        for (size_t from = 0; from < n; ++from)
            for (size_t to = 0; to < n; ++to)
                CHECK(table[from][to] == float(values[from * n + to]));
    }
}

TEST_CASE("The per-nozzle layer order stays fast with sixteen filaments on one nozzle", "[FlushMatrix][ToolOrdering]")
{
    // Sixteen filaments on the left nozzle, one on the right, 200 layers that each print all of them: the routine's
    // own cache answers a layer met again, so the plate takes about one solve per distinct layer.
    const size_t n = 17;
    std::vector<FlushMatrix> flush(2, FlushMatrix(n, std::vector<float>(n)));
    for (size_t e = 0; e < 2; ++e)
        for (size_t from = 0; from < n; ++from)
            for (size_t to = 0; to < n; ++to)
                flush[e][from][to] = from == to ? 0.f : float(50 + (from * 37 + to * 11 + e * 5) % 500);
    std::vector<int>          map(n, 0);
    std::vector<unsigned int> used(n);
    map[n - 1] = 1;
    for (size_t f = 0; f < n; ++f)
        used[f] = unsigned(f);
    const std::optional<MultiNozzleUtils::LayeredNozzleGroupResult> grouping = MultiNozzleUtils::LayeredNozzleGroupResult::create(map, two_nozzles(), used);
    REQUIRE(grouping.has_value());
    std::vector<std::vector<unsigned int>> layers(200, used);
    // Every fourth layer leaves one filament out, so the plate has distinct layers too.
    for (size_t layer = 0; layer < layers.size(); layer += 4)
        layers[layer].erase(layers[layer].begin() + long(layer / 4 % n));
    std::vector<std::vector<unsigned int>> sequences;
    const auto start = std::chrono::steady_clock::now();
    reorder_filaments_for_multi_nozzle_extruder(used, *grouping, layers, flush, {}, &sequences);
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    // About 0.2 s here and 0.5 s on a loaded VM; the solver without its cache took minutes. The margin is wide so a
    // slow or busy machine does not fail it, and still catches the exponential case.
    INFO("seconds " << seconds);
    CHECK(seconds < 60.);
    REQUIRE(sequences.size() == layers.size());
    for (size_t layer = 0; layer < layers.size(); ++layer)
        CHECK(sequences[layer].size() == layers[layer].size());

    // The same plate by the H2D's routine (extruder by extruder, with the look-ahead for five filaments or fewer).
    std::vector<std::vector<unsigned int>> by_extruder;
    const auto start_h2d = std::chrono::steady_clock::now();
    reorder_filaments_for_minimum_flush_volume(used, map, layers, flush, std::nullopt, &by_extruder);
    const auto seconds_h2d = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_h2d).count();
    INFO("seconds (H2D routine) " << seconds_h2d);
    CHECK(seconds_h2d < 60.);
    REQUIRE(by_extruder.size() == layers.size());
    for (size_t layer = 0; layer < layers.size(); ++layer)
        CHECK(by_extruder[layer].size() == layers[layer].size());
}

// H2C flush fix PR 2: what the GUI makes of a flush_volumes_matrix it loads (normalize_loaded_flush_matrix).
namespace {

// A clean Bambu per-nozzle list: zero diagonals, block 0 larger above the diagonal, block 1 larger below it.
std::vector<double> clean_bambu_list(size_t n, size_t blocks = 2)
{
    std::vector<double> values(blocks * n * n, 0.);
    for (size_t b = 0; b < blocks; ++b)
        for (size_t i = 0; i < n; ++i)
            for (size_t j = 0; j < n; ++j)
                if (i != j)
                    values[b * n * n + i * n + j] = 100. + 10. * double(i) + double(j) + ((i < j) == (b == 0) ? 300. : 0.);
    return values;
}

// What the readers before the fix made of a list: one floor(sqrt(size)) square, cut (or padded) to n x n.
std::vector<double> scrambled_by_old_reader(const std::vector<double> &list, size_t n)
{
    const size_t        old_n = size_t(std::sqrt(double(list.size())) + 1e-9);
    std::vector<double> out;
    for (size_t i = 0; i < n; ++i)
        for (size_t j = 0; j < n; ++j)
            out.push_back(i < old_n && j < old_n ? list[i * old_n + j] : (i == j ? 0. : 280.));
    return out;
}

} // namespace

TEST_CASE("A Bambu per-nozzle flush list loads as one matrix of the larger value per pair", "[FlushMatrix][FlushMatrixLoad]")
{
    for (size_t n : { 2, 3, 4, 10 }) {
        INFO("filaments " << n);
        const std::vector<double> list   = clean_bambu_list(n);
        std::vector<double>       values = list;
        CHECK(normalize_loaded_flush_matrix(values, 2, n) == FlushMatrixLoad::Collapsed);
        REQUIRE(values.size() == n * n);
        for (size_t i = 0; i < n; ++i)
            for (size_t j = 0; j < n; ++j) {
                const double expected = i == j ? 0. : std::max(list[i * n + j], list[n * n + i * n + j]);
                CHECK(values[i * n + j] == expected);
            }
    }
    SECTION("a list of another filament count is made one matrix of its own size, for the resize after it")
    {
        std::vector<double> values = clean_bambu_list(3);
        CHECK(normalize_loaded_flush_matrix(values, 2, 4) == FlushMatrixLoad::Collapsed);
        CHECK(values.size() == 9);
    }
    SECTION("float noise on a block diagonal (Bambu files carry denormals) is not damage")
    {
        std::vector<double> values = clean_bambu_list(3);
        values[0]                  = 1.04632e-311;
        values[9 + 4]              = 0.25;
        CHECK(normalize_loaded_flush_matrix(values, 2, 3) == FlushMatrixLoad::Collapsed);
        CHECK(values[0] == 0.);
        CHECK(values[4] == 0.);
    }
}

TEST_CASE("A clean single flush matrix loads untouched", "[FlushMatrix][FlushMatrixLoad]")
{
    SECTION("N x N on two nozzles")
    {
        for (size_t n : { 1, 2, 3, 10 }) {
            INFO("filaments " << n);
            const std::vector<double> clean  = block_of(clean_bambu_list(n), n, 0);
            std::vector<double>       values = clean;
            CHECK(normalize_loaded_flush_matrix(values, 2, n) == FlushMatrixLoad::Clean);
            CHECK(values == clean);
        }
    }
    SECTION("a U1's 4 x 4 default kept for two filaments is one square, not four 2 x 2 blocks")
    {
        // tests/data/support_corpus/twopart_modifier_group.3mf: 16 values, 2 filaments, 4 nozzles.
        const std::vector<double> four = { 0, 280, 280, 280, 280, 0, 280, 280, 280, 280, 0, 280, 280, 280, 280, 0 };
        std::vector<double>       values = four;
        CHECK(normalize_loaded_flush_matrix(values, 4, 2) == FlushMatrixLoad::Clean);
        CHECK(values == four);
    }
    SECTION("one nozzle, any length, and an empty list")
    {
        std::vector<double> values = clean_bambu_list(3, 1);
        const std::vector<double> before = values;
        CHECK(normalize_loaded_flush_matrix(values, 1, 3) == FlushMatrixLoad::Clean);
        CHECK(values == before);
        std::vector<double> odd(10, 280.);
        CHECK(normalize_loaded_flush_matrix(odd, 2, 3) == FlushMatrixLoad::Clean);
        CHECK(odd.size() == 10);
        std::vector<double> none;
        CHECK(normalize_loaded_flush_matrix(none, 2, 3) == FlushMatrixLoad::Clean);
    }
    SECTION("one filament: its single entry never counts")
    {
        std::vector<double> one = { 140. };
        CHECK(normalize_loaded_flush_matrix(one, 2, 1) == FlushMatrixLoad::Clean);
        CHECK(one == std::vector<double>{ 140. });
    }
}

TEST_CASE("A flush matrix scrambled from a per-nozzle list is found damaged", "[FlushMatrix][FlushMatrixLoad]")
{
    SECTION("the old floor(sqrt) reading of 2 x N x N leaves a non-zero diagonal; values are left for the recalculation")
    {
        for (size_t n : { 3, 4, 10 }) {
            INFO("filaments " << n);
            const std::vector<double> scrambled = scrambled_by_old_reader(clean_bambu_list(n), n);
            std::vector<double>       values    = scrambled;
            CHECK(normalize_loaded_flush_matrix(values, 2, n) == FlushMatrixLoad::Damaged);
            CHECK(values == scrambled);
        }
    }
    SECTION("the Franky H2C project's matrix (EdgeSlicer 2.4.9.13): diagonal 0, 647, 334, ...")
    {
        std::vector<double> values(100, 300.);
        const double        diagonal[10] = { 0, 647, 334, 222, 287, 319, 545, 311, 900, 262 };
        for (size_t i = 0; i < 10; ++i)
            values[i * 10 + i] = diagonal[i];
        CHECK(normalize_loaded_flush_matrix(values, 2, 10) == FlushMatrixLoad::Damaged);
    }
    SECTION("a per-nozzle list with a non-zero block diagonal is made one matrix and recalculated")
    {
        // tests/data/bambu_compat_3mf/auto_pa_line_dual.3mf (Bambu Studio 02.00.02.01) has 585, 294, ... there.
        std::vector<double> values = clean_bambu_list(3);
        values[9 + 4]              = 585.;
        CHECK(normalize_loaded_flush_matrix(values, 2, 3) == FlushMatrixLoad::Damaged);
        REQUIRE(values.size() == 9);
        for (size_t i = 0; i < 3; ++i)
            CHECK(values[i * 3 + i] == 0.);
    }
}

// A table for fewer filaments than the project is made to fit them before slicing (fit_flush_matrix,
// complete_flush_volumes), and one that is long enough is not touched.
TEST_CASE("fit_flush_matrix keeps the values on their pairs and fills the missing ones", "[FlushMatrix][ShortFlushTable]")
{
    const auto missing = [](size_t from, size_t to) { return 500. + 10. * from + to; };

    SECTION("a table with a row per filament, or more, stays as it is")
    {
        for (size_t nozzles : { size_t(1), size_t(2), size_t(4) })
            for (size_t filaments = 1; filaments <= 4; ++filaments) {
                std::vector<double>       values = numbered_blocks(4, 1);
                const std::vector<double> before = values;
                CHECK(fit_flush_matrix(values, nozzles, filaments, missing) == 4);
                CHECK(values == before);
            }
        std::vector<double>       per_nozzle = numbered_blocks(3, 2);
        const std::vector<double> before     = per_nozzle;
        CHECK(fit_flush_matrix(per_nozzle, 2, 3, missing) == 3);
        CHECK(fit_flush_matrix(per_nozzle, 2, 2, missing) == 3);
        CHECK(per_nozzle == before);
        // Not a square: read as floor(sqrt(10)) = 3 rows, enough for three filaments.
        std::vector<double> odd(10, 7.);
        CHECK(fit_flush_matrix(odd, 1, 3, missing) == 3);
        CHECK(odd == std::vector<double>(10, 7.));
    }
    SECTION("one table for every nozzle")
    {
        for (size_t nozzles : { size_t(1), size_t(2), size_t(4) }) {
            std::vector<double> values = { 0, 111, 222, 0 };
            CHECK(fit_flush_matrix(values, nozzles, 3, missing) == 2);
            CHECK(values == std::vector<double>{ 0, 111, 502, 222, 0, 512, 520, 521, 0 });
        }
        std::vector<double> one = { 0 };
        CHECK(fit_flush_matrix(one, 1, 2, missing) == 1);
        CHECK(one == std::vector<double>{ 0, 501, 510, 0 });
        std::vector<double> none;
        CHECK(fit_flush_matrix(none, 2, 2, missing) == 0);
        CHECK(none == std::vector<double>{ 0, 501, 510, 0 });
    }
    SECTION("one table per nozzle")
    {
        std::vector<double> values = { 0, 111, 222, 0, 0, 133, 144, 0 };
        CHECK(fit_flush_matrix(values, 2, 3, missing) == 2);
        CHECK(values == std::vector<double>{ 0, 111, 502, 222, 0, 512, 520, 521, 0, 0, 133, 502, 144, 0, 512, 520, 521, 0 });
        const FlushMatrixLayout layout = flush_matrix_layout(values.size(), 2);
        CHECK(layout.per_nozzle());
        CHECK(layout.filaments == 3);

        std::vector<double> one_filament = { 0, 0 };
        CHECK(fit_flush_matrix(one_filament, 2, 2, missing) == 1);
        CHECK(one_filament == std::vector<double>{ 0, 501, 510, 0, 0, 501, 510, 0 });
    }
}

TEST_CASE("complete_flush_volumes gives the missing pairs the GUI's volumes", "[FlushMatrix][ShortFlushTable]")
{
    DynamicPrintConfig config;
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4 });
    config.set_key_value("filament_diameter", new ConfigOptionFloats{ 1.75, 1.75, 1.75 });
    config.set_key_value("filament_colour", new ConfigOptionStrings{ "#FF0000", "#00FF00", "#0000FF" });
    config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats{ 0, 111, 222, 0 });
    const auto matrix = [&config]() { return config.option<ConfigOptionFloats>("flush_volumes_matrix")->values; };

    SECTION("the default volume, 140 + 140")
    {
        const FlushVolumesCompletion result = complete_flush_volumes(config);
        CHECK(result.completed());
        CHECK(result.covered == 2);
        CHECK(result.filaments == 3);
        CHECK(result.by_default == 4);
        CHECK(result.by_colour == 0);
        CHECK(matrix() == std::vector<double>{ 0, 111, 280, 222, 0, 280, 280, 280, 0 });
        CHECK_FALSE(complete_flush_volumes(config).completed()); // done once
    }
    SECTION("the project's own unload and load volumes; a missing filament's are the first one's")
    {
        config.set_key_value("flush_volumes_vector", new ConfigOptionFloats{ 10, 20, 30, 40 });
        complete_flush_volumes(config);
        CHECK(matrix() == std::vector<double>{ 0, 111, 10 + 20, 222, 0, 30 + 20, 10 + 20, 10 + 40, 0 });
    }
    SECTION("by colour where that is known")
    {
        const FlushVolumesCompletion result = complete_flush_volumes(config, [](size_t from, size_t to) -> std::optional<double> {
            return to == 2 ? std::optional<double>(600. + from) : std::nullopt;
        });
        CHECK(result.by_colour == 2);
        CHECK(result.by_default == 2);
        CHECK(matrix() == std::vector<double>{ 0, 111, 600, 222, 0, 601, 280, 280, 0 });
    }
    SECTION("a table per nozzle counts each pair once")
    {
        config.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4, 0.4 });
        config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats{ 0, 111, 222, 0, 0, 133, 144, 0 });
        const FlushVolumesCompletion result = complete_flush_volumes(config);
        CHECK(result.by_default == 4);
        CHECK(matrix() == std::vector<double>{ 0, 111, 280, 222, 0, 280, 280, 280, 0, 0, 133, 280, 144, 0, 280, 280, 280, 0 });
    }
    SECTION("a table that is long enough, or none with up to four filaments, is not touched")
    {
        const std::vector<double> values = numbered_blocks(4, 1);
        config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats(values));
        CHECK_FALSE(complete_flush_volumes(config).completed());
        CHECK(matrix() == values);
        config.erase("flush_volumes_matrix");
        CHECK_FALSE(complete_flush_volumes(config).completed());
        CHECK_FALSE(config.has("flush_volumes_matrix"));
    }
    SECTION("no table with five filaments: the 4 x 4 default is completed")
    {
        config.erase("flush_volumes_matrix");
        config.set_key_value("filament_diameter", new ConfigOptionFloats{ 1.75, 1.75, 1.75, 1.75, 1.75 });
        const FlushVolumesCompletion result = complete_flush_volumes(config);
        CHECK(result.covered == 4);
        CHECK(result.by_default == 8);
        for (size_t from = 0; from < 5; ++from)
            for (size_t to = 0; to < 5; ++to)
                CHECK(matrix()[from * 5 + to] == (from == to ? 0. : 280.));
    }
}

TEST_CASE("The filament order solvers accept a filament in hand past the table", "[ToolOrdering][OOB][ShortFlushTable]")
{
    // A layer that prints only filament 1 after one that ended with filament 3, with a table for one filament.
    const std::vector<std::vector<float>> one_row   = { { 0.f } };
    const std::vector<unsigned int>       only_one  = { 0 };
    CHECK(get_extruders_order(one_row, only_one, 2u) == only_one);
    float cost = -1.f;
    CHECK(get_extruders_order(one_row, only_one, {}, 2u, false, &cost) == only_one);
    CHECK(cost == 0.f);

    const std::vector<std::vector<float>> two_rows = { { 0.f, 10.f }, { 12.f, 0.f } };
    const std::vector<unsigned int>       both     = { 1, 0 };
    CHECK(get_extruders_order(two_rows, both, 2u) == both);
    for (bool forecast : { false, true }) {
        cost = -1.f;
        CHECK(get_extruders_order(two_rows, both, both, 2u, forecast, &cost) == both);
        CHECK(cost == 0.f);
        CHECK(get_extruders_order(two_rows, both, both, 1u, forecast, &cost).size() == 2);
    }
}
