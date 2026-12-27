/**
 * @file src/platform/linux/virtual_display.h
 * @brief Declarations for the GNOME virtual display module (Sunshine MHome Edition).
 *
 * The module creates a virtual monitor through Mutter's ScreenCast D-Bus API,
 * arranges it through Mutter's DisplayConfig API, and restores the original
 * layout from a persisted snapshot when the session ends. See
 * docs/ARCHITECTURE.md for the design this implements.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace virtual_display {
  /**
   * @brief Display combination mode for a streaming session.
   *
   * The six modes mirror the screen-combination choices Moonlight V+ style
   * clients expose (follow host / no-op / activate / primary / secondary /
   * exclusive); see docs/DISPLAY_MODES.md. `headless` and `dual` are kept as
   * aliases of `exclusive` and `secondary` for existing configurations.
   */
  enum class mode_e {
    off,  ///< Display management disabled; upstream behaviour.
    follow_host,  ///< Use the host-side configuration, ignore client override.
    none,  ///< Keep the current layout untouched; capture a physical display.
    activate,  ///< Enable the target display for streaming, primary unchanged.
    primary,  ///< Enable the target display and make it primary, others stay on.
    secondary,  ///< Target display joins as a secondary screen next to the primary.
    exclusive,  ///< Only the target display stays on, all others are disabled.
    headless = exclusive,  ///< Alias of exclusive (virtual target takes over).
    dual = secondary  ///< Alias of secondary (virtual target as second screen).
  };

  /**
   * @brief How the virtual display resolution is chosen.
   */
  enum class resolution_policy_e {
    follow_client,  ///< Use the resolution requested by the streaming client.
    fixed  ///< Use the manually configured resolution.
  };

  /**
   * @brief How the virtual display refresh rate is chosen.
   */
  enum class refresh_policy_e {
    follow_client,  ///< Use the frame rate requested by the streaming client.
    fixed,  ///< Use the manually configured refresh rate.
    cap  ///< Follow the client but never exceed the configured maximum.
  };

  /**
   * @brief Where the virtual display sits relative to the physical displays in dual mode.
   */
  enum class position_e {
    right,  ///< Right of the physical desktop bounds.
    left,  ///< Left of the physical desktop bounds.
    above,  ///< Above the physical desktop bounds.
    below  ///< Below the physical desktop bounds.
  };

  /**
   * @brief Lifecycle state of the virtual display session.
   */
  enum class state_e {
    idle,  ///< No virtual display session.
    applying,  ///< A session is being created and the layout is being applied.
    active,  ///< Virtual display is live and capture may consume its PipeWire node.
    reverting  ///< The session is being torn down and the layout restored.
  };

  /**
   * @brief User configuration for the virtual display module.
   */
  struct config_t {
    mode_e mode = mode_e::off;  ///< Operating mode.
    resolution_policy_e resolution_policy = resolution_policy_e::follow_client;  ///< Resolution strategy.
    int fixed_width = 0;  ///< Fixed resolution width, used when the policy is fixed.
    int fixed_height = 0;  ///< Fixed resolution height, used when the policy is fixed.
    refresh_policy_e refresh_policy = refresh_policy_e::follow_client;  ///< Refresh-rate strategy.
    int fixed_refresh_hz = 0;  ///< Fixed refresh rate in Hz, used when the policy is fixed.
    int max_refresh_hz = 0;  ///< Refresh-rate cap in Hz, 0 means unlimited.
    double scale = 0.0;  ///< Logical monitor scale; 0 means auto (chosen from the mode width).
    position_e position = position_e::right;  ///< Placement in secondary mode.
    std::string target_connector;  ///< Target display connector; empty or "virtual" creates a virtual display.
    bool restore_on_disconnect = true;  ///< Restore the original layout when the client disconnects.
    std::chrono::milliseconds restore_delay {0};  ///< Delay before restoring, absorbs brief reconnects.
    bool watchdog = true;  ///< Whether the independent watchdog should guard the session.
  };

  /**
   * @brief Display parameters requested by a streaming client.
   */
  struct client_request_t {
    int width = 0;  ///< Requested frame width in pixels.
    int height = 0;  ///< Requested frame height in pixels.
    int fps = 0;  ///< Requested frame rate.
    std::string unique_id;  ///< Client identifier, for per-client profiles.
    std::string client_name;  ///< Friendly client name.
    std::optional<mode_e> requested_mode;  ///< Display mode requested by the client, if any.
    std::string requested_target;  ///< Target connector requested by the client, may be empty.
  };

  /**
   * @brief Concrete display mode the virtual monitor should run at.
   */
  struct display_mode_t {
    int width = 0;  ///< Mode width in pixels.
    int height = 0;  ///< Mode height in pixels.
    int refresh_mhz = 0;  ///< Refresh rate in millihertz, e.g. 60000 for 60 Hz.
  };

  /**
   * @brief One monitor in a persisted layout snapshot.
   *
   * The JSON form matches the watchdog snapshot format (see watchdog/), with
   * additional fields the watchdog ignores.
   */
  struct monitor_snapshot_t {
    std::string connector;  ///< Mutter connector name, e.g. "DP-1" or "Meta-0".
    bool enabled = false;  ///< Whether the monitor was part of a logical monitor.
    display_mode_t mode;  ///< Active mode when enabled.
    std::string mode_id;  ///< Mutter mode identifier, e.g. "1920x1080@60.000".
    int x = 0;  ///< Logical monitor x position.
    int y = 0;  ///< Logical monitor y position.
    double scale = 1.0;  ///< Logical monitor scale.
    bool primary = false;  ///< Whether this was the primary logical monitor.
    uint32_t transform = 0;  ///< Mutter transform value of the logical monitor.
  };

  /**
   * @brief Persisted display layout taken before a virtual display session.
   */
  struct layout_snapshot_t {
    int version = 1;  ///< Snapshot format version.
    std::string created_at;  ///< ISO 8601 creation time, informational only.
    std::vector<monitor_snapshot_t> monitors;  ///< Monitors present before the session.
    std::string virtual_connector;  ///< Connector created for the session, may be empty.
    mode_e mode = mode_e::off;  ///< Mode the session ran in.
  };

  /**
   * @brief Resolve the concrete display mode from configuration and client request.
   *
   * Pure function: applies the resolution and refresh policies, clamps the
   * result to sane bounds, and falls back to 1920x1080@60 when neither the
   * client nor the configuration provides usable values.
   *
   * @param config Virtual display configuration.
   * @param client Client-requested display parameters.
   * @return The mode the virtual monitor should be configured with.
   *
   * @examples
   * const auto mode {resolve_mode(config, client)};
   * @examples_end
   */
  [[nodiscard]] display_mode_t resolve_mode(const config_t &config, const client_request_t &client);

  /**
   * @brief Parse the virtual_display_scale configuration text.
   *
   * Accepts "auto" (returns 0, the auto sentinel) and fixed values in
   * [0.5, 3.0] such as "1.5". Unknown or out-of-range text falls back to
   * auto so a typo never leaves the desktop at an unusable scale.
   *
   * @param text Configuration text, case-insensitive for "auto".
   * @return Scale value, 0 for auto.
   *
   * @examples
   * const double scale {parse_scale("1.5")};
   * @examples_end
   */
  [[nodiscard]] double parse_scale(const std::string &text);

  /**
   * @brief Automatic logical scale for a virtual mode width.
   *
   * Widths up to 1920 stay at 1.0, wider modes step up so text remains
   * readable on HiDPI clients: >1920 uses 1.25, >=2560 uses 1.5 and
   * >=3840 uses 2.0.
   *
   * @param width Mode width in pixels.
   * @return Desired scale before snapping to supported values.
   *
   * @examples
   * const double scale {auto_scale_for_width(2560)};  // 1.5
   * @examples_end
   */
  [[nodiscard]] double auto_scale_for_width(int width);

  /**
   * @brief Resolve the effective logical scale for a session layout.
   *
   * A fixed configured scale wins; auto (0) derives the scale from the
   * mode width. The result is snapped to the nearest value in
   * `supported_scales` when that list is non-empty, because Mutter only
   * accepts scales the monitor mode advertises (on a 2560x1600 virtual
   * monitor "150%" is 1.5023..., not exactly 1.5; verified on Mutter 48).
   *
   * @param config Virtual display configuration.
   * @param width Mode width in pixels.
   * @param supported_scales Scales advertised for the target mode, may be empty.
   * @return Scale to pass to ApplyMonitorsConfig.
   *
   * @examples
   * const double scale {resolve_scale(config, 2560, {1.0, 1.25, 1.5023, 2.0})};
   * @examples_end
   */
  [[nodiscard]] double resolve_scale(const config_t &config, int width, const std::vector<double> &supported_scales);

  /**
   * @brief Pick an advertised mode id matching the desired dimensions.
   *
   * Dimensions must match exactly; refresh only breaks ties between modes
   * with the same dimensions. A virtual monitor advertises a single mode
   * at the compositor refresh (60 Hz on Mutter 48) regardless of the
   * client frame rate, so requiring the client's refresh (e.g. 30 fps)
   * to match would never find the mode and the session layout, including
   * the logical scale, would never apply.
   *
   * @param modes Advertised modes: id and dimensions.
   * @param desired Desired dimensions and refresh.
   * @return Best matching mode id, or empty when no mode has the desired dimensions.
   *
   * @examples
   * const auto id {pick_advertised_mode_id(modes, desired)};
   * @examples_end
   */
  [[nodiscard]] std::string pick_advertised_mode_id(const std::vector<std::pair<std::string, display_mode_t>> &modes, const display_mode_t &desired);

  /**
   * @brief Parse a display combination mode from configuration or launch text.
   *
   * Accepts the six canonical names (follow_host, none, activate, primary,
   * secondary, exclusive), the legacy aliases headless (= exclusive) and
   * dual (= secondary), off, and hyphenated spellings such as follow-host.
   *
   * @param text Mode text, case-insensitive.
   * @return Parsed mode, or nullopt when unknown.
   *
   * @examples
   * const auto mode {parse_mode("secondary")};
   * @examples_end
   */
  [[nodiscard]] std::optional<mode_e> parse_mode(const std::string &text);

  /**
   * @brief Canonical name of a display combination mode.
   * @param mode Mode to name.
   * @return Canonical text form, e.g. "exclusive" for headless.
   *
   * @examples
   * const auto *name {mode_name(mode_e::exclusive)};
   * @examples_end
   */
  [[nodiscard]] const char *mode_name(mode_e mode);

  /**
   * @brief Resolve which mode a session actually runs in.
   *
   * A client-requested mode wins over the host configuration, except
   * follow_host which explicitly defers to the host. A host configuration of
   * follow_host resolves to exclusive (the virtual display takes over),
   * matching the headless-first default this project ships for machines
   * without a physical monitor.
   *
   * @param config Host configuration, including any per-client profile.
   * @param client Client request, possibly carrying a requested mode.
   * @return Effective mode; never follow_host.
   *
   * @examples
   * const auto effective {resolve_effective_mode(config, client)};
   * @examples_end
   */
  [[nodiscard]] mode_e resolve_effective_mode(const config_t &config, const client_request_t &client);

  /**
   * @brief Whether a target connector name means "create a virtual display".
   * @param target_connector Configured or client-requested target.
   * @return True for empty, "virtual", and Mutter virtual connector names.
   *
   * @examples
   * const bool virtual_target {target_is_virtual(config.target_connector)};
   * @examples_end
   */
  [[nodiscard]] bool target_is_virtual(const std::string &target_connector);

  /**
   * @brief Serialize a layout snapshot to its JSON document form.
   * @param snapshot Snapshot to serialize.
   * @return JSON text compatible with the watchdog snapshot format.
   *
   * @examples
   * const auto json {serialize_snapshot(snapshot)};
   * @examples_end
   */
  [[nodiscard]] std::string serialize_snapshot(const layout_snapshot_t &snapshot);

  /**
   * @brief Parse and validate a layout snapshot JSON document.
   * @param text JSON text to parse.
   * @return The snapshot, or nullopt when the document is malformed or invalid.
   *
   * @examples
   * if (const auto snapshot {parse_snapshot(text)}; snapshot) {
   *   // restore from *snapshot
   * }
   * @examples_end
   */
  [[nodiscard]] std::optional<layout_snapshot_t> parse_snapshot(const std::string &text);

  /**
   * @brief Initialize the module and recover any layout left over from a previous run.
   *
   * If a state file exists, a previous session did not restore cleanly; the
   * snapshot is applied (or a safe layout when it no longer matches the
   * connected monitors) and the state file removed.
   *
   * @param state_filepath Path of the virtual display state file.
   * @param config Virtual display configuration.
   * @return True when initialization completed, including when there was nothing to recover.
   *
   * @examples
   * virtual_display::init(state_path, config);
   * @examples_end
   */
  bool init(const std::filesystem::path &state_filepath, const config_t &config);

  /**
   * @brief Create the virtual display for a streaming session, synchronously.
   *
   * Snapshots the current layout to the state file (fsynced before any layout
   * change), creates the Mutter virtual monitor, and applies the headless or
   * dual layout. On failure the original layout is restored and the caller
   * should fall back to capturing a physical display.
   *
   * @param config Virtual display configuration.
   * @param client Client-requested display parameters.
   * @param timeout Maximum time to wait for the PipeWire node and layout application.
   * @return True when the virtual display is active and its PipeWire node is available.
   *
   * @examples
   * if (!virtual_display::apply(config, client, std::chrono::seconds {10})) {
   *   // fall back to physical capture
   * }
   * @examples_end
   */
  bool apply(const config_t &config, const client_request_t &client, std::chrono::milliseconds timeout = std::chrono::seconds {10});

  /**
   * @brief Tear down the virtual display session and restore the original layout.
   * @return True when the layout was restored (or there was nothing to restore).
   *
   * @examples
   * virtual_display::revert();
   * @examples_end
   */
  bool revert();

  /**
   * @brief Current lifecycle state of the module.
   * @return The session state.
   */
  [[nodiscard]] state_e state();

  /**
   * @brief Whether a virtual display session is live and capture should use it.
   * @return True in the active state.
   */
  [[nodiscard]] bool is_active();

  /**
   * @brief PipeWire node id of the virtual display stream.
   * @return Node id, or nullopt when no session is active. Consumed by the
   *         vdisplay capture backend (see vdisplaygrab.cpp).
   */
  [[nodiscard]] std::optional<uint32_t> pipewire_node_id();

  /**
   * @brief Connector name of the virtual monitor, e.g. "Meta-0".
   * @return Connector name, or an empty string when no session is active.
   */
  [[nodiscard]] std::string virtual_connector();

  /**
   * @brief Mode the active virtual display runs at.
   * @return The resolved mode, zeroed when no session is active.
   */
  [[nodiscard]] display_mode_t active_mode();

  /**
   * @brief Logical position of the virtual monitor within the desktop.
   * @param x Receives the x position.
   * @param y Receives the y position.
   * @return True when a session is active and the position is known.
   */
  bool active_position(int &x, int &y);

  /**
   * @brief Whether Mutter RemoteDesktop input injection is live for this session.
   *
   * Input injection follows the route GNOME's own remote desktop stack
   * (gnome-remote-desktop, Selkies) uses for RecordVirtual streams: a
   * RemoteDesktop session bound to the ScreenCast session, with pointer and
   * keyboard events delivered through its Notify methods. That is the
   * mechanism Mutter designed for virtual monitors; uinput devices created
   * before the virtual output materializes may be bound to no output and
   * never move the pointer (measured on Mutter 48). When this returns
   * false, callers fall back to the uinput backend.
   *
   * @return True when a bound RemoteDesktop session is started.
   */
  [[nodiscard]] bool rd_input_available();

  /**
   * @brief Inject absolute pointer motion on the virtual stream.
   *
   * Mutter reads the Notify coordinates in stream pixels and divides by
   * the monitor scale itself, so logical coordinates are converted with
   * the applied scale before sending.
   *
   * @param x Stream-relative x coordinate in logical pixels.
   * @param y Stream-relative y coordinate in logical pixels.
   * @return True when the notification was sent.
   */
  bool rd_notify_pointer_absolute(double x, double y);

  /**
   * @brief Inject relative pointer motion.
   * @param delta_x Horizontal delta in logical pixels.
   * @param delta_y Vertical delta in logical pixels.
   * @return True when the notification was sent.
   */
  bool rd_notify_pointer_relative(double delta_x, double delta_y);

  /**
   * @brief Inject a pointer button press or release.
   * @param evdev_button Evdev button code, e.g. 272 for BTN_LEFT.
   * @param pressed True for press, false for release.
   * @return True when the notification was sent.
   */
  bool rd_notify_pointer_button(int evdev_button, bool pressed);

  /**
   * @brief Inject a discrete pointer axis step (scroll wheel).
   * @param axis Axis: 0 vertical, 1 horizontal.
   * @param steps Discrete steps; sign follows the evdev wheel convention.
   * @return True when the notification was sent.
   */
  bool rd_notify_pointer_axis_discrete(int axis, int steps);

  /**
   * @brief Inject a keyboard key by evdev keycode.
   * @param evdev_keycode Evdev key code, e.g. 30 for KEY_A.
   * @param pressed True for press, false for release.
   * @return True when the notification was sent.
   */
  bool rd_notify_keyboard_keycode(uint32_t evdev_keycode, bool pressed);

  /**
   * @brief Map a Windows virtual-key code to an evdev keycode.
   *
   * The mapping is the standard PC keyboard correspondence used by evdev
   * (KEY_* codes from linux/input-event-codes.h).
   *
   * @param vk Windows virtual-key code from the client packet.
   * @param extended Whether the client flagged an extended key.
   * @return Evdev keycode, or nullopt when unmapped.
   *
   * @examples
   * const auto code {evdev_keycode_from_vk(0x41, false)};  // KEY_A = 30
   * @examples_end
   */
  [[nodiscard]] std::optional<uint32_t> evdev_keycode_from_vk(uint16_t vk, bool extended);
}  // namespace virtual_display
