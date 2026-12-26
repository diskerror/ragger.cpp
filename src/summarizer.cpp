/**
 * Conversation summarization implementation. See include/ragger/summarizer.h.
 */
#include "summarizer.h"

#include "config.h"
#include "inference.h"
#include "lang.h"
#include "util/utf8.h"
#include "Logger.h"

#include <algorithm>   // std::max in max_tokens_for_chars
#include <format>
#include <string_view>

namespace ragger {

namespace {

// S26 (C m12): the summary size contract in ONE place (it used to be copied
// verbatim into summarize_transcript and summarize_texts). The arithmetic is
// the original, copied — no number changed.
struct SummaryBudget {
    std::size_t target_chars;
    std::size_t hard_cap;
};

SummaryBudget make_budget(std::size_t source_chars) {
    // Length budget comes only from lang::SUMMARY_TARGET_PCT / SUMMARY_MAX_PCT
    // (kept next to the prompts). P4 retired the per-setting overrides, so
    // there is no user value to defend against any more.
    // The std::max on hard_cap is no longer a guard against target_pct >
    // max_pct; it is what enforces the 40-char floor interaction — hard_cap can
    // never fall below target_chars, and target_chars already carries kMinChars.
    constexpr std::size_t kMinChars = 40;

    SummaryBudget b;
    b.target_chars = std::max(kMinChars,
        source_chars * static_cast<std::size_t>(lang::SUMMARY_TARGET_PCT) / 100);
    b.hard_cap = std::max(b.target_chars,
        source_chars * static_cast<std::size_t>(lang::SUMMARY_MAX_PCT) / 100);
    return b;
}

// Derive a per-call max_tokens from a hard_cap (in characters): enough tokens
// to express the cap, plus headroom so a summary that lands exactly at the cap
// is never cut off by the token limit. 4 chars/token is a deliberate
// approximation for English (not a real tokenizer); round up, then add 10%.
//
// kMinTokens is load-bearing, not a safety nicety. The cap is a fraction of
// the SOURCE, so a short turn produces a tiny cap: a 616-char source caps at
// 369 chars = 103 tokens. The model does not obey the cap — it writes its
// usual ~250 tokens regardless — so the token limit bites first, the reply
// comes back with finish_reason "length", and chat_memory discards it as
// unusable. The row then fails outright instead of being summarized.
//
// Measured: a full regeneration of 5,072 live turn summaries failed on 551 of
// them (11%), and the failures were the SHORT sources (mean 616 chars, versus
// 1,974 for the rows that succeeded) — the exact opposite of what a token
// limit is normally expected to hit. The pairing with SUMMARY_MIN_WORDS = 1 is
// what exposed it: short turns used to be floor-copied and never reached the
// model at all.
//
// So the token budget must be large enough for the model to FINISH, and the
// cap is then enforced on the finished text by the caller (which prefers a
// copy of the source when the model overshoots — the right answer for a short
// turn anyway). A token limit is a transport constraint; the length contract
// is a text constraint, and conflating them throws away usable work.
constexpr int kMinTokens = 512;

int max_tokens_for_chars(std::size_t chars) {
    const std::size_t tokens = (chars + 3) / 4;            // ceil(chars / 4)
    const int derived = static_cast<int>(tokens + (tokens + 9) / 10);
    return std::max(derived, kMinTokens);
}

// Generate one summary, retrying ONCE if the endpoint cut the reply off at the
// token limit.
//
// A truncated reply used to be discarded outright ("so the caller retries" —
// no caller ever did), losing a complete and usable summary because its last
// sentence was clipped. Retrying needs care in two ways:
//
//  - The retry must change the ASK, not the cap. The character budget is
//    enforced caller-side and never stated to the model, so re-sending the
//    same messages with a smaller max_tokens would truncate sooner and fail
//    again. A sentence budget is a lever the model does respond to.
//  - It must re-summarize the ORIGINAL source, never the truncated draft. A
//    second pass over the draft sees strictly less than the first did: it can
//    delete, but cannot re-weigh what matters under the tighter constraint.
//
// Only truncation is retried. A connect failure or a 400 propagates on the
// first attempt, because retrying it just doubles the wait before the same
// failure.
std::string generate_with_retry(InferenceClient& inference,
                                const std::vector<Message>& messages,
                                std::size_t hard_cap) {
    const int budget = max_tokens_for_chars(hard_cap);
    try {
        return strip_thinking(inference.chat_memory(messages, budget));
    } catch (const truncated_response_error&) {
        const int sentences = std::clamp(
            static_cast<int>(hard_cap / lang::SUMMARY_RETRY_SENT_CHARS),
            lang::SUMMARY_RETRY_MIN_SENT, lang::SUMMARY_RETRY_MAX_SENT);
        Diskerror::Logger::warn(
            std::format(lang::WARN_SUMMARY_RETRY, sentences));
        std::vector<Message> retry = messages;   // same source, tighter ask
        retry.push_back({"user", std::format(lang::PROMPT_RETRY_SHORTER, sentences)});
        return strip_thinking(inference.chat_memory(retry, budget));
    }
}

// P6 collapse alarm: this exists to MEASURE how often large sources collapse
// — a finished model summary under lang::SUMMARY_ALARM_PCT of its source is
// logged once at warn (source length, summary length, percentage). Alarm
// only: no retry, no re-prompt, no padding. Models asked to lengthen a
// summary pad it, which is worse than a short one; the intended fix for a
// collapsed large source is splitting the source, not regenerating. An empty
// summary is the caller's failure path, not a collapse, so it is skipped.
// The turn/episode id is not in scope at this layer, so the line carries
// lengths only.
void alarm_if_collapsed(std::size_t source_chars, std::size_t summary_chars) {
    if (source_chars == 0 || summary_chars == 0) return;
    if (summary_chars * 100 >=
        source_chars * static_cast<std::size_t>(lang::SUMMARY_ALARM_PCT))
        return;
    Diskerror::Logger::warn(std::format(
        "[summarizer] summary collapsed below alarm: source {} chars, "
        "summary {} chars ({}% of source)",
        source_chars, summary_chars, summary_chars * 100 / source_chars));
}

// The turn-summary system prompt is always lang::PROMPT_TURN_SUMMARY. P3
// retired the turn-prompt override setting, so there is no override to choose
// between and the old build_system_prompt(override) helper is gone. The
// round-2 prompt carries no {} placeholders (length is enforced caller-side),
// so there is nothing to format and nothing that can throw. The built-in is
// always non-empty; callers keep their empty-check only as a defensive guard
// (X10: an empty system prompt must never reach the model).
std::string system_prompt() {
    return std::string(lang::PROMPT_TURN_SUMMARY);
}

// LR S64: summarize_texts gets its OWN template (R9 / new gap 8). The turn summary
// prompt reused verbatim over concatenated turn-summary texts produced narrative
// junk ("The assistant confirmed...", wrapping quotes, wrong pronouns)
// because it never said the input is a SPAN OF SUMMARIES. The round-2 episode
// prompt carries no placeholders (no {N}, no target/cap pair): length is
// enforced caller-side, so there is nothing to format and nothing that can
// throw, so the old try/catch around the format call (PHASE9B 3a) is gone.
// P3 retired the episode-prompt override setting: the prompt is always
// lang::PROMPT_EPISODE_SUMMARY, with no override.
std::string build_episode_prompt() {
    return std::string(lang::PROMPT_EPISODE_SUMMARY);
}

// Stable bracketed markers Hermes prepends to system-injected user turns.
// Matched case-sensitively against the trimmed start of the user text. Kept
// deliberately narrow: each is a phrase Hermes core controls, so a real human
// message is extraordinarily unlikely to begin with one. Note the OUT-OF-BAND
// USER MESSAGE marker is intentionally absent — that wraps a genuine human
// message and should be summarized normally.
constexpr std::string_view kSystemMarkers[] = {
    "[System note:",
    "[Note: model was just switched",
    "[CONTEXT COMPACTION",
    "[IMPORTANT: Background process",
};

std::string_view ltrim_view(std::string_view s) {
    size_t i = 0;
    while (i < s.size() &&
           (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
        ++i;
    return s.substr(i);
}

} // namespace

// Strip <think>…</think> blocks and bare "Thinking Process:\n…\n\n" preambles
// that reasoning models emit before their actual answer. Applied to all
// summarizer output before storage so these never land in the DB.
std::string strip_thinking(const std::string& s) {
    std::string out = s;

    // 1. Strip all <think>…</think> blocks (may be nested or malformed)
    while (true) {
        auto open  = out.find("<think>");
        if (open == std::string::npos) break;
        auto close = out.find("</think>", open);
        if (close == std::string::npos) {
            out.erase(open);  // unterminated — drop to end
        } else {
            out.erase(open, close - open + 8);  // +8 for "</think>"
        }
    }

    // 2. Strip a leading "Thinking Process:\n…\n\n" preamble (no XML tags).
    //    The thinking steps follow the marker; the real answer comes after the
    //    LAST blank line (rfind) — the marker's own \n\n is the first, but the
    //    answer is separated by the final \n\n.
    {
        constexpr std::string_view kTP = "Thinking Process:";
        auto start = out.find_first_not_of(" \t\r\n");
        if (start != std::string::npos && out.compare(start, kTP.size(), kTP) == 0) {
            auto blank = out.rfind("\n\n");
            if (blank != std::string::npos && blank > start)
                out.erase(0, blank + 2);
        }
    }

    // Left-trim any whitespace left behind
    auto first = out.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && first > 0)
        out.erase(0, first);
    else if (first == std::string::npos)
        out.clear();

    return out;
}

// ---------------------------------------------------------------------------
// LR S62: shorter-text rule (see include/summarizer.h).
// ---------------------------------------------------------------------------

size_t count_words(const std::string& s) {
    size_t n = 0;
    bool in_token = false;
    for (const char c : s) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')
            in_token = false;
        else if (!in_token) { in_token = true; ++n; }
    }
    return n;
}

namespace {
// Unicode code-point count (UTF-8 lead bytes; continuation bytes skipped).
size_t count_codepoints(const std::string& s) {
    size_t n = 0;
    for (const unsigned char c : s)
        if ((c & 0xC0) != 0x80) ++n;
    return n;
}
} // namespace

SummaryChoice choose_summary(const std::string& source, const std::string& summary) {
    // An empty summary is not a valid summary: hand it back untouched so the
    // caller's existing empty-check treats it as a failure (as today).
    if (summary.empty()) return {summary, false};

    const size_t src_words = count_words(source);
    if (src_words <= 1) {
        // One-token source (e.g. CJK text without spaces): words are
        // meaningless, compare code points instead.
        if (count_codepoints(summary) >= count_codepoints(source))
            return {source, true};
        return {summary, false};
    }
    // Summary wins only when STRICTLY shorter; ties keep the source.
    if (count_words(summary) >= src_words)
        return {source, true};
    return {summary, false};
}

bool is_system_injected_turn(const std::string& user_text) {
    const std::string_view body = ltrim_view(user_text);
    for (const auto marker : kSystemMarkers) {
        if (body.size() >= marker.size() &&
            body.compare(0, marker.size(), marker) == 0) {
            return true;
        }
    }
    return false;
}

namespace {

// Sentinel that closes a CONTEXT COMPACTION block. Everything from the
// "[CONTEXT COMPACTION" opener through the end of the line containing this
// sentinel is one annotation block. Matching the bracket alone is unsafe —
// the summary body is full of '[...]' lookalikes.
constexpr std::string_view kCompactionEnd = "END OF CONTEXT SUMMARY";

// Which marker (if any) does `body` start with? Returns index into
// kSystemMarkers, or -1.
int leading_marker(std::string_view body) {
    for (size_t k = 0; k < std::size(kSystemMarkers); ++k) {
        const auto m = kSystemMarkers[k];
        if (body.size() >= m.size() && body.compare(0, m.size(), m) == 0)
            return static_cast<int>(k);
    }
    return -1;
}

} // namespace

std::string strip_system_injected_prefix(const std::string& user_text) {
    std::string_view body = ltrim_view(user_text);

    // Strip leading annotation blocks repeatedly — Hermes can stack several
    // (e.g. a model-switch Note followed by a System note).
    for (;;) {
        const int idx = leading_marker(body);
        if (idx < 0) break;

        const std::string_view marker = kSystemMarkers[idx];
        if (marker == "[CONTEXT COMPACTION") {
            // Strip through the end of the line carrying the END sentinel.
            const size_t e = body.find(kCompactionEnd);
            if (e == std::string_view::npos) {
                // Malformed/truncated block — nothing trustworthy follows.
                return "";
            }
            size_t eol = body.find('\n', e);
            body = (eol == std::string_view::npos)
                       ? std::string_view{}
                       : ltrim_view(body.substr(eol + 1));
        } else {
            // Balanced-bracket marker: strip through the matching ']'.
            int depth = 0;
            size_t close = std::string_view::npos;
            for (size_t i = 0; i < body.size(); ++i) {
                if (body[i] == '[') ++depth;
                else if (body[i] == ']') {
                    if (--depth == 0) { close = i; break; }
                }
            }
            if (close == std::string_view::npos) {
                // Unterminated note — nothing trustworthy follows.
                return "";
            }
            body = ltrim_view(body.substr(close + 1));
        }
    }

    return std::string(body);
}

std::string summarize_transcript(
    InferenceClient& inference,
    const std::vector<std::pair<std::string, std::string>>& turns) {
    if (turns.empty()) return "";

    // Summary contract: never longer than the source, target ~30% of it
    // (lang::SUMMARY_TARGET_PCT via make_budget).
    // Short exchanges (slash commands like /exit, single-line greetings)
    // can't be compressed — return them verbatim and skip inference.
    std::string conversation;
    std::size_t source_chars = 0;
    for (const auto& [user_text, asst_text] : turns) {
        // Omit an empty user side entirely (assistant-only turns, e.g. an
        // interrupted turn whose system-note user side was stripped). Emitting
        // a bare "**User:** " line made the model summarize the empty prompt
        // and produce degenerate output like "The assistant ".
        if (!user_text.empty())
            conversation += "**User:** " + user_text + "\n\n";
        conversation += "**Assistant:** " + asst_text + "\n\n";
        source_chars += user_text.size() + asst_text.size();
    }

    // Trivial-turn shortcut: a single short pair gets stored verbatim.
    // 120 chars ≈ a one-line command + a one-line reply.
    if (turns.size() == 1 && source_chars < 120) {
        const auto& [u, a] = turns.front();
        if (a.empty()) return u;
        if (u.empty()) return a;
        return u + " | " + a;
    }

    // Summary size contract (S26: one implementation, see make_budget).
    const SummaryBudget budget = make_budget(source_chars);
    const std::size_t hard_cap = budget.hard_cap;

    const std::string system_text = system_prompt();
    // X10 (M13): an empty system prompt must never reach the model — it would
    // turn the summary into an unguarded request whose result gets stored while
    // the caller's failure bookkeeping never runs. The built-in prompt is always
    // non-empty (P3 removed the override that could be blank), so this guard is
    // purely defensive; return the same failure value an inference failure
    // returns, before any I/O.
    if (system_text.empty()) return "";

    std::vector<Message> messages;
    messages.push_back({"system", system_text});
    messages.push_back({"user", conversation});

    std::string result;
    try {
        result = generate_with_retry(inference, messages, hard_cap);
    } catch (const std::exception& e) {
        Diskerror::Logger::warn(std::format(lang::WARN_SUMMARY, e.what()));
        return "";
    }
    alarm_if_collapsed(source_chars, result.size());

    // Enforce the contract. If the model ignored the cap, prefer a
    // concatenation of the source turns (it's already shorter than the
    // bloated paraphrase and more useful for later retrieval).
    if (result.size() > hard_cap) {
        std::string fallback;
        for (const auto& [u, a] : turns) {
            if (!fallback.empty()) fallback += " | ";
            fallback += u;
            if (!a.empty()) fallback += " → " + a;
        }
        // PHASE9B step 3c: cut on a character boundary, never mid-sequence.
        return (fallback.size() <= hard_cap) ? fallback
                                             : utf8_safe_prefix(result, hard_cap);
    }
    return result;
}

// ---------------------------------------------------------------------------
// summarize_texts — same contract as summarize_transcript but for a flat list
// of pre-existing summary blobs (turn summaries → episode text at close).
// ---------------------------------------------------------------------------
std::string summarize_texts(
    InferenceClient& inference,
    const std::vector<std::string>& texts)
{
    if (texts.empty()) return "";

    std::string combined;
    std::size_t source_chars = 0;
    for (const auto& t : texts) {
        if (!combined.empty()) combined += "\n\n";
        combined += t;
        source_chars += t.size();
    }

    if (source_chars == 0) return "";

    // Same size contract as summarize_transcript (S26: one implementation),
    // but its OWN episode prompt (LR S64): the input is a span of N
    // summaries, not a conversation.
    const SummaryBudget budget = make_budget(source_chars);
    const std::size_t hard_cap = budget.hard_cap;

    const std::string system_text = build_episode_prompt();
    // X10 (M13): same rule as summarize_transcript. The built-in episode prompt
    // is always non-empty (P3 removed the override), so this guard is purely
    // defensive; it holds the same promise for both entry points.
    if (system_text.empty()) return "";

    std::vector<Message> messages;
    messages.push_back({"system", system_text});
    messages.push_back({"user", combined});

    std::string result;
    try {
        result = generate_with_retry(inference, messages, hard_cap);
    } catch (const std::exception& e) {
        Diskerror::Logger::warn(std::format(lang::WARN_SUMMARY, e.what()));
        return "";
    }
    alarm_if_collapsed(source_chars, result.size());

    if (result.size() > hard_cap)
        return utf8_safe_prefix(result, hard_cap);
    return result;
}

// ---------------------------------------------------------------------------
// summarize_member_texts — the episode-segment rules moved
// VERBATIM out of SummarizerService::handle_episode_close (one member copies
// that member's summary model with no model call; the LR S62 floor copies the
// joined text with no model call; otherwise summarize_texts + choose_summary,
// provenance the summarizer's model). handle_episode_close now calls this and
// is bit-for-bit unchanged; the episode-regeneration job and the
// `ragger backfill stranded` sweep call the same code, so an episode rebuilt
// later reads exactly like one written at close.
// ---------------------------------------------------------------------------
MemberSummary summarize_member_texts(
    InferenceClient& inference,
    const std::vector<std::string>& texts)
{
    if (texts.empty()) return {};

    // X23 revised: a ONE-member segment is summarized like any other. The old
    // rule copied the member verbatim to save a call, but a copy adds nothing
    // to a compacted context — the same text is already there as the turn
    // summary — and it left ~655 duplicate rows across two searched layers.
    // choose_summary below still keeps the source when the model returns
    // something longer, so an incompressible member degrades to the old
    // behaviour instead of growing.

    std::string joined;
    for (const auto& t : texts) {
        if (!joined.empty()) joined += "\n\n";
        joined += t;
    }
    if (count_words(joined) <= static_cast<size_t>(lang::SUMMARY_MIN_WORDS)) {
        return {joined, inference.memory_model};   // floor: no model call
    }

    std::string summary = summarize_texts(inference, texts);
    if (summary.empty()) return {};   // inference failed — caller retries
    // LR S62 (shorter-text rule): a multi-member copy records the
    // summarizer's model — there is no single original.
    return {choose_summary(joined, summary).text, inference.memory_model};
}

} // namespace ragger
