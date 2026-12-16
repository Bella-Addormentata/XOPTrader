#ifndef XOP_EXECUTION_STUCK_TX_VERDICT_HPP
#define XOP_EXECUTION_STUCK_TX_VERDICT_HPP
// ---------------------------------------------------------------------------
// stuck_tx_verdict.hpp -- may the pruner issue the WALLET-WIDE delete?
//
// [S33 review] delete_unconfirmed_transactions takes a wallet_id and nothing
// else: it removes EVERY unconfirmed row on that wallet.
// prune_stuck_transactions counted only rows past their age threshold, so one
// stuck row from an hour ago authorised deleting this heartbeat's offer
// creations and any unconfirmed secure cancel beside it -- the destruction
// engine.cpp's dry-run guard already names ("pending offer creations,
// unconfirmed secure cancels").
//
// WHY THIS LANDS NOW. The defect is older than this PR, but it was DEAD CODE:
// get_transactions used to send reverse=true, which sorts unconfirmed rows
// last, so on a wallet with 200+ confirmed rows the scan saw none of them and
// stuck_count was structurally zero (test_wallet_requests.cpp pins exactly
// that, and the live wallets hold 32,966 and 9,640 rows). This PR's
// reverse=false is what makes the delete reachable, so the gate ships with it.
//
// The gate is the whole decision: an old row is necessary, and NO fresh row is
// equally necessary, because the delete cannot be aimed.
//
// An unconfirmed row whose age cannot be read is UNKNOWN, not old, and the
// caller must count it as fresh -- coin_pool_verdict.hpp's rule: "Unknown is
// its own state, it is the DEFAULT state, and it authorises nothing."
//
// KNOWN AND DELIBERATE: on a wallet that churns fresh spends faster than the
// threshold this returns false and the prune does not fire. That is the safe
// direction and it is BOUNDED -- engine.hpp's kForceDeletePendingBlocks
// escalation still clears the wallet once one of its rows has been
// unconfirmed for the escalation's window, fresh rows beside it or not (see
// row_outlived_force_delete_window below). Do not "fix" the starvation by
// weakening this gate; the backstop already exists.
//
// Pure header: ints and an enum, no I/O, no engine types, no asio, no RPC,
// no spdlog, no JSON.
// ---------------------------------------------------------------------------

#include <cstdint>

namespace xop::execution {

/// @param past_threshold    unconfirmed rows older than their own threshold.
/// @param fresh_or_unknown  unconfirmed rows younger than it, OR whose age
///                          could not be read at all.
[[nodiscard]] inline bool authorises_wallet_wide_delete(
    int past_threshold, int fresh_or_unknown) noexcept
{
    return past_threshold > 0 && fresh_or_unknown == 0;
}

/// How one unconfirmed wallet row lands in the two counts above.
enum class StuckRowClass {
    Confirmed,        ///< Not unconfirmed at all; the pruner ignores it.
    FreshOrUnknown,   ///< Too young to be stuck, OR its age cannot be read.
    PastThreshold,    ///< Older than its own threshold: genuinely stuck.
};

/// Classify ONE unconfirmed row for prune_stuck_transactions.
///
/// [review 2026-09-13] Lifted out of the loop in offer_manager.cpp so ctest
/// drives this exact rule instead of a parallel copy of it. The loop that
/// reads the JSON fields is still not reachable from ctest -- nothing
/// constructs an OfferManager -- but the DECISION it makes now is.
///
/// Two rules here are easy to get wrong and are the reason this is a function:
///
///   * A row whose age cannot be read is FRESH, never old. The delete is
///     wallet-wide and would take that row too, so an unreadable age must not
///     help authorise it -- coin_pool_verdict.hpp's rule that "Unknown is its
///     own state, and it authorises nothing".
///   * A row that CARRIES a spend bundle gets 3x the threshold. It was
///     broadcast, and the mempool drops entries after ~5 minutes, so it is
///     only hopeless once it has outlived a much longer window. This branch
///     was unreachable before this PR: reverse=true sorted unconfirmed rows
///     out of the 200-row window entirely.
///
/// @param confirmed         The row reports confirmed == true.
/// @param age_known         created_at_time was present and readable.
/// @param age_seconds       now - created_at_time; ignored when age_known is
///                          false.
/// @param has_spend_bundle  A non-null spend_bundle is attached.
/// @param max_age_seconds   Base stuck threshold; tripled when a bundle exists.
[[nodiscard]] constexpr StuckRowClass classify_stuck_row(
    bool         confirmed,
    bool         age_known,
    std::int64_t age_seconds,
    bool         has_spend_bundle,
    std::int64_t max_age_seconds) noexcept
{
    if (confirmed) return StuckRowClass::Confirmed;
    if (!age_known) return StuckRowClass::FreshOrUnknown;
    const std::int64_t threshold =
        has_spend_bundle ? max_age_seconds * 3 : max_age_seconds;
    return (age_seconds < threshold) ? StuckRowClass::FreshOrUnknown
                                     : StuckRowClass::PastThreshold;
}

/// May this row arm the Step 8 force-delete?  [review #214 r3]
///
/// The escalation counts Step 8s in which the wallet SHOWED pending change.
/// A chain of spends that each confirmed between two reads makes the same
/// run as one spend stuck for all of it, so on its own the count would wipe
/// a cancel submitted seconds earlier on a wallet that cleared unseen.  The
/// wipe therefore needs a row that has ITSELF been unconfirmed for the
/// window.  Fresh rows beside such a row do NOT veto it: that is the
/// backstop authorises_wallet_wide_delete's gate relies on.
///
/// Unlike classify_stuck_row there is no 3x for a broadcast row: the
/// escalation exists to clear what the pruner's longer windows have not.
/// A row whose age cannot be read is not old (coin_pool_verdict.hpp's rule:
/// unknown authorises nothing).
[[nodiscard]] constexpr bool row_outlived_force_delete_window(
    bool         confirmed,
    bool         age_known,
    std::int64_t age_seconds,
    std::int64_t window_seconds) noexcept
{
    return !confirmed && age_known && age_seconds >= window_seconds;
}

/// [DEAD-ROW 2026-12-16] Was this row refused as DOUBLE_SPEND by every peer
/// it was sent to?
///
/// DOUBLE_SPEND is the node's word that an input coin is ALREADY SPENT on
/// chain (a mempool clash is MEMPOOL_CONFLICT, a different error), so such a
/// row cannot confirm unless a reorg unspends that input (see
/// classify_stuck_row_seen for the age it still needs). On 2026-12-16 the trading wallet
/// held eight of them, 98-118 h old: losing secure cancels of offers that a
/// take or another cancel had already spent. They are not "fresh" and must
/// not veto the delete as if they were in flight.
///
/// Every peer, not some: the array is per PEER (review #163 r9), and one
/// peer's refusal says nothing about a peer that accepted it.
/// @param peers                entries in the row's sent_to array.
/// @param double_spend_peers   entries whose error is "DOUBLE_SPEND".
[[nodiscard]] constexpr bool row_refused_as_double_spend(
    int peers, int double_spend_peers) noexcept
{
    return peers > 0 && double_spend_peers == peers;
}

/// classify_stuck_row with the dead-row rule above applied: a row every peer
/// refused as DOUBLE_SPEND is stuck once it is past the BASE threshold, even
/// though it carries a spend bundle (which would otherwise triple it).
///
/// [review #273] Not at ANY age. The node's DOUBLE_SPEND checks the chain as
/// it stood then, and a reorg can unspend that input and make the row viable
/// again. The base threshold (600 s as Step 8 calls it, ~11 blocks) is far
/// deeper than a Chia reorg, so the row is still deletable well inside the
/// hold that kept the 2026-12-16 rows for days -- what blocked those was the
/// fresh row beside them, which the shorter held retry addresses -- while a
/// refusal seconds old authorises nothing. An unreadable age stays fresh.
[[nodiscard]] constexpr StuckRowClass classify_stuck_row_seen(
    bool         confirmed,
    bool         age_known,
    std::int64_t age_seconds,
    bool         has_spend_bundle,
    std::int64_t max_age_seconds,
    bool         refused_as_double_spend) noexcept
{
    if (confirmed) return StuckRowClass::Confirmed;
    if (refused_as_double_spend) {
        return (age_known && age_seconds >= max_age_seconds)
                   ? StuckRowClass::PastThreshold
                   : StuckRowClass::FreshOrUnknown;
    }
    return classify_stuck_row(confirmed, age_known, age_seconds,
                              has_spend_bundle, max_age_seconds);
}

}  // namespace xop::execution

#endif  // XOP_EXECUTION_STUCK_TX_VERDICT_HPP
