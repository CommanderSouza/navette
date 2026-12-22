#include "sync.h"

#include <curl/curl.h>
#include <glib.h>
#include <json-glib/json-glib.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>

namespace fs = std::filesystem;

namespace navette::sync {
namespace {

constexpr std::int64_t textLimit = 2LL * 1024 * 1024; // bigger files are never merged, so no base copy

std::string readFile(const fs::path& path) {
  gchar* data = nullptr;
  gsize length = 0;
  if (!g_file_get_contents(path.c_str(), &data, &length, nullptr)) {
    throw std::runtime_error("could not read " + path.string());
  }
  std::string out(data, length);
  g_free(data);
  return out;
}

void writeFile(const fs::path& path, std::string_view data) {
  fs::create_directories(path.parent_path());
  GError* error = nullptr;
  if (!g_file_set_contents_full(path.c_str(), data.data(), static_cast<gssize>(data.size()),
                                G_FILE_SET_CONTENTS_CONSISTENT, 0644, &error)) {
    std::string message = error ? error->message : "write failed";
    g_clear_error(&error);
    throw std::runtime_error(message);
  }
}

// A file that replaces `old` keeps its permissions, such as a script's execute bit.
void keepMode(const fs::path& old, const fs::path& replacement) {
  std::error_code error;
  const auto status = fs::status(old, error);
  if (!error && fs::exists(status)) {
    fs::permissions(replacement, status.permissions(), error);
  }
}

// Moves a file into the desktop Trash, so it can be brought back; deletes it for good only
// where the file system has no Trash, or when `trash` is false. Returns whether it was trashed.
bool discard(const fs::path& file, bool trash) {
  if (trash) {
    GFile* gfile = g_file_new_for_path(file.c_str());
    GError* error = nullptr;
    const bool trashed = g_file_trash(gfile, nullptr, &error);
    g_object_unref(gfile);
    if (trashed) {
      return true;
    }
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)) {
      std::string message = error ? error->message : "unknown error";
      g_clear_error(&error);
      throw std::runtime_error("could not be moved to the Trash: " + message);
    }
    g_clear_error(&error);
  }
  fs::remove(file);
  return false;
}

// SHA-256 of a file read in pieces, so a large file never sits in memory.
std::string sha256File(const fs::path& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) {
    throw std::runtime_error("could not read " + path.string());
  }
  GChecksum* checksum = g_checksum_new(G_CHECKSUM_SHA256);
  std::array<unsigned char, 65536> buffer{};
  std::size_t count = 0;
  while ((count = std::fread(buffer.data(), 1, buffer.size(), file)) > 0) {
    g_checksum_update(checksum, buffer.data(), static_cast<gssize>(count));
  }
  std::fclose(file);
  std::string out = g_checksum_get_string(checksum);
  g_checksum_free(checksum);
  return out;
}

std::size_t toFile(char* data, std::size_t size, std::size_t count, void* file) {
  return std::fwrite(data, size, count, static_cast<std::FILE*>(file)) * size;
}

std::size_t fromFile(char* data, std::size_t size, std::size_t count, void* file) {
  return std::fread(data, size, count, static_cast<std::FILE*>(file));
}

std::string cleanEtag(std::string etag) {
  if (etag.starts_with("W/")) {
    etag.erase(0, 2);
  }
  std::erase(etag, '"');
  return etag;
}

std::vector<std::string_view> lines(std::string_view text) {
  std::vector<std::string_view> out;
  std::size_t start = 0;
  while (start < text.size()) {
    const auto end = text.find('\n', start);
    if (end == std::string_view::npos) {
      out.push_back(text.substr(start));
      break;
    }
    out.push_back(text.substr(start, end - start + 1)); // keep the newline
    start = end + 1;
  }
  return out;
}

// For each base line, the index of the line it matches in `other` (longest common subsequence),
// or -1. Lines shared at the start and the end are matched directly; nothing when the part in
// between is too large to compare in reasonable memory, so the caller keeps both versions.
std::optional<std::vector<int>> matchLines(const std::vector<std::string_view>& base,
                                           const std::vector<std::string_view>& other) {
  constexpr std::size_t cellLimit = 16'000'000; // 64 MB of table
  std::vector<int> match(base.size(), -1);
  std::size_t head = 0;
  while (head < base.size() && head < other.size() && base[head] == other[head]) {
    match[head] = static_cast<int>(head);
    ++head;
  }
  std::size_t tail = 0;
  while (tail < base.size() - head && tail < other.size() - head
         && base[base.size() - 1 - tail] == other[other.size() - 1 - tail]) {
    match[base.size() - 1 - tail] = static_cast<int>(other.size() - 1 - tail);
    ++tail;
  }
  const std::size_t n = base.size() - head - tail;
  const std::size_t m = other.size() - head - tail;
  if (n == 0 || m == 0) {
    return match;
  }
  if ((n + 1) * (m + 1) > cellLimit) {
    return std::nullopt;
  }
  const auto b = [&](std::size_t i) { return base[head + i]; };
  const auto o = [&](std::size_t j) { return other[head + j]; };
  std::vector<std::uint32_t> table((n + 1) * (m + 1), 0);
  const auto at = [&](std::size_t i, std::size_t j) -> std::uint32_t& { return table[i * (m + 1) + j]; };
  for (std::size_t i = n; i-- > 0;) {
    for (std::size_t j = m; j-- > 0;) {
      at(i, j) = b(i) == o(j) ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));
    }
  }
  for (std::size_t i = 0, j = 0; i < n && j < m;) {
    if (b(i) == o(j)) {
      match[head + i] = static_cast<int>(head + j);
      ++i;
      ++j;
    } else if (at(i + 1, j) >= at(i, j + 1)) {
      ++i;
    } else {
      ++j;
    }
  }
  return match;
}

// The sync state: per file, the hash and ETag both sides had after the last sync.
struct Entry {
  std::string hash;
  std::string etag;
  std::int64_t size = -1;  // size and change time of the local file when it was hashed,
  std::int64_t ctime = 0;  // so an untouched file is not read again
};

// Size and change time, not the modification time: that one can stay the same over an edit (a
// phone's storage does it, and so does `cp -p`), and an edit of the same length would never be
// seen. The change time moves with every write and rename.
std::pair<std::int64_t, std::int64_t> stamp(const fs::path& file) {
  struct stat info {};
  if (::stat(file.c_str(), &info) != 0) {
    return {-1, 0};
  }
  return {info.st_size, static_cast<std::int64_t>(info.st_ctim.tv_sec) * 1'000'000'000 + info.st_ctim.tv_nsec};
}

// `identity` gets what the state was saved for, empty when Navette 0.2 saved it.
std::map<std::string, Entry> loadState(const fs::path& file, std::string& identity) {
  std::map<std::string, Entry> out;
  JsonParser* parser = json_parser_new();
  if (json_parser_load_from_file(parser, file.c_str(), nullptr)) {
    JsonNode* root = json_parser_get_root(parser);
    JsonObject* object = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : nullptr;
    identity = object ? json_object_get_string_member_with_default(object, "pair", "") : "";
    JsonNode* filesNode = object ? json_object_get_member(object, "files") : nullptr;
    JsonObject* files = filesNode && JSON_NODE_HOLDS_OBJECT(filesNode) ? json_node_get_object(filesNode) : nullptr;
    GList* members = files ? json_object_get_members(files) : nullptr;
    for (GList* it = members; it; it = it->next) {
      const char* path = static_cast<const char*>(it->data);
      JsonNode* node = json_object_get_member(files, path);
      JsonObject* item = node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : nullptr;
      if (!item) {
        continue;
      }
      out[path] = {json_object_get_string_member_with_default(item, "hash", ""),
                   json_object_get_string_member_with_default(item, "etag", ""),
                   json_object_get_int_member_with_default(item, "size", -1),
                   json_object_get_int_member_with_default(item, "ctime", 0)};
    }
    g_list_free(members);
  }
  g_object_unref(parser);
  return out;
}

void saveState(const fs::path& file, const std::string& identity, const std::map<std::string, Entry>& state) {
  JsonObject* files = json_object_new();
  for (const auto& [path, entry] : state) {
    JsonObject* item = json_object_new();
    json_object_set_string_member(item, "hash", entry.hash.c_str());
    json_object_set_string_member(item, "etag", entry.etag.c_str());
    json_object_set_int_member(item, "size", entry.size);
    json_object_set_int_member(item, "ctime", entry.ctime);
    json_object_set_object_member(files, path.c_str(), item);
  }
  JsonObject* object = json_object_new();
  json_object_set_int_member(object, "version", 1);
  json_object_set_string_member(object, "pair", identity.c_str());
  json_object_set_object_member(object, "files", files);
  JsonNode* root = json_node_new(JSON_NODE_OBJECT);
  json_node_take_object(root, object);
  JsonGenerator* generator = json_generator_new();
  json_generator_set_root(generator, root);
  gsize length = 0;
  gchar* text = json_generator_to_data(generator, &length);
  writeFile(file, std::string_view(text, length));
  g_free(text);
  g_object_unref(generator);
  json_node_unref(root);
}

// Text worth merging line by line: valid UTF-8, no NUL bytes, not huge.
bool mergeable(std::string_view data) {
  return data.size() <= 2U * 1024 * 1024 && data.find('\0') == std::string_view::npos
         && g_utf8_validate(data.data(), static_cast<gssize>(data.size()), nullptr);
}

std::size_t collect(char* data, std::size_t size, std::size_t count, void* out) {
  static_cast<std::string*>(out)->append(data, size * count);
  return size * count;
}

std::size_t header(char* data, std::size_t size, std::size_t count, void* out) {
  std::string_view line(data, size * count);
  const auto colon = line.find(':');
  if (colon != std::string_view::npos) {
    std::string name(line.substr(0, colon));
    std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
    // Nextcloud sends the real ETag in OC-ETag when ETag is weakened by a proxy.
    if (name == "etag" || name == "oc-etag") {
      auto value = std::string(line.substr(colon + 1));
      value.erase(0, value.find_first_not_of(" \t"));
      value.erase(value.find_last_not_of(" \t\r\n") + 1);
      auto& etag = *static_cast<std::string*>(out);
      if (etag.empty() || name == "oc-etag") {
        etag = value;
      }
    }
  }
  return size * count;
}

// A WebDAV multistatus, element names without their namespace prefix.
struct PropfindParser {
  struct Item {
    std::string href;
    std::string etag;
    std::int64_t size = 0;
    bool folder = false;
  };
  std::vector<Item> items;
  Item current;
  std::string element;
  std::string text;
};

std::string localName(const char* name) {
  const char* colon = std::strrchr(name, ':');
  return colon ? colon + 1 : name;
}

std::vector<PropfindParser::Item> parseMultistatus(const std::string& xml) {
  PropfindParser state;
  GMarkupParser parser{};
  parser.start_element = +[](GMarkupParseContext*, const gchar* name, const gchar**, const gchar**, gpointer data,
                             GError**) {
    auto& self = *static_cast<PropfindParser*>(data);
    const auto element = localName(name);
    if (element == "response") {
      self.current = {};
    } else if (element == "collection") {
      self.current.folder = true;
    }
    self.element = element;
    self.text.clear();
  };
  parser.text = +[](GMarkupParseContext*, const gchar* text, gsize length, gpointer data, GError**) {
    static_cast<PropfindParser*>(data)->text.append(text, length);
  };
  parser.end_element = +[](GMarkupParseContext*, const gchar* name, gpointer data, GError**) {
    auto& self = *static_cast<PropfindParser*>(data);
    const auto element = localName(name);
    if (element == "href") {
      self.current.href = self.text;
    } else if (element == "getetag") {
      self.current.etag = cleanEtag(self.text);
    } else if (element == "getcontentlength") {
      self.current.size = std::strtoll(self.text.c_str(), nullptr, 10);
    } else if (element == "response") {
      self.items.push_back(self.current);
    }
    self.text.clear();
  };
  GMarkupParseContext* context = g_markup_parse_context_new(&parser, G_MARKUP_DEFAULT_FLAGS, &state, nullptr);
  GError* error = nullptr;
  const bool ok = g_markup_parse_context_parse(context, xml.data(), static_cast<gssize>(xml.size()), &error)
                  && g_markup_parse_context_end_parse(context, &error);
  g_markup_parse_context_free(context);
  if (!ok) {
    std::string message = error ? error->message : "bad XML";
    g_clear_error(&error);
    throw std::runtime_error("The server's file list could not be read: " + message);
  }
  return state.items;
}

} // namespace

std::string sha256(std::string_view data) {
  gchar* digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, reinterpret_cast<const guchar*>(data.data()),
                                              data.size());
  std::string out = digest;
  g_free(digest);
  return out;
}

std::optional<std::string> merge3(std::string_view base, std::string_view local, std::string_view remote) {
  if (local == remote) {
    return std::string(local);
  }
  if (local == base) {
    return std::string(remote);
  }
  if (remote == base) {
    return std::string(local);
  }
  const auto b = lines(base);
  const auto l = lines(local);
  const auto r = lines(remote);
  const auto matchedL = matchLines(b, l);
  const auto matchedR = matchLines(b, r);
  if (!matchedL || !matchedR) {
    return std::nullopt; // too large to compare line by line: both versions are kept
  }
  const auto& ml = *matchedL;
  const auto& mr = *matchedR;
  std::string out;
  std::size_t i = 0;
  std::size_t pl = 0;
  std::size_t pr = 0;
  const auto join = [](const std::vector<std::string_view>& v, std::size_t from, std::size_t to) {
    std::string s;
    for (std::size_t k = from; k < to; ++k) {
      s += v[k];
    }
    return s;
  };
  // Walk stable lines (unchanged on both sides); settle each chunk between them.
  while (true) {
    std::size_t next = i;
    while (next < b.size()
           && !(ml[next] >= static_cast<int>(pl) && mr[next] >= static_cast<int>(pr))) {
      ++next;
    }
    const std::size_t endL = next < b.size() ? static_cast<std::size_t>(ml[next]) : l.size();
    const std::size_t endR = next < b.size() ? static_cast<std::size_t>(mr[next]) : r.size();
    const auto chunkB = join(b, i, next);
    const auto chunkL = join(l, pl, endL);
    const auto chunkR = join(r, pr, endR);
    if (chunkL == chunkB) {
      out += chunkR;
    } else if (chunkR == chunkB || chunkL == chunkR) {
      out += chunkL;
    } else {
      return std::nullopt; // both sides changed these lines differently
    }
    if (next >= b.size()) {
      break;
    }
    out += b[next];
    i = next + 1;
    pl = endL + 1;
    pr = endR + 1;
  }
  return out;
}

bool safePath(std::string_view path) {
  if (path.empty() || path.find('\0') != std::string_view::npos) {
    return false;
  }
  std::size_t start = 0;
  while (true) {
    const auto slash = path.find('/', start);
    const auto part = path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
    if (part.empty() || part == "." || part == "..") {
      return false;
    }
    if (slash == std::string_view::npos) {
      return true;
    }
    start = slash + 1;
  }
}

std::string conflictName(std::string_view path, int copy) {
  const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm local{};
  localtime_r(&now, &local);
  auto stamp = std::format("{:04}-{:02}-{:02} {:02}{:02}", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                           local.tm_hour, local.tm_min);
  if (copy > 1) {
    stamp += std::format(" {}", copy);
  }
  const auto slash = path.rfind('/');
  const auto dot = path.rfind('.');
  if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
    return std::format("{} (conflict {})", path, stamp);
  }
  return std::format("{} (conflict {}){}", path.substr(0, dot), stamp, path.substr(dot));
}

std::optional<std::string> conflictOriginal(std::string_view path) {
  // "NAME (conflict YYYY-MM-DD HHMM[ N])[.EXT]" in the last part of the path.
  static constexpr std::string_view mark = " (conflict ";
  const auto slash = path.rfind('/');
  const auto start = path.rfind(mark);
  if (start == std::string_view::npos || (slash != std::string_view::npos && start < slash)
      || start == (slash == std::string_view::npos ? 0 : slash + 1)) {
    return std::nullopt;
  }
  const auto close = path.find(')', start);
  if (close == std::string_view::npos) {
    return std::nullopt;
  }
  const auto inside = path.substr(start + mark.size(), close - start - mark.size());
  const auto digits = [](std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
  };
  // "2026-12-19 1530", then maybe " 2".
  if (inside.size() < 15 || !digits(inside.substr(0, 4)) || inside[4] != '-' || !digits(inside.substr(5, 2))
      || inside[7] != '-' || !digits(inside.substr(8, 2)) || inside[10] != ' ' || !digits(inside.substr(11, 4))
      || (inside.size() > 15 && (inside[15] != ' ' || !digits(inside.substr(16))))) {
    return std::nullopt;
  }
  const auto rest = path.substr(close + 1);
  if (!rest.empty() && (!rest.starts_with('.') || rest.size() == 1)) {
    return std::nullopt;
  }
  return std::string(path.substr(0, start)) + std::string(rest);
}

std::vector<Conflict> conflicts(const fs::path& local, const Filter& include) {
  std::vector<Conflict> out;
  std::function<void(const fs::path&, const std::string&)> walk = [&](const fs::path& folder, const std::string& prefix) {
    std::error_code error;
    for (fs::directory_iterator it(folder, error); !error && it != fs::directory_iterator(); it.increment(error)) {
      const auto relative = prefix + it->path().filename().string();
      std::error_code ignored;
      const auto type = it->symlink_status(ignored).type(); // links are never synced
      if (type == fs::file_type::directory && include(relative + "/")) {
        walk(it->path(), relative + "/");
      } else if (type == fs::file_type::regular && include(relative)) {
        if (auto original = conflictOriginal(relative)) {
          out.push_back({relative, std::move(*original)});
        }
      }
    }
  };
  walk(local, "");
  std::ranges::sort(out, {}, &Conflict::copy);
  return out;
}

void resolveConflict(const fs::path& local, const Conflict& conflict, bool useCopy, bool trash) {
  if (!safePath(conflict.copy) || conflictOriginal(conflict.copy) != conflict.original) {
    throw std::runtime_error(std::format("“{}” is not a conflict copy", conflict.copy));
  }
  const auto copy = local / conflict.copy;
  const auto original = local / conflict.original;
  std::error_code error;
  if (fs::symlink_status(copy, error).type() != fs::file_type::regular) {
    throw std::runtime_error(std::format("“{}” is not here any more", conflict.copy));
  }
  if (!useCopy) {
    discard(copy, trash);
    return;
  }
  const auto there = fs::symlink_status(original, error).type();
  if (there != fs::file_type::not_found && there != fs::file_type::regular) {
    throw std::runtime_error(std::format("“{}” is not a file", conflict.original));
  }
  if (there == fs::file_type::regular) {
    keepMode(original, copy);
    discard(original, trash);
  }
  fs::rename(copy, original);
}

WebDav::WebDav(std::string url, std::string user, std::string password, Filter include)
    : m_url(std::move(url)), m_user(std::move(user)), m_password(std::move(password)), m_include(std::move(include)) {
  static const bool initialised = [] { return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK; }();
  (void)initialised;
  if (!m_url.ends_with('/')) {
    m_url += '/';
  }
  // The path part of the URL, decoded, as servers echo it back in hrefs.
  const auto scheme = m_url.find("://");
  const auto pathStart = scheme == std::string::npos ? std::string::npos : m_url.find('/', scheme + 3);
  const auto rawPath = pathStart == std::string::npos ? std::string("/") : m_url.substr(pathStart);
  char* decoded = g_uri_unescape_string(rawPath.c_str(), nullptr);
  m_prefix = decoded ? decoded : rawPath;
  g_free(decoded);
}

WebDav::~WebDav() {
  if (m_curl) {
    curl_easy_cleanup(static_cast<CURL*>(m_curl));
  }
}

void WebDav::useListingCache(fs::path file, std::string filterKey) {
  // Only Nextcloud is known to change a folder's ETag when anything below it changes.
  if (m_url.find("/remote.php/") != std::string::npos) {
    m_cacheFile = std::move(file);
    m_cacheKey = m_url + "\n" + filterKey;
  }
}

std::string WebDav::urlFor(const std::string& path) const {
  std::string out = m_url;
  std::size_t start = 0;
  while (start <= path.size()) {
    const auto slash = path.find('/', start);
    const auto part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    char* escaped = g_uri_escape_string(part.c_str(), nullptr, FALSE);
    out += escaped;
    g_free(escaped);
    if (slash == std::string::npos) {
      break;
    }
    out += '/';
    start = slash + 1;
  }
  return out;
}

WebDav::Response WebDav::request(const std::string& method, const std::string& path, std::string_view body,
                                 const std::vector<std::string>& headers, std::FILE* download, std::FILE* upload,
                                 std::int64_t uploadSize) {
  if (!m_curl) {
    m_curl = curl_easy_init();
  }
  auto* curl = static_cast<CURL*>(m_curl);
  if (!curl) {
    throw std::runtime_error("Could not start a network request.");
  }
  curl_easy_reset(curl); // options go, the open connection stays
  Response response;
  const auto url = path.empty() ? m_url : urlFor(path);
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
  curl_easy_setopt(curl, CURLOPT_USERNAME, m_user.c_str());
  curl_easy_setopt(curl, CURLOPT_PASSWORD, m_password.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "Navette");
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  if (download || upload) {
    // Large files take as long as they take; give up only when nothing moves for a minute.
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
  } else {
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
  }
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  // An https server is never followed to plain http, where the password would cross unencrypted.
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, m_url.starts_with("https://") ? "https" : "http,https");
  if (download) {
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &toFile);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, download);
  } else {
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
  }
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &header);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response.etag);
  if (upload) {
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, &fromFile);
    curl_easy_setopt(curl, CURLOPT_READDATA, upload);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(uploadSize));
  } else if (method == "PUT" || method == "PROPFIND") {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
  }
  if (method == "GET") {
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
  }
  if (m_cancel) {
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, m_cancel);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                     +[](void* flag, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                       return static_cast<const std::atomic<bool>*>(flag)->load() ? 1 : 0;
                     });
  }
  curl_slist* list = nullptr;
  for (const auto& line : headers) {
    list = curl_slist_append(list, line.c_str());
  }
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
  const CURLcode code = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
  curl_slist_free_all(list);
  if (code == CURLE_ABORTED_BY_CALLBACK) {
    throw std::runtime_error("Stopped before it finished.");
  }
  if (code != CURLE_OK) {
    throw std::runtime_error(std::format("Could not reach the server: {}", curl_easy_strerror(code)));
  }
  if (response.status == 401) {
    throw std::runtime_error(m_password.empty()
                                 ? "The server asks for a password, and none is stored (navette login NAME)."
                                 : "The server refused the username or password.");
  }
  response.etag = cleanEtag(response.etag);
  return response;
}

namespace {

// What one folder held at the last listing: its ETag, its files and its subfolders' ETags.
struct FolderListing {
  std::string etag;
  std::vector<RemoteFile> files;
  std::vector<std::pair<std::string, std::string>> folders; // path, etag
};

JsonObject* objectMember(JsonObject* object, const char* name) {
  JsonNode* node = object ? json_object_get_member(object, name) : nullptr;
  return node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : nullptr;
}

JsonArray* arrayMember(JsonObject* object, const char* name) {
  JsonNode* node = object ? json_object_get_member(object, name) : nullptr;
  return node && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : nullptr;
}

// The listing saved for `key` (the address and the rules), or nothing when it was saved for
// another one or by Navette 0.2, which kept no key.
std::map<std::string, FolderListing> loadListing(const fs::path& file, const std::string& key) {
  std::map<std::string, FolderListing> out;
  JsonParser* parser = json_parser_new();
  if (!file.empty() && json_parser_load_from_file(parser, file.c_str(), nullptr)) {
    JsonNode* root = json_parser_get_root(parser);
    JsonObject* top = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : nullptr;
    const bool same = top && json_object_get_int_member_with_default(top, "version", 0) == 2
                      && key == json_object_get_string_member_with_default(top, "key", "");
    JsonObject* object = same ? objectMember(top, "folders") : nullptr;
    GList* names = object ? json_object_get_members(object) : nullptr;
    for (GList* it = names; it; it = it->next) {
      const char* folder = static_cast<const char*>(it->data);
      JsonObject* entry = objectMember(object, folder);
      if (!entry) {
        continue;
      }
      FolderListing listing{json_object_get_string_member_with_default(entry, "etag", ""), {}, {}};
      JsonArray* files = arrayMember(entry, "files");
      for (guint i = 0; files && i < json_array_get_length(files); ++i) {
        JsonNode* node = json_array_get_element(files, i);
        JsonObject* f = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : nullptr;
        if (f) {
          listing.files.push_back({json_object_get_string_member_with_default(f, "path", ""),
                                   json_object_get_string_member_with_default(f, "etag", ""),
                                   json_object_get_int_member_with_default(f, "size", 0)});
        }
      }
      JsonArray* folders = arrayMember(entry, "folders");
      for (guint i = 0; folders && i < json_array_get_length(folders); ++i) {
        JsonNode* node = json_array_get_element(folders, i);
        JsonObject* f = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : nullptr;
        if (f) {
          listing.folders.emplace_back(json_object_get_string_member_with_default(f, "path", ""),
                                       json_object_get_string_member_with_default(f, "etag", ""));
        }
      }
      out[folder] = std::move(listing);
    }
    g_list_free(names);
  }
  g_object_unref(parser);
  return out;
}

void saveListing(const fs::path& file, const std::string& key, const std::map<std::string, FolderListing>& listing) {
  JsonObject* object = json_object_new();
  for (const auto& [folder, entry] : listing) {
    JsonObject* item = json_object_new();
    json_object_set_string_member(item, "etag", entry.etag.c_str());
    JsonArray* files = json_array_new();
    for (const auto& f : entry.files) {
      JsonObject* o = json_object_new();
      json_object_set_string_member(o, "path", f.path.c_str());
      json_object_set_string_member(o, "etag", f.etag.c_str());
      json_object_set_int_member(o, "size", f.size);
      json_array_add_object_element(files, o);
    }
    json_object_set_array_member(item, "files", files);
    JsonArray* folders = json_array_new();
    for (const auto& [path, etag] : entry.folders) {
      JsonObject* o = json_object_new();
      json_object_set_string_member(o, "path", path.c_str());
      json_object_set_string_member(o, "etag", etag.c_str());
      json_array_add_object_element(folders, o);
    }
    json_object_set_array_member(item, "folders", folders);
    json_object_set_object_member(object, folder.c_str(), item);
  }
  JsonObject* top = json_object_new();
  json_object_set_int_member(top, "version", 2);
  json_object_set_string_member(top, "key", key.c_str());
  json_object_set_object_member(top, "folders", object);
  JsonNode* root = json_node_new(JSON_NODE_OBJECT);
  json_node_take_object(root, top);
  JsonGenerator* generator = json_generator_new();
  json_generator_set_root(generator, root);
  gsize length = 0;
  gchar* text = json_generator_to_data(generator, &length);
  writeFile(file, std::string_view(text, length));
  g_free(text);
  g_object_unref(generator);
  json_node_unref(root);
}

} // namespace

std::optional<std::string> WebDav::relative(const std::string& href) const {
  // hrefs may be absolute URLs or paths, escaped.
  auto path = href;
  if (const auto scheme = path.find("://"); scheme != std::string::npos) {
    const auto slash = path.find('/', scheme + 3);
    path = slash == std::string::npos ? "/" : path.substr(slash);
  }
  char* decoded = g_uri_unescape_string(path.c_str(), nullptr);
  if (!decoded) {
    return std::nullopt; // not a name a file can have here
  }
  path = decoded;
  g_free(decoded);
  if (!path.starts_with(m_prefix)) {
    return std::nullopt;
  }
  path.erase(0, m_prefix.size());
  while (path.ends_with('/')) {
    path.pop_back();
  }
  return path;
}

std::vector<RemoteFile> WebDav::list() {
  static constexpr std::string_view query =
      R"(<?xml version="1.0"?><d:propfind xmlns:d="DAV:"><d:prop><d:resourcetype/><d:getetag/>)"
      R"(<d:getcontentlength/></d:prop></d:propfind>)";
  const auto previous = loadListing(m_cacheFile, m_cacheKey);
  std::map<std::string, FolderListing> current;
  std::vector<RemoteFile> out;
  // A folder whose ETag did not move is taken whole from the last listing, subfolders included,
  // and checked against the rules again: a file left out now must never look deleted here.
  std::function<void(const std::string&)> reuse = [&](const std::string& folder) {
    const auto& entry = previous.at(folder);
    auto& kept = current[folder];
    kept.etag = entry.etag;
    for (const auto& file : entry.files) {
      if (m_include(file.path)) {
        kept.files.push_back(file);
        out.push_back(file);
      }
    }
    for (const auto& [sub, etag] : entry.folders) {
      if (m_include(sub + "/")) {
        kept.folders.emplace_back(sub, etag);
        if (previous.contains(sub)) {
          reuse(sub);
        }
      }
    }
  };
  // Depth 1, folder by folder: servers like Nextcloud refuse "infinity".
  std::vector<std::pair<std::string, std::string>> folders{{"", ""}};
  while (!folders.empty()) {
    const auto [folder, knownEtag] = folders.back();
    folders.pop_back();
    if (!knownEtag.empty() && previous.contains(folder) && previous.at(folder).etag == knownEtag) {
      reuse(folder);
      continue;
    }
    const auto response = request("PROPFIND", folder.empty() ? std::string{} : folder + "/", query,
                                  {"Depth: 1", "Content-Type: application/xml; charset=utf-8"});
    if (response.status == 404 && folder.empty()) {
      throw std::runtime_error("The sync folder does not exist on the server.");
    }
    if (response.status != 207) {
      throw std::runtime_error(std::format("The server answered {} when listing files.", response.status));
    }
    FolderListing listing;
    for (const auto& item : parseMultistatus(response.body)) {
      const auto found = relative(item.href);
      if (!found) {
        continue;
      }
      const auto& path = *found;
      if (path == folder) {
        listing.etag = item.etag; // the folder itself
        continue;
      }
      // Never a name that leads outside the folder ("..") or into a part of it not asked for.
      if (!safePath(path) || (!folder.empty() && !path.starts_with(folder + "/"))
          || !m_include(item.folder ? path + "/" : path)) {
        continue;
      }
      if (item.folder) {
        listing.folders.emplace_back(path, item.etag);
        folders.emplace_back(path, item.etag);
      } else {
        listing.files.push_back({path, item.etag, item.size});
        out.push_back({path, item.etag, item.size});
      }
    }
    current[folder] = std::move(listing);
  }
  if (!m_cacheFile.empty()) {
    saveListing(m_cacheFile, m_cacheKey, current);
  }
  return out;
}

void WebDav::check() {
  static constexpr std::string_view query =
      R"(<?xml version="1.0"?><d:propfind xmlns:d="DAV:"><d:prop><d:resourcetype/></d:prop></d:propfind>)";
  const auto response = request("PROPFIND", {}, query, {"Depth: 0", "Content-Type: application/xml; charset=utf-8"});
  if (response.status == 404) {
    throw std::runtime_error("The server has no folder at that address.");
  }
  if (response.status != 207) {
    throw std::runtime_error(std::format("The server answered {} instead of listing the folder.", response.status));
  }
}

std::string WebDav::get(const std::string& path, std::string& etag) {
  auto response = request("GET", path, {}, {});
  if (response.status != 200) {
    throw std::runtime_error(std::format("Downloading “{}” failed ({}).", path, response.status));
  }
  etag = response.etag;
  return std::move(response.body);
}

void WebDav::makeFolders(const std::string& path) {
  std::size_t at = 0;
  while ((at = path.find('/', at)) != std::string::npos) {
    request("MKCOL", path.substr(0, at) + "/", {}, {}); // 405 when it already exists: fine
    ++at;
  }
}

std::string WebDav::put(const std::string& path, std::string_view data, const std::string& ifMatch) {
  const std::vector<std::string> guard{ifMatch.empty() ? std::string("If-None-Match: *")
                                                       : std::format("If-Match: \"{}\"", ifMatch)};
  auto response = request("PUT", path, data, guard);
  if (response.status == 409 || response.status == 404) {
    makeFolders(path);
    response = request("PUT", path, data, guard);
  }
  if (response.status == 412) {
    throw std::runtime_error(std::format("“{}” changed on the server meanwhile; it syncs next time.", path));
  }
  if (response.status < 200 || response.status >= 300) {
    throw std::runtime_error(std::format("Uploading “{}” failed ({}).", path, response.status));
  }
  return !response.etag.empty() ? response.etag : etagOf(path);
}

std::string WebDav::etagOf(const std::string& path) {
  // The server did not say in its answer to the upload: ask about that one file.
  static constexpr std::string_view query =
      R"(<?xml version="1.0"?><d:propfind xmlns:d="DAV:"><d:prop><d:getetag/></d:prop></d:propfind>)";
  const auto response = request("PROPFIND", path, query, {"Depth: 0", "Content-Type: application/xml; charset=utf-8"});
  if (response.status != 207) {
    return {};
  }
  const auto items = parseMultistatus(response.body);
  return items.empty() ? std::string{} : items.front().etag;
}

std::string Remote::getFile(const std::string& path, const fs::path& target) {
  std::string etag;
  writeFile(target, get(path, etag));
  return etag;
}

std::string Remote::putFile(const std::string& path, const fs::path& source, const std::string& ifMatch) {
  return put(path, readFile(source), ifMatch);
}

std::string WebDav::getFile(const std::string& path, const fs::path& target) {
  fs::create_directories(target.parent_path());
  std::FILE* file = std::fopen(target.c_str(), "wb");
  if (!file) {
    throw std::runtime_error("could not write " + target.string());
  }
  Response response;
  try {
    response = request("GET", path, {}, {}, file);
  } catch (...) {
    std::fclose(file);
    std::error_code ignored;
    fs::remove(target, ignored);
    throw;
  }
  const bool written = std::fclose(file) == 0;
  if (response.status != 200 || !written) {
    std::error_code ignored;
    fs::remove(target, ignored);
    throw std::runtime_error(std::format("Downloading “{}” failed ({}).", path, response.status));
  }
  return response.etag;
}

std::string WebDav::putFile(const std::string& path, const fs::path& source, const std::string& ifMatch) {
  std::error_code error;
  const auto size = static_cast<std::int64_t>(fs::file_size(source, error));
  std::FILE* file = std::fopen(source.c_str(), "rb");
  if (!file || error) {
    if (file) std::fclose(file);
    throw std::runtime_error("could not read " + source.string());
  }
  const std::vector<std::string> guard{ifMatch.empty() ? std::string("If-None-Match: *")
                                                       : std::format("If-Match: \"{}\"", ifMatch)};
  Response response;
  try {
    response = request("PUT", path, {}, guard, nullptr, file, size);
    if (response.status == 409 || response.status == 404) {
      makeFolders(path);
      std::rewind(file);
      response = request("PUT", path, {}, guard, nullptr, file, size);
    }
  } catch (...) {
    std::fclose(file);
    throw;
  }
  std::fclose(file);
  if (response.status == 412) {
    throw std::runtime_error(std::format("“{}” changed on the server meanwhile; it syncs next time.", path));
  }
  if (response.status < 200 || response.status >= 300) {
    throw std::runtime_error(std::format("Uploading “{}” failed ({}).", path, response.status));
  }
  return !response.etag.empty() ? response.etag : etagOf(path);
}

void WebDav::remove(const std::string& path, const std::string& ifMatch) {
  const auto response = request("DELETE", path, {}, {std::format("If-Match: \"{}\"", ifMatch)});
  if (response.status != 204 && response.status != 200 && response.status != 404) {
    throw std::runtime_error(std::format("Deleting “{}” on the server failed ({}).", path, response.status));
  }
}

bool WebDav::removeFolder(const std::string& path) {
  // Look first, without the pair's rules: a folder that still holds anything (a file left out
  // here, another device's new file) stays. The DELETE is guarded by the folder's ETag, which
  // changes as soon as anything arrives in it.
  static constexpr std::string_view query =
      R"(<?xml version="1.0"?><d:propfind xmlns:d="DAV:"><d:prop><d:resourcetype/><d:getetag/></d:prop></d:propfind>)";
  const auto listing = request("PROPFIND", path + "/", query, {"Depth: 1", "Content-Type: application/xml; charset=utf-8"});
  if (listing.status == 404) {
    return true;
  }
  if (listing.status != 207) {
    throw std::runtime_error(std::format("The server answered {} when looking into “{}”.", listing.status, path));
  }
  std::string etag;
  for (const auto& item : parseMultistatus(listing.body)) {
    const auto found = relative(item.href);
    if (found && *found == path) {
      etag = item.etag;
    } else {
      return false;
    }
  }
  std::vector<std::string> guard;
  if (!etag.empty()) {
    guard.push_back(std::format("If-Match: \"{}\"", etag));
  }
  const auto response = request("DELETE", path + "/", {}, guard);
  if (response.status == 412) {
    return false;
  }
  if (response.status != 204 && response.status != 200 && response.status != 404) {
    throw std::runtime_error(std::format("Deleting the folder “{}” on the server failed ({}).", path, response.status));
  }
  return true;
}

const char* kindName(Event::Kind kind) {
  switch (kind) {
  case Event::Kind::Upload: return "upload";
  case Event::Kind::Download: return "download";
  case Event::Kind::DeletedHere: return "deleted-here";
  case Event::Kind::DeletedThere: return "deleted-there";
  case Event::Kind::Merged: return "merged";
  case Event::Kind::Conflict: return "conflict";
  case Event::Kind::Error: return "error";
  }
  return "?";
}

Report run(const fs::path& vault, const fs::path& stateDir, Remote& remote, const Options& options) {
  const bool allowMassDelete = options.allowMassDelete;
  Report report;
  try {
    const auto tell = [&options](Progress progress) {
      if (options.progress) {
        options.progress(progress);
      }
    };
    tell({});
    std::error_code error;
    // One run per pair at a time (the daemon, a `navette sync` in a terminal): two would act on
    // the same files from the same state. The state holds copies of the files: private.
    int lock = -1;
    struct Unlock {
      int& fd;
      ~Unlock() {
        if (fd >= 0) {
          close(fd);
        }
      }
    } unlock{lock};
    if (!options.dryRun) {
      fs::create_directories(stateDir);
      fs::permissions(stateDir, fs::perms::owner_all, error);
      lock = open((stateDir / "lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
        report.error = "Another sync of this pair is running; this one did nothing.";
        return report;
      }
    }
    const auto stateFile = stateDir / "state.json";
    const auto withStamp = [](const fs::path& file, Entry entry) {
      const auto [size, ctime] = stamp(file);
      entry.size = size;
      entry.ctime = ctime;
      return entry;
    };
    const auto baseDir = stateDir / "base";
    std::string savedFor;
    auto state = loadState(stateFile, savedFor);
    const auto identity = options.identity.empty() ? savedFor : options.identity;
    if (!savedFor.empty() && savedFor != identity && !state.empty()) {
      // The pair now points at another folder or server: what was synced with the old one says
      // nothing about this one, and would make its files look deleted.
      state.clear();
      if (!options.dryRun) {
        std::error_code ignored;
        fs::remove_all(baseDir, ignored);
      }
      report.notices.emplace_back("The pair's folder or server changed, so this sync starts over: files on both "
                                  "sides are compared, and nothing is deleted.");
    }

    // This side: every syncable file and its hash. The folder must be there and readable:
    // a missing folder (an unplugged drive) would otherwise look like every file deleted.
    if (!fs::is_directory(vault, error)) {
      throw std::runtime_error("The local folder does not exist: " + vault.string());
    }
    std::map<std::string, std::string> local; // path -> hash
    std::map<std::string, std::pair<std::int64_t, std::int64_t>> scanned; // path -> size, change time
    // Folders (ending in '/') and files that could not be read: left alone on both sides, as
    // their files would otherwise look deleted.
    std::vector<std::string> unreadable;
    // Symbolic links are never followed or synced, like the Nextcloud client: what they point
    // to could be outside the folder. Left alone on both sides, so nothing is written through
    // them or deleted because of them.
    auto& links = report.links;
    const auto skipped = [&unreadable, &links](const std::string& path) {
      return std::ranges::any_of(unreadable, [&path](const std::string& item) {
               return path == item || (item.ends_with('/') && path.starts_with(item));
             })
             || std::ranges::any_of(links, [&path](const std::string& link) {
                  return path == link || (path.starts_with(link) && path[link.size()] == '/');
                });
    };
    const auto unreadableHere = [&](const std::string& path, const std::string& why) {
      unreadable.push_back(path);
      report.events.push_back({Event::Kind::Error, path, "could not be read here, so it was left alone: " + why});
      if (report.error.empty()) {
        report.error = std::format("“{}” could not be read here, so it was left alone.", path);
      }
    };
    std::function<void(const fs::path&, const std::string&)> walk = [&](const fs::path& folder,
                                                                          const std::string& prefix) {
      std::error_code failure;
      fs::directory_iterator it(folder, failure);
      for (; !failure && it != fs::directory_iterator(); it.increment(failure)) {
        const auto relative = prefix + it->path().filename().string();
        std::error_code ignored;
        if (it->is_symlink(ignored)) {
          if (options.include(relative) || options.include(relative + "/")) {
            links.push_back(relative);
          }
          continue;
        }
        const auto type = it->status(ignored).type();
        if (ignored && type != fs::file_type::not_found) {
          // Listed but not looked at (a folder without search permission): never "deleted".
          if (options.include(relative) || options.include(relative + "/")) {
            unreadableHere(relative, ignored.message());
          }
          continue;
        }
        if (type == fs::file_type::directory) {
          if (options.include(relative + "/")) {
            walk(it->path(), relative + "/");
          }
        } else if (type == fs::file_type::regular && options.include(relative)) {
          // Same size and change time as when last hashed: the hash still holds. The stamp is
          // taken before reading, so an edit made while hashing is seen next time.
          const auto stamped = stamp(it->path());
          const auto known = state.find(relative);
          if (known != state.end() && known->second.size == stamped.first && known->second.ctime == stamped.second
              && !known->second.hash.empty()) {
            local[relative] = known->second.hash;
          } else {
            try {
              local[relative] = sha256File(it->path());
              if (known != state.end() && known->second.hash == local[relative]) {
                std::tie(known->second.size, known->second.ctime) = stamped; // touched, not changed
              }
            } catch (const std::exception&) {
              const int code = errno;
              if (fs::exists(it->path(), ignored) || ignored) {
                unreadableHere(relative, std::strerror(code));
              }
              continue; // gone meanwhile: really not here
            }
          }
          scanned[relative] = stamped;
        }
      }
      if (failure) {
        if (prefix.empty()) {
          throw std::runtime_error(std::format("Could not read the local folder: {}", failure.message()));
        }
        unreadableHere(prefix, failure.message());
      }
    };
    walk(vault, "");
    std::ranges::sort(links);
    std::map<std::string, RemoteFile> there;
    for (auto& file : remote.list()) {
      if (!safePath(file.path)) {
        report.events.push_back({Event::Kind::Error, file.path, "the server listed a name that leads outside the folder; left alone"});
        continue;
      }
      if (options.include(file.path)) { // the rules decide here too, whatever the server lists
        there[file.path] = file;
      }
    }

    std::set<std::string> paths;
    for (const auto& [path, hash] : local) paths.insert(path);
    for (const auto& [path, file] : there) paths.insert(path);
    for (const auto& [path, entry] : state) paths.insert(path);

    enum class Step { None, Upload, Download, DeleteHere, DeleteThere, Both, Forget };
    std::vector<std::pair<std::string, Step>> plan;
    int deletions = 0;
    for (const auto& path : paths) {
      if (skipped(path)) {
        continue;
      }
      const auto l = local.find(path);
      const auto r = there.find(path);
      const auto s = state.find(path);
      const bool hasL = l != local.end();
      const bool hasR = r != there.end();
      Step step = Step::None;
      if (s == state.end()) {
        step = hasL && hasR ? Step::Both : hasL ? Step::Upload : hasR ? Step::Download : Step::None;
      } else {
        const bool changedL = !hasL || l->second != s->second.hash;
        const bool changedR = !hasR || r->second.etag != s->second.etag;
        if (!hasL && !hasR) {
          step = Step::Forget;
        } else if (!hasL) {
          step = changedR ? Step::Download : Step::DeleteThere; // deleted here
        } else if (!hasR) {
          step = changedL ? Step::Upload : Step::DeleteHere; // deleted on the server
        } else if (changedL && changedR) {
          step = Step::Both;
        } else if (changedL) {
          step = Step::Upload;
        } else if (changedR) {
          step = Step::Download;
        }
      }
      if (step == Step::DeleteHere || step == Step::DeleteThere) {
        ++deletions;
      }
      if (step != Step::None) {
        plan.emplace_back(path, step);
      }
    }
    // Something wiping most files (a broken mount, an emptied folder) should not spread. A side
    // that is empty while the last sync saw files is that case however few files there were:
    // nothing at all syncs then. Otherwise only the deletions wait, and everything else goes on,
    // so a big clean-up never keeps an edit from the other devices.
    const auto total = std::max<std::size_t>(local.size(), there.size());
    const bool emptied = state.size() >= 2 && (local.empty() || there.empty()) && unreadable.empty();
    if (!allowMassDelete && deletions > 0 && emptied) {
      report.error = std::format("Sync stopped: {} {} would be deleted{}. Check both sides, then run "
                                 "`navette sync NAME --force`.",
                                 deletions, deletions == 1 ? "file" : "files",
                                 local.empty() ? " on the server, as the local folder is empty"
                                               : " here, as the server's folder is empty");
      report.massDelete = true;
      return report;
    }
    // Deletions that wait keep waiting, also when new files make them a smaller share.
    const auto heldMark = stateDir / "held";
    const bool hold = !allowMassDelete && deletions > 5
                      && (static_cast<std::size_t>(deletions) * 4 > total || fs::exists(heldMark, error));
    if (hold) {
      std::erase_if(plan, [](const auto& item) { return item.second == Step::DeleteHere || item.second == Step::DeleteThere; });
      report.massDelete = true;
    }
    if (!options.dryRun) {
      if (hold) {
        writeFile(heldMark, "");
      } else {
        fs::remove(heldMark, error);
      }
    }
    const auto heldMessage = std::format("{} files would be deleted, so they wait; everything else syncs. Check both "
                                         "sides, then run `navette sync NAME --force`.", deletions);

    // A folder deleted here goes on the server too, after its files: only a folder whose files
    // were synced before (`deleted` holds those just deleted there), that is really missing here
    // (not unreadable, not a link, not left out by the rules), and that holds nothing else
    // there. The server checks the last part itself (WebDav::removeFolder). Deepest first.
    const auto goneFolders = [&](const std::set<std::string>& deleted) {
      std::set<std::string> folders;
      for (const auto& path : deleted) {
        for (auto slash = path.rfind('/'); slash != std::string::npos && slash > 0; slash = path.rfind('/', slash - 1)) {
          folders.insert(path.substr(0, slash));
        }
      }
      std::vector<std::string> out;
      for (const auto& folder : folders) {
        const auto prefix = folder + "/";
        std::error_code ignored;
        if (skipped(prefix) || skipped(folder) || !options.include(prefix)
            || fs::symlink_status(vault / folder, ignored).type() != fs::file_type::not_found) {
          continue;
        }
        bool remains = false;
        for (auto it = there.lower_bound(prefix); it != there.end() && it->first.starts_with(prefix); ++it) {
          remains |= !deleted.contains(it->first);
        }
        if (!remains) {
          out.push_back(folder);
        }
      }
      std::ranges::stable_sort(out, std::greater{}, [](const std::string& folder) { return std::ranges::count(folder, '/'); });
      return out;
    };

    if (options.dryRun) {
      // The plan as events: what a real run would do, before it looks inside changed files.
      for (const auto& [path, step] : plan) {
        switch (step) {
        case Step::Upload:
          report.events.push_back({Event::Kind::Upload, path, "would upload", !there.contains(path)});
          ++report.uploaded;
          break;
        case Step::Download:
          report.events.push_back({Event::Kind::Download, path, "would download", !local.contains(path)});
          ++report.downloaded;
          break;
        case Step::DeleteHere: report.events.push_back({Event::Kind::DeletedHere, path, "would delete here"}); ++report.deletedHere; break;
        case Step::DeleteThere: report.events.push_back({Event::Kind::DeletedThere, path, "would delete on the server"}); ++report.deletedThere; break;
        case Step::Both:
          report.events.push_back({Event::Kind::Merged, path,
                                   state.contains(path) ? "changed on both sides: would merge or keep both"
                                                        : "on both sides: would compare, keep both if different"});
          break;
        default: break;
        }
      }
      std::set<std::string> planned;
      for (const auto& [path, step] : plan) {
        if (step == Step::DeleteThere) {
          planned.insert(path);
        }
      }
      for (const auto& folder : goneFolders(planned)) {
        report.events.push_back({Event::Kind::DeletedThere, folder + "/", "would delete the folder on the server"});
      }
      if (hold) {
        report.error = heldMessage;
      }
      tell({.phase = Progress::Phase::Done, .done = plan.size(), .total = plan.size()});
      return report;
    }
    const auto saveBaseFile = [&](const std::string& path, const fs::path& file) {
      std::error_code ignored;
      if (static_cast<std::int64_t>(fs::file_size(file, ignored)) <= textLimit) {
        const auto text = readFile(file);
        if (mergeable(text)) {
          writeFile(baseDir / path, text);
          return;
        }
      }
      fs::remove(baseDir / path, ignored);
    };
    const auto saveBase = [&](const std::string& path, std::string_view text) {
      std::error_code ignored;
      if (mergeable(text)) {
        writeFile(baseDir / path, text);
      } else {
        fs::remove(baseDir / path, ignored);
      }
    };
    // A file about to be replaced or trashed here must be as the scan found it: an edit made
    // while the run went on wins, and the file syncs again next time. `part` goes if not.
    const auto unchangedSinceScan = [&](const std::string& path, const fs::path& part) {
      const auto found = scanned.find(path);
      std::error_code missing;
      const bool present = fs::exists(vault / path, missing);
      const bool same = found == scanned.end() ? !present : present && stamp(vault / path) == found->second;
      if (!same) {
        if (!part.empty()) {
          fs::remove(part, missing);
        }
        throw std::runtime_error("changed here during the sync; it syncs next time");
      }
    };
    // A conflict copy's name that no file here or on the server has yet.
    const auto freeConflictName = [&](const std::string& path) {
      for (int copy = 1;; ++copy) {
        auto name = conflictName(path, copy);
        std::error_code ignored;
        if (!fs::exists(vault / name, ignored) && !there.contains(name)) {
          return name;
        }
      }
    };
    std::set<std::string> deletedThere;
    std::size_t done = 0;
    // Saved along the way too, so a run cut short (a reboot, a crash) resumes where it was.
    auto saved = std::chrono::steady_clock::now();
    const auto cancelled = [&options] { return options.cancel && options.cancel->load(); };
    for (const auto& [path, step] : plan) {
      if (cancelled()) {
        report.cancelled = true;
        break;
      }
      tell({.phase = Progress::Phase::Working, .done = done, .total = plan.size(), .path = path});
      const auto eventsBefore = report.events.size();
      try {
        const auto file = vault / path;
        switch (step) {
        case Step::Upload: {
          const auto r = there.find(path);
          const auto stamped = stamp(file); // before reading: an edit during the upload is seen next time
          const auto hash = sha256File(file);
          const auto etag = remote.putFile(path, file, r != there.end() ? r->second.etag : std::string{});
          state[path] = {hash, etag, stamped.first, stamped.second};
          saveBaseFile(path, file);
          ++report.uploaded;
          report.events.push_back({Event::Kind::Upload, path, {}, r == there.end()});
          break;
        }
        case Step::Download: {
          const bool created = !fs::exists(file, error);
          // Into a part file first: a cut connection never leaves half a file in place.
          const fs::path part = file.string() + ".navette.part";
          auto etag = remote.getFile(path, part);
          if (etag.empty()) {
            etag = there[path].etag;
          }
          const auto hash = sha256File(part);
          unchangedSinceScan(path, part);
          keepMode(file, part);
          const auto stamped = stamp(part); // the rename changes the time, so the next scan hashes it once more
          fs::rename(part, file);
          state[path] = {hash, etag, stamped.first, stamped.second};
          saveBaseFile(path, file);
          ++report.downloaded;
          report.events.push_back({Event::Kind::Download, path, {}, created});
          break;
        }
        case Step::DeleteHere: {
          unchangedSinceScan(path, {});
          // Into the desktop Trash, so it can be brought back.
          const bool trashed = discard(file, options.trashToDesktop);
          state.erase(path);
          fs::remove(baseDir / path, error);
          // A folder emptied by deletions from the server goes too, as it did there.
          for (auto slash = path.rfind('/'); slash != std::string::npos && slash > 0; slash = path.rfind('/', slash - 1)) {
            std::error_code notEmpty;
            const auto folder = vault / path.substr(0, slash);
            if (!fs::is_empty(folder, notEmpty) || notEmpty || !fs::remove(folder, notEmpty)) {
              break;
            }
          }
          ++report.deletedHere;
          report.events.push_back({Event::Kind::DeletedHere, path, trashed ? "moved to Trash" : "deleted"});
          break;
        }
        case Step::DeleteThere:
          remote.remove(path, there[path].etag);
          deletedThere.insert(path);
          state.erase(path);
          fs::remove(baseDir / path, error);
          ++report.deletedThere;
          report.events.push_back({Event::Kind::DeletedThere, path, {}});
          break;
        case Step::Forget:
          state.erase(path);
          fs::remove(baseDir / path, error);
          break;
        case Step::Both: {
          // Never synced before (a new device or pair): this side's copy may be stale, so the
          // server's version stays the file and this one is kept beside it. With a history,
          // both sides really edited it: this side's version goes up, the server's beside it.
          const bool known = state.contains(path);
          std::error_code sizeError;
          const bool large = static_cast<std::int64_t>(fs::file_size(file, sizeError)) > textLimit
                             || there[path].size > textLimit;
          if (large) {
            // Too big to merge: compare, and keep both when they differ.
            const fs::path part = file.string() + ".navette.part";
            auto etag = remote.getFile(path, part);
            if (etag.empty()) {
              etag = there[path].etag;
            }
            const auto stamped = stamp(file);
            const auto mine = sha256File(file);
            const auto theirs = sha256File(part);
            if (theirs == mine) {
              fs::remove(part, error);
              state[path] = {mine, etag, stamped.first, stamped.second};
              break;
            }
            unchangedSinceScan(path, part);
            const auto copy = freeConflictName(path);
            if (!known) {
              keepMode(file, part);
              fs::rename(file, vault / copy);
              const auto placed = stamp(part);
              fs::rename(part, file);
              report.events.push_back({Event::Kind::Conflict, path, "this device's version kept as " + copy});
              state[path] = {theirs, etag, placed.first, placed.second};
              ++report.conflicts;
              break;
            }
            fs::rename(part, vault / copy);
            report.events.push_back({Event::Kind::Conflict, path, "server version kept as " + copy});
            const auto newEtag = remote.putFile(path, file, etag);
            state[path] = {mine, newEtag, stamped.first, stamped.second};
            ++report.conflicts;
            break;
          }
          const auto stamped = stamp(file);
          const auto mine = readFile(file);
          std::string etag;
          const auto theirs = remote.get(path, etag);
          if (etag.empty()) {
            etag = there[path].etag;
          }
          if (mine == theirs) {
            state[path] = {sha256(mine), etag, stamped.first, stamped.second};
            saveBase(path, mine);
            break;
          }
          // What was read must still be the file before it is replaced.
          const auto replace = [&](std::string_view data) {
            if (stamp(file) != stamped) {
              throw std::runtime_error("changed here during the sync; it syncs next time");
            }
            const auto mode = fs::status(file, error).permissions();
            writeFile(file, data);
            if (!error) {
              fs::permissions(file, mode, error);
            }
            return withStamp(file, {sha256(data), {}});
          };
          std::optional<std::string> merged;
          if (mergeable(mine) && mergeable(theirs) && fs::exists(baseDir / path)) {
            merged = merge3(readFile(baseDir / path), mine, theirs);
          }
          if (merged) {
            auto entry = replace(*merged);
            entry.etag = remote.put(path, *merged, etag);
            state[path] = entry;
            saveBase(path, *merged);
            ++report.merged;
            report.events.push_back({Event::Kind::Merged, path, "changed on both sides, merged"});
          } else if (!known) {
            const auto copy = freeConflictName(path);
            writeFile(vault / copy, mine);
            auto entry = replace(theirs);
            entry.etag = etag;
            state[path] = entry;
            report.events.push_back({Event::Kind::Conflict, path, "this device's version kept as " + copy});
            saveBase(path, theirs);
            ++report.conflicts;
          } else {
            // Keep both: the server's version beside this one, which goes up as the file.
            const auto copy = freeConflictName(path);
            writeFile(vault / copy, theirs);
            report.events.push_back({Event::Kind::Conflict, path, "server version kept as " + copy});
            const auto newEtag = remote.put(path, mine, etag);
            state[path] = {sha256(mine), newEtag, stamped.first, stamped.second};
            saveBase(path, mine);
            ++report.conflicts;
          }
          break;
        }
        case Step::None: break;
        }
      } catch (const std::exception& failure) {
        if (cancelled()) {
          report.cancelled = true;
          break; // the transfer was stopped on request: not an error
        }
        report.events.push_back({Event::Kind::Error, path, failure.what()});
        if (report.error.empty()) {
          report.error = failure.what(); // keep going; the rest may still sync
        }
      }
      ++done;
      tell({.phase = Progress::Phase::Working, .done = done, .total = plan.size(), .path = path,
            .event = report.events.size() > eventsBefore ? &report.events.back() : nullptr});
      if (std::chrono::steady_clock::now() - saved > std::chrono::seconds(10)) {
        saveState(stateFile, identity, state);
        saved = std::chrono::steady_clock::now();
      }
    }
    saveState(stateFile, identity, state);
    for (const auto& folder : report.cancelled ? std::vector<std::string>{} : goneFolders(deletedThere)) {
      try {
        if (remote.removeFolder(folder)) {
          report.events.push_back({Event::Kind::DeletedThere, folder + "/", "folder"});
        }
      } catch (const std::exception& failure) {
        report.events.push_back({Event::Kind::Error, folder + "/", failure.what()});
        if (report.error.empty()) {
          report.error = failure.what();
        }
      }
      if (!report.events.empty() && report.events.back().path == folder + "/") {
        tell({.phase = Progress::Phase::Working, .done = plan.size(), .total = plan.size(), .path = folder + "/",
              .event = &report.events.back()});
      }
    }
    if (hold && report.error.empty()) {
      report.error = heldMessage;
    }
    tell({.phase = Progress::Phase::Done, .done = plan.size(), .total = plan.size()});
  } catch (const std::exception& failure) {
    report.error = failure.what();
  }
  return report;
}

} // namespace navette::sync
