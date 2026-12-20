#!/usr/bin/env python3
"""Navette against the test WebDAV server, through the command line, in a throwaway home.

    python3 tests/end_to_end.py NAVETTE

Nothing outside a temporary folder is touched: config, state and Trash live there too.
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

NAVETTE = os.path.abspath(sys.argv[1])
SERVER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "webdav_server.py")
failures = 0


def check(condition, what):
    global failures
    if not condition:
        print("FAIL:", what, file=sys.stderr)
        failures += 1


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def files(root):
    out = set()
    for base, _, names in os.walk(root):
        out.update(os.path.relpath(os.path.join(base, name), root) for name in names)
    return out


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as out:
        out.write(text)


with tempfile.TemporaryDirectory(prefix="navette-e2e-") as root:
    served, local = os.path.join(root, "server"), os.path.join(root, "local")
    os.makedirs(served)
    env = dict(os.environ, XDG_CONFIG_HOME=os.path.join(root, "config"), XDG_STATE_HOME=os.path.join(root, "state"),
               XDG_DATA_HOME=os.path.join(root, "data"), NO_COLOR="1", DBUS_SESSION_BUS_ADDRESS="disabled:")
    port = free_port()
    server = subprocess.Popen([sys.executable, SERVER, served, str(port), "remote.php/dav/files/me/Notes"])
    try:
        for _ in range(50):
            try:
                socket.create_connection(("127.0.0.1", port), 0.1).close()
                break
            except OSError:
                time.sleep(0.1)

        def navette(*args):
            return subprocess.run([NAVETTE, *args], env=env, capture_output=True, text=True, timeout=60)

        url = f"http://127.0.0.1:{port}/remote.php/dav/files/me/Notes"
        check(navette("add", "notes", local, url, "--no-login").returncode == 0, "add a pair")
        write(os.path.join(local, "Sub/keep.md"), "keep\n")
        write(os.path.join(local, "Sub/scratch.tmp"), "scratch\n")
        write(os.path.join(local, "top.md"), "top\n")
        check(navette("sync", "notes").returncode == 0, "first sync")
        check(navette("sync", "notes").returncode == 0, "quiet sync")
        check(files(served) == {"Sub/keep.md", "Sub/scratch.tmp", "top.md"}, "files went up")

        # A new ignore pattern leaves files out; it never deletes them on the server.
        config = os.path.join(root, "config/navette/config.toml")
        with open(config) as source:
            text = source.read()
        with open(config, "w") as out:
            out.write(text.replace("ignore = []", 'ignore = ["*.tmp"]'))
        check(navette("sync", "notes").returncode == 0, "sync after a new ignore pattern")
        check("Sub/scratch.tmp" in files(served), "an ignored file stays on the server")

        # The server's changes come down; options go before or after the name.
        write(os.path.join(served, "Sub/new.md"), "from the server\n")
        check(navette("sync", "--dry-run", "notes").returncode == 0, "dry run with the option first")
        check(not os.path.exists(os.path.join(local, "Sub/new.md")), "a dry run changes nothing")
        check(navette("sync", "notes").returncode == 0 and os.path.exists(os.path.join(local, "Sub/new.md")),
              "a new server file comes down")

        # A folder deleted here goes on the server too; one still holding a file left out here stays.
        write(os.path.join(local, "Gone/Deep/a.md"), "a\n")
        write(os.path.join(local, "Held/b.md"), "b\n")
        check(navette("sync", "notes").returncode == 0, "sync two new folders")
        write(os.path.join(served, "Held/c.tmp"), "left out here\n")
        shutil.rmtree(os.path.join(local, "Gone"))
        shutil.rmtree(os.path.join(local, "Held"))
        check(navette("sync", "notes").returncode == 0, "sync the deleted folders")
        check(not os.path.exists(os.path.join(served, "Gone")), "a folder deleted here is deleted on the server")
        check(files(served) >= {"Held/c.tmp"} and "Held/b.md" not in files(served),
              "a folder with a file left out here stays on the server")

        # Conflict copies are listed and settled from the command line.
        copy = "Sub/keep (conflict 2026-12-19 1530).md"
        write(os.path.join(local, copy), "the other version\n")
        check(navette("sync", "notes").returncode == 0 and copy in files(served),
              "a conflict copy goes up, to be settled on any device")
        listed = navette("conflicts")
        check(listed.returncode == 0 and copy in listed.stdout, "conflict copies are listed")
        check(navette("resolve", "notes", copy).returncode != 0, "resolve needs --keep or --use-copy")
        check(navette("resolve", "notes", "Sub/keep.md", "--keep").returncode != 0, "only a conflict copy is settled")
        check(navette("resolve", "notes", "--use-copy", copy).returncode == 0, "the copy takes the file's place")
        check(navette("sync", "notes").returncode == 0, "sync the settled conflict")
        with open(os.path.join(served, "Sub/keep.md")) as source:
            check(source.read() == "the other version\n" and copy not in files(served), "the server follows")
        check("No conflict copies" in navette("conflicts", "notes").stdout, "nothing left to settle")

        # Deleting most files stops until forced, for that pair only.
        for name in ("Sub/keep.md", "Sub/new.md", "top.md"):
            os.remove(os.path.join(local, name))
        stopped = navette("sync", "notes")
        check(stopped.returncode != 0 and "top.md" in files(served), "mass deletion stops")
        check(navette("sync", "--force", "notes").returncode == 0 and "top.md" not in files(served),
              "--force before the name forces that pair")
    finally:
        server.terminate()
        server.wait()

sys.exit(1 if failures else 0)
