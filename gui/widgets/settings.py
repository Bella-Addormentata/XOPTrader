"""Comprehensive settings/configuration panel for XOPTrader.

Provides a tabbed interface for editing every section of the
``config.yaml`` file used by the market-making engine, plus
GUI-only appearance preferences persisted via ``QSettings``.

Layout
------
::

    QVBoxLayout
      +-- Header: "Settings" title + Save / Reset / Apply buttons
      +-- QTabWidget
      |     +-- Connection
      |     +-- Trading Pairs
      |     +-- Strategy
      |     +-- Risk Management
      |     +-- Monitoring
      |     +-- Fees
      |     +-- Arbitrage
      |     +-- Depeg & Aging
      |     +-- CoinGecko
      |     +-- Appearance
      |     +-- Advanced
      +-- Status line: config path + last-saved timestamp

Key behaviours
--------------
- ``load_config(path)`` populates every widget from YAML.
- ``save_config(path)`` serialises back to YAML.
- Dirty tracking: unsaved changes enable *Save* and show ``*`` on
  modified tab titles.
- Validation on save: red borders on invalid fields with tooltip
  explanations.
- ``config_changed(dict)`` emitted on any edit.
- ``config_saved(str)``  emitted after a successful write.

Compliant with:
    - ISO/IEC 5055  (bounded resource usage, no unreachable code)
    - ISO/IEC 25000 (usability: tooltips, keyboard navigation)
    - ISO/IEC 27001 (no secrets logged, password echo mode)
"""

from __future__ import annotations

import copy
import datetime
import logging
import math
import re
from pathlib import Path
from typing import Any, Final, Optional

import yaml
from PySide6.QtCore import QObject, QSettings, Qt, QThread, QTimer, Signal, Slot
from PySide6.QtGui import (
    QColor,
    QFont,
    QFontDatabase,
    QSyntaxHighlighter,
    QTextCharFormat,
)
from PySide6.QtWidgets import (
    QCheckBox,
    QComboBox,
    QDialog,
    QDialogButtonBox,
    QDoubleSpinBox,
    QFileDialog,
    QFormLayout,
    QGroupBox,
    QHBoxLayout,
    QHeaderView,
    QLabel,
    QLineEdit,
    QMessageBox,
    QPlainTextEdit,
    QProgressBar,
    QPushButton,
    QScrollArea,
    QSpinBox,
    QTableWidget,
    QTableWidgetItem,
    QVBoxLayout,
    QWidget,
)

from gui.ratio_targets import (
    RATIO_TARGETS_KEY,
    WALLET_OWNED_STRATEGY_KEYS,
    RatioRow,
    describe_ratio_target_changes,
    describe_ratio_target_conflicts,
    format_ratio_pct,
    legacy_ratio_mirrors,
    merge_ratio_targets,
    ratio_targets_from,
    valid_ratio,
)
from gui import stop_offers
from gui.theme import COLORS, HitTargetCheckBox, fit_row_height
from gui.widgets.options_settings import OptionsSettingsSection
from gui.widgets.sub_tabs import SubTabPages

log = logging.getLogger(__name__)


def load_startup_states() -> tuple[str, str]:
    """(dexie, permuto) startup requests from QSettings.

    dexie: "adopt" | "on" | "off"; permuto: "off" | "on". Unknown or unset
    values fall back to the safe defaults -- adopt for dexie (the switch
    mirrors what the engine is really doing) and off for Permuto.
    """
    settings = QSettings("XOP", "XOPTrader")
    settings.beginGroup("startup")
    dexie = str(settings.value("dexie", "adopt")).lower()
    permuto = str(settings.value("permuto", "off")).lower()
    settings.endGroup()
    if dexie not in ("adopt", "on", "off"):
        dexie = "adopt"
    if permuto not in ("off", "on"):
        permuto = "off"
    return dexie, permuto


def load_permuto_enabled() -> bool:
    """Whether the Permuto market-maker subsystem exists in this GUI at all.

    The master switch behind Settings > Advanced. False means the venue is
    not merely idle but ABSENT: no toolbar switch, no sidebar entry, no page,
    no startup auto-arm, and -- the part that is invisible and therefore the
    part that matters -- no identity read and no venue traffic. Every one of
    those runs today whether or not the operator ever arms Permuto.

    Defaults to FALSE -- opt in, exactly as ``load_startup_states`` has
    always defaulted Permuto to "off". An installation that has never been
    told it wants this venue should not be reading a BLS key off disk on
    every bridge tick for it: that cost is paid whether or not anybody ever
    arms the switch, and it is invisible, which is why it went unnoticed.

    NOTE THIS IS NOT A CLAIM THAT THE VENUE IS FINISHED. Permuto is under
    active development, and an operator who wants it ticks one box and
    restarts -- with the Startup tab's own "Permuto at startup" and curfew
    preferences waiting exactly as they left them. The default governs the
    machine that has expressed no preference, not the one that has.

    This is the one default in the file deliberately NOT chosen as "the
    software you had yesterday". Everything it turns off is either inert
    (a page nobody opens) or invisible (a secrets read on a tick), and the
    one thing that is neither -- a live quoting session -- cannot exist at
    the moment this is read, because it is read before anything is built.

    Read from the store rather than a cached value, for the same reason
    ``load_curfew_enabled`` does: the GUI is armed long after the settings
    page wrote, and a stale read is the opposite of what was just chosen.
    """
    settings = QSettings("XOP", "XOPTrader")
    settings.sync()
    settings.beginGroup("permuto")
    raw = settings.value("enabled", False)
    settings.endGroup()
    if isinstance(raw, bool):
        return raw
    return str(raw).strip().lower() in ("true", "1", "on", "yes")


def load_curfew_enabled() -> bool:
    """Whether the Permuto overnight inventory curfew is armed.

    Defaults to TRUE: the curfew is a protection, and a setting nobody has
    touched yet must not silently leave the book exposed through a close.
    """
    settings = QSettings("XOP", "XOPTrader")
    # [review] Read from the store, not from whatever this process cached
    # when it first touched QSettings: the session is armed long after the
    # settings page wrote, and a stale read would arm the opposite of what
    # the operator just chose.
    settings.sync()
    settings.beginGroup("permuto")
    raw = settings.value("curfew_enabled", True)
    settings.endGroup()
    if isinstance(raw, bool):
        return raw
    return str(raw).strip().lower() not in ("false", "0", "off", "no")


def load_options_switch_visible() -> bool:
    """Whether the toolbar shows the options book's OPTIONS switch.

    Defaults to TRUE, the opposite of Permuto's master switch, because this
    hides one control and nothing else: the Options page, its Off / Rehearse
    / Live buttons and a book already running are untouched either way, and
    showing the switch costs nothing (it reads the page's snapshot). Only an
    explicit "off" hides it; anything unreadable shows it, the default.
    """
    settings = QSettings("XOP", "XOPTrader")
    settings.sync()
    settings.beginGroup("options")
    raw = settings.value("toolbar_switch", True)
    settings.endGroup()
    if isinstance(raw, bool):
        return raw
    return str(raw).strip().lower() not in ("false", "0", "off", "no")


def load_circuit_enabled() -> bool:
    """Whether the read-only Circuit DAO page is switched on (Settings > Subsystems).

    Defaults to TRUE, for now: the page only reads, and it asks Circuit's
    public API only while it is open, so showing it costs nothing until
    someone opens it. Only an explicit "off" hides it; anything unreadable
    shows it, the default.
    """
    settings = QSettings("XOP", "XOPTrader")
    settings.sync()
    settings.beginGroup("circuit")
    raw = settings.value("enabled", True)
    settings.endGroup()
    if isinstance(raw, bool):
        return raw
    return str(raw).strip().lower() not in ("false", "0", "off", "no")


# yaml-cpp's bool spellings (YAML::convert<bool>): what the engine accepts.
_YAML_TRUE: Final[frozenset[str]] = frozenset({"true", "yes", "on", "y"})
_YAML_FALSE: Final[frozenset[str]] = frozenset({"false", "no", "off", "n"})


def _pair_flag(pair: dict, key: str, default: bool) -> bool:
    """A pair's boolean setting as the ENGINE reads it.

    The C++ loader skips an absent or null key (``peg_guard:`` or
    ``peg_guard: null``) and keeps the default, and reads a quoted
    ``"false"`` as false.  ``bool()`` gets both wrong -- ``bool(None)`` is
    False and ``bool("false")`` is True -- so a checkbox seeded with it
    could show the opposite of the running setting, and saving would then
    write that opposite back: unticking a default-on peg guard, or
    ticking Revive.  Anything else unreadable keeps the default.
    """
    value = pair.get(key)
    if isinstance(value, bool):
        return value
    if isinstance(value, str):
        spelled = value.strip().lower()
        if spelled in _YAML_TRUE:
            return True
        if spelled in _YAML_FALSE:
            return False
    return default


# ---------------------------------------------------------------------------
# Theme colour shorthand
# ---------------------------------------------------------------------------
_C = COLORS

# QSS fragment applied to input fields that fail validation.
_INVALID_BORDER: Final[str] = f"border: 2px solid {_C.LOSS_RED};"
# QSS fragment that clears the error state.
_VALID_BORDER: Final[str] = f"border: 1px solid {_C.BORDER};"

# Default config.yaml file name when none is provided.
_DEFAULT_CONFIG_FILENAME: Final[str] = "config.yaml"

#: [MILLIETH-TOPUP 2026-10-24] wmilliETH.b's CAT id -- the gas float the ETH
#: top-up unwraps, and the strategy.asset_reserve_units key this page edits.
#: Pinned in gui/services/warp/constants.py; a test keeps the two equal.
_WMILLIETH_ASSET_ID: Final[str] = (
    "f322a205c034fe28681829fa5a2e483ac421f0952eb1292945c8db06e0a471a6"
)

# [RATIO-SOT] Item-data roles on the Ratio Target cell (pairs column 4).  The
# NAME cell's UserRole holds the stashed pair dict; these ride on a different
# item and are offset from UserRole anyway, so the two can never be confused.
#: The pair name the row was populated under ("" for a pair added in the UI).
_RATIO_SOURCE_ROLE: Final[int] = int(Qt.ItemDataRole.UserRole) + 1
#: The exact fraction the cell was populated with (None for blank).
_RATIO_SHOWN_ROLE: Final[int] = int(Qt.ItemDataRole.UserRole) + 2
#: The exact fraction the page last knew to be on disk for the row.
_RATIO_BASELINE_ROLE: Final[int] = int(Qt.ItemDataRole.UserRole) + 3

# Tooltip for the read-only "Suggested (%)" pairs-table column.
_SUGGESTED_TOOLTIP_BASE: Final[str] = (
    "Flow-keyed advisory suggestion: the base asset's share of pair value "
    "at the IDEAL holdings implied by ~15% market participation "
    "(offer-sizing calculator).  7-day dexie/trade_log window; re-computed "
    "each time Settings opens.  Advisory only -- never written to config."
)

# ===================================================================
# Background worker: flow-keyed suggested ratio targets
# ===================================================================

class _SuggestedTargetsWorker(QObject):
    """Computes the advisory per-pair suggested ratio targets off the UI
    thread (dexie HTTP fetch + read-only SQLite reads), following the
    database_service worker pattern: a QObject moved to a QThread whose
    results come back via queued signals.  Never blocks the event loop.
    """

    ready = Signal(dict)   # {pair_name: {"ratio", "artifact", "reason"}}
    failed = Signal(str)

    def __init__(self, config_path: Optional[str],
                 db_path: Optional[str] = None) -> None:
        super().__init__()
        # config_path alone was not enough: the database default is also
        # derived from offer_sizing's __file__, which lives under _MEIPASS in
        # an installed build, so this failed with "database not found at
        # <_MEI temp dir>/data/xop_trader.db".
        self._config_path = config_path
        self._db_path = db_path

    @Slot()
    def run(self) -> None:
        try:
            from gui.utils import load_offer_sizing  # noqa: WPS433

            sizing = load_offer_sizing()
            result = sizing.compute_suggested_targets(
                config_path=self._config_path,
                db_path=self._db_path,
            )
            self.ready.emit(dict(result.get("pairs", {})))
        except Exception as exc:  # fail soft -> "n/a" in the table
            self.failed.emit(str(exc))


# ===================================================================
# Background worker: Wallet Link connection tests
# ===================================================================

class _WalletProbeWorker(QObject):
    """Runs one read-only wallet RPC probe off the UI thread.

    Same pattern as ``_SuggestedTargetsWorker``: moved to a QThread, the
    result comes back through a queued signal.  A probe is up to three
    RPC calls with a 5 s timeout each, far too long for the event loop.
    """

    done = Signal(str, bool, str)   # target ("chia" | "sage"), ok, summary

    def __init__(self, target: str, params: dict[str, Any]) -> None:
        super().__init__()
        self._target = target
        self._params = params

    @Slot()
    def run(self) -> None:
        try:
            from gui.services import wallet_link  # noqa: WPS433

            probe = (
                wallet_link.probe_sage if self._target == "sage"
                else wallet_link.probe_chia_wallet
            )
            result = probe(**self._params)
            self.done.emit(self._target, result.ok, result.summary)
        except Exception as exc:  # noqa: BLE001 -- report, never crash
            self.done.emit(self._target, False, f"Test failed: {exc}")


# ===================================================================
# YAML syntax highlighter for the Advanced tab raw editor
# ===================================================================

class _YamlHighlighter(QSyntaxHighlighter):
    """Minimal YAML syntax highlighter for QPlainTextEdit.

    Highlights keys, string values, comments, and numeric literals
    using the CHIA colour palette.
    """

    def __init__(self, parent: Any = None) -> None:
        super().__init__(parent)

        # -- Key format (text before the first colon on a line) --
        self._key_fmt = QTextCharFormat()
        self._key_fmt.setForeground(QColor(_C.PRIMARY_GREEN))
        self._key_fmt.setFontWeight(QFont.Weight.Bold)

        # -- String values (single- or double-quoted) --
        self._str_fmt = QTextCharFormat()
        self._str_fmt.setForeground(QColor("#CE9178"))  # warm orange

        # -- Comments --
        self._comment_fmt = QTextCharFormat()
        self._comment_fmt.setForeground(QColor(_C.TEXT_SECONDARY))
        self._comment_fmt.setFontItalic(True)

        # -- Numeric literals --
        self._num_fmt = QTextCharFormat()
        self._num_fmt.setForeground(QColor("#B5CEA8"))  # soft green

        # -- Boolean / null --
        self._bool_fmt = QTextCharFormat()
        self._bool_fmt.setForeground(QColor(_C.INFO_BLUE))

        # Pre-compiled patterns (order matters -- first match wins).
        self._rules: list[tuple[re.Pattern[str], QTextCharFormat]] = [
            # Full-line and inline comments.
            (re.compile(r"#.*$"), self._comment_fmt),
            # YAML key (word characters before a colon).
            (re.compile(r"^\s*[\w_.-]+(?=\s*:)"), self._key_fmt),
            # Double-quoted strings.
            (re.compile(r'"[^"]*"'), self._str_fmt),
            # Single-quoted strings.
            (re.compile(r"'[^']*'"), self._str_fmt),
            # Booleans and null.
            (re.compile(r"\b(?:true|false|null|yes|no)\b", re.IGNORECASE), self._bool_fmt),
            # Numeric literals (int, float, negative).
            (re.compile(r"(?<![\"'\w])-?\d+(?:\.\d+)?(?![\"'\w])"), self._num_fmt),
        ]

    def highlightBlock(self, text: str) -> None:
        """Apply highlighting rules to a single block of text."""
        for pattern, fmt in self._rules:
            for match in pattern.finditer(text):
                start = match.start()
                length = match.end() - start
                self.setFormat(start, length, fmt)


# ===================================================================
# Add-Pair dialog
# ===================================================================

class _AddPairDialog(QDialog):
    """Modal dialog for adding a new trading pair.

    Collects pair name, base/quote asset IDs, and enabled flag.
    """

    def __init__(self, parent: Optional[QWidget] = None) -> None:
        super().__init__(parent)
        self.setWindowTitle("Add Trading Pair")
        self.setMinimumWidth(520)

        layout = QFormLayout(self)
        layout.setContentsMargins(20, 20, 20, 20)
        layout.setSpacing(14)

        # -- Name --
        self.name_edit = QLineEdit()
        self.name_edit.setPlaceholderText("e.g. XCH/wUSDC")
        layout.addRow("Pair Name:", self.name_edit)

        # -- Base asset ID --
        self.base_edit = QLineEdit()
        self.base_edit.setPlaceholderText("xch")
        self.base_edit.setText("xch")
        layout.addRow("Base Asset ID:", self.base_edit)

        # -- Quote asset ID --
        self.quote_edit = QLineEdit()
        self.quote_edit.setPlaceholderText("64-character hex CAT asset ID")
        layout.addRow("Quote Asset ID:", self.quote_edit)

        # -- Enabled --
        self.enabled_cb = QCheckBox("Enabled")
        self.enabled_cb.setChecked(True)
        layout.addRow("", self.enabled_cb)

        # -- Dialog buttons --
        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok
            | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.accepted.connect(self._validate_and_accept)
        buttons.rejected.connect(self.reject)
        layout.addRow(buttons)

    # -- internal -----------------------------------------------------------

    def _validate_and_accept(self) -> None:
        """Accept only when required fields are populated."""
        if not self.name_edit.text().strip():
            QMessageBox.warning(self, "Validation", "Pair name is required.")
            return
        if not self.quote_edit.text().strip():
            QMessageBox.warning(self, "Validation", "Quote asset ID is required.")
            return
        self.accept()

    # -- public API ---------------------------------------------------------

    def pair_data(self) -> dict[str, Any]:
        """Return the entered pair as a config-compatible dict."""
        return {
            "name": self.name_edit.text().strip(),
            "base_asset_id": self.base_edit.text().strip() or "xch",
            "quote_asset_id": self.quote_edit.text().strip(),
            "enabled": self.enabled_cb.isChecked(),
        }


# ===================================================================
# Main SettingsWidget
# ===================================================================

class SettingsWidget(QWidget):
    """Full-featured settings panel with categorised tabs.

    Parameters
    ----------
    parent : QWidget | None
        Parent widget.

    Signals
    -------
    config_changed(dict)
        Emitted whenever the user modifies any field.  The payload
        is the full configuration dict *before* writing to disk.
    config_saved(str)
        Emitted after ``save_config()`` succeeds.  Payload is the
        absolute path that was written.
    """

    # -- Qt signals ---------------------------------------------------------
    config_changed = Signal(dict)
    config_saved = Signal(str)
    # [PNL-DISPLAY 2026-08-02] Emitted when the user resets or clears the
    # P&L display baseline.  Payload is the UTC baseline string
    # ("YYYY-MM-DD HH:MM:SS"), or "" when the reset was cleared.
    pnl_baseline_changed = Signal(str)
    #: The Permuto master switch moved. Payload is the NEW state. MainWindow
    #: owns what that means -- stopping a live session, hiding the toolbar
    #: switch and the nav entry -- because this page knows nothing about
    #: either. Emitted only on a genuine operator change, never on load.
    permuto_enabled_changed = Signal(bool)
    #: [OPTIONS] The "Show the Options switch in the toolbar" box moved.
    #: Payload is the NEW state; MainWindow shows or hides the switch.
    options_switch_visible_changed = Signal(bool)
    #: [CIRCUIT] The "Show the Circuit DAO page" box moved. Payload is the
    #: NEW state; MainWindow shows or hides the page and its sidebar entry.
    circuit_enabled_changed = Signal(bool)
    #: [LIVECFG] The operator asked for an engine restart so the settings the
    #: running engine reported as restart-only take effect. MainWindow owns
    #: the stop prompt (keep or cancel the resting offers) and the restart.
    engine_restart_requested = Signal()
    #: [LIVECFG] Emitted after every successful save with the Appearance
    #: preferences (appearance_prefs()), so MainWindow applies them live.
    appearance_saved = Signal(dict)

    def __init__(self, parent: Optional[QWidget] = None) -> None:
        super().__init__(parent)

        # Internal state for dirty-tracking and reset.
        self._config_path: Optional[str] = None
        # Database location for the advisory calculator, supplied by
        # main_window; see _SuggestedTargetsWorker for why it cannot be
        # derived from the bundled module's own location.
        self._sizing_db_path: Optional[str] = None
        self._last_saved_time: Optional[str] = None
        self._clean_snapshot: dict[str, Any] = {}
        # [RATIO-SOT] Pair names the pairs table was last populated with, or
        # rebased to by a save.  A name in here that the table no longer
        # holds was removed or renamed away, so a save drops its ratio target.
        self._populated_ratio_pair_names: frozenset[str] = frozenset()
        # [S74] The engine.shutdown_offers policy the Risk tab's dropdown was
        # last populated with, or rebased to by a save; None when the key was
        # absent.  A save writes the key only when the dropdown differs.
        self._populated_shutdown_offers: Optional[str] = None
        # (pair name, repr(value)) of the retired ratio_target_override keys
        # load_config has already warned about: the warning is one-time.
        self._warned_legacy_ratio_mirrors: frozenset[tuple[str, str]] = (
            frozenset()
        )
        self._dirty: bool = False
        self._tab_dirty: dict[int, bool] = {}
        # [CONFIG-WATCH] The page's own values as it last read or saved the
        # file (a save tells the page's edits from them), and whether the file
        # changed outside the page while it had edits (Reset then reads it).
        self._form_baseline: dict[str, Any] = {}
        self._disk_changed_under_edits: bool = False

        # Mapping of tab index -> base (clean) title for dirty markers.
        self._tab_titles: dict[int, str] = {}

        # Registry of all input widgets keyed by config path for
        # validation and bulk operations.
        self._field_widgets: dict[str, QWidget] = {}

        # Flow-keyed suggested ratio targets (advisory, computed async).
        # {pair_name: {"ratio": float|None, "artifact": bool, "reason": str}}
        self._suggested_targets: Optional[dict[str, dict]] = None
        self._suggest_thread: Optional[QThread] = None
        # Wallet Link connection tests in flight, keyed "chia" / "sage".
        self._probe_threads: dict[str, QThread] = {}
        self._probe_workers: dict[str, QObject] = {}
        # Keep a Python reference to the worker while it runs: PySide6
        # would otherwise garbage-collect the unparented QObject before
        # the thread invokes it.
        self._suggest_worker: Optional[_SuggestedTargetsWorker] = None

        self._build_ui()

    # ===================================================================
    # UI construction
    # ===================================================================

    def _build_ui(self) -> None:
        """Assemble the top-level layout: header, tabs, status bar."""
        root = QVBoxLayout(self)
        root.setContentsMargins(8, 8, 8, 8)
        root.setSpacing(6)

        # -- Header row: title + action buttons --
        header = QHBoxLayout()
        title = QLabel("Settings")
        title.setStyleSheet(
            f"font-size: 22px; font-weight: bold; color: {_C.TEXT_PRIMARY};"
        )
        header.addWidget(title)
        header.addStretch(1)

        self._save_btn = QPushButton("Save")
        self._save_btn.setObjectName("primaryButton")
        self._save_btn.setEnabled(False)
        self._save_btn.setToolTip("Write current settings to config.yaml")
        self._save_btn.clicked.connect(self._on_save_clicked)

        self._reset_btn = QPushButton("Reset")
        self._reset_btn.setToolTip("Discard unsaved changes")
        self._reset_btn.setEnabled(False)
        self._reset_btn.clicked.connect(self._on_reset_clicked)

        self._apply_btn = QPushButton("Apply")
        self._apply_btn.setToolTip("Save and signal the engine to reload")
        self._apply_btn.setEnabled(False)
        self._apply_btn.clicked.connect(self._on_apply_clicked)

        self._load_btn = QPushButton("Load…")
        self._load_btn.setToolTip("Open an existing configuration file")
        self._load_btn.clicked.connect(self._on_load_clicked)

        for btn in (self._load_btn, self._save_btn, self._reset_btn, self._apply_btn):
            btn.setFixedHeight(36)
            btn.setMinimumWidth(80)
            header.addWidget(btn)

        root.addLayout(header)

        # -- Section switcher --
        #
        # A wrapping button bar, not QTabWidget. With eleven sections
        # QTabWidget stops fitting at ordinary window widths and scrolls the
        # overflow behind two small chevrons -- so Appearance and Advanced
        # were simply not on screen, with nothing to say they existed. It
        # also reflowed the whole bar every time a dirty marker appeared,
        # which could slide a tab out from under the pointer mid-click.
        # See gui/widgets/sub_tabs.py.
        self._tabs = SubTabPages()

        # Build each tab and register its title.
        tab_builders: list[tuple[str, callable]] = [
            ("Connection", self._build_connection_tab),       # 0
            ("Trading Pairs", self._build_pairs_tab),         # 1
            ("Strategy", self._build_strategy_tab),           # 2
            ("Risk Management", self._build_risk_tab),        # 3
            ("Monitoring", self._build_monitoring_tab),       # 4
            ("Fees & Reserves", self._build_fees_tab),        # 5
            ("Arbitrage", self._build_arbitrage_tab),         # 6
            ("Depeg & Aging", self._build_depeg_aging_tab),   # 7
            ("CoinGecko", self._build_coingecko_tab),         # 8
            ("Appearance", self._build_appearance_tab),       # 9
            ("Startup", self._build_startup_tab),             # 10
            ("Advanced", self._build_advanced_tab),           # 11
            ("Wallet Link", self._build_wallet_link_tab),     # 12
            ("Options", self._build_options_tab),             # 13
        ]
        for idx, (title_text, builder) in enumerate(tab_builders):
            widget = builder()
            
            # Wrap each tab in a scroll area to avoid sizing issues
            scroll = QScrollArea()
            scroll.setWidgetResizable(True)
            scroll.setWidget(widget)
            scroll.setStyleSheet("QScrollArea { border: none; background: transparent; }")
            
            self._tabs.add_page(title_text, scroll)
            self._tab_titles[idx] = title_text
            self._tab_dirty[idx] = False

        root.addWidget(self._tabs, stretch=1)

        # Advanced (11) is built after Startup (10), so the rows it governs
        # exist by now. Applied once here rather than inside the builder so
        # the initial state goes through exactly the same path as a click.
        self._sync_permuto_dependent_rows(
            self._permuto_enabled_box.isChecked())

        # -- Status bar --
        status_row = QHBoxLayout()
        self._config_path_label = QLabel("Config: (none loaded)")
        self._config_path_label.setStyleSheet(
            f"color: {_C.TEXT_SECONDARY}; font-size: 9pt;"
        )
        self._last_saved_label = QLabel("")
        self._last_saved_label.setStyleSheet(
            f"color: {_C.TEXT_SECONDARY}; font-size: 9pt;"
        )
        status_row.addWidget(self._config_path_label)
        status_row.addStretch(1)
        status_row.addWidget(self._last_saved_label)
        root.addLayout(status_row)

        # -- [LIVECFG] What the running engine could NOT adopt --
        # Hidden until the engine answers a save with a restart-only list
        # (note_restart_required); the button then restarts it in one click.
        restart_row = QHBoxLayout()
        self._restart_label = QLabel("")
        self._restart_label.setWordWrap(True)
        self._restart_label.setTextFormat(Qt.TextFormat.PlainText)
        self._restart_label.setStyleSheet(
            f"color: {_C.WARNING_YELLOW}; font-size: 9pt;"
        )
        self._restart_btn = QPushButton("Restart Engine")
        self._restart_btn.setToolTip(
            "Stop the engine (you choose whether its resting offers are kept "
            "or cancelled) and start it again on the saved config"
        )
        self._restart_btn.clicked.connect(self.engine_restart_requested.emit)
        restart_row.addWidget(self._restart_label, stretch=1)
        restart_row.addWidget(self._restart_btn)
        root.addLayout(restart_row)
        self.note_restart_required([])

    # -------------------------------------------------------------------
    # Connection tab
    # -------------------------------------------------------------------

    def _build_connection_tab(self) -> QWidget:
        """Build the Connection tab: Chia node, wallet, and Dexie API."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        # [LIVECFG] Everything on this page is a connection the engine opens
        # once, at startup -- the one page where a save cannot go live.
        restart_note = QLabel(
            "Connections are opened when the engine starts: a change on this "
            "page applies after an engine restart. Settings offers one after "
            "Save. Every other page applies to the running engine."
        )
        restart_note.setWordWrap(True)
        restart_note.setStyleSheet(f"color: {_C.TEXT_SECONDARY};")
        layout.addWidget(restart_note)

        # -- Node Mode --
        mode_group = QGroupBox("Node Mode")
        mode_form = QFormLayout(mode_group)
        mode_form.setSpacing(8)

        self._chia_mode = QComboBox()
        self._chia_mode.addItems(["auto", "full_node", "wallet_only"])
        self._chia_mode.setCurrentIndex(0)
        self._chia_mode.setToolTip(
            "auto: try full node, fall back to wallet-only\n"
            "full_node: require a running Chia full node\n"
            "wallet_only: run with wallet service only (no full node)"
        )
        self._chia_mode.currentIndexChanged.connect(self._on_mode_changed)
        mode_form.addRow("Mode:", self._chia_mode)
        layout.addWidget(mode_group)

        # -- Chia Full Node --
        fn_group = QGroupBox("Chia Full Node")
        self._fn_group = fn_group  # keep ref for enable/disable
        fn_form = QFormLayout(fn_group)
        fn_form.setSpacing(8)

        self._fn_host = QLineEdit()
        self._fn_host.setPlaceholderText("localhost")
        self._fn_host.setToolTip("Hostname or IP of the Chia full-node RPC")
        fn_form.addRow("Host:", self._fn_host)

        self._fn_port = QSpinBox()
        self._fn_port.setRange(1, 65535)
        self._fn_port.setValue(8555)
        self._fn_port.setToolTip("TCP port of the Chia full-node RPC (default 8555)")
        fn_form.addRow("Port:", self._fn_port)

        self._fn_cert = self._make_path_row(
            fn_form, "SSL Cert:", "ssl_cert_path",
            "Path to full-node SSL certificate (.crt)",
            "Certificate Files (*.crt *.pem);;All Files (*)",
        )
        self._fn_key = self._make_path_row(
            fn_form, "SSL Key:", "ssl_key_path",
            "Path to full-node SSL private key (.key)",
            "Key Files (*.key *.pem);;All Files (*)",
        )

        self._fn_test_btn = QPushButton("Test Connection")
        self._fn_test_btn.setToolTip("Attempt to reach the full-node RPC")
        self._fn_test_btn.clicked.connect(
            lambda: self._test_connection("full_node")
        )
        self._fn_test_result = QLabel("")
        test_row = QHBoxLayout()
        test_row.addWidget(self._fn_test_btn)
        test_row.addWidget(self._fn_test_result)
        test_row.addStretch(1)
        fn_form.addRow("", test_row)

        layout.addWidget(fn_group)

        # -- Wallet --
        # The wallet RPC fields live on the Wallet Link page, next to the
        # Sage link, so every wallet the bot can talk to is set up in one
        # place.
        wl_note = QLabel(
            "Wallet connection settings (Chia wallet and Sage) are on the "
            "Wallet Link page."
        )
        wl_note.setWordWrap(True)
        wl_note.setStyleSheet(f"color: {_C.TEXT_SECONDARY};")
        layout.addWidget(wl_note)

        # -- Dexie --
        dx_group = QGroupBox("Dexie API")
        dx_form = QFormLayout(dx_group)
        dx_form.setSpacing(8)

        self._dx_api_base = QLineEdit()
        self._dx_api_base.setPlaceholderText("https://api.dexie.space/v1")
        self._dx_api_base.setToolTip("Base URL of the Dexie REST API")
        dx_form.addRow("API Base URL:", self._dx_api_base)

        self._dx_rate_limit = QSpinBox()
        self._dx_rate_limit.setRange(1, 1000)
        self._dx_rate_limit.setValue(50)
        self._dx_rate_limit.setToolTip("Maximum API requests per 10-second window")
        dx_form.addRow("Rate Limit (per 10s):", self._dx_rate_limit)

        self._dx_claim_rewards = QCheckBox("Auto-claim DBX liquidity rewards")
        self._dx_claim_rewards.setChecked(True)
        self._dx_claim_rewards.setToolTip(
            "When enabled, tells Dexie to automatically claim DBX liquidity\n"
            "incentive rewards for qualifying offers (within 5% of market price).\n"
            "Rewards are sent daily to the maker wallet address."
        )
        dx_form.addRow("", self._dx_claim_rewards)

        layout.addWidget(dx_group)
        layout.addStretch(1)

        # Wire change signals for dirty tracking (tab index 0).
        for widget in (
            self._fn_host, self._fn_cert, self._fn_key,
            self._dx_api_base,
        ):
            widget.textChanged.connect(lambda _t, ti=0: self._mark_dirty(ti))

        for widget in (
            self._fn_port,
            self._dx_rate_limit,
        ):
            widget.valueChanged.connect(lambda _v, ti=0: self._mark_dirty(ti))

        self._dx_claim_rewards.stateChanged.connect(
            lambda _s, ti=0: self._mark_dirty(ti)
        )

        return page

    # -------------------------------------------------------------------
    # Trading Pairs tab
    # -------------------------------------------------------------------

    def _build_pairs_tab(self) -> QWidget:
        """Build the Trading Pairs tab with an editable table."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(8)

        # -- Toolbar --
        toolbar = QHBoxLayout()
        add_btn = QPushButton("+ Add Pair")
        add_btn.setObjectName("primaryButton")
        add_btn.setToolTip("Add a new trading pair")
        add_btn.clicked.connect(self._on_add_pair)
        toolbar.addWidget(add_btn)
        toolbar.addStretch(1)
        layout.addLayout(toolbar)

        # -- Pairs table --
        self._pairs_table = QTableWidget(0, 9)
        self._pairs_table.setHorizontalHeaderLabels(
            [
                "Enabled", "Name", "Base Asset", "Quote Asset",
                "Ratio Target (%)", "Suggested (%)", "Revive",
                "Peg guard", "Actions",
            ]
        )
        header = self._pairs_table.horizontalHeader()
        header.setSectionResizeMode(0, QHeaderView.ResizeMode.ResizeToContents)
        header.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        header.setSectionResizeMode(2, QHeaderView.ResizeMode.ResizeToContents)
        header.setSectionResizeMode(3, QHeaderView.ResizeMode.ResizeToContents)
        header.setSectionResizeMode(4, QHeaderView.ResizeMode.ResizeToContents)
        header.setSectionResizeMode(5, QHeaderView.ResizeMode.ResizeToContents)
        header.setSectionResizeMode(6, QHeaderView.ResizeMode.ResizeToContents)
        header.setSectionResizeMode(7, QHeaderView.ResizeMode.ResizeToContents)
        header.setSectionResizeMode(8, QHeaderView.ResizeMode.ResizeToContents)
        self._pairs_table.setAlternatingRowColors(True)
        self._pairs_table.setSelectionBehavior(
            QTableWidget.SelectionBehavior.SelectRows
        )
        self._pairs_table.cellChanged.connect(
            lambda _r, _c, ti=1: self._mark_dirty(ti)
        )
        self._pairs_table.verticalHeader().setVisible(False)
        fit_row_height(self._pairs_table)   # rows must fit the Remove button
        layout.addWidget(self._pairs_table, stretch=1)

        return page

    # -------------------------------------------------------------------
    # Strategy tab
    # -------------------------------------------------------------------

    def _build_strategy_tab(self) -> QWidget:
        """Build the Strategy tab: AS/GLFT params, spread, tiers."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        # -- Avellaneda-Stoikov / GLFT section --
        as_group = QGroupBox("Avellaneda-Stoikov / GLFT")
        as_form = QFormLayout(as_group)
        as_form.setSpacing(8)

        self._gamma = QDoubleSpinBox()
        self._gamma.setRange(0.0, 10.0)
        self._gamma.setSingleStep(0.001)
        self._gamma.setDecimals(4)
        self._gamma.setToolTip(
            "Risk aversion coefficient (\u03b3).  Higher values "
            "produce wider spreads and lower inventory risk."
        )
        as_form.addRow("\u03b3  Gamma:", self._gamma)

        self._kappa = QDoubleSpinBox()
        self._kappa.setRange(0.1, 10.0)
        self._kappa.setSingleStep(0.1)
        self._kappa.setDecimals(2)
        self._kappa.setToolTip(
            "Fill intensity decay (\u03ba).  Controls how rapidly "
            "fill probability drops as the spread widens."
        )
        as_form.addRow("\u03ba  Kappa:", self._kappa)

        self._phi = QDoubleSpinBox()
        self._phi.setRange(0.0, 2.0)
        self._phi.setSingleStep(0.1)
        self._phi.setDecimals(2)
        self._phi.setToolTip(
            "Inventory skew strength (\u03c6) from GLFT extension.  "
            "0 = no skew; higher = more aggressive rebalancing."
        )
        as_form.addRow("\u03c6  Phi:", self._phi)

        self._q_max = QSpinBox()
        self._q_max.setRange(1, 100_000)
        self._q_max.setToolTip(
            "Maximum inventory in base units.  The strategy scales "
            "quotes relative to this ceiling."
        )
        as_form.addRow("q_max:", self._q_max)

        layout.addWidget(as_group)

        # -- Spread & Offers section --
        so_group = QGroupBox("Spread && Offers")
        so_form = QFormLayout(so_group)
        so_form.setSpacing(8)

        self._min_profit_bps = QSpinBox()
        self._min_profit_bps.setRange(1, 1000)
        self._min_profit_bps.setSuffix(" bps")
        self._min_profit_bps.setToolTip(
            "Minimum profit margin in basis points.  The engine "
            "will never post an ask below cost_basis + this margin."
        )
        so_form.addRow("Min Profit Margin:", self._min_profit_bps)

        self._offer_ttl = QSpinBox()
        self._offer_ttl.setRange(1, 1000)
        self._offer_ttl.setSuffix(" blocks")
        self._offer_ttl.setToolTip(
            "Cancel stale offers after N blocks (~52 seconds each)."
        )
        so_form.addRow("Offer TTL:", self._offer_ttl)

        self._num_tiers = QSpinBox()
        self._num_tiers.setRange(1, 10)
        self._num_tiers.setToolTip("Number of tiers in the offer ladder.")
        self._num_tiers.valueChanged.connect(self._on_num_tiers_changed)
        so_form.addRow("Num Tiers:", self._num_tiers)

        layout.addWidget(so_group)

        # -- Tier Configuration section --
        tier_group = QGroupBox("Tier Configuration")
        tier_layout = QVBoxLayout(tier_group)
        tier_layout.setSpacing(6)

        self._tier_table = QTableWidget(0, 3)
        self._tier_table.setHorizontalHeaderLabels(
            ["Tier #", "Spread (bps)", "Size (%)"]
        )
        th = self._tier_table.horizontalHeader()
        th.setSectionResizeMode(0, QHeaderView.ResizeMode.ResizeToContents)
        th.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        th.setSectionResizeMode(2, QHeaderView.ResizeMode.Stretch)
        self._tier_table.verticalHeader().setVisible(False)
        self._tier_table.setAlternatingRowColors(True)
        self._tier_table.cellChanged.connect(
            lambda _r, _c: self._mark_dirty(2)
        )
        tier_layout.addWidget(self._tier_table)

        self._tier_sum_label = QLabel("Size total: 0.00  (must equal 1.00)")
        self._tier_sum_label.setStyleSheet(
            f"color: {_C.TEXT_SECONDARY}; font-size: 9pt;"
        )
        tier_layout.addWidget(self._tier_sum_label)

        layout.addWidget(tier_group)

        # -- Balance Management --
        bal_group = QGroupBox("Balance Management")
        bal_form = QFormLayout(bal_group)
        bal_form.setSpacing(8)

        # The XCH fee reserve used to live here.  It moved to the
        # "Fees & Reserves" tab, next to the fee budget it exists to fund,
        # so every "hold this much back for fees" knob is in one place.
        moved_hint = QLabel("XCH Fee Reserve \u2192 Fees & Reserves tab")
        moved_hint.setStyleSheet(
            f"color: {_C.TEXT_SECONDARY}; font-size: 9pt;"
        )
        bal_form.addRow("", moved_hint)

        self._min_reserve_units = QDoubleSpinBox()
        self._min_reserve_units.setRange(0.0, 10_000.0)
        self._min_reserve_units.setSingleStep(1.0)
        self._min_reserve_units.setDecimals(1)
        self._min_reserve_units.setValue(1.0)
        self._min_reserve_units.setSuffix(" units")
        self._min_reserve_units.setToolTip(
            "Minimum units of each active coin to keep as reserve.  "
            "Offers that would deplete a wallet below this level are "
            "suppressed (sell-side only).  Prevents zero-balance lockout."
        )
        bal_form.addRow("Min Reserve Balance:", self._min_reserve_units)

        self._min_trading_units = QDoubleSpinBox()
        self._min_trading_units.setRange(0.0, 100_000.0)
        self._min_trading_units.setSingleStep(1.0)
        self._min_trading_units.setDecimals(1)
        self._min_trading_units.setValue(10.0)
        self._min_trading_units.setSuffix(" units")
        self._min_trading_units.setToolTip(
            "Desired minimum units of each coin for active trading.  "
            "Below this, auto-rebalance posts buy-side-only offers to "
            "acquire the depleted asset from other markets."
        )
        bal_form.addRow("Min Trading Balance:", self._min_trading_units)

        self._auto_rebalance = QCheckBox("Enable auto-rebalance")
        self._auto_rebalance.setChecked(True)
        self._auto_rebalance.setToolTip(
            "When enabled, automatically post one-sided offers to acquire "
            "depleted assets when their balance falls below the trading "
            "minimum.  Uses existing pair routes to shift balances."
        )
        bal_form.addRow("", self._auto_rebalance)

        layout.addWidget(bal_group)
        layout.addStretch(1)

        # Wire dirty tracking (tab index 2).
        for widget in (self._gamma, self._kappa, self._phi):
            widget.valueChanged.connect(lambda _v, ti=2: self._mark_dirty(ti))
        for widget in (
            self._q_max, self._min_profit_bps, self._offer_ttl,
            self._num_tiers,
            self._min_reserve_units, self._min_trading_units,
        ):
            widget.valueChanged.connect(lambda _v, ti=2: self._mark_dirty(ti))
        self._auto_rebalance.stateChanged.connect(
            lambda _s, ti=2: self._mark_dirty(ti)
        )

        return page

    # -------------------------------------------------------------------
    # Risk Management tab
    # -------------------------------------------------------------------

    def _build_risk_tab(self) -> QWidget:
        """Build the Risk Management tab."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        # -- Inventory Limits --
        inv_group = QGroupBox("Inventory Limits")
        inv_layout = QVBoxLayout(inv_group)
        inv_form = QFormLayout()
        inv_form.setSpacing(8)

        self._soft_limit = QDoubleSpinBox()
        self._soft_limit.setRange(0.0, 1.0)
        self._soft_limit.setSingleStep(0.05)
        self._soft_limit.setDecimals(2)
        self._soft_limit.setToolTip(
            "Soft inventory limit (fraction of q_max).  Beyond this "
            "the strategy begins aggressive quote skewing."
        )
        inv_form.addRow("Soft Limit (%):", self._soft_limit)

        # Visual progress bar for soft limit.
        self._soft_limit_bar = QProgressBar()
        self._soft_limit_bar.setRange(0, 100)
        self._soft_limit_bar.setFixedHeight(14)
        self._soft_limit_bar.setTextVisible(True)
        self._soft_limit.valueChanged.connect(self._update_soft_limit_bar)
        inv_form.addRow("", self._soft_limit_bar)

        self._hard_limit = QDoubleSpinBox()
        self._hard_limit.setRange(0.0, 1.0)
        self._hard_limit.setSingleStep(0.05)
        self._hard_limit.setDecimals(2)
        self._hard_limit.setToolTip(
            "Hard inventory limit.  Beyond this the strategy pulls "
            "quotes entirely on the overweight side.  Must exceed soft limit."
        )
        inv_form.addRow("Hard Limit (%):", self._hard_limit)

        self._single_cat_cap = QDoubleSpinBox()
        self._single_cat_cap.setRange(0.0, 1.0)
        self._single_cat_cap.setSingleStep(0.01)
        self._single_cat_cap.setDecimals(2)
        self._single_cat_cap.setToolTip(
            "Maximum portfolio fraction allocated to any single CAT token."
        )
        inv_form.addRow("Single CAT Cap (%):", self._single_cat_cap)

        inv_layout.addLayout(inv_form)
        layout.addWidget(inv_group)

        # -- Position Sizing --
        ps_group = QGroupBox("Position Sizing")
        ps_form = QFormLayout(ps_group)
        ps_form.setSpacing(8)

        self._kelly_fraction = QDoubleSpinBox()
        self._kelly_fraction.setRange(0.0, 1.0)
        self._kelly_fraction.setSingleStep(0.05)
        self._kelly_fraction.setDecimals(2)
        self._kelly_fraction.setToolTip(
            "Fraction of full Kelly criterion to use.  "
            "0.5 = Half-Kelly (recommended)."
        )
        ps_form.addRow("Kelly Fraction:", self._kelly_fraction)

        self._max_capital_per_pair = QDoubleSpinBox()
        self._max_capital_per_pair.setRange(0.0, 1.0)
        self._max_capital_per_pair.setSingleStep(0.05)
        self._max_capital_per_pair.setDecimals(2)
        self._max_capital_per_pair.setToolTip(
            "Maximum fraction of total capital deployed to a single pair."
        )
        ps_form.addRow("Max Capital/Pair (%):", self._max_capital_per_pair)

        layout.addWidget(ps_group)

        # -- Circuit Breakers --
        cb_group = QGroupBox("Circuit Breakers")
        cb_form = QFormLayout(cb_group)
        cb_form.setSpacing(8)

        self._max_drawdown_pct = QDoubleSpinBox()
        self._max_drawdown_pct.setRange(0.01, 1.0)
        self._max_drawdown_pct.setSingleStep(0.01)
        self._max_drawdown_pct.setDecimals(2)
        self._max_drawdown_pct.setValue(0.10)
        self._max_drawdown_pct.setToolTip(
            "Pause trading when peak-to-trough PnL drop exceeds this fraction "
            "(e.g. 0.10 = 10%)."
        )
        cb_form.addRow("Max Drawdown:", self._max_drawdown_pct)

        self._loss_window_blocks = QSpinBox()
        self._loss_window_blocks.setRange(1, 100_000)
        self._loss_window_blocks.setValue(1152)
        self._loss_window_blocks.setSuffix(" blocks")
        self._loss_window_blocks.setToolTip(
            "Rolling window for the time-window loss circuit breaker "
            "(default 1152 ≈ 16.6 hours at 52 s/block)."
        )
        cb_form.addRow("Loss Window:", self._loss_window_blocks)

        self._max_window_loss_bps = QSpinBox()
        self._max_window_loss_bps.setRange(0, 10_000)
        self._max_window_loss_bps.setValue(500)
        self._max_window_loss_bps.setSuffix(" bps")
        self._max_window_loss_bps.setToolTip(
            "Pause if this many basis points are lost within the rolling window. "
            "0 = disabled. Default 500 bps."
        )
        cb_form.addRow("Max Window Loss:", self._max_window_loss_bps)

        layout.addWidget(cb_group)

        # -- [S74] Stopping the engine --
        stop_group = QGroupBox("Stopping the Engine")
        stop_layout = QVBoxLayout(stop_group)
        stop_form = QFormLayout()
        stop_form.setSpacing(8)
        self._shutdown_offers = QComboBox()
        # Index order IS stop_offers.POLICIES: cancel first, the default.
        self._shutdown_offers.addItems([
            "Cancel all offers (default)", "Keep offers on the book"])
        self._shutdown_offers.setToolTip(
            "engine.shutdown_offers: what a stop does with the resting offers "
            "when nobody is asked -- log-off or shutdown, a signal, Ctrl+C in "
            "a console, a service stop. Stop Trading and closing this window "
            "ASK every time and only preselect this. Read by the engine at "
            "startup: a change applies from the next engine start."
        )
        stop_form.addRow("Offers when nobody is asked:", self._shutdown_offers)
        stop_layout.addLayout(stop_form)
        stop_note = QLabel(
            "Kept offers stay TAKEABLE with no engine behind them -- no "
            "repricing, no TTL, no dead man's switch -- until the next start "
            "re-adopts them. The only limit on that is the on-chain expiry "
            "(strategy.offer_expiry_secs): choose Keep only together with an "
            "expiry. The engine warns at startup when Keep is set and an "
            "enabled pair posts offers with none."
        )
        stop_note.setWordWrap(True)
        stop_note.setStyleSheet(f"color: {_C.TEXT_SECONDARY};")
        stop_layout.addWidget(stop_note)
        layout.addWidget(stop_group)
        layout.addStretch(1)
        self._shutdown_offers.currentIndexChanged.connect(
            lambda _i, ti=3: self._mark_dirty(ti))

        # Wire dirty tracking (tab index 3).
        for widget in (
            self._soft_limit, self._hard_limit,
            self._single_cat_cap, self._kelly_fraction,
            self._max_capital_per_pair, self._max_drawdown_pct,
            self._loss_window_blocks, self._max_window_loss_bps,
        ):
            widget.valueChanged.connect(lambda _v, ti=3: self._mark_dirty(ti))

        return page

    # -------------------------------------------------------------------
    # Monitoring tab
    # -------------------------------------------------------------------

    def _build_monitoring_tab(self) -> QWidget:
        """Build the Monitoring tab: Prometheus and Telegram alerts."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        # -- Prometheus --
        prom_group = QGroupBox("Prometheus")
        prom_form = QFormLayout(prom_group)
        prom_form.setSpacing(8)

        self._prom_port = QSpinBox()
        self._prom_port.setRange(1, 65535)
        self._prom_port.setValue(9090)
        self._prom_port.setToolTip(
            "TCP port to expose Prometheus /metrics endpoint.  Bound when the "
            "engine starts: a change applies after an engine restart."
        )
        prom_form.addRow("Metrics Port:", self._prom_port)

        layout.addWidget(prom_group)

        # -- Telegram --
        tg_group = QGroupBox("Telegram Alerts")
        tg_form = QFormLayout(tg_group)
        tg_form.setSpacing(8)

        # Bot token with show/hide toggle.
        token_row = QHBoxLayout()
        self._tg_token = QLineEdit()
        self._tg_token.setEchoMode(QLineEdit.EchoMode.Password)
        self._tg_token.setPlaceholderText("bot123456:ABC-DEF...")
        self._tg_token.setToolTip("Telegram Bot API token (sensitive)")
        token_row.addWidget(self._tg_token)

        self._tg_token_toggle = QPushButton("Show")
        self._tg_token_toggle.setFixedWidth(56)
        self._tg_token_toggle.setToolTip("Toggle token visibility")
        self._tg_token_toggle.clicked.connect(self._toggle_token_visibility)
        token_row.addWidget(self._tg_token_toggle)
        tg_form.addRow("Bot Token:", token_row)

        self._tg_chat_id = QLineEdit()
        self._tg_chat_id.setPlaceholderText("-100123456789")
        self._tg_chat_id.setToolTip("Telegram chat/channel ID for alerts")
        tg_form.addRow("Chat ID:", self._tg_chat_id)

        self._tg_test_btn = QPushButton("Send Test Alert")
        self._tg_test_btn.setToolTip(
            "Send a test message via Telegram to verify configuration"
        )
        self._tg_test_btn.clicked.connect(self._on_test_telegram)
        tg_form.addRow("", self._tg_test_btn)

        layout.addWidget(tg_group)
        layout.addStretch(1)

        # Wire dirty tracking (tab index 4).
        self._prom_port.valueChanged.connect(
            lambda _v, ti=4: self._mark_dirty(ti)
        )
        for widget in (self._tg_token, self._tg_chat_id):
            widget.textChanged.connect(lambda _t, ti=4: self._mark_dirty(ti))

        return page

    # -------------------------------------------------------------------
    # Startup tab (QSettings-persisted, GUI-only)
    # -------------------------------------------------------------------

    def _build_startup_tab(self) -> QWidget:
        """What each venue switch should ask for when the GUI opens.

        These are REQUESTS, not overrides: a startup state is applied through
        exactly the same gates as a click on the toolbar switch, so an
        unregistered Permuto identity, a tripped breaker or a downed engine
        refuses it the same way -- loudly, in the status bar. The point is a
        machine that reboots mid-contest and comes back quoting on its own.
        """
        widget = QWidget()
        layout = QVBoxLayout(widget)
        layout.setSpacing(12)

        form = QFormLayout()
        form.setSpacing(10)

        self._startup_dexie = QComboBox()
        # "Adopt" is today's behaviour and stays the default: the switch
        # takes whatever the engine is actually doing, so a GUI attaching to
        # an already-trading engine cannot show OFF over a live book.
        self._startup_dexie.addItems([
            "Adopt from engine (default)", "On", "Off"])
        form.addRow("Dexie at startup:", self._startup_dexie)

        # The two Permuto rows keep explicit label handles: the Advanced
        # tab's master switch greys the whole row, and a QFormLayout-created
        # label is not reachable without one.
        self._startup_permuto = QComboBox()
        self._startup_permuto.addItems(["Off (default)", "On"])
        self._startup_permuto_label = QLabel("Permuto at startup:")
        form.addRow(self._startup_permuto_label, self._startup_permuto)

        self._permuto_curfew = QComboBox()
        self._permuto_curfew.addItems(["On (default)", "Off"])
        self._permuto_curfew_label = QLabel("Permuto overnight curfew:")
        form.addRow(self._permuto_curfew_label, self._permuto_curfew)

        layout.addLayout(form)

        note = QLabel(
            "WARNING: 'On' arms real trading the moment the GUI opens. It "
            "passes through every protection gate a manual click does -- an "
            "unregistered identity, a tripped breaker or a downed engine "
            "refuses it, with the reason in the status bar. 'Dexie: On' "
            "also resumes a paused engine, exactly like clicking the switch. "
            "Use 'Permuto: On' during the contest week so a reboot does "
            "not leave the book unmanaged."
        )
        note.setWordWrap(True)
        note.setStyleSheet(f"color: {_C.WARNING_YELLOW};")
        layout.addWidget(note)

        curfew_note = QLabel(
            "The overnight curfew caps how much inventory Permuto may "
            "hold once the underlying market shuts. The venue does NOT "
            "pause overnight -- it keeps matching orders against a frozen "
            "oracle -- and the first price after the reopen is "
            "systematically higher, so a SHORT volatility position "
            "carried through it is the one that gets liquidated. The "
            "curfew ramps the cap down before each close and holds the "
            "short side tight until the price is moving again. It never "
            "crosses the spread: positions are worked off by resting "
            "orders. Turn it Off only if you intend to carry inventory "
            "across a close deliberately."
        )
        curfew_note.setWordWrap(True)
        curfew_note.setStyleSheet(f"color: {_C.TEXT_SECONDARY};")
        self._permuto_curfew_note = curfew_note
        layout.addWidget(curfew_note)
        layout.addStretch(1)

        self._load_startup_settings()
        self._permuto_curfew.currentIndexChanged.connect(
            self._save_startup_settings)
        self._startup_dexie.currentIndexChanged.connect(
            self._save_startup_settings)
        self._startup_permuto.currentIndexChanged.connect(
            self._save_startup_settings)
        return widget

    def set_peg_services(self, metrics_getter, reenable_cb) -> None:
        """Wire the live peg panel: a callable returning
        MetricsService.peg_statuses() rows, and a callable(asset_id) that
        asks the engine to re-enable. Called by MainWindow once the bridge
        exists."""
        self._peg_metrics_getter = metrics_getter
        self._peg_reenable_cb = reenable_cb
        self._peg_timer.start()
        self._refresh_peg_panel()

    def _refresh_peg_panel(self) -> None:
        if self._peg_metrics_getter is None:
            return
        try:
            rows = self._peg_metrics_getter() or []
        except Exception:  # noqa: BLE001 - a scrape gap is not a UI error
            rows = []

        # Rebuild the rows. A handful of declared assets at 5s -- churn is
        # irrelevant next to keeping the display truthful.
        while self._peg_rows_layout.count():
            item = self._peg_rows_layout.takeAt(0)
            w = item.widget()
            if w is not None and w is not self._peg_placeholder:
                w.deleteLater()
        if not rows:
            self._peg_placeholder.setVisible(True)
            self._peg_rows_layout.addWidget(self._peg_placeholder)
            return
        self._peg_placeholder.setVisible(False)

        for row in rows:
            line = QWidget()
            h = QHBoxLayout(line)
            h.setContentsMargins(0, 0, 0, 0)
            status = int(row.get("status", 0))
            dev = float(row.get("deviation_pct", 0.0))
            symbol = row.get("symbol", "?")
            asset = row.get("asset", "")
            text = {0: "holding", 1: "WARN", 2: "SUSPENDED"}.get(
                status, "?")
            colour = {0: _C.PROFIT_GREEN, 1: _C.WARNING_YELLOW,
                      2: _C.LOSS_RED}.get(status, _C.TEXT_SECONDARY)
            lbl = QLabel(
                "%s  --  %s (%.2f%% off peg)%s"
                % (symbol, text, dev,
                   "  |  par ignored, pairs disabled" if status == 2 else ""))
            lbl.setStyleSheet(f"color: {colour};")
            h.addWidget(lbl, stretch=1)
            if status == 2 and self._peg_reenable_cb is not None:
                btn = QPushButton("Re-enable %s" % symbol)
                btn.setToolTip(
                    "Restore the par and let its pairs quote again. "
                    "Detection re-arms from zero: if the peg is still "
                    "broken, it re-suspends on its own.")
                btn.clicked.connect(
                    lambda _=False, a=asset, sym=symbol:
                    self._on_peg_reenable(a, sym))
                h.addWidget(btn)
            self._peg_rows_layout.addWidget(line)

    def _on_peg_reenable(self, asset_id: str, symbol: str) -> None:
        from PySide6.QtWidgets import QMessageBox
        answer = QMessageBox.warning(
            self, "Re-enable %s" % symbol,
            "Re-enable the %s peg?" % symbol
            + chr(10) + chr(10)
            + "Its par will be honoured again and every pair touching it "
              "may quote. This is YOUR judgement that the peg is "
              "trustworthy -- the price recovering is not proof the bridge "
              "behind it did. Detection re-arms from zero either way.",
            QMessageBox.Yes | QMessageBox.No, QMessageBox.No)
        if answer != QMessageBox.Yes:
            return
        try:
            self._peg_reenable_cb(asset_id)
        except Exception as exc:  # noqa: BLE001
            log.error("peg re-enable failed: %s", exc)

    def _load_startup_settings(self) -> None:
        dexie, permuto = load_startup_states()
        self._startup_dexie.setCurrentIndex(
            {"adopt": 0, "on": 1, "off": 2}.get(dexie, 0))
        self._startup_permuto.setCurrentIndex(1 if permuto == "on" else 0)
        self._permuto_curfew.setCurrentIndex(
            0 if load_curfew_enabled() else 1)

    def _save_startup_settings(self) -> None:
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("startup")
        settings.setValue(
            "dexie", {0: "adopt", 1: "on", 2: "off"}[
                self._startup_dexie.currentIndex()])
        settings.setValue(
            "permuto",
            "on" if self._startup_permuto.currentIndex() == 1 else "off")
        settings.endGroup()
        # Not a startup state: it governs the running loop, so it lives in
        # its own group and is read fresh each time a session is built.
        settings.beginGroup("permuto")
        settings.setValue("curfew_enabled",
                          self._permuto_curfew.currentIndex() == 0)
        settings.endGroup()

    # -------------------------------------------------------------------
    # Appearance tab (QSettings-persisted, GUI-only)
    # -------------------------------------------------------------------

    def _build_appearance_tab(self) -> QWidget:
        """Build the Appearance tab for GUI-only preferences."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        grp = QGroupBox("Display Preferences")
        form = QFormLayout(grp)
        form.setSpacing(8)

        # -- Theme (currently only one) --
        self._theme_combo = QComboBox()
        self._theme_combo.addItem("CHIA Dark")
        self._theme_combo.setToolTip(
            "Visual theme.  Additional themes coming in future releases."
        )
        # [LIVECFG] Only one theme exists, so there is nothing to choose.
        self._theme_combo.setEnabled(False)
        form.addRow("Theme:", self._theme_combo)

        # -- Font size --
        self._font_size_spin = QSpinBox()
        self._font_size_spin.setRange(8, 24)
        self._font_size_spin.setValue(12)
        self._font_size_spin.setSuffix(" pt")
        # [LIVECFG] Not wired yet: every widget sets its own font size, so
        # this value has never changed anything. Disabled rather than left
        # looking like it works.
        self._font_size_spin.setToolTip(
            "Base font size for the GUI (points).  Not available yet: the "
            "GUI does not use this value."
        )
        self._font_size_spin.setEnabled(False)
        form.addRow("Font Size:", self._font_size_spin)

        # -- Chart update interval --
        self._chart_interval = QSpinBox()
        self._chart_interval.setRange(1, 30)
        self._chart_interval.setValue(5)
        self._chart_interval.setSuffix(" s")
        self._chart_interval.setToolTip(
            "How often the charts, dashboard and status bar refresh "
            "(seconds).  Applies immediately on Save."
        )
        form.addRow("Chart Update:", self._chart_interval)

        # -- Dashboard refresh interval --
        self._dash_interval = QSpinBox()
        self._dash_interval.setRange(1, 60)
        self._dash_interval.setValue(10)
        self._dash_interval.setSuffix(" s")
        # [LIVECFG] There is one refresh clock for the whole window; the
        # dashboard follows Chart Update. Disabled rather than left looking
        # like a separate control.
        self._dash_interval.setToolTip(
            "The dashboard refreshes together with the charts: set Chart "
            "Update instead."
        )
        self._dash_interval.setEnabled(False)
        form.addRow("Dashboard Refresh:", self._dash_interval)

        # -- Show grid lines --
        self._show_grid = QCheckBox("Show grid lines on charts")
        self._show_grid.setChecked(True)
        self._show_grid.setToolTip("Applies immediately on Save.")
        form.addRow("", self._show_grid)

        # -- Monospace font picker --
        self._mono_font_combo = QComboBox()
        # [LIVECFG] Not wired yet, like Font Size above.
        self._mono_font_combo.setToolTip(
            "Monospaced font used for numeric / data display.  Not available "
            "yet: the GUI does not use this value."
        )
        self._mono_font_combo.setEnabled(False)
        self._populate_monospace_fonts()
        form.addRow("Mono Font:", self._mono_font_combo)

        layout.addWidget(grp)

        # -- P&L Display (QSettings-persisted, display-only) ----------------
        # [PNL-DISPLAY 2026-08-02] The dashboard shows lifetime P&L derived
        # from the engine's trade log and never resets on its own.  The
        # only way to "zero" the display is this explicit action, which
        # stores a baseline timestamp in QSettings.  Engine data
        # (trade_log / ledger) is never modified, and the reset can be
        # undone at any time.
        pnl_grp = QGroupBox("P&L Display")
        pnl_layout = QVBoxLayout(pnl_grp)
        pnl_layout.setSpacing(8)

        self._pnl_baseline_label = QLabel("")
        self._pnl_baseline_label.setWordWrap(True)
        self._pnl_baseline_label.setStyleSheet(
            f"color: {_C.TEXT_SECONDARY}; font-size: 9pt;"
        )
        pnl_layout.addWidget(self._pnl_baseline_label)

        pnl_btn_row = QHBoxLayout()
        self._pnl_reset_btn = QPushButton("Reset P&L Display…")
        self._pnl_reset_btn.setToolTip(
            "Start counting the dashboard P&L from now.\n"
            "Display-only: no trade history or engine data is modified."
        )
        self._pnl_reset_btn.clicked.connect(self._on_reset_pnl_display)
        pnl_btn_row.addWidget(self._pnl_reset_btn)

        self._pnl_clear_reset_btn = QPushButton("Clear Reset")
        self._pnl_clear_reset_btn.setToolTip(
            "Remove the display baseline and show the full lifetime P&L again."
        )
        self._pnl_clear_reset_btn.clicked.connect(self._on_clear_pnl_reset)
        pnl_btn_row.addWidget(self._pnl_clear_reset_btn)
        pnl_btn_row.addStretch(1)
        pnl_layout.addLayout(pnl_btn_row)

        layout.addWidget(pnl_grp)
        self._refresh_pnl_baseline_ui()

        layout.addStretch(1)

        # Load saved appearance preferences from QSettings.
        self._load_appearance_settings()

        # Wire dirty tracking (tab index 9).
        self._theme_combo.currentIndexChanged.connect(
            lambda _i, ti=9: self._mark_dirty(ti)
        )
        self._font_size_spin.valueChanged.connect(
            lambda _v, ti=9: self._mark_dirty(ti)
        )
        self._chart_interval.valueChanged.connect(
            lambda _v, ti=9: self._mark_dirty(ti)
        )
        self._dash_interval.valueChanged.connect(
            lambda _v, ti=9: self._mark_dirty(ti)
        )
        self._show_grid.stateChanged.connect(
            lambda _s, ti=9: self._mark_dirty(ti)
        )
        self._mono_font_combo.currentIndexChanged.connect(
            lambda _i, ti=9: self._mark_dirty(ti)
        )

        return page

    # -------------------------------------------------------------------
    # Advanced tab
    # -------------------------------------------------------------------

    def _build_subsystems_group(self) -> QWidget:
        """The Permuto master switch, whether the OPTIONS switch is shown, and the Circuit page.

        The second is only a display choice (see load_options_switch_visible),
        and the third is load_circuit_enabled; everything below is about the
        first.

        Not a trading control. The venue switch in the toolbar says whether
        Permuto is QUOTING; this says whether Permuto is part of this GUI at
        all. Off removes the toolbar switch, the sidebar entry and the page,
        and -- the reason it exists -- stops the identity read and the venue
        traffic that run today regardless of whether anyone ever arms it.

        OFF BY DEFAULT, because everything the subsystem does while idle is
        either invisible or useless and is paid for anyway. Not a statement
        that the venue is finished: it governs the machine that has
        expressed no preference, not the one that has.

        ASYMMETRIC, BUT ONLY IN ONE CASE. Off applies immediately, because a
        control that promises a subsystem is gone has to be honest the
        moment it is clicked, and because it may have to stop a live session
        first. On applies immediately TOO whenever this session actually
        built the surfaces -- switching off and back on again just unhides
        them. It is only a session that STARTED with Permuto off that has
        nothing to unhide: the toolbar switch and the page are built during
        window construction and the sidebar/page indices are positional, so
        there is nowhere to insert them afterwards.

        The wording has to carry that distinction rather than flatten it to
        "restart required", which is wrong half the time and trains
        operators to ignore it. MainWindow knows which case it is in and
        raises a dialog only for the one that genuinely waits.
        """
        group = QGroupBox("Subsystems")
        box = QVBoxLayout(group)
        box.setSpacing(6)

        self._permuto_enabled_box = QCheckBox(
            "Enable the Permuto market maker")
        self._permuto_enabled_box.setChecked(load_permuto_enabled())
        self._permuto_enabled_box.setToolTip(
            "Off by default. Off hides the Permuto toolbar switch, its "
            "sidebar entry and its page, and stops every background read and "
            "venue request the subsystem makes. Switching it back on in the "
            "same session brings them straight back; if this session STARTED "
            "with Permuto off, they appear the next time XOPTrader starts."
        )
        box.addWidget(self._permuto_enabled_box)

        note = QLabel(
            "Off by default -- leaving it on costs a read of the trading "
            "identity on every tick whether or not you ever quote.\n\n"
            "Turning it OFF takes effect immediately: if a session is "
            "quoting it is stopped and its book cancelled first, and the "
            "switch refuses to hide anything until that cancel is "
            "confirmed. It also sets 'Permuto at startup' to Off. The "
            "overnight curfew is left armed on purpose -- its off position "
            "disarms a protection rather than stopping activity.\n\n"
            "Turning it back ON is immediate too IF this session built the "
            "Permuto surfaces -- that is, if you switched it off here a "
            "moment ago. If XOPTrader STARTED with Permuto off, there is "
            "nothing to unhide: the toolbar switch and the page are built "
            "at startup, so they appear on the next launch and you will be "
            "told so."
        )
        note.setWordWrap(True)
        note.setStyleSheet(f"color: {_C.TEXT_SECONDARY}; font-size: 9pt;")
        box.addWidget(note)

        self._permuto_enabled_box.toggled.connect(
            self._on_permuto_enabled_toggled)

        # [OPTIONS] Shown by default, unlike Permuto: hiding it hides the
        # control and nothing else.
        self._options_switch_box = QCheckBox(
            "Show the Options switch in the toolbar")
        self._options_switch_box.setChecked(load_options_switch_visible())
        self._options_switch_box.setToolTip(
            "On by default. The OPTIONS switch beside DEXIE turns the options "
            "book Live (after a confirmation) or Off; Rehearse is on the "
            "Options page. Hiding the switch changes nothing else: the "
            "Options page stays, and a book that is running keeps running."
        )
        box.addWidget(self._options_switch_box)
        self._options_switch_box.toggled.connect(
            self._on_options_switch_toggled)

        # [CIRCUIT] On by default (for now), and both ways at once: the page
        # is built either way and asks nothing until it is on and open.
        self._circuit_enabled_box = QCheckBox(
            "Show the Circuit DAO page (read-only)")
        self._circuit_enabled_box.setChecked(load_circuit_enabled())
        self._circuit_enabled_box.setToolTip(
            "On by default. Shows a Circuit page in the sidebar: BYC "
            "borrowing, liquidations, auctions and governance, read from "
            "Circuit's public API (api.circuitdao.com) only while the page "
            "is open, eight requests every three minutes. It holds no key "
            "and signs nothing. Off hides the page, and it then asks "
            "nothing. Takes effect at once, both ways."
        )
        box.addWidget(self._circuit_enabled_box)
        self._circuit_enabled_box.toggled.connect(
            self._on_circuit_enabled_toggled)
        return group

    def _on_circuit_enabled_toggled(self, enabled: bool) -> None:
        """Persist the choice, then let MainWindow show or hide the page."""
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("circuit")
        settings.setValue("enabled", bool(enabled))
        settings.endGroup()
        settings.sync()
        self.circuit_enabled_changed.emit(bool(enabled))

    def _on_options_switch_toggled(self, shown: bool) -> None:
        """Persist the choice, then let MainWindow show or hide the switch."""
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("options")
        settings.setValue("toolbar_switch", bool(shown))
        settings.endGroup()
        settings.sync()
        self.options_switch_visible_changed.emit(bool(shown))

    def _on_permuto_enabled_toggled(self, enabled: bool) -> None:
        """Persist the master switch, then let MainWindow act on it.

        Written to QSettings BEFORE the signal, so a listener that decides to
        refuse (a live book that will not cancel) is correcting a value that
        is already on disk rather than racing one that is not.
        """
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("permuto")
        settings.setValue("enabled", bool(enabled))
        settings.endGroup()
        settings.sync()
        self._sync_permuto_dependent_rows(enabled)
        self.permuto_enabled_changed.emit(bool(enabled))

    def set_permuto_enabled(self, enabled: bool) -> None:
        """Force the checkbox back, without re-entering the handler.

        The refusal path: MainWindow could not hide the subsystem because a
        real book is still resting at the venue, so the operator's click has
        to be undone -- and undoing it must not fire another round trip.
        Persists the corrected value for the same reason the handler does.
        """
        box = getattr(self, "_permuto_enabled_box", None)
        if box is None or box.isChecked() == bool(enabled):
            return
        blocked = box.blockSignals(True)
        try:
            box.setChecked(bool(enabled))
        finally:
            box.blockSignals(blocked)
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("permuto")
        settings.setValue("enabled", bool(enabled))
        settings.endGroup()
        settings.sync()
        self._sync_permuto_dependent_rows(enabled)

    def _sync_permuto_dependent_rows(self, enabled: bool) -> None:
        """Master switch off means every Permuto switch reads off.

        An INVARIANT, not a transition effect -- it is applied on every
        build as well as on every click, so a store carrying an older
        "Permuto: On at startup" is corrected the first time Settings opens
        rather than lying in wait until the subsystem is switched back on.

        "Permuto at startup" follows to Off. That is the whole point: with
        the subsystem off it could not arm anyway, and a switch that still
        reads On is describing something that cannot happen.

        THE CURFEW IS DELIBERATELY NOT FOLLOWED, and it is the one control
        here whose "off position" means LESS safety rather than less
        activity. It is not an enabler -- it caps how much inventory
        Permuto may carry once the underlying market shuts, and the venue
        keeps matching against a frozen oracle through that close. Forcing
        it Off would disarm a liquidation protection that has no effect
        whatsoever while the subsystem is disabled, and would then persist
        silently into the next session that DOES quote. So it greys out
        armed. See _build_startup_tab's explainer for why it exists.
        """
        enabled = bool(enabled)
        if not enabled:
            combo = getattr(self, "_startup_permuto", None)
            # Index 0 is "Off (default)". Setting it fires
            # currentIndexChanged -> _save_startup_settings, which is how
            # the corrected value reaches QSettings; already-off is a no-op
            # because Qt does not emit for an unchanged index.
            if combo is not None and combo.currentIndex() != 0:
                combo.setCurrentIndex(0)

        for name in ("_startup_permuto", "_permuto_curfew",
                     "_startup_permuto_label", "_permuto_curfew_label",
                     "_permuto_curfew_note"):
            row = getattr(self, name, None)
            if row is not None:
                row.setEnabled(enabled)

    def _build_advanced_tab(self) -> QWidget:
        """Build the Advanced tab: subsystems, volatility, DB path, YAML."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        layout.addWidget(self._build_subsystems_group())

        # -- Volatility section --
        vol_group = QGroupBox("Volatility (Yang-Zhang)")
        vol_form = QFormLayout(vol_group)
        vol_form.setSpacing(8)

        self._lookback_blocks = QSpinBox()
        self._lookback_blocks.setRange(10, 10_000)
        self._lookback_blocks.setToolTip(
            "Number of blocks to look back for volatility estimation "
            "(~52 s each; 200 ~ 2.9 hours)"
        )
        vol_form.addRow("Lookback Blocks:", self._lookback_blocks)

        self._yz_alpha = QDoubleSpinBox()
        self._yz_alpha.setRange(0.0, 1.0)
        self._yz_alpha.setSingleStep(0.01)
        self._yz_alpha.setDecimals(2)
        self._yz_alpha.setToolTip(
            "Yang-Zhang optimal weight (\u03b1).  Default 0.34."
        )
        vol_form.addRow("YZ Alpha:", self._yz_alpha)

        self._candle_agg_blocks = QSpinBox()
        self._candle_agg_blocks.setRange(1, 1_000)
        self._candle_agg_blocks.setValue(10)
        self._candle_agg_blocks.setSuffix(" blocks")
        self._candle_agg_blocks.setToolTip(
            "Aggregate N consecutive blocks into one OHLC candle to recover "
            "H/L variation when >90% of blocks are degenerate. "
            "Default 10 (~8.7 min). 1 = no aggregation (legacy)."
        )
        vol_form.addRow("Candle Aggregation:", self._candle_agg_blocks)

        layout.addWidget(vol_group)

        # -- Database path --
        db_group = QGroupBox("Database")
        db_form = QFormLayout(db_group)
        db_form.setSpacing(8)

        self._db_path = self._make_path_row(
            db_form, "DB Path:", "database_path",
            "Path to the SQLite database file.  The engine and this window "
            "both open it at startup, and every flag file between them lives "
            "beside it: a change applies after closing and reopening the "
            "GUI (which restarts the engine).",
            "SQLite Files (*.db *.sqlite *.sqlite3);;All Files (*)",
        )
        layout.addWidget(db_group)

        # -- Raw YAML editor --
        yaml_group = QGroupBox("Raw YAML Editor")
        yaml_layout = QVBoxLayout(yaml_group)
        yaml_layout.setSpacing(6)

        self._yaml_editor = QPlainTextEdit()
        self._yaml_editor.setPlaceholderText(
            "# Paste or edit raw YAML configuration here..."
        )
        # Apply a monospaced font for the editor.
        editor_font = QFont("JetBrains Mono", 10)
        editor_font.setStyleHint(QFont.StyleHint.Monospace)
        self._yaml_editor.setFont(editor_font)
        self._yaml_editor.setTabStopDistance(28.0)
        self._yaml_editor.setLineWrapMode(QPlainTextEdit.LineWrapMode.NoWrap)
        # Attach syntax highlighter.
        self._yaml_highlighter = _YamlHighlighter(
            self._yaml_editor.document()
        )
        yaml_layout.addWidget(self._yaml_editor, stretch=1)

        # Validate button and status.
        validate_row = QHBoxLayout()
        self._yaml_validate_btn = QPushButton("Validate YAML")
        self._yaml_validate_btn.setToolTip(
            "Parse the editor content and report any YAML syntax errors"
        )
        self._yaml_validate_btn.clicked.connect(self._on_validate_yaml)
        validate_row.addWidget(self._yaml_validate_btn)

        self._yaml_load_btn = QPushButton("Load from Editor")
        self._yaml_load_btn.setToolTip(
            "Replace all field values with the YAML in the editor"
        )
        self._yaml_load_btn.clicked.connect(self._on_load_from_editor)
        validate_row.addWidget(self._yaml_load_btn)

        self._yaml_status_label = QLabel("")
        self._yaml_status_label.setStyleSheet("font-size: 9pt;")
        validate_row.addWidget(self._yaml_status_label)
        validate_row.addStretch(1)
        yaml_layout.addLayout(validate_row)

        layout.addWidget(yaml_group, stretch=1)

        # Wire dirty tracking.
        #
        # [drive-by fix] These five said 10, and Advanced is 11 -- 10 is
        # Startup. Editing the YAML box put the unsaved marker on a tab whose
        # controls write straight to QSettings and are never part of a save,
        # while Advanced's own genuinely unsaved edits showed as clean. The
        # index comes from the tab_builders list in _build_ui.
        #
        # The Permuto master switch above is deliberately NOT in this flow:
        # it is a QSettings preference like the Startup and Appearance
        # controls, saved the instant it is clicked, so marking it "unsaved"
        # would be a lie about config.yaml.
        for _widget_signal in (
            self._lookback_blocks.valueChanged,
            self._yz_alpha.valueChanged,
            self._candle_agg_blocks.valueChanged,
            self._db_path.textChanged,
            self._yaml_editor.textChanged,
        ):
            _widget_signal.connect(
                lambda *_a, ti=11: self._mark_dirty(ti)
            )

        return page

    # -------------------------------------------------------------------
    # Wallet Link tab
    # -------------------------------------------------------------------

    def _build_wallet_link_tab(self) -> QWidget:
        """Build the Wallet Link tab: the Chia wallet and an optional Sage link.

        The Chia wallet group is the one that used to sit on the Connection
        tab; its widgets and config keys are unchanged.  The Sage link is
        new, off by default, and read-only for now (see
        gui/services/wallet_link.py).
        """
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        intro = QLabel(
            "Link XOPTrader to the wallet software on this computer. Both "
            "wallets run a local RPC server that only answers programs "
            "holding the wallet's own certificate, so nothing here leaves "
            "this machine. Use Detect to find the files, then Test Connection."
        )
        intro.setWordWrap(True)
        layout.addWidget(intro)

        # -- Chia wallet (official) --
        wl_group = QGroupBox("Chia wallet (official)")
        wl_form = QFormLayout(wl_group)
        wl_form.setSpacing(8)

        wl_help = QLabel(
            "XOPTrader trades through this wallet: it makes, takes and "
            "cancels offers over the Chia wallet RPC (port 9256 by default). "
            "The link is authenticated with the wallet's own private_wallet "
            "certificate from the Chia install."
        )
        wl_help.setWordWrap(True)
        wl_help.setStyleSheet(f"color: {_C.TEXT_SECONDARY};")
        wl_form.addRow(wl_help)

        self._wl_host = QLineEdit()
        self._wl_host.setPlaceholderText("localhost")
        self._wl_host.setToolTip("Hostname or IP of the Chia wallet RPC")
        wl_form.addRow("Host:", self._wl_host)

        self._wl_port = QSpinBox()
        self._wl_port.setRange(1, 65535)
        self._wl_port.setValue(9256)
        self._wl_port.setToolTip("TCP port of the Chia wallet RPC (default 9256)")
        wl_form.addRow("Port:", self._wl_port)

        self._wl_cert = self._make_path_row(
            wl_form, "SSL Cert:", "wallet_cert_path",
            "Path to wallet SSL certificate (.crt)",
            "Certificate Files (*.crt *.pem);;All Files (*)",
        )
        self._wl_key = self._make_path_row(
            wl_form, "SSL Key:", "wallet_key_path",
            "Path to wallet SSL private key (.key)",
            "Key Files (*.key *.pem);;All Files (*)",
        )

        # Fingerprints are uint32 (the engine reads read_uint32), so about
        # half of them exceed QSpinBox's signed 32-bit range.  A 0-decimal
        # QDoubleSpinBox holds every uint32 exactly.
        self._wl_fingerprint = QDoubleSpinBox()
        self._wl_fingerprint.setDecimals(0)
        self._wl_fingerprint.setRange(0, 4_294_967_295)
        self._wl_fingerprint.setValue(0)
        self._wl_fingerprint.setToolTip("Wallet fingerprint (integer)")
        wl_form.addRow("Fingerprint:", self._wl_fingerprint)

        self._wl_detect_btn = QPushButton("Detect")
        self._wl_detect_btn.setToolTip(
            "Fill these fields from the local Chia install\n"
            "(CHIA_ROOT, or ~/.chia/mainnet)"
        )
        self._wl_detect_btn.clicked.connect(
            lambda: self._on_wallet_link_detect("chia")
        )
        self._wl_test_btn = QPushButton("Test Connection")
        self._wl_test_btn.setToolTip(
            "Read sync state, fingerprint and XCH balance from the wallet RPC"
        )
        self._wl_test_btn.clicked.connect(
            lambda: self._start_wallet_probe("chia")
        )
        self._wl_test_result = QLabel("")
        self._wl_test_result.setWordWrap(True)
        # Shows text the wallet's server sent back: never rich text.
        self._wl_test_result.setTextFormat(Qt.TextFormat.PlainText)
        wl_test_row = QHBoxLayout()
        wl_test_row.addWidget(self._wl_detect_btn)
        wl_test_row.addWidget(self._wl_test_btn)
        wl_test_row.addWidget(self._wl_test_result, stretch=1)
        wl_form.addRow("", wl_test_row)

        layout.addWidget(wl_group)

        # -- Sage wallet --
        sg_group = QGroupBox("Sage wallet")
        sg_form = QFormLayout(sg_group)
        sg_form.setSpacing(8)

        sg_help = QLabel(
            "Sage keeps its RPC server off until you turn it on in Sage's "
            "settings (RPC server, port 9257). Linking Sage is read-only for "
            "now: XOPTrader can check Sage's sync state and balance, but it "
            "still trades through the Chia wallet above."
        )
        sg_help.setWordWrap(True)
        sg_help.setStyleSheet(f"color: {_C.TEXT_SECONDARY};")
        sg_form.addRow(sg_help)

        self._sage_enabled = QCheckBox("Link Sage wallet")
        self._sage_enabled.setChecked(False)
        self._sage_enabled.setToolTip(
            "Off by default. Saved as wallet_link.sage_enabled."
        )
        sg_form.addRow("", self._sage_enabled)

        self._sage_host = QLineEdit()
        self._sage_host.setPlaceholderText("127.0.0.1")
        self._sage_host.setToolTip(
            "Sage's RPC server only listens on this computer (127.0.0.1)"
        )
        sg_form.addRow("Host:", self._sage_host)

        self._sage_port = QSpinBox()
        self._sage_port.setRange(1, 65535)
        self._sage_port.setValue(9257)
        self._sage_port.setToolTip("TCP port of the Sage RPC (default 9257)")
        sg_form.addRow("Port:", self._sage_port)

        self._sage_cert = self._make_path_row(
            sg_form, "SSL Cert:", "sage_cert_path",
            "Sage's wallet.crt, in the ssl folder of Sage's data folder",
            "Certificate Files (*.crt *.pem);;All Files (*)",
        )
        self._sage_key = self._make_path_row(
            sg_form, "SSL Key:", "sage_key_path",
            "Sage's wallet.key, next to wallet.crt",
            "Key Files (*.key *.pem);;All Files (*)",
        )

        self._sage_detect_btn = QPushButton("Detect")
        self._sage_detect_btn.setToolTip(
            "Find Sage's data folder, certificate and RPC port"
        )
        self._sage_detect_btn.clicked.connect(
            lambda: self._on_wallet_link_detect("sage")
        )
        self._sage_test_btn = QPushButton("Test Connection")
        self._sage_test_btn.setToolTip(
            "Read Sage's version, logged-in wallet, sync progress and balance"
        )
        self._sage_test_btn.clicked.connect(
            lambda: self._start_wallet_probe("sage")
        )
        self._sage_test_result = QLabel("")
        self._sage_test_result.setWordWrap(True)
        # Shows text the wallet's server sent back: never rich text.
        self._sage_test_result.setTextFormat(Qt.TextFormat.PlainText)
        sg_test_row = QHBoxLayout()
        sg_test_row.addWidget(self._sage_detect_btn)
        sg_test_row.addWidget(self._sage_test_btn)
        sg_test_row.addWidget(self._sage_test_result, stretch=1)
        sg_form.addRow("", sg_test_row)

        layout.addWidget(sg_group)
        layout.addStretch(1)

        for widget in (
            self._wl_host, self._wl_cert, self._wl_key,
            self._sage_host, self._sage_cert, self._sage_key,
        ):
            widget.textChanged.connect(lambda _t, ti=12: self._mark_dirty(ti))
        for widget in (self._wl_port, self._wl_fingerprint, self._sage_port):
            widget.valueChanged.connect(lambda _v, ti=12: self._mark_dirty(ti))
        self._sage_enabled.stateChanged.connect(
            lambda _s, ti=12: self._mark_dirty(ti)
        )

        return page

    # -------------------------------------------------------------------
    # Fees tab
    # -------------------------------------------------------------------

    def _build_fees_tab(self) -> QWidget:
        """Build the Fees & Reserves tab.

        Two halves of one question.  The top half is what the bot may SPEND
        on fees (budget, range, adaptive selection); the bottom half is what
        it must KEEP so it can still pay them -- the XCH floors on Chia and
        the ETH gas reserve on Base.  A bot that trades its last mojo into
        an offer holds inventory it cannot move, so these floors are the
        difference between a slow day and a stuck wallet.
        """
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        # -- Fee Budget --
        budget_group = QGroupBox("Fee Budget")
        budget_form = QFormLayout(budget_group)
        budget_form.setSpacing(8)

        self._fees_enabled = QCheckBox("Enable fee tracking")
        self._fees_enabled.setChecked(True)
        self._fees_enabled.setToolTip(
            "Master switch for fee budget tracking and fee-vs-gain gating. "
            "When disabled, the static offer_fee_mojos value from the strategy "
            "section in config.yaml (or the Advanced YAML editor) is used unchanged."
        )
        budget_form.addRow("", self._fees_enabled)

        self._daily_budget_mojos = QDoubleSpinBox()
        self._daily_budget_mojos.setRange(0, 1_000_000_000_000)
        self._daily_budget_mojos.setDecimals(0)
        self._daily_budget_mojos.setSingleStep(1_000_000_000)
        self._daily_budget_mojos.setValue(10_000_000_000)
        self._daily_budget_mojos.setSuffix(" mojos")
        self._daily_budget_mojos.setToolTip(
            "Maximum fees allowed per 24-hour rolling window, in mojos "
            "(1 XCH = 1 000 000 000 000 mojos). Default 10 000 000 000 = 0.01 XCH."
        )
        budget_form.addRow("Daily Budget:", self._daily_budget_mojos)

        self._fee_to_gain_max_ratio = QDoubleSpinBox()
        self._fee_to_gain_max_ratio.setRange(0.0, 1.0)
        self._fee_to_gain_max_ratio.setSingleStep(0.01)
        self._fee_to_gain_max_ratio.setDecimals(2)
        self._fee_to_gain_max_ratio.setValue(0.30)
        self._fee_to_gain_max_ratio.setToolTip(
            "Skip posting a tier when fee/expected_gain exceeds this ratio. "
            "Default 0.30 = 30%."
        )
        budget_form.addRow("Fee / Gain Max Ratio:", self._fee_to_gain_max_ratio)

        self._fee_window_blocks = QSpinBox()
        self._fee_window_blocks.setRange(1, 100_000)
        self._fee_window_blocks.setValue(1662)
        self._fee_window_blocks.setSuffix(" blocks")
        self._fee_window_blocks.setToolTip(
            "Rolling window used for the daily budget calculation "
            "(default 1662 ≈ 24 h at 52 s/block)."
        )
        budget_form.addRow("Budget Window:", self._fee_window_blocks)

        layout.addWidget(budget_group)

        # -- Fee Range --
        range_group = QGroupBox("Fee Range")
        range_form = QFormLayout(range_group)
        range_form.setSpacing(8)

        self._min_fee_mojos = QDoubleSpinBox()
        self._min_fee_mojos.setRange(0, 1_000_000_000_000)
        self._min_fee_mojos.setDecimals(0)
        self._min_fee_mojos.setSingleStep(1_000_000)
        self._min_fee_mojos.setValue(5_000_000)
        self._min_fee_mojos.setSuffix(" mojos")
        self._min_fee_mojos.setToolTip(
            "Fee floor — never pay less than this per offer/cancel "
            "(default 5 000 000 = 0.000005 XCH)."
        )
        range_form.addRow("Min Fee:", self._min_fee_mojos)

        self._max_fee_mojos = QDoubleSpinBox()
        self._max_fee_mojos.setRange(0, 1_000_000_000_000)
        self._max_fee_mojos.setDecimals(0)
        self._max_fee_mojos.setSingleStep(10_000_000)
        self._max_fee_mojos.setValue(100_000_000)
        self._max_fee_mojos.setSuffix(" mojos")
        self._max_fee_mojos.setToolTip(
            "Fee ceiling — never pay more than this per offer/cancel "
            "(default 100 000 000 = 0.0001 XCH)."
        )
        range_form.addRow("Max Fee:", self._max_fee_mojos)

        # Enforce invariant: min_fee_mojos <= max_fee_mojos
        def _on_min_fee_changed(value: float) -> None:
            if self._max_fee_mojos.value() < value:
                self._max_fee_mojos.blockSignals(True)
                self._max_fee_mojos.setValue(value)
                self._max_fee_mojos.blockSignals(False)

        def _on_max_fee_changed(value: float) -> None:
            if self._min_fee_mojos.value() > value:
                self._min_fee_mojos.blockSignals(True)
                self._min_fee_mojos.setValue(value)
                self._min_fee_mojos.blockSignals(False)

        self._min_fee_mojos.valueChanged.connect(_on_min_fee_changed)
        self._max_fee_mojos.valueChanged.connect(_on_max_fee_changed)

        layout.addWidget(range_group)

        # -- Adaptive Fees --
        adaptive_group = QGroupBox("Adaptive Fee Selection")
        adaptive_form = QFormLayout(adaptive_group)
        adaptive_form.setSpacing(8)

        self._adaptive_fee_enabled = QCheckBox("Enable adaptive fees")
        self._adaptive_fee_enabled.setToolTip(
            "Query the full-node get_fee_estimate endpoint to pay the smallest fee "
            "likely to achieve timely inclusion based on current mempool state."
        )
        adaptive_form.addRow("", self._adaptive_fee_enabled)

        layout.addWidget(adaptive_group)

        # -- Chia balance reserves --
        # strategy.* keys; grouped here because they answer the same
        # question as the budget above, from the other side of the ledger.
        chia_group = QGroupBox("Chia Balance Reserves (XCH)")
        chia_form = QFormLayout(chia_group)
        chia_form.setSpacing(8)

        self._fee_reserve_xch = QDoubleSpinBox()
        self._fee_reserve_xch.setRange(0.0, 100.0)
        self._fee_reserve_xch.setSingleStep(0.5)
        self._fee_reserve_xch.setDecimals(2)
        self._fee_reserve_xch.setValue(1.0)
        self._fee_reserve_xch.setSuffix(" XCH")
        self._fee_reserve_xch.setToolTip(
            "XCH to hold back from offer allocation for paying on-chain "
            "fees (offer creation and cancellation).  Deducted from the "
            "capital pool before tier sizing, so offers never lock the "
            "last N XCH of spendable balance.  This unlocked XCH is also "
            "what de facto funds warp.green bridge costs -- the 0.001 XCH "
            "toll on every unwrap burn and the claim fee on every wrap -- "
            "which draw from spendable balance outside the engine's "
            "knowledge.  0.5 XCH covers ~500 unwrap tolls.  "
            "Default: 1.0 XCH."
        )
        chia_form.addRow("XCH Fee Reserve:", self._fee_reserve_xch)

        self._fee_min_spendable_xch = QDoubleSpinBox()
        self._fee_min_spendable_xch.setRange(0.0, 100.0)
        self._fee_min_spendable_xch.setSingleStep(0.01)
        self._fee_min_spendable_xch.setDecimals(4)
        self._fee_min_spendable_xch.setValue(0.01)
        self._fee_min_spendable_xch.setSuffix(" XCH")
        self._fee_min_spendable_xch.setToolTip(
            "Hard gate on posting offers: when spendable XCH is below this, "
            "the bot stops creating new offers rather than spending its "
            "last mojos on fees.  Unlike the reserve above -- which shrinks "
            "the capital pool -- this simply refuses to act.  "
            "Default: 0.01 XCH."
        )
        chia_form.addRow("Min Spendable (maker):", self._fee_min_spendable_xch)

        self._taker_min_spendable_xch = QDoubleSpinBox()
        self._taker_min_spendable_xch.setRange(0.0, 100.0)
        self._taker_min_spendable_xch.setSingleStep(0.05)
        self._taker_min_spendable_xch.setDecimals(3)
        self._taker_min_spendable_xch.setValue(0.25)
        self._taker_min_spendable_xch.setSuffix(" XCH")
        self._taker_min_spendable_xch.setToolTip(
            "Preflight floor for strategies that TAKE offers (arbitrage, "
            "rebalancing).  Taking costs more than making -- the spend has "
            "to clear alongside whatever else is already in flight -- so "
            "this sits well above the maker gate.  Default: 0.25 XCH."
        )
        chia_form.addRow("Min Spendable (taker):", self._taker_min_spendable_xch)

        layout.addWidget(chia_group)

        # -- Base gas reserve --
        base_group = QGroupBox("Base Gas Reserve (ETH)")
        base_form = QFormLayout(base_group)
        base_form.setSpacing(8)

        self._min_base_eth = QDoubleSpinBox()
        self._min_base_eth.setRange(0.0, 1.0)
        self._min_base_eth.setSingleStep(0.001)
        self._min_base_eth.setDecimals(4)
        self._min_base_eth.setValue(0.005)
        self._min_base_eth.setSuffix(" ETH")
        self._min_base_eth.setToolTip(
            "Base ETH the hot wallet should keep on hand for gas.  The Warp "
            "and Base Wallet pages warn when the balance falls below it, so "
            "you refuel BEFORE work starts refusing.  This is your comfort "
            "line, not the protocol limit: the engine needs roughly 0.0003 "
            "ETH to sign a relay at all, so keep this comfortably above "
            "that.  0 switches the warning off.  Default: 0.005 ETH."
        )
        base_form.addRow("Min Base ETH:", self._min_base_eth)

        base_hint = QLabel(
            "Gas pays for bridge relays, wallet sends and key rotation. "
            "Only meaningful when the warp.green bridge is enabled."
        )
        base_hint.setWordWrap(True)
        base_hint.setStyleSheet(
            f"color: {_C.TEXT_SECONDARY}; font-size: 9pt;"
        )
        base_form.addRow("", base_hint)

        # [WARP-GUI 2026-10-24] ETH fee reserve: the warp rebalancer's ETH
        # band (warp.rebalance.eth), which tops ETH back up when it falls
        # below the band and wraps any excess into milliETH on Base.
        self._eth_auto_topup = QCheckBox("Auto top-up the ETH fee reserve")
        self._eth_auto_topup.setToolTip(
            "Keep the Base hot wallet's ETH near the target below. When ETH "
            "falls below target − tolerance it is topped back up to the "
            "target from milliETH already held on Base; above target + "
            "tolerance the excess is wrapped into milliETH (still ETH, ready "
            "to top up from later). Writes warp.rebalance.eth and enables "
            "the rebalancer. Automatic USDC bridging keeps working while it "
            "is on: the rebalancer runs it after any gas top-up."
        )
        base_form.addRow("", self._eth_auto_topup)

        self._eth_reserve_target = QDoubleSpinBox()
        self._eth_reserve_target.setRange(0.0004, 1000.0)
        self._eth_reserve_target.setSingleStep(0.001)
        self._eth_reserve_target.setDecimals(4)
        self._eth_reserve_target.setValue(0.01)
        self._eth_reserve_target.setSuffix(" ETH")
        self._eth_reserve_target.setToolTip(
            "The ETH balance the fee reserve is topped back up to."
        )
        base_form.addRow("ETH Fee Reserve Target:", self._eth_reserve_target)

        self._eth_reserve_tol = QDoubleSpinBox()
        self._eth_reserve_tol.setRange(0.1, 100.0)
        self._eth_reserve_tol.setSingleStep(5.0)
        self._eth_reserve_tol.setDecimals(1)
        self._eth_reserve_tol.setValue(20.0)
        self._eth_reserve_tol.setSuffix(" %")
        self._eth_reserve_tol.setToolTip(
            "How far ETH may drift from the target before a top-up (or a "
            "wrap of the excess) fires. The band's bottom must stay above the "
            "0.0003 ETH the bridge needs to sign at all, and its half-width "
            "must be at least 0.0006 ETH so each action's own gas cannot "
            "push it straight back out."
        )
        base_form.addRow("Top-up Tolerance:", self._eth_reserve_tol)

        layout.addWidget(base_group)

        # [MILLIETH-TOPUP 2026-10-24] wmilliETH.b on Chia as the ETH
        # reserve's source: kept unsold by the engine, unwrapped to Base by
        # the rebalancer, and optionally bought on Dexie when none is held.
        wm_group = QGroupBox("ETH Top-up from wmilliETH.b")
        wm_form = QFormLayout(wm_group)
        wm_form.setSpacing(8)

        self._wm_gas_reserve = QDoubleSpinBox()
        self._wm_gas_reserve.setRange(0.0, 1_000_000.0)
        self._wm_gas_reserve.setSingleStep(1.0)
        self._wm_gas_reserve.setDecimals(3)
        self._wm_gas_reserve.setValue(1.0)
        self._wm_gas_reserve.setSuffix(" wmilliETH.b")
        self._wm_gas_reserve.setToolTip(
            "The engine's sell offers always leave at least this much "
            "wmilliETH.b in the wallet, so there is some to unwrap for gas. "
            "1 wmilliETH.b = 0.001 ETH. Replaces Min Reserve Balance for this "
            "coin (strategy.asset_reserve_units). Applies to the running "
            "engine at its next heartbeat after Save."
        )
        wm_form.addRow("Keep Unsold:", self._wm_gas_reserve)

        self._wm_source = QCheckBox("Top up ETH from wmilliETH.b on Chia")
        self._wm_source.setToolTip(
            "When ETH falls below the band and no milliETH is left on Base, "
            "unwrap wmilliETH.b from the Chia wallet to Base, where the next "
            "top-up turns it into ETH. Needs Auto top-up above, and starts "
            "only after one manual wmilliETH.b unwrap has completed "
            "(warp.rebalance.wmillieth.enabled)."
        )
        wm_form.addRow("", self._wm_source)

        self._wm_unwrap_cap = QDoubleSpinBox()
        self._wm_unwrap_cap.setRange(0.001, 1_000_000.0)
        self._wm_unwrap_cap.setSingleStep(1.0)
        self._wm_unwrap_cap.setDecimals(3)
        self._wm_unwrap_cap.setValue(10.0)
        self._wm_unwrap_cap.setSuffix(" wmilliETH.b")
        self._wm_unwrap_cap.setToolTip(
            "The most any one wmilliETH.b unwrap may move, automatic or "
            "manual (warp.max_unwrap_millieth)."
        )
        self._wm_unwrap_unlimited = QCheckBox("Unlimited")
        wm_cap_row = QHBoxLayout()
        wm_cap_row.addWidget(self._wm_unwrap_cap)
        wm_cap_row.addWidget(self._wm_unwrap_unlimited)
        wm_cap_row.addStretch(1)
        wm_form.addRow("Max per Unwrap:", wm_cap_row)

        self._wm_buy = QCheckBox("Buy wmilliETH.b on Dexie when none is held")
        self._wm_buy.setToolTip(
            "With no wmilliETH.b to unwrap, take one Dexie ask for it, paid in "
            "XCH. The offer must read exactly as listed in your own wallet, "
            "may not be one of your own asks, must be priced within the "
            "premium below of CoinGecko's ETH/XCH, and may not spend the "
            "engine's XCH fee reserve. One buy per rebalance cooldown "
            "(warp.rebalance.wmillieth.buy_on_dexie)."
        )
        wm_form.addRow("", self._wm_buy)

        self._wm_premium = QDoubleSpinBox()
        self._wm_premium.setRange(0.1, 50.0)
        self._wm_premium.setSingleStep(0.5)
        self._wm_premium.setDecimals(1)
        self._wm_premium.setValue(3.0)
        self._wm_premium.setSuffix(" %")
        self._wm_premium.setToolTip(
            "The most a Dexie buy may pay above CoinGecko's price "
            "(warp.rebalance.wmillieth.max_premium_pct)."
        )
        wm_form.addRow("Max Premium:", self._wm_premium)

        self._wm_max_spend = QDoubleSpinBox()
        self._wm_max_spend.setRange(0.001, 1_000.0)
        self._wm_max_spend.setSingleStep(1.0)
        self._wm_max_spend.setDecimals(3)
        self._wm_max_spend.setValue(25.0)
        self._wm_max_spend.setSuffix(" XCH")
        self._wm_max_spend.setToolTip(
            "The most XCH any one Dexie buy may spend "
            "(warp.rebalance.wmillieth.max_spend_xch)."
        )
        wm_form.addRow("Max XCH per Buy:", self._wm_max_spend)

        layout.addWidget(wm_group)

        # [WARP-GUI 2026-10-24] warp.green bridge (USDC on Base -> Chia).
        warp_group = QGroupBox("warp.green Bridge (USDC)")
        warp_form = QFormLayout(warp_group)
        warp_form.setSpacing(8)

        self._warp_auto_bridge = QCheckBox("Auto-bridge USDC deposits to Chia")
        self._warp_auto_bridge.setToolTip(
            "Bridge USDC that arrives in the Base hot wallet without waiting "
            "for Bridge now (warp.auto_bridge)."
        )
        warp_form.addRow("", self._warp_auto_bridge)

        self._warp_min_auto = QDoubleSpinBox()
        self._warp_min_auto.setRange(0.0, 1_000_000.0)
        self._warp_min_auto.setSingleStep(10.0)
        self._warp_min_auto.setDecimals(3)
        self._warp_min_auto.setSuffix(" USDC")
        self._warp_min_auto.setToolTip(
            "Automatic bridging waits until at least this much is bridgeable, "
            "so dust deposits don't each pay the bridge's costs. Bridge now "
            "ignores it (warp.min_auto_bridge_usdc)."
        )
        warp_form.addRow("Auto-bridge Minimum:", self._warp_min_auto)

        self._warp_max = QDoubleSpinBox()
        # 0.002 USDC is the smallest bridge that can complete (the bridge's
        # tip takes at least 0.001); a lower cap would block every bridge.
        self._warp_max.setRange(0.002, 1_000_000.0)
        self._warp_max.setSingleStep(10.0)
        self._warp_max.setDecimals(3)
        self._warp_max.setValue(5.0)
        self._warp_max.setSuffix(" USDC")
        self._warp_max.setToolTip(
            "The most any one warp may move, automatic or Bridge now -- the "
            "blast radius of a mis-click (warp.max_auto_bridge_usdc)."
        )
        self._warp_max_unlimited = QCheckBox("Unlimited")
        self._warp_max_unlimited.setToolTip(
            "No per-warp limit: any balance may be bridged in one job."
        )
        max_row = QHBoxLayout()
        max_row.addWidget(self._warp_max)
        max_row.addWidget(self._warp_max_unlimited)
        max_row.addStretch(1)
        warp_form.addRow("Max per Warp:", max_row)

        self._warp_keep = QDoubleSpinBox()
        self._warp_keep.setRange(0.0, 1_000_000.0)
        self._warp_keep.setSingleStep(5.0)
        self._warp_keep.setDecimals(3)
        self._warp_keep.setSuffix(" USDC")
        self._warp_keep.setToolTip(
            "USDC always left in the Base hot wallet when the bridge sizes a "
            "job itself: every automatic bridge, and Bridge now with no "
            "amount typed. A typed amount is bridged as typed. "
            "(warp.keep_usdc_on_base; 0 = bridge everything.)"
        )
        warp_form.addRow("Keep on Base:", self._warp_keep)

        self._warp_caps_warn = QLabel()
        self._warp_caps_warn.setWordWrap(True)
        self._warp_caps_warn.setStyleSheet(f"color: {_C.WARNING_YELLOW};")
        self._warp_caps_warn.setVisible(False)
        warp_form.addRow("", self._warp_caps_warn)

        self._warp_absent_hint = QLabel(
            "These apply once a warp: section exists in config.yaml "
            "(enable the bridge there first)."
        )
        self._warp_absent_hint.setWordWrap(True)
        self._warp_absent_hint.setStyleSheet(
            f"color: {_C.TEXT_SECONDARY}; font-size: 9pt;"
        )
        warp_form.addRow("", self._warp_absent_hint)

        layout.addWidget(warp_group)
        layout.addStretch(1)

        # Warp state loaded from disk: whether a warp: section exists (the
        # bridge keys are only written then), and its rebalance block (kept
        # whole except the ETH band this page owns).
        self._warp_section_present = False
        self._loaded_rebalance: Optional[dict] = None

        # Loaded values as written on disk, and which numeric fields the
        # operator has touched since: an untouched field is written back
        # VERBATIM, so a value the spin box cannot represent exactly (more
        # decimals, outside its range) is never silently changed by an
        # unrelated save.
        self._warp_loaded_raw: dict[str, Any] = {}
        self._warp_edited: set[str] = set()
        for key, sb in (("min_auto_bridge_usdc", self._warp_min_auto),
                        ("max_auto_bridge_usdc", self._warp_max),
                        ("keep_usdc_on_base", self._warp_keep),
                        ("eth.target", self._eth_reserve_target),
                        ("eth.tolerance_pct", self._eth_reserve_tol),
                        ("max_unwrap_millieth", self._wm_unwrap_cap),
                        ("wm.max_premium_pct", self._wm_premium),
                        ("wm.max_spend_xch", self._wm_max_spend)):
            sb.valueChanged.connect(
                lambda _v, k=key: self._warp_edited.add(k))
        # The gas reserve is an ENGINE setting (strategy.*): written when it
        # was on disk or the operator touched it, never invented.
        self._wm_reserve_loaded: Optional[float] = None
        self._wm_reserve_edited = False
        self._wm_gas_reserve.valueChanged.connect(
            lambda _v: setattr(self, "_wm_reserve_edited", True))
        self._wm_gas_reserve.valueChanged.connect(
            lambda _v, ti=5: self._mark_dirty(ti))
        self._wm_unwrap_cap_unlimited_loaded = False
        # [review] Toggling Unlimited is an edit of the cap: unticking it
        # after a save that wrote "unlimited" must write the finite value,
        # or the deep merge keeps unlimited unwraps on disk. Reset after
        # every load (which sets the box itself).
        self._wm_unwrap_unlimited_toggled = False
        self._wm_unwrap_unlimited.stateChanged.connect(
            lambda _s: setattr(self, "_wm_unwrap_unlimited_toggled", True))
        for cb in (self._warp_auto_bridge, self._warp_max_unlimited,
                   self._eth_auto_topup, self._wm_source,
                   self._wm_unwrap_unlimited, self._wm_buy):
            cb.stateChanged.connect(lambda _s, ti=5: self._mark_dirty(ti))
            cb.stateChanged.connect(lambda _s: self._refresh_warp_controls())
        for sb in (self._warp_min_auto, self._warp_max, self._warp_keep,
                   self._eth_reserve_target, self._eth_reserve_tol,
                   self._wm_unwrap_cap, self._wm_premium, self._wm_max_spend):
            sb.valueChanged.connect(lambda _v, ti=5: self._mark_dirty(ti))
            sb.valueChanged.connect(lambda _v: self._refresh_warp_controls())
        self._refresh_warp_controls()

        # Wire dirty tracking (tab index 5).
        self._fees_enabled.stateChanged.connect(
            lambda _s, ti=5: self._mark_dirty(ti)
        )
        self._adaptive_fee_enabled.stateChanged.connect(
            lambda _s, ti=5: self._mark_dirty(ti)
        )
        for widget in (
            self._daily_budget_mojos, self._fee_to_gain_max_ratio,
            self._min_fee_mojos, self._max_fee_mojos,
            self._fee_reserve_xch, self._fee_min_spendable_xch,
            self._taker_min_spendable_xch, self._min_base_eth,
        ):
            widget.valueChanged.connect(lambda _v, ti=5: self._mark_dirty(ti))
        self._fee_window_blocks.valueChanged.connect(
            lambda _v, ti=5: self._mark_dirty(ti)
        )

        return page

    # -------------------------------------------------------------------
    # Arbitrage tab
    # -------------------------------------------------------------------

    def _build_arbitrage_tab(self) -> QWidget:
        """Build the Arbitrage tab: triangular, CEX-DEX, cross-DEX, cross-bridge."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        # -- Master switch --
        arb_top_group = QGroupBox("Arbitrage Detection")
        arb_top_form = QFormLayout(arb_top_group)
        arb_top_form.setSpacing(8)

        self._arb_enabled = QCheckBox("Enable arbitrage scanning")
        self._arb_enabled.setChecked(True)
        self._arb_enabled.setToolTip(
            "Master switch for all arbitrage detection modules."
        )
        arb_top_form.addRow("", self._arb_enabled)

        layout.addWidget(arb_top_group)

        # -- Triangular --
        tri_group = QGroupBox("Triangular Arbitrage (XCH \u2192 A \u2192 B \u2192 XCH)")
        tri_form = QFormLayout(tri_group)
        tri_form.setSpacing(8)

        self._tri_min_profit_bps = QSpinBox()
        self._tri_min_profit_bps.setRange(0, 10_000)
        self._tri_min_profit_bps.setValue(30)
        self._tri_min_profit_bps.setSuffix(" bps")
        self._tri_min_profit_bps.setToolTip(
            "Minimum net profit after all fees and estimated slippage."
        )
        tri_form.addRow("Min Net Profit:", self._tri_min_profit_bps)

        self._tri_slippage_bps = QSpinBox()
        self._tri_slippage_bps.setRange(0, 1_000)
        self._tri_slippage_bps.setValue(10)
        self._tri_slippage_bps.setSuffix(" bps")
        self._tri_slippage_bps.setToolTip("Per-leg slippage estimate.")
        tri_form.addRow("Per-Leg Slippage:", self._tri_slippage_bps)

        self._tri_per_leg_fee_bps = QSpinBox()
        self._tri_per_leg_fee_bps.setRange(0, 1_000)
        self._tri_per_leg_fee_bps.setValue(5)
        self._tri_per_leg_fee_bps.setSuffix(" bps")
        self._tri_per_leg_fee_bps.setToolTip(
            "Blockchain settlement fee per hop, in basis points."
        )
        tri_form.addRow("Per-Leg Settlement Fee:", self._tri_per_leg_fee_bps)

        layout.addWidget(tri_group)

        # -- CEX-DEX --
        cex_group = QGroupBox("CEX-DEX Arbitrage (dexie vs OKX/MEXC/Gate)")
        cex_form = QFormLayout(cex_group)
        cex_form.setSpacing(8)

        self._cex_dex_min_edge_bps = QSpinBox()
        self._cex_dex_min_edge_bps.setRange(0, 10_000)
        self._cex_dex_min_edge_bps.setValue(50)
        self._cex_dex_min_edge_bps.setSuffix(" bps")
        self._cex_dex_min_edge_bps.setToolTip(
            "Minimum raw edge to flag a CEX-DEX opportunity."
        )
        cex_form.addRow("Min Edge:", self._cex_dex_min_edge_bps)

        self._cex_dex_max_edge_bps = QSpinBox()
        self._cex_dex_max_edge_bps.setRange(0, 100_000)
        self._cex_dex_max_edge_bps.setValue(500)
        self._cex_dex_max_edge_bps.setSuffix(" bps")
        self._cex_dex_max_edge_bps.setToolTip(
            "Reject edges above this threshold as likely stale data."
        )
        cex_form.addRow("Max Edge (stale filter):", self._cex_dex_max_edge_bps)

        self._cex_fee_bps = QSpinBox()
        self._cex_fee_bps.setRange(0, 1_000)
        self._cex_fee_bps.setValue(10)
        self._cex_fee_bps.setSuffix(" bps")
        self._cex_fee_bps.setToolTip(
            "CEX taker fee in basis points (OKX VIP0 = 10 bps)."
        )
        cex_form.addRow("CEX Taker Fee:", self._cex_fee_bps)

        layout.addWidget(cex_group)

        # -- Cross-DEX --
        xdex_group = QGroupBox("Cross-DEX Arbitrage (dexie vs TibetSwap AMM)")
        xdex_form = QFormLayout(xdex_group)
        xdex_form.setSpacing(8)

        self._cross_dex_min_edge_bps = QSpinBox()
        self._cross_dex_min_edge_bps.setRange(0, 10_000)
        self._cross_dex_min_edge_bps.setValue(15)
        self._cross_dex_min_edge_bps.setSuffix(" bps")
        self._cross_dex_min_edge_bps.setToolTip(
            "Lower threshold — both legs are on-chain atomic."
        )
        xdex_form.addRow("Min Edge:", self._cross_dex_min_edge_bps)

        self._tibetswap_fee_bps = QSpinBox()
        self._tibetswap_fee_bps.setRange(0, 1_000)
        self._tibetswap_fee_bps.setValue(70)
        self._tibetswap_fee_bps.setSuffix(" bps")
        self._tibetswap_fee_bps.setToolTip(
            "TibetSwap v2 swap fee (0.7% = 70 bps)."
        )
        xdex_form.addRow("TibetSwap Fee:", self._tibetswap_fee_bps)

        layout.addWidget(xdex_group)

        # -- Cross-Bridge --
        xbridge_group = QGroupBox("Cross-Bridge Arbitrage (wUSDC vs wUSDC.b)")
        xbridge_form = QFormLayout(xbridge_group)
        xbridge_form.setSpacing(8)

        self._cross_bridge_min_edge_bps = QSpinBox()
        self._cross_bridge_min_edge_bps.setRange(0, 10_000)
        self._cross_bridge_min_edge_bps.setValue(20)
        self._cross_bridge_min_edge_bps.setSuffix(" bps")
        self._cross_bridge_min_edge_bps.setToolTip(
            "Minimum divergence for same-underlying cross-bridge arbitrage."
        )
        xbridge_form.addRow("Min Edge:", self._cross_bridge_min_edge_bps)

        self._bridge_cost_bps = QSpinBox()
        self._bridge_cost_bps.setRange(0, 1_000)
        self._bridge_cost_bps.setValue(15)
        self._bridge_cost_bps.setSuffix(" bps")
        self._bridge_cost_bps.setToolTip(
            "warp.green bridge round-trip cost in basis points."
        )
        xbridge_form.addRow("Bridge Round-Trip Cost:", self._bridge_cost_bps)

        layout.addWidget(xbridge_group)

        # -- General --
        arb_gen_group = QGroupBox("General")
        arb_gen_form = QFormLayout(arb_gen_group)
        arb_gen_form.setSpacing(8)

        self._arb_max_position = QSpinBox()
        self._arb_max_position.setRange(1, 1_000_000)
        self._arb_max_position.setValue(100)
        self._arb_max_position.setToolTip(
            "Maximum base-asset units per arbitrage trade."
        )
        arb_gen_form.addRow("Max Position Size:", self._arb_max_position)

        self._arb_default_confidence = QDoubleSpinBox()
        self._arb_default_confidence.setRange(0.0, 1.0)
        self._arb_default_confidence.setSingleStep(0.05)
        self._arb_default_confidence.setDecimals(2)
        self._arb_default_confidence.setValue(0.75)
        self._arb_default_confidence.setToolTip(
            "Base confidence score when order-book depth is unknown."
        )
        arb_gen_form.addRow("Default Confidence:", self._arb_default_confidence)

        self._arb_min_confidence = QDoubleSpinBox()
        self._arb_min_confidence.setRange(0.0, 1.0)
        self._arb_min_confidence.setSingleStep(0.05)
        self._arb_min_confidence.setDecimals(2)
        self._arb_min_confidence.setValue(0.40)
        self._arb_min_confidence.setToolTip(
            "Discard arbitrage opportunities whose confidence falls below this threshold."
        )
        arb_gen_form.addRow("Min Confidence Threshold:", self._arb_min_confidence)

        layout.addWidget(arb_gen_group)
        layout.addStretch(1)

        # Wire dirty tracking (tab index 6).
        self._arb_enabled.stateChanged.connect(
            lambda _s, ti=6: self._mark_dirty(ti)
        )
        for widget in (
            self._tri_min_profit_bps, self._tri_slippage_bps,
            self._tri_per_leg_fee_bps,
            self._cex_dex_min_edge_bps, self._cex_dex_max_edge_bps,
            self._cex_fee_bps,
            self._cross_dex_min_edge_bps, self._tibetswap_fee_bps,
            self._cross_bridge_min_edge_bps, self._bridge_cost_bps,
            self._arb_max_position,
        ):
            widget.valueChanged.connect(lambda _v, ti=6: self._mark_dirty(ti))
        for widget in (self._arb_default_confidence, self._arb_min_confidence):
            widget.valueChanged.connect(lambda _v, ti=6: self._mark_dirty(ti))

        return page

    # -------------------------------------------------------------------
    # Depeg & Aging tab
    # -------------------------------------------------------------------

    def _build_depeg_aging_tab(self) -> QWidget:
        """Build the Depeg & Aging tab: global depeg + inventory aging.

        [PEGSUSPEND] Also hosts the live per-asset peg panel: each declared
        peg's current state, and the re-enable button for a suspended one.
        The panel polls the metrics service (set via set_peg_services) every
        few seconds; with no engine connected it says so instead of
        guessing.
        """
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        # -- [PEGSUSPEND] Live peg status + operator re-enable ---------------
        peg_group = QGroupBox("Pegged Assets (live)")
        peg_v = QVBoxLayout(peg_group)
        self._peg_rows_host = QWidget()
        self._peg_rows_layout = QVBoxLayout(self._peg_rows_host)
        self._peg_rows_layout.setContentsMargins(0, 0, 0, 0)
        self._peg_rows_layout.setSpacing(6)
        self._peg_placeholder = QLabel(
            "No engine connected -- live peg state appears here while the "
            "engine runs. A SUSPENDED asset has lost its peg: its declared "
            "par is ignored, every pair touching it is disabled, and its "
            "resting offers were cancelled. Re-enabling is your judgement "
            "call, not the chart's -- detection re-arms from zero, so a "
            "still-broken peg re-suspends on its own."
        )
        self._peg_placeholder.setWordWrap(True)
        self._peg_placeholder.setStyleSheet(f"color: {_C.TEXT_SECONDARY};")
        self._peg_rows_layout.addWidget(self._peg_placeholder)
        peg_v.addWidget(self._peg_rows_host)
        layout.addWidget(peg_group)

        self._peg_metrics_getter = None
        self._peg_reenable_cb = None
        self._peg_timer = QTimer(self)
        self._peg_timer.setInterval(5000)
        self._peg_timer.timeout.connect(self._refresh_peg_panel)

        # -- Depeg Monitoring --
        depeg_group = QGroupBox("Depeg Monitoring (Global Defaults)")
        depeg_form = QFormLayout(depeg_group)
        depeg_form.setSpacing(8)

        self._depeg_enabled = QCheckBox("Enable depeg monitoring")
        self._depeg_enabled.setChecked(True)
        self._depeg_enabled.setToolTip(
            "Master switch for stablecoin peg deviation monitoring. "
            "Per-pair thresholds are configured in the Trading Pairs tab."
        )
        depeg_form.addRow("", self._depeg_enabled)

        self._depeg_warn_pct = QDoubleSpinBox()
        self._depeg_warn_pct.setRange(0.0, 100.0)
        self._depeg_warn_pct.setSingleStep(0.5)
        self._depeg_warn_pct.setDecimals(1)
        self._depeg_warn_pct.setValue(2.0)
        self._depeg_warn_pct.setSuffix(" %")
        self._depeg_warn_pct.setToolTip(
            "Default warn threshold: raise an alert when price deviates "
            "this percentage from peg."
        )
        depeg_form.addRow("Default Warn Threshold:", self._depeg_warn_pct)

        self._depeg_bail_pct = QDoubleSpinBox()
        self._depeg_bail_pct.setRange(0.0, 100.0)
        self._depeg_bail_pct.setSingleStep(1.0)
        self._depeg_bail_pct.setDecimals(1)
        self._depeg_bail_pct.setValue(10.0)
        self._depeg_bail_pct.setSuffix(" %")
        self._depeg_bail_pct.setToolTip(
            "Default bail threshold: pull all quotes when price deviates "
            "this percentage from peg."
        )
        depeg_form.addRow("Default Bail Threshold:", self._depeg_bail_pct)

        self._depeg_sustained_blocks = QSpinBox()
        self._depeg_sustained_blocks.setRange(1, 10_000)
        self._depeg_sustained_blocks.setValue(30)
        self._depeg_sustained_blocks.setSuffix(" blocks")
        self._depeg_sustained_blocks.setToolTip(
            "Deviation must persist this many blocks before triggering bail "
            "(default 30 ≈ 26 min)."
        )
        depeg_form.addRow("Sustained Blocks:", self._depeg_sustained_blocks)

        self._depeg_auto_disable = QCheckBox("Auto-disable pair on bail-out")
        self._depeg_auto_disable.setChecked(True)
        self._depeg_auto_disable.setToolTip(
            "Automatically disable the trading pair when bail-out is triggered."
        )
        depeg_form.addRow("", self._depeg_auto_disable)

        self._depeg_alert_warn = QCheckBox("Send Telegram alert on peg warning")
        self._depeg_alert_warn.setChecked(True)
        self._depeg_alert_warn.setToolTip(
            "Send a Telegram notification when the warn threshold is exceeded."
        )
        depeg_form.addRow("", self._depeg_alert_warn)

        self._depeg_alert_bail = QCheckBox("Send Telegram alert on bail-out")
        self._depeg_alert_bail.setChecked(True)
        self._depeg_alert_bail.setToolTip(
            "Send a Telegram notification when bail-out is triggered."
        )
        depeg_form.addRow("", self._depeg_alert_bail)

        layout.addWidget(depeg_group)

        # -- Inventory Aging --
        aging_group = QGroupBox("Inventory Aging")
        aging_form = QFormLayout(aging_group)
        aging_form.setSpacing(8)

        self._aging_enabled = QCheckBox("Enable inventory aging")
        self._aging_enabled.setToolTip(
            "Gradually relax the no-loss floor for positions held underwater for "
            "an extended period. Disabled by default."
        )
        aging_form.addRow("", self._aging_enabled)

        self._aging_start_blocks = QSpinBox()
        self._aging_start_blocks.setRange(1, 1_000_000)
        self._aging_start_blocks.setValue(1000)
        self._aging_start_blocks.setSuffix(" blocks")
        self._aging_start_blocks.setToolTip(
            "Begin relaxation after this many blocks underwater "
            "(default 1000 ≈ 14.4 h)."
        )
        aging_form.addRow("Aging Start:", self._aging_start_blocks)

        self._aging_max_loss_relax_bps = QSpinBox()
        self._aging_max_loss_relax_bps.setRange(0, 10_000)
        self._aging_max_loss_relax_bps.setValue(50)
        self._aging_max_loss_relax_bps.setSuffix(" bps")
        self._aging_max_loss_relax_bps.setToolTip(
            "Maximum loss allowed after full relaxation (default 50 bps = 0.50%)."
        )
        aging_form.addRow("Max Loss Relaxation:", self._aging_max_loss_relax_bps)

        self._aging_relax_rate = QDoubleSpinBox()
        self._aging_relax_rate.setRange(0.0, 10.0)
        self._aging_relax_rate.setSingleStep(0.01)
        self._aging_relax_rate.setDecimals(3)
        self._aging_relax_rate.setValue(0.05)
        self._aging_relax_rate.setSuffix(" bps/block")
        self._aging_relax_rate.setToolTip(
            "Relaxation rate in bps per block "
            "(default 0.05 bps/block → full 50 bps after ~1000 extra blocks)."
        )
        aging_form.addRow("Relax Rate:", self._aging_relax_rate)

        layout.addWidget(aging_group)
        layout.addStretch(1)

        # Wire dirty tracking (tab index 7).
        for widget in (
            self._depeg_enabled, self._depeg_auto_disable,
            self._depeg_alert_warn, self._depeg_alert_bail,
            self._aging_enabled,
        ):
            widget.stateChanged.connect(lambda _s, ti=7: self._mark_dirty(ti))
        for widget in (
            self._depeg_warn_pct, self._depeg_bail_pct, self._aging_relax_rate,
        ):
            widget.valueChanged.connect(lambda _v, ti=7: self._mark_dirty(ti))
        for widget in (
            self._depeg_sustained_blocks,
            self._aging_start_blocks, self._aging_max_loss_relax_bps,
        ):
            widget.valueChanged.connect(lambda _v, ti=7: self._mark_dirty(ti))

        return page

    # -------------------------------------------------------------------
    # CoinGecko tab
    # -------------------------------------------------------------------

    def _build_options_tab(self) -> QWidget:
        """[OPTIONS] The options book's settings: gui/widgets/options_settings.py."""
        self._options_section = OptionsSettingsSection(lambda: self._mark_dirty(13))
        return self._options_section.widget

    def _build_coingecko_tab(self) -> QWidget:
        """Build the CoinGecko tab: external price reference settings."""
        page = QWidget()
        layout = QVBoxLayout(page)
        layout.setContentsMargins(16, 14, 16, 14)
        layout.setSpacing(10)

        cg_group = QGroupBox("CoinGecko Price Feed")
        cg_form = QFormLayout(cg_group)
        cg_form.setSpacing(8)

        self._cg_enabled = QCheckBox("Enable CoinGecko price feed")
        self._cg_enabled.setChecked(True)
        self._cg_enabled.setToolTip(
            "Enable CEX-grade mid-price references from CoinGecko. "
            "Feeds into the 70/30 DEX/CEX blending pipeline. "
            "Free tier: ~10-30 calls/min (no API key required)."
        )
        cg_form.addRow("", self._cg_enabled)

        self._cg_coin_ids = QLineEdit()
        self._cg_coin_ids.setPlaceholderText("chia, ethereum, usd-coin")
        self._cg_coin_ids.setToolTip(
            "Comma-separated list of CoinGecko coin identifiers "
            "(e.g. 'chia, ethereum, usd-coin')."
        )
        cg_form.addRow("Coin IDs:", self._cg_coin_ids)

        self._cg_polling_interval = QSpinBox()
        self._cg_polling_interval.setRange(5_000, 300_000)
        self._cg_polling_interval.setValue(30_000)
        self._cg_polling_interval.setSingleStep(1_000)
        self._cg_polling_interval.setSuffix(" ms")
        self._cg_polling_interval.setToolTip(
            "Price polling interval in milliseconds "
            "(default 30 000 ms = 30 s, safe for free tier)."
        )
        cg_form.addRow("Polling Interval:", self._cg_polling_interval)

        # API key with show/hide toggle.
        apikey_row = QHBoxLayout()
        self._cg_api_key = QLineEdit()
        self._cg_api_key.setEchoMode(QLineEdit.EchoMode.Password)
        self._cg_api_key.setPlaceholderText("Leave blank for free tier")
        self._cg_api_key.setToolTip(
            "CoinGecko API key. Empty = free tier; set for Demo plan (30 calls/min)."
        )
        apikey_row.addWidget(self._cg_api_key)
        self._cg_apikey_toggle = QPushButton("Show")
        self._cg_apikey_toggle.setFixedWidth(56)
        self._cg_apikey_toggle.setToolTip("Toggle API key visibility")
        self._cg_apikey_toggle.clicked.connect(self._toggle_cg_apikey_visibility)
        apikey_row.addWidget(self._cg_apikey_toggle)
        cg_form.addRow("API Key:", apikey_row)

        layout.addWidget(cg_group)
        layout.addStretch(1)

        # Wire dirty tracking (tab index 8).
        self._cg_enabled.stateChanged.connect(
            lambda _s, ti=8: self._mark_dirty(ti)
        )
        self._cg_coin_ids.textChanged.connect(
            lambda _t, ti=8: self._mark_dirty(ti)
        )
        self._cg_polling_interval.valueChanged.connect(
            lambda _v, ti=8: self._mark_dirty(ti)
        )
        self._cg_api_key.textChanged.connect(
            lambda _t, ti=8: self._mark_dirty(ti)
        )

        return page

    # ===================================================================
    # Helper: file-path row with Browse button
    # ===================================================================

    def _make_path_row(
        self,
        form: QFormLayout,
        label: str,
        key: str,
        tooltip: str,
        file_filter: str,
    ) -> QLineEdit:
        """Create a QLineEdit + Browse button row and add it to *form*.

        Parameters
        ----------
        form : QFormLayout
            The parent form layout to add the row to.
        label : str
            Left-side label text.
        key : str
            Internal registry key for dirty tracking.
        tooltip : str
            Tooltip shown on the line edit.
        file_filter : str
            Filter string passed to QFileDialog.

        Returns
        -------
        QLineEdit
            The line-edit widget so the caller can read/write its text.
        """
        row = QHBoxLayout()
        edit = QLineEdit()
        edit.setToolTip(tooltip)
        row.addWidget(edit, stretch=1)

        browse = QPushButton("Browse...")
        browse.setFixedWidth(80)
        browse.setToolTip(f"Open file browser for {label.rstrip(':').strip()}")

        def _browse() -> None:
            """Open a file dialog and write the result to the edit."""
            path, _ = QFileDialog.getOpenFileName(
                self, f"Select {label.rstrip(':').strip()}", "", file_filter,
            )
            if path:
                edit.setText(path)

        browse.clicked.connect(_browse)
        row.addWidget(browse)

        form.addRow(label, row)
        self._field_widgets[key] = edit
        return edit

    # ===================================================================
    # Monospace font enumeration
    # ===================================================================

    def _populate_monospace_fonts(self) -> None:
        """Detect available monospaced fonts and populate the combo box."""
        preferred = [
            "JetBrains Mono", "Fira Code", "Cascadia Code",
            "Source Code Pro", "Consolas", "Courier New",
        ]
        available: list[str] = []
        all_families = QFontDatabase.families()
        for name in preferred:
            if name in all_families:
                available.append(name)
        # Also scan system fonts for anything with "Mono" in the name.
        for family in sorted(all_families):
            if QFontDatabase.isFixedPitch(family) and family not in available:
                available.append(family)
        if not available:
            available.append("monospace")
        self._mono_font_combo.addItems(available)

    # ===================================================================
    # CoinGecko coin-ID parsing helpers
    # ===================================================================

    @staticmethod
    def _coin_ids_to_list(text: str) -> list[str]:
        """Parse a comma-separated coin-ID string into a list.

        Parameters
        ----------
        text : str
            Raw value from the coin-IDs line edit
            (e.g. ``"chia, ethereum, usd-coin"``).

        Returns
        -------
        list[str]
            Stripped, non-empty token list.
        """
        return [s.strip() for s in text.split(",") if s.strip()]

    @staticmethod
    def _coin_ids_to_text(value: Any) -> str:
        """Convert a YAML coin-ID value to a comma-separated display string.

        Parameters
        ----------
        value : list | str | Any
            Raw value from the YAML config (may be a list or a string).

        Returns
        -------
        str
            Comma-separated string suitable for the line edit.
        """
        if isinstance(value, list):
            return ", ".join(str(i) for i in value)
        return str(value) if value else ""

    # ===================================================================
    # QSettings-based appearance load / save
    # ===================================================================

    def _load_appearance_settings(self) -> None:
        """Read GUI-only preferences from QSettings."""
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("appearance")
        self._font_size_spin.setValue(
            int(settings.value("font_size", 12))
        )
        self._chart_interval.setValue(
            int(settings.value("chart_interval", 5))
        )
        self._dash_interval.setValue(
            int(settings.value("dash_interval", 10))
        )
        self._show_grid.setChecked(
            settings.value("show_grid", True) in (True, "true")
        )
        saved_mono = settings.value("mono_font", "")
        if saved_mono:
            idx = self._mono_font_combo.findText(str(saved_mono))
            if idx >= 0:
                self._mono_font_combo.setCurrentIndex(idx)
        settings.endGroup()

    def _save_appearance_settings(self) -> None:
        """Persist GUI-only preferences to QSettings."""
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("appearance")
        settings.setValue("font_size", self._font_size_spin.value())
        settings.setValue("chart_interval", self._chart_interval.value())
        settings.setValue("dash_interval", self._dash_interval.value())
        settings.setValue("show_grid", self._show_grid.isChecked())
        settings.setValue(
            "mono_font", self._mono_font_combo.currentText()
        )
        settings.endGroup()

    # ===================================================================
    # P&L display baseline (QSettings-persisted, display-only)
    # ===================================================================

    @staticmethod
    def read_pnl_baseline() -> str:
        """Return the persisted P&L display baseline, or "" when unset.

        The baseline is a UTC ``YYYY-MM-DD HH:MM:SS`` string matching the
        engine trade_log ``created_at`` format so it can be compared
        directly in SQL.
        """
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("pnl_display")
        value = str(settings.value("baseline_utc", "") or "")
        settings.endGroup()
        return value

    @staticmethod
    def _write_pnl_baseline(value: str) -> None:
        """Persist the P&L display baseline ("" clears it)."""
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("pnl_display")
        settings.setValue("baseline_utc", value)
        settings.endGroup()

    def _refresh_pnl_baseline_ui(self) -> None:
        """Sync the P&L Display group's label and buttons to QSettings."""
        baseline = self.read_pnl_baseline()
        if baseline:
            self._pnl_baseline_label.setText(
                f"Display reset active since {baseline} UTC — the dashboard "
                f"shows P&L accrued after that moment.  Engine records are "
                f"untouched; use 'Clear Reset' to show the full history again."
            )
            self._pnl_clear_reset_btn.setEnabled(True)
        else:
            self._pnl_baseline_label.setText(
                "No display reset applied — the dashboard shows the full "
                "lifetime P&L from the engine's trade log.  It never resets "
                "on GUI or engine restarts."
            )
            self._pnl_clear_reset_btn.setEnabled(False)

    def _on_reset_pnl_display(self) -> None:
        """Handle 'Reset P&L Display' with an are-you-sure confirmation."""
        reply = QMessageBox.question(
            self,
            "Reset P&L Display",
            "Reset the P&L display to zero from this moment?\n\n"
            "This only changes what the dashboard shows: the headline P&L "
            "will count from now on.  No trade history, ledger, or engine "
            "data is deleted, and you can undo this at any time with "
            "'Clear Reset'.",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
            QMessageBox.StandardButton.No,
        )
        if reply != QMessageBox.StandardButton.Yes:
            return

        baseline = datetime.datetime.now(datetime.timezone.utc).strftime(
            "%Y-%m-%d %H:%M:%S"
        )
        self._write_pnl_baseline(baseline)
        self._refresh_pnl_baseline_ui()
        self.pnl_baseline_changed.emit(baseline)
        log.info("P&L display baseline set to %s UTC.", baseline)

    def _on_clear_pnl_reset(self) -> None:
        """Handle 'Clear Reset': restore the full-history P&L display."""
        self._write_pnl_baseline("")
        self._refresh_pnl_baseline_ui()
        self.pnl_baseline_changed.emit("")
        log.info("P&L display baseline cleared (full history restored).")

    # ===================================================================
    # Dirty tracking
    # ===================================================================

    def _mark_dirty(self, tab_index: int) -> None:
        """Flag *tab_index* as having unsaved changes.

        Enables the Save/Reset/Apply buttons and marks the section.
        """
        if not self._tab_dirty.get(tab_index, False):
            self._tab_dirty[tab_index] = True
            self._tabs.set_dirty(tab_index, True)

        if not self._dirty:
            self._dirty = True
            self._save_btn.setEnabled(True)
            self._reset_btn.setEnabled(True)
            self._apply_btn.setEnabled(True)

        # Emit real-time change notification (api_key redacted).
        self.config_changed.emit(self._redacted_config_for_signal())

    def _clear_dirty(self) -> None:
        """Clear all dirty flags and restore clean tab titles."""
        self._dirty = False
        self._save_btn.setEnabled(False)
        self._reset_btn.setEnabled(False)
        self._apply_btn.setEnabled(False)
        for idx in self._tab_titles:
            self._tab_dirty[idx] = False
        self._tabs.clear_dirty()

    # ===================================================================
    # Config collection (widgets -> dict)
    # ===================================================================

    def _collect_config_dict(self) -> dict[str, Any]:
        """Read every widget value and return a config-compatible dict.

        The returned dict mirrors the YAML structure so it can be
        written directly with ``yaml.safe_dump()``.

        Returns
        -------
        dict[str, Any]
            Nested configuration dictionary.
        """
        cfg: dict[str, Any] = {}

        # -- chia --
        cfg["chia"] = {
            "mode": self._chia_mode.currentText(),
            "full_node_host": self._fn_host.text(),
            "full_node_port": self._fn_port.value(),
            "wallet_host": self._wl_host.text(),
            "wallet_port": self._wl_port.value(),
            "ssl_cert_path": self._fn_cert.text(),
            "ssl_key_path": self._fn_key.text(),
            "wallet_cert_path": self._wl_cert.text(),
            "wallet_key_path": self._wl_key.text(),
            "wallet_fingerprint": int(self._wl_fingerprint.value()),
        }

        # -- wallet_link --
        # Optional second wallet.  The cert/key paths are machine-specific
        # and go to secrets.yaml like the chia ones (config_split.SECRET_KEYS).
        cfg["wallet_link"] = {
            "sage_enabled": self._sage_enabled.isChecked(),
            "sage_host": self._sage_host.text().strip() or "127.0.0.1",
            "sage_port": self._sage_port.value(),
            "sage_cert_path": self._sage_cert.text().strip(),
            "sage_key_path": self._sage_key.text().strip(),
        }

        # -- dexie --
        cfg["dexie"] = {
            "api_base": self._dx_api_base.text(),
            "max_requests_per_10s": self._dx_rate_limit.value(),
            "claim_rewards": self._dx_claim_rewards.isChecked(),
        }

        # -- pairs --
        # Merge edited values onto the original per-pair dict (stashed in
        # the name item's UserRole) so extras like is_stablecoin,
        # peg_target, depeg_*, *_override, etc. survive a Save.
        pairs_list: list[dict[str, Any]] = []
        for row in range(self._pairs_table.rowCount()):
            cb_container = self._pairs_table.cellWidget(row, 0)
            cb = cb_container.findChild(QCheckBox) if cb_container else None
            enabled = cb.isChecked() if cb is not None else True
            name_item = self._pairs_table.item(row, 1)
            base_item = self._pairs_table.item(row, 2)
            quote_item = self._pairs_table.item(row, 3)
            original = (
                name_item.data(Qt.ItemDataRole.UserRole)
                if name_item is not None else None
            )
            merged: dict[str, Any] = (
                copy.deepcopy(original) if isinstance(original, dict) else {}
            )
            merged["name"] = name_item.text() if name_item else ""
            merged["base_asset_id"] = (
                base_item.text() if base_item else "xch"
            )
            merged["quote_asset_id"] = (
                quote_item.text() if quote_item else ""
            )
            merged["enabled"] = enabled

            revive_container = self._pairs_table.cellWidget(row, 6)
            revive_cb = (
                revive_container.findChild(QCheckBox)
                if revive_container else None
            )
            # Written only when set: an unticked box drops the key so the
            # YAML stays clean for the pairs that never asked for revival.
            if revive_cb is not None and revive_cb.isChecked():
                merged["revive_market"] = True
            else:
                merged.pop("revive_market", None)

            # [PEGGUARD 2026-10-22] On by default, so only an unticked box is
            # written (peg_guard: false); a ticked one drops the key.
            guard_container = self._pairs_table.cellWidget(row, 7)
            guard_cb = (
                guard_container.findChild(QCheckBox)
                if guard_container else None
            )
            if guard_cb is not None and not guard_cb.isChecked():
                merged["peg_guard"] = False
            else:
                merged.pop("peg_guard", None)

            # [RATIO-SOT] The Ratio Target column is saved to
            # strategy.ratio_target_by_pair (below, and in save_config), never
            # into the pair.  A retired pairs[].ratio_target_override key
            # rides through *merged* untouched, like any other per-pair
            # extra: nothing reads it, and a save must not delete a line the
            # operator did not ask to delete (load_config warns about it).

            pairs_list.append(merged)
        cfg["pairs"] = pairs_list

        # -- strategy --
        tier_spacing: list[float] = []
        tier_size: list[float] = []
        for row in range(self._tier_table.rowCount()):
            sp_item = self._tier_table.item(row, 1)
            sz_item = self._tier_table.item(row, 2)
            tier_spacing.append(
                float(sp_item.text()) if sp_item and sp_item.text() else 0.0
            )
            tier_size.append(
                float(sz_item.text()) if sz_item and sz_item.text() else 0.0
            )

        cfg["strategy"] = {
            "gamma": self._gamma.value(),
            "kappa": self._kappa.value(),
            "phi": self._phi.value(),
            "q_max": self._q_max.value(),
            "min_profit_margin_bps": self._min_profit_bps.value(),
            "offer_ttl_blocks": self._offer_ttl.value(),
            "num_tiers": self._num_tiers.value(),
            "tier_spacing_bps": tier_spacing,
            "tier_size_pct": tier_size,
            "fee_reserve_xch": self._fee_reserve_xch.value(),
            "fee_min_spendable_xch": self._fee_min_spendable_xch.value(),
            "taker_min_spendable_xch": self._taker_min_spendable_xch.value(),
            "min_reserve_units": self._min_reserve_units.value(),
            "min_trading_units": self._min_trading_units.value(),
            "auto_rebalance_enabled": self._auto_rebalance.isChecked(),
        }
        # Pass through strategy keys the Settings UI does not own
        # (xch_cycle_commit_frac, min_spendable_reserve_pct, ...): the
        # comment-preserving writer deletes keys absent from the collected
        # dict, so a save would otherwise silently revert operator-set
        # values -- including the documented emergency
        # xch_cycle_commit_frac: 0.0 -- back to engine defaults.
        snapshot_strategy = (
            getattr(self, "_clean_snapshot", None) or {}
        ).get("strategy") or {}
        # [RATIO-SOT] The ratio map as a save would patch it onto the LOADED
        # snapshot: only the rows the operator changed, never a map rebuilt
        # from the 2-decimal column.  No file I/O here -- this runs on every
        # edit (_mark_dirty); save_config repeats the merge onto a fresh
        # read of the file it saves over.
        ratio_targets = merge_ratio_targets(
            ratio_targets_from(snapshot_strategy),
            self._ratio_rows(),
            self._populated_ratio_pair_names,
        )
        if ratio_targets or RATIO_TARGETS_KEY in snapshot_strategy:
            cfg["strategy"][RATIO_TARGETS_KEY] = ratio_targets
        for _key, _value in snapshot_strategy.items():
            cfg["strategy"].setdefault(_key, _value)
        # [MILLIETH-TOPUP] The wmilliETH.b gas reserve, patched into the
        # loaded per-coin map so other coins' entries stay as they are.
        if self._wm_reserve_edited or self._wm_reserve_loaded is not None:
            reserves = snapshot_strategy.get("asset_reserve_units")
            reserves = dict(reserves) if isinstance(reserves, dict) else {}
            # Under the key as spelled on disk: the save deep-merges onto
            # the file, so a second spelling would survive beside it and
            # the engine refuses a coin listed twice.
            key = next((k for k in reserves
                        if str(k).strip().lower() == _WMILLIETH_ASSET_ID),
                       _WMILLIETH_ASSET_ID)
            reserves[key] = (
                round(self._wm_gas_reserve.value(), 3)
                if self._wm_reserve_edited else self._wm_reserve_loaded)
            cfg["strategy"]["asset_reserve_units"] = reserves

        # -- risk --
        cfg["risk"] = {
            "soft_limit_pct": self._soft_limit.value(),
            "hard_limit_pct": self._hard_limit.value(),
            "single_cat_cap_pct": self._single_cat_cap.value(),
            "kelly_fraction": self._kelly_fraction.value(),
            "max_capital_per_pair_pct": self._max_capital_per_pair.value(),
            # [DRAWDOWN-EQUITY 2026-08-04 / hotfix 2026-08-18] The engine
            # renamed this to max_drawdown_frac and treats the OLD key as a
            # hard startup error -- this save line kept writing the old name
            # for two weeks, and the first Settings save after the rename
            # bricked engine startup mid-upgrade.  Never write the old key.
            "max_drawdown_frac": self._max_drawdown_pct.value(),
            "loss_window_blocks": self._loss_window_blocks.value(),
            "max_window_loss_bps": self._max_window_loss_bps.value(),
        }

        # -- volatility --
        cfg["volatility"] = {
            "lookback_blocks": self._lookback_blocks.value(),
            "yz_alpha": self._yz_alpha.value(),
            "candle_aggregation_blocks": self._candle_agg_blocks.value(),
        }

        # -- monitoring --
        cfg["monitoring"] = {
            "prometheus_port": self._prom_port.value(),
            "telegram_bot_token": self._tg_token.text(),
            "telegram_chat_id": self._tg_chat_id.text(),
        }

        # -- depeg --
        cfg["depeg"] = {
            "enabled": self._depeg_enabled.isChecked(),
            "default_warn_pct": self._depeg_warn_pct.value(),
            "default_bail_pct": self._depeg_bail_pct.value(),
            "default_sustained_blocks": self._depeg_sustained_blocks.value(),
            "auto_disable_pair": self._depeg_auto_disable.isChecked(),
            "alert_on_warn": self._depeg_alert_warn.isChecked(),
            "alert_on_bail": self._depeg_alert_bail.isChecked(),
        }

        # -- arbitrage --
        cfg["arbitrage"] = {
            "enabled": self._arb_enabled.isChecked(),
            "triangular_min_profit_bps": self._tri_min_profit_bps.value(),
            "triangular_slippage_bps": self._tri_slippage_bps.value(),
            "triangular_per_leg_fee_bps": self._tri_per_leg_fee_bps.value(),
            "cex_dex_min_edge_bps": self._cex_dex_min_edge_bps.value(),
            "cex_dex_max_edge_bps": self._cex_dex_max_edge_bps.value(),
            "cex_fee_bps": self._cex_fee_bps.value(),
            "cross_dex_min_edge_bps": self._cross_dex_min_edge_bps.value(),
            "tibetswap_fee_bps": self._tibetswap_fee_bps.value(),
            "cross_bridge_min_edge_bps": self._cross_bridge_min_edge_bps.value(),
            "bridge_cost_bps": self._bridge_cost_bps.value(),
            "max_position_size": self._arb_max_position.value(),
            "default_confidence": self._arb_default_confidence.value(),
            "min_confidence_threshold": self._arb_min_confidence.value(),
        }

        # -- coingecko --
        cfg["coingecko"] = {
            "enabled": self._cg_enabled.isChecked(),
            "coin_ids": self._coin_ids_to_list(self._cg_coin_ids.text()),
            "polling_interval_ms": self._cg_polling_interval.value(),
            "api_key": self._cg_api_key.text(),
        }

        # -- fees --
        cfg["fees"] = {
            "enabled": self._fees_enabled.isChecked(),
            "daily_budget_mojos": int(self._daily_budget_mojos.value()),
            "fee_to_gain_max_ratio": self._fee_to_gain_max_ratio.value(),
            "min_fee_mojos": int(self._min_fee_mojos.value()),
            "max_fee_mojos": int(self._max_fee_mojos.value()),
            "adaptive_enabled": self._adaptive_fee_enabled.isChecked(),
            "fee_window_blocks": self._fee_window_blocks.value(),
        }

        # -- warp --
        # One key only.  save_config() deep-merges this onto the on-disk
        # snapshot, so writing the whole section here would be the only way
        # to clobber the bridge settings the GUI does not expose.
        cfg["warp"] = {
            "min_base_eth": self._min_base_eth.value(),
        }
        # [WARP-GUI 2026-10-24] The bridge keys only when a warp: section
        # exists on disk -- writing caps into a config that never enabled the
        # bridge would invent settings nobody chose.
        if self._warp_section_present:
            cfg["warp"].update(self._collect_warp_bridge())

        # -- inventory_aging --
        cfg["inventory_aging"] = {
            "enabled": self._aging_enabled.isChecked(),
            "aging_start_blocks": self._aging_start_blocks.value(),
            "max_loss_relax_bps": self._aging_max_loss_relax_bps.value(),
            "relax_rate_bps_per_block": self._aging_relax_rate.value(),
        }

        # -- database --
        cfg["database"] = {
            "path": self._db_path.text(),
        }

        # -- options -- [OPTIONS] Only when config.yaml has the section or the
        # tab was edited; a malformed list is left to _validate to report.
        section = getattr(self, "_options_section", None)  # built last
        if section is not None and section.wants_writing():
            try:
                cfg["options"] = section.collect()
            except ValueError:
                # Left out on purpose: _validate reports the field to the
                # operator; this runs on every keystroke.
                log.debug("Options tab: not collected yet", exc_info=True)

        return cfg

    def _redacted_config_for_signal(self) -> dict:
        """Return a copy of the config dict with secrets redacted.

        The ``coingecko.api_key`` is stripped (replaced with an empty string)
        so it is not broadcast in plaintext to every ``config_changed`` listener.
        The full key is still written to disk by :meth:`save_config`.
        """
        cfg = copy.deepcopy(self._collect_config_dict())
        if "coingecko" in cfg and "api_key" in cfg["coingecko"]:
            cfg["coingecko"]["api_key"] = ""
        return cfg

    # ===================================================================
    # Config population (dict -> widgets)
    # ===================================================================

    def _populate_from_dict(
        self,
        cfg: dict[str, Any],
        ratio_baseline_cfg: Optional[dict[str, Any]] = None,
    ) -> None:
        """Write a config dict into every widget, suppressing dirty signals.

        Parameters
        ----------
        cfg : dict[str, Any]
            Nested configuration dictionary matching the YAML schema.
        ratio_baseline_cfg : dict[str, Any] | None
            The config the page last knew to be on disk, when *cfg* is NOT
            that config (Load from Editor).  A ratio target that differs from
            it is then saved even if its cell renders the same, and its pairs
            count as populated, so a pair deleted in the editor loses its
            target.  ``None`` when *cfg* is the on-disk state itself.
        """
        # Block signals during bulk population to avoid false dirty marks.
        self._block_all_signals(True)

        try:
            chia = cfg.get("chia", {})
            mode_str = str(chia.get("mode", "auto"))
            mode_idx = ["auto", "full_node", "wallet_only"].index(mode_str) \
                if mode_str in ("auto", "full_node", "wallet_only") else 0
            self._chia_mode.setCurrentIndex(mode_idx)
            self._fn_host.setText(str(chia.get("full_node_host", "localhost")))
            self._fn_port.setValue(int(chia.get("full_node_port", 8555)))
            self._fn_cert.setText(str(chia.get("ssl_cert_path", "")))
            self._fn_key.setText(str(chia.get("ssl_key_path", "")))
            self._wl_host.setText(str(chia.get("wallet_host", "localhost")))
            self._wl_port.setValue(int(chia.get("wallet_port", 9256)))
            self._wl_cert.setText(str(chia.get("wallet_cert_path", "")))
            self._wl_key.setText(str(chia.get("wallet_key_path", "")))
            self._wl_fingerprint.setValue(
                int(chia.get("wallet_fingerprint", 0))
            )

            # Absent on every install made before the Wallet Link page:
            # fall back to the shipped defaults (Sage link off).
            link = cfg.get("wallet_link") or {}
            if not isinstance(link, dict):
                link = {}
            self._sage_enabled.setChecked(bool(link.get("sage_enabled", False)))
            self._sage_host.setText(str(link.get("sage_host") or "127.0.0.1"))
            try:
                self._sage_port.setValue(int(link.get("sage_port") or 9257))
            except (TypeError, ValueError):
                self._sage_port.setValue(9257)
            self._sage_cert.setText(str(link.get("sage_cert_path") or ""))
            self._sage_key.setText(str(link.get("sage_key_path") or ""))

            dexie = cfg.get("dexie", {})
            self._dx_api_base.setText(
                str(dexie.get("api_base", "https://api.dexie.space/v1"))
            )
            self._dx_rate_limit.setValue(
                int(dexie.get("max_requests_per_10s", 50))
            )
            self._dx_claim_rewards.setChecked(
                bool(dexie.get("claim_rewards", True))
            )

            strat = cfg.get("strategy", {})
            # [RATIO-SOT] The Ratio Target column shows the engine's map and
            # nothing else.  The retired pairs[].ratio_target_override
            # mirror is never read: the Wallet tab's Apply rewrites the map
            # without touching it, and a stale mirror used to win here.
            ratio_targets = ratio_targets_from(strat)
            baseline_targets = (
                None if ratio_baseline_cfg is None
                else ratio_targets_from(ratio_baseline_cfg.get("strategy"))
            )

            # -- pairs --
            pairs = cfg.get("pairs", [])
            self._pairs_table.setRowCount(0)
            populated_names: set[str] = set()
            for pair in pairs:
                pair_name = str(pair.get("name", ""))
                populated_names.add(pair_name)
                shown = valid_ratio(ratio_targets.get(pair_name))
                self._insert_pair_row(
                    copy.deepcopy(pair),
                    ratio_target=shown,
                    baseline=(
                        shown if baseline_targets is None
                        else valid_ratio(baseline_targets.get(pair_name))
                    ),
                    source_name=pair_name,
                )
            if ratio_baseline_cfg is not None:
                # A pair deleted in the editor was still on disk: count it as
                # populated, so the save drops its ratio target with it.
                for pair in ratio_baseline_cfg.get("pairs") or []:
                    if isinstance(pair, dict):
                        populated_names.add(str(pair.get("name", "")))
            self._populated_ratio_pair_names = frozenset(populated_names)

            # -- strategy --
            self._gamma.setValue(float(strat.get("gamma", 0.01)))
            self._kappa.setValue(float(strat.get("kappa", 1.5)))
            self._phi.setValue(float(strat.get("phi", 0.5)))
            self._q_max.setValue(int(strat.get("q_max", 1000)))
            self._min_profit_bps.setValue(
                int(strat.get("min_profit_margin_bps", 35))
            )
            self._offer_ttl.setValue(int(strat.get("offer_ttl_blocks", 60)))
            self._num_tiers.setValue(int(strat.get("num_tiers", 4)))

            spacing = strat.get("tier_spacing_bps", [])
            sizes = strat.get("tier_size_pct", [])
            self._populate_tier_table(spacing, sizes)

            self._fee_reserve_xch.setValue(
                float(strat.get("fee_reserve_xch", 1.0))
            )
            self._fee_min_spendable_xch.setValue(
                float(strat.get("fee_min_spendable_xch", 0.01))
            )
            self._taker_min_spendable_xch.setValue(
                float(strat.get("taker_min_spendable_xch", 0.25))
            )
            self._min_reserve_units.setValue(
                float(strat.get("min_reserve_units", 1.0))
            )
            self._populate_wm_reserve(strat)
            self._min_trading_units.setValue(
                float(strat.get("min_trading_units", 10.0))
            )
            self._auto_rebalance.setChecked(
                bool(strat.get("auto_rebalance_enabled", True))
            )

            # -- risk --
            risk = cfg.get("risk", {})
            self._soft_limit.setValue(float(risk.get("soft_limit_pct", 0.6)))
            self._hard_limit.setValue(float(risk.get("hard_limit_pct", 0.8)))
            self._single_cat_cap.setValue(
                float(risk.get("single_cat_cap_pct", 0.12))
            )
            self._kelly_fraction.setValue(
                float(risk.get("kelly_fraction", 0.5))
            )
            self._max_capital_per_pair.setValue(
                float(risk.get("max_capital_per_pair_pct", 0.20))
            )
            self._max_drawdown_pct.setValue(
                float(risk.get("max_drawdown_frac",
                               risk.get("max_drawdown_pct", 0.10)))
            )
            self._loss_window_blocks.setValue(
                int(risk.get("loss_window_blocks", 1152))
            )
            self._max_window_loss_bps.setValue(
                int(risk.get("max_window_loss_bps", 500))
            )

            # -- engine -- [S74] The stop default. What the dropdown was
            # LOADED with is remembered (None: the key was absent or
            # unreadable), because save_config writes the key only when the
            # operator changed it (stop_offers.merge_shutdown_offers).
            # On a Load from Editor the BASELINE is the config the page last
            # knew to be on disk, not the editor's text -- otherwise a policy
            # changed in the editor would count as untouched and never be saved.
            def _engine_policy(source: Any) -> Optional[str]:
                section = (source or {}).get(stop_offers.CONFIG_SECTION)
                if not isinstance(section, dict):
                    return None
                return stop_offers.parse_policy(
                    section.get(stop_offers.CONFIG_KEY))

            self._populated_shutdown_offers = _engine_policy(
                cfg if ratio_baseline_cfg is None else ratio_baseline_cfg)
            self._shutdown_offers.setCurrentIndex(
                stop_offers.POLICIES.index(
                    _engine_policy(cfg) or stop_offers.POLICY_CANCEL))

            # -- volatility --
            vol = cfg.get("volatility", {})
            self._lookback_blocks.setValue(
                int(vol.get("lookback_blocks", 200))
            )
            self._yz_alpha.setValue(float(vol.get("yz_alpha", 0.34)))
            self._candle_agg_blocks.setValue(
                int(vol.get("candle_aggregation_blocks", 10))
            )

            # -- monitoring --
            mon = cfg.get("monitoring", {})
            self._prom_port.setValue(int(mon.get("prometheus_port", 9090)))
            self._tg_token.setText(str(mon.get("telegram_bot_token", "")))
            self._tg_chat_id.setText(str(mon.get("telegram_chat_id", "")))

            # -- depeg --
            dep = cfg.get("depeg", {})
            self._depeg_enabled.setChecked(bool(dep.get("enabled", True)))
            self._depeg_warn_pct.setValue(
                float(dep.get("default_warn_pct", 2.0))
            )
            self._depeg_bail_pct.setValue(
                float(dep.get("default_bail_pct", 10.0))
            )
            self._depeg_sustained_blocks.setValue(
                int(dep.get("default_sustained_blocks", 30))
            )
            self._depeg_auto_disable.setChecked(
                bool(dep.get("auto_disable_pair", True))
            )
            self._depeg_alert_warn.setChecked(
                bool(dep.get("alert_on_warn", True))
            )
            self._depeg_alert_bail.setChecked(
                bool(dep.get("alert_on_bail", True))
            )

            # -- arbitrage --
            arb = cfg.get("arbitrage", {})
            self._arb_enabled.setChecked(bool(arb.get("enabled", True)))
            self._tri_min_profit_bps.setValue(
                int(arb.get("triangular_min_profit_bps", 30))
            )
            self._tri_slippage_bps.setValue(
                int(arb.get("triangular_slippage_bps", 10))
            )
            self._tri_per_leg_fee_bps.setValue(
                int(arb.get("triangular_per_leg_fee_bps", 5))
            )
            self._cex_dex_min_edge_bps.setValue(
                int(arb.get("cex_dex_min_edge_bps", 50))
            )
            self._cex_dex_max_edge_bps.setValue(
                int(arb.get("cex_dex_max_edge_bps", 500))
            )
            self._cex_fee_bps.setValue(int(arb.get("cex_fee_bps", 10)))
            self._cross_dex_min_edge_bps.setValue(
                int(arb.get("cross_dex_min_edge_bps", 15))
            )
            self._tibetswap_fee_bps.setValue(
                int(arb.get("tibetswap_fee_bps", 70))
            )
            self._cross_bridge_min_edge_bps.setValue(
                int(arb.get("cross_bridge_min_edge_bps", 20))
            )
            self._bridge_cost_bps.setValue(
                int(arb.get("bridge_cost_bps", 15))
            )
            self._arb_max_position.setValue(
                int(arb.get("max_position_size", 100))
            )
            self._arb_default_confidence.setValue(
                float(arb.get("default_confidence", 0.75))
            )
            self._arb_min_confidence.setValue(
                float(arb.get("min_confidence_threshold", 0.40))
            )

            # -- options -- [OPTIONS]
            if getattr(self, "_options_section", None) is not None:
                if ratio_baseline_cfg is None:
                    self._options_section.populate(cfg.get("options"))
                else:
                    # [review] Load from Editor: the editor's values, told
                    # from the config on disk, so a save writes them.
                    self._options_section.load_from_editor(
                        cfg.get("options"), ratio_baseline_cfg.get("options")
                    )

            # -- coingecko --
            cg = cfg.get("coingecko", {})
            self._cg_enabled.setChecked(bool(cg.get("enabled", True)))
            self._cg_coin_ids.setText(
                self._coin_ids_to_text(cg.get("coin_ids", []))
            )
            self._cg_polling_interval.setValue(
                int(cg.get("polling_interval_ms", 30_000))
            )
            self._cg_api_key.setText(str(cg.get("api_key", "")))

            # -- fees --
            fees = cfg.get("fees", {})
            self._fees_enabled.setChecked(bool(fees.get("enabled", True)))
            self._daily_budget_mojos.setValue(
                float(fees.get("daily_budget_mojos", 10_000_000_000))
            )
            self._fee_to_gain_max_ratio.setValue(
                float(fees.get("fee_to_gain_max_ratio", 0.30))
            )
            self._min_fee_mojos.setValue(
                float(fees.get("min_fee_mojos", 50_000_000))
            )
            self._max_fee_mojos.setValue(
                float(fees.get("max_fee_mojos", 500_000_000))
            )
            self._adaptive_fee_enabled.setChecked(
                bool(fees.get("adaptive_enabled", False))
            )
            self._fee_window_blocks.setValue(
                int(fees.get("fee_window_blocks", 1662))
            )

            # -- warp --
            warp = cfg.get("warp", {})
            self._min_base_eth.setValue(
                float(warp.get("min_base_eth", 0.005))
            )
            self._populate_warp_bridge(cfg.get("warp"))

            # -- inventory_aging --
            aging = cfg.get("inventory_aging", {})
            self._aging_enabled.setChecked(bool(aging.get("enabled", False)))
            self._aging_start_blocks.setValue(
                int(aging.get("aging_start_blocks", 1000))
            )
            self._aging_max_loss_relax_bps.setValue(
                int(aging.get("max_loss_relax_bps", 50))
            )
            self._aging_relax_rate.setValue(
                float(aging.get("relax_rate_bps_per_block", 0.05))
            )

            # -- database --
            db = cfg.get("database", {})
            self._db_path.setText(str(db.get("path", "data/xop_trader.db")))

            # -- raw YAML editor --
            # The raw dict, retired ratio_target_override lines included:
            # they ride through Load from Editor and Save unchanged, and
            # deleting one here (then Load from Editor, Save) removes it.
            self._yaml_editor.setPlainText(
                yaml.safe_dump(cfg, default_flow_style=False, sort_keys=False)
            )

            # Update visual helpers.
            self._update_soft_limit_bar(self._soft_limit.value())
            self._update_tier_sum_label()

            # Sync full-node group enabled state with mode selection.
            self._fn_group.setEnabled(
                self._chia_mode.currentText() != "wallet_only"
            )

        finally:
            self._block_all_signals(False)

    # ===================================================================
    # warp.green bridge + ETH fee reserve (Fees & Reserves tab)
    # ===================================================================

    #: The bridge's relay-gas floor (service._MIN_GAS_WEI), in ETH. The
    #: rebalancer refuses an ETH band whose bottom is at or below it, or whose
    #: half-width is under twice it.
    _RELAY_GAS_FLOOR_ETH: Final[float] = 0.0003

    def _eth_band_error(self) -> str:
        """Why the ETH fee-reserve band would be refused, or "" if fine.

        Judged by the rebalancer's OWN parser on the values exactly as they
        will be written (rounded the way _collect_warp_bridge rounds them),
        so the GUI can never pass a band the runtime then rejects -- its
        integer-wei truncation included.
        """
        if not self._eth_auto_topup.isChecked():
            return ""
        from gui.services.warp import rebalance as rb

        band = {"target": self._warp_value(
                    "eth.target", round(self._eth_reserve_target.value(), 4)),
                "tolerance_pct": self._warp_value(
                    "eth.tolerance_pct", round(self._eth_reserve_tol.value(), 1))}
        try:
            rb.parse_rebalance_config(
                {"rebalance": {"enabled": True, "eth": band}},
                min_gas_wei=int(round(self._RELAY_GAS_FLOOR_ETH * 10 ** 18)),
            )
        except rb.RebalanceConfigError as exc:
            msg = str(exc).replace("warp.rebalance.eth", "ETH fee reserve")
            return (f"ETH fee reserve rejected by the rebalancer: {msg}. Raise "
                    "the target or adjust the tolerance.")
        return ""

    def _refresh_warp_controls(self) -> None:
        """Enablement and the inline warnings for the warp fields."""
        present = bool(getattr(self, "_warp_section_present", False))
        for w in (self._warp_auto_bridge, self._warp_min_auto, self._warp_max,
                  self._warp_max_unlimited, self._warp_keep,
                  self._eth_auto_topup):
            w.setEnabled(present)
        self._warp_absent_hint.setVisible(not present)
        unlimited = self._warp_max_unlimited.isChecked()
        self._warp_max.setEnabled(present and not unlimited)
        topup = present and self._eth_auto_topup.isChecked()
        self._eth_reserve_target.setEnabled(topup)
        self._eth_reserve_tol.setEnabled(topup)
        # The wmilliETH.b source tops up the ETH band, so it needs one.
        self._wm_source.setEnabled(topup)
        source = topup and self._wm_source.isChecked()
        self._wm_unwrap_unlimited.setEnabled(present)
        self._wm_unwrap_cap.setEnabled(
            present and not self._wm_unwrap_unlimited.isChecked())
        self._wm_buy.setEnabled(source)
        buy = source and self._wm_buy.isChecked()
        self._wm_premium.setEnabled(buy)
        self._wm_max_spend.setEnabled(buy)

        warn = ""
        if (present and self._warp_auto_bridge.isChecked() and not unlimited
                and self._warp_min_auto.value() > self._warp_max.value()):
            warn = (
                f"The auto-bridge minimum ({self._warp_min_auto.value():g} USDC) "
                f"is above the max per warp ({self._warp_max.value():g} USDC), "
                "so automatic bridging can never start."
            )
        band = self._eth_band_error() if present else ""
        text = "\n".join(t for t in (warn, band) if t)
        self._warp_caps_warn.setText(text)
        self._warp_caps_warn.setVisible(bool(text))

    def _populate_warp_bridge(self, warp: Any) -> None:
        """Load the bridge + fee-reserve fields from a config's warp block."""
        self._warp_section_present = isinstance(warp, dict)
        warp = warp if isinstance(warp, dict) else {}
        self._warp_edited = set()
        self._warp_loaded_raw = {}
        for key in ("min_auto_bridge_usdc", "max_auto_bridge_usdc",
                    "keep_usdc_on_base"):
            raw_v = warp.get(key)
            # Numbers only: "unlimited" is the checkbox's, and unticking it
            # must write the spin box's value, not the string back.
            if isinstance(raw_v, (int, float)) and not isinstance(raw_v, bool):
                self._warp_loaded_raw[key] = raw_v
        reb_raw = warp.get("rebalance")
        eth_raw = reb_raw.get("eth") if isinstance(reb_raw, dict) else None
        if isinstance(eth_raw, dict):
            for key in ("target", "tolerance_pct"):
                if eth_raw.get(key) is not None:
                    self._warp_loaded_raw[f"eth.{key}"] = eth_raw.get(key)
        # Numbers as the runtime reads them -- quoted ones too ("0.0001") --
        # so an untouched field is written back exactly; "unlimited" stays
        # the checkbox's.
        def _numeric(v: Any) -> bool:
            if isinstance(v, bool):
                return False
            if isinstance(v, (int, float)):
                return True
            if isinstance(v, str) and v.strip().lower() != "unlimited":
                try:
                    float(v)
                except ValueError:
                    return False
                return True
            return False

        wm_raw = (reb_raw.get("wmillieth")
                  if isinstance(reb_raw, dict) else None)
        if isinstance(wm_raw, dict):
            for key in ("max_premium_pct", "max_spend_xch"):
                v = wm_raw.get(key)
                if _numeric(v):
                    self._warp_loaded_raw[f"wm.{key}"] = v
        cap_raw = warp.get("max_unwrap_millieth")
        if _numeric(cap_raw):
            self._warp_loaded_raw["max_unwrap_millieth"] = cap_raw

        _flag = self._warp_flag

        def _num(value: Any, default: float) -> float:
            try:
                out = float(value)
            except (TypeError, ValueError):
                return default
            return default if math.isnan(out) else out

        self._warp_auto_bridge.setChecked(_flag(warp.get("auto_bridge"), False))
        self._warp_min_auto.setValue(_num(warp.get("min_auto_bridge_usdc"), 0.0))
        raw_cap = warp.get("max_auto_bridge_usdc")
        unlimited = isinstance(raw_cap, str) and raw_cap.strip().lower() == "unlimited"
        self._warp_max_unlimited.setChecked(unlimited)
        if not unlimited:
            self._warp_max.setValue(_num(raw_cap, 5.0))
        self._warp_keep.setValue(_num(warp.get("keep_usdc_on_base"), 0.0))

        reb = warp.get("rebalance")
        self._loaded_rebalance = reb if isinstance(reb, dict) else None
        eth = (reb or {}).get("eth") if isinstance(reb, dict) else None
        reb_on = isinstance(reb, dict) and _flag(reb.get("enabled"), False)
        self._eth_auto_topup.setChecked(bool(reb_on and isinstance(eth, dict)))
        if isinstance(eth, dict):
            self._eth_reserve_target.setValue(_num(eth.get("target"), 0.01))
            self._eth_reserve_tol.setValue(_num(eth.get("tolerance_pct"), 20.0))

        wm = (reb or {}).get("wmillieth") if isinstance(reb, dict) else None
        wm = wm if isinstance(wm, dict) else {}
        self._wm_source.setChecked(_flag(wm.get("enabled"), False))
        self._wm_source_loaded = (self._wm_source.isChecked()
                                  and self._eth_auto_topup.isChecked())
        self._wm_buy.setChecked(_flag(wm.get("buy_on_dexie"), False))
        self._wm_premium.setValue(_num(wm.get("max_premium_pct"), 3.0))
        self._wm_max_spend.setValue(_num(wm.get("max_spend_xch"), 25.0))
        cap = warp.get("max_unwrap_millieth")
        cap_unlimited = isinstance(cap, str) and cap.strip().lower() == "unlimited"
        self._wm_unwrap_cap_unlimited_loaded = cap_unlimited
        self._wm_unwrap_unlimited.setChecked(cap_unlimited)
        self._wm_unwrap_unlimited_toggled = False
        if not cap_unlimited:
            self._wm_unwrap_cap.setValue(_num(cap, 10.0))
        self._refresh_warp_controls()

    def _populate_wm_reserve(self, strat: Any) -> None:
        """Load the wmilliETH.b gas reserve from strategy.asset_reserve_units.

        No entry shows the global Min Reserve Balance, which is what the
        engine applies to the coin until one is written.
        """
        self._wm_reserve_edited = False
        self._wm_reserve_loaded = None
        strat = strat if isinstance(strat, dict) else {}
        reserves = strat.get("asset_reserve_units")
        value = None
        if isinstance(reserves, dict):
            for k, v in reserves.items():
                if str(k).strip().lower() == _WMILLIETH_ASSET_ID:
                    value = v
        shown: Optional[float] = None
        if isinstance(value, (int, float)) and not isinstance(value, bool):
            shown = float(value)
        elif isinstance(value, str):
            # The engine reads a quoted number too; show it, keep it raw.
            try:
                shown = float(value)
            except ValueError:
                shown = None
        if shown is not None and math.isfinite(shown):
            self._wm_reserve_loaded = value
            self._wm_gas_reserve.setValue(shown)
        else:
            try:
                fallback = float(strat.get("min_reserve_units", 1.0))
            except (TypeError, ValueError):
                fallback = 1.0
            self._wm_gas_reserve.setValue(fallback)

    def _warp_value(self, key: str, shown: Any) -> Any:
        """*shown* if the operator edited *key*, else the loaded value."""
        if key not in getattr(self, "_warp_edited", set()) and key in getattr(
                self, "_warp_loaded_raw", {}):
            return self._warp_loaded_raw[key]
        return shown

    def _collect_warp_bridge(self) -> dict:
        """The warp keys this page owns, for deep-merge onto the on-disk block."""
        out: dict[str, Any] = {
            "auto_bridge": self._warp_auto_bridge.isChecked(),
            "min_auto_bridge_usdc": self._warp_value(
                "min_auto_bridge_usdc", round(self._warp_min_auto.value(), 3)),
            "max_auto_bridge_usdc": (
                "unlimited" if self._warp_max_unlimited.isChecked()
                else self._warp_value(
                    "max_auto_bridge_usdc", round(self._warp_max.value(), 3))
            ),
            "keep_usdc_on_base": self._warp_value(
                "keep_usdc_on_base", round(self._warp_keep.value(), 3)),
        }
        existing = self._loaded_rebalance
        has_usdc = isinstance(existing, dict) and isinstance(
            existing.get("usdc"), dict)
        # Read "enabled" the way the runtime does (true/1/"true"), so a USDC
        # band switched on as `enabled: "true"` is not saved back as off.
        had_wm = isinstance(existing, dict) and isinstance(
            existing.get("wmillieth"), dict)
        source = self._eth_auto_topup.isChecked() and self._wm_source.isChecked()
        if self._eth_auto_topup.isChecked():
            out["rebalance"] = {
                "enabled": True,
                "eth": {
                    "target": self._warp_value(
                        "eth.target",
                        round(self._eth_reserve_target.value(), 4)),
                    "tolerance_pct": self._warp_value(
                        "eth.tolerance_pct",
                        round(self._eth_reserve_tol.value(), 1)),
                },
            }
        elif isinstance(existing, dict):
            # Unticked: drop the ETH band this page owns. A hand-configured
            # USDC band stays exactly as it was (on, if it was on).
            enabled = self._warp_flag(existing.get("enabled"), False)
            out["rebalance"] = {"enabled": bool(enabled and has_usdc),
                                "eth": None}
        # [MILLIETH-TOPUP] The wmilliETH.b source rides the ETH band: with
        # the band gone it is switched off too, or a preserved USDC band
        # would leave an enabled source the parser refuses.
        if source:
            out["rebalance"]["wmillieth"] = {
                "enabled": True,
                "buy_on_dexie": self._wm_buy.isChecked(),
                "max_premium_pct": self._warp_value(
                    "wm.max_premium_pct", round(self._wm_premium.value(), 1)),
                "max_spend_xch": self._warp_value(
                    "wm.max_spend_xch", round(self._wm_max_spend.value(), 3)),
            }
        elif had_wm and "rebalance" in out:
            out["rebalance"]["wmillieth"] = {"enabled": False}
        # The unwrap cap gates manual unwraps too, so it is written only when
        # it was on disk, was touched, or the source was switched on in THIS
        # session (the operator saw the cap beside it) -- never invented for
        # a source already on at load, since stating a cap is what first
        # allows an unwrap.
        newly_on = source and not getattr(self, "_wm_source_loaded", False)
        if (newly_on or "max_unwrap_millieth" in self._warp_loaded_raw
                or "max_unwrap_millieth" in self._warp_edited
                or self._wm_unwrap_cap_unlimited_loaded
                or getattr(self, "_wm_unwrap_unlimited_toggled", False)
                or self._wm_unwrap_unlimited.isChecked()):
            out["max_unwrap_millieth"] = (
                "unlimited" if self._wm_unwrap_unlimited.isChecked()
                else self._warp_value(
                    "max_unwrap_millieth",
                    round(self._wm_unwrap_cap.value(), 3)))
        return out

    @staticmethod
    def _warp_flag(value: Any, default: bool) -> bool:
        """A warp boolean as the runtime parsers read it: True/False, 0/1,
        or the strings "true"/"false" (blank keeps *default*). Anything else
        keeps *default* rather than guessing."""
        if isinstance(value, bool):
            return value
        if isinstance(value, int) and value in (0, 1):
            return bool(value)
        if isinstance(value, str):
            spelled = value.strip().lower()
            if spelled in ("true", "false"):
                return spelled == "true"
        return default

    def _merged_rebalance_error(self) -> str:
        """Why the rebalance block as it would land ON DISK would be refused.

        The page writes only the keys it owns and the deep merge keeps the
        rest (a USDC band, cooldown_s, ...), so ticking Auto top-up can
        enable a block whose PRESERVED parts are invalid -- and a refused
        block stops every automatic bridge. Validate the merged result with
        the runtime's own parser.
        """
        if not self._warp_section_present:
            return ""
        edit = self._collect_warp_bridge().get("rebalance")
        if not isinstance(edit, dict) or not edit.get("enabled"):
            return ""
        from gui.services.config_split import deep_merge
        from gui.services.warp import rebalance as rb

        merged = copy.deepcopy(self._loaded_rebalance or {})
        deep_merge(merged, copy.deepcopy(edit))
        try:
            rb.parse_rebalance_config(
                {"rebalance": merged},
                min_gas_wei=int(round(self._RELAY_GAS_FLOOR_ETH * 10 ** 18)),
            )
        except rb.RebalanceConfigError as exc:
            return (f"warp.rebalance would be rejected after saving: {exc}. "
                    "Fix it in config.yaml or untick Auto top-up.")
        return ""

    def _block_all_signals(self, block: bool) -> None:
        """Block or unblock signals on all tracked input widgets.

        Parameters
        ----------
        block : bool
            True to block, False to unblock.
        """
        widgets_to_block = [
            self._fn_host, self._fn_port, self._fn_cert, self._fn_key,
            self._wl_host, self._wl_port, self._wl_cert, self._wl_key,
            self._wl_fingerprint,
            self._sage_enabled, self._sage_host, self._sage_port,
            self._sage_cert, self._sage_key,
            self._dx_api_base, self._dx_rate_limit,
            self._pairs_table,
            self._gamma, self._kappa, self._phi, self._q_max,
            self._min_profit_bps, self._offer_ttl, self._num_tiers,
            self._tier_table,
            self._min_reserve_units, self._min_trading_units,
            self._auto_rebalance,
            self._soft_limit, self._hard_limit, self._single_cat_cap,
            self._kelly_fraction, self._max_capital_per_pair,
            self._max_drawdown_pct, self._loss_window_blocks,
            self._max_window_loss_bps, self._shutdown_offers,
            self._prom_port, self._tg_token, self._tg_chat_id,
            self._lookback_blocks, self._yz_alpha, self._candle_agg_blocks,
            self._db_path, self._yaml_editor,
            self._theme_combo, self._font_size_spin,
            self._chart_interval, self._dash_interval,
            self._show_grid, self._mono_font_combo,
            # Fees
            self._fees_enabled, self._daily_budget_mojos,
            self._fee_to_gain_max_ratio, self._min_fee_mojos,
            self._max_fee_mojos, self._adaptive_fee_enabled,
            self._fee_window_blocks,
            self._fee_reserve_xch, self._fee_min_spendable_xch,
            self._taker_min_spendable_xch, self._min_base_eth,
            # Arbitrage
            self._arb_enabled,
            self._tri_min_profit_bps, self._tri_slippage_bps,
            self._tri_per_leg_fee_bps,
            self._cex_dex_min_edge_bps, self._cex_dex_max_edge_bps,
            self._cex_fee_bps,
            self._cross_dex_min_edge_bps, self._tibetswap_fee_bps,
            self._cross_bridge_min_edge_bps, self._bridge_cost_bps,
            self._arb_max_position, self._arb_default_confidence,
            self._arb_min_confidence,
            # Depeg & Aging
            self._depeg_enabled, self._depeg_warn_pct, self._depeg_bail_pct,
            self._depeg_sustained_blocks, self._depeg_auto_disable,
            self._depeg_alert_warn, self._depeg_alert_bail,
            self._aging_enabled, self._aging_start_blocks,
            self._aging_max_loss_relax_bps, self._aging_relax_rate,
            # CoinGecko
            self._cg_enabled, self._cg_coin_ids, self._cg_polling_interval,
            self._cg_api_key,
            # warp.green bridge + ETH fee reserve
            self._warp_auto_bridge, self._warp_min_auto, self._warp_max,
            self._warp_max_unlimited, self._warp_keep,
            self._eth_auto_topup, self._eth_reserve_target,
            self._eth_reserve_tol,
            # ETH top-up from wmilliETH.b
            self._wm_gas_reserve, self._wm_source, self._wm_unwrap_cap,
            self._wm_unwrap_unlimited, self._wm_buy, self._wm_premium,
            self._wm_max_spend,
            # [OPTIONS]
            *(
                self._options_section.inputs()
                if getattr(self, "_options_section", None) is not None
                else []
            ),
        ]
        for w in widgets_to_block:
            w.blockSignals(block)

    # ===================================================================
    # Pairs table helpers
    # ===================================================================

    def _insert_pair_row(
        self,
        pair: dict[str, Any],
        *,
        ratio_target: Optional[float] = None,
        baseline: Optional[float] = None,
        source_name: str = "",
    ) -> None:
        """Append a single pair to the pairs table.

        Parameters
        ----------
        pair : dict[str, Any]
            Must contain keys: name, base_asset_id, quote_asset_id, enabled.
        ratio_target : float | None
            This pair's ``strategy.ratio_target_by_pair`` value, shown in the
            Ratio Target column (blank when ``None``).
        baseline : float | None
            The value the page last knew to be on disk for this pair (see
            :class:`gui.ratio_targets.RatioRow`).
        source_name : str
            The pair name the row is populated under; ``""`` for a pair
            added in the UI.
        """
        row = self._pairs_table.rowCount()
        self._pairs_table.insertRow(row)

        # Enabled checkbox -- centred in cell.
        # Unlabeled: a plain QCheckBox would shrink its clickable area
        # with the indicator, so only the small box would toggle the row.
        cb = HitTargetCheckBox()
        cb.setChecked(_pair_flag(pair, "enabled", True))
        cb.setToolTip(
            "Quote this pair.  Unticking it applies to the running engine "
            "at its next heartbeat after Save (its resting offers are "
            "cancelled).  Ticking a pair that was off when the engine "
            "started, adding a pair or removing one needs an engine "
            "restart: Settings offers one after Save."
        )
        cb.stateChanged.connect(lambda _s, ti=1: self._mark_dirty(ti))
        cb_container = QWidget()
        cb_layout = QHBoxLayout(cb_container)
        cb_layout.setAlignment(Qt.AlignmentFlag.AlignCenter)
        cb_layout.setContentsMargins(0, 0, 0, 0)
        cb_layout.addWidget(cb)
        self._pairs_table.setCellWidget(row, 0, cb_container)

        # Name.  Stash the full original pair dict on the name item so
        # we can preserve per-pair extras (is_stablecoin, peg_target,
        # depeg_*, *_override, etc.) that the table doesn't expose.
        # Without this, _collect_config_dict() would silently drop them.
        name_item = QTableWidgetItem(str(pair.get("name", "")))
        name_item.setFlags(
            name_item.flags() | Qt.ItemFlag.ItemIsEditable
        )
        name_item.setData(Qt.ItemDataRole.UserRole, copy.deepcopy(pair))
        self._pairs_table.setItem(row, 1, name_item)

        # Base asset.
        base_item = QTableWidgetItem(str(pair.get("base_asset_id", "xch")))
        base_item.setFlags(
            base_item.flags() | Qt.ItemFlag.ItemIsEditable
        )
        self._pairs_table.setItem(row, 2, base_item)

        # Quote asset.
        quote_item = QTableWidgetItem(str(pair.get("quote_asset_id", "")))
        quote_item.setFlags(
            quote_item.flags() | Qt.ItemFlag.ItemIsEditable
        )
        self._pairs_table.setItem(row, 3, quote_item)

        # [RATIO-SOT] This pair's strategy.ratio_target_by_pair entry as a
        # percent.  The exact fractions and the populated name ride on the
        # item, so a save can tell an edit from a re-render and a rename
        # from a new pair (see gui.ratio_targets).  Set before setItem,
        # while no cellChanged can fire for them.
        ratio_item = QTableWidgetItem(format_ratio_pct(ratio_target))
        ratio_item.setFlags(
            ratio_item.flags() | Qt.ItemFlag.ItemIsEditable
        )
        ratio_item.setData(_RATIO_SHOWN_ROLE, valid_ratio(ratio_target))
        ratio_item.setData(_RATIO_BASELINE_ROLE, valid_ratio(baseline))
        ratio_item.setData(_RATIO_SOURCE_ROLE, source_name)
        ratio_item.setToolTip(
            "Target base-value ratio for this pair, in percent, saved to "
            "strategy.ratio_target_by_pair -- the only per-pair target the "
            "engine reads.  Leave blank to use strategy.ratio_target.  The "
            "Wallet tab's Apply also writes this map; a Save changes only "
            "the cells you edit and keeps every other entry as it is on disk."
        )
        self._pairs_table.setItem(row, 4, ratio_item)

        # Read-only "Suggested (%)" column: the flow-keyed advisory target
        # from the offer-sizing calculator, filled in asynchronously.
        suggested_item = QTableWidgetItem("…")
        suggested_item.setFlags(
            suggested_item.flags() & ~Qt.ItemFlag.ItemIsEditable
        )
        suggested_item.setToolTip(_SUGGESTED_TOOLTIP_BASE)
        self._pairs_table.setItem(row, 5, suggested_item)
        self._apply_suggested_to_row(row)

        # Revive-market opt-in.  For a pair whose third-party book is
        # expected to be dead or stale: normally the engine refuses to quote
        # with no order-book reference at all; with this set it quotes from
        # the external fair-value estimate instead of going silent.  Junk
        # offers stay filtered out of pricing either way.  The runtime gate
        # ALWAYS requires a recent successful CoinGecko fetch -- an AMM pool
        # alone cannot satisfy it -- so the tooltip must say so, or an
        # operator with an AMM-backed pair ticks the box and watches
        # nothing happen.
        revive_cb = HitTargetCheckBox()   # unlabeled, same reason
        revive_cb.setChecked(_pair_flag(pair, "revive_market", False))
        revive_cb.setToolTip(
            "Revive a thin or dead market: keep quoting when the book is "
            "empty or one-sided, inside the revive limits (minimum "
            "spread, small offer size, daily loss budget), and keep "
            "posting while another pair's flash crash pauses the rest.  "
            "A coin with a CoinGecko listing is priced from it, and that "
            "needs a recent successful CoinGecko fetch -- an AMM pool "
            "alone does not satisfy that gate.  A coin without one (BYC) "
            "gets a synthetic price from its Dexie trades, the engine's "
            "estimate and its last known price, quoted wider the less "
            "certain it is.  Applies to the running engine at its next "
            "heartbeat after Save."
        )
        revive_cb.stateChanged.connect(lambda _s, ti=1: self._mark_dirty(ti))
        revive_container = QWidget()
        revive_layout = QHBoxLayout(revive_container)
        revive_layout.setAlignment(Qt.AlignmentFlag.AlignCenter)
        revive_layout.setContentsMargins(0, 0, 0, 0)
        revive_layout.addWidget(revive_cb)
        self._pairs_table.setCellWidget(row, 6, revive_container)

        # [PEGGUARD 2026-10-22] Per-pair peg guard, ticked by default.
        # Unticking it lets a REVIVE pair keep quoting through a peg
        # suspension or depeg bail-out; it has no effect unless Revive is
        # also ticked, so the revive limits always cover such a pair.
        guard_cb = HitTargetCheckBox()
        guard_cb.setChecked(_pair_flag(pair, "peg_guard", True))
        guard_cb.setToolTip(
            "Peg guard: stop quoting this pair when a pegged coin in it "
            "loses its peg.  Untick for a riskier revival attempt: the "
            "pair then keeps quoting through a depeg, inside the revive "
            "limits (spread floor, offer size, daily loss budget).  Only "
            "takes effect when Revive is also ticked.  Depeg alerts "
            "still fire and every other pair stays guarded.  Applies to the "
            "running engine at its next heartbeat after Save."
        )
        guard_cb.stateChanged.connect(lambda _s, ti=1: self._mark_dirty(ti))
        guard_container = QWidget()
        guard_layout = QHBoxLayout(guard_container)
        guard_layout.setAlignment(Qt.AlignmentFlag.AlignCenter)
        guard_layout.setContentsMargins(0, 0, 0, 0)
        guard_layout.addWidget(guard_cb)
        self._pairs_table.setCellWidget(row, 7, guard_container)

        # Action buttons.
        actions = QWidget()
        actions_layout = QHBoxLayout(actions)
        # 1px vertically, not 2: these margins sit on TOP of the button's
        # own height inside the row, and were what pushed the wrapped widget
        # past the row on a large font.
        actions_layout.setContentsMargins(4, 1, 4, 1)
        actions_layout.setSpacing(4)

        remove_btn = QPushButton("Remove")
        remove_btn.setObjectName("dangerButton")
        remove_btn.setProperty("compact", True)   # see theme.py, same reason
        remove_btn.setToolTip("Remove this trading pair")
        # Resolve the button's current row at click time rather than
        # capturing a row index at insert time.  Captured indices go
        # stale when earlier rows are deleted.  indexAt() expects
        # VIEWPORT coordinates: btn.pos() is relative to the actions
        # container (always ~(4,2), which maps to row 0 for every row),
        # so ask for the container's position -- the container is the
        # cell widget and its pos() is viewport-relative.
        remove_btn.clicked.connect(
            lambda _checked, btn=remove_btn: self._on_remove_pair(
                self._pairs_table.indexAt(btn.parentWidget().pos()).row()
            )
        )
        actions_layout.addWidget(remove_btn)
        self._pairs_table.setCellWidget(row, 8, actions)

    def _on_add_pair(self) -> None:
        """Open the Add Pair dialog and append the result to the table."""
        dialog = _AddPairDialog(self)
        if dialog.exec() == QDialog.DialogCode.Accepted:
            self._insert_pair_row(dialog.pair_data())
            self._mark_dirty(1)

    def _on_remove_pair(self, row: int) -> None:
        """Remove *row* from the pairs table after confirmation.

        Parameters
        ----------
        row : int
            Zero-based row index to remove.
        """
        if row < 0 or row >= self._pairs_table.rowCount():
            return
        name_item = self._pairs_table.item(row, 1)
        pair_name = name_item.text() if name_item else f"row {row}"
        reply = QMessageBox.question(
            self,
            "Remove Pair",
            f"Remove trading pair '{pair_name}'?",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
        )
        if reply == QMessageBox.StandardButton.Yes:
            self._pairs_table.removeRow(row)
            self._mark_dirty(1)

    def _ratio_rows(self) -> list[RatioRow]:
        """The pairs table as :func:`gui.ratio_targets.merge_ratio_targets` reads it."""
        rows: list[RatioRow] = []
        for row in range(self._pairs_table.rowCount()):
            name_item = self._pairs_table.item(row, 1)
            # Unstripped, exactly as _collect_config_dict saves the name.
            name = name_item.text() if name_item is not None else ""
            ratio_item = self._pairs_table.item(row, 4)
            if ratio_item is None:
                rows.append(RatioRow(name=name))
                continue
            source = ratio_item.data(_RATIO_SOURCE_ROLE)
            rows.append(RatioRow(
                name=name,
                text=ratio_item.text(),
                shown=valid_ratio(ratio_item.data(_RATIO_SHOWN_ROLE)),
                baseline=valid_ratio(ratio_item.data(_RATIO_BASELINE_ROLE)),
                source_name=source if isinstance(source, str) else "",
            ))
        return rows

    def _rebase_ratio_cells(self, targets: dict[Any, Any]) -> None:
        """Show *targets* -- what a save just wrote -- and make it the baseline.

        Without this, a cell edited and saved still reads as an edit, so the
        NEXT save would re-apply it over any newer on-disk value: a Wallet
        tab Apply made in between would be reverted.
        """
        names: set[str] = set()
        blocked = self._pairs_table.blockSignals(True)
        try:
            for row in range(self._pairs_table.rowCount()):
                name_item = self._pairs_table.item(row, 1)
                if name_item is None:
                    continue
                name = name_item.text()
                names.add(name)
                ratio_item = self._pairs_table.item(row, 4)
                if ratio_item is None:
                    continue
                value = valid_ratio(targets.get(name))
                ratio_item.setText(format_ratio_pct(value))
                ratio_item.setData(_RATIO_SHOWN_ROLE, value)
                ratio_item.setData(_RATIO_BASELINE_ROLE, value)
                ratio_item.setData(_RATIO_SOURCE_ROLE, name)
        finally:
            self._pairs_table.blockSignals(blocked)
        self._populated_ratio_pair_names = frozenset(names)

    def _warn_legacy_ratio_mirrors(self, path: Path, pairs: Any) -> None:
        """Warn ONCE per key about retired pairs[].ratio_target_override lines.

        [RATIO-SOT] Operator decision: a Save never deletes them (no silent
        deletion), so the log names them instead -- once per (pair, value),
        not on every load of the same file.  A later load names only the
        entries no earlier warning has named.
        """
        mirrors = legacy_ratio_mirrors(pairs)
        unseen = [
            (name, value)
            for name, value in mirrors
            if (name, repr(value)) not in self._warned_legacy_ratio_mirrors
        ]
        if not unseen:
            return
        self._warned_legacy_ratio_mirrors |= frozenset(
            (name, repr(value)) for name, value in unseen
        )
        log.warning(
            "Settings: %s carries retired pairs[].ratio_target_override keys. "
            "Nothing reads them -- the engine never did; its per-pair target "
            "is strategy.ratio_target_by_pair, which the Ratio Target column "
            "shows -- and a Save leaves these lines untouched. You may delete "
            "them: %s",
            path,
            ", ".join(f"{name}={value!r}" for name, value in unseen),
        )

    # ===================================================================
    # Suggested ratio targets (advisory, async)
    # ===================================================================

    def showEvent(self, event: Any) -> None:  # noqa: N802 -- Qt override
        """Re-compute the advisory suggested targets whenever the panel
        becomes visible, per the column's "re-computed on open" contract."""
        super().showEvent(event)
        self._refresh_suggested_targets()

    def _refresh_suggested_targets(self) -> None:
        """Kick off the async suggested-target computation.

        The dexie fetch and the read-only DB queries run on a dedicated
        QThread (database_service worker pattern); results arrive via
        queued signals, so the UI thread never blocks.  A run already in
        flight is left alone.
        """
        if self._suggest_thread is not None:
            return
        self._set_all_suggested_cells(
            "…", _SUGGESTED_TOOLTIP_BASE + "\n\nComputing…"
        )
        thread = QThread(self)
        worker = _SuggestedTargetsWorker(self._config_path,
                                         self._sizing_db_path)
        worker.moveToThread(thread)
        thread.started.connect(worker.run)
        worker.ready.connect(self._on_suggested_ready)
        worker.failed.connect(self._on_suggested_failed)
        worker.ready.connect(thread.quit)
        worker.failed.connect(thread.quit)
        thread.finished.connect(worker.deleteLater)
        thread.finished.connect(self._on_suggest_thread_finished)
        thread.finished.connect(thread.deleteLater)
        self._suggest_thread = thread
        self._suggest_worker = worker
        thread.start()

    @Slot()
    def _on_suggest_thread_finished(self) -> None:
        self._suggest_thread = None
        self._suggest_worker = None

    @Slot(dict)
    def _on_suggested_ready(self, pairs: dict) -> None:
        self._suggested_targets = pairs
        self._apply_suggested_targets()

    @Slot(str)
    def _on_suggested_failed(self, message: str) -> None:
        log.warning("Suggested ratio targets unavailable: %s", message)
        self._suggested_targets = None
        self._set_all_suggested_cells(
            "n/a",
            _SUGGESTED_TOOLTIP_BASE + f"\n\nUnavailable: {message}",
        )

    def _apply_suggested_targets(self) -> None:
        """Write the computed suggestions into column 5 of every row."""
        for row in range(self._pairs_table.rowCount()):
            self._apply_suggested_to_row(row)

    def _apply_suggested_to_row(self, row: int) -> None:
        """Fill the read-only Suggested cell of *row* from the cache.

        Signals are blocked around the update: the pairs table's
        cellChanged is wired to dirty-tracking, and this advisory column
        must never mark the config dirty.
        """
        item = self._pairs_table.item(row, 5)
        name_item = self._pairs_table.item(row, 1)
        if item is None or name_item is None:
            return
        if self._suggested_targets is None:
            return  # leave the placeholder ("…" or "n/a") in place
        info = self._suggested_targets.get(name_item.text().strip())
        blocked = self._pairs_table.blockSignals(True)
        try:
            if info is None:
                item.setText("n/a")
                item.setToolTip(
                    _SUGGESTED_TOOLTIP_BASE
                    + "\n\nNot computed for this pair (disabled or not "
                    "in the loaded config)."
                )
                item.setForeground(QColor(_C.TEXT_DISABLED))
                return
            ratio = info.get("ratio")
            if ratio is None:
                item.setText("n/a")
                item.setToolTip(
                    _SUGGESTED_TOOLTIP_BASE
                    + f"\n\n{info.get('reason', 'not computable')}"
                )
                item.setForeground(QColor(_C.TEXT_DISABLED))
                return
            if info.get("artifact"):
                # Upper-bound artifact (e.g. XCH/DBX's max(fills,1)
                # divisor): "~" prefix and muted colour.
                item.setText(f"~{ratio * 100.0:.2f}")
                item.setToolTip(
                    _SUGGESTED_TOOLTIP_BASE
                    + f"\n\nUPPER-BOUND ARTIFACT: {info.get('reason', '')}"
                )
                item.setForeground(QColor(_C.TEXT_SECONDARY))
            else:
                item.setText(f"{ratio * 100.0:.2f}")
                item.setToolTip(_SUGGESTED_TOOLTIP_BASE)
                item.setForeground(QColor(_C.TEXT_PRIMARY))
        finally:
            self._pairs_table.blockSignals(blocked)

    def _set_all_suggested_cells(self, text: str, tooltip: str) -> None:
        blocked = self._pairs_table.blockSignals(True)
        try:
            for row in range(self._pairs_table.rowCount()):
                item = self._pairs_table.item(row, 5)
                if item is not None:
                    item.setText(text)
                    item.setToolTip(tooltip)
                    item.setForeground(QColor(_C.TEXT_DISABLED))
        finally:
            self._pairs_table.blockSignals(blocked)

    # ===================================================================
    # Tier table helpers
    # ===================================================================

    def _populate_tier_table(
        self,
        spacing: list[float],
        sizes: list[float],
    ) -> None:
        """Fill the tier configuration table from lists.

        Parameters
        ----------
        spacing : list[float]
            Spread in basis points for each tier.
        sizes : list[float]
            Capital fraction for each tier (should sum to 1.0).
        """
        num = max(len(spacing), len(sizes), self._num_tiers.value())
        self._tier_table.setRowCount(0)
        self._tier_table.blockSignals(True)
        for i in range(num):
            row = self._tier_table.rowCount()
            self._tier_table.insertRow(row)

            # Tier number (read-only).
            tier_item = QTableWidgetItem(str(i + 1))
            tier_item.setFlags(
                tier_item.flags() & ~Qt.ItemFlag.ItemIsEditable
            )
            tier_item.setTextAlignment(Qt.AlignmentFlag.AlignCenter)
            self._tier_table.setItem(row, 0, tier_item)

            # Spread bps (editable).
            sp_val = spacing[i] if i < len(spacing) else 0.0
            sp_item = QTableWidgetItem(f"{sp_val:.0f}")
            sp_item.setTextAlignment(Qt.AlignmentFlag.AlignCenter)
            self._tier_table.setItem(row, 1, sp_item)

            # Size pct (editable).
            sz_val = sizes[i] if i < len(sizes) else 0.0
            sz_item = QTableWidgetItem(f"{sz_val:.2f}")
            sz_item.setTextAlignment(Qt.AlignmentFlag.AlignCenter)
            self._tier_table.setItem(row, 2, sz_item)

        self._tier_table.blockSignals(False)
        self._update_tier_sum_label()

    def _on_num_tiers_changed(self, value: int) -> None:
        """Adjust the tier table row count when num_tiers changes.

        Parameters
        ----------
        value : int
            New tier count.
        """
        current = self._tier_table.rowCount()
        if value > current:
            # Add rows with default zero values.
            self._tier_table.blockSignals(True)
            for i in range(current, value):
                row = self._tier_table.rowCount()
                self._tier_table.insertRow(row)
                tier_item = QTableWidgetItem(str(i + 1))
                tier_item.setFlags(
                    tier_item.flags() & ~Qt.ItemFlag.ItemIsEditable
                )
                tier_item.setTextAlignment(Qt.AlignmentFlag.AlignCenter)
                self._tier_table.setItem(row, 0, tier_item)

                sp_item = QTableWidgetItem("0")
                sp_item.setTextAlignment(Qt.AlignmentFlag.AlignCenter)
                self._tier_table.setItem(row, 1, sp_item)

                sz_item = QTableWidgetItem("0.00")
                sz_item.setTextAlignment(Qt.AlignmentFlag.AlignCenter)
                self._tier_table.setItem(row, 2, sz_item)
            self._tier_table.blockSignals(False)
        elif value < current:
            for _ in range(current - value):
                self._tier_table.removeRow(self._tier_table.rowCount() - 1)
        self._update_tier_sum_label()

    def _update_tier_sum_label(self) -> None:
        """Recalculate and display the sum of tier size percentages."""
        total = 0.0
        for row in range(self._tier_table.rowCount()):
            item = self._tier_table.item(row, 2)
            if item and item.text():
                try:
                    total += float(item.text())
                except ValueError:
                    pass
        ok = abs(total - 1.0) < 0.005
        colour = _C.PROFIT_GREEN if ok else _C.LOSS_RED
        self._tier_sum_label.setText(
            f"Size total: {total:.2f}  "
            f"{'(valid)' if ok else '(must equal 1.00)'}"
        )
        self._tier_sum_label.setStyleSheet(
            f"color: {colour}; font-size: 9pt;"
        )

    # ===================================================================
    # Soft-limit progress bar
    # ===================================================================

    def _update_soft_limit_bar(self, value: float) -> None:
        """Refresh the soft-limit progress bar visualisation.

        Parameters
        ----------
        value : float
            Current soft-limit fraction (0.0 - 1.0).
        """
        pct = int(value * 100)
        self._soft_limit_bar.setValue(pct)
        self._soft_limit_bar.setFormat(f"{pct}%")

    # ===================================================================
    # Token visibility toggle
    # ===================================================================

    def _toggle_token_visibility(self) -> None:
        """Toggle the Telegram bot token between hidden and visible."""
        if self._tg_token.echoMode() == QLineEdit.EchoMode.Password:
            self._tg_token.setEchoMode(QLineEdit.EchoMode.Normal)
            self._tg_token_toggle.setText("Hide")
        else:
            self._tg_token.setEchoMode(QLineEdit.EchoMode.Password)
            self._tg_token_toggle.setText("Show")

    def _toggle_cg_apikey_visibility(self) -> None:
        """Toggle the CoinGecko API key between hidden and visible."""
        if self._cg_api_key.echoMode() == QLineEdit.EchoMode.Password:
            self._cg_api_key.setEchoMode(QLineEdit.EchoMode.Normal)
            self._cg_apikey_toggle.setText("Hide")
        else:
            self._cg_api_key.setEchoMode(QLineEdit.EchoMode.Password)
            self._cg_apikey_toggle.setText("Show")

    # ===================================================================
    # Validation
    # ===================================================================

    def _validate(self) -> list[str]:
        """Validate all fields and return a list of error messages.

        Fields with errors receive a red border via inline QSS.
        Fields that pass validation have their border reset.

        Returns
        -------
        list[str]
            Human-readable validation error messages.  Empty if valid.
        """
        errors: list[str] = []

        # Helper to mark / clear a widget.
        def _set_valid(widget: QWidget, valid: bool, msg: str = "") -> None:
            if hasattr(widget, "setStyleSheet"):
                border = _VALID_BORDER if valid else _INVALID_BORDER
                widget.setStyleSheet(border)
            if not valid and msg:
                widget.setToolTip(msg)
                errors.append(msg)

        # -- Connection: hosts must not be blank --
        _set_valid(
            self._fn_host,
            bool(self._fn_host.text().strip()),
            "Full-node host is required.",
        )
        _set_valid(
            self._wl_host,
            bool(self._wl_host.text().strip()),
            "Wallet host is required.",
        )
        _set_valid(
            self._dx_api_base,
            bool(self._dx_api_base.text().strip()),
            "Dexie API base URL is required.",
        )

        # -- warp: an ETH fee-reserve band the rebalancer would refuse --
        # A refused band does not just skip the top-up: the rebalancer fails
        # closed and stands every automatic bridge down with it.
        eth_band_err = self._eth_band_error()
        _set_valid(self._eth_reserve_target, not eth_band_err, eth_band_err)
        # A zero auto-bridge minimum means NO automatic bridging (the auto
        # job and the rebalancer's leg both treat it so); refuse it while
        # Auto-bridge is ticked rather than save a setting that contradicts it.
        if self._warp_section_present and self._warp_auto_bridge.isChecked():
            min_ok = self._warp_min_auto.value() >= 0.002
            _set_valid(
                self._warp_min_auto, min_ok,
                "" if min_ok else (
                    "Auto-bridge Minimum must be at least 0.002 USDC while "
                    "Auto-bridge is on (0 would mean no automatic bridging)."),
            )
        if not eth_band_err:
            merged_err = self._merged_rebalance_error()
            _set_valid(self._eth_auto_topup, not merged_err, merged_err)

        # -- Risk: soft < hard --
        soft_ok = self._soft_limit.value() < self._hard_limit.value()
        _set_valid(
            self._soft_limit,
            soft_ok,
            "Soft limit must be less than hard limit.",
        )
        _set_valid(
            self._hard_limit,
            soft_ok,
            "Hard limit must exceed soft limit.",
        )

        # -- Tier sizes must sum to 1.0 --
        tier_sum = 0.0
        for row in range(self._tier_table.rowCount()):
            item = self._tier_table.item(row, 2)
            if item and item.text():
                try:
                    tier_sum += float(item.text())
                except ValueError:
                    errors.append(
                        f"Tier {row + 1} size is not a valid number."
                    )
        if self._tier_table.rowCount() > 0 and abs(tier_sum - 1.0) >= 0.005:
            errors.append(
                f"Tier size percentages sum to {tier_sum:.4f}, "
                "but must equal 1.0."
            )

        # -- Pair ratio overrides must be numeric percent in (0, 100) --
        ratio_errors: list[str] = []
        for row in range(self._pairs_table.rowCount()):
            name_item = self._pairs_table.item(row, 1)
            ratio_item = self._pairs_table.item(row, 4)
            pair_name = (
                name_item.text().strip()
                if name_item and name_item.text()
                else f"row {row + 1}"
            )
            ratio_text = ratio_item.text().strip() if ratio_item else ""
            ratio_text = ratio_text.replace("%", "")
            if not ratio_text:
                continue
            try:
                ratio_pct = float(ratio_text)
            except ValueError:
                ratio_errors.append(
                    f"Pair '{pair_name}' ratio override must be a number."
                )
                continue
            if not (0.0 < ratio_pct < 100.0):
                ratio_errors.append(
                    f"Pair '{pair_name}' ratio override must be >0 and <100."
                )
        _set_valid(
            self._pairs_table,
            len(ratio_errors) == 0,
            "One or more pair ratio overrides are invalid.",
        )
        errors.extend(ratio_errors)

        # [OPTIONS] The options book's own parser judges the Options tab, on
        # the config as it would be saved (the Connection tab included).
        section = getattr(self, "_options_section", None)
        if section is not None:
            from gui.services.config_split import deep_merge  # noqa: WPS433

            merged = copy.deepcopy(self._clean_snapshot or {})
            edits = self._collect_config_dict()
            edits.pop("options", None)
            deep_merge(merged, edits)
            if section.wants_writing():
                errors.extend(section.validate(merged))
            else:
                # [review] Untouched, the tab still depends on the Connection
                # tab: refuse a save that would break a book that was fine.
                errors.extend(section.validate_untouched(self._clean_snapshot or {}, merged))

        return errors

    # ===================================================================
    # Public API: load_config / save_config
    # ===================================================================

    def stop_background_work(self, timeout_ms: int = 2000) -> None:
        """Join the advisory worker thread before this widget is destroyed.

        A QThread still running when its C++ object is destroyed makes Qt
        call qFatal("QThread: Destroyed while thread is still running") and
        the process ABORTS -- reproduced against PySide6 6.11: the run exits
        via the MSVC abort path instead of returning from main().

        The worker blocks on a dexie fetch with a 30s timeout, so quit()
        alone cannot return promptly: it only asks the thread's event loop to
        exit, while run() is mid-request.  Wait briefly, then terminate as a
        last resort -- an abrupt stop of a READ-ONLY advisory query during
        shutdown is strictly better than aborting the application.

        Child widgets do not receive closeEvent when the top-level window
        closes, which is why this is public and called by MainWindow.
        """
        # Wallet Link probes: read-only RPC reads, same shutdown rule.
        for target, probe_thread in list(self._probe_threads.items()):
            probe_thread.quit()
            if not probe_thread.wait(timeout_ms):
                probe_thread.terminate()
                probe_thread.wait(1000)
            self._probe_threads.pop(target, None)

        thread = self._suggest_thread
        if thread is None:
            return
        thread.quit()
        if not thread.wait(timeout_ms):
            thread.terminate()
            thread.wait(1000)
        self._suggest_thread = None
        self._suggest_worker = None

    def set_sizing_db_path(self, db_path: Optional[str]) -> None:
        """Tell the advisory targets calculator where the database lives."""
        self._sizing_db_path = db_path

    def load_config(self, path: str) -> None:
        """Load a YAML configuration file and populate all widgets.

        Parameters
        ----------
        path : str
            Filesystem path to a YAML config file.
        """
        self._load_config(path, quiet=False)

    def reload_from_disk(self) -> bool:
        """[CONFIG-WATCH] Read the loaded config.yaml again, as it is now, without a dialog.

        False, and the page unchanged, when no file is loaded or it cannot be
        read or parsed (the reason is logged).
        """
        if not self._config_path:
            return False
        return self._load_config(self._config_path, quiet=True)

    def take_up_disk_change(self, path: str) -> bool:
        """[CONFIG-WATCH] config.yaml changed outside the app: show the file as it is now.

        A page with unsaved edits keeps them and says the file changed: its
        Save keeps the outside change except where the page edited the same
        setting, and Reset shows the file. True when the page now shows the
        file.
        """
        stamp = datetime.datetime.now().strftime("%H:%M:%S")
        if not self._config_path:
            # [review #267] No file loaded (a first run): one that appears is
            # shown, unless the page is being filled in.
            if self._dirty or not self._load_config(path, quiet=True):
                return False
            self._last_saved_label.setText(
                f"Loaded at {stamp}: config.yaml appeared outside this page")
            return True
        try:
            same = (Path(path).expanduser().resolve()
                    == Path(self._config_path).expanduser().resolve())
        except OSError:
            same = False
        if not same:
            return False
        if self._dirty:
            self._disk_changed_under_edits = True
            self._last_saved_label.setText(
                f"config.yaml changed outside this page at {stamp}: Save keeps "
                "those changes, except where you edited the same setting here"
            )
            log.info("Settings: %s changed outside this page while it has "
                     "unsaved edits; the page keeps them", path)
            return False
        if not self.reload_from_disk():
            return False
        self._last_saved_label.setText(
            f"Reloaded at {stamp}: config.yaml changed outside this page")
        return True

    def _load_config(self, path: str, *, quiet: bool) -> bool:
        """load_config(); *quiet*: log a file that will not load instead of a dialog."""
        resolved = Path(path).expanduser().resolve()
        if not resolved.is_file():
            if quiet:
                log.warning("Settings: %s is not there; the page keeps what it "
                            "shows", resolved)
                return False
            QMessageBox.warning(
                self,
                "Load Error",
                f"Configuration file not found:\n{resolved}",
            )
            return False

        try:
            with open(resolved, encoding="utf-8") as fh:
                raw: dict[str, Any] = yaml.safe_load(fh) or {}
        except yaml.YAMLError as exc:
            if quiet:
                log.warning("Settings: %s does not parse (%s); the page keeps "
                            "what it shows", resolved, exc)
                return False
            QMessageBox.critical(
                self,
                "YAML Parse Error",
                f"Failed to parse {resolved}:\n\n{exc}",
            )
            return False
        except OSError as exc:
            if not quiet:
                raise
            log.warning("Settings: %s could not be read (%s); the page keeps "
                        "what it shows", resolved, exc)
            return False
        if quiet and not isinstance(raw, dict):
            log.warning("Settings: %s is not a mapping; the page keeps what it "
                        "shows", resolved)
            return False

        # Merge secrets.yaml so that SSL paths, fingerprint, API keys etc.
        # are populated in the widgets.
        from gui.services.config_split import deep_merge  # noqa: WPS433

        secrets_path = resolved.parent / "secrets.yaml"
        if secrets_path.is_file():
            try:
                with open(secrets_path, encoding="utf-8") as fh:
                    secrets = yaml.safe_load(fh) or {}
                if isinstance(secrets, dict):
                    deep_merge(raw, secrets)
            except Exception as exc:
                log.warning("Failed to merge secrets.yaml into settings: %s", exc)

        # [review #267] A file that parses can still hold a value the page
        # cannot show (``wallet_port: typo``), and populating stops part way.
        # A quiet reload puts the page back as it was and reports False, so
        # no mix of old and new values passes for clean.
        shown_before: dict[str, Any] | None = None
        if quiet:
            from gui.services.config_split import deep_merge  # noqa: WPS433

            shown_before = copy.deepcopy(self._clean_snapshot or {})
            deep_merge(shown_before, self._collect_config_dict())
        loaded_before = self._config_path
        self._config_path = str(resolved)
        try:
            self._populate_from_dict(raw)
        except Exception as exc:  # noqa: BLE001 - any value the page cannot show
            if not quiet:
                raise
            log.warning("Settings: %s holds a value this page cannot show (%s); "
                        "the page keeps what it showed", resolved, exc)
            self._config_path = loaded_before
            try:
                self._populate_from_dict(shown_before or {})
            except Exception:  # noqa: BLE001 - logged; the page stays as it is
                log.exception("Settings: the page could not be put back as it was")
            return False
        self._warn_legacy_ratio_mirrors(resolved, raw.get("pairs"))

        # Snapshot for reset.
        self._clean_snapshot = copy.deepcopy(raw)
        self._clear_dirty()
        # [CONFIG-WATCH] What a save tells this page's edits from.
        self._form_baseline = self._form_for_diff()
        self._disk_changed_under_edits = False

        self._config_path_label.setText(f"Config: {resolved}")
        self._last_saved_label.setText("")
        log.info("Settings loaded from %s", resolved)

        # Advisory column: recompute the flow-keyed suggestions for the
        # freshly loaded pair list (async; never blocks the UI thread).
        self._refresh_suggested_targets()
        return True

    def _form_for_diff(self) -> dict[str, Any]:
        """[CONFIG-WATCH] Every value the page shows, the Options tab's included.

        A save tells the page's edits from the difference between this as the
        page read the file and this now. The Options tab joins a save only
        once edited, but is compared always.
        """
        form = self._collect_config_dict()
        section = getattr(self, "_options_section", None)
        if section is not None and "options" not in form:
            try:
                form["options"] = section.collect()
            except ValueError:
                pass  # malformed: _validate names it, and there is no value to compare
        return form

    def _config_problems(self, root: dict[str, Any]) -> list[str]:
        """[review #267] What the page's own checks refuse in *root*, a whole config.

        The dictionary half of _validate, for a save that merged in changes
        made outside the page: the page checked its own values, not those
        values beside the file's. Hosts, the risk limits' order, the tier
        sizes, and the options book's and the warp rebalancer's own parsers.
        """
        problems: list[str] = []

        def section(name: str) -> dict[str, Any]:
            value = root.get(name)
            return value if isinstance(value, dict) else {}

        chia, dexie, risk, strategy = (
            section(name) for name in ("chia", "dexie", "risk", "strategy"))
        for where, value in (("chia.full_node_host", chia.get("full_node_host")),
                             ("chia.wallet_host", chia.get("wallet_host")),
                             ("dexie.api_base", dexie.get("api_base"))):
            if value is not None and not str(value).strip():
                problems.append(f"{where} is blank")
        soft, hard = risk.get("soft_limit_pct"), risk.get("hard_limit_pct")
        if soft is not None and hard is not None:
            try:
                if not float(soft) < float(hard):
                    problems.append(f"risk.soft_limit_pct ({soft}) must be below "
                                    f"risk.hard_limit_pct ({hard})")
            except (TypeError, ValueError):
                problems.append(f"risk.soft_limit_pct and hard_limit_pct must be "
                                f"numbers (got {soft!r}, {hard!r})")
        sizes = strategy.get("tier_size_pct")
        if isinstance(sizes, list) and sizes:
            try:
                total = sum(float(size) for size in sizes)
            except (TypeError, ValueError):
                problems.append("strategy.tier_size_pct holds a value that is not a number")
            else:
                if abs(total - 1.0) >= 0.005:
                    problems.append(f"strategy.tier_size_pct sums to {total:.4f}, not 1.0")
        from gui.services.options import config as options_config  # noqa: WPS433

        try:
            options_config.parse(copy.deepcopy(root))
        except (TypeError, ValueError, ArithmeticError) as exc:
            # OptionsConfigError, and [review #267] the parser's own int()
            # of a value such as chia.wallet_port: typo, or a YAML .inf
            # (OverflowError).
            problems.append(f"options: {exc}")
        rebalance = section("warp").get("rebalance")
        if isinstance(rebalance, dict) and rebalance.get("enabled"):
            from gui.services.warp import rebalance as rb  # noqa: WPS433

            try:
                rb.parse_rebalance_config(
                    {"rebalance": copy.deepcopy(rebalance)},
                    min_gas_wei=int(round(self._RELAY_GAS_FLOOR_ETH * 10 ** 18)),
                )
            except (TypeError, ValueError) as exc:  # RebalanceConfigError too
                problems.append(f"warp.rebalance: {exc}")
        return problems

    def _read_disk_merged(self) -> dict[str, Any] | None:
        """[CONFIG-WATCH] config.yaml with secrets.yaml over it, as they are NOW.

        Read as load_config reads them, to compare with the loaded snapshot.
        None when the file cannot be read or does not parse to a mapping: the
        save then writes what the page read, as before.
        """
        if not self._config_path:
            return None
        from gui.services.config_split import load_merged  # noqa: WPS433

        try:
            root = load_merged(Path(self._config_path))
        except Exception as exc:  # noqa: BLE001 - a save must not fail on this
            log.warning(
                "Settings save: could not re-read %s (%s); what changed in it "
                "outside this page since it loaded is written over",
                self._config_path, exc,
            )
            return None
        return root if isinstance(root, dict) else None

    def _read_disk_strategy(self) -> Optional[dict[str, Any]]:
        """The ``strategy`` section of the loaded config.yaml as it is NOW.

        ``None`` when no path is loaded, or the file cannot be read or does
        not parse to a mapping; the save then merges onto its loaded snapshot
        instead.  Reads config.yaml only: ``strategy`` holds no secrets
        (config_split.SECRET_KEYS), so secrets.yaml is never opened here.
        """
        if not self._config_path:
            return None
        try:
            with open(self._config_path, encoding="utf-8") as fh:
                root = yaml.safe_load(fh)
        except (OSError, ValueError, yaml.YAMLError) as exc:
            log.warning(
                "Settings save: could not re-read %s (%s); ratio targets and "
                "Wallet-owned strategy keys merge onto the loaded snapshot",
                self._config_path, exc,
            )
            return None
        if not isinstance(root, dict):
            return None
        strategy = root.get("strategy")
        return strategy if isinstance(strategy, dict) else {}

    def _read_disk_section(self, name: str) -> Optional[dict[str, Any]]:
        """[S74] One top-level section of the loaded config.yaml as it is NOW.

        ``None`` when no path is loaded or the file cannot be read or parsed
        (the save then patches its loaded snapshot instead); ``{}`` when the
        file is readable and simply has no such section -- which is an answer,
        not a failure.  config.yaml only, never secrets.yaml.
        """
        if not self._config_path:
            return None
        try:
            with open(self._config_path, encoding="utf-8") as fh:
                root = yaml.safe_load(fh)
        except (OSError, ValueError, yaml.YAMLError) as exc:
            log.warning(
                "Settings save: could not re-read %s (%s); the %s section "
                "is patched onto the loaded snapshot",
                self._config_path, exc, name,
            )
            return None
        if not isinstance(root, dict):
            return None
        section = root.get(name)
        return dict(section) if isinstance(section, dict) else {}

    def _rebase_shutdown_offers(self, engine_section: Optional[dict[str, Any]]) -> None:
        """[S74] Show what the save left on disk and make it the baseline, so
        a later save cannot re-apply this one's edit over a newer on-disk
        value -- and an untouched page stops showing a value the file no
        longer has."""
        value = (engine_section or {}).get(stop_offers.CONFIG_KEY)
        self._populated_shutdown_offers = stop_offers.parse_policy(value)
        was_blocked = self._shutdown_offers.blockSignals(True)
        try:
            self._shutdown_offers.setCurrentIndex(stop_offers.POLICIES.index(
                self._populated_shutdown_offers or stop_offers.POLICY_CANCEL))
        finally:
            self._shutdown_offers.blockSignals(was_blocked)

    def save_config(self, path: Optional[str] = None) -> bool:
        """Validate and write the current settings to a YAML file.

        Parameters
        ----------
        path : str | None
            Destination path.  When *None*, re-uses the path from the
            most recent ``load_config()`` call.

        Returns
        -------
        bool
            True if the file was written successfully.
        """
        dest = path or self._config_path
        if not dest:
            dest, _ = QFileDialog.getSaveFileName(
                self,
                "Save Configuration",
                _DEFAULT_CONFIG_FILENAME,
                "YAML Files (*.yaml *.yml);;All Files (*)",
            )
            if not dest:
                return False

        # Run validation.
        errors = self._validate()
        if errors:
            QMessageBox.warning(
                self,
                "Validation Errors",
                "Please fix the following before saving:\n\n"
                + "\n".join(f"  - {e}" for e in errors),
            )
            return False

        # Deep-merge edited values onto the last-known-good on-disk
        # snapshot so any keys the GUI doesn't expose (e.g. strategy
        # tunables like sigma_floor, coin_pool_*, competitive_anchor_*,
        # comp_pid_*, risk.circuit_breaker_*, arbitrage.crossed_book_*,
        # etc.) survive a Save.  Without this merge, every Save would
        # silently drop dozens of fields.
        from gui.services.config_merge import (  # noqa: WPS433
            MISSING,
            del_at,
            dotted,
            get_at,
            keep_outside_edits,
            set_at,
        )
        from gui.services.config_split import (  # noqa: WPS433
            deep_merge,
            split_and_save,
        )

        cfg_edits = self._collect_config_dict()
        cfg = copy.deepcopy(self._clean_snapshot) if self._clean_snapshot else {}
        deep_merge(cfg, cfg_edits)
        # [CONFIG-WATCH] What changed in the file since this page read it, and
        # the page did not edit, is the file's: a save no longer writes the
        # page's copy over an edit made beside it (by hand, by a script). Where
        # both changed one setting the page's edit wins, and the log says so.
        # The sections below that already read the file afresh still do.
        same_file = bool(self._config_path) and (
            Path(dest).expanduser().resolve()
            == Path(self._config_path).expanduser().resolve()
        )
        kept_outside: list[Any] = []
        page_view = copy.deepcopy(cfg)  # what the page shows: its edits on what it read
        on_disk = (self._read_disk_merged()
                   if same_file and self._clean_snapshot else None)
        if on_disk is not None:
            kept_outside, replaced_outside = keep_outside_edits(
                cfg,
                loaded=self._clean_snapshot,
                on_disk=on_disk,
                page_loaded=self._form_baseline,
                page_now=self._form_for_diff(),
            )
            for path in kept_outside:
                log.info("Settings save: kept %s as changed in config.yaml "
                         "outside this page", dotted(path))
            for path in replaced_outside:
                log.warning("Settings save: %s was changed in config.yaml "
                            "outside this page, and this page's edit replaces "
                            "it", dotted(path))
        if kept_outside:
            # [review #267] _validate checked the page's values; the file's,
            # kept beside them, may not fit (a soft limit edited here above a
            # hard limit lowered in the file). Refuse what only the two
            # together break: a problem the file or the page has alone is
            # not this save's.
            known = (set(self._config_problems(on_disk or {}))
                     | set(self._config_problems(page_view)))
            clashes = [problem for problem in self._config_problems(cfg)
                       if problem not in known]
            if clashes:
                changed = ", ".join(dotted(path) for path in kept_outside[:8])
                QMessageBox.warning(
                    self,
                    "Settings and config.yaml disagree",
                    "config.yaml was changed outside this page since it loaded "
                    f"({changed}), and with your edits here it would not pass:\n\n"
                    + "\n".join(f"  - {problem}" for problem in clashes)
                    + "\n\nNothing was saved. Change the settings here so they "
                    "fit with the file, or Reset to see the file as it is now.",
                )
                log.warning("Settings save refused: with config.yaml as changed "
                            "outside this page: %s", "; ".join(clashes))
                return False
        if "options" in cfg_edits and isinstance(cfg.get("options"), dict):
            # [OPTIONS] A target from the limits and a blank limit are absences.
            OptionsSettingsSection.finish(cfg["options"])

        # [RATIO-SOT] strategy.ratio_target_by_pair is PATCHED, not rebuilt.
        # This used to REPLACE the map with one derived from the 2-decimal
        # table -- rounding every value, adding entries for disabled pairs,
        # and reverting whatever the Wallet tab's Apply wrote since this page
        # loaded.  Merge only the rows the operator changed onto a FRESH read
        # of the file being saved over (the loaded snapshot when saving
        # anywhere else), so untouched entries stay exactly as they are on
        # disk and a removed or renamed pair takes its entry with it.
        snapshot_strategy = (self._clean_snapshot or {}).get("strategy") or {}
        if not isinstance(snapshot_strategy, dict):
            snapshot_strategy = {}
        disk = self._read_disk_strategy() if same_file else None
        base = disk if disk is not None else snapshot_strategy
        before = ratio_targets_from(base)
        ratio_rows = self._ratio_rows()
        merged_targets = merge_ratio_targets(
            before, ratio_rows, self._populated_ratio_pair_names
        )
        conflicts = describe_ratio_target_conflicts(before, ratio_rows)
        strategy_out = cfg.setdefault("strategy", {})
        if merged_targets or RATIO_TARGETS_KEY in base:
            strategy_out[RATIO_TARGETS_KEY] = merged_targets
        else:
            strategy_out.pop(RATIO_TARGETS_KEY, None)
        # [RATIO-SOT] The rest of the Wallet tab Apply's write set.  It writes
        # these together with the map and this page has no widget for any of
        # them, so the file is their source of truth too: taking them from
        # the snapshot would keep a fresh Apply's map while reverting its
        # allocations and bands -- a mix nobody ever chose.
        if disk is not None:
            for key in WALLET_OWNED_STRATEGY_KEYS:
                if key in disk:
                    strategy_out[key] = copy.deepcopy(disk[key])
                else:
                    strategy_out.pop(key, None)

        # [S74] engine.shutdown_offers is PATCHED the same way.  The section
        # is taken from a fresh read of the file being saved over (the loaded
        # snapshot when saving anywhere else, or when the file cannot be
        # read), and the one key is written only if the operator changed the
        # dropdown -- so an untouched page never adds the key, never reverts a
        # value edited on disk since it loaded, and never drops another key
        # from the section.
        snapshot_engine = (self._clean_snapshot or {}).get(
            stop_offers.CONFIG_SECTION)
        disk_engine = self._read_disk_section(
            stop_offers.CONFIG_SECTION) if same_file else None
        selected_policy = stop_offers.POLICIES[
            max(0, self._shutdown_offers.currentIndex())]
        engine_out = stop_offers.merge_shutdown_offers(
            disk_engine if disk_engine is not None else snapshot_engine,
            selected=selected_policy,
            populated=self._populated_shutdown_offers,
        )
        if engine_out is not None:
            cfg[stop_offers.CONFIG_SECTION] = engine_out
        else:
            cfg.pop(stop_offers.CONFIG_SECTION, None)

        # The deep-merge preserves unmanaged keys from the on-disk snapshot,
        # which is exactly wrong for keys the ENGINE refuses to start on: a
        # legacy risk.max_drawdown_pct loaded from a pre-rename (or
        # previously poisoned) file would be resurrected into every save.
        # Purge it unconditionally -- max_drawdown_frac carries the value.
        if isinstance(cfg.get("risk"), dict):
            cfg["risk"].pop("max_drawdown_pct", None)

        resolved = Path(dest).expanduser().resolve()
        try:
            # Ensure parent directory exists.
            resolved.parent.mkdir(parents=True, exist_ok=True)
            section = getattr(self, "_options_section", None)
            split_and_save(
                resolved,
                cfg,
                edited=section.edited_secrets() if section is not None else frozenset(),
            )
        except OSError as exc:
            QMessageBox.critical(
                self,
                "Save Error",
                f"Failed to write {resolved}:\n\n{exc}",
            )
            return False

        # [RATIO-SOT] The audit trail: every change this save made to the
        # engine's targets, and every edit that replaced a value changed on
        # disk after this page loaded (the edit wins; nothing goes silently).
        for line in describe_ratio_target_changes(before, merged_targets):
            log.info("Settings save: strategy.ratio_target_by_pair %s", line)
        for line in conflicts:
            log.warning(
                "Settings save: strategy.ratio_target_by_pair %s", line
            )

        # Persist GUI-only appearance settings separately, and apply them.
        self._save_appearance_settings()
        self.appearance_saved.emit(self.appearance_prefs())

        # Update state.  Stash the merged dict (what actually hit disk)
        # so subsequent saves keep preserving unmanaged keys.
        self._config_path = str(resolved)
        self._clean_snapshot = copy.deepcopy(cfg)
        # [WARP-GUI] The rebalance block just written is the new baseline:
        # unticking Auto top-up on a later save must see THIS block, or it
        # would write nothing and the deep merge would keep the band on.
        saved_warp = cfg.get("warp") if isinstance(cfg, dict) else None
        self._warp_section_present = isinstance(saved_warp, dict)
        saved_reb = (saved_warp or {}).get("rebalance") if isinstance(
            saved_warp, dict) else None
        self._loaded_rebalance = (copy.deepcopy(saved_reb)
                                  if isinstance(saved_reb, dict) else None)
        # [RATIO-SOT] Show what hit disk, and make it the baseline, so a later
        # save cannot re-apply this save's edits over a newer on-disk value.
        self._rebase_ratio_cells(merged_targets)
        self._rebase_shutdown_offers(engine_out)
        # [review] The Options tab tells its next edits from what this save wrote.
        options_section = getattr(self, "_options_section", None)
        if options_section is not None and options_section.wants_writing():
            options_section.rebase(cfg.get("options"))
        now = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        self._last_saved_time = now
        # [RELOAD] The truthful "does this reach the running engine?"
        # suffix is appended by MainWindow via note_reload_state() -- only
        # it knows which config the engine was launched with.
        self._last_saved_label.setText(f"Last saved: {now}")
        self._config_path_label.setText(f"Config: {resolved}")
        self._clear_dirty()
        self._disk_changed_under_edits = False
        if kept_outside and self.reload_from_disk():
            # [CONFIG-WATCH] The page still showed what it had read where the
            # file changed beside it: it shows the file as saved now.
            self._last_saved_label.setText(
                f"Last saved: {now} (kept {len(kept_outside)} change(s) made "
                "to config.yaml outside this page)"
            )
        else:
            if kept_outside:
                # [review #267] The file as saved would not show here: the page
                # goes on showing what it showed, and its snapshot says so, so
                # the next save tells the outside changes from it again instead
                # of writing the page's values over them.
                for path in kept_outside:
                    value = get_at(page_view, path)
                    if value is MISSING:
                        del_at(self._clean_snapshot, path)
                    else:
                        set_at(self._clean_snapshot, path, copy.deepcopy(value))
            self._form_baseline = self._form_for_diff()

        self.config_saved.emit(str(resolved))
        log.info("Settings saved to %s", resolved)
        return True

    def note_restart_required(self, items: list[str]) -> None:
        """[LIVECFG] Show (or clear) the settings that wait for a restart.

        *items* are the engine's own names for the saved settings it could not
        adopt live (cpp/include/xop/config_live_apply.hpp). Empty hides the
        row: everything saved is live.
        """
        self._restart_items = list(items)
        if items:
            text = ("Saved, but the running engine applies these only after a "
                    "restart: " + ", ".join(items))
            if "database.path" in items:
                # This window has the old database open too.
                text += (". The new database.path also needs the GUI closed "
                         "and reopened.")
            self._restart_label.setText(text)
        else:
            self._restart_label.setText("")
        self._restart_label.setVisible(bool(items))
        self._restart_btn.setVisible(bool(items))

    def restart_required_items(self) -> list[str]:
        """[LIVECFG] The settings the restart row currently lists."""
        return list(getattr(self, "_restart_items", []))

    def appearance_prefs(self) -> dict[str, Any]:
        """[LIVECFG] The Appearance preferences MainWindow applies live."""
        return {
            "chart_interval_s": int(self._chart_interval.value()),
            "show_grid": bool(self._show_grid.isChecked()),
        }

    def note_reload_state(self, text: str) -> None:
        """[RELOAD] Append MainWindow's verdict on what the save reached.

        The label alone cannot know whether a live engine runs this config
        file; claiming "applies live" unconditionally is how an operator
        ends up watching a disabled pair keep quoting (2026-08-25).
        """
        self._last_saved_label.setText(
            f"Last saved: {self._last_saved_time} -- {text}")

    # ===================================================================
    # Button slots
    # ===================================================================

    def _on_save_clicked(self) -> None:
        """Handle the Save button click."""
        self.save_config()

    def _on_load_clicked(self) -> None:
        """Open a file dialog to load an existing configuration file.

        Prompts the user to confirm discarding unsaved edits when the
        settings panel has pending (dirty) changes.
        """
        if self._dirty:
            reply = QMessageBox.question(
                self,
                "Load Configuration",
                "You have unsaved changes. Discard them and load a new file?",
                QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
            )
            if reply != QMessageBox.StandardButton.Yes:
                return

        start_dir = (
            str(Path(self._config_path).parent)
            if self._config_path
            else str(Path.cwd())
        )
        path, _ = QFileDialog.getOpenFileName(
            self,
            "Open Configuration File",
            start_dir,
            "YAML Files (*.yaml *.yml);;All Files (*)",
        )
        if path:
            self.load_config(path)

    def _on_reset_clicked(self) -> None:
        """Discard unsaved changes and restore the last-saved snapshot."""
        if not self._clean_snapshot:
            return
        reply = QMessageBox.question(
            self,
            "Reset Settings",
            "Discard all unsaved changes and revert to last saved values?",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
        )
        if reply == QMessageBox.StandardButton.Yes:
            # [CONFIG-WATCH] The file changed beside this page's edits: what
            # is saved is the file now, not what the page read.
            if self._disk_changed_under_edits and self.reload_from_disk():
                return
            self._populate_from_dict(self._clean_snapshot)
            self._clear_dirty()

    def _on_apply_clicked(self) -> None:
        """Save config and emit config_changed so the engine reloads."""
        if self.save_config():
            # Re-emit with the freshly saved dict so listeners reload (api_key redacted).
            self.config_changed.emit(self._redacted_config_for_signal())

    # ===================================================================
    # Mode change handler
    # ===================================================================

    def _on_mode_changed(self, index: int) -> None:
        """Enable/disable full-node fields based on the selected mode.

        In ``wallet_only`` mode the full-node group box is disabled since
        no full-node connection is required.  In ``auto`` and ``full_node``
        modes it remains enabled.
        """
        mode = self._chia_mode.currentText()
        full_node_needed = mode != "wallet_only"
        self._fn_group.setEnabled(full_node_needed)
        self._mark_dirty(0)  # Connection tab = index 0

    # ===================================================================
    # Connection test stubs
    # ===================================================================

    def _test_connection(self, target: str) -> None:
        """Attempt a connection test against the specified target.

        This is a UI stub that sets the result label.  The actual
        RPC call will be wired through ``gui.services`` once the
        async infrastructure is in place.

        Parameters
        ----------
        target : str
            Either ``"full_node"`` or ``"wallet"``.
        """
        if target == "full_node":
            label = self._fn_test_result
            host = self._fn_host.text()
            port = self._fn_port.value()
        else:
            label = self._wl_test_result
            host = self._wl_host.text()
            port = self._wl_port.value()

        if not host.strip():
            label.setText("Host is empty")
            label.setStyleSheet(f"color: {_C.LOSS_RED};")
            return

        # TODO: Perform async RPC health-check via gui.services.
        label.setText(f"Connecting to {host}:{port}...")
        label.setStyleSheet(f"color: {_C.WARNING_YELLOW};")
        log.info("Connection test requested: %s -> %s:%d", target, host, port)

    # ===================================================================
    # Wallet Link: detect + connection test
    # ===================================================================

    def _wallet_link_widgets(self, target: str) -> dict[str, Any]:
        """The host/port/cert/key widgets and result label for *target*."""
        if target == "sage":
            return {
                "host": self._sage_host, "port": self._sage_port,
                "cert": self._sage_cert, "key": self._sage_key,
                "button": self._sage_test_btn,
                "label": self._sage_test_result,
                "default_host": "127.0.0.1",
            }
        return {
            "host": self._wl_host, "port": self._wl_port,
            "cert": self._wl_cert, "key": self._wl_key,
            "button": self._wl_test_btn,
            "label": self._wl_test_result,
            "default_host": "localhost",
        }

    def _set_link_status(self, label: QLabel, text: str, tone: str) -> None:
        colour = {
            "ok": _C.PROFIT_GREEN, "busy": _C.WARNING_YELLOW,
        }.get(tone, _C.LOSS_RED)
        label.setText(text)
        label.setStyleSheet(f"color: {colour};")

    def _on_wallet_link_detect(self, target: str) -> None:
        """Fill *target*'s fields from what is installed on this computer.

        Only runs when the operator clicks Detect, and only overwrites the
        fields it actually found, so a hand-set path is never blanked.
        The page is marked dirty through the normal widget signals; nothing
        is written until Save.
        """
        from gui.services import wallet_link  # noqa: WPS433

        w = self._wallet_link_widgets(target)
        if target == "sage":
            found = wallet_link.detect_sage()
            if not found.get("found"):
                where = ", ".join(
                    p.as_posix() for p in wallet_link.sage_data_dirs()
                )
                self._set_link_status(
                    w["label"], f"Sage not found (looked in {where}).", "err"
                )
                return
        else:
            found = wallet_link.detect_chia_wallet()
            if not found.get("found"):
                self._set_link_status(
                    w["label"],
                    "Chia wallet certificates not found (looked in "
                    "CHIA_ROOT and ~/.chia/mainnet).",
                    "err",
                )
                return

        if not w["host"].text().strip():
            w["host"].setText(w["default_host"])
        w["port"].setValue(int(found["port"]))
        if found.get("cert_path"):
            w["cert"].setText(found["cert_path"])
        if found.get("key_path"):
            w["key"].setText(found["key_path"])

        if target == "sage":
            msg = f"Found Sage in {found['data_dir']}."
            if found.get("rpc_enabled") is False:
                msg += (" Its RPC server is turned off: turn it on in "
                        "Sage's settings, then Test Connection.")
                self._set_link_status(w["label"], msg, "busy")
                return
        else:
            fp = found.get("fingerprint")
            if fp and self._wl_fingerprint.value() == 0:
                self._wl_fingerprint.setValue(float(fp))
            msg = f"Found Chia in {found['root']}."
        self._set_link_status(w["label"], msg + " Save to keep it.", "ok")

    def _wallet_probe_params(self, target: str) -> dict[str, Any]:
        """Keyword arguments for *target*'s probe, from the page as it stands."""
        w = self._wallet_link_widgets(target)
        params: dict[str, Any] = {
            "host": w["host"].text().strip() or w["default_host"],
            "port": w["port"].value(),
            "cert_path": w["cert"].text().strip(),
            "key_path": w["key"].text().strip(),
        }
        if target == "chia":
            # verify_ssl / ca_cert_path have no widget; they ride the loaded
            # snapshot, and the probe must check the server the same way the
            # engine will.
            chia = (self._clean_snapshot or {}).get("chia") or {}
            # The engine verifies unless verify_ssl is explicitly false
            # (config.hpp: verify_ssl{true}; omitted or null keeps it).
            verify_ssl = chia.get("verify_ssl")
            params["verify_ssl"] = True if verify_ssl is None else bool(verify_ssl)
            params["ca_cert_path"] = str(chia.get("ca_cert_path") or "")
        return params

    def _start_wallet_probe(self, target: str) -> None:
        """Run a read-only connection test for *target* on a worker thread."""
        if target in self._probe_threads:
            return
        w = self._wallet_link_widgets(target)
        params = self._wallet_probe_params(target)
        self._set_link_status(
            w["label"], f"Connecting to {params['host']}:{params['port']}...",
            "busy",
        )
        w["button"].setEnabled(False)
        log.info("Wallet link test requested: %s -> %s:%d",
                 target, params["host"], params["port"])

        thread = QThread(self)
        worker = _WalletProbeWorker(target, params)
        worker.moveToThread(thread)
        thread.started.connect(worker.run)
        worker.done.connect(self._on_wallet_probe_done)
        worker.done.connect(thread.quit)
        thread.finished.connect(worker.deleteLater)
        thread.finished.connect(thread.deleteLater)
        thread.finished.connect(
            lambda t=target: self._probe_threads.pop(t, None)
        )
        # Hold a Python reference until the result arrives.
        self._probe_workers[target] = worker
        self._probe_threads[target] = thread
        thread.start()

    @Slot(str, bool, str)
    def _on_wallet_probe_done(self, target: str, ok: bool, summary: str) -> None:
        w = self._wallet_link_widgets(target)
        w["button"].setEnabled(True)
        self._set_link_status(w["label"], summary, "ok" if ok else "err")
        self._probe_workers.pop(target, None)

    # ===================================================================
    # Telegram test stub
    # ===================================================================

    def _on_test_telegram(self) -> None:
        """Send a test message through the Telegram bot API.

        This is a UI stub.  The actual HTTP request will be performed
        asynchronously via ``gui.services`` once wired.
        """
        token = self._tg_token.text().strip()
        chat_id = self._tg_chat_id.text().strip()
        if not token or not chat_id:
            QMessageBox.information(
                self,
                "Telegram Test",
                "Both Bot Token and Chat ID are required.",
            )
            return
        # TODO: Async HTTP POST to Telegram sendMessage.
        QMessageBox.information(
            self,
            "Telegram Test",
            "Test alert queued.  (Async send not yet wired.)",
        )
        log.info("Telegram test alert requested for chat %s", chat_id)

    # ===================================================================
    # YAML editor actions
    # ===================================================================

    def _on_validate_yaml(self) -> None:
        """Parse the raw YAML editor content and report errors."""
        text = self._yaml_editor.toPlainText()
        if not text.strip():
            self._yaml_status_label.setText("Editor is empty.")
            self._yaml_status_label.setStyleSheet(
                f"color: {_C.WARNING_YELLOW}; font-size: 9pt;"
            )
            return
        try:
            yaml.safe_load(text)
            self._yaml_status_label.setText("Valid YAML.")
            self._yaml_status_label.setStyleSheet(
                f"color: {_C.PROFIT_GREEN}; font-size: 9pt;"
            )
        except yaml.YAMLError as exc:
            self._yaml_status_label.setText(f"Error: {exc}")
            self._yaml_status_label.setStyleSheet(
                f"color: {_C.LOSS_RED}; font-size: 9pt;"
            )

    def _on_load_from_editor(self) -> None:
        """Parse the YAML editor and push values into all widgets."""
        text = self._yaml_editor.toPlainText()
        if not text.strip():
            QMessageBox.information(
                self, "Load from Editor", "The editor is empty."
            )
            return
        try:
            parsed: dict[str, Any] = yaml.safe_load(text) or {}
        except yaml.YAMLError as exc:
            QMessageBox.critical(
                self,
                "YAML Parse Error",
                f"Cannot load from editor:\n\n{exc}",
            )
            return

        if not isinstance(parsed, dict):
            QMessageBox.warning(
                self,
                "Invalid Structure",
                "Top-level YAML must be a mapping (dict), not a list or scalar.",
            )
            return

        reply = QMessageBox.question(
            self,
            "Load from Editor",
            "Replace all field values with the YAML in the editor?",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
        )
        if reply == QMessageBox.StandardButton.Yes:
            # [RATIO-SOT] The loaded snapshot is the ratio baseline: a target
            # the editor changed is saved exactly even when it renders like
            # the old value, and a pair deleted in the editor loses its entry.
            self._populate_from_dict(
                parsed, ratio_baseline_cfg=self._clean_snapshot
            )
            # Mark all tabs dirty since we cannot diff selectively.
            for idx in self._tab_titles:
                self._mark_dirty(idx)
