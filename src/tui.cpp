#include "tui.h"

#include "config.h"
#include "journal.h"
#include "navette_config.h"
#include "sync.h"

#include <ncurses.h>

#include <algorithm>
#include <ctime>
#include <deque>
#include <format>
#include <map>
#include <string>

// Drawn like lazygit in the user's theme: the terminal's 16 colours come from Noctalia, so blue
// is the primary (focused borders), magenta the secondary (other borders), and the selected row
// sits on the palette's muted grey.

namespace navette {
namespace {

enum Ink : short { Default = 0, Red = 1, Green, Yellow, Blue, Magenta, Cyan, Soft, Grey };
constexpr short selectedOffset = 20; // pair N + offset: the same ink on the selection background

void ink(Ink colour, bool selected = false, attr_t extra = 0) {
  attrset(static_cast<attr_t>(COLOR_PAIR(colour + (selected ? selectedOffset : 0))) | extra);
}

void text(int y, int x, const std::string& value, Ink colour = Default, bool selected = false, attr_t extra = 0) {
  ink(colour, selected, extra);
  mvaddstr(y, x, value.c_str());
  attrset(A_NORMAL);
}

// Columns of a UTF-8 string (one per character: enough for these symbols).
int columnsOf(const std::string& value) {
  int count = 0;
  for (const unsigned char c : value) {
    count += (c & 0xC0) != 0x80;
  }
  return count;
}

std::string fit(const std::string& value, int width, bool keepEnd = false) {
  if (width <= 0) return {};
  if (columnsOf(value) <= width) return value;
  if (width == 1) return "…";
  // Cut on character boundaries; paths keep their end, where the name is.
  std::vector<std::size_t> starts;
  for (std::size_t i = 0; i < value.size(); ++i) {
    if ((static_cast<unsigned char>(value[i]) & 0xC0) != 0x80) starts.push_back(i);
  }
  const auto keep = static_cast<std::size_t>(width - 1);
  if (keepEnd) return "…" + value.substr(starts[starts.size() - keep]);
  return value.substr(0, starts[keep]) + "…";
}

std::string ago(std::int64_t time) {
  if (time == 0) return "never";
  const auto seconds = now() - time;
  if (seconds < 60) return "just now";
  if (seconds < 3600) return std::format("{}m ago", seconds / 60);
  if (seconds < 86400) return std::format("{}h ago", seconds / 3600);
  return std::format("{}d ago", seconds / 86400);
}

std::string clock(std::int64_t time) {
  const auto t = static_cast<std::time_t>(time);
  std::tm local{};
  localtime_r(&t, &local);
  return std::format("{:02}-{:02} {:02}:{:02}", local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min);
}

std::string home(const std::filesystem::path& path) {
  const std::string root = getenv("HOME") ? getenv("HOME") : "";
  auto value = path.string();
  return !root.empty() && value.starts_with(root) ? "~" + value.substr(root.size()) : value;
}

// A panel frame: "┌[1]─Title───┐", focused in blue and bold, otherwise magenta.
void frame(int y, int x, int height, int width, int number, const std::string& title, bool focused,
           const std::string& counter = {}) {
  const Ink colour = focused ? Blue : Magenta;
  ink(colour, false, focused ? A_BOLD : 0);
  mvhline(y, x + 1, ACS_HLINE, width - 2);
  mvhline(y + height - 1, x + 1, ACS_HLINE, width - 2);
  mvvline(y + 1, x, ACS_VLINE, height - 2);
  mvvline(y + 1, x + width - 1, ACS_VLINE, height - 2);
  mvaddch(y, x, ACS_ULCORNER);
  mvaddch(y, x + width - 1, ACS_URCORNER);
  mvaddch(y + height - 1, x, ACS_LLCORNER);
  mvaddch(y + height - 1, x + width - 1, ACS_LRCORNER);
  mvaddstr(y, x + 1, std::format("[{}]", number).c_str());
  mvaddch(y, x + 4, ACS_HLINE);
  mvaddstr(y, x + 5, fit(title, width - 8).c_str());
  if (!counter.empty()) {
    mvaddstr(y + height - 1, x + width - 2 - columnsOf(counter), counter.c_str());
  }
  attrset(A_NORMAL);
}

// "Folder/Sub/" grey, "name" bold: the file name stands out.
void pathAt(int y, int x, const std::string& path, int width, bool selected = false) {
  const auto shown = fit(path, width, true);
  const auto slash = shown.rfind('/');
  if (slash == std::string::npos) {
    text(y, x, shown, Default, selected, A_BOLD);
    return;
  }
  text(y, x, shown.substr(0, slash + 1), Grey, selected);
  text(y, x + columnsOf(shown.substr(0, slash + 1)), shown.substr(slash + 1), Default, selected, A_BOLD);
}

struct Badge {
  const char* glyph;
  const char* word;
  Ink colour;
};

Badge badgeFor(const LogEntry& entry) {
  const bool created = entry.message == "new";
  if (entry.kind == "download") return {"↓", created ? "new" : "edit", created ? Green : Yellow};
  if (entry.kind == "upload") return {"↑", created ? "new" : "edit", created ? Green : Yellow};
  if (entry.kind == "deleted-here" || entry.kind == "deleted-there") return {"✗", "del", Red};
  if (entry.kind == "merged") return {"⇄", "merge", Magenta};
  if (entry.kind == "conflict") return {"!", "both", Yellow};
  if (entry.kind == "error") return {"✗", "error", Red};
  if (entry.kind == "sync") return {"✓", "sync", Green};
  return {"·", "info", Grey};
}

class Tui {
public:
  int run();

private:
  void reload();
  void draw();
  void key(int ch);
  void mouse();
  const Pair* selected() const;
  std::string stateOf(const Pair& pair) const;
  const std::vector<sync::Conflict>& conflictsOf(const Pair& pair);
  void resolve(bool useCopy);
  void notice(std::string value) {
    m_notice = std::move(value);
    m_noticeUntil = now() + 4;
  }

  Config m_config;
  std::string m_configError;
  Status m_status;
  std::set<std::string> m_paused;
  std::deque<LogEntry> m_log;
  std::uintmax_t m_logOffset = 0;
  bool m_logLoaded = false;
  std::size_t m_selected = 0;
  bool m_activityFocused = false;
  bool m_allActivity = false;
  int m_scroll = 0;
  bool m_confirmForce = false;
  // The conflict copies of each pair, found again after each of its runs; one list is open in
  // the right panel with `c`, and a settling waits for `y`.
  std::map<std::string, std::pair<std::int64_t, std::vector<sync::Conflict>>> m_conflicts;
  bool m_conflictsOpen = false;
  std::size_t m_conflict = 0;
  int m_confirmResolve = 0; // 1: keep the file, 2: use the copy
  std::string m_notice;
  std::int64_t m_noticeUntil = 0;
  bool m_quit = false;
  // Where the last frame put the panels, for mouse hits.
  int m_left = 0;
  int m_pairsTop = 0;
  int m_pairsRows = 0;
};

const Pair* Tui::selected() const {
  return m_selected < m_config.pairs.size() ? &m_config.pairs[m_selected] : nullptr;
}

std::string Tui::stateOf(const Pair& pair) const {
  if (m_paused.contains(pair.name)) return "paused";
  const auto it = m_status.pairs.find(pair.name);
  return it == m_status.pairs.end() ? "waiting" : it->second.state;
}

const std::vector<sync::Conflict>& Tui::conflictsOf(const Pair& pair) {
  const auto it = m_status.pairs.find(pair.name);
  const auto run = it == m_status.pairs.end() ? 0 : it->second.lastRun;
  const auto known = m_conflicts.find(pair.name);
  if (known != m_conflicts.end() && known->second.first == run) {
    return known->second.second;
  }
  std::error_code error;
  auto& cached = m_conflicts[pair.name];
  cached = {run, std::filesystem::is_directory(pair.local, error)
                     ? sync::conflicts(pair.local, [&pair](std::string_view path) { return included(pair, path); })
                     : std::vector<sync::Conflict>{}};
  return cached.second;
}

void Tui::resolve(bool useCopy) {
  const auto* pair = selected();
  if (!pair) return;
  const auto& list = conflictsOf(*pair);
  if (m_conflict >= list.size()) return;
  const auto conflict = list[m_conflict];
  try {
    sync::resolveConflict(pair->local, conflict, useCopy);
    notice(useCopy ? "✓ " + conflict.original + " now holds the copy; the old file is in the Trash."
                   : "✓ Kept " + conflict.original + "; the copy is in the Trash.");
  } catch (const std::exception& error) {
    notice(std::string("✗ ") + error.what());
  }
  m_conflicts.erase(pair->name); // found again
}

void Tui::reload() {
  try {
    m_config = loadConfig();
    m_configError.clear();
  } catch (const std::exception& error) {
    m_configError = error.what();
  }
  m_status = readStatus();
  m_paused = readPaused();
  if (!m_logLoaded) {
    for (auto& entry : readLog(2000)) {
      m_log.push_back(std::move(entry));
    }
    std::error_code error;
    const auto file = stateDir() / "log.jsonl";
    m_logOffset = std::filesystem::exists(file, error) ? std::filesystem::file_size(file, error) : 0;
    m_logLoaded = true;
  } else {
    for (auto& entry : readLogSince(m_logOffset)) {
      m_log.push_back(std::move(entry));
    }
  }
  while (m_log.size() > 2000) {
    m_log.pop_front();
  }
  if (!m_config.pairs.empty()) {
    m_selected = std::min(m_selected, m_config.pairs.size() - 1);
  }
}

void Tui::draw() {
  erase();
  int rows = 0;
  int cols = 0;
  getmaxyx(stdscr, rows, cols);
  if (rows < 12 || cols < 60) {
    text(0, 0, "Make the terminal larger for navette tui.", Yellow);
    return;
  }
  const int left = std::clamp(cols * 36 / 100, 36, 64);
  const int right = cols - left;
  m_left = left;
  const int body = rows - 1;
  const bool running = daemonRunning(m_status);

  // [1] Status: the daemon, like lazygit's repository line.
  frame(0, 0, 3, left, 1, "Status", false);
  if (running) {
    text(1, 2, "✓", Green);
    text(1, 4, "navette", Default, false, A_BOLD);
    text(1, 12, fit(std::format("→ running · pid {}", m_status.pid), left - 14), Soft);
  } else {
    text(1, 2, "✗", Red);
    text(1, 4, "navette", Default, false, A_BOLD);
    text(1, 12, fit("→ stopped: systemctl --user start navette", left - 14), Yellow);
  }

  // [2] Pairs.
  const int pairsTop = 3;
  const int pairsHeight = std::clamp(static_cast<int>(m_config.pairs.size()) + 2, 4, (body - 3) / 2);
  m_pairsTop = pairsTop;
  m_pairsRows = pairsHeight - 2;
  frame(pairsTop, 0, pairsHeight, left, 2, "Pairs", !m_activityFocused,
        m_config.pairs.empty() ? "" : std::format("{} of {}", m_selected + 1, m_config.pairs.size()));
  if (m_config.pairs.empty()) {
    text(pairsTop + 1, 2, fit("navette add NAME DIR URL --user USER", left - 4), Soft);
  }
  for (std::size_t i = 0; i < m_config.pairs.size() && static_cast<int>(i) < pairsHeight - 2; ++i) {
    const auto& pair = m_config.pairs[i];
    const auto state = stateOf(pair);
    const bool chosen = i == m_selected;
    const int y = pairsTop + 1 + static_cast<int>(i);
    if (chosen) {
      ink(Default, true);
      mvhline(y, 1, ' ', left - 2);
    }
    const auto [glyph, colour] = state == "idle"      ? std::pair{"●", Green}
                                 : state == "syncing" ? std::pair{"◌", Yellow}
                                 : state == "error"   ? std::pair{"✗", Red}
                                 : state == "paused"  ? std::pair{"‖", Grey}
                                                      : std::pair{"…", Grey};
    text(y, 2, glyph, colour, chosen);
    text(y, 4, fit(pair.name, left - 20), Default, chosen, chosen ? A_BOLD : 0);
    const auto it = m_status.pairs.find(pair.name);
    std::string side = state == "syncing" && it != m_status.pairs.end() && it->second.total
                           ? std::format("{}/{}", it->second.done, it->second.total)
                           : state == "paused" ? "paused"
                           : it == m_status.pairs.end() ? "never"
                                                        : ago(it->second.lastSync);
    text(y, left - 2 - columnsOf(side), side, state == "syncing" ? Yellow : Soft, chosen);
  }

  // [3] Details of the selected pair, with a live bar while it syncs.
  const int detailsTop = pairsTop + pairsHeight;
  const int detailsHeight = body - detailsTop;
  frame(detailsTop, 0, detailsHeight, left, 3, "Details", false);
  if (const auto* pair = selected()) {
    const auto it = m_status.pairs.find(pair->name);
    int y = detailsTop + 1;
    const int limit = detailsTop + detailsHeight - 1;
    const auto line = [&](const std::string& label, const std::string& value, Ink colour = Default) {
      if (y >= limit) return;
      text(y, 2, label, Grey);
      text(y, 11, fit(value, left - 13), colour);
      ++y;
    };
    line("local", home(pair->local), Blue);
    line("server", pair->remote, Cyan);
    line("user", pair->user.empty() ? "—" : pair->user);
    line("checks", std::format("every {}s · and on change", pair->interval), Soft);
    line("hidden", pair->hidden ? "synced" : "left out", Soft);
    if (const auto count = conflictsOf(*pair).size()) {
      line("conflicts", std::format("{} to settle · c shows them", count), Yellow);
    }
    if (!pair->ignore.empty()) {
      std::string patterns;
      for (const auto& pattern : pair->ignore) patterns += (patterns.empty() ? "" : " ") + pattern;
      line("ignore", patterns, Soft);
    }
    if (it != m_status.pairs.end()) {
      const auto& s = it->second;
      ++y;
      if (s.state == "syncing" && s.total > 0 && y + 1 < limit) {
        const int cells = left - 16;
        const auto filled = static_cast<int>(static_cast<double>(s.done) / static_cast<double>(s.total) * cells);
        std::string full;
        std::string empty;
        for (int i = 0; i < cells; ++i) (i < filled ? full : empty) += i < filled ? "█" : "░";
        text(y, 2, full, Blue);
        text(y, 2 + filled, empty, Grey);
        text(y, 3 + cells, std::format("{}/{}", s.done, s.total), Soft);
        ++y;
        if (y < limit) {
          pathAt(y, 2, s.current, left - 4);
          ++y;
        }
      } else if (s.lastRun) {
        line("last run", clock(s.lastRun), Soft);
        if (y < limit) {
          int x = 11;
          const auto part = [&](const std::string& value, Ink colour) {
            text(y, x, value, colour);
            x += columnsOf(value) + 2;
          };
          text(y, 2, "changes", Grey);
          part(std::format("↓{}", s.downloaded), s.downloaded ? Cyan : Grey);
          part(std::format("↑{}", s.uploaded), s.uploaded ? Blue : Grey);
          part(std::format("✗{}", s.deleted), s.deleted ? Red : Grey);
          part(std::format("!{}", s.conflicts), s.conflicts ? Yellow : Grey);
          ++y;
        }
      }
      if (!s.lastError.empty() && y < limit) {
        ++y;
        // The error wraps over the lines left.
        std::string rest = s.lastError;
        while (!rest.empty() && y < limit) {
          const auto piece = fit(rest, left - 4);
          text(y++, 2, piece, Red);
          rest = rest.size() > piece.size() && !piece.ends_with("…") ? rest.substr(piece.size())
                 : piece.ends_with("…") ? rest.substr(piece.size() - 3) : std::string{};
        }
      }
    }
  }
  if (!m_configError.empty()) {
    text(detailsTop + detailsHeight - 2, 2, fit("config: " + m_configError, left - 4), Red);
  }

  const auto* pair = selected();
  if (m_conflictsOpen && pair) {
    // [4] Conflicts of the selected pair: each copy and the file it belongs to.
    const auto& list = conflictsOf(*pair);
    m_conflict = list.empty() ? 0 : std::min(m_conflict, list.size() - 1);
    const int capacity = body - 2;
    m_scroll = std::clamp(m_scroll, std::max(0, static_cast<int>(m_conflict) - capacity + 1), static_cast<int>(m_conflict));
    frame(0, left, body, right, 4, "Conflicts - " + pair->name, true,
          list.empty() ? "" : std::format("{} of {}", m_conflict + 1, list.size()));
    for (int row = 0; row < capacity && m_scroll + row < static_cast<int>(list.size()); ++row) {
      const auto index = static_cast<std::size_t>(m_scroll + row);
      const bool chosen = index == m_conflict;
      const int y = 1 + row;
      if (chosen) {
        ink(Default, true);
        mvhline(y, left + 1, ' ', right - 2);
      }
      text(y, left + 2, "!", Yellow, chosen, A_BOLD);
      const int room = right - 6;
      const auto of = "  of " + list[index].original.substr(list[index].original.rfind('/') + 1);
      const int name = std::max(room / 2, room - columnsOf(of));
      pathAt(y, left + 4, list[index].copy, name, chosen);
      text(y, left + 4 + columnsOf(fit(list[index].copy, name, true)), fit(of, room - name), Grey, chosen);
    }
    if (list.empty()) {
      text(1, left + 2, "No conflict copies. Each one shows here until it is settled.", Soft);
    }
  } else {
    // [4] Activity, newest first.
    const bool all = m_allActivity || !pair;
    std::vector<const LogEntry*> shown;
    for (auto it = m_log.rbegin(); it != m_log.rend(); ++it) {
      if (all || it->pair == pair->name) shown.push_back(&*it);
    }
    const int capacity = body - 2;
    m_scroll = std::clamp(m_scroll, 0, std::max(0, static_cast<int>(shown.size()) - capacity));
    frame(0, left, body, right, 4, all ? "Activity - all pairs" : "Activity - " + pair->name, m_activityFocused,
          shown.empty() ? "" : std::format("{} of {}", m_scroll + 1, shown.size()));
    for (int row = 0; row < capacity && m_scroll + row < static_cast<int>(shown.size()); ++row) {
      const auto& entry = *shown[static_cast<std::size_t>(m_scroll + row)];
      const auto badge = badgeFor(entry);
      const int y = 1 + row;
      int x = left + 2;
      text(y, x, clock(entry.time), Grey);
      x += 13;
      if (all) {
        text(y, x, fit(entry.pair.empty() ? "navette" : entry.pair, 8), Magenta);
        x += 9;
      }
      text(y, x, badge.glyph, badge.colour, false, A_BOLD);
      text(y, x + 2, badge.word, badge.colour);
      x += 8;
      const int room = left + right - 2 - x;
      if (entry.path.empty()) {
        text(y, x, fit(entry.message, room), entry.kind == "error" ? Red : Soft);
      } else {
        pathAt(y, x, entry.path, room);
        if (entry.message != "new" && entry.message != "edit" && !entry.message.empty()) {
          const int used = columnsOf(fit(entry.path, room, true));
          text(y, x + used + 2, fit(entry.message, room - used - 2), entry.kind == "error" ? Red : Grey);
        }
      }
    }
    if (shown.empty()) {
      text(1, left + 2, "Nothing yet. Each change shows here as it syncs.", Soft);
    }
  }

  // Key hints, lazygit style: "Action: key | …", the version on the right.
  if (m_confirmForce) {
    text(rows - 1, 0, fit(" Force sync may delete many files on one side. y to go ahead, any other key to cancel.", cols), Yellow, false, A_BOLD);
  } else if (m_confirmResolve) {
    text(rows - 1, 0, fit(m_confirmResolve == 1 ? " Keep the file and move the copy to the Trash? y to go ahead, any other key to cancel."
                                                : " Put the copy in the file's place (the file goes to the Trash)? y to go ahead, any other key to cancel.",
                          cols), Yellow, false, A_BOLD);
  } else if (now() < m_noticeUntil) {
    text(rows - 1, 1, fit(m_notice, cols - 2), Green);
  } else {
    int x = 1;
    using Hint = std::pair<const char*, const char*>;
    static const std::vector<Hint> normal{{"Sync", "s"}, {"Sync all", "S"}, {"Pause", "p"}, {"Force", "f"},
                                          {"Conflicts", "c"}, {"All pairs", "a"}, {"Panel", "tab"}, {"Reload", "r"},
                                          {"Quit", "q"}};
    static const std::vector<Hint> settling{{"Keep file", "x"}, {"Use copy", "u"}, {"Sync", "s"},
                                            {"Back", "c"}, {"Quit", "q"}};
    for (const auto& [action, keyName] : m_conflictsOpen ? settling : normal) {
      const auto piece = std::format("{}: ", action);
      if (x + columnsOf(piece) + 6 > cols - 16) break;
      text(rows - 1, x, piece, Blue);
      x += columnsOf(piece);
      text(rows - 1, x, keyName, Blue, false, A_BOLD);
      x += columnsOf(keyName);
      text(rows - 1, x, " | ", Grey);
      x += 3;
    }
    const auto version = std::format("navette {}", NAVETTE_VERSION);
    text(rows - 1, cols - 1 - columnsOf(version), version, Magenta);
  }
}

void Tui::key(int ch) {
  if (m_confirmForce) {
    m_confirmForce = false;
    if ((ch == 'y' || ch == 'Y') && selected()) {
      request(selected()->name, "force");
      notice("Force sync asked for " + selected()->name + ".");
    }
    return;
  }
  if (m_confirmResolve) {
    const bool useCopy = m_confirmResolve == 2;
    m_confirmResolve = 0;
    if (ch == 'y' || ch == 'Y') {
      resolve(useCopy);
    }
    return;
  }
  const auto* pair = selected();
  if (m_conflictsOpen) {
    switch (ch) {
    case KEY_UP:
    case 'k':
      if (m_conflict > 0) --m_conflict;
      return;
    case KEY_DOWN:
    case 'j': ++m_conflict; return; // kept in range when drawn
    case 'x':
    case 'u':
      if (pair && m_conflict < conflictsOf(*pair).size()) m_confirmResolve = ch == 'x' ? 1 : 2;
      return;
    case 'c':
    case 27:
      m_conflictsOpen = false;
      m_scroll = 0;
      return;
    case '\t':
    case KEY_BTAB:
    case 'a':
    case 'f':
    case 'p':
    case KEY_PPAGE:
    case KEY_NPAGE: return; // not while settling
    default: break;
    }
  }
  switch (ch) {
  case KEY_MOUSE: mouse(); break;
  case 'q':
  case 27: m_quit = true; break;
  case '\t':
  case KEY_BTAB: m_activityFocused = !m_activityFocused; break;
  case KEY_UP:
  case 'k':
    if (m_activityFocused) {
      m_scroll = std::max(0, m_scroll - 1);
    } else if (m_selected > 0) {
      --m_selected;
      m_scroll = 0;
    }
    break;
  case KEY_DOWN:
  case 'j':
    if (m_activityFocused) {
      ++m_scroll;
    } else if (m_selected + 1 < m_config.pairs.size()) {
      ++m_selected;
      m_scroll = 0;
    }
    break;
  case KEY_PPAGE: m_scroll = std::max(0, m_scroll - 10); break;
  case KEY_NPAGE: m_scroll += 10; break;
  case 's':
    if (pair) {
      request(pair->name, "sync");
      notice("✓ Sync asked for " + pair->name + (daemonRunning(m_status) ? "." : " (start the daemon to run it)."));
    }
    break;
  case 'S':
    request("*", "sync");
    notice("✓ Sync asked for every pair.");
    break;
  case 'f':
    if (pair) m_confirmForce = true;
    break;
  case 'p':
    if (pair) {
      auto paused = readPaused();
      const bool pause = !paused.contains(pair->name);
      pause ? (void)paused.insert(pair->name) : (void)paused.erase(pair->name);
      writePaused(paused);
      request(pair->name, pause ? "pause" : "resume");
      notice(pair->name + (pause ? " paused." : " resumed."));
    }
    break;
  case 'a':
    m_allActivity = !m_allActivity;
    m_scroll = 0;
    break;
  case 'c':
    if (pair) {
      m_conflictsOpen = true;
      m_conflicts.erase(pair->name); // look again now
      m_conflict = 0;
      m_scroll = 0;
    }
    break;
  case 'r':
    request("*", "reload");
    notice("✓ Asked the daemon to reload the config.");
    break;
  default: break;
  }
}

// A click on a pair selects it and a click on Activity focuses it; the wheel scrolls the panel
// under the pointer.
void Tui::mouse() {
  MEVENT event{};
  if (getmouse(&event) != OK) return;
  const bool onActivity = event.x >= m_left;
  const int wheel = event.bstate & BUTTON4_PRESSED ? -1 : event.bstate & BUTTON5_PRESSED ? 1 : 0;
  if (wheel != 0) {
    m_activityFocused = onActivity;
    key(wheel < 0 ? KEY_UP : KEY_DOWN);
    return;
  }
  if (!(event.bstate & (BUTTON1_CLICKED | BUTTON1_PRESSED))) return;
  if (m_conflictsOpen) {
    if (onActivity && event.y >= 1) m_conflict = static_cast<std::size_t>(m_scroll + event.y - 1);
    return;
  }
  m_activityFocused = onActivity;
  const int row = event.y - m_pairsTop - 1;
  if (!onActivity && row >= 0 && row < m_pairsRows && static_cast<std::size_t>(row) < m_config.pairs.size()) {
    if (m_selected != static_cast<std::size_t>(row)) m_scroll = 0;
    m_selected = static_cast<std::size_t>(row);
  }
}

int Tui::run() {
  initscr();
  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  mousemask(BUTTON1_CLICKED | BUTTON1_PRESSED | BUTTON4_PRESSED | BUTTON5_PRESSED, nullptr);
  mouseinterval(0);
  curs_set(0);
  set_escdelay(25);
  if (has_colors()) {
    start_color();
    use_default_colors();
    // The terminal's own colours: Noctalia's palette in the user's kitty.
    const short inks[] = {COLOR_RED, COLOR_GREEN, COLOR_YELLOW, COLOR_BLUE, COLOR_MAGENTA, COLOR_CYAN, COLOR_WHITE, 8};
    const short selection = COLORS >= 16 ? 0 : COLOR_BLACK; // a muted row under the selection
    for (short i = 0; i < 8; ++i) {
      init_pair(static_cast<short>(i + 1), inks[i], -1);
      init_pair(static_cast<short>(i + 1 + selectedOffset), inks[i], COLORS >= 16 ? 8 : selection);
    }
    init_pair(selectedOffset, -1, COLORS >= 16 ? 8 : selection);
  }
  timeout(500); // live progress
  reload();
  while (!m_quit) {
    draw();
    wrefresh(stdscr);
    const int ch = getch();
    if (ch != ERR && ch != KEY_RESIZE) {
      key(ch);
    }
    reload();
  }
  endwin();
  return 0;
}

} // namespace

int runTui() {
  Tui tui;
  return tui.run();
}

} // namespace navette
