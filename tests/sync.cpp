#include "check.h"
#include "sync.h"

#include <string_view>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <glib.h>
#include <map>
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
  void set(const std::string& path, std::string data) { files[path] = {std::move(data), std::format("e{}", next++)}; }
  std::vector<RemoteFile> list() override {
    std::vector<RemoteFile> out;
    for (const auto& [path, file] : files) {
      if (visible(path)) {
        out.push_back({path, file.second, static_cast<std::int64_t>(file.first.size())});
      }
    }
    return out;
  }
  std::string get(const std::string& path, std::string& etag) override {
    etag = files.at(path).second;
    return files.at(path).first;
  }
  std::string put(const std::string& path, std::string_view data, const std::string& ifMatch) override {
    const auto it = files.find(path);
    if (ifMatch.empty() ? it != files.end() : (it == files.end() || it->second.second != ifMatch)) {
      throw std::runtime_error("precondition failed");
    }
    set(path, std::string(data));
    return files[path].second;
  }
  void remove(const std::string& path, const std::string&) override { files.erase(path); }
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

  gchar* dir = g_dir_make_tmp("carnet-sync-XXXXXX", nullptr);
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

  fs::remove_all(root);
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
