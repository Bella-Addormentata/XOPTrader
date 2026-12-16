// ---------------------------------------------------------------------------
// [CANCEL-DEDUP / ORPHAN-SWEEP / DEAD-ROW 2026-12-16]
//
// Three rules from one incident on the trading wallet: two secure cancels of
// one offer (a cancel that timed out was sent again), eleven live XCH/DBX bids
// no part of the engine knew about (creates that got NO ANSWER), and eight
// DOUBLE_SPEND rows the pruner never cleared (a fresh row always sat beside
// them). Revised after review on #273. See cancel_dedup.hpp, orphan_sweep.hpp and stuck_tx_verdict.hpp.
//
// SCOPE, stated honestly: these drive the DECISIONS. That selective_cancel,
// sweep_untracked_offers and prune_stuck_transactions call them, and read the
// wallet's JSON into their arguments correctly, is not covered -- nothing in
// cpp/tests constructs an OfferManager (the same gap test_stuck_tx_verdict.cpp
// records).
// ---------------------------------------------------------------------------

#include <gtest/gtest.h>

#include <cstdint>

#include "xop/execution/cancel_dedup.hpp"
#include "xop/execution/orphan_sweep.hpp"
#include "xop/execution/stuck_tx_verdict.hpp"

using xop::execution::CancelPrecheck;
using xop::execution::OrphanSweepSchedule;
using xop::execution::StuckRowClass;
using xop::execution::cancel_counts_as_sent;
using xop::execution::classify_stuck_row;
using xop::execution::classify_stuck_row_seen;
using xop::execution::precheck_cancel;
using xop::execution::row_refused_as_double_spend;
using xop::execution::sweep_adopts;
using xop::execution::sweep_reads_next_page;
namespace st = xop::execution::cancel_dedup_status;

namespace {

// -- cancel_dedup.hpp --------------------------------------------------------

TEST(CancelDedup, OnlyAPendingAcceptOfferGetsANewCancel)
{
    EXPECT_EQ(precheck_cancel(true, st::kPendingAccept), CancelPrecheck::Send);
}

TEST(CancelDedup, ACancelAlreadyInTheWalletIsNotSentAgain)
{
    // The 2026-12-12 duplicate: the first cancel left the trade
    // PENDING_CANCEL; a second secure cancel spent the same coin again.
    EXPECT_EQ(precheck_cancel(true, st::kPendingCancel),
              CancelPrecheck::AlreadyCancelling);
}

TEST(CancelDedup, ALocalOnlyCancelFreesNothing)
{
    // [review #273] CANCELLED may be an insecure local cancel: the offer is
    // still takeable, so it is neither re-cancelled nor counted as closed.
    EXPECT_EQ(precheck_cancel(true, st::kCancelled),
              CancelPrecheck::LeaveToDetectFills);
}

TEST(CancelDedup, AnOfferBeingTakenIsNeverCancelled)
{
    // A cancel now would race the take for the same coin.
    EXPECT_EQ(precheck_cancel(true, st::kPendingConfirm),
              CancelPrecheck::LeaveToDetectFills);
    EXPECT_EQ(precheck_cancel(true, st::kConfirmed),
              CancelPrecheck::LeaveToDetectFills);
    EXPECT_EQ(precheck_cancel(true, st::kFailed),
              CancelPrecheck::LeaveToDetectFills);
}

TEST(CancelDedup, NoEvidenceKeepsTheOldBehaviour)
{
    // get_offer failed, or the status was not one of Chia's six: send the
    // cancel as selective_cancel always did.
    EXPECT_EQ(precheck_cancel(false, st::kPendingCancel), CancelPrecheck::Send);
    EXPECT_EQ(precheck_cancel(true, -1), CancelPrecheck::Send);
    EXPECT_EQ(precheck_cancel(true, 42), CancelPrecheck::Send);
}

TEST(CancelDedup, ATimeoutThatMayHaveReachedTheWalletCountsAsSent)
{
    EXPECT_TRUE(cancel_counts_as_sent(/*transport=*/true, /*possibly=*/true));
}

TEST(CancelDedup, AFailureBeforeTheRequestWasWrittenIsNotSent)
{
    // Connect / TLS failure: nothing reached the wallet, the next heartbeat
    // may cancel again.
    EXPECT_FALSE(cancel_counts_as_sent(true, false));
    // A wallet refusal is an answer, not a transport failure.
    EXPECT_FALSE(cancel_counts_as_sent(false, true));
    EXPECT_FALSE(cancel_counts_as_sent(false, false));
}

// -- decide_cancel_action: a cancel that got NO ANSWER ------------------------

using xop::execution::CancelAction;
using xop::execution::decide_cancel_action;
using xop::execution::kUnansweredCancelSettleSeconds;

TEST(CancelDedup, OurUnansweredCancelSeenInTheWalletIsReportedAsOurs)
{
    // Its fee was spent and its tier may be freed now.
    EXPECT_EQ(decide_cancel_action(CancelPrecheck::AlreadyCancelling, true, 40),
              CancelAction::MarkOurs);
}

TEST(CancelDedup, SomeoneElsesCancelIsMarkedButNotReported)
{
    // [review #273] No fee booked for a cancel this process did not send.
    EXPECT_EQ(decide_cancel_action(CancelPrecheck::AlreadyCancelling, false, 0),
              CancelAction::MarkObserved);
}

TEST(CancelDedup, AnUnansweredCancelIsNotResentWhileItMayStillBeBuilding)
{
    EXPECT_EQ(decide_cancel_action(CancelPrecheck::Send, true, 0),
              CancelAction::Wait);
    EXPECT_EQ(decide_cancel_action(CancelPrecheck::Send, true,
                                   kUnansweredCancelSettleSeconds - 1),
              CancelAction::Wait);
}

TEST(CancelDedup, StillOpenAfterTheSettleWindowMeansItWasNeverBuilt)
{
    // [review #273] Recovery needs no escalation switch: the offer is
    // cancelled again by the same path once the wallet has had time.
    EXPECT_EQ(decide_cancel_action(CancelPrecheck::Send, true,
                                   kUnansweredCancelSettleSeconds),
              CancelAction::Send);
}

TEST(CancelDedup, WithoutAnUnansweredCancelTheStatusAloneDecides)
{
    EXPECT_EQ(decide_cancel_action(CancelPrecheck::Send, false, 0),
              CancelAction::Send);
    EXPECT_EQ(decide_cancel_action(CancelPrecheck::LeaveToDetectFills, false, 0),
              CancelAction::Leave);
    EXPECT_EQ(decide_cancel_action(CancelPrecheck::LeaveToDetectFills, true, 999),
              CancelAction::Leave)
        << "being taken outranks a remembered cancel";
}

// -- orphan_sweep.hpp --------------------------------------------------------

TEST(OrphanSweep, AdoptsOnlyAnUntrackedLiveOfferOfAConfiguredPair)
{
    EXPECT_TRUE(sweep_adopts(/*tracked=*/false, /*pending_accept=*/true,
                             /*parses_as_pair=*/true));
    EXPECT_FALSE(sweep_adopts(true, true, true))  << "already tracked";
    EXPECT_FALSE(sweep_adopts(false, false, true)) << "not PENDING_ACCEPT";
    EXPECT_FALSE(sweep_adopts(false, true, false))
        << "an offer of no configured pair may be the operator's own";
}

TEST(OrphanSweep, ReadsOnOnlyThroughFullPagesOfPendingRecords)
{
    EXPECT_TRUE(sweep_reads_next_page(50, 50, true));
    EXPECT_FALSE(sweep_reads_next_page(49, 50, true))  << "short page: the end";
    EXPECT_FALSE(sweep_reads_next_page(50, 50, false)) << "terminal region began";
    EXPECT_FALSE(sweep_reads_next_page(0, 50, true));
}

TEST(OrphanSweep, RunsAtTheFirstBlockThenEveryInterval)
{
    OrphanSweepSchedule s;
    EXPECT_TRUE(s.due(1000));
    s.mark_ran(1000);
    EXPECT_FALSE(s.due(1001));
    EXPECT_FALSE(s.due(1000 + OrphanSweepSchedule::kIntervalBlocks - 1));
    EXPECT_TRUE(s.due(1000 + OrphanSweepSchedule::kIntervalBlocks));
}

TEST(OrphanSweep, ANoAnswerCreateBringsTwoEarlySweeps)
{
    OrphanSweepSchedule s;
    s.mark_ran(1000);
    s.note_no_answer(1003);
    EXPECT_FALSE(s.due(1003));
    EXPECT_TRUE(s.due(1004)) << "first follow-up, +1";
    s.mark_ran(1004);
    EXPECT_FALSE(s.due(1005));
    EXPECT_FALSE(s.due(1007));
    EXPECT_TRUE(s.due(1008)) << "second follow-up, +5: the wallet may still "
                                "have been building the offer at +1";
    s.mark_ran(1008);
    EXPECT_EQ(s.queued_follow_ups(), 0u);
    EXPECT_FALSE(s.due(1009));
}

TEST(OrphanSweep, ALateSweepServesEveryFollowUpDueByThen)
{
    OrphanSweepSchedule s;
    s.mark_ran(1000);
    s.note_no_answer(1001);
    s.mark_ran(1010);  // a skipped Step 8 ran nothing until 1010
    EXPECT_EQ(s.queued_follow_ups(), 0u);
}

TEST(OrphanSweep, FollowUpsAreBounded)
{
    OrphanSweepSchedule s;
    for (int i = 0; i < 1000; ++i) s.note_no_answer(2000);
    EXPECT_LE(s.queued_follow_ups(), OrphanSweepSchedule::kMaxQueued);
}

// -- stuck_tx_verdict.hpp: dead rows -----------------------------------------

TEST(DeadRow, EveryPeerRefusingAsDoubleSpendMakesTheRowDead)
{
    EXPECT_TRUE(row_refused_as_double_spend(1, 1));
    EXPECT_TRUE(row_refused_as_double_spend(3, 3));
}

TEST(DeadRow, OnePeerThatDidNotRefuseKeepsItAlive)
{
    EXPECT_FALSE(row_refused_as_double_spend(3, 2));
    EXPECT_FALSE(row_refused_as_double_spend(0, 0)) << "never sent: no evidence";
}

TEST(DeadRow, ADeadRowSkipsTheBundleTripleButKeepsTheBaseAge)
{
    // A broadcast cancel 700 s old would still be fresh (3x 600 s window) ...
    EXPECT_EQ(classify_stuck_row(false, true, 700, true, 600),
              StuckRowClass::FreshOrUnknown);
    // ... unless every peer said its coin is already spent.
    EXPECT_EQ(classify_stuck_row_seen(false, true, 700, true, 600, true),
              StuckRowClass::PastThreshold);
    EXPECT_EQ(classify_stuck_row_seen(false, true, 600, true, 600, true),
              StuckRowClass::PastThreshold) << "inclusive, like the base rule";
}

TEST(DeadRow, AFreshRefusalAuthorisesNothing)
{
    // [review #273] A reorg can unspend the input: a refusal seconds old is
    // not proof the row is dead.
    EXPECT_EQ(classify_stuck_row_seen(false, true, 5, true, 600, true),
              StuckRowClass::FreshOrUnknown);
    EXPECT_EQ(classify_stuck_row_seen(false, true, 599, false, 600, true),
              StuckRowClass::FreshOrUnknown);
    EXPECT_EQ(classify_stuck_row_seen(false, false, 0, true, 600, true),
              StuckRowClass::FreshOrUnknown) << "an unreadable age stays fresh";
}

TEST(DeadRow, NotDeadMeansTheOldRuleExactly)
{
    for (const std::int64_t age : {0, 599, 600, 1799, 1800, 5000}) {
        for (const bool bundle : {false, true}) {
            EXPECT_EQ(classify_stuck_row_seen(false, true, age, bundle, 600, false),
                      classify_stuck_row(false, true, age, bundle, 600));
        }
    }
    EXPECT_EQ(classify_stuck_row_seen(true, true, 5000, true, 600, true),
              StuckRowClass::Confirmed)
        << "a confirmed row is never stuck";
}

}  // namespace
