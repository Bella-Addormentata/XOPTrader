#!/usr/bin/env python3
"""XOPTrader GUI -- CHIA DEX Market-Maker Control Panel.

Entry-point script that wires together argument parsing, the
QApplication, the main window, and service initialisation.
"""

from __future__ import annotations

import argparse
import logging
import os
import platform
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path
from typing import Callable, Final, Iterable, Optional

from gui import shutdown_flag, stop_offers
from gui.app import XOPTraderApp
from gui.services.engine_bridge import EngineBridge
from gui.services.no_window import no_window
from gui.utils import (
    bundle_dir,
    default_config_path,
    install_dir,
    user_data_dir,
)

# Module-level logger.
_log: logging.Logger = logging.getLogger(__name__)


# ---------------------------------------------------------------------------
# Singleton enforcement -- kill stale GUI and engine instances
# ---------------------------------------------------------------------------

#: [shutdown-flag-race] The INSTALLED GUI executable is xop_trader_gui.exe:
#: release.yml builds it with ``--name xop_trader_gui`` (:317 and :420), and
#: installer.iss installs it (:72) and taskkills it (:159). Only the two
#: legacy spellings used to be listed, so a relaunched installed GUI never
#: closed the old one -- at 23:24:21 on 2026-09-12 it logged "No old GUI or
#: engine instances found" while the 22:41 GUI was still running, and both
#: then polled side by side. One installed GUI is TWO processes of this name
#: (PyInstaller's one-file bootloader and its child); protected_pids covers
#: this instance's own pair.
_INSTALLED_GUI_EXE_WIN32: Final[str] = "xop_trader_gui.exe"
_GUI_EXE_NAMES_WIN32: Final[tuple[str, ...]] = (
    "xop_trader_gui.exe",
    "xoptrader-gui.exe",
    "xoptrader_gui.exe",
)
_ENGINE_EXE_NAMES_WIN32: Final[tuple[str, ...]] = ("xop_trader.exe",)

#: POSIX command-line markers. An installed bundle's name CONTAINS
#: "xop_trader", so without its own marker an installed GUI was labelled an
#: engine. The SIGKILL sweep uses the same rule (it had its own inline copy).
_SOURCE_GUI_MARKERS_POSIX: Final[tuple[str, ...]] = ("gui.main", "gui/main")
_BUNDLED_GUI_MARKERS_POSIX: Final[tuple[str, ...]] = (
    "xop_trader_gui",
    "xoptrader-gui",
    "xoptrader_gui",
)
_ENGINE_MARKER_POSIX: Final[str] = "xop_trader"

#: [shutdown-flag-race, operator decision 2026-09-13] How long a relaunched
#: GUI waits for a stop that is already under way -- a running engine that
#: shutdown.flag, or a closing GUI's stop marker, names -- before terminating
#: anything. 45 s is the closing GUI's own worst case (30 s graceful wait, 10 s
#: after terminate, 5 s after kill) counted from ITS write, so waiting this
#: long from our start covers it whenever it began.
_STOP_IN_PROGRESS_WAIT_S: Final[float] = 45.0
_EXIT_POLL_S: Final[float] = 0.25


def _kill_old_instances(
    flag_path: Optional[Path] = None,
    *,
    dry_run: bool = False,
) -> None:
    """Terminate any previously-running GUI and engine processes.

    Ensures only one GUI and one engine run at a time, preventing
    double-posting offers, port conflicts, and wallet RPC contention.

    *flag_path* is where this launch's shutdown.flag lives. A stop already
    addressed to a running engine is waited for, bounded, before anything is
    terminated, and a request whose engine this startup terminates is removed
    afterwards. *dry_run* keeps the installed GUI alive (Windows).

    On Windows, uses WMI via ``Get-CimInstance`` to match on command line.
    On POSIX, reads ``/proc/<pid>/cmdline``.
    """
    current_pid = os.getpid()
    # On Windows, the venv launcher spawns a child python.exe, both with
    # the same command line.  Protect both from being killed.
    parent_pid = os.getppid()
    protected_pids = {current_pid, parent_pid}

    if platform.system() == "Windows":
        _kill_old_instances_win32(protected_pids, flag_path, dry_run=dry_run)
    else:
        _kill_old_instances_posix(protected_pids, flag_path)


def _resolve_startup_stop_flag(
    config_arg: Optional[Path],
    db_arg: Optional[Path],
) -> Optional[Path]:
    """The shutdown.flag path EngineBridge will use for this launch, or None.

    The same target computation as _bootstrap_config_info (the config) and
    EngineBridge (the database, including ConfigService's validation gate),
    done read-only before either exists. A failure only skips the
    stop-request handling; it never blocks startup.
    """
    try:
        from gui.services.config_service import ConfigService  # noqa: WPS433

        early_cfg = (
            Path(config_arg).resolve() if config_arg else default_config_path()
        )
        return shutdown_flag.resolve_shutdown_flag_path(
            early_cfg, db_arg, validate=ConfigService._validate)
    except Exception as exc:  # noqa: BLE001 -- startup must go on
        _log.warning(
            "[Startup] could not resolve shutdown.flag (%s); skipping "
            "stop-request handling", exc)
        return None


def _wait_for_process_exit(pid: int, timeout_s: float) -> Optional[bool]:
    """Wait up to *timeout_s* for *pid* to exit, without ever signalling it.

    True: it exited, or no process has that PID. False: still running at the
    deadline. None: its state cannot be observed (access denied, say), so
    nothing was waited for.

    Never ``os.kill(pid, 0)`` on Windows: there it is TerminateProcess.
    """
    if platform.system() == "Windows":
        return _wait_for_process_exit_win32(pid, timeout_s)
    return _wait_for_process_exit_posix(pid, timeout_s)


def _wait_for_process_exit_win32(pid: int, timeout_s: float) -> Optional[bool]:
    """OpenProcess(SYNCHRONIZE) + WaitForSingleObject: observes, never signals.

    Waits in short slices so Ctrl+C still lands during a long wait. The handle
    pins the process object, so a PID recycled mid-wait is not mistaken for
    the engine.
    """
    import ctypes  # noqa: WPS433
    import ctypes.wintypes as wintypes  # noqa: WPS433

    synchronize = 0x00100000
    wait_object_0 = 0x00000000
    wait_timeout = 0x00000102
    error_invalid_parameter = 87  # no process has this PID

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
    kernel32.WaitForSingleObject.restype = wintypes.DWORD
    kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
    kernel32.CloseHandle.restype = wintypes.BOOL

    handle = kernel32.OpenProcess(synchronize, False, pid)
    if not handle:
        if ctypes.get_last_error() == error_invalid_parameter:
            return True
        return None
    try:
        deadline = time.monotonic() + max(0.0, timeout_s)
        while True:
            remaining = deadline - time.monotonic()
            slice_ms = int(max(0.0, min(remaining, _EXIT_POLL_S)) * 1000)
            status = kernel32.WaitForSingleObject(handle, slice_ms)
            if status == wait_object_0:
                return True
            if status != wait_timeout:
                return None
            if remaining <= 0:
                return False
    finally:
        kernel32.CloseHandle(handle)


def _posix_process_alive(pid: int, proc_root: Path = Path("/proc")) -> Optional[bool]:
    """Signal 0 checks existence on POSIX and delivers nothing.

    An exited child its parent has not reaped yet is a zombie: it still
    answers signal 0, so its /proc state decides. Without /proc (macOS) a
    zombie reads as alive until it is reaped.
    """
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True  # it exists; it belongs to someone else
    except OSError:
        return None
    try:
        stat = (proc_root / str(pid) / "stat").read_text()
        if stat.rsplit(")", 1)[1].split()[0] in ("Z", "X"):
            return False
    except (OSError, IndexError):
        pass  # no /proc entry, or an unexpected format: signal 0 said it exists
    return True


def _wait_for_process_exit_posix(pid: int, timeout_s: float) -> Optional[bool]:
    deadline = time.monotonic() + max(0.0, timeout_s)
    while True:
        alive = _posix_process_alive(pid)
        if alive is None:
            return None
        if not alive:
            return True
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return False
        time.sleep(min(_EXIT_POLL_S, remaining))


def _await_stop_in_progress(
    flag_path: Optional[Path],
    engine_pids: Callable[[], Iterable[int]],
    gui_pids: Callable[[], Iterable[int]],
) -> None:
    """[operator decision 2026-09-13] Let a stop that is under way finish, bounded.

    A closing GUI stops its engine from ``aboutToQuit`` -- after its window
    has gone, which is exactly when an operator relaunches -- and blocks for up
    to 45 s doing it. Terminating that engine cuts off its shutdown cancel, and
    terminating that GUI cuts off its own outcome line and cleanup. So wait --
    bounded -- for that engine, then for the GUI that asked, before anything is
    terminated. Whatever is still running afterwards is terminated as before.

    Two files show a stop under way:

    * ``shutdown.flag`` naming a running engine. On its own it misses most of
      a stop: a healthy engine consumes the flag within one 5 s poll and only
      THEN cancels its book.
    * the stop marker (``shutdown_flag.STOP_MARKER_NAME``) naming a running
      engine, which the closing GUI keeps for its whole stop. It counts only
      while the GUI that wrote it is still running, because a GUI killed
      mid-stop never removes it.

    A relaunch in the moment after the closing GUI removed its marker, before
    that GUI exits, finds no stop and terminates that GUI as before; its engine
    has already exited by then.
    """
    if flag_path is None:
        return
    addressed = shutdown_flag.RequestKind.ADDRESSED
    flag_request = shutdown_flag.read_shutdown_request(flag_path)
    if flag_request is None or flag_request.kind is not addressed:
        flag_request = None
    marker_request = shutdown_flag.read_shutdown_request(
        shutdown_flag.stop_marker_path(flag_path))
    if marker_request is None or marker_request.kind is not addressed:
        marker_request = None
    if flag_request is None and marker_request is None:
        return

    running_engines = set(engine_pids())
    running_guis: set[int] = set()
    if flag_request is not None and flag_request.pid in running_engines:
        request, named_by = flag_request, shutdown_flag.FLAG_NAME
        if request.requester_pid is not None:
            running_guis = set(gui_pids())
    elif marker_request is not None and marker_request.pid in running_engines:
        running_guis = set(gui_pids())
        if marker_request.requester_pid not in running_guis:
            # The GUI that wrote this marker is gone -- killed mid-stop, so it
            # never removed it -- and nobody is stopping that engine any more.
            return
        request, named_by = marker_request, shutdown_flag.STOP_MARKER_NAME
    else:
        return

    target = request.pid
    requester = request.requester_pid
    if requester is not None and requester not in running_guis:
        requester = None

    _log.warning(
        "[Startup] %s names engine PID %d, which is still running -- a previous "
        "GUI%s is stopping it; waiting up to %.0f s before terminating old "
        "instances",
        named_by,
        target,
        f" (PID {requester})" if requester is not None else "",
        _STOP_IN_PROGRESS_WAIT_S,
    )
    started = time.monotonic()
    engine_exited = _wait_for_process_exit(target, _STOP_IN_PROGRESS_WAIT_S)
    waited = time.monotonic() - started
    if engine_exited is True:
        _log.info(
            "[Startup] engine PID %d exited %.1f s into the wait -- its stop "
            "finished without this startup terminating it", target, waited)
    elif engine_exited is False:
        _log.warning(
            "[Startup] engine PID %d was still running after %.0f s -- "
            "terminating it with the other old instances", target,
            _STOP_IN_PROGRESS_WAIT_S)
    else:
        _log.warning(
            "[Startup] engine PID %d cannot be observed -- not waiting for it",
            target)

    if requester is None:
        return
    remaining = max(0.0, _STOP_IN_PROGRESS_WAIT_S - waited)
    gui_exited = _wait_for_process_exit(requester, remaining)
    if gui_exited is True:
        _log.info(
            "[Startup] previous GUI PID %d exited %.1f s into the wait -- it "
            "finished its own stop", requester, time.monotonic() - started)
    elif gui_exited is False:
        _log.warning(
            "[Startup] previous GUI PID %d was still running when the %.0f s "
            "wait ended -- terminating it with the other old instances",
            requester, _STOP_IN_PROGRESS_WAIT_S)
    else:
        _log.warning(
            "[Startup] previous GUI PID %d cannot be observed -- not waiting "
            "for it", requester)


def _terminate_pids(pids: Iterable[int], label: str) -> list[int]:
    """SIGTERM each PID (TerminateProcess on Windows); return those signalled."""
    killed: list[int] = []
    for pid in pids:
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            continue
        killed.append(pid)
        _log.info("[Startup] Terminated old %s (PID %d)", label, pid)
    return killed


def _scan_python_gui_pids_win32(protected_pids: set[int]) -> list[int]:
    """Other python processes running our GUI module, via WMI."""
    pids: list[int] = []
    try:
        result = subprocess.run(
            [
                "powershell", "-NoProfile", "-Command",
                "Get-CimInstance Win32_Process -Filter "
                "\"Name = 'python.exe' OR Name = 'pythonw.exe'\" "
                "| Select-Object ProcessId,CommandLine "
                "| ConvertTo-Json -Compress",
            ],
            capture_output=True,
            text=True,
            timeout=10,
            **no_window(),
        )
        if result.returncode == 0 and result.stdout.strip():
            import json
            procs = json.loads(result.stdout)
            if isinstance(procs, dict):
                procs = [procs]
            for proc in procs:
                pid = proc.get("ProcessId", 0)
                cmd = proc.get("CommandLine") or ""
                if pid in protected_pids or pid == 0:
                    continue
                # Match processes running our GUI module.
                if "gui.main" in cmd or "gui\\main" in cmd:
                    pids.append(pid)
    except Exception as exc:
        _log.warning("[Startup] GUI process scan failed: %s", exc)
    return pids


def _scan_processes_by_name_win32(
    names: Iterable[str],
    protected_pids: set[int],
    label: str,
) -> list[int]:
    """PIDs of Windows processes whose executable is one of *names*."""
    pids: list[int] = []
    try:
        result = subprocess.run(
            [
                "powershell", "-NoProfile", "-Command",
                "Get-Process | Select-Object Id,ProcessName "
                "| ConvertTo-Json -Compress",
            ],
            capture_output=True,
            text=True,
            timeout=10,
            **no_window(),
        )
        if result.returncode == 0 and result.stdout.strip():
            import json
            procs = json.loads(result.stdout)
            if isinstance(procs, dict):
                procs = [procs]
            name_set = {n.lower().replace(".exe", "") for n in names}
            for proc in procs:
                pid = proc.get("Id", 0)
                pname = (proc.get("ProcessName") or "").lower()
                if pid in protected_pids or pid == 0:
                    continue
                if pname in name_set:
                    pids.append(pid)
    except Exception as exc:
        _log.warning("[Startup] %s process scan failed: %s", label, exc)
    return pids


def _kill_processes_by_name_win32(
    names: Iterable[str],
    protected_pids: set[int],
    label: str,
) -> list[int]:
    """Kill Windows processes matching any of the given executable names.

    Returns the PIDs actually signalled: the caller counts them, and hands
    the engine PIDs to the stop-request cleanup.
    """
    return _terminate_pids(
        _scan_processes_by_name_win32(names, protected_pids, label), label)


def _kill_old_instances_win32(
    protected_pids: set[int],
    flag_path: Optional[Path] = None,
    *,
    dry_run: bool = False,
) -> None:
    """Windows implementation: kill old GUI processes and engine exes."""
    gui_names = tuple(
        name for name in _GUI_EXE_NAMES_WIN32
        if not (dry_run and name == _INSTALLED_GUI_EXE_WIN32)
    )
    if dry_run:
        # [review] The engine refuses to kill a live engine in a dry run
        # (main.cpp [S31]); this GUI-name kill is new, so a dry run must not
        # widen it to the live installed GUI.
        _log.warning(
            "[Startup] --dry-run: installed GUI processes (%s) are NOT "
            "terminated", _INSTALLED_GUI_EXE_WIN32)

    _await_stop_in_progress(
        flag_path,
        engine_pids=lambda: _scan_processes_by_name_win32(
            _ENGINE_EXE_NAMES_WIN32, protected_pids, "engine"),
        gui_pids=lambda: [
            *_scan_python_gui_pids_win32(protected_pids),
            *_scan_processes_by_name_win32(gui_names, protected_pids, "GUI"),
        ],
    )

    # --- Kill old GUI processes (python running gui.main) ----------------
    gui_killed = len(_terminate_pids(
        _scan_python_gui_pids_win32(protected_pids), "GUI process"))

    # --- Kill old PyInstaller-bundled GUIs, the installed one included ----
    gui_killed += len(_kill_processes_by_name_win32(gui_names, protected_pids, "GUI"))

    # --- Kill old engine processes ---------------------------------------
    engine_pids = _kill_processes_by_name_win32(
        _ENGINE_EXE_NAMES_WIN32, protected_pids, "engine")

    total = gui_killed + len(engine_pids)
    if total > 0:
        # Brief pause so OS can release ports and file handles.
        time.sleep(2)
        _log.info(
            "[Startup] Terminated %d old instance(s) (%d GUI process(es), "
            "%d engine(s)) -- ports released",
            total, gui_killed, len(engine_pids),
        )
    else:
        _log.info("[Startup] No old GUI or engine instances found")

    stop_cleanup = shutdown_flag.cleanup_after_singleton_kill(flag_path, engine_pids)
    if stop_cleanup:
        _log.warning("[Startup] %s", stop_cleanup)


def _posix_instance_label(cmdline: str) -> Optional[str]:
    """'GUI', 'engine', or None for a process command line."""
    if any(marker in cmdline for marker in _SOURCE_GUI_MARKERS_POSIX):
        return "GUI"
    if any(marker in cmdline for marker in _BUNDLED_GUI_MARKERS_POSIX):
        return "GUI"
    if _ENGINE_MARKER_POSIX in cmdline:
        return "engine"
    return None


def _scan_posix_instances(
    protected_pids: set[int],
    proc_root: Path,
) -> list[tuple[int, str]]:
    """(pid, label) for every other GUI or engine process under *proc_root*."""
    found: list[tuple[int, str]] = []
    try:
        entries = sorted(proc_root.iterdir())
    except OSError:
        return found
    for entry in entries:
        if not entry.name.isdigit():
            continue
        pid = int(entry.name)
        if pid in protected_pids:
            continue
        try:
            cmdline = (entry / "cmdline").read_text().replace(chr(0), " ")
        except OSError:
            continue
        label = _posix_instance_label(cmdline)
        if label is not None:
            found.append((pid, label))
    return found


def _kill_old_instances_posix(
    protected_pids: set[int],
    flag_path: Optional[Path] = None,
    *,
    proc_root: Path = Path("/proc"),
) -> None:
    """POSIX implementation: scan /proc for old GUI and engine processes."""
    if not proc_root.is_dir():
        return

    def _pids_labelled(wanted: str) -> list[int]:
        return [pid for pid, label in _scan_posix_instances(protected_pids, proc_root)
                if label == wanted]

    _await_stop_in_progress(
        flag_path,
        engine_pids=lambda: _pids_labelled("engine"),
        gui_pids=lambda: _pids_labelled("GUI"),
    )

    killed = 0
    engine_pids: list[int] = []
    for pid, label in _scan_posix_instances(protected_pids, proc_root):
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            continue
        killed += 1
        if label == "engine":
            engine_pids.append(pid)
        _log.info("[Startup] Sent SIGTERM to old %s (PID %d)", label, pid)

    if killed > 0:
        time.sleep(2)
        # Send SIGKILL to any stubborn survivors, by the same label rule; a
        # surviving engine joins the stop-request cleanup. (getattr: this
        # path is also exercised by tests on Windows, which has no SIGKILL.)
        sigkill = getattr(signal, "SIGKILL", signal.SIGTERM)
        for pid, label in _scan_posix_instances(protected_pids, proc_root):
            try:
                os.kill(pid, sigkill)
            except OSError:
                continue
            if label == "engine" and pid not in engine_pids:
                engine_pids.append(pid)
            _log.info("[Startup] Sent SIGKILL to PID %d", pid)
        _log.info(
            "[Startup] Terminated %d old instance(s)", killed
        )
    else:
        _log.info("[Startup] No old GUI or engine instances found")

    cleanup_message = shutdown_flag.cleanup_after_singleton_kill(flag_path, engine_pids)
    if cleanup_message:
        _log.warning("[Startup] %s", cleanup_message)


# ---------------------------------------------------------------------------
# Bundle self-check
# ---------------------------------------------------------------------------

#: Env var naming a file the self-check appends its report to.  Set by CI on
#: the Windows leg, where there is no console to read the report from.
_SELF_CHECK_REPORT_ENV: Final[str] = "XOP_SELF_CHECK_REPORT"


def _emit(message: str) -> None:
    """Report a self-check line to wherever this build can actually write.

    A ``--windowed`` PyInstaller build on Windows has no console subsystem, so
    ``sys.stdout`` and ``sys.stderr`` are both ``None`` and a bare ``print``
    raises.  The exit code is the contract precisely because of that -- but an
    exit code alone cannot say WHICH resource is missing, which makes a failure
    on that platform undiagnosable.  So when ``XOP_SELF_CHECK_REPORT`` names a
    file, every line is appended there as well.
    """
    stream = sys.stdout or sys.stderr
    if stream is not None:
        try:
            print(message, file=stream)
        except (OSError, ValueError):
            pass

    report = os.environ.get(_SELF_CHECK_REPORT_ENV)
    if report:
        try:
            with open(report, "a", encoding="utf-8") as handle:
                handle.write(message + "\n")
        except OSError:
            pass


def _run_self_check() -> int:
    """Verify the resources a frozen build must carry are actually present.

    Every check here covers something that lives outside the Python import
    graph, which is exactly what PyInstaller does not pick up on its own and
    what ``--help`` cannot detect: it returns through argparse long before any
    of this is touched.

    Returns 0 if everything resolved, 1 otherwise.  Exit code is the contract;
    the printed lines are a convenience where a console exists.
    """
    frozen = bool(getattr(sys, "frozen", False))
    checks: list[str] = []
    failures: list[str] = []

    def _fail(label: str, exc: BaseException) -> None:
        failures.append(f"{label}: {exc!r}")
        _emit(f"FAIL {label}: {exc!r}")
        # A bare repr cannot place a failure inside a frozen import chain --
        # the useful frame is usually several levels down in the package being
        # checked, and a missing transitive dependency names only itself.
        import traceback
        for line in traceback.format_exc().rstrip().splitlines():
            _emit(f"     | {line}")

    def _check(label: str, fn, *, optional_deps: bool = False) -> None:
        checks.append(label)
        try:
            fn()
        except ModuleNotFoundError as exc:
            # A source checkout without the optional warp wheels is a
            # legitimate state; the same gap inside a bundle is a defect.
            if optional_deps and not frozen:
                _emit(f"SKIP {label}: {exc.name} not installed (source checkout)")
                return
            _fail(label, exc)
        except Exception as exc:  # noqa: BLE001 -- report, never propagate
            _fail(label, exc)
        else:
            _emit(f"OK   {label}")

    # The 12 .clsp.hex puzzle reveals: drivers.py load_puzzle()s all of them at
    # module scope, so importing it is a complete test of --add-data for them.
    def _warp_drivers() -> None:
        import importlib
        importlib.import_module("gui.services.warp.drivers")

    # scripts/offer_sizing.py, loaded by file path rather than imported.
    def _offer_sizing() -> None:
        from gui.utils import load_offer_sizing
        load_offer_sizing()

    def _bundled(name: str):
        def _check_bundled() -> None:
            if not (bundle_dir() / name).is_file():
                raise FileNotFoundError(bundle_dir() / name)
        return _check_bundled

    # [OPTIONS] The options book imports chia_wallet_sdk (a native wheel)
    # only inside functions, and the Options page runs it in this process. A
    # bundle without it would show the page and fail at the first step, so
    # import it here, and build one option puzzle so the native module is
    # exercised, not just found.
    def _options_sdk() -> None:
        import importlib
        sdk = importlib.import_module("chia_wallet_sdk")
        importlib.import_module("gui.services.options.runner")
        sdk.Clvm()

    _emit(f"xop_trader_gui self-check (frozen={frozen}, bundle={bundle_dir()})")
    _check("warp puzzle reveals (gui.services.warp.drivers)", _warp_drivers,
           optional_deps=True)
    _check("options book (chia_wallet_sdk, gui.services.options.runner)", _options_sdk,
           optional_deps=True)
    _check("offer sizing calculator (scripts/offer_sizing.py)", _offer_sizing)
    _check(f"{_EXAMPLE_CONFIG_NAME}", _bundled(_EXAMPLE_CONFIG_NAME))
    _check(f"{_EXAMPLE_SECRETS_NAME}", _bundled(_EXAMPLE_SECRETS_NAME))
    # Never read at run time. They ride in the bundle because it carries
    # warp.green (MIT) and Chia (Apache-2.0) code whose notices have to travel
    # with every copy.
    _check("LICENSE", _bundled("LICENSE"))
    _check("THIRD_PARTY_NOTICES.md", _bundled("THIRD_PARTY_NOTICES.md"))

    if failures:
        _emit(f"self-check FAILED ({len(failures)} of {len(checks)})")
        return 1
    _emit("self-check passed")
    return 0


# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------

def _build_parser() -> argparse.ArgumentParser:
    """Construct the CLI argument parser.

    Returns
    -------
    argparse.ArgumentParser ready for ``parse_args()``.
    """
    parser = argparse.ArgumentParser(
        prog="xop_trader_gui",
        description="XOPTrader -- CHIA DEX Market-Maker Control Panel",
    )
    parser.add_argument(
        "--config",
        type=Path,
        default=None,
        metavar="PATH",
        help="Path to the YAML configuration file.",
    )
    parser.add_argument(
        "--db",
        type=Path,
        default=None,
        metavar="PATH",
        help="Path to the SQLite state database.",
    )
    parser.add_argument(
        "--prometheus-url",
        type=str,
        default=None,
        metavar="URL",
        help="Base URL of the Prometheus metrics endpoint.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        default=False,
        help="Launch in read-only mode (no orders placed).",
    )
    parser.add_argument(
        "--self-check",
        action="store_true",
        default=False,
        help=(
            "Verify that bundled resources (warp puzzle reveals, offer-sizing "
            "calculator, example configs) resolved, then exit 0 or 1 without "
            "starting the GUI."
        ),
    )
    parser.add_argument(
        "--font-size",
        type=int,
        default=0,
        metavar="DELTA",
        help=(
            "Font-size offset for accessibility.  "
            "+2 enlarges all text by 2 pt; -1 shrinks by 1 pt."
        ),
    )
    return parser


# ---------------------------------------------------------------------------
# Signal handling
# ---------------------------------------------------------------------------

def _install_signal_handlers(app: XOPTraderApp) -> None:
    """Register POSIX signal handlers for graceful shutdown.

    SIGINT (Ctrl-C) and SIGTERM cause the event loop to quit
    cleanly so that destructors and ``aboutToQuit`` slots run.

    Parameters
    ----------
    app:
        The running QApplication instance.
    """
    def _shutdown_handler(signum: int, _frame: object) -> None:
        """Receive a termination signal and request a clean exit."""
        sig_name = signal.Signals(signum).name
        sys.stderr.write(
            f"[XOPTrader] Received {sig_name} -- shutting down.\n"
        )
        # [S74] Qt 6's quit() closes every window first, and the main window's
        # closeEvent asks what the engine stop does with the resting offers.
        # Nobody sent this signal from that window: mark the quit BEFORE it
        # starts so no modal prompt can block it, and the engine's own
        # engine.shutdown_offers decides.
        stop_offers.mark_noninteractive_quit(sig_name)
        app.quit()

    # SIGINT / SIGTERM are available on all POSIX platforms.
    signal.signal(signal.SIGINT, _shutdown_handler)
    signal.signal(signal.SIGTERM, _shutdown_handler)

    # [S74] An OS session end (log-off, shutdown, restart): same rule. Qt
    # emits commitDataRequest while the session manager waits on this process,
    # then aboutToQuit; a prompt there would hold up the whole log-off until
    # Windows kills the GUI and the engine with it.
    app.commitDataRequest.connect(_on_session_ending)


def _on_session_ending(*_args: object) -> None:
    """[S74] The OS session is ending: nobody will answer a stop prompt."""
    stop_offers.mark_noninteractive_quit("OS session end")


# ---------------------------------------------------------------------------
# First-run configuration bootstrap
# ---------------------------------------------------------------------------

_DEFAULT_CONFIG_NAME: Final[str] = "config.yaml"
_EXAMPLE_CONFIG_NAME: Final[str] = "config.example.yaml"
_DEFAULT_SECRETS_NAME: Final[str] = "secrets.yaml"
_EXAMPLE_SECRETS_NAME: Final[str] = "secrets.example.yaml"


def _bootstrap_config(config_path: Optional[Path]) -> None:
    """Copy ``config.example.yaml`` → ``config.yaml`` on first run.

    When *config_path* is *None* or points to a non-existent file, this
    function searches for ``config.example.yaml`` in the same directory
    (or the current working directory) and copies it to the target so
    that the GUI can start with a sensible template on first launch.

    The copy is silent; a log message records what happened.  No error
    is raised if neither the target nor the example can be found; the
    service layer handles the missing-file case gracefully.

    Parameters
    ----------
    config_path:
        The path supplied via ``--config``, or *None* for the default.
    """
    target = (
        Path(config_path).resolve() if config_path else default_config_path()
    )
    if target.is_file():
        return

    # Candidate locations for the example config.
    #
    # These used to be derived from Path(__file__).parent, which under a
    # one-file build resolves inside _MEIPASS -- making the "project"
    # candidate the *system temp directory*, i.e. a location any local user
    # can write.  A planted /tmp/config.example.yaml would then have been
    # copied in as the operator's config on first run.  bundle_dir() and
    # install_dir() resolve correctly frozen and unfrozen, and no candidate
    # is a shared temp root.
    candidates = [
        target.parent / _EXAMPLE_CONFIG_NAME,
        Path.cwd() / _EXAMPLE_CONFIG_NAME,
        install_dir() / _EXAMPLE_CONFIG_NAME,
        bundle_dir() / _EXAMPLE_CONFIG_NAME,
    ]
    for example in candidates:
        if example.is_file():
            # Ensure the destination directory exists when --config points
            # to a path whose parent has not been created yet.
            try:
                target.parent.mkdir(parents=True, exist_ok=True)
            except OSError as exc:
                _log.warning(
                    "Could not create config directory %s: %s",
                    target.parent,
                    exc,
                )
                return

            try:
                # Use copyfile (content only, no metadata) because the
                # destination will contain credentials.
                shutil.copyfile(example, target)
            except OSError as exc:
                _log.warning("Could not copy example config: %s", exc)
                return

            _log.info(
                "First-run bootstrap: copied %s → %s. "
                "Open Settings to review your credentials.",
                example,
                target,
            )

            # Apply restrictive permissions separately so a chmod failure
            # never obscures a successful copy.
            try:
                os.chmod(target, 0o600)
            except NotImplementedError:
                # Windows does not support POSIX chmod; skip silently.
                pass
            except OSError as exc:
                _log.warning(
                    "Could not set permissions on config file %s: %s",
                    target,
                    exc,
                )
            return


def _bootstrap_config_info(config_path: Optional[Path]) -> tuple[Path, bool]:
    """Bootstrap config and report whether a first-run copy happened.

    Returns
    -------
    tuple[Path, bool]
        ``(resolved_config_path, created_from_template)``
    """
    target = (
        Path(config_path).resolve() if config_path else default_config_path()
    )
    existed_before = target.is_file()

    # Migration from the v0.9.0/0.9.1 installed layout: if a previous run
    # was launched elevated (the installer's post-install checkbox), it
    # bootstrapped config.yaml/secrets.yaml straight into Program Files.
    # Adopt that real, possibly operator-edited state into the writable
    # home rather than starting them over from the examples.
    if not existed_before and getattr(sys, "frozen", False):
        legacy_dir = install_dir()
        if legacy_dir != target.parent:
            for name in (_DEFAULT_CONFIG_NAME, _DEFAULT_SECRETS_NAME):
                legacy = legacy_dir / name
                dest = target.parent / name
                if legacy.is_file() and not dest.is_file():
                    try:
                        dest.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copyfile(legacy, dest)
                        _log.info("Migrated %s -> %s", legacy, dest)
                    except OSError as exc:
                        _log.warning(
                            "Could not migrate %s: %s", legacy, exc
                        )

    _bootstrap_config(config_path)
    created = (not existed_before) and target.is_file()

    # Also bootstrap secrets.yaml from secrets.example.yaml if it doesn't exist.
    secrets_target = target.parent / _DEFAULT_SECRETS_NAME
    if not secrets_target.is_file():
        # Same reasoning as _bootstrap_config: the old third candidate was the
        # system temp root under a frozen build, and this one writes a file the
        # operator is told to put credentials in.
        for candidate_dir in [target.parent, Path.cwd(), install_dir(), bundle_dir()]:
            example = candidate_dir / _EXAMPLE_SECRETS_NAME
            if example.is_file():
                try:
                    shutil.copyfile(example, secrets_target)
                    os.chmod(secrets_target, 0o600)
                except (OSError, NotImplementedError):
                    pass
                _log.info("First-run: copied %s → %s", example, secrets_target)
                break

    return target, created


# ---------------------------------------------------------------------------
# Chia auto-detection
# ---------------------------------------------------------------------------

def _detect_chia_root() -> Optional[Path]:
    """Return the Chia mainnet root directory if it can be found on this machine.

    Checks the standard ``~/.chia/mainnet`` location; returns *None* if
    the SSL directory is absent (Chia not installed / different root).
    """
    candidate = Path.home() / ".chia" / "mainnet"
    if (candidate / "config" / "ssl").is_dir():
        return candidate
    return None


def _detect_chia_rpc_ports(chia_root: Path) -> dict[str, int]:
    """Read full_node and wallet RPC ports from the Chia config file.

    Falls back to XOPTrader defaults (8555 / 9256) if the Chia config
    cannot be read or parsed.

    Parameters
    ----------
    chia_root:
        The Chia mainnet root returned by :func:`_detect_chia_root`.

    Returns
    -------
    dict with keys ``full_node_port`` and ``wallet_port``.
    """
    defaults = {"full_node_port": 8555, "wallet_port": 9256}
    chia_cfg_path = chia_root / "config" / "config.yaml"
    if not chia_cfg_path.is_file():
        return defaults
    try:
        import yaml  # noqa: WPS433

        with open(chia_cfg_path, "r", encoding="utf-8") as fh:
            chia_cfg = yaml.safe_load(fh) or {}
        ports = {}
        fn = chia_cfg.get("full_node", {})
        if isinstance(fn.get("rpc_port"), int):
            ports["full_node_port"] = fn["rpc_port"]
        wlt = chia_cfg.get("wallet", {})
        if isinstance(wlt.get("rpc_port"), int):
            ports["wallet_port"] = wlt["rpc_port"]
        return {**defaults, **ports}
    except Exception:  # pragma: no cover
        return defaults


def _detect_wallet_fingerprint(chia_root: Optional[Path] = None) -> Optional[int]:
    """Return the first wallet fingerprint reported by ``chia keys show``
    or discovered from the local Chia wallet database.

    Runs ``chia`` from PATH with a 5-second timeout. If ``chia`` is not in PATH
    or returns no keys, checks ``last_used_fingerprint`` or wallet DB filenames
    under ``chia_root``. Returns *None* on any error.
    """
    try:
        result = subprocess.run(
            ["chia", "keys", "show"],
            capture_output=True,
            text=True,
            timeout=5,
            **no_window(),
        )
        for line in result.stdout.splitlines():
            if "Fingerprint" in line:
                parts = line.split(":", 1)
                if len(parts) == 2 and parts[1].strip().isdigit():
                    return int(parts[1].strip())
    except Exception:
        pass

    root = chia_root or _detect_chia_root()
    if root:
        wallet_db_dir = root / "wallet" / "db"
        if wallet_db_dir.is_dir():
            fp_file = wallet_db_dir / "last_used_fingerprint"
            if fp_file.is_file():
                try:
                    content = fp_file.read_text(encoding="utf-8").strip()
                    if content.isdigit():
                        return int(content)
                except Exception:
                    pass
            import re
            for f in wallet_db_dir.glob("blockchain_wallet_v2_*_*.sqlite"):
                match = re.search(r"_(\d+)\.sqlite$", f.name)
                if match:
                    return int(match.group(1))

    return None


def _patch_chia_auto_detect(config_path: Path) -> bool:
    """Overwrite placeholder Chia connection values with auto-detected ones.

    Reads *config_path*, replaces ``wallet_fingerprint``, SSL cert/key
    paths, and ``verify_ssl`` with values discovered from the local
    Chia installation, then writes the file back.  Only patches fields
    that still hold their template placeholder values so that any
    manually-set values are left untouched.

    Parameters
    ----------
    config_path:
        Path to the YAML config file that was just bootstrapped.

    Returns
    -------
    bool
        *True* if at least one value was patched; *False* otherwise
        (Chia not found or all fields already customised).
    """
    try:
        import yaml  # noqa: WPS433
    except ImportError:
        _log.warning("PyYAML not available — skipping Chia auto-detect.")
        return False

    chia_root = _detect_chia_root()
    try:
        fingerprint = _detect_wallet_fingerprint(chia_root)
    except TypeError:
        fingerprint = _detect_wallet_fingerprint()

    if chia_root is None and fingerprint is None:
        return False

    from gui.services.config_split import load_merged, split_and_save  # noqa: WPS433

    try:
        data = load_merged(config_path)
    except OSError as exc:
        _log.warning("Could not read config for auto-patching: %s", exc)
        return False

    chia_section = data.get("chia", {})
    patched = False
    ssl = chia_root / "config" / "ssl" if chia_root else None

    # Placeholders in BOTH template files count. config.example.yaml
    # historically used 1234567890, but wallet_fingerprint is a secrets key
    # and secrets.example.yaml ships 0 -- which wins the merge, so on every
    # fresh install the merged view showed 0, the `== 1234567890` check
    # never fired, and the engine then refused to start with
    # "wallet_fingerprint must not be 0" DESPITE a successful detection.
    _PLACEHOLDER_FINGERPRINTS = {None, 0, 1234567890}

    # --- wallet fingerprint ---
    fingerprint_patched = False
    if (
        fingerprint is not None
        and chia_section.get("wallet_fingerprint") in _PLACEHOLDER_FINGERPRINTS
    ):
        chia_section["wallet_fingerprint"] = fingerprint
        patched = True
        fingerprint_patched = True

    # --- RPC ports (read from Chia's own config.yaml) ---
    if chia_root is not None:
        detected_ports = _detect_chia_rpc_ports(chia_root)
        for port_key, port_val in detected_ports.items():
            # Only overwrite if the current value matches the template default.
            template_defaults = {"full_node_port": 8555, "wallet_port": 9256}
            if chia_section.get(port_key) == template_defaults.get(port_key):
                chia_section[port_key] = port_val
                if port_val != template_defaults.get(port_key):
                    patched = True  # Only flag as patched if value actually changed.

    if ssl is not None:
        # Map config key → relative path under the ssl directory.
        cert_map = {
            "ssl_cert_path":    ssl / "full_node" / "private_full_node.crt",
            "ssl_key_path":     ssl / "full_node" / "private_full_node.key",
            "wallet_cert_path": ssl / "wallet"    / "private_wallet.crt",
            "wallet_key_path":  ssl / "wallet"    / "private_wallet.key",
            "ca_cert_path":     ssl / "ca"         / "chia_ca.crt",
        }
        for key, resolved in cert_map.items():
            # Only replace tilde-style placeholder paths from the template.
            existing = str(chia_section.get(key, ""))
            if existing.startswith("~") and resolved.is_file():
                # Store as forward-slash string for cross-platform YAML.
                chia_section[key] = resolved.as_posix()
                patched = True

        # Localhost connections cannot pass standard SSL verification:
        # Chia's RPC certificate comes from a private CA and is issued to
        # "Chia", not "localhost", so peer verification fails with CURL
        # error 60 and the engine never reads the wallet.
        #
        # This used to only fill the key in when ABSENT, which meant a
        # fresh install -- whose config.example.yaml shipped
        # `verify_ssl: true` -- was never corrected, and every new machine
        # failed to reach its wallet (observed in the field 2026-08-13).
        # We now also flip the TEMPLATE DEFAULT of true, but still never
        # touch a value the operator changed away from the template, and
        # never weaken verification for a remote host.
        host = str(chia_section.get("full_node_host", "localhost"))
        if host in ("localhost", "127.0.0.1", "::1"):
            current = chia_section.get("verify_ssl")
            if current is None or current is True:
                chia_section["verify_ssl"] = False
                patched = True

    if not patched:
        return False

    data["chia"] = chia_section
    try:
        split_and_save(config_path, data)
    except (OSError, ValueError) as exc:
        _log.warning("Could not write auto-patched config: %s", exc)
        return False

    # Report what was WRITTEN, not merely detected: the old message printed
    # the detected fingerprint even when the patch was skipped, which made
    # the fingerprint-never-patched bug read as a success in the log.
    _log.info(
        "Auto-detected Chia settings written to %s (root=%s, fingerprint=%s).",
        config_path,
        chia_root,
        fingerprint if fingerprint_patched else "unchanged",
    )
    return True


# ---------------------------------------------------------------------------
# Service bootstrap
# ---------------------------------------------------------------------------

def _start_services(
    app: XOPTraderApp,
    config_path: Optional[Path],
    db_path: Optional[Path],
    prometheus_url: Optional[str],
    dry_run: bool,
) -> EngineBridge:
    """Create and initialise the EngineBridge service layer.

    The bridge owns ``ConfigService``, ``MetricsService``, and
    ``DatabaseService`` and runs their startup sequence (config load ->
    metrics connect -> DB open).

    Parameters
    ----------
    app:
        The running QApplication (used as the bridge's Qt parent so
        it is destroyed when the application exits).
    config_path:
        YAML configuration file, or *None* for built-in defaults.
    db_path:
        SQLite database file, or *None* to skip persistence.
    prometheus_url:
        Prometheus scrape endpoint, or *None* to disable metrics.
    dry_run:
        When *True*, the engine will not submit live orders.

    Returns
    -------
    EngineBridge
        The fully initialised bridge instance.
    """
    bridge = EngineBridge(
        config_path=config_path,
        db_path=db_path,
        metrics_url=prometheus_url,
        parent=app,
    )

    # Register graceful shutdown when the application is about to quit.
    app.aboutToQuit.connect(bridge.shutdown)

    # Run the startup sequence (config -> metrics -> DB -> ready).
    try:
        bridge.initialise()
    except Exception:
        _log.exception("Service layer initialisation failed.")
        from PySide6.QtWidgets import QMessageBox  # noqa: WPS433

        QMessageBox.critical(
            None,
            "XOPTrader — Startup Error",
            "Failed to initialise backend services.\n"
            "Check the log output for details.",
        )
        sys.exit(1)

    _log.info("Service layer initialised (dry_run=%s).", dry_run)
    return bridge


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------

def main() -> None:
    """Parse arguments, create the application, and enter the event loop."""
    args = _build_parser().parse_args()

    # Before anything with a side effect -- no logging setup, no killing of
    # other instances, no config bootstrap.  A build verification must not
    # touch the machine it runs on.
    if args.self_check:
        raise SystemExit(_run_self_check())

    # Configure basic logging early so _kill_old_instances can log.
    # When launched via pythonw.exe stderr is discarded, so also attach a
    # rotating file handler under logs/ so INFO/DEBUG messages remain
    # accessible for post-hoc diagnostics.
    logging.basicConfig(
        level=logging.INFO,
        format="[%(asctime)s] [%(levelname)s] %(message)s",
    )
    try:
        from logging.handlers import RotatingFileHandler
        # user_data_dir(), not install_dir(): an installed copy lives in
        # Program Files, where a non-elevated process cannot create logs/ --
        # the handler then silently failed and post-hoc diagnostics (exactly
        # what an installed user needs) were lost. Dev resolves to the repo
        # root as before.
        logs_dir = user_data_dir() / "logs"
        logs_dir.mkdir(parents=True, exist_ok=True)
        _fh = RotatingFileHandler(
            logs_dir / "gui.log",
            maxBytes=2_000_000,
            backupCount=3,
            encoding="utf-8",
        )
        _fh.setLevel(logging.INFO)
        _fh.setFormatter(
            logging.Formatter("[%(asctime)s] [%(levelname)s] [%(name)s] %(message)s")
        )
        logging.getLogger().addHandler(_fh)
    except Exception:
        pass

    # [shutdown-flag-race] Where this launch's shutdown.flag lives, resolved
    # read-only BEFORE the kill: the singleton needs it to let a stop that is
    # already under way finish, and to remove a request whose engine it
    # terminates.
    stop_flag = _resolve_startup_stop_flag(args.config, args.db)
    # Enforce singleton: kill any old GUI and engine processes.
    _kill_old_instances(stop_flag, dry_run=args.dry_run)

    # Build the Qt application with the user's font-size preference.
    app = XOPTraderApp(
        argv=sys.argv,
        font_size_delta=args.font_size,
    )

    # Register OS signal handlers for orderly shutdown.
    _install_signal_handlers(app)

    # On first run, copy config.example.yaml → config.yaml so the GUI
    # can launch with a template the user can edit via the Settings panel.
    cfg_path, first_run_bootstrap = _bootstrap_config_info(args.config)

    # If a fresh config was just created, auto-fill Chia cert paths and
    # wallet fingerprint from the local Chia installation.
    chia_auto_patched = False
    if first_run_bootstrap:
        chia_auto_patched = _patch_chia_auto_detect(cfg_path)

    # Import MainWindow here (not at module level) to keep the import
    # graph acyclic and to defer heavy widget instantiation until
    # the QApplication exists.
    from gui.widgets.main_window import MainWindow  # noqa: WPS433

    window = MainWindow(dry_run=args.dry_run)

    # Wire up background services (config, metrics, database).
    # cfg_path, not args.config: the bootstrap above resolved the real
    # location (frozen builds: the per-user data dir). Passing the raw
    # argument made the service layer re-derive its own default against
    # the CWD -- a split brain the two paths only got away with in dev,
    # where both mean the repo root.
    bridge = _start_services(
        app=app,
        config_path=cfg_path,
        db_path=args.db,
        prometheus_url=args.prometheus_url,
        dry_run=args.dry_run,
    )

    # Inject the bridge and wire all service signals to child widgets.
    window.set_bridge(bridge)

    if first_run_bootstrap:
        # On first run, open the Settings page and show the setup wizard
        # so users can review auto-detected values and enter credentials
        # (e.g. Telegram) that cannot be discovered automatically.
        from gui.widgets.setup_wizard import FirstRunSetupDialog  # noqa: WPS433

        if hasattr(window, "open_settings_page"):
            window.open_settings_page()

        wizard = FirstRunSetupDialog(
            config_path=cfg_path,
            chia_detected=chia_auto_patched,
            parent=window,
        )
        wizard.exec()

    # Show the main window and hand control to the Qt event loop.
    window.show()
    sys.exit(app.exec())


if __name__ == "__main__":
    main()
