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
   * @brief Virtual display operating mode.
   */
  enum class mode_e {
    off,  ///< Virtual display disabled; upstream behaviour.
    headless,  ///< Virtual display takes over the desktop, physical displays are disabled.
    dual  ///< Virtual display is added next to the physical displays.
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
    double scale = 1.0;  ///< Logical monitor scale for the virtual display.
    position_e position = position_e::right;  ///< Placement in dual mode.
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
}  // namespace virtual_display
