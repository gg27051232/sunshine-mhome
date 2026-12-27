/**
 * @file tests/unit/test_adaptive_bitrate.cpp
 * @brief Test src/adaptive_bitrate.h controller logic.
 */
// test includes
#include "../tests_common.h"

// local includes
#include "src/adaptive_bitrate.h"

TEST(AdaptiveBitrateTest, SevereLossCutsToSeventyPercent) {
  adaptive_bitrate::controller_t controller {44000};
  const auto next = controller.on_feedback(80, 1000);
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(*next, 30800);
}

TEST(AdaptiveBitrateTest, ModerateAndLightLossTiers) {
  adaptive_bitrate::controller_t controller {20000};
  EXPECT_EQ(controller.on_feedback(10, 1000), 17000);
  EXPECT_EQ(controller.on_feedback(1, 1000), 15640);
}

TEST(AdaptiveBitrateTest, FloorIsRespected) {
  adaptive_bitrate::controller_t controller {3000};
  EXPECT_EQ(controller.on_feedback(100, 1000), 2100);
  EXPECT_EQ(controller.on_feedback(100, 1000), 2000);
  EXPECT_FALSE(controller.on_feedback(100, 1000).has_value());
}

TEST(AdaptiveBitrateTest, RecoveryIsSlowWithCooldown) {
  adaptive_bitrate::controller_t controller {20000};
  ASSERT_EQ(controller.on_feedback(10, 1000), 17000);
  // Three cooldown reports plus four clean reports: still no climb.
  for (int i = 0; i < 7; ++i) {
    EXPECT_FALSE(controller.on_feedback(0, 1000).has_value());
  }
  const auto next = controller.on_feedback(0, 1000);
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(*next, 18020);  // +6%
}

TEST(AdaptiveBitrateTest, NeverExceedsCap) {
  adaptive_bitrate::controller_t controller {10000};
  for (int i = 0; i < 20; ++i) {
    EXPECT_FALSE(controller.on_feedback(0, 1000).has_value());
  }
  EXPECT_EQ(controller.current_kbps(), 10000);
}

TEST(AdaptiveBitrateTest, LossRateNormalizesByInterval) {
  adaptive_bitrate::controller_t controller {20000};
  // 5 losses in 100 ms is 50/s: severe tier.
  EXPECT_EQ(controller.on_feedback(5, 100), 14000);
}
