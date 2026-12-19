#include "config.h"

#include <glib.h>
#include <libsecret/secret.h>
#include <toml++/toml.hpp>

#include <algorithm>
#include <format>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace navette {
namespace {

const SecretSchema* schema() {
  static const SecretSchema value = {
      "local.navette.Pair", SECRET_SCHEMA_NONE,
      {{"url", SECRET_SCHEMA_ATTRIBUTE_STRING}, {"user", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
      0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
  return &value;
}

bool matches(const std::string& pattern, std::string_view text) {
  const std::string value(text);
  return g_pattern_match_simple(pattern.c_str(), value.c_str());
}

std::string tildeHome(const fs::path& path) {
  const std::string home = g_get_home_dir();
  auto text = path.string();
  if (text == home || text.starts_with(home + "/")) {
    text = "~" + text.substr(home.size());
  }
  return text;
}

} // namespace

const Pair* Config::find(std::string_view name) const {
  const auto it = std::ranges::find(pairs, name, &Pair::name);
  return it == pairs.end() ? nullptr : &*it;
}

fs::path configFile() {
  return fs::path(g_get_user_config_dir()) / "navette/config.toml";
}

fs::path stateDir() {
  return fs::path(g_get_user_state_dir()) / "navette";
}

fs::path pairState(std::string_view name) {
  return stateDir() / "pairs" / std::string(name);
}

fs::path expandHome(std::string_view path) {
  if (path == "~" || path.starts_with("~/")) {
    return fs::path(g_get_home_dir()) / std::string(path.substr(std::min<std::size_t>(path.size(), 2)));
  }
  return fs::path(std::string(path));
}

std::optional<std::string> nameProblem(std::string_view name) {
  if (name.empty() || name == "." || name == ".." || name.starts_with('-')) {
    return std::format("“{}” cannot be a pair name", name);
  }
  for (const unsigned char c : name) {
    if (c == '/' || c < 0x20 || c == 0x7f) {
      return std::format("a pair name cannot contain “/” or control characters (“{}”)", name);
    }
  }
  return std::nullopt;
}

Config parseConfig(std::string_view text) {
  Config config;
  toml::table table;
  try {
    table = toml::parse(text);
  } catch (const toml::parse_error& error) {
    throw std::runtime_error(std::format("{} (line {})", error.description(), error.source().begin.line));
  }
  if (const auto* pairs = table["pair"].as_array()) {
    for (const auto& node : *pairs) {
      const auto* entry = node.as_table();
      if (!entry) {
        continue;
      }
      Pair pair;
      pair.name = (*entry)["name"].value_or(std::string{});
      pair.local = expandHome((*entry)["local"].value_or(std::string{}));
      pair.remote = (*entry)["remote"].value_or(std::string{});
      pair.user = (*entry)["user"].value_or(std::string{});
      pair.interval = std::max(15, static_cast<int>((*entry)["interval"].value_or(int64_t{120})));
      pair.hidden = (*entry)["hidden"].value_or(false);
      if (const auto* ignore = (*entry)["ignore"].as_array()) {
        for (const auto& pattern : *ignore) {
          if (auto value = pattern.value<std::string>()) {
            pair.ignore.push_back(*value);
          }
        }
      }
      if (pair.name.empty() || pair.local.empty() || pair.remote.empty()) {
        throw std::runtime_error("every [[pair]] needs name, local and remote");
      }
      if (const auto problem = nameProblem(pair.name)) {
        throw std::runtime_error(*problem);
      }
      if (config.find(pair.name)) {
        throw std::runtime_error(std::format("two pairs are called “{}”", pair.name));
      }
      config.pairs.push_back(std::move(pair));
    }
  }
  return config;
}

Config loadConfig() {
  const auto file = configFile();
  std::error_code error;
  if (!fs::exists(file, error)) {
    return {};
  }
  gchar* data = nullptr;
  gsize length = 0;
  if (!g_file_get_contents(file.c_str(), &data, &length, nullptr)) {
    throw std::runtime_error("could not read " + file.string());
  }
  const std::string text(data, length);
  g_free(data);
  try {
    return parseConfig(text);
  } catch (const std::exception& failure) {
    throw std::runtime_error(std::format("{}: {}", file.string(), failure.what()));
  }
}

std::string formatConfig(const Config& config) {
  std::ostringstream out;
  out << "# Navette folder pairs. Passwords live in the keyring (navette login NAME).\n";
  for (const auto& pair : config.pairs) {
    toml::table entry{{"name", pair.name},
                      {"local", tildeHome(pair.local)},
                      {"remote", pair.remote},
                      {"user", pair.user},
                      {"interval", pair.interval},
                      {"hidden", pair.hidden}};
    toml::array ignore;
    for (const auto& pattern : pair.ignore) {
      ignore.push_back(pattern);
    }
    entry.insert("ignore", ignore);
    out << "\n[[pair]]\n" << entry << "\n";
  }
  return out.str();
}

void saveConfig(const Config& config) {
  const auto file = configFile();
  fs::create_directories(file.parent_path());
  const auto text = formatConfig(config);
  GError* error = nullptr;
  if (!g_file_set_contents_full(file.c_str(), text.data(), static_cast<gssize>(text.size()),
                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error)) {
    std::string message = error ? error->message : "write failed";
    g_clear_error(&error);
    throw std::runtime_error(message);
  }
}

bool included(const Pair& pair, std::string_view path) {
  if (path.empty()) {
    return false;
  }
  const bool folder = path.ends_with('/');
  const auto trimmed = folder ? path.substr(0, path.size() - 1) : path;
  // Each part of the path: hidden ones, editor leftovers and the pair's patterns.
  std::size_t start = 0;
  while (start <= trimmed.size()) {
    const auto slash = trimmed.find('/', start);
    const auto part = trimmed.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
    if (!pair.hidden && part.starts_with('.')) {
      return false;
    }
    if (part.ends_with('~') || part.ends_with(".swp") || part.ends_with(".part") || part == ".goutputstream") {
      return false;
    }
    for (const auto& pattern : pair.ignore) {
      if (matches(pattern, part)) {
        return false;
      }
    }
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1;
  }
  for (const auto& pattern : pair.ignore) {
    if (pattern.find('/') != std::string::npos && matches(pattern, trimmed)) {
      return false;
    }
  }
  return true;
}

std::string pairIdentity(const Pair& pair) {
  auto remote = pair.remote;
  while (remote.ends_with('/')) {
    remote.pop_back();
  }
  return pair.local.lexically_normal().string() + "\n" + remote;
}

std::string filterKey(const Pair& pair) {
  std::string key = pair.hidden ? "hidden" : "visible";
  for (const auto& pattern : pair.ignore) {
    key += '\n' + pattern;
  }
  return key;
}

std::optional<std::string> loadPassword(const Pair& pair) {
  gchar* password = secret_password_lookup_sync(schema(), nullptr, nullptr, "url", pair.remote.c_str(), "user",
                                                pair.user.c_str(), nullptr);
  if (!password) {
    return std::nullopt;
  }
  std::string out = password;
  secret_password_free(password);
  return out;
}

void storePassword(const Pair& pair, const std::string& password) {
  GError* error = nullptr;
  secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT, std::format("Navette: {}", pair.name).c_str(),
                             password.c_str(), nullptr, &error, "url", pair.remote.c_str(), "user", pair.user.c_str(),
                             nullptr);
  if (error) {
    std::string message = error->message;
    g_clear_error(&error);
    throw std::runtime_error("the keyring refused the password: " + message);
  }
}

void forgetPassword(const Pair& pair) {
  secret_password_clear_sync(schema(), nullptr, nullptr, "url", pair.remote.c_str(), "user", pair.user.c_str(),
                             nullptr);
}

} // namespace navette
