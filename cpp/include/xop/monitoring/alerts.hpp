// alerts.hpp -- Telegram alert manager for XOPTrader CHIA DEX market-maker.
//
// Implements the three-tier alert system specified in Section 15 of the
// strategy document:
//
//   CRITICAL  -- Telegram DM, immediate delivery (node desync, wallet down,
//                exposure breach, flash crash).
//   WARNING   -- Telegram, throttled (spread widening, fill rate drop,
//                underwater position, concentration breach, drawdown,
//                offer creation failure).
//   INFO      -- Batched hourly (hourly PnL, daily summary, volume anomaly,
//                arbitrage opportunity).
//
// Rate limiting (prevents Telegram API abuse and operator alert fatigue):
//   CRITICAL  -- max 1 per 60 seconds
//   WARNING   -- max 1 per 300 seconds (5 minutes)
//   INFO      -- batched and flushed once per hour
//
// HTTP transport uses libcurl routed through a persistent worker thread with
// a thread-safe message queue (replacing the previous detached-thread-per-send
// pattern).  This ensures clean shutdown and bounded resource usage.
// The Telegram Bot API sendMessage endpoint is used for all message delivery.
//
// Security:
//   The bot_token is classified SECRET (ISO/IEC 27001:2022) and is never
//   written to log output.  The chat_id is also treated as SECRET.
//
// Thread safety:
//   All public methods are safe to call from any thread.  Internal state is
//   guarded by a single mutex; no method nests locks.
//
// Compliant with:
//   ISO/IEC 27001:2022 -- secret classification, audit logging
//   ISO/IEC 5055       -- no raw pointers, RAII locking, bounds checks
//   ISO/IEC 25000      -- documented interfaces, single-responsibility
//   ISO/IEC JTC 1/SC 22 -- standard C++20, no undefined behaviour

#ifndef XOP_MONITORING_ALERTS_HPP
#define XOP_MONITORING_ALERTS_HPP

#include "xop/types.hpp"
#include "xop/config.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace xop {

// ---------------------------------------------------------------------------
// AlertTier -- severity classification for alert messages.
//
// Ordered by severity so that numeric comparison is meaningful.
// ---------------------------------------------------------------------------

enum class AlertTier : std::uint8_t {
    INFO     = 0, // Batched hourly (daily PnL, volume anomaly).
    WARNING  = 1, // Throttled per-tier (spread widening, fill rate drop).
    CRITICAL = 2  // Immediate, rate-limited (node desync, wallet down).
};

/// Human-readable label for logging and message formatting.
const char* to_string(AlertTier tier) noexcept;

// ---------------------------------------------------------------------------
// AlertRule -- unique identifier for each of the 15 alert rules.
//
// Enum values are stable (used as map keys and in rate-limit tracking).
// ---------------------------------------------------------------------------

enum class AlertRule : std::uint8_t {
    // CRITICAL (rules 1-5)
    NodeDesync          = 1,  // Node > 5 blocks behind chain tip.
    WalletUnreachable   = 2,  // Wallet RPC connection failed.
    ExposureBreach      = 3,  // Inventory exceeds hard_limit_pct.
    FlashCrash          = 4,  // Price drop > 20% detected.
    CircuitBreaker      = 5,  // HWM or rolling-window circuit breaker fired.

    // WARNING (rules 6-11)
    FillRateDrop        = 6,  // Fill rate < 50% of 24h average.
    SpreadWidening      = 7,  // Spread > 2x normal for the pair.
    UnderwaterPosition  = 8,  // Cost basis > market price on held asset.
    ConcentrationBreach = 9,  // Single asset > 12% of portfolio.
    PnlDrawdown         = 10, // PnL drawdown exceeds 5% of peak.
    OfferCreationFail   = 11, // Consecutive offer creation failures.

    // INFO (rules 12-15)
    HourlyPnl           = 12, // Hourly PnL summary.
    DailyPnl            = 13, // Daily PnL summary.
    NewPairVolume        = 14, // Volume detected on a newly listed pair.
    ArbitrageDetected    = 15, // Cross-venue or cross-bridge arb opportunity.

    // Accounting (rule 16)
    StablecoinDepeg      = 17, // A quote stablecoin has left its peg.
    DeadMansSwitchLive   = 19, // [S31] An offer created after the stop could
                               // NOT be cancelled and is still live.
                               //
                               // Its OWN rule, separate from the one below,
                               // because it would otherwise share that 60s
                               // cooldown with the very message it corrects:
                               // the outcome alert says a cancel of every
                               // resting offer was SUBMITTED, and this says
                               // one offer was never in that request. Losing
                               // the correction to the rate limit of the
                               // thing it corrects is the worst possible
                               // ordering.
    DeadMansSwitch       = 18, // [S31] The watchdog cancelled the book.
                               // Its OWN rule, not CircuitBreaker: alerts are
                               // rate-limited per rule for 60s, the drawdown
                               // breakers already hold that key, and a
                               // breaker alert moments earlier would swallow
                               // the one message saying the book was just
                               // cancelled by a process that has given up.
    ConfigReload         = 20, // [RELOAD] A GUI config save was applied (or
                               // rejected) on the RUNNING engine. Its own
                               // rule: a reload outcome must never be
                               // rate-limited away by unrelated warnings --
                               // the operator just clicked Save and is
                               // watching for exactly this message.
    CancelUnresolved     = 21, // [S14] A cancel_pending offer is unresolved:
                               // maker coins proven unspent after the
                               // escalation cap (STILL TAKEABLE), a re-cancel
                               // that keeps failing, or no proof either way
                               // for the full ladder. Its own rule so no
                               // other CRITICAL alert's cooldown can swallow
                               // it; the engine itself sends at most one per
                               // 65 s and names every offer.

    FeeBudgetBound       = 22, // [S67] The rolling fee budget COULD NOT FUND
                               // an offer-attached fee.  [review #163 r9] Not
                               // "lowered a fee": round 8 moved the condition
                               // from `bound` (fee < desired) to
                               // `allowance < desired`, and the first is a
                               // strict subset of the second -- at the
                               // min_fee pin the emitted fee is exactly what
                               // was asked for and nothing is lowered, while
                               // the budget granted zero.  Sent once per
                               // episode; its own rule so a busy WARNING
                               // cooldown cannot swallow the one message
                               // that says why spends may stop confirming.

    FeeBudgetUnfunded    = 23, // [S67, review #163] The budget could not fund
                               // a PER-OFFER CANCEL or a TAKE ([review #163
                               // r8] the BULK stop/shutdown sweep is NOT
                               // priced here and is still degraded; TODO
                               // S67).  It was paid in full
                               // anyway: a cancel priced below what the node
                               // will admit never confirms, keeps its coins
                               // locked and ends in a wallet-wide
                               // force-delete.  Its own rule, not
                               // FeeBudgetBound's, because that one says "the
                               // budget could not fund an ATTACHED fee, which
                               // min_fee_mojos then paid anyway" and this one
                               // says "a PRIORITY spend was made over budget
                               // on purpose" -- and sharing a rule would let
                               // the 60 s cooldown drop whichever arrived
                               // second.

    LedgerDivergence     = 16, // Books and wallet disagree beyond tolerance.
                               // Its own rule so accounting noise can never
                               // rate-limit or masquerade as ExposureBreach,
                               // which is CRITICAL tier and already carries
                               // three unrelated risk conditions.

    HedgeImbalance       = 24, // [ALERT-NOISE] One pair's fills have been one-
                               // sided over the hedge-efficiency window
                               // (risk::NheWindow). A WARNING of its own:
                               // it used to go out as ExposureBreach, CRITICAL,
                               // on almost every fill.

    BreakerLifted        = 25  // [S27-LIFT 2026-11-29] A breaker pause lifted
                               // itself: the rolling-window cooldown, or the
                               // unvaluable-book lift. Its own rule, not
                               // CircuitBreaker: a resume notice there took
                               // that rule's 60 s slot, and the alert of a
                               // pause one heartbeat later was dropped.
                               // Skips the cooldown: each send is one latch
                               // clear, already debounced by its streak.
};

/// Human-readable label for logging.
const char* to_string(AlertRule rule) noexcept;

/// [review #251] Rules that pace themselves and so skip the per-rule
/// cooldown: ConfigReload (one per Save), PnlDrawdown (once per step of an
/// episode), HedgeImbalance (once per episode per pair) and BreakerLifted
/// (once per latch clear).  A cooldown
/// would drop the one message a latch has already decided is news.
[[nodiscard]] bool alert_rule_skips_cooldown(AlertRule rule) noexcept;

/// [ALERT-NOISE] When an equity drawdown is news: on reaching a deeper step
/// of the threshold (5%, 10%, 15%, ...), and again in a new episode once the
/// drawdown has eased below kResetFraction of the threshold. It used to be
/// sent on every cycle the drawdown stayed above 5%.
/// [review #251] A drawdown still past the threshold kRemindAfter after its
/// last message is sent again, so a message lost on the way (a Telegram
/// outage) is not lost for the rest of the episode.
class DrawdownAlertLatch {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr double kResetFraction = 0.8;
    static constexpr std::chrono::hours kRemindAfter{6};
    /// [review] Steps are counted with rounding allowed for (0.15 / 0.05
    /// reads 2.9999999999999996) and bounded, so neither an infinite
    /// drawdown nor a tiny threshold overflows the conversion.
    static constexpr double kEpsilon = 1e-9;
    static constexpr int    kMaxStep = 1000;

    /// True when `drawdown` (a fraction of peak equity) should be alerted.
    /// Not thread-safe: AlertManager holds its lock around it.
    [[nodiscard]] bool should_alert(double drawdown, double threshold,
                                    Clock::time_point now) noexcept
    {
        if (!std::isfinite(drawdown) || !std::isfinite(threshold) || !(threshold > 0.0)) {
            return false;  // nothing honest to say
        }
        const double ratio = drawdown / threshold;
        if (!std::isfinite(ratio)) return false;
        if (ratio + kEpsilon < 1.0) {
            // Below 80% of the threshold (80% itself not included): the
            // episode is over, and the next one alerts again.
            if (ratio < kResetFraction - kEpsilon) alerted_step_ = 0;
            return false;
        }
        const double steps = ratio + kEpsilon;
        const int step = steps >= static_cast<double>(kMaxStep) ? kMaxStep
                                                                : static_cast<int>(steps);
        const bool deeper = step > alerted_step_;
        const bool remind = alerted_step_ > 0 && now - alerted_at_ >= kRemindAfter;
        if (!deeper && !remind) return false;
        // The step of the message sent: after a reminder from an eased
        // drawdown, getting deeper again is news again.
        alerted_step_ = step;
        alerted_at_   = now;
        return true;
    }

    /// [review #251] The next drawdown past the threshold is sent whatever
    /// the last message said (Telegram was just switched on, or moved).
    void reset() noexcept { alerted_step_ = 0; }

    [[nodiscard]] int alerted_step() const noexcept { return alerted_step_; }

private:
    int alerted_step_{0};
    Clock::time_point alerted_at_{};
};

/// Map each rule to its severity tier.
AlertTier tier_for_rule(AlertRule rule) noexcept;

// ---------------------------------------------------------------------------
// BotState -- aggregated runtime state snapshot consumed by check_and_alert().
//
// The caller assembles this from xop::State, xop::InventoryTracker, and
// system health probes, then passes it to the alert manager for rule
// evaluation.
// ---------------------------------------------------------------------------

struct BotState {
    // System health (Dashboard 4).
    BlockHeight current_block_height;   // Our node's latest block.
    BlockHeight network_block_height;   // Network tip (from peer info).
    bool        wallet_connected;       // True if wallet RPC responded.

    // Offer lifecycle (Dashboard 5).
    double fill_rate_per_hour;          // Rolling fills per hour.
    double avg_fill_rate_24h;           // 24-hour average fill rate.
    std::uint32_t consecutive_offer_failures; // Consecutive create_offer failures.

    // Market data (Dashboard 3).
    struct PairState {
        std::string pair_name;
        double      current_spread_bps; // Current spread in basis points.
        double      normal_spread_bps;  // Rolling average spread (baseline).
        Mojo        mid_price;          // Current mid-price.
        Mojo        recent_high;        // Highest mid-price in lookback window.
    };
    std::vector<PairState> pairs;

    // Inventory / risk (Dashboards 2 & 6).
    struct AssetState {
        AssetId asset_id;
        Mojo    balance;
        Mojo    cost_basis;
        Mojo    market_price;        // Current market price for this asset.
        double  portfolio_pct;       // Fraction of total portfolio [0, 1].
    };
    std::vector<AssetState> assets;

    // Equity (Dashboard 1).
    //
    // [DRAWDOWN-USD 2026-08-02] First pass moved these off raw quote-mojo
    // sums onto USD.  [DRAWDOWN-EQUITY 2026-08-04] Second pass, after a
    // live false trip: they now carry PORTFOLIO EQUITY (holdings x USD
    // price) and its high-water mark, not the P&L series -- drawdown
    // against a ~$25 P&L peak read a ~5%-of-book mark move as "60%
    // drawdown".  Renamed (again) so any stale P&L-semantics producer or
    // consumer fails to compile rather than silently changing what the
    // drawdown alert measures.
    double equity_usd{0.0};       // Current portfolio equity, USD.
    double peak_equity_usd{0.0};  // Equity high-water mark, USD.

    // [DRAWDOWN-EQUITY 2026-08-04 item 6] True when the engine is in
    // BotStatus::Paused (e.g. a circuit breaker fired).  Surfaced so the
    // GUI/alert layer can display the pause state instead of inferring it
    // from alert traffic.
    bool engine_paused{false};

    // Inventory exposure.
    double max_inventory_ratio; // Highest inventory_ratio across all pairs.
    double hard_limit_pct;      // Hard limit threshold from RiskConfig.
};

// ---------------------------------------------------------------------------
// AlertDailySummary -- data for the daily summary alert.
//
// Distinct from xop::DailySummary (in pnl.hpp), which is the PnL tracker's
// end-of-day aggregation.  This struct carries the alert-specific fields
// needed by the Telegram daily summary message.
// ---------------------------------------------------------------------------

struct AlertDailySummary {
    Mojo   total_pnl;           // Net PnL for the day.
    Mojo   realized_pnl;        // Realized component.
    Mojo   unrealized_pnl;      // Unrealized component.
    std::uint64_t fills_count;  // Total fills in the period.
    std::uint64_t offers_posted;// Total offers posted.
    double avg_spread_bps;      // Average spread across all pairs.
    double fill_rate;           // Average fills per hour.
    double nhe;                 // Natural Hedge Efficiency.
};

// ---------------------------------------------------------------------------
// AlertManager -- Telegram-based alert dispatcher with rate limiting.
//
// Lifecycle:
//   1. Construct (no-op).
//   2. Call init(bot_token, chat_id) to configure the Telegram endpoint
//      and start the persistent worker thread.
//   3. Call check_and_alert(state) from the main loop on each heartbeat.
//   4. Call flush_info_batch() hourly to deliver batched INFO alerts.
//   5. Call send_daily_summary() once per day.
//   6. Destructor signals the worker thread to drain its queue and join.
//
// If init() is called with empty credentials, the worker thread is still
// started (for uniform shutdown) but all queued messages are discarded.
// ---------------------------------------------------------------------------

class AlertManager {
public:
    AlertManager();
    ~AlertManager();

    // Non-copyable, non-movable.
    AlertManager(const AlertManager&) = delete;
    AlertManager& operator=(const AlertManager&) = delete;
    AlertManager(AlertManager&&) = delete;
    AlertManager& operator=(AlertManager&&) = delete;

    // -- Lifecycle -----------------------------------------------------------

    /// Configure the Telegram Bot API endpoint.
    /// If bot_token or chat_id is empty, alerts are disabled (log-only mode).
    void init(const std::string& bot_token, const std::string& chat_id);

    /// [LIVECFG] Replace the Telegram credentials on a running engine (a GUI
    /// Save). Empty token or chat id switches delivery off, as in init().
    /// Messages already queued go out with the NEW credentials.
    void set_credentials(const std::string& bot_token, const std::string& chat_id);

    /// True if Telegram delivery is enabled (both token and chat_id are set).
    bool is_enabled() const noexcept;

    /// [review #251] Counts the saves that switched Telegram on or pointed it
    /// at another chat. A latch that passed a warning before such a save
    /// re-arms on a new count, so a warning that still stands is delivered.
    [[nodiscard]] std::uint64_t delivery_epoch() const noexcept
    {
        return delivery_epoch_.load(std::memory_order_acquire);
    }

    // -- Alert Dispatch ------------------------------------------------------

    /// Send a single alert message at the given severity tier.
    ///
    /// @deprecated  This overload bypasses per-rule rate limiting; callers
    ///              can inadvertently flood Telegram.  Use the AlertRule-based
    ///              send_alert(AlertRule, message) overload instead, which
    ///              enforces independent cooldowns per rule (ISO/IEC 5055).
    ///
    /// Retained only for backward compatibility with direct INFO sends
    /// from event-driven code paths that do not map to a single AlertRule.
    [[deprecated("Use rate-limited send_alert(AlertRule, ...) overload instead")]]
    void send_alert(AlertTier tier, const std::string& message);

    /// ISO/IEC 5055: per-rule overload for rate-limited dispatch.
    /// Each AlertRule has its own independent cooldown, preventing one
    /// rapid-firing rule from suppressing alerts for other rules in the
    /// same tier.
    void send_alert(AlertRule rule, const std::string& message);

    /// Send a pre-formatted daily summary.
    /// Bypasses rate limiting (it is itself a once-per-day event).
    void send_daily_summary(const AlertDailySummary& summary);

    /// Flush all queued INFO-tier messages as a single batched Telegram
    /// message.  Should be called once per hour by the main loop.
    void flush_info_batch();

    // -- Rule Engine ---------------------------------------------------------

    /// Evaluate all 14 alert rules against the current bot state and fire
    /// any alerts whose conditions are met (subject to rate limiting).
    ///
    /// This is the primary entry point for the per-block heartbeat.
    void check_and_alert(const BotState& state);

    // -- Configuration -------------------------------------------------------

    /// Override the default rate-limit cooldown for a tier (for testing).
    void set_cooldown(AlertTier tier, std::chrono::seconds cooldown);

    /// Override the threshold for a specific rule (for testing or tuning).
    /// Thresholds are rule-specific; see the implementation for semantics.
    void set_threshold(AlertRule rule, double value);

private:
    // -- Telegram HTTP transport (worker-queue model) -------------------------

    /// Enqueue a message for asynchronous delivery by the persistent worker
    /// thread.  The message is pushed onto a thread-safe queue and the
    /// worker is notified via condition variable.  Non-blocking for callers.
    ///
    /// @param text  UTF-8 message body (Telegram MarkdownV2 or plain text).
    void post_telegram(const std::string& text);

    /// Start the persistent worker thread.  Called once from init().
    /// The worker drains send_queue_ and delivers each message via libcurl.
    void start_worker();

    /// Signal the worker to stop, drain remaining messages, and join the
    /// thread.  Called from the destructor to guarantee clean shutdown.
    void stop_worker();

    // -- Rate limiting -------------------------------------------------------

    /// Return true if enough time has elapsed since the last alert for this
    /// rule to permit sending.  Updates the timestamp if permitted.
    /// ISO/IEC 5055: keyed by AlertRule for per-rule independent cooldowns.
    bool check_rate_limit(AlertRule rule);

    // -- Rule evaluation helpers (one per rule) ------------------------------

    void check_node_desync(const BotState& state);
    void check_wallet_unreachable(const BotState& state);
    void check_exposure_breach(const BotState& state);
    void check_flash_crash(const BotState& state);
    void check_fill_rate_drop(const BotState& state);
    void check_spread_widening(const BotState& state);
    void check_underwater_positions(const BotState& state);
    void check_concentration_breach(const BotState& state);
    void check_pnl_drawdown(const BotState& state);
    void check_offer_creation_fail(const BotState& state);

    // -- Worker thread data (T2-03: replaces detached threads) ---------------

    /// Thread-safe message queue for Telegram sends.  Protected by
    /// send_mtx_ and signalled by send_cv_.  The worker thread drains
    /// this queue in FIFO order.
    std::queue<std::string>   send_queue_;
    std::mutex                send_mtx_;
    std::condition_variable   send_cv_;
    std::atomic<bool>         send_stop_{false};
    std::thread               send_worker_;

    // -- Internal data -------------------------------------------------------

    mutable std::mutex mtx_;

    // Telegram credentials (SECRET -- never logged).
    std::string bot_token_;
    std::string chat_id_;
    std::atomic<bool> enabled_{false};
    std::atomic<std::uint64_t> delivery_epoch_{0};

    // Per-tier rate-limit cooldowns.
    std::chrono::seconds cooldown_critical_{60};
    std::chrono::seconds cooldown_warning_{300};
    // INFO tier uses hourly batching, not per-message cooldown.

    // Timestamps of the last successfully sent alert per tier.
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    std::unordered_map<std::uint8_t, TimePoint> last_sent_;

    // INFO-tier batch buffer.
    std::vector<std::string> info_batch_;

    // Per-rule configurable thresholds (indexed by AlertRule cast to uint8_t).
    // Defaults are set in the constructor.
    std::unordered_map<std::uint8_t, double> thresholds_;

    // [ALERT-NOISE] Rule 10 fires once per 5% step of an episode, with a
    // reminder while it stands.
    DrawdownAlertLatch drawdown_latch_;

    // -- Default threshold constants -----------------------------------------

    // Rule 1: Node desync -- blocks behind before CRITICAL.
    static constexpr double kDefaultDesyncBlocks        = 5.0;
    // Rule 4: Flash crash -- fractional price drop threshold.
    static constexpr double kDefaultFlashCrashPct       = 0.20;
    // Rule 5: Fill rate -- fraction of 24h average below which WARNING fires.
    static constexpr double kDefaultFillRateDropPct     = 0.50;
    // Rule 6: Spread widening -- multiplier of normal spread.
    static constexpr double kDefaultSpreadWideningMult  = 2.0;
    // Rule 8: Concentration -- maximum portfolio fraction per single asset.
    static constexpr double kDefaultConcentrationCap    = 0.12;
    // Rule 9: PnL drawdown -- fractional drawdown from peak.
    static constexpr double kDefaultDrawdownPct         = 0.05;
    // Rule 10: Consecutive offer failures before WARNING.
    static constexpr double kDefaultOfferFailCount      = 3.0;
};

}  // namespace xop

#endif  // XOP_MONITORING_ALERTS_HPP
