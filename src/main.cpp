#include "config.h"
#include "daemon.h"
#include "journal.h"
#include "navette_config.h"
#include "sync.h"
#include "term.h"
#include "tui.h"

#include <glib.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <print>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;
using namespace navette;

namespace {

std::atomic<bool> stopRequested = false; // Ctrl+C during a sync run here

constexpr const char* usage = R"(Usage: navette COMMAND [ARGS]

Two-way sync of folders with WebDAV servers (Nextcloud and others), reacting to changes.

Pairs
  add NAME LOCAL URL [--user USER] [--interval SECONDS] [--hidden] [--no-login]
                      pair a folder with a WebDAV folder (asks for the password)
  remove NAME         forget a pair (its files stay on both sides)
  login NAME          store or replace a pair's password in the keyring
  list, status        the pairs and how each is doing

Syncing
  sync [NAME] [--force]   sync now (all pairs without NAME); --force allows mass deletions
  sync NAME --dry-run     show what a sync would do, changing nothing
  pause NAME, resume NAME stop and restart syncing a pair
  log [NAME] [-n N] [-f]  recent activity; -f keeps following it
  conflicts [NAME]        conflict copies waiting to be settled
  resolve NAME COPY --keep | --use-copy
                          settle one: keep the file (the copy goes), or put the copy
                          in its place; what goes is moved to the Trash
  tui                     the interactive view: pairs, activity and log

Service
  daemon              run the watcher in the foreground (what the service runs)
                      enable it with: systemctl --user enable --now navette

Config: ~/.config/navette/config.toml   State and log: ~/.local/state/navette)";

std::string ago(std::int64_t time) {
  if (time == 0) {
    return "never";
  }
  const auto seconds = now() - time;
  if (seconds < 60) return "just now";
  if (seconds < 3600) return std::format("{} min ago", seconds / 60);
  if (seconds < 86400) return std::format("{} h ago", seconds / 3600);
  return std::format("{} d ago", seconds / 86400);
}

std::string askPassword(const std::string& prompt) {
  std::print("{}", prompt);
  std::fflush(stdout);
  termios old{};
  const bool terminal = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &old) == 0;
  if (terminal) {
    termios quiet = old;
    quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    tcsetattr(STDIN_FILENO, TCSANOW, &quiet);
  }
  std::string password;
  std::getline(std::cin, password);
  if (terminal) {
    tcsetattr(STDIN_FILENO, TCSANOW, &old);
    std::println("");
  }
  return password;
}

bool login(const Pair& pair) {
  auto password = askPassword(std::format("Password for {} at {} (an app password works best; paste with "
                                          "Ctrl+Shift+V): ",
                                          pair.user.empty() ? std::string("the server") : pair.user, pair.remote));
  while (!password.empty() && (password.back() == ' ' || password.back() == '\r')) {
    password.pop_back();
  }
  if (password.empty()) {
    std::println(stderr, "Nothing was entered; the password was not changed.");
    return false;
  }
  storePassword(pair, password);
  // Count characters, not bytes, and never show the password itself.
  const auto characters = g_utf8_strlen(password.c_str(), static_cast<gssize>(password.size()));
  std::println("Saved {} characters in the keyring. Checking with the server…", characters);
  try {
    sync::WebDav remote(pair.remote, pair.user, password, [&pair](std::string_view path) { return included(pair, path); });
    remote.check();
    std::println("The server accepted it.");
    return true;
  } catch (const std::exception& error) {
    std::println(stderr, "{}", error.what());
    std::println(stderr, "Try again with: navette login {}", pair.name);
    return false;
  }
}

std::string shortUrl(const std::string& url) {
  auto out = url;
  for (const char* scheme : {"https://", "http://"}) {
    if (out.starts_with(scheme)) {
      out.erase(0, std::string_view(scheme).size());
    }
  }
  if (const auto dav = out.find("/remote.php/dav/files/"); dav != std::string::npos) {
    out = out.substr(0, dav) + " › " + out.substr(dav + 22); // Nextcloud: server › user/folder
  }
  while (out.ends_with('/')) {
    out.pop_back();
  }
  return out;
}

std::string home(const fs::path& path) {
  const std::string root = g_get_home_dir();
  auto text = path.string();
  return text.starts_with(root) ? "~" + text.substr(root.size()) : text;
}

void header(const Status& status) {
  const bool running = daemonRunning(status);
  std::println("{} {}  {}", term::paint("navette", term::Blue, term::Bold), term::paint(NAVETTE_VERSION, term::Grey),
               running ? term::paint("● ", term::Green) + term::paint(std::format("daemon running · pid {}", status.pid), term::Soft)
                       : term::paint("○ ", term::Red) + term::paint("daemon stopped", term::Soft) + "  "
                             + term::paint("systemctl --user enable --now navette", term::Grey));
}

int printStatus(const Config& config) {
  const auto status = readStatus();
  const auto paused = readPaused();
  header(status);
  if (config.pairs.empty()) {
    std::println("\n  No pairs yet. Add one with {}", term::paint("navette add NAME DIR URL --user USER", term::Blue));
    return 0;
  }
  for (const auto& pair : config.pairs) {
    const auto it = status.pairs.find(pair.name);
    const auto state = paused.contains(pair.name) ? std::string("paused")
                       : it == status.pairs.end() ? std::string("waiting")
                                                  : it->second.state;
    const auto [glyph, colour, word] =
        state == "idle"      ? std::tuple{"●", term::Green, std::string("synced")}
        : state == "syncing" ? std::tuple{"◌", term::Yellow, std::string("syncing")}
        : state == "paused"  ? std::tuple{"‖", term::Grey, std::string("paused")}
        : state == "error"   ? std::tuple{"✗", term::Red, std::string("error")}
                             : std::tuple{"…", term::Grey, std::string("waiting")};
    std::println("\n  {} {}  {}  {}", term::paint(glyph, colour), term::paint(pair.name, term::Bold),
                 term::paint(word, colour),
                 term::paint(it == status.pairs.end() ? "never synced" : "last sync " + ago(it->second.lastSync),
                             term::Grey));
    std::println("    {} {} {}", term::paint(home(pair.local), term::Blue), term::paint("⇄", term::Magenta),
                 term::paint(shortUrl(pair.remote), term::Cyan));
    if (it == status.pairs.end()) {
      continue;
    }
    const auto& s = it->second;
    if (state == "syncing" && s.total > 0) {
      std::println("    {} {}/{}  {}", term::bar(s.done, s.total, 24), s.done, s.total,
                   term::path(s.current, term::columns() - 46));
    } else if (s.lastRun) {
      std::println("    {}", term::paint(std::format("last run: ↓ {}  ↑ {}  ✗ {}  ! {}", s.downloaded, s.uploaded,
                                                     s.deleted, s.conflicts),
                                         term::Grey));
    }
    if (!s.lastError.empty()) {
      std::println("    {}", term::paint(s.lastError, term::Red));
    }
  }
  return 0;
}

std::string eventLine(const std::string& kind, bool created, const std::string& path, const std::string& detail) {
  const int room = term::columns() - 14;
  std::string line = "  " + term::badge(kind, created) + " " + term::path(path, room);
  const bool plainDetail = detail.empty() || detail.starts_with("would ") || detail == "new" || detail == "edit";
  if (!plainDetail) {
    line += term::paint("  " + detail, kind == "error" ? term::Red : term::Grey);
  }
  return line;
}

// Without the daemon, `sync` runs here: each file as it is done, and a bar while it works.
int syncHere(const Pair& pair, bool force, bool dryRun = false) {
  const auto filter = [&pair](std::string_view path) { return included(pair, path); };
  sync::WebDav remote(pair.remote, pair.user, loadPassword(pair).value_or(""), filter);
  remote.useListingCache(pairState(pair.name) / "listing.json", filterKey(pair));
  remote.setCancel(&stopRequested);
  const bool live = term::colour();
  const auto started = std::chrono::steady_clock::now();
  const auto elapsed = [&started] {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  };
  std::println("{} {} {}", term::paint(dryRun ? "Preview" : "Syncing", term::Blue, term::Bold),
               term::paint(pair.name, term::Bold),
               term::paint(dryRun ? "· nothing is changed" : "· " + home(pair.local) + " ⇄ " + shortUrl(pair.remote),
                           term::Grey));
  const auto clearLine = [live] {
    if (live) {
      std::print("\r\x1b[2K");
    }
  };
  sync::Options options{.include = filter, .allowMassDelete = force, .trashToDesktop = true, .dryRun = dryRun};
  options.identity = pairIdentity(pair);
  options.cancel = &stopRequested;
  options.progress = [&](const sync::Progress& progress) {
    if (progress.event && !dryRun) {
      clearLine();
      const auto& event = *progress.event;
      std::println("{}", eventLine(sync::kindName(event.kind), event.created, event.path, event.detail));
      appendLog({0, pair.name, sync::kindName(event.kind), event.path,
                 event.detail.empty() && (event.kind == sync::Event::Kind::Upload
                                          || event.kind == sync::Event::Kind::Download)
                     ? std::string(event.created ? "new" : "edit")
                     : event.detail});
    }
    if (!live) {
      return;
    }
    clearLine();
    if (progress.phase == sync::Progress::Phase::Listing) {
      std::print("  {} {}", term::paint("◌", term::Yellow), term::paint("listing files on both sides…", term::Soft));
    } else if (progress.phase == sync::Progress::Phase::Working && !dryRun) {
      const auto status = std::format(" {}/{} · {}", progress.done, progress.total, term::duration(elapsed()));
      const int room = term::columns() - 30 - static_cast<int>(status.size());
      std::print("  {}{}  {}", term::bar(progress.done, progress.total, 24), term::paint(status, term::Soft),
                 term::path(progress.path, room));
    }
    std::fflush(stdout);
  };
  const auto report = sync::run(pair.local, pairState(pair.name), remote, options);
  clearLine();
  for (const auto& link : report.links) {
    std::println("  {} {}  {}", term::paint("·", term::Grey), term::path(link, term::columns() - 40),
                 term::paint("symbolic link, not synced", term::Grey));
  }
  for (const auto& notice : report.notices) {
    std::println("  {}", term::paint(notice, term::Soft));
    if (!dryRun) {
      appendLog({0, pair.name, "info", "", notice});
    }
  }
  if (dryRun) {
    for (const auto& event : report.events) {
      std::println("{}", eventLine(sync::kindName(event.kind), event.created, event.path,
                                   event.kind == sync::Event::Kind::Merged ? event.detail : std::string{}));
    }
  }
  if (report.cancelled) {
    std::println("\n  {} {}", term::paint("‖", term::Yellow, term::Bold),
                 term::paint("Stopped; what is left syncs next time.", term::Yellow));
    return 130;
  }
  if (!report.error.empty()) {
    std::println("\n  {} {}", term::paint("✗", term::Red, term::Bold), term::paint(report.error, term::Red));
    if (!dryRun) {
      appendLog({0, pair.name, "error", "", report.error});
    }
    return 1;
  }
  int created = 0;
  int changed = 0;
  int up = 0;
  for (const auto& event : report.events) {
    if (event.kind == sync::Event::Kind::Download) {
      ++(event.created ? created : changed);
    } else if (event.kind == sync::Event::Kind::Upload) {
      ++up;
    }
  }
  const int deleted = report.deletedHere + report.deletedThere;
  if (!dryRun) {
    // Without the daemon, status.json still learns about this run.
    auto status = readStatus();
    auto& entry = status.pairs[pair.name];
    entry.lastRun = entry.lastSync = now();
    entry.uploaded = report.uploaded;
    entry.downloaded = report.downloaded;
    entry.deleted = deleted;
    entry.conflicts = report.conflicts;
    entry.lastError.clear();
    if (entry.state != "syncing") {
      entry.state = "idle";
    }
    status.updated = now();
    writeStatus(status);
  }
  const int both = static_cast<int>(std::ranges::count(report.events, sync::Event::Kind::Merged, &sync::Event::kind));
  std::println("\n  {} {}  {}  {}  {}  {}{}", term::paint(dryRun ? "would" : "done", term::Bold),
               term::paint(std::format("↓ {} new", created), created ? term::Green : term::Grey),
               term::paint(std::format("{} edit", changed), changed ? term::Yellow : term::Grey),
               term::paint(std::format("↑ {}", up), up ? term::Blue : term::Grey),
               term::paint(std::format("✗ {}", deleted), deleted ? term::Red : term::Grey),
               term::paint(std::format("⇄ {}", dryRun ? both : report.merged + report.conflicts),
                           (dryRun ? both : report.merged + report.conflicts) ? term::Magenta : term::Grey),
               dryRun ? "" : term::paint(std::format("  · {}", term::duration(elapsed())), term::Grey));
  return 0;
}

// With the daemon running, `sync NAME` asks it and then shows its run as if it ran here.
int followDaemon(const std::string& name) {
  std::error_code error;
  const auto file = stateDir() / "log.jsonl";
  std::uintmax_t offset = fs::exists(file, error) ? fs::file_size(file, error) : 0;
  const auto asked = now();
  const auto started = std::chrono::steady_clock::now();
  const bool live = term::colour();
  std::println("{} {} {}", term::paint("Syncing", term::Blue, term::Bold), term::paint(name, term::Bold),
               term::paint("· by the daemon (Ctrl+C stops watching, not the sync)", term::Grey));
  while (true) {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const auto status = readStatus();
    const auto it = status.pairs.find(name);
    if (live) {
      std::print("\r\x1b[2K");
    }
    for (const auto& entry : readLogSince(offset, name)) {
      if (!entry.path.empty()) {
        std::println("{}", eventLine(entry.kind, entry.message == "new", entry.path, entry.message));
      } else if (entry.kind == "error") {
        std::println("  {} {}", term::badge("error", false), term::paint(entry.message, term::Red));
      }
    }
    if (it == status.pairs.end() || !daemonRunning(status)) {
      std::println("  {}", term::paint("The daemon stopped.", term::Red));
      return 1;
    }
    const auto& s = it->second;
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    // Done when a run that started after the ask has finished (not one already under way).
    if (s.state != "syncing" && s.started >= asked && s.lastRun >= s.started) {
      if (!s.lastError.empty()) {
        std::println("\n  {} {}", term::paint("✗", term::Red, term::Bold), term::paint(s.lastError, term::Red));
        return 1;
      }
      std::println("\n  {} {}  {}  {}  {}  {}", term::paint("done", term::Bold),
                   term::paint(std::format("↓ {}", s.downloaded), s.downloaded ? term::Cyan : term::Grey),
                   term::paint(std::format("↑ {}", s.uploaded), s.uploaded ? term::Blue : term::Grey),
                   term::paint(std::format("✗ {}", s.deleted), s.deleted ? term::Red : term::Grey),
                   term::paint(std::format("! {}", s.conflicts), s.conflicts ? term::Yellow : term::Grey),
                   term::paint(std::format("· {}", term::duration(elapsed)), term::Grey));
      return 0;
    }
    if (live) {
      if (s.state == "syncing" && s.total > 0) {
        const auto progress = std::format(" {}/{} · {}", s.done, s.total, term::duration(elapsed));
        std::print("  {}{}  {}", term::bar(s.done, s.total, 24), term::paint(progress, term::Soft),
                   term::path(s.current, term::columns() - 30 - static_cast<int>(progress.size())));
      } else {
        std::print("  {} {}", term::paint("◌", term::Yellow),
                   term::paint(s.state == "syncing" ? "listing files on both sides…" : "waiting for the daemon…",
                               term::Soft));
      }
      std::fflush(stdout);
    }
  }
}

void printEntry(const LogEntry& entry, bool withPair) {
  const auto time = static_cast<std::time_t>(entry.time);
  std::tm local{};
  localtime_r(&time, &local);
  auto line = term::paint(std::format("{:02}-{:02} {:02}:{:02}", local.tm_mon + 1, local.tm_mday, local.tm_hour,
                                      local.tm_min),
                          term::Grey);
  if (withPair) {
    line += "  " + term::paint(std::format("{:<8}", entry.pair.empty() ? "navette" : entry.pair), term::Magenta);
  }
  if (entry.path.empty()) {
    line += "  " + term::badge(entry.kind, false) + " "
            + term::paint(entry.message, entry.kind == "error" ? term::Red : term::Soft);
  } else {
    line += eventLine(entry.kind, entry.message == "new", entry.path, entry.message);
  }
  std::println("{}", line);
}

int followLog(const std::optional<std::string>& pair, std::size_t count, bool follow) {
  for (const auto& entry : readLog(count, pair)) {
    printEntry(entry, !pair);
  }
  if (!follow) {
    return 0;
  }
  // Like tail -f: print what gets appended.
  std::error_code error;
  const auto file = stateDir() / "log.jsonl";
  std::uintmax_t offset = fs::exists(file, error) ? fs::file_size(file, error) : 0;
  while (true) {
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    for (const auto& entry : readLogSince(offset, pair)) {
      printEntry(entry, !pair);
    }
    std::fflush(stdout);
  }
}

// The words and options after the command, in any order: `sync --force notes` and
// `sync notes --force` mean the same.
struct Args {
  std::vector<std::string> words;
  std::map<std::string, std::string> values;
  std::set<std::string> flags;
  bool has(const std::string& flag) const { return flags.contains(flag); }
  std::optional<std::string> value(const std::string& name) const {
    const auto it = values.find(name);
    return it == values.end() ? std::nullopt : std::optional(it->second);
  }
};

Args parseArgs(const std::vector<std::string>& args, std::initializer_list<std::string_view> valued,
               std::initializer_list<std::string_view> flags) {
  Args out;
  for (std::size_t i = 1; i < args.size(); ++i) {
    const auto& arg = args[i];
    if (arg == "--") {
      out.words.insert(out.words.end(), args.begin() + static_cast<std::ptrdiff_t>(i) + 1, args.end());
      break;
    }
    if (!arg.starts_with('-') || arg == "-") {
      out.words.push_back(arg);
      continue;
    }
    const auto equals = arg.find('=');
    const auto name = arg.substr(0, equals);
    if (std::ranges::find(valued, name) != valued.end()) {
      if (equals != std::string::npos) {
        out.values[name] = arg.substr(equals + 1);
      } else if (i + 1 < args.size()) {
        out.values[name] = args[++i];
      } else {
        throw std::runtime_error(std::format("{} needs a value", name));
      }
    } else if (equals == std::string::npos && std::ranges::find(flags, name) != flags.end()) {
      out.flags.insert(name);
    } else {
      throw std::runtime_error(std::format("{} {} has no option {}", "navette", args[0], arg));
    }
  }
  return out;
}

int number(const std::string& text, const char* what) {
  int value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    throw std::runtime_error(std::format("{} must be a whole number, not “{}”", what, text));
  }
  return value;
}

// Whether two folders are the same or one holds the other: two pairs there would fight.
bool overlapping(const fs::path& a, const fs::path& b) {
  const auto x = a.lexically_normal().string() + "/";
  const auto y = b.lexically_normal().string() + "/";
  return x.starts_with(y) || y.starts_with(x);
}

} // namespace

int main(int argc, char* argv[]) {
  std::setlocale(LC_ALL, "");
  g_set_prgname("navette");
  std::vector<std::string> args(argv + 1, argv + argc);
  if (args.empty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") {
    std::println("{}", usage);
    return args.empty() ? 1 : 0;
  }
  if (args[0] == "--version" || args[0] == "version") {
    std::println("Navette {}", NAVETTE_VERSION);
    return 0;
  }
  const auto& command = args[0];
  try {
    const auto words = [&command](const Args& parsed, std::size_t least, std::size_t most, const char* usageLine) {
      if (parsed.words.size() < least || parsed.words.size() > most) {
        throw std::runtime_error(std::format("usage: navette {}", usageLine));
      }
      (void)command;
    };
    if (command == "daemon" || command == "tui") {
      words(parseArgs(args, {}, {}), 0, 0, command == "daemon" ? "daemon" : "tui");
      return command == "daemon" ? runDaemon() : runTui();
    }
    auto config = loadConfig();
    const auto need = [&config](const std::string& name) -> const Pair& {
      const auto* pair = config.find(name);
      if (!pair) {
        throw std::runtime_error(std::format("there is no pair called “{}” (see navette list)", name));
      }
      return *pair;
    };
    if (command == "add") {
      const auto parsed = parseArgs(args, {"--user", "--interval"}, {"--hidden", "--no-login"});
      words(parsed, 3, 3, "add NAME LOCAL URL [--user USER] [--interval SECONDS] [--hidden] [--no-login]");
      const auto& name = parsed.words[0];
      if (const auto problem = nameProblem(name)) {
        throw std::runtime_error(*problem);
      }
      if (config.find(name)) {
        throw std::runtime_error(std::format("a pair called “{}” already exists", name));
      }
      Pair pair{.name = name, .local = fs::absolute(expandHome(parsed.words[1])).lexically_normal(),
                .remote = parsed.words[2], .user = parsed.value("--user").value_or(""),
                .interval = number(parsed.value("--interval").value_or("120"), "--interval"),
                .hidden = parsed.has("--hidden")};
      if (!pair.remote.starts_with("https://") && !pair.remote.starts_with("http://")) {
        throw std::runtime_error("the server address must start with https:// (or http://)");
      }
      if (pair.interval < 15) {
        throw std::runtime_error("--interval must be at least 15 seconds");
      }
      for (const auto& other : config.pairs) {
        if (overlapping(other.local, pair.local)) {
          throw std::runtime_error(std::format("{} overlaps the folder of pair “{}” ({}); two pairs there would "
                                               "undo each other's work",
                                               pair.local.string(), other.name, other.local.string()));
        }
      }
      std::error_code error;
      if (fs::exists(pair.local, error) && !fs::is_directory(pair.local, error)) {
        throw std::runtime_error(pair.local.string() + " is a file, not a folder");
      }
      fs::create_directories(pair.local);
      config.pairs.push_back(pair);
      saveConfig(config);
      std::println("Added {}: {} ⇄ {}", pair.name, pair.local.string(), pair.remote);
      if (pair.remote.starts_with("http://")) {
        std::println(stderr, "{}", term::paint("Note: with http:// the password and files cross the network "
                                               "unencrypted; use https:// unless the server is on this machine.",
                                               term::Yellow));
      }
      if (!parsed.has("--no-login")) {
        login(pair);
      }
      request(pair.name, "sync");
      std::println("The daemon picks it up now; see it with: navette status");
      return 0;
    }
    if (command == "remove" || command == "login" || command == "pause" || command == "resume") {
      const auto parsed = parseArgs(args, {}, {});
      words(parsed, 1, 1, std::format("{} NAME", command).c_str());
      const auto pair = need(parsed.words[0]);
      if (command == "remove") {
        std::erase_if(config.pairs, [&](const Pair& p) { return p.name == pair.name; });
        saveConfig(config);
        forgetPassword(pair);
        std::error_code error;
        fs::remove_all(pairState(pair.name), error);
        auto paused = readPaused();
        if (paused.erase(pair.name)) {
          writePaused(paused);
        }
        std::println("Removed {}. Its files stay where they are, here and on the server.", pair.name);
        return 0;
      }
      if (command == "login") {
        if (!login(pair)) {
          return 1;
        }
        request(pair.name, "sync");
        return 0;
      }
      auto paused = readPaused();
      command == "pause" ? (void)paused.insert(pair.name) : (void)paused.erase(pair.name);
      writePaused(paused);
      request(pair.name, command);
      std::println("{} {}.", pair.name, command == "pause" ? "paused" : "resumed");
      return 0;
    }
    if (command == "list" || command == "status") {
      words(parseArgs(args, {}, {}), 0, 0, command.c_str());
      return printStatus(config);
    }
    if (command == "sync") {
      const auto parsed = parseArgs(args, {}, {"--force", "--dry-run"});
      words(parsed, 0, 1, "sync [NAME] [--force]  or  navette sync NAME --dry-run");
      const bool force = parsed.has("--force");
      std::optional<std::string> name;
      if (!parsed.words.empty()) {
        name = need(parsed.words[0]).name;
      }
      if (parsed.has("--dry-run")) {
        if (!name) {
          throw std::runtime_error("usage: navette sync NAME --dry-run");
        }
        return syncHere(need(*name), force, true);
      }
      const auto paused = readPaused();
      if (name && paused.contains(*name)) {
        throw std::runtime_error(std::format("{} is paused; resume it first with: navette resume {}", *name, *name));
      }
      if (daemonRunning(readStatus())) {
        request(name.value_or("*"), force ? "force" : "sync");
        if (!name) {
          std::println("{} {}", term::paint("✓", term::Green), "Asked the daemon to sync every pair.");
          return 0;
        }
        return followDaemon(*name);
      }
      // Ctrl+C stops between files (a transfer under way is cut); a second one quits at once.
      std::signal(SIGINT, +[](int) {
        stopRequested.store(true);
        std::signal(SIGINT, SIG_DFL);
      });
      int result = 0;
      for (const auto& pair : config.pairs) {
        if (name && pair.name != *name) {
          continue;
        }
        if (!name && paused.contains(pair.name)) {
          std::println("{} {}", term::paint(pair.name, term::Bold), term::paint("is paused; skipped", term::Grey));
          continue;
        }
        if (stopRequested.load()) {
          break;
        }
        result |= syncHere(pair, force);
      }
      return result;
    }
    if (command == "conflicts") {
      const auto parsed = parseArgs(args, {}, {});
      words(parsed, 0, 1, "conflicts [NAME]");
      const auto* only = parsed.words.empty() ? nullptr : &need(parsed.words[0]);
      std::size_t count = 0;
      for (const auto& pair : config.pairs) {
        if (only && pair.name != only->name) {
          continue;
        }
        std::error_code error;
        if (!fs::is_directory(pair.local, error)) {
          continue;
        }
        const auto found = sync::conflicts(pair.local, [&pair](std::string_view path) { return included(pair, path); });
        for (const auto& conflict : found) {
          std::println("{}  {}  {}", term::paint(pair.name, term::Magenta), term::path(conflict.copy, term::columns() - 20),
                       term::paint("of " + conflict.original, term::Grey));
        }
        count += found.size();
      }
      if (count == 0) {
        std::println("{} {}", term::paint("✓", term::Green), "No conflict copies.");
      } else {
        std::println("\nSettle one with: navette resolve NAME COPY --keep (the file stays) or --use-copy");
      }
      return 0;
    }
    if (command == "resolve") {
      const auto parsed = parseArgs(args, {}, {"--keep", "--use-copy"});
      words(parsed, 2, 2, "resolve NAME COPY --keep | --use-copy");
      if (parsed.has("--keep") == parsed.has("--use-copy")) {
        throw std::runtime_error("say --keep (the file stays, the copy goes) or --use-copy (the copy takes its place)");
      }
      const auto& pair = need(parsed.words[0]);
      auto copy = parsed.words[1];
      // A path as the shell completes it, from here or absolute, also works.
      if (const auto full = fs::absolute(copy).lexically_normal(); fs::exists(full)) {
        const auto inside = full.lexically_relative(pair.local);
        if (!inside.empty() && !inside.string().starts_with("..")) {
          copy = inside.generic_string();
        }
      }
      const auto original = sync::conflictOriginal(copy);
      if (!original || !included(pair, copy)) {
        throw std::runtime_error(std::format("“{}” is not a conflict copy of {} (see navette conflicts {})", copy,
                                             pair.name, pair.name));
      }
      const bool useCopy = parsed.has("--use-copy");
      sync::resolveConflict(pair.local, {copy, *original}, useCopy);
      std::println("{} {}", term::paint("✓", term::Green),
                   useCopy ? std::format("{} now holds the copy; the old file is in the Trash.", *original)
                           : std::format("Kept {}; the copy is in the Trash.", *original));
      request(pair.name, "sync");
      return 0;
    }
    if (command == "log") {
      const auto parsed = parseArgs(args, {"-n"}, {"-f"});
      words(parsed, 0, 1, "log [NAME] [-n N] [-f]");
      std::optional<std::string> name;
      if (!parsed.words.empty()) {
        name = need(parsed.words[0]).name;
      }
      const int count = number(parsed.value("-n").value_or("40"), "-n");
      if (count < 0) {
        throw std::runtime_error("-n must not be negative");
      }
      return followLog(name, static_cast<std::size_t>(count), parsed.has("-f"));
    }
  } catch (const std::exception& error) {
    std::println(stderr, "navette: {}", error.what());
    return 1;
  }
  std::println(stderr, "navette: unknown command “{}”. Try navette help.", command);
  return 1;
}
