#include "term.h"

#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <format>

namespace navette::term {

bool colour() {
  static const bool enabled = isatty(STDOUT_FILENO) && !std::getenv("NO_COLOR");
  return enabled;
}

int columns() {
  winsize size{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) {
    return size.ws_col;
  }
  return 100;
}

std::string paint(std::string_view text, std::string_view style, std::string_view extra) {
  if (!colour() || style.empty()) {
    return std::string(text);
  }
  return std::format("\x1b[{}{}{}m{}\x1b[0m", style, extra.empty() ? "" : ";", extra, text);
}

int width(std::string_view text) {
  int columns = 0;
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] == '\x1b') { // skip an escape sequence
      while (i < text.size() && text[i] != 'm') {
        ++i;
      }
      ++i;
      continue;
    }
    const auto c = static_cast<unsigned char>(text[i]);
    i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    ++columns;
  }
  return columns;
}

std::string cut(std::string_view text, int limit) {
  if (limit <= 0) {
    return {};
  }
  if (width(text) <= limit) {
    return std::string(text);
  }
  // Keep the end, where the file name is: "…/Sub/name.md".
  std::string out;
  int columns = 0;
  std::size_t i = text.size();
  while (i > 0 && columns < limit - 1) {
    std::size_t start = i - 1;
    while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
      --start;
    }
    out.insert(0, text.substr(start, i - start));
    i = start;
    ++columns;
  }
  return "…" + out;
}

std::string path(std::string_view text, int limit) {
  std::string shown(limit > 0 ? cut(text, limit) : std::string(text));
  const auto slash = shown.rfind('/');
  if (slash == std::string::npos) {
    return paint(shown, Bold);
  }
  return paint(shown.substr(0, slash + 1), Grey) + paint(shown.substr(slash + 1), Bold);
}

std::string badge(std::string_view kind, bool created) {
  const auto pad = [](std::string_view word) { return std::format("{:<6}", word); };
  if (kind == "download") return paint("↓ ", Cyan) + paint(pad(created ? "new" : "edit"), created ? Green : Yellow);
  if (kind == "upload") return paint("↑ ", Blue) + paint(pad(created ? "new" : "edit"), created ? Green : Yellow);
  if (kind == "deleted-here" || kind == "deleted-there") return paint("✗ ", Red) + paint(pad("del"), Red);
  if (kind == "merged") return paint("⇄ ", Magenta) + paint(pad("merge"), Magenta);
  if (kind == "conflict") return paint("! ", Yellow, Bold) + paint(pad("both"), Yellow, Bold);
  if (kind == "error") return paint("✗ ", Red, Bold) + paint(pad("error"), Red, Bold);
  if (kind == "sync") return paint("✓ ", Green) + paint(pad("sync"), Green);
  return paint("· ", Grey) + paint(pad(kind), Grey);
}

std::string bar(std::size_t done, std::size_t total, int cells) {
  const auto filled = total == 0 ? 0 : static_cast<int>(static_cast<double>(done) / static_cast<double>(total) * cells);
  std::string full;
  std::string empty;
  for (int i = 0; i < cells; ++i) {
    (i < filled ? full : empty) += i < filled ? "█" : "░";
  }
  return paint(full, Blue) + paint(empty, Grey);
}

std::string duration(double seconds) {
  if (seconds < 60) {
    return std::format("{:.1f}s", seconds);
  }
  return std::format("{}m{:02}s", static_cast<int>(seconds) / 60, static_cast<int>(seconds) % 60);
}

} // namespace navette::term
