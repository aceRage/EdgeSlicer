#include "MixedLayeringTower.hpp"

#include "../libslic3r.h"

#include <algorithm>
#include <cmath>

namespace Slic3r {

bool mixed_layering_differs(const std::vector<double> &layer_heights, const std::vector<std::vector<double>> &profiles)
{
    if (layer_heights.size() >= 2) {
        const double first = layer_heights.front();
        if (std::any_of(layer_heights.begin() + 1, layer_heights.end(), [first](double h) { return std::abs(h - first) > EPSILON; }))
            return true;
    }
    if (profiles.size() < 2)
        return false;
    // A profile is (z, height) pairs; its last z is the object's top.
    auto top = [](const std::vector<double> &profile) { return profile.size() >= 2 ? profile[profile.size() - 2] : 0.; };
    size_t tallest = 0;
    for (size_t i = 1; i < profiles.size(); ++i)
        if (top(profiles[i]) > top(profiles[tallest]))
            tallest = i;
    // Layers closer than EPSILON are merged later: a bit more sensitive, so two different layers are never taken as one.
    const double eps = 0.5 * EPSILON;
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (i == tallest)
            continue;
        for (size_t k = 0; k < profiles[i].size() && k < profiles[tallest].size(); ++k)
            if (std::abs(profiles[i][k] - profiles[tallest][k]) > eps)
                return true;
    }
    return false;
}

std::vector<char> mixed_layering_tower_joins(const std::vector<MixedLayeringTowerLayer> &layers, double min_tower_height,
                                             double max_layer_height)
{
    std::vector<char> joins(layers.size(), 0);
    double            tower_z   = 0.;
    bool              has_tower = false;
    for (size_t i = 0; i < layers.size(); ++i) {
        const MixedLayeringTowerLayer &layer = layers[i];
        bool                           join  = false;
        if (has_tower && layer.prints) {
            const double gap = layer.z - tower_z;
            join             = gap + EPSILON < std::max(min_tower_height, layer.join_below);
            if (join && !(gap + EPSILON < min_tower_height)) {
                // The cap: the next layer that could start a tower layer, measured from the tower layer this one would join.
                for (size_t j = i + 1; j < layers.size(); ++j)
                    if (layers[j].prints) {
                        if (layers[j].z - tower_z > max_layer_height + EPSILON)
                            join = false;
                        break;
                    }
            }
        }
        if (join)
            joins[i] = 1;
        else {
            tower_z   = layer.z;
            has_tower = true;
        }
    }
    return joins;
}

void MixedLayeringLocalHeight::add_object(double bottom, std::vector<double> print_zs)
{
    if (!print_zs.empty())
        m_objects.emplace_back(bottom, std::move(print_zs));
}

double MixedLayeringLocalHeight::at(double z) const
{
    double thinnest = 0.;
    for (const auto &[bottom, zs] : m_objects) {
        if (z <= bottom + EPSILON || z > zs.back() + EPSILON)
            continue;
        // The layer whose top is the first at or above z.
        const auto   it     = std::lower_bound(zs.begin(), zs.end(), z - EPSILON);
        const double below  = it == zs.begin() ? bottom : *(it - 1);
        const double height = *it - below;
        if (height > EPSILON && (thinnest == 0. || height < thinnest))
            thinnest = height;
    }
    return thinnest;
}

} // namespace Slic3r
