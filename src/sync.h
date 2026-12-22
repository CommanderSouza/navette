#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Two-way sync of a local folder with a WebDAV folder. Each file is compared by its SHA-256
// hash here and its ETag on the server against the last sync; text changed on both sides is
// merged line by line, otherwise both versions are kept. Shared in spirit with Carnet's sync.
namespace navette::sync {

// Which relative paths take part ('/' separators). Folders are offered with a trailing '/'.
using Filter = std::function<bool(std::string_view)>;

struct RemoteFile {
  std::string path;
  std::string etag;
  std::int64_t size = 0;
};

// The server side. Methods throw std::runtime_error on failure.
class Remote {
public:
  virtual ~Remote() = default;
  virtual std::vector<RemoteFile> list() = 0;
  virtual std::string get(const std::string& path, std::string& etag) = 0;
  // Creates or replaces a file and returns its new ETag; empty `ifMatch` means create only.
  virtual std::string put(const std::string& path, std::string_view data, const std::string& ifMatch) = 0;
  virtual void remove(const std::string& path, const std::string& ifMatch) = 0;
  // Deletes the folder `path` only while it holds nothing at all on the server (files the
  // pair's rules leave out count too); returns whether it is gone.
  virtual bool removeFolder(const std::string& path) = 0;
  // Streamed transfers, for files of any size: straight to and from disk. They return the new
  // ETag. The defaults go through get and put in memory.
  virtual std::string getFile(const std::string& path, const std::filesystem::path& target);
  virtual std::string putFile(const std::string& path, const std::filesystem::path& source, const std::string& ifMatch);
};

// WebDAV over libcurl, e.g. https://cloud.example/remote.php/dav/files/USER/Folder
class WebDav final : public Remote {
public:
  WebDav(std::string url, std::string user, std::string password, Filter include);
  ~WebDav() override;
  WebDav(const WebDav&) = delete;
  WebDav& operator=(const WebDav&) = delete;
  // Remember the listing in `file` and, on Nextcloud (whose folder ETags change whenever
  // anything inside changes), only look inside folders whose ETag moved: a quiet check is
  // one request instead of one per folder. `filterKey` names the rules behind `include`
  // (hidden files, ignore patterns): a listing made for another address or under other
  // rules is never reused.
  void useListingCache(std::filesystem::path file, std::string filterKey);
  // A transfer under way stops soon after `*flag` turns true.
  void setCancel(const std::atomic<bool>* flag) { m_cancel = flag; }
  std::vector<RemoteFile> list() override;
  // Asks the server about the folder itself: throws when the login or the address is wrong.
  void check();
  std::string get(const std::string& path, std::string& etag) override;
  std::string put(const std::string& path, std::string_view data, const std::string& ifMatch) override;
  void remove(const std::string& path, const std::string& ifMatch) override;
  bool removeFolder(const std::string& path) override;
  std::string getFile(const std::string& path, const std::filesystem::path& target) override;
  std::string putFile(const std::string& path, const std::filesystem::path& source, const std::string& ifMatch) override;

private:
  struct Response {
    long status = 0;
    std::string body;
    std::string etag;
  };
  Response request(const std::string& method, const std::string& path, std::string_view body,
                   const std::vector<std::string>& headers, std::FILE* download = nullptr,
                   std::FILE* upload = nullptr, std::int64_t uploadSize = 0);
  std::string urlFor(const std::string& path) const;
  // An href from a listing as a path relative to the folder, or nothing when it is outside.
  std::optional<std::string> relative(const std::string& href) const;
  void makeFolders(const std::string& path);
  std::string etagOf(const std::string& path);
  std::string m_url;
  std::string m_prefix;
  std::string m_user;
  std::string m_password;
  Filter m_include;
  void* m_curl = nullptr; // one connection for every request of a run
  std::filesystem::path m_cacheFile;
  std::string m_cacheKey;
  const std::atomic<bool>* m_cancel = nullptr;
};

// One file action, for the log.
struct Event {
  enum class Kind { Upload, Download, DeletedHere, DeletedThere, Merged, Conflict, Error };
  Kind kind;
  std::string path;
  std::string detail;
  bool created = false; // a new file on the receiving side (not a changed one)
};

// Where a run is, for progress bars: listing both sides, then file `done` of `total`.
struct Progress {
  enum class Phase { Listing, Working, Done };
  Phase phase = Phase::Listing;
  std::size_t done = 0;
  std::size_t total = 0;
  std::string path;              // the file being worked on
  const Event* event = nullptr;  // the action just finished, if any
};

struct Report {
  int uploaded = 0;
  int downloaded = 0;
  int deletedHere = 0;
  int deletedThere = 0;
  int merged = 0;
  int conflicts = 0;
  std::vector<Event> events;
  std::vector<std::string> notices; // worth a line in the log, not errors
  std::vector<std::string> links;   // symbolic links here, never followed or synced
  std::string error;                // empty on success
  bool massDelete = false;          // deletions wait for a forced sync (see allowMassDelete)
  bool cancelled = false;           // stopped early on request: the rest syncs next time
};

struct Options {
  Filter include;               // required
  bool allowMassDelete = false; // otherwise over a quarter of the files (and over 5) waits, an emptied side stops the run
  bool trashToDesktop = true;   // files deleted on the server go to the desktop Trash
  bool dryRun = false;          // only report what would happen; change nothing on either side
  // What the state belongs to (the local folder and the server's address): when it changes,
  // the old state is dropped and the run starts over, comparing files without deleting any.
  std::string identity;
  const std::atomic<bool>* cancel = nullptr; // optional: when it turns true, stop between files
  std::function<void(const Progress&)> progress; // optional
};

std::string sha256(std::string_view data);
std::optional<std::string> merge3(std::string_view base, std::string_view local, std::string_view remote);
// "Folder/Note (conflict 2026-12-19 1530).md"; from `copy` 2 on, its number follows the time.
std::string conflictName(std::string_view path, int copy = 1);
// The file a conflict copy belongs to: "Folder/Note.md" for the name above, or nothing when
// `path` is not named like a conflict copy.
std::optional<std::string> conflictOriginal(std::string_view path);
struct Conflict {
  std::string copy;
  std::string original;
};
// The conflict copies waiting in `local` among the files `include` takes, sorted.
std::vector<Conflict> conflicts(const std::filesystem::path& local, const Filter& include);
// Settles a conflict here (the next sync carries it to the server): `useCopy` false keeps the
// file and the copy goes; true puts the copy in the file's place. What goes is moved to the
// desktop Trash (deleted for good only on a file system without one, or with `trash` false).
void resolveConflict(const std::filesystem::path& local, const Conflict& conflict, bool useCopy, bool trash = true);
// A relative path from the server that stays inside the folder: no empty, "." or ".." parts.
bool safePath(std::string_view path);
const char* kindName(Event::Kind kind);

// One sync run. `state` holds hashes, ETags and the last synced copy of text files.
Report run(const std::filesystem::path& local, const std::filesystem::path& state, Remote& remote,
           const Options& options);

} // namespace navette::sync
