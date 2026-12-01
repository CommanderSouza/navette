#include "tui.h"

#include "config.h"
#include "journal.h"

#include <ncurses.h>

#include <algorithm>
#include <ctime>
#include <deque>
#include <format>
#include <string>

namespace navette {
namespace {

enum Colour : short { Ok = 1, Busy, Bad, Accent, Merge, Down, Dim };

struct Mark {
  const char* glyph;
  short colour;
};

Mark stateMark(const std::string& state) {
  if (state == "idle") return {"●", Ok};
  if (state == "syncing") return {"◌", Busy};
  if (state == "waiting") return {"…", Dim};
  if (state == "paused") return {"‖", Dim};
  if (state == "error") return {"✗", Bad};
  return {"?", Dim};
}

Mark kindMark(const std::string& kind) {
  if (kind == "upload") return {"↑", Accent};
  if (kind == "download") return {"↓", Down};
  if (kind == "deleted-here" || kind == "deleted-there") return {"✗", Bad};
  if (kind == "merged") return {"⇄", Merge};
  if (kind == "conflict") return {"!", Busy};
  if (kind == "error") return {"✗", Bad};
  if (kind == "sync") return {"✓", Ok};
  return {"·", Dim};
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

// Text cut to fit `width` columns (by bytes, adjusted to whole UTF-8 characters).
std::string fit(const std::string& text, int width) {
  if (width <= 0) return {};
  int columns = 0;
  std::size_t i = 0;
  while (i < text.size()) {
    const auto c = static_cast<unsigned char>(text[i]);
    const std::size_t step = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (columns + 1 > width) {
      return text.substr(0, i);
    }
    i += step;
    ++columns;
  }
  return text;
}

void frame(int y, int x, int height, int width, const std::string& title, bool focused) {
  attron(COLOR_PAIR(focused ? Accent : Dim));
  mvhline(y, x + 1, ACS_HLINE, width - 2);
  mvhline(y + height - 1, x + 1, ACS_HLINE, width - 2);
  mvvline(y + 1, x, ACS_VLINE, height - 2);
  mvvline(y + 1, x + width - 1, ACS_VLINE, height - 2);
  mvaddch(y, x, ACS_ULCORNER);
  mvaddch(y, x + width - 1, ACS_URCORNER);
  mvaddch(y + height - 1, x, ACS_LLCORNER);
  mvaddch(y + height - 1, x + width - 1, ACS_LRCORNER);
  attroff(COLOR_PAIR(focused ? Accent : Dim));
  attron(A_BOLD | COLOR_PAIR(focused ? Accent : 0));
  mvaddstr(y, x + 2, (" " + title + " ").c_str());
  attroff(A_BOLD | COLOR_PAIR(focused ? Accent : 0));
}

class Tui {
public:
  int run();

private:
  void reload();
  void draw();
  void key(int ch);
  const Pair* selected() const;
  void notice(std::string text) { m_notice = std::move(text); m_noticeUntil = now() + 4; }

  Config m_config;
  std::string m_configError;
  Status m_status;
  std::set<std::string> m_paused;
  std::deque<LogEntry> m_log;
  std::uintmax_t m_logOffset = 0;
  std::size_t m_selected = 0;
  bool m_activityFocused = false;
  bool m_allActivity = false;
  int m_scroll = 0;
  bool m_confirmForce = false;
  std::string m_notice;
  std::int64_t m_noticeUntil = 0;
  bool m_quit = false;
};

const Pair* Tui::selected() const {
  return m_selected < m_config.pairs.size() ? &m_config.pairs[m_selected] : nullptr;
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
  if (m_logOffset == 0) {
    for (auto& entry : readLog(2000)) {
      m_log.push_back(std::move(entry));
    }
    std::error_code error;
    const auto file = stateDir() / "log.jsonl";
    m_logOffset = std::filesystem::exists(file, error) ? std::filesystem::file_size(file, error) : 1;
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
  if (rows < 10 || cols < 50) {
    mvaddstr(0, 0, "The terminal is too small for navette tui.");
    return;
  }
  // Title bar.
  const bool running = daemonRunning(m_status);
  attron(A_REVERSE);
  mvhline(0, 0, ' ', cols);
  mvaddstr(0, 1, " Navette ");
  const auto daemon = running ? std::format("daemon running · pid {}", m_status.pid)
                              : std::string("daemon not running — systemctl --user enable --now navette");
  mvaddstr(0, 11, fit(daemon, cols - 12).c_str());
  attroff(A_REVERSE);

  const int left = std::clamp(cols * 38 / 100, 34, 60);
  const int body = rows - 2;
  const int pairsHeight = std::clamp(static_cast<int>(m_config.pairs.size()) + 2, 4, body / 2);

  // Pairs.
  frame(1, 0, pairsHeight, left, "Pairs", !m_activityFocused);
  if (m_config.pairs.empty()) {
    attron(COLOR_PAIR(Dim));
    mvaddstr(2, 2, fit("No pairs: navette add NAME DIR URL", left - 4).c_str());
    attroff(COLOR_PAIR(Dim));
  }
  for (std::size_t i = 0; i < m_config.pairs.size() && static_cast<int>(i) < pairsHeight - 2; ++i) {
    const auto& pair = m_config.pairs[i];
    const auto it = m_status.pairs.find(pair.name);
    const auto state = m_paused.contains(pair.name) ? std::string("paused")
                       : it == m_status.pairs.end() ? std::string("waiting")
                                                    : it->second.state;
    const auto mark = stateMark(state);
    const int y = 2 + static_cast<int>(i);
    if (i == m_selected) {
      attron(A_REVERSE);
      mvhline(y, 1, ' ', left - 2);
    }
    attron(COLOR_PAIR(mark.colour));
    mvaddstr(y, 2, mark.glyph);
    attroff(COLOR_PAIR(mark.colour));
    mvaddstr(y, 4, fit(pair.name, left - 18).c_str());
    const auto when = it == m_status.pairs.end() ? std::string("never") : ago(it->second.lastSync);
    mvaddstr(y, left - 2 - static_cast<int>(when.size()), when.c_str());
    if (i == m_selected) {
      attroff(A_REVERSE);
    }
  }

  // Details of the selected pair.
  const int detailsTop = 1 + pairsHeight;
  const int detailsHeight = body - pairsHeight;
  frame(detailsTop, 0, detailsHeight, left, "Details", false);
  if (const auto* pair = selected()) {
    const auto it = m_status.pairs.find(pair->name);
    int y = detailsTop + 1;
    const auto line = [&](const std::string& label, const std::string& value, short colour = 0) {
      if (y >= detailsTop + detailsHeight - 1) return;
      attron(COLOR_PAIR(Dim));
      mvaddstr(y, 2, label.c_str());
      attroff(COLOR_PAIR(Dim));
      if (colour) attron(COLOR_PAIR(colour));
      mvaddstr(y, 12, fit(value, left - 14).c_str());
      if (colour) attroff(COLOR_PAIR(colour));
      ++y;
    };
    line("Local", pair->local.string());
    line("Server", pair->remote);
    line("User", pair->user.empty() ? "—" : pair->user);
    line("Checks", std::format("every {} s, and on every change", pair->interval));
    line("Hidden", pair->hidden ? "synced" : "skipped");
    if (!pair->ignore.empty()) {
      std::string patterns;
      for (const auto& pattern : pair->ignore) patterns += (patterns.empty() ? "" : ", ") + pattern;
      line("Ignore", patterns);
    }
    if (it != m_status.pairs.end()) {
      const auto& s = it->second;
      line("Last run", s.lastRun ? clock(s.lastRun) : "—");
      line("Changes", std::format("{} up · {} down · {} deleted · {} conflicts", s.uploaded, s.downloaded, s.deleted,
                                  s.conflicts));
      if (!s.lastError.empty()) {
        // The error wraps over the remaining lines.
        std::string rest = s.lastError;
        line("Error", rest, Bad);
      }
    }
  }
  if (!m_configError.empty()) {
    attron(COLOR_PAIR(Bad));
    mvaddstr(detailsTop + detailsHeight - 2, 2, fit("Config: " + m_configError, left - 4).c_str());
    attroff(COLOR_PAIR(Bad));
  }

  // Activity: newest first, for the selected pair or all of them.
  const int right = cols - left;
  const auto* pair = selected();
  const bool all = m_allActivity || !pair;
  frame(1, left, body, right, all ? "Activity · all pairs" : "Activity · " + pair->name, m_activityFocused);
  std::vector<const LogEntry*> shown;
  for (auto it = m_log.rbegin(); it != m_log.rend(); ++it) {
    if (all || it->pair == pair->name) {
      shown.push_back(&*it);
    }
  }
  const int capacity = body - 2;
  m_scroll = std::clamp(m_scroll, 0, std::max(0, static_cast<int>(shown.size()) - capacity));
  for (int row = 0; row < capacity && m_scroll + row < static_cast<int>(shown.size()); ++row) {
    const auto& entry = *shown[static_cast<std::size_t>(m_scroll + row)];
    const auto mark = kindMark(entry.kind);
    const int y = 2 + row;
    attron(COLOR_PAIR(Dim));
    mvaddstr(y, left + 2, clock(entry.time).c_str());
    attroff(COLOR_PAIR(Dim));
    attron(COLOR_PAIR(mark.colour) | A_BOLD);
    mvaddstr(y, left + 15, mark.glyph);
    attroff(COLOR_PAIR(mark.colour) | A_BOLD);
    std::string text = all && !entry.pair.empty() ? entry.pair + "  " : "";
    text += entry.path.empty() ? entry.message : entry.path + (entry.message.empty() ? "" : "  — " + entry.message);
    if (entry.kind == "error") attron(COLOR_PAIR(Bad));
    mvaddstr(y, left + 17, fit(text, right - 19).c_str());
    if (entry.kind == "error") attroff(COLOR_PAIR(Bad));
  }
  if (shown.empty()) {
    attron(COLOR_PAIR(Dim));
    mvaddstr(2, left + 2, "Nothing yet. Changes show here as they sync.");
    attroff(COLOR_PAIR(Dim));
  }

  // Keys, or a notice.
  attron(A_REVERSE);
  mvhline(rows - 1, 0, ' ', cols);
  const auto hint = m_confirmForce ? std::string(" Force sync may delete many files on one side. Press y to go ahead, any key to cancel ")
                    : now() < m_noticeUntil ? " " + m_notice
                                            : std::string(" ↑↓ select  tab panel  s sync  S sync all  p pause/resume  "
                                                          "f force  a all/one  r reload  q quit");
  mvaddstr(rows - 1, 0, fit(hint, cols).c_str());
  attroff(A_REVERSE);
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
  const auto* pair = selected();
  switch (ch) {
  case 'q':
  case 27: m_quit = true; break;
  case '\t': m_activityFocused = !m_activityFocused; break;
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
      notice("Sync asked for " + pair->name + (daemonRunning(m_status) ? "." : " (start the daemon to run it)."));
    }
    break;
  case 'S':
    request("*", "sync");
    notice("Sync asked for every pair.");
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
  case 'r':
    request("*", "reload");
    notice("Asked the daemon to reload the config.");
    break;
  default: break;
  }
}

int Tui::run() {
  initscr();
  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  curs_set(0);
  set_escdelay(25);
  if (has_colors()) {
    start_color();
    use_default_colors();
    init_pair(Ok, COLOR_GREEN, -1);
    init_pair(Busy, COLOR_YELLOW, -1);
    init_pair(Bad, COLOR_RED, -1);
    init_pair(Accent, COLOR_CYAN, -1);
    init_pair(Merge, COLOR_MAGENTA, -1);
    init_pair(Down, COLOR_BLUE, -1);
    init_pair(Dim, 8, -1); // bright black: grey on most palettes
  }
  timeout(1000); // redraw at least every second
  reload();
  while (!m_quit) {
    draw();
    wrefresh(stdscr);
    const int ch = getch();
    if (ch == ERR || ch == KEY_RESIZE) {
      reload();
      continue;
    }
    key(ch);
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
