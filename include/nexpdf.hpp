#pragma once
// NexPDF for C++17: RAII and exceptions over the C ABI (nexpdf.h).
//
// Every C function is available: those that take a document as methods of nexdevit::nexpdf::Document, the
// rest as functions in namespace nexpdf. Options and results are the same JSON strings as in every
// NexPDF SDK; std::nullopt passes NULL for optional strings. Failures throw nexdevit::nexpdf::Error with the
// engine's message. A Document is movable, not copyable, and not thread-safe (use one document from
// one thread at a time; different documents may be used on different threads).
#include "nexpdf.h"

#include <cstdint>
#include <fstream>
#include <iterator>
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

}  // namespace detail

class Document {
public:
    /// Opens a PDF (or a JPEG/PNG/TIFF picture) from bytes; Word, Excel and PowerPoint files are
    /// converted. A password opens encrypted files.
    static Document open_bytes(const std::vector<uint8_t>& data, const std::optional<std::string>& password = std::nullopt) {
        ::nexpdf_clear_error();
        if (password) return adopt(::nexpdf_open_bytes_with_password(data.data(), data.size(), password->c_str()));
        if (data.size() >= 4 && data[0] == 'P' && data[1] == 'K' && data[2] == 3 && data[3] == 4)
            return adopt(::nexpdf_open_office(data.data(), data.size()));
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
