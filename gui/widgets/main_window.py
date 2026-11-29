"""Main application window for XOPTrader -- CHIA DEX Market Maker.

Assembles the menu bar, toolbar, sidebar, stacked content area,
bottom tab panel, and status bar into a cohesive dark-themed layout
with CHIA green accents.

Compliant with:
    - ISO/IEC 27001:2022  (no credential storage in UI layer)
    - ISO/IEC 5055       (bounded timers, no resource leaks)
    - ISO/IEC 25000      (keyboard shortcuts, geometry persistence)
"""

from __future__ import annotations

import logging
import time
from collections import deque
from datetime import datetime
from typing import Any, Final, Optional

from PySide6.QtCore import QSettings, QSize, Qt, QTimer
from PySide6.QtGui import QAction, QCloseEvent, QKeySequence
from PySide6.QtWidgets import (
    QFileDialog,
    QHBoxLayout,
    QLabel,
    QMainWindow,
    QMenuBar,
    QMessageBox,
    QPushButton,
    QScrollArea,
    QSizePolicy,
    QSplitter,
    QStackedWidget,
    QTabWidget,
    QToolBar,
    QVBoxLayout,
    QWidget,
)

# -- Local widgets ----------------------------------------------------------
from gui import stop_offers
from gui.services.venue_control import SwitchInputs
from gui.widgets.sidebar import Sidebar
from gui.widgets.status_bar import StatusBar
from gui.widgets.venue_switch import OptionsSwitch, VenueSwitch

# -- Placeholder imports for widgets that will be created later -------------
# Each of these will live in gui/widgets/<name>.py once implemented.
# Import guards let the window load even if the files are not yet present.
try:
    from gui.widgets.dashboard import (
        _ACTIVITY_FEED_MAX,
        DashboardWidget,
    )
except ImportError:
    DashboardWidget = None  # type: ignore[assignment,misc]
    _ACTIVITY_FEED_MAX = 20  # widget unavailable; keep the module importable

try:
    from gui.widgets.chart import ChartWidget
except ImportError:
    ChartWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.order_panel import OrderPanel
except ImportError:
    OrderPanel = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.settings import SettingsWidget
except ImportError:
    SettingsWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.order_book import OrderBookWidget
except ImportError:
    OrderBookWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.trade_log import TradeLogWidget
except ImportError:
    TradeLogWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.bot_log import BotLogWidget
except ImportError:
    BotLogWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.market_analysis import MarketAnalysisWidget
except ImportError:
    MarketAnalysisWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.wallet_balances import WalletBalancesWidget
except ImportError:
    WalletBalancesWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.reports import ReportsWidget
except ImportError:
    ReportsWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.warp import WarpWidget
except ImportError:
    WarpWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.base_wallet import BaseWalletWidget
except ImportError:
    BaseWalletWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.permuto import PermutoWidget
except ImportError:
    PermutoWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.options import OptionsWidget
except ImportError:
    OptionsWidget = None  # type: ignore[assignment,misc]

try:
    from gui.widgets.circuit import CircuitWidget
except ImportError:
    CircuitWidget = None  # type: ignore[assignment,misc]

# ---------------------------------------------------------------------------
# Theme constants -- sourced from the canonical CHIA palette singleton.
# ---------------------------------------------------------------------------
from gui.theme import COLORS as _C
from gui.utils import (
    MOJOS_PER_XCH,
    format_price,
    mojos_per_unit_for_pair,
    mojos_to_xch,
    mojos_to_xch_float,
)

#: Rows converted for the dashboard's RECENT ACTIVITY feed.  Taken from the
#: widget's own cap rather than restated: a separate 25 here meant five rows
#: were built and then deterministically discarded by update_trades(), and
#: the documented count did not match what the panel rendered.
_ACTIVITY_FEED_ROWS: Final[int] = _ACTIVITY_FEED_MAX

PRIMARY_GREEN: Final[str] = _C.PRIMARY_GREEN
LIGHT_GREEN: Final[str] = _C.LIGHT_GREEN
DARK_BG: Final[str] = _C.DARK_BG
PANEL_BG: Final[str] = _C.PANEL_BG
ELEVATED_BG: Final[str] = _C.ELEVATED_BG
BORDER: Final[str] = _C.BORDER
TEXT_PRIMARY: Final[str] = _C.TEXT_PRIMARY
TEXT_SECONDARY: Final[str] = _C.TEXT_SECONDARY
PROFIT_GREEN: Final[str] = _C.PROFIT_GREEN
LOSS_RED: Final[str] = _C.LOSS_RED

# Module-level logger (ISO/IEC 5055 -- observable error handling)
_log = logging.getLogger(__name__)

# QSettings keys
_ORG_NAME: Final[str] = "XOPTrader"
_APP_NAME: Final[str] = "XOPTrader-GUI"
_KEY_GEOMETRY: Final[str] = "mainwindow/geometry"
_KEY_STATE: Final[str] = "mainwindow/state"
_KEY_SPLITTER: Final[str] = "mainwindow/splitter"

# Timer intervals (milliseconds)
_STATUS_INTERVAL_MS: Final[int] = 1_000
_METRICS_INTERVAL_MS: Final[int] = 5_000

# Default window dimensions
_DEFAULT_WIDTH: Final[int] = 1400
_DEFAULT_HEIGHT: Final[int] = 900

# Stacked-widget page indices — must match the order widgets are added in
# _build_central_area().
_PAGE_DASHBOARD: Final[int] = 0
_PAGE_CHARTS: Final[int] = 1
_PAGE_ORDERS: Final[int] = 2
_PAGE_ORDER_BOOK: Final[int] = 3
_PAGE_ANALYSIS: Final[int] = 4
_PAGE_WALLET: Final[int] = 5
_PAGE_REPORTS: Final[int] = 6
_PAGE_WARP: Final[int] = 7
_PAGE_BASE_WALLET: Final[int] = 8
_PAGE_PERMUTO: Final[int] = 9
_PAGE_OPTIONS: Final[int] = 10
_PAGE_CIRCUIT: Final[int] = 11
_PAGE_SETTINGS: Final[int] = 12


def _fmt_usd(value: float) -> str:
    """Format a USD amount with an explicit sign for positive values."""
    sign = "+" if value > 0 else ""
    return f"{sign}${value:,.2f}"


def _placeholder_widget(label: str) -> QWidget:
    """Create a simple centred-label placeholder for unimplemented pages.

    Parameters
    ----------
    label : str
        Text to display inside the placeholder.

    Returns
    -------
    QWidget
        Styled placeholder widget.
    """
    widget = QWidget()
    layout = QVBoxLayout(widget)
    lbl = QLabel(label)
    lbl.setAlignment(Qt.AlignmentFlag.AlignCenter)
    lbl.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 16px;")
    layout.addWidget(lbl)
    return widget


def _pnl_usd_sort_key(pnl_quote: float, quote_symbol: str,
                      xch_usd: float) -> Optional[float]:
    """P&L converted to USD for SORTING, or None when the rate is unknown.

    wUSDC.b/wUSDC are $1 by construction; XCH uses the live rate when one
    exists.  Everything else returns None rather than a guess -- an unknown
    sorts to the bottom, it does not masquerade as a small number.
    """
    symbol = (quote_symbol or "").strip().upper()
    if symbol in ("WUSDC.B", "WUSDC"):
        return pnl_quote
    if symbol == "XCH" and xch_usd > 0:
        return pnl_quote * xch_usd
    return None


def activity_event(trade: dict) -> Optional[dict]:
    """One activity-feed event from a ``trade_log`` row, or None if unusable.

    Amounts go through the same helpers the Trade Log uses rather than being
    re-derived: ``price_mojos`` is scaled by 10^12 for EVERY pair, while
    ``size_mojos`` uses the pair's own base units, and duplicating that rule
    is how two views of one fill drift apart.

    Returns None for a row that cannot be rendered; one malformed row must
    not empty the whole feed.
    """
    pair = str(trade.get("pair_name", "") or "")
    side = str(trade.get("side", "") or "").lower()
    try:
        price = format_price(int(trade.get("price_mojos", 0) or 0), pair)
        size = mojos_to_xch(
            int(trade.get("size_mojos", 0) or 0),
            mojos_per_unit=mojos_per_unit_for_pair(pair, "base"),
        )
    except (TypeError, ValueError, KeyError):
        return None
    stamp = str(trade.get("timestamp", "") or "")
    # trade_log stamps are UTC ISO ("2026-08-21T16:54:15.943Z").  Convert to
    # LOCAL time before display: every other clock on the dashboard is local,
    # and a bare "16:54:15" that is five hours off the status line reads as a
    # different (wrong) event time, not as a timezone.
    clock = stamp
    try:
        parsed = datetime.fromisoformat(stamp.replace("Z", "+00:00"))
        if parsed.tzinfo is not None:
            clock = parsed.astimezone().strftime("%H:%M:%S")
        elif len(stamp) >= 19:
            clock = stamp[11:19]      # naive stamp: display as recorded
    except ValueError:
        if len(stamp) >= 19:
            clock = stamp[11:19]
    return {
        "timestamp": clock,
        "icon": "▲" if side == "bid" else "▼",
        "message": f"{side.upper():4s} {size} @ {price}  {pair}",
    }


class MainWindow(QMainWindow):
    """Top-level application window for the XOPTrader GUI.

    Parameters
    ----------
    config_service : object | None
        Service providing configuration read/write (injected dependency).
    metrics_service : object | None
        Service providing live metrics from Prometheus (injected dependency).
    db_service : object | None
        Service providing trade / offer database access (injected dependency).
    parent : QWidget | None
        Parent widget.
    """

    def __init__(
        self,
        config_service: Optional[Any] = None,
        metrics_service: Optional[Any] = None,
        db_service: Optional[Any] = None,
        dry_run: bool = False,
        parent: Optional[QWidget] = None,
    ) -> None:
        super().__init__(parent)

        # -- Service references (used by child widgets / timers) ------------
        self.config_service = config_service
        self.metrics_service = metrics_service
        self.db_service = db_service
        self._bridge: Optional[Any] = None  # Set via set_bridge()
        # [CONFIG-WATCH] Notices config.yaml edited outside the app (set_bridge).
        self._config_watch: Any | None = None
        # [STOPDRAIN] True from a Cancel All click until the book is
        # verifiably flat; gates a re-arm from posting over unconfirmed
        # cancel spends.
        self._dexie_cancel_all_pending: bool = False
        # True only while an ON click was held behind that latch; the
        # convergence pass applies exactly one resume when it clears.
        self._dexie_resume_deferred: bool = False
        # [review #9] When OFF was last requested; the posting_ungated
        # check only speaks after a grace period so the engine has time to
        # consume pause.flag and republish its gates.
        import time as _time
        self._dexie_off_at: float = _time.monotonic()
        # Dashboard per-pair table inputs: our own book/fills from the DB,
        # plus the latest live snapshot to pair them with.
        self._pair_summary: dict = {}
        self._last_market_data: dict = {}
        self._last_xch_usd: float = 0.0
        # Whether the metrics scrape is currently live.  Gauge-derived
        # columns are withheld when it is not; wallet- and DB-derived ones
        # remain valid because they do not come through Prometheus.
        self._metrics_live: bool = True

        # -- Runtime state --------------------------------------------------
        self._connected: bool = False
        self._bot_running: bool = False
        self._bot_paused: bool = False
        # Per-venue INTENT, distinct from what is happening. The switch shows
        # the difference: intent ON plus a gate is BLOCKED, not ON.
        self._dexie_desired_on: bool = False
        self._dexie_intent_synced: bool = False
        # Startup requests from the Settings > Startup tab, applied ONCE
        # through the same gates as a click. dexie: adopt|on|off.
        from gui.widgets.settings import (
            load_circuit_enabled,
            load_permuto_enabled,
            load_startup_states,
        )
        # [CIRCUIT] The read-only Circuit page: built either way (it asks
        # nothing until it is on and open), shown in the sidebar only when on.
        self._circuit_enabled: bool = load_circuit_enabled()
        self._startup_dexie, self._startup_permuto = load_startup_states()
        # [PERMUTO MASTER SWITCH] Read ONCE, before anything Permuto-shaped
        # is built, because what it gates is construction: the toolbar
        # switch, the page, and the identity read each of those performs.
        # Everything downstream reads this attribute, never the store, so a
        # runtime flip cannot leave half the window on the old answer.
        self._permuto_enabled: bool = load_permuto_enabled()
        # Whether the REAL surfaces were built this session. A subsystem
        # switched off at startup has no switch and no page to bring back,
        # so re-enabling it is a restart -- and this is how the window knows
        # the difference between "hidden" and "never built".
        self._permuto_built: bool = self._permuto_enabled
        if not self._permuto_enabled:
            # A stored "Permuto: On at startup" must not survive the master
            # switch. Belt to the guard in _apply_permuto_startup_state.
            self._startup_permuto = "off"
        # [STARTINTENT v0.10.11] The slider claims INTENT, and a stored
        # "start with dexie on" IS the operator's intent -- so it paints ON
        # from the first tick while the chip explains the engine is still
        # starting. The actual arming still happens at gate-publish time
        # through may_turn_on, exactly as before; adoption overwrites this
        # seed from reality immediately before that application runs.
        if self._startup_dexie == "on":
            self._dexie_desired_on = True
        # The engine's "Analyzing" phase clears _bot_running, and a stored
        # ON request has a launch in flight before the process even exists;
        # _gather_dexie turns both into a "starting" gate instead of the
        # false "the engine is not running". The window is BOUNDED so an
        # engine that never comes up stops claiming boot progress.
        self._engine_analyzing: bool = False
        self._gui_started_at: float = _time.monotonic()
        self._startup_permuto_applied: bool = False
        self._permuto_desired_on: bool = False
        # Set when a QuoteRunner is owned by this window. Until then the
        # Permuto switch refuses to turn on -- see _gather_permuto.
        self._permuto_runner = None
        self._permuto_book_is_empty: bool = True
        # [review] Whether anything has actually LOOKED at the venue's book
        # this process. False until a session reports it, because Permuto
        # orders rest remotely and survive a crash, a kill, a power loss or a
        # failed cancel -- so "no runner" means unknown, not empty.
        self._permuto_book_confirmed_empty: bool = False
        # Latched from the last tick: True while the loop cannot trade.
        self._permuto_last_blocked: bool = False
        #: The last tick's action, for the gate's operator-facing reason.
        self._permuto_last_action: str = ""
        # True when the current Paused status is owned by the GUI flag (the
        # pause Resume can clear), False when a risk breaker holds it.
        self._gui_pause_owns_it: bool = True
        self._dry_run: bool = dry_run
        self._start_time: float = time.monotonic()
        self._last_engine_start_failure: str = ""
        # [LIVECFG] (monotonic time, restart list) of the last Settings
        # restart, until a startup failure restores the list; else None.
        self._restart_items_awaiting_start: Optional[tuple[float, list[str]]] = None
        self._chart_last_block_by_pair: dict[str, int] = {}
        self._chart_volume_by_pair_block: dict[tuple[str, int], tuple[float, float]] = {}
        self._chart_seen_trade_keys: set[tuple] = set()
        self._chart_seen_trade_fifo: deque[tuple] = deque(maxlen=10_000)
        # [PNL-DISPLAY 2026-08-02] Latest restart-proof P&L figures derived
        # from trade_log by DatabaseService (lifetime + trailing 24h).
        # Empty until the first pnl_display_loaded signal arrives.
        self._pnl_display: dict[str, Any] = {}

        # -- Child widget references (populated in _build_central_area) -----
        self._dashboard: Optional[QWidget] = None
        self._chart: Optional[QWidget] = None
        self._order_panel: Optional[QWidget] = None
        self._order_book: Optional[QWidget] = None
        self._market_analysis: Optional[QWidget] = None
        self._wallet_balances: Optional[QWidget] = None
        self._reports: Optional[QWidget] = None
        self._settings_widget: Optional[QWidget] = None
        self._trade_log: Optional[QWidget] = None
        self._bot_log: Optional[QWidget] = None
        self._tab_order_panel: Optional[QWidget] = None
        self._warp_widget: Optional[QWidget] = None
        self._base_wallet_widget: Optional[QWidget] = None
        # [WARP-GUI] Whether the Base hot wallet was below its gas reserve at
        # the last snapshot: the low-gas alert fires on the crossing, once.
        self._warp_low_gas: bool = False
        # Declared like every other page. Both were previously assigned only
        # inside their builders, which is why closeEvent and
        # _make_permuto_live read them directly while other call sites went
        # through getattr -- and why a window that never built them raised
        # AttributeError rather than reading None.
        self._permuto_widget: Optional[QWidget] = None
        self._permuto_switch: Optional[QWidget] = None
        # [OPTIONS] The options book's toolbar switch (built in _build_toolbar).
        self._options_switch: QWidget | None = None
        self._options_switch_action = None

        # -- Settings persistence -------------------------------------------
        self._settings = QSettings(_ORG_NAME, _APP_NAME)

        # -- Build the full UI hierarchy ------------------------------------
        self.setWindowTitle("XOPTrader \u2014 CHIA DEX Market Maker")
        self.resize(_DEFAULT_WIDTH, _DEFAULT_HEIGHT)

        self._build_menu_bar()
        self._build_toolbar()
        self._build_central_area()
        self._build_status_bar()
        # NOTE: Global stylesheet is applied by gui/app.py via theme.py.
        # Duplicate stylesheet was removed to avoid conflicts (font-family
        # order, scrollbar width).
        self._setup_keyboard_shortcuts()
        self._setup_timers()

        # Restore persisted geometry & splitter state
        self._restore_state()

    # ===================================================================== #
    #  Bridge / service wiring                                               #
    # ===================================================================== #

    def set_bridge(self, bridge: Any) -> None:
        """Inject the EngineBridge and wire all service signals to widgets.

        Parameters
        ----------
        bridge : EngineBridge
            Unified service facade owning config, metrics, and database
            services.
        """
        self._bridge = bridge
        # [review #8] Re-adopt a cancel-all latch persisted by a previous
        # GUI process: the confirm window outlives us.
        if (not self._dexie_cancel_all_pending
                and hasattr(bridge, "cancel_all_pending")):
            try:
                self._dexie_cancel_all_pending = bool(
                    bridge.cancel_all_pending())
                for panel in (self._order_panel, self._tab_order_panel):
                    target = self._unwrap(panel)
                    if target is not None and hasattr(target, "set_cancel_all_pending"):
                        target.set_cancel_all_pending(self._dexie_cancel_all_pending)
            except Exception:  # noqa: BLE001
                pass
        self.config_service = bridge.config_service
        self.metrics_service = bridge.metrics_service
        # [startup state] Permuto's request does not depend on the engine,
        # only on the page and identity existing -- a short defer covers
        # construction ordering. Dexie's request is applied in the intent
        # sync instead, where the gates are real.
        if self._permuto_enabled:
            QTimer.singleShot(1500, self._apply_permuto_startup_state)
        # [OPTIONS] The options page reads config.yaml (with secrets.yaml over
        # it) from the path the bridge loaded, and takes up its remembered mode.
        from pathlib import Path

        options_page = self._unwrap(getattr(self, "_options_widget", None))
        config_path = getattr(bridge.config_service, "path", None)
        if options_page is not None and hasattr(options_page, "attach") and config_path:
            try:
                options_page.attach(Path(config_path))
            except Exception:  # noqa: BLE001 - the page says why; the app goes on
                _log.exception("[Options] page could not attach")
        # [PEGSUSPEND] Wire the Depeg tab's live peg panel to the metrics
        # service and the re-enable channel.
        settings_widget = self._unwrap(self._settings_widget)
        if settings_widget is not None and hasattr(
                settings_widget, "set_peg_services"):
            settings_widget.set_peg_services(
                bridge.metrics_service.peg_statuses,
                bridge.reenable_peg,
            )
        self.db_service = bridge.database_service

        # -- Bridge-level signals ------------------------------------------
        bridge.data_updated.connect(self._on_bridge_data)
        bridge.bot_status_changed.connect(self._on_bot_status_changed)
        bridge.error.connect(self._on_bridge_error)
        if hasattr(bridge, "engine_start_failed"):
            bridge.engine_start_failed.connect(self._on_engine_start_failed)

        # -- Database -> widget signals ------------------------------------
        db = bridge.database_service
        if self._order_panel is not None and hasattr(db, "offers_loaded"):
            db.offers_loaded.connect(self._order_panel.update_offers)
        if self._tab_order_panel is not None and hasattr(db, "offers_loaded"):
            db.offers_loaded.connect(self._tab_order_panel.update_offers)
        # [ORDERS-PERF] The Orders panel pushes its pair/status filters down
        # into SQL so the worker thread does the filtering and only a capped
        # slice ever reaches the GUI thread; whole-table counts for its
        # summary bar come from a separate aggregate query.
        for _panel in (self._order_panel, self._tab_order_panel):
            if _panel is None:
                continue
            if hasattr(_panel, "offers_query_requested") and hasattr(db, "query_offers"):
                _panel.offers_query_requested.connect(db.query_offers)
            if hasattr(_panel, "update_offer_summary") and hasattr(
                db, "offer_summary_loaded"
            ):
                db.offer_summary_loaded.connect(_panel.update_offer_summary)
        if self._trade_log is not None and hasattr(db, "trades_loaded"):
            db.trades_loaded.connect(self._trade_log.load_trades)
        if self._chart is not None and hasattr(db, "trades_loaded"):
            db.trades_loaded.connect(self._on_trades_for_chart)
        # The dashboard's RECENT ACTIVITY feed.  It was built but never
        # connected to anything, so it could not display a single row.
        if hasattr(db, "trades_loaded"):
            db.trades_loaded.connect(self._on_trades_for_activity)
        # Per-pair table: OUR resting book and OUR fills.
        if hasattr(db, "pair_summary_loaded"):
            db.pair_summary_loaded.connect(self._on_pair_summary)
        if hasattr(db, "query_pair_summary"):
            ttl_blocks = 0
            try:
                # [S70] Under ttl_cancel_mode: expire a quote rests until its
                # on-chain expiry, not the hard TTL; book_window_ttl_blocks
                # sizes the window from whichever is longer.
                from gui.services.database_service import book_window_ttl_blocks

                cfg = bridge.config_service.get_full_config() or {}
                ttl_blocks = book_window_ttl_blocks(cfg)
            except Exception:      # config not loaded yet; the default applies
                ttl_blocks = 0
            db.query_pair_summary(ttl_blocks)
        # [DEPLOYED 2026-08-04] Per-asset resting-offer amounts for the
        # Balances tab's Deployed % column and summary line.
        _wallet_widget = self._unwrap(self._wallet_balances)
        if (_wallet_widget is not None
                and hasattr(_wallet_widget, "update_deployed")
                and hasattr(db, "deployed_loaded")):
            db.deployed_loaded.connect(_wallet_widget.update_deployed)

        # [PNL-DISPLAY 2026-08-02] Restart-proof P&L: headline figures and
        # chart history are derived from the persistent DB, not from GUI
        # memory or the engine's since-boot gauges.
        if hasattr(db, "pnl_display_loaded"):
            db.pnl_display_loaded.connect(self._on_pnl_display)
        if hasattr(db, "pnl_history_loaded"):
            db.pnl_history_loaded.connect(self._on_pnl_history)

        # Kick off the initial offers query so the auto-refresh loop
        # has a set of parameters to re-issue on subsequent ticks.
        if hasattr(db, "query_offers"):
            db.query_offers()
        if hasattr(db, "query_offer_summary"):
            # Whole-table offer counts for the Orders panel summary bar
            # (its row payload is a capped, status-filtered slice).
            db.query_offer_summary()
        if hasattr(db, "query_trades"):
            # Seed trade auto-refresh so charts can build per-block
            # volume/fill overlays from existing DB snapshots.
            db.query_trades(limit=1000)
        if hasattr(db, "query_pnl_display"):
            # Headline P&L (lifetime + 24h), honouring any display reset
            # baseline the user persisted in Settings.
            db.query_pnl_display(self._read_pnl_baseline())
        if hasattr(db, "query_pnl_history"):
            # Rebuild the chart's P&L curve from the DB (90-day window)
            # so it survives GUI restarts.
            db.query_pnl_history(90)
        if hasattr(db, "query_deployed_capital"):
            # Seed the Balances tab's deployed-capital figures; the
            # auto-refresh loop re-issues this on every DB tick.
            db.query_deployed_capital()

        # -- Reports widget signal -----------------------------------------
        reports_widget = self._unwrap(self._reports)
        if reports_widget is not None and hasattr(db, "reports_loaded"):
            db.reports_loaded.connect(reports_widget.update_reports)

        # -- Order book data signals ---------------------------------------
        if self._order_book is not None:
            if hasattr(db, "offers_loaded"):
                db.offers_loaded.connect(self._on_offers_for_order_book)
            # Feed aggregated market data snapshots to the order book widget
            # on every bridge refresh tick.
            bridge.data_updated.connect(self._on_bridge_data_for_order_book)

        # -- Widget -> bridge command signals ------------------------------
        if self._order_panel is not None:
            self._order_panel.cancel_offer_requested.connect(bridge.cancel_offer)
            self._order_panel.cancel_all_requested.connect(
                self._on_dexie_cancel_all)
        if self._tab_order_panel is not None:
            self._tab_order_panel.cancel_offer_requested.connect(bridge.cancel_offer)
            # [R2 review] Through the latch owner, not straight to the
            # bridge: _on_dexie_cancel_all persists the marker and arms
            # the cancels_pending gate the engine now also enforces.
            self._tab_order_panel.cancel_all_requested.connect(
                self._on_dexie_cancel_all)
        if self._settings_widget is not None and hasattr(self._settings_widget, "config_saved"):
            self._settings_widget.config_saved.connect(bridge.update_config_path)
            # Connected AFTER update_config_path so it runs once the bridge
            # has switched: saving a config from Settings changes where the
            # advisory calculator must read, and a one-time snapshot taken at
            # set_bridge() would keep pointing at the previous file.
            self._settings_widget.config_saved.connect(
                lambda *_: self._push_sizing_paths()
            )
            # [RELOAD] Every successful Save nudges the running engine to
            # re-read the file, and the Settings label is told the TRUTH
            # about whether the save can reach it (same config? engine
            # running at all?). Guarded: an older bridge means saves stay
            # restart-only and the label says so.
            self._settings_widget.config_saved.connect(
                self._nudge_engine_config_reload
            )
            # [OPTIONS] A different config.yaml means a different options book:
            # the page stops the old one and follows the new file, without
            # taking up a remembered mode (only a launch does that).
            self._settings_widget.config_saved.connect(self._follow_options_config)
        # [LIVECFG] The engine's answer to that nudge, the one-click restart
        # for whatever it could not adopt, and the Appearance preferences.
        if hasattr(bridge, "config_reload_result"):
            bridge.config_reload_result.connect(self._on_config_reload_result)
        if hasattr(bridge, "engine_launched"):
            bridge.engine_launched.connect(self._on_engine_launched)
        settings_page = self._unwrap(self._settings_widget)
        if settings_page is not None:
            if hasattr(settings_page, "engine_restart_requested"):
                settings_page.engine_restart_requested.connect(
                    self._on_restart_engine_for_settings)
            if hasattr(settings_page, "appearance_saved"):
                settings_page.appearance_saved.connect(self._apply_appearance)
            if hasattr(settings_page, "appearance_prefs"):
                self._apply_appearance(settings_page.appearance_prefs())
        wallet_widget = self._unwrap(self._wallet_balances)
        if (wallet_widget is not None
            and hasattr(wallet_widget, "allocation_targets_applied")
            and hasattr(bridge, "apply_wallet_allocation_targets")):
            wallet_widget.allocation_targets_applied.connect(
                bridge.apply_wallet_allocation_targets
            )

        # -- Warp widget -> WarpService command signals --------------------
        # "Bridge now" and the per-job Retry/Sweep/Cancel context menu drive the
        # background bridge worker. Guarded so a build without the warp service
        # (or with the widget stubbed to None) simply skips the wiring.
        warp_widget = self._unwrap(self._warp_widget)
        warp_svc = getattr(bridge, "warp_service", None)
        if warp_widget is not None and warp_svc is not None:
            if hasattr(warp_widget, "bridge_now_requested"):
                warp_widget.bridge_now_requested.connect(warp_svc.request_bridge)
            if hasattr(warp_widget, "unwrap_requested"):
                warp_widget.unwrap_requested.connect(warp_svc.request_unwrap)
            if hasattr(warp_widget, "job_action_requested"):
                warp_widget.job_action_requested.connect(warp_svc.job_action)

        # -- Base Wallet widget -> WarpService wallet commands -------------
        # Create / confirm-backup / send / rotate run on the same warp worker
        # thread (the wallet is the bridge's hot wallet); guarded identically.
        base_wallet_widget = self._unwrap(self._base_wallet_widget)
        if base_wallet_widget is not None and warp_svc is not None:
            if hasattr(base_wallet_widget, "wallet_action_requested"):
                base_wallet_widget.wallet_action_requested.connect(
                    warp_svc.wallet_action
                )
            if (hasattr(base_wallet_widget, "present_key_backup")
                    and hasattr(warp_svc, "key_backup_ready")):
                warp_svc.key_backup_ready.connect(
                    base_wallet_widget.present_key_backup
                )

        # Auto-populate the settings panel from the bridge's config file so
        # users can edit credentials without touching the file system manually.
        settings = self._unwrap(self._settings_widget)
        if settings is not None and hasattr(settings, "pnl_baseline_changed"):
            # Re-query the DB-derived P&L display whenever the user resets
            # or clears the display baseline on the Settings page.
            settings.pnl_baseline_changed.connect(self._on_pnl_baseline_changed)
        # Unconditionally, BEFORE the Settings-widget branch below: the
        # wallet page needs these paths too, and SettingsWidget is a guarded
        # import.  Nesting this inside that branch meant a failed Settings
        # import silently left the calculator on its bundle-relative
        # defaults -- exactly the fault this change exists to remove.
        self._push_sizing_paths()

        if settings is not None and hasattr(settings, "load_config"):
            cfg_path = bridge.config_service.path
            if cfg_path.is_file():
                settings.load_config(str(cfg_path))
            else:
                # No config file loaded — guide the user to the Settings tab
                # so they can configure credentials before starting the engine.
                self._switch_page(_PAGE_SETTINGS)
                self._on_bridge_error(
                    "No configuration file found. "
                    "Please fill in your credentials here and click Save."
                )
        # [CONFIG-WATCH] config.yaml edited outside the app is taken up as a save.
        self._start_config_watch(bridge)

        # -- Dashboard context menu -> page switching ----------------------
        dashboard = self._unwrap(self._dashboard)
        if dashboard is not None:
            if hasattr(dashboard, "view_chart_requested"):
                dashboard.view_chart_requested.connect(self._on_view_chart)
            if hasattr(dashboard, "view_orders_requested"):
                dashboard.view_orders_requested.connect(self._on_view_orders)

        # -- Bot log error forwarding --------------------------------------
        bot_log = self._unwrap(self._bot_log)
        if bot_log is not None and hasattr(bot_log, "error_detected"):
            bot_log.error_detected.connect(self._on_bot_error)

    def _check_warp_low_gas(self, warp: Any) -> None:
        """[WARP-GUI 2026-10-24] Alert once when Base gas drops below reserve.

        The Warp and Base Wallet pages already show a banner, but only to
        someone looking at them. A bridge or unwrap that runs out of Base gas
        stalls mid-flight, so the crossing is also logged and shown in the
        status bar -- once per crossing, re-armed when the balance recovers.
        """
        try:
            from gui.widgets.warp import gas_state
        except Exception:  # noqa: BLE001 -- a stubbed warp page: no alert
            return
        kind, detail = gas_state(warp)
        if kind == "unknown":
            # An unreadable balance is not a recovery: keep the latch as it
            # is, or low -> RPC error -> low would alert twice.
            return
        if kind == "low" and not self._warp_low_gas:
            wei, floor = detail
            msg = (
                f"Low Base gas: the warp hot wallet has {wei / 1e18:.6f} ETH, "
                f"below the {floor / 1e18:.4f} ETH reserve. Bridges and unwraps "
                "need Base ETH -- top it up, or turn on Auto top-up in "
                "Settings -> Fees & Reserves."
            )
            _log.warning("%s", msg)
            try:
                self.statusBar().showMessage(msg, 20_000)
            except Exception:  # noqa: BLE001 -- headless/teardown
                pass
        self._warp_low_gas = kind == "low"

    def _on_bridge_data(self, data: dict) -> None:
        """Handle aggregated data snapshot from EngineBridge.

        Distributes metrics to dashboard, charts, status bar, and toolbar.

        Parameters
        ----------
        data : dict
            Aggregated snapshot with keys: pnl, health, offers, risk,
            market_data, trade_summary, config, bot_status.
        """
        # Ownership of a pause can change without a status transition;
        # keep the Resume control truthful on every tick.
        self._refresh_pause_ownership()
        # Same reasoning for the venue switches: a breaker can trip, the dead
        # man's switch can fire, and the resting-offer count can fall to zero
        # -- none of which is a status-string transition.
        self._refresh_venue_switches()
        pnl = data.get("pnl", {})
        health = data.get("health", {})

        # Status bar update.
        pnl_total = int(pnl.get("total", 0))
        block_height = int(health.get("block_height", 0))
        # The orders panels' Age (blocks) column: set_current_block existed
        # with no caller, so _current_block stayed 0 and every age rendered
        # as 0 since the panel was built.
        for panel in (self._order_panel, self._tab_order_panel):
            target = self._unwrap(panel)
            if target is not None:
                if block_height > 0 and hasattr(target, "set_current_block"):
                    target.set_current_block(block_height)
                if hasattr(target, "set_cancel_all_pending"):
                    target.set_cancel_all_pending(self._dexie_cancel_all_pending)

        # Compute average spread from all pairs.
        market_data = data.get("market_data", {})
        spreads = [v.get("spread_bps", 0.0) for v in market_data.values() if v]
        avg_spread = sum(spreads) / len(spreads) if spreads else 0.0

        # Derive XCH/USD rate from the XCH/wUSDC.b mid-price.
        # The engine publishes `mid_price` as `display_price * 1e12` for
        # every pair (see cpp/src/execution/market_data.cpp,
        # MarketDataFeed::publish_snapshot's `to_mojos` lambda), where
        # display_price is quote-units per base-unit.  Since wUSDC.b is
        # a $1 stablecoin, dividing by 1e12 yields USD per XCH directly.
        xch_usd = 0.0
        for pair_key in ("XCH/wUSDC.b", "XCH/wUSDC"):
            pair_md = market_data.get(pair_key, {})
            mid = pair_md.get("mid_price", 0.0)
            # A last_trade backfill is NOT a live rate.  The pairs table
            # already refuses to show one as a Mid Price; converting P&L to
            # dollars with the same months-old fill would reintroduce it as a
            # headline number, which is worse for being denominated in $.
            if str(pair_md.get("mid_price_source", "")) == "last_trade":
                continue
            if mid > 0:
                xch_usd = mid / 1_000_000_000_000.0
                break

        # Feed the dashboard's per-pair table: the live half (mid, spread,
        # our inventory) pairs with the DB half already cached.
        self._last_market_data = market_data
        # MetricsService leaves _latest untouched when a scrape fails and only
        # flips this flag, so without it the last good snapshot would be
        # presented as live indefinitely after the endpoint drops.
        self._metrics_live = bool(data.get("metrics_connected", True))
        # A rate derived from a dead feed must not price P&L either.
        self._last_xch_usd = xch_usd if self._metrics_live else 0.0
        self._refresh_pairs_table()

        # Charts update -- feed pair-aware snapshots with timestamp X-axis.
        chart = self._unwrap(self._chart)
        if chart is not None and market_data:
            pair_names = [p for p in market_data.keys() if p]
            if hasattr(chart, "add_pairs"):
                chart.add_pairs(pair_names)

            ts_now = time.time()
            # [PNL-USD-TOTALS 2026-08-01] Plot the engine's USD gauges.  The
            # xop_pnl_mojos "total"/"realized" components sum quote mojos
            # across pairs with different quote currencies (a DBX fill worth
            # ~$0.04 moved the raw "total" by ~70x its value), so the curves
            # were meaningless.  Fall back to the raw values only for engines
            # that predate the xop_pnl_usd gauge family.
            usd_total = pnl.get("usd")
            usd_realized = pnl.get("usd_realized")
            total_pnl = (
                float(usd_total)
                if usd_total is not None
                else float(pnl.get("total", 0.0))
            )
            realized_pnl = (
                float(usd_realized)
                if usd_realized is not None
                else float(pnl.get("realized", 0.0))
            )

            for pair_name, md in market_data.items():
                if not md:
                    continue

                last_block = self._chart_last_block_by_pair.get(pair_name, -1)
                if block_height <= 0 or block_height == last_block:
                    continue

                mid_v = float(md.get("mid_price", 0.0))
                spread_bps_v = float(md.get("spread_bps", 0.0))
                if mid_v <= 0:
                    continue

                best_bid = float(md.get("best_bid", 0.0) or 0.0)
                best_ask = float(md.get("best_ask", 0.0) or 0.0)
                if best_bid <= 0.0 or best_ask <= 0.0:
                    half_frac = spread_bps_v / 20000.0
                    best_bid = mid_v * (1.0 - half_frac)
                    best_ask = mid_v * (1.0 + half_frac)

                if hasattr(chart, "append_price_data_for_pair"):
                    chart.append_price_data_for_pair(
                        pair_name,
                        block_height,
                        mid_v,
                        best_bid,
                        best_ask,
                        ts_now,
                    )
                if hasattr(chart, "append_pnl_data_for_pair"):
                    chart.append_pnl_data_for_pair(
                        pair_name,
                        block_height,
                        total_pnl,
                        realized_pnl,
                        ts_now,
                    )

                self._chart_last_block_by_pair[pair_name] = block_height

        reports_widget = self._unwrap(self._reports)
        if reports_widget is not None and hasattr(reports_widget, "set_live_context"):
            reports_widget.set_live_context(
                xch_usd_rate=xch_usd,
                market_data=market_data,
                wallet_balances=data.get("wallet_balances", {}),
                pnl=pnl,
            )

        # Derive Node and Wallet connection & sync indicators.
        health = data.get("health", {})
        # [S33 2026-09-05] Connectivity is ASSERTED by the engine, never
        # inferred from a height.  The engine keeps publishing the last
        # known height (wallet-sourced once height_source_ falls back to
        # HeightSource::Wallet) right through a full-node outage, and stays
        # scrapeable, so a "height > 0 and the scrape landed" fallback
        # overrode an explicit node_connected=0 and painted the outage
        # yellow "Not Synced" for its whole duration -- the red
        # "Disconnected" state was unreachable exactly when it mattered.
        # Engines predating the gauge are covered a layer down:
        # MetricsService.get_health() defaults node_connected to the legacy
        # xop_node{metric="synced"} gauge.
        #
        # [S33 2026-09-05] The legacy fallback applies only when the key is
        # ABSENT.  An earlier cut of this fix wrote `node_connected >= 1.0 or
        # node_synced >= 1.0`, which re-opened the very hole it removed from
        # the height fallback: an engine explicitly reporting
        # node_connected = 0 alongside a stale node_synced = 1 was still
        # painted connected.  When the gauge is present its value wins,
        # including a false one.
        # [review round 8] LIVENESS GATES THE WHOLE TRIPLE.  MetricsService
        # ._on_failure() clears _connected but deliberately RETAINS _latest
        # ("the dashboard should keep showing the last known figures rather
        # than blanking"), so every value in `health` is the LAST GOOD
        # scrape, not a current one.  Ungated, a node that was synced when
        # the endpoint died stays green for the entire outage -- the same
        # retained-state masking c18 removed from the height disjunct and
        # c19 removed from the Dexie dot, arriving one layer up through
        # `health` itself.
        #
        # Default FALSE, deliberately unlike self._metrics_live above: this
        # is a health indicator, and the rule stated for the wallet dot
        # below -- connectivity is ASSERTED, never inferred from remembered
        # state -- makes fail-closed the only safe default.  _metrics_live's
        # True default serves a P&L rate, not an alarm.
        #
        # The WALLET triple below is deliberately NOT gated: EngineBridge
        # overwrites wallet_connected from the direct wallet RPC, which
        # survives a metrics outage.
        _health_is_live = bool(data.get("metrics_connected", False))
        _node_connected_gauge = health.get("node_connected")
        if _node_connected_gauge is None:
            node_connected = bool(health.get("node_synced", 0.0) >= 1.0)
        else:
            node_connected = bool(_node_connected_gauge >= 1.0)
        node_synced = bool(health.get("node_synced", 0.0) >= 1.0)
        node_syncing = bool(health.get("node_syncing", 0.0) >= 1.0)
        if not _health_is_live:
            node_connected = False
            node_synced = False
            node_syncing = False

        if not node_connected:
            node_label = "Full Node: Disconnected"
            node_colour = "red"
        elif node_synced:
            node_label = "Full Node: Synced"
            node_colour = "green"
        elif node_syncing:
            node_label = "Full Node: Syncing..."
            node_colour = "yellow"
        else:
            node_label = "Full Node: Not Synced"
            node_colour = "yellow"

        # [S33 2026-09-05] Same rule as the node dot beside it: connectivity
        # is ASSERTED, never inferred from remembered state.  The retained
        # balances are not evidence of a reachable wallet -- WalletService
        # merges each fetch into `_cached` and deliberately never clears it
        # on failure (wallet_service.py, "prevents a single timed-out wallet
        # RPC from erasing previously-fetched wallets"), so after the first
        # successful fetch `bool(wallet_balances)` is permanently true.  That
        # OR overrode the authoritative wallet_connected = 0 that
        # EngineBridge now writes from the direct wallet RPC, and an
        # unreachable wallet rendered yellow "Not Synced" instead of red
        # "Disconnected" -- the alarm suppression this pass exists to remove.
        # Engines predating the gauge are covered a layer down:
        # MetricsService.get_health() defaults wallet_connected to the legacy
        # xop_node{metric="wallet_synced"} gauge, exactly as node_connected
        # defaults to the legacy {metric="synced"} one.
        wallet_connected = bool(health.get("wallet_connected", 0.0) >= 1.0)
        wallet_synced = bool(health.get("wallet_synced", 0.0) >= 1.0)
        wallet_syncing = bool(health.get("wallet_syncing", 0.0) >= 1.0)

        if not wallet_connected:
            wallet_label = "Wallet: Disconnected"
            wallet_colour = "red"
        elif wallet_synced:
            wallet_label = "Wallet: Synced"
            wallet_colour = "green"
        elif wallet_syncing:
            wallet_label = "Wallet: Syncing..."
            wallet_colour = "yellow"
        else:
            wallet_label = "Wallet: Not Synced"
            wallet_colour = "yellow"

        # [S33 2026-09-05] Liveness only.  `market_data` is rebuilt every tick
        # from the RETAINED MetricsService snapshot (_on_failure clears
        # _connected but deliberately keeps _latest) and carries an entry for
        # every configured pair even before the first successful scrape -- so
        # `or bool(market_data)` pinned this dot green from the first tick
        # onward, making the indicator as inert as the hardcoded True it
        # replaced.  `metrics_connected` was THEN the only live signal
        # published; that is no longer true -- see the round-10 note below.
        # [review 3997548811] `metrics_connected` answers "can the GUI
        # scrape the engine?", which is engine health, not venue
        # reachability -- so with the engine healthy and every Dexie ticker
        # failing, this dot stayed green and the fail-open bug c19 was
        # opened to remove survived in a second form.  The engine now
        # publishes xop_node{metric="dexie_connected"}, a freshness window
        # over the last ANSWERED Dexie request (see kDexieProbeLivenessWindow).
        #
        # BOTH are required, which is why the scrape gate stays: a stale
        # dexie_connected=1 read from a dead scrape is remembered state, and
        # the rule for every dot in this method is that connectivity is
        # ASSERTED, never inferred from what was last seen.
        dexie_conn = (bool(data.get("metrics_connected", False))
                      and bool(health.get("dexie_connected", 0.0) >= 1.0))
        dexie_label = "Dexie: Connected" if dexie_conn else "Dexie: Disconnected"
        dexie_colour = "green" if dexie_conn else "red"

        sync_parts = []
        if node_syncing:
            sync_parts.append("Node Syncing")
        elif not node_synced and node_connected:
            sync_parts.append("Node Not Synced")

        if wallet_syncing:
            sync_parts.append("Wallet Syncing")
        elif not wallet_synced and wallet_connected:
            sync_parts.append("Wallet Not Synced")

        sync_summary = ", ".join(sync_parts)

        # [PNL-DISPLAY 2026-08-02] The status-bar headline shows the
        # restart-proof lifetime realized P&L from trade_log when the DB
        # figure has loaded; the engine's since-boot USD gauge is only a
        # fallback for the first seconds after GUI start.
        status_pnl_usd = self._pnl_display.get("lifetime_usd", pnl.get("usd"))
        self._status_bar.update_metrics(
            pnl_mojos=pnl_total,
            spread_bps=avg_spread,
            inventory_ratio=0.5,
            block_height=block_height,
            xch_usd_rate=xch_usd,
            pnl_usd=status_pnl_usd,
            sync_status=sync_summary,
        )
        if sync_summary:
            self._block_label.setText(f"Block: {block_height:,} ({sync_summary})")
            self._block_label.setStyleSheet(f"color: {_C.WARNING_YELLOW}; font-weight: bold;")
        else:
            self._block_label.setText(f"Block: {block_height:,}")
            self._block_label.setStyleSheet(f"color: {TEXT_PRIMARY};")
        self._block_label.setToolTip(f"Chain height: {block_height:,}\n{node_label}\n{wallet_label}")

        # Dashboard update -- translate bridge dict to card-keyed format.
        dashboard = self._unwrap(self._dashboard)
        if dashboard is not None and hasattr(dashboard, "update_metrics"):
            # Convert PnL values from raw mojos (int) to XCH (float) so
            # that MetricCard's {:+,.2f} formatter shows human-readable
            # amounts rather than 12-digit mojo integers.
            wallet_balances = data.get("wallet_balances", {})
            offers = data.get("offers", {})
            # [PNL-DISPLAY 2026-08-02] Headline cards come from the
            # persistent trade log (DatabaseService.query_pnl_display):
            # "Total P&L" is the lifetime realized figure and "24h P&L"
            # the trailing 24-hour realized figure.  Both survive GUI and
            # engine restarts because the engine's Prometheus gauges are
            # since-boot until rehydration, whereas trade_log is durable.
            # "Unrealized PnL" remains the engine's live mark-to-market
            # USD gauge (None on engines predating the gauge family).
            fees_xch = mojos_to_xch_float(int(data.get("fees_paid_24h", 0)))
            fees_usdc = fees_xch * xch_usd

            def _metric_payload(usd_value: float | None) -> dict[str, float | str]:
                if usd_value is None:
                    return {
                        "value": 0.0,
                        "spark": 0.0,
                        "display_text": "—",
                        "secondary_text": "engine predates USD gauges",
                    }
                return {
                    "value": usd_value,
                    "spark": usd_value,
                    "display_text": _fmt_usd(usd_value),
                    "secondary_text": "",
                }

            fill_count_24h = int(
                self._pnl_display.get("fills_24h", offers.get("filled", 0))
            )

            card_data = {
                "Total P&L": self._total_pnl_payload(),
                "24h P&L": self._pnl_24h_payload(),
                "Net Deposits": self._net_deposits_payload(),
                "Unrealized PnL": _metric_payload(pnl.get("usd_unrealized")),
                "24h Fill Count": {
                    "value": fill_count_24h,
                    "spark": fill_count_24h,
                },
                "Fees Paid 24h": {
                    "value": fees_usdc if xch_usd > 0 else fees_xch,
                    "spark": fees_usdc if xch_usd > 0 else fees_xch,
                    "display_text": f"${fees_usdc:,.2f}" if xch_usd > 0 else f"{fees_xch:,.4f} XCH",
                    "secondary_text": f"{fees_xch:,.4f} XCH" if xch_usd > 0 else "",
                },
            }
            dashboard.update_metrics(card_data, xch_usd_rate=xch_usd)
            if hasattr(dashboard, "update_bot_status"):
                status = data.get("bot_status", "Unknown")
                colour_map = {"Running": "green", "Stopped": "red", "Disconnected": "red"}
                dashboard.update_bot_status(status, colour=colour_map.get(status, "gray"))
            if hasattr(dashboard, "update_connection_status"):
                dashboard.update_connection_status({
                    "Full Node": {
                        "connected": node_connected,
                        "synced": node_synced,
                        "syncing": node_syncing,
                        "label": node_label,
                        "colour": node_colour,
                    },
                    "Wallet": {
                        "connected": wallet_connected,
                        "synced": wallet_synced,
                        "syncing": wallet_syncing,
                        "label": wallet_label,
                        "colour": wallet_colour,
                    },
                    "Dexie": {
                        "connected": dexie_conn,
                        "label": dexie_label,
                        "colour": dexie_colour,
                    },
                })
            if hasattr(dashboard, "update_block_info"):
                # Use 0 timestamp as sentinel; dashboard handles it gracefully.
                dashboard.update_block_info(
                    block_height,
                    time.time() if block_height > 0 else 0.0,
                    sync_note=sync_summary or ("Synced" if (node_synced and wallet_synced) else ""),
                )
            if hasattr(dashboard, "update_wallet_balances"):
                reserve = data.get("spendable_reserve", {})
                stuck = data.get("stuck_offers", 0)
                dashboard.update_wallet_balances(
                    wallet_balances,
                    reserve=reserve,
                    stuck_offers=stuck,
                )
            if hasattr(dashboard, "update_diagnostics"):
                dashboard.update_diagnostics(
                    metrics_connected=data.get("metrics_connected", False),
                    filled=int(offers.get("filled", 0)),
                    cancelled=int(offers.get("cancelled", 0)),
                    expired=int(offers.get("expired", 0)),
                    pending=int(offers.get("pending", 0)),
                    fees_24h_xch=fees_xch,
                    fees_24h_usdc=fees_usdc,
                )
            if hasattr(dashboard, "update_reserve_card"):
                dashboard.update_reserve_card(data.get("spendable_reserve", {}))

        # Market analysis update -- forward analysis data to the widget.
        analysis_widget = self._unwrap(self._market_analysis)
        if analysis_widget is not None:
            if hasattr(analysis_widget, "set_engine_status"):
                analysis_widget.set_engine_status(data.get("bot_status", ""))

        if analysis_widget is not None and hasattr(analysis_widget, "update_analysis"):
            analysis_data = data.get("analysis", {})
            if analysis_data:
                analysis_widget.update_analysis(analysis_data)

        # Wallet balances update -- forward to the wallet page widget.
        wallet_widget = self._unwrap(self._wallet_balances)
        if wallet_widget is not None and hasattr(wallet_widget, "update_balances"):
            wallet_bals = data.get("wallet_balances", {})
            reserve = data.get("spendable_reserve", {})
            market_data = data.get("market_data", {})
            stuck = data.get("stuck_offers", 0)
            pairs_cfg = data.get("config", {}).get("pairs", []) or []
            wallet_widget.update_balances(
                wallet_bals,
                reserve=reserve,
                market_data=market_data,
                stuck_offers=stuck,
                pairs=pairs_cfg,
            )

        # Warp Bridge tab -- feed the live warp snapshot (hot-wallet balances,
        # bridge config, and job list) sourced from data["warp"].
        warp_widget = self._unwrap(self._warp_widget)
        if warp_widget is not None and hasattr(warp_widget, "update_data"):
            warp_widget.update_data(data)
        self._check_warp_low_gas((data or {}).get("warp"))

        # Base Wallet tab -- same snapshot; consumes data["warp"]["base_wallet"]
        # plus the wallet_notice / wallet_action_error companions.
        base_wallet_widget = self._unwrap(self._base_wallet_widget)
        if base_wallet_widget is not None and hasattr(base_wallet_widget, "update_data"):
            base_wallet_widget.update_data(data)

    def _on_bot_status_changed(self, status: str) -> None:
        """Update toolbar when bridge reports bot status change.

        Parameters
        ----------
        status : str
            New status string (Running, Stopped, Disconnected, etc.).
        """
        self._bot_status_label.setText(status)
        self._engine_analyzing = status in ("Analyzing",)
        if status in ("Running",):
            colour = LIGHT_GREEN
            self._bot_running = True
            self._bot_paused = False
        elif status in ("Paused",):
            colour = _C.WARNING_YELLOW
            self._bot_running = True
            self._bot_paused = True
            self._refresh_pause_ownership()
        elif status in ("Analyzing",):
            colour = _C.INFO_BLUE
            self._bot_running = False
            self._bot_paused = False
        elif status in ("Disconnected",):
            colour = LOSS_RED
            self._bot_running = False
            self._bot_paused = False
        else:
            colour = TEXT_SECONDARY
            self._bot_running = False
            self._bot_paused = False
        self._bot_status_label.setStyleSheet(f"color: {colour}; font-weight: bold;")
        self._style_start_stop_button()
        self._style_pause_resume_button()

        # Keep the connection indicator in sync with engine reachability.
        if status in ("Running", "Analyzing", "Paused"):
            self._connected = True
            self._conn_dot.setStyleSheet(f"color: {PRIMARY_GREEN}; font-size: 18px;")
            self._conn_label.setText("Connected")
            self._act_connect.setEnabled(False)
            self._act_disconnect.setEnabled(True)
        elif status in ("Disconnected",):
            self._connected = False
            self._conn_dot.setStyleSheet(f"color: {LOSS_RED}; font-size: 18px;")
            self._conn_label.setText("Disconnected")
            self._act_connect.setEnabled(True)
            self._act_disconnect.setEnabled(False)

    def _on_bridge_error(self, msg: str) -> None:
        """Display bridge error in status bar briefly.

        Parameters
        ----------
        msg : str
            Error message.
        """
        self._status_bar.showMessage(msg, 5000)

    def _on_engine_start_failed(self, msg: str) -> None:
        """Show a detailed dialog when the managed engine exits on startup."""
        self._status_bar.showMessage("Engine startup failed.", 10_000)
        self._restore_restart_items_after_failed_start()
        # [STARTINTENT] The boot window's "starting" claim rests on a launch
        # being in flight; a failed launch ends that story, and the chip
        # falls back to naming the real gate (the engine is not running).
        if not self._dexie_intent_synced:
            self._startup_dexie = ""
            self._refresh_venue_switches()
        if msg == self._last_engine_start_failure:
            return

        self._last_engine_start_failure = msg
        QMessageBox.critical(
            self,
            "XOPTrader — Engine Startup Failed",
            msg,
        )

    def _on_view_chart(self, pair_name: str) -> None:
        """Switch to chart page for the given pair.

        Parameters
        ----------
        pair_name : str
            Trading pair to display.
        """
        self._stacked.setCurrentIndex(_PAGE_CHARTS)
        self._sidebar.select_page(_PAGE_CHARTS)
        if self._chart is not None and hasattr(self._chart, "set_pair"):
            self._chart.set_pair(pair_name)

    def _on_view_orders(self, pair_name: str) -> None:
        """Switch to orders page filtered for the given pair.

        Also updates the order book widget's active pair when available
        so the depth view stays synchronised with the selected pair.

        Parameters
        ----------
        pair_name : str
            Trading pair to filter.
        """
        self._stacked.setCurrentIndex(_PAGE_ORDERS)
        self._sidebar.select_page(_PAGE_ORDERS)
        # Keep the order book widget in sync with the selected pair.
        if self._order_book is not None and hasattr(self._order_book, "set_pair"):
            self._order_book.set_pair(pair_name)

    def _on_bot_error(self, msg: str) -> None:
        """Handle error detected in bot log.

        Parameters
        ----------
        msg : str
            Error message from bot log.
        """
        self._status_bar.showMessage(f"ERROR: {msg[:100]}", 10000)

    def _on_offers_for_order_book(self, offers: list) -> None:
        """Forward active offers to the order book widget as own-order highlights.

        Only pending offers are forwarded so the depth visualisation can
        mark the bot's resting orders on the book.

        Parameters
        ----------
        offers : list
            List of offer dicts from the database service.
        """
        if self._order_book is None or not hasattr(self._order_book, "set_own_orders"):
            return
        # Resting offers: pending, and [S14] cancel_pending -- a submitted
        # cancel is still takeable until it confirms.
        own = [o for o in offers if o.get("status") in ("pending", "cancel_pending")]
        self._order_book.set_own_orders(own)

    def _on_bridge_data_for_order_book(self, data: dict) -> None:
        """Forward market data from the bridge refresh to the order book.

        Extracts the ``order_book`` and ``market_data`` sections from the
        aggregated data snapshot and passes them to the widget.

        Parameters
        ----------
        data : dict
            Aggregated bridge data snapshot.
        """
        if self._order_book is None:
            return
        # Prefer the dedicated order_book key if present, fall back to
        # market_data for backward compatibility.
        ob_data = data.get("order_book", data.get("market_data", {}))
        if hasattr(self._order_book, "update_market_data"):
            self._order_book.update_market_data(ob_data)

    @staticmethod
    def _parse_trade_timestamp(value: Any) -> float:
        """Best-effort conversion of DB trade timestamp to Unix seconds."""
        if isinstance(value, (int, float)):
            return float(value)
        if isinstance(value, str):
            try:
                ts = value.replace("Z", "+00:00")
                return datetime.fromisoformat(ts).timestamp()
            except ValueError:
                return time.time()
        return time.time()

    def _remember_chart_trade_key(self, key: tuple) -> None:
        """Track seen trade keys with bounded memory."""
        if key in self._chart_seen_trade_keys:
            return
        self._chart_seen_trade_keys.add(key)
        self._chart_seen_trade_fifo.append(key)

        # deque maxlen auto-evicts oldest; keep set in sync lazily.
        if len(self._chart_seen_trade_keys) > self._chart_seen_trade_fifo.maxlen + 500:
            self._chart_seen_trade_keys = set(self._chart_seen_trade_fifo)

    def _on_trades_for_chart(self, trades: list) -> None:
        """Feed chart volume bars and fill markers from DB trades."""
        chart = self._unwrap(self._chart)
        if chart is None or not trades:
            return

        for tr in reversed(trades):
            pair_name = str(tr.get("pair_name", "") or "")
            side_raw = str(tr.get("side", "") or "").lower()
            block_height = int(tr.get("block_height", 0) or 0)
            price_mojos = float(tr.get("price_mojos", 0.0) or 0.0)
            size_mojos = float(tr.get("size_mojos", 0.0) or 0.0)

            if not pair_name or block_height <= 0 or price_mojos <= 0.0 or size_mojos <= 0.0:
                continue

            side = "buy" if side_raw == "bid" else "sell" if side_raw == "ask" else ""
            if not side:
                continue

            ts = self._parse_trade_timestamp(tr.get("timestamp"))
            sig = (
                pair_name,
                block_height,
                side,
                int(price_mojos),
                int(size_mojos),
                str(tr.get("timestamp", "")),
            )
            if sig in self._chart_seen_trade_keys:
                continue
            self._remember_chart_trade_key(sig)

            # Fill marker (price in mojos/XCH, matching chart scale).
            if hasattr(chart, "add_fill_marker_for_pair"):
                chart.add_fill_marker_for_pair(
                    pair_name,
                    block_height,
                    float(price_mojos),
                    side,
                    float(size_mojos),
                )

            # Per-block volume bars (values in base units ~= XCH).
            size_units = float(size_mojos) / 1_000_000_000_000.0
            key = (pair_name, block_height)
            buy_prev, sell_prev = self._chart_volume_by_pair_block.get(key, (0.0, 0.0))
            if side == "buy":
                buy_prev += size_units
            else:
                sell_prev += size_units
            self._chart_volume_by_pair_block[key] = (buy_prev, sell_prev)

            if hasattr(chart, "append_volume_data_for_pair"):
                chart.append_volume_data_for_pair(
                    pair_name,
                    block_height,
                    buy_prev,
                    sell_prev,
                    ts,
                )

    # ===================================================================== #
    #  Restart-proof P&L display (trade_log-derived)                         #
    # ===================================================================== #

    @staticmethod
    def _read_pnl_baseline() -> str:
        """Return the persisted P&L display-reset baseline ("" = none).

        Stored by the Settings page under the shared GUI QSettings
        identity ("XOP", "XOPTrader") as a UTC ``YYYY-MM-DD HH:MM:SS``
        string.  Read directly here so the dashboard works even when the
        settings widget failed to construct.
        """
        settings = QSettings("XOP", "XOPTrader")
        settings.beginGroup("pnl_display")
        value = str(settings.value("baseline_utc", "") or "")
        settings.endGroup()
        return value

    def _total_pnl_payload(self) -> dict[str, Any]:
        """Build the "Total P&L" card payload from the DB-derived figures."""
        display = self._pnl_display
        if not display:
            return {
                "value": 0.0,
                "spark": 0.0,
                "display_text": "—",
                "secondary_text": "loading from trade log…",
            }
        usd = float(display.get("lifetime_usd", 0.0))
        trades = int(display.get("lifetime_trades", 0))
        baseline = str(display.get("baseline_iso", "") or "")
        if baseline:
            secondary = f"since display reset {baseline} UTC"
        else:
            secondary = f"lifetime realized · {trades:,} fills"
        return {
            "value": usd,
            "spark": usd,
            "display_text": _fmt_usd(usd),
            "secondary_text": secondary,
        }

    def _pnl_24h_payload(self) -> dict[str, Any]:
        """Build the "24h P&L" card payload from the DB-derived figures."""
        display = self._pnl_display
        if not display:
            return {
                "value": 0.0,
                "spark": 0.0,
                "display_text": "—",
                "secondary_text": "loading from trade log…",
            }
        usd = float(display.get("pnl_24h_usd", 0.0))
        fills = int(display.get("fills_24h", 0))
        return {
            "value": usd,
            "spark": usd,
            "display_text": _fmt_usd(usd),
            "secondary_text": f"realized · {fills:,} fills in 24h",
        }

    def _net_deposits_payload(self) -> dict[str, Any]:
        """Build the "Net Deposits" card payload ([S19 2026-08-23]).

        External capital (the warp bridge, and what moves to or from the
        options sub-account), shown beside the P&L cards precisely so it
        is never read AS P&L: a $415 deposit must not look like a $415
        profit.  Deliberately not sign-coloured (the title carries no
        P&L token), because a deposit is neither a gain nor a loss.
        """
        display = self._pnl_display
        if not display:
            return {
                "value": 0.0,
                "spark": 0.0,
                "display_text": "—",
                "secondary_text": "loading from ledger…",
            }
        usd = float(display.get("net_deposits_usd", 0.0))
        flows = int(display.get("bridge_flows", 0))
        # [OPTIONS-CAPITAL] Capital moved to or from the options sub-account
        # (top-ups, the fence going down or up) is in the figure too.
        options = int(display.get("options_flows", 0))
        # Not _fmt_usd: capital carries no "+" (it is not a gain), and a
        # net-negative figure reads "-$20.00", not "$-20.00".
        text = f"-${abs(usd):,.2f}" if usd < 0 else f"${usd:,.2f}"
        parts = []
        if flows:
            parts.append(f"{flows:,} bridge flow(s)")
        if options:
            parts.append(f"{options:,} options flow(s)")
        return {
            "value": usd,
            "spark": usd,
            "display_text": text,
            "secondary_text": (
                "external capital · " + ", ".join(parts)
                if parts else "no external flows yet"
            ),
        }

    def _refresh_pnl_cards(self) -> None:
        """Push the latest DB-derived P&L figures to the dashboard cards.

        ``DashboardWidget.update_metrics`` ignores card names missing from
        the payload, so this partial update never disturbs the other
        cards between bridge ticks.
        """
        dashboard = self._unwrap(self._dashboard)
        if dashboard is None or not hasattr(dashboard, "update_metrics"):
            return
        dashboard.update_metrics({
            "Total P&L": self._total_pnl_payload(),
            "24h P&L": self._pnl_24h_payload(),
            "Net Deposits": self._net_deposits_payload(),
        })

    def _on_pair_summary(self, summary: dict) -> None:
        """Cache our own per-pair book/fill figures for the dashboard table."""
        self._pair_summary = dict(summary or {})
        self._refresh_pairs_table()

    def _refresh_pairs_table(self) -> None:
        """Rebuild the dashboard's per-pair table.

        Combines the live market snapshot (mid, spread, our inventory) with
        the database view of our own resting offers and fills.  Every price
        here is OURS, not the third-party book: bid and ask are the best
        prices we are currently showing.

        Price conversion happens here so the rule lives in one place:
        price_mojos is scaled by 1e12 for every pair.  Inventory arrives
        ALREADY in display units from the wallet service (which divides by
        each asset's own factor) and must not be converted again.
        """
        dashboard = self._unwrap(self._dashboard)
        if dashboard is None or not hasattr(dashboard, "update_pairs_table"):
            return
        market = self._last_market_data or {}
        if not market:
            return

        rows: list[dict] = []
        for pair_name in sorted(market):
            md = market.get(pair_name) or {}
            ours = self._pair_summary.get(pair_name, {})
            quote_symbol = (pair_name.split("/", 1)[1]
                            if "/" in pair_name else "")
            rows.append({
                "pair": pair_name,
                # Only the engine's live gauge counts as a Mid Price.  The
                # bridge backfills this field from the last fill when the
                # gauge is absent and marks it mid_price_source=last_trade;
                # that fill is NOT age-bounded (XCH/wUSDC's most recent is
                # from April), so presenting it here would label a
                # four-month-old trade as the current mid -- the same
                # failure S5 fixed in the engine's own blend.  Absent gauge
                # renders as an em dash instead.
                # Gauge-derived, so withheld entirely when the metrics
                # scrape is down -- a stale mid is indistinguishable from a
                # live one on screen, and this column is read as "now".
                "mid_price": (
                    0.0
                    if (not self._metrics_live
                        or str(md.get("mid_price_source", "")) == "last_trade")
                    else float(md.get("mid_price", 0.0) or 0.0) / MOJOS_PER_XCH
                ),
                # None, not 0.0: a withheld gauge must render as an em
                # dash.  A hard zero is a real spread claim -- and a
                # confidently wrong one -- exactly what the liveness gate
                # exists to prevent.
                "spread_bps": (float(md.get("spread_bps", 0.0) or 0.0)
                               if self._metrics_live else None),
                # Already display units (the wallet service divides by the
                # asset's own factor), so it must NOT be divided again.
                # None (key absent) means the wallet snapshot could not
                # answer; the widget renders that as an em dash rather than
                # as a holding of zero.
                "inventory": (float(md["inventory_units"])
                              if "inventory_units" in md else None),
                "bid": float(ours.get("bid_mojos", 0.0) or 0.0) / MOJOS_PER_XCH,
                "ask": float(ours.get("ask_mojos", 0.0) or 0.0) / MOJOS_PER_XCH,
                "fills_24h": int(ours.get("fills_24h", 0) or 0),
                # realized_pnl is QUOTE mojos (engine.cpp computes it via
                # quote_mojos_for with quote_denom), so a CAT-quoted pair
                # divides by 1000, not 1e12 -- using the XCH divisor
                # understated wUSDC.b and BYC P&L by a factor of a billion.
                "pnl": (float(ours.get("pnl_mojos", 0.0) or 0.0)
                        / float(mojos_per_unit_for_pair(pair_name, "quote"))),
                # Sort key in USD.  The column displays figures in four
                # different quote currencies, so sorting the raw numbers
                # ranks magnitudes, not value: 0.6 wUSDC.b would outrank
                # 0.5 XCH.  Convert where the quote's USD rate is known;
                # unknown quotes sort below, alongside the em dashes.
                "pnl_sort_usd": _pnl_usd_sort_key(
                    (float(ours.get("pnl_mojos", 0.0) or 0.0)
                     / float(mojos_per_unit_for_pair(pair_name, "quote"))),
                    quote_symbol, self._last_xch_usd),
                "quote_symbol": quote_symbol,
            })

        dashboard.update_pairs_table(rows, self._last_xch_usd)

    def _on_trades_for_activity(self, trades: list) -> None:
        """Render recent fills into the dashboard's activity feed.

        The query returns newest-first; the feed reads top-down oldest-first,
        so the slice is reversed.  Only the newest few are shown -- this is a
        glance panel, and the Trade Log tab is the full record.

        Amounts go through the same helpers the Trade Log uses rather than
        being re-derived here: price_mojos is scaled by 10^12 for every pair
        while size_mojos uses the pair's own base units, and duplicating that
        rule is how the two views drift apart.
        """
        dashboard = self._unwrap(self._dashboard)
        if dashboard is None or not hasattr(dashboard, "update_trades"):
            return

        rows = list(trades)[:_ACTIVITY_FEED_ROWS][::-1]
        events = [e for e in (activity_event(t) for t in rows) if e is not None]
        if rows and not events:
            # Input existed but nothing rendered.  Replacing the feed with an
            # empty list here would discard a good snapshot because of bad
            # rows -- the opposite of the "one malformed row must not empty
            # the feed" rule that activity_event follows.
            return
        dashboard.update_trades(events)

    def _on_pnl_display(self, display: dict) -> None:
        """Receive restart-proof P&L figures from the database service."""
        self._pnl_display = dict(display or {})
        self._refresh_pnl_cards()

    def _on_pnl_baseline_changed(self, baseline_iso: str) -> None:
        """Re-query the P&L display after a Settings-page reset/clear."""
        if self._bridge is None:
            return
        db = self._bridge.database_service
        if hasattr(db, "query_pnl_display"):
            db.query_pnl_display(baseline_iso)

    def _on_pnl_history(self, points: list) -> None:
        """Seed the chart's P&L curve with DB-rebuilt history.

        Called once shortly after startup with the global USD P&L series
        reconstructed from snapshots + trade_log, so the curve no longer
        starts empty on every GUI restart.  The same global series is
        seeded into every configured pair's store, mirroring how live
        updates append the engine's global USD gauges per pair.

        The per-pair merge (~13k points x N pairs) used to run in one
        synchronous burst on the UI thread at startup.  It is now
        chunked: one pair per zero-length QTimer slice, so each
        event-loop stall is bounded to a single pair's merge and input
        events stay responsive.
        """
        chart = self._unwrap(self._chart)
        if chart is None or not points or not hasattr(chart, "seed_pnl_history"):
            return

        seed: list[tuple[int, float, float, float]] = []
        for point in points:
            try:
                seed.append((
                    int(point.get("block", 0)),
                    float(point.get("ts", 0.0)),
                    float(point.get("total_usd", 0.0)),
                    float(point.get("realized_usd", 0.0)),
                ))
            except (TypeError, ValueError, AttributeError):
                continue
        if not seed:
            return

        pair_names: list[str] = []
        if self._bridge is not None:
            try:
                pair_names = [
                    p.get("name", "")
                    for p in self._bridge.config_service.get_pairs()
                    if p.get("name")
                ]
            except Exception:  # noqa: BLE001 -- config shape is external
                pair_names = []
        if not pair_names:
            return

        self._pnl_seed_points = seed
        self._pnl_seed_queue = list(pair_names)
        self._pnl_seed_total = len(pair_names)
        QTimer.singleShot(0, self._seed_next_pnl_pair)

    def _seed_next_pnl_pair(self) -> None:
        """Seed one pair's P&L history, then yield back to the event loop."""
        queue: list[str] = getattr(self, "_pnl_seed_queue", [])
        seed = getattr(self, "_pnl_seed_points", [])
        if not queue or not seed:
            return

        chart = self._unwrap(self._chart)
        if chart is None or not hasattr(chart, "seed_pnl_history"):
            self._pnl_seed_queue = []
            self._pnl_seed_points = []
            return

        pair_name = queue.pop(0)
        try:
            chart.seed_pnl_history(pair_name, seed)
        except RuntimeError:
            # Chart widget destroyed mid-chain (window closing).
            self._pnl_seed_queue = []
            self._pnl_seed_points = []
            return

        if queue:
            QTimer.singleShot(0, self._seed_next_pnl_pair)
        else:
            _log.info(
                "Chart P&L history seeded from DB: %d points × %d pairs.",
                len(seed), getattr(self, "_pnl_seed_total", 0),
            )
            self._pnl_seed_points = []

    # ===================================================================== #
    #  Menu bar                                                              #
    # ===================================================================== #

    def _build_menu_bar(self) -> None:
        """Construct File, View, Settings, and Help menus."""
        menu_bar: QMenuBar = self.menuBar()
        menu_bar.setStyleSheet(
            f"""
            QMenuBar {{
                background-color: {PANEL_BG};
                color: {TEXT_PRIMARY};
                border-bottom: 1px solid {BORDER};
                padding: 2px 0;
                min-height: 24px;
            }}
            QMenuBar::item:selected {{
                background-color: {ELEVATED_BG};
                border-radius: 0px;
            }}
            QMenu {{
                background-color: {PANEL_BG};
                color: {TEXT_PRIMARY};
                border: 1px solid {BORDER};
                border-radius: 0px;
            }}
            QMenu::item {{
                padding: 4px 12px 4px 8px;
            }}
            QMenu::item:selected {{
                background-color: {PRIMARY_GREEN};
                color: white;
                border-radius: 0px;
            }}
            """
        )

        # -- File menu ------------------------------------------------------
        file_menu = menu_bar.addMenu("&File")

        self._act_connect = QAction("Connect to &Engine", self)
        self._act_connect.triggered.connect(self._on_connect)
        file_menu.addAction(self._act_connect)

        self._act_disconnect = QAction("&Disconnect from Engine", self)
        self._act_disconnect.setEnabled(False)
        self._act_disconnect.triggered.connect(self._on_disconnect)
        file_menu.addAction(self._act_disconnect)

        file_menu.addSeparator()

        self._act_start_trading = QAction("&Start Engine", self)
        self._act_start_trading.triggered.connect(self._on_start_stop)
        file_menu.addAction(self._act_start_trading)

        self._act_stop_trading = QAction("S&hut Down Engine", self)
        self._act_stop_trading.setEnabled(False)
        self._act_stop_trading.triggered.connect(self._on_start_stop)
        file_menu.addAction(self._act_stop_trading)

        self._act_pause_trading = QAction("&Pause Trading", self)
        self._act_pause_trading.setEnabled(False)
        self._act_pause_trading.triggered.connect(self._on_pause_resume)
        file_menu.addAction(self._act_pause_trading)

        self._act_resume_trading = QAction("&Resume Trading", self)
        self._act_resume_trading.setEnabled(False)
        self._act_resume_trading.triggered.connect(self._on_pause_resume)
        file_menu.addAction(self._act_resume_trading)

        file_menu.addSeparator()

        act_export = QAction("&Export Trades CSV", self)
        act_export.triggered.connect(self._on_export_csv)
        file_menu.addAction(act_export)

        file_menu.addSeparator()

        act_quit = QAction("&Quit", self)
        act_quit.setShortcut(QKeySequence("Ctrl+Q"))
        act_quit.triggered.connect(self.close)
        file_menu.addAction(act_quit)

        # -- View menu ------------------------------------------------------
        view_menu = menu_bar.addMenu("&View")

        self._act_toggle_sidebar = QAction("Toggle &Sidebar", self)
        self._act_toggle_sidebar.setShortcut(QKeySequence("Ctrl+B"))
        self._act_toggle_sidebar.triggered.connect(self._on_toggle_sidebar)
        view_menu.addAction(self._act_toggle_sidebar)

        self._act_toggle_statusbar = QAction("Toggle Status &Bar", self)
        self._act_toggle_statusbar.triggered.connect(self._on_toggle_statusbar)
        view_menu.addAction(self._act_toggle_statusbar)

        view_menu.addSeparator()

        self._act_fullscreen = QAction("&Full Screen", self)
        self._act_fullscreen.setShortcut(QKeySequence("F11"))
        self._act_fullscreen.triggered.connect(self._on_toggle_fullscreen)
        view_menu.addAction(self._act_fullscreen)

        # -- Settings menu --------------------------------------------------
        settings_menu = menu_bar.addMenu("S&ettings")

        act_open_settings = QAction("&Open Settings Panel", self)
        act_open_settings.triggered.connect(lambda: self._switch_page(_PAGE_SETTINGS))
        settings_menu.addAction(act_open_settings)

        # -- Help menu ------------------------------------------------------
        help_menu = menu_bar.addMenu("&Help")

        act_about = QAction("&About", self)
        act_about.triggered.connect(self._on_about)
        help_menu.addAction(act_about)

        act_docs = QAction("&Documentation", self)
        act_docs.triggered.connect(self._on_open_docs)
        help_menu.addAction(act_docs)

        help_menu.addSeparator()

        act_updates = QAction("Check for &Updates\u2026", self)
        act_updates.triggered.connect(self._on_check_updates)
        help_menu.addAction(act_updates)

    # ===================================================================== #
    #  Toolbar                                                               #
    # ===================================================================== #

    def _build_toolbar(self) -> None:
        """Build the top toolbar with connection indicator, bot status,
        block height, uptime, and start/stop button."""
        toolbar: QToolBar = QToolBar("Main Toolbar", self)
        toolbar.setMovable(False)
        toolbar.setIconSize(QSize(24, 24))
        toolbar.setStyleSheet(
            f"""
            QToolBar {{
                background-color: {PANEL_BG};
                border-bottom: 1px solid {BORDER};
                spacing: 12px;
                padding: 8px 16px;
                min-height: 48px;
            }}
            QLabel {{
                color: {TEXT_PRIMARY};
                font-size: 13px;
                padding: 0 6px;
            }}
            """
        )
        self.addToolBar(toolbar)

        # Connection indicator (coloured dot + label)
        self._conn_dot = QLabel("\u25CF")  # filled circle
        self._conn_dot.setStyleSheet(f"color: {LOSS_RED}; font-size: 18px;")
        self._conn_dot.setToolTip("Connection to the XOPTrader C++ engine")
        toolbar.addWidget(self._conn_dot)

        self._conn_label = QLabel("Disconnected")
        self._conn_label.setToolTip("Connection to the XOPTrader C++ engine")
        toolbar.addWidget(self._conn_label)

        toolbar.addSeparator()

        # Bot status label
        self._bot_status_label = QLabel("Stopped")
        self._bot_status_label.setStyleSheet(
            f"color: {TEXT_SECONDARY}; font-weight: bold;"
        )
        self._bot_status_label.setToolTip("Current bot operating status")
        toolbar.addWidget(self._bot_status_label)

        # Spacer pushes remaining items to the right
        spacer = QWidget()
        spacer.setSizePolicy(
            QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Preferred
        )
        toolbar.addWidget(spacer)

        # Block height
        self._block_label = QLabel("Block: --")
        self._block_label.setToolTip("Latest processed block height")
        toolbar.addWidget(self._block_label)

        toolbar.addSeparator()

        # Uptime
        self._uptime_label = QLabel("Uptime: 00:00:00")
        self._uptime_label.setToolTip("Time since GUI started")
        toolbar.addWidget(self._uptime_label)

        toolbar.addSeparator()

        # Per-venue trading switches.
        #
        # These replaced a single "Start Trading" button, which conflated two
        # separate questions: is the engine process alive, and is each venue
        # trading. They are genuinely independent -- dexie is 24/7 and
        # currently idle with both stablecoin issuers compromised, while
        # Permuto runs a fixed contest window -- so the operator needs both,
        # either, or neither, and the old control could not express that.
        #
        # Process lifecycle moved to the File menu. Killing the engine is
        # rare and destructive, and it does not belong under the same click
        # as "stop quoting on one venue".
        self._dexie_switch = VenueSwitch("dexie", self._gather_dexie)
        self._dexie_switch.toggleRequested.connect(self._on_dexie_toggle)
        self._dexie_switch.refused.connect(self._on_switch_refused)
        self._dexie_switch.cancelAllRequested.connect(
            self._on_dexie_cancel_all)
        toolbar.addWidget(self._dexie_switch)

        # [OPTIONS] The options book's on/off, beside dexie's: on is Live
        # (after the Options page's own confirmation), off is Off, and the
        # chip says what the book is doing. Built always -- unlike Permuto
        # there is no secrets read or venue traffic to keep from happening,
        # it only reads the page's snapshot -- and shown unless Settings >
        # Advanced > Subsystems hides it. The page is built after the
        # toolbar, so until then the chip says it is loading. The ACTION is
        # what hides, for the same layout-gap reason as Permuto's.
        from gui.widgets.settings import load_options_switch_visible

        self._options_switch = OptionsSwitch(self._options_switch_status)
        self._options_switch.toggleRequested.connect(self._on_options_toggle)
        self._options_switch_action = toolbar.addWidget(self._options_switch)
        self._options_switch_action.setVisible(load_options_switch_visible())

        # [PERMUTO MASTER SWITCH] Not built at all when the subsystem is
        # off, rather than built and hidden. VenueSwitch.__init__ ends in
        # self.refresh(), which calls _gather_permuto, which opens and parses
        # secrets.yaml -- so constructing it is itself the thing the master
        # switch promises is not happening. The QWidgetAction is kept so the
        # switch can be hidden ACTION-and-all at runtime; hiding only the
        # child widget leaves a QToolBar layout gap.
        if self._permuto_enabled:
            self._permuto_switch = VenueSwitch("permuto",
                                               self._gather_permuto)
            self._permuto_switch.toggleRequested.connect(
                self._on_permuto_toggle)
            self._permuto_switch.refused.connect(self._on_switch_refused)
            self._permuto_switch_action = toolbar.addWidget(
                self._permuto_switch)
        else:
            self._permuto_switch = None
            self._permuto_switch_action = None

        # Pause / Resume button
        self._pause_resume_btn = QPushButton("Pause Trading")
        self._pause_resume_btn.setFixedSize(130, 36)
        self._pause_resume_btn.setCursor(Qt.CursorShape.PointingHandCursor)
        self._pause_resume_btn.setToolTip(
            "Pause or resume offer posting (engine keeps running)"
        )
        self._pause_resume_btn.clicked.connect(self._on_pause_resume)
        self._pause_resume_btn.setEnabled(False)
        self._style_pause_resume_button()
        toolbar.addWidget(self._pause_resume_btn)

    def _style_start_stop_button(self) -> None:
        """Keep the File-menu process actions in step with engine state.

        The toolbar button this used to paint is gone -- trading is now two
        per-venue switches, and starting or killing the engine PROCESS is a
        different question that lives in the File menu. The menu items still
        need syncing, and the venue switches need repainting because
        `engine_down` is one of their gates.
        """
        self._act_start_trading.setEnabled(not self._bot_running)
        self._act_stop_trading.setEnabled(self._bot_running)
        self._refresh_venue_switches()

    def _refresh_pause_ownership(self) -> None:
        """Recompute who owns the current pause, and re-arm the controls.

        Called from the Paused status branch AND from every bridge data
        tick: the gate-reason set can change while the status STRING stays
        "Paused" (a breaker trips under an existing GUI pause, or a
        flash-crash/wallet-circuit gate clears at runtime), and the bridge
        emits bot_status_changed only on string transitions -- so a
        transition-only snapshot goes stale in both directions: Resume
        left enabled over a latched breaker, or left disabled after the
        protection gate has cleared.
        """
        if not self._bot_paused:
            # Pause-scoped state: left stale, a protection-only pause that
            # cleared would disable Resume on the NEXT GUI pause until a
            # later tick recomputed the reasons.
            self._gui_pause_owns_it = True
            return
        reasons = {"gui"}
        try:
            if self._bridge is not None:
                reasons = (self._bridge.metrics_service
                           .posting_gate_reasons() - {"dry_run"})
        except Exception:
            pass
        owns = (reasons == {"gui"} or not reasons)
        if owns != getattr(self, "_gui_pause_owns_it", True):
            self._gui_pause_owns_it = owns
            self._act_resume_trading.setEnabled(self._bot_paused and owns)
            self._pause_resume_btn.setEnabled(self._bot_paused and owns)
        self._gui_pause_owns_it = owns
        self._bot_status_label.setText(
            "Paused" if owns else "Paused (protection)")

    def _style_pause_resume_button(self) -> None:
        """Apply the correct colour and label to the pause/resume button."""
        if self._bot_paused:
            self._pause_resume_btn.setText("Resume Trading")
            self._pause_resume_btn.setStyleSheet(
                f"""
                QPushButton {{
                    background-color: {_C.WARNING_YELLOW};
                    color: {DARK_BG};
                    border: none;
                    border-radius: 8px;
                    font-weight: bold;
                    font-size: 13px;
                    padding: 8px 16px;
                }}
                QPushButton:hover {{ background-color: #FFD54F; }}
                """
            )
        else:
            self._pause_resume_btn.setText("Pause Trading")
            self._pause_resume_btn.setStyleSheet(
                f"""
                QPushButton {{
                    background-color: {ELEVATED_BG};
                    color: {TEXT_PRIMARY};
                    border: 1px solid {BORDER};
                    border-radius: 8px;
                    font-weight: bold;
                    font-size: 13px;
                    padding: 8px 16px;
                }}
                QPushButton:hover {{ background-color: {PANEL_BG}; }}
                """
            )

        # Enable pause only when the bot is running and not already paused.
        # Resume only clears the GUI flag, so it is offered only for a pause
        # the GUI actually owns -- a breaker pause requires a restart.
        can_pause = self._bot_running and not self._bot_paused
        can_resume = self._bot_paused and getattr(
            self, "_gui_pause_owns_it", True)
        self._pause_resume_btn.setEnabled(can_pause or can_resume)
        self._act_pause_trading.setEnabled(can_pause)
        self._act_resume_trading.setEnabled(can_resume)

    # ===================================================================== #
    #  Central area (sidebar + stacked widget + bottom tabs)                 #
    # ===================================================================== #

    def _build_central_area(self) -> None:
        """Assemble the sidebar, stacked content pages, and bottom tab panel.

        When dry-run mode is active a prominent yellow banner is displayed
        across the full window width above all other content.
        """
        central = QWidget(self)
        self.setCentralWidget(central)

        # Wrap everything in a vertical layout so the dry-run banner can
        # span the full width above the sidebar + content columns.
        root_layout = QVBoxLayout(central)
        root_layout.setContentsMargins(0, 0, 0, 0)
        root_layout.setSpacing(0)

        # -- Dry-run banner (visible only when self._dry_run is True) -------
        if self._dry_run:
            banner = QLabel(
                "  DRY RUN \u2014 NO REAL ORDERS WILL BE PLACED  "
            )
            banner.setAlignment(Qt.AlignmentFlag.AlignCenter)
            banner.setStyleSheet(
                f"background-color: {_C.WARNING_YELLOW}; color: {DARK_BG}; "
                f"font-weight: bold; font-size: 11pt; padding: 4px 0;"
            )
            root_layout.addWidget(banner)

        # Horizontal container for sidebar + splitter
        h_container = QWidget(self)
        outer_layout = QHBoxLayout(h_container)
        outer_layout.setContentsMargins(0, 0, 0, 0)
        outer_layout.setSpacing(0)
        root_layout.addWidget(h_container, 1)  # stretch factor 1

        # -- Sidebar --------------------------------------------------------
        self._sidebar = Sidebar(self)
        self._sidebar.page_changed.connect(self._on_page_changed)
        # Hidden, not removed: _NAV_ITEMS positions ARE the page indices.
        self._sidebar.set_page_visible(_PAGE_PERMUTO, self._permuto_enabled)
        self._sidebar.set_page_visible(_PAGE_CIRCUIT, self._circuit_enabled)
        outer_layout.addWidget(self._sidebar)

        # -- Vertical splitter (top content / bottom tabs) ------------------
        self._splitter = QSplitter(Qt.Orientation.Vertical, self)
        self._splitter.setHandleWidth(3)
        self._splitter.setStyleSheet(
            f"""
            QSplitter::handle {{
                background-color: {BORDER};
            }}
            QSplitter::handle:hover {{
                background-color: {PRIMARY_GREEN};
            }}
            """
        )

        # Top area: stacked widget (65 %)
        self._stacked = QStackedWidget(self)
        self._dashboard = self._create_page_widget(
            DashboardWidget, "Dashboard", scrollable=True
        )
        self._stacked.addWidget(self._dashboard)                    # index 0
        self._chart = self._create_page_widget(ChartWidget, "Charts")
        self._stacked.addWidget(self._chart)                        # index 1
        self._order_panel = self._create_page_widget(OrderPanel, "Orders")
        self._stacked.addWidget(self._order_panel)                  # index 2
        self._order_book = self._create_page_widget(OrderBookWidget, "Order Book")
        self._stacked.addWidget(self._order_book)                   # index 3
        self._market_analysis = self._create_page_widget(           # index 4
            MarketAnalysisWidget, "Market Analysis", scrollable=True
        )
        self._stacked.addWidget(self._market_analysis)
        self._wallet_balances = self._create_page_widget(           # index 5
            WalletBalancesWidget, "Wallet Balances", scrollable=True
        )
        self._stacked.addWidget(self._wallet_balances)
        self._reports = self._create_page_widget(                   # index 6
            ReportsWidget, "Reports", scrollable=True
        )
        self._stacked.addWidget(self._reports)
        self._warp_widget = self._create_page_widget(               # index 7
            WarpWidget, "Warp Bridge"
        )
        self._stacked.addWidget(self._warp_widget)
        self._base_wallet_widget = self._create_page_widget(        # index 8
            BaseWalletWidget, "Base Wallet"
        )
        self._stacked.addWidget(self._base_wallet_widget)
        # [PERMUTO MASTER SWITCH] Index 9 is ALWAYS occupied, disabled or
        # not. The page indices are positional -- _PAGE_SETTINGS is 12
        # because Permuto is 9, Options 10 and Circuit 11 -- and the last
        # time that assumption slipped, the first-run "you have no config"
        # redirect opened a key-generation page instead of Settings. A
        # placeholder holds the slot; what it does not do is construct
        # PermutoWidget, whose __init__ calls refresh() and reads the
        # identity out of secrets.yaml.
        if self._permuto_enabled:
            self._permuto_widget = self._create_page_widget(     # index 9
                PermutoWidget, "Permuto"
            )
        else:
            self._permuto_widget = _placeholder_widget(
                "The Permuto market maker is switched off.\n"
                "Settings → Advanced → Subsystems"
            )
        self._stacked.addWidget(self._permuto_widget)
        # [OPTIONS] The options book's Off / Rehearse / Live switch. Index 10,
        # before Settings; inert until set_bridge() hands it config.yaml.
        self._options_widget = self._create_page_widget(            # index 10
            OptionsWidget, "Options"
        )
        self._stacked.addWidget(self._options_widget)
        # The toolbar switch repaints on the page's own refresh (every 2 s once
        # it has config.yaml), engine or no engine.
        options_page = self._unwrap(self._options_widget)
        if self._options_switch is not None:
            if hasattr(options_page, "status_changed"):
                options_page.status_changed.connect(self._options_switch.refresh)
            self._options_switch.refresh()
        # The indices are positional; a page that lands anywhere else means a
        # page was inserted above it without its constant moving with it.
        landed = self._stacked.indexOf(self._options_widget)
        if landed != _PAGE_OPTIONS:
            _log.error("[Options] page landed at index %d, not _PAGE_OPTIONS (%d)",
                       landed, _PAGE_OPTIONS)
        # [CIRCUIT] Index 11, before Settings. Built whether or not it is
        # switched on: construction asks nothing, so the switch can take
        # effect at once both ways, and the slot is held either way.
        self._circuit_widget = self._create_page_widget(            # index 11
            CircuitWidget, "Circuit", scrollable=True
        )
        self._stacked.addWidget(self._circuit_widget)
        circuit_page = self._unwrap(self._circuit_widget)
        if circuit_page is not None and hasattr(circuit_page, "set_enabled"):
            circuit_page.set_enabled(self._circuit_enabled)
        landed = self._stacked.indexOf(self._circuit_widget)
        if landed != _PAGE_CIRCUIT:
            _log.error("[Circuit] page landed at index %d, not _PAGE_CIRCUIT (%d)",
                       landed, _PAGE_CIRCUIT)
        self._settings_widget = self._create_page_widget(SettingsWidget, "Settings")
        self._stacked.addWidget(self._settings_widget)              # index 12
        settings_page = self._unwrap(self._settings_widget)
        if settings_page is not None and hasattr(
                settings_page, "permuto_enabled_changed"):
            settings_page.permuto_enabled_changed.connect(
                self._on_permuto_enabled_changed)
        if settings_page is not None and hasattr(
                settings_page, "options_switch_visible_changed"):
            settings_page.options_switch_visible_changed.connect(
                self._on_options_switch_visible_changed)
        if settings_page is not None and hasattr(
                settings_page, "circuit_enabled_changed"):
            settings_page.circuit_enabled_changed.connect(
                self._on_circuit_enabled_changed)
        self._splitter.addWidget(self._stacked)

        # Bottom area: tab widget (35 %)
        self._bottom_tabs = QTabWidget(self)
        self._bottom_tabs.setStyleSheet(
            f"""
            QTabWidget::pane {{
                background-color: {DARK_BG};
                border: 1px solid {BORDER};
                border-top: none;
            }}
            QTabBar::tab {{
                background-color: {PANEL_BG};
                color: {TEXT_SECONDARY};
                border: 1px solid {BORDER};
                border-bottom: none;
                padding: 4px 10px;
                margin-right: 1px;
                border-top-left-radius: 0px;
                border-top-right-radius: 0px;
                font-size: 11px;
                min-width: 60px;
            }}
            QTabBar::tab:selected {{
                background-color: {DARK_BG};
                color: {TEXT_PRIMARY};
                border-bottom: 2px solid {PRIMARY_GREEN};
            }}
            QTabBar::tab:hover {{
                color: {TEXT_PRIMARY};
                background-color: {ELEVATED_BG};
            }}
            """
        )
        self._bottom_tabs.addTab(
            _placeholder_widget("Live Configuration View"),
            "Configuration",
        )

        self._splitter.addWidget(self._bottom_tabs)

        # Default split ratio: 65 % top, 35 % bottom
        self._splitter.setStretchFactor(0, 65)
        self._splitter.setStretchFactor(1, 35)

        outer_layout.addWidget(self._splitter)

    def _nudge_engine_config_reload(self, saved_path: str) -> None:
        """[RELOAD] After a Save: write the reload flag and label honestly.

        Three truths the label can tell: the save reaches the running
        engine live (same config file, engine launched by this GUI); the
        engine runs a DIFFERENT config and the save does not reach it; or
        no engine is running and the file simply waits for the next start.
        """
        from pathlib import Path

        settings = self._settings_widget
        bridge = self._bridge

        def _note(text: str) -> None:
            if settings is not None and hasattr(settings, "note_reload_state"):
                settings.note_reload_state(text)

        if bridge is None or not hasattr(bridge, "request_config_reload"):
            _note("engine restart required to apply")
            return

        bridge.request_config_reload()
        # [LIVECFG] _on_config_reload_result checks the answer is about
        # THIS file: an engine on another config beside the same database
        # consumes the same flag.
        self._reload_saved_path = saved_path

        launched = getattr(bridge, "launched_config_path", None)
        running = bool(getattr(bridge, "engine_running_locally", False))
        if not running or launched is None:
            _note("no engine launched by this GUI -- an engine sharing this "
                  "config picks the save up live; otherwise it applies at "
                  "the next engine start")
            return
        try:
            same = Path(saved_path).resolve() == Path(launched).resolve()
        except OSError:
            same = False
        if same:
            # [LIVECFG] The engine answers in config_reload.result.json and
            # _on_config_reload_result replaces this with what it did.
            _note("sent to the running engine -- it applies the save at its "
                  "next heartbeat (usually within a minute)")
        else:
            _log.warning(
                "[RELOAD] save went to %s but the engine was launched with "
                "%s -- the save does NOT reach the running engine",
                saved_path, launched)
            _note(f"engine is running a DIFFERENT config ({launched}) -- "
                  "this save does NOT reach it; restart the engine on this "
                  "file")

    def _on_config_reload_result(self, result: dict) -> None:
        """[LIVECFG] Tell the Settings page what the engine did with a save.

        *result* is EngineBridge.read_config_reload_result(): ``status``
        "applied" / "deferred" / "rejected", ``error`` and
        ``restart_required``, the saved settings the running engine could
        not adopt.
        """
        from pathlib import Path

        settings = self._unwrap(self._settings_widget)
        if settings is None:
            return
        expected = getattr(self, "_reload_saved_path", None)
        answered = str(result.get("config_file", "") or "")
        if expected and answered and Path(answered).is_absolute():
            try:
                same = Path(answered).resolve() == Path(expected).resolve()
            except OSError:
                same = True
            if not same:
                if hasattr(settings, "note_reload_state"):
                    settings.note_reload_state(
                        f"the engine sharing this database runs a DIFFERENT "
                        f"config ({answered}) -- this save did NOT reach it")
                if hasattr(settings, "note_restart_required"):
                    settings.note_restart_required([])
                _log.warning("[LIVECFG] reload answered for %s, not the "
                             "saved %s", answered, expected)
                return
        status = str(result.get("status", ""))
        restart = [str(item) for item in result.get("restart_required", [])]
        if status == "rejected":
            text = ("the engine REJECTED this save and kept its previous "
                    "settings: " + (str(result.get("error", "")) or "see the "
                    "engine log"))
            restart = []
        elif status == "deferred":
            text = ("the engine applies this save once the Cancel All in "
                    "progress finishes")
        elif restart:
            text = "applied live, except the settings listed below"
        else:
            text = "applied live by the running engine"
        if hasattr(settings, "note_reload_state"):
            settings.note_reload_state(text)
        if hasattr(settings, "note_restart_required"):
            settings.note_restart_required(restart)
        _log.info("[LIVECFG] engine reload result: %s%s", status,
                 f" (restart-required: {', '.join(restart)})" if restart else "")

    def _on_restart_engine_for_settings(self) -> None:
        """[LIVECFG] Settings' Restart Engine button: stop this GUI's engine
        through the usual stop prompt (keep or cancel the resting offers),
        then start it on the saved config."""
        bridge = self._bridge
        if bridge is None:
            return
        if not self._engine_stop_is_ours():
            QMessageBox.information(
                self, "Restart Engine",
                "This GUI did not start the running engine, so it cannot "
                "restart it. Restart it where it was started.")
            return
        decision = self._decide_engine_stop(closing=False)
        if not decision.proceed:
            return
        if decision.policy is not None:
            bridge.stop_engine(offers_policy=decision.policy)
        else:
            bridge.stop_engine()
        if getattr(bridge, "engine_running_locally", False):
            # stop_engine() already reported why; do not start a second one.
            return
        bridge.start_engine()
        self._bot_running = bool(getattr(bridge, "engine_running_locally", True))
        self._bot_paused = False
        self._style_start_stop_button()
        self._style_pause_resume_button()
        settings = self._unwrap(self._settings_widget)
        if not self._bot_running:
            # start_engine() has reported why; the restart list still stands.
            if settings is not None and hasattr(settings, "note_reload_state"):
                settings.note_reload_state(
                    "the engine stopped but did NOT start again -- see the "
                    "error message, then use the Start button")
            return
        # The bridge's engine_launched has already run this; repeating it is
        # harmless, and covers a bridge without the signal.
        self._on_engine_launched()

    def _on_engine_launched(self) -> None:
        """[LIVECFG] Any engine start from this GUI (Start, Restart Engine,
        a venue switch): the new engine loads the saved config whole, so the
        restart list and any reload still waiting are answered by the start
        itself. The bridge retires that reload, so a late answer from the
        old engine is never shown."""
        from pathlib import Path

        settings = self._unwrap(self._settings_widget)
        if settings is None:
            return
        saved = getattr(self, "_reload_saved_path", None)
        launched = getattr(self._bridge, "launched_config_path", None)
        if saved and launched:
            try:
                same = Path(saved).resolve() == Path(launched).resolve()
            except OSError:
                same = True
            if not same:
                # The start ran another file; the last save still waits.
                return
        items = (list(settings.restart_required_items())
                 if hasattr(settings, "restart_required_items") else [])
        if items:
            # The launch can still fail a few seconds in (the bridge's
            # early-exit check): keep the list so _on_engine_start_failed
            # can put it back.
            self._restart_items_awaiting_start = (time.monotonic(), items)
        if hasattr(settings, "note_restart_required"):
            settings.note_restart_required([])
        if (saved or items) and hasattr(settings, "note_reload_state"):
            settings.note_reload_state("engine restarted on the saved config")

    #: [LIVECFG] How long after a Settings restart a startup failure is taken
    #: as that restart failing (the bridge reports early exits within ~3 s).
    _RESTART_FAILURE_WINDOW_S: Final[float] = 60.0

    def _restore_restart_items_after_failed_start(self) -> None:
        """[LIVECFG] A Settings restart whose engine then failed to start:
        put the restart list back and correct the success message."""
        pending = getattr(self, "_restart_items_awaiting_start", None)
        self._restart_items_awaiting_start = None
        if pending is None:
            return
        started_at, items = pending
        if time.monotonic() - started_at > self._RESTART_FAILURE_WINDOW_S:
            return
        settings = self._unwrap(self._settings_widget)
        if settings is None:
            return
        if hasattr(settings, "note_restart_required"):
            settings.note_restart_required(items)
        if hasattr(settings, "note_reload_state"):
            settings.note_reload_state(
                "the engine stopped but did NOT start again -- see the "
                "error message, then use the Start button")

    def _apply_appearance(self, prefs: dict) -> None:
        """[LIVECFG] Settings > Appearance, applied the moment it is saved."""
        bridge = self._bridge
        interval_s = prefs.get("chart_interval_s")
        if bridge is not None and interval_s and hasattr(
                bridge, "set_refresh_interval_ms"):
            bridge.set_refresh_interval_ms(int(interval_s) * 1000)
        if "show_grid" in prefs:
            show = bool(prefs["show_grid"])
            for widget in (getattr(self, "_chart", None),
                           getattr(self, "_order_book", None)):
                target = self._unwrap(widget)
                if target is not None and hasattr(target, "set_show_grid"):
                    target.set_show_grid(show)

    def _push_sizing_paths(self) -> None:
        """Hand the advisory calculator the bridge's CURRENT paths.

        Called at wiring time and again whenever Settings saves a config, so
        a switched config file is picked up.  The calculator is loaded by
        path out of the application bundle and cannot derive these from its
        own __file__.
        """
        bridge = getattr(self, "_bridge", None)
        if bridge is None:
            return
        try:
            cfg_path = bridge.config_service.path
        except Exception:          # bridge still starting up
            return
        db = str(getattr(bridge, "db_path", "") or "") or None
        cfg = str(cfg_path) if cfg_path and cfg_path.is_file() else None

        settings = self._unwrap(self._settings_widget)
        if settings is not None and hasattr(settings, "set_sizing_db_path"):
            settings.set_sizing_db_path(db)
        wallet = self._unwrap(self._wallet_balances)
        if wallet is not None and hasattr(wallet, "set_sizing_paths"):
            wallet.set_sizing_paths(cfg, db)

    def _start_config_watch(self, bridge: Any) -> None:
        """[CONFIG-WATCH] Watch the bridge's config.yaml for edits made outside the app."""
        from pathlib import Path

        try:
            from gui.services.config_watch import ConfigFileWatcher
        except Exception:  # noqa: BLE001 - the app runs on without it
            _log.exception("[CONFIG-WATCH] the config.yaml watcher could not start")
            return
        try:
            path: Path | None = Path(bridge.config_service.path)
        except Exception:  # noqa: BLE001 - a bridge without a config path
            path = None
        if self._config_watch is None:
            self._config_watch = ConfigFileWatcher(self)
            self._config_watch.changed_on_disk.connect(self._on_config_changed_on_disk)
            settings = self._settings_widget
            if settings is not None and hasattr(settings, "config_saved"):
                # A Save to another file moves the watch there. [review #267]
                # Told as a save, not a fresh look: what the file holds when
                # the signal arrives may already be another program's write.
                settings.config_saved.connect(self._config_watch.saved)
        # [review #267] Watched even while it is missing: one created or put
        # back outside the app is taken up when it appears.
        self._config_watch.watch(path)

    def _on_config_changed_on_disk(self, path: str) -> None:
        """[CONFIG-WATCH] config.yaml was edited outside the app: take it up as a Settings save.

        The Settings page shows the file (one with unsaved edits keeps them
        and says so), the bridge re-reads it, the running engine is asked to
        re-read it -- it applies what it can live, lists the rest for a
        restart, or rejects the file and keeps its settings -- and the
        options book restarts with its new settings, if they changed and load.
        """
        from pathlib import Path

        settings = self._unwrap(self._settings_widget)
        if settings is not None and hasattr(settings, "take_up_disk_change"):
            try:
                settings.take_up_disk_change(path)
            except Exception:  # noqa: BLE001 - the page keeps what it shows
                _log.exception("[CONFIG-WATCH] the Settings page could not re-read %s", path)
        bridge = self._bridge
        if bridge is not None and hasattr(bridge, "update_config_path"):
            try:
                bridge.update_config_path(path)
            except Exception:  # noqa: BLE001 - the engine nudge below still goes
                _log.exception("[CONFIG-WATCH] the bridge could not re-read %s", path)
        # [review #267] As after a save: a config.yaml that appeared after a
        # start without one gives the Wallet page's calculator its path.
        try:
            self._push_sizing_paths()
        except Exception:  # noqa: BLE001 - advisory only
            _log.exception("[CONFIG-WATCH] the sizing paths could not be updated")
        self._nudge_engine_config_reload(path)
        options_page = self._unwrap(getattr(self, "_options_widget", None))
        if options_page is not None and hasattr(options_page, "follow_disk_change"):
            try:
                options_page.follow_disk_change(Path(path))
            except Exception:  # noqa: BLE001 - the page says why; the app goes on
                _log.exception("[Options] page could not follow the edited config")

    def _follow_options_config(self, new_path: Any = None) -> None:
        """[OPTIONS] Settings saved a config: point the Options page at it."""
        from pathlib import Path

        options_page = self._unwrap(getattr(self, "_options_widget", None))
        if options_page is None or not hasattr(options_page, "attach") or not new_path:
            return
        try:
            options_page.attach(Path(str(new_path)), resume=False)
        except Exception:  # noqa: BLE001 - the page says why; the app goes on
            _log.exception("[Options] page could not follow the new config")

    @staticmethod
    def _create_page_widget(
        widget_class: Optional[type],
        fallback_label: str,
        scrollable: bool = False,
    ) -> QWidget:
        """Instantiate *widget_class* if available, otherwise return a
        placeholder.

        Parameters
        ----------
        widget_class : type | None
            The widget class to instantiate.  ``None`` when the module
            has not been created yet.
        fallback_label : str
            Label text for the placeholder widget.
        scrollable : bool
            If true, wraps the widget in a QScrollArea.

        Returns
        -------
        QWidget
            The instantiated widget or a placeholder.
        """
        if widget_class is not None:
            try:
                w = widget_class()
                if scrollable:
                    scroll = QScrollArea()
                    scroll.setWidgetResizable(True)
                    scroll.setWidget(w)
                    scroll.setStyleSheet("QScrollArea { border: none; background: transparent; }")
                    scroll._inner_widget = w  # type: ignore[attr-defined]
                    return scroll
                return w
            except Exception as exc:
                _log.warning("Failed to create widget %s: %s", widget_class, exc)
        return _placeholder_widget(f"{fallback_label} (not yet implemented)")

    # ===================================================================== #
    #  Status bar                                                            #
    # ===================================================================== #

    @staticmethod
    def _unwrap(widget: Optional[QWidget]) -> Optional[QWidget]:
        """Return the inner widget if *widget* is a QScrollArea wrapper."""
        if widget is not None and hasattr(widget, "_inner_widget"):
            return widget._inner_widget  # type: ignore[attr-defined]
        return widget

    def _build_status_bar(self) -> None:
        """Install the custom CHIA-branded status bar."""
        self._status_bar = StatusBar(self)
        self.setStatusBar(self._status_bar)

    # ===================================================================== #
    #  Keyboard shortcuts                                                    #
    # ===================================================================== #

    def _setup_keyboard_shortcuts(self) -> None:
        """Register global keyboard shortcuts.

        Ctrl+Q  -- Quit (also in File menu)
        Ctrl+1  -- Dashboard page
        Ctrl+2  -- Charts page
        Ctrl+3  -- Orders page
        Ctrl+4  -- Order Book page
        Ctrl+5  -- Settings page
        F11     -- Toggle full screen
        Ctrl+B  -- Toggle sidebar
        Space   -- Play/Pause Market Maker Bot
        Ctrl+X  -- Emergency Cancel All Orders
        Esc     -- Jump back to Dashboard
        """
        # Page switching: Ctrl+1 through Ctrl+5
        for index in range(5):
            action = QAction(self)
            action.setShortcut(QKeySequence(f"Ctrl+{index + 1}"))
            action.triggered.connect(
                lambda checked, idx=index: self._switch_page(idx)
            )
            self.addAction(action)

        # Space -> Start/Stop Bot
        play_action = QAction(self)
        play_action.setShortcut(QKeySequence("Space"))
        play_action.triggered.connect(self._on_start_stop)
        self.addAction(play_action)

        # Ctrl+X -> Cancel All Orders
        cancel_action = QAction(self)
        cancel_action.setShortcut(QKeySequence("Ctrl+X"))
        cancel_action.triggered.connect(self._on_emergency_cancel)
        self.addAction(cancel_action)

        # Esc -> Jump to Dashboard
        esc_action = QAction(self)
        esc_action.setShortcut(QKeySequence("Esc"))
        esc_action.triggered.connect(lambda: self._switch_page(0))
        self.addAction(esc_action)

    def _on_emergency_cancel(self) -> None:
        """Globally trigger cancel all offers if the bot is running."""
        try:
            if self._bot_running and self._order_panel:
                self._order_panel.cancel_all_requested.emit()
        except Exception:
            pass

    def _switch_page(self, index: int) -> None:
        """Switch both the stacked widget and the sidebar selection.

        Parameters
        ----------
        index : int
            Zero-based page index.
        """
        # Defence in depth behind Sidebar's own guard: a hidden page has no
        # nav entry to show the selection, so landing on one strands the
        # operator on a screen with nothing highlighted.
        if not self._sidebar.is_page_visible(index):
            index = _PAGE_DASHBOARD
        self._stacked.setCurrentIndex(index)
        self._sidebar.select_page(index)

    def open_settings_page(self) -> None:
        """Navigate to the Settings page.

        This is used by first-run onboarding code to direct users to
        configuration without relying on private page-index internals.
        """
        self._switch_page(_PAGE_SETTINGS)

    # ===================================================================== #
    #  Timers                                                                #
    # ===================================================================== #

    def _setup_timers(self) -> None:
        """Create the 1-second status timer and 5-second metrics timer."""

        # 1-second timer: PnL, block height, uptime, clock
        self._status_timer = QTimer(self)
        self._status_timer.setInterval(_STATUS_INTERVAL_MS)
        self._status_timer.timeout.connect(self._on_status_tick)
        self._status_timer.start()

        # 5-second timer: full metrics pull from Prometheus
        self._metrics_timer = QTimer(self)
        self._metrics_timer.setInterval(_METRICS_INTERVAL_MS)
        self._metrics_timer.timeout.connect(self._on_metrics_tick)
        self._metrics_timer.start()

    # ===================================================================== #
    #  Timer slots                                                           #
    # ===================================================================== #

    def _on_status_tick(self) -> None:
        """Called every second to update toolbar / status bar readouts."""
        # Uptime
        elapsed: float = time.monotonic() - self._start_time
        hours, remainder = divmod(int(elapsed), 3600)
        minutes, seconds = divmod(remainder, 60)
        self._uptime_label.setText(f"Uptime: {hours:02d}:{minutes:02d}:{seconds:02d}")

        # Clock and memory in the status bar
        self._status_bar.refresh_clock_and_memory()

    def _on_metrics_tick(self) -> None:
        """Called every 5 seconds as a fallback metrics refresh.

        When the EngineBridge is wired (via set_bridge), the bridge's own
        data_updated signal drives all widget updates through _on_bridge_data.
        This timer serves only as a keep-alive check when no bridge is set.
        """
        if self._bridge is not None:
            # Bridge handles metrics delivery; nothing to do here.
            return

        # No bridge connected -- status bar shows stale/placeholder data.
        pass

    # ===================================================================== #
    #  Slot handlers                                                         #
    # ===================================================================== #

    def _on_page_changed(self, index: int) -> None:
        """Respond to sidebar page-change signal."""
        self._stacked.setCurrentIndex(index)

    def _on_connect(self) -> None:
        """Handle File > Connect to Engine.

        Starts the bridge's metrics polling timer so the GUI
        receives live data from the running C++ engine.
        """
        if self._bridge is not None:
            if not self._bridge._master_timer.isActive():
                self._bridge._master_timer.start()
                _log.info("Reconnected to engine metrics polling.")
            ui_timer = getattr(self._bridge, "_ui_timer", None)
            if ui_timer is not None and not ui_timer.isActive():
                ui_timer.start()
        self._connected = True
        self._conn_dot.setStyleSheet(f"color: {PRIMARY_GREEN}; font-size: 18px;")
        self._conn_label.setText("Connected")
        self._act_connect.setEnabled(False)
        self._act_disconnect.setEnabled(True)

    def _on_disconnect(self) -> None:
        """Handle File > Disconnect from Engine.

        Stops the bridge's metrics polling timer.  The C++ engine
        continues to run independently; only the GUI feed is paused.
        """
        if self._bridge is not None:
            if self._bridge._master_timer.isActive():
                self._bridge._master_timer.stop()
                _log.info("Disconnected from engine metrics polling.")
            ui_timer = getattr(self._bridge, "_ui_timer", None)
            if ui_timer is not None and ui_timer.isActive():
                ui_timer.stop()
        self._connected = False
        self._conn_dot.setStyleSheet(f"color: {LOSS_RED}; font-size: 18px;")
        self._conn_label.setText("Disconnected")
        self._act_connect.setEnabled(True)
        self._act_disconnect.setEnabled(False)

    # ------------------------------------------------------------------
    # Per-venue trading switches
    # ------------------------------------------------------------------

    def _sync_dexie_intent_from_engine(self) -> None:
        """Adopt the engine's actual posting state as our initial intent.

        [review] EngineBridge.initialise() auto-starts the C++ engine without
        creating pause.flag, so a freshly opened GUI attaches to an engine
        that is already trading -- while this intent defaulted to False and
        the switch read DEXIE OFF. A control that says OFF over a live book
        is the failure this design was chosen to avoid, arriving through its
        own initial value.

        Runs once, on the first tick that can see the engine.
        """
        if self._dexie_intent_synced or self._bridge is None:
            return
        try:
            svc = self._bridge.metrics_service
            # [v0.10.1 field report] Only sync from a scrape the engine has
            # actually WRITTEN ITS GATES INTO. The metrics endpoint comes up
            # before the first cycle publishes the gate family, and a scrape
            # from that window returns an empty reason set -- which this
            # read as "posting ungated, therefore trading" and adopted
            # intent ON. The real gauges then arrived carrying the
            # operator's own pause, and the switch opened showing DEXIE
            # BLOCKED over an intent nobody had expressed. Absence of the
            # family is absence of evidence; wait for the next tick.
            if not svc.posting_gates_published():
                return
            reasons = svc.posting_gate_reasons()
        except Exception:  # noqa: BLE001 - try again on the next tick
            return
        self._dexie_intent_synced = True
        # Posting ungated means it IS trading, whatever we assumed.
        self._dexie_desired_on = not (reasons - {"dry_run"})

        # [startup state] An explicit Settings request outranks the adopted
        # intent -- but it is a REQUEST, applied through the same gates as a
        # click, and refused the same way. Applied here because this is the
        # first moment the gates are real rather than guessed.
        if self._startup_dexie in ("on", "off"):
            want_on = self._startup_dexie == "on"
            if want_on == self._dexie_desired_on:
                _log.info("[startup] dexie already %s; nothing to apply",
                          "on" if want_on else "off")
            else:
                inputs = self._gather_dexie()
                from gui.services.venue_control import may_turn_off, may_turn_on
                allowed, reason = (may_turn_on(inputs) if want_on
                                   else may_turn_off(inputs))
                if allowed:
                    _log.info("[startup] applying dexie startup state: %s",
                              self._startup_dexie)
                    self._on_dexie_toggle(want_on)
                else:
                    self._on_switch_refused(
                        "startup state 'dexie: on' refused: %s" % reason)

    def _gather_dexie(self) -> SwitchInputs:
        """What the dexie switch is allowed to claim right now.

        Gates come from the engine's OWN posting-gate family rather than
        being recomputed here, so the switch reports the gate the engine is
        actually applying. `gui` is excluded because that IS this switch --
        treating our own pause as a protection gate would make the switch
        permanently unable to turn itself back on. `dry_run` is excluded
        because it is a mode, not a fault.
        """
        import time as _time
        gates: set[str] = set()
        if not self._bot_running:
            if self._engine_analyzing:
                # The process is up and running its startup analysis --
                # "Analyzing" clears _bot_running, but "the engine is not
                # running" would be false. The chip says starting.
                gates.add("starting")
            elif (self._dexie_desired_on
                    and not self._dexie_intent_synced
                    and self._startup_dexie == "on"
                    and _time.monotonic() - self._gui_started_at < 90.0):
                # [STARTINTENT] Boot window of a stored ON request: the
                # bridge auto-launch is imminent or in flight. Bounded so a
                # launch that never lands stops reading "starting".
                gates.add("starting")
            else:
                gates.add("engine_down")
        else:
            try:
                if self._bridge is not None:
                    svc = self._bridge.metrics_service
                    if (hasattr(svc, "posting_gates_published")
                            and not svc.posting_gates_published()):
                        # [STARTINTENT] The metrics endpoint comes up before
                        # the first cycle publishes the gate family, and an
                        # empty scrape from that window is evidence of
                        # STARTING, not of "nothing gates posting" -- the
                        # same trap the intent sync learned in v0.10.1.
                        gates.add("starting")
                        reasons = set()
                    else:
                        reasons = (svc.posting_gate_reasons() - {"dry_run"})
                    # [review] `gui` is only OUR pause while this switch is
                    # OFF. With intent ON, a gui gate means something ELSE
                    # paused posting -- the Pause/Resume button, which still
                    # exists -- and dropping it unconditionally left the
                    # switch showing DEXIE ON over a paused Step 8.
                    if not self._dexie_desired_on:
                        reasons -= {"gui"}
                    gates |= reasons
            except Exception:  # noqa: BLE001 - a stale read must not arm it
                # Fail CLOSED: if the gate state cannot be read we do not
                # know whether a breaker holds, and guessing "clear" is how
                # a switch turns trading on over a tripped one.
                gates.add("breaker")

        book_empty = self._dexie_book_is_empty()
        if book_empty:
            # A confirmed-flat book retires the cancel-all latch --
            # including the persisted copy that survives GUI restarts.
            if self._dexie_cancel_all_pending and self._bridge is not None:
                if hasattr(self._bridge, "clear_cancel_all_pending"):
                    self._bridge.clear_cancel_all_pending()
            self._dexie_cancel_all_pending = False
            for panel in (self._order_panel, self._tab_order_panel):
                target = self._unwrap(panel)
                if target is not None and hasattr(target, "set_cancel_all_pending"):
                    target.set_cancel_all_pending(False)
        elif self._dexie_cancel_all_pending:
            # [review #22] Gate ANY on -- including the startup arm --
            # while a cancel-all is genuinely unconfirmed. (No longer
            # inferred from book shape: a routine TTL drain also leaves
            # the book non-empty and must not read as "still confirming".)
            gates.add("cancels_pending")

        # [review #9] Intent OFF but the engine's PUBLISHED gates show
        # nothing holding Step 8 past the grace period: our pause never
        # landed. Never claimed while the family is unpublished.
        posting_ungated = False
        if (not self._dexie_desired_on and self._bot_running
                and self._bridge is not None
                and _time.monotonic() - self._dexie_off_at > 30.0):
            try:
                svc = self._bridge.metrics_service
                if svc.posting_gates_published():
                    posting_ungated = not (
                        svc.posting_gate_reasons() - {"dry_run"})
            except Exception:  # noqa: BLE001 - a gap is not evidence
                posting_ungated = False

        drain_failing = False
        if self._bridge is not None:
            try:
                svc = self._bridge.metrics_service
                if hasattr(svc, "drain_failing"):
                    drain_failing = bool(svc.drain_failing())
            except Exception:  # noqa: BLE001
                drain_failing = False

        ttl_blocks = 0
        if self._bridge is not None:
            try:
                cfg = self._bridge.config_service.get_full_config() or {}
                ttl_blocks = int(
                    (cfg.get("strategy") or {}).get("offer_ttl_blocks", 0)
                    or 0)
            except Exception:  # noqa: BLE001 - default phrasing applies
                ttl_blocks = 0

        return SwitchInputs(
            desired_on=self._dexie_desired_on,
            gates=frozenset(gates),
            book_is_empty=book_empty,
            resting_count=self._dexie_pending_count(),
            drain_failing=drain_failing,
            cancel_all_pending=self._dexie_cancel_all_pending,
            posting_ungated=posting_ungated,
            ttl_blocks=ttl_blocks,
        )

    def _dexie_pending_count(self) -> float:
        """Our resting-offer count, or -1.0 when nothing can say."""
        if self._bridge is None:
            return -1.0
        try:
            svc = self._bridge.metrics_service
            if not svc.has_data():
                return -1.0
            # [review #14] Same guard as _dexie_book_is_empty: before the
            # first heartbeat the xop_offers family carries no samples,
            # and the 0.0 default would render "0 resting" over a
            # reconciliation-adopted book. Unpublished means unknown.
            if (hasattr(svc, "offers_published")
                    and not svc.offers_published()):
                return -1.0
            return float(svc.get_offers_summary().get("pending", -1.0))
        except Exception:  # noqa: BLE001
            return -1.0

    def _dexie_book_is_empty(self) -> bool:
        """Whether anything of ours is still resting on dexie.

        Unknown counts as NOT empty. A secure cancel settles on chain, so the
        honest default while we cannot see the book is that an offer may
        still be takeable -- which shows STOPPING rather than a false OFF.
        """
        if self._bridge is None:
            # [review round 11] Unknown, NOT empty. Dexie offers rest on
            # chain and survive this process, so "no bridge yet" is an
            # absence of evidence -- exactly what the docstring above says
            # must not read as an empty book. In production this is a
            # startup transient (set_bridge() lands right after
            # construction); while it lasts, STOPPING is the honest state.
            return False
        try:
            svc = self._bridge.metrics_service
            # [review] A DISCONNECTED metrics service does not raise: every
            # gauge defaults to 0.0, so pending==0 rendered as DEXIE OFF over
            # a book that may still be takeable -- contradicting the
            # unknown-is-not-empty contract three lines below. Connectivity
            # has to be established before zero means anything.
            if not svc.has_data():
                return False
            # [review #14] The xop_offers children are added lazily on the
            # first heartbeat now; a scrape without them is an engine that
            # has not yet LOOKED, and its zero must not read as flat.
            if hasattr(svc, "offers_published") and not svc.offers_published():
                return False
            pending = svc.get_offers_summary()
            return float(pending.get("pending", 0.0)) <= 0.0
        except Exception:  # noqa: BLE001
            # Unknown counts as NOT empty. A secure cancel settles on chain,
            # so while we cannot see the book the honest reading is that an
            # offer may still be takeable -- which shows STOPPING rather than
            # a false OFF.
            return False

    def _gather_permuto(self) -> SwitchInputs:
        # [PERMUTO MASTER SWITCH] Before the try, and that placement is the
        # whole point. The identity probe below maps EVERY exception to
        # "not_registered", so a sentinel raised from the factory would be
        # swallowed and the chip would tell the operator their key is not
        # registered with a venue they switched off. It also has to be
        # before the read itself: this runs on every bridge tick, and the
        # read it skips is an open() plus a full YAML parse of secrets.yaml
        # several times a minute for a subsystem that is not running.
        if not getattr(self, "_permuto_enabled", True):
            return SwitchInputs(
                desired_on=False,
                gates=frozenset({"disabled"}),
                book_is_empty=True,
                book_observed=False,
                # Nothing of ours can be resting, because nothing of ours
                # was ever started this session.
                book_verified=True,
            )
        gates: set[str] = set()
        try:
            from gui.widgets.permuto import _default_identity_factory

            info = _default_identity_factory().info()
            if not info.registered:
                gates.add("not_registered")
        except Exception:  # noqa: BLE001 - no identity is a normal state
            gates.add("not_registered")

        # [review] A tick that cannot trade is a gate, not a green light.
        #
        # `not_wired` was removed on the premise that owning a QuoteRunner
        # guarantees a usable session. Nothing enforced that premise, and it
        # was false: the live session was built with an empty token and every
        # tick came back "blocked" while this painted PERMUTO ON. The session
        # bootstrap fixes the cause; this makes the switch stop asserting
        # something it never checked.
        if self._permuto_last_blocked:
            if self._permuto_last_action == "starting":
                gates.add("starting")
            elif self._permuto_last_action in ("blocked", ""):
                gates.add("blocked")
            else:
                gates.add("not_quoting")

        # The runner is the authority on its own book: it reports empty only
        # once a cancel has been acknowledged, so a stop in flight keeps the
        # switch on STOPPING rather than claiming OFF.
        #
        # [review] With NO runner the book is UNVERIFIED, and unverified is
        # reported as empty here on purpose.
        #
        # Permuto orders rest at a REMOTE venue and outlive this process -- a
        # crash, a kill, a power loss or a failed cancel all leave them there
        # -- so a fresh GUI has genuinely not checked. But feeding that
        # uncertainty in as `book_is_empty=False` makes may_turn_on() refuse
        # with `cancels_pending`, which would mean a fresh GUI could NEVER arm
        # Permuto. That is worse than the claim it fixes, because arming is
        # precisely what resolves the uncertainty: the first tick calls
        # open_orders() and reconcile() adopts whatever is really there.
        #
        # So the switch stays armable and the PROMISE is what gets corrected
        # -- see VenueSwitch._tooltip_for, which no longer tells a Permuto
        # operator that nothing is resting when nothing has looked.
        # [review #5] Recorded ON with no runner is a held gate, not a
        # green light: the deferred start has no convergence leg, so until
        # the operator flips OFF/ON the quoting loop does not exist.
        if self._permuto_desired_on and self._permuto_runner is None:
            gates.add("not_running")

        book_empty = (self._permuto_runner.book_is_empty()
                      if self._permuto_runner is not None else True)
        # [review #22/#28] Permuto's stop-in-flight IS cancel-backed (the
        # runner reports empty only once its cancel is acknowledged), so
        # the gate and the runner-observed marker are both accurate here.
        if (self._permuto_runner is not None and not book_empty
                and not self._permuto_desired_on):
            gates.add("cancels_pending")

        return SwitchInputs(
            desired_on=self._permuto_desired_on,
            gates=frozenset(gates),
            book_is_empty=book_empty,
            book_observed=self._permuto_runner is not None,
            book_verified=(self._permuto_runner is not None
                           or self._permuto_book_confirmed_empty),
        )

    def _on_switch_refused(self, reason: str) -> None:
        """Say why, in the status bar and in the log.

        A switch that snaps back without explanation teaches the operator
        that the control is unreliable rather than that something is holding
        it.
        """
        self.statusBar().showMessage("Refused: %s" % reason, 8000)
        _log.warning("[GUI] venue switch refused: %s", reason)

    def _on_dexie_toggle(self, want_on: bool) -> None:
        # [STARTINTENT] Any explicit toggle -- an operator click or the
        # startup application itself -- supersedes the stored startup
        # request: a pre-sync click must never be overridden when the gates
        # publish, and a consumed request must not keep claiming "starting".
        self._startup_dexie = ""
        if want_on:
            self._dexie_desired_on = True
            if (self._dexie_cancel_all_pending
                    and not self._dexie_book_is_empty()):
                # Intent recorded; plumbing deferred. The chip shows
                # "blocked: previous stop still confirming" and
                # _refresh_venue_switches() resumes once the book is flat.
                self._dexie_resume_deferred = True
                # [review #6] A dead engine can never confirm the
                # cancel-all, so this latch would hold forever. Start it
                # PAUSED: pause.flag keeps Step 8 off, the fast poll
                # consumes cancel_all.flag, the TTL sweep drains, and the
                # deferred resume applies once the book is provably flat.
                if self._bridge is not None:
                    # [R2 review #11] Pause UNCONDITIONALLY, not only when
                    # starting a downed engine: intent can be adopted OFF
                    # via a non-gui gate with the engine running and no
                    # pause.flag on disk -- without this, the deferred
                    # resume holds nothing the moment that gate clears.
                    # Idempotent when the flag already exists.
                    self._bridge.pause_trading()
                    if not self._bot_running:
                        self._bridge.start_engine()
                self._refresh_venue_switches()
                return
            if self._bridge is not None and not self._bot_running:
                self._bridge.start_engine()
            if self._bridge is not None:
                self._bridge.resume_trading()
        else:
            # [STOPDRAIN v0.10.7] OFF means "no new offers", immediately --
            # and ONLY that. The resting book is not force-cancelled: the
            # engine's TTL sweep (which now runs while paused) drains it
            # within ~19 minutes, and the chip shows the countdown. Cancel
            # All is the explicit immediate version. Risk paths (peg
            # suspension, pair disable, dead man's switch) still cancel
            # instantly -- this is the OPERATOR's routine stop, not an
            # emergency.
            if self._bridge is not None:
                self._bridge.pause_trading()
            self._dexie_desired_on = False
            # [review #16] An explicit stop cancels any queued resume, and
            # stamps the grace window for the posting_ungated check.
            self._dexie_resume_deferred = False
            import time as _time
            self._dexie_off_at = _time.monotonic()
        self._refresh_venue_switches()

    def _on_dexie_cancel_all(self) -> None:
        """[STOPDRAIN] The operator wants the book gone now, not by TTL."""
        if self._bridge is None:
            self._on_switch_refused(
                "cannot cancel: the engine bridge is not connected")
            return
        # [review #16] Latch and message only on a SUCCESSFUL flag write,
        # and never claim on-chain progress an absent engine cannot make.
        if not self._bridge.cancel_all_offers():
            return  # bridge already surfaced the error
        self._dexie_cancel_all_pending = True
        for panel in (self._order_panel, self._tab_order_panel):
            target = self._unwrap(panel)
            if target is not None and hasattr(target, "set_cancel_all_pending"):
                target.set_cancel_all_pending(True)
        if hasattr(self._bridge, "mark_cancel_all_pending"):
            # [review #8] Persisted beside the DB so a GUI restart during
            # the confirm window re-adopts the latch.
            self._bridge.mark_cancel_all_pending()
        if self._bot_running:
            self.statusBar().showMessage(
                "Cancel-all sent to the engine -- offers die when the "
                "cancel spends confirm on chain.", 8000)
        else:
            self.statusBar().showMessage(
                "Cancel-all queued -- the engine is not running; it "
                "applies the moment one starts.", 8000)

    def _apply_permuto_startup_state(self) -> None:
        """Apply 'Permuto: On at startup' -- once, through the click path.

        Scheduled shortly after construction rather than run inline, so the
        page and identity plumbing exist. A refusal (unregistered identity
        being the common one) lands in the status bar exactly as a clicked
        refusal would, and the switch stays honestly OFF. This is the reboot
        story for the contest week: a machine that comes back mid-Tuesday
        re-arms itself instead of resting a cancelled book until a human
        notices.
        """
        # BEFORE the one-shot latch, so a master switch flipped off inside
        # the 1500 ms window also neutralises a timer already scheduled.
        if not getattr(self, "_permuto_enabled", True):
            return
        if self._startup_permuto_applied:
            return
        self._startup_permuto_applied = True
        if self._startup_permuto != "on" or self._permuto_desired_on:
            return
        # [R2 review #17] Unconditional, like a click: a held gate RECORDS
        # the intent and defers the start, with the chip naming the gate
        # -- the startup wish is held, not dropped. (The toggle refreshes
        # the switches itself.)
        _log.info("[startup] applying permuto startup state: on")
        self._on_permuto_toggle(True)

    def _tell_permuto_page_quoting(self, live: bool) -> None:
        """Keep the page's close control in step with the loop.

        Wrapped because the page is created lazily and an older build may
        not have the setter; a missing close control must never break the
        toggle path that starts and stops trading.
        """
        page = getattr(self, "_permuto_widget", None)
        setter = getattr(page, "set_quoting_live", None)
        if callable(setter):
            try:
                setter(live)
            except Exception:  # noqa: BLE001 - cosmetic, never fatal
                _log.debug("permuto: could not update the close control")

    def _on_permuto_toggle(self, want_on: bool) -> None:
        # [PERMUTO MASTER SWITCH] The ON branch only. venue_control's first
        # rule is that nothing may stand between an operator and stopping,
        # and disabling the subsystem is exactly when a stop is most needed
        # -- this method is the stop path the disable handler itself calls.
        if want_on and not getattr(self, "_permuto_enabled", True):
            self._on_switch_refused(
                "the Permuto market maker is switched off in "
                "Settings > Advanced")
            return
        if want_on:
            # [INTENT v0.10.7] The slider records intent unconditionally;
            # the START is what gates. With the widget no longer refusing
            # clicks, starting here despite a held gate would authenticate
            # and place against a venue the operator was just told is
            # blocked (and, in tests, would reach the real network -- the
            # sealed-identity lesson). The chip names the gate; flipping
            # OFF/ON after fixing it starts cleanly.
            from gui.services.venue_control import may_turn_on
            allowed, reason = may_turn_on(self._gather_permuto())
            self._permuto_desired_on = True
            if not allowed:
                _log.info("permuto intent ON recorded; start deferred: %s",
                          reason)
                self._refresh_venue_switches()
                return
            # [review] The inverse of the close guard. Starting here while
            # a close worker is in flight opens a second session for the
            # same identity, and the two invalidate each other's tokens --
            # the close being the one that must not lose that fight.
            page = self._unwrap(getattr(self, "_permuto_widget", None))
            in_flight = getattr(page, "close_in_flight", None)
            if callable(in_flight) and in_flight():
                self._permuto_desired_on = False
                self._on_switch_refused(
                    "a position close is in flight; quoting would open a "
                    "second venue session and invalidate its token")
                self._refresh_venue_switches()
                return
            if self._permuto_runner is None:
                try:
                    self._permuto_runner = self._make_permuto_live()
                except Exception as exc:  # noqa: BLE001
                    self._on_switch_refused(
                        "could not start Permuto quoting: %s" % exc)
                    return
                self._permuto_runner.ticked.connect(self._on_permuto_tick)
                self._permuto_runner.stopped.connect(self._on_permuto_stopped)
            # [review round 11] Seed the non-trading latch BEFORE starting.
            # desired_on flips true here, and without the seed the very next
            # refresh painted PERMUTO ON while the first authentication,
            # account read and placement had not happened -- the same
            # green-over-nothing this latch exists to prevent, arriving
            # through its own initial value. The first quote/hold tick
            # clears it, exactly like every later recovery.
            self._permuto_last_blocked = True
            self._permuto_last_action = "starting"
            self._permuto_runner.start()
            self._permuto_desired_on = True
            # The loop now owns a venue session; the page's close control
            # must not open a second one for the same identity.
            self._tell_permuto_page_quoting(True)
        else:
            # Ask it to stop. The switch stays STOPPING until the worker's
            # cancel is acknowledged -- off means flat, and the acknowledgement
            # is what makes that true rather than merely intended.
            self._permuto_desired_on = False
            # [release review] Clear the blocked latch on an operator stop.
            # It is written ONLY by the tick handler, so a stop during a
            # blocked spell -- the Sunday pause being the guaranteed one --
            # froze it True with no ticks left to clear it, and every later
            # arm attempt was refused until the GUI restarted. The next
            # session re-derives it from its own first tick.
            self._permuto_last_blocked = False
            self._permuto_last_action = ""
            if self._permuto_runner is not None:
                self._permuto_runner.stop()
        self._refresh_venue_switches()

    def _on_permuto_enabled_changed(self, enabled: bool) -> None:
        """The Settings > Advanced master switch moved.

        OFF is a venue STOP before it is a UI change, and the order is
        load-bearing. Permuto orders rest at a remote venue and outlive this
        process; the clean-stop path also DISARMS the venue-side scheduled
        cancel once its own cancel_all reports success. So hiding the page
        and the switch over a book that did not actually go away would take
        the operator's last in-process way to retract it AND the venue-side
        net underneath it -- the 2026-08-25 "OFF over a live book" incident,
        replayed on a leveraged venue. Nothing is hidden until the book is
        confirmed gone, and if the cancel fails the switch stays put.

        ON cannot be applied here at all. The toolbar switch and the page
        are built during window construction, and the sidebar and stack
        indices are positional, so a session that started without them has
        nowhere to put them. The operator is told to restart rather than
        left looking for a control that will not appear.
        """
        if enabled:
            if self._permuto_built:
                # Built this session and merely hidden -- put it back.
                self._permuto_enabled = True
                self._set_permuto_surfaces_visible(True)
                _log.info("[Permuto] subsystem re-enabled")
                self.statusBar().showMessage(
                    "Permuto market maker enabled.", 6000)
            else:
                # The ORDINARY path now that the subsystem is off by
                # default, so a transient status-bar line is not enough:
                # the operator ticks a box, nothing appears, and the
                # reasonable conclusion is that the setting is broken.
                _log.info("[Permuto] enable stored; applies at next start")
                self.statusBar().showMessage(
                    "Permuto will be enabled the next time XOPTrader "
                    "starts.", 10000)
                QMessageBox.information(
                    self,
                    "Restart to enable Permuto",
                    "Permuto is enabled and the setting is saved, but its "
                    "toolbar switch and page are built when XOPTrader "
                    "starts -- so they appear the next time you launch it.",
                )
            return

        # -- OFF -----------------------------------------------------------
        # [review] A close worker owns the venue session and CANNOT be
        # joined away: stop_background_work gives it CLOSE_JOIN_MS and then
        # deliberately abandons the thread rather than terminate it mid
        # order. Hiding the page over that would take away the operator's
        # close control while their close is still on the wire, and a later
        # re-enable could open a second session for the same identity --
        # the alternating-401 failure _on_permuto_toggle already refuses
        # arming for, arriving from the other side.
        page = self._unwrap(self._permuto_widget)
        in_flight = getattr(page, "close_in_flight", None)
        if callable(in_flight) and in_flight():
            self._revert_permuto_enabled(True)
            self._on_switch_refused(
                "a position close is in flight; wait for it to finish "
                "before switching the Permuto subsystem off")
            return

        # [review] is_running(), not "a runner object exists". An ordinary
        # toolbar stop leaves the object assigned after its thread has
        # finished, so testing for existence alone showed a "session is
        # live" confirmation -- and ran the whole live-stop path -- over a
        # venue that had been flat for hours.
        runner = self._permuto_runner
        running = runner is not None and bool(
            getattr(runner, "is_running", lambda: True)())
        if running:
            reply = QMessageBox.question(
                self,
                "Stop Permuto?",
                "A Permuto session is live. Switching the subsystem off "
                "will stop it and cancel every resting order first, which "
                "can take up to 30 seconds.\n\nContinue?",
                QMessageBox.StandardButton.Yes
                | QMessageBox.StandardButton.No,
                QMessageBox.StandardButton.No,
            )
            if reply != QMessageBox.StandardButton.Yes:
                self._revert_permuto_enabled(True)
                return

            # may_turn_off is unconditional by design; this is the same stop
            # an operator click performs.
            self._on_permuto_toggle(False)
            # [review] Take the verdict from join() itself. stop() only sets
            # a flag; the cancel runs on the worker thread and its result
            # comes back through a QUEUED signal -- queued to the very event
            # loop join() blocks. Reading book_is_empty() straight after a
            # blocking join therefore saw the pre-stop value, and a clean
            # cancel was reported as a book still resting. join() now
            # records the worker's own final outcome before returning it.
            flat = False
            try:
                flat = bool(runner.join())
            except Exception:  # noqa: BLE001
                _log.exception("[Permuto] session did not stop cleanly")

            if not flat:
                _log.warning("[Permuto] refusing to hide the subsystem: the "
                             "book is not confirmed empty")
                self._revert_permuto_enabled(True)
                QMessageBox.warning(
                    self,
                    "Permuto is still exposed",
                    "The session stopped but its cancel was not confirmed, "
                    "so orders may still be resting at the venue. The "
                    "Permuto switch and page have been left in place so you "
                    "can close the position. Try again once the book is "
                    "flat.",
                )
                return

        self._permuto_enabled = False
        # [review] DISCARD THE SESSION. join() fences the client with
        # halt_placements(), and that fence is permanent -- it exists so a
        # tick already on the wire cannot resurrect the book after the final
        # cancel. Keeping the object meant the next arm found
        # `_permuto_runner is not None`, skipped building a fresh one, and
        # started the halted client, so every batch_upsert came back
        # "placements halted for shutdown". Dropping it costs nothing: the
        # next arm builds a session, which is what arming means.
        self._permuto_runner = None
        # A pending startup arm must not fire into a subsystem being torn
        # down; _apply_permuto_startup_state also checks the flag.
        self._startup_permuto = "off"
        # A hidden page whose 5-second markets timer still runs is still
        # making requests to the venue -- and its polling button must read
        # off too, or the page claims to be polling a venue it has stopped
        # talking to. suspend_for_disabled_subsystem does both; the
        # fallback covers a placeholder or an older page object.
        for method in ("suspend_for_disabled_subsystem",
                       "stop_background_work"):
            fn = getattr(page, method, None)
            if callable(fn):
                try:
                    fn()
                except Exception:  # noqa: BLE001
                    _log.exception(
                        "[Permuto] page workers did not stop cleanly")
                break
        self._set_permuto_surfaces_visible(False)
        _log.info("[Permuto] subsystem disabled")
        self.statusBar().showMessage(
            "Permuto market maker disabled.", 6000)

    def _set_permuto_surfaces_visible(self, visible: bool) -> None:
        """Show or hide every Permuto surface this window owns."""
        # The ACTION, not just the widget: hiding a toolbar child without
        # its QWidgetAction leaves the space it occupied behind.
        action = getattr(self, "_permuto_switch_action", None)
        if action is not None:
            action.setVisible(visible)
        if self._permuto_switch is not None:
            self._permuto_switch.setVisible(visible)
        self._sidebar.set_page_visible(_PAGE_PERMUTO, visible)
        if not visible and self._stacked.currentIndex() == _PAGE_PERMUTO:
            # Nothing else moves the current page, and there is no
            # last-page persistence to fall back on.
            self._switch_page(_PAGE_DASHBOARD)

    def _on_circuit_enabled_changed(self, enabled: bool) -> None:
        """Settings > Subsystems: show or hide the read-only Circuit page, at once.

        Off hides the sidebar entry and stops the page asking Circuit's API
        (a round under way ends at its next wait); on shows the entry, and
        the page reads when it is opened.
        """
        self._circuit_enabled = bool(enabled)
        page = self._unwrap(self._circuit_widget)
        if page is not None and hasattr(page, "set_enabled"):
            page.set_enabled(self._circuit_enabled)
        self._sidebar.set_page_visible(_PAGE_CIRCUIT, self._circuit_enabled)
        if not self._circuit_enabled and self._stacked.currentIndex() == _PAGE_CIRCUIT:
            self._switch_page(_PAGE_DASHBOARD)
        _log.info("[Circuit] page %s", "shown" if self._circuit_enabled else "hidden")
        self.statusBar().showMessage(
            "Circuit page added to the sidebar." if self._circuit_enabled
            else "Circuit page hidden; it no longer asks Circuit's API.", 6000)

    def _revert_permuto_enabled(self, enabled: bool) -> None:
        """Put the Settings checkbox back after a refused change."""
        page = self._unwrap(self._settings_widget)
        if page is not None and hasattr(page, "set_permuto_enabled"):
            page.set_permuto_enabled(enabled)

    def _make_permuto_live(self):
        """Build the live session. Separated so tests can inject a fake."""
        from gui.services.permuto.live import PermutoLive
        from gui.widgets.permuto import _default_identity_factory

        identity = _default_identity_factory()
        # [release review] The page's displayed parameters are the ones the
        # session runs with. They used to agree only because both were the
        # same hard-coded defaults -- a GUI that shows one sizing while the
        # loop trades another is how an operator misreads their own risk.
        page = self._unwrap(self._permuto_widget)
        kwargs = {}
        # getattr, not attribute access. Index 9 is not always a
        # PermutoWidget: the master switch parks a placeholder there, and
        # _create_page_widget already substitutes one whenever a page's
        # import or constructor fails. Reading the attributes directly
        # turned that into an AttributeError swallowed by the caller as
        # "could not start Permuto quoting: '_placeholder' object has no
        # attribute '_target_depth_usd'". Absent means "use PermutoLive's
        # own defaults", which are the same numbers.
        depth = getattr(page, "_target_depth_usd", None)
        position = getattr(page, "_max_position_usd", None)
        if depth is not None and position is not None:
            kwargs = {
                "target_depth_usd": depth,
                "max_position_usd": position,
                # Already getattr on main -- the other two now match it.
                "ring_pct": getattr(page, "_ring_pct", 2.0),
            }
        # [CURFEW] Read fresh per session, so toggling the setting takes
        # effect on the next arm rather than only on a GUI restart.
        try:
            from gui.widgets.settings import load_curfew_enabled
            kwargs["curfew_enabled"] = load_curfew_enabled()
        except Exception:  # noqa: BLE001 - the protection is the default
            kwargs["curfew_enabled"] = True
        return PermutoLive(identity, **kwargs)

    def _on_permuto_tick(self, result) -> None:
        action = getattr(result, "action", "?")
        # A tick that reached the venue is proof the session works, and its
        # withdraw/quote outcome is the first real observation of the book.
        # [review] Gate on ANY non-trading outcome, not just the literal
        # "blocked". withdraw is what a venue pause, a missing oracle or an
        # unreadable account produce -- all states in which the loop holds no
        # quotes and cannot trade -- and treating those as healthy cleared
        # the latch, so the toolbar resolved to ON over a loop doing nothing.
        # error did the same. Cleared only by a pass that actually traded or
        # confirmed a good book.
        self._permuto_last_blocked = action not in ("quote", "hold")
        self._permuto_last_action = action
        if action in ("quote", "hold", "withdraw", "wait"):
            self._permuto_book_confirmed_empty = True
        if not getattr(result, "ok", True):
            _log.warning("[Permuto] tick error: %s",
                         getattr(result, "error", ""))
        # [CURFEW] Name the stage when one is in force. Overnight the book
        # is deliberately bid-only and smaller; without this the window
        # shows "quote" and gives the operator no way to tell an intended
        # curfew from a half-broken loop.
        curfew = getattr(result, "curfew", "") or ""
        label = action
        if curfew and curfew not in ("session", "unscheduled"):
            label = "%s (curfew: %s)" % (action, curfew)
        self.statusBar().showMessage("Permuto: %s" % label, 4000)
        self._refresh_venue_switches()

    def _on_permuto_stopped(self, reason: str) -> None:
        _log.info("[Permuto] %s", reason)
        # Released here rather than on the stop REQUEST: off means flat, and
        # the acknowledgement is what makes the session actually gone.
        self._tell_permuto_page_quoting(False)
        self.statusBar().showMessage("Permuto: %s" % reason, 10000)
        self._refresh_venue_switches()

    def _refresh_venue_switches(self) -> None:
        """Repaint both switches. Cheap, and called on every data tick.

        Polling rather than reacting to transitions: the gate set can change
        while the status STRING stays the same -- a breaker tripping under an
        existing pause is the documented case -- so a transition-only refresh
        goes stale in both directions.
        """
        self._sync_dexie_intent_from_engine()
        # [INTENT] Converge deferred plumbing toward recorded intent: an ON
        # that was HELD back by an unconfirmed cancel-all resumes the moment
        # the book is verifiably flat. Only explicitly deferred resumes are
        # applied -- the Pause/Resume button's pause also reads as the "gui"
        # gate, and resuming on that signal alone would override it.
        if (self._dexie_resume_deferred
                and self._dexie_desired_on
                and not self._dexie_cancel_all_pending
                and not self._bot_paused
                and self._bridge is not None
                and self._bot_running):
            self._dexie_resume_deferred = False
            _log.info("[INTENT] deferred dexie resume applying -- the "
                      "cancel-all confirmed and the book is flat")
            self._bridge.resume_trading()
        for switch in (getattr(self, "_dexie_switch", None),
                       getattr(self, "_options_switch", None),
                       getattr(self, "_permuto_switch", None)):
            if switch is not None:
                switch.refresh()

    # -- [OPTIONS] the options book's toolbar switch ------------------------

    def _options_switch_status(self):
        """``(on, chip)`` for the OPTIONS switch, from the Options page."""
        from gui.services.venue_control import StatusChip

        wrapper = getattr(self, "_options_widget", None)
        status = getattr(self._unwrap(wrapper), "header_status", None)
        if callable(status):
            return status()
        if wrapper is None:
            return False, StatusChip(
                "loading", "idle", "The Options page is not built yet.")
        return False, StatusChip(
            "unavailable", "idle",
            "The Options page could not be loaded; see the log.")

    def _on_options_toggle(self, want_on: bool) -> None:
        """The OPTIONS switch moved: the Options page does it, as if clicked there."""
        page = self._unwrap(getattr(self, "_options_widget", None))
        switch = getattr(page, "switch_from_header", None)
        if not callable(switch):
            self._on_switch_refused("the Options page is not available")
            return
        why = switch(bool(want_on))
        if why:
            self._on_switch_refused(f"Options: {why}")

    def _on_options_switch_visible_changed(self, visible: bool) -> None:
        """Settings > Advanced > Subsystems showed or hid the OPTIONS switch.

        Only the control: the Options page and a book already running are
        left as they are.
        """
        if self._options_switch_action is not None:
            self._options_switch_action.setVisible(bool(visible))

    def _on_start_stop(self) -> None:
        """Toggle bot running state after user confirmation.

        A confirmation dialog is shown before starting or stopping the
        trading engine to guard against accidental clicks
        (ISO/IEC 25000 -- error prevention).
        """
        stop_policy: Optional[str] = None
        if self._bot_running and self._engine_stop_is_ours():
            # [S74] Currently running, and this GUI's engine: ask what the
            # stop does with the resting offers. "Don't stop" calls it off.
            decision = self._decide_engine_stop(closing=False)
            if not decision.proceed:
                return
            stop_policy = decision.policy
        elif self._bot_running:
            # Currently running -- confirm stop
            reply = QMessageBox.question(
                self,
                "Stop Trading",
                "Stop trading? Active offers will be cancelled.",
                QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
                QMessageBox.StandardButton.No,
            )
            if reply != QMessageBox.StandardButton.Yes:
                return
        else:
            # Currently stopped -- confirm start
            if self._dry_run:
                prompt = "Start trading in dry-run mode? (No real offers will be placed.)"
            else:
                prompt = (
                    "Start trading? "
                    "(Offers will be placed on the CHIA DEX.)"
                )
            reply = QMessageBox.question(
                self,
                "Start Trading",
                prompt,
                QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
                QMessageBox.StandardButton.No,
            )
            if reply != QMessageBox.StandardButton.Yes:
                return

        # Delegate to bridge (Phase 1 stubs emit user-facing messages).
        if self._bridge is not None:
            if self._bot_running:
                if stop_policy is not None:
                    self._bridge.stop_engine(offers_policy=stop_policy)
                else:
                    self._bridge.stop_engine()
            else:
                self._bridge.start_engine()
                if not getattr(self._bridge, "engine_running_locally", True):
                    # Refused (the options book's open contracts, a warp store)
                    # or failed: start_engine() has said why. Showing a running
                    # engine that is not would invite a second Start.
                    return

        # Toggle local state for immediate visual feedback.
        self._bot_running = not self._bot_running
        self._bot_paused = False  # Reset pause when starting/stopping.
        self._style_start_stop_button()
        self._style_pause_resume_button()

        if self._bot_running:
            status_text = "Dry Run" if self._dry_run else "Running"
            colour = LIGHT_GREEN
        else:
            status_text = "Stopped"
            colour = TEXT_SECONDARY

        self._bot_status_label.setText(status_text)
        self._bot_status_label.setStyleSheet(
            f"color: {colour}; font-weight: bold;"
        )

    # -- [S74] what a stop does with the resting offers ----------------------

    def _engine_stop_is_ours(self) -> bool:
        """True when a stop from this window would reach a live engine THIS
        GUI launched -- the only case the offers prompt can do anything about."""
        bridge = self._bridge
        return bridge is not None and bool(
            getattr(bridge, "engine_running_locally", False))

    def _decide_engine_stop(self, *, closing: bool) -> stop_offers.StopDecision:
        """Ask -- or, for a close nobody at the machine started, do not ask --
        what the stop does with the resting offers (gui/stop_offers.py).

        The prompt preselects the config default every time and remembers
        nothing. A session end or a signal never reaches a dialog: the request
        then carries no policy and the engine's own engine.shutdown_offers
        decides.
        """
        bridge = self._bridge
        # [review #165] The non-interactive mark governs CLOSES only. A close
        # can be started by quit() with nobody at the machine (a signal, a
        # session end); Stop Trading is a click, and a click is proof somebody
        # is there. Without this, the 120 s the mark stands after a log-off
        # that was then CANCELLED would silence the prompt for a manual stop
        # too, and it would quietly use the config default.
        interactive = (not closing
                       or stop_offers.noninteractive_quit_reason() is None)

        def _ask() -> stop_offers.StopChoice:
            from gui.widgets.stop_engine_dialog import ask_stop_offers  # noqa: WPS433

            return ask_stop_offers(
                self,
                bridge.resting_offers_summary(),
                default_policy=bridge.stop_offers_default,
                keep_supported=bool(bridge.engine_supports_keep_offers),
                closing=closing,
            )

        return stop_offers.decide_stop(
            engine_running=self._engine_stop_is_ours(),
            interactive=interactive,
            ask=_ask,
        )

    def _on_pause_resume(self) -> None:
        """Toggle pause/resume state for trading.

        When paused, the engine keeps running (market data, analytics,
        metrics) but skips offer posting (Step 8).  Resume removes the
        pause flag and the engine resumes posting on the next block.
        """
        if self._bot_paused:
            # Currently paused -- resume
            if (self._dexie_cancel_all_pending
                    and not self._dexie_book_is_empty()):
                # [review #18] Same latch as the venue switch: resuming now
                # would post a fresh ladder over unconfirmed cancel spends.
                # Record intent, defer; convergence applies it when flat.
                self._dexie_desired_on = True
                self._dexie_resume_deferred = True
                self._bot_paused = False
                self._refresh_venue_switches()
                self.statusBar().showMessage(
                    "Resume deferred: the cancel-all is still confirming "
                    "on chain -- posting resumes when the book is flat.",
                    8000)
                return
            if self._bridge is not None:
                self._bridge.resume_trading()
            self._bot_paused = False
        else:
            # Currently running -- pause
            self._dexie_resume_deferred = False
            if self._bridge is not None:
                self._bridge.pause_trading()
            self._bot_paused = True

        self._style_pause_resume_button()

        if self._bot_paused:
            self._bot_status_label.setText("Paused")
            self._bot_status_label.setStyleSheet(
                f"color: {_C.WARNING_YELLOW}; font-weight: bold;"
            )
        else:
            status_text = "Dry Run" if self._dry_run else "Running"
            self._bot_status_label.setText(status_text)
            self._bot_status_label.setStyleSheet(
                f"color: {LIGHT_GREEN}; font-weight: bold;"
            )

    def _on_toggle_sidebar(self) -> None:
        """Toggle sidebar expansion via View menu or Ctrl+B."""
        self._sidebar.toggle()

    def _on_toggle_statusbar(self) -> None:
        """Toggle visibility of the status bar."""
        bar: StatusBar = self.statusBar()  # type: ignore[assignment]
        bar.setVisible(not bar.isVisible())

    def _on_toggle_fullscreen(self) -> None:
        """Toggle between full-screen and normal window state."""
        if self.isFullScreen():
            self.showNormal()
        else:
            self.showFullScreen()

    def _on_export_csv(self) -> None:
        """Export trade history to CSV via a file dialog.

        Opens a save-file dialog and delegates to the trade-log widget's
        ``export_csv`` method if available.
        """
        if self._trade_log is None or not hasattr(self._trade_log, "export_csv"):
            QMessageBox.information(
                self,
                "Export Unavailable",
                "Trade log widget is not available for CSV export.",
            )
            return

        path, _ = QFileDialog.getSaveFileName(
            self,
            "Export Trades CSV",
            "trades.csv",
            "CSV Files (*.csv);;All Files (*)",
        )
        if path:
            try:
                self._trade_log.export_csv(path)
            except Exception as exc:
                _log.warning("CSV export failed: %s", exc)
                QMessageBox.warning(
                    self,
                    "Export Failed",
                    f"Could not export trades: {exc}",
                )

    def _on_about(self) -> None:
        """Display the About dialog.

        A lightweight message box is used instead of a dedicated widget
        to keep the dependency footprint small.
        """
        QMessageBox.about(
            self,
            "About XOPTrader",
            (
                "<h3>XOPTrader</h3>"
                "<p>CHIA DEX Market-Maker Control Panel</p>"
                f"<p>Version {self._get_version()}</p>"
                "<p>Built with PySide6 (Qt 6)</p>"
            ),
        )

    @staticmethod
    def _on_open_docs() -> None:
        """Open the online documentation in the default browser."""
        from PySide6.QtCore import QUrl
        from PySide6.QtGui import QDesktopServices

        QDesktopServices.openUrl(
            QUrl("https://github.com/XOPTrader/xoptrader/wiki")
        )

    def _on_check_updates(self) -> None:
        """Launch a background check for newer releases on GitHub."""
        from gui.services.update_service import UpdateService

        svc = UpdateService(self._get_version(), parent=self)
        svc.update_available.connect(self._on_update_available)
        svc.up_to_date.connect(
            lambda: QMessageBox.information(
                self, "Up to Date",
                f"You are running the latest version ({self._get_version()}).",
            )
        )
        svc.check_failed.connect(
            lambda err: QMessageBox.warning(
                self, "Update Check Failed",
                f"Could not check for updates:\n{err}",
            )
        )
        # Store a reference so the service isn't garbage-collected.
        self._update_svc = svc
        svc.check()

    def _on_update_available(self, version: str, url: str) -> None:
        """Show a dialog when a newer version is found."""
        from PySide6.QtCore import QUrl
        from PySide6.QtGui import QDesktopServices

        result = QMessageBox.information(
            self,
            "Update Available",
            (
                f"<p>A new version of XOPTrader is available: "
                f"<b>v{version}</b></p>"
                f"<p>You are running v{self._get_version()}.</p>"
                f"<p>Would you like to open the release page?</p>"
            ),
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
            QMessageBox.StandardButton.Yes,
        )
        if result == QMessageBox.StandardButton.Yes:
            QDesktopServices.openUrl(QUrl(url))

    @staticmethod
    def _get_version() -> str:
        """Return the GUI package version string."""
        try:
            from gui import __version__

            return __version__
        except ImportError:
            return "0.0.0"

    # ===================================================================== #
    #  State persistence                                                     #
    # ===================================================================== #

    def _restore_state(self) -> None:
        """Restore window geometry and splitter positions from QSettings."""
        geometry = self._settings.value(_KEY_GEOMETRY)
        if geometry is not None:
            self.restoreGeometry(geometry)  # type: ignore[arg-type]

        state = self._settings.value(_KEY_STATE)
        if state is not None:
            self.restoreState(state)  # type: ignore[arg-type]

        splitter_state = self._settings.value(_KEY_SPLITTER)
        if splitter_state is not None:
            self._splitter.restoreState(splitter_state)  # type: ignore[arg-type]

    def _save_state(self) -> None:
        """Persist window geometry and splitter positions to QSettings."""
        self._settings.setValue(_KEY_GEOMETRY, self.saveGeometry())
        self._settings.setValue(_KEY_STATE, self.saveState())
        self._settings.setValue(_KEY_SPLITTER, self._splitter.saveState())

    # ===================================================================== #
    #  Overrides                                                             #
    # ===================================================================== #

    def closeEvent(self, event: QCloseEvent) -> None:
        """Save state and stop timers before closing.

        If the settings widget has unsaved changes (``_dirty`` flag), the
        user is prompted to save, discard, or cancel the close
        (ISO/IEC 25000 -- error prevention / data-loss guard).

        Parameters
        ----------
        event : QCloseEvent
            The close event from the windowing system.
        """
        # -- Check for unsaved settings ------------------------------------
        # [review #165] Not on a close nobody at the machine started: a log-off
        # or a signal with a dirty Settings page would block on this modal for
        # ever, exactly what the stop prompt below refuses to do. Unsaved edits
        # are then DISCARDED, never saved -- a config the operator did not
        # confirm must not reach the engine's next start.
        interactive_close = stop_offers.noninteractive_quit_reason() is None
        settings_dirty = (
            self._settings_widget is not None
            and getattr(self._settings_widget, "_dirty", False)
        )
        if settings_dirty and not interactive_close:
            _log.warning(
                "Non-interactive close (%s) with unsaved Settings changes: "
                "they are discarded, not saved.",
                stop_offers.noninteractive_quit_reason())
        if settings_dirty and interactive_close:
            reply = QMessageBox.question(
                self,
                "Unsaved Settings",
                "You have unsaved settings changes. Save before closing?",
                (
                    QMessageBox.StandardButton.Save
                    | QMessageBox.StandardButton.Discard
                    | QMessageBox.StandardButton.Cancel
                ),
                QMessageBox.StandardButton.Save,
            )
            if reply == QMessageBox.StandardButton.Cancel:
                event.ignore()
                return
            if reply == QMessageBox.StandardButton.Save:
                if hasattr(self._settings_widget, "save_config"):
                    self._settings_widget.save_config()

        # -- [S74] Closing the window stops the engine: keep or cancel? -----
        # Asked HERE, while the window is still up, because the stop itself
        # runs from aboutToQuit after the window is gone. The answer rides on
        # the bridge until then. A close nobody at the machine started (OS
        # session end, SIGINT/SIGTERM -- gui/main.py marks both) shows no
        # dialog: a modal box with nobody to answer it would block the
        # shutdown for ever, so the engine's engine.shutdown_offers decides.
        decision = self._decide_engine_stop(closing=True)
        if not decision.proceed:
            event.ignore()
            return
        if self._bridge is not None and hasattr(
                self._bridge, "set_close_offers_policy"):
            self._bridge.set_close_offers_policy(decision.policy)

        self._status_timer.stop()
        self._metrics_timer.stop()
        # Join widget-owned worker threads BEFORE teardown.  Qt aborts the
        # process (qFatal) if a QThread is destroyed while still running, and
        # nothing else knows about these: EngineBridge.shutdown() owns the
        # services, not the pages' own threads.
        # [review] THE LIVE SESSION STOPS FIRST. It owns real orders at a
        # remote venue; the page workers own polling. Joining the pages first
        # meant the trading loop kept placing and managing orders for however
        # long those joins took -- each can block ~10s -- AFTER the operator
        # asked to leave. The thing that can spend money yields before the
        # things that merely read.
        #
        # join() asks it to stop and WAITS for the cancel -- closing the
        # window while orders rest is the dead-man's-switch incident in a
        # different venue.
        if self._permuto_runner is not None:
            try:
                self._permuto_runner.join()
            except Exception:  # noqa: BLE001 - teardown must not block exit
                _log.exception("[Permuto] live session did not stop cleanly")

        for page in (self._wallet_balances, self._settings_widget,
                     self._permuto_widget, self._options_widget,
                     self._circuit_widget):
            widget = self._unwrap(page)
            if widget is not None and hasattr(widget, "stop_background_work"):
                widget.stop_background_work()
        self._save_state()
        super().closeEvent(event)
