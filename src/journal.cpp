#include "journal.h"

#include "config.h"

#include <glib.h>
#include <json-glib/json-glib.h>
#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <ctime>
#include <deque>
#include <format>
#include <fstream>

namespace fs = std::filesystem;

namespace navette {
namespace {

std::string toJson(JsonNode* root) {
  JsonGenerator* generator = json_generator_new();
  json_generator_set_root(generator, root);
  gsize length = 0;
  gchar* text = json_generator_to_data(generator, &length);
  std::string out(text, length);
  g_free(text);
  g_object_unref(generator);
  return out;
}

void writeAtomically(const fs::path& file, const std::string& text) {
  fs::create_directories(file.parent_path());
  g_file_set_contents_full(file.c_str(), text.data(), static_cast<gssize>(text.size()), G_FILE_SET_CONTENTS_CONSISTENT,
                           0600, nullptr);
}

JsonNode* parse(const std::string& text, JsonParser*& parser) {
  parser = json_parser_new();
  if (!json_parser_load_from_data(parser, text.data(), static_cast<gssize>(text.size()), nullptr)) {
    return nullptr;
  }
  return json_parser_get_root(parser);
}

std::string readFile(const fs::path& file) {
  gchar* data = nullptr;
  gsize length = 0;
  if (!g_file_get_contents(file.c_str(), &data, &length, nullptr)) {
    return {};
  }
  std::string out(data, length);
  g_free(data);
  return out;
}

} // namespace

std::int64_t now() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

Status readStatus() {
  Status status;
  JsonParser* parser = nullptr;
  if (JsonNode* root = parse(readFile(stateDir() / "status.json"), parser); root && JSON_NODE_HOLDS_OBJECT(root)) {
    JsonObject* object = json_node_get_object(root);
    status.pid = static_cast<int>(json_object_get_int_member_with_default(object, "pid", 0));
    status.updated = json_object_get_int_member_with_default(object, "updated", 0);
    JsonNode* pairsNode = json_object_get_member(object, "pairs");
    if (pairsNode && JSON_NODE_HOLDS_OBJECT(pairsNode)) {
      JsonObject* pairs = json_node_get_object(pairsNode);
      GList* names = json_object_get_members(pairs);
      for (GList* it = names; it; it = it->next) {
        const char* name = static_cast<const char*>(it->data);
        JsonNode* itemNode = json_object_get_member(pairs, name);
        if (!itemNode || !JSON_NODE_HOLDS_OBJECT(itemNode)) {
          continue;
        }
        JsonObject* item = json_node_get_object(itemNode);
        PairStatus pair;
        pair.state = json_object_get_string_member_with_default(item, "state", "idle");
        pair.lastSync = json_object_get_int_member_with_default(item, "last_sync", 0);
        pair.lastRun = json_object_get_int_member_with_default(item, "last_run", 0);
        pair.started = json_object_get_int_member_with_default(item, "started", 0);
        pair.lastError = json_object_get_string_member_with_default(item, "last_error", "");
        pair.uploaded = static_cast<int>(json_object_get_int_member_with_default(item, "uploaded", 0));
        pair.downloaded = static_cast<int>(json_object_get_int_member_with_default(item, "downloaded", 0));
        pair.deleted = static_cast<int>(json_object_get_int_member_with_default(item, "deleted", 0));
        pair.conflicts = static_cast<int>(json_object_get_int_member_with_default(item, "conflicts", 0));
        pair.done = static_cast<std::size_t>(json_object_get_int_member_with_default(item, "done", 0));
        pair.total = static_cast<std::size_t>(json_object_get_int_member_with_default(item, "total", 0));
        pair.current = json_object_get_string_member_with_default(item, "current", "");
        status.pairs[name] = pair;
      }
      g_list_free(names);
    }
  }
  if (parser) {
    g_object_unref(parser);
  }
  return status;
}

void writeStatus(const Status& status) {
  JsonObject* pairs = json_object_new();
  for (const auto& [name, pair] : status.pairs) {
    JsonObject* item = json_object_new();
    json_object_set_string_member(item, "state", pair.state.c_str());
    json_object_set_int_member(item, "last_sync", pair.lastSync);
    json_object_set_int_member(item, "last_run", pair.lastRun);
    json_object_set_int_member(item, "started", pair.started);
    json_object_set_string_member(item, "last_error", pair.lastError.c_str());
    json_object_set_int_member(item, "uploaded", pair.uploaded);
    json_object_set_int_member(item, "downloaded", pair.downloaded);
    json_object_set_int_member(item, "deleted", pair.deleted);
    json_object_set_int_member(item, "conflicts", pair.conflicts);
    json_object_set_int_member(item, "done", static_cast<gint64>(pair.done));
    json_object_set_int_member(item, "total", static_cast<gint64>(pair.total));
    json_object_set_string_member(item, "current", pair.current.c_str());
    json_object_set_object_member(pairs, name.c_str(), item);
  }
  JsonObject* object = json_object_new();
  json_object_set_int_member(object, "pid", status.pid);
  json_object_set_int_member(object, "updated", status.updated);
  json_object_set_object_member(object, "pairs", pairs);
  JsonNode* root = json_node_new(JSON_NODE_OBJECT);
  json_node_take_object(root, object);
  writeAtomically(stateDir() / "status.json", toJson(root));
  json_node_unref(root);
}

bool daemonRunning(const Status& status) {
  if (status.pid <= 0) {
    return false;
  }
  // Alive, and really ours: /proc/PID/comm reads "navette".
  if (kill(status.pid, 0) != 0) {
    return false;
  }
  auto comm = readFile(std::format("/proc/{}/comm", status.pid));
  return comm.starts_with("navette");
}

void appendLog(const LogEntry& entry) {
  JsonObject* object = json_object_new();
  json_object_set_int_member(object, "time", entry.time ? entry.time : now());
  json_object_set_string_member(object, "pair", entry.pair.c_str());
  json_object_set_string_member(object, "kind", entry.kind.c_str());
  json_object_set_string_member(object, "path", entry.path.c_str());
  json_object_set_string_member(object, "message", entry.message.c_str());
  JsonNode* root = json_node_new(JSON_NODE_OBJECT);
  json_node_take_object(root, object);
  const auto file = stateDir() / "log.jsonl";
  fs::create_directories(file.parent_path());
  // Keep the log from growing without end: start over past 5 MB, keeping the old one aside.
  std::error_code error;
  if (fs::exists(file, error) && fs::file_size(file, error) > 5U * 1024 * 1024) {
    fs::rename(file, stateDir() / "log.1.jsonl", error);
  }
  std::ofstream out(file, std::ios::app);
  out << toJson(root) << '\n';
  json_node_unref(root);
}

namespace {

std::optional<LogEntry> parseEntry(const std::string& line) {
  std::optional<LogEntry> out;
  JsonParser* parser = nullptr;
  JsonNode* root = parse(line, parser);
  if (root && JSON_NODE_HOLDS_OBJECT(root)) {
    JsonObject* object = json_node_get_object(root);
    out = LogEntry{json_object_get_int_member_with_default(object, "time", 0),
                   json_object_get_string_member_with_default(object, "pair", ""),
                   json_object_get_string_member_with_default(object, "kind", ""),
                   json_object_get_string_member_with_default(object, "path", ""),
                   json_object_get_string_member_with_default(object, "message", "")};
  }
  if (parser) {
    g_object_unref(parser);
  }
  return out;
}

} // namespace

std::vector<LogEntry> readLog(std::size_t limit, const std::optional<std::string>& pair) {
  std::deque<LogEntry> entries;
  std::ifstream in(stateDir() / "log.jsonl");
  std::string line;
  while (std::getline(in, line)) {
    if (auto entry = parseEntry(line); entry && (!pair || entry->pair == *pair)) {
      entries.push_back(std::move(*entry));
      if (entries.size() > limit) {
        entries.pop_front();
      }
    }
  }
  return {entries.begin(), entries.end()};
}

std::vector<LogEntry> readLogSince(std::uintmax_t& offset, const std::optional<std::string>& pair) {
  std::vector<LogEntry> out;
  const auto file = stateDir() / "log.jsonl";
  std::error_code error;
  const auto size = fs::exists(file, error) ? fs::file_size(file, error) : 0;
  if (size < offset) {
    offset = 0;
  }
  if (size == offset) {
    return out;
  }
  std::ifstream in(file);
  in.seekg(static_cast<std::streamoff>(offset));
  std::string line;
  while (std::getline(in, line)) {
    if (in.eof()) {
      break; // a line still being written
    }
    offset += line.size() + 1;
    if (auto entry = parseEntry(line); entry && (!pair || entry->pair == *pair)) {
      out.push_back(std::move(*entry));
    }
  }
  return out;
}

std::string formatEntry(const LogEntry& entry, bool withPair) {
  const auto time = static_cast<std::time_t>(entry.time);
  std::tm local{};
  localtime_r(&time, &local);
  auto out = std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                         local.tm_hour, local.tm_min, local.tm_sec);
  if (withPair) {
    out += std::format("  {:<12}", entry.pair);
  }
  out += std::format("  {:<13}", entry.kind);
  if (!entry.path.empty()) {
    out += "  " + entry.path;
  }
  if (!entry.message.empty()) {
    out += (entry.path.empty() ? "  " : "  — ") + entry.message;
  }
  return out;
}

std::set<std::string> readPaused() {
  std::set<std::string> out;
  JsonParser* parser = nullptr;
  if (JsonNode* root = parse(readFile(stateDir() / "paused.json"), parser); root && JSON_NODE_HOLDS_ARRAY(root)) {
    JsonArray* array = json_node_get_array(root);
    for (guint i = 0; i < json_array_get_length(array); ++i) {
      JsonNode* node = json_array_get_element(array, i);
      if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING) {
        out.insert(json_node_get_string(node));
      }
    }
  }
  if (parser) {
    g_object_unref(parser);
  }
  return out;
}

void writePaused(const std::set<std::string>& paused) {
  JsonArray* array = json_array_new();
  for (const auto& name : paused) {
    json_array_add_string_element(array, name.c_str());
  }
  JsonNode* root = json_node_new(JSON_NODE_ARRAY);
  json_node_take_array(root, array);
  writeAtomically(stateDir() / "paused.json", toJson(root));
  json_node_unref(root);
}

std::string requestsDir() {
  return (stateDir() / "requests").string();
}

void request(const std::string& pair, const std::string& action) {
  const fs::path dir = requestsDir();
  fs::create_directories(dir);
  static int counter = 0;
  const auto name = std::format("{}-{}-{}", now(), getpid(), ++counter);
  writeAtomically(dir / name, action + " " + pair + "\n");
}

} // namespace navette
