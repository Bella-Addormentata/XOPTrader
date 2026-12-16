#ifndef XOP_EXECUTION_CANCEL_DEDUP_HPP
#define XOP_EXECUTION_CANCEL_DEDUP_HPP
// ---------------------------------------------------------------------------
// cancel_dedup.hpp -- may selective_cancel send a secure cancel for this
// offer, and what does a cancel that got NO ANSWER mean?
//
// [CANCEL-DEDUP 2026-12-16] WHAT WAS OBSERVED
// --------------------------------------------
// The trading wallet held eight unconfirmed rows for four to five days, each
// sent to the node and refused with DOUBLE_SPEND. Two of them were secure
// cancels of the SAME offer, built 76 s apart, both spending coin
// 0x63c53721fa6c (full-node lookup: created at 9702611, spent at 9703067 by
// something else). The engine log at that time:
//
//   2026-12-12 10:38:42 selective_cancel: failed to cancel 0xa6687e9783:
//                       CURL transport failure: Timeout was reached
//   2026-12-12 10:39:53 selective_cancel: 1/3 offers cancelled
//
// The first cancel_offer timed out on the client, but the wallet's handler
// had received it and built the spend anyway. selective_cancel treated the
// timeout like a refusal, left the offer un-marked, and cancelled it again on
// the next heartbeat. Two spends of one coin; at most one can ever land, and
// the loser stays in the wallet's transaction table as an unconfirmed row that
// can never confirm.
//
// THE RULES
// ---------
//   * NO ANSWER IS NOT A REFUSAL, AND NOT A SUCCESS EITHER. A cancel whose
//     request may have reached the wallet (rpc::cancel_possibly_submitted)
//     is REMEMBERED (with the time) and reported as neither: the offer is not
//     marked cancel_pending and its id is not returned, so Step 8 neither
//     frees its tier for a replacement nor books a fee for it. The next time
//     the offer is due a cancel, its wallet status decides:
//       PENDING_CANCEL           -> our cancel landed in the wallet: mark
//                                   cancel_pending and report it as ours.
//       PENDING_ACCEPT, settled  -> the wallet never built it (a cancel sets
//                                   PENDING_CANCEL before the handler
//                                   returns): send again.
//       PENDING_ACCEPT, too soon -> WAIT: the handler may still be running.
//     This needs no other component -- in particular it does not depend on
//     the S14 escalation, which a config can switch off.
//   * ASK BEFORE SPENDING. Every guarded cancel reads the offer's wallet
//     status first and sends only when it is PENDING_ACCEPT:
//       PENDING_CANCEL              -> a secure cancel is already in flight:
//                                      mark cancel_pending, send nothing. Not
//                                      ours unless we remembered sending one,
//                                      so no fee is booked for it.
//       CANCELLED                   -> possibly a LOCAL-ONLY cancel, which
//                                      leaves the offer takeable: touch
//                                      nothing and free nothing; detect_fills
//                                      proves the outcome on chain.
//       PENDING_CONFIRM / CONFIRMED -> it is being TAKEN or was taken. A cancel
//                                      now races the take for the same coin --
//                                      the other way this wallet manufactures
//                                      DOUBLE_SPEND rows. Send nothing.
//       FAILED                      -> terminal; detect_fills owns it.
//       unknown / unreadable        -> no evidence: send as before, unless an
//                                      unanswered cancel is still settling.
//
// Pure header: ints and enums, no I/O, no JSON, no RPC, no logging. The
// status codes are Chia's TradeStatus values; offer_manager.cpp
// static_asserts that its trade_status constants agree.
// ---------------------------------------------------------------------------

#include <cstdint>

namespace xop::execution {

/// Chia TradeStatus codes, as the wallet reports them (integer form).
namespace cancel_dedup_status {
inline constexpr int kPendingAccept  = 0;
inline constexpr int kPendingConfirm = 1;
inline constexpr int kPendingCancel  = 2;
inline constexpr int kCancelled      = 3;
inline constexpr int kConfirmed      = 4;
inline constexpr int kFailed         = 5;
}  // namespace cancel_dedup_status

enum class CancelPrecheck {
    Send,               ///< PENDING_ACCEPT, or no evidence: send the cancel.
    AlreadyCancelling,  ///< PENDING_CANCEL: mark cancel_pending, send nothing.
    LeaveToDetectFills, ///< Possibly local-cancelled, being taken, taken or
                        ///< failed: touch nothing, free nothing.
};

/// What selective_cancel does with an offer whose wallet status it just read.
/// @param status_known  false when get_offer failed or returned no status.
/// @param status        Chia TradeStatus code; ignored when !status_known.
[[nodiscard]] constexpr CancelPrecheck precheck_cancel(bool status_known,
                                                       int  status) noexcept
{
    if (!status_known) return CancelPrecheck::Send;
    switch (status) {
        case cancel_dedup_status::kPendingAccept:
            return CancelPrecheck::Send;
        case cancel_dedup_status::kPendingCancel:
            return CancelPrecheck::AlreadyCancelling;
        case cancel_dedup_status::kCancelled:
        case cancel_dedup_status::kPendingConfirm:
        case cancel_dedup_status::kConfirmed:
        case cancel_dedup_status::kFailed:
            return CancelPrecheck::LeaveToDetectFills;
        default:
            return CancelPrecheck::Send;  // unrecognised: no evidence
    }
}

/// Does a cancel_offer call that threw count as SENT?
/// @param transport_error     the exception was a transport failure (no
///                            wallet answer), not a wallet refusal.
/// @param possibly_submitted  rpc::request_possibly_submitted() for it.
[[nodiscard]] constexpr bool cancel_counts_as_sent(bool transport_error,
                                                   bool possibly_submitted) noexcept
{
    return transport_error && possibly_submitted;
}

/// How long after a cancel got NO ANSWER the wallet may still be building it.
/// The client gave up after its ~30 s timeout; the wallet's handler holds the
/// wallet lock while it builds and sets PENDING_CANCEL before it returns.
/// Three minutes is several times that, and short enough that a stale offer
/// whose cancel really was lost is retried within a few heartbeats.
inline constexpr std::int64_t kUnansweredCancelSettleSeconds = 180;

/// What a guarded cancel does with one offer.
enum class CancelAction {
    Send,          ///< Send a secure cancel now.
    MarkOurs,      ///< Our earlier unanswered cancel is in the wallet: mark
                   ///< cancel_pending and report it (its fee was spent).
    MarkObserved,  ///< Someone else's cancel is in flight: mark cancel_pending,
                   ///< report nothing (no fee booked, no tier freed now).
    Wait,          ///< An unanswered cancel may still be building: do nothing.
    Leave,         ///< Not ours to cancel now (see LeaveToDetectFills).
};

/// @param pre                       precheck_cancel() for the status just read.
/// @param had_unanswered            an earlier cancel of this offer got NO ANSWER.
/// @param seconds_since_unanswered  how long ago; ignored when !had_unanswered.
[[nodiscard]] constexpr CancelAction decide_cancel_action(
    CancelPrecheck pre,
    bool           had_unanswered,
    std::int64_t   seconds_since_unanswered) noexcept
{
    switch (pre) {
        case CancelPrecheck::AlreadyCancelling:
            return had_unanswered ? CancelAction::MarkOurs
                                  : CancelAction::MarkObserved;
        case CancelPrecheck::LeaveToDetectFills:
            return CancelAction::Leave;
        case CancelPrecheck::Send:
        default:
            if (had_unanswered
                && seconds_since_unanswered < kUnansweredCancelSettleSeconds) {
                return CancelAction::Wait;
            }
            return CancelAction::Send;
    }
}

}  // namespace xop::execution

#endif  // XOP_EXECUTION_CANCEL_DEDUP_HPP
