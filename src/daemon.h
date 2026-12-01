#pragma once

// The background service: watches every pair's folder, syncs a moment after changes and checks
// the server on each pair's interval. Runs until SIGTERM or SIGINT; SIGHUP reloads the config.
namespace navette {

int runDaemon();

} // namespace navette
