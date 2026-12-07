// test_coin_fence.cpp -- [OPTIONS-FENCE] the options sub-account's fence.
//
// rpc/coin_fence.hpp decides; ChiaWalletRPC applies it on every call that
// makes the wallet select coins.  The golden puzzle hashes come from
// chia_wallet_sdk (the options book's own library): Address.decode for the
// options address, cat_puzzle_hash for its CAT wrappings.

#include "xop/execution/coin_manager.hpp"
#include "xop/rpc/chia_rpc.hpp"
#include "xop/rpc/coin_fence.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>

namespace rpc = xop::rpc;
namespace ex  = xop::execution;
using json    = nlohmann::json;

namespace {

// The live options address (config.yaml options.wallet.address).
constexpr const char* kAddress = "xch1kxxd76v9kwsxrcxgndn3mylnxjhd7klgdns7083zjl247ffge32sr5rsy2";
constexpr const char* kPuzzle  = "b18cdf6985b3a061e0c89b671d93f334aedf5be86ce1e79e2297d55f2528cc55";
constexpr const char* kUsdc    = "fa4a180ac326e67ea289b869e3448256f6af05721f7cf934cb9901baa6b7a99d";
constexpr const char* kByc     = "ae1536f56760e471ad85ead45f00d680ff9cca73b8cc3407be778f1c0c606eac";

using Clock = rpc::CoinFence::Clock;

}  // namespace

// -- addresses and puzzle hashes ----------------------------------------------

TEST(CoinFenceAddress, DecodesTheOptionsAddressToItsPuzzleHash)
{
    EXPECT_EQ(rpc::decode_chia_address(kAddress, "xch").value_or(""), kPuzzle);
    std::string upper = kAddress;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    EXPECT_EQ(rpc::decode_chia_address(upper, "xch").value_or(""), kPuzzle);
}

TEST(CoinFenceAddress, RefusesWrongPrefixBadChecksumAndMixedCase)
{
    EXPECT_FALSE(rpc::decode_chia_address(kAddress, "txch"));
    std::string bad = kAddress;
    bad.back() = bad.back() == 'q' ? 'p' : 'q';
    EXPECT_FALSE(rpc::decode_chia_address(bad, "xch"));
    std::string mixed = kAddress;
    mixed[5] = static_cast<char>(std::toupper(static_cast<unsigned char>(mixed[5])));
    EXPECT_FALSE(rpc::decode_chia_address(mixed, "xch"));
    EXPECT_FALSE(rpc::decode_chia_address("", "xch"));
    EXPECT_FALSE(rpc::decode_chia_address("xch1", "xch"));
}

TEST(CoinFenceAddress, CatWrappingsOfTheOptionsAddressMatchTheSdk)
{
    EXPECT_EQ(ex::CoinManager::cat_puzzle_hash(kUsdc, kPuzzle).value_or(""),
              "a93eb5a3508a01554f6e6669c320fb72cb082295fd7f3c455e25bb5ac8d784f0");
    EXPECT_EQ(ex::CoinManager::cat_puzzle_hash(std::string{"0x"} + kByc, std::string{"0x"} + kPuzzle)
                  .value_or(""),
              "0b105798b69d34b73d98a56a7920cda12e968c5dfcf789953e71f60228b9ee44");
    EXPECT_FALSE(ex::CoinManager::cat_puzzle_hash("xch", kPuzzle));
    EXPECT_FALSE(ex::CoinManager::cat_puzzle_hash(kUsdc, "abc"));
    // Around OFFER_MOD it is still the settlement puzzle (test_fill_proof pins DBX).
    EXPECT_EQ(ex::CoinManager::settlement_puzzle_hash(kUsdc).value_or(""),
              "7dd46607faa82c963498f4a270823c9db4ca3c21d76ac4c8773c0b2cbfd8462a");
}

// -- exclusion lists ----------------------------------------------------------

TEST(CoinFenceExclusions, MergeKeepsTheCallersListAndAddsNoDuplicates)
{
    const auto merged = rpc::merge_exclusions({"0xAA", "bb"}, {"aa", "0xcc", "CC"});
    EXPECT_EQ(merged, (std::vector<std::string>{"0xAA", "bb", "0xcc"}));
}

TEST(CoinFenceExclusions, AddExclusionsWritesTheTopLevelCoinSelectionKey)
{
    json payload = {{"offer", "offer1..."}, {"fee", 5}};
    rpc::ChiaWalletRPC::add_exclusions(payload, {});
    EXPECT_FALSE(payload.contains("excluded_coin_ids")) << "nothing to exclude: payload unchanged";

    rpc::ChiaWalletRPC::add_exclusions(payload, {"aa", "0xbb"});
    EXPECT_EQ(payload["excluded_coin_ids"], json::array({"0xaa", "0xbb"}));

    // A caller's own exclusions (the GAS-RESERVE coins) stay.
    json offer = rpc::ChiaWalletRPC::build_create_offer_payload(
        json{{"1", -5}, {"2", 7}}, 0, false, std::nullopt, std::nullopt, {"0xcc"});
    rpc::ChiaWalletRPC::add_exclusions(offer, {"aa", "cc"});
    EXPECT_EQ(offer["excluded_coin_ids"], json::array({"0xcc", "0xaa"}));
}

TEST(CoinFenceExclusions, AddExcludedAmountsWritesTheTopLevelAmountsKey)
{
    json payload = {{"trade_id", "0x01"}, {"fee", 5}, {"secure", true}};
    rpc::ChiaWalletRPC::add_excluded_amounts(payload, {});
    EXPECT_FALSE(payload.contains("excluded_coin_amounts")) << "nothing to exclude: payload unchanged";

    rpc::ChiaWalletRPC::add_excluded_amounts(payload, {500, 250, 500});
    EXPECT_EQ(payload["excluded_coin_amounts"], json::array({500, 250}));
    // Entries already there stay, none twice, and every one is a number.
    rpc::ChiaWalletRPC::add_excluded_amounts(payload, {250, 1000000000000ULL});
    EXPECT_EQ(payload["excluded_coin_amounts"], json::array({500, 250, 1000000000000ULL}));
    for (const auto& amount : payload["excluded_coin_amounts"]) EXPECT_TRUE(amount.is_number_unsigned());
    EXPECT_FALSE(payload.contains("excluded_coin_ids"));
}

TEST(CoinFenceExclusions, FindsFencedCoinsAnOfferLocked)
{
    const std::set<std::string> fenced{kPuzzle};
    const json clean = {{"trade_record",
                         {{"trade_id", "0x01"},
                          {"coins_of_interest",
                           json::array({{{"parent_coin_info", "0x11"},
                                         {"puzzle_hash", "0x3fd2"},
                                         {"amount", 5}}})}}}};
    EXPECT_EQ(rpc::fenced_coins_in_trade_record(clean, fenced), std::vector<std::string>{});

    json dirty = clean;
    dirty["trade_record"]["coins_of_interest"].push_back(
        {{"parent_coin_info", "0x22"}, {"puzzle_hash", std::string{"0x"} + kPuzzle}, {"amount", 7}});
    const auto hits = rpc::fenced_coins_in_trade_record(dirty, fenced);
    ASSERT_TRUE(hits);
    EXPECT_EQ(*hits, std::vector<std::string>{"0x22/7"});

    // A record that does not list its coins cannot be cleared.
    EXPECT_FALSE(rpc::fenced_coins_in_trade_record(json{{"trade_record", {{"trade_id", "0x01"}}}},
                                                   fenced));
    EXPECT_FALSE(rpc::fenced_coins_in_trade_record(json::object(), fenced));
}

// -- the fence's state ----------------------------------------------------------

TEST(CoinFenceState, OffFencesNothing)
{
    const rpc::CoinFence fence;
    EXPECT_FALSE(fence.enabled());
    ASSERT_TRUE(fence.exclusions());
    EXPECT_TRUE(fence.exclusions()->empty());
}

TEST(CoinFenceState, OnIsUnknownUntilRefreshedAndAgainWhenStale)
{
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    const auto t0 = Clock::now();
    EXPECT_FALSE(fence.exclusions(t0)) << "never refreshed: unknown, never empty";

    fence.update({{"aa", kPuzzle, 5}, {"bb", kPuzzle, 7}}, t0);
    ASSERT_TRUE(fence.exclusions(t0 + std::chrono::seconds(30)));
    EXPECT_EQ(*fence.exclusions(t0), (std::vector<std::string>{"aa", "bb"}));
    EXPECT_TRUE(fence.is_fenced_coin("0xAA"));
    EXPECT_FALSE(fence.is_fenced_coin("cc"));

    EXPECT_FALSE(fence.exclusions(t0 + std::chrono::seconds(31))) << "stale";
    const auto snap = fence.snapshot(t0 + std::chrono::seconds(31));
    EXPECT_TRUE(snap.enabled);
    EXPECT_FALSE(snap.fresh);
    EXPECT_EQ(snap.coin_count, 2U);
}

TEST(CoinFenceState, AFailedRefreshForgetsTheOldList)
{
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    fence.update({{"aa", kPuzzle, 5}});
    fence.mark_failed("node unreachable");
    EXPECT_FALSE(fence.exclusions());
    EXPECT_EQ(fence.snapshot().last_error, "node unreachable");
}

TEST(CoinFenceState, OnWithoutAnAddressRefusesEverything)
{
    rpc::CoinFence fence;
    fence.configure({}, std::chrono::seconds(30));
    fence.update({});
    EXPECT_TRUE(fence.enabled());
    EXPECT_FALSE(fence.exclusions()) << "an unreadable address must not read as nothing to fence";
}

TEST(CoinFenceState, EnsureFreshRefreshesOnlyWhenStaleAndNeverThrows)
{
    boost::asio::io_context ioc;
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    int calls = 0;
    fence.set_refresher([&calls]() -> boost::asio::awaitable<std::vector<rpc::FencedCoin>> {
        ++calls;
        co_return std::vector<rpc::FencedCoin>{{"aa", kPuzzle, 5}};
    });
    auto run = [&] {
        auto done = boost::asio::co_spawn(ioc, fence.ensure_fresh(), boost::asio::use_future);
        ioc.restart();
        ioc.run();
        done.get();
    };
    run();
    run();
    EXPECT_EQ(calls, 1) << "fresh: no second refresh";
    ASSERT_TRUE(fence.exclusions());

    fence.set_refresher([]() -> boost::asio::awaitable<std::vector<rpc::FencedCoin>> {
        throw std::runtime_error("node down");
        co_return std::vector<rpc::FencedCoin>{};
    });
    fence.mark_failed("forced");
    run();
    EXPECT_FALSE(fence.exclusions());
    EXPECT_EQ(fence.snapshot().last_error, "node down");
}

// -- every coin-selecting wallet call is fenced (source scan) -----------------

namespace {

std::string read_chia_rpc_cpp()
{
    std::ifstream in(XOP_TESTS_CHIA_RPC_CPP, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

/// The text of the ChiaWalletRPC member defined as `name(`, to its closing
/// brace at column 0.
std::string member(const std::string& src, const std::string& name)
{
    const std::size_t at = src.find("ChiaWalletRPC::" + name + "(");
    if (at == std::string::npos) return {};
    const std::size_t end = src.find("\n}", at);
    return src.substr(at, end == std::string::npos ? std::string::npos : end - at);
}

}  // namespace

TEST(CoinFenceWiring, EveryCoinSelectingWalletCallAsksTheFence)
{
    const std::string src = read_chia_rpc_cpp();
    ASSERT_FALSE(src.empty());
    for (const char* name : {"create_offer", "take_offer", "send_transaction", "split_coins",
                             "select_coins"}) {
        const std::string body = member(src, name);
        ASSERT_FALSE(body.empty()) << name;
        EXPECT_NE(body.find("fence_exclusions("), std::string::npos)
            << "ChiaWalletRPC::" << name << " selects coins and must ask the fence";
    }
    // [CANCEL-FEE] A cancel that pays a fee asks for both of the fence's lists.
    for (const char* name : {"cancel_offer", "cancel_offers"}) {
        const std::string body = member(src, name);
        ASSERT_FALSE(body.empty()) << name;
        EXPECT_NE(body.find("fence_cancel_exclusions("), std::string::npos)
            << "ChiaWalletRPC::" << name << " selects a fee coin and must ask the fence";
    }
    // And the offer is read back for fenced coins after it is made.
    EXPECT_NE(member(src, "create_offer").find("fenced_coins_in_trade_record("), std::string::npos);
}

TEST(CoinFenceWiring, ACancelKeepsItsFeeAndSendsTheFencedXchAmounts)
{
    // [CANCEL-FEE] Chia 2.7.6 picks the XCH coin that pays the fee of an
    // offer of CATs past excluded_coin_ids, but not past excluded_coin_amounts.
    const std::string src = read_chia_rpc_cpp();
    ASSERT_FALSE(src.empty());
    const std::pair<const char*, const char*> cancels[] = {
        {"cancel_offer", "cancel_offer_bodies("},
        {"cancel_offers", "cancel_offers_bodies("},
    };
    for (const auto& [name, bodies] : cancels) {
        const std::string body = member(src, name);
        ASSERT_FALSE(body.empty()) << name;
        EXPECT_NE(body.find("fence_up()"), std::string::npos) << name;
        // Both lists in the first request, neither in the resend
        // (CoinFenceCancelResend drives both).
        EXPECT_NE(body.find(bodies), std::string::npos) << name;
        // No coin outside the fence to pay: sent again without the fee, as before.
        EXPECT_NE(body.find("send_cancel_keeping_fee("), std::string::npos) << name;
        // The answer is read back for coins at the options address.
        EXPECT_NE(body.find("note_fenced_spend("), std::string::npos) << name;
        EXPECT_NE(body.find("kFeeUsedKey"), std::string::npos) << name;
        EXPECT_NE(body.find("sent.fee"), std::string::npos) << name;
    }
    // The lists are read just now: the wallet broadcasts a cancel as it returns.
    const std::string lists = member(src, "fence_cancel_exclusions");
    ASSERT_FALSE(lists.empty());
    EXPECT_NE(lists.find("refresh_now()"), std::string::npos);
    EXPECT_NE(lists.find("cancel_exclusions()"), std::string::npos);
    EXPECT_NE(member(src, "note_fenced_spend").find("fenced_coins_in_transactions("),
              std::string::npos);
    // [FEE-COIN] A CAT coin split still drops its fee while the fence is up.
    EXPECT_NE(member(src, "split_coins").find("fence_up()"), std::string::npos);
    EXPECT_NE(member(src, "split_coins").find("kFeeUsedKey"), std::string::npos);
}

TEST(CoinFenceCancelFee, TheListsCarryTheXchAmountsOfOneList)
{
    const std::string usd_ph = ex::CoinManager::cat_puzzle_hash(kUsdc, kPuzzle).value();
    rpc::CoinFence fence;
    const auto off = fence.cancel_exclusions();
    ASSERT_TRUE(off) << "off: known, and nothing to exclude";
    EXPECT_TRUE(off->coin_ids.empty());
    EXPECT_TRUE(off->xch_amounts.empty());

    fence.configure({kPuzzle, usd_ph}, std::chrono::seconds(30));
    fence.set_assets({{kPuzzle, "xch"}, {usd_ph, std::string{"0x"} + kUsdc}});
    EXPECT_FALSE(fence.cancel_exclusions()) << "on but unknown: the cancel goes without its fee";

    const auto t0 = Clock::now();
    fence.update({{"aa", kPuzzle, 500},
                  {"bb", std::string{"0x"} + kPuzzle, 250},
                  {"cc", kPuzzle, 500},
                  {"dd", usd_ph, 1000}},
                 t0);
    const auto lists = fence.cancel_exclusions(t0);
    ASSERT_TRUE(lists);
    EXPECT_EQ(lists->coin_ids, (std::vector<std::string>{"aa", "bb", "cc", "dd"}));
    EXPECT_EQ(lists->xch_amounts, (std::vector<std::uint64_t>{250, 500}))
        << "each XCH coin's amount once, ascending; a CAT coin never pays an XCH fee";
    EXPECT_FALSE(fence.cancel_exclusions(t0 + std::chrono::seconds(31))) << "stale";
}

TEST(CoinFenceCancelFee, ACoinAtAPuzzleHashHeldAsNoAssetMayBeXch)
{
    const std::string byc_ph = ex::CoinManager::cat_puzzle_hash(kByc, kPuzzle).value();
    rpc::CoinFence fence;
    fence.configure({kPuzzle, byc_ph}, std::chrono::seconds(30));
    fence.set_assets({{byc_ph, kByc}});  // the options address itself is held as nothing
    const auto t0 = Clock::now();
    fence.update({{"aa", kPuzzle, 7}, {"bb", byc_ph, 9}}, t0);
    const auto lists = fence.cancel_exclusions(t0);
    ASSERT_TRUE(lists);
    EXPECT_EQ(lists->xch_amounts, (std::vector<std::uint64_t>{7}));
}

TEST(CoinFenceCancelFee, TheWalletsRefusalsForWantOfACoinAreKnown)
{
    // chia 2.7.6 wallet/coin_selection.py select_coins, verbatim.
    EXPECT_TRUE(rpc::wallet_refused_for_fee_coin(
        "Can't select amount higher than our spendable balance.  Amount: 15000000, spendable: 0"));
    EXPECT_TRUE(rpc::wallet_refused_for_fee_coin(
        "Transaction for 15000000 is greater than max spendable balance in a block of 0. "
        "There may be other transactions pending or our minimum coin amount is too high."));
    EXPECT_TRUE(rpc::wallet_refused_for_fee_coin(
        "Transaction of 15000000 mojo would use more than 500 coins. Try sending a smaller amount"));
    EXPECT_TRUE(rpc::wallet_refused_for_fee_coin(
        "Too many coins are required to make this transaction"));
    EXPECT_TRUE(rpc::wallet_refused_for_fee_coin("insufficient funds in wallet 1"));
    // Anything else is never sent again without the fee.
    EXPECT_FALSE(rpc::wallet_refused_for_fee_coin(
        "Wallet needs to be fully synced before making transactions."));
    EXPECT_FALSE(rpc::wallet_refused_for_fee_coin("Wallet is not connected to any synced peers."));
    EXPECT_FALSE(rpc::wallet_refused_for_fee_coin("RPC returned success=false"));
    EXPECT_FALSE(rpc::wallet_refused_for_fee_coin(""));
}

// -- [CANCEL-FEE] the fee-paying cancel and its one resend (behaviour) --------

namespace {

// chia 2.7.6 wallet/coin_selection.py, verbatim: the wallet's answers when
// no coin it may use can pay the fee.
constexpr const char* kNoCoinForTheFee =
    "Can't select amount higher than our spendable balance.  Amount: 47008550, spendable: 0";
constexpr const char* kNoCoinInABlock =
    "Transaction for 47008550 is greater than max spendable balance in a block of 0. "
    "There may be other transactions pending or our minimum coin amount is too high.";
constexpr const char* kTooManyCoins = "Too many coins are required to make this transaction";

constexpr std::uint64_t kFee = 47008550;

enum class Answer { Ok, Refused, Transport };

/// A scripted wallet: each request takes the next answer of `script`, and a
/// request past its end fails the test (std::out_of_range).  `bodies` keeps
/// every request in the order it was sent.
struct ScriptedWallet {
    explicit ScriptedWallet(std::vector<std::pair<Answer, std::string>> answers)
        : script(std::move(answers))
    {
    }

    std::vector<std::pair<Answer, std::string>> script;
    std::vector<json>                           bodies;

    boost::asio::awaitable<json> operator()(json body)
    {
        bodies.push_back(body);
        const std::pair<Answer, std::string> step = script.at(bodies.size() - 1);
        if (step.first == Answer::Refused) {
            json refusal = {{"success", false}, {"error", step.second}};
            throw rpc::ChiaRPCApplicationError(step.second, refusal);
        }
        if (step.first == Answer::Transport) {
            throw rpc::ChiaRPCTransportError(step.second, 0, CURLE_OPERATION_TIMEDOUT);
        }
        json reply = {{"success", true}};
        reply["request"] = bodies.size();
        co_return reply;
    }
};

/// send_cancel_keeping_fee run to its end; rethrows what it threw.
rpc::CancelSent run_cancel(ScriptedWallet& wallet, const json& with_fee, const json& without_fee,
                     std::uint64_t fee)
{
    boost::asio::io_context ioc;
    auto done = boost::asio::co_spawn(
        ioc, rpc::send_cancel_keeping_fee(wallet, with_fee, without_fee, fee),
        boost::asio::use_future);
    ioc.run();
    return done.get();
}

json request_with_fee()
{
    json body = {{"trade_id", "0xab"}, {"fee", kFee}, {"secure", true}};
    body["excluded_coin_amounts"] = json::array({1000});
    return body;
}

json request_without_fee()
{
    return json{{"trade_id", "0xab"}, {"fee", 0}, {"secure", true}};
}

}  // namespace

TEST(CoinFenceCancelResend, AnAcceptedCancelKeepsItsFeeAndIsSentOnce)
{
    ScriptedWallet wallet{{{Answer::Ok, ""}}};
    const rpc::CancelSent sent = run_cancel(wallet, request_with_fee(), request_without_fee(), kFee);
    ASSERT_EQ(wallet.bodies.size(), 1U);
    EXPECT_EQ(wallet.bodies[0], request_with_fee());
    EXPECT_EQ(sent.fee, kFee);
    EXPECT_TRUE(sent.refusal.empty());
    EXPECT_EQ(sent.reply.value("request", 0), 1);
}

TEST(CoinFenceCancelResend, ARefusalForWantOfACoinSendsItOnceMoreWithoutTheFee)
{
    for (const char* refusal : {kNoCoinForTheFee, kNoCoinInABlock, kTooManyCoins}) {
        ScriptedWallet wallet{{{Answer::Refused, refusal}, {Answer::Ok, ""}}};
        const rpc::CancelSent sent = run_cancel(wallet, request_with_fee(), request_without_fee(), kFee);
        ASSERT_EQ(wallet.bodies.size(), 2U) << refusal;
        EXPECT_EQ(wallet.bodies[0], request_with_fee()) << refusal;
        EXPECT_EQ(wallet.bodies[1], request_without_fee()) << refusal;
        // What it went with, which kFeeUsedKey reports and the fee books take.
        EXPECT_EQ(sent.fee, 0U) << refusal;
        EXPECT_EQ(sent.refusal, refusal);
        EXPECT_EQ(sent.reply.value("request", 0), 2) << refusal;
    }
}

TEST(CoinFenceCancelResend, AnyOtherRefusalIsThrownAndNothingIsSentAgain)
{
    ScriptedWallet wallet{
        {{Answer::Refused, "Wallet needs to be fully synced before making transactions."}}};
    EXPECT_THROW(run_cancel(wallet, request_with_fee(), request_without_fee(), kFee),
                 rpc::ChiaRPCApplicationError);
    EXPECT_EQ(wallet.bodies.size(), 1U);
}

TEST(CoinFenceCancelResend, ATransportFailureIsThrownAndNothingIsSentAgain)
{
    // It may have reached the wallet: a second request could cancel twice.
    ScriptedWallet wallet{{{Answer::Transport, "Operation timed out"}}};
    EXPECT_THROW(run_cancel(wallet, request_with_fee(), request_without_fee(), kFee),
                 rpc::ChiaRPCTransportError);
    EXPECT_EQ(wallet.bodies.size(), 1U);
}

TEST(CoinFenceCancelResend, ARefusedResendIsThrownAndNotSentAThirdTime)
{
    ScriptedWallet wallet{{{Answer::Refused, kNoCoinForTheFee}, {Answer::Refused, kNoCoinForTheFee}}};
    EXPECT_THROW(run_cancel(wallet, request_with_fee(), request_without_fee(), kFee),
                 rpc::ChiaRPCApplicationError);
    EXPECT_EQ(wallet.bodies.size(), 2U);
}

TEST(CoinFenceCancelResend, WithoutAFeeNothingIsSentAgain)
{
    ScriptedWallet wallet{{{Answer::Refused, kNoCoinForTheFee}}};
    EXPECT_THROW(run_cancel(wallet, request_without_fee(), request_without_fee(), 0),
                 rpc::ChiaRPCApplicationError);
    EXPECT_EQ(wallet.bodies.size(), 1U);
}

TEST(CoinFenceCancelResend, BothCancelsSendTheListsFirstAndNeitherAgain)
{
    rpc::CoinFence::CancelExclusions lists;
    lists.coin_ids    = {std::string(64, 'a'), "0x" + std::string(64, 'b')};
    lists.xch_amounts = {1000, 1000000000000};
    const json ids     = json::array({"0x" + std::string(64, 'a'), "0x" + std::string(64, 'b')});
    const json amounts = json::array({1000, 1000000000000});

    // cancel_offer
    {
        const auto bodies = rpc::ChiaWalletRPC::cancel_offer_bodies("0xabc", kFee, true, lists);
        EXPECT_EQ(bodies.with_fee["trade_id"], json("0xabc"));
        EXPECT_EQ(bodies.with_fee["fee"], json(kFee));
        EXPECT_EQ(bodies.with_fee["secure"], json(true));
        EXPECT_EQ(bodies.with_fee["excluded_coin_ids"], ids);
        EXPECT_EQ(bodies.with_fee["excluded_coin_amounts"], amounts);
        EXPECT_EQ(bodies.without_fee, (json{{"trade_id", "0xabc"}, {"fee", 0}, {"secure", true}}));

        ScriptedWallet wallet{{{Answer::Refused, kNoCoinForTheFee}, {Answer::Ok, ""}}};
        const rpc::CancelSent sent = run_cancel(wallet, bodies.with_fee, bodies.without_fee, kFee);
        ASSERT_EQ(wallet.bodies.size(), 2U);
        EXPECT_EQ(wallet.bodies[0], bodies.with_fee);
        EXPECT_EQ(wallet.bodies[1], bodies.without_fee);
        EXPECT_EQ(sent.fee, 0U);
    }
    // cancel_offers
    {
        const auto bodies = rpc::ChiaWalletRPC::cancel_offers_bodies(kFee, true, lists);
        json expected = rpc::make_cancel_offers_request(kFee, true);
        expected["excluded_coin_ids"]     = ids;
        expected["excluded_coin_amounts"] = amounts;
        EXPECT_EQ(bodies.with_fee, expected);
        EXPECT_EQ(bodies.without_fee, rpc::make_cancel_offers_request(0, true));
        EXPECT_FALSE(bodies.without_fee.contains("excluded_coin_ids"));
        EXPECT_FALSE(bodies.without_fee.contains("excluded_coin_amounts"));

        ScriptedWallet wallet{{{Answer::Refused, kNoCoinForTheFee}, {Answer::Ok, ""}}};
        const rpc::CancelSent sent = run_cancel(wallet, bodies.with_fee, bodies.without_fee, kFee);
        ASSERT_EQ(wallet.bodies.size(), 2U);
        EXPECT_EQ(wallet.bodies[0], bodies.with_fee);
        EXPECT_EQ(wallet.bodies[1], bodies.without_fee);
        EXPECT_EQ(wallet.bodies[1]["batch_fee"], json(0));
        EXPECT_EQ(sent.fee, 0U);
    }
}

TEST(CoinFenceCancelFee, TheAnswerIsReadBackForCoinsAtTheOptionsAddress)
{
    const std::set<std::string> fenced{kPuzzle};
    const auto coin = [](const std::string& parent, const std::string& ph, std::uint64_t amount) {
        return json{{"parent_coin_info", parent}, {"puzzle_hash", ph}, {"amount", amount}};
    };
    const std::string mine    = "0x" + std::string(64, 'e');
    const std::string options = std::string{"0x"} + kPuzzle;

    // A cancel of an offer of CATs whose fee a coin of the trading funds paid
    // (chia 2.7.6: the first transaction holds the whole spend bundle, the
    // rest keep their removals).
    json answer = {{"transactions", json::array()}};
    json first  = {{"removals", json::array({coin("0x01", mine, 1000)})},
                   {"spend_bundle",
                    {{"coin_spends", json::array({json{{"coin", coin("0x01", mine, 1000)}},
                                                  json{{"coin", coin("0x02", mine, 40000000)}}})}}}};
    json second = {{"removals", json::array({coin("0x02", mine, 40000000)})},
                   {"spend_bundle", nullptr}};
    answer["transactions"].push_back(first);
    answer["transactions"].push_back(second);
    EXPECT_TRUE(rpc::fenced_coins_in_transactions(answer, fenced).empty());

    // Its fee paid with the options address's XCH: found, once.
    answer["transactions"][0]["spend_bundle"]["coin_spends"][1]["coin"] = coin("0x03", options, 25000000);
    answer["transactions"][1]["removals"][0] = coin("0x03", options, 25000000);
    EXPECT_EQ(rpc::fenced_coins_in_transactions(answer, fenced),
              (std::vector<std::string>{"0x03/25000000"}));

    // An answer that lists no coins says nothing.
    EXPECT_TRUE(rpc::fenced_coins_in_transactions(json{{"success", true}}, fenced).empty());
    EXPECT_TRUE(rpc::fenced_coins_in_transactions(json::array(), fenced).empty());
}

// -- [stage 2] balances leave the sub-account out ---------------------------------

TEST(CoinFenceBalance, HeldIsCountedPerAssetAndUnknownWhenTheFenceIs)
{
    const std::string usd_ph = ex::CoinManager::cat_puzzle_hash(kUsdc, kPuzzle).value();
    rpc::CoinFence fence;
    EXPECT_EQ(fence.held("xch"), (std::pair<std::uint64_t, std::size_t>{0, 0})) << "off: nothing held";

    fence.configure({kPuzzle, usd_ph}, std::chrono::seconds(30));
    fence.set_assets({{kPuzzle, "xch"}, {usd_ph, std::string{"0x"} + kUsdc}});
    EXPECT_FALSE(fence.held("xch")) << "on but unknown";

    fence.update({{"aa", kPuzzle, 500}, {"bb", kPuzzle, 250}, {"cc", usd_ph, 1000}});
    EXPECT_EQ(fence.held("xch"), (std::pair<std::uint64_t, std::size_t>{750, 2}));
    EXPECT_EQ(fence.held(kUsdc), (std::pair<std::uint64_t, std::size_t>{1000, 1}));
    EXPECT_EQ(fence.held(kByc), (std::pair<std::uint64_t, std::size_t>{0, 0}));
}

TEST(CoinFenceBalance, SubtractsTheSubAccountFromEveryFigureNeverBelowZero)
{
    json balance = {{"wallet_id", 1},
                    {"asset_id", nullptr},
                    {"confirmed_wallet_balance", 301764857863909LL},
                    {"unconfirmed_wallet_balance", 301764857863909LL},
                    {"spendable_balance", 1000},
                    {"max_send_amount", 1000},
                    {"unspent_coin_count", 188},
                    {"pending_change", 0}};
    rpc::ChiaWalletRPC::subtract_fenced_balance(balance, 1500, 3);
    EXPECT_EQ(balance["confirmed_wallet_balance"].get<std::int64_t>(), 301764857862409LL);
    EXPECT_EQ(balance["unconfirmed_wallet_balance"].get<std::int64_t>(), 301764857862409LL);
    EXPECT_EQ(balance["spendable_balance"].get<std::int64_t>(), 0) << "clamped";
    EXPECT_EQ(balance["max_send_amount"].get<std::int64_t>(), 0);
    EXPECT_EQ(balance["unspent_coin_count"].get<std::int64_t>(), 185);
    EXPECT_EQ(balance["pending_change"].get<std::int64_t>(), 0) << "untouched";
}

TEST(CoinFenceWiring, BalancesAndSpendableCoinsAskTheFence)
{
    const std::string src = read_chia_rpc_cpp();
    EXPECT_NE(member(src, "get_wallet_balance").find("subtract_fenced_balance("), std::string::npos);
    EXPECT_NE(member(src, "get_wallet_balance").find("CoinFenceUnavailable"), std::string::npos);
    EXPECT_NE(member(src, "get_spendable_coins").find("puzzle_hashes()"), std::string::npos);
}

// -- review of #240 ------------------------------------------------------------------

TEST(CoinFenceWiring, TheRefresherReadsStrictlyAndSendsGetAListReadJustNow)
{
    std::ifstream in(XOP_TESTS_ENGINE_CPP, std::ios::binary);
    std::ostringstream engine;
    engine << in.rdbuf();
    const std::string setup = engine.str().substr(engine.str().find("void Engine::setup_coin_fence()"));
    EXPECT_NE(setup.substr(0, setup.find("\n}")).find("get_unspent_coin_records_strict("),
              std::string::npos)
        << "an unreadable inventory must throw, not read as no coins";

    const std::string src = read_chia_rpc_cpp();
    const std::string fx = member(src, "fence_exclusions");
    EXPECT_NE(fx.find("refresh_now()"), std::string::npos)
        << "non-offer spends cannot be checked afterwards: they need a list read just now";
}

TEST(CoinFenceState, EveryRefreshTellsItsListenerGoodOrFailed)
{
    // [FENCE-AGE 2026-11-28] The engine republishes its gauges from this, so
    // the options book sees each refresh the wallet client makes between
    // heartbeats, and a failure at once.
    boost::asio::io_context ioc;
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    int told = 0;
    bool fresh_when_told = false;
    fence.set_on_refresh([&] {
        ++told;
        fresh_when_told = fence.snapshot().fresh;   // the lock is not held
    });
    bool fail = false;
    fence.set_refresher([&fail]() -> boost::asio::awaitable<std::vector<rpc::FencedCoin>> {
        if (fail) throw std::runtime_error("node down");
        co_return std::vector<rpc::FencedCoin>{{"aa", kPuzzle, 5}};
    });
    auto run = [&](auto awaitable) {
        auto done = boost::asio::co_spawn(ioc, std::move(awaitable), boost::asio::use_future);
        ioc.restart();
        ioc.run();
        done.get();
    };
    run(fence.refresh_now());
    EXPECT_EQ(told, 1);
    EXPECT_TRUE(fresh_when_told);
    run(fence.ensure_fresh());   // fresh: no refresh, nothing to tell
    EXPECT_EQ(told, 1);
    fail = true;
    run(fence.refresh_now());
    EXPECT_EQ(told, 2);
    EXPECT_FALSE(fresh_when_told) << "a failed refresh is told too";
    fence.set_on_refresh({});
    run(fence.refresh_now());
    EXPECT_EQ(told, 2) << "an empty listener is removed";
}

TEST(CoinFenceState, AListenerRemovedDuringARefreshIsNotCalled)
{
    // [review #266] The engine removes its listener (which holds `this`) in
    // its destructor, possibly while the wallet client's refresh of the
    // shared fence is suspended: the refresh must not call it on resuming.
    boost::asio::io_context ioc;
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    int told = 0;
    fence.set_on_refresh([&told] { ++told; });
    boost::asio::steady_timer gate(ioc, boost::asio::steady_timer::time_point::max());
    fence.set_refresher([&gate]() -> boost::asio::awaitable<std::vector<rpc::FencedCoin>> {
        boost::system::error_code ec;
        co_await gate.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        co_return std::vector<rpc::FencedCoin>{{"aa", kPuzzle, 5}};
    });
    auto done = boost::asio::co_spawn(ioc, fence.refresh_now(), boost::asio::use_future);
    ioc.poll();                   // the refresh now waits on the gate
    fence.set_on_refresh({});     // removed while it is suspended
    gate.cancel();                // let it resume
    ioc.restart();
    ioc.run();
    done.get();
    EXPECT_EQ(told, 0) << "a listener removed during the refresh must not run";
    EXPECT_TRUE(fence.snapshot().fresh);
}

TEST(CoinFenceState, RefreshNowIgnoresTheAgeAndRecordsTheWallClock)
{
    boost::asio::io_context ioc;
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    int calls = 0;
    fence.set_refresher([&calls]() -> boost::asio::awaitable<std::vector<rpc::FencedCoin>> {
        ++calls;
        co_return std::vector<rpc::FencedCoin>{{"aa", kPuzzle, 5}};
    });
    for (int i = 0; i < 2; ++i) {
        auto done = boost::asio::co_spawn(ioc, fence.refresh_now(), boost::asio::use_future);
        ioc.restart();
        ioc.run();
        done.get();
    }
    EXPECT_EQ(calls, 2);
    EXPECT_GT(fence.snapshot().refreshed_unix, 1.7e9);
}


// -- [AUTO-FENCE] engine_fence: auto -- the fence follows the options book --------

TEST(CoinFenceAuto, DownFencesNothingAndHoldsNothing)
{
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    fence.update({{"aa", kPuzzle, 5}});
    ASSERT_TRUE(fence.set_active(false));
    EXPECT_TRUE(fence.configured());
    EXPECT_FALSE(fence.enabled());
    ASSERT_TRUE(fence.exclusions()) << "down is known to fence nothing, not unknown";
    EXPECT_TRUE(fence.exclusions()->empty());
    const auto held = fence.held("xch");
    ASSERT_TRUE(held);
    EXPECT_EQ(held->first, 0U);
    EXPECT_FALSE(fence.is_fenced_coin("aa")) << "going down forgets the list";
    const auto snap = fence.snapshot();
    EXPECT_FALSE(snap.enabled);
    EXPECT_FALSE(snap.fresh) << "a fence that is down never reports itself holding";
}

TEST(CoinFenceAuto, GoingUpIsUnknownUntilRefreshedNeverAnOldList)
{
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    fence.update({{"aa", kPuzzle, 5}});
    fence.set_active(false);
    ASSERT_TRUE(fence.set_active(true));
    EXPECT_TRUE(fence.enabled());
    EXPECT_FALSE(fence.exclusions()) << "nothing may spend on a list from before it went down";
    EXPECT_FALSE(fence.held("xch"));
    fence.update({{"bb", kPuzzle, 7}});
    ASSERT_TRUE(fence.exclusions());
    EXPECT_EQ(*fence.exclusions(), (std::vector<std::string>{"bb"}));
}

TEST(CoinFenceAuto, SetActiveSaysWhetherItMovedAndUpIsTheDefault)
{
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    EXPECT_TRUE(fence.active()) << "engine_fence: true never calls set_active";
    EXPECT_FALSE(fence.set_active(true));
    EXPECT_TRUE(fence.set_active(false));
    EXPECT_FALSE(fence.set_active(false));
    EXPECT_FALSE(fence.active());
}

TEST(CoinFenceAuto, ADownFenceDoesNotRefresh)
{
    boost::asio::io_context ioc;
    rpc::CoinFence fence;
    fence.configure({kPuzzle}, std::chrono::seconds(30));
    fence.set_active(false);
    int calls = 0;
    fence.set_refresher([&calls]() -> boost::asio::awaitable<std::vector<rpc::FencedCoin>> {
        ++calls;
        co_return std::vector<rpc::FencedCoin>{};
    });
    auto a = boost::asio::co_spawn(ioc, fence.ensure_fresh(), boost::asio::use_future);
    auto b = boost::asio::co_spawn(ioc, fence.refresh_now(), boost::asio::use_future);
    ioc.run();
    a.get();
    b.get();
    EXPECT_EQ(calls, 0) << "down, the full node is not asked";
}

TEST(CoinFenceWiring, TheEngineFollowsTheOptionsFenceFlag)
{
    std::ifstream in(XOP_TESTS_ENGINE_CPP, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string engine = buffer.str();

    const std::string setup = engine.substr(engine.find("void Engine::setup_coin_fence()"));
    const std::string setup_body = setup.substr(0, setup.find("\n}"));
    EXPECT_NE(setup_body.find("follow_book"), std::string::npos);
    EXPECT_NE(setup_body.find("set_active(false)"), std::string::npos)
        << "auto starts down until the flag is read";

    // (Line endings vary by checkout: look a little way past the assignment.)
    const std::size_t flag_at =
        engine.find("options_fence_flag_path_ = db_dir / \"options_fence.flag\";");
    ASSERT_NE(flag_at, std::string::npos);
    EXPECT_NE(engine.substr(flag_at, 160).find("sync_options_fence_flag();"), std::string::npos)
        << "the flag is read in the constructor, before anything can spend";

    const std::string poll = engine.substr(engine.find("asio::awaitable<void> Engine::poll_loop_coro()"));
    EXPECT_NE(poll.substr(0, poll.find("\n}")).find("sync_options_fence_flag()"), std::string::npos)
        << "the fast poll follows the flag";

    const std::string beat = engine.substr(engine.find("asio::awaitable<void> Engine::on_new_block_coro("));
    const std::string beat_head = beat.substr(0, beat.find("ensure_fresh()"));
    EXPECT_NE(beat_head.find("sync_options_fence_flag()"), std::string::npos)
        << "each heartbeat follows the flag before it refreshes the list";

    const std::string sync = engine.substr(engine.find("bool Engine::sync_options_fence_flag()"));
    EXPECT_NE(sync.substr(0, sync.find("\n}")).find("want = ec ? true : there;"), std::string::npos)
        << "a flag that cannot be read counts as there: the fence fails up";
}


// -- [OPTIONS-CAPITAL] what the fence tells the books ------------------------------

namespace {

double unix_now()
{
    return std::chrono::duration<double>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

using Totals = rpc::CoinFence::Totals;
using Ids = std::vector<std::string>;

/// A fence over the options address in XCH and in wUSDC.b.
struct CapitalFence {
    std::string    usd_ph = ex::CoinManager::cat_puzzle_hash(kUsdc, kPuzzle).value();
    rpc::CoinFence fence;

    CapitalFence()
    {
        fence.configure({kPuzzle, usd_ph}, std::chrono::seconds(30));
        fence.set_assets({{kPuzzle, "xch"}, {usd_ph, std::string{"0x"} + kUsdc}});
    }
};

}  // namespace

TEST(CoinFenceCapital, TheLogBeginsWithTheStateTheFenceIsFoundIn)
{
    CapitalFence f;
    // Until the books ask, nothing is kept: they compare themselves with
    // where they find the fence.
    EXPECT_TRUE(f.fence.transitions().empty());
    EXPECT_TRUE(f.fence.set_active(false));
    EXPECT_TRUE(f.fence.set_active(true));
    EXPECT_TRUE(f.fence.transitions().empty());

    const double before = unix_now();
    f.fence.begin_transitions();
    auto log = f.fence.transitions();
    ASSERT_EQ(log.size(), 1u);
    EXPECT_TRUE(log[0].found);
    EXPECT_TRUE(log[0].up);
    EXPECT_FALSE(log[0].holding) << "up, and not listed yet";
    EXPECT_GE(log[0].at_unix, before);
    EXPECT_GT(log[0].serial, 0u);

    // Its first list is what left the trading funds with it...
    f.fence.update({{"0xAA", kPuzzle, 500}, {"bb", kPuzzle, 250}, {"cc", f.usd_ph, 1000}});
    log = f.fence.transitions();
    ASSERT_EQ(log.size(), 1u);
    ASSERT_TRUE(log[0].holding);
    EXPECT_EQ(log[0].holding->totals, (Totals{{"xch", 750}, {kUsdc, 1000}}));
    EXPECT_EQ(log[0].holding->coin_ids, (Ids{"aa", "bb", "cc"}))
        << "by id: a top-up's own coin can be looked for among them";
    EXPECT_GE(log[0].holding->at_unix, before);
    EXPECT_LE(log[0].holding->at_unix, unix_now());
    // ...and stays as it was then: a top-up that arrives later is not in it,
    // so the event books what left with the fence however late it is written.
    const double listed_at = log[0].holding->at_unix;
    f.fence.update({{"aa", kPuzzle, 500}, {"bb", kPuzzle, 250}, {"cc", f.usd_ph, 1000},
                    {"dd", kPuzzle, 2000}});
    f.fence.mark_failed("node away");
    log = f.fence.transitions();
    ASSERT_TRUE(log[0].holding);
    EXPECT_EQ(log[0].holding->totals, (Totals{{"xch", 750}, {kUsdc, 1000}}));
    EXPECT_EQ(log[0].holding->at_unix, listed_at);

    // Begun after a list was had, the entry has that FIRST list at once.
    f.fence.begin_transitions();
    log = f.fence.transitions();
    ASSERT_EQ(log.size(), 1u);
    ASSERT_TRUE(log[0].holding);
    EXPECT_EQ(log[0].holding->totals, (Totals{{"xch", 750}, {kUsdc, 1000}}));

    // A fence found down has no list: what it returns is asked for when
    // (and if) the books need it.
    CapitalFence down;
    down.fence.set_active(false);
    down.fence.update({{"ee", kPuzzle, 7}});
    down.fence.begin_transitions();
    log = down.fence.transitions();
    ASSERT_EQ(log.size(), 1u);
    EXPECT_TRUE(log[0].found);
    EXPECT_FALSE(log[0].up);
    EXPECT_FALSE(log[0].holding);
    // A list had while the fence is down is not one behind a fence.
    down.fence.update({{"ee", kPuzzle, 7}});
    EXPECT_FALSE(down.fence.transitions()[0].holding);
}

TEST(CoinFenceCapital, EveryChangeIsKeptInOrderWithItsOwnList)
{
    CapitalFence f;
    f.fence.update({{"aa", kPuzzle, 500}});
    f.fence.begin_transitions();

    // Down: the coins of the last list are trading funds again, stamped
    // with the moment the fence went down, not the moment they were listed.
    f.fence.update({{"aa", kPuzzle, 500}, {"cc", f.usd_ph, 1000}});
    const double before_down = unix_now();
    ASSERT_TRUE(f.fence.set_active(false));
    EXPECT_FALSE(f.fence.set_active(false)) << "already down: no change, no entry";
    EXPECT_FALSE(f.fence.is_fenced_coin("aa")) << "the list itself is forgotten, as before";

    // Up again: its first list, which is not the old one.
    ASSERT_TRUE(f.fence.set_active(true));
    auto log = f.fence.transitions();
    ASSERT_EQ(log.size(), 3u);
    EXPECT_FALSE(log[2].holding) << "unknown until listed, never the old count";
    f.fence.update({{"dd", kPuzzle, 2000}});
    f.fence.update({{"dd", kPuzzle, 2000}, {"ee", kPuzzle, 9}});

    // Two changes between two looks are both there, each with its own list:
    // where the fence ended up (up, as it began) would say nothing happened.
    log = f.fence.transitions();
    ASSERT_EQ(log.size(), 3u);
    EXPECT_TRUE(log[0].found);
    EXPECT_TRUE(log[0].up);
    EXPECT_FALSE(log[1].found);
    EXPECT_FALSE(log[1].up);
    ASSERT_TRUE(log[1].holding);
    EXPECT_EQ(log[1].holding->totals, (Totals{{"xch", 500}, {kUsdc, 1000}})) << "the last list";
    EXPECT_EQ(log[1].holding->coin_ids, (Ids{"aa", "cc"}));
    EXPECT_GE(log[1].at_unix, before_down);
    EXPECT_EQ(log[1].holding->at_unix, log[1].at_unix);
    EXPECT_FALSE(log[2].found);
    EXPECT_TRUE(log[2].up);
    ASSERT_TRUE(log[2].holding);
    EXPECT_EQ(log[2].holding->totals, (Totals{{"xch", 2000}, {kUsdc, 0}}))
        << "the first list after it; an asset that holds nothing is there, at nothing";
    EXPECT_LT(log[0].serial, log[1].serial);
    EXPECT_LT(log[1].serial, log[2].serial);

    // An entry goes only when the books say they hold it; the rest is
    // offered again.
    f.fence.acknowledge(log[1].serial);
    log = f.fence.transitions();
    ASSERT_EQ(log.size(), 1u);
    EXPECT_TRUE(log[0].up);
    EXPECT_FALSE(log[0].found);
    f.fence.acknowledge(log[0].serial);
    EXPECT_TRUE(f.fence.transitions().empty());
    f.fence.acknowledge(0);
    f.fence.acknowledge(1'000'000);
    EXPECT_TRUE(f.fence.transitions().empty());

    // A list whose last refresh failed, or that has gone stale, is still the
    // best count of what came back.
    f.fence.mark_failed("node away");
    ASSERT_TRUE(f.fence.set_active(false));
    log = f.fence.transitions();
    ASSERT_EQ(log.size(), 1u);
    ASSERT_TRUE(log[0].holding);
    EXPECT_EQ(log[0].holding->totals, (Totals{{"xch", 2009}, {kUsdc, 0}}));

    // Configured anew, it has no past and keeps nothing until asked again.
    f.fence.configure({kPuzzle}, std::chrono::seconds(30));
    EXPECT_TRUE(f.fence.transitions().empty());
    f.fence.set_active(false);
    EXPECT_TRUE(f.fence.transitions().empty());
}

TEST(CoinFenceCapital, GoingDownKeepsEveryCoinTheListsHadWhileUp)
{
    CapitalFence f;
    f.fence.update({{"aa", kPuzzle, 500}});
    f.fence.begin_transitions();
    const double after_begin = unix_now();
    // A top-up's coin arrives and is listed, then is spent (a mint) before
    // the fence goes down: the last list lacks it, the sightings do not.
    f.fence.update({{"aa", kPuzzle, 500}, {"0xTT", kPuzzle, 1'500'000'000'000}});
    f.fence.update({{"aa", kPuzzle, 500}, {"cc", f.usd_ph, 1000}});
    ASSERT_TRUE(f.fence.set_active(false));
    auto log = f.fence.transitions();
    ASSERT_EQ(log.size(), 2u);
    ASSERT_TRUE(log[1].holding);
    EXPECT_EQ(log[1].holding->coin_ids, (Ids{"aa", "cc"})) << "the last list";
    EXPECT_EQ(log[1].seen, (Ids{"aa", "cc", "tt"})) << "every coin a list had while up, by id";
    EXPECT_GT(log[1].seen_since_unix, 0.0);
    EXPECT_LE(log[1].seen_since_unix, after_begin) << "from the first list of that stretch";
    EXPECT_TRUE(log[0].seen.empty()) << "an entry that is not a lowering has none";

    // A stretch with the fence up begins afresh: what was seen before the
    // fence last went down is not this stretch's.
    ASSERT_TRUE(f.fence.set_active(true));
    const double rise = unix_now();
    f.fence.update({{"dd", kPuzzle, 7}});
    ASSERT_TRUE(f.fence.set_active(false));
    log = f.fence.transitions();
    ASSERT_EQ(log.size(), 4u);
    EXPECT_EQ(log[3].seen, (Ids{"dd"}));
    EXPECT_GE(log[3].seen_since_unix, rise);
    // Up and down with no list in between: nothing was seen, and nothing
    // says since when.
    ASSERT_TRUE(f.fence.set_active(true));
    ASSERT_TRUE(f.fence.set_active(false));
    log = f.fence.transitions();
    EXPECT_TRUE(log.back().seen.empty());
    EXPECT_EQ(log.back().seen_since_unix, 0.0);
    // A list had while down is no sighting.
    f.fence.update({{"ee", kPuzzle, 9}});
    ASSERT_TRUE(f.fence.set_active(true));
    ASSERT_TRUE(f.fence.set_active(false));
    EXPECT_TRUE(f.fence.transitions().back().seen.empty());
}

TEST(CoinFenceCapital, UpAndDownAgainBeforeAnyListIsUnknownNeverZero)
{
    CapitalFence f;
    f.fence.set_active(false);
    f.fence.begin_transitions();
    ASSERT_TRUE(f.fence.set_active(true));
    ASSERT_TRUE(f.fence.set_active(false));
    const auto log = f.fence.transitions();
    ASSERT_EQ(log.size(), 3u);
    EXPECT_TRUE(log[1].up);
    EXPECT_FALSE(log[1].holding) << "no list was had behind it";
    EXPECT_FALSE(log[2].up);
    EXPECT_FALSE(log[2].holding) << "so what came back is not known from a list either";
}

TEST(CoinFenceCapital, TheLogIsBoundedAndStillAlternates)
{
    CapitalFence f;
    f.fence.begin_transitions();
    const std::uint64_t first = f.fence.transitions().front().serial;
    bool up = true;
    for (int i = 0; i < 300; ++i) {
        up = !up;
        ASSERT_TRUE(f.fence.set_active(up));
    }
    const auto log = f.fence.transitions();
    EXPECT_LE(log.size(), 64u);
    ASSERT_GE(log.size(), 3u);
    EXPECT_EQ(log.front().serial, first) << "where the log began is kept";
    EXPECT_TRUE(log.front().found);
    EXPECT_EQ(log.back().up, up) << "and so is where the fence stands now";
    for (std::size_t i = 1; i < log.size(); ++i) {
        EXPECT_NE(log[i].up, log[i - 1].up) << "entry " << i;
        EXPECT_LT(log[i - 1].serial, log[i].serial);
    }
}

TEST(CoinFenceCapital, ListHoldingReadsTheAddressWhateverTheFenceIsDoing)
{
    const std::string usd_ph = ex::CoinManager::cat_puzzle_hash(kUsdc, kPuzzle).value();
    const auto run = [](rpc::CoinFence& fence) {
        boost::asio::io_context ioc;
        auto done = boost::asio::co_spawn(ioc, fence.list_holding(), boost::asio::use_future);
        ioc.run();
        return done.get();
    };
    rpc::CoinFence off;
    EXPECT_FALSE(run(off)) << "not configured: no address to list";

    rpc::CoinFence fence;
    fence.configure({kPuzzle, usd_ph}, std::chrono::seconds(30));
    fence.set_assets({{kPuzzle, "xch"}, {usd_ph, kUsdc}});
    EXPECT_FALSE(run(fence)) << "no refresher installed";

    int calls = 0;
    fence.set_refresher([&]() -> boost::asio::awaitable<std::vector<rpc::FencedCoin>> {
        ++calls;
        co_return std::vector<rpc::FencedCoin>{{"aa", kPuzzle, 500}, {"cc", usd_ph, 1000}};
    });
    fence.set_active(false);
    fence.begin_transitions();
    const double before = unix_now();
    const auto holding = run(fence);
    ASSERT_TRUE(holding) << "a fence that is down can still be asked what is at the address";
    EXPECT_EQ(holding->totals, (Totals{{"xch", 500}, {kUsdc, 1000}}));
    EXPECT_EQ(holding->coin_ids, (Ids{"aa", "cc"}));
    EXPECT_GE(holding->at_unix, before);
    EXPECT_EQ(calls, 1);
    // It changed nothing: still down, still fencing nothing, nothing logged.
    EXPECT_FALSE(fence.enabled());
    ASSERT_TRUE(fence.exclusions());
    EXPECT_TRUE(fence.exclusions()->empty());
    ASSERT_EQ(fence.transitions().size(), 1u);
    EXPECT_FALSE(fence.transitions()[0].holding);

    // Nor is asking a list behind the fence: up, the first refresh still is.
    fence.set_active(true);
    ASSERT_TRUE(run(fence));
    ASSERT_EQ(fence.transitions().size(), 2u);
    EXPECT_FALSE(fence.transitions()[1].holding);
    EXPECT_FALSE(fence.exclusions()) << "still unknown to the spending calls";

    fence.set_refresher([]() -> boost::asio::awaitable<std::vector<rpc::FencedCoin>> {
        throw std::runtime_error("node away");
        co_return std::vector<rpc::FencedCoin>{};
    });
    EXPECT_FALSE(run(fence)) << "unreadable is unknown, not empty";
}
