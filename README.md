# Navette

Navette keeps folders in two-way sync with WebDAV servers (Nextcloud, ownCloud, Synology,
rclone serve and others) and reacts to every change, like the Nextcloud desktop client but for
any WebDAV, and without a bisync command to keep running. A *navette* is a shuttle: back and
forth on a fixed route.

![Navette](docs/screenshot.png)

It is a command and a systemd user service, with `navette tui` for a lazygit-style view of
what it is doing. The **Navette** desktop launcher opens that view in Kitty with its own dock
entry and icon. Part of the Noctalia family of apps.

## How it syncs

- Each pair links a local folder with a WebDAV folder. The daemon watches the folder with
  inotify (new subfolders included) and syncs a few seconds after changes settle; it also
  checks the server on the pair's interval (120 s by default) and on start.
- Every file is compared by its SHA-256 hash here and its ETag on the server against the last
  sync, so only what changed moves, in the right direction.
- A text file changed on both sides is merged line by line. If both changed the same lines,
  the server's version is kept beside yours as `name (conflict DATE).ext`. Nothing is lost.
  A file that differs on both sides before Navette has ever synced it (a new pair or device)
  keeps the server's version, with yours beside it, so a stale copy never replaces a newer one.
- A file deleted on one side is deleted on the other; locally it goes to the desktop Trash.
  If one run would delete more than a quarter of the files, it stops and waits for
  `navette sync --force NAME`.
- Files of any size: transfers stream to and from disk (downloads land in a `.navette.part`
  file and move into place when complete), and hashes are computed in pieces.
- Checks are cheap: an unchanged local file (same size and change time) is not read again,
  one connection serves a whole run, and on Nextcloud, whose folder ETags change whenever
  anything inside changes, only folders that changed are listed again; a quiet check is a
  single request.
- Hidden files and folders are left out unless the pair sets `hidden = true`; editor leftovers
  (`*~`, `*.swp`, `*.part`) always are, plus the pair's `ignore` patterns.
- Passwords stay in the keyring (Secret Service). Use an app password where the server has
  them.

## Commands

```
navette add NAME LOCAL URL --user USER   pair a folder (asks for the password)
navette login NAME                       store or replace the password
navette status                           pairs, states, last syncs, errors
navette sync [NAME] [--force]            sync now
navette sync NAME --dry-run              show what a sync would do, changing nothing
navette pause NAME / resume NAME
navette log [NAME] [-n N] [-f]           activity, optionally following it
navette tui                              the interactive view
navette remove NAME                      forget a pair; files stay on both sides
navette daemon                           what the service runs
```

Output is coloured with the terminal's own palette (so it follows a theme such as Noctalia's):
green for new files, yellow for edits, red for deletions, magenta for merges. `navette sync`
shows each file as it moves and a progress bar with the count and time; `navette status` shows
the bar for a pair the daemon is syncing. `NO_COLOR` turns colours off.

Start the service with `systemctl --user enable --now navette`. With it running, `navette sync
NAME` asks the daemon and follows its run live; without it, the sync runs in the terminal.

In `navette tui`: ↑↓ or j/k (or a click) select a pair, Tab (or a click) moves to the activity, the mouse wheel scrolls the panel under the pointer, `s` syncs the pair, `S`
all of them, `p` pauses or resumes, `f` forces a sync past the mass-delete guard, `a` shows
every pair's activity, `r` reloads the config, `q` quits.

## Files

- `~/.config/navette/config.toml`: the pairs (written by `navette add`, editable by hand; the
  daemon reloads it on save).
- `~/.local/state/navette/`: `status.json`, `log.jsonl` and each pair's sync state.

```toml
[[pair]]
name = "notes"
local = "~/Notes"
remote = "https://cloud.example/remote.php/dav/files/me/Notes"
user = "me"
interval = 120
hidden = false
ignore = ["*.tmp", "node_modules"]
```

## Testing by hand

`tests/webdav_server.py ROOT [PORT] [PREFIX]` serves a folder over WebDAV (standard library
Python, no login), with Nextcloud-like folder ETags, to try Navette without a real server.

## Build

```sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
```

## License

Navette is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License, version 3 or (at your option) any later version. See [LICENSE](LICENSE). Code from other projects keeps its original license; see Credits.

## Credits

Thanks to these open source projects:

- [Nextcloud desktop client](https://github.com/nextcloud/desktop) (GPL-2.0-or-later): the model for Navette's always-on two-way sync.
- [lazygit](https://github.com/jesseduffield/lazygit) (MIT): the inspiration for the layout of `navette tui`.
- [Noctalia](https://github.com/noctalia-dev/noctalia) (MIT): the desktop shell whose palette and look Navette follows.
