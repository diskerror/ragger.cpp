/**
 * TokenizerWrapper implementation using tokenizers-cpp
 */
#include "lang.h"
#include "tokenizer_wrapper.h"
#include <tokenizers_cpp.h>
#include "nlohmann_json.hpp"
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace ragger {

namespace {

// Retune a shipped tokenizer.json IN MEMORY before the tokenizer is built.
//
// Sentence-transformers ship `truncation.max_length` 128 and
// `padding.strategy.Fixed` 128, but the model itself is trained for
// `max_position_embeddings` (512 for MiniLM). At 128 every embedded text is
// clipped to roughly the first paragraph, which silently caps recall: the
// vector describes the opening of a summary, not the summary.
//
// Two reasons this is done here and not by editing the file:
//  - the model directory is downloaded, so a re-fetch silently reverts a
//    hand-edit and the corpus then embeds inconsistently with no error;
//  - the window belongs to how Ragger uses the model, not to the model.
//
// Padding becomes BatchLongest (a no-op at our batch size of 1, see
// embedder.cpp encode_onnx: shape is always {1, seq_len}). Padding only
// exists to square off a batch, and we never batch, so a Fixed window just
// pushes pad tokens through the network. Mean pooling masks them out either
// way, so this changes cost, never the vector: verified bit-identical
// (max|diff| 0.0) for texts that already fit.
//
// Conservative by design: if the model's config.json cannot be read or does
// not state a position count, the file's own settings are left alone.
std::string retune_tokenizer_json(const std::string& json_content,
                                  const std::filesystem::path& model_dir) {
    int window = 0;
    try {
        std::ifstream cfg(model_dir / "config.json");
        if (cfg.is_open()) {
            nlohmann::json c;
            cfg >> c;
            window = c.value("max_position_embeddings", 0);
        }
    } catch (const std::exception&) {
        return json_content;   // unreadable config: keep the shipped settings
    }
    if (window <= 0) return json_content;

    try {
        nlohmann::json t = nlohmann::json::parse(json_content);
        if (!t.contains("truncation") || !t["truncation"].is_object())
            t["truncation"] = nlohmann::json{{"strategy", "LongestFirst"}, {"stride", 0}};
        t["truncation"]["max_length"] = window;
        t["padding"]["strategy"] = "BatchLongest";
        return t.dump();
    } catch (const std::exception&) {
        return json_content;   // malformed JSON: let the tokenizer report it
    }
}

// Scrub malformed UTF-8 before it ever reaches the Rust tokenizers-cpp FFI
// boundary. HFTokenizer::Encode() panics inside Rust on invalid UTF-8
// (`Result::unwrap()` on a `Utf8Error`), and that panic is marked
// non-unwinding across the FFI boundary — it aborts the *entire process*,
// taking the daemon down with it (observed: turn text with stray/truncated
// multi-byte sequences, likely from an import or a client-side encoding
// slip). Validate byte-by-byte per the UTF-8 spec (reject overlong
// encodings, surrogate code points D800-DFFF, and codepoints > 10FFFF) and
// replace each invalid byte with U+FFFD (the standard "best guess"
// replacement character), resyncing one byte at a time. This guarantees the
// tokenizer only ever sees well-formed UTF-8, at the cost of losing the
// handful of bad bytes (as U+FFFD) rather than losing the whole process.
std::string sanitize_utf8(const std::string& s) {
    static constexpr char kReplacement[] = "\xEF\xBF\xBD";  // U+FFFD
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    const size_t n = s.size();
    auto is_cont = [](unsigned char c) { return (c & 0xC0) == 0x80; };

    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {  // ASCII fast path
            out += static_cast<char>(c);
            ++i;
            continue;
        }

        int len = 0;
        unsigned char lead_mask = 0;
        unsigned int cp_min = 0;
        if ((c & 0xE0) == 0xC0)      { len = 2; lead_mask = 0x1F; cp_min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { len = 3; lead_mask = 0x0F; cp_min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { len = 4; lead_mask = 0x07; cp_min = 0x10000; }
        else {
            // Stray continuation byte or an invalid lead byte (0xF8-0xFF).
            out += kReplacement;
            ++i;
            continue;
        }

        if (i + static_cast<size_t>(len) > n) {
            // Truncated multi-byte sequence at end of string.
            out += kReplacement;
            ++i;
            continue;
        }

        unsigned int cp = c & lead_mask;
        bool valid = true;
        for (int k = 1; k < len; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if (!is_cont(cc)) { valid = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (valid && (cp < cp_min || cp > 0x10FFFF ||
                     (cp >= 0xD800 && cp <= 0xDFFF))) {
            valid = false;  // overlong encoding, out of range, or surrogate
        }

        if (valid) {
            out.append(s, i, static_cast<size_t>(len));
            i += static_cast<size_t>(len);
        } else {
            out += kReplacement;
            ++i;  // resync one byte at a time
        }
    }
    return out;
}

}  // namespace

// PIMPL implementation
struct TokenizerWrapper::Impl {
    std::unique_ptr<tokenizers::Tokenizer> tokenizer;
    
    explicit Impl(const std::string& tokenizer_json_path) {
        // Read tokenizer.json into string
        std::ifstream file(tokenizer_json_path);
        if (!file.is_open()) {
            throw std::runtime_error(std::format(ragger::lang::ERR_TOKENIZER_OPEN, tokenizer_json_path));
        }
        
        std::stringstream buffer;
        buffer << file.rdbuf();
        std::string json_content = buffer.str();
        
        if (json_content.empty()) {
            throw std::runtime_error(std::format(ragger::lang::ERR_TOKENIZER_EMPTY, tokenizer_json_path));
        }
        
        // Use the model's full trained window, not the shipped 128.
        json_content = retune_tokenizer_json(
            json_content, std::filesystem::path(tokenizer_json_path).parent_path());

        // Create tokenizer from JSON blob
        tokenizer = tokenizers::Tokenizer::FromBlobJSON(json_content);
        if (!tokenizer) {
            throw std::runtime_error(ragger::lang::ERR_TOKENIZER_CREATE);
        }
    }
};

TokenizerWrapper::TokenizerWrapper(const std::string& tokenizer_json_path)
    : pImpl(std::make_unique<Impl>(tokenizer_json_path)) {
}

TokenizerWrapper::~TokenizerWrapper() = default;

std::vector<int32_t> TokenizerWrapper::encode(const std::string& text) const {
    if (!pImpl->tokenizer) {
        throw std::runtime_error(ragger::lang::ERR_TOKENIZER_NOT_INIT);
    }
    return pImpl->tokenizer->Encode(sanitize_utf8(text));
}

TokenizerWrapper::Encoded TokenizerWrapper::encode_with_mask(const std::string& text) const {
    Encoded result;
    result.input_ids = encode(text);
    
    // Attention mask: 1 for real tokens, 0 for [PAD]. retune_tokenizer_json
    // normally leaves nothing to pad (BatchLongest at batch size 1), but the
    // mask stays honest for the fallback paths where a Fixed window survives:
    // with a shipped Fixed 128, an all-ones mask would let mean pooling
    // average over ~115 pad positions and collapse every vector.
    int32_t pad_id = pImpl->tokenizer->TokenToId("[PAD]");
    if (pad_id < 0) pad_id = 0;
    result.attention_mask.resize(result.input_ids.size());
    for (size_t i = 0; i < result.input_ids.size(); ++i)
        result.attention_mask[i] = (result.input_ids[i] != pad_id) ? 1 : 0;
    
    return result;
}

} // namespace ragger
