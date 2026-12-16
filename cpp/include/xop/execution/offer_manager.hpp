/**
 * @file offer_manager.hpp
 * @brief Offer lifecycle manager for the XOPTrader CHIA DEX market-making bot.
 *
 * Owns the full lifecycle of on-chain offers: creation from strategy-generated
 * quotes, multi-tier ladder posting, fill detection by polling the wallet RPC,
 * stale-offer cancellation, and graceful shutdown (cancel-all).
 *
 * CHIA Offer Model recap (Section 4 of strategy document):
 *   - A "maker" builds an incomplete, partially-signed spend bundle describing
 *     offered and requested assets.
 *   - The bundle is serialised to bech32m text and broadcast (dexie / Splash).
 *   - A "taker" completes the bundle with complementary coin spends.
 *   - Settlement is atomic (all-or-nothing) in one on-chain block (~52 s).
 *   - Cancellation = spending any referenced coin, invalidating the bundle.
 *
 * Multi-Tier Quoting (Section 11):
 *   Each side (bid/ask) of a pair is split into N independent offers, each at
 *   a wider spread from the mid-price and a larger size.  Tier config comes
 *   from StrategyConfig::tier_spacing_bps / tier_size_pct.
 *
 * Rebalancing Triggers (Section 11):
 *   - Price deviation  > 2% from last rebalance  -> cancel & re-post.
 *   - Inventory skew   > 60%                     -> asymmetric spread.
 *   - Time decay       > 1 hour (69 blocks)      -> refresh all.
 *   - Volume spike     > 3x average              -> tighten spreads.
 *   - Volatility spike > 2x 7-day avg            -> widen 50-100%.
 *
 * Thread safety:
 *   OfferManager is designed to run on a single strand.  Internal state
 *   (pending-offer map) is also synchronised through the shared State object,
 *   which uses its own mutexes.
 *
 * ISO/IEC 27001:2022 -- offer text (bech32) not logged at INFO level.
 * ISO/IEC 5055       -- no raw pointers; RAII via shared_ptr on RPC clients.
 * ISO/IEC 25000      -- clear naming, single-responsibility, documented API.
 */

#ifndef XOP_EXECUTION_OFFER_MANAGER_HPP
#define XOP_EXECUTION_OFFER_MANAGER_HPP

#include <xop/config.hpp>
#include <xop/state.hpp>
#include <xop/types.hpp>
#include <xop/rpc/chia_rpc.hpp>
#include <xop/rpc/dexie_client.hpp>
#include <xop/strategy/base.hpp>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include "xop/execution/coin_lock_ledger.hpp"
#include "xop/execution/offer_expiry.hpp"
#include "xop/execution/offer_min_input_coin.hpp"
#include "xop/execution/take_retry.hpp"
#include "xop/execution/terminal_recheck.hpp"
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xop::execution {

namespace asio = boost::asio;
using json = nlohmann::json;

// [FILL-PROOF] Defined in execution/fill_proof.hpp, which only
// offer_manager.cpp needs: every file that includes this header, engine.cpp
// among them, would otherwise recompile whenever the proof's rules change.
// The enum's opaque declaration names its underlying type, so it is complete
// here; value-initialized it is FillProof::Unknown (0).
struct FillProofResult;
enum class FillProof : std::uint8_t;

// TierQuote and RebalanceReason are defined in <xop/types.hpp> (unified).
// The execution layer uses xop::TierQuote and xop::RebalanceReason directly.
using xop::TierQuote;
using xop::RebalanceReason;

/// Convenience predicate: returns true if at least one rebalance flag is set.
inline bool any_trigger(RebalanceReason r) noexcept {
    return static_cast<std::uint8_t>(r) != 0;
}

// ---------------------------------------------------------------------------
// TierStaleness -- per-tier classification for selective refresh
// ---------------------------------------------------------------------------

/// [T5-01] Classification of an existing pending offer relative to the
/// current optimal ladder.  Used by selective_cancel() to decide which
/// offers to refresh and which to keep.
///
/// Scholarly basis:
///   - Gao, X. & Wang, Y. (2020).  "Optimal market making in the presence
///     of latency."  The optimal cancel decision depends on the price
///     deviation of the stale quote relative to the new optimal.
///   - Aït-Sahalia, Y. & Saglam, M. (2017).  "High frequency market
///     making."  Endogenous cancellation threshold derived from adverse
///     selection risk.
enum class TierStaleness : std::uint8_t {
    Fresh   = 0,  ///< Deviation is favorable or within threshold -- keep live.
    Stale   = 1,  ///< Adverse deviation > threshold -- cancel & replace.
    Expired = 2,  ///< Age exceeds TTL -- must cancel regardless of price.
};

/// Result of classifying a single pending offer against the optimal ladder.
struct TierClassification {
    std::string     offer_id;        ///< The pending offer's trade ID.
    TierStaleness   staleness;       ///< Fresh / Stale / Expired.
    double          price_deviation; ///< Absolute fractional price deviation.
    bool            adverse{false};  ///< True when the move hurts us (bid too high / ask too low).
    bool            crossed{false};  ///< True when the offer crossed the mid-price.
    std::uint8_t    tier_index;      ///< Tier index of this offer.
    Side            side;            ///< Bid or Ask.
    /// [S72] Stale because a fill at the resting price would earn less than
    /// the resting floor (price_cancel_mode: margin), with the two numbers
    /// the cancel reason records.  False for every other cause.
    bool            margin_breach{false};
    double          edge_bps{0.0};          ///< edge vs Step 7's centre, bps.
    double          required_edge_bps{0.0}; ///< Step 7 floor x edge_retain.
};

// ---------------------------------------------------------------------------
// RebalanceSnapshot -- context captured at the moment of last rebalance,
//                      used to evaluate whether a new rebalance is needed.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// OrphanDisposition -- decision outcome for a wallet offer found during
//                      startup that the engine does not currently track.
//
// Scholarly basis:
//   Guéant, Lehalle & Fernandez-Tapia (2013): cost-aware cancellation.
//   Gao & Wang (2020): zero-offer gap is the primary adverse selection cost.
//   Aït-Sahalia & Saglam (2017): stale-quote risk = f(deviation, lifetime).
// ---------------------------------------------------------------------------
enum class OrphanDisposition : std::uint8_t {
    Adopt      = 0,  ///< Price acceptable, re-track as a PendingOffer.
    AdoptStale = 1,  ///< Mildly mispriced but cheaper to keep than cancel.
                     ///< Re-track and flag for early refresh next heartbeat.
    Cancel     = 2,  ///< Dangerously mispriced or too old — cancel on-chain.
    Unknown    = 3,  ///< Could not parse offer details — cancel defensively.
};

/// Human-readable label for logging.
inline const char* to_string(OrphanDisposition d) noexcept {
    switch (d) {
        case OrphanDisposition::Adopt:      return "Adopt";
        case OrphanDisposition::AdoptStale: return "AdoptStale";
        case OrphanDisposition::Cancel:     return "Cancel";
        case OrphanDisposition::Unknown:    return "Unknown";
    }
    return "?";
}

/// Full evaluation result for a single orphaned wallet offer.
struct OrphanEvaluation {
    std::string        trade_id;
    OrphanDisposition  disposition{OrphanDisposition::Unknown};
    std::string        pair_name;           ///< Resolved pair, "" if unknown.
    Side               side{Side::Bid};
    Mojo               price{0};            ///< Implied price from summary.
    Mojo               size{0};             ///< Offered quantity.
    /// [UNIQUE-REQUEST] What the offer asks to be paid, as its summary gives
    /// it; "" and 0 when the summary does not name it.
    std::string        requested_asset;
    Mojo               requested_mojos{0};
    double             price_deviation{0};  ///< Fractional deviation from mid.
    bool               adverse{false};      ///< True if deviation hurts us.
    bool               inventory_helper{false}; ///< Helps reduce imbalance.
    Mojo               expected_loss{0};    ///< Estimated adverse selection cost.
    Mojo               cancel_cost{0};      ///< Fee + opportunity cost.
    std::string        reason;              ///< Human-readable explanation.
};

// ---------------------------------------------------------------------------
// SettledFill -- settled (executed) amounts extracted from a CONFIRMED
//                wallet trade record, converted to the engine's
//                base-mojos size + pseudo-price convention.
// ---------------------------------------------------------------------------
struct SettledFill {
    Mojo size{0};   ///< Settled base-asset amount (raw base mojos).
    Mojo price{0};  ///< Settled pseudo-price: quote_units_per_base * 1e12.
};

struct RebalanceSnapshot {
    Mojo        mid_price{0};                  ///< Mid-price at last rebalance.
    BlockHeight block_height{0};               ///< Block height at last rebalance.
    double      volume_avg{0.0};               ///< Rolling average volume.
    double      volatility_7d{0.0};            ///< 7-day average volatility.
    std::chrono::steady_clock::time_point ts;  ///< Wall-clock time.
};

// ---------------------------------------------------------------------------
// OfferManager
// ---------------------------------------------------------------------------

/**
 * @brief Manages the full lifecycle of CHIA DEX offers for market making.
 *
 * Responsibilities:
 *   1. Convert strategy QuoteResults into multi-tier offer ladders.
 *   2. Create on-chain offers via the wallet RPC (create_offer_for_ids).
 *   3. Extract bech32m offer text and submit to dexie for aggregation.
 *   4. Track every outstanding offer as a PendingOffer in shared State.
 *   5. Detect fills by polling get_all_offers() and comparing status.
 *   6. Cancel stale offers (block-based TTL) or all offers on shutdown.
 *   7. Evaluate rebalancing triggers and return them to the engine.
 */
// TerminalRecheck, the verdict recheck_terminal() returns, is defined in
// execution/terminal_recheck.hpp [review 2026-09-13, round 2].

class OfferManager {
public:
    /**
     * @brief Construct an OfferManager.
     *
     * @param ioc           Boost.Asio io_context (accepted for API stability;
     *                      not stored — async work runs on the caller's strand).
     * @param wallet        Shared pointer to an open ChiaWalletRPC client.
     * @param dexie_client  Shared pointer to an open DexieClient for offer
     *                      aggregation.  May be nullptr if Dexie submission
     *                      is not desired (offers remain valid on-chain only).
     * @param state         Shared pointer to the global mutable state.
     * @param config        Application configuration (strategy + risk params).
     */
    OfferManager(asio::io_context&                         ioc,
                 std::shared_ptr<rpc::ChiaWalletRPC>       wallet,
                 std::shared_ptr<rpc::DexieClient>         dexie_client,
                 std::shared_ptr<State>                    state,
                 const AppConfig&                          config);

    /// [LIVECFG] The constructor's refusals (tier array lengths, offer
    /// expiry against the hard TTL), as a check a reload can run BEFORE it
    /// changes anything. Throws std::invalid_argument.
    static void validate_config(const AppConfig& config);

    /// [LIVECFG] Adopt a saved config on a running engine: the strategy and
    /// risk sections, Dexie reward claiming and every pair's settings. The
    /// Dexie endpoint is restart-only (config_live_apply.hpp) and is kept.
    /// A changed strategy.offer_fee_mojos becomes the current fee; the fee
    /// controller, when on, overrides it again through set_dynamic_fee().
    /// Throws -- and changes nothing -- when validate_config() would.
    void reconfigure(const AppConfig& config);

    ~OfferManager() = default;

    // Non-copyable, non-movable -- owned by the engine via unique_ptr.
    OfferManager(const OfferManager&)            = delete;
    OfferManager& operator=(const OfferManager&) = delete;
    OfferManager(OfferManager&&)                 = delete;
    OfferManager& operator=(OfferManager&&)      = delete;

    // -- Offer creation (multi-tier) ----------------------------------------

    /**
     * @brief Build and post a full multi-tier bid+ask offer ladder.
     *
     * For each enabled tier (from config.strategy.tier_spacing_bps):
     *   1. Compute the bid and ask prices using the strategy's QuoteResult
     *      and the tier's basis-point offset.
     *   2. Compute the size from the tier's capital percentage.
     *   3. Build the offer_dict (wallet_id -> mojo amount, negative = we
     *      offer, positive = we request).
     *   4. Call wallet.create_offer() to produce the spend bundle.
     *   5. Extract the bech32m offer text from the response.
     *   6. Submit the offer text to dexie for cross-platform aggregation.
     *   7. Track the offer as a PendingOffer in shared State.
     *
     * @param pair           Pair configuration (base/quote asset IDs).
     * @param quotes         Multi-tier quote set from the strategy engine.
     *                       Length must equal config.strategy.num_tiers.
     * @param block_height   Current block height (stamped on PendingOffers).
     * @return Number of offers successfully created (bid + ask).
     */
    asio::awaitable<int> post_quotes(
        const PairConfig&           pair,
        const std::vector<TierQuote>& quotes,
        BlockHeight                 block_height,
        double                      fee_reserve_override = 0.0);

    // -- Fill detection -----------------------------------------------------

    /**
     * @brief Poll the wallet for settled offers and return newly detected fills.
     *
     * Queries get_offer per tracked offer, compares each returned trade
     * record against the internal pending-offer map.  An offer whose
     * status transitions to CONFIRMED (status == 4 in the Chia wallet) is
     * treated as filled:
     *   - A Fill event is constructed.
     *   - The PendingOffer is removed from State.
     *   - Position accounting is updated (record_buy for bids, record_sell
     *     for asks) via the shared State object.
     *
     * [WALLET-LOAD 2026-08-04] Per-offer polling is throttled to protect
     * the wallet daemon (execution/wallet_poll_throttle.hpp):
     *   - offers younger than detect_fills_min_age_blocks are skipped (a
     *     just-posted offer cannot have settled);
     *   - offers still PENDING_ACCEPT after detect_fills_backoff_polls
     *     consecutive polls are polled every
     *     detect_fills_backoff_interval-th heartbeat, resetting to
     *     every-heartbeat the moment the book mid comes within 2x the
     *     offer's post-time distance-from-mid, or when a cancel is
     *     pending on it.
     * A fill surfacing during a skipped heartbeat is DELAYED, never lost:
     * CONFIRMED offers stay tracked until processed (cae2bfd) and the
     * completeness sweep catches stragglers.
     *
     * @param current_block  Latest known block height (for the age gate;
     *                       0 = unknown, gate disabled).
     * @return Vector of Fill events detected in this poll cycle.
     */
    asio::awaitable<std::vector<Fill>> detect_fills(
        BlockHeight current_block = 0);

    /// [S25 2026-08-24] Offers observed TERMINAL (cancelled or failed) by
    /// the most recent detect_fills() call, in wallet trade-id form.
    ///
    /// detect_fills already discovers these -- it must, to stop tracking
    /// them -- but it only RETURNS fills, so the discovery died in memory.
    /// OfferManager has no database handle by design, and the engine is
    /// what persists offer outcomes (it writes "filled" from the returned
    /// fills), so the terminal set is surfaced the same way rather than
    /// reaching for a db_ here.
    ///
    /// Cleared at the start of every detect_fills(), so it describes that
    /// call only.  Without this the offer_log row stayed 'pending'
    /// forever: 48 rows had accumulated by 2026-08-24, the oldest 17 days
    /// old, each re-detected and re-discarded on every process start.
    [[nodiscard]] const std::vector<std::string>& last_terminal_offers() const noexcept {
        return last_terminal_offers_;
    }

    /// [FILL-PROOF 2026-09-23] An offer the wallet reported CONFIRMED that
    /// the chain proved was never taken (execution/fill_proof.hpp), its
    /// earliest spend at confirmation depth.  Either a maker coin is unspent
    /// while another was spent elsewhere, or every maker coin was spent in one
    /// block that holds no settlement coin for it (a cancel or a stray spend).
    struct DeadOffer {
        std::string   offer_id{};
        std::string   pair_name{};
        std::uint64_t spent_height{0};   ///< the earliest spend of a maker coin
        std::size_t   coins{0};          ///< maker coins examined
        std::size_t   unspent{0};        ///< of them, still unspent
        bool          spent_together{false};  ///< all spent in one block, not by a take
        /// [review #172] What the wallet reported: CONFIRMED, or
        /// PENDING_CANCEL under a cancel that may never land.
        std::string   wallet_status{"CONFIRMED"};
    };

    /// [FILL-PROOF] Offers the most recent detect_fills() proved dead.  It
    /// booked nothing for them and stopped tracking them; the engine records
    /// each outcome.  Same contract as last_terminal_offers(): cleared at the
    /// start of every detect_fills(), so it describes that call only.
    [[nodiscard]] const std::vector<DeadOffer>& last_dead_offers() const noexcept {
        return last_dead_offers_;
    }

    /// [FILL-PROOF] The full node the fill proof asks, and whether the engine
    /// trusts it right now -- the S14 escalation's rule: a node, and not
    /// wallet_only_mode_.  When it does not, the proof asks the wallet, which
    /// refuses until it is synced.  Unset: the wallet is always asked.
    void set_fill_proof_node(std::shared_ptr<rpc::ChiaFullNodeRPC> node,
                             std::function<bool()>                node_trusted);

    /// [S25 2026-08-24] Re-query the wallet about an offer previously
    /// observed terminal, so a deferred "cancelled" write can be checked
    /// rather than merely delayed.
    ///
    /// detect_fills() calls remove_offer() the moment it sees a terminal
    /// status, so the offer leaves State and is never polled again --
    /// which means waiting out a confirmation depth proves nothing on its
    /// own.  This asks the wallet again at maturity.
    ///
    /// Every non-terminal answer re-adopts the offer into State, because
    /// declining to write the cancellation is only half an answer: the
    /// offer has left State, reconcile_offers() adopts untracked records
    /// only when they are PENDING_ACCEPT, and it does not run at all when
    /// reconciliation is disabled or Step 8 is gated.  Without re-adoption
    /// a PENDING_CONFIRM or PENDING_CANCEL offer would go unmanaged and a
    /// later fill would be missed.
    ///
    /// CONFIRMED is still reported separately, because there re-adoption
    /// is what makes a FILL recordable at all -- detect_fills() only
    /// inspects offers still in State -- and it goes through the normal
    /// path with settled amounts and fee capture intact.
    ///
    /// @param trade_id       Wallet trade id to re-query.
    /// @param current_block  Height used when re-adopting a CONFIRMED
    ///                       offer into State.
    /// @param wallet_cancelled_out  [review #163] When not null, set to true
    ///                       iff the verdict is StillTerminal AND the wallet's
    ///                       status is CANCELLED.  StillTerminal also covers
    ///                       FAILED, which is no evidence that a cancel spend
    ///                       confirmed; the fee controller needs to tell them
    ///                       apart and nothing else does.  Must outlive the
    ///                       await (a local of the awaiting coroutine does).
    asio::awaitable<TerminalRecheck>
    recheck_terminal(const std::string& trade_id, BlockHeight current_block,
                     bool* wallet_cancelled_out = nullptr);

    // -- Cancellation -------------------------------------------------------

    /**
     * @brief Cancel offers for a pair that have exceeded their TTL in blocks.
     *
     * Iterates pending offers matching @p pair_name.  Any offer whose
     * created_at_block + ttl_blocks <= current_block is cancelled via the
     * wallet RPC (secure cancellation -- spends the locked coin on-chain).
     *
     * @param pair_name      Trading pair name (e.g. "XCH/wUSDC").
     * @param current_block  Latest known block height.
     * @param ttl_blocks     Maximum offer age in blocks before cancellation.
     * @param spare_expiring [S70] When true, an offer that is left to its
     *                       on-chain expiry under ttl_cancel_mode: expire
     *                       (execution::age_limit_cancel_applies) is skipped.
     *                       Only Step 8's stuck pass sets it -- that pass
     *                       exists to retry the hard-TTL cancel, which such
     *                       an offer never had.  The stopped-engine sweep
     *                       leaves it false: a stopped book is aged out at
     *                       the soft TTL whatever the mode.
     * @return Offer IDs that were successfully cancelled.
     */
    asio::awaitable<std::vector<std::string>> cancel_stale(
        const std::string& pair_name,
        BlockHeight        current_block,
        BlockHeight        ttl_blocks,
        bool               spare_expiring = false);

    /**
     * @brief [S70 2026-09-20] Retire resting offers whose on-chain expiry
     *        has passed, with a FREE local cancel.
     *
     * No-op unless strategy.ttl_cancel_mode is `expire`.  For each tracked,
     * not-cancel-pending offer whose verified max_time the host clock says
     * has passed (a pre-filter only), it censuses the wallet's full-node
     * peers, reads the chain clock ONCE (get_height_info ->
     * get_timestamp_for_height) only if every one of them is on this host,
     * censuses them again, and discards the clock unless that still holds
     * (execution::chain_clock_trust -- the clock is a peer's unvalidated
     * assertion, not a local fact).  Then, for each such offer, it re-reads
     * the trade record and applies execution::decide_expired_retire.
     * Only RetireLocal sends cancel_offer(fee 0, secure=false) -- the single
     * place outside emergency_cancel's last resort that may, and the reason
     * it may is in execution/offer_expiry.hpp.  The offer is then marked
     * cancel_pending and stays in State: only the wallet's CANCELLED verdict,
     * seen by detect_fills, completes its offer_log row.
     *
     * @param current_block  Height, for logging.
     * @return Offer IDs whose local cancel the wallet accepted; the caller
     *         records each through mark_offer_cancel_submitted.
     *
     * [REVIVE2 2026-10-22] Honours set_retire_pair_filter().
     */
    asio::awaitable<std::vector<std::string>> retire_expired_offers(
        BlockHeight current_block);

    /// [REVIVE2 2026-10-22] Restrict retire_expired_offers() to offers on
    /// `only_pairs` (Step 8's revive-only run under the flash-crash guard);
    /// nullptr = every pair. The set must outlive the retire call; the
    /// engine sets it immediately before and clears it immediately after.
    void set_retire_pair_filter(
        const std::unordered_set<std::string>* only_pairs) noexcept
    {
        retire_only_pairs_ = only_pairs;
    }

    /**
     * @brief [S46 2026-09-02] The outcome of a cancel sweep, in enough
     *        detail for the caller to decide what to do next.
     *
     * The old signature was `vector<string>` of SUCCESSES only, and that was
     * the structural blocker behind the 2026-09-02 incident: at the call site
     * the engine knew "0 of 7" and nothing else -- not WHICH three failed and
     * not WHETHER the failure was a transient sync refusal, an empty wallet,
     * or a dead socket. A retry policy has to decide on the failure class and
     * has to re-attempt only the remainder, so both had to become visible.
     *
     * `last_error` is the verbatim RPC text, kept verbatim so
     * execution::classify_take_failure() can be applied to it by the caller.
     * It is deliberately NOT pre-classified here: one classifier, one place.
     */
    struct CancelOutcome {
        /// Offers the wallet accepted a cancel for. On the bulk path this is
        /// every id -- see `bulk_submitted`, which qualifies what that means
        /// -- except one the fill proof holds and [review #171 round 16] one
        /// State already marks cancel_pending.  Each of those is read again
        /// after the sweep, and is here only if the per-offer path then
        /// cancels it.
        std::vector<std::string> cancelled;
        /// Offers we still believe are LIVE. These are what a retry re-attempts.
        std::vector<std::string> failed;
        /// Offers skipped because a cancel spend is ALREADY in flight for
        /// them (State::cancel_pending). Neither cancelled by this call nor
        /// retryable: charging a second secure cancel pays a second fee for
        /// one spend, which is the hazard recheck_terminal's kPendingCancel
        /// branch already names in full. Reported as its own bucket rather
        /// than `continue`d into silence -- an id that vanishes from every
        /// list is exactly the fail-open shape this file keeps producing.
        std::vector<std::string> already_pending;
        /// [FILL-PROOF, review #171 round 11] Offers the fill proof held that
        /// the wallet reported CANCELLED or FAILED when read again after an
        /// accepted sweep -- [round 16] or that State had cancel_pending.
        /// [round 18] A CANCELLED one only once the chain shows it dead or
        /// taken: one it shows Live, or cannot prove, is in `failed`. Nothing was sent for them and nothing is left to
        /// send: not a cancel this call submitted, so not `cancelled`, whose
        /// ids the callers persist as submitted with their own cause; and not
        /// live, so not `failed`. detect_fills reads the terminal status (and
        /// first proves a held CANCELLED one on-chain, since a cancel of
        /// another offer can overwrite a real take). Reported here rather than
        /// dropped from every list.
        std::vector<std::string> closed;
        /// Verbatim text of the last failure. Empty when nothing failed.
        std::string              last_error;
        /// The MOST RETRYABLE class across every failure in this call, folded
        /// with execution::more_retryable().
        ///
        /// [review] `last_error` alone is not enough to decide a retry, and
        /// using it that way was a real defect: with six offers refused for
        /// "not synced" and a seventh short of XCH, the seventh's text won by
        /// being written last, the whole batch classified as Funding, and the
        /// ladder was abandoned after one attempt for six offers whose only
        /// problem was the flap. `last_error` remains the operator-facing
        /// string; THIS is what the policy reads.
        execution::TakeFailureClass worst_class{
            execution::TakeFailureClass::Other};
        /// True when the wall-clock deadline stopped the loop with ids still
        /// untried. Those ids are in `failed` -- never dropped.
        bool                     deadline_hit{false};
        /// True when `cancelled` was populated by the wallet-wide bulk
        /// endpoint accepting one RPC, rather than by per-offer confirmation.
        /// A secure cancel SUBMITS spends; the book is not empty until they
        /// confirm. The shutdown path and the S31 fallback disagreed about
        /// this for a long time; the flag is here so a caller cannot read
        /// bulk acceptance as proof without saying that it is doing so.
        bool                     bulk_submitted{false};
        /// [S33 2026-09-12] True when the WALLET-WIDE sweep was REFUSED and
        /// no id in `failed` represents that refusal.
        ///
        /// ALSO set when the sweep is refused with a NON-EMPTY local book --
        /// fold_refused_sweep() sets it unconditionally, so this flag with a
        /// NON-EMPTY `failed` is reachable and must NOT be read as "no ids
        /// are known".  The EMPTY-local-book case is what this flag's whole
        /// change exists for -- a previous instance's offers resting in the
        /// wallet, tracked by nobody, which is exactly what cancel_all:true
        /// is sent to clear. The bulk endpoint takes no offer id, so there is
        /// nothing to put in `failed`, and an empty `failed` read as success
        /// everywhere downstream. See CancelAttemptOutcome::sweep_refused.
        bool                     sweep_refused{false};
        /// [review 2026-09-13, round 2] True when the wallet-wide sweep FAILED
        /// AFTER IT MAY HAVE REACHED THE WALLET -- a timeout, an empty or
        /// broken reply, an HTTP 5xx (rpc::cancel_possibly_submitted) -- so the
        /// wallet may have run it, may still be running it, or may never have
        /// received it.
        ///
        /// cancel_all then sends NOTHING more: every tracked id is in
        /// `failed`, and no per-offer cancel goes out, because in chia 2.7.4 a
        /// per-offer cancel queued behind a sweep that is still running builds
        /// a second, conflicting spend of an offer the sweep already
        /// cancelled.  The caller waits at least one request timeout and
        /// re-checks each offer (execution::partition_rechecked_offer) before
        /// it cancels any.
        ///
        /// HOW IT DIFFERS FROM sweep_refused.  A refusal is an ANSWER: the
        /// sweep did not run, and sending it again at once is safe.  This is
        /// the absence of one, and sending again at once is the duplicate.
        /// Both leave the untracked wallet book unproven, and neither is ever
        /// all_cancelled(): with an EMPTY local book this flag is the only
        /// field that says anything went wrong.  cancel_all never sets both.
        bool                     bulk_possibly_submitted{false};

        [[nodiscard]] bool all_cancelled() const noexcept
        {
            // [S33 2026-09-12] A refused wallet-wide sweep is NOT "all
            // cancelled" merely because it named no ids to fail.
            // [review 2026-09-13, round 2] Nor is one that got no answer.
            return failed.empty() && !sweep_refused && !bulk_possibly_submitted;
        }
    };

    /// [S33 2026-09-12] Fold a REFUSED wallet-wide sweep into the outcome
    /// the per-offer fallback produced.
    ///
    /// THE DEFECT THIS EXISTS TO MAKE UNWRITABLE.  cancel_ids() builds a
    /// FRESH CancelOutcome, so cancel_all's `out = co_await cancel_ids(...)`
    /// ASSIGNED OVER the sweep_refused this call had already established.
    /// Wallet-wide sweep REFUSED + tracked offers present + the per-id
    /// fallback succeeding then produced `failed` empty and sweep_refused
    /// false; CancelLadder::record() took its Done branch, clean() returned
    /// true, and shutdown logged "All outstanding offers cancelled" after a
    /// sweep the wallet had REFUSED.  The same fail-open as the empty-book
    /// arm, one branch over.
    ///
    /// The fallback is therefore ROUTED through here instead of assigned.
    /// There is no parameter to forget: this function is reachable only from
    /// the refused-sweep branch and cannot be asked NOT to set the flag.
    ///
    /// It also carries the sweep's refusal text when the per-id loop produced
    /// none of its own.  That widens [S46], which additionally required a
    /// non-empty `failed`: a refused sweep whose fallback fully succeeded is
    /// exactly the case where the refusal is the ONLY thing that went wrong,
    /// and it reached the operator with last_error empty.
    [[nodiscard]] static CancelOutcome fold_refused_sweep(
        CancelOutcome fallback, const std::string& bulk_err)
    {
        fallback.sweep_refused = true;
        if (fallback.last_error.empty()) {
            fallback.last_error = bulk_err;
            // The class goes with the text.  Setting one without the other
            // leaves worst_class at its Other default while the operator
            // reads a sync refusal in the log -- the two disagreeing about
            // one failure is what worst_class exists to stop.
            fallback.worst_class = execution::classify_take_failure(bulk_err);
        }
        return fallback;
    }


    /**
     * @brief Cancel every pending offer.  Called during graceful shutdown.
     *
     * Uses the wallet's cancel_offers() bulk endpoint with secure=true
     * to guarantee all locked coins are released on-chain.  Falls back to a
     * per-offer loop when the bulk call is refused.
     *
     * [review 2026-09-13, round 2] But NOT when it failed after it may have
     * reached the wallet (rpc::cancel_possibly_submitted): then nothing more
     * is sent, every tracked id is returned in `failed`, and
     * CancelOutcome::bulk_possibly_submitted tells the caller to wait and
     * re-check each offer before it cancels any.
     *
     * @param deadline Passed through to the per-offer fallback loop. The
     *        fallback is not a rare path -- it is the one the 2026-09-02
     *        incident actually took, because the bulk endpoint was refused
     *        first -- so leaving it unbounded would have left the shutdown's
     *        wall-clock budget unenforced on the very first attempt.
     *
     * @return See CancelOutcome. Failures are REPORTED, never swallowed.
     */
    asio::awaitable<CancelOutcome> cancel_all(
        std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::time_point::max());

    /**
     * @brief [S46] Cancel exactly these offer ids, one at a time.
     *
     * The retry leg of the shutdown cancel and of the startup recovery sweep.
     * Deliberately NOT bulk: after a partial failure the remainder is what
     * matters, and the wallet-wide bulk endpoint takes no offer id at all
     * (chia_rpc.cpp:883-891), so it cannot express "just these three".
     *
     * Ids no longer tracked in State are skipped rather than cancelled --
     * an offer that settled between attempts must not have a fee spent on it.
     * So are ids already flagged `cancel_pending`; see
     * CancelOutcome::already_pending.
     *
     * @param deadline Wall-clock point past which no further offer is
     *        attempted. Untried ids are returned in `failed` and
     *        `deadline_hit` is set.
     *
     *        [review] This is not decoration. The shutdown's 90 s budget was
     *        checked only BETWEEN attempts, so it bounded the sleeps and not
     *        the RPCs. Against a wallet that HANGS rather than refuses -- the
     *        shape cancel_retry.hpp names as the reason for choosing a
     *        wall-clock bound in the first place -- one rpc_post costs
     *        request_timeout{30s} x (max_retries{3}+1) plus backoff, ~123 s,
     *        and this loop had no early exit, so one attempt over a 7-offer
     *        book could run ~865 s. That crosses watchdog_stall_seconds{600},
     *        at which point the watchdog fires a SECOND concurrent bulk
     *        cancel over the same offers. The overrun happens INSIDE one
     *        call, so only a mid-loop deadline can bound it.
     *
     *        [BULKCANCEL-B 2026-09-13] cancel_offer is no longer re-sent
     *        after a timeout (rpc/rpc_retry_policy.hpp), so against a hanging
     *        wallet one call now costs one request_timeout, ~30 s, not ~123 s,
     *        and the same 7-offer book ~210 s. That is still past the 90 s
     *        budget, so the deadline still binds.
     */
    asio::awaitable<CancelOutcome> cancel_ids(
        const std::vector<std::string>& offer_ids,
        std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::time_point::max());

    /**
     * @brief [S14 2026-09-13] One SECURE re-cancel of an offer whose cancel
     *        the chain proves never landed, at an explicit fee.
     *
     * The cancel escalation's only wallet write.  Deliberately NOT routed
     * through emergency_cancel: its last resort is an insecure local cancel,
     * which flips the wallet record to CANCELLED while the maker coins stay
     * spendable, so the escalation would read "resolved by wallet" off its
     * own fallback.  The fee goes through cancel_offer_charged so the cycle
     * ledger is charged like every other cancel.
     *
     * @return nullopt when the wallet accepted the cancel; otherwise the
     *         verbatim RPC error text (for classify_take_failure).
     */
    asio::awaitable<std::optional<std::string>> recancel_secure(
        const std::string& trade_id, std::uint64_t fee);

    // -- Selective refresh --------------------------------------------------

    /**
     * @brief [T5-01] Classify each pending offer's staleness relative to
     *        the current optimal ladder.
     *
     * Compares every pending offer for the given pair against the new
     * ladder tiers by (side, tier_index) and computes the fractional
     * price deviation.  Offers whose prices have drifted beyond
     * kSelectiveRefreshThreshold are classified as Stale; offers past
     * TTL are classified as Expired; all others are Fresh.
     *
     * @param pair_name     Trading pair name.
     * @param new_ladder    The newly computed optimal tier ladder.
     * @param current_block Current block height (for TTL check).
     * @param ttl_blocks    Maximum offer age in blocks.
     * @param mid_price     Current market mid-price in mojos (for cross detection).
     * @param anchor_active When true (competitive anchor pricing), large
     *                      deviations in EITHER direction trigger staleness,
     *                      not just adverse deviations.
     * @param can_bid       Whether bid (buy base) offers are currently allowed on this pair.
     * @param can_ask       Whether ask (sell base) offers are currently allowed on this pair.
     * @param margin_centre        [S72] Step 7's SHIFTED ladder centre for the
     *                      pair this cycle, in mojos (PairCycleState::quote_mid_mojos).
     * @param margin_fair_centre   [S72] Step 7's fair-value centre before the
     *                      inventory shift (quote_fair_centre_mojos); an offer
     *                      is cancelled for price only if it fails against
     *                      BOTH (cross_guard.hpp).  0 = not captured.
     * @param margin_min_edge_bps  [S72] Step 7's minimum half-spread for the
     *                      pair this cycle (quote_min_half_spread_bps).  Both
     *                      are read only under price_cancel_mode: margin, and
     *                      0 (the default, and what the pace pass sends)
     *                      means "no reference": the deviation zones decide.
     * @return Per-offer classification results.
     */
    std::vector<TierClassification> classify_tier_staleness(
        const std::string&             pair_name,
        const std::vector<TierQuote>&  new_ladder,
        BlockHeight                    current_block,
        BlockHeight                    ttl_blocks,
        Mojo                           mid_price = 0,
        bool                           anchor_active = false,
        bool                           can_bid = true,
        bool                           can_ask = true,
        double                         margin_centre = 0.0,
        double                         margin_min_edge_bps = 0.0,
        double                         margin_fair_centre = 0.0) const;

    /**
     * @brief [T5-01] Cancel only the offers classified as Stale or Expired.
     *
     * Implements the "selective refresh" pattern from Gao & Wang (2020):
     * only cancel the subset of tiers whose prices have drifted beyond
     * the staleness threshold.  Fresh tiers remain live on-chain,
     * eliminating the zero-offer gap for the unaffected levels.
     *
     * @param stale_ids  Offer IDs to cancel (from classify_tier_staleness).
     * @return Offer IDs that were successfully cancelled.
     */
    asio::awaitable<std::vector<std::string>> selective_cancel(
        const std::vector<std::string>& stale_ids);

    // -- Rebalancing --------------------------------------------------------

    /**
     * @brief Evaluate all rebalancing triggers for a given pair.
     *
     * Checks the five triggers defined in Section 11 against the snapshot
     * captured at the most recent rebalance:
     *   1. Price deviation  > 2% from last rebalance mid.
     *   2. Inventory skew   > 60%.
     *   3. Time decay       > 1 hour (~69 blocks at 52 s/block).
     *   4. Volume spike     > 3x rolling average.
     *   5. Volatility spike > 2x 7-day average.
     *
     * @param pair_name     Trading pair name.
     * @param current_mid   Current mid-price (mojos).
     * @param current_block Current block height.
     * @param current_vol   Current annualised volatility (dimensionless).
     * @param current_volume Recent volume (mojos over a window).
     * @return Bitmask of RebalanceReason flags.
     */
    RebalanceReason evaluate_rebalance(
        const std::string& pair_name,
        Mojo               current_mid,
        BlockHeight        current_block,
        double             current_vol,
        double             current_volume) const;

    /**
     * @brief Record the current market state as the new rebalance baseline.
     *
     * Called by the engine after a successful cancel + re-post cycle so
     * that subsequent evaluate_rebalance() calls compare against the fresh
     * baseline.
     *
     * @param pair_name  Trading pair name.
     * @param snap       Snapshot to record.
     */
    void record_rebalance(const std::string& pair_name,
                          const RebalanceSnapshot& snap);

    // -- Multi-tier quote generation ----------------------------------------

    /**
     * @brief Expand a strategy's single QuoteResult into a multi-tier ladder.
     *
     * For each tier i in [0, num_tiers):
     *   - Bid price  = mid * (1 - tier_spacing_bps[i] / 10000)
     *   - Ask price  = mid * (1 + tier_spacing_bps[i] / 10000)
     *   - Size       = total_alloc * tier_size_pct[i]
     *
     * Sizes are rounded down to whole mojos.  The never-sell-at-loss
     * constraint is applied to ask prices: ask >= cost_basis + min_margin.
     *
     * @param mid_price      Current mid-price in mojos.
     * @param total_base     Total base-asset mojos available for offers.
     * @param total_quote    Total quote-asset mojos available for offers.
     * @param cost_basis     Weighted-average cost (mojos quote per base).
     * @param inv_skew       Inventory skew [-1, +1] for asymmetric sizing.
     * @return Vector of TierQuote entries (both bid and ask sides).
     */
    std::vector<TierQuote> build_tier_ladder(
        Mojo   mid_price,
        Mojo   total_base,
        Mojo   total_quote,
        Mojo   cost_basis,
        double inv_skew) const;

    // -- Accessors ----------------------------------------------------------

    /// Number of currently tracked pending offers.
    std::size_t pending_count() const;

    // -- Wallet ID cache management -----------------------------------------

    /// [T5-10] Invalidate the wallet-ID cache so that the next
    /// post_quotes() call re-queries get_wallets().  Must be called
    /// when the Chia wallet adds or removes CAT wallets at runtime
    /// (e.g. after a token airdrop or wallet recovery).
    void invalidate_wallet_ids() noexcept;

    /// Ensure the asset-to-wallet-ID cache is populated.  Safe to call
    /// multiple times; only the first call performs the RPC query.
    asio::awaitable<void> ensure_wallet_ids();

    /// [PRUNE-SCOPE 2026-09-13] True once the asset-to-wallet-ID cache has
    /// been built from get_wallets().  ensure_wallet_ids() leaves it false
    /// when that RPC fails, and resolve_wallet_id() then answers -1 for every
    /// CAT -- which does NOT mean the wallet holds no such asset.
    [[nodiscard]] bool wallet_ids_resolved() const noexcept
    {
        return wallet_ids_resolved_;
    }

    // -- Dynamic fee control ------------------------------------------------

    /// Set the per-transaction fee used by subsequent post_quotes(),
    /// cancel_stale(), and cancel_all() calls.  Allows the engine's
    /// FeeTracker to override the static offer_fee_mojos at runtime.
    ///
    /// @param fee_mojos  Fee in mojos.  Must be > 0.
    void set_dynamic_fee(std::uint64_t fee_mojos) noexcept;

    /// [S31] A predicate consulted before every offer-CREATING side effect.
    ///
    /// Returning true means stop: do not create, do not publish, abandon the
    /// rest of this call. It exists because post_quotes() is a coroutine
    /// that creates and publishes SEVERAL offers with awaits between them,
    /// so a check at the engine's step gate only stops the next cycle. If
    /// the dead man's switch fires midway through, the remaining tiers must
    /// not be posted on top of a book that has just been cancelled.
    ///
    /// Unset means "never abort", so nothing changes for callers that do not
    /// wire it.
    void set_abort_predicate(std::function<bool()> predicate);

    /// [S74 / review #165, round 4] "Stop CREATING. Cancel nothing."
    ///
    /// Consulted immediately before every create, beside the abort predicate
    /// above and never instead of it. The two differ in what they do about an
    /// offer that already exists:
    ///
    ///   abort_predicate_          the dead man's switch fired: refuse to
    ///                             create, and CANCEL a create that landed
    ///                             after the bulk sweep enumerated the book;
    ///   stop_creating_predicate_  the operator asked the engine to stop:
    ///                             refuse to START a create, and touch nothing
    ///                             that exists. A keep stop must not cancel,
    ///                             and a cancelling stop's own sweep owns the
    ///                             book from here on.
    ///
    /// WHY IT EXISTS (TODO S76 (a)). A keep stop waits for the ONE create it
    /// can find in flight, on a budget sized to exactly that window
    /// (util::keep_stop_drain_budget_ms, 247 s as shipped). The wait suspends
    /// on a poll timer, which hands control back to the very coroutine it is
    /// waiting for -- and without this predicate post_quotes went on to the
    /// next tier, re-armed the mark, and made the drain wait out an
    /// unbounded ladder under a budget that covers one create. Worse than the
    /// latency: it created NEW offers after the operator asked to stop, and a
    /// budget that then expires abandons a create mid-flight, which is the
    /// orphan the drain exists to prevent.
    ///
    /// Unset means "never stop", so nothing changes for callers that do not
    /// wire it.
    void set_stop_creating_predicate(std::function<bool()> predicate);

    /// [S31] Called when an offer created after the abort could not be
    /// cancelled again, with an operator-facing description.
    ///
    /// This exists because a local log is not enough here. The watchdog may
    /// already have alerted that a cancel of every resting offer was
    /// SUBMITTED -- and this trade was created after that bulk request
    /// enumerated the book, so it was never in it. Leaving the failure in a
    /// log file turns that alert into a false all-clear about the one thing
    /// it is for.
    void set_escalation(std::function<void(const std::string&)> escalate);

    /// [S74 / review #165] The flag a KEEP stop's drain watches.
    ///
    /// Set while a create_offer is outstanding AND the offer it returns is not
    /// yet in State -- the one window in which stopping the io_context can
    /// leave a live offer this process never recorded, and the next boot meets
    /// as an ORPHAN it may cancel. Cleared by RAII, so a throw, an early
    /// `continue` and an abandoned coroutine frame all clear it.
    ///
    /// NOT held for a whole ladder: every offer created earlier in the same
    /// post_quotes call is already in State, and the keep stop's flush gives
    /// each of those an offer_log row. Holding it across the ladder would make
    /// the stop wait for up to 2 x num_tiers creates for no extra safety
    /// (xop/util/stop_offers_policy.hpp has the budget arithmetic).
    ///
    /// Unset means the marks do nothing, so nothing changes for a caller that
    /// does not wire it. Read and written on the io_context thread only.
    void set_posting_in_flight_flag(bool* flag) noexcept;

    /// [S74 / review #165, round 4] The flag that says "a create ended with
    /// NO ANSWER, so the wallet may hold an offer this process never
    /// recorded".
    ///
    /// The drain flag above answers "is a create outstanding RIGHT NOW"; this
    /// one answers "did one already end in a way that proves nothing". A
    /// create that throws a transport error clears its PostingMark -- there is
    /// nothing left for the io_context to wait for -- but a timeout, an empty
    /// reply or a 5xx does not prove the wallet refused it
    /// (rpc::request_possibly_submitted). Set once and never cleared: only a
    /// reconcile against the wallet could retire the doubt, and nothing here
    /// does that. A keep stop READS it and says so, rather than reporting that
    /// everything it created is recorded.
    ///
    /// Engine-owned (Engine::create_outcome_unknown_), exactly like the drain
    /// flag, because the keep branch and the keep report are scan-forbidden
    /// from calling back into OfferManager. Unset means the notes do nothing.
    /// Read and written on the io_context thread only.
    void set_create_outcome_unknown_flag(bool* flag) noexcept;

    /// Return the fee currently in effect (dynamic or static fallback).
    [[nodiscard]] std::uint64_t current_fee() const noexcept;

    // -- [S67] Class-aware cancel fees ---------------------------------------

    /// The fee controller's cancel fees.  A secure cancel spends the coins
    /// the offer OFFERED: an XCH coin costs ~8.4M CLVM, a CAT coin plus its
    /// XCH fee coin ~42M, so one fee for both under- or over-pays by 5x.
    /// Until this is called every cancel pays current_fee(), exactly as
    /// before.
    ///
    /// [review #163 r9] The engine calls it whenever
    /// FeeTracker::class_fees_active() is true, which is the CONTROLLER OR
    /// fees.cost_aware_estimate ALONE -- not "only while
    /// fees.controller_enabled", as this used to say.  And it is called from
    /// Step 8, which first runs AFTER startup_reconcile: for the whole boot
    /// window every cancel that reconciliation issues -- including the
    /// OrphanDisposition::Unknown path, which fires for any resting offer on
    /// a pair the operator has disabled -- pays the raw constructor fee.
    void set_cancel_fees(std::uint64_t xch_offered_mojos,
                         std::uint64_t cat_offered_mojos) noexcept;

    /// Back to one fee for everything (neither the controller nor
    /// fees.cost_aware_estimate is on).
    void clear_cancel_fees() noexcept;

    /// [LIVECFG] Bring the cached attached and cancel fees inside a reloaded
    /// [fees.min_fee_mojos, fees.max_fee_mojos].  Step 8 sets them each
    /// heartbeat it gets that far; a gated Step 8 does not, while the TTL
    /// sweep and escalations still cancel at them.
    void clamp_fees(std::uint64_t min_fee_mojos,
                    std::uint64_t max_fee_mojos) noexcept;

    /// [review #163] Called after every per-offer SECURE cancel the wallet
    /// ACCEPTED, with the trade id and the fee that cancel really paid --
    /// whatever path chose it (Step 8, an emergency tier, a zero-fee retry,
    /// an escalation).  The fee controller opens its ticket from this, at
    /// the moment of submission: a ticket opened a heartbeat later from the
    /// CURRENT policy missed every cancel that confirmed inside that
    /// heartbeat and misattributed any whose fee was not the policy's.
    /// Not called for a local-only (insecure) cancel, which spends nothing,
    /// nor for the bulk cancel_offers sweep.  Unset: nothing happens.
    void set_cancel_observer(
        std::function<void(const std::string& trade_id, std::uint64_t fee_mojos)> observer);

    /// The fee a cancel of `offer_id` pays now: current_fee() unless
    /// set_cancel_fees() is in force, then the fee for the asset the offer
    /// offered (strategy::fee::cancel_fee_for).  An offer State does not
    /// know pays the CAT fee, the larger.
    [[nodiscard]] std::uint64_t cancel_fee_for(const std::string& offer_id) const;

    /// Unconfirmed wallet rows whose sent_to array reports a fee refusal
    /// (INVALID_FEE_TOO_CLOSE_TO_ZERO / INVALID_FEE_LOW_FEE) from some peer
    /// and an acceptance from none, first seen by prune_stuck_transactions()
    /// since this was last called.
    ///
    /// [review #163 r9] Two corrections to what this used to promise. The
    /// array is scanned in full rather than by its LATEST entry, because it is
    /// per PEER and not a timeline (execution::sent_to_reports_fee_rejection).
    /// And a row is counted once per transaction name only until the name set
    /// is cleared: prune_stuck_transactions tests the capacity before it
    /// inserts and clears the whole set, so the sweep that trips
    /// kMaxReportedFeeRejections re-counts every refused row still visible in
    /// it. Normal case, not an invariant.
    [[nodiscard]] std::uint32_t take_fee_rejections_seen() noexcept;

    /// [review #163 r9] Mojos the wallet ACCEPTED for secure per-offer cancels
    /// since this was last called, then reset to 0.
    ///
    /// This is what a cancel really committed, not what policy would quote for
    /// it now: `selective_cancel` pushes an offer id into its cancelled list
    /// whether the cancel went out at `cancel_fee_for()` or fell through to
    /// `emergency_cancel`, which can succeed at a halved or quartered tier
    /// down to 1 mojo, at a secure fee of 0, or as a LOCAL-ONLY cancel that
    /// spends nothing on chain at all. Re-deriving the fee afterwards booked
    /// every one of those at the full policy fee.
    ///
    /// A local-only (insecure) cancel contributes 0, because it commits
    /// nothing. The bulk `cancel_offers` sweep does not pass through here and
    /// is not counted -- it is not counted today either.
    [[nodiscard]] std::uint64_t take_cancel_fees_accepted() noexcept;

    // -- Offer reconciliation -----------------------------------------------

    /**
     * @brief [T4-11] Full reconciliation of in-memory offer state against
     *        the authoritative wallet RPC.
     *
     * Queries get_all_offers() from the wallet, compares each offer against
     * the in-memory pending-offers map in State, and corrects discrepancies:
     *   - Wallet offers missing from State (phantoms) -> add to State.
     *   - State offers missing from wallet (orphans)  -> remove from State.
     *   - Status mismatches                           -> update State.
     *
     * Should be called periodically (e.g. every N blocks) to prevent
     * state drift caused by missed RPC events, partial failures, or
     * wallet restarts.
     *
     * @return Offer IDs removed from state (orphans/phantoms).
     */
    asio::awaitable<std::vector<std::string>> reconcile_offers(
        BlockHeight current_block = 0);

    /**
     * @brief [ORPHAN-SWEEP 2026-12-16] Adopt live wallet offers State lost.
     *
     * Reads the wallet's offers in RELEVANCE order (pending first) and stops
     * at the first page that is not entirely pending. Every PENDING_ACCEPT
     * record that is not in State and parses as a configured pair is
     * upserted into State; records it cannot attribute are left alone and
     * only counted (orphan_sweep.hpp says why). Runs whatever
     * strategy.reconciliation_interval_blocks says.
     *
     * @return The offers it adopted, for the caller to persist to offer_log,
     *         and whether it read the whole pending region. A wallet error
     *         ends the sweep with what it had and complete == false, so the
     *         caller keeps the sweep due.
     */
    struct OrphanSweepResult {
        std::vector<PendingOffer> adopted;
        bool                      complete{false};
    };
    asio::awaitable<OrphanSweepResult> sweep_untracked_offers(
        BlockHeight current_block);

    /// [ORPHAN-SWEEP] Creates that ended with NO ANSWER since construction
    /// (each one noted by note_create_outcome_unknown). The engine compares
    /// it with the last value it saw to schedule a follow-up sweep.
    [[nodiscard]] std::uint64_t create_no_answer_count() const noexcept
    {
        return create_no_answer_count_;
    }

    /**
     * @brief Startup reconciliation: scan wallet for orphaned offers.
     *
     * Queries the wallet for ALL PENDING_ACCEPT offers.  Known offers
     * (in the DB) are restored.  Unknown offers ("orphans") are evaluated
     * using cost-aware analysis (Guéant-Lehalle 2013, Gao-Wang 2020):
     *
     *   - Well-priced orphans are ADOPTED into State, saving the cancel
     *     fee and preserving market presence (zero-offer gap avoidance).
     *   - Mildly mispriced orphans are ADOPTED but flagged for early
     *     refresh on the next heartbeat cycle.
     *   - Dangerously mispriced or very old orphans are CANCELLED.
     *   - Unparseable orphans are CANCELLED defensively.
     *
     * @param known_offer_ids  Set of offer IDs the DB considers pending.
     * @param current_block    Current block height (for age computation).
     *                         0 = skip age-based evaluation.
     * @return Offer IDs that were cancelled as orphans.
     */
    asio::awaitable<std::vector<std::string>> startup_reconcile(
        const std::unordered_set<std::string>& known_offer_ids,
        BlockHeight current_block = 0);

    /**
     * @brief [S46 2026-09-02] The DB -> wallet leg of startup_reconcile.
     *
     * startup_reconcile was WALLET -> DB only. `known_offer_ids` was read
     * exactly once, as a membership test used to label a wallet record
     * known-vs-orphan, so a DB row the wallet never mentioned was invisible.
     * With an empty wallet list the routine returned at its first early exit
     * logging "0 wallet offers scanned, 0 known/restored, 0 orphans" -- which
     * is verbatim what the engine logged on 2026-09-02 while seven DB rows
     * sat pending, and it read as success.
     *
     * The missing direction is now walked: every DB-pending id the wallet
     * scan did NOT mention is probed with get_offer(), which is the only
     * wallet call keyed by OUR id. Same shape and same failure posture as
     * reconcile_offers (offer_manager.cpp): an RPC error never destroys
     * tracking state.
     *
     * Populated by every startup_reconcile() call, cleared at its start, so
     * it describes that call only -- same contract as last_terminal_offers().
     */
    struct StartupDbLeg {
        /// Wallet says FAILED. Safe to stamp the row resolved.
        std::vector<std::string> terminal;
        /// [FILL-PROOF, review #171 round 13] Wallet says CANCELLED.  No
        /// longer stamped at boot: CANCELLED is a status a cancel writes, over
        /// a real take too (trade_status::written_by_a_cancel), and stamping
        /// it here closed the row before any chain proof could run.  The row
        /// restores into State flagged cancel_pending, and detect_fills proves
        /// it on-chain as it does any offer the wallet reports CANCELLED
        /// [review #171 round 21].  A take is booked.  A Dead proof at
        /// confirmation depth, or a record that gives the proof nothing to
        /// ask, closes it as the wallet says.  A Live proof (a local cancel:
        /// every maker coin unspent, still takeable), a shallower Dead and a
        /// failed lookup keep it tracked and ask again, and an answer that
        /// settles nothing is asked again for confirmation_depth_blocks
        /// before the status stands.
        std::vector<std::string> cancelled_unproven;
        /// Wallet says PENDING_ACCEPT. Genuinely still resting.
        std::vector<std::string> still_live;
        /// Wallet says CONFIRMED. Keep tracked so detect_fills books the
        /// fill -- never stamp these cancelled (that destroyed six fills on
        /// 2026-07-31; see the SETTLE-FIX note in reconcile_offers).
        std::vector<std::string> confirmed;
        /// The RPC failed, or returned a status we do not recognise. We
        /// learned NOTHING. The row stays pending and the caller must keep
        /// asking on the heartbeat -- this is the bucket that stops the
        /// shutdown failure from simply moving to boot time.
        std::vector<std::string> unverifiable;

        [[nodiscard]] std::size_t total() const noexcept
        {
            return terminal.size() + cancelled_unproven.size() + still_live.size()
                 + confirmed.size() + unverifiable.size();
        }
    };

    [[nodiscard]] const StartupDbLeg& last_db_leg() const noexcept
    {
        return db_leg_;
    }

    /// [S14 2026-09-13] A wallet trade record the startup scan found in
    /// PENDING_CANCEL, kept whole so boot can adopt it without another RPC.
    struct WalletPendingCancelRecord {
        std::string    trade_id{};
        nlohmann::json record{};
    };

    /// PENDING_CANCEL records seen by the most recent startup_reconcile()
    /// (cleared at its start, at most kMaxStartupPendingCancelRecords).  The
    /// scan used to keep PENDING_ACCEPT only, so a trade whose cancel never
    /// landed -- still takeable -- was invisible to the whole engine.
    [[nodiscard]] const std::vector<WalletPendingCancelRecord>&
    last_wallet_pending_cancel() const noexcept
    {
        return wallet_pending_cancel_;
    }

    /// Bound on the records above.  Boot adopts them by parsing the record,
    /// with no RPC per id, so the bound is about memory and log volume.
    static constexpr std::size_t kMaxStartupPendingCancelRecords = 256;

    /// [S14] Put a wallet PENDING_CANCEL record into State -- parsed, else
    /// minimal metadata -- unless it is already tracked, then mark it
    /// cancel_pending.  No RPC.
    void adopt_wallet_pending_cancel(const WalletPendingCancelRecord& pending,
                                     BlockHeight                      current_block);

    /// Hard cap on get_offer() probes in one startup_reconcile(). A stale-row
    /// cluster can be large (40 rows on 2026-08-25, the oldest 17 days old)
    /// and boot is not the place to serialise an unbounded RPC walk.
    ///
    /// [review] The remainder lands in `unverifiable` and is then managed as
    /// an ORDINARY RESTING OFFER -- by the TTL sweep and the periodic
    /// reconcile. It is NOT picked up by the intent sweep, as this comment
    /// used to claim: sweep_cancel_intent iterates cancel_intent_ only, and
    /// engine.cpp deliberately refuses to add unverifiable rows to that set,
    /// because "we could not verify this row" is not "somebody ordered this
    /// offer dead" -- conflating them would put a whole restored book into
    /// the must-cancel set after any boot where get_all_offers() happened to
    /// fail. The cap's safety story is the TTL sweep, not the intent sweep.
    ///
    /// Note also that WHICH rows get probed is nondeterministic across boots:
    /// the caller walks an unordered_set.
    static constexpr std::size_t kMaxStartupDbProbes = 64;

    /**
     * @brief Evaluate a single orphaned wallet offer for adoption vs.
     *        cancellation using cost-aware analysis.
     *
     * Parses the trade record's summary field to extract the pair, side,
     * price, and size.  Compares the offer's price against the current
     * dexie mid-price.  Applies the Gao-Wang (2020) cancel-vs-keep
     * decision: cancel only when expected adverse selection loss exceeds
     * the cancellation cost (fee + liquidity opportunity cost).
     *
     * @param trade_record   Wallet trade record JSON.
     * @param current_block  Current block height (for age).
     * @param mid_prices     Map of pair_name -> current mid-price (mojos).
     *                       If the pair is missing, the orphan is Unknown.
     * @return Full evaluation result with disposition and reasoning.
     */
    OrphanEvaluation evaluate_orphan(
        const nlohmann::json& trade_record,
        BlockHeight current_block,
        const std::unordered_map<std::string, Mojo>& mid_prices) const;

    /**
     * @brief Prune stuck transactions from wallet transaction lists.
     *
     * Queries get_transactions() for each wallet involved in trading and
     * checks for unconfirmed transactions that have been pending longer
     * than max_age_seconds.  If found, calls
     * delete_unconfirmed_transactions() to clear them.
     *
     * Stuck transactions occur when the wallet daemon creates local
     * transaction records but fails to broadcast the spend bundle
     * (e.g. due to a coin double-spend conflict from rapid consecutive
     * offer creation).
     *
     * @param wallet_ids      Set of wallet IDs to scan for stuck transactions.
     * @param max_age_seconds Maximum age in seconds before a pending
     *                        transaction is considered stuck (default 600 = 10 min).
     * @return Number of wallets that had stuck transactions cleared.
     */
    /// [DEAD-ROW 2026-12-16] Whether the last prune_stuck_transactions()
    /// call found stuck rows but HELD the wallet-wide delete because a fresh
    /// row sat beside them. The engine then retries within a couple of
    /// blocks, to catch the first moment nothing is in flight, instead of
    /// waiting out its whole prune interval. The gate itself is unchanged.
    [[nodiscard]] bool last_prune_held() const noexcept { return last_prune_held_; }

    asio::awaitable<int> prune_stuck_transactions(
        const std::vector<std::int64_t>& wallet_ids,
        std::int64_t max_age_seconds = 600);

    /**
     * @brief Resolve an asset ID to a wallet ID.
     *
     * "xch" maps to wallet_id 1.  CAT asset IDs are resolved by querying
     * get_wallets() once at startup and caching the mapping.
     *
     * @param asset_id  Asset identifier ("xch" or 64-hex CAT ID).
     * @return Wallet ID (positive integer), or -1 if not found.
     */
    std::int64_t resolve_wallet_id(const AssetId& asset_id) const;

    /**
     * @brief [GAS-RESERVE review] Coins of wallet @p wallet_id that no offer
     *        may lock (execution/asset_reserve.hpp): sent as
     *        excluded_coin_ids on every create that spends from that wallet.
     *        An empty list clears the wallet's entry.  Set by Step 8 each
     *        cycle for an asset with a strategy.asset_reserve_units entry.
     */
    void set_reserved_coins(std::int64_t wallet_id,
                            std::vector<std::string> coin_ids);

    // -- Cancel-reduction constants (public for Engine access) ---------------

    /// Hard TTL multiplier.  The configured offer_ttl_blocks becomes a
    /// "soft" TTL — offers past soft TTL are expired only if they show
    /// adverse deviation above kSoftTtlAdverseThreshold.  The hard TTL
    /// (soft × multiplier) is the absolute safety cap: offers past this
    /// age are always expired regardless of price accuracy.
    static constexpr std::uint32_t kHardTtlMultiplier = 2;

    // [review #150] kSecondsPerBlock (18.75) lived here and was BOTH a
    // second source of truth for a safety bound and ~2.8x too fast.  The
    // configured mean inter-block interval already exists as
    // StrategyConfig::block_time_seconds (52.0), parsed and range-checked
    // in config.cpp -- that is what the startup floor now reads.

    // -- [OFFER-EXPIRY] wiring (the decisions are in offer_expiry.hpp) ------

    /// The absolute max_time to attach to @p pair's next offer, or nullopt
    /// when this pair has expiry disabled -- in which case the RPC payload
    /// is byte-identical to the one sent before this feature existed.
    /// Supplies the clock and the config; the arithmetic is
    /// expiry_max_time_from().
    std::optional<std::uint64_t> expiry_max_time_for(
        const PairConfig& pair) const;

    /// Adopt, then cancel, an offer created WITHOUT the expiry we asked
    /// for.  Adoption comes first for the same reason as the watchdog's
    /// late-create path: a secure cancel is an unconfirmed spend, and a
    /// fill on an unadopted trade is invisible both to fill detection and
    /// to the next startup reconcile.
    asio::awaitable<void> retire_offer_failed_expiry(
        const PendingOffer& adopt,
        std::uint64_t       expected_max_time,
        const char*         context);

    // -- [MIN-INPUT-COIN] wiring (decisions in offer_min_input_coin.hpp) ----

    /// The ONLY place this class calls wallet_->create_offer, so no posting
    /// path can fund an offer from reward dust by forgetting the floor
    /// (tests/test_offer_min_input_coin_wiring.py pins that).  Computes
    /// min_coin_amount from the offer_dict and
    /// strategy.offer_min_input_coin_frac, and retries ONCE without it when
    /// the wallet ANSWERS that the floor leaves too little to spend.  Every
    /// other failure propagates exactly as wallet_->create_offer raised it,
    /// so the call sites keep their own handling.
    ///
    /// @param tier_index  The tier, or the first tier of a merged batch.
    /// @param context     "tier", "merged batch" or "batch fallback".
    /// [GAS-RESERVE review] set_reserved_coins(), keyed by the wallet id as
    /// the create_offer_for_ids dict spells it.
    std::unordered_map<std::string, std::vector<std::string>>
        reserved_coins_by_wallet_;

    asio::awaitable<json> create_offer_min_coin(
        const json&                  offer_dict,
        std::optional<std::uint64_t> expiry_max_time,
        const PairConfig&            pair,
        Side                         side,
        int                          tier_index,
        const char*                  context);

    /// Dexie refused an offer for having too many input coins: say so in one
    /// greppable line ("[dexie-too-many-inputs]") that names the remedy.
    void note_dexie_too_many_inputs(const std::string& posting,
                                    std::size_t        offer_chars);

    /// How often that has happened since this process started.
    std::uint64_t dexie_too_many_inputs_count_{0};

    /**
     * @brief Emergency cancel with reduced or zero fee.
     *
     * When the standard fee cancel fails due to insufficient XCH, this
     * helper checks the actual spendable XCH balance and attempts:
     *   1. Cancel with whatever XCH remains as the fee (secure).
     *   2. Secure cancel with fee=0 (offer coins are the spend inputs).
     *   3. If all else fails, cancel locally (insecure / no on-chain spend).
     *
     * When @p prefer_zero_fee is true (used by UTXO liberation), step 2
     * is tried FIRST to avoid burning spendable XCH on cancel fees.
     *
     * @param offer_id         Trade ID of the offer to cancel.
     * @param context          Log context string (e.g. "cancel_stale",
     *                         "utxo_liberation").
     * @param prefer_zero_fee  If true, try fee=0 secure cancel before the
     *                         descending fee loop (default: false).
     * @return true if the emergency cancel succeeded, false otherwise.
     *
     * [CANCEL-DEDUP 2026-12-16] A secure attempt that gets NO ANSWER
     * (rpc::cancel_possibly_submitted) ends the ladder at once -- the wallet
     * may have built it, and the next rung would spend the same coin again --
     * returns false, and sets emergency_unanswered_ so a guarded caller can
     * remember it like any other unanswered cancel.
     */
    asio::awaitable<bool> emergency_cancel(
        const std::string& offer_id,
        const std::string& context,
        bool prefer_zero_fee = false);

    /// [CANCEL-DEDUP 2026-12-16] Outcome of cancel_one_guarded().
    enum class GuardedCancel {
        Sent,            ///< A cancel went out now; mark and report it.
        MarkedOurs,      ///< Our earlier unanswered cancel is in the wallet.
        MarkedObserved,  ///< Someone else's cancel is in flight; not reported.
        Held,            ///< Nothing sent: being taken, closed, or settling.
        Unanswered,      ///< Sent but NO ANSWER; remembered, not reported.
        Failed,          ///< The wallet refused, or nothing could be sent.
    };

    /// [CANCEL-DEDUP 2026-12-16] One secure cancel behind cancel_dedup.hpp's
    /// rules: read the wallet status first, never re-send a cancel that may
    /// still be building, and remember one that got NO ANSWER. Marks
    /// cancel_pending itself for Sent, MarkedOurs and MarkedObserved; the
    /// caller reports only Sent and MarkedOurs (a tier freed, a fee spent).
    asio::awaitable<GuardedCancel> cancel_one_guarded(
        const std::string& offer_id, const char* context);

    /// [CANCEL-DEDUP] Cancels that got NO ANSWER, by trade id, and when.
    std::unordered_map<std::string, std::chrono::steady_clock::time_point>
        unanswered_cancels_;
    /// [CANCEL-DEDUP] Set by emergency_cancel when its ladder ended on a
    /// secure attempt that got NO ANSWER.
    bool emergency_unanswered_{false};

    /**
     * @brief Parse a wallet trade record into a PendingOffer.
     *
     * Extracts pair name, side, price, and size from the record's
     * summary field by matching offered/requested assets against
     * pair_config_map_.  Returns std::nullopt if the record cannot
     * be meaningfully parsed.
     *
     * Used by reconcile_offers() and startup_reconcile() to adopt
     * wallet offers that are not tracked in engine State.
     *
     * @param trade_record   Wallet trade record JSON.
     * @param current_block  Current block height (for age approximation).
     * @return Populated PendingOffer, or std::nullopt.
     */
    std::optional<PendingOffer> try_parse_wallet_offer(
        const nlohmann::json& trade_record,
        BlockHeight current_block) const;

    /**
     * @brief Extract the SETTLED size and price for a confirmed fill.
     *
     * detect_fills() historically copied the POSTED price/size from the
     * tracked PendingOffer into the Fill, silently discarding the settled
     * amounts carried in the wallet trade record's "summary" field
     * (offered / requested / fees).  When the settled amounts differ from
     * the posted ones (e.g. partial settlement of a splittable offer),
     * the trade_log and P&L inherit the divergence.  This helper parses
     * the summary and converts the raw settled mojo amounts into the
     * engine's Fill convention:
     *
     *   size  = settled base-asset amount in raw base mojos
     *   price = pseudo-price = quote_units_per_base_unit * kMojosPerXch
     *         = quote_mojos * base_mojos_per_unit * kMojosPerXch
     *           / (base_mojos * quote_mojos_per_unit)
     *
     * (exact inverse of xop::quote_mojos_for -- see types.hpp).
     *
     * Pure and static so it is unit-testable without an RPC client.
     * Returns std::nullopt when the summary is absent, malformed, does not
     * contain both legs of the pair on the expected sides, or any amount
     * is non-positive.  Callers MUST fall back to the posted values with
     * a WARNING log in that case -- never silently.
     *
     * @param trade_record  Wallet trade record JSON (from get_offer).
     * @param side          Our side of the offer (Bid = we bought base).
     * @param pair          Pair config (asset IDs + mojo denominations).
     * @return Settled size/price, or std::nullopt if unparseable.
     */
    static std::optional<SettledFill> parse_settled_fill(
        const nlohmann::json& trade_record,
        Side                  side,
        const PairConfig&     pair);

    /// [XCH-LOCK-LEDGER 2026-08-23] Seed the per-cycle XCH coin-lock
    /// budget from the wallet's actual free-coin list.  Called by the
    /// engine at the start of every Step 8 cycle.  Best-effort: on RPC
    /// failure the ledger stays inactive (admits everything) and the
    /// pre-existing wallet-requery guards remain the backstop.
    asio::awaitable<void> begin_xch_lock_cycle();

private:
    /// Admit-or-refuse one offer against the cycle's XCH coin-lock ledger.
    /// The XCH principal is read straight from the offer_dict the wallet
    /// will receive (negative amount on wallet id 1), so every creation
    /// path -- per-tier, merged batch, batch fallback -- shares one
    /// accounting, and CAT-principal offers still charge their fee-coin
    /// lock.  Refusals lock nothing and are logged once per cycle at warn.
    bool xch_ledger_admits(const json&       offer_dict,
                           const PairConfig& pair,
                           Side              side,
                           const char*       context);

public:
    /// The XCH this offer_dict spends: the negative amount on wallet id 1,
    /// 0 otherwise.  Static and public so the extraction that the whole
    /// incident protection rides on is unit-testable in isolation
    /// (review: a silent regression here degrades the ledger to fee-only
    /// accounting while every existing test stays green).
    [[nodiscard]] static Mojo xch_principal_from_offer_dict(
        const json& offer_dict);

    /// Coin amounts from a get_spendable_coins response, tolerating both
    /// the {"coin": {...}} wrapper and bare coin objects; entries without
    /// an amount are skipped.  Static/public for the same reason.
    [[nodiscard]] static std::vector<Mojo> spendable_amounts_from_coin_records(
        const std::vector<json>& records);

private:

public:
    /// Pure decision table for the ladder preflight (public + static so
    /// the branches that can make an entire ladder disappear are unit
    /// tested): a side whose every tier would be refused is dropped, and
    /// the surviving side is dropped too unless it buys XCH -- the T5-08
    /// exemption rule.  Partial admission dooms nothing.
    struct PreflightDrops {
        bool drop_bids{false};
        bool drop_asks{false};
    };
    [[nodiscard]] static PreflightDrops preflight_side_drops(
        bool any_bid, int admit_bid, bool any_ask, int admit_ask,
        bool bids_buy_xch, bool asks_buy_xch);

private:
    /// [S25 2026-08-24] Trade ids observed terminal by the most recent
    /// detect_fills().  See last_terminal_offers().
    std::vector<std::string> last_terminal_offers_;

    // -- [FILL-PROOF 2026-09-23] -------------------------------------------
    /// Offers the most recent detect_fills() proved dead.  See last_dead_offers().
    std::vector<DeadOffer> last_dead_offers_;
    /// Every offer this process proved dead.  The wallet keeps reporting them
    /// CONFIRMED, so recheck_terminal() must not re-adopt one as a fill.
    std::unordered_set<std::string> proven_dead_;
    /// See set_fill_proof_node().
    std::shared_ptr<rpc::ChiaFullNodeRPC> fill_proof_node_;
    std::function<bool()>                 fill_proof_node_trusted_;
    /// An offer the wallet reports CONFIRMED that the proof has not settled:
    /// how long it has waited, and the latest proof.  The latest proof decides
    /// whether cancel_offer_charged() withholds its cancels
    /// (execution::live_offer_cancellable).  [review #171, round 4] The entry
    /// is made by the poll that reads CONFIRMED, before the next await, so an
    /// offer is held while its proof is asked -- a new entry is Unknown and
    /// from no call, which is never cancellable.  It goes with the poll that
    /// reads any other status, also before the next await [round 6], or when
    /// the offer leaves State.
    struct FillProofDeferral {
        std::uint32_t count{0};                    ///< consecutive deferrals, for the log
        FillProof     verdict{};                   ///< the latest proof (Unknown until one)
        bool          from_node{false};            ///< it came from the full node
        std::uint64_t claimed_height{0};           ///< the wallet's confirmed_at_index
        BlockHeight   proved_block{0};             ///< the height it was made at
        std::uint64_t proof_call{0};               ///< the detect_fills call that made it (0: none)
    };
    std::unordered_map<std::string, FillProofDeferral> fill_proof_deferrals_;

    /// [review #171 round 12] The cancel status (a trade_status code) under
    /// which each tracked offer was last proven untaken by this process.  A
    /// cancel's status can hide a real take whether or not this process ever
    /// saw the offer CONFIRMED: a cancel of a sibling sharing its coins can
    /// overwrite it first, and a restart forgets every hold.  So detect_fills
    /// proves an offer the first time it shows each cancel status, and this
    /// keeps it from asking again every heartbeat.  Pruned with the deferrals
    /// when the offer leaves State.  [round 14] Only a final answer is kept:
    /// a Live offer can still be taken, so it is asked every heartbeat.
    std::unordered_map<std::string, int> cancel_status_proven_;

    /// [review #171 round 15] Offers retire_expired_offers() cancelled
    /// locally after proving them expired at depth.  detect_fills keeps an
    /// offer the wallet reports CANCELLED tracked while the chain shows every
    /// maker coin unspent -- a local cancel leaves it takeable, and the wallet
    /// watches no CANCELLED trade's coins -- but not one of these: nothing
    /// can take it.  In memory only, so after a restart such an offer stays
    /// tracked until one of its coins is spent, which is the safe direction.
    /// Pruned with the deferrals when the offer leaves State.
    std::unordered_set<std::string> expiry_retired_;

    /// [review #172] An answer under a cancel's status that settled nothing
    /// -- not every maker coin covered, a record that cannot be read, the
    /// wallet's silence -- may yet be completed by a node catching up.  The
    /// status, and the block the first such answer came at: the offer is
    /// asked again every heartbeat for confirmation_depth_blocks from then,
    /// and only then does its status stand.  Ended by a conclusive answer;
    /// pruned with the deferrals when the offer leaves State.
    struct InconclusiveSince {
        int         status{0};
        BlockHeight block{0};
    };
    std::unordered_map<std::string, InconclusiveSince> cancel_status_inconclusive_;

    /// [review #171 round 18] Offers the wallet reports CANCELLED that the
    /// chain last showed Live: cancelled only locally, and still takeable.
    /// [round 19] Or one Cancel All's re-read found dead by a spend not yet
    /// confirmation_depth_blocks deep, which a reorganisation could undo.
    /// [round 20] In all, every offer the wallet reports CANCELLED that the
    /// chain has not yet shown closed, from the first sight of that status
    /// (except one the expiry retire cancelled): detect_fills and the re-read
    /// both add it, whatever a proof in between says.
    /// State flags them cancel_pending so nothing re-cancels them in the
    /// normal run, but no cancel is in flight for them, so cancel_ids
    /// reports one outstanding rather than already pending -- a Cancel All
    /// or shutdown retry must not close the book over it.  Left by a Settled
    /// proof, or [round 19] a Dead one at depth; pruned with the deferrals
    /// when the offer leaves State.
    std::unordered_set<std::string> local_cancel_live_;

    /// Whether cancel_offer_charged() must refuse `trade_id`: an offer under
    /// proof, unless its latest proof makes it cancellable.
    [[nodiscard]] bool cancel_withheld_for_proof(const std::string& trade_id) const;

    /// [review #171 round 15] How prove_fill_on_chain()'s lookups went.
    enum class ProofLookup : std::uint8_t {
        Answered,  ///< none failed: the verdict is the answer's
        Refused,   ///< the node or wallet refused this request because a coin
                   ///< it names is not in its store
                   ///< (coin_lookup_refusal_is_offer_local).  This offer's
                   ///< alone.
        Failed,    ///< it could not answer: a transport failure, a reply that
                   ///< could not be read, or [round 16] a refusal of every
                   ///< request, such as a wallet not synced.  The next lookup
                   ///< would fail the same way, so detect_fills asks nothing
                   ///< more that call.
        NothingToAsk, ///< [review #172] the trade record gives the proof nothing
                      ///< to ask: no readable maker coin, or every maker coin
                      ///< spent together with no settlement coin or requested
                      ///< amount to look for.  No retry can change that.
    };

    /// Ask the chain what a CONFIRMED trade record's maker coins prove
    /// (execution::prove_fill).  Never throws and never logs: a failure is
    /// FillProof::Unknown, with the reason in `failure` for the caller's
    /// rate-limited line, and `lookup` set to how the lookup failed.  It is
    /// left alone when none did.
    asio::awaitable<FillProofResult> prove_fill_on_chain(const json& trade_record,
                                                         std::string& failure,
                                                         ProofLookup& lookup,
                                                         bool& asked_node);

    /// A CONFIRMED offer whose proof is not Settled: log it and, when the
    /// proof is a Dead verdict at confirmation depth, stop tracking it and
    /// report it in last_dead_offers_.  Otherwise record the proof in
    /// fill_proof_deferrals_.  Books nothing, ever.  [review #172]
    /// `wallet_status` is what the wallet reports now, for the logs and the
    /// dead-offer record: CONFIRMED, PENDING_CANCEL for an offer dead at
    /// depth under a cancel that may never land, or the cancel status a held
    /// offer shows while its re-proof is deferred.
    void handle_unproven_fill(const std::string& trade_id, const PendingOffer& po,
                              const FillProofResult& proof, const std::string& failure,
                              bool from_node, std::uint64_t claimed_height,
                              BlockHeight current_block,
                              std::string_view wallet_status = "CONFIRMED");

    /// [S46 2026-09-02] Result of the DB -> wallet leg of the most recent
    /// startup_reconcile().  See last_db_leg().
    StartupDbLeg db_leg_;

    /// [S14] See last_wallet_pending_cancel().
    std::vector<WalletPendingCancelRecord> wallet_pending_cancel_{};

    /// [S14] Put a wallet trade record into State: parsed when possible,
    /// otherwise with minimal metadata so its coins are not locked
    /// invisibly.  Returns true when the record parsed.  No RPC.
    bool adopt_wallet_record(const std::string&    trade_id,
                             const nlohmann::json& record,
                             BlockHeight           current_block);

    /// Probe-only admission mirror of xch_ledger_admits, run against a
    /// COPY of the cycle ledger by the ladder preflight: same charges,
    /// no logging, no flag side effects.
    [[nodiscard]] bool xch_ledger_probe_admits(CoinLockLedger&   probe,
                                               const json&       offer_dict,
                                               const PairConfig& pair,
                                               Side              side) const;

    /// Cancel forwarders that charge the cycle ledger for the fee coin a
    /// cancellation locks (review: cancels run after the cycle snapshot,
    /// so without this the ledger overstates the free pool).  Charged
    /// before the RPC: a failed cancel over-counts, which is the
    /// conservative direction.
    /// The trade id of an offer that landed AFTER the stop, or empty.
    ///
    /// Empty is not a logging inconvenience: it is a created offer that
    /// cannot be individually cancelled, resting in a book the bulk cancel
    /// has already enumerated. So this ESCALATES on the way out rather than
    /// returning a quiet empty string -- operationally it is the same
    /// incident as a cancel that failed, and the only difference is that we
    /// never got far enough to attempt one.
    ///
    /// It also type-checks before converting. `get<std::string>()` on a
    /// non-string throws nlohmann::type_error, and every call site tested
    /// only that the KEY was present.
    ///
    /// `what` names the path ("fallback", "merged") for the operator.
    std::string late_trade_id(const json& result, const std::string& what);

    asio::awaitable<json> cancel_offer_charged(const std::string& trade_id,
                                               std::uint64_t      fee,
                                               bool               secure);
    /// [BULKCANCEL 2026-09-11] `n_offers` is not cosmetic.  The wallet
    /// charges batch_fee ONCE PER BATCH, so a bulk cancel of n offers really
    /// spends batch_fee * ceil(n / kCancelOffersSingleBatchSize) -- ONE batch
    /// for any book of up to that many offers [BULKCANCEL-B 2026-09-13].
    /// Reserving one fee for a sweep that spans batches under-reserves XCH,
    /// which is the 2026-08-23 zero-spendable incident's exact shape.
    asio::awaitable<json> cancel_offers_charged(std::uint64_t fee,
                                                bool          secure,
                                                std::int64_t  n_offers);

    CoinLockLedger xch_cycle_ledger_;
    bool           xch_ledger_refusal_logged_{false};
    /// True when the ledger refused a side during the current post_quotes
    /// call.  The T5-08 asymmetric guard treats it like reserve_breached,
    /// exempting the surviving side from cancellation -- but only when
    /// that survivor buys XCH.  Buy-XCH offers are cap-exempt yet
    /// floor-checked, so they can also be refused and set this flag; a
    /// surviving spend side is never exempted (review rounds 3 and 9).
    bool           xch_ledger_suppressed_{false};

    // -- Internal helpers ---------------------------------------------------

    /**
     * @brief Build the wallet RPC offer_dict for a single tier.
     *
     * Maps wallet IDs to signed mojo amounts:
     *   - Negative value = we are offering (spending) this asset.
     *   - Positive value = we are requesting (receiving) this asset.
     *
     * For a bid (we buy base): offer quote (negative), request base (positive).
     * For an ask (we sell base): offer base (negative), request quote (positive).
     *
     * @param pair   Pair configuration (asset IDs -> wallet IDs resolved
     *               via the wallet_id_map_).
     * @param tier   Tier quote with side, price, and size.
     * @return JSON object suitable for create_offer_for_ids.
     */
    json build_offer_dict(const PairConfig& pair,
                          const TierQuote&  tier) const;

    /**
     * @brief [T7-10] Create a single merged offer for all same-side tiers.
     *
     * Sums the mojo amounts across tiers for each wallet ID, producing one
     * aggregate offer per side.  All constituent tiers are tracked with the
     * same offer ID in shared State.  Falls back to individual creation on
     * RPC failure.
     *
     * @param pair          Pair configuration (asset IDs).
     * @param tiers         Same-side tier quotes to merge.
     * @param block_height  Current block height for PendingOffer stamping.
     * @return Number of tiers successfully posted (0 or tiers.size()).
     */
    asio::awaitable<int> post_merged_side(
        const PairConfig&              pair,
        const std::vector<TierQuote>&  tiers,
        BlockHeight                    block_height);

    /**
     * @brief Submit bech32m offer text to the dexie aggregator API.
     *
     * Posts to the dexie /v1/offers endpoint for cross-platform visibility.
     * Non-critical: failures are logged but do not abort offer creation
     * (the offer is already valid on-chain).
     *
     * @param offer_text  Bech32m-encoded offer string.
     * @param posting     Which offer this is ("XCH/DBX Bid tier 4"), for the
     *                    [dexie-too-many-inputs] warning.  By value: this is
     *                    a coroutine.
     * @return Dexie's offer id on success, empty string on any error.
     *         The id MUST be retained on the PendingOffer: the dexie
     *         orderbook reports our resting offers under it, and own-offer
     *         exclusion in the arbitrage taker matches on it.  Discarding it
     *         (as this did until 2026-07-30) leaves the taker able to trade
     *         against the bot's own offers.
     */
    asio::awaitable<std::string> submit_to_dexie(const std::string& offer_text,
                                                 std::string        posting);

    /**
     * @brief One-time initialisation of the asset-to-wallet-ID cache.
     *
     * Called lazily on the first post_quotes() invocation.  Queries
     * get_wallets() and populates wallet_id_map_.
     */
    asio::awaitable<void> init_wallet_id_map();

    // -- Member data --------------------------------------------------------

    /// Wallet RPC client (shared -- may be used by CoinManager too).
    std::shared_ptr<rpc::ChiaWalletRPC> wallet_;

    /// Dexie REST client for cross-platform offer aggregation (optional).
    /// May be nullptr if Dexie submission is disabled.
    std::shared_ptr<rpc::DexieClient> dexie_client_;

    /// Global mutable state (positions, pending offers, market snapshots).
    std::shared_ptr<State> state_;

    /// Strategy configuration (tier_spacing_bps, tier_size_pct, etc.).
    StrategyConfig strategy_cfg_;

    /// Risk configuration (soft_limit, min_profit_margin, etc.).
    RiskConfig risk_cfg_;

    /// Dexie API configuration (base URL, rate limits).
    DexieConfig dexie_cfg_;

    /// Per-component logger (spdlog).
    std::shared_ptr<spdlog::logger> logger_;

    /// Cache: asset_id -> wallet_id.  Populated once via init_wallet_id_map().
    std::unordered_map<AssetId, std::int64_t> wallet_id_map_;

    /// Flag indicating whether wallet_id_map_ has been initialised.
    bool wallet_ids_resolved_{false};

    // -- detect_fills poll throttling ([WALLET-LOAD 2026-08-04]) -------------

    /// Consecutive detect_fills polls that saw an offer still
    /// PENDING_ACCEPT, keyed by offer id.  Reaching
    /// detect_fills_backoff_polls demotes the offer to
    /// every-Kth-heartbeat polling; entries are erased when the offer
    /// leaves PENDING_ACCEPT, leaves State, or re-enters striking
    /// distance.
    std::unordered_map<std::string, std::uint32_t> fill_poll_pending_counts_;

    /// Monotonic detect_fills invocation counter (the "heartbeat index"
    /// of the poll backoff schedule).  [FILL-PROOF, review #171 round 4] Also
    /// the call a fill proof belongs to: a proof is fresh only while no later
    /// call has started (execution::live_offer_cancellable).
    std::uint64_t fill_poll_heartbeat_{0};
    /// [review #171 round 19] The block the latest detect_fills call ran at.
    /// cancel_all judges a Dead proof's depth against it; an older block only
    /// makes that stricter, and none (0) makes no Dead proof final.
    BlockHeight latest_fill_poll_block_{0};

    /// [REVIVE2 2026-10-22] See set_retire_pair_filter().
    const std::unordered_set<std::string>* retire_only_pairs_{nullptr};

    /// [S70] Block of retire_expired_offers' last WARN.  A wallet that cannot
    /// supply a TRUSTED chain clock -- no answer, or a full-node peer this
    /// host does not run -- fails the same way every heartbeat while any
    /// offer waits past its expiry; the repeats go to debug
    /// (execution::expiry_warn_due), so the log says it once per ~30 min.
    BlockHeight expiry_warned_block_{0};

    /// Per-pair rebalance baselines for trigger evaluation.
    std::unordered_map<std::string, RebalanceSnapshot> rebalance_baselines_;

    /// Dynamic fee override.  Initialised from strategy_cfg_.offer_fee_mojos;
    /// updated at runtime by set_dynamic_fee() from the engine's FeeTracker.
    std::uint64_t current_fee_mojos_;

    /// [S67] Class-aware cancel fees; inert until set_cancel_fees().
    bool          cancel_fees_active_{false};
    std::uint64_t cancel_fee_xch_mojos_{0};
    std::uint64_t cancel_fee_cat_mojos_{0};

    /// [S67] sent_to fee refusals seen by prune_stuck_transactions and not
    /// yet taken, and the transaction names already counted (bounded).
    std::uint32_t fee_rejections_seen_{0};
    std::unordered_set<std::string> fee_rejections_reported_;

    /// [review #163 r9] Mojos the wallet ACCEPTED for secure per-offer cancels
    /// since take_cancel_fees_accepted() was last called; saturating.
    std::uint64_t cancel_fees_accepted_{0};

    std::function<void(const std::string&, std::uint64_t)> cancel_observer_;
    std::function<bool()> abort_predicate_;

    /// [S74 / review #165, round 4] set_stop_creating_predicate(). Checked
    /// before every create and nowhere else: unlike abort_predicate_ it never
    /// cancels anything, so a keep stop can use it.
    std::function<bool()> stop_creating_predicate_;
    std::function<void(const std::string&)> escalate_;

    /// [S74 / review #165] set_posting_in_flight_flag(). Owned by the engine
    /// (Engine::posting_in_flight_); nullptr until it is wired.
    bool* posting_in_flight_flag_{nullptr};

    /// [S74 / review #165, round 4] set_create_outcome_unknown_flag(). Owned
    /// by the engine (Engine::create_outcome_unknown_); nullptr until wired.
    bool* create_outcome_unknown_flag_{nullptr};
    /// [ORPHAN-SWEEP] See create_no_answer_count().
    std::uint64_t create_no_answer_count_{0};
    /// [DEAD-ROW] See last_prune_held().
    bool last_prune_held_{false};

    /// Record that a create FAILED without proving the wallet made no offer.
    ///
    /// Called from every create's transport-error handler. Sets the engine's
    /// flag (above) only when rpc::request_possibly_submitted says the request
    /// may have reached the handler; a connect or TLS failure never wrote the
    /// request, so it leaves the flag alone. Sends nothing, waits for nothing.
    void note_create_outcome_unknown(const rpc::ChiaRPCTransportError& e,
                                     const std::string& pair_name,
                                     const char*        context);

    /// O(1) lookup: pair_name -> PairConfig.  Populated once in the
    /// constructor from AppConfig::pairs so that evaluate_rebalance()
    /// can resolve base/quote asset IDs without an external parameter.
    /// ISO/IEC 5055: deterministic lookup, value-copy avoids dangling refs.
    std::unordered_map<std::string, PairConfig> pair_config_map_;

    // -- Configuration constants derived from strategy params ----------------

    /// Price deviation threshold for rebalance trigger (fraction, e.g. 0.02).
    static constexpr double kPriceDeviationThreshold = 0.02;

    /// Inventory skew threshold for rebalance trigger (fraction, e.g. 0.60).
    static constexpr double kInventorySkewThreshold  = 0.60;

    /// Time decay threshold in blocks (~69 blocks = 1 hour at 52 s/block).
    static constexpr BlockHeight kTimeDecayBlocks    = 69;

    /// Volume spike multiplier (3x average triggers rebalance).
    static constexpr double kVolumeSpikeMultiplier   = 3.0;

    /// Volatility spike multiplier (2x 7-day average triggers rebalance).
    static constexpr double kVolSpikeMult            = 2.0;

    /// [T5-01] Selective refresh: fractional price deviation threshold.
    /// Adverse deviations (bid too high / ask too low) trigger staleness at
    /// this threshold.  Favorable deviations (bid drifted lower / ask drifted
    /// higher) make the offer more conservative, so [S33] refreshes them only
    /// past kFavorableDriftMultiplier x the TIER-SCALED threshold
    /// (cross_guard.hpp) -- that multiplier applies to the scaled value, not
    /// to this tier-0 base.
    /// Set to 1.0% adverse deviation for tier 0 (innermost).  Outer
    /// tiers apply a wider threshold scaled by kTierThresholdScale.
    /// [v0.7.47] Raised 0.005 -> 0.010 after live audit showed 49/50
    /// XCH/wUSDC.b offers cancelled at 1.26-1.54% deviation while
    /// competitiveness averaged 8.2/10 -- offers were dying just before
    /// they could fill in a trending market (XCH +12% over 3 days).
    static constexpr double kSelectiveRefreshThreshold = 0.010;

    /// Hard crossing threshold: if an offer's *adverse* deviation is
    /// this large the offer has likely crossed the mid-price and must
    /// be cancelled urgently regardless of other considerations.
    static constexpr double kCrossedMidThreshold = 0.02;

    // -- Cancel-reduction parameters ------------------------------------------

    /// Per-tier scaling factor for the adverse-deviation threshold.
    /// Effective threshold = kSelectiveRefreshThreshold × (1 + tier × scale).
    ///   tier 0 → 1.00%   tier 1 → 1.50%   tier 2 → 2.00%   tier 3 → 2.50%
    /// Outer tiers are further from mid-price and tolerate more movement.
    static constexpr double kTierThresholdScale = 0.5;

    /// Minimum offer age (in blocks) before price-deviation cancellation
    /// is considered.  Very young offers are protected from cancel churn
    /// because the round-trip fee (cancel + recreate) exceeds the adverse
    /// selection risk for small deviations.  Crossed-mid is still urgent.
    /// [v0.7.47] Raised 6 -> 12 (~10 min @ 52s blocks) so newly posted
    /// offers have a real chance to fill before adverse-cancel logic
    /// pulls them.
    static constexpr BlockHeight kMinRefreshAgeBlocks = 12;

    /// Gentler adverse-deviation threshold applied between soft and hard
    /// TTL.  Only refresh if the offer has adversely drifted by more than
    /// this fraction.  Must be ≥ the reservation_mid max_deviation_pct
    /// (typically 2%) to avoid false expiry from model+clamp noise.
    static constexpr double kSoftTtlAdverseThreshold = 0.02;

    /// [v0.7.37] Size-based staleness: if a pending offer's size is more
    /// than kSizeStaleThreshold × the new optimal size, treat it as stale.
    /// This catches over-allocation after the market allocator reshuffles
    /// capital fractions.  2.0 = pending offer is ≥ 2× the new optimal.
    static constexpr double kSizeStaleThreshold = 2.0;
};

}  // namespace xop::execution

#endif  // XOP_EXECUTION_OFFER_MANAGER_HPP
