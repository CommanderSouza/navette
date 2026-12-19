#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The folder pairs, in ~/.config/navette/config.toml:
//
//   [[pair]]
//   name = "notes"
//   local = "~/Notes"
//   remote = "https://cloud.example/remote.php/dav/files/me/Notes"
//   user = "me"
//   interval = 120          # seconds between checks for changes on the server
//   hidden = false          # sync files and folders whose name starts with a dot
//   ignore = ["*.tmp", "node_modules"]
namespace navette {

struct Pair {
  std::string name;
  std::filesystem::path local;
  std::string remote;
  std::string user;
  int interval = 120;
  bool hidden = false;
  std::vector<std::string> ignore;
};

struct Config {
  std::vector<Pair> pairs;
  const Pair* find(std::string_view name) const;
};

std::filesystem::path configFile();
std::filesystem::path stateDir();                      // ~/.local/state/navette
std::filesystem::path pairState(std::string_view name); // per pair: hashes, ETags, base copies
std::filesystem::path expandHome(std::string_view path);

// Why a pair name cannot be used (it names a folder in the state), or nothing when it can.
std::optional<std::string> nameProblem(std::string_view name);

Config loadConfig(); // throws std::runtime_error with the file's error
Config parseConfig(std::string_view text);
void saveConfig(const Config& config);
std::string formatConfig(const Config& config);

// Whether a relative path ('/' separators, folders end with '/') takes part in a pair's sync.
// Always left out: the pair's own temporary files and Navette's conflict copies' partials.
bool included(const Pair& pair, std::string_view path);
// What a pair's sync state belongs to: its local folder and its server folder.
std::string pairIdentity(const Pair& pair);
// The rules `included` follows for a pair, as text: equal keys, equal choices.
std::string filterKey(const Pair& pair);

// Keyring: one password per pair (server and user), via the Secret Service.
std::optional<std::string> loadPassword(const Pair& pair);
void storePassword(const Pair& pair, const std::string& password); // throws on failure
void forgetPassword(const Pair& pair);

} // namespace navette
