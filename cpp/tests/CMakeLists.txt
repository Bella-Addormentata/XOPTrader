# =============================================================================
# CMakeLists.txt -- Test build configuration for XOPTrader C++ engine
# =============================================================================
#
# Uses Google Test fetched via FetchContent (no system install required).
#
# Build:
#   cmake -B build -S .. -DXOP_BUILD_TESTS=ON
#   cmake --build build --target xop_tests
#   ctest --test-dir build --output-on-failure
#
# ISO/IEC 27001:2022 -- no secrets or credentials in test infrastructure.
# ISO/IEC 5055       -- deterministic tests; no undefined behaviour.
# =============================================================================

include(FetchContent)

# ---------------------------------------------------------------------------
# Google Test -- fetched at configure time; no system dependency required.
# ---------------------------------------------------------------------------
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
    GIT_SHALLOW    TRUE
)

# Prevent GTest from overriding our compiler/linker settings on Windows.
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

# Suppress GTest installation targets (they pollute our install rules).
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(googletest)

# Third-party: relax strict warning flags for googletest targets so that
# diagnostics inside gtest headers (e.g. -Wdouble-promotion) do not fail
# our build.  First-party targets retain -Werror.
if (NOT MSVC)
    target_compile_options(gtest      PRIVATE -Wno-error -Wno-double-promotion)
    target_compile_options(gtest_main PRIVATE -Wno-error -Wno-double-promotion)
endif()

# ---------------------------------------------------------------------------
# Test executable -- links against the xop_core library and GTest.
# ---------------------------------------------------------------------------
add_executable(xop_tests
    test_database.cpp
    test_avellaneda.cpp
    test_glft.cpp
    test_spread.cpp
    test_inventory.cpp
    test_coin_manager.cpp
    test_volatility.cpp
    test_regime.cpp
    test_competitor_detection.cpp
    test_whale_detection.cpp
    test_advanced_trading.cpp
    test_market_analyzer.cpp
    test_limits.cpp
    test_pace_controller.cpp
    test_pace_wiring.cpp
    test_sizing_wiring.cpp
    test_target_gap.cpp
    test_coin_budget.cpp
    test_ratio_mode.cpp
    test_config.cpp
    test_config_reload.cpp
    test_config_live_apply.cpp
    test_reconcile_verdict.cpp
    test_bbo_sanity.cpp
    test_book_side_quality.cpp
    test_cross_guard.cpp
    test_crossed_book.cpp
    test_denom.cpp
    test_take_sizing.cpp
    test_take_retry.cpp
    test_cancel_retry.cpp
    test_coin_pool_verdict.cpp
    test_tier_gain.cpp
    test_no_loss_floor.cpp
    test_par_anchor.cpp
    test_coingecko_parse.cpp
    test_liquidity.cpp
    test_market_allocator.cpp
    test_fee_tracker.cpp
    test_fee_controller.cpp
    test_pnl_units.cpp
    test_pnl_tracker.cpp
    test_competitiveness_pid.cpp
    test_competitiveness_gate.cpp
    test_spread_mult.cpp
    test_fair_value.cpp
    test_tibetswap.cpp
    test_orderbook_mid.cpp
    test_published_mid.cpp
    test_mid_gate.cpp
    test_peg_registry.cpp
    test_peg_suspension.cpp
    test_revive.cpp
    test_synthetic_price.cpp
    test_depeg_detector.cpp
    test_valuation_authority.cpp
    test_usd_route.cpp
    test_coin_lock_ledger.cpp
    test_exposure_gate.cpp
    test_asset_reserve.cpp
    test_coin_fence.cpp
    test_reservation_offset.cpp
    test_bridge_ingest.cpp
    test_topup_take.cpp
    test_warp_send_guard.cpp
    test_reward_ingest.cpp
    test_maker_fill_legs.cpp
    test_drawdown_breaker.cpp
    test_alert_noise.cpp
    test_unique_request.cpp
    test_widebook_quotes.cpp
    test_watchdog.cpp
    test_height_source.cpp
    test_node_sync_state.cpp
    test_node_requests.cpp
    test_dexie_probe_liveness.cpp
    test_dexie_market_ticker.cpp
    test_raw_ticker_provenance.cpp
    test_selective_repost.cpp
    test_width_floor.cpp
    test_activity_interpolation.cpp
    test_xch_mark_price.cpp
    test_settled_fill.cpp
    test_summary_offer.cpp
    test_options_transfer.cpp
    test_take_settlement.cpp
    test_wallet_poll_throttle.cpp
    test_client_logger.cpp
    test_pid_reachability.cpp
    test_pid_rail_latch.cpp
    test_offer_expiry.cpp
    test_offer_min_input_coin.cpp
    test_wallet_requests.cpp
    test_stuck_tx_verdict.cpp
    test_cancel_dedup.cpp
    test_wallet_circuit.cpp
    test_wallet_sync_watch.cpp
    test_rpc_transport_evidence.cpp
    test_stuck_prune_scope.cpp
    test_shutdown_flag.cpp
    test_cancel_escalation.cpp
    test_fill_proof.cpp
    test_rpc_retry_policy.cpp
    test_price_cancel_replay.cpp
    test_stop_offers_policy.cpp
    test_state_position_truth.cpp
)

target_link_libraries(xop_tests
    PRIVATE
        xop_core
        GTest::gtest
        GTest::gtest_main
)

# Ensure the test binary can find the xop headers.
target_include_directories(xop_tests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

# [PACE round 2] test_pace_wiring.cpp scans the pace glue in engine.cpp, which
# no unit test can construct; test_sizing_wiring.cpp scans Step 7's minimum-size
# and reserve glue, and Step 4's target-gap bid floor, the same way (helpers:
# engine_source_scan.hpp).
target_compile_definitions(xop_tests
    PRIVATE
        XOP_TESTS_ENGINE_CPP="${CMAKE_CURRENT_SOURCE_DIR}/../src/engine.cpp"
        XOP_TESTS_CHIA_RPC_CPP="${CMAKE_CURRENT_SOURCE_DIR}/../src/rpc/chia_rpc.cpp"
        XOP_TESTS_OFFER_MANAGER_CPP="${CMAKE_CURRENT_SOURCE_DIR}/../src/execution/offer_manager.cpp"
)

# Register with CTest so that `ctest` discovers and runs the tests.
include(GoogleTest)
gtest_discover_tests(xop_tests)
