/**
 * @file src/platform/linux/vdisplaygrab.cpp
 * @brief Definitions for virtual display grab (Sunshine MHome Edition).
 *
 * Capture backend for the GNOME virtual display: the virtual monitor is
 * created by the virtual_display module, which hands its PipeWire node id to
 * the shared pipewire.cpp consumer layer here. No Portal source selection is
 * involved, so no user interaction is needed (see docs/ARCHITECTURE.md 2.2).
 */
// standard includes
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// local includes
#include "pipewire.cpp"
#include "src/globals.h"
#include "virtual_display.h"

using namespace std::literals;

namespace vdisplay {
  /**
   * @brief PipeWire capture backend fed by the virtual display module's node.
   */
  class vdisplay_t: public pipewire::pipewire_display_t {
  public:
    /**
     * @brief Configure the stream from the active virtual display session.
     *
     * @param display_name Requested display name; ignored, the virtual
     *                     display is the only source this backend serves.
     * @param out_pipewire_fd Set to -1 to use the local PipeWire context.
     * @param out_pipewire_node Set to the virtual display's PipeWire node id.
     * @param out_pipewire_object_serial Unused; node ids are used directly.
     * @return 0 on success, -1 when no virtual display session is active.
     */
    int configure_stream(const std::string &display_name [[maybe_unused]], int &out_pipewire_fd, uint32_t &out_pipewire_node, uint64_t &out_pipewire_object_serial [[maybe_unused]]) override {
      const auto node = virtual_display::pipewire_node_id();
      if (!node) {
        BOOST_LOG(error) << "[vdisplay] No active virtual display session to capture"sv;
        return -1;
      }
      out_pipewire_fd = -1;
      out_pipewire_node = *node;
      // The virtual monitor's mode follows the negotiated stream size;
      // a size range would let Mutter settle on its 1280x720 default.
      this->pipewire.set_exact_size(true);
      const auto mode = virtual_display::active_mode();
      this->output_name = virtual_display::virtual_connector();
      if (this->output_name.empty()) {
        this->output_name = "Meta-0";
      }
      int x = 0;
      int y = 0;
      virtual_display::active_position(x, y);
      this->offset_x = x;
      this->offset_y = y;
      this->width = mode.width;
      this->height = mode.height;
      this->logical_width = 0;  // Let pipewire_display_t resolve logical size.
      this->logical_height = 0;
      BOOST_LOG(info) << "[vdisplay] Capturing virtual display node "sv << *node << " ("sv << this->output_name << " "sv << mode.width << "x"sv << mode.height << ")"sv;
      return 0;
    }

    /**
     * @brief Treat a dead stream as a session reset; the virtual display
     *        module owns session lifetime, not this backend.
     *
     * @param out_status Capture status selected when handled here.
     * @return False to use the default stream-dead handling.
     */
    bool check_stream_dead(platf::capture_e &out_status [[maybe_unused]]) override {
      return false;
    }
  };
}  // namespace vdisplay

namespace platf {
  /**
   * @brief Create a virtual-display capture backend.
   *
   * @param hwdevice_type Hardware device type requested for capture or encode.
   * @param display_name Display name; ignored by this backend.
   * @param config Configuration values to apply.
   * @return Display backend capturing the virtual monitor, or nullptr.
   */
  std::shared_ptr<display_t> vdisplay_display(mem_type_e hwdevice_type, const std::string &display_name, const video::config_t &config) {
    if (!pipewire::pipewire_display_t::init_pipewire_and_check_hwdevice_type(hwdevice_type)) {
      BOOST_LOG(error) << "[vdisplay] Could not initialize pipewire-based display with the given hw device type."sv;
      return nullptr;
    }
    auto display = std::make_shared<vdisplay::vdisplay_t>();
    if (display->init(hwdevice_type, display_name, config)) {
      return nullptr;
    }
    return display;
  }

  /**
   * @brief List capture targets offered by the virtual display backend.
   * @return The virtual connector name when a session is active, else empty.
   */
  std::vector<std::string> vdisplay_display_names() {
    if (!virtual_display::is_active()) {
      return {};
    }
    auto connector = virtual_display::virtual_connector();
    return {connector.empty() ? std::string {"Meta-0"} : connector};
  }
}  // namespace platf
