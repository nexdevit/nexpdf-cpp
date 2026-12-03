#pragma once
// NexPDF real-time collaboration client for C++17 (protocol in crates/nexpdf-annot/SYNC.md).
//
// Optional: include "nexpdf/sync.hpp" after (or instead of) "nexpdf.hpp"; the core header stays
// free of networking. Same behaviour as the web / Node / Swift / Android clients: remote changes
// are merged into the local document (last writer wins per property), local changes are pushed
// every Options::flush_interval (or on flush()), the connection reconnects with backoff (1 s up to
// 30 s, never after 401/402/403/404) and resumes from the last sequence. Transport::Auto uses the
// WebSocket (/api/sync/ws) and switches to Server-Sent Events + POST when the socket never reaches
// "hello".
//
//   nexdevit::nexpdf::Sync::Options o;
//   o.url = "http://host:8080/s/abc"; o.token = "nxt_..."; o.name = "Ana";
//   nexdevit::nexpdf::Sync sync(doc, o);         // doc must outlive sync
//   sync.connect();                              // waits up to 15 s for "hello"
//   { std::lock_guard<std::mutex> g(sync.lock()); doc.add_annotation(...); }
//   sync.flush();
//
// Networking: a built-in HTTP/1.1 + SSE + RFC 6455 client over POSIX sockets for http:// and ws://
// (macOS, Linux, BSD). https:// / wss:// need TLS: define NEXPDF_SYNC_OPENSSL and link OpenSSL
// (CMake option NEXPDF_SYNC_OPENSSL) for the built-in OpenSSL connector, or give
// Options::connector a factory of net::Connection over your own TLS library (or platform sockets,
// e.g. on Windows). Threads: one for the stream, one for periodic pushes; callbacks run on them.
// Every engine call holds lock(); hold it too while editing the document yourself.
#include "../nexpdf.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <type_traits>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <cerrno>

#ifdef NEXPDF_SYNC_OPENSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace nexdevit::nexpdf {

// ── JSON (order-preserving, numbers kept as written) ──────────────────────────────────────────

namespace json {

/// A JSON value. Objects keep their key order; numbers keep their source text, so large
/// integers round-trip exactly.
struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    std::string text;  // string value, or the number as written
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> members;

    Value() = default;
    Value(bool b) : type(Type::Bool), boolean(b) {}
    Value(const char* s) : type(Type::String), text(s) {}
    Value(std::string s) : type(Type::String), text(std::move(s)) {}
    template <class T, typename std::enable_if<std::is_integral<T>::value && !std::is_same<T, bool>::value, int>::type = 0>
    Value(T v) : type(Type::Number), text(std::to_string(v)) {}
    Value(double v) : type(Type::Number) {
        if (v > -1e15 && v < 1e15 && v == static_cast<double>(static_cast<int64_t>(v))) {
            text = std::to_string(static_cast<int64_t>(v));
        } else {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%.17g", v);
            text = buf;
        }
    }
    static Value array() { Value v; v.type = Type::Array; return v; }
    static Value object() { Value v; v.type = Type::Object; return v; }

    bool is_null() const { return type == Type::Null; }
    bool is_object() const { return type == Type::Object; }
    bool is_array() const { return type == Type::Array; }
    bool is_number() const { return type == Type::Number; }
    bool is_string() const { return type == Type::String; }
    bool is_true() const { return type == Type::Bool && boolean; }

    /// The member key, or nullptr (also when this is not an object).
    const Value* get(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        for (auto& m : members)
            if (m.first == key) return &m.second;
        return nullptr;
    }
    /// Sets (replacing) or appends a member; turns a null into an object.
    Value& set(const std::string& key, Value v) {
        if (type == Type::Null) type = Type::Object;
        for (auto& m : members)
            if (m.first == key) return m.second = std::move(v);
        members.emplace_back(key, std::move(v));
        return members.back().second;
    }
    Value& push(Value v) {
        if (type == Type::Null) type = Type::Array;
        items.push_back(std::move(v));
        return items.back();
    }
    int64_t as_int(int64_t def = 0) const {
        if (type != Type::Number) return def;
        if (text.find_first_of(".eE") != std::string::npos) return static_cast<int64_t>(std::strtod(text.c_str(), nullptr));
        return std::strtoll(text.c_str(), nullptr, 10);
    }
    uint64_t as_uint(uint64_t def = 0) const {
        if (type != Type::Number || text.empty() || text[0] == '-') return def;
        if (text.find_first_of(".eE") != std::string::npos) return static_cast<uint64_t>(std::strtod(text.c_str(), nullptr));
        return std::strtoull(text.c_str(), nullptr, 10);
    }
    double as_double(double def = 0) const { return type == Type::Number ? std::strtod(text.c_str(), nullptr) : def; }
    std::string as_string(const std::string& def = "") const { return type == Type::String ? text : def; }
    /// Member key as text / integer / array (empty when missing).
    std::string str(const std::string& key, const std::string& def = "") const {
        auto v = get(key);
        return v ? v->as_string(def) : def;
    }
    int64_t num(const std::string& key, int64_t def = 0) const {
        auto v = get(key);
        return v ? v->as_int(def) : def;
    }
    const std::vector<Value>& arr(const std::string& key) const {
        static const std::vector<Value> none;
        auto v = get(key);
        return v && v->is_array() ? v->items : none;
    }
};

namespace detail {

struct Parser {
    const std::string& s;
    size_t i = 0;
    int depth = 0;

    [[noreturn]] void fail(const char* what) const { throw Error(std::string("JSON: ") + what + " at " + std::to_string(i)); }
    void ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }
    bool lit(const char* w) {
        size_t n = std::strlen(w);
        if (s.compare(i, n, w) != 0) return false;
        i += n;
        return true;
    }
    static void utf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    uint32_t hex4() {
        if (i + 4 > s.size()) fail("bad \\u escape");
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else fail("bad \\u escape");
        }
        return v;
    }
    std::string string() {
        if (s[i] != '"') fail("expected string");
        ++i;
        std::string out;
        for (;;) {
            if (i >= s.size()) fail("unterminated string");
            char c = s[i++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i >= s.size()) fail("bad escape");
            char e = s[i++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t cp = hex4();
                    if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        i += 2;
                        uint32_t lo = hex4();
                        if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else { utf8(out, cp); cp = lo; }
                    }
                    utf8(out, cp);
                    break;
                }
                default: fail("bad escape");
            }
        }
    }
    Value value() {
        ws();
        if (i >= s.size()) fail("unexpected end");
        if (++depth > 512) fail("nested too deeply");
        Value v;
        char c = s[i];
        if (c == '{') {
            v.type = Value::Type::Object;
            ++i;
            ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
            } else {
                for (;;) {
                    ws();
                    if (i >= s.size()) fail("unexpected end");
                    std::string k = string();
                    ws();
                    if (i >= s.size() || s[i] != ':') fail("expected ':'");
                    ++i;
                    v.members.emplace_back(std::move(k), value());
                    ws();
                    if (i < s.size() && s[i] == ',') { ++i; continue; }
                    if (i < s.size() && s[i] == '}') { ++i; break; }
                    fail("expected ',' or '}'");
                }
            }
        } else if (c == '[') {
            v.type = Value::Type::Array;
            ++i;
            ws();
            if (i < s.size() && s[i] == ']') {
                ++i;
            } else {
                for (;;) {
                    v.items.push_back(value());
                    ws();
                    if (i < s.size() && s[i] == ',') { ++i; continue; }
                    if (i < s.size() && s[i] == ']') { ++i; break; }
                    fail("expected ',' or ']'");
                }
            }
        } else if (c == '"') {
            v.type = Value::Type::String;
            v.text = string();
        } else if (lit("true")) {
            v = Value(true);
        } else if (lit("false")) {
            v = Value(false);
        } else if (lit("null")) {
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            size_t start = i;
            if (s[i] == '-') ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) fail("bad number");
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
            if (i < s.size() && s[i] == '.') {
                ++i;
                if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) fail("bad number");
                while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
            }
            if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
                ++i;
                if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
                if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) fail("bad number");
                while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
            }
            v.type = Value::Type::Number;
            v.text = s.substr(start, i - start);
        } else {
            fail("unexpected character");
        }
        --depth;
        return v;
    }
};

inline void write_string(std::string& out, const std::string& s) {
    out += '"';
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
}

inline void write(std::string& out, const Value& v) {
    switch (v.type) {
        case Value::Type::Null: out += "null"; break;
        case Value::Type::Bool: out += v.boolean ? "true" : "false"; break;
        case Value::Type::Number: out += v.text; break;
        case Value::Type::String: write_string(out, v.text); break;
        case Value::Type::Array:
            out += '[';
            for (size_t k = 0; k < v.items.size(); ++k) {
                if (k) out += ',';
                write(out, v.items[k]);
            }
            out += ']';
            break;
        case Value::Type::Object:
            out += '{';
            for (size_t k = 0; k < v.members.size(); ++k) {
                if (k) out += ',';
                write_string(out, v.members[k].first);
                out += ':';
                write(out, v.members[k].second);
            }
            out += '}';
            break;
    }
}

}  // namespace detail

/// Parses JSON text (throws Error on malformed input or trailing data).
inline Value parse(const std::string& text) {
    detail::Parser p{text};
    Value v = p.value();
    p.ws();
    if (p.i != text.size()) p.fail("trailing data");
    return v;
}

/// Compact JSON text.
inline std::string write(const Value& v) {
    std::string out;
    detail::write(out, v);
    return out;
}

}  // namespace json

// ── networking ────────────────────────────────────────────────────────────────────────────────

namespace net {

/// A byte stream to a server (TCP, or TLS over TCP). Implement it to bring your own TLS.
class Connection {
public:
    virtual ~Connection() = default;
    /// Reads up to n bytes; 0 at the end of the stream. Throws Error on failure or read timeout.
    virtual size_t read(uint8_t* buf, size_t n) = 0;
    /// Writes all n bytes or throws Error.
    virtual void write(const uint8_t* data, size_t n) = 0;
    /// Called from another thread to make a blocked read() return or throw (close()).
    virtual void shutdown() noexcept = 0;
};

/// Where to connect: tls is true for https:// and wss://.
struct Endpoint {
    bool tls = false;
    std::string host;
    uint16_t port = 80;
    int connect_timeout_ms = 15000;
    int read_timeout_ms = 60000;
    /// How long a write may be blocked by a full send buffer (a peer that stopped reading); 0 = no limit.
    int write_timeout_ms = 120000;
};

/// Opens a connection (throws Error on failure). The default handles plain TCP, and TLS when
/// built with NEXPDF_SYNC_OPENSSL.
using Connector = std::function<std::unique_ptr<Connection>(const Endpoint&)>;

/// An http(s):// or ws(s):// URL.
struct Url {
    std::string scheme, host;
    uint16_t port = 80;
    std::string target = "/";  // path and query
    bool tls = false;
    bool default_port = true;

    static Url parse(const std::string& url) {
        Url u;
        auto sep = url.find("://");
        if (sep == std::string::npos) throw Error("bad URL: " + url);
        u.scheme = url.substr(0, sep);
        for (auto& c : u.scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (u.scheme == "https" || u.scheme == "wss") u.tls = true;
        else if (u.scheme != "http" && u.scheme != "ws") throw Error("unsupported URL scheme: " + u.scheme);
        size_t start = sep + 3, slash = url.find_first_of("/?#", start);
        std::string auth = url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (auto at = auth.rfind('@'); at != std::string::npos) auth = auth.substr(at + 1);
        std::string port;
        if (!auth.empty() && auth[0] == '[') {
            auto close = auth.find(']');
            if (close == std::string::npos) throw Error("bad URL: " + url);
            u.host = auth.substr(1, close - 1);
            if (close + 1 < auth.size() && auth[close + 1] == ':') port = auth.substr(close + 2);
        } else if (auto colon = auth.rfind(':'); colon != std::string::npos) {
            u.host = auth.substr(0, colon);
            port = auth.substr(colon + 1);
        } else {
            u.host = auth;
        }
        if (u.host.empty()) throw Error("bad URL: " + url);
        u.port = u.tls ? 443 : 80;
        if (!port.empty()) {
            long p = std::strtol(port.c_str(), nullptr, 10);
            if (p <= 0 || p > 65535) throw Error("bad URL port: " + url);
            u.default_port = static_cast<uint16_t>(p) == u.port;
            u.port = static_cast<uint16_t>(p);
        }
        if (slash != std::string::npos) {
            u.target = url.substr(slash);
            if (auto hash = u.target.find('#'); hash != std::string::npos) u.target.resize(hash);
            if (u.target.empty() || u.target[0] != '/') u.target = "/" + u.target;
        }
        return u;
    }
    std::string host_header() const {
        std::string h = host.find(':') != std::string::npos ? "[" + host + "]" : host;
        return default_port ? h : h + ":" + std::to_string(port);
    }
};

/// Plain TCP over POSIX sockets.
class TcpConnection : public Connection {
public:
    explicit TcpConnection(int fd) : fd_(fd) {}
    ~TcpConnection() override {
        if (fd_ >= 0) ::close(fd_);
    }
    TcpConnection(const TcpConnection&) = delete;
    TcpConnection& operator=(const TcpConnection&) = delete;

    static std::unique_ptr<TcpConnection> open(const Endpoint& ep) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        std::string port = std::to_string(ep.port);
        int rc = ::getaddrinfo(ep.host.c_str(), port.c_str(), &hints, &res);
        if (rc != 0) throw Error("cannot resolve " + ep.host + ": " + ::gai_strerror(rc));
        std::string last = "no address";
        for (addrinfo* a = res; a; a = a->ai_next) {
            int fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (fd < 0) { last = std::strerror(errno); continue; }
            if (connect_with_timeout(fd, a->ai_addr, a->ai_addrlen, ep.connect_timeout_ms, last)) {
                ::freeaddrinfo(res);
                int one = 1;
                ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
                ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
                if (ep.read_timeout_ms > 0) {
                    timeval tv{};
                    tv.tv_sec = ep.read_timeout_ms / 1000;
                    tv.tv_usec = (ep.read_timeout_ms % 1000) * 1000;
                    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
                }
                if (ep.write_timeout_ms > 0) {
                    timeval tv{};
                    tv.tv_sec = ep.write_timeout_ms / 1000;
                    tv.tv_usec = (ep.write_timeout_ms % 1000) * 1000;
                    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
                }
                return std::make_unique<TcpConnection>(fd);
            }
            ::close(fd);
        }
        ::freeaddrinfo(res);
        throw Error("cannot connect to " + ep.host + ":" + port + ": " + last);
    }

    size_t read(uint8_t* buf, size_t n) override {
        for (;;) {
            ssize_t r = ::recv(fd_, buf, n, 0);
            if (r >= 0) return static_cast<size_t>(r);
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) throw Error("read timed out");
            throw Error(std::string("read failed: ") + std::strerror(errno));
        }
    }

    void write(const uint8_t* data, size_t n) override {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        while (n > 0) {
            ssize_t w = ::send(fd_, data, n, flags);
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) throw Error("write timed out");
                throw Error(std::string("write failed: ") + std::strerror(errno));
            }
            data += w;
            n -= static_cast<size_t>(w);
        }
    }

    void shutdown() noexcept override { ::shutdown(fd_, SHUT_RDWR); }
    int fd() const noexcept { return fd_; }

private:
    static bool connect_with_timeout(int fd, const sockaddr* addr, socklen_t len, int timeout_ms, std::string& err) {
        int flags = ::fcntl(fd, F_GETFL, 0);
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = ::connect(fd, addr, len);
        if (rc != 0 && errno != EINPROGRESS) {
            err = std::strerror(errno);
            return false;
        }
        if (rc != 0) {
            pollfd p{fd, POLLOUT, 0};
            int pr;
            do pr = ::poll(&p, 1, timeout_ms > 0 ? timeout_ms : -1);
            while (pr < 0 && errno == EINTR);
            if (pr == 0) { err = "connect timed out"; return false; }
            int so = 0;
            socklen_t sl = sizeof so;
            ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &sl);
            if (pr < 0 || so != 0) { err = std::strerror(pr < 0 ? errno : so); return false; }
        }
        ::fcntl(fd, F_SETFL, flags);
        return true;
    }

    int fd_;
};

#ifdef NEXPDF_SYNC_OPENSSL
/// TLS over TcpConnection with OpenSSL: system trust store (or ca_file), SNI, host name check.
///
/// An SSL object must not be used by two threads at once (OpenSSL's threading rules), yet the stream
/// thread reads while other threads write. Every SSL call therefore runs under one mutex, and the
/// socket is non-blocking after the handshake: a call that cannot go on (SSL_ERROR_WANT_READ /
/// WANT_WRITE) lets go of the mutex and waits in poll() for the socket, so a read waiting for data
/// never holds up a write.
class OpenSslConnection : public Connection {
public:
    static std::unique_ptr<Connection> open(const Endpoint& ep, const std::string& ca_file = "") {
        auto tcp = TcpConnection::open(ep);
        std::unique_ptr<OpenSslConnection> c(new OpenSslConnection(std::move(tcp)));
        c->read_timeout_ms_ = ep.read_timeout_ms;
        c->write_timeout_ms_ = ep.write_timeout_ms;
        c->ctx_ = ::SSL_CTX_new(::TLS_client_method());
        if (!c->ctx_) throw Error("TLS: SSL_CTX_new failed");
        ::SSL_CTX_set_min_proto_version(c->ctx_, TLS1_2_VERSION);
        ::SSL_CTX_set_verify(c->ctx_, SSL_VERIFY_PEER, nullptr);
        ::SSL_CTX_set_mode(c->ctx_, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        if (ca_file.empty() ? ::SSL_CTX_set_default_verify_paths(c->ctx_) != 1
                            : ::SSL_CTX_load_verify_locations(c->ctx_, ca_file.c_str(), nullptr) != 1)
            throw Error("TLS: cannot load the trust store");
        c->ssl_ = ::SSL_new(c->ctx_);
        ::SSL_set_fd(c->ssl_, c->tcp_->fd());
        X509_VERIFY_PARAM* param = ::SSL_get0_param(c->ssl_);
        unsigned char ip[16];
        bool literal = ::inet_pton(AF_INET, ep.host.c_str(), ip) == 1 || ::inet_pton(AF_INET6, ep.host.c_str(), ip) == 1;
        if (literal) {
            ::X509_VERIFY_PARAM_set1_ip_asc(param, ep.host.c_str());
        } else {
            ::SSL_set_tlsext_host_name(c->ssl_, ep.host.c_str());  // SNI
            ::X509_VERIFY_PARAM_set1_host(param, ep.host.c_str(), 0);
        }
        // The handshake runs on this thread alone, on the blocking socket (SO_RCVTIMEO / SO_SNDTIMEO apply).
        if (::SSL_connect(c->ssl_) != 1) {
            char buf[256];
            ::ERR_error_string_n(::ERR_get_error(), buf, sizeof buf);
            throw Error("TLS handshake with " + ep.host + " failed: " + buf);
        }
        int flags = ::fcntl(c->tcp_->fd(), F_GETFL, 0);
        ::fcntl(c->tcp_->fd(), F_SETFL, flags | O_NONBLOCK);
        return c;
    }
    ~OpenSslConnection() override {
        if (ssl_) ::SSL_free(ssl_);
        if (ctx_) ::SSL_CTX_free(ctx_);
    }

    size_t read(uint8_t* buf, size_t n) override {
        const auto deadline = deadline_from(read_timeout_ms_);
        for (;;) {
            int r, e;
            {
                std::lock_guard<std::mutex> g(ssl_m_);
                ::ERR_clear_error();
                r = ::SSL_read(ssl_, buf, static_cast<int>(std::min<size_t>(n, 1 << 30)));
                e = r > 0 ? SSL_ERROR_NONE : ::SSL_get_error(ssl_, r);
            }
            if (r > 0) return static_cast<size_t>(r);
            switch (e) {
                case SSL_ERROR_ZERO_RETURN: return 0;  // close_notify
                case SSL_ERROR_WANT_READ: wait_fd(POLLIN, deadline, "read"); break;
                case SSL_ERROR_WANT_WRITE: wait_fd(POLLOUT, deadline, "read"); break;
                case SSL_ERROR_SYSCALL:
                    if (r == 0) return 0;  // the peer closed without close_notify
                    throw Error(std::string("TLS read failed: ") + std::strerror(errno));
                default:
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
                    // OpenSSL 3 reports a peer that closed without close_notify as an SSL error: it is the end of the stream.
                    if (e == SSL_ERROR_SSL && ERR_GET_REASON(::ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING) return 0;
#endif
                    throw Error("TLS read failed: " + openssl_error());
            }
        }
    }

    void write(const uint8_t* data, size_t n) override {
        const auto deadline = deadline_from(write_timeout_ms_);
        while (n > 0) {
            int w, e;
            {
                std::lock_guard<std::mutex> g(ssl_m_);
                ::ERR_clear_error();
                w = ::SSL_write(ssl_, data, static_cast<int>(std::min<size_t>(n, 1 << 30)));
                e = w > 0 ? SSL_ERROR_NONE : ::SSL_get_error(ssl_, w);
            }
            if (w > 0) {
                data += w;
                n -= static_cast<size_t>(w);
                continue;
            }
            switch (e) {
                case SSL_ERROR_WANT_WRITE: wait_fd(POLLOUT, deadline, "write"); break;
                case SSL_ERROR_WANT_READ: wait_fd(POLLIN, deadline, "write"); break;
                case SSL_ERROR_SYSCALL: throw Error(std::string("TLS write failed: ") + std::strerror(errno));
                default: throw Error("TLS write failed: " + openssl_error());
            }
        }
    }

    // Only the socket is touched, never the SSL object: safe from any thread.
    void shutdown() noexcept override { tcp_->shutdown(); }

private:
    using Clock = std::chrono::steady_clock;

    static Clock::time_point deadline_from(int ms) {
        return ms > 0 ? Clock::now() + std::chrono::milliseconds(ms) : Clock::time_point::max();
    }

    static std::string openssl_error() {
        char buf[256];
        unsigned long code = ::ERR_get_error();
        if (code == 0) return "unknown error";
        ::ERR_error_string_n(code, buf, sizeof buf);
        return buf;
    }

    /// Waits (without the SSL mutex) until the socket is readable / writable, or the deadline passes.
    void wait_fd(short events, Clock::time_point deadline, const char* what) {
        for (;;) {
            int timeout = -1;
            if (deadline != Clock::time_point::max()) {
                auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
                if (left <= 0) throw Error(std::string(what) + " timed out");
                timeout = static_cast<int>(std::min<long long>(left, 1 << 30));
            }
            pollfd p{tcp_->fd(), events, 0};
            int pr = ::poll(&p, 1, timeout);
            if (pr < 0 && errno == EINTR) continue;
            if (pr < 0) throw Error(std::string("poll failed: ") + std::strerror(errno));
            if (pr == 0) throw Error(std::string(what) + " timed out");
            return;  // readable, writable, or hung up / error: the next SSL call says which
        }
    }

    explicit OpenSslConnection(std::unique_ptr<TcpConnection> tcp) : tcp_(std::move(tcp)) {}
    std::unique_ptr<TcpConnection> tcp_;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    std::mutex ssl_m_;  // every use of ssl_ after the handshake
    int read_timeout_ms_ = 0;
    int write_timeout_ms_ = 0;
};
#endif

/// The built-in connector: TCP, and TLS with NEXPDF_SYNC_OPENSSL.
inline std::unique_ptr<Connection> default_connect(const Endpoint& ep) {
    if (ep.tls) {
#ifdef NEXPDF_SYNC_OPENSSL
        return OpenSslConnection::open(ep);
#else
        throw Error("https:// and wss:// need TLS: build with NEXPDF_SYNC_OPENSSL or set Options::connector");
#endif
    }
    return TcpConnection::open(ep);
}

/// Buffered reading over a Connection.
class Reader {
public:
    explicit Reader(Connection& c) : c_(c), buf_(16384) {}
    /// Next byte, or -1 at the end of the stream.
    int byte() {
        if (pos_ == end_ && !fill()) return -1;
        return buf_[pos_++];
    }
    /// Up to n bytes (0 at the end).
    size_t some(uint8_t* out, size_t n) {
        if (pos_ == end_) {
            if (n >= buf_.size()) return c_.read(out, n);
            if (!fill()) return 0;
        }
        size_t k = std::min(n, end_ - pos_);
        std::memcpy(out, buf_.data() + pos_, k);
        pos_ += k;
        return k;
    }
    void exact(uint8_t* out, size_t n) {
        while (n > 0) {
            size_t k = some(out, n);
            if (k == 0) throw Error("connection closed");
            out += k;
            n -= k;
        }
    }
    /// A line without its CR LF; throws at the end of the stream.
    std::string line(size_t max = 65536) {
        std::string s;
        for (;;) {
            int c = byte();
            if (c < 0) throw Error("connection closed");
            if (c == '\n') break;
            if (s.size() > max) throw Error("line too long");
            s += static_cast<char>(c);
        }
        if (!s.empty() && s.back() == '\r') s.pop_back();
        return s;
    }

private:
    bool fill() {
        pos_ = 0;
        end_ = c_.read(buf_.data(), buf_.size());
        return end_ > 0;
    }
    Connection& c_;
    std::vector<uint8_t> buf_;
    size_t pos_ = 0, end_ = 0;
};

using Headers = std::vector<std::pair<std::string, std::string>>;

inline std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

/// Status line and headers of a response (header names in lower case).
struct ResponseHead {
    int status = 0;
    Headers headers;
    std::optional<std::string> header(const std::string& name) const {
        std::string n = lower(name);
        for (auto& h : headers)
            if (h.first == n) return h.second;
        return std::nullopt;
    }
};

inline ResponseHead read_head(Reader& r) {
    ResponseHead h;
    std::string status = r.line();
    auto sp = status.find(' ');
    if (status.compare(0, 5, "HTTP/") != 0 || sp == std::string::npos) throw Error("bad HTTP response: " + status);
    h.status = std::atoi(status.c_str() + sp + 1);
    for (std::string line; !(line = r.line()).empty();) {
        auto c = line.find(':');
        if (c == std::string::npos) continue;
        h.headers.emplace_back(lower(trim(line.substr(0, c))), trim(line.substr(c + 1)));
    }
    return h;
}

/// A response body: Content-Length, chunked, or up to the end of the connection.
class BodyReader {
public:
    BodyReader(Reader& r, const ResponseHead& h, bool head_only = false) : r_(r) {
        auto te = h.header("transfer-encoding");
        auto cl = h.header("content-length");
        if (head_only || h.status == 204 || h.status == 304 || (h.status >= 100 && h.status < 200)) {
            mode_ = Mode::Length;
            left_ = 0;
        } else if (te && lower(*te).find("chunked") != std::string::npos) {
            mode_ = Mode::Chunked;
        } else if (cl) {
            mode_ = Mode::Length;
            left_ = std::strtoull(cl->c_str(), nullptr, 10);
        }
    }
    /// Up to n bytes of the body; 0 at its end.
    size_t read(uint8_t* out, size_t n) {
        if (done_) return 0;
        if (mode_ == Mode::Close) {
            size_t k = r_.some(out, n);
            if (k == 0) done_ = true;
            return k;
        }
        if (mode_ == Mode::Chunked && left_ == 0) {
            if (started_) r_.line();  // CR LF after the previous chunk
            started_ = true;
            std::string size = r_.line();
            left_ = std::strtoull(size.c_str(), nullptr, 16);
            if (left_ == 0) {
                while (!r_.line().empty()) {}  // trailers
                done_ = true;
                return 0;
            }
        }
        if (left_ == 0) {
            done_ = true;
            return 0;
        }
        size_t k = r_.some(out, static_cast<size_t>(std::min<uint64_t>(n, left_)));
        if (k == 0) throw Error("connection closed in the body");
        left_ -= k;
        return k;
    }
    std::string read_all(size_t max = 512u << 20) {
        std::string s;
        uint8_t buf[16384];
        for (size_t k; (k = read(buf, sizeof buf)) > 0;) {
            s.append(reinterpret_cast<char*>(buf), k);
            if (s.size() > max) throw Error("response too large");
        }
        return s;
    }

private:
    enum class Mode { Length, Chunked, Close };
    Reader& r_;
    Mode mode_ = Mode::Close;
    uint64_t left_ = 0;
    bool started_ = false, done_ = false;
};

struct Response {
    int status = 0;
    Headers headers;
    std::string body;
    std::optional<std::string> header(const std::string& name) const {
        std::string n = lower(name);
        for (auto& h : headers)
            if (h.first == n) return h.second;
        return std::nullopt;
    }
};

inline std::string request_text(const std::string& method, const Url& u, const Headers& headers, const std::string* body, bool keep_alive) {
    std::string req = method + " " + u.target + " HTTP/1.1\r\nHost: " + u.host_header() + "\r\n";
    bool has_ua = false;
    for (auto& h : headers) {
        if (lower(h.first) == "user-agent") has_ua = true;
        req += h.first + ": " + h.second + "\r\n";
    }
    if (!has_ua) req += "User-Agent: nexpdf-cpp-sync\r\n";
    if (!keep_alive) req += "Connection: close\r\n";
    if (body) req += "Content-Length: " + std::to_string(body->size()) + "\r\n";
    req += "\r\n";
    if (body) req += *body;
    return req;
}

/// An open response whose body is read incrementally (Server-Sent Events).
struct Stream {
    std::unique_ptr<Connection> conn;
    std::unique_ptr<Reader> reader;
    ResponseHead head;
    std::unique_ptr<BodyReader> body;
};

/// Sends a request and reads the response head; the body stays to be read from Stream::body.
inline Stream open_stream(const Connector& connector, const std::string& method, const std::string& url, const Headers& headers,
                          const std::string* body = nullptr, int connect_timeout_ms = 15000, int read_timeout_ms = 60000) {
    Url u = Url::parse(url);
    Endpoint ep{u.tls, u.host, u.port, connect_timeout_ms, read_timeout_ms};
    Stream s;
    s.conn = connector ? connector(ep) : default_connect(ep);
    if (!s.conn) throw Error("connector returned no connection for " + u.host);
    std::string req = request_text(method, u, headers, body, false);
    s.conn->write(reinterpret_cast<const uint8_t*>(req.data()), req.size());
    s.reader = std::make_unique<Reader>(*s.conn);
    s.head = read_head(*s.reader);
    while (s.head.status == 100) s.head = read_head(*s.reader);
    s.body = std::make_unique<BodyReader>(*s.reader, s.head, method == "HEAD");
    return s;
}

/// One HTTP/1.1 request (Connection: close) with the whole response body.
inline Response request(const std::string& method, const std::string& url, const Headers& headers = {}, const std::string* body = nullptr,
                        const Connector& connector = {}, int connect_timeout_ms = 15000, int read_timeout_ms = 60000) {
    Stream s = open_stream(connector, method, url, headers, body, connect_timeout_ms, read_timeout_ms);
    Response r;
    r.status = s.head.status;
    r.headers = s.head.headers;
    r.body = s.body->read_all();
    return r;
}

/// POSTs body with a content type, e.g. an RFC 3161 request to a TSA.
inline Response post(const std::string& url, const std::string& content_type, const std::string& body, const Headers& extra = {},
                     const Connector& connector = {}) {
    Headers h = extra;
    h.emplace_back("Content-Type", content_type);
    return request("POST", url, h, &body, connector);
}

// ── SHA-1, base64 (WebSocket handshake) ──

inline std::array<uint8_t, 20> sha1(const std::string& msg) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::string m = msg;
    uint64_t bits = static_cast<uint64_t>(msg.size()) * 8;
    m += static_cast<char>(0x80);
    while (m.size() % 64 != 56) m += '\0';
    for (int k = 7; k >= 0; --k) m += static_cast<char>((bits >> (8 * k)) & 0xFF);
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[80];
        for (int t = 0; t < 16; ++t)
            w[t] = static_cast<uint32_t>(static_cast<uint8_t>(m[off + 4 * t])) << 24 | static_cast<uint32_t>(static_cast<uint8_t>(m[off + 4 * t + 1])) << 16 |
                   static_cast<uint32_t>(static_cast<uint8_t>(m[off + 4 * t + 2])) << 8 | static_cast<uint8_t>(m[off + 4 * t + 3]);
        for (int t = 16; t < 80; ++t) w[t] = rol(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int t = 0; t < 80; ++t) {
            uint32_t f, k;
            if (t < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (t < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (t < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t tmp = rol(a, 5) + f + e + k + w[t];
            e = d; d = c; c = rol(b, 30); b = a; a = tmp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::array<uint8_t, 20> out{};
    for (int k = 0; k < 20; ++k) out[k] = static_cast<uint8_t>(h[k / 4] >> (24 - 8 * (k % 4)));
    return out;
}

inline std::string base64(const uint8_t* data, size_t len) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t n = static_cast<uint32_t>(data[i]) << 16;
        size_t k = std::min<size_t>(3, len - i);
        if (k > 1) n |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (k > 2) n |= data[i + 2];
        for (size_t j = 0; j < 4; ++j) out += j <= k ? t[(n >> (18 - 6 * j)) & 63] : '=';
    }
    return out;
}

/// Sec-WebSocket-Accept for a Sec-WebSocket-Key (RFC 6455 section 4.2.2).
inline std::string websocket_accept(const std::string& key) {
    auto d = sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    return base64(d.data(), d.size());
}

/// The server answered the WebSocket handshake with another HTTP status (401, 404, ...).
class HttpStatusError : public Error {
public:
    HttpStatusError(const std::string& what, int status) : Error(what + ": HTTP " + std::to_string(status), status) {}
    int status() const noexcept { return code(); }
};

/// A minimal RFC 6455 client: text messages, pings answered, fragments joined, masked sends.
class WebSocket {
public:
    static constexpr size_t max_message = 64u << 20;

    /// Connects to url (ws:// or wss://, http(s):// accepted) and performs the opening handshake
    /// offering the subprotocols. Throws HttpStatusError when the server does not switch.
    static std::unique_ptr<WebSocket> open(const std::string& url, const Headers& headers, const std::vector<std::string>& protocols,
                                           const Connector& connector = {}, int connect_timeout_ms = 15000, int read_timeout_ms = 90000) {
        Url u = Url::parse(url);
        Endpoint ep{u.tls, u.host, u.port, connect_timeout_ms, read_timeout_ms};
        std::unique_ptr<WebSocket> ws(new WebSocket());
        ws->conn_ = connector ? connector(ep) : default_connect(ep);
        if (!ws->conn_) throw Error("connector returned no connection for " + u.host);
        uint8_t nonce[16];
        ws->random_bytes(nonce, sizeof nonce);
        std::string key = base64(nonce, sizeof nonce);
        Headers h = {{"Upgrade", "websocket"}, {"Connection", "Upgrade"}, {"Sec-WebSocket-Key", key}, {"Sec-WebSocket-Version", "13"}};
        if (!protocols.empty()) {
            std::string p;
            for (auto& s : protocols) p += (p.empty() ? "" : ", ") + s;
            h.emplace_back("Sec-WebSocket-Protocol", p);
        }
        h.insert(h.end(), headers.begin(), headers.end());
        std::string req = request_text("GET", u, h, nullptr, true);
        ws->conn_->write(reinterpret_cast<const uint8_t*>(req.data()), req.size());
        ws->reader_ = std::make_unique<Reader>(*ws->conn_);
        ResponseHead head = read_head(*ws->reader_);
        if (head.status != 101) throw HttpStatusError("sync socket", head.status);
        if (head.header("sec-websocket-accept").value_or("") != websocket_accept(key)) throw Error("sync socket: bad Sec-WebSocket-Accept");
        ws->protocol_ = head.header("sec-websocket-protocol").value_or("");
        return ws;
    }

    ~WebSocket() { close(); }

    /// The subprotocol the server chose ("" when none).
    const std::string& protocol() const { return protocol_; }

    /// Sends one text message (thread-safe).
    void send_text(const std::string& text) { send(0x1, reinterpret_cast<const uint8_t*>(text.data()), text.size()); }

    /// The next text (or binary) message; nullopt when the server closed the connection.
    std::optional<std::string> read_text() {
        std::string msg;
        bool in_msg = false;
        for (;;) {
            uint8_t h[2];
            reader_->exact(h, 2);
            bool fin = (h[0] & 0x80) != 0;
            int opcode = h[0] & 0x0F;
            if (h[0] & 0x70) throw Error("sync socket: reserved bits set");
            uint64_t len = h[1] & 0x7F;
            if (len == 126) {
                uint8_t b[2];
                reader_->exact(b, 2);
                len = static_cast<uint64_t>(b[0]) << 8 | b[1];
            } else if (len == 127) {
                uint8_t b[8];
                reader_->exact(b, 8);
                len = 0;
                for (uint8_t x : b) len = len << 8 | x;
            }
            if (len > max_message || msg.size() + len > max_message) throw Error("sync socket: message too large");
            uint8_t mask[4] = {0, 0, 0, 0};
            bool masked = (h[1] & 0x80) != 0;
            if (masked) reader_->exact(mask, 4);
            std::string payload(static_cast<size_t>(len), '\0');
            if (len) reader_->exact(reinterpret_cast<uint8_t*>(&payload[0]), payload.size());
            if (masked)
                for (size_t k = 0; k < payload.size(); ++k) payload[k] = static_cast<char>(payload[k] ^ mask[k % 4]);
            switch (opcode) {
                case 0x9:
                    send(0xA, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
                    break;
                case 0xA:
                    break;
                case 0x8: {
                    try {
                        if (!closed_.exchange(true)) send_frame(0x8, reinterpret_cast<const uint8_t*>(payload.data()), std::min<size_t>(payload.size(), 2));
                    } catch (const std::exception&) {
                        // the peer may already be gone
                    }
                    conn_->shutdown();
                    return std::nullopt;
                }
                case 0x1:
                case 0x2:
                    if (in_msg) throw Error("sync socket: new message inside a fragmented one");
                    if (fin) return payload;
                    msg = std::move(payload);
                    in_msg = true;
                    break;
                case 0x0:
                    if (!in_msg) throw Error("sync socket: continuation without a message");
                    msg += payload;
                    if (fin) return msg;
                    break;
                default:
                    throw Error("sync socket: unknown opcode " + std::to_string(opcode));
            }
        }
    }

    /// Sends a close frame (best effort) and shuts the connection down; unblocks read_text().
    void close() noexcept {
        if (!conn_) return;
        if (!closed_.exchange(true)) {
            try {
                const uint8_t code[2] = {0x03, 0xE8};  // 1000 normal closure
                send_frame(0x8, code, 2);
            } catch (const std::exception&) {
            }
        }
        conn_->shutdown();
    }

    /// Shuts the connection down without a close frame (from another thread).
    void abort() noexcept {
        closed_ = true;
        if (conn_) conn_->shutdown();
    }

private:
    WebSocket() = default;

    void random_bytes(uint8_t* out, size_t n) {
        std::lock_guard<std::mutex> g(rng_m_);
        for (size_t k = 0; k < n; ++k) out[k] = static_cast<uint8_t>(rng_() & 0xFF);
    }

    void send(int opcode, const uint8_t* payload, size_t n) {
        if (closed_) throw Error("sync socket closed");
        send_frame(opcode, payload, n);
    }

    void send_frame(int opcode, const uint8_t* payload, size_t n) {
        uint8_t mask[4];
        random_bytes(mask, 4);
        std::vector<uint8_t> f;
        f.reserve(n + 14);
        f.push_back(static_cast<uint8_t>(0x80 | opcode));
        if (n < 126) {
            f.push_back(static_cast<uint8_t>(0x80 | n));
        } else if (n <= 0xFFFF) {
            f.push_back(0x80 | 126);
            f.push_back(static_cast<uint8_t>(n >> 8));
            f.push_back(static_cast<uint8_t>(n));
        } else {
            f.push_back(0x80 | 127);
            for (int k = 7; k >= 0; --k) f.push_back(static_cast<uint8_t>(static_cast<uint64_t>(n) >> (8 * k)));
        }
        f.insert(f.end(), mask, mask + 4);
        for (size_t k = 0; k < n; ++k) f.push_back(payload[k] ^ mask[k % 4]);
        std::lock_guard<std::mutex> g(write_m_);
        conn_->write(f.data(), f.size());
    }

    std::unique_ptr<Connection> conn_;
    std::unique_ptr<Reader> reader_;
    std::string protocol_;
    std::mutex write_m_, rng_m_;
    std::mt19937 rng_{std::random_device{}()};
    std::atomic<bool> closed_{false};
};

/// application/x-www-form-urlencoded value (space as '+').
inline std::string form_encode(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '*' || c == '_') {
            out += static_cast<char>(c);
        } else if (c == ' ') {
            out += '+';
        } else {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

}  // namespace net

// ── the sync client ───────────────────────────────────────────────────────────────────────────

/// The document operations the sync client needs; DocumentSyncEngine wraps a Document.
class SyncEngine {
public:
    virtual ~SyncEngine() = default;
    virtual void set_client_id(const std::string& client_id) = 0;
    virtual std::string export_local_json(uint64_t since_version) = 0;
    virtual std::string apply_json(const std::string& changes_json) = 0;
};

/// SyncEngine over a Document (which must outlive it).
class DocumentSyncEngine : public SyncEngine {
public:
    explicit DocumentSyncEngine(Document& doc) : doc_(doc) {}
    void set_client_id(const std::string& id) override { doc_.sync_set_client_id(id); }
    std::string export_local_json(uint64_t since) override { return doc_.sync_export_local_json(since); }
    std::string apply_json(const std::string& j) override { return doc_.sync_apply_json(j); }

private:
    Document& doc_;
};

class Sync {
public:
    enum class Status { Connecting, Online, Offline, Closed };
    /// Auto: WebSocket, else SSE + POST (proxies that do not pass upgrades).
    enum class Transport { Auto, WebSocket, Sse };

    /// Someone else connected to the same document.
    struct Peer {
        std::string client, name, color, user;
        uint64_t page = 0;
        /// Cursor in PDF points.
        std::optional<std::array<double, 2>> cursor;
    };

    /// Callbacks (all optional); they run on the client's threads. JSON arguments are the
    /// engine's / server's reports as text.
    struct Listener {
        std::function<void(const std::string& apply_report_json, size_t change_count)> on_remote;
        std::function<void(const std::string& push_result_json)> on_pushed;
        std::function<void(const std::string& conflicts_json)> on_conflict;
        std::function<void(const std::vector<Peer>&)> on_presence;
        std::function<void(Status)> on_status;
        /// The document was replaced on the server: download_document() again and attach() it.
        std::function<void(uint64_t seq)> on_reload;
        /// code() is the HTTP status where there is one.
        std::function<void(const Error&)> on_error;
    };

    struct Options {
        /// Base URL of the viewer session, e.g. http://host/s/<session>.
        std::string url;
        /// Default: a random UUID.
        std::string client_id;
        std::string name, color;
        /// Session token (Authorization: Bearer, and the bearer.<token> subprotocol).
        std::string token;
        /// Server sequence to resume from (0 = everything since the document was loaded).
        uint64_t since = 0;
        /// Push interval; 0 = only on flush().
        std::chrono::milliseconds flush_interval{1000};
        /// First reconnect delay, doubling up to 30 s.
        std::chrono::milliseconds reconnect_delay{1000};
        std::chrono::milliseconds connect_timeout{15000};
        Transport transport = Transport::Auto;
        /// Opens connections; empty = built in (TCP, TLS with NEXPDF_SYNC_OPENSSL).
        net::Connector connector;
    };

    /// Syncs doc (which must outlive this object).
    Sync(Document& doc, Options options, Listener listener = {}) : Sync(std::make_shared<DocumentSyncEngine>(doc), std::move(options), std::move(listener)) {}

    Sync(std::shared_ptr<SyncEngine> engine, Options options, Listener listener = {})
        : opts_(std::move(options)), listener_(std::move(listener)), engine_(std::move(engine)) {
        if (!engine_) throw std::invalid_argument("nexpdf::Sync: no engine");
        base_ = opts_.url;
        while (!base_.empty() && base_.back() == '/') base_.pop_back();
        net::Url::parse(base_);  // validate early
        client_id_ = opts_.client_id.empty() ? random_uuid() : opts_.client_id;
        seq_ = opts_.since;
        std::lock_guard<std::mutex> g(engine_m_);
        engine_->set_client_id(client_id_);
    }

    ~Sync() {
        close();
        join_threads();
    }
    Sync(const Sync&) = delete;
    Sync& operator=(const Sync&) = delete;

    /// Held during every engine call; hold it while editing the document yourself.
    std::mutex& lock() { return engine_m_; }
    const std::string& client_id() const { return client_id_; }
    uint64_t seq() const { return seq_; }
    uint64_t pushed_clock() const { return pushed_clock_; }
    Status status() const { return status_; }
    /// WebSocket or Sse while connected, else nullopt.
    std::optional<Transport> transport() const {
        int t = connected_;
        if (t < 0) return std::nullopt;
        return static_cast<Transport>(t);
    }
    /// The other clients on the document (without this one).
    std::vector<Peer> peers() const {
        std::lock_guard<std::mutex> g(state_m_);
        return peers_;
    }

    /// Starts syncing in the background (reconnecting by itself) and waits up to timeout for the
    /// server's hello (0 = do not wait). Returns whether the client is online.
    bool connect(std::chrono::milliseconds timeout = std::chrono::milliseconds(15000)) {
        {
            std::lock_guard<std::mutex> g(life_m_);
            if (closed_) {
                join_threads(true);
                closed_ = false;
                {
                    std::lock_guard<std::mutex> w(wait_m_);
                    online_signal_ = false;
                }
                stream_thread_ = std::thread([this] { stream_loop(); });
                if (opts_.flush_interval.count() > 0) flush_thread_ = std::thread([this] { flush_loop(); });
            }
        }
        if (timeout.count() <= 0) return status_ == Status::Online;
        return wait_online(timeout);
    }

    /// Waits until the server said hello; false on timeout or when the client closed.
    bool wait_online(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> w(wait_m_);
        cv_.wait_for(w, timeout, [this] { return online_signal_; });
        return status_ == Status::Online;
    }

    /// Stops syncing (pending local edits stay in the document; flush() first to send them).
    void close() {
        stop();
        std::lock_guard<std::mutex> g(life_m_);
        join_threads();
    }

    /// Switches to another document (e.g. reopened after on_reload).
    void attach(std::shared_ptr<SyncEngine> engine) {
        if (!engine) throw std::invalid_argument("nexpdf::Sync: no engine");
        std::lock_guard<std::mutex> g(engine_m_);
        engine_ = std::move(engine);
        engine_->set_client_id(client_id_);
        pushed_clock_ = 0;
    }
    void attach(Document& doc) { attach(std::make_shared<DocumentSyncEngine>(doc)); }

    /// Pushes the local changes made since the last push (over the socket when it is open, else
    /// POST /api/sync/push). Returns the server's result JSON, or nullopt when there was nothing to
    /// push. Throws Error when the push failed (it is retried by the next flush).
    std::optional<std::string> flush() {
        std::lock_guard<std::mutex> one(flush_m_);
        json::Value set;
        uint64_t clock;
        {
            std::lock_guard<std::mutex> g(engine_m_);
            set = json::parse(engine_->export_local_json(pushed_clock_));
            clock = set.get("clock") ? set.get("clock")->as_uint() : 0;
            if (set.arr("changes").empty()) {
                pushed_clock_ = std::max<uint64_t>(pushed_clock_, clock);
                return std::nullopt;
            }
        }
        json::Value result;
        int code;
        std::string body;
        std::shared_ptr<net::WebSocket> ws = current_socket();
        if (ws) {
            uint64_t id = next_request_++;
            auto reply = std::make_shared<std::promise<json::Value>>();
            auto fut = reply->get_future();
            {
                std::lock_guard<std::mutex> g(req_m_);
                requests_[id] = reply;
            }
            json::Value msg = json::Value::object();
            msg.set("type", "push");
            msg.set("id", id);
            msg.set("changes", std::move(set));
            try {
                ws->send_text(json::write(msg));
                if (fut.wait_for(std::chrono::seconds(120)) != std::future_status::ready) throw Error("sync push: no reply");
                result = fut.get();
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> g(req_m_);
                requests_.erase(id);
                throw Error(std::string(std::strncmp(e.what(), "sync push", 9) == 0 ? "" : "sync push: ") + e.what());
            }
            code = static_cast<int>(result.num("status", 200));
            body = json::write(result);
        } else {
            std::string payload = json::write(set);
            net::Response r = http("POST", "/api/sync/push", &payload);
            body = r.body;
            try {
                result = json::parse(body);
            } catch (const Error&) {
                result = json::Value::object();
            }
            code = r.status;
        }
        if (code != 200 || !(result.get("ok") && result.get("ok")->is_true())) {
            std::string err = result.str("error");
            throw Error("sync push: HTTP " + std::to_string(code) + (err.empty() ? "" : " " + err), code);
        }
        pushed_clock_ = std::max<uint64_t>(pushed_clock_, clock);
        if (auto c = result.get("conflicts"); c && c->is_array() && !c->items.empty()) {
            std::string cj = json::write(*c);
            emit([&] { if (listener_.on_conflict) listener_.on_conflict(cj); });
        }
        emit([&] { if (listener_.on_pushed) listener_.on_pushed(body); });
        return body;
    }

    /// Shares where this person is: page index and a cursor in PDF points (nullopt = none).
    void set_presence(uint64_t page, std::optional<std::array<double, 2>> cursor = std::nullopt) {
        json::Value m = json::Value::object();
        m.set("client", client_id_);
        m.set("name", opts_.name);
        m.set("color", opts_.color);
        m.set("page", page);
        json::Value xy;
        if (cursor) {
            xy = json::Value::object();
            xy.set("x", (*cursor)[0]);
            xy.set("y", (*cursor)[1]);
        }
        m.set("cursor", xy);
        if (auto ws = current_socket()) {
            json::Value msg = json::Value::object();
            msg.set("type", "presence");
            for (auto& kv : m.members) msg.members.push_back(kv);
            ws->send_text(json::write(msg));
            return;
        }
        std::string payload = json::write(m);
        net::Response r = http("POST", "/api/sync/presence", &payload);
        if (r.status != 200) throw Error("sync presence: HTTP " + std::to_string(r.status), r.status);
    }

    /// The server's current PDF (a fresh starting copy, or after on_reload); sets seq() from
    /// X-Sync-Seq.
    std::vector<uint8_t> download_document() {
        uint64_t s = seq_;
        auto pdf = fetch(base_, base_headers(), opts_.connector, connect_ms(), &s);
        seq_ = s;
        return pdf;
    }

    /// The session's current PDF before there is a client (options.url, token, connector);
    /// *seq, when given, gets the X-Sync-Seq to pass as Options::since.
    static std::vector<uint8_t> download_document(const Options& options, uint64_t* seq = nullptr) {
        std::string base = options.url;
        while (!base.empty() && base.back() == '/') base.pop_back();
        net::Headers h;
        if (!options.client_id.empty()) h.emplace_back("X-Client", options.client_id);
        if (!options.token.empty()) h.emplace_back("Authorization", "Bearer " + options.token);
        uint64_t s = 0;
        auto pdf = fetch(base, h, options.connector, static_cast<int>(options.connect_timeout.count()), &s);
        if (seq) *seq = s;
        return pdf;
    }

    /// Handles one server event (public for custom transports and tests).
    void handle_event(const std::string& event, const std::string& data) {
        json::Value v;
        try {
            v = json::parse(data);
        } catch (const Error& e) {
            emit_error(e);
            return;
        }
        handle(event, v);
    }

    /// Server-Sent Events line parser (lines without their terminators).
    class SseParser {
    public:
        using Handler = std::function<void(const std::string& event, const std::string& data)>;
        explicit SseParser(Handler h) : handler_(std::move(h)) {}
        void line(const std::string& line) {
            if (line.empty()) {
                if (has_data_) handler_(event_.empty() ? "message" : event_, data_);
                event_.clear();
                data_.clear();
                has_data_ = false;
                return;
            }
            if (line[0] == ':') return;
            auto colon = line.find(':');
            std::string field = colon == std::string::npos ? line : line.substr(0, colon);
            std::string value = colon == std::string::npos ? "" : line.substr(colon + 1);
            if (!value.empty() && value[0] == ' ') value.erase(0, 1);
            if (field == "event") {
                event_ = value;
            } else if (field == "data") {
                if (has_data_) data_ += '\n';
                data_ += value;
                has_data_ = true;
            }
        }

    private:
        Handler handler_;
        std::string event_, data_;
        bool has_data_ = false;
    };

private:
    // ── plumbing ──

    static std::string random_uuid() {
        std::random_device rd;
        std::mt19937_64 g((static_cast<uint64_t>(rd()) << 32) ^ rd() ^ static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
        uint64_t a = g(), b = g();
        a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
        b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
        char buf[40];
        std::snprintf(buf, sizeof buf, "%08x-%04x-%04x-%04x-%012llx", static_cast<unsigned>(a >> 32), static_cast<unsigned>((a >> 16) & 0xFFFF),
                      static_cast<unsigned>(a & 0xFFFF), static_cast<unsigned>(b >> 48), static_cast<unsigned long long>(b & 0xFFFFFFFFFFFFULL));
        return buf;
    }

    static std::vector<uint8_t> fetch(const std::string& base, const net::Headers& h, const net::Connector& connector, int connect_ms, uint64_t* seq) {
        net::Response r = net::request("GET", base + "/api/sync/document", h, nullptr, connector, connect_ms, 60000);
        if (r.status != 200) throw Error("sync document: HTTP " + std::to_string(r.status), r.status);
        if (auto s = r.header("x-sync-seq")) {
            char* end = nullptr;
            unsigned long long v = std::strtoull(s->c_str(), &end, 10);
            if (end != s->c_str()) *seq = v;
        }
        return std::vector<uint8_t>(r.body.begin(), r.body.end());
    }

    net::Headers base_headers() const {
        net::Headers h = {{"X-Client", client_id_}};
        if (!opts_.token.empty()) h.emplace_back("Authorization", "Bearer " + opts_.token);
        return h;
    }

    int connect_ms() const { return static_cast<int>(opts_.connect_timeout.count()); }

    net::Response http(const std::string& method, const std::string& path, const std::string* body) {
        net::Headers h = base_headers();
        if (body) h.emplace_back("Content-Type", "application/json");
        return net::request(method, base_ + path, h, body, opts_.connector, connect_ms(), 60000);
    }

    std::string stream_query() const {
        std::string q = "since=" + std::to_string(seq_.load()) + "&client=" + net::form_encode(client_id_);
        if (!opts_.name.empty()) q += "&name=" + net::form_encode(opts_.name);
        if (!opts_.color.empty()) q += "&color=" + net::form_encode(opts_.color);
        return q;
    }

    std::shared_ptr<net::WebSocket> current_socket() {
        std::lock_guard<std::mutex> g(conn_m_);
        return connected_ == static_cast<int>(Transport::WebSocket) ? socket_ : nullptr;
    }

    template <class F>
    void emit(F&& f) noexcept {
        try {
            f();
        } catch (...) {
            // a failing listener must not stop syncing
        }
    }

    void emit_error(const Error& e) {
        emit([&] { if (listener_.on_error) listener_.on_error(e); });
    }

    void set_status(Status s) {
        if (status_.exchange(s) == s) return;
        emit([&] { if (listener_.on_status) listener_.on_status(s); });
    }

    void signal_online() {
        {
            std::lock_guard<std::mutex> w(wait_m_);
            online_signal_ = true;
        }
        cv_.notify_all();
    }

    /// Sleeps unless closed; false when closed.
    bool pause(std::chrono::milliseconds d) {
        std::unique_lock<std::mutex> w(wait_m_);
        cv_.wait_for(w, d, [this] { return closed_.load(); });
        return !closed_;
    }

    /// Marks the client closed and unblocks its threads (no join; safe from a callback).
    void stop() {
        closed_ = true;
        {
            std::lock_guard<std::mutex> g(conn_m_);
            if (stream_conn_) stream_conn_->shutdown();
            if (socket_) socket_->close();
        }
        {
            std::lock_guard<std::mutex> w(wait_m_);
            online_signal_ = true;
        }
        cv_.notify_all();
        set_status(Status::Closed);
    }

    /// Joins the client's threads, except the calling one (close() from a callback): that one is
    /// joined later (destructor), or detached by the next connect().
    void join_threads(bool detach_self = false) {
        for (std::thread* t : {&stream_thread_, &flush_thread_}) {
            if (!t->joinable()) continue;
            if (t->get_id() != std::this_thread::get_id()) t->join();
            else if (detach_self) t->detach();
        }
    }

    // ── stream ──

    /// One WebSocket connection: 1 when the server said hello, 0 when not, -1 on a final refusal.
    int socket_session() {
        bool hello = false;
        std::shared_ptr<net::WebSocket> ws;
        try {
            net::Headers h = base_headers();
            std::vector<std::string> protocols = {"nexpdf-sync"};
            if (!opts_.token.empty()) protocols.push_back("bearer." + opts_.token);
            std::string url = base_;
            if (url.compare(0, 4, "http") == 0) url.replace(0, 4, "ws");
            url += "/api/sync/ws?" + stream_query();
            ws = std::shared_ptr<net::WebSocket>(net::WebSocket::open(url, h, protocols, opts_.connector, connect_ms(), 90000));
            {
                std::lock_guard<std::mutex> g(conn_m_);
                socket_ = ws;
            }
            if (closed_) throw Error("closed");
            while (!closed_) {
                auto text = ws->read_text();
                if (!text) break;
                json::Value m = json::parse(*text);
                std::string event = m.str("event");
                json::Value data = m.get("data") && m.get("data")->is_object() ? *m.get("data") : json::Value::object();
                if (event == "pushed") {
                    std::shared_ptr<std::promise<json::Value>> p;
                    {
                        std::lock_guard<std::mutex> g(req_m_);
                        auto it = requests_.find(static_cast<uint64_t>(data.num("id", -1)));
                        if (it != requests_.end()) {
                            p = it->second;
                            requests_.erase(it);
                        }
                    }
                    if (p) p->set_value(std::move(data));
                    continue;
                }
                if (event == "hello") {
                    hello = true;
                    {
                        std::lock_guard<std::mutex> g(conn_m_);
                        connected_ = static_cast<int>(Transport::WebSocket);
                    }
                    set_status(Status::Online);
                    signal_online();
                }
                handle(event, data);
            }
        } catch (const net::HttpStatusError& e) {
            int s = e.status();
            // Without Auto's SSE fallback a refused token is final, as on the stream.
            if (opts_.transport == Transport::WebSocket && (s == 401 || s == 402 || s == 403 || s == 404)) {
                emit_error(e);
                end_socket(ws);
                return -1;
            }
        } catch (const Error& e) {
            if (hello && !closed_) emit_error(e);
        } catch (const std::exception& e) {
            if (hello && !closed_) emit_error(Error(e.what()));
        }
        end_socket(ws);
        return hello ? 1 : 0;
    }

    void end_socket(const std::shared_ptr<net::WebSocket>& ws) {
        if (ws) ws->close();
        {
            std::lock_guard<std::mutex> g(conn_m_);
            socket_.reset();
            connected_ = -1;
        }
        std::map<uint64_t, std::shared_ptr<std::promise<json::Value>>> pending;
        {
            std::lock_guard<std::mutex> g(req_m_);
            pending.swap(requests_);
        }
        for (auto& kv : pending) kv.second->set_exception(std::make_exception_ptr(Error("sync socket closed")));
    }

    /// One SSE connection; false after a final refusal.
    bool sse_session(bool& reset_delay) {
        try {
            net::Headers h = base_headers();
            h.emplace_back("Accept", "text/event-stream");
            net::Stream s = net::open_stream(opts_.connector, "GET", base_ + "/api/sync/stream?" + stream_query(), h, nullptr, connect_ms(), 90000);
            StreamGuard guard{this};  // destroyed before s
            {
                std::lock_guard<std::mutex> g(conn_m_);
                stream_conn_ = s.conn.get();
                if (closed_) s.conn->shutdown();
            }
            if (s.head.status != 200) {
                Error e("sync stream: HTTP " + std::to_string(s.head.status), s.head.status);
                int c = s.head.status;
                if (c == 401 || c == 402 || c == 403 || c == 404) {
                    emit_error(e);
                    return false;
                }
                throw e;
            }
            SseParser parser([this](const std::string& event, const std::string& data) {
                if (event == "hello") {
                    {
                        std::lock_guard<std::mutex> g(conn_m_);
                        connected_ = static_cast<int>(Transport::Sse);
                    }
                    set_status(Status::Online);
                    signal_online();
                }
                handle_event(event, data);
            });
            std::string line;
            uint8_t buf[8192];
            while (!closed_) {
                size_t n = s.body->read(buf, sizeof buf);
                if (n == 0) break;
                for (size_t k = 0; k < n; ++k) {
                    char c = static_cast<char>(buf[k]);
                    if (c == '\n') {
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        parser.line(line);
                        line.clear();
                    } else {
                        line += c;
                        if (line.size() > (64u << 20)) throw Error("sync stream: line too long");
                    }
                }
            }
            reset_delay = true;
        } catch (const Error& e) {
            if (!closed_) emit_error(e);
        } catch (const std::exception& e) {
            if (!closed_) emit_error(Error(e.what()));
        }
        return true;
    }

    /// Clears the current stream connection when an SSE session ends.
    struct StreamGuard {
        Sync* self;
        ~StreamGuard() {
            std::lock_guard<std::mutex> g(self->conn_m_);
            self->stream_conn_ = nullptr;
            self->connected_ = -1;
        }
    };

    void stream_loop() {
        auto delay = opts_.reconnect_delay;
        const auto max_delay = std::chrono::milliseconds(30000);
        while (!closed_) {
            set_status(Status::Connecting);
            if (opts_.transport == Transport::WebSocket || (opts_.transport == Transport::Auto && !socket_failed_)) {
                int r = socket_session();
                if (closed_) return;
                if (r < 0) {
                    stop();
                    return;
                }
                if (r == 0 && opts_.transport == Transport::Auto) {
                    // Upgrades blocked or refused (the SSE request will say why): use SSE.
                    socket_failed_ = true;
                    continue;
                }
                if (r == 1) delay = opts_.reconnect_delay;
            } else {
                bool reset = false;
                if (!sse_session(reset)) {
                    stop();
                    return;
                }
                if (reset) delay = opts_.reconnect_delay;
            }
            if (closed_) return;
            set_status(Status::Offline);
            if (!pause(delay)) return;
            delay = std::min(delay * 2, max_delay);
        }
    }

    void flush_loop() {
        while (pause(opts_.flush_interval)) {
            if (status_ != Status::Online) continue;
            try {
                flush();
            } catch (const Error& e) {
                if (!closed_) emit_error(e);
            } catch (const std::exception& e) {
                if (!closed_) emit_error(Error(e.what()));
            }
        }
    }

    void handle(const std::string& event, const json::Value& v) {
        if (event == "error") {
            emit_error(Error("sync server: " + v.str("error", "error")));
        } else if (event == "changes") {
            apply_remote(v);
        } else if (event == "presence") {
            std::vector<Peer> list;
            for (auto& o : v.arr("peers")) {
                if (!o.is_object() || o.str("client") == client_id_) continue;
                Peer p;
                p.client = o.str("client");
                p.name = o.str("name");
                p.color = o.str("color");
                p.user = o.str("user");
                p.page = static_cast<uint64_t>(std::max<int64_t>(0, o.num("page")));
                if (auto c = o.get("cursor"); c && c->is_object()) {
                    auto x = c->get("x"), y = c->get("y");
                    p.cursor = std::array<double, 2>{x ? x->as_double() : 0, y ? y->as_double() : 0};
                }
                list.push_back(std::move(p));
            }
            {
                std::lock_guard<std::mutex> g(state_m_);
                peers_ = list;
            }
            emit([&] { if (listener_.on_presence) listener_.on_presence(list); });
        } else if (event == "reload") {
            uint64_t s = v.get("seq") ? v.get("seq")->as_uint() : 0;
            uint64_t cur = seq_;
            while (s > cur && !seq_.compare_exchange_weak(cur, s)) {}
            uint64_t now = seq_;
            emit([&] { if (listener_.on_reload) listener_.on_reload(now); });
        } else if (event == "hello") {
            auto s = v.get("seq");
            // The server's log restarted below what we saw: catch up from the beginning.
            if (s && s->is_number() && s->as_int(-1) >= 0 && s->as_uint() < seq_) seq_ = 0;
        }
    }

    /// Merges a batch from the server (skipping this client's own echoes); advances seq() once it
    /// is applied.
    void apply_remote(const json::Value& set) {
        json::Value changes = json::Value::array();
        for (auto& c : set.arr("changes")) {
            if (!c.is_object()) continue;
            auto ver = c.get("version");
            if (ver && ver->str("client") == client_id_) continue;
            changes.push(c);
        }
        try {
            if (!changes.items.empty()) {
                size_t n = changes.items.size();
                json::Value filtered = set;
                filtered.set("changes", std::move(changes));
                std::string report_json;
                {
                    std::lock_guard<std::mutex> g(engine_m_);
                    report_json = engine_->apply_json(json::write(filtered));
                }
                json::Value report = json::parse(report_json);
                if (auto c = report.get("conflicts"); c && c->is_array() && !c->items.empty()) {
                    std::string cj = json::write(*c);
                    emit([&] { if (listener_.on_conflict) listener_.on_conflict(cj); });
                }
                emit([&] { if (listener_.on_remote) listener_.on_remote(report_json, n); });
            }
        } catch (const Error& e) {
            emit_error(e);
            return;
        } catch (const std::exception& e) {
            emit_error(Error(e.what()));
            return;
        }
        if (auto s = set.get("seq"); s && s->is_number()) {
            uint64_t v = s->as_uint(), cur = seq_;
            while (v > cur && !seq_.compare_exchange_weak(cur, v)) {}
        }
    }

    Options opts_;
    Listener listener_;
    std::string base_, client_id_;
    std::shared_ptr<SyncEngine> engine_;
    std::mutex engine_m_, flush_m_, life_m_, req_m_, wait_m_;
    mutable std::mutex state_m_, conn_m_;
    std::condition_variable cv_;
    bool online_signal_ = false;
    std::atomic<uint64_t> seq_{0}, pushed_clock_{0}, next_request_{1};
    std::atomic<Status> status_{Status::Closed};
    std::atomic<bool> closed_{true}, socket_failed_{false};
    std::atomic<int> connected_{-1};
    std::vector<Peer> peers_;
    net::Connection* stream_conn_ = nullptr;
    std::shared_ptr<net::WebSocket> socket_;
    std::map<uint64_t, std::shared_ptr<std::promise<json::Value>>> requests_;
    std::thread stream_thread_, flush_thread_;
};

}  // namespace nexdevit::nexpdf
