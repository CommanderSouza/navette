#include "check.h"
#include "config.h"

#include <cstdlib>

using namespace navette;

int main() {
  const auto config = parseConfig(R"(
[[pair]]
name = "notes"
local = "~/Notes"
remote = "https://cloud.example/remote.php/dav/files/me/Notes"
user = "me"
interval = 60
ignore = ["*.tmp", "node_modules", "build/cache"]

[[pair]]
name = "dots"
local = "/tmp/dots"
remote = "https://dav.example/dots"
hidden = true
)");
  check(config.pairs.size() == 2, "two pairs");
  const auto& notes = config.pairs[0];
  check(notes.local.string().ends_with("/Notes") && notes.local.string().front() == '/', "~ expanded");
  check(notes.interval == 60 && notes.user == "me" && notes.ignore.size() == 3, "fields");
  check(config.pairs[1].interval == 120 && config.pairs[1].hidden, "defaults and hidden");

  check(included(notes, "a.md") && included(notes, "Folder/") && included(notes, "Folder/b.md"), "plain paths");
  check(!included(notes, ".obsidian/") && !included(notes, "a/.hidden"), "hidden left out");
  check(!included(notes, "x.tmp") && !included(notes, "src/node_modules/") && !included(notes, "build/cache/"),
        "ignore patterns");
  check(!included(notes, "draft.md~") && !included(notes, "a.swp"), "editor leftovers");
  check(included(config.pairs[1], ".config/fish/config.fish"), "hidden synced when asked");

  check(config.find("dots") && !config.find("nope"), "find by name");
  const auto again = parseConfig(formatConfig(config));
  check(again.pairs.size() == 2 && again.pairs[0].ignore == notes.ignore && again.pairs[0].local == notes.local,
        "format and parse round trip");
  bool threw = false;
  try {
    parseConfig("[[pair]]\nname = \"x\"\n");
  } catch (const std::exception&) {
    threw = true;
  }
  check(threw, "missing fields rejected");
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
