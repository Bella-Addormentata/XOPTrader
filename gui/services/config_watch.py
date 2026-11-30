"""[CONFIG-WATCH] Notice config.yaml edited outside the app, once the edit has settled.

Until 2026-11-28 the running engine and the options book heard about a change
to config.yaml only from a Settings save: the engine re-reads the file when the
GUI writes its reload flag, and the options book restarts with new settings
when Settings tells it the file was saved. An edit made to the file beside the
running GUI waited for the next restart, and the next Settings save wrote over
it with what the page had loaded.

:class:`ConfigFileWatcher` looks at the file every few seconds and emits
:attr:`ConfigFileWatcher.changed_on_disk` when it holds something new that this
process did not just write itself (``config_split.last_own_write``). MainWindow
takes that up the way it takes up a save. A write of this app's own counts
once: the file put back by hand to what the app last wrote is an outside edit.

A change is taken up only once it has settled -- the file unchanged across one
whole look -- and only if it parses to a mapping. A file that does not parse
(an edit half done) is logged once and waits for the next change.
"""

from __future__ import annotations

import logging
import os
from pathlib import Path
from typing import Any

import yaml
from PySide6.QtCore import QObject, QTimer, Signal

from gui.services import config_split

_log = logging.getLogger(__name__)

#: How often the file is looked at. A change is taken up one look after it
#: settles, so 5-10 seconds after it is written.
CHECK_INTERVAL_MS = 5000


def _same_path(first: Path, second: Path) -> bool:
    return os.path.normcase(os.path.abspath(first)) == os.path.normcase(os.path.abspath(second))


def _stat(path: Path) -> tuple[int, int] | None:
    try:
        info = path.stat()
    except OSError:
        return None
    return info.st_mtime_ns, info.st_size


class ConfigFileWatcher(QObject):
    """Emits :attr:`changed_on_disk` (the path) when config.yaml is edited outside the app."""

    changed_on_disk = Signal(str)

    def __init__(self, parent: Any = None, *, interval_ms: int = CHECK_INTERVAL_MS) -> None:
        super().__init__(parent)
        self._path: Path | None = None
        self._stat: tuple[int, int] | None = None
        self._pending: tuple[int, int] | None = None
        self._digest: str | None = None
        self._own_count = 0
        self._refused: str | None = None
        self._timer = QTimer(self)
        self._timer.setInterval(interval_ms)
        self._timer.timeout.connect(self.check)

    @property
    def path(self) -> Path | None:
        return self._path

    def watch(self, path: Any) -> None:
        """Watch *path* from now on (None: nothing). What it holds now counts as seen."""
        self._path = Path(str(path)) if path else None
        self._pending = None
        self._refused = None
        self._stat, self._digest = None, None
        if self._path is None:
            self._timer.stop()
            return
        self._stat = _stat(self._path)
        _, self._own_count = config_split.last_own_write(self._path)
        try:
            self._digest = config_split.file_digest(self._path.read_bytes())
        except OSError:
            self._digest = None
        if not self._timer.isActive():
            self._timer.start()

    def saved(self, path: Any) -> None:
        """[review #267] This app saved *path* (Settings' ``config_saved``).

        Not a fresh look at the file, as :meth:`watch` is: a write from
        outside that landed after the save, before this slot ran, is still the
        next look's to report. On the file already watched nothing changes --
        the next look tells the save by the digest it recorded. A save to
        another file moves the watch there, with that save's digest as the
        last seen and the file looked at afresh.
        """
        if not path:
            return
        new = Path(str(path))
        if self._path is not None and _same_path(new, self._path):
            # [review] The save's own bytes become the last seen, if no look
            # has taken them yet: otherwise the file put back to what it held
            # BEFORE the save -- even with its old mtime and size -- read as
            # "nothing changed". Looked at afresh either way.
            digest, count = config_split.last_own_write(self._path)
            if count > self._own_count:
                self._digest, self._own_count = digest, count
                self._stat = self._pending = None
                self._refused = None
            return
        self._path = new
        self._pending = None
        self._refused = None
        self._stat = None
        self._digest, self._own_count = config_split.last_own_write(new)
        if not self._timer.isActive():
            self._timer.start()

    def stop(self) -> None:
        self._timer.stop()

    def check(self) -> None:
        """One look at the file (the timer's tick; tests call it directly)."""
        path = self._path
        if path is None:
            return
        stat = _stat(path)
        if stat is None:  # gone, or mid-replace: look again next time
            self._pending = None
            return
        if stat == self._stat and self._pending is None:
            return
        if stat != self._pending:
            # New since the last look: taken up once it holds still for one.
            self._pending = stat
            self._stat = stat
            return
        self._pending = None
        try:
            data = path.read_bytes()
        except OSError as exc:
            _log.debug("[CONFIG-WATCH] %s could not be read (%s); looking again", path, exc)
            self._stat = None  # read it again next time
            return
        digest = config_split.file_digest(data)
        own_digest, own_count = config_split.last_own_write(path)
        fresh_own = own_count > self._own_count
        self._own_count = own_count  # seen: whatever it wrote is behind this look
        if digest == self._digest:
            return  # touched, or written back as it was
        if fresh_own and digest == own_digest:
            self._digest = digest  # a write of this app's own: taken up by its own path
            return
        try:
            root = yaml.safe_load(data.decode("utf-8"))
        except (UnicodeDecodeError, yaml.YAMLError) as exc:
            if self._refused != digest:
                self._refused = digest
                _log.warning(
                    "[CONFIG-WATCH] %s changed outside the app but does not parse (%s); "
                    "nothing takes it up until it does",
                    path, exc,
                )
            return
        if not isinstance(root, dict):
            if self._refused != digest:
                self._refused = digest
                _log.warning(
                    "[CONFIG-WATCH] %s changed outside the app but is not a mapping; "
                    "nothing takes it up until it is",
                    path,
                )
            return
        self._digest = digest
        self._refused = None
        _log.info("[CONFIG-WATCH] %s changed outside the app: taking it up as a save", path)
        self.changed_on_disk.emit(str(path))
