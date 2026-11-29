"""[CONFIG-WATCH] The Settings page and config.yaml edited beside it.

Until 2026-11-28 a Settings save wrote back what the page had read, with its
edits on top: a change made to the file in between (by hand, by a script) was
written over, even by a save of something else. Now a save keeps every such
change the page did not edit, a page with no unsaved edits shows an outside
edit as soon as the app notices it, and one with edits keeps them.
"""

from __future__ import annotations

import logging
import os
import shutil
import sys
from pathlib import Path

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

_REPO = Path(__file__).resolve().parents[1]
if str(_REPO) not in sys.path:
    sys.path.insert(0, str(_REPO))

import pytest  # noqa: E402
import yaml  # noqa: E402

pytest.importorskip("ruamel.yaml")

from PySide6.QtWidgets import QApplication, QCheckBox, QMessageBox  # noqa: E402

from gui.widgets.settings import SettingsWidget  # noqa: E402


@pytest.fixture(scope="session")
def qapp():
    app = QApplication.instance() or QApplication([])
    yield app


@pytest.fixture
def panel(qapp, monkeypatch):
    monkeypatch.setattr(SettingsWidget, "_refresh_suggested_targets", lambda self: None)
    widget = SettingsWidget()
    yield widget
    widget.stop_background_work()
    widget.deleteLater()


@pytest.fixture
def cfg_path(tmp_path) -> Path:
    path = tmp_path / "config.yaml"
    shutil.copyfile(_REPO / "config.example.yaml", path)
    return path


def _on_disk(path: Path) -> dict:
    return yaml.safe_load(path.read_text(encoding="utf-8"))


def _edit_outside(path: Path, change) -> None:
    """An edit made to config.yaml beside the running page (as a script would)."""
    root = _on_disk(path)
    change(root)
    path.write_text(yaml.safe_dump(root, sort_keys=False), encoding="utf-8")


def _pair_box(panel, name: str) -> QCheckBox:
    table = panel._pairs_table
    for row in range(table.rowCount()):
        if table.item(row, 1).text() == name:
            return table.cellWidget(row, 0).findChild(QCheckBox)
    raise AssertionError(f"no pair {name}")


def _pair(root: dict, name: str) -> dict:
    return next(p for p in root["pairs"] if p["name"] == name)


def test_a_save_keeps_an_edit_made_to_the_file_beside_the_page(panel, cfg_path, caplog):
    caplog.set_level(logging.INFO, logger="gui.widgets.settings")
    panel.load_config(str(cfg_path))

    def outside(root):
        root["chia"]["wallet_host"] = "127.0.0.1"  # a setting the page shows
        root["options"]["limits"]["max_locked_xch"] = 130  # an untouched tab
        root["strategy"]["outside_only_knob"] = 7  # a key the page has no widget for

    _edit_outside(cfg_path, outside)
    panel._wl_port.setValue(19256)  # the page's own edit, of something else
    assert panel.save_config(str(cfg_path)) is True

    saved = _on_disk(cfg_path)
    assert saved["chia"]["wallet_port"] == 19256
    assert saved["chia"]["wallet_host"] == "127.0.0.1"
    assert saved["options"]["limits"]["max_locked_xch"] == 130
    assert saved["strategy"]["outside_only_knob"] == 7
    kept = [r.getMessage() for r in caplog.records if "outside this page" in r.getMessage()]
    assert any("kept chia.wallet_host" in m for m in kept), kept
    # The page shows the file as saved, not what it read before.
    assert panel._wl_host.text() == "127.0.0.1"
    assert "kept 3 change(s)" in panel._last_saved_label.text()
    assert not panel._dirty


def test_where_the_page_edited_the_same_setting_its_edit_wins_and_is_logged(
    panel, cfg_path, caplog
):
    caplog.set_level(logging.WARNING, logger="gui.widgets.settings")
    panel.load_config(str(cfg_path))
    _edit_outside(cfg_path, lambda root: root["chia"].__setitem__("wallet_port", 1111))
    panel._wl_port.setValue(19256)
    assert panel.save_config(str(cfg_path)) is True

    assert _on_disk(cfg_path)["chia"]["wallet_port"] == 19256
    assert any(
        "chia.wallet_port was changed in config.yaml outside this page" in r.getMessage()
        for r in caplog.records
    )


def test_an_options_tab_edit_and_an_outside_options_edit_both_survive(panel, cfg_path):
    panel.load_config(str(cfg_path))
    _edit_outside(
        cfg_path, lambda root: root["options"]["limits"].__setitem__("max_locked_xch", 130)
    )
    panel._options_section.limit_fields["max_contracts_per_expiry"].setText("8")
    assert panel.save_config(str(cfg_path)) is True

    limits = _on_disk(cfg_path)["options"]["limits"]
    assert limits["max_contracts_per_expiry"] == 8
    assert limits["max_locked_xch"] == 130


def test_pairs_switched_outside_and_on_the_page_both_stay_switched(panel, cfg_path):
    panel.load_config(str(cfg_path))
    _edit_outside(cfg_path, lambda root: _pair(root, "XCH/BYC").__setitem__("enabled", False))
    box = _pair_box(panel, "BYC/wUSDC.b")
    assert box.isChecked()
    box.setChecked(False)
    assert panel.save_config(str(cfg_path)) is True

    saved = _on_disk(cfg_path)
    assert _pair(saved, "XCH/BYC")["enabled"] is False
    assert _pair(saved, "BYC/wUSDC.b")["enabled"] is False
    assert _pair(saved, "XCH/wUSDC.b")["enabled"] is True


def test_a_save_with_nothing_changed_outside_writes_what_it_did_before(panel, cfg_path):
    panel.load_config(str(cfg_path))
    panel._wl_port.setValue(19256)
    assert panel.save_config(str(cfg_path)) is True
    assert _on_disk(cfg_path)["chia"]["wallet_port"] == 19256
    assert "kept" not in panel._last_saved_label.text()

    # A second save tells its edits from the first save, not from the load.
    panel._wl_port.setValue(19257)
    assert panel.save_config(str(cfg_path)) is True
    assert _on_disk(cfg_path)["chia"]["wallet_port"] == 19257


def test_a_page_without_edits_shows_an_outside_edit_at_once(panel, cfg_path):
    panel.load_config(str(cfg_path))
    _edit_outside(cfg_path, lambda root: root["chia"].__setitem__("wallet_port", 1111))

    assert panel.take_up_disk_change(str(cfg_path)) is True

    assert panel._wl_port.value() == 1111
    assert not panel._dirty
    assert "changed outside this page" in panel._last_saved_label.text()
    # Another file's change is not this page's.
    assert panel.take_up_disk_change(str(cfg_path.parent / "other.yaml")) is False


def test_a_page_with_unsaved_edits_keeps_them_and_reset_shows_the_file(
    panel, cfg_path, monkeypatch
):
    panel.load_config(str(cfg_path))
    panel._wl_port.setValue(19256)
    _edit_outside(cfg_path, lambda root: root["chia"].__setitem__("wallet_host", "127.0.0.1"))

    assert panel.take_up_disk_change(str(cfg_path)) is False
    assert panel._wl_port.value() == 19256 and panel._dirty, "the edits stay"
    assert panel._wl_host.text() == "localhost"
    assert "Save keeps those changes" in panel._last_saved_label.text()

    monkeypatch.setattr(
        QMessageBox, "question",
        staticmethod(lambda *a, **k: QMessageBox.StandardButton.Yes),
    )
    panel._on_reset_clicked()
    assert panel._wl_host.text() == "127.0.0.1", "Reset shows the file as it is now"
    assert panel._wl_port.value() == 9256
    assert not panel._dirty


def test_a_file_that_does_not_load_leaves_the_page_as_it_is(panel, cfg_path):
    panel.load_config(str(cfg_path))
    cfg_path.write_text("chia: [1, 2\n", encoding="utf-8")
    assert panel.reload_from_disk() is False
    assert panel._wl_port.value() == 9256


# --------------------------------------------------------------------------- #
# [review #267]
# --------------------------------------------------------------------------- #


def test_a_save_the_files_changes_would_break_is_refused_and_writes_nothing(
    panel, cfg_path, monkeypatch
):
    # The example has risk limits 0.6 / 0.8. Outside: hard 0.65. Here: soft 0.7.
    # Each passes alone; together the engine would refuse 0.7 / 0.65.
    panel.load_config(str(cfg_path))
    _edit_outside(cfg_path, lambda root: root["risk"].__setitem__("hard_limit_pct", 0.65))
    panel._soft_limit.setValue(0.7)
    warned: list[str] = []
    monkeypatch.setattr(
        QMessageBox, "warning",
        staticmethod(lambda parent, title, text, *a, **k: warned.append(text)),
    )
    before = cfg_path.read_bytes()

    assert panel.save_config(str(cfg_path)) is False

    assert cfg_path.read_bytes() == before, "nothing was written"
    assert len(warned) == 1 and "risk.soft_limit_pct (0.7)" in warned[0]
    assert "risk.hard_limit_pct" in warned[0]
    assert panel._dirty and panel._soft_limit.value() == pytest.approx(0.7), "the edit stays"

    # Edited to fit, the save goes through with both.
    panel._soft_limit.setValue(0.6)
    assert panel.save_config(str(cfg_path)) is True
    risk = _on_disk(cfg_path)["risk"]
    assert (risk["soft_limit_pct"], risk["hard_limit_pct"]) == (pytest.approx(0.6), 0.65)


def test_a_problem_the_file_already_had_does_not_block_a_save(panel, cfg_path):
    panel.load_config(str(cfg_path))
    # Outside alone: soft above hard. Not this save's doing, so not its to refuse.
    _edit_outside(
        cfg_path, lambda root: root["risk"].update(soft_limit_pct=0.9, hard_limit_pct=0.7)
    )
    panel._wl_port.setValue(19256)
    assert panel.save_config(str(cfg_path)) is True
    assert _on_disk(cfg_path)["risk"]["hard_limit_pct"] == 0.7


def test_an_outside_value_the_page_cannot_show_leaves_it_as_it_was(panel, cfg_path):
    panel.load_config(str(cfg_path))

    def outside(root):
        root["chia"]["wallet_host"] = "127.0.0.1"  # shown before the port...
        root["chia"]["wallet_port"] = "typo"  # ...stops the page part way

    _edit_outside(cfg_path, outside)
    assert panel.take_up_disk_change(str(cfg_path)) is False
    assert panel._wl_host.text() == "localhost", "put back, not half shown"
    assert panel._wl_port.value() == 9256
    assert not panel._dirty
    assert panel._clean_snapshot["chia"]["wallet_port"] == 9256


def test_a_file_that_appears_is_shown_on_a_page_that_had_none(panel, cfg_path):
    assert panel._config_path is None
    assert panel.take_up_disk_change(str(cfg_path)) is True
    assert Path(panel._config_path) == cfg_path.resolve()
    assert "appeared outside this page" in panel._last_saved_label.text()


def test_a_value_the_options_parser_cannot_convert_is_a_problem_not_a_crash(
    panel, cfg_path, monkeypatch
):
    """[review #267] The options parser converts some values with int() itself
    (chia.wallet_port, for a dedicated wallet on this host): a ValueError there
    is a problem like any other, so a save that corrected it still goes."""
    from gui.services.options import config as options_config

    real_parse = options_config.parse

    def parse(root):
        int((root.get("chia") or {}).get("wallet_port", 9256))
        return real_parse(root)

    monkeypatch.setattr(options_config, "parse", parse)
    panel.load_config(str(cfg_path))

    def outside(root):
        root["chia"]["wallet_port"] = "typo"
        root["chia"]["wallet_host"] = "127.0.0.1"

    _edit_outside(cfg_path, outside)
    assert any(p.startswith("options: ") for p in panel._config_problems(_on_disk(cfg_path)))
    panel._wl_port.setValue(19256)  # the page corrects the port
    assert panel.save_config(str(cfg_path)) is True
    saved = _on_disk(cfg_path)["chia"]
    assert (saved["wallet_port"], saved["wallet_host"]) == (19256, "127.0.0.1")
