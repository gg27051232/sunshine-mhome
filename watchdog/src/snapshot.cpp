#include "mhome/snapshot.h"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

#include "mhome/json.h"

namespace mhome {
namespace {

using json::Value;

[[noreturn]] void invalid(const std::string& reason) {
  throw std::runtime_error("invalid snapshot: " + reason);
}

const Value& required(const Value& obj, const char* key, std::string_view where) {
  const Value* v = obj.find(key);
  if (!v) invalid(std::string(where) + " is missing field '" + key + "'");
  return *v;
}

std::string as_string(const Value& v, const std::string& where) {
  if (!v.is(Value::Type::String)) invalid(where + " must be a string");
  return v.string;
}

bool as_bool(const Value& v, const std::string& where) {
  if (!v.is(Value::Type::Bool)) invalid(where + " must be a boolean");
  return v.boolean;
}

int as_int(const Value& v, const std::string& where) {
  if (!v.is(Value::Type::Number) || v.number != std::trunc(v.number) ||
      v.number < -2147483648.0 || v.number > 2147483647.0) {
    invalid(where + " must be an integer");
  }
  return static_cast<int>(v.number);
}

double as_double(const Value& v, const std::string& where) {
  if (!v.is(Value::Type::Number)) invalid(where + " must be a number");
  return v.number;
}

Monitor parse_monitor(const Value& v, std::size_t index) {
  std::string where = "monitors[" + std::to_string(index) + "]";
  if (!v.is(Value::Type::Object)) invalid(where + " must be an object");
  Monitor m;
  m.connector = as_string(required(v, "connector", where), where + ".connector");
  if (m.connector.empty()) invalid(where + ".connector must not be empty");
  m.enabled = as_bool(required(v, "enabled", where), where + ".enabled");

  const Value& mode = required(v, "mode", where);
  if (!mode.is(Value::Type::Object)) invalid(where + ".mode must be an object");
  m.mode.width = as_int(required(mode, "width", where + ".mode"), where + ".mode.width");
  m.mode.height = as_int(required(mode, "height", where + ".mode"), where + ".mode.height");
  m.mode.refresh_mhz =
      as_int(required(mode, "refresh_mhz", where + ".mode"), where + ".mode.refresh_mhz");

  m.x = as_int(required(v, "x", where), where + ".x");
  m.y = as_int(required(v, "y", where), where + ".y");
  m.scale = as_double(required(v, "scale", where), where + ".scale");
  m.primary = as_bool(required(v, "primary", where), where + ".primary");

  if (m.enabled) {
    if (m.mode.width <= 0 || m.mode.height <= 0) {
      invalid(where + " is enabled but has a non-positive mode size");
    }
    if (m.mode.refresh_mhz <= 0) {
      invalid(where + " is enabled but has a non-positive refresh rate");
    }
    if (!(m.scale > 0.0)) invalid(where + ".scale must be positive");
  }
  return m;
}

Value monitor_to_json(const Monitor& m) {
  Value mode = Value::make_object();
  mode.object.emplace_back("width", Value::make_number(m.mode.width));
  mode.object.emplace_back("height", Value::make_number(m.mode.height));
  mode.object.emplace_back("refresh_mhz", Value::make_number(m.mode.refresh_mhz));

  Value v = Value::make_object();
  v.object.emplace_back("connector", Value::make_string(m.connector));
  v.object.emplace_back("enabled", Value::make_bool(m.enabled));
  v.object.emplace_back("mode", std::move(mode));
  v.object.emplace_back("x", Value::make_number(m.x));
  v.object.emplace_back("y", Value::make_number(m.y));
  v.object.emplace_back("scale", Value::make_number(m.scale));
  v.object.emplace_back("primary", Value::make_bool(m.primary));
  return v;
}

}  // namespace

Snapshot parse_snapshot(std::string_view text) {
  Value root;
  try {
    root = json::parse(text);
  } catch (const json::ParseError& e) {
    invalid(std::string("JSON parse error: ") + e.what());
  }
  if (!root.is(Value::Type::Object)) invalid("top level must be an object");

  Snapshot s;
  s.version = as_int(required(root, "version", "snapshot"), "version");
  if (s.version != 1) {
    invalid("unsupported version " + std::to_string(s.version) + " (expected 1)");
  }
  s.created_at = as_string(required(root, "created_at", "snapshot"), "created_at");

  const Value& monitors = required(root, "monitors", "snapshot");
  if (!monitors.is(Value::Type::Array)) invalid("monitors must be an array");
  if (monitors.array.empty()) invalid("monitors must not be empty");

  std::set<std::string> seen_connectors;
  int primary_count = 0;
  for (std::size_t i = 0; i < monitors.array.size(); ++i) {
    Monitor m = parse_monitor(monitors.array[i], i);
    if (!seen_connectors.insert(m.connector).second) {
      invalid("duplicate connector '" + m.connector + "'");
    }
    if (m.primary) ++primary_count;
    s.monitors.push_back(std::move(m));
  }
  if (primary_count > 1) invalid("more than one primary monitor");

  s.virtual_connector =
      as_string(required(root, "virtual_connector", "snapshot"), "virtual_connector");
  s.mode = as_string(required(root, "mode", "snapshot"), "mode");
  static const char* kModes[] = {"off", "follow_host", "none", "activate",
                                 "primary", "secondary", "exclusive",
                                 "headless", "dual"};
  bool known = false;
  for (const char* candidate : kModes) {
    known = known || s.mode == candidate;
  }
  if (!known) {
    invalid("unknown display mode '" + s.mode + "'");
  }
  return s;
}

std::string serialize_snapshot(const Snapshot& s) {
  Value monitors = Value::make_array();
  for (const Monitor& m : s.monitors) monitors.array.push_back(monitor_to_json(m));

  Value root = Value::make_object();
  root.object.emplace_back("version", Value::make_number(s.version));
  root.object.emplace_back("created_at", Value::make_string(s.created_at));
  root.object.emplace_back("monitors", std::move(monitors));
  root.object.emplace_back("virtual_connector", Value::make_string(s.virtual_connector));
  root.object.emplace_back("mode", Value::make_string(s.mode));
  return json::stringify(root);
}

Snapshot load_snapshot(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open snapshot file: " + path);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  if (in.bad()) throw std::runtime_error("cannot read snapshot file: " + path);
  return parse_snapshot(buffer.str());
}

void save_snapshot(const std::string& path, const Snapshot& snapshot) {
  std::string tmp_path = path + ".tmp";
  {
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot open temporary snapshot file: " + tmp_path);
    out << serialize_snapshot(snapshot);
    out.flush();
    if (!out) throw std::runtime_error("cannot write temporary snapshot file: " + tmp_path);
  }
  if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
    std::remove(tmp_path.c_str());
    throw std::runtime_error("cannot rename snapshot into place: " + path);
  }
}

bool snapshots_equal(const Snapshot& a, const Snapshot& b) {
  if (a.version != b.version || a.created_at != b.created_at ||
      a.virtual_connector != b.virtual_connector || a.mode != b.mode ||
      a.monitors.size() != b.monitors.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.monitors.size(); ++i) {
    const Monitor& x = a.monitors[i];
    const Monitor& y = b.monitors[i];
    if (x.connector != y.connector || x.enabled != y.enabled ||
        x.mode.width != y.mode.width || x.mode.height != y.mode.height ||
        x.mode.refresh_mhz != y.mode.refresh_mhz || x.x != y.x || x.y != y.y ||
        x.scale != y.scale || x.primary != y.primary) {
      return false;
    }
  }
  return true;
}

}  // namespace mhome
