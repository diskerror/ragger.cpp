/**
 * Generic string-keyed Config access — see config_access.h.
 *
 * Maps each schema key to its Config struct field via member pointers,
 * grouped by field type. Keeping the mapping here (one table per C++ type)
 * is the single place that knows "key X lives in field Y"; everything else
 * (CLI, dashboard, DB overlay) goes through the generic get/validate/apply.
 */
#include "config_access.h"
#include "lang.h"          // ragger::lang::config_schema / config_meta
#include "user_store.h"
#include "util/fs.h"

#include <charconv>
#include <format>
#include <cstdlib>
#include <cerrno>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>
#include <filesystem>

namespace ragger {

using lang::CfgType;
using lang::CfgEdit;
using lang::ConfigMeta;

namespace {

// ---- key -> Config member pointer, one map per storage type -------------
// Key names sometimes differ from field names (socket_enable ->
// socket_enabled, bind -> bind_address, default_limit ->
// default_search_limit, cert/key -> tls_cert/tls_key, normalize_home ->
// normalize_home_path); the map is the authority.

const std::unordered_map<std::string_view, bool Config::*>& bool_fields() {
    static const std::unordered_map<std::string_view, bool Config::*> m = {
        {"socket_enable",  &Config::socket_enabled},
        {"tcp_enable",     &Config::tcp_enabled},
        {"capture_turns",  &Config::capture_turns},
        {"build_context",  &Config::build_context},
        {"override_compaction",&Config::override_compaction},
        {"auto_compact",       &Config::auto_compact},
        {"auto_recall",    &Config::auto_recall},
        {"fts_enabled",   &Config::fts_enabled},
        {"bm25_enabled",  &Config::fts_enabled},   // legacy key (pre-0.17 name), same field
        {"fts_literal_enabled", &Config::fts_literal_enabled},
        {"normalize_home", &Config::normalize_home_path},
    };
    return m;
}

const std::unordered_map<std::string_view, int Config::*>& int_fields() {
    static const std::unordered_map<std::string_view, int Config::*> m = {
        {"port",                  &Config::port},
        {"desired_port",          &Config::desired_port},
        {"embedding_dimensions",  &Config::embedding_dimensions},
        {"desired_embedding_dimensions", &Config::desired_embedding_dimensions},
        {"embedding_external_port",     &Config::embedding_external_port},
        {"default_limit",         &Config::default_search_limit},
        {"summarizer_max_tokens", &Config::summarizer_max_tokens},
        {"summarizer_target_pct", &Config::summarizer_target_pct},
        {"summarizer_max_pct",    &Config::summarizer_max_pct},
        {"summarizer_min_words",  &Config::summarizer_min_words},
        {"log_max_age_days",      &Config::log_max_age_days},
        {"housekeeping_interval", &Config::housekeeping_interval},
        {"episode_idle_minutes",  &Config::episode_idle_minutes},
        {"turn_soft_close_minutes", &Config::turn_soft_close_minutes},
        {"manual_compaction_wait_seconds", &Config::manual_compaction_wait_seconds},
        {"catch_up_batch_size",   &Config::catch_up_batch_size},
        {"max_turn_failures",     &Config::max_turn_failures},
        {"minimum_chunk_size",    &Config::minimum_chunk_size},
    };
    return m;
}

const std::unordered_map<std::string_view, float Config::*>& float_fields() {
    static const std::unordered_map<std::string_view, float Config::*> m = {
        {"default_min_score",       &Config::default_min_score},
        {"auto_recall_min_similarity", &Config::auto_recall_min_similarity},
        {"decision_supersede_threshold", &Config::decision_supersede_threshold},
        {"fts_weight",             &Config::fts_weight},
        {"bm25_weight",            &Config::fts_weight},   // legacy key (pre-0.17 name), same field
        {"vector_weight",           &Config::vector_weight},
        {"fts_w_unigram",           &Config::fts_w_unigram},
        {"fts_w_bigram",            &Config::fts_w_bigram},
        {"fts_w_metaphone",         &Config::fts_w_metaphone},
        {"episode_threshold_base",  &Config::episode_threshold_base},
        {"episode_threshold_cap",   &Config::episode_threshold_cap},
        {"episode_threshold_step",  &Config::episode_threshold_step},
        {"episode_step_minutes",    &Config::episode_step_minutes},
    };
    return m;
}

const std::unordered_map<std::string_view, std::string Config::*>& string_fields() {
    static const std::unordered_map<std::string_view, std::string Config::*> m = {
        {"bind",                  &Config::bind_address},
        {"server_name",           &Config::server_name},
        {"cert",                  &Config::tls_cert},
        {"key",                   &Config::tls_key},
        {"embedding_model",       &Config::embedding_model},
        {"embedding_vector_type", &Config::embedding_vector_type},
        {"desired_embedding_model",       &Config::desired_embedding_model},
        {"desired_embedding_vector_type", &Config::desired_embedding_vector_type},
        {"desired_embedding_engine",      &Config::desired_embedding_engine},
        {"embedding_engine",              &Config::embedding_engine},
        {"embedding_external_host",       &Config::embedding_external_host},
        {"embedding_api_key_env",         &Config::embedding_api_key_env},
        {"embedding_external_model",      &Config::embedding_external_model},
        {"summarizer_model",      &Config::summarizer_model},
        {"summarizer_api_url",    &Config::summarizer_api_url},
        {"summarizer_api_key_env", &Config::summarizer_api_key_env},
        {"summarizer_prompt",     &Config::summarizer_prompt},
        {"summarizer_episode_prompt", &Config::summarizer_episode_prompt},
        {"summarizer_title_prompt",   &Config::summarizer_title_prompt},
        {"summarizer_trigger_prompt", &Config::summarizer_trigger_prompt},
        {"log_level",             &Config::log_level},
        {"default_recipe",        &Config::default_recipe},
        {"auto_recall_mode",      &Config::auto_recall_mode},
    };
    return m;
}

// log_max_size_mb is the lone `long` field — handled specially.

std::string fmt_float(float v) {
    // Shortest round-trippable representation, no trailing zeros.
    char buf[32];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec != std::errc{}) return "0";
    return std::string(buf, ptr);
}

bool parse_bool_strict(std::string_view v, bool& out) {
    std::string s(v);
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    if (s == "true" || s == "yes" || s == "1")  { out = true;  return true; }
    if (s == "false"|| s == "no"  || s == "0")  { out = false; return true; }
    return false;
}

bool parse_int_strict(std::string_view v, long& out) {
    auto s = v;
    while (!s.empty() && std::isspace((unsigned char)s.front())) s.remove_prefix(1);
    while (!s.empty() && std::isspace((unsigned char)s.back()))  s.remove_suffix(1);
    if (s.empty()) return false;
    long val{};
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return false;
    out = val;
    return true;
}

bool parse_float_strict(std::string_view v, double& out) {
    auto s = v;
    while (!s.empty() && std::isspace((unsigned char)s.front())) s.remove_prefix(1);
    while (!s.empty() && std::isspace((unsigned char)s.back()))  s.remove_suffix(1);
    if (s.empty()) return false;
    // std::from_chars(double) is unavailable on this macOS SDK; use strtod on
    // a NUL-terminated copy and require the whole token to be consumed.
    std::string str(s);
    char* end = nullptr;
    errno = 0;
    double val = std::strtod(str.c_str(), &end);
    if (end != str.c_str() + str.size() || errno == ERANGE) return false;
    out = val;
    return true;
}

} // namespace

std::optional<std::string> get_config_value(const Config& cfg, std::string_view key) {
    const ConfigMeta* meta = lang::config_meta(key);
    if (!meta) return std::nullopt;

    if (auto it = bool_fields().find(key); it != bool_fields().end())
        return (cfg.*(it->second)) ? "true" : "false";
    if (auto it = int_fields().find(key); it != int_fields().end())
        return std::to_string(cfg.*(it->second));
    if (auto it = float_fields().find(key); it != float_fields().end())
        return fmt_float(cfg.*(it->second));
    if (auto it = string_fields().find(key); it != string_fields().end())
        return cfg.*(it->second);
    if (key == "log_max_size_mb")
        return std::to_string(cfg.log_max_size_mb);

    return std::nullopt;
}

nlohmann::json config_entry_json(const lang::ConfigMeta& m,
                                 const std::string& value) {
    const char* type = "string";
    switch (m.type) {
        case CfgType::Boolean: type = "boolean"; break;
        case CfgType::Integer: type = "integer"; break;
        case CfgType::Float:   type = "float";   break;
        case CfgType::Enum:    type = "enum";    break;
        case CfgType::String:  type = "string";  break;
        case CfgType::Path:    type = "path";    break;
        case CfgType::Text:    type = "text";    break;
    }
    const char* edit = "live";
    switch (m.edit) {
        case CfgEdit::Live:            edit = "live";    break;
        case CfgEdit::RestartRequired: edit = "restart"; break;
        case CfgEdit::RebuildRequired: edit = "rebuild"; break;
        case CfgEdit::Locked:          edit = "locked";  break;
    }
    nlohmann::json j = {
        {"key",     std::string(m.key)},
        {"section", std::string(m.section)},
        {"label",   std::string(m.pretty)},
        {"type",    type},
        {"edit",    edit},
        {"default", std::string(m.default_value)},
        {"help",    std::string(m.help)},
        {"value",   value},
    };
    if (m.secret) {
        // Secret-masking mechanism (kept for any future credential entry):
        // never echo a credential through the read surfaces; a non-empty
        // secret shows as the "<set>" marker (writing "<set>" back is a
        // no-op, so a dashboard that round-trips the mask cannot clobber
        // the real key). Empty stays "". No kConfigSchema entry currently
        // sets secret=true — API keys are env-var NAMES, not values — so
        // today this branch never fires.
        j["secret"] = true;
        if (!value.empty()) j["value"] = "<set>";
    }
    if (m.type == CfgType::Enum) {
        nlohmann::json opts = nlohmann::json::array();
        std::string_view o = m.options;
        size_t pos = 0;
        while (pos <= o.size()) {
            size_t c = o.find(',', pos);
            std::string_view tok = (c == std::string_view::npos)
                ? o.substr(pos) : o.substr(pos, c - pos);
            if (!tok.empty()) opts.push_back(std::string(tok));
            if (c == std::string_view::npos) break;
            pos = c + 1;
        }
        j["options"] = opts;
    }
    if (!m.depends_on.empty()) {
        j["depends_on"] = std::string(m.depends_on);
    }
    return j;
}

nlohmann::json build_config_json(const Config& cfg) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : lang::config_schema()) {
        auto v = get_config_value(cfg, m.key);
        arr.push_back(config_entry_json(m, v.value_or("")));
    }
    return nlohmann::json{{"config", arr}};
}

std::expected<void, ConfigSetError> validate_config_value(std::string_view key,
                                                          std::string_view value) {
    const ConfigMeta* meta = lang::config_meta(key);
    if (!meta) return std::unexpected(ConfigSetError::UnknownKey);
    // Empty = reset to default: always valid.
    if (value.empty()) return {};

    switch (meta->type) {
        case CfgType::Boolean: {
            bool b;
            if (!parse_bool_strict(value, b))
                return std::unexpected(ConfigSetError::InvalidValue);
            return {};
        }
        case CfgType::Integer: {
            long n;
            if (!parse_int_strict(value, n))
                return std::unexpected(ConfigSetError::InvalidValue);
            // S26 (C m12): the two percent knobs are documented 1-100;
            // reject anything else at the door (no max>=target rule — not
            // asked for).
            if ((key == "summarizer_target_pct" || key == "summarizer_max_pct") &&
                (n < 1 || n > 100))
                return std::unexpected(ConfigSetError::InvalidValue);
            return {};
        }
        case CfgType::Float: {
            double d;
            if (!parse_float_strict(value, d))
                return std::unexpected(ConfigSetError::InvalidValue);
            return {};
        }
        case CfgType::Enum: {
            // value must be one of the comma-separated options.
            std::string_view opts = meta->options;
            // Empty options list => choices are populated dynamically at
            // runtime (e.g. desired_embedding_model, sourced from the models
            // dir via GET /models). There is no static set to check against,
            // so accept any non-empty value; the dashboard already constrains
            // the user to real choices client-side.
            if (opts.empty()) return {};
            size_t pos = 0;
            while (pos <= opts.size()) {
                size_t comma = opts.find(',', pos);
                std::string_view tok = (comma == std::string_view::npos)
                    ? opts.substr(pos)
                    : opts.substr(pos, comma - pos);
                if (tok == value) return {};
                if (comma == std::string_view::npos) break;
                pos = comma + 1;
            }
            return std::unexpected(ConfigSetError::InvalidValue);
        }
        case CfgType::String:
            // A credential must never be typed here: these keys name an
            // environment variable. Accept only a valid identifier, so a
            // pasted key (dashes, dots, long mixed text) is rejected.
            if (key == "embedding_api_key_env" || key == "summarizer_api_key_env") {
                const bool ident = !value.empty()
                    && !std::isdigit(static_cast<unsigned char>(value[0]))
                    && std::all_of(value.begin(), value.end(), [](unsigned char c) {
                           return std::isalnum(c) || c == '_'; });
                if (!ident) return std::unexpected(ConfigSetError::InvalidValue);
            }
            return {};
        case CfgType::Path:
        case CfgType::Text:
            // PHASE9B step 3b: the summarizer prompt goes through std::vformat
            // with two size_t arguments at every summary. Reject a value that
            // would throw there (stray brace, out-of-range index, malformed
            // spec) at the door instead of poisoning the summarizer loop.
            if (key == "summarizer_prompt" || key == "summarizer_episode_prompt") {
                std::size_t t = 1, c = 2;   // lvalues: libc++ make_format_args rejects rvalues
                std::string probe(value);
                if (key == "summarizer_episode_prompt") {
                    // {N} is substituted before vformat (see build_episode_prompt).
                    const auto pos = probe.find("{N}");
                    if (pos != std::string::npos) probe.replace(pos, 3, "1");
                }
                try {
                    // Validation only: vformat throws on a bad spec; the
                    // formatted string itself is unused.
                    (void)std::vformat(std::string_view(probe),
                                       std::make_format_args(t, c));
                } catch (const std::format_error&) {
                    return std::unexpected(ConfigSetError::InvalidValue);
                }
            }
            return {};
    }
    return {};
}

std::expected<ConfigSetResult, ConfigSetError> apply_config_value(
    Config& cfg, std::string_view key, std::string_view value,
    bool allow_locked) {

    const ConfigMeta* meta = lang::config_meta(key);
    if (!meta) return std::unexpected(ConfigSetError::UnknownKey);
    if (meta->edit == CfgEdit::Locked && !allow_locked)
        return std::unexpected(ConfigSetError::Locked);

    if (auto v = validate_config_value(key, value); !v.has_value())
        return std::unexpected(v.error());

    // Empty means "reset to schema default" — re-run apply with the default.
    std::string_view eff = value.empty() ? meta->default_value : value;

    if (auto it = bool_fields().find(key); it != bool_fields().end()) {
        bool b; parse_bool_strict(eff, b);
        cfg.*(it->second) = b;
    } else if (auto it = int_fields().find(key); it != int_fields().end()) {
        long n{}; parse_int_strict(eff, n);
        cfg.*(it->second) = static_cast<int>(n);
    } else if (auto it = float_fields().find(key); it != float_fields().end()) {
        double d{}; parse_float_strict(eff, d);
        cfg.*(it->second) = static_cast<float>(d);
    } else if (auto it = string_fields().find(key); it != string_fields().end()) {
        cfg.*(it->second) = std::string(eff);
    } else if (key == "log_max_size_mb") {
        long n{}; parse_int_strict(eff, n);
        cfg.log_max_size_mb = n;
    } else {
        return std::unexpected(ConfigSetError::UnknownKey);
    }

    resolve_api_keys(cfg);   // a changed *_api_key_env name takes effect now

    ConfigSetResult r;
    r.restart_required = (meta->edit == CfgEdit::RestartRequired);
    r.rebuild_required = (meta->edit == CfgEdit::RebuildRequired);
    return r;
}

bool set_config_field_raw(Config& cfg, std::string_view key, const std::string& value) {
    if (auto it = bool_fields().find(key); it != bool_fields().end()) {
        // Permissive: unrecognized strings parse as false, same as the
        // INI loader's historical parse_bool().
        std::string lower = value;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        cfg.*(it->second) = (lower == "true" || lower == "yes" || lower == "1");
        return true;
    }
    if (auto it = int_fields().find(key); it != int_fields().end()) {
        cfg.*(it->second) = std::stoi(value);
        return true;
    }
    if (auto it = float_fields().find(key); it != float_fields().end()) {
        cfg.*(it->second) = std::stof(value);
        return true;
    }
    if (auto it = string_fields().find(key); it != string_fields().end()) {
        cfg.*(it->second) = value;
        return true;
    }
    if (key == "log_max_size_mb") {
        cfg.log_max_size_mb = std::stol(value);
        return true;
    }
    return false;
}

void resolve_api_keys(Config& cfg) {
    auto from_env = [](const std::string& name) -> std::string {
        if (name.empty()) return {};
        const char* v = std::getenv(name.c_str());
        return v ? std::string(v) : std::string();
    };
    cfg.embedding_external_api_key = from_env(cfg.embedding_api_key_env);
    cfg.summarizer_api_key         = from_env(cfg.summarizer_api_key_env);
}

void overlay_settings_from_db(Config& cfg, const std::string& db_path) {
    namespace fs = std::filesystem;
    if (db_path.empty() || !fs::exists(db_path)) return;

    UserStore store(db_path);
    for (const auto& meta : lang::config_schema()) {
        auto v = store.get_setting(std::string(meta.key));
        if (!v.has_value()) continue;        // no row -> keep INI/default
        // Best-effort: ignore invalid rows rather than fail startup.
        // allow_locked: DB rows are the authoritative persisted state, so
        // they must apply even for Locked keys (e.g. `port`). Locked only
        // gates USER writes (CLI/dashboard), not the DB->live overlay.
        (void)apply_config_value(cfg, meta.key, *v, /*allow_locked=*/true);
    }

    // NOTE: no provider is prepended to a bare embedding_model.
    //
    // Ragger-managed ONNX models live at ~/.ragger/models/<provider>/<model>/,
    // and the dashboard only offers paths that exist in that layout, so a
    // valid internal model name always contains '/'. A bare name is a broken
    // value, and assuming "sentence-transformers/" silently resolves it to a
    // real but *different* model — wrong for anything under onnx-community/ or
    // any other provider, and enough to re-embed the corpus against a model
    // nobody chose. Leave it bare: RaggerMemory reports it, the model fails to
    // load, and the server degrades to keyword-only search while still
    // recording conversations.

    // Seed the desired_* embedding identity from current when unset, so the
    // dashboard shows the live values as the starting target rather than
    // blanks. "current" here is the config's embedding_* (which the drift
    // guard keeps in sync with the stored vectors).
    if (cfg.desired_embedding_model.empty())
        cfg.desired_embedding_model = cfg.embedding_model;
    if (cfg.desired_embedding_vector_type.empty())
        cfg.desired_embedding_vector_type = cfg.embedding_vector_type;
    if (cfg.desired_embedding_dimensions == 0)
        cfg.desired_embedding_dimensions = cfg.embedding_dimensions;
    if (cfg.desired_embedding_engine.empty())
        cfg.desired_embedding_engine = cfg.embedding_engine;

    resolve_api_keys(cfg);

    // Seed desired_port from the committed port when unset, so the dashboard
    // shows the live port as the starting target. The startup rectify (see
    // main serve) then adopts any UI change into `port` on the next restart.
    if (cfg.desired_port == 0)
        cfg.desired_port = cfg.port;
}

std::vector<std::string_view> all_config_keys() {
    std::vector<std::string_view> keys;
    for (const auto& meta : lang::config_schema())
        keys.push_back(meta.key);
    return keys;
}

std::expected<ConfigSetResult, ConfigSetError> set_config_persisted(
    std::string_view key, std::string_view value, bool allow_locked) {

    const ConfigMeta* meta = lang::config_meta(key);
    if (!meta) return std::unexpected(ConfigSetError::UnknownKey);
    if (meta->edit == CfgEdit::Locked && !allow_locked)
        return std::unexpected(ConfigSetError::Locked);

    // A secret key written back as the "<set>" mask is a no-op: the read
    // surfaces only ever show "<set>", so a client that echoes the field
    // unchanged must never overwrite the real credential (C §1.7). Shared
    // path — covers both PUT /config/:key and `ragger config set`.
    if (meta->secret && value == "<set>")
        return ConfigSetResult{};

    // Update the live config first (also validates). On failure, nothing is
    // persisted.
    std::expected<ConfigSetResult, ConfigSetError> applied =
        std::unexpected(ConfigSetError::UnknownKey);
    update_config([&](Config& cfg) {
        applied = apply_config_value(cfg, key, value, allow_locked);
        return applied.has_value();   // a rejected value publishes nothing
    });
    if (!applied.has_value()) return std::unexpected(applied.error());

    // Persist to the DB settings table. Empty value stores an empty row,
    // which overlay_settings_from_db() re-interprets as "use default" — so
    // the round-trip stays consistent. Best-effort: if the DB isn't there
    // yet, the live change still stands.
    const std::string db_path = config().resolved_db_path();
    if (std::filesystem::exists(db_path)) {
        UserStore store(db_path);
        store.set_setting(std::string(key), std::string(value));
    }

    return applied;
}

} // namespace ragger
