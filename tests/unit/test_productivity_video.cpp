/**
 * @file tests/unit/test_productivity_video.cpp
 * @brief Tests for loss-driven bitrate adaptation and static-screen refinement.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <optional>

// local includes
#include <src/productivity_video.h>

using namespace std::chrono_literals;
using productivity_video::BitrateController;
using productivity_video::StaticRefinementTracker;

namespace {
  const BitrateController::clock::time_point t0 {};

  /**
   * @brief Drive a controller from target to floor with losses spaced by the cooldown.
   *
   * @param controller Controller under test.
   * @return Time of the last loss report.
   */
  BitrateController::clock::time_point lose_until_floor(BitrateController &controller) {
    auto now = t0;
    while (controller.current_kbps() > controller.floor_kbps()) {
      controller.on_loss_report(1, 1000, now);
      now += 2s;
    }
    return now - 2s;
  }
}  // namespace

TEST(BitrateControllerTests, ZeroLossStaysAtTarget) {
  BitrateController controller {20000};

  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + std::chrono::seconds {i}), std::nullopt);
  }
  EXPECT_EQ(controller.current_kbps(), 20000);
}

TEST(BitrateControllerTests, LossLowersBitrateByFifteenPercent) {
  BitrateController controller {20000};

  EXPECT_EQ(controller.on_loss_report(3, 1000, t0), 17000);
  EXPECT_EQ(controller.current_kbps(), 17000);
}

TEST(BitrateControllerTests, CooldownLimitsDecreases) {
  BitrateController controller {20000};

  EXPECT_EQ(controller.on_loss_report(1, 100, t0), 17000);
  EXPECT_EQ(controller.on_loss_report(5, 100, t0 + 1s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(5, 100, t0 + 1999ms), std::nullopt);
  EXPECT_EQ(controller.current_kbps(), 17000);
  EXPECT_EQ(controller.on_loss_report(1, 100, t0 + 2s), 14450);
}

TEST(BitrateControllerTests, FloorIsQuarterOfTarget) {
  BitrateController controller {20000};
  EXPECT_EQ(controller.floor_kbps(), 5000);

  const auto last_loss = lose_until_floor(controller);
  EXPECT_EQ(controller.current_kbps(), 5000);
  EXPECT_EQ(controller.on_loss_report(10, 1000, last_loss + 10s), std::nullopt);
  EXPECT_EQ(controller.current_kbps(), 5000);
}

TEST(BitrateControllerTests, StepToFloorIsEmitted) {
  BitrateController controller {20000};

  // 5448 * 0.85 falls below the floor, so the last step lands on it.
  std::optional<int> last;
  auto now = t0;
  for (int i = 0; i < 9; ++i, now += 2s) {
    last = controller.on_loss_report(1, 1000, now);
  }
  EXPECT_EQ(last, 5000);
}

TEST(BitrateControllerTests, FloorNeverBelowFiveHundredKbps) {
  BitrateController low {1000};
  EXPECT_EQ(low.floor_kbps(), 500);
  lose_until_floor(low);
  EXPECT_EQ(low.current_kbps(), 500);

  BitrateController tiny {400};
  EXPECT_EQ(tiny.floor_kbps(), 400);
  EXPECT_EQ(tiny.on_loss_report(1, 1000, t0), std::nullopt);
  EXPECT_EQ(tiny.current_kbps(), 400);
}

TEST(BitrateControllerTests, CleanWindowsRecoverAdditivelyToTarget) {
  BitrateController controller {20000};
  ASSERT_EQ(controller.on_loss_report(1, 1000, t0), 17000);

  // Clean reports count only when spaced by at least 2 s from the loss and each other.
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 1s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 2s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 3s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 4s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 6s), 18000);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 7s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 8s), 19000);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 10s), 20000);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 12s), std::nullopt);
  EXPECT_EQ(controller.current_kbps(), 20000);
}

TEST(BitrateControllerTests, LossRestartsCleanCount) {
  BitrateController controller {20000};
  ASSERT_EQ(controller.on_loss_report(1, 1000, t0), 17000);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 2s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 4s), std::nullopt);

  // A loss after the cooldown lowers the bitrate again and restarts the clean count.
  EXPECT_EQ(controller.on_loss_report(1, 1000, t0 + 5s), 14450);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 7s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 9s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 11s), 15450);
}

TEST(BitrateControllerTests, MalformedReportsAreIgnored) {
  BitrateController controller {20000};

  EXPECT_EQ(controller.on_loss_report(-1, 1000, t0), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(5, 0, t0), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(5, -100, t0), std::nullopt);
  EXPECT_EQ(controller.current_kbps(), 20000);

  // Ignored reports neither start a cooldown nor count as clean windows.
  EXPECT_EQ(controller.on_loss_report(1, 1000, t0), 17000);
  EXPECT_EQ(controller.on_loss_report(0, -1, t0 + 2s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 0, t0 + 4s), std::nullopt);
  EXPECT_EQ(controller.on_loss_report(0, 1000, t0 + 6s), std::nullopt);
}

TEST(BitrateControllerTests, NonPositiveTargetNeverAdapts) {
  BitrateController controller {0};

  EXPECT_EQ(controller.on_loss_report(1, 1000, t0), std::nullopt);
  EXPECT_EQ(controller.current_kbps(), 0);
}

TEST(BitrateControllerTests, SmallStepsAreHeldBackUntilMeaningful) {
  productivity_video::bitrate_controller_options_t options;
  options.increase_permille = 10;
  options.clean_windows_before_increase = 1;
  BitrateController controller {20000, options};
  ASSERT_EQ(controller.on_loss_report(1, 1000, t0), 17000);

  // 1% steps stay internal until the change reaches 5% of the applied 17000 Kbps.
  auto now = t0;
  for (int kbps = 17200; kbps <= 17800; kbps += 200) {
    now += 2s;
    EXPECT_EQ(controller.on_loss_report(0, 1000, now), std::nullopt);
    EXPECT_EQ(controller.current_kbps(), kbps);
  }
  EXPECT_EQ(controller.on_loss_report(0, 1000, now + 2s), 18000);
}

TEST(StaticRefinementTrackerTests, NoRepeatsBeforeFirstRealFrame) {
  StaticRefinementTracker tracker;

  EXPECT_FALSE(tracker.has_real_frame());
  EXPECT_FALSE(tracker.on_idle_timeout());
  EXPECT_FALSE(tracker.on_idle_timeout());
}

TEST(StaticRefinementTrackerTests, TwoRepeatsAfterRealFrame) {
  StaticRefinementTracker tracker;
  tracker.on_real_frame();

  EXPECT_TRUE(tracker.has_real_frame());
  EXPECT_TRUE(tracker.on_idle_timeout());
  EXPECT_TRUE(tracker.on_idle_timeout());
  EXPECT_FALSE(tracker.on_idle_timeout());
  EXPECT_FALSE(tracker.on_idle_timeout());
}

TEST(StaticRefinementTrackerTests, NewRealFrameRefillsBudget) {
  StaticRefinementTracker tracker;
  tracker.on_real_frame();
  EXPECT_TRUE(tracker.on_idle_timeout());

  tracker.on_real_frame();
  EXPECT_EQ(tracker.remaining(), 2);
  EXPECT_TRUE(tracker.on_idle_timeout());
  EXPECT_TRUE(tracker.on_idle_timeout());
  EXPECT_FALSE(tracker.on_idle_timeout());
}

TEST(StaticRefinementTrackerTests, ZeroRepeatsDisablesRefinement) {
  StaticRefinementTracker tracker {0};
  tracker.on_real_frame();

  EXPECT_FALSE(tracker.on_idle_timeout());
}
