# XOPTrader Full Codebase Review

**Date:** 2026-12-05
**Reviewer:** Claude Code
**Method:** Static review in parallel passes, then a hand check. The repository was split into 71 review areas: 51 slices of the source (engine.cpp alone in nine slices), 9 cross-cutting lenses (engine performance, GUI responsiveness, concurrency, database, security, config consistency, dead code, error handling, and follow-up on earlier reviews) and 11 areas for scripts, tests and build files. Each area was read in full by an independent review pass that recorded the file, lines, evidence, a failure scenario and a fix for every finding. Every critical and high finding was then checked by hand against the code, and a seeded random sample of the medium and low findings was checked the same way. Nothing was built, and nothing was run against the live system. The only live data used was read-only: config.yaml on the trading PC, and table sizes and two query timings taken on a read-only database connection.
**Scope:** `main` at 2cdd529 (v0.10.59). Reviewed: cpp/ (engine, offer manager, execution, strategy, risk, monitoring, data, RPC clients, config, database) and gui/ (entry points, engine bridge and services, Warp, options, Permuto, Circuit and wallet services, Settings, main window and widgets). Not reviewed: scripts, tests, small widgets and build files (see [Coverage](#coverage)).
**Appendices:** [Appendix A: engine and C++ libraries](CODEREVIEW-20261205-ClaudeCode-Full-Codebase-Review-Appendix-A-Engine.md) and [Appendix B: GUI and Python services](CODEREVIEW-20261205-ClaudeCode-Full-Codebase-Review-Appendix-B-GUI.md) list every finding with its file, line and suggested fix. The IDs below (for example `EX3-1`) point into them.

## Original Prompt

> Can you perform a full review of the entire XOPTrader code base. look for errors, things we can improve or clean up, and things that can be sped up. create a review document with your findings and merge it into the code review folder with the other reviews.

---

## Executive Summary

The review recorded **899 distinct findings**. That is 985 before merging 86 duplicates that more than one pass found. By severity: **3 critical, 27 high, 255 medium, 583 low and 31 informational**. By kind: 503 bugs, 258 maintainability and cleanup items, 84 performance items, 24 security items and 30 test gaps.

**How much was checked.** All 43 findings first rated critical or high were checked against the code:

- Every one describes real code behaviour.
- Two pairs turned out to be the same issue found twice.
- Eleven were lowered to medium, because the trigger is rare, the feature is off on the live box, or the effect is display-only.

A seeded random sample of 24 medium and low findings was checked the same way, and all 24 held up (one was a duplicate). The other findings in the appendices come from a single review pass and were not checked; treat their severity as a first estimate.

### Fix first

Most of these are active under the live configuration (config.yaml on the trading PC, read 2026-12-05). The rest put money or a safety control at risk:

| # | ID | Issue | Why now |
|---|----|-------|---------|
| 1 | EX3-1 | The crossed-book taker buys the cheapest ask whenever any bid sits above it. It never compares the ask with fair value and ignores the bid's size. | crossed_book_enabled is on: 10 bps minimum edge, up to 5 base units per take. A small bid above an overpriced ask makes the engine buy above market. |
| 2 | E4-1 | Cross-pair skew has the wrong sign when the shared asset is the other pair's quote. | cross_pair_skew_enabled is on (phi 0.35). BYC/wUSDC.b and XCH/BYC lean the wrong way. |
| 3 | ST2-1 | The tier-0 "1 XCH" minimum is applied in base mojos, so on CAT-base pairs tier 0 takes the whole side pool. | BYC/wUSDC.b and wmilliETH.b/XCH are live CAT-base pairs: the tightest tier carries most of the size. |
| 4 | X6-1 | taker_min_spendable_xch, arb_reserve_coins and cancel_worst_to_free are parsed, shown and documented, but nothing enforces them. | All three are set in the live config. Takes can spend the wallet's XCH down to the cost of the take. |
| 5 | RPC1-1 | With the options fence up, a failed fence refresh refuses every fee-paying cancel of an offer that offers XCH. | The fence is up on the live box. During a node problem, roughly half the book cannot be cancelled. |
| 6 | MN1-1 | The on-chain reconciler drops wallet-CANCELLED offers that the fill check keeps on purpose, so a later take of a still-valid offer is never booked. | Any insecure (local-only) cancel, including emergency_cancel's last resort. |
| 7 | E9-2 | The peg suspension latch lives only in memory; a restart re-enables a depegged wrapper. | Any restart, update or reboot during a depeg. |
| 8 | E8-1 | A wallet outage never raises an alert. | Offers stay takeable while the engine can neither reprice nor cancel them, and nobody is told. |
| 9 | E1-1 | The dead man's switch never retries a failed cancel. | One transient "wallet not synced" refusal leaves the whole book stale for the rest of the stall. |
| 10 | OM1-1 | An offer proven dead while the wallet still says PENDING_CANCEL is re-adopted every heartbeat, so Cancel All never finishes. | The 2026-09-21 shape: a cancel that can never confirm. |
| 11 | GR-1, GR-2 | The GUI's `--dry-run` never reaches the engine, and a dry-run launch kills the live engine first. | Rehearsing a config from the GUI trades it live. |
| 12 | W3-1, W2-1, W1-1 | Warp: every unwrap burn fails after its irreversible step; Sweep then Retry wedges the job; a bridge that mines between two reads is marked failed. | Do not unwrap through Warp until W3-1 is fixed. |

### Themes

1. **Settings and pipelines that do nothing.** Code that is configured, logged and shown in the GUI, but whose result never reaches a decision. Examples: the Step 5 and Step 6 spread adjustments (E3-1, E3-3), the adverse-selection estimator (DT2-1), the taker XCH floor (X6-1), buyer and midpoint recycling (X7-1), the Thompson reset (E3-10), the Wallet tab's Apply (EB-2) and the raw YAML editor (S2-1). The operator's picture of what runs differs from what runs. A cheap guard: a test that fails when a key parsed in config.cpp has no reader anywhere else.
2. **"Safe" fallbacks that fail open.** Several fallbacks are described as conservative but loosen a limit:
   - mark_to_xch values an unpriced CAT at one XCH mojo per CAT mojo, while its comment says that over-values it (RK1-1).
   - Step 9f computes allocation shares over a partial portfolio (E6-2).
   - A suspended par wrapper keeps its $1 carry (E6-1).
   - The Permuto curfew relaxes once its session table runs out (P1-1).
3. **Two copies that drifted apart.**
   - The reconciler and reconcile_offers disagree about CANCELLED (MN1-1).
   - Three HTTP clients carry three copies of the transport with different fixes (RPC2-5).
   - trade_log has two DDLs and two different indexes with the same name (X4-9).
   - Allocation shares are computed in two places (E6-2, E4-5).
   - First-run wallet detection repeats wallet_link's logic with different rules (GR-6).
4. **Units.** Block counts are documented in 52-second blocks but counted in 18.75-second peak heights, so every block-based duration is 2.8 times shorter than the docs say (X6-2). The live loss window of 576 blocks is 3 hours, not 8.3, and the "daily" fee budget resets every 8.7 hours. Mojo units go wrong in the tier-0 floor (ST2-1), wall detection (E3-5, E4-6) and mark_to_xch (RK1-1).
5. **Size of the core.** engine.cpp is 32,400 lines. step_generate_ladder (9885-14223) and step_manage_offers (14224-18446) are about 4,300 lines each, and most of the engine's high findings sit inside them. There, a guard added in one place is undone further down (E5-1), and a stage's output is computed but never consumed (E3-1). Splitting each into named stages with explicit inputs and outputs would make these visible and testable. The E4 and E5 sections of Appendix A suggest cut points.

### Speed-ups

Measured on the trading PC's database (read-only, 2026-12-05): the file is 955 MB, with 939,926 snapshot rows and 2,286 trade_log rows.

| ID | What is slow | Suggested change |
|----|--------------|------------------|
| X2-1 | The Reports query rebuilds a daily XCH/USD average over the whole snapshots table for each of up to 13 statements, every 30 s, even with the Reports page closed. One build took 690 ms on the live DB, so each refresh costs several seconds of DB work. The latest-rate query takes another 265 ms (a full scan plus a sort). | Build the daily rates once per refresh into a temp table, or keep a daily rollup that the engine updates. Refresh only while the Reports page is visible. Serve the latest-rate query from an index. |
| X1-1 | Step 8 cancels and posts pair by pair in one loop. A later pair's stale offers are not even classified until every earlier pair has finished posting, and each posted tier costs several wallet and Dexie round trips. Heartbeats of up to 234 s have been logged. | Two passes: classify and cancel stale offers for every pair, then post. |
| RPC2-1, X1-2 | Dexie calls have no overall deadline. One call can take 123.5 s (four 30 s attempts plus backoff), and Step 1 makes three calls per pair in series. A hung Dexie stalls the heartbeat until the dead man's switch fires. | Cap each call's total time, as the header already promises. After a transport failure, skip the remaining Dexie calls for that heartbeat. Fetch the pairs concurrently. |
| RPC2-2 | get_ticker downloads the whole /v1/markets listing once per pair, every heartbeat. | Fetch it once per heartbeat and look each pair up in it. |
| X1-6 | The XCH balance is read before and after every posted tier, so each post-check is repeated milliseconds later as the next tier's pre-check. | Reuse the post-check reading, and move the pre-check after the local refusals. |
| X1-5 | Every RPC and HTTP request opens a new curl handle, so every wallet call pays a fresh TCP and mutual-TLS handshake. | Keep one handle (or a share handle with a connection cache) per client. |
| X1-7 | Reward ingest reads 200 DBX wallet transactions every heartbeat, even when nothing changed. | Read only when the DBX wallet's height or transaction count moves. |
| E2-4 | A fence refresh against a hung node costs about 124 s and repeats through the heartbeat. | Apply the same once-per-heartbeat transport short-circuit the S46 sweep uses. |
| MN1-6 | reconcile_balances takes about 25 s per pass. | Batch the node queries and drop the duplicate wallet calls. |
| X2-2, X2-3, EB-9 | Stop, Start and Restart wait on the engine process on the GUI thread (up to 45 s), and a metrics probe blocks it every 30 s. | Move the waits and the probe to a worker thread. |
| X2-7, WG4-6, O2-4, MW-15 | GUI timers re-run full-scan queries every 10 s, copy the options database on the GUI thread, and rebuild the chart every tick even when it is hidden. | Refresh only visible pages, and keep DB work off the GUI thread. |
| SV-4 | MetricsService keeps the last 1,000 parsed scrapes (about 65-140 MB) that nothing reads. | Drop the history, or keep only the series the sparklines use. |
| X4-1 | Nothing prunes the database automatically, and the maintenance script that does holds the write lock longer than the engine's 5 s busy timeout (VACUUM, unindexed deletes). | Prune in small batches with an index on created_at. Skip VACUUM while the engine runs, or use incremental vacuum. Then schedule it. |

### Cleanup

- **Dead features and settings.** Remove or finish them:
  - Buyer and midpoint recycling: declared but never implemented, yet enabled in the live config (X7-1).
  - The ArbitrageDetector scans that can never run (X7-7).
  - Unused strategy modules and OfferManager ladder code (X9-11, OM2-12).
  - InventoryTracker's unused APIs (RK1-16).
  - Dead Dexie client methods (RPC2-17).
  - Global depeg settings the engine ignores (ST4-2).
  - Other parsed but unread keys (CF1-2, E1-7).
- **Stale comments and messages.** Many comments describe an earlier design: RK1-1's "conservative" fallback, a peg registry comment that contradicts itself (CF2-15), the Warp sweep docstring (W4-7), the options config docstrings (O2-13) and the breaker alert text below. Where a comment and the code disagree, the appendices name both.
- **One transport, one classifier.** One HTTP transport for the Dexie, CoinGecko and TibetSwap clients (RPC2-5). One offer-status classifier shared by the reconciler and the offer manager (MN1-1).
- **Repository hygiene (listing only, not reviewed in depth).**
  - The repository root tracks scratch files: `_drift_check*.py`, `_q*.py` and their `.out` files, `build_*.txt`, `build_debug.txtmTest-Path`, `ctest_drift.txt`, `test.log`, `test_debug.txt`, `xop_new_test.log` and `Testing/Temporary`.
  - `config.yaml` and `buyer.yaml` are tracked, although each machine has its own copy.
- **Tests.** 30 findings are test gaps. The most useful ones are listed with the bugs they would have caught: a CLVM test for the Warp burn (W3-1) and a role-combination test for the cross-pair skew (E4-1).

---

## Critical (3, all checked)

| # | File | Issue | Fix |
|---|------|-------|-----|
| C1 (GR-1) | gui/main.py:1208-1266; gui/services/engine_bridge.py:388, 1551-1572 | **The GUI's `--dry-run` never reaches the engine.** main.py accepts the flag, shows the "no real orders" banner, and passes the flag only to a log line in `_start_services`. EngineBridge never receives it, and `_start_engine_process` builds the engine's command line with `--config` and `--secrets` only. `initialise()` auto-starts that engine, so a dry-run GUI launches a live engine on whatever config it was given. | Pass dry_run into EngineBridge and add `--dry-run` to the engine's arguments. Refuse to adopt or start a live engine while the GUI is in dry-run mode. Add a test that checks the launched arguments. |
| C2 (MN1-1, also X8-1) | cpp/src/monitoring/on_chain_reconciler.cpp:576-601; cpp/include/xop/monitoring/reconcile_verdict.hpp | **The on-chain reconciler drops CANCELLED offers that the fill check keeps on purpose.** After an insecure (local-only) cancel, the wallet reports CANCELLED but the offer file is still valid on Dexie. detect_fills proves the maker coins unspent and keeps the offer tracked, and reconcile_offers marks it cancel_pending. The reconciler treats every status of 3 or more, except 4, as stale (and classify_direct_lookup maps 3 to Stale), so it removes the offer from State and the engine stamps its offer_log row 'cancelled'. A later take of the still-valid offer moves the coins, but nothing tracks the offer any more, so the fill is never booked. | Only FAILED (5) is stale. Route both reconciler paths through one classifier that agrees with reconcile_offers (CANCELLED and PENDING_CANCEL go to detect_fills). Simpler still: drop the reconciler's offer-removal phase, which reconcile_offers and detect_fills already cover. Update test_reconcile_verdict.cpp. |
| C3 (W3-1) | gui/services/warp/drivers.py:794-806 | **Warp unwrap: the burn CAT spend passes the wrong next_coin_proof.** The burn solution passes `req.burn_cat_coin`, whose puzzle hash is the full CAT puzzle hash. The CAT layer expects the inner puzzle hash there, which the mint path in the same file uses (`Coin(parent, sha256tree(mint_payout_inner), amount)`, 1183-1187). The node rejects every burn bundle after the irreversible cat_spend has already moved the CAT to the burn puzzle. The job then waits in BURNING until its deadline (about 6 h). There is no record of a successful live unwrap. | Build the proof from the inner hash: `Coin(burn_cat_coin.parent_coin_info, sha256tree(burn_inner), burn_cat_coin.amount)`. Add a CLVM test that runs the burn puzzle with the built solution and checks that its announcements match. Until then, do not unwrap through Warp. |

## High (27, all checked)

| # | File | Issue | Fix |
|---|------|-------|-----|
| H1 (EX3-1) | cpp/include/xop/execution/crossed_book.hpp:294-393; cpp/src/engine.cpp:18503-18740 | **Crossed-book taker has no fair-value check.** evaluate_crossed_book takes the highest competing bid and the cheapest ask, and returns Take when (bid − ask) / ask ≥ min_edge_bps. Bids are chosen by price alone, whatever their size. Nothing compares the ask with the engine's fair value or mid, and Step 9c only lifts the ask: it never sells into the bid, so the "instant profit" is never realised and the engine simply buys the ask. Ingest drops only dust and offers more than 10× from the anchor. Live: enabled, 10 bps, 5 base units per take. | Pass in a fair-value reference and take only when the ask is below it by fees plus a margin. Require the bid to be at least the take size. Treat a very large edge as bad data. |
| H2 (E4-1) | cpp/src/engine.cpp:10545-10632 | **Cross-pair skew sign.** For each other pair that shares an asset, the code adds `other_dev` when that pair shares our base and subtracts it when it shares our quote. "Shares our base" is true when the other pair's base or quote is our base. The sign has to depend on the asset's role in both pairs, so two of the four role combinations get the wrong sign. Example: when XCH/BYC is short of BYC, BYC/wUSDC.b tightens its BYC asks and sells the BYC the other pair needs. Live: enabled, phi 0.35. | Move it into a pure helper that sums role_ours(a) × role_other(a) × other_dev over the shared assets (role +1 for base, −1 for quote). Unit-test all four combinations. |
| H3 (ST2-1) | cpp/src/strategy/liquidity.cpp:188-207 | **The tier-0 minimum is in base mojos.** build_raw_ladder raises tier 0 to at least 1e12 mojos, commented as "1 XCH". Both side pools are in base mojos, and for a CAT base (1,000 mojos per token) 1e12 is a billion tokens, so tier 0 becomes the whole side pool while tiers 1..n still take their own fractions. Live on BYC/wUSDC.b and wmilliETH.b/XCH. | Express the floor as an XCH value converted with the pair's price, or apply it only when the base is XCH. Add a test with base_mojos_per_unit = 1000. |
| H4 (X6-1, also CF2-2, X7-2) | cpp/src/config.cpp (parse only); take paths in cpp/src/engine.cpp | **The taker XCH floor and reserves are never enforced.** strategy.taker_min_spendable_xch (live 0.25), strategy.arb_reserve_coins (live 2) and arbitrage.cancel_worst_to_free (live true) are parsed, logged, editable in Settings and documented as guards, but nothing outside config.cpp reads them. Takes are gated only on spendable ≥ cost. | Enforce them in take_offer_guarded, which all five take sites use, or remove them from the config, GUI and docs. |
| H5 (RPC1-1) | cpp/src/rpc/chia_rpc.cpp:1159-1182, 1598-1638 | **A failed fence refresh blocks fee cancels.** With the fence up, cancel_offer keeps the fee for an offer that offers XCH and then asks the fence for its exclusions. fence_exclusions refreshes on the spot, and a failed refresh marks the list unknown, so it throws CoinFenceUnavailable. Any node error therefore turns every fee-paying cancel of an XCH-offering offer (the asks on XCH-base pairs, the bids on wmilliETH.b/XCH) into a refusal, and no caller retries at fee 0. Live: the options fence is up. | On CoinFenceUnavailable, retry the cancel at fee 0, which selects no coin and so needs no exclusions. Alternatively, let cancels use the last good list for a short grace period. |
| H6 (E9-2, also RK2-1) | cpp/include/xop/engine.hpp:1084; cpp/src/engine.cpp:30996-31008, 31458-31613 | **The peg suspension latch is not persisted.** `asset_peg_rt_` is an in-memory map, and the database has nothing for it. The CHANGELOG already records a restart clearing the latch, which re-armed about 10 minutes later. Until it re-arms, Step 8 posts ladders that price the wrapper at par. | Save the latch (asset, block, deviation) to the database or to a file beside peg_reenable.flag when it fires. Load it before the first heartbeat, and delete it on re-enable. |
| H7 (E8-1) | cpp/src/engine.cpp:27688, 29163-29171 | **A wallet outage never raises an alert.** `wallet_connected` comes from `wallet_->is_open()`, which is only the client's open flag, so it stays true while the daemon is down. Opening the wallet circuit logs a warning and sends nothing. WalletUnreachable is raised only on the STOPDRAIN paths. | Derive reachability from the circuit and the transport counters. Send a critical alert when the circuit opens and a notice when it closes. |
| H8 (E1-1) | cpp/src/engine.cpp:1540-1611, 1459-1486, 1720-1727 | **The dead man's switch never retries.** The watchdog fires once per stall. If its cancel fails (for example "wallet needs to be fully synced"), it sets watchdog_cancel_failed_, and nothing retries while the stall lasts. run() also skips its own cancel whenever the watchdog has fired, even when that cancel failed. | Retry on a bounded backoff while the failure flag is set and no newer heartbeat has landed. In run(), skip the cancel only when the watchdog's cancel succeeded. |
| H9 (OM1-1) | cpp/src/execution/offer_manager.cpp:2486-2526; cpp/src/engine.cpp:28940-29010 | **Proven-dead PENDING_CANCEL offers are re-adopted every heartbeat.** detect_fills closes an offer that is dead at depth while the wallet still says PENDING_CANCEL, and adds it to proven_dead_. recheck_terminal checks proven_dead_ only for CONFIRMED. For PENDING_CANCEL it re-adopts the offer and marks it cancel_pending. The S46 intent sweep calls it every heartbeat, and a dead offer's cancel intent is never cleared, so the offer comes back every heartbeat and is closed again. Meanwhile Cancel All's convergence check never sees an empty book. | Check proven_dead_ before the pending branch and return StillTerminal. Drop the cancel intent when an offer is proven dead. |
| H10 (GR-2) | gui/main.py:103-106, 436-480 | **A dry-run launch kills the live engine.** The single-instance cleanup terminates running engines on Windows (engines and GUIs on POSIX) whether or not the new GUI is a dry run. The killed engine gets no cancel and no dead man's switch, so its book rests unmanaged. | During a dry run, kill nothing, and log what was left running. |
| H11 (GR-3) | gui/main.py:1331-1379 | **First run starts trading before the setup wizard is answered.** `_start_services`, which auto-starts the engine, runs before `FirstRunSetupDialog.exec()`. With auto-detected wallet settings, the engine quotes the template pairs while the wizard is still open. | Start services only after the wizard is accepted, or launch with pause.flag until a save confirms the config. |
| H12 (MW-1) | gui/widgets/main_window.py:3776-3852; gui/services/engine_bridge.py:741-770, 1704-1714 | **Stop on an engine this GUI did not launch does nothing, yet shows "Stopped".** For an attached engine, Stop asks to confirm that "Active offers will be cancelled", then calls stop_engine, which returns at once because there is no managed process. The handler flips the window to Stopped anyway. The engine keeps quoting, the status never corrects itself, and Start is enabled. | For an attached engine, write shutdown.flag as the owned path does, or refuse with a message. Change the label only after the engine reports that it stopped. |
| H13 (E5-1) | cpp/src/engine.cpp:17511-17538 | **The fallback bid re-adds a bid the guards rejected.** When every bid has been removed, the fallback picks a tier from the unfiltered ladder, after the model-mid check, the crossing guard and the BBO sanity check rejected it. A crossed bid can be posted. | Pick the fallback from the list that entered the competitiveness guard, and run the cross and BBO checks on it. Test: with every bid crossing and asks off, nothing is posted. |
| H14 (E6-1) | cpp/src/engine.cpp:21551-21572, 22012-22040 | **A suspended par wrapper is still valued at $1.** quote_usd_factor returns 0 for a suspended wrapper instead of falling through to its market price, while quote_usd_factor_is_par still reports par. Equity keeps the wrapper at its $1 carry for as long as the latch holds, and BYC is still valued through the suspended wrapper's par. | Add one "values at par" predicate that is false while the wrapper is suspended, and use it in every quote_usd_factor helper. |
| H15 (E7-1) | cpp/src/engine.cpp:22546-22790 | **Takes never update InventoryTracker.** Settled engine takes are booked in the ledger and in taker_fills, but never applied to inventory_. Inventory ratio, sizing, skew and equity stay off until a restart. TODO S48 left this open because of a blocker that no longer exists. | Apply the base, quote and fee legs to inventory_ once, when book_take reports a new fill, or re-arm the Step 11 reconcile. |
| H16 (E3-1, also X9-4) | cpp/src/engine.cpp:8154-8586, 9123-9394, 10659-10660 | **Step 5 and Step 6 spread adjustments never reach posted prices.** Step 5's defensive multipliers, spread PID, tactician and cap write spread_result, and Step 6 adjusts it, but Step 7 prices and sizes the ladder only from risk_quote and its own schedule. The GUI and logs still report the widened spread as applied. | Either feed Step 5 and 6 into Step 7 (for example as a floor on the half-spread), with a test that a multiplier moves a posted tier, or delete the inert code and its telemetry. |
| H17 (RK1-1) | cpp/src/risk/limits.cpp:951-1009 | **The mark_to_xch fallback undervalues CATs.** Without an XCH rate the function returns the raw balance, treating one CAT mojo (1e-3 token) as one XCH mojo (1e-12 XCH). That undervalues every real CAT by 5 to 9 orders of magnitude, so the CAT cap and concentration checks read close to zero; the comment claims the opposite. Rates come only from real mids, so a pair on a synthetic revive mid since the last restart leaves its CAT unpriced. | Treat an unpriced CAT as unknown: block new risk on it, or use the last persisted rate. Fix the comments. |
| H18 (RPC2-1, also X1-2) | cpp/src/rpc/dexie_client.cpp:436-518; cpp/include/xop/rpc/dexie_client.hpp:63-64 | **Dexie calls have no overall deadline.** Each attempt has a 30 s timeout, and transient errors are retried three times, so one call can take 123.5 s. The header says request_timeout covers the retries. Step 1 makes three calls per pair in series. | Enforce a total deadline per call. After a transport failure, skip the remaining Dexie calls for that heartbeat. |
| H19 (S1-1, also X6-6) | gui/widgets/settings.py:939-967, 1121-1183, 1906-1913, 2948-2970 | **Settings accepts values the engine rejects.** Phi's spin box allows 0 and its tooltip says "0 = no skew", but the engine requires phi > 0. The same goes for gamma, the risk fractions, yz_alpha = 1 and the depeg thresholds. Save does not check them, so one such value makes the engine reject the whole reload, and the engine then fails to start. | Match each widget's range to the parser, and add the missing checks to `_validate`. |
| H20 (S2-1, also S1-5) | gui/widgets/settings.py:5598-5600, 6159-6200 | **Raw YAML editor edits are dropped.** Save starts from the snapshot loaded from disk and merges in the widget values; it never reads the editor text. Edits to keys that have no widget, and deletions, are lost while the page reports a successful save. Examples: offer_fee_mojos (the Fees tooltip sends operators to the editor for it) and warp.enabled. | Give the editor its own validated save of the parsed text, or disable Save while the editor holds unapplied edits and say why. |
| H21 (EB-2) | gui/services/engine_bridge.py:1252-1316 | **The Wallet tab's Apply never reaches the engine.** apply_wallet_allocation_targets writes five strategy keys and reloads only the GUI's own copy. It never writes config_reload.flag, and the config watcher ignores the app's own writes. The engine keeps the old targets until the next Settings save or restart. | Call request_config_reload() after the save. |
| H22 (W1-1) | gui/services/warp/service.py:1544-1548, 3840-3871 | **The bridge poll reads the receipt before the nonce.** When there is no receipt, it reads the account nonce and, if the nonce has moved, fails the job as "consumed by another transaction". If our bridge mines between the two reads, or the load-balanced RPC answers the nonce from a node ahead of the one that answered the receipt, a successful bridge is marked failed, with the message "the USDC deposit is untouched". The relay path reads in the safe order. | Read the nonce first, then re-check every recorded hash's receipt before declaring the nonce consumed. |
| H23 (W2-1) | gui/services/warp/service.py:6096-6130, 4670-4685, 3798-3811 | **Sweep then Retry wedges a failed unwrap.** After an unwrap fails in BURNING, Sweep recovers the toll coin, pins it as the security coin and says "Retry resumes it". It does not: BURNING then waits forever on the spent pinned coin, and the recorded send is not released because it landed. Only Abandon is left, and it strands the burn CAT. With W3-1, every unwrap ends up on this path. | After a sweep, do not offer Retry for an outbound job, or make Retry rebuild from the burn CAT. Fix the status text. |
| H24 (WG4-1) | gui/widgets/options.py:318-365, 470-500; gui/services/options/runner.py:560-578 | **The options mode stays saved as Live after the book is switched off.** The saved mode changes only after a successful start or an explicit Off. Three paths leave the book off while the saved mode stays Live: a refused switch (the old run still finishing its step after 2 s), a change of config path, or a refused restart. The next launch then resumes Live without asking. | Save Off whenever the book ends up off, and confirm before resuming Live at startup. |
| H25 (X1-1) | cpp/src/engine.cpp:15073-18100 | **Step 8 cancels and posts pair by pair.** Stale offers on later pairs wait while earlier pairs post (see Speed-ups). | Cancel for all pairs first, then post. |
| H26 (X2-1, also EB-12, X4-5) | gui/services/database_service.py:967-1307; gui/services/engine_bridge.py:1338-1340 | **The Reports query re-scans the snapshots table about 13 times every 30 s**, even with the page closed (see Speed-ups). | Build the daily rates once per refresh, and refresh only when the page is visible. |
| H27 (X6-2, also S1-8, CF2-1, ST4-9, EH-16, ST3-14) | gui/widgets/settings.py:997, 1209, 2238-2261, 3023; README; config.hpp and config.example.yaml comments | **Block durations are documented at 52 s per block.** Block-count settings are compared with peak heights (4,608 a day, 18.75 s each), but the GUI and docs convert at 52 s. Live values: offer_ttl_blocks 400 is 2.1 h (not 5.8 h), and loss_window_blocks 576 is 3 h (not 8.3 h). The fee budget's 1,662-block window is 8.7 h, so the "daily" budget allows about 2.8 times its nominal daily spend. | Fix the conversions in one shared place. Decide whether the fee window should be 4,608 blocks to match its "daily" name. |

## Lowered to medium on checking (11)

| ID | Issue | Why lowered |
|----|-------|-------------|
| EB-1 | Engine-control flags (pause, cancel all, reload, shutdown) are written beside the GUI's current database rather than the running engine's, after a database or config folder change. Pause then shows Paused while the engine keeps quoting. | Needs database.path or the config folder to change while an engine runs. |
| EB-3 | Realized P&L of pairs quoted in anything but wUSDC, BYC or USDS counts as $0 in every USD P&L figure: dashboard cards, the P&L chart and Reports. | Display only, but it affects two live pairs (XCH/DBX and wmilliETH.b/XCH). |
| E6-2 (also E4-5) | Step 9f allocation shares leave out held assets that have no XCH rate. | Needs a held asset without a rate. |
| E9-1 | The escalated re-cancel under the fence goes out at fee 0 but is counted and booked as paid. | Fee accounting only; the cancel still goes out. |
| DT2-1 | The adverse-selection (PIN) estimator is never fed, so adverse_rate is always 0. | Its only consumer is Step 5, which does not reach posted prices (H16). |
| CW-1 | Key rotation and retired-key recovery leave no room for Base's L1 data fee, so an ETH-only sweep fails. | Only the ETH remainder of a sweep. |
| OM2-1 | Batch posting keeps only the last tier of a merged offer in State, so Step 8 reposts the others every cycle. | batch_offers_enabled is off (by default and live). |
| S2-2 (also S1-2, X6-8) | Any Settings save rewrites page-owned values with the widget's clamped or truncated copy. | Latent: the live values checked are whole numbers. |
| X4-1 | The maintenance script holds the database write lock longer than the engine's 5 s busy timeout. | Not scheduled on the trading PC. |
| X7-1 (also X6-7) | Buyer (Step 9e) and midpoint recycling (Step 9d) are enabled in the config, but neither has an implementation. | Nothing runs, so nothing breaks. The docs and runbook are wrong. |
| P1-1 | Permuto's session table ended on 2026-09-04, so the curfew can no longer ramp down or close the short side before the open. | The contest it was built for ended on 2026-09-04, and there is no recent Permuto activity on the trading PC. Fix this before running it again. |

## Observations from live monitoring

The trading PC was watched read-only while the review ran. Two observations belong here:

1. **The breaker alert says "manual intervention" for a breaker that clears itself.** On 2026-12-04 at 19:07 CT the rolling-window breaker tripped on a market move: a loss of $8.49 over 575 blocks against an $8.33 limit (250 bps of a $333 anchor). It released itself once the window loss fell back under the threshold. The alert says "engine PAUSED. Manual intervention required." (engine.cpp:28201), and the Step 8 log says "no new offers until restart" (comment at 5710-5718). This breaker auto-resumes through risk::evaluate_window_cooldown (28219), so the alert and log should say that it clears on its own.
2. **xchoptions.com refuses some re-listings with HTTP 422.** The error is "The offer has a pair where a number should be a single value" (seen 2026-11-28 on 4 contracts; most of their listings still succeed). Not investigated.

<a id="coverage"></a>

## Coverage

**Reviewed:** 60 of the 71 areas, meaning the 51 source slices and all 9 lenses. The run stopped at a usage limit before the remaining 11:

- Scripts: one-off repair scripts and scripts that change offers or coins (SC1), analysis scripts (SC2), and maintenance, monitoring and helper scripts (SC3).
- Tests: C++ tests (T1-T3), Python GUI tests (T4), Warp, Circuit and consolidation tests (T5), and options and Permuto tests (T6).
- Small widgets: logs, sidebar, tabs, status bar, venue switch, wizard and dialogs (WG5).
- Build, CI, packaging and repository hygiene (RB).

The lenses touched some of these: the database lens read the maintenance scripts, for example. The repository-hygiene notes above come from a file listing, not a review.

**Checked by hand:** all 43 findings first rated critical or high, and a seeded random sample of 24 of the 909 findings first rated medium or low. Everything else in the appendices is one review pass's finding and has not been checked.

**Duplicates:** 86 findings were merged into others. Each merged ID is listed in the appendices under *Also*. Some overlap may remain between findings that describe the same root cause at different sites.
