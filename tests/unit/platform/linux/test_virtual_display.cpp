/**
 * @file tests/unit/platform/linux/test_virtual_display.cpp
 * @brief Test src/platform/linux/virtual_display.* pure logic.
 */
#ifdef __linux__

// test includes
#include "../../../tests_common.h"

// standard includes
#include <string>

// local includes
#include "src/platform/linux/virtual_display.h"

namespace {
  using namespace virtual_display;

  /**
   * @brief Build a snapshot with one enabled and one disabled monitor.
   * @return Snapshot used by the serialization tests.
   */
  layout_snapshot_t sample_snapshot() {
    layout_snapshot_t snapshot;
    snapshot.created_at = "2026-12-27T00:00:00Z";
    snapshot.mode = mode_e::headless;
    snapshot.virtual_connector = "Meta-0";
    monitor_snapshot_t primary;
    primary.connector = "DP-1";
    primary.enabled = true;
    primary.mode = {2560, 1440, 143856};
    primary.mode_id = "2560x1440@143.856";
    primary.x = 0;
    primary.y = 0;
    primary.scale = 1.25;
    primary.primary = true;
    snapshot.monitors.push_back(primary);
    monitor_snapshot_t disabled;
    disabled.connector = "HDMI-A-1";
    disabled.enabled = false;
    snapshot.monitors.push_back(disabled);
    return snapshot;
  }
}  // namespace

TEST(VirtualDisplayModeTest, FollowClientResolutionAndRefresh) {
  const config_t config;
  const client_request_t client {1920, 1080, 120, "client-1", "Phone"};
  const auto mode = resolve_mode(config, client);
  EXPECT_EQ(mode.width, 1920);
  EXPECT_EQ(mode.height, 1080);
  EXPECT_EQ(mode.refresh_mhz, 120000);
}

TEST(VirtualDisplayModeTest, FixedResolutionOverridesClient) {
  config_t config;
  config.resolution_policy = resolution_policy_e::fixed;
  config.fixed_width = 1280;
  config.fixed_height = 720;
  const client_request_t client {3840, 2160, 60, "client-1", "Phone"};
  const auto mode = resolve_mode(config, client);
  EXPECT_EQ(mode.width, 1280);
  EXPECT_EQ(mode.height, 720);
}

TEST(VirtualDisplayModeTest, RefreshCapLimitsClientRate) {
  config_t config;
  config.refresh_policy = refresh_policy_e::cap;
  config.max_refresh_hz = 60;
  const client_request_t client {1920, 1080, 165, "client-1", "Phone"};
  EXPECT_EQ(resolve_mode(config, client).refresh_mhz, 60000);
}

TEST(VirtualDisplayModeTest, FixedRefreshOverridesClient) {
  config_t config;
  config.refresh_policy = refresh_policy_e::fixed;
  config.fixed_refresh_hz = 90;
  const client_request_t client {1920, 1080, 60, "client-1", "Phone"};
  EXPECT_EQ(resolve_mode(config, client).refresh_mhz, 90000);
}

TEST(VirtualDisplayModeTest, InvalidClientRequestFallsBack) {
  const config_t config;
  const client_request_t client {};
  const auto mode = resolve_mode(config, client);
  EXPECT_EQ(mode.width, 1920);
  EXPECT_EQ(mode.height, 1080);
  EXPECT_EQ(mode.refresh_mhz, 60000);
}

TEST(VirtualDisplayModeTest, OddDimensionsAreMadeEvenAndClamped) {
  const config_t config;
  const client_request_t client {1919, 1079, 500, "client-1", "Phone"};
  const auto mode = resolve_mode(config, client);
  EXPECT_EQ(mode.width % 2, 0);
  EXPECT_EQ(mode.height % 2, 0);
  EXPECT_LE(mode.refresh_mhz, 240000);
}

TEST(VirtualDisplaySnapshotTest, RoundtripPreservesFields) {
  const auto snapshot = sample_snapshot();
  const auto parsed = parse_snapshot(serialize_snapshot(snapshot));
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->version, 1);
  EXPECT_EQ(parsed->mode, mode_e::headless);
  EXPECT_EQ(parsed->virtual_connector, "Meta-0");
  ASSERT_EQ(parsed->monitors.size(), 2u);
  EXPECT_EQ(parsed->monitors[0].connector, "DP-1");
  EXPECT_TRUE(parsed->monitors[0].enabled);
  EXPECT_EQ(parsed->monitors[0].mode.width, 2560);
  EXPECT_EQ(parsed->monitors[0].mode.refresh_mhz, 143856);
  EXPECT_EQ(parsed->monitors[0].mode_id, "2560x1440@143.856");
  EXPECT_DOUBLE_EQ(parsed->monitors[0].scale, 1.25);
  EXPECT_TRUE(parsed->monitors[0].primary);
  EXPECT_FALSE(parsed->monitors[1].enabled);
}

TEST(VirtualDisplaySnapshotTest, EmptyLayoutRoundtrips) {
  layout_snapshot_t snapshot;
  snapshot.mode = mode_e::dual;
  const auto parsed = parse_snapshot(serialize_snapshot(snapshot));
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->monitors.empty());
  EXPECT_EQ(parsed->mode, mode_e::dual);
}

TEST(VirtualDisplaySnapshotTest, WatchdogNestedModeFormatParses) {
  // The independent watchdog writes mode as a nested object.
  const std::string text = R"({"version":1,"created_at":"2026-12-27T00:00:00Z","mode":"dual","virtual_connector":"Meta-0","monitors":[{"connector":"DP-1","enabled":true,"mode":{"width":1920,"height":1080,"refresh_mhz":60000},"x":0,"y":0,"scale":1.0,"primary":true}]})";
  const auto parsed = parse_snapshot(text);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed->monitors.size(), 1u);
  EXPECT_EQ(parsed->monitors[0].mode.width, 1920);
  EXPECT_EQ(parsed->monitors[0].mode.refresh_mhz, 60000);
}

TEST(VirtualDisplaySnapshotTest, MalformedDocumentsAreRejected) {
  EXPECT_FALSE(parse_snapshot("").has_value());
  EXPECT_FALSE(parse_snapshot("not json").has_value());
  EXPECT_FALSE(parse_snapshot(R"({"version":2,"mode":"dual","monitors":[]})").has_value());
  EXPECT_FALSE(parse_snapshot(R"({"version":1,"mode":"sideways","monitors":[]})").has_value());
  EXPECT_FALSE(parse_snapshot(R"({"version":1,"mode":"dual"})").has_value());
  EXPECT_FALSE(parse_snapshot(R"({"version":1,"mode":"dual","monitors":[{"connector":"DP-1","enabled":true,"width":0,"height":1080}]})").has_value());
  EXPECT_FALSE(parse_snapshot(R"({"version":1,"mode":"dual","monitors":[{"connector":"DP-1","enabled":false},{"connector":"DP-1","enabled":false}]})").has_value());
  EXPECT_FALSE(parse_snapshot(R"({"version":1,"mode":"dual","monitors":[]} trailing)").has_value());
}

#endif  // __linux__
