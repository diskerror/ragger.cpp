/**
 * English language strings for Ragger
 *
 * To add a new language: copy this file to xx.h, translate values,
 * and include that file in lang.h instead.
 *
 * SCOPE — this file is NOT the whole UI.
 *
 * It covers the CLI and the daemon: help screens, status and progress
 * messages, warnings, and errors. It does NOT cover the browser dashboard.
 *
 * `web/dashboard.html` carries its own user-visible English inline — field
 * labels, section headings, button captions, banner text ("Up to date.",
 * "Needs re-embedding — desired settings differ from current.", "Re-embedding
 * in progress…"), and status strings built in JavaScript. Those are static by
 * design; there is no lookup mechanism on the browser side. Translating this
 * file alone therefore leaves the dashboard in English, which is the more
 * visible half for a non-technical user.
 *
 * So a translation is two files: this one, and the literals in
 * `web/dashboard.html`. Anyone ADDING user-visible text should put it here if
 * the CLI or daemon prints it, and inline in the dashboard if the browser
 * renders it — and keep this note accurate if that ever changes.
 */
#pragma once

#include "config_schema.h"
#include <array>

namespace ragger::lang {

// =====================================================================
// v0.16 FTS Stopword Lists — two distinct lists per Step 3
// =====================================================================

/**
 * STEMMER_LANGUAGE: Snowball algorithm name used by fts_tokenize's
 * stem() for every unigram/bigram term. Must be one of the canonical
 * names Diskerror::snowball_language_supported() recognises (english,
 * french, german, russian, ... — see StemmerSnowball.h in c_lib for the
 * full list). Changing this re-stems everything differently, so a
 * `ragger reindex` (full reindex) is required afterward for search
 * results to reflect the new language's stemming rules.
 */
constexpr const char* STEMMER_LANGUAGE = "english";

/**
 * STOPWORDS_UNIGRAM: aggressive filtering for standalone words.
 * Seeded from the Porter stopword list. Filters out function words
 * that carry minimal meaning on their own.
 */
inline constexpr std::array<std::string_view, 132> STOPWORDS_UNIGRAM = {{
    // Articles
    "a", "an", "the",
    // Pronouns
    "i", "me", "my", "myself", "we", "our", "ours", "ourselves", "you", "your", "yours", "yourself", "yourselves",
    "he", "him", "his", "himself", "she", "her", "hers", "herself", "it", "its", "itself", "they", "them", "their", "theirs", "themselves",
    "what", "which", "who", "whom", "this", "that", "these", "those",
    // Auxiliary verbs
    "am", "is", "are", "was", "were", "be", "been", "being",
    "have", "has", "had", "having",
    "do", "does", "did", "doing",
    "will", "would", "shall", "should", "may", "might", "must", "can", "could",
    // Prepositions
    "of", "in", "to", "for", "from", "with", "by", "at", "as", "on", "into", "through", "during", "before", "after",
    "above", "below", "between", "under", "over", "out", "off", "up", "down", "along", "around", "about",
    // Conjunctions
    "and", "or", "but", "nor", "yet", "so", "because", "while", "when", "where", "how", "why", "if", "unless",
    // Negations
    "not", "no", "never", "neither", "nobody", "nothing", "nowhere", "ain't",
    // Common filler
    "all", "each", "every", "both", "few", "more", "most", "other", "same", "such", "only", "own", "just",
    "also", "than", "too", "very", "much",
}};

/**
 * STOPWORDS_BIGRAM: much looser list. Allows polar/directional words
 * to survive so they form meaningful bigrams. Also allows auxiliary verbs
 * (will, must, should, can, etc.) to form bigrams because they add semantic
 * weight when paired (e.g., "must_go", "will_happen", "should_consider").
 * 
 * Keeps ONLY auxiliaries that exist purely to carry contractions (is, are, be, 
 * have, do) — these are genuinely low-signal in bigrams.
 * 
 * Also drops "to" (preposition connector with no independent meaning in pairs).
 */
inline constexpr std::array<std::string_view, 39> STOPWORDS_BIGRAM = {{
    // Auxiliaries: drop ONLY these (they exist purely to carry n't contractions)
    "am", "is", "are", "was", "were", "be", "been", "being",
    "have", "has", "had",
    "do", "does", "did",
    // Generic/low-info words
    "the", "a", "an",
    "and", "or", "but",
    "same", "such", "other",
    "also", "only", "just",
    "to",  // Preposition connector with no independent meaning
    // Common articles/pronouns
    "this", "that", "these", "those",
    "it", "its", "they", "them",
}};

// --- CLI options ---
constexpr const char* CLI_DESCRIPTION         = "ragger — Ragger Memory";
constexpr const char* CLI_HELP                = "Show help";
constexpr const char* CLI_VERSION             = "Show version";
constexpr const char* CLI_HOST                = "Server bind address (overrides config)";
constexpr const char* CLI_PORT                = "Server port (overrides config)";
constexpr const char* CLI_COMMAND             = "Command";
constexpr const char* CLI_ARGS                = "Command arguments";
constexpr const char* CLI_USAGE_SEARCH        = "Usage: ragger search <query>";
constexpr const char* CLI_USAGE_STORE         = "Usage: ragger store <text>";
constexpr const char* CLI_USAGE_DECISION      =
    "Usage:\n"
    "  ragger decision add <text> --trigger=\"Use when ...\" [--status=current|provisional|pending] [--tags=a,b,c]\n"
    "      Store a curated decision. --trigger is REQUIRED: the situation the\n"
    "      decision applies to, phrased the way a future question would be\n"
    "      asked, because that is what search matches against.\n"
    "      --status defaults to \"current\".\n"
    "  ragger decision list [--status=current|provisional|pending|retired|superseded] [-n N]\n"
    "      List decisions by status, newest first. Defaults to \"current\";\n"
    "      up to 20 rows unless -n says otherwise.\n"
    "  ragger decision set-status <decision_id> <status>\n"
    "      Change a decision's status (e.g. mark one \"retired\").";
constexpr const char* CLI_USAGE_DELETE_DOC    =
    "Usage: ragger delete-doc <id>\n"
    "  <id> is the document's index (primary key) number; find it with `ragger list-docs`.";
constexpr const char* CLI_USAGE_USERADD       = "Usage: ragger useradd <username>";
constexpr const char* CLI_USAGE_USERMOD       = "Usage: ragger usermod <username>";
constexpr const char* CLI_USAGE_USERDEL       = "Usage: ragger userdel <username>";
constexpr const char* CLI_USAGE_PASSWD        = "Usage: ragger passwd <username>";
constexpr const char* CLI_USAGE_IMPORT        =
    "Usage: ragger import-docs <file> [file...]      # markdown/text → documents\n"
    "       [--title T] [--year YYYY] [--tags a,b,c]\n"
    "Deprecated alias: ragger import <file> [file...] (same behavior, warns)\n"
    "\n"
    "See also: ragger import-conversations --help, ragger import-conversations summaries";
constexpr const char* CLI_USAGE_IMPORT_CONVERSATIONS =
    "Usage:\n"
    "  ragger import-conversations PATH\n"
    "      Import Claude/Telegram/Claude-Code conversation history into turns\n"
    "      and knowledge (notes; a memories.json file becomes a decision).\n"
    "      Format is auto-detected from PATH's JSON structure.\n"
    "\n"
    "  Options:\n"
    "    --all                     Required when PATH is a directory, or a file\n"
    "                              with sibling export files (memories.json,\n"
    "                              projects/) next to it — treats the whole set\n"
    "                              as one import unit.\n"
    "    --format=code|web|telegram\n"
    "                              Override auto-detection (rarely needed).\n"
    "    --self=\"Name\"             Required for --format=telegram: your display\n"
    "                              name, to split user/assistant turns.\n"
    "    --since=YYYY-MM-DD        Only turns on/after this date (YYYYMMDD also ok).\n"
    "    --until=YYYY-MM-DD        Only turns strictly before this date (YYYYMMDD ok).\n"
    "    --session=ID              Restrict to one session id.\n"
    "    --fdate                   Standalone memories.json only: use the file's\n"
    "                              mtime as the timestamp (no derivable date\n"
    "                              otherwise). Ignored when --all is used with\n"
    "                              conversations.json present.\n"
    "    --date=YYYY-MM-DD         Standalone memories.json only: explicit\n"
    "                              timestamp override (YYYYMMDD and YYMMDD also\n"
    "                              ok). Same --all exception.\n"
    "\n"
    "  ragger import-conversations summaries <file> [file...]\n"
    "      One note per file (stored as knowledge kind='note').\n"
    "  ragger import-conversations summaries --jsonl=FILE\n"
    "      {text, tags?, timestamp?} per line.\n"
    "\n"
    "Examples:\n"
    "  ragger import-conversations ~/.claude/projects/-my-project --format=code\n"
    "  ragger import-conversations ~/Downloads/claude-export/conversations.json\n"
    "  ragger import-conversations ~/Downloads/claude-export --all\n"
    "  ragger import-conversations tg_export.json --format=telegram --self=\"Jane Doe\"\n"
    "  ragger import-conversations ~/Downloads/memories.json --fdate";
constexpr const char* CLI_USAGE_EXPORT        = "Usage: ragger export <all|table> [-e|--embeddings] [--output file]";
constexpr const char* CLI_UNKNOWN_COMMAND     = "Unknown command: {}";

// --- Status messages ---
constexpr const char* MSG_LOADED_MEMORIES     = "Loaded {} memories";
constexpr const char* MSG_BACKFILLED_EMBEDDINGS  = "Backfilled embeddings for {} row(s).";

// --- Migration / maintenance ---
// (The schema is declarative — there is no in-place migration. Pre-v2 data is
//  copied into a fresh v2 DB out-of-band.)
constexpr const char* MSG_REBUILD_EMBEDDINGS_PROGRESS = "\rRe-embedding {}: {}/{}";
// Same counter for non-interactive callers (the daemon): no leading \r, since
// it goes to the activity log one line at a time rather than over itself.
constexpr const char* MSG_REBUILD_EMBEDDINGS_LOG = "Re-embedding {}: {}/{}";

// --- Re-embed (staged model change: promote identity, re-encode, verify) ---
constexpr const char* MSG_REEMBED_STARTED     = "re-embed started: model '{}', engine '{}'";
constexpr const char* MSG_REEMBED_FINISHED    =
    "re-embed finished: {} row(s) re-encoded; identity promoted to '{}' {} {}-dim";
constexpr const char* WARN_REEMBED_REPAIRED   =
    "re-embed verification repaired {} row(s) the main pass left stale — please report this";
constexpr const char* ERR_REEMBED_FAILED      = "re-embed failed: {}";
constexpr const char* ERR_REEMBED_FAILED_UNKNOWN = "re-embed failed: unknown exception";
constexpr const char* WARN_REEMBED_STALE_FLAG =
    "Stale re-embed flag found (owner pid {} is gone) — a previous re-embed was "
    "interrupted. Clearing the flag; vectors may be a mix of the old and new "
    "model, so run the re-embed again to make them consistent.";
constexpr const char* MSG_REEMBED_RESUMING    =
    "Resuming an interrupted re-embed — re-encoding the rows it did not reach "
    "(semantic search stays keyword-only until this completes).";
constexpr const char* MSG_REEMBED_RESUME_DONE =
    "Re-embed resume complete: {} row(s) re-encoded.";
constexpr const char* ERR_REEMBED_RESUME_STUCK =
    "Re-embed resume did not converge after {} passes ({} row(s) re-encoded); "
    "leaving the repair marker set for the next tick.";
constexpr const char* WARN_FORMAT_LOAD_FAILED        = "Failed to load format {}: {}";
constexpr const char* MSG_STORED_WITH_ID      = "Stored with id: {}";
constexpr const char* MSG_SERVER_STARTING     = "Starting Ragger server on {}";
constexpr const char* ERR_PORT_IN_USE         = "Error: port {} is already in use";

// --- Import ---
constexpr const char* MSG_IMPORTING_CHUNKS    = "Importing {} chunks from {}...";
constexpr const char* MSG_DOC_ALREADY_IMPORTED = "{} was already imported as document {} (\"{}\", {}) — skipped. To re-import it, delete the old document first.";
constexpr const char* MSG_IMPORT_CHUNK        = "  Chunk {}/{}: {}";
constexpr const char* MSG_IMPORT_DONE         = "✓ Imported {} chunks";

// --- Export ---
constexpr const char* MSG_EXPORT_DONE         = "✓ Exported {} rows";
constexpr const char* MSG_EXPORT_TABLE_NOT_FOUND = "Error: table '{}' not found. Available: {}";
constexpr const char* MSG_EXPORT_WROTE_FILE   = "Wrote {}";
constexpr const char* CLI_EMBEDDINGS          = "Include embedding column in export";

// --- Daemon control ---
constexpr const char* ERR_HOME_NOT_FOUND      = "Error: cannot resolve $HOME";
constexpr const char* ERR_PLIST_NOT_FOUND     = "Error: {} not found. Run ./install-bin.sh first.";
constexpr const char* ERR_LAUNCHCTL_KICKSTART = "Error: launchctl kickstart failed";
constexpr const char* ERR_LAUNCHCTL_BOOTSTRAP = "Error: launchctl bootstrap failed";
constexpr const char* ERR_LAUNCHCTL_BOOTOUT   = "Error: launchctl bootout failed";
constexpr const char* ERR_SYSTEMCTL_START     = "Error: systemctl start failed";
constexpr const char* ERR_SYSTEMCTL_STOP      = "Error: systemctl stop failed";
constexpr const char* ERR_UNKNOWN_ACTION      = "Error: unknown daemon action '{}'";
constexpr const char* ERR_DAEMON_UNSUPPORTED  = R"(Error: daemon control not supported on this platform.
       Run 'ragger serve' manually.)";
constexpr const char* MSG_ALREADY_RUNNING     = "ragger is already running (pid {})";
constexpr const char* MSG_STARTED             = "ragger started";
constexpr const char* MSG_STARTED_PID         = "ragger started (pid {})";
constexpr const char* MSG_RESTARTED           = "ragger restarted";
constexpr const char* MSG_RESTARTED_PID       = "ragger restarted (pid {})";
constexpr const char* MSG_STOPPED             = "ragger stopped";
// Singular/plural split — natural language can't append 's' universally
constexpr const char* MSG_STOPPED_EXTRA_1     = "ragger stopped (and {} other instance)";
constexpr const char* MSG_STOPPED_EXTRA_N     = "ragger stopped (and {} other instances)";
constexpr const char* MSG_EXTRAS_ONLY_1       = "ragger daemon was not running; stopped {} other instance";
constexpr const char* MSG_EXTRAS_ONLY_N       = "ragger daemon was not running; stopped {} other instances";
constexpr const char* MSG_NOT_RUNNING         = "ragger is not running";
constexpr const char* MSG_NOT_LOADED          = "ragger is not loaded. Run: ragger start";
constexpr const char* MSG_LOADED_NOT_RUNNING  = "ragger is loaded but not running";
constexpr const char* MSG_RUNNING_PID         = "ragger is running (pid {})";
constexpr const char* MSG_IS_RUNNING          = "ragger is running";

// --- User management ---
constexpr const char* ERR_USERADD_EXISTS      = "Error: user '{}' already exists.";
constexpr const char* ERR_USERADD_EXISTS_HINT = "       Use `ragger usermod {}` to rotate their token.";
constexpr const char* ERR_USERMOD_MISSING     = "Error: user '{}' does not exist.";
constexpr const char* ERR_USERMOD_MISSING_HINT= "       Use `ragger useradd {}` to create them.";
constexpr const char* ERR_PASSWD_MISSING_HINT = "       Create them first: ragger useradd {}";
constexpr const char* ERR_UNKNOWN_USER        = "Error: cannot determine username";
constexpr const char* MSG_USER_ADDED          = "✓ User {} added";
constexpr const char* MSG_USER_REMOVED        = "✓ User {} removed";
constexpr const char* MSG_TOKEN_ROTATED       = "✓ Token rotated for {}";
constexpr const char* MSG_TOKEN_VALUE         = "Token: {}";
constexpr const char* MSG_TOKEN_SAVE_WARNING  = "Save this now — it will not be shown again.";
constexpr const char* MSG_PASSWORD_SET        = "✓ Password set for {}";
constexpr const char* MSG_PASSWORD_CLEARED    = "✓ Password cleared for {} (web-UI login disabled)";
constexpr const char* ERR_PASSWORDS_DIFFER    = "Error: passwords do not match";
constexpr const char* PROMPT_NEW_PASSWORD     = "New password (empty to clear): ";
constexpr const char* PROMPT_CONFIRM_PASSWORD = "Confirm password: ";

// --- Token bootstrap (add-self) ---
constexpr const char* MSG_TOKEN_CREATED       = "✓ Created ~/.ragger/token for {}";
constexpr const char* MSG_TOKEN_EXISTS        = "Token already exists for {}";
constexpr const char* MSG_YOUR_TOKEN          = "\nYour token: {}";
constexpr const char* MSG_TOKEN_USE_HINT      = "Use this in your client config (OpenClaw, Claude Desktop, etc).";
constexpr const char* MSG_TOKEN_FILE_HINT     = "Token file: ~/.ragger/token";
constexpr const char* MSG_USER_IN_DB          = "✓ User exists in database (id: {})";
constexpr const char* MSG_USER_REGISTERED     = "✓ Registered in database (user_id: {})";
constexpr const char* WARN_DB_DEFERRED        = "Warning: DB registration deferred ({})";

// --- Rebuild ---
constexpr const char* MSG_REBUILD_CONFIRM     = "This will re-embed all {} stored rows (turns, turn summaries, episodes, knowledge, documents). It's safe to run with the server up, but it blocks all other requests until it finishes — the server will appear to hang.";
constexpr const char* PROMPT_CONTINUE         = "Continue? [y/N] ";
constexpr const char* MSG_ABORTED             = "Aborted.";
constexpr const char* MSG_DB_BACKING_UP       = "Backing up database...";
constexpr const char* MSG_DB_BACKED_UP        = "Database backed up to: {}";
constexpr const char* WARN_BACKUP_FAILED      = "Warning: Failed to create backup: {}";
constexpr const char* MSG_EMBEDDINGS_REBUILT  = "✓ Embeddings rebuilt: {} rows";
// --- Import / embed warnings ---
constexpr const char* WARN_EMBED_SUBPROCESS   = "Warning: embed subprocess failed (attempt {}/{}); embedding skipped";
constexpr const char* WARN_IMPORT_EMBED_SKIPPED = "Warning: {}/{} chunks left unembedded (embed subprocess failed or timed out); re-import to retry";

// --- Summarizer service (daemon-resident turn and episode worker) -------------
constexpr const char* MSG_SUMMARIZER_START    = "[summarizer] catch-up queued {} turn(s), {} episode close(s)";
constexpr const char* MSG_SUMMARIZER_STOP     = "Summarizer stopped";
constexpr const char* MSG_SUMMARIZER_TURN_SUMMARY = "Turn summary written for session {} at {}";
constexpr const char* WARN_SUMMARIZER_TURN_SUMMARY = "Summarizer turn summary failed for turn_id {}: {}";
constexpr const char* WARN_SUMMARIZER_L3      = "[summarizer] episode catch-up failed: {}";
constexpr const char* MSG_SUMMARIZER_NO_ENDPOINT = "[summarizer] disabled: no inference endpoint configured";
constexpr const char* WARN_SUMMARY            = "Warning: summary generation failed: {}";
constexpr const char* WARN_SUMMARY_RETRY      = "Summary cut off at the token limit; retrying at {} sentences";
constexpr const char* PROMPT_RETRY_SHORTER    = "That was too long and was cut off. Summarize the same text again in at most {} sentences.";

// --- Generic CLI error wrapper ---
constexpr const char* ERR_INFERENCE           = "Error: {}";
constexpr const char* ERR_CLI                 = "Error: {}";

// --- Errors: config ---
constexpr const char* ERR_CONFIG_NOT_INIT     = "Config not initialized — call init_config() first";

// --- Errors: database ---
constexpr const char* ERR_SQLITE_OPEN         = "SQLite open failed: {}";
constexpr const char* ERR_FOREIGN_KEYS_OFF    = "SQLite foreign key enforcement is OFF on this connection (PRAGMA foreign_keys ignored) — refusing to run without the schema's integrity rules";
constexpr const char* ERR_SQL                 = "SQL error: {}";
constexpr const char* ERR_EMBED_UPDATE_FAILED = "embed_tables: UPDATE {} id {} failed: {}";
constexpr const char* ERR_EXPORT_SCAN_FAILED  = "export: scan of {} failed mid-read (rc={}): {}";
constexpr const char* ERR_STORE_FAILED        = "Failed to store: {}";

// X19: a decision must have a trigger, and the generic `store` verb
// can never carry one. One string for every surface (HTTP 400 body, MCP
// isError text, CLI error) — no per-surface variants.
constexpr const char* ERR_STORE_DECISION_REQUIRES_TRIGGER =
    "a decision requires a trigger: store does not accept category 'decision' "
    "— use the memory_decision verb (POST /decision)";

// --- Errors: embedder ---
constexpr const char* ERR_MODEL_NOT_FOUND     = "Model file not found: {}";
constexpr const char* ERR_TOKENIZER_NOT_FOUND = "Tokenizer file not found: {}";
constexpr const char* ERR_EMPTY_TOKENIZATION  = "Empty tokenization result";
constexpr const char* ERR_OUTPUT_SHAPE        = "Unexpected output shape from model";
constexpr const char* ERR_EMBEDDING_MISMATCH  = "Embedding model mismatch: database was built with '{}' but config specifies '{}'. Reorganise your models directory and run 'ragger re-embed' to re-encode.";
constexpr const char* ERR_VECTOR_TYPE_MISMATCH = "Vector dtype mismatch: database was built with '{}' embeddings but config specifies '{}'. Run 'ragger re-embed' to re-encode at the new precision.";
// Ragger-managed ONNX models live at ~/.ragger/models/<provider>/<model>/, so
// a valid internal model name is always "provider/model". These report a bad
// value; nothing repairs one by guessing a provider.
constexpr const char* ERR_EMBED_MODEL_NO_PROVIDER =
    "Embedding model '{}' has no provider. Ragger models live in "
    "~/.ragger/models/<provider>/<model>, so the name must be the full "
    "'provider/model' path (for example 'sentence-transformers/{}'). Pick one "
    "from the dashboard's Embedding panel, which only lists models it can "
    "find. Conversations are still being recorded, but nothing will be "
    "embedded and semantic search stays keyword-only until this is fixed.";
constexpr const char* ERR_EMBED_MODEL_UNUSABLE =
    "Embedding model '{}' could not be loaded from '{}': {}. Conversations are "
    "still being recorded, but nothing will be embedded and semantic search "
    "stays keyword-only until this is fixed. Choose a model in the dashboard's "
    "Embedding panel; rows stored meanwhile are embedded automatically once it "
    "works.";
constexpr const char* ERR_EMBED_NO_MODEL_BULK =
    "Refusing to re-encode embeddings: no usable embedding model is loaded. "
    "Fix the embedding model first — running now would erase every stored "
    "vector.";
constexpr const char* MSG_EMBED_MODEL_RECOVERED =
    "Embedding model '{}' loaded — semantic search re-enabled; backfilling "
    "rows stored while it was unavailable.";

// Agent-facing (MCP): the user is far more likely to hear about a problem
// from their assistant than to read a log file, so tool results carry it.
constexpr const char* MCP_WARN_NO_EMBEDDINGS =
    "[ragger] Embeddings are unavailable — the configured embedding model "
    "cannot be loaded. Conversations are still being recorded, but new entries "
    "are stored without embeddings and this search used keyword matching only, "
    "so results may be less relevant. Tell the user to open the Ragger "
    "dashboard and set a valid embedding model in the Embedding panel; stored "
    "entries will be embedded automatically once it is fixed.";

constexpr const char* ERR_DIMENSIONS_MISMATCH = "Vector length mismatch: database was built with {}-dim embeddings but config specifies {}. Run 'ragger re-embed' to re-encode at the new dimensions.";

// --- Errors: tokenizer wrapper ---
constexpr const char* ERR_TOKENIZER_OPEN      = "Failed to open tokenizer.json: {}";
constexpr const char* ERR_TOKENIZER_EMPTY     = "Empty tokenizer.json file: {}";
constexpr const char* ERR_TOKENIZER_CREATE    = "Failed to create tokenizer from JSON";
constexpr const char* ERR_TOKENIZER_NOT_INIT  = "Tokenizer not initialized";

// --- Help: main usage ---
constexpr const char* HELP_VERSION_HEADER     = "ragger {}";
constexpr const char* HELP_SCREEN             = R"(

Usage: ragger <command> [options] [args]
Commands:
  start              Start the background daemon (user LaunchAgent / systemd --user)
  stop               Stop the background daemon
  restart            Restart the background daemon
  status             Show daemon status
  serve              Run the server in the foreground (what the daemon invokes)
  search <query>     Search memories by meaning
  store <text>       Store a new memory
  decision <sub>      Curated decisions/lessons (see `ragger decision`
                     with no args for full option list)
                       add <text> [--status=current|provisional|pending] [--tags=a,b,c]
                       list [--status=current|provisional|pending|retired|superseded] [-n N]
                       set-status <decision_id> <status>
  count              Show number of stored memories
  config get|set     Read/change settings: config get -a [-j] | get <name> [-j]
                     | set <name> <value> (blank value = default)
  dashboard          Print the dashboard URL with access token (-b opens browser)
  import <file...>   Deprecated alias for import-docs (warns, same behavior)
  import-docs <file...>
                     Import markdown/text files (paragraph-aware chunking) → documents
                       --title <T>  --year <YYYY>  --tags a,b,c
  list-docs          List imported documents (id, chunks, year, title, path)
  delete-doc <id>    Delete an imported document and all its chunks. <id> is the
                     document index number, discoverable with `ragger list-docs`
  import-conversations <PATH> [--all]
                     Import Claude web/Claude Code/Telegram conversation history
                     (format auto-detected) into turns and knowledge (notes;
                     memories.json becomes a decision). See
                     `ragger import-conversations` with no args for full option
                     list.
                     Subcommand: import-conversations summaries <file...>
                       one note per file
  export <all|table> Dump database as SQL (like mysqldump)
                       -e, --embeddings  include embedding blobs
                       --output <file>   write to file instead of stdout
  mcp                Start MCP server (JSON-RPC over stdin/stdout)
  recipe [name]      List/inspect build_context recipes (interactive picker)
  housekeeping       Trigger housekeeping on running daemon
                     (supports --dry-run)
  reload-cache       Make the running daemon re-read its search caches from the DB
                     (done automatically after commands that may change the DB)
  reload             Reload config and search caches on running daemon (SIGHUP)
  re-embed <table|all> Re-encode embeddings for one table or all memories
                     (progress per table; tables: turns, knowledge, documents,
                     turn_summaries, episodes, or "all")
  reindex <table|all> Rebuild the custom text index (terms + TF-IDF)
                     tables: turns, knowledge, documents, turn_summaries,
                     episodes, sessions, or "all" ("all" also resets the
                     shared terms table + its id counter, clearing orphaned
                     terms)
  backfill <kind>    Repair/back-fill stored data (each kind supports --dry-run):
                     turn-summary-null        summarize turn_summaries rows with NULL text
                     turn-summary-empty       fill legacy '' rows whose turn has content
                     turn-summary-regenerate  re-summarize rows: --all (every row whose turn
                                    still has content), --model or --ids. Refuses with no
                                    filter. The recorded model is not a reliable filter —
                                    summary_model_id was only populated from 2026-12 — so
                                    --all is the selector for a prompt change. Rows marked
                                    'bad' (poison-abandoned turns) are never touched
                     episode-regenerate       re-summarize whole episodes from their current
                                    members: --all (every unlocked episode), --model (the
                                    episode's own summary model) or --ids. Refuses with no
                                    filter; locked and still-open episodes are always skipped. Run AFTER
                                    turn-summary-regenerate: an episode is summarized from
                                    its members, so rebuilding it over stale members just
                                    carries the old text up a layer
                     triggers       draft missing decision/insight triggers
                     stranded       attach turn-summary rows lying inside a closed episode span
                     session-names  draft titles for unnamed sessions
  backup             Safety snapshot of the database (sqlite3 online backup,
                     gzip -9) to a sibling memories_<local-ISO stamp>.db.gz, then
                     VACUUM the live DB in place. Always closes every open
                     turn and episode first (sessions stay open). The VACUUM
                     status is reported; a VACUUM failure does not fail the
                     backup.
                       --to <path>     Explicit target path (no .gz suffix)
  show-embedding-model  Show current embedding model info
  embed               Embed text from stdin, write JSON array to stdout
  help               Show this help
  version            Show version

Multi-user / bearer-token administration is not listed here and is not a
supported configuration; see docs/deployment.md if you need it.
Options:
)";

constexpr const char* VERSION_FORMAT          = "ragger {}\ncommit {}\nbuilt  {}";

// --- Command execution ---
constexpr const char* ERR_DAEMON_NOT_FOUND    = "Error: no running ragger daemon found";
constexpr const char* ERR_SIGNAL_FAILED       = "Error: failed to signal process: {}";
constexpr const char* MSG_CONFIG_RELOAD_OK    = "✓ Config reload triggered (pid {})";
constexpr const char* MSG_CACHE_RELOAD_OK     = "✓ Cache reload triggered (pid {})";
constexpr const char* MSG_CACHE_RELOADED      = "Reload: search caches dropped; they reload from the DB on next use";

// --- Config reload warnings ---
constexpr const char* WARN_CONFIG_RESTART     = " [WARN] Config reload: '{}' changed but requires restart";

// --- Server logging (user-facing strings in logger calls) ---
constexpr const char* MSG_WARMUP_EMBEDDING_CACHE = "Warmup: embedding cache loaded ({})";
constexpr const char* MSG_WARMUP_ERROR          = "Warmup: {}";
constexpr const char* MSG_PRELOADED_MODEL       = "Preloaded model: {}";
constexpr const char* MSG_MODEL_PRELOAD_SKIPPED = "Model preload skipped: {}";
constexpr const char* ERR_CLEANUP_DB            = "Cleanup failed for main DB: {}";
constexpr const char* MSG_HOUSEKEEPING_DISABLED = "Housekeeping: disabled (interval = 0)";
constexpr const char* MSG_HOUSEKEEPING_SIGNAL   = "Housekeeping triggered by signal";
constexpr const char* MSG_CONFIG_RELOADED_N     = "Config reloaded: {} value(s) changed";
constexpr const char* MSG_INFERENCE_CLIENT_OK   = "Inference client reloaded";
constexpr const char* ERR_INFERENCE_CLIENT_FAIL = "Inference client reload failed: {}";
constexpr const char* MSG_CONFIG_RELOADED_NONE  = "Config reloaded: no changes";
constexpr const char* MSG_INFERENCE_ENABLED     = "Inference: enabled ({} endpoint(s))";
constexpr const char* MSG_CREATED_USER          = "Created user: {} (id={})";
constexpr const char* MSG_SINGLE_USER_MODE      = "Single-user mode initialized";
constexpr const char* MSG_BIND_UNIX_SOCKET      = "Binding AF_UNIX socket: {}";
constexpr const char* ERR_LISTEN_UNIX           = "listen() on unix socket returned false: {} (errno={})";
constexpr const char* MSG_BIND_TCP              = "Binding TCP {}:{}";
constexpr const char* ERR_LISTEN_TCP            = "listen() on TCP returned false (errno={})";

// --- Server: debug HTTP logging ---
constexpr const char* DBG_HTTP                  = "{} {} {}";
constexpr const char* DBG_QUERY_LOG             = "query=\"{}\" results={} time={}ms";

// --- Server: HTTP response bodies ---
constexpr const char* HTTP_UNAUTHORIZED         = "Unauthorized";
constexpr const char* HTTP_MISSING_TEXT         = "Missing 'text' field";
constexpr const char* HTTP_MISSING_QUERY        = "Missing 'query' field";
constexpr const char* HTTP_MISSING_METADATA     = "Missing or invalid 'metadata' field";
constexpr const char* HTTP_JSON_ERROR           = "JSON error: {}";

// --- Server: startup/runtime ---
constexpr const char* MSG_HEALTH_CHECK_TCP      = "  Health check: curl http://{}/health";
constexpr const char* MSG_HEALTH_CHECK_UNIX     = "  Health check: curl --unix-socket {} http://localhost/health";
constexpr const char* MSG_TLS_ENABLED           = "Native TLS enabled (cert: {})";
constexpr const char* WARN_TLS_PARTIAL_CONFIG   = "[server] TLS misconfigured: only '{}' is set — both cert and key are required. Serving plain HTTP.";
constexpr const char* WARN_TLS_INVALID_CERT     = "TLS setup failed: could not load cert '{}' / key '{}'. Falling back to plain HTTP — fix the cert/key to enable TLS.";
constexpr const char* WARN_TLS_SETUP_FAILED     = "TLS setup failed: {}. Falling back to plain HTTP — fix the cert/key to enable TLS.";
constexpr const char* MSG_PID_FILE              = "PID file: {}";
constexpr const char* MSG_UNIX_CHMOD_TIMEOUT    = "Unix socket chmod 0600 timed out; check {}";

// --- Server: error logging ---
constexpr const char* ERR_ROUTE_FAILED          = "{} {} failed: {}";

// --- MCP ---
constexpr const char* ERR_MCP_TEXT_REQUIRED     = "Error: text parameter required";
constexpr const char* ERR_MCP_USER_REQUIRED     = "Error: user parameter required";
constexpr const char* ERR_MCP_QUERY_REQUIRED    = "Error: query parameter required";
constexpr const char* MSG_MCP_NO_RESULTS        = "No results found.";
constexpr const char* MSG_MCP_IGNORE_NON_JSON   = "[mcp] ignoring non-JSON input";
constexpr const char* ERR_MCP_METHOD_NOT_FOUND  = "Method not found: {}";

// --- Client errors ---
constexpr const char* ERR_CLIENT_STORE        = "Store failed: HTTP {}";
constexpr const char* ERR_CLIENT_SEARCH       = "Search failed: HTTP {}";
constexpr const char* ERR_CLIENT_COUNT        = "Count failed: HTTP {}";
constexpr const char* ERR_CLIENT_SEARCH_META  = "Search by metadata failed: HTTP {}";
constexpr const char* ERR_CLIENT_REGISTER     = "Register failed: HTTP {}";  // S12: register_user removed; constant kept for message-history continuity
constexpr const char* ERR_CLIENT_SOCKET       = "Failed to create socket: {}";
constexpr const char* ERR_CLIENT_CONNECT      = "Connection failed: {}";

// --- Inference errors ---
constexpr const char* ERR_CURL_INIT           = "Failed to initialize libcurl";
constexpr const char* ERR_HTTP_REQUEST        = "HTTP request failed: {}";
constexpr const char* ERR_INFERENCE_API       = "Inference API error {}: {}";
constexpr const char* ERR_PARSE_RESPONSE      = "Failed to parse response: {}";
constexpr const char* ERR_RESPONSE_TRUNCATED  = "Response cut off at the token limit (finish reason: {}); not used";
constexpr const char* ERR_UNKNOWN_ENDPOINT    = "Unknown endpoint: {}";
constexpr const char* ERR_NO_ENDPOINTS        = "No inference endpoints configured";
constexpr const char* ERR_ENGINE_UNREACHABLE  = "Inference engine not reachable at {}";
constexpr const char* ERR_MODEL_LOAD_TIMEOUT  = "Model {} load timed out (POST {})";
constexpr const char* ERR_MODEL_LOAD_FAILED   = "Failed to load model {} (POST {}: {})";

// --- Auth errors ---
constexpr const char* ERR_URANDOM_OPEN        = "Failed to open /dev/urandom";
constexpr const char* ERR_URANDOM_READ        = "Failed to read enough random bytes";
constexpr const char* ERR_TOKEN_WRITE         = "Failed to write token file: {}";
constexpr const char* ERR_RANDOM_BYTES        = "Failed to generate random bytes";
constexpr const char* ERR_RANDOM_SALT         = "Failed to generate random salt";
constexpr const char* ERR_PBKDF2              = "PBKDF2 failed";

// --- API format errors ---
constexpr const char* ERR_UNKNOWN_FORMAT      = "Unknown API format '{}'. No {}.json found in search dirs.";

// --- MCP errors ---
constexpr const char* ERR_MCP_UNKNOWN_TOOL    = "Unknown tool: {}";
constexpr const char* ERR_MCP_UNKNOWN_CONFIG_KEY = "Unknown config key: {}";

// --- Import / file errors ---
constexpr const char* ERR_FILE_NOT_FOUND      = "File not found: {}";
constexpr const char* ERR_USER_NOT_FOUND      = "User not found: {}";

// --- CLI option descriptions ---
constexpr const char* CLI_MIN_CHUNK_SIZE      = "Min chunk size for import";
constexpr const char* CLI_TITLE               = "Document title (import; default: filename)";
constexpr const char* CLI_YEAR                = "Document publish year (import)";
constexpr const char* CLI_TAGS                = "Document tags/subjects, comma-separated (import)";
constexpr const char* CLI_TRIGGER             =
    "decision add: the situation the decision applies to, phrased the way a "
    "future question would be asked (required)";
constexpr const char* CLI_YES                 = "Skip confirmation prompts (for scripting)";

// --- Main.cpp specific strings (useradd/userdel/add-self) ---
constexpr const char* MSG_EMBEDDING_DIMENSIONS  = "Dimensions: {}";
constexpr const char* MSG_EMBEDDING_MODEL_NAME  = "Model name: {}";
constexpr const char* MSG_EMBEDDING_PATH        = "Path: {}";
constexpr const char* MSG_EMBEDDING_PATH_DEFAULT= "(default)";
constexpr const char* MSG_HOUSEKEEPING_TRIGGERED= "Housekeeping triggered";

// --- Main.cpp specific (daemon control) ---
constexpr const char* ERR_PERMISSION_DENIED_SIGNAL= "Permission denied: cannot send signal to daemon process";

// ---- summarizer length budget ----------------------------------------------
// Kept next to the summarizer prompts below because the prompt wording and the
// length budget are chosen together: the round-2 prompts enforce length
// caller-side instead of asking for it in the text, so a prompt and its budget
// only make sense as a pair. SUMMARY_TARGET_PCT / SUMMARY_MAX_PCT are read by
// make_budget (summarizer.cpp); SUMMARY_ALARM_PCT and SUMMARY_MIN_WORDS are
// wired in by later steps.
// The minimum-words floor is 1, not 0 on purpose: 0 disables the floor, and a
// genuine one-word turn ("Pleasantries") should be stored as-is rather than
// summarized.
inline constexpr int SUMMARY_TARGET_PCT = 30;  // target summary length as % of source chars
inline constexpr int SUMMARY_MAX_PCT    = 70;  // hard cap as % of source chars
inline constexpr int SUMMARY_ALARM_PCT  = 10;  // below this the summary is suspected collapsed (P6 logs it)
inline constexpr int SUMMARY_MIN_WORDS  = 1;   // a source of at most this many words is copied verbatim, never sent to the model
// Retry after a truncated reply. The budget is otherwise never stated to the
// model (length is enforced caller-side), so retrying with a smaller
// max_tokens would only truncate sooner — the retry has to change the ASK.
// A sentence budget is the lever the model actually responds to; chars per
// sentence converts the character cap into one.
inline constexpr int SUMMARY_RETRY_SENT_CHARS = 120;  // ~chars per sentence
inline constexpr int SUMMARY_RETRY_MIN_SENT   = 2;
inline constexpr int SUMMARY_RETRY_MAX_SENT   = 12;

// ---- built-in summarizer prompts --------------------------------------------
// Model instructions for the four summarizer jobs. P3 retired the
// summarizer_*_prompt settings that used to override them: these constants are
// now the only source. They live here so all of Ragger's English text is in
// one place. A model usually understands English even when summarizing text in
// another language, but it may also answer in the language of the instruction.
// The prompts carry no placeholders — length is enforced caller-side. Written
// by a frontier model, not tuned to any particular local model: see
// docs/configuration.md.

// Turn summary. No placeholders: length is enforced caller-side, not asked
// for in the text, because the tested models ignored word and character
// targets outright (the budget lives in summarizer.cpp). No actor
// attribution: naming who said a thing produced confident wrong
// attributions, while omitting it cannot be wrong and the raw turns hold the
// exact wording; what survives is the *status* of an idea, which cannot be
// recovered without re-reading the whole exchange.
//
// Round-5 wording ("exemplar"), chosen from five InferLab rounds over 35 real
// turns at temperature 0, 3B Q6_K (runs/prompts-r3-turn, r4-turn, r5-turn).
// Every clause here is load-bearing, and each one is scar tissue from a
// measured failure of this model class:
//
//   "Begin with the subject" (round 2) came back as the literal words "The
//   subject is" in 94% of outputs. The embedder truncates at 128 tokens
//   (~500 characters), so a stock opening in every summary both wastes the
//   window and carries zero discriminating signal. Hence the explicit ban.
//
//   "a file, identifier, component, or decision" looks like filler but is
//   not: it gives the model an abstract target. Drop it and the model falls
//   back on copying the Example sentence as a template -- leakage went 1/35
//   to 9/35. It costs a tic ("A file named X...", 5/35, sometimes calling a
//   column a file), which is the cheaper of the two defects.
//
//   The Example teaches the opening SHAPE, which no abstract instruction
//   managed to convey; it cut the "A file named" tic from 16/35 to 5/35.
//   But examples LEAK: this one appears as invented content in 1/35
//   summaries, and a second example pushed that to 33/35. One example only,
//   and its wording must be harmless if it ever shows up verbatim.
//
//   Status vocabulary is two words, not three. A plain declarative already
//   asserts that a thing is so, and "proposed" already implies "not
//   adopted", so marking the default case is pure filler: the round-3
//   wording "Say whether something was decided, proposed, or rejected"
//   produced 21 limp "was decided" tags and zero useful ones. Marking only
//   the exception retained MORE content (+6.9 pts). The clause cannot be
//   dropped, though -- without it the model states proposals as shipped
//   fact ("model_id contains two values" for a change that was only
//   suggested), which is the one failure mode worse than wordiness.
//
// The runner-up, "minimal", is this prompt with the Example sentence removed
// and no other change:
//
//   "Summarize the following text. Open the first sentence with the main
//   thing itself - a file, identifier, component, or decision. Never open
//   with a phrase about the text, such as \"The subject is\", \"This
//   summary\", or \"The discussion\". Retain specific information: file
//   names, identifiers, numbers, and decisions. Write outcomes that are in
//   force as plain statements. Use the word proposed or rejected only where
//   it applies. Stay in third person. Do not invent anything."
//
// It scored slightly higher on identifier retention (54% vs 51%, a tie:
// +2.9 pts [-3.0,+10.1]) and leaks nothing, but misclassifies things as
// files in 16/35 outputs instead of 5/35. Swap to it if example leakage ever
// matters more than false "A file named" openings; the two were chosen on
// defect counts, not on retention, which could not separate them.
inline constexpr std::string_view PROMPT_TURN_SUMMARY =
"Summarize the following text. Open the first sentence with the main "
    "thing itself - a file, identifier, component, or decision - naming "
    "it exactly as the text names it. Never open with a phrase about the "
    "text, such as \"The subject is\", \"This summary\", or \"The "
    "discussion\". Retain specific information: file names, identifiers, "
    "numbers, and decisions. Write outcomes that are in force as plain "
    "statements. Use the word proposed or rejected only where it "
    "applies. Stay in third person. Do not invent anything.";

// Episode summary. No placeholders (same caller-side length rule as the turn
// summary). An episode is an index into its member turn summaries, so it
// carries enough hooks to decide whether to open them, and no more. The
// particulars deliberately live one level down: a reader who needs the file
// name reads the turn summary the episode pointed them at.
//
// Round-8 wording, measured over three rounds against 35 multi-member episodes
// built from rebuilt turn summaries (runs/prompts-r6/r7/r8-episode). Scored on
// MEMBER COVERAGE, not identifier retention: for each member, the words unique
// to it within its episode, counted covered if the summary uses one. Identifier
// retention is the wrong metric here and would rank these backwards, because
// keeping file names is the failure mode, not the goal.
//
// Three results shaped this text, and two of them contradict what the turn
// round concluded -- do not port turn findings here without re-measuring:
//
//   NO EXAMPLE. The turn prompt keeps one because it cut false "A file named"
//   openings 16/35 -> 5/35. On episodes the same construct bought nothing
//   (coverage -2.5 pts, CI crossing zero; "A file named" only 2/35 without it)
//   and leaked into 11/35 outputs as fabricated fact -- an episode opening
//   "The export tool was rewritten; a nightly run was proposed" about a corpus
//   containing neither. Abstract input makes the model lean on an example far
//   harder than raw turns do. An example earns its place per prompt, not once.
//
//   THE LENGTH BUDGET IS THE ONLY THING THAT REMOVES DETAIL. Told to leave out
//   file names and numbers, the model emitted MORE identifiers than the control
//   (220 vs 156). Five sentences halved that to ~101. A category cannot be
//   suppressed by instruction; the model drops detail only when it runs out of
//   room. This is also what finally cleared the length cap: 3/35 over it here
//   against 20/35 for the best round-3 candidate.
//
//   FIVE SENTENCES IS THE KNEE. Coverage by budget: four 75%, five 81%, six
//   82% (+0.7, ns). Six buys nothing and costs length and identifiers.
//
// The "leave out file names, identifiers, and numbers" clause stays even though
// it does not do what it says. Deleting it cost 8 points of coverage (ns, CI
// [-17.5, +1.5]) and RAISED identifiers slightly: it fails to suppress
// particulars but does steer the model toward topic-level content. Kept on the
// direction of the effect, not on significance -- re-test it if the model
// changes.
//
// Known structural limit, not fixable by wording: half of all episodes have a
// single member turn summary, so they are a summary of a summary with nothing
// left to compress. Those should reuse the member text rather than call the
// model at all. See the no-attribution reasoning on PROMPT_TURN_SUMMARY, which
// still applies.
inline constexpr std::string_view PROMPT_EPISODE_SUMMARY =
"Summarize the following text. Open the first sentence with the main "
    "thing itself - a topic, component, or decision. Never open with a "
    "phrase about the text, such as \"The subject is\", \"This summary\", or "
    "\"The discussion\". Name what was worked on and what came of it, not "
    "the particulars: leave out file names, identifiers, and numbers. "
    "Bring out the points that matter, merging related ones; never write "
    "one sentence per item and never repeat a point. Write "
    "outcomes that are in force as plain statements. Use the word "
    "proposed or rejected only where it applies. Stay in third person. "
    "Do not invent anything.";

// Session title. No placeholders: the length is stated in the text.
inline constexpr std::string_view PROMPT_SESSION_TITLE =
    "Name this conversation session from the summaries below. Reply with "
    "the title only: 3 to 8 words, the main topic, in the style of a "
    "file name or a heading. No quotes, no trailing punctuation, no "
    "sentence, no \"Discussion of…\".";

// Knowledge trigger. No placeholders.
inline constexpr std::string_view PROMPT_KNOWLEDGE_TRIGGER =
    "Write a TRIGGER for the stored memory below: one short line, phrased "
    "as the question someone would ask, or the situation they'd be in, when "
    "this memory should come back up. Use the words a future asker would "
    "use, not the memory's own wording where they differ. Do not state the "
    "decision or its answer. Example: for \"Use unix socket for the daemon "
    "API, not TCP\" the trigger is \"How should clients connect to the Ragger "
    "daemon?\" Output the line only: no quotes, no prefix.";

// =====================================================================
// Config schema — single source of truth for CLI + dashboard.
// One entry per user-editable setting. See config_schema.h for field
// meanings. Keys match the DB `settings` rows and the Config struct.
// Sections drive the dashboard's left-hand tabs (server, embedding,
// search, summarizer, logging, housekeeping, import).
// The size comes from the initializer list (std::to_array), so a stale
// element count can never leave value-initialized blank entries that
// GET /config / MCP get_config / `config get -a` would serve (C2).
// =====================================================================
inline constexpr auto kConfigSchema = std::to_array<ConfigMeta>({
    // ---- server ----
    {"socket_enable", "server", "Socket Enable", CfgType::Boolean, CfgEdit::RestartRequired,
     "true", "",
     "Unix domain socket at ~/.ragger/ragger.sock. If disabled and no TCP bind is set, the daemon falls back to 127.0.0.1 so there is always at least one listener."},
    {"tcp_enable", "server", "TCP Enable", CfgType::Boolean, CfgEdit::RestartRequired,
     "true", "",
     "TCP listener on bind_address:port. If disabled and socket is also disabled, the daemon forces TCP on as a fallback."},
    {"bind", "server", "TCP Bind Address", CfgType::String, CfgEdit::RestartRequired,
     "127.0.0.1", "",
     "TCP bind address. Empty = no TCP listener. Both socket and TCP can run at once. A malformed value is a startup error."},
    {"port", "server", "TCP Port", CfgType::Integer, CfgEdit::Locked,
     "8432", "",
     "The port the running daemon is bound to. Read-only — set 'Desired Port' and restart to change it."},
    {"desired_port", "server", "Desired Port", CfgType::Integer, CfgEdit::RestartRequired,
     "", "",
     "The TCP port to bind on the next restart. When it differs from the running port the Server tab shows 'restart required'. Any restart (dashboard, service manager, or 'ragger serve') adopts it."},
    {"server_name", "server", "Server Name", CfgType::String, CfgEdit::RestartRequired,
     "ragger", "",
     "Name sent in the HTTP 'Server' response header. Cosmetic only — does not affect binding, routing, or DNS/mDNS resolution."},
    {"cert", "server", "TLS Certificate", CfgType::Path, CfgEdit::RestartRequired,
     "", "",
     "TLS certificate chain (PEM). Only relevant when exposing Ragger beyond localhost. Both cert and key must be set to enable HTTPS; leave both unset for plain HTTP."},
    {"key", "server", "TLS Private Key", CfgType::Path, CfgEdit::RestartRequired,
     "", "",
     "TLS private key (PEM). Paired with the TLS certificate."},
    {"capture_turns", "server", "Capture Turns", CfgType::Boolean, CfgEdit::Live,
     "true", "",
     "Accept agent-pushed turns (capture_turn tool / POST /turn) into the turns table. Agent-driven search/store are always available regardless."},
    {"build_context", "server", "Build Context", CfgType::Boolean, CfgEdit::Live,
     "false", "",
     "Enable the build_context entry point (GET /session/<id>) to assemble a session's turns into a context payload. Only meaningful when capture_turns is also true.",
     false, "capture_turns"},
    {"auto_recall", "server", "Auto Recall", CfgType::Boolean, CfgEdit::Live,
     "true", "",
     "Hint served to agent-framework plugins: when true, they may prefetch memories and inject a memory-context block into prompts. The daemon does no injection itself. Independent of Capture Turns."},
    {"auto_recall_mode", "server", "Auto Recall Mode", CfgType::Enum, CfgEdit::Live,
     "decisions", "decisions,flat",
     "What plugins inject when Auto Recall is on: decisions = active decisions matched to the prompt (by their triggers); flat = the legacy flat search over all memories."},
    {"auto_recall_min_similarity", "server", "Auto Recall Min Similarity", CfgType::Float, CfgEdit::Live,
     "0.30", "",
     "Minimum vector similarity (raw cosine, 0-1) for a memory to be injected by auto-recall. Calibrated for the current embedding model: re-measure after changing the embedder. 0 = inject the top results regardless."},
    {"default_recipe", "server", "Default Recipe", CfgType::String, CfgEdit::Live,
     "natural_fading", "",
     "Recipe name applied when the caller doesn't specify one. Recipes are loaded from ~/.ragger/recipes."},

    // ---- embedding (+ embed subprocess) ----
    // Current identity: what the stored vectors ARE. Read-only display; the
    // drift guard / rebuild owns these. Editing happens on the desired_* keys.
    {"embedding_model", "embedding", "Current Model", CfgType::String, CfgEdit::Locked,
     "sentence-transformers/all-MiniLM-L12-v2", "",
     "The embedding model the stored vectors were built with. Read-only — change the desired model below and re-embed to switch."},
    {"embedding_engine", "embedding", "Current Engine", CfgType::Enum, CfgEdit::Locked,
     "internal", "internal,external",
     "Embedding engine the stored vectors were built with. Read-only — change the desired engine below."},
    {"embedding_dimensions", "embedding", "Current Dimensions", CfgType::Integer, CfgEdit::Locked,
     "384", "",
     "Vector dimensionality of the stored vectors. Read-only; model-determined."},
    {"embedding_vector_type", "embedding", "Current Vector Type", CfgType::Enum, CfgEdit::Locked,
     "f16", "f32,f16,bf16,int8",
     "On-disk precision of the stored vectors. Read-only. In-memory math is always f32; this only affects the stored blob. f32=lossless (4B/dim); f16=IEEE half (2B/dim); bf16=bfloat16, f32's range with less mantissa (2B/dim); int8=symmetric per-vector quantization (1B/dim)."},
    // Engine selection: internal (ONNX) or external (remote /v1/embeddings).
    {"desired_embedding_engine", "embedding", "Desired Engine", CfgType::Enum, CfgEdit::RebuildRequired,
     "", "internal,external",
     "Target engine. 'internal' runs ONNX models locally; 'external' calls a remote OpenAI-compatible /v1/embeddings endpoint."},
    // Model selection (internal = local ONNX, external = remote model name).
    {"desired_embedding_model", "embedding", "Desired Model", CfgType::Enum, CfgEdit::RebuildRequired,
     "", "",
     "The embedding model to switch to. Choices come from ~/.ragger/models/. Changing this stages a re-embed; nothing happens until you update. Models marked 'tested' are the ones this engine has been run with — prefer them. Anything else is untested: the internal engine always sends three ONNX inputs (input_ids, attention_mask, token_type_ids) and always mean-pools, so a model that expects CLS pooling (BGE), a different architecture (nomic), or query/passage prefixes (E5) will return well-formed but wrong vectors instead of reporting an error. Use the external engine for those."},
    {"embedding_external_model", "embedding", "External Model", CfgType::String, CfgEdit::RebuildRequired,
     "", "",
     "Model name served by the external embedding endpoint."},
    // Type and dimensions.
    {"desired_embedding_vector_type", "embedding", "Desired Vector Type", CfgType::Enum, CfgEdit::RebuildRequired,
     "", "f32,f16,bf16,int8",
     "Target on-disk vector precision. f32 (lossless, 4B/dim), f16 (half, 2B/dim), bf16 (bfloat16, 2B/dim), or int8 (quantized, 1B/dim). Changing this stages a re-embed; run 'Update now' or ragger re-embed to re-encode at the new precision."},
    {"desired_embedding_dimensions", "embedding", "Desired Dimensions", CfgType::Integer, CfgEdit::RebuildRequired,
     "", "",
     "Target vector dimensionality. Model-determined; usually leave as the model's native size. The field will not be editable if only one dimension value is available."},
    // External connection details (shown only when engine=external).
    {"embedding_external_host", "embedding", "External Host", CfgType::String, CfgEdit::RebuildRequired,
     "", "",
     "IP address or hostname of the external embedding server."},
    {"embedding_external_port", "embedding", "External Port", CfgType::Integer, CfgEdit::RebuildRequired,
     "0", "",
     "Port of the external embedding server."},
    {"embedding_api_key_env", "embedding", "API Key Variable", CfgType::String, CfgEdit::RestartRequired,
     "RAGGER_EMBEDDING_API_KEY", "",
     "NAME of the environment variable that holds the embedding endpoint's API key (never the key itself). Also published to the database's semqlite_config so SemanticSQLite reads the same variable. A daemon started by launchd does not inherit your shell environment: set the variable in the launchd plist."},
    // Embedding tweaks (always visible).

    // ---- search ----
    {"default_limit", "search", "Default Limit", CfgType::Integer, CfgEdit::Live,
     "5", "",
     "Number of search results returned by default."},
    {"default_min_score", "search", "Default Min Score", CfgType::Float, CfgEdit::Live,
     "0.4", "",
     "Minimum similarity score for results (0.0 - 1.0)."},
    {"decision_supersede_threshold", "search", "Supersede Hint Threshold", CfgType::Float, CfgEdit::Live,
     "0.8", "",
     "When storing a decision, other active decisions whose embedding similarity to it reaches this value (0.0 - 1.0) are returned as possible_supersedes hints. Flag only — nothing is merged or changed."},
    {"fts_weight", "search", "FTS Weight", CfgType::Float, CfgEdit::Live,
     "4", "",
     "Weight for keyword matching. Weights are ratios and need not sum to 1.0 (\"3 and 7\" == \"0.3 and 0.7\")."},
    {"vector_weight", "search", "Vector Weight", CfgType::Float, CfgEdit::Live,
     "8", "",
     "Weight for semantic (vector) similarity."},
    {"fts_w_unigram", "search", "FTS Unigram Weight", CfgType::Float, CfgEdit::Live,
     "0.3", "",
     "TF-IDF weight for single-word (unigram) term matches in the custom text index."},
    {"fts_w_bigram", "search", "FTS Bigram Weight", CfgType::Float, CfgEdit::Live,
     "0.7", "",
     "TF-IDF weight for adjacent-word-pair (bigram) term matches in the custom text index."},
    {"fts_w_metaphone", "search", "FTS Metaphone Weight", CfgType::Float, CfgEdit::Live,
     "1", "",
     "Weight applied to phonetic (Double Metaphone) term matches relative to exact stemmed-literal matches. 0 disables phonetic matching; 1 treats it as equal to literal."},

    // ---- summarizer ----
    {"summarizer_model", "summarizer", "Model", CfgType::String, CfgEdit::Live,
     "qwen3-4b-instruct-2507", "",
     "Model used for turn and episode summarization."},
    {"summarizer_api_url", "summarizer", "API URL", CfgType::String, CfgEdit::Live,
     "http://localhost:1234/v1", "",
     "Inference endpoint. Default follows the LM Studio convention."},
    {"summarizer_api_key_env", "summarizer", "API Key Variable", CfgType::String, CfgEdit::Live,
     "RAGGER_SUMMARIZER_API_KEY", "",
     "NAME of the environment variable that holds the summarizer endpoint's API key, if it needs one (never the key itself). A daemon started by launchd does not inherit your shell environment: set the variable in the launchd plist."},
    // ---- logging ----
    {"log_level", "logging", "Log Level", CfgType::Enum, CfgEdit::RestartRequired,
     "warn", "trace,debug,info,warn,error,critical",
     "Verbosity of the single activity log. Everything (query/HTTP/MCP/general) goes to one log."},
    {"log_max_size_mb", "logging", "Log Max Size (MB)", CfgType::Integer, CfgEdit::RestartRequired,
     "1", "",
     "Rotate activity.log once it reaches this size (MB). 0 disables size-based rotation. Built in — no external tool or root needed."},
    {"log_max_age_days", "logging", "Log Max Age (days)", CfgType::Integer, CfgEdit::RestartRequired,
     "14", "",
     "Delete rotated backups older than this many days. Never touches the live log. 0 disables age-based cleanup."},

    // ---- housekeeping ----
    {"housekeeping_interval", "housekeeping", "Housekeeping Interval (sec)", CfgType::Integer, CfgEdit::Live,
     "60", "",
     "Seconds between housekeeping passes (0 disables; values <10 clamp to 10)."},
    {"episode_idle_minutes", "housekeeping", "Episode Idle Minutes", CfgType::Integer, CfgEdit::Live,
     "50", "",
     "Idle gap in minutes that closes an episode of work within a session. A positive integer; the dashboard offers it as named work-pace presets."},
    {"turn_soft_close_minutes", "housekeeping", "Turn Soft Close Minutes", CfgType::Integer, CfgEdit::Live,
     "10", "",
     "Minutes of silence after which an open turn is built from its messages so summaries and episodes can proceed. The messages are kept until the turn is closed for certain (next user message, manual compaction, session end). Keep this below Episode Idle Minutes."},
    {"manual_compaction_wait_seconds", "housekeeping", "Manual Compaction Wait (seconds)", CfgType::Integer, CfgEdit::Live,
     "300", "",
     "How long a manual compaction waits for the summarizer to summarize the newest turns and close the open episode before it builds the context with whatever exists."},
    {"episode_threshold", "housekeeping", "Episode Topic Threshold", CfgType::Float, CfgEdit::Live,
     "0.2", "",
     "Similarity below which a change of subject starts a new episode: the boundary fires when avg(turn_sim, summary_sim) <= this. An idle gap of Episode Idle Minutes also starts one, independently. This value is specific to the embedding model in use - cosine scales differ between models, so set it from a percentile of this corpus's own adjacent-turn similarities rather than copying a number from another model."},
    {"catch_up_batch_size", "housekeeping", "Catch-up Batch Size", CfgType::Integer, CfgEdit::Live,
     "8", "",
     "Per-tick cap on unsummarized turns / episode closes enqueued at once. Keeps a manual resummarize to a small deliberate slice per tick."},
    {"max_turn_failures", "housekeeping", "Max Turn Failures", CfgType::Integer, CfgEdit::Live,
     "3", "",
     "Consecutive inference failures on a single turn before marking it 'bad' and removing it from the unsummarized queue. 0 = retry forever (old behaviour)."},

    // ---- import (+ paths) ----
    {"minimum_chunk_size", "import", "Minimum Chunk Size", CfgType::Integer, CfgEdit::Live,
     "300", "",
     "Minimum size of an imported document chunk."},
    {"normalize_home", "import", "Normalize Home", CfgType::Boolean, CfgEdit::Live,
     "true", "",
     "Replace /Users/<you> or /home/<user> with ~ in stored paths."},
});

inline std::span<const ConfigMeta> config_schema() {
    return {kConfigSchema.data(), kConfigSchema.size()};
}

inline const ConfigMeta* config_meta(std::string_view key) {
    for (const auto& m : kConfigSchema)
        if (m.key == key) return &m;
    return nullptr;
}

// =====================================================================
// v0.16 FTS Number/Symbol Replacement Map (for step 4 tokenizer)
// =====================================================================

/**
 * SMALL_NUMBER_WORDS: Convert small standalone numbers (0-12) to their word
 * forms. Improves search: "I have 3 cats" becomes "I have three cats" ->
 * searchable as text. Capped at twelve because 13+ are compound words
 * (thirteen, twenty-one, ...) built from smaller parts rather than atomic
 * vocabulary — spelling those out is a distinct, more involved problem
 * (and multi-digit numbers already read fine as literal numeric tokens).
 */
inline constexpr std::array<std::pair<std::string_view, std::string_view>, 13> SMALL_NUMBER_WORDS = {{
    {"0", "zero"},
    {"1", "one"},
    {"2", "two"},
    {"3", "three"},
    {"4", "four"},
    {"5", "five"},
    {"6", "six"},
    {"7", "seven"},
    {"8", "eight"},
    {"9", "nine"},
    {"10", "ten"},
    {"11", "eleven"},
    {"12", "twelve"},
}};

/**
 * MATH_SYMBOLS: Convert mathematical/comparison operators to words.
 * Maps as people write them out: + → plus, ± → plus or minus, - → minus, = → equals,
 * ≠ → not equal to, ≈ → approximately equal to
 * Enables: "x+5=10" → "x plus five equals ten" (searchable)
 * Note: Multi-word replacements are space-separated and will be split into individual tokens.
 */
inline constexpr std::array<std::pair<std::string_view, std::string_view>, 6> MATH_SYMBOLS = {{
    {"+", "plus"},
    {"\xC2\xB1", "plus or minus"},  // UTF-8 plus-minus (±, U+00B1: C2 B1)
    {"=", "equals"},
    {"\xE2\x89\xA0", "not equal to"},  // UTF-8 not-equals (≠, U+2260: E2 89 A0)
    {"\xE2\x89\x88", "approximately equal to"},  // UTF-8 approx-equals (≈, U+2248: E2 89 88)
    {"\xE2\x88\x92", "minus"},  // UTF-8 minus (−, U+2212: E2 88 92)
}};

/**
 * CONTRACTIONS_N_T: map n't contractions directly to "not".
 * 
 * Rationale: The auxiliary verb (is, are, do, etc.) would drop as a unigram
 * stopword anyway (they're all in STOPWORDS_UNIGRAM). So we skip the 
 * intermediate step and replace the contraction directly with "not".
 * Result is identical: the negation signal survives for bigram formation.
 * 
 * Example: "isn't" → "not" (simpler than "isn't" → {"is", "not"} → "not" survives)
 * Final bigram: "not_good" (same as the multi-step expansion approach).
 */
inline constexpr std::array<std::pair<std::string_view, std::string_view>, 15> CONTRACTIONS_N_T = {{
    {"isn't", "not"},
    {"aren't", "not"},
    {"wasn't", "not"},
    {"weren't", "not"},
    {"don't", "not"},
    {"doesn't", "not"},
    {"didn't", "not"},
    {"can't", "not"},
    {"couldn't", "not"},
    {"won't", "not"},
    {"wouldn't", "not"},
    {"shouldn't", "not"},
    {"hasn't", "not"},
    {"haven't", "not"},
    {"mustn't", "not"},
}};

/**
 * CONTRACTIONS_OTHER: expand common non-negating contractions.
 * Optional; focus on n't first, then add these if needed.
 * Examples: "it's" → {"it", "is"}, "I'm" → {"i", "am"}
 * 
 * NOT YET IMPLEMENTED: can be added per Reid's preference.
 */
// Future: {"it's", {"it", "is"}}, {"we'll", {"it", "will"}}, etc.

// =====================================================================
// Recommended summarizer models
// =====================================================================

/**
 * RECOMMENDED_SUMMARIZER_MODELS: Suggested, not enforced: the dashboard
 * offers these (served on the summarizer_model config entry as `options`,
 * rendered as a <datalist>) and still accepts any model name the user
 * types. These two are the only models measured on this corpus — do not
 * add others.
 */
inline constexpr std::array<std::string_view, 2> RECOMMENDED_SUMMARIZER_MODELS = {{
    "qwen3-4b-instruct-2507",  // default; best measured coverage, ~4.3 GB
    "llama-3.2-3b-instruct",   // lighter, ~2.6 GB
}};

/**
 * RECOMMENDED_EMBEDDING_MODELS: the embedding models that have actually been
 * run through this loader. The dashboard marks these in the Desired Model
 * list; every other discovered model stays selectable and unmarked.
 *
 * The internal engine is not general: it feeds ONNX exactly three inputs
 * (input_ids, attention_mask, token_type_ids), mean-pools over the attention
 * mask and L2-normalizes. A model that pools differently does NOT fail — it
 * returns well-formed vectors that encode the wrong thing, so the mistake
 * only shows up later as poor recall. Hence a tested list rather than a
 * capability check: add a model here only after running it.
 */
inline constexpr std::array<std::string_view, 2> RECOMMENDED_EMBEDDING_MODELS = {{
    "sentence-transformers/all-MiniLM-L12-v2",  // default; 384-dim, 512-token window
    "sentence-transformers/all-MiniLM-L6-v2",   // same geometry, fewer layers, faster
}};

} // namespace ragger::lang
