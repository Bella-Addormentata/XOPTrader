// market_data.cpp -- Implementation of the multi-source market data aggregation
//                    layer for XOPTrader CHIA DEX market-making bot.
//
// Aggregation pipeline (executed once per block via refresh()):
//
//   ingest_dexie()           --+
//   ingest_block_height()    --+--> PairState --> compute_mid()
//   ingest_cex_reference()   --+                  compute_spread_bps()
//                                                 detect_stale()
//                                                 check_arbitrage()
//                                                 append_price_history()
//                                                 publish_snapshot() --> State
//
// Thread safety:
//   Independent shared_mutexes protect independent data maps.  Most methods
//   acquire at most one mutex (shared or exclusive) and release it before
//   returning.  The move assignment operator is an exception: it acquires
//   both this->mtx_ and other.mtx_ per map via std::scoped_lock, which
//   uses the C++17 deadlock-avoidance algorithm (try-and-back-off) to
//   prevent ABBA deadlock when two threads move-assign in opposite
//   directions (T3-23 fix).
//
// Monetary note:
//   Prices in this module use double (not mojos) because the aggregation
//   layer performs weighted averaging, basis-point arithmetic, and ratio
//   comparisons that are naturally expressed in floating point.  Conversion
//   to mojos happens in the execution layer (offer_manager) when creating
//   on-chain offers, preserving integer precision at the critical boundary.
//
// Compliant with:
//   ISO/IEC 27001:2022 -- no secrets; audit-quality logging of price updates
//   ISO/IEC 5055       -- no raw pointers, RAII locking, bounds-checked deque
//   ISO/IEC 25000      -- documented methods, single-responsibility
//   ISO/IEC JTC 1/SC 22 -- standard C++20, no undefined behaviour

#include "xop/execution/market_data.hpp"

#include "xop/execution/book_side_quality.hpp"
#include "xop/execution/mid_gate.hpp"
#include "xop/execution/orderbook_mid.hpp"
#include "xop/peg_registry.hpp"   // to_mojo_checked

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>          // std::scoped_lock (deadlock-avoidance, C++17)
#include <shared_mutex>
#include <utility>

namespace xop {

// =========================================================================
//  Anonymous helpers
// =========================================================================

namespace {

// -------------------------------------------------------------------------
// Is the last-trade print young enough to locate fair value?
//
// The print is the only leg of the published-mid blend that is history
// rather than a live quote, and dex_updated_at cannot answer this: it is
// re-stamped on every heartbeat, so it records when we last LOOKED.  The
// per-pair change-clock does, with one deliberate asymmetry -- a print we
// have never watched move has an UNKNOWN age, not a zero one, so it is
// refused.  Concretely the clock starts only when the REPORTED PRICE
// CHANGES: a pair that keeps trading at the same price never initialises it,
// so the fallback stays unavailable until the print MOVES -- not merely until
// the pair trades again.  That is the conservative side of a path which opens
// whenever no usable TWO-SIDED quote remains: an empty book, but equally a
// one-sided one: a mid is formed only from a two-sided book, so a lone
// resting side does not produce one.
// -------------------------------------------------------------------------
bool last_trade_is_fresh(const PairState& ps,
                         double max_age_sec) {
    if (max_age_sec <= 0.0) {
        return true;  // gate disabled, same convention as the other tapers
    }
    if (ps.last_trade_changed_at == Timestamp{}) {
        return false;  // never observed to move: age unknown
    }
    // Fractional seconds: duration_cast<seconds> truncates, so a 0.9 s age
    // read as 0 and passed a 0.5 s threshold.
    const auto age = std::chrono::duration<double>(
                         std::chrono::system_clock::now()
                         - ps.last_trade_changed_at)
                         .count();
    return age <= max_age_sec;
}

// -------------------------------------------------------------------------
// The order-book mid (a Stoikov micro-price: touch prices weighted by the
// opposite side's top-N cumulative depth) now lives in orderbook_mid.cpp as
// xop::compute_orderbook_mid().  It moved out of this anonymous namespace so
// that the invariant (best_bid <= mid <= best_ask), the spread-dependent
// blend toward the plain midpoint, and the degenerate/one-sided handling can
// be tested directly against adversarial books without standing up a feed.
// See xop/execution/orderbook_mid.hpp for the full rationale.
// -------------------------------------------------------------------------

// Maximum price deviation (in bps) for a competing offer to be considered
// non-outlier.  Offers further than this from the current reference price
// are rejected before they can influence ob_mid, filtered_best_bid/ask, or
// the competitive anchor.  Catches fat-finger / erroneous 10x-priced offers
// (e.g. $22.38 bid when market is $2.24 = ~8900 bps off).
constexpr double kOutlierPriceThresholdBps = 2000.0;  // 20%

// [S20 2026-08-24] The per-offer absurdity bound lives in mid_gate.hpp as
// midgate::offer_absurdity_ratio(), shared with the tests so the invariant
// "offer bound strictly wider than the gate band" is pinned against the
// real function rather than a copy of it.  See the header for why the two
// thresholds must differ.

// [S20] Maximum dex_print_age (heartbeats since the filtered book mid last
// moved by more than 1 bp) for a book to count as CONFIRMING evidence.  A
// frozen book is not a live market: BYC/wUSDC.b once held exactly 1.1030
// for 26+ consecutive snapshots (longest freeze 30.4 h) while reporting an
// age of zero seconds.
//
// Sizing, at the OBSERVED heartbeat cadence of ~17-21 s (not the nominal
// 52 s block time -- the engine polls faster than one heartbeat per
// block): 60 heartbeats is ~17-21 minutes.  This cutoff is load-bearing
// for three things at once -- book confirmation, valuation grade, and
// triangle-leg eligibility -- so erring short would disqualify genuinely
// quiet books from all three.  A wedged book is still caught long before
// the multi-hour freezes actually observed.
constexpr std::int32_t kMaxConfirmingPrintAge = 60;

// [S20 2026-08-24] Age in seconds; a huge value for the never-set epoch so
// every threshold comparison fails closed.
double age_seconds(Timestamp ts, Timestamp now) {
    if (ts == Timestamp{}) {
        return std::numeric_limits<double>::max();
    }
    return std::chrono::duration<double>(now - ts).count();
}

// [S20] Assemble the independent references available RIGHT NOW for one
// pair.  Freshness rules mirror each source's existing gate: CEX and AMM by
// their taper thresholds (<= 0 keeps the legacy always-fresh behaviour),
// the fair-value estimate by fair_value_max_age_sec, the engine-injected
// implied cross by the general stale threshold.  peg_target is static
// config, not a feed, so it carries no age.  Nothing here may read the
// pair's own book or published history -- independence is the whole point.
midgate::AnchorCandidates anchor_candidates(const PairState&        ps,
                                            const MarketDataConfig& cfg,
                                            Timestamp               now) {
    midgate::AnchorCandidates c;
    // [SYNTH] A synthetic quoting price is not independent evidence.
    if (ps.cex_mid > 0.0 && std::isfinite(ps.cex_mid) && !ps.cex_synthetic
        && (cfg.cex_freshness_threshold_sec <= 0.0
            || age_seconds(ps.cex_updated_at, now)
                   < cfg.cex_freshness_threshold_sec)) {
        c.cex_mid = ps.cex_mid;
    }
    if (ps.implied_cross > 0.0
        && ps.anchor_updated_at != Timestamp{}
        && now - ps.anchor_updated_at <= cfg.stale_threshold) {
        c.implied_cross = ps.implied_cross;
    }
    if (ps.amm_mid > 0.0
        && (cfg.amm_freshness_threshold_sec <= 0.0
            || age_seconds(ps.amm_updated_at, now)
                   < cfg.amm_freshness_threshold_sec)) {
        c.amm_mid = ps.amm_mid;
    }
    // Anchor on fair_value, NOT fair_value_estimate.
    //
    // ingest_fair_value keeps the raw estimate alive through an
    // Unavailable-by-sigma solve because "1.36 +- 467 bps" is still a
    // useful WIDTH instruction for quoting -- while zeroing fair_value so
    // that, in that method's own words, no caller can read a number we
    // have just declared untrustworthy.  A gate anchor is exactly such a
    // reader: it decides whether an honest published mid is refused and
    // which offers survive filtering, so it must use the value the solve
    // says is safe to clamp against, not the one it says is too shaky.
    //
    // Freshness mirrors get_fair_value_estimate: require a stamp, treat
    // max_age <= 0 as "expiry disabled" (documented and pinned by
    // FairValueTest.ZeroMaxAgeDisablesExpiry), inclusive boundary.  A bare
    // `age < max_age` rejected EVERY fair-value anchor under the valid
    // zero-means-disabled setting, since no age is below zero.
    if (ps.fair_value > 0.0
        && ps.fair_value_updated_at != Timestamp{}) {
        const double age = age_seconds(ps.fair_value_updated_at, now);
        if (cfg.fair_value_max_age_sec <= 0.0
            || age <= cfg.fair_value_max_age_sec) {
            c.fair_value_estimate = ps.fair_value;
        }
    }
    c.peg_target = ps.peg_target;
    return c;
}

}  // anonymous namespace

// =========================================================================
//  Construction / destruction / move
// =========================================================================

MarketDataFeed::MarketDataFeed(const MarketDataConfig& cfg,
                               State&                  state,
                               ArbitrageCallback       arb_cb)
    : config_{cfg}
    , state_{state}
    , arb_callback_{std::move(arb_cb)}
{
    spdlog::info("MarketDataFeed constructed: history_capacity={}, "
                 "arb_threshold_bps={:.1f}, stale_threshold={}min",
                 config_.price_history_capacity,
                 config_.arb_threshold_bps,
                 config_.stale_threshold.count());
}

MarketDataFeed::MarketDataFeed(MarketDataFeed&& other) noexcept
    : config_{other.config_}
    , state_{other.state_}
    , arb_callback_{std::move(other.arb_callback_)}
    , block_height_{other.block_height_.load(std::memory_order_relaxed)}
{
    // Move the maps under exclusive locks on the source.
    {
        std::unique_lock lock(other.mtx_pairs_);
        pairs_ = std::move(other.pairs_);
    }
    {
        std::unique_lock lock(other.mtx_history_);
        history_ = std::move(other.history_);
    }
    {
        std::unique_lock lock(other.mtx_arb_);
        latest_arb_ = std::move(other.latest_arb_);
    }
    {
        std::unique_lock lock(other.mtx_competitors_);
        // [review round 8] BOTH maps, or neither.  mtx_competitors_ guards a
        // PAIR of stores and get_competing_book() hands them out together;
        // moving the offers without the verdict that condemned them leaves
        // the destination holding a junk book whose quality entry is absent,
        // so get_competing_book() returns the struct defaults -- both sides
        // TRUSTED -- beside it.  That is the round-5 desync reached without
        // any fetch failure at all, and it is fail-open: the evidence is
        // dropped and the thing it condemned survives.
        competing_offers_       = std::move(other.competing_offers_);
        competing_book_quality_ = std::move(other.competing_book_quality_);
    }
    {
        std::unique_lock lock(other.mtx_competitor_metrics_);
        competitor_metrics_ = std::move(other.competitor_metrics_);
    }
    {
        std::unique_lock lock(other.mtx_whale_events_);
        whale_events_ = std::move(other.whale_events_);
    }
    {
        std::unique_lock lock(other.mtx_whale_metrics_);
        whale_metrics_ = std::move(other.whale_metrics_);
    }
    // Transfer VPIN volume-bar state (per-pair current bucket + completed bars).
    // ISO/IEC 5055: each map moved under its own mutex to prevent data races.
    {
        std::unique_lock lock(other.mtx_vpin_);
        vpin_state_ = std::move(other.vpin_state_);
    }
    // Transfer cached VPIN metrics (per-pair latest VPIN value).
    {
        std::unique_lock lock(other.mtx_vpin_metrics_);
        vpin_metrics_ = std::move(other.vpin_metrics_);
    }
    // Transfer OFI book-snapshot history (per-pair deque of snapshots).
    {
        std::unique_lock lock(other.mtx_ofi_);
        ofi_snapshots_ = std::move(other.ofi_snapshots_);
    }
    // Transfer cached OFI metrics (per-pair latest normalized OFI).
    {
        std::unique_lock lock(other.mtx_ofi_metrics_);
        ofi_metrics_ = std::move(other.ofi_metrics_);
    }
}

// Move assignment operator.
//
// FIX (T3-23): replaced sequential std::unique_lock pairs with
// std::scoped_lock which employs a deadlock-avoidance algorithm
// (try-and-back-off, per C++17 [thread.lock.algorithm]).  The previous
// implementation acquired this->mtx_ then other.mtx_ in fixed order,
// creating an ABBA deadlock when two threads simultaneously move-assign
// in opposite directions (thread 1: a=move(b), thread 2: b=move(a)).
//
// ISO/IEC 5055  -- eliminates CWE-833 (deadlock) via standard RAII locking.
// ISO/IEC 27001 -- deterministic lock acquisition; no unbounded blocking.
// ISO/IEC JTC 1/SC 22 -- uses C++17 std::scoped_lock; well-defined behaviour.
MarketDataFeed& MarketDataFeed::operator=(MarketDataFeed&& other) noexcept {
    if (this == &other) {
        return *this;
    }

    // HIGH-4 FIX: Acquire mtx_config_ before writing config_ to prevent a
    // data race with concurrent readers (e.g. detect_stale, check_arbitrage)
    // that read config_ under shared lock.  Uses std::scoped_lock for
    // deadlock-safe acquisition of both this and source config mutexes.
    // ISO/IEC 5055 -- CWE-362 (data race) elimination via RAII locking.
    // ISO/IEC 27001:2022 -- deterministic lock ordering; no unbounded blocking.
    {
        std::scoped_lock lock(mtx_config_, other.mtx_config_);
        config_ = other.config_;
    }
    // state_ is a reference -- cannot be reseated; both must reference the same State.
    // MEDIUM-6 FIX (partial): Protect arb_callback_ write under mtx_config_
    // to synchronise with concurrent readers in check_arbitrage().
    // ISO/IEC 5055 -- CWE-362 (data race) elimination.
    {
        std::scoped_lock lock(mtx_config_, other.mtx_config_);
        arb_callback_ = std::move(other.arb_callback_);
    }
    block_height_.store(other.block_height_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);

    // Each map is transferred under a std::scoped_lock that acquires both
    // the destination and source mutexes atomically using the C++17
    // deadlock-avoidance algorithm.  This prevents ABBA deadlock when two
    // threads move-assign MarketDataFeed objects in opposite directions.
    {
        std::scoped_lock lock(mtx_pairs_, other.mtx_pairs_);
        pairs_ = std::move(other.pairs_);
    }
    {
        std::scoped_lock lock(mtx_history_, other.mtx_history_);
        history_ = std::move(other.history_);
    }
    {
        std::scoped_lock lock(mtx_arb_, other.mtx_arb_);
        latest_arb_ = std::move(other.latest_arb_);
    }
    {
        std::scoped_lock lock(mtx_competitors_, other.mtx_competitors_);
        // [review round 8] BOTH maps, or neither -- see the move constructor.
        competing_offers_       = std::move(other.competing_offers_);
        competing_book_quality_ = std::move(other.competing_book_quality_);
    }
    {
        std::scoped_lock lock(mtx_competitor_metrics_, other.mtx_competitor_metrics_);
        competitor_metrics_ = std::move(other.competitor_metrics_);
    }
    {
        std::scoped_lock lock(mtx_whale_events_, other.mtx_whale_events_);
        whale_events_ = std::move(other.whale_events_);
    }
    {
        std::scoped_lock lock(mtx_whale_metrics_, other.mtx_whale_metrics_);
        whale_metrics_ = std::move(other.whale_metrics_);
    }
    // Transfer VPIN volume-bar state under deadlock-safe paired lock.
    {
        std::scoped_lock lock(mtx_vpin_, other.mtx_vpin_);
        vpin_state_ = std::move(other.vpin_state_);
    }
    // Transfer cached VPIN metrics.
    {
        std::scoped_lock lock(mtx_vpin_metrics_, other.mtx_vpin_metrics_);
        vpin_metrics_ = std::move(other.vpin_metrics_);
    }
    // Transfer OFI book-snapshot history.
    {
        std::scoped_lock lock(mtx_ofi_, other.mtx_ofi_);
        ofi_snapshots_ = std::move(other.ofi_snapshots_);
    }
    // Transfer cached OFI metrics.
    {
        std::scoped_lock lock(mtx_ofi_metrics_, other.mtx_ofi_metrics_);
        ofi_metrics_ = std::move(other.ofi_metrics_);
    }

    return *this;
}

MarketDataFeed::~MarketDataFeed() {
    spdlog::debug("MarketDataFeed destroyed");
}

// =========================================================================
//  Primary interface: refresh
// =========================================================================

void MarketDataFeed::refresh(const std::vector<std::string>& enabled_pairs) {
    // Acquire exclusive lock on pairs_ for the duration of the refresh.
    // This serialises writes but readers (get_mid_price, etc.) can proceed
    // concurrently between refresh calls.
    std::unique_lock lock(mtx_pairs_);

    const auto now = std::chrono::system_clock::now();
    const BlockHeight current_block = block_height_.load(std::memory_order_acquire);

    // [S20 2026-08-24] ONE config snapshot for the whole sweep, taken here
    // rather than per pair inside the loop: the struct copy is not free,
    // and every pair in a heartbeat should be judged against the same
    // configuration.  (The other snapshot sites in this file predate S20
    // and are left alone; see the lock-order note in the header.)
    const auto sweep_cfg = [&] {
        std::shared_lock lk(mtx_config_);
        return config_;
    }();

    for (const auto& pair_name : enabled_pairs) {
        PairState& ps = get_or_create_pair(pair_name);

        // Step 1-3: Data was already ingested via ingest_* methods.
        //           Update block height context.
        ps.last_block = current_block;

        // Step 4: Compute aggregated mid-price.
        bool synthetic_used = false;
        double dex_book_spread_bps = 0.0;
        ps.mid_price     = compute_mid(ps, &synthetic_used, &dex_book_spread_bps);
        ps.mid_synthetic = synthetic_used;

        // Step 4b: [S20 2026-08-24] Plausibility gate.  Runs BEFORE the
        // arbitrage check, price history append, and snapshot publish so a
        // rejected mid reaches none of them -- a refused publish is how
        // 187.461980 stays out of equity, the flash-crash window, and the
        // triangular-arb scan all at once.
        apply_mid_gate(ps, sweep_cfg);

        // Step 5: Compute spread -- of the FILTERED book only.
        //
        // [PR #159] A raw ticker BBO (bbo_from_filtered_book false: the
        // offers fetch failed this heartbeat, or competitor tracking is off)
        // includes our own resting offers.  Until #159 its sides were read
        // backwards, so an ordinary raw book looked crossed and this was 0.
        // Read correctly it would publish that self-inclusive width to every
        // spread_bps reader -- metrics and the snapshots table, the
        // spread-widening alert, the startup analyzer, the market allocator,
        // market-cross eligibility and the cross-stable arb cost.  0 is what
        // each of them already reads as "no two-sided third-party book".
        // apply_mid_gate measures the book's own width separately, so its
        // coherence test is unaffected.
        ps.spread_bps = ps.bbo_from_filtered_book
            ? compute_spread_bps(ps.dex_best_bid, ps.dex_best_ask)
            : 0.0;

        // Step 6: Detect staleness.
        //         A pair is stale if BOTH dex and cex timestamps are stale
        //         (or never updated).  If at least one source is fresh, the
        //         aggregated mid is still usable.
        const bool dex_stale = detect_stale(ps.dex_updated_at);
        const bool cex_stale = detect_stale(ps.cex_updated_at);
        ps.is_stale = dex_stale && (ps.cex_mid <= 0.0 || cex_stale);

        if (ps.is_stale) {
            spdlog::warn("MarketDataFeed: pair={} data is STALE "
                         "(dex_age={}s, cex_mid={:.6f})",
                         pair_name,
                         std::chrono::duration_cast<std::chrono::seconds>(
                             now - ps.dex_updated_at).count(),
                         ps.cex_mid);
        }

        // Step 7: Check for arbitrage divergence (only if both sources live).
        if (!dex_stale && ps.cex_mid > 0.0 && !cex_stale
            && !ps.cex_synthetic) {
            // Release pairs lock before acquiring arb lock to maintain the
            // single-mutex rule.  We copy the needed values first.
            //
            // NOTE: check_arbitrage acquires mtx_arb_ internally, but we
            // currently hold mtx_pairs_.  This is the ONE exception to the
            // "never hold two mutexes" rule.  It is safe because the lock
            // ordering is always pairs -> arb (never reversed).  We document
            // this ordering constraint here for future maintainers.
            check_arbitrage(ps);
        }

        // Step 8: Append to price history (if we have a valid price).
        if (ps.mid_price > 0.0 && current_block > 0) {
            // Release pairs lock scope not needed here; append_price_history
            // acquires mtx_history_ but we hold mtx_pairs_.  Lock ordering:
            // pairs -> history (never reversed).  Documented and safe.
            //
            // [WIDEBOOK 2026-10-29] Recorded with the width of the book the
            // DEX leg came from, not the published spread_bps.  After a
            // failed offers fetch spread_bps is 0 (raw ticker, Step 5) while
            // compute_mid serves the cached orderbook_mid, or once that is
            // stale the raw ticker's midpoint; either kept at 0 bps, a fake
            // high from a wide book would count as a price.
            append_price_history(pair_name, current_block, ps.mid_price,
                                 dex_book_spread_bps);
        }

        // Step 9: Publish snapshot to shared State.
        //
        // [PEGEDGE 2026-10-16] Provenance and recency of the touches, for
        // the peg watcher. Deliberately NOT book_evidence_fresh(): that also
        // requires the book to be MOVING, and a quiet book's resting offers
        // are still executable. 2026-10-15's false depeg came from a book
        // that sat at 1.584 / 2.000 for hours.
        ps.touches_third_party = ps.bbo_from_filtered_book
            && ps.ob_updated_at != Timestamp{}
            && now - ps.ob_updated_at <= sweep_cfg.stale_threshold;
        publish_snapshot(ps);

        spdlog::debug("MarketDataFeed: pair={} mid={:.6f} spread={:.1f}bps "
                      "vol24h={:.2f} block={} stale={}",
                      pair_name, ps.mid_price, ps.spread_bps,
                      ps.volume_24h, ps.last_block, ps.is_stale);
    }
}

// =========================================================================
//  Data ingestion
// =========================================================================

void MarketDataFeed::ingest_dexie(const std::string& pair_name,
                                   double             best_bid,
                                   double             best_ask,
                                   double             last_trade,
                                   double             vol_24h) {
    // -- Outlier rejection against an external reference -------------------
    // Dexie is a peer-to-peer marketplace with no matching engine.  Garbage
    // asks/bids (e.g. 978 million for a $2.38 asset) can appear from
    // mis-priced offers.  If accepted, the inflated mid poisons the price
    // history and triggers the flash-crash circuit breaker when normal
    // prices return.  Reject any bid/ask that is more than 10x or less
    // than 0.1x the reference.
    //
    // [S20 2026-08-24] The reference used to be CEX-only, which left the
    // guard inert on exactly the pairs that needed it (BYC/wUSDC.b has no
    // CEX listing).  It now falls back to the anchor chain (implied cross,
    // AMM, fair value, peg), so a stablecoin pair is guarded from cycle 1.
    {
        // [MEDIUM-1] Snapshot config under shared_lock (ISO/IEC 5055).
        const auto cfg = [&] {
            std::shared_lock lk(mtx_config_);
            return config_;
        }();
        std::shared_lock lock(mtx_pairs_);
        auto it = pairs_.find(pair_name);
        const double ref = [&]() -> double {
            if (it == pairs_.end()) return 0.0;
            // Gate ON: the whole chain, freshness included.  Taking
            // cex_mid directly here would accept a STALE CEX sample --
            // which anchor_candidates deliberately excludes -- and a stale
            // reference would then block the fallback to a fresh
            // implied-cross/AMM/peg anchor and could reject an honest BBO
            // against an obsolete price.  The chain already prefers CEX
            // when it IS fresh, so nothing is lost.
            if (cfg.mid_gate_enabled) {
                return midgate::select_anchor(
                    anchor_candidates(it->second, cfg,
                                      std::chrono::system_clock::now()))
                    .value;
            }
            // Gate OFF: legacy behaviour, unfiltered CEX only.
            return (it->second.cex_mid > 0.0 && !it->second.cex_synthetic)
                ? it->second.cex_mid : 0.0;
        }();
        if (ref > 0.0) {
            constexpr double kMaxRatio = 10.0;
            constexpr double kMinRatio = 0.1;
            if (best_bid > 0.0 && (best_bid > ref * kMaxRatio || best_bid < ref * kMinRatio)) {
                spdlog::warn("[MarketData] Outlier bid rejected for {}: "
                             "bid={:.6f} vs ref={:.6f} (ratio={:.1f}x)",
                             pair_name, best_bid, ref, best_bid / ref);
                best_bid = 0.0;  // discard
            }
            if (best_ask > 0.0 && (best_ask > ref * kMaxRatio || best_ask < ref * kMinRatio)) {
                spdlog::warn("[MarketData] Outlier ask rejected for {}: "
                             "ask={:.6f} vs ref={:.6f} (ratio={:.1f}x)",
                             pair_name, best_ask, ref, best_ask / ref);
                best_ask = 0.0;  // discard
            }
        }
    }

    // Dexie is a peer-to-peer atomic-swap marketplace with NO matching
    // engine, so crossed books (bid >= ask) occur naturally when there
    // are un-taken offers on both sides.  Unlike a centralised exchange,
    // this does NOT indicate bad data -- it just means no one has taken
    // the arbitrage yet.  Accept the data and let the price guard in
    // Step 7 clamp our offers safely outside the cross.
    //
    // [2026-09-13] True of Dexie, but NOT what this line reported every
    // heartbeat on XCH/BYC and XCH/DBX until then: those were the ticker's
    // two sides read backwards (TickerData, dexie_client.hpp).  With the
    // sides read correctly a crossed ticker is the exception, so when this
    // fires now it is describing the book.
    if (best_bid > 0.0 && best_ask > 0.0 && best_bid >= best_ask) {
        spdlog::info("[MarketData] Crossed book for {}: bid={:.6f} >= "
                     "ask={:.6f} (normal on Dexie -- no matching engine)",
                     pair_name, best_bid, best_ask);
    }

    std::unique_lock lock(mtx_pairs_);
    PairState& ps = get_or_create_pair(pair_name);

    ps.dex_best_bid  = best_bid;
    ps.dex_best_ask  = best_ask;
    // [S20 2026-08-24] These are RAW ticker values: they include our own
    // resting offers and have had no dust or outlier filtering.  Clear the
    // provenance flag so nothing downstream mistakes them for third-party
    // book evidence.  ingest_competing_offers re-sets it when (and only
    // when) it successfully rebuilds the BBO from filtered offers.
    ps.bbo_from_filtered_book = false;
    ps.bbo_filter_had_anchor  = false;
    ps.bbo_filter_had_independent_anchor = false;
    // [SIDEQUALITY 2026-09-01] ...and the per-side verdicts with them, for
    // exactly the same reason and with the same failure mode if omitted.
    //
    // [review] These three fields were originally left untouched here,
    // which meant a raw ticker ingest replaced dex_best_bid/ask with NEW
    // prices while the PREVIOUS cycle's disqualification and anchor
    // survived beside them.  When the full-offer fetch then throws --
    // the exact scenario the flags above exist for -- Step 8 pairs a
    // current raw BBO with a stale verdict about a book that no longer
    // exists, and re-references a tier against a book_side_ref that was
    // measured against different prices.  That is the S20 defect shape
    // (fresh numbers, stale evidence) reintroduced by the very feature
    // meant to close it.
    //
    // Reset is to TRUSTED, not to disqualified: an unexamined book has
    // not failed anything, and book_side_ref returning to 0 records that
    // nothing screened it.  Every consumer already falls back correctly
    // on ref == 0 -- Step 8's effective midpoint reverts to bbo_mid_m,
    // its per-tier reference reverts to the tier's own side, and the
    // liquidity bid cap reverts to bbo_ref -- so a raw book behaves
    // exactly as it did before this feature existed.
    ps.bid_side_anchor_ok = true;
    ps.ask_side_anchor_ok = true;
    ps.book_side_ref      = 0.0;
    // Reset to NoAnchor, NOT BandDisabled.  A raw ticker poll is the
    // data-gap case by definition -- classify_sides did not run at all this
    // cycle, whatever the band is configured to.  Resetting to BandDisabled
    // would hand valuation grade to exactly the unexamined book the round-7
    // witness exists to refuse.
    ps.book_side_screen   = bookside::ScreenOutcome::NoAnchor;
    // Age the print by its VALUE, not by when we polled: dex_updated_at is
    // re-stamped every heartbeat, so it cannot answer "how old is this
    // trade?".  A first sighting deliberately leaves last_trade_changed_at
    // at epoch -- we have not yet watched it move, so its age is unknown.
    if (last_trade > 0.0) {
        // ANY change is a new print.  No noise threshold here, unlike the
        // order-book mid: this field moves only when Dexie reports a new
        // last trade, so a change of even a fraction of a basis point is
        // evidence that the pair traded again -- which is exactly what the
        // freshness gate needs to know.  (An earlier cut borrowed the 1 bp
        // filter from the mid-freeze counter; that both ignored real prints
        // and, by re-anchoring on every sample, let a run of sub-threshold
        // steps drift the price arbitrarily while the clock stood still.)
        //
        // An UNCHANGED value proves nothing: polling cannot distinguish a
        // fresh trade at the same price from the previous trade being
        // re-reported, so it correctly leaves the clock alone.
        if (ps.last_trade_print > 0.0 && last_trade != ps.last_trade_print) {
            ps.last_trade_changed_at = std::chrono::system_clock::now();
        }
        ps.last_trade_print = last_trade;
    }
    ps.dex_last_trade = last_trade;
    ps.volume_24h    = vol_24h;
    ps.dex_updated_at = std::chrono::system_clock::now();

    spdlog::debug("ingest_dexie: pair={} bid={:.6f} ask={:.6f} last={:.6f} "
                  "vol24h={:.2f}",
                  pair_name, best_bid, best_ask, last_trade, vol_24h);
}

void MarketDataFeed::ingest_block_height(BlockHeight block_height) {
    // Atomic store; no mutex needed.
    block_height_.store(block_height, std::memory_order_release);

    spdlog::debug("ingest_block_height: height={}", block_height);
}

void MarketDataFeed::clear_synthetic_reference(const std::string& pair_name)
{
    std::unique_lock lock(mtx_pairs_);
    const auto it = pairs_.find(pair_name);
    if (it == pairs_.end() || !it->second.cex_synthetic) return;
    it->second.cex_mid        = 0.0;
    it->second.cex_synthetic  = false;
    it->second.cex_updated_at = Timestamp{};
}

void MarketDataFeed::clear_cex_reference(const std::string& pair_name)
{
    std::unique_lock lock(mtx_pairs_);
    const auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) return;
    it->second.cex_mid        = 0.0;
    it->second.cex_synthetic  = false;
    it->second.cex_updated_at = Timestamp{};
}

void MarketDataFeed::withdraw_reference_and_mid(const std::string& pair_name)
{
    std::unique_lock lock(mtx_pairs_);
    const auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) return;
    PairState& ps = it->second;
    ps.cex_mid             = 0.0;
    ps.cex_synthetic       = false;
    ps.cex_updated_at      = Timestamp{};
    ps.mid_price           = 0.0;
    ps.mid_valuation_grade = false;
    ps.mid_live_grade      = false;
    ps.mid_synthetic       = false;
    publish_snapshot(ps);
}

void MarketDataFeed::clear_amm_observation(const std::string& pair_name)
{
    std::unique_lock lock(mtx_pairs_);
    const auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) return;
    PairState& ps = it->second;
    ps.amm_mid        = 0.0;
    ps.amm_pool_usd   = 0.0;
    ps.amm_updated_at = Timestamp{};
    publish_snapshot(ps);
}

void MarketDataFeed::ingest_cex_reference(const std::string& pair_name,
                                           double             cex_mid,
                                           Timestamp          observed_at,
                                           bool               synthetic) {
    // [S20 2026-08-24] Reject non-finite as well as non-positive.  NaN
    // fails `<= 0.0` and +inf passes it, so both used to be stored -- and
    // a stored infinity then satisfied every bare `cex_mid > 0.0` test
    // downstream, including the one that grants valuation grade.
    if (!(cex_mid > 0.0) || !std::isfinite(cex_mid)) {
        spdlog::warn("ingest_cex_reference: pair={} invalid cex_mid={}",
                     pair_name, cex_mid);
        return;
    }
    // [SYNTH 2026-10-22] ...and one the snapshot cannot represent: it is
    // published in mojos, and a cross of a near-worthless coin (1e8 per
    // XCH) scales past int64. Converting that is undefined, not an error.
    if (const auto m = to_mojo_checked(
            cex_mid * static_cast<double>(kMojosPerXch));
        !m || *m <= 0) {
        spdlog::warn("ingest_cex_reference: pair={} cex_mid={} is outside "
                     "the fixed-point range -- ignored", pair_name, cex_mid);
        return;
    }

    std::unique_lock lock(mtx_pairs_);
    PairState& ps = get_or_create_pair(pair_name);

    ps.cex_mid        = cex_mid;
    ps.cex_synthetic  = synthetic;
    // Stored VERBATIM, for the same reason spelled out in ingest_amm_mid:
    // the engine re-derives cex_mid from its CoinGecko CACHE every heartbeat,
    // and a failed fetch leaves that cache in place.  Stamping now() here
    // meant the sample always looked 0 seconds old, so the freshness taper
    // below could never reduce the CEX weight no matter how long the feed had
    // been down.  A default-constructed timestamp means "never observed", so
    // fall back to now() rather than let it read as the epoch.
    ps.cex_updated_at = (observed_at != Timestamp{})
                      ? observed_at
                      : std::chrono::system_clock::now();

    spdlog::debug("ingest_cex_reference: pair={} cex_mid={:.6f}",
                  pair_name, cex_mid);
}

void MarketDataFeed::ingest_amm_mid(const std::string& pair_name,
                                     double             amm_mid,
                                     double             pool_usd,
                                     Timestamp          observed_at) {
    if (amm_mid <= 0.0) {
        spdlog::warn("ingest_amm_mid: pair={} invalid amm_mid={:.6f}",
                     pair_name, amm_mid);
        return;
    }

    std::unique_lock lock(mtx_pairs_);
    PairState& ps = get_or_create_pair(pair_name);

    ps.amm_mid = amm_mid;
    ps.amm_pool_usd = (std::isfinite(pool_usd) && pool_usd > 0.0)
                    ? pool_usd : 0.0;
    // Stored VERBATIM.  Stamping now() here is what pinned amm_age_seconds at
    // ~0 forever: the engine re-read the reserves cache every heartbeat, so a
    // sample fetched once an hour ago looked brand new on every single one.
    // A default-constructed timestamp means "never observed" downstream, so
    // reject it rather than let it read as the epoch.
    ps.amm_updated_at = (observed_at != Timestamp{})
                      ? observed_at
                      : std::chrono::system_clock::now();

    spdlog::debug("ingest_amm_mid: pair={} amm_mid={:.6f} pool_usd={:.0f}",
                  pair_name, amm_mid, ps.amm_pool_usd);
}

void MarketDataFeed::ingest_fair_value(const std::string& pair_name,
                                       double             fair_value,
                                       FairValueTier      tier) {
    FairValue fv;
    fv.price        = fair_value;
    fv.tier         = tier;
    fv.residual_bps = std::numeric_limits<double>::quiet_NaN();
    ingest_fair_value(pair_name, fv);
}

void MarketDataFeed::ingest_fair_value(const std::string& pair_name,
                                       const FairValue&   fv) {
    // A usable tier must carry a usable price.  Reject the combination rather
    // than let a zero masquerade as a valid reference downstream.
    const bool usable_tier  = fv.tier != FairValueTier::Unavailable;
    const bool usable_price = fv.price > 0.0 && std::isfinite(fv.price);
    if (usable_tier && !usable_price) {
        spdlog::debug("ingest_fair_value: pair={} rejected "
                      "(price={:.8f} tier={})",
                      pair_name, fv.price, to_string(fv.tier));
        return;
    }

    std::unique_lock lock(mtx_pairs_);
    PairState& ps = get_or_create_pair(pair_name);

    // An Unavailable solve still carries information: how far this pair's book
    // sits from everything else, and how uncertain that comparison is.  Keep
    // both; zero only the price, so that no caller can read a number we have
    // just declared untrustworthy.
    ps.fair_value            = usable_tier ? fv.price : 0.0;
    // The raw ESTIMATE survives an Unavailable tier: a solve that says
    // "1.36 +- 467 bps" is a width instruction for the quoting path even
    // though it is far too shaky to clamp against.  Zeroed only when there
    // is no anchored answer at all.
    ps.fair_value_estimate   = usable_price ? fv.price : 0.0;
    ps.fair_value_tier       = fv.tier;
    ps.fair_value_sigma_bps  = fv.sigma_bps;
    ps.fair_value_observations = fv.observations;
    ps.fair_value_residual_valid = std::isfinite(fv.residual_bps);
    ps.fair_value_residual_bps =
        ps.fair_value_residual_valid ? fv.residual_bps : 0.0;
    ps.fair_value_updated_at = std::chrono::system_clock::now();

    spdlog::debug("ingest_fair_value: pair={} price={:.8f} tier={} "
                  "sigma={:.1f}bps residual={:.1f}bps obs={}",
                  pair_name, ps.fair_value, to_string(fv.tier),
                  fv.sigma_bps,
                  ps.fair_value_residual_valid ? fv.residual_bps : 0.0,
                  fv.observations);
}

// =========================================================================
//  Typed accessors (thread-safe reads)
// =========================================================================

double MarketDataFeed::get_mid_price(const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return 0.0;
    }
    return it->second.mid_price;
}

double MarketDataFeed::get_spread_bps(const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return 0.0;
    }
    return it->second.spread_bps;
}

double MarketDataFeed::get_volume_24h(const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return 0.0;
    }
    return it->second.volume_24h;
}

std::optional<double> MarketDataFeed::get_cex_reference(
        const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return std::nullopt;
    }

    const PairState& ps = it->second;

    // Return nullopt if no CEX data has ever been ingested, or if it is stale.
    if (ps.cex_mid <= 0.0 || ps.cex_synthetic) {
        return std::nullopt;
    }
    if (detect_stale(ps.cex_updated_at)) {
        return std::nullopt;
    }

    return ps.cex_mid;
}

std::optional<FairValue> MarketDataFeed::get_fair_value(
        const std::string& pair_name) const {
    // Read the config BEFORE taking mtx_pairs_.  Nesting mtx_config_ inside
    // mtx_pairs_ would introduce a second lock order into a class that
    // otherwise acquires at most one mutex per call (see the class comment).
    const double max_age = [&] {
        std::shared_lock cfg_lock(mtx_config_);
        return config_.fair_value_max_age_sec;
    }();

    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return std::nullopt;
    }

    const PairState& ps = it->second;

    if (ps.fair_value <= 0.0
        || ps.fair_value_tier == FairValueTier::Unavailable
        || ps.fair_value_updated_at == Timestamp{}) {
        return std::nullopt;
    }

    const double age = std::chrono::duration<double>(
        std::chrono::system_clock::now() - ps.fair_value_updated_at).count();

    // Expired: report ABSENCE, not a stale number.  Callers must widen and
    // warn, never silently substitute the dexie mid they wanted validated.
    if (max_age > 0.0 && age > max_age) {
        return std::nullopt;
    }

    FairValue out;
    out.price        = ps.fair_value;
    out.tier         = ps.fair_value_tier;
    out.age_seconds  = age;
    out.sigma_bps    = ps.fair_value_sigma_bps;
    out.observations = ps.fair_value_observations;
    out.residual_bps = ps.fair_value_residual_valid
        ? ps.fair_value_residual_bps
        : std::numeric_limits<double>::quiet_NaN();
    return out;
}

std::optional<FairValue> MarketDataFeed::get_fair_value_estimate(
        const std::string& pair_name) const {
    // Same lock-ordering rule as get_fair_value: config first, then pairs.
    const double max_age = [&] {
        std::shared_lock cfg_lock(mtx_config_);
        return config_.fair_value_max_age_sec;
    }();

    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return std::nullopt;
    }

    const PairState& ps = it->second;

    // Deliberately NOT gated on the tier: an Unavailable-by-sigma estimate is
    // exactly what the quoting path needs (the sigma travels with it).  Only
    // the genuine absence of an estimate, or its expiry, reads as nullopt.
    if (ps.fair_value_estimate <= 0.0
        || ps.fair_value_updated_at == Timestamp{}) {
        return std::nullopt;
    }

    const double age = std::chrono::duration<double>(
        std::chrono::system_clock::now() - ps.fair_value_updated_at).count();
    if (max_age > 0.0 && age > max_age) {
        return std::nullopt;
    }

    FairValue out;
    out.price        = ps.fair_value_estimate;
    out.tier         = ps.fair_value_tier;
    out.age_seconds  = age;
    out.sigma_bps    = ps.fair_value_sigma_bps;
    out.observations = ps.fair_value_observations;
    out.residual_bps = ps.fair_value_residual_valid
        ? ps.fair_value_residual_bps
        : std::numeric_limits<double>::quiet_NaN();
    return out;
}

std::optional<double> MarketDataFeed::get_fair_value_residual_bps(
        const std::string& pair_name) const {
    // Same lock-ordering rule as get_fair_value: config first, then pairs.
    const double max_age = [&] {
        std::shared_lock cfg_lock(mtx_config_);
        return config_.fair_value_max_age_sec;
    }();

    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return std::nullopt;
    }

    const PairState& ps = it->second;
    if (!ps.fair_value_residual_valid
        || ps.fair_value_updated_at == Timestamp{}) {
        return std::nullopt;
    }

    const double age = std::chrono::duration<double>(
        std::chrono::system_clock::now() - ps.fair_value_updated_at).count();
    if (max_age > 0.0 && age > max_age) {
        return std::nullopt;
    }

    // Deliberately NOT gated on the tier: an Unavailable solve still knows
    // that the books disagree, and that is the half of the answer the operator
    // can act on immediately.
    return ps.fair_value_residual_bps;
}

FairValueObservation MarketDataFeed::get_fair_value_inputs(
        const std::string& pair_name) const {
    FairValueObservation out;

    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return out;
    }

    const PairState& ps = it->second;

    // Post-5e1ceb4 a side is 0.0 when no THIRD-PARTY offer rests there, so a
    // missing side means there is no external market to observe -- not that
    // the price is zero.  One-sided books contribute no edge to the solve.
    //
    // [PR #159] And only the FILTERED book is that market.  When the offers
    // fetch fails, or competitor tracking is off, dex_best_bid/ask hold the
    // raw ticker, which includes our own resting offers.  Until #159 that
    // ticker's sides were read backwards, so an ordinary raw book failed the
    // ask >= bid test below and was excluded by accident; read correctly it
    // passes, and the solve (Engine::update_fair_values) and the quote-centre
    // blend (Engine::step_generate_ladder) would take our own quotes as
    // independent evidence.  Provenance is the conjunct book_evidence_fresh()
    // and apply_mid_gate() already require.  Their recency and movement
    // conjuncts are deliberately NOT added: requiring them would change the
    // filtered path.  (print_age widens a filtered book that stops moving,
    // but it advances only when a filtered ingest runs, so a book that no
    // fetch refreshes keeps its weight -- pre-existing, TODO S54.)
    if (ps.bbo_from_filtered_book
        && ps.dex_best_bid > 0.0 && ps.dex_best_ask > 0.0
        && ps.dex_best_ask >= ps.dex_best_bid) {
        out.has_book   = true;
        out.mid        = (ps.dex_best_bid + ps.dex_best_ask) / 2.0;
        out.spread_bps = compute_spread_bps(ps.dex_best_bid, ps.dex_best_ask);
    }
    out.print_age = ps.dex_print_age;

    if (ps.amm_mid > 0.0 && ps.amm_updated_at != Timestamp{}) {
        out.amm_mid      = ps.amm_mid;
        out.amm_pool_usd = ps.amm_pool_usd;
        // Measured from the last SUCCESSFUL pool read, so this genuinely grows
        // while the AMM feed is down and the freshness gates can fire.
        out.amm_age_seconds = std::chrono::duration<double>(
            std::chrono::system_clock::now() - ps.amm_updated_at).count();
    }

    return out;
}

std::optional<double> MarketDataFeed::get_cex_reference_age_seconds(
        const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return std::nullopt;
    }

    const PairState& ps = it->second;
    if (ps.cex_mid <= 0.0 || ps.cex_updated_at == Timestamp{}) {
        return std::nullopt;
    }

    const auto age = std::chrono::system_clock::now() - ps.cex_updated_at;
    return std::chrono::duration<double>(age).count();
}

bool MarketDataFeed::is_stale(const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return true;  // Unknown pair is considered stale.
    }
    return it->second.is_stale;
}

double MarketDataFeed::get_staleness_fraction(const std::string& pair_name) const {
    // Read before mtx_pairs_: mtx_config_ is never held with another lock,
    // and set_config() may replace config_ from a reload.
    const auto stale_threshold = [&] {
        std::shared_lock lk(mtx_config_);
        return config_.stale_threshold;
    }();
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return 1.0;  // Unknown pair treated as fully stale.
    }
    const auto& ps = it->second;
    const auto now = std::chrono::system_clock::now();

    // Use the freshest data source available.
    auto best_ts = ps.dex_updated_at;
    if (ps.cex_mid > 0.0 && ps.cex_updated_at > best_ts) {
        best_ts = ps.cex_updated_at;
    }

    // Epoch-zero means never updated.
    if (best_ts == Timestamp{}) {
        return 1.0;
    }

    const auto age = std::chrono::duration_cast<std::chrono::seconds>(now - best_ts);
    const auto threshold_s = std::chrono::duration_cast<std::chrono::seconds>(
        stale_threshold);
    if (threshold_s.count() <= 0) return 0.0;

    return static_cast<double>(age.count()) / static_cast<double>(threshold_s.count());
}

std::int32_t MarketDataFeed::dex_print_age(const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return 0;  // Unknown pair has never printed.
    }
    return it->second.dex_print_age;
}

std::pair<double, double> MarketDataFeed::get_dex_bbo(
    const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return {0.0, 0.0};  // Unknown pair has no book.
    }
    return {it->second.dex_best_bid, it->second.dex_best_ask};
}

BlockHeight MarketDataFeed::current_block_height() const {
    return block_height_.load(std::memory_order_acquire);
}

bool MarketDataFeed::mid_valuation_grade(const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return false;
    }
    return it->second.mid_valuation_grade;
}

bool MarketDataFeed::mid_live_grade(const std::string& pair_name) const {
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return false;
    }
    return it->second.mid_live_grade;
}

bool MarketDataFeed::book_evidence_fresh(const std::string& pair_name) const {
    const auto cfg = [&] { std::shared_lock lk(mtx_config_); return config_; }();
    std::shared_lock lock(mtx_pairs_);

    auto it = pairs_.find(pair_name);
    if (it == pairs_.end()) {
        return false;
    }
    const PairState& ps = it->second;
    return ps.bbo_from_filtered_book
        && ps.bbo_filter_had_independent_anchor
        && ps.ob_updated_at != Timestamp{}
        && std::chrono::system_clock::now() - ps.ob_updated_at
               <= cfg.stale_threshold
        && ps.dex_print_age <= kMaxConfirmingPrintAge;
}

// =========================================================================
//  Price history access
// =========================================================================

std::vector<PriceHistoryEntry> MarketDataFeed::get_price_history(
        const std::string& pair_name) const {
    std::shared_lock lock(mtx_history_);

    auto it = history_.find(pair_name);
    if (it == history_.end()) {
        return {};
    }

    // Copy deque into a vector (oldest-to-newest order preserved).
    const auto& deq = it->second;
    return {deq.begin(), deq.end()};
}

std::size_t MarketDataFeed::price_history_size(
        const std::string& pair_name) const {
    std::shared_lock lock(mtx_history_);

    auto it = history_.find(pair_name);
    if (it == history_.end()) {
        return 0;
    }
    return it->second.size();
}

// =========================================================================
//  Arbitrage signal access
// =========================================================================

std::optional<ArbitrageSignal> MarketDataFeed::get_latest_arb_signal(
        const std::string& pair_name) const {
    std::shared_lock lock(mtx_arb_);

    auto it = latest_arb_.find(pair_name);
    if (it == latest_arb_.end()) {
        return std::nullopt;
    }
    return it->second;
}

// =========================================================================
//  Configuration access
// =========================================================================

// [MEDIUM-1] Return config by value under shared_lock so callers never
// observe a partially-written config during concurrent set_*() calls.
// ISO/IEC 5055 -- CWE-362 (data race) elimination via RAII locking.
MarketDataConfig MarketDataFeed::config() const {
    std::shared_lock lk(mtx_config_);
    return config_;
}

void MarketDataFeed::set_arb_threshold_bps(double threshold_bps) {
    if (threshold_bps <= 0.0) {
        spdlog::warn("set_arb_threshold_bps: invalid threshold={:.1f}, ignoring",
                     threshold_bps);
        return;
    }
    {
        std::unique_lock lock(mtx_config_);
        config_.arb_threshold_bps = threshold_bps;
    }
    spdlog::info("Arbitrage threshold updated to {:.1f} bps", threshold_bps);
}

void MarketDataFeed::set_config(const MarketDataConfig& cfg)
{
    bool bucket_size_changed = false;
    bool window_shrank       = false;
    bool ofi_window_shrank   = false;
    bool whale_changed       = false;
    {
        std::unique_lock lock(mtx_config_);
        bucket_size_changed = cfg.vpin_bucket_size != config_.vpin_bucket_size;
        window_shrank = cfg.vpin_window_buckets < config_.vpin_window_buckets;
        ofi_window_shrank = cfg.ofi_window_size < config_.ofi_window_size;
        whale_changed =
            cfg.whale_trade_threshold != config_.whale_trade_threshold
            || cfg.whale_volume_fraction != config_.whale_volume_fraction
            || cfg.whale_window_blocks != config_.whale_window_blocks
            || cfg.whale_max_spread_multiplier != config_.whale_max_spread_multiplier;
        config_ = cfg;
    }
    // As the individual whale setters do: the cached multipliers were made
    // with the old window and cap.
    if (whale_changed) recompute_all_whale_metrics();
    // Completed VPIN buckets are imbalances of the OLD size; divided by the
    // new one they mis-state toxicity until they roll out. Start over.
    // (mtx_config_ is released first: it is never held with another lock.)
    if (bucket_size_changed) {
        {
            std::unique_lock lock(mtx_vpin_);
            vpin_state_.clear();
        }
        std::unique_lock lock(mtx_vpin_metrics_);
        vpin_metrics_.clear();
    } else if (window_shrank) {
        // A shorter window: the buckets past it would hold VPIN where it was
        // until a whole new bucket completes. Trim them and recompute now.
        std::vector<std::string> trimmed;
        {
            std::unique_lock lock(mtx_vpin_);
            for (auto& [name, vs] : vpin_state_) {
                if (vs.completed.size() <= cfg.vpin_window_buckets) continue;
                while (vs.completed.size() > cfg.vpin_window_buckets) {
                    vs.completed.pop_front();
                }
                trimmed.push_back(name);
            }
        }
        if (cfg.vpin_window_buckets == 0) {
            // A window of zero keeps no bucket, and recompute_vpin() leaves
            // the metric of an empty window alone: drop it, or nothing would
            // ever replace it.
            std::unique_lock lock(mtx_vpin_metrics_);
            vpin_metrics_.clear();
        } else {
            for (const auto& name : trimmed) recompute_vpin(name);
        }
    }
    if (ofi_window_shrank) {
        // Likewise for OFI, which keeps window + 1 book snapshots. A window
        // of zero keeps one, from which recompute_ofi() makes no delta and
        // never replaces the cached value: drop the metrics instead.
        std::vector<std::string> trimmed;
        {
            std::unique_lock lock(mtx_ofi_);
            for (auto& [name, snaps] : ofi_snapshots_) {
                if (snaps.size() <= cfg.ofi_window_size + 1) continue;
                while (snaps.size() > cfg.ofi_window_size + 1) {
                    snaps.pop_front();
                }
                trimmed.push_back(name);
            }
        }
        if (cfg.ofi_window_size == 0) {
            std::unique_lock lock(mtx_ofi_metrics_);
            ofi_metrics_.clear();
        } else {
            for (const auto& name : trimmed) recompute_ofi(name);
        }
    }
}

// MEDIUM-6 FIX: Protect arb_callback_ write with mtx_config_ to prevent a
// data race with check_arbitrage() which reads arb_callback_ concurrently.
// ISO/IEC 5055 -- CWE-362 (data race) elimination via RAII locking.
// ISO/IEC 27001:2022 -- deterministic synchronisation; audit-quality logging.
void MarketDataFeed::set_arb_callback(ArbitrageCallback cb) {
    {
        std::unique_lock lock(mtx_config_);
        arb_callback_ = std::move(cb);
    }
    spdlog::debug("Arbitrage callback updated");
}

void MarketDataFeed::set_whale_trade_threshold(Mojo threshold) {
    if (threshold <= 0) {
        spdlog::warn("set_whale_trade_threshold: invalid threshold={}, ignoring",
                     threshold);
        return;
    }
    {
        std::unique_lock lock(mtx_config_);
        config_.whale_trade_threshold = threshold;
    }
    spdlog::info("Whale trade threshold updated to {} mojos ({:.2f} XCH)",
                 threshold,
                 static_cast<double>(threshold) / static_cast<double>(kMojosPerXch));
    recompute_all_whale_metrics();
}

void MarketDataFeed::set_whale_volume_fraction(double fraction) {
    if (fraction <= 0.0 || fraction > 1.0) {
        spdlog::warn("set_whale_volume_fraction: invalid fraction={:.4f}, ignoring",
                     fraction);
        return;
    }
    {
        std::unique_lock lock(mtx_config_);
        config_.whale_volume_fraction = fraction;
    }
    spdlog::info("Whale volume fraction updated to {:.4f} ({:.1f}%)",
                 fraction, fraction * 100.0);
    recompute_all_whale_metrics();
}

void MarketDataFeed::set_whale_window_blocks(std::size_t blocks) {
    if (blocks == 0) {
        spdlog::warn("set_whale_window_blocks: window must be >= 1, ignoring");
        return;
    }
    {
        std::unique_lock lock(mtx_config_);
        config_.whale_window_blocks = blocks;
    }
    spdlog::info("Whale window updated to {} blocks (~{:.0f}s at 52s/block)",
                 blocks, static_cast<double>(blocks) * 52.0);
    recompute_all_whale_metrics();
}

void MarketDataFeed::set_whale_max_spread_multiplier(double multiplier) {
    if (multiplier < 1.0) {
        spdlog::warn("set_whale_max_spread_multiplier: multiplier={:.2f} < 1.0, ignoring",
                     multiplier);
        return;
    }
    {
        std::unique_lock lock(mtx_config_);
        config_.whale_max_spread_multiplier = multiplier;
    }
    spdlog::info("Whale max spread multiplier updated to {:.2f}x", multiplier);
    recompute_all_whale_metrics();
}

// =========================================================================
//  Internal helpers
// =========================================================================

// -------------------------------------------------------------------------
// compute_mid -- multi-source price aggregation
//
// Priority cascade:
//   0. Order-book Stoikov micro-price (depth-weighted touch prices, when
//      enabled)
//   1. Dexie two-sided quotes -> dex_mid = (bid + ask) / 2
//   2. Dexie one-sided (bid-only or ask-only) -> NO dex mid; falls to 3.
//      (This used to publish the surviving side as the mid.)
//   3. Dexie last trade -- reached with no quotes OR with a one-sided
//      book -> dex_mid = last_trade, but only while that print is
//      young enough (dex_last_trade_max_age_sec); otherwise no dex mid.
//   4. No dexie data at all -> dex_mid = 0
//
// Blending:
//   If dex_mid > 0 AND cex_mid > 0:
//     mid = kDexWeight * dex_mid + kCexWeight * cex_mid
//   Else:
//     mid = whichever source is available (dex preferred)
//
// The 70/30 blend anchors the DEX mid toward the globally discovered price
// on CEX ($2.4M/day) while respecting that the DEX order book reflects
// local supply/demand conditions relevant to our offers.
//
// Published-mid invariant (applied LAST, after the blend):
//   compute_orderbook_mid() clamps the ORDER-BOOK mid to its own BBO, but
//   the blend above happens after that clamp, so the PUBLISHED mid could
//   leave the book again whenever CEX or AMM disagree.  A published mid
//   outside the dex BBO is not automatically wrong -- the CEX may genuinely
//   lead a thin book -- but an UNBOUNDED excursion is the exact mechanism
//   that let self-referential garbage propagate (the artifact BYC cross sat
//   13% off truth; at 30% CEX weight such a reference reaches the published
//   mid as a ~430 bps excursion out of a healthy pair's own executable
//   interval).  So while the dex book is two-sided and fresh, the blended
//   mid is clamped to the BBO widened by
//       band_bps = max(published_mid_band_floor_bps,
//                      published_mid_band_spread_frac * book_spread_bps)
//   -- floor 150 bps (just above XCH/wUSDC.b's measured ~133 bps CexDirect
//   sigma, so a genuine one-sigma cross-venue disagreement never trips it),
//   fraction 0.25 (at the 2026-08-01 sweep, XCH/BYC's 2114 bps book put
//   truth 93 bps ABOVE its best ask; 0.25 * 2114 = 528 bps of room lets an
//   honest external reference still reach truth on a wide book).  A binding
//   clamp is logged at warning level: it is either an arbitrage or a broken
//   feed, and both deserve eyes.  When the dex book is stale the clamp is
//   skipped -- a stale book is history, and fresh external data should
//   govern it, not be pinned to it.
// -------------------------------------------------------------------------

double MarketDataFeed::compute_mid(const PairState& ps,
                                   bool* synthetic_used,
                                   double* dex_book_spread_bps) const {
    if (synthetic_used != nullptr) *synthetic_used = false;
    if (dex_book_spread_bps != nullptr) *dex_book_spread_bps = 0.0;
    // [MEDIUM-1] Snapshot config under shared_lock (ISO/IEC 5055 -- CWE-362).
    const auto cfg = [&] { std::shared_lock lk(mtx_config_); return config_; }();

    double dex_mid = 0.0;

    // Case 0: Prefer the order-book-derived Stoikov micro-price when
    // available.  Each side's TOUCH PRICE is weighted by the opposite side's
    // top-N cumulative depth over the dust-filtered competing offers -- more
    // robust than the simple BBO midpoint, and interior to the book by
    // construction.  (It weighted each side's top-N VWAP until 2026-09-02,
    // which is NOT interior; see xop/execution/orderbook_mid.hpp.)
    //
    // [S20 2026-08-24] ...and only while it is FRESH.  orderbook_mid is
    // written solely by ingest_competing_offers; when the offers fetch
    // throws, that method never runs and this field used to freeze with no
    // age of its own while ingest_dexie kept re-stamping dex_updated_at --
    // the mechanism that served one junk micro-price (187.461980)
    // byte-identical for 12+ hours.  An epoch-zero stamp means "never
    // stamped this process" and is treated as fresh so hand-built states
    // keep their pre-S20 behaviour; a non-zero orderbook_mid without a
    // stamp only occurs in tests.
    const bool ob_fresh = ps.ob_updated_at == Timestamp{}
        || (std::chrono::system_clock::now() - ps.ob_updated_at
            <= cfg.stale_threshold);
    if (cfg.orderbook_mid_enabled && ps.orderbook_mid > 0.0 && ob_fresh) {
        dex_mid = ps.orderbook_mid;
        if (dex_book_spread_bps != nullptr) {
            *dex_book_spread_bps = ps.orderbook_spread_bps;
        }
        spdlog::debug("[MarketData] {} using orderbook_mid={:.6f}",
                      ps.pair_name, dex_mid);
    }
    // Case 1: Two-sided dexie order book.
    else if (ps.dex_best_bid > 0.0 && ps.dex_best_ask > 0.0) {
        dex_mid = (ps.dex_best_bid + ps.dex_best_ask) / 2.0;
        // Raw or filtered: the raw ticker also holds our own offers, so its
        // width can only understate the third-party book's, never invent
        // a wide one.
        if (dex_book_spread_bps != nullptr) {
            *dex_book_spread_bps =
                compute_spread_bps(ps.dex_best_bid, ps.dex_best_ask);
        }
    }
    // Case 2: One-sided dexie -- NO dex mid.
    //
    // This used to publish the surviving side AS the mid.  A lone resting bid
    // at 1.00 bounds fair value from below; calling it "the mid" asserts a
    // location the observation does not contain, and after 5e1ceb4 an empty
    // side specifically means "no THIRD-PARTY offer here", which is precisely
    // the state in which the surviving side is most likely to be a reflection
    // of our own quoting.  Refusing here costs nothing measured: across 3 632
    // recorded book observations spanning 2026-04-03 to 2026-08-01, exactly
    // ZERO were one-sided (books were either two-sided or wholly empty), so
    // this branch removes a fabrication path rather than a data path.
    //
    // Falls through to the last trade below, which is a real print rather
    // than half a book.
    // Case 3: No usable two-sided quote -- an empty book, or a one-sided
    // one, which Case 2 above deliberately refuses to turn into a mid --
    // so fall back to the last trade, but only while that print is young
    // enough to be evidence of location.
    // This is the one blend leg that is a historical print, and it enters at
    // full DEX weight, so an unaged fallback silently anchors the mid to
    // whenever the pair last traded.  Refusing leaves the mid to the CEX and
    // AMM legs, which carry their own freshness tapers; if none survive, the
    // pair publishes no mid and the no-order-book guard stops it quoting --
    // the correct outcome when we cannot locate fair value.
    //
    // BLAST RADIUS -- this is NOT monotonic de-risking, and the original
    // change description was wrong to call it that.  Refusing the print moves
    // the mid toward the CEX and AMM legs, in whichever direction they sit.
    // In the motivating wmilliETH.b case the stale print sat BELOW them, so
    // the mid RISES -- and because the engine centres both sides on the
    // published mid, BIDS RISE WITH IT: Engine::step_compute_quotes reads
    // get_mid_price and hands that value straight to
    // StrategyBase::compute_quotes, which derives both sides from it.  We bid
    // higher than before, not lower.  (Named by symbol rather than by line:
    // the numbers this first cited had already drifted onto a log statement
    // and a margin calculation.)
    //
    // That is the intended correction: the old bid was anchored to a
    // 13-day-old trade well below fair.  It is left unguarded here, and it is
    // worth being exact about what that means, because the published-mid band
    // does NOT cover this path: the clamp below runs only when dex_best_bid
    // AND dex_best_ask are both present, which is precisely what reaching
    // Case 3 tells us we do not have.  This is asserted directly by
    // PublishedMidBandTest.OneSidedBook_NoClamp.  Note that NEITHER Case 3
    // outcome is banded: accepting a fresh print leaves the unclamped
    // DEX/CEX/AMM blend, and refusing one leaves the centre to the CEX and
    // AMM legs alone.  Refusing narrows what feeds the centre; it does not
    // add a price-layer bound, because there is none on this path either way.
    //
    // What does bound it: those legs must survive their own freshness tapers
    // to be used at all -- and note the CEX taper only became effective with
    // S6, which stopped a frozen CoinGecko cache re-stamping cex_updated_at
    // every heartbeat; before that it could not have rejected a stale feed at
    // all.  If none survives the pair publishes no mid, and Step 4 marks
    // the quote invalid on a non-positive mid (engine.cpp: `if (mid <=
    // 0.0) { pcs.quote_valid = false; }`) so nothing is posted.  That is
    // a different mechanism from the no-order-book guard, which gates
    // posting when a ladder has no book reference at all.  Past that, buying is bounded
    // at the SIZING layer -- the pair's drift target and single_cat_cap_pct --
    // not at the price layer.  A stale print is not an accumulation brake and
    // must not be relied on as one.  Whether this path should carry a band of
    // its own is a real open question, tracked as S9.
    else if (ps.dex_last_trade > 0.0
             && last_trade_is_fresh(ps, cfg.dex_last_trade_max_age_sec)) {
        dex_mid = ps.dex_last_trade;
    }

    // Determine which sources are available and compute effective weights.
    // Base weights: DEX 70%, CEX 30%, AMM 15%.
    // When AMM is available, we re-normalise so all active weights sum to 1.0.
    double w_dex = kDexWeight;
    double w_cex = kCexWeight;
    double w_amm = cfg.amm_blend_weight;

    // Determine AMM availability + freshness.
    double amm_mid = 0.0;
    if (ps.amm_mid > 0.0 && w_amm > 0.0) {
        const double amm_threshold = cfg.amm_freshness_threshold_sec;
        if (amm_threshold > 0.0
            && ps.amm_updated_at != Timestamp{})
        {
            const auto age = std::chrono::system_clock::now() - ps.amm_updated_at;
            const double age_sec = std::chrono::duration<double>(age).count();
            w_amm *= std::max(0.0, 1.0 - age_sec / amm_threshold);
        }
        if (w_amm > 0.0) {
            amm_mid = ps.amm_mid;
        }
    } else {
        w_amm = 0.0;
    }

    // Determine CEX availability + freshness.
    double cex_mid = 0.0;
    if (ps.cex_mid > 0.0) {
        const double threshold = cfg.cex_freshness_threshold_sec;
        if (threshold > 0.0
            && ps.cex_updated_at != Timestamp{})
        {
            const auto age = std::chrono::system_clock::now() - ps.cex_updated_at;
            const double age_sec = std::chrono::duration<double>(age).count();
            w_cex *= std::max(0.0, 1.0 - age_sec / threshold);
        }
        if (w_cex > 0.0) {
            cex_mid = ps.cex_mid;
        }
    } else {
        w_cex = 0.0;
    }

    // Multi-source blending.
    // Count sources and re-normalise weights so they sum to 1.0.
    const bool has_dex = (dex_mid > 0.0);
    const bool has_cex = (cex_mid > 0.0);
    const bool has_amm = (amm_mid > 0.0);

    if (!has_dex) w_dex = 0.0;
    // [SYNTH 2026-10-22] A synthetic reference stands in only when the DEX
    // has no mid of its own. Blended into a DEX mid it would reach a mid the
    // two-sided-book grade path can still mark equity with.
    if (!has_cex || (ps.cex_synthetic && has_dex)) w_cex = 0.0;
    if (!has_amm) w_amm = 0.0;

    const double w_total = w_dex + w_cex + w_amm;
    if (w_total <= 0.0) {
        // No data at all.
        return 0.0;
    }

    double mid = (w_dex * dex_mid + w_cex * cex_mid + w_amm * amm_mid)
                 / w_total;
    if (synthetic_used != nullptr) {
        *synthetic_used = ps.cex_synthetic && w_cex > 0.0;
    }

    // Published-mid invariant -- see the block comment above compute_mid().
    // Applies only when a two-sided THIRD-PARTY book exists and the dex data
    // is fresh.  min/max ordering also handles crossed books (normal on
    // Dexie: no matching engine), where the executable interval is inverted.
    if (ps.dex_best_bid > 0.0 && ps.dex_best_ask > 0.0
        && ps.dex_updated_at != Timestamp{})
    {
        const auto dex_age = std::chrono::system_clock::now()
                             - ps.dex_updated_at;
        if (dex_age <= cfg.stale_threshold) {
            const double lo_px = std::min(ps.dex_best_bid, ps.dex_best_ask);
            const double hi_px = std::max(ps.dex_best_bid, ps.dex_best_ask);
            const double midpoint = (lo_px + hi_px) / 2.0;
            const double book_spread_bps =
                midpoint > 0.0 ? (hi_px - lo_px) / midpoint * 10000.0 : 0.0;
            const double band_bps =
                std::max(cfg.published_mid_band_floor_bps,
                         cfg.published_mid_band_spread_frac * book_spread_bps);
            const double lo = lo_px * (1.0 - band_bps / 10000.0);
            const double hi = hi_px * (1.0 + band_bps / 10000.0);
            if (mid < lo || mid > hi) {
                const double clamped = std::clamp(mid, lo, hi);
                spdlog::warn(
                    "[MarketData] {} published mid {:.6f} outside dex BBO "
                    "[{:.6f}, {:.6f}] + {:.0f} bps band (dex={:.6f} "
                    "cex={:.6f} amm={:.6f}) -- clamped to {:.6f}; external "
                    "reference disagrees with the live book beyond tolerance",
                    ps.pair_name, mid, lo_px, hi_px, band_bps,
                    dex_mid, cex_mid, amm_mid, clamped);
                mid = clamped;
            }
        }
    }

    return mid;
}

// -------------------------------------------------------------------------
// compute_spread_bps -- spread in basis points from two-sided quotes
//
// spread_bps = (ask - bid) / mid * 10000
//
// Returns 0 if either side is missing (no two-sided market to measure).
// -------------------------------------------------------------------------

double MarketDataFeed::compute_spread_bps(double best_bid, double best_ask) {
    if (best_bid <= 0.0 || best_ask <= 0.0) {
        return 0.0;
    }

    // Crossed book on Dexie is normal (no matching engine).  Report as
    // zero spread since a negative spread has no useful meaning.
    if (best_ask <= best_bid) {
        spdlog::debug("compute_spread_bps: crossed book bid={:.6f} ask={:.6f}"
                      " -- returning 0",
                      best_bid, best_ask);
        return 0.0;
    }

    const double mid = (best_bid + best_ask) / 2.0;
    if (mid <= 0.0) {
        return 0.0;  // Should be unreachable given the checks above.
    }

    return (best_ask - best_bid) / mid * 10000.0;
}

// -------------------------------------------------------------------------
// detect_stale -- timestamp freshness check
//
// Returns true if (now - ts) exceeds the configured stale threshold, or
// if ts is the epoch default (data was never ingested).
// -------------------------------------------------------------------------

bool MarketDataFeed::detect_stale(Timestamp ts) const {
    // [MEDIUM-1] Snapshot config under shared_lock (ISO/IEC 5055 -- CWE-362).
    const auto cfg = [&] { std::shared_lock lk(mtx_config_); return config_; }();

    // Epoch-zero means the timestamp was never set.
    if (ts == Timestamp{}) {
        return true;
    }

    const auto now = std::chrono::system_clock::now();
    const auto age = now - ts;

    return age > cfg.stale_threshold;
}

// -------------------------------------------------------------------------
// [S20 2026-08-24] The published-mid gate.
// -------------------------------------------------------------------------

void MarketDataFeed::apply_mid_gate(PairState& ps, const MarketDataConfig& cfg)
{
    const auto now = std::chrono::system_clock::now();

    // Book evidence, needed by both the gate escape and the grade verdict.
    //
    // Freshness is measured on ob_updated_at, NOT dex_updated_at.  Both
    // ingest_dexie (raw ticker BBO, which includes our OWN resting offers)
    // and ingest_competing_offers (dust-filtered, third-party-only, and
    // authoritative) write dex_best_bid/ask, but only the latter stamps
    // ob_updated_at.  When the full-offer fetch throws -- the exact
    // failure this change targets -- the raw ticker values survive with a
    // freshly re-stamped dex_updated_at, and trusting that would let
    // self-inclusive quotes satisfy the book-confirmation escape and mark
    // the mid valuation grade: the bot reading its own offers back as
    // proof the market agrees with it.  Epoch (never stamped) therefore
    // fails CLOSED here, unlike compute_mid's Case 0 where a positive
    // orderbook_mid already implies the ingest ran.
    //
    // Consequence worth stating: with enable_competitor_tracking off, no
    // pair ever earns book-based evidence and valuation grade rests
    // entirely on a fresh CEX leg.  That is the honest reading -- without
    // the filtered book there is no third-party book to speak of.
    // Three independent conditions, all required:
    //   * PROVENANCE -- the values in dex_best_bid/ask were written by the
    //     filtered third-party ingest, not by the raw self-inclusive
    //     ticker (bbo_from_filtered_book).  A timestamp cannot answer
    //     this: ingest_dexie overwrites the BBO every heartbeat.
    //   * RECENCY -- that ingest ran recently (ob_updated_at).
    //   * MOVEMENT -- the book is not frozen.  dex_updated_at records when
    //     we last LOOKED, so a book that has not moved in hours still
    //     reports zero age; dex_print_age counts heartbeats since the mid
    //     actually changed, which is the signal that was added for exactly
    //     this and never wired to a consumer until now.
    const bool book_moving =
        ps.dex_print_age <= kMaxConfirmingPrintAge;
    // [QUIET-BOOK review] PROVENANCE and RECENCY on their own, shared with
    // the quiet-book path below.
    const bool book_fetched_fresh = ps.bbo_from_filtered_book
        && ps.ob_updated_at != Timestamp{}
        && now - ps.ob_updated_at <= cfg.stale_threshold;
    const bool book_live = book_fetched_fresh && book_moving;
    // Confirming a gate rejection accepts either screening; marking
    // equity requires the independent one (see the PairState note).
    const bool dex_fresh       = book_live && ps.bbo_filter_had_anchor;
    const bool dex_fresh_grade = book_live
                              && ps.bbo_filter_had_independent_anchor;
    const bool book_two_sided =
        ps.dex_best_bid > 0.0 && ps.dex_best_ask > 0.0;
    const double book_spread_bps =
        compute_spread_bps(ps.dex_best_bid, ps.dex_best_ask);

    midgate::GateVerdict verdict = midgate::GateVerdict::Accept;
    midgate::Anchor anchor;
    if (cfg.mid_gate_enabled) {
        anchor = midgate::select_anchor(anchor_candidates(ps, cfg, now));
        midgate::GateInputs in;
        in.candidate_mid               = ps.mid_price;
        in.anchor                      = anchor;
        in.anchor_band_ratio           = cfg.mid_anchor_band_ratio;
        in.book_two_sided              = book_two_sided;
        in.book_fresh                  = dex_fresh;
        in.book_fresh_independent      = dex_fresh_grade;
        in.book_spread_bps             = book_spread_bps;
        in.book_confirm_max_spread_bps = cfg.mid_gate_book_confirm_max_spread_bps;
        in.last_accepted_mid           = ps.last_accepted_mid;
        in.max_step_frac               = cfg.mid_gate_max_step_frac;
        verdict = midgate::gate_mid(in);
    }

    if (verdict != midgate::GateVerdict::Accept) {
        // Once per rejection episode at warning; the recovery below logs
        // the episode's end.  A sustained rejection keeps the pair no-mid,
        // which Step 4 already reports through quote_valid.
        if (!ps.gate_reject_logged) {
            spdlog::warn("[MarketData] [S20] {} published mid {:.6f} "
                         "REJECTED ({}): anchor {:.6f} ({}) band {:.1f}x, "
                         "book two_sided={} fresh={} spread={:.0f}bps -- "
                         "publishing no mid until the book or the anchor "
                         "agrees",
                         ps.pair_name, ps.mid_price,
                         verdict == midgate::GateVerdict::RejectAnchor
                             ? "anchor-band" : "max-step",
                         anchor.value,
                         midgate::anchor_source_name(anchor.source),
                         cfg.mid_anchor_band_ratio,
                         book_two_sided, dex_fresh, book_spread_bps);
            ps.gate_reject_logged = true;
        }
        ps.mid_price           = 0.0;
        ps.mid_valuation_grade = false;
        ps.mid_live_grade      = false;
        return;
    }

    if (ps.gate_reject_logged && ps.mid_price > 0.0) {
        spdlog::info("[MarketData] [S20] {} mid {:.6f} accepted again -- "
                     "rejection episode over",
                     ps.pair_name, ps.mid_price);
    }
    ps.gate_reject_logged = false;

    if (ps.mid_price > 0.0) {
        ps.last_accepted_mid = ps.mid_price;
    }

    // Valuation grade: live evidence only.  A last-trade-only mid (empty or
    // one-sided book, no CEX leg) publishes for quoting logic but must not
    // mark equity or P&L -- that is the 0.75-print class of incident.
    // Finiteness is required here as well as at the ingester: this
    // predicate alone can grant valuation grade, so an invalid CEX leg
    // must never bless an otherwise-ungraded DEX candidate into equity
    // and P&L.  select_anchor already skips non-finite values, and this
    // keeps the grade path consistent with it.
    // [SYNTH] A synthetic quoting price never grants valuation grade.
    const bool cex_fresh = ps.cex_mid > 0.0
        && std::isfinite(ps.cex_mid)
        && !ps.cex_synthetic
        && (cfg.cex_freshness_threshold_sec <= 0.0
            || age_seconds(ps.cex_updated_at, now)
                   < cfg.cex_freshness_threshold_sec);

    // [SIDEQUALITY review round 6, PR #134] A HALF-DISLOCATED BOOK MUST NOT
    // MARK EQUITY, and until now it did.
    //
    // The grade above tested only that the book was two-sided and screened.
    // "Two-sided" is a presence test -- dex_best_bid > 0 && dex_best_ask > 0
    // -- with no price sanity in it at all, and the per-side verdicts
    // computed in ingest_competing_offers were read by Step 8 and the ladder
    // but never by this predicate.  So the live XCH/BYC book
    //
    //     bid 1.5000   ask 4.9995   bbo_mid 3.24975   anchor 1.41022765
    //
    // graded.  Its mid is 2.3044x the anchor, which is INSIDE
    // mid_anchor_band_ratio (3.0), so gate_mid returns Accept at its early
    // exit and never calls book_confirms -- the 10,769 bps spread is never
    // examined by anything.  The mid then reaches
    // asset_usd_pseudo_price/compute_portfolio_equity_usd (the max-drawdown
    // breaker) and the mark-to-market price callback (the rolling-window
    // loss breaker).  A 2.3x valuation error on one leg is a breaker trip.
    //
    // Gating the WHOLE expression, not just the book branch, is deliberate:
    // the published mid is the 70/30 blend, so a fresh CEX leg does not make
    // a 70%-junk-book mid side-safe.  Leaving `|| cex_fresh` ungated would
    // keep exactly this hole open for any pair that has a CoinGecko mapping.
    //
    // NOT re-referencing to the surviving side instead: that invents a price
    // the book does not contain, which is what types.hpp already refused to
    // do for the BBO.  Withholding the grade is the fail-closed answer.
    //
    // The mid itself still publishes -- quoting logic needs it, and Step 8
    // now re-references off the junk side.  Only VALUATION is withheld.  The
    // consequence on a persistently dislocated pair is that valuation falls
    // through to the S20 carry and, past valuation_carry_ttl_blocks, to a
    // DEGRADED cycle.  That is a real behaviour change on a dislocated
    // market and it is the correct direction.
    //
    // [review round 7, PR #134] THREE CORRECTIONS TO THE ROUND-6 PREDICATE,
    // which read `mid > 0 && book_sides_ok && ((two_sided && grade) || cex)`.
    //
    // (1) IT GATED MIDS THE BOOK NEVER TOUCHED.  book_sides_ok gated the
    //     WHOLE expression, including the `|| cex_fresh` branch reached when
    //     the book is ONE-SIDED.  compute_mid Case 2 refuses to derive any
    //     DEX mid from a one-sided book, so w_dex is 0 and the published mid
    //     is EXACTLY the CEX/anchor value -- yet a disqualified side that
    //     never entered that number withheld its grade.  Measured: a
    //     third-party-ask-only book at 4.0x the anchor published
    //     mid == anchor bit-for-bit and graded FALSE.  On the thin pairs we
    //     are routinely the only offer on a side (see ~line 2187), and
    //     engine.cpp records a prior incident of exactly this shape --
    //     requiring grade on a habitually one-sided pair "zeroed every USD
    //     figure in the bot on a single feed blip ... and did".  So the side
    //     verdicts now gate only when the book actually feeds the mid, and
    //     book_two_sided is the right discriminator: every compute_mid path
    //     that puts book prices into dex_mid needs both sides present.
    //
    // (2) IT WAS VACUOUS EXACTLY WHERE IT MATTERED.  The round-6 vacuity
    //     note argued: dex_fresh_grade implies bbo_filter_had_independent_
    //     anchor, hence ref_price > 0, hence the verdicts were genuinely
    //     computed.  That chain holds ONLY on the book branch, and the note
    //     said so -- while the expression relied on the flags for BOTH.  On
    //     the `|| cex_fresh` branch dex_fresh_grade is false, so nothing
    //     forces the verdicts to have been computed at all.  ingest_dexie
    //     resets them to TRUE and book_side_ref to 0 every heartbeat (~line
    //     573).  When the competing-offer fetch then throws -- the exact
    //     failure the S20 provenance flags exist for -- classify_sides never
    //     runs, book_sides_ok is trivially true, and a fresh CEX leg graded
    //     a 70%-raw, self-inclusive, unscreened BBO.  Permanently so with
    //     competitor tracking off.  book_side_ref is the witness that a real
    //     classification happened: it is zeroed by ingest_dexie and set only
    //     by classify_sides past its no-anchor early exit.
    //
    //     (The chain also breaks under mid_gate_enabled: false, where
    //     ref_price is never assigned -- it is computed inside
    //     `if (cfg.mid_gate_enabled)` -- while
    //     bbo_filter_had_independent_anchor is true from its
    //     `!cfg.mid_gate_enabled ||` short-circuit.  sides_examined is false
    //     there too, so that configuration now withholds grade on two-sided
    //     books rather than granting it on unexamined ones.)
    //
    // (3) THE PER-SIDE BAND ALONE DOES NOT MEAN "NOT DISLOCATED".  The
    //     round-6 comment promised "A HALF-DISLOCATED BOOK MUST NOT MARK
    //     EQUITY"; a 3.0x per-side band does not deliver that.  Anchor
    //     1.41022765, bid 1.5000, ask 4.2000: bid/anchor 1.064 and
    //     ask/anchor 2.978 are BOTH inside the band, so both sides stand,
    //     while the book's own spread is 9,474 bps and its mid 2.85 is
    //     2.02x the anchor -- a 102% valuation error, graded.  The incident
    //     ask was 3.545x; an ask only 16% lower defeated the whole fix.
    //     The header's own diagnostic ("one side moving ALONE always leaves
    //     a wide spread behind") was computed and never consulted here.
    //
    //     So the book must also agree with ITSELF, tested with the same
    //     scalar and the same shape mid_gate::book_confirms uses to decide
    //     whether a book may serve as evidence -- including its treatment of
    //     the unmeasurable cases, so the two cannot be configured or
    //     reasoned into conflict:
    //       * a CROSSED book has no measurable spread (compute_spread_bps
    //         returns 0), and classify_sides deliberately falls such a book
    //         through to the per-side band rather than judging it.  Crossed
    //         books are normal on Dexie (no matching engine), so this must
    //         NOT become a valuation blackout: the per-side band governs
    //         alone, exactly as it does in classify_sides.
    //       * agree_max 0 is the documented "bypass off" setting, i.e. the
    //         operator has withdrawn coherence as a reason to trust a book.
    //         It must not silently become a reason to DISTRUST every book:
    //         at 0 this conjunct stands down and the per-side band governs
    //         alone -- the round-6 behaviour, so the knob can never black
    //         out valuation bot-wide.
    //
    // Everything else about round 6 stands and is deliberate.  The mid still
    // PUBLISHES on a disqualified book -- quoting needs a price and Step 8
    // re-references off the junk side; only VALUATION is withheld, falling
    // to the S20 carry and, past valuation_carry_ttl_blocks, to a DEGRADED
    // cycle.  And it is still not re-referenced to the surviving side: that
    // invents a price the book does not contain.
    const bool book_sides_ok =
        ps.bid_side_anchor_ok && ps.ask_side_anchor_ok;
    // Witness that classify_sides actually had the chance to run against an
    // independent anchor this cycle.  NOT bbo_filter_had_independent_anchor
    // -- see (2).
    //
    // [REGRESSION FIXED 2026-09-02] This read `ps.book_side_ref > 0.0`,
    // which was the right idea reading the wrong field.  ref is 0 from a
    // single early exit in classify_sides that has TWO causes, and only one
    // is a reason to withhold:
    //
    //   NoAnchor      genuine data gap -- WITHHOLD, this is what b45c30f
    //                 closed and it stays closed;
    //   BandDisabled  band_ratio <= 1.0, the operator's DOCUMENTED
    //                 off-switch (config.hpp:2063) -- an opt-out, not a
    //                 gap, and withholding on it silently broke the switch.
    //
    // Measured on a clean 142-bps book with an anchor present, band 3.0
    // granted grade while bands 1.0 and 0.0 withheld it, dropping valuation
    // to the S20 carry and then to a DEGRADED cycle for no visible reason.
    //
    // [review round 9] AN EARLIER REVISION OF THIS COMMENT ENDED "The
    // off-switch costs the per-side band and nothing else", on the argument
    // that book_agrees_with_itself is independent of the band and fails the
    // 10,769-bps incident book at every band setting.  Both halves are true
    // and the conclusion is false, because that measurement holds agree_max
    // at 5,000 and uses an UNCROSSED book.  The coherence conjunct has TWO
    // documented stand-downs (see the note directly below it), and in either
    // one it passes every book:
    //
    //   band off + CROSSED book        -> book_spread_bps is 0, 0 <= 5,000
    //   band off + agree_max 0         -> the conjunct stands down outright
    //
    // In both, all three conjuncts of book_side_safe are vacuous at once and
    // the 3.24975 incident mid marks equity -- measured on this feed, not
    // argued.  Each stand-down is justified by "the per-side band governs
    // alone" and the band's off-switch was justified by the coherence test
    // being independent; each guard licensed by the other, with nothing
    // checking that both were live.  That is the close_out fail-open shape.
    //
    // So the witness needs to know whether a screen is still standing.  Both
    // inputs to that question are already locals here, and the DECISION is
    // made in the pure header (bookside::book_was_examined /
    // coherence_can_bite) rather than by re-deriving band_ratio here, because
    // nothing in cpp/tests constructs an Engine (TODO S36) -- a decision made
    // in this file is untestable, which is how b45c30f shipped through a
    // green suite in the first place.
    //
    // Note the ORDER: agree_max_bps must be computed before the witness that
    // now consumes it.
    //
    // [S33 2026-09-12] PER PAIR, not bot-wide.  This feed serves every pair,
    // so reading cfg.book_side_agree_max_spread_bps here applied one market's
    // ceiling to all of them.  ps.pair_name selects the override when the
    // pair has one.  The gate operand is deliberately NOT per-pair: it is the
    // published-mid gate's own threshold, and the min() below is what keeps a
    // per-pair value from ever being more permissive than the gate.
    const double agree_max_bps = bookside::effective_agree_max_spread_bps(
        cfg.agree_max_spread_bps_for(ps.pair_name),
        cfg.mid_gate_book_confirm_max_spread_bps);
    // Screened is unaffected by this argument, so the two documented escapes
    // keep working exactly as their tests pin them while the band is on. It
    // binds only when the band is off, which is when it is the last guard.
    const bool sides_examined = bookside::book_was_examined(
        ps.book_side_screen,
        bookside::coherence_can_bite(agree_max_bps, book_spread_bps));
    // NOTE THE ABSENT `book_spread_bps > 0.0` CONJUNCT, which
    // mid_gate::book_confirms does carry and which does NOT belong here.
    // compute_spread_bps returns 0 for a CROSSED book, and 0 satisfies the
    // ceiling below, so a crossed book passes this test and is judged by the
    // per-side band alone -- exactly as classify_sides judges it. Adding
    // `> 0.0` to mirror book_confirms would make every crossed cycle
    // ungraded, and crossed books are normal on Dexie (no matching engine).
    // book_confirms needs that conjunct because it is deciding whether the
    // book may OVERRIDE the gate; here we are only asking whether the book
    // contradicts itself, and an unmeasurable spread is not a contradiction.
    //
    // [review round 9] BOTH STAND-DOWNS BELOW ARE RETAINED AND BOTH ARE STILL
    // CORRECT -- they are what keep a crossed book, and the documented
    // agree_max 0 setting, from blacking out valuation bot-wide.  What
    // changed is that neither is any longer a SILENT one: each makes this
    // conjunct incapable of refusing anything, and `sides_examined` above now
    // knows that (bookside::coherence_can_bite) and refuses to treat the
    // band's off-switch as sufficient when it happens.  While the band is on,
    // nothing here is affected -- ACrossedBookIsStillJudgedByTheBandAlone and
    // DisablingTheBypassDoesNotBlackOutValuation both still pass unchanged.
    const bool book_agrees_with_itself =
        agree_max_bps <= 0.0         // coherence test switched off
        || book_spread_bps <= agree_max_bps;
    const bool book_side_safe =
        !book_two_sided
        || (sides_examined && book_sides_ok && book_agrees_with_itself);
    // [SYNTH] A mid a synthetic reference contributed to is never graded,
    // whatever else holds (compute_mid already keeps it off a DEX mid).
    // [QUIET-BOOK 2026-11-29] An opted-in pair's book may mark equity while
    // QUIET -- its mid unmoved past kMaxConfirmingPrintAge -- provided
    // everything else a live book needs holds: built from the filtered book,
    // freshly fetched, two-sided, with an independent anchor in the filter,
    // the sides checks above (book_side_safe) and the published-mid gate,
    // which has already refused a mid outside the anchor band. Valuation
    // only: dex_fresh / dex_fresh_grade, which the gate and quoting read,
    // are unchanged.
    //
    // [review] And NEAR that anchor: within
    // valuation_quiet_book_max_anchor_dev_bps of the one the gate chose (it
    // never reads the pair's own book). The gate's band is wide by design,
    // and a stuck listing would otherwise mark equity anywhere inside it.
    //
    // [review] Measured on the BOOK's own mid, not the published one, which
    // compute_mid may blend with the very leg the gate chose as anchor; and
    // 0 denies every quiet book, as documented.
    const double quiet_book_mid = book_two_sided
        ? (ps.dex_best_bid + ps.dex_best_ask) / 2.0 : 0.0;
    const bool quiet_book_near_anchor = quiet_book_mid > 0.0
        && anchor.value > 0.0 && std::isfinite(anchor.value)
        && cfg.valuation_quiet_book_max_anchor_dev_bps > 0.0
        && std::abs(std::log(quiet_book_mid / anchor.value)) * 10000.0
               <= cfg.valuation_quiet_book_max_anchor_dev_bps;
    const bool quiet_book_grade = cfg.valuation_quiet_book_for(ps.pair_name)
        && book_fetched_fresh
        && ps.bbo_filter_had_independent_anchor
        && quiet_book_near_anchor;
    const bool graded_base = ps.mid_price > 0.0
        && !ps.mid_synthetic
        && book_side_safe;
    // [review] The strict grade stays its own flag for the readers that need
    // live evidence (the peg-suspension observer, the revive loss budget).
    ps.mid_live_grade = graded_base
        && ((book_two_sided && dex_fresh_grade) || cex_fresh);
    ps.mid_valuation_grade = ps.mid_live_grade
        || (graded_base && book_two_sided && quiet_book_grade);
}

void MarketDataFeed::ingest_reference_anchor(const std::string& pair_name,
                                             double             implied_cross,
                                             double             peg_target)
{
    // [S20] Defence in depth against a non-finite anchor: the config
    // parser rejects these at startup, but an infinity stored here would
    // be silently dropped by select_anchor and leave the pair anchorless
    // -- the failure mode is invisible, so refuse it at both ends.
    const bool implied_ok = implied_cross > 0.0 && std::isfinite(implied_cross);
    const bool peg_ok     = peg_target    > 0.0 && std::isfinite(peg_target);
    if (peg_target > 0.0 && !peg_ok) {
        spdlog::warn("[MarketData] [S20] {}: ignoring non-finite peg_target",
                     pair_name);
    }

    std::unique_lock lock(mtx_pairs_);
    PairState& ps = get_or_create_pair(pair_name);
    ps.implied_cross     = implied_ok ? implied_cross : 0.0;
    ps.peg_target        = peg_ok ? peg_target : 0.0;
    ps.anchor_updated_at = std::chrono::system_clock::now();
}

// -------------------------------------------------------------------------
// check_arbitrage -- detect CEX-DEX price divergence
//
// Divergence (bps) = abs(dex_mid - cex_mid) / cex_mid * 10000
//
// When divergence exceeds arb_threshold_bps:
//   1. Build an ArbitrageSignal with direction and magnitude.
//   2. Store it as the latest signal for this pair.
//   3. Invoke the callback if registered.
//
// The CEX price is the denominator because CEX is the more liquid venue
// and therefore the more reliable reference price (Section 10).
// -------------------------------------------------------------------------

void MarketDataFeed::check_arbitrage(PairState& ps) {
    // [MEDIUM-1] Snapshot config under shared_lock (ISO/IEC 5055 -- CWE-362).
    const auto cfg = [&] { std::shared_lock lk(mtx_config_); return config_; }();

    // Compute DEX mid from raw dexie quotes (not the blended mid, which
    // already incorporates CEX and would dampen the divergence signal).
    double dex_mid = 0.0;
    if (ps.dex_best_bid > 0.0 && ps.dex_best_ask > 0.0) {
        dex_mid = (ps.dex_best_bid + ps.dex_best_ask) / 2.0;
    } else if (ps.dex_last_trade > 0.0
               && last_trade_is_fresh(ps,
                                      cfg.dex_last_trade_max_age_sec)) {
        dex_mid = ps.dex_last_trade;
    }

    if (dex_mid <= 0.0 || ps.cex_mid <= 0.0) {
        return;  // Insufficient data for comparison.
    }

    const double divergence_bps =
        std::abs(dex_mid - ps.cex_mid) / ps.cex_mid * 10000.0;

    if (divergence_bps < cfg.arb_threshold_bps) {
        return;  // Within tolerance; no signal.
    }

    // Determine direction: which venue is cheaper?
    const ArbitrageDirection direction =
        (dex_mid < ps.cex_mid) ? ArbitrageDirection::DexCheap
                               : ArbitrageDirection::CexCheap;

    const auto now = std::chrono::system_clock::now();

    ArbitrageSignal signal{
        ps.pair_name,
        dex_mid,
        ps.cex_mid,
        divergence_bps,
        direction,
        now
    };

    spdlog::info("ARBITRAGE SIGNAL: pair={} dex={:.6f} cex={:.6f} "
                 "divergence={:.1f}bps direction={}",
                 ps.pair_name, dex_mid, ps.cex_mid,
                 divergence_bps, to_string(direction));

    // Store as latest signal.
    {
        std::unique_lock lock(mtx_arb_);
        latest_arb_.insert_or_assign(ps.pair_name, signal);
    }

    // MEDIUM-6 FIX: Copy arb_callback_ under shared lock before invoking,
    // to prevent a data race with set_arb_callback() which writes under
    // unique lock on the same mutex.  The copy is made under lock; the
    // invocation happens outside the lock to avoid holding it during an
    // arbitrary user callback (which could block or re-enter).
    // ISO/IEC 5055 -- CWE-362 (data race) elimination.
    // ISO/IEC 27001:2022 -- lock-free invocation avoids deadlock risk.
    ArbitrageCallback cb_copy;
    {
        std::shared_lock lock(mtx_config_);
        cb_copy = arb_callback_;
    }
    if (cb_copy) {
        try {
            cb_copy(signal);
        } catch (const std::exception& e) {
            spdlog::error("Arbitrage callback threw: {}", e.what());
        }
    }
}

// -------------------------------------------------------------------------
// append_price_history -- circular buffer management
//
// Appends (block_height, price) to the per-pair deque.  If the deque
// exceeds capacity, the oldest entry is evicted from the front.
//
// Duplicate block heights are skipped (idempotent refresh calls).
// -------------------------------------------------------------------------

void MarketDataFeed::append_price_history(const std::string& pair_name,
                                           BlockHeight         block,
                                           double              price,
                                           double              spread_bps) {
    // [MEDIUM-1] Snapshot config under shared_lock (ISO/IEC 5055 -- CWE-362).
    const auto cfg = [&] { std::shared_lock lk(mtx_config_); return config_; }();

    std::unique_lock lock(mtx_history_);

    auto& deq = history_[pair_name];

    // Skip duplicate: if the last entry has the same block height, this is
    // a repeated refresh for the same block.
    if (!deq.empty() && deq.back().block_height == block) {
        // Update the price in place (data may have been refined within the
        // same block if multiple ingest calls occurred).
        deq.back().price = price;
        deq.back().spread_bps = spread_bps;
        return;
    }

    // Append new observation.
    deq.push_back(PriceHistoryEntry{block, price, spread_bps});

    // Evict oldest if over capacity.
    while (deq.size() > cfg.price_history_capacity) {
        deq.pop_front();
    }
}

// -------------------------------------------------------------------------
// publish_snapshot -- convert PairState to MarketSnapshot and write to State
//
// The MarketSnapshot is the canonical data structure consumed by strategy
// and risk layers.  It uses mojos (int64_t) for monetary fields, so we
// convert double prices to mojos here.
//
// Conversion: mojos = price_in_xch * kMojosPerXch (for XCH-denominated pairs)
//
// For generality, we store the raw double mid as a mojo value using a
// fixed-point approach: mojos = round(price * 10^12).  This is exact for
// XCH-denominated pairs and a reasonable approximation for CAT-denominated
// pairs where the "mojos" represent the smallest CAT unit.
// -------------------------------------------------------------------------

void MarketDataFeed::publish_snapshot(const PairState& ps) {
    // Convert double prices to mojos via fixed-point multiplication.
    // For XCH-denominated pairs, 1.0 = 1 XCH = 10^12 mojos.
    // We use a lambda to avoid repetitive static_cast noise.
    auto to_mojos = [](double price) -> Mojo {
        if (price <= 0.0) {
            return 0;
        }
        // Round to nearest mojo -- CHECKED. Chia prices of a few dollars fit
        // easily, but nothing upstream bounds every input (a synthetic cross
        // of a near-worthless coin is 1e8 per XCH, 1e20 scaled), and
        // llround on an out-of-range double is undefined. 0 publishes "no
        // price", which every consumer already handles.
        return to_mojo_checked(price * static_cast<double>(kMojosPerXch))
            .value_or(0);
    };

    MarketSnapshot snap;
    snap.pair_name  = ps.pair_name;
    snap.mid_price  = to_mojos(ps.mid_price);
    snap.best_bid   = to_mojos(ps.dex_best_bid);
    snap.best_ask   = to_mojos(ps.dex_best_ask);
    snap.spread_bps = ps.spread_bps;
    snap.cex_mid    = to_mojos(ps.cex_mid);
    snap.volume_24h = to_mojos(ps.volume_24h);
    snap.last_block = ps.last_block;
    snap.updated_at = ps.dex_updated_at;

    // [S20 2026-08-24] Valuation-trust flags.  Set on EVERY publish -- the
    // struct default is true only so hand-built snapshots keep their
    // pre-S20 behaviour.
    snap.mid_valuation_grade = ps.mid_valuation_grade;
    snap.mid_live_grade      = ps.mid_live_grade;
    snap.mid_synthetic       = ps.mid_synthetic && ps.mid_price > 0.0;
    snap.dex_print_age       = ps.dex_print_age;
    snap.is_stale            = ps.is_stale;

    // [SIDEQUALITY 2026-09-01] Per-side anchor agreement, carried through
    // on every publish for the same reason as the flags above: the struct
    // defaults are permissive so hand-built snapshots keep their previous
    // behaviour, which makes an unset field indistinguishable from a
    // deliberately trusted one unless the publisher always writes it.
    snap.bid_side_anchor_ok = ps.bid_side_anchor_ok;
    snap.ask_side_anchor_ok = ps.ask_side_anchor_ok;
    snap.book_side_ref      = to_mojos(ps.book_side_ref);
    snap.touches_third_party = ps.touches_third_party;

    // Write to shared State (thread-safe; State::update_market acquires
    // its own internal mutex).
    state_.update_market(snap);
}

// =========================================================================
// Competitor tracking methods
// =========================================================================

// -------------------------------------------------------------------------
// ingest_competing_offers -- parse and store individual competing offers
//
// Called from the engine after fetching the full order book from dexie.
// Filters out own offers, tracks competing offers, and detects new competitors.
// -------------------------------------------------------------------------

void MarketDataFeed::ingest_competing_offers(
    const std::string&                 pair_name,
    const std::vector<CompetingOffer>& competing_offers,
    const std::unordered_set<std::string>& own_offer_ids,
    std::int64_t base_mojos_per_unit,
    std::int64_t quote_mojos_per_unit)
{
    // [MEDIUM-1] Snapshot config under shared_lock (ISO/IEC 5055 -- CWE-362).
    const auto cfg = [&] { std::shared_lock lk(mtx_config_); return config_; }();

    if (!cfg.enable_competitor_tracking) {
        return;  // Feature disabled; no-op.
    }

    // [S20 2026-08-24] Ordering guard.  The per-offer filter below can only
    // reject absurd offers if an anchor already exists, so the engine must
    // inject anchors BEFORE ingesting a cycle's offers.  Getting that
    // backwards is invisible in normal operation and catastrophic exactly
    // once -- on a process's first cycle, where it lets a coherent
    // two-sided junk book through and straight into the gate's
    // book-confirmation escape.  That defect shipped in this change's own
    // first cut and survived three review rounds, so it gets a runtime
    // alarm rather than only a test.
    if (cfg.mid_gate_enabled) {
        std::unique_lock plk(mtx_pairs_);
        PairState& ps0 = get_or_create_pair(pair_name);
        if (ps0.anchor_updated_at == Timestamp{}
            && !ps0.anchor_order_warned) {
            ps0.anchor_order_warned = true;
            spdlog::warn("[MarketData] [S20] {}: ingesting offers before any "
                         "reference anchor was injected -- the outlier "
                         "filter has nothing to anchor on this cycle.  The "
                         "engine must call ingest_reference_anchor() before "
                         "the ingest loop; if this repeats, the heartbeat "
                         "ordering has regressed",
                         pair_name);
        }
    }

    // Snapshot the current reference price for outlier detection.
    //
    // [S20 2026-08-24] With the gate enabled, the reference is the
    // INDEPENDENT anchor chain (CEX > implied cross > AMM > fair value >
    // peg), never this pair's own previous mid.  The old self-referential
    // fallback was the lock-in mechanism of the 187.461980 incident: once
    // the published mid was junk, honest ~1.0 offers deviated ~9900 bps
    // from it and were rejected here while the junk offer passed -- and
    // the filter was skipped entirely on the first cycle (ref == 0), which
    // is how a fresh restart re-poisoned within 40 minutes.  On stablecoin
    // pairs the peg anchor exists from cycle 1, so neither failure mode
    // survives.  With the gate disabled the legacy chain applies.
    // ref_price is the ANCHOR (0 when none exists this cycle); legacy_ref
    // is the near reference the pre-S20 filter used, kept as the fallback
    // for anchorless pairs so they are never left unfiltered.
    double ref_price   = 0.0;
    double legacy_ref  = 0.0;
    {
        std::shared_lock plk(mtx_pairs_);
        auto it = pairs_.find(pair_name);
        if (it != pairs_.end()) {
            const PairState& ps = it->second;
            if (cfg.mid_gate_enabled) {
                ref_price = midgate::select_anchor(
                    anchor_candidates(ps, cfg,
                                      std::chrono::system_clock::now()))
                    .value;
                // Anchorless fallback: this pair's own last ACCEPTED mid,
                // never a raw cex_mid.
                //
                // anchor_candidates deliberately drops an EXPIRED CEX
                // sample, so reintroducing that same stale value here as
                // the tight 20% near reference would undo the freshness
                // check by the back door -- and worse, permanently: after
                // a genuine move of more than 20% every honest offer is
                // discarded against the obsolete price, so the filtered
                // book can never rebuild and valuation grade can never
                // return.  last_accepted_mid at least tracks prices this
                // gate has already vetted, and it moves with the market.
                legacy_ref = ps.last_accepted_mid;
            } else {
                // Pre-S20 behaviour, unchanged.
                legacy_ref = ps.cex_mid > 0.0 ? ps.cex_mid : ps.mid_price;
            }
        }
    }

    // Which reference actually screened this book (0 = none available, so
    // nothing was screened at all).
    const double offer_ref_used = ref_price > 0.0 ? ref_price : legacy_ref;

    // Filter out own offers and offers below minimum size threshold.
    std::vector<CompetingOffer> filtered;
    filtered.reserve(competing_offers.size());

    for (const auto& offer : competing_offers) {
        // Skip our own offers.
        if (own_offer_ids.count(offer.offer_id) > 0) {
            continue;
        }

        // Skip dust offers (not from serious market makers).
        // Scale threshold proportionally for non-XCH denominations.
        // Bid-side offers are denominated in the QUOTE asset, so use
        // quote_mojos_per_unit; ask-side offers are in the BASE asset.
        //   Ask (offered=base): XCH 1e12 mpu -> min ~1 XCH = 1e12 mojos
        //   Bid (offered=quote): wUSDC 1e3 mpu -> min ~1 wUSDC = 1e3 mojos
        //
        // NOTE: The lower-bound floor used to be `side_mpu` (one full unit),
        // but that masked the `min_competitor_offer_size` config knob on
        // low-volume pairs like XCH/BYC where typical ask sizes are
        // 0.1-0.5 XCH.  Floor is now 1/10 of a unit so the configured
        // threshold actually controls filtering for thin pairs.
        const std::int64_t side_mpu = (offer.side == Side::Bid)
            ? quote_mojos_per_unit : base_mojos_per_unit;
        // NOTE: use double for the intermediate multiplication.  With the
        // default 1 XCH threshold (1e12) and XCH side_mpu (1e12), the
        // integer product 1e12 * 1e12 = 1e24 overflows int64; the prior
        // `max(side_mpu, ...)` floor masked the garbage, but with the
        // lowered floor below the overflow would let dust through.
        const double scaled = static_cast<double>(cfg.min_competitor_offer_size)
                            * static_cast<double>(side_mpu)
                            / static_cast<double>(kMojosPerXch);
        const Mojo effective_min = std::max(
            static_cast<Mojo>(side_mpu / 10),
            static_cast<Mojo>(scaled));
        if (offer.size < effective_min) {
            continue;
        }

        // Outlier price filter: reject offers implausibly far from the
        // reference.  Prevents fat-finger / erroneous offers (e.g. a $22.38
        // bid when market is $2.24) from corrupting ob_mid or the
        // competitive anchor.
        //
        // [S20 2026-08-24] Two regimes, matching where the reference came
        // from -- and note they use DIFFERENT widths on purpose.
        //
        // Anchored regime (gate on, independent anchor available): the
        // reference is a far anchor (peg/implied-cross/CEX) that asserts
        // PLAUSIBILITY, not location.  Two things follow.  A genuine 25%
        // depeg puts honest offers 2500 bps off the peg, so a tight test
        // would strip exactly the evidence the depeg detector needs.  And
        // filtering at the GATE's own band (3x) would make the gate's
        // book-confirmation escape unreachable: a real beyond-band move
        // would lose every offer near the new market before the book was
        // assembled, so no two-sided book could ever confirm it.  Hence
        // the wider absurdity bound.
        //
        // Near regime (gate off, or no anchor this cycle): the reference
        // is the pair's own previous mid or a CEX mid, which DOES assert
        // location, so the historical tight 2000 bps test applies.  Note
        // the fallback to the pair's own mid is retained here even under
        // the gate -- dropping it would leave anchorless pairs with no
        // offer filter at all, a strict weakening versus the pre-S20
        // behaviour.  Self-reference is acceptable for removing absurd
        // individual offers; it is only unacceptable as the authority on
        // the published mid, which is what the gate now handles.
        const double offer_ref = offer_ref_used;
        if (offer_ref > 0.0) {
            const double offer_price = static_cast<double>(offer.price)
                                       / static_cast<double>(kMojosPerXch);
            bool outlier;
            if (cfg.mid_gate_enabled) {
                // Wide bound on BOTH gated paths, anchored or not.
                //
                // The anchorless path used the tight 20% near test against
                // last_accepted_mid, which made the gate's own step escape
                // unreachable: a genuine move past mid_gate_max_step_frac
                // (50%) is by definition past 20%, so every honest offer
                // was stripped before a book could form -- and gate_mid
                // then had no two-sided book to confirm the move it had
                // just rejected.  The pair stayed no-mid permanently while
                // the header promised exactly the opposite.  The bound
                // must therefore exceed the step limit, not sit under it.
                const double bound = midgate::offer_absurdity_ratio(
                    cfg.mid_anchor_band_ratio, cfg.mid_gate_max_step_frac);
                const double ratio = offer_price / offer_ref;
                outlier = ratio > bound || ratio < 1.0 / bound;
            } else {
                const double dev_bps = std::abs(offer_price - offer_ref)
                                       / offer_ref * 10000.0;
                outlier = dev_bps > kOutlierPriceThresholdBps;
            }
            if (outlier) {
                spdlog::debug("[MarketData] {} outlier offer {}: "
                              "price={:.6f} vs ref={:.6f} ({}) -- skipping",
                              pair_name, offer.offer_id, offer_price,
                              offer_ref,
                              ref_price > 0.0 ? "anchor" : "last-accepted");
                continue;
            }
        }

        filtered.push_back(offer);
    }

    // Capture count and emptiness before move.
    const auto ingested_count = filtered.size();
    const bool is_empty = (ingested_count == 0);

    // Store the filtered list under lock, and also update the dex
    // best bid/ask from dust-filtered offers.  The Dexie ticker API
    // reports top-of-book prices regardless of offer size, so a 5-mojo
    // dust offer can set the "best bid" or "best ask".  By recomputing
    // BBO from the filtered (non-dust) offers we ensure mid-price
    // calculations reflect only meaningful liquidity.
    {
        // Compute best bid/ask from filtered offers BEFORE move.
        double filtered_best_bid = 0.0;
        double filtered_best_ask = 0.0;
        for (const auto& fo : filtered) {
            const double px = static_cast<double>(fo.price)
                              / static_cast<double>(kMojosPerXch);
            if (fo.side == Side::Bid) {
                if (px > filtered_best_bid)
                    filtered_best_bid = px;
            } else {  // Ask
                if (filtered_best_ask <= 0.0 || px < filtered_best_ask)
                    filtered_best_ask = px;
            }
        }

        // Compute the order-book mid from the filtered book.
        // This must happen BEFORE the move into competing_offers_.
        //
        // Layers 1-3 all live inside compute_orderbook_mid():
        //   1. the invariant best_bid <= mid <= best_ask, enforced last and
        //      logged at warning level when it binds;
        //   2. a continuous blend from the Stoikov micro-price toward the
        //      plain BBO midpoint as the relative spread widens;
        //   3. one-sided (-> no mid), degenerate and zero-depth books.
        //
        // Two ad-hoc guards used to sit here instead and neither was
        // sufficient.  The first clamped the micro-price to the BBO midpoint
        // once it deviated more than 10% from it -- a discontinuity that fired
        // on the wide books and did nothing on the merely-bad ones.  The
        // second floored/capped to the BBO but only at debug level, so
        // BYC/wUSDC.b published a "mid" sitting EXACTLY on its best ask
        // (1.144728, block 9087661) for over a day without a single warning.
        // Capping to the ask is not a fix for a mid that wanted to be above
        // the ask; the weighting itself had to degrade, which is Layer 2.
        // [2026-08-01 adversarial review, finding 2] Thread the per-side
        // mojo denominations so the estimator can value bid depth (quote
        // mojos) and ask depth (base mojos) in a common numeraire before
        // the micro-price depth weighting.
        const OrderbookMidParams ob_params{
            cfg.orderbook_mid_depth,
            cfg.microprice_narrow_bps,
            cfg.microprice_wide_bps,
            base_mojos_per_unit,
            quote_mojos_per_unit,
        };
        const OrderbookMid ob = cfg.orderbook_mid_enabled
            ? compute_orderbook_mid(filtered, ob_params, pair_name)
            : OrderbookMid{};
        const double ob_mid = ob.mid;

        // [review round 5] Compute the per-side verdict HERE, before the
        // competitors lock, so the book and the verdict that measured it
        // are written in ONE critical section and cannot desync.  See
        // get_competing_book().
        //
        // DERIVED, not read straight from config: the bypass must never be
        // WIDER than the published-mid gate's own confirmation threshold.
        // Both are ceilings on an accept condition over the same spread, so
        // a wider bypass trusts whole a book the gate would not confirm --
        // see the direction argument on effective_agree_max_spread_bps.
        // (This read max() until review round 6, which is the fail-open
        // direction; the fail-closed cost of min() is documented there.)
        //
        // ref_price, NOT offer_ref_used.  offer_ref_used falls back to this
        // pair's own last accepted mid, and letting a pair's own history
        // disqualify a side of its own book is the self-referential lock-in
        // that made the 187.461980 mid unkillable.  Only an INDEPENDENT
        // anchor may disqualify.
        //
        // [S33 2026-09-12] PER PAIR: pair_name selects this pair's own
        // ceiling when it has one, and the bot-wide value otherwise.  The
        // gate operand stays global -- see agree_max_spread_bps_for().
        const double agree_max =
            bookside::effective_agree_max_spread_bps(
                cfg.agree_max_spread_bps_for(pair_name),
                cfg.mid_gate_book_confirm_max_spread_bps);
        const auto sq = bookside::classify_sides(
            filtered_best_bid, filtered_best_ask, ref_price,
            cfg.book_side_anchor_band_ratio, agree_max);

        std::unique_lock lock(mtx_competitors_);
        competing_offers_[pair_name] = std::move(filtered);
        competing_book_quality_[pair_name] =
            BookQuality{sq.bid_ok, sq.ask_ok, sq.ref};

        // Override dex BBO when the filtered book has meaningful offers.
        // This requires mtx_pairs_ -- we can't nest it under mtx_competitors_
        // (lock ordering), so we release competitors lock first and
        // acquire pairs lock separately.
        lock.unlock();

        {
            std::unique_lock plk(mtx_pairs_);
            PairState& ps = get_or_create_pair(pair_name);
            // [SELF-PRICE FIX 2026-07-31] The filtered book is AUTHORITATIVE,
            // including when it is empty on a side.
            //
            // Previously each side was overridden only when the filtered value
            // was > 0.  ingest_dexie() (see ~line 437) writes the RAW dexie BBO,
            // which includes OUR OWN resting offers.  So when every offer on a
            // side was ours, the filter produced 0, no override fired, and the
            // raw self-inclusive price survived into compute_mid() at 70%
            // weight -- the bot read its own quote back as the market and then
            // quoted against it.  On the thin pairs (BYC, DBX) we are routinely
            // the only offer, so this was the normal case, not an edge case.
            //
            // "No third-party offer on this side" must be reported as 0 (no
            // data), never as our own price.  These fields are 0 before the
            // first ingest, so downstream consumers already handle 0.
            const bool self_only_bid = (filtered_best_bid <= 0.0);
            const bool self_only_ask = (filtered_best_ask <= 0.0);
            if (self_only_bid || self_only_ask) {
                spdlog::warn("[MarketData] {}: no third-party {} -- reporting "
                             "no-data rather than our own quote",
                             pair_name,
                             (self_only_bid && self_only_ask) ? "bid or ask"
                                 : (self_only_bid ? "bid" : "ask"));
            }
            ps.dex_best_bid = filtered_best_bid > 0.0 ? filtered_best_bid : 0.0;
            ps.dex_best_ask = filtered_best_ask > 0.0 ? filtered_best_ask : 0.0;
            // [S20] These ARE third-party filtered values (including the
            // authoritative zeroes above), so the BBO may now serve as
            // independent book evidence until ingest_dexie overwrites it
            // -- provided the filter actually had something to screen
            // against.  With the gate off the legacy near-reference filter
            // is what is configured, so that counts as screened.
            ps.bbo_from_filtered_book = true;
            // Screened against SOME reference -- an independent anchor
            // when one exists, otherwise this pair's own last accepted
            // mid.  Both count, and that does not weaken the anchored
            // path: gate_mid reaches the step escape only when no anchor
            // exists, and the anchor-band escape only when one does, so
            // the two are mutually exclusive by construction.  Requiring
            // an ANCHOR here left the step escape permanently unreachable
            // for genuinely anchorless pairs.
            ps.bbo_filter_had_anchor  =
                !cfg.mid_gate_enabled || offer_ref_used > 0.0;
            // Only an INDEPENDENT anchor earns valuation grade and
            // triangle-leg eligibility; our own last accepted mid does
            // not, or a junk cycle-1 publication would launder itself
            // into evidence on cycle 2.
            ps.bbo_filter_had_independent_anchor =
                !cfg.mid_gate_enabled || ref_price > 0.0;
            // [SIDEQUALITY 2026-09-01] Per-side agreement with the anchor.
            //
            // ref_price, NOT offer_ref_used.  offer_ref_used falls back to
            // this pair's own last accepted mid, and letting a pair's own
            // history disqualify a side of its own book is precisely the
            // self-referential lock-in that made the 187.461980 mid
            // unkillable: once the history is junk, the honest side looks
            // wrong and gets demoted, which preserves the junk.  Only an
            // INDEPENDENT anchor may disqualify.  Absent one, ref stays 0
            // and both sides remain trusted -- unexamined, and recorded as
            // such.
            {
                // The verdict was computed above, beside the offers it
                // measured; this only mirrors it onto PairState for the
                // snapshot consumers (Step 8).  Consumers that read the
                // OFFERS must use get_competing_book() instead, or they
                // reintroduce the desync this arrangement exists to close.
                ps.bid_side_anchor_ok = sq.bid_ok;
                ps.ask_side_anchor_ok = sq.ask_ok;
                ps.book_side_ref      = sq.ref;
                // Carried verbatim: only classify_sides knows whether ref
                // is 0 because nothing could screen the book or because the
                // operator switched the band off.  Re-deriving this from
                // cfg.book_side_anchor_band_ratio here would put the
                // decision back in a file no test can construct.
                ps.book_side_screen   = sq.outcome;
                if (!sq.bid_ok || !sq.ask_ok) {
                    // Warn, not debug.  A disqualified side changes which
                    // reference three downstream gates use, and the whole
                    // reason this exists is that the previous behaviour
                    // (silently suppressing every tier) was invisible at
                    // info level.
                    spdlog::warn("[MarketData] {}: book side disqualified vs "
                                 "anchor {:.8f} (band {:.1f}x) -- bid {:.8f} "
                                 "{}, ask {:.8f} {}",
                                 pair_name, sq.ref,
                                 cfg.book_side_anchor_band_ratio,
                                 filtered_best_bid,
                                 sq.bid_ok ? "ok" : "DISQUALIFIED",
                                 filtered_best_ask,
                                 sq.ask_ok ? "ok" : "DISQUALIFIED");
                } else if (sq.bypassed) {
                    spdlog::debug("[MarketData] {}: book is internally "
                                  "coherent -- both sides trusted whole",
                                  pair_name);
                }
            }
            // Publish unconditionally, INCLUDING the "no usable mid" zero.
            // The old `if (ob_mid > 0.0)` made this field sticky: once a book
            // went one-sided or empty the last good mid stayed in place and
            // compute_mid() kept serving it indefinitely.  Harmless while a
            // one-sided book still produced a number; actively worse now that
            // Layer 3 refuses to invent one, because the refusal would be
            // silently converted into a frozen price -- the exact failure
            // dex_print_age was added to detect.
            if (cfg.orderbook_mid_enabled) {
                ps.orderbook_mid = ob_mid;
                ps.orderbook_spread_bps =
                    compute_spread_bps(ps.dex_best_bid, ps.dex_best_ask);
            }
            // [S20] Stamp the orderbook mid's OWN age.  This method is the
            // field's only writer, so compute_mid can now distinguish "the
            // fetch keeps succeeding" from "the fetch has been throwing for
            // 12 hours and this number is an artifact".
            ps.ob_updated_at  = std::chrono::system_clock::now();
            ps.dex_updated_at = std::chrono::system_clock::now();

            // [PRINT-AGE 2026-07-31] dex_updated_at is rewritten here on every
            // heartbeat regardless of whether the price moved, so it can never
            // expose a frozen book: BYC/wUSDC.b held exactly 1.1030 for 26+
            // consecutive snapshots (longest freeze 30.4h) while reporting an
            // age of 0 seconds.  Count heartbeats since the mid last actually
            // moved instead.  Signal only -- no consumer gates on it yet.
            const double new_mid =
                ob_mid > 0.0
                    ? ob_mid
                    : ((filtered_best_bid > 0.0 && filtered_best_ask > 0.0)
                           ? (filtered_best_bid + filtered_best_ask) / 2.0
                           : 0.0);
            if (new_mid > 0.0) {
                constexpr double kPrintMoveThreshold = 1e-4;  // 1 bp
                if (ps.last_dex_print <= 0.0
                    || std::abs(new_mid / ps.last_dex_print - 1.0)
                           > kPrintMoveThreshold)
                {
                    ps.last_dex_print = new_mid;
                    ps.dex_print_age  = 0;
                } else {
                    ++ps.dex_print_age;
                }
            }

            spdlog::debug("[MarketData] Dust-filtered BBO for {}: "
                          "bid={:.6f} ask={:.6f} ob_mid={:.6f}",
                          pair_name, filtered_best_bid, filtered_best_ask,
                          ob_mid);
        }
    }

    // Update competitor metrics based on the newly ingested offers.
    if (is_empty) {
        // No competing offers remain: remove stale metrics so the competitor
        // effectively disappears from downstream views.
        std::unique_lock lock(mtx_competitor_metrics_);
        competitor_metrics_.erase(pair_name);
    } else {
        // Non-empty offer set: recompute metrics.
        // Note: compute_competitor_metrics() acquires its own locks internally,
        // so we don't hold any lock here (no nested lock risk).
        compute_competitor_metrics(pair_name);
    }

    spdlog::debug("MarketDataFeed: ingested {} competing offers for pair={}",
                  ingested_count, pair_name);
}

// -------------------------------------------------------------------------
// compute_competitor_metrics -- analyze competing offers and compute metrics
//
// Computes:
//   - Best competing bid/ask spreads vs mid-price
//   - Tightest competing two-sided spread
//   - Depth counts (number of offers per side)
//   - Detection of new competitors
//
// Returns std::nullopt if competitor tracking is disabled or no competing
// offers exist for this pair.
// -------------------------------------------------------------------------

std::optional<CompetitorMetrics> MarketDataFeed::compute_competitor_metrics(
    const std::string& pair_name)
{
    // [MEDIUM-1] Snapshot config under shared_lock (ISO/IEC 5055 -- CWE-362).
    const auto cfg = [&] { std::shared_lock lk(mtx_config_); return config_; }();

    if (!cfg.enable_competitor_tracking) {
        return std::nullopt;
    }

    // Read mid-price directly from the pair's raw DEX quotes so that the
    // calculation works even before refresh() has been called.  get_mid_price()
    // returns the cached ps.mid_price which is only populated by refresh();
    // reading the raw dex_best_bid/ask avoids that dependency.
    double mid_price = 0.0;
    {
        std::shared_lock lock(mtx_pairs_);
        auto it = pairs_.find(pair_name);
        if (it != pairs_.end()) {
            mid_price = compute_mid(it->second);
        }
    }

    // Read competing offers under shared lock.
    std::vector<CompetingOffer> offers;
    {
        std::shared_lock lock(mtx_competitors_);
        auto it = competing_offers_.find(pair_name);
        if (it == competing_offers_.end() || it->second.empty()) {
            return std::nullopt;  // No competing offers.
        }
        offers = it->second;
    }

    // Separate bids and asks.
    std::vector<double> bid_prices;
    std::vector<double> ask_prices;

    for (const auto& offer : offers) {
        // Convert mojos to double for spread calculation.
        const double price = static_cast<double>(offer.price) / static_cast<double>(kMojosPerXch);

        if (offer.side == Side::Bid) {
            bid_prices.push_back(price);
        } else {
            ask_prices.push_back(price);
        }
    }

    // Compute best competing bid (highest price) and best competing ask (lowest price).
    double best_competing_bid = 0.0;
    double best_competing_ask = 0.0;

    if (!bid_prices.empty()) {
        best_competing_bid = *std::max_element(bid_prices.begin(), bid_prices.end());
    }

    if (!ask_prices.empty()) {
        best_competing_ask = *std::min_element(ask_prices.begin(), ask_prices.end());
    }

    // Compute spreads in basis points relative to mid-price.
    // Guard against zero/invalid mid-price: BPS math requires valid mid-price,
    // but depth counts are always available.
    double best_competing_bid_bps = 0.0;
    double best_competing_ask_bps = 0.0;
    double best_competing_spread_bps = 0.0;

    if (mid_price > 0.0) {
        best_competing_bid_bps =
            (best_competing_bid > 0.0)
                ? ((mid_price - best_competing_bid) / mid_price) * 10'000.0
                : 0.0;

        best_competing_ask_bps =
            (best_competing_ask > 0.0)
                ? ((best_competing_ask - mid_price) / mid_price) * 10'000.0
                : 0.0;

        // Compute tightest competing spread: the two-sided spread from best bid/ask.
        // This is what we feed into SpreadOptimizer as best_competing_bps.
        if (best_competing_bid > 0.0 && best_competing_ask > 0.0) {
            const double spread = (best_competing_ask - best_competing_bid) / mid_price;
            best_competing_spread_bps = spread * 10'000.0;
        }
    }

    // Check if this is a new competitor (first time seeing any competing offers).
    bool new_competitor_detected = false;
    {
        std::shared_lock lock(mtx_competitor_metrics_);
        auto it = competitor_metrics_.find(pair_name);
        if (it == competitor_metrics_.end() || it->second.num_competing_offers == 0) {
            new_competitor_detected = true;
        }
    }

    // Assemble metrics.
    CompetitorMetrics metrics;
    metrics.pair_name                 = pair_name;
    metrics.num_competing_offers      = offers.size();
    metrics.best_competing_bid_bps    = best_competing_bid_bps;
    metrics.best_competing_ask_bps    = best_competing_ask_bps;
    metrics.best_competing_spread_bps = best_competing_spread_bps;
    metrics.competing_depth_bids      = bid_prices.size();
    metrics.competing_depth_asks      = ask_prices.size();
    metrics.new_competitor_detected   = new_competitor_detected;
    metrics.last_updated              = std::chrono::system_clock::now();

    // Store under lock.
    {
        std::unique_lock lock(mtx_competitor_metrics_);
        competitor_metrics_[pair_name] = metrics;
    }

    // Log warning if tight competing spread detected.
    if (best_competing_spread_bps > 0.0 &&
        best_competing_spread_bps < cfg.competitor_alert_threshold_bps) {
        spdlog::warn("MarketDataFeed: tight competitor detected on pair={}, "
                     "competing_spread={:.1f}bps (threshold={:.1f}bps)",
                     pair_name, best_competing_spread_bps,
                     cfg.competitor_alert_threshold_bps);
    }

    if (new_competitor_detected) {
        spdlog::info("MarketDataFeed: new competitor(s) detected on pair={}, "
                     "num_offers={}, best_spread={:.1f}bps",
                     pair_name, metrics.num_competing_offers,
                     best_competing_spread_bps);
    }

    return metrics;
}

// -------------------------------------------------------------------------
// Public accessor methods for competitor metrics
// -------------------------------------------------------------------------

std::optional<CompetitorMetrics> MarketDataFeed::get_competitor_metrics(
    const std::string& pair_name) const
{
    const bool tracking = [&] {
        std::shared_lock lk(mtx_config_);
        return config_.enable_competitor_tracking;
    }();
    if (!tracking) {
        return std::nullopt;
    }

    std::shared_lock lock(mtx_competitor_metrics_);
    auto it = competitor_metrics_.find(pair_name);
    if (it == competitor_metrics_.end()) {
        return std::nullopt;
    }
    return it->second;
}

double MarketDataFeed::get_best_competing_spread_bps(
    const std::string& pair_name) const
{
    auto metrics = get_competitor_metrics(pair_name);
    if (!metrics.has_value()) {
        return 0.0;
    }
    return metrics->best_competing_spread_bps;
}

std::size_t MarketDataFeed::get_num_competing_offers(
    const std::string& pair_name) const
{
    auto metrics = get_competitor_metrics(pair_name);
    if (!metrics.has_value()) {
        return 0;
    }
    return metrics->num_competing_offers;
}

std::vector<CompetingOffer> MarketDataFeed::get_competing_offers(
    const std::string& pair_name) const
{
    std::shared_lock lock(mtx_competitors_);
    auto it = competing_offers_.find(pair_name);
    if (it == competing_offers_.end()) {
        return {};
    }
    return it->second;
}

MarketDataFeed::CompetingBook MarketDataFeed::get_competing_book(
    const std::string& pair_name) const
{
    // ONE lock covers both maps, which is the entire point: a caller must
    // not be able to observe a book from one cycle beside a verdict from
    // another.
    std::shared_lock lock(mtx_competitors_);
    CompetingBook out;
    if (auto it = competing_offers_.find(pair_name);
        it != competing_offers_.end()) {
        out.offers = it->second;
    }
    if (auto q = competing_book_quality_.find(pair_name);
        q != competing_book_quality_.end()) {
        out.bid_side_anchor_ok = q->second.bid_ok;
        out.ask_side_anchor_ok = q->second.ask_ok;
        out.book_side_ref      = q->second.ref;
    }
    return out;
}

// =========================================================================
// Whale detection methods
// =========================================================================

// -------------------------------------------------------------------------
// ingest_trade -- record an individual trade and update whale-activity metrics
//
// Classifies the trade as a whale event when its size meets either:
//   (a) the absolute threshold (whale_trade_threshold), or
//   (b) the fractional-volume threshold (whale_volume_fraction x vol_24h).
//
// Non-whale trades are silently discarded.  Whale trades are appended to a
// per-pair deque and WhaleMetrics is recomputed.
//
// T3-35: When is_own_fill is true, the fill originated from the bot's own
// offers.  Own fills must NOT contribute to whale detection because the bot's
// own order flow is not an external toxicity signal.  Treating own fills as
// whale events creates a self-reinforcing feedback loop: own fill -> whale
// detected -> spread widens -> fewer external fills -> next own fill has
// outsized impact -> more widening.  Own fills are logged for attribution
// only.
// -------------------------------------------------------------------------

void MarketDataFeed::ingest_trade(const std::string& pair_name,
                                  Side               side,
                                  Mojo               size,
                                  BlockHeight        block_height,
                                  bool               is_own_fill)
{
    if (size <= 0) {
        return;  // Guard against degenerate input.
    }

    // T3-35: Own fills are excluded from whale detection to prevent
    // self-reinforcing toxicity signals.  Log for attribution only.
    if (is_own_fill) {
        spdlog::debug("ingest_trade: own fill excluded from whale detection "
                      "(pair={}, side={}, size={}, block={})",
                      pair_name, static_cast<int>(side), size, block_height);
        return;
    }

    // Snapshot config values under shared lock to avoid data races with setters.
    Mojo   whale_trade_threshold;
    double whale_volume_fraction;
    {
        std::shared_lock lock(mtx_config_);
        whale_trade_threshold = config_.whale_trade_threshold;
        whale_volume_fraction = config_.whale_volume_fraction;
    }

    // Fetch current 24h volume to evaluate the fractional-volume criterion.
    const double vol_24h = get_volume_24h(pair_name);  // base-asset units (double)

    // Convert size to base-asset units for the fractional comparison.
    const double size_units =
        static_cast<double>(size) / static_cast<double>(kMojosPerXch);

    // Compute size as a fraction of 24h volume (guard against zero volume).
    const double size_pct_vol =
        (vol_24h > 0.0) ? (size_units / vol_24h) : 0.0;

    // Determine whether this qualifies as a whale trade.
    const bool absolute_threshold_met = (size >= whale_trade_threshold);
    const bool volume_fraction_met =
        (vol_24h > 0.0) && (size_pct_vol >= whale_volume_fraction);

    if (!absolute_threshold_met && !volume_fraction_met) {
        return;  // Not a whale trade; ignore.
    }

    // Record the whale event (market-generated only).
    detect_and_update_whale(pair_name, side, size, block_height);
}

// -------------------------------------------------------------------------
// detect_and_update_whale -- append a confirmed whale event and recompute metrics
// -------------------------------------------------------------------------

void MarketDataFeed::detect_and_update_whale(const std::string& pair_name,
                                             Side               side,
                                             Mojo               size,
                                             BlockHeight        block_height)
{
    // Snapshot config under shared lock to avoid data races with setters.
    std::size_t whale_window_blocks;
    double      whale_max_spread_multiplier;
    {
        std::shared_lock lock(mtx_config_);
        whale_window_blocks         = config_.whale_window_blocks;
        whale_max_spread_multiplier = config_.whale_max_spread_multiplier;
    }

    const double vol_24h = get_volume_24h(pair_name);
    const double size_units =
        static_cast<double>(size) / static_cast<double>(kMojosPerXch);
    const double size_pct_vol =
        (vol_24h > 0.0) ? (size_units / vol_24h) : 0.0;

    WhaleTradeEvent evt;
    evt.pair_name    = pair_name;
    evt.side         = side;
    evt.size         = size;
    evt.size_pct_vol = size_pct_vol;
    evt.block_height = block_height;
    evt.detected_at  = std::chrono::system_clock::now();

    // Append event and evict stale events outside the rolling window.
    {
        std::unique_lock lock(mtx_whale_events_);
        auto& deq = whale_events_[pair_name];
        deq.push_back(evt);

        // Evict events older than whale_window_blocks.
        // Use uint64_t for the subtraction to avoid narrowing whale_window_blocks
        // (a size_t) to BlockHeight (uint32_t), which would silently truncate values
        // above UINT32_MAX.
        const std::uint64_t effective_window =
            static_cast<std::uint64_t>(whale_window_blocks);
        while (!deq.empty() &&
               block_height >= deq.front().block_height)
        {
            const std::uint64_t age =
                static_cast<std::uint64_t>(block_height) -
                static_cast<std::uint64_t>(deq.front().block_height);
            if (age >= effective_window) {
                deq.pop_front();
            } else {
                break;
            }
        }
    }

    // Recompute metrics under shared read of the event deque.
    std::vector<WhaleTradeEvent> events_snapshot;
    {
        std::shared_lock lock(mtx_whale_events_);
        auto it = whale_events_.find(pair_name);
        if (it != whale_events_.end()) {
            events_snapshot.assign(it->second.begin(), it->second.end());
        }
    }

    if (events_snapshot.empty()) {
        return;
    }

    // Find largest trade in window.
    Mojo largest = 0;
    for (const auto& e : events_snapshot) {
        if (e.size > largest) {
            largest = e.size;
        }
    }

    const std::size_t n = events_snapshot.size();
    const double multiplier = compute_whale_spread_multiplier(
        n, whale_window_blocks, whale_max_spread_multiplier);

    WhaleMetrics wm;
    wm.pair_name          = pair_name;
    wm.events_in_window   = n;
    wm.largest_trade_size = largest;
    wm.spread_multiplier  = multiplier;
    wm.dominant_side      = events_snapshot.back().side;
    wm.is_active          = true;
    wm.last_event_block   = events_snapshot.back().block_height;
    wm.last_updated       = std::chrono::system_clock::now();

    {
        std::unique_lock lock(mtx_whale_metrics_);
        whale_metrics_[pair_name] = wm;
    }

    spdlog::warn("MarketDataFeed: whale trade detected on pair={}, "
                 "side={}, size_xch={:.2f}, events_in_window={}, "
                 "spread_multiplier={:.2f}x",
                 pair_name,
                 to_string(side),
                 static_cast<double>(size) / static_cast<double>(kMojosPerXch),
                 n,
                 multiplier);
}

// -------------------------------------------------------------------------
// compute_whale_spread_multiplier -- linear interpolation over event count
//
// 0 events -> 1.0 (no widening)
// >= whale_window_blocks events -> whale_max_spread_multiplier
// -------------------------------------------------------------------------

double MarketDataFeed::compute_whale_spread_multiplier(
    std::size_t events_in_window,
    std::size_t window_blocks_param,
    double      max_multiplier)
{
    if (events_in_window == 0) {
        return 1.0;
    }

    // Ensure we never divide by zero: treat a zero window size as 1 block.
    const double effective_window = std::max(
        1.0,
        static_cast<double>(window_blocks_param));

    // Clamp at the window size so we don't extrapolate beyond max.
    const double fraction = std::min(
        static_cast<double>(events_in_window) / effective_window,
        1.0);

    // Linear interpolation: 1.0 + fraction * (max - 1.0)
    return 1.0 + fraction * (max_multiplier - 1.0);
}

// -------------------------------------------------------------------------
// Public accessor methods for whale metrics
// -------------------------------------------------------------------------

std::optional<WhaleMetrics> MarketDataFeed::get_whale_metrics(
    const std::string& pair_name) const
{
    // Expire stale whale metrics: if the most recent event is older than the
    // tracking window, the whale has left and we return nullopt.
    const BlockHeight current_block =
        block_height_.load(std::memory_order_relaxed);

    // Snapshot config for the window size.
    std::uint64_t window_blocks_64;
    {
        std::shared_lock lock(mtx_config_);
        window_blocks_64 = static_cast<std::uint64_t>(config_.whale_window_blocks);
    }

    std::shared_lock lock(mtx_whale_metrics_);
    auto it = whale_metrics_.find(pair_name);
    if (it == whale_metrics_.end()) {
        return std::nullopt;
    }

    const WhaleMetrics& wm = it->second;
    // Compute the expiry comparison in uint64_t to avoid uint32 overflow when
    // last_event_block is near UINT32_MAX or when whale_window_blocks is large.
    const auto current64 = static_cast<std::uint64_t>(current_block);
    const auto last64    = static_cast<std::uint64_t>(wm.last_event_block);
    if (current64 >= last64 + window_blocks_64)
    {
        // Window has expired; behave as if no whale is present.
        return std::nullopt;
    }

    return wm;
}

bool MarketDataFeed::is_whale_active(const std::string& pair_name) const
{
    return get_whale_metrics(pair_name).has_value();
}

double MarketDataFeed::get_whale_spread_multiplier(
    const std::string& pair_name) const
{
    auto wm = get_whale_metrics(pair_name);
    if (!wm.has_value()) {
        return 1.0;
    }
    return wm->spread_multiplier;
}

// -------------------------------------------------------------------------
// recompute_all_whale_metrics -- re-evaluate after config change
//
// Called by the runtime setters to ensure cached whale metrics reflect the
// new configuration immediately (e.g. a changed window size or multiplier).
// -------------------------------------------------------------------------

void MarketDataFeed::recompute_all_whale_metrics()
{
    const BlockHeight current_block =
        block_height_.load(std::memory_order_relaxed);

    // Snapshot config under shared lock.
    std::size_t cfg_whale_window_blocks;
    double      cfg_whale_max_spread_multiplier;
    {
        std::shared_lock lock(mtx_config_);
        cfg_whale_window_blocks         = config_.whale_window_blocks;
        cfg_whale_max_spread_multiplier = config_.whale_max_spread_multiplier;
    }

    // Collect pair names with whale events.
    std::vector<std::string> pair_names;
    {
        std::shared_lock lock(mtx_whale_events_);
        pair_names.reserve(whale_events_.size());
        for (const auto& [name, _] : whale_events_) {
            pair_names.push_back(name);
        }
    }

    for (const auto& pair_name : pair_names) {
        // Trim events under the new window.
        {
            std::unique_lock lock(mtx_whale_events_);
            auto it = whale_events_.find(pair_name);
            if (it == whale_events_.end()) {
                continue;
            }
            auto& deq = it->second;
            const std::uint64_t window_blocks =
                static_cast<std::uint64_t>(cfg_whale_window_blocks);
            while (!deq.empty() && current_block >= deq.front().block_height) {
                const std::uint64_t age =
                    static_cast<std::uint64_t>(current_block) -
                    static_cast<std::uint64_t>(deq.front().block_height);
                if (age >= window_blocks) {
                    deq.pop_front();
                } else {
                    break;
                }
            }
        }

        // Snapshot surviving events.
        std::vector<WhaleTradeEvent> events_snapshot;
        {
            std::shared_lock lock(mtx_whale_events_);
            auto it = whale_events_.find(pair_name);
            if (it != whale_events_.end()) {
                events_snapshot.assign(it->second.begin(), it->second.end());
            }
        }

        if (events_snapshot.empty()) {
            // Clear metrics if no events survive the new window.
            std::unique_lock lock(mtx_whale_metrics_);
            whale_metrics_.erase(pair_name);
            continue;
        }

        Mojo largest = 0;
        for (const auto& e : events_snapshot) {
            if (e.size > largest) {
                largest = e.size;
            }
        }

        const std::size_t n = events_snapshot.size();
        const double multiplier = compute_whale_spread_multiplier(
            n, cfg_whale_window_blocks, cfg_whale_max_spread_multiplier);

        WhaleMetrics wm;
        wm.pair_name          = pair_name;
        wm.events_in_window   = n;
        wm.largest_trade_size = largest;
        wm.spread_multiplier  = multiplier;
        wm.dominant_side      = events_snapshot.back().side;
        wm.is_active          = true;
        wm.last_event_block   = events_snapshot.back().block_height;
        wm.last_updated       = std::chrono::system_clock::now();

        {
            std::unique_lock lock(mtx_whale_metrics_);
            whale_metrics_[pair_name] = wm;
        }
    }
}

// -------------------------------------------------------------------------
// get_or_create_pair -- lazy initialization of PairState
//
// Caller MUST hold mtx_pairs_ exclusively.
// -------------------------------------------------------------------------

PairState& MarketDataFeed::get_or_create_pair(const std::string& pair_name) {
    auto [it, inserted] = pairs_.try_emplace(pair_name, pair_name);
    if (inserted) {
        spdlog::info("MarketDataFeed: tracking new pair={}", pair_name);
    }
    return it->second;
}

// =========================================================================
// VPIN -- Volume-Synchronized Probability of Informed Trading
//
// Reference: Easley, Lopez de Prado & O'Hara (2012). "Flow Toxicity and
// Liquidity in a High-frequency World."
//
// Trades are accumulated into volume bars (buckets) of fixed size.  When a
// bucket fills the buy/sell imbalance is frozen.  VPIN is the rolling mean
// of absolute imbalances over the last N completed buckets, divided by the
// bucket size:
//
//   VPIN = (1/N) * SUM_i |buy_vol_i - sell_vol_i| / bucket_size
//
// This yields a continuous toxicity signal in [0, 1].
// =========================================================================

void MarketDataFeed::ingest_trade_for_vpin(const std::string& pair_name,
                                           Side               side,
                                           double             volume,
                                           bool               is_own_fill)
{
    if (volume <= 0.0) {
        return;
    }

    // T3-35: Own fills are excluded from VPIN volume-bar accumulation to
    // prevent self-generated order flow from inflating flow-toxicity metrics.
    // The bot's own fills are not informative about external order-flow
    // toxicity; including them creates a feedback loop where own fills raise
    // VPIN -> strategy widens spreads -> fewer market fills -> VPIN stays
    // elevated from stale own-fill data.
    if (is_own_fill) {
        spdlog::debug("ingest_trade_for_vpin: own fill excluded from VPIN "
                      "(pair={}, side={}, volume={:.6f})",
                      pair_name, static_cast<int>(side), volume);
        return;
    }

    // Snapshot VPIN config under shared lock.
    double      bucket_size;
    std::size_t window_buckets;
    {
        std::shared_lock lock(mtx_config_);
        bucket_size    = config_.vpin_bucket_size;
        window_buckets = config_.vpin_window_buckets;
    }

    if (bucket_size <= 0.0) {
        spdlog::warn(
            "VPIN disabled for pair '{}' due to non-positive bucket size: {}",
            pair_name,
            bucket_size);
        return;
    }

    {
        std::unique_lock lock(mtx_vpin_);
        auto& vs = vpin_state_[pair_name];

        double remaining = volume;
        while (remaining > 0.0) {
            // How much capacity is left in the current bucket?
            const double current_total =
                vs.current_bucket.buy_volume + vs.current_bucket.sell_volume;
            const double capacity = bucket_size - current_total;

            if (capacity <= 0.0) {
                // Current bucket is already full -- push and start fresh.
                vs.current_bucket.complete = true;
                vs.completed.push_back(vs.current_bucket);
                vs.current_bucket = VpinBucket{};

                // Trim to window size.
                while (vs.completed.size() > window_buckets) {
                    vs.completed.pop_front();
                }
                continue;
            }

            const double fill = std::min(remaining, capacity);
            if (side == Side::Bid) {
                vs.current_bucket.buy_volume += fill;
            } else {
                vs.current_bucket.sell_volume += fill;
            }
            remaining -= fill;

            // Check if bucket is now complete.
            const double new_total =
                vs.current_bucket.buy_volume + vs.current_bucket.sell_volume;
            if (new_total >= bucket_size - 1e-12) {
                vs.current_bucket.complete = true;
                vs.completed.push_back(vs.current_bucket);
                vs.current_bucket = VpinBucket{};

                // Trim to window size.
                while (vs.completed.size() > window_buckets) {
                    vs.completed.pop_front();
                }
            }
        }
    }

    recompute_vpin(pair_name);
}

void MarketDataFeed::recompute_vpin(const std::string& pair_name)
{
    // Read completed buckets under shared lock.
    std::vector<VpinBucket> buckets;
    {
        std::shared_lock lock(mtx_vpin_);
        auto it = vpin_state_.find(pair_name);
        if (it == vpin_state_.end()) {
            return;
        }
        buckets.assign(it->second.completed.begin(),
                       it->second.completed.end());
    }

    if (buckets.empty()) {
        return;
    }

    double bucket_size;
    {
        std::shared_lock lock(mtx_config_);
        bucket_size = config_.vpin_bucket_size;
    }
    if (bucket_size <= 0.0) {
        return;  // VPIN disabled -- warning was already logged in ingest_trade_for_vpin.
    }

    // VPIN = (1/N) * SUM |buy_i - sell_i| / bucket_size
    //
    // COUNTER-RESEARCH NOTE (CR-1, Andersen & Bondarenko 2014):
    //   VPIN is mechanically correlated with contemporaneous volume and
    //   volatility.  After controlling for these, VPIN has no incremental
    //   predictive power for future toxicity or market stress.  The
    //   "bulk volume" trade classification can reverse signal direction.
    //   Agent-based simulations (Brandouy & Mathieu 2013) show VPIN can
    //   flag high toxicity even with zero informed traders present.
    //   Treat as a lagged volatility/volume proxy, not an independent
    //   information signal.
    //   See: docs/CODE REVIEWS/COUNTERRESEARCH-20260325-1, sec 7.
    double sum_abs_imbalance = 0.0;
    double total_buy  = 0.0;
    double total_sell = 0.0;
    for (const auto& b : buckets) {
        sum_abs_imbalance += std::abs(b.buy_volume - b.sell_volume);
        total_buy  += b.buy_volume;
        total_sell += b.sell_volume;
    }

    const double n = static_cast<double>(buckets.size());
    const double vpin = (sum_abs_imbalance / n) / bucket_size;

    const double total = total_buy + total_sell;
    const double buy_pct  = (total > 0.0) ? (total_buy / total)  : 0.5;
    const double sell_pct = (total > 0.0) ? (total_sell / total) : 0.5;

    VpinMetrics vm;
    vm.pair_name        = pair_name;
    vm.vpin             = std::min(vpin, 1.0);  // clamp to [0, 1]
    vm.complete_buckets = buckets.size();
    vm.buy_volume_pct   = buy_pct;
    vm.sell_volume_pct  = sell_pct;
    vm.last_updated     = std::chrono::system_clock::now();

    {
        std::unique_lock lock(mtx_vpin_metrics_);
        vpin_metrics_[pair_name] = vm;
    }
}

std::optional<VpinMetrics> MarketDataFeed::get_vpin_metrics(
    const std::string& pair_name) const
{
    std::shared_lock lock(mtx_vpin_metrics_);
    auto it = vpin_metrics_.find(pair_name);
    if (it == vpin_metrics_.end()) {
        return std::nullopt;
    }
    return it->second;
}

double MarketDataFeed::get_vpin(const std::string& pair_name) const
{
    auto vm = get_vpin_metrics(pair_name);
    return vm.has_value() ? vm->vpin : 0.0;
}

// =========================================================================
// OFI -- Order Flow Imbalance
//
// Reference: Cont, Kukanov & Stoikov (2014). "The Price Impact of Order
// Book Events."
//
// OFI aggregates signed volume changes at the best bid/ask.  For each pair
// of consecutive snapshots (t-1, t):
//
//   delta_bid (e^B): { +bid_size_t        if bid_t > bid_{t-1}  (bid improved)
//                    { -(bid_size_{t-1})  if bid_t < bid_{t-1}  (bid weakened)
//                    { bid_size_t - bid_size_{t-1}   otherwise  (size change)
//
//   delta_ask (e^A): { +ask_size_t        if ask_t < ask_{t-1}  (ask improved)
//                    { -(ask_size_{t-1})  if ask_t > ask_{t-1}  (ask weakened)
//                    { ask_size_t - ask_size_{t-1}   otherwise  (size change)
//
//   OFI_t = delta_bid - delta_ask
//
// Positive OFI -> buy pressure (bids strengthening faster than asks).
// Negative OFI -> sell pressure (asks strengthening faster than bids).
//
// COUNTER-RESEARCH NOTE (CR-2, Xu, Lehalle & Alfonsi 2023) -- FIXED:
//   This implementation now supports multi-level OFI via an overloaded
//   ingest_book_snapshot_for_ofi() that accepts vectors of (price, size)
//   per side.  Each level k is weighted by w_k = 1/(k+1), normalised.
//   On CHIA's shallow book (typically 2-5 levels), multi-level OFI
//   explains 10-30% more return variance than best-level alone.
//   The best-level-only path is preserved for backward compatibility.
//   See: docs/CODE REVIEWS/COUNTERRESEARCH-20260325-1, sec 8.1.
// =========================================================================

void MarketDataFeed::ingest_book_snapshot_for_ofi(
    const std::string& pair_name,
    double             best_bid,
    double             bid_size,
    double             best_ask,
    double             ask_size)
{
    // Snapshot config under shared lock.
    std::size_t ofi_window_size;
    {
        std::shared_lock lock(mtx_config_);
        ofi_window_size = config_.ofi_window_size;
    }

    {
        std::unique_lock lock(mtx_ofi_);
        auto& snaps = ofi_snapshots_[pair_name];
        BookSnapshot snap;
        snap.best_bid = best_bid;
        snap.bid_size = bid_size;
        snap.best_ask = best_ask;
        snap.ask_size = ask_size;
        snaps.push_back(std::move(snap));

        // Keep window + 1 (need at least 2 for a delta).
        while (snaps.size() > ofi_window_size + 1) {
            snaps.pop_front();
        }
    }

    recompute_ofi(pair_name);
}

// ---------------------------------------------------------------------------
// Multi-level OFI ingestion (T5-CR2)
//
// Xu, Lehalle & Alfonsi (2023) show that aggregating OFI across the top
// 5-10 book levels explains 10-30% more return variance than best-level
// alone.  CHIA's shallow book (typically 2-5 levels) makes this feasible.
//
// Each level k (0-indexed) is weighted by w_k = 1/(k+1).  The weights
// are normalised so sum(w_k) = 1.  This inverse-rank scheme gives the
// most informative (closest to mid) levels the highest influence while
// still incorporating deeper levels.
// ---------------------------------------------------------------------------

void MarketDataFeed::ingest_book_snapshot_for_ofi(
    const std::string&                            pair_name,
    const std::vector<std::pair<double, double>>&  bids,
    const std::vector<std::pair<double, double>>&  asks)
{
    if (bids.empty() || asks.empty()) {
        return;  // Cannot compute OFI without at least one level per side.
    }

    // Build a BookSnapshot with both best-level fields (backward compat)
    // and multi-level vectors.
    BookSnapshot snap;
    snap.best_bid = bids[0].first;
    snap.bid_size = bids[0].second;
    snap.best_ask = asks[0].first;
    snap.ask_size = asks[0].second;

    snap.bid_levels.reserve(bids.size());
    for (const auto& [price, size] : bids) {
        snap.bid_levels.push_back(BookLevel{price, size});
    }
    snap.ask_levels.reserve(asks.size());
    for (const auto& [price, size] : asks) {
        snap.ask_levels.push_back(BookLevel{price, size});
    }

    // Snapshot config under shared lock.
    std::size_t ofi_window_size;
    {
        std::shared_lock lock(mtx_config_);
        ofi_window_size = config_.ofi_window_size;
    }

    {
        std::unique_lock lock(mtx_ofi_);
        auto& snaps = ofi_snapshots_[pair_name];
        snaps.push_back(std::move(snap));

        while (snaps.size() > ofi_window_size + 1) {
            snaps.pop_front();
        }
    }

    recompute_ofi(pair_name);
}

void MarketDataFeed::recompute_ofi(const std::string& pair_name)
{
    std::vector<BookSnapshot> snaps;
    {
        std::shared_lock lock(mtx_ofi_);
        auto it = ofi_snapshots_.find(pair_name);
        if (it == ofi_snapshots_.end() || it->second.size() < 2) {
            return;
        }
        snaps.assign(it->second.begin(), it->second.end());
    }

    double cumulative = 0.0;
    for (std::size_t i = 1; i < snaps.size(); ++i) {
        const auto& prev = snaps[i - 1];
        const auto& curr = snaps[i];

        // --- Multi-level OFI path (T5-CR2) ---
        // When both snapshots have multi-level data, compute weighted OFI
        // across all common levels.  Weight w_k = 1/(k+1), normalised.
        const bool have_multilevel =
            !prev.bid_levels.empty() && !curr.bid_levels.empty() &&
            !prev.ask_levels.empty() && !curr.ask_levels.empty();

        if (have_multilevel) {
            // Bid-side multi-level OFI.
            const auto n_bid = std::min(prev.bid_levels.size(),
                                        curr.bid_levels.size());
            double bid_ofi = 0.0;
            double bid_weight_sum = 0.0;
            for (std::size_t k = 0; k < n_bid; ++k) {
                const double w = 1.0 / static_cast<double>(k + 1);
                bid_weight_sum += w;

                double db = 0.0;
                if (curr.bid_levels[k].price > prev.bid_levels[k].price) {
                    db = curr.bid_levels[k].size;
                } else if (curr.bid_levels[k].price < prev.bid_levels[k].price) {
                    db = -prev.bid_levels[k].size;
                } else {
                    db = curr.bid_levels[k].size - prev.bid_levels[k].size;
                }
                bid_ofi += w * db;
            }

            // Ask-side multi-level OFI.
            const auto n_ask = std::min(prev.ask_levels.size(),
                                        curr.ask_levels.size());
            double ask_ofi = 0.0;
            double ask_weight_sum = 0.0;
            for (std::size_t k = 0; k < n_ask; ++k) {
                const double w = 1.0 / static_cast<double>(k + 1);
                ask_weight_sum += w;

                double da = 0.0;
                if (curr.ask_levels[k].price < prev.ask_levels[k].price) {
                    da = curr.ask_levels[k].size;
                } else if (curr.ask_levels[k].price > prev.ask_levels[k].price) {
                    da = -prev.ask_levels[k].size;
                } else {
                    da = curr.ask_levels[k].size - prev.ask_levels[k].size;
                }
                ask_ofi += w * da;
            }

            // Normalise weights so bid and ask sides contribute equally.
            if (bid_weight_sum > 0.0) bid_ofi /= bid_weight_sum;
            if (ask_weight_sum > 0.0) ask_ofi /= ask_weight_sum;

            // Scale back by average size to keep units consistent with
            // the best-level-only path.
            const double avg_top_size =
                (curr.bid_levels[0].size + curr.ask_levels[0].size) / 2.0;
            cumulative += (bid_ofi - ask_ofi) * std::max(avg_top_size, 1.0);

        } else {
            // --- Best-level-only path (original Cont et al. formula) ---

            // Bid-side delta.
            double delta_bid = 0.0;
            if (curr.best_bid > prev.best_bid) {
                delta_bid = curr.bid_size;
            } else if (curr.best_bid < prev.best_bid) {
                delta_bid = -prev.bid_size;
            } else {
                delta_bid = curr.bid_size - prev.bid_size;
            }

            // Ask-side event (e^A) per Cont et al.
            double delta_ask = 0.0;
            if (curr.best_ask < prev.best_ask) {
                delta_ask = curr.ask_size;
            } else if (curr.best_ask > prev.best_ask) {
                delta_ask = -prev.ask_size;
            } else {
                delta_ask = curr.ask_size - prev.ask_size;
            }

            // OFI = delta_bid - delta_ask (sign: positive = buy pressure).
            cumulative += (delta_bid - delta_ask);
        }
    }

    // Normalise OFI to [-1, 1] using the average per-snapshot imbalance
    // capacity within the current sliding window.  We compute the mean of
    // (bid_size + ask_size) across all snapshots, then multiply by the number
    // of delta steps (snaps.size() - 1).  This keeps the denominator
    // proportional to the window length rather than growing without bound as
    // more snapshots accumulate (which would drive normalised OFI to zero).
    double sum_sizes = 0.0;
    for (const auto& s : snaps) {
        sum_sizes += (s.bid_size + s.ask_size);
    }
    const double avg_size = sum_sizes / static_cast<double>(snaps.size());
    const double max_abs  = std::max(
        avg_size * static_cast<double>(snaps.size() - 1), 1e-12);

    const double norm_ofi = std::clamp(cumulative / max_abs, -1.0, 1.0);

    // Latest single-step OFI for the "current" reading.
    double latest_ofi = 0.0;
    if (snaps.size() >= 2) {
        const auto& prev = snaps[snaps.size() - 2];
        const auto& curr = snaps[snaps.size() - 1];

        double db = 0.0;
        if (curr.best_bid > prev.best_bid) db = curr.bid_size;
        else if (curr.best_bid < prev.best_bid) db = -prev.bid_size;
        else db = curr.bid_size - prev.bid_size;

        double da = 0.0;
        if (curr.best_ask < prev.best_ask) da = curr.ask_size;
        else if (curr.best_ask > prev.best_ask) da = -prev.ask_size;
        else da = curr.ask_size - prev.ask_size;

        latest_ofi = db - da;
    }

    OfiMetrics om;
    om.pair_name      = pair_name;
    om.ofi            = latest_ofi;
    om.normalized_ofi = norm_ofi;
    om.cumulative_ofi = cumulative;
    om.observations   = snaps.size();
    om.last_updated   = std::chrono::system_clock::now();

    {
        std::unique_lock lock(mtx_ofi_metrics_);
        ofi_metrics_[pair_name] = om;
    }
}

std::optional<OfiMetrics> MarketDataFeed::get_ofi_metrics(
    const std::string& pair_name) const
{
    std::shared_lock lock(mtx_ofi_metrics_);
    auto it = ofi_metrics_.find(pair_name);
    if (it == ofi_metrics_.end()) {
        return std::nullopt;
    }
    return it->second;
}

double MarketDataFeed::get_normalized_ofi(const std::string& pair_name) const
{
    auto om = get_ofi_metrics(pair_name);
    return om.has_value() ? om->normalized_ofi : 0.0;
}

// =========================================================================
// Asymmetric spread widening
//
// Uses the whale detector's dominant_side to skew the spread multiplier.
// The average widening is preserved: (bid_mult + ask_mult) / 2 = symmetric_mult,
// but the risk-bearing side gets a larger share of the spread (and bid_mult *
// ask_mult < symmetric_mult^2 whenever asymmetric_skew_factor alpha > 0).
//
// The asymmetric_skew_factor (alpha  in  [0,1]) controls the split:
//   alpha = 0.0 -> symmetric (same multiplier on both sides)
//   alpha = 1.0 -> fully asymmetric (all extra widening on informed side)
//
// For whale buying (dominant_side = Bid, i.e. taker bought from us):
//   ask_mult = 1 + (m - 1) * (1 + alpha)    (widen ask: we're selling into a bid)
//   bid_mult = 1 + (m - 1) * (1 - alpha)    (tighten bid: we want to buy cheap)
//
// The average of the two multipliers equals the original symmetric one.
// =========================================================================

AsymmetricMultipliers MarketDataFeed::get_asymmetric_spread_multipliers(
    const std::string& pair_name) const
{
    auto wm = get_whale_metrics(pair_name);
    if (!wm.has_value() || wm->spread_multiplier <= 1.0 + 1e-9) {
        return AsymmetricMultipliers{1.0, 1.0};
    }

    const double m = wm->spread_multiplier;     // symmetric multiplier
    const double excess = m - 1.0;               // extra widening above 1.0

    double alpha;
    {
        std::shared_lock lock(mtx_config_);
        alpha = std::clamp(config_.asymmetric_skew_factor, 0.0, 1.0);
    }

    // high_side gets (1 + alpha) share, low_side gets (1 - alpha) share.
    const double high_mult = 1.0 + excess * (1.0 + alpha);
    const double low_mult  = 1.0 + excess * (1.0 - alpha);

    AsymmetricMultipliers am;
    if (wm->dominant_side == Side::Bid) {
        // Whale is buying -> widen ask (adverse-selection risk on our ask).
        am.ask_multiplier = high_mult;
        am.bid_multiplier = low_mult;
    } else {
        // Whale is selling -> widen bid (adverse-selection risk on our bid).
        am.bid_multiplier = high_mult;
        am.ask_multiplier = low_mult;
    }

    return am;
}

}  // namespace xop
