#include "config.h"
#include "daemon.h"
#include "journal.h"
#include "navette_config.h"
#include "sync.h"
#include "tui.h"

#include <glib.h>
#include <termios.h>
#include <unistd.h>

#include <chrono>
#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <print>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace navette;

namespace {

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

int printStatus(const Config& config) {
  const auto status = readStatus();
  const bool running = daemonRunning(status);
  const auto paused = readPaused();
  std::println("Daemon: {}", running ? std::format("running (pid {})", status.pid)
                                     : "not running — systemctl --user enable --now navette");
  if (config.pairs.empty()) {
    std::println("No pairs yet. Add one with: navette add NAME LOCAL URL --user USER");
    return 0;
  }
  for (const auto& pair : config.pairs) {
    const auto it = status.pairs.find(pair.name);
    const auto state = paused.contains(pair.name) ? std::string("paused")
                       : it == status.pairs.end() ? std::string("unknown")
                                                  : it->second.state;
    std::println("\n{}  [{}]  last sync {}", pair.name, state, it == status.pairs.end() ? "never" : ago(it->second.lastSync));
    std::println("  {} ⇄ {}", pair.local.string(), pair.remote);
    if (it != status.pairs.end() && !it->second.lastError.empty()) {
      std::println("  error: {}", it->second.lastError);
    }
  }
  return 0;
}

// Without the daemon, `sync` runs here and prints what it did.
int syncHere(const Pair& pair, bool force, bool dryRun = false) {
  const auto filter = [&pair](std::string_view path) { return included(pair, path); };
  sync::WebDav remote(pair.remote, pair.user, loadPassword(pair).value_or(""), filter);
  if (dryRun) {
    std::println("What a sync of {} would do (nothing is changed):", pair.name);
  } else {
    std::println("Syncing {}…", pair.name);
  }
  const auto report = sync::run(pair.local, pairState(pair.name), remote,
                                {.include = filter, .allowMassDelete = force, .trashToDesktop = true, .dryRun = dryRun});
  for (const auto& event : report.events) {
    std::println("  {:<13} {}{}", sync::kindName(event.kind), event.path, event.detail.empty() ? "" : " — " + event.detail);
    if (!dryRun) {
      appendLog({0, pair.name, sync::kindName(event.kind), event.path, event.detail});
    }
  }
  if (!report.error.empty()) {
    std::println(stderr, "{}: {}", pair.name, report.error);
    appendLog({0, pair.name, "error", "", report.error});
    return 1;
  }
  if (dryRun) {
    std::println("{}: would upload {}, download {}, delete {}; {} on both sides to compare", pair.name, report.uploaded,
                 report.downloaded, report.deletedHere + report.deletedThere,
                 report.events.size() - static_cast<std::size_t>(report.uploaded + report.downloaded + report.deletedHere
                                                                + report.deletedThere));
    return 0;
  }
  std::println("{}: {} up, {} down, {} deleted, {} merged, {} conflicts", pair.name, report.uploaded,
               report.downloaded, report.deletedHere + report.deletedThere, report.merged, report.conflicts);
  return 0;
}

int followLog(const std::optional<std::string>& pair, std::size_t count, bool follow) {
  for (const auto& entry : readLog(count, pair)) {
    std::println("{}", formatEntry(entry, !pair));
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
      std::println("{}", formatEntry(entry, !pair));
    }
    std::fflush(stdout);
  }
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
  if (args[0] == "--version") {
    std::println("Navette {}", NAVETTE_VERSION);
    return 0;
  }
  const auto option = [&args](const std::string& name) {
    for (std::size_t i = 1; i + 1 < args.size(); ++i) {
      if (args[i] == name) {
        return std::optional<std::string>(args[i + 1]);
      }
    }
    return std::optional<std::string>();
  };
  const auto flag = [&args](const std::string& name) { return std::ranges::find(args, name) != args.end(); };
  const auto& command = args[0];
  try {
    if (command == "daemon") {
      return runDaemon();
    }
    if (command == "tui") {
      return runTui();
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
      if (args.size() < 4) {
        throw std::runtime_error("usage: navette add NAME LOCAL URL [--user USER]");
      }
      if (config.find(args[1])) {
        throw std::runtime_error(std::format("a pair called “{}” already exists", args[1]));
      }
      Pair pair{.name = args[1], .local = fs::absolute(expandHome(args[2])), .remote = args[3],
                .user = option("--user").value_or(""), .interval = std::stoi(option("--interval").value_or("120")),
                .hidden = flag("--hidden")};
      fs::create_directories(pair.local);
      config.pairs.push_back(pair);
      saveConfig(config);
      std::println("Added {}: {} ⇄ {}", pair.name, pair.local.string(), pair.remote);
      if (!flag("--no-login")) {
        login(pair);
      }
      request(pair.name, "sync");
      std::println("The daemon picks it up now; see it with: navette status");
      return 0;
    }
    if (command == "remove" && args.size() >= 2) {
      const auto pair = need(args[1]);
      std::erase_if(config.pairs, [&](const Pair& p) { return p.name == pair.name; });
      saveConfig(config);
      forgetPassword(pair);
      std::error_code error;
      fs::remove_all(pairState(pair.name), error);
      std::println("Removed {}. Its files stay where they are, here and on the server.", pair.name);
      return 0;
    }
    if (command == "login" && args.size() >= 2) {
      if (!login(need(args[1]))) {
        return 1;
      }
      request(args[1], "sync");
      return 0;
    }
    if (command == "list" || command == "status") {
      return printStatus(config);
    }
    if (command == "sync") {
      const bool force = flag("--force");
      if (flag("--dry-run")) {
        if (args.size() < 3 || args[1].starts_with("--")) {
          throw std::runtime_error("usage: navette sync NAME --dry-run");
        }
        return syncHere(need(args[1]), force, true);
      }
      std::optional<std::string> name;
      if (args.size() >= 2 && !args[1].starts_with("--")) {
        name = need(args[1]).name;
      }
      if (daemonRunning(readStatus())) {
        request(name.value_or("*"), force ? "force" : "sync");
        std::println("Asked the daemon to sync {}.", name.value_or("every pair"));
        return 0;
      }
      int result = 0;
      for (const auto& pair : config.pairs) {
        if (!name || pair.name == *name) {
          result |= syncHere(pair, force);
        }
      }
      return result;
    }
    if ((command == "pause" || command == "resume") && args.size() >= 2) {
      const auto& pair = need(args[1]);
      auto paused = readPaused();
      command == "pause" ? (void)paused.insert(pair.name) : (void)paused.erase(pair.name);
      writePaused(paused);
      request(pair.name, command);
      std::println("{} {}.", pair.name, command == "pause" ? "paused" : "resumed");
      return 0;
    }
    if (command == "log") {
      std::optional<std::string> name;
      if (args.size() >= 2 && !args[1].starts_with("-")) {
        name = need(args[1]).name;
      }
      return followLog(name, static_cast<std::size_t>(std::stoul(option("-n").value_or("40"))), flag("-f"));
    }
  } catch (const std::exception& error) {
    std::println(stderr, "navette: {}", error.what());
    return 1;
  }
  std::println(stderr, "navette: unknown command “{}”. Try navette help.", command);
  return 1;
}
