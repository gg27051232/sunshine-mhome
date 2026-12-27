// Self-contained tests: no gtest, plain checks with a failure counter.
// Exit code 0 means every check passed.

#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>

#include "mhome/heartbeat.h"
#include "mhome/json.h"
#include "mhome/snapshot.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char* name) {
  ++g_checks;
  if (condition) {
    std::printf("ok   %s\n", name);
  } else {
    ++g_failures;
    std::printf("FAIL %s\n", name);
  }
}

template <typename F>
bool throws(F&& f) {
  try {
    f();
  } catch (const std::exception&) {
    return true;
  }
  return false;
}

mhome::Snapshot sample_snapshot() {
  mhome::Snapshot s;
  s.version = 1;
  s.created_at = "2026-12-27T12:00:00+08:00";
  s.mode = "headless";
  s.virtual_connector = "Meta-0";

  mhome::Monitor physical;
  physical.connector = "DP-1";
  physical.enabled = true;
  physical.mode = {2560, 1440, 143856};
  physical.x = 0;
  physical.y = 0;
  physical.scale = 1.25;
  physical.primary = true;
  s.monitors.push_back(physical);

  mhome::Monitor secondary;
  secondary.connector = "HDMI-A-1";
  secondary.enabled = false;
  secondary.mode = {1920, 1080, 59940};
  secondary.x = 2048;
  secondary.y = -200;
  secondary.scale = 1.0;
  secondary.primary = false;
  s.monitors.push_back(secondary);
  return s;
}

void test_snapshot_roundtrip() {
  mhome::Snapshot original = sample_snapshot();
  std::string text = mhome::serialize_snapshot(original);
  mhome::Snapshot restored = mhome::parse_snapshot(text);
  check(mhome::snapshots_equal(original, restored),
        "snapshot serialize/parse roundtrip preserves every field");

  // Serializing the restored copy must be byte-identical (stable format).
  check(mhome::serialize_snapshot(restored) == text,
        "snapshot serialization is stable across a roundtrip");

  mhome::Snapshot dual = sample_snapshot();
  dual.mode = "dual";
  dual.virtual_connector = "";
  check(mhome::snapshots_equal(dual, mhome::parse_snapshot(mhome::serialize_snapshot(dual))),
        "dual-mode snapshot with empty virtual_connector roundtrips");

  // Fractional and integral scales both survive.
  mhome::Snapshot scaled = sample_snapshot();
  scaled.monitors[0].scale = 1.5;
  scaled.monitors[1].scale = 2.0;
  mhome::Snapshot scaled_back =
      mhome::parse_snapshot(mhome::serialize_snapshot(scaled));
  check(scaled_back.monitors[0].scale == 1.5 && scaled_back.monitors[1].scale == 2.0,
        "scale values roundtrip exactly");
}

void test_snapshot_file_roundtrip() {
  const std::string path = "/tmp/mhome-watchdog-test-snapshot.json";
  mhome::Snapshot original = sample_snapshot();
  mhome::save_snapshot(path, original);
  mhome::Snapshot loaded = mhome::load_snapshot(path);
  check(mhome::snapshots_equal(original, loaded), "snapshot save/load file roundtrip");
  std::remove(path.c_str());
  check(throws([&] { mhome::load_snapshot(path); }),
        "loading a missing snapshot file throws");
}

void test_corrupt_snapshots_rejected() {
  check(throws([] { mhome::parse_snapshot(""); }), "empty document rejected");
  check(throws([] { mhome::parse_snapshot("not json"); }), "non-JSON rejected");
  check(throws([] { mhome::parse_snapshot("{\"version\":1,"); }),
        "truncated JSON rejected");
  check(throws([] { mhome::parse_snapshot("{} garbage"); }),
        "trailing garbage rejected");
  check(throws([] { mhome::parse_snapshot("[]"); }),
        "top-level array rejected");
  check(throws([] { mhome::parse_snapshot("{}"); }),
        "missing fields rejected");

  std::string good = mhome::serialize_snapshot(sample_snapshot());

  std::string bad_version = good;
  bad_version.replace(bad_version.find("\"version\": 1"), 12, "\"version\": 2");
  check(throws([&] { mhome::parse_snapshot(bad_version); }),
        "unsupported version rejected");

  std::string bad_mode = good;
  bad_mode.replace(bad_mode.find("headless"), 8, "sideways");
  check(throws([&] { mhome::parse_snapshot(bad_mode); }),
        "unknown mode rejected");

  std::string bad_type = good;
  bad_type.replace(bad_type.find("\"enabled\": true"), 15, "\"enabled\": \"yes\"");
  check(throws([&] { mhome::parse_snapshot(bad_type); }),
        "string where boolean expected rejected");

  std::string bad_width = good;
  bad_width.replace(bad_width.find("\"width\": 2560"), 13, "\"width\": 0   ");
  check(throws([&] { mhome::parse_snapshot(bad_width); }),
        "enabled monitor with zero width rejected");

  std::string duplicate = good;
  duplicate.replace(duplicate.find("\"HDMI-A-1\""), 10, "\"DP-1\"    ");
  check(throws([&] { mhome::parse_snapshot(duplicate); }),
        "duplicate connector rejected");

  check(throws([] {
          mhome::parse_snapshot(
              "{\"version\":1,\"created_at\":\"x\",\"monitors\":[],"
              "\"virtual_connector\":\"\",\"mode\":\"dual\"}");
        }),
        "empty monitors array rejected");
}

void test_json_primitives() {
  using namespace mhome::json;
  Value v = parse("{\"a\": [1, -2.5e2, true, null, \"x\\n\\u4e2d\\ud83d\\ude00\"]}");
  const Value* a = v.find("a");
  check(a && a->array.size() == 5, "json parses nested array");
  check(a && a->array[0].number == 1 && a->array[1].number == -250.0,
        "json parses integer and exponent numbers");
  check(a && a->array[4].string == "x\n\xe4\xb8\xad\xf0\x9f\x98\x80",
        "json decodes escapes, \\u and surrogate pairs");
  check(throws([] { parse("[1,]"); }), "json rejects trailing comma");
  check(throws([] { parse("{\"a\":01}"); }), "json rejects leading-zero number");
  check(throws([] { parse("\"\\ud800\""); }), "json rejects unpaired surrogate");
  check(format_number(1.25) == "1.25" && format_number(2.0) == "2" &&
            format_number(-200.0) == "-200",
        "json number formatting is compact and exact");
}

void test_heartbeat_logic() {
  const std::time_t t0 = 1700000000;
  check(!mhome::heartbeat_timed_out(t0, t0, 10), "fresh heartbeat not timed out");
  check(!mhome::heartbeat_timed_out(t0, t0 + 10, 10),
        "silence exactly at budget not timed out");
  check(mhome::heartbeat_timed_out(t0, t0 + 11, 10),
        "silence past budget timed out");
  check(!mhome::heartbeat_timed_out(t0 + 60, t0, 10),
        "future heartbeat (clock skew) counts as fresh");
  check(mhome::heartbeat_timed_out(t0, t0, 0),
        "non-positive timeout always timed out");
  check(!mhome::heartbeat_mtime("/tmp/mhome-watchdog-no-such-file").has_value(),
        "missing heartbeat file yields no mtime");

  const std::string path = "/tmp/mhome-watchdog-test-heartbeat";
  { std::ofstream out(path); out << "alive\n"; }
  auto mtime = mhome::heartbeat_mtime(path);
  check(mtime.has_value() && std::time(nullptr) - *mtime <= 2,
        "existing heartbeat file yields recent mtime");
  std::remove(path.c_str());
}

}  // namespace

int main() {
  test_snapshot_roundtrip();
  test_snapshot_file_roundtrip();
  test_corrupt_snapshots_rejected();
  test_json_primitives();
  test_heartbeat_logic();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
