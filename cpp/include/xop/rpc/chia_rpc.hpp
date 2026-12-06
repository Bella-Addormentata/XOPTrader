/**
 * @file chia_rpc.hpp
 * @brief Chia blockchain RPC clients for Full Node and Wallet interactions.
 *
 * Provides async mTLS-authenticated JSON-RPC communication with the Chia
 * daemon (full node on port 8555, wallet on port 9256). Both client classes
 * inherit from ChiaRPCBase, which owns the SSL context, automatic retry
 * with exponential backoff, and structured error handling.
 *
 * Blocking CURL transfers are dispatched to a dedicated thread pool so that
 * the caller's io_context event loop is never stalled.  Each RPC call creates
 * a per-request CURL easy handle (RAII) for thread safety.
 *
 * Dependencies: libcurl (OpenSSL backend), nlohmann/json, spdlog,
 *               boost::asio (coroutines, thread_pool).
 *
 * Security: mTLS with Chia self-signed certificates.  SSL peer verification
 *           is ON by default when a CA cert path is available, but can be
 *           disabled via config for explicit localhost overrides.
 *           Certificate file contents are never logged.
 *
 * ISO/IEC 27001:2022 -- sensitive material (cert paths) validated before use;
 *                       no secrets written to log sinks.  SSL verification
 *                       enabled by default to prevent MITM on wallet RPC.
 * ISO/IEC 5055       -- defensive null/error checks on every external call;
 *                       per-request CURL handles eliminate shared-state races.
 * ISO/IEC 25000      -- deterministic resource cleanup via RAII; thread pool
 *                       joined on destruction.
 */

#ifndef XOP_RPC_CHIA_RPC_HPP
#define XOP_RPC_CHIA_RPC_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include "xop/rpc/coin_fence.hpp"
#include "xop/rpc/node_requests.hpp"
#include "xop/rpc/transport_evidence.hpp"
#include "xop/rpc/wallet_requests.hpp"

namespace xop::rpc {

// ---------------------------------------------------------------------------
// Forward declarations / type aliases
// ---------------------------------------------------------------------------
using json = nlohmann::json;
namespace asio = boost::asio;
namespace fs   = std::filesystem;

// ---------------------------------------------------------------------------
// Configuration structures
// ---------------------------------------------------------------------------

/**
 * @brief TLS certificate paths for Chia mTLS authentication.
 *
 * Chia generates self-signed certs during node setup.  Typical locations:
 *   ~/.chia/mainnet/config/ssl/full_node/private_full_node.crt
 *   ~/.chia/mainnet/config/ssl/full_node/private_full_node.key
 *   ~/.chia/mainnet/config/ssl/ca/chia_ca.crt
 *
 * All three paths are validated for existence before the CURL handle is
 * configured.  File *contents* are never read into memory by this layer
 * and are never logged.
 */
struct ChiaTLSConfig {
    fs::path cert_path;   ///< Client certificate (.crt / .pem)
    fs::path key_path;    ///< Client private key  (.key / .pem)
    fs::path ca_cert_path; ///< CA certificate for the Chia daemon

    /**
     * @brief Verify that all three files exist on disk.
     * @return true if every path resolves to a regular file.
     */
    [[nodiscard]] bool validate() const noexcept;
};

/**
 * @brief Connection parameters for a single Chia RPC endpoint.
 */
struct ChiaRPCConfig {
    std::string   host{"localhost"};       ///< Hostname / IP address
    std::uint16_t port{0};                 ///< TCP port (8555 / 9256)
    ChiaTLSConfig tls;                     ///< mTLS certificate paths

    /// Maximum duration to wait for a single HTTP round-trip (default 30 s).
    std::chrono::milliseconds request_timeout{30'000};

    /// Number of automatic retries on transient (network / 5xx) errors.
    std::uint32_t max_retries{3};

    /// Initial backoff delay — doubled after each retry (exponential).
    std::chrono::milliseconds retry_base_delay{500};

    /// Enable SSL peer verification (default: true).
    ///
    /// When true and a CA cert path is available in ChiaTLSConfig, the CURL
    /// handle will verify the server certificate against the CA.  This
    /// prevents MITM attacks on the wallet RPC channel.
    ///
    /// Set to false only for explicit localhost/loopback testing scenarios
    /// where the Chia daemon uses self-signed certs without a matching CA.
    ///
    /// ISO/IEC 27001:2022 -- SSL verification is ON by default; disabling
    /// requires an explicit configuration decision logged at warning level.
    bool verify_ssl{true};

    /// Number of threads in the CURL worker pool.  Blocking CURL transfers
    /// are dispatched here so the io_context event loop is never stalled.
    /// Default of 4 handles typical full-node + wallet + retry concurrency.
    std::uint32_t curl_thread_pool_size{4};
};

// ---------------------------------------------------------------------------
// Custom exception hierarchy
// ---------------------------------------------------------------------------

/**
 * @brief Base exception for all Chia RPC errors.
 */
class ChiaRPCError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief The Chia daemon returned {"success": false} (application-level).
 */
class ChiaRPCApplicationError : public ChiaRPCError {
public:
    explicit ChiaRPCApplicationError(const std::string& msg,
                                      json               response);
    [[nodiscard]] const json& response() const noexcept { return response_; }
private:
    json response_;
};

/**
 * @brief Transport-level failure (DNS, TLS handshake, timeout, HTTP 5xx).
 *
 * [review 2026-09-13, round 3] Also a 2xx reply whose body is not valid JSON:
 * curl_code() is then CURLE_OK and http_code() the 2xx status.  That request
 * reached the handler and its answer was lost, which a caller deciding whether
 * a cancel may have run needs to see (rpc::cancel_possibly_submitted).
 */
class ChiaRPCTransportError : public ChiaRPCError {
public:
    explicit ChiaRPCTransportError(const std::string& msg,
                                    long               http_code,
                                    CURLcode           curl_code);
    [[nodiscard]] long     http_code()  const noexcept { return http_code_; }
    [[nodiscard]] CURLcode curl_code()  const noexcept { return curl_code_; }
private:
    long     http_code_;
    CURLcode curl_code_;
};

/**
 * @brief [OPTIONS-FENCE] A coin-selecting call refused before it was sent:
 *        the options sub-account's fence is on and its coin list is not
 *        known, or a new offer locked a fenced coin (rpc/coin_fence.hpp).
 *
 * An application error: nothing reached the wallet as a spend, so every
 * caller's existing "the wallet said no" handling applies, and the wallet
 * circuit (transport failures only) is not tripped.
 */
class CoinFenceUnavailable : public ChiaRPCApplicationError {
public:
    explicit CoinFenceUnavailable(const std::string& msg)
        : ChiaRPCApplicationError(msg, json{{"success", false}, {"error", msg}}) {}
};

/// [CANCEL-FEE 2026-12-05] What a fee-paying cancel sent: the wallet's
/// answer, the fee it went with, and, when that fee is 0, the refusal that
/// made it go without one.
struct CancelSent {
    json          reply;
    std::uint64_t fee{0};
    std::string   refusal;
};

/**
 * @brief [CANCEL-FEE 2026-12-05] Sends `with_fee`; if the wallet refuses it
 *        for want of a coin to pay `fee` (wallet_refused_for_fee_coin), sends
 *        `without_fee` once.
 *
 * `post` takes a request body and returns the wallet's answer, throwing
 * ChiaRPCApplicationError when the wallet refuses.  Any other refusal, a
 * refusal of the resend, and every transport error reach the caller as
 * they were thrown, and nothing is sent a third time.  A refusal comes
 * before anything is signed or pushed (chia 2.7.6: the fee coin is the
 * first thing such a cancel selects, and its action scope pushes only when
 * it exits cleanly), so the resend cannot spend what the first one did.
 * Shared by ChiaWalletRPC::cancel_offer and cancel_offers, and driven
 * directly by test_coin_fence.cpp.
 */
template <class Post>
asio::awaitable<CancelSent> send_cancel_keeping_fee(Post&         post,
                                                    json          with_fee,
                                                    json          without_fee,
                                                    std::uint64_t fee)
{
    CancelSent sent;
    sent.fee    = fee;
    bool resend = false;
    try {
        sent.reply = co_await post(std::move(with_fee));
    } catch (const ChiaRPCApplicationError& e) {
        if (fee == 0U || !wallet_refused_for_fee_coin(e.what())) throw;
        sent.refusal = e.what();
        resend       = true;
    }
    if (resend) {
        sent.fee   = 0;
        sent.reply = co_await post(std::move(without_fee));
    }
    co_return sent;
}

// ---------------------------------------------------------------------------
// Base class -- shared mTLS, HTTP POST, retry logic
// ---------------------------------------------------------------------------

/**
 * @brief Common foundation for all Chia RPC clients.
 *
 * Provides:
 *   - rpc_post()  : async JSON-RPC POST with automatic retry.
 *   - open()      : validate certs and start the CURL thread pool.
 *   - close()     : deterministic cleanup (joins all pool threads).
 *
 * Per-request CURL handles are created and destroyed within each RPC call,
 * providing full thread safety without external synchronisation.  All
 * blocking CURL transfers are dispatched to an internal thread pool via
 * boost::asio::co_spawn so the caller's io_context is never stalled.
 *
 * SSL verification is enabled by default when a CA cert is configured,
 * preventing MITM attacks on the wallet RPC channel.
 *
 * Subclasses add endpoint-specific methods (full-node, wallet).
 *
 * Thread safety: the public interface (rpc_post and derived methods) is
 * safe to call concurrently from multiple coroutines on the same
 * io_context -- each call gets its own CURL handle and response buffer.
 */
class ChiaRPCBase {
public:
    virtual ~ChiaRPCBase();

    // Non-copyable, movable.
    ChiaRPCBase(const ChiaRPCBase&)            = delete;
    ChiaRPCBase& operator=(const ChiaRPCBase&) = delete;
    ChiaRPCBase(ChiaRPCBase&&) noexcept;
    ChiaRPCBase& operator=(ChiaRPCBase&&) noexcept;

    /**
     * @brief Validate certificate paths and start the CURL thread pool.
     *
     * Must be called once before any RPC method.  Re-opening an already-open
     * client is safe (close + re-open).
     *
     * @throws ChiaRPCError if certificate files are missing.
     */
    asio::awaitable<void> open();

    /**
     * @brief Join the thread pool and mark the client as closed.
     *
     * Idempotent -- safe to call on a closed or never-opened client.
     */
    void close() noexcept;

    /**
     * @brief Check whether the client has been opened and not yet closed.
     */
    [[nodiscard]] bool is_open() const noexcept;

    /**
     * @brief How this client's calls have ended so far
     *        (rpc/transport_evidence.hpp).
     *
     * [WALLET-CIRCUIT 2026-09-13] Read by the engine's wallet gate and by
     * OfferManager::detect_fills.  rpc_post updates it once per call, after
     * its co_await on the CURL pool has resumed on the CALLING coroutine's
     * executor -- for the engine that is its io_context, run on one thread (a
     * single ioc_.run() in Engine::run()), so the reads and writes never race.
     * The dead man's switch polls from its own thread through its OWN client
     * and io_context, and never touches these counters.  A client driven
     * from several threads at once would need this synchronised.
     */
    [[nodiscard]] TransportCounters transport_counters() const noexcept
    {
        return transport_;
    }

    /**
     * @brief The per-request timeout this client enforces.
     *
     * [review 2026-09-13, round 2] A caller that must wait out a request
     * which may still be running inside the wallet sizes that wait from the
     * client it sent the request through
     * (execution::wait_after_possibly_submitted_ms), not from a default.
     */
    [[nodiscard]] std::chrono::milliseconds request_timeout() const noexcept
    {
        return config_.request_timeout;
    }

protected:
    /**
     * @brief Construct with an io_context reference and endpoint config.
     * @param ioc  The Boost.Asio io_context that drives async timers.
     * @param cfg  Connection parameters (host, port, TLS, timeouts).
     * @param logger_name  Name for the spdlog logger instance.
     */
    ChiaRPCBase(asio::io_context& ioc,
                ChiaRPCConfig     cfg,
                std::string_view  logger_name);

    /**
     * @brief Execute an async JSON-RPC POST with automatic retry.
     *
     * Serialises @p payload as JSON, POSTs to
     *   https://<host>:<port>/<endpoint>
     * and returns the parsed JSON response body.
     *
     * The blocking CURL transfer is dispatched to the internal thread pool
     * via co_spawn, so the caller's io_context is never blocked.  Each call
     * creates a fresh CURL easy handle (RAII) for thread safety.
     *
     * Retry policy (applied only for transient errors):
     *   - Network errors (CURL codes indicating connection / timeout)
     *   - HTTP 429, 500, 502, 503, 504
     *   - Up to max_retries attempts with exponential backoff.
     *
     * [BULKCANCEL-B 2026-09-13] rpc/rpc_retry_policy.hpp narrows that per
     * endpoint: cancel_offers and cancel_offer are re-sent only after
     * CURLE_COULDNT_CONNECT or CURLE_SSL_CONNECT_ERROR, where the request
     * cannot have reached the handler.  A timeout or a 5xx on either one
     * throws ChiaRPCTransportError from the FIRST attempt.
     *
     * On a non-retryable error, or when retries are exhausted, the
     * appropriate ChiaRPC*Error exception is thrown.
     *
     * @param endpoint  RPC path, e.g. "get_blockchain_state".
     * @param payload   JSON body (may be empty object {}).
     * @return Parsed JSON response.
     */
    asio::awaitable<json> rpc_post(std::string_view endpoint,
                                   const json&      payload = json::object());

    /// Reference to the driving io_context (for timer creation).
    asio::io_context& ioc_;

    /// Endpoint configuration (host, port, TLS, timeouts, retry, SSL).
    ChiaRPCConfig config_;

    /// Per-client spdlog logger.
    std::shared_ptr<spdlog::logger> logger_;

private:
    /**
     * @brief Build the full URL for an RPC endpoint.
     * @param endpoint  Relative path, e.g. "get_blockchain_state".
     * @return Fully-qualified URL including scheme, host, port.
     */
    [[nodiscard]] std::string build_url(std::string_view endpoint) const;

    /**
     * @brief Configure mTLS and SSL verification on a CURL handle.
     *
     * Sets CURLOPT_SSLCERT, CURLOPT_SSLKEY, CURLOPT_CAINFO.
     * SSL peer/host verification is controlled by config_.verify_ssl:
     *   - When true (default): VERIFYPEER=1, VERIFYHOST=2, CAINFO set.
     *   - When false: VERIFYPEER=0, VERIFYHOST=0 (logged at warn level).
     *
     * The caller must materialise the path strings and pass them by
     * const reference so their lifetime spans curl_easy_perform().
     *
     * @param curl      The CURL easy handle to configure.
     * @param cert_str  Materialised cert_path  (must outlive CURL transfer).
     * @param key_str   Materialised key_path   (must outlive CURL transfer).
     * @param ca_str    Materialised ca_cert_path (must outlive CURL transfer).
     *
     * ISO/IEC 27001:2022 -- SSL verification default-on; disabling
     *                       triggers a warning log entry.
     * ISO/IEC 5055       -- CWE-416 use-after-free prevention: path strings
     *                       are accepted by const& from the caller whose
     *                       scope covers the entire CURL transfer.
     */
    void configure_tls(CURL*              curl,
                       const std::string& cert_str,
                       const std::string& key_str,
                       const std::string& ca_str);

    /**
     * @brief Perform a single synchronous CURL transfer (blocking).
     *
     * Creates a per-request CURL easy handle with full mTLS and timeout
     * configuration, executes the transfer, and cleans up the handle.
     * Called from rpc_post() inside the thread pool so the io_context
     * is never blocked.
     *
     * @param url       Full request URL.
     * @param body      JSON-encoded request body string.
     * @param[out] response_body  Buffer for the response.
     * @param[out] http_code      HTTP status code from the server.
     * @return CURLcode indicating transport-level success / failure.
     *
     * ISO/IEC 5055 -- RAII for the CURL handle; all CURL calls checked.
     */
    CURLcode perform_request(const std::string& url,
                             const std::string& body,
                             std::string&       response_body,
                             long&              http_code);

    /**
     * @brief Determine whether a failed request is eligible for retry.
     * @param curl_code  libcurl result code.
     * @param http_code  HTTP status code (0 if transport failed).
     */
    [[nodiscard]] static bool is_transient(CURLcode curl_code,
                                           long     http_code) noexcept;

    /// Thread pool for offloading blocking CURL transfers.
    /// Created in open(), joined and destroyed in close().
    std::unique_ptr<asio::thread_pool> thread_pool_;

    /// True after successful open(), false after close().
    bool open_{false};

    /// [WALLET-CIRCUIT 2026-09-13] How this client's calls ended; see
    /// transport_counters().  Declared after open_ so the move constructor
    /// initialises it last, in declaration order (-Wreorder).
    TransportCounters transport_{};

    /// Fold one call ending into transport_.  rpc_post calls this exactly
    /// once per call that got past its is_open() check, immediately before
    /// it throws or returns.
    void note_call_end(RpcCallEnd end) noexcept
    {
        transport_ = observe_call_end(transport_, end);
    }
};

// ---------------------------------------------------------------------------
// ChiaFullNodeRPC
// ---------------------------------------------------------------------------

/**
 * @brief Async RPC client for the Chia Full Node (default port 8555).
 *
 * Provides coroutine methods for blockchain state queries and coin
 * record lookups required by the market-making engine.
 *
 * All methods require a prior successful call to open().
 */
class ChiaFullNodeRPC final : public ChiaRPCBase {
public:
    /**
     * @param ioc  Boost.Asio io_context.
     * @param cfg  Connection config (port should be 8555 for mainnet).
     */
    ChiaFullNodeRPC(asio::io_context& ioc, ChiaRPCConfig cfg);

    /**
     * @brief Retrieve the peak (highest known) block height.
     * @return Block height as a non-negative integer.
     */
    asio::awaitable<std::int64_t> get_block_height();

    /**
     * @brief Retrieve full blockchain state (sync status, difficulty, etc.).
     * @return Raw JSON response from the node.
     */
    asio::awaitable<json> get_blockchain_state();

    /**
     * @brief Look up coin records matching a puzzle hash.
     *
     * @param puzzle_hash    Hex-encoded puzzle hash (0x prefix optional).
     * @param include_spent  If true, include already-spent coins.
     * @param start_height   Optional lower height bound (inclusive).
     * @param end_height     Optional upper height bound (inclusive).
     * @return Vector of coin-record JSON objects.
     */
    asio::awaitable<std::vector<json>> get_coin_records_by_puzzle_hash(
        const std::string& puzzle_hash,
        bool               include_spent = false,
        std::int64_t       start_height  = 0,
        std::int64_t       end_height    = 0);

    /**
     * @brief [OPTIONS-FENCE] The unspent coin records at `puzzle_hash`, read
     *        strictly: the answer must say success:true and carry a
     *        coin_records array whose every entry has a coin with
     *        parent_coin_info, puzzle_hash and amount.  Anything else throws,
     *        so an unreadable answer is never taken for "no coins there".
     */
    asio::awaitable<std::vector<json>> get_unspent_coin_records_strict(
        const std::string& puzzle_hash);

    /**
     * @brief Estimate the recommended transaction fee based on mempool state.
     *
     * Calls the Chia full-node `get_fee_estimate` RPC endpoint (available
     * since Chia 1.6).  Returns the estimated fee (in mojos per cost unit)
     * for the requested target inclusion time.
     *
     * @param target_time_seconds  Desired inclusion time in seconds
     *                             (e.g. 60 for next ~1 block).
     * @return Estimated fee in mojos.  Returns 0 if the RPC call fails or
     *         the endpoint is not supported by the connected node.
     */
    asio::awaitable<std::uint64_t> get_fee_estimate(
        std::uint64_t target_time_seconds = 60);

    /**
     * @brief [S67] The node's fee RATE for a target inclusion time.
     *
     * Sends get_fee_estimate with an explicit `cost`
     * (rpc::kFeeEstimateReferenceCost) instead of `spend_type:
     * send_xch_transaction`, whose 9.4M-cost answer was 4.5x-22x too small
     * for the cancels and takes it paid for.  The rate does not depend on the
     * cost asked about, so one call serves every action class.  See
     * rpc/node_requests.hpp.
     *
     * @return The parsed reading; `ok` is false when the call failed or the
     *         reply could not be read.  Never throws ChiaRPCError.
     */
    asio::awaitable<FeeEstimateReading> get_fee_rate_estimate(
        std::uint64_t target_time_seconds);

    /**
     * @brief Look up coin records by their coin names (IDs).
     *
     * Batch-validates whether specific coins are spent or unspent on-chain.
     * Useful for on-chain reconciliation: verify that coins backing pending
     * offers have not been spent externally.
     *
     * @param names          Vector of hex-encoded coin names (without 0x prefix).
     * @param include_spent  If true, include already-spent coins.
     * @return Vector of coin-record JSON objects.
     */
    asio::awaitable<std::vector<json>> get_coin_records_by_names(
        const std::vector<std::string>& names,
        bool                            include_spent = true);

    /**
     * @brief [FILL-PROOF review] Coin records of the children of
     * `parent_ids`: every coin they created.
     *
     * The node side of execution::prove_take_from_children(): a take's
     * settlement coin is a child of a maker coin, created and spent in the
     * take block.
     *
     * @param parent_ids     Coin names, hex, with or without 0x.
     * @param include_spent  If true, include already-spent children.
     * @return Vector of coin-record JSON objects, same shape as
     *         get_coin_records_by_names.
     */
    asio::awaitable<std::vector<json>> get_coin_records_by_parent_ids(
        const std::vector<std::string>& parent_ids,
        bool                            include_spent = true);

    /**
     * @brief Retrieve a block record by height.
     *
     * Returns the block record (including header_hash) for the given height.
     * Required to obtain the header_hash for get_additions_and_removals().
     *
     * @param height  Block height to query.
     * @return JSON block_record object, or empty JSON on failure.
     */
    asio::awaitable<json> get_block_record_by_height(std::int64_t height);

    /**
     * @brief Retrieve additions and removals for a specific block.
     *
     * Returns the coins created (additions) and coins spent (removals) in
     * the block identified by header_hash.  Core primitive for on-chain
     * reconciliation: enables detection of fills and fee extraction by
     * examining which coins were consumed and produced.
     *
     * @param header_hash  Hex-encoded header hash (from block record).
     * @return JSON with "additions" and "removals" arrays of coin records.
     */
    asio::awaitable<json> get_additions_and_removals(
        const std::string& header_hash);

    /**
     * @brief Sync flags the node reported on its last blockchain-state
     *        response.
     *
     * [S33 2026-09-05] get_block_height() already fetches
     * get_blockchain_state and discards everything but peak.height --
     * including the node's own `sync` object.  Caching it here lets health
     * reporting tell "reachable" apart from "synced" without paying a
     * second RPC every block: a node that is still catching up answers a
     * peak height quite happily, so connectivity is not synchronisation.
     */
    struct SyncState {
        bool synced{false};   ///< blockchain_state.sync.synced
        bool syncing{false};  ///< blockchain_state.sync.sync_mode
    };

    /// Sync flags from the most recent blockchain-state response.  Both are
    /// false until the node has answered at least once.
    [[nodiscard]] SyncState last_sync_state() const noexcept
    {
        return last_sync_state_;
    }

    /// [S67] The mempool fields of the most recent blockchain-state response
    /// get_block_height() fetched -- the node's own admission floor, read at
    /// no extra RPC, exactly as last_sync_state() is.  `known` stays false
    /// until the node has answered with all of them.
    [[nodiscard]] MempoolState last_mempool_state() const noexcept
    {
        return last_mempool_state_;
    }

private:
    SyncState last_sync_state_{};
    MempoolState last_mempool_state_{};
};

/**
 * @brief Extract the node sync flags from a get_blockchain_state response.
 *
 * [S33 2026-09-05] A missing or non-boolean field leaves the corresponding
 * flag at its @p previous value rather than substituting false: "the node
 * did not say" must never be published as "the node is not syncing".
 */
[[nodiscard]] ChiaFullNodeRPC::SyncState node_sync_from_blockchain_state(
    const json&                resp,
    ChiaFullNodeRPC::SyncState previous = {});

// ---------------------------------------------------------------------------
// ChiaWalletRPC
// ---------------------------------------------------------------------------

/**
 * @brief Async RPC client for the Chia Wallet (default port 9256).
 *
 * Covers all offer-system endpoints (create, take, cancel, list, validate)
 * plus balance and coin-selection helpers needed by the market maker.
 *
 * All methods require a prior successful call to open().
 */
class ChiaWalletRPC final : public ChiaRPCBase {
public:
    /**
     * @param ioc  Boost.Asio io_context.
     * @param cfg  Connection config (port should be 9256 for mainnet).
     */
    ChiaWalletRPC(asio::io_context& ioc, ChiaRPCConfig cfg);

    // -- Wallet info --------------------------------------------------------

    /**
     * @brief Get the balance for a specific wallet.
     * @param wallet_id  Integer wallet identifier (1 = main XCH wallet).
     * @return JSON with confirmed, spendable, pending balances.
     */
    asio::awaitable<json> get_wallet_balance(std::int64_t wallet_id);

    /**
     * @brief Enumerate all wallets known to the running wallet service.
     * @return Vector of wallet-info JSON objects (id, name, type).
     */
    asio::awaitable<std::vector<json>> get_wallets();

    // -- Offer lifecycle ----------------------------------------------------

    /**
     * @brief Create a new offer.
     *
     * @param offer_dict     Map of wallet_id -> mojos (positive = offering,
     *                       negative = requesting). e.g. {1: -100, 2: 50}
     * @param fee            Transaction fee in mojos (default 0).
     * @param validate_only  If true, validate without creating (dry run).
     * @param max_time       Optional ABSOLUTE unix timestamp after which the
     *                       offer is no longer valid.  Omitted from the
     *                       payload entirely when unset, so every existing
     *                       caller sends a byte-identical request.  This is
     *                       the ONLY timelock flag we send -- see
     *                       StrategyConfig::offer_expiry_secs for why
     *                       max_height/min_height/min_time are not.
     * @param min_coin_amount  [MIN-INPUT-COIN] Optional floor, in mojos, on
     *                       the coins the wallet may select.  ONE value
     *                       governs every selection the request makes: the
     *                       offered asset AND, for a CAT-funded offer, the
     *                       XCH fee coin (chia 2.7.4 tx_endpoint /
     *                       TXConfigLoader).  Omitted entirely when unset.
     *                       See execution/offer_min_input_coin.hpp.
     * @return JSON containing "offer" (bech32 text) and "trade_record".
     *         When max_time was sent, trade_record.valid_times.max_time
     *         echoes it back; callers must VERIFY that echo rather than
     *         assume the wallet honoured the request.
     */
    asio::awaitable<json> create_offer(
        const json&    offer_dict,
        std::uint64_t  fee           = 0,
        bool           validate_only = false,
        std::optional<std::uint64_t> max_time = std::nullopt,
        std::optional<std::uint64_t> min_coin_amount = std::nullopt,
        const std::vector<std::string>& excluded_coin_ids = {});

    /**
     * @brief Build the create_offer_for_ids request body.
     *
     * Static and pure so the invariant below is a TEST rather than a
     * comment.  The load-bearing property is negative: this payload must
     * never carry max_height, min_height or min_time.  All three are
     * enforced on-chain, but Chia's reference wallet does not apply them
     * until it submits the spend bundle to the mempool, so a taker using it
     * has the transaction "initiated, but will fail" -- our offers would
     * stay visible on the aggregator and be unfillable by most of the
     * market.  Only max_time is recognised by a reference-wallet taker.
     *
     * @param max_time  Absent leaves the payload byte-identical to the one
     *                  sent before offer expiry existed.
     * @param min_coin_amount  [MIN-INPUT-COIN] Absent leaves the payload
     *                  byte-identical to the one sent before the floor
     *                  existed.  Present, it is written at the TOP LEVEL --
     *                  where chia 2.7.4 reads its coin-selection config --
     *                  and never inside "offer".
     * @param excluded_coin_ids  [GAS-RESERVE] Coins the wallet may not
     *                  select (execution/asset_reserve.hpp).  Empty leaves
     *                  the payload byte-identical; present, written at the
     *                  top level beside min_coin_amount, 0x-prefixed.
     */
    [[nodiscard]] static json build_create_offer_payload(
        const json&    offer_dict,
        std::uint64_t  fee,
        bool           validate_only,
        const std::optional<std::uint64_t>& max_time,
        const std::optional<std::uint64_t>& min_coin_amount = std::nullopt,
        const std::vector<std::string>& excluded_coin_ids = {});

    /**
     * @brief Accept (take) an existing offer.
     *
     * @param offer_text  Bech32-encoded offer string.
     * @param fee         Transaction fee in mojos.
     * @return JSON with the resulting trade_record.
     */
    asio::awaitable<json> take_offer(const std::string& offer_text,
                                     std::uint64_t      fee = 0);

    /**
     * @brief Cancel a single offer by trade ID.
     *
     * @param trade_id  Hex-encoded trade identifier.
     * @param fee       Transaction fee in mojos.
     * @param secure    If true, spend the locked coins on-chain (costs a tx);
     *                  if false, local-only cancellation (free but the offer
     *                  could still be taken by a counterparty who already has
     *                  the offer file).
     * @return JSON confirmation.
     */
    asio::awaitable<json> cancel_offer(const std::string& trade_id,
                                       std::uint64_t      fee    = 0,
                                       bool               secure = true);

    /**
     * @brief Cancel ALL outstanding offers.
     *
     * [BULKCANCEL 2026-09-11] Sends cancel_all:true and passes the fee as
     * batch_fee, which is what the handler actually reads.  See
     * rpc/wallet_requests.hpp for the defect this replaced.
     *
     * @param batch_fee  Fee in mojos charged ONCE PER BATCH of
     *                   kCancelOffersSingleBatchSize offers -- NOT once per
     *                   call.  [BULKCANCEL-B 2026-09-13] Any book up to that
     *                   size is ONE batch, and so one fee.
     *
     *                   [review 2026-09-12] A caller that reserves XCH for
     *                   this must reserve ONE WHOLE FEE-BEARING COIN PER
     *                   BATCH -- not batch_fee * batches, which an earlier
     *                   revision of this line recommended.  Each batch is its
     *                   own spend bundle (chia 2.7.4 registers cancel_offers
     *                   with auto_merge_spends=False), so the change from one
     *                   cannot fund the next.  Reserving the combined AMOUNT
     *                   models one coin for the lot and undercounts the locks
     *                   -- the 2026-08-23 zero-spendable shape.  A batch that
     *                   funds its fee from the free pool picks that coin
     *                   blind to the other batches, which is why a sweep goes
     *                   out as one batch (rpc/wallet_requests.hpp).
     *
     *                   Use execution::reserve_bulk_cancel (a loop of
     *                   single-fee note_lock()s, with a >= 1 batch clamp);
     *                   see OfferManager::cancel_offers_charged, and
     *                   CoinLockLedgerTest.BulkCancelReservesOneFeeCoinFor
     *                   TheSingleBatch, which pins it explicitly.
     * @param secure     On-chain vs local-only cancellation.
     * @return JSON confirmation.
     */
    asio::awaitable<json> cancel_offers(std::uint64_t batch_fee = 0,
                                        bool          secure    = true);

    /**
     * @brief Retrieve a single offer/trade record by trade ID.
     *
     * @param trade_id       Hex-encoded trade identifier.
     * @param file_contents  If true, include the raw offer bech32 text.
     * @return Offer/trade-record JSON object.
     */
    asio::awaitable<json> get_offer(const std::string& trade_id,
                                    bool               file_contents = false);

    /**
     * @brief [FILL-PROOF 2026-09-23] Coin records for `names` from the
     * wallet's own coin store, spent coins included.
     *
     * The fallback source of execution::prove_fill() when the engine does not
     * trust its full node.  The wallet refuses (an RPC error) unless it is
     * synced -- allow_unsynced is never sent -- which is the point: its
     * store is incomplete mid-resync, exactly when it mislabelled dead
     * offers CONFIRMED on 2026-09-22.  It also refuses when any of `names`
     * is not in its store (Chia 2.7.4 wallet_rpc_api: "Coin ID's: [...] not
     * found.").
     *
     * @param names  Coin names, hex, with or without 0x.
     * @return The records array, same shape as the full node's.
     */
    asio::awaitable<std::vector<json>> get_coin_records_by_names(
        const std::vector<std::string>& names);

    /**
     * @brief [FILL-PROOF review] Our coins confirmed at exactly `height`
     * whose amount is one of `amounts`, from the wallet's own store
     * (get_coin_records, confirmed_range [height, height], amount_filter
     * include).
     *
     * The wallet side of execution::prove_take_from_payments(): a take pays
     * each requested amount to us in the take block.  Unlike
     * get_coin_records_by_names the endpoint has no sync check, so only call
     * it right after a synced answer.
     *
     * @return The records array: flat wallet records (parent_coin_info,
     *         puzzle_hash, amount, confirmed_height, spent_height, ...).
     */
    asio::awaitable<std::vector<json>> get_coin_records_at_height(
        std::uint64_t                     height,
        const std::vector<std::uint64_t>& amounts);

    /**
     * @brief [TAKE-SETTLE 2026-11-24] The wallet's takes of ours -- other
     * makers' offers we accepted (exclude_my_offers) -- rows @p start to
     * @p end, newest confirmation first (the default CONFIRMED_AT_HEIGHT
     * order, which sorts pending ones last).  With @p include_completed false,
     * only the ones still pending.
     *
     * The missed-take sweep's source (execution/take_settlement.hpp).
     *
     * @return The trade records, as get_all_offers returns them.
     */
    asio::awaitable<std::vector<json>> get_recent_takes(std::int64_t start,
                                                        std::int64_t end,
                                                        bool include_completed = true);

    /**
     * @brief [TAKE-SETTLE 2026-11-24] Our coins confirmed from `start` to
     * `stop` (inclusive) whose amount is one of `amounts`, from the wallet's
     * own store -- get_coin_records_at_height over a range, for a take's
     * payment that may land a block after the trade's confirmed_at_index.
     * Same caveats: no sync check, so call it right after a synced answer.
     */
    asio::awaitable<std::vector<json>> get_coin_records_in_range(
        std::uint64_t                     start,
        std::uint64_t                     stop,
        const std::vector<std::uint64_t>& amounts);

    /**
     * @brief Retrieve offers with pagination.
     *
     * [WALLET-LOAD 2026-08-04] Verified against docs.chia.net offer-rpc
     * and chia-blockchain trade_store.py: start/end are array INDICES
     * (start inclusive, end exclusive), NOT block heights.  sort_key
     * controls the ordering:
     *   - "" (omitted) / "CONFIRMED_AT_HEIGHT": ORDER BY
     *     confirmed_at_index DESC -- pending offers (index 0) sort LAST.
     *   - "RELEVANCE": pending statuses first, then created_at_time DESC.
     * reverse=true inverts the chosen ordering.
     *
     * @param start          Starting index (0-based, inclusive).
     * @param end            Ending index (exclusive).
     * @param file_contents  If true, include the raw offer bech32 text.
     * @param include_completed  If true, completed offers are included.
     * @param sort_key       "" = wallet default; "RELEVANCE" or
     *                       "CONFIRMED_AT_HEIGHT" otherwise.
     * @param reverse        Reverse the sort order.
     * @return Vector of offer/trade-record JSON objects.
     */
    asio::awaitable<std::vector<json>> get_all_offers(
        std::int64_t start             = 0,
        std::int64_t end               = 10,
        bool         file_contents     = false,
        bool         include_completed = true,
        const std::string& sort_key    = {},
        bool         reverse           = false);

    /**
     * @brief Retrieve the wallet's synced block height.
     *
     * Calls the Chia wallet RPC "get_height_info" endpoint.  In wallet-only
     * mode this replaces the full-node's get_block_height() call.  The wallet
     * service tracks block height from its peer connections even when no
     * local full node is running.
     *
     * @return The wallet's current synced block height.
     * @throws ChiaRPCError on transport or application-level failure.
     */
    asio::awaitable<std::int64_t> get_height_info();

    /**
     * @brief What a connected full-node peer says the chain clock at
     *        @p height is.
     *
     * [S70 2026-09-20] Calls the wallet RPC "get_timestamp_for_height": the
     * timestamp of the latest TRANSACTION block at or before @p height --
     * the value consensus compares an offer's max_time with.  Read-only.
     * Payload and parsing are pinned in rpc/wallet_requests.hpp.
     *
     * [review #164 2026-09-21] NOT a local computation and NOT validated.
     * The wallet forwards this to whichever full-node peer answers first, in
     * chia's UNANCHORED mode (no expected_header_hash), so the number is that
     * peer's assertion about a header block.  Any caller acting irreversibly
     * on it must first establish get_full_node_peer_census().
     *
     * @return The timestamp, or 0 when the response carries none.
     * @throws ChiaRPCError on transport or application-level failure.
     */
    asio::awaitable<std::uint64_t> get_timestamp_for_height(std::int64_t height);

    /**
     * @brief Which full nodes this wallet is connected to.
     *
     * [review #164 2026-09-21] Calls the shared RPC "get_connections" with
     * node_type = FULL_NODE and censuses the answer, so a caller can tell
     * whether a get_timestamp_for_height answer could only have come from a
     * full node on this host.  Read-only; nothing here opens or closes a
     * connection.  Parsing is pinned in rpc/wallet_requests.hpp.
     *
     * @return The census; `readable` is false when the response could not be
     *         fully accounted for, which callers must treat as "do not act".
     * @throws ChiaRPCError on transport or application-level failure.
     */
    asio::awaitable<FullNodePeerCensus> get_full_node_peer_census();

    /**
     * @brief Retrieve the wallet's sync status.
     *
     * Calls the Chia wallet RPC "get_sync_status" endpoint.  Returns the
     * raw JSON containing "syncing" and "synced" boolean fields.
     *
     * @return JSON with sync status information.
     */
    asio::awaitable<json> get_sync_status();

    /**
     * @brief Check whether an offer is still valid (coins unspent).
     *
     * @param offer  Bech32-encoded offer string.
     * @return true if the offer can still be taken.
     */
    asio::awaitable<bool> check_offer_validity(const std::string& offer);

    // -- Coin selection -----------------------------------------------------

    /**
     * @brief Select a set of coins summing to at least @p amount.
     *
     * @param wallet_id        Target wallet.
     * @param amount           Minimum total in mojos.
     * @param min_coin_amount  Ignore coins smaller than this (mojos).
     * @return Vector of coin JSON objects.
     */
    asio::awaitable<std::vector<json>> select_coins(
        std::int64_t  wallet_id,
        std::uint64_t amount,
        std::uint64_t min_coin_amount = 0);

    /**
     * @brief List all spendable (unconfirmed-excluded) coins for a wallet.
     *
     * @param wallet_id  Target wallet.
     * @return Vector of coin JSON objects.
     */
    asio::awaitable<std::vector<json>> get_spendable_coins(
        std::int64_t wallet_id);

    // -- Transaction sending -------------------------------------------------

    /**
     * @brief Send XCH to a target address (self-send for coin splitting).
     *
     * Wraps the Chia wallet RPC "send_transaction" endpoint.  The caller
     * provides pre-built parameters including wallet_id, amount, address,
     * and fee.  Returns the full JSON response containing "transaction_id"
     * and "transaction" on success.
     *
     * @param params  JSON with keys: wallet_id, amount, address, fee.
     * @return JSON response from the Chia wallet daemon.
     * @throws ChiaRPCError on transport or application-level failure.
     *
     * ISO/IEC 5055 -- all error paths throw; caller must handle exceptions.
     */
    asio::awaitable<json> send_transaction(const json& params);

    /**
     * @brief Split a single coin into multiple smaller coins atomically.
     *
     * Wraps the Chia wallet RPC "split_coins" endpoint.  Creates
     * number_of_coins new outputs of amount_per_coin mojos each from
     * the specified target coin, all in a single spend bundle (one block,
     * one fee).  Any remainder is returned as a change coin.
     *
     * @param wallet_id       Wallet identifier (1 = main XCH wallet).
     * @param target_coin_id  Hex coin ID (with or without 0x prefix) to split.
     * @param number_of_coins Number of new coins to create (max 500).
     * @param amount_per_coin Denomination of each new coin in mojos.
     * @param fee             Transaction fee in mojos.
     * @return JSON response from the Chia wallet daemon.
     * @throws ChiaRPCError on transport or application-level failure.
     */
    asio::awaitable<json> split_coins(
        std::int64_t       wallet_id,
        const std::string& target_coin_id,
        int                number_of_coins,
        std::int64_t       amount_per_coin,
        std::int64_t       fee);

    // -- Address management -------------------------------------------------

    /**
     * @brief Get a receive address for a wallet (for self-send splits).
     *
     * Wraps the Chia wallet RPC "get_next_address" endpoint.  When
     * new_address is false, returns the current unused address without
     * generating a new derivation.
     *
     * @param wallet_id    Target wallet ID.
     * @param new_address  If true, derive a fresh address.
     * @return bech32m address string.
     * @throws ChiaRPCError on transport or application-level failure.
     */
    asio::awaitable<std::string> get_next_address(
        std::int64_t wallet_id,
        bool         new_address = false);

    // -- Stuck transaction management ---------------------------------------

    /**
     * @brief Delete all unconfirmed (stuck) transactions for a wallet.
     *
     * Wraps the Chia wallet RPC "delete_unconfirmed_transactions" endpoint.
     * This clears transactions that were created locally but never broadcast
     * or confirmed on-chain (e.g. due to coin double-spend conflicts).
     *
     * @param wallet_id  Target wallet ID.
     * @return JSON confirmation from the wallet daemon.
     * @throws ChiaRPCError on transport or application-level failure.
     */
    asio::awaitable<json> delete_unconfirmed_transactions(
        std::int64_t wallet_id);

    /**
     * @brief Retrieve recent transactions for a wallet.
     *
     * Wraps the Chia wallet RPC "get_transactions" endpoint with
     * sort_key RELEVANCE and reverse=FALSE, which orders UNCONFIRMED rows
     * first and then confirmed rows NEWEST first.  Both consumers depend on
     * that: the stuck-transaction pruner reads only unconfirmed rows, and
     * the reward scan wants recent ones.  See rpc/wallet_requests.hpp.
     *
     * @param wallet_id  Target wallet ID.
     * @param start      Starting index (0-based).
     * @param end        Ending index (exclusive).
     * @return Vector of transaction JSON objects.
     * @throws ChiaRPCError on transport or application-level failure.
     */
    asio::awaitable<std::vector<json>> get_transactions(
        std::int64_t wallet_id,
        std::int64_t start = 0,
        std::int64_t end   = 50);

    /**
     * @brief The wallet's record of one transaction.
     *
     * Wraps the Chia wallet RPC "get_transaction" endpoint.  Read-only: it
     * selects no coins, so the options fence does not come into it.
     *
     * @param transaction_id  The id the wallet gave when it was sent.
     * @return The `transaction` object of the answer (a TransactionRecord:
     *         `confirmed`, `confirmed_at_height`, `additions`, ...).
     * @throws ChiaRPCError on transport or application-level failure (a
     *         transaction the wallet does not know is one), or when the
     *         answer carries no transaction object.
     */
    asio::awaitable<json> get_transaction(const std::string& transaction_id);

    // -- [OPTIONS-FENCE] ------------------------------------------------------

    /**
     * @brief Install the options sub-account's fence (rpc/coin_fence.hpp).
     *
     * From then on every call that makes the wallet select coins --
     * create_offer, take_offer, cancel_offer/cancel_offers with a fee,
     * send_transaction, split_coins, select_coins -- refreshes the fence when
     * it is stale, sends its coins as excluded_coin_ids, and throws
     * CoinFenceUnavailable instead of spending when the list is not known.
     * A null or unconfigured fence changes nothing.
     *
     * [FEE-COIN] The wallet ignores those exclusions when it picks the XCH
     * coin that pays a CAT spend's fee.  [CANCEL-FEE] A cancel that pays a
     * fee therefore also carries the amounts of the fenced XCH coins
     * (CoinFence::cancel_exclusions), which the wallet does honour there,
     * and keeps its fee; it goes without one only when the fence's list
     * cannot be had or the wallet finds no other coin to pay it.  A CAT
     * coin split is still sent without a fee while the fence is up.  The
     * answer's kFeeUsedKey says what was sent.
     */
    void set_coin_fence(std::shared_ptr<CoinFence> fence) { fence_ = std::move(fence); }

    /// [FEE-COIN] Added to the answers of cancel_offer, cancel_offers and
    /// split_coins: the fee actually sent, which the fence can lower to 0.
    static constexpr const char* kFeeUsedKey = "xop_fee_used";

    [[nodiscard]] const std::shared_ptr<CoinFence>& coin_fence() const { return fence_; }

    /// `payload` with `ids` merged into its top-level excluded_coin_ids
    /// (0x-prefixed, existing entries kept, no duplicates).  Public for tests.
    static void add_exclusions(json& payload, const std::vector<std::string>& ids);

    /// [CANCEL-FEE] `payload` with `amounts` merged into its top-level
    /// excluded_coin_amounts (numbers, existing entries kept, no duplicates).
    /// Public for tests.
    static void add_excluded_amounts(json& payload, const std::vector<std::uint64_t>& amounts);

    /// [CANCEL-FEE] The two requests of a fee-paying cancel while the fence
    /// is up: the first carries the fee and both of the fence's lists, the
    /// resend (send_cancel_keeping_fee) carries a fee of 0 and neither list.
    struct CancelBodies {
        json with_fee;
        json without_fee;
    };

    /// [CANCEL-FEE] cancel_offer's requests.  Public for tests.
    [[nodiscard]] static CancelBodies cancel_offer_bodies(const std::string&                 trade_id,
                                                          std::uint64_t                      fee,
                                                          bool                               secure,
                                                          const CoinFence::CancelExclusions& lists);

    /// [CANCEL-FEE] cancel_offers' requests (make_cancel_offers_request).
    /// Public for tests.
    [[nodiscard]] static CancelBodies cancel_offers_bodies(std::uint64_t                      batch_fee,
                                                           bool                               secure,
                                                           const CoinFence::CancelExclusions& lists);

    /// [OPTIONS-FENCE] A get_wallet_balance answer with the sub-account's
    /// `amount` and `coins` taken off every figure (never below 0).  Public
    /// for tests.
    static void subtract_fenced_balance(json& balance, std::uint64_t amount, std::size_t coins);

private:
    /// The fence's coins for a call about to select coins: empty with no
    /// fence; throws CoinFenceUnavailable when it is on but unknown.
    asio::awaitable<std::vector<std::string>> fence_exclusions(const char* what);

    /// [FEE-COIN] Whether the fence is up.  A CAT coin split drops its
    /// wallet-picked fee for as long as it is, not only while it holds XCH:
    /// XCH can reach the options address (a top-up confirming) between any
    /// check and the wallet's own coin choice.  [CANCEL-FEE] A cancel keeps
    /// its fee and sends the amounts of a list read just before it: the same
    /// window every call sent with excluded_coin_ids has, and its answer is
    /// read back (note_fenced_spend).
    [[nodiscard]] bool fence_up() const { return fence_ && fence_->enabled(); }

    /// [CANCEL-FEE] The fence's lists for a secure cancel that pays a fee,
    /// read just now: empty with no fence or one that is down; std::nullopt
    /// when it is up and its coins cannot be had -- the cancel then goes
    /// without its fee, which makes the wallet select no coin at all.
    asio::awaitable<std::optional<CoinFence::CancelExclusions>>
    fence_cancel_exclusions(const char* what);

    /// [CANCEL-FEE] Logs an error when a cancel sent with the fence's lists
    /// spent a coin at the options address anyway (its answer read back with
    /// fenced_coins_in_transactions).  The spend is out already: this says so.
    void note_fenced_spend(const json& reply, const std::string& what) const;

    std::shared_ptr<CoinFence> fence_;
};

} // namespace xop::rpc

#endif // XOP_RPC_CHIA_RPC_HPP
