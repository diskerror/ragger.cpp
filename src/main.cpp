/**
 * ragger — C++ port of Ragger Memory
 *
 * Verb-style CLI: ragger <verb> [options] [args]
 * No verb or 'help' prints usage.
 */
#include "build_info.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <grp.h>
#include <pwd.h>
#include <regex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <signal.h>
#include <sys/file.h>
#include <thread>
#include <iomanip>
#include <curl/curl.h>
#include <print>

#include "ProgramOptions.h"
#include "agent_api.h"
#include "auth.h"
#include "backfill.h"
#include "client.h"
#include "config.h"
#include "config_access.h"
#include "export.h"
#include "import.h"
#include "import_sources.h"
#include "user_commands.h"
#include "inference.h"
#include "lang.h"
#include "Logger.h"
#include "mcp.h"
#include "memory.h"
#include "vector_codec.h"
#include "recipe_cli.h"
#include "sqlite/backend.h"
#include "sqlite/tables.h"
#include "user_store.h"
#include "util/fs.h"
#include "server.h"
#include "embedder.h"
#include "daemon_control.h"
#include "util/time.h"
#include "storage_types.h"
#include "nlohmann_json.hpp"

using namespace ragger::lang;
namespace fs = std::filesystem;

// Import (do_import) moved to src/import.cpp / include/import.h.
// User-command helpers (read_password, provision_user, and the
// useradd/usermod/userdel/add-self/passwd verbs) moved to
// src/user_commands.cpp / include/user_commands.h.


// -----------------------------------------------------------------------
// Main
// -----------------------------------------------------------------------
// (The live-daemon PID lookup moved to ragger::find_live_daemon_pid in
// daemon_control.cpp — S22, the one PID-file scanner.)

// Tell the running daemon (if any) to drop its in-memory search caches:
// the DB file may have just been changed by this process. Silent when no
// daemon is running -- there is nothing stale to refresh. Uses SIGHUP (reload:
// config + caches), which every daemon version already handles.
static void notify_daemon_db_changed() noexcept {
    if (pid_t pid = ragger::find_live_daemon_pid(); pid > 0) kill(pid, SIGHUP);
}

// Runs notify_daemon_db_changed() when the command scope ends, on every
// path (success, error return, exception): a command that MIGHT have
// changed the DB may have done so before it failed.
struct DbChangeNotifier {
    bool armed;
    explicit DbChangeNotifier(const std::string& command) {
        static const char* const kMayWrite[] = {
            "store", "decision", "import-docs", "delete-doc",
            "import-conversations", "import", "re-embed", "reindex", "backfill",
            "backfill-knowledge-model-id", "backup"};
        armed = false;
        for (auto c : kMayWrite) if (command == c) armed = true;
    }
    // PHASE9B step 7: `config set` and `recipe` also change the DB, but only
    // on some paths (`config get`, a no-change picker run). Those branches
    // call arm() when a write actually happens, so a read-only invocation
    // never signals the daemon.
    void arm() { armed = true; }
    ~DbChangeNotifier() { if (armed) notify_daemon_db_changed(); }
};

// PHASE9B step 7: every CLI verb that changes the DB logs what it did. The
// daemon's log is the only record of out-of-band writes; before this only
// `re-embed` logged. Values are never logged — config logs the KEY only, so a
// token or password set from the CLI can't land in the log file.
static void cli_audit(const std::string& verb, const std::string& detail) {
    Diskerror::Logger::info(verb + " started: " + detail);
}
static void cli_audit_done(const std::string& verb, const std::string& detail) {
    Diskerror::Logger::info(verb + " finished: " + detail);
}
static void cli_audit_failed(const std::string& verb, const std::string& detail) {
    Diskerror::Logger::warn(verb + " failed: " + detail);
}

// S11 (C m9): the CLI joins trailing positional args with single spaces in
// four verbs; one helper replaces the hand-rolled loops (byte-identical).
static std::string join_args(const std::vector<std::string>& args, size_t from) {
    std::string out;
    for (size_t i = from; i < args.size(); ++i) {
        if (i > from) out += " ";
        out += args[i];
    }
    return out;
}

// S11 (C m9): `re-embed` and `reindex` both back the DB up before touching
// it, with the same messages; failure warns and proceeds (as before).
// X16 clause 9: both CLI call sites go through this ONE function, so the same
// two settings rows the pre-migration backup writes are recorded here too —
// basename plus local RFC 3339 timestamp with offset. UserStore::set_setting
// throws on a failed write (rule 9), and a failed record lands in the same
// catch as a failed archive: the backup itself already succeeded, so it warns
// rather than aborting the verb.
static void backup_db_or_warn(const std::string& path) {
    std::println("{}", ragger::lang::MSG_DB_BACKING_UP);
    try {
        std::string archive = ragger::archive_db_files(path);
        std::println(ragger::lang::MSG_DB_BACKED_UP, archive);
        ragger::UserStore store(path);
        store.set_setting("backup_file_name", fs::path(archive).filename().string());
        store.set_setting("backup_timestamp", ragger::local_time_string());
    }
    catch (const std::exception &e) {
        Diskerror::Logger::critical(std::format(ragger::lang::WARN_BACKUP_FAILED, e.what()));
    }
}

// For verbs with many early returns: logs `started` on construction and, unless
// done() was called, `failed` on destruction — so every `return 1` and every
// exception leaves a closing line instead of an orphan `started`. The reason
// is in the error the verb logged just before returning.
struct AuditScope {
    std::string verb;
    bool closed = false;
    AuditScope(std::string v, const std::string& detail) : verb(std::move(v)) {
        cli_audit(verb, detail);
    }
    void done(const std::string& detail) { cli_audit_done(verb, detail); closed = true; }
    ~AuditScope() {
        if (closed) return;
        cli_audit_failed(verb, std::uncaught_exceptions() > 0
            ? "aborted by an exception"
            : "exited with an error (see the error logged just before this line)");
    }
    AuditScope(const AuditScope&) = delete;
    AuditScope& operator=(const AuditScope&) = delete;
};

int main(int argc, char **argv) {
    // Record our own path so embedding can be spawned as `ragger embed`.
    if (argc > 0) ragger::set_executable_path(argv[0]);
    // Record full argv so the daemon can re-exec itself in place (restart).
    ragger::set_full_argv(argc, argv);

    Diskerror::ProgramOptions opts(CLI_DESCRIPTION);
    opts.add_options()
            ("help,h", CLI_HELP)
            ("version,V", CLI_VERSION)
            ("host,H", Diskerror::po::value<std::string>(), CLI_HOST)
            ("port,p", Diskerror::po::value<int>(), CLI_PORT)
            ("min-chunk-size", Diskerror::po::value<int>(), CLI_MIN_CHUNK_SIZE)
            ("num,n", Diskerror::po::value<int>(),
                "search: number of results to return (default: 3; "
                "decision list: default 20)")
            ("title", Diskerror::po::value<std::string>()->default_value(""), CLI_TITLE)
            ("year", Diskerror::po::value<int>()->default_value(0), CLI_YEAR)
            ("tags", Diskerror::po::value<std::string>()->default_value(""), CLI_TAGS)
            ("trigger", Diskerror::po::value<std::string>()->default_value(""), CLI_TRIGGER)
            ("status", Diskerror::po::value<std::string>()->default_value(""),
                "decision: status to store (current|provisional|pending) or "
                "filter list by (any stored status)")
            // `import conversations` filters & inputs
            ("format", Diskerror::po::value<std::string>()->default_value(""),
                "Conversation source format: code | web | telegram | openclaw | hermes | gemini_cli")
            ("self", Diskerror::po::value<std::string>()->default_value(""),
                "Telegram format only: your display name, to split user/assistant turns")
            ("include-deleted",
                "import-conversations (openclaw only): include *.jsonl.deleted.* files; default: skip them")
            ("all,a", "import-conversations: treat a directory, or a file with sibling export "
                "files (memories.json, projects/), as one multi-file import unit; "
                "config get: show all settings")
            ("fdate", "import-conversations: use each input file's mtime as the timestamp "
                "for rows with no derivable date (e.g. memories.json)")
            ("date", Diskerror::po::value<std::string>()->default_value(""),
                "import-conversations: explicit timestamp override "
                "([CC]YYMMDD or YYYY-MM-DD) for rows with no derivable date")
            ("since", Diskerror::po::value<std::string>()->default_value(""),
                "Only turns on/after this date (YYYY-MM-DD)")
            ("until", Diskerror::po::value<std::string>()->default_value(""),
                "Only turns before this date (YYYY-MM-DD)")
            ("session", Diskerror::po::value<std::string>()->default_value(""),
                "Restrict to one session id")
            // `import summaries` input
            ("jsonl", Diskerror::po::value<std::string>()->default_value(""),
                "JSONL file ({text, tags?, timestamp?} per line)")
            // admin flags removed — sudo is the admin gate
            ("yes,y", CLI_YES)
            ("json,j", "config get: format output as JSON")
            ("dry-run", "reindex/re-embed/housekeeping/backfill/import-conversations: report what the run would do, write nothing")
            ("to", Diskerror::po::value<std::string>(),
                "backup: explicit target path, no .gz suffix (default: memories-<UTC stamp>.db "
                "beside memories.db; an existing target is refused)")
            ("no-close", "backup: skip closing every open episode before the snapshot")
            ("model", Diskerror::po::value<std::string>(),
                "backfill turn-summary-regenerate: only rows whose turn or summary model has this name")
            ("ids", Diskerror::po::value<std::string>(),
                "backfill turn-summary-regenerate: comma-separated turn_summary_ids to regenerate")
            ("browser,b", "dashboard: open the URL in the default browser")
            ("embeddings,e", CLI_EMBEDDINGS)
            ("output,o", Diskerror::po::value<std::string>(), "Output file");
    opts.add_hidden_options()
            ("command", Diskerror::po::value<std::string>()->default_value("help"), CLI_COMMAND)
            ("args", Diskerror::po::value<std::vector<std::string> >(), CLI_ARGS)
            // Undocumented, testing-only: relocate the entire ~/.ragger base
            // directory (DB, logs, models, recipes, formats,
            // socket, token — everything). No env var equivalent — CLI-only.
            // Must be applied before any config/path resolution happens.
            ("ragger-base", Diskerror::po::value<std::string>()->default_value(""), "Override the ~/.ragger base directory (undocumented, testing only)")
            // --keep-data removed: always keep user data, sudoer can rm manually
            ;
    opts.add_positional("command", 1);
    opts.add_positional("args", -1);

    try {
        opts.run(argc, argv);
    }
    catch (const std::exception &e) {
        std::cerr << std::format(ragger::lang::ERR_CLI, e.what()) << "\n";
        return 1;
    }

    auto command = opts["command"].as<std::string>();

    if (opts.count("help") || command == "help") {
        std::println(ragger::lang::HELP_VERSION_HEADER, RAGGER_VERSION);
        std::cout << ragger::lang::HELP_SCREEN;
        std::cout << opts.to_string() << "\n";
        return 0;
    }

    if (opts.count("version") || command == "version") {
        std::cout << std::format(ragger::lang::VERSION_FORMAT, RAGGER_VERSION, RAGGER_COMMIT, RAGGER_BUILD_DATE) << "\n";
        return 0;
    }

    // Undocumented, testing-only --ragger-base: relocate the entire ~/.ragger
    // base directory before ANY config/path resolution happens (this must run
    // before init_config(), since the DB's own location depends on it).
    if (auto rh = opts["ragger-base"].as<std::string>(); !rh.empty()) {
        ragger::set_ragger_base_override(rh);
    }

    // Load config: compiled-in defaults overlaid with the settings table.
    try {
        ragger::init_config();
    }
    catch (const std::exception &e) {
        std::cerr << std::format(ragger::lang::ERR_CLI, e.what()) << "\n";
        return 1;
    }

    const auto &cfg = ragger::config();

    //  Initialize static logging system.
    Diskerror::Logger log(cfg.log_file, cfg.log_level,
                           cfg.log_max_size_mb, cfg.log_max_age_days);

    // CLI overrides
    std::string host = opts.count("host") ? opts["host"].as<std::string>() : cfg.bind_address;
    const bool port_overridden = opts.count("port") > 0;
    int port = port_overridden ? opts["port"].as<int>() : cfg.port;
    std::string db_path = cfg.resolved_db_path();
    int min_chunk_size = opts.count("min-chunk-size")
                             ? opts["min-chunk-size"].as<int>()
                             : cfg.minimum_chunk_size;

    DbChangeNotifier db_change_notifier(command);

    try {
        if (command == "start" || command == "stop" ||
            command == "restart" || command == "status") {
            return ragger::daemon_control(command);

        }
        else if (command == "serve") {
            const auto &serve_cfg = ragger::config();

            // Create the memory store first so the DB + schema exist. The
            // port rectify below needs it in place.
            std::unique_ptr<ragger::RaggerMemory> mem_ptr;
            mem_ptr = std::make_unique<ragger::RaggerMemory>(db_path);
            auto &memory = *mem_ptr;
            Diskerror::Logger::info(std::format(MSG_LOADED_MEMORIES, memory.count()));

            // Startup port rectify: unless --port was given on the CLI, adopt
            // the dashboard's desired_port into the committed port before
            // binding. This makes ANY restart path (service manager, crash
            // respawn, bare `ragger serve`) pick up a UI port change — not
            // just the dashboard's Restart button. A --port override is
            // transient: it binds the given port but leaves desired_port
            // untouched, so the next plain restart falls back to desired.
            if (!port_overridden && serve_cfg.desired_port != 0 &&
                serve_cfg.desired_port != serve_cfg.port) {
                int adopted = serve_cfg.desired_port;
                Diskerror::Logger::info(std::format(
                    "Startup port rectify: adopting desired_port {} (was {})",
                    adopted, serve_cfg.port));
                auto r = ragger::set_config_persisted("port", std::to_string(adopted),
                                                      /*allow_locked=*/true);
                if (r.has_value()) {
                    port = adopted;  // bind the adopted port this run
                } else {
                    Diskerror::Logger::error(std::format(
                        "Failed to persist rectified port (err={}); binding existing port",
                        static_cast<int>(r.error())));
                }
            }

            // Keep the live config's `port` honest: it must reflect the port
            // actually being bound this run (the CLI override when present, or
            // the rectified/committed value otherwise), NOT persist it. The
            // dashboard's read-only "TCP Port" field reads this, so without
            // this a --port override would show the stale DB value. desired_port
            // is a separate field and is left untouched.
            ragger::update_config([&](ragger::Config& c) { c.port = port; return true; });

            ragger::Server server(memory, host, port);
            if (!server.run()) {
                // S18 (C M6): could not start (port busy). run() logged the
                // critical ERR_PORT_IN_USE; return 1 through normal cleanup
                // so destructors release the open DB connections.
                return 1;
            }
            bool restart = ragger::Server::restart_requested();

            if (restart) {
                // In-place re-exec: rebind listeners with the current config
                // (e.g. a new port). Destroy the server/memory first so the
                // socket + DB handles are released before the new image binds.
                mem_ptr.reset();
                const auto& saved_argv = ragger::full_argv();
                if (!saved_argv.empty()) {
                    // Strip any --host/--port CLI overrides from the replayed
                    // argv so the restarted daemon takes host/port from config
                    // (the DB, which now holds the new port the dashboard set).
                    // Without this, a CLI -p would pin the OLD port on re-exec.
                    // S23: extracted to ragger::filter_restart_argv (also
                    // covers -H and the attached-value forms).
                    std::vector<std::string> filtered =
                        ragger::filter_restart_argv(saved_argv);
                    std::vector<char*> cargv;
                    cargv.reserve(filtered.size() + 1);
                    for (const auto& a : filtered)
                        cargv.push_back(const_cast<char*>(a.c_str()));
                    cargv.push_back(nullptr);
                    Diskerror::Logger::info("Re-executing daemon in place for restart");
                    ::execv(ragger::executable_path().c_str(), cargv.data());
                    // execv only returns on failure.
                    Diskerror::Logger::critical(std::format(
                        "re-exec failed: {} — daemon is stopped", std::strerror(errno)));
                    return 1;
                }
            }

        }
        else if (command == "search") {
            auto args = opts.getParams("args");
            if (args.empty()) {
                Diskerror::Logger::error(CLI_USAGE_SEARCH);
                return 1;
            }
            std::string query = join_args(args, 0);

            std::vector<std::string> colls;

            // CLI default is 3 results (overridable with -n/--num). This is the
            // human-facing default and is intentionally independent of the
            // daemon/MCP `default_search_limit` (which serves the agent API).
            int limit = opts.count("num") ? opts["num"].as<int>() : 3;
            if (limit < 1) limit = 1;

            // Try daemon first (thin client — no model loading). The daemon
            // runs the same agent_search body as this direct path
            // (LR S72, R4).
            auto token = ragger::load_token();
            ragger::RaggerClient client(host, port, token);

            nlohmann::json results;
            if (client.is_available()) {
                const auto response = client.search(query, limit,
                                                    cfg.default_min_score, colls);
                for (const auto& r : response.results)
                    results.push_back({{"id", r.id}, {"score", r.score},
                                       {"text", r.text}, {"metadata", r.metadata}});
            }
            else {
                // Fall back to direct DB access — same shared verb body.
                ragger::RaggerMemory memory(db_path);
                const auto payload = ragger::agent_search(
                    memory, nlohmann::json{{"query", query},
                                           {"limit", limit},
                                           {"min_score", cfg.default_min_score}});
                for (const auto& r : payload["results"])
                    results.push_back({{"id", r["id"]}, {"score", r["score"]},
                                       {"text", r["text"]}, {"metadata", r["metadata"]}});
            }
            std::cout << results.dump(2) << "\n";

        }
        else if (command == "store") {
            auto args = opts.getParams("args");
            if (args.empty()) {
                Diskerror::Logger::error(CLI_USAGE_STORE);
                return 1;
            }
            std::string text = join_args(args, 0);

            // Try daemon first (thin client — no model loading). The daemon
            // runs the same agent_store body as MCP and this direct path
            // (LR S70, R4); metadata stays empty from the CLI.
            auto token = ragger::load_token();
            ragger::RaggerClient client(host, port, token);

            if (client.is_available()) {
                const std::string id = client.store(text, nlohmann::json{});
                std::cout << std::format(ragger::lang::MSG_STORED_WITH_ID, id) << "\n";
            }
            else {
                // Fall back to direct DB access — same shared verb body.
                ragger::RaggerMemory memory(db_path);
                const auto stored = ragger::agent_store(memory, nlohmann::json{{"text", text}}, "cli");
                std::cout << std::format(ragger::lang::MSG_STORED_WITH_ID,
                                         stored["id"].get<std::string>()) << "\n";
            }

        }
        else if (command == "decision") {
            auto args = opts.getParams("args");
            if (args.empty()) {
                Diskerror::Logger::error(ragger::lang::CLI_USAGE_DECISION);
                return 1;
            }
            std::string sub = args[0];
            ragger::RaggerMemory memory(db_path);

            if (sub == "add") {
                if (args.size() < 2) {
                    Diskerror::Logger::error(ragger::lang::CLI_USAGE_DECISION);
                    return 1;
                }
                // X19: a decision must have a trigger, so this goes
                // through the decision verb (the same body as MCP
                // memory_decision / POST /decision). The generic store verb
                // now rejects category=decision, so `--trigger` is required
                // here; --rationale/--scope are verb fields the CLI declares
                // no option for, so they stay unset.
                const std::string trigger = opts["trigger"].as<std::string>();
                if (trigger.empty()) {
                    Diskerror::Logger::error(ragger::lang::CLI_USAGE_DECISION);
                    return 1;
                }
                std::string text = join_args(args, 1);
                std::string status = opts["status"].as<std::string>();
                if (status.empty()) status = "current";
                std::string tags = opts["tags"].as<std::string>();
                nlohmann::json dargs{{"text", text},
                                     {"trigger", trigger},
                                     {"status", status}};
                if (!tags.empty()) dargs["tags"] = tags;
                try {
                    const auto stored = ragger::agent_memory_decision(memory, dargs);
                    std::println("Stored decision {} (status: {}).",
                                 stored["id"].is_string() ? stored["id"].get<std::string>()
                                                          : stored["id"].dump(),
                                 status);
                } catch (const std::invalid_argument& e) {
                    Diskerror::Logger::error(e.what());
                    return 1;
                }
                return 0;
            }
            if (sub == "list") {
                std::string status = opts["status"].as<std::string>();
                if (status.empty()) status = "current";
                int limit = opts.count("num") ? opts["num"].as<int>() : 20;
                if (limit < 1) limit = 1;
                auto items = memory.decisions_by_status(status, limit);
                if (items.empty()) {
                    std::println("No decisions with status \"{}\".", status);
                    return 0;
                }
                for (auto& text : items) {
                    std::println("- {}", text);
                }
                return 0;
            }
            if (sub == "set-status") {
                if (args.size() < 3) {
                    Diskerror::Logger::error(ragger::lang::CLI_USAGE_DECISION);
                    return 1;
                }
                int decision_id = 0;
                try { decision_id = std::stoi(args[1]); } catch (...) {
                    Diskerror::Logger::error("decision set-status: <decision_id> must be a number");
                    return 1;
                }
                const std::string status = args[2];
                // LR S60: one write path — agent_update on knowledge:<id>.
                // The verb is decision-scoped while agent_update accepts any
                // knowledge row, so confirm the kind first (same "no
                // decision" message as before).
                const std::string handle = "knowledge:" + std::to_string(decision_id);
                ragger::AgentGetQuery probe;
                probe.ids = {handle};
                const auto found = memory.agent_get(probe);
                const auto items = found.value("items", nlohmann::json::array());
                if (items.empty() || items[0].contains("error") ||
                    items[0].value("kind", "") != "decision") {
                    Diskerror::Logger::error(
                        "decision set-status: no decision with id " + args[1]);
                    return 1;
                }
                ragger::UpdateRequest req;
                req.id = handle;
                req.status = status;
                try {
                    memory.agent_update(req);
                } catch (const std::invalid_argument& e) {
                    Diskerror::Logger::error(e.what());
                    return 1;
                }
                std::println("Decision {} set to status \"{}\".", decision_id, status);
                return 0;
            }
            Diskerror::Logger::error(ragger::lang::CLI_USAGE_DECISION);
            return 1;
        }
        else if (command == "count") {

            // Try daemon first (thin client — no model loading)
            auto token = ragger::load_token();
            ragger::RaggerClient client(host, port, token);
            int count;

            if (client.is_available()) {
                count = client.count();
            }
            else {
                // Fall back to direct DB access
                ragger::RaggerMemory memory(db_path);
                count = memory.count();
            }
            std::cout << count << "\n";

        }
        else if (command == "config") {
            // DB-backed config get/set. Reads/writes the settings table via the
            // live (already DB-overlaid) config. No daemon required.
            //
            //   ragger config                      -> help
            //   ragger config get -a [-j]          -> all values
            //   ragger config get <name> [-j]      -> one value
            //   ragger config set <name> <value>   -> validate + persist
            auto args = opts.getParams("args");
            const bool as_json = opts.count("json") > 0;

            auto print_help = []() {
                std::cout <<
                    "Usage:\n"
                    "  ragger config get -a [-j]         Show all settings (‑j = JSON)\n"
                    "  ragger config get <name> [-j]     Show one setting\n"
                    "  ragger config set <name> <value>  Change a setting (blank value = default)\n"
                    "\n"
                    "Settings:\n";
                std::string cur_section;
                for (const auto& m : ragger::lang::config_schema()) {
                    if (m.section != cur_section) {
                        cur_section = std::string(m.section);
                        std::cout << "\n  [" << cur_section << "]\n";
                    }
                    std::cout << std::format("    {:<24} {}\n",
                                             std::string(m.key), std::string(m.help));
                }
            };

            if (args.empty()) {                       // bare `config` -> help
                print_help();
                return 0;
            }

            const std::string sub = args[0];

            if (sub == "get") {
                const auto& cfg = ragger::config();
                // `-a` OR no name -> all. A name -> that one.
                std::string name;
                for (size_t i = 1; i < args.size(); ++i) {
                    if (args[i] == "-a" || args[i] == "--all") continue;
                    if (args[i] == "-j" || args[i] == "--json") continue;
                    name = args[i];
                    break;
                }
                const bool want_all =
                    name.empty() || opts.count("all") > 0 ||
                    std::find(args.begin(), args.end(), "-a") != args.end() ||
                    std::find(args.begin(), args.end(), "--all") != args.end();
                const bool json_out = as_json ||
                    std::find(args.begin(), args.end(), "-j") != args.end();

                if (!want_all && !name.empty()) {
                    auto v = ragger::get_config_value(cfg, name);
                    if (!v) {
                        std::cerr << "Unknown config key: " << name << "\n";
                        return 1;
                    }
                    if (json_out)
                        std::cout << nlohmann::json{{name, *v}}.dump(2) << "\n";
                    else
                        std::cout << *v << "\n";
                    return 0;
                }

                // All keys.
                if (json_out) {
                    nlohmann::json out = nlohmann::json::object();
                    for (auto key : ragger::all_config_keys()) {
                        auto v = ragger::get_config_value(cfg, key);
                        if (v) out[std::string(key)] = *v;
                    }
                    std::cout << out.dump(2) << "\n";
                } else {
                    for (auto key : ragger::all_config_keys()) {
                        auto v = ragger::get_config_value(cfg, key);
                        if (v) std::cout << std::format("{:<24} = {}\n",
                                                        std::string(key), *v);
                    }
                }
                return 0;
            }
            else if (sub == "set") {
                if (args.size() < 2) {
                    std::cerr << "Usage: ragger config set <name> <value>\n";
                    return 1;
                }
                const std::string name = args[1];
                // Value may be empty (reset to default) or contain spaces.
                std::string value = join_args(args, 2);
                // PHASE9B step 7: arm BEFORE the write — a crash part-way
                // still refreshes the daemon. Log the KEY only, never the
                // value: tokens and passwords are settable here.
                cli_audit("config set", name);
                db_change_notifier.arm();
                auto r = ragger::set_config_persisted(name, value);
                if (!r) {
                    cli_audit_failed("config set", name);
                    switch (r.error()) {
                        case ragger::ConfigSetError::UnknownKey:
                            std::cerr << "Unknown config key: " << name << "\n"; break;
                        case ragger::ConfigSetError::Locked:
                            std::cerr << "Config key is locked (not user-writable): "
                                      << name << "\n"; break;
                        case ragger::ConfigSetError::InvalidValue:
                            std::cerr << "Invalid value for " << name << ": \""
                                      << value << "\"\n"; break;
                    }
                    return 1;
                }
                auto v = ragger::get_config_value(ragger::config(), name);
                std::cout << name << " = " << (v ? *v : value) << "\n";
                cli_audit_done("config set",
                               name + (r->restart_required ? " (restart required)" : ""));
                if (r->restart_required)
                    std::cout << "(change saved — restart the daemon to apply)\n";
                if (r->rebuild_required)
                    std::cout << "(change saved — run 'ragger re-embed' to apply)\n";
                return 0;
            }
            else {
                print_help();
                return (sub == "help" || sub == "-h" || sub == "--help") ? 0 : 1;
            }
        }
        else if (command == "dashboard") {
            // Print the dashboard URL (same port as normal access) with the
            // access token as a query string. -b/--browser also opens it in
            // the default browser. Access is gated by the token; only a user
            // with RW access to ~/.ragger can read the token file, so holding
            // it proves authorization.
            const auto& cfg = ragger::config();

            // Scheme: HTTPS iff both TLS cert and key are configured.
            const bool tls = !cfg.tls_cert.empty() && !cfg.tls_key.empty();
            const std::string scheme = tls ? "https" : "http";

            // Host: prefer an explicit bind address; fall back to localhost.
            std::string url_host = cfg.bind_address.empty() ? "127.0.0.1"
                                                            : cfg.bind_address;
            if (url_host == "0.0.0.0" || url_host == "::") url_host = "127.0.0.1";

            const std::string token = ragger::ensure_token();

            std::string url = std::format("{}://{}:{}/dashboard",
                                          scheme, url_host, cfg.port);
            if (!token.empty()) url += "?token=" + token;

            std::cout << url << "\n";

            const bool open_browser = opts.count("browser") > 0;
            if (open_browser) {
#if defined(__APPLE__)
                std::string cmd = "open '" + url + "'";
#else
                std::string cmd = "xdg-open '" + url + "' >/dev/null 2>&1 &";
#endif
                if (std::system(cmd.c_str()) != 0)
                    std::cerr << "Could not launch a browser; open the URL above manually.\n";
            }
            return 0;
        }
        else if (command == "import-docs") {
            auto args = opts.getParams("args");
            if (args.empty()) {
                Diskerror::Logger::error(ragger::lang::CLI_USAGE_IMPORT);
                return 1;
            }
            // Markdown/text (and now JSON, auto-extracted to prose) →
            // documents. This is the old bare `ragger import <file>` path,
            // given its own verb name so it's no longer an implicit
            // fallthrough default.
            std::string imp_title = opts["title"].as<std::string>();
            int         imp_year  = opts["year"].as<int>();
            std::string imp_tags  = opts["tags"].as<std::string>();
            cli_audit("import-docs", std::format("{} file(s)", args.size()));
            ragger::RaggerMemory memory(db_path);
            int n_imported = 0, n_refused = 0;
            try {
                for (auto &filepath: args) {
                    if (do_import(memory, filepath, min_chunk_size,
                                  imp_title, imp_year, imp_tags))
                        ++n_imported;
                    else
                        ++n_refused;
                }
            } catch (const std::exception& e) {
                cli_audit_failed("import-docs",
                                 std::format("{} imported, {} refused before the failure: {}",
                                             n_imported, n_refused, e.what()));
                throw;
            }
            cli_audit_done("import-docs",
                           std::format("{} imported, {} refused (already imported)",
                                       n_imported, n_refused));
        }
        else if (command == "list-docs") {
            ragger::RaggerMemory memory(db_path);
            auto docs = memory.list_document_sources();
            if (docs.empty()) {
                std::println("No documents imported.");
            } else {
                std::println("{:>5}  {:>6}  {:>4}  {}", "id", "chunks", "year", "title  <path>");
                for (const auto& d : docs) {
                    std::println("{:>5}  {:>6}  {:>4}  {}  <{}>",
                        d["id"].get<long long>(), d["chunks"].get<long long>(),
                        d["year"].is_null() ? std::string("-") : std::to_string(d["year"].get<int>()),
                        d["title"].is_null() ? std::string("(untitled)") : d["title"].get<std::string>(),
                        d["path"].is_null() ? std::string("") : d["path"].get<std::string>());
                }
            }
        }
        else if (command == "delete-doc") {
            auto args = opts.getParams("args");
            // Exactly one argument, and it must be all digits: the document's
            // primary key (document_source_id) as shown by `ragger list-docs`.
            int id = 0;
            if (args.size() == 1 && !args[0].empty() && args[0].size() <= 9 &&
                std::all_of(args[0].begin(), args[0].end(),
                            [](unsigned char c) { return std::isdigit(c); }))
                id = std::stoi(args[0]);
            if (id <= 0) {
                Diskerror::Logger::error(ragger::lang::CLI_USAGE_DELETE_DOC);
                return 1;
            }
            ragger::RaggerMemory memory(db_path);
            cli_audit("delete-doc", "id " + args[0]);
            try {
                auto info = memory.delete_document_source(id);
                std::println("Deleted document {} ({}): {} chunk(s) removed.",
                    id,
                    info["title"].is_null() ? std::string("(untitled)") : info["title"].get<std::string>(),
                    info["chunks"].get<long long>());
                cli_audit_done("delete-doc",
                               std::format("{} chunk(s) removed", info["chunks"].get<long long>()));
            } catch (const std::invalid_argument& e) {
                Diskerror::Logger::error(e.what());
                cli_audit_failed("delete-doc", e.what());
                return 1;
            }
        }
        else if (command == "import-conversations") {
            auto args = opts.getParams("args");
            if (args.empty()) {
                // X72: `--format=<openclaw|hermes|gemini_cli>` with no
                // positional arg imports that source's default location.
                // No --format AND no path is an error; we never auto-scan
                // every default path at once (that would touch three live
                // installs per invocation and surprise the user).
                const std::string fmt_arg = opts["format"].as<std::string>();
                const std::string def = ragger::default_import_path(fmt_arg);
                if (!def.empty()) {
                    args.push_back(def);
                } else if (fmt_arg.empty()) {
                    Diskerror::Logger::error(
                        "import-conversations: pass a path, or a format with "
                        "--format=<openclaw|hermes|gemini_cli>");
                    return 1;
                } else {
                    Diskerror::Logger::error(ragger::lang::CLI_USAGE_IMPORT_CONVERSATIONS);
                    return 1;
                }
            }
            AuditScope audit("import-conversations", args[0]);

            // ISO-8601 (or already-db) timestamp → "YYYY-MM-DD HH:MM:SS".
            auto to_db_ts = [](std::string s) -> std::string {
                if (s.empty()) return s;
                for (auto& c : s) if (c == 'T') c = ' ';
                auto cut = s.find_first_of(".Z+");
                if (cut != std::string::npos) s.erase(cut);
                if (s.size() == 10) s += " 00:00:00";
                return s;
            };

            // `summaries` sub-verb unchanged, just reachable from the new
            // top-level name (hand-authored notes, stored as knowledge
            // kind='note').
            if (args[0] == "summaries") {
                std::vector<ragger::SummaryImport> items;
                const std::string jsonl = opts["jsonl"].as<std::string>();
                if (!jsonl.empty()) {
                    items = ragger::load_summary_jsonl(ragger::expand_path(jsonl));
                } else if (args.size() >= 2) {
                    std::vector<std::string> files(args.begin() + 1, args.end());
                    for (auto& p : files) p = ragger::expand_path(p);
                    items = ragger::load_summary_files(files);
                } else {
                    Diskerror::Logger::error(
                        "import-conversations summaries: provide files or --jsonl=FILE");
                    return 1;
                }
                if (items.empty()) {
                    std::println("Nothing to import.");
                    audit.done( "summaries: nothing to import");
                    return 0;
                }
                ragger::RaggerMemory memory(db_path);
                int n = 0, n_skip = 0;
                for (const auto& s : items) {
                    std::string ts = to_db_ts(s.timestamp);
                    if (!ts.empty() && memory.note_exists_exact(s.text, ts)) {
                        ++n_skip;
                        continue;
                    }
                    memory.store_note(s.text, s.tags, ts);
                    ++n;
                }
                std::println("Imported {} notes ({} duplicates skipped).", n, n_skip);
                audit.done(
                               std::format("summaries: {} notes imported, {} duplicates skipped",
                                           n, n_skip));
                return 0;
            }

            std::string raw_src = ragger::expand_path(args[0]);
            bool all_flag = opts.count("all") > 0;
            bool is_dir = fs::is_directory(raw_src);

            // X72: the multi-source formats (openclaw / hermes / gemini_cli)
            // have their own path handling — a folder of session JSONL, a
            // SQLite db, a ~/.gemini/tmp tree — and never use the
            // conversations.json / flat-Markdown sibling logic below.
            std::string fmt = opts["format"].as<std::string>();
            const bool new_fmt =
                (fmt == "openclaw" || fmt == "hermes" || fmt == "gemini_cli");

            // Flat Markdown memory files (OpenClaw/nanobot/zeroclaw-style
            // daily logs and MEMORY.md snapshots) — plain `#` headings,
            // no JSON wrapper, dated by filename prefix or file mtime.
            // Handled as its own path, entirely separate from the
            // Claude/Telegram JSON formats below: a single .md file needs
            // no --all (nothing to pull in alongside it), while a
            // directory of them does, same as any other multi-file
            // import.
            bool looks_like_flat_md_dir =
                is_dir && !new_fmt && !fs::exists(raw_src + "/conversations.json");
            if (looks_like_flat_md_dir) {
                bool has_md = false;
                for (auto& e : fs::directory_iterator(raw_src)) {
                    if (e.is_regular_file() && e.path().extension() == ".md") { has_md = true; break; }
                }
                if (has_md && !all_flag) {
                    Diskerror::Logger::error(
                        "import-conversations: " + raw_src + " is a directory of Markdown "
                        "memory files — pass --all to import them all as one unit");
                    return 1;
                }
                if (has_md) {
                    ragger::RaggerMemory memory(db_path);
                    int n_dec = 0, n_dec_skip = 0, n_sum = 0, n_sum_skip = 0, n_files = 0;
                    for (auto& e : fs::directory_iterator(raw_src)) {
                        if (!e.is_regular_file() || e.path().extension() != ".md") continue;
                        auto chunks = ragger::parse_flat_markdown_memory(e.path().string());
                        if (chunks.empty()) continue;
                        ++n_files;
                        for (auto& c : chunks) {
                            std::string ts = to_db_ts(c.date);
                            if (c.is_decision_like) {
                                if (memory.decision_exists_exact(c.text, ts)) { ++n_dec_skip; continue; }
                                memory.store_decision(c.text, "current", "flat-memory-import", ts);
                                ++n_dec;
                            } else {
                                if (memory.note_exists_exact(c.text, ts)) { ++n_sum_skip; continue; }
                                memory.store_note(c.text, "flat-memory-import", ts);
                                ++n_sum;
                            }
                        }
                    }
                    std::println(
                        "Imported {} Markdown memory files: {} notes ({} duplicates "
                        "skipped), {} decisions ({} duplicates skipped).",
                        n_files, n_sum, n_sum_skip, n_dec, n_dec_skip);
                    audit.done(
                                   std::format("flat-md dir: {} files, {} notes, {} decisions "
                                               "imported ({} + {} duplicates skipped)",
                                               n_files, n_sum, n_dec, n_sum_skip, n_dec_skip));
                    return 0;
                }
                // Directory has neither conversations.json nor any .md
                // files — fall through to the conversations.json-required
                // error path below, which gives the right message for an
                // unrecognized directory.
            }
            if (!is_dir && fs::path(raw_src).extension() == ".md") {
                auto chunks = ragger::parse_flat_markdown_memory(raw_src);
                if (chunks.empty()) {
                    std::println("Nothing to import (empty file or recognized as agent scaffolding).");
                    audit.done( "flat-md: no importable chunks");
                    return 0;
                }
                ragger::RaggerMemory memory(db_path);
                int n_dec = 0, n_dec_skip = 0, n_sum = 0, n_sum_skip = 0;
                for (auto& c : chunks) {
                    std::string ts = to_db_ts(c.date);
                    if (c.is_decision_like) {
                        if (memory.decision_exists_exact(c.text, ts)) { ++n_dec_skip; continue; }
                        memory.store_decision(c.text, "current", "flat-memory-import", ts);
                        ++n_dec;
                    } else {
                        if (memory.note_exists_exact(c.text, ts)) { ++n_sum_skip; continue; }
                        memory.store_note(c.text, "flat-memory-import", ts);
                        ++n_sum;
                    }
                }
                std::println(
                    "Imported {} notes ({} duplicates skipped), "
                    "{} decisions ({} duplicates skipped).",
                    n_sum, n_sum_skip, n_dec, n_dec_skip);
                audit.done(
                               std::format("flat-md: {} notes, {} decisions imported "
                                           "({} + {} duplicates skipped)",
                                           n_sum, n_dec, n_sum_skip, n_dec_skip));
                return 0;
            }

            // Special case: the input file itself IS memories.json (not
            // conversations.json with a memories.json sibling). This is a
            // standalone import of just that one file — no siblings to
            // pull in, no "point at conversations.json instead" detour.
            // Handle it here and return, before the sibling-detection
            // logic below (which is about conversations.json's siblings,
            // not about being handed memories.json directly).
            if (!is_dir && fs::path(raw_src).filename() == "memories.json") {
                bool fdate = opts.count("fdate") > 0;
                std::string date_override = opts["date"].as<std::string>();
                try {
                    date_override = ragger::normalize_date_arg(date_override);
                } catch (const std::invalid_argument& e) {
                    Diskerror::Logger::error(std::string("import-conversations: --date: ") + e.what());
                    return 1;
                }
                std::string mem_ts;
                if (!date_override.empty()) {
                    mem_ts = to_db_ts(date_override);
                } else if (fdate) {
                    auto ftime = fs::last_write_time(raw_src);
                    auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                        ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
                    std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
                    char buf[32];
                    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&tt));
                    mem_ts = buf;
                }
                if (mem_ts.empty()) {
                    Diskerror::Logger::error(
                        "import-conversations: " + raw_src + " has no derivable date — "
                        "pass --fdate (use the file's mtime) or --date=DATE, or import it via "
                        "import-docs instead");
                    return 1;
                }
                std::string raw = ragger::read_file_to_string(raw_src);
                std::string text = ragger::extract_text_from_json(raw);
                if (text.empty()) {
                    std::println("Nothing to import.");
                    audit.done( "nothing to import");
                    return 0;
                }
                ragger::RaggerMemory memory(db_path);
                if (memory.decision_exists_exact(text, mem_ts)) {
                    std::println("memories.json already imported (dated {}) — skipped.", mem_ts);
                    audit.done( "memories.json already imported, skipped");
                    return 0;
                }
                // TODO: LLM-driven split into discrete claims. For now,
                // store the narrative as one decision row.
                memory.store_decision(text, "current", "claude-memory", mem_ts);
                std::println("Imported memories.json as 1 decision (dated {}).", mem_ts);
                audit.done( "1 decision imported");
                return 0;
            }

            // Directory input, or a file with export siblings, both need
            // --all: it's the single "yes, treat this as one multi-file
            // import unit" switch. No implicit default either way.
            // (X72: the multi-source formats own their whole directory —
            // no --all, no conversations.json requirement.)
            if (is_dir && !all_flag && !new_fmt) {
                Diskerror::Logger::error(
                    "import-conversations: " + raw_src + " is a directory (looks like a "
                    "multi-file export) — pass --all to import it as one unit");
                return 1;
            }

            // Resolve the actual conversations.json to parse, plus any
            // sibling files (memories.json, projects/*.json) --all pulls in.
            std::string conv_path;
            std::string memories_path;
            std::vector<std::string> project_paths;
            if (new_fmt) {
                conv_path = raw_src;
            } else if (is_dir) {
                conv_path = raw_src + "/conversations.json";
                if (!fs::exists(conv_path)) {
                    Diskerror::Logger::error(
                        "import-conversations: " + raw_src + " has no conversations.json");
                    return 1;
                }
                std::string cand_mem = raw_src + "/memories.json";
                if (fs::exists(cand_mem)) memories_path = cand_mem;
                std::string proj_dir = raw_src + "/projects";
                if (fs::is_directory(proj_dir)) {
                    for (auto& e : fs::directory_iterator(proj_dir)) {
                        if (e.is_regular_file() && e.path().extension() == ".json")
                            project_paths.push_back(e.path().string());
                    }
                }
            } else {
                conv_path = raw_src;
                if (all_flag) {
                    std::string dir = fs::path(raw_src).parent_path().string();
                    if (dir.empty()) dir = ".";
                    std::string cand_mem = dir + "/memories.json";
                    if (fs::exists(cand_mem)) memories_path = cand_mem;
                    std::string proj_dir = dir + "/projects";
                    if (fs::is_directory(proj_dir)) {
                        for (auto& e : fs::directory_iterator(proj_dir)) {
                            if (e.is_regular_file() && e.path().extension() == ".json")
                                project_paths.push_back(e.path().string());
                        }
                    }
                } else {
                    // Single file, no --all: if it has export siblings
                    // sitting right next to it, say so rather than
                    // silently ignoring them.
                    std::string dir = fs::path(raw_src).parent_path().string();
                    if (dir.empty()) dir = ".";
                    bool has_siblings = fs::exists(dir + "/memories.json") ||
                                       fs::is_directory(dir + "/projects");
                    if (has_siblings) {
                        Diskerror::Logger::error(
                            "import-conversations: " + raw_src + " has sibling export files "
                            "(memories.json / projects/) — pass --all to import them together, "
                            "or point at just this file to import only conversations");
                        return 1;
                    }
                }
            }

            // Auto-detect the conversation file's shape; --format overrides
            // when the sniff is wrong or the file is ambiguous.
            if (fmt.empty()) {
                switch (ragger::detect_conversation_format(conv_path)) {
                    case ragger::ConversationFormat::ClaudeWeb:      fmt = "web"; break;
                    case ragger::ConversationFormat::ClaudeCode:     fmt = "code"; break;
                    case ragger::ConversationFormat::Telegram:       fmt = "telegram"; break;
                    // X72: new sources (shape-detected by rules 1-6).
                    case ragger::ConversationFormat::OpenClaw:       fmt = "openclaw"; break;
                    case ragger::ConversationFormat::Hermes:         fmt = "hermes"; break;
                    case ragger::ConversationFormat::GeminiCli:      fmt = "gemini_cli"; break;
                    case ragger::ConversationFormat::ClaudeMemories:
                        Diskerror::Logger::error(
                            "import-conversations: " + conv_path + " looks like a Claude "
                            "memories.json (no per-message timestamps) — point --all at the "
                            "export directory so dates come from conversations.json, or import "
                            "it directly with --fdate/--date=DATE, or use import-docs instead");
                        return 1;
                    case ragger::ConversationFormat::Unknown:
                        Diskerror::Logger::error(
                            "import-conversations: could not detect the format of " + conv_path +
                            " — pass --format=code|web|telegram|openclaw|hermes|gemini_cli to override");
                        return 1;
                }
            }
            if (fmt != "code" && fmt != "web" && fmt != "telegram" &&
                fmt != "openclaw" && fmt != "hermes" && fmt != "gemini_cli") {
                Diskerror::Logger::error(
                    "import-conversations: --format must be code|web|telegram|openclaw|hermes|gemini_cli");
                return 1;
            }

            ragger::TurnFilter f;
            f.session = opts["session"].as<std::string>();
            f.since   = opts["since"].as<std::string>();
            f.until   = opts["until"].as<std::string>();

            std::vector<ragger::ImportTurn> turns;
            if (fmt == "code") {
                turns = ragger::parse_claude_code(conv_path);
            } else if (fmt == "web") {
                turns = ragger::parse_claude_web(conv_path);
            } else if (fmt == "openclaw" || fmt == "hermes" || fmt == "gemini_cli") {
                // X72: one dispatch point for the multi-source parsers.
                const auto cf = fmt == "openclaw"
                                    ? ragger::ConversationFormat::OpenClaw
                                    : fmt == "hermes"
                                          ? ragger::ConversationFormat::Hermes
                                          : ragger::ConversationFormat::GeminiCli;
                // --include-deleted only affects OpenClaw (see its help line).
                turns = ragger::parse_import_source(
                    cf, conv_path, opts.count("include-deleted") > 0);
            } else { // telegram
                std::string self_name = opts["self"].as<std::string>();
                if (self_name.empty()) {
                    Diskerror::Logger::error(
                        "import-conversations --format=telegram: --self=\"Your Display Name\" is required");
                    return 1;
                }
                turns = ragger::parse_telegram(conv_path, self_name);
            }
            try {
                turns = ragger::filter_turns(turns, f);
            } catch (const std::invalid_argument& e) {
                Diskerror::Logger::error(std::string("import-conversations: --since/--until: ") + e.what());
                return 1;
            }
            if (turns.empty() && memories_path.empty() && project_paths.empty()) {
                std::println("No turns matched.");
                audit.done( "no turns matched");
                return 0;
            }

            ragger::RaggerMemory memory(db_path);
            const bool dry_run = opts.count("dry-run") > 0;
            int n = 0, n_skip = 0, n_merged = 0, n_grown = 0, n_grown_bytes = 0, n_frag = 0;
            std::vector<std::pair<int, std::string>> inserted;  // telegram backfill scope
            bool is_telegram = (fmt == "telegram");
            for (const auto& t : turns) {
                std::string ts = to_db_ts(t.timestamp);
                if (!ts.empty() && !t.user_text.empty()) {
                    // Forward window: a captured turn is stamped when the
                    // reply finished — minutes after the user's message.
                    if (auto hit = memory.find_turn_fuzzy(t.user_text, ts, 90, 3600)) {
                        // Already captured — but the stored copy may be SHORT.
                        // Before 0.17.0.3 the Hermes plugin kept only the last
                        // assistant block of a turn, so the export can hold
                        // text the row is missing. Grow it rather than skip it;
                        // splice_turn_text adds only what is absent and never
                        // rewrites stored text, so a row that is already
                        // complete is left untouched.
                        // `ts` is the user message's own time — the value
                        // started_on wants, and one capture rarely recorded.
                        const auto sp = memory.splice_turn_text(
                            hit->turn_id, t.user_text, t.assistant_text, ts, dry_run);
                        // Only a text change is worth reporting. Filling a
                        // missing started_on is routine bookkeeping that
                        // happens on most matched turns, so counting it would
                        // swamp the number that matters: recovered text.
                        if (sp.grew_user || sp.grew_assistant) {
                            ++n_grown;
                            n_grown_bytes += sp.added_bytes;
                            if (dry_run)
                                std::println(std::cerr,
                                    "  would grow turn {} by {} bytes ({}{}{})",
                                    hit->turn_id, sp.added_bytes,
                                    sp.grew_user ? "user" : "",
                                    (sp.grew_user && sp.grew_assistant) ? "+" : "",
                                    sp.grew_assistant ? "assistant" : "");
                        } else {
                            ++n_skip;
                        }
                        continue;
                    }

                    // The user side did not match. Before treating this as a
                    // new exchange, check the assistant side: a host that
                    // merged several consecutive user messages into one turn
                    // leaves the export's later fragments matching no stored
                    // user_text, and inserting one duplicates a reply that is
                    // already stored. Fold the fragment in instead.
                    if (auto by_a = memory.find_turn_by_assistant(
                            t.assistant_text, ts, 90, 3600)) {
                        const auto sp = memory.splice_turn_text(
                            by_a->turn_id, t.user_text, t.assistant_text, ts, dry_run);
                        ++n_frag;
                        if (sp.grew_user || sp.grew_assistant) {
                            ++n_grown;
                            n_grown_bytes += sp.added_bytes;
                        }
                        if (dry_run)
                            std::println(std::cerr,
                                "  would fold fragment into turn {} (+{} bytes)",
                                by_a->turn_id, sp.added_bytes);
                        continue;
                    }
                }
                if (!is_telegram && !t.user_text.empty()) {
                    auto existing = memory.find_turn_by_text(t.user_text);
                    if (existing) {
                        if (ragger::is_synthetic_session_guid(existing->session_guid) &&
                            !t.session_id.empty()) {
                            memory.update_turn_meta(existing->turn_id, /*timestamp=*/"",
                                                    /*session_guid=*/t.session_id);
                            ++n_merged;
                        } else {
                            ++n_skip;
                        }
                        continue;
                    }
                }
                // File the turn under the real session that was current when
                // it happened; the synthetic import guid is only a fallback.
                std::string sid = t.session_id;
                if (!ts.empty() && ragger::is_synthetic_session_guid(sid)) {
                    if (std::string real = memory.session_guid_at(ts); !real.empty())
                        sid = real;
                }
                if (dry_run) {   // report only: no insert, no embed, no session write
                    ++n;
                    continue;
                }
                int new_id = memory.store_turn(t.user_text, t.assistant_text,
                                  /*model_name=*/t.source + "-import",
                                  /*defer_embedding=*/false,
                                  /*session_guid=*/sid,
                                  /*source_timestamp=*/ts);
                if (is_telegram) inserted.emplace_back(new_id, t.user_text);
                if (++n % 25 == 0) {
                    std::println(std::cerr, "  imported {} turns...", n);
                }
            }
            int n_backfilled = 0;
            if (is_telegram && !inserted.empty()) {
                std::println(std::cerr, "Backfilling session ids for {} imported turns...",
                             inserted.size());
                for (const auto& [id, user_text] : inserted) {
                    if (user_text.empty()) continue;
                    auto match = memory.find_turn_by_text(user_text);
                    if (match && match->turn_id != id &&
                        !ragger::is_synthetic_session_guid(match->session_guid)) {
                        memory.update_turn_meta(id, /*timestamp=*/"",
                                                /*session_guid=*/match->session_guid);
                        ++n_backfilled;
                    }
                }
            }
            std::println("{} {} conversation turns ({} duplicates skipped, {} grown by {} bytes, "
                         "{} fragments folded, {} session ids merged, {} backfilled).",
                         dry_run ? "Would import" : "Imported",
                         n, n_skip, n_grown, n_grown_bytes, n_frag, n_merged, n_backfilled);
            const std::string turns_detail = std::format(
                "{} turns imported, {} duplicates skipped, {} session ids merged, {} backfilled",
                n, n_skip, n_merged, n_backfilled);

            // Per-conversation `summary` field (claude-web only) → one
            // knowledge note row each (tag "session"), dated by that
            // conversation's own created_at (already real, no --fdate/--date needed).
            if (fmt == "web") {
                std::ifstream in(conv_path);
                nlohmann::json doc;
                try { in >> doc; } catch (...) { doc = nullptr; }
                nlohmann::json convs;
                if (doc.is_array()) convs = doc;
                else if (doc.is_object() && doc.contains("conversations")) convs = doc["conversations"];
                int n_sessions = 0, n_sessions_skip = 0;
                for (const auto& conv : convs) {
                    if (!conv.is_object()) continue;
                    std::string summary = conv.value("summary", "");
                    std::string sid = conv.value("uuid", "");
                    std::string ts = to_db_ts(conv.value("created_at", ""));
                    if (summary.empty() || ts.empty()) continue;
                    if (memory.note_exists_exact(summary, ts)) { ++n_sessions_skip; continue; }
                    memory.store_note(summary, "session", ts,
                                      /*model_name=*/"claude", /*session_guid=*/sid);
                    ++n_sessions;
                }
                if (n_sessions || n_sessions_skip) {
                    std::println("Imported {} notes ({} duplicates skipped).",
                                 n_sessions, n_sessions_skip);
                }
            }

            // memories.json → knowledge decisions. No derivable per-claim date —
            // requires --fdate (file mtime) or --date=DATE.
            if (!memories_path.empty()) {
                bool fdate = opts.count("fdate") > 0;
                std::string date_override = opts["date"].as<std::string>();
                try {
                    date_override = ragger::normalize_date_arg(date_override);
                } catch (const std::invalid_argument& e) {
                    Diskerror::Logger::error(std::string("import-conversations: --date: ") + e.what());
                    return 1;
                }
                std::string mem_ts;
                if (!date_override.empty()) {
                    mem_ts = to_db_ts(date_override);
                } else if (fdate) {
                    auto ftime = fs::last_write_time(memories_path);
                    auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                        ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
                    std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
                    char buf[32];
                    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&tt));
                    mem_ts = buf;
                }
                if (mem_ts.empty()) {
                    Diskerror::Logger::error(
                        "import-conversations: " + memories_path + " has no derivable date — "
                        "pass --fdate (use the file's mtime) or --date=DATE, or import it via "
                        "import-docs instead");
                } else {
                    std::string raw = ragger::read_file_to_string(memories_path);
                    std::string text = ragger::extract_text_from_json(raw);
                    if (!text.empty()) {
                        if (memory.decision_exists_exact(text, mem_ts)) {
                            std::println("memories.json already imported (dated {}) — skipped.", mem_ts);
                        } else {
                            // TODO: LLM-driven split into discrete claims.
                            // For now, store the narrative as one decision
                            // row — still searchable, still dated, just
                            // not yet broken into separate atomic claims.
                            memory.store_decision(text, "current", "claude-memory", mem_ts);
                            std::println("Imported memories.json as 1 decision (dated {}).", mem_ts);
                        }
                    }
                }
            }

            // Project files: name + description → one knowledge note row,
            // dated by the project's own created_at (real, no flag needed).
            if (!project_paths.empty()) {
                int n_proj = 0, n_proj_skip = 0;
                for (auto& pp : project_paths) {
                    std::ifstream pin(pp);
                    nlohmann::json pdoc;
                    try { pin >> pdoc; } catch (...) { continue; }
                    if (!pdoc.is_object()) continue;
                    std::string name = pdoc.value("name", "");
                    std::string desc = pdoc.value("description", "");
                    std::string ts = to_db_ts(pdoc.value("created_at", ""));
                    if (name.empty() || ts.empty()) continue;
                    std::string text = desc.empty() ? name : (name + "\n\n" + desc);
                    if (memory.note_exists_exact(text, ts)) { ++n_proj_skip; continue; }
                    memory.store_note(text, "claude-project", ts,
                                      /*model_name=*/"claude");
                    ++n_proj;
                }
                if (n_proj || n_proj_skip) {
                    std::println("Imported {} notes ({} duplicates skipped).",
                                 n_proj, n_proj_skip);
                }
            }

            audit.done(turns_detail);
            return 0;
        }
        else if (command == "import") {
            // Deprecated alias for import-docs (the old implicit-fallthrough
            // behavior). Kept working so existing scripts don't break.
            auto args = opts.getParams("args");
            if (args.empty()) {
                Diskerror::Logger::error(ragger::lang::CLI_USAGE_IMPORT);
                return 1;
            }
            Diskerror::Logger::warn(
                "\"ragger import\" is deprecated — use \"ragger import-docs\" "
                "(docs) or \"ragger import-conversations\" (conversations/memories/projects)");
            std::string imp_title = opts["title"].as<std::string>();
            int         imp_year  = opts["year"].as<int>();
            std::string imp_tags  = opts["tags"].as<std::string>();
            cli_audit("import", std::format("{} file(s)", args.size()));
            ragger::RaggerMemory memory(db_path);
            int n_imported = 0, n_refused = 0;
            try {
                for (auto &filepath: args) {
                    if (do_import(memory, filepath, min_chunk_size,
                                  imp_title, imp_year, imp_tags))
                        ++n_imported;
                    else
                        ++n_refused;
                }
            } catch (const std::exception& e) {
                cli_audit_failed("import",
                                 std::format("{} imported, {} refused before the failure: {}",
                                             n_imported, n_refused, e.what()));
                throw;
            }
            cli_audit_done("import",
                           std::format("{} imported, {} refused (already imported)",
                                       n_imported, n_refused));
        }
        else if (command == "export") {
            auto args = opts.getParams("args");
            if (args.empty()) {
                Diskerror::Logger::error(ragger::lang::CLI_USAGE_EXPORT);
                return 1;
            }
            std::string target = args[0];

            // DB path is always resolved (S11: the empty branch was dead).
            std::string resolved_db = ragger::expand_path(db_path);

            ragger::ExportOptions export_opts;
            export_opts.include_embeddings = opts.count("embeddings") > 0;

            if (target != "all") {
                auto tables = ragger::export_list_tables(resolved_db);
                bool found = false;
                for (auto& t : tables) { if (t == target) { found = true; break; } }
                if (!found) {
                    std::string avail;
                    for (auto& t : tables) {
                        if (!avail.empty()) avail += ", ";
                        avail += t;
                    }
                    Diskerror::Logger::error(std::format(
                        ragger::lang::MSG_EXPORT_TABLE_NOT_FOUND, target, avail));
                    return 1;
                }
                export_opts.table = target;
            }

            if (opts.count("output")) {
                std::string outpath = opts["output"].as<std::string>();
                std::ofstream outfile(outpath);
                if (!outfile) {
                    Diskerror::Logger::error(std::format("Cannot open: {}", outpath));
                    return 1;
                }
                int rows = ragger::export_sql(outfile, resolved_db, export_opts);
                std::println(ragger::lang::MSG_EXPORT_WROTE_FILE, outpath);
                std::println(ragger::lang::MSG_EXPORT_DONE, rows);
            } else {
                ragger::export_sql(std::cout, resolved_db, export_opts);
            }

        }
        else if (command == "mcp") {
            auto mem_ptr = std::make_unique<ragger::RaggerMemory>(db_path);
            ragger::run_mcp(*mem_ptr);

        }
        else if (command == "recipe") {
            // `ragger recipe [name]` — pick / inspect; writes the choice
            // to DB `settings.recipe`. Sentinel "default" tracks the INI.
            auto recipe_args = opts.getParams("args");
            bool recipe_persisted = false;
            int recipe_rc = ragger::run_recipe_cli(recipe_args, db_path, &recipe_persisted);
            if (recipe_persisted)
                db_change_notifier.arm();
            return recipe_rc;
        }
        else if (command == "re-embed") {
            // Re-encode embeddings for one table, or all (default).
            // Mirrors `reindex`'s <table|all> argument handling. Table set
            // from the registry (PHASE3 Step 3).
            auto args = opts.getParams("args");
            std::string target = args.empty() ? "all" : args[0];
            if (target != "all") {
                const ragger::sqlite::TextTable* row = nullptr;
                for (const auto& t : ragger::sqlite::kTextTables)
                    if (target == t.table) { row = &t; break; }
                if (!row) {
                    Diskerror::Logger::error(std::format(
                        "Unknown table '{}'. Expected one of: {}, or \"all\"",
                        target, ragger::sqlite::text_table_names()));
                    return 1;
                }
                if (row->fts_only) {   // LR S81: nothing to embed
                    Diskerror::Logger::error(std::format(
                        "Table '{}' is FTS-only (no embeddings).", target));
                    return 1;
                }
            }

            // Get count first (before loading full memory). Skip the guard so
            // a pending model/dtype/dims change doesn't block the count/confirm.
            // Scoped to `target` so the confirmation prompt matches the real
            // scope of this run, not the whole DB's embeddable rows.
            ragger::RaggerMemory memory_temp(db_path,
                                             /*skip_embedding_guard=*/true);
            int total_count = memory_temp.backend()->count_embeddable_rows(target);

            // LR S90: --dry-run reports the selection and stops. SELECT-only
            // path (count_embeddable_rows is the exact predicate the real
            // pass uses), so the DB is untouched — pinned by test.
            if (opts.count("dry-run")) {
                if (target == "all")
                    for (const auto& tbl : ragger::sqlite::kTextTables) {
                        if (tbl.fts_only) continue;   // LR S81
                        std::println("{}: {} embeddable row(s)", tbl.table,
                                     memory_temp.backend()->count_embeddable_rows(tbl.table));
                    }
                std::println("re-embed {}: {} embeddable row(s) (dry run, nothing written).",
                             target, total_count);
                return 0;
            }
            memory_temp.close();

            // Warning + confirmation prompt
            std::println(ragger::lang::MSG_REBUILD_CONFIRM, total_count);

            bool proceed = false;
            if (opts.count("yes")) {
                proceed = true;
            }
            else {
                std::print("{}", ragger::lang::PROMPT_CONTINUE);
                std::string answer;
                std::getline(std::cin, answer);
                proceed = (answer == "y" || answer == "Y");
            }

            if (!proceed) {
                std::println("{}", ragger::lang::MSG_ABORTED);
                return 0;
            }

            // Backup the database file(s) — tar.gz (falls back to zip, then
            // plain copy) via archive_db_files(), same naming convention as
            // migration snapshots: <name>_BACKUP_<timestamp>.tar.gz.
            backup_db_or_warn(db_path);

            // Re-embed. Skip the drift guard -- re-encoding at the
            // new config is exactly the point -- then rewrite the settings
            // identity so the new model/dtype/dimensions "take". Doing this
            // *after* the re-encode means an aborted/failed rebuild leaves
            // settings!=config, so the guard still catches it next startup.
            // Log start/finish to the activity log (not just stdout) so the
            // re-embed is visible in the audit trail alongside the daemon's
            // degraded-mode / recovery messages.
            Diskerror::Logger::info(std::format(
                "re-embed started: {} row(s), table '{}', model '{}', {} {}-dim",
                total_count, target, cfg.embedding_model,
                ragger::vector_codec::canonical(cfg.embedding_vector_type),
                cfg.embedding_dimensions));
            ragger::RaggerMemory memory(db_path,
                                        /*skip_embedding_guard=*/true);
            // CLI owns the stdout progress line (library code never prints).
            int count = memory.rebuild_embeddings(
                [](const char* table, int done, int total) {
                    if (done >= 0) {
                        std::cout << std::format(
                            ragger::lang::MSG_REBUILD_EMBEDDINGS_PROGRESS,
                            table, done, total);
                        std::cout.flush();
                    } else {
                        std::cout << "\n";
                    }
                }, target);
            // The settings identity records what model/dtype/dims the WHOLE
            // DB's vectors are in -- only promote it on a full "all" run.
            // Re-embedding a single table doesn't change that for the rest
            // of the DB, so a scoped run leaves the identity alone.
            if (target == "all") {
                ragger::UserStore settings_store(db_path);
                settings_store.set_setting(
                    "embedding_model", cfg.embedding_identity_model());
                settings_store.set_setting(
                    "vector_type", ragger::vector_codec::canonical(cfg.embedding_vector_type));
                settings_store.set_setting(
                    "dimensions", std::to_string(cfg.embedding_dimensions));
                memory.publish_semqlite_identity();
            }
            Diskerror::Logger::info(std::format(
                "re-embed finished: {} row(s) re-encoded (table '{}'){}",
                count, target,
                target == "all" ? "; settings identity updated" : ""));
            std::cout << std::format(ragger::lang::MSG_EMBEDDINGS_REBUILT, count) << "\n";

        }
        else if (command == "reindex") {
            // Manually (re)build the custom terms/TF-IDF text index for one
            // table, or all six. Idempotent (delete-then-insert per record),
            // so safe to re-run any time — e.g. after a tokenizer/stopword
            // change, or to recover from a suspected inconsistency. Backs up
            // the DB first — cheap rollback, no drift guard needed. Table
            // set from the registry (PHASE3 Step 3).
            auto args = opts.getParams("args");
            if (args.empty()) {
                Diskerror::Logger::error(std::format(
                    "Usage: ragger reindex <table|all>  (tables: {})",
                    ragger::sqlite::text_table_names()));
                return 1;
            }
            std::string target = args[0];
            if (target != "all") {
                bool found = false;
                for (const auto& t : ragger::sqlite::kTextTables)
                    if (target == t.table) { found = true; break; }
                if (!found) {
                    Diskerror::Logger::error(std::format(
                        "Unknown table '{}'. Expected one of: {}, or \"all\"",
                        target, ragger::sqlite::text_table_names()));
                    return 1;
                }
            }
            // LR S90: --dry-run reports the selection (every row of each
            // selected table is walked by the real pass) and stops.
            if (opts.count("dry-run")) {
                ragger::RaggerMemory memory_temp(db_path,
                                                 /*skip_embedding_guard=*/true);
                int planned = 0;
                for (const auto& [tbl, rows] : memory_temp.backend()->reindex_plan(target)) {
                    std::println("{}: {} row(s)", tbl, rows);
                    planned += rows;
                }
                std::println("reindex {}: {} row(s) (dry run, nothing written).",
                             target, planned);
                return 0;
            }

            cli_audit("reindex", target);

            backup_db_or_warn(db_path);

            // X16: the reindex now commits per batch, so the write lock is
            // held per batch rather than for the whole run. Warn before
            // starting, do not refuse (the run is still the right call for a
            // stopped daemon).
            if (target == "all" && ragger::find_live_daemon_pid() > 0)
                std::println(
                    "note: a daemon is running; its writes may wait briefly "
                    "between batches.");

            ragger::RaggerMemory memory(db_path,
                                        /*skip_embedding_guard=*/true);
            // CLI owns the stdout progress line (library code never prints).
            auto print_reindex_progress = [](const char* table, int done, int total) {
                if (done >= 0) {
                    std::cout << std::format("\rReindexing {}: {}/{}", table, done, total);
                    std::cout.flush();
                } else {
                    std::cout << "\n";
                }
            };
            int total = 0;
            try {
                if (target == "all") {
                    // X16: reset + rebuild of every table in PER-BATCH COMMITS
                    // (see Backend::reindex_all) — no outer transaction, so
                    // SQLite can checkpoint and the -wal stays bounded. An
                    // interrupted run leaves a partial index and the
                    // `reindexing` flag set; re-running repairs it.
                    for (const auto& [table, count] : memory.backend()->reindex_all(print_reindex_progress)) {
                        total += count;
                    }
                } else {
                    total = memory.backend()->reindex_table(target, print_reindex_progress);
                }
                cli_audit_done("reindex", std::format("{} row(s) reindexed", total));
            } catch (const std::exception& e) {
                cli_audit_failed("reindex", std::format("{}: {}", target, e.what()));
                throw;
            }
        }
        else if (command == "show-embedding-model") {
            std::println(ragger::lang::MSG_EMBEDDING_MODEL_NAME, cfg.embedding_model);
            std::println(ragger::lang::MSG_EMBEDDING_DIMENSIONS, cfg.embedding_dimensions);
            std::string model_path = cfg.resolved_model_dir();
            if (!model_path.empty() && fs::is_directory(model_path))
                std::println(ragger::lang::MSG_EMBEDDING_PATH, model_path);
            else
                std::println(ragger::lang::MSG_EMBEDDING_PATH_DEFAULT);
        }
        else if (command == "embed") {
            std::string text((std::istreambuf_iterator<char>(std::cin)),
                             std::istreambuf_iterator<char>());
            if (text.empty()) {
                std::cerr << "Error: empty input" << "\n";
                return 1;
            }
            try {
                auto embedder = ragger::make_embedder_from_config(cfg);
                std::vector<float> vec = embedder->encode(text);
                nlohmann::json arr = vec;
                std::cout << arr.dump() << "\n";
            } catch (const std::exception &e) {
                std::cerr << std::format(ragger::lang::ERR_INFERENCE, e.what()) << "\n";
                return 1;
            }
        }
        else if (command == "useradd") {
            return ragger::cmd_useradd(opts, cfg.resolved_db_path());
        }
        else if (command == "usermod") {
            return ragger::cmd_usermod(opts, cfg.resolved_db_path());
        }
        else if (command == "userdel") {
            return ragger::cmd_userdel(opts, cfg.resolved_db_path());
        }
        else if (command == "add-self") {
            return ragger::cmd_add_self(cfg.resolved_db_path());
        }
        else if (command == "passwd") {
            return ragger::cmd_passwd(opts, cfg.resolved_db_path());
        }
        else if (command == "backfill") {
            // LR S66/S67: Reid-run data back-fill (rule 17). Every kind has
            // --dry-run (counts only, writes nothing). Progress goes to
            // stdout (the library never prints); any failed row makes the
            // pass exit non-zero after reporting the counts.
            auto args = opts.getParams("args");
            static const std::vector<std::string> kKinds = {
                "turn-summary-null", "turn-summary-empty", "turn-summary-regenerate",
                "triggers", "stranded", "session-names"};
            if (args.size() != 1 ||
                std::find(kKinds.begin(), kKinds.end(), args[0]) == kKinds.end()) {
                std::string names;
                for (const auto& k : kKinds) names += (names.empty() ? "" : ", ") + k;
                Diskerror::Logger::error(std::format(
                    "Usage: ragger backfill <kind> [--dry-run]  (kinds: {})", names));
                return 1;
            }
            const std::string kind = args[0];
            const bool dry_run = opts.count("dry-run") > 0;
            const std::string model =
                opts.count("model") ? opts["model"].as<std::string>() : "";
            std::vector<int> ids;
            if (opts.count("ids")) {
                // Strict parse: comma-separated positive integers, nothing else.
                const std::string raw = opts["ids"].as<std::string>();
                size_t pos = 0;
                while (pos < raw.size()) {
                    auto comma = raw.find(',', pos);
                    const auto part = raw.substr(
                        pos, comma == std::string::npos ? std::string::npos : comma - pos);
                    if (part.empty() ||
                        !std::all_of(part.begin(), part.end(), ::isdigit)) {
                        Diskerror::Logger::error(std::format(
                            "--ids must be comma-separated positive integers (bad part '{}')", part));
                        return 1;
                    }
                    ids.push_back(std::stoi(part));
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
            }

            AuditScope audit("backfill", std::format("{}{}", kind, dry_run ? " (dry-run)" : ""));
            ragger::RaggerMemory memory(db_path, /*skip_embedding_guard=*/true);
            auto backend = memory.backend();
            auto inference = ragger::InferenceClient::from_config(cfg);

            // One progress line per row, newline at the pass end (re-embed style).
            auto progress = [](const char* name, int done, int total) {
                if (done >= 0) {
                    std::cout << std::format("\rBackfilling {}: {}/{}", name, done, total);
                    std::cout.flush();
                } else {
                    std::cout << "\n";
                }
            };

            ragger::BackfillResult res;
            try {
                if (kind == "turn-summary-null" || kind == "turn-summary-empty" || kind == "turn-summary-regenerate")
                    res = ragger::backfill_turn_summary(*backend, inference, kind.substr(std::string("turn-summary-").size()),
                                              dry_run, model, ids, progress);
                else if (kind == "triggers")
                    res = ragger::backfill_triggers(*backend, inference, dry_run, progress);
                else if (kind == "stranded")
                    res = ragger::backfill_stranded(*backend, inference, dry_run, progress);
                else
                    res = ragger::backfill_session_names(*backend, inference, dry_run, progress);
            } catch (const std::invalid_argument& e) {
                // Unfiltered regenerate / inference not configured: a refusal,
                // not a partial run. The DB is untouched.
                Diskerror::Logger::error(e.what());
                return 1;
            }

            if (dry_run) {
                std::println("{}: {} candidate(s){}{}{}",
                             kind, res.candidates,
                             res.episodes ? std::format(", {} episode(s) to regenerate", res.episodes) : "",
                             res.ties ? std::format(", {} tie(s)", res.ties) : "",
                             res.open_tail ? std::format(", {} left alone (open tail)", res.open_tail) : "");
                audit.done(std::format("{} dry-run: {} candidate(s)", kind, res.candidates));
                return res.failed > 0 ? 1 : 0;
            }
            std::println("{}: {} candidate(s), {} applied, {} skipped, {} failed{}{}{}",
                         kind, res.candidates, res.applied, res.skipped, res.failed,
                         res.episodes ? std::format(", {} episode(s)", res.episodes) : "",
                         res.ties ? std::format(", {} tie(s)", res.ties) : "",
                         res.open_tail ? std::format(", {} left alone (open tail)", res.open_tail) : "");
            audit.done(std::format("{}: {} applied, {} failed", kind, res.applied, res.failed));
            return res.failed > 0 ? 1 : 0;
        }
        else if (command == "backfill-knowledge-model-id") {
            // X73: one-shot filler for knowledge.model_id. Reid runs it (rule
            // 3). Selects knowledge rows with model_id IS NULL and a session,
            // resolves each from that session (mode of turns.model_id, tie
            // newest; else newest messages.model_id), and writes only where a
            // value is found. Rows already carrying a model_id are never
            // touched. --dry-run reports the counts and writes nothing.
            const bool dry_run = opts.count("dry-run") > 0;
            AuditScope audit("backfill-knowledge-model-id",
                             dry_run ? "(dry-run)" : "");
            ragger::RaggerMemory memory(db_path, /*skip_embedding_guard=*/true);
            const auto res = memory.backend()->backfill_knowledge_model_id(dry_run);
            std::println("backfill-knowledge-model-id: {} candidate(s), {} updated, {} still-null{}",
                         res.candidates, res.updated, res.still_null,
                         dry_run ? " (dry run, nothing written)" : "");
            audit.done(std::format("{} candidate(s), {} updated, {} still-null{}",
                                   res.candidates, res.updated, res.still_null,
                                   dry_run ? " (dry-run)" : ""));
        }
        else if (command == "backup") {
            // X75/X77: the snapshot verb.
            // Usage: ragger backup [--to <path>] [--no-close]
            // Closes every open episode (unless
            // --no-close), WAL-truncate checkpoints, copies via the sqlite3
            // online backup API to a sibling .db (--to picks the path, no
            // .gz suffix; an existing target is refused), gzips it -9 in
            // place, then VACUUMs the live DB. The live DB keeps
            // moving; an in-flight reply that lands after the copy takes
            // the normal late-reply path. Shared body with POST /backup
            // and the MCP backup tool (StorageBackend::backup).
            ragger::BackupOptions bopts;
            if (opts.count("to")) bopts.to = opts["to"].as<std::string>();
            if (opts.count("no-close"))   bopts.close = false;
            AuditScope audit("backup", bopts.to.empty() ? "(default target)" : bopts.to);
            ragger::RaggerMemory memory(db_path, /*skip_embedding_guard=*/true);
            const auto r = memory.backend()->backup(bopts);
            std::println("backup: wrote {} ({} bytes)", r.db_path, r.db_bytes);
            std::println("backup: closed {} open session(s)", r.sessions_closed);
            std::println("backup: VACUUM on live DB: {}",
                         r.vacuum_ok ? "ok" : ("failed: " + r.vacuum_error));
            // Exit 0 even when vacuum_ok == false: the gzipped snapshot is
            // the primary artifact and a failed VACUUM can be retried.
            audit.done(r.db_path);
        }
        else if (command == "housekeeping") {
            // LR S90: --dry-run reports what one pass WOULD do (shared
            // predicates with the real pass) and writes nothing. Works
            // without a running daemon.
            if (opts.count("dry-run")) {
                ragger::RaggerMemory memory(db_path, /*skip_embedding_guard=*/true);
                const auto plan = memory.backend()->housekeeping_plan();
                std::println("housekeeping (dry run, nothing written):");
                std::println("  unsummarized turns (catch-up would enqueue): {}",
                             plan.unsummarized);
                std::println("  embeddable rows without an embedding: {}", plan.embed_missing);
                std::println("  embeddable rows at an old embedding version: {}",
                             plan.embed_stale);
                return 0;
            }
            // Send SIGUSR1 to the running daemon via the shared PID-file
            // scanner (S22). A stale pid file whose process is gone reads as
            // "no daemon" here — the old separate not-running message went
            // with the liveness check that was missing.
            pid_t daemon_pid = ragger::find_live_daemon_pid();
            if (daemon_pid <= 0) {
                Diskerror::Logger::error(ragger::lang::ERR_DAEMON_NOT_FOUND);
                return 1;
            }
            if (kill(daemon_pid, SIGUSR1) != 0) {
                if (errno == EPERM) {
                    Diskerror::Logger::error(ragger::lang::ERR_PERMISSION_DENIED_SIGNAL);
                }
                else {
                    Diskerror::Logger::error(std::format(ragger::lang::ERR_SIGNAL_FAILED, strerror(errno)));
                }
                return 1;
            }
            Diskerror::Logger::info(std::format(ragger::lang::MSG_HOUSEKEEPING_TRIGGERED, daemon_pid));

        }
        else if (command == "reload-cache") {
            pid_t daemon_pid = ragger::find_live_daemon_pid();
            if (daemon_pid <= 0) {
                Diskerror::Logger::error(ragger::lang::ERR_DAEMON_NOT_FOUND);
                return 1;
            }
            if (kill(daemon_pid, SIGHUP) != 0) {
                std::cerr << std::format(ragger::lang::ERR_SIGNAL_FAILED, strerror(errno)) << "\n";
                return 1;
            }
            std::println(ragger::lang::MSG_CACHE_RELOAD_OK, daemon_pid);
        }
        else if (command == "reload") {
            // Send SIGHUP to running daemon to reload config (shared
            // PID-file scanner, S22).
            pid_t daemon_pid = ragger::find_live_daemon_pid();

            if (daemon_pid <= 0) {
                Diskerror::Logger::error(ragger::lang::ERR_DAEMON_NOT_FOUND);
                return 1;
            }
            if (kill(daemon_pid, SIGHUP) != 0) {
                std::cerr << std::format(ragger::lang::ERR_SIGNAL_FAILED, strerror(errno)) << "\n";
                return 1;
            }
            Diskerror::Logger::info(std::format(ragger::lang::MSG_CONFIG_RELOAD_OK, daemon_pid));

        }
        else {
            std::cerr << std::format(ragger::lang::CLI_UNKNOWN_COMMAND, command) << "\n";
            return 1;
        }
    }
    catch (const std::exception &e) {
        Diskerror::Logger::critical(e.what());
        return 1;
    }

    return 0;
}
