/**
 * @file src/platform/linux/virtual_display.cpp
 * @brief Definitions for the GNOME virtual display module (Sunshine MHome Edition).
 */
// header include
#include "virtual_display.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

// platform includes
#include <fcntl.h>
#include <gio/gio.h>
#include <unistd.h>

// local includes
#ifndef SUNSHINE_VDISPLAY_STANDALONE
  #include "src/logging.h"
#endif

using namespace std::literals;

namespace {
#ifdef SUNSHINE_VDISPLAY_STANDALONE
  /**
   * @brief Minimal log stream used when building the module standalone for tests.
   */
  struct vd_log_t {
    /**
     * @brief Write a newline when the temporary log object is destroyed.
     */
    ~vd_log_t() {
      std::fprintf(stderr, "\n");
    }

    /**
     * @brief Append a value to the log line.
     * @tparam T Value type.
     * @param value Value to append.
     * @return This log stream.
     */
    template<class T>
    vd_log_t &operator<<(const T &value) {
      std::ostringstream stream;
      stream << value;
      std::fprintf(stderr, "%s", stream.str().c_str());
      return *this;
    }
  };
  #define VD_LOG(level) vd_log_t {}
#else
  #define VD_LOG(level) BOOST_LOG(level)
#endif

  constexpr const char *SCREENCAST_NAME = "org.gnome.Mutter.ScreenCast";
  constexpr const char *SCREENCAST_PATH = "/org/gnome/Mutter/ScreenCast";
  constexpr const char *REMOTE_DESKTOP_NAME = "org.gnome.Mutter.RemoteDesktop";
  constexpr const char *REMOTE_DESKTOP_PATH = "/org/gnome/Mutter/RemoteDesktop";
  constexpr const char *DISPLAY_CONFIG_NAME = "org.gnome.Mutter.DisplayConfig";
  constexpr const char *DISPLAY_CONFIG_PATH = "/org/gnome/Mutter/DisplayConfig";

  /**
   * @brief RAII wrapper for GError.
   */
  struct gerror_t {
    GError *error = nullptr;  ///< Owned error, freed on destruction.

    /**
     * @brief Free the wrapped error.
     */
    ~gerror_t() {
      g_clear_error(&error);
    }

    /**
     * @brief Human-readable error message.
     * @return Message text, or "unknown error".
     */
    [[nodiscard]] std::string message() const {
      return error && error->message ? error->message : "unknown error";
    }
  };

  /**
   * @brief RAII wrapper for GVariant.
   */
  struct gvariant_t {
    GVariant *variant = nullptr;  ///< Owned variant, unreffed on destruction.

    /**
     * @brief Construct an empty wrapper.
     */
    gvariant_t() = default;

    /**
     * @brief Adopt a variant reference.
     * @param value Variant to own, may be nullptr.
     */
    explicit gvariant_t(GVariant *value):
        variant {value} {}

    gvariant_t(const gvariant_t &) = delete;
    gvariant_t &operator=(const gvariant_t &) = delete;

    /**
     * @brief Move-construct, taking ownership.
     * @param other Source wrapper.
     */
    gvariant_t(gvariant_t &&other) noexcept:
        variant {std::exchange(other.variant, nullptr)} {}

    /**
     * @brief Move-assign, taking ownership.
     * @param other Source wrapper.
     * @return This wrapper.
     */
    gvariant_t &operator=(gvariant_t &&other) noexcept {
      if (this != &other) {
        g_clear_pointer(&variant, g_variant_unref);
        variant = std::exchange(other.variant, nullptr);
      }
      return *this;
    }

    /**
     * @brief Unref the wrapped variant.
     */
    ~gvariant_t() {
      g_clear_pointer(&variant, g_variant_unref);
    }

    /**
     * @brief Whether a variant is held.
     * @return True when non-null.
     */
    [[nodiscard]] explicit operator bool() const {
      return variant != nullptr;
    }
  };

  /**
   * @brief Escape a string for inclusion in JSON output.
   * @param value Raw string.
   * @return Escaped string without surrounding quotes.
   */
  std::string json_escape(const std::string &value) {
    std::string out;
    for (const unsigned char c : value) {
      switch (c) {
        case '"':
          out += "\\\"";
          break;
        case '\\':
          out += "\\\\";
          break;
        case '\n':
          out += "\\n";
          break;
        case '\r':
          out += "\\r";
          break;
        case '\t':
          out += "\\t";
          break;
        default:
          if (c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
            out += buffer;
          } else {
            out += static_cast<char>(c);
          }
      }
    }
    return out;
  }

  /**
   * @brief Minimal JSON value used to parse layout snapshots.
   */
  struct json_value_t {
    /**
     * @brief JSON value kind.
     */
    enum class kind_e {
      null,
      boolean,
      number,
      string,
      array,
      object
    };

    kind_e kind = kind_e::null;  ///< Value kind.
    bool boolean = false;  ///< Boolean payload.
    double number = 0;  ///< Number payload.
    std::string string;  ///< String payload.
    std::vector<json_value_t> array;  ///< Array payload.
    std::map<std::string, json_value_t> object;  ///< Object payload.

    /**
     * @brief Look up an object member.
     * @param key Member name.
     * @return Pointer to the member, or nullptr.
     */
    [[nodiscard]] const json_value_t *find(const std::string &key) const {
      if (kind != kind_e::object) {
        return nullptr;
      }
      const auto it = object.find(key);
      return it == object.end() ? nullptr : &it->second;
    }
  };

  /**
   * @brief Recursive-descent JSON parser for snapshot documents.
   */
  class json_parser_t {
  public:
    /**
     * @brief Parse a complete JSON document.
     * @param text Document text.
     * @param out Receives the parsed value.
     * @return True when the whole document parsed cleanly.
     */
    static bool parse(const std::string &text, json_value_t &out) {
      json_parser_t parser {text};
      if (!parser.parse_value(out, 0)) {
        return false;
      }
      parser.skip_space();
      return parser.pos == parser.text.size();
    }

  private:
    /**
     * @brief Construct a parser over the given text.
     * @param input Document text, must outlive the parser.
     */
    explicit json_parser_t(const std::string &input):
        text {input} {}

    /**
     * @brief Skip JSON whitespace.
     */
    void skip_space() {
      while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) {
        ++pos;
      }
    }

    /**
     * @brief Consume an expected literal.
     * @param literal Literal text such as "true".
     * @return True when consumed.
     */
    bool consume(const char *literal) {
      const auto length = std::strlen(literal);
      if (text.compare(pos, length, literal) == 0) {
        pos += length;
        return true;
      }
      return false;
    }

    /**
     * @brief Parse a JSON string starting at the opening quote.
     * @param out Receives the decoded string.
     * @return True on success.
     */
    bool parse_string(std::string &out) {
      if (pos >= text.size() || text[pos] != '"') {
        return false;
      }
      ++pos;
      out.clear();
      while (pos < text.size()) {
        const char c = text[pos++];
        if (c == '"') {
          return true;
        }
        if (c != '\\') {
          out += c;
          continue;
        }
        if (pos >= text.size()) {
          return false;
        }
        switch (text[pos++]) {
          case '"':
            out += '"';
            break;
          case '\\':
            out += '\\';
            break;
          case '/':
            out += '/';
            break;
          case 'b':
            out += '\b';
            break;
          case 'f':
            out += '\f';
            break;
          case 'n':
            out += '\n';
            break;
          case 'r':
            out += '\r';
            break;
          case 't':
            out += '\t';
            break;
          case 'u': {
            if (pos + 4 > text.size()) {
              return false;
            }
            unsigned code = 0;
            for (int i = 0; i < 4; ++i) {
              const char h = text[pos++];
              code <<= 4;
              if (h >= '0' && h <= '9') {
                code += static_cast<unsigned>(h - '0');
              } else if (h >= 'a' && h <= 'f') {
                code += static_cast<unsigned>(h - 'a' + 10);
              } else if (h >= 'A' && h <= 'F') {
                code += static_cast<unsigned>(h - 'A' + 10);
              } else {
                return false;
              }
            }
            // Snapshot strings are connector names and timestamps (ASCII);
            // encode BMP code points as UTF-8 and reject lone surrogates.
            if (code >= 0xD800 && code <= 0xDFFF) {
              return false;
            }
            if (code < 0x80) {
              out += static_cast<char>(code);
            } else if (code < 0x800) {
              out += static_cast<char>(0xC0 | (code >> 6));
              out += static_cast<char>(0x80 | (code & 0x3F));
            } else {
              out += static_cast<char>(0xE0 | (code >> 12));
              out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
              out += static_cast<char>(0x80 | (code & 0x3F));
            }
            break;
          }
          default:
            return false;
        }
      }
      return false;
    }

    /**
     * @brief Parse any JSON value.
     * @param out Receives the value.
     * @param depth Current nesting depth, capped to reject pathological input.
     * @return True on success.
     */
    bool parse_value(json_value_t &out, int depth) {
      if (depth > 32) {
        return false;
      }
      skip_space();
      if (pos >= text.size()) {
        return false;
      }
      const char c = text[pos];
      if (c == '{') {
        ++pos;
        out.kind = json_value_t::kind_e::object;
        skip_space();
        if (pos < text.size() && text[pos] == '}') {
          ++pos;
          return true;
        }
        while (true) {
          skip_space();
          std::string key;
          if (!parse_string(key)) {
            return false;
          }
          skip_space();
          if (pos >= text.size() || text[pos] != ':') {
            return false;
          }
          ++pos;
          json_value_t member;
          if (!parse_value(member, depth + 1)) {
            return false;
          }
          out.object[std::move(key)] = std::move(member);
          skip_space();
          if (pos < text.size() && text[pos] == ',') {
            ++pos;
            continue;
          }
          if (pos < text.size() && text[pos] == '}') {
            ++pos;
            return true;
          }
          return false;
        }
      }
      if (c == '[') {
        ++pos;
        out.kind = json_value_t::kind_e::array;
        skip_space();
        if (pos < text.size() && text[pos] == ']') {
          ++pos;
          return true;
        }
        while (true) {
          json_value_t element;
          if (!parse_value(element, depth + 1)) {
            return false;
          }
          out.array.push_back(std::move(element));
          skip_space();
          if (pos < text.size() && text[pos] == ',') {
            ++pos;
            continue;
          }
          if (pos < text.size() && text[pos] == ']') {
            ++pos;
            return true;
          }
          return false;
        }
      }
      if (c == '"') {
        out.kind = json_value_t::kind_e::string;
        return parse_string(out.string);
      }
      if (consume("true")) {
        out.kind = json_value_t::kind_e::boolean;
        out.boolean = true;
        return true;
      }
      if (consume("false")) {
        out.kind = json_value_t::kind_e::boolean;
        out.boolean = false;
        return true;
      }
      if (consume("null")) {
        out.kind = json_value_t::kind_e::null;
        return true;
      }
      // Number: delegate the grammar to strtod but require full-token use.
      const char *begin = text.c_str() + pos;
      char *end = nullptr;
      errno = 0;
      const double value = std::strtod(begin, &end);
      if (end == begin || errno == ERANGE) {
        return false;
      }
      pos += static_cast<std::size_t>(end - begin);
      out.kind = json_value_t::kind_e::number;
      out.number = value;
      return true;
    }

    const std::string &text;  ///< Document being parsed.
    std::size_t pos = 0;  ///< Current parse offset.
  };

  /**
   * @brief Read a string member with a fallback.
   * @param object Object value.
   * @param key Member name.
   * @param fallback Value used when missing or not a string.
   * @return Member string or fallback.
   */
  std::string json_string(const json_value_t &object, const char *key, const std::string &fallback = {}) {
    const auto *member = object.find(key);
    return member && member->kind == json_value_t::kind_e::string ? member->string : fallback;
  }

  /**
   * @brief Read a numeric member with a fallback.
   * @param object Object value.
   * @param key Member name.
   * @param fallback Value used when missing or not a number.
   * @return Member number or fallback.
   */
  double json_number(const json_value_t &object, const char *key, double fallback = 0) {
    const auto *member = object.find(key);
    return member && member->kind == json_value_t::kind_e::number ? member->number : fallback;
  }

  /**
   * @brief Read a boolean member with a fallback.
   * @param object Object value.
   * @param key Member name.
   * @param fallback Value used when missing or not a boolean.
   * @return Member boolean or fallback.
   */
  bool json_bool(const json_value_t &object, const char *key, bool fallback = false) {
    const auto *member = object.find(key);
    return member && member->kind == json_value_t::kind_e::boolean ? member->boolean : fallback;
  }

  /**
   * @brief Current UTC time as an ISO 8601 string.
   * @return Timestamp text.
   */
  std::string iso_now() {
    const std::time_t now = std::time(nullptr);
    std::tm tm {};
    gmtime_r(&now, &tm);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buffer;
  }

  /**
   * @brief Write text to a file atomically and fsync before returning.
   * @param path Destination path.
   * @param text Content to write.
   * @return True on success.
   */
  bool write_file_fsync(const std::filesystem::path &path, const std::string &text) {
    const auto tmp_path = path.string() + ".tmp";
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
      VD_LOG(error) << "[vdisplay] Cannot open state file "sv << tmp_path << ": "sv << std::strerror(errno);
      return false;
    }
    const auto *data = text.data();
    std::size_t remaining = text.size();
    while (remaining > 0) {
      const ssize_t written = ::write(fd, data, remaining);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        VD_LOG(error) << "[vdisplay] Cannot write state file: "sv << std::strerror(errno);
        ::close(fd);
        return false;
      }
      data += written;
      remaining -= static_cast<std::size_t>(written);
    }
    if (::fsync(fd) != 0 || ::close(fd) != 0) {
      VD_LOG(error) << "[vdisplay] Cannot fsync state file: "sv << std::strerror(errno);
      return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
      VD_LOG(error) << "[vdisplay] Cannot rename state file: "sv << ec.message();
      return false;
    }
    const auto dir = path.has_parent_path() ? path.parent_path().string() : "."s;
    const int dir_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd >= 0) {
      ::fsync(dir_fd);
      ::close(dir_fd);
    }
    return true;
  }

  /**
   * @brief One monitor as reported by Mutter DisplayConfig.
   */
  struct mutter_monitor_t {
    std::string connector;  ///< Connector name.
    std::vector<std::pair<std::string, virtual_display::display_mode_t>> modes;  ///< Available modes: id and dimensions.
    std::map<std::string, std::vector<double>> mode_scales;  ///< Supported logical scales per mode id.
    std::string current_mode_id;  ///< Mode id flagged current, empty when inactive.
    std::string preferred_mode_id;  ///< Mode id flagged preferred.
  };

  /**
   * @brief One logical monitor as reported by Mutter DisplayConfig.
   */
  struct mutter_logical_t {
    int x = 0;  ///< Logical x position.
    int y = 0;  ///< Logical y position.
    double scale = 1.0;  ///< Logical scale.
    uint32_t transform = 0;  ///< Mutter transform value.
    bool primary = false;  ///< Primary flag.
    std::vector<std::pair<std::string, std::string>> monitors;  ///< Connector and mode id pairs.
  };

  /**
   * @brief Full DisplayConfig state.
   */
  struct display_state_t {
    uint32_t serial = 0;  ///< State serial required by ApplyMonitorsConfig.
    std::vector<mutter_monitor_t> monitors;  ///< Connected monitors.
    std::vector<mutter_logical_t> logicals;  ///< Active logical monitors.
  };

  /**
   * @brief Whether a connector name belongs to a Mutter virtual monitor.
   * @param connector Connector name.
   * @return True for virtual connectors such as "Meta-0".
   */
  bool is_virtual_connector(const std::string &connector) {
    return connector.starts_with("Meta-");
  }

  /**
   * @brief Shared module state, guarded by its mutex except where noted.
   */
  struct module_state_t {
    std::mutex mutex;  ///< Guards all fields below.
    virtual_display::state_e state = virtual_display::state_e::idle;  ///< Lifecycle state.
    std::filesystem::path state_filepath;  ///< Snapshot state file path.
    virtual_display::config_t config;  ///< Active configuration.
    virtual_display::mode_e effective_mode = virtual_display::mode_e::off;  ///< Resolved session mode.
    std::string target_connector;  ///< Target connector; empty means virtual.
    virtual_display::display_mode_t active_mode;  ///< Resolved virtual mode.
    int active_x = 0;  ///< Virtual logical x position.
    int active_y = 0;  ///< Virtual logical y position.
    std::string virtual_connector;  ///< Virtual connector name once known.
    std::optional<uint32_t> node_id;  ///< PipeWire node id of the virtual stream.
    GDBusConnection *connection = nullptr;  ///< Session bus connection, owned.
    std::string session_path;  ///< Mutter ScreenCast session object path.
    std::string stream_path;  ///< Mutter ScreenCast stream object path.
    std::string rd_session_path;  ///< Mutter RemoteDesktop session object path, empty when input injection is unavailable.
    std::atomic<bool> rd_input_live {false};  ///< RemoteDesktop session started; Notify injection may be used without the mutex.
    std::atomic<double> rd_last_abs_x {-1.0};  ///< Last absolute x sent, for coalescing duplicate packets.
    std::atomic<double> rd_last_abs_y {-1.0};  ///< Last absolute y sent, for coalescing duplicate packets.
    std::atomic<double> rd_stream_scale {1.0};  ///< Applied logical scale; Mutter absolute Notify takes stream pixels and divides by this itself.
    std::atomic<int> rd_diag_abs {0};  ///< Diagnostic budget for absolute Notify logging, reset per session.
    std::atomic<int> rd_diag_rel {0};  ///< Diagnostic budget for relative Notify logging, reset per session.
    std::atomic<int> rd_diag_button {0};  ///< Diagnostic budget for button Notify logging, reset per session.
    std::atomic<bool> layout_watcher_stop {false};  ///< Stops the deferred-layout watcher thread.
    std::thread layout_watcher;  ///< Applies the layout once the virtual monitor materializes.
  };

  /**
   * @brief Access the module singleton state.
   * @return Reference to the shared state.
   */
  module_state_t &module_state() {
    static module_state_t state;
    return state;
  }

  /**
   * @brief Get or create the session bus connection. Caller holds the mutex.
   * @return Connection or nullptr on failure.
   */
  GDBusConnection *bus_connection() {
    auto &state = module_state();
    if (state.connection) {
      return state.connection;
    }
    gerror_t gerror;
    state.connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &gerror.error);
    if (!state.connection) {
      VD_LOG(error) << "[vdisplay] Cannot connect to session bus: "sv << gerror.message();
    }
    return state.connection;
  }

  /**
   * @brief Synchronous D-Bus method call with a timeout.
   * @param bus_name Destination bus name.
   * @param object_path Object path.
   * @param interface_name Interface name.
   * @param method Method name.
   * @param parameters Parameters variant, consumed by the call.
   * @param timeout_ms Call timeout in milliseconds.
   * @return Reply variant, empty on failure (already logged).
   */
  gvariant_t dbus_call(const char *bus_name, const std::string &object_path, const char *interface_name, const char *method, GVariant *parameters, int timeout_ms) {
    auto *connection = bus_connection();
    if (!connection) {
      if (parameters) {
        g_variant_unref(parameters);
      }
      return {};
    }
    gerror_t gerror;
    GVariant *reply = g_dbus_connection_call_sync(connection, bus_name, object_path.c_str(), interface_name, method, parameters, nullptr, G_DBUS_CALL_FLAGS_NONE, timeout_ms, nullptr, &gerror.error);
    if (!reply) {
      VD_LOG(error) << "[vdisplay] D-Bus call "sv << interface_name << "."sv << method << " failed: "sv << gerror.message();
      return {};
    }
    return gvariant_t {reply};
  }

  /**
   * @brief Read the current Mutter display state. Caller holds the mutex.
   * @param timeout_ms Call timeout in milliseconds.
   * @return Parsed state, or nullopt on failure.
   */
  std::optional<display_state_t> get_display_state(int timeout_ms) {
    const auto reply = dbus_call(DISPLAY_CONFIG_NAME, DISPLAY_CONFIG_PATH, DISPLAY_CONFIG_NAME, "GetCurrentState", nullptr, timeout_ms);
    if (!reply) {
      return std::nullopt;
    }
    display_state_t state;
    GVariantIter *monitors_iter = nullptr;
    GVariantIter *logicals_iter = nullptr;
    GVariant *properties = nullptr;
    // GetCurrentState logical-monitor refs are monitor specs a(ssss), unlike
    // ApplyMonitorsConfig input refs a(ssa{sv}); verified on Mutter 48.
    if (!g_variant_is_of_type(reply.variant, G_VARIANT_TYPE("(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})"))) {
      VD_LOG(error) << "[vdisplay] Unexpected GetCurrentState reply type: "sv << g_variant_get_type_string(reply.variant);
      return std::nullopt;
    }
    // Property dictionaries are captured with @a{sv}: plain a{sv} in
    // g_variant_get yields a GVariantIter*, and unreffing that as a
    // GVariant corrupts the heap (observed as a serialiser assertion
    // crash on the first stream).
    g_variant_get(reply.variant, "(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})@a{sv})", &state.serial, &monitors_iter, &logicals_iter, &properties);
    if (properties) {
      g_variant_unref(properties);
    }
    if (!monitors_iter || !logicals_iter) {
      VD_LOG(error) << "[vdisplay] Unexpected GetCurrentState reply shape"sv;
      if (monitors_iter) {
        g_variant_iter_free(monitors_iter);
      }
      if (logicals_iter) {
        g_variant_iter_free(logicals_iter);
      }
      return std::nullopt;
    }

    GVariant *monitor_value = nullptr;
    while (g_variant_iter_next(monitors_iter, "@((ssss)a(siiddada{sv})a{sv})", &monitor_value)) {
      gvariant_t monitor {monitor_value};
      mutter_monitor_t parsed;
      const char *connector = nullptr;
      const char *vendor = nullptr;
      const char *product = nullptr;
      const char *serial = nullptr;
      GVariantIter *modes_iter = nullptr;
      GVariant *monitor_props = nullptr;
      g_variant_get(monitor.variant, "((ssss)a(siiddada{sv})@a{sv})", &connector, &vendor, &product, &serial, &modes_iter, &monitor_props);
      parsed.connector = connector ? connector : "";
      if (monitor_props) {
        g_variant_unref(monitor_props);
      }
      if (modes_iter) {
        GVariant *mode_value = nullptr;
        while (g_variant_iter_next(modes_iter, "@(siiddada{sv})", &mode_value)) {
          gvariant_t mode {mode_value};
          const char *mode_id = nullptr;
          int width = 0;
          int height = 0;
          double refresh = 0;
          double preferred_scale = 0;
          GVariantIter *scales_iter = nullptr;
          GVariant *mode_props = nullptr;
          g_variant_get(mode.variant, "(siiddad@a{sv})", &mode_id, &width, &height, &refresh, &preferred_scale, &scales_iter, &mode_props);
          std::vector<double> supported_scales;
          if (scales_iter) {
            double supported_scale = 0;
            while (g_variant_iter_next(scales_iter, "d", &supported_scale)) {
              if (supported_scale > 0) {
                supported_scales.push_back(supported_scale);
              }
            }
            g_variant_iter_free(scales_iter);
          }
          virtual_display::display_mode_t dimensions;
          dimensions.width = width;
          dimensions.height = height;
          dimensions.refresh_mhz = static_cast<int>(std::lround(refresh * 1000.0));
          const std::string id = mode_id ? mode_id : "";
          parsed.modes.emplace_back(id, dimensions);
          parsed.mode_scales[id] = std::move(supported_scales);
          if (mode_props) {
            gvariant_t props {mode_props};
            gboolean flag = FALSE;
            if (g_variant_lookup(props.variant, "is-current", "b", &flag) && flag) {
              parsed.current_mode_id = id;
            }
            flag = FALSE;
            if (g_variant_lookup(props.variant, "is-preferred", "b", &flag) && flag) {
              parsed.preferred_mode_id = id;
            }
          }
        }
        g_variant_iter_free(modes_iter);
      }
      state.monitors.push_back(std::move(parsed));
    }
    g_variant_iter_free(monitors_iter);

    GVariant *logical_value = nullptr;
    while (g_variant_iter_next(logicals_iter, "@(iiduba(ssss)a{sv})", &logical_value)) {
      gvariant_t logical {logical_value};
      mutter_logical_t parsed;
      gboolean primary = FALSE;
      GVariantIter *refs_iter = nullptr;
      GVariant *logical_props = nullptr;
      g_variant_get(logical.variant, "(iiduba(ssss)@a{sv})", &parsed.x, &parsed.y, &parsed.scale, &parsed.transform, &primary, &refs_iter, &logical_props);
      parsed.primary = primary != FALSE;
      if (logical_props) {
        g_variant_unref(logical_props);
      }
      if (refs_iter) {
        GVariant *ref_value = nullptr;
        while (g_variant_iter_next(refs_iter, "@(ssss)", &ref_value)) {
          gvariant_t ref {ref_value};
          const char *connector = nullptr;
          const char *vendor = nullptr;
          const char *product = nullptr;
          const char *serial = nullptr;
          g_variant_get(ref.variant, "(ssss)", &connector, &vendor, &product, &serial);
          // Refs carry no mode id; filled from is-current below.
          parsed.monitors.emplace_back(connector ? connector : "", "");
        }
        g_variant_iter_free(refs_iter);
      }
      state.logicals.push_back(std::move(parsed));
    }
    g_variant_iter_free(logicals_iter);
    for (auto &logical : state.logicals) {
      for (auto &[connector, mode_id] : logical.monitors) {
        for (const auto &monitor : state.monitors) {
          if (monitor.connector == connector) {
            mode_id = monitor.current_mode_id;
          }
        }
      }
    }
    return state;
  }

  /**
   * @brief Build a layout snapshot from a DisplayConfig state.
   * @param state Current display state.
   * @param mode Mode the session will run in.
   * @return Snapshot of the pre-session layout (virtual monitors excluded).
   */
  virtual_display::layout_snapshot_t snapshot_from_state(const display_state_t &state, virtual_display::mode_e mode) {
    virtual_display::layout_snapshot_t snapshot;
    snapshot.created_at = iso_now();
    snapshot.mode = mode;
    for (const auto &monitor : state.monitors) {
      if (is_virtual_connector(monitor.connector)) {
        continue;
      }
      virtual_display::monitor_snapshot_t entry;
      entry.connector = monitor.connector;
      entry.mode_id = monitor.current_mode_id;
      for (const auto &[id, dimensions] : monitor.modes) {
        if (id == monitor.current_mode_id) {
          entry.mode = dimensions;
        }
      }
      for (const auto &logical : state.logicals) {
        for (const auto &[connector, mode_id] : logical.monitors) {
          if (connector == monitor.connector) {
            entry.enabled = true;
            entry.x = logical.x;
            entry.y = logical.y;
            entry.scale = logical.scale;
            entry.primary = logical.primary;
            entry.transform = logical.transform;
            entry.mode_id = mode_id;
            for (const auto &[id, dimensions] : monitor.modes) {
              if (id == mode_id) {
                entry.mode = dimensions;
              }
            }
          }
        }
      }
      snapshot.monitors.push_back(std::move(entry));
    }
    return snapshot;
  }

  /**
   * @brief One logical monitor to send to ApplyMonitorsConfig.
   */
  struct logical_config_t {
    int x = 0;  ///< Logical x position.
    int y = 0;  ///< Logical y position.
    double scale = 1.0;  ///< Logical scale.
    uint32_t transform = 0;  ///< Mutter transform value.
    bool primary = false;  ///< Primary flag.
    std::vector<std::pair<std::string, std::string>> monitors;  ///< Connector and mode id pairs.
  };

  /**
   * @brief Apply a logical-monitor layout through DisplayConfig. Caller holds the mutex.
   * @param serial Serial from a fresh GetCurrentState.
   * @param logicals Logical monitors to apply; unlisted monitors are disabled.
   * @param timeout_ms Call timeout in milliseconds.
   * @return True when Mutter accepted the layout.
   */
  bool apply_layout(uint32_t serial, const std::vector<logical_config_t> &logicals, int timeout_ms) {
    GVariantBuilder logicals_builder;
    g_variant_builder_init(&logicals_builder, G_VARIANT_TYPE("a(iiduba(ssa{sv}))"));
    for (const auto &logical : logicals) {
      GVariantBuilder monitors_builder;
      g_variant_builder_init(&monitors_builder, G_VARIANT_TYPE("a(ssa{sv})"));
      for (const auto &[connector, mode_id] : logical.monitors) {
        GVariantBuilder props_builder;
        g_variant_builder_init(&props_builder, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&monitors_builder, "(ssa{sv})", connector.c_str(), mode_id.c_str(), &props_builder);
      }
      g_variant_builder_add(&logicals_builder, "(iiduba(ssa{sv}))", logical.x, logical.y, logical.scale, logical.transform, logical.primary ? TRUE : FALSE, &monitors_builder);
    }
    GVariantBuilder props_builder;
    g_variant_builder_init(&props_builder, G_VARIANT_TYPE("a{sv}"));
    // Method 1 = temporary: never persist a streaming layout into monitors.xml.
    auto *parameters = g_variant_new("(uua(iiduba(ssa{sv}))a{sv})", serial, 1u, &logicals_builder, &props_builder);
    return static_cast<bool>(dbus_call(DISPLAY_CONFIG_NAME, DISPLAY_CONFIG_PATH, DISPLAY_CONFIG_NAME, "ApplyMonitorsConfig", parameters, timeout_ms));
  }

  /**
   * @brief Pick the mode id on a monitor closest to the desired mode.
   * @param monitor Monitor with its available modes.
   * @param desired Desired dimensions and refresh.
   * @return Exact mode id when available; empty for virtual monitors whose
   *         negotiated mode has not appeared yet (Mutter rejects synthesized
   *         mode ids, verified on Mutter 48: the virtual monitor only
   *         advertises the mode matching the PipeWire stream size, so the
   *         caller must wait and retry); otherwise the closest advertised
   *         mode for physical monitors.
   */
  std::string pick_mode_id(const mutter_monitor_t &monitor, const virtual_display::display_mode_t &desired) {
    // Dimensions decide; refresh only breaks ties. The virtual monitor
    // advertises the compositor refresh (60 Hz) even when the client
    // streams at 30 fps, so a refresh-exact match would never apply.
    if (const auto exact = virtual_display::pick_advertised_mode_id(monitor.modes, desired); !exact.empty()) {
      return exact;
    }
    if (is_virtual_connector(monitor.connector)) {
      return {};
    }
    std::string best_id = monitor.preferred_mode_id;
    long best_score = -1;
    for (const auto &[id, dimensions] : monitor.modes) {
      const long score = std::labs(static_cast<long>(dimensions.width) - desired.width) + std::labs(static_cast<long>(dimensions.height) - desired.height);
      if (best_score < 0 || score < best_score) {
        best_score = score;
        best_id = id;
      }
    }
    return best_id;
  }

  /**
   * @brief Build the session layout for the effective display mode.
   *
   * Semantics per mode (docs/DISPLAY_MODES.md): exclusive keeps only the
   * target; primary enables the target as primary with others left on;
   * secondary arranges the target as a non-primary screen beside the
   * existing desktop; activate merely ensures the target is enabled,
   * preserving its position and primary flag when it already was.
   *
   * @param state Current display state including the target monitor.
   * @param target_connector Target connector name (virtual or physical).
   * @param config Module configuration (position and scale).
   * @param effective_mode Resolved mode, never off/follow_host/none.
   * @param mode Resolved target mode.
   * @param out_x Receives the target logical x position.
   * @param out_y Receives the target logical y position.
   * @param out_scale Receives the target logical scale being applied.
   * @return Logical monitors to apply.
   */
  std::vector<logical_config_t> build_session_layout(const display_state_t &state, const std::string &target_connector, const virtual_display::config_t &config, virtual_display::mode_e effective_mode, const virtual_display::display_mode_t &mode, int &out_x, int &out_y, double &out_scale) {
    std::string target_mode_id;
    std::vector<double> target_supported_scales;
    for (const auto &monitor : state.monitors) {
      if (monitor.connector == target_connector) {
        target_mode_id = pick_mode_id(monitor, mode);
        const auto scales_it = monitor.mode_scales.find(target_mode_id);
        if (scales_it != monitor.mode_scales.end()) {
          target_supported_scales = scales_it->second;
        }
      }
    }
    if (target_mode_id.empty()) {
      // Virtual monitor has not negotiated the desired mode yet; the
      // layout watcher retries until it appears (empty layout = not ready).
      return {};
    }
    // The virtual monitor is recreated every session, so a scale the user
    // picked in GNOME settings never survives; always apply the configured
    // (or auto-derived) scale here, snapped to what the mode advertises.
    const double effective_scale = virtual_display::resolve_scale(config, mode.width, target_supported_scales);

    if (effective_mode == virtual_display::mode_e::exclusive) {
      out_x = 0;
      out_y = 0;
      logical_config_t target;
      target.scale = effective_scale;
      out_scale = effective_scale;
      target.primary = true;
      target.monitors.emplace_back(target_connector, target_mode_id);
      return {target};
    }

    // Preserve every existing logical monitor that does not contain the
    // target; remember where the target sat and whether it was primary.
    std::vector<logical_config_t> logicals;
    int min_x = 0;
    int min_y = 0;
    int max_x = 0;
    int max_y = 0;
    bool have_bounds = false;
    bool target_was_enabled = false;
    bool target_was_primary = false;
    int target_old_x = 0;
    int target_old_y = 0;
    double target_old_scale = effective_scale;
    for (const auto &logical : state.logicals) {
      const bool has_target = std::any_of(logical.monitors.begin(), logical.monitors.end(), [&target_connector](const auto &ref) {
        return ref.first == target_connector;
      });
      if (has_target) {
        target_was_enabled = true;
        target_was_primary = logical.primary;
        target_old_x = logical.x;
        target_old_y = logical.y;
        target_old_scale = logical.scale;
        continue;
      }
      logical_config_t entry;
      entry.x = logical.x;
      entry.y = logical.y;
      entry.scale = logical.scale;
      entry.transform = logical.transform;
      entry.primary = logical.primary;
      entry.monitors = logical.monitors;
      logicals.push_back(entry);
      int width = 0;
      int height = 0;
      for (const auto &monitor : state.monitors) {
        if (!logical.monitors.empty() && monitor.connector == logical.monitors.front().first) {
          for (const auto &[id, dimensions] : monitor.modes) {
            if (id == logical.monitors.front().second) {
              width = static_cast<int>(dimensions.width / logical.scale);
              height = static_cast<int>(dimensions.height / logical.scale);
            }
          }
        }
      }
      if (!have_bounds) {
        min_x = logical.x;
        min_y = logical.y;
        max_x = logical.x + width;
        max_y = logical.y + height;
        have_bounds = true;
      } else {
        min_x = std::min(min_x, logical.x);
        min_y = std::min(min_y, logical.y);
        max_x = std::max(max_x, logical.x + width);
        max_y = std::max(max_y, logical.y + height);
      }
    }

    const int target_logical_width = static_cast<int>(mode.width / effective_scale);
    const int target_logical_height = static_cast<int>(mode.height / effective_scale);
    const auto beside_desktop = [&]() {
      switch (config.position) {
        case virtual_display::position_e::right:
          out_x = have_bounds ? max_x : 0;
          out_y = have_bounds ? min_y : 0;
          break;
        case virtual_display::position_e::left:
          out_x = have_bounds ? min_x - target_logical_width : 0;
          out_y = have_bounds ? min_y : 0;
          break;
        case virtual_display::position_e::above:
          out_x = have_bounds ? min_x : 0;
          out_y = have_bounds ? min_y - target_logical_height : 0;
          break;
        case virtual_display::position_e::below:
          out_x = have_bounds ? min_x : 0;
          out_y = have_bounds ? max_y : 0;
          break;
      }
    };

    logical_config_t target;
    target.scale = effective_scale;
    target.monitors.emplace_back(target_connector, target_mode_id);
    switch (effective_mode) {
      case virtual_display::mode_e::primary:
        for (auto &logical : logicals) {
          logical.primary = false;
        }
        target.primary = true;
        if (target_was_enabled) {
          out_x = target_old_x;
          out_y = target_old_y;
          // A virtual target was just recreated at Mutter's default scale;
          // only a physical target keeps its existing scale.
          target.scale = is_virtual_connector(target_connector) ? effective_scale : target_old_scale;
        } else {
          beside_desktop();
        }
        break;
      case virtual_display::mode_e::activate:
        // Ensure enabled only: keep position, scale, and primary flag as-is.
        target.primary = target_was_primary || logicals.empty();
        if (target_was_enabled) {
          out_x = target_old_x;
          out_y = target_old_y;
          target.scale = is_virtual_connector(target_connector) ? effective_scale : target_old_scale;
        } else {
          beside_desktop();
        }
        break;
      case virtual_display::mode_e::secondary:
      default:
        target.primary = logicals.empty();
        beside_desktop();
        break;
    }
    target.x = out_x;
    target.y = out_y;
    out_scale = target.scale;
    logicals.push_back(std::move(target));
    if (std::none_of(logicals.begin(), logicals.end(), [](const logical_config_t &logical) {
          return logical.primary;
        })) {
      logicals.front().primary = true;
    }
    return logicals;
  }

  /**
   * @brief Restore a layout from a snapshot, degrading to a safe layout when stale.
   *
   * Caller holds the mutex. Snapshot monitors that are no longer connected are
   * dropped; when no snapshot monitor survives, every connected physical
   * monitor is enabled side by side so the user is never left on a black screen.
   *
   * @param snapshot Layout to restore.
   * @param timeout_ms Per-call D-Bus timeout in milliseconds.
   * @return True when a layout was applied or no physical monitor exists.
   */
  bool restore_snapshot(const virtual_display::layout_snapshot_t &snapshot, int timeout_ms) {
    const auto state = get_display_state(timeout_ms);
    if (!state) {
      return false;
    }
    std::vector<logical_config_t> logicals;
    for (const auto &entry : snapshot.monitors) {
      if (!entry.enabled) {
        continue;
      }
      const auto monitor_it = std::find_if(state->monitors.begin(), state->monitors.end(), [&entry](const mutter_monitor_t &monitor) {
        return monitor.connector == entry.connector;
      });
      if (monitor_it == state->monitors.end()) {
        VD_LOG(warning) << "[vdisplay] Snapshot monitor "sv << entry.connector << " is no longer connected, skipping"sv;
        continue;
      }
      std::string mode_id = entry.mode_id;
      const bool mode_known = std::any_of(monitor_it->modes.begin(), monitor_it->modes.end(), [&mode_id](const auto &candidate) {
        return candidate.first == mode_id;
      });
      if (!mode_known) {
        mode_id = pick_mode_id(*monitor_it, entry.mode);
      }
      if (mode_id.empty()) {
        VD_LOG(warning) << "[vdisplay] Snapshot monitor "sv << entry.connector << " has no usable mode, skipping"sv;
        continue;
      }
      logical_config_t logical;
      logical.x = entry.x;
      logical.y = entry.y;
      logical.scale = entry.scale > 0 ? entry.scale : 1.0;
      logical.transform = entry.transform;
      logical.primary = entry.primary;
      logical.monitors.emplace_back(entry.connector, mode_id);
      logicals.push_back(std::move(logical));
    }
    if (logicals.empty()) {
      // Safe layout: enable every connected physical monitor side by side.
      int x = 0;
      for (const auto &monitor : state->monitors) {
        if (is_virtual_connector(monitor.connector)) {
          continue;
        }
        const std::string mode_id = !monitor.preferred_mode_id.empty() ? monitor.preferred_mode_id : (monitor.modes.empty() ? std::string {} : monitor.modes.front().first);
        int width = 1920;
        for (const auto &[id, dimensions] : monitor.modes) {
          if (id == mode_id) {
            width = dimensions.width;
          }
        }
        logical_config_t logical;
        logical.x = x;
        logical.primary = logicals.empty();
        logical.monitors.emplace_back(monitor.connector, mode_id);
        logicals.push_back(std::move(logical));
        x += width;
      }
      if (logicals.empty()) {
        VD_LOG(info) << "[vdisplay] No physical monitor connected, nothing to restore"sv;
        return true;
      }
      VD_LOG(warning) << "[vdisplay] Snapshot no longer matches connected monitors, applying safe layout"sv;
    }
    if (std::none_of(logicals.begin(), logicals.end(), [](const logical_config_t &logical) {
          return logical.primary;
        })) {
      logicals.front().primary = true;
    }
    return apply_layout(state->serial, logicals, timeout_ms);
  }

  /**
   * @brief Stop the Mutter ScreenCast session if one exists. Caller holds the mutex.
   */
  void stop_screencast_session() {
    auto &state = module_state();
    state.rd_input_live.store(false);
    if (!state.rd_session_path.empty()) {
      // Stopping the RemoteDesktop session also stops the bound ScreenCast
      // session; this is the teardown gnome-remote-desktop uses.
      dbus_call(REMOTE_DESKTOP_NAME, state.rd_session_path, "org.gnome.Mutter.RemoteDesktop.Session", "Stop", nullptr, 5000);
      state.rd_session_path.clear();
    }
    if (!state.session_path.empty()) {
      dbus_call(SCREENCAST_NAME, state.session_path, "org.gnome.Mutter.ScreenCast.Session", "Stop", nullptr, 5000);
      state.session_path.clear();
      state.stream_path.clear();
    }
    state.node_id.reset();
  }

  /**
   * @brief Send a no-reply Notify call to the RemoteDesktop session.
   *
   * Pointer packets arrive at up to the client frame rate; a synchronous
   * D-Bus round trip per packet would add latency and can stall the input
   * thread, so notifications are sent with NO_REPLY_EXPECTED and never
   * block. The session path and stream path are read under the mutex, the
   * send itself happens outside it.
   *
   * @param method Notify method name on the RemoteDesktop session.
   * @param parameters Parameters variant, consumed by the call.
   * @return True when the message was handed to the bus.
   */
  bool rd_notify(const char *method, GVariant *parameters) {
    auto &state = module_state();
    std::string rd_path;
    {
      std::lock_guard lock {state.mutex};
      if (!state.rd_input_live.load() || state.rd_session_path.empty()) {
        if (parameters) {
          g_variant_unref(parameters);
        }
        return false;
      }
      rd_path = state.rd_session_path;
    }
    auto *connection = bus_connection();
    if (!connection) {
      if (parameters) {
        g_variant_unref(parameters);
      }
      return false;
    }
    g_autoptr(GDBusMessage) message = g_dbus_message_new_method_call(REMOTE_DESKTOP_NAME, rd_path.c_str(), "org.gnome.Mutter.RemoteDesktop.Session", method);
    g_dbus_message_set_body(message, parameters);
    g_dbus_message_set_flags(message, G_DBUS_MESSAGE_FLAGS_NO_REPLY_EXPECTED);
    gerror_t gerror;
    const bool sent = g_dbus_connection_send_message(connection, message, G_DBUS_SEND_MESSAGE_FLAGS_NONE, nullptr, &gerror.error);
    if (!sent) {
      VD_LOG(warning) << "[vdisplay] RemoteDesktop "sv << method << " send failed: "sv << gerror.message();
    }
    return sent;
  }

  /**
   * @brief Apply the session layout once the virtual monitor is visible in DisplayConfig.
   *
   * The virtual monitor materializes only after a PipeWire consumer connects
   * (verified on the target machine), and its advertised mode follows the
   * negotiated stream size, so this runs from a watcher thread and polls
   * until the connector offers the desired mode and the layout applies, or
   * the deadline passes. A failed apply is retried: the mode list lags the
   * stream negotiation by a moment.
   *
   * @param deadline Stop polling after this time.
   */
  void layout_watcher_main(std::chrono::steady_clock::time_point deadline) {
    auto &state = module_state();
    while (!state.layout_watcher_stop.load() && std::chrono::steady_clock::now() < deadline) {
      {
        std::lock_guard lock {state.mutex};
        if (state.state != virtual_display::state_e::active) {
          return;
        }
        if (const auto display = get_display_state(5000)) {
          for (const auto &monitor : display->monitors) {
            if (is_virtual_connector(monitor.connector)) {
              int x = 0;
              int y = 0;
              double applied_scale = 1.0;
              const auto logicals = build_session_layout(*display, monitor.connector, state.config, state.effective_mode, state.active_mode, x, y, applied_scale);
              if (logicals.empty()) {
                continue;  // Desired mode not advertised yet; keep polling.
              }
              if (apply_layout(display->serial, logicals, 5000)) {
                state.virtual_connector = monitor.connector;
                state.active_x = x;
                state.active_y = y;
                state.rd_stream_scale.store(applied_scale);
                VD_LOG(info) << "[vdisplay] Virtual display "sv << monitor.connector << " active at "sv << state.active_mode.width << "x"sv << state.active_mode.height << "@"sv << (state.active_mode.refresh_mhz / 1000.0) << " position "sv << x << ","sv << y << " applied scale "sv << applied_scale;
                return;
              }
              VD_LOG(warning) << "[vdisplay] Failed to apply virtual display layout, retrying"sv;
            }
          }
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {250});
    }
    if (!state.layout_watcher_stop.load()) {
      VD_LOG(warning) << "[vdisplay] Virtual monitor did not appear in DisplayConfig before the deadline; capture continues on the PipeWire node"sv;
    }
  }

  /**
   * @brief Stop and join the layout watcher thread. Caller must not hold the mutex.
   */
  void stop_layout_watcher() {
    auto &state = module_state();
    state.layout_watcher_stop.store(true);
    if (state.layout_watcher.joinable()) {
      state.layout_watcher.join();
    }
  }
}  // namespace

namespace virtual_display {
  std::optional<mode_e> parse_mode(const std::string &text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (const char c : text) {
      if (c == '-' || c == ' ') {
        normalized += '_';
      } else {
        normalized += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
    }
    if (normalized == "off" || normalized == "disabled") {
      return mode_e::off;
    }
    if (normalized == "follow_host" || normalized == "host" || normalized == "follow") {
      return mode_e::follow_host;
    }
    if (normalized == "none" || normalized == "noop" || normalized == "no_op") {
      return mode_e::none;
    }
    if (normalized == "activate" || normalized == "enable") {
      return mode_e::activate;
    }
    if (normalized == "primary" || normalized == "main") {
      return mode_e::primary;
    }
    if (normalized == "secondary" || normalized == "dual" || normalized == "extend") {
      return mode_e::secondary;
    }
    if (normalized == "exclusive" || normalized == "headless" || normalized == "only") {
      return mode_e::exclusive;
    }
    return std::nullopt;
  }

  const char *mode_name(mode_e mode) {
    switch (mode) {
      case mode_e::off:
        return "off";
      case mode_e::follow_host:
        return "follow_host";
      case mode_e::none:
        return "none";
      case mode_e::activate:
        return "activate";
      case mode_e::primary:
        return "primary";
      case mode_e::secondary:
        return "secondary";
      case mode_e::exclusive:
        return "exclusive";
    }
    return "off";
  }

  mode_e resolve_effective_mode(const config_t &config, const client_request_t &client) {
    if (client.requested_mode && *client.requested_mode != mode_e::follow_host) {
      return *client.requested_mode;
    }
    if (config.mode == mode_e::follow_host) {
      return mode_e::exclusive;
    }
    return config.mode;
  }

  bool target_is_virtual(const std::string &target_connector) {
    return target_connector.empty() || target_connector == "virtual" || target_connector.starts_with("Meta-");
  }

  display_mode_t resolve_mode(const config_t &config, const client_request_t &client) {
    display_mode_t mode;
    if (config.resolution_policy == resolution_policy_e::fixed && config.fixed_width > 0 && config.fixed_height > 0) {
      mode.width = config.fixed_width;
      mode.height = config.fixed_height;
    } else {
      mode.width = client.width;
      mode.height = client.height;
    }
    if (mode.width <= 0 || mode.height <= 0) {
      mode.width = 1920;
      mode.height = 1080;
    }
    // Encoders want even dimensions; Mutter modes are even too.
    mode.width = std::clamp(mode.width, 320, 7680) & ~1;
    mode.height = std::clamp(mode.height, 240, 4320) & ~1;

    int refresh_hz = client.fps;
    switch (config.refresh_policy) {
      case refresh_policy_e::fixed:
        if (config.fixed_refresh_hz > 0) {
          refresh_hz = config.fixed_refresh_hz;
        }
        break;
      case refresh_policy_e::cap:
        if (config.max_refresh_hz > 0 && refresh_hz > config.max_refresh_hz) {
          refresh_hz = config.max_refresh_hz;
        }
        break;
      case refresh_policy_e::follow_client:
        if (config.max_refresh_hz > 0 && refresh_hz > config.max_refresh_hz) {
          refresh_hz = config.max_refresh_hz;
        }
        break;
    }
    if (refresh_hz <= 0) {
      refresh_hz = 60;
    }
    refresh_hz = std::clamp(refresh_hz, 24, 240);
    mode.refresh_mhz = refresh_hz * 1000;
    return mode;
  }

  double parse_scale(const std::string &text) {
    std::string lowered;
    lowered.reserve(text.size());
    for (const char c : text) {
      if (!std::isspace(static_cast<unsigned char>(c))) {
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      }
    }
    if (lowered.empty() || lowered == "auto") {
      return 0.0;
    }
    try {
      std::size_t consumed = 0;
      const double value = std::stod(lowered, &consumed);
      if (consumed == lowered.size() && value >= 0.5 && value <= 3.0) {
        return value;
      }
    } catch (const std::exception &) {
      // Fall through to auto.
    }
    return 0.0;
  }

  double auto_scale_for_width(int width) {
    if (width >= 3840) {
      return 2.0;
    }
    if (width >= 2560) {
      return 1.5;
    }
    if (width > 1920) {
      return 1.25;
    }
    return 1.0;
  }

  double resolve_scale(const config_t &config, int width, const std::vector<double> &supported_scales) {
    const double desired = config.scale > 0 ? config.scale : auto_scale_for_width(width);
    double best = desired;
    double best_distance = -1;
    for (const double supported : supported_scales) {
      if (supported <= 0) {
        continue;
      }
      const double distance = std::abs(supported - desired);
      if (best_distance < 0 || distance < best_distance) {
        best_distance = distance;
        best = supported;
      }
    }
    return best;
  }

  std::string pick_advertised_mode_id(const std::vector<std::pair<std::string, display_mode_t>> &modes, const display_mode_t &desired) {
    std::string best_id;
    long best_refresh_distance = -1;
    for (const auto &[id, dimensions] : modes) {
      if (dimensions.width != desired.width || dimensions.height != desired.height) {
        continue;
      }
      const long distance = std::labs(static_cast<long>(dimensions.refresh_mhz) - desired.refresh_mhz);
      if (best_refresh_distance < 0 || distance < best_refresh_distance) {
        best_refresh_distance = distance;
        best_id = id;
      }
    }
    return best_id;
  }

  std::string serialize_snapshot(const layout_snapshot_t &snapshot) {
    std::ostringstream out;
    out << "{\n";
    out << "  \"version\": " << snapshot.version << ",\n";
    out << "  \"created_at\": \"" << json_escape(snapshot.created_at) << "\",\n";
    out << "  \"mode\": \"" << virtual_display::mode_name(snapshot.mode) << "\",\n";
    out << "  \"virtual_connector\": \"" << json_escape(snapshot.virtual_connector) << "\",\n";
    out << "  \"monitors\": [";
    bool first = true;
    for (const auto &monitor : snapshot.monitors) {
      out << (first ? "\n" : ",\n");
      first = false;
      out << "    {\"connector\": \"" << json_escape(monitor.connector) << "\", "
          << "\"enabled\": " << (monitor.enabled ? "true" : "false") << ", "
          << "\"width\": " << monitor.mode.width << ", "
          << "\"height\": " << monitor.mode.height << ", "
          << "\"refresh_mhz\": " << monitor.mode.refresh_mhz << ", "
          << "\"mode_id\": \"" << json_escape(monitor.mode_id) << "\", "
          << "\"x\": " << monitor.x << ", "
          << "\"y\": " << monitor.y << ", "
          << "\"scale\": " << monitor.scale << ", "
          << "\"primary\": " << (monitor.primary ? "true" : "false") << ", "
          << "\"transform\": " << monitor.transform << "}";
    }
    out << (snapshot.monitors.empty() ? "]\n" : "\n  ]\n");
    out << "}\n";
    return out.str();
  }

  std::optional<layout_snapshot_t> parse_snapshot(const std::string &text) {
    json_value_t root;
    if (!json_parser_t::parse(text, root) || root.kind != json_value_t::kind_e::object) {
      return std::nullopt;
    }
    layout_snapshot_t snapshot;
    snapshot.version = static_cast<int>(json_number(root, "version", 0));
    if (snapshot.version != 1) {
      return std::nullopt;
    }
    snapshot.created_at = json_string(root, "created_at");
    snapshot.virtual_connector = json_string(root, "virtual_connector");
    const auto parsed_mode = parse_mode(json_string(root, "mode", "off"));
    if (!parsed_mode) {
      return std::nullopt;
    }
    snapshot.mode = *parsed_mode;
    const auto *monitors = root.find("monitors");
    if (!monitors || monitors->kind != json_value_t::kind_e::array) {
      return std::nullopt;
    }
    for (const auto &entry : monitors->array) {
      if (entry.kind != json_value_t::kind_e::object) {
        return std::nullopt;
      }
      monitor_snapshot_t monitor;
      monitor.connector = json_string(entry, "connector");
      if (monitor.connector.empty()) {
        return std::nullopt;
      }
      if (std::any_of(snapshot.monitors.begin(), snapshot.monitors.end(), [&monitor](const monitor_snapshot_t &existing) {
            return existing.connector == monitor.connector;
          })) {
        return std::nullopt;
      }
      monitor.enabled = json_bool(entry, "enabled");
      // Accept both this module's flat fields and the watchdog's nested mode object.
      if (const auto *nested = entry.find("mode"); nested && nested->kind == json_value_t::kind_e::object) {
        monitor.mode.width = static_cast<int>(json_number(*nested, "width"));
        monitor.mode.height = static_cast<int>(json_number(*nested, "height"));
        monitor.mode.refresh_mhz = static_cast<int>(json_number(*nested, "refresh_mhz"));
      } else {
        monitor.mode.width = static_cast<int>(json_number(entry, "width"));
        monitor.mode.height = static_cast<int>(json_number(entry, "height"));
        monitor.mode.refresh_mhz = static_cast<int>(json_number(entry, "refresh_mhz"));
      }
      if (monitor.enabled && (monitor.mode.width <= 0 || monitor.mode.height <= 0)) {
        return std::nullopt;
      }
      monitor.mode_id = json_string(entry, "mode_id");
      monitor.x = static_cast<int>(json_number(entry, "x"));
      monitor.y = static_cast<int>(json_number(entry, "y"));
      monitor.scale = json_number(entry, "scale", 1.0);
      if (monitor.scale <= 0) {
        monitor.scale = 1.0;
      }
      monitor.primary = json_bool(entry, "primary");
      monitor.transform = static_cast<uint32_t>(json_number(entry, "transform"));
      snapshot.monitors.push_back(std::move(monitor));
    }
    return snapshot;
  }

  bool init(const std::filesystem::path &state_filepath, const config_t &config) {
    auto &state = module_state();
    std::lock_guard lock {state.mutex};
    state.state_filepath = state_filepath;
    state.config = config;
    std::error_code ec;
    if (!std::filesystem::exists(state_filepath, ec)) {
      return true;
    }
    VD_LOG(warning) << "[vdisplay] Found leftover virtual display state, recovering layout"sv;
    std::ifstream input {state_filepath};
    const std::string text {std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {}};
    const auto snapshot = parse_snapshot(text);
    bool recovered = false;
    if (snapshot) {
      recovered = restore_snapshot(*snapshot, 5000);
    } else {
      VD_LOG(error) << "[vdisplay] Leftover state file is unreadable, applying safe layout"sv;
      recovered = restore_snapshot(layout_snapshot_t {}, 5000);
    }
    if (recovered) {
      std::filesystem::remove(state_filepath, ec);
    }
    return recovered;
  }

  bool apply(const config_t &config, const client_request_t &client, std::chrono::milliseconds timeout) {
    const auto effective_mode = resolve_effective_mode(config, client);
    if (effective_mode == mode_e::off) {
      VD_LOG(info) << "[vdisplay] Display mode off: layout untouched"sv;
      return true;
    }
    if (effective_mode == mode_e::none) {
      // No-op mode: keep the current layout, capture a physical display.
      VD_LOG(info) << "[vdisplay] Display mode none: layout untouched"sv;
      return true;
    }
    const std::string target_connector = !client.requested_target.empty() ? client.requested_target : config.target_connector;
    const bool virtual_target = target_is_virtual(target_connector);
    auto &state = module_state();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const auto remaining_ms = [&deadline]() {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      return static_cast<int>(std::max<long long>(remaining, 1));
    };

    {
      std::lock_guard lock {state.mutex};
      if (state.state == state_e::active) {
        VD_LOG(info) << "[vdisplay] Virtual display already active, reusing session"sv;
        return true;
      }
      if (state.state != state_e::idle) {
        VD_LOG(error) << "[vdisplay] Cannot apply while state is not idle"sv;
        return false;
      }
      state.state = state_e::applying;
      state.config = config;
      state.effective_mode = effective_mode;
      state.target_connector = target_connector;
      state.active_mode = resolve_mode(config, client);
    }

    // Caller holds state.mutex at every fail() call site.
    const auto fail = [&state](const char *reason) {
      VD_LOG(error) << "[vdisplay] Apply failed: "sv << reason << ", restoring original layout"sv;
      stop_screencast_session();
      std::ifstream input {state.state_filepath};
      if (input) {
        const std::string text {std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {}};
        if (const auto snapshot = parse_snapshot(text)) {
          restore_snapshot(*snapshot, 5000);
        }
        std::error_code ec;
        std::filesystem::remove(state.state_filepath, ec);
      }
      state.state = state_e::idle;
      return false;
    };

    // 1. Snapshot the current layout and persist it before changing anything.
    layout_snapshot_t snapshot;
    {
      std::lock_guard lock {state.mutex};
      const auto display = get_display_state(remaining_ms());
      if (!display) {
        state.state = state_e::idle;
        VD_LOG(error) << "[vdisplay] Cannot read current display state (is this a GNOME Wayland session?)"sv;
        return false;
      }
      snapshot = snapshot_from_state(*display, effective_mode);
      if (!write_file_fsync(state.state_filepath, serialize_snapshot(snapshot))) {
        state.state = state_e::idle;
        return false;
      }
    }

    // 1b. Physical target: no virtual monitor to create; arrange the
    //     existing connector synchronously and let the normal capture
    //     backends pick it up (primary/exclusive make it the main screen).
    if (!virtual_target) {
      std::lock_guard lock {state.mutex};
      const auto display = get_display_state(remaining_ms());
      if (!display) {
        return fail("DisplayConfig unavailable for physical target");
      }
      const bool known = std::any_of(display->monitors.begin(), display->monitors.end(), [&target_connector](const mutter_monitor_t &monitor) {
        return monitor.connector == target_connector;
      });
      if (!known) {
        return fail("target connector not connected");
      }
      int x = 0;
      int y = 0;
      double applied_scale = 1.0;
      const auto logicals = build_session_layout(*display, target_connector, config, effective_mode, state.active_mode, x, y, applied_scale);
      if (logicals.empty() || !apply_layout(display->serial, logicals, remaining_ms())) {
        return fail("ApplyMonitorsConfig for physical target");
      }
      state.virtual_connector = target_connector;
      state.active_x = x;
      state.active_y = y;
      state.state = state_e::active;
      VD_LOG(info) << "[vdisplay] Physical display "sv << target_connector << " arranged, mode "sv << mode_name(effective_mode);
      return true;
    }

    // 2. Create the Mutter RemoteDesktop session first and bind the
    //    ScreenCast session to it, the way gnome-remote-desktop does:
    //    RemoteDesktop.CreateSession, read its SessionId, pass it as
    //    remote-desktop-session-id to ScreenCast.CreateSession, then start
    //    only the RemoteDesktop session. Input then arrives through the
    //    RemoteDesktop Notify methods, which Mutter designed for
    //    RecordVirtual streams. When RemoteDesktop is unavailable the
    //    session degrades to capture-only and input falls back to uinput.
    std::string session_path;
    std::string stream_path;
    {
      std::lock_guard lock {state.mutex};
      std::string rd_session_id;
      // Introspection probe: only bind when the interface is present.
      if (const auto probe = dbus_call(REMOTE_DESKTOP_NAME, REMOTE_DESKTOP_PATH, "org.freedesktop.DBus.Introspectable", "Introspect", nullptr, remaining_ms()); probe) {
        if (const auto rd_reply = dbus_call(REMOTE_DESKTOP_NAME, REMOTE_DESKTOP_PATH, REMOTE_DESKTOP_NAME, "CreateSession", nullptr, remaining_ms()); rd_reply) {
          const char *rd_path = nullptr;
          g_variant_get(rd_reply.variant, "(o)", &rd_path);
          state.rd_session_path = rd_path ? rd_path : "";
          if (!state.rd_session_path.empty()) {
            if (const auto id_reply = dbus_call(REMOTE_DESKTOP_NAME, state.rd_session_path, "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", "org.gnome.Mutter.RemoteDesktop.Session", "SessionId"), remaining_ms()); id_reply) {
              GVariant *id_value = nullptr;
              g_variant_get(id_reply.variant, "(v)", &id_value);
              if (id_value) {
                rd_session_id = g_variant_get_string(id_value, nullptr);
                g_variant_unref(id_value);
              }
            }
          }
          if (rd_session_id.empty()) {
            VD_LOG(warning) << "[vdisplay] RemoteDesktop session has no SessionId; input falls back to uinput"sv;
            dbus_call(REMOTE_DESKTOP_NAME, state.rd_session_path, "org.gnome.Mutter.RemoteDesktop.Session", "Stop", nullptr, 5000);
            state.rd_session_path.clear();
          } else {
            VD_LOG(info) << "[vdisplay] RemoteDesktop session bound for input injection"sv;
          }
        } else {
          VD_LOG(warning) << "[vdisplay] RemoteDesktop CreateSession failed; input falls back to uinput"sv;
        }
      } else {
        VD_LOG(warning) << "[vdisplay] RemoteDesktop interface unavailable; input falls back to uinput"sv;
      }
      GVariantBuilder props_builder;
      g_variant_builder_init(&props_builder, G_VARIANT_TYPE("a{sv}"));
      if (!rd_session_id.empty()) {
        g_variant_builder_add(&props_builder, "{sv}", "remote-desktop-session-id", g_variant_new_string(rd_session_id.c_str()));
      }
      const auto reply = dbus_call(SCREENCAST_NAME, SCREENCAST_PATH, SCREENCAST_NAME, "CreateSession", g_variant_new("(a{sv})", &props_builder), remaining_ms());
      if (!reply) {
        // A locked GNOME session inhibits ScreenCast creation; surface it
        // clearly instead of silently changing lock settings (see ARCHITECTURE risk 3).
        VD_LOG(error) << "[vdisplay] CreateSession failed; a locked GNOME session inhibits virtual displays"sv;
        return fail("CreateSession");
      }
      const char *path = nullptr;
      g_variant_get(reply.variant, "(o)", &path);
      session_path = path ? path : "";
      state.session_path = session_path;

      GVariantBuilder virtual_props;
      g_variant_builder_init(&virtual_props, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&virtual_props, "{sv}", "cursor-mode", g_variant_new_uint32(1));
      g_variant_builder_add(&virtual_props, "{sv}", "is-platform", g_variant_new_boolean(TRUE));
      const auto stream_reply = dbus_call(SCREENCAST_NAME, session_path, "org.gnome.Mutter.ScreenCast.Session", "RecordVirtual", g_variant_new("(a{sv})", &virtual_props), remaining_ms());
      if (!stream_reply) {
        return fail("RecordVirtual");
      }
      const char *stream = nullptr;
      g_variant_get(stream_reply.variant, "(o)", &stream);
      stream_path = stream ? stream : "";
      state.stream_path = stream_path;
    }

    // 3. Subscribe to PipeWireStreamAdded, then start and wait for the node id.
    std::optional<uint32_t> node_id;
    {
      std::lock_guard lock {state.mutex};
      auto *connection = bus_connection();
      if (!connection) {
        return fail("no session bus");
      }
      struct signal_context_t {
        std::optional<uint32_t> *node_id;  ///< Receives the node id from the signal.
      } context {&node_id};
      const guint subscription = g_dbus_connection_signal_subscribe(
        connection,
        SCREENCAST_NAME,
        "org.gnome.Mutter.ScreenCast.Stream",
        "PipeWireStreamAdded",
        stream_path.c_str(),
        nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *, GVariant *parameters, gpointer user_data) {
          auto *ctx = static_cast<signal_context_t *>(user_data);
          guint32 node = 0;
          g_variant_get(parameters, "(u)", &node);
          *ctx->node_id = node;
        },
        &context,
        nullptr
      );
      // Start only the RemoteDesktop session when bound: it starts the
      // bound ScreenCast session itself (verified on Mutter 48, the
      // PipeWireStreamAdded signal arrives the same way). Starting both
      // is an error.
      const bool rd_bound = !state.rd_session_path.empty();
      const auto started = rd_bound ?
                             dbus_call(REMOTE_DESKTOP_NAME, state.rd_session_path, "org.gnome.Mutter.RemoteDesktop.Session", "Start", nullptr, remaining_ms()) :
                             dbus_call(SCREENCAST_NAME, session_path, "org.gnome.Mutter.ScreenCast.Session", "Start", nullptr, remaining_ms());
      if (!started) {
        g_dbus_connection_signal_unsubscribe(connection, subscription);
        return fail("Start");
      }
      if (rd_bound) {
        state.rd_input_live.store(true);
        state.rd_last_abs_x.store(-1.0);
        state.rd_last_abs_y.store(-1.0);
        state.rd_stream_scale.store(1.0);
        state.rd_diag_abs.store(0);
        state.rd_diag_rel.store(0);
        state.rd_diag_button.store(0);
      }
      auto *main_context = g_main_context_default();
      while (!node_id && std::chrono::steady_clock::now() < deadline) {
        g_main_context_iteration(main_context, FALSE);
        std::this_thread::sleep_for(std::chrono::milliseconds {10});
      }
      g_dbus_connection_signal_unsubscribe(connection, subscription);
      if (!node_id) {
        return fail("PipeWireStreamAdded timeout");
      }
      state.node_id = node_id;
      state.state = state_e::active;
    }

    VD_LOG(info) << "[vdisplay] Virtual display session started, PipeWire node "sv << *node_id << ", mode "sv << mode_name(effective_mode);
    if (config.watchdog) {
      // TODO(mhome): launch the independent watchdog (watchdog/) with the state
      // file and a restore command once the restore entry point is wired into
      // the main binary; the snapshot file already carries everything it needs.
      VD_LOG(info) << "[vdisplay] Watchdog requested; snapshot persisted at "sv << state.state_filepath.string();
    }

    // 4. Apply the layout once the virtual monitor materializes in
    //    DisplayConfig (it appears after the capture consumer connects).
    stop_layout_watcher();
    state.layout_watcher_stop.store(false);
    state.layout_watcher = std::thread {layout_watcher_main, std::chrono::steady_clock::now() + std::chrono::seconds {15}};
    return true;
  }

  bool revert() {
    auto &state = module_state();
    {
      std::lock_guard lock {state.mutex};
      if (state.state == state_e::idle) {
        return true;
      }
      state.state = state_e::reverting;
    }
    stop_layout_watcher();
    bool restored = true;
    {
      std::lock_guard lock {state.mutex};
      stop_screencast_session();
      std::ifstream input {state.state_filepath};
      if (input) {
        const std::string text {std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {}};
        if (const auto snapshot = parse_snapshot(text)) {
          restored = restore_snapshot(*snapshot, 5000);
        } else {
          VD_LOG(error) << "[vdisplay] State file unreadable during revert, applying safe layout"sv;
          restored = restore_snapshot(layout_snapshot_t {}, 5000);
        }
        if (restored) {
          std::error_code ec;
          std::filesystem::remove(state.state_filepath, ec);
        }
      }
      state.virtual_connector.clear();
      state.target_connector.clear();
      state.effective_mode = mode_e::off;
      state.active_mode = {};
      state.state = state_e::idle;
    }
    VD_LOG(info) << "[vdisplay] Virtual display reverted, layout restored: "sv << (restored ? "yes"sv : "no"sv);
    return restored;
  }

  state_e state() {
    auto &module = module_state();
    std::lock_guard lock {module.mutex};
    return module.state;
  }

  bool is_active() {
    return state() == state_e::active;
  }

  std::optional<uint32_t> pipewire_node_id() {
    auto &module = module_state();
    std::lock_guard lock {module.mutex};
    return module.state == state_e::active ? module.node_id : std::nullopt;
  }

  std::string virtual_connector() {
    auto &module = module_state();
    std::lock_guard lock {module.mutex};
    return module.virtual_connector;
  }

  display_mode_t active_mode() {
    auto &module = module_state();
    std::lock_guard lock {module.mutex};
    return module.active_mode;
  }

  bool active_position(int &x, int &y) {
    auto &module = module_state();
    std::lock_guard lock {module.mutex};
    if (module.state != state_e::active) {
      return false;
    }
    x = module.active_x;
    y = module.active_y;
    return true;
  }

  bool rd_input_available() {
    return module_state().rd_input_live.load();
  }

  bool rd_notify_pointer_absolute(double x, double y) {
    auto &state = module_state();
    // Coalesce duplicate packets: clients resend the same absolute
    // position every frame even when the cursor is still.
    if (state.rd_last_abs_x.load() == x && state.rd_last_abs_y.load() == y) {
      return true;
    }
    std::string stream_path;
    {
      std::lock_guard lock {state.mutex};
      stream_path = state.stream_path;
    }
    if (stream_path.empty()) {
      return false;
    }
    // Mutter reads absolute Notify coordinates in stream pixels and
    // divides by the monitor scale itself (the Selkies/pixelflux Mutter
    // backend documents the same unit split; the portal spec's logical
    // point is what xdg-desktop-portal-gnome forwards unchanged, landing
    // at 1/scale). Client packets arrive in logical coordinates, so
    // convert to stream pixels with the applied scale.
    const double scale = state.rd_stream_scale.load();
    const double pixel_x = x * scale;
    const double pixel_y = y * scale;
    if (state.rd_diag_abs.fetch_add(1) < 20) {
      VD_LOG(info) << "[vdisplay] RD absolute logical "sv << x << ","sv << y
                   << " stream pixels "sv << pixel_x << ","sv << pixel_y
                   << " scale "sv << scale << " stream "sv << stream_path;
    }
    // Signature is (sdd): the stream path travels as a string, verified
    // against Mutter 48 (an object-path variant is rejected).
    if (!rd_notify("NotifyPointerMotionAbsolute", g_variant_new("(sdd)", stream_path.c_str(), pixel_x, pixel_y))) {
      return false;
    }
    state.rd_last_abs_x.store(x);
    state.rd_last_abs_y.store(y);
    return true;
  }

  bool rd_notify_pointer_relative(double delta_x, double delta_y) {
    auto &state = module_state();
    if (state.rd_diag_rel.fetch_add(1) < 20) {
      VD_LOG(info) << "[vdisplay] RD relative "sv << delta_x << ","sv << delta_y;
    }
    return rd_notify("NotifyPointerMotionRelative", g_variant_new("(dd)", delta_x, delta_y));
  }

  bool rd_notify_pointer_button(int evdev_button, bool pressed) {
    auto &state = module_state();
    if (state.rd_diag_button.fetch_add(1) < 20) {
      VD_LOG(info) << "[vdisplay] RD button "sv << evdev_button << (pressed ? " press"sv : " release"sv);
    }
    return rd_notify("NotifyPointerButton", g_variant_new("(ib)", evdev_button, pressed ? TRUE : FALSE));
  }

  bool rd_notify_pointer_axis_discrete(int axis, int steps) {
    return rd_notify("NotifyPointerAxisDiscrete", g_variant_new("(ui)", static_cast<guint32>(axis), steps));
  }

  bool rd_notify_keyboard_keycode(uint32_t evdev_keycode, bool pressed) {
    return rd_notify("NotifyKeyboardKeycode", g_variant_new("(ub)", evdev_keycode, pressed ? TRUE : FALSE));
  }

  std::optional<uint32_t> evdev_keycode_from_vk(uint16_t vk, bool extended) {
    // Standard PC keyboard correspondence: Windows virtual-key codes to
    // evdev KEY_* codes (linux/input-event-codes.h).
    switch (vk) {
      case 0x08: return 14;   // Backspace -> KEY_BACKSPACE
      case 0x09: return 15;   // Tab -> KEY_TAB
      case 0x0D: return extended ? 96 : 28;  // Enter -> KEY_ENTER / KEY_KPENTER
      case 0x10: return 42;   // Shift -> KEY_LEFTSHIFT
      case 0x11: return 29;   // Control -> KEY_LEFTCTRL
      case 0x12: return 56;   // Alt -> KEY_LEFTALT
      case 0x13: return 119;  // Pause -> KEY_PAUSE
      case 0x14: return 58;   // CapsLock -> KEY_CAPSLOCK
      case 0x1B: return 1;    // Escape -> KEY_ESC
      case 0x20: return 57;   // Space -> KEY_SPACE
      case 0x21: return 104;  // PageUp -> KEY_PAGEUP
      case 0x22: return 109;  // PageDown -> KEY_PAGEDOWN
      case 0x23: return 107;  // End -> KEY_END
      case 0x24: return 102;  // Home -> KEY_HOME
      case 0x25: return 105;  // Left -> KEY_LEFT
      case 0x26: return 103;  // Up -> KEY_UP
      case 0x27: return 106;  // Right -> KEY_RIGHT
      case 0x28: return 108;  // Down -> KEY_DOWN
      case 0x2C: return 99;   // PrintScreen -> KEY_SYSRQ
      case 0x2D: return 110;  // Insert -> KEY_INSERT
      case 0x2E: return 111;  // Delete -> KEY_DELETE
      case 0x30: return 11;   // 0 -> KEY_0
      case 0x31: return 2;    // 1 -> KEY_1
      case 0x32: return 3;
      case 0x33: return 4;
      case 0x34: return 5;
      case 0x35: return 6;
      case 0x36: return 7;
      case 0x37: return 8;
      case 0x38: return 9;
      case 0x39: return 10;   // 9 -> KEY_9
      case 0x41: return 30;   // A -> KEY_A
      case 0x42: return 48;
      case 0x43: return 46;
      case 0x44: return 32;
      case 0x45: return 18;
      case 0x46: return 33;
      case 0x47: return 34;
      case 0x48: return 35;
      case 0x49: return 23;
      case 0x4A: return 36;
      case 0x4B: return 37;
      case 0x4C: return 38;
      case 0x4D: return 50;
      case 0x4E: return 49;
      case 0x4F: return 24;
      case 0x50: return 25;
      case 0x51: return 16;
      case 0x52: return 19;
      case 0x53: return 31;
      case 0x54: return 20;
      case 0x55: return 22;
      case 0x56: return 47;
      case 0x57: return 17;
      case 0x58: return 45;
      case 0x59: return 21;
      case 0x5A: return 44;   // Z -> KEY_Z
      case 0x5B: return 125;  // Left Windows -> KEY_LEFTMETA
      case 0x5C: return 126;  // Right Windows -> KEY_RIGHTMETA
      case 0x5D: return 139;  // Menu -> KEY_MENU
      case 0x60: return 82;   // Numpad0 -> KEY_KP0
      case 0x61: return 79;
      case 0x62: return 80;
      case 0x63: return 81;
      case 0x64: return 75;
      case 0x65: return 76;
      case 0x66: return 77;
      case 0x67: return 71;
      case 0x68: return 72;
      case 0x69: return 73;   // Numpad9 -> KEY_KP9
      case 0x6A: return 55;   // Multiply -> KEY_KPASTERISK
      case 0x6B: return 78;   // Add -> KEY_KPPLUS
      case 0x6D: return 74;   // Subtract -> KEY_KPMINUS
      case 0x6E: return 83;   // Decimal -> KEY_KPDOT
      case 0x6F: return 98;   // Divide -> KEY_KPSLASH
      case 0x70: return 59;   // F1 -> KEY_F1
      case 0x71: return 60;
      case 0x72: return 61;
      case 0x73: return 62;
      case 0x74: return 63;
      case 0x75: return 64;
      case 0x76: return 65;
      case 0x77: return 66;
      case 0x78: return 67;
      case 0x79: return 68;   // F10 -> KEY_F10
      case 0x7A: return 87;   // F11 -> KEY_F11
      case 0x7B: return 88;   // F12 -> KEY_F12
      case 0x90: return 69;   // NumLock -> KEY_NUMLOCK
      case 0x91: return 70;   // ScrollLock -> KEY_SCROLLLOCK
      case 0xA0: return 42;   // Left Shift -> KEY_LEFTSHIFT
      case 0xA1: return 54;   // Right Shift -> KEY_RIGHTSHIFT
      case 0xA2: return 29;   // Left Control -> KEY_LEFTCTRL
      case 0xA3: return 97;   // Right Control -> KEY_RIGHTCTRL
      case 0xA4: return 56;   // Left Alt -> KEY_LEFTALT
      case 0xA5: return 100;  // Right Alt -> KEY_RIGHTALT
      case 0xBA: return 39;   // ; -> KEY_SEMICOLON
      case 0xBB: return 13;   // = -> KEY_EQUAL
      case 0xBC: return 51;   // , -> KEY_COMMA
      case 0xBD: return 12;   // - -> KEY_MINUS
      case 0xBE: return 52;   // . -> KEY_DOT
      case 0xBF: return 53;   // / -> KEY_SLASH
      case 0xC0: return 41;   // ` -> KEY_GRAVE
      case 0xDB: return 26;   // [ -> KEY_LEFTBRACE
      case 0xDC: return 43;   // \ -> KEY_BACKSLASH
      case 0xDD: return 27;   // ] -> KEY_RIGHTBRACE
      case 0xDE: return 40;   // ' -> KEY_APOSTROPHE
      default: return std::nullopt;
    }
  }
}  // namespace virtual_display
