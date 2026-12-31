#include <catch2/catch.hpp>

#include "libslic3r/calib.hpp"

using namespace Slic3r;

TEST_CASE("PA history delete copies the result nozzle volume type", "[Calib][PACalib]")
{
    PACalibResult result;
    result.tray_id            = 3;
    result.cali_idx           = 7;
    result.nozzle_volume_type = NozzleVolumeType::nvtHighFlow;
    result.nozzle_diameter    = 0.4f;
    result.filament_id        = "GFA00";

    const PACalibIndexInfo index = pa_calib_index_for_delete(result);
    CHECK(index.tray_id == 3);
    CHECK(index.cali_idx == 7);
    CHECK(index.nozzle_volume_type == NozzleVolumeType::nvtHighFlow);
    CHECK(index.nozzle_diameter == 0.4f);
    CHECK(index.filament_id == "GFA00");
}

TEST_CASE("PA calib index defaults nozzle volume type to Standard", "[Calib][PACalib]")
{
    const PACalibIndexInfo index{};
    CHECK(index.nozzle_volume_type == NozzleVolumeType::nvtStandard);

    const PACalibResult result{};
    CHECK(result.nozzle_volume_type == NozzleVolumeType::nvtStandard);
}
