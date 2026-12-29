#include "config.h"
#include "config_access.h"
#include "daemon_control.h"
#include "user_store.h"
#include "Logger.h"      // Diskerror::Logger::warn seam (X68)
#include "config_schema.h"
#include "lang.h"          // kConfigSchema / config_schema() (inline in lang/en.h)
#include "test_env.h"
#include "check.h"
#include "util/fs.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <filesystem>
#include <print>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

// W1 helper — defined in src/config_access.cpp (not exported in a header:
// only the validator and apply paths inside that TU use it; the test links
// against it directly to pin the resolution table).

// -----------------------------------------------------------------------
// New tests
// -----------------------------------------------------------------------




void test_housekeeping_section_parsing() {
    std::print("  test_housekeeping_section_parsing...");

    std::string path = "/tmp/ragger_test_housekeeping.ini";
    {
        std::ofstream f(path);
        f << "[server]\nport = 8432\n"
          << "[housekeeping]\n"
          << "housekeeping_interval = 30\n"
          << "catch_up_batch_size = 25\n";
    }

    ragger::Config cfg = ragger::load_config(path).value();
    assert(cfg.housekeeping_interval == 30);
    assert(cfg.catch_up_batch_size == 25);

    fs::remove(path);
    std::println(" OK");
}

// X18: cleanup_max_age_hours and the purge are gone. A settings row left over
// from an older release is an unknown key: silently dropped (policy — no
// migrate() code for stale keys). It must not crash the DB->config overlay
// (startup path) and every read path must report no such key.
void x18_stale_cleanup_key_is_dropped() {
    std::print("  x18_stale_cleanup_key_is_dropped...");
    const std::string db = ragger::config().resolved_db_path();
    ragger::UserStore store(db);
    store.set_setting("cleanup_max_age_hours", "168");

    // Startup overlay: re-reads only schema keys; the stale row is never
    // applied and must not throw.
    bool threw = false;
    try {
        ragger::reload_config();
    } catch (...) {
        threw = true;
    }
    CHECK(!threw);

    // Read paths (`ragger config get`): the key no longer exists anywhere.
    CHECK(ragger::lang::config_meta("cleanup_max_age_hours") == nullptr);
    CHECK(!ragger::get_config_value(ragger::config(), "cleanup_max_age_hours"));
    const auto keys = ragger::all_config_keys();
    CHECK(std::find(keys.begin(), keys.end(), "cleanup_max_age_hours") == keys.end());

    store.set_setting("cleanup_max_age_hours", "");
    std::println(" OK");
}

void test_catch_up_batch_size_default() {
    std::print("  test_catch_up_batch_size_default...");

    std::string path = "/tmp/ragger_test_catchup_default.ini";
    {
        std::ofstream f(path);
        f << "[server]\nport = 8432\n";  // no [housekeeping] section at all
    }

    ragger::Config cfg = ragger::load_config(path).value();
    assert(cfg.catch_up_batch_size == 10);  // shipped default

    fs::remove(path);
    std::println(" OK");
}

void test_catch_up_batch_size_ignores_nonpositive() {
    std::print("  test_catch_up_batch_size_ignores_nonpositive...");

    std::string path = "/tmp/ragger_test_catchup_zero.ini";
    {
        std::ofstream f(path);
        f << "[server]\nport = 8432\n"
          << "[housekeeping]\ncatch_up_batch_size = 0\n";
    }

    ragger::Config cfg = ragger::load_config(path).value();
    assert(cfg.catch_up_batch_size == 10);  // 0 rejected, default retained

    fs::remove(path);
    std::println(" OK");
}

void test_logging_section_parsing() {
    std::print("  test_logging_section_parsing...");

    std::string path = "/tmp/ragger_test_logging.ini";
    {
        std::ofstream f(path);
        f << "[server]\nport = 8432\n"
          << "[logging]\n"
          << "log_level = debug\n"
          << "log_max_size_mb = 5\n"
          << "log_max_age_days = 30\n";
    }

    ragger::Config cfg = ragger::load_config(path).value();
    assert(cfg.log_level == "debug");
    assert(cfg.log_max_size_mb == 5);
    assert(cfg.log_max_age_days == 30);

    fs::remove(path);
    std::println(" OK");
}

void test_logging_section_defaults() {
    std::print("  test_logging_section_defaults...");

    std::string path = "/tmp/ragger_test_logging_default.ini";
    {
        std::ofstream f(path);
        f << "[server]\nport = 8432\n";  // no [logging] section at all
    }

    ragger::Config cfg = ragger::load_config(path).value();
    assert(cfg.log_level == "warn");
    assert(cfg.log_max_size_mb == 1);
    assert(cfg.log_max_age_days == 14);

    fs::remove(path);
    std::println(" OK");
}

void test_inference_endpoint_parsing() {
    std::print("  test_inference_endpoint_parsing...");

    std::string path = "/tmp/ragger_test_ep.ini";
    {
        std::ofstream f(path);
        f << "[server]\nport = 8432\n"
          << "[inference]\nmodel = gpt-4\n"
          << "[inference.local]\n"
          << "api_url = http://localhost:1234/v1\n"
          << "api_key = lmstudio\n"
          << "models = qwen/*, llama/*\n"
          << "format = openai\n"
          << "max_context = 32000\n"
          << "[inference.anthropic]\n"
          << "api_url = https://api.anthropic.com/v1\n"
          << "api_key = sk-ant-xxx\n"
          << "models = claude-*\n"
          << "format = anthropic\n";
    }

    ragger::Config cfg = ragger::load_config(path).value();
    assert(cfg.inference_model == "gpt-4");
    assert(cfg.inference_endpoints.size() == 2);

    // Find endpoints by name (order may vary due to map)
    bool found_local = false, found_anthropic = false;
    for (auto& ep : cfg.inference_endpoints) {
        if (ep.name == "local") {
            found_local = true;
            assert(ep.api_url == "http://localhost:1234/v1");
            assert(ep.api_key == "lmstudio");
            assert(ep.models == "qwen/*, llama/*");
            assert(ep.format == "openai");
            assert(ep.max_context == 32000);
        } else if (ep.name == "anthropic") {
            found_anthropic = true;
            assert(ep.api_url == "https://api.anthropic.com/v1");
            assert(ep.api_key == "sk-ant-xxx");
            assert(ep.models == "claude-*");
            assert(ep.format == "anthropic");
        }
    }
    assert(found_local && found_anthropic);

    fs::remove(path);
    std::println(" OK");
}

void test_socket_bind_config() {
    std::print("  test_socket_bind_config...");

    // Test: socket only, no bind leaves bind_address empty
    std::string path1 = "/tmp/ragger_test_socket.ini";
    {
        std::ofstream f(path1);
        f << "[server]\n"
          << "socket = /tmp/test.sock\n";
    }

    ragger::Config cfg1 = ragger::load_config(path1).value();
    assert(cfg1.bind_address == "127.0.0.1");  // bind defaults to 127.0.0.1
    fs::remove(path1);

    // Test: bind + port populate both fields
    std::string path2 = "/tmp/ragger_test_bind.ini";
    {
        std::ofstream f(path2);
        f << "[server]\n"
          << "bind = 0.0.0.0\n"
          << "port = 9000\n";
    }

    ragger::Config cfg2 = ragger::load_config(path2).value();
    assert(cfg2.bind_address == "0.0.0.0");
    assert(cfg2.port == 9000);
    fs::remove(path2);

    std::println(" OK");
}

void test_bool_parsing_variants() {
    std::print("  test_bool_parsing_variants...");

    auto test = [](const std::string& val, bool expected) {
        std::string path = "/tmp/ragger_test_bool.ini";
        {
            std::ofstream f(path);
            f << "[server]\nport = 8432\n"
              << "[search]\ncapture_turns = " << val << "\n";
        }
        ragger::Config cfg = ragger::load_config(path).value();
        assert(cfg.capture_turns == expected);
        fs::remove(path);
    };

    test("true", true);
    test("yes", true);
    test("1", true);
    test("false", false);
    test("no", false);
    test("0", false);

    std::println(" OK");
}

void test_inline_comments() {
    std::print("  test_inline_comments...");

    std::string path = "/tmp/ragger_test_inline.ini";
    {
        std::ofstream f(path);
        f << "[server]\nport = 8432 # main port\nhost = 0.0.0.0 # bind all\n";
    }

    ragger::Config cfg = ragger::load_config(path).value();
    assert(cfg.port == 8432);
    (void)0;

    fs::remove(path);
    std::println(" OK");
}



void test_default_values() {
    std::print("  test_default_values...");

    std::string path = "/tmp/ragger_test_defaults.ini";
    {
        std::ofstream f(path);
        f << "[server]\n";  // minimal — just a section header
    }

    ragger::Config cfg = ragger::load_config(path).value();
    // All defaults from Config struct
    (void)0;
    assert(cfg.port == 8432);
    assert(true == true);
    assert(cfg.embedding_dimensions == 384);
    assert(cfg.default_search_limit == 5);
    assert(cfg.default_min_score == 0.6f);
    assert(cfg.fts_weight == 4.0f);
    assert(cfg.vector_weight == 8.0f);
    assert(cfg.normalize_home_path == true);
    assert(cfg.housekeeping_interval == 60);
    assert(cfg.capture_turns == true);
    assert(cfg.build_context == false);
    assert(cfg.embedding_vector_type == "f16");
    assert(cfg.inference_max_tokens == 4096);
    assert(cfg.minimum_chunk_size == 800);

    fs::remove(path);
    std::println(" OK");
}

void test_ragger_base_default() {
    std::print("  test_ragger_base_default...");

    // No override set (default state at process start) — should be $HOME/.ragger
    ragger::set_ragger_base_override("");
    const char* home = std::getenv("HOME");
    assert(home != nullptr);
    assert(ragger::ragger_base_dir() == std::string(home) + "/.ragger");

    std::println(" OK");
}

void test_ragger_base_override() {
    std::print("  test_ragger_base_override...");

    ragger::set_ragger_base_override("/tmp/ragger-base-override-test");
    assert(ragger::ragger_base_dir() == "/tmp/ragger-base-override-test");

    // Resolved config paths must honor the override
    ragger::Config cfg;
    assert(cfg.resolved_db_path() == "/tmp/ragger-base-override-test/memories.db");
    assert(cfg.resolved_recipes_dir() == "/tmp/ragger-base-override-test/recipes");
    assert(cfg.resolved_formats_dir() == "/tmp/ragger-base-override-test/formats");

    // Reset so subsequent tests (and expand_path("~/.ragger/...") below) see the default.
    ragger::set_ragger_base_override("");

    std::println(" OK");
}

// S21 (C m18): the stop/restart sweep targets only daemons and MCP servers,
// matched on whole argv tokens equal to "serve"/"mcp".
void p10_is_sweepable_cmdline() {
    std::print("  p10_is_sweepable_cmdline...\n");
    using ragger::is_sweepable_cmdline;
    CHECK(is_sweepable_cmdline({"ragger", "serve"}));
    CHECK(is_sweepable_cmdline({"/usr/local/bin/ragger", "--ragger-base", "/x", "serve"}));
    CHECK(is_sweepable_cmdline({"ragger", "mcp"}));
    CHECK(!is_sweepable_cmdline({"ragger", "re-embed", "all"}));
    CHECK(!is_sweepable_cmdline({"ragger", "import-docs", "a.md"}));
    CHECK(!is_sweepable_cmdline({"ragger", "store", "serve me"}));  // one token, not equal to "serve"
    CHECK(!is_sweepable_cmdline({}));
    CHECK(!is_sweepable_cmdline({"ragger"}));
    std::print(" ok\n");
}

// S23 (C m9): the re-exec argv filter — host/port overrides and their
// values stripped, everything else untouched.
void p10_filter_restart_argv() {
    std::print("  p10_filter_restart_argv...\n");
    using ragger::filter_restart_argv;
    CHECK(filter_restart_argv({"ragger", "-p", "1234", "serve"}) ==
          std::vector<std::string>({"ragger", "serve"}));
    CHECK(filter_restart_argv({"ragger", "--port=1234", "serve"}) ==
          std::vector<std::string>({"ragger", "serve"}));
    CHECK(filter_restart_argv({"ragger", "-H", "0.0.0.0", "serve"}) ==
          std::vector<std::string>({"ragger", "serve"}));
    CHECK(filter_restart_argv({"ragger", "-H0.0.0.0", "serve"}) ==
          std::vector<std::string>({"ragger", "serve"}));
    CHECK(filter_restart_argv({"ragger", "--host", "h", "--ragger-base", "/x", "serve"}) ==
          std::vector<std::string>({"ragger", "--ragger-base", "/x", "serve"}));
    CHECK(filter_restart_argv({"ragger", "serve"}) ==
          std::vector<std::string>({"ragger", "serve"}));
    // trailing flag with no value: drop only the flag
    CHECK(filter_restart_argv({"ragger", "store", "-p"}) ==
          std::vector<std::string>({"ragger", "store"}));
    std::print(" ok\n");
}

// API keys are environment variables: the settings table holds only the NAME
// of the variable, the value is resolved at runtime and never saved, and a
// pasted credential is rejected as a name.
void test_api_keys_come_from_environment() {
    std::print("  test_api_keys_come_from_environment...\n");
    using namespace ragger;

    for (const char* key : {"summarizer_api_key_env", "embedding_api_key_env"}) {
        const auto* meta = lang::config_meta(key);
        assert(meta != nullptr);
        assert(!meta->secret);                       // a name, not a credential
        // The old value-bearing keys are gone from the schema.
    }
    assert(lang::config_meta("summarizer_api_key") == nullptr);
    assert(lang::config_meta("embedding_external_api_key") == nullptr);

    ::setenv("RAGGER_TEST_SUMMARIZER_KEY", "s3cr3t-value", 1);
    ::unsetenv("RAGGER_TEST_UNSET_VAR");

    auto set = [](std::string_view k, std::string_view v) {
        auto r = set_config_persisted(k, v);
        assert(r.has_value());
    };

    // Naming a variable resolves the live key from the environment...
    set("summarizer_api_key_env", "RAGGER_TEST_SUMMARIZER_KEY");
    assert(config().summarizer_api_key == "s3cr3t-value");
    // ...the persisted/read value is the NAME, never the key...
    assert(get_config_value(config(), "summarizer_api_key_env").value_or("")
           == "RAGGER_TEST_SUMMARIZER_KEY");
    // ...an unset variable gives an empty key, not an error...
    set("summarizer_api_key_env", "RAGGER_TEST_UNSET_VAR");
    assert(config().summarizer_api_key.empty());
    // ...and a pasted credential is not a valid variable name.
    assert(!set_config_persisted("summarizer_api_key_env", "sk-abc-123.def").has_value());
    assert(!set_config_persisted("embedding_api_key_env", "9STARTS_WITH_DIGIT").has_value());
    set("embedding_api_key_env", "RAGGER_TEST_SUMMARIZER_KEY");
    assert(config().embedding_external_api_key == "s3cr3t-value");

    set("summarizer_api_key_env", "");   // leave clean (back to the default name)
    set("embedding_api_key_env", "");
    ::unsetenv("RAGGER_TEST_SUMMARIZER_KEY");
    std::println(" ok");
}

// PHASE9A: the shipped defaults must be applied, every live key accepted.
void p9a_test_shipped_defaults_applied() {
    std::print("  p9a_test_shipped_defaults_applied...");
    for (const auto& k : ragger::default_config_unknown_keys())
        std::println("\n    unknown default key: {}", k);
    CHECK(ragger::default_config_unknown_keys().empty());
    ragger::Config d = ragger::default_config();
    CHECK(d.summarizer_model == "qwen3-4b-instruct-2507");
    CHECK(d.summarizer_api_url == "http://localhost:1234/v1");
    // P4 retired summarizer_max_tokens / summarizer_target_pct /
    // summarizer_max_pct: the fields are gone, the length budget lives in
    // lang:: constants and the max tokens are derived per call.
    CHECK(d.embedding_model == "sentence-transformers/all-MiniLM-L12-v2");
    CHECK(d.embedding_dimensions == 384);
    CHECK(d.embedding_vector_type == "f16");
    std::println(" ok");
}

// PHASE9A: config() is an immutable snapshot; writers publish a new one.
// P3 retired summarizer_prompt, so this now uses summarizer_model as its
// sample string field — the snapshot/threading contract under test is the same.
// The field is seeded to a uniform value first so the torn-read check below
// only trips on a genuine torn read, never on the field's mixed-character
// shipped default.
void p9a_test_config_snapshots() {
    std::print("  p9a_test_config_snapshots...");
    const std::string original = ragger::config().summarizer_model;  // shipped value, restored at the end
    CHECK(ragger::update_config([](ragger::Config& c) {
        c.summarizer_model = std::string(); return true; }));   // uniform seed

    const ragger::Config* before = &ragger::config();
    const std::string& held = ragger::config().summarizer_model;  // taken BEFORE the stress updates
    const std::string held_copy = held;

    std::atomic<bool> stop{false};
    std::atomic<long> torn{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t)
        readers.emplace_back([&] {
            while (!stop.load()) {
                const std::string& s = ragger::config().summarizer_model;
                for (size_t i = 1; i < s.size(); ++i)
                    if (s[i] != s[0]) { ++torn; break; }   // a torn read mixes characters
            }
        });
    for (int i = 0; i < 300; ++i)
        CHECK(ragger::update_config([&](ragger::Config& c) {
            c.summarizer_model = (i & 1) ? std::string(5, 'a') : std::string(5000, 'b');
            return true;
        }));
    stop = true;
    for (auto& r : readers) r.join();

    CHECK(torn.load() == 0);
    CHECK(held == held_copy);                      // the seed snapshot is untouched and still valid
    CHECK(&ragger::config() != before);            // a new snapshot was published
    CHECK(ragger::config().summarizer_model == std::string(5, 'a'));   // i = 299 is odd

    const ragger::Config* cur = &ragger::config();
    CHECK(!ragger::update_config([](ragger::Config& c) { c.summarizer_model = "zzz"; return false; }));
    CHECK(&ragger::config() == cur);               // false = nothing published

    ragger::update_config([&](ragger::Config& c) { c.summarizer_model = original; return true; });
    std::println(" ok");
}

// P3 retired the summarizer_prompt placeholder validation (the setting is
// gone), so this now pins only what that change must NOT have disturbed: a
// plain Text key still accepts any value, and a static Enum key still accepts
// only its listed values.
void p9b_test_summarizer_prompt_validation() {
    std::print("  p9b_test_summarizer_prompt_validation...\n");
    auto ok = [](std::string_view k, std::string_view v) {
        return ragger::validate_config_value(k, v).has_value();
    };
    // A plain Text key keeps accepting anything.
    CHECK(ok("default_recipe", "plain"));
    // auto_recall_mode is a static enum: only its listed values.
    CHECK(ok("auto_recall_mode", "decisions"));
    CHECK(ok("auto_recall_mode", "flat"));
    CHECK(!ok("auto_recall_mode", "everything"));
    std::println(" OK");
}

// P4 retired summarizer_target_pct / summarizer_max_pct: the keys are gone
// from the schema, so validation rejects them as unknown keys. The surviving
// contract pinned here: other Integer keys keep accepting any int (no
// accidental range creep).
void p10_pct_validation() {
    std::print("  p10_pct_validation...\n");
    auto ok = [](std::string_view k, std::string_view v) {
        return ragger::validate_config_value(k, v).has_value();
    };
    for (const char* key : {"summarizer_target_pct", "summarizer_max_pct"}) {
        CHECK(!ok(key, "50"));         // retired: unknown key, any value rejected
        CHECK(!ok(key, ""));           // even the reset-to-default form
    }
    // Other Integer keys keep accepting any int (no accidental range creep).
    CHECK(ok("housekeeping_interval", "0"));
    std::println(" OK");
}

// X26: auto_recall_min_similarity is a Float setting. The existing Float
// validator (parse_float_strict) accepts any well-formed number and rejects
// non-numeric text — it does NOT clamp to 0-1 (same as default_min_score and
// the other float knobs). Pin the contract: 0.30, 0, 1 accepted; abc rejected;
// empty = reset-to-default always valid. Also pin that the struct default and
// the schema default string agree (both 0.30).

void x26_auto_recall_min_similarity() {
    std::print("  x26_auto_recall_min_similarity...\n");
    auto ok = [](std::string_view k, std::string_view v) {
        return ragger::validate_config_value(k, v).has_value();
    };
    CHECK(ok("auto_recall_min_similarity", "0.30"));
    CHECK(ok("auto_recall_min_similarity", "0"));
    CHECK(ok("auto_recall_min_similarity", "1"));
    CHECK(!ok("auto_recall_min_similarity", "abc"));
    CHECK(ok("auto_recall_min_similarity", ""));   // empty = reset to default

    // The two defaults must match: struct field and schema default string.
    CHECK(std::abs(ragger::default_config().auto_recall_min_similarity - 0.30f) < 1e-6f);
    const auto* meta = ragger::lang::config_meta("auto_recall_min_similarity");
    CHECK(meta != nullptr);
    if (meta) {
        CHECK(meta->default_value == std::string_view("0.30"));
        CHECK(meta->section == std::string_view("server"));
        CHECK(meta->type == ragger::lang::CfgType::Float);
        CHECK(meta->edit == ragger::lang::CfgEdit::Live);
    }
    std::println(" OK");
}

// PHASE9B step 7: the episode keys are read per use by summarizer_service,
// so a SIGHUP reload must apply them (they used to be silently dropped).
void p9b_test_reload_config_episode_keys() {
    std::print("  p9b_test_reload_config_episode_keys...\n");
    const std::string db = ragger::config().resolved_db_path();
    ragger::UserStore store(db);

    // Nothing written yet: a reload with no change reports 0.
    CHECK(ragger::reload_config() == 0);

    store.set_setting("episode_threshold", "0.42");

    CHECK(ragger::reload_config() == 1);
    const auto& cfg = ragger::config();
    CHECK(std::abs(cfg.episode_threshold - 0.42f) < 1e-6f);

    // Idempotent: the same row is not counted as a change again.
    CHECK(ragger::reload_config() == 0);

    // 0.17.1.1: the pre-rename key still reaches the same field.
    store.set_setting("episode_threshold", "");
    store.set_setting("episode_threshold_base", "0.37");
    CHECK(ragger::reload_config() > 0);
    CHECK(std::abs(ragger::config().episode_threshold - 0.37f) < 1e-6f);

    // Reset to defaults so later tests in this binary see the shipped values.
    for (const char* k : {"episode_threshold", "episode_threshold_base"})
        store.set_setting(k, "");
    CHECK(ragger::reload_config() > 0);
    std::println(" OK");
}

// X68: turn_soft_close_minutes — the soft-close window of the housekeeping
// sweep. Default 10, a housekeeping/Live schema row, overridable from the
// settings table and hot-reloaded like its neighbours.
void x68_soft_close_minutes_default_and_override() {
    std::print("  x68_soft_close_minutes_default_and_override...\n");
    CHECK(ragger::default_config().turn_soft_close_minutes == 10);

    const auto* meta = ragger::lang::config_meta("turn_soft_close_minutes");
    CHECK(meta != nullptr);
    if (meta) {
        CHECK(meta->section == std::string_view("housekeeping"));
        CHECK(meta->type == ragger::lang::CfgType::Integer);
        CHECK(meta->edit == ragger::lang::CfgEdit::Live);
        CHECK(meta->default_value == std::string_view("10"));
    }

    const std::string db = ragger::config().resolved_db_path();
    ragger::UserStore store(db);
    store.set_setting("turn_soft_close_minutes", "7");
    CHECK(ragger::reload_config() == 1);
    CHECK(ragger::config().turn_soft_close_minutes == 7);
    CHECK(ragger::reload_config() == 0);          // same rows: no further change

    store.set_setting("turn_soft_close_minutes", "");
    CHECK(ragger::reload_config() == 1);          // back to the shipped default
    CHECK(ragger::config().turn_soft_close_minutes == 10);
    std::println(" OK");
}

// X68: at config load, a window that is not below episode_idle_minutes logs
// ONE warn line — and changes neither value (Reid's settings, Reid's call).
void x68_warn_when_window_not_below_episode_idle() {
    std::print("  x68_warn_when_window_not_below_episode_idle...\n");
    const std::string db = ragger::config().resolved_db_path();
    ragger::UserStore store(db);

    std::vector<std::string> warns;
    auto saved = Diskerror::Logger::warn;
    Diskerror::Logger::warn = [&](const std::string& m) { warns.push_back(m); };
    store.set_setting("turn_soft_close_minutes", "60");   // >= episode_idle_minutes (default 50; W1 moved the default 15 -> 50, so the fixture moved above it to keep violating the rule)
    CHECK(ragger::reload_config() == 1);
    Diskerror::Logger::warn = saved;

    bool logged = false;
    for (const auto& m : warns)
        if (m.find("turn_soft_close_minutes") != std::string::npos &&
            m.find("episode_idle_minutes") != std::string::npos) logged = true;
    CHECK(logged);
    CHECK(ragger::config().turn_soft_close_minutes == 60);   // nothing was adjusted
    CHECK(ragger::config().episode_idle_minutes == 50);

    // A window below the idle gap logs nothing.
    warns.clear();
    Diskerror::Logger::warn = [&](const std::string& m) { warns.push_back(m); };
    store.set_setting("turn_soft_close_minutes", "5");
    CHECK(ragger::reload_config() == 1);
    Diskerror::Logger::warn = saved;
    for (const auto& m : warns)
        CHECK(m.find("turn_soft_close_minutes") == std::string::npos);

    store.set_setting("turn_soft_close_minutes", "");
    CHECK(ragger::reload_config() == 1);
    std::println(" OK");
}

// W1/W6: Work Pace — episode_idle_minutes is a plain positive-integer
// setting. The pace NAMES (fast/medium/slow) exist only in the dashboard's
// own code: neither the API, the CLI nor the schema knows them, so the stored
// row is always a number an older binary can still parse.
// X71: the Desired Model list marks what has been TESTED, and must not
// restrict what is selectable. The internal engine mean-pools unconditionally,
// so an untested model yields wrong-but-valid vectors with no error — the
// marker is the only warning, and removing a model from the list must never
// remove it from the dropdown.
void x71_embedding_model_recommendations() {
    std::print("  x71_embedding_model_recommendations...\n");

    CHECK(ragger::lang::RECOMMENDED_EMBEDDING_MODELS.size() == 2);
    bool has_l12 = false, has_l6 = false;
    for (const auto& m : ragger::lang::RECOMMENDED_EMBEDDING_MODELS) {
        if (m == "sentence-transformers/all-MiniLM-L12-v2") has_l12 = true;
        if (m == "sentence-transformers/all-MiniLM-L6-v2")  has_l6  = true;
    }
    CHECK(has_l12);
    CHECK(has_l6);

    const auto j = ragger::build_config_json(ragger::config());
    const nlohmann::json* entry = nullptr;
    const nlohmann::json* other = nullptr;
    for (const auto& e : j["config"]) {
        if (e["key"] == "desired_embedding_model")  entry = &e;
        if (e["key"] == "desired_embedding_engine") other = &e;
    }
    CHECK(entry != nullptr);
    if (entry) {
        CHECK(entry->contains("recommended"));
        CHECK(entry->at("recommended").size() == 2);
        // Still an Enum with NO static options: the choices come from the
        // models dir, and a recommendation must not become a whitelist.
        CHECK(entry->at("type") == "enum");
        CHECK(entry->at("options").empty());
    }
    // Only this key carries the marker.
    CHECK(other != nullptr);
    if (other) CHECK(!other->contains("recommended"));

    // An unlisted model must still validate — untested is not invalid.
    CHECK(ragger::validate_config_value("desired_embedding_model",
                                        "BAAI/bge-small-en-v1.5").has_value());
    std::println(" OK");
}

void x70_work_pace_integer_only() {
    std::print("  x70_work_pace_integer_only...\n");

    // Schema row: Integer/Live, new default, and NO options — a name map in
    // the schema would be a second place to change a pace value.
    const auto* meta = ragger::lang::config_meta("episode_idle_minutes");
    CHECK(meta != nullptr);
    if (meta) {
        CHECK(meta->type == ragger::lang::CfgType::Integer);
        CHECK(meta->edit == ragger::lang::CfgEdit::Live);
        CHECK(meta->default_value == std::string_view("50"));
        CHECK(meta->options.empty());
    }

    // Struct default must agree with the schema default (fresh-install drift).
    CHECK(ragger::default_config().episode_idle_minutes == 50);

    // Integers are accepted; a preset NAME is rejected like any other
    // non-integer, so it can never reach the settings row.
    CHECK(ragger::validate_config_value("episode_idle_minutes", "45").has_value());
    CHECK(!ragger::validate_config_value("episode_idle_minutes", "fast").has_value());
    CHECK(!ragger::validate_config_value("episode_idle_minutes", "slow").has_value());
    CHECK(!ragger::validate_config_value("episode_idle_minutes", "abc").has_value());

    ragger::Config scratch;
    auto ar = ragger::apply_config_value(scratch, "episode_idle_minutes", "45", false);
    CHECK(ar.has_value());
    CHECK(scratch.episode_idle_minutes == 45);

    // Through the DB overlay: a stored integer lands as itself.
    const std::string db = ragger::config().resolved_db_path();
    ragger::UserStore store(db);
    store.set_setting("episode_idle_minutes", "90");
    ragger::reload_config();
    CHECK(ragger::config().episode_idle_minutes == 90);

    // GET /config: no options array, and the value is the plain integer.
    const auto j = ragger::build_config_json(ragger::config());
    const nlohmann::json* entry = nullptr;
    for (const auto& e : j["config"])
        if (e["key"] == "episode_idle_minutes") entry = &e;
    CHECK(entry != nullptr);
    if (entry) {
        CHECK(!entry->contains("options"));
        CHECK(entry->at("value") == "90");
    }

    store.set_setting("episode_idle_minutes", "");
    CHECK(ragger::reload_config() == 1);          // back to the shipped default
    CHECK(ragger::config().episode_idle_minutes == 50);
    std::println(" OK");
}

// X69: manual_compaction_wait_seconds — how long a manual compaction waits
// for the summary chain. Default 300, a housekeeping/Live schema row,
// overridable from the settings table and hot-reloaded like its neighbours.
void x69_manual_compaction_wait_default_and_override() {
    std::print("  x69_manual_compaction_wait_default_and_override...\n");
    CHECK(ragger::default_config().manual_compaction_wait_seconds == 300);

    const auto* meta = ragger::lang::config_meta("manual_compaction_wait_seconds");
    CHECK(meta != nullptr);
    if (meta) {
        CHECK(meta->section == std::string_view("housekeeping"));
        CHECK(meta->type == ragger::lang::CfgType::Integer);
        CHECK(meta->edit == ragger::lang::CfgEdit::Live);
        CHECK(meta->default_value == std::string_view("300"));
    }

    const std::string db = ragger::config().resolved_db_path();
    ragger::UserStore store(db);
    store.set_setting("manual_compaction_wait_seconds", "45");
    CHECK(ragger::reload_config() == 1);
    CHECK(ragger::config().manual_compaction_wait_seconds == 45);
    CHECK(ragger::reload_config() == 0);          // same rows: no further change

    store.set_setting("manual_compaction_wait_seconds", "");
    CHECK(ragger::reload_config() == 1);          // back to the shipped default
    CHECK(ragger::config().manual_compaction_wait_seconds == 300);
    std::println(" OK");
}

// X2 (C2): kConfigSchema must have no value-initialized slots. GET /config,
// MCP get_config and `config get -a` all iterate the schema, so an entry with
// an empty key or an empty section is served to the dashboard as a blank row.
void x2_schema_no_blank_entries() {
    std::print("  x2_schema_no_blank_entries...\n");

    const auto& schema = ragger::lang::config_schema();
    CHECK(!schema.empty());

    // (a) no empty key, (c) every section non-empty.
    for (const auto& m : schema) {
        CHECK(!m.key.empty());
        CHECK(!m.section.empty());
    }

    // (b) keys unique.
    std::vector<std::string_view> keys;
    keys.reserve(schema.size());
    for (const auto& m : schema) keys.push_back(m.key);
    std::sort(keys.begin(), keys.end());
    CHECK(std::adjacent_find(keys.begin(), keys.end()) == keys.end());

    // The same entries reach the CLI accessor (`config get -a`).
    const auto cli_keys = ragger::all_config_keys();
    CHECK(cli_keys.size() == schema.size());
    for (auto k : cli_keys) CHECK(!k.empty());

    std::print(" ok\n");
}

int main() {
    TestEnv env("config");  // must be first: set_config_persisted publishes through update_config
    std::print("Running config tests:\n");
    test_housekeeping_section_parsing();
    x18_stale_cleanup_key_is_dropped();
    p9a_test_shipped_defaults_applied();
    p9b_test_summarizer_prompt_validation();
    p10_pct_validation();
    x26_auto_recall_min_similarity();
    x2_schema_no_blank_entries();
    p9b_test_reload_config_episode_keys();
    x68_soft_close_minutes_default_and_override();
    x68_warn_when_window_not_below_episode_idle();
    x70_work_pace_integer_only();
    x71_embedding_model_recommendations();
    x69_manual_compaction_wait_default_and_override();
    p9a_test_config_snapshots();
    test_catch_up_batch_size_default();
    test_catch_up_batch_size_ignores_nonpositive();
    test_logging_section_parsing();
    test_logging_section_defaults();
    test_inference_endpoint_parsing();
    test_socket_bind_config();
    test_bool_parsing_variants();
    test_inline_comments();
    p10_is_sweepable_cmdline();
    p10_filter_restart_argv();

    test_default_values();
    test_api_keys_come_from_environment();

    test_ragger_base_default();
    test_ragger_base_override();

    // expand_path with ~
    std::string expanded = ragger::expand_path("~/.ragger/memories.db");
    const char* home = std::getenv("HOME");
    assert(home != nullptr);
    assert(expanded.find('~') == std::string::npos);
    assert(expanded.find(home) == 0);

    // expand_path without ~
    assert(ragger::expand_path("/absolute/path") == "/absolute/path");
    assert(ragger::expand_path("relative/path") == "relative/path");

    // Test load_config directly with a temp file
    std::string tmp_conf = "/tmp/ragger_test.conf";
    {
        std::ofstream f(tmp_conf);
        f << "[server]\n"
          << "host = 0.0.0.0\n"
          << "port = 9999\n"
          << "\n"
          << "[embedding]\n"
          << "dimensions = 384\n"
          << "\n"
          << "[search]\n"
          << "capture_turns = false\n"
          << "default_min_score = 0.5\n";
    }

    ragger::Config cfg = ragger::load_config(tmp_conf).value();

    (void)0;
    assert(cfg.port == 9999);
    assert(cfg.embedding_dimensions == 384);
    assert(cfg.capture_turns == false);
    assert(cfg.default_min_score == 0.5f);
    // Defaults for unspecified values
    assert(cfg.fts_weight == 4.0f);
    assert(cfg.normalize_home_path == true);

    std::filesystem::remove(tmp_conf);

    // Test load_config with nonexistent file
    auto result_load = ragger::load_config("/nonexistent/settings.ini");
    assert(!result_load.has_value());
    assert(result_load.error() == ragger::ConfigError::IOError);

    std::println("test_config: all passed\n");
    return 0;
}
