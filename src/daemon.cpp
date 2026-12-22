#include "daemon.h"

#include "config.h"
#include "journal.h"
#include "sync.h"

#include <gio/gio.h>
#include <glib-unix.h>
#include <glib.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <print>
#include <thread>
#include <utility>

namespace fs = std::filesystem;

namespace navette {
namespace {

constexpr std::uint32_t watchMask = IN_CLOSE_WRITE | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO
                                    | IN_DELETE_SELF | IN_ATTRIB;

// Progress shared by a running sync with the main loop, which copies it into status.json.
struct Live {
  std::mutex mutex;
  std::size_t done = 0;
  std::size_t total = 0;
  std::string current;
  bool changed = false;
};

// One folder pair: its watches, timers and the sync running for it.
struct Worker {
  std::shared_ptr<Live> live = std::make_shared<Live>();
  guint liveSource = 0;
  Pair pair;
  int fd = -1;
  guint ioSource = 0;
  guint debounce = 0;
  guint periodic = 0;
  std::map<int, std::string> watches; // watch descriptor -> folder relative to the pair's root
  bool running = false;
  bool again = false;
  bool force = false;
  unsigned run = 0; // which run is under way, so a late result never lands on a newer one
  std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
  std::thread thread;
};

class Daemon {
public:
  int run();

private:
  void load(const Config& config);
  void unload();
  void reload();
  void watchTree(Worker& worker, const std::string& relative);
  void onChange(Worker& worker);
  void schedule(Worker& worker, int seconds);
  void startSync(Worker& worker);
  void warn(const std::string& name, const sync::Report& report);
  void finishSync(const std::string& name, unsigned run, sync::Report report);
  void readRequests();
  void setState(const std::string& name, const std::string& state);
  Worker* find(const std::string& name);

  GMainLoop* m_loop = nullptr;
  Status m_status;
  std::set<std::string> m_paused;
  std::map<std::string, std::vector<std::string>> m_links; // per pair: links already in the log
  std::vector<std::unique_ptr<Worker>> m_workers;
  int m_controlFd = -1; // the requests folder and the config file
  guint m_controlSource = 0;
  int m_configWatch = -1;
  int m_requestWatch = -1;
  std::map<std::string, std::string> m_warned; // per pair: the problem last shown on the desktop
  std::map<std::string, std::int64_t> m_failing; // per pair: since when its runs fail
  unsigned m_runs = 0;
  std::string m_configError; // the last one logged, so an unchanged mistake is logged once
};

Worker* Daemon::find(const std::string& name) {
  for (auto& worker : m_workers) {
    if (worker->pair.name == name) {
      return worker.get();
    }
  }
  return nullptr;
}

void Daemon::setState(const std::string& name, const std::string& state) {
  m_status.pairs[name].state = state;
  m_status.updated = now();
  writeStatus(m_status);
}

void Daemon::watchTree(Worker& worker, const std::string& relative) {
  const auto folder = relative.empty() ? worker.pair.local : worker.pair.local / relative;
  const int wd = inotify_add_watch(worker.fd, folder.c_str(), watchMask);
  if (wd >= 0) {
    worker.watches[wd] = relative;
  }
  std::error_code error;
  for (const auto& entry : fs::directory_iterator(folder, fs::directory_options::skip_permission_denied, error)) {
    if (entry.is_directory(error) && !entry.is_symlink(error)) {
      const auto child = relative.empty() ? entry.path().filename().string()
                                          : relative + "/" + entry.path().filename().string();
      if (included(worker.pair, child + "/")) {
        watchTree(worker, child);
      }
    }
  }
}

void Daemon::onChange(Worker& worker) {
  std::array<char, 16384> buffer{};
  bool relevant = false;
  while (true) {
    const auto length = read(worker.fd, buffer.data(), buffer.size());
    if (length <= 0) {
      break;
    }
    for (char* at = buffer.data(); at < buffer.data() + length;) {
      const auto* event = reinterpret_cast<inotify_event*>(at);
      at += sizeof(inotify_event) + event->len;
      if (event->mask & IN_Q_OVERFLOW) {
        relevant = true; // too many to follow: sync looks at everything anyway
        continue;
      }
      const auto it = worker.watches.find(event->wd);
      if (it == worker.watches.end()) {
        continue;
      }
      if (event->mask & IN_IGNORED) {
        worker.watches.erase(it);
        continue;
      }
      if (event->len == 0) {
        continue;
      }
      const std::string name(event->name);
      const auto relative = it->second.empty() ? name : it->second + "/" + name;
      const bool folder = (event->mask & IN_ISDIR) != 0;
      if (!included(worker.pair, folder ? relative + "/" : relative)) {
        continue;
      }
      if (folder && (event->mask & (IN_CREATE | IN_MOVED_TO))) {
        watchTree(worker, relative);
      }
      relevant = true;
    }
  }
  if (relevant) {
    schedule(worker, 3); // let a burst of saves settle first
  }
}

void Daemon::schedule(Worker& worker, int seconds) {
  if (m_paused.contains(worker.pair.name)) {
    return;
  }
  if (worker.debounce) {
    g_source_remove(worker.debounce);
  }
  struct Ticket {
    Daemon* daemon;
    std::string name;
  };
  worker.debounce = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, static_cast<guint>(seconds), +[](gpointer data) -> gboolean {
    auto* ticket = static_cast<Ticket*>(data);
    if (auto* target = ticket->daemon->find(ticket->name)) {
      target->debounce = 0;
      ticket->daemon->startSync(*target);
    }
    return G_SOURCE_REMOVE;
  }, new Ticket{this, worker.pair.name}, +[](gpointer data) { delete static_cast<Ticket*>(data); });
}

void Daemon::startSync(Worker& worker) {
  if (m_paused.contains(worker.pair.name)) {
    return;
  }
  if (worker.running) {
    worker.again = true;
    return;
  }
  std::error_code error;
  if (!fs::is_directory(worker.pair.local, error)) {
    auto& status = m_status.pairs[worker.pair.name];
    if (status.lastError.empty() || !status.lastError.starts_with("The local folder")) {
      appendLog({0, worker.pair.name, "error", "", "The local folder does not exist: " + worker.pair.local.string()});
    }
    status.lastError = "The local folder does not exist: " + worker.pair.local.string();
    status.started = status.lastRun = now();
    setState(worker.pair.name, "error");
    sync::Report report;
    report.error = status.lastError;
    warn(worker.pair.name, report);
    return;
  }
  if (worker.watches.empty()) {
    watchTree(worker, ""); // the folder was away (an unplugged drive) and is back
  }
  if (worker.thread.joinable()) {
    worker.thread.join();
  }
  worker.running = true;
  worker.run = ++m_runs;
  m_status.pairs[worker.pair.name].started = now();
  setState(worker.pair.name, "syncing");
  const auto password = loadPassword(worker.pair).value_or(std::string{});
  const bool force = std::exchange(worker.force, false);
  // A few times a second, the progress goes into status.json for `navette status` and the TUI.
  struct Ticket {
    Daemon* daemon;
    std::string name;
  };
  worker.liveSource = g_timeout_add_full(G_PRIORITY_DEFAULT, 400, +[](gpointer data) -> gboolean {
    auto* ticket = static_cast<Ticket*>(data);
    auto* target = ticket->daemon->find(ticket->name);
    if (!target) {
      return G_SOURCE_REMOVE;
    }
    std::lock_guard lock(target->live->mutex);
    if (target->live->changed) {
      target->live->changed = false;
      auto& status = ticket->daemon->m_status.pairs[ticket->name];
      status.done = target->live->done;
      status.total = target->live->total;
      status.current = target->live->current;
      ticket->daemon->m_status.updated = now();
      writeStatus(ticket->daemon->m_status);
    }
    return G_SOURCE_CONTINUE;
  }, new Ticket{this, worker.pair.name}, +[](gpointer data) { delete static_cast<Ticket*>(data); });
  worker.thread = std::thread([this, pair = worker.pair, password, force, live = worker.live,
                               cancel = worker.cancel, run = worker.run] {
    sync::Report report;
    try {
      const auto filter = [pair](std::string_view path) { return included(pair, path); };
      sync::WebDav remote(pair.remote, pair.user, password, filter);
      remote.useListingCache(pairState(pair.name) / "listing.json", filterKey(pair));
      remote.setCancel(cancel.get());
      sync::Options options{.include = filter, .allowMassDelete = force, .trashToDesktop = true};
      options.identity = pairIdentity(pair);
      options.cancel = cancel.get();
      options.progress = [live](const sync::Progress& progress) {
        std::lock_guard lock(live->mutex);
        live->done = progress.done;
        live->total = progress.total;
        live->current = progress.path;
        live->changed = true;
      };
      report = sync::run(pair.local, pairState(pair.name), remote, options);
    } catch (const std::exception& failure) {
      report.error = failure.what();
    }
    struct Delivery {
      Daemon* daemon;
      std::string name;
      unsigned run;
      sync::Report report;
    };
    g_idle_add_full(G_PRIORITY_DEFAULT, +[](gpointer data) -> gboolean {
      auto* delivery = static_cast<Delivery*>(data);
      delivery->daemon->finishSync(delivery->name, delivery->run, std::move(delivery->report));
      return G_SOURCE_REMOVE;
    }, new Delivery{this, pair.name, run, std::move(report)}, +[](gpointer data) { delete static_cast<Delivery*>(data); });
  });
}

// A pair that needs a hand says so on the desktop, once: at once when deletions wait for a
// forced sync, and after half an hour of failed runs otherwise (a network drop passes by itself).
void Daemon::warn(const std::string& name, const sync::Report& report) {
  if (report.error.empty()) {
    m_warned.erase(name);
    m_failing.erase(name);
    return;
  }
  const auto since = m_failing.try_emplace(name, now()).first->second;
  const std::string problem = report.massDelete ? "deletions" : "failing";
  if ((!report.massDelete && now() - since < 30 * 60) || m_warned[name] == problem) {
    return;
  }
  // Kept for good: letting go of it at once would close it before the message is sent.
  static GDBusConnection* bus = nullptr;
  if (!bus && !(bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr))) {
    return;
  }
  g_dbus_connection_set_exit_on_close(bus, false);
  m_warned[name] = problem;
  gchar* body = g_markup_escape_text(report.error.c_str(), -1);
  const auto title = std::format("{}: {}", name, report.massDelete ? "deletions wait for you" : "sync is failing");
  GVariantBuilder actions;
  g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
  GVariantBuilder hints;
  g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&hints, "{sv}", "desktop-entry", g_variant_new_string("local.navette.Sync"));
  g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(2)); // stays until closed
  g_dbus_connection_call(bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                         "org.freedesktop.Notifications", "Notify",
                         g_variant_new("(susssasa{sv}i)", "Navette", 0U, "local.navette.Sync", title.c_str(), body,
                                       &actions, &hints, 0),
                         nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
  g_free(body);
}

void Daemon::finishSync(const std::string& name, unsigned run, sync::Report report) {
  // The file actions happened whatever became of the pair since: they always go in the log.
  for (const auto& notice : report.notices) {
    appendLog({0, name, "info", "", notice});
  }
  // Symbolic links are left out on every run: each goes in the log once.
  auto& logged = m_links[name];
  for (const auto& link : report.links) {
    if (!std::ranges::binary_search(logged, link)) {
      appendLog({0, name, "info", link, "symbolic link, not synced"});
    }
  }
  if (report.error.empty() || !report.links.empty()) {
    logged = std::move(report.links);
  }
  auto& status = m_status.pairs[name];
  const bool sameError = !report.error.empty() && report.error == status.lastError;
  for (const auto& event : report.events) {
    if (sameError && event.kind == sync::Event::Kind::Error) {
      continue; // already in the log from the last run
    }
    // Transfers say whether the file is new or changed, for colours in log and TUI.
    const bool transfer = event.kind == sync::Event::Kind::Upload || event.kind == sync::Event::Kind::Download;
    appendLog({0, name, sync::kindName(event.kind), event.path,
               transfer && event.detail.empty() ? std::string(event.created ? "new" : "edit") : event.detail});
  }
  const int changes = report.uploaded + report.downloaded + report.deletedHere + report.deletedThere + report.merged;
  if (changes > 0 || (!report.error.empty() && !sameError)) {
    appendLog({0, name, report.error.empty() ? "sync" : "error", "",
               report.error.empty()
                   ? std::format("{} up, {} down, {} deleted, {} merged, {} conflicts", report.uploaded,
                                 report.downloaded, report.deletedHere + report.deletedThere, report.merged,
                                 report.conflicts)
                   : report.error});
  }
  auto* worker = find(name);
  if (!worker || !worker->running || worker->run != run) {
    return; // a run of a pair since reloaded or removed
  }
  worker->running = false;
  if (worker->liveSource) {
    g_source_remove(worker->liveSource);
    worker->liveSource = 0;
  }
  status.done = 0;
  status.total = 0;
  status.current.clear();
  status.lastRun = now();
  status.uploaded = report.uploaded;
  status.downloaded = report.downloaded;
  status.deleted = report.deletedHere + report.deletedThere;
  status.conflicts = report.conflicts;
  status.lastError = report.error;
  if (report.error.empty() && !report.cancelled) {
    status.lastSync = status.lastRun;
  }
  const bool paused = m_paused.contains(name);
  setState(name, paused ? "paused" : report.error.empty() ? "idle" : "error");
  warn(name, report);
  // Files written by the sync itself show up as changes; another run settles them.
  if (std::exchange(worker->again, false)) {
    schedule(*worker, 2);
  } else if (!report.error.empty() && !report.massDelete && worker->pair.interval > 30) {
    schedule(*worker, 30); // the server may be back sooner than the next check
  }
}

void Daemon::load(const Config& config) {
  m_paused = readPaused();
  std::map<std::string, PairStatus> kept;
  for (const auto& pair : config.pairs) {
    kept[pair.name] = m_status.pairs.contains(pair.name) ? m_status.pairs[pair.name] : PairStatus{};
    kept[pair.name].state = m_paused.contains(pair.name) ? "paused" : "waiting";
    auto worker = std::make_unique<Worker>();
    worker->pair = pair;
    worker->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    std::error_code error;
    if (fs::is_directory(pair.local, error)) {
      watchTree(*worker, "");
    }
    struct Ticket {
      Daemon* daemon;
      std::string name;
    };
    GIOChannel* channel = g_io_channel_unix_new(worker->fd);
    worker->ioSource = g_io_add_watch_full(channel, G_PRIORITY_DEFAULT, G_IO_IN, +[](GIOChannel*, GIOCondition, gpointer data) -> gboolean {
      auto* ticket = static_cast<Ticket*>(data);
      if (auto* target = ticket->daemon->find(ticket->name)) {
        ticket->daemon->onChange(*target);
      }
      return G_SOURCE_CONTINUE;
    }, new Ticket{this, pair.name}, +[](gpointer data) { delete static_cast<Ticket*>(data); });
    g_io_channel_unref(channel);
    // The server is checked on the pair's interval; local changes do not wait for it.
    worker->periodic = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, static_cast<guint>(pair.interval), +[](gpointer data) -> gboolean {
      auto* ticket = static_cast<Ticket*>(data);
      if (auto* target = ticket->daemon->find(ticket->name)) {
        ticket->daemon->startSync(*target);
      }
      return G_SOURCE_CONTINUE;
    }, new Ticket{this, pair.name}, +[](gpointer data) { delete static_cast<Ticket*>(data); });
    m_workers.push_back(std::move(worker));
  }
  m_status.pairs = std::move(kept);
  m_status.updated = now();
  writeStatus(m_status);
  for (auto& worker : m_workers) {
    schedule(*worker, 1); // sync on start
  }
}

void Daemon::unload() {
  // Running syncs stop between files (a transfer under way is cut), so a reload or a stop
  // never waits for a long run to finish.
  for (auto& worker : m_workers) {
    worker->cancel->store(true);
  }
  for (auto& worker : m_workers) {
    for (const guint source : {worker->ioSource, worker->debounce, worker->periodic, worker->liveSource}) {
      if (source) {
        g_source_remove(source);
      }
    }
    if (worker->thread.joinable()) {
      worker->thread.join();
    }
    if (worker->fd >= 0) {
      close(worker->fd);
    }
  }
  m_workers.clear();
  // Results still queued for the old workers are logged and change nothing else.
}

void Daemon::reload() {
  // A mistake in the file keeps the pairs as they are: an edit in progress never stops syncing.
  Config config;
  try {
    config = loadConfig();
  } catch (const std::exception& error) {
    if (m_configError != error.what()) {
      m_configError = error.what();
      appendLog({0, "", "error", "", std::format("{}; keeping the pairs as they were", error.what())});
    }
    return;
  }
  m_configError.clear();
  appendLog({0, "", "info", "", "configuration reloaded"});
  unload();
  load(config);
}

void Daemon::readRequests() {
  // Drain the control watch, then act on every request file present.
  std::array<char, 4096> buffer{};
  bool reload = false;
  while (true) {
    const auto length = read(m_controlFd, buffer.data(), buffer.size());
    if (length <= 0) {
      break;
    }
    for (char* at = buffer.data(); at < buffer.data() + length;) {
      const auto* event = reinterpret_cast<inotify_event*>(at);
      at += sizeof(inotify_event) + event->len;
      if (event->wd == m_configWatch && event->len > 0 && std::string_view(event->name) == "config.toml") {
        reload = true;
      }
    }
  }
  // Read them all first: acting on one can take a while.
  std::vector<fs::path> files;
  std::error_code error;
  for (fs::directory_iterator it(requestsDir(), error); !error && it != fs::directory_iterator(); it.increment(error)) {
    files.push_back(it->path());
  }
  std::ranges::sort(files); // oldest first: names start with the time
  for (const auto& file : files) {
    gchar* data = nullptr;
    if (!g_file_get_contents(file.c_str(), &data, nullptr, nullptr)) {
      continue;
    }
    std::string text = data;
    g_free(data);
    fs::remove(file, error);
    const auto space = text.find(' ');
    const auto action = text.substr(0, space);
    auto name = space == std::string::npos ? std::string("*") : text.substr(space + 1);
    while (!name.empty() && (name.back() == '\n' || name.back() == ' ')) {
      name.pop_back();
    }
    if (action == "reload") {
      reload = true;
      continue;
    }
    if (action == "pause" || action == "resume") {
      m_paused = readPaused();
      for (auto& worker : m_workers) {
        const bool paused = m_paused.contains(worker->pair.name);
        if (paused && !worker->running) {
          setState(worker->pair.name, "paused");
        } else if (!paused && m_status.pairs[worker->pair.name].state == "paused") {
          setState(worker->pair.name, "waiting");
          schedule(*worker, 1);
        }
      }
      continue;
    }
    if (action != "sync" && action != "force") {
      continue;
    }
    for (auto& worker : m_workers) {
      if (name == "*" || worker->pair.name == name) {
        worker->force = worker->force || action == "force";
        startSync(*worker);
      }
    }
  }
  if (reload) {
    this->reload();
  }
}

int Daemon::run() {
  const auto running = readStatus();
  if (daemonRunning(running) && running.pid != getpid()) {
    std::println(stderr, "navette: the daemon is already running (pid {}).", running.pid);
    return 1;
  }
  fs::create_directories(requestsDir());
  fs::create_directories(configFile().parent_path());
  m_loop = g_main_loop_new(nullptr, FALSE);
  m_status = running;
  m_status.pid = getpid();
  // Requests from the CLI and edits to the config file wake the daemon.
  m_controlFd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  m_requestWatch = inotify_add_watch(m_controlFd, requestsDir().c_str(), IN_CLOSE_WRITE | IN_MOVED_TO);
  m_configWatch = inotify_add_watch(m_controlFd, configFile().parent_path().c_str(), IN_CLOSE_WRITE | IN_MOVED_TO);
  GIOChannel* channel = g_io_channel_unix_new(m_controlFd);
  m_controlSource = g_io_add_watch(channel, G_IO_IN, +[](GIOChannel*, GIOCondition, gpointer data) -> gboolean {
    static_cast<Daemon*>(data)->readRequests();
    return G_SOURCE_CONTINUE;
  }, this);
  g_io_channel_unref(channel);
  for (const int signal : {SIGTERM, SIGINT}) {
    g_unix_signal_add(signal, +[](gpointer loop) -> gboolean {
      g_main_loop_quit(static_cast<GMainLoop*>(loop));
      return G_SOURCE_REMOVE;
    }, m_loop);
  }
  g_unix_signal_add(SIGHUP, +[](gpointer data) -> gboolean {
    auto& daemon = *static_cast<Daemon*>(data);
    request("*", "reload");
    (void)daemon;
    return G_SOURCE_CONTINUE;
  }, this);
  appendLog({0, "", "info", "", std::format("daemon started (pid {})", getpid())});
  Config config;
  try {
    config = loadConfig();
  } catch (const std::exception& error) {
    m_configError = error.what();
    appendLog({0, "", "error", "", error.what()});
    std::println(stderr, "navette: {}", error.what());
  }
  load(config);
  readRequests(); // requests left while it was not running
  g_main_loop_run(m_loop);
  unload();
  m_status.pid = 0;
  for (auto& [name, pair] : m_status.pairs) {
    if (pair.state == "syncing" || pair.state == "waiting") {
      pair.state = "idle";
    }
  }
  writeStatus(m_status);
  appendLog({0, "", "info", "", "daemon stopped"});
  g_main_loop_unref(m_loop);
  return 0;
}

} // namespace

int runDaemon() {
  Daemon daemon;
  return daemon.run();
}

} // namespace navette
