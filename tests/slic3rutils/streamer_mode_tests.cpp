#include <catch2/catch.hpp>

#include "slic3r/GUI/NotificationManager.hpp"

using namespace Slic3r::GUI;

// EdgeSlicer: streamer mode (camera button next to the view options eye). While on, the notifications
// that do not stop the user are not drawn. The decision is NotificationManager::streamer_mode_shows(),
// a pure function of the notification's type and level and whether slicing is running.

namespace {
using Level = NotificationManager::NotificationLevel;

bool shows(bool on, NotificationType type, Level level, bool slicing_active = false)
{
    return NotificationManager::streamer_mode_shows(on, type, level, slicing_active);
}
} // namespace

TEST_CASE("Streamer mode off draws every notification", "[StreamerMode]")
{
    CHECK(shows(false, NotificationType::CustomNotification, Level::RegularNotificationLevel));
    CHECK(shows(false, NotificationType::DidYouKnowHint, Level::HintNotificationLevel));
    CHECK(shows(false, NotificationType::PlaterWarning, Level::WarningNotificationLevel));
    CHECK(shows(false, NotificationType::SlicingSeriousWarning, Level::SeriousWarningNotificationLevel));
    CHECK(shows(false, NotificationType::ExportFinished, Level::RegularNotificationLevel));
    CHECK(shows(false, NotificationType::SlicingProgress, Level::ProgressBarNotificationLevel, false));
    CHECK(shows(false, NotificationType::SlicingError, Level::ErrorNotificationLevel));
}

TEST_CASE("Streamer mode keeps the errors that block slicing or export", "[StreamerMode]")
{
    CHECK(shows(true, NotificationType::SlicingError, Level::ErrorNotificationLevel));
    CHECK(shows(true, NotificationType::ValidateError, Level::ErrorNotificationLevel));
    CHECK(shows(true, NotificationType::PlaterError, Level::ErrorNotificationLevel));
    CHECK(shows(true, NotificationType::FilamentIncompatibleMixed, Level::ErrorNotificationLevel));
    // Any error level counts, whatever its type.
    CHECK(shows(true, NotificationType::CustomNotification, Level::ErrorNotificationLevel));
}

TEST_CASE("Streamer mode keeps the dual-nozzle 'plate was not sliced' warning", "[StreamerMode]")
{
    // Warning level, but slicing did not run and its link is the way on.
    CHECK(shows(true, NotificationType::DualNozzleArrangementNeeded, Level::WarningNotificationLevel));
}

TEST_CASE("Streamer mode keeps the slicing progress bar only while slicing runs", "[StreamerMode]")
{
    CHECK(shows(true, NotificationType::SlicingProgress, Level::ProgressBarNotificationLevel, true));
    // Completed / cancelled: the print-time summary is info, so it is hidden.
    CHECK_FALSE(shows(true, NotificationType::SlicingProgress, Level::ProgressBarNotificationLevel, false));
}

TEST_CASE("Streamer mode keeps other running progress bars", "[StreamerMode]")
{
    CHECK(shows(true, NotificationType::ProgressBar, Level::ProgressBarNotificationLevel));
    CHECK(shows(true, NotificationType::PrintHostUpload, Level::ProgressBarNotificationLevel));
    CHECK(shows(true, NotificationType::ProgressIndicator, Level::ProgressBarNotificationLevel));
    CHECK(shows(true, NotificationType::URLDownload, Level::ProgressBarNotificationLevel));
}

TEST_CASE("Streamer mode hides warnings, info, hints and finished popups", "[StreamerMode]")
{
    CHECK_FALSE(shows(true, NotificationType::DidYouKnowHint, Level::HintNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::CustomNotification, Level::RegularNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::CustomNotification, Level::WarningNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::PlaterWarning, Level::WarningNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::SlicingWarning, Level::WarningNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::ValidateWarning, Level::WarningNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::SlicingSeriousWarning, Level::SeriousWarningNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::BBLObjectInfo, Level::PrintInfoNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::BBLPlateInfo, Level::PrintInfoShortNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::ExportFinished, Level::RegularNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::ExportOngoing, Level::RegularNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::NewAppAvailable, Level::ImportantNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::PresetUpdateAvailable, Level::ImportantNotificationLevel));
    CHECK_FALSE(shows(true, NotificationType::CrashReportOffer, Level::ImportantNotificationLevel));
}
