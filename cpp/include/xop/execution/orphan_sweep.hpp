#ifndef XOP_EXECUTION_ORPHAN_SWEEP_HPP
#define XOP_EXECUTION_ORPHAN_SWEEP_HPP
// ---------------------------------------------------------------------------
// orphan_sweep.hpp -- finding live wallet offers the engine does not track,
// while it runs.
//
// [ORPHAN-SWEEP 2026-12-16] WHAT WAS OBSERVED
// --------------------------------------------
// On 2026-12-16 the trading wallet held eleven XCH/DBX bids in PENDING_ACCEPT
// that were in neither State nor offer_log, 66-118 h old. They locked 3,676
// DBX -- spendable DBX was 354 of 5,975 -- so every new XCH/DBX bid failed
// "greater than max spendable balance", and they paid 74.9-79.3 DBX/XCH
// against a fair value of 74.6. Their trade ids appear nowhere in the engine
// log: they are creates that ended with NO ANSWER
// (OfferManager::note_create_outcome_unknown -- "If the handler built the
// offer, this process holds no record of it and the next start meets it as an
// ORPHAN"). The engine had run for five days, so "the next start" never came.
//
// The periodic reconcile_offers() would have adopted them, but it only runs
// when strategy.reconciliation_interval_blocks > 0, and the live config has 0
// (it also does a full archive pass and adopts records it cannot parse as
// "UNKNOWN", which is more than this needs).
//
// THE SWEEP
// ---------
//   * It reads the wallet's offers in RELEVANCE order (pending statuses first)
//     and stops at the first page that is not entirely pending, so it costs
//     one or two get_all_offers calls.
//   * It ADOPTS a record only when it is PENDING_ACCEPT, is not tracked in
//     State, and parses as one of the configured pairs
//     (OfferManager::try_parse_wallet_offer). An adopted offer is then priced
//     against the ladder by the normal staleness rules, which cancel it when it
//     is off the market -- the same path every tracked offer takes.
//   * A record it cannot attribute to a pair is LEFT ALONE and only counted:
//     it may be an offer the operator made by hand in the Chia GUI, and a
//     background sweep must not cancel that. (startup_reconcile keeps its own,
//     stricter rule at boot.)
//   * It runs every kIntervalBlocks blocks whatever the config says, and
//     additionally kFollowUpBlocks after any create that got NO ANSWER -- the
//     wallet may still be building that offer when the first follow-up runs,
//     so there are two.
//
// Pure header: no I/O, no JSON, no RPC, no logging.
// ---------------------------------------------------------------------------

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace xop::execution {

/// Should the sweep adopt this wallet record?
/// @param tracked         the trade id is already in State.
/// @param pending_accept  the wallet reports PENDING_ACCEPT.
/// @param parses_as_pair  try_parse_wallet_offer recognised a configured pair.
[[nodiscard]] constexpr bool sweep_adopts(bool tracked,
                                          bool pending_accept,
                                          bool parses_as_pair) noexcept
{
    return !tracked && pending_accept && parses_as_pair;
}

/// May the sweep read the next page? RELEVANCE puts every pending record
/// first, so a page that was short or held anything terminal ends the pending
/// region.
[[nodiscard]] constexpr bool sweep_reads_next_page(std::size_t records_on_page,
                                                   std::size_t page_size,
                                                   bool        page_all_pending) noexcept
{
    return records_on_page >= page_size && page_all_pending;
}

/// When the sweep runs. Block-keyed, like the rest of Step 8.
class OrphanSweepSchedule {
public:
    static constexpr std::uint32_t kIntervalBlocks = 20;
    /// Blocks after a NO ANSWER create at which an extra sweep is due.
    static constexpr std::array<std::uint32_t, 2> kFollowUpBlocks{1, 5};
    /// Bound on queued follow-ups, so a wallet that times out every create
    /// cannot grow this without limit (the interval sweep still runs).
    static constexpr std::size_t kMaxQueued = 16;

    /// A create at `block` got NO ANSWER.
    void note_no_answer(std::uint64_t block)
    {
        for (const auto offset : kFollowUpBlocks) {
            if (due_.size() >= kMaxQueued) return;
            due_.push_back(block + offset);
        }
    }

    [[nodiscard]] bool due(std::uint64_t block) const noexcept
    {
        if (!ran_once_ || block >= last_run_ + kIntervalBlocks) return true;
        for (const auto b : due_) {
            if (block >= b) return true;
        }
        return false;
    }

    /// The sweep completed at `block`; follow-ups due by then are served.
    void mark_ran(std::uint64_t block)
    {
        ran_once_ = true;
        last_run_ = block;
        std::vector<std::uint64_t> left;
        left.reserve(due_.size());
        for (const auto b : due_) {
            if (b > block) left.push_back(b);
        }
        due_.swap(left);
    }

    [[nodiscard]] std::size_t queued_follow_ups() const noexcept { return due_.size(); }

private:
    bool                       ran_once_{false};
    std::uint64_t              last_run_{0};
    std::vector<std::uint64_t> due_;
};

}  // namespace xop::execution

#endif  // XOP_EXECUTION_ORPHAN_SWEEP_HPP
