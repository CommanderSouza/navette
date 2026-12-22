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
- A file deleted on one side is deleted on the other; locally it goes to the desktop Trash
  (deleted for good only on a file system without one), and a folder the server emptied goes
  too. A folder deleted here is deleted on the server after its files, unless it still holds
  something there (such as a file this pair leaves out).
- If one run would delete more than a quarter of the files, those deletions wait for `navette
  sync NAME --force`, and everything else keeps syncing. If one side is empty (an unplugged
  drive, an emptied folder), nothing syncs until then. A desktop notification tells you, as it
  does when a pair has failed to sync for half an hour.
- A file edited while a sync runs keeps the edit: it is never replaced or trashed under you,
  and syncs on the next run. A folder or file that cannot be read is left alone on both sides
  and reported, never taken for deleted. A replaced file keeps its permissions.
- Each conflict copy gets its own name, so a second conflict never overwrites the first.
  Conflict copies sync like any file, so they can be settled on any device: `navette
  conflicts` lists them, and `navette resolve` (or `c` in `navette tui`) keeps the file or puts
  the copy in its place, moving what goes to the Trash.
- Symbolic links are never followed or synced, like in the Nextcloud client: each one is named
  in the log once, nothing is written through it, and what it points to is never deleted.
- Changing a pair's `local` or `remote` makes its next sync start over: both sides are
  compared and nothing is deleted. Changing `ignore` or `hidden` never deletes the files it
  now leaves out.
- Files of any size: transfers stream to and from disk (downloads land in a `.navette.part`
  file and move into place when complete), and hashes are computed in pieces.
- Checks are cheap: an unchanged local file (same size and modification time) is not read again,
  one connection serves a whole run, and on Nextcloud, whose folder ETags change whenever
  anything inside changes, only folders that changed are listed again; a quiet check is a
  single request.
- Hidden files and folders are left out unless the pair sets `hidden = true`; editor leftovers
  (`*~`, `*.swp`, `*.part`) always are, plus the pair's `ignore` patterns.
- Names from the server that would lead outside the folder (`..`) are refused.
- Passwords stay in the keyring (Secret Service). Use an app password where the server has
  them; an `https://` pair is never redirected to plain `http://`.

## Commands

```
navette add NAME LOCAL URL --user USER   pair a folder (asks for the password)
navette login NAME                       store or replace the password
navette status                           pairs, states, last syncs, errors
navette sync [NAME] [--force]            sync now (--force: with deletions that wait)
navette sync NAME --dry-run              show what a sync would do, changing nothing
navette pause NAME / resume NAME
navette log [NAME] [-n N] [-f]           activity, optionally following it
navette conflicts [NAME]                 conflict copies waiting to be settled
navette resolve NAME COPY --keep         keep the file; the copy goes to the Trash
navette resolve NAME COPY --use-copy     the copy takes the file's place (which goes to the Trash)
navette tui                              the interactive view
navette remove NAME                      forget a pair; files stay on both sides
navette daemon                           what the service runs
```

Output is coloured with the terminal's own palette (so it follows a theme such as Noctalia's):
green for new files, yellow for edits, red for deletions, magenta for merges. `navette sync`
shows each file as it moves and a progress bar with the count and time; `navette status` shows
the bar for a pair the daemon is syncing. `NO_COLOR` turns colours off.

Options can go before or after the pair's name. Start the service with
`systemctl --user enable --now navette`. With it running, `navette sync NAME` asks the daemon
and follows its run live; without it, the sync runs in the terminal, where Ctrl+C stops it
between files (what is left syncs next time). Only one sync of a pair runs at a time. A
mistake in `config.toml` keeps the daemon's pairs as they were until the file reads again.

In `navette tui`:

| Key | Action |
| --- | --- |
| ↑ ↓, `j` `k`, click | select a pair (or scroll the activity when it has focus) |
| Tab, Shift+Tab, click | move between the pairs and the activity |
| Page Up, Page Down, mouse wheel | scroll the activity (the wheel scrolls the panel under the pointer) |
| `s` / `S` | sync the selected pair / every pair |
| `p` | pause or resume the selected pair |
| `f` | force a sync, with the deletions that wait (asks first: `y` goes ahead) |
| `a` | show every pair's activity, or only the selected pair's |
| `c` | show the selected pair's conflict copies, or go back to the activity |
| `x` / `u` | in the conflicts: keep the file (the copy goes) / use the copy (asks first: `y` goes ahead) |
| `r` | reload the config |
| `q`, Esc | quit |

## Files

- `~/.config/navette/config.toml`: the pairs (written by `navette add`, editable by hand; the
  daemon reloads it on save).
- `~/.local/state/navette/`: `status.json`, `log.jsonl` and each pair's sync state (kept
  private, as it holds copies of synced text files for merging).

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
`meson test` uses it too (when `python3` is there) for an end-to-end test in a throwaway home.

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
