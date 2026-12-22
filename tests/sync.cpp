#include "check.h"
#include "sync.h"

#include <string_view>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <glib.h>
#include <map>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

using namespace navette::sync;
namespace fs = std::filesystem;

namespace {

// The default rule: no hidden parts.
bool visible(std::string_view path) {
  return !path.starts_with('.') && path.find("/.") == std::string_view::npos;
}

const Options options{.include = visible, .allowMassDelete = false, .trashToDesktop = false};

// A server in memory: each write gets a new ETag.
class MemoryRemote final : public Remote {
public:
  std::map<std::string, std::pair<std::string, std::string>> files; // path -> data, etag
  int next = 1;
  std::function<void()> during; // runs inside each transfer, like an edit made meanwhile
  bool hidden = false;          // list hidden files too
  void set(const std::string& path, std::string data) { files[path] = {std::move(data), std::format("e{}", next++)}; }
  std::vector<RemoteFile> list() override {
    std::vector<RemoteFile> out;
    for (const auto& [path, file] : files) {
      if (hidden || visible(path)) {
        out.push_back({path, file.second, static_cast<std::int64_t>(file.first.size())});
      }
    }
    return out;
  }
  std::string get(const std::string& path, std::string& etag) override {
    if (during) {
      during();
    }
    etag = files.at(path).second;
    return files.at(path).first;
  }
  std::string put(const std::string& path, std::string_view data, const std::string& ifMatch) override {
    const auto it = files.find(path);
    if (ifMatch.empty() ? it != files.end() : (it == files.end() || it->second.second != ifMatch)) {
      throw std::runtime_error("precondition failed");
    }
    set(path, std::string(data));
    if (during) {
      during();
    }
    return files[path].second;
  }
  void remove(const std::string& path, const std::string&) override { files.erase(path); }
  std::vector<std::string> removedFolders;
  bool removeFolder(const std::string& path) override {
    for (const auto& [name, file] : files) {
      if (name.starts_with(path + "/")) {
        return false; // hidden files count: they are on the server
      }
    }
    removedFolders.push_back(path);
    return true;
  }
};

std::string read(const fs::path& file) {
  gchar* data = nullptr;
  gsize length = 0;
  g_file_get_contents(file.c_str(), &data, &length, nullptr);
  std::string out(data ? data : "", length);
  g_free(data);
  return out;
}

void write(const fs::path& file, const std::string& text) {
  fs::create_directories(file.parent_path());
  g_file_set_contents(file.c_str(), text.data(), static_cast<gssize>(text.size()), nullptr);
}

} // namespace

int main() {
  check(merge3("a\nb\nc\n", "A\nb\nc\n", "a\nb\nC\n") == "A\nb\nC\n", "merge different lines");
  check(!merge3("a\nb\n", "x\nb\n", "y\nb\n"), "same line changed differently is a conflict");
  check(merge3("a\n", "a\nb\n", "a\nb\n") == "a\nb\n", "same change on both sides");
  check(merge3("a\nb\n", "a\nb\nlocal\n", "remote\na\nb\n") == "remote\na\nb\nlocal\n", "additions at both ends");

  {
    // Long files with many changes merge without huge memory: shared ends are matched first,
    // and a middle too large to compare gives up, keeping both versions.
    std::string base;
    for (int i = 0; i < 60000; ++i) {
      base += std::format("line {}\n", i);
    }
    auto mine = "top\n" + base;
    auto theirs = base + "bottom\n";
    check(merge3(base, mine, theirs) == "top\n" + base + "bottom\n", "a long file merges");
    std::string scrambled;
    for (int i = 0; i < 60000; ++i) {
      scrambled += std::format("other {}\n", i);
    }
    check(!merge3(base, scrambled, "x\n" + base), "a long file rewritten whole is kept twice, not merged");
  }

  check(conflictOriginal("Folder/Note (conflict 2026-12-19 1530).md") == "Folder/Note.md"
            && conflictOriginal("README (conflict 2026-12-19 1530 2)") == "README"
            && conflictOriginal("a.tar (conflict 2026-12-19 1530).gz") == "a.tar.gz"
            && conflictOriginal(conflictName("x/Some file.txt", 3)) == "x/Some file.txt"
            && !conflictOriginal("Note.md") && !conflictOriginal("Note (conflict soon).md")
            && !conflictOriginal(" (conflict 2026-12-19 1530).md") && !conflictOriginal("a (conflict 2026-12-19 1530)/b.md")
            && !conflictOriginal("Note (conflict 2026-12-19 1530)x.md"),
        "conflict copies are known by their names");

  check(safePath("a.md") && safePath("Folder/Sub/b.md") && safePath("..hidden/x") && !safePath("../x")
            && !safePath("a/../../x") && !safePath("/etc/passwd") && !safePath("a//b") && !safePath("a/./b")
            && !safePath(""),
        "server names that leave the folder are refused");

  gchar* dir = g_dir_make_tmp("navette-sync-XXXXXX", nullptr);
  const fs::path root(dir);
  g_free(dir);
  const auto vault = root / "vault";
  const auto state = root / "state";
  MemoryRemote remote;
  write(vault / "Here.md", "local\n");
  write(vault / ".obsidian/app.json", "{}");
  remote.set("Folder/There.md", "remote\n");

  auto report = run(vault, state, remote, options);
  check(report.error.empty() && report.uploaded == 1 && report.downloaded == 1, "first sync both ways");
  check(report.events.size() == 2, "each file action is reported");
  check(read(vault / "Folder/There.md") == "remote\n" && remote.files.contains("Here.md"), "files arrived");
  check(!remote.files.contains(".obsidian/app.json"), "config stays local");

  report = run(vault, state, remote, options);
  check(report.uploaded == 0 && report.downloaded == 0 && report.error.empty(), "nothing to do twice");

  write(vault / "Here.md", "local edited\n");
  remote.set("Folder/There.md", "remote edited\n");
  report = run(vault, state, remote, options);
  check(report.uploaded == 1 && report.downloaded == 1, "each side's change crosses");
  check(remote.files["Here.md"].first == "local edited\n" && read(vault / "Folder/There.md") == "remote edited\n",
        "contents crossed");

  write(vault / "Here.md", "line one\nline two\nline three\n");
  run(vault, state, remote, options);
  write(vault / "Here.md", "LINE ONE\nline two\nline three\n");
  remote.set("Here.md", "line one\nline two\nLINE THREE\n");
  report = run(vault, state, remote, options);
  check(report.merged == 1 && read(vault / "Here.md") == "LINE ONE\nline two\nLINE THREE\n"
            && remote.files["Here.md"].first == "LINE ONE\nline two\nLINE THREE\n", "both edited: merged");

  write(vault / "Here.md", "mine\nline two\nLINE THREE\n");
  remote.set("Here.md", "theirs\nline two\nLINE THREE\n");
  report = run(vault, state, remote, options);
  bool copy = false;
  for (const auto& entry : fs::directory_iterator(vault)) {
    copy |= entry.path().filename().string().starts_with("Here (conflict ");
  }
  check(report.conflicts == 1 && copy && read(vault / "Here.md").starts_with("mine"), "conflict keeps both");
  run(vault, state, remote, options); // the conflict copy goes up

  fs::remove(vault / "Folder/There.md");
  report = run(vault, state, remote, options);
  check(report.deletedThere == 1 && !remote.files.contains("Folder/There.md"), "deleted here, deleted there");
  remote.files.erase("Here.md");
  report = run(vault, state, remote, options);
  check(report.deletedHere == 1 && !fs::exists(vault / "Here.md"), "deleted there, deleted here");
  check(!report.events.empty() && report.events.back().kind == Event::Kind::DeletedHere, "deletion is reported");

  for (int i = 0; i < 10; ++i) {
    write(vault / std::format("n{}.md", i), "x\n");
  }
  run(vault, state, remote, options);
  remote.files.clear();
  report = run(vault, state, remote, options);
  check(!report.error.empty() && fs::exists(vault / "n0.md"), "mass delete stops");
  {
    // An edit of the same length whose file keeps its old modification time is still seen.
    const auto here = root / "same";
    MemoryRemote there;
    write(here / "fixed.csv", "Oven,2027-01\n");
    run(here, root / "same-state", there, options);
    run(here, root / "same-state", there, options);
    const auto time = fs::last_write_time(here / "fixed.csv");
    write(here / "fixed.csv.new", "Oven,2026-12\n");
    fs::rename(here / "fixed.csv.new", here / "fixed.csv");
    fs::last_write_time(here / "fixed.csv", time);
    report = run(here, root / "same-state", there, options);
    check(report.uploaded == 1 && there.files.at("fixed.csv").first == "Oven,2026-12\n", "an edit with an old date syncs");
  }
  {
    // Many deletions wait, and everything else syncs meanwhile.
    const auto here = root / "hold";
    const auto held = root / "hold-state";
    MemoryRemote there;
    for (int i = 0; i < 12; ++i) {
      write(here / std::format("n{}.md", i), "x\n");
    }
    run(here, held, there, options);
    for (int i = 0; i < 6; ++i) {
      there.files.erase(std::format("n{}.md", i));
    }
    write(here / "n11.md", "edited\n");
    there.set("n10.md", "from there\n");
    report = run(here, held, there, options);
    check(report.massDelete && !report.error.empty() && report.deletedHere == 0 && fs::exists(here / "n0.md"), "deletions wait");
    check(report.uploaded == 1 && report.downloaded == 1, "edits sync while deletions wait");
    for (int i = 0; i < 40; ++i) {
      write(here / std::format("m{}.md", i), "x\n");
    }
    report = run(here, held, there, options);
    check(report.uploaded == 40 && report.deletedHere == 0, "new files sync, and the deletions still wait");
    report = run(here, held, there, options);
    check(report.massDelete && report.deletedHere == 0, "a smaller share does not let them through");
    auto force = options;
    force.allowMassDelete = true;
    report = run(here, held, there, force);
    check(report.deletedHere == 6 && report.error.empty() && !fs::exists(here / "n0.md"), "forced, they go");
  }
  // A stale copy never wins the first sync: the server's version stays the file.
  const auto fresh = root / "fresh";
  MemoryRemote other;
  write(fresh / "Note.md", "old copy\n");
  other.set("Note.md", "newer on the server\n");
  report = run(fresh, root / "fresh-state", other, options);
  bool kept = false;
  for (const auto& entry : fs::directory_iterator(fresh)) {
    kept |= entry.path().filename().string().starts_with("Note (conflict ") && read(entry.path()) == "old copy\n";
  }
  check(report.conflicts == 1 && read(fresh / "Note.md") == "newer on the server\n"
            && other.files["Note.md"].first == "newer on the server\n" && kept, "first sync keeps the server's version");

  // A side that is suddenly empty (an unplugged drive, an emptied mount) never spreads, even
  // with only a few files, and a missing folder stops the run before anything happens.
  {
    const auto small = root / "small";
    MemoryRemote server;
    write(small / "a.md", "a\n");
    write(small / "b.md", "b\n");
    run(small, root / "small-state", server, options);
    fs::remove(small / "a.md");
    fs::remove(small / "b.md");
    report = run(small, root / "small-state", server, options);
    check(!report.error.empty() && server.files.size() == 2, "an emptied folder deletes nothing on the server");
    fs::remove_all(small);
    report = run(small, root / "small-state", server, options);
    check(!report.error.empty() && server.files.size() == 2, "a missing folder deletes nothing on the server");
  }

  // Edits made while a run goes on are never lost or missed.
  {
    const auto busy = root / "busy";
    const auto busyState = root / "busy-state";
    MemoryRemote server;
    write(busy / "Note.md", "one\n");
    run(busy, busyState, server, options);
    server.set("Note.md", "server edit\n");
    server.during = [&] { write(busy / "Note.md", "typed meanwhile\n"); };
    report = run(busy, busyState, server, options);
    server.during = nullptr;
    check(read(busy / "Note.md") == "typed meanwhile\n" && !report.error.empty(), "a download never replaces an edit made meanwhile");
    run(busy, busyState, server, options); // both changed: kept side by side
    write(busy / "Other.md", "first\n");
    server.during = [&] { write(busy / "Other.md", "second, longer\n"); };
    run(busy, busyState, server, options);
    server.during = nullptr;
    run(busy, busyState, server, options);
    check(server.files["Other.md"].first == "second, longer\n", "an edit made during an upload goes up next time");
  }

  // Two conflicts on one file within a minute keep both copies; a replaced file keeps its mode;
  // a folder emptied on the server goes here too.
  {
    const auto twice = root / "twice";
    const auto twiceState = root / "twice-state";
    MemoryRemote server;
    write(twice / "Folder/Script.sh", "echo hi\n");
    write(twice / "Folder/Gone.md", "gone\n");
    write(twice / "Folder/Sub/Gone too.md", "gone\n");
    write(twice / "Keep.md", "keep\n");
    fs::permissions(twice / "Folder/Script.sh", fs::perms::owner_exec, fs::perm_options::add);
    run(twice, twiceState, server, options);
    for (const auto* text : {"1", "2"}) {
      write(twice / "Keep.md", std::format("mine {}\n", text));
      server.set("Keep.md", std::format("theirs {}\n", text));
      run(twice, twiceState, server, options);
    }
    int copies = 0;
    for (const auto& entry : fs::directory_iterator(twice)) {
      copies += entry.path().filename().string().starts_with("Keep (conflict ");
    }
    check(copies == 2, "each conflict keeps its own copy");
    server.set("Folder/Script.sh", "echo hello\n");
    run(twice, twiceState, server, options);
    check((fs::status(twice / "Folder/Script.sh").permissions() & fs::perms::owner_exec) != fs::perms::none,
          "a downloaded file keeps its execute bit");
    server.files.erase("Folder/Sub/Gone too.md");
    run(twice, twiceState, server, options);
    check(!fs::exists(twice / "Folder/Sub") && fs::exists(twice / "Folder"), "a folder emptied on the server goes");
  }

  // A name from the server that leads outside the folder is never written.
  {
    const auto inside = root / "inside";
    fs::create_directories(inside);
    MemoryRemote server;
    server.hidden = true;
    server.set("../escaped.md", "no\n");
    server.set("ok.md", "yes\n");
    auto everything = options;
    everything.include = [](std::string_view) { return true; };
    report = run(inside, root / "inside-state", server, everything);
    check(!fs::exists(root / "escaped.md") && fs::exists(inside / "ok.md"), "no file written outside the folder");
  }

  // One run per pair at a time, and a run asked to stop stops between files.
  {
    const auto shared = root / "shared";
    const auto sharedState = root / "shared-state";
    MemoryRemote server;
    write(shared / "a.md", "a\n");
    fs::create_directories(sharedState);
    const int held = open((sharedState / "lock").c_str(), O_RDWR | O_CREAT, 0600);
    flock(held, LOCK_EX);
    report = run(shared, sharedState, server, options);
    close(held);
    check(!report.error.empty() && server.files.empty(), "a second run of a pair waits its turn");
    std::atomic<bool> stop = true;
    auto stopping = options;
    stopping.cancel = &stop;
    report = run(shared, sharedState, server, stopping);
    check(report.cancelled && report.error.empty() && server.files.empty(), "a stopped run changes nothing more");
    check((fs::status(sharedState).permissions() & fs::perms::others_all) == fs::perms::none, "the state is private");
  }

  // A pair pointed at another server starts over: nothing looks deleted.
  {
    const auto moved = root / "moved";
    MemoryRemote first;
    MemoryRemote second;
    for (int i = 0; i < 8; ++i) {
      write(moved / std::format("{}.md", i), "x\n");
    }
    auto withIdentity = options;
    withIdentity.identity = "moved\nhttps://one.example/dav";
    run(moved, root / "moved-state", first, withIdentity);
    withIdentity.identity = "moved\nhttps://two.example/dav";
    report = run(moved, root / "moved-state", second, withIdentity);
    check(report.error.empty() && report.deletedHere == 0 && fs::exists(moved / "0.md") && second.files.size() == 8
              && !report.notices.empty(), "another server: compared, not deleted");
  }

  // A folder that cannot be read is left alone: its files never look deleted.
  if (geteuid() != 0) {
    const auto locked = root / "locked";
    MemoryRemote server;
    for (int i = 0; i < 3; ++i) {
      write(locked / std::format("Open/{}.md", i), "x\n");
    }
    write(locked / "Closed/secret.md", "s\n");
    write(locked / "Listed/seen.md", "s\n");
    run(locked, root / "locked-state", server, options);
    fs::permissions(locked / "Closed", fs::perms::none);
    fs::permissions(locked / "Listed", fs::perms::owner_read); // names readable, files not
    report = run(locked, root / "locked-state", server, options);
    fs::permissions(locked / "Closed", fs::perms::owner_all);
    fs::permissions(locked / "Listed", fs::perms::owner_all);
    check(server.files.contains("Closed/secret.md") && server.files.contains("Listed/seen.md")
              && !report.error.empty() && report.deletedThere == 0,
          "an unreadable folder's files stay on the server");
  }

  // A rule that leaves files out never deletes them on the server, even when the server
  // still lists them.
  {
    const auto ruled = root / "ruled";
    MemoryRemote server;
    server.hidden = true;
    write(ruled / ".config/app.json", "{}");
    write(ruled / "Note.md", "n\n");
    auto everything = options;
    everything.include = [](std::string_view) { return true; };
    run(ruled, root / "ruled-state", server, everything);
    run(ruled, root / "ruled-state", server, options);
    fs::remove_all(ruled / ".config");
    report = run(ruled, root / "ruled-state", server, options);
    check(server.files.contains(".config/app.json") && report.deletedThere == 0 && report.error.empty(),
          "a file the rules now leave out stays on the server");
  }

  // A folder deleted here is deleted on the server, deepest first; one that still holds a file
  // left out here stays, with that file.
  {
    const auto tree = root / "tree";
    const auto treeState = root / "tree-state";
    MemoryRemote server;
    for (const auto* name : {"Keep.md", "Other.md", "Gone/a.md", "Gone/Sub/b.md", "Held/c.md"}) {
      write(tree / name, "x\n");
    }
    server.set("Held/.hidden", "h\n");
    run(tree, treeState, server, options);
    fs::remove_all(tree / "Gone");
    fs::remove_all(tree / "Held");
    report = run(tree, treeState, server, {.include = visible, .trashToDesktop = false, .dryRun = true});
    check(server.files.contains("Gone/a.md") && server.removedFolders.empty()
              && std::ranges::count(report.events, std::string("Gone/"), &Event::path) == 1,
          "a dry run names the folder it would delete");
    report = run(tree, treeState, server, options);
    check(report.error.empty() && report.deletedThere == 3 && !server.files.contains("Gone/a.md")
              && server.removedFolders == std::vector<std::string>{"Gone/Sub", "Gone"},
          "a folder deleted here goes on the server");
    check(server.files.contains("Held/.hidden") && std::ranges::count(report.events, std::string("Held/"), &Event::path) == 0,
          "a folder still holding a file left out here stays on the server");
    // A folder emptied but still here stays on the server too.
    fs::remove(tree / "Keep.md");
    write(tree / "Kept/d.md", "d\n");
    run(tree, treeState, server, options);
    fs::remove(tree / "Kept/d.md");
    server.removedFolders.clear();
    run(tree, treeState, server, options);
    check(server.removedFolders.empty() && !server.files.contains("Kept/d.md"), "a folder still here is not deleted");
  }

  // Symbolic links are never followed or synced, and what they point to is never touched.
  {
    const auto linked = root / "linked";
    const auto linkedState = root / "linked-state";
    const auto outside = root / "outside";
    MemoryRemote server;
    write(outside / "target.md", "outside\n");
    write(linked / "Was.md", "was\n");
    write(linked / "Note.md", "n\n");
    fs::create_directory_symlink(outside, linked / "Away");
    fs::create_symlink(outside / "target.md", linked / "link.md");
    report = run(linked, linkedState, server, options);
    check(report.error.empty() && report.links == std::vector<std::string>{"Away", "link.md"}
              && !server.files.contains("link.md") && !server.files.contains("Away/target.md"),
          "links are listed and not uploaded");
    server.set("Away/new.md", "through the link\n");
    server.set("link.md", "over the link\n");
    report = run(linked, linkedState, server, options);
    check(!fs::exists(outside / "new.md") && read(outside / "target.md") == "outside\n" && fs::is_symlink(linked / "link.md"),
          "nothing is written through a link");
    fs::remove(linked / "Was.md");
    fs::create_symlink(outside / "target.md", linked / "Was.md");
    report = run(linked, linkedState, server, options);
    check(server.files.contains("Was.md"), "a file replaced by a link is not deleted on the server");
    server.files.erase("Was.md");
    report = run(linked, linkedState, server, options);
    check(fs::is_symlink(linked / "Was.md") && read(outside / "target.md") == "outside\n", "a link's target is never deleted");
    check(conflicts(linked, visible).empty(), "no conflicts through links");
  }

  // Conflict copies are listed and settled: keep the file, or put the copy in its place.
  {
    const auto pending = root / "pending";
    write(pending / "Note.md", "mine\n");
    write(pending / "Note (conflict 2026-12-19 1530).md", "theirs\n");
    write(pending / "Sub/Plan.txt", "plan\n");
    write(pending / "Sub/Plan (conflict 2026-12-19 1530 2).txt", "other plan\n");
    write(pending / ".hidden/x (conflict 2026-12-19 1530).md", "left out\n");
    fs::permissions(pending / "Note.md", fs::perms::owner_exec, fs::perm_options::add);
    const auto found = conflicts(pending, visible);
    check(found.size() == 2 && found[0].copy == "Note (conflict 2026-12-19 1530).md" && found[0].original == "Note.md"
              && found[1].original == "Sub/Plan.txt",
          "conflict copies are listed");
    resolveConflict(pending, found[0], true, false);
    check(read(pending / "Note.md") == "theirs\n" && !fs::exists(pending / found[0].copy)
              && (fs::status(pending / "Note.md").permissions() & fs::perms::owner_exec) != fs::perms::none,
          "the copy takes the file's place and mode");
    resolveConflict(pending, found[1], false, false);
    check(read(pending / "Sub/Plan.txt") == "plan\n" && !fs::exists(pending / found[1].copy), "the file is kept, the copy goes");
    bool refused = false;
    try {
      resolveConflict(pending, {"../x (conflict 2026-12-19 1530).md", "../x.md"}, true, false);
    } catch (const std::exception&) {
      refused = true;
    }
    check(refused, "only conflict copies inside the folder are settled");
  }

  fs::remove_all(root);
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
