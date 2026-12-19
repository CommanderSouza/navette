#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

// What the daemon tells the CLI and the TUI, through files in ~/.local/state/navette:
//   status.json   the daemon's pid and each pair's state, rewritten as it changes
//   log.jsonl     one JSON object per line: syncs, file actions and errors, newest last
//   paused.json   pairs that should not sync
//   requests/     files dropped by the CLI asking the daemon to sync now
namespace navette {

struct PairStatus {
  std::string state = "idle"; // idle, syncing, paused, error, waiting
  std::int64_t lastSync = 0;  // unix seconds of the last successful sync
  std::int64_t lastRun = 0;
  std::int64_t started = 0;   // unix seconds when the current or last run started
  std::string lastError;
  int uploaded = 0;           // totals of the last run
  int downloaded = 0;
  int deleted = 0;
  int conflicts = 0;
  std::size_t done = 0;       // while syncing: file `done` of `total`, now on `current`
  std::size_t total = 0;
  std::string current;
};

struct Status {
  int pid = 0;
  std::int64_t updated = 0;
  std::map<std::string, PairStatus> pairs;
};

struct LogEntry {
  std::int64_t time = 0;
  std::string pair;
  std::string kind; // sync, upload, download, deleted-here, deleted-there, merged, conflict, error, info
  std::string path;
  std::string message;
};

std::int64_t now();
Status readStatus();
void writeStatus(const Status& status);
// Whether the daemon in status.json is still alive.
bool daemonRunning(const Status& status);

void appendLog(const LogEntry& entry);
// The last `limit` entries, oldest first; only one pair's when `pair` is given.
std::vector<LogEntry> readLog(std::size_t limit, const std::optional<std::string>& pair = std::nullopt);
// Entries appended since byte `offset` of the log, which is moved to the end; a rotated log
// starts over from the top.
std::vector<LogEntry> readLogSince(std::uintmax_t& offset, const std::optional<std::string>& pair = std::nullopt);
std::string formatEntry(const LogEntry& entry, bool withPair = true);

std::set<std::string> readPaused();
void writePaused(const std::set<std::string>& paused);

// A request for the daemon: "sync" or "force" (sync allowing mass deletions), for one pair or "*".
void request(const std::string& pair, const std::string& action);
std::string requestsDir();

} // namespace navette
