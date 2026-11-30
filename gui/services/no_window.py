"""[NO-WINDOW] Start console programs from the GUI without a window flashing up.

The installed GUI has no console of its own, so Windows gives every console
program it starts (tasklist, powershell, chia) a console window of its own.
On Windows 11 that opens as a Windows Terminal window for a moment. On
2026-11-28 the options book's engine check ran tasklist before every listing
it signed, and a window flashed up about every 5 seconds.

Pass ``**no_window()`` to ``subprocess.run`` or ``subprocess.Popen``.
"""

from __future__ import annotations

import subprocess
import sys
from typing import Any


def no_window() -> dict[str, Any]:
    """The keyword arguments that keep a console program's window shut: none off Windows."""
    if sys.platform == "win32":
        return {"creationflags": subprocess.CREATE_NO_WINDOW}
    return {}
