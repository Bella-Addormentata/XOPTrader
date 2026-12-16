// engine.hpp -- Top-level orchestrator for XOPTrader CHIA DEX market-maker.
//
// The Engine class owns every subsystem and drives the per-block heartbeat
// loop described in Section 13 of CHIA_MARKET_MAKER_STRATEGY.md.
//
// Architecture:
//   A boost::asio::io_context drives a native C++20 coroutine loop that
//   polls the Chia full node for the current block height every 5 seconds.
//   When a new block is detected, the engine executes the 13-step main
//   cycle as a co_await chain (single-threaded coroutine model, no
//   deadlock-prone co_spawn/use_future/.get() patterns).
//
//   All subsystems are constructed in the Engine constructor and wired
//   together through shared pointers to State and the Database.  This
//   guarantees deterministic initialization order and enables the
//   constructor to validate the entire configuration before entering the
//   main loop.
//
// Lifecycle:
//   Engine(AppConfig, dry_run, ProcessIdentity)
//                               -- construct all subsystems, validate config
//   run()                       -- open connections, enter main loop, block
//   shutdown()                  -- signal stop, cancel all offers, close
//
// Thread safety:
//   The engine runs on a single io_context thread.  Subsystems that need
//   concurrent access (State, InventoryTracker) provide their own internal
//   locking.  The engine never creates additional threads.
//
// Compliant with:
//   ISO/IEC 27001:2022 -- secrets are never logged; audit trail via Database
//   ISO/IEC 5055       -- no raw owning pointers; RAII via unique_ptr
//   ISO/IEC 25000      -- documented lifecycle, single-responsibility
//   ISO/IEC JTC 1/SC 22 -- standard C++20 coroutines via Boost.Asio

#ifndef XOP_ENGINE_HPP
#define XOP_ENGINE_HPP

#include "xop/config.hpp"
#include "xop/database.hpp"
#include "xop/state.hpp"
#include "xop/types.hpp"

// RPC / API clients
#include "xop/rpc/chia_rpc.hpp"
#include "xop/rpc/dexie_client.hpp"
#include "xop/rpc/coingecko_client.hpp"
#include "xop/rpc/tibetswap_client.hpp"

// Execution layer
#include "xop/execution/cancel_escalation.hpp"
#include "xop/execution/coin_manager.hpp"
#include "xop/execution/market_data.hpp"
#include "xop/execution/offer_manager.hpp"
#include "xop/execution/orphan_sweep.hpp"
#include "xop/execution/take_retry.hpp"
#include "xop/execution/take_settlement.hpp"
#include "xop/execution/wallet_sync_watch.hpp"

// Data / analytics
#include "xop/data/volatility.hpp"
#include "xop/data/adverse_selection.hpp"

// Strategy layer
#include "xop/strategy/base.hpp"
#include "xop/strategy/spread.hpp"
#include "xop/strategy/liquidity.hpp"
#include "xop/strategy/coin_budget.hpp"
#include "xop/strategy/arbitrage.hpp"
#include "xop/strategy/depeg_detector.hpp"

// Risk layer
#include "xop/risk/drawdown_breaker.hpp"
#include "xop/risk/watchdog.hpp"
#include "xop/risk/height_source.hpp"
#include "xop/risk/valuation_authority.hpp"
#include "xop/risk/peg_suspension.hpp"
#include "xop/config_live_apply.hpp"
#include "xop/util/process_identity.hpp"
#include "xop/util/stop_offers_policy.hpp"
#include "xop/strategy/bbo_sanity.hpp"
#include "xop/strategy/pace_controller.hpp"
#include "xop/strategy/revive.hpp"
#include "xop/strategy/tier_minimums.hpp"
#include "xop/strategy/ratio_mode.hpp"
#include "xop/strategy/synthetic_price.hpp"
#include "xop/strategy/no_loss_floor.hpp"
#include "xop/risk/usd_route.hpp"
#include "xop/risk/inventory.hpp"
#include "xop/risk/limits.hpp"
#include "xop/risk/hedging.hpp"

// Monitoring layer
#include "xop/monitoring/pnl.hpp"
#include "xop/monitoring/metrics.hpp"
#include "xop/monitoring/alerts.hpp"
#include "xop/monitoring/on_chain_reconciler.hpp"

// New strategy modules
#include "xop/strategy/order_book_tactics.hpp"
#include "xop/strategy/strategy_portfolio.hpp"
#include "xop/strategy/chia_edge.hpp"
#include "xop/strategy/new_strategies.hpp"
#include "xop/strategy/fee_tracker.hpp"
#include "xop/strategy/kappa_calibrator.hpp"
#include "xop/strategy/market_allocator.hpp"
#include "xop/strategy/competitiveness_pid.hpp"
#include "xop/strategy/pid_rail_latch.hpp"
#include "xop/strategy/pid_reachability.hpp"

// New risk modules
#include "xop/risk/loss_manager.hpp"
#include "xop/risk/drift_analyzer.hpp"

// Startup market analysis
#include "xop/data/market_analyzer.hpp"

// [WARP-LOST-SEND 2026-10-25] Wallets warp has a Chia send in flight on
#include "xop/execution/warp_send_guard.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>

#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace xop {

// ---------------------------------------------------------------------------
// FlashCrashState -- three-state machine for flash-crash circuit breaker.
//
// Normal    : market is operating within expected parameters.
// Crash     : a flash crash has been detected (> threshold drop).
//             New offer posting (Step 8) is gated during this state.
// Recovery  : stability band met, awaiting required_stable_blocks.
//             New offer posting (Step 8) is still gated.
//
// Transitions:
//   Normal   -> Crash    : check_flash_crash() returns true.
//   Crash    -> Recovery : is_stable_after_crash() with partial window.
//   Recovery -> Normal   : is_stable_after_crash() with full window.
//   Recovery -> Crash    : another drop detected during recovery.
//
// ISO/IEC 5055: exhaustive enum with no implicit int conversion.
// ---------------------------------------------------------------------------
enum class FlashCrashState : std::uint8_t {
    Normal   = 0,
    Crash    = 1,
    Recovery = 2
};

/// Human-readable label for logging.
inline const char* to_string(FlashCrashState s) noexcept {
    switch (s) {
        case FlashCrashState::Normal:   return "Normal";
        case FlashCrashState::Crash:    return "Crash";
        case FlashCrashState::Recovery: return "Recovery";
    }
    return "Unknown";
}

// ---------------------------------------------------------------------------
// PostedOfferInfo -- associates a posted tier with the actual wallet-assigned
// offer ID (trade_id).  Used by step_manage_offers to persist accurate
// offer IDs to the database after post_quotes returns.
//
// ISO/IEC 5055: structured return prevents orphaned placeholder IDs.
// ---------------------------------------------------------------------------
struct PostedOfferInfo {
    std::string offer_id;       ///< Wallet-assigned trade_id.
    std::string pair_name;      ///< Trading pair name.
    Side        side;           ///< Bid or ask.
    Mojo        price;          ///< Price in mojos.
    Mojo        size;           ///< Size in mojos.
    int         tier_index;     ///< Tier index in the ladder.
};

// ---------------------------------------------------------------------------
// select_repost_keys -- which (side, tier) slots a selective refresh is
// allowed to post a replacement into.
//
// [S33 2026-09-05] Extracted from Step 8's T5-01 filter so the rule is
// reachable from ctest.  The filter used to derive its whitelist from tier
// STALENESS, but OfferManager::selective_cancel returns only the offers it
// actually cancelled: on a cancel RPC that throws anything other than an
// insufficient-funds error it logs and moves on, leaving the offer live and
// NOT marked cancel_pending.  A tier can therefore classify Stale and still
// be resting on the book, so staleness alone is not proof that the old offer
// left -- and reposting on that basis leaves two live offers at the same
// price level, the exact double exposure the filter exists to prevent.
//
// [S33 2026-09-05, review] An earlier draft of this comment also gave
// "selective_cancel skips offers already awaiting cancel confirmation" as a
// second way to reach that state.  It is not one: classify_tier_staleness
// does `if (po.cancel_pending) continue;` (offer_manager.cpp), so such an
// offer never produces a TierClassification and is never seen here.  The
// swallowed cancel RPC is the whole of it.  (An already-cancel_pending offer
// is instead invisible to the caller's pending_keys, so its ladder slot looks
// brand new -- a separate, pre-existing path that this function cannot see
// and does not claim to cover.)
//
// [S33 2026-09-12, review] EVERY OCCUPANT OF THE SLOT, not one of them.  Two
// pending offers can share a (side, tier) slot after any earlier double post,
// and the rule used to admit the slot as soon as ONE non-Fresh occupant
// appeared in cancelled_ids -- so with both legs Stale and only one cancel
// landing, a replacement was posted while the other leg was still live.  That
// is the very double exposure this function exists to prevent, reached through
// the slot rather than through the tier.  A slot is whitelisted only when
// every classified occupant was successfully cancelled; a Fresh occupant was
// never asked to cancel and is still resting, so it vetoes its slot too.
//
// @param tier_classes   Per-pending-offer staleness classification.
// @param cancelled_ids  Offer IDs selective_cancel reported as CANCELLED.
// @return "<side>_<tier_index>" keys whose replacement is safe to post, i.e.
//         those whose every occupant was cancelled.  Slots holding a failed
//         cancel or a Fresh offer are absent, deferring them to the next
//         heartbeat where they still classify Stale/Expired.
// ---------------------------------------------------------------------------
[[nodiscard]] std::unordered_set<std::string> select_repost_keys(
    const std::vector<execution::TierClassification>& tier_classes,
    const std::vector<std::string>&                   cancelled_ids);

// ---------------------------------------------------------------------------
// select_resting_keys -- which (side, tier) slots still have an offer on the
// book, and therefore must NOT be charged against the dynamic XCH budget.
//
// [S33-LIMITER 2026-09-05] Companion to select_repost_keys, for the other
// half of the same accounting.  The dynamic tier limiter measures every tier
// in the ladder against a budget derived from the wallet's spendable_balance
// -- but spendable_balance has ALREADY had the coins locked by resting offers
// removed from it.  Charging a still-resting tier against that budget counts
// the same XCH twice, and near the fee reserve that trims the side before the
// tier a selective refresh is trying to replace can be reposted.
//
// Successfully cancelled tiers are deliberately EXCLUDED from this set (i.e.
// they keep being charged).  A cancel is only submitted here, not confirmed:
// the coins do not return to spendable_balance until it lands on-chain, so
// continuing to charge them keeps the limiter on the conservative side of the
// 2026-08-23 zero-spendable incident (see the [XCH-LOCK-LEDGER] note above
// xch_spendable_pre).  This function therefore only ever RELAXES the budget by
// the amount that provably never left the wallet's locked set.
//
// [S33 2026-09-12, review] A slot with TWO pending offers (possible after any
// earlier double post) whose cancels disagree is RESTING, full stop.  This
// used to resolve toward CHARGING -- one cancelled leg erased the whole key
// from this set -- because select_repost_keys would whitelist that slot and
// the pair must never post a tier the budget did not reserve for.  Now that
// repost requires EVERY occupant cancelled, that slot is not reposted at all,
// so the erase only charged the budget for a slot nothing is posted into
// while the wallet still locks the failed leg's coins: the same XCH counted
// twice, which is what this function exists to stop.  The invariant the two
// jointly maintain -- `posted set is a subset of charged set` -- now holds
// directly: a repostable slot has no uncancelled occupant, is therefore not
// in this set, and is therefore charged.
//
// @param tier_classes   Per-pending-offer staleness classification.
// @param cancelled_ids  Offer IDs selective_cancel reported as CANCELLED.
// @return "<side>_<tier_index>" keys whose offer is still resting on the book.
// ---------------------------------------------------------------------------
[[nodiscard]] std::unordered_set<std::string> select_resting_keys(
    const std::vector<execution::TierClassification>& tier_classes,
    const std::vector<std::string>&                   cancelled_ids);

// ---------------------------------------------------------------------------
// select_postable_tiers -- the whole of Step 8's T5-01 replacement decision:
// which candidate ladder tiers may actually be posted after a cancel pass.
//
// [S33 2026-09-05] The filter body was already extracted (select_repost_keys);
// its GATE was not, and the gate was the other half of the defect.  The call
// site ran the filter only `if (has_pending && fresh_count > 0)`, so the
// sibling FULL-CANCEL branch (has_pending && fresh_count == 0, which calls
// selective_cancel over every tier) never consulted it at all.  That call
// returns a SUBSET of the ids it was given, so with every tier stale and one
// cancel failing, that branch left the old offer resting AND posted a whole
// replacement ladder over it -- the exact double exposure select_repost_keys
// exists to prevent, in the one branch it never ran in.  It also broke the
// limiter's accounting in the unsafe direction: select_resting_keys runs
// UNCONDITIONALLY, so the failed-cancel tier was excluded from the XCH budget
// charge and then posted anyway, under-reserving against a budget built from
// spendable_balance (the 2026-08-23 zero-spendable shape).
//
// The gate is now simply "there were pending offers", which is `tier_classes`
// being non-empty -- so it lives in here, where a test can reach it.  The
// filter body is correct in the all-stale branch unchanged: cancelled_ids is
// the full-cancel result, and pending_keys still admits genuinely-new tiers.
//
// @param candidate_tiers  Tiers that survived every earlier Step 8 gate.
// @param tier_classes     Per-pending-offer staleness classification.  EMPTY
//                         means nothing was pending, so nothing can be a
//                         duplicate and every candidate is postable.
// @param cancelled_ids    Offer IDs selective_cancel reported as CANCELLED.
// @return The candidates whose slot was actually freed by a cancel, plus the
//         brand-new slots that had no pending offer at all, in input order.
//         An empty result means "post nothing this heartbeat".
// ---------------------------------------------------------------------------
[[nodiscard]] std::vector<TierQuote> select_postable_tiers(
    const std::vector<TierQuote>&                     candidate_tiers,
    const std::vector<execution::TierClassification>& tier_classes,
    const std::vector<std::string>&                   cancelled_ids);

// ---------------------------------------------------------------------------
// shift_schedule_to_floor -- push one tier-spacing schedule out to the
// minimum half-spread, preserving its inter-tier gaps.
//
// [S33 2026-09-05] Extracted from Step 7 so the per-schedule rule is
// reachable from ctest.  The shift used to be computed ONCE from the static
// tier_spacing_bps and applied to all three schedules, but build_raw_ladder
// prices from the activity controller's _bid/_ask schedules whenever they are
// filled, and those are interpolated up toward tier_spacing_max_bps -- in the
// low-activity case already wider than the floor.  Reusing the static
// schedule's delta stacked the whole shift on top of an already-compliant
// side schedule (base 100, adaptive 600, floor 400 -> 900 instead of 600),
// and the converse failed too: a side schedule narrower than the base one was
// not shifted at all.
//
// @param spacings           Schedule in bps, modified in place.  Read as
//                           non-decreasing, so spacings.front() is its
//                           innermost tier.
// @param min_half_spread_bps  The floor the innermost tier must clear.
// @return The shift actually applied, in bps; 0.0 when the schedule is empty
//         or already at/outside the floor (in which case it is untouched).
// ---------------------------------------------------------------------------
[[nodiscard]] double shift_schedule_to_floor(std::vector<double>& spacings,
                                             double min_half_spread_bps);

// ---------------------------------------------------------------------------
// ActivitySchedules / interpolate_activity_schedules -- Step 7's 24h
// activity-adaptive margin and tier-spacing controller.
//
// [S33 2026-09-05] Extracted from step_generate_ladder so the interpolation
// that sets the LIVE bid/ask margins is reachable from ctest -- see
// cpp/tests/test_activity_interpolation.cpp.
//
// THE COUPLING IS CROSS-SIDE BY DESIGN, and it is the part most likely to be
// "fixed" into a bug: alpha_bid (bid-side fill activity) drives the ASK
// schedule and alpha_ask drives the BID schedule.  When bids fill we are
// replenishing base inventory, so the ask side can safely tighten to sell it;
// when asks fill we are accumulating quote, so the bid side can tighten to
// buy.  A side that is NOT being replenished widens toward its maximum to
// demand a liquidity premium and protect inventory.
//
// INVERTED RANGES ARE CLAMPED, NOT REJECTED.  min_profit_margin_max_bps_override
// and tier_spacing_max_bps_override are validated only as positive at config
// load, and config.cpp cannot do better: the maximum has to be compared
// against the pair's EFFECTIVE minimum margin and the pair's resolved ladder
// spacing schedule, and neither operand exists until the ladder config is
// built here.  With max < min the interpolation runs BACKWARDS -- zero
// activity would tighten quotes instead of widening them, inverting the
// controller's protective contract on a live book.  Clamping each effective
// maximum up to its minimum degrades that pair to "no adaptive widening",
// which is exactly the controller-off behaviour, while a throw at load would
// refuse to boot the bot over one fat-fingered override (the S39 pid_min_mult
// reasoning in config.cpp, same call).  The clamp is loud: the call site warns
// once per pair on the flags returned here.
//
// @param alpha_bid       Bid-side activity in [0, 1] (clamped defensively);
//                        drives the ASK schedule.
// @param alpha_ask       Ask-side activity in [0, 1]; drives the BID schedule.
// @param min_margin_bps  Margin at or above target activity (the tight end).
// @param max_margin_bps  Margin at zero activity (the wide end).  Raised to
//                        min_margin_bps when configured below it.
// @param min_spacings    Base per-tier spacing schedule (the tight end).
//                        Tiers past its end default to 100 * (tier + 1) bps,
//                        matching the pre-extraction call site.
// @param max_spacings    Zero-activity per-tier schedule (the wide end).
//                        Tiers past its end, and any entry below the tier's
//                        minimum, fall back to that minimum.
// @param num_tiers       Length of the schedules to produce.
// @return Both margins and both spacing schedules, plus what was clamped.
//         The zero-activity end is never narrower than the active end.
// ---------------------------------------------------------------------------
struct ActivitySchedules {
    double bid_margin_bps{0.0};
    double ask_margin_bps{0.0};
    std::vector<double> bid_spacings;
    std::vector<double> ask_spacings;
    /// max_margin_bps was below min_margin_bps and was raised to it.
    bool margin_range_inverted{false};
    /// How many tiers had a configured maximum spacing below their base
    /// spacing and were raised to it; 0 when the schedule was well-formed.
    std::size_t spacing_tiers_inverted{0};
};

[[nodiscard]] ActivitySchedules interpolate_activity_schedules(
    double                     alpha_bid,
    double                     alpha_ask,
    double                     min_margin_bps,
    double                     max_margin_bps,
    const std::vector<double>& min_spacings,
    const std::vector<double>& max_spacings,
    std::size_t                num_tiers);

// ---------------------------------------------------------------------------
// BookActivity / fresh_book_depth -- the resting-depth half of Step 7's
// activity controller, with the staleness gate that term requires.
//
// [S33 2026-09-12] MarketDataFeed::competing_offers_ has no TTL and no
// pruner, and ingest_competing_offers is its only writer.  When the dexie
// offers fetch throws, Step 1 warns and CONTINUES, so the store keeps the
// previous cycle's book and get_competing_book hands it back unchanged --
// the same stale-book path Step 7's fetch comment documents.  Counting those
// retained offers as live depth holds alpha up, and because alpha
// interpolates DOWN toward the tight end (see interpolate_activity_schedules
// above), an offers outage would leave quotes TIGHT precisely when the
// controller is meant to widen them.
//
// SEEN IN THIS BLOCK -- NOT A WALL-CLOCK AGE.  [review] The heartbeat runs
// only when the polled height is STRICTLY greater than the last one
// processed (poll_loop_coro: `if (current_block > last_block_)`), so no two
// cycles ever share a height, and ingest re-stamps every surviving offer with
// the current one (step_update_market_state).  A retained book therefore
// always carries a SMALLER last_seen_block, and equality catches it on the
// very next heartbeat.
//
// An earlier revision of this function aged offers against the wall clock and
// was WRONG.  Blocks average ~52s, so a book retained across one block is
// routinely YOUNGER than any sane age threshold and would score FRESH --
// missing exactly the outage the gate exists for.  The review that asked for
// last_seen_block was right; this note records why, so the cheaper-looking
// wall-clock version does not come back.
//
// @param offers    The book as handed out by get_competing_book().
// @param now_block The height this heartbeat is processing.
// @return Fresh per-side counts, plus how many offers were ignored as stale
//         (0 in normal operation; nonzero means the offers feed is down).
// ---------------------------------------------------------------------------
struct BookActivity {
    std::size_t bids{0};
    std::size_t asks{0};
    std::size_t stale_ignored{0};
};

[[nodiscard]] BookActivity fresh_book_depth(
    const std::vector<CompetingOffer>& offers,
    BlockHeight                        now_block);

// ---------------------------------------------------------------------------
// xch_mark_price_mojos -- the XCH mark handed to PnLTracker::mark_to_market,
// denominated in one pair's quote units.
//
// [XCH-MTM-ISOLATION 2026-09-04] XCH is the wallet's reserve currency and its
// USD value is known authoritatively from CEX/anchors, so the mark must not be
// derived from an individual CAT book's local DEX spread.
//
// [S33 2026-09-05] The divisor must be the factor step_update_pnl REGISTERED
// for this pair, not the live one: mark_to_market converts both this price and
// the cost basis back to USD with the registered factor, so dividing by a
// different (live) factor yielded xch_usd * registered/live rather than
// canonical XCH USD, and the wallet's XCH mark hopped between pairs.  The
// carry map that holds the registered factor is also the grade gate that
// quote_usd_factor() bypasses.
//
// @param xch_usd_mojos      Canonical USD value of 1 XCH, in mojos.
// @param registered_factor  usd_per_quote_unit as REGISTERED for this pair;
//                           0 (or negative) means the pair was registered
//                           UNPRICEABLE.
// @return The mark in this pair's quote mojos, or 0 for "do not mark".
//         0 is deliberate for an unpriceable pair rather than falling back to
//         the CAT book's own mid -- and it is inert, because the same missing
//         factor makes mark_to_market zero that pair's basis, so the pair
//         contributes nothing either way.  See the call site.
// ---------------------------------------------------------------------------
[[nodiscard]] Mojo xch_mark_price_mojos(Mojo   xch_usd_mojos,
                                        double registered_factor);

// ---------------------------------------------------------------------------
// NodeHealthFlags / node_health_flags -- the full-node connectivity triple
// published to SystemHealthSnapshot by both metrics exporters.
//
// [S33 2026-09-05] CONNECTIVITY IS NOT SYNCHRONISATION.  Both exporters used
// to publish `node_synced = node_connected` and a hard `node_syncing = false`
// (the member backing it had no writer anywhere in the tree), so a node that
// answered a peak height while still catching up showed solid green and the
// GUI's "Full Node: Syncing..." state was unreachable during exactly the
// period an operator would be looking.  The derivation lives here, in one
// place both exporters call, so reinstating that copy is a change a test can
// see -- see cpp/tests/test_node_sync_state.cpp.
//
// [S33 2026-09-12, review] REACHABILITY IS NOT HEIGHT-SOURCE SELECTION, and
// this function was never the defect -- its `reachable` ARGUMENT was.  Both
// exporters passed an expression that required the node to be the SELECTED
// height source, so during an auto fallback a node that answers every probe
// while it catches up -- still behind the wallet, so still not the source --
// published connected=false and syncing=false, and the GUI read "Full Node:
// Disconnected" through exactly the catching-up period an operator is looking
// at.  `reachable` now means node_probe_is_live() below: a recent successful
// probe, which is what connectivity actually is.
//
// @param reachable            A node PROBE succeeded recently -- see
//                             node_probe_is_live().  NOT "the node is the
//                             selected height source".
// @param node_reports_synced  `sync.synced` from the blockchain-state
//                             response (rpc::ChiaFullNodeRPC::last_sync_state).
// @param node_reports_syncing `sync.sync_mode` from the same response.
// @return The triple to publish.  An unreachable node reports NEITHER synced
//         nor syncing: the cached reading is stale and must not be republished
//         (e.g. on a wallet-sourced heartbeat).
// ---------------------------------------------------------------------------
struct NodeHealthFlags {
    bool connected{false};
    bool synced{false};
    bool syncing{false};
};

[[nodiscard]] NodeHealthFlags node_health_flags(
    bool reachable, bool node_reports_synced, bool node_reports_syncing);

// ---------------------------------------------------------------------------
// node_probe_is_live -- has the full node answered recently?
//
// [S33 2026-09-12] The freshness half of the health triple, kept separate from
// height-source SELECTION on purpose.  A syncing node is reachable and not
// selected at the same time; folding the two together is what published
// "Disconnected" during a catch-up.
//
// It still has to keep the property the height-source gate was there to
// protect: last_sync_state() is a CACHE, so a wallet-sourced heartbeat must
// not republish a node reading taken minutes ago as if the node had just
// answered.  Freshness, not selection, is what actually delivers that -- an
// outage stops producing successful probes, and the window closes on its own.
//
// @param node_client_open   The node RPC client exists and is open.
// @param last_probe         When the last SUCCESSFUL node probe answered.
//                           Default-constructed means "never in this run",
//                           which is not live: the cached sync flags are then
//                           still their zero-initialised defaults.
// @param now                Monotonic reference point (steady_clock).
// @param liveness_window    How long a probe stays evidence of reachability.
// @return Whether the cached node reading may be published at all.
// ---------------------------------------------------------------------------

/// How long one successful node probe stands as evidence of reachability.
///
/// Sized off the THROTTLED probe cadence, not guessed: while the engine is on
/// the wallet fallback it probes the node every kNodeProbeEveryNPolls (10)
/// polls at kPollInterval (5s), i.e. every ~50s.  A window below that would
/// blink the gauge dark between two successful probes of a perfectly healthy
/// recovering node -- the same false "Disconnected" this finding is about, one
/// layer down.  3x the cadence absorbs a slow answer and a missed probe, and
/// still darkens the gauge ~2.5 minutes into a real outage.
inline constexpr std::chrono::seconds kNodeProbeLivenessWindow{150};

[[nodiscard]] bool node_probe_is_live(
    bool                                  node_client_open,
    std::chrono::steady_clock::time_point last_probe,
    std::chrono::steady_clock::time_point now,
    std::chrono::seconds liveness_window = kNodeProbeLivenessWindow);

// ---------------------------------------------------------------------------
// dexie_probe_is_live -- has a Dexie request answered recently?
//
// [review 3997548811] The Dexie status dot was driven by `metrics_connected`,
// which reports only whether the GUI can scrape THIS engine's Prometheus
// endpoint.  That is engine health, not venue reachability: with the engine
// healthy and every Dexie ticker failing, the dot stayed green.  This is the
// signal the dot needs, published BY the engine about the venue.
//
// Deliberately a separate function from node_probe_is_live rather than a
// shared one: the two windows differ because the two cadences differ (the
// node is probed on a poll throttle, Dexie on block arrival), and each
// window has to be justified against its own cadence.  The SHAPE is
// identical on purpose.
//
// @param dexie_client_open  The Dexie client exists and is open.
// @param last_success       When a Dexie request last ANSWERED.
//                           Default-constructed means "never in this run",
//                           which is not live.
// @param now                Monotonic reference point (steady_clock).
// @param liveness_window    How long one answer stands as evidence.
// @return Whether Dexie may be reported reachable at all.
// ---------------------------------------------------------------------------

/// How long one successful Dexie request stands as evidence of reachability.
///
/// Sized off the real cadence, not guessed.  step_update_market_state is
/// BLOCK-gated at both call sites -- run_startup_analysis skips on
/// `current_block <= last_analysis_block`, and on_new_block_coro is entered
/// only under `current_block > last_block_` -- so Dexie tickers are fetched
/// once per NEW BLOCK, not once per kPollInterval.
///
/// Chia's block time averages ~52s, but the mean is the wrong statistic to
/// size a window against: this engine's own logs record a worst single
/// interval of 181 s over 2,418 measured (see the cadence note in
/// run_startup_analysis).  A 3x-the-mean window (~156 s) would therefore
/// blink this gauge dark on ONE legitimately slow block -- precisely the
/// false "Disconnected" that kNodeProbeLivenessWindow's own sizing note
/// exists to prevent.  181 s plus one further block (~52 s) is 233 s;
/// 300 s rounds that up with margin and still darkens the gauge five
/// minutes into a real outage.
///
/// KNOWN COUPLING, stated rather than hidden: because Step 1 runs only on
/// block arrival, a CHAIN stall also darkens this gauge.  That is the
/// intended reading -- with no heartbeat the engine has no current evidence
/// Dexie is reachable, and fail-closed on absent evidence is the rule the
/// node and wallet dots already follow.
inline constexpr std::chrono::seconds kDexieProbeLivenessWindow{300};

[[nodiscard]] bool dexie_probe_is_live(
    bool                                  dexie_client_open,
    std::chrono::steady_clock::time_point last_success,
    std::chrono::steady_clock::time_point now,
    std::chrono::seconds liveness_window = kDexieProbeLivenessWindow);

// ---------------------------------------------------------------------------
// Engine -- the top-level orchestrator.
//
// Owns all subsystems and drives the per-block heartbeat loop.
// ---------------------------------------------------------------------------

namespace util {
// [shutdown-flag-race] Defined in xop/util/shutdown_flag.hpp, which only
// engine.cpp includes: declared here so a change to that decision header does
// not rebuild every translation unit that includes engine.hpp.
enum class ShutdownFlagSite : int;
struct ShutdownFlagDecision;
}  // namespace util

namespace accounting {
// [OPTIONS-CAPITAL] Defined in xop/accounting/options_transfer.hpp, which
// only engine.cpp includes.
struct OptionsFlow;
struct OptionsTopUpRow;
}  // namespace accounting

class Engine {
public:
    // -- Construction --------------------------------------------------------

    /// Construct the engine, creating all subsystems from the given config.
    ///
    /// @param config   Fully validated application configuration.
    /// @param dry_run  If true, the engine simulates all wallet operations
    ///                 without broadcasting transactions on-chain.  Useful
    ///                 for integration testing against a live full node.
    /// @param process_identity  This process's PID and start instant, from
    ///                 util::capture_process_identity() as the first
    ///                 statement of main(). A data/shutdown.flag stop request
    ///                 is honoured only if it names this PID (or no PID) and
    ///                 was written at or after this start.
    ///
    /// @throws std::runtime_error if any subsystem fails to initialise.
    Engine(const AppConfig& config, bool dry_run,
           util::ProcessIdentity process_identity);

    /// [RELOAD] Tell the engine which files its config was loaded from so
    /// a GUI save can be re-read live. Optional: never calling it simply
    /// leaves the reload flag ignored (tests, embedded use).
    void set_config_paths(std::string config_path, std::string secrets_path);

    /// Destructor.  Calls shutdown() if the engine is still running.
    ~Engine();

    // Non-copyable, non-movable -- owns io_context and subsystem lifetimes.
    Engine(const Engine&)            = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&)                 = delete;
    Engine& operator=(Engine&&)      = delete;

    // -- Lifecycle -----------------------------------------------------------

    /// Open all connections (full node, wallet, dexie), initialise the
    /// Prometheus exporter, and enter the main polling loop.
    ///
    /// This method blocks the calling thread until shutdown() is invoked
    /// (typically from a signal handler or a separate control thread).
    ///
    /// @throws std::runtime_error if connection setup fails.
    void run();

    /// Signal the engine to stop gracefully.
    ///
    /// 1. Sets the bot status to ShuttingDown.
    /// 2. Cancels the polling timer.
    /// 3. Cancels all outstanding offers (on-chain, secure) -- OR, [S74] when
    ///    the stop policy is "keep", cancels nothing, writes no cancel intent,
    ///    disarms the dead man's switch and reports what was left resting.
    ///    The policy is the stop request's (a shutdown.flag "offers=" line,
    ///    latched by evaluate_shutdown_flag before it calls this) or else
    ///    engine.shutdown_offers; a signal carries none, so Ctrl+C and SIGTERM
    ///    follow the config default (xop/util/stop_offers_policy.hpp).
    /// 4. Closes all RPC connections.
    /// 5. Shuts down the Prometheus exporter.
    /// 6. Sets the bot status to Stopped.
    ///
    /// Safe to call from any thread (posts work to the io_context).
    /// Idempotent: calling shutdown() more than once is a safe no-op.
    void shutdown();

    /// True while the engine is in the Running state.
    [[nodiscard]] bool is_running() const noexcept;

    // -- Accessors (for testing / diagnostics) --------------------------------

    /// Read-only reference to the shared global state.
    [[nodiscard]] const State& state() const noexcept;

    /// Read-only reference to the database.
    [[nodiscard]] const Database& database() const noexcept;

    /// The most recent block height processed by the engine.
    [[nodiscard]] BlockHeight last_processed_block() const noexcept;

    /// True if the engine was constructed in dry-run mode.
    [[nodiscard]] bool is_dry_run() const noexcept;

private:
    // -- Main loop -----------------------------------------------------------

    /// [T1-03] Launch the native coroutine polling loop via co_spawn.
    /// Replaces the old start_polling() + poll_block_height() pair that
    /// used co_spawn(use_future).get() -- a deadlock-prone pattern when
    /// ioc_.run() is on the same thread as .get().
    ///
    /// The coroutine sleeps for kPollInterval between polls and co_awaits
    /// all async operations directly, keeping the io_context free.
    void start_polling();

    /// [T1-03] Native coroutine polling loop.  Runs indefinitely on the
    /// io_context, yielding between polls via a steady_timer co_await.
    /// All RPC calls are co_awaited directly -- no use_future/.get().
    boost::asio::awaitable<void> poll_loop_coro();

    /// [T1-03] Execute the 13-step per-block heartbeat cycle as a
    /// coroutine.  Steps 2 and 8 contain async RPC calls that are
    /// co_awaited rather than blocking via use_future.
    ///
    /// The 13 steps (from Section 13 of the strategy document):
    ///
    ///  1. Update market state (prices from DEX + CEX)
    ///  2. Process any fills from this block
    ///  3. Update volatility, PIN, regime estimates
    ///  4. Compute optimal quotes (A-S / GLFT)
    ///  5. Apply spread optimizer adjustments
    ///  6. Apply risk limits (no-loss floor, concentration, CAT and pair caps)
    ///  7. Generate multi-tier offer ladder
    ///  8. Cancel stale offers, post new ones
    ///  9. Check arbitrage opportunities
    /// 10. Run hedging layer (compute skew, NHE)
    /// 11. Update PnL attribution
    /// 12. Export metrics to Prometheus
    /// 13. Check alert rules
    ///
    /// @param block_height  The new block height to process.
    boost::asio::awaitable<void> on_new_block_coro(BlockHeight block_height);

    // -- Per-step helpers (map 1:1 to the 13 steps) ---------------------------

    /// Step 1: Fetch latest prices from dexie and CEX feeds; update the
    /// MarketDataFeed and write MarketSnapshots into State.
    /// [T1-02] Coroutine: co_awaits dexie async methods (thread-pool dispatch).
    /// [T3-24] Sets market_data_valid per pair for dependency gating.
    boost::asio::awaitable<void> step_update_market_state(BlockHeight block_height);

    /// Step 2: Poll the wallet for settled offers, detect fills, record
    /// them in the Database and update positions in State.
    /// [T1-03] Coroutine: co_awaits offer_mgr_->detect_fills().
    boost::asio::awaitable<void> step_process_fills(BlockHeight block_height);

    /// Step 3: Feed the latest mid-price into the VolatilityEstimator and
    /// AdverseSelectionEstimator; update the regime classification.
    void step_update_analytics(BlockHeight block_height);

    /// [AS-WARM] Warm-start every pair's VolatilityEstimator from the
    /// persisted snapshots table at startup (mirrors
    /// PnLTracker::rehydrate_from_db for P&L), so the estimator is ready on
    /// the FIRST tick after a restart instead of after ~32 h of
    /// uninterrupted uptime.  Pairs with sparse history stay cold and keep
    /// the existing sigma-floor behaviour.
    void warm_start_volatility_estimators();

    /// Step 4: Invoke the active strategy (A-S or GLFT) to compute optimal
    /// bid/ask quotes for each enabled pair.
    void step_compute_quotes(BlockHeight block_height);

    /// Step 5: Pass the raw strategy quotes through the SpreadOptimizer to
    /// apply the four-component spread model and dynamic adjustments.
    void step_apply_spread_optimizer(BlockHeight block_height);

    /// Step 6: Apply pre-trade risk checks (never-sell-at-loss, inventory
    /// concentration limits, single-CAT cap, pair-capital cap).  No Kelly
    /// sizing: InventoryTracker::compute_kelly_size has no production caller.
    void step_apply_risk_limits(BlockHeight block_height);

    /// [PACE 2026-09-13] Pace controller glue (the decisions live in
    /// xop/strategy/pace_controller.hpp).  Heartbeat, immediately before
    /// Step 6: top up the targeted assets' cached wallet balances when no
    /// other writer kept them fresh (at most one RPC per asset per half the
    /// freshness bound) ...
    asio::awaitable<void> refresh_pace_balances(BlockHeight block_height);

    /// ... then gather the pace inputs, run strategy::pace::decide, and store
    /// each pair's plan in cycle_[pair].pace.  Disabled: clears every plan and
    /// map, so a live disable leaves no stale latch behind.
    void step_evaluate_pace(BlockHeight block_height);

    /// Step 8, before the main loop: manage the resting offers of pace-managed
    /// pairs -- hard TTL and crossing for an idle (hold, no-quote or empty)
    /// ladder, and the increasing-side, absent-tier and budget cancels.
    asio::awaitable<void> step_enforce_pace_caps(BlockHeight block_height,
                                                 std::uint64_t recommended_fee);

    [[nodiscard]] strategy::pace::PaceParams pace_params_from_config() const;

    /// "XCH" -> "xch"; any other symbol -> the asset id of the first
    /// configured pair leg whose upper-cased symbol equals it.
    [[nodiscard]] std::optional<std::string> pace_asset_id_for_key(const std::string& key) const;

    /// Step 7: Expand the risk-filtered quotes into a multi-tier offer
    /// ladder via the LiquidityEngine.
    void step_generate_ladder(BlockHeight block_height);

    /// Derive an INDEPENDENT, TRIANGULATED fair value for every enabled pair
    /// and push it into MarketDataFeed.  Called once per heartbeat at the end
    /// of Step 1, after the dexie and AMM ingests, so the solve sees this
    /// heartbeat's observations.
    ///
    /// Assets are nodes and pairs are edges; the external USD feed anchors
    /// whichever assets it lists.  Each pair is then priced by a weighted
    /// least-squares solve (xop::fv::solve_pair) run with THAT PAIR'S OWN BOOK
    /// EDGE DELETED, which is what makes the result independent of the book it
    /// validates.  Edge weights are 1/sigma^2 from observable quality only --
    /// book width, heartbeats since the mid last moved, resting depth -- so a
    /// frozen or very wide book contributes almost nothing.  No pair or asset
    /// is special-cased anywhere in the implementation.
    ///
    /// Publishes, per pair: the price, the solve's own 1-sigma, the
    /// CONSISTENCY RESIDUAL between that pair's book and the rest of the
    /// graph, and a confidence tier.  When no estimate survives the weights
    /// the tier is Unavailable and Step 7 widens instead of clamping; it never
    /// falls back to the book being validated.
    void update_fair_values();

    /// Step 8: Cancel offers that have exceeded their TTL and post the new
    /// offer ladder via the OfferManager.
    /// [T1-03] Coroutine: co_awaits cancel_stale() and post_quotes().
    /// [T2-09] Captures actual wallet offer IDs and persists to DB.
    boost::asio::awaitable<void> step_manage_offers(BlockHeight block_height);

    /// Step 9: Scan for CEX-DEX, cross-DEX, triangular, cross-bridge, and
    /// crossed-book arbitrage opportunities.  Takes crossed-book offers
    /// when profitable (Dexie has no matching engine).
    /// [T9-01] Coroutine: co_awaits wallet take_offer for crossed books.
    boost::asio::awaitable<void> step_check_arbitrage(BlockHeight block_height);

    /// Step 9d helper: opportunistically recycle near-mid asks into maker
    /// inventory when they are discounted enough to cover round-trip costs.
    boost::asio::awaitable<void> step_run_midpoint_recycling(
        BlockHeight block_height);

    /// XCH Recovery Mode: check balance, manage mode transitions, and
    /// scan for cheap XCH asks to take when in recovery.
    boost::asio::awaitable<void> step_xch_recovery(BlockHeight block_height);

    /// Step 9e: Buyer -- dedicated opportunistic offer-taker flow.
    /// Scans Dexie order books for offers meeting profitability criteria
    /// defined in a separate buyer.yaml config.  Aware of maker settings
    /// (inventory limits, recovery mode, wallet health, fee budgets).
    boost::asio::awaitable<void> step_run_buyer(BlockHeight block_height);

    /// Step 9f: Drift corrector -- active asset rebalancer.  When an asset's
    /// portfolio share is outside target +/- trigger_factor*tolerance, scan
    /// Dexie for competitively-priced offers that, if taken, push the
    /// portfolio back toward target allocations.  Hysteresis: stop taking
    /// once back inside target +/- exit_factor*tolerance.
    boost::asio::awaitable<void> step_run_drift_corrector(BlockHeight block_height);

    /// Step 10: Compute inventory skew adjustments, NHE, portfolio-level
    /// netting, and statistical pairs hedging suggestions.
    void step_run_hedging(BlockHeight block_height);

    /// [review #251] Reads each pair's last NHE window of maker fills back
    /// from trade_log, once, before Step 2 feeds that pair anything.
    void seed_nhe_windows(BlockHeight block_height);

    /// [review #251] seed_nhe_windows, then every window pruned at
    /// `block_height` and the latch of each emptied one re-armed: before
    /// Step 2 adds this heartbeat's fills.
    void refresh_nhe_windows(BlockHeight block_height);

    /// Step 11: Mark-to-market inventory, attribute spread/inventory/fee
    /// PnL, and persist a snapshot to the Database.
    void step_update_pnl(BlockHeight block_height);

    /// Step 12: Push all metric families to the Prometheus exporter.
    void step_export_metrics(BlockHeight block_height);

    /// Step 13: Evaluate the 14 alert rules and dispatch any triggered
    /// alerts to Telegram.
    void step_check_alerts(BlockHeight block_height);

    /// Coin pool maintenance: ensure enough pre-split XCH coins exist
    /// for concurrent multi-tier offer creation.  Called at startup and
    /// periodically (every coin_pool_interval_blocks).  Uses CoinManager
    /// ensure_split() to self-send if the free coin count is too low.
    /// [COINPOOL-TOKEN 2026-11-01] `tokens_only` runs just the per-token CAT
    /// pools (strategy.cat_coin_pool_tokens), every heartbeat, without
    /// touching the XCH pool or the periodic schedule.
    boost::asio::awaitable<void> step_maintain_coin_pool(BlockHeight block_height,
                                                         bool tokens_only = false);

    // -- Connection management -----------------------------------------------

    /// [CRITICAL-1] Open connections to the Chia full node, wallet, and dexie
    /// API.  Converted from void to awaitable<void> so it can be co_awaited
    /// from poll_loop_coro() while ioc_ is already running -- eliminates the
    /// deadlock caused by co_spawn(use_future).get() before ioc_.run().
    /// ISO/IEC 27001:2022: connection lifecycle is audit-logged.
    /// ISO/IEC 5055: no blocking .get() on the event loop thread.
    boost::asio::awaitable<void> open_connections();

    /// Close all RPC/API connections.
    void close_connections();

    // -- Configuration -------------------------------------------------------

    /// Immutable copy of the application configuration.
    AppConfig config_;

    /// Dry-run mode flag.
    bool dry_run_;

    /// True only when the OPERATOR configured wallet-only.
    ///
    /// Distinct from `wallet_only_mode_`, which also becomes true when
    /// `mode: auto` fails to reach the node AT STARTUP. Conflating the two
    /// made the S28 recovery probe unreachable in exactly the case it was
    /// written for: a startup node failure set wallet_only_mode_, and the
    /// probe was guarded on that same flag, so a node that came back later
    /// was never noticed and the engine stayed on the wallet forever.
    bool wallet_only_configured_{false};

    /// Polls between full-node recovery probes while on the wallet.
    ///
    /// The probe is awaited inline and get_block_height() retries four times
    /// at up to 30s each, so probing every poll paid ~2 minutes of heartbeat
    /// latency during an outage to detect a minutes-scale event sooner.
    static constexpr int kNodeProbeEveryNPolls = 10;
    ///
    /// Starts at 0, not at the threshold. Seeding it full made the FIRST
    /// wallet-sourced poll probe immediately -- so the very heartbeat that
    /// the fallback exists to deliver, right after six failed node polls,
    /// still waited through a four-attempt node probe. The node has just
    /// failed six times; there is nothing to learn by asking again at once.
    int                  node_probe_skips_{0};

    /// Consecutive full-node polls that answered without advancing.
    ///
    /// height_is_usable() accepts height == last_block_, so a frozen node
    /// resets the failure streak forever and the wallet fallback is never
    /// reached. A node that says yes and never moves is a dead node.
    std::uint32_t        node_no_progress_polls_{0};

    /// [S33 2026-09-12] When the full node last ANSWERED a probe, which is a
    /// different question from whether it is the selected height source.
    /// Stamped by every successful get_block_height() -- the main loop's node
    /// branch and its throttled recovery probe, and both of the analysis
    /// loop's -- including the answers that are rejected as a height (behind
    /// the wallet, not advancing).  Those rejections are exactly the syncing
    /// node whose reachability the health gauges used to deny.
    std::chrono::steady_clock::time_point node_last_probe_{};

    /// [review 3997548811] When a Dexie request last ANSWERED.  Stamped in
    /// Step 1 on a returned ticker -- reachability, which is a different
    /// question from whether the prices were usable: a ticker that answers
    /// with price_last == 0 still proves the venue is up, and the separate
    /// per-pair market_data_valid already carries usability.
    std::chrono::steady_clock::time_point dexie_last_success_at_{};

    /// The reachability argument both metrics exporters pass to
    /// node_health_flags(), in ONE place.  They share that function precisely
    /// so there is a single rule; each computing its own expression is how
    /// they came to disagree (one asked the height source, the other asked
    /// whether this poll had used the wallet).
    [[nodiscard]] bool node_probe_live_now() const;

    /// The Dexie reachability argument both metrics exporters publish, in
    /// ONE place -- same reason as node_probe_live_now() above: two sites
    /// each computing their own expression is how they came to disagree.
    [[nodiscard]] bool dexie_probe_live_now() const;

    /// The RUNTIME latch disabling full-node-dependent behaviour.
    ///
    /// [review] No longer only a startup decision. It is set by
    /// open_connections() from config_.chia.mode and reachability, AND at
    /// runtime when the height source falls back to the wallet -- and
    /// cleared again when the node recovers. Anything that must not await a
    /// dead node (the adaptive-fee path, for one) reads this;
    /// height_source_ is what drives the source transitions themselves.
    bool wallet_only_mode_{false};

    /// [S31] Dead man's switch.  Its own thread and its own io_context by
    /// necessity, not preference: the engine runs a SINGLE ioc_.run(), so a
    /// watchdog posted to that context is starved by exactly the stall it
    /// exists to detect.  The 2026-08-25 log contains one cycle recorded as
    /// "processed in 14241482 ms" -- 3.96 hours during which nothing else on
    /// that thread ran.
    std::thread               watchdog_thread_;
    std::atomic<std::int64_t> last_beat_ms_{0};
    std::atomic<bool>         watchdog_stop_{false};

    /// Set once the switch has fired, and never cleared without a restart.
    ///
    /// Distinct from the Watchdog's own `fired_`, which re-arms on a newer
    /// heartbeat -- correct for suppressing repeat cancel RPCs, wrong as a
    /// trading gate.  A stalled cycle that finally completes stamps a fresh
    /// beat, and without this flag the very next Step 8 would post a new
    /// ladder on top of cancel spends that may not have confirmed yet.
    /// Restart-only for the same reason `breaker_pause_active_` is: the
    /// switch firing means the book state is unknown until a human looks.
    std::atomic<bool>         watchdog_fired_{false};
    bool                      watchdog_skip_warned_{false};

    /// Serialises watchdog_cancel_book() so there is ONE authoritative
    /// outcome per cancel.
    ///
    /// Two threads can reach it: the watchdog thread when the switch fires,
    /// and run() on the abnormal-exit path.  Concurrently they would issue
    /// duplicate SECURE spends -- real fees, and two attempts contending for
    /// the same coins, which is how one of them fails for a reason that has
    /// nothing to do with the book -- and report contradictory outcomes,
    /// with the 60-second per-rule cooldown suppressing whichever alert
    /// arrived second.  The operator would then be told the opposite of what
    /// happened, or told nothing.
    ///
    /// A mutex rather than a one-shot claim flag: the watchdog may
    /// legitimately fire again on a LATER stall, and a retry after a failed
    /// cancel is exactly what should still be allowed to happen.
    std::mutex                watchdog_cancel_mtx_;

    /// A graceful shutdown has claimed the cancellation, and when it started.
    ///
    /// [review] The watchdog stays ARMED through the graceful cancel, and it
    /// must: stop_watchdog() runs after ioc_.run() returns, so a cancel_all()
    /// that never comes back means ioc_.stop() is never reached and the
    /// watchdog is the only thing left that can retract the book. Disarming
    /// it at the top of shutdown() -- the obvious fix -- would convert the
    /// wedged-shutdown case into total silence over a live book, which is the
    /// incident the switch was built for.
    ///
    /// So the two paths hand off rather than exclude. While this claim is
    /// held the watchdog SKIPS its duplicate RPC (no second secure spend
    /// against coins the graceful path is already spending, and no
    /// contradictory outcome with the cooldown suppressing whichever alert
    /// arrives second) -- but only for a bounded grace. Past that the
    /// graceful cancel is presumed failed and the watchdog fires anyway, so
    /// a cancel that hangs forever cannot muzzle it.
    ///
    /// An atomic rather than holding watchdog_cancel_mtx_ across the
    /// co_await: a lock_guard spanning a suspension point is legal here only
    /// because ioc_ is single-threaded today, and becomes undefined the
    /// moment it is not.
    std::atomic<bool>         graceful_cancel_active_{false};
    std::atomic<std::int64_t> graceful_cancel_started_ms_{0};

    // -- [PEGSUSPEND] Asset-level peg suspension ---------------------------
    //
    // Pair-level depeg detection watches a stable/stable pair's own mid;
    // it is blind to the case that mattered on 2026-08-25, a WRAPPER
    // losing its peg while every pair priced IN it looks healthy. Each
    // declared enforced asset is observed in USD through a route that does
    // not pass through its own par; a sustained bail latches a suspension
    // that (a) stops declared_usd_par() honouring the par, (b) gates every
    // pair touching the asset out of quoting AND the taker paths, and (c)
    // cancels their resting offers at the transition. The latch clears
    // only through the operator's re-enable flag file -- a healed chart is
    // not a healed bridge.
    std::unordered_map<std::string, risk::PegRuntime> asset_peg_rt_;
    std::filesystem::path peg_reenable_flag_path_;

    /// [CIRCANCHOR 2026-09-02] Last time we told the operator that an
    /// asset's peg detector is inoperative because the only USD anchor
    /// available is that asset's own declared par.
    ///
    /// This is an operator-facing condition, not a debug detail -- the
    /// detector is blind for as long as it lasts -- so it logs at warn
    /// rather than joining the debug line that covers a transient junk
    /// book. It also repeats every heartbeat of the outage, hence the
    /// throttle. Deliberately NOT a new AlertRule: the warn line plus the
    /// existing StablecoinDepeg channel is the right scope, and expanding
    /// alert plumbing here would bury the fix.
    std::unordered_map<std::string, std::chrono::steady_clock::time_point>
        peg_circular_anchor_warned_at_;

    // -- [RELOAD] Config hot-reload: live pair disable ---------------------
    //
    // A GUI Save writes config.yaml and touches data/config_reload.flag;
    // the engine consumes the flag each heartbeat, re-parses the file, and
    // applies exactly one kind of change live: a pair going enabled ->
    // disabled (flag flipped in place, resting offers cancelled). Enabling
    // a pair, adding/removing pairs, and every other field are reported as
    // restart-required -- their subsystems are built at construction. See
    // config_reload.hpp for the full rationale.
    std::filesystem::path config_reload_flag_path_;
    std::string config_file_path_;    ///< empty => hot-reload disabled
    std::string secrets_file_path_;

    /// Pairs disabled by a live reload whose resting offers have NOT yet
    /// been cleanly submitted for cancel. Swept every heartbeat until
    /// empty -- OFF MEANS FLAT is an invariant, not an attempt.
    std::unordered_set<std::string> reload_pending_cancel_;
    /// True while the operator has been told the cancel failed; cleared
    /// (with a follow-up alert) when a retry finally succeeds.
    bool reload_cancel_alert_pending_ = false;
    /// [review 2026-09-13, round 4] Set by every sweep_reload_disabled_offers
    /// run that gets past its empty check: true when it only DEFERRED the
    /// cancel because an operator Cancel All was in flight.  A deferral is
    /// not a failure, and the reload alerts must not call it one.
    bool reload_cancel_deferred_ = false;
    /// [review 2026-09-13, round 4] The pending alert above stands for a
    /// deferred cancel, not a failed one.
    bool reload_cancel_alert_deferred_ = false;
    /// mtime of a flag file that could not be DELETED (AV lock, perms):
    /// skip re-processing until the file changes, instead of re-parsing
    /// the config and spamming the log every heartbeat.
    std::optional<std::filesystem::file_time_type> reload_flag_stuck_mtime_;

    asio::awaitable<void> check_config_reload_flag();
    asio::awaitable<bool> sweep_reload_disabled_offers();

    // -- [LIVECFG 2026-10-25] The rest of the saved file, live --------------
    //
    // Beyond the disables above, a reload now adopts every setting except
    // the restart-only list in config_live_apply.hpp: config_ is assigned in
    // place (pairs element by element, so pair_config_map_ stays valid) and
    // each subsystem that cached a value at construction is handed the new
    // one. Validated in full BEFORE anything changes: a save one subsystem
    // would refuse applies nothing, exactly like a save that fails to parse.

    /// Throws std::invalid_argument naming the first refusal. Pure: builds
    /// throwaway subsystems from `cfg`, touches no engine state.
    static void validate_live_config(const AppConfig& cfg);

    /// Assign `merged` (a plan_live_config() result) into config_ and push
    /// it into the subsystems. Call only after validate_live_config().
    void apply_live_config(const AppConfig& merged);

    /// A plan whose apply was held back because an operator Cancel All was
    /// walking the book (the detached cancel coroutine reads OfferManager
    /// state across awaits). Applied on the first heartbeat after it clears.
    std::optional<LiveConfigPlan> reload_deferred_plan_;
    std::string reload_deferred_request_id_;   ///< its request id

    /// Write data/config_reload.result.json for the GUI: what the last
    /// processed save did. `status` is "applied", "deferred" or "rejected".
    void write_reload_result(const std::string& status,
                             const std::string& error,
                             const std::vector<std::string>& restart_required);
    std::filesystem::path config_reload_result_path_;
    /// The request id the GUI wrote into the flag being answered ("reload
    /// <id>"), echoed as request_id so the GUI matches answer to request
    /// exactly. Empty for a flag without one.
    std::string reload_request_id_;

    /// [LIVECFG] risk.watchdog_stall_seconds as the dead man's switch was
    /// armed with. The watchdog THREAD reads this, never config_.risk, which
    /// a reload assigns on the engine thread.
    std::uint32_t watchdog_stall_seconds_{0};

    /// [LIVECFG] engine.shutdown_offers, readable from the signal thread that
    /// may run shutdown(); a reload updates it with the rest of the file.
    std::atomic<util::StopOffersPolicy> shutdown_offers_policy_{
        util::StopOffersPolicy::Cancel};

    // -- [STOPDRAIN v0.10.7] Stopped means draining, never unmanaged -------
    //
    // The operator's OFF stops NEW offers immediately (pause flag) but no
    // longer force-cancels the book: resting offers drain through the TTL
    // sweep below, which runs precisely while Step 8 is pause-skipped.
    // Cancel All is the immediate version -- a flag file the GUI writes,
    // consumed on the fast poll path. Risk paths (peg suspension, live
    // pair-disable, dead man's switch) still cancel immediately; those
    // fire when something is WRONG and a drain is exposure to it. The
    // P&L breakers (drawdown, rolling-window, S27 unvaluable, ledger
    // control) do NOT cancel -- they pause posting and the book drains
    // via the same TTL sweep, which also runs in the breaker skip branch.
    std::filesystem::path cancel_all_flag_path_;
    bool cancel_all_inflight_ = false;
    /// [review 2026-09-13, round 4] When operator Cancel All last saw its
    /// wallet-wide sweep get no usable answer, and which tracked offers State
    /// already had a cancel in flight for just before that sweep.  shutdown()
    /// reads both: a stop while that branch runs sends no second wallet-wide
    /// sweep before the rest of the wait, and those offers are no evidence the
    /// sweep ran.  [round 5] The branch clears both when it ends any way other
    /// than a shutdown request.  ioc_ thread only, like cancel_all_inflight_.
    std::optional<std::chrono::steady_clock::time_point> unanswered_sweep_at_;
    std::unordered_set<std::string> unanswered_sweep_pending_before_;
    /// [R2 #20] Durable engine-side gate: true from the operator's
    /// cancel-all until every marked cancel CONFIRMS (no tracked offer
    /// still cancel_pending). Unlike cancel_all_inflight_ (submission),
    /// this survives to confirmation, gates Step 8 regardless of GUI
    /// state, and is published as the "cancels_pending" posting gate.
    bool cancel_all_draining_ = false;
    /// [Copilot review] mtime of a cancel_all.flag that could not be
    /// deleted: its request ran once; skip until the file changes.
    std::optional<std::filesystem::file_time_type> cancel_all_stuck_mtime_;

    // [STOPDRAIN review #0] Drain-failure escalation. The TTL sweep is the
    // ONLY manager of a stopped book; a sweep that fails silently is the
    // 2026-08-25 unmanaged-book shape wearing a log line. Consecutive
    // failed cycles alert and publish a gauge the GUI turns into chip
    // text; any clean cycle resets.
    int stopdrain_failed_cycles_ = 0;
    bool stopdrain_alerted_ = false;

    // [STOPDRAIN review #3] Set when the dead man's switch could not
    // cancel the book: the one state where offers are live, unmanaged,
    // AND unowned. The Step 8 skip branch then runs the TTL sweep as the
    // fallback drain (still never posts).
    std::atomic<bool> watchdog_cancel_failed_{false};

    asio::awaitable<void> step_sweep_stale_offers(BlockHeight block_height);
    void check_cancel_all_flag();

    // [STOPDRAIN review #7] data/shutdown.flag: the GUI's graceful-close
    // request. On Windows the bridge cannot deliver SIGINT, so terminate()
    // used to hard-kill the engine past its shutdown cancel -- closing the
    // GUI mid-drain left the book resting unmanaged.
    //
    // [shutdown-flag-race 2026-09-12] The GUI's request is ADDRESSED. A flag
    // is honoured only if it names this PID -- or no PID, as a hand-written
    // flag does -- and was written at or after this process started
    // (xop/util/shutdown_flag.hpp). One for another PID, an older one or a
    // malformed one is removed and never inherited; one that cannot be judged
    // (unreadable, or its age or this PID unknown) is left in place. The
    // pre-fix "any flag under 60 s old" rule let engine 11616 honour a request
    // written for the engine a new GUI had just killed. The constructor sweeps
    // once (BootSweep: discard, never stop); the fast poll, the analysis poll
    // and the boot checkpoints act on it (Checkpoint).
    std::filesystem::path shutdown_flag_path_;
    util::ProcessIdentity process_identity_{};
    /// An undecidable flag (Keep) is warned about once per appearance.
    bool shutdown_flag_keep_warned_{false};
    /// Read the flag, decide, and act for `site`. Callers ignore the returned
    /// decision, so this is deliberately NOT [[nodiscard]].
    util::ShutdownFlagDecision evaluate_shutdown_flag(util::ShutdownFlagSite site);
    void check_shutdown_flag();
    /// A boot stop checkpoint: evaluates the flag, then reports whether a stop
    /// (flag or signal) is requested. On true the caller must co_return --
    /// shutdown() has already spawned the continuation that owns teardown.
    [[nodiscard]] bool boot_stop_checkpoint(const char* where);

    // -- [S74 2026-09-20] A stop that KEEPS the resting offers ----------------
    //
    // What a stop does with the book is a policy: the stop request's, or else
    // engine.shutdown_offers (xop/util/stop_offers_policy.hpp). shutdown()
    // keeps its signature -- a signal handler calls it with no arguments, and
    // the wiring scans find it by that signature -- so the request's policy
    // travels in this atomic: evaluate_shutdown_flag() stores what the honoured
    // flag said immediately before it calls shutdown(), and a signal leaves it
    // Unspecified. An atomic because shutdown() runs on whichever thread the
    // signal arrives on.
    std::atomic<util::StopOffersRequest> stop_offers_request_{
        util::StopOffersRequest::Unspecified};

    /// Set by shutdown(), before anything else, when the stop keeps the book;
    /// never cleared. watchdog_cancel_book() reads it under its mutex and sends
    /// nothing once it is set, which is what makes "the dead man's switch does
    /// not fire during a keep stop" true for a tick that had already passed
    /// the watchdog_stop_ check -- and for every other route into that
    /// function. A cancel the switch had ALREADY started before the operator
    /// asked is not recalled: it holds the mutex, and it was a real firing.
    std::atomic<bool> offers_kept_on_stop_{false};

    /// Set by poll_loop_coro once boot has restored offer_log's pending rows
    /// into State. Until then State says nothing about the book, and a keep
    /// stop reports exactly that instead of an empty book. ioc_ thread only.
    bool book_restored_from_offer_log_{false};

    /// True while poll_loop_coro is inside a heartbeat cycle. Read only by the
    /// keep report, to say when a SIGNAL-delivered keep stop cut a cycle short
    /// (a shutdown.flag stop is read between cycles and never does). ioc_
    /// thread only.
    bool heartbeat_in_flight_{false};

    /// [review #165] True while ONE create_offer is outstanding and the offer it
    /// makes is not yet in State. Set by OfferManager (offer_manager.cpp
    /// PostingMark, wired in the constructor with set_posting_in_flight_flag),
    /// because the engine cannot see inside post_quotes -- the only call through
    /// which it creates a maker offer. A keep stop waits (bounded,
    /// util::keep_stop_drain_step) while this is set, so a create the wallet is
    /// still answering lands in State instead of becoming an orphan the next
    /// boot may cancel.
    ///
    /// [review round 3] Deliberately NOT one mark per post_quotes call: a
    /// pair's ladder is up to 2 x num_tiers creates (12 live), so a stop would
    /// have to outwait all of them, and the 60 s budget it had did not. Every
    /// offer created earlier in the same ladder is already in State, and the
    /// keep stop's flush gives each of those an offer_log row. ioc_ thread only.
    bool posting_in_flight_{false};

    /// [review #165, round 4] True once a create has ended with NO ANSWER in a
    /// way that does not prove the wallet refused it (a timeout, an empty or
    /// garbled reply, a 5xx, a 2xx whose body would not parse --
    /// rpc::request_possibly_submitted). Set by OfferManager, wired in the
    /// constructor with set_create_outcome_unknown_flag.
    ///
    /// It is NOT the drain flag. That one says a create is outstanding now, and
    /// is cleared by RAII whichever way the create ends -- including a throw,
    /// where holding it would only burn the budget, because nothing is left for
    /// the io_context to wait for. This one records that the window closed
    /// WITHOUT proving where the offer went, so the keep stop reports a
    /// possibly-untracked offer instead of clean success.
    ///
    /// Never cleared: only a reconcile against the wallet could retire the
    /// doubt, and the keep path deliberately sends nothing. ioc_ thread only.
    bool create_outcome_unknown_{false};

    /// [review round 3] How long that wait may last: one create's worst case
    /// plus the publish that follows it before the offer is in State -- two
    /// rpc_post calls, each up to request_timeout x attempts plus backoff.
    ///
    /// Computed ONCE, in the constructor, from the clients' own numbers. Not in
    /// shutdown(): a POSIX signal can run shutdown() on any thread, and reading
    /// the config there would mean constructing std::string/fs::path members in
    /// a signal handler. The default below is the value for the shipped
    /// timeouts, so even a build that never reaches that assignment waits the
    /// right amount rather than a zero budget that abandons every create.
    std::uint64_t keep_stop_drain_budget_ms_{util::keep_stop_drain_budget_ms(
        util::kShippedRpcWorstCaseMs, util::kShippedRpcWorstCaseMs)};

    /// The keep path: mirror State into offer_log for any offer that has no row
    /// yet, then log the one line that says what was left resting
    /// (execution/kept_book.hpp). Deliberately NOT a coroutine -- it cannot
    /// await an RPC, so it cannot send one: no cancel, no wallet read, nothing
    /// that a wedged wallet could hold up. It never writes the cancel intent
    /// file and never changes an existing offer_log row.
    ///
    /// [review #165] `waited_for_post_ms` is how long the stop waited for an
    /// in-flight post to land (0: none was in flight); `post_abandoned` is true
    /// when one was STILL in flight at the budget, and the line then says an
    /// offer may have been left unrecorded.
    void report_offers_kept_on_stop(std::uint64_t waited_for_post_ms,
                                    bool          post_abandoned);

    [[nodiscard]] bool asset_peg_suspended(const std::string& asset_id) const;
    [[nodiscard]] bool pair_peg_suspended(const PairConfig& pc) const;
    asio::awaitable<void> step_observe_asset_pegs(BlockHeight block_height);
    asio::awaitable<void> step_revive_maintenance(BlockHeight block_height);
    // [SYNTH 2026-10-22] Right after peg observation: withdraw references a
    // leg's NEW suspension made ineligible, before anything quotes on them.
    void revalidate_after_peg_observation();

    // [SYNTH 2026-10-22] Synthetic quoting price for revive pairs with an
    // unlisted leg (xop/strategy/synthetic_price.hpp). refresh_synth_tape
    // re-fetches one asset's Dexie <asset>_xch trade history when it is
    // older than kSynthTapeRefresh; a failed fetch keeps the old trades.
    // synth_asset_in_xch prices one leg in XCH from its CoinGecko listing
    // and its tape; synth_pair_price crosses the legs and blends in the
    // fair-value estimate and the pair's last synthetic price, aged.
    asio::awaitable<void> refresh_synth_tape(const std::string& asset_id);
    // `used_listing`, when given, reports whether the listing contributed;
    // a peg-suspended asset's listing (its underlying coin) never does.
    [[nodiscard]] std::optional<synth::PriceSource> synth_asset_in_xch(
        const std::string& asset_id, const std::string& leg_symbol,
        bool* used_listing = nullptr) const;
    // synth_asset_mark: synth_asset_in_xch, else the asset's last such
    // price aged (for the revive loss budget, which must not go blind
    // when a coin's trades leave the tape window).
    [[nodiscard]] std::optional<synth::PriceSource> synth_asset_mark(
        const std::string& asset_id, const std::string& leg_symbol);
    [[nodiscard]] std::optional<synth::PriceSource> synth_pair_price(
        const PairConfig& pc);
    void check_peg_reenable_flag();
    void publish_peg_status();

    void start_watchdog();
    void stop_watchdog();
    void watchdog_loop();
    /// Cancel every resting offer through a private wallet RPC.
    /// `why` is the operator-facing reason, already formatted.
    /// [S46 2026-09-02] `live_ids` are the offers we still believe are
    /// RESTING, and they are not optional decoration.
    ///
    /// The 2026-09-02 alert said "Offers are still live and unmanaged" and
    /// "cancel them by hand NOW" without naming a single one. The seven ids
    /// were recoverable only by querying offer_log afterwards, which is not
    /// something an operator can do at 13:10 with a live book. They are in
    /// scope at every call site (state_->get_all_offers(), or the failed
    /// list from the cancel), so passing them costs nothing.
    void watchdog_cancel_book(const std::string&              why,
                              const std::vector<std::string>& live_ids = {});

    // -- [S46] Write-ahead cancel intent -------------------------------------
    //
    // The durable half of the shutdown fix, and the half that survives the
    // routes no retry can help: SIGTERM, taskkill /F, console-window close,
    // and kill_old_instances() run NO shutdown path at all.
    //
    // The problem it solves is that the INTENT to cancel was never persisted
    // anywhere. An offer_log row left at status="pending" is byte-identical
    // to a healthy resting offer, so the next engine restored all seven of
    // them into State and resumed quoting as if nothing had happened. No
    // startup path can act on a state that was never written.
    //
    // WRITE-AHEAD is load-bearing. The set is written BEFORE the first cancel
    // attempt, and it is NOT pruned as ids succeed -- a secure cancel is a
    // SUBMISSION, and the book is not empty until those spends confirm.
    // Written after the failure instead, a hard kill in the window between
    // would lose it and we would be fail-open again by a slightly later route.
    //
    // A file rather than a DB column, and still a file after [S14]: offer_log
    // now has a 'cancel_pending' status, and query_pending_offers() restores
    // it, but that status records a SUBMITTED cancel. This file records an
    // ORDERED one -- written before the first attempt -- which is exactly the
    // half a hard kill between the order and the RPC would otherwise lose.
    std::filesystem::path cancel_intent_path_;
    /// The pre-review name. Read once at boot if the current path is absent,
    /// so an intent file written by an older build is not silently orphaned.
    /// (It was never JSON: one bare id per line.)
    std::filesystem::path cancel_intent_legacy_path_;

    /// [review] How sure are we that this offer's cancel actually went out?
    ///
    /// Without this distinction every clean shutdown left a file full of ids
    /// and every subsequent boot fired a CRITICAL DeadMansSwitch alert saying
    /// a previous engine "could not confirm" cancels that had in fact been
    /// accepted and stamped in the DB. The channel that has to be believed at
    /// the next 13:10:17 cannot be the channel that fires on every deploy --
    /// write_cancel_intent's own comment names the cost: "a recovery
    /// mechanism that cries wolf on every start is one that gets switched
    /// off."
    ///
    /// Both tags are still SWEPT and still verified against the wallet. The
    /// tag changes how loudly boot announces them, never whether they are
    /// checked.
    enum class CancelIntentTag : int {
        /// ZERO, and the value a missing or unrecognised tag decodes to: the
        /// alarming reading is the safe default. We ordered this cancel and
        /// have no evidence the wallet took it.
        Ordered   = 0,
        /// The wallet ACCEPTED the cancel; the spend must still confirm.
        Submitted = 1,
    };

    /// Offers a previous process MEANT to cancel, with how far each got.
    /// Loaded at boot; drained by sweep_cancel_intent() on the heartbeat.
    std::unordered_map<std::string, CancelIntentTag> cancel_intent_;

    /// The set as last written to disk, so an unchanged sweep does not
    /// rewrite the file every 5 s in the directory the GUI watches.
    std::unordered_map<std::string, CancelIntentTag> cancel_intent_on_disk_;

    /// Persist `ids` as the current outstanding cancel intent. An empty map
    /// REMOVES the file -- "nothing outstanding" must not be represented by
    /// a stale file that makes the next boot chase settled offers.
    void write_cancel_intent(
        const std::unordered_map<std::string, CancelIntentTag>& ids);

    /// Read the intent file left by a previous process into cancel_intent_.
    void load_cancel_intent();

    /// [S46] The heartbeat leg.
    ///
    /// Runs from poll_loop_coro ABOVE the whole Step-8 gate chain, not from
    /// inside step_manage_offers.
    ///
    /// [review] It first shipped inside step_manage_offers, above that
    /// function's wallet-sync gate, and the reasoning stopped one level too
    /// shallow: step_manage_offers has exactly ONE call site, in the final
    /// arm of a seven-way if/else-if chain. xch_recovery_mode_,
    /// watchdog_fired_, cancel_all_inflight_/draining_, wallet_circuit_open_,
    /// gui_pause_active_, breaker_pause_active_ and any non-Normal
    /// flash-crash state each short-circuit before it. Two of those --
    /// watchdog_fired_ and breaker_pause_active_ -- are documented as cleared
    /// only by restart, so one tripped breaker disabled the recovery for the
    /// life of the process; and wallet_circuit_open_ opens for precisely the
    /// wallet sickness that strands offers in the first place. That is the
    /// same detector-downstream-of-the-fault shape, one level out. The repo
    /// had already made and retrofitted this exact mistake for the less
    /// urgent TTL drain (every branch carries step_sweep_stale_offers under
    /// [STOPDRAIN review #3/#10/#13/#19]).
    ///
    /// Safe above the gates on the same terms those branches already accept
    /// for the TTL sweep: it posts nothing, it issues no fee-bearing RPC
    /// unless the wallet confirms an offer is still live, it never sleeps and
    /// never loops internally, so it cannot wedge a cycle. Unbounded in
    /// CYCLES, which is the point: this is what stops the shutdown failure
    /// from simply moving to boot time.
    asio::awaitable<void> sweep_cancel_intent(BlockHeight block);

    // -- [S14 2026-09-13] Proof-gated escalation of stranded cancels ----------
    //
    // Owns every cancel_pending offer.  An accepted cancel is a submission,
    // and the wallet can sit in PENDING_CANCEL indefinitely with the offer
    // still takeable; nothing else re-cancels such an offer (cancel_stale and
    // selective_cancel skip cancel_pending by design).  Runs from
    // poll_loop_coro right after sweep_cancel_intent, above the Step 7/8 gate
    // chain, on the same terms: it posts nothing, and it pays a fee only when
    // the wallet reports the trade live AND the full node shows every maker
    // coin unspent.  The decisions live in execution/cancel_escalation.hpp.
    asio::awaitable<void> escalate_stuck_cancels(BlockHeight block);

    // -- [S67 2026-09-20] Fee controller feedback ------------------------------
    //
    // The closed loop's engine glue (strategy/fee_controller.hpp holds every
    // decision).  All of it is inert unless fees.controller_enabled.
    //
    /// Per-heartbeat: emit censored observations for ticketed spends pending
    /// past the target delay, retire tickets whose cancel left State, poll ONE
    /// pending take's status, send the budget-bound alert.  Runs beside
    /// escalate_stuck_cancels, above the Step 7/8 gate chain.
    asio::awaitable<void> fee_feedback_sweep(BlockHeight block);
    /// Log (rate-limited) and publish one controller change.
    void fee_feedback_note(const strategy::fee::Change& change, BlockHeight block);
    /// A wallet-level signal: pending_change persisting, a sent_to fee
    /// refusal, a force-delete.
    void fee_feedback_signal(strategy::fee::Signal signal, BlockHeight block);
    /// A take was submitted at `fee`: open its ticket.
    void fee_feedback_track_take(const std::string& trade_id, std::uint64_t fee,
                                 BlockHeight block);
    /// OfferManager's cancel observer: the wallet accepted a secure cancel of
    /// `offer_id` at `fee`.  Opens (or replaces) its ticket with the fee
    /// really paid, at the current height.
    void fee_feedback_track_cancel(const std::string& offer_id, std::uint64_t fee);
    /// Step 2 wrote the wallet's terminal verdict for `offer_id`.  Only a
    /// wallet-verified CANCELLED is a confirmation; FAILED drops the ticket.
    void fee_feedback_on_cancel_verdict(const std::string& offer_id,
                                        BlockHeight        observed_block,
                                        bool               wallet_says_cancelled);
    /// What cancelling `ids` cost, for the fee budget: ids.size() x legacy_fee
    /// with the controller off (unchanged), the per-offer class fees with it on.
    [[nodiscard]] std::uint64_t cancel_fees_paid(const std::vector<std::string>& ids,
                                                 std::uint64_t legacy_fee) const;
    /// Spends of ours awaiting a verdict, by offer id (cancels) or trade id
    /// (takes), opened at the accepted RPC with the fee really paid.  In
    /// memory: a restart forgets them, and a cancel adopted at boot (fee
    /// unknown) never gets one.
    std::unordered_map<std::string, strategy::fee::Ticket> fee_tickets_;

    /// [TAKE-SETTLE 2026-11-24] Takes the wallet accepted that are not booked
    /// yet, by trade id (execution/take_settlement.hpp).
    std::unordered_map<std::string, execution::PendingTake> pending_takes_;
    /// Dexie offer id -> a take request for it that may have reached the
    /// wallet without an answer, or whose reply named no trade id.
    std::unordered_map<std::string, execution::UncertainTake> uncertain_take_offers_;
    /// Settled takes the sweep has booked (or found inside an asset's
    /// opening) in this process, by normalised trade id.
    std::unordered_set<std::string> take_sweep_done_;
    /// Height the missed-take sweep last ran at (0: not yet).
    BlockHeight last_take_sweep_block_{0};
    /// Settled takes the sweep could not book (no configured pair), warned once.
    std::unordered_set<std::string> take_sweep_warned_;
    /// Settled takes the settle step keeps because their record does not map
    /// onto their pair as configured now, warned once.
    std::unordered_set<std::string> take_unmapped_warned_;
    /// Tracked takes whose wallet record or payment stayed unreadable past
    /// execution::kTakeSettleGiveUpBlocks, warned once.
    std::unordered_set<std::string> take_unreadable_warned_;
    /// [TAKE-SETTLE review r5] Per asset, what the takes of ours that the last
    /// missed-take sweep found unresolved in the wallet could move: pending
    /// ones nothing tracks, and settled ones not booked yet (inside the
    /// sweep's grace, unproven, too shallow, or the GUI's awaiting its own
    /// confirmation).  The divergence control's tolerance until the next sweep.
    std::unordered_map<std::string, Mojo> sweep_take_slack_;
    /// The last sweep that found no take of ours -- the GUI's aside --
    /// unresolved in the wallet (0: none yet).  An uncertain hold ends only
    /// after one (execution::uncertain_hold_ends).
    BlockHeight take_sweep_clear_block_{0};
    /// [TAKE-SETTLE review r5] Per asset, what the GUI's own takes that are
    /// not booked yet could move (dexie_takes rows submitted and not
    /// confirmed there, or confirmed and not booked here), read every
    /// heartbeat by the top-up ingest, before the invariant.
    std::unordered_map<std::string, Mojo> gui_take_slack_;
    /// [review #262 r5] Reward-sized coins left unbooked for arriving outside
    /// a payout burst, logged once.
    std::unordered_set<std::string> reward_unevidenced_warned_;
    /// take_holds has been read back (restore_take_holds).  Until it has, no
    /// take is sent (an unread hold may be holding the very offer) and the
    /// ledger invariant does not run (what a take in flight could move is
    /// unknown).
    bool take_holds_restored_{false};
    /// [review #163 r2] The height the engine is working at NOW: the startup
    /// height while the startup reconcile runs, then each cycle's own height,
    /// stamped at the TOP of on_new_block_coro.  last_block_ cannot serve: it
    /// is stored when a cycle ends, so it lags one cycle and is 0 at boot.
    /// 0 means unknown, and a cancel observed then gets no ticket.  Engine
    /// strand only, like fee_tickets_.
    BlockHeight fee_now_block_{0};
    strategy::fee::ChangeLogGate fee_change_log_{};

    /// Send the queued CancelUnresolved alert when its window is open, and
    /// mark exactly the offers it names as alerted.
    void flush_cancel_unresolved_alerts();
    /// Per-offer escalation state.  In memory; the escalation COUNT and the
    /// highest escalation FEE are re-seeded from offer_closure_events at first
    /// sighting, so a restart grants neither a fresh ladder nor a bid that
    /// only repeats the last one.
    std::unordered_map<std::string, execution::CancelEscalationTrack>
        cancel_escalation_tracks_;
    /// Offers waiting to be named in a CancelUnresolved alert.
    execution::UnresolvedAlertQueue cancel_unresolved_alerts_{};
    /// [S14] Step 8 stuck summary: logged on a count change or every
    /// kStuckSummaryLogIntervalBlocks, not every block.
    struct StuckLogState {
        std::size_t last_count{0};
        BlockHeight last_logged_block{0};
    };
    std::unordered_map<std::string, StuckLogState> stuck_log_state_;
    /// [S14] The S46 "cancel spend already in flight" count last logged, so
    /// that line is written on a change rather than every heartbeat.
    std::size_t s46_awaiting_logged_{0};
    /// [S28] Which RPC answers "what block is it?", re-decided every poll.
    ///
    /// This is the TRANSITION STATE: the streak counters and the hysteresis
    /// that decide when to fall back and when to return. wallet_only_mode_
    /// above is its LATCH -- the flag that transition sets and clears, and
    /// the one that other subsystems read. Neither is a startup decision;
    /// the earlier wording here said so and was left over from before the
    /// mid-flight source existed, which is what was missing when the node
    /// died for 2.5h beside a healthy wallet. Code that relies on the
    /// obsolete lifetime will be wrong in both directions.
    risk::HeightSourceState height_source_{};

    // -- Pair config lookup ---------------------------------------------------
    // [M11] Declared after config_ so that C++ member initialization order
    // is correct (pair_config_map_ depends on config_.pairs pointers).
    // ISO/IEC JTC 1/SC 22: member init order matches declaration order.

    /// O(1) lookup map from pair name to the corresponding PairConfig entry
    /// in config_.pairs.  Built once during construction; eliminates the
    /// repeated O(N) linear scans that previously appeared in steps 2, 5,
    /// 6, 7, and 8.
    ///
    /// [T8-23] Pointer lifetime invariant: the raw pointers stored here
    /// point into `config_.pairs`, which is const after Engine construction
    /// and never reallocated.  Do NOT modify `config_.pairs` after the
    /// Engine constructor completes.
    ///
    /// ISO/IEC 5055: deterministic lookup, no raw pointer ownership.
    std::unordered_map<std::string, const PairConfig*> pair_config_map_;

    /// Return a pointer to the PairConfig for @p pair_name, or nullptr if
    /// no matching pair is configured.
    [[nodiscard]] const PairConfig* find_pair_config(
        const std::string& pair_name) const
    {
        auto it = pair_config_map_.find(pair_name);
        return (it != pair_config_map_.end()) ? it->second : nullptr;
    }

    // -- USD normalization helpers (PNL-BASIS-USD 2026-07-30) ----------------
    //
    // The InventoryTracker keeps ONE cost-basis record per asset, but the
    // engine's pseudo-prices are denominated per-pair in that pair's QUOTE
    // currency.  XCH trades against wUSDC.b (~1.4e12), BYC (~1.2e12) and DBX
    // (~1.4e14) simultaneously, so feeding raw pair prices into one shared
    // record blended incompatible currencies.  All basis values are now
    // stored in USD-normalized pseudo-units (USD-per-base-unit * 1e12):
    // fills convert pair price -> USD on the way in (to_usd_pseudo) and
    // basis -> pair price on the way out (from_usd_pseudo).  Mirrors the
    // GUI's per-quote conversion in database_service.py::pnl_usdc_expr.

    /// Live USD value of 1 XCH, derived from an enabled XCH/<usd-stable>
    /// pair's mid price.  Returns 0 ("unknown") when no such market snapshot
    /// is available yet -- deliberately, not a fallback rate: see the
    /// [PNL-BASIS-USD] note in usd_per_xch for why a fixed rate is unsafe
    /// now that cost basis is persisted.
    [[nodiscard]] double usd_per_xch() const;

    /// The same number, plus WHERE IT CAME FROM.
    ///
    /// [CIRCANCHOR 2026-09-02] usd_per_xch()'s DEX fallback prices XCH off an
    /// XCH/<par wrapper> mid times that wrapper's DECLARED par. Used to judge
    /// that same wrapper's peg, the mids cancel and the observation is the
    /// declared par read back to itself -- a permanent, silent all-clear on
    /// the one asset whose bridge was actually compromised. The asset-level
    /// peg watcher needs to be able to tell that case apart from a legitimate
    /// cross against a DIFFERENT wrapper, and only the code that picked the
    /// anchor knows which it was. See risk::XchUsdAnchor.
    ///
    /// THIS IS THE SINGLE IMPLEMENTATION; usd_per_xch() is a thin accessor
    /// over it, so the price and its provenance cannot disagree. The other
    /// four call sites (quote_usd_factor x2, step_update_pnl, the Step 13
    /// breaker anchor) keep the bare double -- provenance is irrelevant to
    /// them, and dragging a circuit-breaker anchor into a peg fix is not a
    /// trade worth making.
    ///
    /// The returned par_asset_id BORROWS from config_; it is valid for the
    /// engine's lifetime but is meant to be consumed within the cycle.
    [[nodiscard]] risk::XchUsdAnchor usd_per_xch_anchor() const;

    // -- [PEG 2026-08-26] Peg identity, asked of the registry ---------------
    //
    // These three replace fifteen scattered string comparisons against
    // "wUSDC.b" / "wUSDC" / "USDS" / "BYC".  They key on ASSET ID, not on
    // the ticker parsed out of a pair name: symbols collide and get reused
    // (CoinMarketCap serves two coins called XCH, one dead since 2016),
    // asset ids do not.

    /// True when the pair's quote asset is declared pegged, enforced, and
    /// does NOT prefer a market cross -- a fiat-collateralised wrapper,
    /// whose par is a claim on its CONFIGURED peg currency rather than an
    /// observation.
    ///
    /// [review] Not "a claim on a dollar": peg_currency exists precisely so
    /// a EUR or JPY wrapper can be declared, and this predicate classifies
    /// those identically. What differs is what the claim is worth HERE --
    /// declared_usd_par() supplies no FX rate, so a non-USD wrapper
    /// classifies as a par wrapper and then values as nullopt until an FX
    /// feed is wired. Callers deciding "can I price this in USD" must ask
    /// declared_usd_par(), not this.
    [[nodiscard]] bool is_par_wrapper_quote(const PairConfig& pc) const;

    /// True when the pair's quote asset is declared pegged, enforced, and
    /// prefers a live cross over its declared par -- a CDP stablecoin,
    /// whose dollar value the market decides.
    [[nodiscard]] bool quote_prefers_market_cross(const PairConfig& pc) const;

    /// Declared par of one unit of @p asset_id in USD, or nullopt when it
    /// is undeclared, unenforced, or pegged to a currency whose USD rate we
    /// do not have.  Callers must treat nullopt as "no valuation" and never
    /// substitute 1.0.
    [[nodiscard]] std::optional<double> declared_usd_par(
        const AssetId& asset_id) const;

    /// USD value of one QUOTE display unit for the pair.  1.0 for
    /// USD-pegged stables (wUSDC/wUSDC.b/USDS) and BYC; cross-derived for
    /// DBX (usd_per_xch / dbx_per_xch); usd_per_xch for XCH-quoted pairs.
    /// Returns 0.0 when unknown (pair excluded from USD accounting).
    [[nodiscard]] double quote_usd_factor(const PairConfig& pc) const;

    /// [S20 2026-08-24] True when quote_usd_factor() answers this pair
    /// from a par constant (fiat-collateralised wrapper, or BYC falling
    /// back to $1) rather than from a live mid.  Callers that must not
    /// value inventory on an ungraded market observation use this to tell
    /// the two cases apart -- a par constant needs no provenance.
    [[nodiscard]] bool quote_usd_factor_is_par(const PairConfig& pc) const;

    /// [S20] Name of the pair whose published snapshot quote_usd_factor()
    /// reads to answer `pc` -- usually `pc` itself, but a BYC quote is
    /// answered from the separate BYC/<stable> cross.  Empty when the
    /// factor is a par constant or no source pair is enabled.  Callers
    /// checking valuation grade must test THIS snapshot, not `pc`'s.
    [[nodiscard]] std::string quote_usd_factor_source_pair(
        const PairConfig& pc) const;

    /// [S20] The BYC/<stable> cross quote_usd_factor() would actually
    /// select for `pc` (positive mid, spread inside the S17 300 bps trust
    /// window), or empty when it would fall back to $1 par.  Single source
    /// of truth for both quote_usd_factor_is_par and
    /// quote_usd_factor_source_pair, so they cannot disagree about which
    /// snapshot supplies the factor.
    [[nodiscard]] std::string byc_cross_source_pair(
        const PairConfig& pc) const;

    /// [S20] Whether quote_usd_factor(pc) may convert a valuation without
    /// a source-snapshot grade check: true for a par constant, true for an
    /// XCH-quoted pair (whose factor is the deliberately ungated
    /// usd_per_xch -- gating it would zero every USD figure on a CoinGecko
    /// blip), otherwise it requires the supplying snapshot to be grade.
    /// Single classifier for all three consumers: both branches of
    /// asset_usd_pseudo_price and the P&L conversion refresh.
    /// [PEG round 5] Asset-keyed form of is_par_wrapper_quote, so a cross
    /// can be tested from EITHER side of a pair.
    [[nodiscard]] bool is_par_wrapper_asset(const AssetId& asset_id) const;

    /// One eligible market cross for a prefer_market_cross asset: which pair
    /// supplies it and what a unit is worth in USD.  Both orientations are
    /// accepted (<target>/<wrapper> and <wrapper>/<target>, the latter
    /// inverted).  Empty pair_name means no eligible cross, and the caller
    /// falls back to declared par.
    struct CrossQuote {
        std::string pair_name;
        double      usd_per_unit{0.0};
    };
    [[nodiscard]] CrossQuote market_cross_for(const PairConfig& pc) const;

    [[nodiscard]] bool quote_usd_factor_trusted(const PairConfig& pc) const;

    /// Convert a pair-quote pseudo-price to a USD-normalized pseudo-price.
    /// Returns 0 when the quote's USD value is unknown.
    [[nodiscard]] Mojo to_usd_pseudo(Mojo pair_price,
                                     const PairConfig& pc) const;

    /// Convert a USD-normalized pseudo-price back into the pair's quote
    /// pseudo-price.  Returns 0 when the quote's USD value is unknown.
    [[nodiscard]] Mojo from_usd_pseudo(Mojo usd_price,
                                       const PairConfig& pc) const;

    /// USD-normalized pseudo-price for one display unit of an asset,
    /// resolved from any enabled pair that trades it (base: mid * factor;
    /// quote: factor * kMojosPerXch).  0 when no market data yet.
    /// [S20] The base-of-pair branch only accepts valuation-grade mids.
    [[nodiscard]] Mojo asset_usd_pseudo_price(const AssetId& asset_id) const;

    /// [S32 2026-08-27] Whether the configuration provides ANY route to a
    /// USD price for this asset -- meaning a route that reaches an ANCHOR,
    /// not merely membership of an enabled pair.  Three qualify: the asset's
    /// own declared and still-enforced par; an enabled pair against a quote
    /// asset that has one; or an enabled pair against XCH while XCH is
    /// itself anchored (CoinGecko "chia" with a usable freshness threshold,
    /// or an enabled XCH pair against a par wrapper).  An enabled CAT/CAT
    /// pair with no XCH leg and no enforced par is NOT a route -- it yields
    /// 0.0 forever.  This is what distinguishes "we cannot price
    /// this, ever, as configured" from "the price is unavailable right
    /// now", and the two must not share a response: the first is written
    /// off at $0, the second rides its carry.  Deliberately a pure function
    /// of CONFIGURATION with no market state, so the answer is stable for the
    /// life of the process and cannot flap with the feed.
    ///
    /// [review] NOT "an enabled pair naming the asset" -- that was the
    /// rejected first implementation and this paragraph outlived its
    /// deletion above. An enabled pair counts only when its other leg
    /// reaches an enforced par or an anchored XCH; an enabled CAT/CAT pair
    /// with neither is a dead end that yields 0.0 forever. Conversely an
    /// asset's own enforced par is a route with no pair at all.
    ///
    /// Callers use this answer to choose between degrading and a permanent
    /// $0 write-off, and both errors are expensive: a false route degrades
    /// forever on a condition that cannot resolve, a missing one writes off
    /// a holding a live feed is quoting.
    [[nodiscard]] bool asset_has_pricing_path(const AssetId& asset_id) const;

    /// Whether XCH can reach USD at all: the external CoinGecko quote, or an
    /// enabled XCH pair against a wrapper with a declared, enforced par.
    /// Asked twice -- for XCH itself, and for every asset whose only route to
    /// USD runs through XCH, where an unanchored XCH makes the chain 0 * mid.
    [[nodiscard]] bool xch_has_usd_anchor() const;

    /// Config reduced to what the pure route logic in usd_route.hpp needs.
    [[nodiscard]] std::vector<risk::RoutePair> enabled_route_pairs() const;
    [[nodiscard]] risk::ExternalXchFeed        external_xch_feed() const;
    [[nodiscard]] risk::ParLookups             par_lookups() const;

    /// [S20 2026-08-24] Median implied price of `pc` triangulated through
    /// every healthy pair of enabled sibling books (see the definition for
    /// leg-health rules).  0 when no healthy triangle exists.  Feeds
    /// MarketDataFeed::ingest_reference_anchor each heartbeat.
    [[nodiscard]] double compute_implied_cross_anchor(const PairConfig& pc) const;

    /// [DRAWDOWN-EQUITY 2026-08-04] Total portfolio equity in USD: the sum
    /// over all tracked inventory records of holdings x USD price, using
    /// the same valuation machinery as the accounting paths
    /// (asset_usd_pseudo_price / quote_usd_factor / usd_per_xch).  When an
    /// asset has no live conversion this cycle it is carried at its LAST
    /// KNOWN price (last_asset_usd_price_) instead of being dropped, so a
    /// data gap cannot masquerade as a crash.  Non-const: refreshes that
    /// cache.  This is the denominator of the max-drawdown breaker and the
    /// anchor of the rolling-window loss threshold.
    /// [S20] Pass the heartbeat's block height to arm the carry-TTL
    /// degradation verdict (valuation_degraded_); 0 skips it, for callers
    /// outside the heartbeat that only want the number.
    [[nodiscard]] double compute_portfolio_equity_usd(BlockHeight current_block = 0);

    /// Snapshot all InventoryTracker records into the inventory_state table
    /// (PNL-BASIS-PERSIST).  Called after every mutation; never throws.
    /// @return whether the snapshot was committed.  [OPTIONS-CAPITAL] Only
    ///         then do the restart markers of options_marker_clear_pending_
    ///         go.
    bool persist_inventory_state() noexcept;

    /// [SEED-FAIL-CLOSED 2026-09-22] Make State's position in `asset` the
    /// wallet's confirmed balance, whatever State held
    /// (risk/state_position_truth.hpp).  Called by Step 8 at each balance read
    /// below its wallet sync gate.  Returns the balance State held before, or
    /// std::nullopt when the read may not overwrite it (fields missing, bridge
    /// asset under its scan, negative).  It does not verify an unverified
    /// asset: only Step 8's verification pass does, because that pass is
    /// followed by a heartbeat without posting (review round 1).
    std::optional<Mojo> reconcile_state_position(const std::string& asset,
                                                 Mojo confirmed,
                                                 bool fields_validated,
                                                 BlockHeight block_height);

    // -- Double-entry accounting (LEDGER 2026-07-30) ------------------------

    /// Establish opening balances once, from the wallet's confirmed balances.
    /// The ledger deliberately does NOT replay trade_log: that table was shown
    /// to disagree with the wallet by ~665 XCH, so replaying it would import
    /// the very corruption the ledger exists to detect.
    /// @param at_block  Chain height when the balances were observed.  Fills
    ///                  that settled at or below it are ALREADY inside the
    ///                  opening balance (offers restored from a prior run can
    ///                  settle during downtime and are detected afterwards),
    ///                  so their legs must be suppressed or they double-count.
    void post_ledger_genesis(
        const std::unordered_map<AssetId, Mojo>& balances,
        BlockHeight at_block,
        const std::unordered_map<AssetId, std::string>& observed_at);

    /// Post the balanced legs of a settled fill (base, quote and fee).
    /// Idempotent on the fill's trade id.
    void post_ledger_fill(const Fill& fill, const PairConfig& pc,
                          Mojo quote_mojos);

    /// Record a TAKER trade -- one where we crossed the spread and lifted
    /// someone else's offer.  Writes both the ledger legs (so the books
    /// balance) and a taker_fills row (so the trade is attributable to the
    /// strategy that placed it).
    ///
    /// Before 2026-07-30 no take site recorded anything: 70 taker trades
    /// across the retained logs wrote nothing to trade_log, offer_log or the
    /// ledger, which is why the strategies placing them had no measurable P&L.
    ///
    /// [TAKE-SETTLE 2026-11-24] Called only for a take that SETTLED: by
    /// step_settle_pending_takes for one a take site tracked
    /// (track_pending_take), and by step_sweep_missed_takes for one nothing
    /// tracked.  Never at a take site -- 13 takes booked there since
    /// 2026-09-03 never settled (execution/take_settlement.hpp).
    ///
    /// @param we_bought_base     true when we acquired the base asset and
    ///                           paid quote; false for the reverse.
    /// @param base_mojos         Absolute size of the base leg.
    /// @param price_mojos        Execution price in engine pseudo-units.
    /// @param block_height       The height the take settled at.
    /// @param exact_quote_mojos  The quote leg as the wallet states it, when
    ///                           known; else derived from base and price.
    /// @param receipt_coin_ids   [TAKE-SETTLE] The payment coins the take
    ///                           claims (take_receipts), and
    /// @param release_hold_key   the hold its booking ends -- all written in
    ///                           ONE transaction with the taker_fills row and
    ///                           the ledger legs (Database::book_take).
    /// @param booked             Set true when that transaction committed.
    void record_taker_fill(const std::string& strategy,
                           const std::string& trade_id,
                           const std::string& counterparty_offer_id,
                           const PairConfig& pc,
                           bool we_bought_base,
                           Mojo base_mojos,
                           Mojo price_mojos,
                           std::uint64_t fee_mojos,
                           BlockHeight block_height,
                           std::optional<Mojo> exact_quote_mojos = std::nullopt,
                           const std::vector<std::string>& receipt_coin_ids = {},
                           const std::string& release_hold_key = {},
                           bool* booked = nullptr) noexcept;

    /// [TAKE-SETTLE 2026-11-24] A take the wallet ACCEPTED: tracked, not
    /// booked.  step_settle_pending_takes books it through record_taker_fill
    /// once the wallet reports it settled and its payment is in our coin
    /// store; one that failed or was cancelled books nothing.  The same
    /// arguments every take site used to pass to record_taker_fill.
    void track_pending_take(const std::string& strategy,
                            const std::string& trade_id,
                            const std::string& counterparty_offer_id,
                            const PairConfig& pc,
                            bool we_bought_base,
                            Mojo base_mojos,
                            Mojo price_mojos,
                            std::uint64_t fee_mojos,
                            BlockHeight block_height) noexcept;

    /// [TAKE-SETTLE 2026-11-24] The one door to the wallet's take_offer.
    /// Refuses -- {"success": false, "error": ...}, and no RPC -- a take of a
    /// Dexie offer an unsettled take of ours already holds, or one under an
    /// uncertain hold.  A request that fails in a way that may have reached
    /// the wallet (rpc::request_possibly_submitted) puts the offer under an
    /// uncertain hold (hold_uncertain_take) and is rethrown.  `intent`
    /// carries the take's fee and what it could move.
    asio::awaitable<nlohmann::json> take_offer_guarded(
        const std::string&           counterparty_offer_id,
        const std::string&           offer_text,
        BlockHeight                  block_height,
        const execution::TakeIntent& intent);

    /// [TAKE-SETTLE 2026-11-24] What a take on `pair_name` could move, per
    /// asset (base, quote, and the fee on xch), held from `at`.
    [[nodiscard]] execution::UncertainTake take_exposure(const std::string& pair_name,
                                                         bool we_bought_base,
                                                         Mojo base_mojos,
                                                         Mojo price_mojos,
                                                         std::uint64_t fee_mojos,
                                                         BlockHeight at) const;

    /// [TAKE-SETTLE 2026-11-24] Hold Dexie offer `offer_id` back for
    /// execution::kUncertainTakeHoldBlocks from `at`, widening the divergence
    /// control's tolerance by what the take could move, and write the hold to
    /// take_holds so a restart keeps it.  take_offer_guarded holds every offer
    /// this way BEFORE sending its take.
    /// @return false when the hold could not be written.
    [[nodiscard]] bool hold_uncertain_take(const std::string& offer_id,
                                           const execution::TakeIntent& intent,
                                           BlockHeight at) noexcept;

    /// [TAKE-SETTLE 2026-11-24] Drop the uncertain hold on `offer_id`: the
    /// wallet refused the take, or a pending hold took its place.
    void release_uncertain_take(const std::string& offer_id) noexcept;

    /// [TAKE-SETTLE 2026-11-24] Read take_holds back at start, before any
    /// take step runs: the takes the last process left unsettled, and its
    /// uncertain requests.
    /// @return true when the hold set was read (or there is no database).
    bool restore_take_holds() noexcept;

    /// [TAKE-SETTLE 2026-11-24] Each received asset's wallet id, for the
    /// payment proof (execution::receipts_paid); an unresolved asset is left
    /// out, which fails the proof.
    [[nodiscard]] std::unordered_map<std::string, std::int64_t> receipt_wallet_ids(
        const std::vector<execution::AssetAmount>& received) const;

    /// [TAKE-SETTLE 2026-11-24] The payment proof for `take` from `coins`
    /// (execution::prove_receipts): each receipt in its own asset's wallet,
    /// within kReceiptGiveBlocks, and not a coin another booked take claimed
    /// (take_receipts).  std::nullopt when unproven or the claims are unread.
    /// `claims_read`, when given, is set false when the claims could not be
    /// read (as opposed to a proof that failed).
    [[nodiscard]] std::optional<execution::ReceiptProof> prove_take_receipts(
        const execution::WalletTake& take, const std::vector<nlohmann::json>& coins,
        bool* claims_read = nullptr) const;

    /// [TAKE-SETTLE 2026-11-24] Fresh, validated wallet balances of `assets`
    /// at `block_height` (fetch_bridge_balance), read after a take's payment
    /// was proven and before it is booked: the invariant must tie books that
    /// carry the take to a snapshot that carries it too, not to one a paused
    /// Step 8 left from before it.  An asset with no snapshot at all is not
    /// compared by the invariant and needs none.  False when any read fails
    /// or is incomplete; the booking then waits a heartbeat.
    asio::awaitable<bool> refresh_take_balances(std::vector<AssetId> assets,
                                                BlockHeight block_height);

    /// [TAKE-SETTLE 2026-11-24] Book the tracked takes that settled; drop the
    /// ones that failed or were cancelled.  At most
    /// execution::kTakeSettlePerHeartbeat wallet reads, oldest take first.
    /// Runs before the invariant.
    asio::awaitable<void> step_settle_pending_takes(BlockHeight block_height);

    /// [TAKE-SETTLE 2026-11-24] Every execution::kTakeSweepEveryBlocks, book
    /// a settled take of ours that the ledger does not hold and nothing
    /// tracks, from the wallet's own record of it and after the same payment
    /// proof.  Runs before the invariant.
    asio::awaitable<void> step_sweep_missed_takes(BlockHeight block_height);

    /// Notional of asset @p asset_id currently committed to live offers.
    /// This bounds how much the wallet can legitimately move before the
    /// ledger sees it, and collapses to 0 when the book is empty -- which is
    /// what lets the control tighten to near-exact between quoting cycles.
    [[nodiscard]] Mojo live_offer_exposure(const AssetId& asset_id) const;

    /// [REWARD-INCOME 2026-08-01] Detect dexie DBX liquidity-reward inflows
    /// on the reward asset's wallet (daily bursts of micro incoming
    /// transactions -- detection evidence in accounting/reward_ingest.hpp)
    /// and book each one: 'reward' ledger entry at CoinGecko fair value,
    /// quantity folded into the cost basis at that FMV, USD accumulated as
    /// reward income separate from trading P&L.  MUST run before
    /// step_check_ledger_invariant in the same heartbeat so a rewarded
    /// inflow is explained flow by the time the books are tied to the
    /// wallet, not "unexplained divergence" for the adjusting entries to
    /// absorb.  Idempotent per wallet transaction (ledger event_id
    /// uniqueness), so re-scans and restarts never double-book.
    asio::awaitable<void> step_ingest_reward_inflows(
        BlockHeight block_height);

    /// [S19 2026-08-23] Book completed warp bridge flows as first-class
    /// ledger events (bridge_deposit / bridge_withdrawal) so external
    /// capital is explained flow by the time the books are tied to the
    /// wallet, not "unexplained divergence" for the adjusting entries to
    /// absorb.  Reads the GUI-owned warp_jobs.db READ-ONLY; idempotent
    /// per job (ledger event_id uniqueness), so re-scans and restarts
    /// never double-book.  GIPS: the USD accumulates as net deposits
    /// outside trading P&L; booking an in-process flow re-anchors the
    /// drawdown peak from the next equity valuation (restart
    /// semantics -- in-place peak adjustment was retired after review
    /// rounds 24-41; see bridge_ingest.hpp).
    asio::awaitable<void> step_ingest_bridge_flows(
        BlockHeight block_height);

    /// [WARP-MILLIETH 2026-10-24] The same booking for
    /// accounting.bridge_secondary_asset_ids (wmilliETH.b by default):
    /// ledger leg, Net Deposits at the engine's own USD mark, inventory
    /// moved by the flow itself (or by Step 11's wallet reconcile,
    /// re-armed, when an absolute inventory write may already contain
    /// it), and the flow re-anchor of the drawdown peak.  Runs right after
    /// step_ingest_bridge_flows, before the invariant.  See
    /// accounting/bridge_ingest.hpp for the rules.
    asio::awaitable<void> step_ingest_secondary_bridge_flows(
        BlockHeight block_height);

    /// Fetch @p asset's wallet balance for the bridge scans and cache it
    /// stamped with @p block_height.  True only when the reply carried
    /// the confirmed and pending fields and pending_change is zero -- a
    /// settled snapshot that postdates every job the caller has read.
    /// False (and no cache write) when the wallet is closed, its circuit
    /// refuses, the asset has no wallet, or the reply is incomplete.
    /// @p validated, when given, says whether THIS call cached a validated
    /// snapshot -- independent of pending change, and never true from an
    /// earlier same-block entry a failed call left in place.
    /// [TARGET-GAP 2026-10-26] It does not check the wallet's sync, so every
    /// caller asks secondary_wallet_synced() first: a mid-sync reply is a
    /// partial balance, and the cache it writes feeds the ledger invariant,
    /// Step 7's wallet caps and Step 4's target-gap valuation.
    asio::awaitable<bool> fetch_bridge_balance(const AssetId& asset,
                                               BlockHeight block_height,
                                               bool* validated = nullptr);

    /// [WARP-MILLIETH review] Whether the wallet is known synced for the
    /// secondary scan's balance reads (since [TARGET-GAP 2026-10-26], every
    /// fetch_bridge_balance() caller's): Step 8 passed its sync gate in this
    /// heartbeat, else one on-demand get_sync_status per heartbeat.
    asio::awaitable<bool> secondary_wallet_synced(BlockHeight block_height);
    BlockHeight secondary_sync_checked_block_{0};
    bool        secondary_sync_ok_{false};
    /// [WARP-MILLIETH review] When the secondary scan last rebuilt the
    /// wallet-id map for an asset with no wallet (0 = never).
    BlockHeight secondary_wallet_map_refresh_block_{0};
    /// [GAS-RESERVE review] Reserved assets whose spendable coins Step 8
    /// could not establish this heartbeat: the balance gate suppresses
    /// every side that spends them.  Rebuilt at each Step 8.
    std::unordered_set<std::string> reserve_coins_unknown_;
    /// [LIVECFG] The wallet each reserved asset's exclusion list was last
    /// set on (Step 8).  A save that drops an asset from
    /// strategy.asset_reserve_units clears that wallet's list through this,
    /// so the coins stop being excluded even if the wallet map was rebuilt.
    std::unordered_map<std::string, std::int64_t> reserve_wallet_ids_;

    /// [WARP-MILLIETH] Record that @p asset_id's tracked inventory was
    /// just SET from the wallet (startup seed, Step 8 recovery seed,
    /// Step 11 one-shot reconcile), so a
    /// later secondary flow whose broadcast precedes it is not added on
    /// top of a quantity that may already contain it.
    void note_inventory_absolute_write(const std::string& asset_id);

    /// [MILLIETH-TOPUP 2026-10-24] Book the warp rebalancer's confirmed
    /// Dexie buys (warp_jobs.db dexie_takes) as takes: base, quote and fee
    /// legs under "take:<trade_id>" and a taker_fills row.  Read-only,
    /// idempotent per trade (ledger event_id uniqueness).  Runs before the
    /// invariant, from fresh synced wallet snapshots of both assets, and
    /// re-arms Step 11's wallet reconcile for each.  See
    /// accounting/topup_take.hpp.
    asio::awaitable<void> step_ingest_topup_takes(BlockHeight block_height);

    /// [OPTIONS-CAPITAL 2026-11-23] Book what moved between the trading funds
    /// and the options sub-account as capital: the options book's top-ups
    /// (read READ-ONLY from options.database_path, and confirmed by the
    /// wallet's own record of each one's transaction) and the fence going
    /// down or up (every change, in order, from the fence's log).  Ledger
    /// legs under options_withdrawal / options_deposit, Net Deposits at the
    /// engine's own USD mark, inventory by the flow itself or by Step 11's
    /// wallet reconcile re-armed, and the flow re-anchor of the drawdown
    /// peak.  Runs after the bridge scans, before the invariant.  What
    /// crosses the edge, what is booked and the known limits:
    /// accounting/options_transfer.hpp.
    asio::awaitable<void> step_ingest_options_transfers(BlockHeight block_height);
    /// What one booking came to.
    enum class OptionsBooking {
        Booked,  ///< Journalled now, with its side effects.
        Known,   ///< The ledger already held it.
        Wait,    ///< A price or a wallet snapshot is missing: next heartbeat.
        Never,   ///< It cannot book (no ledger opening before it).
        Failed,  ///< A write failed: next heartbeat.
    };
    /// What one pass booked, for its tail (peak, window, persistence).
    struct OptionsTally {
        bool                  reset_peak{false};
        /// A flow of the bridge asset was booked in this process: the bridge
        /// scan moves its tracked quantity when it next has a settled balance
        /// (see options_bridge_reanchor_block_).
        bool                  bridge_reanchor{false};
        bool                  inv_changed{false};
        std::set<std::string> rebase_assets;
        /// Assets whose tracked quantity moved with a flow (relatively): once
        /// the tracker is written their markers can go.
        std::set<std::string> settled_assets;
        std::size_t           booked{0};
        double                booked_usd{0.0};
    };
    /// Books one flow, all its legs or none.  `fence_event`: the flow is a
    /// fence transition, which is always recorded (a leg that cannot book is
    /// left out, and with none left one zero leg stands for the event).
    asio::awaitable<OptionsBooking> book_options_flow(
        const accounting::OptionsFlow& flow, bool fence_event,
        BlockHeight block_height, OptionsTally& tally);
    /// A fence-down event about to be booked, for the top-ups that go first.
    struct OptionsLowering {
        /// The ids of the coins the event returns; std::nullopt when it
        /// returns the address as it is now (the fence went down unseen),
        /// and every confirmed top-up then arrived before it.
        std::optional<std::vector<std::string>> coin_ids;
        double at_unix{0.0};  ///< When the fence went down.
        /// Every coin a list had while the fence was up before it went down,
        /// and when those sightings begin (rpc::CoinFence::Transition).
        std::vector<std::string> seen_ids;
        double seen_since_unix{0.0};
    };
    /// One pass over the options book's top-ups, in the order they were
    /// sent.  `lowering`: the fence-down event this pass goes before, or
    /// nullptr.  True when a top-up that must book could not yet: no
    /// fence-down event is booked in such a pass.
    asio::awaitable<bool> book_options_topups(
        const std::vector<accounting::OptionsTopUpRow>& rows,
        const OptionsLowering* lowering,
        BlockHeight block_height, OptionsTally& tally);
    /// What the wallet's record of a top-up's transaction says: whether it
    /// confirmed, and the id of the coin it created at the options address
    /// when the record shows one.
    struct OptionsProof {
        bool                       confirmed{false};
        std::optional<std::string> coin_id;
    };
    /// Asks the wallet (get_transaction) about @p topup, at most once per
    /// heartbeat; every heartbeat when @p ask_now, else at
    /// accounting::topup_proof_due's pace.  std::nullopt when it was not
    /// asked or gave no answer: never read as "unconfirmed".
    asio::awaitable<std::optional<OptionsProof>> options_topup_proof(
        const accounting::OptionsFlow& topup, bool ask_now, BlockHeight block_height);
    /// A validated wallet snapshot of @p asset read in this heartbeat, after
    /// the flows this step books; read at most once per heartbeat.
    asio::awaitable<bool> options_wallet_snapshot(const AssetId& asset,
                                                  BlockHeight block_height);
    /// Reads where the books stand on the fence from the ledger (the two
    /// members below).  False when the ledger could not be asked.
    bool load_options_books();
    /// The newest fence event's id ("" = none yet: the state the fence is
    /// found in is adopted) and the stamp top-ups are compared with
    /// (accounting::fence_up_stamp).  Read on the first pass and again
    /// after every fence event booked.
    bool        options_books_loaded_{false};
    std::string options_last_fence_event_id_;
    std::string options_fence_up_stamp_;
    /// The newest fence-up event's id, from the ledger ("" = none).
    std::string options_fence_up_event_id_;
    /// The newest fence-up event THIS process booked, and the coins of the
    /// list it took (accounting::topup_in_rise).
    std::string                             options_rise_event_id_;
    std::optional<std::vector<std::string>> options_rise_coin_ids_;
    /// The fence's log of its changes was begun (rpc::CoinFence::
    /// begin_transitions): from then on every change reaches the books.
    bool        options_log_begun_{false};
    /// Flows decided in this process (booked or found booked; never
    /// bookable), and what has been warned about once.
    std::set<std::string> options_booked_event_ids_;
    std::set<std::string> options_terminal_skip_ids_;
    std::set<std::string> options_warned_ids_;
    /// Assets with a journalled options flow the inventory tracker may not
    /// hold yet: the correction Step 11's wallet reconcile makes for one
    /// re-anchors, as a secondary bridge asset's does.  Mirrored durably in
    /// capital_reconcile_pending, and restored from it at startup.
    std::set<std::string> options_capital_assets_;
    /// Mojos by asset of options flows known and not booked yet (a top-up
    /// waiting to book; a fence event that could not be booked).  Rebuilt by
    /// every pass of the step; the invariant, next, carries it as tolerance.
    /// options_owed_ids_: the flows already counted in this pass.
    std::unordered_map<std::string, Mojo> options_pending_slack_;
    std::set<std::string>                 options_owed_ids_;
    /// The heartbeat of the newest bridge-asset options flow whose re-anchor
    /// waits for the bridge writer (0 = none).  That asset's tracked
    /// quantity is the bridge scan's alone, and it takes the flow in only
    /// from a settled balance -- possibly heartbeats after the booking
    /// discarded the peak, which equity has re-anchored at since.  The peak
    /// is discarded once more in the heartbeat the tracker first holds a
    /// settled post-flow balance; bounded by risk.loss_window_blocks.
    BlockHeight           options_bridge_reanchor_block_{0};
    /// The last process left that re-anchor owed (its marker in
    /// capital_reconcile_pending): it is owed from the first heartbeat.
    bool                  options_bridge_reanchor_restored_{false};
    /// Assets whose flows the tracker holds: their restart markers go once
    /// inventory_state has been written (persist_inventory_state), and not
    /// before -- a write that failed keeps them for the next.
    std::set<std::string> options_marker_clear_pending_;
    /// The assets options_wallet_snapshot read in heartbeat
    /// options_snapshot_block_.
    BlockHeight           options_snapshot_block_{0};
    std::set<std::string> options_snapshot_assets_;
    /// The wallet's answers about top-ups in heartbeat options_proof_block_,
    /// and the heartbeat each top-up was last asked about.
    BlockHeight                                                 options_proof_block_{0};
    std::unordered_map<std::string, std::optional<OptionsProof>> options_proof_cache_;
    std::unordered_map<std::string, BlockHeight>                 options_proof_asked_;

    /// Tie the ledger's implied balances to the wallet's confirmed balances
    /// and escalate on sustained, unexplained divergence.  Alert-only unless
    /// accounting.pause_enabled is set.
    void step_check_ledger_invariant(BlockHeight block_height);

    /// Alert when a quote stablecoin leaves its peg.  Accounting keeps
    /// valuing wUSDC.b/wUSDC/USDS at $1.00 either way -- this makes the
    /// exposure visible rather than silently priced in.
    void step_check_stablecoin_peg(BlockHeight block_height);

    /// Emit a trade decision-tree metric when the Prometheus exporter exists.
    void record_trade_decision_metric(const char* strategy,
                                      const char* scenario_id,
                                      const char* result);

    // -- Boost.Asio event loop -----------------------------------------------

    /// The single io_context that drives the polling timer and all async
    /// operations.  Owned by the Engine so that its lifetime encompasses
    /// all subsystem lifetimes.
    boost::asio::io_context ioc_;

    /// 5-second steady timer for block-height polling.
    boost::asio::steady_timer poll_timer_;

    /// Polling interval (configurable, default 5 seconds).
    static constexpr std::chrono::seconds kPollInterval{5};

    // -- Shared state --------------------------------------------------------

    /// Global mutable state shared across subsystems.
    std::shared_ptr<State> state_;

    /// SQLite persistence layer.
    std::unique_ptr<Database> db_;

    // -- RPC / API clients ---------------------------------------------------

    /// Chia full node RPC (port 8555).
    std::shared_ptr<rpc::ChiaFullNodeRPC> full_node_;

    /// Chia wallet RPC (port 9256).
    std::shared_ptr<rpc::ChiaWalletRPC> wallet_;

    /// [OPTIONS-FENCE] The options sub-account's coins, kept out of every
    /// wallet spend (rpc/coin_fence.hpp).  Null unless
    /// options.wallet.engine_fence is on (config.hpp OptionsFenceConfig).
    std::shared_ptr<rpc::CoinFence> coin_fence_;
    /// [OPTIONS-FENCE] "<puzzle hash>@<network>", published on the metrics
    /// endpoint so the book can check the fence is for its address.
    std::string options_fence_identity_;

    /// [OPTIONS-FENCE] Turn the fence on from config_.options_fence: the
    /// puzzle hashes, the full-node refresher, the wallet hook.
    void setup_coin_fence();

    /// [AUTO-FENCE] engine_fence: auto -- data/options_fence.flag, kept by the
    /// GUI while the options book is in use.  Resolved once in the
    /// constructor, beside pause.flag.
    std::filesystem::path options_fence_flag_path_;

    /// [AUTO-FENCE] Put the fence up or down to follow the flag; a flag that
    /// cannot be read counts as there.  Returns whether it moved.
    bool sync_options_fence_flag();

    /// [OPTIONS-FENCE] The fence's state on the metrics endpoint, for the GUI
    /// and the options book.  No-op without a fence or a metrics server.
    void publish_options_fence_metrics();

    /// Dexie aggregator REST client (shared with OfferManager for submission).
    std::shared_ptr<rpc::DexieClient> dexie_;

    /// CoinGecko external price reference client.
    std::shared_ptr<rpc::CoinGeckoClient> coingecko_;

    /// Cached CoinGecko prices (coin_id -> USD price).
    /// Updated once per polling_interval_ms in step_update_market_state.
    std::map<std::string, double> coingecko_prices_;

    /// [PARANCHOR 2026-08-30] USD per one unit of each non-USD peg
    /// currency ("EUR" -> 1.09), from the same fetch.  Consulted when a
    /// declared par needs converting into a USD anchor; an absent entry
    /// means that par stays un-anchored (never a silent 1:1).
    std::map<std::string, double> coingecko_fx_usd_;

    /// Timestamp of the last successful CoinGecko fetch.
    std::chrono::steady_clock::time_point coingecko_last_fetch_;

    /// Wall-clock instant of that same successful fetch, passed to
    /// MarketDataFeed::ingest_cex_reference so the CEX freshness gates
    /// measure the age of the DATA rather than the age of the re-ingest.
    /// Steady-clock cannot serve: Timestamp is a system_clock time_point.
    /// Default-constructed until the first success.  Note that passing that
    /// value would NOT read as "never observed": ingest_cex_reference maps
    /// Timestamp{} to now(), matching ingest_amm_mid.  It cannot be passed,
    /// because the only call site sits behind `if (!coingecko_prices_.empty())`
    /// and that cache is populated only by a successful fetch -- so the first
    /// ingest always carries a real observation time.
    std::chrono::system_clock::time_point coingecko_last_success_at_{};

    /// TibetSwap AMM reserve client -- the producer for
    /// ArbitrageDetector::set_tibetswap_reserves().
    std::shared_ptr<rpc::TibetSwapClient> tibetswap_;

    /// Timestamp of the last TibetSwap fetch attempt (successful or not).
    /// Gates the poll so a hard-down API is retried on the configured cadence
    /// rather than on every block.
    std::chrono::steady_clock::time_point tibetswap_last_fetch_;

    /// True once at least one TibetSwap poll has been attempted, so the very
    /// first heartbeat fetches immediately instead of waiting a full interval.
    bool tibetswap_fetch_attempted_{false};

    /// Wall-clock time of the last SUCCESSFUL TibetSwap reserve fetch, i.e.
    /// when the cached reserves were actually read from the chain.  This is
    /// what MarketDataFeed::ingest_amm_mid() is given as the observation time,
    /// so amm_age_seconds measures real staleness.  Default-constructed means
    /// "never fetched", and no AMM sample is published in that state.
    Timestamp tibetswap_reserves_at_{};

    /// True when tibetswap_reserves_at_ advanced on THIS heartbeat and the new
    /// reserves have not been published to the market data feed yet.  Step 1
    /// publishes once per successful fetch and then clears this; without it the
    /// cache was re-ingested every heartbeat, re-stamping a stale sample as
    /// fresh and making every AMM freshness gate unreachable.
    bool tibetswap_reserves_pending_{false};

    // -- Execution layer -----------------------------------------------------

    /// Coin-set (UTXO) manager for pre-splitting and locking.
    std::unique_ptr<execution::CoinManager> coin_mgr_;

    /// Last block at which coin pool maintenance ran.
    BlockHeight coin_pool_last_block_{0};

    /// True while a split transaction is pending confirmation.
    /// Prevents overlapping splits that would fail or waste fees.
    bool coin_pool_split_pending_{false};

    /// Offer lifecycle manager (create, monitor, cancel).
    std::unique_ptr<execution::OfferManager> offer_mgr_;

    /// Multi-source market data aggregation.
    std::unique_ptr<MarketDataFeed> market_data_;

    // -- Data / analytics ----------------------------------------------------

    /// Yang-Zhang hybrid volatility estimator per pair.
    std::unordered_map<std::string, std::unique_ptr<VolatilityEstimator>> vol_estimators_;

    /// Bayesian PIN estimator (adverse selection) per pair.
    std::unordered_map<std::string, std::unique_ptr<AdverseSelectionEstimator>> pin_estimators_;

    // -- Strategy layer ------------------------------------------------------

    /// [T1-11] Per-pair strategy instances to prevent state bleed.
    /// Each enabled pair gets its own StrategyBase (A-S or GLFT) so that
    /// price histories, regime states, and internal estimators are isolated.
    /// Follows the same pattern as vol_estimators_ and pin_estimators_.
    /// ISO/IEC 5055: no shared mutable state across independent pairs.
    std::unordered_map<std::string, std::unique_ptr<StrategyBase>> strategies_;

    /// Four-component spread optimizer.
    std::unique_ptr<SpreadOptimizer> spread_opt_;

    /// Per-pair multi-tier liquidity engine.
    std::unordered_map<std::string, std::unique_ptr<LiquidityEngine>> liquidity_engines_;

    /// Stablecoin depeg detector -- monitors pegged pairs for failure.
    std::unique_ptr<DepegDetector> depeg_detector_;

    /// Arbitrage detector -- scans for CEX-DEX, cross-DEX, triangular, and
    /// cross-bridge opportunities each block.
    std::unique_ptr<ArbitrageDetector> arb_detector_;

    /// Fee budget tracker -- dynamic fee selection, fee-vs-gain gating,
    /// daily budget enforcement.
    std::unique_ptr<FeeTracker> fee_tracker_;

    /// [T4-16] Online κ calibrator -- rolling fill-rate estimator that
    /// fits λ(δ) = A·exp(−κ·δ) from observed fill data.
    std::unique_ptr<KappaCalibrator> kappa_calibrator_;

    // -- Risk layer ----------------------------------------------------------

    /// Inventory tracking, cost basis, Kelly sizing, capital allocation.
    std::unique_ptr<InventoryTracker> inventory_;

    /// Pre-trade risk checks (no-loss, limits, flash crash).
    std::unique_ptr<PreTradeCheck> pre_trade_;

    /// Hedging framework (layers 1-4).
    std::unique_ptr<HedgingManager> hedging_;

    // -- Monitoring layer ----------------------------------------------------

    /// PnL attribution engine and trade logging.
    std::unique_ptr<PnLTracker> pnl_;

    /// Prometheus HTTP metrics exporter.
    std::unique_ptr<MetricsExporter> metrics_;

    /// Telegram alert manager.
    std::unique_ptr<AlertManager> alerts_;

    /// On-chain reconciler -- verifies internal state against full node.
    std::unique_ptr<OnChainReconciler> on_chain_reconciler_;

    // -- New strategy modules ------------------------------------------------

    /// Order book interaction tactician — gap-filling, join/improve/step-back.
    std::unique_ptr<OrderBookTactician> order_book_tactician_;

    /// Strategy portfolio — Brock-Hommes dynamic blending of strategy components.
    std::unique_ptr<StrategyPortfolio> strategy_portfolio_;

    /// CHIA structural edge optimizer — 5-factor composite multiplier.
    std::unique_ptr<ChiaEdgeOptimizer> chia_edge_;

    /// Coin age weighted quoting — age-based spread adjustment.
    std::unique_ptr<CoinAgeWeightedQuoting> coin_age_quoting_;

    /// Block cadence adaptive spread — block arrival timing.
    std::unique_ptr<BlockCadenceAdaptiveSpread> block_cadence_;

    /// Mempool sentinel — mempool-aware spread/skew.
    std::unique_ptr<MempoolSentinelStrategy> mempool_sentinel_;

    /// Dynamic market allocator — scores pairs and shifts capital.
    std::unique_ptr<MarketAllocator> market_allocator_;

    // -- New risk modules ----------------------------------------------------

    /// Strategic loss manager — 5-scenario EV analysis for rebalancing.
    std::unique_ptr<StrategicLossManager> loss_manager_;

    /// Inventory drift analyzer — random walk, trending, Monte Carlo.
    std::unique_ptr<InventoryDriftAnalyzer> drift_analyzer_;

    // -- Startup market analysis ---------------------------------------------

    /// Startup market analyzer.  Collects market observations for
    /// config_.strategy.startup_analysis_blocks blocks before entering
    /// active trading.  nullptr when startup_analysis_blocks == 0.
    std::unique_ptr<MarketAnalyzer> market_analyzer_;

    /// Spread multiplier derived from startup analysis.  Applied in
    /// step_apply_spread_optimizer() to widen/tighten initial spreads
    /// based on the analysis recommendation.
    ///   Conservative → 1.5  (50% wider)
    ///   Normal       → 1.0  (no change)
    ///   Aggressive   → 0.8  (20% tighter)
    /// Default 1.0 (no adjustment) if analysis is skipped.
    double analysis_spread_mult_{1.0};

    /// [T0] Coroutine: run the startup analysis phase.  Collects
    /// startup_analysis_blocks blocks of market data, exports per-block
    /// metrics, and logs the completed analysis summary.  Called from
    /// poll_loop_coro() before the main trading loop begins.
    boost::asio::awaitable<void> run_startup_analysis();

    // -- Runtime state -------------------------------------------------------

    /// The last block height successfully processed by on_new_block().
    std::atomic<BlockHeight> last_block_{0};

    /// Stop flag checked by the polling loop.
    std::atomic<bool> stop_requested_{false};

    /// [HIGH-2] Shutdown completion flag.  Set to true after cancel_all()
    /// completes (or times out) during shutdown().  Replaces the deadlock-
    /// prone promise/future pattern with a non-blocking atomic + timer poll.
    /// ISO/IEC 5055: no blocking .get()/.wait() on the io_context thread.
    std::atomic<bool> shutdown_cancel_done_{false};

    // -- Wallet circuit breaker ----------------------------------------------
    // [WALLET-CIRCUIT 2026-09-13] Stops wallet timeout cascades from stalling
    // the heartbeat.  It used to count THROWS out of Steps 2 and 8, and
    // neither step throws for a stalled wallet: detect_fills swallows every
    // get_offer failure, and Step 8's sync check logs and co_returns.  On
    // 2026-09-12 blocks 9284260, 9284302 and 9284313 took 156-173 s each --
    // 9-11 wallet calls in series, every one exhausting ~15.5 s of libcurl
    // retries -- and the breaker never opened in any of three stall windows.
    //
    // It now reads the wallet CLIENT's transport evidence (rpc_post records
    // how every call ended, whoever swallows the exception;
    // rpc/transport_evidence.hpp) through execution::wallet_gate
    // (execution/wallet_circuit.hpp), at every wallet_step_may_run() gate:
    //   * one transport failure since this heartbeat's mark, with nothing
    //     answering since, skips the rest of the heartbeat's wallet work;
    //   * execution::kWalletCircuitTripFailures consecutive transport
    //     failures, across callers and heartbeats, open the breaker; the poll
    //     loop's get_sync_status probe is still what closes it.

    /// The wallet client's transport counters at the top of the current
    /// heartbeat.  Only a failure after this mark skips the heartbeat, so the
    /// first wallet call of every heartbeat is always issued (the canary).
    rpc::TransportCounters wallet_transport_at_cycle_start_{};

    /// The per-heartbeat skip warns once per heartbeat, then drops to debug.
    bool wallet_skip_warned_this_cycle_{false};

    /// True when the circuit breaker has tripped (wallet assumed unreachable).
    bool wallet_circuit_open_{false};

    /// The one gate every wallet-dependent heartbeat step consults before
    /// its wallet calls.  false while the breaker is open, after a transport
    /// failure this heartbeat that nothing has answered since, and on the
    /// call that trips the breaker (which it opens).  @p step names the
    /// caller in the log line.  Deliberately NOT consulted by the S46 intent
    /// sweep (above every gate; it keeps its own per-id check), by startup,
    /// or by the breaker's probe.
    [[nodiscard]] bool wallet_step_may_run(std::string_view step);

    /// Set by every RISK-BREAKER pause: max drawdown and the rolling window
    /// (Step 13), ledger divergence (step_check_ledger_invariant, before
    /// Step 13) and the unvaluable book (S27, before trading and in Step 13).
    /// [S27-LIFT 2026-11-29] Cleared at runtime in three places only: the
    /// rolling-window cooldown and the unvaluable-book lift, each only while
    /// it OWNS the latch (window_loss_latched_ / unvaluable_latched_), and
    /// the operator's Resume in check_pause_flag while the drawdown is under
    /// max_drawdown_frac_. Otherwise it holds until a restart.
    /// A separate flag because BotStatus is NOT a safe carrier for breaker
    /// state -- check_pause_flag() flips any Paused status back to Running
    /// when the GUI flag is removed, without knowing who owns the pause, so
    /// a GUI toggle after a breaker trip would silently resume posting.
    bool breaker_pause_active_{false};

    /// The Step 8 skip warning fires once per breaker trip, then drops to
    /// debug -- re-warning every block for an indefinite pause is the same
    /// log spam Step 13 rate-limits.
    bool breaker_skip_warned_{false};

    /// [S33 2026-09-05] Pairs already warned about an INVERTED activity range
    /// (min_profit_margin_max_bps_override below the effective minimum margin,
    /// or a tier_spacing_max_bps_override entry below its base spacing).
    /// interpolate_activity_schedules clamps such a maximum rather than
    /// refusing to boot, so the warning is the only signal an operator gets --
    /// but the condition is a standing misconfiguration that would otherwise
    /// re-warn on every heartbeat for the life of the process.
    std::set<std::string> activity_range_warned_;

    /// [STEP6-CAUSE 2026-09-13] One no-quote warn gate per pair.  Step 6's
    /// no-quote warn used to fire on every heartbeat -- 556 XCH/BYC lines
    /// between the 2026-09-12 23:24 restart and 04:45, about 106 an hour.
    /// Process-local on purpose: it suppresses a log line, never a quoting
    /// decision.
    std::unordered_map<std::string, LimitBlockWarnGate> step6_no_quote_warn_gates_;

    /// [S19 review round 11] Whether the bridge scan can currently act
    /// as the bridge asset's inventory maintainer.  The Step 8 recovery
    /// seed and Step 11 one-shot reconcile exclude the asset ONLY while
    /// this holds -- if the scan stands down (ledger off, genesis not
    /// done, incomplete ledger, empty path, asset not opened), the
    /// recovery paths resume maintaining it instead of both sides
    /// standing down forever.
    [[nodiscard]] bool bridge_accounting_operational() const;


    /// [S19 review round 18] Ledger event ids already booked (or found
    /// already-booked) by the bridge scan.  Historical jobs stay in the
    /// scan forever, and without this every one of them executed a
    /// write transaction (BEGIN IMMEDIATE / INSERT OR IGNORE / COMMIT)
    /// per heartbeat for the lifetime of the database.  One no-op pass
    /// per restart warms the cache.
    std::set<std::string> bridge_booked_event_ids_;
    /// [S19 round 33] Event ids whose booking decision is TERMINAL for
    /// this process: unclassifiable rows, foreign-asset fingerprints,
    /// pre-opening chronology, and rejected valuations are immutable
    /// functions of the row content, the config, and the ledger
    /// opening, so such a job can never become bookable later.  Without
    /// this cache every permanently-skipped job (the expected
    /// pre-opening job 2 included) would keep the round-31
    /// unbooked-candidate check true forever and force an extra wallet
    /// RPC every heartbeat.  In-memory: restarts re-derive it.
    std::set<std::string> bridge_terminal_skip_ids_;
    /// [S19 rounds 35+42] Wall-clock ISO stamp captured on the
    /// scan's first invocation.  A flow whose completion (flow_at)
    /// predates it is already inside the current equity anchor, so
    /// booking it must NOT trigger the flow re-anchor -- erasing live
    /// drawdown state for capital that moved before this process
    /// existed.  Ties and unparseable stamps count as pre-process.
    std::string bridge_process_start_iso_;
    /// [S19 review round 10] Job ids whose skip condition
    /// (unclassifiable / foreign fingerprint / missing transition event)
    /// has already been warned about -- such jobs stay in the scan
    /// forever, and one legitimate milliETH job must not warn on every
    /// heartbeat for the lifetime of the database.
    std::set<std::int64_t> bridge_warned_jobs_;

    /// [WARP-MILLIETH 2026-10-24] The secondary scan's counterparts of
    /// the three caches above (booked, terminal, warned), kept apart so
    /// neither scan's verdict on a job is mistaken for the other's.
    std::set<std::string> secondary_booked_event_ids_;
    std::set<std::string> secondary_terminal_skip_ids_;
    std::set<std::int64_t> secondary_warned_jobs_;
    /// Secondary assets already warned about having no USD price while
    /// a flow waits on one (cleared when a price returns).
    std::set<std::string> secondary_unpriced_warned_;
    /// ISO stamp of each asset's last ABSOLUTE inventory write (see
    /// note_inventory_absolute_write).  In-memory: a restart's startup
    /// seed and one-shot reconcile re-stamp what they write.
    std::unordered_map<std::string, std::string> inventory_absolute_write_iso_;
    /// [WARP-MILLIETH review] Step 11 one-shot reconciles RE-ARMED by a
    /// booked secondary flow whose quantity may already be inside an
    /// earlier wallet-set write, and the booking block: the reconcile then
    /// accepts only a snapshot taken at or after it.
    std::unordered_map<std::string, BlockHeight> inventory_reconcile_not_before_;
    /// [MILLIETH-TOPUP review] Why each re-armed reconcile was armed: true
    /// for a bridge flow (a capital event -- the correction re-anchors the
    /// risk baselines), false for a top-up take only (a trade -- it must
    /// not).  Absent means the startup one-shot, which re-anchors.
    std::unordered_map<std::string, bool> inventory_reconcile_capital_;

    /// [MILLIETH-TOPUP] Top-up takes already decided this process (booked,
    /// found booked, or inside an opening), and those already warned about.
    std::set<std::string> topup_booked_ids_;
    std::set<std::int64_t> topup_warned_ids_;

    /// [S18 2026-08-23] Consecutive lifted evaluations of the max-drawdown
    /// condition; the re-alert gate only re-arms once this reaches the
    /// debounce streak, so one transient false read (a flaky wallet RPC
    /// corrupting an equity computation) cannot re-arm it mid-episode.
    int breaker_lift_streak_{0};
    int window_loss_recover_streak_{0};

    /// [S33 2026-09-05] True only while `breaker_pause_active_` is OWNED by
    /// the rolling-window loss breaker.  That latch is SHARED with the
    /// max-drawdown, unvaluable-book and ledger-divergence breakers, and the
    /// rolling window's auto-cooldown must not lift a pause it did not set:
    /// a ledger divergence ends in reconciliation and a drawdown trip in
    /// operator acknowledgement, neither of which is "the loss window went
    /// quiet".  Every OTHER site that sets `breaker_pause_active_` clears
    /// this one -- the ledger, unvaluable-book and max-drawdown escalations
    /// in Step 13, plus the S27 pre-trade unvaluable latch, where the clear
    /// is a provable no-op kept so this rule needs no exceptions -- so the
    /// window can never auto-resume out from under another breaker.
    ///
    /// Revocation is deliberately NOT reversible for the life of the pause:
    /// see the note at the max-drawdown revoke in step_check_alerts.
    /// Invariant: false whenever `breaker_pause_active_` is false.
    bool window_loss_latched_{false};

    /// [S27-LIFT 2026-11-29] True only while `breaker_pause_active_` is OWNED
    /// by the unvaluable-book check (S27). Taken only where that check SETS
    /// the latch -- before trading, or in Step 13 on the false-to-true edge
    /// -- never by Step 13's report of a pre-trade latch: a ledger escalation
    /// in between (step_check_ledger_invariant runs before Step 13) must not
    /// be handed back [review]. That pause lifts itself once the book is
    /// valued again (risk::evaluate_unvaluable_lift); every other breaker
    /// that trips revokes this, as it revokes `window_loss_latched_` -- the
    /// ledger escalation, and the max-drawdown and rolling-window breaches
    /// in Step 13 -- so the lift can never resume out from under one of
    /// them. Cleared with the latch (operator Resume, the window cooldown).
    /// Invariant: false whenever `breaker_pause_active_` is false.
    bool unvaluable_latched_{false};
    /// [S27-LIFT] Consecutive valuable evaluations toward lifting that pause.
    int unvaluable_lift_streak_{0};

    /// [S27-LIFT 2026-11-29] Set wherever a booked flow (or an inventory
    /// correction) discards the drawdown peak -- restart semantics -- and
    /// cleared once the peak is seeded again. While set, a valuation that is
    /// not authoritative may seed it (risk::flow_reanchor_may_seed): a
    /// restart's first book reads count as moving and value cleanly, a
    /// mid-run flow's may not for hours, and a zero peak pauses the engine.
    bool flow_reanchor_pending_{false};

    /// [S27-LIFT review] Every restart-semantics discard of the drawdown
    /// peak goes through here, so none can forget flow_reanchor_pending_.
    void discard_peak_for_flow();

    /// [S27-LIFT review] Clear the shared breaker latch and every owner flag
    /// with it (window_loss_latched_, unvaluable_latched_ and its streak):
    /// the window cooldown, the unvaluable-book lift and the operator Resume.
    void clear_breaker_latch();

    /// [S27-LIFT] Seed the peak after a booked flow, when
    /// risk::flow_reanchor_may_seed allows; clears flow_reanchor_pending_
    /// once a peak exists. `where` names the call site for the log.
    void reanchor_peak_after_flow(double equity_usd, const char* where);

    /// [S27-LIFT review] Set by compute_portfolio_equity_usd on heartbeat
    /// calls, beside valuation_degraded_: at least one held asset had a LIVE
    /// MARKET price (not a carry, and not its own declared par, which
    /// asset_usd_pseudo_price returns every heartbeat) on the last valuation;
    /// a held asset with a
    /// pricing route has NEVER been valued (it counts $0); and the USD value
    /// of held assets riding a carry past its TTL. The first two gate the
    /// flow re-anchor and the unvaluable-book lift; the third is logged at a
    /// re-anchor, as the part of the new peak that rests on old prices.
    bool   valuation_any_live_{false};
    bool   valuation_never_valued_held_{false};
    double valuation_expired_carry_usd_{0.0};

    /// [S17 2026-08-23] Last depeg status logged per pair, so Step 3 logs
    /// transitions at full severity and ongoing states at debug.
    std::unordered_map<std::string, DepegStatus> depeg_logged_status_;

    /// Timestamp of the last wallet recovery probe (to throttle retries).
    std::chrono::steady_clock::time_point wallet_last_probe_{};

    /// Minimum interval between wallet recovery probes when circuit is open.
    static constexpr std::chrono::seconds kWalletProbeInterval{30};

    /// Per-pair working storage for the current cycle's quotes.
    /// Populated by step_compute_quotes, consumed through steps 5-8.
    // [M10] Value-initialize all aggregate members to prevent
    // undefined reads on first access within a cycle.
    // ISO/IEC 5055: deterministic initial state for all fields.
    struct PairCycleState {
        std::string   pair_name;            ///< Pair being processed.
        QuoteResult   raw_quote{};          ///< Output of strategy.
        SpreadResult  spread_result{};      ///< Output of spread optimizer.
        Quote         risk_quote{};         ///< After risk filter.
        bool          quote_valid{false};   ///< False once a step drops the pair this cycle;
                                            ///< at Step 6, both sizes zero after the limits
                                            ///< (one may be the strategy's own 0).
        std::vector<TierQuote> ladder;      ///< Multi-tier expansion.

        // [T3-24] Dependency-aware gating: set to true only when Step 1
        // successfully fetches fresh market data for this pair.  Steps 4-8
        // are gated on this flag so that stale/missing data cannot propagate
        // into quoting and offer management.
        // ISO/IEC 5055: prevents acting on invalid upstream data.
        bool          market_data_valid{false};

        // [2026-08-01 adversarial review, finding 1] Step 7's uncertainty
        // width floor, threaded to Step 8 so quote-recovery repricing can
        // respect it without recomputing: the blended ladder centre in
        // mojos, and the per-pair minimum half-spread in bps
        // (max(min_profit_margin, tibetswap_fee, k_sigma * combined_sigma)
        // -- the same value the Step 7 width-floor pass enforces).  Both
        // stay 0 until Step 7 reaches ladder generation for the pair this
        // cycle; Step 8 treats 0 as "no floor available" and skips the
        // recovery repricing rather than running it unfloored.
        Mojo          quote_mid_mojos{0};
        // [FEEGAIN 2026-09-01] The centre BEFORE the Avellaneda-Stoikov
        // reservation shift -- our fair-value estimate, undisplaced.
        //
        // quote_mid_mojos above is that same centre AFTER the shift, which
        // deliberately moves quotes to manage inventory. That is not a
        // revision of what the asset is worth, so it is the wrong reference
        // for anything asking "how much edge does this tier carry": tier
        // price is centre*(1 +/- spacing), so measuring from the shifted
        // centre reports the nominal spacing identically on both sides and
        // erases the inventory-skew cost exactly where A-S places it.
        //
        // Captured after the peg anchor and the fair-value blend, before
        // the A-S block -- not blend.center, which is earlier and misses
        // the peg correction on stablecoin pairs. 0 when Step 7 never
        // reached the capture point.
        Mojo          quote_fair_centre_mojos{0};
        double        quote_min_half_spread_bps{0.0};

        // [REVIVE2 2026-10-22] Set in Step 4 for revive_market pairs: the
        // third-party book cannot price the pair by itself, so the revive
        // spread floor and size cap apply.
        bool          revive_thin{false};
        // [TIERMIN 2026-10-29] Step 7's minimum (base mojos) for each tier
        // it sized at its tier minimum this cycle, so Step 8 can retire a
        // resting offer the plan has moved past.  Empty when Step 7 set no
        // tier minimum; a side with no entry posts its plain ladder.
        std::map<std::pair<Side, std::uint8_t>, Mojo> tier_min_mojos;
        // [TIERMIN 2026-10-29] The risk-approved pool (base mojos) each side's
        // tiers were sized from this cycle, which bounds its tier minimums.
        SidePools     ladder_pools{};
        // [COINBUDGET 2026-10-30] Each side's share (in the mojos of the coin
        // it spends) of a coin its pairs together want more of than it holds,
        // set at the start of Step 7; nullopt while the coin's claims fit.
        std::optional<Mojo> coin_share_bid;
        std::optional<Mojo> coin_share_ask;
        // [WAITGROW 2026-11-01] The coin (in the mojos of the coin it spends)
        // each side can lock for its ladder this cycle: its share of what the
        // coin has free plus what its own resting offers hold, set at the
        // start of Step 7; nullopt while wait-to-grow is off or the coin's
        // balance is unknown.  Its tiers grow past their minimums only out of
        // this (tiermin::hold_growth_to_lockable).
        std::optional<Mojo> lockable_bid;
        std::optional<Mojo> lockable_ask;
        // [WAITGROW] Each tier's size before the wait-to-grow hold shrank it,
        // for the tiers it shrank: Step 8's size-staleness rule still judges
        // a resting offer against these, so a hold alone never cancels one.
        std::map<std::pair<Side, std::uint8_t>, Mojo> pre_hold_sizes;
        // [WAITGROW] Whether each side's growth was held to its lockable coin
        // this cycle, which makes its tiers count in the end-of-Step-7
        // reclaim; and the resting offers that reclaim picked, which Step 8
        // retires to give their growth back to planned tiers with no offer.
        bool          wait_to_grow_bid{false};
        bool          wait_to_grow_ask{false};
        std::set<std::string> growth_reclaim_ids;
        // [SYNTH 2026-10-22] The error bar (bps) of the synthetic quoting
        // price published for this pair in Step 1; 0 when none was.
        double        revive_synth_sigma_bps{0.0};
        double        revive_synth_price{0.0};
        // [SYNTH 2026-10-22] Each leg's peg suspension when Step 1 built
        // this heartbeat's references; a leg suspended later in the same
        // heartbeat makes them ineligible (revalidate_after_peg_observation).
        bool          ref_base_suspended{false};
        bool          ref_quote_suspended{false};

        // [2026-09-02, review] The spread SpreadOptimizer::compute_spread()
        // produced, captured before Step 5's first adjustment site.
        //
        // Step 5 mutates spread_result.total_spread_bps at ten sites -- eight
        // multiplications and TWO ASSIGNMENTS (the order-book tactician and
        // the global half-spread cap) that discard everything before them.
        // A telemetry gauge built from the multipliers therefore cannot
        // describe what was posted, and one was: it multiplied two of the ten
        // and was labelled "Effective Multiplier".  Keeping the base here lets
        // the applied multiplier be MEASURED as end/start, which follows any
        // future site -- multiplication, assignment or clamp -- without
        // anyone remembering to update a product.
        //
        // 0 until Step 5 runs compute_spread() for this pair this cycle;
        // consumers treat 0 as "no reading" rather than as 1.0x.
        double        spread_base_bps{0.0};

        // [STEP6-CAUSE 2026-09-13] Step 4's inventory input and the q_max
        // the pair's strategy was built with (effective_q_max).  Avellaneda
        // sizes bid = q_max*max(0, 1-q/q_max) from TOTAL base holdings
        // (avellaneda.cpp:268-270), so Step 6 prints both when it explains a
        // zero side.  Both stay 0 until Step 4 quotes the pair; cycle_ is
        // rebuilt every heartbeat.
        double        strategy_q{0.0};
        double        strategy_q_max{0.0};

        // [PACE 2026-09-13] This heartbeat's pace plan for the pair.  The
        // default (managed == false) makes every pace hook a no-op, and cycle_
        // is rebuilt every heartbeat, so a plan never outlives its heartbeat.
        strategy::pace::PairPlan pace{};
    };

    /// Per-pair cycle state for the current block.
    std::unordered_map<std::string, PairCycleState> cycle_;

    /// [COINBUDGET 2026-10-30] What one pair side's sizing wanted of the coin
    /// it spends in the last Step 7, in that coin's mojos
    /// (strategy/coin_budget.hpp).  cycle_ is rebuilt every heartbeat, so the
    /// claims live here until the next Step 7 splits a short coin by them.
    struct CoinClaim {
        std::string coin{};   ///< "xch" or the CAT asset id
        Mojo        mpu{0};   ///< the coin's mojos per unit, for its reserve
        double      demand{0.0};
        /// [TIERFIRST 2026-10-31] The side's minimum offer sizes, widest tier
        /// first, in the coin's whole mojos: funded first when the coin is
        /// short (strategy::coin_budget::Claim::tiers).
        std::vector<double> tiers{};
    };
    struct PairCoinClaims {
        CoinClaim bid{};
        CoinClaim ask{};
    };
    std::unordered_map<std::string, PairCoinClaims> coin_claims_;
    /// [WAITGROW 2026-11-01] Coins whose wait-to-grow reclaim is standing
    /// down because whole coins lock them, so the hint is logged at info
    /// once per episode.
    std::set<std::string> wait_grow_whole_coin_warned_;
    /// [WAITGROW-MIN 2026-11-01] Pair sides ("pair|bid" / "pair|ask") whose
    /// tiers with no offer were started at their minimum, so the line logs at
    /// info once per episode.
    std::set<std::string> wait_grow_started_logged_;
    /// [WAITGROW-MIN review] The tiers whose own offer was on the book within
    /// the last few blocks: a missing one is a deferred refresh replacement,
    /// planned at its plan, not started at its minimum.
    strategy::tiermin::RecentTierOffers<std::tuple<std::string, Side, std::uint8_t>>
        wait_grow_recent_offers_;

    // -- Ratio-based inventory rebalance mode (per pair) -------------------
    // [RATIO-MODE-PERSIST 2026-11-08] The hysteresis lives in
    // xop/strategy/ratio_mode.hpp; the modes are saved to the database on
    // every transition and restored at startup (they used to reset to
    // Neutral on every restart).
    using RatioRebalanceMode = strategy::ratiomode::Mode;
    std::unordered_map<std::string, RatioRebalanceMode> ratio_rebalance_modes_;

    /// [RATIO-MODE-PERSIST review] Pairs whose mode was restored at startup.
    /// A restored mode makes no transition until both of the pair's assets
    /// have been checked against the wallet this process (Step 11's one-shot
    /// reconcile, or the bridge scan for the bridge asset), or until
    /// kRatioModeHoldMaxBlocks after Step 11's first block: before that the
    /// ratio comes from quantities the last process saved, which a deposit
    /// or withdrawal while the engine was down makes untrue.
    std::unordered_set<std::string> ratio_mode_held_pairs_;
    static constexpr BlockHeight kRatioModeHoldMaxBlocks = 192;  // ~1 hour

    /// [RATIO-MODE-PERSIST review] The one observation both mode sites
    /// decide on: the pair's own holdings ratio valued at the published mid
    /// (MarketDataFeed::get_mid_price), without Step 7's blended centre,
    /// reservation shift or cross-pair adjustment.  nullopt without a mid.
    [[nodiscard]] std::optional<double> ratio_mode_ratio(
        const PairConfig& pc, const std::string& pair_name) const;

    /// True while @p pair_name's restored mode is held (see above); the
    /// first call that finds it checked or timed out releases it.
    [[nodiscard]] bool ratio_mode_held(const std::string& pair_name,
                                       const PairConfig& pc,
                                       BlockHeight block_height);

    /// Apply a mode transition: store it, log it, and save it so a restart
    /// resumes from it.  @p step names the caller in the log ("Step 7").
    void set_ratio_mode(const std::string& pair_name,
                        RatioRebalanceMode prev_mode,
                        RatioRebalanceMode next_mode,
                        double inv_ratio,
                        const strategy::ratiomode::Bands& bands,
                        const char* step);

    // [H6] Portfolio-equity high-water mark for drawdown detection in
    // step 13 alerts.  Monotonically non-decreasing; updated each cycle in
    // step_check_alerts.
    // ISO/IEC 5055: prevents false drawdown resets on equity oscillation.
    //
    // [DRAWDOWN-EQUITY 2026-08-04] USD PORTFOLIO EQUITY (sum of holdings x
    // USD price), replacing the P&L-total peak: measuring drawdown against
    // the ~$25 P&L peak turned a ~5% overnight XCH retrace (~$8 of marks on
    // a ~$158 book) into a "60% drawdown" false trip at 04:14.  In-memory
    // only, re-seeded from the first cycle after every restart -- A RESTART
    // RE-ANCHORS THE PEAK to current equity, exactly as the old P&L peak
    // behaved; the breaker then protects against drawdown from that new
    // anchor.  No persisted state carries the old semantics across the
    // change.
    double peak_equity_hwm_usd_{0.0};

    // [MEDIUM-7] note: the old P&L peak needed an explicit first-cycle
    // seed flag because P&L can be negative and max(0, pnl) would have
    // hidden a losing start.  Equity is non-negative by construction, so
    // the monotonic max IS the seed and the flag is retired; the startup
    // grace window covers the pre-valuation cycles.

    // [DRAWDOWN-EQUITY 2026-08-04] Last successfully observed USD price
    // per asset unit, keyed by asset id.  When an asset has no live USD
    // conversion this cycle (empty book, cold feed), its equity
    // contribution is carried at this last-known price instead of being
    // dropped: a vanished conversion would otherwise delete the asset's
    // entire value from equity and read as an instantaneous crash --
    // firing the breaker on a DATA GAP rather than a market move.
    std::unordered_map<AssetId, double> last_asset_usd_price_;

    // [S20 2026-08-24] Block at which each asset last had a LIVE
    // valuation-grade price (as opposed to a carried one).  When a held
    // asset's carry outlives risk.valuation_carry_ttl_blocks, the equity
    // figure is declared degraded for the cycle: the value itself keeps
    // being used (a data gap must not read as a crash) but it loses the
    // authority to move the drawdown PEAK.  Breakers stay armed against
    // the frozen peak -- disarming them would fail open.
    std::unordered_map<AssetId, BlockHeight> last_asset_live_block_;

    /// [S20 2026-08-24] Last quote_usd_factor per pair whose SOURCE
    /// snapshot was valuation grade (or a par constant).  The stored P&L
    /// conversion is refreshed only from these: an ungraded cross must not
    /// convert a graded mid into USD unrealized P&L and feed the
    /// rolling-window breaker.  Carried rather than zeroed, because
    /// PnLTracker reads a non-positive factor as "basis unknown" and
    /// zeroes the mark.
    std::unordered_map<std::string, double> last_trusted_quote_usd_factor_;

    /// [S20] Set by compute_portfolio_equity_usd when any held asset's
    /// carry has outlived its TTL this cycle.  Consumed by Step 13, where
    /// it removes PEAK-UPDATE authority ONLY: a suspect number must not
    /// ratchet the high-water mark, but both breakers stay armed and keep
    /// comparing against the frozen peak.  Disarming them would make a
    /// risk control fail open for a condition that can persist hours.
    bool valuation_degraded_{false};

    /// [S27 2026-08-27, tightened by S33] TRUE only when something is held,
    /// NOTHING was priced live this cycle, AND nothing is being bridged by a
    /// still-valid carry.
    ///
    /// The third clause is not a detail. Without it a single quiet tick on a
    /// healthy asset -- exactly the transient the carry mechanism exists to
    /// bridge -- combined with some other asset's standing degradation gave
    /// (grace, degraded, all_unpriced) = (true, true, true) and latched the
    /// breaker permanently. The guard meant to tell a data gap from an
    /// outage was being satisfied by a DIFFERENT asset than the one that had
    /// gone quiet.
    ///
    /// Distinct from valuation_degraded_, which means "at least one", and
    /// the distinction decides whether the drawdown comparison means
    /// anything. With one asset still live or still bridged, equity moves
    /// and the comparison works. With nothing live and nothing bridged,
    /// equity is a mix of carried fiction and S32 write-offs sitting at the
    /// value the peak was frozen at, so the drawdown reads 0 forever.
    bool valuation_all_unpriced_{false};

    /// Whether the last valuation saw ANY held asset.
    ///
    /// Distinguishes a zero peak that is honest -- an empty book has nothing
    /// to protect -- from a zero peak while holding, which leaves the
    /// drawdown breaker unable to fire at all.
    bool valuation_holds_anything_{false};

    /// Set when the pre-trading fail-closed latch fires, cleared when Step 13
    /// has sent the detailed log and the operator alert.
    ///
    /// Needed because Step 13's branch is gated on !breaker_pause_active_,
    /// so latching earlier would otherwise suppress the very report that
    /// justified moving the latch forward -- and CircuitBreaker alerts are
    /// event-driven, so a suppressed one is never re-sent.
    bool unvaluable_report_pending_{false};

    /// [S32 2026-08-27] One-shot log guards. Both conditions re-evaluate
    /// every heartbeat and would otherwise emit a warn line per asset per
    /// block; the operator needs to see each one ONCE, loudly. Not cleared
    /// on recovery -- a written-off asset only becomes priceable again via
    /// a config change, which means a restart.
    std::set<AssetId> writeoff_logged_;
    std::set<AssetId> never_valued_logged_;

    /// [S20] Peak-update authority: the clean-streak debounce and the
    /// transition signals that drive the warn-once logging.  Pure logic in
    /// risk/valuation_authority.hpp so the semantics are test-pinned
    /// (cpp/tests/test_valuation_authority.cpp) rather than living only
    /// inside Step 13.
    risk::ValuationAuthorityGate valuation_authority_;

    // [DRAWDOWN-EQUITY 2026-08-04] Re-alert suppression for the breakers:
    // while the engine stays Paused on a persisting condition, the
    // CRITICAL alert is re-raised at most every
    // risk.breaker_realert_minutes (default 30) and the condition is
    // otherwise logged at info level.  Cleared when the condition lifts.
    risk::BreakerRealertGate breaker_realert_gate_;

    // [T8-03] Drawdown grace period: skip the HWM drawdown circuit breaker
    // for the first N blocks after engine start so that a small initial
    // loss from the zero-peak case does not immediately pause the engine.
    uint32_t drawdown_grace_remaining_{0};

    // [T3-10] Flash-crash circuit breaker state machine.
    // Transitions: Normal -> Crash -> Recovery -> Normal.
    // During Crash and Recovery states, Step 8 (offer posting) is gated.
    // ISO/IEC 5055: deterministic initial state; exhaustive enum.
    FlashCrashState flash_crash_state_{FlashCrashState::Normal};

    // [REVIVE2 2026-10-22] With strategy.revive_isolate_flash_crash, each
    // revive_market pair runs its own state machine here and is left out
    // of flash_crash_state_. Absent = Normal.
    std::unordered_map<std::string, FlashCrashState> revive_crash_state_;
    // [WIDEBOOK-ISOLATE 2026-11-21] A pair whose crash only too-wide books
    // show runs its own state machine here, out of flash_crash_state_, until
    // it is Normal again or the narrow books confirm the drop. Absent = Normal.
    std::unordered_map<std::string, FlashCrashState> wide_crash_state_;
    // [WIDEBOOK-NOQUOTE 2026-11-21] Pairs Step 4 holds back: a book too wide
    // to price and no usable fair value. For the once-per-episode log lines.
    std::unordered_set<std::string> wide_book_held_;

    // [REVIVE2 2026-10-22] Each revive pair's own trading flows (booked
    // in Step 2 from its fills, in memory, so they restart at zero), valued
    // and sampled into a rolling 24h window in step_update_pnl, read in
    // Step 4 against strategy.revive_daily_loss_budget_usd. Pairs currently
    // over budget are kept in revive_over_budget_ so the transition logs
    // once.
    std::unordered_map<std::string, revive::PairFlows> revive_flows_;
    revive::LossBudget revive_loss_budget_;
    std::unordered_set<std::string> revive_over_budget_;
    // [SYNTH 2026-10-22] Revive pairs whose budget cannot value their
    // exposure (Step 11); treated as over budget until a mark returns.
    std::unordered_set<std::string> revive_budget_blind_;
    // [SYNTH 2026-10-22] Revive pairs priced synthetically that have no
    // eligible price this heartbeat; revive maintenance cancels their
    // resting offers while the book is thin.
    std::unordered_set<std::string> revive_price_ineligible_;

    // [REVIVE2 2026-10-22] Set only for the duration of a Step 8 run made
    // while the global flash-crash guard is engaged: step_manage_offers
    // then manages ONLY these revive pairs and skips every cross-pair
    // maintenance pass (expired-offer retire, UTXO liberation, pace caps,
    // reconciliation), which the guard keeps off for everything else.
    std::optional<std::unordered_set<std::string>> step8_pair_filter_;

    // [SYNTH 2026-10-22] Per-asset Dexie trade history (keyed by asset id)
    // and each revive pair's last synthetic price with when it was made.
    // In memory: they rebuild from Dexie and the solve after a restart.
    struct SynthTape {
        std::vector<synth::TapeTrade>         trades;
        std::chrono::steady_clock::time_point fetched_at{};
    };
    std::unordered_map<std::string, SynthTape> synth_tapes_;
    struct SynthPairMark {
        synth::PriceSource                    src;
        std::chrono::system_clock::time_point at{};
        // Each leg's peg suspension when the price was made: a suspended
        // leg's listing, and any estimate, were left out of it.
        bool base_suspended{false};
        bool quote_suspended{false};
    };
    std::unordered_map<std::string, SynthPairMark> synth_last_good_;
    struct SynthAssetMark {
        synth::PriceSource                    src;
        std::chrono::system_clock::time_point at{};
        bool listing_free{false};  // computed without the feed listing
    };
    std::unordered_map<std::string, SynthAssetMark> synth_asset_last_good_;

    // XCH Recovery Mode -- entered when XCH spendable drops below threshold.
    // While active: offers cancelled, Steps 7-8 skipped, engine scans for
    // cheap XCH asks to take.  Exits when XCH > recovery_target.
    bool xch_recovery_mode_{false};

    /// True if offers were already cancelled on recovery mode entry.
    bool xch_recovery_cancelled_{false};

    // [v0.7.38] Cached XCH confirmed balance (mojos), queried once per
    // heartbeat before Step 7.  Used by step_generate_ladder to hard-cap
    // avail_inventory against actual wallet balance.
    Mojo xch_confirmed_balance_{0};

    // UTXO liberation cooldown -- after liberation cancels offers or detects
    // no offers to cancel, suppress the pair loop for this many heartbeats
    // to let cancel transactions confirm on-chain.  Prevents the engine from
    // posting offers that would immediately get liberated next heartbeat.
    // Resets early if spendable recovers above 2× reserve.
    int liberation_cooldown_{0};

    // -- Buyer (Step 9e) state -----------------------------------------------
    // Per-pair last take block for cooldown enforcement.
    std::unordered_map<std::string, BlockHeight> buyer_last_take_block_;

    // Per-pair accumulated take volume in current epoch for daily cap.
    std::unordered_map<std::string, double> buyer_epoch_taken_;

    // Block at which the current epoch started (for daily cap reset).
    BlockHeight buyer_epoch_start_{0};

    // Count of successful takes this block (for per-block cap).
    uint32_t buyer_takes_this_block_{0};

    // -- Midpoint recycling (Step 9d) state ---------------------------------
    std::unordered_map<std::string, BlockHeight> midpoint_last_take_block_;
    std::unordered_map<std::string, double> midpoint_epoch_taken_xch_;
    BlockHeight midpoint_epoch_start_{0};
    uint32_t midpoint_takes_this_block_{0};

    // -- Drift corrector (Step 9f) state ------------------------------------
    // Last block at which the corrector successfully took an offer (for
    // cooldown enforcement) and a rolling 24h history of take timestamps
    // (for the daily-trade quota).
    BlockHeight last_drift_correction_block_{0};
    std::deque<std::chrono::system_clock::time_point> drift_correction_history_;

    // True when Step 9c successfully took at least one offer on this block.
    bool crossed_book_take_this_block_{false};

    // -- [S40 remainder 2026-09-01] Step 9c take-retry state ----------------
    // SEVEN members above declare Step-9 cooldowns and per-block caps that a
    // repo-wide grep over cpp/src and cpp/include finds NO read and NO write
    // of -- buyer_last_take_block_, buyer_epoch_taken_,
    // buyer_takes_this_block_, midpoint_last_take_block_,
    // midpoint_epoch_taken_xch_, midpoint_takes_this_block_ and
    // crossed_book_take_this_block_ each occur exactly once, at their own
    // declaration. The "no backoff" half of S40 is therefore not an oversight
    // in one path; it is seven declared-and-forgotten members whose comments
    // describe enforcement that was never written. Step 9f's
    // last_drift_correction_block_ is the one that IS wired.
    // This one is wired, and its policy lives in a pure header so a test can
    // hold it -- nothing in cpp/tests constructs an Engine (TODO S36).
    //
    // Bounded by three rules, each covering the other's failure mode:
    // retain_live() prunes to the pair's live book (only on a cycle whose
    // book read non-empty -- clearing on an empty read would wipe every
    // suppression and resume the storm), sweep() ages entries out and
    // enforces the hard cap.
    execution::TakeRetryBook crossed_book_retry_;
    execution::TakeRetryConfig crossed_book_retry_cfg_{};

    // [T3-09] Max-drawdown global circuit breaker threshold.
    // Drawdown fraction = risk::equity_drawdown_frac(peak_equity_hwm_usd_,
    // equity_usd) -- portfolio equity on both sides ([DRAWDOWN-EQUITY
    // 2026-08-04]).  When exceeded, engine transitions to
    // BotStatus::Paused and alerts.  Configurable via
    // risk.max_drawdown_frac in config.yaml; default 10% of equity.
    // ISO/IEC 5055: named constant with documented default.
    double max_drawdown_frac_;

    // [T3-36] Rolling time-window PnL loss circuit breaker.
    //
    // Records (block_height, total_pnl_USD) pairs each heartbeat cycle
    // ([DRAWDOWN-USD 2026-08-02]: USD double, previously the raw
    // quote-mojo sum).  The deque is trimmed to retain only entries within
    // the most recent loss_window_blocks blocks; stale entries (age >=
    // window) are discarded from the front.  The oldest surviving entry
    // provides the baseline PnL for the window loss calculation.
    //
    // Loss in window = oldest_pnl_usd - current_pnl_usd (positive = losing).
    // Threshold      = risk::window_loss_threshold_usd(peak_pnl_hwm_usd_,
    //                  anchor, max_window_loss_bps); the anchor falls back
    //                  to the live 1-XCH USD value (or the conservative
    //                  fixed nominal) when the bot has never been
    //                  profitable.
    //
    // When loss_in_window > threshold AND threshold > 0, the engine
    // transitions to BotStatus::Paused the same way the HWM circuit breaker
    // does.  The two circuit breakers are independent; either can fire first.
    //
    // ISO/IEC 27001:2022: continuous monitoring within a bounded time window.
    // ISO/IEC 5055: deque prevents unbounded memory growth.
    std::deque<std::pair<BlockHeight, double>> pnl_window_usd_;
    /// [WARP-MILLIETH review] Assets with a booked secondary bridge flow
    /// that State has not yet absorbed, and the block it was booked at:
    /// Step 13 restarts the rolling window instead of extending it while
    /// any remain, since the State-based unrealized move is capital, not a
    /// loss.  Bounded by one loss window per entry.
    std::unordered_map<std::string, BlockHeight> pnl_window_rebase_assets_;

    // [T3-08] NHE (Natural Hedge Efficiency) for step 10.
    // [ALERT-NOISE] Per pair, over a rolling window of blocks (NheWindow),
    // fed from step 2 fill data; it used to be one block's fills, summed
    // across pairs.  The latch sends a HedgeImbalance when a pair turns
    // one-sided, then at most once per window while it stays so.
    std::unordered_map<std::string, NheWindow>     nhe_windows_;
    std::unordered_map<std::string, NheAlertLatch> nhe_latches_;
    /// [review #251] Pairs whose window was read back from trade_log, or that
    /// Step 2 has fed since the start: reading them back again would count a
    /// fill twice.
    std::unordered_set<std::string> nhe_seeded_;
    /// [review #251] AlertManager::delivery_epoch() the latches were armed at.
    std::uint64_t nhe_delivery_epoch_{0};

    // [T5-CR1] VPIN validation gate (Andersen & Bondarenko 2014).
    // Runtime tracker that measures whether VPIN activations (vpin_mult > 1.0)
    // actually predict adverse fills within a sliding block window.  If the
    // precision drops below vpin_min_precision_ after a burn-in period, the
    // engine warns the operator that VPIN may lack incremental predictive
    // power beyond raw volume and volatility.
    // ISO/IEC 27001:2022: operational monitoring of signal quality.
    // ISO/IEC 5055: deterministic zero-initialization; named constants.

    /// Rolling-window counters for VPIN signal quality.  The window covers
    /// the last kVpinRollingWindow activations so that precision reflects
    /// recent signal quality and can recover from early false-positive bursts.
    /// ISO/IEC 25000: operational quality metric with bounded memory.
    static constexpr uint32_t kVpinRollingWindow = 200;

    /// Total activations (lifetime, for burn-in gating only).
    uint32_t vpin_activations_{0};

    /// Rolling true-positive count (reset when window rolls over).
    uint32_t vpin_rolling_tp_{0};

    /// Rolling total resolved within the window (TP + FP).
    uint32_t vpin_rolling_resolved_{0};

    /// Activations whose validation window expired with no adverse fill.
    uint32_t vpin_false_positives_{0};

    /// How many blocks after a VPIN activation to wait for an adverse fill
    /// before classifying the activation as a false positive.
    static constexpr uint32_t kVpinValidationWindow = 10;

    /// Minimum acceptable precision (TP / resolved) before warning.
    /// Default 0.3 (30%).  Below this after kVpinBurnIn activations, a
    /// warning is emitted suggesting VPIN weight reduction.
    static constexpr double kDefaultVpinMinPrecision = 0.30;
    double vpin_min_precision_{kDefaultVpinMinPrecision};

    /// Burn-in count: precision warnings are suppressed until this many
    /// activations have been recorded (avoids noisy early signals).
    static constexpr uint32_t kVpinBurnIn = 100;

    /// Maximum pending activations awaiting validation.  Prevents unbounded
    /// growth if block_height stalls (node sync failure).
    /// ISO/IEC 5055: bounded container under all reachable states.
    static constexpr size_t kMaxPendingActivations = 512;

    /// Ring buffer of block heights at which VPIN activated.
    /// Entries are removed once validated (TP) or expired (FP).
    /// ISO/IEC 5055: bounded by kMaxPendingActivations.
    std::vector<BlockHeight> vpin_activation_blocks_;

    // -- [T4-02] Reorg protection: pending-fill confirmation buffer --------
    // Fills detected by detect_fills() are first inserted here keyed by
    // their confirmed block height.  Each heartbeat cycle, fills whose
    // age (current_block - fill_block) >= confirmation_depth_blocks are
    // promoted to actual fill processing (inventory, PnL, DB, etc.).
    // Fills are evicted after processing or if the wallet reports them as
    // no longer confirmed (reorg rollback).
    // ISO/IEC 27001:2022: prevents accepting fills that a chain reorg may
    // reverse, protecting cost-basis integrity.
    std::vector<Fill> pending_unconfirmed_fills_;

    /// [S25 2026-08-24] Offers the wallet reported terminal, awaiting the
    /// same confirmation depth fills use before the outcome is written.
    ///
    /// The write is ONE-WAY: update_offer_status reopens a terminal row
    /// only for a fill, so a reorg-revived offer could never return to
    /// pending once "cancelled" landed.  Entries also survive a transient
    /// persistence failure and are retried, because detect_fills clears
    /// its own terminal list every call -- dropping one here would strand
    /// the row as pending until a restart re-observed it.
    struct PendingTerminal {
        std::string offer_id;
        BlockHeight observed_block{0};
        /// Consecutive maturity rechecks that reached no verdict because
        /// the wallet was unreachable.  Bounds the buffer: see
        /// kMaxTerminalRechecks.
        std::uint32_t recheck_failures{0};
        /// Consecutive failures to WRITE the confirmed status.  Counted
        /// separately from recheck_failures: a wallet that will not answer
        /// and a database that will not accept the row are different
        /// faults, and only the second one is still costing a wallet RPC
        /// on every retry.
        std::uint32_t persist_failures{0};
    };
    std::vector<PendingTerminal> pending_unconfirmed_terminals_;

    /// Give up re-verifying a matured terminal observation after this many
    /// consecutive no-verdict rechecks.  On exhaustion the entry is DROPPED
    /// rather than written: an unwritten row stays "pending" and is
    /// re-observed on the next process start, which is merely the old
    /// behaviour, whereas a blind write can mark a live offer cancelled
    /// forever (the row is one-way for anything but a fill).
    static constexpr std::uint32_t kMaxTerminalRechecks = 10;

    /// Give up persisting a re-verified terminal status after this many
    /// consecutive write failures.  A transient fault (SQLITE_BUSY) clears
    /// long before this; a permanent one (disk full, corrupt file) would
    /// otherwise retry every block forever, and each retry spends a wallet
    /// get_offer RPC re-verifying an entry it cannot write -- reintroducing
    /// exactly the wallet-daemon load that detect_fills' poll throttling
    /// exists to avoid.
    static constexpr std::uint32_t kMaxTerminalPersistFailures = 10;

    /// [FILL-PROOF, review #171] Dead offers whose offer_log write failed.
    /// detect_fills() reports a dead offer ONCE, having already stopped
    /// tracking it, so a failed write would otherwise wait for the next
    /// process start.  Retried each heartbeat, up to
    /// kMaxTerminalPersistFailures consecutive failures, as S25 retries its own.
    struct PendingDeadWrite {
        execution::OfferManager::DeadOffer dead{};
        std::uint32_t                      failures{0};
    };
    std::vector<PendingDeadWrite> pending_dead_writes_;

    /// Buffer an offer the wallet reported terminal so Step 2 can persist
    /// it once the observation has matured and been re-verified.  Ignores
    /// an id already buffered, since detect_fills() and reconcile_offers()
    /// can both surface the same offer in one cycle.
    void buffer_terminal_offer(const std::string& offer_id,
                               BlockHeight        observed_block);

    // -- PID adaptive spread controller state (per-pair) ------------------
    // Tracks fill-rate EMA and PID accumulators for each trading pair.
    // Updated in Step 2 (fill counting) and Step 5 (PID update + apply).
    struct SpreadPidState {
        double   ema_fill_rate{0.0};     ///< Exponential moving average of fill signal.
        double   integral_error{0.0};    ///< Accumulated integral error.
        double   prev_error{0.0};        ///< Previous error for derivative term.
        double   current_mult{1.0};      ///< Current output spread multiplier.
        uint32_t blocks_active{0};       ///< Blocks since first offer was posted.
        int      fills_this_cycle{0};    ///< Fills counted this heartbeat.
        /// [S39] Edge detector for "the anti-windup clamp is firing and this
        /// controller has lost authority".  The predicate is on the
        /// INTEGRATOR rather than on current_mult, because pid_min_mult is
        /// unreachable on the shipped config and an output-clamp predicate
        /// would fire never on the one controller that has been railed for
        /// 40 hours.  See cpp/include/xop/strategy/pid_rail_latch.hpp.
        xop::strategy::PidRailLatch rail;
    };
    std::unordered_map<std::string, SpreadPidState> spread_pid_state_;

    // -- PID adaptive competitiveness-threshold controller (per-pair) -----
    // Companion to spread_pid_state_.  Adjusts the integer score required
    // by the Step 8 competitiveness gate based on observed fill rate.
    // See cpp/include/xop/strategy/competitiveness_pid.hpp.
    //
    // Per-pair entries are lazily created on first observe in Step 5.
    // The pid_fills_this_block_ counter is incremented on each confirmed
    // fill (Step 2) and reset by observe_block() at end of heartbeat.
    std::unordered_map<std::string, xop::strategy::CompetitivenessPid>
        comp_pid_state_;
    std::unordered_map<std::string, int> comp_pid_fills_this_block_;

    // -- [T4-11] Offer reconciliation tracking -----------------------------
    // Block height of the last full reconciliation run.  Compared against
    // current_block to decide when to trigger the next reconciliation.
    BlockHeight last_reconciliation_block_{0};
    // [ORPHAN-SWEEP 2026-12-16] When Step 8 looks for live wallet offers the
    // engine lost (orphan_sweep.hpp), and the create NO ANSWER count it last
    // scheduled follow-ups for.
    execution::OrphanSweepSchedule orphan_sweep_schedule_;
    std::uint64_t orphan_sweep_seen_no_answers_{0};
    // Adopted offers whose offer_log row is still owed (persist_swept_offers).
    std::set<std::string> swept_unpersisted_;
    asio::awaitable<void> persist_swept_offers(BlockHeight block_height);

    // -- Stuck transaction pruning cooldown ----------------------------------
    // Block height of the last stuck-transaction prune attempt.  Limits
    // pruning to once every kStuckTxPruneInterval blocks to avoid
    // hammering the wallet RPC every heartbeat.
    BlockHeight last_stuck_tx_prune_block_{0};
    static constexpr uint32_t kStuckTxPruneInterval{20};  // ~17 min
    // [DEAD-ROW 2026-12-16] After a prune of a wallet that HELD (stuck rows
    // beside a fresh one), try THAT wallet again this many blocks later,
    // with or without pending change, rather than a full shared
    // kStuckTxPruneInterval: the delete needs a moment with nothing in
    // flight, and at 20-block spacing the live wallet never met one in five
    // days. Must stay below kStuckTxPruneInterval.
    static constexpr uint32_t kStuckTxPruneHeldRetry{2};
    static_assert(kStuckTxPruneHeldRetry < kStuckTxPruneInterval);
    // [DEAD-ROW] Per wallet: the block its held prune is retried at.
    std::map<std::int64_t, BlockHeight> prune_held_retry_at_;
    void note_prune_held(std::int64_t wid, BlockHeight block_height);
    [[nodiscard]] bool prune_held_retry_due(std::int64_t wid,
                                            BlockHeight  block_height) const;

    // Per wallet id, the number of consecutive heartbeat blocks (Step 8s) in
    // which that wallet showed pending_change > 0.  After
    // kForceDeletePendingBlocks of them, call delete_unconfirmed_transactions
    // on THAT wallet -- fresh rows or not, once one of its rows has been
    // unconfirmed for kForceDeleteMinRowAgeSeconds -- rather than relying on
    // the transaction-scanning heuristic.  [STUCK-TX-COUNT 2026-11-02]
    // Counted once per Step 8 per wallet, and a wallet seen clear (by a
    // pair's gate, the empty-ladder liveness refresh or the coin pool)
    // starts over.
    std::map<std::int64_t, std::uint32_t> pending_streak_by_wallet_;
    static constexpr uint32_t kForceDeletePendingBlocks{12};  // ~10 min
    // [review #214 r3] ...and a row unconfirmed this long (stuck_tx_verdict.hpp).
    static constexpr std::int64_t kForceDeleteMinRowAgeSeconds{600};
    /// Such rows on @p wallet_id; nullopt when unread.
    asio::awaitable<std::optional<int>>
        count_rows_past_force_delete_window(std::int64_t wallet_id);

    // [WARP-LOST-SEND 2026-10-25] Which wallets the GUI's warp jobs have a
    // Chia send in flight on, read from warp_jobs.db once per heartbeat
    // (execution/warp_send_guard.hpp).  Those wallets' pending_change IS
    // the warp send, so it must not count toward the force-delete, and
    // neither the periodic prune nor the force-delete may clear their
    // unconfirmed transactions: on 2026-10-24 the force-delete took a
    // claim's funding send with it (job 4) and the job stalled for two
    // hours on a coin that could never appear.  An unreadable database
    // protects every wallet (fail closed).
    execution::WarpSendGuard warp_send_guard_{};
    BlockHeight warp_send_guard_block_{0};
    bool        warp_send_guard_read_{false};
    /// [review] warp.enabled with no warp_jobs.db fails closed (the GUI may
    /// be writing a file this process cannot see), but a HEADLESS engine --
    /// no GUI, so no file ever -- must not lose its stuck-transaction
    /// cleanup for good: after this many heartbeats of a missing file the
    /// absence is read as "no warp", with one warning naming the way out.
    static constexpr std::uint32_t kWarpDbMissingGraceHeartbeats = 60;
    std::uint32_t warp_db_missing_heartbeats_{0};
    bool          warp_db_missing_warned_{false};
    void refresh_warp_send_guard(BlockHeight block_height, bool fresh = false);
    /// @p fresh re-reads warp_jobs.db instead of using this heartbeat's
    /// cached read: the GUI may have reserved a send since (it writes the
    /// marker BEFORE its wallet RPC), so every destructive RPC asks again
    /// immediately before it runs.
    bool wallet_holds_warp_send(std::int64_t wallet_id,
                                BlockHeight block_height, bool fresh = false);
    /// [review] Every warp jobs database the accounting scans read: the
    /// configured one, then each store the GUI names beside the guard's
    /// database (<warp_jobs_db>.retained: work kept across a config switch,
    /// finishing there) -- a completion is booked from no other file.
    std::vector<std::string> warp_store_paths() const;

    // -- Wallet unsync auto-recovery [WALLET-RESTART-LIVELOCK 2026-09-22] --
    // Step 8 restarts the wallet service only when
    // execution::observe_wallet_sync() says so: never inside the syncing
    // budget while the wallet reports a sync, and each restart doubles the
    // next attempt's budget.  It replaces a 20-heartbeat counter that
    // restarted a SYNCING wallet every 6-10 minutes -- a livelock, because a
    // Chia long sync records its progress only when it completes and a
    // restart rolls the wallet back 256 blocks.
    execution::WalletSyncWatch wallet_sync_watch_{};

    // [review round 6] A wallet start owed after a restart whose start command
    // failed.  [review round 7] Retried from poll_loop_coro on every poll,
    // before any wallet or height call: a stopped wallet answers no sync
    // check, and in wallet-only mode no height either, so a heartbeat would
    // never come.  Settled when a start works or the wallet answers -- Step 8's
    // sync check, the circuit probe, or [review round 10] any call since the
    // start was owed -- which counts the restart a stop that worked began.
    execution::WalletStartDebt wallet_start_debt_{};
    // [review round 10] The wallet client's answered-call count when the start
    // was owed.  Any answer since proves the wallet running, and the poll loop
    // settles the debt before sending another start.
    std::uint64_t wallet_start_owed_answered_{0};

    bool wallet_synced_{false};
    bool wallet_syncing_{false};
    // [S33 2026-09-05] The node_connected_/node_synced_/node_syncing_ triplet
    // that used to live here was declared but never assigned anywhere in the
    // tree, so the metrics exporters published a hard syncing=false.  The
    // node's own sync state now comes from
    // rpc::ChiaFullNodeRPC::last_sync_state(), which caches the `sync` object
    // of the blockchain-state response get_block_height() already fetches.
    // The wallet_* pair above IS written (step_manage_offers) and stays.

    // -- [T4-04] Cached wallet balances for spendable-reserve gating ------
    // Populated from wallet RPC each heartbeat; keyed by wallet label.
    struct WalletBalanceEntry {
        Mojo spendable{0};
        Mojo confirmed{0};
        Mojo pending_change{0};
        // Block at which this snapshot was taken.  Step 8 (the only writer)
        // is skipped during GUI pause, flash-crash, XCH-recovery and
        // wallet-circuit-open, while Step 2 keeps processing fills -- so a
        // consumer must check freshness or it may reconcile against a
        // pre-fill balance and undo the fill (PNL-BASIS-PERSIST 2026-07-30).
        BlockHeight as_of_block{0};
        // [WAITGROW 2026-11-01] When the wallet answered (wall clock).  An
        // offer State records after this is not yet out of `spendable`, so
        // Step 7's lockable amount must not count it a second time as an
        // offer.  Default (epoch) when a writer did not stamp it.
        Timestamp as_of_ts{};
        // [S19 review round 28] True only when the RPC response actually
        // carried confirmed_wallet_balance AND pending_change.  Writers
        // default missing fields to zero for the spendable-gating
        // consumers, but a defaulted zero must never read as settled
        // wallet truth: the bridge scan requires this bit before
        // reconciling inventory/State, or a malformed response would
        // fold a real balance to nothing and let the invariant adjust
        // the recorded ledger balance away.
        bool fields_validated{false};
    };
    std::unordered_map<std::string, WalletBalanceEntry> cached_wallet_balances_;

    // [STARTUP-BALANCES 2026-11-08]
    //   What:   the startup seed's wallet reads, from a wallet the sync wait
    //           saw synced and only from replies carrying
    //           confirmed_wallet_balance and pending_change; written once.
    //   Reader: Step 4's target-gap valuation alone, for a coin
    //           cached_wallet_balances_ has no validated entry for yet, with
    //           the cache's age limit.  Step 8 fills the cache after Step 4,
    //           so without this the first heartbeat valued its targets with a
    //           coin missing and switched the bid floor off.
    //   Never copied into cached_wallet_balances_: Step 11's reconcile, the
    //           ledger invariant and the bridge scans reconcile the books
    //           against the cache, and a boot read that predates a downtime
    //           fill being processed must never reach them.
    std::unordered_map<std::string, WalletBalanceEntry> startup_wallet_balances_;

    // [SEED-FAIL-CLOSED 2026-09-22] Assets whose State position the startup
    // seed could not read from the wallet, and so took from the last
    // persisted quantity (or from nothing).  Step 8 does not quote a pair that
    // trades one.  Step 8's verification pass reads them every synced
    // heartbeat and clears each one it verifies -- and a heartbeat that
    // verifies anything posts nothing, because Step 6 sized it from the guess.
    // The bridge scan clears its own asset (review round 1).
    std::unordered_set<std::string> state_unverified_assets_;
    // [SEED-FAIL-CLOSED review round 7] Assets verified since boot whose pairs'
    // older offers the unverified-offer drain has not yet taken down, each with
    // the block it was verified at.  A heartbeat that verifies an asset used to
    // return before the drain, and the next one no longer counted the asset as
    // unverified, so offers restored at boot on its pairs were never drained.
    // The drain takes down what was created AT OR before that block [review
    // round 8: a restored offer can carry that very height after a restart
    // within one peak] -- never an offer the pair loop posts afterwards -- and
    // drops the entry once it has.  [review round 13] Until then the pair loop
    // posts nothing on the asset's pairs: an offer the drain could not cancel
    // may still rest.
    std::unordered_map<std::string, BlockHeight> state_verified_undrained_;
    // [TIERMIN 2026-10-29] Offer id -> the block Step 8 first found it
    // resting on a tier a tier-minimum side no longer plans.  Its side posts
    // nothing new while it is live, or while its cancel is unconfirmed for up
    // to kTierMinRetireHoldBlocks after that; dropped once the offer is gone.
    std::unordered_map<std::string, BlockHeight> tier_min_retired_at_;
    // [SEED-FAIL-CLOSED review round 9, #172's review] Assets a booked fill
    // moved.  Step 2 books a fill into State with record_buy/record_sell, and
    // Step 8 sets State to the wallet's balance; a take the wallet already
    // showed at the last Step 8 is counted twice until the next one, and Step
    // 6 sizes ladders from that.  [review round 12] Kept until a validated
    // Step 8 read has reconciled the asset (reconcile_state_position), or
    // [review round 13], for the bridge asset, the bridge scan has set it.
    // Not cleared each heartbeat: one whose Step 8 is skipped, or whose read
    // fails, leaves State double-counted.  Step 9f waits while it holds
    // anything.
    std::unordered_set<std::string> fill_moved_assets_;
    // [review round 12] This heartbeat's posting pause: what fill_moved_assets_
    // held when it began, plus this Step 2's fills.  Step 8 posts nothing on a
    // pair trading one of these -- in the heartbeat that reconciles an asset
    // too, since Step 6 sized its ladders before the read.
    std::unordered_set<std::string> fill_gate_assets_;
    // [SEED-FAIL-CLOSED review round 2] Step 9f's "unverified" line has been
    // logged at WARN for the current episode; later heartbeats log at debug.
    bool drift_unverified_warned_{false};
    // [SEED-FAIL-CLOSED review round 6] Step 8 passed its wallet-sync gate in
    // THIS heartbeat.  Cleared at the top of every heartbeat and set only just
    // below that gate, so it is never an earlier heartbeat's verdict: Step 8
    // does not run while paused, and wallet_synced_ keeps its last value.
    // The bridge scan, which runs every heartbeat after Step 8, clears its
    // asset's unverified mark only while this holds.
    bool step8_sync_gate_passed_{false};

    // -- [PACE 2026-09-13] Pace controller state -----------------------------
    // The only pace state kept between heartbeats is each asset's activation
    // latch and ramp; both reset on restart, which is the conservative
    // direction (re-activation needs share > enter, tightening ramps from 0).
    // Every size is re-derived from the DB, the wallet and the fair value each
    // heartbeat.  remaining/consumed carry this heartbeat's Step 9f budget.
    std::unordered_map<std::string, strategy::pace::AssetMemory> pace_memory_{};
    std::unordered_map<std::string, double>                      pace_remaining_units_{};
    std::unordered_set<std::string>                              pace_assets_consumed_this_cycle_{};
    std::unordered_map<std::string, strategy::pace::PaceStatus>  pace_last_status_{};
    std::unordered_set<std::string>                              pace_band_conflict_logged_{};
    // [PACE round 2] refresh_pace_balances' own per-asset backoff: the block of
    // its last balance RPC for each asset id, whatever the outcome, and the
    // failures in a row it has seen there (for the rate-limited warning).
    std::unordered_map<std::string, BlockHeight>                 pace_refresh_attempted_at_{};
    std::unordered_map<std::string, std::uint32_t>               pace_refresh_failures_{};
    // [TARGET-GAP 2026-10-26] Why Step 4's target-gap bid floor was last off
    // ("" while it is on), so the on/off line is logged once per change;
    // empty until Step 4 first values the portfolio with the switch on.
    std::optional<std::string>                                   target_gap_last_reason_{};

    // -- [PNL-BASIS-PERSIST 2026-07-30] One-shot wallet reconcile ---------
    // After restart the restored inventory quantities can drift from the
    // wallet (deposits/withdrawals while the engine was down; fills settled
    // during downtime are replayed via restored pending offers instead).
    // Once cached_wallet_balances_ and market mids are warm, tracked
    // quantities are reconciled to wallet truth exactly once per process:
    // decreases draw cost down proportionally, increases are added at the
    // current mid (mark-at-receipt).  Gated on an empty confirmation buffer
    // plus a grace period so downtime fills replay through the normal path
    // first (otherwise the wallet delta would be double-applied).
    //
    // Tracked PER ASSET, not as a single flag: an asset can be skipped on a
    // given heartbeat (coins in flight, stale balance, no market mark), and
    // a single flag would burn the one-shot for every other asset too.  A
    // market maker reposting a ladder each block leaves XCH with
    // pending_change != 0 most of the time, so the single-flag version
    // almost never reconciled XCH -- the asset that needed it most.
    std::unordered_set<std::string> inventory_reconciled_assets_;

    /// First block height observed by step_update_pnl (0 = none yet).
    /// Anchors the wallet-reconcile grace period above.
    BlockHeight pnl_first_block_{0};

    // -- Ledger invariant control state (LEDGER 2026-07-30) ---------------
    // Consecutive same-sign breaches per asset.  A divergence caused by
    // detection latency self-heals on the next observation; a real one does
    // not, so escalation requires persistence rather than a single sample.
    // Recent observations per asset, newest last.  Breaches are scored over
    // this window rather than requiring strict consecutiveness: the
    // tolerance includes live offer exposure, which swings ~100x between
    // heartbeats as the book is re-quoted, so a genuine constant divergence
    // would otherwise keep having a consecutive counter reset by whichever
    // heartbeats happen to carry a large book.
    struct LedgerObservation {
        int  sign{0};             // +1 ledger above wallet, -1 below, 0 clean.
        Mojo divergence{0};
    };
    std::unordered_map<std::string, std::deque<LedgerObservation>>
        ledger_observations_;

    /// True once opening balances have been established this process.
    bool ledger_genesis_done_{false};

    /// Consecutive breaching observations per peg signal, keyed by signal
    /// name.  DEX-vs-CEX basis spikes are transient; a real depeg persists.
    std::unordered_map<std::string, int> peg_breach_;

    // -- Arbitrage leg-pair state machine (ARB-ARMING 2026-07-30) ----------
    //
    // Spreads on this venue swing by an order of magnitude between
    // heartbeats, so a single reading cannot separate a real opportunity
    // from a stale quote -- and stale is the common case (a chosen offer
    // came back status=3, already gone, on 2026-07-30).  Execution is
    // therefore gated on an edge that PERSISTS, with a lower disarm
    // threshold so the state cannot flap at the boundary.
    struct ArbLegState {
        int         consecutive_above{0};  ///< Observations above arm threshold.
        bool        armed{false};
        double      last_net_edge_bps{0.0};
        BlockHeight armed_since_block{0};
    };
    /// Keyed by direction, e.g. "buy@XCH/BYC -> sell@XCH/wUSDC.b".
    std::unordered_map<std::string, ArbLegState> arb_leg_state_;

    /// Update the arm/disarm machine for one leg pair and persist the
    /// observation.  Returns true when execution is permitted right now
    /// (armed AND the execute switch is on).
    bool update_arb_leg_state(const std::string& direction,
                              BlockHeight block_height,
                              Mojo ask_a, Mojo bid_b, double cross_rate,
                              double gross_edge_bps, double net_edge_bps,
                              Mojo ask_size, Mojo bid_size);

    /// Chain height observed during startup reconcile; the anchor for
    /// genesis so downtime fills are not counted twice.
    BlockHeight startup_block_{0};

    /// Per-asset genesis block, cached from the ledger's `opening` legs.
    /// A fill at or below an asset's genesis block is already inside its
    /// opening balance and must not post a leg.
    std::unordered_map<std::string, BlockHeight> ledger_genesis_block_;

    /// Assets that actually have an `opening` leg.  Legs are posted ONLY for
    /// these.  A per-asset wallet RPC timeout at startup (observed on this
    /// deployment 2026-07-26 for the XCH wallet) leaves an asset unopened;
    /// posting its fills anyway would put legs in the ledger with no opening
    /// balance, and the NEXT restart would then open at a wallet balance that
    /// already reflects them -- baking in a permanent divergence equal to the
    /// whole session's flow, carrying the same signature as the phantom-fill
    /// bug this control exists to measure.
    std::unordered_set<std::string> ledger_opened_assets_;

    /// Set when a ledger write FAILED (not merely duplicated).  The ledger
    /// is then known-incomplete, so the invariant control stands down rather
    /// than reporting a divergence it caused itself.
    bool ledger_incomplete_{false};

    /// [review 3997843761] Reward receipts already reported as too old to
    /// value at the live price.
    ///
    /// Without this the warning re-fired every heartbeat: a stale receipt is
    /// neither booked nor removed, and the wallet's newest-200 window keeps
    /// it in view for weeks. Process-local on purpose -- it suppresses a
    /// repeated LOG LINE, not an accounting decision, so a restart
    /// legitimately re-reports whatever it still finds unbooked.
    std::unordered_set<std::string> reward_stale_warned_;
    /// [REWARD-CATCHUP 2026-11-24] Height of the last reward scan that read
    /// past its first page (0: none yet; accounting/reward_ingest.hpp).
    BlockHeight last_reward_deep_scan_block_{0};

    // -- [T4-05] GUI-requested pause via signal file ----------------------
    // The GUI creates / removes a "pause.flag" file next to the database.
    // The engine checks once per heartbeat and transitions between
    // BotStatus::Running and BotStatus::Paused accordingly.
    // Steps 1-6 & 9-13 continue; only Step 8 (offer posting) is skipped.
    std::filesystem::path pause_flag_path_;    ///< Resolved once in constructor.
    bool gui_pause_active_{false};             ///< Cached last-seen state.

    /// Check for the pause flag file and update BotStatus accordingly.
    void check_pause_flag();
};

}  // namespace xop

#endif  // XOP_ENGINE_HPP
