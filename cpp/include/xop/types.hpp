// types.hpp -- Core type definitions for XOPTrader CHIA market-making bot.
// Header-only. All monetary values expressed in mojos (int64_t) to prevent
// floating-point drift.  1 XCH = 10^12 mojos.
//
// Compliant with:
//   ISO/IEC 27001:2022  (secure coding -- no implicit conversions on monetary)
//   ISO/IEC 5055        (no unchecked arithmetic on critical paths)
//   ISO/IEC 25000       (clear naming, minimal coupling)

#ifndef XOP_TYPES_HPP
#define XOP_TYPES_HPP

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <chrono>

namespace xop {

// ---------------------------------------------------------------------------
// Fundamental aliases
// ---------------------------------------------------------------------------

/// Smallest indivisible unit on the Chia blockchain.
/// 1 XCH = 10^12 mojos.  int64_t range covers +/- 9,223 XCH which is well
/// beyond the capital ceiling described in the strategy document ($30K at
/// ~$2.70/XCH = ~11,111 XCH).
using Mojo = std::int64_t;

/// Conversion constant: mojos per whole XCH.
inline constexpr Mojo kMojosPerXch = 1'000'000'000'000LL;

/// [S67 review #163 r6] An UNSIGNED mojo amount as a Mojo, saturating at
/// INT64_MAX instead of wrapping to a negative.
///
/// WHY THIS EXISTS AND WHY A BARE CAST IS NOT ENOUGH.  Fees cross this repo as
/// std::uint64_t (FeeTracker, OfferManager::current_fee_mojos_, the wallet RPC
/// layer) and are spent as Mojo.  The repo is C++20, so an out-of-range
/// uint64 -> int64 conversion is WELL-DEFINED MODULAR WRAP, not UB -- there is
/// no sanitiser, no warning and no platform divergence to catch it, just a
/// silent negative.  And a negative mojo amount is worse than a large one,
/// because every guard downstream is written to ignore it rather than to
/// refuse: CoinLockLedger::clamp_need() maps a negative fee to 0 and then
/// returns early on `need == 0`, and execution::ask_take_cost() and
/// execution::add_same_wallet_fee() both return the cost unchanged on
/// `same_wallet_fee <= 0`.  Each is individually reasonable and each turns a
/// wrapped fee into a safety check that cannot see a spend the wallet is about
/// to make -- a fail-open, in three different places, from one cast.
///
/// Saturating is the conservative direction at every one of those sinks: an
/// INT64_MAX need is covered by no coin (the ledger refuses the lock, or
/// drains the pool on the unconditional path) and an INT64_MAX cost exceeds
/// every balance (decide_funding declines).  Too expensive to do is the right
/// answer to a fee too large to represent; free is not.
[[nodiscard]] constexpr Mojo to_mojo_saturating(std::uint64_t value) noexcept
{
    constexpr std::uint64_t kMax =
        static_cast<std::uint64_t>(std::numeric_limits<Mojo>::max());
    return (value >= kMax) ? std::numeric_limits<Mojo>::max()
                           : static_cast<Mojo>(value);
}

static_assert(to_mojo_saturating(0U) == 0);
static_assert(to_mojo_saturating(5'000'000U) == 5'000'000);
// The value the fee controller now emits round-trips unchanged...
static_assert(to_mojo_saturating(9'223'372'036'854'775'807ULL)
              == std::numeric_limits<Mojo>::max());
// ...and the one it used to emit saturates instead of becoming INT64_MIN.
static_assert(to_mojo_saturating(9'223'372'036'854'775'808ULL)
              == std::numeric_limits<Mojo>::max());
static_assert(to_mojo_saturating(
                  std::numeric_limits<std::uint64_t>::max())
              == std::numeric_limits<Mojo>::max());
// The property that matters at every call site: never negative.
static_assert(to_mojo_saturating(9'223'372'036'854'775'808ULL) > 0);

// ---------------------------------------------------------------------------
// quote_mojos_for -- canonical conversion from (size_base_mojos, price_pseudo)
//                    to quote-asset mojos.
//
// Engine pseudo-unit convention (must stay in sync with
// offer_manager.cpp::build_offer_dict and engine.cpp realised-PnL):
//
//   price_pseudo = (quote_units_per_base_unit) * kMojosPerXch
//   size_base    = base_units * base_mojos_per_unit
//
// Therefore the corresponding quote-asset mojo amount is:
//
//   quote_mojos = size_base * price_pseudo * quote_denom
//               / (base_denom * kMojosPerXch)
//
// This single helper is the ONLY place this formula should be written so
// that the v0.7.45 1e9-inflation bug (missing quote_denom / base_denom
// factor) cannot recur.  Test coverage lives in tests/test_pnl_units.cpp.
//
// Returns 0 when any denominator is non-positive (defensive).
// Computation is in double to avoid int64 overflow at realistic scales
// (numerator can reach ~1e25 for XCH/CAT pairs).
// ---------------------------------------------------------------------------
inline double quote_mojos_for(double size_base_mojos,
                              double price_pseudo,
                              double base_denom,
                              double quote_denom) noexcept
{
    if (base_denom <= 0.0 || quote_denom <= 0.0) return 0.0;
    const double denom = base_denom * static_cast<double>(kMojosPerXch);
    if (denom <= 0.0) return 0.0;
    return size_base_mojos * price_pseudo * quote_denom / denom;
}

// ---------------------------------------------------------------------------
// affordable_base_mojos -- how many BASE-asset mojos a quote-mojo amount can
//                          buy at the current mid.
//
//   base_mojos = (quote_mojos / quote_denom) / market_mid * base_denom
//
// where market_mid is quote units per base unit (plain, NOT pseudo-price).
//
// This is the ONLY place this conversion should be written.  It exists
// because Step 7 had the inverse-direction twin of the v0.7.45 bug: the XCH
// fee reserve (1e12-scale XCH mojos) was subtracted RAW from bid pools
// denominated in BASE mojos (1e3/unit on CAT-base pairs), zeroing the pool
// every heartbeat on any CAT-base/XCH-quote pair and leaving the sizing
// model inert (TODO.md S3).  The v0.7.38 XCH wallet cap on the same branch
// compared the same mismatched units and could never fire.
//
// Availability contract (safety-critical -- see the round-3/4 review):
//   * try_affordable_base_mojos: nullopt = unavailable (no mid, non-finite
//     input, or an int64-overflowing -- effectively unlimited -- cap);
//     callers SKIP their cap.  A present value, INCLUDING 0, is a genuine
//     cap and must be applied.
//   * affordable_base_mojos: convenience collapse (unavailable -> 0) for
//     call sites whose skip-vs-zero distinction is handled elsewhere.
//   * reserve_base_mojos: 0 = unavailable (skip the subtraction); an
//     int64-overflowing reserve exceeds every pool and SATURATES.
// Computation in double; rounding policy is explicit per public helper
// (affordability floors, reserves ceil).
// ---------------------------------------------------------------------------
namespace detail {
// Shared core: quote mojos -> base mojos at the mid, UNROUNDED, with the
// validity/overflow envelope.  Negative return means "unavailable".
// float rounding of the result is a POLICY decision made per caller.
inline double base_mojos_at_mid(double quote_mojos,
                                double quote_denom,
                                double market_mid,
                                double base_denom) noexcept
{
    // Non-finite INPUTS must read as unavailable before any arithmetic:
    // market_mid == +inf divides a finite quote to a clean 0.0, which no
    // result check can tell from a genuine zero cap.
    if (!std::isfinite(quote_mojos) || !std::isfinite(quote_denom)
        || !std::isfinite(market_mid) || !std::isfinite(base_denom)) {
        return -1.0;
    }
    if (quote_denom <= 0.0 || base_denom <= 0.0 || market_mid <= 0.0) {
        return -1.0;
    }
    const double quote_units = quote_mojos / quote_denom;
    const double result = (quote_units / market_mid) * base_denom;
    if (!std::isfinite(result) || result < 0.0) {
        return -1.0;
    }
    // NOTE: an int64-overflowing result is returned RAW.  Overflow means
    // opposite things to the two public helpers -- an overflowing CAP is
    // effectively unlimited (skip it), an overflowing RESERVE exceeds
    // every representable pool (saturate and empty the pool) -- so the
    // range decision belongs to them, not here.
    return result;
}
}  // namespace detail

/// How many base mojos the quote amount can actually fund -- FLOORS, so a
/// cap derived from it never admits a mojo the wallet cannot back.
///
/// nullopt means the conversion is UNAVAILABLE (no mid, or the result
/// overflows int64 -- an effectively unlimited cap): the caller must SKIP
/// its cap rather than treat it as zero.  A present value of 0 is a
/// legitimate zero cap (the budget funds less than one base mojo) and MUST
/// be applied -- conflating the two is how a floor-raised pool survives on
/// fee-reserve money.
inline std::optional<Mojo> try_affordable_base_mojos(
    double quote_mojos,
    double quote_denom,
    double market_mid,
    double base_denom) noexcept
{
    const double result = detail::base_mojos_at_mid(
        quote_mojos, quote_denom, market_mid, base_denom);
    // Out-of-range = effectively unlimited cap = unavailable: skipping is
    // the only honest move (floor/cast past int64 is UB anyway).  The
    // double conversion of int64 max rounds UP, so >= is exact.
    if (result < 0.0
        || result >= static_cast<double>(
               std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    return static_cast<Mojo>(std::floor(result));
}

/// Convenience form for call sites whose skip-vs-zero distinction is
/// handled elsewhere: unavailable collapses to 0.
inline Mojo affordable_base_mojos(double quote_mojos,
                                  double quote_denom,
                                  double market_mid,
                                  double base_denom) noexcept
{
    return try_affordable_base_mojos(
        quote_mojos, quote_denom, market_mid, base_denom).value_or(Mojo{0});
}

/// The base-mojo size of a quote-side reserve -- CEILS, so a holdback
/// derived from it never under-reserves by a fractional mojo.  0 means
/// "conversion unavailable, skip the subtraction" (a no-mid pair is
/// already cleared by the no-order-book guard before posting).
inline Mojo reserve_base_mojos(double quote_mojos,
                               double quote_denom,
                               double market_mid,
                               double base_denom) noexcept
{
    const double result = detail::base_mojos_at_mid(
        quote_mojos, quote_denom, market_mid, base_denom);
    if (result < 0.0) return Mojo{0};
    // A VALID conversion that overflows Mojo means the reserve exceeds
    // every representable pool: SATURATE so the subtraction empties the
    // pool.  Mapping it to 0 would skip the subtraction entirely --
    // the exact opposite of "never under-reserve".
    if (result >= static_cast<double>(
            std::numeric_limits<std::int64_t>::max())) {
        return std::numeric_limits<Mojo>::max();
    }
    return static_cast<Mojo>(std::ceil(result));
}

// ---------------------------------------------------------------------------
// tiers_within_budget -- how many leading tiers a budget can fund.
//
// Given per-tier costs (in the budget's asset, ladder order: tightest
// first) and a budget, returns the count of leading tiers whose cumulative
// cost fits.  Exists because the min-size up-scale pass runs AFTER the
// wallet caps and can enlarge tiers past them: the ladder trim that
// re-enforces the budget uses this, and the "nonzero budget smaller than
// one minimum offer" regression lives at this level (that budget funds
// ZERO tiers -- the tier must be dropped, not enlarged past the cap).
// Negative costs (defensive) stop the scan.  Overflow-safe: the running
// total never exceeds budget, so `used > budget - c` cannot underflow for
// non-negative inputs.
// ---------------------------------------------------------------------------
inline std::size_t tiers_within_budget(const std::vector<Mojo>& costs,
                                       Mojo budget) noexcept
{
    if (budget < 0) return 0;
    Mojo used = 0;
    std::size_t n = 0;
    for (const Mojo c : costs) {
        if (c < 0 || used > budget - c) break;
        used += c;
        ++n;
    }
    return n;
}

/// Asset identifier.
/// "xch" for the native coin; 64-character lower-case hex string for CATs
/// (e.g. wUSDC, SBX, DBX).
using AssetId = std::string;

/// High-resolution wall-clock timestamp (UTC).
using Timestamp = std::chrono::system_clock::time_point;

/// Block height on the Chia blockchain (uint32 suffices for decades).
using BlockHeight = std::uint32_t;

// ---------------------------------------------------------------------------
// Side -- which side of the order book an order / fill belongs to.
// ---------------------------------------------------------------------------

enum class Side : std::uint8_t {
    Bid = 0,  // buy  -- we receive base, we pay quote
    Ask = 1   // sell -- we pay base, we receive quote
};

/// Human-readable label for logging.
inline const char* to_string(Side s) noexcept {
    return s == Side::Bid ? "Bid" : "Ask";
}

// ---------------------------------------------------------------------------
// OrderTier -- one level of the multi-tier offer ladder described in the
//              strategy document (section 11).
// ---------------------------------------------------------------------------

struct OrderTier {
    Mojo          price;       // price in mojos-per-unit of quote asset
    Mojo          size;        // quantity of base asset in mojos
    std::uint8_t  tier_index;  // 0-based tier (0 = tightest, 3 = widest)
};

// ---------------------------------------------------------------------------
// Quote -- a two-sided quotation produced by the strategy engine every block.
// ---------------------------------------------------------------------------

struct Quote {
    Mojo   bid_price;   // best bid price (mojos)
    Mojo   ask_price;   // best ask price (mojos)
    Mojo   bid_size;    // quantity offered on bid (mojos)
    Mojo   ask_size;    // quantity offered on ask (mojos)
    double spread_bps;  // spread in basis points (informational only --
                        //   derived from integer prices for display)
};

// ---------------------------------------------------------------------------
// Fill -- a confirmed trade originating from an accepted (taken) offer.
//         Recorded after the spend bundle settles on-chain.
// ---------------------------------------------------------------------------

struct Fill {
    std::string  offer_id;      // unique offer identifier (Chia spend-bundle hash)
    std::string  pair_name;     // e.g. "XCH/wUSDC"
    Side         side;          // whether this was our bid or ask
    Mojo         price;         // execution price (mojos)
    Mojo         size;          // filled quantity (mojos of base asset)
    BlockHeight  block_height;  // settlement block
    Timestamp    timestamp;     // wall-clock time of detection
    Mojo         fee_mojos{0};  // offer-creation fee (XCH mojos).  Captured at
                                // detection time from the tracked PendingOffer;
                                // the offer is removed from State immediately
                                // after detection, so a later State lookup
                                // always returns 0 (bug fixed 2026-07-30).
};

// ---------------------------------------------------------------------------
// MarketSnapshot -- latest view of a single trading pair's state, aggregated
//                   from on-chain data (dexie / TibetSwap) and CEX feeds.
// ---------------------------------------------------------------------------

struct MarketSnapshot {
    std::string  pair_name;    // e.g. "XCH/wUSDC"
    Mojo         mid_price;    // (best_bid + best_ask) / 2  (mojos)
    Mojo         best_bid;     // top-of-book bid (mojos)
    Mojo         best_ask;     // top-of-book ask (mojos)
    double       spread_bps;   // current spread in basis points
    Mojo         cex_mid;      // CEX reference mid-price (mojos, 0 if unavailable)
    Mojo         volume_24h;   // rolling 24-hour volume in mojos of base asset
    BlockHeight  last_block;   // block height at which this snapshot was taken
    Timestamp    updated_at;   // wall-clock time

    // [S20 2026-08-24] Valuation trust.  True only when the published mid
    // is backed by live evidence: it passed the plausibility gate AND rests
    // on a fresh, moving, dust-filtered two-sided book or a fresh CEX leg.
    // A last-trade print or a stale/one-sided book still PUBLISHES (quoting
    // logic may want it) but is not valuation grade.
    //
    // Consumers, precisely: asset_usd_pseudo_price requires grade when it
    // prices an asset from a live mid, so an ungraded pair falls back to the
    // equity carry; the P&L mark-to-market callback withholds an ungraded
    // mid, and PnLTracker then CARRIES the previous mark rather than zeroing
    // it.  Not every USD path is gated -- usd_per_xch and the par quote
    // conversions deliberately are not, since requiring grade there would
    // zero every USD figure whenever a filtered book went one-sided.
    // Defaults TRUE so hand-built snapshots (tests, tools) keep their
    // pre-S20 behaviour; MarketDataFeed::publish_snapshot always sets it.
    //
    // [QUIET-BOOK 2026-11-29] For a pair with pairs[].valuation_quiet_book,
    // also true for a QUIET book (unmoved past kMaxConfirmingPrintAge) that
    // is otherwise live and sits near its independent anchor. Readers that
    // need live evidence -- the peg-suspension observer, the revive loss
    // budget -- read mid_live_grade below instead.
    bool         mid_valuation_grade{true};

    // [QUIET-BOOK review] The strict grade: mid_valuation_grade without the
    // quiet-book allowance (a fresh, MOVING book or a fresh CEX leg). Same
    // default, for the same reason.
    bool         mid_live_grade{true};

    // [SYNTH 2026-10-22] The published mid rests on a revive pair's
    // SYNTHETIC quoting price (Dexie trades, crossed listings, an aged last
    // price) rather than on an observation. It is never valuation grade, and
    // the ungraded readers above -- the USD anchor fallback, the arbitrage
    // scans, the drift corrector -- must refuse it too: it exists so the pair
    // can quote, not to price anything else.
    bool         mid_synthetic{false};

    // [S20] Heartbeats since the dust-filtered book mid last moved by more
    // than 1 bp (PairState::dex_print_age).  0 also when never observed.
    std::int32_t dex_print_age{0};

    // [S20] Poll-age staleness verdict at publish time (PairState::is_stale;
    // previously computed and then dropped on the floor).
    bool         is_stale{false};

    // [SIDEQUALITY 2026-09-01] Per-SIDE agreement with the independent
    // anchor.  A book can be dislocated on ONE side only, and every
    // consumer here used to treat best_bid/best_ask as an atomic pair --
    // so nothing in the tree could express "the bid stack is honest and
    // the ask stack is junk".
    //
    // Live case that forced this (XCH/BYC, 2026-09-01, price is BYC per
    // XCH): the bid stack ran 1.5000 / 1.4283 / 1.4066 / 1.3793 -- every
    // level within 6.4% of the independently-solved 1.41022765 -- while
    // the ask stack sat at 4.9995 / 5.0000 / 9.7500 / 10.0000, i.e. 3.5x
    // to 7.1x the same anchor.  The "10,769 bps spread" that produced was
    // never a spread; it was an ABSENT ask side wearing one.  Consumers
    // that averaged the two (bbo_mid) or referenced the junk side
    // directly then suppressed the correctly-priced quote and anchored
    // the bid to a poisoned midpoint.
    //
    // These flags do NOT remove the offers.  Stripping a side here takes
    // dex_best_ask to 0, which walks compute_mid into Case 2 (a lone bid
    // is refused as a mid) and Case 3 (needs a fresh last trade, which a
    // silent pair does not have), publishing no mid at all -- Step 4 then
    // marks the quote invalid and the pair goes SILENT rather than
    // mispriced.  Flagging keeps the book intact and lets each consumer
    // choose its own reference, which is the reversible half of the same
    // idea.
    //
    // Default TRUE, matching mid_valuation_grade's convention: a side is
    // trusted unless something actively disqualified it, so hand-built
    // snapshots in tests and tools keep their previous behaviour.
    bool         bid_side_anchor_ok{true};
    bool         ask_side_anchor_ok{true};

    // The anchor the two flags above were measured against (quote per
    // base, same units as mid_price).  0 means no independent reference
    // was available this cycle, in which case BOTH flags stay true --
    // nothing was screened, so nothing may be disqualified.  Consumers
    // that re-reference away from a junk side need this value, and taking
    // it from the same struct guarantees they use the SAME number the
    // disqualification was computed from.
    Mojo         book_side_ref{0};

    // [PEGEDGE 2026-10-16] best_bid/best_ask were written by the dust-
    // filtered, third-party-only offers ingest (PairState::
    // bbo_from_filtered_book) and that ingest ran within stale_threshold.
    // The raw ticker that can overwrite them includes OUR OWN resting
    // offers. The asset-level peg watcher judges the book edge only when
    // this holds, so it never reads our own bid back as proof of par.
    //
    // Default FALSE, unlike the trust flags above: a hand-built snapshot
    // falls back to the mid observation, which is the pre-PEGEDGE
    // behaviour. MarketDataFeed::publish_snapshot always sets it.
    bool         touches_third_party{false};
};

// ---------------------------------------------------------------------------
// PendingOffer -- an outstanding offer we have posted and not yet settled or
//                 cancelled.  Tracked for lifecycle management (section 15).
// ---------------------------------------------------------------------------

struct PendingOffer {
    std::string  offer_id;         // unique offer identifier
    std::string  pair_name;        // trading pair
    Side         side;             // bid or ask
    Mojo         price;            // offer price (mojos)
    Mojo         size;             // offered quantity (mojos)
    std::uint8_t tier;             // which tier of the multi-tier ladder
    BlockHeight  created_at_block; // block at which the offer was broadcast
    Timestamp    created_at_ts;    // wall-clock creation time
    std::uint64_t fee_mojos{0};    // fee attached to this offer (mojos)
    bool         cancel_pending{false}; // cancel RPC sent; awaiting on-chain confirmation

    // [UNIQUE-REQUEST 2026-11-22] What the offer asks to be paid, to the mojo:
    // the asset id and its mojos, as this engine built it or, for an offer
    // read back from the wallet, as the wallet's summary gives it.  Empty and
    // 0 when the record does not say (an offer_log row from before these
    // fields): execution/unique_request.hpp then works it out from price and
    // size, which is exact for an offer this engine built.  For one adopted
    // from the wallet before v0.10.57 it is not: its price was the raw-mojo
    // ratio of the summary, without the assets' denominations
    // (execution/summary_offer.hpp).
    std::string  requested_asset{};
    Mojo         requested_mojos{0};

    // [WALLET-LOAD 2026-08-04] Distance-from-mid at POST time in bps
    // (TierQuote::spread_bps of the tier this offer was created from).
    // Feeds the detect_fills poll backoff's striking-distance reset:
    // polling relaxes only for offers the market is nowhere near.  0 =
    // unknown (adopted/legacy offers) -> the backoff never applies and the
    // offer is polled every heartbeat (fail-safe).
    double       post_spread_bps{0.0};

    // Dexie's own id for this offer, returned by POST /v1/offers.
    //
    // A DIFFERENT ID SPACE from offer_id: offer_id is the wallet trade id
    // ("0x" + 64 hex), while dexie ids are short base58 ("4zXHdGXizmGT").
    // The dexie orderbook feed reports our resting offers under THIS id, so
    // own-offer exclusion must match on it.  Comparing dexie ids against
    // wallet trade ids can never match, which let the arbitrage taker treat
    // the bot's own resting offers as counterparties (2026-07-30).
    // Empty when dexie submission failed or was skipped.
    std::string  dexie_id;

    // [S70 2026-09-20] The on-chain expiry (unix s) this offer VERIFIABLY
    // carries: the max_time the wallet echoed at creation, or the one its
    // trade record reports (execution::trade_record_max_time).  0 = none
    // verified -- the offer predates the feature, its echo failed, or it was
    // restored from offer_log and the wallet record has not been read back
    // yet -- and such an offer keeps the bot's own hard TTL.  Read only under
    // strategy.ttl_cancel_mode: expire.
    std::uint64_t expiry_max_time{0};
};

// ---------------------------------------------------------------------------
// CompetingOffer -- an offer on the order book from another market participant.
//                   Tracked to compute best_competing_bps for spread optimizer.
// ---------------------------------------------------------------------------

struct CompetingOffer {
    std::string  offer_id;         // unique offer identifier (from dexie API)
    std::string  pair_name;        // trading pair
    Side         side;             // bid or ask
    Mojo         price;            // offer price (mojos)
    Mojo         size;             // offered quantity (mojos)
    BlockHeight  first_seen_block; // block at which we first observed this offer
    BlockHeight  last_seen_block;  // most recent block where offer was present
    Timestamp    last_seen_ts;     // wall-clock time of last observation
};

// ---------------------------------------------------------------------------
// CompetitorMetrics -- aggregated statistics about competing market makers.
// ---------------------------------------------------------------------------

struct CompetitorMetrics {
    std::string  pair_name;              // trading pair
    std::size_t  num_competing_offers;   // total count of non-own offers
    double       best_competing_bid_bps; // best competing bid spread vs mid (bps)
    double       best_competing_ask_bps; // best competing ask spread vs mid (bps)
    double       best_competing_spread_bps; // tightest competing spread (bps)
    std::size_t  competing_depth_bids;   // number of competing bid offers
    std::size_t  competing_depth_asks;   // number of competing ask offers
    bool         new_competitor_detected; // true if first competitor seen this block
    Timestamp    last_updated;           // wall-clock time of last metric update
};

// ---------------------------------------------------------------------------
// WhaleTradeEvent -- a single large trade detected on the DEX that exceeds the
//                    whale-size threshold.  Whale trades create adverse-selection
//                    risk: the whale likely has an informational edge, so our
//                    quoted inventory on the opposite side may rapidly lose value.
// ---------------------------------------------------------------------------

struct WhaleTradeEvent {
    std::string  pair_name;        // trading pair, e.g. "XCH/wUSDC"
    Side         side;             // direction the whale traded (Bid = whale bought,
                                   //   Ask = whale sold)
    Mojo         size;             // trade size in mojos (base asset)
    double       size_pct_vol;     // size as a fraction of 24-hour volume (0-1)
    BlockHeight  block_height;     // block at which the trade was detected
    Timestamp    detected_at;      // wall-clock time of detection
};

// ---------------------------------------------------------------------------
// WhaleMetrics -- aggregated whale-activity statistics for a single trading pair.
//
// The strategy layer queries this to decide whether to widen spreads, reduce
// offer sizes, or pause quoting entirely until the market stabilises.
//
// Risks a whale creates:
//   1. Adverse selection: whale has superior information; our resting orders on
//      the opposite side are at risk of being taken at a loss.
//   2. Inventory imbalance: repeated fills on one side skew position dangerously.
//   3. Price impact: large trades can gap the mid-price, leaving our quotes stale.
//   4. Liquidation cascade: a whale sell can crater the price, wiping out all bids.
//
// Response encoded in spread_multiplier:
//   - 1.0: normal (no whale activity).
//   - 1.0 – whale_max_spread_multiplier: linearly scaled to number and size of
//     recent whale events in the tracking window.
// ---------------------------------------------------------------------------

struct WhaleMetrics {
    std::string  pair_name;             // trading pair
    std::size_t  events_in_window;      // whale trade events in the recent window
    Mojo         largest_trade_size;    // largest single whale trade seen in window
    double       spread_multiplier;     // recommended spread widening factor (>= 1.0)
    Side         dominant_side;         // direction of the most-recent whale event
    bool         is_active;             // true if at least one event in window
    BlockHeight  last_event_block;      // block of the most recent whale event
    Timestamp    last_updated;          // wall-clock time of last computation
};

// ---------------------------------------------------------------------------
// VpinBucket -- a single volume-synchronised bucket for the VPIN estimator.
//
// Reference: Easley, López de Prado & O'Hara (2012). "Flow Toxicity and
// Liquidity in a High-frequency World."  The Review of Financial Studies,
// 25(5), 1457–1493.
//
// VPIN partitions incoming volume into fixed-size "volume bars".  Within each
// bar the buy/sell imbalance is measured.  VPIN is the rolling mean of
// absolute imbalances over the most recent N bars, divided by the bar size.
// ---------------------------------------------------------------------------

struct VpinBucket {
    double buy_volume{0.0};    // buyer-initiated volume accumulated in this bar
    double sell_volume{0.0};   // seller-initiated volume accumulated in this bar
    bool   complete{false};    // true once total volume >= bucket_size
};

// ---------------------------------------------------------------------------
// VpinMetrics -- aggregated VPIN statistics for a single trading pair.
//
// The strategy layer reads VPIN ∈ [0, 1] as a continuous "flow toxicity"
// signal.  Values near 0 indicate balanced, uninformed flow; values near 1
// indicate heavily one-sided, likely informed flow.
// ---------------------------------------------------------------------------

struct VpinMetrics {
    std::string  pair_name;             // trading pair
    double       vpin;                  // VPIN estimate in [0, 1]
    std::size_t  complete_buckets;      // number of completed bars in the window
    double       buy_volume_pct;        // fraction of recent volume that is buys
    double       sell_volume_pct;       // fraction of recent volume that is sells
    Timestamp    last_updated;          // wall-clock time of last computation
};

// ---------------------------------------------------------------------------
// OfiMetrics -- Order Flow Imbalance metrics for a single trading pair.
//
// Reference: Cont, Kukanov & Stoikov (2014). "The Price Impact of Order Book
// Events."  Journal of Financial Econometrics, 12(1), 47–88.
//
// OFI aggregates signed changes at the best bid/ask into a single predictor
// of short-term price moves.  A persistently positive OFI signals buying
// pressure (price likely to rise); persistently negative signals selling
// pressure (price likely to fall).
// ---------------------------------------------------------------------------

struct OfiMetrics {
    std::string  pair_name;             // trading pair
    double       ofi;                   // raw OFI value (positive = buy pressure)
    double       normalized_ofi;        // OFI normalised to [-1, 1] range
    double       cumulative_ofi;        // cumulative OFI over the rolling window
    std::size_t  observations;          // number of book-change observations
    Timestamp    last_updated;          // wall-clock time of last computation
};

// ---------------------------------------------------------------------------
// AsymmetricMultipliers -- per-side spread multipliers derived from whale
// activity and order-flow direction.
//
// When a whale buys aggressively (dominant_side = Bid), the ask side faces
// higher adverse-selection risk, so the ask multiplier is raised while the
// bid multiplier is reduced (we still want to buy cheaply).  Vice versa for
// whale sells.
// ---------------------------------------------------------------------------

struct AsymmetricMultipliers {
    double bid_multiplier{1.0};   // spread widening factor for bid side
    double ask_multiplier{1.0};   // spread widening factor for ask side
};

// ---------------------------------------------------------------------------
// TierQuote -- a single level of the multi-tier offer ladder.
//
// Represents one offer on one side (bid or ask) at a specific distance from
// mid-price.  The execution layer maps each TierQuote to a create_offer_for_ids
// wallet RPC call, pre-splitting coins to match the size field.
//
// Unified definition: consumed by both the strategy layer (LiquidityEngine)
// and the execution layer (OfferManager).
// ---------------------------------------------------------------------------

struct TierQuote {
    std::uint8_t tier_index;   // 0-based tier (0 = tightest, N-1 = widest).
    Side         side;         // Bid (buy) or Ask (sell).
    Mojo         price;        // Offer price in mojos.

    // Offer quantity in BASE-ASSET MOJOS, on BOTH SIDES.
    //
    // [2026-09-02] THIS COMMENT USED TO SAY THE OPPOSITE FOR A BID, AND IT WAS
    // WRONG. It read:
    //
    //     - Bid (buy):  quote-asset mojos -- the capital we are willing to spend
    //     ...
    //     LiquidityEngine::build_ladder() sets bid size from available quote
    //     capital (`cap * size_frac`) ...
    //
    // Two things are wrong with that. First, `LiquidityEngine::build_ladder()`
    // DOES NOT EXIST -- the only occurrence of that name in the tree was the
    // citation itself. Second, the live producer is liquidity.cpp's tier loop,
    // where `bid_size = tier_size_for_pool(bid_pool)` and `bid_pool` derives
    // from `cap` == `avail_capital`, which engine.cpp states outright in its own
    // comment: "avail_capital is BASE-asset mojos (see the caps below)". So a
    // bid tier's size is BASE mojos, exactly like an ask's.
    //
    // WHY THIS MATTERED ENOUGH TO FIX. Three Step 7/Step 8 call sites in
    // engine.cpp pass this field to execution::quote_cost_for_ask, which now
    // takes a BaseMojos and therefore requires an explicit `BaseMojos{tq.size}`
    // wrap. A reader who trusted this comment would conclude those three wraps
    // were bugs and "correct" them into a REAL denomination error on the
    // exposure kill switch. The strong typedefs force the question at every such
    // site, which is how the stale comment surfaced; a wrap is a human judgement
    // the type system cannot check (see xop/util/denom.hpp, LIMIT 1), so the
    // documentation it rests on has to be right.
    //
    // NOTE, so the contradiction is not rediscovered as a "bug": OfferManager::
    // build_tier_ladder (offer_manager.cpp:1404) DOES implement the
    // quote-denominated convention this comment used to describe. It has no
    // callers anywhere in cpp/src, cpp/include or cpp/tests -- it is dead code.
    // The tree therefore contains both conventions, one live and one dead. Its
    // removal is deliberately NOT bundled into this type change.
    //
    // THE COUNTER-LEG. [2026-09-02] THE FORMULA WRITTEN HERE WAS DIMENSIONALLY
    // WRONG -- it divided by quote_denom -- AND THIS BLOCK IS THE SECOND
    // CORRECTION OF IT, so the derivation is spelled out rather than asserted.
    // It read:
    //
    //     Bid: quote_amount = size * price / quote_denom
    //     Ask: quote_amount = size * price / quote_denom
    //
    // What the code actually does. OfferManager::build_offer_dict
    // (offer_manager.cpp:2911-2939) calls xop::quote_mojos_for (types.hpp:59),
    // which is the ONE place the formula is allowed to be written:
    //
    //     quote_mojos = size * price * quote_denom / (base_denom * kMojosPerXch)
    //
    // DERIVATION, from the two conventions stated at the top of this file
    // (types.hpp:43-44):
    //
    //     size  = base_units * base_denom            [base mojos]
    //     price = (quote_units / base_unit) * kMojosPerXch   [pseudo-units]
    //
    //   so, unwinding each scaling in turn,
    //
    //     base_units  = size / base_denom
    //     rate        = price / kMojosPerXch         [quote_units per base_unit]
    //     quote_units = base_units * rate
    //                 = size * price / (base_denom * kMojosPerXch)
    //     quote_mojos = quote_units * quote_denom
    //                 = size * price * quote_denom / (base_denom * kMojosPerXch)
    //
    // quote_denom is therefore a MULTIPLIER (quote mojos per quote unit), and
    // the old text had it as a divisor with the base_denom and kMojosPerXch
    // factors missing entirely. On XCH/CAT that is not a rounding quibble: for
    // size = 1e12 (1 XCH), price = 5e10 (0.05 quote units per XCH),
    // base_denom = 1e12, quote_denom = 1e3, the correct amount is
    //
    //     1e12 * 5e10 * 1e3 / (1e12 * 1e12) = 50 quote mojos   (= 0.05 units)
    //
    // where the old text gives 1e12 * 5e10 / 1e3 = 5e19 -- high by 1e18, and
    // wrong in the direction that posts an offer paying eighteen orders of
    // magnitude too much. This comment was written to PREVENT the v0.7.45
    // 1e9-inflation defect (the missing quote_denom/base_denom factor, cited at
    // types.hpp:52) and as written it documented a worse version of it.
    //
    // THE TWO SIDES DIFFER IN ROUNDING, NOT IN FORMULA, and that is the part the
    // old text got accidentally right by writing the same expression twice:
    //
    //   Bid: we offer quote (negative), request `size` base (positive).
    //        quote_amount = ceil(quote_mojos_for(...))  -- round UP, so we offer
    //        at least enough quote to cover the base we asked for.
    //   Ask: we offer `size` base (negative), request quote (positive).
    //        quote_amount = floor(quote_mojos_for(...)) -- round DOWN, so we
    //        request conservatively and the offer stays attractive to takers.
    //
    // Both roundings go AGAINST us by one mojo, which is the only safe direction
    // for a maker; do not "simplify" them to a common llround.
    Mojo         size;

    double       spread_bps;   // Distance from mid-price in basis points
                               //   (informational, for logging and metrics).
};

// ---------------------------------------------------------------------------
// RebalanceReason -- bitmask-capable enumeration of conditions that trigger
//                    a full tier recalculation and offer refresh.
//
// Multiple reasons may be active simultaneously; use the bitwise operators
// to combine and test flags.  The engine logs the reason(s) for every
// rebalance cycle to support post-hoc analysis and parameter tuning.
// ---------------------------------------------------------------------------

enum class RebalanceReason : std::uint8_t {
    None           = 0,
    PriceMove      = 1 << 0,
    InventorySkew  = 1 << 1,
    TTLExpired     = 1 << 2,
    RegimeChange   = 1 << 3,
    CompetitorMove = 1 << 4,
    ForcedRefresh  = 1 << 5
};

/// Bitwise OR for combining rebalance reason flags.
inline RebalanceReason operator|(RebalanceReason a, RebalanceReason b) {
    return static_cast<RebalanceReason>(
        static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}

/// Bitwise AND for testing rebalance reason flags.
inline RebalanceReason operator&(RebalanceReason a, RebalanceReason b) {
    return static_cast<RebalanceReason>(
        static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
}

/// Convenience predicate: returns true if @p flag is set in @p composite.
inline bool has_reason(RebalanceReason composite, RebalanceReason flag) {
    return (composite & flag) != RebalanceReason::None;
}

}  // namespace xop

#endif  // XOP_TYPES_HPP
