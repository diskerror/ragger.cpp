/**
 * Configuration loader — INI file parser
 */
#include "config.h"
#include <atomic>
#include <memory>
#include <mutex>
#include "Logger.h"
#include "config_access.h"
#include "lang.h"
#include "util/fs.h"

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <algorithm>
#include <pwd.h>
#include <unistd.h>
#include <format>
#include <arpa/inet.h>
#include <cctype>


namespace ragger {
namespace fs = std::filesystem;

// -----------------------------------------------------------------------
// Path helpers
// -----------------------------------------------------------------------
// expand_path() only expands a leading "~" to the real $HOME — for
// user-supplied paths (CLI --db/--config args, the socket_path / bind
// address settings). Ragger's own on-disk footprint (DB, logs,
// models, recipes, formats, socket default, token, stats.db,
// agent-memory-instructions.md) is never built through here — each has a
// dedicated Config::resolved_XX() below, hardcoded relative to
// ragger_base_dir() (see util/fs.h), so pointing --ragger-base at a
// throwaway directory relocates the entire footprint with nothing else to
// configure.
std::string expand_path(const std::string& path) {
    if (path.empty() || path[0] != '~') return path;
    std::string home = home_dir();
    if (home.empty()) return path;
    return home + path.substr(1);
}

std::string Config::resolved_db_path() const {
    return ragger_base_dir() + "/memories.db";
}

std::string Config::resolved_model_dir() const {
    return ragger_base_dir() + "/models/" + embedding_model;
}

std::string Config::resolved_recipes_dir() const {
    return ragger_base_dir() + "/recipes";
}

std::string Config::resolved_formats_dir() const {
    return ragger_base_dir() + "/formats";
}

std::string Config::resolved_token_path() const {
    return ragger_base_dir() + "/token";
}

std::string Config::resolved_stats_db_path() const {
    return ragger_base_dir() + "/stats.db";
}

std::string Config::resolved_agent_instructions_path() const {
    return ragger_base_dir() + "/agent-memory-instructions.md";
}

std::string Config::resolved_log_file_path() const {
    return ragger_base_dir() + "/logs/activity.log";
}

std::string Config::resolved_socket_path() const {
    return ragger_base_dir() + "/ragger.sock";
}

// -----------------------------------------------------------------------
// Default config (embedded) — generated at build time from
// default-settings.txt (single source of truth); see cmake/embed_ini.cmake.
// -----------------------------------------------------------------------
#include "default_config.inc"

// Defined below, after the Config struct's field table.
static std::expected<Config, ConfigError> parse_config(std::istream& file,
                                                       std::vector<std::string>* unknown_out = nullptr);

// Parse an INI file from disk. No production path reads a config file at
// runtime — Ragger's settings live in the DB `settings` table. This remains
// only for the config-parser unit tests, which feed it temp INI files.
std::expected<Config, ConfigError> load_config(const std::string& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        return std::unexpected(ConfigError::IOError);
    }
    return parse_config(file);
}

// The shipped defaults, parsed from the string compiled in from
// default-settings.txt (see cmake/embed_ini.cmake). This is the base layer for
// every run: a user who deletes everything under ~/.ragger still gets a
// working configuration, because the defaults were never on disk to delete.
static Config load_default_config() {
    std::istringstream in{std::string(DEFAULT_CONFIG)};
    auto parsed = parse_config(in);
    // The embedded defaults are generated at build time and parsed by the same
    // code that produced them, so a failure here is a build error, not a
    // runtime condition — fall back to the struct's own initialisers.
    return parsed.has_value() ? *parsed : Config{};
}

// The compiled-in defaults with no settings-table overlay (tests use this so
// they do not depend on whatever init_config() overlaid).
Config default_config() { return load_default_config(); }

// "section.key" for every live key in the embedded defaults that the schema
// tables did not accept. Must be empty; a test enforces it.
std::vector<std::string> default_config_unknown_keys() {
    std::istringstream in{std::string(DEFAULT_CONFIG)};
    std::vector<std::string> unknown;
    parse_config(in, &unknown);
    return unknown;
}

// NOTE: the SERVER_LOCKED key table and clamp_to_ceiling() lived here to
// police a two-layer config — a system config file overlaid by a user one,
// where apply_user_overrides() refused locked keys and clamped the rest to
// system ceilings. There is only one layer now (the settings table), so there
// is no "user config" to police and both are gone. Per-key write permission is
// still enforced, by CfgEdit::Locked in the config schema, which is what the
// dashboard's PUT /config/<key> checks.


/// Validate a bind address: must be a valid IPv4/IPv6 literal, or a
/// hostname made of alnum/hyphen/dot characters. Throws std::runtime_error
/// on anything else — a malformed bind value is a startup error, not a
/// silent fallback, since silently ignoring it could bind somewhere the
/// user didn't intend.
static void validate_bind_address(const std::string& addr) {
    if (addr.empty()) return;  // empty = TCP listener disabled, always fine

    struct in_addr  a4{};
    struct in6_addr a6{};
    if (inet_pton(AF_INET, addr.c_str(), &a4) == 1) return;
    if (inet_pton(AF_INET6, addr.c_str(), &a6) == 1) return;

    // Hostname: alnum, '-', '.' only; must not start/end with '.' or '-'.
    bool looks_like_hostname = !addr.empty() &&
        std::all_of(addr.begin(), addr.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '-' || c == '.';
        }) &&
        addr.front() != '.' && addr.front() != '-' &&
        addr.back()  != '.' && addr.back()  != '-';

    if (!looks_like_hostname) {
        throw std::runtime_error(
            "invalid [server] bind address: \"" + addr +
            "\" (expected an IPv4/IPv6 literal or hostname)");
    }
}

// -----------------------------------------------------------------------
// INI parser
// -----------------------------------------------------------------------
static std::string trim(const std::string& s) {
    auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

static bool parse_bool(const std::string& val) {
    std::string lower = val;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    return lower == "true" || lower == "yes" || lower == "1";
}

// Parse INI text from any stream. Split out from load_config() so the
// compiled-in defaults can be parsed straight from memory — Ragger does not
// write or read a config file on disk; the DB settings table is the store.
static std::expected<Config, ConfigError> parse_config(std::istream& file,
                                                       std::vector<std::string>* unknown_out) {
    Config cfg;
    std::string section;
    std::string line;

    // Temporary storage for inference endpoint sections
    std::map<std::string, Config::InferenceEndpointConfig> endpoint_map;

    // Alias tracking: episode_idle_minutes supersedes the deprecated
    // summary_pause_minutes. If the new key is never set explicitly but the
    // old one is present, fall back to the old value after the parse loop.
    bool episode_idle_set = false;
    bool summary_pause_set = false;

    while (std::getline(file, line)) {
        line = trim(line);

        // Skip empty lines and comments
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        // Section header
        if (line[0] == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }

        // Key = value
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));

        // Strip inline comments (but not inside quoted values)
        if (val[0] != '"' && val[0] != '\'') {
            auto hash = val.find('#');
            if (hash != std::string::npos) {
                val = trim(val.substr(0, hash));
            }
        }

        // Surrounding quotes around a value are stripped so that
        //   socket = ''        (or "")
        // reads as an empty string — same as a missing/commented line.
        auto strip_quotes = [](std::string s) -> std::string {
            if (s.size() >= 2 &&
                ((s.front() == '"'  && s.back() == '"') ||
                 (s.front() == '\'' && s.back() == '\''))) {
                return s.substr(1, s.size() - 2);
            }
            return s;
        };

        // Apply a key through the shared schema tables. A key the tables do not
        // know is dropped silently (that is how the section-local names in
        // default-settings.txt were lost); record it so a test can fail on it.
        auto set_raw = [&](const std::string& schema_key, const std::string& v) {
            if (!set_config_field_raw(cfg, schema_key, v) && unknown_out)
                unknown_out->push_back(section + "." + key);
        };
        // Section-local names ("model") -> schema names ("summarizer_model").
        auto prefixed = [&](const char* prefix) {
            return key.rfind(prefix, 0) == 0 ? key : std::string(prefix) + key;
        };

        // Map to config fields. Most keys are plain schema fields (bool/int/
        // float/string) applied via set_config_field_raw(), which shares the
        // key -> Config-member-pointer tables in config_access.cpp with the
        // CLI/dashboard config path (see config_schema.h). Keys with
        // aliases, legacy back-compat quirks, or bespoke validation
        // (clamping, "ignore non-positive", cross-key fallback) are not
        // representable as a plain field assignment and are handled
        // explicitly below, same as before.
        if (section == "server") {
            if (key == "socket") {
                // Legacy key, back-compat: presence of a non-empty value
                // enables the socket listener (not itself a schema field).
                cfg.socket_enabled = !strip_quotes(val).empty();
            } else if (key == "bind") {
                cfg.bind_address = strip_quotes(val);
            } else if (key == "hostname") {
                cfg.server_name = val;  // alias for server_name
            } else if (key == "tls_cert") {
                cfg.tls_cert = val;     // alias for cert
            } else if (key == "tls_key") {
                cfg.tls_key = val;      // alias for key
            } else {
                set_raw(key, val);
            }
        }
        else if (section == "embedding") {
            set_raw(prefixed("embedding_"), val);
        }
        else if (section == "search") {
            set_raw(key, val);
        }
        else if (section == "inference") {
            // Not schema keys (no CLI/dashboard-editable equivalent yet).
            if      (key == "model")      cfg.inference_model = val;
            else if (key == "api_url")    cfg.inference_api_url = val;
            else if (key == "api_key")    cfg.inference_api_key = val;
            else if (key == "max_tokens") cfg.inference_max_tokens = std::stoi(val);
            else if (key == "default")    cfg.inference_default = val;
        }
        else if (section == "summarizer") {
            if (key == "episode_idle_minutes") {
                int v = std::stoi(val);
                if (v > 0) { cfg.episode_idle_minutes = v; episode_idle_set = true; }
            } else {
                set_raw(prefixed("summarizer_"), val);
            }
        }
        else if (section.substr(0, 10) == "inference.") {
            // Named endpoint section: [inference.local], [inference.anthropic], etc.
            std::string ep_name = section.substr(10);
            auto& ep = endpoint_map[ep_name];
            ep.name = ep_name;

            if      (key == "api_url")     ep.api_url = val;
            else if (key == "api_key")     ep.api_key = val;
            else if (key == "models")      ep.models = val;
            else if (key == "format")      ep.format = val;
            else if (key == "max_context") ep.max_context = std::stoi(val);
            else if (key == "max_tokens") ep.max_tokens = std::stoi(val);
        }
        else if (section == "logging") {
            if (key == "log_max_size_mb") {
                long v = std::stol(val);
                if (v >= 0) cfg.log_max_size_mb = v;
            }
            else if (key == "log_max_age_days") {
                int v = std::stoi(val);
                if (v >= 0) cfg.log_max_age_days = v;
            }
            else set_raw(key, val);  // log_level
        }
        else if (section == "paths") {
            set_raw(key, val);  // normalize_home
        }
        else if (section == "tls" || section == "ssl") {
            // Legacy standalone section — kept silently for back-compat.
            // TLS now lives under [server] (cert=/key=); see above.
            if (key == "tls_cert") cfg.tls_cert = val;
            else if (key == "tls_key") cfg.tls_key = val;
            else set_raw(key, val);  // cert / key
        }
        else if (section == "import") {
            set_raw(key, val);  // minimum_chunk_size
        }
        else if (section == "embed") {
            // Retired in 0.17 with EmbedExecutor (nothing spawned the
            // `ragger embed` pool any more). Old INI files may still carry
            // timeout_ms / retries / max_workers: accepted and ignored.
        }
        else if (section == "housekeeping") {
            if (key == "housekeeping_interval") {
                int v = std::stoi(val);
                cfg.housekeeping_interval = (v == 0) ? 0 : std::max(v, 10);
            }
            else if (key == "summary_pause_minutes") {
                cfg.summary_pause_minutes = std::stoi(val);
                summary_pause_set = true;
            }
            else if (key == "episode_idle_minutes") {
                int v = std::stoi(val);
                if (v > 0) { cfg.episode_idle_minutes = v; episode_idle_set = true; }
            }
            else if (key == "catch_up_batch_size") {
                int v = std::stoi(val);
                if (v > 0) cfg.catch_up_batch_size = v;
            }
            else if (key == "max_turn_failures") {
                int v = std::stoi(val);
                if (v >= 0) cfg.max_turn_failures = v;
            }
            else set_raw(key, val);  // episode_threshold_*, episode_step_minutes
        }
        else if (section == "llama") {
            // [llama] section removed — use external inference providers
            // Silently ignore for backward compatibility with old configs
        }
    }

    // Convert endpoint map to vector
    for (auto& [name, ep] : endpoint_map) {
        cfg.inference_endpoints.push_back(ep);
    }

    // Deprecated-alias fallback: if episode_idle_minutes was never set but the
    // old summary_pause_minutes is present, adopt it. Keep summary_pause_minutes
    // itself in sync with the effective idle gap so any lingering reader agrees.
    if (!episode_idle_set && summary_pause_set && cfg.summary_pause_minutes > 0) {
        cfg.episode_idle_minutes = cfg.summary_pause_minutes;
    } else {
        cfg.summary_pause_minutes = cfg.episode_idle_minutes;
    }

    // Fallback: if neither listener is configured, bring up TCP on loopback
    // so the daemon always has at least one listener.
    if (!cfg.socket_enabled && !cfg.tcp_enabled) {
        cfg.tcp_enabled = true;
        if (cfg.bind_address.empty()) cfg.bind_address = "127.0.0.1";
    }

    // Expand bind_address if it starts with ~ (rare, but historically
    // supported for host-as-path oddities; kept for back-compat).
    if (!cfg.bind_address.empty() && cfg.bind_address[0] == '~') {
        // For bind_address, expand ~ to home but keep the host part
        std::string home = expand_path("~");
        if (home.back() != '/') home += '/';
        cfg.bind_address = home + cfg.bind_address.substr(1);
    }

    // A malformed bind address is a startup error, not a silent fallback.
    validate_bind_address(cfg.bind_address);

    return cfg;
}

// -----------------------------------------------------------------------
// Global singleton
// -----------------------------------------------------------------------
namespace {
// Published snapshots. g_current always points at the newest element of
// g_all. Elements are never erased or modified after publication, so any
// reference handed out by config() stays valid until process exit.
std::mutex                                 g_write_mutex;   // serialises writers
std::vector<std::unique_ptr<const Config>> g_all;
std::atomic<const Config*>                 g_current{nullptr};

// Caller holds g_write_mutex.
void publish_locked(Config&& next) {
    g_all.push_back(std::make_unique<const Config>(std::move(next)));
    g_current.store(g_all.back().get(), std::memory_order_release);
}
} // namespace

const Config& config() {
    const Config* p = g_current.load(std::memory_order_acquire);
    if (!p) {
        throw std::runtime_error(lang::ERR_CONFIG_NOT_INIT);
    }
    return *p;
}

bool update_config(const std::function<bool(Config&)>& fn) {
    std::lock_guard<std::mutex> lock(g_write_mutex);
    const Config* cur = g_current.load(std::memory_order_acquire);
    if (!cur) {
        throw std::runtime_error(lang::ERR_CONFIG_NOT_INIT);
    }
    Config next = *cur;
    if (!fn(next)) return false;
    publish_locked(std::move(next));
    return true;
}

// X68: the soft-close window must sit BELOW the episode idle gap, or episodes
// close over a turn that was never built. One warn line at config load —
// neither value is touched (Reid's settings, Reid's call).
static void warn_soft_close_window(const Config& cfg) {
    if (cfg.turn_soft_close_minutes >= cfg.episode_idle_minutes)
        Diskerror::Logger::warn(std::format(
            "config: turn_soft_close_minutes ({}) is not below episode_idle_minutes ({}); "
            "episodes may close before their turns are built",
            cfg.turn_soft_close_minutes, cfg.episode_idle_minutes));
}

void init_config() {
    std::lock_guard<std::mutex> lock(g_write_mutex);

    // Base layer: the compiled-in defaults, or -- on a repeated call -- the
    // current snapshot, so a second init_config() keeps the first call's
    // overlay exactly as the old function-static did. Ragger used to bootstrap
    // a config file into ~/.ragger and read it back as the base layer, with
    // the DB overlaid on top. That left the file half-live -- stale for every
    // key the dashboard had written a row for, still authoritative for every
    // key it had not -- and it was regenerated from defaults whenever it was
    // deleted, so it silently reappeared as a stale layer. The settings table
    // is now the only store; defaults live in the binary.
    const Config* cur = g_current.load(std::memory_order_acquire);
    Config cfg = cur ? *cur : load_default_config();

    cfg.log_file = cfg.resolved_log_file_path();

    // DB is the source of truth for user config: overlay any rows present in
    // the settings table on top of the defaults. No-op if the DB doesn't exist
    // yet (first run before serve creates it).
    overlay_settings_from_db(cfg, cfg.resolved_db_path());

    warn_soft_close_window(cfg);
    publish_locked(std::move(cfg));
}

int reload_config() {
    if (!g_current.load(std::memory_order_acquire)) return 0;

    // Re-read the defaults and re-overlay the settings table — same two layers
    // init_config() uses, so a SIGHUP reload and a fresh start agree.
    Config fresh = load_default_config();
    fresh.log_file = fresh.resolved_log_file_path();
    overlay_settings_from_db(fresh, fresh.resolved_db_path());
    warn_soft_close_window(fresh);   // X68: one warn line per load, values untouched

    // All edits go to a copy that is published only if something changed
    // (see update_config). `changes` is read after the call.
    int changes = 0;
    update_config([&](Config& cfg) {

    // Keys that require restart (log but don't apply). PHASE9B step 7: log
    // through the Logger, not stderr — for the daemon, stderr is not the
    // activity log, so a SIGHUP reload that found restart-only changes was
    // previously invisible.
    auto warn_restart = [&](const std::string& name, bool changed) {
        if (changed) {
            Diskerror::Logger::warn(std::format(ragger::lang::WARN_CONFIG_RESTART, name));
        }
    };
    warn_restart("port", fresh.port != cfg.port);
    warn_restart("socket_enabled", fresh.socket_enabled != cfg.socket_enabled);
    warn_restart("tcp_enabled", fresh.tcp_enabled != cfg.tcp_enabled);
    warn_restart("bind_address", fresh.bind_address != cfg.bind_address);
    warn_restart("tls_cert", fresh.tls_cert != cfg.tls_cert);
    warn_restart("tls_key", fresh.tls_key != cfg.tls_key);
    warn_restart("embedding_model", fresh.embedding_model != cfg.embedding_model);
    warn_restart("embedding_dimensions", fresh.embedding_dimensions != cfg.embedding_dimensions);
    warn_restart("embedding_vector_type", fresh.embedding_vector_type != cfg.embedding_vector_type);
    warn_restart("embedding_engine", fresh.embedding_engine != cfg.embedding_engine);

    // Hot-reloadable fields
    #define RELOAD(field) do { \
        if (cfg.field != fresh.field) { \
            cfg.field = fresh.field; \
            ++changes; \
        } \
    } while(0)

    // Search
    RELOAD(default_search_limit);
    RELOAD(default_min_score);
    RELOAD(decision_supersede_threshold);
    RELOAD(fts_enabled);
    RELOAD(fts_weight);
    RELOAD(vector_weight);
    RELOAD(fts_w_unigram);
    RELOAD(fts_w_bigram);
    RELOAD(fts_w_metaphone);
    RELOAD(fts_literal_enabled);

    // Inference
    RELOAD(inference_model);
    RELOAD(inference_default);
    RELOAD(inference_api_url);
    RELOAD(inference_api_key);
    RELOAD(inference_max_tokens);
    RELOAD(summarizer_model);
    RELOAD(summarizer_api_url);
    RELOAD(summarizer_api_key_env);
    RELOAD(summarizer_api_key);
    RELOAD(summarizer_max_tokens);
    RELOAD(summarizer_target_pct);
    RELOAD(summarizer_max_pct);
    RELOAD(summarizer_min_words);
    RELOAD(summarizer_prompt);
    RELOAD(summarizer_episode_prompt);
    RELOAD(summarizer_title_prompt);
    RELOAD(summarizer_trigger_prompt);
    // Endpoints: replace entirely if different
    if (cfg.inference_endpoints.size() != fresh.inference_endpoints.size()) {
        cfg.inference_endpoints = fresh.inference_endpoints;
        ++changes;
    } else {
        for (size_t i = 0; i < cfg.inference_endpoints.size(); ++i) {
            auto& a = cfg.inference_endpoints[i];
            auto& b = fresh.inference_endpoints[i];
            if (a.name != b.name || a.api_url != b.api_url || a.api_key != b.api_key ||
                a.models != b.models || a.format != b.format || a.max_context != b.max_context) {
                cfg.inference_endpoints = fresh.inference_endpoints;
                ++changes;
                break;
            }
        }
    }

    // Logging
    // log_level, log_max_size_mb and log_max_age_days are applied once at
    // Logger construction (main.cpp), so reloading them would be cosmetic —
    // they are deliberately absent here, and the schema marks them
    // RestartRequired.

    // Paths
    RELOAD(normalize_home_path);

    // Import
    RELOAD(minimum_chunk_size);

    // Embed (subprocess settings)

    // Housekeeping / retention
    RELOAD(housekeeping_interval);
    RELOAD(summary_pause_minutes);
    RELOAD(episode_idle_minutes);
    RELOAD(turn_soft_close_minutes);
    RELOAD(manual_compaction_wait_seconds);
    RELOAD(catch_up_batch_size);
    RELOAD(max_turn_failures);
    RELOAD(capture_turns);
    RELOAD(build_context);
    RELOAD(override_compaction);
    RELOAD(auto_compact);
    RELOAD(auto_recall);
    RELOAD(auto_recall_mode);
    RELOAD(auto_recall_min_similarity);
    RELOAD(default_recipe);

    // Episode detection (PHASE9B step 7): summarizer_service reads these on
    // every pass, so they take effect on reload like the rest of the section.
    RELOAD(episode_threshold_base);
    RELOAD(episode_threshold_cap);
    RELOAD(episode_threshold_step);
    RELOAD(episode_step_minutes);

    // Sent per response by the HTTP server (read from config() per request).
    RELOAD(server_name);

    // System ceilings

    #undef RELOAD

    return changes > 0;
    });

    return changes;
}

// --- executable path (for spawning `ragger embed`) ---------------------
static std::string g_executable_path;

void set_executable_path(const std::string& argv0) {
    if (argv0.empty()) return;
    // Resolve to an absolute path when possible; realpath handles a relative
    // or PATH-less invocation. Fall back to the raw argv0.
    char buf[4096];
    if (::realpath(argv0.c_str(), buf)) g_executable_path = buf;
    else g_executable_path = argv0;
}

const std::string& executable_path() {
    static const std::string fallback = "ragger";  // resolved via PATH
    return g_executable_path.empty() ? fallback : g_executable_path;
}

// --- full argv (for in-place re-exec / restart) ------------------------
static std::vector<std::string> g_full_argv;

void set_full_argv(int argc, char** argv) {
    g_full_argv.clear();
    for (int i = 0; i < argc; ++i) g_full_argv.emplace_back(argv[i]);
}

const std::vector<std::string>& full_argv() { return g_full_argv; }

} // namespace ragger
