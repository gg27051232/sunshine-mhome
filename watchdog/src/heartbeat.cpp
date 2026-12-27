#include "mhome/heartbeat.h"

#include <sys/stat.h>

namespace mhome {

bool heartbeat_timed_out(std::time_t last_heartbeat, std::time_t now, long timeout_sec) {
  if (timeout_sec <= 0) return true;
  if (last_heartbeat >= now) return false;  // fresh, or clock skew
  return (now - last_heartbeat) > timeout_sec;
}

std::optional<std::time_t> heartbeat_mtime(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return std::nullopt;
  return st.st_mtime;
}

}  // namespace mhome
