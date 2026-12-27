#pragma once

#include <ctime>
#include <optional>
#include <string>

namespace mhome {

// Heartbeat timeout decision, kept pure so it can be unit-tested without
// touching the filesystem or the clock.
//
// last_heartbeat: mtime of the heartbeat file, or the watchdog start time
//                 when the file has never appeared.
// now:            current time.
// timeout_sec:    silence budget in seconds. Must be positive.
//
// Returns true when the silence strictly exceeds the budget. A heartbeat
// timestamp in the future (clock skew) counts as fresh.
bool heartbeat_timed_out(std::time_t last_heartbeat, std::time_t now, long timeout_sec);

// Returns the mtime of the heartbeat file, or std::nullopt when it does not
// exist or cannot be stat'ed.
std::optional<std::time_t> heartbeat_mtime(const std::string& path);

}  // namespace mhome
