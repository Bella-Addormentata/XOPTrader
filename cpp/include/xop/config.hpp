// config.hpp -- Configuration data structures for XOPTrader CHIA DEX market-maker.
//
// All configuration is loaded from a YAML file via yaml-cpp. Structures are
// plain-data aggregates with no heap indirection, facilitating value semantics
// and straightforward serialisation. Field names mirror the YAML schema
// defined in config.example.yaml so that the mapping is unsurprising.
//
// Security: SSL certificate paths, wallet fingerprints, and Telegram tokens
//           are classified as secrets and are excluded from any log output.
//
// ISO/IEC 27001:2022 -- secrets handling, least-privilege logging.
// ISO/IEC 5055       -- no raw pointers, bounds-checked containers.
// ISO/IEC 25000      -- clear naming, complete documentation.

#ifndef XOP_CONFIG_HPP
#define XOP_CONFIG_HPP

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <stdexcept>
#include <xop/peg_registry.hpp>
#include <xop/util/stop_offers_policy.hpp>

namespace xop {

// ---------------------------------------------------------------------------
// Exception thrown when a configuration file is missing, malformed, or
// contains values outside their valid domain.
// ---------------------------------------------------------------------------
class ConfigError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------------------
// Chia node operating mode.
//   Auto:       Attempt full_node first; fall back to wallet_only if the
//               full node is unreachable at startup (recommended).
//   FullNode:   Require a running Chia full node — abort if unavailable.
//   WalletOnly: Run with the Chia wallet service only — no full node
//               required.  Block height is obtained from the wallet's
//               synced view (get_height_info), and fee estimation falls
//               back to static fees.
// ---------------------------------------------------------------------------
enum class ChiaMode : std::uint8_t {
    Auto       = 0,
    FullNode   = 1,
    WalletOnly = 2
};

/// Human-readable label for logging.
inline const char* to_string(ChiaMode m) noexcept {
    switch (m) {
        case ChiaMode::Auto:       return "auto";
        case ChiaMode::FullNode:   return "full_node";
        case ChiaMode::WalletOnly: return "wallet_only";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// [S70-S72 2026-09-20] The three cancel-reduction switches.  Each is a named
// mode rather than a bool so the log and the config say WHICH rule ran, and
// each defaults to the rule that was in force before the switch existed.
// ---------------------------------------------------------------------------

/// strategy.ttl_cancel_mode -- what ends an offer that is merely OLD.
///   Cancel: the unconditional hard-TTL cancel (offer_ttl_blocks x
///           OfferManager::kHardTtlMultiplier), a fee-bearing spend.
///   Expire: an offer that VERIFIABLY carries an on-chain expiry
///           (offer_expiry_secs) is left to the chain, then retired with a
///           free local cancel once a chain clock supplied by a full node on
///           THIS host is safely past its max_time
///           (execution/offer_expiry.hpp).  An offer with no verified expiry
///           keeps the hard TTL, and so does every offer while the wallet has
///           any full-node peer this host does not run.
enum class TtlCancelMode : std::uint8_t { Cancel = 0, Expire = 1 };

/// strategy.exposure_rule -- how Step 8 projects reserve exposure.
///   Legacy:  spendable - pending, at two sites that disagree the moment an
///            offer locks a coin (execution/exposure_gate.hpp).
///   Unified: one verdict from lock-invariant inputs, shared by both sites --
///            and, while any LIVE resting offer's pair cannot be resolved
///            against this config, a refusal to ADD exposure rather than a
///            reading of that offer's spend as zero.  The default since
///            2026-10-26 (StrategyConfig::exposure_rule).
enum class ExposureRule : std::uint8_t { Legacy = 0, Unified = 1 };

/// strategy.price_cancel_mode -- when a resting offer is cancelled for PRICE.
///   Deviation: drift from the tier's new optimal price past a threshold.
///   Margin:    only when a fill at the resting price would earn less than
///              price_cancel_edge_retain x the edge Step 7 demands -- judged
///              against BOTH of Step 7's centres, the KINDER of the two edges
///              deciding, so the rule never cancels what the pricer would
///              itself post (execution/cross_guard.hpp).
enum class PriceCancelMode : std::uint8_t { Deviation = 0, Margin = 1 };

inline const char* to_string(TtlCancelMode m) noexcept {
    return m == TtlCancelMode::Expire ? "expire" : "cancel";
}
inline const char* to_string(ExposureRule m) noexcept {
    return m == ExposureRule::Unified ? "unified" : "legacy";
}
inline const char* to_string(PriceCancelMode m) noexcept {
    return m == PriceCancelMode::Margin ? "margin" : "deviation";
}

// ---------------------------------------------------------------------------
// Chia blockchain RPC connectivity and authentication.
// Covers both the full-node and wallet daemon endpoints.
// ---------------------------------------------------------------------------
struct ChiaConfig {
    ChiaMode    mode{ChiaMode::Auto};   // Node operating mode (auto/full_node/wallet_only).
    std::string full_node_host;         // Full-node RPC hostname.
    uint16_t    full_node_port{8555};   // Full-node RPC port (default 8555).
    std::string wallet_host;            // Wallet RPC hostname.
    uint16_t    wallet_port{9256};      // Wallet RPC port (default 9256).

    // SSL mutual-auth certificate/key for the full-node endpoint.
    std::string ssl_cert_path;          // SECRET -- never log.
    std::string ssl_key_path;           // SECRET -- never log.

    // SSL mutual-auth certificate/key for the wallet endpoint.
    std::string wallet_cert_path;       // SECRET -- never log.
    std::string wallet_key_path;        // SECRET -- never log.

    // CA certificate used to verify the Chia daemon's server certificate.
    // Required when verify_ssl is true (the default).
    std::string ca_cert_path;           // SECRET -- never log.

    // SSL certificate verification policy for Chia RPC.
    // Keep true in normal operation; set false only for trusted localhost
    // troubleshooting when certificate validation is failing.
    bool        verify_ssl{true};

    // Wallet fingerprint that identifies the key to use.
    uint32_t    wallet_fingerprint{0};  // SECRET -- never log.
};

// ---------------------------------------------------------------------------
// Dexie aggregator API settings.
// Rate limiting is enforced per the published ceiling (50 req / 10 s).
// ---------------------------------------------------------------------------
struct DexieConfig {
    std::string api_base{"https://api.dexie.space/v1"};
    uint32_t    max_requests_per_10s{50};  // Must be >= 1.
    bool        claim_rewards{true};       // Auto-claim DBX liquidity rewards on offer submission.
};

// ---------------------------------------------------------------------------
// A single trading pair the bot may market-make.
// asset IDs are 64-character lower-hex strings except for native XCH which
// uses the literal "xch".
// ---------------------------------------------------------------------------
struct PairConfig {
    std::string base_asset_id;   // e.g. "xch".
    std::string quote_asset_id;  // e.g. 64-hex CAT asset ID.
    std::string name;            // Human-readable label, e.g. "XCH/wUSDC".
    bool        enabled{true};   // Inactive pairs are loaded but skipped.

    /// Mojos-per-displayable-unit for the base asset.
    /// XCH: 10^12 (1 XCH = 1 000 000 000 000 mojos).
    /// CAT: 10^3  (1 CAT unit = 1 000 mojos).
    /// ISO/IEC 5055: explicit denomination prevents silent truncation when
    /// a CAT amount is divided by the XCH constant (off by 10^9).
    std::int64_t base_mojos_per_unit{1'000'000'000'000LL};

    /// Mojos-per-displayable-unit for the quote asset.
    /// Same convention as base_mojos_per_unit.
    std::int64_t quote_mojos_per_unit{1'000LL};

    // -- Per-pair strategy overrides ----------------------------------------
    // When set, these override the global StrategyConfig values for this
    // pair only.  Allows stablecoin pairs (e.g. BYC/wUSDC.b) to use
    // tighter spreads and lower risk aversion than volatile pairs.
    std::optional<double>   gamma_override;
    std::optional<double>   kappa_override;
    std::optional<double>   phi_override;
    std::optional<double>   q_max_override;
    // [PACE D1 2026-09-13] This pair's soft / hard concentration limits for
    // PreTradeCheck (evaluate_limits, apply_limits, get_limit_status), in
    // place of risk.soft_limit_pct / risk.hard_limit_pct.  Absent -> the
    // global value.  Each must be finite in (0, 1], and load_config requires
    // the EFFECTIVE soft (override or global) to be below the effective hard.
    // Symmetric: the same limits taper this pair's base-overweight bid AND its
    // quote-overweight ask.  Deliberately still global: the drift analyzer,
    // InventoryTracker::get_risk_status, the ExposureBreach alert and the GUI
    // risk fields.
    std::optional<double>   soft_limit_pct_override{};
    std::optional<double>   hard_limit_pct_override{};
    std::optional<double>   min_profit_margin_bps_override;
    std::optional<std::vector<double>> tier_spacing_bps_override;
    std::optional<std::vector<double>> tier_size_pct_override;
    std::optional<double>   max_half_spread_bps_override;
    std::optional<double>   min_offer_size_units_override;
    // [TIERMIN 2026-10-29] Per-tier minimum offer sizes, in base units: the
    // tightest tier is raised to at least `tight_tier_min_offer_units`, the
    // widest to at least `wide_tier_min_offer_units`, and the tiers between
    // to a straight line through the two (tier_min_offer_units).  Set both or
    // neither; each finite and in (0, 1e6].  strategy.max_offer_size_units
    // never caps a tier below its own minimum.  Above its minimum a tier
    // keeps its share of the pool, so it grows with the balances.  Short of
    // funds the side skips its tightest tiers first
    // (strategy/tier_minimums.hpp).
    std::optional<double>   tight_tier_min_offer_units;
    std::optional<double>   wide_tier_min_offer_units;
    std::optional<bool>     competitive_anchor_enabled_override;
    std::optional<double>   competitive_anchor_max_distance_bps_override;
    std::optional<double>   competitive_anchor_stride_bps_override;
    std::optional<double>   fair_value_residual_widen_ratio_override;
    std::optional<bool>     activity_adaptive_spacing_override;
    std::optional<int>      activity_target_fills_24h_override;
    std::optional<double>   activity_book_weight_override;
    std::optional<double>   min_profit_margin_max_bps_override;
    std::optional<std::vector<double>> tier_spacing_max_bps_override;

    // [BBOPERPAIR 2026-09-01] Per-pair BBO proximity caps.
    //
    // strategy.bbo_sanity_max_aggressive_dev / max_passive_dev already are
    // exactly the control an operator reaches for when they want "do not
    // quote further than X% from the market on this pair": a per-SIDE
    // percentage bound, measured against the SAME-SIDE BBO (never the mid,
    // which breaks precisely when a bound would bind), that SUPPRESSES
    // rather than clamps -- the disposition RTS 7 Art. 20(2)(c) requires
    // and CME, Binance, Kraken and Nasdaq all implement.
    //
    // What was missing is that they were GLOBAL. The pairs this bot trades
    // are not alike: XCH/DBX's sigma width floor never exceeded 141 bps in
    // 48,402 logged evaluations, while XCH/BYC's exceeded 200 bps on 87.7%
    // of them. One number cannot serve both -- a bound tight enough to mean
    // anything on the first silences the second, and a bound loose enough
    // for the second never binds on the first.
    //
    // Absent -> the strategy-level value, so every existing pair is
    // unchanged.
    //
    // NOTE the asymmetry these inherit, and do not undo: the AGGRESSIVE cap
    // is tight (a tier that would execute at a dislocated price) while the
    // PASSIVE cap is wide (a tier that merely rests far from a thin book).
    // ALWAYSOFFER widened the passive side deliberately, because a
    // cost-floored ask suppressed for resting far from a crashed book buys
    // zero protection for guaranteed zero participation. Tightening the
    // passive override is therefore the one that can silence a pair;
    // measured, a 2% passive bound withdraws XCH/BYC entirely on 87.7% of
    // blocks. See cpp/include/xop/strategy/bbo_sanity.hpp.
    std::optional<double>   bbo_sanity_max_aggressive_dev_override;
    std::optional<double>   bbo_sanity_max_passive_dev_override;

    // [S33 2026-09-12] Per-pair ceiling for the two-sides-agree bypass,
    // overriding market_data.book_side_agree_max_spread_bps for this pair.
    //
    // That knob is ONE number for the WHOLE BOT: it reaches MarketDataConfig
    // once in Engine::Engine and the single MarketDataFeed built from it
    // serves every enabled market. So lowering it to 1500 to stop XCH/BYC's
    // 10,769 bps book from marking equity also denied the bypass to every
    // other pair whose book happened to sit between 15% and 50% wide -- a
    // retune nobody asked for, invisible in the diff that caused it.
    //
    // Absent -> the market_data value, so every pair without an entry is
    // unchanged.
    //
    // BEFORE SETTING THIS, READ THE MarketDataConfig COMMENT ON
    // book_side_agree_max_spread_bps IN THIS FILE, AND READ IT TOGETHER WITH
    // mid_gate_book_confirm_max_spread_bps -- that header says the two must
    // be read together before either is changed, and a per-pair value does
    // not excuse you from it. Three consequences carry over unchanged:
    //
    //   * the value actually used is the min() of this and the gate's
    //     mid_gate_book_confirm_max_spread_bps
    //     (bookside::effective_agree_max_spread_bps), so RAISING this above
    //     the gate does nothing;
    //   * the gate threshold is NOT per-pair, so this can only ever make one
    //     pair STRICTER than the bot-wide setting, never more permissive
    //     than the gate;
    //   * 0 is the documented "bypass off" SETTING and binds; absence is the
    //     empty optional, which is a different thing.
    //
    // And the cost is per-pair too: lowering this can cost THIS pair its
    // mid_valuation_grade (apply_mid_gate requires the book's own spread to
    // be within the effective value), which falls to the S20 carry and then
    // degrades the cycle. Fail-closed, and intended -- but budget for it.
    std::optional<double>   book_side_agree_max_spread_bps_override;

    // [QUIET-BOOK 2026-11-29] Let this pair's book mark equity while it is
    // QUIET: still two-sided, coherent and inside the anchor band, freshly
    // fetched, but its mid has not moved in kMaxConfirmingPrintAge
    // heartbeats. By default such a book is frozen (S20: BYC/wUSDC.b once sat
    // at a stale 1.1030 for 30 h) and loses mid_valuation_grade, so an asset
    // priced only through it rides an expired carry and degrades every cycle.
    // XCH/DBX is that market: its best bid and ask can sit unchanged for
    // hours, and on 2026-11-29 the degraded valuation kept the engine paused
    // after an options top-up. Valuation only: the book still stops counting
    // as confirming evidence for quoting when it goes quiet. Off by default.
    bool                    valuation_quiet_book{false};

    // [OFFER-EXPIRY] Per-pair override of strategy.offer_expiry_secs.
    // Absence inherits the global; 0 is a real setting ("never expire this
    // pair's offers") and binds, exactly as with the agree-ceiling above.
    // Expiry is opt-in per pair because its cost falls on TAKERS running
    // older wallets, a population we cannot survey from here.
    std::optional<std::uint32_t> offer_expiry_secs_override;

    // -- Market revival -----------------------------------------------------
    // Opt-in for a pair whose third-party book is expected to be empty or
    // stale (every offer outside the 20% outlier band).  Normally Step 7
    // refuses to post a ladder with no order-book reference at all; with
    // revive_market the ladder may survive an empty FILTERED book -- but
    // ONLY while a live external fair-value estimate anchors the centre
    // (CoinGecko/AMM via the fair-value graph).  The outlier filter itself
    // is never bypassed: stale junk stays out of pricing, this only lets
    // the bot quote from the anchor instead of going silent.  With no
    // external estimate the pair still refuses to quote, flag or not.
    bool   revive_market{false};

    // [PEGGUARD 2026-10-22] Per-pair "Peg guard" (GUI: Settings -> Trading
    // Pairs). On by default. Off lets this pair keep quoting through an
    // asset-level peg suspension and its own depeg bail-out -- but ONLY when
    // revive_market is also on, so the revive spread floor, size cap and
    // daily loss budget always cover it; with revive off it is ignored.
    // Alerts still fire, every other pair touching the asset stays guarded,
    // and accounting is unchanged.
    bool   peg_guard{true};

    // -- Stablecoin peg configuration ---------------------------------------
    // When is_stablecoin is true, the depeg detector monitors this pair
    // and can flag it as suspected-failed, pulling all quotes.
    bool   is_stablecoin{false};
    double peg_target{1.0};               // Expected trading price.
    double depeg_warn_pct{2.0};           // Warn when >2% off peg.
    double depeg_bail_pct{10.0};          // Bail out (pull quotes) when >10% off peg.
    uint32_t depeg_sustained_blocks{30};  // Must persist N blocks before bail (~26 min).

    // -- Stablecoin trading overrides ---------------------------------------
    double peg_anchor_threshold_pct{1.0};   // Dev pct for peg-anchor blending.
    double peg_anchor_weight{0.50};         // Weight of peg in blend (0-1).
    bool   stablecoin_exempt_buyonly{false}; // Exempt from XCH-buy-only skip.
    bool   stablecoin_undercut_all_tiers{false}; // Competitive undercut on all tiers.
    bool   stablecoin_flat_sizing{false};    // Skip adverse-selection sizing.
    bool   stablecoin_skip_gap_aware{false}; // Skip gap-aware spacing.
};

/// [PEGGUARD 2026-10-22] True when the pair quotes through peg suspension
/// and the depeg bail-out: its peg_guard is off AND revive_market is on, so
/// the revive limits always cover it. With revive off the box is ignored.
inline bool peg_guard_is_waived(const PairConfig& pc) {
    return pc.revive_market && !pc.peg_guard;
}

/// [PAIRMIN 2026-10-26] The smallest offer, in base units, Step 7 posts on
/// this pair: its min_offer_size_units_override when set, else 1.0 on an
/// XCH-base pair, else strategy.min_offer_size_units (`global_min_units`).
/// The one definition behind the deploy-idle floor, the up-scale and dust
/// filter, and revive maintenance; the pace controller mirrors it in
/// strategy::pace::effective_offer_size_band (test_config.cpp pins the two
/// equal).  The floor used to read the global figure, so a pair whose
/// override sat below it was floored to a bigger offer than it asked for.
inline double effective_min_offer_units(const PairConfig& pc,
                                        double global_min_units) {
    if (pc.min_offer_size_units_override.has_value()) {
        return *pc.min_offer_size_units_override;
    }
    const bool xch_base =
        pc.base_asset_id == "xch" || pc.base_asset_id == "XCH";
    return xch_base ? 1.0 : global_min_units;
}

/// [TIERMIN 2026-10-29] True when this pair sets its own per-tier minimums.
inline bool has_tier_minimums(const PairConfig& pc) {
    return pc.tight_tier_min_offer_units.has_value()
        && pc.wide_tier_min_offer_units.has_value();
}

/// [TIERMIN 2026-10-29] The smallest offer, in base units, Step 7 posts at
/// tier `tier_index` (0 = tightest) of this pair's `num_tiers`-tier ladder:
/// on the straight line from tight_tier_min_offer_units at tier 0 to
/// wide_tier_min_offer_units at the last tier, and never below
/// `pair_min_units` (effective_min_offer_units).  Without the two settings
/// it is `pair_min_units`.  A tier past the last reads as the widest.
inline double tier_min_offer_units(const PairConfig& pc, double pair_min_units,
                                   std::uint32_t tier_index,
                                   std::uint32_t num_tiers) {
    if (!has_tier_minimums(pc)) {
        return pair_min_units;
    }
    const double tight = *pc.tight_tier_min_offer_units;
    const double wide  = *pc.wide_tier_min_offer_units;
    const double t = (num_tiers > 1u)
        ? std::min(1.0, static_cast<double>(tier_index)
                            / static_cast<double>(num_tiers - 1u))
        : 0.0;
    return std::max(pair_min_units, tight + (wide - tight) * t);
}

/// Step 7's empty-book decision, factored out so it is unit-testable.
///
/// With both filtered book sides at zero the ladder is normally cleared --
/// no reference exists to validate prices against.  A pair opted into
/// revive_market keeps its ladder ONLY when BOTH hold this heartbeat:
///
///  * a live external fair-value estimate anchored the quote centre
///    (has_external_estimate), and
///  * the price FEED behind that estimate is genuinely fresh
///    (anchor_feed_fresh -- seconds since the last *successful* fetch,
///    not the solve's self-refreshing timestamp).
///
/// The second condition is what stops the frozen-anchor loss: with the
/// feed down, the solve keeps re-stamping the old price forever, every
/// remaining price check keys off that same frozen number, and a revived
/// ladder would stand at yesterday's price while the market walks away.
/// A stale feed therefore reverts the pair to the pre-revive behaviour --
/// silence -- which loses nothing.
inline bool ladder_survives_empty_book(const PairConfig* pair_cfg,
                                       bool has_external_estimate,
                                       bool anchor_feed_fresh) {
    return pair_cfg != nullptr && pair_cfg->revive_market
        && has_external_estimate && anchor_feed_fresh;
}

/// The revive path's feed-freshness derivation, factored out so the age
/// arithmetic and its boundaries are unit-testable (the truth-table test
/// above receives the result as a bool and cannot pin how it is computed).
///
/// `last_success` is the time of the last SUCCESSFUL CoinGecko fetch --
/// never a solve timestamp, which self-refreshes from the cache and can
/// never expire.  A default-constructed time_point (no fetch has ever
/// succeeded) yields an enormous age and correctly reads as stale.
///
/// `threshold_sec <= 0` is a legal published-mid setting ("disable CEX
/// freshness decay"), but for revival it cannot mean "always fresh" -- a
/// frozen feed would quote forever -- so it conservatively reads as
/// stale here, and load_config() refuses the combination loudly so an
/// operator is told at startup instead of watching a silent pair.
inline bool coingecko_feed_fresh_for_revival(
    bool have_prices,
    std::chrono::steady_clock::time_point last_success,
    std::chrono::steady_clock::time_point now,
    double threshold_sec) {
    // Non-finite thresholds (.inf parses fine in YAML, and NaN comparisons
    // are all false) would defeat the age check outright -- age <= inf is
    // always true.  Conservative: not establishable means not fresh.
    if (!have_prices
        || !std::isfinite(threshold_sec)
        || threshold_sec <= 0.0) {
        return false;
    }
    const double age_s =
        std::chrono::duration<double>(now - last_success).count();
    return age_s <= threshold_sec;
}

/// The deploy-idle floor's per-side decision, factored out so the
/// drift-guard interaction is unit-testable.
///
/// The floor exists to reverse upstream ALLOCATOR scaling: a side whose
/// pool collapsed below one minimum-size offer despite the wallet holding
/// balance to back it gets raised to `min_pool`.  But the drift guard's
/// hard zero is a STOP, not starvation -- `drift_scale <= 0` means the
/// acquired asset is past target + max_factor*tol and the guard tapered
/// acquisition all the way off.  Re-inflating that side would convert the
/// stop into a min-size bleed repeating every heartbeat, bounded only by
/// the wallet (the exact regression the revive review caught).  A merely
/// TAPERED side (0 < scale < 1) is still acquiring and may be floored.
///
/// Returns the pool value after the floor's decision.
inline std::int64_t apply_deploy_idle_floor(std::int64_t pool,
                                            std::int64_t min_pool,
                                            bool floor_armed,
                                            double drift_scale,
                                            bool wallet_covers_min) {
    if (!floor_armed || min_pool <= 0 || pool >= min_pool) return pool;
    if (drift_scale <= 0.0) return pool;  // hard stop stays stopped
    if (!wallet_covers_min) return pool;
    return min_pool;
}

// ---------------------------------------------------------------------------
// Core Avellaneda-Stoikov / GLFT market-making algorithm parameters.
//
// gamma  -- risk aversion coefficient (controls spread width).
// kappa  -- fill intensity decay (higher = less impact of spread on fills).
// phi    -- GLFT inventory skew strength (skew = phi * q / q_max).
// q_max  -- maximum tolerated inventory in base-asset units.
//
// Multi-tier offer ladder:
//   num_tiers         -- how many price levels per side.
//   tier_spacing_bps  -- spread from mid-price for each tier, in basis points.
//   tier_size_pct     -- fraction of allocated capital placed at each tier.
//                        Values must sum to approximately 1.0.
// ---------------------------------------------------------------------------
/// [COINPOOL-TOKEN 2026-11-01] One CAT's own coin pool: keep `count` spare
/// coins of `units` display units each.  See StrategyConfig::cat_coin_pool_tokens.
struct CatCoinPoolTarget {
    int    count{0};
    double units{0.0};
};

/// [COINPOOL-TOKEN 2026-11-01] How a cat_coin_pool_tokens key is compared:
/// case-insensitive, and an asset id with or without its 0x prefix.
[[nodiscard]] inline std::string cat_pool_token_key(std::string token)
{
    std::transform(token.begin(), token.end(), token.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (token.size() > 2 && token[0] == '0' && token[1] == 'x') token.erase(0, 2);
    return token;
}

struct StrategyConfig {
    double   gamma{0.01};
    double   kappa{1.5};
    double   phi{0.5};
    double   q_max{1000.0};
    double   min_profit_margin_bps{35.0};   // Never ask below cost + this.
    uint32_t offer_ttl_blocks{60};          // Cancel stale offers after N blocks.

    /// [OFFER-EXPIRY] On-chain expiry for offers we CREATE, in seconds.
    /// 0 (the default) disables the feature entirely: no timelock is
    /// attached and offers behave exactly as they did before it existed.
    ///
    /// Sent to create_offer_for_ids as `max_time` -- an ABSOLUTE unix
    /// timestamp (now + this) that becomes ASSERT_BEFORE_SECONDS_ABSOLUTE on
    /// the offer's spend, so an offer we lose track of stops being takeable
    /// without us having to land a cancel for it.
    ///
    /// ONLY max_time is ever sent.  Chia exposes four absolute timelock
    /// flags, but per Chia's own Offer RPC reference the reference wallet
    /// "will only recognize max_time"; max_height, min_height and min_time
    /// are enforced on-chain yet a reference-wallet taker's transaction
    /// "will be initiated, but will fail".  For a market maker that is an
    /// outage wearing the costume of a safety feature -- the book still
    /// shows our offer, takers still try, and every take fails.
    ///
    /// Must exceed this bot's OWN hard TTL (offer_ttl_blocks x
    /// OfferManager::kHardTtlMultiplier).  Validated in OfferManager's
    /// constructor, which can see that constant -- config.cpp cannot, and
    /// restating the multiplier there would give a safety bound two sources
    /// of truth.  An expiry inside our own TTL would silently retire offers
    /// the engine still believes are live: no cancel is recorded, and the
    /// book thins with nothing in the log to explain it.
    ///
    /// [review #150] What the COINS do is deliberately not claimed.
    /// max_time stops an offer being TAKEN; whether the wallet still counts
    /// an expired PENDING_ACCEPT trade in get_locked_coins() is established
    /// nowhere in this repo, and an earlier revision asserted the
    /// reassuring half of that ("the coins unlock") on no evidence.  What IS
    /// verified is narrower: spendable selection subtracts get_locked_coins()
    /// (docs/warp-unwrap-design.md section 7).  Do not rely on an expiry to
    /// return collateral -- land a cancel.
    uint32_t offer_expiry_secs{0};

    /// [MIN-INPUT-COIN 2026-09-19] Smallest coin the wallet may use to fund
    /// an offer, as a fraction of the amount the offer spends.  Sent to
    /// create_offer_for_ids as `min_coin_amount` =
    /// ceil(offered mojos x this), for CAT-funded offers only.
    ///
    /// Dexie pays rewards as one tiny coin per rewarded offer; the wallet's
    /// coin selection prefers that dust, and an offer built from about 130
    /// or more inputs is refused by Dexie ("Too many input coins") while it
    /// still locks its coins in the wallet.  With every CAT input at least
    /// this fraction of the amount, ceil(1 / fraction) of them always
    /// suffice: 100 at the default, against a measured Dexie limit between
    /// 125 and about 132.
    ///
    /// THAT BOUNDS THE CAT LEG, NOT THE OFFER [review #162, round 5].  The
    /// XCH fee coin is chosen in a separate selection that this CAT-scaled
    /// value does not constrain, so the fee leg's coin count is not bounded
    /// here -- it is one coin only while every XCH coin covers the fee,
    /// which is a measurement, not a guarantee.  The create pays
    /// current_fee_mojos_, clamped by FeeTracker to
    /// [fees.min_fee_mojos, fees.max_fee_mojos]; today's smallest XCH coin
    /// is 133x that CAP, so every coin covers any fee the engine can send
    /// [review #162, round 7 -- the 887x quoted here before was against
    /// min_fee_mojos, the smallest fee, which is the weaker claim].
    ///
    /// THE INPUT COUNT IS NOT MONOTONE IN THIS FRACTION [review #162,
    /// round 5 -- CORRECTING THIS COMMENT].  An earlier revision said
    /// "RAISING it tightens the bound", which is true only while the coins
    /// at or above the floor can still cover the amount.  Past that point
    /// the wallet refuses and the fallback below re-sends the create with
    /// NO floor, so that offer is dust-funded again and the bound is gone:
    /// raising the fraction further makes that outcome MORE common, not
    /// less, and it is the outcome a Dexie "Too many input coins" refusal
    /// reports AT THIS FRACTION.  Lowering the fraction loosens the bound
    /// instead, and below 1 / 124 the CAT-leg bound plus the fee coin
    /// exceeds the 125 inputs Dexie was measured to accept.  So the useful
    /// range is narrow, the remedy for a refusal is to combine the coins
    /// (chia wallet coins combine), and the only fraction change that can
    /// help is a small REDUCTION -- and only when it is the floored create
    /// the wallet is refusing.
    ///
    /// AND THE RANGE IS WIDER THAN THAT [review #162, round 7].  [0, 1) is
    /// closed at the bottom, so 0.002 loads without complaint and bounds the
    /// CAT leg at 500 -- above Dexie's limit on its own.  Under 1 / 124 the
    /// floor stops guaranteeing what it exists for: a create the wallet
    /// SATISFIES can be refused for input count, and "a refusal means no
    /// floor was sent" is then false.  config.cpp warns at load, and the
    /// [dexie-too-many-inputs] warning computes ceil(1 / frac) and inverts
    /// its advice rather than assuming the 0.01 case.
    ///
    /// 0 disables the floor and restores the previous request byte for
    /// byte.  Range [0, 1).  XCH-funded offers never carry it: their coins
    /// are shaped by the coin pool and budgeted by the XCH lock ledger.  If
    /// the wallet answers that the floor leaves too little to spend, the
    /// create is retried once without it and a warning names the offer.
    /// Read at startup.  See execution/offer_min_input_coin.hpp.
    double offer_min_input_coin_frac{0.01};

    // [ALWAYSOFFER 2026-08-30] Side-aware BBO sanity (see bbo_sanity.hpp).
    // Aggressive deviation (would EXECUTE dislocated) keeps the tight
    // 10%; passive deviation (merely RESTS far from a thin book, e.g. a
    // cost-floored ask above a crashed book) is allowed much wider.
    // Check 1 (model mid vs BBO midpoint) gets its own threshold so a
    // recovering one-sided book cannot re-suppress every tier.
    double bbo_sanity_max_aggressive_dev{0.10};
    double bbo_sanity_max_passive_dev{0.30};
    double bbo_sanity_max_mid_dev{0.50};

    /// [S70 2026-09-20] What ends an offer that is merely OLD.  `cancel`
    /// (default) is the unconditional hard-TTL cancel.  `expire` leaves an
    /// offer that verifiably carries offer_expiry_secs' max_time to the
    /// chain and retires it with a FREE local cancel once a chain clock,
    /// read kExpiredRetireDepthBlocks below the wallet's synced height, is
    /// past that max_time; the soft-TTL
    /// adverse rule, every price rule and every safety cancel still apply,
    /// and an offer with no verified expiry keeps the hard TTL.  The
    /// reasoning and the wallet facts are in execution/offer_expiry.hpp --
    /// including the one offer_expiry_secs above declined to claim: an
    /// expired PENDING_ACCEPT trade stays in get_locked_coins() until it is
    /// cancelled, so this mode is what lands that cancel.
    /// `expire` with no expiry configured anywhere is rejected at load: it
    /// would read as "TTL cancels are off" while changing nothing.
    ///
    /// [review #164 2026-09-21] THAT CLOCK IS NOT THE WALLET'S OWN, and this
    /// comment was the LAST place in the tree still saying it was -- the
    /// defect this review round is about, reproduced inside its own fix, in
    /// the file an operator reads before setting the key.  Only the HEIGHT is
    /// anchored to the wallet's processed chain (get_height_info).  The
    /// TIMESTAMP at that height is whatever the first answering full-node
    /// peer says, with no signature, proof of space, VDF or consensus check
    /// (rpc/wallet_requests.hpp has the 2.7.4 line numbers), and the depth
    /// bounds reorgs only, never a liar.
    ///
    /// So `expire` carries a PRECONDITION, and it is not optional: the wallet
    /// must reach the chain only through a full node on THIS host.  The pass
    /// censuses the wallet's full-node peers either side of the clock read
    /// and retires nothing unless every one of them is local; while that does
    /// not hold -- most obviously when the local node is down -- retires
    /// pause and those offers keep their coins locked, logged as "no trusted
    /// chain clock".  Check the wallet's own get_connections before enabling.
    TtlCancelMode ttl_cancel_mode{TtlCancelMode::Cancel};

    /// [S71 2026-09-20] Step 8's reserve-exposure rule.  `legacy` is the pair
    /// of spendable-based checks that cancelled 528 offers in 14 days at an
    /// average age of 27 blocks; `unified` is one verdict from lock-invariant
    /// inputs (execution/exposure_gate.hpp).
    /// [CHURN 2026-10-26] `unified` is now the DEFAULT.  It shipped off, the
    /// live config never turned it on, and with four pairs spending XCH and
    /// two spending BYC `legacy` had become the bot's main cancel source: 402
    /// of the 675 cancels in 17 h of the live log (2026-10-25/26), median
    /// offer age 2.5 minutes.  `exposure_rule: legacy` is still accepted as a
    /// rollback.
    /// [review #164] `unified` also fails CLOSED in one direction, which is
    /// not a reserve breach and does not say so in the log: while a LIVE
    /// resting offer's pair cannot be resolved against this config (an
    /// adopted UNKNOWN wallet record, or a pair since REMOVED from the file
    /// -- a merely DISABLED pair is still mapped), the resting sum is a lower
    /// bound while `owned` still counts the coins that offer locks, so new
    /// posts are suppressed on both sides.  It never cancels a resting offer
    /// on that account.  Watch for "exposure (unified) ... cannot be
    /// projected -- a LIVE resting offer's pair is not in this config".
    ExposureRule  exposure_rule{ExposureRule::Unified};
    /// [S71] Unified rule only.  New posts are suppressed when the projected
    /// balance is below the reserve; RESTING offers are cancelled only below
    /// reserve x (1 - this).  [0, 1]; 1 never cancels (suppress only).
    double        exposure_cancel_hysteresis_pct{0.25};
    /// [S71] Unified rule only.  A resting offer younger than this is never
    /// an exposure-cancel candidate.  Peak-height blocks (18.75 s): 32 is
    /// ten minutes.  [0, 4608].
    std::uint32_t exposure_cancel_min_age_blocks{32};

    /// [S72 2026-09-20] When a resting offer is cancelled for PRICE.
    /// `deviation` (default) is the selective refresh: drift from the tier's
    /// new optimal price past kSelectiveRefreshThreshold x tier scale, the
    /// soft-TTL adverse threshold, and the anchor override.  `margin`
    /// replaces all three with one test -- would a fill at the resting price
    /// still earn the edge Step 7 demands of a NEW offer
    /// (max(min_profit_margin, quote_width_sigma_mult x combined_sigma,
    /// tibetswap fee))?  A crossed offer is still cancelled
    /// first, kMinRefreshAgeBlocks still protects a young one, and
    /// favourable drift never cancels (it only adds edge).
    ///
    /// [review #164] WHICH centre that edge is measured against is not a
    /// detail, and an earlier revision of this comment named only one.  BOTH
    /// of Step 7's centres are judged and the KINDER edge decides: the
    /// shifted ladder centre alone is the wrong frame for "what would this
    /// fill earn", and the fair centre alone cancels what the pricer just
    /// posted on the side being shed (execution/cross_guard.hpp).
    /// Nor is the switch a free reduction in wasted cancels: replayed over
    /// the recorded fortnight the rule fires at some block of the recorded
    /// life of up to 7 of the 15 offers that actually FILLED, and `margin`
    /// drops the anchor override, so nothing pulls a favourably-drifted quote
    /// back toward the touch (cpp/tests/test_price_cancel_replay.cpp).
    PriceCancelMode price_cancel_mode{PriceCancelMode::Deviation};
    /// [S72] Margin rule only.  The fraction of Step 7's posting floor a
    /// RESTING offer must keep.  (0, 1].  1.0 cancels the moment the edge
    /// dips under the posting floor -- and Step 7 routinely posts tiers
    /// exactly AT that floor, so at 1.0 any adverse tick refreshes them.
    /// The post and cancel thresholds must not coincide; 0.5 keeps an offer
    /// until it has lost half the edge a new one would need.
    double        price_cancel_edge_retain{0.5};

    // [FLOOR 2026-08-30] The Step 7 ask floor mode: "strict" (never quote
    // below basis+margin -- the old unconditional behaviour), "aging"
    // (floor decays with position age via inventory_aging, finally making
    // max_loss_relax_bps real), or "off" (market pricing governs; the BBO
    // aggressive cap still bounds how far below the book an ask can go).
    // See strategy/no_loss_floor.hpp for the rationale.
    std::string no_loss_floor_mode{"strict"};
    uint32_t num_tiers{4};                  // Tier count per side.
    std::vector<double> tier_spacing_bps;   // Length == num_tiers.
    std::vector<double> tier_size_pct;      // Length == num_tiers, sum ~= 1.0.

    /// Global cap on half-spread (bps) after all compounding multipliers.
    /// Prevents the multiplicative chain (regime * whale * VPIN * OFI * tactic)
    /// from producing effective market withdrawal.
    /// Default 250 bps half-spread = 500 bps round-trip = 5% total.
    double   max_half_spread_bps{250.0};

    // -- Fair-value deviation guard -----------------------------------------
    // The ladder is centred on the dexie book mid.  Nothing used to validate
    // that mid against anything, so when it was wrong EVERY tier was wrong in
    // the same direction and a single taker could lift the whole ladder: on
    // 2026-08-01 all six XCH/BYC ask tiers filled 9-11% below the price
    // implied by external data, while each fill logged a POSITIVE realized
    // P&L because the basis had been inflated by equally-mispriced bids.
    //
    // These knobs deliberately have working defaults and are absent from
    // config.yaml: the guard must protect an unconfigured deployment.

    /// Maximum tolerated deviation (bps) of a posted tier price from the
    /// INDEPENDENT fair value, in the direction that loses money -- a bid
    /// above fair value, or an ask below it.  Offending tiers are CLAMPED to
    /// the band edge, never dropped; the bot keeps quoting in all conditions.
    /// Default 300 bps (3%).  Measured against 1 500 XCH/wUSDC.b tier quotes
    /// (the healthy book), the worst binding-direction deviation was
    /// -112 bps on asks and +11 bps on bids, so 300 bps never binds there.
    /// 0 disables the clamp.
    double   max_fair_value_deviation_bps{300.0};

    /// Extra width (percent) applied to every tier's distance from the mid
    /// when NO independent fair value is available for a pair.  Quoting blind
    /// at normal width is what let the sweep happen; widening keeps us in the
    /// market but out of easy reach.  Default 50 (tiers sit 1.5x further from
    /// the mid).  0 disables the widening.
    double   blind_quote_widen_pct{50.0};

    /// Minimum price step (bps) inserted between successive tiers that all
    /// clamp to the same fair-value band edge.  Without it, six clamped asks
    /// collapse onto one price: six creation fees and six locked UTXOs for
    /// what is economically a single level (observed with the no-loss floor
    /// on 2026-07-30).  Default 10 bps.
    double   fair_value_clamp_tier_step_bps{10.0};

    // -- Uncertainty-scaled quoting -----------------------------------------
    // The binary usable/Unavailable cliff treated the solve's sigma as a
    // validity flag.  It is a WIDTH INSTRUCTION: at the 2026-08-01 sweep the
    // solve knew XCH/BYC was worth ~1.3608 +- 467 bps while the book said
    // 1.2673, and because 467 exceeded the 200 bps usability ceiling the
    // estimate was discarded and six asks were posted 9-11% below the truth.
    // These knobs make the ladder CENTRE an uncertainty-weighted blend of the
    // pair's own mid and the external estimate, and make the ladder's minimum
    // half-spread scale with the combined uncertainty.  Both are absent from
    // the shipped config.yaml on purpose: the defaults must protect an
    // unconfigured deployment, and no pair is named anywhere.

    /// Blend the ladder centre toward the external solve estimate, weighted
    /// by inverse variance (book sigma = spread/2 + staleness + depth, the
    /// same terms the solve itself uses; external sigma = the solve's own).
    /// At the sweep this moves the XCH/BYC centre from 1.2673 to ~1.345
    /// (external weight 0.84, because a 2114 bps book deserves almost no
    /// vote), while on healthy XCH/wUSDC.b (book sigma ~131 bps vs CexDirect
    /// sigma ~133 bps) the centre moves only ~17 bps -- the tight fresh book
    /// keeps pricing itself.  Default true.
    bool     quote_center_blend_enabled{true};

    /// Minimum ladder half-spread as a multiple of the combined 1-sigma of
    /// the blended centre (k_sigma).  The floor is
    ///     max(configured tier spacing, k * combined_sigma,
    ///         min_profit_margin_bps, tibetswap_fee_bps)
    /// and every existing floor downstream (no-loss, peg guard, competitive
    /// cap) still applies.  Default 1.0 -- quote one standard deviation out.
    /// At the sweep: combined sigma ~427 bps -> lowest ask at
    /// centre * 1.0427 ~= 1.4026, i.e. 0.8% below the 1.4143 truth instead of
    /// 10.4% below it.  On XCH/wUSDC.b the combined sigma is ~93 bps, inside
    /// the pair's existing 200-300 bps tier spacing, so nothing changes.
    /// 0 disables the sigma term (existing floors still apply).
    double   quote_width_sigma_mult{1.0};

    // -- Avellaneda-Stoikov reservation offset --------------------------------
    // [AS-RES 2026-08-01] The A-S reservation price was computed every
    // heartbeat in Step 4 and discarded: Step 7 centred the ladder on the
    // (uncertainty-blended) market mid and read only the risk quote's sizes.
    // Measured consequence on 2026-07-31: ~116 XCH held against an ~80 XCH
    // target and no selling lean anywhere in the posted ladder.  These knobs
    // shift the ladder CENTRE by the bounded inventory term
    //
    //     centre' = centre * (1 - q * gamma * sigma^2 * tau)
    //
    // where q = signed imbalance normalized to the pair's ratio target
    // (positive = long base), sigma = the honestly-warmed ANNUALIZED
    // volatility (see VolatilityEstimator::rehydrate_from_ticks), and tau =
    // the quote-refresh horizon as a year fraction (~19 min = 3.615e-5 yr).
    // Full dimensional analysis in strategy/reservation_offset.hpp.  All
    // downstream guards (sigma width floor, fair-value clamp, no-loss floor,
    // peg guards, competitive caps) are untouched and act on the shifted
    // centre.  No pair is named anywhere; the keys are absent from the
    // shipped config.yaml on purpose -- the defaults are the operative
    // values and must protect an unconfigured deployment.

    /// Master switch for the reservation offset.  Default true -- connecting
    /// this term to the posted ladder is the point of the mechanism; with an
    /// unwarmed estimator the sigma floor makes the term ~0 anyway (see
    /// as_reservation_gamma numbers below), so enabling it is safe even with
    /// no history.
    bool     as_reservation_enabled{true};

    /// Risk-aversion for the reservation offset, DIMENSIONLESS in the
    /// normalized units above (q as a fraction of target, sigma relative and
    /// annualized, tau in years) -- deliberately NOT strategy.gamma, whose
    /// 0.003 belongs to the raw-A-S formula's units and would make this term
    /// 0.0006 bps at the measured state (decorative).  Default 1000:
    /// the per-unit-imbalance lean gamma * sigma^2 * tau at the measured
    /// sigma = 1.11 annualized and tau = 19 min is 445 bps, far above the
    /// 100 bps rail below, so at high volatility the RAIL governs and the
    /// formula provides the smooth scaling beneath it:
    ///     sigma = 1.11 -> 445 bps per unit q  (rail binds for |q| > 0.22)
    ///     sigma = 0.50 ->  90 bps per unit q
    ///     sigma = 0.20 ->  14 bps per unit q
    ///     sigma = 0.001 (floor, no history) -> 3.6e-4 bps: nothing.
    /// At the measured 2026-07-31 state (q = +0.45, sigma = 1.11) the raw
    /// offset is 200.4 bps, capped to 100: bids AND asks shift down 1%, the
    /// correct selling lean the bot was observed failing to produce.
    double   as_reservation_gamma{1000.0};

    /// Rail (bps) on the reservation shift of the ladder centre, the bound
    /// approved when this mechanism was first planned.  Default 100 (1%).
    /// Applied symmetrically to both signs of imbalance.  0 disables the
    /// offset entirely (a zero cap admits no shift).
    double   as_reservation_max_offset_bps{100.0};

    // -- 24h Activity-adaptive tier margin and spacing -----------------------
    /// When enabled, market maker margins and tier spacings dynamically scale
    /// between configured minimums and maximums based on trailing confirmed fills
    /// and resting order-book depth.
    bool     activity_adaptive_spacing{false};
    int      activity_target_fills_24h{24};
    double   activity_book_weight{0.5};
    std::uint32_t activity_lookback_blocks{1662};

    // -- Triangulation weights ----------------------------------------------
    // The fair value is a weighted least-squares solve over the graph of
    // assets and pairs (see fair_value_solver.hpp).  Every knob below is a
    // 1-SIGMA UNCERTAINTY in basis points -- the honest error bar on one class
    // of observation -- because that is the only thing the solve needs and the
    // only thing an operator can reason about.  Weights are 1/sigma^2, so
    // halving a sigma quadruples that source's influence; nothing is a
    // dimensionless "importance" dial and no pair is named anywhere.

    /// 1-sigma disagreement between an external USD price feed and the
    /// on-chain market, in bps.  NOT the feed's quoting precision: CoinGecko
    /// prints XCH to eight digits, but its number and the dexie XCH/wUSDC.b
    /// mid routinely differ by ~1%, and 1% is what must be carried into the
    /// solve.  Default 100 bps, from that measured agreement.
    double   fair_value_feed_sigma_bps{100.0};

    // [PARANCHOR 2026-08-30] Error bars for anchors derived from DECLARED
    // pars (pegged_assets), by the declaration's own kind:
    //
    //   * par_sigma: prefer_market_cross == false -- a wrapper, par by
    //     construction (one unit is a claim on one currency unit).
    //   * par_market_sigma: prefer_market_cross == true -- a market-
    //     determined peg (BYC): par is an aim the market usually honours
    //     (7-day VWAP 1.001) but does not owe us, so the bar is wider.
    //
    // Par anchors are FALLBACK ONLY: a pair's solve consults them only
    // when it fails without them, so these sigmas can never out-vote
    // live market evidence (see par_anchor.hpp).
    //
    // BOTH interact with fair_value_max_sigma_bps: any two-anchor solve
    // combines in quadrature, so EVERY pairing drawn from {feed, par,
    // par_market} must stay under the ceiling or that combination is a
    // silent no-op -- the loader warns per failing pairing.  Defaults
    // chosen so all pairings clear 200: worst is par_market twice,
    // sqrt(2)*140 = 198; the BYC case is sqrt(100^2+140^2) = 172.
    double   fair_value_par_sigma_bps{100.0};
    double   fair_value_par_market_sigma_bps{140.0};

    /// FLOOR (bps) on the 1-sigma of an AMM implied price: the uncertainty a
    /// pool deep enough to be genuinely arbitrage-pinned still carries, which
    /// is the swap fee plus the arbitrage band.  Default 50 bps (TibetSwap's
    /// 0.7% fee implies roughly half that band each side).
    ///
    /// This was formerly the WHOLE sigma, applied flat to every pool.  That
    /// gave a $500 pool weight 1/(50e-4)^2 = 4.0e4 against ~242 for the book
    /// it was outvoting -- about 166:1 -- on the strength of an arbitrage
    /// argument that does not hold at $500.  The actual sigma is now derived
    /// from pool depth (see fair_value_amm_depth_k_bps) and this value is only
    /// its best-case asymptote.
    double   fair_value_amm_sigma_bps{50.0};

    /// Calibration constant for the depth-weighted AMM sigma, in bps:
    ///
    ///     sigma_bps = max(fair_value_amm_sigma_bps,
    ///                     fair_value_amm_depth_k_bps / sqrt(pool_usd))
    ///
    /// Numerically it is the sigma a $1 pool would carry; operationally it is
    /// set by the crossover point where an AMM stops outvoting a mediocre
    /// order book.  Default 15000 bps, calibrated so the live BYC pool lands
    /// just ABOVE the book it competes with rather than 16,500x below it:
    ///
    ///     pool             pool_usd    AMM sigma   competing book sigma
    ///     BYC              ~$501        670 bps    643 bps  (BYC/wUSDC.b)
    ///     wUSDC.b          ~$1,125      447 bps    130 bps  (XCH/wUSDC.b)
    ///     100x BYC pool    ~$50,100      67 bps    -- (approaches the floor)
    ///     ~$90,000+                      50 bps    -- (at the floor)
    ///
    /// In weight terms the BYC pool goes from 166x the book it was outvoting
    /// to 0.92x it -- a peer rather than a dictator -- while the wUSDC.b pool
    /// sits an order of magnitude below the tight book it competes with, which
    /// is correct for $1,125 of depth against a live two-sided market.
    ///
    /// The one out-of-sample check available agrees: at the 2026-08-01 sweep
    /// the BYC pool was wrong by ~550 bps (implied 1.4917, truth ~1.414), so
    /// 670 bps is the right order of magnitude and the old flat 50 bps
    /// understated the real error by roughly 11x.
    double   fair_value_amm_depth_k_bps{15000.0};

    /// Maximum age (seconds) of an AMM sample before it stops contributing.
    double   fair_value_amm_max_age_sec{300.0};

    /// Floor (bps) on the uncertainty attributed to an order-book mid, so that
    /// a momentarily one-tick book cannot claim near-infinite weight.
    double   fair_value_min_book_sigma_bps{10.0};

    /// Uncertainty (bps) added per heartbeat since a book's mid last MOVED.
    /// A frozen quote is not a fresh one: the BYC/wUSDC.b mid sat at exactly
    /// 1.1030 for 26+ consecutive snapshots (longest freeze 30.4 h) while
    /// reporting an age of 0 seconds, and the true price drifted underneath it
    /// the whole time.  Default 5 bps per heartbeat, so a book frozen for an
    /// hour (~60 heartbeats) carries ~300 bps of drift uncertainty and stops
    /// being able to outvote anything.
    double   fair_value_stale_sigma_bps_per_print{5.0};

    /// [STALECAP 2026-10-31] Ceiling (bps) on that staleness term; 0 = no
    /// ceiling.  Without one, a book that simply goes quiet never stops
    /// growing: the XCH/BYC Dexie book sat still at 1.4303/1.4577 for ~676
    /// heartbeats, read ~3381 bps, and the sigma-scaled width floor
    /// (quote_width_sigma_mult) pushed its ladder 40-75% off the market.
    /// Default 500 bps, reached after ~100 heartbeats (~55 min): still above
    /// fair_value_max_sigma_bps, so a frozen book alone never yields a usable
    /// fair value, and a quiet pair quotes a few percent wide, not halfway.
    double   fair_value_stale_sigma_max_bps{500.0};

    /// Depth term: uncertainty (bps) attributed to a book observed with a
    /// single resting third-party offer, decaying as 1/sqrt(n) with the offer
    /// count.  Default 30 bps -- small next to the width and staleness terms,
    /// which is correct: depth is a weak signal here and should not dominate.
    /// 0 disables the term.
    double   fair_value_depth_ref_bps{30.0};

    /// Above this solved 1-sigma (bps), a fair value is reported as
    /// UNAVAILABLE and the widen-don't-clamp path engages.  A 300 bps clamp
    /// band around an estimate that is itself uncertain to more than this is
    /// not a guard, it is theatre.  Default 200 bps.  Note that a pair between
    /// two feed-anchored assets inherently sits near
    /// sqrt(2) * fair_value_feed_sigma_bps ~= 141 bps, so this must stay
    /// comfortably above that or every pair goes blind.
    double   fair_value_max_sigma_bps{200.0};

    /// At or below this solved 1-sigma (bps), a cross-checked value is
    /// promoted to the CexDirect / Triangulated tiers; above it the value is
    /// still usable but reported as Inferred.  Default 150 bps.
    double   fair_value_tight_sigma_bps{150.0};

    /// The deviation band is widened by this multiple of the solve's own
    /// sigma:  band = max_fair_value_deviation_bps + mult * sigma_bps.
    /// A shakier fair value therefore clamps less aggressively instead of
    /// being trusted exactly as far as a firm one.  Default 1.0.  0 makes the
    /// band a flat max_fair_value_deviation_bps.
    double   fair_value_sigma_band_mult{1.0};

    /// Extra tier width, as a fraction of the absolute CONSISTENCY RESIDUAL,
    /// applied when a pair's own book disagrees with the rest of the graph.
    /// The residual is the disagreement signal: when the books cannot all be
    /// right, one of them is about to move, and quoting tight into that is how
    /// a ladder gets swept.  Default 0.5 -- a 1 200 bps disagreement pushes
    /// tiers 600 bps further out.  0 disables residual-driven widening.
    double   fair_value_residual_widen_ratio{0.5};

    /// Residual magnitude (bps) below which no extra widening is applied.
    /// Books never agree to the basis point; only a real disagreement should
    /// move quotes.  Default 150 bps.
    double   fair_value_residual_widen_floor_bps{150.0};

    // -- Order-book micro-price blend schedule -------------------------------
    // The order-book mid is a Stoikov micro-price: each side's TOUCH PRICE is
    // weighted by the OPPOSITE side's top-N depth, so the estimate leans
    // toward the thin side -- the side that moves next.  That is genuinely the
    // right estimator on a tight two-sided book and it is why it is here.
    //
    // WHAT THIS SCHEDULE IS FOR -- AND WHAT IT IS NOT.  The micro-price's
    // information content collapses as the book widens.  "Which side is
    // thinner" is a statement about the next tick; on a 1259 bps book there is
    // no next tick to speak of, and the answer says essentially nothing about
    // fair value.  THAT is what the schedule below addresses, and it is the
    // only thing it addresses.
    //
    // It is NOT a boundedness mechanism, and must never be re-purposed as one.
    // Until 2026-09-02 the estimator substituted each side's top-N VWAP for
    // its touch price.  The premise usually cited for the taper is correct --
    // each side's VWAP does lie OUTSIDE the BBO by construction (bid_vwap <=
    // best_bid, ask_vwap >= best_ask) -- but the conclusion drawn from it, to
    // add a clamp and taper the weight off with width, was wrong twice over:
    //
    //   * The right remedy was to fix the estimator.  Weighting the TOUCH
    //     PRICES makes the result a convex combination of best_bid and
    //     best_ask, hence bounded inside the book for every depth ratio and
    //     every spread, with no clamp and no taper required.
    //   * The taper cannot bound anything, because it disengages exactly where
    //     the unbounded form was worst.  Writing d_b = best_bid - bid_vwap,
    //     d_a = ask_vwap - best_ask and S = the spread, the old form escaped
    //     below the bid whenever ask_depth/bid_depth > (S + d_a)/d_b -- S is
    //     ADDITIVE IN THE NUMERATOR, so a NARROWER spread made escape EASIER.
    //     Live XCH/DBX confirmed it: 1,849 clamp firings over ~39h, binding on
    //     46.9% of ingests, and the taper fully disengaged at 95.3% of them.
    //
    // BYC/wUSDC.b (~65 deep bids vs ~9 thin asks) published a "mid" of
    // 1.144728 sitting EXACTLY on its own best ask at block 9087661, against a
    // true BYC value of ~$1.01 corroborated five independent ways.  That was
    // the unbounded estimator, not the schedule.
    //
    // With the estimator corrected, the weight is still degraded continuously
    // with relative spread, purely on the information-content argument:
    //
    //     w_micro = clamp(1 - (spread_bps - narrow) / (wide - narrow), 0, 1)
    //     mid     = w_micro * microprice + (1 - w_micro) * BBO midpoint
    //
    // Both knobs are ABSENT from the shipped config.yaml on purpose: the
    // defaults below must work unedited, because an operator who never touches
    // config.yaml is exactly the operator this defect reached.

    /// At or below this relative spread (bps), the micro-price is used whole.
    ///
    /// Default 200 bps, chosen against MEASURED snapshot spread distributions
    /// over the seven days to 2026-08-01:
    ///
    ///     pair            p10    p50    p90     n
    ///     XCH/wUSDC.b     130    237    315     509
    ///     XCH/DBX          41     63    123     489
    ///     XCH/BYC          58    794   2549     440
    ///     BYC/wUSDC.b     290   1163   1452     509
    ///
    /// XCH/DBX (p90 = 123) sits entirely inside the narrow band and keeps the
    /// micro-price in full.  XCH/wUSDC.b -- the healthy, profitable pair the
    /// fix must not disturb -- straddles it: at its p50 of 237 bps the weight
    /// is 0.94, and at its p90 of 315 bps still 0.81, so substantially all of
    /// its micro-price behaviour survives.  Setting narrow at its p50 instead
    /// would have cut the healthy pair's weight to 0.5 for no reason; setting
    /// it wider would have started trusting XCH/BYC's 794 bps p50.
    double   microprice_narrow_bps{200.0};

    /// At or above this relative spread (bps), the micro-price is discarded
    /// entirely and the plain BBO midpoint is used.
    ///
    /// Default 800 bps.  Same measured distributions.  This is set just above
    /// XCH/BYC's p50 (794) and far below BYC/wUSDC.b's p10 (290 -> w = 0.85)
    /// and p50 (1163 -> w = 0), so the pathological pair lands essentially at
    /// the plain midpoint in its normal state while XCH/wUSDC.b never comes
    /// close to reaching zero weight (its p99 of 365 bps still carries 0.73).
    /// The band 200..800 is also wide enough that the weight moves smoothly
    /// rather than snapping -- a discontinuity here is what made the old
    /// "deviates >10% from BBO midpoint, clamp to it" guard useless.
    double   microprice_wide_bps{800.0};

    // -- Published-mid BBO band ---------------------------------------------
    //
    // The order-book mid is clamped to its own BBO inside
    // compute_orderbook_mid(), but the PUBLISHED mid is a further blend of
    // that number with CEX (30%) and optionally AMM references, so it could
    // exit the book again.  That re-exit is the exact mechanism that let
    // self-referential garbage propagate: the artifact BYC/wUSDC.b "mid" of
    // 1.1447 (vs a $1.01 truth corroborated five independent ways) fed the
    // USD cross, and a comparably broken CEX reference at 30% weight could
    // drag a healthy pair's published mid ~430 bps out of its own executable
    // interval.  So the published mid is clamped to the dust-filtered
    // third-party BBO widened by a band:
    //
    //     band_bps = max(floor_bps, spread_frac * book_spread_bps)
    //
    // and the clamp applies only while the dex book is two-sided and fresh
    // (per stale_threshold) -- a stale book is history, not "now", and a
    // fresh CEX print should govern it.  When the clamp binds it is logged
    // at warning level: it means an external reference disagrees with the
    // live book beyond tolerance, which is either an arbitrage or a broken
    // feed, and both deserve eyes.
    //
    // Both knobs are ABSENT from the shipped config.yaml on purpose; the
    // defaults must work unedited.

    /// Minimum band (bps) beyond the BBO regardless of the book's spread.
    ///
    /// Default 150 bps.  The healthy pair, XCH/wUSDC.b, has a measured
    /// CexDirect solve sigma of ~133 bps: a genuine one-standard-deviation
    /// CEX-vs-DEX disagreement on a tight fresh book must NOT trip the
    /// clamp, so the floor sits just above one sigma.  Anything much larger
    /// stops being an invariant: the BYC artifact pulled the USD cross 13%
    /// (~1300 bps) off truth, and at the 30% CEX blend weight that reaches
    /// the published mid as a ~430 bps excursion -- the floor must be well
    /// below that to catch it.
    double   published_mid_band_floor_bps{150.0};

    /// Band as a fraction of the book's own relative spread.
    ///
    /// Default 0.25.  A wide book is a weak claim about location, so an
    /// external reference is allowed to pull further outside it.  Measured
    /// at the 2026-08-01 sweep (block 9087661): XCH/BYC's book was
    /// 1.1334/1.4013 (2114 bps) while external truth was 1.4143 -- 93 bps
    /// ABOVE the best ask.  A hard clamp to the raw BBO would forbid the
    /// published mid from ever reaching truth on that book; 0.25 * 2114 =
    /// 528 bps of allowance covers it with margin.  On the healthy pair's
    /// p50 spread of 237 bps the term is 59 bps, safely below the floor, so
    /// tight books get the floor and wide books get proportional room.
    double   published_mid_band_spread_frac{0.25};

    /// Minimum annualized sigma passed to the GLFT/A-S formula.
    /// When the Yang-Zhang estimator returns zero (flat market), the
    /// raw half-spread degenerates to (1/kappa)*ln(1+kappa/gamma) and
    /// the volatility-driven position-sizing term vanishes.  A small
    /// floor keeps the formula well-behaved.  Default 0.001 (~0.1%).
    double   sigma_floor{0.001};

    /// High-volatility regime multiplier for spread widening.
    /// Applied multiplicatively to the base spread when the regime
    /// detector flags high volatility.  Default 1.80 (80% wider).
    double   high_vol_multiplier{1.80};

    /// On-chain fee per offer/cancel (mojos).  Default 0.00001 XCH.
    std::uint64_t offer_fee_mojos{10'000'000ULL};

    /// Number of blocks to observe in startup market-analysis mode before
    /// entering active trading.  0 = skip analysis.  Range [0, 1440].
    /// Example: 20 blocks ≈ 17 minutes at 52 s/block.
    uint32_t startup_analysis_blocks{0};

    /// [T4-02] Reorg protection: number of confirmations required before a
    /// fill is treated as final.  Fills detected at confirmed_at_index are
    /// held in a pending buffer until current_block - fill_block >= this
    /// value.  Default 6 blocks (~5 min at 52 s/block).  0 = instant.
    uint32_t confirmation_depth_blocks{6};

    /// [T4-11] How often (in blocks) to run full offer-state reconciliation
    /// between wallet RPC state and in-memory pending-offers map.
    /// Default 20 blocks (~17 min).  0 = disabled.
    uint32_t reconciliation_interval_blocks{20};

    /// [T7-10] Batch offer creation: merge same-side tiers for a pair into
    /// a single RPC call, reducing per-heartbeat transaction count from ~40
    /// to ~10 (one offer per side per pair).  The merged offer sums the
    /// mojo amounts across tiers.  All constituent tiers share the same
    /// offer ID for lifecycle tracking.
    /// false = current behavior (one offer per tier).
    /// true  = merge same-side tiers.
    bool     batch_offers_enabled{false};

    /// Minimum fraction of confirmed balance that must remain spendable
    /// before the engine will post new offers.  Range [0, 1].  Default 0.25.
    double   min_spendable_reserve_pct{0.25};

    /// [XCH-LOCK-LEDGER 2026-08-23] Fraction of the cycle's free XCH
    /// (above the fee reserve) that one posting cycle may lock into
    /// SPEND-SIDE offers, measured in WHOLE-COIN terms by the coin-lock
    /// ledger.  Buy-XCH offers are deliberately cap-EXEMPT (they
    /// net-increase XCH when filled; only the fee-reserve floor applies
    /// to them), so 0.0 stops spend-side posting but is NOT a full
    /// shutdown.  Range [0, 1].  Default 0.5: one cycle can never commit
    /// more than half the free coin value to the spend side, so no single
    /// requote burst can walk spendable XCH to zero the way the
    /// 2026-08-23 incident did.
    double   xch_cycle_commit_frac{0.5};

    /// Extra blocks beyond offer_ttl_blocks before an offer is considered
    /// "stuck" and eligible for forced cancellation + alerting.
    uint32_t stuck_offer_age_blocks{30};

    // -- [S14 2026-09-13] Proof-gated cancel escalation ---------------------
    //
    // An accepted cancel can strand: the wallet reports PENDING_CANCEL for
    // days while every maker coin stays unspent and the offer stays takeable.
    // The engine re-cancels such an offer (secure, with a raised fee) only
    // when the wallet reports the trade live AND the full node shows every
    // maker coin unspent.  Defaults equal the constants in
    // execution/cancel_escalation.hpp (a test pins that).  Block counts are
    // peak-height blocks, ~18.75 s each.

    /// Master switch.  false = never re-cancel automatically; stranded
    /// cancels are then only visible as 'Cancelling' rows.
    bool          cancel_escalation_enabled{true};
    /// Blocks a PENDING_CANCEL offer is left alone before a re-cancel, and
    /// the spacing between escalations.  96 = ~30 min.  >= 1.
    std::uint32_t cancel_escalation_window_blocks{96};
    /// Fee-bearing re-cancels per offer (counted across restarts) before
    /// ONE CancelUnresolved alert.  0 = alert without ever paying.
    std::uint32_t cancel_escalation_max_attempts{3};
    /// Fee added over the highest earlier cancel fee.  >= 10,000,000 (chia
    /// MEMPOOL_MIN_FEE_INCREASE): a smaller step cannot replace a conflicting
    /// spend.
    std::uint64_t cancel_escalation_fee_step_mojos{10'000'000ULL};
    /// Ceiling on one escalated cancel fee.  > the fee step.
    /// 100,000,000 = 0.0001 XCH.
    std::uint64_t cancel_escalation_max_fee_mojos{100'000'000ULL};
    /// Minimum blocks between two probes of one offer (a doubling back-off,
    /// capped at the window) and the window for a PENDING_ACCEPT record.
    /// 8 = 2.5 min.  In [1, window].
    std::uint32_t cancel_escalation_retry_blocks{8};
    /// Offers probed per heartbeat (one wallet get_offer and one node coin
    /// lookup each).  >= 1.
    std::uint32_t cancel_escalation_max_probes{5};

    // -- Minimum balance management -----------------------------------------

    /// XCH to hold back from offer allocation for paying on-chain fees
    /// (offer cancellation / creation).  Deducted from the available
    /// capital pool in Step 7 before the tier ladder is built, so offers
    /// never lock the last `fee_reserve_xch` of spendable XCH.
    /// Default 1.0 XCH.
    double   fee_reserve_xch{1.0};

    /// Minimum spendable XCH required before posting offers (Step 8 gate).
    /// Unlike fee_reserve_xch (which protects trading inventory), this is
    /// the absolute minimum XCH the wallet must have to pay on-chain fees.
    /// If spendable XCH drops below this, offer posting is skipped.
    /// Set lower than fee_reserve_xch so fees can draw from the reserve
    /// without blocking trading.  Default 0.01 XCH (~3× typical fee).
    double   fee_min_spendable_xch{0.01};

    /// Minimum spendable XCH required before executing take_offer-based
    /// strategies (crossed-book, midpoint recycling, buyer).  This is
    /// intentionally higher than fee_min_spendable_xch to leave enough headroom
    /// for Chia UTXO coin-selection quirks during taker flows.
    double   taker_min_spendable_xch{0.25};

    /// Expected mean CHIA inter-block interval in seconds.  Used by runtime
    /// freshness checks that convert block-age limits into wall-clock time.
    double   block_time_seconds{52.0};

    /// Number of spendable coins to keep unallocated as "dry powder" for
    /// opportunistic trades (arbitrage, crossed-book takes).  Step 7
    /// deducts this from the XCH UTXO headroom calculation so the tier
    /// ladder never locks the last N coins.  Default 2.
    int      arb_reserve_coins{2};

    /// Minimum units of each asset to keep as reserve.  Offers on the
    /// side that would deplete an asset below this level are suppressed.
    /// Uses the pair's mojos_per_unit for conversion.  [PAIRMIN
    /// 2026-10-26] While wallet_balance_caps_enabled is on, Step 7 also
    /// sizes every CAT's pools to leave it unsold, as it does for an
    /// asset_reserve_units entry, so a small holding posts a smaller
    /// ladder instead of having its whole side suppressed.  Default 1.0.
    double   min_reserve_units{1.0};

    /// [GAS-RESERVE 2026-10-24] Per-asset reserve, in display units, keyed
    /// by lowercase CAT asset id.  An entry REPLACES min_reserve_units for
    /// that asset in Step 8's reserve gates and Step 7's inventory
    /// throttle, and also caps that asset's pools at the very end of
    /// Step 7 to confirmed-minus-reserve -- the same last-word cap
    /// fee_reserve_xch gets for XCH -- so the ladder is sized to leave the
    /// reserve unsold instead of being suppressed outright, even with
    /// wallet_balance_caps_enabled off (execution::sizing_reserve_units).
    /// Built for wmilliETH.b: the warp rebalancer unwraps it into ETH to
    /// pay Base gas, and the asks must never sell the last of it.  XCH has
    /// its own reserve (fee_reserve_xch) and is refused as a key.  Default
    /// empty.
    std::unordered_map<std::string, double> asset_reserve_units;

    /// Minimum offer size in base-asset units.  Tiers with a size below
    /// this value (converted to mojos) are dropped in Step 7.  Prevents
    /// dust-sized offers that waste fees and wallet UTXOs.  Default 0.1.
    double   min_offer_size_units{0.1};

    /// Maximum offer size per tier in base-asset units for XCH-base pairs.
    /// Tiers larger than this are capped down.  0 = no cap.  Default 5.0.
    /// No tier is capped below its own tier minimum
    /// (PairConfig::tight_tier_min_offer_units).
    double   max_offer_size_units{5.0};

    // -- [REVIVE2 2026-10-22] revive_market pairs in thin markets ----------
    // See xop/strategy/revive.hpp. All four apply only to pairs with
    // PairConfig::revive_market set.

    /// Minimum ladder half-spread, in bps around the centre, while a revive
    /// pair's third-party book is thin (one-sided, empty, or possibly ours).
    /// 0 = no extra floor. Default 300 (3%).
    double   revive_min_half_spread_bps{300.0};

    /// Largest tier, in base-asset units, while a revive pair's book is thin.
    /// Never below the pair's minimum offer size. 0 = no cap. Default 1.0.
    double   revive_max_offer_size_units{1.0};

    /// A revive pair stops quoting once its total P&L (realized plus the
    /// mark of its inventory) is more than this many USD below its peak in
    /// the last 24 hours. 0 = no budget. Default 10.0.
    double   revive_daily_loss_budget_usd{10.0};

    /// When true a revive pair runs its own flash-crash state machine: its
    /// own crash pauses only it, it does not trip or hold the global guard,
    /// and it keeps posting while another pair holds the global guard.
    /// false = the pre-2026-10-22 global behaviour. Default true.
    bool     revive_isolate_flash_crash{true};

    /// When true, Step 7 caps the bid pool (avail_capital) at the quote-
    /// asset wallet's confirmed balance, and the ask pool (avail_inventory)
    /// at the base-asset wallet's confirmed balance, for CAT assets.  XCH
    /// is already capped unconditionally via xch_confirmed_balance_ above.
    /// Prevents oversized offers when the wallet does not actually hold
    /// enough to back the Avellaneda/risk-sized pool.  Default true.
    bool     wallet_balance_caps_enabled{true};

    /// When true, Step 7 ensures the bid pool is large enough to emit at
    /// least one tier of the pair's minimum offer size
    /// (effective_min_offer_units) when the quote wallet has sufficient
    /// balance (and likewise for the ask pool / base wallet).
    /// Counteracts aggressive risk/allocator shrinking that would otherwise
    /// produce zero tier quotes despite ample wallet capacity to trade.
    /// Respects ratio-rebalance mode: only floors the side being acquired
    /// (bids in AcquireBase, asks in AcquireQuote, both in Neutral).
    /// Default true.
    bool     deploy_idle_inventory_enabled{true};

    /// Minimum units of each asset desired for active trading.  When an
    /// asset is below this level, the engine biases toward acquiring it
    /// by posting only buy-side offers.  Default 10.0.
    double   min_trading_units{10.0};

    /// When true, automatically post one-sided offers to acquire
    /// depleted assets when below min_trading_units.  Default true.
    bool     auto_rebalance_enabled{true};

    /// Enable target-ratio inventory rebalancing around ratio_target.
    /// When enabled, Step 8 can force one-sided posting based on the
    /// pair's value ratio using hysteresis thresholds.
    bool     ratio_rebalance_enabled{true};

    /// Target base-value ratio for each pair in [0, 1].
    /// 0.5 = equal base/quote value split.
    double   ratio_target{0.50};

    /// Optional per-pair target base-value ratio override.
    /// Key is pair name (e.g. "XCH/wUSDC.b"), value in (0, 1).
    std::unordered_map<std::string, double> ratio_target_by_pair;

    /// Enter rebalance mode when ratio deviates beyond this band from
    /// ratio_target. Example with target=0.5 and enter=0.1:
    ///   ratio >= 0.6 -> acquire quote, ratio <= 0.4 -> acquire base.
    double   ratio_band_enter{0.10};

    /// Optional per-pair enter-band override (deadband half-width in ratio
    /// space, in (0, 0.5)).  When set for a pair, replaces the global
    /// ratio_band_enter for that pair.  Allows the GUI to expose a "Target
    /// % +/-" tolerance per asset that gets mapped to a wider/narrower
    /// rebalance deadband on each pair the asset participates in.
    /// The corresponding exit band is derived as min(global exit, this/2).
    std::unordered_map<std::string, double> ratio_band_enter_by_pair;

    /// Optional per-asset portfolio target weight (fraction in [0, 1]).
    /// Keys are upper-cased asset symbols ("XCH", "BYC", "WUSDC.B", ...).
    /// Sum across keys should approximate 1.0 but is not enforced here.
    /// Consumed by the soft drift guard in Step 7 (see
    /// `asset_drift_guard_enabled`) and *not* by ratio rebalancing.
    std::unordered_map<std::string, double> asset_target_allocations;

    /// Optional per-asset tolerance around the target weight (fraction).
    /// Same upper-cased keys as `asset_target_allocations`.  The soft
    /// drift guard treats `[target - tol, target + tol]` as the no-action
    /// zone; outside that band, the relevant side of every pair touching
    /// the asset is tapered linearly toward zero, hitting zero at
    /// `target +/- asset_drift_guard_max_factor * tol`.
    std::unordered_map<std::string, double> asset_target_tolerances;

    /// When true, Step 7 applies an asset-level soft drift guard:
    /// once an asset's actual portfolio fraction exceeds
    /// `target + tol`, the bid pool of every pair where that asset is
    /// base (and the ask pool of every pair where it is quote) is
    /// scaled by `max(0, 1 - (excess - tol) / ((max_factor-1) * tol))`.
    /// Symmetric behaviour when an asset falls below `target - tol`.
    /// Stops e.g. arbitrage / cross-pair skew from accumulating an asset
    /// well past its target even when one pair's ratio controller is
    /// already in AcquireQuote.  Default true.
    bool     asset_drift_guard_enabled{true};

    /// Multiplier on tolerance defining the "hard taper" point.  At
    /// `excess = (max_factor - 1) * tol` the soft cap reaches zero.
    /// Default 2.0, meaning drift up to `target + tol` is unaffected,
    /// drift to `target + 2*tol` is fully suppressed on the acquiring
    /// side.  Must be > 1.0.
    double   asset_drift_guard_max_factor{2.0};

    /// [TARGET-GAP 2026-10-26] When true, Step 4 raises each pair's bid size
    /// to at least its share of min(base coin's deficit below its target,
    /// quote coin's excess above its target), valued in XCH from
    /// wallet-confirmed balances over the `asset_target_allocations` coins
    /// (xop/strategy/target_gap.hpp).  The pairs buying, or spending, one
    /// coin share its gap, so together they never take it past its target.
    /// The strategy sizes the bid as q_max - TOTAL base held, so without
    /// this a coin held past q_max gets no bid however far below its target
    /// it is.  Runs before the Step 6 risk limits, so every limit and cap
    /// still applies; prices are untouched.  Off for a heartbeat while a
    /// targeted coin's balance is missing, unvalidated or older than
    /// pace_max_balance_age_blocks, or it has no XCH price (logged once per
    /// change); the pace balance refresh runs while this is on to keep those
    /// balances fresh, reading only from a synced wallet.  No effect without
    /// targets.  Applies live.  Default true.
    bool     target_gap_sizing_enabled{true};

    /// [COINBUDGET 2026-10-30] Share a coin between the pair sides that spend
    /// it (xop/strategy/coin_budget.hpp).  XCH/wUSDC.b, XCH/BYC and XCH/DBX
    /// asks sell the same XCH, the wmilliETH.b/XCH bids spend it too, and
    /// wUSDC.b and BYC each fund two pairs; Step 7 sized every side as if it
    /// held the whole coin, and Step 8 then posted first come, first served.
    /// With this on, when last heartbeat's sides together wanted more of a
    /// coin than its confirmed balance minus its reserve, each side's pool is
    /// capped at its share: the same fraction of what it asked for, never
    /// more than that, with what a side leaves passed to the others.  Nothing
    /// is capped while the claims fit.  Applies live.  Default true.
    bool     coin_budgets_enabled{true};
    /// [TIERFIRST 2026-10-31] Fill every pair's minimum tiers before any
    /// pair's tiers grow past their minimums (operator, 2026-10-31).  On a
    /// pair with tier minimums, a side the strategy sized below its full
    /// ladder of minimum offers is raised to it (not a side the drift guard
    /// tapered or stopped, nor the side ratio rebalancing leaves alone); the
    /// wallet caps and the coin's share still bound it, and short of funds
    /// the tight tiers are skipped first.  A short coin then funds every
    /// side's minimum tiers, widest tier first, before the rest is split by
    /// demand.  Applies live.  Default true; false sizes each side from its
    /// own pool and splits a short coin by demand alone, as before.
    bool     minimum_tiers_first{true};
    /// [WAITGROW 2026-11-01] Wait to grow (operator, 2026-11-01).  With
    /// minimum_tiers_first and coin_budgets_enabled on, each side's tiers
    /// grow past their minimums only out of the coin it can actually lock:
    /// its share of what the coin has free (spendable plus pending change,
    /// less its reserve) plus what its own resting offers hold, split the
    /// way a short coin is (every side's minimum tiers first), less the room
    /// the XCH lock cap (xch_cycle_commit_frac) needs to post the largest
    /// XCH offer again.  Short of that, every tier stays at its minimum.
    /// When a planned tier has no offer and the free coin cannot fund it,
    /// Step 8 retires the resting tiers grown furthest past their plan to
    /// give the coin back.  Overnight on 2026-10-31 the wide tiers grew out
    /// of a share of the confirmed balance, which counts coin locked in our
    /// own offers, and the tight tiers could not post.  Not with batched
    /// offers.  Applies live.  Default true; false grows the tiers out of
    /// the confirmed balance as before.
    bool     wait_to_grow{true};

    // -- [PACE 2026-09-13] Pace controller (default OFF) -------------------
    // Sells an overweight CAT QUOTE asset toward its asset_target_allocations
    // band, at a bounded daily budget, through the bid ladder of its XCH/<K>
    // pairs (xop/strategy/pace_controller.hpp).  Valuation uses the
    // independent fair value and wallet balances only.  Validation:
    // parse_strategy and load_config (config.cpp).  Every key is
    // restart-required, except that pace may be DISABLED live.  Block counts
    // are PEAK heights: 4,608 per day.
    bool                     pace_enabled{false};
    std::vector<std::string> pace_assets{};                        ///< upper-cased CAT symbols; never XCH
    std::uint32_t            pace_horizon_blocks{64'512};          ///< [4608, 414720]; 14 days
    double                   pace_enter_tol_mult{1.5};             ///< (0, 10]; enter when share > target + mult x tol
    double                   pace_exit_tol_mult{1.0};              ///< [0, 10) and < enter; leave at target + mult x tol
    double                   pace_max_resting_frac{0.5};           ///< (0, 1]; resting <= frac x daily budget
    double                   pace_min_tier_units{1.0};             ///< (0, 1e6] base units; <= max
    double                   pace_max_tier_units{5.0};             ///< (0, 1e6] base units
    std::uint32_t            pace_max_tiers{3};                    ///< [1, 16]
    double                   pace_tighten_step_bps{25.0};          ///< [1, 1000]
    double                   pace_tighten_max_bps{300.0};          ///< [0, 5000]; 0 = size-only pacing
    double                   pace_min_edge_bps{50.0};              ///< (0, 2000]
    double                   pace_edge_sigma_mult{1.0};            ///< [0, 5]; edge = max(min_edge, mult x sigma)
    double                   pace_max_fair_value_sigma_bps{200.0}; ///< (0, 2000]; <= fair_value_max_sigma_bps when enabled
    std::uint32_t            pace_max_balance_age_blocks{20};      ///< [1, 4608]; also bounds the target-gap floor's balances
    double                   pace_reprice_min_bps{50.0};           ///< (0, 1000]
    std::uint32_t            pace_reprice_min_age_blocks{96};      ///< [12, 4608]

    /// Exit rebalance mode when ratio returns inside this tighter band
    /// around ratio_target (hysteresis to avoid side-flip churn).
    double   ratio_band_exit{0.05};

    /// When true, Step 8 suppresses one side entirely while in ratio
    /// rebalance mode. When false, ratio mode is advisory only.
    bool     ratio_force_one_sided{true};

    /// Minimum side scaling multiplier used by ratio-mode sizing in Step 7.
    /// The overweight side is reduced toward this value.
    double   ratio_tier_size_scale_min{0.35};

    /// Maximum side scaling multiplier used by ratio-mode sizing in Step 7.
    /// The underweight side is boosted up to this value.
    double   ratio_tier_size_scale_max{1.15};

    /// When true (and auto_rebalance_enabled is also true), the engine
    /// reprices the tightest ask tier to just below the current DEX
    /// best ask when the quote asset is depleted and the inventory
    /// ratio exceeds quote_recovery_ratio_threshold.  This makes the
    /// engine the cheapest seller on the DEX so buyers prefer our
    /// offer, accelerating the rebalance.  Default true.
    bool     quote_recovery_enabled{true};

    /// Inventory ratio threshold that activates quote-recovery pricing.
    /// When abs(inventory_ratio) >= this value with the quote asset
    /// depleted, the tightest ask tier is undercut aggressively.
    /// Default: 0.75 (75% base-heavy triggers recovery).
    double   quote_recovery_ratio_threshold{0.75};

    /// Basis points below the current best ask to price the recovery
    /// ask tier.  Smaller = less slippage; larger = fills faster.
    /// Default: 5.0 bps (0.05% undercut).
    double   quote_recovery_undercut_bps{5.0};

    // -- XCH inventory-preservation throttle -------------------------------

    /// When enabled, XCH-base asks become progressively less competitive as
    /// confirmed XCH falls through the configured thresholds.
    bool     xch_ask_throttle_enabled{true};

    /// Confirmed XCH level where ask throttling begins.
    double   xch_ask_throttle_caution_xch{2.0};

    /// Confirmed XCH level where ask throttling becomes materially stronger.
    double   xch_ask_throttle_low_xch{1.0};

    /// Confirmed XCH level where only a defensive outer ask is kept.
    double   xch_ask_throttle_critical_xch{0.35};

    /// Global aggressiveness multiplier for ask widening / size reduction.
    /// 1.0 = baseline, <1 = gentler, >1 = more protective.
    double   xch_ask_throttle_aggressiveness{1.0};

    // -- Coin pool management -----------------------------------------------

    /// Target number of spendable XCH coins to maintain.  The engine
    /// periodically self-sends to split large coins into this many
    /// chunks, ensuring enough UTXOs for concurrent multi-tier offers.
    /// 0 = disabled (no automatic coin splitting).
    /// Default: 20 (sufficient for 3 pairs x 6 tiers x 2 sides = 36,
    /// with some headroom from change outputs).
    int      coin_pool_target_count{20};

    /// Target denomination for each split coin, in XCH.
    /// The engine creates coins of this size when splitting.
    /// Default: 5.0 XCH.
    double   coin_pool_target_xch{5.0};

    /// How often (in blocks) to run coin pool maintenance.
    /// Default: 50 blocks (~43 minutes).  0 = only at startup.
    uint32_t coin_pool_interval_blocks{50};

    // -- CAT coin pool management -------------------------------------------

    /// Target number of spendable coins for each CAT wallet (BYC, wUSDC.b,
    /// etc.).  Works identically to coin_pool_target_count but applies to
    /// every CAT asset referenced by an enabled pair.
    /// 0 = disabled (no CAT coin splitting).
    /// Default: 10.
    int      cat_coin_pool_target_count{10};

    /// Target denomination for each split CAT coin, in display units
    /// (NOT mojos).  Converted to mojos using the pair's mojos_per_unit.
    /// For wUSDC.b (1000 mojos/unit), a value of 50.0 → 50,000 mojos.
    /// For BYC (1000 mojos/unit), a value of 50.0 → 50,000 mojos.
    /// Default: 50.0 units.
    double   cat_coin_pool_target_units{50.0};

    /// [COINPOOL-TOKEN 2026-11-01] Per-token CAT coin pools, keyed by the
    /// token's name as the pair names spell it (e.g. "wUSDC.b") or by its
    /// asset id.  When this is non-empty, ONLY the tokens listed here are
    /// split, each to its own count and size, and cat_coin_pool_target_count
    /// / cat_coin_pool_target_units are ignored: one size for every CAT
    /// split DBX into coins no DBX tier could use, and asked wmilliETH.b for
    /// more than it held.  A listed token's pool is checked every heartbeat
    /// while it is short, before Step 8 posts, and splits only when a free
    /// coin can make at least one coin of its size -- so a coin freed by a
    /// cancelled or refreshed offer is split before a new offer locks it
    /// whole again (2026-11-01: wUSDC.b sat in ~100-unit coins and four bids
    /// worth ~125 locked ~430).  Empty (the default) keeps the global setting.
    std::map<std::string, CatCoinPoolTarget> cat_coin_pool_tokens;

    // -- Gap-aware dynamic tier spacing -------------------------------------

    /// Enable gap-aware dynamic tier spacing.
    bool     gap_aware_spacing{true};

    /// Minimum gap width (bps) in competing order book to target.
    double   min_gap_bps{50.0};

    /// Maximum distance from mid (bps) to scan for gaps.
    double   max_gap_scan_bps{1500.0};

    /// Blend factor for gap-directed spacing [0, 1].
    double   gap_blend_factor{0.6};

    // -- Competitive anchor pricing -----------------------------------------

    /// Anchor Tier 0 to the best competing offer instead of mid ± spacing.
    /// When the order book has competing offers, this places our tightest
    /// tier 1 tick better than the best competitor, making us top-of-book.
    /// Subsequent tiers step outward by competitive_anchor_stride_bps.
    /// Falls back to mid-based spacing when no competing offers exist.
    bool     competitive_anchor_enabled{false};

    /// Max distance (bps) from mid for a valid anchor.  Default 500.
    double   competitive_anchor_max_distance_bps{500.0};

    /// Inter-tier stride (bps) from the anchor point.  Default 65.
    double   competitive_anchor_stride_bps{65.0};

    // -- Untrustworthy-reference quoting gate --------------------------------

    /// Heartbeats the dexie mid may sit unchanged before we refuse to post
    /// new offers on that pair (see MarketDataFeed::dex_print_age).
    /// Measured: the BYC/wUSDC.b dexie mid held exactly 1.1030 for 26+
    /// consecutive snapshots (longest freeze 30.4h, 92.6% of observations
    /// unchanged) while the TibetSwap cross said 1.016196 -- the book was
    /// 854 bps wrong, and we kept quoting around it.  Default 6, roughly
    /// two hours at the ~19-minute heartbeat.  0 disables the staleness leg
    /// of the gate.  Deliberately NOT in config.yaml: the default must work
    /// unconfigured.
    uint32_t dex_print_stale_heartbeats{6};

    // -- Wallet-RPC polling throttles ([WALLET-LOAD 2026-08-04]) -------------
    // The wallet daemon was being hammered to the point of freezing the
    // wallet app: detect_fills issued one get_offer per tracked offer
    // (~26) every heartbeat.  These knobs cut that volume without
    // weakening the cae2bfd fill guarantees -- a fill missed for K-1
    // heartbeats is DELAYED detection, not lost (CONFIRMED offers stay
    // tracked until processed; the completeness sweep also catches).
    // Deliberately absent from config.yaml: defaults are the operative
    // values.  Full decision logic: execution/wallet_poll_throttle.hpp.

    /// Skip status polling for offers younger than this many blocks -- a
    /// just-posted offer cannot have settled.  0 disables the age gate.
    uint32_t detect_fills_min_age_blocks{2};

    /// M: after this many consecutive polls still PENDING_ACCEPT, an offer
    /// drops to every-Kth-heartbeat polling (unless the book price is
    /// within striking distance -- 2x its post-time distance-from-mid --
    /// which resets it to every heartbeat).  0 disables the backoff.
    uint32_t detect_fills_backoff_polls{10};

    /// K: while backed off, poll every Kth heartbeat.  Values <= 1
    /// effectively disable the backoff.
    uint32_t detect_fills_backoff_interval{3};

    // -- Adverse-selection-aware tier sizing ---------------------------------

    /// Enable adverse-selection-aware tier sizing.
    bool     adverse_selection_sizing{true};

    /// Decay factor for adverse-selection sizing (lower = more outer-heavy).
    double   adverse_selection_decay{0.7};

    /// Volatility threshold above which decay is halved -- compared against
    /// the ANNUALIZED sigma the ladder step passes in.
    ///
    /// [AS-WARM recalibration 2026-08-01] Raised from 0.05 (config.yaml had
    /// 0.005) to 2.0.  The old values were tuned in a world where the
    /// volatility estimator was never ready and sigma was pinned at the
    /// 0.001 floor, so the branch NEVER fired in production and there is no
    /// working semantic to preserve.  With the warm-started estimator sigma
    /// is honest -- measured 0.4-1.9 annualized across pairs -- and a
    /// threshold of 0.005 would fire permanently on every pair, silently
    /// halving decay and pushing ~82% of ladder capital to the outer
    /// 230-300 bps tiers (weights [0.8, 1.9, 4.4, 10.4, 24.6, 57.8]%
    /// instead of the configured ~[10, 12, 15, 18, 22, 23]%) while fills
    /// happen at 30-130 bps.  2.0 (200% annualized) fires only in genuinely
    /// extreme regimes; it also sits above XCH/BYC's measured 1.91, which
    /// is partly inflated by pre-fix self-priced mids still present in the
    /// warm-start history.  0 = always use base decay.
    double   adverse_selection_sigma_threshold{2.0};

    // -- Fill-rate-weighted adaptive tier sizing ----------------------------

    /// Enable fill-rate-adaptive tier sizing.
    bool     fill_rate_sizing{true};

    /// Blend factor for fill-rate sizing [0, 1].
    double   fill_rate_blend{0.30};

    /// Lookback window in hours for fill-rate computation.
    int      fill_rate_lookback_hours{24};

    /// Minimum allocation fraction per tier when fill-rate sizing is active.
    double   fill_rate_min_pct{0.05};

    // -- AMM blend weight for market data feed ------------------------------

    /// Weight of the TibetSwap AMM implied price in the composite mid-price.
    ///
    /// DEFAULT 0.0 -- THE AMM IS A VALIDATOR, NOT A PRICE INPUT.
    ///
    /// The AMM sample feeds two consumers: this blend (composite mid ->
    /// market_mid -> centre of every ladder) and the fair-value solve that
    /// checks those ladder prices.  Letting it do both makes the guard's
    /// reference the same number that moved the thing being checked -- the
    /// solve would "confirm" a price it had itself set, and the deviation
    /// band would measure nothing.  This weight was inert until the TibetSwap
    /// client gave it a producer; wiring that client is what made the cycle
    /// real, so the cycle is broken here at the input side.
    ///
    /// Validation is the more valuable of the two roles: as a price input the
    /// AMM would move quotes by at most its blend share, while as an
    /// independent edge it is what turns a leg priced only by one wide frozen
    /// book from Unavailable into a usable clamp.  So the blend gives way.
    ///
    /// Setting this above 0 re-creates the cycle and is not supported.
    double   amm_blend_weight{0.0};

    // -- Wall-aware retail niche pricing ------------------------------------

    /// Competing offers larger than this threshold (XCH) are classified as
    /// "walls".  The engine will not undercut walls in the competitive cap
    /// (Step 7) and will widen spreads to capture a retail niche premium
    /// (Step 5).  On Chia DEX, offers are atomic — small traders cannot
    /// take wall-sized offers and must use our smaller, accessible ones.
    /// Default 20.0 XCH.
    double   wall_size_threshold_xch{20.0};

    /// Spread widening factor when walls are detected.  Applied as a
    /// multiplier on total_spread_bps in Step 5.  Default 0.15 = 15%
    /// wider spreads targeting the captive retail market segment.
    double   wall_niche_premium_pct{0.15};

    // -- Cost-aware orphan evaluation (startup reconciliation) ---------------
    //
    // Scholarly basis:
    //   Guéant, Lehalle & Fernandez-Tapia (2013) — inventory-risk-aware
    //     cancellation: cancel cost vs. expected adverse selection loss.
    //   Gao & Wang (2020) — zero-offer gap during cancel→repost is the
    //     primary adverse selection cost for latent market makers.
    //   Aït-Sahalia & Saglam (2017) — stale-quote risk scales with price
    //     deviation, remaining lifetime, and offer size.
    //
    // When the engine restarts and discovers wallet offers it doesn't
    // track ("orphans"), the default behavior was to cancel them all.
    // This wastes fees and creates a zero-offer gap.  When enabled, the
    // engine evaluates each orphan's current market attractiveness and
    // adopts well-priced orphans instead of cancelling them.

    /// Master switch for cost-aware orphan evaluation.  When false,
    /// startup reconciliation cancels all orphans (legacy behavior).
    bool     orphan_adopt_enabled{true};

    /// Maximum adverse price deviation (fraction) to adopt an orphan.
    /// An orphan whose price has drifted adversely beyond this threshold
    /// is cancelled.  Default 0.02 (2%).  Adverse means: bid too high
    /// relative to current mid (overpaying) or ask too low (underselling).
    double   orphan_adverse_threshold{0.02};

    /// Maximum age in blocks for an adoptable orphan.  Offers older than
    /// this are cancelled regardless of price accuracy.  Default 120
    /// blocks (~104 minutes).  Prevents adopting offers with very old
    /// coin references that may fail on-chain.
    uint32_t orphan_max_adopt_age_blocks{120};

    /// Extra adverse-deviation tolerance (fraction) granted to orphans
    /// that would reduce the current inventory imbalance.  For example,
    /// if we are long and the orphan is an ask (sell), it helps rebalance
    /// inventory and gets this bonus before the threshold check.
    /// Default 0.01 (1% additional tolerance → effective 3% for helpers).
    double   orphan_inventory_bonus{0.01};

    // -- Cross-pair correlated inventory skewing (Guéant 2019) --------------
    //
    // When multiple pairs share a common asset (e.g. XCH is base in
    // XCH/wUSDC.b and XCH/BYC; BYC is in both XCH/BYC and BYC/wUSDC.b),
    // each pair's inventory skew should account for inventory pressure
    // from the other pairs.  This creates a cross-pair demand signal:
    //
    //   If XCH/BYC is short BYC (needs BYC), AND BYC/wUSDC.b also trades
    //   BYC, then BYC/wUSDC.b should skew its bids UP to acquire more BYC.
    //
    // The adjustment is additive to the standard inventory_ratio:
    //   effective_ratio = clamp(inv_ratio + cross_adj, 0, 1)
    //   cross_adj = cross_pair_skew_phi * Σ(deviation_P' * weight_P')
    //
    // where the sum runs over all OTHER pairs sharing a base or quote asset
    // with the current pair, deviation is (inv_ratio_P' - 0.5) normalised,
    // and weight is the market allocator fraction (or 1/N if disabled).

    /// Master switch for cross-pair correlated skewing.
    bool     cross_pair_skew_enabled{false};

    /// Strength of the cross-pair signal [0, 1].  Higher values cause
    /// stronger coordination between pairs sharing assets.  Conservative
    /// default 0.3 limits the adjustment to ±0.15 of the ratio.
    double   cross_pair_skew_phi{0.30};

    // -- PID adaptive spread controller -------------------------------------
    //
    // Feedback loop that tightens spreads when offers aren't filling and
    // widens when fills become frequent.  Operates per-pair using an EMA
    // of a per-block binary fill signal (1 = any fill this block, 0 = none).
    //
    // PID output drives a spread multiplier:
    //   error = target_fill_rate - ema_fill_rate
    //   output = Kp*e + Ki*∫e + Kd*de/dt
    //   mult = clamp(1.0 - output, pid_min_mult, pid_max_mult)
    //
    // Positive error (underfilling) -> mult < 1.0 -> tighter spreads.
    // Negative error (overfilling)  -> mult > 1.0 -> wider spreads.

    /// Master switch for PID adaptive spread controller.
    bool     pid_spread_enabled{true};

    /// Target fill rate: fraction of blocks where at least one fill occurs.
    /// 0.10 = target one fill per ~10 blocks (~8.7 minutes).
    double   pid_target_fill_rate{0.10};

    /// Proportional gain.  Controls immediate response to fill-rate error.
    double   pid_kp{0.8};

    /// Integral gain.  Addresses persistent underfilling/overfilling.
    double   pid_ki{0.05};

    /// Derivative gain.  Dampens oscillation from rapid error changes.
    double   pid_kd{0.2};

    /// EMA smoothing factor for fill-rate signal.  Lower = smoother.
    /// 0.02 gives an effective window of ~50 blocks (~43 minutes).
    double   pid_ema_alpha{0.02};

    /// Minimum spread multiplier (maximum tightening).  0.70 = tighten 30%.
    double   pid_min_mult{0.70};

    /// Maximum spread multiplier (maximum widening).  1.30 = widen 30%.
    double   pid_max_mult{1.30};

    /// Anti-windup clamp for the integral error accumulator.
    double   pid_integral_max{2.0};

    /// Number of blocks before the PID controller activates (warm-up period).
    /// During warm-up the controller observes but does not adjust spreads.
    uint32_t pid_warmup_blocks{50};

    // -- Adaptive competitiveness-threshold PID controller -----------------
    // Companion to the spread PID above.  Where the spread PID adjusts the
    // half-spread of newly posted offers, this controller adjusts the
    // *competitiveness gate* (Step 8 of the engine pipeline) -- the integer
    // 0-10 score below which a tier is suppressed before posting.
    //
    // Rationale (v0.7.47 audit): even at 8/10 competitiveness, fills can
    // dry up in trending markets when the static gate keeps weak tiers
    // suppressed.  The PID monitors the binary fill signal per block and
    // lowers the effective gate when fills fall below target, raising it
    // when we are over-trading.  Output is an integer offset added to the
    // pair's base threshold (1 for stablecoin pairs, 3 otherwise as of
    // v0.7.46), clamped to [comp_pid_min_offset, comp_pid_max_offset] and
    // then to the legal gate range [0, 10].
    //
    // See cpp/include/xop/strategy/competitiveness_pid.hpp for the
    // controller implementation and its unit tests.

    /// Master switch for the competitiveness-threshold PID controller.
    bool     comp_pid_enabled{true};

    /// Target fill rate in blocks-with-fills / total-blocks units.
    /// 0.05 ~= one fill per ~17 minutes at 52 s blocks.
    double   comp_pid_target_fill_rate{0.05};

    /// PID gains (output is in *integer offset units*).
    double   comp_pid_kp{8.0};
    double   comp_pid_ki{0.5};
    double   comp_pid_kd{2.0};

    /// EMA smoothing alpha for the per-block fill signal.
    double   comp_pid_ema_alpha{0.02};

    /// Anti-windup clamp on the integral accumulator.
    double   comp_pid_integral_max{4.0};

    /// Warm-up window before the controller emits non-zero offsets.
    uint32_t comp_pid_warmup_blocks{50};

    /// Output offset bounds.  Negative = lower gate (more aggressive).
    int      comp_pid_min_offset{-3};
    int      comp_pid_max_offset{+3};
};

/// [STEP6-CAUSE 2026-09-13] The q_max a pair's AvellanedaStoikov is built
/// with: the pair's q_max_override when set, else strategy.q_max.  The one
/// copy of that resolution: the Engine constructor builds the strategies
/// with it, and Step 4 stores it so Step 6 can print it next to q.  Step 5
/// (step_apply_spread_optimizer) still reads the global strategy.q_max on
/// purpose -- switching it would change quoting (TODO S50).
[[nodiscard]] double effective_q_max(const PairConfig& pair_cfg,
                                     const StrategyConfig& strategy_cfg) noexcept;

// ---------------------------------------------------------------------------
// Risk / inventory management thresholds.
//
// Percentages are expressed as fractions in [0, 1].
//   soft_limit_pct          -- begin aggressive quote skewing.
//   hard_limit_pct          -- pull quotes on overweight side.
//   single_cat_cap_pct      -- max portfolio fraction in any one CAT.
//   kelly_fraction          -- fraction of full Kelly to use (Half-Kelly = 0.5).
//   max_capital_per_pair_pct-- upper bound on capital allocated to one pair.
//
// Circuit breakers (ISO/IEC 27001:2022 §8.20 -- continuous risk monitoring):
//   max_drawdown_frac    -- peak-to-trough drawdown fraction OF PORTFOLIO
//                           EQUITY that pauses the engine.  Default 10%
//                           (0.10).  [DRAWDOWN-EQUITY 2026-08-04] Renamed
//                           from max_drawdown_pct: the old key measured
//                           against the P&L high-water mark, whose small
//                           denominator (~$25 of accumulated profit vs a
//                           ~$158 portfolio) turned a normal ~5% overnight
//                           XCH retrace into a "60% drawdown" false trip
//                           at 04:14 on 2026-08-04.  The old key's 0.05
//                           was set before the breaker math even worked
//                           and was never calibrated; presence of the old
//                           key is now a hard config error so a stale
//                           P&L-calibrated value cannot silently apply to
//                           equity semantics.
//   loss_window_blocks   -- rolling window size in blocks for the time-window
//                           loss circuit breaker.  Default 1152 blocks ≈ 10 h
//                           at the Chia mean block time of 52 s.
//   max_window_loss_bps  -- maximum P&L loss within the rolling window,
//                           in basis points OF PORTFOLIO EQUITY
//                           ([DRAWDOWN-EQUITY 2026-08-04]: 250 bps of the
//                           measured ~$150 book is ~$3.75, vs the $1.09
//                           the retired |P&L-HWM| anchor produced).
//                           A value of 0 disables the window breaker.
//   breaker_realert_minutes -- once a breaker has PAUSED the engine, the
//                           persisting condition is logged at info level
//                           and the CRITICAL alert is re-raised at most
//                           this often (measured spam every ~10-30 s
//                           while paused on 2026-08-04).
// ---------------------------------------------------------------------------
struct RiskConfig {
    /// [S31] Heartbeat staleness, in seconds, before the dead man's switch
    /// cancels the whole book.  0 disables it.
    ///
    /// Default 600.  Observed live, normal cycles run 3.2-13.9s against a
    /// pathological 3.96h, so ten minutes sits three orders of magnitude
    /// above normal and far below pathological -- the margin is not a
    /// judgement call.  ON by default, deliberately: the failure it prevents
    /// has now happened twice with real money (six four-hour-old bids filling
    /// in one second on 08-25; ten offers orphaned by a stray --dry-run on
    /// 08-26), while the failure it can CAUSE is cancelling a book the engine
    /// has demonstrably not touched for ten minutes -- which is the outcome
    /// an operator would ask for anyway.
    std::uint32_t watchdog_stall_seconds{600};

    double   soft_limit_pct{0.60};
    double   hard_limit_pct{0.80};
    double   single_cat_cap_pct{0.12};
    double   kelly_fraction{0.50};
    double   max_capital_per_pair_pct{0.20};

    // -- Circuit breakers ---------------------------------------------------
    double   max_drawdown_frac{0.10};       ///< Equity drawdown threshold (0,1].
    uint32_t drawdown_grace_blocks{100};    ///< Blocks to skip drawdown check at startup.
    uint32_t loss_window_blocks{1152};      ///< Rolling window size in blocks.
    double   max_window_loss_bps{500.0};    ///< Max window P&L loss (bps of equity; 0=disabled).
    uint32_t breaker_realert_minutes{30};   ///< Min minutes between repeat breaker alerts while paused.

    /// [S20 2026-08-24] Heartbeats an asset's last-known USD price may be
    /// carried without a fresh valuation-grade print before the equity
    /// figure is declared DEGRADED.
    ///
    /// Degradation freezes the drawdown PEAK only.  Both breakers stay
    /// ARMED and keep comparing against that frozen peak -- disarming them
    /// would make a risk control fail open for a condition that can
    /// persist for hours, while the engine goes on quoting.  The carry
    /// VALUE also keeps being used either way, because a data gap must not
    /// read as a crash; what expires is only its authority to ratchet the
    /// high-water mark.
    ///
    /// Duration: the counter advances once per heartbeat, and the observed
    /// cadence is ~17-21 s (NOT the nominal 52 s block time), so 720 is
    /// roughly 3.5-4.2 hours.  0 disables the expiry.
    uint32_t valuation_carry_ttl_blocks{720};

    // -- Flash crash detection (T7-07, T7-08) --------------------------------
    double   flash_crash_threshold_pct{0.20};      ///< Drop % to trigger crash (0,1].
    /// Blocks of history the crash detector scans (one entry per block).
    /// 0 scans the whole retained buffer (~1000 blocks) -- the pre-S12
    /// behaviour, under which one junk print held a global posting halt
    /// for hours.  Default matches recovery_stable_blocks_phase2: a drop
    /// no longer visible inside the recovery window is not a FLASH crash.
    uint32_t flash_crash_window_blocks{100};
    uint32_t recovery_stable_blocks_phase1{50};     ///< Blocks stable for Crash→Recovery.
    uint32_t recovery_stable_blocks_phase2{100};    ///< Blocks stable for Recovery→Normal.
    double   recovery_stability_band_pct{0.05};     ///< Max price deviation in recovery.
    /// [STALEHIST 2026-10-22] A pair whose newest price is more than this
    /// many blocks old has stopped publishing a mid; the crash and recovery
    /// checks leave it out, so its frozen history cannot hold every other
    /// pair paused (PreTradeCheck::price_history_is_stale). 0 keeps every
    /// pair in, the pre-2026-10-22 behaviour.
    uint32_t flash_crash_stale_history_blocks{10};
    /// [WIDEBOOK 2026-10-29] A mid from a filtered book wider than this can
    /// mark a low but never the high the crash check measures a drop from,
    /// and judges recovery only when a whole tail is that wide
    /// (PreTradeCheck::series_crashing / series_stable). One side of a thin book vanishing moves the mid by
    /// half the gap it leaves, so a fake jump big enough to read as a 20%
    /// crash on the way back needs a book roughly 4,000 bps wide. On
    /// 2026-10-29 XCH/BYC's near ask kept vanishing (6,976 bps books, mid
    /// 1.6 -> 2.15 -> 1.5) and held every pair paused. A real crash still
    /// trips even when it widens the book, as Dexie's does when takers eat
    /// the stale bids. Crossed and unmeasured books (spread 0) always count.
    /// 0 counts every sample, the old behaviour.
    double   flash_crash_max_spread_bps{2000.0};

    // -- Circuit-breaker rebalance (T7-09) -----------------------------------
    // Automatically enables StrategicLossManager for a pair when all of:
    //   1. inventory_ratio > circuit_breaker_hard_limit_ratio (one-sided)
    //   2. DriftAnalyzer recommends ManualRebalance or PullOverweight
    //   3. position_age > aging_start_blocks * circuit_breaker_age_multiplier
    // The loss is capped at circuit_breaker_max_loss_bps.
    bool     circuit_breaker_enabled{false};         ///< Master switch (opt-in).
    double   circuit_breaker_hard_limit_ratio{0.80}; ///< Inventory ratio trigger (0,1].
    double   circuit_breaker_age_multiplier{2.0};    ///< age >= aging_start * this.
    double   circuit_breaker_max_loss_bps{100.0};    ///< Max loss cap per rebalance [0,500].
};

// ---------------------------------------------------------------------------
// Yang-Zhang hybrid volatility estimator settings.
//
// lookback_blocks -- rolling window length in blocks (~52 s each).
// yz_alpha        -- blending weight for the YZ estimator (0, 1).
// ---------------------------------------------------------------------------
struct VolatilityConfig {
    uint32_t lookback_blocks{200};
    double   yz_alpha{0.34};

    /// [T5-CR6] Number of blocks to aggregate into a single OHLC candle
    /// before feeding the Yang-Zhang estimator.  With >90% of blocks
    /// producing degenerate (O=H=L=C) candles, aggregating N blocks into
    /// one proper candle dramatically improves the Rogers-Satchell component.
    /// Default 10 blocks (~8.7 min).  1 = no aggregation (legacy).
    uint32_t candle_aggregation_blocks{10};
};

// ---------------------------------------------------------------------------
// Observability: Prometheus metrics exporter and Telegram alert bot.
//
// telegram_bot_token and telegram_chat_id are SECRET and must not be logged.
// ---------------------------------------------------------------------------
struct MonitoringConfig {
    uint16_t    prometheus_port{9090};
    std::string telegram_bot_token;   // SECRET -- never log.
    std::string telegram_chat_id;     // SECRET -- never log.
};

// ---------------------------------------------------------------------------
// Persistent storage path (SQLite in Phase 1, PostgreSQL URI later).
// ---------------------------------------------------------------------------
struct DatabaseConfig {
    std::string path{"data/xop_trader.db"};
};

// ---------------------------------------------------------------------------
// Depeg detector configuration (applies to all stablecoin pairs globally).
// Individual thresholds are set per-pair in PairConfig.
// ---------------------------------------------------------------------------
struct DepegConfig {
    bool   enabled{true};                 // Master switch for depeg detection.
    double default_warn_pct{2.0};         // Default warn threshold (%).
    double default_bail_pct{10.0};        // Default bail threshold (%).
    uint32_t default_sustained_blocks{30};// Default sustained-blocks window.
    bool   auto_disable_pair{true};       // Automatically disable pair on bail.
    bool   alert_on_warn{true};           // Send Telegram alert on warning.
    bool   alert_on_bail{true};           // Send Telegram alert on bail.
};

// ---------------------------------------------------------------------------
// ArbitrageSettings -- YAML-configurable parameters for arbitrage detection.
//
// Maps 1:1 to the `arbitrage:` section of config.yaml.  These values are
// copied into the ArbitrageConfig struct (strategy/arbitrage.hpp) at engine
// construction time.  Keeping the YAML parsing separate from the strategy
// struct avoids a circular dependency between config.hpp and arbitrage.hpp.
// ---------------------------------------------------------------------------
struct ArbitrageSettings {
    bool     enabled{true};                 // Master switch for arb scanning.

    // -- Triangular arbitrage ------------------------------------------------
    double   triangular_min_profit_bps{30.0};
    double   triangular_slippage_bps{10.0};
    double   triangular_per_leg_fee_bps{5.0};
    uint32_t triangular_max_legs{3};

    // -- CEX-DEX arbitrage ---------------------------------------------------
    double   cex_dex_min_edge_bps{50.0};
    double   cex_dex_max_edge_bps{500.0};
    double   cex_fee_bps{10.0};
    double   bridge_fee_bps{0.0};
    double   cex_dex_confidence_cap{0.25};   // Hard cap on CEX-DEX confidence.
                                             //   CoinGecko data is aggregated/delayed
                                             //   and vulnerable to manipulation.

    // -- Cross-DEX arbitrage -------------------------------------------------
    double   cross_dex_min_edge_bps{15.0};
    double   tibetswap_fee_bps{70.0};
    double   dexie_fee_bps{0.0};

    // -- Cross-Bridge arbitrage ----------------------------------------------
    double   cross_bridge_min_edge_bps{20.0};
    double   bridge_cost_bps{15.0};

    // -- Crossed-book arbitrage (intra-DEX, Dexie has no matching engine) ----
    bool     crossed_book_enabled{true};
    double   crossed_book_min_edge_bps{10.0};
    double   crossed_book_max_take_xch{5.0};

    /// When true, Step 9c will cancel the least competitive pending offer
    /// to free a locked coin before executing a crossed-book take, if no
    /// spendable coins are available.  Default true.
    bool     cancel_worst_to_free{true};

    // -- Midpoint recycling (Step 9d) --------------------------------------
    bool     midpoint_recycling_enabled{false};
    std::vector<std::string> midpoint_recycling_pairs;
    // Actionable slack above the derived minimum discount floor.
    double   midpoint_recycling_band_bps{20.0};
    double   midpoint_recycling_max_take_xch{0.25};
    double   midpoint_recycling_min_take_xch{0.10};
    uint32_t midpoint_recycling_cooldown_blocks{4};
    uint32_t midpoint_recycling_max_takes_per_block{1};
    double   midpoint_recycling_daily_take_xch_cap{2.0};
    uint32_t midpoint_recycling_epoch_blocks{4608};
    double   midpoint_recycling_min_expected_edge_bps{5.0};
    double   midpoint_recycling_fee_buffer_bps{2.0};
    double   midpoint_recycling_toxicity_buffer_bps{6.0};
    double   midpoint_recycling_slippage_buffer_bps{2.0};
    double   midpoint_recycling_inventory_ratio_cap{0.60};
    bool     midpoint_recycling_require_cex_ref{true};
    uint32_t midpoint_recycling_max_cex_age_blocks{10};
    double   midpoint_recycling_vpin_max{0.70};

    /// Synthetic half-spread used when building a conservative CEX bid/ask
    /// around a single CoinGecko mid-price reference.
    double   cex_reference_half_spread_bps{10.0};

    // -- Cross-stablecoin arbitrage (XCH/BYC vs XCH/wUSDC.b) ----------------
    //
    // Execution is gated by a STATE MACHINE over observed edge history, not
    // by a single point-in-time reading.  Spreads here are wildly volatile
    // (XCH/BYC has ranged 0-1247 bps, XCH/wUSDC.b 7-615 bps), so one sample
    // cannot tell a genuine opportunity from a stale quote -- and a stale
    // quote is the common case: on 2026-07-30 the scanner's chosen offer came
    // back status=3 (already gone) when it tried to take it.
    //
    // An edge that PERSISTS across observations is far more likely to be
    // executable.  The monitor therefore runs continuously and records every
    // observation to arb_edge_log, arming only after sustained evidence and
    // disarming on a lower threshold so it cannot flap at the boundary.
    bool     cross_stable_arb_enabled{true};   ///< Run the monitor at all.
    double   cross_stable_min_edge_bps{15.0};  ///< Legacy floor; still applied.
    double   cross_stable_max_take_xch{5.0};   ///< Candidate size filter (see below).

    /// Net edge (bps) that must be sustained to ARM the leg pair.
    double   cross_stable_arm_edge_bps{50.0};
    /// Net edge (bps) below which it DISARMS.  Must be < arm to give
    /// hysteresis; between the two the current state is held.
    double   cross_stable_disarm_edge_bps{20.0};
    /// Consecutive observations above the arm threshold before arming.
    uint32_t cross_stable_arm_observations{3};

    /// Master switch for ACTUALLY TRADING when armed.  Default false: the
    /// monitor measures viability first, and capital is only ever at risk
    /// after that data says the edge is real and repeatable.
    bool     cross_stable_execute_when_armed{false};

    // -- Peg-crossing offer taker (stablecoin pair direct arb) ---------------
    // Takes competing offers that cross the $1 peg on stablecoin pairs
    // when the depeg detector reports Normal (peg is trusted).
    bool     peg_arb_enabled{true};
    double   peg_arb_min_edge_bps{5.0};     // min deviation from peg to take
    double   peg_arb_max_take_units{50.0};   // max base-asset units per take
    double   peg_arb_max_inventory_ratio{0.70}; // max base ratio before suppressing buys

    // -- Drift corrector (Step 9f: active asset rebalancing taker) -----------
    // Scans DEX for competitive offers that, if taken, move the portfolio
    // back toward the asset_target_allocations.  Triggered when an asset's
    // share is outside target +/- trigger_factor*tolerance; stops at
    // target +/- exit_factor*tolerance (hysteresis).
    bool     drift_corrector_enabled{false};
    double   drift_corrector_trigger_factor{2.0};
    double   drift_corrector_exit_factor{1.0};
    double   drift_corrector_max_take_units{10.0};   // max base units per take
    double   drift_corrector_max_premium_bps{50.0};  // max deviation from mid
    uint32_t drift_corrector_cooldown_blocks{3};
    uint32_t drift_corrector_max_trades_per_day{10};

    // -- General parameters --------------------------------------------------
    double   max_position_size{100.0};
    double   default_confidence{0.75};
    double   min_confidence_threshold{0.40};
    uint32_t default_urgency_blocks{5};
};

// ---------------------------------------------------------------------------
// CoinGecko external price reference -- free-tier API configuration.
//
// Provides CEX-grade mid-prices for assets that have CoinGecko listings.
// The free tier allows ~10-30 calls/min with no API key.  An optional
// api_key field supports the "Demo" plan (30 calls/min guaranteed).
//
// Asset mapping:
//   XCH          -> coingecko id "chia"
//   wmilliETH.b  -> coingecko id "ethereum" (price / 1000)
//   wmilliETH    -> coingecko id "ethereum" (price / 1000)
//   wUSDC.b      -> coingecko id "usd-coin" (~1.0)
//   BYC          -> no CoinGecko listing (DEX-only)
// ---------------------------------------------------------------------------
struct CoinGeckoConfig {
    bool        enabled{false};              // Master switch.

    /// Base URL for the CoinGecko API (no trailing slash).
    std::string base_url{"https://api.coingecko.com/api/v3"};

    /// CoinGecko coin IDs to fetch (e.g. "chia", "ethereum", "usd-coin").
    std::vector<std::string> coin_ids;

    /// [PARANCHOR 2026-08-30] Fiat denominations the fetch requests:
    /// always "usd", plus the lowercase peg currency of every declared
    /// non-USD peg.  DERIVED at load from pegged_assets (see
    /// rpc::vs_currencies_for), never operator-set: declaring a EUR peg
    /// IS the request for a EURUSD rate.
    std::vector<std::string> vs_currencies{"usd"};

    /// How often to poll CoinGecko (milliseconds).  Free tier: 30-60 s.
    uint32_t    polling_interval_ms{30'000};

    /// HTTP request timeout.
    uint32_t    request_timeout_ms{15'000};

    /// TCP + TLS connect timeout.
    uint32_t    connect_timeout_ms{10'000};

    /// Maximum retries on 429 / 5xx.
    uint32_t    max_retries{3};

    /// Base delay between retries (exponential backoff).
    uint32_t    retry_base_delay_ms{1'000};

    /// Rate limiter: max requests per window.
    uint32_t    rate_limit_max_requests{10};

    /// Rate limiter: sliding window width (milliseconds).
    uint32_t    rate_limit_window_ms{60'000};

    /// Number of threads in the CURL worker pool.
    uint32_t    curl_thread_pool_size{2};

    /// Optional API key (CoinGecko Demo plan).  Empty = free tier.
    std::string api_key;

    /// User-Agent header.
    std::string user_agent{"XOPTrader-CoinGecko/1.0"};

    /// [LIVECFG] Lets a config reload tell whether the client must be rebuilt.
    bool operator==(const CoinGeckoConfig&) const = default;
};

// ---------------------------------------------------------------------------
// TibetSwap AMM client configuration (`tibetswap:` section).
//
// TibetSwap is the on-chain constant-product AMM on Chia.  Its pool reserves
// give an independent, arbitrage-anchored marginal price for every pair with
// an XCH leg -- the reference that feeds ArbitrageDetector::scan_cross_dex()
// and MarketDataFeed::ingest_amm_mid().
//
// Every field has a working default: the section may be omitted entirely from
// config.yaml and the client still runs against the public API.
// ---------------------------------------------------------------------------
struct TibetSwapConfig {
    /// Master switch.  Enabled by default -- the API is public, unauthenticated
    /// and cheap, and without it the AMM leg is dead code.
    bool        enabled{true};

    /// Base URL for the TibetSwap v2 API (no trailing slash).
    std::string base_url{"https://api.v2.tibetswap.io"};

    /// How often to poll pool reserves (milliseconds).  Default 60 s, roughly
    /// one Chia block (~52 s); reserves only move when a swap lands on chain.
    uint32_t    polling_interval_ms{60'000};

    /// HTTP request timeout.
    uint32_t    request_timeout_ms{15'000};

    /// TCP + TLS connect timeout.
    uint32_t    connect_timeout_ms{10'000};

    /// Maximum retries on 429 / 5xx.
    uint32_t    max_retries{3};

    /// Base delay between retries (exponential backoff).
    uint32_t    retry_base_delay_ms{1'000};

    /// Rate limiter: max requests per window.
    uint32_t    rate_limit_max_requests{30};

    /// Rate limiter: sliding window width (milliseconds).
    uint32_t    rate_limit_window_ms{60'000};

    /// Number of threads in the CURL worker pool.
    uint32_t    curl_thread_pool_size{2};

    /// Page size for GET /pairs (the pool directory; ~370 pools today).
    uint32_t    page_limit{500};

    /// Hard cap on directory size, guarding against a runaway paging loop.
    uint32_t    max_pools{5'000};

    /// How long the asset_id -> pair_id directory stays valid before it is
    /// re-fetched (milliseconds).  The mapping is effectively static, so an
    /// hour is generous; a request for an unknown asset forces an early
    /// refresh regardless.
    uint32_t    directory_refresh_ms{3'600'000};

    /// User-Agent header.
    std::string user_agent{"XOPTrader-TibetSwap/1.0"};

    /// [LIVECFG] Lets a config reload tell whether the client must be rebuilt.
    bool operator==(const TibetSwapConfig&) const = default;
};

// ---------------------------------------------------------------------------
// Fee budget tracking and dynamic fee selection.
//
// Controls two behaviours:
//   1. Fee-vs-gain gating: skip posting an offer when the blockchain fee
//      exceeds a configurable fraction of the expected gain from the trade.
//   2. Adaptive fee selection: track observed on-chain fees and try to pay
//      the minimum fee that achieves timely inclusion.
//
// When disabled (enabled == false), the static offer_fee_mojos from
// StrategyConfig is used in all fee sites (backward-compatible).
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Inventory aging configuration (T4-09).
//
// Controls gradual relaxation of the no-loss constraint for positions that
// have been held for an extended period.  The rationale is that capital
// locked in a permanently-underwater position has an opportunity cost;
// accepting a small controlled loss to free it up can be net-positive.
//
// The effective margin discount grows linearly from 0 at aging_start_blocks
// to max_loss_relax_bps at the maximum aging horizon:
//   discount_bps = min(max_loss_relax_bps,
//                      (age - aging_start_blocks) * relax_rate_bps_per_block)
//   effective_margin = min_profit_margin_bps - discount_bps
//
// The effective margin is never allowed to go below -max_loss_relax_bps
// (i.e. the bot will never accept a loss larger than the configured cap).
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// AccountingConfig -- double-entry ledger and its reconciliation control.
//
// The control ties the ledger's implied per-asset balance to the wallet's
// CONFIRMED balance.  Thresholds are flow-based rather than a flat
// percentage, because the CAT wallets are tiny (a single heartbeat of fills
// can move 20-75% of the wUSDC.b balance) while 1% of the XCH wallet would
// swallow an entire missed 1-XCH fill.
//
// Tolerance for asset a:
//     live_offer_exposure(a)              -- only live offers can settle
//   + fee_slack (XCH only)                -- observed dust is 5,000-mojo steps
//   + max(floor_a, pct * confirmed_a)
// ---------------------------------------------------------------------------

struct AccountingConfig {
    /// Master switch for ledger posting and the invariant check.
    bool     ledger_enabled{true};

    /// Divergence beyond the ALERT tolerance, sustained for
    /// `alert_observations` consecutive same-sign checks, raises an alert.
    double   alert_pct{0.005};              ///< 0.5% of confirmed balance.
    uint32_t alert_observations{2};

    /// Divergence beyond the PAUSE tolerance for `pause_observations`
    /// consecutive same-sign checks pauses quoting.
    double   pause_pct{0.02};               ///< 2% of confirmed balance.
    uint32_t pause_observations{3};

    /// OFF by default.  Several real balance movements have no ledger event
    /// yet (taker fills from the arbitrage/drift steps, external deposits and
    /// withdrawals), so auto-pausing would halt trading on legitimate
    /// activity.  Turn this on only once the ledger runs clean.
    bool     pause_enabled{false};

    /// Absolute noise floors, in mojos.  XCH: 0.001 XCH covers fee dust.
    /// CAT: 100 mojos = 0.1 unit, 100x the 1-mojo per-leg rounding error.
    std::int64_t floor_xch_mojos{1'000'000'000LL};
    std::int64_t floor_cat_mojos{100LL};

    /// Extra XCH slack for accumulated per-offer fee dust between checks.
    /// Observed worst case was 55,000 mojos per heartbeat; 200,000 covers
    /// ~40 offer events.
    std::int64_t fee_slack_mojos{200'000LL};

    /// Skip the check when the balance snapshot is older than this many
    /// blocks (the wallet reader is skipped in several engine modes).
    uint32_t max_balance_age_blocks{10};

    /// Observations retained per asset for breach scoring.  Breaches are
    /// counted over this window rather than required to be strictly
    /// consecutive: the tolerance includes live offer exposure, which swings
    /// by two orders of magnitude between heartbeats as the book is
    /// re-quoted, so a real constant divergence would otherwise keep having
    /// its consecutive counter reset and might never escalate.
    uint32_t observation_window{6};

    /// On sustained divergence, post an `adjust` leg that brings the ledger
    /// back in line and RECORDS the unexplained amount as a discrete entry.
    ///
    /// Without this the ledger drifts monotonically -- the known-unrecorded
    /// flows (taker fills, DBX rewards, external transfers) are all
    /// one-directional -- so the first breach becomes permanent and the only
    /// remaining operator action is to switch the control off.  With it, each
    /// unexplained movement becomes a queryable adjusting entry, which is
    /// both proper accounting treatment and the measurement wanted:
    ///   SELECT SUM(delta_mojos) FROM ledger_entries WHERE event_type='adjust'
    bool     auto_adjust_enabled{true};

    // -- Dexie reward income ingestion ([REWARD-INCOME 2026-08-01]) --------
    //
    // Every offer submission passes claim_rewards=true, so dexie pays DBX
    // liquidity incentives -- previously booked NOWHERE, surfacing as
    // wallet-vs-books divergence that the invariant's adjusting entries
    // absorbed (income reclassified as "unexplained discrepancy").  With
    // this on, the engine scans the reward asset's wallet each heartbeat
    // for dexie's daily payout bursts (many small plain incoming
    // transactions in one block; measured 1-219 mojos per coin vs
    // >= 100,589 mojos for the smallest trading flow), books each as a
    // 'reward' ledger entry at CoinGecko fair value, folds the quantity
    // into the cost basis at that FMV, and accumulates the USD as reward
    // income SEPARATE from trading P&L.  Detection evidence and treatment:
    // accounting/reward_ingest.hpp.
    bool     reward_ingest_enabled{true};

    /// Asset the rewards arrive in: DBX (dexie bucks), mainnet CAT id.
    /// Matches the rewardRate asset of every program on /v1/incentives.
    std::string reward_asset_id{
        "db1a9020d48d9d4ad22631b66ab4b9ebd3637ef7758ad38881348c5d24c38f20"};

    /// Per-coin ceiling (mojos) separating reward coins from trading
    /// flows.  Measured reward coins: 1-219 mojos (41 daily bursts,
    /// 2026-06-11..07-31); [REWARD-CATCHUP 2026-11-24] up to 4,395 mojos
    /// in the 2026-11 bursts, when the old 2,000 ceiling dropped every
    /// larger coin.  Smallest trading flow: 1 XCH of DBX, ~77,000 mojos at
    /// 2026-11 prices.  20,000 (20 DBX) gives ~4.5x headroom over the
    /// largest reward coin while staying ~4x below the smallest trade.
    std::int64_t reward_max_mojos_per_coin{20'000LL};

    // -- Warp bridge flow ingestion ([S19 2026-08-23]) ---------------------
    //
    // Completed warp.green bridge jobs (the GUI's data/warp_jobs.db) book
    // as first-class bridge_deposit / bridge_withdrawal ledger events
    // BEFORE the divergence control runs, so external capital is explained
    // flow rather than a blind adjusting entry.  GIPS treatment: the USD
    // accumulates as NET DEPOSITS outside trading P&L.  Booking an
    // in-process flow re-anchors the drawdown peak from the next equity
    // valuation (restart semantics; in-place peak adjustment was retired
    // -- see bridge_ingest.hpp).  Detection and valuation:
    // accounting/bridge_ingest.hpp.
    bool bridge_ingest_enabled{true};

    /// The GUI-owned warp jobs database, opened READ-ONLY each heartbeat.
    /// A relative path anchors at the config file's directory, where the
    /// GUI anchors warp.jobs_db, so both processes open the same file.  A
    /// missing file is a clean no-op while warp is disabled; with warp
    /// enabled it reads as unreadable (the guard fails closed) and is
    /// warned about, since a job may be in flight in a file the engine
    /// cannot see ([review]).
    std::string bridge_jobs_db_path{"data/warp_jobs.db"};

    /// warp.enabled, as the GUI reads it: whether warp jobs may exist.
    bool warp_enabled{false};

    /// [review] The file the GUI actually writes its warp jobs to
    /// (warp.jobs_db, anchored like bridge_jobs_db_path; the GUI's own
    /// default when the key is absent), for the stuck-transaction guard:
    /// bridge_jobs_db_path may be overridden for the bridge accounting, and
    /// the guard must never read a database no send reservation is written
    /// to.
    std::string warp_jobs_db_path{"data/warp_jobs.db"};

    /// Asset the bridge mints/burns on the Chia side: wUSDC.b mainnet CAT
    /// id.  Valued at exactly $1.00 -- the numeraire doctrine of the peg
    /// monitor above (the peg is MONITORED, not priced in).
    std::string bridge_asset_id{
        "fa4a180ac326e67ea289b869e3448256f6af05721f7cf934cb9901baa6b7a99d"};

    /// [WARP-MILLIETH 2026-10-24] Further assets the warp bridge moves that
    /// are NOT the $1 numeraire: wmilliETH.b by default (unwrapped into
    /// ETH for Base gas, wrapped back from excess ETH).  Their completed
    /// jobs book as bridge_deposit / bridge_withdrawal like the bridge
    /// asset's, but valued at the engine's own USD mark (live, else the
    /// price equity is carrying it at; a flow with neither waits), and
    /// they reach inventory per flow rather than through the bridge
    /// asset's single-writer reconcile, since fills keep trading them.
    /// Lowercase 64-hex ids; an id no enabled pair trades is dropped at
    /// load (it would have no ledger opening).  [] disables.
    std::vector<std::string> bridge_secondary_asset_ids{
        "f322a205c034fe28681829fa5a2e483ac421f0952eb1292945c8db06e0a471a6"};
    /// Whether the list above came from the file.  Only an explicit entry
    /// warns when it is dropped for want of an enabled pair; the default
    /// drops silently on configs that never trade wmilliETH.b.
    bool bridge_secondary_asset_ids_explicit{false};

    /// [OPTIONS-CAPITAL 2026-11-23] Book what moves between the trading funds
    /// and the options sub-account -- the options book's top-ups, and the
    /// sub-account's coins when `engine_fence: auto` takes the fence down or
    /// up -- as options_withdrawal / options_deposit ledger events before
    /// the divergence control runs, valued into Net Deposits like a bridge
    /// flow (accounting/options_transfer.hpp).  Only with a fenced options
    /// book (options.wallet.engine_fence on a shared wallet); the top-ups
    /// are read from options.database_path.
    bool options_transfer_ingest_enabled{true};

    // -- Stablecoin peg monitor (2026-07-30) -------------------------------
    //
    // Accounting values wUSDC.b / wUSDC / USDS at exactly $1.00 -- they are
    // the numeraire, and feeding a live rate into a PERSISTED cost basis
    // recreates the bug class removed in v0.8.0 (a hardcoded 2.70 XCH rate
    // baked into stored basis).  The exposure to an actual depeg is real
    // though, so it is MONITORED instead of being priced in.
    //
    // Note this is not covered by the existing `depeg:` detector, which
    // compares a pair's own mid against a config constant and is registered
    // only for BYC/wUSDC.b -- it can never see wUSDC.b itself move, because
    // wUSDC.b is that pair's quote unit.
    bool     peg_monitor_enabled{true};

    /// CoinGecko `usd-coin` vs $1.00.  Catches a NATIVE USDC depeg.  Clean,
    /// low-noise signal, so a tight threshold is appropriate.
    double   peg_external_warn_pct{1.0};

    /// Implied wUSDC.b value from cex_mid / dex_mid on XCH/wUSDC.b.  Catches
    /// a BRIDGE depeg, which the CoinGecko feed cannot see (native USDC can
    /// hold $1.00 while the wrapper breaks).
    ///
    /// Threshold must clear the structural DEX-vs-CEX basis on this venue.
    /// The engine's existing arbitrage signal is algebraically the same
    /// quantity; across 217 logged samples it ran p50 78 bps, p90 118 bps,
    /// max 218 bps.  3% sits above that observed noise floor.
    double   peg_implied_warn_pct{3.0};

    /// Consecutive breaching observations before alerting.  DEX-vs-CEX basis
    /// spikes are transient; a real depeg persists.
    uint32_t peg_observations{4};
};

struct InventoryAgingConfig {
    bool     enabled{false};                   // Master switch.

    /// Number of blocks an underwater position must age before relaxation
    /// begins.  Default 1000 blocks (~14.4 hours at 52 s/block).
    uint32_t aging_start_blocks{1000};

    /// Maximum allowed loss (in basis points) for aged positions.
    /// Default 50 bps (0.50%).  The effective margin will never go below
    /// -max_loss_relax_bps.
    double   max_loss_relax_bps{50.0};

    /// Rate at which the no-loss floor relaxes, in bps per block, once
    /// the position age exceeds aging_start_blocks.
    /// Default 0.05 bps/block => 50 bps max loss reached after ~1000 extra
    /// blocks (~14.4 hours after aging begins).
    double   relax_rate_bps_per_block{0.05};
};

struct FeeConfig {
    bool     enabled{false};                    // Master switch.

    /// Maximum total blockchain fees the bot may spend in a rolling 24 h
    /// window.  Default 10 000 000 000 mojos (0.01 XCH/day).
    std::uint64_t daily_budget_mojos{10'000'000'000ULL};

    /// Maximum acceptable ratio of fee-to-expected-gain per offer tier.
    /// If fee / expected_gain > this value, the tier is skipped.
    /// Default 0.30 (30%).  0.0 disables fee-vs-gain gating.
    double   fee_to_gain_max_ratio{0.30};

    /// Multiplier applied to the fee in the fee-vs-gain ratio check to
    /// account for the round-trip cost of posting + cancelling an offer.
    /// A value of 2.0 means the gate checks (2×fee)/gain, reflecting that
    /// every offer that doesn't fill will also incur a cancellation fee.
    /// With adaptive fees the cancel may cost more than the post, so
    /// values > 2.0 provide additional margin.  Default 2.0.
    double   cancel_cost_multiplier{2.0};

    /// Absolute fee floor (mojos).  The tracker will never recommend a fee
    /// below this value.  Default 5 000 000 (0.000005 XCH).
    std::uint64_t min_fee_mojos{5'000'000ULL};

    /// Absolute fee ceiling (mojos).  The tracker will never recommend a
    /// fee above this value.  Default 100 000 000 (0.0001 XCH).
    std::uint64_t max_fee_mojos{100'000'000ULL};

    /// When true, query the full node's get_fee_estimate RPC to adapt the
    /// fee dynamically based on mempool congestion.
    bool     adaptive_enabled{true};

    /// Rolling window (in blocks) over which cumulative fees are tracked
    /// for daily budget enforcement.  Default 1662 ≈ 24 h at 52 s/block.
    uint32_t fee_window_blocks{1662};

    /// Target inclusion time (seconds) passed to the full node's
    /// get_fee_estimate RPC.  Lower values request higher fees for faster
    /// inclusion; higher values allow the node to return cheaper estimates.
    /// Market-making offers are long-lived (offer_ttl_blocks ~60), so
    /// urgency is low.  Default 300 s (5 min).
    uint32_t fee_estimate_target_seconds{300};

    // -- [S67 2026-09-20] Cost-aware estimate and the fee controller --------
    //
    // Both ship OFF.  With both off every fee is byte-identical to v0.10.24.
    // Design, evidence and every rule: strategy/fee_controller.hpp.  EVERY
    // block count below is a PEAK height (4,608 per day, 18.75 s each).

    /// Ask get_fee_estimate for a RATE (explicit `cost`) and scale it by the
    /// action's own CLVM cost, instead of asking about a plain XCH send
    /// (9.4M cost) and paying that for a 42M-cost CAT cancel.  Gated on its
    /// own because it changes fees paid with the controller off (about 4.5x
    /// for a CAT cancel).  Implied by controller_enabled.
    bool     cost_aware_estimate{false};

    /// Master switch for the closed-loop controller.
    bool     controller_enabled{false};

    /// Setpoint: our spends should confirm within this many peak heights.
    uint32_t controller_target_delay_blocks{8};

    /// Gains in log2 fee units per target delay of lateness.
    double   controller_kp{1.0};
    double   controller_ki{0.5};
    double   controller_kd{0.5};

    /// Cap on one observation's lateness, and what a hard signal reports.
    double   controller_max_error{2.0};

    /// Cap on one observation's raise, log2 units (1.0 = x2).
    double   controller_max_step_up{1.0};

    /// A too-low spend stops counting once the level is this far (log2) above
    /// the level it was submitted at.
    double   controller_min_raise{1.0};

    /// Observations consumed before the level may move.
    uint32_t controller_warmup_observations{3};

    /// Probe-down: step size, run of on-target confirmations before a probe,
    /// confirmations that make a probe good, bump above last-good when one
    /// fails, and the cap on the doubled interval.
    double   controller_probe_fraction{0.15};
    uint32_t controller_probe_after_confirmations{8};
    uint32_t controller_probe_confirmations{3};
    double   controller_probe_fail_bump{0.10};
    uint32_t controller_probe_backoff_cap{256};

    /// Multiplier on the node's estimate and admission floor.
    double   controller_ff_margin{1.10};

    /// A node reading older than this many peak heights is dropped.
    uint32_t controller_ff_max_age_blocks{32};

    /// Budget held back from offer-attached fees: this many CAT cancels at the
    /// current fee, capped at half of daily_budget_mojos.
    ///
    /// [review #163 r8] It makes the squeeze on attached fees START while that
    /// much of the window is still unspent; it is NOT a guarantee that the
    /// resting book can still be cancelled, and this comment used to say it
    /// was.  fees.min_fee_mojos overrides the reserve unconditionally, nothing
    /// refuses to post on budget grounds with the controller on, and Step 8
    /// books a fee for every offer POSTED, so attached fees can still drive the
    /// window past the budget.  Cancels are funded because apply_budget's
    /// PRIORITY branch never looks at the reserve at all -- they are paid in
    /// full and the overrun reported.  See strategy::fee::apply_budget.
    uint32_t controller_budget_reserve_cancels{25};

    /// CLVM cost per action class, measured on this wallet 2026-09-20; see
    /// strategy::fee::ClassCosts for the numbers and how they were taken.
    std::uint64_t controller_cost_offer_attached{21'000'000ULL};
    std::uint64_t controller_cost_cancel_xch{8'400'000ULL};
    std::uint64_t controller_cost_cancel_cat{42'300'000ULL};
    std::uint64_t controller_cost_take{125'000'000ULL};
};

// ---------------------------------------------------------------------------
// Market data aggregation configuration (T4-05).
//
// Exposes VPIN, OFI, whale detection, and competitor detection parameters
// that were previously only code-configurable.  All fields have sensible
// defaults matching MarketDataConfig in execution/market_data.hpp.
// ---------------------------------------------------------------------------
struct MarketDataSettings {
    // -- Whale detection ---------------------------------------------------
    /// Minimum trade size (mojos) to classify as a whale trade.
    /// Default: 50 XCH = 50e12 mojos.
    std::int64_t whale_trade_threshold{50LL * 1'000'000'000'000LL};

    /// Fraction of rolling 24h volume that triggers whale classification.
    double whale_volume_fraction{0.05};

    /// Blocks over which whale events are counted.
    uint32_t whale_window_blocks{10};

    /// Maximum spread multiplier during whale activity.
    double whale_max_spread_multiplier{3.0};

    // -- VPIN (flow toxicity) -----------------------------------------------
    /// Volume per VPIN bucket (base-asset units, e.g. XCH).
    double vpin_bucket_size{10.0};

    /// Number of completed buckets in the rolling VPIN window.
    uint32_t vpin_window_buckets{50};

    // -- OFI (order flow imbalance) ----------------------------------------
    /// Number of order-book snapshots for OFI computation.
    uint32_t ofi_window_size{20};

    // -- Competitor detection -----------------------------------------------
    /// Enable competitor tracking from order book data.
    bool enable_competitor_tracking{true};

    /// Minimum offer size (mojos) to consider as competitor.
    std::int64_t min_competitor_offer_size{1'000'000'000'000LL};

    /// Spread threshold (bps) that triggers a competitor alert.
    double competitor_alert_threshold_bps{50.0};

    // -- Asymmetric spread --------------------------------------------------
    /// Skew factor controlling whale-side asymmetry (0.0–1.0).
    double asymmetric_skew_factor{0.5};

    // -- CEX freshness ------------------------------------------------------
    /// Seconds before CEX data weight decays to zero.
    double cex_freshness_threshold_sec{120.0};

    /// Max age (seconds) of an unchanged dexie last-trade print before it is
    /// refused as a mid reference.  <= 0 disables the gate.  The print is the
    /// only blend leg that is history rather than a live quote, and it enters
    /// at full DEX weight, so an unaged fallback anchors the mid to whenever
    /// the pair last traded.
    double dex_last_trade_max_age_sec{1800.0};

    // -- Order-book-derived mid-price (Stoikov micro-price) ----------------
    //
    // [2026-09-02] Touch prices weighted by opposite-side top-N depth, NOT a
    // VWAP micro-price.  The VWAP form was the defect; see
    // xop/execution/orderbook_mid.hpp.

    /// When true, the aggregator prefers the order-book Stoikov micro-price
    /// from competing offers over the simple Dexie BBO midpoint.
    bool orderbook_mid_enabled{true};

    /// Number of order book levels per side over which each side's
    /// cumulative DEPTH is summed for the micro-price weighting.
    /// Default: 5.
    uint32_t orderbook_mid_depth{5};

    // -- [S20 2026-08-24] Published-mid plausibility gate --------------------
    // One junk print on BYC/wUSDC.b (187.461980 vs a ~1.0 peg) valued the
    // whole BYC position at $187/unit, seeded a $15,180 phantom drawdown
    // peak on a fresh process within 40 minutes, and latched the breaker.
    // The gate compares every candidate mid against an independent anchor
    // (CEX > triangulated implied cross > AMM > fair value > peg) and
    // refuses to publish on a breach; the pair goes no-mid, which every
    // consumer already treats as "do not quote, do not value".

    /// Master switch for the anchor gate and the anchored offer filter.
    bool mid_gate_enabled{true};

    /// Multiplicative anchor band: candidate/anchor confined to
    /// [1/ratio, ratio].  Wide by design -- refuse 187x absurdity, pass
    /// real repricing.  <= 1.0 disables the anchor test.
    double mid_anchor_band_ratio{3.0};

    /// Book-confirmation escape: a fresh two-sided dust-filtered book with
    /// spread in (0, this] bps overrides a band breach ("the whole market
    /// repriced" evidence that a lone absurd offer cannot produce).
    double mid_gate_book_confirm_max_spread_bps{5000.0};

    /// Anchorless fallback: max fractional mid move vs the last accepted
    /// mid in one heartbeat (~52 s).  <= 0 disables.
    double mid_gate_max_step_frac{0.5};

    /// [SIDEQUALITY 2026-09-01] Multiplicative band for the PER-SIDE
    /// anchor-agreement test.  A side whose best dust-filtered price sits
    /// outside [1/ratio, ratio] of the independent anchor stops being used
    /// as a reference; its offers stay in the book.  Keep at or below
    /// mid_anchor_band_ratio -- config load warns otherwise, because a
    /// side wider than the gate's own band could remain trusted while the
    /// mid it implies is refused.  <= 1.0 disables.
    ///
    /// [review round 9] DISABLING THIS IS COUPLED TO
    /// book_side_agree_max_spread_bps -- READ BOTH BEFORE CHANGING EITHER.
    /// With the band off, nothing can disqualify a side, so the ONLY
    /// remaining screen on whether a book's mid may MARK EQUITY is the
    /// coherence test below.  That test has two stand-downs of its own: it is
    /// switched off at 0, and it cannot measure a CROSSED book at all
    /// (crossed books are normal on Dexie).  In either state, turning this
    /// band off would leave a two-sided book with no screen whatsoever.
    ///
    /// The bot refuses that combination rather than trusting it: valuation
    /// grade is WITHHELD when the band is off AND the coherence test cannot
    /// bite, so the pair falls to the S20 carry and then to a DEGRADED cycle.
    /// Fail-closed, and visible.  If you disable this band, keep
    /// book_side_agree_max_spread_bps positive or expect crossed cycles to go
    /// ungraded.
    double book_side_anchor_band_ratio{3.0};

    /// Two-sides-agree bypass: a two-sided book whose own spread is at
    /// most this wide is trusted WHOLE, however far it sits from the
    /// anchor.  It is the same "the whole market repriced" evidence
    /// mid_gate::book_confirms() accepts.
    ///
    /// LOWERING this takes effect.  RAISING it above
    /// mid_gate_book_confirm_max_spread_bps has NO effect: the value
    /// actually used is min(this, mid_gate_book_confirm_max_spread_bps),
    /// derived in bookside::effective_agree_max_spread_bps.  0 disables
    /// the bypass outright and BINDS -- 0 on EITHER knob switches it off.
    ///
    /// [review round 6] This was max() and the doc promised the opposite.
    /// A bypass wider than the gate trusts WHOLE a book the gate would
    /// refuse to confirm, which re-enables the poisoned-BBO behaviour the
    /// side classifier exists to stop.  It also meant HARDENING the gate
    /// (lowering mid_gate_book_confirm_max_spread_bps on its own) silently
    /// widened the bypass past it; that edit now tightens both.
    ///
    /// KNOWN COST of the safe direction, stated so nobody "fixes" it back:
    /// setting this BELOW the gate's threshold can disqualify both sides of
    /// a genuinely coherent far-from-anchor book that the gate accepted as
    /// confirmation, and Step 8 then takes its both-sides-disqualified path
    /// -- the bot quotes conservatively through a real market-wide
    /// repricing.  That is fail-closed, and it is the trade this repo makes
    /// on purpose.  If you do not want it, leave this at the default and
    /// tune mid_gate_book_confirm_max_spread_bps instead.
    ///
    /// [review round 7] THE COST IS NOT ONLY A QUOTING COST.  Since the
    /// valuation-grade fix landed, this same scalar also decides whether a
    /// two-sided book's mid may MARK EQUITY: apply_mid_gate requires the
    /// book's own spread to be within the effective value here before
    /// granting mid_valuation_grade.  So lowering this knob can additionally
    /// cost a pair its valuation, which falls to the S20 carry and, past
    /// valuation_carry_ttl_blocks, degrades the cycle and freezes the
    /// max-drawdown peak.  Both effects are fail-closed and both are
    /// intended; budget for the risk-machinery one too, not just the spread.
    ///
    /// 0 remains safe against that: at 0 the coherence requirement stands
    /// down entirely and the per-side band governs valuation alone, so
    /// switching the bypass off can never black out valuation bot-wide.
    ///
    /// [review round 9] "THE PER-SIDE BAND GOVERNS ALONE" IS A PROMISE ABOUT
    /// THE OTHER KNOB, AND IT IS ONLY TRUE WHILE THAT KNOB IS ON.  The
    /// sentence above was written -- correctly -- on the assumption that
    /// book_side_anchor_band_ratio is live.  If the band is ALSO disabled,
    /// nothing governs: every conjunct of the valuation book check stands
    /// down at once and a dislocated or crossed book marks equity off a mid
    /// arbitrarily far from the anchor.  That combination shipped briefly and
    /// graded the 3.24975 XCH/BYC incident mid.
    ///
    /// It is now refused rather than trusted: with the band off, valuation
    /// grade additionally requires that THIS test can still refuse the book
    /// (positive here, and a measurable -- i.e. uncrossed -- spread).  Both
    /// knobs remain individually safe, and the two of them together are
    /// fail-closed rather than fail-open.  Note the same state is reachable
    /// by lowering mid_gate_book_confirm_max_spread_bps to 0, since the
    /// effective value is the min() of the two.
    double book_side_agree_max_spread_bps{5000.0};

    /// [QUIET-BOOK review 2026-11-29] How far (bps) an opted-in pair's QUIET
    /// book (pairs[].valuation_quiet_book) may sit from its independent anchor
    /// and still mark equity. Finite, >= 0; 0 denies every quiet book.
    double valuation_quiet_book_max_anchor_dev_bps{500.0};

    /// Max spread (bps) for a sibling pair's book to serve as a leg of the
    /// triangulated implied cross.
    ///
    /// This is NOT the S17 300 bps test, and copying that number here was
    /// a mistake in the first cut: it sits below the measured spread of
    /// most books this bot trades (XCH/BYC alone was 328 bps during the
    /// 2026-08-24 episode, wmilliETH.b/XCH 558), so the triangulated
    /// anchor could essentially never form.  The two tests answer
    /// different questions.  S17 asks whether a book's midpoint is precise
    /// enough to VALUE inventory, where a 300 bps spread is already a
    /// ~150 bps location error on the number itself.  This asks whether
    /// two legs are jointly good enough to bound a PLAUSIBILITY check
    /// whose band is 3x (20 000 bps) wide.  Implied-cross error is about
    /// half-spread(leg1) + half-spread(leg2), so a 1500 bps cap yields at
    /// most ~1500 bps (15%) of anchor error against a 200% band -- an
    /// order of magnitude of margin, while still excluding books so wide
    /// that their midpoint means nothing.
    double implied_cross_max_leg_spread_bps{1500.0};
};

// ---------------------------------------------------------------------------
// Adverse selection (PIN model) configuration (T4-05).
// ---------------------------------------------------------------------------
struct AdverseSelectionSettings {
    double prior_alpha{2.0};         ///< Adverse fill pseudo-count.
    double prior_beta{8.0};          ///< Non-adverse fill pseudo-count.
    uint32_t observation_blocks{10}; ///< Post-fill observation window.
    double adverse_threshold{0.003}; ///< 30 bps adverse classification.
    uint32_t max_history{500};       ///< Rolling fill window.
    double decay_factor{0.0};        ///< Exponential decay in posterior.
};

// ---------------------------------------------------------------------------
// Dynamic market allocator configuration.
//
// Scores each enabled pair on five dimensions (spread, volume, competition,
// fill-rate, triangular-arb) and computes a target capital allocation
// fraction per pair.  Hysteresis and EMA smoothing prevent oscillation.
// ---------------------------------------------------------------------------
struct MarketAllocatorConfig {
    bool     enabled{false};                // Master switch.
    uint32_t eval_interval_blocks{50};      // Re-score every N blocks (~43 min).
    double   min_alloc_pct{0.10};           // Minimum per-pair (10%).
    double   max_alloc_pct{0.50};           // Maximum per-pair (50%).
    double   hysteresis_bps{50.0};          // Score change threshold to act.
    double   smooth_alpha{0.20};            // EMA smoothing (0,1].

    // Dimension weights (normalised internally).
    double   weight_spread{1.0};
    double   weight_volume{1.0};
    double   weight_competition{1.0};
    double   weight_fill_rate{1.0};
    double   weight_tri_arb{1.0};

    // Triangular arbitrage detection.
    double   tri_arb_fee_bps{15.0};         // Per-leg fee for arb calc.
    double   tri_arb_min_edge_bps{5.0};     // Minimum edge to score > 0.
};

// ---------------------------------------------------------------------------
// XCH Recovery Mode -- automatic XCH acquisition when balance critically low.
//
// When XCH spendable drops below `xch_low_threshold`, the engine enters
// recovery mode:
//   1. Cancels all outstanding offers (freeing locked coins).
//   2. Skips Steps 7-8 (no new market-making offers posted).
//   3. Monitors Dexie order books for reasonable XCH-selling asks on
//      XCH-base pairs (e.g. XCH/wUSDC.b) and takes them to acquire XCH.
//   4. Resumes normal trading once XCH spendable > `xch_recovery_target`.
//
// Fees are conserved: only cancellation + recovery takes consume fees.
// ---------------------------------------------------------------------------
struct RecoveryConfig {
    bool     enabled{true};                 // Master switch.
    double   xch_low_threshold{0.25};       // Enter recovery below this (XCH).
    double   xch_recovery_target{1.0};      // Exit recovery above this (XCH).
    double   max_take_per_block_xch{0.5};   // Max XCH to acquire per block.
    double   max_premium_bps{100.0};        // Max premium over CEX price to pay.
    bool     cancel_on_enter{true};         // Cancel all offers on entry.
    double   zero_fee_below_xch{0.001};     // Skip fee when balance is effectively dust.
    std::vector<std::string> pair_allowlist; // Optional XCH-base recovery universe.
};

// ---------------------------------------------------------------------------
// Buyer configuration -- dedicated opportunistic offer-taker flow.
//
// Loaded from a separate buyer.yaml file (path specified in buyer_config_path).
// The buyer runs as its own heartbeat step (Step 9e) and is designed to
// accept/take offers from the Dexie order book when they meet profitability
// criteria.  It is aware of (but does not modify) the maker config settings:
// inventory limits, recovery mode, wallet health, and fee budgets are all
// respected.
//
// Key differences from crossed-book arb (Step 9c):
//   - 9c requires a crossed book (bid >= ask); buyer does not.
//   - 9c is reactive; buyer proactively seeks underpriced offers.
//   - Buyer has its own per-pair rules, caps, and scoring formula.
//   - Buyer config lives in a separate file for independent tuning.
// ---------------------------------------------------------------------------
struct BuyerPairRule {
    std::string pair_name;                  // e.g. "XCH/wUSDC.b"
    bool        enabled{true};
    std::string side{"ask"};                // "ask" = buy base, "bid" = sell base
    double      band_bps{30.0};             // Actionable slack above derived minimum discount floor.
    double      min_edge_bps{12.0};         // Minimum net edge after all costs.
    double      max_take_units{0.25};       // Max size per take (base units).
    double      min_take_units{0.05};       // Min size (avoid micro-takes).
    double      daily_cap_units{5.0};       // Daily take cap (base units).
    double      max_premium_over_cex_bps{50.0}; // Max premium over CEX ref.
    double      inventory_ratio_cap{0.65};  // Max inventory ratio before suppressing.
};

struct BuyerConfig {
    bool        enabled{false};             // Master switch (disabled by default).
    std::string config_path;                // Path to buyer.yaml (empty = inline).

    // -- Global settings (apply to all pairs) --------------------------------
    double      fee_budget_pct{0.3};        // Max pct of daily fee budget for buyer.
    uint32_t    cooldown_blocks{3};         // Min blocks between takes on same pair.
    uint32_t    epoch_blocks{4608};         // Daily cap reset period (~24h).
    double      vpin_max{0.70};             // Global VPIN ceiling.
    double      slippage_buffer_bps{3.0};   // Slippage deduction from edge.
    double      toxicity_buffer_bps{8.0};   // Adverse-selection deduction.
    bool        require_cex_ref{true};      // Require CoinGecko reference.
    uint32_t    max_cex_age_blocks{10};     // Max staleness of CEX ref (~3 min).
    uint32_t    max_takes_per_block{1};     // Global per-block cap.
    bool        respect_recovery_mode{true};// Suppress when recovery active.
    bool        respect_flash_crash{true};  // Suppress during crash states.
    bool        include_relist_credit{true};// Include expected relist profit in edge.
    double      relist_fill_probability{0.5}; // Assumed fill prob for relist credit.

    // -- Per-pair rules (from buyer.yaml pairs section) ----------------------
    std::vector<BuyerPairRule> pair_rules;
};

// ---------------------------------------------------------------------------
// EngineConfig -- the optional `engine:` section: process-level behaviour that
// belongs to no trading subsystem.
// ---------------------------------------------------------------------------
struct EngineConfig {
    /// [S74 2026-09-20] What a stop does with the resting book when the stop
    /// request itself does not say: "cancel" (the default, and the only
    /// behaviour before this key existed) or "keep".
    ///
    /// The GUI asks the operator on Stop and on window close and writes the
    /// answer into data/shutdown.flag; THIS key answers every stop where
    /// nobody was there to ask -- a console Ctrl+C, SIGTERM, a service stop,
    /// an OS session end, a pre-policy GUI, a hand-written flag.  The rule and
    /// the full table are in xop/util/stop_offers_policy.hpp.
    ///
    /// "keep" leaves offers TAKEABLE with no engine behind them: no TTL, no
    /// repricing and no dead man's switch until the next start re-adopts
    /// them.  The only bound on that is the on-chain expiry
    /// (strategy.offer_expiry_secs), so the engine warns at startup when
    /// "keep" is configured while an enabled pair posts offers with none.
    ///
    /// Read at startup only; a Settings save takes effect at the next engine
    /// start, like every key the reload does not apply live.
    util::StopOffersPolicy shutdown_offers{util::StopOffersPolicy::Cancel};
};

// ---------------------------------------------------------------------------
// Top-level application configuration aggregating every section.
// ---------------------------------------------------------------------------
/// [OPTIONS-FENCE] What the engine reads of the GUI's `options:` section
/// (gui/services/options/config.py owns and validates it).  On only when
/// options.enabled, options.wallet.share_trading_wallet and
/// options.wallet.engine_fence are all true: the options book then shares
/// this wallet, and every engine spend leaves the options address's coins
/// alone (rpc/coin_fence.hpp).  On with an address that cannot be read is
/// still on -- the fence then refuses every coin-selecting call.
struct OptionsFenceConfig {
    bool        enabled{false};
    /// [AUTO-FENCE] `engine_fence: auto`: the fence is up only while the GUI
    /// says the options book is in use (options_fence.flag beside the
    /// database); `engine_fence: true` keeps it up for the engine's life.
    bool        follow_book{false};
    std::string address;              ///< options.wallet.address (bech32m).
    std::string network{"mainnet"};   ///< options.network: address prefix xch / txch.
    std::string quote_asset_id;       ///< options.quote_asset_id: its CAT wrapping is fenced too.
    /// options.database_path, the options book's own database, anchored at
    /// the config file's directory as the GUI anchors it (options/config.py
    /// resolve_database_path).  The engine reads it READ-ONLY for the book's
    /// top-ups ([OPTIONS-CAPITAL], accounting/options_transfer.hpp).
    std::string database_path{"data/options_jobs.db"};
};

struct AppConfig {
    ChiaConfig       chia;
    DexieConfig      dexie;
    std::vector<PairConfig> pairs;

    /// [PEG 2026-08-26] Assets declared pegged, and to WHAT.  Replaces the
    /// fifteen scattered `quote == "wUSDC.b" || ...` comparisons that each
    /// independently decided an asset was worth exactly one dollar.  Empty
    /// is legal and means "no asset is pegged" -- every lookup then returns
    /// no valuation, which is the correct answer, not a reason to guess.
    PegRegistry pegged_assets;
    StrategyConfig   strategy;
    RiskConfig       risk;
    VolatilityConfig volatility;
    MonitoringConfig monitoring;
    DatabaseConfig   database;
    DepegConfig      depeg;
    ArbitrageSettings arbitrage;
    CoinGeckoConfig  coingecko;
    TibetSwapConfig  tibetswap;
    FeeConfig        fees;
    InventoryAgingConfig inventory_aging;
    AccountingConfig accounting;
    MarketDataSettings market_data;
    AdverseSelectionSettings adverse_selection;
    MarketAllocatorConfig market_allocator;
    RecoveryConfig   recovery;
    BuyerConfig      buyer;
    EngineConfig     engine;
    OptionsFenceConfig options_fence;
};

// ---------------------------------------------------------------------------
// Load and fully validate a YAML configuration file, returning a populated
// AppConfig.  Throws xop::ConfigError on any structural or domain error.
//
// Tilde (~) prefixes in filesystem paths are expanded to the user's HOME.
//
// When `secrets_path` is non-empty, the file is loaded and deep-merged onto
// the base config tree before parsing.  This allows sensitive values (wallet
// fingerprint, SSL paths, API keys) to live in a gitignored secrets.yaml
// while the operational config.yaml remains version-controlled.
// ---------------------------------------------------------------------------
AppConfig load_config(const std::string& path,
                      const std::string& secrets_path = {});

// The cross-section checks load_config() runs after parsing every section
// (USD anchor, observable pegs, per-pair concentration limits, an enabled
// feed's rate limit, pace, the expire-mode TTL rule and the Revive safety
// envelope).
// Throws xop::ConfigError. Exposed for the engine's live reload, which must
// hold the merged config it adopts to the same rules.
void validate_config_relations(const AppConfig& cfg);

} // namespace xop

#endif // XOP_CONFIG_HPP
