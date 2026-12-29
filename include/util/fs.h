/**
 * Filesystem helpers — small utilities that were previously open-coded in
 * several modules (reading a file into a string, resolving the user's home
 * directory).
 *
 * home_dir() is the single source of truth for "where is HOME": it honors the
 * HOME environment variable (so a relocated home such as an external-drive
 * mount is respected) and falls back to the passwd database when HOME is unset
 * (e.g. under a daemon). `expand_path()` (config.h) is built on top of it.
 */
#pragma once

#include <string>
#include <vector>

namespace ragger {

/// Read an entire file into a string. Returns empty string if the file does
/// not exist or cannot be opened.
std::string read_file_to_string(const std::string& path);

/// The user's home directory: $HOME if set, else the passwd entry for the
/// current uid. Returns empty string if neither is available.
std::string home_dir();

/// Replace a leading home-directory prefix with "~/". Paths outside the home
/// directory are returned unchanged. Use when storing human-facing paths
/// (document imports, etc.) so they stay portable across machines.
std::string collapse_home(const std::string& path);

/// Set the Ragger base-directory override. Testing-only escape hatch, set
/// once at startup from the hidden `--ragger-base <path>` CLI flag before
/// any config/path resolution happens. No environment-variable equivalent
/// by design — CLI-only. Empty (default, unset) means "use $HOME/.ragger".
void set_ragger_base_override(const std::string& path);

/// The Ragger base directory: the `--ragger-base` override if set, else
/// `$HOME/.ragger`. This is the ONE place every other Ragger path (DB,
/// logs, models, recipes, formats, socket, token) is rooted
/// from — so pointing this at a throwaway directory relocates the entire
/// on-disk footprint for testing, with nothing else to configure.
std::string ragger_base_dir();

/// Archive one or more SQLite DBs' file(s) (each DB's main file, plus its
/// -wal/-shm siblings if present) into ONE
/// "<primary-stem>_BACKUP_<YYYYMMDD-HHMMSS>.tar.gz" next to the primary DB --
/// same naming convention as the pre-migration backup in schema.cpp
/// uses for pre-migration snapshots. `extra_db_paths` are bundled into the
/// same archive (e.g. stats.db alongside memories.db) -- entries that don't
/// exist are silently skipped, so an optional/never-created sibling DB is
/// not an error. Falls back to .zip, then a plain .db copy of just the
/// primary DB, if tar/zip aren't available. The caller's DB connection(s)
/// must already be closed/checkpointed (or otherwise quiescent) before
/// calling this -- it does not checkpoint or coordinate with a live
/// connection itself. Returns the archive path actually written. Throws
/// std::runtime_error if every method fails.
std::string archive_db_files(const std::string& db_path,
                              const std::vector<std::string>& extra_db_paths = {});

/// Validate a HuggingFace "provider/model" repo id for use as a filesystem
/// path segment (POST /models/download). Rejects anything that could escape
/// the models directory or smuggle separators: requires exactly one '/',
/// both parts non-empty, each part only [A-Za-z0-9._-] and not "." or "..",
/// no backslash, no embedded NUL, total length <= 200. Pure — no filesystem
/// access. (C §1.6)
bool is_safe_model_repo(std::string_view repo);

/// Result of choosing which files to fetch for an ONNX embedding model.
/// `model` is empty when the repo has no usable ONNX export; `reason` then
/// explains why, for the user, and `candidates` lists any .onnx files that
/// were present but not auto-selectable.
struct OnnxPick {
    std::string model;                      ///< repo-relative .onnx to fetch
    std::string data;                       ///< external-data sidecar, or ""
    std::string reason;                     ///< set only when model is empty
    std::vector<std::string> candidates;    ///< .onnx files seen, when ambiguous
};

/// Choose the ONNX file to download from a HuggingFace repo's file list.
/// Pure — takes the repo-relative filenames and decides; no network, no
/// filesystem. Preference order: onnx/model.onnx, then model.onnx. If
/// neither exists but exactly one *.onnx does, that one is used. More than
/// one leaves the choice to the user (ambiguous). A matching ".onnx_data"
/// sidecar is reported in `data` — models above 2 GB store their weights
/// there and are unusable without it.
OnnxPick choose_onnx_files(const std::vector<std::string>& repo_files);

} // namespace ragger
