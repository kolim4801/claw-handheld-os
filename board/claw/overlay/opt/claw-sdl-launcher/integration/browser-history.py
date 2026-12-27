#!/usr/bin/env python3
"""Export recent Firefox visits to a private runtime file for Browser Home."""

from contextlib import closing
import argparse
import ctypes
import json
import os
from pathlib import Path
import signal
import sqlite3
import sys
import tempfile
import time
from urllib.parse import urlsplit

EMPTY_HISTORY = {"activeHost": None, "domains": {}}


def read_history(db):
    try:
        try:
            db.stat()
        except FileNotFoundError:
            return EMPTY_HISTORY
        return query_history(db)
    except (sqlite3.Error, OSError):
        return None


def query_history(db):
    domains = {}
    active_host = None
    seen = set()
    with closing(sqlite3.connect(db.resolve().as_uri() + "?mode=ro", uri=True, timeout=1.0)) as conn:
        rows = conn.execute("""
            SELECT url, title FROM moz_places
            WHERE hidden = 0 AND last_visit_date IS NOT NULL
              AND (url LIKE 'https://%' OR url LIKE 'http://%')
            ORDER BY last_visit_date DESC, id DESC
            LIMIT 500
        """)
        for rank, (url, title) in enumerate(rows):
            try:
                parsed = urlsplit(url)
                host = (parsed.hostname or "").lower().removeprefix("www.")
            except ValueError:
                continue
            if parsed.scheme not in ("http", "https") or not host or url in seen:
                continue
            if len(domains) >= 50 and host not in domains:
                continue
            if active_host is None:
                active_host = host
            pages = domains.setdefault(host, [])
            if len(pages) < 5:
                seen.add(url)
                pages.append({"url": url, "title": (title or "")[:240], "rank": rank})
    return {"activeHost": active_host, "domains": domains}


def stamp(path):
    try:
        info = path.stat()
        return info.st_mtime_ns, info.st_size
    except OSError:
        return None


def write_history(output, data):
    file = tempfile.NamedTemporaryFile(
        mode="w", prefix=".history-", dir=output.parent, delete=False, encoding="ascii"
    )
    try:
        with file:
            payload = json.dumps(data, ensure_ascii=True, separators=(",", ":"))
            file.write("window.clawRecentVisits = JSON.parse(")
            json.dump(payload, file, ensure_ascii=True)
            file.write(");\n")
        os.replace(file.name, output)
    finally:
        Path(file.name).unlink(missing_ok=True)


def watch(db, output, parent_pid):
    if parent_pid is not None and os.getppid() != parent_pid:
        return
    ctypes.CDLL(None).prctl(1, signal.SIGTERM, 0, 0, 0)
    if parent_pid is not None and os.getppid() != parent_pid:
        return
    previous = None
    retry_at = 0
    related = (db, db.with_name(db.name + "-wal"))
    while True:
        current = tuple(stamp(path) for path in related)
        if current != previous or time.monotonic() >= retry_at:
            try:
                data = read_history(db)
                if data is not None:
                    write_history(output, data)
                elif not output.exists():
                    write_history(output, EMPTY_HISTORY)
                previous = current
                # A transient read failure can clear without changing the files.
                retry_at = time.monotonic() + 5 if data is None else float("inf")
            except OSError:
                pass
        time.sleep(0.6)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    parser = argparse.ArgumentParser()
    parser.add_argument("db", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--parent-pid", type=int)
    args = parser.parse_args()
    watch(args.db, args.output, args.parent_pid)
