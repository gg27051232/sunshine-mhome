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

TEST(VirtualDisplayCombinationModeTest, ParseCanonicalAndAliasNames) {
  EXPECT_EQ(parse_mode("follow_host"), mode_e::follow_host);
  EXPECT_EQ(parse_mode("follow-host"), mode_e::follow_host);
  EXPECT_EQ(parse_mode("none"), mode_e::none);
  EXPECT_EQ(parse_mode("activate"), mode_e::activate);
  EXPECT_EQ(parse_mode("primary"), mode_e::primary);
  EXPECT_EQ(parse_mode("secondary"), mode_e::secondary);
  EXPECT_EQ(parse_mode("exclusive"), mode_e::exclusive);
  EXPECT_EQ(parse_mode("headless"), mode_e::exclusive);
  EXPECT_EQ(parse_mode("dual"), mode_e::secondary);
  EXPECT_EQ(parse_mode("OFF"), mode_e::off);
  EXPECT_FALSE(parse_mode("sideways").has_value());
  EXPECT_FALSE(parse_mode("").has_value());
}

TEST(VirtualDisplayCombinationModeTest, ModeNamesAreCanonical) {
  EXPECT_STREQ(mode_name(mode_e::follow_host), "follow_host");
  EXPECT_STREQ(mode_name(mode_e::none), "none");
  EXPECT_STREQ(mode_name(mode_e::activate), "activate");
  EXPECT_STREQ(mode_name(mode_e::primary), "primary");
  EXPECT_STREQ(mode_name(mode_e::secondary), "secondary");
  EXPECT_STREQ(mode_name(mode_e::headless), "exclusive");
  EXPECT_STREQ(mode_name(mode_e::dual), "secondary");
}

TEST(VirtualDisplayCombinationModeTest, ClientModeWinsOverHost) {
  config_t config;
  config.mode = mode_e::exclusive;
  client_request_t client;
  client.requested_mode = mode_e::secondary;
  EXPECT_EQ(resolve_effective_mode(config, client), mode_e::secondary);
  client.requested_mode = mode_e::none;
  EXPECT_EQ(resolve_effective_mode(config, client), mode_e::none);
}

TEST(VirtualDisplayCombinationModeTest, FollowHostDefersToHostConfig) {
  config_t config;
  config.mode = mode_e::primary;
  client_request_t client;
  client.requested_mode = mode_e::follow_host;
  EXPECT_EQ(resolve_effective_mode(config, client), mode_e::primary);
  client.requested_mode.reset();
  EXPECT_EQ(resolve_effective_mode(config, client), mode_e::primary);
}

TEST(VirtualDisplayCombinationModeTest, HostFollowHostResolvesToExclusive) {
  config_t config;
  config.mode = mode_e::follow_host;
  const client_request_t client;
  EXPECT_EQ(resolve_effective_mode(config, client), mode_e::exclusive);
}

TEST(VirtualDisplayCombinationModeTest, ClientCanEnableWhenHostOff) {
  config_t config;
  config.mode = mode_e::off;
  client_request_t client;
  client.requested_mode = mode_e::activate;
  EXPECT_EQ(resolve_effective_mode(config, client), mode_e::activate);
}

TEST(VirtualDisplayCombinationModeTest, TargetVirtualDetection) {
  EXPECT_TRUE(target_is_virtual(""));
  EXPECT_TRUE(target_is_virtual("virtual"));
  EXPECT_TRUE(target_is_virtual("Meta-0"));
  EXPECT_FALSE(target_is_virtual("DP-1"));
  EXPECT_FALSE(target_is_virtual("HDMI-A-1"));
}

TEST(VirtualDisplaySnapshotTest, NewModeNamesRoundtrip) {
  for (const auto mode : {mode_e::activate, mode_e::primary, mode_e::secondary, mode_e::exclusive, mode_e::none}) {
    layout_snapshot_t snapshot;
    snapshot.mode = mode;
    const auto parsed = parse_snapshot(serialize_snapshot(snapshot));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->mode, mode);
  }
}

TEST(VirtualDisplaySnapshotTest, LegacyModeNamesParse) {
  const auto headless = parse_snapshot(R"({"version":1,"mode":"headless","monitors":[]})");
  ASSERT_TRUE(headless.has_value());
  EXPECT_EQ(headless->mode, mode_e::exclusive);
  const auto dual = parse_snapshot(R"({"version":1,"mode":"dual","monitors":[]})");
  ASSERT_TRUE(dual.has_value());
  EXPECT_EQ(dual->mode, mode_e::secondary);
}

TEST(VirtualDisplayScaleTest, ParseScaleAutoAndFixed) {
  EXPECT_DOUBLE_EQ(parse_scale("auto"), 0.0);
  EXPECT_DOUBLE_EQ(parse_scale("AUTO"), 0.0);
  EXPECT_DOUBLE_EQ(parse_scale(""), 0.0);
  EXPECT_DOUBLE_EQ(parse_scale("1.5"), 1.5);
  EXPECT_DOUBLE_EQ(parse_scale(" 1.25 "), 1.25);
  EXPECT_DOUBLE_EQ(parse_scale("2"), 2.0);
  EXPECT_DOUBLE_EQ(parse_scale("bogus"), 0.0);
  EXPECT_DOUBLE_EQ(parse_scale("9"), 0.0);
  EXPECT_DOUBLE_EQ(parse_scale("1.5x"), 0.0);
}

TEST(VirtualDisplayScaleTest, AutoScaleByWidth) {
  EXPECT_DOUBLE_EQ(auto_scale_for_width(1280), 1.0);
  EXPECT_DOUBLE_EQ(auto_scale_for_width(1920), 1.0);
  EXPECT_DOUBLE_EQ(auto_scale_for_width(2048), 1.25);
  EXPECT_DOUBLE_EQ(auto_scale_for_width(2560), 1.5);
  EXPECT_DOUBLE_EQ(auto_scale_for_width(3840), 2.0);
}

TEST(VirtualDisplayScaleTest, ResolveScaleSnapsToSupported) {
  const config_t config;  // auto by default
  // Scales advertised by Mutter for a 2560x1600 virtual monitor (Mutter 48).
  const std::vector<double> supported {1.0, 1.25, 1.502347469329834, 1.748633861541748, 2.0};
  EXPECT_DOUBLE_EQ(resolve_scale(config, 2560, supported), 1.502347469329834);
  EXPECT_DOUBLE_EQ(resolve_scale(config, 1920, supported), 1.0);
  EXPECT_DOUBLE_EQ(resolve_scale(config, 3840, supported), 2.0);
  EXPECT_DOUBLE_EQ(resolve_scale(config, 2560, {}), 1.5);
}

TEST(VirtualDisplayModePickTest, DimensionsMatchIgnoresClientRefresh) {
  // Mutter virtual monitor advertises only the compositor refresh; a
  // 30 fps client must still match the 2560x1600@60 mode so the session
  // layout (and its logical scale) applies.
  const std::vector<std::pair<std::string, display_mode_t>> modes {
    {"1280x720@60.000", {1280, 720, 60000}},
    {"2560x1600@60.000", {2560, 1600, 60000}},
  };
  EXPECT_EQ(pick_advertised_mode_id(modes, {2560, 1600, 30000}), "2560x1600@60.000");
  EXPECT_EQ(pick_advertised_mode_id(modes, {2560, 1600, 60000}), "2560x1600@60.000");
  EXPECT_TRUE(pick_advertised_mode_id(modes, {1920, 1200, 60000}).empty());
}

TEST(VirtualDisplayModePickTest, RefreshBreaksTies) {
  const std::vector<std::pair<std::string, display_mode_t>> modes {
    {"2560x1600@60.000", {2560, 1600, 60000}},
    {"2560x1600@30.000", {2560, 1600, 30000}},
  };
  EXPECT_EQ(pick_advertised_mode_id(modes, {2560, 1600, 30000}), "2560x1600@30.000");
}

TEST(VirtualDisplayScaleTest, FixedScaleWinsOverAuto) {
  config_t config;
  config.scale = 1.25;
  EXPECT_DOUBLE_EQ(resolve_scale(config, 3840, {}), 1.25);
  const std::vector<double> supported {1.0, 1.25, 1.502347469329834};
  EXPECT_DOUBLE_EQ(resolve_scale(config, 2560, supported), 1.25);
}

TEST(VirtualDisplayRemoteDesktopTest, VkToEvdevMapping) {
  EXPECT_EQ(evdev_keycode_from_vk(0x41, false), 30u);   // A
  EXPECT_EQ(evdev_keycode_from_vk(0x5A, false), 44u);   // Z
  EXPECT_EQ(evdev_keycode_from_vk(0x31, false), 2u);    // 1
  EXPECT_EQ(evdev_keycode_from_vk(0x30, false), 11u);   // 0
  EXPECT_EQ(evdev_keycode_from_vk(0x1B, false), 1u);    // Escape
  EXPECT_EQ(evdev_keycode_from_vk(0x0D, false), 28u);   // Enter
  EXPECT_EQ(evdev_keycode_from_vk(0x0D, true), 96u);    // Numpad Enter
  EXPECT_EQ(evdev_keycode_from_vk(0xA0, false), 42u);   // Left Shift
  EXPECT_EQ(evdev_keycode_from_vk(0xA1, false), 54u);   // Right Shift
  EXPECT_EQ(evdev_keycode_from_vk(0x25, false), 105u);  // Left arrow
  EXPECT_EQ(evdev_keycode_from_vk(0x70, false), 59u);   // F1
  EXPECT_EQ(evdev_keycode_from_vk(0x7B, false), 88u);   // F12
  EXPECT_FALSE(evdev_keycode_from_vk(0xFF, false).has_value());
}

TEST(VirtualDisplayRemoteDesktopTest, InputUnavailableWithoutSession) {
  EXPECT_FALSE(rd_input_available());
  EXPECT_FALSE(rd_notify_pointer_absolute(100.0, 100.0));
  EXPECT_FALSE(rd_notify_pointer_button(272, true));
  EXPECT_FALSE(rd_notify_keyboard_keycode(30, true));
}

#endif  // __linux__
