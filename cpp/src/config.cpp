// config.cpp -- YAML configuration loader for XOPTrader.
//
// Parses config.yaml via yaml-cpp, maps every node into the plain-data
// structs declared in <xop/config.hpp>, and validates all value domains
// before returning an AppConfig to the caller.
//
// Security policy (ISO/IEC 27001:2022):
//   * SSL certificate paths   -- NEVER logged.
//   * Wallet fingerprint       -- NEVER logged.
//   * Telegram bot token       -- NEVER logged.
//   * Telegram chat ID         -- NEVER logged.
//   Logged summary includes only non-secret operational parameters.
//
// ISO/IEC 5055  -- no raw pointers, deterministic resource handling.
// ISO/IEC 25000 -- clear error messages citing the offending field.

#include "xop/config.hpp"
#include "xop/execution/offer_expiry.hpp"
#include "xop/rpc/coingecko_parse.hpp"
#include "xop/feed_listings.hpp"
#include "xop/strategy/pid_reachability.hpp"
// [review #162, round 7] For the Dexie input-limit constants and the
// ceil(1 / frac) bound, so the load-time warning and the runtime one cannot
// disagree about the threshold.
#include "xop/execution/offer_min_input_coin.hpp"

#include <filesystem>
#include <spdlog/spdlog.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <sstream>
#include <string>
#include <unordered_set>

namespace xop {
namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Expand a leading '~' to the value of HOME (or USERPROFILE on Windows).
// Returns the input unchanged when it does not start with '~'.
std::string expand_tilde(const std::string& path)
{
    if (path.empty() || path[0] != '~') {
        return path;
    }

    const char* home = std::getenv("HOME");
#ifdef _WIN32
    if (!home) {
        home = std::getenv("USERPROFILE");
    }
#endif
    if (!home) {
        throw ConfigError("Cannot expand '~': HOME environment variable is not set");
    }

    // Replace the leading '~' with the home directory.
    return std::string(home) + path.substr(1);
}

// [T4-04] Expand `${VAR}` environment-variable references in a string value.
//
// Syntax:
//   ${VAR}            -- replaced with the value of environment variable VAR.
//                       Throws ConfigError if VAR is not set.
//   ${VAR:-default}   -- replaced with VAR's value, or "default" if unset.
//
// Unmatched or malformed `${...}` sequences are left unchanged so that
// non-env-var uses of `$` (e.g., in asset IDs) are never silently altered.
//
// ISO/IEC 27001:2022 -- enables externalization of secrets (SSL paths,
// Telegram tokens, API keys) from plaintext YAML into the OS environment.
std::string expand_env_vars(const std::string& input)
{
    std::string result;
    result.reserve(input.size());

    std::size_t i = 0;
    while (i < input.size()) {
        // Look for `${`
        if (i + 1 < input.size() && input[i] == '$' && input[i + 1] == '{') {
            const auto close = input.find('}', i + 2);
            if (close == std::string::npos) {
                // No closing brace -- not an env-var reference; copy literally.
                result += input[i];
                ++i;
                continue;
            }

            // Extract the content between ${ and }.
            const std::string spec = input.substr(i + 2, close - (i + 2));

            // Check for default value syntax: VAR:-default
            std::string var_name;
            std::string default_val;
            bool has_default = false;

            const auto sep = spec.find(":-");
            if (sep != std::string::npos) {
                var_name    = spec.substr(0, sep);
                default_val = spec.substr(sep + 2);
                has_default = true;
            } else {
                var_name = spec;
            }

            // Validate variable name: must be non-empty and alphanumeric + underscores.
            if (var_name.empty()) {
                result += input.substr(i, close - i + 1);
                i = close + 1;
                continue;
            }

            const char* env_val = std::getenv(var_name.c_str());
            if (env_val) {
                result += env_val;
            } else if (has_default) {
                result += default_val;
            } else {
                throw ConfigError(
                    "Environment variable '" + var_name + "' referenced in "
                    "config via ${" + var_name + "} is not set. "
                    "Set the variable or use ${" + var_name + ":-default} syntax.");
            }

            i = close + 1;
        } else {
            result += input[i];
            ++i;
        }
    }

    return result;
}

// Require that a YAML node exists and is a scalar; throw ConfigError otherwise.
void require_scalar(const YAML::Node& parent,
                    const std::string& key,
                    const std::string& section)
{
    if (!parent[key] || !parent[key].IsDefined()) {
        throw ConfigError(section + "." + key + " is required but missing");
    }
    if (parent[key].IsNull()) {
        throw ConfigError(section + "." + key + " must not be null");
    }
}

// Require that a YAML node is a non-empty sequence.
void require_sequence(const YAML::Node& parent,
                      const std::string& key,
                      const std::string& section)
{
    if (!parent[key] || !parent[key].IsSequence()) {
        throw ConfigError(section + "." + key + " must be a non-empty sequence");
    }
    if (parent[key].size() == 0) {
        throw ConfigError(section + "." + key + " must contain at least one element");
    }
}

// Read a required string field, trim whitespace from both ends.
// [T4-04] Environment variable references (${VAR}, ${VAR:-default}) are
// expanded before trimming, allowing secrets to be externalized.
std::string read_string(const YAML::Node& parent,
                        const std::string& key,
                        const std::string& section)
{
    require_scalar(parent, key, section);
    std::string value = expand_env_vars(parent[key].as<std::string>());
    // Trim leading and trailing whitespace.
    auto start = value.find_first_not_of(" \t\r\n");
    auto end   = value.find_last_not_of(" \t\r\n");
    if (start == std::string::npos) {
        throw ConfigError(section + "." + key + " must not be empty or whitespace-only");
    }
    return value.substr(start, end - start + 1);
}

// Read an optional string field; return fallback when absent.
// [T4-04] Environment variable references are expanded in the value.
std::string read_string_opt(const YAML::Node& parent,
                            const std::string& key,
                            const std::string& fallback)
{
    if (!parent[key] || parent[key].IsNull()) {
        return fallback;
    }
    return expand_env_vars(parent[key].as<std::string>());
}

// Read a required unsigned 16-bit port in [1, 65535].
uint16_t read_port(const YAML::Node& parent,
                   const std::string& key,
                   const std::string& section)
{
    require_scalar(parent, key, section);
    int value = parent[key].as<int>();
    if (value < 1 || value > 65535) {
        throw ConfigError(section + "." + key + " must be in [1, 65535]; got "
                          + std::to_string(value));
    }
    return static_cast<uint16_t>(value);
}

// Read a required unsigned 32-bit integer >= 1.
// ISO/IEC 5055 -- CWE-681: parse as int64_t to prevent truncation of values
// exceeding INT_MAX when targeting uint32_t.
uint32_t read_uint32_positive(const YAML::Node& parent,
                              const std::string& key,
                              const std::string& section)
{
    require_scalar(parent, key, section);
    int64_t value = parent[key].as<int64_t>();
    if (value < 1 || value > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        throw ConfigError(section + "." + key + " must be in [1, "
                          + std::to_string(std::numeric_limits<uint32_t>::max())
                          + "]; got " + std::to_string(value));
    }
    return static_cast<uint32_t>(value);
}

// Read a required unsigned 32-bit integer >= 0.
// ISO/IEC 5055 -- CWE-681: parse as int64_t to prevent truncation of values
// exceeding INT_MAX when targeting uint32_t.
uint32_t read_uint32(const YAML::Node& parent,
                     const std::string& key,
                     const std::string& section)
{
    require_scalar(parent, key, section);
    int64_t value = parent[key].as<int64_t>();
    if (value < 0 || value > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        throw ConfigError(section + "." + key + " must be in [0, "
                          + std::to_string(std::numeric_limits<uint32_t>::max())
                          + "]; got " + std::to_string(value));
    }
    return static_cast<uint32_t>(value);
}

// Read a required double that must be strictly positive (> 0).
double read_positive_double(const YAML::Node& parent,
                            const std::string& key,
                            const std::string& section)
{
    require_scalar(parent, key, section);
    double value = parent[key].as<double>();
    // [INFGUARD] `!(v > 0.0)` catches NaN (every NaN comparison is false) but
    // NOT +infinity, which satisfies `> 0.0`. yaml-cpp returns `.inf` happily,
    // and a config generator emitting 1e999 produces the same value. This
    // helper gates the REQUIRED global strategy keys -- gamma, kappa, phi,
    // q_max, min_profit_margin_bps -- so the hole here is strictly larger
    // than the per-pair ones below.
    if (!std::isfinite(value) || !(value > 0.0)) {
        throw ConfigError(section + "." + key
                          + " must be a finite value > 0; got "
                          + std::to_string(value));
    }
    return value;
}

// [PACE 2026-09-13] An optional double within a range.  Missing or null
// keeps `dflt`.  A non-finite value throws FIRST ([INFGUARD] above): every
// range comparison below is false for NaN, so the finiteness test is the only
// thing that rejects it -- and removing it is observable.
double read_optional_finite_in_range(const YAML::Node& node, const std::string& key,
                                     const std::string& sec, double dflt,
                                     double lo, double hi, bool lo_open, bool hi_open)
{
    if (!node[key] || !node[key].IsDefined() || node[key].IsNull()) {
        return dflt;
    }
    const double v = node[key].as<double>();
    if (!std::isfinite(v)) {
        throw ConfigError(sec + "." + key + " must be finite; got " + std::to_string(v));
    }
    if ((lo_open ? v <= lo : v < lo) || (hi_open ? v >= hi : v > hi)) {
        std::ostringstream range;
        range << (lo_open ? "(" : "[") << lo << ", " << hi << (hi_open ? ")" : "]");
        throw ConfigError(sec + "." + key + " must be in " + range.str() + "; got "
                          + std::to_string(v));
    }
    return v;
}

// [GAS-RESERVE 2026-10-24] A CAT asset id from a config key or list entry,
// lowercased at the boundary like pair asset ids (downstream lookups
// compare exactly against lowercased pair/cache/opening keys) and validated
// as 64 hex characters: a typo would otherwise never match anything while
// the setting reports itself configured.  "xch" is refused -- every caller
// is a CAT-only setting.
std::string normalize_cat_asset_id(std::string id, const std::string& field)
{
    std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (id.size() != 64
        || id.find_first_not_of("0123456789abcdef") != std::string::npos) {
        throw ConfigError(field + ": '" + id + "' is not a 64-character hex "
                          "CAT asset id");
    }
    return id;
}

// [PACE 2026-09-13] An optional unsigned 32-bit integer within [lo, hi].
// Parsed through int64_t exactly like read_uint32 (CWE-681).
std::uint32_t read_optional_uint32_in_range(const YAML::Node& node, const std::string& key,
                                            const std::string& sec, std::uint32_t dflt,
                                            std::uint32_t lo, std::uint32_t hi)
{
    if (!node[key] || !node[key].IsDefined() || node[key].IsNull()) {
        return dflt;
    }
    const std::int64_t value = node[key].as<std::int64_t>();
    if (value < static_cast<std::int64_t>(lo) || value > static_cast<std::int64_t>(hi)) {
        throw ConfigError(sec + "." + key + " must be in [" + std::to_string(lo) + ", "
                          + std::to_string(hi) + "]; got " + std::to_string(value));
    }
    return static_cast<std::uint32_t>(value);
}

// [S67 2026-09-20] An optional unsigned 64-bit integer within [lo, hi].
// yaml-cpp refuses a negative scalar for an unsigned type, so no int64 detour
// is needed (and one would halve the range).
std::uint64_t read_optional_uint64_in_range(const YAML::Node& node, const std::string& key,
                                            const std::string& sec, std::uint64_t dflt,
                                            std::uint64_t lo, std::uint64_t hi)
{
    if (!node[key] || !node[key].IsDefined() || node[key].IsNull()) {
        return dflt;
    }
    const std::uint64_t value = node[key].as<std::uint64_t>();
    if (value < lo || value > hi) {
        throw ConfigError(sec + "." + key + " must be in [" + std::to_string(lo) + ", "
                          + std::to_string(hi) + "]; got " + std::to_string(value));
    }
    return value;
}
// Read a required double clamped to (0, 1].
double read_fraction(const YAML::Node& parent,
                     const std::string& key,
                     const std::string& section)
{
    require_scalar(parent, key, section);
    double value = parent[key].as<double>();
    if (!(value > 0.0 && value <= 1.0)) {
        throw ConfigError(section + "." + key + " must be in (0, 1]; got "
                          + std::to_string(value));
    }
    return value;
}

// Read a required double clamped to the open interval (0, 1).
double read_fraction_open(const YAML::Node& parent,
                          const std::string& key,
                          const std::string& section)
{
    require_scalar(parent, key, section);
    double value = parent[key].as<double>();
    if (!(value > 0.0 && value < 1.0)) {
        throw ConfigError(section + "." + key + " must be in (0, 1); got "
                          + std::to_string(value));
    }
    return value;
}

// Read a sequence of doubles from a YAML node; each element must be > 0.
std::vector<double> read_positive_double_seq(const YAML::Node& parent,
                                             const std::string& key,
                                             const std::string& section)
{
    require_sequence(parent, key, section);
    std::vector<double> result;
    result.reserve(parent[key].size());
    for (std::size_t i = 0; i < parent[key].size(); ++i) {
        double v = parent[key][i].as<double>();
        // [INFGUARD] See read_positive_double. Feeds strategy.tier_spacing_bps,
        // where an infinite entry reaches liquidity.cpp's
        // `mid * (1.0 - v/10000.0)` and then static_cast<int64_t> of -inf,
        // which is undefined behaviour rather than a clamped price.
        if (!std::isfinite(v) || !(v > 0.0)) {
            throw ConfigError(section + "." + key + "[" + std::to_string(i)
                              + "] must be a finite value > 0; got "
                              + std::to_string(v));
        }
        result.push_back(v);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Section parsers
// ---------------------------------------------------------------------------

ChiaConfig parse_chia(const YAML::Node& root)
{
    const std::string sec = "chia";
    if (!root[sec] || !root[sec].IsMap()) {
        throw ConfigError("'" + sec + "' section is required and must be a map");
    }
    const YAML::Node& node = root[sec];

    ChiaConfig cfg;

    // Parse mode (optional, defaults to "auto").
    if (node["mode"] && node["mode"].IsScalar()) {
        const std::string mode_str = node["mode"].as<std::string>();
        if (mode_str == "auto") {
            cfg.mode = ChiaMode::Auto;
        } else if (mode_str == "full_node") {
            cfg.mode = ChiaMode::FullNode;
        } else if (mode_str == "wallet_only") {
            cfg.mode = ChiaMode::WalletOnly;
        } else {
            throw ConfigError(sec + ".mode must be 'auto', 'full_node', "
                              "or 'wallet_only'; got '" + mode_str + "'");
        }
    }

    cfg.wallet_host      = read_string(node, "wallet_host", sec);
    cfg.wallet_port      = read_port(node, "wallet_port", sec);

    // Full node settings are optional in wallet_only mode.
    if (cfg.mode == ChiaMode::WalletOnly) {
        if (node["full_node_host"] && node["full_node_host"].IsScalar()) {
            cfg.full_node_host = node["full_node_host"].as<std::string>();
        }
        if (node["full_node_port"] && node["full_node_port"].IsScalar()) {
            cfg.full_node_port = node["full_node_port"].as<uint16_t>();
        }
    } else {
        cfg.full_node_host   = read_string(node, "full_node_host", sec);
        cfg.full_node_port   = read_port(node, "full_node_port", sec);
    }

    // SSL paths: wallet certs are always required; full-node certs are
    // optional when running in wallet_only mode.
    cfg.wallet_cert_path = expand_tilde(read_string(node, "wallet_cert_path", sec));
    cfg.wallet_key_path  = expand_tilde(read_string(node, "wallet_key_path", sec));

    // CA certificate -- required; used for SSL peer verification.
    cfg.ca_cert_path = expand_tilde(read_string(node, "ca_cert_path", sec));

    // SSL verification defaults to true when omitted.
    if (node["verify_ssl"] && node["verify_ssl"].IsDefined() && !node["verify_ssl"].IsNull()) {
        cfg.verify_ssl = node["verify_ssl"].as<bool>();
    }

    if (cfg.mode == ChiaMode::WalletOnly) {
        // Full-node SSL paths optional -- read if present.
        if (node["ssl_cert_path"] && node["ssl_cert_path"].IsScalar()) {
            cfg.ssl_cert_path = expand_tilde(node["ssl_cert_path"].as<std::string>());
        }
        if (node["ssl_key_path"] && node["ssl_key_path"].IsScalar()) {
            cfg.ssl_key_path = expand_tilde(node["ssl_key_path"].as<std::string>());
        }
    } else {
        cfg.ssl_cert_path    = expand_tilde(read_string(node, "ssl_cert_path", sec));
        cfg.ssl_key_path     = expand_tilde(read_string(node, "ssl_key_path", sec));
    }

    cfg.wallet_fingerprint = read_uint32(node, "wallet_fingerprint", sec);

    // T3-32: Reject sentinel value 0 for wallet_fingerprint.
    // A zero fingerprint means the wallet key is unconfigured; the daemon
    // would silently fall back to the first available key, violating the
    // principle of explicit configuration.
    // ISO/IEC 27001:2022 -- mandatory authentication parameter must be set.
    if (cfg.wallet_fingerprint == 0) {
        throw ConfigError(sec + ".wallet_fingerprint must not be 0; "
                          "configure the fingerprint of the wallet key to use");
    }

    return cfg;
}

DexieConfig parse_dexie(const YAML::Node& root)
{
    const std::string sec = "dexie";
    if (!root[sec] || !root[sec].IsMap()) {
        throw ConfigError("'" + sec + "' section is required and must be a map");
    }
    const YAML::Node& node = root[sec];

    DexieConfig cfg;
    cfg.api_base              = read_string(node, "api_base", sec);
    cfg.max_requests_per_10s  = read_uint32_positive(node, "max_requests_per_10s", sec);

    if (node["claim_rewards"] && node["claim_rewards"].IsDefined()
        && !node["claim_rewards"].IsNull()) {
        cfg.claim_rewards = node["claim_rewards"].as<bool>();
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// [PEG 2026-08-26] parse_pegged_assets
//
// Optional section.  Absent or empty means no asset is declared pegged, and
// every valuation lookup then returns "no value" rather than falling back to
// a dollar -- which is the whole point: par is something the operator
// asserts, not something the code assumes from a ticker symbol.
// ---------------------------------------------------------------------------
PegRegistry parse_pegged_assets(const YAML::Node& root)
{
    PegRegistry reg;
    if (!root["pegged_assets"]) {
        return reg;   // absent is legal: nothing is declared pegged
    }
    // Present but not a sequence -- a mapping produced by an indentation
    // slip, say.  Treating that like absence would silently disable EVERY
    // peg and zero all USD valuation on a typo, which is the opposite of
    // the fail-loud contract this parser is meant to honour.
    if (!root["pegged_assets"].IsSequence()) {
        throw ConfigError(
            "pegged_assets: expected a sequence of asset declarations, got "
            "something else -- check the indentation.  Remove the section "
            "entirely if no asset is pegged.");
    }
    for (const auto& item : root["pegged_assets"]) {
        // [review round 11] BOTH peg fields are mandatory. PeggedAsset
        // defaults peg_currency to "USD" and peg_target to 1.0, and this
        // parser only overwrote keys that were PRESENT -- so an entry
        // carrying nothing but an asset id was accepted and silently
        // recreated the implicit $1 par this registry exists to remove. A
        // half-declaration is a question, and the answer must come from the
        // operator, not from a struct initialiser.
        if (!item["peg_currency"] || !item["peg_target"]) {
            const std::string who =
                item["symbol"] ? item["symbol"].as<std::string>()
                : item["asset_id"] ? item["asset_id"].as<std::string>()
                : std::string{"<unnamed>"};
            throw ConfigError(
                "pegged_assets: '" + who + "' must declare BOTH "
                "peg_currency and peg_target explicitly.  Omitting them "
                "would silently default to a $1 USD par -- the implicit "
                "assumption this section exists to replace.");
        }
        PeggedAsset a;
        a.asset_id = item["asset_id"] ? item["asset_id"].as<std::string>() : "";
        a.symbol   = item["symbol"]   ? item["symbol"].as<std::string>()   : "";

        // [PEG 2026-08-27] Canonicalize and validate exactly as parse_pairs
        // does (T3-29).  Without this an uppercase tail -- which Chia tools
        // emit -- could never match the lowercased pair asset ids, and a
        // malformed id would be accepted silently.  Either one removes the
        // peg valuation the operator believes they declared, with no error
        // to tell them.
        std::transform(a.asset_id.begin(), a.asset_id.end(), a.asset_id.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        if (a.asset_id != "xch") {
            const bool well_formed =
                a.asset_id.size() == 64
                && a.asset_id.find_first_not_of("0123456789abcdef")
                       == std::string::npos;
            if (!well_formed) {
                throw ConfigError(
                    "pegged_assets: asset_id for '"
                    + (a.symbol.empty() ? std::string{"<no symbol>"} : a.symbol)
                    + "' must be \"xch\" or a 64-character hex CAT tail -- got '"
                    + a.asset_id + "'.  A malformed id can never match a pair, "
                      "so the declared peg would silently do nothing.");
            }
        }
        if (item["peg_currency"]) {
            // Canonicalise to trimmed upper case.  usd_par_value() matches
            // "USD" exactly, while the parser accepted any non-empty string --
            // so `peg_currency: usd` was ACCEPTED and then behaved like an
            // unsupported foreign currency, silently removing the par the
            // operator believed they had declared.  Same class as the asset-id
            // canonicalisation above: a declaration that looks like protection
            // and does nothing.
            std::string cur = item["peg_currency"].as<std::string>();
            const std::string ws = " \t\r\n";
            const auto first = cur.find_first_not_of(ws);
            const auto last  = cur.find_last_not_of(ws);
            cur = (first == std::string::npos)
                ? std::string{}
                : cur.substr(first, last - first + 1);
            std::transform(cur.begin(), cur.end(), cur.begin(),
                           [](unsigned char c) {
                               return static_cast<char>(std::toupper(c));
                           });
            // [PARANCHOR review] This string is spliced into the shared
            // CoinGecko request URL as a vs_currency; free text here could
            // poison the whole feed (every coin, not just this peg).  An
            // ISO-4217-shaped code is the only thing that can ever resolve
            // anyway.
            const bool cur_ok = cur.size() >= 2 && cur.size() <= 8
                && std::all_of(cur.begin(), cur.end(),
                               [](unsigned char c) {
                                   return std::isalpha(c) != 0;
                               });
            if (!cur_ok) {
                throw ConfigError(
                    "pegged_assets: peg_currency '" + cur
                    + "' must be 2-8 ASCII letters (ISO-4217-shaped)");
            }
            a.peg_currency = cur;
        }
        if (item["peg_target"])   a.peg_target   = item["peg_target"].as<double>();
        if (item["warn_pct"])     a.warn_pct     = item["warn_pct"].as<double>();
        if (item["bail_pct"])     a.bail_pct     = item["bail_pct"].as<double>();
        if (item["sustained_observations"]) {
            a.sustained_observations =
                item["sustained_observations"].as<std::uint32_t>();
        }
        if (item["enforce"]) a.enforce = item["enforce"].as<bool>();
        if (item["prefer_market_cross"]) {
            a.prefer_market_cross = item["prefer_market_cross"].as<bool>();
        }
        // [PEGEDGE 2026-10-16] Absent -> book_edge (PeggedAsset's default).
        // An unrecognised value is an error rather than a silent fallback:
        // a typo here would otherwise pick the watcher's behaviour for the
        // operator.
        if (item["observe_from"]) {
            const std::string from = item["observe_from"].as<std::string>();
            if (from == "book_edge") {
                a.observe_from = PegObserveFrom::BookEdge;
            } else if (from == "mid") {
                a.observe_from = PegObserveFrom::Mid;
            } else {
                throw ConfigError(
                    "pegged_assets: observe_from '" + from
                    + "' must be 'book_edge' or 'mid'");
            }
        }
        // [review 2026-08-28, CORRECTED 2026-09-12] This block used to warn
        // at startup that these three were "NOT YET WIRED to a detector".
        // That was written one day before the wiring landed (comment cc5a62f
        // 2026-08-28; asset-level peg suspension b673706 2026-08-29) and has
        // been false ever since. They ARE consumed on the live path:
        // Engine::step_observe_asset_pegs runs every heartbeat over
        // pegged_assets.all() and passes bail_pct / warn_pct /
        // sustained_observations straight into risk::observe_peg, whose
        // JustSuspended result suspends the declared par and cancels every
        // resting offer on every pair touching the asset. Defaults when
        // nothing is declared are PeggedAsset's own (peg_registry.hpp) --
        // not restated here, because that would be a third copy.
        //
        // WHAT IS NOT GUARANTEED, and why the deleted warning's last clause
        // was pointing at something real even though its reason was wrong.
        // An asset is actually observed only when ALL THREE hold: enforce is
        // true; SOME ENABLED pair crosses this asset against XCH; and the USD
        // anchor is not this asset's own declared par (a circular anchor is
        // refused, leaving the observation NaN, which HOLDS the streak rather
        // than clearing it). Fail any one and a declared asset with
        // thresholds is not watched at all -- that is the S30 shape, where
        // BYC's only peg watch lived on a pair that had been disabled.
        //
        // Still true, and NOT what these fields feed: PegRegistry::classify()
        // has no production caller, and the pair-level DepegDetector is still
        // built and fed solely from PairConfig::is_stablecoin. That is the
        // SECOND watcher, not the only one -- which is the word the deleted
        // warning got wrong.

        if (!reg.add(std::move(a))) {
            // Loud: a half-declared peg silently dropped is how an asset
            // ends up unmonitored while everyone assumes it is watched.
            throw ConfigError(
                "pegged_assets: incoherent entry for '"
                + (item["symbol"] ? item["symbol"].as<std::string>()
                                  : std::string{"<no symbol>"})
                + "' -- needs a non-empty asset_id and peg_currency, "
                  "finite values, bail_pct > warn_pct, and an asset_id not "
                  "already declared above (a duplicate would silently "
                  "replace the first entry's safety policy)");
        }
    }
    return reg;
}

std::vector<PairConfig> parse_pairs(const YAML::Node& root)
{
    const std::string sec = "pairs";
    if (!root[sec] || !root[sec].IsSequence()) {
        throw ConfigError("'" + sec + "' must be a non-empty sequence of pair definitions");
    }
    if (root[sec].size() == 0) {
        throw ConfigError("'" + sec + "' must contain at least one trading pair");
    }

    std::vector<PairConfig> pairs;
    pairs.reserve(root[sec].size());

    // [RELOAD] Pair names must be unique: pair_config_map_ is name-keyed
    // (a duplicate would be shadowed last-writer-wins), and a live reload
    // disables pairs BY NAME -- with duplicates it could flip one entry,
    // cancel the book, alert success, and leave the twin quoting.
    std::unordered_set<std::string> seen_names;

    for (std::size_t i = 0; i < root[sec].size(); ++i) {
        const YAML::Node& item = root[sec][i];
        const std::string idx  = sec + "[" + std::to_string(i) + "]";

        PairConfig p;
        p.base_asset_id  = read_string(item, "base_asset_id", idx);
        p.quote_asset_id = read_string(item, "quote_asset_id", idx);
        p.name           = read_string(item, "name", idx);
        if (!seen_names.insert(p.name).second) {
            throw ConfigError(idx + ".name: duplicate pair name '" + p.name
                              + "' -- pair names must be unique");
        }

        // T3-29: Normalize asset IDs to lowercase before validation.
        // Chia tools may emit uppercase hex (e.g. "A1B2..."); coerce to
        // lowercase so all downstream code can rely on consistent casing.
        // ISO/IEC 25000 -- predictable data normalization at the boundary.
        auto to_lower = [](std::string& s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        };
        to_lower(p.base_asset_id);
        to_lower(p.quote_asset_id);

        // 'enabled' defaults to true when omitted.
        if (item["enabled"] && item["enabled"].IsDefined() && !item["enabled"].IsNull()) {
            p.enabled = item["enabled"].as<bool>();
        } else {
            p.enabled = true;
        }

        // Validate asset ID format: must be "xch" or a 64-character hex string.
        auto validate_asset_id = [&](const std::string& id, const std::string& field) {
            if (id == "xch") {
                return; // Native XCH -- valid.
            }
            if (id.size() != 64) {
                throw ConfigError(idx + "." + field
                                  + " must be 'xch' or a 64-character hex string; got length "
                                  + std::to_string(id.size()));
            }
            for (char c : id) {
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                    throw ConfigError(idx + "." + field
                                      + " contains invalid hex character '" + c + "'");
                }
            }
        };
        validate_asset_id(p.base_asset_id, "base_asset_id");
        validate_asset_id(p.quote_asset_id, "quote_asset_id");

        // Auto-detect mojos-per-unit from asset type.
        // XCH = 1e12 mojos/unit, CAT tokens = 1e3 mojos/unit.
        p.base_mojos_per_unit  = (p.base_asset_id  == "xch") ? 1'000'000'000'000LL : 1'000LL;
        p.quote_mojos_per_unit = (p.quote_asset_id == "xch") ? 1'000'000'000'000LL : 1'000LL;

        // -- Per-pair strategy overrides (all optional) ---------------------
        if (item["gamma_override"] && item["gamma_override"].IsDefined()
            && !item["gamma_override"].IsNull()) {
            double v = item["gamma_override"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".gamma_override must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.gamma_override = v;
        }
        if (item["kappa_override"] && item["kappa_override"].IsDefined()
            && !item["kappa_override"].IsNull()) {
            double v = item["kappa_override"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".kappa_override must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.kappa_override = v;
        }
        if (item["phi_override"] && item["phi_override"].IsDefined()
            && !item["phi_override"].IsNull()) {
            double v = item["phi_override"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".phi_override must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.phi_override = v;
        }
        if (item["q_max_override"] && item["q_max_override"].IsDefined()
            && !item["q_max_override"].IsNull()) {
            double v = item["q_max_override"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".q_max_override must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.q_max_override = v;
        }
        // [PACE D1 2026-09-13] Per-pair concentration limits.  In this parse,
        // NaN is caught only by the isfinite test (the range test lets it
        // through).  soft < hard across the EFFECTIVE pair is checked in
        // load_config (validate_pair_concentration_overrides) once every
        // section is parsed, and that check also rejects a NaN on either key
        // and a soft override above 1: for those inputs only the error message
        // tells the two apart, and the override tests pin this parse's message.
        if (item["soft_limit_pct_override"] && item["soft_limit_pct_override"].IsDefined()
            && !item["soft_limit_pct_override"].IsNull()) {
            const double v = item["soft_limit_pct_override"].as<double>();
            if (!std::isfinite(v) || v <= 0.0 || v > 1.0) {
                throw ConfigError(idx + ".soft_limit_pct_override must be a finite fraction in (0, 1]; got "
                                  + std::to_string(v));
            }
            p.soft_limit_pct_override = v;
        }
        if (item["hard_limit_pct_override"] && item["hard_limit_pct_override"].IsDefined()
            && !item["hard_limit_pct_override"].IsNull()) {
            const double v = item["hard_limit_pct_override"].as<double>();
            if (!std::isfinite(v) || v <= 0.0 || v > 1.0) {
                throw ConfigError(idx + ".hard_limit_pct_override must be a finite fraction in (0, 1]; got "
                                  + std::to_string(v));
            }
            p.hard_limit_pct_override = v;
        }
        if (item["min_profit_margin_bps_override"]
            && item["min_profit_margin_bps_override"].IsDefined()
            && !item["min_profit_margin_bps_override"].IsNull()) {
            double v = item["min_profit_margin_bps_override"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".min_profit_margin_bps_override must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.min_profit_margin_bps_override = v;
        }
        if (item["tier_spacing_bps_override"]
            && item["tier_spacing_bps_override"].IsSequence()
            && item["tier_spacing_bps_override"].size() > 0) {
            std::vector<double> ts;
            ts.reserve(item["tier_spacing_bps_override"].size());
            for (std::size_t j = 0; j < item["tier_spacing_bps_override"].size(); ++j) {
                double v = item["tier_spacing_bps_override"][j].as<double>();
                if (!std::isfinite(v) || !(v > 0.0)) {
                    throw ConfigError(idx + ".tier_spacing_bps_override[" + std::to_string(j)
                                      + "] must be a finite value > 0; got "
                                      + std::to_string(v));
                }
                ts.push_back(v);
            }
            p.tier_spacing_bps_override = std::move(ts);
        }
        if (item["tier_size_pct_override"]
            && item["tier_size_pct_override"].IsSequence()
            && item["tier_size_pct_override"].size() > 0) {
            std::vector<double> tp;
            tp.reserve(item["tier_size_pct_override"].size());
            for (std::size_t j = 0; j < item["tier_size_pct_override"].size(); ++j) {
                double v = item["tier_size_pct_override"][j].as<double>();
                if (!(v > 0.0 && v <= 1.0)) {
                    throw ConfigError(idx + ".tier_size_pct_override[" + std::to_string(j)
                                      + "] must be in (0, 1]; got " + std::to_string(v));
                }
                tp.push_back(v);
            }
            double tp_sum = std::accumulate(tp.begin(), tp.end(), 0.0);
            if (std::fabs(tp_sum - 1.0) > 0.01) {
                throw ConfigError(idx + ".tier_size_pct_override must sum to ~1.0; got "
                                  + std::to_string(tp_sum));
            }
            p.tier_size_pct_override = std::move(tp);
        }

        // -- Market revival (optional) --------------------------------------
        if (item["revive_market"] && item["revive_market"].IsDefined()
            && !item["revive_market"].IsNull()) {
            p.revive_market = item["revive_market"].as<bool>();
        }
        if (item["peg_guard"] && item["peg_guard"].IsDefined()
            && !item["peg_guard"].IsNull()) {
            p.peg_guard = item["peg_guard"].as<bool>();
        }

        // -- Stablecoin peg configuration (optional) ------------------------
        if (item["is_stablecoin"] && item["is_stablecoin"].IsDefined()
            && !item["is_stablecoin"].IsNull()) {
            p.is_stablecoin = item["is_stablecoin"].as<bool>();
        }
        if (item["peg_target"] && item["peg_target"].IsDefined()
            && !item["peg_target"].IsNull()) {
            double v = item["peg_target"].as<double>();
            // [S20 2026-08-24] Finiteness matters here specifically: the
            // peg is the FIRST-CYCLE anchor for a stablecoin pair, the one
            // thing standing between a freshly restarted process and the
            // junk-book poisoning this release exists to stop.  `!(v > 0)`
            // catches NaN but passes +inf, which select_anchor then
            // discards as unusable -- leaving the pair silently anchorless
            // on exactly that path.  Fail startup instead.
            if (!(v > 0.0) || !std::isfinite(v)) {
                throw ConfigError(idx + ".peg_target must be a finite value "
                                        "> 0; got " + std::to_string(v));
            }
            p.peg_target = v;
        }
        if (item["depeg_warn_pct"] && item["depeg_warn_pct"].IsDefined()
            && !item["depeg_warn_pct"].IsNull()) {
            double v = item["depeg_warn_pct"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".depeg_warn_pct must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.depeg_warn_pct = v;
        }
        if (item["depeg_bail_pct"] && item["depeg_bail_pct"].IsDefined()
            && !item["depeg_bail_pct"].IsNull()) {
            double v = item["depeg_bail_pct"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".depeg_bail_pct must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.depeg_bail_pct = v;
        }
        if (item["depeg_sustained_blocks"] && item["depeg_sustained_blocks"].IsDefined()
            && !item["depeg_sustained_blocks"].IsNull()) {
            p.depeg_sustained_blocks = item["depeg_sustained_blocks"].as<uint32_t>();
        }

        // -- Stablecoin trading overrides (optional) --------------------
        if (item["max_half_spread_bps_override"]
            && item["max_half_spread_bps_override"].IsDefined()
            && !item["max_half_spread_bps_override"].IsNull()) {
            double v = item["max_half_spread_bps_override"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".max_half_spread_bps_override must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.max_half_spread_bps_override = v;
        }
        // [BBOPERPAIR 2026-09-01] Per-pair BBO proximity caps. Both are
        // FRACTIONS, not bps -- 0.10 means 10% -- matching the
        // strategy-level fields they override. Bounded (0, 1] deliberately:
        // 0 would suppress every tier on that side, and > 1 means "further
        // than 100% from the touch", which is not a proximity cap in any
        // useful sense and is almost certainly a bps value entered by
        // mistake. Rejecting at load beats discovering it as a silent
        // ladder.
        auto read_dev_override = [&](const char* key,
                                     std::optional<double>& dst) {
            if (item[key] && item[key].IsDefined() && !item[key].IsNull()) {
                const double v = item[key].as<double>();
                if (!std::isfinite(v) || !(v > 0.0) || v > 1.0) {
                    throw ConfigError(
                        idx + "." + key + " must be a finite fraction in "
                        "(0, 1] -- 0.10 means 10%, not 10 or 1000; got "
                        + std::to_string(v));
                }
                dst = v;
            }
        };
        read_dev_override("bbo_sanity_max_aggressive_dev_override",
                          p.bbo_sanity_max_aggressive_dev_override);
        read_dev_override("bbo_sanity_max_passive_dev_override",
                          p.bbo_sanity_max_passive_dev_override);

        // [S33 2026-09-12] Per-pair two-sides-agree ceiling. Same UNITS and
        // the same validation as the market_data section's own copy of this
        // knob (bps, finite, >= 0) -- deliberately identical, because the
        // per-pair value is substituted for the global one rather than
        // combined with it.  0 is the documented "bypass off" SETTING and is
        // accepted as such; ABSENCE is the key being missing, which leaves
        // the optional empty and the pair on the global value.  There is no
        // upper bound to check here: a value wider than
        // market_data.mid_gate_book_confirm_max_spread_bps is not an error,
        // it simply has no effect (see effective_agree_max_spread_bps).
        if (item["book_side_agree_max_spread_bps_override"]
            && item["book_side_agree_max_spread_bps_override"].IsDefined()
            && !item["book_side_agree_max_spread_bps_override"].IsNull()) {
            const double agree_bps =
                item["book_side_agree_max_spread_bps_override"].as<double>();
            if (!std::isfinite(agree_bps) || agree_bps < 0.0) {
                throw ConfigError(
                    idx + ".book_side_agree_max_spread_bps_override must be a "
                    "finite value >= 0 (basis points; 0 disables the "
                    "two-sides-agree bypass for this pair); got "
                    + std::to_string(agree_bps));
            }
            p.book_side_agree_max_spread_bps_override = agree_bps;
        }

        // [QUIET-BOOK 2026-11-29] A quiet book may mark this pair's equity.
        if (item["valuation_quiet_book"] && item["valuation_quiet_book"].IsDefined()
            && !item["valuation_quiet_book"].IsNull()) {
            p.valuation_quiet_book = item["valuation_quiet_book"].as<bool>();
        }

        // [OFFER-EXPIRY] Per-pair expiry, in seconds.  Parsed through
        // int64_t so a negative literal is REJECTED rather than wrapping to
        // a four-billion-second expiry (CWE-681).
        //
        // [review #150] An earlier revision of this comment blamed
        // read_uint32 for that wrap.  It does not wrap: config.cpp:230-242
        // reads through int64_t and throws on value < 0 or > UINT32_MAX --
        // the same bound this block applies.  The hand-rolled copy is
        // therefore redundant, not necessary.  It is kept here only because
        // the tests below pin THIS shape; collapsing it into read_uint32 is
        // the right follow-up, and would leave one definition of one bound.
        // 0 is a real setting -- "never expire this pair's offers" -- and
        // binds; absence leaves the optional empty and inherits the global.
        if (item["offer_expiry_secs_override"]
            && item["offer_expiry_secs_override"].IsDefined()
            && !item["offer_expiry_secs_override"].IsNull()) {
            const std::int64_t secs =
                item["offer_expiry_secs_override"].as<std::int64_t>();
            if (secs < 0
                || secs > static_cast<std::int64_t>(
                              std::numeric_limits<std::uint32_t>::max())) {
                throw ConfigError(
                    idx + ".offer_expiry_secs_override must be in [0, "
                    + std::to_string(
                          std::numeric_limits<std::uint32_t>::max())
                    + "] seconds (0 disables on-chain expiry for this pair); "
                      "got " + std::to_string(secs));
            }
            p.offer_expiry_secs_override =
                static_cast<std::uint32_t>(secs);
        }

        if (item["competitive_anchor_enabled_override"]
            && item["competitive_anchor_enabled_override"].IsDefined()
            && !item["competitive_anchor_enabled_override"].IsNull()) {
            p.competitive_anchor_enabled_override =
                item["competitive_anchor_enabled_override"].as<bool>();
        }
        if (item["competitive_anchor_max_distance_bps_override"]
            && item["competitive_anchor_max_distance_bps_override"].IsDefined()
            && !item["competitive_anchor_max_distance_bps_override"].IsNull()) {
            double v = item["competitive_anchor_max_distance_bps_override"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".competitive_anchor_max_distance_bps_override must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.competitive_anchor_max_distance_bps_override = v;
        }
        if (item["competitive_anchor_stride_bps_override"]
            && item["competitive_anchor_stride_bps_override"].IsDefined()
            && !item["competitive_anchor_stride_bps_override"].IsNull()) {
            double v = item["competitive_anchor_stride_bps_override"].as<double>();
            if (!std::isfinite(v) || !(v > 0.0)) {
                throw ConfigError(idx + ".competitive_anchor_stride_bps_override must be a finite value > 0; "
                                  "got " + std::to_string(v));
            }
            p.competitive_anchor_stride_bps_override = v;
        }
        if (item["fair_value_residual_widen_ratio_override"]
            && item["fair_value_residual_widen_ratio_override"].IsDefined()
            && !item["fair_value_residual_widen_ratio_override"].IsNull()) {
            double v = item["fair_value_residual_widen_ratio_override"].as<double>();
            // [S33 2026-09-12] Finiteness explicitly, as at peg_target above.
            // yaml-cpp accepts `.nan`, NaN fails `v < 0.0`, and the Step 7
            // consumer then gates on `widen_ratio > 0.0` -- false for NaN too
            // -- so a NaN here SILENTLY DISABLES the residual widener on
            // exactly the pair configured to use it.  +inf is the opposite
            // failure: it widens every tier without bound.
            if (!std::isfinite(v) || v < 0.0) {
                throw ConfigError(idx + ".fair_value_residual_widen_ratio_override must be a "
                                        "finite value >= 0; got "
                                  + std::to_string(v));
            }
            p.fair_value_residual_widen_ratio_override = v;
        }
        if (item["activity_adaptive_spacing_override"]
            && item["activity_adaptive_spacing_override"].IsDefined()
            && !item["activity_adaptive_spacing_override"].IsNull()) {
            p.activity_adaptive_spacing_override = item["activity_adaptive_spacing_override"].as<bool>();
        }
        if (item["activity_target_fills_24h_override"]
            && item["activity_target_fills_24h_override"].IsDefined()
            && !item["activity_target_fills_24h_override"].IsNull()) {
            int v = item["activity_target_fills_24h_override"].as<int>();
            if (v <= 0) {
                throw ConfigError(idx + ".activity_target_fills_24h_override must be > 0; got " + std::to_string(v));
            }
            p.activity_target_fills_24h_override = v;
        }
        if (item["activity_book_weight_override"]
            && item["activity_book_weight_override"].IsDefined()
            && !item["activity_book_weight_override"].IsNull()) {
            double v = item["activity_book_weight_override"].as<double>();
            // [S33 2026-09-12] A non-finite weight is not contained: it flows
            // into eff_bids/eff_asks, through the interpolated per-side
            // spacings, and reaches the ladder prices as a double before they
            // are converted to integers -- where NaN/inf is a domain error,
            // not a visibly wrong number.  Reject it at load.
            if (!std::isfinite(v) || v < 0.0) {
                throw ConfigError(idx + ".activity_book_weight_override must be a finite "
                                        "value >= 0; got " + std::to_string(v));
            }
            p.activity_book_weight_override = v;
        }
        if (item["min_profit_margin_max_bps_override"]
            && item["min_profit_margin_max_bps_override"].IsDefined()
            && !item["min_profit_margin_max_bps_override"].IsNull()) {
            double v = item["min_profit_margin_max_bps_override"].as<double>();
            // [S33 2026-09-12] `NaN <= 0.0` is false, so the bare check let a
            // non-finite wide-end margin through and collapsed the activity
            // interpolation that reads it.
            if (!std::isfinite(v) || v <= 0.0) {
                throw ConfigError(idx + ".min_profit_margin_max_bps_override must be a finite "
                                        "value > 0; got " + std::to_string(v));
            }
            p.min_profit_margin_max_bps_override = v;
        }
        if (item["tier_spacing_max_bps_override"]
            && item["tier_spacing_max_bps_override"].IsSequence()
            && item["tier_spacing_max_bps_override"].size() > 0) {
            std::vector<double> ts;
            ts.reserve(item["tier_spacing_max_bps_override"].size());
            for (std::size_t j = 0; j < item["tier_spacing_max_bps_override"].size(); ++j) {
                double v = item["tier_spacing_max_bps_override"][j].as<double>();
                if (!std::isfinite(v) || !(v > 0.0)) {
                    throw ConfigError(idx + ".tier_spacing_max_bps_override[" + std::to_string(j)
                                      + "] must be a finite value > 0; got "
                                      + std::to_string(v));
                }
                ts.push_back(v);
            }
            p.tier_spacing_max_bps_override = std::move(ts);
        }

        if (item["min_offer_size_units_override"]
            && item["min_offer_size_units_override"].IsDefined()
            && !item["min_offer_size_units_override"].IsNull()) {
            double v = item["min_offer_size_units_override"].as<double>();
            // 0.0 stays legal -- it is the documented disable. Only the
            // non-finite half is new: +inf here silently stops the pair
            // quoting at all (the up-scaled floor drops every tier).
            if (!std::isfinite(v) || !(v >= 0.0)) {
                throw ConfigError(idx + ".min_offer_size_units_override must "
                                  "be a finite value >= 0; got "
                                  + std::to_string(v));
            }
            p.min_offer_size_units_override = v;
        }
        // [TIERMIN 2026-10-29] Per-tier minimums: both or neither, each
        // finite in (0, 1e6].  1e6 units keeps every mojo product in range.
        // See PairConfig::tight_tier_min_offer_units.
        for (const auto& [key, field] : {
                 std::pair<const char*, std::optional<double>*>{
                     "tight_tier_min_offer_units", &p.tight_tier_min_offer_units},
                 {"wide_tier_min_offer_units", &p.wide_tier_min_offer_units}}) {
            if (item[key] && item[key].IsDefined() && !item[key].IsNull()) {
                const double v = item[key].as<double>();
                if (!std::isfinite(v) || !(v > 0.0) || v > 1e6) {
                    throw ConfigError(idx + "." + key
                                      + " must be a finite value in (0, 1e6]; got "
                                      + std::to_string(v));
                }
                *field = v;
            }
        }
        if (p.tight_tier_min_offer_units.has_value()
            != p.wide_tier_min_offer_units.has_value()) {
            throw ConfigError(idx + ": set both tight_tier_min_offer_units and "
                                    "wide_tier_min_offer_units, or neither");
        }
        if (item["peg_anchor_threshold_pct"]
            && item["peg_anchor_threshold_pct"].IsDefined()
            && !item["peg_anchor_threshold_pct"].IsNull()) {
            p.peg_anchor_threshold_pct = item["peg_anchor_threshold_pct"].as<double>();
        }
        if (item["peg_anchor_weight"]
            && item["peg_anchor_weight"].IsDefined()
            && !item["peg_anchor_weight"].IsNull()) {
            double v = item["peg_anchor_weight"].as<double>();
            if (v < 0.0 || v > 1.0) {
                throw ConfigError(idx + ".peg_anchor_weight must be in [0,1]; got "
                                  + std::to_string(v));
            }
            p.peg_anchor_weight = v;
        }
        if (item["stablecoin_exempt_buyonly"]
            && item["stablecoin_exempt_buyonly"].IsDefined()
            && !item["stablecoin_exempt_buyonly"].IsNull()) {
            p.stablecoin_exempt_buyonly = item["stablecoin_exempt_buyonly"].as<bool>();
        }
        if (item["stablecoin_undercut_all_tiers"]
            && item["stablecoin_undercut_all_tiers"].IsDefined()
            && !item["stablecoin_undercut_all_tiers"].IsNull()) {
            p.stablecoin_undercut_all_tiers = item["stablecoin_undercut_all_tiers"].as<bool>();
        }
        if (item["stablecoin_flat_sizing"]
            && item["stablecoin_flat_sizing"].IsDefined()
            && !item["stablecoin_flat_sizing"].IsNull()) {
            p.stablecoin_flat_sizing = item["stablecoin_flat_sizing"].as<bool>();
        }
        if (item["stablecoin_skip_gap_aware"]
            && item["stablecoin_skip_gap_aware"].IsDefined()
            && !item["stablecoin_skip_gap_aware"].IsNull()) {
            p.stablecoin_skip_gap_aware = item["stablecoin_skip_gap_aware"].as<bool>();
        }

        // Validate: depeg_bail_pct must exceed depeg_warn_pct.
        if (p.is_stablecoin && p.depeg_bail_pct <= p.depeg_warn_pct) {
            throw ConfigError(idx + ".depeg_bail_pct ("
                              + std::to_string(p.depeg_bail_pct)
                              + ") must be greater than depeg_warn_pct ("
                              + std::to_string(p.depeg_warn_pct) + ")");
        }

        pairs.push_back(std::move(p));
    }

    return pairs;
}

StrategyConfig parse_strategy(const YAML::Node& root)
{
    const std::string sec = "strategy";
    if (!root[sec] || !root[sec].IsMap()) {
        throw ConfigError("'" + sec + "' section is required and must be a map");
    }
    const YAML::Node& node = root[sec];

    StrategyConfig cfg;
    cfg.gamma                = read_positive_double(node, "gamma", sec);
    cfg.kappa                = read_positive_double(node, "kappa", sec);
    cfg.phi                  = read_positive_double(node, "phi", sec);
    cfg.q_max                = read_positive_double(node, "q_max", sec);

    // [v0.7.37] sigma_floor: minimum annualized sigma for GLFT formula.
    if (node["sigma_floor"] && node["sigma_floor"].IsDefined()
        && !node["sigma_floor"].IsNull()) {
        cfg.sigma_floor = node["sigma_floor"].as<double>();
        if (cfg.sigma_floor < 0.0) {
            throw ConfigError(sec + ".sigma_floor must be >= 0");
        }
    }
    cfg.min_profit_margin_bps = read_positive_double(node, "min_profit_margin_bps", sec);
    cfg.offer_ttl_blocks     = read_uint32_positive(node, "offer_ttl_blocks", sec);

    // [OFFER-EXPIRY] Optional.  Absent or 0 means no on-chain expiry is
    // attached to the offers we create -- the behaviour that existed before
    // this key, and the behaviour every deployment keeps until it opts in.
    //
    // The floor (an expiry must outlast our OWN hard TTL) is deliberately
    // NOT checked here: kHardTtlMultiplier lives in offer_manager.hpp, which
    // this layer does not include, and restating the multiplier would fork a
    // safety bound into two constants that can drift apart.  OfferManager's
    // constructor owns that check.
    if (node["offer_expiry_secs"] && node["offer_expiry_secs"].IsDefined()
        && !node["offer_expiry_secs"].IsNull()) {
        cfg.offer_expiry_secs = read_uint32(node, "offer_expiry_secs", sec);
    }

    // [MIN-INPUT-COIN] Optional; absent or null keeps the 0.01 default.
    // [0, 1): 0 is a real setting ("send no floor"), and 1 would demand a
    // single coin at least as large as the whole offer.  Non-finite values
    // throw inside the helper before the range test, which NaN would pass.
    cfg.offer_min_input_coin_frac = read_optional_finite_in_range(
        node, "offer_min_input_coin_frac", sec,
        cfg.offer_min_input_coin_frac, 0.0, 1.0,
        /*lo_open=*/false, /*hi_open=*/true);
    // [review #162, round 7] THE RANGE IS WIDER THAN THE KEY IS USEFUL OVER.
    // [0, 1) is the right ACCEPTANCE test -- 0 really means "send no floor"
    // and the arithmetic is sound at every value in it -- but the whole point
    // of the floor is to bound the input count under what Dexie accepts, and
    // below 1/124 the bound it guarantees is itself above that limit.  Such a
    // value loads silently, and a create the wallet SATISFIES can then still
    // be refused for input count, which is the one case the runtime warning
    // cannot diagnose from its own arguments.  Not an error: the key is not
    // load-bearing for safety and an operator may be mid-experiment.
    if (execution::min_input_coin_frac_ppb(cfg.offer_min_input_coin_frac) != 0
        && !execution::min_input_coin_bound_fits_dexie(
               cfg.offer_min_input_coin_frac)) {
        spdlog::warn(
            "[Config] {}.offer_min_input_coin_frac ({}) leaves the CAT-leg "
            "bound ABOVE Dexie's limit: ceil(1 / frac) = {} inputs, plus the "
            "XCH fee coin, against the {} inputs Dexie was measured to "
            "accept.  The floor still loads and still keeps dust out, but it "
            "no longer guarantees what it exists for -- an offer the wallet "
            "builds WITHIN this floor can be refused with \"Too many input "
            "coins\", and the [dexie-too-many-inputs] warning cannot then "
            "tell that case from the no-floor retry.  Use at least {:.5f} "
            "(= 1 / {}); the default 0.01 bounds it at {}.  0 disables the "
            "floor and is not warned about.",
            sec, cfg.offer_min_input_coin_frac,
            execution::min_input_coin_cat_leg_bound(
                cfg.offer_min_input_coin_frac),
            execution::kDexieMeasuredInputLimit,
            execution::min_input_coin_safe_frac(),
            execution::kDexieMeasuredInputLimit
                - execution::kDexieFeeLegInputsToday,
            execution::min_input_coin_cat_leg_bound(0.01));
    }
    cfg.num_tiers            = read_uint32_positive(node, "num_tiers", sec);

    cfg.tier_spacing_bps = read_positive_double_seq(node, "tier_spacing_bps", sec);
    cfg.tier_size_pct    = read_positive_double_seq(node, "tier_size_pct", sec);

    // Array lengths must match num_tiers.
    if (cfg.tier_spacing_bps.size() != cfg.num_tiers) {
        throw ConfigError(sec + ".tier_spacing_bps length ("
                          + std::to_string(cfg.tier_spacing_bps.size())
                          + ") must equal num_tiers ("
                          + std::to_string(cfg.num_tiers) + ")");
    }
    if (cfg.tier_size_pct.size() != cfg.num_tiers) {
        throw ConfigError(sec + ".tier_size_pct length ("
                          + std::to_string(cfg.tier_size_pct.size())
                          + ") must equal num_tiers ("
                          + std::to_string(cfg.num_tiers) + ")");
    }

    // tier_spacing_bps must be strictly ascending.
    for (std::size_t i = 1; i < cfg.tier_spacing_bps.size(); ++i) {
        if (cfg.tier_spacing_bps[i] <= cfg.tier_spacing_bps[i - 1]) {
            throw ConfigError(sec + ".tier_spacing_bps must be strictly ascending; "
                              "tier " + std::to_string(i) + " ("
                              + std::to_string(cfg.tier_spacing_bps[i])
                              + ") <= tier " + std::to_string(i - 1) + " ("
                              + std::to_string(cfg.tier_spacing_bps[i - 1]) + ")");
        }
    }

    // tier_size_pct elements must each be in (0, 1], and sum to ~1.0.
    for (std::size_t i = 0; i < cfg.tier_size_pct.size(); ++i) {
        if (cfg.tier_size_pct[i] <= 0.0 || cfg.tier_size_pct[i] > 1.0) {
            throw ConfigError(sec + ".tier_size_pct[" + std::to_string(i)
                              + "] must be in (0, 1]; got "
                              + std::to_string(cfg.tier_size_pct[i]));
        }
    }
    double tier_sum = std::accumulate(cfg.tier_size_pct.begin(),
                                      cfg.tier_size_pct.end(), 0.0);
    if (std::fabs(tier_sum - 1.0) > 0.01) {
        throw ConfigError(sec + ".tier_size_pct values must sum to ~1.0; got "
                          + std::to_string(tier_sum));
    }

    // Optional: global half-spread cap (bps).  Defaults to 250 bps if absent.
    // Prevents compounding multipliers from producing effective market withdrawal.
    if (node["max_half_spread_bps"] && node["max_half_spread_bps"].IsDefined()
        && !node["max_half_spread_bps"].IsNull()) {
        cfg.max_half_spread_bps = node["max_half_spread_bps"].as<double>();
        // [INFGUARD] `<= 0.0` is false for BOTH NaN and +inf, so this global
        // twin of the per-pair override admitted either. An infinite cap is a
        // suppression control that can never bind.
        if (!std::isfinite(cfg.max_half_spread_bps)
            || cfg.max_half_spread_bps <= 0.0) {
            throw ConfigError(sec + ".max_half_spread_bps must be a finite "
                              "value > 0; got "
                              + std::to_string(cfg.max_half_spread_bps));
        }
    }
    // else: default from StrategyConfig{} is used (250.0 bps).

    // Optional: fair-value guard and triangulation weights.  Every key below
    // is absent from the shipped config.yaml on purpose -- the guard must
    // protect an unconfigured deployment, so the StrategyConfig{} defaults are
    // the operative values unless an operator deliberately overrides them.
    auto opt_non_negative = [&](const char* key, double& dest) {
        if (!node[key] || !node[key].IsDefined() || node[key].IsNull()) return;
        const double v = node[key].as<double>();
        // [S33 2026-09-12] Rejected HERE rather than at each call site: every
        // key routed through this helper is a magnitude -- a sigma, a bps
        // bound, a ratio, a weight -- and each one documents 0 as its
        // "disabled" setting (see config.hpp), so none of them needs +inf as
        // a sentinel.  NaN passes `v < 0.0` and then poisons whatever it
        // feeds; +inf turns a cap into no cap at all.  Same treatment as
        // strategy.xch_cycle_commit_frac and the market_data bounds.
        if (!std::isfinite(v) || v < 0.0) {
            throw ConfigError(sec + "." + key + " must be a finite value "
                                                ">= 0; got "
                              + std::to_string(v));
        }
        dest = v;
    };

    opt_non_negative("max_fair_value_deviation_bps",
                     cfg.max_fair_value_deviation_bps);
    opt_non_negative("blind_quote_widen_pct", cfg.blind_quote_widen_pct);
    opt_non_negative("fair_value_clamp_tier_step_bps",
                     cfg.fair_value_clamp_tier_step_bps);
    opt_non_negative("quote_width_sigma_mult", cfg.quote_width_sigma_mult);
    if (node["quote_center_blend_enabled"]
        && node["quote_center_blend_enabled"].IsDefined()
        && !node["quote_center_blend_enabled"].IsNull()) {
        cfg.quote_center_blend_enabled =
            node["quote_center_blend_enabled"].as<bool>();
    }
    // [AS-RES] Avellaneda-Stoikov reservation offset; defaults operative
    // when absent (see config.hpp for the calibration numbers).
    if (node["as_reservation_enabled"]
        && node["as_reservation_enabled"].IsDefined()
        && !node["as_reservation_enabled"].IsNull()) {
        cfg.as_reservation_enabled =
            node["as_reservation_enabled"].as<bool>();
    }
    opt_non_negative("as_reservation_gamma", cfg.as_reservation_gamma);
    opt_non_negative("as_reservation_max_offset_bps",
                     cfg.as_reservation_max_offset_bps);
    opt_non_negative("fair_value_feed_sigma_bps",
                     cfg.fair_value_feed_sigma_bps);
    opt_non_negative("fair_value_amm_sigma_bps", cfg.fair_value_amm_sigma_bps);
    opt_non_negative("fair_value_amm_depth_k_bps",
                     cfg.fair_value_amm_depth_k_bps);
    opt_non_negative("fair_value_amm_max_age_sec",
                     cfg.fair_value_amm_max_age_sec);
    opt_non_negative("fair_value_min_book_sigma_bps",
                     cfg.fair_value_min_book_sigma_bps);
    opt_non_negative("fair_value_stale_sigma_bps_per_print",
                     cfg.fair_value_stale_sigma_bps_per_print);
    opt_non_negative("fair_value_stale_sigma_max_bps",
                     cfg.fair_value_stale_sigma_max_bps);
    opt_non_negative("fair_value_depth_ref_bps",
                     cfg.fair_value_depth_ref_bps);
    opt_non_negative("fair_value_max_sigma_bps",
                     cfg.fair_value_max_sigma_bps);
    opt_non_negative("fair_value_tight_sigma_bps",
                     cfg.fair_value_tight_sigma_bps);
    opt_non_negative("fair_value_sigma_band_mult",
                     cfg.fair_value_sigma_band_mult);
    opt_non_negative("fair_value_residual_widen_ratio",
                     cfg.fair_value_residual_widen_ratio);
    opt_non_negative("fair_value_residual_widen_floor_bps",
                     cfg.fair_value_residual_widen_floor_bps);
    opt_non_negative("microprice_narrow_bps", cfg.microprice_narrow_bps);
    opt_non_negative("microprice_wide_bps",   cfg.microprice_wide_bps);
    opt_non_negative("published_mid_band_floor_bps",
                     cfg.published_mid_band_floor_bps);
    opt_non_negative("published_mid_band_spread_frac",
                     cfg.published_mid_band_spread_frac);

    if (node["activity_adaptive_spacing"] && node["activity_adaptive_spacing"].IsDefined()
        && !node["activity_adaptive_spacing"].IsNull()) {
        cfg.activity_adaptive_spacing = node["activity_adaptive_spacing"].as<bool>();
    }
    if (node["activity_target_fills_24h"] && node["activity_target_fills_24h"].IsDefined()
        && !node["activity_target_fills_24h"].IsNull()) {
        int v = node["activity_target_fills_24h"].as<int>();
        if (v <= 0) {
            throw ConfigError(sec + ".activity_target_fills_24h must be > 0; got " + std::to_string(v));
        }
        cfg.activity_target_fills_24h = v;
    }
    opt_non_negative("activity_book_weight", cfg.activity_book_weight);
    if (node["activity_lookback_blocks"] && node["activity_lookback_blocks"].IsDefined()
        && !node["activity_lookback_blocks"].IsNull()) {
        int v = node["activity_lookback_blocks"].as<int>();
        if (v <= 0) {
            throw ConfigError(sec + ".activity_lookback_blocks must be > 0; got " + std::to_string(v));
        }
        cfg.activity_lookback_blocks = static_cast<std::uint32_t>(v);
    }

    // The blend interpolates ACROSS [narrow, wide]; an inverted or empty band
    // has no interior and would silently collapse into a step function, which
    // is the discontinuous behaviour this schedule exists to replace.  Refuse
    // the combination rather than quietly degrade.
    if (cfg.microprice_wide_bps <= cfg.microprice_narrow_bps) {
        throw ConfigError(sec
                          + ".microprice_wide_bps ("
                          + std::to_string(cfg.microprice_wide_bps)
                          + ") must be > microprice_narrow_bps ("
                          + std::to_string(cfg.microprice_narrow_bps) + ")");
    }

    // A tight threshold above the usable ceiling would silently promote every
    // barely-usable value to the highest confidence tier -- the opposite of
    // what both knobs are for.  Refuse the combination rather than guess.
    if (cfg.fair_value_tight_sigma_bps > cfg.fair_value_max_sigma_bps) {
        throw ConfigError(sec
                          + ".fair_value_tight_sigma_bps ("
                          + std::to_string(cfg.fair_value_tight_sigma_bps)
                          + ") must be <= fair_value_max_sigma_bps ("
                          + std::to_string(cfg.fair_value_max_sigma_bps) + ")");
    }

    // [STALECAP 2026-10-31] A staleness ceiling at or below the usable
    // ceiling lets a book that has not moved for hours price a pair on its
    // own.  Warn rather than refuse: raising fair_value_max_sigma_bps is a
    // legitimate choice and must not stop an existing config from loading.
    if (cfg.fair_value_stale_sigma_max_bps > 0.0
        && cfg.fair_value_stale_sigma_max_bps
               <= cfg.fair_value_max_sigma_bps) {
        spdlog::warn("[Config] {}.fair_value_stale_sigma_max_bps ({:.0f}) is "
                     "at or below fair_value_max_sigma_bps ({:.0f}): a book "
                     "that has stopped moving can still give a usable fair "
                     "value on its own. Use 0 (no ceiling) or a value above "
                     "{:.0f}.",
                     sec, cfg.fair_value_stale_sigma_max_bps,
                     cfg.fair_value_max_sigma_bps,
                     cfg.fair_value_max_sigma_bps);
    }

    // Optional: high-volatility regime multiplier.  Default 1.80.
    if (node["high_vol_multiplier"] && node["high_vol_multiplier"].IsDefined()
        && !node["high_vol_multiplier"].IsNull()) {
        cfg.high_vol_multiplier = node["high_vol_multiplier"].as<double>();
        if (cfg.high_vol_multiplier < 1.0) {
            throw ConfigError(sec + ".high_vol_multiplier must be >= 1.0; got "
                              + std::to_string(cfg.high_vol_multiplier));
        }
    }

    // Optional: on-chain fee per offer/cancel (mojos).  Default 0.0001 XCH.
    if (node["offer_fee_mojos"] && node["offer_fee_mojos"].IsDefined()
        && !node["offer_fee_mojos"].IsNull()) {
        auto fee = node["offer_fee_mojos"].as<std::uint64_t>();
        if (fee == 0) {
            throw ConfigError(sec + ".offer_fee_mojos must be > 0");
        }
        cfg.offer_fee_mojos = fee;
    }

    // Optional: startup market-analysis window (blocks).  0 = skip.
    if (node["startup_analysis_blocks"] && node["startup_analysis_blocks"].IsDefined()
        && !node["startup_analysis_blocks"].IsNull()) {
        auto blocks = node["startup_analysis_blocks"].as<uint32_t>();
        if (blocks > 1440) {
            throw ConfigError(sec + ".startup_analysis_blocks must be <= 1440");
        }
        cfg.startup_analysis_blocks = blocks;
    }

    // [T4-02] Optional: confirmation depth for reorg protection.
    if (node["confirmation_depth_blocks"] && node["confirmation_depth_blocks"].IsDefined()
        && !node["confirmation_depth_blocks"].IsNull()) {
        cfg.confirmation_depth_blocks = node["confirmation_depth_blocks"].as<uint32_t>();
    }

    // [T4-11] Optional: offer reconciliation interval.
    if (node["reconciliation_interval_blocks"] && node["reconciliation_interval_blocks"].IsDefined()
        && !node["reconciliation_interval_blocks"].IsNull()) {
        cfg.reconciliation_interval_blocks = node["reconciliation_interval_blocks"].as<uint32_t>();
    }

    // [T7-10] Optional: batch offer creation.
    if (node["batch_offers_enabled"] && node["batch_offers_enabled"].IsDefined()
        && !node["batch_offers_enabled"].IsNull()) {
        cfg.batch_offers_enabled = node["batch_offers_enabled"].as<bool>();
    }

    // Spendable reserve threshold.
    if (node["min_spendable_reserve_pct"] && node["min_spendable_reserve_pct"].IsDefined()
        && !node["min_spendable_reserve_pct"].IsNull()) {
        cfg.min_spendable_reserve_pct = node["min_spendable_reserve_pct"].as<double>();
        if (cfg.min_spendable_reserve_pct < 0.0 || cfg.min_spendable_reserve_pct > 1.0) {
            throw ConfigError("strategy.min_spendable_reserve_pct must be in [0, 1]");
        }
    }

    if (node["xch_cycle_commit_frac"] && node["xch_cycle_commit_frac"].IsDefined()
        && !node["xch_cycle_commit_frac"].IsNull()) {
        cfg.xch_cycle_commit_frac = node["xch_cycle_commit_frac"].as<double>();
        // yaml-cpp accepts .nan, and NaN fails BOTH range comparisons --
        // the bound must reject non-finite values explicitly (review).
        if (!std::isfinite(cfg.xch_cycle_commit_frac)
            || cfg.xch_cycle_commit_frac < 0.0
            || cfg.xch_cycle_commit_frac > 1.0) {
            throw ConfigError("strategy.xch_cycle_commit_frac must be in [0, 1]");
        }
    }

    // Stuck offer age (extra blocks beyond TTL).
    if (node["stuck_offer_age_blocks"] && node["stuck_offer_age_blocks"].IsDefined()
        && !node["stuck_offer_age_blocks"].IsNull()) {
        cfg.stuck_offer_age_blocks = node["stuck_offer_age_blocks"].as<uint32_t>();
    }

    // [S14 2026-09-13] Proof-gated cancel escalation (all keys optional).
    {
        const auto present = [&node](const char* key) {
            return node[key] && node[key].IsDefined() && !node[key].IsNull();
        };
        const auto read_mojos = [&node, &sec](const char* key) {
            const auto value = node[key].as<std::int64_t>();
            if (value < 0) {
                throw ConfigError(sec + "." + key + " must be >= 0");
            }
            return static_cast<std::uint64_t>(value);
        };
        if (present("cancel_escalation_enabled")) {
            cfg.cancel_escalation_enabled =
                node["cancel_escalation_enabled"].as<bool>();
        }
        if (present("cancel_escalation_window_blocks")) {
            cfg.cancel_escalation_window_blocks = read_uint32_positive(
                node, "cancel_escalation_window_blocks", sec);
        }
        if (present("cancel_escalation_max_attempts")) {
            cfg.cancel_escalation_max_attempts = read_uint32(
                node, "cancel_escalation_max_attempts", sec);
        }
        if (present("cancel_escalation_fee_step_mojos")) {
            cfg.cancel_escalation_fee_step_mojos =
                read_mojos("cancel_escalation_fee_step_mojos");
        }
        if (present("cancel_escalation_max_fee_mojos")) {
            cfg.cancel_escalation_max_fee_mojos =
                read_mojos("cancel_escalation_max_fee_mojos");
        }
        if (present("cancel_escalation_retry_blocks")) {
            cfg.cancel_escalation_retry_blocks = read_uint32_positive(
                node, "cancel_escalation_retry_blocks", sec);
        }
        if (present("cancel_escalation_max_probes")) {
            cfg.cancel_escalation_max_probes = read_uint32_positive(
                node, "cancel_escalation_max_probes", sec);
        }
        if (cfg.cancel_escalation_retry_blocks > cfg.cancel_escalation_window_blocks) {
            throw ConfigError(sec + ".cancel_escalation_retry_blocks must be <= "
                              "cancel_escalation_window_blocks");
        }
        if (cfg.cancel_escalation_fee_step_mojos < 10'000'000ULL) {
            throw ConfigError(sec + ".cancel_escalation_fee_step_mojos must be >= "
                              "10000000 (chia MEMPOOL_MIN_FEE_INCREASE): a smaller "
                              "step cannot replace a conflicting cancel");
        }
        if (cfg.cancel_escalation_max_fee_mojos <= cfg.cancel_escalation_fee_step_mojos) {
            throw ConfigError(sec + ".cancel_escalation_max_fee_mojos must be > "
                              "cancel_escalation_fee_step_mojos");
        }
    }

    // -- Minimum balance management -----------------------------------------
    if (node["fee_reserve_xch"] && node["fee_reserve_xch"].IsDefined()
        && !node["fee_reserve_xch"].IsNull()) {
        cfg.fee_reserve_xch = node["fee_reserve_xch"].as<double>();
        // Non-finite values pass a bare < 0 check and reach llround (a
        // domain error that on common implementations turns the reserve
        // floor into 0, silently disabling it); a huge finite value
        // overflows the mojo conversion.  1e6 XCH is far beyond any
        // wallet and well inside Mojo range.
        if (!std::isfinite(cfg.fee_reserve_xch) || cfg.fee_reserve_xch < 0.0
            || cfg.fee_reserve_xch > 1'000'000.0) {
            throw ConfigError(sec + ".fee_reserve_xch must be a finite "
                              "value in [0, 1e6]");
        }
    }
    if (node["fee_min_spendable_xch"] && node["fee_min_spendable_xch"].IsDefined()
        && !node["fee_min_spendable_xch"].IsNull()) {
        cfg.fee_min_spendable_xch = node["fee_min_spendable_xch"].as<double>();
        if (cfg.fee_min_spendable_xch < 0.0) {
            throw ConfigError(sec + ".fee_min_spendable_xch must be >= 0");
        }
    }
    if (node["taker_min_spendable_xch"] && node["taker_min_spendable_xch"].IsDefined()
        && !node["taker_min_spendable_xch"].IsNull()) {
        cfg.taker_min_spendable_xch = node["taker_min_spendable_xch"].as<double>();
        if (cfg.taker_min_spendable_xch < 0.0) {
            throw ConfigError(sec + ".taker_min_spendable_xch must be >= 0");
        }
    }
    if (node["block_time_seconds"] && node["block_time_seconds"].IsDefined()
        && !node["block_time_seconds"].IsNull()) {
        cfg.block_time_seconds = node["block_time_seconds"].as<double>();
        // [INFGUARD] `<= 0.0` is false for BOTH NaN and +inf -- the same
        // shape as the max_half_spread_bps twin above. This one is worse
        // than a bad number: consumers convert derived block-count bounds to
        // integers, and static_cast<std::int64_t> of a non-finite double is
        // undefined behaviour rather than a clamp.
        if (!std::isfinite(cfg.block_time_seconds)
            || cfg.block_time_seconds <= 0.0) {
            throw ConfigError(sec + ".block_time_seconds must be a finite "
                              "value > 0; got "
                              + std::to_string(cfg.block_time_seconds));
        }
    }
    if (node["arb_reserve_coins"] && node["arb_reserve_coins"].IsDefined()
        && !node["arb_reserve_coins"].IsNull()) {
        cfg.arb_reserve_coins = node["arb_reserve_coins"].as<int>();
        if (cfg.arb_reserve_coins < 0) {
            throw ConfigError(sec + ".arb_reserve_coins must be >= 0");
        }
    }
    if (node["min_reserve_units"] && node["min_reserve_units"].IsDefined()
        && !node["min_reserve_units"].IsNull()) {
        cfg.min_reserve_units = node["min_reserve_units"].as<double>();
        if (cfg.min_reserve_units < 0.0) {
            throw ConfigError(sec + ".min_reserve_units must be >= 0");
        }
    }
    if (node["asset_reserve_units"] && node["asset_reserve_units"].IsDefined()
        && !node["asset_reserve_units"].IsNull()) {
        const auto aru = node["asset_reserve_units"];
        if (!aru.IsMap()) {
            throw ConfigError(sec + ".asset_reserve_units must be a mapping "
                              "of CAT asset id to units");
        }
        cfg.asset_reserve_units.clear();
        for (const auto& kv : aru) {
            const std::string raw = kv.first.as<std::string>();
            const std::string field = sec + ".asset_reserve_units['" + raw + "']";
            if (raw.size() == 3
                && std::tolower(static_cast<unsigned char>(raw[0])) == 'x'
                && std::tolower(static_cast<unsigned char>(raw[1])) == 'c'
                && std::tolower(static_cast<unsigned char>(raw[2])) == 'h') {
                throw ConfigError(field + ": XCH's reserve is "
                                  + sec + ".fee_reserve_xch");
            }
            const std::string key = normalize_cat_asset_id(raw, field);
            const double v = kv.second.as<double>();
            // Finite first: every range comparison is false for NaN.
            if (!std::isfinite(v) || v < 0.0 || v > 1e9) {
                throw ConfigError(field + " must be a finite number of units "
                                  "in [0, 1e9]");
            }
            if (!cfg.asset_reserve_units.emplace(key, v).second) {
                throw ConfigError(field + " is listed twice");
            }
        }
    }
    if (node["min_offer_size_units"] && node["min_offer_size_units"].IsDefined()
        && !node["min_offer_size_units"].IsNull()) {
        cfg.min_offer_size_units = node["min_offer_size_units"].as<double>();
        if (cfg.min_offer_size_units < 0.0) {
            throw ConfigError(sec + ".min_offer_size_units must be >= 0");
        }
    }
    if (node["max_offer_size_units"] && node["max_offer_size_units"].IsDefined()
        && !node["max_offer_size_units"].IsNull()) {
        cfg.max_offer_size_units = node["max_offer_size_units"].as<double>();
        if (cfg.max_offer_size_units < 0.0) {
            throw ConfigError(sec + ".max_offer_size_units must be >= 0");
        }
    }
    // [REVIVE2 2026-10-22] Each 0 = off; negative or non-finite is an error.
    for (const auto& [key, field] : {
             std::pair<const char*, double*>{"revive_min_half_spread_bps",
                                             &cfg.revive_min_half_spread_bps},
             {"revive_max_offer_size_units", &cfg.revive_max_offer_size_units},
             {"revive_daily_loss_budget_usd", &cfg.revive_daily_loss_budget_usd}}) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull()) {
            const double v = node[key].as<double>();
            if (!std::isfinite(v) || v < 0.0 || v > 1e6) {
                throw ConfigError(sec + "." + key
                                  + " must be a finite value in [0, 1e6]");
            }
            *field = v;
        }
    }
    if (node["revive_isolate_flash_crash"]
        && node["revive_isolate_flash_crash"].IsDefined()
        && !node["revive_isolate_flash_crash"].IsNull()) {
        cfg.revive_isolate_flash_crash =
            node["revive_isolate_flash_crash"].as<bool>();
    }
    if (node["wallet_balance_caps_enabled"] && node["wallet_balance_caps_enabled"].IsDefined()
        && !node["wallet_balance_caps_enabled"].IsNull()) {
        cfg.wallet_balance_caps_enabled = node["wallet_balance_caps_enabled"].as<bool>();
    }
    if (node["deploy_idle_inventory_enabled"] && node["deploy_idle_inventory_enabled"].IsDefined()
        && !node["deploy_idle_inventory_enabled"].IsNull()) {
        cfg.deploy_idle_inventory_enabled = node["deploy_idle_inventory_enabled"].as<bool>();
    }
    if (node["min_trading_units"] && node["min_trading_units"].IsDefined()
        && !node["min_trading_units"].IsNull()) {
        cfg.min_trading_units = node["min_trading_units"].as<double>();
        if (cfg.min_trading_units < 0.0) {
            throw ConfigError(sec + ".min_trading_units must be >= 0");
        }
    }
    if (node["auto_rebalance_enabled"] && node["auto_rebalance_enabled"].IsDefined()
        && !node["auto_rebalance_enabled"].IsNull()) {
        cfg.auto_rebalance_enabled = node["auto_rebalance_enabled"].as<bool>();
    }
    if (node["ratio_rebalance_enabled"] && node["ratio_rebalance_enabled"].IsDefined()
        && !node["ratio_rebalance_enabled"].IsNull()) {
        cfg.ratio_rebalance_enabled = node["ratio_rebalance_enabled"].as<bool>();
    }
    if (node["ratio_target"] && node["ratio_target"].IsDefined()
        && !node["ratio_target"].IsNull()) {
        cfg.ratio_target = node["ratio_target"].as<double>();
    }
    if (node["ratio_target_by_pair"] && node["ratio_target_by_pair"].IsDefined()
        && !node["ratio_target_by_pair"].IsNull()) {
        const auto rtp = node["ratio_target_by_pair"];
        if (!rtp.IsMap()) {
            throw ConfigError(sec + ".ratio_target_by_pair must be a mapping");
        }
        cfg.ratio_target_by_pair.clear();
        for (const auto& kv : rtp) {
            const std::string pair_name = kv.first.as<std::string>();
            const double pair_target = kv.second.as<double>();
            if (pair_target <= 0.0 || pair_target >= 1.0) {
                throw ConfigError(sec + ".ratio_target_by_pair['" + pair_name
                                  + "'] must be in (0, 1)");
            }
            cfg.ratio_target_by_pair[pair_name] = pair_target;
        }
    }
    if (node["ratio_band_enter"] && node["ratio_band_enter"].IsDefined()
        && !node["ratio_band_enter"].IsNull()) {
        cfg.ratio_band_enter = node["ratio_band_enter"].as<double>();
    }
    if (node["ratio_band_enter_by_pair"] && node["ratio_band_enter_by_pair"].IsDefined()
        && !node["ratio_band_enter_by_pair"].IsNull()) {
        const auto rbp = node["ratio_band_enter_by_pair"];
        if (!rbp.IsMap()) {
            throw ConfigError(sec + ".ratio_band_enter_by_pair must be a mapping");
        }
        cfg.ratio_band_enter_by_pair.clear();
        for (const auto& kv : rbp) {
            const std::string pair_name = kv.first.as<std::string>();
            const double band = kv.second.as<double>();
            if (band <= 0.0 || band >= 0.5) {
                throw ConfigError(sec + ".ratio_band_enter_by_pair['" + pair_name
                                  + "'] must be in (0, 0.5)");
            }
            cfg.ratio_band_enter_by_pair[pair_name] = band;
        }
    }
    if (node["asset_target_allocations"] && node["asset_target_allocations"].IsDefined()
        && !node["asset_target_allocations"].IsNull()) {
        const auto ata = node["asset_target_allocations"];
        if (!ata.IsMap()) {
            throw ConfigError(sec + ".asset_target_allocations must be a mapping");
        }
        cfg.asset_target_allocations.clear();
        for (const auto& kv : ata) {
            std::string key = kv.first.as<std::string>();
            const double v = kv.second.as<double>();
            if (v < 0.0 || v > 1.0) {
                throw ConfigError(sec + ".asset_target_allocations['" + key
                                  + "'] must be in [0, 1]");
            }
            // Normalize to upper-case to match engine lookups.
            for (auto& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            cfg.asset_target_allocations[key] = v;
        }
    }
    if (node["asset_target_tolerances"] && node["asset_target_tolerances"].IsDefined()
        && !node["asset_target_tolerances"].IsNull()) {
        const auto att = node["asset_target_tolerances"];
        if (!att.IsMap()) {
            throw ConfigError(sec + ".asset_target_tolerances must be a mapping");
        }
        cfg.asset_target_tolerances.clear();
        for (const auto& kv : att) {
            std::string key = kv.first.as<std::string>();
            const double v = kv.second.as<double>();
            if (v < 0.0 || v > 1.0) {
                throw ConfigError(sec + ".asset_target_tolerances['" + key
                                  + "'] must be in [0, 1]");
            }
            for (auto& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            cfg.asset_target_tolerances[key] = v;
        }
    }
    if (node["asset_drift_guard_enabled"] && node["asset_drift_guard_enabled"].IsDefined()
        && !node["asset_drift_guard_enabled"].IsNull()) {
        cfg.asset_drift_guard_enabled = node["asset_drift_guard_enabled"].as<bool>();
    }
    if (node["asset_drift_guard_max_factor"] && node["asset_drift_guard_max_factor"].IsDefined()
        && !node["asset_drift_guard_max_factor"].IsNull()) {
        const double f = node["asset_drift_guard_max_factor"].as<double>();
        if (f <= 1.0) {
            throw ConfigError(sec + ".asset_drift_guard_max_factor must be > 1.0");
        }
        cfg.asset_drift_guard_max_factor = f;
    }
    if (node["target_gap_sizing_enabled"] && node["target_gap_sizing_enabled"].IsDefined()
        && !node["target_gap_sizing_enabled"].IsNull()) {
        cfg.target_gap_sizing_enabled = node["target_gap_sizing_enabled"].as<bool>();
    }
    if (node["coin_budgets_enabled"] && node["coin_budgets_enabled"].IsDefined()
        && !node["coin_budgets_enabled"].IsNull()) {
        cfg.coin_budgets_enabled = node["coin_budgets_enabled"].as<bool>();
    }
    if (node["minimum_tiers_first"] && node["minimum_tiers_first"].IsDefined()
        && !node["minimum_tiers_first"].IsNull()) {
        cfg.minimum_tiers_first = node["minimum_tiers_first"].as<bool>();
    }
    if (node["wait_to_grow"] && node["wait_to_grow"].IsDefined()
        && !node["wait_to_grow"].IsNull()) {
        cfg.wait_to_grow = node["wait_to_grow"].as<bool>();
    }

    // [PACE 2026-09-13] Pace controller keys (default OFF).  Every double goes
    // through read_optional_finite_in_range and every count through
    // read_optional_uint32_in_range: one copy of each rule.
    if (node["pace_enabled"] && node["pace_enabled"].IsDefined()
        && !node["pace_enabled"].IsNull()) {
        cfg.pace_enabled = node["pace_enabled"].as<bool>();
    }
    if (node["pace_assets"] && node["pace_assets"].IsDefined()
        && !node["pace_assets"].IsNull()) {
        const auto pace_list = node["pace_assets"];
        if (!pace_list.IsSequence()) {
            throw ConfigError(sec + ".pace_assets must be a sequence of asset symbols");
        }
        cfg.pace_assets.clear();
        for (const auto& entry : pace_list) {
            if (!entry.IsScalar()) {
                throw ConfigError(sec + ".pace_assets must be a sequence of asset symbols");
            }
            std::string key = entry.as<std::string>();
            // Upper-cased like asset_target_allocations.
            for (auto& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            cfg.pace_assets.push_back(key);
        }
    }
    cfg.pace_horizon_blocks = read_optional_uint32_in_range(
        node, "pace_horizon_blocks", sec, cfg.pace_horizon_blocks, 4'608u, 414'720u);
    cfg.pace_enter_tol_mult = read_optional_finite_in_range(
        node, "pace_enter_tol_mult", sec, cfg.pace_enter_tol_mult, 0.0, 10.0, true, false);
    cfg.pace_exit_tol_mult = read_optional_finite_in_range(
        node, "pace_exit_tol_mult", sec, cfg.pace_exit_tol_mult, 0.0, 10.0, false, true);
    cfg.pace_max_resting_frac = read_optional_finite_in_range(
        node, "pace_max_resting_frac", sec, cfg.pace_max_resting_frac, 0.0, 1.0, true, false);
    cfg.pace_min_tier_units = read_optional_finite_in_range(
        node, "pace_min_tier_units", sec, cfg.pace_min_tier_units, 0.0, 1'000'000.0, true, false);
    cfg.pace_max_tier_units = read_optional_finite_in_range(
        node, "pace_max_tier_units", sec, cfg.pace_max_tier_units, 0.0, 1'000'000.0, true, false);
    cfg.pace_max_tiers = read_optional_uint32_in_range(
        node, "pace_max_tiers", sec, cfg.pace_max_tiers, 1u, 16u);
    cfg.pace_tighten_step_bps = read_optional_finite_in_range(
        node, "pace_tighten_step_bps", sec, cfg.pace_tighten_step_bps, 1.0, 1000.0, false, false);
    cfg.pace_tighten_max_bps = read_optional_finite_in_range(
        node, "pace_tighten_max_bps", sec, cfg.pace_tighten_max_bps, 0.0, 5000.0, false, false);
    cfg.pace_min_edge_bps = read_optional_finite_in_range(
        node, "pace_min_edge_bps", sec, cfg.pace_min_edge_bps, 0.0, 2000.0, true, false);
    cfg.pace_edge_sigma_mult = read_optional_finite_in_range(
        node, "pace_edge_sigma_mult", sec, cfg.pace_edge_sigma_mult, 0.0, 5.0, false, false);
    cfg.pace_max_fair_value_sigma_bps = read_optional_finite_in_range(
        node, "pace_max_fair_value_sigma_bps", sec, cfg.pace_max_fair_value_sigma_bps,
        0.0, 2000.0, true, false);
    // kMinRefreshAgeBlocks (offer_manager.hpp) is the lower bound on the
    // reprice age: a younger offer is never refreshed by the canceller either.
    cfg.pace_max_balance_age_blocks = read_optional_uint32_in_range(
        node, "pace_max_balance_age_blocks", sec, cfg.pace_max_balance_age_blocks, 1u, 4'608u);
    cfg.pace_reprice_min_bps = read_optional_finite_in_range(
        node, "pace_reprice_min_bps", sec, cfg.pace_reprice_min_bps, 0.0, 1000.0, true, false);
    cfg.pace_reprice_min_age_blocks = read_optional_uint32_in_range(
        node, "pace_reprice_min_age_blocks", sec, cfg.pace_reprice_min_age_blocks, 12u, 4'608u);

    // [S70-S72 2026-09-20] The three cancel-reduction switches.  All
    // optional; absent or null keeps the rule that was in force before the
    // key existed.  A mode is a closed vocabulary, so anything else -- a
    // typo, a bool, a number -- throws rather than falling back: "expire"
    // misspelt must not silently keep paying for TTL cancels.
    const auto read_mode = [&](const char* key) -> std::optional<std::string> {
        if (!node[key] || !node[key].IsDefined() || node[key].IsNull()) {
            return std::nullopt;
        }
        if (!node[key].IsScalar()) {
            throw ConfigError(sec + "." + key + " must be a scalar mode name");
        }
        return node[key].as<std::string>();
    };
    if (const auto m = read_mode("ttl_cancel_mode")) {
        if (*m == "cancel") {
            cfg.ttl_cancel_mode = TtlCancelMode::Cancel;
        } else if (*m == "expire") {
            cfg.ttl_cancel_mode = TtlCancelMode::Expire;
        } else {
            throw ConfigError(sec + ".ttl_cancel_mode must be 'cancel' or "
                              "'expire'; got '" + *m + "'");
        }
    }
    if (const auto m = read_mode("exposure_rule")) {
        if (*m == "legacy") {
            cfg.exposure_rule = ExposureRule::Legacy;
        } else if (*m == "unified") {
            cfg.exposure_rule = ExposureRule::Unified;
        } else {
            throw ConfigError(sec + ".exposure_rule must be 'legacy' or "
                              "'unified'; got '" + *m + "'");
        }
    }
    if (const auto m = read_mode("price_cancel_mode")) {
        if (*m == "deviation") {
            cfg.price_cancel_mode = PriceCancelMode::Deviation;
        } else if (*m == "margin") {
            cfg.price_cancel_mode = PriceCancelMode::Margin;
        } else {
            throw ConfigError(sec + ".price_cancel_mode must be 'deviation' "
                              "or 'margin'; got '" + *m + "'");
        }
    }
    cfg.exposure_cancel_hysteresis_pct = read_optional_finite_in_range(
        node, "exposure_cancel_hysteresis_pct", sec,
        cfg.exposure_cancel_hysteresis_pct, 0.0, 1.0, false, false);
    cfg.exposure_cancel_min_age_blocks = read_optional_uint32_in_range(
        node, "exposure_cancel_min_age_blocks", sec,
        cfg.exposure_cancel_min_age_blocks, 0u, 4'608u);
    // (0, 1]: 0 would mean "never cancel for price", which is what the
    // crossed rule and the hard TTL are NOT a substitute for.
    cfg.price_cancel_edge_retain = read_optional_finite_in_range(
        node, "price_cancel_edge_retain", sec,
        cfg.price_cancel_edge_retain, 0.0, 1.0, true, false);

    if (node["ratio_band_exit"] && node["ratio_band_exit"].IsDefined()
        && !node["ratio_band_exit"].IsNull()) {
        cfg.ratio_band_exit = node["ratio_band_exit"].as<double>();
    }
    if (node["ratio_force_one_sided"] && node["ratio_force_one_sided"].IsDefined()
        && !node["ratio_force_one_sided"].IsNull()) {
        cfg.ratio_force_one_sided = node["ratio_force_one_sided"].as<bool>();
    }
    if (node["ratio_tier_size_scale_min"] && node["ratio_tier_size_scale_min"].IsDefined()
        && !node["ratio_tier_size_scale_min"].IsNull()) {
        cfg.ratio_tier_size_scale_min = node["ratio_tier_size_scale_min"].as<double>();
    }
    if (node["ratio_tier_size_scale_max"] && node["ratio_tier_size_scale_max"].IsDefined()
        && !node["ratio_tier_size_scale_max"].IsNull()) {
        cfg.ratio_tier_size_scale_max = node["ratio_tier_size_scale_max"].as<double>();
    }
    if (cfg.ratio_target <= 0.0 || cfg.ratio_target >= 1.0) {
        throw ConfigError(sec + ".ratio_target must be in (0, 1)");
    }
    if (cfg.ratio_band_enter <= 0.0 || cfg.ratio_band_enter >= 0.5) {
        throw ConfigError(sec + ".ratio_band_enter must be in (0, 0.5)");
    }
    if (cfg.ratio_band_exit <= 0.0 || cfg.ratio_band_exit > cfg.ratio_band_enter) {
        throw ConfigError(sec + ".ratio_band_exit must be in (0, ratio_band_enter]");
    }
    if (cfg.ratio_tier_size_scale_min <= 0.0 || cfg.ratio_tier_size_scale_min > 1.0) {
        throw ConfigError(sec + ".ratio_tier_size_scale_min must be in (0, 1]");
    }
    if (cfg.ratio_tier_size_scale_max < 1.0 || cfg.ratio_tier_size_scale_max > 3.0) {
        throw ConfigError(sec + ".ratio_tier_size_scale_max must be in [1, 3]");
    }
    if (node["quote_recovery_enabled"] && node["quote_recovery_enabled"].IsDefined()
        && !node["quote_recovery_enabled"].IsNull()) {
        cfg.quote_recovery_enabled = node["quote_recovery_enabled"].as<bool>();
    }
    if (node["quote_recovery_ratio_threshold"] && node["quote_recovery_ratio_threshold"].IsDefined()
        && !node["quote_recovery_ratio_threshold"].IsNull()) {
        cfg.quote_recovery_ratio_threshold =
            node["quote_recovery_ratio_threshold"].as<double>();
        if (cfg.quote_recovery_ratio_threshold <= 0.0
            || cfg.quote_recovery_ratio_threshold > 1.0) {
            throw ConfigError(sec + ".quote_recovery_ratio_threshold must be in (0, 1]");
        }
    }
    if (node["quote_recovery_undercut_bps"] && node["quote_recovery_undercut_bps"].IsDefined()
        && !node["quote_recovery_undercut_bps"].IsNull()) {
        cfg.quote_recovery_undercut_bps =
            node["quote_recovery_undercut_bps"].as<double>();
        if (cfg.quote_recovery_undercut_bps < 0.0
            || cfg.quote_recovery_undercut_bps > 500.0) {
            throw ConfigError(sec + ".quote_recovery_undercut_bps must be in [0, 500]");
        }
    }
    if (node["xch_ask_throttle_enabled"] && node["xch_ask_throttle_enabled"].IsDefined()
        && !node["xch_ask_throttle_enabled"].IsNull()) {
        cfg.xch_ask_throttle_enabled = node["xch_ask_throttle_enabled"].as<bool>();
    }
    if (node["xch_ask_throttle_caution_xch"] && node["xch_ask_throttle_caution_xch"].IsDefined()
        && !node["xch_ask_throttle_caution_xch"].IsNull()) {
        cfg.xch_ask_throttle_caution_xch = node["xch_ask_throttle_caution_xch"].as<double>();
    }
    if (node["xch_ask_throttle_low_xch"] && node["xch_ask_throttle_low_xch"].IsDefined()
        && !node["xch_ask_throttle_low_xch"].IsNull()) {
        cfg.xch_ask_throttle_low_xch = node["xch_ask_throttle_low_xch"].as<double>();
    }
    if (node["xch_ask_throttle_critical_xch"] && node["xch_ask_throttle_critical_xch"].IsDefined()
        && !node["xch_ask_throttle_critical_xch"].IsNull()) {
        cfg.xch_ask_throttle_critical_xch = node["xch_ask_throttle_critical_xch"].as<double>();
    }
    if (node["xch_ask_throttle_aggressiveness"] && node["xch_ask_throttle_aggressiveness"].IsDefined()
        && !node["xch_ask_throttle_aggressiveness"].IsNull()) {
        cfg.xch_ask_throttle_aggressiveness = node["xch_ask_throttle_aggressiveness"].as<double>();
    }
    if (cfg.xch_ask_throttle_caution_xch <= 0.0) {
        throw ConfigError(sec + ".xch_ask_throttle_caution_xch must be > 0");
    }
    if (cfg.xch_ask_throttle_low_xch <= 0.0) {
        throw ConfigError(sec + ".xch_ask_throttle_low_xch must be > 0");
    }
    if (cfg.xch_ask_throttle_critical_xch < 0.0) {
        throw ConfigError(sec + ".xch_ask_throttle_critical_xch must be >= 0");
    }
    if (!(cfg.xch_ask_throttle_caution_xch > cfg.xch_ask_throttle_low_xch
          && cfg.xch_ask_throttle_low_xch > cfg.xch_ask_throttle_critical_xch)) {
        throw ConfigError(sec + ".xch_ask_throttle thresholds must satisfy caution > low > critical");
    }
    if (cfg.xch_ask_throttle_aggressiveness <= 0.0
        || cfg.xch_ask_throttle_aggressiveness > 3.0) {
        throw ConfigError(sec + ".xch_ask_throttle_aggressiveness must be in (0, 3]");
    }

    // -- Coin pool management -----------------------------------------------
    if (node["coin_pool_target_count"] && node["coin_pool_target_count"].IsDefined()
        && !node["coin_pool_target_count"].IsNull()) {
        cfg.coin_pool_target_count = node["coin_pool_target_count"].as<int>();
        if (cfg.coin_pool_target_count < 0) {
            throw ConfigError(sec + ".coin_pool_target_count must be >= 0");
        }
    }
    if (node["coin_pool_target_xch"] && node["coin_pool_target_xch"].IsDefined()
        && !node["coin_pool_target_xch"].IsNull()) {
        cfg.coin_pool_target_xch = node["coin_pool_target_xch"].as<double>();
        if (cfg.coin_pool_target_xch <= 0.0) {
            throw ConfigError(sec + ".coin_pool_target_xch must be > 0");
        }
    }
    if (node["coin_pool_interval_blocks"] && node["coin_pool_interval_blocks"].IsDefined()
        && !node["coin_pool_interval_blocks"].IsNull()) {
        cfg.coin_pool_interval_blocks = node["coin_pool_interval_blocks"].as<uint32_t>();
    }
    if (node["cat_coin_pool_target_count"] && node["cat_coin_pool_target_count"].IsDefined()
        && !node["cat_coin_pool_target_count"].IsNull()) {
        cfg.cat_coin_pool_target_count = node["cat_coin_pool_target_count"].as<int>();
        if (cfg.cat_coin_pool_target_count < 0) {
            throw ConfigError(sec + ".cat_coin_pool_target_count must be >= 0");
        }
    }
    if (node["cat_coin_pool_target_units"] && node["cat_coin_pool_target_units"].IsDefined()
        && !node["cat_coin_pool_target_units"].IsNull()) {
        cfg.cat_coin_pool_target_units = node["cat_coin_pool_target_units"].as<double>();
        if (cfg.cat_coin_pool_target_units <= 0.0) {
            throw ConfigError(sec + ".cat_coin_pool_target_units must be > 0");
        }
    }
    // [COINPOOL-TOKEN 2026-11-01] Per-token pools: a map of token -> {count,
    // units}.  A malformed entry is an error, not a silent skip: a pool the
    // operator asked for and did not get would look exactly like one that
    // had nothing to split.
    if (node["cat_coin_pool_tokens"] && node["cat_coin_pool_tokens"].IsDefined()
        && !node["cat_coin_pool_tokens"].IsNull()) {
        const YAML::Node tokens = node["cat_coin_pool_tokens"];
        if (!tokens.IsMap()) {
            throw ConfigError(sec + ".cat_coin_pool_tokens must be a map of "
                              "token -> {count, units}");
        }
        cfg.cat_coin_pool_tokens.clear();
        for (const auto& kv : tokens) {
            const std::string token = kv.first.as<std::string>();
            const YAML::Node entry = kv.second;
            const std::string where = sec + ".cat_coin_pool_tokens." + token;
            if (token.empty()) {
                throw ConfigError(sec + ".cat_coin_pool_tokens has an empty token name");
            }
            if (!entry.IsMap() || !entry["count"] || !entry["units"]) {
                throw ConfigError(where + " must be {count: <int>, units: <number>}");
            }
            CatCoinPoolTarget t;
            t.count = entry["count"].as<int>();
            t.units = entry["units"].as<double>();
            if (t.count < 0) {
                throw ConfigError(where + ".count must be >= 0");
            }
            if (!std::isfinite(t.units) || t.units <= 0.0) {
                throw ConfigError(where + ".units must be > 0");
            }
            for (const auto& [seen, _] : cfg.cat_coin_pool_tokens) {
                if (cat_pool_token_key(seen) == cat_pool_token_key(token)) {
                    throw ConfigError(sec + ".cat_coin_pool_tokens lists " + token
                                      + " twice");
                }
            }
            cfg.cat_coin_pool_tokens[token] = t;
        }
    }

    // -- Gap-aware dynamic tier spacing (optional, defaults in StrategyConfig) --
    if (node["gap_aware_spacing"] && node["gap_aware_spacing"].IsDefined()
        && !node["gap_aware_spacing"].IsNull()) {
        cfg.gap_aware_spacing = node["gap_aware_spacing"].as<bool>();
    }
    if (node["min_gap_bps"] && node["min_gap_bps"].IsDefined()
        && !node["min_gap_bps"].IsNull()) {
        cfg.min_gap_bps = node["min_gap_bps"].as<double>();
        if (cfg.min_gap_bps < 0.0) {
            throw ConfigError(sec + ".min_gap_bps must be >= 0");
        }
    }
    if (node["max_gap_scan_bps"] && node["max_gap_scan_bps"].IsDefined()
        && !node["max_gap_scan_bps"].IsNull()) {
        cfg.max_gap_scan_bps = node["max_gap_scan_bps"].as<double>();
        if (cfg.max_gap_scan_bps <= 0.0) {
            throw ConfigError(sec + ".max_gap_scan_bps must be > 0");
        }
    }
    if (node["gap_blend_factor"] && node["gap_blend_factor"].IsDefined()
        && !node["gap_blend_factor"].IsNull()) {
        cfg.gap_blend_factor = node["gap_blend_factor"].as<double>();
        if (cfg.gap_blend_factor < 0.0 || cfg.gap_blend_factor > 1.0) {
            throw ConfigError(sec + ".gap_blend_factor must be in [0, 1]");
        }
    }

    // -- Competitive anchor pricing (optional, defaults in StrategyConfig) --
    if (node["competitive_anchor_enabled"] && node["competitive_anchor_enabled"].IsDefined()
        && !node["competitive_anchor_enabled"].IsNull()) {
        cfg.competitive_anchor_enabled = node["competitive_anchor_enabled"].as<bool>();
    }
    if (node["competitive_anchor_max_distance_bps"] && node["competitive_anchor_max_distance_bps"].IsDefined()
        && !node["competitive_anchor_max_distance_bps"].IsNull()) {
        cfg.competitive_anchor_max_distance_bps = node["competitive_anchor_max_distance_bps"].as<double>();
        if (cfg.competitive_anchor_max_distance_bps <= 0.0) {
            throw ConfigError(sec + ".competitive_anchor_max_distance_bps must be > 0");
        }
    }
    if (node["competitive_anchor_stride_bps"] && node["competitive_anchor_stride_bps"].IsDefined()
        && !node["competitive_anchor_stride_bps"].IsNull()) {
        cfg.competitive_anchor_stride_bps = node["competitive_anchor_stride_bps"].as<double>();
        if (cfg.competitive_anchor_stride_bps <= 0.0) {
            throw ConfigError(sec + ".competitive_anchor_stride_bps must be > 0");
        }
    }

    if (node["no_loss_floor_mode"] && node["no_loss_floor_mode"].IsDefined()
        && !node["no_loss_floor_mode"].IsNull()) {
        cfg.no_loss_floor_mode =
            node["no_loss_floor_mode"].as<std::string>();
        if (cfg.no_loss_floor_mode != "strict"
            && cfg.no_loss_floor_mode != "aging"
            && cfg.no_loss_floor_mode != "off") {
            throw ConfigError(sec + ".no_loss_floor_mode must be one of "
                              "strict | aging | off");
        }
    }

    // [ALWAYSOFFER 2026-08-30] Side-aware BBO sanity thresholds.
    for (const auto& [key, dst] : {
             std::pair<const char*, double*>{
                 "bbo_sanity_max_aggressive_dev",
                 &cfg.bbo_sanity_max_aggressive_dev},
             {"bbo_sanity_max_passive_dev",
              &cfg.bbo_sanity_max_passive_dev},
             {"bbo_sanity_max_mid_dev", &cfg.bbo_sanity_max_mid_dev}}) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull()) {
            *dst = node[key].as<double>();
            if (!(*dst > 0.0) || *dst > 2.0) {
                throw ConfigError(sec + "." + key
                                  + " must be in (0, 2]");
            }
        }
    }

    // [PARANCHOR 2026-08-30] Declared-par anchor sigmas.  (0, 10000] --
    // a zero or negative bar would give a declaration infinite weight.
    for (const auto& [key, dst] : {
             std::pair<const char*, double*>{
                 "fair_value_par_sigma_bps",
                 &cfg.fair_value_par_sigma_bps},
             {"fair_value_par_market_sigma_bps",
              &cfg.fair_value_par_market_sigma_bps}}) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull()) {
            *dst = node[key].as<double>();
            if (!(*dst > 0.0) || *dst > 10'000.0) {
                throw ConfigError(sec + "." + key
                                  + " must be in (0, 10000]");
            }
        }
    }

    // -- Untrustworthy-reference quoting gate (optional, default in StrategyConfig) --
    if (node["dex_print_stale_heartbeats"] && node["dex_print_stale_heartbeats"].IsDefined()
        && !node["dex_print_stale_heartbeats"].IsNull()) {
        cfg.dex_print_stale_heartbeats = node["dex_print_stale_heartbeats"].as<uint32_t>();
    }

    // -- Wallet-RPC polling throttles ([WALLET-LOAD 2026-08-04]) -------------
    if (node["detect_fills_min_age_blocks"]
        && node["detect_fills_min_age_blocks"].IsDefined()
        && !node["detect_fills_min_age_blocks"].IsNull()) {
        cfg.detect_fills_min_age_blocks =
            node["detect_fills_min_age_blocks"].as<uint32_t>();
    }
    if (node["detect_fills_backoff_polls"]
        && node["detect_fills_backoff_polls"].IsDefined()
        && !node["detect_fills_backoff_polls"].IsNull()) {
        cfg.detect_fills_backoff_polls =
            node["detect_fills_backoff_polls"].as<uint32_t>();
    }
    if (node["detect_fills_backoff_interval"]
        && node["detect_fills_backoff_interval"].IsDefined()
        && !node["detect_fills_backoff_interval"].IsNull()) {
        cfg.detect_fills_backoff_interval =
            node["detect_fills_backoff_interval"].as<uint32_t>();
    }

    // -- Adverse-selection-aware tier sizing (optional, defaults in StrategyConfig) --
    if (node["adverse_selection_sizing"] && node["adverse_selection_sizing"].IsDefined()
        && !node["adverse_selection_sizing"].IsNull()) {
        cfg.adverse_selection_sizing = node["adverse_selection_sizing"].as<bool>();
    }
    if (node["adverse_selection_decay"] && node["adverse_selection_decay"].IsDefined()
        && !node["adverse_selection_decay"].IsNull()) {
        cfg.adverse_selection_decay = node["adverse_selection_decay"].as<double>();
        if (cfg.adverse_selection_decay <= 0.0 || cfg.adverse_selection_decay >= 1.0) {
            throw ConfigError(sec + ".adverse_selection_decay must be in (0, 1)");
        }
    }
    if (node["adverse_selection_sigma_threshold"] && node["adverse_selection_sigma_threshold"].IsDefined()
        && !node["adverse_selection_sigma_threshold"].IsNull()) {
        cfg.adverse_selection_sigma_threshold = node["adverse_selection_sigma_threshold"].as<double>();
        if (cfg.adverse_selection_sigma_threshold < 0.0) {
            throw ConfigError(sec + ".adverse_selection_sigma_threshold must be >= 0");
        }
    }

    // -- Fill-rate-weighted adaptive tier sizing (optional, defaults in LiquidityConfig) --
    if (node["fill_rate_sizing"] && node["fill_rate_sizing"].IsDefined()
        && !node["fill_rate_sizing"].IsNull()) {
        cfg.fill_rate_sizing = node["fill_rate_sizing"].as<bool>();
    }
    if (node["fill_rate_blend"] && node["fill_rate_blend"].IsDefined()
        && !node["fill_rate_blend"].IsNull()) {
        cfg.fill_rate_blend = node["fill_rate_blend"].as<double>();
        if (cfg.fill_rate_blend < 0.0 || cfg.fill_rate_blend > 1.0) {
            throw ConfigError(sec + ".fill_rate_blend must be in [0, 1]");
        }
    }
    if (node["fill_rate_lookback_hours"] && node["fill_rate_lookback_hours"].IsDefined()
        && !node["fill_rate_lookback_hours"].IsNull()) {
        cfg.fill_rate_lookback_hours = node["fill_rate_lookback_hours"].as<int>();
        if (cfg.fill_rate_lookback_hours <= 0) {
            throw ConfigError(sec + ".fill_rate_lookback_hours must be > 0");
        }
    }
    if (node["fill_rate_min_pct"] && node["fill_rate_min_pct"].IsDefined()
        && !node["fill_rate_min_pct"].IsNull()) {
        cfg.fill_rate_min_pct = node["fill_rate_min_pct"].as<double>();
        if (cfg.fill_rate_min_pct < 0.0 || cfg.fill_rate_min_pct >= 1.0) {
            throw ConfigError(sec + ".fill_rate_min_pct must be in [0, 1)");
        }
    }

    // -- AMM blend weight for market data feed (optional) --
    if (node["amm_blend_weight"] && node["amm_blend_weight"].IsDefined()
        && !node["amm_blend_weight"].IsNull()) {
        cfg.amm_blend_weight = node["amm_blend_weight"].as<double>();
        if (cfg.amm_blend_weight < 0.0 || cfg.amm_blend_weight > 1.0) {
            throw ConfigError(sec + ".amm_blend_weight must be in [0, 1]");
        }
    }

    // -- Wall-aware retail niche pricing (optional) --
    if (node["wall_size_threshold_xch"] && node["wall_size_threshold_xch"].IsDefined()
        && !node["wall_size_threshold_xch"].IsNull()) {
        cfg.wall_size_threshold_xch = node["wall_size_threshold_xch"].as<double>();
        if (cfg.wall_size_threshold_xch < 0.0) {
            throw ConfigError(sec + ".wall_size_threshold_xch must be >= 0");
        }
    }
    if (node["wall_niche_premium_pct"] && node["wall_niche_premium_pct"].IsDefined()
        && !node["wall_niche_premium_pct"].IsNull()) {
        cfg.wall_niche_premium_pct = node["wall_niche_premium_pct"].as<double>();
        if (cfg.wall_niche_premium_pct < 0.0 || cfg.wall_niche_premium_pct > 1.0) {
            throw ConfigError(sec + ".wall_niche_premium_pct must be in [0, 1]");
        }
    }

    // -- Smart orphan management (optional) --
    // Gueant, Lehalle & Fernandez-Tapia (2013): cost-aware orphan evaluation.
    if (node["orphan_adopt_enabled"] && node["orphan_adopt_enabled"].IsDefined()
        && !node["orphan_adopt_enabled"].IsNull()) {
        cfg.orphan_adopt_enabled = node["orphan_adopt_enabled"].as<bool>();
    }
    if (node["orphan_adverse_threshold"] && node["orphan_adverse_threshold"].IsDefined()
        && !node["orphan_adverse_threshold"].IsNull()) {
        cfg.orphan_adverse_threshold = node["orphan_adverse_threshold"].as<double>();
        if (cfg.orphan_adverse_threshold < 0.0 || cfg.orphan_adverse_threshold > 1.0) {
            throw ConfigError(sec + ".orphan_adverse_threshold must be in [0, 1]");
        }
    }
    if (node["orphan_max_adopt_age_blocks"] && node["orphan_max_adopt_age_blocks"].IsDefined()
        && !node["orphan_max_adopt_age_blocks"].IsNull()) {
        cfg.orphan_max_adopt_age_blocks = node["orphan_max_adopt_age_blocks"].as<std::uint32_t>();
    }
    if (node["orphan_inventory_bonus"] && node["orphan_inventory_bonus"].IsDefined()
        && !node["orphan_inventory_bonus"].IsNull()) {
        cfg.orphan_inventory_bonus = node["orphan_inventory_bonus"].as<double>();
        if (cfg.orphan_inventory_bonus < 0.0 || cfg.orphan_inventory_bonus > 1.0) {
            throw ConfigError(sec + ".orphan_inventory_bonus must be in [0, 1]");
        }
    }

    // -- Cross-pair correlated inventory skewing (optional) --
    if (node["cross_pair_skew_enabled"] && node["cross_pair_skew_enabled"].IsDefined()
        && !node["cross_pair_skew_enabled"].IsNull()) {
        cfg.cross_pair_skew_enabled = node["cross_pair_skew_enabled"].as<bool>();
    }
    if (node["cross_pair_skew_phi"] && node["cross_pair_skew_phi"].IsDefined()
        && !node["cross_pair_skew_phi"].IsNull()) {
        cfg.cross_pair_skew_phi = node["cross_pair_skew_phi"].as<double>();
        if (cfg.cross_pair_skew_phi < 0.0 || cfg.cross_pair_skew_phi > 1.0) {
            throw ConfigError(sec + ".cross_pair_skew_phi must be in [0, 1]");
        }
    }

    // -- PID adaptive spread controller (optional, defaults in StrategyConfig) --
    if (node["pid_spread_enabled"] && node["pid_spread_enabled"].IsDefined()
        && !node["pid_spread_enabled"].IsNull()) {
        cfg.pid_spread_enabled = node["pid_spread_enabled"].as<bool>();
    }
    if (node["pid_target_fill_rate"] && node["pid_target_fill_rate"].IsDefined()
        && !node["pid_target_fill_rate"].IsNull()) {
        cfg.pid_target_fill_rate = node["pid_target_fill_rate"].as<double>();
        if (cfg.pid_target_fill_rate <= 0.0 || cfg.pid_target_fill_rate >= 1.0) {
            throw ConfigError(sec + ".pid_target_fill_rate must be in (0, 1)");
        }
    }
    if (node["pid_kp"] && node["pid_kp"].IsDefined()
        && !node["pid_kp"].IsNull()) {
        cfg.pid_kp = node["pid_kp"].as<double>();
        if (cfg.pid_kp < 0.0) {
            throw ConfigError(sec + ".pid_kp must be >= 0");
        }
    }
    if (node["pid_ki"] && node["pid_ki"].IsDefined()
        && !node["pid_ki"].IsNull()) {
        cfg.pid_ki = node["pid_ki"].as<double>();
        if (cfg.pid_ki < 0.0) {
            throw ConfigError(sec + ".pid_ki must be >= 0");
        }
    }
    if (node["pid_kd"] && node["pid_kd"].IsDefined()
        && !node["pid_kd"].IsNull()) {
        cfg.pid_kd = node["pid_kd"].as<double>();
        if (cfg.pid_kd < 0.0) {
            throw ConfigError(sec + ".pid_kd must be >= 0");
        }
    }
    if (node["pid_ema_alpha"] && node["pid_ema_alpha"].IsDefined()
        && !node["pid_ema_alpha"].IsNull()) {
        cfg.pid_ema_alpha = node["pid_ema_alpha"].as<double>();
        if (cfg.pid_ema_alpha <= 0.0 || cfg.pid_ema_alpha >= 1.0) {
            throw ConfigError(sec + ".pid_ema_alpha must be in (0, 1)");
        }
    }
    if (node["pid_min_mult"] && node["pid_min_mult"].IsDefined()
        && !node["pid_min_mult"].IsNull()) {
        cfg.pid_min_mult = node["pid_min_mult"].as<double>();
        if (cfg.pid_min_mult <= 0.0 || cfg.pid_min_mult > 1.0) {
            throw ConfigError(sec + ".pid_min_mult must be in (0, 1]");
        }
    }
    if (node["pid_max_mult"] && node["pid_max_mult"].IsDefined()
        && !node["pid_max_mult"].IsNull()) {
        cfg.pid_max_mult = node["pid_max_mult"].as<double>();
        if (cfg.pid_max_mult < 1.0 || cfg.pid_max_mult > 5.0) {
            throw ConfigError(sec + ".pid_max_mult must be in [1, 5]");
        }
    }
    if (node["pid_integral_max"] && node["pid_integral_max"].IsDefined()
        && !node["pid_integral_max"].IsNull()) {
        cfg.pid_integral_max = node["pid_integral_max"].as<double>();
        if (cfg.pid_integral_max <= 0.0) {
            throw ConfigError(sec + ".pid_integral_max must be > 0");
        }
    }
    if (node["pid_warmup_blocks"] && node["pid_warmup_blocks"].IsDefined()
        && !node["pid_warmup_blocks"].IsNull()) {
        cfg.pid_warmup_blocks = node["pid_warmup_blocks"].as<uint32_t>();
    }

    // -- Adaptive competitiveness-threshold PID (v0.7.48) ---------------------
    if (node["comp_pid_enabled"] && node["comp_pid_enabled"].IsDefined()
        && !node["comp_pid_enabled"].IsNull()) {
        cfg.comp_pid_enabled = node["comp_pid_enabled"].as<bool>();
    }
    if (node["comp_pid_target_fill_rate"] && node["comp_pid_target_fill_rate"].IsDefined()
        && !node["comp_pid_target_fill_rate"].IsNull()) {
        cfg.comp_pid_target_fill_rate = node["comp_pid_target_fill_rate"].as<double>();
        if (cfg.comp_pid_target_fill_rate <= 0.0
            || cfg.comp_pid_target_fill_rate >= 1.0) {
            throw ConfigError(sec + ".comp_pid_target_fill_rate must be in (0, 1)");
        }
    }
    if (node["comp_pid_kp"] && node["comp_pid_kp"].IsDefined()
        && !node["comp_pid_kp"].IsNull()) {
        cfg.comp_pid_kp = node["comp_pid_kp"].as<double>();
        if (cfg.comp_pid_kp < 0.0) {
            throw ConfigError(sec + ".comp_pid_kp must be >= 0");
        }
    }
    if (node["comp_pid_ki"] && node["comp_pid_ki"].IsDefined()
        && !node["comp_pid_ki"].IsNull()) {
        cfg.comp_pid_ki = node["comp_pid_ki"].as<double>();
        if (cfg.comp_pid_ki < 0.0) {
            throw ConfigError(sec + ".comp_pid_ki must be >= 0");
        }
    }
    if (node["comp_pid_kd"] && node["comp_pid_kd"].IsDefined()
        && !node["comp_pid_kd"].IsNull()) {
        cfg.comp_pid_kd = node["comp_pid_kd"].as<double>();
        if (cfg.comp_pid_kd < 0.0) {
            throw ConfigError(sec + ".comp_pid_kd must be >= 0");
        }
    }
    if (node["comp_pid_ema_alpha"] && node["comp_pid_ema_alpha"].IsDefined()
        && !node["comp_pid_ema_alpha"].IsNull()) {
        cfg.comp_pid_ema_alpha = node["comp_pid_ema_alpha"].as<double>();
        if (cfg.comp_pid_ema_alpha <= 0.0 || cfg.comp_pid_ema_alpha >= 1.0) {
            throw ConfigError(sec + ".comp_pid_ema_alpha must be in (0, 1)");
        }
    }
    if (node["comp_pid_integral_max"] && node["comp_pid_integral_max"].IsDefined()
        && !node["comp_pid_integral_max"].IsNull()) {
        cfg.comp_pid_integral_max = node["comp_pid_integral_max"].as<double>();
        if (cfg.comp_pid_integral_max <= 0.0) {
            throw ConfigError(sec + ".comp_pid_integral_max must be > 0");
        }
    }
    if (node["comp_pid_warmup_blocks"] && node["comp_pid_warmup_blocks"].IsDefined()
        && !node["comp_pid_warmup_blocks"].IsNull()) {
        cfg.comp_pid_warmup_blocks = node["comp_pid_warmup_blocks"].as<uint32_t>();
    }
    if (node["comp_pid_min_offset"] && node["comp_pid_min_offset"].IsDefined()
        && !node["comp_pid_min_offset"].IsNull()) {
        cfg.comp_pid_min_offset = node["comp_pid_min_offset"].as<int>();
        if (cfg.comp_pid_min_offset < -10 || cfg.comp_pid_min_offset > 0) {
            throw ConfigError(sec + ".comp_pid_min_offset must be in [-10, 0]");
        }
    }
    if (node["comp_pid_max_offset"] && node["comp_pid_max_offset"].IsDefined()
        && !node["comp_pid_max_offset"].IsNull()) {
        cfg.comp_pid_max_offset = node["comp_pid_max_offset"].as<int>();
        if (cfg.comp_pid_max_offset < 0 || cfg.comp_pid_max_offset > 10) {
            throw ConfigError(sec + ".comp_pid_max_offset must be in [0, 10]");
        }
    }
    if (cfg.comp_pid_min_offset > cfg.comp_pid_max_offset) {
        throw ConfigError(sec + ".comp_pid_min_offset must be <= comp_pid_max_offset");
    }

    // -- [S39] Unreachable PID clamps ------------------------------------
    // A clamp the gains can never reach is not a safety bound, it is
    // decoration that reads as a tuned value. config.yaml:216 ships
    // pid_min_mult: 0.7 while the gain budget (kp*target + ki*integral_max
    // = 0.18) floors the multiplier at 0.820 -- measured across 5,287 live
    // ticks in which 0.820 is the minimum ever observed.
    //
    // WARN, NEVER THROW. The check above is a contradiction that cannot be
    // resolved, so it refuses. This one resolves deterministically, and the
    // config.hpp DEFAULTS carry the same problem (pid_target_fill_rate{0.10}
    // with pid_integral_max{2.0} against pid_min_mult{0.70}), so a throw
    // would reject a bare config, a fresh deployment, config.example.yaml --
    // which has no pid_* keys at all -- and every load_config case in
    // cpp/tests/test_config.cpp, whose kMinimalValidYaml has none either.
    // Refusing to boot over a value that has never once bound would be a
    // self-inflicted outage. The engine derives the effective clamp anyway
    // (strategy::effective_pid_min_mult); this only tells the operator.
    {
        const strategy::PidGains spread_gains{
            cfg.pid_kp, cfg.pid_ki, cfg.pid_kd, cfg.pid_target_fill_rate,
            cfg.pid_ema_alpha, cfg.pid_integral_max, cfg.pid_warmup_blocks};
        strategy::PidReachabilityFinding f{};
        if (strategy::spread_pid_min_mult_is_unreachable(
                cfg.pid_min_mult, spread_gains, f)) {
            spdlog::warn("[Config] {}.pid_min_mult ({:.3f}) is UNREACHABLE: "
                         "the gain budget kp*target + ki*integral_max = "
                         "{:.4f} floors the multiplier at {:.3f}, so this "
                         "clamp can never bind. Set it to {:.3f} or widen the "
                         "gains -- as written it reads as a tuned safety "
                         "bound and is not one.",
                         sec, f.configured, f.authority, f.reachable,
                         f.reachable);
        }

        const strategy::PidGains comp_gains{
            cfg.comp_pid_kp, cfg.comp_pid_ki, cfg.comp_pid_kd,
            cfg.comp_pid_target_fill_rate, cfg.comp_pid_ema_alpha,
            cfg.comp_pid_integral_max, cfg.comp_pid_warmup_blocks};
        strategy::PidReachabilityFinding g{};
        if (strategy::comp_pid_min_offset_is_unreachable(
                cfg.comp_pid_min_offset, comp_gains, g)) {
            spdlog::warn("[Config] {}.comp_pid_min_offset ({:.0f}) is "
                         "UNREACHABLE: the gain budget {:.4f} bottoms the "
                         "offset at {:.0f}. Widening this clamp changes "
                         "nothing -- the floor is the gain budget, not the "
                         "clamp.",
                         sec, g.configured, g.authority, g.reachable);
        }
    }

    // [PACE 2026-09-13] Cross-key rules, checked with pace on or off.  Each
    // message names both keys, and the comparisons are written so a NaN
    // (already rejected by the finiteness test) would pass them rather than
    // throw for the wrong reason.
    if (cfg.pace_exit_tol_mult >= cfg.pace_enter_tol_mult) {
        throw ConfigError(sec + ".pace_exit_tol_mult (" + std::to_string(cfg.pace_exit_tol_mult)
                          + ") must be below " + sec + ".pace_enter_tol_mult ("
                          + std::to_string(cfg.pace_enter_tol_mult) + ")");
    }
    if (cfg.pace_min_tier_units > cfg.pace_max_tier_units) {
        throw ConfigError(sec + ".pace_min_tier_units (" + std::to_string(cfg.pace_min_tier_units)
                          + ") must be <= " + sec + ".pace_max_tier_units ("
                          + std::to_string(cfg.pace_max_tier_units) + ")");
    }
    if (cfg.pace_enabled) {
        for (const std::string& asset : cfg.pace_assets) {
            if (asset == "XCH") {
                throw ConfigError(sec + ".pace_assets must not contain XCH (pace manages CAT "
                                  "quote assets only)");
            }
            if (cfg.asset_target_allocations.count(asset) == 0u) {
                throw ConfigError(sec + ".pace_assets: " + asset + " has no entry in " + sec
                                  + ".asset_target_allocations -- pace needs a target to sell toward");
            }
            const auto tol_it = cfg.asset_target_tolerances.find(asset);
            if (tol_it == cfg.asset_target_tolerances.end() || !(tol_it->second > 0.0)) {
                throw ConfigError(sec + ".pace_assets: " + asset + " needs a tolerance > 0 in " + sec
                                  + ".asset_target_tolerances -- its enter and exit levels are "
                                  "target + multiplier x tolerance");
            }
        }
        if (cfg.pace_max_fair_value_sigma_bps > cfg.fair_value_max_sigma_bps) {
            throw ConfigError(sec + ".pace_max_fair_value_sigma_bps ("
                              + std::to_string(cfg.pace_max_fair_value_sigma_bps) + ") must be <= "
                              + sec + ".fair_value_max_sigma_bps ("
                              + std::to_string(cfg.fair_value_max_sigma_bps)
                              + "): a fair value past that ceiling is never returned, so a higher "
                                "pace ceiling would be a silent no-op");
        }
        if (cfg.pace_assets.empty()) {
            spdlog::warn("[Config] strategy.pace_enabled is true but strategy.pace_assets is empty "
                         "-- the pace controller is inert");
        }
    }

    return cfg;
}

RiskConfig parse_risk(const YAML::Node& root)
{
    const std::string sec = "risk";
    if (!root[sec] || !root[sec].IsMap()) {
        throw ConfigError("'" + sec + "' section is required and must be a map");
    }
    const YAML::Node& node = root[sec];

    RiskConfig cfg;
    cfg.soft_limit_pct          = read_fraction(node, "soft_limit_pct", sec);
    cfg.hard_limit_pct          = read_fraction(node, "hard_limit_pct", sec);
    cfg.single_cat_cap_pct      = read_fraction(node, "single_cat_cap_pct", sec);
    cfg.kelly_fraction          = read_fraction(node, "kelly_fraction", sec);
    cfg.max_capital_per_pair_pct = read_fraction(node, "max_capital_per_pair_pct", sec);

    // Hard limit must exceed soft limit to maintain a meaningful escalation.
    if (cfg.hard_limit_pct <= cfg.soft_limit_pct) {
        throw ConfigError(sec + ".hard_limit_pct ("
                          + std::to_string(cfg.hard_limit_pct)
                          + ") must be greater than soft_limit_pct ("
                          + std::to_string(cfg.soft_limit_pct) + ")");
    }

    // -- Circuit breaker parameters (all optional with safe defaults) ---------

    // [DRAWDOWN-EQUITY 2026-08-04] The drawdown key was RENAMED when its
    // semantics changed from "fraction of the P&L high-water mark" to
    // "fraction of portfolio equity".  A stale P&L-calibrated value (the
    // live 0.05 fired a false trip on a ~5% XCH retrace) must not silently
    // apply to equity semantics, so the old key is a hard error with a
    // migration message rather than being ignored.
    if (node["max_drawdown_pct"] && node["max_drawdown_pct"].IsDefined()
            && !node["max_drawdown_pct"].IsNull()) {
        throw ConfigError(sec + ".max_drawdown_pct has been renamed to "
                          + sec + ".max_drawdown_frac and is now measured "
                          "against PORTFOLIO EQUITY, not the P&L high-water "
                          "mark. Remove the old key; the recalibrated "
                          "default is 0.10 (10% of equity).");
    }

    // max_drawdown_frac: equity drawdown threshold in (0, 1].
    // Default 0.10 (10% of portfolio equity).
    if (node["max_drawdown_frac"] && node["max_drawdown_frac"].IsDefined()
            && !node["max_drawdown_frac"].IsNull()) {
        cfg.max_drawdown_frac = node["max_drawdown_frac"].as<double>();
        if (!(cfg.max_drawdown_frac > 0.0 && cfg.max_drawdown_frac <= 1.0)) {
            throw ConfigError(sec + ".max_drawdown_frac must be in (0, 1]; got "
                              + std::to_string(cfg.max_drawdown_frac));
        }
    }

    // breaker_realert_minutes: minimum minutes between repeat CRITICAL
    // breaker alerts while the engine stays paused on the same condition.
    if (node["breaker_realert_minutes"] && node["breaker_realert_minutes"].IsDefined()
            && !node["breaker_realert_minutes"].IsNull()) {
        int64_t v = node["breaker_realert_minutes"].as<int64_t>();
        if (v < 1 || v > 1440) {
            throw ConfigError(sec + ".breaker_realert_minutes must be in "
                              "[1, 1440]; got " + std::to_string(v));
        }
        cfg.breaker_realert_minutes = static_cast<uint32_t>(v);
    }

    // [S31] The dead man's switch threshold.  0 disables it.
    if (node["watchdog_stall_seconds"]
            && node["watchdog_stall_seconds"].IsDefined()
            && !node["watchdog_stall_seconds"].IsNull()) {
        // read_uint32 range-checks through int64. Parsing straight to
        // uint32 let YAML `-1` wrap to UINT32_MAX -- arming the switch with a
        // ~136-year threshold, which reads as "configured" and behaves as
        // "disabled". The one value that must survive is 0, which this
        // helper accepts.
        cfg.watchdog_stall_seconds =
            read_uint32(node, "watchdog_stall_seconds", "risk");
    }

    // [S20 2026-08-24] valuation_carry_ttl_blocks: heartbeats an asset's
    // carried USD price keeps PEAK-UPDATE authority without a fresh
    // valuation-grade print.  Expiry freezes the drawdown peak; it does
    // NOT disarm either breaker (they stay armed against the frozen peak).
    // 0 disables the expiry.
    if (node["valuation_carry_ttl_blocks"]
            && node["valuation_carry_ttl_blocks"].IsDefined()
            && !node["valuation_carry_ttl_blocks"].IsNull()) {
        int64_t v = node["valuation_carry_ttl_blocks"].as<int64_t>();
        if (v < 0 || v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            throw ConfigError(sec + ".valuation_carry_ttl_blocks must be >= 0; got "
                              + std::to_string(v));
        }
        cfg.valuation_carry_ttl_blocks = static_cast<uint32_t>(v);
    }

    // drawdown_grace_blocks: blocks to skip drawdown check at startup [0, UINT32_MAX].
    // Default 100.  Allows the engine to absorb small initial losses before
    // the circuit breaker is armed (T8-03).
    if (node["drawdown_grace_blocks"] && node["drawdown_grace_blocks"].IsDefined()
            && !node["drawdown_grace_blocks"].IsNull()) {
        int64_t v = node["drawdown_grace_blocks"].as<int64_t>();
        if (v < 0 || v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            throw ConfigError(sec + ".drawdown_grace_blocks must be >= 0; got "
                              + std::to_string(v));
        }
        cfg.drawdown_grace_blocks = static_cast<uint32_t>(v);
    }

    // loss_window_blocks: rolling window in blocks in [1, UINT32_MAX].
    // Default 1152 (~10 h).  Parsed as int64 so we can detect negative /
    // out-of-range values before casting.
    if (node["loss_window_blocks"] && node["loss_window_blocks"].IsDefined()
            && !node["loss_window_blocks"].IsNull()) {
        int64_t wblocks = node["loss_window_blocks"].as<int64_t>();
        if (wblocks < 1
                || wblocks > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            throw ConfigError(sec + ".loss_window_blocks must be in [1, "
                              + std::to_string(std::numeric_limits<uint32_t>::max())
                              + "]; got " + std::to_string(wblocks));
        }
        cfg.loss_window_blocks = static_cast<uint32_t>(wblocks);
    }

    // max_window_loss_bps: max loss in bps within the window, in [0, 10000].
    // A value of 0 disables the rolling-window circuit breaker.
    // Upper-bound 10000 (= 100%) prevents float->Mojo overflow at the use site.
    if (node["max_window_loss_bps"] && node["max_window_loss_bps"].IsDefined()
            && !node["max_window_loss_bps"].IsNull()) {
        cfg.max_window_loss_bps = node["max_window_loss_bps"].as<double>();
        if (!(cfg.max_window_loss_bps >= 0.0 && cfg.max_window_loss_bps <= 10000.0)) {
            throw ConfigError(sec + ".max_window_loss_bps must be in [0, 10000]; got "
                              + std::to_string(cfg.max_window_loss_bps));
        }
    }

    // flash_crash_threshold_pct: flash crash drop threshold in (0, 1].
    if (node["flash_crash_threshold_pct"] && node["flash_crash_threshold_pct"].IsDefined()
            && !node["flash_crash_threshold_pct"].IsNull()) {
        cfg.flash_crash_threshold_pct = node["flash_crash_threshold_pct"].as<double>();
        if (!(cfg.flash_crash_threshold_pct > 0.0 && cfg.flash_crash_threshold_pct <= 1.0)) {
            throw ConfigError(sec + ".flash_crash_threshold_pct must be in (0, 1]; got "
                              + std::to_string(cfg.flash_crash_threshold_pct));
        }
    }

    // flash_crash_window_blocks: how much history the crash detector scans.
    // 0 = the whole retained buffer (pre-S12 behaviour), permitted but
    // deliberate: it restores the latch-on-one-print failure mode.
    if (node["flash_crash_window_blocks"] && node["flash_crash_window_blocks"].IsDefined()
            && !node["flash_crash_window_blocks"].IsNull()) {
        int64_t v = node["flash_crash_window_blocks"].as<int64_t>();
        if (v < 0 || v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            throw ConfigError(sec + ".flash_crash_window_blocks must be in [0, "
                              + std::to_string(std::numeric_limits<uint32_t>::max())
                              + "]; got " + std::to_string(v));
        }
        // A drawdown needs two samples.  window=1 would select a single
        // entry, run zero comparisons, and silently DISABLE the detector --
        // only 0 (whole history) is a documented special value.
        if (v == 1) {
            throw ConfigError(sec + ".flash_crash_window_blocks must be 0 "
                              "(whole history) or >= 2; a one-sample window "
                              "can never detect a drop");
        }
        cfg.flash_crash_window_blocks = static_cast<uint32_t>(v);
    }

    // [STALEHIST 2026-10-22] 0 = never treat a pair's history as stale.
    if (node["flash_crash_stale_history_blocks"]
            && node["flash_crash_stale_history_blocks"].IsDefined()
            && !node["flash_crash_stale_history_blocks"].IsNull()) {
        int64_t v = node["flash_crash_stale_history_blocks"].as<int64_t>();
        if (v < 0 || v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            throw ConfigError(sec + ".flash_crash_stale_history_blocks must be in [0, "
                              + std::to_string(std::numeric_limits<uint32_t>::max())
                              + "]; got " + std::to_string(v));
        }
        cfg.flash_crash_stale_history_blocks = static_cast<uint32_t>(v);
    }

    // [WIDEBOOK 2026-10-29] 0 = every sample counts. A spread is below
    // 20,000 bps by construction ((ask - bid) / mid < 2), so a larger
    // value is accepted and simply never excludes anything.
    if (node["flash_crash_max_spread_bps"]
            && node["flash_crash_max_spread_bps"].IsDefined()
            && !node["flash_crash_max_spread_bps"].IsNull()) {
        cfg.flash_crash_max_spread_bps =
            node["flash_crash_max_spread_bps"].as<double>();
        if (!(std::isfinite(cfg.flash_crash_max_spread_bps)
              && cfg.flash_crash_max_spread_bps >= 0.0)) {
            throw ConfigError(sec + ".flash_crash_max_spread_bps must be a "
                              "finite number >= 0; got "
                              + std::to_string(cfg.flash_crash_max_spread_bps));
        }
    }

    // recovery_stable_blocks_phase1: blocks that must be stable for Crash->Recovery.
    if (node["recovery_stable_blocks_phase1"] && node["recovery_stable_blocks_phase1"].IsDefined()
            && !node["recovery_stable_blocks_phase1"].IsNull()) {
        int64_t v = node["recovery_stable_blocks_phase1"].as<int64_t>();
        if (v < 1 || v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            throw ConfigError(sec + ".recovery_stable_blocks_phase1 must be >= 1; got "
                              + std::to_string(v));
        }
        cfg.recovery_stable_blocks_phase1 = static_cast<uint32_t>(v);
    }

    // recovery_stable_blocks_phase2: blocks that must be stable for Recovery->Normal.
    if (node["recovery_stable_blocks_phase2"] && node["recovery_stable_blocks_phase2"].IsDefined()
            && !node["recovery_stable_blocks_phase2"].IsNull()) {
        int64_t v = node["recovery_stable_blocks_phase2"].as<int64_t>();
        if (v < 1 || v > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            throw ConfigError(sec + ".recovery_stable_blocks_phase2 must be >= 1; got "
                              + std::to_string(v));
        }
        cfg.recovery_stable_blocks_phase2 = static_cast<uint32_t>(v);
    }

    // recovery_stability_band_pct: max price deviation for stability check in (0, 1].
    if (node["recovery_stability_band_pct"] && node["recovery_stability_band_pct"].IsDefined()
            && !node["recovery_stability_band_pct"].IsNull()) {
        cfg.recovery_stability_band_pct = node["recovery_stability_band_pct"].as<double>();
        if (!(cfg.recovery_stability_band_pct > 0.0 && cfg.recovery_stability_band_pct <= 1.0)) {
            throw ConfigError(sec + ".recovery_stability_band_pct must be in (0, 1]; got "
                              + std::to_string(cfg.recovery_stability_band_pct));
        }
    }

    // -- Circuit-breaker rebalance (T7-09) -----------------------------------
    if (node["circuit_breaker_enabled"] && node["circuit_breaker_enabled"].IsDefined()
            && !node["circuit_breaker_enabled"].IsNull()) {
        cfg.circuit_breaker_enabled = node["circuit_breaker_enabled"].as<bool>();
    }

    if (node["circuit_breaker_hard_limit_ratio"] && node["circuit_breaker_hard_limit_ratio"].IsDefined()
            && !node["circuit_breaker_hard_limit_ratio"].IsNull()) {
        cfg.circuit_breaker_hard_limit_ratio = node["circuit_breaker_hard_limit_ratio"].as<double>();
        if (!(cfg.circuit_breaker_hard_limit_ratio > 0.0 && cfg.circuit_breaker_hard_limit_ratio <= 1.0)) {
            throw ConfigError(sec + ".circuit_breaker_hard_limit_ratio must be in (0, 1]; got "
                              + std::to_string(cfg.circuit_breaker_hard_limit_ratio));
        }
    }

    if (node["circuit_breaker_age_multiplier"] && node["circuit_breaker_age_multiplier"].IsDefined()
            && !node["circuit_breaker_age_multiplier"].IsNull()) {
        cfg.circuit_breaker_age_multiplier = node["circuit_breaker_age_multiplier"].as<double>();
        if (!(cfg.circuit_breaker_age_multiplier >= 1.0)) {
            throw ConfigError(sec + ".circuit_breaker_age_multiplier must be >= 1.0; got "
                              + std::to_string(cfg.circuit_breaker_age_multiplier));
        }
    }

    if (node["circuit_breaker_max_loss_bps"] && node["circuit_breaker_max_loss_bps"].IsDefined()
            && !node["circuit_breaker_max_loss_bps"].IsNull()) {
        cfg.circuit_breaker_max_loss_bps = node["circuit_breaker_max_loss_bps"].as<double>();
        if (!(cfg.circuit_breaker_max_loss_bps >= 0.0 && cfg.circuit_breaker_max_loss_bps <= 500.0)) {
            throw ConfigError(sec + ".circuit_breaker_max_loss_bps must be in [0, 500]; got "
                              + std::to_string(cfg.circuit_breaker_max_loss_bps));
        }
    }

    return cfg;
}

VolatilityConfig parse_volatility(const YAML::Node& root)
{
    const std::string sec = "volatility";
    if (!root[sec] || !root[sec].IsMap()) {
        throw ConfigError("'" + sec + "' section is required and must be a map");
    }
    const YAML::Node& node = root[sec];

    VolatilityConfig cfg;
    cfg.lookback_blocks = read_uint32_positive(node, "lookback_blocks", sec);
    cfg.yz_alpha        = read_fraction_open(node, "yz_alpha", sec);

    // [T5-CR6] Optional: candle aggregation window.  Default 10.
    if (node["candle_aggregation_blocks"] && node["candle_aggregation_blocks"].IsDefined()
        && !node["candle_aggregation_blocks"].IsNull()) {
        auto agg = node["candle_aggregation_blocks"].as<uint32_t>();
        if (agg == 0) {
            throw ConfigError(sec + ".candle_aggregation_blocks must be >= 1");
        }
        cfg.candle_aggregation_blocks = agg;
    }

    return cfg;
}

MonitoringConfig parse_monitoring(const YAML::Node& root)
{
    const std::string sec = "monitoring";
    if (!root[sec] || !root[sec].IsMap()) {
        throw ConfigError("'" + sec + "' section is required and must be a map");
    }
    const YAML::Node& node = root[sec];

    MonitoringConfig cfg;
    cfg.prometheus_port   = read_port(node, "prometheus_port", sec);
    // Telegram fields are optional; empty means alerts are disabled.
    cfg.telegram_bot_token = read_string_opt(node, "telegram_bot_token", "");
    cfg.telegram_chat_id   = read_string_opt(node, "telegram_chat_id", "");

    // If one Telegram field is set, both must be set.
    bool has_token = !cfg.telegram_bot_token.empty();
    bool has_chat  = !cfg.telegram_chat_id.empty();
    if (has_token != has_chat) {
        throw ConfigError(sec + ": telegram_bot_token and telegram_chat_id "
                          "must both be set or both be empty");
    }

    return cfg;
}

DatabaseConfig parse_database(const YAML::Node& root)
{
    const std::string sec = "database";
    if (!root[sec] || !root[sec].IsMap()) {
        throw ConfigError("'" + sec + "' section is required and must be a map");
    }
    const YAML::Node& node = root[sec];

    DatabaseConfig cfg;
    cfg.path = expand_tilde(read_string(node, "path", sec));

    return cfg;
}

DepegConfig parse_depeg(const YAML::Node& root)
{
    const std::string sec = "depeg";
    DepegConfig cfg;  // All fields have sensible defaults.

    // Section is optional; return defaults if absent.
    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    if (node["enabled"] && node["enabled"].IsDefined()
        && !node["enabled"].IsNull()) {
        cfg.enabled = node["enabled"].as<bool>();
    }
    if (node["default_warn_pct"] && node["default_warn_pct"].IsDefined()
        && !node["default_warn_pct"].IsNull()) {
        cfg.default_warn_pct = node["default_warn_pct"].as<double>();
        if (!(cfg.default_warn_pct > 0.0)) {
            throw ConfigError(sec + ".default_warn_pct must be > 0");
        }
    }
    if (node["default_bail_pct"] && node["default_bail_pct"].IsDefined()
        && !node["default_bail_pct"].IsNull()) {
        cfg.default_bail_pct = node["default_bail_pct"].as<double>();
        if (!(cfg.default_bail_pct > 0.0)) {
            throw ConfigError(sec + ".default_bail_pct must be > 0");
        }
    }
    if (node["default_sustained_blocks"] && node["default_sustained_blocks"].IsDefined()
        && !node["default_sustained_blocks"].IsNull()) {
        cfg.default_sustained_blocks = node["default_sustained_blocks"].as<uint32_t>();
    }
    if (node["auto_disable_pair"] && node["auto_disable_pair"].IsDefined()
        && !node["auto_disable_pair"].IsNull()) {
        cfg.auto_disable_pair = node["auto_disable_pair"].as<bool>();
    }
    if (node["alert_on_warn"] && node["alert_on_warn"].IsDefined()
        && !node["alert_on_warn"].IsNull()) {
        cfg.alert_on_warn = node["alert_on_warn"].as<bool>();
    }
    if (node["alert_on_bail"] && node["alert_on_bail"].IsDefined()
        && !node["alert_on_bail"].IsNull()) {
        cfg.alert_on_bail = node["alert_on_bail"].as<bool>();
    }

    if (cfg.default_bail_pct <= cfg.default_warn_pct) {
        throw ConfigError(sec + ".default_bail_pct ("
                          + std::to_string(cfg.default_bail_pct)
                          + ") must be greater than default_warn_pct ("
                          + std::to_string(cfg.default_warn_pct) + ")");
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_arbitrage -- optional `arbitrage:` section.
// ---------------------------------------------------------------------------
ArbitrageSettings parse_arbitrage(const YAML::Node& root)
{
    const std::string sec = "arbitrage";
    ArbitrageSettings cfg;  // All fields have sensible defaults.

    // Section is optional; return defaults if absent.
    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_dbl = [&](const char* key, double& out, double lo = 0.0) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull()) {
            out = node[key].as<double>();
            if (out < lo)
                throw ConfigError(sec + "." + key + " must be >= "
                                  + std::to_string(lo));
        }
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };

    read_bool("enabled",                        cfg.enabled);

    // Triangular
    read_dbl ("triangular_min_profit_bps",      cfg.triangular_min_profit_bps);
    read_dbl ("triangular_slippage_bps",        cfg.triangular_slippage_bps);
    read_dbl ("triangular_per_leg_fee_bps",     cfg.triangular_per_leg_fee_bps);
    read_u32 ("triangular_max_legs",            cfg.triangular_max_legs);

    // CEX-DEX
    read_dbl ("cex_dex_min_edge_bps",           cfg.cex_dex_min_edge_bps);
    read_dbl ("cex_dex_max_edge_bps",           cfg.cex_dex_max_edge_bps);
    read_dbl ("cex_fee_bps",                    cfg.cex_fee_bps);
    read_dbl ("bridge_fee_bps",                 cfg.bridge_fee_bps);
    read_dbl ("cex_dex_confidence_cap",         cfg.cex_dex_confidence_cap);
    read_dbl ("cex_reference_half_spread_bps",  cfg.cex_reference_half_spread_bps);

    // Cross-DEX
    read_dbl ("cross_dex_min_edge_bps",         cfg.cross_dex_min_edge_bps);
    read_dbl ("tibetswap_fee_bps",              cfg.tibetswap_fee_bps);
    read_dbl ("dexie_fee_bps",                  cfg.dexie_fee_bps);

    // Cross-Bridge
    read_dbl ("cross_bridge_min_edge_bps",      cfg.cross_bridge_min_edge_bps);
    read_dbl ("bridge_cost_bps",                cfg.bridge_cost_bps);

    // Crossed-book (intra-DEX)
    read_bool("crossed_book_enabled",           cfg.crossed_book_enabled);
    read_dbl ("crossed_book_min_edge_bps",      cfg.crossed_book_min_edge_bps);
    read_dbl ("crossed_book_max_take_xch",      cfg.crossed_book_max_take_xch, 0.001);
    read_bool("cancel_worst_to_free",           cfg.cancel_worst_to_free);

    // Midpoint recycling
    read_bool("midpoint_recycling_enabled",             cfg.midpoint_recycling_enabled);
    read_dbl ("midpoint_recycling_band_bps",            cfg.midpoint_recycling_band_bps);
    read_dbl ("midpoint_recycling_max_take_xch",        cfg.midpoint_recycling_max_take_xch, 0.001);
    read_dbl ("midpoint_recycling_min_take_xch",        cfg.midpoint_recycling_min_take_xch, 0.001);
    read_u32 ("midpoint_recycling_cooldown_blocks",     cfg.midpoint_recycling_cooldown_blocks);
    read_u32 ("midpoint_recycling_max_takes_per_block", cfg.midpoint_recycling_max_takes_per_block);
    read_dbl ("midpoint_recycling_daily_take_xch_cap",  cfg.midpoint_recycling_daily_take_xch_cap, 0.001);
    read_u32 ("midpoint_recycling_epoch_blocks",        cfg.midpoint_recycling_epoch_blocks);
    read_dbl ("midpoint_recycling_min_expected_edge_bps", cfg.midpoint_recycling_min_expected_edge_bps);
    read_dbl ("midpoint_recycling_fee_buffer_bps",      cfg.midpoint_recycling_fee_buffer_bps);
    read_dbl ("midpoint_recycling_toxicity_buffer_bps", cfg.midpoint_recycling_toxicity_buffer_bps);
    read_dbl ("midpoint_recycling_slippage_buffer_bps", cfg.midpoint_recycling_slippage_buffer_bps);
    read_dbl ("midpoint_recycling_inventory_ratio_cap", cfg.midpoint_recycling_inventory_ratio_cap, 0.01);
    read_bool("midpoint_recycling_require_cex_ref",     cfg.midpoint_recycling_require_cex_ref);
    read_u32 ("midpoint_recycling_max_cex_age_blocks",  cfg.midpoint_recycling_max_cex_age_blocks);
    read_dbl ("midpoint_recycling_vpin_max",            cfg.midpoint_recycling_vpin_max, 0.01);
    if (node["midpoint_recycling_pairs"] && node["midpoint_recycling_pairs"].IsSequence()) {
        cfg.midpoint_recycling_pairs.clear();
        for (const auto& item : node["midpoint_recycling_pairs"]) {
            cfg.midpoint_recycling_pairs.push_back(item.as<std::string>());
        }
    }

    // Cross-stablecoin arbitrage
    read_bool("cross_stable_arb_enabled",       cfg.cross_stable_arb_enabled);
    read_dbl ("cross_stable_min_edge_bps",      cfg.cross_stable_min_edge_bps);
    read_dbl ("cross_stable_max_take_xch",      cfg.cross_stable_max_take_xch, 0.001);
    read_dbl ("cross_stable_arm_edge_bps",      cfg.cross_stable_arm_edge_bps);
    read_dbl ("cross_stable_disarm_edge_bps",   cfg.cross_stable_disarm_edge_bps);
    read_u32 ("cross_stable_arm_observations",  cfg.cross_stable_arm_observations);
    read_bool("cross_stable_execute_when_armed",
              cfg.cross_stable_execute_when_armed);

    if (cfg.cross_stable_disarm_edge_bps >= cfg.cross_stable_arm_edge_bps) {
        throw ConfigError(sec + ".cross_stable_disarm_edge_bps must be < "
                                ".cross_stable_arm_edge_bps, or the state "
                                "machine has no hysteresis and will flap");
    }
    if (cfg.cross_stable_arm_observations == 0) {
        throw ConfigError(sec + ".cross_stable_arm_observations must be >= 1");
    }

    // Peg-crossing offer taker
    read_bool("peg_arb_enabled",                cfg.peg_arb_enabled);
    read_dbl ("peg_arb_min_edge_bps",           cfg.peg_arb_min_edge_bps);
    read_dbl ("peg_arb_max_take_units",         cfg.peg_arb_max_take_units, 0.001);
    read_dbl ("peg_arb_max_inventory_ratio",    cfg.peg_arb_max_inventory_ratio, 0.01);

    // Drift corrector (Step 9f)
    read_bool("drift_corrector_enabled",             cfg.drift_corrector_enabled);
    read_dbl ("drift_corrector_trigger_factor",      cfg.drift_corrector_trigger_factor, 0.01);
    read_dbl ("drift_corrector_exit_factor",         cfg.drift_corrector_exit_factor, 0.01);
    read_dbl ("drift_corrector_max_take_units",      cfg.drift_corrector_max_take_units, 0.001);
    read_dbl ("drift_corrector_max_premium_bps",     cfg.drift_corrector_max_premium_bps, 0.1);
    read_u32 ("drift_corrector_cooldown_blocks",     cfg.drift_corrector_cooldown_blocks);
    read_u32 ("drift_corrector_max_trades_per_day",  cfg.drift_corrector_max_trades_per_day);

    // General
    read_dbl ("max_position_size",              cfg.max_position_size, 0.001);
    read_dbl ("default_confidence",             cfg.default_confidence, 0.01);
    read_dbl ("min_confidence_threshold",       cfg.min_confidence_threshold);
    read_u32 ("default_urgency_blocks",         cfg.default_urgency_blocks);

    if (cfg.cex_reference_half_spread_bps < 0.0) {
        throw ConfigError(sec + ".cex_reference_half_spread_bps must be >= 0");
    }
    if (cfg.midpoint_recycling_enabled && cfg.midpoint_recycling_pairs.empty()) {
        throw ConfigError(sec + ".midpoint_recycling_pairs must not be empty when midpoint_recycling_enabled=true");
    }
    if (cfg.midpoint_recycling_band_bps <= 0.0) {
        throw ConfigError(sec + ".midpoint_recycling_band_bps must be > 0");
    }
    if (cfg.midpoint_recycling_min_take_xch >= cfg.midpoint_recycling_max_take_xch) {
        throw ConfigError(sec + ".midpoint_recycling_min_take_xch must be < midpoint_recycling_max_take_xch");
    }
    if (cfg.midpoint_recycling_max_takes_per_block == 0) {
        throw ConfigError(sec + ".midpoint_recycling_max_takes_per_block must be >= 1");
    }
    if (cfg.midpoint_recycling_epoch_blocks != 0 && cfg.midpoint_recycling_epoch_blocks < 100) {
        throw ConfigError(sec + ".midpoint_recycling_epoch_blocks must be >= 100");
    }
    if (cfg.midpoint_recycling_inventory_ratio_cap <= 0.0
        || cfg.midpoint_recycling_inventory_ratio_cap > 1.0) {
        throw ConfigError(sec + ".midpoint_recycling_inventory_ratio_cap must be in (0, 1]");
    }
    if (cfg.midpoint_recycling_vpin_max <= 0.0 || cfg.midpoint_recycling_vpin_max > 1.0) {
        throw ConfigError(sec + ".midpoint_recycling_vpin_max must be in (0, 1]");
    }
    for (const auto& pair_name : cfg.midpoint_recycling_pairs) {
        if (pair_name.empty()) {
            throw ConfigError(sec + ".midpoint_recycling_pairs entries must be non-empty");
        }
    }

    if (cfg.drift_corrector_enabled) {
        if (cfg.drift_corrector_trigger_factor <= cfg.drift_corrector_exit_factor) {
            throw ConfigError(sec + ".drift_corrector_trigger_factor must be > drift_corrector_exit_factor (hysteresis)");
        }
        if (cfg.drift_corrector_exit_factor < 0.0) {
            throw ConfigError(sec + ".drift_corrector_exit_factor must be >= 0");
        }
        if (cfg.drift_corrector_max_take_units <= 0.0) {
            throw ConfigError(sec + ".drift_corrector_max_take_units must be > 0");
        }
        if (cfg.drift_corrector_max_premium_bps < 0.0) {
            throw ConfigError(sec + ".drift_corrector_max_premium_bps must be >= 0");
        }
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_coingecko -- optional `coingecko:` section.
// ---------------------------------------------------------------------------
CoinGeckoConfig parse_coingecko(const YAML::Node& root)
{
    const std::string sec = "coingecko";
    CoinGeckoConfig cfg;  // All fields have sensible defaults.

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_str = [&](const char* key, std::string& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<std::string>();
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };

    read_bool("enabled",                   cfg.enabled);
    read_str ("base_url",                  cfg.base_url);
    read_u32 ("polling_interval_ms",       cfg.polling_interval_ms);
    read_u32 ("request_timeout_ms",        cfg.request_timeout_ms);
    read_u32 ("connect_timeout_ms",        cfg.connect_timeout_ms);
    read_u32 ("max_retries",               cfg.max_retries);
    read_u32 ("retry_base_delay_ms",       cfg.retry_base_delay_ms);
    read_u32 ("rate_limit_max_requests",   cfg.rate_limit_max_requests);
    read_u32 ("rate_limit_window_ms",      cfg.rate_limit_window_ms);
    read_u32 ("curl_thread_pool_size",     cfg.curl_thread_pool_size);
    read_str ("api_key",                   cfg.api_key);
    read_str ("user_agent",                cfg.user_agent);

    // Parse coin_ids as a YAML sequence of strings.
    if (node["coin_ids"] && node["coin_ids"].IsSequence()) {
        for (const auto& item : node["coin_ids"]) {
            cfg.coin_ids.push_back(item.as<std::string>());
        }
    }

    // Validate polling interval isn't too aggressive for free tier.
    if (cfg.polling_interval_ms < 5'000) {
        throw ConfigError(sec + ".polling_interval_ms must be >= 5000 "
                          "(CoinGecko free tier rate limit)");
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_tibetswap -- optional `tibetswap:` section.
//
// Every field defaults to a working value, so an absent section still yields
// a live client against the public TibetSwap v2 API.
// ---------------------------------------------------------------------------
TibetSwapConfig parse_tibetswap(const YAML::Node& root)
{
    const std::string sec = "tibetswap";
    TibetSwapConfig cfg;  // All fields have sensible defaults.

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_str = [&](const char* key, std::string& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<std::string>();
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };

    read_bool("enabled",                 cfg.enabled);
    read_str ("base_url",                cfg.base_url);
    read_u32 ("polling_interval_ms",     cfg.polling_interval_ms);
    read_u32 ("request_timeout_ms",      cfg.request_timeout_ms);
    read_u32 ("connect_timeout_ms",      cfg.connect_timeout_ms);
    read_u32 ("max_retries",             cfg.max_retries);
    read_u32 ("retry_base_delay_ms",     cfg.retry_base_delay_ms);
    read_u32 ("rate_limit_max_requests", cfg.rate_limit_max_requests);
    read_u32 ("rate_limit_window_ms",    cfg.rate_limit_window_ms);
    read_u32 ("curl_thread_pool_size",   cfg.curl_thread_pool_size);
    read_u32 ("page_limit",              cfg.page_limit);
    read_u32 ("max_pools",               cfg.max_pools);
    read_u32 ("directory_refresh_ms",    cfg.directory_refresh_ms);
    read_str ("user_agent",              cfg.user_agent);

    if (cfg.base_url.empty()) {
        throw ConfigError(sec + ".base_url must not be empty");
    }
    // Don't hammer a free public API: one poll per block is already generous.
    if (cfg.polling_interval_ms < 5'000) {
        throw ConfigError(sec + ".polling_interval_ms must be >= 5000");
    }
    if (cfg.page_limit == 0) {
        throw ConfigError(sec + ".page_limit must be >= 1");
    }
    if (cfg.max_pools == 0) {
        throw ConfigError(sec + ".max_pools must be >= 1");
    }
    if (cfg.rate_limit_max_requests == 0) {
        throw ConfigError(sec + ".rate_limit_max_requests must be >= 1");
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_fees -- optional `fees:` section.
// ---------------------------------------------------------------------------
FeeConfig parse_fees(const YAML::Node& root)
{
    const std::string sec = "fees";
    FeeConfig cfg;  // All fields have sensible defaults.

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_u64 = [&](const char* key, std::uint64_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<std::uint64_t>();
    };
    auto read_dbl = [&](const char* key, double& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<double>();
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };

    read_bool("enabled",              cfg.enabled);
    read_u64 ("daily_budget_mojos",   cfg.daily_budget_mojos);
    read_dbl ("fee_to_gain_max_ratio", cfg.fee_to_gain_max_ratio);
    read_dbl ("cancel_cost_multiplier", cfg.cancel_cost_multiplier);
    read_u64 ("min_fee_mojos",        cfg.min_fee_mojos);
    read_u64 ("max_fee_mojos",        cfg.max_fee_mojos);
    read_bool("adaptive_enabled",     cfg.adaptive_enabled);
    read_u32 ("fee_window_blocks",    cfg.fee_window_blocks);
    read_u32 ("fee_estimate_target_seconds", cfg.fee_estimate_target_seconds);

    // [S67 2026-09-20] Cost-aware estimate and the fee controller.  Every
    // double goes through read_optional_finite_in_range and every count
    // through a range reader: one copy of each rule, and NaN is refused
    // before any comparison can wave it through.  The ranges are the ones
    // strategy::fee::Controller falls back to a default outside of, so a
    // value that parses is a value the controller uses as written.
    read_bool("cost_aware_estimate", cfg.cost_aware_estimate);
    read_bool("controller_enabled",  cfg.controller_enabled);
    cfg.controller_target_delay_blocks = read_optional_uint32_in_range(
        node, "controller_target_delay_blocks", sec, cfg.controller_target_delay_blocks, 1u, 4'608u);
    cfg.controller_kp = read_optional_finite_in_range(
        node, "controller_kp", sec, cfg.controller_kp, 0.0, 16.0, false, false);
    cfg.controller_ki = read_optional_finite_in_range(
        node, "controller_ki", sec, cfg.controller_ki, 0.0, 16.0, false, false);
    cfg.controller_kd = read_optional_finite_in_range(
        node, "controller_kd", sec, cfg.controller_kd, 0.0, 16.0, false, false);
    cfg.controller_max_error = read_optional_finite_in_range(
        node, "controller_max_error", sec, cfg.controller_max_error, 0.0, 16.0, true, false);
    cfg.controller_max_step_up = read_optional_finite_in_range(
        node, "controller_max_step_up", sec, cfg.controller_max_step_up, 0.0, 8.0, true, false);
    cfg.controller_min_raise = read_optional_finite_in_range(
        node, "controller_min_raise", sec, cfg.controller_min_raise, 0.0, 8.0, true, false);
    cfg.controller_warmup_observations = read_optional_uint32_in_range(
        node, "controller_warmup_observations", sec, cfg.controller_warmup_observations, 0u, 1'000u);
    cfg.controller_probe_fraction = read_optional_finite_in_range(
        node, "controller_probe_fraction", sec, cfg.controller_probe_fraction, 0.0, 0.9, true, false);
    cfg.controller_probe_after_confirmations = read_optional_uint32_in_range(
        node, "controller_probe_after_confirmations", sec,
        cfg.controller_probe_after_confirmations, 1u, 100'000u);
    cfg.controller_probe_confirmations = read_optional_uint32_in_range(
        node, "controller_probe_confirmations", sec, cfg.controller_probe_confirmations, 1u, 1'000u);
    cfg.controller_probe_fail_bump = read_optional_finite_in_range(
        node, "controller_probe_fail_bump", sec, cfg.controller_probe_fail_bump, 0.0, 1.0, false, false);
    cfg.controller_probe_backoff_cap = read_optional_uint32_in_range(
        node, "controller_probe_backoff_cap", sec, cfg.controller_probe_backoff_cap, 1u, 1'000'000u);
    cfg.controller_ff_margin = read_optional_finite_in_range(
        node, "controller_ff_margin", sec, cfg.controller_ff_margin, 1.0, 4.0, false, false);
    cfg.controller_ff_max_age_blocks = read_optional_uint32_in_range(
        node, "controller_ff_max_age_blocks", sec, cfg.controller_ff_max_age_blocks, 1u, 4'608u);
    cfg.controller_budget_reserve_cancels = read_optional_uint32_in_range(
        node, "controller_budget_reserve_cancels", sec, cfg.controller_budget_reserve_cancels, 0u, 1'000u);
    // A cost below 100,000 is below any real spend; above 5.5e9 the mempool
    // refuses the bundle outright (MAX_BLOCK_COST_CLVM / 2).
    cfg.controller_cost_offer_attached = read_optional_uint64_in_range(
        node, "controller_cost_offer_attached", sec, cfg.controller_cost_offer_attached,
        100'000ULL, 5'500'000'000ULL);
    cfg.controller_cost_cancel_xch = read_optional_uint64_in_range(
        node, "controller_cost_cancel_xch", sec, cfg.controller_cost_cancel_xch,
        100'000ULL, 5'500'000'000ULL);
    cfg.controller_cost_cancel_cat = read_optional_uint64_in_range(
        node, "controller_cost_cancel_cat", sec, cfg.controller_cost_cancel_cat,
        100'000ULL, 5'500'000'000ULL);
    cfg.controller_cost_take = read_optional_uint64_in_range(
        node, "controller_cost_take", sec, cfg.controller_cost_take,
        100'000ULL, 5'500'000'000ULL);
    if (cfg.controller_probe_backoff_cap < cfg.controller_probe_after_confirmations) {
        throw ConfigError(sec + ".controller_probe_backoff_cap ("
                          + std::to_string(cfg.controller_probe_backoff_cap) + ") must be >= "
                          + sec + ".controller_probe_after_confirmations ("
                          + std::to_string(cfg.controller_probe_after_confirmations) + ")");
    }
    if (cfg.controller_enabled && !cfg.enabled) {
        // Not an error: fees.enabled: false is the documented passthrough, and
        // it wins.  Say so once, because the key reads as if it were live.
        spdlog::warn("[Config] fees.controller_enabled is true but fees.enabled is false -- "
                     "the fee controller is inert; every fee is the static offer_fee_mojos");
    }

    // Validate constraints.
    if (cfg.min_fee_mojos > cfg.max_fee_mojos) {
        throw ConfigError(sec + ".min_fee_mojos ("
                          + std::to_string(cfg.min_fee_mojos)
                          + ") must be <= max_fee_mojos ("
                          + std::to_string(cfg.max_fee_mojos) + ")");
    }
    if (cfg.fee_to_gain_max_ratio < 0.0 || cfg.fee_to_gain_max_ratio > 1.0) {
        throw ConfigError(sec + ".fee_to_gain_max_ratio must be in [0.0, 1.0]; got "
                          + std::to_string(cfg.fee_to_gain_max_ratio));
    }
    if (cfg.cancel_cost_multiplier < 1.0) {
        throw ConfigError(sec + ".cancel_cost_multiplier must be >= 1.0; got "
                          + std::to_string(cfg.cancel_cost_multiplier));
    }
    if (cfg.fee_window_blocks == 0) {
        throw ConfigError(sec + ".fee_window_blocks must be > 0");
    }
    if (cfg.daily_budget_mojos == 0) {
        throw ConfigError(sec + ".daily_budget_mojos must be > 0");
    }
    // [S67] min_fee_mojos is the controller's anchor (level 0 = a CAT cancel
    // pays exactly min_fee) and the floor an exhausted budget degrades to.
    // At 0 that floor is "pay nothing", which Step 8 reads as "skip".
    if (cfg.controller_enabled && cfg.min_fee_mojos == 0) {
        throw ConfigError(sec + ".controller_enabled requires " + sec
                          + ".min_fee_mojos > 0");
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_inventory_aging -- optional `inventory_aging:` section (T4-09).
// ---------------------------------------------------------------------------
InventoryAgingConfig parse_inventory_aging(const YAML::Node& root)
{
    const std::string sec = "inventory_aging";
    InventoryAgingConfig cfg;  // All fields have sensible defaults.

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };
    auto read_dbl = [&](const char* key, double& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<double>();
    };

    read_bool("enabled",                   cfg.enabled);
    read_u32 ("aging_start_blocks",        cfg.aging_start_blocks);
    read_dbl ("max_loss_relax_bps",        cfg.max_loss_relax_bps);
    read_dbl ("relax_rate_bps_per_block",  cfg.relax_rate_bps_per_block);

    // Validate constraints.
    if (cfg.max_loss_relax_bps < 0.0) {
        throw ConfigError(sec + ".max_loss_relax_bps must be >= 0; got "
                          + std::to_string(cfg.max_loss_relax_bps));
    }
    if (cfg.relax_rate_bps_per_block < 0.0) {
        throw ConfigError(sec + ".relax_rate_bps_per_block must be >= 0; got "
                          + std::to_string(cfg.relax_rate_bps_per_block));
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_options_fence -- [OPTIONS-FENCE] the GUI's `options:` section, read
// only for the fence.  Never throws: the section belongs to the GUI, which
// validates it; a malformed switch reads as off, and a fence switched on with
// no readable address stays on (and so refuses to spend) -- fail closed.
// ---------------------------------------------------------------------------
OptionsFenceConfig parse_options_fence(const YAML::Node& root)
{
    OptionsFenceConfig cfg;
    const YAML::Node options = root["options"];
    if (!options || !options.IsMap()) return cfg;
    const auto flag = [](const YAML::Node& parent, const char* key) {
        const YAML::Node v = parent[key];
        if (!v || !v.IsScalar()) return false;
        try {
            return v.as<bool>();
        } catch (const YAML::Exception&) {
            return false;
        }
    };
    const auto text = [](const YAML::Node& parent, const char* key) {
        const YAML::Node v = parent[key];
        if (!v || !v.IsScalar()) return std::string{};
        try {
            return v.as<std::string>();
        } catch (const YAML::Exception&) {
            return std::string{};
        }
    };
    const YAML::Node wallet = options["wallet"];
    if (!wallet || !wallet.IsMap()) return cfg;
    // [AUTO-FENCE] `auto` (any case, surrounding blanks ignored, as the GUI
    // reads it): up only while the options book is in use.  [DEFAULTS] Unset
    // is `auto` for a book that shares this wallet, as the GUI reads it too.
    const YAML::Node fence_node = wallet["engine_fence"];
    const bool fence_unset = !fence_node || fence_node.IsNull();
    std::string mode = fence_unset ? std::string{"auto"} : text(wallet, "engine_fence");
    const std::size_t first = mode.find_first_not_of(" \t\r\n");
    const std::size_t last  = mode.find_last_not_of(" \t\r\n");
    mode = first == std::string::npos ? std::string{} : mode.substr(first, last - first + 1);
    std::transform(mode.begin(), mode.end(), mode.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool follow_book = mode == "auto";
    if (!follow_book && !flag(wallet, "engine_fence")) return cfg;
    if (!flag(options, "enabled") || !flag(wallet, "share_trading_wallet")) {
        if (!fence_unset && !follow_book) {  // `auto` means "when shared"
            spdlog::warn("[Config] options.wallet.engine_fence is set but the options book is "
                         "off or does not share this wallet -- no fence");
        }
        return cfg;
    }
    cfg.enabled        = true;
    cfg.follow_book    = follow_book;
    cfg.address        = text(wallet, "address");
    cfg.quote_asset_id = text(options, "quote_asset_id");
    const std::string network = text(options, "network");
    if (!network.empty()) cfg.network = network;
    // [OPTIONS-CAPITAL] The book's database, blanks around it ignored as the
    // GUI reads it; unset is the GUI's own default.
    std::string database_path = text(options, "database_path");
    const std::size_t db_first = database_path.find_first_not_of(" \t\r\n");
    const std::size_t db_last  = database_path.find_last_not_of(" \t\r\n");
    if (db_first != std::string::npos) {
        cfg.database_path = database_path.substr(db_first, db_last - db_first + 1);
    }
    return cfg;
}

// ---------------------------------------------------------------------------
// parse_accounting -- optional `accounting:` section (2026-07-30).
// Double-entry ledger and its wallet reconciliation control.
// ---------------------------------------------------------------------------
AccountingConfig parse_accounting(const YAML::Node& root)
{
    const std::string sec = "accounting";
    AccountingConfig cfg;  // All fields have sensible defaults.

    // [WARP-LOST-SEND 2026-10-25] The jobs database the GUI actually opens is
    // warp.jobs_db (gui/services/warp/service.py _job_db_path); the engine's
    // own key, accounting.bridge_jobs_db_path, defaults to the same file.
    // When only the GUI's key is set, follow it: the bridge accounting and
    // the stuck-transaction guard would otherwise read a database no job is
    // written to -- and the guard would let a wallet-wide delete through
    // while a warp send is in flight.  Both set and different is a warning:
    // the engine's key wins, as before.
    const auto follow_warp_jobs_db = [&](bool explicit_engine_path) {
        const YAML::Node warp = root["warp"];
        if (!warp || !warp.IsMap()) return;
        // [review] Whether warp jobs may exist at all: with warp enabled a
        // missing jobs database is not "no warp", and the engine's
        // stuck-transaction guard must not read it as such.
        if (warp["enabled"] && warp["enabled"].IsDefined()
            && !warp["enabled"].IsNull()) {
            try {
                cfg.warp_enabled = warp["enabled"].as<bool>();
            } catch (const YAML::Exception&) {
                cfg.warp_enabled = false;
            }
        }
        if (!warp["jobs_db"] || !warp["jobs_db"].IsDefined()
            || warp["jobs_db"].IsNull()) {
            return;
        }
        std::string gui_path;
        try {
            gui_path = warp["jobs_db"].as<std::string>();
        } catch (const YAML::Exception&) {
            return;  // not a string: the GUI refuses it too
        }
        if (gui_path.empty()) return;
        // The same two expansions read_string gives the engine's own key,
        // in the same order: ${VAR} / ${VAR:-default} first, then ~.
        gui_path = expand_tilde(expand_env_vars(gui_path));
        // The guard reads the GUI's file whatever the accounting override.
        cfg.warp_jobs_db_path = gui_path;
        if (!explicit_engine_path) {
            cfg.bridge_jobs_db_path = gui_path;
            spdlog::info("accounting.bridge_jobs_db_path follows warp.jobs_db "
                         "({})", gui_path);
        } else if (gui_path != cfg.bridge_jobs_db_path) {
            spdlog::warn("accounting.bridge_jobs_db_path ({}) differs from "
                         "warp.jobs_db ({}): the engine reads the former, the "
                         "GUI writes the latter -- bridge accounting and the "
                         "stuck-transaction guard see no warp jobs",
                         cfg.bridge_jobs_db_path, gui_path);
        }
    };

    if (!root[sec] || !root[sec].IsMap()) {
        follow_warp_jobs_db(/*explicit_engine_path=*/false);
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };
    auto read_dbl = [&](const char* key, double& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<double>();
    };
    auto read_i64 = [&](const char* key, std::int64_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<std::int64_t>();
    };

    read_bool("ledger_enabled",         cfg.ledger_enabled);
    read_dbl ("alert_pct",              cfg.alert_pct);
    read_u32 ("alert_observations",     cfg.alert_observations);
    read_dbl ("pause_pct",              cfg.pause_pct);
    read_u32 ("pause_observations",     cfg.pause_observations);
    read_bool("pause_enabled",          cfg.pause_enabled);
    read_i64 ("floor_xch_mojos",        cfg.floor_xch_mojos);
    read_i64 ("floor_cat_mojos",        cfg.floor_cat_mojos);
    read_i64 ("fee_slack_mojos",        cfg.fee_slack_mojos);
    read_u32 ("max_balance_age_blocks", cfg.max_balance_age_blocks);
    read_u32 ("observation_window",     cfg.observation_window);
    read_bool("auto_adjust_enabled",    cfg.auto_adjust_enabled);
    // [REWARD-INCOME 2026-08-01] Dexie reward ingestion; defaults are the
    // operative values (see config.hpp for the measured calibration).
    read_bool("reward_ingest_enabled",  cfg.reward_ingest_enabled);
    read_bool("bridge_ingest_enabled",  cfg.bridge_ingest_enabled);
    // [OPTIONS-CAPITAL 2026-11-23] Options sub-account flows as capital.
    read_bool("options_transfer_ingest_enabled", cfg.options_transfer_ingest_enabled);
    bool explicit_jobs_db = false;
    if (node["bridge_jobs_db_path"] && node["bridge_jobs_db_path"].IsDefined()
        && !node["bridge_jobs_db_path"].IsNull()) {
        // Same treatment as database.path (review round 26): ${VAR}
        // references expand and a leading ~ resolves, so a valid
        // configured path cannot silently become an unreadable
        // database that disables ingestion while it reports enabled.
        cfg.bridge_jobs_db_path = expand_tilde(
            read_string(node, "bridge_jobs_db_path", "accounting"));
        explicit_jobs_db = true;
    }
    follow_warp_jobs_db(explicit_jobs_db);
    if (node["bridge_asset_id"] && node["bridge_asset_id"].IsDefined()
        && !node["bridge_asset_id"].IsNull()) {
        cfg.bridge_asset_id = node["bridge_asset_id"].as<std::string>();
        // T3-29 pattern (review round 9): normalize to lowercase at the
        // boundary like pair asset ids -- downstream code compares this
        // exactly against lowercased pair/cache/opening keys, and an
        // uppercase override would silently never book anything.
        std::transform(cfg.bridge_asset_id.begin(),
                       cfg.bridge_asset_id.end(),
                       cfg.bridge_asset_id.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        // Validate like pair asset ids (review round 10): a typo would
        // silently prevent every opening/fingerprint/cache match,
        // disabling the accounting feature while it reports enabled.
        if (cfg.bridge_asset_id.size() != 64) {
            throw ConfigError(
                "accounting.bridge_asset_id must be a 64-character hex "
                "string; got length "
                + std::to_string(cfg.bridge_asset_id.size()));
        }
        for (char c : cfg.bridge_asset_id) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                throw ConfigError(
                    std::string("accounting.bridge_asset_id contains "
                                "invalid hex character '") + c + "'");
            }
        }
    }
    if (node["bridge_secondary_asset_ids"]
        && node["bridge_secondary_asset_ids"].IsDefined()
        && !node["bridge_secondary_asset_ids"].IsNull()) {
        const auto list = node["bridge_secondary_asset_ids"];
        if (!list.IsSequence()) {
            throw ConfigError("accounting.bridge_secondary_asset_ids must be "
                              "a list of CAT asset ids");
        }
        cfg.bridge_secondary_asset_ids.clear();
        cfg.bridge_secondary_asset_ids_explicit = true;
        for (const auto& entry : list) {
            if (!entry.IsScalar()) {
                throw ConfigError("accounting.bridge_secondary_asset_ids must "
                                  "be a list of CAT asset ids");
            }
            const std::string id = normalize_cat_asset_id(
                entry.as<std::string>(),
                "accounting.bridge_secondary_asset_ids");
            if (std::find(cfg.bridge_secondary_asset_ids.begin(),
                          cfg.bridge_secondary_asset_ids.end(), id)
                != cfg.bridge_secondary_asset_ids.end()) {
                throw ConfigError("accounting.bridge_secondary_asset_ids "
                                  "lists " + id + " twice");
            }
            cfg.bridge_secondary_asset_ids.push_back(id);
        }
    }
    // Checked after both keys are read, whatever their order in the file:
    // the bridge asset is the $1 numeraire with its own single-writer
    // reconcile, and booking it a second time at a market mark would
    // double-count every flow.
    for (const auto& id : cfg.bridge_secondary_asset_ids) {
        if (id == cfg.bridge_asset_id) {
            throw ConfigError("accounting.bridge_secondary_asset_ids must not "
                              "contain accounting.bridge_asset_id (" + id
                              + ")");
        }
    }
    if (node["reward_asset_id"] && node["reward_asset_id"].IsDefined()
        && !node["reward_asset_id"].IsNull()) {
        cfg.reward_asset_id = node["reward_asset_id"].as<std::string>();
    }
    read_i64 ("reward_max_mojos_per_coin", cfg.reward_max_mojos_per_coin);
    read_bool("peg_monitor_enabled",    cfg.peg_monitor_enabled);
    read_dbl ("peg_external_warn_pct",  cfg.peg_external_warn_pct);
    read_dbl ("peg_implied_warn_pct",   cfg.peg_implied_warn_pct);
    read_u32 ("peg_observations",       cfg.peg_observations);

    if (cfg.alert_pct < 0.0 || cfg.alert_pct > 1.0) {
        throw ConfigError(sec + ".alert_pct must be in [0,1]; got "
                          + std::to_string(cfg.alert_pct));
    }
    if (cfg.pause_pct < 0.0 || cfg.pause_pct > 1.0) {
        throw ConfigError(sec + ".pause_pct must be in [0,1]; got "
                          + std::to_string(cfg.pause_pct));
    }
    if (cfg.pause_pct < cfg.alert_pct) {
        throw ConfigError(sec + ".pause_pct must be >= alert_pct");
    }
    if (cfg.alert_observations == 0 || cfg.pause_observations == 0) {
        throw ConfigError(sec + ".alert_observations and .pause_observations "
                                "must be >= 1");
    }
    if (cfg.observation_window == 0) {
        throw ConfigError(sec + ".observation_window must be >= 1");
    }
    if (cfg.peg_external_warn_pct <= 0.0 || cfg.peg_implied_warn_pct <= 0.0) {
        throw ConfigError(sec + " peg warn thresholds must be > 0");
    }
    if (cfg.peg_observations == 0) {
        throw ConfigError(sec + ".peg_observations must be >= 1");
    }
    if (cfg.pause_observations > cfg.observation_window
        || cfg.alert_observations > cfg.observation_window) {
        throw ConfigError(sec + ".observation_window must be >= both "
                                "alert_observations and pause_observations, "
                                "or escalation can never trigger");
    }
    if (cfg.floor_xch_mojos < 0 || cfg.floor_cat_mojos < 0
        || cfg.fee_slack_mojos < 0) {
        throw ConfigError(sec + " mojo floors must be >= 0");
    }
    if (cfg.reward_max_mojos_per_coin < 0) {
        throw ConfigError(sec + ".reward_max_mojos_per_coin must be >= 0");
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// Redacted summary printer.  Emits every operationally useful field while
// suppressing all classified secrets (SSL paths, fingerprint, tokens).
// ---------------------------------------------------------------------------
void log_config_summary(const AppConfig& cfg)
{
    std::ostringstream out;
    out << "=== XOPTrader configuration loaded ===\n";

    // Chia -- mode, hosts and ports; SSL paths and fingerprint are secret.
    out << "[chia]\n"
        << "  mode       = " << to_string(cfg.chia.mode) << "\n"
        << "  verify_ssl = " << (cfg.chia.verify_ssl ? "true" : "false") << "\n"
        << "  full_node  = " << cfg.chia.full_node_host
        << ":" << cfg.chia.full_node_port
        << (cfg.chia.mode == ChiaMode::WalletOnly ? " (not used)" : "")
        << "\n"
        << "  wallet     = " << cfg.chia.wallet_host
        << ":" << cfg.chia.wallet_port << "\n"
        << "  ssl_cert   = <redacted>\n"
        << "  ssl_key    = <redacted>\n"
        << "  wal_cert   = <redacted>\n"
        << "  wal_key    = <redacted>\n"
        << "  fingerprint= <redacted>\n";

    // Dexie -- no secrets.
    out << "[dexie]\n"
        << "  api_base   = " << cfg.dexie.api_base << "\n"
        << "  rate_limit = " << cfg.dexie.max_requests_per_10s << " req/10s\n"
        << "  claim_rewards = " << (cfg.dexie.claim_rewards ? "ON" : "off") << "\n";

    // Pairs -- asset IDs and names are operational data, not secrets.
    out << "[pairs] (" << cfg.pairs.size() << " configured)\n";
    for (std::size_t i = 0; i < cfg.pairs.size(); ++i) {
        out << "  " << i << ": " << cfg.pairs[i].name
            << (cfg.pairs[i].enabled ? " [enabled]" : " [disabled]");
        if (cfg.pairs[i].revive_market) {
            out << " [revive]";
        }
        if (cfg.pairs[i].is_stablecoin) {
            out << " [stablecoin peg=" << cfg.pairs[i].peg_target
                << " warn=" << cfg.pairs[i].depeg_warn_pct
                << "% bail=" << cfg.pairs[i].depeg_bail_pct << "%]";
        }
        if (cfg.pairs[i].gamma_override) {
            out << " [gamma=" << *cfg.pairs[i].gamma_override << "]";
        }
        if (cfg.pairs[i].phi_override) {
            out << " [phi=" << *cfg.pairs[i].phi_override << "]";
        }
        // [PACE D1 2026-09-13] The EFFECTIVE concentration limits, when either
        // is overridden.
        if (cfg.pairs[i].soft_limit_pct_override || cfg.pairs[i].hard_limit_pct_override) {
            out << " [conc soft="
                << cfg.pairs[i].soft_limit_pct_override.value_or(cfg.risk.soft_limit_pct)
                << " hard="
                << cfg.pairs[i].hard_limit_pct_override.value_or(cfg.risk.hard_limit_pct)
                << "]";
        }
        // [TIERMIN 2026-10-29] Per-tier minimums.
        if (has_tier_minimums(cfg.pairs[i])) {
            out << " [tier min tight=" << *cfg.pairs[i].tight_tier_min_offer_units
                << " wide=" << *cfg.pairs[i].wide_tier_min_offer_units << "]";
        }
        out << "\n";
    }

    // Strategy -- all fields are tuning parameters, no secrets.
    out << "[strategy]\n"
        << "  gamma      = " << cfg.strategy.gamma << "\n"
        << "  kappa      = " << cfg.strategy.kappa << "\n"
        << "  phi        = " << cfg.strategy.phi << "\n"
        << "  q_max      = " << cfg.strategy.q_max << "\n"
        << "  min_margin = " << cfg.strategy.min_profit_margin_bps << " bps\n"
        << "  offer_ttl  = " << cfg.strategy.offer_ttl_blocks << " blocks\n"
        << "  ttl_cancel = " << to_string(cfg.strategy.ttl_cancel_mode)
        << " (offer_expiry_secs=" << cfg.strategy.offer_expiry_secs << ")\n"
        << "  exposure   = " << to_string(cfg.strategy.exposure_rule)
        << " (hysteresis=" << cfg.strategy.exposure_cancel_hysteresis_pct
        << " min_age=" << cfg.strategy.exposure_cancel_min_age_blocks << ")\n"
        << "  price_cancel = " << to_string(cfg.strategy.price_cancel_mode)
        << " (edge_retain=" << cfg.strategy.price_cancel_edge_retain << ")\n"
        << "  tiers      = " << cfg.strategy.num_tiers << "\n"
        << "  spacing    = [";
    for (std::size_t i = 0; i < cfg.strategy.tier_spacing_bps.size(); ++i) {
        if (i > 0) out << ", ";
        out << cfg.strategy.tier_spacing_bps[i];
    }
    out << "] bps\n"
        << "  sizes      = [";
    for (std::size_t i = 0; i < cfg.strategy.tier_size_pct.size(); ++i) {
        if (i > 0) out << ", ";
        out << cfg.strategy.tier_size_pct[i];
    }
    out << "]\n"
        << "  max_hs_cap = " << cfg.strategy.max_half_spread_bps << " bps\n"
        << "  sigma_floor = " << cfg.strategy.sigma_floor << "\n"
        << "  max_fv_dev = " << cfg.strategy.max_fair_value_deviation_bps
        << " bps, blind_widen = " << cfg.strategy.blind_quote_widen_pct
        << "%\n";

    // Risk -- all fields are tuning parameters.
    out << "[risk]\n"
        << "  soft_limit     = " << cfg.risk.soft_limit_pct << "\n"
        << "  hard_limit     = " << cfg.risk.hard_limit_pct << "\n"
        << "  cat_cap        = " << cfg.risk.single_cat_cap_pct << "\n"
        << "  kelly          = " << cfg.risk.kelly_fraction << "\n"
        << "  max_pair       = " << cfg.risk.max_capital_per_pair_pct << "\n"
        << "  max_drawdown   = " << cfg.risk.max_drawdown_frac * 100.0
        << "% of equity\n"
        << "  loss_window    = " << cfg.risk.loss_window_blocks << " blocks\n"
        << "  max_window_loss = " << cfg.risk.max_window_loss_bps << " bps"
        << (cfg.risk.max_window_loss_bps == 0.0 ? " (disabled)" : "") << "\n"
        << "  flash_crash    = " << cfg.risk.flash_crash_threshold_pct * 100.0 << "%\n"
        << "  flash_window   = " << cfg.risk.flash_crash_window_blocks
        << " blocks (0 = whole history)\n"
        << "  flash_spread   = " << cfg.risk.flash_crash_max_spread_bps
        << " bps widest book that may set a crash high"
        << (cfg.risk.flash_crash_max_spread_bps == 0.0 ? " (disabled)" : "") << "\n"
        << "  recovery_ph1   = " << cfg.risk.recovery_stable_blocks_phase1 << " blocks\n"
        << "  recovery_ph2   = " << cfg.risk.recovery_stable_blocks_phase2 << " blocks\n"
        << "  recovery_band  = " << cfg.risk.recovery_stability_band_pct * 100.0 << "%\n"
        << "  circuit_break  = " << (cfg.risk.circuit_breaker_enabled ? "ON" : "off")
        << " (limit=" << cfg.risk.circuit_breaker_hard_limit_ratio
        << " age_mult=" << cfg.risk.circuit_breaker_age_multiplier
        << " max_loss=" << cfg.risk.circuit_breaker_max_loss_bps << "bps)\n";

    // Volatility -- no secrets.
    out << "[volatility]\n"
        << "  lookback   = " << cfg.volatility.lookback_blocks << " blocks\n"
        << "  yz_alpha   = " << cfg.volatility.yz_alpha << "\n";

    // Monitoring -- port is public; Telegram credentials are secret.
    out << "[monitoring]\n"
        << "  prometheus = :" << cfg.monitoring.prometheus_port << "\n"
        << "  telegram   = "
        << (cfg.monitoring.telegram_bot_token.empty() ? "disabled" : "<configured>")
        << "\n";

    // Database -- path is operational data.
    out << "[database]\n"
        << "  path       = " << cfg.database.path << "\n";

    // Depeg detection -- operational settings.
    out << "[depeg]\n"
        << "  enabled    = " << (cfg.depeg.enabled ? "true" : "false") << "\n"
        << "  warn_pct   = " << cfg.depeg.default_warn_pct << "%\n"
        << "  bail_pct   = " << cfg.depeg.default_bail_pct << "%\n"
        << "  sustained  = " << cfg.depeg.default_sustained_blocks << " blocks\n"
        << "  auto_off   = " << (cfg.depeg.auto_disable_pair ? "true" : "false") << "\n";

    // Arbitrage detection -- operational settings.
    out << "[arbitrage]\n"
        << "  enabled              = " << (cfg.arbitrage.enabled ? "true" : "false") << "\n"
        << "  tri_min_profit_bps   = " << cfg.arbitrage.triangular_min_profit_bps << "\n"
        << "  tri_slippage_bps     = " << cfg.arbitrage.triangular_slippage_bps << "\n"
        << "  tri_fee_bps/leg      = " << cfg.arbitrage.triangular_per_leg_fee_bps << "\n"
        << "  cex_ref_half_spread  = " << cfg.arbitrage.cex_reference_half_spread_bps << "\n"
        << "  crossed_book         = " << (cfg.arbitrage.crossed_book_enabled ? "true" : "false") << "\n"
        << "  crossed_min_edge_bps = " << cfg.arbitrage.crossed_book_min_edge_bps << "\n"
        << "  crossed_max_take_xch = " << cfg.arbitrage.crossed_book_max_take_xch << "\n"
        << "  cancel_worst_to_free = " << (cfg.arbitrage.cancel_worst_to_free ? "true" : "false") << "\n"
        << "  midpoint_recycling   = " << (cfg.arbitrage.midpoint_recycling_enabled ? "true" : "false") << "\n";
    if (cfg.arbitrage.midpoint_recycling_enabled) {
        out << "  midpoint_slack_bps   = " << cfg.arbitrage.midpoint_recycling_band_bps << "\n"
            << "  midpoint_take_range  = ["
            << cfg.arbitrage.midpoint_recycling_min_take_xch << ", "
            << cfg.arbitrage.midpoint_recycling_max_take_xch << "] XCH\n"
            << "  midpoint_edge_bps    = " << cfg.arbitrage.midpoint_recycling_min_expected_edge_bps << "\n"
            << "  midpoint_buffers     = fee " << cfg.arbitrage.midpoint_recycling_fee_buffer_bps
            << ", tox " << cfg.arbitrage.midpoint_recycling_toxicity_buffer_bps
            << ", slip " << cfg.arbitrage.midpoint_recycling_slippage_buffer_bps << " bps\n"
            << "  midpoint_cooldown    = " << cfg.arbitrage.midpoint_recycling_cooldown_blocks << " blocks\n"
            << "  midpoint_caps        = " << cfg.arbitrage.midpoint_recycling_max_takes_per_block
            << "/block, " << cfg.arbitrage.midpoint_recycling_daily_take_xch_cap << " XCH/day\n"
            << "  midpoint_vpin_max    = " << cfg.arbitrage.midpoint_recycling_vpin_max << "\n"
            << "  midpoint_inv_cap     = " << cfg.arbitrage.midpoint_recycling_inventory_ratio_cap << "\n"
            << "  midpoint_cex_ref     = " << (cfg.arbitrage.midpoint_recycling_require_cex_ref ? "required" : "optional") << "\n";
        if (!cfg.arbitrage.midpoint_recycling_pairs.empty()) {
            out << "  midpoint_pairs       = ";
            for (std::size_t index = 0; index < cfg.arbitrage.midpoint_recycling_pairs.size(); ++index) {
                if (index > 0) out << ", ";
                out << cfg.arbitrage.midpoint_recycling_pairs[index];
            }
            out << "\n";
        }
    }
    out
        << "  cross_stable_arb     = " << (cfg.arbitrage.cross_stable_arb_enabled ? "true" : "false") << "\n"
        << "  cross_stable_edge_bps= " << cfg.arbitrage.cross_stable_min_edge_bps << "\n"
        << "  cross_stable_max_xch = " << cfg.arbitrage.cross_stable_max_take_xch << "\n"
        << "  cross_stable_arm     = " << cfg.arbitrage.cross_stable_arm_edge_bps
        << " bps x " << cfg.arbitrage.cross_stable_arm_observations
        << " obs, disarm " << cfg.arbitrage.cross_stable_disarm_edge_bps << " bps\n"
        << "  cross_stable_execute = "
        << (cfg.arbitrage.cross_stable_execute_when_armed
                ? "ARMED->TRADE" : "monitor only") << "\n"
        << "  peg_arb              = " << (cfg.arbitrage.peg_arb_enabled ? "true" : "false") << "\n"
        << "  peg_arb_min_edge_bps = " << cfg.arbitrage.peg_arb_min_edge_bps << "\n"
        << "  peg_arb_max_units    = " << cfg.arbitrage.peg_arb_max_take_units << "\n"
        << "  peg_arb_max_inv_ratio= " << cfg.arbitrage.peg_arb_max_inventory_ratio << "\n"
        << "  drift_corrector      = " << (cfg.arbitrage.drift_corrector_enabled ? "true" : "false") << "\n"
        << "  drift_trigger_factor = " << cfg.arbitrage.drift_corrector_trigger_factor << "\n"
        << "  drift_exit_factor    = " << cfg.arbitrage.drift_corrector_exit_factor << "\n"
        << "  drift_max_take_units = " << cfg.arbitrage.drift_corrector_max_take_units << "\n"
        << "  drift_max_premium_bps= " << cfg.arbitrage.drift_corrector_max_premium_bps << "\n"
        << "  drift_cooldown_blocks= " << cfg.arbitrage.drift_corrector_cooldown_blocks << "\n"
        << "  drift_max_per_day    = " << cfg.arbitrage.drift_corrector_max_trades_per_day << "\n"
        << "  max_position_size    = " << cfg.arbitrage.max_position_size << "\n"
        << "  min_confidence       = " << cfg.arbitrage.min_confidence_threshold << "\n"
        << "  cex_dex_conf_cap     = " << cfg.arbitrage.cex_dex_confidence_cap << "\n";

    // CoinGecko external price reference -- api_key is secret.
    out << "[coingecko]\n"
        << "  enabled    = " << (cfg.coingecko.enabled ? "true" : "false") << "\n"
        << "  base_url   = " << cfg.coingecko.base_url << "\n"
        << "  coin_ids   = [";
    for (std::size_t i = 0; i < cfg.coingecko.coin_ids.size(); ++i) {
        if (i > 0) out << ", ";
        out << cfg.coingecko.coin_ids[i];
    }
    out << "]\n"
        << "  poll_ms    = " << cfg.coingecko.polling_interval_ms << "\n"
        << "  api_key    = "
        << (cfg.coingecko.api_key.empty() ? "none (free tier)" : "<configured>")
        << "\n";

    // TibetSwap AMM reference -- unauthenticated public API, nothing secret.
    out << "[tibetswap]\n"
        << "  enabled    = " << (cfg.tibetswap.enabled ? "true" : "false") << "\n"
        << "  base_url   = " << cfg.tibetswap.base_url << "\n"
        << "  poll_ms    = " << cfg.tibetswap.polling_interval_ms << "\n"
        << "  timeout_ms = " << cfg.tibetswap.request_timeout_ms << "\n"
        << "  dir_ttl_ms = " << cfg.tibetswap.directory_refresh_ms << "\n";

    // Fees -- operational settings.
    out << "[fees]\n"
        << "  enabled    = " << (cfg.fees.enabled ? "true" : "false") << "\n"
        << "  budget/day = " << cfg.fees.daily_budget_mojos << " mojos\n"
        << "  gain_ratio = " << cfg.fees.fee_to_gain_max_ratio << "\n"
        << "  cancel_mul = " << cfg.fees.cancel_cost_multiplier << "\n"
        << "  min_fee    = " << cfg.fees.min_fee_mojos << " mojos\n"
        << "  max_fee    = " << cfg.fees.max_fee_mojos << " mojos\n"
        << "  adaptive   = " << (cfg.fees.adaptive_enabled ? "true" : "false") << "\n"
        << "  window     = " << cfg.fees.fee_window_blocks << " blocks\n"
        << "  estimate_target = " << cfg.fees.fee_estimate_target_seconds << "s\n"
        << "  cost_aware_estimate = " << (cfg.fees.cost_aware_estimate ? "true" : "false") << "\n"
        << "  controller = " << (cfg.fees.controller_enabled ? "ON" : "off")
        << " target=" << cfg.fees.controller_target_delay_blocks << " peak heights"
        << " kp=" << cfg.fees.controller_kp
        << " ki=" << cfg.fees.controller_ki
        << " kd=" << cfg.fees.controller_kd
        << " max_error=" << cfg.fees.controller_max_error
        << " max_step_up=" << cfg.fees.controller_max_step_up
        << " min_raise=" << cfg.fees.controller_min_raise
        << " warmup=" << cfg.fees.controller_warmup_observations << "\n"
        << "  controller_probe = -" << (cfg.fees.controller_probe_fraction * 100.0) << "% after "
        << cfg.fees.controller_probe_after_confirmations << " on-target, good after "
        << cfg.fees.controller_probe_confirmations << ", fail_bump=+"
        << (cfg.fees.controller_probe_fail_bump * 100.0) << "%, backoff_cap="
        << cfg.fees.controller_probe_backoff_cap << "\n"
        << "  controller_ff = x" << cfg.fees.controller_ff_margin << " max_age="
        << cfg.fees.controller_ff_max_age_blocks << " reserve_cancels="
        << cfg.fees.controller_budget_reserve_cancels << "\n"
        << "  controller_costs = attached " << cfg.fees.controller_cost_offer_attached
        << " cancel_xch " << cfg.fees.controller_cost_cancel_xch
        << " cancel_cat " << cfg.fees.controller_cost_cancel_cat
        << " take " << cfg.fees.controller_cost_take << "\n";

    // Strategy: new fields.
    out << "  confirm    = " << cfg.strategy.confirmation_depth_blocks << " blocks\n"
        << "  reconcile  = " << cfg.strategy.reconciliation_interval_blocks << " blocks\n"
        << "  batch_offers = " << (cfg.strategy.batch_offers_enabled ? "ON" : "off") << "\n"
        << "  spendable_reserve = " << (cfg.strategy.min_spendable_reserve_pct * 100.0) << "%\n"
        << "  stuck_age  = " << cfg.strategy.stuck_offer_age_blocks << " blocks\n"
        << "  cancel_escalation = "
        << (cfg.strategy.cancel_escalation_enabled ? "ON" : "off")
        << " (window " << cfg.strategy.cancel_escalation_window_blocks
        << " blocks, " << cfg.strategy.cancel_escalation_max_attempts
        << " attempts, step " << cfg.strategy.cancel_escalation_fee_step_mojos
        << " / cap " << cfg.strategy.cancel_escalation_max_fee_mojos
        << " mojos, retry " << cfg.strategy.cancel_escalation_retry_blocks
        << " blocks, " << cfg.strategy.cancel_escalation_max_probes
        << " probes/heartbeat)\n"
        << "  fee_reserve_xch = " << cfg.strategy.fee_reserve_xch << "\n"
        << "  fee_min_spendable = " << cfg.strategy.fee_min_spendable_xch << "\n"
        << "  taker_min_spendable = " << cfg.strategy.taker_min_spendable_xch << "\n"
        << "  block_time_seconds = " << cfg.strategy.block_time_seconds << "\n"
        << "  min_reserve_units = " << cfg.strategy.min_reserve_units << "\n"
        << "  asset_reserve_units = " << cfg.strategy.asset_reserve_units.size()
        << " asset(s)\n"
        << "  min_offer_size_units = " << cfg.strategy.min_offer_size_units << "\n"
        << "  max_offer_size_units = " << cfg.strategy.max_offer_size_units << "\n"
        << "  min_trading_units = " << cfg.strategy.min_trading_units << "\n"
        << "  auto_rebalance = " << (cfg.strategy.auto_rebalance_enabled ? "ON" : "off") << "\n"
        << "  xch_ask_throttle = " << (cfg.strategy.xch_ask_throttle_enabled ? "ON" : "off") << "\n"
        << "  xch_ask_throttle_levels = ["
        << cfg.strategy.xch_ask_throttle_caution_xch << ", "
        << cfg.strategy.xch_ask_throttle_low_xch << ", "
        << cfg.strategy.xch_ask_throttle_critical_xch << "] XCH\n"
        << "  xch_ask_throttle_aggr = " << cfg.strategy.xch_ask_throttle_aggressiveness << "\n"
        << "  arb_reserve_coins = " << cfg.strategy.arb_reserve_coins << "\n"
        << "  cross_pair_skew = " << (cfg.strategy.cross_pair_skew_enabled ? "ON" : "off") << "\n"
        << "  cross_pair_phi  = " << cfg.strategy.cross_pair_skew_phi << "\n";

    // [PACE 2026-09-13] One line for the pace controller.
    out << "  pace = " << (cfg.strategy.pace_enabled ? "ON" : "off") << " assets=[";
    for (std::size_t i = 0; i < cfg.strategy.pace_assets.size(); ++i) {
        out << (i > 0 ? "," : "") << cfg.strategy.pace_assets[i];
    }
    out << "] horizon=" << cfg.strategy.pace_horizon_blocks
        << " enter=" << cfg.strategy.pace_enter_tol_mult
        << " exit=" << cfg.strategy.pace_exit_tol_mult
        << " resting_frac=" << cfg.strategy.pace_max_resting_frac
        << " tier=" << cfg.strategy.pace_min_tier_units << "-" << cfg.strategy.pace_max_tier_units
        << " max_tiers=" << cfg.strategy.pace_max_tiers
        << " step=" << cfg.strategy.pace_tighten_step_bps
        << " max=" << cfg.strategy.pace_tighten_max_bps
        << " edge=" << cfg.strategy.pace_min_edge_bps << "bps|"
        << cfg.strategy.pace_edge_sigma_mult << "sigma"
        << " max_sigma=" << cfg.strategy.pace_max_fair_value_sigma_bps
        << " age=" << cfg.strategy.pace_max_balance_age_blocks
        << " reprice=" << cfg.strategy.pace_reprice_min_bps << "bps/"
        << cfg.strategy.pace_reprice_min_age_blocks << "\n";

    // Volatility: new fields.
    out << "  candle_agg = " << cfg.volatility.candle_aggregation_blocks << " blocks\n";

    // Inventory aging -- operational settings.
    out << "[inventory_aging]\n"
        << "  enabled    = " << (cfg.inventory_aging.enabled ? "true" : "false") << "\n"
        << "  start      = " << cfg.inventory_aging.aging_start_blocks << " blocks\n"
        << "  max_relax  = " << cfg.inventory_aging.max_loss_relax_bps << " bps\n"
        << "  rate       = " << cfg.inventory_aging.relax_rate_bps_per_block << " bps/block\n";

    // Accounting -- double-entry ledger and reconciliation control.
    out << "[accounting]\n"
        << "  ledger     = " << (cfg.accounting.ledger_enabled ? "ON" : "off") << "\n"
        << "  alert      = " << (cfg.accounting.alert_pct * 100.0) << "% x "
        << cfg.accounting.alert_observations << " obs\n"
        << "  pause      = " << (cfg.accounting.pause_pct * 100.0) << "% x "
        << cfg.accounting.pause_observations << " obs "
        << (cfg.accounting.pause_enabled ? "(ENABLED)" : "(alert-only)") << "\n";

    // Market allocator -- dynamic capital allocation.
    out << "[market_allocator]\n"
        << "  enabled     = " << (cfg.market_allocator.enabled ? "ON" : "off") << "\n"
        << "  eval_interval = " << cfg.market_allocator.eval_interval_blocks << " blocks\n"
        << "  min_alloc   = " << (cfg.market_allocator.min_alloc_pct * 100.0) << "%\n"
        << "  max_alloc   = " << (cfg.market_allocator.max_alloc_pct * 100.0) << "%\n"
        << "  hysteresis  = " << cfg.market_allocator.hysteresis_bps << " bps\n"
        << "  smooth_alpha = " << cfg.market_allocator.smooth_alpha << "\n";

    // Recovery mode -- automatic XCH acquisition when balance low.
    out << "[recovery]\n"
        << "  enabled     = " << (cfg.recovery.enabled ? "ON" : "off") << "\n"
        << "  xch_low     = " << cfg.recovery.xch_low_threshold << " XCH\n"
        << "  xch_target  = " << cfg.recovery.xch_recovery_target << " XCH\n"
        << "  max_take    = " << cfg.recovery.max_take_per_block_xch << " XCH/block\n"
        << "  max_premium = " << cfg.recovery.max_premium_bps << " bps\n"
        << "  zero_fee_below = " << cfg.recovery.zero_fee_below_xch << " XCH\n"
        << "  cancel_on_enter = " << (cfg.recovery.cancel_on_enter ? "yes" : "no") << "\n";
    if (!cfg.recovery.pair_allowlist.empty()) {
        out << "  pair_allowlist = ";
        for (std::size_t index = 0; index < cfg.recovery.pair_allowlist.size(); ++index) {
            if (index > 0) out << ", ";
            out << cfg.recovery.pair_allowlist[index];
        }
        out << "\n";
    }

    // Buyer -- dedicated offer-taker flow.
    out << "[buyer]\n"
        << "  enabled     = " << (cfg.buyer.enabled ? "ON" : "off") << "\n";
    if (cfg.buyer.enabled) {
        if (!cfg.buyer.config_path.empty())
            out << "  config_path = " << cfg.buyer.config_path << "\n";
        out << "  fee_budget  = " << cfg.buyer.fee_budget_pct * 100.0 << "%\n"
            << "  cooldown    = " << cfg.buyer.cooldown_blocks << " blocks\n"
            << "  epoch       = " << cfg.buyer.epoch_blocks << " blocks\n"
            << "  vpin_max    = " << cfg.buyer.vpin_max << "\n"
            << "  max_takes   = " << cfg.buyer.max_takes_per_block << "/block\n"
            << "  relist_credit = " << (cfg.buyer.include_relist_credit ? "ON" : "off")
            << " (p_fill=" << cfg.buyer.relist_fill_probability << ")\n"
            << "  pairs       = " << cfg.buyer.pair_rules.size() << " rules\n";
        for (const auto& pr : cfg.buyer.pair_rules) {
            out << "    " << pr.pair_name
                << (pr.enabled ? " [enabled]" : " [disabled]")
                << " side=" << pr.side
                << " slack=" << pr.band_bps << "bps"
                << " edge>=" << pr.min_edge_bps << "bps"
                << " cap=" << pr.daily_cap_units << "/day\n";
        }
    }

    out << "======================================\n";

    // [T7-05] Use spdlog instead of std::cout to respect log-level filtering,
    // rotation, and structured output.
    spdlog::info("{}", out.str());
}

// ---------------------------------------------------------------------------
// parse_market_data -- optional `market_data:` section (T4-05).
//
// Exposes VPIN, OFI, whale detection, competitor detection params in YAML.
// ---------------------------------------------------------------------------
MarketDataSettings parse_market_data(const YAML::Node& root)
{
    const std::string sec = "market_data";
    MarketDataSettings cfg;

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_i64 = [&](const char* key, std::int64_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<std::int64_t>();
    };
    auto read_dbl = [&](const char* key, double& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<double>();
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };

    // Whale detection.
    read_i64 ("whale_trade_threshold",        cfg.whale_trade_threshold);
    read_dbl ("whale_volume_fraction",         cfg.whale_volume_fraction);
    read_u32 ("whale_window_blocks",           cfg.whale_window_blocks);
    read_dbl ("whale_max_spread_multiplier",   cfg.whale_max_spread_multiplier);

    // VPIN.
    read_dbl ("vpin_bucket_size",              cfg.vpin_bucket_size);
    read_u32 ("vpin_window_buckets",           cfg.vpin_window_buckets);

    // OFI.
    read_u32 ("ofi_window_size",               cfg.ofi_window_size);

    // Competitor detection.
    read_bool("enable_competitor_tracking",    cfg.enable_competitor_tracking);
    read_i64 ("min_competitor_offer_size",     cfg.min_competitor_offer_size);
    read_dbl ("competitor_alert_threshold_bps", cfg.competitor_alert_threshold_bps);

    // Asymmetric spread.
    read_dbl ("asymmetric_skew_factor",        cfg.asymmetric_skew_factor);

    // CEX freshness.
    read_dbl ("cex_freshness_threshold_sec",   cfg.cex_freshness_threshold_sec);
    read_dbl ("dex_last_trade_max_age_sec",    cfg.dex_last_trade_max_age_sec);

    // Order-book-derived mid-price.
    read_bool("orderbook_mid_enabled",         cfg.orderbook_mid_enabled);
    read_u32 ("orderbook_mid_depth",           cfg.orderbook_mid_depth);

    // [S20 2026-08-24] Published-mid plausibility gate.
    read_bool("mid_gate_enabled",              cfg.mid_gate_enabled);
    read_dbl ("mid_anchor_band_ratio",         cfg.mid_anchor_band_ratio);
    read_dbl ("mid_gate_book_confirm_max_spread_bps",
              cfg.mid_gate_book_confirm_max_spread_bps);
    read_dbl ("mid_gate_max_step_frac",        cfg.mid_gate_max_step_frac);
    read_dbl ("implied_cross_max_leg_spread_bps",
              cfg.implied_cross_max_leg_spread_bps);

    // [SIDEQUALITY 2026-09-01] Per-side anchor agreement.
    read_dbl ("book_side_anchor_band_ratio",
              cfg.book_side_anchor_band_ratio);
    read_dbl ("book_side_agree_max_spread_bps",
              cfg.book_side_agree_max_spread_bps);
    // [QUIET-BOOK review] How near its anchor a quiet book must be.
    read_dbl ("valuation_quiet_book_max_anchor_dev_bps",
              cfg.valuation_quiet_book_max_anchor_dev_bps);
    if (!std::isfinite(cfg.valuation_quiet_book_max_anchor_dev_bps)
        || cfg.valuation_quiet_book_max_anchor_dev_bps < 0.0) {
        throw ConfigError(sec + ".valuation_quiet_book_max_anchor_dev_bps must be "
                          "a finite value >= 0 (basis points; 0 denies every "
                          "quiet book)");
    }

    // Validate ranges.
    if (cfg.whale_volume_fraction < 0.0 || cfg.whale_volume_fraction > 1.0) {
        throw ConfigError(sec + ".whale_volume_fraction must be in [0, 1]");
    }
    if (cfg.whale_max_spread_multiplier < 1.0) {
        throw ConfigError(sec + ".whale_max_spread_multiplier must be >= 1.0");
    }
    if (cfg.vpin_bucket_size <= 0.0) {
        throw ConfigError(sec + ".vpin_bucket_size must be > 0");
    }
    if (cfg.asymmetric_skew_factor < 0.0 || cfg.asymmetric_skew_factor > 1.0) {
        throw ConfigError(sec + ".asymmetric_skew_factor must be in [0, 1]");
    }
    if (cfg.orderbook_mid_depth == 0) {
        throw ConfigError(sec + ".orderbook_mid_depth must be > 0");
    }
    // [S20] A band at or below 1.0 means "disabled", which is legal; a
    // NEGATIVE band is a sign error.  The leg-spread cap must be positive
    // or the implied cross can never form.
    //
    // Every bound below rejects non-finite values EXPLICITLY, because
    // yaml-cpp accepts `.nan` and `.inf` and both slip through ordinary
    // range comparisons -- silently defeating the very guards this section
    // configures.  NaN fails every comparison, so `NaN > 1.0` is false and
    // the anchor test would be skipped; `.inf` on a cap admits everything
    // it was meant to exclude.  Same treatment as
    // strategy.xch_cycle_commit_frac.
    if (!std::isfinite(cfg.mid_anchor_band_ratio)
        || cfg.mid_anchor_band_ratio < 0.0) {
        throw ConfigError(sec + ".mid_anchor_band_ratio must be a finite "
                                "value >= 0");
    }
    if (!std::isfinite(cfg.mid_gate_book_confirm_max_spread_bps)
        || cfg.mid_gate_book_confirm_max_spread_bps < 0.0) {
        throw ConfigError(sec + ".mid_gate_book_confirm_max_spread_bps must "
                                "be a finite value >= 0");
    }
    if (!std::isfinite(cfg.mid_gate_max_step_frac)
        || cfg.mid_gate_max_step_frac < 0.0) {
        throw ConfigError(sec + ".mid_gate_max_step_frac must be a finite "
                                "value >= 0");
    }
    if (!std::isfinite(cfg.implied_cross_max_leg_spread_bps)
        || cfg.implied_cross_max_leg_spread_bps <= 0.0) {
        throw ConfigError(sec + ".implied_cross_max_leg_spread_bps must be "
                                "a finite value > 0");
    }
    // [SIDEQUALITY 2026-09-01] Non-negative and finite; <= 1.0 is the
    // documented "disabled" setting rather than an error, matching
    // mid_anchor_band_ratio's convention.
    if (!std::isfinite(cfg.book_side_anchor_band_ratio)
        || cfg.book_side_anchor_band_ratio < 0.0) {
        throw ConfigError(sec + ".book_side_anchor_band_ratio must be a "
                                "finite value >= 0");
    }
    if (!std::isfinite(cfg.book_side_agree_max_spread_bps)
        || cfg.book_side_agree_max_spread_bps < 0.0) {
        throw ConfigError(sec + ".book_side_agree_max_spread_bps must be a "
                                "finite value >= 0");
    }
    // A side band WIDER than the published-mid gate's own band would let a
    // side stay a trusted reference while the mid it implies is refused as
    // implausible -- the two would be adjudicating the same question and
    // disagreeing.  Warn rather than throw: it is a coherence smell, not an
    // unsafe value, and the operator may be deliberately loosening the side
    // test while leaving the gate alone.
    if (cfg.book_side_anchor_band_ratio > 1.0
        && cfg.mid_anchor_band_ratio > 1.0
        && cfg.book_side_anchor_band_ratio > cfg.mid_anchor_band_ratio) {
        spdlog::warn("[Config] {}.book_side_anchor_band_ratio ({:.2f}) is "
                     "wider than mid_anchor_band_ratio ({:.2f}): a book side "
                     "can stay a trusted reference while the published mid "
                     "it implies is rejected", sec,
                     cfg.book_side_anchor_band_ratio,
                     cfg.mid_anchor_band_ratio);
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_adverse_selection -- optional `adverse_selection:` section (T4-05).
// ---------------------------------------------------------------------------
AdverseSelectionSettings parse_adverse_selection(const YAML::Node& root)
{
    const std::string sec = "adverse_selection";
    AdverseSelectionSettings cfg;

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_dbl = [&](const char* key, double& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<double>();
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };

    read_dbl ("prior_alpha",        cfg.prior_alpha);
    read_dbl ("prior_beta",         cfg.prior_beta);
    read_u32 ("observation_blocks", cfg.observation_blocks);
    read_dbl ("adverse_threshold",  cfg.adverse_threshold);
    read_u32 ("max_history",        cfg.max_history);
    read_dbl ("decay_factor",       cfg.decay_factor);

    if (cfg.prior_alpha <= 0.0 || cfg.prior_beta <= 0.0) {
        throw ConfigError(sec + ".prior_alpha and .prior_beta must be > 0");
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_market_allocator -- optional `market_allocator:` section.
// ---------------------------------------------------------------------------
MarketAllocatorConfig parse_market_allocator(const YAML::Node& root)
{
    const std::string sec = "market_allocator";
    MarketAllocatorConfig cfg;

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_u32 = [&](const char* key, uint32_t& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<uint32_t>();
    };
    auto read_dbl = [&](const char* key, double& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<double>();
    };

    read_bool("enabled",              cfg.enabled);
    read_u32 ("eval_interval_blocks", cfg.eval_interval_blocks);
    read_dbl ("min_alloc_pct",        cfg.min_alloc_pct);
    read_dbl ("max_alloc_pct",        cfg.max_alloc_pct);
    read_dbl ("hysteresis_bps",       cfg.hysteresis_bps);
    read_dbl ("smooth_alpha",         cfg.smooth_alpha);
    read_dbl ("weight_spread",        cfg.weight_spread);
    read_dbl ("weight_volume",        cfg.weight_volume);
    read_dbl ("weight_competition",   cfg.weight_competition);
    read_dbl ("weight_fill_rate",     cfg.weight_fill_rate);
    read_dbl ("weight_tri_arb",       cfg.weight_tri_arb);
    read_dbl ("tri_arb_fee_bps",      cfg.tri_arb_fee_bps);
    read_dbl ("tri_arb_min_edge_bps", cfg.tri_arb_min_edge_bps);

    // Validate.
    if (cfg.min_alloc_pct < 0.0 || cfg.min_alloc_pct > 1.0)
        throw ConfigError(sec + ".min_alloc_pct must be in [0, 1]");
    if (cfg.max_alloc_pct < cfg.min_alloc_pct || cfg.max_alloc_pct > 1.0)
        throw ConfigError(sec + ".max_alloc_pct must be in [min_alloc_pct, 1]");
    if (cfg.smooth_alpha <= 0.0 || cfg.smooth_alpha > 1.0)
        throw ConfigError(sec + ".smooth_alpha must be in (0, 1]");

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_recovery -- optional `recovery:` section for XCH recovery mode.
// ---------------------------------------------------------------------------
RecoveryConfig parse_recovery(const YAML::Node& root)
{
    const std::string sec = "recovery";
    RecoveryConfig cfg;

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];

    auto read_bool = [&](const char* key, bool& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<bool>();
    };
    auto read_dbl = [&](const char* key, double& out) {
        if (node[key] && node[key].IsDefined() && !node[key].IsNull())
            out = node[key].as<double>();
    };

    read_bool("enabled",                cfg.enabled);
    read_dbl ("xch_low_threshold",      cfg.xch_low_threshold);
    read_dbl ("xch_recovery_target",    cfg.xch_recovery_target);
    read_dbl ("max_take_per_block_xch", cfg.max_take_per_block_xch);
    read_dbl ("max_premium_bps",        cfg.max_premium_bps);
    read_bool("cancel_on_enter",        cfg.cancel_on_enter);
    read_dbl ("zero_fee_below_xch",     cfg.zero_fee_below_xch);
    if (node["pair_allowlist"] && node["pair_allowlist"].IsSequence()) {
        cfg.pair_allowlist.clear();
        for (const auto& item : node["pair_allowlist"]) {
            cfg.pair_allowlist.push_back(item.as<std::string>());
        }
    }

    // Validate.
    if (cfg.xch_low_threshold < 0.0)
        throw ConfigError(sec + ".xch_low_threshold must be >= 0");
    if (cfg.xch_recovery_target <= cfg.xch_low_threshold)
        throw ConfigError(sec + ".xch_recovery_target must be > xch_low_threshold");
    if (cfg.max_take_per_block_xch <= 0.0)
        throw ConfigError(sec + ".max_take_per_block_xch must be > 0");
    if (cfg.max_premium_bps < 0.0)
        throw ConfigError(sec + ".max_premium_bps must be >= 0");
    if (cfg.zero_fee_below_xch < 0.0)
        throw ConfigError(sec + ".zero_fee_below_xch must be >= 0");
    for (const auto& pair_name : cfg.pair_allowlist) {
        if (pair_name.empty())
            throw ConfigError(sec + ".pair_allowlist entries must be non-empty");
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_buyer -- optional `buyer:` section or external buyer.yaml.
//
// The buyer config can be:
//   1. Inline in config.yaml under `buyer:` key.
//   2. In a separate file specified by `buyer.config_path`.
//   3. Absent / disabled (returns defaults with enabled=false).
// ---------------------------------------------------------------------------
BuyerConfig parse_buyer(const YAML::Node& root)
{
    const std::string sec = "buyer";
    BuyerConfig cfg;

    if (!root[sec] || !root[sec].IsMap()) {
        return cfg;  // disabled by default
    }
    const YAML::Node& node = root[sec];

    // Helper lambdas matching the pattern used throughout config.cpp.
    auto read_bool = [&](const YAML::Node& n, const char* key, bool& out) {
        if (n[key] && n[key].IsDefined() && !n[key].IsNull())
            out = n[key].as<bool>();
    };
    auto read_dbl = [&](const YAML::Node& n, const char* key, double& out) {
        if (n[key] && n[key].IsDefined() && !n[key].IsNull())
            out = n[key].as<double>();
    };
    auto read_u32 = [&](const YAML::Node& n, const char* key, uint32_t& out) {
        if (n[key] && n[key].IsDefined() && !n[key].IsNull())
            out = n[key].as<uint32_t>();
    };
    auto read_str = [&](const YAML::Node& n, const char* key, std::string& out) {
        if (n[key] && n[key].IsDefined() && !n[key].IsNull())
            out = n[key].as<std::string>();
    };

    // Check if an external buyer.yaml is specified.
    read_str(node, "config_path", cfg.config_path);

    // If external file specified, load and deep-merge it over the inline
    // node. Accept either a bare buyer section body or a wrapped top-level
    // `buyer:` map for operator convenience.
    YAML::Node buyer_root = YAML::Clone(node);
    if (!cfg.config_path.empty()) {
        try {
            YAML::Node external = YAML::LoadFile(cfg.config_path);
            if (external.IsMap()) {
                const YAML::Node external_body =
                    (external[sec] && external[sec].IsMap())
                        ? external[sec]
                        : external;

                for (auto it = external_body.begin(); it != external_body.end(); ++it) {
                    const auto key = it->first.as<std::string>();
                    buyer_root[key] = YAML::Clone(it->second);
                }
                spdlog::info("Buyer config loaded from '{}'", cfg.config_path);
            }
        } catch (const YAML::BadFile&) {
            spdlog::warn("Buyer config_path '{}' not found -- using inline defaults",
                         cfg.config_path);
        } catch (const YAML::Exception& e) {
            throw ConfigError("Failed to load buyer config from '" + cfg.config_path
                              + "': " + std::string(e.what()));
        }
    }

    // Parse global settings from the (possibly merged) buyer_root.
    read_bool(buyer_root, "enabled",                cfg.enabled);
    read_dbl (buyer_root, "fee_budget_pct",         cfg.fee_budget_pct);
    read_u32 (buyer_root, "cooldown_blocks",        cfg.cooldown_blocks);
    read_u32 (buyer_root, "epoch_blocks",           cfg.epoch_blocks);
    read_dbl (buyer_root, "vpin_max",               cfg.vpin_max);
    read_dbl (buyer_root, "slippage_buffer_bps",    cfg.slippage_buffer_bps);
    read_dbl (buyer_root, "toxicity_buffer_bps",    cfg.toxicity_buffer_bps);
    read_bool(buyer_root, "require_cex_ref",        cfg.require_cex_ref);
    read_u32 (buyer_root, "max_cex_age_blocks",     cfg.max_cex_age_blocks);
    read_u32 (buyer_root, "max_takes_per_block",    cfg.max_takes_per_block);
    read_bool(buyer_root, "respect_recovery_mode",  cfg.respect_recovery_mode);
    read_bool(buyer_root, "respect_flash_crash",    cfg.respect_flash_crash);
    read_bool(buyer_root, "include_relist_credit",  cfg.include_relist_credit);
    read_dbl (buyer_root, "relist_fill_probability", cfg.relist_fill_probability);

    // Parse per-pair rules. Support both `pair_rules:` and the older `pairs:`
    // spelling, plus both `pair_name` and `name` for the pair key.
    YAML::Node pair_rules;
    if (buyer_root["pair_rules"] && buyer_root["pair_rules"].IsSequence()) {
        pair_rules = buyer_root["pair_rules"];
    } else if (buyer_root["pairs"] && buyer_root["pairs"].IsSequence()) {
        pair_rules = buyer_root["pairs"];
    }

    if (pair_rules && pair_rules.IsSequence()) {
        for (const auto& pnode : pair_rules) {
            BuyerPairRule rule;
            read_str (pnode, "name",                   rule.pair_name);
            if (rule.pair_name.empty()) {
                read_str(pnode, "pair_name",          rule.pair_name);
            }
            read_bool(pnode, "enabled",                rule.enabled);
            read_str (pnode, "side",                   rule.side);
            read_dbl (pnode, "band_bps",               rule.band_bps);
            read_dbl (pnode, "min_edge_bps",           rule.min_edge_bps);
            read_dbl (pnode, "max_take_units",         rule.max_take_units);
            read_dbl (pnode, "min_take_units",         rule.min_take_units);
            read_dbl (pnode, "daily_cap_units",        rule.daily_cap_units);
            read_dbl (pnode, "max_premium_over_cex_bps", rule.max_premium_over_cex_bps);
            read_dbl (pnode, "inventory_ratio_cap",    rule.inventory_ratio_cap);

            if (rule.pair_name.empty()) {
                throw ConfigError(sec + ".pair_rules[]: 'pair_name' (or legacy 'name') is required");
            }
            if (rule.side != "ask" && rule.side != "bid") {
                throw ConfigError(sec + ".pair_rules[" + rule.pair_name
                                  + "].side must be 'ask' or 'bid'");
            }
            if (rule.min_take_units >= rule.max_take_units) {
                throw ConfigError(sec + ".pair_rules[" + rule.pair_name
                                  + "]: min_take_units must be < max_take_units");
            }
            if (rule.inventory_ratio_cap <= 0.0 || rule.inventory_ratio_cap > 1.0) {
                throw ConfigError(sec + ".pair_rules[" + rule.pair_name
                                  + "]: inventory_ratio_cap must be in (0, 1]");
            }
            if (rule.band_bps <= 0.0 || rule.min_edge_bps < 0.0) {
                throw ConfigError(sec + ".pair_rules[" + rule.pair_name
                                  + "]: band_bps must be > 0 and min_edge_bps must be >= 0");
            }
            if (rule.daily_cap_units <= 0.0) {
                throw ConfigError(sec + ".pair_rules[" + rule.pair_name
                                  + "]: daily_cap_units must be > 0");
            }
            cfg.pair_rules.push_back(std::move(rule));
        }
    }

    // Validate global settings.
    if (cfg.enabled && cfg.pair_rules.empty()) {
        throw ConfigError(sec + ": enabled=true but no pair rules defined");
    }
    if (cfg.fee_budget_pct < 0.0 || cfg.fee_budget_pct > 1.0) {
        throw ConfigError(sec + ".fee_budget_pct must be in [0, 1]");
    }
    if (cfg.epoch_blocks < 100) {
        throw ConfigError(sec + ".epoch_blocks must be >= 100");
    }
    if (cfg.max_takes_per_block == 0) {
        throw ConfigError(sec + ".max_takes_per_block must be >= 1");
    }
    if (cfg.vpin_max <= 0.0 || cfg.vpin_max > 1.0) {
        throw ConfigError(sec + ".vpin_max must be in (0, 1]");
    }
    if (cfg.relist_fill_probability < 0.0 || cfg.relist_fill_probability > 1.0) {
        throw ConfigError(sec + ".relist_fill_probability must be in [0, 1]");
    }
    if (cfg.slippage_buffer_bps < 0.0 || cfg.toxicity_buffer_bps < 0.0) {
        throw ConfigError(sec + ".slippage_buffer_bps and .toxicity_buffer_bps must be >= 0");
    }

    return cfg;
}

// ---------------------------------------------------------------------------
// parse_engine -- optional `engine:` section.  [S74 2026-09-20]
//
// One key today: shutdown_offers, the stop policy used when a stop request
// names none (xop/util/stop_offers_policy.hpp).  Absent means "cancel", so a
// config written before the key existed behaves exactly as it did.
//
// STRICT, unlike the older sections: a section that is not a mapping, a key
// this build does not know and a value it cannot read are all errors.  This
// key decides what happens to a live book when nobody is there to answer, and
// every lenient reading of a typo ("shutdown_offer: keep", "engine: keep",
// "shutdown_offers: kep") is a silent "cancel" the operator did not choose.
// [review] "A value it cannot read" INCLUDES A BLANK ONE.  `shutdown_offers:`
// with nothing after it used to fall through to the default -- a silent
// "cancel" arriving through the one section whose whole point is that it never
// does that.  An empty SECTION is still "not set": there the key is absent.
// ---------------------------------------------------------------------------
EngineConfig parse_engine(const YAML::Node& root)
{
    const std::string sec = "engine";
    EngineConfig cfg;

    if (!root[sec] || !root[sec].IsDefined() || root[sec].IsNull()) {
        return cfg;
    }
    const YAML::Node& node = root[sec];
    if (!node.IsMap()) {
        throw ConfigError(sec + " must be a mapping with the key "
                          "shutdown_offers (cancel or keep)");
    }
    bool key_present = false;
    for (auto it = node.begin(); it != node.end(); ++it) {
        const std::string key =
            it->first.IsScalar() ? it->first.as<std::string>() : std::string("<non-scalar key>");
        if (key != "shutdown_offers") {
            throw ConfigError(sec + "." + key + " is not a known key (the only "
                              "key in this section is shutdown_offers)");
        }
        key_present = true;
    }
    // [review] An EMPTY section (`engine:`, `engine: {}`) really is "not set":
    // the key was never written, and absent means cancel exactly as it did
    // before the key existed.  A key that IS written and left BLANK
    // (`shutdown_offers:`) is a different thing -- a half-finished edit -- and
    // letting it read as "cancel" is precisely the silent default this section
    // says it refuses.  Rejected below with the rest of the unreadable values.
    if (!key_present) {
        return cfg;
    }

    const YAML::Node& value = node["shutdown_offers"];
    const bool has_value = static_cast<bool>(value) && value.IsDefined()
                           && !value.IsNull();
    const std::optional<util::StopOffersPolicy> policy =
        (has_value && value.IsScalar())
            ? util::parse_stop_offers_policy(value.as<std::string>())
            : std::nullopt;
    if (!policy.has_value()) {
        std::string got;
        if (!has_value) {
            got = "an empty value";
        } else if (value.IsScalar()) {
            got = "\"" + value.as<std::string>() + "\"";
        } else {
            got = "a non-scalar value";
        }
        throw ConfigError(
            sec + ".shutdown_offers must be \"cancel\" or \"keep\" (got "
            + got
            + "): it decides what a stop does with the resting offers "
              "when the stop request does not say");
    }
    cfg.shutdown_offers = *policy;
    return cfg;
}

// [PACE D1 2026-09-13] Per-pair concentration overrides.  The EFFECTIVE soft
// limit (override or risk.soft_limit_pct) must be below the effective hard
// limit for every configured pair, enabled or not, with or without the pace
// controller.  A pair whose effective limits differ from the global pair is
// announced at warn level: relaxing a risk limit must never be silent.
// parse_risk already requires risk.soft_limit_pct < risk.hard_limit_pct, so a
// pair without overrides can never fail here.
void validate_pair_concentration_overrides(const AppConfig& cfg)
{
    for (std::size_t i = 0; i < cfg.pairs.size(); ++i) {
        const PairConfig& pc = cfg.pairs[i];
        const double soft_eff = pc.soft_limit_pct_override.value_or(cfg.risk.soft_limit_pct);
        const double hard_eff = pc.hard_limit_pct_override.value_or(cfg.risk.hard_limit_pct);
        if (!(soft_eff < hard_eff)) {
            throw ConfigError("pairs[" + std::to_string(i) + "] (" + pc.name
                              + "): effective soft limit " + std::to_string(soft_eff)
                              + " (soft_limit_pct_override, else risk.soft_limit_pct)"
                              + " must be below effective hard limit "
                              + std::to_string(hard_eff)
                              + " (hard_limit_pct_override, else risk.hard_limit_pct)");
        }
        if (soft_eff != cfg.risk.soft_limit_pct || hard_eff != cfg.risk.hard_limit_pct) {
            spdlog::warn("[Config] pairs[{}] ({}): concentration limits overridden -- "
                         "soft {:.3f} (global {:.3f}), hard {:.3f} (global {:.3f}); "
                         "apply_limits and get_limit_status use them for THIS pair "
                         "only, on both the base-overweight bid and the "
                         "quote-overweight ask",
                         i, pc.name, soft_eff, cfg.risk.soft_limit_pct,
                         hard_eff, cfg.risk.hard_limit_pct);
        }
    }
}

// [LIVECFG] An ENABLED CoinGecko or TibetSwap feed builds a sliding-window
// rate limiter that refuses a zero capacity or a zero window (std::
// invalid_argument from the client constructor). At startup that was an
// unnamed engine crash; on a live reload the client is rebuilt only after
// the running settings have moved, so the save would half-apply and lose the
// feed. Refused here instead, with the key named. A disabled feed builds no
// client, so its values are not judged.
void validate_feed_rate_limits(const AppConfig& cfg)
{
    auto check = [](const char* sec, bool enabled, std::uint32_t max_requests,
                    std::uint32_t window_ms) {
        if (!enabled) return;
        if (max_requests == 0) {
            throw ConfigError(std::string(sec)
                              + ".rate_limit_max_requests must be >= 1 while "
                                "the feed is enabled");
        }
        if (window_ms == 0) {
            throw ConfigError(std::string(sec)
                              + ".rate_limit_window_ms must be >= 1 while "
                                "the feed is enabled");
        }
    };
    check("coingecko", cfg.coingecko.enabled,
          cfg.coingecko.rate_limit_max_requests, cfg.coingecko.rate_limit_window_ms);
    check("tibetswap", cfg.tibetswap.enabled,
          cfg.tibetswap.rate_limit_max_requests, cfg.tibetswap.rate_limit_window_ms);
}

// [PACE 2026-09-13] Checks that need more than the strategy section; they
// run only with pace enabled.
//   * The CoinGecko feed age must be establishable: pace refuses a fair value
//     whose feed is stale, and a non-finite or non-positive threshold can
//     never read fresh.
//   * Scope: every ENABLED pair touching a pace asset K must be XCH/K (base
//     xch, quote K), so the reducing side is always the bid.  Base-managed and
//     CAT/CAT pacing are rejected; disabled pairs are ignored.
//   * Such a pair must not be a stablecoin pair: the peg guard runs before
//     the pace price post-pass, which could otherwise lift a bid past the peg.
void validate_pace_config(const AppConfig& cfg)
{
    if (!cfg.strategy.pace_enabled) {
        return;
    }
    const double threshold = cfg.market_data.cex_freshness_threshold_sec;
    if (!(std::isfinite(threshold) && threshold > 0.0)) {
        throw ConfigError("strategy.pace_enabled requires a finite "
                          "market_data.cex_freshness_threshold_sec > 0 (got "
                          + std::to_string(threshold) + "): pace refuses a fair value whose "
                          "CoinGecko feed age cannot be established");
    }
    auto upper = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    };
    for (const std::string& asset : cfg.strategy.pace_assets) {
        for (std::size_t i = 0; i < cfg.pairs.size(); ++i) {
            const PairConfig& pc = cfg.pairs[i];
            if (!pc.enabled) {
                continue;
            }
            const auto legs = split_pair_legs(pc.name);
            const std::string base_leg = legs ? upper(legs->first) : std::string{};
            const std::string quote_leg = legs ? upper(legs->second) : std::string{};
            if (base_leg != asset && quote_leg != asset) {
                continue;
            }
            if (pc.base_asset_id != "xch" || base_leg != "XCH" || quote_leg != asset) {
                throw ConfigError("strategy.pace_assets: every enabled pair touching " + asset
                                  + " must be XCH/" + asset + " (base xch, quote " + asset
                                  + "); pairs[" + std::to_string(i) + "] (" + pc.name
                                  + ") is not. Base-managed and CAT/CAT pacing are out of scope");
            }
            if (pc.is_stablecoin) {
                throw ConfigError("strategy.pace_assets: pairs[" + std::to_string(i) + "] ("
                                  + pc.name + ") paces " + asset + " and must not set "
                                  "is_stablecoin: the peg guard runs before the pace price "
                                  "post-pass, which could lift a bid past the peg");
            }
        }
    }
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// YAML deep-merge: recursively overlay `src` onto `dst` (maps merge, scalars
// and sequences in `src` replace `dst`).  Used to layer secrets.yaml onto
// the main config tree.
// ---------------------------------------------------------------------------
static void deep_merge(YAML::Node dst, const YAML::Node& src)
{
    if (!src.IsMap()) return;
    for (auto it = src.begin(); it != src.end(); ++it) {
        const auto key = it->first.as<std::string>();
        if (it->second.IsMap() && dst[key] && dst[key].IsMap()) {
            deep_merge(dst[key], it->second);
        } else {
            dst[key] = YAML::Clone(it->second);
        }
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

// [S29 review round 2] AN EMPTY REGISTRY MUST NOT BOOT INTO A ZERO BOOK.
//
// Before the registry, "wUSDC.b is a dollar" was compiled into fifteen call
// sites.  Retiring that is the point of this work -- but it also means a
// config written before `pegged_assets` existed now declares NOTHING, and
// all fifteen implicit anchors are simply gone.  usd_per_xch() then finds no
// par wrapper among the enabled pairs and returns 0.0, every asset prices at
// $0, and equity collapses: precisely the S27 incident, arriving through the
// upgrade meant to make valuation safer.
//
// The tempting fix is to ship a default declaration so the registry is never
// empty.  That is the wrong shape twice over.  It re-introduces exactly the
// hardcoded "this symbol is worth a dollar" belief the registry exists to
// delete, only centralised -- and the only plausible candidate is wUSDC.b,
// whose issuer was compromised on 2026-08-25 and whose implied peg ran
// $0.73-$0.75 for hours.  A built-in default would ship the specific belief
// that caused the loss, and would still not rescue an operator whose enabled
// pairs quote in something else.
//
// So: no default, and no silent zero either -- a loud, specific warning
// naming the pairs and both ways to fix it.
//
// WHY A WARNING AND NOT A HARD FAILURE.  Refusing to start was the first
// attempt and it rejected 35 existing configurations, including this
// project's own kMinimalValidYaml -- which is anchorless by design, and
// which PeggedAssets_AbsentSectionIsLegalAndEmpty deliberately asserts is
// legal.  Parse time cannot tell a real deployment about to price a live
// book from a fixture that will never hold anything, because it does not
// know what is in the wallet.
//
// The runtime guard does know, and it ARRIVES WITH PR #117 (S27):
// unvaluable_book_must_fail_closed() pauses the engine when the book cannot
// be valued, with actual holdings in hand.  On THIS branch an unvalued book
// does not pause automatically -- the warning below says so -- and the
// enforcement lands when #117 merges on top.  This is the early, actionable
// heads-up that names the fix before the operator hits it.
void validate_usd_anchor(const AppConfig& cfg)
{
    // An external XCH/USD feed is an anchor in its own right and needs no
    // declaration at all (S27).  With one configured, every XCH-based
    // conversion has a route and there is nothing to complain about.
    //
    // But only if the RUNTIME will actually accept it. usd_per_xch() gates
    // the cached CoinGecko price through coingecko_feed_fresh_for_revival(),
    // which treats a non-positive or non-finite threshold as permanently
    // stale -- deliberately, so a frozen feed cannot quote forever. A config
    // with cex_freshness_threshold_sec: 0 is therefore legal, silent, and
    // anchorless: this check passed on the declaration while every tick
    // rejected the value. Requiring a usable threshold here keeps the
    // startup verdict and the runtime behaviour in agreement.
    if (cfg.coingecko.enabled
            && std::isfinite(cfg.market_data.cex_freshness_threshold_sec)
            && cfg.market_data.cex_freshness_threshold_sec > 0.0) {
        const auto& ids = cfg.coingecko.coin_ids;
        if (std::find(ids.begin(), ids.end(), "chia") != ids.end()) {
            return;
        }
    }

    // The only route is an enabled pair whose quote asset carries a
    // declared, enforced USD par.
    // [review] MIRROR BOTH RUNTIME PREDICATES, or this certifies an anchor
    // usd_per_xch() will not use. That function accepts only an enabled
    // pair whose BASE is XCH and whose quote is a par WRAPPER -- which
    // excludes prefer_market_cross assets, since those are valued through
    // their market rather than their par. Checking any base and ignoring
    // prefer_market_cross meant a config of only BYC/wUSDC.b, or only
    // XCH/BYC with BYC cross-preferring, suppressed the warning while
    // usd_per_xch() returned 0 and every XCH-quoted conversion stayed
    // unavailable.
    for (const auto& pair : cfg.pairs) {
        if (!pair.enabled) continue;
        if (pair.base_asset_id != "xch") continue;
        const auto* a = cfg.pegged_assets.find(pair.quote_asset_id);
        if (a != nullptr && a->enforce && !a->prefer_market_cross
                && a->peg_currency == "USD") {
            return;
        }
    }

    std::string enabled_names;
    for (const auto& pair : cfg.pairs) {
        if (!pair.enabled) continue;
        if (!enabled_names.empty()) enabled_names += ", ";
        enabled_names += pair.name;
    }
    // Nothing enabled means nothing to value and nothing to protect, so an
    // anchorless config is a legitimate (if idle) state rather than a fault.
    if (enabled_names.empty()) {
        return;
    }

    // The wording is deliberately narrower than an earlier draft, which
    // promised the engine "will pause fail-closed rather than trade blind".
    // That behaviour is S27's (PR #117); on this branch a never-valued asset
    // does not set `degraded`, so nothing pauses -- equity simply reads $0,
    // and equity_drawdown_frac returns 0.0 against a non-positive peak, so
    // both breakers sit INERT rather than tripping. Promising protection
    // that does not exist is worse than the missing anchor: an operator who
    // reads it has been told the fault is contained.
    //
    // [review] The reverse became true in this PR and the message did not
    // follow. unvaluable_book_must_fail_closed() pauses after the grace, so
    // "nothing pauses automatically" now UNDER-promises -- an operator with
    // an anchorless config was told the build has no automatic protection
    // and would then meet a "Manual intervention required" pause they had
    // been told could not happen. The error direction is the safe one; the
    // description is still wrong, and a diagnostic nobody can match to the
    // behaviour is a diagnostic they stop reading.
    spdlog::warn(
        // [review] Scoped to what actually follows. The earlier wording
        // said every asset values at $0 and both breakers sit inert, which
        // is false for some configurations this matches: with only XCH/BYC
        // and BYC cross-preferring, quote_usd_factor() falls back to the
        // declared par and asset_usd_pseudo_price() can still value both, so
        // equity need not be zero. Overstating a warning is how it gets
        // dismissed the time it is right.
        "[Config] NO usd_per_xch() ANCHOR IS REACHABLE. Nothing priced "
        "THROUGH XCH can be valued -- usd_per_xch() returns 0, so every "
        "XCH-quoted conversion is unavailable. Assets with their own "
        "enforced par may still value. IF that leaves equity at or near zero, "
        "both drawdown breakers sit inert, because they cannot fire against a "
        "zero peak -- which is the 2026-08-25 incident. This build DOES "
        "protect itself: after the drawdown grace expires with an unvaluable "
        "book, the engine fails closed and pauses, requiring manual "
        "intervention. Enabled pairs: {}. Fix by declaring an "
        "enabled XCH pair's quote asset under `pegged_assets:` with "
        "enforce: true and prefer_market_cross: false (see "
        "config.example.yaml; a config written before that section existed "
        "declares nothing, and the old built-in $1 assumptions are gone).",
        enabled_names);
}

// [review #151] A DECLARED, ENFORCED ASSET THAT NOTHING OBSERVES.
//
// Deleting the blanket "NOT YET WIRED" warning was right -- it was false --
// but it was also the only startup surface that hinted an asset could carry
// thresholds and no watch. This reports the case that is actually true, and
// only that case.
//
// step_observe_asset_pegs skips an asset with enforce:false, and otherwise
// needs SOME ENABLED pair crossing that asset against XCH to produce an
// observation. Without one, usd_obs stays NaN, which enters observe_peg's
// data-gap branch and HOLDS the streak rather than clearing it -- so the
// asset is not watched at all, indefinitely, and nothing says so.
//
// Deliberately NOT keyed on whether thresholds were declared: the defaults
// are live values, so an asset with enforce:true and no declared thresholds
// is just as unobserved. enforce:false is an explicit operator instruction
// and is silent by design.
//
// A sibling of validate_usd_anchor rather than part of it: that function
// returns on the FIRST usable anchor, so it cannot also walk every asset.
void validate_enforced_pegs_are_observable(const AppConfig& cfg)
{
    for (const PeggedAsset* a : cfg.pegged_assets.all()) {
        if (a == nullptr || !a->enforce) continue;

        bool observed = false;
        for (const auto& pair : cfg.pairs) {
            if (!pair.enabled) continue;
            const bool xch_base  = pair.base_asset_id == "xch"
                                && pair.quote_asset_id == a->asset_id;
            const bool xch_quote = pair.quote_asset_id == "xch"
                                && pair.base_asset_id == a->asset_id;
            if (xch_base || xch_quote) { observed = true; break; }
        }
        if (observed) continue;

        spdlog::warn(
            "[Config] pegged_assets.{} ({}) is declared with enforce: true "
            "but NO ENABLED pair crosses it against XCH, so "
            "step_observe_asset_pegs produces no observation for it. Its "
            "peg is NOT being watched: the deviation streak is held, not "
            "cleared, so it will never warn and never suspend. This is the "
            "S30 shape -- an asset everyone believes is monitored while its "
            "only watch lived on a pair that had been disabled. Either "
            "enable a pair crossing it against XCH, or set enforce: false "
            "to say the peg is deliberately unenforced.",
            a->asset_id, a->symbol);
    }
}

// [LIVECFG] The checks that span sections (and so cannot live in a single
// parse_*), shared by load_config() and the engine's live reload: a reload
// merges the saved file with the running engine's restart-only values, and
// that MERGED config must pass them too.
void validate_config_relations(const AppConfig& cfg)
{
    validate_usd_anchor(cfg);
    validate_enforced_pegs_are_observable(cfg);
    validate_pair_concentration_overrides(cfg);
    validate_feed_rate_limits(cfg);
    validate_pace_config(cfg);

    // [S70 2026-09-20] Cross-section: ttl_cancel_mode: expire spares only an
    // offer that carries an on-chain expiry.  With no expiry configured on
    // the strategy or on any pair it spares nothing, yet the config would
    // read as "age cancels are off" -- so refuse the combination at load,
    // naming the way out, rather than let the operator watch ttl_expired
    // cancels continue under a mode that claims to have stopped them.
    //
    // [review #164] Judged on each pair's EFFECTIVE expiry, through the one
    // function the posting path uses (execution::effective_offer_expiry_secs):
    // a present 0 override BINDS, so a global expiry that every pair opts out
    // of attaches no timelock anywhere.  The first revision counted the global
    // regardless and accepted exactly that config.  Only ENABLED pairs count:
    // a disabled pair posts nothing, and enabling one needs a restart, which
    // re-runs this check.  With no enabled pair at all there is nothing for
    // the mode to mislead about, and the config loads.
    if (cfg.strategy.ttl_cancel_mode == TtlCancelMode::Expire) {
        bool any_enabled = false;
        bool any_expiry  = false;
        for (const auto& p : cfg.pairs) {
            if (!p.enabled) {
                continue;
            }
            any_enabled = true;
            if (execution::effective_offer_expiry_secs(
                    p.offer_expiry_secs_override,
                    cfg.strategy.offer_expiry_secs) > 0u) {
                any_expiry = true;
            }
        }
        if (any_enabled && !any_expiry) {
            throw ConfigError(
                "strategy.ttl_cancel_mode: expire requires an on-chain expiry "
                "on at least one ENABLED pair -- set strategy.offer_expiry_secs "
                "above 0 (a pair's offer_expiry_secs_override: 0 opts that pair "
                "out), or give a pair its own offer_expiry_secs_override, or "
                "set ttl_cancel_mode back to 'cancel'. With no expiry attached, "
                "every offer keeps the hard TTL and the mode changes nothing.");
        }
    }

    // [TIERMIN 2026-10-29] Batching merges a side's tiers into one wallet
    // offer (post_merged_side), so Step 8 could neither retire a tier the
    // minimums skip nor resize one below its minimum inside it.
    for (std::size_t i = 0; i < cfg.pairs.size(); ++i) {
        if (cfg.strategy.batch_offers_enabled && has_tier_minimums(cfg.pairs[i])) {
            throw ConfigError(
                "pairs[" + std::to_string(i) + "] (" + cfg.pairs[i].name
                + "): tight_tier_min_offer_units / wide_tier_min_offer_units "
                "cannot be combined with strategy.batch_offers_enabled: "
                "batching merges a side's tiers into one offer. Disable "
                "batching, or remove the tier minimums.");
        }
    }

    // Cross-section: revive_market quotes from the fair-value solve with
    // no order-book reference, so its whole safety envelope is carried by
    // a handful of strategy/market-data knobs -- and several of them have
    // legal "disable" settings (0 by convention, .inf by arithmetic) that
    // exist for other purposes.  Any one of them being disabled lets a
    // revived ladder quote a frozen or unbounded price:
    //
    //  * cex_freshness_threshold_sec -- the runtime gate reads a
    //    non-positive value as "never fresh" and the pair sits silent;
    //  * fair_value_amm_max_age_sec  -- <= 0 admits AMM edges of ANY age
    //    into the graph, so a frozen TibetSwap edge can pin the solve
    //    while CoinGecko stays fresh;
    //  * quote_width_sigma_mult      -- 0 removes the sigma term from the
    //    width floor, the bound the untrusted-solve branch explicitly
    //    relies on in place of the fair-value clamp;
    //  * fair_value_stale_sigma_bps_per_print -- 0 disables the term that
    //    demotes a frozen transitive book edge, so a stale edge keeps
    //    fixed weight in the solve forever.
    //
    // Loud, not silent: refuse the combination at load, naming the pair,
    // the knob, and the way out.  Table-driven so the next knob someone
    // finds is a one-line addition, not a new bug class.
    {
        const auto usable = [](double v) {
            return std::isfinite(v) && v > 0.0;
        };
        struct ReviveSafetyKnob {
            const char* name;
            double      value;
            double      default_value;
            const char* why;
        };
        const ReviveSafetyKnob knobs[] = {
            {"market_data.cex_freshness_threshold_sec",
             cfg.market_data.cex_freshness_threshold_sec, 120.0,
             "the revive path refuses to quote from a feed whose "
             "freshness cannot be established"},
            {"strategy.fair_value_amm_max_age_sec",
             cfg.strategy.fair_value_amm_max_age_sec, 300.0,
             "with AMM edge expiry disabled, a frozen TibetSwap feed "
             "could pin the fair-value solve while CoinGecko stays fresh"},
            {"strategy.quote_width_sigma_mult",
             cfg.strategy.quote_width_sigma_mult, 1.0,
             "the sigma-scaled width floor is the only price bound on a "
             "revived ladder when the solve exceeds the clamp ceiling; "
             "disabling it quotes an uncertain estimate tighter than its "
             "own error bar"},
            {"strategy.fair_value_stale_sigma_bps_per_print",
             cfg.strategy.fair_value_stale_sigma_bps_per_print, 5.0,
             "this is the term that demotes a frozen book edge; without "
             "it a stale transitive edge keeps fixed weight in the solve "
             "forever"},
            {"strategy.fair_value_feed_sigma_bps",
             cfg.strategy.fair_value_feed_sigma_bps, 100.0,
             "anchors with sigma <= 0 are discarded by the solver "
             "(Anchor.sigma_bps must be > 0 to be used), so the revived "
             "pair would have no CoinGecko anchor and sit silent forever"},
        };
        for (std::size_t i = 0; i < cfg.pairs.size(); ++i) {
            if (!cfg.pairs[i].revive_market) continue;

            // [REVIVE2 2026-10-22] Batching merges a side's tiers into one
            // wallet offer (post_merged_side), so the per-tier revive size
            // cap would not bound what is actually posted.
            if (cfg.strategy.batch_offers_enabled
                && cfg.strategy.revive_max_offer_size_units > 0.0) {
                throw ConfigError(
                    "pairs[" + std::to_string(i) + "] ("
                    + cfg.pairs[i].name + "): revive_market with "
                    "strategy.revive_max_offer_size_units > 0 cannot be "
                    "combined with strategy.batch_offers_enabled: batching "
                    "merges a side's capped tiers into one larger offer. "
                    "Disable batching, or set the cap to 0.");
            }

            // [REVIVE2 2026-10-22] Pace resizes and replans its pairs'
            // ladders after the revive size cap is applied (Step 7's pace
            // post-pass, Step 8's replan after a take), so the cap would not
            // hold on a pair both manage. Refuse the combination.
            if (cfg.strategy.pace_enabled) {
                if (const auto legs = split_pair_legs(cfg.pairs[i].name)) {
                    for (const std::string& leg : {legs->first, legs->second}) {
                        std::string upper = leg;
                        for (auto& c : upper) {
                            c = static_cast<char>(
                                std::toupper(static_cast<unsigned char>(c)));
                        }
                        for (const std::string& pa : cfg.strategy.pace_assets) {
                            if (canonical_feed_symbol(pa) == leg
                                || pa == upper) {
                                throw ConfigError(
                                    "pairs[" + std::to_string(i) + "] ("
                                    + cfg.pairs[i].name + "): revive_market "
                                    "cannot be set on a pair that pace "
                                    "manages (strategy.pace_assets contains "
                                    + pa + "): pace resizes the ladder after "
                                    "the revive size cap. Remove one of them.");
                            }
                        }
                    }
                }
            }

            for (const auto& k : knobs) {
                if (usable(k.value)) continue;
                throw ConfigError(
                    "pairs[" + std::to_string(i) + "] ("
                    + cfg.pairs[i].name + "): revive_market requires a "
                    "finite " + k.name + " > 0 (got "
                    + std::to_string(k.value) + "): " + k.why
                    + ". Either restore the knob (default "
                    + std::to_string(k.default_value)
                    + ") or remove revive_market from this pair.");
            }

            // Relational checks: the single-knob table cannot see these.
            //
            // The freshness window must COVER the polling cadence, or a
            // perfectly healthy feed oscillates the pair: with a 300s
            // poll and a 120s window, no fetch is even scheduled between
            // 120s and 300s, so every revived ladder clears for ~180s of
            // every successful cycle -- churn, not safety.
            if (!cfg.coingecko.enabled) {
                throw ConfigError(
                    "pairs[" + std::to_string(i) + "] ("
                    + cfg.pairs[i].name + "): revive_market requires "
                    "coingecko.enabled: true -- the revive freshness gate "
                    "is anchored to the CoinGecko feed, and with the feed "
                    "off the pair would sit silent forever.");
            }
            if (cfg.coingecko.coin_ids.empty()) {
                throw ConfigError(
                    "pairs[" + std::to_string(i) + "] ("
                    + cfg.pairs[i].name + "): revive_market requires a "
                    "non-empty coingecko.coin_ids -- every fetch would "
                    "return an empty price map and the pair would sit "
                    "silent forever.");
            }

            // A non-empty list is not enough: the ids must actually cover
            // THIS pair's legs, or update_fair_values() creates no anchor
            // for it and the pair sits silent forever holding prices for
            // coins it does not trade.  Resolved through the same table
            // the engine uses (xop/feed_listings.hpp), so the two cannot
            // drift.  Deliberately conservative: revival demands DIRECT
            // anchors on both legs -- a transitively-anchored solve leans
            // on other pairs' live books, which is exactly what a revived
            // pair does not have.
            {
                const auto legs = split_pair_legs(cfg.pairs[i].name);
                if (!legs) {
                    throw ConfigError(
                        "pairs[" + std::to_string(i) + "] ("
                        + cfg.pairs[i].name + "): revive_market requires "
                        "a \"BASE/QUOTE\" pair name with two distinct "
                        "legs -- the CoinGecko anchors are resolved from "
                        "the name.");
                }
                const auto& listings = feed_listings();
                const std::string leg_names[2] = {legs->first, legs->second};
                for (const auto& leg : leg_names) {
                    const auto it = listings.find(leg);
                    if (it == listings.end()) {
                        // [SYNTH 2026-10-22] An unlisted leg (BYC) is
                        // priced by the engine's synthetic quoting price
                        // (Dexie trade history, the fair-value estimate,
                        // the last known price) instead of CoinGecko.
                        continue;
                    }
                    const std::string feed_id = it->second.id;
                    const auto& ids = cfg.coingecko.coin_ids;
                    if (std::find(ids.begin(), ids.end(), feed_id)
                        == ids.end()) {
                        throw ConfigError(
                            "pairs[" + std::to_string(i) + "] ("
                            + cfg.pairs[i].name + "): revive_market needs "
                            "coingecko.coin_ids to include \"" + feed_id
                            + "\" (the feed for leg \"" + leg + "\"), "
                            "or no anchor is created for this pair and it "
                            "sits silent forever.");
                    }
                }
            }
            if (!cfg.strategy.quote_center_blend_enabled) {
                throw ConfigError(
                    "pairs[" + std::to_string(i) + "] ("
                    + cfg.pairs[i].name + "): revive_market requires "
                    "strategy.quote_center_blend_enabled: true -- the "
                    "revive gate only fires when the external estimate "
                    "informs the ladder, and with the blend off "
                    "quote_has_external_est is permanently false: the "
                    "pair would sit silent forever.");
            }
            const double poll_sec =
                static_cast<double>(cfg.coingecko.polling_interval_ms)
                / 1000.0;
            if (cfg.market_data.cex_freshness_threshold_sec < poll_sec) {
                throw ConfigError(
                    "pairs[" + std::to_string(i) + "] ("
                    + cfg.pairs[i].name + "): revive_market requires "
                    "market_data.cex_freshness_threshold_sec ("
                    + std::to_string(
                          cfg.market_data.cex_freshness_threshold_sec)
                    + "s) >= coingecko.polling_interval_ms ("
                    + std::to_string(poll_sec)
                    + "s) -- a window narrower than the polling cadence "
                      "reads a healthy feed as stale between fetches and "
                      "oscillates the revived ladder between quoting and "
                      "silence. Widen the threshold (2x the interval "
                      "leaves headroom for fetch jitter) or poll faster.");
            }
        }
    }
}

AppConfig load_config(const std::string& path,
                      const std::string& secrets_path)
{
    // Attempt to load the YAML file.  yaml-cpp throws on I/O or parse errors;
    // wrap them in ConfigError for a uniform exception type.
    YAML::Node root;
    try {
        root = YAML::LoadFile(path);
    } catch (const YAML::Exception& e) {
        throw ConfigError("Failed to load configuration from '" + path + "': "
                          + std::string(e.what()));
    }

    if (!root.IsMap()) {
        throw ConfigError("Top-level YAML structure must be a map in '" + path + "'");
    }

    // Layer secrets on top of the base config (deep merge).
    if (!secrets_path.empty()) {
        try {
            YAML::Node secrets = YAML::LoadFile(secrets_path);
            if (secrets.IsMap()) {
                deep_merge(root, secrets);
                spdlog::info("Merged secrets from '{}'", secrets_path);
            }
        } catch (const YAML::Exception& e) {
            throw ConfigError("Failed to load secrets from '" + secrets_path
                              + "': " + std::string(e.what()));
        }
    }

    // Parse each required section.  Individual parsers throw ConfigError on
    // missing or invalid fields.
    AppConfig cfg;
    cfg.chia       = parse_chia(root);
    cfg.dexie      = parse_dexie(root);
    cfg.pairs      = parse_pairs(root);
    cfg.pegged_assets = parse_pegged_assets(root);
    cfg.strategy   = parse_strategy(root);
    cfg.risk       = parse_risk(root);
    cfg.volatility = parse_volatility(root);
    cfg.monitoring = parse_monitoring(root);
    cfg.database   = parse_database(root);
    cfg.depeg      = parse_depeg(root);
    cfg.arbitrage  = parse_arbitrage(root);
    cfg.coingecko  = parse_coingecko(root);
    // [PARANCHOR 2026-08-30] Declaring a non-USD peg is the request for
    // its FX rate; the fetch must carry that currency or usd_par_value()
    // will (correctly) refuse to anchor the asset.
    cfg.coingecko.vs_currencies = rpc::vs_currencies_for(cfg.pegged_assets);
    // An anchor pairing whose quadrature clears the max ceiling can never
    // make a pair usable by itself -- warn per failing pairing, because
    // that configuration reads as "anchored" while behaving as "blind".
    // ([review] the original check tested only worst-par + feed and missed
    // the two-par pairing, which the earlier 150bps default itself failed.)
    {
        const double sig[] = {cfg.strategy.fair_value_feed_sigma_bps,
                              cfg.strategy.fair_value_par_sigma_bps,
                              cfg.strategy.fair_value_par_market_sigma_bps};
        const char* nm[] = {"feed", "par", "par_market"};
        for (int i = 0; i < 3; ++i) {
            for (int j = i; j < 3; ++j) {
                const double combined =
                    std::sqrt(sig[i] * sig[i] + sig[j] * sig[j]);
                if (combined > cfg.strategy.fair_value_max_sigma_bps) {
                    spdlog::warn(
                        "[Config] fair_value {}+{} sigmas combine to "
                        "{:.0f}bps, above the max ceiling {:.0f}bps -- a "
                        "pair anchored only by that combination can never "
                        "be usable",
                        nm[i], nm[j], combined,
                        cfg.strategy.fair_value_max_sigma_bps);
                }
            }
        }
    }
    cfg.tibetswap  = parse_tibetswap(root);
    cfg.fees       = parse_fees(root);
    cfg.inventory_aging = parse_inventory_aging(root);
    cfg.accounting = parse_accounting(root);
    cfg.options_fence = parse_options_fence(root);
    // [review] The GUI anchors a relative warp.jobs_db at the config file's
    // directory (gui/services/warp/service.py _job_db_path); the engine must
    // open the SAME file whatever its working directory, or its
    // stuck-transaction guard protects a database no job is written to.
    {
        const std::filesystem::path base = std::filesystem::path(path).parent_path();
        // [OPTIONS-CAPITAL] The options book's database too: the GUI reads a
        // relative options.database_path beside config.yaml.
        for (std::string* p : {&cfg.accounting.bridge_jobs_db_path,
                               &cfg.accounting.warp_jobs_db_path,
                               &cfg.options_fence.database_path}) {
            if (*p == ":memory:") continue;  // a test's store, not a file
            const std::filesystem::path db(*p);
            if (!db.empty() && db.is_relative() && !base.empty()) {
                *p = (base / db).lexically_normal().string();
            }
        }
    }
    cfg.market_data = parse_market_data(root);

    // [S27 review round 3] Since usd_per_xch() now prefers the external
    // CoinGecko price, a polling interval LONGER than the freshness window
    // makes that anchor stale for part of every cycle by construction: the
    // gate rejects the cached value, valuation silently falls through to the
    // DEX mid, and if the DEX anchor sits higher it can ratchet the equity
    // peak -- so the next successful CoinGecko refresh reads as a drawdown
    // the market never produced. Nothing about that looks like a
    // misconfiguration in the logs, which is why it is called out here.
    // [review] The same "chia" membership test validate_usd_anchor() uses.
    // Without it this warned about "the external XCH anchor" alternating
    // with the DEX for any enabled CoinGecko config -- a Bitcoin-only feed
    // with a long interval got a diagnostic about an XCH anchor that does
    // not exist, which is how operators learn to ignore warnings.
    const auto& cg_ids = cfg.coingecko.coin_ids;
    const bool cg_quotes_chia =
        std::find(cg_ids.begin(), cg_ids.end(), "chia") != cg_ids.end();
    if (cfg.coingecko.enabled && cg_quotes_chia
            && cfg.market_data.cex_freshness_threshold_sec > 0.0) {
        const double poll_s = cfg.coingecko.polling_interval_ms / 1000.0;
        // Strictly greater, not >=. The freshness check accepts
        // age <= threshold, and a fetch is completed and timestamped BEFORE
        // valuation reads it -- so poll_s == threshold never produces a
        // stale cycle during healthy polling. Warning on equality would cry
        // wolf on a perfectly good configuration, and a warning that fires
        // when nothing is wrong is how operators learn to ignore warnings.
        if (poll_s > cfg.market_data.cex_freshness_threshold_sec) {
            spdlog::warn(
                "[Config] coingecko.polling_interval_ms ({:.0f}s) is not "
                "shorter than market_data.cex_freshness_threshold_sec "
                "({:.0f}s), so the external XCH anchor is STALE for part of "
                "every poll cycle and valuation alternates between CoinGecko "
                "and the DEX mid. That can ratchet the equity peak and make "
                "the next refresh look like a drawdown. Set the polling "
                "interval well inside the freshness window.",
                poll_s, cfg.market_data.cex_freshness_threshold_sec);
        }
    }
    cfg.adverse_selection = parse_adverse_selection(root);
    cfg.market_allocator = parse_market_allocator(root);
    cfg.recovery   = parse_recovery(root);
    cfg.buyer      = parse_buyer(root);
    cfg.engine     = parse_engine(root);

    // Every cross-section rule, on the fully parsed config. [LIVECFG] The
    // engine's live reload runs the same function on the config it adopts.
    validate_config_relations(cfg);

    // Emit a redacted summary so operators can verify the loaded parameters
    // without exposing secrets in log files.
    log_config_summary(cfg);

    const auto traded_by_enabled_pair = [&](const std::string& asset_id) {
        return std::any_of(
            cfg.pairs.begin(), cfg.pairs.end(), [&](const auto& pr) {
                return pr.enabled && (pr.base_asset_id == asset_id
                                      || pr.quote_asset_id == asset_id);
            });
    };

    // [WARP-MILLIETH 2026-10-24] Each secondary bridge asset needs an
    // enabled pair for the same reason the bridge asset does (below): one
    // no enabled pair trades gets no ledger opening, so its flows could
    // never book.  Dropped per asset rather than thrown; only an id the
    // file listed is worth a warning, since the default (wmilliETH.b) is
    // dropped on every config that simply does not trade it.  Checked
    // FIRST, so the shared switch below can tell whether any bridge asset
    // remains bookable.
    {
        auto& ids = cfg.accounting.bridge_secondary_asset_ids;
        for (auto it = ids.begin(); it != ids.end();) {
            if (traded_by_enabled_pair(*it)) {
                ++it;
                continue;
            }
            if (cfg.accounting.bridge_secondary_asset_ids_explicit) {
                spdlog::warn(
                    "accounting.bridge_secondary_asset_ids: {}... dropped -- "
                    "no ENABLED pair trades it, so it would have no ledger "
                    "opening and its bridge flows could never book",
                    it->substr(0, 12));
            }
            it = ids.erase(it);
        }
    }

    // [S19 review round 14] Bridge ingestion depends on the bridge asset
    // being tracked: startup builds ledger openings and Step 8 refreshes
    // balances exclusively from ENABLED pairs, so a bridge asset no
    // enabled pair uses would silently never book anything while the
    // feature reports enabled.  Fail loudly instead.
    // [WARP-MILLIETH review] ...unless a secondary bridge asset is still
    // traded: the switch is shared, and turning it off would leave that
    // asset with no booking and no zero opening.  The bridge-asset scan
    // stands down on its own then (its asset never gets an opening).
    if (cfg.accounting.ledger_enabled
        && cfg.accounting.bridge_ingest_enabled
        && !traded_by_enabled_pair(cfg.accounting.bridge_asset_id)) {
        if (cfg.accounting.bridge_secondary_asset_ids.empty()) {
            // Loud auto-disable, not a throw: bridge_ingest_enabled
            // defaults to TRUE, so a hard failure would brick every
            // config that simply does not trade the bridge asset.  The
            // point is that the state is EXPLICIT, not silent.
            cfg.accounting.bridge_ingest_enabled = false;
            spdlog::warn(
                "accounting.bridge_ingest_enabled disabled: no ENABLED "
                "pair uses accounting.bridge_asset_id ({}...) as base or "
                "quote, so the asset would have no ledger opening and no "
                "balance snapshots and bridge flows could never book. "
                "Enable a pair that trades the asset to activate bridge "
                "accounting.",
                cfg.accounting.bridge_asset_id.substr(0, 12));
        } else {
            spdlog::warn(
                "accounting.bridge_asset_id ({}...): no ENABLED pair trades "
                "it, so its bridge flows cannot book; the secondary bridge "
                "assets still do", cfg.accounting.bridge_asset_id.substr(0, 12));
        }
    }

    return cfg;
}

// [STEP6-CAUSE 2026-09-13] See config.hpp.  Deliberately at xop namespace
// scope, after the anonymous namespace has closed.
double effective_q_max(const PairConfig& pair_cfg,
                       const StrategyConfig& strategy_cfg) noexcept
{
    return pair_cfg.q_max_override.value_or(strategy_cfg.q_max);
}

} // namespace xop
