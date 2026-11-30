// drawdown_breaker.hpp -- Pure decision math for the P&L/equity circuit
// breakers in Engine::step_check_alerts.
//
// [DRAWDOWN-USD 2026-08-02] First pass: the breakers were moved off the raw
// cross-pair quote-mojo sum onto USD-normalized figures (a DBX mojo is
// ~1/73rd of a wUSDC.b mojo in value; ratios only cancel units when both
// sides share one).
//
// [DRAWDOWN-EQUITY 2026-08-04] Second pass, after a live false trip: the
// max-drawdown breaker measured drawdown against the P&L HIGH-WATER MARK,
// not portfolio equity.  Measured on 2026-08-04 04:14: XCH retraced ~5%
// overnight ($1.575 -> $1.498) with ~54 XCH held; the unrealized mark move
// (~-$8) was ~5% of the ~$158 portfolio -- but 32-60% of the ~$25 P&L
// peak, so the breaker read "drawdown 60%", PAUSED the engine, and
// re-alerted every cycle, while the inventory basis ($1.4711) was BELOW
// the mid ($1.4984), i.e. nothing was actually wrong.  A P&L-peak
// denominator punishes the bot for having been only modestly profitable:
// the same dollar wiggle reads N times larger the smaller the accumulated
// profit.  Industry-standard drawdown semantics divide by PORTFOLIO
// EQUITY, so the breaker now does too:
//
//     drawdown = (peak_equity_usd - equity_usd) / peak_equity_usd
//
// with equity = sum over assets of holdings x USD price, and the peak
// tracked as an in-memory high-water mark exactly like the old P&L peak
// (re-seeded from the first cycle after every restart -- a restart
// re-anchors the peak; accepted and documented at the engine member).
// The 5% threshold that fired predates functional breaker math (the old
// mixed-unit breaker could never fire meaningfully) and was never
// calibrated; the recalibrated default is 10% OF EQUITY under the renamed
// key risk.max_drawdown_frac.
//
// Compliant with:
//   ISO/IEC 5055  -- pure, NaN-guarded, division-by-zero-guarded
//   ISO/IEC 25000 -- single responsibility, unit-tested in isolation
//                    (tests/test_drawdown_breaker.cpp)

#ifndef XOP_RISK_DRAWDOWN_BREAKER_HPP
#define XOP_RISK_DRAWDOWN_BREAKER_HPP

#include <chrono>
#include <limits>
#include <vector>

namespace xop::risk {

/// Whether a held asset with no live price should be WRITTEN OFF at $0
/// rather than degrading the valuation cycle.
///
/// [S32 2026-08-27] "No price available" hides two conditions that must not
/// share a response:
///
/// 1. NO PRICING PATH EXISTS.  The configuration provides no route from this
///    asset to a USD anchor, so nothing in it can ever produce a price.
///    Note that this is NOT "no enabled pair names the asset": a declared
///    par needs no pair at all, and an enabled CAT/CAT pair with no XCH leg
///    and no enforced par is a dead end that yields 0.0 forever.  This is a
///    permanent, deterministic property of the config, known at startup and
///    unchanged by any market event.  wUSDC.b after the warp.green
///    compromise is the live example: both its pairs are disabled, so it is
///    structurally unpriceable and will stay so until the operator changes
///    the config.  Treating this as a data gap is what makes the engine
///    unable to resume at all -- every cycle degrades from cycle 0, the
///    authority gate never re-arms, the peak never seeds, and the drawdown
///    breaker sits inert against a $0 peak.  The honest reading is that the
///    operator has declared this asset unpriceable, so value it at $0 and
///    let the rest of the book carry the valuation.
///
/// 2. A PATH EXISTS BUT IS QUIET.  The feed is down, the book is junk this
///    heartbeat, or the mid failed its valuation grade.  This is exactly
///    the transient the carry mechanism exists to bridge, and marking it to
///    zero would be catastrophic: a momentary CoinGecko outage would write
///    the whole book to nothing, and on a fresh process -- before the first
///    fetch lands -- it would seed the peak from a near-zero equity and
///    leave the breaker under-protective for the rest of the run.
///
/// So the write-off is gated on the ABSENCE OF A CONFIGURED ROUTE, never on
/// the absence of a quote. `has_carry` is required to be false as well:
/// a carry can only exist if the asset was priced earlier in this run, so
/// its presence contradicts "no path" and the carried value is the better
/// number.
///
/// A written-off asset contributes $0 to equity and does NOT set the
/// degraded flag -- there is nothing degraded about a number the operator
/// has effectively declared. It is still excluded from the live count, so
/// a book consisting ENTIRELY of written-off assets leaves no live price,
/// no peak, and fails closed through the ordinary path below.
[[nodiscard]] constexpr bool unpriced_asset_is_written_off(
    bool has_pricing_path,
    bool has_carry) noexcept
{
    return !has_pricing_path && !has_carry;
}

/// Should the engine stop trading because it cannot value
/// its own book?
///
/// TWO DISTINCT FAIL-OPEN STATES, both of which leave the drawdown breaker
/// unable to fire however bad things get.
///
/// 1. NO PEAK EVER ESTABLISHED.  Marking a cycle degraded freezes the peak,
///    which is right when a peak exists -- a suspect number must not ratchet
///    the high-water mark.  On a fresh process there is nothing to freeze,
///    so the peak stays 0 and `equity_drawdown_frac` returns 0.0 for a
///    non-positive peak.
///
/// 2. EVERY HELD ASSET UNPRICED, EVEN WITH A PEAK.  This one refutes the
///    first version of this helper, which assumed "a frozen peak is a real
///    reference and the ordinary comparison still protects us".  It does
///    not: `effective_usd_per_unit` carries the last known price with NO
///    expiry check -- expiry only raises the degraded flag, it does not stop
///    the carry being summed.  So when nothing is live, equity holds at its
///    carried value, which is the same number the peak was frozen at, and
///    the drawdown sits at 0 indefinitely.  Comparing a frozen equity to a
///    frozen peak cannot detect anything.
///
/// Either way the answer is to stop: an engine that cannot measure its
/// exposure has no business adding to it.
///
/// BOTH cases additionally require `valuation_degraded`, and that guard is
/// load-bearing rather than belt-and-braces.  "Every asset unpriced THIS
/// HEARTBEAT" is not the same as "we cannot value the book": a momentary
/// feed gap with every carry still inside `valuation_carry_ttl_blocks` is
/// precisely the transient the carry mechanism exists to bridge, and
/// config.hpp says so -- "a data gap must not read as a crash".  Without
/// this guard a single bad tick would permanently latch the breaker, and a
/// configured TTL of 0 ("never expire") would be ignored outright.
/// Degradation is what distinguishes a gap from an outage.
///
/// PARTIAL degradation with a valid peak is deliberately NOT a trigger --
/// there is at least one asset still live, equity still moves, and the
/// ordinary comparison genuinely does work.
///
/// [S33 2026-08-27] `all_held_assets_unpriced` means "nothing live AND
/// nothing being bridged by a still-valid carry", not merely "nothing live
/// this tick". The weaker reading was a defect: `valuation_degraded` is an
/// aggregate over every held asset, so it can be raised by one asset's
/// long-expired carry while a second asset rides a perfectly fresh one. A
/// single quiet tick on the second then produced (true, true, true) and
/// latched the breaker permanently -- with the degradation guard satisfied
/// by a DIFFERENT asset than the one that had gone quiet, which is exactly
/// the confusion this parameter now exists to prevent. The caller computes
/// it in compute_portfolio_equity_usd.
[[nodiscard]] constexpr bool unvaluable_book_must_fail_closed(
    bool   grace_elapsed,
    bool   valuation_degraded,
    bool   all_held_assets_unpriced,
    double peak_equity_usd,
    bool   holding_anything = true) noexcept
{
    if (!grace_elapsed) {
        return false;
    }

    // [review] A ZERO PEAK IS UNPROTECTED WHATEVER THE VALUATION IS DOING,
    // and this check used to sit under the `degraded` guard where a clean
    // cycle could step past it.
    //
    // The gap: start degraded, become clean near the end of grace. Then
    // `valuation_degraded` is false, but ValuationAuthorityGate still
    // refuses peak updates for its debounce run of clean cycles -- so the
    // peak stays at zero and equity_drawdown_frac() returns 0.0 against it
    // for up to nine post-grace cycles. The breaker is not merely blunted,
    // it cannot fire at all, which is the same inert state the whole S27
    // work exists to end.
    //
    // Gated on holding something, because a genuinely empty book has a zero
    // peak for the honest reason and there is nothing there to protect.
    if (holding_anything && !(peak_equity_usd > 0.0)) {
        return true;
    }

    if (!valuation_degraded) {
        return false;
    }
    return all_held_assets_unpriced;
}

/// Equity drawdown fraction, USD in / dimensionless out:
///
///     peak > 0 :  (peak - equity) / peak
///     peak <= 0:  0.0 -- equity is a sum of holdings x non-negative
///                 prices, so a non-positive peak means nothing has been
///                 valued yet and there is no measurable drawdown.  (This
///                 differs from the retired P&L variant, whose "losing
///                 from a never-profitable baseline" branch existed
///                 because P&L can be genuinely negative.)
///
/// The caller compares against risk.max_drawdown_frac and applies the
/// startup grace window; this function is just the unit-critical
/// arithmetic.  NaN inputs fail every comparison and yield 0.0 (no trip).
[[nodiscard]] constexpr double equity_drawdown_frac(
    double peak_equity_usd, double equity_usd) noexcept
{
    if (peak_equity_usd > 0.0) {
        return (peak_equity_usd - equity_usd) / peak_equity_usd;
    }
    return 0.0;
}

/// Rolling-window loss threshold in USD:
///
///     anchor = equity_usd              when the portfolio has a valuation,
///              anchor_fallback_usd     otherwise (first cycles only).
///     threshold = anchor * max_window_loss_bps / 10,000
///
/// [DRAWDOWN-EQUITY 2026-08-04] The anchor is CURRENT PORTFOLIO EQUITY:
/// 250 bps of the measured ~$150 book is ~$3.75, where the retired
/// |P&L-HWM| anchor produced $1.09 and tripped spuriously on the 08-02
/// overnight mark wiggle.  The window's FLOW series stays P&L
/// (front_pnl_usd - current_pnl_usd); only the threshold scale changes.
/// Non-positive inputs yield a 0 threshold, which the caller treats as
/// "check disabled this cycle".
[[nodiscard]] constexpr double window_loss_threshold_usd(
    double equity_usd,
    double anchor_fallback_usd,
    double max_window_loss_bps) noexcept
{
    const double anchor =
        (equity_usd > 0.0)          ? equity_usd
      : (anchor_fallback_usd > 0.0) ? anchor_fallback_usd
                                    : 0.0;
    if (!(max_window_loss_bps > 0.0)) return 0.0;   // NaN-safe
    return anchor * max_window_loss_bps / 10'000.0;
}

// ---------------------------------------------------------------------------
// Rolling-window auto-cooldown ([S33 2026-09-05]).
//
// The rolling-window loss breaker is the ONLY breaker with a self-clearing
// path: five consecutive evaluations with the window loss back inside its
// threshold and equity healthy lift the pause.  But `breaker_pause_active_`
// is a SHARED latch -- max-drawdown, unvaluable book and ledger divergence
// set the same flag -- and `equity_healthy` only covers the first two WHILE
// THEY STILL HOLD.  A recovered-but-unacknowledged drawdown trip, or a ledger
// divergence that has since re-baselined itself, was therefore lifted by five
// quiet window samples: the cooldown resumed a bot another breaker had
// deliberately stopped.  `window_loss_latched` is the engine's record that
// the window breaker is the one that took the latch, and every other breaker
// revokes it on escalation.
//
// Second decision here: clearing THIS breaker's latch is not the same as
// resuming.  Step 13 runs during a GUI pause by design, so the operator's
// pause flag can still be down; publishing Running then leaves Step 8 skipped
// by the gui_pause_active_ arm while the status reads Running, and
// check_pause_flag() only re-pauses on the flag's false-to-true EDGE, so
// nothing would ever correct it.
// ---------------------------------------------------------------------------

/// Consecutive normalized evaluations required to lift the rolling-window
/// pause.  ~5 heartbeats of quiet, long enough to outlive a single odd P&L
/// snapshot and short enough that a genuine recovery resumes promptly.
inline constexpr int kWindowLossRecoverStreak = 5;

/// What the cooldown evaluation decided this heartbeat.
struct WindowCooldownDecision {
    /// Clear `breaker_pause_active_` AND `window_loss_latched_`.
    bool clear_latch{false};
    /// Publish BotStatus::Running.  Only ever true together with
    /// clear_latch; false under an operator pause, where the status must
    /// stay Paused even though the breaker latch is gone.
    bool set_running{false};
};

/// One heartbeat of the rolling-window auto-cooldown.  Call it only on the
/// evaluations where the window did NOT breach (the engine's else-branch).
///
/// `recover_streak` is the engine's persistent counter, updated in place:
/// incremented on a normalized evaluation, reset on any other outcome
/// (including "the window does not own this pause", so no streak accumulates
/// toward lifting someone else's latch), and reset again when it fires.
[[nodiscard]] inline WindowCooldownDecision evaluate_window_cooldown(
    bool   breaker_pause_active,
    bool   window_loss_latched,
    bool   gui_pause_active,
    double window_loss_usd,
    double threshold_usd,
    bool   equity_healthy,
    int&   recover_streak) noexcept
{
    if (!breaker_pause_active || !window_loss_latched) {
        // Not paused, or paused by a breaker that ends in reconciliation /
        // operator acknowledgement rather than in the loss window going
        // quiet.  Never lift, and do not accumulate a streak toward it.
        recover_streak = 0;
        return {};
    }
    if (!(window_loss_usd <= threshold_usd) || !equity_healthy) {
        recover_streak = 0;   // NaN-safe: an unordered comparison resets
        return {};
    }
    ++recover_streak;
    if (recover_streak < kWindowLossRecoverStreak) return {};
    recover_streak = 0;
    return {/*clear_latch=*/true, /*set_running=*/!gui_pause_active};
}

/// Fixed nominal for the window-loss anchor when NOTHING can be valued
/// yet (no equity, no live 1-XCH USD price): $1.50, near the 2026-08 spot
/// (~$1.39-1.58).  A LOWER anchor means a LOWER loss threshold -- the
/// breaker fires earlier, the safe failure direction for a nominal that
/// only matters in the first cycles of a run.
inline constexpr double kWindowAnchorFallbackUsd = 1.50;

// ---------------------------------------------------------------------------
// [S27-LIFT 2026-11-29] A booked flow, and the unvaluable-book pause after it.
//
// Booking an external flow (a bridge or an options top-up) discards the
// drawdown peak -- restart semantics -- and leaves the next valuation to seed
// it again. A restart's next valuation is clean: every book counts as moving
// on its first reads. A mid-run flow's may not be for hours: a held asset
// whose only market is a quiet book rides an expired carry, the valuation is
// not authoritative, and the peak stays at zero. On 2026-11-29 that paused
// the engine (S27, a zero peak) right after an options top-up, and nothing
// lifted the pause: S33 says "an unvaluable book is cleared by valuation
// returning", but only the rolling window had a cooldown, for its own latch,
// and the operator's Resume re-paused at once while the peak stayed zero.
// ---------------------------------------------------------------------------

/// After a booked flow discarded the peak, may this valuation seed it again
/// although it is not authoritative (a held asset rides an expired carry)?
///
/// Yes, once, when the book is being valued: at least one held asset has a
/// LIVE price this heartbeat (`valued_live`), and none has never been valued
/// (`held_asset_never_valued`). The carried prices are the ones the frozen
/// peak was being compared with until the flow, and a peak from them keeps
/// both breakers armed, where a zero peak leaves the drawdown breaker unable
/// to fire and pauses the engine (S27).
///
/// [review] Not on carries alone: a carry still inside its TTL keeps
/// `all_held_assets_unpriced` false with nothing live at all, and one live
/// tick of an outage would then seed a peak from frozen values. And not over
/// a never-valued holding: it counts $0, so the peak would leave it out --
/// the 2026-08-25 partial-book peak -- and nothing would raise the peak when
/// it is first priced while another asset keeps the valuation degraded. The
/// zero-peak pause then holds, as before, until that asset has a price.
[[nodiscard]] constexpr bool flow_reanchor_may_seed(
    bool   flow_reanchor_pending,
    double peak_equity_usd,
    double equity_usd,
    bool   valued_live,
    bool   held_asset_never_valued) noexcept
{
    return flow_reanchor_pending
        && !(peak_equity_usd > 0.0)
        && equity_usd > 0.0                                       // NaN fails
        && equity_usd < std::numeric_limits<double>::infinity()
        && valued_live
        && !held_asset_never_valued;
}

/// Consecutive valued heartbeats required to lift an unvaluable-book pause:
/// the same count as the valuation authority gate's re-arm.
inline constexpr int kUnvaluableLiftStreak = 10;

/// What the unvaluable-book lift decided this heartbeat.
struct UnvaluableLiftDecision {
    /// Clear `breaker_pause_active_` AND `unvaluable_latched_`.
    bool clear_latch{false};
    /// Publish BotStatus::Running: only with clear_latch, and never under
    /// the operator's pause flag (see the window cooldown's note above).
    bool set_running{false};
};

/// One heartbeat of the unvaluable-book lift.
///
/// Lifts only a pause the unvaluable-book check OWNS (`unvaluable_latched`):
/// every other breaker that trips -- ledger divergence, max drawdown, the
/// rolling window -- revokes that ownership, as it revokes the window's, so
/// this can never resume out from under one of them. And only after
/// kUnvaluableLiftStreak consecutive heartbeats on which the book is valued:
/// a LIVE market price for at least one held asset (`valued_live` -- a carry
/// still inside its TTL, or an asset's own declared par, is not enough
/// [review]), not unvaluable (`unvaluable_now`, so a peak), the drawdown
/// under its threshold, and the rolling window not breached. That window is
/// only as live as it is for any trading: after a booked flow it restarts
/// once State has caught up with the flow, and until then it cannot breach;
/// the max-drawdown breaker, against the re-anchored peak, is what guards
/// that stretch.
///
/// `lift_streak` is the engine's persistent counter, updated in place.
[[nodiscard]] inline UnvaluableLiftDecision evaluate_unvaluable_lift(
    bool   breaker_pause_active,
    bool   unvaluable_latched,
    bool   gui_pause_active,
    bool   unvaluable_now,
    bool   valued_live,
    double peak_equity_usd,
    double drawdown_frac,
    double max_drawdown_frac,
    bool   window_breached,
    int&   lift_streak) noexcept
{
    if (!breaker_pause_active || !unvaluable_latched) {
        lift_streak = 0;   // not this check's pause: no streak toward lifting it
        return {};
    }
    if (unvaluable_now || !valued_live || !(peak_equity_usd > 0.0)
        || !(drawdown_frac < max_drawdown_frac)   // NaN-safe: resets
        || window_breached) {
        lift_streak = 0;
        return {};
    }
    ++lift_streak;
    if (lift_streak < kUnvaluableLiftStreak) return {};
    lift_streak = 0;
    return {/*clear_latch=*/true, /*set_running=*/!gui_pause_active};
}

// ---------------------------------------------------------------------------
// Portfolio equity valuation ([DRAWDOWN-EQUITY 2026-08-04]).
// ---------------------------------------------------------------------------

/// One asset's inputs to the equity sum.  `units` is the display-unit
/// holding (mojos / mojos_per_unit).  `live_usd_per_unit` is this cycle's
/// price (0 = no conversion available this cycle); `last_usd_per_unit` is
/// the most recent successful valuation (0 = never valued).
struct AssetValuationInput {
    double units{0.0};
    double live_usd_per_unit{0.0};
    double last_usd_per_unit{0.0};
};

/// The price actually used for an asset this cycle: live when available,
/// otherwise the LAST KNOWN price.  A conversion that vanishes for a
/// cycle (empty book, cold feed) must carry the asset at its last
/// valuation -- dropping it would delete the asset's full value from
/// equity and read as an instant crash, firing the breaker on a DATA GAP
/// rather than a market move.  An asset that has never been valued
/// contributes 0 (it never contributed to the peak either, so the ratio
/// stays coherent).
[[nodiscard]] constexpr double effective_usd_per_unit(
    double live_usd_per_unit, double last_usd_per_unit) noexcept
{
    if (live_usd_per_unit > 0.0) return live_usd_per_unit;   // NaN-safe
    if (last_usd_per_unit > 0.0) return last_usd_per_unit;
    return 0.0;
}

/// Total portfolio equity in USD: sum of units x effective price.
/// Non-positive or NaN unit counts contribute 0 (holdings cannot be
/// negative in spot; a poisoned input must not drag equity down).
[[nodiscard]] inline double portfolio_equity_usd(
    const std::vector<AssetValuationInput>& assets) noexcept
{
    double total = 0.0;
    for (const auto& a : assets) {
        if (!(a.units > 0.0)) continue;
        total += a.units * effective_usd_per_unit(a.live_usd_per_unit,
                                                  a.last_usd_per_unit);
    }
    return total;
}

// ---------------------------------------------------------------------------
// Breaker re-alert gate ([DRAWDOWN-EQUITY 2026-08-04] item 6).
//
// While the engine sat Paused with the breaker condition still true, the
// engine re-sent the CRITICAL alert every cycle and AlertManager's 60 s
// per-rule cooldown still let one through every minute (measured spam
// every ~10-30 s across the interleaved rules on 2026-08-04).  The gate
// lets the FIRST alert through immediately, then suppresses repeats until
// `interval` has elapsed; the caller logs the recurring condition at info
// level in between and calls clear() when the condition (or the pause)
// goes away so the next episode alerts immediately again.
// ---------------------------------------------------------------------------
class BreakerRealertGate {
public:
    /// True when an alert should be sent now.  Marks the gate as fired at
    /// `now` when returning true.
    [[nodiscard]] bool should_alert(
        std::chrono::steady_clock::time_point now,
        std::chrono::steady_clock::duration   interval) noexcept
    {
        if (!fired_ || now - last_ >= interval) {
            fired_ = true;
            last_  = now;
            return true;
        }
        return false;
    }

    /// Re-arm: the next should_alert() fires immediately.
    void clear() noexcept { fired_ = false; }

    [[nodiscard]] bool fired() const noexcept { return fired_; }

private:
    bool fired_{false};
    std::chrono::steady_clock::time_point last_{};
};

}  // namespace xop::risk

#endif  // XOP_RISK_DRAWDOWN_BREAKER_HPP
