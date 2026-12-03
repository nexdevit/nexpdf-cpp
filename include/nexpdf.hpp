#pragma once
// NexPDF for C++17: RAII and exceptions over the C ABI (nexpdf.h).
//
// Every C function is available: those that take a document as methods of nexdevit::nexpdf::Document, the
// rest as functions in namespace nexpdf. Options and results are the same JSON strings as in every
// NexPDF SDK; std::nullopt passes NULL for optional strings. Failures throw nexdevit::nexpdf::Error with the
// engine's message. A Document is movable, not copyable, and not thread-safe (use one document from
// one thread at a time; different documents may be used on different threads).
#include "nexpdf.h"

#include <cctype>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace nexdevit::nexpdf {

/// A failed NexPDF call. code() is the negative status of activate_license, or 0.
class Error : public std::runtime_error {
public:
    explicit Error(const std::string& message, int32_t code = 0) : std::runtime_error(message), code_(code) {}
    int32_t code() const noexcept { return code_; }

private:
    int32_t code_;
};

namespace detail {

inline std::optional<std::string> last_error() {
    char* p = ::nexpdf_last_error();
    if (!p) return std::nullopt;
    std::string s(p);
    ::nexpdf_free_string(p);
    return s;
}

[[noreturn]] inline void fail() { throw Error(last_error().value_or("NexPDF call failed")); }

inline const char* c_str(const std::optional<std::string>& s) { return s ? s->c_str() : nullptr; }

inline std::string take_string(char* p) {
    if (!p) fail();
    std::string s(p);
    ::nexpdf_free_string(p);
    return s;
}

inline std::vector<uint8_t> take_bytes(NexPdfBytes b) {
    if (!b.ptr || b.len == 0) {
        if (auto e = last_error()) throw Error(*e);
        return {};
    }
    std::vector<uint8_t> out(b.ptr, b.ptr + b.len);
    ::nexpdf_free_bytes(b);
    return out;
}

inline int32_t checked(int32_t v) {
    if (auto e = last_error()) throw Error(*e);
    return v;
}

inline void prepare(const NexPdfDocument* doc) {
    if (!doc) throw std::logic_error("nexdevit::nexpdf::Document is empty (moved from)");
    ::nexpdf_clear_error();
}

inline std::vector<uint8_t> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw Error("cannot open " + path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

inline void write_file(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!f) throw Error("cannot write " + path);
}

inline uint32_t le16(const std::vector<uint8_t>& d, size_t i) { return d[i] | static_cast<uint32_t>(d[i + 1]) << 8; }

inline bool ends_with(const std::string& s, const char* suffix) {
    std::string t(suffix);
    return s.size() >= t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0;
}

inline bool is_zip(const std::vector<uint8_t>& d) { return d.size() >= 4 && d[0] == 'P' && d[1] == 'K' && d[2] == 3 && d[3] == 4; }

/// Entry names from a ZIP's central directory; empty when it cannot be found.
inline std::vector<std::string> zip_names(const std::vector<uint8_t>& d) {
    std::vector<std::string> names;
    if (d.size() < 22) return names;
    size_t eocd = 0;
    bool found = false;
    for (size_t i = d.size() - 22 + 1; i-- > 0 && i + 22 + 0xFFFF >= d.size();) {
        if (d[i] == 'P' && d[i + 1] == 'K' && d[i + 2] == 5 && d[i + 3] == 6) { eocd = i; found = true; break; }
    }
    if (!found) return names;
    size_t count = le16(d, eocd + 10), p = le16(d, eocd + 16) | static_cast<size_t>(le16(d, eocd + 18)) << 16;
    for (; count > 0 && p + 46 <= d.size() && d[p] == 'P' && d[p + 1] == 'K' && d[p + 2] == 1 && d[p + 3] == 2; --count) {
        size_t n = le16(d, p + 28), x = le16(d, p + 30), c = le16(d, p + 32);
        if (p + 46 + n > d.size()) break;
        names.emplace_back(reinterpret_cast<const char*>(d.data() + p + 46), n);
        p += 46 + n + x + c;
    }
    return names;
}

/// EPUB, zipped FictionBook, XPS/OpenXPS, or a CBZ holding only pictures (for nexpdf_open_ebook),
/// as opposed to a Word / Excel / PowerPoint file.
inline bool is_ebook_zip(const std::vector<uint8_t>& d) {
    if (!is_zip(d) || d.size() < 30) return false;
    size_t n = le16(d, 26), x = le16(d, 28);
    static const std::string epub = "application/epub+zip";
    if (30 + n + x + epub.size() <= d.size() && std::string(reinterpret_cast<const char*>(d.data() + 30), n) == "mimetype" &&
        std::string(reinterpret_cast<const char*>(d.data() + 30 + n + x), epub.size()) == epub)
        return true;
    int pictures = 0, others = 0;
    for (std::string k : zip_names(d)) {
        for (auto& ch : k) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (k == "meta-inf/container.xml" || ends_with(k, ".fb2") || ends_with(k, ".fdseq") || ends_with(k, ".fpage") ||
            k.find(".fpage/") != std::string::npos)
            return true;
        if (ends_with(k, "/") || k.rfind("__macosx/", 0) == 0 || k == "comicinfo.xml" || ends_with(k, ".ds_store") || ends_with(k, "thumbs.db"))
            continue;
        if (ends_with(k, ".jpg") || ends_with(k, ".jpeg") || ends_with(k, ".png") || ends_with(k, ".tif") || ends_with(k, ".tiff"))
            ++pictures;
        else
            ++others;
    }
    return pictures > 0 && others == 0;
}

}  // namespace detail

class Document {
public:
    /// Opens a PDF (or a JPEG/PNG/TIFF picture) from bytes; Word, Excel and PowerPoint files, EPUB /
    /// FictionBook / XPS books and CBZ comics are converted. A password opens encrypted files.
    static Document open_bytes(const std::vector<uint8_t>& data, const std::optional<std::string>& password = std::nullopt) {
        ::nexpdf_clear_error();
        // Office files, books and comics are converted; they carry no PDF password.
        if (detail::is_ebook_zip(data)) return adopt(::nexpdf_open_ebook(data.data(), data.size()));
        if (detail::is_zip(data)) return adopt(::nexpdf_open_office(data.data(), data.size()));
        if (password) return adopt(::nexpdf_open_bytes_with_password(data.data(), data.size(), password->c_str()));
        return adopt(::nexpdf_open_bytes(data.data(), data.size()));
    }

    /// Reads and opens a file; see open_bytes.
    static Document open(const std::string& path, const std::optional<std::string>& password = std::nullopt) {
        return open_bytes(detail::read_file(path), password);
    }

    /// Takes ownership of a document returned by the C API (throws on NULL).
    static Document adopt(NexPdfDocument* p) {
        if (!p) detail::fail();
        return Document(p);
    }

    ~Document() { reset(); }
    Document(Document&& o) noexcept : doc_(std::exchange(o.doc_, nullptr)) {}
    Document& operator=(Document&& o) noexcept {
        if (this != &o) {
            reset();
            doc_ = std::exchange(o.doc_, nullptr);
        }
        return *this;
    }
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;

    /// The C handle, for calls not wrapped here. Still owned by this object.
    NexPdfDocument* handle() const noexcept { return doc_; }
    explicit operator bool() const noexcept { return doc_ != nullptr; }

    /// Writes the document; linearized writes a "Fast Web View" file.
    void save(const std::string& path, bool linearized = false) const {
        detail::write_file(path, linearized ? save_linearized() : save_bytes());
    }

    /// An independent copy (for undo snapshots or work on another thread).
    Document copy() const { return open_bytes(save_bytes()); }

    /// Frees the native document now.
    void reset() noexcept {
        if (doc_) ::nexpdf_free(std::exchange(doc_, nullptr));
    }

#include "nexpdf/generated_methods.inc"

private:
    explicit Document(NexPdfDocument* p) : doc_(p) {}
    NexPdfDocument* doc_;
};

/// The engine version.
inline std::string version() { return ::nexpdf_version(); }

/// Activates a license key or license.xml once per process: 2 (licensed) or 1 (trial); throws Error
/// with the negative code otherwise. Without a license the SDK is view-only and renders carry a
/// watermark. platform: android, ios, web, windows, macos, linux or server.
inline int32_t activate_license(const std::string& key_or_xml, const std::string& platform, const std::string& app_id) {
    ::nexpdf_clear_error();
    int32_t code = ::nexpdf_license_activate(key_or_xml.c_str(), platform.c_str(), app_id.c_str());
    if (code < 0) throw Error(detail::last_error().value_or("license error " + std::to_string(code)), code);
    return code;
}

#include "nexpdf/generated_functions.inc"

/// A time-stamp authority given by the application: receives the DER RFC 3161 TimeStampReq and
/// returns the DER TimeStampResp (or TimeStampToken), e.g. from an HTTP POST with Content-Type
/// application/timestamp-query to the authority of your choice.
using TsaCallback = std::function<std::vector<uint8_t>(const std::vector<uint8_t>& request)>;

namespace detail {

struct TsaState {
    std::mutex m;
    std::shared_ptr<TsaCallback> fn;
};

inline TsaState& tsa_state() {
    static TsaState s;
    return s;
}

/// The C callback: calls the registered std::function; the answer lives in a per-thread buffer
/// until the next call on that thread (NexPDF copies it when this returns).
inline int32_t tsa_trampoline(const uint8_t* request, size_t len, void*, const uint8_t** out_token, size_t* out_len) noexcept {
    std::shared_ptr<TsaCallback> fn;
    {
        std::lock_guard<std::mutex> g(tsa_state().m);
        fn = tsa_state().fn;
    }
    if (!fn || !out_token || !out_len) return 1;
    thread_local std::vector<uint8_t> answer;
    try {
        answer = (*fn)(std::vector<uint8_t>(request, request + len));
    } catch (...) {
        return 1;
    }
    if (answer.empty()) return 2;
    *out_token = answer.data();
    *out_len = answer.size();
    return 0;
}

}  // namespace detail

/// Registers a process-wide time-stamp authority (an empty function clears it). Used when no
/// "tsa_url" is given by add_document_timestamp(_bytes), and by sign_pkcs12 /
/// complete_external_signature with "level" B-T, B-LT or B-LTA; "tsa_url" always wins. The
/// callback may run on any thread calling NexPDF and must not call set_tsa_callback. If it throws,
/// the NexPDF call fails with "TSA callback failed (code 1)"; an empty answer gives code 2.
inline void set_tsa_callback(TsaCallback callback) {
    if (!callback) {
        ::nexpdf_set_tsa_callback(nullptr, nullptr);
        std::lock_guard<std::mutex> g(detail::tsa_state().m);
        detail::tsa_state().fn.reset();
        return;
    }
    auto fn = std::make_shared<TsaCallback>(std::move(callback));
    {
        std::lock_guard<std::mutex> g(detail::tsa_state().m);
        detail::tsa_state().fn = std::move(fn);
    }
    ::nexpdf_set_tsa_callback(&detail::tsa_trampoline, nullptr);
}

/// Unregisters the time-stamp authority callback (B-T and later then need "tsa_url" again).
inline void clear_tsa_callback() { set_tsa_callback(nullptr); }

/// Whether the active license unlocks module (annotations, forms, editor, security, redaction,
/// signatures, conversion, ocr, standards).
inline bool is_licensed(const std::string& module) {
    std::string s = license_status_json();
    auto i = s.find("\"modules\"");
    if (i == std::string::npos) return false;
    auto end = s.find(']', i);
    return s.substr(i, end - i).find("\"" + module + "\"") != std::string::npos;
}

}  // namespace nexdevit::nexpdf
