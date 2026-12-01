#pragma once

// The interactive view (navette tui): pairs, the selected pair's details and its activity,
// refreshed every second from the daemon's status and log.
namespace navette {

int runTui();

} // namespace navette
