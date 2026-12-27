#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace mhome {

// Display-layout snapshot taken before a virtual display takes over.
// The watchdog reads it to know what layout a restore must bring back;
// the restore command itself is supplied by the caller.

struct MonitorMode {
  int width = 0;
  int height = 0;
  int refresh_mhz = 0;  // e.g. 60000 for 60 Hz, 59940 for 59.94 Hz
};

struct Monitor {
  std::string connector;  // e.g. "DP-1", "HDMI-A-1"
  bool enabled = false;
  MonitorMode mode;
  int x = 0;
  int y = 0;
  double scale = 1.0;
  bool primary = false;
};

struct Snapshot {
  int version = 1;
  std::string created_at;  // ISO 8601, informational only
  std::vector<Monitor> monitors;
  std::string virtual_connector;  // connector created for the session, may be empty
  std::string mode;               // display combination mode name
};

// Parses and validates a snapshot document. Throws std::runtime_error with a
// human-readable reason on malformed JSON, missing fields, wrong types, or
// semantically invalid values (unknown mode, non-positive mode size on an
// enabled monitor, duplicate connector, ...).
Snapshot parse_snapshot(std::string_view text);

std::string serialize_snapshot(const Snapshot& snapshot);

// File helpers. load_snapshot throws std::runtime_error when the file cannot
// be read or its contents are invalid. save_snapshot writes atomically via a
// temporary file plus rename, so a crash mid-write never leaves a torn
// snapshot behind.
Snapshot load_snapshot(const std::string& path);
void save_snapshot(const std::string& path, const Snapshot& snapshot);

bool snapshots_equal(const Snapshot& a, const Snapshot& b);

}  // namespace mhome
