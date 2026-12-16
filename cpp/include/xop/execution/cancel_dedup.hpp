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
//   * NO ANSWER IS NOT A REFUSAL. A cancel whose request may have reached the
//     wallet (rpc::request_possibly_submitted) is treated as SENT: the offer
//     is marked cancel_pending, which hands it to the S14 escalation
//     (Engine::escalate_stuck_cancels). That path re-cancels only after it has
//     proved on the wallet AND the chain that nothing is in flight, so a
//     cancel that really was lost is still retried -- once, and safely.
//   * ASK BEFORE SPENDING. selective_cancel reads the offer's wallet status
//     first and sends only when it is PENDING_ACCEPT:
//       PENDING_CANCEL / CANCELLED  -> a cancel is already in flight or done:
//                                      mark cancel_pending, send nothing.
//                                      (CANCELLED is marked, not closed: a
//                                      local cancel leaves the offer takeable
//                                      and detect_fills proves the outcome --
//                                      reconcile_offers' rule, review #171 r15.)
//       PENDING_CONFIRM / CONFIRMED -> it is being TAKEN or was taken. A cancel
//                                      now races the take for the same coin --
//                                      the other way this wallet manufactures
//                                      DOUBLE_SPEND rows. Send nothing, leave
//                                      it to detect_fills.
//       FAILED                      -> terminal; detect_fills owns it.
//       unknown / unreadable        -> no evidence: behave exactly as before
//                                      this header (send the cancel).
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
    AlreadyCancelling,  ///< A cancel is in flight or done: mark, send nothing.
    LeaveToDetectFills, ///< Being taken, taken or failed: touch nothing.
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
        case cancel_dedup_status::kCancelled:
            return CancelPrecheck::AlreadyCancelling;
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

}  // namespace xop::execution

#endif  // XOP_EXECUTION_CANCEL_DEDUP_HPP
