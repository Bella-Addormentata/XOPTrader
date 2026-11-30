"""[CONFIG-WATCH] The app notices config.yaml edited outside it, once the edit settles.

``ConfigFileWatcher`` looks at the file on a timer; these tests look by hand
(``check()``). An edit is taken up one look after it holds still, only once,
only if it parses to a mapping, and never for a write of this app's own.
"""

from __future__ import annotations

import logging
import os
import sys
from pathlib import Path

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

_REPO = Path(__file__).resolve().parents[1]
if str(_REPO) not in sys.path:
    sys.path.insert(0, str(_REPO))

import pytest  # noqa: E402

pytest.importorskip("PySide6")

from PySide6.QtCore import QObject, Signal  # noqa: E402
from PySide6.QtWidgets import QApplication  # noqa: E402

from gui.services import config_split  # noqa: E402
from gui.services.config_watch import ConfigFileWatcher  # noqa: E402


@pytest.fixture(scope="session")
def qapp():
    app = QApplication.instance() or QApplication([])
    yield app


_tick = 0


def _edit(path: Path, text: str) -> None:
    """An edit made outside the app, with a later modification time than the last."""
    global _tick
    path.write_text(text, encoding="utf-8")
    _tick += 1
    stamp = path.stat().st_mtime_ns + _tick * 1_000_000_000
    os.utime(path, ns=(stamp, stamp))


@pytest.fixture
def watched(qapp, tmp_path):
    path = tmp_path / "config.yaml"
    path.write_text("chia:\n  wallet_port: 9256\n", encoding="utf-8")
    watcher = ConfigFileWatcher(interval_ms=3_600_000)  # the tests look by hand
    seen: list[str] = []
    watcher.changed_on_disk.connect(seen.append)
    watcher.watch(path)
    yield path, watcher, seen
    watcher.stop()
    watcher.deleteLater()


def test_an_outside_edit_is_taken_up_once_it_has_settled(watched) -> None:
    path, watcher, seen = watched
    watcher.check()
    assert seen == [], "nothing changed"

    _edit(path, "chia:\n  wallet_port: 1111\n")
    watcher.check()
    assert seen == [], "new since the last look: wait for it to hold still"
    watcher.check()
    assert seen == [str(path)]
    watcher.check()
    watcher.check()
    assert seen == [str(path)], "taken up once"


def test_an_edit_still_being_written_waits_until_it_stops(watched) -> None:
    path, watcher, seen = watched
    _edit(path, "chia:\n  wallet_port: 1\n")
    watcher.check()
    _edit(path, "chia:\n  wallet_port: 12\n")
    watcher.check()
    assert seen == [], "changed again between two looks"
    watcher.check()
    assert seen == [str(path)]


def test_this_apps_own_writes_are_not_outside_edits(watched) -> None:
    path, watcher, seen = watched
    config_split.dump_preserving(path, {"chia": {"wallet_port": 19256}})
    watcher.check()
    watcher.check()
    assert seen == [], "a Settings save (or the Wallet tab's Apply) is taken up by its own path"

    # The next edit made outside is still seen.
    _edit(path, "chia:\n  wallet_port: 1111\n")
    watcher.check()
    watcher.check()
    assert seen == [str(path)]


def test_a_file_that_does_not_parse_waits_for_one_that_does(watched, caplog) -> None:
    path, watcher, seen = watched
    caplog.set_level(logging.WARNING, logger="gui.services.config_watch")
    _edit(path, "chia:\n  wallet_port: [1, 2\n")
    for _ in range(4):
        watcher.check()
    assert seen == []
    assert len([r for r in caplog.records if "does not parse" in r.getMessage()]) == 1

    _edit(path, "- not\n- a mapping\n")
    watcher.check()
    watcher.check()
    assert seen == []
    assert any("is not a mapping" in r.getMessage() for r in caplog.records)

    _edit(path, "chia:\n  wallet_port: 2222\n")
    watcher.check()
    watcher.check()
    assert seen == [str(path)]


def test_a_file_written_back_as_it_was_is_no_edit(watched) -> None:
    path, watcher, seen = watched
    _edit(path, path.read_text(encoding="utf-8"))
    watcher.check()
    watcher.check()
    assert seen == []


def test_watch_counts_what_the_file_holds_now_as_seen(watched, tmp_path) -> None:
    path, watcher, seen = watched
    _edit(path, "chia:\n  wallet_port: 1111\n")
    watcher.watch(path)  # e.g. a Settings save of this file just happened
    watcher.check()
    watcher.check()
    assert seen == []

    other = tmp_path / "other.yaml"
    other.write_text("chia: {}\n", encoding="utf-8")
    watcher.watch(other)  # Settings saved to another file: the watch moves with it
    _edit(path, "chia:\n  wallet_port: 3333\n")
    watcher.check()
    watcher.check()
    assert seen == [], "the old file is not watched any more"
    _edit(other, "chia:\n  wallet_port: 4444\n")
    watcher.check()
    watcher.check()
    assert seen == [str(other)]

    watcher.watch(None)
    _edit(other, "chia:\n  wallet_port: 5555\n")
    watcher.check()
    watcher.check()
    assert seen == [str(other)], "watching nothing"


def test_a_missing_file_is_waited_for(watched) -> None:
    path, watcher, seen = watched
    path.unlink()
    watcher.check()
    watcher.check()
    assert seen == []
    _edit(path, "chia:\n  wallet_port: 6666\n")
    watcher.check()
    watcher.check()
    assert seen == [str(path)]


# --------------------------------------------------------------------------- #
# MainWindow: the watch, and what an outside edit sets going
# --------------------------------------------------------------------------- #


class _SettingsPage(QObject):
    config_saved = Signal(str)

    def __init__(self) -> None:
        super().__init__()
        self.calls: list = []

    def take_up_disk_change(self, path: str) -> bool:
        self.calls.append(("settings", path))
        return True


class _Window(QObject):
    """Just what MainWindow's two [CONFIG-WATCH] methods use."""

    def __init__(self, settings, bridge, options) -> None:
        super().__init__()
        self._config_watch = None
        self._settings_widget = settings
        self._bridge = bridge
        self._options_widget = options
        self.calls: list = []

    @staticmethod
    def _unwrap(widget):
        return widget

    def _nudge_engine_config_reload(self, path: str) -> None:
        self.calls.append(("engine", path))

    def _push_sizing_paths(self) -> None:
        self.calls.append(("sizing",))

    def _on_config_changed_on_disk(self, path: str) -> None:
        self.calls.append(("changed", path))


class _Bridge:
    def __init__(self, path: Path) -> None:
        self.config_service = type("Svc", (), {"path": path})()
        self.calls: list = []

    def update_config_path(self, path: str) -> None:
        self.calls.append(("bridge", path))


class _OptionsPage:
    def __init__(self) -> None:
        self.calls: list = []

    def follow_disk_change(self, path: Path) -> None:
        self.calls.append(("options", path))


def test_an_outside_edit_is_taken_up_like_a_settings_save(qapp, tmp_path) -> None:
    from gui.widgets.main_window import MainWindow

    path = tmp_path / "config.yaml"
    settings, options = _SettingsPage(), _OptionsPage()
    bridge = _Bridge(path)
    window = _Window(settings, bridge, options)

    MainWindow._on_config_changed_on_disk(window, str(path))

    assert settings.calls == [("settings", str(path))]
    assert bridge.calls == [("bridge", str(path))]
    # [review #267] The Wallet page's calculator follows the file too, before
    # the engine is asked to re-read it.
    assert window.calls == [("sizing",), ("engine", str(path))]
    assert options.calls == [("options", path)]


def test_the_window_watches_its_config_and_not_its_own_saves(qapp, tmp_path) -> None:
    from gui.widgets.main_window import MainWindow

    path = tmp_path / "config.yaml"
    path.write_text("chia:\n  wallet_port: 9256\n", encoding="utf-8")
    settings = _SettingsPage()
    window = _Window(settings, _Bridge(path), _OptionsPage())

    MainWindow._start_config_watch(window, window._bridge)
    watcher = window._config_watch
    assert isinstance(watcher, ConfigFileWatcher) and watcher.path == path
    try:
        _edit(path, "chia:\n  wallet_port: 1111\n")
        watcher.check()
        watcher.check()
        assert window.calls == [("changed", str(path))]

        # A Settings save: written by this app, then config_saved.
        config_split.dump_preserving(path, {"chia": {"wallet_port": 19256}})
        settings.config_saved.emit(str(path))
        watcher.check()
        watcher.check()
        assert window.calls == [("changed", str(path))], "a save is not an outside edit"

        # Settings saved to another file: the watch follows it, and knows the
        # save there as the app's own.
        other = tmp_path / "other.yaml"
        config_split.dump_preserving(other, {"chia": {}})
        settings.config_saved.emit(str(other))
        assert watcher.path == other
        watcher.check()
        watcher.check()
        assert window.calls == [("changed", str(path))]
        _edit(other, "chia:\n  wallet_port: 4444\n")
        watcher.check()
        watcher.check()
        assert window.calls == [("changed", str(path)), ("changed", str(other))]

        # set_bridge again (a new bridge) keeps the one watcher.
        MainWindow._start_config_watch(window, _Bridge(path))
        assert window._config_watch is watcher and watcher.path == path
    finally:
        watcher.stop()


def test_the_file_put_back_to_the_apps_own_last_write_is_an_outside_edit(watched) -> None:
    path, watcher, seen = watched
    config_split.dump_preserving(path, {"chia": {"wallet_port": 19256}})
    ours = path.read_bytes()
    watcher.check()
    watcher.check()
    assert seen == []

    _edit(path, "chia:\n  wallet_port: 1111\n")
    watcher.check()
    watcher.check()
    assert seen == [str(path)]

    # Put back by hand, byte for byte, to what the app wrote: the engine and
    # the book are on 1111 now, so this is a change for them to take up.
    _edit(path, ours.decode("utf-8"))
    watcher.check()
    watcher.check()
    assert seen == [str(path), str(path)]


def test_an_own_write_overtaken_by_an_outside_edit_is_not_mistaken_for_one_later(watched) -> None:
    path, watcher, seen = watched
    config_split.dump_preserving(path, {"chia": {"wallet_port": 19256}})
    ours = path.read_bytes()
    _edit(path, "chia:\n  wallet_port: 1111\n")  # before the watcher looked at the app's write
    watcher.check()
    watcher.check()
    assert seen == [str(path)]
    _edit(path, ours.decode("utf-8"))
    watcher.check()
    watcher.check()
    assert seen == [str(path), str(path)]


def test_an_outside_write_right_after_the_apps_own_is_not_taken_for_it(
    watched, monkeypatch
) -> None:
    """[review #267] The app records what it staged, not the file read back after."""
    path, watcher, seen = watched
    real_replace = os.replace

    def replace_then_someone_else_writes(src, dst):
        real_replace(src, dst)
        if Path(dst) == path:
            Path(dst).write_bytes(b"chia:\n  wallet_port: 7777\n")

    monkeypatch.setattr(config_split.os, "replace", replace_then_someone_else_writes)
    config_split.dump_preserving(path, {"chia": {"wallet_port": 19256}})
    monkeypatch.setattr(config_split.os, "replace", real_replace)
    watcher.check()
    watcher.check()
    assert seen == [str(path)], "the other write is an outside edit"


def test_a_config_missing_at_start_is_watched_for(qapp, tmp_path) -> None:
    """[review #267] Created or put back outside the app, it is taken up when it appears."""
    from gui.widgets.main_window import MainWindow

    path = tmp_path / "config.yaml"
    window = _Window(_SettingsPage(), _Bridge(path), _OptionsPage())
    MainWindow._start_config_watch(window, window._bridge)
    watcher = window._config_watch
    try:
        assert watcher.path == path
        watcher.check()
        _edit(path, "chia:\n  wallet_port: 9256\n")
        watcher.check()
        watcher.check()
        assert window.calls == [("changed", str(path))]
    finally:
        watcher.stop()


def test_an_outside_write_before_the_saves_signal_arrives_is_still_reported(qapp, tmp_path) -> None:
    """[review #267] A save is told by the digest it recorded, not by whatever
    the file holds when Settings' signal reaches the watch."""
    from gui.widgets.main_window import MainWindow

    path = tmp_path / "config.yaml"
    path.write_text("chia:\n  wallet_port: 9256\n", encoding="utf-8")
    settings = _SettingsPage()
    window = _Window(settings, _Bridge(path), _OptionsPage())
    MainWindow._start_config_watch(window, window._bridge)
    watcher = window._config_watch
    try:
        config_split.dump_preserving(path, {"chia": {"wallet_port": 19256}})  # the save
        _edit(path, "chia:\n  wallet_port: 7777\n")  # another program, before the signal
        settings.config_saved.emit(str(path))
        watcher.check()
        watcher.check()
        assert window.calls == [("changed", str(path))]
    finally:
        watcher.stop()


def test_the_file_put_back_to_its_pre_save_bytes_after_a_save_is_reported(qapp, tmp_path) -> None:
    """[review #267] saved() on the watched file takes the save's digest as the
    last seen, so the file put back to what it held BEFORE the save is news."""
    from gui.widgets.main_window import MainWindow

    path = tmp_path / "config.yaml"
    original = "chia:\n  wallet_port: 9256\n"
    path.write_text(original, encoding="utf-8")
    settings = _SettingsPage()
    window = _Window(settings, _Bridge(path), _OptionsPage())
    MainWindow._start_config_watch(window, window._bridge)
    watcher = window._config_watch
    try:
        config_split.dump_preserving(path, {"chia": {"wallet_port": 19256}})  # the save
        _edit(path, original)  # put back by another program, before the signal
        settings.config_saved.emit(str(path))
        watcher.check()
        watcher.check()
        assert window.calls == [("changed", str(path))]
    finally:
        watcher.stop()


def test_a_restore_that_keeps_the_old_mtime_and_size_is_still_reported(qapp, tmp_path) -> None:
    from gui.widgets.main_window import MainWindow

    path = tmp_path / "config.yaml"
    original = "chia:\n  wallet_port: 9256\n"
    path.write_text(original, encoding="utf-8")
    before = path.stat()
    settings = _SettingsPage()
    window = _Window(settings, _Bridge(path), _OptionsPage())
    MainWindow._start_config_watch(window, window._bridge)
    watcher = window._config_watch
    try:
        config_split.dump_preserving(path, {"chia": {"wallet_port": 19256}})
        path.write_text(original, encoding="utf-8")
        os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))  # as if never touched
        settings.config_saved.emit(str(path))
        watcher.check()
        watcher.check()
        assert window.calls == [("changed", str(path))]
    finally:
        watcher.stop()
