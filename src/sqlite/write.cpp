#include "sqlite/backend_impl.h"
#include "store_kind.h"
#include "embedder.h"
#include "config.h"
#include "lang.h"
#include "message_archive.h"
#include "util/fs.h"
#include "util/time.h"
#include "Logger.h"


#include <chrono>
#include <cstdlib>
#include <regex>

namespace ragger::sqlite {

using json = nlohmann::json;
namespace fs = std::filesystem;

// Build the tags string from a metadata JSON object. Accepts metadata["tags"]
// as a comma-separated string or a JSON array. `keep`/`bad` flag fields are
// folded in (they protect a row from deletion / mark it as low-quality).
static std::string tags_from_metadata(const json& metadata) {
    std::string tags_str;
    if (metadata.contains("tags")) {
        const auto& tv = metadata["tags"];
        if (tv.is_array()) {
            for (size_t i = 0; i < tv.size(); ++i) {
                if (i > 0) tags_str += ",";
                tags_str += tv[i].get<std::string>();
            }
        } else if (tv.is_string()) {
            tags_str = tv.get<std::string>();
        }
    }
    if (metadata.value("keep", false) &&
        tags_str.find("keep") == std::string::npos)
        tags_str += (tags_str.empty() ? "" : ",") + std::string("keep");
    if (metadata.value("bad", false) &&
        tags_str.find("bad") == std::string::npos)
        tags_str += (tags_str.empty() ? "" : ",") + std::string("bad");
    return tags_str;
}



    // ---- path normalization -------------------------------------------
    std::string Backend::Impl::normalize_path(const std::string& text) {
        if (!config().normalize_home_path) return text;
        std::string home = home_dir();
        if (home.empty()) return text;
        std::string prefix = home + "/";
        std::string out = text;
        size_t pos = 0;
        while ((pos = out.find(prefix, pos)) != std::string::npos) {
            out.replace(pos, prefix.size(), "~/");
            pos += 2;
        }
        return out;
    }


    // Strip a leading "Decision #NNN", "Design Decision #NNN", or
    // "Decision Log #NNN" label (optionally with a "(context)" aside
    // and/or the word "Logged") from decision text, e.g.
    // "Decision #122 (Vienna, June 2026): Ragger adds ..." ->
    // "Ragger adds ...". The row's own decision_id + created_at already
    // carry this information — a hand/agent-authored numeric label baked
    // into the text is pure duplication that dilutes embedding/FTS search
    // (and drifts out of sync with the real decision_id over time).
    // Markdown emphasis markers ("**"/"*") wrapping the label are also
    // consumed. No-op if the text doesn't start with this pattern.
    std::string Backend::Impl::strip_decision_number_prefix(const std::string& text) {
        // Fast reject (review 3C): the pattern is anchored, so a match
        // requires the first non-whitespace token (after at most two '*')
        // to begin with "Decision" or "Design" (case-insensitive). Most
        // stored texts don't — skip the regex engine for them.
        {
            size_t i = 0;
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t' ||
                                       text[i] == '\n' || text[i] == '\r'))
                ++i;
            for (size_t stars = 0; i < text.size() && text[i] == '*' && stars < 2;
                 ++i, ++stars) {}
            auto ci_at = [&text](size_t at, const char* word) {
                for (const char* w = word; *w; ++w, ++at) {
                    if (at >= text.size()) return false;
                    char c = text[at];
                    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
                    if (c != *w) return false;
                }
                return true;
            };
            if (!ci_at(i, "decision") && !ci_at(i, "design"))
                return text;
        }
        static const std::regex prefix_re(
            R"(^\s*\*{0,2}(?:Design\s+)?Decision(?:\s+Log)?\s*#\d+\s*)"
            R"((?:Logged)?\s*(?:\([^)]*\))?\s*\*{0,2}\s*:\s*\*{0,2}\s*)",
            std::regex::icase);
        std::smatch m;
        if (!std::regex_search(text, m, prefix_re) || m.position(0) != 0)
            return text;
        std::string out = text.substr(m.length(0));
        // If the consumed prefix opened with "**"/"*" (bold/italic wrapping
        // the whole label), the matching close marker sits at the very end
        // of the string, past what the prefix regex could reach — trim it
        // too so we don't leave a dangling "**"/"*" behind.
        std::string opened = m.str(0);
        size_t nstars = 0;
        for (char c : opened) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
            if (c == '*') { ++nstars; continue; }
            break;
        }
        if (nstars > 0) {
            while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
                out.pop_back();
            size_t trailing = 0;
            for (size_t i = out.size(); i > 0 && out[i - 1] == '*'; --i) ++trailing;
            if (trailing >= nstars) out.erase(out.size() - nstars);
        }
        return out;
    }


    // ---- public API ---------------------------------------------------

    // v2: the generic store API (behind /store, MCP `store`, CLI `ragger
    // store`). PHASE8: it writes a knowledge row of kind='note' — the
    // summaries table is gone. Caller fields map onto the note:
    //   status   <- metadata["status"] (default current; must be creatable)
    //   tags     <- metadata["tags"] (+ keep/bad flag folding, as ever)
    //   level    <- metadata["level"]: the column no longer exists, but
    //               nothing a caller sent is discarded — a level other than
    //               "note" is appended as a `level:<value>` tag
    //   created  <- metadata["timestamp"] (historical imports)
    //   session  <- metadata["session"] GUID, lookup only (unknown -> NULL)
    //   model    <- metadata["model"]
    // The returned id is a knowledge_id (string, as before).
    void Backend::Impl::validate_creatable_status(const std::string& status) {
        if (!status::is_in(status::kCreatable, status))
            throw std::invalid_argument(
                "status must be one of: current, provisional, pending");
    }


    // PHASE9B step 6: store() is the ONE implementation of the `store` verb
    // for both transports. X19: metadata.category == "decision" (the
    // single rule, store_kind_for) is now REJECTED — a decision must carry a
    // trigger and this verb can never supply one, so the trigger-bearing
    // decision verb (memory_decision / POST /decision) is the only way to
    // write kind='decision'. The legacy store_decision wrapper stays for the
    // importers. Everything else (status validation, tags, session lookup,
    // model, transaction, indexing) is shared.
    std::string Backend::Impl::store(const std::string& raw_text, json metadata, bool defer_embedding) {
        if (metadata.is_null()) metadata = json::object();

        const std::string kind(store_kind_for(metadata));
        // Before any embedding, before any write: the request is invalid at
        // the verb level whatever the other fields say.
        if (kind == "decision")
            throw std::invalid_argument(std::string(lang::ERR_STORE_DECISION_REQUIRES_TRIGGER));

        std::string status = metadata.value("status", std::string("current"));
        validate_creatable_status(status);

        // tags: accept a JSON array or a plain string. `keep`/`bad` are
        // flag-tags folded into the tags column — the hard-delete paths that
        // honoured "keep" were removed (LR S58); the tag itself is kept.
        std::string tags_str = tags_from_metadata(metadata);
        const std::string level = metadata.value("level", std::string());
        if (!level.empty() && level != "note") {
            if (!tags_str.empty()) tags_str += ",";
            tags_str += "level:" + level;
        }

        // Optional historical timestamp override (imports of past
        // conversations). Must be an ISO-8601 UTC string; else falls to now.
        std::string ts_override;
        if (metadata.contains("timestamp") && metadata["timestamp"].is_string())
            ts_override = metadata["timestamp"].get<std::string>();

        // Session provenance by GUID, lookup only — never create a session
        // from here (same rule as store_knowledge).
        std::optional<int> session_id;
        const std::string guid = metadata.value("session", std::string());
        if (!guid.empty())
            session_id = find_session(guid);

        std::string text = (kind == "decision")
            ? normalize_path(strip_decision_number_prefix(raw_text))
            : normalize_path(raw_text);
        if (text.empty())
            throw std::invalid_argument(std::string(kind) + " text is required");

        std::vector<float> emb;
        if (!defer_embedding)
            emb = require_embedder().encode(text);   // trigger NULL -> text

        std::optional<int> model_id;
        const std::string model_name = metadata.value("model", std::string());
        if (!model_name.empty())
            model_id = get_or_create_model(model_name);

        Transaction txn(db);
        const int id = insert_knowledge_row(
            kind, text, status, tags_str,
            /*trigger=*/"", /*rationale=*/"", /*scope=*/"",
            /*supersedes=*/std::nullopt, session_id, model_id,
            resolve_epoch(ts_override), emb);
        text_index_->index_record("knowledge", id, text);
        txn.commit();
        invalidate_knowledge_cache();
        return std::to_string(id);
    }


    // ---- store_document: write Level 5 RAG chunk ----------------------

    // Imported documents with chunk counts, by primary key. Gaps left by
    // deletions are shown as they are (the key is never renumbered).
    json Backend::Impl::list_document_sources() {
        Stmt s(db,
            "SELECT ds.document_source_id, ds.title, ds.path, ds.year, ds.tags, "
            "       datetime(ds.imported_at,'unixepoch','localtime'), "
            "       (SELECT COUNT(*) FROM documents d "
            "        WHERE d.document_source_id = ds.document_source_id) "
            "FROM document_sources ds ORDER BY ds.document_source_id");
        json out = json::array();
        while (s.step()) {
            out.push_back({
                {"id",          s.column_int64(0)},
                {"title",       s.is_null(1) ? json(nullptr) : json(s.column_text(1))},
                {"path",        s.is_null(2) ? json(nullptr) : json(s.column_text(2))},
                {"year",        s.is_null(3) ? json(nullptr) : json(s.column_int(3))},
                {"tags",        s.column_text(4)},
                {"imported_at", s.column_text(5)},
                {"chunks",      s.column_int64(6)},
            });
        }
        return out;
    }

    // Delete a document: every chunk (documents_terms rows go with them via
    // ON DELETE CASCADE; shared `terms` entries stay by design) and then the
    // source row, in ONE transaction so a failure leaves nothing half-removed.
    json Backend::Impl::delete_document_source(int document_source_id) {
        json info;
        {
            Stmt s(db,
                "SELECT title, path, "
                "  (SELECT COUNT(*) FROM documents WHERE document_source_id = ?1) "
                "FROM document_sources WHERE document_source_id = ?1");
            s.bind(1, document_source_id);
            if (!s.step())
                throw std::invalid_argument(std::format(
                    "no document with id {}", document_source_id));
            info = {{"id", document_source_id},
                    {"title", s.is_null(0) ? json(nullptr) : json(s.column_text(0))},
                    {"path",  s.is_null(1) ? json(nullptr) : json(s.column_text(1))},
                    {"chunks", s.column_int64(2)}};
        }
        {
            // PHASE9B step 4d: the hand-rolled BEGIN/COMMIT ignored both
            // results — a failed COMMIT reported success with the delete
            // still open (and a failed ROLLBACK compounded it). Transaction
            // is RAII and throws where it must.
            Transaction tx(db);
            Stmt dc(db, "DELETE FROM documents WHERE document_source_id = ?");
            dc.bind(1, document_source_id);
            if (!dc.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            Stmt ds(db, "DELETE FROM document_sources WHERE document_source_id = ?");
            ds.bind(1, document_source_id);
            if (!ds.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            tx.commit();
        }
        invalidate_doc_cache();
        return info;
    }

    // Document source by its unique path (0.17: path alone identifies a
    // document; title is label metadata). Null json when absent.
    json Backend::Impl::find_document_source(const std::string& path) {
        Stmt s(db,
            "SELECT document_source_id, ifnull(title,''), "
            "       datetime(imported_at,'unixepoch','localtime') "
            "FROM document_sources WHERE path = ?");
        s.bind(1, path);
        if (!s.step()) return json(nullptr);
        return json{{"id", s.column_int64(0)}, {"title", s.column_text(1)},
                    {"imported_at", s.column_text(2)}};
    }

    // Resolve a document (by its unique path) to its document_sources row,
    // inserting one on first sighting. Returns {document_source_id, imported_at_epoch}.
    // imported_at_text is the caller's timestamp (TEXT 'YYYY-MM-DD HH:MM:SS'
    // or 'YYYYMMDD', interpreted LOCAL); empty -> now. On an existing source
    // the stored epoch is returned (the first import's time wins), so every
    // chunk of a document shares one imported_at.
    std::pair<long long, long long> Backend::Impl::get_or_create_document_source(
            const std::string& path, const std::string& title,
            int year, const std::string& tags,
            const std::string& imported_at_text) {
        {
            Stmt s(db,
                "SELECT document_source_id, imported_at FROM document_sources "
                "WHERE path = ?");
            s.bind(1, path);
            if (s.step())
                return { s.column_int64(0), s.column_int64(1) };
        }
        // Convert the caller's local-wall-clock text to a unix epoch via SQLite
        // (matches the migration's TEXT->epoch reading); fall back to now.
        long long epoch = static_cast<long long>(std::time(nullptr));
        if (!imported_at_text.empty()) {
            Stmt c(db, "SELECT CAST(strftime('%s', ?, 'utc') AS INTEGER)");
            c.bind(1, imported_at_text);
            if (c.step() && !c.is_null(0)) epoch = c.column_int64(0);
        }
        Stmt ins(db,
            "INSERT INTO document_sources(title, path, year, tags, imported_at) "
            "VALUES (?,?,?,?,?)");
        if (title.empty()) ins.bind_null(1); else ins.bind(1, title);
        ins.bind(2, path);
        if (year <= 0) ins.bind_null(3); else ins.bind(3, year);
        ins.bind(4, tags);
        ins.bind(5, epoch);
        if (!ins.exec())
            throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
        return { static_cast<long long>(sqlite3_last_insert_rowid(db)), epoch };
    }


    int Backend::Impl::store_document(const DocumentChunk& chunk, bool defer_embedding) {
        // documents index real files: path is the unique identity (0.17).
        if (chunk.path.empty())
            throw std::invalid_argument("document path is required");

        // Path-normalise the body text for consistency with store().
        std::string text = normalize_path(chunk.text);

        // Title rides the vector + phon signals (not just FTS): the embedder
        // and phonizer see `text + '\n' + title`. Title goes LAST so the chunk
        // body leads each signal (chunks of one doc don't share a phon prefix)
        // and the primary content dominates the embedding.
        std::string signal_text = chunk.title.empty()
            ? text
            : text + "\n" + chunk.title;

        std::vector<float> emb;
        if (!defer_embedding) {
            emb = require_embedder().encode(signal_text);
        }

        // Resolve/insert the source; every chunk of a (path,title) doc shares
        // one document_sources row and its imported_at epoch. modified_on
        // starts equal to that epoch (until the chunk text is later edited).
        auto [source_id, epoch] = get_or_create_document_source(
            chunk.path, chunk.title, chunk.year, chunk.tags, chunk.imported_at);

        // Slim chunk row: no path/title/year/imported_at (they live on the
        // source). The text index covers text/tags only.
        Stmt s(db,
            "INSERT INTO documents "
            "(text, tags, chunk_index, document_source_id, modified_on, "
            " embedding_version, embedding) "
            "VALUES (?,?,?,?,?,?,?)");

        s.bind(1, text);
        s.bind(2, chunk.tags);
        if (chunk.chunk_index <= 0) s.bind_null(3);
        else s.bind(3, chunk.chunk_index);
        s.bind(4, source_id);
        s.bind(5, epoch);
        // Deferred writes arrive with an empty emb: bind_embedding* is the
        // single NULL choke point (B m10).
        bind_embedding_version(s.raw(), 6, emb);
        bind_embedding(s.raw(), 7, emb);

        int doc_id = -1;
        {
            Transaction tx(db);  // row + postings atomic (B §1.3)
            if (!s.exec()) {
                // PHASE9: a (source, chunk_index) collision is a caller
                // error with a pointed message, not an opaque store failure.
                const int ext = sqlite3_extended_errcode(db);
                if (ext == SQLITE_CONSTRAINT_UNIQUE || ext == SQLITE_CONSTRAINT_PRIMARYKEY)
                    throw std::invalid_argument(std::format(
                        "document chunk already exists: {} chunk {}",
                        chunk.path, chunk.chunk_index));
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            }
            doc_id = static_cast<int>(sqlite3_last_insert_rowid(db));
            text_index_->index_record("documents", doc_id, signal_text);
            tx.commit();
        }
        invalidate_doc_cache();  // after commit, not before (B §1.3)
        return doc_id;
    }


    // ---- turns raw exchange capture ------------------------------
    // Resolve a model name to its models.model_id, creating the row if it
    // doesn't exist. Empty name → 0 (callers bind NULL).
    int Backend::Impl::get_or_create_model(const std::string& name) {
        if (name.empty()) return 0;
        Stmt s(db, "SELECT model_id FROM models WHERE name = ?");
        s.bind(1, name);
        int id = 0;
        if (s.step()) id = s.column_int(0);
        if (id) return id;
        Stmt ins(db, "INSERT INTO models (name) VALUES (?)");
        ins.bind(1, name);
        // PHASE9B step 4d: a failed INSERT used to return whatever
        // sqlite3_last_insert_rowid() happened to hold — an unrelated model's
        // id, which then landed in turns.model_id. Retry the lookup once (a
        // concurrent insert by another connection is a benign race); if the
        // row still is not there, the insert genuinely failed: throw.
        if (!ins.exec()) {
            Stmt q(db, "SELECT model_id FROM models WHERE name = ?");
            q.bind(1, name);
            if (q.step()) return q.column_int(0);
            throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
        }
        const int64_t rowid = sqlite3_last_insert_rowid(db);
        if (rowid <= 0)
            throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, "model insert produced no rowid"));
        return static_cast<int>(rowid);
    }


    /// Resolve a session GUID to its compact integer id, inserting on first
    /// sighting. Empty guid → 0 (NULL session_id), mirroring get_or_create_model.
    /// If session_name is non-empty, sets sessions.name (and name_source) on
    /// first sighting or updates it if the title has changed since last capture.
    /// X4 (M6): every write here (INSERT, rename UPDATE, the sessions index
    /// rows) is part of the caller's transaction — store_turn opens it before
    /// calling, so a failure anywhere in here rolls the turn back with it.
    int Backend::Impl::get_or_create_session(const std::string& guid,
                              const std::string& session_name,
                              const std::string& name_source) {
        if (guid.empty()) return 0;
        Stmt s(db, "SELECT session_id FROM sessions WHERE guid = ?");
        s.bind(1, guid);
        int id = 0;
        if (s.step()) id = s.column_int(0);
        if (!id) {
            Stmt ins(db, "INSERT INTO sessions (guid, name, name_source) VALUES (?, ?, ?)");
            ins.bind(1, guid);
            if (session_name.empty()) ins.bind_null(2);
            else                     ins.bind(2, session_name);
            if (session_name.empty()) ins.bind_null(3);
            else                      ins.bind(3, name_source);
            // PHASE9B step 4d: same stale-rowid hazard as get_or_create_model.
            if (!ins.exec()) {
                Stmt q(db, "SELECT session_id FROM sessions WHERE guid = ?");
                q.bind(1, guid);
                if (q.step()) id = q.column_int(0);
                if (!id)
                    throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            } else {
                id = static_cast<int>(sqlite3_last_insert_rowid(db));
                if (!id)
                    throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, "session insert produced no rowid"));
            }
            // LR S81 (D5): session titles join the text index at write time.
            if (!session_name.empty())
                text_index_->index_record("sessions", id, session_name);
        } else if (!session_name.empty()) {
            // Update name if changed (retitled session, or first time a name
            // is available for a previously-unnamed session).
            Stmt u(db, "UPDATE sessions SET name = ?, name_source = ? "
                       "WHERE session_id = ? AND (name IS NULL OR name != ?)");
            u.bind(1, session_name);
            u.bind(2, name_source);
            u.bind(3, id);
            u.bind(4, session_name);
            // X4 (M6): a failed rename used to be ignored, so the caller went on
            // to index the NEW name while sessions.name still held the old one.
            // Same style as the neighbouring ERR_STORE_FAILED throws; the caller
            // (store_turn) holds the transaction, so this rolls the whole write
            // back.
            if (!u.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            if (sqlite3_changes(db) > 0)   // LR S81: re-index only on a real rename
                text_index_->index_record("sessions", id, session_name);
        }
        return id;
    }


    std::optional<int> Backend::Impl::find_session(const std::string& guid) {
        Stmt s(db, "SELECT session_id FROM sessions WHERE guid = ?");
        s.bind(1, guid);
        if (s.step()) return s.column_int(0);
        return std::nullopt;
    }


    // Embedding for a turn is over the joined exchange (user + assistant),
    // using the same U+001F unit-separator as chat's summary turns.
    std::string Backend::Impl::turn_embed_text(const std::string& u, const std::string& a) {
        return a.empty() ? u : (u + "\n\x1F\n" + a);
    }


    // LR S57: the ONE definition of the same-exchange merge rule for a turn's
    // assistant text (store_turn's probe and finalize_turn share it). Returns
    // the text to store, or nullopt for "no change". Order matters:
    //   prev empty                     -> next (fill a partial turn)
    //   next identical to / in prev    -> no change (repeat capture)
    //   next starts with prev          -> next  (cumulative resend, superset)
    //   anything else                  -> prev + blank line + next (continuation;
    //                                     a rewritten draft cannot be told apart)
    std::optional<std::string> merge_assistant_text(const std::string& prev,
                                                    const std::string& next) {
        if (prev.empty()) return next;
        if (next == prev || prev.find(next) != std::string::npos) return std::nullopt;
        if (next.rfind(prev, 0) == 0) return next;
        return prev + "\n\n" + next;
    }


    // Store a raw turn. An empty assistant_text writes a *partial* row
    // (assistant + embedding NULL) for the prompt-arrival/finalize flow;
    // otherwise the exchange is embedded unless defer_embedding. The text
    // index covers user_text/assistant_text. Returns turn_id.
    // `source_timestamp` (non-empty, db format) overrides created_at for
    // historical imports; the regeneration-dedup window is skipped in that
    // case (it reasons about "now", which is meaningless for old turns).
    // ORDER (X4/M6, same contract as store_episode_close): validate -> embed
    // (outside the txn) -> BEGIN -> resolve model/session -> INSERT -> index ->
    // commit. Everything from BEGIN on is one unit: a session created or
    // renamed here, its index rows, the model row and the turn row all roll
    // back together if any of them fails.
    int Backend::Impl::store_turn(const std::string& user_text, const std::string& assistant_text,
                   const std::string& model_name, bool defer_embedding,
                   const std::string& session_guid,
                   const std::string& source_timestamp,
                   const std::string& session_name,
                   const std::string& name_source,
                   int64_t started_epoch) {
        std::string u = normalize_path(user_text);
        std::string a = normalize_path(assistant_text);

        // X51: archive lines beside the stored turn (design §4/§5) — the same
        // writer and the same role/party mapping as X46's store_message. `i`
        // is empty (the host sent no per-message id on this path) and r is 0.
        // append() is noexcept and logs its own failures, so an unwritable
        // archive never fails the turn (rule 11). This path never stages
        // `messages` rows: a complete turn is already assembled, and staging
        // it would let the assembly tick rebuild it.
        auto write_archive_line = [&](const std::string& role, const std::string& text,
                                      int64_t d_seconds) {
            ArchiveMessage rec;
            rec.party        = party_for_role(role);
            rec.text         = text;
            rec.model        = model_name;
            rec.session_guid = session_guid;
            rec.d_ms         = epoch_ms_from_seconds(d_seconds);
            rec.r            = 0;
            MessageArchive(message_archive_dir()).append(rec);
        };

        // Same-exchange handling (PHASE9B step 10). Only the FINAL assistant
        // text of a turn is kept; a rejected draft is never stored as its own
        // turn (that would capture the agent's discarded thinking), and no
        // existing text is ever overwritten with different content.
        // Probe: the newest turn OF THIS SESSION (an empty/unknown GUID never
        // probes), same user_text, within 5 minutes. Historical imports
        // (source_timestamp set) and empty assistant_text never probe.
        //   * previous row has no assistant text -> fill it in place (finalize
        //     flow; created_at and session untouched).
        //   * identical text, or text already contained in what we hold
        //     (the second capture hook firing) -> no write, return the row.
        //   * new text starts with the held text (a cumulative resend) -> it
        //     is a superset: replace with it, nothing is lost.
        //   * anything else cannot be told apart from a continuation of a
        //     multi-part reply -> treated as a continuation: appended after a
        //     blank line to the same row.
        // The embedding is recomputed from the combined text (NULL when
        // defer_embedding, so backfill fills it; a stale vector is never kept).
        // X4 (M6): the probe reads through find_session() instead of the
        // resolved session id, and runs BEFORE the transaction opens. A session
        // that does not exist yet cannot hold a previous turn, so the probe
        // result is identical to probing after resolution — and the embedding
        // below stays outside the write window (ORDER contract: validate ->
        // embed (outside the txn) -> INSERT -> index -> commit).
        int probe_id = -1;
        std::optional<std::string> merged;   // set only when the probe matched
        std::optional<int64_t> probe_started;  // X32: stored started_on (nullopt = NULL)
        std::optional<int64_t> probe_created;  // X51: stored created_at (agent line's d)
        if (!a.empty() && source_timestamp.empty() && !session_guid.empty()) {
            if (const auto sid = find_session(session_guid)) {
                Stmt p(db,
                    "SELECT turn_id, user_text, assistant_text, created_at, started_on FROM turns "
                    "WHERE session_id = ? ORDER BY turn_id DESC LIMIT 1");
                p.bind(1, *sid);
                if (p.step() && p.column_text(1) == u &&
                    (db_epoch() - p.column_int64(3)) <= 300) {
                    probe_id = p.column_int(0);
                    probe_created = p.column_int64(3);
                    if (!p.is_null(4)) probe_started = p.column_int64(4);
                    // LR S57: the rule itself is merge_assistant_text (shared
                    // with finalize_turn); nullopt = already held, nothing to
                    // write (model/session resolution still runs, as before).
                    merged = merge_assistant_text(p.column_text(2), a);
                }
            }
        }

        // Embedding computed OUTSIDE the transaction: encoding is slow and
        // holding the write lock across a model call would block every other
        // writer (same rule as store_episode_close). Exactly the encode calls
        // HEAD made: the merged text on a merge, the exchange on a new turn,
        // nothing when the probe found the text already held (that path writes
        // no row).
        const bool write_merge = merged.has_value();             // UPDATE the probed row
        const bool write_new   = (probe_id < 0) && !a.empty();   // INSERT a new row
        std::vector<float> emb;
        bool have_emb = false;
        if (!defer_embedding && (write_merge || write_new)) {
            emb = require_embedder().encode(write_merge ? turn_embed_text(u, *merged)
                                                        : turn_embed_text(u, a));
            have_emb = true;
        }

        // X4 (M6): the transaction opens BEFORE session/model resolution, so a
        // session create/rename, its index rows, the model upsert and the turn
        // write commit or roll back together (they used to commit one by one in
        // autocommit, so a later failure left a half-applied session). Callers
        // that already hold a transaction join this one — Transaction no-ops
        // when joined, the outer owner decides.
        Transaction tx(db);
        int model_id   = get_or_create_model(model_name);
        int session_id = get_or_create_session(session_guid, session_name, name_source);

        if (probe_id >= 0) {
            // Already held: nothing to write, but keep the resolution above.
            // X32: a resend may carry started_at the stored row lacks (or an
            // earlier one) — keep the EARLIER value (NULL loses to any).
            if (!merged) {
                if (started_epoch != 0 &&
                    (!probe_started || started_epoch < *probe_started)) {
                    Stmt su(db, "UPDATE turns SET started_on = ? WHERE turn_id = ?");
                    su.bind(1, started_epoch);
                    su.bind(2, probe_id);
                    if (!su.exec())
                        throw std::runtime_error(std::format(
                            lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
                }
                // X51: no archive line here — nothing was written (a resend
                // of text already held); its lines went out when it arrived.
                tx.commit(); return probe_id;
            }
            // X32: same rule on the merge write: min(stored, new), NULL loses.
            std::optional<int64_t> keep_started = probe_started;
            if (started_epoch != 0 &&
                (!keep_started || started_epoch < *keep_started))
                keep_started = started_epoch;
            Stmt up(db,
                "UPDATE turns SET assistant_text = ?, embedding_version = ?, embedding = ?, "
                "model_id = COALESCE(model_id, ?), started_on = COALESCE(?, started_on) "
                "WHERE turn_id = ?");
            up.bind(1, *merged);
            if (defer_embedding) {
                up.bind_null(2);
                up.bind_null(3);
            } else {
                bind_embedding_version(up.raw(), 2, emb);
                bind_embedding(up.raw(), 3, emb);
            }
            if (model_id) up.bind(4, model_id); else up.bind_null(4);
            if (keep_started) up.bind(5, *keep_started); else up.bind_null(5);
            up.bind(6, probe_id);
            if (!up.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            // X22: the merged text is not reflected in the turn's turn summary
            // summary yet — bump its stale counter so the periodic catch-up
            // refreshes it (reliably across restarts; mechanism (b)). Only
            // content rows: a '' marker is never refreshed, and a turn with
            // no turn-summary row has nothing to flag. exec() failure throws inside the
            // transaction, so the whole merge rolls back together.
            Stmt st(db,
                "UPDATE turn_summaries SET stale = stale + 1 "
                "WHERE turn_id = ? AND text IS NOT NULL AND text <> ''");
            st.bind(1, probe_id);
            if (!st.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            text_index_->index_record("turns", probe_id, u + "\n" + *merged);
            tx.commit();
            invalidate_raw_turn_cache();  // LR S75
            invalidate_turn_cache();      // X22: the turn-summary row's shape changed
            // X51: the arriving agent text is new content on an existing
            // turn (finalize / continuation) — archive it. d = the turn's
            // created_at, which the merge never moves. The user side was
            // archived when the partial row was first stored, so only the
            // agent line goes out here.
            write_archive_line("assistant", a, *probe_created);
            return probe_id;
        }

        Stmt s(db,
            "INSERT INTO turns (model_id, session_id, user_text, assistant_text, embedding_version, embedding, created_at, started_on) "
            "VALUES (?,?,?,?,?,?,?,?)");
        if (model_id) s.bind(1, model_id); else s.bind_null(1);
        if (session_id) s.bind(2, session_id); else s.bind_null(2);
        s.bind(3, u);
        if (a.empty()) s.bind_null(4);
        else s.bind(4, a);
        if (have_emb) {
            bind_embedding_version(s.raw(), 5, emb);
            bind_embedding(s.raw(), 6, emb);
        } else {
            s.bind_null(5);
            s.bind_null(6);
        }
        const int64_t ts = resolve_epoch(source_timestamp);
        s.bind(7, ts);
        if (started_epoch != 0) s.bind(8, started_epoch); else s.bind_null(8);

        // row + postings atomic (B §1.3; X4/M6 folds the
        // session/model resolution opened above into the same commit).
        // X70: the sessions.started_on/ended_on span columns are no longer
        // written — readers derive the span from turns.
        if (!s.exec())
            throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
        const int new_id = static_cast<int>(sqlite3_last_insert_rowid(db));
        text_index_->index_record("turns", new_id, a.empty() ? u : (u + "\n" + a));
        tx.commit();
        invalidate_raw_turn_cache();  // LR S75
        // X51: one archive line per side, user first (design §4/§5). d for
        // the user line = the turn's started_on, falling back to created_at
        // when started_on is NULL; d for the agent line = created_at; both
        // converted s -> ms. No agent line when the turn has no agent text.
        write_archive_line("user", u, started_epoch != 0 ? started_epoch : ts);
        if (!a.empty())
            write_archive_line("assistant", a, ts);
        return new_id;
    }


    // X46: stage one arriving message in `messages` and append its archive
    // line, on arrival (design §4/§5). ORDER: validate -> BEGIN -> resolve
    // model/session (the same helpers store_turn uses — no second copy) ->
    // INSERT -> commit -> archive. Validation throws std::invalid_argument
    // before the transaction opens, so a rejected call writes nothing.
    // `role` is the DB vocabulary: exactly "user" | "assistant" — the
    // archive's "agent" is rejected here (party_for_role maps assistant ->
    // agent at the archive boundary only; the two vocabularies never mix in
    // the DB). created_at/received_at are epoch MILLISECONDS (X44 contract):
    // created_ms == 0 means "not supplied" and is filled from Ragger's clock;
    // received_at is ALWAYS Ragger's own clock, never the caller's.
    // The archive write happens inside this call, after the commit;
    // MessageArchive::append is noexcept and logs its own failures, so an
    // unwritable archive never fails the insert (rule 11).
    // X54: an empty `session_guid` is no longer a validation failure — the
    // message is ARCHIVED ONLY: the archive line (empty `s`) is written, one
    // debug line logged, and the call returns {0, archived} without touching
    // `messages`, `sessions` or any group (no turn is assembled, no session
    // row is created). `session_name`/`name_source` reach the session row
    // through the same get_or_create_session call store_turn uses.
    MessageStoreResult Backend::Impl::store_message(const std::string& role,
                                                    const std::string& text,
                                                    const std::string& session_guid,
                                                    const std::string& model_name,
                                                    const std::string& agent,
                                                    const std::string& source_id,
                                                    int64_t created_ms,
                                                    const std::string& session_name,
                                                    const std::string& name_source) {
        if (role != "user" && role != "assistant")
            throw std::invalid_argument(
                "store_message: role must be 'user' or 'assistant'");

        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const int64_t created = created_ms != 0 ? created_ms : now_ms;

        // The archive line for this arrival (X45 writer, X46 contract). The
        // base dir is ragger_base_dir() — in tests the TestEnv scratch base,
        // never ~/.ragger. append() failing only loses the archive line,
        // never the staged row (rule 11); its result is reported as
        // `archived` (X54).
        auto write_archive_line = [&] -> bool {
            ArchiveMessage rec;
            rec.party        = party_for_role(role);
            rec.text         = text;
            rec.model        = model_name;
            rec.session_guid = session_guid;
            rec.d_ms         = created;
            rec.agent        = agent;
            rec.r            = 0;
            rec.source_id    = source_id;
            return MessageArchive(message_archive_dir()).append(rec);
        };

        // X54: archive-only path (empty session_guid). Nothing in the DB is
        // touched — no staging, no session row, no close trigger, no splice.
        if (session_guid.empty()) {
            const bool archived = write_archive_line();
            Diskerror::Logger::debug(std::format(
                "store_message: empty session_guid; message archived only "
                "(role {}, {} bytes)", role, text.size()));
            return {0, archived};
        }

        // X48 close trigger (fixes X47's settle-based one, per Hal's review):
        // a new user message either JOINS the session's staged group or HARD
        // CLOSES it, decided by the staged group's newest ASSISTANT message —
        // see hard_close_group for the rule and kTurnGapMs. The comparison is
        // event time: the staged rows' created_at vs this message's `created`
        // (already clock-filled above where created_ms was not supplied).
        // Runs before the staging transaction opens, so a close failure can
        // never take this insert down with it (rule 11); find_session (not
        // get_or_create) — no session row, no group.
        if (role == "user") {
            if (const auto sid = find_session(session_guid)) {
                try {
                    hard_close_group(*sid, created);
                } catch (const std::exception& e) {
                    Diskerror::Logger::warn(std::format(
                        "store_message: hard-closing the open group of session {} failed "
                        "({}); staging the new message anyway", *sid, e.what()));
                }
            }
        }

        // X68: an assistant message arriving AFTER a hard close is staged
        // normally — it starts a new group, which a later close builds into a
        // turn with empty user_text. (The old after-close splice into the
        // previous turn is gone: it rewrote a turn the archive had already
        // recorded as finished, and the design's Revision 2026-12-01 dropped
        // it. splice_turn_text itself stays for the import path.)

        Transaction tx(db);
        int model_id = get_or_create_model(model_name);
        int session_id = get_or_create_session(session_guid, session_name, name_source);
        // X74: the session's OPEN episode (span_end NULL) exists from the
        // first user message on, so `episode:current` evidence has a citation
        // target before the episode closes (ORDER: the open row is created
        // here, before any evidence write could name it). Reuses the existing
        // open row; created inside the staging transaction.
        if (role == "user")
            get_or_create_open_episode(session_id, epoch_seconds_from_ms(created));
        Stmt s(db,
            "INSERT INTO messages (session_id, role, text, created_at, model_id, "
            "agent, source_id, received_at) VALUES (?,?,?,?,?,?,?,?)");
        s.bind(1, session_id);
        s.bind(2, role);
        s.bind(3, text);
        s.bind(4, created);
        if (model_id) s.bind(5, model_id); else s.bind_null(5);
        if (agent.empty()) s.bind_null(6); else s.bind(6, agent);
        if (source_id.empty()) s.bind_null(7); else s.bind(7, source_id);
        s.bind(8, now_ms);
        if (!s.exec())
            throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
        const int64_t new_id = sqlite3_last_insert_rowid(db);
        tx.commit();

        // Archive line on arrival (see write_archive_line above).
        return {new_id, write_archive_line()};
    }


    // ---- X47/X68: assembly on the housekeeping tick, and closing ----
    // A group is the staged `messages` rows of one session_id. The soft-close
    // window is a setting (Config::turn_soft_close_minutes, default 10 min) —
    // see soft_close_idle_groups below.
    // X48: turn boundary for the store_message hard close — a new user
    // message whose created_at is this far (or more) after the staged group's
    // newest assistant message starts a new group. Hard-coded, no settings key.
    static constexpr int64_t kTurnGapMs   = 2000;

    // Assemble one session's staged group into a turn. The turn is
    // resolved by (session_id, started_on): that pair identifies the
    // group's turn because started_on is the group's earliest message
    // (MIN(created_at)) and staged rows are not deleted until close — so
    // a rebuild on a later tick finds the same turn again. (No turn_id
    // column on `messages`: this document allows exactly one schema
    // change, the X44 table.)
    //
    // ORDER: read the group (outside the txn) -> BEGIN -> INSERT/UPDATE
    // turns -> index -> [close: DELETE staged rows] -> commit. Assembly
    // and close are ONE transaction; a throw anywhere rolls the whole
    // unit back, the staged rows survive, and the next tick retries —
    // which is why the write below is idempotent (a group whose stored
    // turn already holds exactly the derived text/timestamps/model
    // writes nothing). Embedding is left NULL (embedding_version too):
    // the housekeeping backfill fills it on this same tick, so assembly
    // never holds the write lock across a model call.
    int Backend::Impl::assemble_one_group(int session_id, bool close_group) {
        // Failure path: a group whose session row vanished. Do not crash,
        // do not write; log and leave the staged rows in place.
        {
            Stmt q(db, "SELECT 1 FROM sessions WHERE session_id = ?");
            q.bind(1, session_id);
            if (!q.step()) {
                Diskerror::Logger::warn(std::format(
                    "assemble_one_group: session {} has staged messages but no "
                    "sessions row; leaving the staged rows in place", session_id));
                return 0;
            }
        }

        // Gather the group in created_at order (message_id breaks ties);
        // both text sides are joined in this order with the blank-line
        // separator capture already uses ("\n\n"). The assistant side is
        // re-joined from ALL of them every time, never appended to —
        // that is what makes a late or out-of-order message correct.
        struct StagedRow { int64_t id; std::string role; std::string text; };
        std::vector<StagedRow> rows;
        std::string user_text, assistant_text;
        int model_id = 0;                       // newest assistant message's model
        int64_t min_ms = 0, max_ms = 0;
        {
            Stmt s(db, "SELECT message_id, role, text, created_at, COALESCE(model_id, 0) "
                       "FROM messages WHERE session_id = ? "
                       "ORDER BY created_at ASC, message_id ASC");
            s.bind(1, session_id);
            while (s.step()) {
                rows.push_back({s.column_int64(0), s.column_text(1), s.column_text(2)});
                std::string& side = s.column_text(1) == "user" ? user_text : assistant_text;
                if (!side.empty()) side += "\n\n";
                side += s.column_text(2);
                const int64_t c = s.column_int64(3);
                if (rows.size() == 1) { min_ms = c; max_ms = c; }
                else if (c < min_ms) min_ms = c;
                else if (c > max_ms) max_ms = c;
                if (s.column_text(1) != "user") model_id = s.column_int(4);
            }
        }
        if (rows.empty()) return 0;
        const int64_t started_s = epoch_seconds_from_ms(min_ms);
        const int64_t created_s = epoch_seconds_from_ms(max_ms);

        // Resolve the group's existing turn (see the (session_id,
        // started_on) note above).
        int turn_id = 0;
        std::string cur_u, cur_a;
        int64_t cur_created = 0;
        int cur_model = 0;
        {
            Stmt t(db, "SELECT turn_id, user_text, assistant_text, created_at, "
                       "COALESCE(model_id, 0) FROM turns "
                       "WHERE session_id = ? AND started_on = ?");
            t.bind(1, session_id);
            t.bind(2, started_s);
            if (t.step()) {
                turn_id     = t.column_int(0);
                cur_u       = t.column_text(1);
                cur_a       = t.column_text(2);   // NULL reads as ""
                cur_created = t.column_int64(3);
                cur_model   = t.column_int(4);
            }
        }
        // Idempotence: nothing to write when the stored turn already
        // holds exactly this group — the second tick with no new messages
        // changes nothing, and a retry after a rolled-back failure is a
        // no-op once the row is in place.
        const bool same = turn_id != 0 && cur_u == user_text && cur_a == assistant_text &&
                          cur_created == created_s && cur_model == model_id;
        if (same && !close_group) return 0;
        // X48: a rewrite of an existing turn is a REBUILD — its dependents
        // (turn summary, episode) are flagged below. Captured before the
        // write because the INSERT branch reuses turn_id.
        const bool is_rebuild = turn_id != 0;

        Transaction tx(db);
        if (!same) {
            if (turn_id) {
                // Rewrite. started_on is the lookup key and never moves;
                // the embedding pair goes NULL so the backfill re-embeds
                // the new text (the same "flagged for backfill" policy a
                // degraded store_turn uses).
                Stmt up(db, "UPDATE turns SET user_text = ?, assistant_text = ?, "
                            "model_id = ?, created_at = ?, embedding_version = NULL, "
                            "embedding = NULL WHERE turn_id = ?");
                up.bind(1, user_text);
                if (assistant_text.empty()) up.bind_null(2); else up.bind(2, assistant_text);
                if (model_id) up.bind(3, model_id); else up.bind_null(3);
                up.bind(4, created_s);
                up.bind(5, turn_id);
                if (!up.exec())
                    throw std::runtime_error(std::format(
                        "assemble_one_group UPDATE: {}", sqlite3_errmsg(db)));
            } else {
                Stmt ins(db, "INSERT INTO turns (model_id, session_id, user_text, "
                             "assistant_text, embedding_version, embedding, created_at, "
                             "started_on) VALUES (?,?,?,?,NULL,NULL,?,?)");
                if (model_id) ins.bind(1, model_id); else ins.bind_null(1);
                ins.bind(2, session_id);
                ins.bind(3, user_text);
                if (assistant_text.empty()) ins.bind_null(4); else ins.bind(4, assistant_text);
                ins.bind(5, created_s);
                ins.bind(6, started_s);
                if (!ins.exec())
                    throw std::runtime_error(std::format(
                        "assemble_one_group INSERT: {}", sqlite3_errmsg(db)));
                turn_id = static_cast<int>(sqlite3_last_insert_rowid(db));
            }
            text_index_->index_record("turns", turn_id,
                                      assistant_text.empty() ? user_text
                                                             : user_text + "\n" + assistant_text);
            // X48 rebuild: the stored turn's text changed, so its dependents
            // are flagged exactly the way store_turn's merge and
            // splice_turn_text flag them — the same statements, one policy:
            //   * the turn's summary `stale` counter is INCREMENTED (never
            //     set to 1), so a merge during a refresh is not lost; content
            //     rows only — a '' marker is never refreshed;
            //   * the containing episode is NOT touched at all. X48 used to
            //     bump its modified_on here; that was withdrawn because the
            //     episode's text did not change and modified_on means only
            //     "when this episode's text was last written" (ddl.h).
            //     span_start/span_end never moved either (membership is the
            //     same), so the row is left exactly as it was.
            // Only on a rebuild: a first assembly has no summary/episode row
            // for this turn yet, and the `same` guard above means a tick that
            // would write identical text reaches none of this — a tick loop
            // never churns summaries. exec() failure throws inside the
            // transaction, so the whole rebuild rolls back together.
            if (is_rebuild) {
                Stmt st(db, "UPDATE turn_summaries SET stale = stale + 1 "
                            "WHERE turn_id = ? AND text IS NOT NULL AND text <> ''");
                st.bind(1, turn_id);
                if (!st.exec())
                    throw std::runtime_error(std::format(
                        "assemble_one_group stale: {}", sqlite3_errmsg(db)));
                // The containing episode is deliberately NOT touched. Its text
                // did not change; only a member's did, and turn_summaries.stale
                // above is the signal for that. modified_on means "when this
                // episode's text was last written" (ddl.h) and nothing reads it
                // for staleness -- bumping it here only falsified the one field
                // search results and the timeline display it to the user.
            }
        }
        if (close_group) {
            // Close: delete the staged rows, in the SAME transaction as
            // the assembly above (design §4).
            std::string placeholders;
            for (size_t i = 0; i < rows.size(); ++i)
                placeholders += (i ? ",?" : "?");
            Stmt del(db, "DELETE FROM messages WHERE session_id = ? AND message_id IN ("
                         + placeholders + ")");
            del.bind(1, session_id);
            for (size_t i = 0; i < rows.size(); ++i)
                del.bind(static_cast<int>(i + 2), rows[i].id);
            if (!del.exec())
                throw std::runtime_error(std::format(
                    "assemble_one_group close DELETE: {}", sqlite3_errmsg(db)));
        }
        tx.commit();
        if (!same) {
            invalidate_raw_turn_cache();
            // X48: a rebuild changed the turn's turn_summaries row (stale),
            // so the turn-summary cache goes too — same pair store_turn's
            // merge invalidates.
            if (is_rebuild) invalidate_turn_cache();
        }
        return same ? 0 : 1;
    }


    // X68: the SOFT-close sweep (design: messages-and-turn-archive.md,
    // Revision 2026-12-01 + Addendum 2026-12-01). A group is the staged
    // `messages` rows of one session_id. This builds a group's turn once the
    // group has been silent for turn_soft_close_minutes and its stored turn no
    // longer matches the group — it NEVER deletes the staged rows. Only a hard
    // close deletes them: the next user message (hard_close_group), a manual
    // compaction / the boundary verb (close_session_group). Building early is
    // what lets summaries and episodes proceed while the messages survive.
    //
    // Selection is ONE query: per session, the newest received_at plus the
    // group's MIN/MAX created_at, kept when the session has been silent past
    // the window AND no turn exists at (session_id, started_on = MIN(created_at)
    // in seconds) whose created_at equals MAX(created_at) in seconds — i.e.
    // either the group was never built, or a message arrived after its turn was
    // written. The ms -> s conversion is SQLite integer division, which
    // truncates toward zero exactly like epoch_seconds_from_ms(), so a group
    // whose message timestamps are not whole seconds still recognises its own
    // turn (pinned by x68_test_subsecond_ms_conversion).
    //
    // KNOWN BLIND SPOT: an out-of-order message that changes neither MIN nor
    // MAX created_at (and is not newer than the window) is invisible here — the
    // sweep compares only the group's bounds. The hard close re-derives the
    // whole turn from every staged row and fixes it.
    //
    // A user-only group is built too (empty assistant_text): once the window
    // has passed there is no point waiting for a reply that never comes.
    // Rule 11: a group that throws is logged and skipped — its transaction
    // rolled back, the staged rows intact, the next tick retries. Returns the
    // number of turns written or rebuilt.
    int Backend::Impl::soft_close_idle_groups(int64_t now_ms) {
        const int64_t soft_ms =
            static_cast<int64_t>(config().turn_soft_close_minutes) * 60000;
        std::vector<int> sessions;
        {
            Stmt s(db,
                "WITH g AS (SELECT session_id, MAX(received_at) AS newest_ms,"
                " MIN(created_at) AS min_ms, MAX(created_at) AS max_ms"
                " FROM messages GROUP BY session_id)"
                " SELECT g.session_id FROM g"
                " WHERE g.newest_ms < ?"
                " AND NOT EXISTS (SELECT 1 FROM turns t"
                "   WHERE t.session_id = g.session_id"
                "     AND t.started_on = g.min_ms / 1000"
                "     AND t.created_at = g.max_ms / 1000)"
                " ORDER BY g.session_id ASC");
            s.bind(1, now_ms - soft_ms);
            while (s.step()) sessions.push_back(s.column_int(0));
        }
        int written = 0;
        for (const int session_id : sessions) {
            try {
                written += assemble_one_group(session_id, /*close_group=*/false);
            } catch (const std::exception& e) {
                Diskerror::Logger::warn(std::format(
                    "soft_close_idle_groups: session {} assembly failed ({}); "
                    "staged rows kept, retrying next tick", session_id, e.what()));
            }
        }
        return written;
    }


    // X48 close trigger used by store_message — one of the three HARD closes
    // (X68; the others are a manual compaction / the boundary verb, and a
    // session end or switch through the same primitive). A hard close is the
    // only thing that deletes staged rows; after it the turn never changes.
    // The rule is unchanged (Hal's review): the turn boundary is the staged
    // group's NEWEST ASSISTANT message's created_at vs the arriving user
    // message's created_at (event time; store_message already filled
    // `new_user_created_ms` from the clock where created_ms was not
    // supplied):
    //   * no assistant message staged yet          -> the new message JOINS
    //     (the user sent more text before the agent said anything savable —
    //     "savable" = an assistant row, which by the capture contract never
    //     holds thinking or tool calls/results);
    //   * gap < kTurnGapMs (2000 ms)               -> JOINS (same exchange);
    //   * gap >= kTurnGapMs                        -> HARD CLOSE: assemble if
    //     needed + delete the staged rows, one transaction; the caller then
    //     stages the new message as a fresh group.
    // received_at plays no part here (the idle window gates only the
    // housekeeping sweep). Nothing staged, or staged with no assistant message
    // -> nothing to do. Throws propagate to store_message's guard (which logs
    // and stages the message anyway).
    void Backend::Impl::hard_close_group(int session_id, int64_t new_user_created_ms) {
        int64_t newest_assistant_ms = 0;
        {
            Stmt s(db, "SELECT MAX(created_at) FROM messages "
                       "WHERE session_id = ? AND role = 'assistant'");
            s.bind(1, session_id);
            if (!s.step() || s.is_null(0)) return;   // no assistant message -> joins
            newest_assistant_ms = s.column_int64(0);
        }
        if (new_user_created_ms - newest_assistant_ms < kTurnGapMs) return;  // joins
        assemble_one_group(session_id, /*close_group=*/true);
    }


    // X49: the compaction close — a HARD close (X68), and the definite one. A
    // host asking for compaction has certainly finished the turn, so this
    // closes ONE session's staged group immediately, ignoring the idle
    // soft-close window that gates the housekeeping sweep. The GUID is resolved
    // WITHOUT creating a session row (an unknown session has nothing staged);
    // if it resolves, the group is assembled and its staged rows deleted in one
    // transaction via assemble_one_group(close_group=true) — the same unit the
    // idle sweep and the X48 boundary trigger use, so a group with no assistant
    // message assembles with empty assistant_text and nothing staged is a clean
    // no-op (rows.empty() -> 0). Only this session's rows are touched. Throws
    // on a write failure; build_context guards it.
    int Backend::Impl::close_session_group(const std::string& session_guid) {
        if (session_guid.empty()) return 0;
        const auto sid = find_session(session_guid);   // resolve, do NOT create
        if (!sid) return 0;                            // no such session -> nothing staged
        return assemble_one_group(*sid, /*close_group=*/true);
    }

    // X77: single-quote a path for the shell (the gzip call below).
    // (X75's x75_shell_quote, renamed with the tar call it served removed.)
    static std::string x77_shell_quote(const std::string& s) {
        std::string out = "'";
        for (const char c : s) {
            if (c == '\'') out += "'\\''";
            else out += c;
        }
        return out + "'";
    }

    // X75/X77: the backup verb — see StorageBackend::backup in
    // storage_backend.h for the full contract. Snapshot first, then
    // reorganize: close open episodes, WAL-truncate checkpoint, online
    // backup API copy to a raw .db, gzip -9 it in place, VACUUM the live
    // DB. The snapshot is the safety copy that exists so the VACUUM reorg
    // (atomic in SQLite, but this is defense in depth) can be retried
    // against a pre-reorg state on disk. One connection, no transaction
    // spans the call (VACUUM forbids running inside one). The live DB keeps
    // moving afterwards: the snapshot is standalone, and a late reply that
    // lands after it takes the normal late-reply path (X22/X23).
    BackupResult Backend::Impl::backup(const BackupOptions& opts) {
        BackupResult out;
        auto notify = [&](const std::string& phase) {
            if (opts.progress) opts.progress(phase);
        };

        // 1. Close every open episode. For each session
        // with an open episode, run the X55 boundary verb's synchronous
        // half — close_session_group, the hard close that assembles the
        // staged group into its turn (do NOT re-implement it) — then seal
        // the open episode's span at the session's last activity:
        // MAX(turns.created_at), falling back to span_start when the
        // session has no turns. The summarizer's async episode-close needs
        // inference and cannot be awaited here; the sealed row keeps its
        // derived text flowing through the late-reply machinery. A
        // per-session failure warns and the loop continues (rule 11).
        notify("closing open episodes");
        {
            std::vector<std::string> guids;
            {
                Stmt s(db, "SELECT DISTINCT s.guid FROM sessions s "
                           "JOIN episodes e USING(session_id) "
                           "WHERE e.span_end IS NULL");
                while (s.step()) guids.push_back(s.column_text(0));
            }
            for (const auto& guid : guids) {
                try {
                    close_session_group(guid);
                    const auto sid = find_session(guid);
                    if (!sid) continue;
                    Stmt u(db,
                        "UPDATE episodes SET span_end = COALESCE("
                        "  (SELECT MAX(created_at) FROM turns WHERE session_id = ?),"
                        "  span_start) "
                        "WHERE session_id = ? AND span_end IS NULL");
                    u.bind(1, *sid).bind(2, *sid);
                    if (!u.exec()) {
                        Diskerror::Logger::warn(std::format(
                            "backup: open-episode close failed for session {}: {}",
                            guid, sqlite3_errmsg(db)));
                        continue;
                    }
                    out.sessions_closed += sqlite3_changes(db);
                } catch (const std::exception& e) {
                    Diskerror::Logger::warn(std::format(
                        "backup: open-episode close failed for session {}: {}",
                        guid, e.what()));
                }
            }
            if (out.sessions_closed > 0) invalidate_episode_cache();
        }

        // 2. WAL -> main, empty the WAL file. A warning only: the online
        //    backup API reads through the source connection and is correct
        //    even with a WAL that refuses to drain (a reader holds it open).
        notify("flushing WAL");
        {
            Stmt ck(db, "PRAGMA wal_checkpoint(TRUNCATE)");
            bool drained = false;
            if (ck.step()) drained = ck.column_int(0) == 0;
            if (!drained)
                Diskerror::Logger::warn(
                    "backup: wal_checkpoint(TRUNCATE) did not drain; the "
                    "snapshot is still correct");
        }

        // 3. Resolve the target. Explicit --to wins (a leading ~ expands;
        // a .gz suffix is rejected — the command gzips the target itself);
        // the default is a sibling of memories.db under the base dir, named
        // with an ISO-like UTC stamp (no colons): memories-2026-12-06T14-18-33Z.db.
        // An existing target — the raw .db or its .db.gz — is refused; the
        // user re-runs with --to.
        std::string target;
        if (!opts.to.empty()) {
            target = expand_path(opts.to);
            if (target.size() >= 3 && target.compare(target.size() - 3, 3, ".gz") == 0)
                throw std::invalid_argument(
                    "backup target must not end in .gz; the command gzips it");
        } else {
            // Local time with ISO offset, colons preserved (macOS/Unix FS accept them):
            //   memories_2026-12-05T14:29:37-08:00.db
            char stamp[32] = {0};
            char off[8]    = {0};
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_r(&now, &local);
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S", &local);
            std::strftime(off,   sizeof(off),   "%z",                &local);
            // %z yields "-0800"; splice the colon -> "-08:00".
            std::string offset = off;
            if (offset.size() == 5) offset.insert(3, ":");
            target = ragger_base_dir() + "/memories_" + stamp + offset + ".db";
        }
        std::error_code ec;
        if (auto abs = fs::absolute(target, ec); !ec) target = abs.string();
        if (fs::exists(target))
            throw std::invalid_argument("backup target exists: " + target);
        if (fs::exists(target + ".gz"))
            throw std::invalid_argument("backup target exists: " + target + ".gz");

        // 4. Online backup API -> raw .db copy.
        notify("copying database");
        {
            sqlite3* dst = nullptr;
            if (sqlite3_open(target.c_str(), &dst) != SQLITE_OK) {
                const std::string err = dst ? sqlite3_errmsg(dst) : "open failed";
                sqlite3_close(dst);
                fs::remove(target, ec);   // best effort: no partial file survives
                throw std::runtime_error("backup: open target: " + err);
            }
            sqlite3_backup* bk = sqlite3_backup_init(dst, "main", db, "main");
            if (!bk) {
                const std::string err = sqlite3_errmsg(dst);
                sqlite3_close(dst);
                fs::remove(target, ec);
                throw std::runtime_error("backup: backup_init: " + err);
            }
            // Copy in one shot (-1 = all pages). For very large DBs we could
            // step, but backup pauses writers per page block; one call is
            // fine for a desktop-size DB and the simplest code path.
            const int rc = sqlite3_backup_step(bk, -1);
            sqlite3_backup_finish(bk);
            if (rc != SQLITE_DONE) {
                const std::string err = sqlite3_errmsg(dst);
                sqlite3_close(dst);
                fs::remove(target, ec);
                throw std::runtime_error("backup: backup_step: " + err);
            }
            sqlite3_close(dst);
        }

        // 5. gzip -9 in place: <target>.db becomes <target>.db.gz.
        notify("compressing");
        {
            const std::string cmd = "gzip -9 " + x77_shell_quote(target);
            const int rc = std::system(cmd.c_str());
            if (rc != 0) {
                fs::remove(target, ec);           // raw .db
                fs::remove(target + ".gz", ec);   // partial .gz
                throw std::runtime_error("backup: gzip -9 failed (rc=" +
                                         std::to_string(rc) + ")");
            }
        }
        out.db_path = target + ".gz";
        if (auto sz = fs::file_size(out.db_path, ec); !ec)
            out.db_bytes = static_cast<int64_t>(sz);

        // 6. VACUUM live. Status is reported, never thrown: the gzipped
        // snapshot is already on disk, so a failed reorg must not fail the
        // backup (rule 11) — it can simply be retried.
        notify("compacting live database");
        try {
            if (!Stmt(db, "VACUUM").exec())
                throw std::runtime_error(sqlite3_errmsg(db));
            out.vacuum_ok = true;
        } catch (const std::exception& e) {
            out.vacuum_ok = false;
            out.vacuum_error = e.what();
            Diskerror::Logger::warn(std::format(
                "backup: VACUUM on live DB failed ({}); snapshot {} is safe",
                e.what(), out.db_path));
        }

        // 7. Flush WAL again: VACUUM in WAL mode rewrites every page through
        //    the WAL, so without a checkpoint here the WAL balloons to roughly
        //    the DB's size until the next auto-checkpoint. Drain it now.
        if (out.vacuum_ok) {
            notify("flushing WAL after VACUUM");
            Stmt ck(db, "PRAGMA wal_checkpoint(TRUNCATE)");
            bool drained = false;
            if (ck.step()) drained = ck.column_int(0) == 0;
            if (!drained)
                Diskerror::Logger::warn(
                    "backup: post-VACUUM wal_checkpoint(TRUNCATE) did not "
                    "drain; the WAL will shrink on the next auto-checkpoint");
        }
        return out;
    }


    // Shared implementation for turn queries over a session GUID.
    // asc=true → oldest-first (ORDER BY turn_id ASC, no limit).
    // asc=false → newest-first (ORDER BY timestamp DESC, turn_id DESC) with optional limit.
    std::vector<TurnRecord> Backend::Impl::turns_by_session_impl(
            const std::string& session_guid, bool asc, int limit) {
        std::vector<TurnRecord> out;
        if (session_guid.empty()) return out;
        // §1b-1 (X40): the turns ingredient orders and timestamps by
        // started_on, never created_at — created_at is the END of the
        // exchange and moves when a late reply rebuilds the turn, which
        // would reshuffle the walk and the tail `skip`. started_on is
        // NULL for rows written before X32, so COALESCE falls back to
        // created_at there. The ascending (import) path is unchanged.
        // turn_summaries_by_session_desc renders the same COALESCE so
        // the walk's consumed_turn_ts link stays exact.
        const std::string ts_expr = asc
            ? "datetime(t.created_at,'unixepoch','localtime')"
            : "datetime(COALESCE(t.started_on, t.created_at),'unixepoch','localtime')";
        std::string sql =
            "SELECT t.turn_id, t.user_text, t.assistant_text, m.name, "
            "       " + ts_expr + " "
            "FROM turns t "
            "JOIN sessions ss ON t.session_id = ss.session_id "
            "LEFT JOIN models m ON t.model_id = m.model_id "
            "WHERE ss.guid = ? ";
        sql += asc ? "ORDER BY t.turn_id ASC"
                   : "ORDER BY COALESCE(t.started_on, t.created_at) DESC, t.turn_id DESC";
        if (limit > 0) sql += " LIMIT ?";
        Stmt s(db, sql);
        s.bind(1, session_guid);
        if (limit > 0) s.bind(2, limit);
        while (s.step()) {
            out.push_back({
                s.column_int(0),
                s.column_text(1),
                s.column_text(2),
                s.column_text(3),
                s.column_text(4),
                session_guid
            });
        }
        return out;
    }


    /// All turns belonging to a session GUID, oldest first.
    std::vector<TurnRecord> Backend::Impl::turns_by_session(const std::string& session_guid) {
        return turns_by_session_impl(session_guid, true);
    }


    // Finalize a partial turn: merge assistant_text with the shared same-
    // exchange rule (LR S57 — never overwrite differing content), (re)embed
    // the exchange, and record the model. Returns false if the turn doesn't
    // exist. Re-embed/index happen only when the stored text changed.
    bool Backend::Impl::finalize_turn(int turn_id, const std::string& assistant_text,
                       const std::string& model_name) {
        Stmt g(db, "SELECT user_text, assistant_text FROM turns WHERE turn_id = ?");
        g.bind(1, turn_id);
        std::string u, prev_a;
        bool found = false;
        if (g.step()) {
            found = true;
            u = g.column_text(0);
            prev_a = g.column_text(1);          // "" when NULL
        }
        if (!found) return false;

        const std::optional<std::string> merged =
            merge_assistant_text(prev_a, normalize_path(assistant_text));
        if (!merged) return true;               // already held: no write, no re-embed
        const std::string a = *merged;
        int model_id  = get_or_create_model(model_name);
        auto emb = require_embedder().encode(turn_embed_text(u, a));

        Transaction tx(db);  // row + postings atomic (B §1.3)
        Stmt s(db,
            "UPDATE turns SET assistant_text = ?, embedding_version = ?, embedding = ?, "
            "model_id = COALESCE(?, model_id) WHERE turn_id = ?");
        s.bind(1, a);
        bind_embedding_version(s.raw(), 2, emb);
        bind_embedding(s.raw(), 3, emb);
        if (model_id) s.bind(4, model_id); else s.bind_null(4);
        s.bind(5, turn_id);
        if (!s.exec()) return false;  // tx rolls back on scope exit
        text_index_->index_record("turns", turn_id, u + "\n" + a);
        tx.commit();
        invalidate_raw_turn_cache();  // LR S75
        return true;
    }


    // PHASE8: the old summary-store entry point is gone — importers write rows of
    // kind='note' through store_knowledge (caller tags + `imported`); the
    // generic store() above covers the free-text path.


    // Shared INSERT for both write paths (PHASE7 B.3): the structured path
    // (store_knowledge) and the legacy store_decision wrapper. Returns the new
    // knowledge_id. `trigger` NULL for the legacy path — the trigger-required
    // rule lives in store_knowledge's validation, NOT here, exactly as the
    // old store_decision bypassed store_structured_row's checks.
    int Backend::Impl::insert_knowledge_row(const std::string& kind,
                                            const std::string& text,
                                            const std::string& status,
                                            const std::string& tags,
                                            const std::string& trigger,
                                            const std::string& rationale,
                                            const std::string& scope,
                                            std::optional<int> supersedes,
                                            std::optional<int> session_id,
                                            std::optional<int> model_id,
                                            int64_t created_at,
                                            const std::vector<float>& emb) {
        Stmt ins(db,
            "INSERT INTO knowledge (kind, text, status, tags, trigger, rationale, scope,"
            " supersedes, session_id, model_id, created_at, embedding_version, embedding)"
            " VALUES (?,?,?,?,?,?,?,?,?,?,?, ?,?)");
        ins.bind(1, kind);
        ins.bind(2, text);
        ins.bind(3, status);
        ins.bind(4, tags);
        if (trigger.empty()) ins.bind_null(5); else ins.bind(5, trigger);
        if (rationale.empty()) ins.bind_null(6); else ins.bind(6, rationale);
        if (scope.empty())     ins.bind_null(7); else ins.bind(7, scope);
        if (supersedes)  ins.bind(8, *supersedes); else ins.bind_null(8);
        if (session_id)  ins.bind(9, *session_id); else ins.bind_null(9);
        if (model_id)    ins.bind(10, *model_id);  else ins.bind_null(10);
        ins.bind(11, created_at);
        // Deferred writes arrive with an empty emb: bind_embedding* is the
        // single NULL choke point (B m10 — the old defer_embedding branch
        // here duplicated what the binders already do).
        bind_embedding_version(ins.raw(), 12, emb);
        bind_embedding(ins.raw(), 13, emb);
        if (!ins.exec())
            throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
        return static_cast<int>(sqlite3_last_insert_rowid(db));
    }


    // ---- store_decision: legacy Level 6 curated decision/lesson ----------
    // Thin wrapper over knowledge(kind='decision') WITHOUT the trigger rule
    // (used by the importers — none of which ever supplied a trigger; X19 took
    // /store category=decision and `ragger decision add` off this path).
    // defer_embedding leaves embedding NULL.
    int Backend::Impl::store_decision(const std::string& text, const std::string& status,
                       const std::string& tags,
                       const std::string& source_timestamp,
                       bool defer_embedding) {
        // PHASE9B step 6: the same status contract store() enforces (the CLI
        // used to accept e.g. "roadmap" here; that is Reid's dropped-status
        // ruling applied consistently). Embed OUTSIDE the transaction; insert
        // + index INSIDE it, so an indexing failure never leaves a committed,
        // unindexed row.
        const std::string eff_status = status.empty() ? "current" : status;
        validate_creatable_status(eff_status);
        std::string t = normalize_path(strip_decision_number_prefix(text));
        std::vector<float> emb;
        if (!defer_embedding) emb = require_embedder().encode(t);
        int did = 0;
        {
            Transaction txn(db);
            did = insert_knowledge_row(
                "decision", t, eff_status, tags,
                /*trigger=*/"", /*rationale=*/"", /*scope=*/"",
                /*supersedes=*/std::nullopt, /*session_id=*/std::nullopt,
                /*model_id=*/std::nullopt, resolve_epoch(source_timestamp),
                emb);
            text_index_->index_record("knowledge", did, t);
            txn.commit();
        }
        invalidate_knowledge_cache();
        return did;
    }


    // ---- store_knowledge: the ONE structured write path (PHASE7 B.1) ------
    // Replaces store_structured_decision + store_insight (and their
    // StructuredRowSpec): kind selects the rules via status::kKinds —
    // decision requires a trigger, insight requires evidence, note neither.
    // supersedes may point at ANY kind (insight -> decision promotion).
    // Order matters (EXACTLY as the old path):
    //   1. validate everything that can be checked without writing,
    //   2. embed OUTSIDE the transaction (the embedder can take 100+ ms and
    //      we must not hold a write lock across it),
    //   3. Transaction: INSERT; flip the superseded row; link evidence;
    //      index; commit().
    // Any throw inside step 3 rolls back, so a failed evidence link never
    // leaves a half-written row or an orphaned 'superseded' flip.
    KnowledgeResult Backend::Impl::store_knowledge(const KnowledgeInput& in) {
        auto trim = [](const std::string& s) {
            size_t a = s.find_first_not_of(" \t\r\n");
            if (a == std::string::npos) return std::string();
            size_t b = s.find_last_not_of(" \t\r\n");
            return s.substr(a, b - a + 1);
        };
        const std::string text    = normalize_path(strip_decision_number_prefix(trim(in.text)));
        const std::string trigger = trim(in.trigger);
        const std::string status  = in.status.empty() ? "current" : in.status;

        // ---- 1. validate ----------------------------------------------
        const status::KindRule* rule = status::find_kind(in.kind);
        if (!rule)
            throw std::invalid_argument("kind must be one of: decision, insight, note");
        const std::string_view noun = rule->noun;
        if (text.empty())
            throw std::invalid_argument(std::format("{} text is required", noun));
        if (rule->trigger_required && trigger.empty())
            throw std::invalid_argument(std::format("{} trigger is required", noun));
        if (rule->evidence_required && in.evidence.empty())
            throw std::invalid_argument(std::format(
                "{} requires at least one evidence episode_id", noun));
        // Statuses a NEW row may start in. 'superseded' and 'retired' are
        // reached only by curation, never on create.
        validate_creatable_status(status);

        if (in.supersedes) {
            Stmt st(db, "SELECT status FROM knowledge WHERE knowledge_id = ?");
            st.bind(1, *in.supersedes);
            if (!st.step())
                throw std::invalid_argument(std::format(
                    "supersedes: knowledge {} does not exist", *in.supersedes));
            const std::string old_status = st.column_text(0);
            if (old_status == "superseded" || old_status == "retired")
                throw std::invalid_argument(std::format(
                    "supersedes: knowledge {} is already {}", *in.supersedes, old_status));
        }

        // LR S80 (D2) + X74: evidence references EPISODES and (X74) document
        // chunks. Episode refs must name an existing episode with non-empty
        // text, OR an OPEN episode (span_end NULL — created by the first user
        // message; citing "what we are discussing now" is the point). The
        // id-0 sentinel ("episode:current") resolves against the request's
        // session first; no session / no open episode is a client error.
        // Document refs must name an existing documents row whose document
        // (source) carries the cited chunk_index; the resolved ref points at
        // the chunk row so one KDE row lands per cited chunk.
        std::optional<int> session_id;
        if (!in.session_guid.empty()) {
            // Look up only -- never create a session from here. An unknown
            // GUID just means no provenance link (NULL), not an error.
            session_id = find_session(in.session_guid);
        }

        std::vector<EvidenceRef> evidence;
        evidence.reserve(in.evidence.size());
        for (const auto& ev : in.evidence) {
            if (ev.kind == EvidenceRef::Kind::Episode) {
                if (ev.id == 0) {
                    int open_id = 0;
                    if (session_id) {
                        Stmt q(db, "SELECT episode_id FROM episodes "
                                   "WHERE session_id = ? AND span_end IS NULL LIMIT 1");
                        q.bind(1, *session_id);
                        if (q.step()) open_id = q.column_int(0);
                    }
                    if (!open_id)
                        throw std::invalid_argument(
                            "episode:current: no open episode for this session");
                    evidence.push_back({EvidenceRef::Kind::Episode, open_id, -1});
                    continue;
                }
                Stmt st(db, "SELECT 1 FROM episodes "
                            "WHERE episode_id = ? AND (text != '' OR span_end IS NULL)");
                st.bind(1, ev.id);
                if (!st.step())
                    throw std::invalid_argument(std::format(
                        "evidence: episode {} does not exist or is empty", ev.id));
                evidence.push_back(ev);
            } else {
                if (ev.chunk_index < 0)
                    throw std::invalid_argument(
                        "document evidence requires a non-negative chunk_index");
                // The chunks table is `documents` (one row per chunk; the
                // document identity is its document_source_id). The anchor
                // row ev.id must exist and the cited chunk must exist in the
                // same document; the ref is rewritten to the chunk row so
                // each cited chunk gets its own KDE row.
                Stmt st(db,
                    "SELECT c.document_id, COALESCE(s.path, '') "
                    "FROM documents a "
                    "JOIN documents c ON c.document_source_id = a.document_source_id "
                    "LEFT JOIN document_sources s ON s.document_source_id = c.document_source_id "
                    "WHERE a.document_id = ? AND c.chunk_index = ?");
                st.bind(1, ev.id);
                st.bind(2, ev.chunk_index);
                if (!st.step())
                    throw std::invalid_argument(std::format(
                        "evidence: document {} has no chunk {}", ev.id, ev.chunk_index));
                EvidenceRef resolved = ev;
                resolved.id = st.column_int(0);
                evidence.push_back(resolved);
            }
        }

        // ---- 2. embed (outside the transaction) ------------------------
        // MUST equal kKnowledgeEmbedTextSQL's result for this row, so a
        // housekeeping re-embed produces the same vector. (The SQL CASE
        // collapses to bare `text` when trigger is NULL/empty — insights
        // and notes allow that; decisions never reach the empty branch.)
        const std::string embed_text =
            trigger.empty() ? text : trigger + "\n" + text;
        auto emb = require_embedder().encode(embed_text);

        // ---- 2b. resolve the producing model (X73) ----------------------
        // Fallback source order for knowledge.model_id:
        //   1. Request's explicit "model" (parsed in agent_parse).
        //   2. Session's newest message with a non-NULL model_id.
        //   3. Session's newest turn's model_id if (2) is NULL.
        //   4. NULL — honest when nothing is known.
        // `in` is a const-ref (many callers pass a temporary), so resolve
        // into a local copy and never mutate the caller's KnowledgeInput.
        KnowledgeInput in_resolved = in;
        if (in_resolved.model_name.empty() && !in_resolved.session_guid.empty()) {
            // (2) The session's newest message carrying a model_id.
            Stmt q(db,
                "SELECT m.name FROM messages me "
                "JOIN sessions s ON me.session_id = s.session_id "
                "LEFT JOIN models m ON me.model_id = m.model_id "
                "WHERE s.guid = ? AND me.model_id IS NOT NULL "
                "ORDER BY me.message_id DESC LIMIT 1");
            q.bind(1, in_resolved.session_guid);
            if (q.step() && !q.is_null(0))
                in_resolved.model_name = q.column_text(0);
            // (3) No message model — try the session's newest turn's model.
            if (in_resolved.model_name.empty()) {
                Stmt t(db,
                    "SELECT m.name FROM turns t "
                    "JOIN sessions s ON t.session_id = s.session_id "
                    "LEFT JOIN models m ON t.model_id = m.model_id "
                    "WHERE s.guid = ? AND t.model_id IS NOT NULL "
                    "ORDER BY t.turn_id DESC LIMIT 1");
                t.bind(1, in_resolved.session_guid);
                if (t.step() && !t.is_null(0))
                    in_resolved.model_name = t.column_text(0);
            }
            // (4) Still empty -> stay empty (NULL knowledge.model_id).
        }

        // ---- 3. write ---------------------------------------------------
        KnowledgeResult out;
        out.kind = in.kind;
        {
            Transaction txn(db);
            out.id = insert_knowledge_row(
                in.kind, text, status, in.tags, trigger, trim(in.rationale),
                trim(in.scope), in.supersedes, session_id,
                in_resolved.model_name.empty() ? std::optional<int>{}
                                      : std::optional<int>(get_or_create_model(in_resolved.model_name)),
                resolve_epoch(in.source_timestamp), emb);

            if (in.supersedes) {
                Stmt up(db, "UPDATE knowledge SET status = 'superseded' WHERE knowledge_id = ?");
                up.bind(1, *in.supersedes);
                if (!up.exec())
                    throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
                out.superseded = *in.supersedes;
            }

            for (const auto& ev : evidence) {
                if (ev.kind == EvidenceRef::Kind::Episode) {
                    // OR IGNORE: a caller listing the same id twice is harmless.
                    Stmt evs(db, "INSERT OR IGNORE INTO knowledge_episode_evidence "
                                 "(knowledge_id, episode_id) VALUES (?,?)");
                    evs.bind(1, out.id);
                    evs.bind(2, ev.id);
                    if (!evs.exec())
                        throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
                } else {
                    // X74: one row per cited chunk. document_source_path is
                    // snapshotted from the documents row inside the write so
                    // the citation survives delete-doc (document_id goes NULL
                    // via the FK; the path and chunk_index breadcrumbs stay).
                    Stmt evs(db,
                        "INSERT OR IGNORE INTO knowledge_document_evidence "
                        "(knowledge_id, document_id, document_source_path, chunk_index) "
                        "VALUES (?,?,?,?)");
                    evs.bind(1, out.id);
                    evs.bind(2, ev.id);
                    Stmt p(db, "SELECT COALESCE(s.path, '') FROM documents d "
                               "LEFT JOIN document_sources s "
                               "  ON s.document_source_id = d.document_source_id "
                               "WHERE d.document_id = ?");
                    p.bind(1, ev.id);
                    p.step();   // validation above guarantees the row
                    evs.bind(3, p.column_text(0));
                    evs.bind(4, ev.chunk_index);
                    if (!evs.exec())
                        throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
                }
            }

            text_index_->index_record("knowledge", out.id, embed_text);
            txn.commit();
        }
        invalidate_knowledge_cache();

        // ---- possible_supersedes hint (Phase 2 step 5) -------------------
        // Flag only: up to 3 OTHER active rows of kind decision|insight (a
        // note is never a hint target) whose embedding cosine with the new
        // row reaches decision_supersede_threshold. The row the call already
        // superseded is skipped. NO row is ever changed here.
        if (in.kind != "note") {
            std::vector<int> exclude{out.id};
            if (out.superseded) exclude.push_back(*in.supersedes);
            out.possible_supersedes = supersede_hints(
                emb, exclude, "kind IN ('decision','insight')");
        }
        return out;
    }


    // X73: one-shot knowledge.model_id filler. A candidate is a knowledge row
    // with model_id IS NULL AND session_id IS NOT NULL. For each, resolve the
    // producing model from the session: the MODE of its turns.model_id (ties
    // broken by the newest turn), else the newest messages.model_id. Write
    // only where a value is found; rows already carrying a model_id are never
    // in the candidate set. Commits per 500 rows so an interrupt keeps prior
    // progress. dry_run resolves and counts but writes nothing.
    KnowledgeModelBackfillResult Backend::Impl::backfill_knowledge_model_id(bool dry_run) {
        KnowledgeModelBackfillResult res;

        // Snapshot candidates first: never iterate a cursor we also UPDATE.
        std::vector<std::pair<int,int>> rows;   // (knowledge_id, session_id)
        {
            Stmt sel(db,
                "SELECT knowledge_id, session_id FROM knowledge "
                "WHERE model_id IS NULL AND session_id IS NOT NULL "
                "ORDER BY knowledge_id");
            while (sel.step())
                rows.emplace_back(sel.column_int(0), sel.column_int(1));
        }
        res.candidates = static_cast<int>(rows.size());

        // Resolve one session's model_id: mode of turns, else newest message.
        auto resolve = [this](int session_id) -> std::optional<int> {
            {
                Stmt q(db,
                    "SELECT model_id FROM turns "
                    "WHERE session_id = ? AND model_id IS NOT NULL "
                    "GROUP BY model_id "
                    "ORDER BY COUNT(*) DESC, MAX(turn_id) DESC LIMIT 1");
                q.bind(1, session_id);
                if (q.step()) return q.column_int(0);
            }
            {
                Stmt q(db,
                    "SELECT model_id FROM messages "
                    "WHERE session_id = ? AND model_id IS NOT NULL "
                    "ORDER BY message_id DESC LIMIT 1");
                q.bind(1, session_id);
                if (q.step()) return q.column_int(0);
            }
            return std::nullopt;
        };

        const size_t BATCH = 500;
        for (size_t start = 0; start < rows.size(); start += BATCH) {
            size_t end = start + BATCH;
            if (end > rows.size()) end = rows.size();
            if (dry_run) {
                for (size_t i = start; i < end; ++i) {
                    if (resolve(rows[i].second)) ++res.updated;
                    else ++res.still_null;
                }
                continue;
            }
            Transaction txn(db);
            for (size_t i = start; i < end; ++i) {
                const auto [kid, sid] = rows[i];
                auto model_id = resolve(sid);
                if (!model_id) { ++res.still_null; continue; }
                Stmt upd(db,
                    "UPDATE knowledge SET model_id = ? "
                    "WHERE knowledge_id = ? AND model_id IS NULL");
                upd.bind(1, *model_id);
                upd.bind(2, kid);
                if (upd.exec()) ++res.updated;
                else ++res.still_null;   // lost a concurrent fill — leave it
            }
            txn.commit();
        }
        return res;
    }


    // Cosine near-duplicate scan over active knowledge rows (Phase 2 step 5;
    // PHASE7: one table, optional kind restriction). Purely
    // vector-based on purpose: a near-duplicate ruling is exactly what this
    // looks like in embedding space, and FTS overlap is already guaranteed
    // by the shared trigger vocabulary. Returns up to 3 (id, cosine) pairs at
    // or above decision_supersede_threshold, highest first. Never changes a row.
    std::vector<std::pair<int,float>> Backend::Impl::supersede_hints(
            const std::vector<float>& emb,
            const std::vector<int>& exclude_ids,
            const char* kind_filter) {
        std::vector<std::pair<int,float>> scored;
        if (emb.empty()) return scored;
        Eigen::Map<const Eigen::VectorXf> v(emb.data(), static_cast<int>(emb.size()));
        float vnorm = v.norm();
        if (vnorm <= 1e-12f) return scored;
        const float threshold = config().decision_supersede_threshold;
        const int expected_dims = config().embedding_dimensions;
        int blob_bad = 0, bad_first_id = 0, bad_first_bytes = 0;
        std::string sql =
            "SELECT knowledge_id, embedding FROM knowledge WHERE status IN (" +
            status::in_list_sql(status::kSearchActive) + ") ";
        if (kind_filter) sql += std::format("  AND ({}) ", kind_filter);
        for (size_t i = 0; i < exclude_ids.size(); ++i)
            sql += std::format("  AND knowledge_id != ? ");
        sql += "  AND embedding IS NOT NULL";
        Stmt s(db, sql);
        for (size_t i = 0; i < exclude_ids.size(); ++i)
            s.bind(static_cast<int>(i) + 1, exclude_ids[i]);
        while (s.step()) {
            const int bad_before = blob_bad;
            std::vector<float> other = decode_embedding_blob(
                s.column_blob(1), s.column_bytes(1), expected_dims,
                "knowledge", s.column_int(0), blob_bad);
            if (blob_bad > bad_before && bad_before == 0) {
                bad_first_id = s.column_int(0);
                bad_first_bytes = s.column_bytes(1);
            }
            if (static_cast<int>(other.size()) != expected_dims) continue;
            Eigen::Map<Eigen::VectorXf> o(other.data(), expected_dims);
            float onorm = o.norm();
            if (onorm <= 1e-12f) continue;   // zero/undecodable vector
            float cos = (v.dot(o)) / (vnorm * onorm);
            if (cos >= threshold) scored.emplace_back(s.column_int(0), cos);
        }
        // One warn line per scan: first offender's details plus the total (S39).
        if (blob_bad > 0) {
            Diskerror::Logger::warn(std::format(
                "[cache] knowledge row {}: undecodable embedding blob ({} bytes, "
                "expected {}-dim {}); using zero vector; "
                "{} undecodable embedding(s) in knowledge",
                bad_first_id, bad_first_bytes, expected_dims,
                vector_codec::to_string(vtype_), blob_bad));
        }
        std::sort(scored.begin(), scored.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        if (scored.size() > 3) scored.resize(3);
        return scored;
    }


    std::vector<std::pair<int,float>> Backend::Impl::possible_supersedes_for_text(
            const std::string& text) {
        if (!embedder || !embedder->ready() || text.empty())
            return {};                       // degraded: no hints (per P2 rule)
        return supersede_hints(require_embedder().encode(text), {});
    }


    // ---- catch-up / recipe helpers ------------------------------------
    // Turns lacking a turn summary, linked by (session_id, timestamp).
    // LEFT JOIN keeps turns whose summary row doesn't exist; ordered
    // newest-first so the summarizer works on the most recently active
    // turns first. This matters most for a manual resummarize (nulling
    // model_id on a batch of `summaries` rows via direct SQL): the turns
    // the user actually cares about right now are usually the recent
    // ones, and with catch_up_batch_size capping each tick, newest-first
    // means those show up with real summaries soonest instead of waiting
    // behind a long tail of old backlog.
    std::vector<TurnRecord> Backend::Impl::unsummarized_turns(int limit) {
        std::vector<TurnRecord> out;
        std::string sql =
            "SELECT t.turn_id, t.user_text, t.assistant_text, m.name, "
            "       datetime(t.created_at,'unixepoch','localtime'), COALESCE(ss.guid, '') "
            "FROM turns t "
            "LEFT JOIN turn_summaries ts ON ts.turn_id = t.turn_id "
            "LEFT JOIN models m ON t.model_id = m.model_id "
            "LEFT JOIN sessions ss ON t.session_id = ss.session_id "
            "WHERE ts.turn_id IS NULL "
            "  AND t.assistant_text IS NOT NULL "
            "ORDER BY t.created_at DESC, t.turn_id DESC";
        if (limit > 0) sql += " LIMIT ?";
        Stmt s(db, sql);
        if (limit > 0) s.bind(1, limit);
        while (s.step()) {
            out.push_back({
                s.column_int(0),
                s.column_text(1),
                s.column_text(2),
                s.column_text(3),
                s.column_text(4),
                s.column_text(5)
            });
        }
        return out;
    }


    // ---- turn_id-based turn_summaries helpers (v0.12.0) ----------------
    bool Backend::Impl::turn_summary_exists(int turn_id) const {
        Stmt s(db, "SELECT 1 FROM turn_summaries WHERE turn_id = ? LIMIT 1");
        s.bind(1, turn_id);
        return s.step();
    }


    // Housekeeping retry for poison-abandoned turns: mark_turn_summarized()
    // permanently stamps a turn_summaries row with model "bad" and text=''
    // when a turn hits max_turn_failures (summarizer_service.cpp). That row
    // deliberately blocks re-enqueue via unsummarized_turns()'s LEFT JOIN
    // exclusion -- otherwise a persistently-poison turn would spin forever.
    // But whatever caused the failure (inference outage, config regression)
    // may since be fixed, and there's no other path back for these turns.
    // Deleting the abandoned row here lets the turn fall back into
    // unsummarized_turns()'s normal candidate set on the very next
    // enqueue_catch_up() pass, giving it a fresh set of max_turn_failures
    // attempts. LR S63: the trivial-turn skip is gone, so the ONLY writer
    // of ''-text rows is this poison-abandon path (model "bad"); legacy DBs
    // may still hold old "(skipped)" markers, which are likewise NOT touched
    // (never "bad"), so this only targets genuine poison-abandon rows.
    //
    // PHASE9A: a row whose text IS NULL is also reset. NULL means "unset" (an
    // '' row means "known empty"/done), and the 29 legacy rows in this state
    // carry no summary at all, so deleting the placeholder loses nothing and
    // lets the turn be summarized for real. Before this, such rows matched
    // neither the '' predicate here nor unsummarized_turns()'s no-row test and
    // stayed stuck forever. Only rows whose turn still exists are touched.
    int Backend::Impl::reset_abandoned_turn_summaries(int limit) {
        // SQLite's DELETE doesn't support ORDER BY/LIMIT without a special
        // build flag (SQLITE_ENABLE_UPDATE_DELETE_LIMIT), which we don't
        // assume is compiled in. Select target ids first, then delete by id.
        std::vector<int> ids;
        {
            std::string sel =
                "SELECT ts.turn_summary_id FROM turn_summaries ts "
                "JOIN models m ON m.model_id = ts.summary_model_id "
                "WHERE ts.turn_id IS NOT NULL "
                "  AND ((m.name = 'bad' AND ts.text = '') OR ts.text IS NULL) "
                "ORDER BY ts.turn_summary_id ASC";
            if (limit > 0) sel += " LIMIT ?";
            Stmt s(db, sel);
            if (limit > 0) s.bind(1, limit);
            while (s.step()) ids.push_back(s.column_int(0));
        }
        if (ids.empty()) return 0;

        std::string placeholders;
        for (size_t i = 0; i < ids.size(); ++i)
            placeholders += (i ? ",?" : "?");
        Stmt d(db, "DELETE FROM turn_summaries WHERE turn_summary_id IN (" + placeholders + ")");
        for (size_t i = 0; i < ids.size(); ++i)
            d.bind(static_cast<int>(i + 1), ids[i]);
        if (!d.exec())
            throw std::runtime_error(std::format("reset_abandoned_turn_summaries delete: {}",
                                                 sqlite3_errmsg(db)));
        invalidate_turn_cache();
        return static_cast<int>(ids.size());
    }


    // ---- LR S66/S67 back-fill primitives ---------------------------------
    // Selection is pure SELECT (a --dry-run pass counts these and stops).
    // The writers follow the repo's established order: embed OUTSIDE the
    // transaction, UPDATE + index_record INSIDE it, so a failed index never
    // leaves a committed row with stale terms (S37 contract).
    std::vector<int>
    Backend::Impl::episode_backfill_candidates(const std::string& model_name,
                                               const std::vector<int>& ids,
                                               bool all) {
        std::vector<int> out;
        // Belt for a direct call: the verb refuses earlier when nothing is set.
        if (!all && model_name.empty() && ids.empty()) return out;
        std::string sql =
            "SELECT e.episode_id FROM episodes e "
            "LEFT JOIN models em ON em.model_id = e.model_id "
            // span_end IS NOT NULL = CLOSED. An OPEN episode has no final
            // membership, so re-summarizing it is meaningless in every mode:
            // the close would overwrite the text anyway. Deliberately NOT
            // "text != ''": a closed episode whose text came out empty
            // (inference died mid-close) is exactly the row this verb should
            // repair, and a text filter would hide it forever.
            "WHERE e.locked = 0 AND e.span_end IS NOT NULL";
        if (all) {
            sql += " ORDER BY e.episode_id ASC";
            Stmt sa(db, sql);
            while (sa.step()) out.push_back(sa.column_int(0));
            return out;
        }
        sql += " AND (";
        std::vector<std::string> conds;
        if (!model_name.empty()) conds.push_back("ifnull(em.name,'') = ?");
        if (!ids.empty()) {
            std::string ph;
            for (size_t i = 0; i < ids.size(); ++i) ph += (i ? ",?" : "?");
            conds.push_back("e.episode_id IN (" + ph + ")");
        }
        sql += conds[0];
        for (size_t i = 1; i < conds.size(); ++i) sql += " OR " + conds[i];
        sql += ") ORDER BY e.episode_id ASC";
        Stmt s(db, sql);
        int p = 1;
        if (!model_name.empty()) { s.bind(p, model_name); ++p; }
        for (int id : ids) { s.bind(p, id); ++p; }
        while (s.step()) out.push_back(s.column_int(0));
        return out;
    }

    std::vector<Backend::Impl::TurnSummaryBackfillCandidate>
    Backend::Impl::turn_summary_backfill_candidates(const std::string& kind,
                                          const std::string& model_name,
                                          const std::vector<int>& ids,
                                          bool all) {
        std::vector<TurnSummaryBackfillCandidate> out;
        std::string sql =
            "SELECT ts.turn_summary_id, ts.turn_id, t.user_text, t.assistant_text, "
            "       ifnull(tm2.name,'') "
            "FROM turn_summaries ts "
            "JOIN turns t ON t.turn_id = ts.turn_id "
            "LEFT JOIN models sm ON sm.model_id = ts.summary_model_id "
            "LEFT JOIN models tm ON tm.model_id = ts.turn_model_id "
            "LEFT JOIN models tm2 ON tm2.model_id = t.model_id ";
        if (kind == "null") {
            // Legacy NULL-text rows whose turn still exists (the JOIN).
            sql += "WHERE ts.text IS NULL ORDER BY ts.turn_summary_id ASC";
        } else if (kind == "empty") {
            // D6: '' rows that are NOT poison-abandon markers and whose
            // turn carries real content. A truly-empty turn keeps its ''.
            sql += "WHERE ts.text = '' "
                   "  AND ifnull(sm.name,'') != 'bad' "
                   "  AND (ifnull(t.user_text,'') != '' OR ifnull(t.assistant_text,'') != '') "
                   "ORDER BY ts.turn_summary_id ASC";
        } else if (kind == "regenerate") {
            // Addendum 5: eligible, never selected by default. The caller
            // (backfill_turn_summary) refuses before reaching here when both filters
            // are empty; the belt below keeps a direct call honest.
            if (!all && model_name.empty() && ids.empty()) return out;
            // D6: 'bad' marks a poison-abandoned turn whose summary must stay
            // ''. Excluded in EVERY regenerate mode, including an explicit
            // --ids, the same way an open episode is never regenerable.
            const std::string kNotBad = "ifnull(sm.name,'') != 'bad'";
            if (all) {
                // Every row whose turn still has content. The recorded model
                // is NOT a filter here: summary_model_id was only populated
                // from 2026-12, so it describes the stamping pass, not what
                // actually wrote the text.
                sql += "WHERE " + kNotBad +
                       "  AND (ifnull(t.user_text,'') != '' OR ifnull(t.assistant_text,'') != '') "
                       "ORDER BY ts.turn_summary_id ASC";
                Stmt sa(db, sql);
                while (sa.step())
                    out.push_back({sa.column_int(0), sa.column_int(1),
                                   sa.column_text(2), sa.column_text(3), sa.column_text(4)});
                return out;
            }
            std::vector<std::string> conds;
            if (!model_name.empty())
                conds.push_back("(ifnull(sm.name,'') = ? OR ifnull(tm.name,'') = ?)");
            if (!ids.empty()) {
                std::string ph;
                for (size_t i = 0; i < ids.size(); ++i) ph += (i ? ",?" : "?");
                conds.push_back("ts.turn_summary_id IN (" + ph + ")");
            }
            sql += "WHERE " + kNotBad + " AND (" + conds[0];
            for (size_t i = 1; i < conds.size(); ++i) sql += " OR " + conds[i];
            sql += ") ORDER BY ts.turn_summary_id ASC";
        } else {
            throw std::invalid_argument("turn_summary_backfill_candidates: unknown kind '" + kind + "'");
        }
        Stmt s(db, sql);
        int p = 1;
        if (!model_name.empty()) { s.bind(p, model_name); ++p; s.bind(p, model_name); ++p; }
        for (int id : ids) { s.bind(p, id); ++p; }
        while (s.step())
            out.push_back({s.column_int(0), s.column_int(1),
                           s.column_text(2), s.column_text(3), s.column_text(4)});
        return out;
    }

    bool Backend::Impl::apply_turn_summary_text(int turn_summary_id, const std::string& text,
                                      const std::string& summary_model_name,
                                      bool overwrite) {
        if (text.empty())
            throw std::invalid_argument("apply_turn_summary_text: empty text");
        const std::string t = normalize_path(text);
        const int model_id = get_or_create_model(summary_model_name);
        // Encode outside the transaction (model call must not hold the lock).
        auto emb = require_embedder().encode(t);
        // D-8 (revised): restamp summarized_on. The text being written is new
        // work by a possibly different model under a possibly different prompt,
        // so the column must say when THAT happened, not when the row's first
        // summary did. turn_datetime is deliberately NOT touched: it belongs to
        // the turn.
        Stmt u(db,
            "UPDATE turn_summaries SET text = ?, embedding_version = ?, embedding = ?, "
            "summary_model_id = ?, summarized_on = strftime('%s','now') "
            "WHERE turn_summary_id = ? "
            "AND (? OR text IS NULL OR text = '')");
        u.bind(1, t);
        bind_embedding_version(u.raw(), 2, emb);
        bind_embedding(u.raw(), 3, emb);
        if (model_id) u.bind(4, model_id); else u.bind_null(4);
        u.bind(5, turn_summary_id);
        u.bind(6, overwrite ? 1 : 0);
        Transaction tx(db);
        if (!u.exec())
            throw std::runtime_error(std::format("apply_turn_summary_text UPDATE: {}", sqlite3_errmsg(db)));
        if (sqlite3_changes(db) == 0) return false;  // guard rejected (or no such row)
        text_index_->index_record("turn_summaries", turn_summary_id, t);
        tx.commit();
        return true;
    }

    // X22: stale turn-summary selection. A merge bumps `stale` on the turn's
    // content turn-summary row (store_turn's merge branch); this is the queue read.
    // The JOIN on turns is the "live turn_id" requirement (a turn deleted
    // out from under the row leaves it un-refreshable — its source text is
    // gone). Rows with an episode are returned too (X23's episode-
    // regeneration pass consumes them); X22's service code skips them.
    // X31: rows of a LOCKED episode are never returned — the only consumer of
    // an in-episode row is the episode-regeneration pass, and a locked episode
    // is never rebuilt (its members keep their counters; the cull feature that
    // locks decides what happens to them).
    std::vector<Backend::Impl::StaleTurnSummaryCandidate>
    Backend::Impl::stale_turn_summary_candidates(int limit) {
        std::vector<StaleTurnSummaryCandidate> out;
        std::string sql =
            "SELECT ts.turn_summary_id, ts.turn_id, ts.stale, "
            "       ifnull(t.user_text,''), ifnull(t.assistant_text,''), "
            "       ifnull(tm.name,''), ifnull(ss.guid,''), ifnull(ts.episode_id, 0) "
            "FROM turn_summaries ts "
            "JOIN turns t ON t.turn_id = ts.turn_id "
            "LEFT JOIN models tm ON tm.model_id = t.model_id "
            "LEFT JOIN sessions ss ON ss.session_id = ts.session_id "
            "WHERE ts.stale > 0 AND ts.text IS NOT NULL AND ts.text <> '' "
            "  AND (ts.episode_id IS NULL OR NOT EXISTS "
            "       (SELECT 1 FROM episodes e "
            "        WHERE e.episode_id = ts.episode_id AND e.locked)) "
            "ORDER BY ts.turn_summary_id ASC";
        if (limit > 0) sql += " LIMIT ?";
        Stmt s(db, sql);
        if (limit > 0) s.bind(1, limit);
        while (s.step())
            out.push_back({s.column_int(0), s.column_int(1), s.column_int(2),
                           s.column_text(3), s.column_text(4), s.column_text(5),
                           s.column_text(6), s.column_int(7)});
        return out;
    }

    // X22: refresh a merged turn's turn-summary row in place. Same order and
    // the same normalizing + model lookup as apply_turn_summary_text (validate -> embed
    // outside the txn -> BEGIN -> UPDATE -> index -> COMMIT -> invalidate).
    // `stale` clears to 0 ONLY where it still equals observed_stale: a merge
    // that landed while the summary was being built keeps the row stale for
    // the next tick (the text written here may already miss it). episode_id,
    // turn_id, session_id, turn_datetime and summarized_on are never touched.
    bool Backend::Impl::refresh_turn_summary(int turn_summary_id, const std::string& text,
                                             const std::string& summary_model_name,
                                             int observed_stale, bool clear_stale) {
        if (text.empty())
            throw std::invalid_argument("refresh_turn_summary: empty text");
        const std::string t = normalize_path(text);
        const int model_id = get_or_create_model(summary_model_name);
        // Encode outside the transaction (model call must not hold the lock).
        auto emb = require_embedder().encode(t);
        Stmt u(db,
            "UPDATE turn_summaries SET text = ?, embedding_version = ?, embedding = ?, "
            "summary_model_id = ?, "
            "stale = CASE WHEN ? AND stale = ? THEN 0 ELSE stale END "
            "WHERE turn_summary_id = ?");
        u.bind(1, t);
        bind_embedding_version(u.raw(), 2, emb);
        bind_embedding(u.raw(), 3, emb);
        if (model_id) u.bind(4, model_id); else u.bind_null(4);
        u.bind(5, clear_stale ? 1 : 0);
        u.bind(6, observed_stale);
        u.bind(7, turn_summary_id);
        Transaction tx(db);
        if (!u.exec())
            throw std::runtime_error(std::format("refresh_turn_summary UPDATE: {}",
                                                 sqlite3_errmsg(db)));
        const bool existed = sqlite3_changes(db) > 0;
        if (existed)
            text_index_->index_record("turn_summaries", turn_summary_id, t);
        tx.commit();
        if (existed) invalidate_turn_cache();
        return existed;
    }

    std::vector<Backend::Impl::TriggerCandidate>
    Backend::Impl::trigger_backfill_candidates() {
        std::vector<TriggerCandidate> out;
        Stmt s(db,
            "SELECT knowledge_id, kind, text FROM knowledge "
            "WHERE kind IN ('decision','insight') "
            "  AND (trigger IS NULL OR trigger = '') "
            "ORDER BY knowledge_id ASC");
        while (s.step())
            out.push_back({s.column_int(0), s.column_text(1), s.column_text(2)});
        return out;
    }

    bool Backend::Impl::apply_trigger(int knowledge_id, const std::string& trigger) {
        if (trigger.empty())
            throw std::invalid_argument("apply_trigger: empty trigger");
        // The row's text is needed to rebuild the embed/index text exactly
        // as store_knowledge computes it (trigger + '\n' + text).
        Stmt g(db, "SELECT text FROM knowledge WHERE knowledge_id = ?");
        g.bind(1, knowledge_id);
        if (!g.step()) return false;  // no such row
        const std::string text = g.column_text(0);
        const std::string embed_text = trigger + "\n" + text;
        auto emb = require_embedder().encode(embed_text);
        Stmt u(db,
            "UPDATE knowledge SET trigger = ?, embedding_version = ?, embedding = ? "
            "WHERE knowledge_id = ? AND (trigger IS NULL OR trigger = '')");
        u.bind(1, trigger);
        bind_embedding_version(u.raw(), 2, emb);
        bind_embedding(u.raw(), 3, emb);
        u.bind(4, knowledge_id);
        Transaction tx(db);
        if (!u.exec())
            throw std::runtime_error(std::format("apply_trigger UPDATE: {}", sqlite3_errmsg(db)));
        if (sqlite3_changes(db) == 0) return false;  // guard rejected
        text_index_->index_record("knowledge", knowledge_id, embed_text);
        tx.commit();
        return true;
    }

    std::vector<Backend::Impl::StrandedCandidate>
    Backend::Impl::stranded_turn_summary_candidates(int& ties) {
        std::vector<StrandedCandidate> out;
        ties = 0;
        // Best episode per row = the one with the greatest span_start <= t
        // (correlated subselect). HAVING COUNT(*) > 1 flags rows where more
        // than one span covers the time — counted, and the best still wins.
        // X31: LOCKED episodes are invisible to both subselects — a locked
        // episode is never chosen as the covering episode, and a row inside
        // only locked episodes is not a candidate at all (X33 turns such rows
        // into a new episode; until then they stay unattached).
        Stmt s(db,
            "SELECT ts.turn_summary_id, ("
            "  SELECT e.episode_id FROM episodes e "
            "  WHERE e.session_id = ts.session_id "
            "    AND ts.turn_datetime >= e.span_start AND ts.turn_datetime <= e.span_end "
            "    AND NOT e.locked "
            "  ORDER BY e.span_start DESC LIMIT 1"
            ") AS best, ("
            "  SELECT COUNT(*) FROM episodes e "
            "  WHERE e.session_id = ts.session_id "
            "    AND ts.turn_datetime >= e.span_start AND ts.turn_datetime <= e.span_end "
            "    AND NOT e.locked"
            ") AS covering "
            "FROM turn_summaries ts "
            "WHERE ts.episode_id IS NULL AND ts.text != '' AND ts.turn_datetime IS NOT NULL "
            "  AND best IS NOT NULL "
            "ORDER BY ts.turn_summary_id ASC");
        while (s.step()) {
            out.push_back({s.column_int(0), s.column_int(1)});
            if (s.column_int(2) > 1) ++ties;
        }
        return out;
    }

    bool Backend::Impl::attach_stranded_turn_summary(int turn_summary_id, int episode_id) {
        // X31: a locked episode never receives late rows (defence in depth —
        // the selection above already hides it): the guard rejects the attach.
        Stmt u(db,
            "UPDATE turn_summaries SET episode_id = ?1 "
            "WHERE turn_summary_id = ?2 AND episode_id IS NULL AND text != '' "
            "  AND NOT EXISTS (SELECT 1 FROM episodes e "
            "                  WHERE e.episode_id = ?1 AND e.locked)");
        u.bind(1, episode_id).bind(2, turn_summary_id);
        if (!u.exec())
            throw std::runtime_error(std::format("attach_stranded_turn_summary: {}", sqlite3_errmsg(db)));
        return sqlite3_changes(db) > 0;
    }

    // X31: read-only lock probe for the summarizer's defence-in-depth checks.
    // false when no such episode (a missing episode is not "locked": the
    // callers' own guards handle it).
    bool Backend::Impl::episode_is_locked(int episode_id) {
        Stmt s(db, "SELECT locked FROM episodes WHERE episode_id = ?");
        s.bind(1, episode_id);
        if (!s.step()) return false;
        return s.column_int(0) != 0;
    }

    int Backend::Impl::stranded_open_tail_count() {
        Stmt s(db,
            "SELECT COUNT(*) FROM turn_summaries ts "
            "WHERE ts.episode_id IS NULL AND ts.text != '' AND ts.turn_datetime IS NOT NULL "
            "  AND NOT EXISTS (SELECT 1 FROM episodes e "
            "                  WHERE e.session_id = ts.session_id "
            "                    AND ts.turn_datetime >= e.span_start "
            "                    AND ts.turn_datetime <= e.span_end)");
        if (!s.step()) return 0;
        return s.column_int(0);
    }

    // X23: episode-regeneration primitives. The member read joins
    // the LIVE turn for user/assistant text and the turn's model name, the
    // same shape stale_turn_summary_candidates selects, so make_turn_summary_text rebuilds a turn summary
    // identically whether it was selected by the X22 pass or by this one;
    // rows with empty text (poison markers) are never members. turn_datetime
    // is NOT NULL on every turn_summaries row, so no ifnull is needed there.
    namespace {
        void bind_episode_member_row(Stmt& s, StorageBackend::EpisodeMember& m) {
            m.turn_summary_id = s.column_int(0);
            m.text = s.column_text(1);
            m.turn_id = s.column_int(2);
            m.stale = s.column_int(3);
            m.user_text = s.column_text(4);
            m.assistant_text = s.column_text(5);
            m.turn_model_name = s.column_text(6);
            m.model_name = s.column_text(7);
            m.turn_datetime = s.column_int64(8);
            m.episode_id = s.column_int(9);
        }
        constexpr const char* kEpisodeMemberSelect =
            "SELECT ts.turn_summary_id, ts.text, ts.turn_id, ts.stale, "
            "       ifnull(t.user_text,''), ifnull(t.assistant_text,''), "
            "       ifnull(tm.name,''), ifnull(sm.name,''), "
            "       ts.turn_datetime, ifnull(ts.episode_id, 0) "
            "FROM turn_summaries ts "
            "LEFT JOIN turns t ON t.turn_id = ts.turn_id "
            "LEFT JOIN models tm ON tm.model_id = t.model_id "
            "LEFT JOIN models sm ON sm.model_id = ts.summary_model_id ";
    }

    std::vector<StorageBackend::EpisodeMember>
    Backend::Impl::episode_members(int episode_id) {
        std::vector<EpisodeMember> out;
        Stmt s(db,
            std::string(kEpisodeMemberSelect) +
            "WHERE ts.episode_id = ? AND ts.text != '' "
            "ORDER BY ts.turn_datetime ASC, ts.turn_summary_id ASC");
        s.bind(1, episode_id);
        while (s.step()) {
            EpisodeMember m;
            bind_episode_member_row(s, m);
            out.push_back(std::move(m));
        }
        return out;
    }

    std::optional<StorageBackend::EpisodeMember>
    Backend::Impl::turn_summary_member_by_id(int turn_summary_id) {
        Stmt s(db,
            std::string(kEpisodeMemberSelect) +
            "WHERE ts.turn_summary_id = ?");
        s.bind(1, turn_summary_id);
        if (!s.step()) return std::nullopt;
        EpisodeMember m;
        bind_episode_member_row(s, m);
        return m;
    }

    // X23: replace an episode's DERIVED text in place and, in the
    // SAME transaction, clear the refreshed members' stale counters and
    // attach late turn-summary rows. Same order as store_episode_close /
    // refresh_turn_summary: validate -> embed outside the txn -> BEGIN ->
    // UPDATE episodes (exactly 1 row, else false) -> index -> per-cleared-
    // pair stale clear (zero rows is NOT an error: a merge that landed
    // while the summary was being built keeps the row stale for the next
    // tick) -> per-attach guarded UPDATE (ZERO rows rolls EVERYTHING back:
    // someone else attached it) -> COMMIT -> invalidate. span_start,
    // span_end and session_id are never touched; modified_on is stamped
    // with unixepoch() on every write (X30).
    bool Backend::Impl::replace_episode_text(
            int episode_id, const std::string& text, const std::string& model_name,
            const std::vector<std::pair<int,int>>& cleared,
            const std::vector<int>& attach_ids) {
        if (text.empty())
            throw std::invalid_argument("replace_episode_text: empty text");
        const std::string t = normalize_path(text);
        const int model_id = get_or_create_model(model_name);
        // Encode outside the transaction (model call must not hold the lock).
        auto emb = require_embedder().encode(t);

        // X74: late-reply span growth. The X22/X23 stale cascade regenerates
        // episode text here; extend the UPDATE to also push span_end to the
        // max member turn_datetime — bounded by the same no-overlap rule as
        // store_episode_close (if the push would reach the next-forward closed
        // episode's span_start, skip the span update but still refresh text),
        // and never below the existing span_end (no-shrink). 0 = no growth.
        int64_t grow_to = 0;
        {
            int64_t span_start = 0;
            bool has_end = false, has_session = false;
            int64_t span_end = 0;
            int row_session = 0;
            Stmt r(db, "SELECT span_start, span_end, session_id FROM episodes "
                       "WHERE episode_id = ?");
            r.bind(1, episode_id);
            if (r.step()) {
                span_start  = r.column_int64(0);
                has_end     = !r.is_null(1);
                span_end    = has_end ? r.column_int64(1) : 0;
                has_session = !r.is_null(2);
                row_session = has_session ? r.column_int(2) : 0;
            }
            Stmt mx(db, "SELECT MAX(turn_datetime) FROM turn_summaries "
                        "WHERE episode_id = ? AND text != ''");
            mx.bind(1, episode_id);
            if (mx.step() && !mx.is_null(0)) {
                const int64_t max_member = mx.column_int64(0);
                if ((!has_end || max_member > span_end) && has_session) {
                    Stmt nx(db, "SELECT MIN(span_start) FROM episodes "
                                "WHERE session_id = ? AND episode_id != ? "
                                "  AND span_end IS NOT NULL AND span_start > ?");
                    nx.bind(1, row_session);
                    nx.bind(2, episode_id);
                    nx.bind(3, span_start);
                    if (!(nx.step() && !nx.is_null(0) && max_member >= nx.column_int64(0)))
                        grow_to = max_member;
                }
            }
        }

        Transaction tx(db);
        // span_end = COALESCE(MAX(span_end, ?), ?): MAX() is NULL-propagating
        // in SQLite, so the COALESCE keeps an open row's growth working while
        // the MAX keeps a closed row's no-shrink rule at the SQL level.
        Stmt u(db, grow_to
            ? "UPDATE episodes SET text = ?, model_id = ?, embedding_version = ?, "
              "embedding = ?, modified_on = unixepoch(), "
              "span_end = COALESCE(MAX(span_end, ?), ?) WHERE episode_id = ?"
            : "UPDATE episodes SET text = ?, model_id = ?, embedding_version = ?, "
              "embedding = ?, modified_on = unixepoch() WHERE episode_id = ?");
        u.bind(1, t);
        if (model_id) u.bind(2, model_id); else u.bind_null(2);
        bind_embedding_version(u.raw(), 3, emb);
        bind_embedding(u.raw(), 4, emb);
        if (grow_to) { u.bind(5, grow_to); u.bind(6, grow_to); u.bind(7, episode_id); }
        else           u.bind(5, episode_id);
        if (!u.exec())
            throw std::runtime_error(std::format("replace_episode_text UPDATE: {}",
                                                 sqlite3_errmsg(db)));
        if (sqlite3_changes(db) != 1)   // no such episode: roll back, false
            return false;
        text_index_->index_record("episodes", episode_id, t);

        // Clear only where the observed counter still matches (and the row
        // is still a member of THIS episode).
        for (const auto& [ts_id, observed] : cleared) {
            Stmt c(db,
                "UPDATE turn_summaries SET stale = 0 "
                "WHERE turn_summary_id = ? AND episode_id = ? AND stale = ?");
            c.bind(1, ts_id).bind(2, episode_id).bind(3, observed);
            if (!c.exec())
                throw std::runtime_error(std::format("replace_episode_text clear: {}",
                                                     sqlite3_errmsg(db)));
        }

        // Attach late rows; any row that is no longer attachable aborts the
        // whole unit (the Transaction destructor rolls back).
        for (const int ts_id : attach_ids) {
            Stmt a(db,
                "UPDATE turn_summaries SET episode_id = ? "
                "WHERE turn_summary_id = ? AND episode_id IS NULL AND text != ''");
            a.bind(1, episode_id).bind(2, ts_id);
            if (!a.exec())
                throw std::runtime_error(std::format("replace_episode_text attach: {}",
                                                     sqlite3_errmsg(db)));
            if (sqlite3_changes(db) == 0)
                return false;   // already attached elsewhere / marker: nothing lands
        }

        tx.commit();
        // The caches store_episode_close invalidates, plus the turn cache
        // (member stale counters changed).
        invalidate_episode_cache();
        invalidate_turn_cache();
        return true;
    }

    std::vector<Backend::Impl::SessionNameCandidate>
    Backend::Impl::unnamed_session_candidates() {
        std::vector<SessionNameCandidate> out;
        Stmt s(db,
            "SELECT ss.session_id, ss.guid FROM sessions ss "
            "WHERE ss.name IS NULL "
            "  AND EXISTS (SELECT 1 FROM turn_summaries ts "
            "              WHERE ts.session_id = ss.session_id AND ts.text != '') "
            "ORDER BY ss.session_id ASC");
        while (s.step())
            out.push_back({s.column_int(0), s.column_text(1), {}});
        for (auto& c : out) {
            Stmt t(db,
                "SELECT text FROM turn_summaries "
                "WHERE session_id = ? AND text != '' "
                "ORDER BY turn_datetime ASC, turn_summary_id ASC");
            t.bind(1, c.session_id);
            while (t.step()) c.turn_summary_texts.push_back(t.column_text(0));
        }
        return out;
    }

    bool Backend::Impl::apply_session_name(int session_id, const std::string& name,
                                           const std::string& name_source) {
        if (name.empty())
            throw std::invalid_argument("apply_session_name: empty name");
        Stmt u(db,
            "UPDATE sessions SET name = ?, name_source = ? "
            "WHERE session_id = ? AND name IS NULL");
        u.bind(1, name).bind(2, name_source).bind(3, session_id);
        if (!u.exec())
            throw std::runtime_error(std::format("apply_session_name: {}", sqlite3_errmsg(db)));
        const bool changed = sqlite3_changes(db) > 0;   // read BEFORE index_record runs its own stmts
        if (changed)   // LR S81: a filled name joins the text index
            text_index_->index_record("sessions", session_id, name);
        return changed;
    }


    std::optional<Backend::Impl::TurnMeta> Backend::Impl::turn_meta(int turn_id) {
        Stmt g(db, "SELECT created_at, model_id, session_id FROM turns WHERE turn_id = ?");
        g.bind(1, turn_id);
        if (!g.step()) return std::nullopt;  // turn_id must exist
        TurnMeta m;
        m.created_at = g.column_int64(0);
        if (!g.is_null(1)) m.model_id   = g.column_int(1);
        if (!g.is_null(2)) m.session_id = g.column_int(2);
        return m;
    }


    // X22: the turn's current assistant_text (see storage_backend.h).
    // A partial turn (assistant_text NULL) reads as empty, not nullopt: the
    // caller's fallback is for "no such turn" or "nothing to enqueue".
    std::optional<std::string> Backend::Impl::turn_assistant_text(int turn_id) {
        Stmt g(db, "SELECT assistant_text FROM turns WHERE turn_id = ?");
        g.bind(1, turn_id);
        if (!g.step()) return std::nullopt;
        if (g.is_null(0)) return std::string();
        return g.column_text(0);
    }


    bool Backend::Impl::insert_turn_summary(const TurnMeta& meta, int turn_id,
                                            const std::string& text,
                                            int summary_model_id,
                                            const std::vector<float>& emb) {
        // Plain insert — no placeholder row exists to conflict with anymore
        // (Reid's design decision). The unique partial index
        // idx_turn_summaries_turn_id_uniq guards against an accidental
        // duplicate for the same turn_id. S37: ONLY that UNIQUE violation
        // returns false ("already summarized"); any other INSERT failure
        // (disk, FK, injected trigger) throws, so the summarizer cannot
        // mistake a real error for a duplicate and drop the text.
        // S44: markers pass empty text/emb — bind_embedding* bind NULL for
        // an empty vector, matching the marker's former column-less INSERT.
        Stmt s(db,
            "INSERT INTO turn_summaries "
            "(turn_id, text, embedding_version, embedding, session_id, turn_model_id, "
            " summary_model_id, turn_datetime, summarized_on) "
            "VALUES (?,?,?,?,?,?,?,?,unixepoch())");
        s.bind(1, turn_id);
        s.bind(2, text);
        bind_embedding_version(s.raw(), 3, emb);
        bind_embedding(s.raw(), 4, emb);
        if (meta.session_id) s.bind(5, *meta.session_id); else s.bind_null(5);
        if (meta.model_id)   s.bind(6, *meta.model_id);   else s.bind_null(6);
        if (summary_model_id) s.bind(7, summary_model_id); else s.bind_null(7);
        s.bind(8, meta.created_at);
        // The index addresses turn_summaries by turn_summary_id, NOT turn_id
        // (they diverge on any real DB). The INSERT+index pair must be atomic:
        // a failed index rolls the summary row back instead of leaving an
        // unindexed or mis-indexed row.
        Transaction tx(db);
        if (!s.exec()) {
            if (sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_UNIQUE)
                return false;  // already summarized/marked (idx_turn_summaries_turn_id_uniq)
            throw std::runtime_error(std::format(
                "turn_summaries INSERT failed: {}", sqlite3_errmsg(db)));
        }
        // Read the new rowid BEFORE any other statement runs on db.
        const int ts_id = static_cast<int>(sqlite3_last_insert_rowid(db));
        // The empty text indexes to zero terms but set_counts must still
        // land on THIS row.
        text_index_->index_record("turn_summaries", ts_id, text);
        tx.commit();
        invalidate_turn_cache();
        return true;
    }


    bool Backend::Impl::finalize_turn_summary(int turn_id, const std::string& text,
                                const std::string& summary_model_name) {
        std::string t = normalize_path(text);
        int model_id = get_or_create_model(summary_model_name);
        auto emb = require_embedder().encode(t);
        auto meta = turn_meta(turn_id);
        if (!meta) return false;  // turn_id must exist
        return insert_turn_summary(*meta, turn_id, t, model_id, emb);
    }


    // Create a turn_summaries row marking a turn as "done" with no summary
    // text — since LR S63 the ONLY writer of this shape is poison-turn
    // abandonment (mirrors
    // finalize_turn_summary's turns lookup, just with text left as ''
    // (empty string, not NULL -- an empty string unambiguously means
    // "intentionally blank"; NULL in this column would look like a data
    // integrity error rather than a deliberate skip/abandon marker).
    // Reid's design decision: no placeholder mechanism, so a turn_summaries
    // row now always represents completed work (real summary/copy, or since
    // LR S63 poison-abandon as the only ''-marker), never an in-progress
    // sentinel.
    // S37 contract: false = no such turn, or already marked (UNIQUE);
    // any other INSERT failure throws; an empty model name is a caller
    // error (invalid_argument), never a silent false.
    bool Backend::Impl::mark_turn_summarized(int turn_id, const std::string& model_name) {
        if (model_name.empty())
            throw std::invalid_argument("model name required");
        int model_id = get_or_create_model(model_name);
        auto meta = turn_meta(turn_id);
        if (!meta) return false;  // turn_id must exist
        // S44: the marker is the same INSERT with empty text and no embedding.
        return insert_turn_summary(*meta, turn_id, "", model_id, {});
    }


    // ---- episode layer (db 0.17) ----------------------------------------
    // Most recent episode's span_end for a session, rendered "%F %T" local
    // so callers/tests keep the historic shape. Empty when no episodes.
    std::string Backend::Impl::last_episode_end(const std::string& session_guid) {
        if (session_guid.empty()) return {};
        Stmt s(db,
            "SELECT datetime(e.span_end,'unixepoch','localtime') "
            "FROM episodes e "
            "JOIN sessions ss ON e.session_id = ss.session_id "
            "WHERE ss.guid = ? "
            "ORDER BY e.span_start DESC, e.episode_id DESC LIMIT 1");
        s.bind(1, session_guid);
        if (s.step()) return s.column_text(0);
        return {};
    }


    // Non-draft turn summaries for a session with timestamp > since_ts
    // (empty since_ts = all), oldest-first. Composes the closing episode.
    // since_ts arrives as a "%F %T" string (from last_episode_end(), which
    // renders the epoch column back to that format) -- parse it back to
    // epoch seconds to compare against the INTEGER created_at column.
    std::vector<SummaryRecord> Backend::Impl::turn_summary_summaries_since(
            const std::string& session_guid, const std::string& since_ts) {
        std::vector<SummaryRecord> out;
        if (session_guid.empty()) return out;
        // Turn summaries now live entirely in turn_summaries (db_version
        // 0.12) -- redirected from the old summaries/level='turn' rows.
        // turn_summaries has no `status`/`tags` columns (no draft state for
        // turn-level rows under the new design), so `status` is left empty
        // and the old `tags != 'draft'` filter is simply dropped.
        std::string sql =
            "SELECT s.turn_summary_id, s.text, '', "
            "       datetime(s.turn_datetime,'unixepoch','localtime') "
            "FROM turn_summaries s "
            "JOIN sessions ss ON s.session_id = ss.session_id "
            "WHERE ss.guid = ? AND s.text != '' ";
        if (!since_ts.empty()) sql += "AND s.turn_datetime > ? ";
        sql += "ORDER BY s.turn_datetime ASC, s.turn_summary_id ASC";
        Stmt s(db, sql);
        s.bind(1, session_guid);
        if (!since_ts.empty()) s.bind(2, resolve_epoch(since_ts));
        while (s.step()) {
            out.push_back({s.column_int(0), s.column_text(1),
                           s.column_text(2), s.column_text(3)});
        }
        return out;
    }


    // Candidate turns for similarity-based episode detection: joins
    // turn_summaries against turns to fetch both embeddings (turn + summary)
    // plus the turn-summary text. Rows where EITHER embedding is NULL are
    // skipped (boundary detection requires both signals).
    // PHASE6 6: ONE predicate for "pending content turn summary of session X after
    // epoch Y". Both episodes_needing_close() and episode_candidate_turns()
    // build their WHERE clauses from this, so they cannot drift apart again
    // (the old disagreement: the scan counted any turn summary past the last episode,
    // the candidate query additionally required embeddings — a session whose
    // newest turn summary had no embedding yet was re-queued every tick forever).
    // Requires `turn_summaries ts JOIN turns t ON t.turn_id = ts.turn_id`.
    // Rows whose source turn was culled (ts.turn_id NULL) can never be
    // candidates — the JOIN drops them; they cannot close an episode either.
    static std::string pending_episode_turn_summary_conditions(const std::string& epoch_expr) {
        return " AND ts.text != '' "
               " AND ts.episode_id IS NULL "
               " AND ts.turn_datetime > " + epoch_expr + " "
               " AND ts.embedding IS NOT NULL "
               " AND t.embedding IS NOT NULL ";
    }

    std::vector<EpisodeCandidateTurn> Backend::Impl::episode_candidate_turns(
            const std::string& session_guid, const std::string& since_ts) {
        std::vector<EpisodeCandidateTurn> out;
        if (session_guid.empty()) return out;
        const int dims = config().embedding_dimensions;

        // PHASE6 6: WHERE clause from the shared predicate. episode_id IS
        // NULL means rows already inside a closed episode are never returned
        // again, even when their turn_datetime falls after `since` (a late
        // Turn summary landing inside a span that was closed around it).
        const std::string epoch_expr = since_ts.empty() ? "0" : "?";
        std::string sql =
            "SELECT ts.turn_summary_id, ts.text, "
            "       datetime(ts.turn_datetime,'unixepoch','localtime'), "
            "       ts.turn_datetime, "
            "       t.embedding,  "  // raw turn embedding
            "       ts.embedding, "  // turn-summary embedding
            "       m.name, "        // turn summary's summarizer model (LR S62 provenance)
            "       ifnull(t.started_on, 0) "  // X32: prompt-arrival epoch (0 = unknown)
            "FROM turn_summaries ts "
            "JOIN turns t ON ts.turn_id = t.turn_id "
            "JOIN sessions ss ON ts.session_id = ss.session_id "
            "LEFT JOIN models m ON m.model_id = ts.summary_model_id "
            "WHERE ss.guid = ? " +
            pending_episode_turn_summary_conditions(epoch_expr) +
            "ORDER BY ts.turn_datetime ASC, ts.turn_summary_id ASC";

        Stmt s(db, sql);
        s.bind(1, session_guid);
        if (!since_ts.empty()) s.bind(2, resolve_epoch(since_ts));

        int bad = 0, bad_first_id = 0, bad_first_bytes = 0;
        const char* bad_first_table = "";
        auto decode_counted = [&](const void* blob, int bytes, const char* table, int id) {
            const int before = bad;
            auto v = decode_embedding_blob(blob, bytes, dims, table, id, bad);
            if (before == 0 && bad > 0) {
                bad_first_id = id;
                bad_first_bytes = bytes;
                bad_first_table = table;
            }
            return v;
        };
        while (s.step()) {
            EpisodeCandidateTurn ct;
            ct.turn_summary_id   = s.column_int(0);
            ct.summary_text      = s.column_text(1);
            ct.timestamp         = s.column_text(2);
            ct.epoch             = s.column_int64(3);
            ct.started_epoch     = s.column_int64(7);  // X32 (ifnull -> 0 = unknown)
            ct.summary_model_name = s.column_text(6);
            ct.turn_embedding    = decode_counted(
                s.column_blob(4), s.column_bytes(4), "turn_summaries", ct.turn_summary_id);
            ct.summary_embedding = decode_counted(
                s.column_blob(5), s.column_bytes(5), "turn_summaries", ct.turn_summary_id);
            out.push_back(std::move(ct));
        }
        // One warn line per scan: first offender's details plus the total (S39).
        if (bad > 0) {
            Diskerror::Logger::warn(std::format(
                "[cache] {} row {}: undecodable embedding blob ({} bytes, "
                "expected {}-dim {}); using zero vector; "
                "{} undecodable embedding(s) in episode candidates",
                bad_first_table, bad_first_id, bad_first_bytes, dims,
                vector_codec::to_string(vtype_), bad));
        }
        return out;
    }


    // X74: the session's open episode (span_end IS NULL), created on demand.
    // The first user message of a session calls this (store_message) so
    // `episode:current` evidence has a citation target while the episode is
    // still open; the close UPDATEs this row in place (store_episode_close).
    int Backend::Impl::get_or_create_open_episode(int session_id, int64_t user_ts) {
        {
            Stmt q(db, "SELECT episode_id FROM episodes "
                       "WHERE session_id = ? AND span_end IS NULL LIMIT 1");
            q.bind(1, session_id);
            if (q.step()) return q.column_int(0);
        }
        Stmt ins(db,
            "INSERT INTO episodes (session_id, span_start, span_end, text, tags, "
            "modified_on, locked, unigram_count, bigram_count) "
            "VALUES (?, ?, NULL, '', '', unixepoch(), 0, 0, 0)");
        ins.bind(1, session_id);
        ins.bind(2, user_ts);
        if (!ins.exec())
            throw std::runtime_error(std::format("get_or_create_open_episode: {}",
                                                 sqlite3_errmsg(db)));
        return static_cast<int>(sqlite3_last_insert_rowid(db));
    }


    // Close an episode (PHASE5 B.1): one atomic episode + membership record.
    // The contract ORDER is the point: validate -> embed (outside the txn) ->
    // INSERT -> per-member UPDATE (all-or-nothing) -> index -> commit ->
    // invalidate. See storage_backend.h for the full contract.
    // X74: when the session has an OPEN episode (span_end NULL — created by
    // the first user message), the close UPDATEs that row in place instead of
    // INSERTing: text/span_end/model/embedding are written, span_start never
    // moves (the DB trigger rejects any UPDATE naming it). No open row falls
    // through to the INSERT path (existing sessions and the pre-X74 world).
    int Backend::Impl::store_episode_close(const EpisodeClose& close) {
        if (close.text.empty())
            throw std::invalid_argument("store_episode_close: empty text");
        if (close.member_turn_summary_ids.empty())
            throw std::invalid_argument("store_episode_close: no members");
        if (close.span_end < close.span_start)
            throw std::invalid_argument("store_episode_close: span_end < span_start");
        // PHASE9B step 1: an unknown GUID must NOT create a session (the old
        // get_or_create_session call made the !session_id check unreachable).
        const std::optional<int> found = find_session(close.session_guid);
        if (!found)
            throw std::invalid_argument("store_episode_close: unknown session '" +
                                        close.session_guid + "'");
        const int session_id = *found;

        // X74: the session's open episode, if any (at most one by design).
        int open_episode_id = 0;
        int64_t open_span_start = 0, open_span_end = 0;
        bool open_has_end = false;
        {
            Stmt q(db, "SELECT episode_id, span_start, span_end FROM episodes "
                       "WHERE session_id = ? AND span_end IS NULL LIMIT 1");
            q.bind(1, session_id);
            if (q.step()) {
                open_episode_id = q.column_int(0);
                open_span_start = q.column_int64(1);
                open_has_end    = !q.is_null(2);
                if (open_has_end) open_span_end = q.column_int64(2);
            }
        }
        if (open_episode_id) {
            // No-shrink guard: the new span_end must be >= the existing one
            // on the SAME row (open rows have NULL, which passes).
            if (open_has_end && close.span_end < open_span_end)
                throw std::invalid_argument(
                    "episode close would shrink the open episode's span_end");
            // No-overlap guard: the new span_end must stay below the smallest
            // span_start of any OTHER closed episode forward of this row.
            Stmt nx(db, "SELECT MIN(span_start) FROM episodes "
                        "WHERE session_id = ? AND episode_id != ? "
                        "  AND span_end IS NOT NULL AND span_start > ?");
            nx.bind(1, session_id);
            nx.bind(2, open_episode_id);
            nx.bind(3, open_span_start);
            if (nx.step() && !nx.is_null(0) && close.span_end >= nx.column_int64(0))
                throw std::invalid_argument(
                    "episode close would overlap the next episode in this session");
        }

        const std::string t = normalize_path(close.text);
        const int model_id = get_or_create_model(close.model_name);

        // Compute the embedding OUTSIDE the transaction: encoding is slow and
        // holding the write lock across a model call would block every other
        // writer.
        auto emb = require_embedder().encode(t);

        Transaction tx(db);
        // X30: modified_on is the time the text is written — left to the
        // column DEFAULT unixepoch(). The old LR S56 rule (created_at =
        // span_end) is gone: an episode's span says when its turns happened;
        // modified_on says when its derived text last changed.
        if (open_episode_id) {
            // UPDATE the open row in place. span_start is deliberately NOT in
            // the SET list: it is immutable (the episodes_guard_update trigger
            // rejects any UPDATE that names it), and the open row's
            // span_start — the first user message's timestamp — is the value
            // evidence rows were written against. unigram_count/bigram_count
            // follow from index_record below, same as the INSERT path.
            Stmt up(db,
                "UPDATE episodes SET text = ?, span_end = ?, model_id = ?, "
                "embedding_version = ?, embedding = ?, modified_on = unixepoch() "
                "WHERE episode_id = ?");
            up.bind(1, t).bind(2, close.span_end);
            if (model_id) up.bind(3, model_id); else up.bind_null(3);
            bind_embedding_version(up.raw(), 4, emb);
            bind_embedding(up.raw(), 5, emb);
            up.bind(6, open_episode_id);
            if (!up.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            if (sqlite3_changes(db) != 1)
                throw std::runtime_error(std::format(
                    "store_episode_close: open episode {} vanished mid-close; rolled back",
                    open_episode_id));
        } else {
            // X74: the episodes_guard_insert trigger now aborts overlapping
            // inserts BEFORE the (session_id, span_start) unique index can
            // answer the "already closed" case (a duplicate span always
            // overlaps its own row's successor). Pre-check the key so the
            // documented return-0 contract survives the guard; the
            // SQLITE_CONSTRAINT_UNIQUE handling below stays as the race
            // fallback.
            Stmt dup(db, "SELECT 1 FROM episodes WHERE session_id = ? AND span_start = ?");
            dup.bind(1, session_id);
            dup.bind(2, close.span_start);
            if (dup.step())
                return 0;
            Stmt ins(db,
                "INSERT INTO episodes (text, tags, session_id, model_id, "
                "span_start, span_end, embedding_version, embedding) "
                "VALUES (?,?,?,?,?,?,?,?)");
            ins.bind(1, t).bind(2, std::string(""));
            ins.bind(3, session_id);
            if (model_id) ins.bind(4, model_id); else ins.bind_null(4);
            ins.bind(5, close.span_start).bind(6, close.span_end);
            bind_embedding_version(ins.raw(), 7, emb);
            bind_embedding(ins.raw(), 8, emb);
            if (!ins.exec()) {
                if (sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_UNIQUE) {
                    // Someone already closed this (session, span_start): not an
                    // error. The Transaction destructor rolls back; the caller
                    // logs "already closed" and does not retry.
                    return 0;
                }
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            }
        }
        const int episode_id = open_episode_id
            ? open_episode_id
            : static_cast<int>(sqlite3_last_insert_rowid(db));

        // Membership: each member must exist in THIS session, be unassigned,
        // and not be a marker row. Any straggler (foreign session, already
        // closed, marker, missing) comes up short on the change count and the
        // whole close rolls back — nothing half-written survives.
        int assigned = 0;
        for (const int ts_id : close.member_turn_summary_ids) {
            Stmt u(db,
                "UPDATE turn_summaries SET episode_id = ? "
                "WHERE turn_summary_id = ? AND session_id = ? "
                "  AND episode_id IS NULL AND text != ''");
            u.bind(1, episode_id).bind(2, ts_id).bind(3, session_id);
            if (!u.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            assigned += sqlite3_changes(db);
        }
        if (assigned != static_cast<int>(close.member_turn_summary_ids.size()))
            throw std::runtime_error(std::format(
                "store_episode_close: {} of {} members assignable "
                "(foreign session / already closed / marker / missing); rolled back",
                assigned, close.member_turn_summary_ids.size()));

        text_index_->index_record("episodes", episode_id, t);
        tx.commit();
        invalidate_episode_cache();
        return episode_id;
    }


    // Sessions whose open episode is ready to close: >=1 non-empty turn
    // summary past the last episode's span_end (0 when none), and their
    // newest turn is older than idle_minutes. Returns session GUIDs.
    std::vector<std::string> Backend::Impl::episodes_needing_close(int idle_minutes) {
        std::vector<std::string> out;
        if (idle_minutes <= 0) return out;
        // EXISTS(shared predicate): content turn summary past the last episode end,
        // embeddings present on both sides (verified-bug fix for ''-text
        // marker rows included in the predicate). PHASE6 6 additionally
        // requires that NO turn of the session is still unsummarized — an
        // episode must not close while a late turn summary could still land inside
        // the span it just wrote. A bad/skip marker row counts as
        // summarized (its turn_summaries row exists).
        std::string sql =
            "SELECT ss.guid "
            "FROM sessions ss "
            "WHERE EXISTS ("
            "  SELECT 1 FROM turn_summaries ts "
            "  JOIN turns t ON t.turn_id = ts.turn_id "
            "  WHERE ts.session_id = ss.session_id " +
            pending_episode_turn_summary_conditions(
                "COALESCE((SELECT MAX(e.span_end) FROM episodes e "
                "WHERE e.session_id = ss.session_id), 0)") +
            ") "
            "  AND NOT EXISTS ("
            "    SELECT 1 FROM turns t2 "
            "    WHERE t2.session_id = ss.session_id "
            "      AND t2.assistant_text IS NOT NULL AND t2.assistant_text <> '' "
            "      AND NOT EXISTS (SELECT 1 FROM turn_summaries x "
            "                      WHERE x.turn_id = t2.turn_id)) "
            "  AND (SELECT MAX(t.created_at) FROM turns t "
            "        WHERE t.session_id = ss.session_id) < unixepoch('now', ?) "
            "ORDER BY ss.session_id ASC";
        Stmt s(db, sql);
        s.bind(1, std::format("-{} minutes", idle_minutes));
        while (s.step()) {
            const auto g = s.column_text(0);
            if (!g.empty()) out.push_back(g);
        }
        return out;
    }



    std::vector<TurnRecord> Backend::Impl::turns_by_session_desc(
            const std::string& session_guid, int limit) {
        return turns_by_session_impl(session_guid, false, limit);
    }




    // Turn summaries for a session, newest-first (PHASE5 B.5: reads
    // turn_summaries directly — the summaries.level='turn' rows this used to
    // query have been empty since 0.12).
    // §1b-1 (X40): order and rendered timestamp follow the owning turn's
    // started_on (COALESCE to turn_datetime when the turn row is gone or
    // predates X32) — the SAME key turns_by_session_desc uses, so the
    // walk's consumed_turn_ts exclusion stays exact when a late reply
    // rebuild moves the turn's created_at.
    std::vector<SummaryRecord> Backend::Impl::turn_summaries_by_session_desc(
            const std::string& session_guid, int limit) {
        std::vector<SummaryRecord> out;
        if (session_guid.empty()) return out;
        std::string sql =
            "SELECT ts.turn_summary_id, ts.text, '', "
            "       datetime(COALESCE(t.started_on, ts.turn_datetime),'unixepoch','localtime') "
            "FROM turn_summaries ts "
            "JOIN sessions ss ON ts.session_id = ss.session_id "
            "LEFT JOIN turns t ON ts.turn_id = t.turn_id "
            "WHERE ss.guid = ? AND ts.text != '' "
            "ORDER BY COALESCE(t.started_on, ts.turn_datetime) DESC, ts.turn_summary_id DESC";
        if (limit > 0) sql += " LIMIT ?";
        Stmt s(db, sql);
        s.bind(1, session_guid);
        if (limit > 0) s.bind(2, limit);
        while (s.step()) {
            out.push_back({s.column_int(0), s.column_text(1),
                           s.column_text(2), s.column_text(3)});
        }
        return out;
    }


    // This session's episodes, newest-first (span_start DESC). Timestamp
    // carries the rendered span_end (the episode's "when it ended").
    std::vector<SummaryRecord> Backend::Impl::episodes_by_session_desc(
            const std::string& session_guid, int limit) {
        std::vector<SummaryRecord> out;
        if (session_guid.empty()) return out;
        std::string sql =
            "SELECT e.episode_id, e.text, '', "
            "       datetime(e.span_end,'unixepoch','localtime') "
            "FROM episodes e "
            "JOIN sessions ss ON e.session_id = ss.session_id "
            "WHERE ss.guid = ? AND e.text != '' "
            "ORDER BY e.span_start DESC, e.episode_id DESC";
        if (limit > 0) sql += " LIMIT ?";
        Stmt s(db, sql);
        s.bind(1, session_guid);
        if (limit > 0) s.bind(2, limit);
        while (s.step()) {
            out.push_back({s.column_int(0), s.column_text(1),
                           s.column_text(2), s.column_text(3)});
        }
        return out;
    }

    // X67: the coverage path's turn read — one row per turn of the
    // session in POSITION order (position 1 = oldest), the same ordering
    // key turns_by_session_desc uses (§1b-1: COALESCE(started_on,
    // created_at), never created_at alone). The summary rides along via
    // LEFT JOIN: ''-text marker rows (poison-abandon) count as "no
    // summary" and take their episode_id with them (a stale summary is
    // still a summary). Orphan turn summaries (turn_id IS NULL) have no
    // position and never appear.
    std::vector<Backend::CoverageTurnRow> Backend::Impl::coverage_turns(
            const std::string& session_guid) {
        std::vector<CoverageTurnRow> out;
        if (session_guid.empty()) return out;
        Stmt s(db,
            "SELECT t.turn_id, t.user_text, t.assistant_text, "
            "       datetime(COALESCE(t.started_on, t.created_at),'unixepoch','localtime'), "
            "       COALESCE(ts.text, ''), COALESCE(ts.episode_id, 0) "
            "FROM turns t "
            "JOIN sessions ss ON t.session_id = ss.session_id "
            "LEFT JOIN turn_summaries ts "
            "       ON ts.turn_id = t.turn_id AND ts.text IS NOT NULL AND ts.text <> '' "
            "WHERE ss.guid = ? "
            "ORDER BY COALESCE(t.started_on, t.created_at) ASC, t.turn_id ASC");
        s.bind(1, session_guid);
        while (s.step()) {
            out.push_back({s.column_int(0), s.column_text(1), s.column_text(2),
                           s.column_text(3), s.column_text(4), s.column_int(5)});
        }
        return out;
    }

    // X67: the coverage path's episode read — the session's episodes
    // with their text and display span_end (same rendering as
    // episodes_by_session_desc). Empty-text rows are skipped.
    std::vector<Backend::CoverageEpisodeRow> Backend::Impl::coverage_episodes(
            const std::string& session_guid) {
        std::vector<CoverageEpisodeRow> out;
        if (session_guid.empty()) return out;
        Stmt s(db,
            "SELECT e.episode_id, e.text, "
            "       datetime(e.span_end,'unixepoch','localtime') "
            "FROM episodes e "
            "JOIN sessions ss ON e.session_id = ss.session_id "
            "WHERE ss.guid = ? AND e.text != '' "
            "ORDER BY e.episode_id ASC");
        s.bind(1, session_guid);
        while (s.step()) {
            out.push_back({s.column_int(0), s.column_text(1), s.column_text(2)});
        }
        return out;
    }



    // Exact-match existence check for import idempotency: same text +
    // same created_at timestamp already present among knowledge notes.
    // Used by the importers so re-running an import (or feeding overlapping
    // exports) doesn't duplicate rows. Normalizes `text` the same way the
    // note write path does (strip the Decision/Design-number label, trim,
    // then absolute home-dir paths -> "~/") — otherwise a chunk containing
    // e.g. "/Users/reid/..." never matches what's actually in the table
    // (already normalized to "~/...") and gets re-inserted on every run.
    bool Backend::Impl::note_exists_exact(const std::string& text, const std::string& created_at) {
        std::string t = normalize_path(strip_decision_number_prefix(text));
        // created_at is an INTEGER epoch; binding the "%F %T" string never
        // matched (SQLite does no implicit conversion), so the probe was
        // always false and every re-import duplicated rows. Use the same
        // resolve_epoch the store path uses, so probe and insert agree.
        Stmt s(db, "SELECT 1 FROM knowledge WHERE kind = 'note' AND text = ? AND created_at = ? LIMIT 1");
        s.bind(1, t);
        s.bind(2, resolve_epoch(created_at));
        return s.step();
    }


    // Mirrors note_exists_exact for the decisions table (same
    // normalize-before-compare fix applies here too — plus the
    // decision-number-prefix strip, since store_decision() strips that
    // before storing too).
    bool Backend::Impl::decision_exists_exact(const std::string& text, const std::string& created_at) {
        std::string t = normalize_path(strip_decision_number_prefix(text));
        Stmt s(db, "SELECT 1 FROM knowledge WHERE kind = 'decision' AND text = ? AND created_at = ? LIMIT 1");
        s.bind(1, t);
        s.bind(2, resolve_epoch(created_at));  // INTEGER epoch, see note_exists_exact
        return s.step();
    }


    // Which real session was current at `ts`? "" when none fits.
    //
    // X70 (decision 2337): sessions.started_on/ended_on are ignored — the
    // span is DERIVED from the session's turns (start = MIN(COALESCE(
    // started_on, created_at)), end = MAX(created_at)).
    //
    // A session's effective start is the EARLIER of the derived start and
    // the timestamp encoded in its guid (YYYYMMDD_HHMMSS_hex): the derived
    // start comes from the turns actually stored, so a session whose opening
    // turns were never captured looks like it began far too late — exactly
    // the gap an import is filling.
    //
    // The session with the greatest start at or before `ts` wins. Synthetic
    // import guids are excluded (they are what we are trying to replace),
    // and a session whose derived end is more than a day before `ts` is not
    // a match — otherwise a years-old history import gets filed under
    // whatever session happened to be open last. A session with no turns
    // has no derived end and stays unbounded, as an ended_on NULL did.
    std::string Backend::Impl::session_guid_at(const std::string& ts) {
        const int64_t ep = resolve_epoch(ts);
        Stmt s(db,
            "WITH s AS ("
            "  SELECT guid,"
            "         (SELECT MAX(t.created_at) FROM turns t"
            "           WHERE t.session_id = sessions.session_id) AS end_at,"
            "         MIN(COALESCE((SELECT MIN(COALESCE(t.started_on, t.created_at)) FROM turns t"
            "                        WHERE t.session_id = sessions.session_id), 1e18),"
            "             COALESCE(unixepoch("
            "               substr(guid,1,4)||'-'||substr(guid,5,2)||'-'||substr(guid,7,2)||' '||"
            "               substr(guid,10,2)||':'||substr(guid,12,2)||':'||substr(guid,14,2),"
            "               'utc'), 1e18)) AS start_at"
            "    FROM sessions"
            "   WHERE guid NOT LIKE 'telegram-import%' AND guid NOT LIKE 'import-%')"
            "SELECT guid FROM s "
            " WHERE start_at <= ?1 AND (end_at IS NULL OR end_at >= ?1 - 86400) "
            " ORDER BY start_at DESC LIMIT 1");
        s.bind(1, ep);
        return s.step() ? s.column_text(0) : std::string();
    }


    // Fuzzy dedup against live-captured turns: exact user_text, timestamp
    // within ±window_seconds. Catches import overlap with turns Ragger
    // captured live (identical content, a few seconds of clock skew —
    // message send time vs. capture time, plus any tz-conversion rounding).
    // --- splice support -------------------------------------------------
    //
    // Normalize for the splice comparison: drop the bold/italic markers and
    // collapse whitespace, but KEEP backticks. Code spans and fences are the
    // one kind of formatting that carries meaning — losing the boundary turns
    // a stored command into prose — so they must agree on both sides rather
    // than being normalized away. Bold and italic are cosmetic and are the
    // markers most likely to differ between a captured reply and the same
    // reply rebuilt from Telegram entity spans.
    //
    // `raw_at` receives, for each byte of the result, the index of the byte it
    // came from in `s`, so a match found in normalized space can be mapped
    // back to raw offsets.
    std::string normalize_for_splice(const std::string& s,
                                     std::vector<size_t>* raw_at) {
        std::string out;
        out.reserve(s.size());
        bool prev_space = false;
        for (size_t i = 0; i < s.size(); ++i) {
            const char c = s[i];
            if (c == '*') continue;                       // ** bold, * italic
            if (c == '\n' || c == '\t' || c == ' ' || c == '\r') {
                if (prev_space || out.empty()) continue;
                out.push_back(' ');
                if (raw_at) raw_at->push_back(i);
                prev_space = true;
                continue;
            }
            prev_space = false;
            out.push_back(c);
            if (raw_at) raw_at->push_back(i);
        }
        while (!out.empty() && out.back() == ' ') {
            out.pop_back();
            if (raw_at) raw_at->pop_back();
        }
        return out;
    }

    /// Splice `stored` into `imported`, returning the grown text.
    ///
    /// The capture bug kept only the LAST assistant block, so a stored reply
    /// is typically a *suffix* of the full one — a prefix test would reject
    /// exactly the rows this repairs. The rule is therefore containment in
    /// either direction, and the stored bytes are never rewritten: only the
    /// text lying OUTSIDE the match is recovered, so correctly captured
    /// formatting survives and recovered text is appended around it.
    ///
    /// Returns nullopt when there is nothing to do: no containment (never
    /// guess), or the stored text already holds everything.
    std::optional<std::string> splice_text(const std::string& stored,
                                           const std::string& imported) {
        if (imported.empty()) return std::nullopt;
        if (stored.empty())   return imported;
        // Exact containment first — with entity-rebuilt imports this is the
        // normal case and needs no mapping. LAST occurrence: the stored text
        // is the tail of the reply, so the last match recovers the most.
        if (const size_t p = imported.rfind(stored); p != std::string::npos) {
            if (imported.size() == stored.size()) return std::nullopt;
            return imported.substr(0, p) + stored + imported.substr(p + stored.size());
        }
        std::vector<size_t> imap;
        const std::string ni = normalize_for_splice(imported, &imap);
        const std::string ns = normalize_for_splice(stored, nullptr);
        if (ns.empty() || ni.empty()) return std::nullopt;
        if (ni.find(ns) == std::string::npos) return std::nullopt;   // no guessing
        const size_t np = ni.rfind(ns);
        if (ns.size() == ni.size()) return std::nullopt;             // same content
        // Map the normalized match back to raw byte offsets in `imported`.
        //
        // Then widen the match over the markers normalization made invisible.
        // Without this the boundary doubles them: the stored text opens with
        // "**bold**", the match begins at the 'b', and the imported "**" just
        // before it stays behind in the recovered prefix — producing
        // "****bold**". The markers immediately flanking the match belong to
        // the matched region, not to the text being recovered around it.
        size_t raw_begin = imap[np];
        const size_t last = np + ns.size() - 1;
        size_t raw_end    = imap[last] + 1;   // one past the match's last byte
        while (raw_begin > 0 && imported[raw_begin - 1] == '*') --raw_begin;
        while (raw_end < imported.size() && imported[raw_end] == '*') ++raw_end;
        std::string out = imported.substr(0, raw_begin) + stored;
        if (raw_end < imported.size()) out += imported.substr(raw_end);
        return out == stored ? std::nullopt : std::optional<std::string>(out);
    }

    bool Backend::Impl::turn_exists_fuzzy(const std::string& user_text, const std::string& ts,
                           int back_seconds, int forward_seconds) {
        // created_at is an INTEGER epoch — compare against resolved integer
        // bounds (the old datetime(?,?) form compared TEXT to INTEGER and
        // never matched).
        const int64_t ep = resolve_epoch(ts);
        // Prefix match, not just equality: when the user steers mid-turn, the
        // captured user_text is the original prompt with the steering message
        // appended, so it only STARTS with the imported message. Exact match
        // alone re-imported every steered turn. Guarded by a length floor so
        // short texts ("ok", "yes") can't prefix-match an unrelated turn.
        // Three ways to recognise the same exchange:
        //   1. identical text;
        //   2. the captured text STARTS with the imported message (the user
        //      steered mid-turn, so capture appended the steering message);
        //   3. the first 120 characters agree (same as 2, but the host also
        //      spliced its own envelope into the middle of the captured text,
        //      so neither string is a prefix of the other).
        Stmt s(db,
            "SELECT 1 FROM turns WHERE (user_text = ?1 OR "
            "(length(?1) >= 40 AND substr(user_text, 1, length(?1)) = ?1) OR "
            "(length(?1) >= 120 AND length(user_text) >= 120 AND "
            " substr(user_text, 1, 120) = substr(?1, 1, 120))) "
            "AND created_at BETWEEN ?2 AND ?3 LIMIT 1");
        s.bind(1, user_text);
        s.bind(2, ep - back_seconds);
        s.bind(3, ep + forward_seconds);
        return s.step();
    }

    // Same predicate as turn_exists_fuzzy, but returns the row so the caller
    // can try to grow it instead of skipping it.
    std::optional<TurnRecord> Backend::Impl::find_turn_fuzzy(
            const std::string& user_text, const std::string& ts,
            int back_seconds, int forward_seconds) {
        const int64_t ep = resolve_epoch(ts);
        Stmt s(db,
            "SELECT turn_id, user_text, COALESCE(assistant_text, '') FROM turns "
            "WHERE (user_text = ?1 OR "
            "(length(?1) >= 40 AND substr(user_text, 1, length(?1)) = ?1) OR "
            "(length(?1) >= 120 AND length(user_text) >= 120 AND "
            " substr(user_text, 1, 120) = substr(?1, 1, 120))) "
            "AND created_at BETWEEN ?2 AND ?3 LIMIT 1");
        s.bind(1, user_text);
        s.bind(2, ep - back_seconds);
        s.bind(3, ep + forward_seconds);
        if (!s.step()) return std::nullopt;
        TurnRecord r;
        r.turn_id        = s.column_int(0);
        r.user_text      = s.column_text(1);
        r.assistant_text = s.column_text(2);
        return r;
    }

    // Anchor on the ASSISTANT side instead of the user side.
    //
    // A host can merge several consecutive user messages into one turn while
    // the export still lists them separately. The fragment then matches no
    // stored user_text and looks like a new exchange, so the importer inserts
    // a duplicate turn carrying a verbatim copy of a reply already stored
    // (observed: live turn 4465 merged two messages; the import made 4490 out
    // of the second one with a byte-identical 2043-char reply).
    //
    // An exactly equal reply inside the window is the same exchange whatever
    // the user side looks like. The length floor keeps short boilerplate
    // ("Done.", "Yes.") from colliding across unrelated turns; a reply of
    // this size repeating verbatim by chance is not a realistic worry.
    std::optional<TurnRecord> Backend::Impl::find_turn_by_assistant(
            const std::string& assistant_text, const std::string& ts,
            int back_seconds, int forward_seconds) {
        constexpr size_t kMinAssistantAnchor = 80;
        if (assistant_text.size() < kMinAssistantAnchor) return std::nullopt;
        const int64_t ep = resolve_epoch(ts);
        Stmt s(db,
            "SELECT turn_id, user_text, COALESCE(assistant_text, '') FROM turns "
            "WHERE assistant_text = ?1 AND created_at BETWEEN ?2 AND ?3 LIMIT 1");
        s.bind(1, assistant_text);
        s.bind(2, ep - back_seconds);
        s.bind(3, ep + forward_seconds);
        if (!s.step()) return std::nullopt;
        TurnRecord r;
        r.turn_id        = s.column_int(0);
        r.user_text      = s.column_text(1);
        r.assistant_text = s.column_text(2);
        return r;
    }

    // Grow an existing turn from a richer copy of the same exchange.
    //
    // Only ever ADDS text: each side is spliced independently, and a side
    // whose stored text is not contained in the incoming one is left alone
    // (the user side normally stores MORE than an export — the host splices
    // its routing envelope and steering labels in — so that side usually has
    // nothing to do, which is the correct outcome rather than a failure).
    //
    // What moves and what does not: created_at and started_on are the
    // exchange's own identity and never change. The turn is re-embedded
    // because its text changed. The turn summary is flagged stale so the
    // catch-up regenerates it (that is what moves summarized_on), and the
    // episode holding the turn gets a fresh modified_on while its span_*
    // stay put — the span is which turns belong to it, which this does not
    // alter.
    SpliceResult Backend::Impl::splice_turn_text(int turn_id,
                                                 const std::string& user_text,
                                                 const std::string& assistant_text,
                                                 const std::string& started_ts,
                                                 bool dry_run) {
        SpliceResult out;
        Stmt q(db, "SELECT user_text, COALESCE(assistant_text, ''), created_at, started_on "
                   "FROM turns WHERE turn_id = ?");
        q.bind(1, turn_id);
        if (!q.step()) return out;
        const std::string cur_u    = q.column_text(0);
        const std::string cur_a    = q.column_text(1);
        const int64_t     created  = q.column_int64(2);
        const bool        no_start = q.is_null(3);

        const auto new_u = splice_text(cur_u, user_text);
        const auto new_a = splice_text(cur_a, assistant_text);

        // started_on is the time the user's message arrived — exactly what a
        // Telegram export stamps a turn with, and a column almost no captured
        // row has. Supply it ONLY into a NULL (never correct a stored value:
        // Reid's rule is that a turn's own timestamps do not move), and only
        // when it precedes created_at, since a start after the reply finished
        // means the match is wrong and the row should be left alone.
        const int64_t start_ep = started_ts.empty() ? 0 : resolve_epoch(started_ts);
        const bool fill_started = no_start && start_ep > 0 && created > 0 &&
                                  start_ep < created;

        if (!new_u && !new_a && !fill_started) return out;

        const std::string final_u = new_u ? *new_u : cur_u;
        const std::string final_a = new_a ? *new_a : cur_a;
        out.grew_user      = new_u.has_value();
        out.grew_assistant = new_a.has_value();
        out.filled_started = fill_started;
        out.added_bytes    = static_cast<int>((final_u.size() + final_a.size()) -
                                              (cur_u.size() + cur_a.size()));
        if (dry_run) return out;

        // A timestamp fill alone changes no text: no re-embed, no stale flag,
        // no episode touch, no reindex. Those belong to a content change.
        if (!new_u && !new_a) {
            Stmt su(db, "UPDATE turns SET started_on = ? WHERE turn_id = ? AND started_on IS NULL");
            su.bind(1, start_ep);
            su.bind(2, turn_id);
            if (!su.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
            return out;
        }

        // Embed outside the write (ORDER contract: validate -> embed -> write).
        std::vector<float> emb;
        bool have_emb = false;
        try {
            emb = require_embedder().encode(turn_embed_text(final_u, final_a));
            have_emb = true;
        } catch (const std::exception&) {
            have_emb = false;   // leave the old vector; the backfill will catch it
        }

        Transaction tx(db);
        Stmt up(db, have_emb
            ? "UPDATE turns SET user_text = ?, assistant_text = ?, "
              "embedding_version = ?, embedding = ? WHERE turn_id = ?"
            : "UPDATE turns SET user_text = ?, assistant_text = ? WHERE turn_id = ?");
        up.bind(1, final_u);
        up.bind(2, final_a);
        if (have_emb) {
            bind_embedding_version(up.raw(), 3, emb);
            bind_embedding(up.raw(), 4, emb);
            up.bind(5, turn_id);
        } else {
            up.bind(3, turn_id);
        }
        if (!up.exec())
            throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));

        if (fill_started) {
            Stmt su(db, "UPDATE turns SET started_on = ? WHERE turn_id = ? AND started_on IS NULL");
            su.bind(1, start_ep);
            su.bind(2, turn_id);
            if (!su.exec())
                throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));
        }

        Stmt st(db, "UPDATE turn_summaries SET stale = stale + 1 "
                    "WHERE turn_id = ? AND text IS NOT NULL AND text <> ''");
        st.bind(1, turn_id);
        if (!st.exec())
            throw std::runtime_error(std::format(lang::ERR_STORE_FAILED, sqlite3_errmsg(db)));

        // span_start/span_end are untouched: membership did not change. The
        // episode row is left entirely alone -- see assemble_one_group: its
        // text did not change, so its modified_on must not move.

        text_index_->index_record("turns", turn_id, final_u + "\n" + final_a);
        tx.commit();
        invalidate_raw_turn_cache();
        invalidate_turn_cache();
        return out;
    }


    // Collapse whitespace, drop zero-width/variation-selector/control
    // characters, and case-fold so the same exchange pasted through two
    // different clients (Telegram markdown escaping vs. Claude.ai's raw
    // text) compares equal. Comparison-only — never used for storage.
    std::string Backend::Impl::normalize_for_compare(const std::string& s) {
        std::string out;
        out.reserve(s.size());
        bool prev_space = false;
        for (unsigned char c : s) {
            // Drop ASCII control chars outright (keep the rest of UTF-8
            // multibyte sequences as-is; this is a coarse cross-source
            // comparison, not a full Unicode normalizer).
            if (c < 0x20 && c != '\n') continue;
            if (c == '\n' || c == '\t' || c == ' ') {
                if (!prev_space && !out.empty()) out.push_back(' ');
                prev_space = true;
                continue;
            }
            prev_space = false;
            out.push_back(static_cast<char>(std::tolower(c)));
        }
        while (!out.empty() && out.back() == ' ') out.pop_back();
        return out;
    }


    // Cross-source overlap lookup: scan turns for a user_text that
    // normalizes-equal (see normalize_for_compare), ignoring timestamp
    // entirely. Used to reconcile the same exchange captured from two
    // different importers whose timestamps have no reason to agree.
    std::optional<TurnRecord> Backend::Impl::find_turn_by_text(const std::string& user_text) {
        std::string target = normalize_for_compare(user_text);
        if (target.empty()) return std::nullopt;
        Stmt s(db,
            "SELECT t.turn_id, t.user_text, t.assistant_text, m.name, "
            "datetime(t.created_at,'unixepoch','localtime'), ss.guid "
            "FROM turns t "
            "LEFT JOIN models m ON t.model_id = m.model_id "
            "LEFT JOIN sessions ss ON t.session_id = ss.session_id "
            "WHERE t.user_text LIKE '%' || substr(?, 1, 40) || '%'");
        // Narrow with a cheap substring prefilter (avoids a full table
        // scan through normalize_for_compare on every row), then confirm
        // with the real normalized comparison in C++.
        s.bind(1, user_text.substr(0, 40));
        while (s.step()) {
            std::string cand = s.column_text(1);
            if (normalize_for_compare(cand) == target) {
                return TurnRecord{
                    s.column_int(0), cand, s.column_text(2),
                    s.column_text(3), s.column_text(4), s.column_text(5)
                };
            }
        }
        return std::nullopt;
    }


    // Upgrade an existing turn's timestamp/session_guid in place. Empty
    // args leave that field untouched. session_guid resolves/creates a
    // sessions row same as store_turn.
    bool Backend::Impl::update_turn_meta(int turn_id, const std::string& timestamp,
                          const std::string& session_guid) {
        if (timestamp.empty() && session_guid.empty()) return true;

        // X70: the sessions.started_on/ended_on span columns are ignored —
        // readers derive the span from turns, so a timestamp/session move
        // needs no span bookkeeping here (the old full MIN/MAX recompute
        // is gone). Existing column values stay, unread.
        std::string sql = "UPDATE turns SET ";
        bool first = true;
        int new_session_id = 0;
        if (!timestamp.empty()) { sql += "created_at = ?"; first = false; }
        if (!session_guid.empty()) {
            if (!first) sql += ", ";
            sql += "session_id = ?";
        }
        sql += " WHERE turn_id = ?";
        Transaction tx(db);
        Stmt s(db, sql);
        int idx = 1;
        int64_t new_created_at = 0;   // epoch; only meaningful when !timestamp.empty()
        if (!timestamp.empty()) {
            new_created_at = resolve_epoch(timestamp);
            s.bind(idx++, new_created_at);  // INTEGER epoch
        }
        if (!session_guid.empty()) {
            new_session_id = get_or_create_session(session_guid);
            s.bind(idx++, new_session_id);
        }
        s.bind(idx, turn_id);
        // X12 (M5): a failed turns UPDATE used to be swallowed (changed=false,
        // silent return false). Check it and throw; the RAII Transaction
        // rolls the whole thing back.
        if (!s.exec())
            throw std::runtime_error(std::format(
                "update_turn_meta (turn {}): {}", turn_id, sqlite3_errmsg(db)));
        const bool changed = sqlite3_changes(db) > 0;
        if (changed) {
            // Keep the turn-summary invariant (rule 18): turn_summaries.turn_datetime
            // always equals its turn's created_at, and its session_id follows
            // the turn. Propagate ONLY the columns that moved, in the SAME
            // transaction, so a failed turn-summary write rolls the turns UPDATE (and
            // any new session) back too. A turn with no turn-summary row matches 0 rows
            // here — not an error, unchanged behavior.
            std::string ts_update = "UPDATE turn_summaries SET ";
            bool turn_summary_first = true;
            if (!timestamp.empty()) { ts_update += "turn_datetime = ?"; turn_summary_first = false; }
            if (!session_guid.empty()) {
                if (!turn_summary_first) ts_update += ", ";
                ts_update += "session_id = ?";
            }
            ts_update += " WHERE turn_id = ?";
            Stmt ls(db, ts_update);
            int lidx = 1;
            if (!timestamp.empty()) ls.bind(lidx++, new_created_at);
            if (!session_guid.empty()) ls.bind(lidx++, new_session_id);
            ls.bind(lidx, turn_id);
            if (!ls.exec())
                throw std::runtime_error(std::format(
                    "update_turn_meta turn summary (turn {}): {}", turn_id, sqlite3_errmsg(db)));
        }
        tx.commit();
        if (changed) invalidate_raw_turn_cache();  // LR S75: time/session moved
        return changed;
    }


    // Recipe ingredients (issue #23): current decisions — fetched by recency
    // (not semantic search) for the default tiered payload. Returned
    // newest-first. (PHASE8: the old recent-summary fetch is gone with its
    // table; recipes read episodes since PHASE5.)
    std::vector<std::string> Backend::Impl::current_decisions(int limit) {
        std::vector<std::string> out;
        if (limit <= 0) return out;
        Stmt s(db,
            "SELECT text FROM knowledge WHERE kind = 'decision' AND status = 'current' "
            "ORDER BY created_at DESC, knowledge_id DESC LIMIT ?");
        s.bind(1, limit);
        while (s.step()) {
            auto text = s.column_text(0);
            if (!text.empty()) out.push_back(std::move(text));
        }
        return out;
    }


    // X37: the read behind the `knowledge` ingredient — same table, same
    // newest-first order, but every filter is a parameter instead of a
    // literal. The `status == ""` case is current_decisions()'s active-set
    // predicate copied VERBATIM (`status = 'current'`), and so is its habit
    // of skipping empty-text rows: the two reads must never disagree about
    // what "active" means, and the test asserts they return the same set for
    // decision rows. If current_decisions() ever changes, change this too.
    std::vector<KnowledgeRow> Backend::Impl::knowledge_for_context(
            const std::string& kind, const std::string& status,
            const std::string& session_guid, int limit) {
        std::vector<KnowledgeRow> out;
        std::string sql =
            "SELECT k.knowledge_id, k.kind, k.text, "
            "       datetime(k.created_at,'unixepoch','localtime') "
            "FROM knowledge k";
        // Corpus-wide when no guid; otherwise only rows whose session_id
        // resolves to that guid (an unknown guid matches nothing — the
        // ruling every other session-scoped read follows).
        if (!session_guid.empty())
            sql += " JOIN sessions ss ON k.session_id = ss.session_id";
        sql += " WHERE 1=1";
        if (!kind.empty())   sql += " AND k.kind = ?";
        if (status.empty())  sql += " AND k.status = 'current'";
        else                 sql += " AND k.status = ?";
        if (!session_guid.empty()) sql += " AND ss.guid = ?";
        sql += " ORDER BY k.created_at DESC, k.knowledge_id DESC";
        if (limit > 0) sql += " LIMIT ?";   // 0 = unlimited
        Stmt s(db, sql);
        // Binds follow the order the placeholders appear in the SQL above.
        int idx = 1;
        if (!kind.empty())        s.bind(idx++, kind);
        if (!status.empty())      s.bind(idx++, status);
        if (!session_guid.empty()) s.bind(idx++, session_guid);
        if (limit > 0)            s.bind(idx, limit);
        while (s.step()) {
            auto text = s.column_text(2);
            if (text.empty()) continue;   // verbatim: see current_decisions()
            out.push_back({s.column_int(0), s.column_text(1),
                           std::move(text), s.column_text(3)});
        }
        return out;
    }


    // X39: the read behind the `sessions` ingredient — named sessions,
    // most recently active first. X70 (decision 2337): "most recently
    // active" is the session's DERIVED end — MAX(turns.created_at) —
    // falling back to the sessions row's created_at when it has no turns;
    // the started_on/ended_on columns are not read. Rows with a NULL or
    // empty name are skipped — the ingredient is a list of TITLES.
    // `exclude_guid` ("" = none) drops the current session; `limit` 0 means
    // unlimited. The returned `ended_on` carries the activity time rendered
    // as local wall-time, matching knowledge_for_context's timestamp
    // convention.
    std::vector<SessionTitleRow> Backend::Impl::recent_session_titles(
            int limit, const std::string& exclude_guid) {
        std::vector<SessionTitleRow> out;
        std::string sql =
            "SELECT guid, name, "
            "       datetime(COALESCE((SELECT MAX(t.created_at) FROM turns t"
            "                          WHERE t.session_id = sessions.session_id),"
            "                         created_at),"
            "                'unixepoch','localtime') "
            "FROM sessions "
            "WHERE name IS NOT NULL AND name != ''";
        if (!exclude_guid.empty()) sql += " AND guid != ?";
        // session_id DESC breaks ties deterministically when two sessions
        // share an activity second (same discipline as knowledge_for_context).
        sql += " ORDER BY COALESCE((SELECT MAX(t.created_at) FROM turns t"
               "                    WHERE t.session_id = sessions.session_id),"
               "                   created_at) DESC,"
               " session_id DESC";
        if (limit > 0) sql += " LIMIT ?";   // 0 = unlimited
        Stmt s(db, sql);
        int idx = 1;
        if (!exclude_guid.empty()) s.bind(idx++, exclude_guid);
        if (limit > 0)             s.bind(idx, limit);
        while (s.step())
            out.push_back({s.column_text(0), s.column_text(1), s.column_text(2)});
        return out;
    }


    // LR S60: the old CLI-only status setter is gone — `decision
    // set-status` now goes through agent_update on knowledge:<id>, like
    // every other status change. One write path, one status discipline.


    // Decisions with an arbitrary status, most recent first — e.g.
    // status="roadmap" to list planned/future work explicitly (roadmap
    // entries are deliberately excluded from current_decisions()'s
    // recall-pipeline query so unfinished plans don't clutter every
    // session's context).
    std::vector<std::string> Backend::Impl::decisions_by_status(const std::string& status, int limit) {
        std::vector<std::string> out;
        if (limit <= 0) return out;
        Stmt s(db,
            "SELECT text FROM knowledge WHERE kind = 'decision' AND status = ? "
            "ORDER BY created_at DESC, knowledge_id DESC LIMIT ?");
        s.bind(1, status);
        s.bind(2, limit);
        while (s.step()) {
            auto text = s.column_text(0);
            if (!text.empty()) out.push_back(std::move(text));
        }
        return out;
    }


    // PHASE8: the old summary text/tag update paths are gone.
    // Their only live callers were the draft path (removed in PHASE5) and the
    // public facade; honest history wins — text is never rewritten in place
    // (store a new row with supersedes), and tags/status change through
    // agent_update on knowledge:<id>.

} // namespace ragger::sqlite
