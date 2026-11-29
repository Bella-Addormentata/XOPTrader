"""[NO-WINDOW] The GUI starts console programs without a window flashing up.

On 2026-11-28 a window flashed open and shut about every 5 seconds on the
trading PC: the options book ran tasklist before every listing it signed, and
from the windowed GUI each tasklist got a console window of its own (a Windows
Terminal window on Windows 11).
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

_REPO = Path(__file__).resolve().parents[1]
if str(_REPO) not in sys.path:
    sys.path.insert(0, str(_REPO))

from gui.services import no_window as no_window_module  # noqa: E402
from gui.services.no_window import no_window  # noqa: E402
from gui.services.options import engine_guard  # noqa: E402


def test_no_window_is_create_no_window_on_windows_and_nothing_elsewhere(monkeypatch) -> None:
    monkeypatch.setattr(no_window_module.sys, "platform", "linux")
    assert no_window() == {}
    monkeypatch.setattr(no_window_module.sys, "platform", "win32")
    monkeypatch.setattr(subprocess, "CREATE_NO_WINDOW", 0x08000000, raising=False)
    assert no_window() == {"creationflags": 0x08000000}


def test_the_options_books_engine_check_starts_tasklist_without_a_window(monkeypatch) -> None:
    monkeypatch.setattr(no_window_module.sys, "platform", "win32")
    monkeypatch.setattr(subprocess, "CREATE_NO_WINDOW", 0x08000000, raising=False)
    seen: dict = {}

    def run(argv, **kwargs):
        seen.update(kwargs, argv=argv)
        return subprocess.CompletedProcess(argv, 0, stdout="", stderr="")

    monkeypatch.setattr(engine_guard.subprocess, "run", run)
    engine_guard._run(["tasklist", "/FI", "IMAGENAME eq xop_trader.exe"])
    assert seen["argv"][0] == "tasklist"
    assert seen["creationflags"] == 0x08000000
    assert seen["capture_output"] is True


_CALL = re.compile(r"subprocess\.(run|Popen|call|check_call|check_output)\(")


def test_every_console_program_the_gui_starts_is_started_without_a_window() -> None:
    """A new subprocess call in gui/ must pass ``**no_window()`` (or set creationflags)."""
    missing = []
    for path in sorted((_REPO / "gui").rglob("*.py")):
        if "tests" in path.relative_to(_REPO).parts:
            continue
        lines = path.read_text(encoding="utf-8").splitlines()
        for idx, line in enumerate(lines):
            if not _CALL.search(line):
                continue
            # The call's arguments, and the few lines above that build its kwargs.
            around = "\n".join(lines[max(0, idx - 6) : idx + 15])
            if "no_window()" not in around and "creationflags" not in around:
                missing.append(f"{path.relative_to(_REPO)}:{idx + 1}")
    assert missing == [], missing
