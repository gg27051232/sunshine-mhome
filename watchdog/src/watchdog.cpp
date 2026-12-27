// sunshine-mhome-watchdog: independent crash-recovery watchdog.
//
// The main process creates a virtual display, snapshots the original layout,
// then touches a heartbeat file once per second. This watchdog watches the
// heartbeat; if it goes stale (main process crashed or hung), it runs the
// restore command so the physical display layout comes back instead of
// leaving a black screen. It shares no fate with the main process: separate
// binary, no shared memory, only files on disk.

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "mhome/heartbeat.h"
#include "mhome/snapshot.h"

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void on_signal(int) { g_stop_requested = 1; }

std::string timestamp_now() {
  std::time_t now = std::time(nullptr);
  std::tm tm {};
  localtime_r(&now, &tm);
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%z", &tm);
  return buf;
}

void log_line(const std::string& message) {
  std::fprintf(stderr, "[%s] watchdog: %s\n", timestamp_now().c_str(), message.c_str());
  std::fflush(stderr);
}

struct Options {
  std::string snapshot_path;
  std::string heartbeat_path;
  std::string restore_cmd;
  long timeout_sec = 10;
};

void print_usage(const char* argv0) {
  std::fprintf(stderr,
               "Usage: %s --snapshot <path> --heartbeat <path> "
               "--restore-cmd <cmd> [--timeout <sec>]\n"
               "\n"
               "  --snapshot     layout snapshot JSON written before the session\n"
               "  --heartbeat    file the main process touches every second\n"
               "  --restore-cmd  shell command that restores the physical layout\n"
               "  --timeout      heartbeat silence budget in seconds (default 10)\n"
               "\n"
               "Exit codes: 0 clean shutdown (SIGTERM/SIGINT), 2 bad arguments\n"
               "or invalid snapshot, 3 restore command ran and succeeded,\n"
               "4 restore command ran and failed.\n",
               argv0);
}

bool parse_options(int argc, char** argv, Options& opts) {
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto take_value = [&](std::string& out) -> bool {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", arg.c_str());
        return false;
      }
      out = argv[++i];
      return true;
    };
    if (arg == "--snapshot") {
      if (!take_value(opts.snapshot_path)) return false;
    } else if (arg == "--heartbeat") {
      if (!take_value(opts.heartbeat_path)) return false;
    } else if (arg == "--restore-cmd") {
      if (!take_value(opts.restore_cmd)) return false;
    } else if (arg == "--timeout") {
      std::string value;
      if (!take_value(value)) return false;
      char* end = nullptr;
      long parsed = std::strtol(value.c_str(), &end, 10);
      if (end == value.c_str() || *end != '\0' || parsed <= 0) {
        std::fprintf(stderr, "--timeout must be a positive integer, got '%s'\n",
                     value.c_str());
        return false;
      }
      opts.timeout_sec = parsed;
    } else if (arg == "--help" || arg == "-h") {
      print_usage(argv[0]);
      std::exit(0);
    } else {
      std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
      return false;
    }
  }
  if (opts.snapshot_path.empty() || opts.heartbeat_path.empty() ||
      opts.restore_cmd.empty()) {
    std::fprintf(stderr, "--snapshot, --heartbeat and --restore-cmd are required\n");
    return false;
  }
  return true;
}

// Runs the restore command through /bin/sh -c and waits for it.
// Returns the command's exit status, or -1 when it could not be run.
int run_restore_command(const std::string& cmd) {
  pid_t pid = ::fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    ::execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (g_stop_requested) continue;  // restore must finish even if signalled
    return -1;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return -1;
}

// Sleeps in short slices so SIGTERM is honoured promptly.
void sleep_interruptible(int milliseconds) {
  int remaining = milliseconds;
  while (remaining > 0 && !g_stop_requested) {
    int slice = remaining < 100 ? remaining : 100;
    timespec ts {};
    ts.tv_sec = slice / 1000;
    ts.tv_nsec = (slice % 1000) * 1000000L;
    ::nanosleep(&ts, nullptr);
    remaining -= slice;
  }
}

}  // namespace

int main(int argc, char** argv) {
  Options opts;
  if (!parse_options(argc, argv, opts)) {
    print_usage(argv[0]);
    return 2;
  }

  // Validate the snapshot up front: if it is corrupt, fail loudly now
  // rather than discovering it at restore time.
  mhome::Snapshot snapshot;
  try {
    snapshot = mhome::load_snapshot(opts.snapshot_path);
  } catch (const std::exception& e) {
    log_line(std::string("snapshot rejected: ") + e.what());
    return 2;
  }

  std::signal(SIGTERM, on_signal);
  std::signal(SIGINT, on_signal);

  log_line("watching heartbeat " + opts.heartbeat_path + " (timeout " +
           std::to_string(opts.timeout_sec) + "s, mode " + snapshot.mode + ", " +
           std::to_string(snapshot.monitors.size()) + " monitor(s) in snapshot " +
           opts.snapshot_path + ")");

  const std::time_t started_at = std::time(nullptr);
  bool heartbeat_seen = false;

  while (!g_stop_requested) {
    std::time_t now = std::time(nullptr);
    auto mtime = mhome::heartbeat_mtime(opts.heartbeat_path);
    // Before the first heartbeat appears, the silence budget runs from
    // watchdog start, giving the main process time to come up.
    std::time_t last = mtime.value_or(started_at);
    if (mtime && !heartbeat_seen) {
      heartbeat_seen = true;
      log_line("first heartbeat seen");
    }

    if (mhome::heartbeat_timed_out(last, now, opts.timeout_sec)) {
      log_line("heartbeat stale for " + std::to_string(now - last) +
               "s (timeout " + std::to_string(opts.timeout_sec) +
               "s); running restore command: " + opts.restore_cmd);
      int rc = run_restore_command(opts.restore_cmd);
      if (rc == 0) {
        log_line("restore command succeeded; exiting");
        return 3;
      }
      log_line("restore command failed with status " + std::to_string(rc) +
               "; exiting");
      return 4;
    }

    sleep_interruptible(1000);
  }

  log_line("stop signal received; exiting without restore");
  return 0;
}
