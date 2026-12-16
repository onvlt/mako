#!/usr/bin/env python3
# mako-gdrive: keeps a Google Drive in a local folder, synced both ways.
#
# Mako's Google Drive place runs on this helper. It drives rclone
# (rclone bisync) and keeps everything it knows in a few files:
#
#   ~/.config/mako/gdrive/settings.json  remote, local folder, kept folders
#   ~/.config/mako/gdrive/filters.txt    rclone filters made from the above
#   ~/.cache/mako/gdrive/status.json     what Mako shows (state, last sync,
#                                        online-only folders, error)
#
# Folders are either kept on this computer or online only. An online-only
# folder is an empty local placeholder that the filters leave out, so
# bisync never sees it; Mako marks it with a cloud. Google Docs, Sheets
# and Slides come down as small .link.html files that open them in the
# browser.
#
# usage: mako-gdrive COMMAND [ARGS]
#   setup                connect (browser sign-in if needed), first sync,
#                        install and start the background service
#   daemon               the background service: sync, then wait for a
#                        local change, the poll interval or "sync"
#   sync                 sync now (asks the service, else syncs here)
#   status               print status.json
#   keep PATH...         keep these folders on this computer
#   online-only PATH...  free their space; they stay on Drive
#   url PATH             print the Drive web address of PATH
#   open PATH            open PATH on drive.google.com
#   share PATH           make PATH viewable by anyone with the link, print it
#   disconnect           stop the service (files stay where they are)
#
# SPDX-License-Identifier: GPL-3.0-or-later

import fcntl
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

CONFIG_DIR = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"), "mako", "gdrive")
CACHE_DIR = os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "mako", "gdrive")
SETTINGS = os.path.join(CONFIG_DIR, "settings.json")
FILTERS = os.path.join(CONFIG_DIR, "filters.txt")
STATUS = os.path.join(CACHE_DIR, "status.json")
PIDFILE = os.path.join(CACHE_DIR, "daemon.pid")
LOCKFILE = os.path.join(CACHE_DIR, "sync.lock")
LOG = os.path.join(CACHE_DIR, "sync.log")
WORKDIR = os.path.join(CACHE_DIR, "bisync")
UNIT = "mako-gdrive.service"

POLL_SECONDS = 120          # how often Drive is checked for changes
SETTLE_SECONDS = 8          # quiet time after a local change before syncing
RETRY_SECONDS = 60          # after an error or while offline

DEFAULTS = {
    "remote": "gdrive",
    "folder": os.path.expanduser("~/Google Drive"),
    "kept": [],
}

# --------------------------------------------------------------- basics


def die(message, code=1):
    print("mako-gdrive: " + message, file=sys.stderr)
    sys.exit(code)


def rclone_path():
    found = shutil.which("rclone")
    if found:
        return found
    for candidate in (os.path.expanduser("~/.local/bin/rclone"), "/usr/local/bin/rclone", "/usr/bin/rclone"):
        if os.access(candidate, os.X_OK):
            return candidate
    die("rclone is not installed (https://rclone.org/install/)", 3)


def load_settings():
    settings = dict(DEFAULTS)
    try:
        with open(SETTINGS) as f:
            settings.update(json.load(f))
    except FileNotFoundError:
        pass
    settings["kept"] = sorted(set(clean_rel(p) for p in settings.get("kept", []) if clean_rel(p)))
    return settings


def write_atomic(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=os.path.dirname(path), prefix=".tmp-")
    with os.fdopen(fd, "w") as f:
        f.write(text)
    os.replace(tmp, path)


def save_settings(settings):
    write_atomic(SETTINGS, json.dumps(settings, indent=2) + "\n")


def clean_rel(path):
    return "/".join(part for part in path.split("/") if part not in ("", "."))


def remote_path(settings, rel=""):
    rel = clean_rel(rel)
    return settings["remote"] + ":" + rel


def rel_of(settings, path):
    """The Drive-relative path of a local PATH (or of a Drive-relative one)."""
    folder = os.path.realpath(settings["folder"])
    full = os.path.realpath(os.path.expanduser(path))
    if full == folder:
        return ""
    if full.startswith(folder + os.sep):
        return clean_rel(full[len(folder) + 1:])
    if not os.path.isabs(path):
        return clean_rel(path)
    die("%s is not in %s" % (path, settings["folder"]), 2)


def rclone(settings, *args, check=True, capture=True):
    cmd = [rclone_path(), *args]
    result = subprocess.run(cmd, capture_output=capture, text=True)
    if check and result.returncode != 0:
        message = (result.stderr or "").strip().splitlines()
        die(message[-1] if message else "rclone failed", 4)
    return result


def remote_configured(settings):
    result = subprocess.run([rclone_path(), "listremotes"], capture_output=True, text=True)
    return (settings["remote"] + ":") in result.stdout.split()


# --------------------------------------------------------------- status


def read_status():
    try:
        with open(STATUS) as f:
            return json.load(f)
    except (FileNotFoundError, ValueError):
        return {}


def write_status(settings, state, message="", **extra):
    status = read_status()
    status.update({
        "state": state,          # setup, idle, syncing, offline, error, stopped
        "message": message,
        "folder": settings["folder"],
        "remote": settings["remote"],
        "kept": settings["kept"],
        "online_only": status.get("online_only", []),
        "updated": int(time.time()),
    })
    status.update(extra)
    write_atomic(STATUS, json.dumps(status, indent=2) + "\n")


# ------------------------------------------------------ kept and filters


def ancestors(rel):
    parts = rel.split("/")
    return ["/".join(parts[:i]) for i in range(len(parts))]  # "" first


def make_filters(settings):
    """Root files are always kept; each kept folder with everything in it,
    and the loose files of the folders on the way to it."""
    lines = [
        "# Made by mako-gdrive from settings.json; edits are overwritten.",
        "- .Trash-*/**",
        "- .~lock.*#",
        "- *.part",
        "- .goutputstream-*",
    ]
    containers = set()
    for kept in settings["kept"]:
        containers.update(ancestors(kept))
    for container in sorted(containers):
        lines.append("+ /%s*" % (escape_glob(container) + "/" if container else ""))
    for kept in settings["kept"]:
        lines.append("+ /%s/**" % escape_glob(kept))
    if not settings["kept"]:
        lines.append("+ /*")
    lines.append("- **")
    text = "\n".join(lines) + "\n"
    try:
        with open(FILTERS) as f:
            if f.read() == text:
                return False
    except FileNotFoundError:
        pass
    write_atomic(FILTERS, text)
    return True


def escape_glob(path):
    out = []
    for ch in path:
        if ch in "*?[]{}\\":
            out.append("\\" + ch)
        else:
            out.append(ch)
    return "".join(out)


def is_kept(settings, rel):
    for kept in settings["kept"]:
        if rel == kept or rel.startswith(kept + "/"):
            return True
    return False


def refresh_placeholders(settings):
    """Empty local folders for the Drive folders that aren't kept."""
    folder = settings["folder"]
    containers = {""}
    for kept in settings["kept"]:
        containers.update(ancestors(kept))
    online = []
    for container in sorted(containers):
        result = rclone(settings, "lsf", "--dirs-only", remote_path(settings, container), check=False)
        if result.returncode != 0:
            continue
        for line in result.stdout.splitlines():
            name = line.rstrip("/")
            if not name:
                continue
            rel = clean_rel(container + "/" + name)
            if is_kept(settings, rel) or rel in containers:
                continue
            online.append(rel)
            os.makedirs(os.path.join(folder, rel), exist_ok=True)
    status = read_status()
    status["online_only"] = sorted(online)
    write_atomic(STATUS, json.dumps(status, indent=2) + "\n")
    return online


# --------------------------------------------------------------- syncing


def bisync_args(settings, resync=False):
    args = [
        "bisync", remote_path(settings), settings["folder"],
        "--workdir", WORKDIR,
        "--filters-file", FILTERS,
        "--create-empty-src-dirs",
        "--compare", "size,modtime",
        "--conflict-resolve", "newer",
        "--conflict-loser", "num",
        "--resilient", "--recover",
        "--max-lock", "2m",
        "--drive-export-formats", "link.html",
        "--drive-skip-shortcuts",
        "--log-file", LOG, "--log-level", "INFO",
        "--stats", "0",
    ]
    if resync:
        args += ["--resync", "--resync-mode", "newer"]
    return args


OFFLINE_HINTS = ("no such host", "dial tcp", "network is unreachable", "connection refused",
                 "i/o timeout", "TLS handshake timeout", "temporary failure in name resolution")


def sync_once(settings, resync=False):
    """One bisync run under the lock. Returns the state it ends in."""
    os.makedirs(CACHE_DIR, exist_ok=True)
    os.makedirs(settings["folder"], exist_ok=True)
    with open(LOCKFILE, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        # keep / online-only may have changed them while we waited.
        settings = load_settings()
        if make_filters(settings):
            resync = True     # bisync refuses changed filters without one
        if not os.path.isdir(WORKDIR) or not any(n.endswith(".lst") for n in os.listdir(WORKDIR)):
            resync = True
        write_status(settings, "syncing", "Syncing…")
        result = rclone(settings, *bisync_args(settings, resync), check=False)
        if result.returncode != 0 and not resync and needs_resync(result.stderr):
            result = rclone(settings, *bisync_args(settings, True), check=False)
        try:
            refresh_placeholders(settings)
        except SystemExit:
            pass
        if result.returncode == 0:
            write_status(settings, "idle", "", last_sync=int(time.time()), downloading=[])
            return "idle"
        error = last_error(result.stderr)
        state = "offline" if any(h in error.lower() for h in OFFLINE_HINTS) else "error"
        write_status(settings, state, error)
        return state


def needs_resync(stderr):
    text = (stderr or "").lower()
    return "--resync" in text or "must run --resync" in text or "cannot find prior" in text


def last_error(stderr):
    lines = [l for l in (stderr or "").splitlines() if "ERROR" in l or "NOTICE" in l or "Failed" in l]
    if not lines:
        lines = (stderr or "").strip().splitlines()
    line = lines[-1] if lines else "Sync failed"
    return line.split(": ", 1)[-1][:300] if "ERROR" in line else line[:300]


# ---------------------------------------------------------------- daemon


class Watcher:
    """Inotify-free change detection: Gio file monitors on the kept tree."""

    def __init__(self, settings, on_change):
        from gi.repository import Gio
        self.Gio = Gio
        self.settings = settings
        self.on_change = on_change
        self.monitors = {}

    def rescan(self):
        folder = self.settings["folder"]
        status = read_status()
        skip = set(status.get("online_only", []))
        wanted = set()
        for root, dirs, _files in os.walk(folder):
            rel = clean_rel(os.path.relpath(root, folder)) if root != folder else ""
            dirs[:] = [d for d in dirs if clean_rel(rel + "/" + d) not in skip and not d.startswith(".Trash-")]
            wanted.add(root)
        for path in list(self.monitors):
            if path not in wanted:
                self.monitors.pop(path).cancel()
        for path in wanted:
            if path in self.monitors:
                continue
            try:
                monitor = self.Gio.File.new_for_path(path).monitor_directory(
                    self.Gio.FileMonitorFlags.WATCH_MOVES, None)
            except Exception:
                continue
            monitor.connect("changed", self.changed)
            self.monitors[path] = monitor

    def changed(self, _monitor, file, _other, event):
        E = self.Gio.FileMonitorEvent
        if event in (E.ATTRIBUTE_CHANGED, E.PRE_UNMOUNT, E.UNMOUNTED):
            return
        name = file.get_basename() or ""
        if name.startswith(".goutputstream-") or name.endswith(".part") or name.startswith(".~lock."):
            return
        self.on_change()


def daemon():
    import warnings
    warnings.filterwarnings("ignore", category=DeprecationWarning)
    from gi.repository import GLib

    settings = load_settings()
    if not remote_configured(settings):
        write_status(settings, "setup", "Not connected")
        die("remote %s: is not set up; run mako-gdrive setup" % settings["remote"], 5)
    os.makedirs(CACHE_DIR, exist_ok=True)
    write_atomic(PIDFILE, str(os.getpid()))

    loop = GLib.MainLoop()
    state = {"timer": 0, "syncing": False, "again": False}

    def schedule(seconds):
        if state["timer"]:
            GLib.source_remove(state["timer"])
        state["timer"] = GLib.timeout_add_seconds(seconds, run)

    def run():
        state["timer"] = 0
        state["syncing"] = True
        state["again"] = False
        current = load_settings()
        watcher.settings = current
        ended = sync_once(current)
        watcher.rescan()
        state["syncing"] = False
        # Our own downloads trigger the monitors: don't loop on them.
        while GLib.MainContext.default().iteration(False):
            pass
        state["again"] = False
        schedule(RETRY_SECONDS if ended in ("offline", "error") else POLL_SECONDS)
        return False

    def local_change():
        if state["syncing"]:
            state["again"] = True
            return
        schedule(SETTLE_SECONDS)

    def sync_now():
        schedule(1)
        return True

    watcher = Watcher(settings, local_change)
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGUSR1, sync_now)
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, lambda: (loop.quit(), False)[1])
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, lambda: (loop.quit(), False)[1])
    schedule(1)
    try:
        loop.run()
    finally:
        write_status(load_settings(), "stopped", "")
        try:
            os.unlink(PIDFILE)
        except FileNotFoundError:
            pass


def daemon_pid():
    try:
        with open(PIDFILE) as f:
            pid = int(f.read().strip())
        os.kill(pid, 0)
        return pid
    except (FileNotFoundError, ValueError, ProcessLookupError, PermissionError):
        return None


def poke():
    """Ask the service to sync now; False if it isn't running."""
    pid = daemon_pid()
    if pid is None:
        return False
    os.kill(pid, signal.SIGUSR1)
    return True


# ---------------------------------------------------------------- setup


UNIT_TEXT = """[Unit]
Description=Mako Google Drive sync
After=network-online.target

[Service]
ExecStart=%s daemon
Restart=on-failure
RestartSec=30

[Install]
WantedBy=default.target
"""


def install_service():
    unit_dir = os.path.expanduser("~/.config/systemd/user")
    os.makedirs(unit_dir, exist_ok=True)
    me = os.path.realpath(sys.argv[0])
    write_atomic(os.path.join(unit_dir, UNIT), UNIT_TEXT % me)
    subprocess.run(["systemctl", "--user", "daemon-reload"], check=False)
    subprocess.run(["systemctl", "--user", "enable", "--now", UNIT], check=False)
    subprocess.run(["systemctl", "--user", "restart", UNIT], check=False)


def setup():
    settings = load_settings()
    save_settings(settings)
    if not remote_configured(settings):
        write_status(settings, "setup", "Waiting for Google sign-in in the browser…")
        result = subprocess.run([rclone_path(), "config", "create", settings["remote"], "drive",
                                 "scope=drive"], capture_output=True, text=True)
        if result.returncode != 0 or not remote_configured(settings):
            write_status(settings, "setup", "Sign-in did not finish")
            die("sign-in did not finish", 6)
    write_status(settings, "syncing", "Looking at your Drive…")
    os.makedirs(settings["folder"], exist_ok=True)
    make_filters(settings)
    refresh_placeholders(settings)
    install_service()
    print(settings["folder"])


def disconnect():
    subprocess.run(["systemctl", "--user", "disable", "--now", UNIT], check=False)
    write_status(load_settings(), "stopped", "")


# ------------------------------------------------- keep and online only


def keep(paths):
    settings = load_settings()
    rels = [rel_of(settings, p) for p in paths]
    for rel in rels:
        if rel == "":
            die("the Drive folder itself is always kept", 2)
        # A kept folder covers what is inside it.
        settings["kept"] = [k for k in settings["kept"] if not k.startswith(rel + "/")]
        if not is_kept(settings, rel):
            settings["kept"].append(rel)
    settings["kept"] = sorted(set(settings["kept"]))
    save_settings(settings)
    status = read_status()
    status["online_only"] = [o for o in status.get("online_only", [])
                             if not any(o == r or o.startswith(r + "/") for r in rels)]
    status["downloading"] = rels
    write_atomic(STATUS, json.dumps(status, indent=2) + "\n")
    if not poke():
        sync_once(settings)


def online_only(paths):
    settings = load_settings()
    rels = [rel_of(settings, p) for p in paths]
    with open(LOCKFILE, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        for rel in rels:
            if rel == "":
                die("the Drive folder itself is always kept", 2)
            if not is_kept(settings, rel) and not any(k.startswith(rel + "/") for k in settings["kept"]):
                continue
            local = os.path.join(settings["folder"], rel)
            # Nothing is lost: what is only here goes up first.
            if os.path.isdir(local):
                write_status(settings, "syncing", "Uploading “%s” before freeing its space…" % rel)
                result = rclone(settings, "copy", local, remote_path(settings, rel), "--update",
                                "--filter-from", FILTERS_LOCAL_ONLY(), "--drive-skip-gdocs", check=False)
                if result.returncode != 0:
                    write_status(settings, "error", last_error(result.stderr))
                    die("could not upload %s first: %s" % (rel, last_error(result.stderr)), 4)
                # Only delete when every local file is really there: --update
                # skips files that are newer on Drive, so a local edit of
                # one would otherwise be lost.
                check = rclone(settings, "check", local, remote_path(settings, rel), "--one-way",
                               "--size-only", "--filter-from", FILTERS_LOCAL_ONLY(),
                               "--drive-skip-gdocs", check=False)
                if check.returncode != 0:
                    write_status(settings, "error", "Some files differ from Drive; kept them here")
                    die("%s has files that differ from Drive; nothing was removed. "
                        "Sync first, then try again." % rel, 4)
            # Taking out a folder inside a kept one keeps its siblings.
            new_kept = []
            for k in settings["kept"]:
                if k == rel or k.startswith(rel + "/"):
                    continue
                if rel.startswith(k + "/"):
                    new_kept.extend(siblings_kept(settings, k, rel))
                    continue
                new_kept.append(k)
            settings["kept"] = sorted(set(new_kept))
            save_settings(settings)
            if os.path.isdir(local):
                shutil.rmtree(local)
            os.makedirs(local, exist_ok=True)
        make_filters(settings)
    sync_once(settings, resync=True)
    poke()


def siblings_kept(settings, kept, removed):
    """Keeping KEPT minus REMOVED inside it: keep each folder next to the
    path down to REMOVED instead."""
    out = []
    below = removed[len(kept) + 1:].split("/")
    base = kept
    for part in below:
        result = rclone(settings, "lsf", "--dirs-only", remote_path(settings, base), check=False)
        for line in result.stdout.splitlines():
            name = line.rstrip("/")
            if name and name != part:
                out.append(base + "/" + name)
        base = base + "/" + part
    return out


def FILTERS_LOCAL_ONLY():
    path = os.path.join(CACHE_DIR, "upload-filters.txt")
    write_atomic(path, "- .Trash-*/**\n- .~lock.*#\n- *.part\n- .goutputstream-*\n- *.link.html\n")
    return path


# ------------------------------------------------------------ web links


def file_id(settings, rel):
    result = rclone(settings, "lsjson", "--stat", "--no-mimetype", remote_path(settings, rel))
    item = json.loads(result.stdout)
    return item.get("ID"), item.get("IsDir", False)


def url(path):
    settings = load_settings()
    rel = rel_of(settings, path)
    if rel == "":
        return "https://drive.google.com/drive/my-drive"
    local = os.path.join(settings["folder"], rel)
    if rel.endswith(".link.html") and os.path.isfile(local):
        link = link_from_html(local)
        if link:
            return link
    fid, is_dir = file_id(settings, rel)
    if not fid:
        die("%s is not on Drive yet" % rel, 4)
    if is_dir:
        return "https://drive.google.com/drive/folders/" + fid
    return "https://drive.google.com/file/d/%s/view" % fid


def link_from_html(path):
    import re
    with open(path, errors="replace") as f:
        match = re.search(r'(https://docs\.google\.com/[^"\'<> ]+)', f.read())
    return match.group(1) if match else None


def share(path):
    settings = load_settings()
    rel = rel_of(settings, path)
    result = rclone(settings, "link", remote_path(settings, rel))
    return result.stdout.strip()


# ------------------------------------------------------------------ main


def main():
    if len(sys.argv) < 2:
        die("usage: mako-gdrive setup|daemon|sync|status|keep|online-only|url|open|share|disconnect", 2)
    command, args = sys.argv[1], [a for a in sys.argv[2:] if a != "--"]
    if command == "setup":
        setup()
    elif command == "daemon":
        daemon()
    elif command == "sync":
        if not poke():
            state = sync_once(load_settings())
            sys.exit(0 if state == "idle" else 1)
    elif command == "status":
        print(json.dumps(read_status(), indent=2))
    elif command == "keep":
        keep(args)
    elif command == "online-only":
        online_only(args)
    elif command == "url":
        print(url(args[0]))
    elif command == "open":
        subprocess.Popen(["xdg-open", url(args[0])])
    elif command == "share":
        print(share(args[0]))
    elif command == "disconnect":
        disconnect()
    else:
        die("unknown command " + command, 2)


if __name__ == "__main__":
    main()
